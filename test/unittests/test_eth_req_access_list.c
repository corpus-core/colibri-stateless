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

// Regression coverage for the zero-address sender-balance injection in
// `eth_create_access_list` (src/chains/eth/prover/eth_req.c).
//
// Motivation: Arbitrum Nitro (and Geth with `rpc.gascap = 0`) populate
// `eth_createAccessList` requests with `MaxUint64/2` gas and a fee-oracle gas
// price. The zero-address default sender does not hold enough ETH to pass
// `buyGas` against those defaults, so the RPC fails with
//   "insufficient funds for gas * price + value: address 0x0..0"
// before the access-list walker even runs.
//
// The fix merges a synthetic `balance` override for the zero address into the
// outbound RPC body whenever the caller leaves `from` unset or sends from the
// zero address. These tests drive `eth_create_access_list` directly and
// inspect the queued `data_request_t` payload to prove the merge rules hold:
//
//   1. no `from`                       -> override injected
//   2. non-zero `from`                 -> override NOT injected
//   3. explicit `from = 0x0`           -> override injected, user overrides merged
//   4. caller already set balance on 0x0 -> caller value preserved
//   5. caller set code on 0x0 without balance -> balance spliced in, code kept
//   6. caller provided foreign-address override but no 0x0 -> both present

#include "bytes.h"
#include "crypto.h"
#include "eth_req.h"
#include "json.h"
#include "prover.h"
#include "state.h"
#include "unity.h"
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

// The maximum uint256 value injected for the zero address. Matches
// ETH_ZERO_SENDER_BALANCE_HEX in eth_req.c.
#define INJECTED_BALANCE \
  "0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"

// Extract the `params[2]` element from the pending JSON-RPC payload the prover
// context has queued for eth_createAccessList. Returns a copy that the caller
// must free; returns NULL if no override object was serialized.
static char* pop_access_list_overrides(prover_ctx_t* ctx) {
  data_request_t* req = c4_state_get_pending_request(&ctx->state);
  TEST_ASSERT_NOT_NULL_MESSAGE(req, "no pending eth_createAccessList request was created");
  TEST_ASSERT_NOT_NULL_MESSAGE(req->payload.data, "pending request has no payload");

  json_t payload = json_parse((char*) req->payload.data);
  TEST_ASSERT_EQUAL_INT(JSON_TYPE_OBJECT, payload.type);

  char* method = json_as_string(json_get(payload, "method"), NULL);
  TEST_ASSERT_EQUAL_STRING("eth_createAccessList", method);
  safe_free(method);

  json_t params    = json_get(payload, "params");
  json_t overrides = json_at(params, 2);
  if (overrides.type == JSON_TYPE_NOT_FOUND || overrides.type == JSON_TYPE_INVALID) return NULL;
  return json_as_string(overrides, NULL);
}

// Drive eth_create_access_list once with the given `tx` and optional user
// `state_overrides`. Both strings must stay alive while the returned payload
// is parsed -- the json_t tokens inside eth_create_access_list are zero-copy
// views. Returns the heap-allocated overrides JSON string (NULL if none).
static char* run_access_list(const char* tx_str, const char* overrides_str) {
  json_t       tx        = json_parse(tx_str);
  json_t       overrides = overrides_str ? json_parse(overrides_str) : (json_t) {0};
  prover_ctx_t ctx       = {0};
  ctx.method             = "eth_call";
  ctx.chain_id           = C4_CHAIN_MAINNET;

  json_t      trace  = {0};
  c4_status_t status = eth_create_access_list(&ctx, tx, &trace, 0x1234, overrides);
  TEST_ASSERT_EQUAL_INT_MESSAGE(C4_PENDING, status,
                                ctx.state.error ? ctx.state.error : "expected C4_PENDING");

  char* out = pop_access_list_overrides(&ctx);
  c4_state_free(&ctx.state);
  return out;
}

// -------- Assertions ---------------------------------------------------------

// Check that `overrides_json` contains an override for the zero address with
// the injected max balance.
static void assert_has_injected_zero_balance(const char* overrides_json) {
  TEST_ASSERT_NOT_NULL_MESSAGE(overrides_json, "no overrides object was sent to the RPC");
  json_t overrides = json_parse(overrides_json);
  TEST_ASSERT_EQUAL_INT_MESSAGE(JSON_TYPE_OBJECT, overrides.type, "overrides must be an object");

  bool    found = false;
  bytes_t key   = NULL_BYTES;
  json_for_each_property(overrides, acc, key) {
    uint8_t  addr[20] = {0};
    buffer_t buf      = stack_buffer(addr);
    json_t   key_json = {.type = JSON_TYPE_STRING, .start = (const char*) key.data - 1, .len = key.len + 2};
    bytes_t  decoded  = json_as_bytes(key_json, &buf);
    if (decoded.len == 20 && bytes_all_zero(decoded)) {
      found          = true;
      json_t balance = json_get(acc, "balance");
      char*  bal_str = json_as_string(balance, NULL);
      TEST_ASSERT_NOT_NULL_MESSAGE(bal_str, "zero-address override has no balance");
      TEST_ASSERT_EQUAL_STRING_MESSAGE(INJECTED_BALANCE, bal_str,
                                       "zero-address balance does not match the injected max");
      safe_free(bal_str);
    }
  }
  TEST_ASSERT_TRUE_MESSAGE(found, "no zero-address entry in overrides");
}

// Check that the zero-address balance in the overrides matches `expected`.
static void assert_zero_balance_equals(const char* overrides_json, const char* expected) {
  TEST_ASSERT_NOT_NULL(overrides_json);
  json_t overrides = json_parse(overrides_json);
  TEST_ASSERT_EQUAL_INT(JSON_TYPE_OBJECT, overrides.type);

  bool    found = false;
  bytes_t key   = NULL_BYTES;
  json_for_each_property(overrides, acc, key) {
    uint8_t  addr[20] = {0};
    buffer_t buf      = stack_buffer(addr);
    json_t   key_json = {.type = JSON_TYPE_STRING, .start = (const char*) key.data - 1, .len = key.len + 2};
    bytes_t  decoded  = json_as_bytes(key_json, &buf);
    if (decoded.len == 20 && bytes_all_zero(decoded)) {
      found         = true;
      char* bal_str = json_as_string(json_get(acc, "balance"), NULL);
      TEST_ASSERT_EQUAL_STRING(expected, bal_str);
      safe_free(bal_str);
    }
  }
  TEST_ASSERT_TRUE(found);
}

// Look up a non-zero-address override and return the raw code string the
// caller supplied, to prove other fields of the zero-address override survive
// the merge.
static char* get_field_on_zero_account(const char* overrides_json, const char* field) {
  json_t  overrides = json_parse(overrides_json);
  bytes_t key       = NULL_BYTES;
  json_for_each_property(overrides, acc, key) {
    uint8_t  addr[20] = {0};
    buffer_t buf      = stack_buffer(addr);
    json_t   key_json = {.type = JSON_TYPE_STRING, .start = (const char*) key.data - 1, .len = key.len + 2};
    bytes_t  decoded  = json_as_bytes(key_json, &buf);
    if (decoded.len == 20 && bytes_all_zero(decoded))
      return json_as_string(json_get(acc, field), NULL);
  }
  return NULL;
}

// Confirms a user override for a foreign (non-zero) address passes through
// the merge unchanged. Compares the serialized 42-char lowercase address key
// case-insensitively.
static void assert_has_address_with_balance(const char* overrides_json,
                                            const char* address_lower_42,
                                            const char* expected_balance) {
  json_t  overrides = json_parse(overrides_json);
  bool    found     = false;
  bytes_t key       = NULL_BYTES;
  json_for_each_property(overrides, acc, key) {
    char key_buf[64] = {0};
    if (key.len >= sizeof(key_buf)) continue;
    memcpy(key_buf, key.data, key.len);
    // Compare case-insensitively.
    bool match = key.len == strlen(address_lower_42);
    for (uint32_t i = 0; match && i < key.len; i++) {
      char a = key_buf[i];
      char b = address_lower_42[i];
      if (a >= 'A' && a <= 'Z') a = (char) (a - 'A' + 'a');
      if (b >= 'A' && b <= 'Z') b = (char) (b - 'A' + 'a');
      if (a != b) match = false;
    }
    if (!match) continue;
    found         = true;
    char* bal_str = json_as_string(json_get(acc, "balance"), NULL);
    TEST_ASSERT_EQUAL_STRING(expected_balance, bal_str);
    safe_free(bal_str);
  }
  TEST_ASSERT_TRUE_MESSAGE(found, "expected address override was not present");
}

// -------- Tests --------------------------------------------------------------

// :: No `from`: sender defaults to the zero address, so the sender-balance
// override must be injected to clear Nitro/Geth's affordability check.
void test_missing_from_injects_zero_balance(void) {
  char* overrides = run_access_list("{\"to\":\"0xaabbccddeeff00112233445566778899aabbccdd\",\"data\":\"0x\"}", NULL);
  assert_has_injected_zero_balance(overrides);
  safe_free(overrides);
}

// :: Non-zero `from`: the caller gave an explicit sender, so other `BALANCE`
// semantics matter -- no injection.
void test_nonzero_from_skips_injection(void) {
  char* overrides = run_access_list(
      "{\"from\":\"0x1111111111111111111111111111111111111111\","
      "\"to\":\"0xaabbccddeeff00112233445566778899aabbccdd\",\"data\":\"0x\"}",
      NULL);
  TEST_ASSERT_NULL_MESSAGE(overrides, "non-zero `from` must not trigger any state overrides");
}

// :: Explicit zero `from`: the caller sends from the canonical 42-char zero
// address. Upstream schema validation already enforces this exact shape, so
// matching on decoded 20 bytes is what production hits.
void test_explicit_zero_from_injects(void) {
  char* overrides = run_access_list(
      "{\"from\":\"0x0000000000000000000000000000000000000000\","
      "\"to\":\"0xaabbccddeeff00112233445566778899aabbccdd\",\"data\":\"0x\"}",
      NULL);
  assert_has_injected_zero_balance(overrides);
  safe_free(overrides);
}

// :: Caller already set a balance on the zero address -> keep their value.
void test_caller_balance_wins(void) {
  const char* caller_balance = "0x2a";
  char*       overrides      = run_access_list(
      "{\"to\":\"0xaabbccddeeff00112233445566778899aabbccdd\",\"data\":\"0x\"}",
      "{\"0x0000000000000000000000000000000000000000\":{\"balance\":\"0x2a\"}}");
  assert_zero_balance_equals(overrides, caller_balance);
  safe_free(overrides);
}

// :: Caller set `code` on the zero address but no balance -> balance spliced
// into the SAME override object so `code` survives the merge.
void test_balance_spliced_into_existing_object(void) {
  char* overrides = run_access_list(
      "{\"to\":\"0xaabbccddeeff00112233445566778899aabbccdd\",\"data\":\"0x\"}",
      "{\"0x0000000000000000000000000000000000000000\":{\"code\":\"0x6001\"}}");
  assert_has_injected_zero_balance(overrides);
  char* code = get_field_on_zero_account(overrides, "code");
  TEST_ASSERT_NOT_NULL_MESSAGE(code, "existing `code` field must survive the merge");
  TEST_ASSERT_EQUAL_STRING("0x6001", code);
  safe_free(code);
  safe_free(overrides);
}

// :: Foreign-address override only -> zero-address entry appended, foreign
// override passes through unchanged.
void test_foreign_override_passthrough(void) {
  const char* foreign = "0xdeadbeef00000000000000000000000000000001";
  char*       input   = (char*) safe_malloc(256);
  snprintf(input, 256, "{\"%s\":{\"balance\":\"0x7b\"}}", foreign);
  char* overrides = run_access_list(
      "{\"to\":\"0xaabbccddeeff00112233445566778899aabbccdd\",\"data\":\"0x\"}",
      input);
  safe_free(input);

  assert_has_injected_zero_balance(overrides);
  assert_has_address_with_balance(overrides, foreign, "0x7b");
  safe_free(overrides);
}

// :: Same test as above but with the foreign override given before the zero
// address: the merge keeps iteration order and still appends the zero entry.
void test_foreign_override_plus_explicit_zero(void) {
  const char* input =
      "{\"0xdeadbeef00000000000000000000000000000001\":{\"balance\":\"0x7b\"},"
      "\"0x0000000000000000000000000000000000000000\":{\"code\":\"0xfe\"}}";
  char* overrides = run_access_list(
      "{\"to\":\"0xaabbccddeeff00112233445566778899aabbccdd\",\"data\":\"0x\"}",
      input);
  assert_has_injected_zero_balance(overrides);
  assert_has_address_with_balance(overrides, "0xdeadbeef00000000000000000000000000000001", "0x7b");
  char* code = get_field_on_zero_account(overrides, "code");
  TEST_ASSERT_EQUAL_STRING("0xfe", code);
  safe_free(code);
  safe_free(overrides);
}

// :: Explicit `"from": null`: JSON-RPC treats it as "no sender", so the
// injection must trigger. Pins the otherwise-dead `JSON_TYPE_NULL` branch of
// `tx_sender_is_zero_or_missing`.
void test_null_from_injects(void) {
  char* overrides = run_access_list(
      "{\"from\":null,\"to\":\"0xaabbccddeeff00112233445566778899aabbccdd\",\"data\":\"0x\"}",
      NULL);
  assert_has_injected_zero_balance(overrides);
  safe_free(overrides);
}

// :: Empty user overrides object `{}`: the loop body never executes,
// `zero_seen` stays false, and only the canonical zero-address entry is
// appended. Pins the "nothing to iterate" path separately from the
// "no overrides at all" path.
void test_empty_user_overrides_still_injects(void) {
  char* overrides = run_access_list(
      "{\"to\":\"0xaabbccddeeff00112233445566778899aabbccdd\",\"data\":\"0x\"}",
      "{}");
  assert_has_injected_zero_balance(overrides);
  safe_free(overrides);
}

// :: Zero-address override with an empty object body `{}`: the property
// walker emits no fields and the injected balance becomes the sole property.
// Pins the post-fix behaviour where the old `acc.len--` splice would have
// produced `{,}`.
void test_zero_override_empty_object_body(void) {
  char* overrides = run_access_list(
      "{\"to\":\"0xaabbccddeeff00112233445566778899aabbccdd\",\"data\":\"0x\"}",
      "{\"0x0000000000000000000000000000000000000000\":{}}");
  assert_has_injected_zero_balance(overrides);
  safe_free(overrides);
}

// :: Zero-address override with internal whitespace (`{ }`): the raw
// `acc.len--` splice would emit `{ ,"balance":...}` and fail upstream. The
// property-walker rewrite produces a clean `{"balance":...}`.
void test_zero_override_whitespace_object_body(void) {
  char* overrides = run_access_list(
      "{\"to\":\"0xaabbccddeeff00112233445566778899aabbccdd\",\"data\":\"0x\"}",
      "{\"0x0000000000000000000000000000000000000000\":{   }}");
  assert_has_injected_zero_balance(overrides);
  safe_free(overrides);
}

// :: Zero-address override with a trailing comma (`{"code":"0x01", }`):
// `json_parse` tolerates the trailing comma, so the raw-splice approach would
// emit `{"code":"0x01", ,"balance":...}` -- invalid JSON. The property walker
// re-serialises each field cleanly.
void test_zero_override_trailing_comma(void) {
  char* overrides = run_access_list(
      "{\"to\":\"0xaabbccddeeff00112233445566778899aabbccdd\",\"data\":\"0x\"}",
      "{\"0x0000000000000000000000000000000000000000\":{\"code\":\"0x01\", }}");
  assert_has_injected_zero_balance(overrides);
  char* code = get_field_on_zero_account(overrides, "code");
  TEST_ASSERT_NOT_NULL_MESSAGE(code, "existing `code` must survive the clean-rewrite merge");
  TEST_ASSERT_EQUAL_STRING("0x01", code);
  safe_free(code);
  safe_free(overrides);
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_missing_from_injects_zero_balance);
  RUN_TEST(test_nonzero_from_skips_injection);
  RUN_TEST(test_explicit_zero_from_injects);
  RUN_TEST(test_caller_balance_wins);
  RUN_TEST(test_balance_spliced_into_existing_object);
  RUN_TEST(test_foreign_override_passthrough);
  RUN_TEST(test_foreign_override_plus_explicit_zero);
  RUN_TEST(test_null_from_injects);
  RUN_TEST(test_empty_user_overrides_still_injects);
  RUN_TEST(test_zero_override_empty_object_body);
  RUN_TEST(test_zero_override_whitespace_object_body);
  RUN_TEST(test_zero_override_trailing_comma);
  return UNITY_END();
}
