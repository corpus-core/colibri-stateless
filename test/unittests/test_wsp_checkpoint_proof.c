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

#include "beacon_types.h"
#include "bytes.h"
#include "c4_assert.h"
#include "chain_spec.h"
#include "crypto.h"
#include "eth_verify.h"
#include "ssz.h"
#include "sync_committee.h"
#include "unity.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#ifdef USE_CHECKPOINTZ

void setUp(void) {
  reset_local_filecache();
}

void tearDown(void) {
  reset_local_filecache();
}

// Build a minimal valid-shaped CheckpointProof SSZ blob suitable for negative tests.
// The header / branch / aggregate values are dummies -- the merkle proof will
// not match for these, but we use this only to exercise structural validation
// and to ensure the helper compiles and links against the public API.
static ssz_ob_t build_checkpoint_proof_at(uint64_t slot, bytes_t state_root, bytes_t aggregate, bytes_t branch) {
  bytes32_t parent_root = {0};
  bytes32_t body_root   = {0};
  memset(parent_root, 0x42, 32);
  memset(body_root, 0x42, 32);

  ssz_def_t     beacon_block_header_def = SSZ_CONTAINER("BeaconBlockHeader", BEACON_BLOCK_HEADER);
  ssz_builder_t header_b                = ssz_builder_for_def(&beacon_block_header_def);
  ssz_add_uint64(&header_b, slot);
  ssz_add_uint64(&header_b, 0); // proposerIndex
  ssz_add_bytes(&header_b, "parentRoot", bytes(parent_root, 32));
  ssz_add_bytes(&header_b, "stateRoot", state_root);
  ssz_add_bytes(&header_b, "bodyRoot", bytes(body_root, 32));
  ssz_ob_t header_ob = ssz_builder_to_bytes(&header_b);

  const ssz_def_t* cp_def = eth_ssz_verification_type(ETH_SSZ_VERIFY_CHECKPOINT_PROOF);
  TEST_ASSERT_NOT_NULL_MESSAGE(cp_def, "ETH_SSZ_VERIFY_CHECKPOINT_PROOF must resolve to the canonical container");
  ssz_builder_t cp = ssz_builder_for_def(cp_def);
  ssz_add_bytes(&cp, "header", header_ob.bytes);
  ssz_add_bytes(&cp, "aggregate_pubkey", aggregate);
  ssz_add_bytes(&cp, "proof", branch);
  ssz_ob_t cp_ob = ssz_builder_to_bytes(&cp);

  safe_free(header_ob.bytes.data);
  return cp_ob;
}

static ssz_ob_t build_dummy_checkpoint_proof(uint64_t slot, uint8_t fill_byte) {
  bytes32_t state_root = {0};
  uint8_t   aggregate[48];
  uint8_t   branch_buf[5 * 32];
  memset(state_root, fill_byte, 32);
  memset(aggregate, fill_byte, sizeof(aggregate));
  memset(branch_buf, fill_byte, sizeof(branch_buf));
  return build_checkpoint_proof_at(slot, bytes(state_root, 32), bytes(aggregate, 48), bytes(branch_buf, sizeof(branch_buf)));
}

// Same leaf the verifier reconstructs: SHA256(pubkeys_root || hash_tree_root(aggregate)).
static void committee_leaf(const uint8_t aggregate[48], const bytes32_t pubkeys_root, bytes32_t out) {
  uint8_t   chunk1[32]     = {0};
  bytes32_t aggregate_root = {0};
  memcpy(chunk1, aggregate + 32, 16);
  sha256_merkle(bytes((uint8_t*) aggregate, 32), bytes(chunk1, 32), aggregate_root);
  sha256_merkle(bytes((uint8_t*) pubkeys_root, 32), bytes(aggregate_root, 32), out);
}

// Sibling order matches `ssz_add_multi_merkle_proof`: from the leaf upward, which
// is descending gindex order. `out_state_root` is the root that walk produces.
static uint32_t branch_for_gindex(bytes32_t leaf, gindex_t gindex, uint8_t* branch, uint32_t branch_bytes, bytes32_t out_state_root) {
  bytes32_t node = {0};
  uint32_t  n    = 0;
  memcpy(node, leaf, 32);
  for (gindex_t g = gindex; g > 1; g >>= 1) {
    if ((n + 1) * 32 > branch_bytes) return 0;
    memset(branch + n * 32, 0x11, 32);
    if (g & 1)
      sha256_merkle(bytes(branch + n * 32, 32), bytes(node, 32), node);
    else
      sha256_merkle(bytes(node, 32), bytes(branch + n * 32, 32), node);
    n++;
  }
  memcpy(out_state_root, node, 32);
  return n;
}

// Structural malformations must be rejected before any merkle work happens.
void test_checkpoint_proof_rejects_null_def(void) {
  verify_ctx_t ctx       = {0};
  ctx.chain_id           = C4_CHAIN_MAINNET;
  bytes32_t pubkeys_root = {0};

  ssz_ob_t    bad = {.bytes = NULL_BYTES, .def = NULL};
  c4_status_t st  = c4_verify_checkpoint_proof(&ctx, bad, pubkeys_root, 0);
  TEST_ASSERT_EQUAL_INT(C4_ERROR, st);
  TEST_ASSERT_NOT_NULL(ctx.state.error);
  c4_state_free(&ctx.state);
}

void test_checkpoint_proof_rejects_wrong_type(void) {
  verify_ctx_t ctx       = {0};
  ctx.chain_id           = C4_CHAIN_MAINNET;
  bytes32_t pubkeys_root = {0};

  // a NONE-typed ssz_ob_t must not be accepted as a CheckpointProof container
  ssz_ob_t    bad = {.bytes = NULL_BYTES, .def = &ssz_none};
  c4_status_t st  = c4_verify_checkpoint_proof(&ctx, bad, pubkeys_root, 0);
  TEST_ASSERT_EQUAL_INT(C4_ERROR, st);
  TEST_ASSERT_NOT_NULL(ctx.state.error);
  c4_state_free(&ctx.state);
}

// Well-formed structure but the merkle branch does not hash back to header.stateRoot.
// The helper must reject before issuing any checkpointz request (i.e. no pending
// data_request is enqueued on ctx->state).
void test_checkpoint_proof_rejects_mismatched_merkle(void) {
  verify_ctx_t ctx       = {0};
  ctx.chain_id           = C4_CHAIN_MAINNET;
  bytes32_t pubkeys_root = {0};
  memset(pubkeys_root, 0xAB, 32);

  ssz_ob_t            cp   = build_dummy_checkpoint_proof(/*slot=*/4000000, /*fill=*/0x42);
  const chain_spec_t* spec = c4_eth_get_chain_spec(C4_CHAIN_MAINNET);

  c4_status_t st = c4_verify_checkpoint_proof(&ctx, cp, pubkeys_root, period_for_slot(4000000, spec));
  TEST_ASSERT_EQUAL_INT(C4_ERROR, st);
  TEST_ASSERT_NOT_NULL(ctx.state.error);
  TEST_ASSERT_NULL_MESSAGE(c4_state_get_pending_request(&ctx.state), "no checkpointz request should be issued before the merkle proof matches");

  safe_free(cp.bytes.data);
  c4_state_free(&ctx.state);
}

// A header one period before `keys_period` is checked with nextSyncCommittee.
// The same branch must not verify as currentSyncCommittee, and a gap of two
// periods must not reach checkpointz.
void test_checkpoint_proof_next_committee_gindex(void) {
  const chain_spec_t* spec = c4_eth_get_chain_spec(C4_CHAIN_MAINNET);
  TEST_ASSERT_NOT_NULL(spec);
  uint64_t electra_epoch = spec->fork_epochs[C4_FORK_ELECTRA - 1];
  uint64_t slot          = slot_for_epoch(electra_epoch, spec);
  TEST_ASSERT_EQUAL_INT(C4_FORK_ELECTRA, c4_chain_fork_id(C4_CHAIN_MAINNET, epoch_for_slot(slot, spec)));

  gindex_t next_gindex = c4_next_sync_committee_gindex(C4_CHAIN_MAINNET, slot);
  gindex_t cur_gindex  = c4_current_sync_committee_gindex(C4_CHAIN_MAINNET, slot);
  TEST_ASSERT_NOT_EQUAL(0, next_gindex);
  TEST_ASSERT_EQUAL_UINT64(cur_gindex + 1, next_gindex);

  uint8_t   aggregate[48] = {0};
  bytes32_t pubkeys_root  = {0};
  memset(aggregate, 0x7, sizeof(aggregate));
  memset(pubkeys_root, 0xAB, 32);
  bytes32_t leaf = {0};
  committee_leaf(aggregate, pubkeys_root, leaf);

  uint8_t   branch[16 * 32] = {0};
  bytes32_t state_root      = {0};
  uint32_t  depth           = branch_for_gindex(leaf, next_gindex, branch, sizeof(branch), state_root);
  TEST_ASSERT_NOT_EQUAL(0, depth);

  uint64_t header_period = period_for_slot(slot, spec);
  ssz_ob_t cp            = build_checkpoint_proof_at(slot, bytes(state_root, 32), bytes(aggregate, 48), bytes(branch, depth * 32));

  verify_ctx_t next_ctx = {.chain_id = C4_CHAIN_MAINNET};
  c4_status_t  next_st  = c4_verify_checkpoint_proof(&next_ctx, cp, pubkeys_root, header_period + 1);
  TEST_ASSERT_EQUAL_INT_MESSAGE(C4_PENDING, next_st, "next-period keys must reach the checkpointz anchor");
  char needle[96] = {0};
  snprintf(needle, sizeof(needle), "eth/v1/beacon/blocks/%" PRIu64 "/root", slot);
  bool found = false;
  for (data_request_t* r = next_ctx.state.requests; r; r = r->next)
    if (r->url && strstr(r->url, needle)) found = true;
  TEST_ASSERT_TRUE_MESSAGE(found, "checkpointz request must name the attested header slot");
  c4_state_free(&next_ctx.state);

  verify_ctx_t same_ctx = {.chain_id = C4_CHAIN_MAINNET};
  c4_status_t  same_st  = c4_verify_checkpoint_proof(&same_ctx, cp, pubkeys_root, header_period);
  TEST_ASSERT_EQUAL_INT_MESSAGE(C4_ERROR, same_st, "the next-committee branch must not verify as currentSyncCommittee");
  TEST_ASSERT_NULL_MESSAGE(same_ctx.state.requests, "a failed merkle proof must not request checkpointz");
  c4_state_free(&same_ctx.state);

  verify_ctx_t gap_ctx = {.chain_id = C4_CHAIN_MAINNET};
  c4_status_t  gap_st  = c4_verify_checkpoint_proof(&gap_ctx, cp, pubkeys_root, header_period + 2);
  TEST_ASSERT_EQUAL_INT(C4_ERROR, gap_st);
  TEST_ASSERT_NOT_NULL(gap_ctx.state.error);
  TEST_ASSERT_NOT_NULL(strstr(gap_ctx.state.error, "header period"));
  TEST_ASSERT_NULL_MESSAGE(gap_ctx.state.requests, "a period gap must not request checkpointz");
  c4_state_free(&gap_ctx.state);

  safe_free(cp.bytes.data);
}

// LCSyncData passes the checkpoint header's own period, so the branch is
// currentSyncCommittee. The next gindex must not accept that same branch.
void test_checkpoint_proof_current_committee_gindex(void) {
  const chain_spec_t* spec = c4_eth_get_chain_spec(C4_CHAIN_MAINNET);
  TEST_ASSERT_NOT_NULL(spec);
  uint64_t electra_epoch = spec->fork_epochs[C4_FORK_ELECTRA - 1];
  uint64_t slot          = slot_for_epoch(electra_epoch, spec);
  TEST_ASSERT_EQUAL_INT(C4_FORK_ELECTRA, c4_chain_fork_id(C4_CHAIN_MAINNET, epoch_for_slot(slot, spec)));

  gindex_t cur_gindex = c4_current_sync_committee_gindex(C4_CHAIN_MAINNET, slot);
  TEST_ASSERT_NOT_EQUAL(0, cur_gindex);

  uint8_t   aggregate[48] = {0};
  bytes32_t pubkeys_root  = {0};
  memset(aggregate, 0x7, sizeof(aggregate));
  memset(pubkeys_root, 0xAB, 32);
  bytes32_t leaf = {0};
  committee_leaf(aggregate, pubkeys_root, leaf);

  uint8_t   branch[16 * 32] = {0};
  bytes32_t state_root      = {0};
  uint32_t  depth           = branch_for_gindex(leaf, cur_gindex, branch, sizeof(branch), state_root);
  TEST_ASSERT_NOT_EQUAL(0, depth);

  uint64_t header_period = period_for_slot(slot, spec);
  ssz_ob_t cp            = build_checkpoint_proof_at(slot, bytes(state_root, 32), bytes(aggregate, 48), bytes(branch, depth * 32));

  verify_ctx_t same_ctx = {.chain_id = C4_CHAIN_MAINNET};
  c4_status_t  same_st  = c4_verify_checkpoint_proof(&same_ctx, cp, pubkeys_root, header_period);
  TEST_ASSERT_EQUAL_INT_MESSAGE(C4_PENDING, same_st, "same-period keys must reach the checkpointz anchor");
  char needle[96] = {0};
  snprintf(needle, sizeof(needle), "eth/v1/beacon/blocks/%" PRIu64 "/root", slot);
  bool found = false;
  for (data_request_t* r = same_ctx.state.requests; r; r = r->next)
    if (r->url && strstr(r->url, needle)) found = true;
  TEST_ASSERT_TRUE_MESSAGE(found, "checkpointz request must name the checkpoint header slot");
  c4_state_free(&same_ctx.state);

  verify_ctx_t next_ctx = {.chain_id = C4_CHAIN_MAINNET};
  c4_status_t  next_st  = c4_verify_checkpoint_proof(&next_ctx, cp, pubkeys_root, header_period + 1);
  TEST_ASSERT_EQUAL_INT_MESSAGE(C4_ERROR, next_st, "the current-committee branch must not verify as nextSyncCommittee");
  TEST_ASSERT_NULL_MESSAGE(next_ctx.state.requests, "a failed merkle proof must not request checkpointz");
  c4_state_free(&next_ctx.state);

  safe_free(cp.bytes.data);
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_checkpoint_proof_rejects_null_def);
  RUN_TEST(test_checkpoint_proof_rejects_wrong_type);
  RUN_TEST(test_checkpoint_proof_rejects_mismatched_merkle);
  RUN_TEST(test_checkpoint_proof_next_committee_gindex);
  RUN_TEST(test_checkpoint_proof_current_committee_gindex);
  return UNITY_END();
}

#else // USE_CHECKPOINTZ

void setUp(void) {}
void tearDown(void) {}

void test_skipped_no_checkpointz(void) {
  TEST_IGNORE_MESSAGE("USE_CHECKPOINTZ disabled at build time");
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_skipped_no_checkpointz);
  return UNITY_END();
}

#endif // USE_CHECKPOINTZ
