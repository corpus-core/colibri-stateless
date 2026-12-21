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

#include "verify.h"
#include "../util/json.h"
#include "../util/plugin.h"
#include "../util/ssz.h"
#include VERIFIERS_PATH
#include <stdlib.h>
#include <string.h>

// Macro to initialize an empty SSZ object
#define INIT_EMPTY_SSZ_OBJ(obj)           \
  do {                                    \
    (obj).def        = &ssz_none;         \
    (obj).bytes.data = (void*) &ssz_none; \
  } while (0)

const ssz_def_t* c4_get_request_type(chain_type_t chain_type) {
  return request_container(chain_type);
}

c4_status_t c4_verify_init(verify_ctx_t* ctx, bytes_t request_bytes, char* method, json_t args, chain_id_t chain_id, verify_flags_t flags) {
  chain_type_t chain_type = c4_chain_type(chain_id);
  // Input validation
  if (!ctx) return C4_ERROR;
  if (!method) THROW_ERROR("method cannot be NULL");
  if (args.type == JSON_TYPE_INVALID) THROW_ERROR("args must be a valid JSON object");
  if (args.type != JSON_TYPE_ARRAY) THROW_ERROR("args must be a JSON array");

  // make sure the method-name is valid
  for (char* c = method; *c; c++) {
    if (*c == '_') continue;
    if (*c >= '0' && *c <= '9') continue;
    if (*c >= 'a' && *c <= 'z') continue;
    if (*c >= 'A' && *c <= 'Z') continue;
    THROW_ERROR("method contains invalid characters");
  }

  memset(ctx, 0, sizeof(verify_ctx_t));
  if (request_bytes.len == 0) {
    method_type_t method_type = c4_get_method_type(chain_id, method, args, flags);
    if (method_type == METHOD_UNDEFINED)
      THROW_ERROR("method not known");
    else if (method_type == METHOD_NOT_SUPPORTED)
      THROW_ERROR_WITH("method %s not supported (not implemented or disabled at build time)", method);
    else if (method_type == METHOD_PROOFABLE)
      THROW_ERROR("missing proof!");
    INIT_EMPTY_SSZ_OBJ(ctx->data);
    INIT_EMPTY_SSZ_OBJ(ctx->proof);
    INIT_EMPTY_SSZ_OBJ(ctx->sync_data);
  }
  else {
    //    if (chain_type != c4_get_chain_type_from_req(request_bytes))
    //      THROW_ERROR_WITH("chain type (%d) does not match the proof (%d)", chain_type, c4_get_chain_type_from_req(request_bytes));
    ssz_ob_t request = {.bytes = request_bytes, .def = request_container(chain_type)};
    if (!request.def) THROW_ERROR("chain not supported");
    if (!ssz_is_valid(request, true, &ctx->state)) return C4_ERROR;
    ctx->data      = ssz_get(&request, "data");
    ctx->proof     = ssz_get(&request, "proof");
    ctx->sync_data = ssz_get(&request, "sync_data");
  }
  ctx->chain_id = chain_id;
  ctx->method   = method;
  ctx->args     = args;
  // The one clock read of this verification: every time comparison uses `ctx->now_ms`.
  ctx->now_ms = c4_now_ms();
  // The data of a request is a view into the request. Ownership is only taken by the verifier
  // when it builds the result itself, so FREE_DATA is never accepted from the host.
  // INNER_BLOCK is set only while `c4_verify_block` is on the stack; a host bit must not
  // suppress the finalized-tag check.
  ctx->flags = flags & ~((verify_flags_t) (VERIFY_FLAG_FREE_DATA | VERIFY_FLAG_INNER_BLOCK));
  return C4_SUCCESS;
}

uint64_t c4_verify_now_ms(verify_ctx_t* ctx) {
  if (!ctx->now_ms) ctx->now_ms = c4_now_ms();
  return ctx->now_ms;
}

c4_status_t c4_verify_from_bytes(verify_ctx_t* ctx, bytes_t request_bytes, char* method, json_t args, chain_id_t chain_id) {
  TRY_ASYNC(c4_verify_init(ctx, request_bytes, method, args, chain_id, 0));
  return c4_verify(ctx);
}

c4_status_t c4_verify(verify_ctx_t* ctx) {
  // make sure the state is clean
  if (ctx->state.error) return C4_ERROR;
  if (c4_state_get_pending_request(&ctx->state)) return C4_PENDING;

  // verify the proof
  if (!handle_verification(ctx))
    ctx->state.error = bprintf(NULL, "verification for proof of chain %l is not supported", ctx->chain_id);

  return (ctx->state.error ? C4_ERROR : (c4_state_get_pending_request(&ctx->state) ? C4_PENDING : C4_SUCCESS));
}

chain_type_t c4_get_chain_type_from_req(bytes_t request_bytes) {
  // Chain type is encoded in the first byte of the request
  // Default to Ethereum if request is too short or invalid
  if (request_bytes.len < 4 || !request_bytes.data)
    return C4_CHAIN_TYPE_ETHEREUM;
  else
    // First byte corresponds to the chain_type_t enum value
    return request_bytes.data[0];
}

const ssz_def_t* c4_get_req_type_from_req(bytes_t request_bytes) {
  return c4_get_request_type(c4_get_chain_type_from_req(request_bytes));
}

void c4_verify_free_data(verify_ctx_t* ctx) {
  if (ctx->flags & VERIFY_FLAG_FREE_DATA) {
    safe_free(ctx->data.bytes.data);
    ctx->data.bytes.data = NULL;
  }
  c4_state_free(&ctx->state);
  if (ctx->witness_keys.data) safe_free(ctx->witness_keys.data);
  if (ctx->user_data && ctx->user_data_free) ctx->user_data_free(ctx->user_data);
  ctx->user_data      = NULL;
  ctx->user_data_free = NULL;
}
