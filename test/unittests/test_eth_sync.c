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

// datei: test_addiere.c
#include "bytes.h"
#include "c4_assert.h"
#include "eth_prover.h"
#include "historic_proof.h"
#include "prover.h"
#include "ssz.h"
#include "state.h"
#include "sync_committee.h"
#include "unity.h"
#include <string.h>

void setUp(void) {
  reset_local_filecache();
}

void tearDown(void) {
  reset_local_filecache();
}

void test_sync() {
  set_state(C4_CHAIN_MAINNET, "eth_sync");
  bytes_t      update = read_testdata("eth_sync/light_client_update.ssz");
  verify_ctx_t ctx    = {0};
  ctx.chain_id        = C4_CHAIN_MAINNET;
  TEST_ASSERT_TRUE_MESSAGE(c4_handle_client_updates(&ctx, update), "Failed to update");
  safe_free(update.data);
  c4_state_free(&ctx.state);
}

static uint32_t request_count(const c4_state_t* state) {
  uint32_t n = 0;
  for (data_request_t* r = state->requests; r; r = r->next) n++;
  return n;
}

static void assert_requests_have_usable_urls(const c4_state_t* state, const char* where) {
  TEST_ASSERT_NOT_NULL_MESSAGE(state->requests, where);
  for (data_request_t* r = state->requests; r; r = r->next) {
    TEST_ASSERT_NOT_NULL_MESSAGE(r->url, where);
    TEST_ASSERT_TRUE_MESSAGE(strlen(r->url) > 0, where);
  }
}

static void seed_dummy_sync_period(uint32_t period) {
  enum { KEYS_LEN = 512 * 48 };
  uint8_t*  keys = (uint8_t*) safe_calloc(1, KEYS_LEN);
  bytes32_t prev = {0};
  TEST_ASSERT_TRUE_MESSAGE(c4_set_sync_period(period, bytes(keys, KEYS_LEN), C4_CHAIN_MAINNET, prev),
                           "failed to seed dummy sync period");
  safe_free(keys);
}

// Regression: if a Beacon light-client request is still pending, req_client_update
// must return pending instead of allocating a second request whose URL points at
// the already-freed format buffer (strlen(NULL) in c4_state_add_request).
void test_get_validators_pending_client_update_does_not_duplicate_null_url(void) {
  seed_dummy_sync_period(100);

  verify_ctx_t         ctx = {0};
  c4_sync_validators_t vs  = {0};
  ctx.chain_id             = C4_CHAIN_MAINNET;

  c4_status_t first = c4_get_validators(&ctx, 102, &vs, NULL);
  TEST_ASSERT_EQUAL_INT_MESSAGE(C4_PENDING, first, ctx.state.error ? ctx.state.error : "first get_validators");
  TEST_ASSERT_NULL(ctx.state.error);
  TEST_ASSERT_EQUAL_UINT32(1, request_count(&ctx.state));
  assert_requests_have_usable_urls(&ctx.state, "first light-client update request");
  TEST_ASSERT_NOT_NULL(strstr(ctx.state.requests->url, "eth/v1/beacon/light_client/updates?start_period="));

  char* url_first = strdup(ctx.state.requests->url);

  c4_status_t second = c4_get_validators(&ctx, 102, &vs, NULL);
  TEST_ASSERT_EQUAL_INT_MESSAGE(C4_PENDING, second, ctx.state.error ? ctx.state.error : "second get_validators");
  TEST_ASSERT_NULL(ctx.state.error);
  TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, request_count(&ctx.state),
                                   "pending re-entry must not append a second request");
  assert_requests_have_usable_urls(&ctx.state, "second light-client update request");
  TEST_ASSERT_EQUAL_STRING(url_first, ctx.state.requests->url);

  safe_free(url_first);
  c4_state_free(&ctx.state);
}

// Same fallthrough existed in req_bootstrap: a still-pending bootstrap request
// used to create a duplicate with a freed URL.
void test_get_validators_pending_bootstrap_does_not_duplicate_null_url(void) {
  bytes32_t checkpoint = {0};
  memset(checkpoint, 0xab, 32);
  c4_eth_set_trusted_checkpoint(C4_CHAIN_MAINNET, checkpoint);

  verify_ctx_t         ctx = {0};
  c4_sync_validators_t vs  = {0};
  ctx.chain_id             = C4_CHAIN_MAINNET;

  c4_status_t first = c4_get_validators(&ctx, 100, &vs, NULL);
  TEST_ASSERT_EQUAL_INT_MESSAGE(C4_PENDING, first, ctx.state.error ? ctx.state.error : "first bootstrap");
  TEST_ASSERT_NULL(ctx.state.error);
  TEST_ASSERT_EQUAL_UINT32(1, request_count(&ctx.state));
  assert_requests_have_usable_urls(&ctx.state, "first bootstrap request");
  TEST_ASSERT_NOT_NULL(strstr(ctx.state.requests->url, "eth/v1/beacon/light_client/bootstrap/0x"));

  char* url_first = strdup(ctx.state.requests->url);

  c4_status_t second = c4_get_validators(&ctx, 100, &vs, NULL);
  TEST_ASSERT_EQUAL_INT_MESSAGE(C4_PENDING, second, ctx.state.error ? ctx.state.error : "second bootstrap");
  TEST_ASSERT_NULL(ctx.state.error);
  TEST_ASSERT_EQUAL_UINT32_MESSAGE(1, request_count(&ctx.state),
                                   "pending re-entry must not append a second bootstrap request");
  assert_requests_have_usable_urls(&ctx.state, "second bootstrap request");
  TEST_ASSERT_EQUAL_STRING(url_first, ctx.state.requests->url);

  safe_free(url_first);
  c4_state_free(&ctx.state);
}

// Prover twin of the same bug. c4_prover_execute returns early while anything is
// pending, so we re-enter c4_proof_sync directly (same helper, two periods).
void test_proof_sync_pending_client_update_does_not_duplicate_null_url(void) {
  prover_ctx_t* ctx = c4_prover_create("eth_proof_sync", "[100]", C4_CHAIN_MAINNET, 0);
  TEST_ASSERT_NOT_NULL(ctx);

  c4_status_t first = c4_proof_sync(ctx);
  TEST_ASSERT_EQUAL_INT_MESSAGE(C4_PENDING, first, ctx->state.error ? ctx->state.error : "first proof_sync");
  TEST_ASSERT_NULL(ctx->state.error);
  TEST_ASSERT_EQUAL_UINT32(2, request_count(&ctx->state));
  assert_requests_have_usable_urls(&ctx->state, "first proof_sync requests");

  char* url_a = strdup(ctx->state.requests->url);
  char* url_b = strdup(ctx->state.requests->next->url);

  c4_status_t second = c4_proof_sync(ctx);
  TEST_ASSERT_EQUAL_INT_MESSAGE(C4_PENDING, second, ctx->state.error ? ctx->state.error : "second proof_sync");
  TEST_ASSERT_NULL(ctx->state.error);
  TEST_ASSERT_EQUAL_UINT32_MESSAGE(2, request_count(&ctx->state),
                                   "pending re-entry must not append extra light-client update requests");
  assert_requests_have_usable_urls(&ctx->state, "second proof_sync requests");
  TEST_ASSERT_EQUAL_STRING(url_a, ctx->state.requests->url);
  TEST_ASSERT_EQUAL_STRING(url_b, ctx->state.requests->next->url);

  safe_free(url_a);
  safe_free(url_b);
  c4_prover_free(ctx);
}

void test_wsp_exceeded_boundary(void) {
  TEST_ASSERT_FALSE(c4_eth_wsp_exceeded(NULL, 0, 100));

  chain_spec_t spec             = {0};
  spec.epochs_per_period_bits   = 0;
  spec.weak_subjectivity_epochs = 3682;
  TEST_ASSERT_FALSE(c4_eth_wsp_exceeded(&spec, 10, 10));
  TEST_ASSERT_FALSE(c4_eth_wsp_exceeded(&spec, 11, 10));
  TEST_ASSERT_FALSE(c4_eth_wsp_exceeded(&spec, 0, 3682));
  TEST_ASSERT_TRUE(c4_eth_wsp_exceeded(&spec, 0, 3683));

  const chain_spec_t* mainnet = c4_eth_get_chain_spec(C4_CHAIN_MAINNET);
  TEST_ASSERT_NOT_NULL(mainnet);
  TEST_ASSERT_EQUAL_INT(8, mainnet->epochs_per_period_bits);
  // One period is 256 epochs, inside the 3682-epoch WSP. 14 periods (3584) are still
  // inside; 15 periods (3840) cross it. 3682 itself is not a multiple of 256.
  TEST_ASSERT_FALSE(c4_eth_wsp_exceeded(mainnet, 100, 101));
  TEST_ASSERT_FALSE(c4_eth_wsp_exceeded(mainnet, 100, 114));
  TEST_ASSERT_TRUE(c4_eth_wsp_exceeded(mainnet, 100, 115));
}

// `update_from_zk_sync_data` stores period `(slot >> 13) + 1` on mainnet.
static ssz_ob_t build_zero_zk_sync(uint64_t slot) {
  ssz_builder_t b = ssz_builder_for_type(ETH_SSZ_VERIFY_ZK_SYNCDATA);
  ssz_add_bytes(&b, "vk_hash", NULL_BYTES);
  ssz_add_bytes(&b, "proof", NULL_BYTES);
  ssz_add_bytes(&b, "header", NULL_BYTES);
  ssz_add_bytes(&b, "pubkeys", NULL_BYTES);
  ssz_add_bytes(&b, "checkpoint", NULL_BYTES);
  ssz_add_bytes(&b, "signatures", NULL_BYTES);
  ssz_ob_t ob  = ssz_builder_to_bytes(&b);
  uint32_t off = 32 + 356; // vk_hash + proof; BeaconBlockHeader.slot is the first 8 bytes
  TEST_ASSERT_TRUE_MESSAGE(ob.bytes.len >= off + 8, "zk sync encoding shorter than the header slot");
  for (int i = 0; i < 8; i++) ob.bytes.data[off + i] = (uint8_t) ((slot >> (8 * i)) & 0xff);
  return ob;
}

void test_zk_sync_rejected_without_accept_flag(void) {
  ssz_ob_t     sync = build_zero_zk_sync(0);
  verify_ctx_t ctx  = {.chain_id = C4_CHAIN_MAINNET, .sync_data = sync};
  TEST_ASSERT_EQUAL_INT(C4_ERROR, c4_update_from_sync_data(&ctx));
  TEST_ASSERT_NOT_NULL(ctx.state.error);
  TEST_ASSERT_NOT_NULL(strstr(ctx.state.error, "zk_proof rejected"));
  c4_state_free(&ctx.state);
  safe_free(sync.bytes.data);
}

void test_zk_sync_allowed_when_period_already_known(void) {
  uint32_t period = 900001;
  uint64_t slot   = ((uint64_t) (period - 1)) << 13;
  seed_dummy_sync_period(period);
  ssz_ob_t     sync = build_zero_zk_sync(slot);
  verify_ctx_t ctx  = {.chain_id = C4_CHAIN_MAINNET, .sync_data = sync, .flags = VERIFY_FLAG_ACCEPT_ZK_PROOF};
  c4_status_t  st   = c4_update_from_sync_data(&ctx);
  TEST_ASSERT_EQUAL_INT_MESSAGE(C4_SUCCESS, st, ctx.state.error ? ctx.state.error : "zk sync was not accepted");
  c4_state_free(&ctx.state);
  safe_free(sync.bytes.data);
}

void test_short_zk_requests_checkpointz_anchor(void) {
  // Stored period is (slot >> 13) + 1 = 2. 512 epochs is inside the mainnet WSP,
  // so a restored wsp_exceeded gate would skip checkpointz and fail the Groth16 check.
  uint64_t     slot = (uint64_t) 1 << 13;
  ssz_ob_t     sync = build_zero_zk_sync(slot);
  verify_ctx_t ctx  = {.chain_id = C4_CHAIN_MAINNET, .sync_data = sync, .flags = VERIFY_FLAG_ACCEPT_ZK_PROOF};
  c4_status_t  st   = c4_update_from_sync_data(&ctx);
  TEST_ASSERT_EQUAL_INT_MESSAGE(C4_PENDING, st, ctx.state.error ? ctx.state.error : "expected checkpointz anchor");
  bool found = false;
  for (data_request_t* r = ctx.state.requests; r; r = r->next)
    if (r->url && strstr(r->url, "eth/v1/beacon/blocks/")) found = true;
  TEST_ASSERT_TRUE_MESSAGE(found, "short ZK sync did not anchor the header");
  c4_state_free(&ctx.state);
  safe_free(sync.bytes.data);
}

static ssz_builder_t zero_container(const ssz_def_t* def) {
  ssz_builder_t    b        = ssz_builder_for_def(def);
  const ssz_def_t* elements = ssz_container_elements(def);
  uint32_t         n        = ssz_container_len(def);
  for (uint32_t i = 0; i < n; i++) ssz_add_bytes(&b, elements[i].name, NULL_BYTES);
  return b;
}

static ssz_builder_t beacon_header_with_slot(const ssz_def_t* def, uint64_t slot) {
  uint8_t slot_le[8];
  for (int i = 0; i < 8; i++) slot_le[i] = (uint8_t) ((slot >> (8 * i)) & 0xff);
  ssz_builder_t b = ssz_builder_for_def(def);
  ssz_add_bytes(&b, "slot", bytes(slot_le, 8));
  ssz_add_bytes(&b, "proposerIndex", NULL_BYTES);
  ssz_add_bytes(&b, "parentRoot", NULL_BYTES);
  ssz_add_bytes(&b, "stateRoot", NULL_BYTES);
  ssz_add_bytes(&b, "bodyRoot", NULL_BYTES);
  return b;
}

static ssz_builder_t light_client_header_with_slot(const ssz_def_t* def, uint64_t slot) {
  ssz_builder_t b = ssz_builder_for_def(def);
  ssz_add_builders(&b, "beacon", beacon_header_with_slot(ssz_get_def(def, "beacon"), slot));
  ssz_add_builders(&b, "execution", zero_container(ssz_get_def(def, "execution")));
  ssz_add_bytes(&b, "executionBranch", NULL_BYTES);
  return b;
}

// One Deneb light-client update whose finalized header sits in `period - 1`, so the
// pre-scan's target period is `period`. The BLS apply is expected to fail; the test
// only watches whether the WSP pre-scan issues a block-root request first.
static ssz_ob_t build_lc_sync_finalized_period(uint32_t period) {
  const ssz_def_t* update_def = eth_get_light_client_update(C4_FORK_DENEB);
  const ssz_def_t* header_def = ssz_get_def(update_def, "finalizedHeader");
  uint64_t         slot       = ((uint64_t) (period - 1)) << 13;
  ssz_builder_t    update     = ssz_builder_for_def(update_def);
  ssz_add_builders(&update, "attestedHeader", light_client_header_with_slot(header_def, slot));
  ssz_add_builders(&update, "nextSyncCommittee", zero_container(ssz_get_def(update_def, "nextSyncCommittee")));
  ssz_add_bytes(&update, "nextSyncCommitteeBranch", NULL_BYTES);
  ssz_add_builders(&update, "finalizedHeader", light_client_header_with_slot(header_def, slot));
  ssz_add_bytes(&update, "finalityBranch", NULL_BYTES);
  ssz_add_builders(&update, "syncAggregate", zero_container(ssz_get_def(update_def, "syncAggregate")));
  ssz_add_uint64(&update, 0);

  ssz_ob_t raw      = ssz_builder_to_bytes(&update);
  uint8_t* selected = (uint8_t*) safe_malloc(raw.bytes.len + 1);
  selected[0]       = 0; // Deneb is union index 0
  memcpy(selected + 1, raw.bytes.data, raw.bytes.len);
  safe_free(raw.bytes.data);

  const ssz_def_t* lc_def = eth_ssz_verification_type(ETH_SSZ_VERIFY_LC_SYNCDATA);
  ssz_builder_t    list   = ssz_builder_for_def(ssz_get_def(lc_def, "update"));
  ssz_add_dynamic_list_bytes(&list, 1, bytes(selected, raw.bytes.len + 1));
  safe_free(selected);

  uint8_t       none = 0;
  ssz_builder_t lc   = ssz_builder_for_def(lc_def);
  ssz_add_bytes(&lc, "bootstrap", bytes(&none, 1));
  ssz_add_builders(&lc, "update", list);
  return ssz_builder_to_bytes(&lc);
}

static bool has_block_root_request(const c4_state_t* state) {
  for (data_request_t* r = state->requests; r; r = r->next)
    if (r->url && strstr(r->url, "eth/v1/beacon/blocks/")) return true;
  return false;
}

void test_lc_checkpointz_only_beyond_wsp(void) {
  uint32_t known = 1000;
  seed_dummy_sync_period(known);

  ssz_ob_t     inside     = build_lc_sync_finalized_period(known + 2);
  verify_ctx_t inside_ctx = {.chain_id = C4_CHAIN_MAINNET, .sync_data = inside};
  c4_status_t  st         = c4_update_from_sync_data(&inside_ctx);
  TEST_ASSERT_TRUE_MESSAGE(st != C4_PENDING, "LC inside the WSP must not wait on checkpointz");
  TEST_ASSERT_FALSE_MESSAGE(has_block_root_request(&inside_ctx.state), "LC inside the WSP requested a block root");
  c4_state_free(&inside_ctx.state);
  safe_free(inside.bytes.data);

  ssz_ob_t     beyond = build_lc_sync_finalized_period(known + 15);
  verify_ctx_t longg  = {.chain_id = C4_CHAIN_MAINNET, .sync_data = beyond};
  st                  = c4_update_from_sync_data(&longg);
  TEST_ASSERT_EQUAL_INT_MESSAGE(C4_PENDING, st, longg.state.error ? longg.state.error : "LC beyond the WSP did not anchor");
  TEST_ASSERT_TRUE_MESSAGE(has_block_root_request(&longg.state), "LC beyond the WSP did not request a block root");
  c4_state_free(&longg.state);
  safe_free(beyond.bytes.data);
}

static void assert_prover_sync_variant(uint64_t newest, uint64_t required, const char* expect_name) {
  prover_ctx_t* ctx = c4_prover_create("eth_blockNumber", "[]", C4_CHAIN_MAINNET,
                                       C4_PROVER_FLAG_ZK_PROOF | C4_PROVER_FLAG_CHAIN_STORE);
  TEST_ASSERT_NOT_NULL(ctx);
  syncdata_state_t sync = {.newest_period = newest, .required_period = required};
  ssz_builder_t    b    = {0};
  c4_status_t      st   = c4_get_syncdata_proof(ctx, &sync, &b);
  if (expect_name) {
    TEST_ASSERT_NOT_NULL_MESSAGE(b.def, ctx->state.error ? ctx->state.error : "missing sync section");
    TEST_ASSERT_EQUAL_STRING(expect_name, b.def->name);
  }
  else {
    TEST_ASSERT_EQUAL_INT_MESSAGE(C4_SUCCESS, st, ctx->state.error ? ctx->state.error : "empty client should not sync");
    TEST_ASSERT_NULL(b.def);
  }
  buffer_free(&b.fixed);
  buffer_free(&b.dynamic);
  c4_prover_free(ctx);
}

void test_prover_zk_only_beyond_wsp(void) {
  assert_prover_sync_variant(1000, 1001, ETH_SSZ_NAME_LC_SYNC_DATA);
  assert_prover_sync_variant(1000, 1015, ETH_SSZ_NAME_ZK_SYNC_DATA);
  assert_prover_sync_variant(0, 10, NULL);
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_sync);
  RUN_TEST(test_get_validators_pending_client_update_does_not_duplicate_null_url);
  RUN_TEST(test_get_validators_pending_bootstrap_does_not_duplicate_null_url);
  RUN_TEST(test_proof_sync_pending_client_update_does_not_duplicate_null_url);
  RUN_TEST(test_wsp_exceeded_boundary);
  RUN_TEST(test_zk_sync_rejected_without_accept_flag);
  RUN_TEST(test_zk_sync_allowed_when_period_already_known);
  RUN_TEST(test_short_zk_requests_checkpointz_anchor);
  RUN_TEST(test_lc_checkpointz_only_beyond_wsp);
  RUN_TEST(test_prover_zk_only_beyond_wsp);
  return UNITY_END();
}