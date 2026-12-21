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

#ifdef PAP

#include "beacon_types.h"
#include "bytes.h"
#include "crypto.h"
#include "el_header.h"
#include "eth_tx.h"
#include "eth_verify.h"
#include "json.h"
#include "pap_req.h"
#include "pap_tx_cache.h"
#include "pap_tx_cache_types.h"
#include "ssz.h"
#include "sync_committee.h"
#include "verify.h"
#include <string.h>

#define PAP_TX_CACHE_STALE_THRESHOLD_S 12

/* ── tx cache fetch ── */

// Cache-freshness bound for the tx_cache index. The server rebuilds the SSZ snapshot on every
// new block (~every block_time seconds), so half a block time is short enough that lookups still
// find recently included transactions while letting a shared cache/CDN absorb the read load.
static uint32_t tx_cache_ttl_s(chain_id_t chain_id) {
  return is_gnosis_chain(chain_id) ? 2 : 6;
}

static c4_status_t fetch_tx_cache_from_server(verify_ctx_t* ctx) {
  bytes_t  response;
  char     url_tmp[128];
  buffer_t url_buf     = stack_buffer(url_tmp);
  bool     incremental = pap_tx_cache_is_loaded(ctx->chain_id);
  char*    path;

  if (incremental) {
    uint64_t max_blk = pap_tx_cache_max_block(ctx->chain_id);
    if (max_blk < UINT64_MAX)
      path = bprintf(&url_buf, "tx_cache?from_block=%l&max_blocks=%d",
                     max_blk + 1, (uint32_t) PAP_TX_CACHE_MAX_BLOCKS);
    else
      path = bprintf(&url_buf, "tx_cache?max_blocks=%d",
                     (uint32_t) PAP_TX_CACHE_MAX_BLOCKS);
  }
  else
    path = bprintf(&url_buf, "tx_cache?max_blocks=%d",
                   (uint32_t) PAP_TX_CACHE_MAX_BLOCKS);

  TRY_ASYNC(pap_request_get(ctx, path, tx_cache_ttl_s(ctx->chain_id), &response));

  if (response.len > PAP_TX_CACHE_MAX_SSZ_SIZE)
    THROW_ERROR("PAP: tx_cache response exceeds size limit");

  data_request_t* req = c4_state_get_data_request_by_response(&ctx->state, response);
  if (response.len > 0 && !(req && req->validated)) {
    ssz_ob_t snapshot = {.bytes = response, .def = &PAP_TX_CACHE_SNAPSHOT};
    if (!ssz_is_valid(snapshot, true, &ctx->state))
      return C4_ERROR;
    if (req) req->validated = true;
  }

  if (incremental)
    pap_tx_cache_merge_from_ssz(ctx->chain_id, response, c4_verify_now_ms(ctx) / 1000);
  else
    pap_tx_cache_populate_from_ssz(ctx->chain_id, response, c4_verify_now_ms(ctx) / 1000);

  if (!pap_tx_cache_is_loaded(ctx->chain_id) && response.len > 0)
    THROW_ERROR("PAP: failed to populate tx cache from server data");

  return C4_SUCCESS;
}

static c4_status_t ensure_tx_cache(verify_ctx_t* ctx) {
  if (pap_tx_cache_is_loaded(ctx->chain_id))
    return C4_SUCCESS;

  if (pap_tx_cache_load(ctx->chain_id))
    return C4_SUCCESS;

  if (!(ctx->flags & VERIFY_FLAG_REMOTE_PROVER))
    return C4_SUCCESS;

  return fetch_tx_cache_from_server(ctx);
}

/* ── block proof verification + tx extraction ── */

// Selects the prover method used to fetch the whole block for a PAP tx lookup.
// In hybrid mode `colibri_proofBlock` is used: it is not remote-delegated, so the
// binding routes it to the local sub-prover, which reuses the prover-side header
// cache (only header/block proofs are pulled from the remote prover on a miss).
// In remote mode `eth_getBlockByNumber` is kept so the CDN GET cache keeps serving
// immutable per-block proofs. The provider never learns which tx the caller wants;
// it only ever sees a request for the whole block.
static const char* pap_block_proof_method(verify_ctx_t* ctx) {
  return (ctx->flags & VERIFY_FLAG_HYBRID) ? "colibri_proofBlock" : "eth_getBlockByNumber";
}

static bool extract_tx_from_block_proof(verify_ctx_t* ctx, ssz_ob_t proof_req,
                                        json_t          req_block,
                                        uint32_t        target_tx_index,
                                        const bytes32_t expected_tx_hash) {
  ssz_ob_t  block_proof   = ssz_get(&proof_req, "proof");
  bytes_t   el_header     = {0};
  bytes32_t el_block_hash = {0};

#ifdef ETH_BLOCK
  ctx->sync_data = ssz_get(&proof_req, "sync_data");
  if (c4_update_from_sync_data(ctx) != C4_SUCCESS) return false;
#else
  RETURN_VERIFY_ERROR(ctx, "PAP: block proof verification requires ETH_BLOCK");
#endif

  if (c4_verify_block(ctx, ssz_get(&block_proof, "elProof"), &el_header, el_block_hash) != C4_SUCCESS) return false;
  ssz_ob_t body    = ssz_get(&block_proof, "body");
  ssz_ob_t txs     = ssz_get(&body, "transactions");
  uint32_t num_txs = ssz_len(txs);
  if (target_tx_index >= num_txs)
    RETURN_VERIFY_ERROR(ctx, "PAP: transaction index out of range");

  bytes_t   raw_tx = ssz_at(txs, target_tx_index).bytes;
  bytes32_t tx_hash_computed;
  keccak(raw_tx, tx_hash_computed);

  if (expected_tx_hash && memcmp(tx_hash_computed, expected_tx_hash, 32) != 0)
    RETURN_VERIFY_ERROR(ctx, "PAP: extracted tx hash does not match requested hash");

  uint64_t      block_number    = eth_el_header_get_uint64(el_header, EL_BLOCK_NUMBER);
  uint64_t      base_fee        = eth_el_header_get_uint64(el_header, EL_BASE_FEE_PER_GAS);
  uint64_t      block_timestamp = eth_el_header_get_uint64(el_header, EL_TIMESTAMP);
  ssz_builder_t tx_data         = ssz_builder_for_type(ETH_SSZ_DATA_TX);
  if (!c4_write_tx_data_from_raw(ctx, &tx_data, raw_tx, tx_hash_computed,
                                 el_block_hash,
                                 block_number, target_tx_index, base_fee, block_timestamp)) {
    buffer_free(&tx_data.dynamic);
    buffer_free(&tx_data.fixed);
    if (!ctx->state.error)
      RETURN_VERIFY_ERROR(ctx, "PAP: failed to create tx data");
    return false;
  }

  ctx->data = ssz_builder_to_bytes(&tx_data);
  ctx->flags |= VERIFY_FLAG_FREE_DATA;
  ctx->success = true;
  return true;
}

static bool get_tx_index_and_block(verify_ctx_t* ctx, bytes32_t requested_hash, uint64_t* block_number, uint32_t* tx_index) {
  if (ensure_tx_cache(ctx) != C4_SUCCESS) return false;

  if (!pap_tx_cache_get(ctx->chain_id, requested_hash, block_number, tx_index)) {
    if (pap_tx_cache_is_pending(ctx->chain_id, requested_hash, c4_verify_now_ms(ctx) / 1000)) {

      // if it is a pending tx and we can't fetch updates from the prover -> return null
      if (!(ctx->flags & VERIFY_FLAG_REMOTE_PROVER)) {
        ctx->success = true;
        return false;
      }

      // update the tx cache from the server
      if (fetch_tx_cache_from_server(ctx) != C4_SUCCESS) return false;

      // if the tx is still not found, return null
      if (!pap_tx_cache_get(ctx->chain_id, requested_hash, block_number, tx_index)) {
        ctx->success = true;
        return false;
      }

      // we found it, so it is no longer pending
      pap_tx_cache_remove_pending(ctx->chain_id, requested_hash, c4_verify_now_ms(ctx) / 1000);
    }
    else {
      uint64_t now  = c4_verify_now_ms(ctx) / 1000;
      uint64_t last = pap_tx_cache_last_updated(ctx->chain_id);
      // last == 0 means the in-memory snapshot was restored from storage and
      // has not been fetched from the prover in this session.
      if ((ctx->flags & VERIFY_FLAG_REMOTE_PROVER) &&
          now >= last &&
          (last == 0 || now - last >= PAP_TX_CACHE_STALE_THRESHOLD_S)) {
        if (fetch_tx_cache_from_server(ctx) != C4_SUCCESS) return false;
        if (pap_tx_cache_get(ctx->chain_id, requested_hash, block_number, tx_index))
          return true;
      }
      buffer_t buf = {0};
      ssz_ob_t proof_req;
      if (pap_request_proof(ctx, ctx->method, bprintf(&buf, "[%J]", json_at(ctx->args, 0)), &proof_req) == C4_SUCCESS) {
        ctx->proof     = ssz_get(&proof_req, "proof");
        ctx->data      = ssz_get(&proof_req, "data");
        ctx->sync_data = ssz_get(&proof_req, "sync_data");
        c4_verify(ctx);
      }
      buffer_free(&buf);
      return false;
    }
  }
  else
    pap_tx_cache_remove_pending(ctx->chain_id, requested_hash, c4_verify_now_ms(ctx) / 1000);
  return true;
}

static bool pap_tx_receipt(verify_ctx_t* ctx) {
  bytes32_t requested_hash = {0};
  buffer_t  hbuf           = stack_buffer(requested_hash);
  bytes_t   h              = json_as_bytes(json_at(ctx->args, 0), &hbuf);
  char      tmp[80]        = {0};
  buffer_t  buf            = stack_buffer(tmp);
  uint64_t  block_number   = 0;
  uint32_t  tx_index       = 0;
  bytes_t   el_header      = {0};
  bytes32_t el_block_hash  = {0};
  ssz_ob_t  proof;

  if (h.len != 32) RETURN_VERIFY_ERROR(ctx, "PAP: invalid transaction hash");

  if (!get_tx_index_and_block(ctx, requested_hash, &block_number, &tx_index)) return false;

  if (pap_request_proof(ctx, "eth_getBlockReceipts", bprintf(&buf, "[\"0x%lx\"]", block_number), &proof) != C4_SUCCESS)
    return false;

  ssz_ob_t receipt_proof = ssz_get(&proof, "proof");
  ctx->sync_data         = ssz_get(&proof, "sync_data");
  if (c4_update_from_sync_data(ctx) != C4_SUCCESS) return false;
#ifdef ETH_RECEIPT
  if (!verify_block_receipts_proof_for(ctx, receipt_proof, &el_header, el_block_hash)) return false;
#else
  RETURN_VERIFY_ERROR(ctx, "PAP: ETH_RECEIPT is not enabled");
#endif
  ssz_ob_t receipts        = ssz_get(&receipt_proof, "receipts");
  ssz_ob_t transactions    = ssz_get(&receipt_proof, "transactions");
  uint64_t blk_num         = eth_el_header_get_uint64(el_header, EL_BLOCK_NUMBER);
  uint64_t base_fee        = eth_el_header_get_uint64(el_header, EL_BASE_FEE_PER_GAS);
  uint64_t excess_blob_gas = eth_el_header_get_uint64(el_header, EL_EXCESS_BLOB_GAS);
  uint64_t block_ts        = eth_el_header_get_uint64(el_header, EL_TIMESTAMP);
  uint32_t num_receipts    = ssz_len(receipts);
  uint64_t prev_cumulative = 0;
  uint32_t next_log_index  = 0;
  if (tx_index > num_receipts) RETURN_VERIFY_ERROR(ctx, "PAP: invalid transaction index");

  ssz_builder_t builder = ssz_builder_for_def(eth_ssz_verification_type(ETH_SSZ_DATA_RECEIPT));
  for (uint32_t i = 0; i <= tx_index; i++) {
    buffer_reset(&builder.dynamic);
    buffer_reset(&builder.fixed);
    bytes_t raw_tx      = ssz_at(transactions, i).bytes;
    bytes_t raw_receipt = ssz_at(receipts, i).bytes;
    if (!c4_write_receipt_data_from_raw(ctx, &builder, raw_tx, raw_receipt, el_block_hash, blk_num, i,
                                        base_fee, excess_blob_gas, block_ts,
#ifdef CHAIN_ARB
                                        c4_arb_header_l1_block_number(el_header),
#else
                                        0,
#endif
                                        &prev_cumulative, &next_log_index))
      RETURN_VERIFY_ERROR(ctx, "invalid receipt data from RLP!");
  }

  ctx->data = ssz_builder_to_bytes(&builder);
  ctx->flags |= VERIFY_FLAG_FREE_DATA;
  ctx->success = true;
  return true;
}

/* ── eth_getTransactionByHash ── */

static bool pap_tx_by_hash(verify_ctx_t* ctx) {
  uint64_t  block_number   = 0;
  uint32_t  tx_index       = 0;
  bytes32_t requested_hash = {0};
  buffer_t  hbuf           = stack_buffer(requested_hash);
  bytes_t   h              = json_as_bytes(json_at(ctx->args, 0), &hbuf);
  char      tmp[80]        = {0};
  buffer_t  buf            = stack_buffer(tmp);
  ssz_ob_t  proof;
  if (h.len != 32) RETURN_VERIFY_ERROR(ctx, "PAP: invalid transaction hash");
  if (!get_tx_index_and_block(ctx, requested_hash, &block_number, &tx_index)) return false;
  if (pap_request_proof(ctx, pap_block_proof_method(ctx), bprintf(&buf, "[\"0x%lx\",true]", block_number), &proof) != C4_SUCCESS)
    return false;

  char     bn[24];
  buffer_t bn_buf = stack_buffer(bn);
  return extract_tx_from_block_proof(ctx, proof,
                                     json_parse(bprintf(&bn_buf, "\"0x%lx\"", block_number)),
                                     tx_index, requested_hash);
}

/* ── eth_getTransactionByBlockNumberAndIndex ── */

static bool pap_tx_by_block_and_index(verify_ctx_t* ctx) {
  json_t   block_param = json_at(ctx->args, 0);
  uint32_t tx_index    = json_as_uint32(json_at(ctx->args, 1));

  uint8_t  tmp[200];
  buffer_t buf = stack_buffer(tmp);
  ssz_ob_t proof;
  if (pap_request_proof(ctx, pap_block_proof_method(ctx),
                        bprintf(&buf, "[%J,true]", block_param), &proof) != C4_SUCCESS)
    return false;

  return extract_tx_from_block_proof(ctx, proof, block_param, tx_index, NULL);
}

/* ── eth_sendRawTransaction / eth_sendTransaction ── */

static bool pap_handle_send_tx(verify_ctx_t* ctx) {
  buffer_t    buf = {0};
  json_t      result;
  c4_status_t status = pap_request_eth_rpc(ctx, ctx->method,
                                           bprintf(&buf, "[%J]", json_at(ctx->args, 0)), "bytes32", &result);
  buffer_free(&buf);
  if (status != C4_SUCCESS) return false;

  if (result.type == JSON_TYPE_STRING && result.len == 66) {
    bytes32_t tx_hash = {0};
    buffer_t  hbuf    = stack_buffer(tx_hash);
    bytes_t   h       = json_as_bytes(result, &hbuf);
    if (h.len == 32)
      pap_tx_cache_add_pending(ctx->chain_id, tx_hash, c4_verify_now_ms(ctx) / 1000);
  }

  ctx->data    = (ssz_ob_t) {.def = &ssz_json_def, .bytes = bytes((uint8_t*) result.start, result.len)};
  ctx->success = true;
  return true;
}

/* ── public entry point ── */

bool verify_pap_tx(verify_ctx_t* ctx) {
  if (strcmp(ctx->method, "eth_getTransactionByHash") == 0)
    return pap_tx_by_hash(ctx);
  if (strcmp(ctx->method, "eth_getTransactionReceipt") == 0)
    return pap_tx_receipt(ctx);
  if (strcmp(ctx->method, "eth_getTransactionByBlockNumberAndIndex") == 0)
    return pap_tx_by_block_and_index(ctx);
  if (strcmp(ctx->method, "eth_sendRawTransaction") == 0 ||
      strcmp(ctx->method, "eth_sendTransaction") == 0)
    return pap_handle_send_tx(ctx);

  RETURN_VERIFY_ERROR(ctx, "PAP: unsupported method for PAP tx verification");
}

#endif /* PAP */
