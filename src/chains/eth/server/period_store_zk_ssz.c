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

  c4_write_files_uv(ctx, files_write_cb, &file, 1, O_WRONLY | O_CREAT | O_TRUNC, 0666);
}

bool c4_ps_zk_proof_ssz_is_current(uint64_t period) {
  char*   path   = bprintf(NULL, "%s/%l/" C4_PS_ZK_PROOF_SSZ, eth_config.period_store, period);
  uint8_t vk[32] = {0};
  FILE*   f      = fopen(path, "rb");
  bool    ok     = f && fread(vk, 1, sizeof(vk), f) == sizeof(vk) && memcmp(vk, VK_PROGRAM_HASH, sizeof(vk)) == 0;
  if (f) fclose(f);
  safe_free(path);
  return ok;
}

/**
 * Checks that the Groth16 proof of `period` verifies against the pinned guest.
 *
 * The packed file is stamped with `VK_PROGRAM_HASH`, so a proof of another guest
 * (e.g. one left over from before a rotation) must never be packed.
 *
 * @param period sync-committee period whose `zk_proof_g16.bin` / `zk_pub.bin` are checked
 * @return true when both files exist and the proof verifies
 */
static bool zk_proof_files_verify(uint64_t period) {
  char*   proof_path = bprintf(NULL, "%s/%l/" C4_PS_ZK_PROOF_G16, eth_config.period_store, period);
  char*   pub_path   = bprintf(NULL, "%s/%l/" C4_PS_ZK_PUB, eth_config.period_store, period);
  bytes_t proof      = bytes_read(proof_path);
  bytes_t pub        = bytes_read(pub_path);
  bool    valid      = proof.data && pub.data && pub.len == C4_ZK_VERIFICATION_OUTPUT_LEN && verify_zk_proof(proof, pub);
  safe_free(proof.data);
  safe_free(pub.data);
  safe_free(proof_path);
  safe_free(pub_path);
  return valid;
}

void c4_build_zk_sync_proof_data(uint64_t period) {
  if (c4_ps_file_exists(period, C4_PS_ZK_PROOF_SSZ)) {
    if (c4_ps_zk_proof_ssz_is_current(period)) return;
    log_warn("Prover: " C4_PS_ZK_PROOF_SSZ " of period %l was packed for another guest program, rebuilding it", period);
  }
  if (!c4_ps_file_exists(period, C4_PS_ZK_PROOF_G16)) return;
  if (!zk_proof_files_verify(period)) {
    log_warn("Prover: " C4_PS_ZK_PROOF_G16 " of period %l does not verify against the current guest, not packing it", period);
    return;
  }

  zk_pack_ctx_t* ctx = safe_calloc(1, sizeof(zk_pack_ctx_t));
  ctx->period        = period;

  file_data_t files[3] = {0};
  files[0].path        = bprintf(NULL, "%s/%l/" C4_PS_ZK_PROOF_G16, eth_config.period_store, period);
  files[1].path        = bprintf(NULL, "%s/%l/" C4_PS_SYNC_SSZ, eth_config.period_store, period);
  files[2].path        = bprintf(NULL, "%s/%l/" C4_PS_HEADERS_SSZ, eth_config.period_store, period - 1);

  c4_read_files_uv(ctx, files_read_cb, files, 3);
}
