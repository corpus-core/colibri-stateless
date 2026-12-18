/*
 * Copyright (c) 2025,2026 corpus.core GmbH
 * SPDX-License-Identifier: MIT
 */
#include "../zk_verifier/zk_verifier.h"
#include "../zk_verifier/zk_verifier_constants.h"
#include "beacon_types.h"
#include "bytes.h"
#include "eth_conf.h"
#include "logger.h"
#include "period_store.h"
#include "period_store_zk_prover.h"
#include "server.h"
#include "uv_util.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <uv.h>

#define HEADER_SIZE 112

static bytes_t get_header(bytes_t headers, uint64_t slot, uint64_t slot_offset) {
  uint64_t offset = (slot - slot_offset) * HEADER_SIZE;
  return headers.len < offset + HEADER_SIZE ? NULL_BYTES : bytes_slice(headers, offset, HEADER_SIZE);
}

typedef struct {
  uint64_t period;
} zk_pack_ctx_t;

static void files_write_cb(void* user_data, file_data_t* files, int num_files) {
  zk_pack_ctx_t* ctx = (zk_pack_ctx_t*) user_data;
  if (files[0].error)
    log_error("Prover: Failed to write " C4_PS_ZK_PROOF_SSZ " for period %l: %s", ctx->period, files[0].error);
  else
    log_info("Prover: Wrote " C4_PS_ZK_PROOF_SSZ " for period %l", ctx->period);
  c4_file_data_array_free(files, num_files, 1);
  safe_free(ctx);
}
static void files_read_cb(void* user_data, file_data_t* files, int num_files) {
  zk_pack_ctx_t* ctx    = (zk_pack_ctx_t*) user_data;
  uint64_t       period = ctx->period;
  if (files[0].error) {
    log_error("Prover: Failed to read " C4_PS_ZK_PROOF_G16 " while building zk_sync_proof_data for period %l: %s", period, files[0].error);
    c4_file_data_array_free(files, num_files, 1);
    safe_free(ctx);
    return;
  }
  if (files[1].error) {
    log_error("Prover: Failed to read " C4_PS_SYNC_SSZ " while building zk_sync_proof_data for period %l: %s", period, files[1].error);
    c4_file_data_array_free(files, num_files, 1);
    safe_free(ctx);
    return;
  }
  if (files[2].error) {
    log_error("Prover: Failed to read " C4_PS_HEADERS_SSZ " while building zk_sync_proof_data for period %l: %s", period, files[2].error);
    c4_file_data_array_free(files, num_files, 1);
    safe_free(ctx);
    return;
  }
  // The packed file is stamped with VK_PROGRAM_HASH, so only pack a proof of the
  // current guest. Its public values commit the program hash at offset 136; a proof
  // of a previous guest has another hash there or the shorter legacy layout. This
  // is a cheap identity check, the Groth16 proof itself is verified by the clients.
  if (files[3].error || files[3].data.len != C4_ZK_VERIFICATION_OUTPUT_LEN ||
      memcmp(files[3].data.data + C4_ZK_VERIFICATION_OUTPUT_PROGRAM_HASH_OFFSET, VK_PROGRAM_HASH, C4_ZK_PROGRAM_HASH_LEN) != 0) {
    log_warn("Prover: " C4_PS_ZK_PUB " of period %l is not a proof of the current guest program, not packing it", period);
    c4_file_data_array_free(files, num_files, 1);
    safe_free(ctx);
    return;
  }

  ssz_ob_t sync                       = (ssz_ob_t) {.def = eth_ssz_verification_type(ETH_SSZ_VERIFY_REQUEST), .bytes = files[1].data};
  sync                                = ssz_get(&sync, "proof");
  const chain_spec_t* spec            = c4_eth_get_chain_spec(http_server.chain_id);
  uint64_t            slots_per_epoch = 1 << spec->slots_per_epoch_bits;
  uint64_t            slot_offset     = (period - 1) << 13;
  bytes_t             headers         = files[2].data;
  uint64_t            slot            = ssz_get_uint64(&sync, "slot");
  uint64_t            checkpoint      = slots_per_epoch + (slot - (slot % slots_per_epoch));
  bytes_t             header          = get_header(headers, slot, slot_offset);

  while (get_header(headers, checkpoint, slot_offset).len == HEADER_SIZE && bytes_all_zero(get_header(headers, checkpoint, slot_offset))) checkpoint += slots_per_epoch;
  bytes_t checkpoint_header = get_header(headers, checkpoint, slot_offset);
  if (checkpoint_header.len == 0) {
    log_error("Prover: Checkpoint header for zk proof of period %l is not found", period);
    c4_file_data_array_free(files, num_files, 1);
    safe_free(ctx);
    return;
  }
  if (header.len == 0) {
    log_error("Prover: Attested header for zk proof of period %l is not found", period);
    c4_file_data_array_free(files, num_files, 1);
    safe_free(ctx);
    return;
  }

  // find checkpoint
  buffer_t headers_list = {0};
  for (uint64_t i = slot + 1; i < checkpoint; i++) {
    bytes_t h = get_header(headers, i, slot_offset);
    if (h.len == 0 || bytes_all_zero(h)) continue;
    buffer_append(&headers_list, bytes_slice(h, 0, 16));  // slot and proposerIndex
    buffer_append(&headers_list, bytes_slice(h, 48, 64)); // stateRoot and bodyRoot
  }

  ssz_builder_t builder            = ssz_builder_for_type(ETH_SSZ_VERIFY_ZK_SYNCDATA);
  ssz_builder_t checkpoint_builder = ssz_builder_for_def(ssz_get_def(builder.def, "checkpoint")->def.container.elements + 2);
  ssz_add_bytes(&checkpoint_builder, "headers", headers_list.data);
  ssz_add_bytes(&checkpoint_builder, "header", checkpoint_header);
  ssz_add_bytes(&checkpoint_builder, "sync_committee_bits", bytes(NULL, 64));
  ssz_add_bytes(&checkpoint_builder, "sync_committee_signature", bytes(NULL, 96));

  ssz_add_bytes(&builder, "vk_hash", bytes(VK_PROGRAM_HASH, 32));
  ssz_add_bytes(&builder, "proof", files[0].data);
  ssz_add_bytes(&builder, "header", header);
  ssz_add_bytes(&builder, "pubkeys", ssz_get(&sync, "newKeys").bytes);
  ssz_add_builders(&builder, "checkpoint", checkpoint_builder);
  ssz_add_bytes(&builder, "signatures", NULL_BYTES);

  c4_file_data_array_free(files, num_files, 1);
  file_data_t file = {
      .data = ssz_builder_to_bytes(&builder).bytes,
      .path = bprintf(NULL, "%s/%l/" C4_PS_ZK_PROOF_SSZ, eth_config.period_store, period)};

  // O_TRUNC: a stale file of another guest may be replaced by a shorter one.
  c4_write_files_uv(ctx, files_write_cb, &file, 1, O_WRONLY | O_CREAT | O_TRUNC, 0666);
}

/**
 * Schedules the async read of everything needed to pack `zk_proof.ssz` of `ctx->period`.
 *
 * @param ctx pack context; ownership passes to the read callback
 */
static void read_pack_inputs(zk_pack_ctx_t* ctx) {
  uint64_t    period = ctx->period;
  file_data_t files[4] = {0};
  files[0].path        = bprintf(NULL, "%s/%l/" C4_PS_ZK_PROOF_G16, eth_config.period_store, period);
  files[1].path        = bprintf(NULL, "%s/%l/" C4_PS_SYNC_SSZ, eth_config.period_store, period);
  files[2].path        = bprintf(NULL, "%s/%l/" C4_PS_HEADERS_SSZ, eth_config.period_store, period - 1);
  files[3].path        = bprintf(NULL, "%s/%l/" C4_PS_ZK_PUB, eth_config.period_store, period);

  if (c4_read_files_uv(ctx, files_read_cb, files, 4) < 0) {
    log_error("Prover: Failed to schedule reading the inputs of " C4_PS_ZK_PROOF_SSZ " for period %l", period);
    for (int i = 0; i < 4; i++) safe_free(files[i].path);
    safe_free(ctx);
  }
}

/**
 * Called with the leading `vk_hash` of an existing `zk_proof.ssz`.
 *
 * A file packed before a guest rotation keeps the previous `vk_hash` and is rebuilt;
 * a file of the current guest is left alone.
 *
 * @param user_data the `zk_pack_ctx_t` of the period
 * @param files one entry holding the first 32 bytes of `zk_proof.ssz`
 * @param num_files always 1
 */
static void packed_prefix_read_cb(void* user_data, file_data_t* files, int num_files) {
  zk_pack_ctx_t* ctx     = (zk_pack_ctx_t*) user_data;
  bool           current = !files[0].error && files[0].data.len == 32 &&
                 memcmp(files[0].data.data, VK_PROGRAM_HASH, 32) == 0;
  c4_file_data_array_free(files, num_files, 1);
  if (current) {
    safe_free(ctx);
    return;
  }
  log_warn("Prover: " C4_PS_ZK_PROOF_SSZ " of period %l was packed for another guest program, rebuilding it", ctx->period);
  read_pack_inputs(ctx);
}

void c4_build_zk_sync_proof_data(uint64_t period) {
  if (!c4_ps_file_exists(period, C4_PS_ZK_PROOF_G16)) return;

  zk_pack_ctx_t* ctx = safe_calloc(1, sizeof(zk_pack_ctx_t));
  ctx->period        = period;

  if (!c4_ps_file_exists(period, C4_PS_ZK_PROOF_SSZ)) {
    read_pack_inputs(ctx);
    return;
  }

  // Already packed: only its vk_hash (first 32 bytes) decides whether it is rebuilt.
  file_data_t prefix = {.path = bprintf(NULL, "%s/%l/" C4_PS_ZK_PROOF_SSZ, eth_config.period_store, period), .limit = 32};
  if (c4_read_files_uv(ctx, packed_prefix_read_cb, &prefix, 1) < 0) {
    safe_free(prefix.path);
    safe_free(ctx);
  }
}
