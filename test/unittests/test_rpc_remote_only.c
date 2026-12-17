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

// The RPC context when the remote prover fails, and the proving modes a build without the
// prover (`PROVER=OFF`) refuses. This test builds and runs in both builds: with the prover it
// checks `VERIFY_FLAG_NO_LOCAL_FALLBACK`, without it that the context never proves locally.
// No fixtures: the test answers the context's request itself.

#include "../../src/api/colibri_common.h"
#include "../../src/util/bytes.h"
#include "../../src/util/plugin.h"
#include "unity.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

// Storage that holds nothing: the contexts here never get as far as reading state.
static bool no_get(char* key, buffer_t* buffer) {
  (void) key;
  (void) buffer;
  return false;
}

static void no_set(char* key, bytes_t value) {
  (void) key;
  (void) value;
}

static void no_del(char* key) {
  (void) key;
}

void setUp(void) {
  storage_plugin_t plugin = {.get = no_get, .set = no_set, .del = no_del};
  c4_set_storage_config(&plugin);
}

void tearDown(void) {}

// A remote context for `eth_blockNumber` whose proof request the "remote prover" has
// answered with the error "prover down". The fork-schedule refresh is skipped, so the
// proof request is the context's first.
static c4_rpc_ctx_t* ctx_with_failed_remote_proof(c4_prover_mode_t mode, uint32_t verify_flags) {
  c4_rpc_ctx_t* ctx = c4_rpc_ctx_create("eth_blockNumber", "[]", 1, 0, verify_flags | VERIFY_FLAG_SKIP_FORK_SCHEDULE, mode);
  TEST_ASSERT_NOT_NULL(ctx);
  TEST_ASSERT_EQUAL(C4_PENDING, c4_rpc_execute(ctx));
  data_request_t* req = ctx->rpc_state.requests;
  TEST_ASSERT_NOT_NULL_MESSAGE(req, "the remote proof request");
  TEST_ASSERT_EQUAL(C4_DATA_TYPE_PROVER, req->type);
  TEST_ASSERT_NULL_MESSAGE(req->next, "one request only");
  req->error = strdup("prover down");
  return ctx;
}

static void assert_ends_without_local_proof(c4_prover_mode_t mode, uint32_t verify_flags) {
  c4_rpc_ctx_t* ctx = ctx_with_failed_remote_proof(mode, verify_flags);
  TEST_ASSERT_EQUAL(C4_ERROR, c4_rpc_execute(ctx));
  TEST_ASSERT_EQUAL(RPC_PHASE_DONE, ctx->phase);
  TEST_ASSERT_EQUAL_STRING("remote proof failed (no local proving): prover down", ctx->error);
  TEST_ASSERT_NULL_MESSAGE(ctx->prover, "no local prover was created");
  c4_rpc_ctx_free(ctx);
}

// With the flag a failed remote proof ends the context, in remote and in proxy mode, in
// every build.
void test_no_local_fallback_flag_ends_the_context(void) {
  assert_ends_without_local_proof(C4_PROVER_MODE_REMOTE, VERIFY_FLAG_NO_LOCAL_FALLBACK);
  assert_ends_without_local_proof(C4_PROVER_MODE_PROXY, VERIFY_FLAG_NO_LOCAL_FALLBACK);
}

#ifdef PROVER
// Without the flag a build with the prover proves locally: it creates a prover and asks for
// the data itself, none of it from the remote prover.
void test_failed_remote_proof_falls_back_to_a_local_proof(void) {
  c4_rpc_ctx_t* ctx = ctx_with_failed_remote_proof(C4_PROVER_MODE_REMOTE, 0);
  TEST_ASSERT_EQUAL(C4_PENDING, c4_rpc_execute(ctx));
  TEST_ASSERT_EQUAL(RPC_PHASE_PROVING, ctx->phase);
  TEST_ASSERT_NOT_NULL(ctx->prover);
  c4_state_t* state = c4_rpc_get_state(ctx);
  TEST_ASSERT_NOT_NULL(state);
  TEST_ASSERT_NOT_NULL_MESSAGE(state->requests, "the local prover's own requests");
  for (data_request_t* req = state->requests; req; req = req->next)
    TEST_ASSERT_NOT_EQUAL(C4_DATA_TYPE_PROVER, req->type);
  c4_rpc_ctx_free(ctx);
}
#else
// A build without the prover never proves locally, flag or not.
void test_failed_remote_proof_ends_the_context_without_the_prover(void) {
  assert_ends_without_local_proof(C4_PROVER_MODE_REMOTE, 0);
  assert_ends_without_local_proof(C4_PROVER_MODE_PROXY, 0);
}

// Local, hybrid and light-client mode build (part of) the proof locally: refused.
void test_local_proving_modes_are_refused_without_the_prover(void) {
  c4_prover_mode_t modes[] = {C4_PROVER_MODE_LOCAL, C4_PROVER_MODE_HYBRID, C4_PROVER_MODE_LIGHT_CLIENT};
  for (size_t i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
    c4_rpc_ctx_t* ctx = c4_rpc_ctx_create("eth_blockNumber", "[]", 1, 0, VERIFY_FLAG_SKIP_FORK_SCHEDULE, modes[i]);
    TEST_ASSERT_NOT_NULL(ctx);
    TEST_ASSERT_EQUAL(C4_ERROR, c4_rpc_execute(ctx));
    TEST_ASSERT_NOT_NULL(ctx->error);
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(ctx->error, "PROVER=OFF"), ctx->error);
    c4_rpc_ctx_free(ctx);
  }
}
#endif

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_no_local_fallback_flag_ends_the_context);
#ifdef PROVER
  RUN_TEST(test_failed_remote_proof_falls_back_to_a_local_proof);
#else
  RUN_TEST(test_failed_remote_proof_ends_the_context_without_the_prover);
  RUN_TEST(test_local_proving_modes_are_refused_without_the_prover);
#endif
  return UNITY_END();
}
