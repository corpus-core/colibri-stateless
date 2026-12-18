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

// Tests for the input validation rules documented in src/input_validation.md.

#include "bytes.h"
#include "colibri.h"
#include "colibri_common.h"
#include "eth_call_account.h"
#include "state.h"
#include "unity.h"
#include <stdlib.h>
#include <string.h>

void setUp(void) {}

void tearDown(void) {}

void test_hex_to_bytes_checks_size_before_writing(void) {
  uint8_t data[4] = {0xAA, 0xAA, 0xAA, 0xAA};

  // odd length into an empty buffer: nothing may be written
  TEST_ASSERT_EQUAL_INT(-1, hex_to_bytes("abc", -1, bytes(data, 0)));
  TEST_ASSERT_EQUAL_HEX8(0xAA, data[0]);

  // one byte too small
  TEST_ASSERT_EQUAL_INT(-1, hex_to_bytes("0x0102030405", -1, bytes(data, 2)));
  TEST_ASSERT_EQUAL_HEX8(0xAA, data[0]);

  // invalid leading nibble of an odd-length string
  TEST_ASSERT_EQUAL_INT(-1, hex_to_bytes("zab", -1, bytes(data, 4)));

  // exact fit, with and without prefix, odd and even
  TEST_ASSERT_EQUAL_INT(2, hex_to_bytes("0x0102", -1, bytes(data, 2)));
  TEST_ASSERT_EQUAL_HEX8(0x01, data[0]);
  TEST_ASSERT_EQUAL_HEX8(0x02, data[1]);
  TEST_ASSERT_EQUAL_INT(2, hex_to_bytes("abc", -1, bytes(data, 2)));
  TEST_ASSERT_EQUAL_HEX8(0x0a, data[0]);
  TEST_ASSERT_EQUAL_HEX8(0xbc, data[1]);
  TEST_ASSERT_EQUAL_INT(0, hex_to_bytes("0x", -1, bytes(data, 0)));

  TEST_ASSERT_EQUAL_INT(-1, hex_to_bytes(NULL, -1, bytes(data, 4)));
  TEST_ASSERT_EQUAL_INT(-1, hex_to_bytes("01", -2, bytes(data, 4)));
}

void test_req_set_response_replaces_and_resets_validation(void) {
  data_request_t req = {0};
  c4_req_set_response(&req, bytes((uint8_t*) "{\"result\":1}", 12), 1);
  req.validated  = true;
  req.result_len = 1;
  req.result_src = req.response.data;

  // a second response must not inherit the validation of the first one
  c4_req_set_response(&req, bytes((uint8_t*) "{\"x\"", 4), 2);
  TEST_ASSERT_FALSE(req.validated);
  TEST_ASSERT_EQUAL_UINT32(0, req.result_len);
  TEST_ASSERT_NULL(req.result_src);
  TEST_ASSERT_EQUAL_UINT32(4, req.response.len);
  TEST_ASSERT_EQUAL_UINT8(0, req.response.data[4]);
  TEST_ASSERT_EQUAL_UINT16(2, req.response_node_index);

  // NULL data with a length is ignored
  c4_req_set_response(&req, bytes(NULL, 10), 3);
  TEST_ASSERT_EQUAL_UINT32(4, req.response.len);

  // NULL request is ignored
  c4_req_set_response(NULL, bytes((uint8_t*) "x", 1), 0);
  c4_req_set_error(NULL, "x", 0);

  free(req.response.data);
}

void test_req_set_error_copies_and_replaces(void) {
  data_request_t req = {0};
  c4_req_set_error(&req, NULL, 0);
  TEST_ASSERT_EQUAL_STRING("unknown error", req.error);
  c4_req_set_error(&req, "boom", 1);
  TEST_ASSERT_EQUAL_STRING("boom", req.error);
  free(req.error);
}

/**
 * Creates a remote-mode RPC context, sets the given witness keys and returns its JSON status.
 * @param keys the witness keys as hex string
 * @return the JSON status (caller frees)
 */
static char* rpc_status_with_witness_keys(const char* keys) {
  void* ctx = c4_create_rpc_ctx("eth_blockNumber", "[]", 1, 0, 0, C4_PROVER_MODE_REMOTE);
  c4_rpc_set_witness_keys(ctx, keys);
  char* status = c4_rpc_execute_json_status(ctx);
  c4_free_rpc_ctx(ctx);
  return status;
}

void test_malformed_rpc_witness_keys_fail_closed(void) {
  // 21 bytes: not a multiple of an address
  char* status = rpc_status_with_witness_keys("0x000102030405060708090a0b0c0d0e0f1011121314ff");
  TEST_ASSERT_NOT_NULL(strstr(status, "invalid witness keys"));
  free(status);

  // right length, but not hex
  status = rpc_status_with_witness_keys("0xzz0102030405060708090a0b0c0d0e0f10111213");
  TEST_ASSERT_NOT_NULL(strstr(status, "invalid witness keys"));
  free(status);

  // a valid key does not end the request
  status = rpc_status_with_witness_keys("0x000102030405060708090a0b0c0d0e0f10111213");
  TEST_ASSERT_NULL(strstr(status, "invalid witness keys"));
  free(status);
}

void test_malformed_verify_witness_keys_fail_closed(void) {
  verify_ctx_t ctx = {0};
  c4i_verify_set_witness_keys(&ctx, "0x000102030405060708090a0b0c0d0e0f1011121314ff");
  TEST_ASSERT_NULL(ctx.witness_keys.data);
  TEST_ASSERT_NOT_NULL(ctx.state.error);
  c4_state_free(&ctx.state);

  memset(&ctx, 0, sizeof(ctx));
  c4i_verify_set_witness_keys(&ctx, "0x000102030405060708090a0b0c0d0e0f10111213");
  TEST_ASSERT_EQUAL_UINT32(20, ctx.witness_keys.len);
  TEST_ASSERT_NULL(ctx.state.error);
  free(ctx.witness_keys.data);
}

void test_account_cache_storage_count_cannot_wrap(void) {
  // 121 bytes header with version 1 and a storage count chosen so that
  // 121 + count * 73 wraps to 2 in 32-bit arithmetic.
  uint8_t data[121] = {0};
  data[0]           = 1; // CACHE_VERSION
  uint32_to_le(data + 117, 353011009u);
  call_account_t acc = {0};
  TEST_ASSERT_FALSE(eth_call_account_deserialize(bytes(data, sizeof(data)), &acc));
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_hex_to_bytes_checks_size_before_writing);
  RUN_TEST(test_req_set_response_replaces_and_resets_validation);
  RUN_TEST(test_req_set_error_copies_and_replaces);
  RUN_TEST(test_malformed_rpc_witness_keys_fail_closed);
  RUN_TEST(test_malformed_verify_witness_keys_fail_closed);
  RUN_TEST(test_account_cache_storage_count_cannot_wrap);
  return UNITY_END();
}
