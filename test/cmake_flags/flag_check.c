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

// Runtime check for the CMake flag matrix (scripts/test_cmake_flags.sh).
//
// For every RPC method that belongs to an ETH_* feature option, the check asserts:
// - feature enabled:  the method is classified as supported (proofable/local/unproofable).
// - feature disabled: the method is classified as `METHOD_NOT_SUPPORTED`, and both
//   `c4_verify_init` and (if built) the unified RPC API `c4_rpc_execute` fail with a
//   readable "not supported" error, without issuing any network request.

#include "chains.h"
#include "json.h"
#include "state.h"
#include "verify.h"
#ifdef CHECK_RPC_API
#include "colibri_common.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  const char* method;
  const char* params;
  const char* flag;
  int         enabled;
} method_case_t;

static const method_case_t cases[] = {
    {"eth_call", "[{\"to\":\"0x0000000000000000000000000000000000000001\"},\"latest\"]", "ETH_CALL", EXPECT_ETH_CALL},
    {"colibri_simulateTransaction", "[{\"to\":\"0x0000000000000000000000000000000000000001\"},\"latest\"]", "ETH_CALL", EXPECT_ETH_CALL},
    {"eth_getBalance", "[\"0x0000000000000000000000000000000000000001\",\"latest\"]", "ETH_ACCOUNT", EXPECT_ETH_ACCOUNT},
    {"eth_getStorageAt", "[\"0x0000000000000000000000000000000000000001\",\"0x0\",\"latest\"]", "ETH_ACCOUNT", EXPECT_ETH_ACCOUNT},
    {"eth_getProof", "[\"0x0000000000000000000000000000000000000001\",[],\"latest\"]", "ETH_ACCOUNT", EXPECT_ETH_ACCOUNT},
    {"eth_getBlockByNumber", "[\"latest\",false]", "ETH_BLOCK", EXPECT_ETH_BLOCK},
    {"eth_blockNumber", "[]", "ETH_BLOCK", EXPECT_ETH_BLOCK},
    {"eth_getTransactionByHash", "[\"0x0000000000000000000000000000000000000000000000000000000000000001\"]", "ETH_TX", EXPECT_ETH_TX},
    {"eth_getTransactionReceipt", "[\"0x0000000000000000000000000000000000000000000000000000000000000001\"]", "ETH_RECEIPT", EXPECT_ETH_RECEIPT},
    {"eth_getBlockReceipts", "[\"latest\"]", "ETH_RECEIPT", EXPECT_ETH_RECEIPT},
    {"eth_getLogs", "[{\"fromBlock\":\"0x1\",\"toBlock\":\"0x2\"}]", "ETH_LOGS", EXPECT_ETH_LOGS},
    {"eth_chainId", "[]", "ETH_UTIL", EXPECT_ETH_UTIL},
    {"web3_sha3", "[\"0x00\"]", "ETH_UTIL", EXPECT_ETH_UTIL},
};

static int failures = 0;

/**
 * Reports a failed expectation.
 *
 * @param c the case that failed
 * @param msg description of the failure
 * @param detail optional detail (e.g. the error returned by the library), may be NULL
 */
static void fail(const method_case_t* c, const char* msg, const char* detail) {
  failures++;
  printf("  FAIL %-30s (%s=%s): %s%s%s\n", c->method, c->flag, c->enabled ? "ON" : "OFF", msg,
         detail ? " -> " : "", detail ? detail : "");
}

/**
 * Returns a readable name of a method type.
 *
 * @param t the method type
 * @return static string with the enum name
 */
static const char* type_name(method_type_t t) {
  switch (t) {
    case METHOD_UNDEFINED: return "UNDEFINED";
    case METHOD_PROOFABLE: return "PROOFABLE";
    case METHOD_UNPROOFABLE: return "UNPROOFABLE";
    case METHOD_NOT_SUPPORTED: return "NOT_SUPPORTED";
    case METHOD_LOCAL: return "LOCAL";
  }
  return "?";
}

/**
 * Checks that `c4_verify_init` without a proof rejects a disabled method with a clear error.
 *
 * @param c the case to check
 */
static void check_verify_init(const method_case_t* c) {
  verify_ctx_t ctx    = {0};
  char*        params = strdup(c->params);
  c4_status_t  status = c4_verify_init(&ctx, NULL_BYTES, (char*) c->method, json_parse(params), C4_CHAIN_MAINNET, 0);
  if (status != C4_ERROR)
    fail(c, "c4_verify_init did not fail", NULL);
  else if (!ctx.state.error || !strstr(ctx.state.error, "not supported"))
    fail(c, "c4_verify_init error is not a 'not supported' message", ctx.state.error);
  c4_state_free(&ctx.state);
  free(params);
}

#ifdef CHECK_RPC_API
/**
 * Checks that the unified RPC API rejects a disabled method before doing any I/O.
 *
 * Uses the remote prover mode, which also works in verifier-only builds (PROVER=OFF),
 * where the local modes are refused.
 *
 * @param c the case to check
 */
static void check_rpc_api(const method_case_t* c) {
  c4_rpc_ctx_t* ctx = c4_rpc_ctx_create(c->method, c->params, C4_CHAIN_MAINNET, 0, 0, C4_PROVER_MODE_REMOTE);
  if (!ctx) {
    fail(c, "c4_rpc_ctx_create returned NULL", NULL);
    return;
  }
  c4_status_t status = c4_rpc_execute(ctx);
  if (status == C4_PENDING)
    fail(c, "c4_rpc_execute requested data instead of rejecting the method", NULL);
  else if (status != C4_ERROR)
    fail(c, "c4_rpc_execute did not fail", NULL);
  else if (!ctx->error || !strstr(ctx->error, "not supported"))
    fail(c, "c4_rpc_execute error is not a 'not supported' message", ctx->error);
  c4_rpc_ctx_free(ctx);
}
#endif

/**
 * Runs all method checks and prints one line per method.
 *
 * @return `EXIT_SUCCESS` if all expectations hold, `EXIT_FAILURE` otherwise
 */
int main(void) {
  int n = (int) (sizeof(cases) / sizeof(cases[0]));
  printf("cmake_flags_check: %d methods\n", n);
  for (int i = 0; i < n; i++) {
    const method_case_t* c      = cases + i;
    char*                params = strdup(c->params);
    method_type_t        type   = c4_get_method_type(C4_CHAIN_MAINNET, (char*) c->method, json_parse(params), 0);
    free(params);
    printf("  %-30s %-12s %-4s -> %s\n", c->method, c->flag, c->enabled ? "ON" : "OFF", type_name(type));

    if (c->enabled) {
      if (type == METHOD_NOT_SUPPORTED || type == METHOD_UNDEFINED)
        fail(c, "method is enabled but classified as unsupported", type_name(type));
    }
    else {
      if (type != METHOD_NOT_SUPPORTED)
        fail(c, "method is disabled but not classified as METHOD_NOT_SUPPORTED", type_name(type));
      check_verify_init(c);
#ifdef CHECK_RPC_API
      check_rpc_api(c);
#endif
    }
  }
  if (failures) {
    printf("cmake_flags_check: %d failure(s)\n", failures);
    return EXIT_FAILURE;
  }
  printf("cmake_flags_check: OK\n");
  return EXIT_SUCCESS;
}
