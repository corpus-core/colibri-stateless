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

// Regression tests for the RPC_PHASE_FORK_SCHEDULE → RPC_PHASE_INIT
// transition of `c4_rpc_execute` in remote prover mode.
//
// With an empty (or stale) fork-schedule cache, the first `c4_rpc_execute`
// call emits a Beacon-API GET for `/eth/v1/config/fork_schedule` into
// `ctx->rpc_state`. Once that request is answered, the state machine must
// drop it before re-entering INIT: `rpc_handle_remote_proof` treats a
// non-empty `ctx->rpc_state.requests` as "the prover POST was already
// sent" and would otherwise hand the fork-schedule JSON body to the
// verifier as the proof (`Invalid offset for container`).
//
// Every other `c4_rpc_execute` test passes `VERIFY_FLAG_SKIP_FORK_SCHEDULE`,
// so this file is the only one driving the phase end-to-end.

#include "bytes.h"
#include "chains.h"
#include "colibri_common.h"
#include "fork_schedule_cache.h"
#include "plugin.h"
#include "state.h"
#include "unity.h"
#include <stdlib.h>
#include <string.h>

// Mainnet-shaped Beacon-API body (same epochs as the built-in table).
static const char MAINNET_FORK_SCHEDULE[] =
    "{\"data\":["
    "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x00000000\",\"epoch\":\"0\"},"
    "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x01000000\",\"epoch\":\"74240\"},"
    "{\"previous_version\":\"0x01000000\",\"current_version\":\"0x02000000\",\"epoch\":\"144896\"},"
    "{\"previous_version\":\"0x02000000\",\"current_version\":\"0x03000000\",\"epoch\":\"194048\"},"
    "{\"previous_version\":\"0x03000000\",\"current_version\":\"0x04000000\",\"epoch\":\"269568\"},"
    "{\"previous_version\":\"0x04000000\",\"current_version\":\"0x05000000\",\"epoch\":\"364032\"},"
    "{\"previous_version\":\"0x05000000\",\"current_version\":\"0x06000000\",\"epoch\":\"411392\"}"
    "]}";

// --- Empty storage plugin ----------------------------------------------------
//
// Reads always miss (so the fork-schedule cache starts empty and nothing
// leaks in from a `forksched_<chain>` file in the working directory);
// writes are discarded so the test never touches the filesystem.

/**
 * Storage getter that never finds an entry.
 *
 * @param key storage key (ignored)
 * @param out output buffer (left untouched)
 * @return always `false`
 */
static bool empty_get(char* key, buffer_t* out) {
  (void) key;
  (void) out;
  return false;
}

/**
 * Storage setter that discards the value.
 *
 * @param key storage key (ignored)
 * @param value value to store (ignored)
 */
static void discard_set(char* key, bytes_t value) {
  (void) key;
  (void) value;
}

/**
 * Storage delete that does nothing.
 *
 * @param key storage key (ignored)
 */
static void discard_del(char* key) { (void) key; }

void setUp(void) {
  storage_plugin_t p = {.get = empty_get, .set = discard_set, .del = discard_del, .max_sync_states = 3};
  c4_set_storage_config(&p);
  c4_fork_schedule_cache_reset();
}

void tearDown(void) {
  c4_fork_schedule_cache_reset();
  storage_plugin_t empty = {0};
  c4_set_storage_config(&empty);
}

/**
 * Counts the entries in a request list.
 *
 * @param state the state whose `requests` list is counted
 * @return number of `data_request_t` entries
 */
static int count_requests(c4_state_t* state) {
  int n = 0;
  for (data_request_t* r = state->requests; r; r = r->next) n++;
  return n;
}

/**
 * Creates a remote-mode `eth_blockNumber` context, runs it to the
 * fork-schedule request and returns that request.
 *
 * @param out_ctx receives the created context (caller frees it)
 * @return the pending Beacon-API fork-schedule request
 */
static data_request_t* start_until_fork_schedule(c4_rpc_ctx_t** out_ctx) {
  c4_rpc_ctx_t* ctx = c4_rpc_ctx_create("eth_blockNumber", "[]", C4_CHAIN_MAINNET, 0, 0, C4_PROVER_MODE_REMOTE);
  TEST_ASSERT_NOT_NULL(ctx);
  *out_ctx = ctx;

  TEST_ASSERT_EQUAL(C4_PENDING, c4_rpc_execute(ctx));
  data_request_t* req = c4_state_get_pending_request(c4_rpc_get_state(ctx));
  TEST_ASSERT_NOT_NULL(req);
  TEST_ASSERT_EQUAL(C4_DATA_TYPE_BEACON_API, req->type);
  TEST_ASSERT_NOT_NULL(req->url);
  TEST_ASSERT_EQUAL_STRING(C4_FORK_SCHEDULE_BEACON_PATH, req->url);
  return req;
}

/**
 * Asserts that the context moved on to a fresh prover POST and that the
 * drained fork-schedule request is gone from `rpc_state`.
 *
 * @param ctx the RPC context after the fork-schedule answer was consumed
 * @param status the status returned by `c4_rpc_execute`
 */
static void assert_next_is_prover_post(c4_rpc_ctx_t* ctx, c4_status_t status) {
  // Before the fix this returned C4_ERROR with "Invalid offset for container":
  // the fork-schedule JSON was verified as the proof.
  if (ctx->error) TEST_FAIL_MESSAGE(ctx->error);
  TEST_ASSERT_EQUAL(C4_PENDING, status);

  c4_state_t*     state = c4_rpc_get_state(ctx);
  data_request_t* req   = c4_state_get_pending_request(state);
  TEST_ASSERT_NOT_NULL(req);
  TEST_ASSERT_EQUAL(C4_DATA_TYPE_PROVER, req->type);
  TEST_ASSERT_EQUAL(C4_DATA_METHOD_POST, req->method);
  TEST_ASSERT_NULL(req->response.data);
  TEST_ASSERT_EQUAL(1, count_requests(state));
  TEST_ASSERT_NULL(c4_state_get_data_request_by_url(&ctx->rpc_state, (char*) C4_FORK_SCHEDULE_BEACON_PATH));
}

// Successful Beacon answer: the overlay is applied and the next pending
// request is the prover POST.
void test_remote_mode_after_fork_schedule_response_requests_proof(void) {
  c4_rpc_ctx_t*   ctx = NULL;
  data_request_t* req = start_until_fork_schedule(&ctx);

  req->response = bytes_dup(bytes((uint8_t*) MAINNET_FORK_SCHEDULE, sizeof(MAINNET_FORK_SCHEDULE) - 1));
  c4_status_t status = c4_rpc_execute(ctx);

  assert_next_is_prover_post(ctx, status);
  TEST_ASSERT_NOT_NULL(c4_fork_schedule_cache_overlay(C4_CHAIN_MAINNET));
  c4_rpc_ctx_free(ctx);
}

// Failed Beacon fetch: degraded to the built-in table + negative cache,
// and the next pending request is still the prover POST.
void test_remote_mode_after_fork_schedule_error_requests_proof(void) {
  c4_rpc_ctx_t*   ctx = NULL;
  data_request_t* req = start_until_fork_schedule(&ctx);

  req->error         = strdup("beacon unavailable");
  c4_status_t status = c4_rpc_execute(ctx);

  assert_next_is_prover_post(ctx, status);
  c4_rpc_ctx_free(ctx);
}

// Unparseable Beacon answer: same degradation path as an error.
void test_remote_mode_after_garbage_fork_schedule_requests_proof(void) {
  c4_rpc_ctx_t*   ctx = NULL;
  data_request_t* req = start_until_fork_schedule(&ctx);

  req->response      = bytes_dup(bytes((uint8_t*) "not json", 8));
  c4_status_t status = c4_rpc_execute(ctx);

  assert_next_is_prover_post(ctx, status);
  c4_rpc_ctx_free(ctx);
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_remote_mode_after_fork_schedule_response_requests_proof);
  RUN_TEST(test_remote_mode_after_fork_schedule_error_requests_proof);
  RUN_TEST(test_remote_mode_after_garbage_fork_schedule_requests_proof);
  return UNITY_END();
}
