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

// Sender recovery reads `r` and `s` from RLP supplied by the proof. Items longer
// than 32 bytes must be rejected before they are copied into the 65-byte signature.

#include "bytes.h"
#include "eth_tx.h"
#include "eth_verify.h"
#include "rlp.h"
#include "state.h"
#include "unity.h"
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

/**
 * Appends an RLP item of `len` bytes, all set to `fill`.
 *
 * @param buf RLP payload being built
 * @param len item length in bytes (at most 64)
 * @param fill byte value of every item byte
 */
static void add_filled(buffer_t* buf, uint32_t len, uint8_t fill) {
  uint8_t tmp[64] = {0};
  memset(tmp, fill, len);
  rlp_add_item(buf, bytes(tmp, len));
}

/**
 * Builds a legacy transaction with the given `r` and `s` lengths.
 *
 * @param buf output buffer for the serialized transaction
 * @param r_len length of the `r` item
 * @param s_len length of the `s` item
 */
static void legacy_tx(buffer_t* buf, uint32_t r_len, uint32_t s_len) {
  rlp_add_uint64(buf, 1);     // nonce
  rlp_add_uint64(buf, 1);     // gasPrice
  rlp_add_uint64(buf, 21000); // gas
  add_filled(buf, 20, 0x11);  // to
  rlp_add_uint64(buf, 0);     // value
  rlp_add_item(buf, NULL_BYTES);
  rlp_add_uint64(buf, 37); // v (EIP-155, chain id 1)
  add_filled(buf, r_len, 0xaa);
  add_filled(buf, s_len, 0xbb);
  rlp_to_list(buf);
}

/**
 * Builds an EIP-1559 transaction with the given `r` and `s` lengths.
 *
 * @param buf output buffer for the serialized transaction
 * @param r_len length of the `r` item
 * @param s_len length of the `s` item
 */
static void eip1559_tx(buffer_t* buf, uint32_t r_len, uint32_t s_len) {
  uint8_t type = 2;
  rlp_add_uint64(buf, 1);     // chainId
  rlp_add_uint64(buf, 0);     // nonce
  rlp_add_uint64(buf, 1);     // maxPriorityFeePerGas
  rlp_add_uint64(buf, 1);     // maxFeePerGas
  rlp_add_uint64(buf, 21000); // gas
  add_filled(buf, 20, 0x11);  // to
  rlp_add_uint64(buf, 0);     // value
  rlp_add_item(buf, NULL_BYTES);
  rlp_add_list(buf, NULL_BYTES); // accessList
  rlp_add_uint64(buf, 0);        // yParity
  add_filled(buf, r_len, 0xaa);
  add_filled(buf, s_len, 0xbb);
  rlp_to_list(buf);
  buffer_splice(buf, 0, 0, bytes(&type, 1));
}

/**
 * Runs sender recovery and expects it to fail with an error message.
 *
 * @param raw serialized transaction
 */
static void expect_rejected(bytes_t raw) {
  verify_ctx_t ctx         = {0};
  uint8_t      address[20] = {0};
  TEST_ASSERT_FALSE(c4_tx_create_from_address(&ctx, raw, address));
  TEST_ASSERT_NOT_NULL(ctx.state.error);
  c4_state_free(&ctx.state);
}

void test_legacy_oversized_r_rejected(void) {
  buffer_t buf = {0};
  legacy_tx(&buf, 64, 32);
  expect_rejected(buf.data);
  buffer_free(&buf);
}

void test_legacy_oversized_s_rejected(void) {
  buffer_t buf = {0};
  legacy_tx(&buf, 32, 33);
  expect_rejected(buf.data);
  buffer_free(&buf);
}

void test_eip1559_oversized_r_rejected(void) {
  buffer_t buf = {0};
  eip1559_tx(&buf, 33, 32);
  expect_rejected(buf.data);
  buffer_free(&buf);
}

void test_eip1559_oversized_s_rejected(void) {
  buffer_t buf = {0};
  eip1559_tx(&buf, 32, 64);
  expect_rejected(buf.data);
  buffer_free(&buf);
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_legacy_oversized_r_rejected);
  RUN_TEST(test_legacy_oversized_s_rejected);
  RUN_TEST(test_eip1559_oversized_r_rejected);
  RUN_TEST(test_eip1559_oversized_s_rejected);
  return UNITY_END();
}
