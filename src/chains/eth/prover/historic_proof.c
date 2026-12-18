/*
 * Copyright (c) 2025,2026 corpus.core GmbH
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of
 * this software and associated documentation files (the "Software"), to deal in
 * the Software without restriction, including without limitation the rights to
 * use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
 * the Software, and to permit persons to whom the Software is furnished to do so,
 * subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
 * FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
 * COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
 * IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
 * CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 *
 * SPDX-License-Identifier: MIT
 */

#include "historic_proof.h"
#include "beacon.h"
#include "beacon_types.h"
#include "bootstrap_gloas.h"
#include "eth_compute_units.h"
#include "eth_req.h"
#include "eth_tools.h"
#include "json.h"
#include "logger.h"
#include "period_store_paths.h"
#include "prover.h"
#include "ssz.h"
#include "state_proofs.h"
#include "sync_committee.h"
#include "version.h"
#include <inttypes.h> // Include this header for PRIu64 and PRIx64
#include <stdlib.h>
#include <string.h>
#define MAX_HISTORIC_PROOF_HEADER_DEPTH 10

static const ssz_def_t HISTORICAL_SUMMARY[] = {
    SSZ_BYTES32("block_summary_root"),
    SSZ_BYTES32("state_summary_root")};
static const ssz_def_t HISTORICAL_SUMMARY_CONTAINER = SSZ_CONTAINER("HISTORICAL_SUMMARY", HISTORICAL_SUMMARY);
static const ssz_def_t SUMMARIES                    = SSZ_LIST("summaries", HISTORICAL_SUMMARY_CONTAINER, 1 << 24);
static const ssz_def_t BLOCKS                       = SSZ_VECTOR("blocks", ssz_bytes32, 8192);

static c4_status_t get_beacon_header(prover_ctx_t* ctx, bytes32_t block_hash, json_t* header) {
  return cl_get_header_message_by_root(ctx, block_hash, header);
}

static void verify_proof(char* name, bytes32_t leaf, bytes32_t root, bytes_t proof, gindex_t gindex) {
  bytes32_t out = {0};
  ssz_verify_single_merkle_proof(proof, leaf, gindex, out);
  buffer_t debug = {0};
  bprintf(&debug, "%s\n-leaf :0x%b\n", name, bytes(leaf, 32));
  bprintf(&debug, "-gidx :%l\n", gindex);
  bprintf(&debug, "-root :0x%b\n", bytes(root, 32));
  bprintf(&debug, "-res  :0x%b\n", bytes(out, 32));
  fbprintf(stdout, "%s\n", (char*) debug.data.data);
  safe_free(debug.data.data);
}

static c4_status_t check_historic_proof_header(prover_ctx_t* ctx, blockroot_proof_t* block_proof, eth_block_t* src_block) {
  if (memcmp(src_block->beacon.data_block_root, src_block->beacon.sign_parent_root, 32) == 0) return C4_SUCCESS;
  json_t    proof_header  = {0};
  json_t    header        = {0};
  bytes32_t root          = {0};
  buffer_t  proof_headers = {0};
  bytes32_t header_data   = {0};
  buffer_t  header_buf    = stack_buffer(header_data);
  buffer_t  root_buf      = stack_buffer(root);
  buffer_t  proof         = {0};
  TRY_ASYNC(get_beacon_header(ctx, src_block->beacon.sign_parent_root, &header));
  json_get_bytes(header, "parent_root", &root_buf);
  proof_header = header;

  for (int i = 0; i <= MAX_HISTORIC_PROOF_HEADER_DEPTH; i++) {
    if (i == MAX_HISTORIC_PROOF_HEADER_DEPTH) {
      buffer_free(&proof_headers);
      THROW_ERROR("Max header limit reached!");
    }

    if (memcmp(root, src_block->beacon.data_block_root, 32) == 0) break;
    TRY_ASYNC_CATCH(get_beacon_header(ctx, root, &header), buffer_free(&proof));
    json_get_bytes(header, "parent_root", &root_buf);
    buffer_add_le(&proof, json_get_uint64(header, "slot"), 8);
    buffer_add_le(&proof, json_get_uint64(header, "proposer_index"), 8);
    buffer_append(&proof, json_get_bytes(header, "state_root", &header_buf));
    buffer_append(&proof, json_get_bytes(header, "body_root", &header_buf));
    eth_cu_add(ctx, CU_HISTORIC_HEADER_HOP); // each successful hop in the header chain
  }

  block_proof->sync_aggregate = src_block->beacon.sync_aggregate;
  block_proof->historic_proof = proof.data.len ? bytes_dup(proof.data) : bytes(NULL, 0);
  buffer_reset(&proof);
  buffer_add_le(&proof, json_get_uint64(proof_header, "slot"), 8);
  buffer_add_le(&proof, json_get_uint64(proof_header, "proposer_index"), 8);
  buffer_append(&proof, json_get_bytes(proof_header, "parent_root", &header_buf));
  buffer_append(&proof, json_get_bytes(proof_header, "state_root", &header_buf));
  buffer_append(&proof, json_get_bytes(proof_header, "body_root", &header_buf));

  block_proof->proof_header = proof.data;
  block_proof->type         = HISTORIC_PROOF_HEADER;
  return C4_SUCCESS;
}

static c4_status_t get_historical_summaries(prover_ctx_t* ctx, eth_block_t* block, json_t* history_proof) {
  return cl_get_historical_summaries(ctx, ssz_get(&block->beacon.cl_header, "stateRoot").bytes, history_proof);
}

#ifdef TEST
c4_status_t c4_test_get_historical_summaries(prover_ctx_t* ctx, eth_block_t* block, json_t* history_proof) {
  return get_historical_summaries(ctx, block, history_proof);
}
#endif

static uint64_t sync_block_period(const syncdata_state_t* sync) {
  return sync->block_period ? sync->block_period : sync->required_period;
}

static uint64_t sync_head_or_threshold(const syncdata_state_t* sync, uint64_t head_period) {
  if (head_period) return head_period;
  return sync->oldest_period ? sync->oldest_period : sync->post_sync_period;
}

static uint64_t lcu_fetch_start(const syncdata_state_t* sync) {
  return sync->lcu_start_period ? sync->lcu_start_period : sync->newest_period;
}

bool c4_sync_has_period(const syncdata_state_t* sync, uint64_t period) {
  if (!sync || !period) return false;
  bool any = false;
  for (int i = 0; i < MAX_SYNC_PERIODS; i++) {
    if (!sync->periods[i]) continue;
    any = true;
    if ((uint64_t) sync->periods[i] == period) return true;
  }
  if (any) return false;
  if (sync->oldest_period && period == sync->oldest_period) return true;
  if (sync->newest_period && period == sync->newest_period) return true;
  return false;
}

uint64_t c4_sync_best_anchor(const syncdata_state_t* sync, uint64_t block_period) {
  if (!sync || !block_period) return 0;
  uint64_t best = 0;
  bool     any  = false;
  for (int i = 0; i < MAX_SYNC_PERIODS; i++) {
    uint64_t p = sync->periods[i];
    if (!p) continue;
    any = true;
    if (p <= block_period && p > best) best = p;
  }
  if (any) return best;
  if (sync->oldest_period && sync->oldest_period <= block_period) return sync->oldest_period;
  return 0;
}

bool c4_needs_historic_direct(const syncdata_state_t* sync, uint64_t head_period, bool marker_ready) {
  if (!sync || !marker_ready) return false;
  uint64_t block_period = sync_block_period(sync);
  if (!block_period) return false;
  if (c4_sync_has_period(sync, block_period)) return false;
  uint64_t threshold = sync_head_or_threshold(sync, head_period);
  return threshold != 0 && block_period < threshold;
}

c4_historic_plan_t c4_plan_blockroot_proof(const syncdata_state_t* sync, uint64_t head_period, bool marker_ready,
                                           uint64_t* out_required, uint64_t* out_lcu_start) {
  uint64_t           block_period = sync ? sync_block_period(sync) : 0;
  uint64_t           required     = block_period;
  uint64_t           lcu_start    = 0;
  c4_historic_plan_t plan         = C4_HISTORIC_PLAN_LCU_FORWARD;

  if (!sync || !block_period) {
    if (out_required) *out_required = required;
    if (out_lcu_start) *out_lcu_start = 0;
    return C4_HISTORIC_PLAN_SYNC_AGGREGATE;
  }

  if (c4_sync_has_period(sync, block_period)) {
    plan = C4_HISTORIC_PLAN_SYNC_AGGREGATE;
  }
  else if (head_period && block_period >= head_period) {
    plan = C4_HISTORIC_PLAN_LCU_FORWARD;
  }
  else if (c4_needs_historic_direct(sync, head_period, marker_ready)) {
    uint64_t head = sync_head_or_threshold(sync, head_period);
    if (head > required) required = head;
    plan = C4_HISTORIC_PLAN_HISTORIC;
  }
  else {
    uint64_t anchor = c4_sync_best_anchor(sync, block_period);
    if (anchor && anchor < block_period) {
      lcu_start = anchor;
      plan      = C4_HISTORIC_PLAN_LCU_GAP;
    }
    else if ((sync->oldest_period && block_period < sync->oldest_period) ||
             (!sync->oldest_period && sync->post_sync_period && block_period < sync->post_sync_period)) {
      plan = C4_HISTORIC_PLAN_ERROR;
    }
    else {
      plan = C4_HISTORIC_PLAN_LCU_FORWARD;
    }
  }

  if (out_required) *out_required = required;
  if (out_lcu_start) *out_lcu_start = lcu_start;
  return plan;
}

static c4_status_t check_historic_proof_direct(prover_ctx_t* ctx, blockroot_proof_t* block_proof, eth_block_t* src_block) {
  uint64_t            slot          = src_block->slot;
  c4_status_t         status        = C4_SUCCESS;
  eth_block_t         block         = {0};
  json_t              history_proof = {0};
  uint8_t             tmp[200]      = {0};
  buffer_t            buf           = stack_buffer(tmp);
  buffer_t            buf2          = stack_buffer(tmp);
  const chain_spec_t* chain         = c4_eth_get_chain_spec(ctx->chain_id);
  bytes_t             blocks        = {0};

  if (chain == NULL) THROW_ERROR("unsupported chain id!");
  // A historic-direct proof needs the server-side period_store (blocks.ssz + summaries),
  // so CHAIN_STORE is required. We intentionally no longer bail out when the client has no
  // state: a fresh client that requests a block older than the (finalized) period it is
  // about to sync to must also receive a historical_summaries proof -- otherwise it would
  // need the block's own, older sync committee (which the finalized-anchored CheckpointProof
  // cannot vouch for).
  if (!(ctx->flags & C4_PROVER_FLAG_CHAIN_STORE)) return C4_SUCCESS;
  uint64_t block_period = block_proof->sync.block_period ? block_proof->sync.block_period : block_proof->sync.required_period;
  if (!c4_needs_historic_direct(&block_proof->sync, block_proof->sync.head_period, block_proof->sync.marker_ready))
    return C4_SUCCESS;

  // Historic-direct path: the actual sub-requests below are billed via their
  // respective helpers; this constant covers the server-side composition work
  // (summary list build, gindex math, proof concatenation, hash_tree_root).
  eth_cu_add(ctx, CU_HISTORIC_DIRECT);

  TRY_ASYNC(c4_beacon_get_block_for_eth(ctx, json_parse("\"latest\""), &block)); // we get the latest because we know for latest we get the a proof for the state. Older sztates are not stored
  TRY_ADD_ASYNC(status, get_historical_summaries(ctx, &block, &history_proof));
  TRY_ADD_ASYNC(status, c4_send_internal_request(ctx, bprintf(&buf2, C4_PS_INTERNAL_PREFIX "%d/" C4_PS_BLOCKS_SSZ, block_period), NULL, 0, &blocks)); // get the blockd
  TRY_ASYNC(status);                                                                                                                                  // finish requests before continuing

  // Route through `c4_chain_fork_activation_epoch` so the Beacon-API fork-schedule
  // overlay wins over the built-in `fork_epochs` table (otherwise a Capella
  // activation refreshed from the Beacon node would be ignored here and the
  // summary index computed against a stale offset). The helper also walks
  // defensively, so a plugin-registered chain with a shorter `fork_epochs`
  // cannot cause an out-of-bounds read.
  uint64_t capella_epoch = c4_chain_fork_activation_epoch(chain->chain_id, C4_FORK_CAPELLA);
  if (capella_epoch == NOT_ASSIGNED_YET) THROW_ERROR("historic-direct proof requires Capella to be scheduled");
  uint32_t offset_period = (uint32_t) (capella_epoch >> chain->epochs_per_period_bits);
  json_t   data          = json_get(history_proof, "data"); // the main json-object
  uint32_t summary_idx   = block_period - offset_period;    // index starting from the Capella fork, where the first HistoricalSummary was appended.
  uint32_t block_idx     = slot % 8192;                     // idx within the period
  // Sub-gindexes for the two SSZ sub-proofs we construct below. `historical_summaries`
  // remains a classical `List[HistoricalSummary, HISTORICAL_ROOTS_LIMIT]` (EIP-7688 keeps
  // it non-progressive), so both are fork-independent. The combined proof gindex is
  // resolved via `c4_historic_block_gindex` (single source of truth for both prover and
  // verifier) so a manipulated gindex cannot smuggle in a different BeaconState field.
  gindex_t  period_gidx = ssz_gindex(&SUMMARIES, 2, summary_idx, "block_summary_root"); // gindex of the single summary-object we need to proof
  gindex_t  block_gidx  = ssz_gindex(&BLOCKS, 1, block_idx);
  ssz_ob_t  blocks_ob   = {.bytes = blocks, .def = &BLOCKS};
  // The blocks file is a response like any other: it must hold exactly 8192 roots before
  // ssz_create_proof() hashes it as a fixed-size vector.
  if (!ssz_is_valid(blocks_ob, true, &ctx->state)) return C4_ERROR;
  buffer_t  full_proof  = {0};
  buffer_t  list_data   = {0};
  bytes32_t root        = {0};
  bytes32_t body_root   = {0};
  bytes32_t blocks_root = {0};

  // create summary-list
  json_for_each_value(json_get(data, "historical_summaries"), entry) {
    buffer_append(&list_data, json_get_bytes(entry, "block_summary_root", &buf));
    buffer_append(&list_data, json_get_bytes(entry, "state_summary_root", &buf));
  }

  // create the proofs (two genuinely separate single-leaf proofs)
  ssz_ob_t summaries_ob = {.bytes = list_data.data, .def = &SUMMARIES};
  eth_cu_add(ctx, 2 * CU_SSZ_PROOF);
  bytes_t  block_idx_proof        = ssz_create_proof(blocks_ob, blocks_root, block_gidx);
  bytes_t  period_idx_proof       = ssz_create_proof(summaries_ob, root, period_gidx);
  bytes_t  block_root_expected    = ssz_at(blocks_ob, block_idx).bytes;
  ssz_ob_t summary_ob             = ssz_at(summaries_ob, summary_idx);
  bytes_t  blocks_root_in_summary = ssz_get(&summary_ob, "block_summary_root").bytes;

  // The Beacon node decides how many summaries it returns; too few leave summary_ob empty.
  if (blocks_root_in_summary.len != 32 || block_root_expected.len != 32 || memcmp(blocks_root, blocks_root_in_summary.data, 32) != 0) {
    log_info("block_root_expected: 0x%b", block_root_expected);
    log_info("blocks_root1: 0x%b", bytes(blocks_root, 32));
    log_info("blocks_root_in_summary: 0x%b", blocks_root_in_summary);

    safe_free(block_idx_proof.data);
    safe_free(period_idx_proof.data);
    safe_free(list_data.data.data);
    THROW_ERROR("blocks_root mismatch");
  }

  // combine the proofs
  buffer_append(&full_proof, block_idx_proof);
  buffer_append(&full_proof, period_idx_proof);               // add the proof from summary to the root of the list.
  json_for_each_value(json_get(data, "proof"), entry)         // add the proof from the root of the list to the root of the state.
      buffer_append(&full_proof, json_as_bytes(entry, &buf)); // as provided by lodestar

  // calc header
  // Combined proof gindex resolved through the shared helper. The verifier will
  // compute the exact same value from `chain_id`, `block.slot` (of the target
  // header) and `state_slot` (of the anchoring `signed_header`, which for the
  // direct path is the same `block.slot` we hand in as `proof_header` below).
  block_proof->historic_proof = full_proof.data;
  block_proof->gindex         = c4_historic_block_gindex(ctx->chain_id, slot, block.slot);
  block_proof->sync_aggregate = block.beacon.sync_aggregate;
  block_proof->proof_header   = bytes(safe_malloc(112), 112);
  block_proof->type           = HISTORIC_PROOF_DIRECT;
  memcpy(block_proof->proof_header.data, block.beacon.cl_header.bytes.data, 112 - 32);
  memcpy(block_proof->proof_header.data + 112 - 32, block.beacon.cl_body_root, 32);

  safe_free(block_idx_proof.data);
  safe_free(period_idx_proof.data);
  safe_free(list_data.data.data);

  return C4_SUCCESS;
}

void ssz_add_header_proof(ssz_builder_t* builder, eth_block_t* block_data, blockroot_proof_t block_proof) {
  ssz_builder_t bp             = ssz_builder_for_def(ssz_get_def(builder->def, "clHeaderProof")->def.container.elements + block_proof.type);
  ssz_ob_t      sync_aggregate = block_proof.sync_aggregate;

  switch (block_proof.type) {
    case HISTORIC_PROOF_HEADER:
      ssz_add_bytes(&bp, "headers", block_proof.historic_proof);
      ssz_add_bytes(&bp, "header", block_proof.proof_header);
      break;

    case HISTORIC_PROOF_DIRECT: {
      ssz_add_bytes(&bp, "proof", block_proof.historic_proof);
      ssz_add_bytes(&bp, "header", block_proof.proof_header);
      ssz_add_uint64(&bp, (uint64_t) block_proof.gindex);
      break;
    }
    case HISTORIC_PROOF_NONE:
      sync_aggregate = block_data->beacon.sync_aggregate;
      break;

    case HISTORIC_PROOF_FINALIZED:
      // This container stores the aggregate before the attested header. The other
      // variants append it after their own fields, so this case finishes the builder.
      // The branch bytes are whatever the caller stored. Finalized uses finalityBranch.
      // Safe stores the Lodestar branch of current_justified_checkpoint.root and
      // still writes this same container.
      ssz_add_bytes(&bp, "sync_committee_bits", ssz_get(&sync_aggregate, "syncCommitteeBits").bytes);
      ssz_add_bytes(&bp, "sync_committee_signature", ssz_get(&sync_aggregate, "syncCommitteeSignature").bytes);
      ssz_add_bytes(&bp, "header", block_proof.proof_header);
      ssz_add_bytes(&bp, "proof", block_proof.historic_proof);
      ssz_add_builders(builder, "clHeaderProof", bp);
      return;
  }
  ssz_add_bytes(&bp, "sync_committee_bits", ssz_get(&sync_aggregate, "syncCommitteeBits").bytes);
  ssz_add_bytes(&bp, "sync_committee_signature", ssz_get(&sync_aggregate, "syncCommitteeSignature").bytes);

  ssz_add_builders(builder, "clHeaderProof", bp);
}

void c4_free_block_proof(blockroot_proof_t* block_proof) {
  if (block_proof->type == HISTORIC_PROOF_NONE) return;
  safe_free(block_proof->historic_proof.data);
  safe_free(block_proof->proof_header.data);
}

// Wraps a raw bootstrap SSZ blob in a typed ssz_ob_t after fork detection +
// SSZ validation. Used for both the primary (beacon-served) and fallback
// (self-built) paths so the two share exactly the same validation.
static c4_status_t decode_bootstrap_bytes(prover_ctx_t* ctx, bytes_t raw, ssz_ob_t* out_bootstrap, data_request_t* req) {
  ssz_ob_t  result = {.bytes = raw, .def = NULL};
  fork_id_t fork   = c4_eth_get_fork_for_lcb(ctx->chain_id, result.bytes);
  if (fork == 0) THROW_ERROR("Invalid bootstrap data: cannot determine fork!");
  // Single source of truth for fork -> bootstrap container mapping.
  result.def = eth_get_light_client_bootstrap(fork);
  if (!result.def) THROW_ERROR("Invalid bootstrap data: unsupported fork!");
  if (!(req && req->validated)) {
    if (!ssz_is_valid(result, true, &ctx->state)) THROW_ERROR("Invalid bootstrap data!");
    if (req) req->validated = true;
  }
  *out_bootstrap = result;
  return C4_SUCCESS;
}

// Cache key for a self-built fallback bootstrap. The prefix keeps it distinct
// from other cache entries that key by 32-byte root (e.g. `ELH_` in
// beacon.c) so lookups cannot collide.
static void bootstrap_fallback_cache_key(bytes32_t header_root, bytes32_t out_key) {
  memcpy(out_key, "BSTR", 4);
  memcpy(out_key + 4, header_root + 4, 28);
}

// Fetch and SSZ-validate a LightClientBootstrap for an explicit beacon block root.
//
// Preferred path: `eth/v1/beacon/light_client/bootstrap/{block_root}` on the
// beacon node. Beacon clients typically only serve this endpoint for a small
// window around the current finalized checkpoint (Lodestar keeps the state for
// the newest finalized checkpoint in-memory; older roots return 404/500). When
// the beacon node cannot serve the requested root we fall back to building
// the bootstrap locally from a Lodestar CompactMultiProof state proof for the
// SyncCommittee sub-tree (see `c4_create_gloas_bootstrap_by_root`).
//
// The self-built bootstrap does NOT live in the primary request's response
// buffer -- we cache it via `c4_state_cache_set` so ownership transfers to the
// prover state and it is freed together with `ctx` (mirroring how a beacon-
// served bootstrap is owned by its `data_request_t.response`).
static c4_status_t fetch_bootstrap_by_root(prover_ctx_t* ctx, bytes32_t header_root, ssz_ob_t* out_bootstrap) {
  bytes32_t fallback_key = {0};
  bootstrap_fallback_cache_key(header_root, fallback_key);

  // 1) Fallback cache hit -> reuse the previously built bootstrap.
  //    Once we go into the fallback path we always land here in follow-up
  //    iterations, so a single `c4_state_cache_get` lookup replaces the
  //    "fallback marker" bookkeeping.
  bytes_t cached_fallback = c4_state_cache_get(&ctx->state, fallback_key);
  if (cached_fallback.data)
    return decode_bootstrap_bytes(ctx, cached_fallback, out_bootstrap, NULL);

  // 2) Try the primary beacon endpoint. Use the non-throwing variant so a
  //    404 / regen error does not abort the whole prover run -- we want to
  //    catch it and switch to the Lodestar self-build fallback (when the
  //    operator opted in via C4_PROVER_FLAG_LODESTAR).
  char     path[200] = {0};
  buffer_t path_buf  = stack_buffer(path);
  bprintf(&path_buf, "eth/v1/beacon/light_client/bootstrap/0x%x", bytes(header_root, 32));

  data_request_t* primary_req = NULL;
  c4_status_t     st          = c4_send_beacon_ssz_no_throw(ctx, path, NULL, DEFAULT_TTL, &primary_req);
  if (st == C4_PENDING) return C4_PENDING;
  if (st == C4_SUCCESS) return decode_bootstrap_bytes(ctx, primary_req->response, out_bootstrap, primary_req);

  // st == C4_ERROR: the request layer left `ctx->state.error` untouched, so
  // we can decide locally whether to fall back or to surface the error.
  if (!(ctx->flags & C4_PROVER_FLAG_LODESTAR)) {
    // No fallback available. Preserve the concrete primary-request cause
    // so the operator sees "HTTP 404 ..." rather than just a meta-hint.
    THROW_ERROR_WITH("beacon bootstrap failed and Lodestar fallback disabled: %s",
                     primary_req && primary_req->error ? primary_req->error : "unknown error");
  }

  // 3) Fallback: self-build the Gloas bootstrap from a state proof. May
  //    return C4_PENDING for its own beacon/lodestar round-trips.
  bytes_t     built_ssz = NULL_BYTES;
  c4_status_t fb        = c4_create_gloas_bootstrap_by_root(ctx, header_root, &built_ssz);
  if (fb != C4_SUCCESS) return fb;

  // 4) Cache the built bytes so `c4_state_free` releases them together with
  //    the prover context. `c4_state_cache_set` takes ownership of
  //    `built_ssz.data`.
  bytes_t cached = c4_state_cache_set(&ctx->state, fallback_key, built_ssz);
  return decode_bootstrap_bytes(ctx, cached, out_bootstrap, NULL);
}

static c4_status_t fetch_bootstrap_data(prover_ctx_t* ctx, syncdata_state_t* sync_data, ssz_ob_t* bootstrap) {
  if (!sync_data->checkpoint) return C4_SUCCESS;
  return fetch_bootstrap_by_root(ctx, sync_data->checkpoint, bootstrap);
}

// Build the ETH_CHECKPOINT_PROOF SSZ object. On success the caller owns
// `out->bytes.data` (must safe_free after use).
//
// `branch` is a fixed-depth VECTOR in both sources (bootstrap
// `currentSyncCommitteeBranch`: 5 for Deneb, 6 for Electra; light-client update
// `nextSyncCommitteeBranch` has the same depth, because the two gindices are
// neighbours). The CheckpointProof's `proof` is a LIST to keep one container
// valid across forks. The on-wire byte layout is identical (concatenated
// 32-byte chunks), so we copy the raw branch bytes through.
static ssz_ob_t build_checkpoint_proof_from(bytes_t beacon, bytes_t aggregate, bytes_t branch) {
  ssz_builder_t bp = ssz_builder_for_def(eth_ssz_verification_type(ETH_SSZ_VERIFY_CHECKPOINT_PROOF));
  ssz_add_bytes(&bp, "header", beacon);
  ssz_add_bytes(&bp, "aggregate_pubkey", aggregate);
  ssz_add_bytes(&bp, "proof", branch);
  return ssz_builder_to_bytes(&bp);
}

static ssz_ob_t build_checkpoint_proof_ob(ssz_ob_t bootstrap) {
  ssz_ob_t header           = ssz_get(&bootstrap, "header");
  ssz_ob_t beacon           = ssz_get(&header, "beacon");
  ssz_ob_t current_sync     = ssz_get(&bootstrap, "currentSyncCommittee");
  ssz_ob_t aggregate_pubkey = ssz_get(&current_sync, "aggregatePubkey");
  ssz_ob_t branch           = ssz_get(&bootstrap, "currentSyncCommitteeBranch");
  return build_checkpoint_proof_from(beacon.bytes, aggregate_pubkey.bytes, branch.bytes);
}

// Hash `SyncCommittee.pubkeys` the same way the verifier hashes the ZK pubkeys,
// so the prover can refuse a checkpoint that cannot match.
static void hash_sync_committee_pubkeys(ssz_ob_t committee, bytes32_t out) {
  ssz_ob_t pubkeys = ssz_get(&committee, "pubkeys");
  ssz_hash_tree_root(pubkeys, out);
}

// Fetch the current finalized BeaconBlock, then a LightClientBootstrap for its
// block_root, and build the slim CheckpointProof from it. On success the caller
// owns `out->bytes.data`. Used by both the ZK and LC sync-data paths so they
// share the same async sequencing and avoid duplicated fin-block roundtrips.
static c4_status_t fetch_finalized_checkpoint_proof(prover_ctx_t* ctx, ssz_ob_t* out) {
  eth_block_t fin       = {0};
  ssz_ob_t    bootstrap = {0};
  TRY_ASYNC(c4_beacon_get_block_for_eth(ctx, json_parse("\"finalized\""), &fin));
  if (fin.proof_type != C4_BLOCK_PROOF_TYPE_BEACON)
    THROW_ERROR("finalized checkpoint requires beacon proof data");
  TRY_ASYNC(fetch_bootstrap_by_root(ctx, fin.beacon.data_block_root, &bootstrap));
  *out = build_checkpoint_proof_ob(bootstrap);
  return C4_SUCCESS;
}

// Decode the single Beacon-API `light_client/updates` entry in `wire`.
// `out` aliases `wire`; the caller must not free it.
static c4_status_t parse_single_light_client_update(prover_ctx_t* ctx, bytes_t wire, ssz_ob_t* out) {
  if (wire.len < UPDATE_PREFIX_SIZE)
    THROW_ERROR("light client update: response shorter than one prefix");
  uint64_t length = uint64_from_le(wire.data);
  // `length` covers the 4-byte fork digest plus the SSZ payload. Anything other
  // than exactly one such entry is not the `count=1` body this path asked for.
  if (length < SSZ_OFFSET_SIZE || (uint64_t) SSZ_LENGTH_SIZE + length != (uint64_t) wire.len)
    THROW_ERROR("light client update: expected exactly one update");

  bytes_t   fork_digest = bytes(wire.data + SSZ_LENGTH_SIZE, SSZ_OFFSET_SIZE);
  bytes_t   payload     = bytes(wire.data + UPDATE_PREFIX_SIZE, (uint32_t) (length - SSZ_OFFSET_SIZE));
  fork_id_t fork        = c4_eth_fork_from_digest(ctx->chain_id, fork_digest.data);
  ssz_ob_t  update      = {.bytes = payload, .def = eth_get_light_client_update(fork)};
  if (!update.def)
    THROW_ERROR_WITH(C4_ETH_UNKNOWN_LCU_FORK_FMT, fork_digest, c4_client_version);
  if (!ssz_is_valid(update, true, &ctx->state))
    THROW_ERROR("invalid light client update");
  *out = update;
  return C4_SUCCESS;
}

// Checkpoint for a ZK sync proof of `required_period`.
//
// When the finalized head is already in that period, the proof is the
// bootstrap `currentSyncCommittee` of the finalized header (same object the
// light-client path uses). During the first epochs of a period the finalized
// head is still in the previous period, so that committee is the one before
// the keys the ZK proof carries. Those keys are `nextSyncCommittee` of the
// light client update for the finalized period. The attested header of that
// update can sit at the beginning of the previous period; checkpointz often
// no longer serves it, and the verifier's beacon-api fallback does.
//
// On success the caller owns `out->bytes.data`. `committee_pubkeys_root` is
// `hash_tree_root` of the committee pubkeys the branch authenticates.
static c4_status_t fetch_zk_checkpoint_proof(prover_ctx_t* ctx, uint64_t required_period, ssz_ob_t* out, bytes32_t committee_pubkeys_root) {
  const chain_spec_t* spec = c4_eth_get_chain_spec(ctx->chain_id);
  if (!spec) THROW_ERROR("zk checkpoint proof requires a chain spec");

  eth_block_t fin = {0};
  TRY_ASYNC(c4_beacon_get_block_for_eth(ctx, json_parse("\"finalized\""), &fin));
  if (fin.proof_type != C4_BLOCK_PROOF_TYPE_BEACON)
    THROW_ERROR("finalized checkpoint requires beacon proof data");

  uint64_t fin_period = period_for_slot(fin.slot, spec);
  if (fin_period == required_period) {
    ssz_ob_t bootstrap = {0};
    TRY_ASYNC(fetch_bootstrap_by_root(ctx, fin.beacon.data_block_root, &bootstrap));
    ssz_ob_t current_sync = ssz_get(&bootstrap, "currentSyncCommittee");
    hash_sync_committee_pubkeys(current_sync, committee_pubkeys_root);
    *out = build_checkpoint_proof_ob(bootstrap);
    return C4_SUCCESS;
  }
  if (fin_period + 1 != required_period)
    THROW_ERROR_WITH("zk checkpoint proof: finalized period %l is not the sync period %l or the one before it", fin_period, required_period);

  bytes_t updates = NULL_BYTES;
  TRY_ASYNC(c4_fetch_client_updates(ctx, fin_period, 1, &updates));
  ssz_ob_t update = {0};
  TRY_ASYNC(parse_single_light_client_update(ctx, updates, &update));

  ssz_ob_t attested        = ssz_get(&update, "attestedHeader");
  ssz_ob_t beacon          = ssz_get(&attested, "beacon");
  ssz_ob_t next_sync       = ssz_get(&update, "nextSyncCommittee");
  ssz_ob_t aggregate       = ssz_get(&next_sync, "aggregatePubkey");
  ssz_ob_t branch          = ssz_get(&update, "nextSyncCommitteeBranch");
  uint64_t attested_slot   = ssz_get_uint64(&beacon, "slot");
  uint64_t attested_period = period_for_slot(attested_slot, spec);
  if (attested_period != fin_period)
    THROW_ERROR("zk checkpoint proof: light client update is not attested in the finalized period");
  if (beacon.bytes.len != 112 || aggregate.bytes.len != 48 || branch.bytes.len == 0 || (branch.bytes.len % 32) != 0)
    THROW_ERROR("zk checkpoint proof: malformed light client update");

  hash_sync_committee_pubkeys(next_sync, committee_pubkeys_root);
  *out = build_checkpoint_proof_from(beacon.bytes, aggregate.bytes, branch.bytes);
  return C4_SUCCESS;
}

c4_status_t c4_fetch_client_updates(prover_ctx_t* ctx, uint64_t start_period, uint32_t count, bytes_t* out_data) {
  if (!out_data) THROW_ERROR("c4_fetch_client_updates: out_data must not be NULL");
  *out_data = NULL_BYTES;

  char query[100] = {0};
  sbprintf(query, "start_period=%l&count=%d", start_period, count);

  // Period store: `lcu_updates` concatenates cached `lcu.ssz` files and
  // fills a gap with its own `count=1` beacon request. Do not replace a
  // failure with one `count=N` beacon call. Nodes may return fewer updates
  // than `count`, and the proof builder uses `count` as the SSZ list length.
  // `_no_throw` leaves `ctx->state.error` unset; the message is copied below.
  if (ctx->flags & C4_PROVER_FLAG_CHAIN_STORE) {
    data_request_t* internal_req = NULL;
    c4_status_t     st           = c4_send_internal_request_no_throw(ctx, "lcu_updates", query, 0, &internal_req);
    if (st == C4_PENDING) return C4_PENDING;
    if (st == C4_SUCCESS && internal_req && internal_req->response.len >= UPDATE_PREFIX_SIZE) {
      *out_data = internal_req->response;
      return C4_SUCCESS;
    }
    const char* why = (internal_req && internal_req->error) ? internal_req->error : "lcu_updates returned no usable light client updates";
    log_warn("historic_proof: lcu_updates failed, not requesting the full range from a beacon node: %s", why);
    THROW_ERROR_WITH("lcu_updates failed: %s", why);
  }

  ssz_ob_t result = {0};
  TRY_ASYNC(c4_send_beacon_ssz(ctx, "eth/v1/beacon/light_client/updates", query, NULL, DEFAULT_TTL, &result, NULL));
  *out_data = result.bytes;
  return C4_SUCCESS;
}

static c4_status_t fetch_updates_data(prover_ctx_t* ctx, syncdata_state_t* sync_data, ssz_builder_t* updates) {
  uint64_t start = lcu_fetch_start(sync_data);
  if (sync_data->required_period <= start) return C4_SUCCESS;
  uint32_t count          = (uint32_t) (sync_data->required_period - start);
  bytes_t  client_updates = {0};
  TRY_ASYNC(c4_fetch_client_updates(ctx, start, count, &client_updates));

  if (!updates) return C4_SUCCESS;

  uint32_t got    = 0;
  uint64_t length = 0;
  for (uint32_t pos = 0; pos + UPDATE_PREFIX_SIZE < client_updates.len; pos += length + SSZ_LENGTH_SIZE) {
    uint32_t data_offset        = pos + SSZ_LENGTH_SIZE + SSZ_OFFSET_SIZE;
    uint32_t data_length_offset = SSZ_OFFSET_SIZE;
    length                      = uint64_from_le(client_updates.data + pos);

    if (length < data_length_offset ||
        pos + SSZ_LENGTH_SIZE + length > client_updates.len ||
        pos + SSZ_LENGTH_SIZE + length < pos) {
      // The caller frees only the checkpoint proof. This builder is ours.
      ssz_builder_free(updates);
      THROW_ERROR("invalid light client update length");
    }

    bytes_t   client_update_bytes = bytes(client_updates.data + data_offset, length - data_length_offset);
    bytes_t   fork_digest         = bytes(client_updates.data + pos + SSZ_LENGTH_SIZE, 4);
    fork_id_t fork                = c4_eth_fork_from_digest(ctx->chain_id, fork_digest.data);
    ssz_ob_t  update              = {.bytes = client_update_bytes, .def = eth_get_light_client_update(fork)};
    if (!update.def) {
      ssz_builder_free(updates);
      THROW_ERROR_WITH(C4_ETH_UNKNOWN_LCU_FORK_FMT, fork_digest, c4_client_version);
    }

    bytes_t prefixed = bytes(safe_malloc(update.bytes.len + 1), update.bytes.len + 1);
    memcpy(prefixed.data + 1, update.bytes.data, update.bytes.len);
    // Union tag for `C4_ETH_SYNCDATA_UPDATE_UNION`:
    //   0 = DenepLightClientUpdate, 1 = ElectraLightClientUpdate (also used for Fulu),
    //   2 = GloasLightClientUpdate.
    uint8_t union_tag = 0;
    if (fork >= C4_FORK_GLOAS)
      union_tag = 2;
    else if (fork >= C4_FORK_ELECTRA)
      union_tag = 1;
    prefixed.data[0] = union_tag;
    ssz_add_dynamic_list_bytes(updates, count, prefixed);
    safe_free(prefixed.data);
    got++;
  }

  // Offsets were written for `count` elements. A shorter beacon body would
  // make the verifier read past the list. Do not repair the offsets: the
  // missing updates would still leave a gap in the sync chain.
  if (got != count) {
    ssz_builder_free(updates);
    log_warn("historic_proof: light client updates starting at period %l: expected %d, got %d", start, count, got);
    THROW_ERROR_WITH("light client updates: expected %d, got %d", count, got);
  }

  return C4_SUCCESS;
}

c4_status_t c4_get_syncdata_proof(prover_ctx_t* ctx, syncdata_state_t* sync_data, ssz_builder_t* builder) {
  // A chain hook (Arbitrum batch poster) owns sync_data when it sets the builder
  // or returns pending/error. An empty success leaves the Ethereum path below.
  c4_sync_data_fn sync_fn = c4_sync_data_prover_fn(c4_chain_type(ctx->chain_id));
  if (sync_fn) {
    c4_status_t sync_status = sync_fn(ctx, builder);
    if (sync_status != C4_SUCCESS || builder->def) return sync_status;
  }
  // The block was proven by an L1 prover response (EEZ). That prover already built the
  // sync data for the client state we forwarded, so we pass its variant through as is.
  // This must happen before the flag checks below: the flags describe what *this* prover
  // would fetch, not what the L1 prover already delivered.
  // The L1 prover is the only source of sync data for such a block. When it delivered
  // none (the client is already in sync) the proof carries none either: this chain has
  // no consensus layer, so nothing below (LC updates, ZK proof, period store) applies.
  if (sync_data->l1_sync_data.def) {
    if (sync_data->l1_sync_data.def->type != SSZ_TYPE_NONE && sync_data->l1_sync_data.bytes.len) {
      builder->def = sync_data->l1_sync_data.def;
      buffer_append(&builder->fixed, sync_data->l1_sync_data.bytes);
    }
    return C4_SUCCESS;
  }
  // nothing to be done - no data to be added.
  if (ctx->flags & C4_PROVER_FLAG_HYBRID) return C4_SUCCESS; // no need to handle this for hybrid mode.
  if ((ctx->flags & C4_PROVER_FLAG_INCLUDE_SYNC) == 0 && !(ctx->flags & C4_PROVER_FLAG_ZK_PROOF)) return C4_SUCCESS;
  // Groth16 on BN254 is not a second factor. Existing clients checkpointz-check a sync
  // proof only when `c4_eth_wsp_exceeded` is true, so a shorter gap is served as light
  // client updates (BLS) instead. A long gap without the chain store still cannot build
  // a ZK proof and keeps the previous result: no sync section.
  bool want_zk = false;
  if (ctx->flags & C4_PROVER_FLAG_ZK_PROOF) {
    const chain_spec_t* spec = c4_eth_get_chain_spec(ctx->chain_id);
    if (sync_data->newest_period == 0 && sync_data->checkpoint_period == 0)
      want_zk = c4_eth_wsp_exceeded(spec, 0, sync_data->required_period);
    else if (sync_data->newest_period && sync_data->newest_period < sync_data->required_period)
      want_zk = c4_eth_wsp_exceeded(spec, sync_data->newest_period, sync_data->required_period);
  }
  if (want_zk) {
    if ((ctx->flags & C4_PROVER_FLAG_CHAIN_STORE) == 0) return C4_SUCCESS;
    // we need a zk_proof (if available) for the required period. Always `ZKSyncDataV6`
    // (union index 2, 356-byte Groth16). The builder layout AND the union selector
    // are derived from this def, so it must match the read def used in
    // `c4_fetch_zk_proof_data`.
    builder->def             = eth_ssz_verification_type(ETH_SSZ_VERIFY_ZK_SYNCDATA);
    zk_proof_data_t zk_proof = {0};
    eth_cu_add(ctx, CU_ZK_PROOF_INCLUDE); // ZK proof attached to the sync section

    // The witness-key path keeps the original headerChain checkpoint embedded in
    // `zk_proof.ssz` because the witness BLS signatures vouch for the signed header
    // directly. Without witness keys we anchor the sync committee instead against an
    // independently checkpointz-confirmed header (double-trust model): both the
    // verified ZK proof's pubkeys and the committee in that header
    // (`currentSyncCommittee` when the finalized head is already in the sync period,
    // `nextSyncCommittee` of the previous period's light client update otherwise)
    // must hash to the same root -- an attacker would have to compromise the ZK
    // anchor AND the checkpointz provider.
    //
    // Async sequencing: build the checkpoint_proof first (may return PENDING on
    // beacon/bootstrap or light-client-update roundtrips, in which case
    // `checkpoint_ob` stays zero-initialised and no cleanup is needed); fetch the
    // ZK proof second (allocates signatures); then assemble the builder. This
    // ordering guarantees no leak on any PENDING return.
    //
    // The CheckpointProof anchor can only be processed by clients from version 1.1.28
    // onwards, so only request/embed it when the consumer is new enough.
    bool      need_checkpoint_proof  = ctx->witness_key.len == 0 && ctx->version >= c4_version_number(1, 1, 28);
    ssz_ob_t  checkpoint_ob          = {0};
    bytes32_t committee_pubkeys_root = {0};
    if (need_checkpoint_proof)
      TRY_ASYNC(fetch_zk_checkpoint_proof(ctx, sync_data->required_period, &checkpoint_ob, committee_pubkeys_root));

    TRY_ASYNC_CATCH(c4_fetch_zk_proof_data(ctx, &zk_proof, sync_data->required_period), safe_free(checkpoint_ob.bytes.data));

    if (need_checkpoint_proof) {
      bytes32_t zk_pubkeys_root = {0};
      ssz_ob_t  zk_pubkeys      = ssz_get(&zk_proof.sync_proof, "pubkeys");
      ssz_hash_tree_root(zk_pubkeys, zk_pubkeys_root);
      if (memcmp(zk_pubkeys_root, committee_pubkeys_root, 32) != 0) {
        safe_free(checkpoint_ob.bytes.data);
        safe_free(zk_proof.signatures.data);
        THROW_ERROR("zk checkpoint proof: committee pubkeys do not match the zk proof");
      }
    }

    ssz_add_bytes(builder, "vk_hash", ssz_get(&zk_proof.sync_proof, "vk_hash").bytes);
    ssz_add_bytes(builder, "proof", ssz_get(&zk_proof.sync_proof, "proof").bytes);
    ssz_add_ob(builder, "header", ssz_get(&zk_proof.sync_proof, "header"));
    ssz_add_ob(builder, "pubkeys", ssz_get(&zk_proof.sync_proof, "pubkeys"));

    if (need_checkpoint_proof) {
      ssz_add_ob(builder, "checkpoint", checkpoint_ob);
      safe_free(checkpoint_ob.bytes.data);
    }
    else
      ssz_add_ob(builder, "checkpoint", ssz_get(&zk_proof.sync_proof, "checkpoint"));

    ssz_add_bytes(builder, "signatures", zk_proof.signatures);
    safe_free(zk_proof.signatures.data);
    return C4_SUCCESS;
  }
  // Empty client inside the WSP: no stored committee to attach light-client updates to,
  // and existing clients would not checkpointz-check a Groth16 proof for this gap.
  if ((ctx->flags & C4_PROVER_FLAG_ZK_PROOF) && sync_data->newest_period == 0 && sync_data->checkpoint_period == 0)
    return C4_SUCCESS;
  if (sync_data->checkpoint_period == 0 && sync_data->required_period <= lcu_fetch_start(sync_data)) return C4_SUCCESS;

  builder->def            = eth_ssz_verification_type(ETH_SSZ_VERIFY_LC_SYNCDATA);
  ssz_ob_t      bootstrap = {.def = &ssz_none};
  ssz_ob_t      cp_ob     = {0}; // owns checkpoint_proof bytes (free at end)
  ssz_builder_t updates   = ssz_builder_for_def(ssz_get_def(builder->def, "update"));

  if (sync_data->checkpoint_period)
    // Client supplied a checkpoint -- this is the bootstrap-init use case; the full
    // LightClientBootstrap binds the verifier to that trusted checkpoint directly.
    TRY_ASYNC(fetch_bootstrap_data(ctx, sync_data, &bootstrap));
  else {
    // No client checkpoint. If the update path crosses the Weak Subjectivity Period
    // (almost always true once a single period was missed -- WSP = 256 epochs = 1 period),
    // the verifier has no canonical anchor: the LCU chain alone is vulnerable to a
    // long-range attack. Attach a CheckpointProof built from a fresh, checkpointz-
    // anchored LightClientBootstrap so the verifier can cross-check the chain-of-trust
    // pubkeys (LCU chain tail) against the bootstrap's currentSyncCommittee.
    //
    // Note: `c4_eth_wsp_exceeded` returns false for a NULL spec, so the chain spec is
    // not dereferenced before that check and a missing spec (unsupported chain) skips
    // the WSP path cleanly.
    const chain_spec_t* chain = c4_eth_get_chain_spec(ctx->chain_id);
    uint64_t            start = lcu_fetch_start(sync_data);
    if (c4_eth_wsp_exceeded(chain, start, sync_data->required_period)) {
      TRY_ASYNC(fetch_finalized_checkpoint_proof(ctx, &cp_ob));
      bootstrap = cp_ob;
    }
  }

  // After this point `cp_ob` may own heap memory; any early-return must `safe_free` it.
  // `fetch_updates_data` can return PENDING, so we cannot rely on TRY_ASYNC here.
  if (sync_data->required_period > lcu_fetch_start(sync_data))
    TRY_ASYNC_CATCH(fetch_updates_data(ctx, sync_data, &updates), safe_free(cp_ob.bytes.data));

  ssz_add_ob(builder, "bootstrap", bootstrap);
  ssz_add_builders(builder, "update", updates);
  safe_free(cp_ob.bytes.data);
  return C4_SUCCESS;
}

static void load_client_periods(prover_ctx_t* ctx, syncdata_state_t* sync_data) {
  c4_chain_state_t chain_state = c4_state_deserialize(ctx->client_state);
  sync_data->status            = chain_state.status;
  memset(sync_data->periods, 0, sizeof(sync_data->periods));
  if (chain_state.status != C4_STATE_SYNC_PERIODS) return;
  for (int i = 0; i < MAX_SYNC_PERIODS && chain_state.data.periods[i]; i++) {
    uint32_t p            = chain_state.data.periods[i];
    sync_data->periods[i] = p;
    if (!sync_data->oldest_period || p < sync_data->oldest_period) sync_data->oldest_period = p;
    if (!sync_data->newest_period || p > sync_data->newest_period) sync_data->newest_period = p;
  }
  if (!sync_data->post_sync_period) sync_data->post_sync_period = sync_data->newest_period;
}

static c4_status_t fetch_blocks_root_marker(prover_ctx_t* ctx, uint64_t block_period, bool* out_ready) {
  *out_ready = false;
  if (!block_period) return C4_SUCCESS;
  char     path[128] = {0};
  buffer_t buf       = stack_buffer(path);
  bprintf(&buf, C4_PS_INTERNAL_PREFIX "%l/" C4_PS_BLOCKS_ROOT_BIN, block_period);
  data_request_t* req = NULL;
  c4_status_t     st  = c4_send_internal_request_no_throw(ctx, path, NULL, 0, &req);
  if (st == C4_PENDING) return C4_PENDING;
  *out_ready = (st == C4_SUCCESS && req && req->response.len == 32);
  return C4_SUCCESS;
}

static c4_historic_plan_t apply_blockroot_plan(syncdata_state_t* sync, uint64_t head_period, bool marker_ready) {
  uint64_t           required  = 0;
  uint64_t           lcu_start = 0;
  c4_historic_plan_t plan      = c4_plan_blockroot_proof(sync, head_period, marker_ready, &required, &lcu_start);
  sync->head_period            = head_period;
  sync->marker_ready           = marker_ready;
  if (plan != C4_HISTORIC_PLAN_ERROR) {
    if (required > sync->required_period) sync->required_period = required;
    sync->lcu_start_period = lcu_start;
    if (sync->required_period > sync->post_sync_period) sync->post_sync_period = sync->required_period;
  }
  return plan;
}

/**
 * updates the sync_data, but also runs the request to fetch the bootstrap or updates data.
 */
static c4_status_t update_syncdata_state(prover_ctx_t* ctx, syncdata_state_t* sync_data, const chain_spec_t* chain) {
  if (!sync_data || !chain) return C4_SUCCESS;
  zk_proof_data_t  zk_proof    = {0};
  c4_chain_state_t chain_state = c4_state_deserialize(ctx->client_state);
  sync_data->status            = chain_state.status;
  if (!sync_data->block_period) sync_data->block_period = sync_data->required_period;
  if (!sync_data->post_sync_period) sync_data->post_sync_period = sync_data->oldest_period;

  switch (sync_data->status) {
    case C4_STATE_SYNC_EMPTY:
      if (ctx->flags & C4_PROVER_FLAG_ZK_PROOF && ctx->flags & C4_PROVER_FLAG_CHAIN_STORE) {
        // Anchor the sync committee to the current *finalized* period when the requested
        // block is older than that head. The double-trust CheckpointProof is then built
        // from the `finalized` bootstrap (`fetch_zk_checkpoint_proof`), so the ZK proof's
        // committee MUST be for the finalized period as well -- otherwise the verifier's
        // checkpoint cross-check (hash(zk_pubkeys) through currentSyncCommitteeBranch ==
        // header.stateRoot) fails whenever the requested block sits in an older period
        // than the finalized head. The block itself is then verified against a recent
        // state via historical_summaries (HISTORIC_PROOF_DIRECT, see
        // `check_historic_proof_direct`), not by pulling its own (older) sync committee.
        // The opposite edge, a block one period ahead of the finalized head, is not
        // lowered here: that committee is nextSyncCommittee of the previous period, and
        // `fetch_zk_checkpoint_proof` takes it from the light client update.
        eth_block_t fin = {0};
        TRY_ASYNC(c4_beacon_get_block_for_eth(ctx, json_parse("\"finalized\""), &fin));
        uint64_t fin_period = (uint64_t) (fin.slot >> (chain->slots_per_epoch_bits + chain->epochs_per_period_bits));
        if (fin_period > sync_data->required_period) sync_data->required_period = fin_period;

        // A gap inside the WSP is not checkpointz-checked by existing clients. There is
        // no stored committee to attach light-client updates to, so deliver nothing.
        if (!c4_eth_wsp_exceeded(chain, 0, sync_data->required_period)) return C4_SUCCESS;

        // we only fetch them so we safe time in case we download the proof files later.
        c4_status_t status          = c4_fetch_zk_proof_data(ctx, &zk_proof, sync_data->required_period);
        sync_data->post_sync_period = sync_data->required_period;
        if (status == C4_SUCCESS)
          safe_free(zk_proof.signatures.data);
        return status;
      }
      return C4_SUCCESS;
    case C4_STATE_SYNC_PERIODS:
      memset(sync_data->periods, 0, sizeof(sync_data->periods));
      for (int i = 0; i < MAX_SYNC_PERIODS && chain_state.data.periods[i]; i++) {
        uint32_t p            = chain_state.data.periods[i];
        sync_data->periods[i] = p;
        if (!sync_data->oldest_period || p < sync_data->oldest_period) sync_data->oldest_period = p;
        if (!sync_data->newest_period || p > sync_data->newest_period) sync_data->newest_period = p;
      }
      if (!sync_data->post_sync_period) sync_data->post_sync_period = sync_data->newest_period;
      break;
    case C4_STATE_SYNC_CHECKPOINT: {
      if ((ctx->flags & C4_PROVER_FLAG_INCLUDE_SYNC) == 0) return C4_SUCCESS;
      // we put the pointer to ctx->client_state.data + 1 because the first byte is the status of the sync data.
      sync_data->checkpoint = ctx->client_state.data + 1; // chain_state.data.checkpoint;
      ssz_ob_t result       = {0};
      TRY_ASYNC(fetch_bootstrap_data(ctx, sync_data, &result));

      ssz_ob_t header              = ssz_get(&result, "header");
      ssz_ob_t beacon              = ssz_get(&header, "beacon");
      sync_data->checkpoint_period = (uint64_t) (ssz_get_uint64(&beacon, "slot") >> (chain->epochs_per_period_bits + chain->slots_per_epoch_bits));
      sync_data->newest_period     = sync_data->checkpoint_period;
      sync_data->oldest_period     = sync_data->checkpoint_period;
      sync_data->post_sync_period  = sync_data->checkpoint_period;

      break;
    }
    case C4_STATE_SYNC_BLOCKHASH_HEADER:
    case C4_STATE_SYNC_EXECUTION_PAYLOAD:
      // OP-Stack-specific chain states must not be sent to the ETH prover.
      THROW_ERROR("unexpected OP-Stack chain state for ETH prover");
  }

  // Long-offline edge case (e.g. 6-month gap): if the block we want to prove sits
  // more than the WSP behind the *current* canonical head, the CheckpointProof
  // anchor (built later from a fresh LightClientBootstrap in `c4_get_syncdata_proof`)
  // would be too far ahead of the chain-of-trust for the LCU/ZK pubkeys to
  // cross-check. Bump `required_period` to the current period so the chain-of-trust
  // extends all the way to the canonical anchor; the actual block validation
  // remains independent (via historical_summaries Merkle proofs against a recent
  // state). This is a no-op in the common case where the gap is within the WSP.
  if ((ctx->flags & C4_PROVER_FLAG_ZK_PROOF) && sync_data->newest_period &&
      c4_eth_wsp_exceeded(chain, sync_data->newest_period, sync_data->required_period)) {
    eth_block_t fin = {0};
    TRY_ASYNC(c4_beacon_get_block_for_eth(ctx, json_parse("\"finalized\""), &fin));
    uint32_t current_period = (uint32_t) (fin.slot >> (chain->slots_per_epoch_bits + chain->epochs_per_period_bits));
    if ((uint64_t) current_period > sync_data->required_period) {
      sync_data->required_period  = (uint64_t) current_period;
      sync_data->post_sync_period = sync_data->required_period;
    }
  }

  if (sync_data->required_period > sync_data->post_sync_period)
    sync_data->post_sync_period = sync_data->required_period;

  // Prefetch LCUs / ZK for the *decided* required_period (head for historic,
  // block period otherwise). Gap fallback uses `lcu_start_period` when the
  // target is older than `newest_period`.
  uint64_t lcu_start = lcu_fetch_start(sync_data);
  bool     behind    = sync_data->newest_period && sync_data->newest_period < sync_data->required_period;
  bool     exceeds   = behind && c4_eth_wsp_exceeded(chain, sync_data->newest_period, sync_data->required_period);
  if ((ctx->flags & C4_PROVER_FLAG_ZK_PROOF) && (ctx->flags & C4_PROVER_FLAG_CHAIN_STORE) && exceeds)
    return c4_fetch_zk_proof_data(ctx, &zk_proof, sync_data->required_period);
  // A ZK request inside the WSP still needs the light-client updates prefetched, even
  // when INCLUDE_SYNC is unset: that is the sync section `c4_get_syncdata_proof` emits.
  else if (((ctx->flags & C4_PROVER_FLAG_INCLUDE_SYNC) ||
            ((ctx->flags & C4_PROVER_FLAG_ZK_PROOF) && behind && !exceeds)) &&
           sync_data->newest_period && sync_data->required_period > lcu_start)
    return fetch_updates_data(ctx, sync_data, NULL);
  return C4_SUCCESS;
}

static uint32_t gindex_depth(gindex_t gindex) {
  uint32_t depth = 0;
  for (gindex_t g = gindex >> 1; g; g >>= 1) depth++;
  return depth;
}

static void replace_proof_bytes(bytes_t* dst, bytes_t src) {
  safe_free(dst->data);
  *dst = bytes_dup(src);
}

// Reads the light-client finality update, checks that the requested beacon header is the
// finalized checkpoint under the attested state, and raises the signing period. The proof
// bytes are copied only when `materialize` is set, so a `C4_PENDING` retry cannot leak them.
static c4_status_t load_signature_finalized(prover_ctx_t* ctx, blockroot_proof_t* proof, eth_block_t* block, const chain_spec_t* chain, bool materialize) {
  ssz_ob_t update = {0};
  TRY_ASYNC(cl_get_light_client_finality_update(ctx, &update));

  ssz_ob_t finalized_header = ssz_get(&update, "finalizedHeader");
  ssz_ob_t attested_header  = ssz_get(&update, "attestedHeader");
  ssz_ob_t finalized        = ssz_get(&finalized_header, "beacon");
  ssz_ob_t attested         = ssz_get(&attested_header, "beacon");
  ssz_ob_t branch           = ssz_get(&update, "finalityBranch");
  ssz_ob_t aggregate        = ssz_get(&update, "syncAggregate");
  bytes_t  state_root       = ssz_get(&attested, "stateRoot").bytes;
  if (finalized.bytes.len != 112 || attested.bytes.len != 112 || state_root.len != 32 || aggregate.bytes.len < 160)
    THROW_ERROR("invalid light client finality update");

  bytes32_t finalized_root = {0};
  bytes32_t block_root     = {0};
  ssz_hash_tree_root(finalized, finalized_root);
  ssz_hash_tree_root(block->beacon.cl_header, block_root);
  if (memcmp(finalized_root, block_root, 32) != 0)
    THROW_ERROR("finalized header does not match the requested block");

  uint64_t attested_slot = ssz_get_uint64(&attested, "slot");
  gindex_t gindex        = c4_finalized_root_gindex(ctx->chain_id, attested_slot);
  if (gindex == 0) THROW_ERROR("unsupported fork for finalized header proof");
  if (branch.bytes.len != gindex_depth(gindex) * 32) THROW_ERROR("invalid finality branch length");

  bytes32_t got = {0};
  if (!ssz_verify_multi_merkle_proof(branch.bytes, bytes(block_root, 32), &gindex, got) || memcmp(got, state_root.data, 32) != 0)
    THROW_ERROR("finality branch does not prove the requested block");

  bytes_t bits = ssz_get(&aggregate, "syncCommitteeBits").bytes;
  if (!c4_sync_committee_supermajority(bits))
    THROW_ERROR("insufficient sync committee participation for finalized header");

  if (attested_slot + 1 == 0) THROW_ERROR("attested slot is missing in finality update");
  uint64_t period = (uint64_t) ((attested_slot + 1) >> (chain->epochs_per_period_bits + chain->slots_per_epoch_bits));
  if (proof->sync.required_period < period) proof->sync.required_period = period;

  if (!materialize) return C4_SUCCESS;

  replace_proof_bytes(&proof->proof_header, attested.bytes);
  replace_proof_bytes(&proof->historic_proof, branch.bytes);
  proof->sync_aggregate = aggregate;
  proof->type           = HISTORIC_PROOF_FINALIZED;
  return C4_SUCCESS;
}

// Same container as `load_signature_finalized`. The leaf is
// `current_justified_checkpoint.root` of the attested state, taken from a
// Lodestar state proof, and the branch is the classical path to that state root.
static c4_status_t load_signature_safe(prover_ctx_t* ctx, blockroot_proof_t* proof, eth_block_t* block, const chain_spec_t* chain, bool materialize) {
  if (!(ctx->flags & C4_PROVER_FLAG_LODESTAR))
    THROW_ERROR("safe block requires a Lodestar state proof");

  ssz_ob_t update = {0};
  TRY_ASYNC(cl_get_light_client_finality_update(ctx, &update));

  ssz_ob_t attested_header = ssz_get(&update, "attestedHeader");
  ssz_ob_t attested        = ssz_get(&attested_header, "beacon");
  ssz_ob_t aggregate       = ssz_get(&update, "syncAggregate");
  bytes_t  state_root_b    = ssz_get(&attested, "stateRoot").bytes;
  if (attested.bytes.len != 112 || state_root_b.len != 32 || aggregate.bytes.len < 160)
    THROW_ERROR("invalid light client finality update");

  uint64_t slot   = ssz_get_uint64(&attested, "slot");
  gindex_t gindex = c4_current_justified_root_gindex(ctx->chain_id, slot);
  if (gindex == 0) THROW_ERROR("unsupported fork for safe header proof");

  bytes32_t state_root = {0};
  memcpy(state_root, state_root_b.data, 32);
  bytes32_t   leaf   = {0};
  bytes_t     branch = NULL_BYTES;
  c4_status_t status = c4_create_state_proof(ctx, state_root, gindex, &branch, leaf);
  if (status != C4_SUCCESS) return status;

  bytes32_t block_root = {0};
  ssz_hash_tree_root(block->beacon.cl_header, block_root);
  if (memcmp(leaf, block_root, 32) != 0) {
    safe_free(branch.data);
    THROW_ERROR("justified header does not match the requested block");
  }
  if (branch.len != gindex_depth(gindex) * 32) {
    safe_free(branch.data);
    THROW_ERROR("invalid justified branch length");
  }

  bytes32_t got = {0};
  if (!ssz_verify_multi_merkle_proof(branch, bytes(block_root, 32), &gindex, got) || memcmp(got, state_root, 32) != 0) {
    safe_free(branch.data);
    THROW_ERROR("justified branch does not prove the requested block");
  }

  bytes_t bits = ssz_get(&aggregate, "syncCommitteeBits").bytes;
  if (!c4_sync_committee_supermajority(bits)) {
    safe_free(branch.data);
    THROW_ERROR("insufficient sync committee participation for safe header");
  }

  if (slot + 1 == 0) {
    safe_free(branch.data);
    THROW_ERROR("attested slot is missing in finality update");
  }
  uint64_t period = (uint64_t) ((slot + 1) >> (chain->epochs_per_period_bits + chain->slots_per_epoch_bits));
  if (proof->sync.required_period < period) proof->sync.required_period = period;

  if (!materialize) {
    safe_free(branch.data);
    return C4_SUCCESS;
  }

  replace_proof_bytes(&proof->proof_header, attested.bytes);
  replace_proof_bytes(&proof->historic_proof, branch);
  safe_free(branch.data);
  proof->sync_aggregate = aggregate;
  proof->type           = HISTORIC_PROOF_FINALIZED;
  return C4_SUCCESS;
}

c4_status_t c4_check_blockroot_proof(prover_ctx_t* ctx, blockroot_proof_t* block_proof, eth_block_t* src_block) {
  if (ctx->flags & C4_PROVER_FLAG_HYBRID) return C4_SUCCESS;
  // EEZ blocks are proven by an L1 prover response. Its sync data is handed to
  // `c4_get_syncdata_proof` through the sync state; there is no CL header of our own.
  // Hybrid mode never gets here with such a block: its header comes from a remote prover
  // of the L2, which delivers the sync data with its own answer.
  if (src_block->proof_type == C4_BLOCK_PROOF_TYPE_EEZ) {
    block_proof->sync.l1_sync_data = src_block->eez.sync_data;
    // a missing union (should not happen for a validated L1 answer) still marks the sync data as delegated
    if (!block_proof->sync.l1_sync_data.def) block_proof->sync.l1_sync_data.def = &ssz_none;
  }
  // hybrid / cache / sequencer blocks have no CL header to prove.
  if (src_block->proof_type != C4_BLOCK_PROOF_TYPE_BEACON) return C4_SUCCESS;
  const chain_spec_t* chain = c4_eth_get_chain_spec(ctx->chain_id);
  if (!chain) THROW_ERROR("unsupported chain id!");

  uint64_t block_period = (uint64_t) (src_block->slot >> (chain->epochs_per_period_bits + chain->slots_per_epoch_bits));
  if (!block_proof->sync.block_period) block_proof->sync.block_period = block_period;
  block_proof->sync.required_period = max64(block_proof->sync.required_period, block_period);
  // The committee that signs the attested header can sit one period ahead of the checkpoint block.
  switch (src_block->checkpoint) {
    case C4_BLOCK_CHECKPOINT_FINALIZED:
      TRY_ASYNC(load_signature_finalized(ctx, block_proof, src_block, chain, false));
      break;
    case C4_BLOCK_CHECKPOINT_SAFE:
      TRY_ASYNC(load_signature_safe(ctx, block_proof, src_block, chain, false));
      break;
    case C4_BLOCK_CHECKPOINT_NONE:
      break;
  }

  load_client_periods(ctx, &block_proof->sync);

  bool        decided       = false;
  c4_status_t update_status = C4_SUCCESS;

  // Empty / checkpoint-only clients need ZK or bootstrap before we can decide.
  if (block_proof->sync.status == C4_STATE_SYNC_EMPTY ||
      (block_proof->sync.status == C4_STATE_SYNC_CHECKPOINT && !block_proof->sync.checkpoint_period)) {
    update_status = update_syncdata_state(ctx, &block_proof->sync, chain);
    if (update_status == C4_ERROR ||
        (update_status == C4_PENDING && block_proof->sync.checkpoint && !block_proof->sync.checkpoint_period))
      return update_status;
  }

  if ((ctx->flags & C4_PROVER_FLAG_CHAIN_STORE) &&
      (block_proof->sync.status == C4_STATE_SYNC_PERIODS || block_proof->sync.checkpoint_period ||
       block_proof->sync.post_sync_period)) {
    uint64_t B = block_proof->sync.block_period;
    // Client already has B: SyncAggregate, no head/marker round-trip.
    if (c4_sync_has_period(&block_proof->sync, B)) {
      decided = true;
    }
    else {
      eth_block_t latest = {0};
      TRY_ASYNC(c4_beacon_get_block_for_eth(ctx, json_parse("\"latest\""), &latest));
      uint64_t head_period = (uint64_t) (latest.slot >> (chain->epochs_per_period_bits + chain->slots_per_epoch_bits));
      bool     marker      = false;
      if (!head_period || B < head_period)
        TRY_ASYNC(fetch_blocks_root_marker(ctx, B, &marker));
      if (apply_blockroot_plan(&block_proof->sync, head_period, marker) == C4_HISTORIC_PLAN_ERROR)
        THROW_ERROR_WITH("historic proof not ready for period %l (blocks_root.bin missing and no client committee at or before the block)", B);
      decided = true;
    }
  }

  // Prefetch LCUs / ZK for the decided required_period, in parallel with historic requests.
  if (block_proof->sync.status == C4_STATE_SYNC_PERIODS ||
      (block_proof->sync.status == C4_STATE_SYNC_CHECKPOINT && block_proof->sync.checkpoint_period) ||
      !decided) {
    update_status = update_syncdata_state(ctx, &block_proof->sync, chain);
    if (update_status == C4_ERROR ||
        (update_status == C4_PENDING && block_proof->sync.checkpoint && !block_proof->sync.checkpoint_period))
      return update_status;
  }

  switch (src_block->checkpoint) {
    case C4_BLOCK_CHECKPOINT_FINALIZED:
      TRY_ASYNC(load_signature_finalized(ctx, block_proof, src_block, chain, true));
      return update_status;
    case C4_BLOCK_CHECKPOINT_SAFE:
      TRY_ASYNC(load_signature_safe(ctx, block_proof, src_block, chain, true));
      return update_status;
    case C4_BLOCK_CHECKPOINT_NONE:
      break;
  }

  TRY_ASYNC(check_historic_proof_direct(ctx, block_proof, src_block));
  if (block_proof->historic_proof.len) return update_status;

  TRY_ASYNC(check_historic_proof_header(ctx, block_proof, src_block));
  return update_status;
}
