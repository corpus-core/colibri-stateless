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

#include "colibri.h"
#include "json.h"
#include "state.h"
#include "unity.h"
#include <stdlib.h>
#include <string.h>

void setUp(void) {}

void tearDown(void) {}

void test_verify_create_ctx_args_ownership(void) {
  // json_parse skips leading whitespace. c4_verify_free_ctx frees ctx->args.start,
  // so that pointer must be the malloc base, including when args have a prefix.
  bytes_t proof = {0};
  void*   ctx   = c4_verify_create_ctx(proof, "eth_chainId", "  []", 1, NULL, 0);
  TEST_ASSERT_NOT_NULL(ctx);
  c4_verify_free_ctx(ctx);

  ctx = c4_verify_create_ctx(proof, "eth_chainId", "[]", 1, NULL, 0);
  TEST_ASSERT_NOT_NULL(ctx);
  c4_verify_free_ctx(ctx);
}

void test_verify_create_ctx_rejects_bad_input(void) {
  bytes_t proof = {0};
  // Valid array, but eth_getBalance needs a proof. args_owned is allocated and
  // must be released on the init-failure path.
  TEST_ASSERT_NULL(c4_verify_create_ctx(proof, "eth_getBalance", "  []", 1, NULL, 0));
  TEST_ASSERT_NULL(c4_verify_create_ctx(proof, "eth_chainId", "not-json", 1, NULL, 0));
  TEST_ASSERT_NULL(c4_verify_create_ctx(proof, "eth_chainId", NULL, 1, NULL, 0));
}

/**
 * Sets `len` bytes of `text` as response of a fresh request, from a heap buffer of exactly
 * `len` bytes (no terminator), and checks that the stored copy is NUL-terminated.
 * @param text the response content
 * @param len number of bytes to pass
 * @return the parsed response
 */
static json_t set_and_parse_response(const char* text, uint32_t len) {
  data_request_t req = {0};
  uint8_t*       src = malloc(len ? len : 1);
  if (len) memcpy(src, text, len);
  c4_req_set_response(&req, bytes(src, len), 3);
  free(src); // the request owns a copy

  TEST_ASSERT_NOT_NULL(req.response.data);
  TEST_ASSERT_EQUAL_UINT32(len, req.response.len);
  TEST_ASSERT_EQUAL_UINT8(0, req.response.data[len]);
  TEST_ASSERT_EQUAL_UINT16(3, req.response_node_index);
  if (len) TEST_ASSERT_EQUAL_MEMORY(text, req.response.data, len);

  json_t parsed = json_parse((char*) req.response.data);
  json_t result = {.type = parsed.type, .len = parsed.len};
  free(req.response.data);
  return result;
}

void test_req_set_response_is_nul_terminated(void) {
  // valid JSON
  const char* ok = "{\"result\":\"0x1\"}";
  json_t      js = set_and_parse_response(ok, (uint32_t) strlen(ok));
  TEST_ASSERT_EQUAL(JSON_TYPE_OBJECT, js.type);
  TEST_ASSERT_EQUAL_UINT32(strlen(ok), js.len);

  // truncated / invalid JSON must stop at the terminator instead of reading past the end
  const char* truncated[] = {"{\"result\":[1,2", "\"0x12", "[\"a\\", "{\"a\":\"b\"", "tru", "123"};
  for (size_t i = 0; i < sizeof(truncated) / sizeof(truncated[0]); i++) {
    js = set_and_parse_response(truncated[i], (uint32_t) strlen(truncated[i]));
    if (i == 5)
      TEST_ASSERT_EQUAL(JSON_TYPE_NUMBER, js.type);
    else
      TEST_ASSERT_EQUAL(JSON_TYPE_INVALID, js.type);
  }

  // only part of a longer buffer is passed: the copy ends exactly at `len`
  js = set_and_parse_response("[1,2,3]", 4);
  TEST_ASSERT_EQUAL(JSON_TYPE_INVALID, js.type);

  // empty response
  js = set_and_parse_response("", 0);
  TEST_ASSERT_EQUAL(JSON_TYPE_INVALID, js.type);
}

void test_bytes_dup_is_nul_terminated(void) {
  uint8_t src[4] = {'a', 'b', 'c', 'd'};
  bytes_t copy   = bytes_dup(bytes(src, 3));
  TEST_ASSERT_EQUAL_UINT32(3, copy.len);
  TEST_ASSERT_EQUAL_STRING("abc", (char*) copy.data);
  free(copy.data);

  copy = bytes_dup(NULL_BYTES);
  TEST_ASSERT_NOT_NULL(copy.data);
  TEST_ASSERT_EQUAL_UINT32(0, copy.len);
  TEST_ASSERT_EQUAL_UINT8(0, copy.data[0]);
  free(copy.data);
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_verify_create_ctx_args_ownership);
  RUN_TEST(test_verify_create_ctx_rejects_bad_input);
  RUN_TEST(test_req_set_response_is_nul_terminated);
  RUN_TEST(test_bytes_dup_is_nul_terminated);
  return UNITY_END();
}
