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

#include "eth_req.h"
#include "beacon_types.h"
#include "eth_compute_units.h"
#include "eth_verify.h"
#include "json.h"
#include "logger.h"
#include "rlp.h"
#include "ssz.h"
#include <inttypes.h> // Include this header for PRIu64 and PRIx64
#include <stdlib.h>
#include <string.h>

#define JSON_TX_FIELDS          "{transactionIndex:hexuint,blockNumber:hexuint,hash:bytes32,blockHash:bytes32,from:address,gas:hexuint,gasPrice:hexuint,input:bytes,nonce:hexuint,to?:address,value:hexuint,type:hexuint,v:hexuint,r:hexuint,s:hexuint}"
#define JSON_LOG_FIELDS         "{address:address,topics:[bytes32],data:bytes,blockNumber:hexuint,transactionHash:bytes32,transactionIndex:hexuint,blockHash:bytes32,logIndex:hexuint,removed:bool}"
#define JSON_RECEIPTS_FIELDS    "{type:hexuint,status:hexuint,cumulativeGasUsed:hexuint,logs:[" JSON_LOG_FIELDS "],logsBloom:bytes,transactionHash:bytes32,transactionIndex:hexuint,blockHash:bytes32,gasUsed:hexuint,effectiveGasPrice:hexuint,from:address,to?:address,contractAddress?:address}"
#define JSON_ETH_PROOF_FIELDS   "{accountProof:[bytes],storageProof:[{key:hex32,value:hexuint,proof:[bytes]}],balance:hexuint,codeHash:bytes32,nonce:hexuint,storageHash:bytes32}"
#define JSON_TRACE_FIELDS       "{*:{balance?:hexuint,code?:bytes,nonce?:uint,storage?:{*:bytes32}}}"
#define JSON_ACCESS_LIST_FIELDS "{accessList:[{address:address,storageKeys?:[hex32]}],error?:string,gasUsed:hexuint}"

// Delayed same-node retry for RPC nodes that have not imported the requested block yet.
// Base delay doubles per retry: 500ms, 1s, 2s (3.5s in total, enough for ~2 L2 blocks).
#define ETH_STATE_LAG_RETRY_DELAY_MS 500U
#define ETH_STATE_LAG_MAX_RETRIES    3

/**
 * Checks whether an RPC error message means the node has not (yet) the state or
 * header of the requested block. This happens when a client asks for the newest
 * block number and the request lands on a node of a load-balanced provider which
 * is a few hundred milliseconds behind (e.g. reth: `no state found for block number N`).
 *
 * @param msg the error message (or a JSON token / error string containing it), may be NULL
 * @param len length of `msg`
 * @return true if a delayed retry is likely to succeed
 */
static bool is_state_lag_error(const char* msg, size_t len) {
  if (!msg || !len) return false;
  bytes_t b = bytes((uint8_t*) msg, (uint32_t) len);
  return bytes_contains(b, "no state found") ||
         bytes_contains(b, "header not found") ||
         bytes_contains(b, "Header not found") ||
         bytes_contains(b, "unknown block");
}

static bool is_nullable_method(char* method) {
  return method && (strcmp(method, "eth_getTransactionByHash") == 0 || strcmp(method, "eth_getTransactionByBlockHashAndIndex") == 0 || strcmp(method, "eth_getTransactionByBlockNumberAndIndex") == 0 || strcmp(method, "eth_getTransactionReceipt") == 0);
}

/** Outcome of one walk over a JSON-RPC response body. */
typedef enum {
  ETH_RPC_EXTRACT_OK = 0,    ///< `*out_result` holds a usable success result
  ETH_RPC_EXTRACT_NO_RESULT, ///< well-formed envelope, but no usable result
  ETH_RPC_EXTRACT_MALFORMED  ///< body is not a JSON object or is truncated
} eth_rpc_extract_t;

/**
 * Bounded view of `req->response` as a JSON object.
 *
 * Whitespace is scanned only inside `response.len`, so an all-whitespace
 * payload cannot read one byte past the buffer. The returned `.len` runs to
 * the end of the buffer, not to the matching `}`. `json_next_value` stops at
 * `start + len`, so the walk stays inside the response bytes. A NUL beyond
 * `len` is not required (`curl` and `strdup` paths have one; a raw `bytes_dup`
 * does not, and both are safe for this walk).
 *
 * @param req request whose `response` is the JSON-RPC body
 * @return object view, or `JSON_TYPE_INVALID` when the body is missing or not an object
 */
static json_t eth_rpc_response_object(const data_request_t* req) {
  json_t invalid = {.type = JSON_TYPE_INVALID, .start = NULL, .len = 0};
  if (!req || !req->response.data || !req->response.len) return invalid;
  const char* body     = (const char*) req->response.data;
  const char* body_end = body + req->response.len;
  while (body < body_end && (*body == ' ' || *body == '\t' || *body == '\r' || *body == '\n')) body++;
  if (body >= body_end || *body != '{') return invalid;
  return (json_t) {.type = JSON_TYPE_OBJECT, .start = body, .len = (size_t) (body_end - body)};
}

/**
 * Returns the `result` value whose position an earlier `eth_rpc_extract_result`
 * stored in the request, without scanning the response again.
 *
 * The position is only trusted while `req->response` is still the buffer it
 * was taken from and the value lies within it. The JSON type follows from the
 * first character, because `json_parse` would scan the whole value.
 *
 * @param req request whose `response` is the JSON-RPC body
 * @param out_result receives the cached `result` value when this returns `true`
 * @return `true` when a cached position was available and still valid
 */
static bool eth_rpc_cached_result(const data_request_t* req, json_t* out_result) {
  if (!req->result_len || req->result_src != req->response.data) return false;
  if ((uint64_t) req->result_offset + req->result_len > req->response.len) return false;
  const char* start = (const char*) req->response.data + req->result_offset;
  json_type_t type  = JSON_TYPE_NUMBER;
  switch (*start) {
    case '{': type = JSON_TYPE_OBJECT; break;
    case '[': type = JSON_TYPE_ARRAY; break;
    case '"': type = JSON_TYPE_STRING; break;
    case 't':
    case 'f': type = JSON_TYPE_BOOLEAN; break;
    default: break; // null is never stored, so everything else is a number
  }
  *out_result = (json_t) {.start = start, .len = req->result_len, .type = type};
  return true;
}

/**
 * Walks the JSON-RPC envelope in `req->response` exactly once and extracts
 * the top-level `result` property into `*out_result`.
 *
 * Returns `ETH_RPC_EXTRACT_OK` only when the envelope carries a usable
 * success result (object / array / string / number / bool). A well-formed
 * non-result envelope -- JSON-RPC `error` property present, missing or null
 * `result` -- returns `ETH_RPC_EXTRACT_NO_RESULT` and leaves `*out_result`
 * untouched. Callers must not modify the request in that case: the
 * state-lag / null-receipt / retry logic in `c4_send_eth_rpc` stays
 * authoritative for those paths and re-reads the small body with `json_get`.
 * A body that is not a JSON object, or whose tokens do not parse, returns
 * `ETH_RPC_EXTRACT_MALFORMED`.
 *
 * `json_next_value` stops at `response.start + response.len`. Callers must set
 * that span to the readable object (`curl` and `strdup` paths are NUL-terminated;
 * a raw `bytes_dup` is not, and does not need to be).
 *
 * @param req request whose `response` is the JSON-RPC body
 * @param out_result receives the `result` value on `ETH_RPC_EXTRACT_OK`
 * @return how the body was classified
 */
static eth_rpc_extract_t eth_rpc_extract_result(data_request_t* req, json_t* out_result) {
  json_t response = eth_rpc_response_object(req);
  if (response.type != JSON_TYPE_OBJECT || !out_result) return ETH_RPC_EXTRACT_MALFORMED;
  // The prover re-enters on every pending round and a block-receipts body is MBs, so the position
  // found by the first walk is kept in the request. Only a usable result is ever stored.
  if (eth_rpc_cached_result(req, out_result)) return ETH_RPC_EXTRACT_OK;
  json_t  error = {.type = JSON_TYPE_NOT_FOUND, .start = response.start, .len = 0};
  json_t  res   = {.type = JSON_TYPE_NOT_FOUND, .start = response.start, .len = 0};
  bytes_t name  = NULL_BYTES;
  json_t  prop  = json_next_value(response, response, &name, JSON_NEXT_FIRST);
  for (; prop.type != JSON_TYPE_NOT_FOUND && prop.type != JSON_TYPE_INVALID;
       prop = json_next_value(response, prop, &name, JSON_NEXT_PROPERTY)) {
    if (name.len == 5 && memcmp(name.data, "error", 5) == 0 && error.type == JSON_TYPE_NOT_FOUND)
      error = prop;
    else if (name.len == 6 && memcmp(name.data, "result", 6) == 0 && res.type == JSON_TYPE_NOT_FOUND)
      res = prop;
  }
  if (prop.type == JSON_TYPE_INVALID) return ETH_RPC_EXTRACT_MALFORMED;
  if (error.type != JSON_TYPE_NOT_FOUND) return ETH_RPC_EXTRACT_NO_RESULT;
  if (res.type == JSON_TYPE_NOT_FOUND || res.type == JSON_TYPE_INVALID || res.type == JSON_TYPE_NULL) return ETH_RPC_EXTRACT_NO_RESULT;
  *out_result        = res;
  req->result_src    = req->response.data;
  req->result_offset = (uint32_t) (res.start - (const char*) req->response.data);
  req->result_len    = (uint32_t) res.len;
  return ETH_RPC_EXTRACT_OK;
}

/**
 * Classifies `req->response` for a schema validator.
 *
 * A malformed body is rejected here (`req->error` set, response freed) so the
 * caller cannot treat it as success. A well-formed envelope without a usable
 * result is left untouched.
 *
 * @param req request whose `response` is the JSON-RPC body
 * @param out_result receives the `result` value when this returns `true`
 * @return `true` when `*out_result` is ready for the schema check
 */
static bool eth_rpc_take_result(data_request_t* req, json_t* out_result) {
  switch (eth_rpc_extract_result(req, out_result)) {
    case ETH_RPC_EXTRACT_OK:
      return true;
    case ETH_RPC_EXTRACT_NO_RESULT:
      return false;
    case ETH_RPC_EXTRACT_MALFORMED:
      break;
  }
  c4_data_request_reject(req, "Invalid JSON response");
  return false;
}

/**
 * Validator callback for `eth_getBlockReceipts` responses.
 *
 * Shares its schema with `CHECK_JSON_CACHED` used in the caller fallback so
 * server-side worker validation and inline (CLI / bindings) validation stay
 * in sync.
 */
static void eth_validate_block_receipts(data_request_t* req) {
  json_t result = {0};
  if (!eth_rpc_take_result(req, &result)) return;
  const char* err = json_validate_cached(result, "[" JSON_RECEIPTS_FIELDS "]", "Invalid results for Block Receipts: ");
  if (err) {
    c4_data_request_reject(req, err);
    safe_free((char*) err);
    return;
  }
  req->validated = true;
}

/** Validator callback for `eth_getLogs` responses. */
static void eth_validate_get_logs(data_request_t* req) {
  json_t result = {0};
  if (!eth_rpc_take_result(req, &result)) return;
  const char* err = json_validate(result, "[" JSON_LOG_FIELDS "]", "Invalid results for Logs: ");
  if (err) {
    c4_data_request_reject(req, err);
    safe_free((char*) err);
    return;
  }
  req->validated = true;
}

/** Validator callback for `eth_getProof` responses. */
static void eth_validate_get_proof(data_request_t* req) {
  json_t result = {0};
  if (!eth_rpc_take_result(req, &result)) return;
  const char* err = json_validate(result, JSON_ETH_PROOF_FIELDS, "Invalid results for eth_getProof: ");
  if (err) {
    c4_data_request_reject(req, err);
    safe_free((char*) err);
    return;
  }
  req->validated = true;
}

/** Builds the JSON-RPC POST body and its request id. Caller owns `payload`. */
static buffer_t eth_rpc_payload(char* method, char* params, chain_id_t chain_id, bytes32_t id) {
  buffer_t buffer = {0};
  bprintf(&buffer, "{\"jsonrpc\":\"2.0\",\"method\":\"%s\",\"params\":%s,\"id\":1}", method, params);
  c4_chain_request_id(id, chain_id, buffer.data);
  return buffer;
}

c4_status_t get_eth_tx(prover_ctx_t* ctx, json_t txhash, json_t* tx_data) {
  uint8_t         tmp[200];
  buffer_t        buf = stack_buffer(tmp);
  data_request_t* req = NULL;
  TRY_ASYNC(c4_send_eth_rpc(ctx, "eth_getTransactionByHash", bprintf(&buf, "[%J]", txhash), 12, tx_data, &req));
  if (req && !req->validated) {
    if (tx_data->type == JSON_TYPE_OBJECT && (json_get(*tx_data, "transactionIndex").type != JSON_TYPE_STRING || json_get(*tx_data, "transactionIndex").len < 5))
      // this tx is not mined yet, we treat it as not found
      tx_data->type = JSON_TYPE_NULL;
    else if (tx_data->type != JSON_TYPE_NULL)
      CHECK_JSON(*tx_data, JSON_TX_FIELDS, "Invalid results for Tx: ");
    req->validated = true;
  }
  return C4_SUCCESS;
}
c4_status_t get_eth_tx_by_hash_and_index(prover_ctx_t* ctx, json_t block_hash, uint32_t index, json_t* tx_data) {
  uint8_t         tmp[200];
  buffer_t        buf = stack_buffer(tmp);
  data_request_t* req = NULL;
  TRY_ASYNC(c4_send_eth_rpc(ctx, block_hash.len == 68 ? "eth_getTransactionByBlockHashAndIndex" : "eth_getTransactionByBlockNumberAndIndex", bprintf(&buf, "[%J,%d]", block_hash, index), DEFAULT_TTL, tx_data, &req));
  if (req && !req->validated) {
    CHECK_JSON(*tx_data, JSON_TX_FIELDS, "Invalid results for Tx: ");
    req->validated = true;
  }
  return C4_SUCCESS;
}

c4_status_t eth_getBlockReceipts(prover_ctx_t* ctx, json_t block, json_t* receipts_array) {
  uint8_t         tmp[200];
  buffer_t        buf = stack_buffer(tmp);
  data_request_t* req = NULL;
  // Attach the validator before any early return. The HTTP server may invoke
  // it from a worker thread before the next `prover_execute` pass, in which
  // case `req->validated` is already `true` when we reach the fallback below.
  c4_status_t st = c4_send_eth_rpc(ctx, "eth_getBlockReceipts", bprintf(&buf, "[%J]", block), DEFAULT_TTL, receipts_array, &req);
  if (req && !req->validate) req->validate = eth_validate_block_receipts;
  if (st != C4_SUCCESS) return st;
  // Fallback for hosts that do not offload validation (CLI, bindings, small
  // responses on the HTTP server).
  if (req && !req->validated && req->response.data && !req->error)
    req->validate(req);
  if (req && req->error) THROW_ERROR(req->error);
  return C4_SUCCESS;
}

c4_status_t eth_get_block(prover_ctx_t* ctx, json_t block, bool full_tx, json_t* result) {
  uint8_t         tmp[200] = {0};
  buffer_t        buffer   = stack_buffer(tmp);
  data_request_t* req      = NULL;
  TRY_ASYNC(c4_send_eth_rpc(ctx, (char*) (block.len == 68 ? "eth_getBlockByHash" : "eth_getBlockByNumber"), bprintf(&buffer, "[%J,%s]", block, full_tx ? "true" : "false"), block.len == 68 ? DEFAULT_TTL : 12, result, &req));
  if (req && !req->validated) {
    if (result->type != JSON_TYPE_NULL)
      CHECK_JSON(*result, JSON_BLOCK_HEADER_FIELDS, "Invalid results for Block: ");
    req->validated = true;
  }
  return C4_SUCCESS;
}

c4_status_t eth_block_number(prover_ctx_t* ctx, uint64_t* number_out) {
  data_request_t* req    = NULL;
  json_t          result = {0};
  c4_status_t     status = c4_send_eth_rpc(ctx, "eth_blockNumber", "[]", 0, &result, &req);
  if (status != C4_SUCCESS) return status;
  if (req && !req->validated) {
    CHECK_JSON(result, "hexuint", "Invalid results for eth_blockNumber: ");
    req->validated = true;
  }
  *number_out = json_as_uint64(result);
  return C4_SUCCESS;
}

c4_status_t eth_debug_get_raw_block(prover_ctx_t* ctx, const uint8_t* block_hash, bytes_t* result) {
  char            tmp[100] = {0};
  data_request_t* req      = NULL;
  json_t          json     = {0};
  bytes32_t       id       = {0};
  buffer_t        payload  = {0};

  if (!block_hash) THROW_ERROR("debug_getRawBlock: missing block hash");
  sbprintf(tmp, "[\"0x%x\"]", bytes((uint8_t*) block_hash, 32));
  payload = eth_rpc_payload("debug_getRawBlock", tmp, ctx->chain_id, id);
  buffer_free(&payload);
  req = c4_state_get_data_request_by_id(&ctx->state, id);
  // After the first successful conversion `response` is raw RLP, not a JSON-RPC envelope.
  if (req && req->validated) {
    *result = req->response;
    return C4_SUCCESS;
  }

  TRY_ASYNC(c4_send_eth_rpc(ctx, "debug_getRawBlock", tmp, DEFAULT_TTL, &json, &req));
  if (req && !req->validated) {
    CHECK_JSON(json, "bytes", "Invalid results for debug_getRawBlock: ");
    uint32_t cap  = json.len / 2 + 1;
    uint8_t* data = safe_malloc(cap);
    uint32_t len  = json_to_bytes(json, bytes(data, cap));
    if (!len) {
      safe_free(data);
      THROW_ERROR("Invalid results for debug_getRawBlock: empty block");
    }
    safe_free(req->response.data);
    req->response  = bytes(data, len);
    req->validated = true;
  }
  if (!req || !req->response.data) THROW_ERROR("debug_getRawBlock: missing response");
  *result = req->response;
  return C4_SUCCESS;
}

c4_status_t eth_get_logs(prover_ctx_t* ctx, json_t params, json_t* logs) {
  // Use a growable heap buffer: eth_getLogs params can be large (many addresses/topics)
  // and would be silently truncated by a fixed stack buffer, producing an invalid request.
  buffer_t        buf = {0};
  data_request_t* req = NULL;
  c4_status_t     st  = c4_send_eth_rpc(ctx, "eth_getLogs", json_as_string(params, &buf), 12, logs, &req);
  buffer_free(&buf);
  // See `eth_getBlockReceipts` for the attach-before-return / fallback rationale.
  if (req && !req->validate) req->validate = eth_validate_get_logs;
  if (st != C4_SUCCESS) return st;
  if (req && !req->validated && req->response.data && !req->error)
    req->validate(req);
  if (req && req->error) THROW_ERROR(req->error);
  return C4_SUCCESS;
}

c4_status_t eth_get_proof(prover_ctx_t* ctx, json_t address, json_t storage_key, json_t* proof, uint64_t block_number) {
  buffer_t        buffer = {0};
  data_request_t* req    = NULL;
  bprintf(&buffer, "[%J,", address);
  if (storage_key.type == JSON_TYPE_STRING)
    bprintf(&buffer, "[%J]", storage_key);
  else if (storage_key.type == JSON_TYPE_ARRAY)
    bprintf(&buffer, "%J", storage_key);
  else
    bprintf(&buffer, "[]");
  bprintf(&buffer, ",\"0x%lx\"]", block_number);

  c4_status_t st = c4_send_eth_rpc(ctx, "eth_getProof", (char*) buffer.data.data, 12, proof, &req);
  buffer_free(&buffer);
  // See `eth_getBlockReceipts` for the attach-before-return / fallback rationale.
  if (req && !req->validate) req->validate = eth_validate_get_proof;
  if (st != C4_SUCCESS) return st;
  if (req && !req->validated && req->response.data && !req->error)
    req->validate(req);
  if (req && req->error) THROW_ERROR(req->error);
  return C4_SUCCESS;
}

c4_status_t eth_get_code(prover_ctx_t* ctx, json_t address, json_t* code, uint64_t block_number) {
  char            tmp[120];
  buffer_t        buf = stack_buffer(tmp);
  data_request_t* req = NULL;
  TRY_ASYNC(c4_send_eth_rpc(ctx, "eth_getCode", bprintf(&buf, "[%J,\"latest\"]", address), 12, code, &req));
  if (req && !req->validated) {
    CHECK_JSON(*code, "bytes", "Invalid results for Code: ");
    req->validated = true;
  }
  return C4_SUCCESS;
}

c4_status_t eth_debug_trace_call(prover_ctx_t* ctx, json_t tx, json_t* trace, uint64_t block_number) {
  buffer_t        buf = {0};
  data_request_t* req = NULL;
  TRY_ASYNC_FINAL(c4_send_eth_rpc(ctx, "debug_traceCall", bprintf(&buf, "[%J,\"0x%lx\",{\"tracer\":\"prestateTracer\"}]", tx, block_number), 12, trace, &req), buffer_free(&buf));
  if (req && !req->validated) {
    CHECK_JSON(*trace, JSON_TRACE_FIELDS, "Invalid results for trace: ");
    req->validated = true;
  }
  return C4_SUCCESS;
}

// Synthetic sender balance injected into `eth_createAccessList` state overrides
// when the caller leaves `from` unset or sets it to the zero address.
// Nitro/Geth populate the request's gas limit with `MaxUint64/2` and apply the
// fee-oracle default price, so even a non-empty zero-address balance can still
// fail `buyGas` with `insufficient funds for gas * price + value`. `2^256 - 1`
// covers any product the balance check could compute; the override is sent to
// the upstream RPC only and never reaches the proof builder or the verifier.
#define ETH_ZERO_SENDER_BALANCE_HEX \
  "0xffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff"

// Decides whether `tx` would be submitted by the zero address. Upstream
// schema validation (`JSON_TX_CALL_FIELDS`) requires `from` to be a canonical
// 42-char hex string, so we match the 20-byte decoded form of the zero
// address. Shorter or uppercase-`0X` prefixed inputs are rejected by the
// validator before reaching this function and never flip the branch here.
//
// Missing or JSON-null `from` also returns true, because the JSON-RPC default
// sender is the zero address. A non-string `from` returns false defensively:
// the validator rejects it, so reaching this branch indicates a caller that
// bypassed validation, and we would rather send the original body than
// silently inject an override on unexpected input.
//
// Malformed hex that decodes to zero bytes (`decoded.len == 0`) also returns
// true. That path is unreachable through the validator but keeps the function
// fail-open: injecting a harmless balance is preferable to a misleading
// `insufficient funds` error if a future caller slips a bad value through.
static bool tx_sender_is_zero_or_missing(json_t tx) {
  json_t from = json_get(tx, "from");
  if (from.type == JSON_TYPE_NOT_FOUND || from.type == JSON_TYPE_NULL) return true;
  if (from.type != JSON_TYPE_STRING) return false;
  uint8_t  addr[20] = {0};
  buffer_t buf      = stack_buffer(addr);
  bytes_t  decoded  = json_as_bytes(from, &buf);
  if (decoded.len == 0) return true;
  return decoded.len == 20 && bytes_all_zero(decoded);
}

// Emits a JSON state-override object into `out` that mirrors `user_overrides`
// and additionally guarantees a `balance` entry for the zero address.
//
// Merge rules (additive, never replacing user intent):
//   - every non-zero-address entry of `user_overrides` is copied verbatim
//     via `%J`;
//   - if `user_overrides` already has a zero-address entry with an explicit
//     `balance`, that entry wins and nothing is injected;
//   - if the zero-address entry exists without `balance`, the entry is
//     re-serialised property-by-property and the injected balance is appended
//     (other fields like `code`/`state`/`stateDiff` stay untouched);
//   - if the zero-address entry is missing entirely, it is appended last.
//
// Re-serialising properties of the zero-address entry (rather than splicing
// after a raw `acc.len--`) is deliberate: `json_parse` tolerates trailing
// commas and internal whitespace, both of which would otherwise produce
// syntactically invalid output when concatenated with `,"balance":...}`.
//
// The merged body is only used for the outbound `eth_createAccessList` RPC.
// The proof builder in `c4_get_eth_proofs` and the verifier in
// `call_apply_state_overrides` keep consuming the untouched user overrides
// from `ctx->params[2]` / `ctx->args[2]`, so the sender-balance injection has
// no effect on the proof itself.
static void build_merged_sender_overrides(json_t user_overrides, buffer_t* out) {
  bool first     = true;
  bool zero_seen = false;
  buffer_add_chars(out, "{");
  if (user_overrides.type == JSON_TYPE_OBJECT) {
    bytes_t key = NULL_BYTES;
    json_for_each_property(user_overrides, acc, key) {
      // Decode the key so short forms (`"0x0"`) and arbitrary casing all
      // collapse to the canonical 20-byte zero-address check.
      uint8_t  addr[20] = {0};
      buffer_t addr_buf = stack_buffer(addr);
      json_t   key_json = {.type = JSON_TYPE_STRING, .start = (const char*) key.data - 1, .len = key.len + 2};
      bytes_t  decoded  = json_as_bytes(key_json, &addr_buf);
      bool     zero_key = decoded.len == 20 && bytes_all_zero(decoded);

      if (!first) buffer_add_chars(out, ",");
      first = false;

      if (!zero_key) {
        bprintf(out, "\"%r\":%J", key, acc);
        continue;
      }

      zero_seen               = true;
      json_t existing_balance = acc.type == JSON_TYPE_OBJECT ? json_get(acc, "balance") : (json_t) {0};
      if (existing_balance.type == JSON_TYPE_STRING) {
        // Caller set a balance explicitly: keep their override untouched so
        // simulations that depend on a specific sender balance stay intact.
        bprintf(out, "\"%r\":%J", key, acc);
        continue;
      }

      // Re-emit the override with an injected `balance` by walking properties.
      // A raw `acc.len--` splice would be fragile because `acc` may carry
      // internal whitespace (`{ }`) or a trailing comma (which `json_parse`
      // tolerates); re-serialising each property is immune to both.
      bprintf(out, "\"%r\":{", key);
      bool    first_prop = true;
      bytes_t prop_name  = NULL_BYTES;
      if (acc.type == JSON_TYPE_OBJECT) {
        json_for_each_property(acc, prop_val, prop_name) {
          if (!first_prop) buffer_add_chars(out, ",");
          first_prop = false;
          bprintf(out, "\"%r\":%J", prop_name, prop_val);
        }
      }
      if (!first_prop) buffer_add_chars(out, ",");
      buffer_add_chars(out, "\"balance\":\"" ETH_ZERO_SENDER_BALANCE_HEX "\"}");
    }
  }

  if (!zero_seen) {
    if (!first) buffer_add_chars(out, ",");
    buffer_add_chars(out,
                     "\"0x0000000000000000000000000000000000000000\":"
                     "{\"balance\":\"" ETH_ZERO_SENDER_BALANCE_HEX "\"}");
  }

  buffer_add_chars(out, "}");
}

c4_status_t eth_create_access_list(prover_ctx_t* ctx, json_t tx, json_t* trace, uint64_t block_number, json_t state_overrides) {
  buffer_t        buf                  = {0};
  buffer_t        merged_overrides_buf = {0};
  data_request_t* req                  = NULL;
  // The tx object is validated upstream (CHECK_JSON in c4_proof_call), but guard
  // defensively: never decrement an unsigned length without confirming tx is a
  // non-empty object, otherwise tx.len would wrap and %J would emit an
  // out-of-bounds slice into the outbound request.
  if (tx.type != JSON_TYPE_OBJECT || tx.len < 2) THROW_ERROR("invalid tx object for access list");

  // Decide whether we need to inject a sender balance *before* trimming `tx`.
  // `tx.len--` below drops the closing '}' so `%J` can splice extra fields,
  // which would make `json_get(tx, "from")` misparse the final property.
  bool inject_sender_balance = tx_sender_is_zero_or_missing(tx);
  tx.len--; // removing the closing '}', so we can add arguments
            //  TRY_ASYNC_FINAL(c4_send_eth_rpc(ctx, "eth_createAccessList", bprintf(&buf, "[%J,\"maxFeePerGas\":\"0x1\",\"maxPriorityFeePerGas\":\"0x1\"},\"0x%lx\"]", tx, block_number), 12, trace), buffer_free(&buf));

  // Build the effective overrides object for the RPC body. When the sender
  // defaults to the zero address, merge in a synthetic balance that defeats
  // Nitro/Geth's `insufficient funds for gas * price + value` check on their
  // `MaxUint64/2` gas cap. Caller-provided overrides are preserved; see the
  // merge rules in `build_merged_sender_overrides`.
  json_t effective_overrides = state_overrides;
  if (inject_sender_balance) {
    build_merged_sender_overrides(state_overrides, &merged_overrides_buf);
    effective_overrides = (json_t) {
        .type  = JSON_TYPE_OBJECT,
        .start = (const char*) merged_overrides_buf.data.data,
        .len   = merged_overrides_buf.data.len,
    };
  }

  // Both branches must free the merge buffer (idempotent for the uninjected
  // path, where `merged_overrides_buf` stays zero-initialised). A trailing
  // `buffer_free` after the macro would be redundant because `TRY_ASYNC_FINAL`
  // returns early on `C4_PENDING` / `C4_ERROR` and still runs the cleanup on
  // success.
  if (effective_overrides.type == JSON_TYPE_OBJECT)
    TRY_ASYNC_FINAL(c4_send_eth_rpc(ctx, "eth_createAccessList",
                                    bprintf(&buf, "[%J},\"0x%lx\",%J]", tx, block_number, effective_overrides),
                                    12, trace, &req),
                    buffer_free(&buf);
                    buffer_free(&merged_overrides_buf));
  else
    TRY_ASYNC_FINAL(c4_send_eth_rpc(ctx, "eth_createAccessList",
                                    bprintf(&buf, "[%J},\"0x%lx\"]", tx, block_number),
                                    12, trace, &req),
                    buffer_free(&buf);
                    buffer_free(&merged_overrides_buf));
  log_debug_full("access list: %j", trace);
  if (req && !req->validated) {
    CHECK_JSON(*trace, JSON_ACCESS_LIST_FIELDS, "Invalid results for access list: ");
    req->validated = true;
  }
  return C4_SUCCESS;
}

c4_status_t eth_call(prover_ctx_t* ctx, json_t tx, json_t* result, uint64_t block_number) {
  buffer_t        buf = {0};
  data_request_t* req = NULL;
  TRY_ASYNC_FINAL(c4_send_eth_rpc(ctx, "eth_call", bprintf(&buf, "[%J,\"0x%lx\"]", tx, block_number), 12, result, &req), buffer_free(&buf));
  if (req && !req->validated) {
    CHECK_JSON(*result, "bytes", "Invalid results for call: ");
    req->validated = true;
  }
  return C4_SUCCESS;
}

bytes_t c4_serialize_receipt(json_t r, buffer_t* buf) {
  uint8_t  tmp[300]   = {0};
  buffer_t tmp_buf    = stack_buffer(tmp);
  uint8_t  tmp2[32]   = {0};
  buffer_t short_buf  = stack_buffer(tmp2);
  buffer_t topics_buf = {0};
  buffer_t logs_buf   = {0};
  buffer_t log_buf    = {0};
  uint8_t  type       = json_get_uint8(r, "type");
  uint8_t  status     = json_get_uint8(r, "status");
  bytes_t  state_root = json_get_bytes(r, "stateRoot", &tmp_buf);
  buffer_reset(buf);

  if (state_root.len == 32)
    rlp_add_item(buf, state_root);
  else
    rlp_add_uint64(buf, (uint64_t) status);
  rlp_add_uint64(buf, json_get_uint64(r, "cumulativeGasUsed"));
  rlp_add_item(buf, json_get_bytes(r, "logsBloom", &tmp_buf));

  // encode logs
  json_for_each_value(json_get(r, "logs"), log) {
    buffer_reset(&log_buf);
    rlp_add_item(&log_buf, json_get_bytes(log, "address", &tmp_buf));

    buffer_reset(&topics_buf);
    json_for_each_value(json_get(log, "topics"), topic)
        rlp_add_item(&topics_buf, json_as_bytes(topic, &short_buf));

    rlp_add_list(&log_buf, topics_buf.data);
    rlp_add_item(&log_buf, json_get_bytes(log, "data", &topics_buf));
    rlp_add_list(&logs_buf, log_buf.data);
  }
  rlp_add_list(buf, logs_buf.data);

  if (type == 0x7e) {
    json_t depositNonce          = json_get(r, "depositNonce");
    json_t depositReceiptVersion = json_get(r, "depositReceiptVersion");
    if (depositNonce.type == JSON_TYPE_STRING && depositReceiptVersion.type == JSON_TYPE_STRING) {
      buffer_reset(&short_buf);
      rlp_add_item(buf, json_as_bytes(depositNonce, &short_buf));
      buffer_reset(&short_buf);
      rlp_add_item(buf, json_as_bytes(depositReceiptVersion, &short_buf));
    }
  }

  // turn it into a list
  rlp_to_list(buf);

  // add the type as first byte
  if (type) buffer_splice(buf, 0, 0, bytes(&type, 1));
  buffer_free(&logs_buf);
  buffer_free(&log_buf);
  buffer_free(&topics_buf);
  return buf->data;
}

// sends a request to the eth rpc and returns the result or returns with status C4_PENDING
c4_status_t c4_send_eth_rpc(prover_ctx_t* ctx, char* method, char* params, uint32_t ttl, json_t* result, data_request_t** req) {
  // Account for compute units. Counted on every call (cache-hit or not) so that
  // the value reported by `eth_prover_execute` reflects the work the server had
  // to coordinate for this request, regardless of caching state.
  eth_cu_add(ctx, cu_for_eth_rpc_method(method));
  bytes32_t       id           = {0};
  buffer_t        buffer       = eth_rpc_payload(method, params, ctx->chain_id, id);
  data_request_t* data_request = c4_state_get_data_request_by_id(&ctx->state, id);
  if (data_request) {
    if (req) *req = data_request;
    buffer_free(&buffer);
    if (c4_state_is_pending(data_request)) return C4_PENDING;
    if (!data_request->error && data_request->response.data) {
      // Large success bodies (block receipts > 800kB) are walked once by
      // `eth_rpc_extract_result`. Only a well-formed envelope without a usable
      // result -- an error object, `result: null`, a missing result -- is read
      // again with `json_get`. Those payloads are small.
      json_t            res       = {0};
      eth_rpc_extract_t extracted = eth_rpc_extract_result(data_request, &res);
      if (extracted == ETH_RPC_EXTRACT_MALFORMED) {
        ctx->state.error = strdup("Invalid JSON response");
        return C4_ERROR;
      }
      if (extracted == ETH_RPC_EXTRACT_NO_RESULT) {
        json_t response = eth_rpc_response_object(data_request);
        json_t error    = json_get(response, "error");
        res             = json_get(response, "result");

        if (error.type == JSON_TYPE_OBJECT) {
          json_t code    = json_get(error, "code");
          json_t message = json_get(error, "message");
          if (code.len == 6 && strncmp(code.start, "-32602", 6) == 0)
            RETRY_REQUEST(data_request);
          else if (message.type == JSON_TYPE_STRING && is_state_lag_error(message.start, message.len) &&
                   c4_state_retry_after(data_request, ETH_STATE_LAG_RETRY_DELAY_MS << data_request->retry_count, ETH_STATE_LAG_MAX_RETRIES))
            return C4_PENDING;
#ifdef ETH_OBLIVIOUS
          else if (strcmp(method, "eth_getProof") == 0 && eth_is_oblivious_unavailable(response)) {
            // Oblivious node reported the requested state as not yet available.
            // Retry the SAME node after a short delay (bounded), instead of
            // failing the whole proof. Covers the locally generated
            // colibri_proofCall in hybrid mode whose eth_getProof requests are
            // routed to the oblivious node by the host.
            if (c4_state_retry_after(data_request, eth_oblivious_retry_delay(ctx->chain_id, data_request->retry_count), ETH_OBLIVIOUS_MAX_RETRIES))
              return C4_PENDING;
            THROW_ERROR_WITH("oblivious node did not provide the proof within the retry budget for %s (params: %s) : %j", method, params, json_get(error, "message"));
          }
#endif
          else
            THROW_ERROR_WITH("Error when calling eth-rpc for %s (params: %s) : %j", method, params, json_get(error, "message"));
        }
        else if (error.type == JSON_TYPE_STRING)
          THROW_ERROR_WITH("Error when calling eth-rpc for %s (params: %s) : %j", method, params, error);

        if (res.type == JSON_TYPE_NOT_FOUND || res.type == JSON_TYPE_INVALID ||
            (res.type == JSON_TYPE_NULL && (strcmp(method, "eth_getBlockReceipts") == 0)))
          RETRY_REQUEST(data_request);
        //      THROW_ERROR_WITH("Error when calling eth-rpc for %s (params: %s): Invalid JSON response (no result)", method, params);
      }

#ifdef ETH_OBLIVIOUS
      // Feed the adaptive oblivious-retry learner. Only when at least one
      // delayed retry was needed do we *know* this request went through the
      // oblivious code path -- a plain `eth_getProof` against a regular node
      // would also reach here with retry_count == 0 and must not pollute the
      // learner. The R == 0 downward probe is handled by the verifier path
      // in call_ctx.c, which has the explicit VERIFY_FLAG_OBLIVIOUS signal.
      if (strcmp(method, "eth_getProof") == 0 && data_request->retry_count > 0)
        eth_oblivious_retry_observe(ctx->chain_id, data_request->retry_count);
#endif

      *result = res;
      return C4_SUCCESS;
    }
    else if (data_request->error && is_state_lag_error(data_request->error, strlen(data_request->error)) &&
             c4_state_retry_after(data_request, ETH_STATE_LAG_RETRY_DELAY_MS << data_request->retry_count, ETH_STATE_LAG_MAX_RETRIES))
      return C4_PENDING;                                                                                                         // the node(s) have not imported the requested block yet - wait and retry
    else if (data_request->error && strcmp(data_request->error, "JSON-RPC result is null") == 0 && is_nullable_method(method)) { // classify layer retried on a lagging node but all retries returned null - accept as valid
      *result = json_parse("null");
      return C4_SUCCESS;
    }
    else
      THROW_ERROR(data_request->error ? data_request->error : "Data request failed");
  }
  else {
    data_request = (data_request_t*) safe_calloc(1, sizeof(data_request_t));
    memcpy(data_request->id, id, 32);
    data_request->payload  = buffer.data;
    data_request->encoding = C4_DATA_ENCODING_JSON;
    data_request->method   = C4_DATA_METHOD_POST;
    data_request->type     = C4_DATA_TYPE_ETH_RPC;
    data_request->chain_id = ctx->chain_id;
    data_request->ttl      = ttl;
    c4_state_add_request(&ctx->state, data_request);
    if (req) *req = data_request;
    return C4_PENDING;
  }

  return C4_SUCCESS;
}
