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

#include "eth_prover.h"
#include "beacon.h"
#include "beacon_types.h"
#include "json.h"
#include "state.h"
#include "tx_cache.h"
#include <stdlib.h>
#include <string.h>

static const char* eth_account_methods[] = {
    "eth_getBalance",
    "eth_getCode",
    "eth_getTransactionCount",
    "eth_getProof",
    "eth_getStorageAt",
    NULL};

static const bool includes(const char** methods, const char* method) {
  for (int i = 0; methods[i] != NULL; i++) {
    if (strcmp(methods[i], method) == 0) {
      return true;
    }
  }
  return false;
}

/**
 * Routes a known Ethereum method to its proof builder.
 *
 * @param ctx prover context; `method` selects the builder
 * @param invoke true calls the builder, false only reports whether the method is known
 * @return true when `ctx->method` has a builder
 */
static bool eth_prover_route(prover_ctx_t* ctx, bool invoke) {
  if (includes(eth_account_methods, ctx->method)) {
    if (invoke) c4_proof_account(ctx);
    return true;
  }
  if (strcmp(ctx->method, "eth_getTransactionByHash") == 0 || strcmp(ctx->method, "eth_getTransactionByBlockHashAndIndex") == 0 || strcmp(ctx->method, "eth_getTransactionByBlockNumberAndIndex") == 0) {
    if (invoke) c4_proof_transaction(ctx);
    return true;
  }
  if (strcmp(ctx->method, "eth_getTransactionReceipt") == 0) {
    if (invoke) c4_proof_receipt(ctx);
    return true;
  }
  if (strcmp(ctx->method, "eth_getBlockReceipts") == 0) {
    if (invoke) c4_proof_block_receipts(ctx);
    return true;
  }
  if (strcmp(ctx->method, "eth_getLogs") == 0 || strcmp(ctx->method, "eth_verifyLogs") == 0) {
    if (invoke) c4_proof_logs(ctx);
    return true;
  }
  if (strcmp(ctx->method, "eth_call") == 0 || strcmp(ctx->method, "eth_estimateGas") == 0 || strcmp(ctx->method, "colibri_simulateTransaction") == 0 || strcmp(ctx->method, "colibri_proofCall") == 0) {
    if (invoke) c4_proof_call(ctx);
    return true;
  }
  if (strcmp(ctx->method, "eth_getBlockByHash") == 0 || strcmp(ctx->method, "eth_getBlockByNumber") == 0 || strcmp(ctx->method, "colibri_proofBlock") == 0 ||
      strcmp(ctx->method, "eth_blockNumber") == 0 || strcmp(ctx->method, "eth_getBlockHeader") == 0 || strcmp(ctx->method, "eth_blobBaseFee") == 0 || strcmp(ctx->method, "eth_maxPriorityFeePerGas") == 0) {
    if (invoke) c4_proof_block(ctx);
    return true;
  }
  if (strcmp(ctx->method, "eth_proof_sync") == 0) {
    if (invoke) c4_proof_sync(ctx);
    return true;
  }
  return false;
}

void c4_eth_prover_dispatch(prover_ctx_t* ctx) {
  if (!eth_prover_route(ctx, true))
    ctx->state.error = strdup("Unsupported method");
}

/**
 * Ethereum prover entry used by the generated dispatcher.
 *
 * A local prover loads the beacon fork schedule before the proof is built, so a
 * client that was idle across a fork uses the epochs the beacon now publishes.
 * `C4_PROVER_FLAG_UV_SERVER_CTX` skips that request. An unknown method fails
 * without contacting the beacon.
 *
 * @param ctx prover context
 * @return false when this module does not handle `ctx->chain_id`
 */
bool eth_prover_execute(prover_ctx_t* ctx) {
  if (c4_chain_type(ctx->chain_id) != C4_CHAIN_TYPE_ETHEREUM || c4_eth_get_chain_spec(ctx->chain_id) == NULL) return false;
  if ((ctx->flags & C4_PROVER_FLAG_UV_SERVER_CTX) == 0 && eth_prover_route(ctx, false)) {
    if (!c4_eth_fork_schedule_ensure(&ctx->state, ctx->chain_id)) return true;
  }
  c4_eth_prover_dispatch(ctx);
  return true;
}

void c4_eth_reset_prover_caches(void) {
  c4_prover_header_tags_clear();
  c4_eth_tx_cache_reset();
}
