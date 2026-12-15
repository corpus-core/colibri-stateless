/*
 * Copyright (c) 2026 corpus.core GmbH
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

// Regression coverage for the delayed same-node retry in `c4_send_eth_rpc`
// when an RPC node has not imported the requested block yet.
//
// Motivation: a client asks for `eth_blockNumber` and immediately sends an
// `eth_call` for that block. `eth_createAccessList` succeeds, but the
// following `eth_getProof` hits a load-balanced node which is a few hundred
// milliseconds behind and answers `no state found for block number N`.
// Instead of failing the proof, the prover must wait and retry.

#include "eth_req.h"
#include "json.h"
#include "prover.h"
#include "state.h"
#include "unity.h"
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

#define PROOF_PARAMS "[\"0x29fcb43b46531bca003ddc8fcb67ffe91900c762\",[],\"0x3e86bdc\"]"

/**
 * Sends the eth_getProof request once, so the context holds a pending request.
 *
 * @param ctx the prover context
 * @return the queued data request
 */
static data_request_t* queue_proof_request(prover_ctx_t* ctx) {
  json_t          result = {0};
  data_request_t* req    = NULL;
  TEST_ASSERT_EQUAL_INT(C4_PENDING, c4_send_eth_rpc(ctx, "eth_getProof", PROOF_PARAMS, 0, &result, &req));
  TEST_ASSERT_NOT_NULL(req);
  return req;
}

/**
 * Re-runs `c4_send_eth_rpc` for the same request.
 *
 * @param ctx the prover context
 * @return the status of the call
 */
static c4_status_t resend(prover_ctx_t* ctx) {
  json_t result = {0};
  return c4_send_eth_rpc(ctx, "eth_getProof", PROOF_PARAMS, 0, &result, NULL);
}

// The server host classified the error and stored it in `req->error`.
void test_host_error_retries_with_backoff_then_fails(void) {
  prover_ctx_t ctx = {.method = "eth_call", .chain_id = C4_CHAIN_MAINNET};
  data_request_t* req = queue_proof_request(&ctx);

  uint32_t expected_delays[] = {500, 1000, 2000};
  for (int i = 0; i < 3; i++) {
    req->error = strdup("JSON-RPC internal error (code: -32603): no state found for block number 65563612");
    TEST_ASSERT_EQUAL_INT(C4_PENDING, resend(&ctx));
    TEST_ASSERT_NULL(req->error);
    TEST_ASSERT_EQUAL_UINT32(expected_delays[i], req->delay);
    TEST_ASSERT_EQUAL_UINT16(i + 1, req->retry_count);
  }

  // retry budget exhausted -> the error is reported
  req->error = strdup("JSON-RPC internal error (code: -32603): no state found for block number 65563612");
  TEST_ASSERT_EQUAL_INT(C4_ERROR, resend(&ctx));
  TEST_ASSERT_NOT_NULL(ctx.state.error);
  c4_state_free(&ctx.state);
}

// Hosts that pass the raw JSON-RPC response (CLI, bindings).
void test_raw_response_error_retries(void) {
  prover_ctx_t    ctx  = {.method = "eth_call", .chain_id = C4_CHAIN_MAINNET};
  data_request_t* req  = queue_proof_request(&ctx);
  const char*     body = "{\"jsonrpc\":\"2.0\",\"id\":1,\"error\":{\"code\":-32603,\"message\":\"no state found for block number 65563612\"}}";
  req->response        = bytes(strdup(body), (uint32_t) strlen(body));
  TEST_ASSERT_EQUAL_INT(C4_PENDING, resend(&ctx));
  TEST_ASSERT_NULL(req->response.data);
  TEST_ASSERT_EQUAL_UINT32(500, req->delay);
  c4_state_free(&ctx.state);
}

// Unrelated errors still fail immediately.
void test_other_error_fails_immediately(void) {
  prover_ctx_t    ctx = {.method = "eth_call", .chain_id = C4_CHAIN_MAINNET};
  data_request_t* req = queue_proof_request(&ctx);
  req->error          = strdup("JSON-RPC server error (code: -32000): execution reverted");
  TEST_ASSERT_EQUAL_INT(C4_ERROR, resend(&ctx));
  TEST_ASSERT_EQUAL_UINT16(0, req->retry_count);
  c4_state_free(&ctx.state);
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_host_error_retries_with_backoff_then_fails);
  RUN_TEST(test_raw_response_error_retries);
  RUN_TEST(test_other_error_fails_immediately);
  return UNITY_END();
}
