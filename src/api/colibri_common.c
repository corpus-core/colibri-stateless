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

#include "colibri_common.h"
#include "bytes.h"
#include "compat.h"
#include "plugin.h"
#include "version.h"
#ifdef CHAIN_ETH
#include "fork_schedule_cache.h"
#include "header_cache.h"
#include "logger.h"
#include "sync_committee.h"
#ifdef PROVER
void c4_prover_header_tags_save(chain_id_t chain_id);
bool c4_prover_header_tags_load(chain_id_t chain_id);
void c4_prover_header_tags_clear(void);
#endif
#endif
#include <stdlib.h>
#include <string.h>
#define MAX_PROOF_DEPTH 10 // max number of proofs requested by the verifier

static bool bytes_memmem(bytes_t p, const char* needle) {
  size_t nl = strlen(needle);
  if (!p.data || p.len < nl) return false;
#ifdef __GLIBC__
  return memmem(p.data, p.len, needle, nl) != NULL;
#else
  for (size_t i = 0; i + nl <= p.len; i++) {
    if (memcmp(p.data + i, needle, nl) == 0) return true;
  }
  return false;
#endif
}

// Returns the newest verified block hash the local verifier can still resolve from its
// header cache. Advertising it as `last_block_hash` lets the remote prover omit the block
// proof (blockHash union variant). NULL_BYTES when nothing is cached (or no eth support).
#ifdef EL_HEADER_CACHE
static void rpc_load_header_cache(c4_rpc_ctx_t* ctx) {
  if (!(ctx->verify_flags & VERIFY_FLAG_PERSIST_HEADER_CACHE)) return;
  // Replace RAM with the storage snapshot so a replay starts from exactly the
  // recorded cache (leftovers from a previous combo/process must not leak in).
  c4_header_cache_clear();
#ifdef PROVER
  c4_prover_header_tags_clear();
#endif
  c4_header_cache_load(ctx->chain_id);
#ifdef PROVER
  c4_prover_header_tags_load(ctx->chain_id);
#endif
}

static void rpc_save_header_cache(c4_rpc_ctx_t* ctx) {
  if (!(ctx->verify_flags & VERIFY_FLAG_PERSIST_HEADER_CACHE)) return;
  c4_header_cache_save(ctx->chain_id);
#ifdef PROVER
  c4_prover_header_tags_save(ctx->chain_id);
#endif
}
#else
static void rpc_load_header_cache(c4_rpc_ctx_t* ctx) { (void) ctx; }
static void rpc_save_header_cache(c4_rpc_ctx_t* ctx) { (void) ctx; }
#endif

#ifdef CHAIN_ETH
// Returns `true` when `chain_id` resolves to a consensus chain whose
// built-in spec is known locally AND whose family actually needs a
// Beacon-API fork schedule (OP-Stack and Arbitrum skip the refresh
// because their L1-anchor flow does not route through this helper yet).
static bool fork_schedule_chain_eligible(chain_id_t chain_id) {
  chain_type_t t = c4_chain_type(chain_id);
  if (t != C4_CHAIN_TYPE_ETHEREUM && t != C4_CHAIN_TYPE_EEZ) return false;
  return c4_eth_get_chain_spec(c4_get_l1_chain_id_for_l2(chain_id)) != NULL;
}

// ::: fork-schedule refresh helpers
//
// `rpc_check_fork_schedule` is the public entry point used by the phase
// machine; the two static helpers below factor out the "an answer has
// arrived" path and the "no request outstanding, emit one" path so the
// top-level function reads like a small decision tree.
//
// Note on request lifecycle: once the Beacon response has been applied
// (or degraded to `mark_unavailable`), the `data_request_t` is removed
// from `ctx->rpc_state.requests` and freed (`rpc_drop_fork_schedule_request`).
// Leaving it there is NOT harmless: `rpc_handle_remote_proof` and
// `rpc_handle_unproofable` treat a non-empty `ctx->rpc_state.requests`
// as "my own request was already sent" and take its `response` as their
// answer, so a leftover fork-schedule entry would hand the Beacon JSON
// body to the verifier as the proof (`Invalid offset for container` on
// the first request with an empty or stale cache).
// Any request still in the list when the context dies (e.g. the host
// gave up while the fetch was pending) is reaped together with the rest
// of the context in `c4_rpc_ctx_free` / `c4_state_free`. The host never
// sees a completed entry again because `c4_state_get_pending_request`
// skips completed entries (`c4_state_is_pending == false`), and
// `rpc_check_fork_schedule` itself does not look for an in-flight entry
// once the cache is fresh — after a successful `apply_beacon_response`
// or `mark_unavailable`, `c4_fork_schedule_cache_is_fresh` returns true,
// so the function short-circuits before reaching the lookup path.

// Removes the fork-schedule request from `ctx->rpc_state.requests` (if
// present) and frees it. Matches on URL rather than list position so
// other entries ahead of or behind it are left untouched, even though no
// existing code path enqueues anything while the FORK_SCHEDULE phase is
// active.
static void rpc_drop_fork_schedule_request(c4_rpc_ctx_t* ctx) {
  data_request_t** link = &ctx->rpc_state.requests;
  for (data_request_t* req = *link; req; link = &req->next, req = req->next) {
    if (!req->url || strcmp(req->url, C4_FORK_SCHEDULE_BEACON_PATH) != 0) continue;
    *link = req->next;
    c4_request_free(req);
    return;
  }
}

// Consumes a pending fork-schedule response (success or error) and
// returns `C4_PENDING` while the host has not provided a body yet.
// Returns `C4_SUCCESS` once the response has been applied (or
// explicitly degraded to the built-in table + negative cache); in that
// case the request has been dropped from `ctx->rpc_state` and `req` is
// no longer valid.
static c4_status_t drain_inflight_fork_schedule(c4_rpc_ctx_t*   ctx,
                                                data_request_t* req,
                                                chain_id_t      consensus,
                                                uint64_t        now_ms) {
  if (req->response.data && req->response.len) {
    if (!c4_fork_schedule_cache_apply_beacon_response(consensus, req->response, now_ms)) {
      // Not log_warn: this is the graceful-degradation path, not an
      // operator-facing anomaly. The fallback to the built-in table is
      // documented behaviour.
      log_info("fork_schedule_cache: beacon response for chain %l could not be parsed; keeping existing schedule", (uint64_t) consensus);
      // Prevent an endless refresh loop (H4): mark the chain as
      // unavailable for `C4_FORK_SCHEDULE_NEGATIVE_TTL_MS` so the next
      // `c4_rpc_execute` iteration falls back to the built-in table
      // instead of re-firing the same broken request.
      c4_fork_schedule_cache_mark_unavailable(consensus, now_ms);
    }
    rpc_drop_fork_schedule_request(ctx);
    return C4_SUCCESS;
  }
  if (req->error) {
    log_warn("fork_schedule_cache: beacon fetch for chain %l failed: %s", (uint64_t) consensus, req->error);
    c4_fork_schedule_cache_mark_unavailable(consensus, now_ms);
    rpc_drop_fork_schedule_request(ctx);
    return C4_SUCCESS;
  }
  return C4_PENDING;
}

// Builds and appends a Beacon-API GET for the fork schedule. Always
// returns `C4_PENDING`: once we reach this point the RAM overlay is
// known-stale, so proceeding to `RPC_PHASE_INIT` with the built-in
// `fork_epochs` table risks mis-classifying a block whose fork
// activated while this binary was offline.
//
// Deliberately does NOT deduplicate across concurrent RPC contexts: if
// R1 and R2 both hit a stale cache (e.g. `Promise.all` on a Colibri
// instance that was offline for months), each context enqueues its own
// Beacon GET. That is the only way R2 can safely wait — a shared
// "fetch in progress" flag that let R2 fall through to C4_SUCCESS would
// hand it the stale `fork_epochs`, and the race between R1's Beacon
// response and R2's prover response decides whether verification fails.
//
// The duplicate GET in the N-concurrent-RPC case is bounded:
//   - the RAM overlay refreshes at most once per `C4_FORK_SCHEDULE_MAX_AGE_MS`
//     (24 h), so this path is rare,
//   - `req->ttl = C4_FORK_SCHEDULE_UPSTREAM_TTL_SEC` (15 min) lets any
//     upstream HTTP cache / shared proxy dedup the second hit,
//   - `apply_beacon_response` is idempotent at the pointer-swap level:
//     two concurrent writers either both land safely (serialised by the
//     single event loop in JS / Python / server) or the one that loses
//     the pointer race simply leaks its overlay array — the module
//     header documents that writer-side serialisation is the caller's
//     responsibility outside of libuv-driven deployments.
static c4_status_t enqueue_fork_schedule_request(c4_rpc_ctx_t* ctx, chain_id_t consensus) {
  // `chain_id` carries the consensus chain so the curl / HTTP server
  // routes to that chain's `beacon_api` list (or to `beacon_api_l1`
  // for an EEZ L2 whose L1 is mainnet).
  data_request_t* req = (data_request_t*) safe_calloc(1, sizeof(data_request_t));
  req->type           = C4_DATA_TYPE_BEACON_API;
  req->method         = C4_DATA_METHOD_GET;
  req->encoding       = C4_DATA_ENCODING_JSON;
  req->chain_id       = consensus;
  req->url            = strdup(C4_FORK_SCHEDULE_BEACON_PATH);
  req->ttl            = C4_FORK_SCHEDULE_UPSTREAM_TTL_SEC;
  c4_state_add_request(&ctx->rpc_state, req);
  return C4_PENDING;
}

// Drives the fork-schedule refresh at the start of `c4_rpc_execute`.
//
// Return values:
//   - `C4_SUCCESS` — the request should proceed, because one of:
//     * the user set `VERIFY_FLAG_SKIP_FORK_SCHEDULE`,
//     * the chain family (OP / Arbitrum) does not use this path,
//     * the RAM overlay is fresh (`is_fresh` includes the negative cache),
//     * a pending Beacon response has just been applied / degraded.
//   - `C4_PENDING` — the host must deliver the Beacon response first.
//     This is also the path N concurrent RPCs take when the overlay is
//     stale: every context enqueues its own Beacon GET rather than
//     piggy-backing on a sibling, so none of them proceed to INIT with
//     a `fork_epochs` table that may be behind the network.
//   - never `C4_ERROR`: a failed refresh falls back to the built-in table
//     and warns, but must not block the user's RPC call.
static c4_status_t rpc_check_fork_schedule(c4_rpc_ctx_t* ctx) {
  if (ctx->verify_flags & VERIFY_FLAG_SKIP_FORK_SCHEDULE) return C4_SUCCESS;
  if (!fork_schedule_chain_eligible(ctx->chain_id)) return C4_SUCCESS;

  chain_id_t consensus = c4_get_l1_chain_id_for_l2(ctx->chain_id);
  uint64_t   now_ms    = ctx->now_ms;

  // Fast path: RAM already has a fresh overlay.
  if (c4_fork_schedule_cache_is_fresh(consensus, now_ms)) return C4_SUCCESS;

  // Warm the RAM overlay from storage before deciding whether to fetch.
  // An entry that is still inside the TTL window ends the walk; a stale
  // entry stays in RAM (and in `spec->fork_epochs`) as a fallback while
  // the Beacon request runs.
  if (!c4_fork_schedule_cache_overlay(consensus))
    c4_fork_schedule_cache_load_from_storage(consensus, now_ms);
  if (c4_fork_schedule_cache_is_fresh(consensus, now_ms)) return C4_SUCCESS;

  // In-flight response path takes priority: if we already emitted the
  // request, finish draining it before considering a new one. The cast
  // to `char*` is for the (historically non-const) signature of
  // `c4_state_get_data_request_by_url`; the function only reads the URL.
  data_request_t* inflight = c4_state_get_data_request_by_url(&ctx->rpc_state, (char*) C4_FORK_SCHEDULE_BEACON_PATH);
  if (inflight) return drain_inflight_fork_schedule(ctx, inflight, consensus, now_ms);

  return enqueue_fork_schedule_request(ctx, consensus);
}
#else
static c4_status_t rpc_check_fork_schedule(c4_rpc_ctx_t* ctx) {
  (void) ctx;
  return C4_SUCCESS;
}
#endif

// Returns the newest verified block hash the local verifier can still resolve from its
// header cache. Advertising it as `last_block_hash` lets the remote prover omit the block
// proof (blockHash union variant). NULL_BYTES when nothing is cached (or no eth support).
static bytes_t get_last_block_hash(c4_rpc_ctx_t* ctx, bytes32_t buf) {
#ifdef CHAIN_ETH
  if (c4_header_cache_latest_block_hash(ctx->chain_id, buf)) return bytes(buf, 32);
#else
  (void) ctx;
  (void) buf;
#endif
  return NULL_BYTES;
}

/** Appends `,"key":"csv_value"` (the CSV is transmitted as-is; server splits on comma). */
static void append_proxy_fields(buffer_t* payload, c4_rpc_ctx_t* ctx) {
  if (ctx->prover_mode != C4_PROVER_MODE_PROXY) return;
  if (ctx->proxy_rpc_urls && *ctx->proxy_rpc_urls && !strchr(ctx->proxy_rpc_urls, '"'))
    bprintf(payload, ",\"rpc\":\"%s\"", ctx->proxy_rpc_urls);
  if (ctx->proxy_beacon_urls && *ctx->proxy_beacon_urls && !strchr(ctx->proxy_beacon_urls, '"'))
    bprintf(payload, ",\"beacon\":\"%s\"", ctx->proxy_beacon_urls);
}

// Attempts to rewrite the pending POST prover request into a cache-friendly GET (URL + ttl).
// The chain-specific dispatcher decides which RPC methods are eligible (e.g. eth block/receipt
// proofs whose result is a pure function of method+block+version+zk+client_state+witness_key).
// Proxy mode is excluded because the proxy URL list needs to travel in the JSON body.
// Returns true on successful in-place rewrite; false leaves the request untouched for the
// classic POST-enrichment path.
static bool promote_prover_request_to_get(data_request_t* req, c4_rpc_ctx_t* ctx) {
  if (ctx->prover_mode == C4_PROVER_MODE_PROXY) return false;

  // json_parse mutates its input, so copy the payload into a NUL-terminated scratch buffer.
  char* scratch = safe_malloc(req->payload.len + 1);
  memcpy(scratch, req->payload.data, req->payload.len);
  scratch[req->payload.len] = '\0';

  json_t root    = json_parse(scratch);
  json_t jmethod = json_get(root, "method");
  json_t jparams = json_get(root, "params");
  if (jmethod.type != JSON_TYPE_STRING || jparams.type != JSON_TYPE_ARRAY) {
    safe_free(scratch);
    return false;
  }

  char*    method_str = bprintf(NULL, "%j", jmethod);
  char*    url        = NULL;
  uint32_t ttl        = 0;
  bool     ok         = c4_get_prover_cache_request(
      ctx->chain_id, method_str, jparams,
      c4_current_version_number(),
      (ctx->prover_flags & C4_PROVER_FLAG_ZK_PROOF) != 0,
      (ctx->prover_flags & C4_PROVER_FLAG_LIGHT_CLIENT) != 0,
      ctx->client_state, ctx->witness_keys,
      &url, &ttl);
  safe_free(method_str);
  safe_free(scratch);

  if (!ok || !url) return false;

  safe_free(req->payload.data);
  req->payload = NULL_BYTES;
  req->method  = C4_DATA_METHOD_GET;
  // POST prover requests emitted by the verifier never carry a url, but free defensively in case
  // a future code path attaches one before enrichment.
  if (req->url) safe_free(req->url);
  req->url = url;
  req->ttl = ttl;
  return true;
}

static void enrich_pending_prover_requests(c4_rpc_ctx_t* ctx) {
  for (data_request_t* req = ctx->verifier.state.requests; req; req = req->next) {
    if (req->type != C4_DATA_TYPE_PROVER || !c4_state_is_pending(req)) continue;
    if (req->method != C4_DATA_METHOD_POST || !req->payload.data || req->payload.len < 2) continue;
    if (bytes_memmem(req->payload, "\"version\"")) continue;
    if (req->payload.data[req->payload.len - 1] != (uint8_t) '}') continue;

    // Try the cache-friendly GET promotion first; if the chain module handles this method,
    // the payload is consumed and the request is rewritten in place.
    if (promote_prover_request_to_get(req, ctx)) continue;

    buffer_t  out = {0};
    bytes32_t lbh = {0};
    buffer_append(&out, bytes(req->payload.data, req->payload.len - 1));
    c4_append_prover_request_props(&out, ctx->client_state, ctx->chain_id, ctx->prover_flags, ctx->witness_keys, get_last_block_hash(ctx, lbh), ctx->now_ms);
    append_proxy_fields(&out, ctx);
    bprintf(&out, "}");
    safe_free(req->payload.data);
    req->payload = out.data;
  }
}
/* ── string converters ── */

static const char* status_to_string(c4_status_t status) {
  switch (status) {
    case C4_SUCCESS: return "success";
    case C4_ERROR: return "error";
    case C4_PENDING: return "pending";
  }
  return "error";
}

static const char* encoding_to_string(data_request_encoding_t encoding) {
  switch (encoding) {
    case C4_DATA_ENCODING_SSZ: return "ssz";
    case C4_DATA_ENCODING_JSON: return "json";
  }
  return "json";
}

static const char* method_to_string(data_request_method_t method) {
  switch (method) {
    case C4_DATA_METHOD_GET: return "get";
    case C4_DATA_METHOD_POST: return "post";
    case C4_DATA_METHOD_PUT: return "put";
    case C4_DATA_METHOD_DELETE: return "delete";
  }
  return "get";
}

static const char* data_request_type_to_string(data_request_type_t type) {
  switch (type) {
    case C4_DATA_TYPE_BEACON_API: return "beacon_api";
    case C4_DATA_TYPE_ETH_RPC: return "eth_rpc";
    case C4_DATA_TYPE_REST_API: return "rest_api";
    case C4_DATA_TYPE_INTERN: return "intern";
    case C4_DATA_TYPE_PROVER: return "prover";
    case C4_DATA_TYPE_CHECKPOINTZ: return "checkpointz";
    case C4_DATA_TYPE_CACHE: return "cache";
  }
  return "eth_rpc";
}

void c4i_verify_set_witness_keys(verify_ctx_t* ctx, const char* witness_keys_hex) {
  if (!witness_keys_hex) return;
  size_t len = strlen(witness_keys_hex);
  // "0x" + at least one 20-byte key (40 hex chars)
  if (len <= 40 || witness_keys_hex[0] != '0' || witness_keys_hex[1] != 'x') return;
  // Fail closed: keys that are configured but malformed must not be dropped silently,
  // since an empty key list allows sync paths that configured keys would reject.
  bytes_t keys = bytes(safe_malloc((len - 2) / 2), (uint32_t) ((len - 2) / 2));
  if ((len - 2) % 40 != 0 || hex_to_bytes(witness_keys_hex + 2, -1, keys) != (int) keys.len) {
    safe_free(keys.data);
    c4_state_add_error(&ctx->state, "invalid witness keys: expected 0x followed by 20-byte hex addresses");
    return;
  }
  if (ctx->witness_keys.data) safe_free(ctx->witness_keys.data);
  ctx->witness_keys = keys;
}

/* ── JSON helpers ── */

void c4i_add_data_request(buffer_t* result, data_request_t* req, bool req_ptr_as_string) {
  if (req_ptr_as_string)
    bprintf(result, "{\"req_ptr\": \"%l\",", (uint64_t) (uintptr_t) req);
  else
    bprintf(result, "{\"req_ptr\": %l,", (uint64_t) (uintptr_t) req);
  bprintf(result, "\"chain_id\": %l,", (uint64_t) req->chain_id);
  bprintf(result, "\"encoding\": \"%s\",", encoding_to_string(req->encoding));
  bprintf(result, "\"exclude_mask\": \"%d\",", (uint32_t) req->node_exclude_mask);
  if (req->delay)
    bprintf(result, "\"delay\": %d,", (uint32_t) req->delay);
  if (req->ttl)
    bprintf(result, "\"ttl\": %d,", (uint32_t) req->ttl);
  bprintf(result, "\"method\": \"%s\",", method_to_string(req->method));
  bprintf(result, "\"url\": \"%s\",", req->url);
  if (req->payload.data)
    bprintf(result, "\"payload\": %j,", (json_t) {.len = req->payload.len, .start = (char*) req->payload.data, .type = JSON_TYPE_OBJECT});
  bprintf(result, "\"type\": \"%s\"}", data_request_type_to_string(req->type));
}

static void append_pending_requests(buffer_t* buf, c4_state_t* state, bool req_ptr_as_string) {
  bprintf(buf, "\"requests\": [");
  for (data_request_t* req = c4_state_get_pending_request(state); req; req = req->next) {
    if (!req->response.data && !req->error) {
      if (buf->data.data[buf->data.len - 1] != '[') bprintf(buf, ",");
      c4i_add_data_request(buf, req, req_ptr_as_string);
    }
  }
  bprintf(buf, "]");
}

static char* build_error_or_pending(buffer_t* buf, c4_status_t status, c4_state_t* state, bool req_ptr_as_string) {
  switch (status) {
    case C4_ERROR:
      bprintf(buf, "\"error\": \"%S\"", state->error ? state->error : "unknown error");
      break;
    case C4_PENDING:
      append_pending_requests(buf, state, req_ptr_as_string);
      break;
    default:
      break;
  }
  return bprintf(buf, "}");
}

char* c4i_build_prover_json_status(c4_status_t status, c4_state_t* state,
                                   void* proof_ptr, uint32_t proof_len,
                                   bool req_ptr_as_string) {
  buffer_t buf = {0};
  bprintf(&buf, "{\"status\": \"%s\",", status_to_string(status));
  if (status == C4_SUCCESS) {
    if (req_ptr_as_string)
      return bprintf(&buf, "\"result\": \"0x%lx\", \"result_len\": %d}", (uint64_t) (uintptr_t) proof_ptr, proof_len);
    else
      return bprintf(&buf, "\"result\": %l, \"result_len\": %d}", (uint64_t) (uintptr_t) proof_ptr, proof_len);
  }
  return build_error_or_pending(&buf, status, state, req_ptr_as_string);
}

char* c4i_build_verifier_json_status(c4_status_t status, c4_state_t* state,
                                     ssz_ob_t result, bool reverted,
                                     bool req_ptr_as_string) {
  buffer_t buf = {0};
  // The EVM ran to completion but reverted. We expose this as a distinct
  // status (`revert`) so hosts can map it to a structured JSON-RPC error
  // (code 3) with the revert data attached (needed for EIP-3668 / CCIP-Read).
  if (status == C4_SUCCESS && reverted)
    return bprintf(&buf, "{\"status\": \"revert\", \"data\": %Z}", result);
  bprintf(&buf, "{\"status\": \"%s\",", status_to_string(status));
  return status == C4_SUCCESS
             ? bprintf(&buf, "\"result\": %Z}", result)
             : build_error_or_pending(&buf, status, state, req_ptr_as_string);
}

/**
 * Capture per-request snapshots before any prover communication starts.
 *
 * Reads `client_state` from storage once and lets each chain module attach
 * additional cache snapshots (`C4_DATA_TYPE_CACHE` `data_request_t` entries
 * keyed by their identifier, e.g. blockhash for OP execution payloads).
 * All entries are owned by `ctx` until they are either transferred to the
 * verifier (`rpc_transfer_snapshots`) or freed via `c4_rpc_ctx_free`.
 */
static void rpc_capture_snapshots(c4_rpc_ctx_t* ctx) {
  if (!ctx || ctx->client_state.data) return; // already captured
  // The client state is the sync committee state. An L2 that settles on L1 (EEZ) uses the
  // one of its L1; for all other chains `c4_get_l1_chain_id_for_l2` is the chain itself.
  ctx->client_state  = c4_get_client_state(c4_get_l1_chain_id_for_l2(ctx->chain_id));
  c4_init_ctx_t init = {.chain_id = ctx->chain_id, .client_state = ctx->client_state, .snapshots = NULL};
  c4_init_rpc_ctx(&init);
  ctx->snapshots = init.snapshots;
}

/**
 * Move `ctx->snapshots` to the head of `verifier.state.requests`.
 * After the call `ctx->snapshots == NULL`; ownership of the entries is
 * transferred to the verifier and they are released via `c4_state_free`.
 */
static void rpc_transfer_snapshots(c4_rpc_ctx_t* ctx) {
  if (!ctx || !ctx->snapshots) return;
  data_request_t* tail = ctx->snapshots;
  while (tail->next) tail = tail->next;
  tail->next                   = ctx->verifier.state.requests;
  ctx->verifier.state.requests = ctx->snapshots;
  ctx->snapshots               = NULL;
}

#ifndef VERIFIER
void c4_reset_verifier_caches(void) {}
#endif
#ifndef PROVER
void c4_reset_prover_caches(void) {}
#endif

// Dart FFI loads this via dlsym. Default visibility keeps it in the export
// trie even when the shared library is built with -fvisibility=hidden.
API_PUBLIC void c4_reset_caches(void) {
  c4_reset_verifier_caches();
  c4_reset_prover_caches();
}

/* ── Runtime chain registration ── */

// Maps a `"chain_type"` JSON value (number or string) to a `chain_type_t`.
// Returns -1 when the value cannot be interpreted; `out_err` then points at
// a static diagnostic suitable for `strdup`.
static int c4i_parse_chain_type_field(json_t ct, const char** out_err) {
  if (ct.type == JSON_TYPE_NOT_FOUND) {
    *out_err = "c4_configure_chain: missing required field \"chain_type\"";
    return -1;
  }
  if (ct.type == JSON_TYPE_NUMBER) {
    uint64_t v = json_as_uint64(ct);
    if (v > 255) {
      *out_err = "c4_configure_chain: chain_type out of range";
      return -1;
    }
    return (int) v;
  }
  if (ct.type == JSON_TYPE_STRING) {
    if (json_equal_string(ct, "ethereum") || json_equal_string(ct, "eth")) return C4_CHAIN_TYPE_ETHEREUM;
    if (json_equal_string(ct, "op") || json_equal_string(ct, "optimism")) return C4_CHAIN_TYPE_OP;
    if (json_equal_string(ct, "eez")) return C4_CHAIN_TYPE_EEZ;
    if (json_equal_string(ct, "arbitrum") || json_equal_string(ct, "arb")) return C4_CHAIN_TYPE_ARBITRUM;
    *out_err = "c4_configure_chain: unknown chain_type (expected one of ethereum, op, eez, arbitrum, or a numeric C4_CHAIN_TYPE_*)";
    return -1;
  }
  *out_err = "c4_configure_chain: chain_type must be a number or a string";
  return -1;
}

API_PUBLIC char* c4_configure_chain(const char* conf) {
  if (!conf || !*conf) return strdup("c4_configure_chain: conf is required");

  // Duplicate the input so the parsed `json_t` can reference a stable buffer
  // for the duration of the call; the handler copies anything it wants to
  // keep (arrays, byte32 hashes), so freeing `owned` at the end is safe.
  char* owned = strdup(conf);
  if (!owned) return strdup("c4_configure_chain: out of memory");

  json_t data = json_parse(owned);
  if (data.type != JSON_TYPE_OBJECT) {
    free(owned);
    return strdup("c4_configure_chain: conf must be a JSON object");
  }

  const char* parse_err = NULL;
  int         type      = c4i_parse_chain_type_field(json_get(data, "chain_type"), &parse_err);
  if (type < 0) {
    free(owned);
    return strdup(parse_err);
  }

  c4_state_t state = {0};
  bool       ok    = c4_register_chain(&state, (chain_type_t) type, data);
  free(owned);
  if (ok) {
    c4_state_free(&state);
    return NULL;
  }
  char* err = state.error ? strdup(state.error) : strdup("c4_configure_chain: unknown error");
  c4_state_free(&state);
  return err;
}

/* ── Standalone checkpoint setter ── */

void c4_set_checkpoint(chain_id_t chain_id, const char* checkpoint_hex) {
#ifdef CHAIN_ETH
  if (checkpoint_hex && strlen(checkpoint_hex) == 66) {
    bytes32_t checkpoint;
    // the checkpoint anchors a sync committee, which for an L2 settling on L1 (EEZ) is the one of its L1
    if (hex_to_bytes(checkpoint_hex + 2, 64, bytes(checkpoint, 32)) == 32)
      c4_eth_set_trusted_checkpoint(c4_get_l1_chain_id_for_l2(chain_id), checkpoint);
  }
#else
  (void) chain_id;
  (void) checkpoint_hex;
#endif
}

/* ── rpc_ctx lifecycle ── */

c4_rpc_ctx_t* c4_rpc_ctx_create(const char* method, const char* params, chain_id_t chain_id,
                                prover_flags_t prover_flags, verify_flags_t verify_flags,
                                c4_prover_mode_t prover_mode) {
  c4_rpc_ctx_t* ctx = safe_calloc(1, sizeof(c4_rpc_ctx_t));
  // The one clock read of this request: every time comparison uses `ctx->now_ms`.
  ctx->now_ms = c4_now_ms();
  if (!method || strlen(method) == 0) {
    ctx->error = strdup("method cannot be NULL or empty");
    ctx->phase = RPC_PHASE_DONE;
    return ctx;
  }
  if (prover_mode < C4_PROVER_MODE_LOCAL || prover_mode > C4_PROVER_MODE_LIGHT_CLIENT) {
    ctx->error = strdup("invalid prover_mode value");
    ctx->phase = RPC_PHASE_DONE;
    return ctx;
  }
#ifndef PROVER
  // Local, hybrid and light-client mode build (part of) the proof locally.
  if (prover_mode != C4_PROVER_MODE_REMOTE && prover_mode != C4_PROVER_MODE_PROXY) {
    ctx->error = strdup("prover_mode needs the local prover, which this build leaves out (PROVER=OFF); use remote or proxy mode");
    ctx->phase = RPC_PHASE_DONE;
    return ctx;
  }
#endif
  ctx->method       = strdup(method);
  ctx->params       = strdup(params ? params : "[]");
  ctx->chain_id     = chain_id;
  ctx->prover_flags = prover_flags;
  ctx->verify_flags = verify_flags;
  ctx->prover_mode  = prover_mode;
  ctx->phase        = RPC_PHASE_INIT;
  ctx->method_type  = METHOD_UNDEFINED;
#ifdef PROVER
  if (prover_mode == C4_PROVER_MODE_HYBRID || prover_mode == C4_PROVER_MODE_LIGHT_CLIENT)
    ctx->prover_flags |= C4_PROVER_FLAG_HYBRID;
  if (prover_mode == C4_PROVER_MODE_LIGHT_CLIENT)
    ctx->prover_flags |= C4_PROVER_FLAG_LIGHT_CLIENT;
#endif
  return ctx;
}

/**
 * Ends an RPC context with an error, so the next `c4_rpc_execute` returns `C4_ERROR`.
 * An earlier error is kept.
 * @param ctx the RPC context
 * @param error the message (copied)
 */
static void c4_rpc_ctx_fail(c4_rpc_ctx_t* ctx, const char* error) {
  if (!ctx->error) ctx->error = strdup(error);
  ctx->phase = RPC_PHASE_DONE;
}

void c4_rpc_ctx_set_proxy_urls(c4_rpc_ctx_t* ctx, const char* rpc_urls, const char* beacon_urls) {
  if (!ctx) return;
  if (ctx->proxy_rpc_urls) {
    free(ctx->proxy_rpc_urls);
    ctx->proxy_rpc_urls = NULL;
  }
  if (ctx->proxy_beacon_urls) {
    free(ctx->proxy_beacon_urls);
    ctx->proxy_beacon_urls = NULL;
  }
  if (rpc_urls && *rpc_urls) ctx->proxy_rpc_urls = strdup(rpc_urls);
  if (beacon_urls && *beacon_urls) ctx->proxy_beacon_urls = strdup(beacon_urls);
}

void c4_rpc_ctx_set_max_latest_age(c4_rpc_ctx_t* ctx, uint64_t max_age_seconds) {
  if (!ctx) return;
  ctx->max_latest_age = max_age_seconds;
}

void c4_rpc_ctx_set_now_ms(c4_rpc_ctx_t* ctx, uint64_t now_ms) {
  if (!ctx || !now_ms) return;
  ctx->now_ms = now_ms;
}

void c4_rpc_ctx_set_min_latest_block_ts(c4_rpc_ctx_t* ctx, uint64_t ts) {
  if (!ctx) return;
  ctx->min_latest_block_ts = ts;
}

void c4_rpc_ctx_set_witness_keys(c4_rpc_ctx_t* ctx, const char* keys_hex) {
  if (!ctx) return;
  if (ctx->witness_keys.data) {
    free(ctx->witness_keys.data);
    ctx->witness_keys = NULL_BYTES;
  }
  if (keys_hex && strlen(keys_hex) > 4 && keys_hex[0] == '0' && keys_hex[1] == 'x') {
    size_t hex_len = strlen(keys_hex) - 2;
    // Fail closed: keys that are configured but malformed end the request with an error
    // instead of running it without keys (an empty key list allows more sync paths).
    if (hex_len % 40 != 0 || hex_len / 2 > UINT32_MAX) {
      c4_rpc_ctx_fail(ctx, "invalid witness keys: expected 0x followed by 20-byte hex addresses");
      return;
    }
    ctx->witness_keys = bytes(safe_malloc(hex_len / 2), (uint32_t) (hex_len / 2));
    if (hex_to_bytes(keys_hex + 2, -1, ctx->witness_keys) != (int) ctx->witness_keys.len) {
      free(ctx->witness_keys.data);
      ctx->witness_keys = NULL_BYTES;
      c4_rpc_ctx_fail(ctx, "invalid witness keys: not a valid hex string");
    }
  }
}

static c4_status_t rpc_handle_verifying(c4_rpc_ctx_t* ctx);

static c4_status_t rpc_start_verifier(c4_rpc_ctx_t* ctx, bytes_t proof) {
  verify_flags_t vf = ctx->verify_flags;
  if (ctx->prover_flags & C4_PROVER_FLAG_ZK_PROOF)
    vf |= VERIFY_FLAG_ACCEPT_ZK_PROOF;
  if (ctx->prover_mode == C4_PROVER_MODE_REMOTE || ctx->prover_mode == C4_PROVER_MODE_PROXY || ctx->prover_mode == C4_PROVER_MODE_HYBRID ||
      ctx->prover_mode == C4_PROVER_MODE_LIGHT_CLIENT)
    vf |= VERIFY_FLAG_REMOTE_PROVER;
  if (ctx->prover_mode == C4_PROVER_MODE_HYBRID || ctx->prover_mode == C4_PROVER_MODE_LIGHT_CLIENT)
    vf |= VERIFY_FLAG_HYBRID;
  c4_status_t status = c4_verify_init(&ctx->verifier, proof, ctx->method, json_parse(ctx->params),
                                      ctx->chain_id, vf);
  if (status == C4_ERROR) {
    ctx->phase = RPC_PHASE_DONE;
    ctx->error = strdup(ctx->verifier.state.error ? ctx->verifier.state.error : "verifier init failed");
    return C4_ERROR;
  }
  if (ctx->witness_keys.data && ctx->witness_keys.len)
    ctx->verifier.witness_keys = bytes_dup(ctx->witness_keys);

  // The verifier runs at the request's time, so a slow answer is still checked against
  // the time the request started. The freshness bounds are forwarded 1:1; `0` keeps a
  // check disabled.
  ctx->verifier.now_ms              = ctx->now_ms;
  ctx->verifier.min_latest_block_ts = ctx->min_latest_block_ts;
  ctx->verifier.max_latest_age      = ctx->max_latest_age;

  // Hand off cache snapshots to the verifier so chain modules can locate them via
  // `c4_state_get_data_request_by_id` and the runtime auto-frees them on cleanup.
  rpc_transfer_snapshots(ctx);

  if (vf & VERIFY_FLAG_PROOF_ONLY) {
    ctx->phase            = RPC_PHASE_DONE;
    ctx->verifier.data    = (ssz_ob_t) {.def = &ssz_bytes_list, .bytes = proof};
    ctx->verifier.success = true;
    return C4_SUCCESS;
  }

  ctx->phase = RPC_PHASE_VERIFYING;
  return rpc_handle_verifying(ctx);
}

#ifdef PROVER
static bool        check_proving_prover_requests(c4_rpc_ctx_t* ctx);
static c4_status_t handle_request_prover(c4_rpc_ctx_t* ctx);

static c4_status_t rpc_handle_proving(c4_rpc_ctx_t* ctx) {
  for (int i = 0; i < MAX_PROOF_DEPTH; i++) {
    // A local prover for a PROVER request of the main prover runs first. Whether it
    // succeeds or fails, the request is answered afterwards and the main prover goes on.
    if (ctx->request_prover && handle_request_prover(ctx) == C4_PENDING) return C4_PENDING;

    c4_status_t status = c4_prover_execute(ctx->prover);
    if (status == C4_SUCCESS) {
      ctx->proof       = ctx->prover->proof;
      ctx->proof_owned = false;
      //    bytes_write(ctx->proof, fopen("last_proof.ssz", "wb"), true);
      return rpc_start_verifier(ctx, ctx->proof);
    }
    if (status == C4_ERROR) return status;
    // pending: does the prover wait for a proof this context builds itself?
    if (!check_proving_prover_requests(ctx)) return C4_PENDING;
  }
  ctx->error = bprintf(NULL, "Max proof depth reached");
  ctx->phase = RPC_PHASE_DONE;
  return C4_ERROR;
}
#endif

static c4_status_t rpc_handle_remote_proof(c4_rpc_ctx_t* ctx) {
  if (!ctx->rpc_state.requests) {
    ctx->rpc_state.requests           = safe_calloc(1, sizeof(data_request_t));
    ctx->rpc_state.requests->type     = C4_DATA_TYPE_PROVER;
    ctx->rpc_state.requests->chain_id = ctx->chain_id;
    ctx->rpc_state.requests->method   = C4_DATA_METHOD_POST;
    ctx->rpc_state.requests->encoding = C4_DATA_ENCODING_SSZ;
    buffer_t method_buf               = {0};
    buffer_t params_buf               = {0};
    buffer_t payload                  = {0};

    c4_get_prover_payload(ctx->chain_id, ctx->method, ctx->params, ctx->verify_flags, &method_buf, &params_buf);

    bprintf(&payload, "{\"method\": \"%s\", \"params\": %s",
            method_buf.data.len ? (char*) method_buf.data.data : ctx->method,
            params_buf.data.len ? (char*) params_buf.data.data : ctx->params);
    buffer_free(&method_buf);
    buffer_free(&params_buf);
    bytes32_t lbh = {0};
    c4_append_prover_request_props(&payload, ctx->client_state, ctx->chain_id, ctx->prover_flags, ctx->witness_keys, get_last_block_hash(ctx, lbh), ctx->now_ms);
    append_proxy_fields(&payload, ctx);
    bprintf(&payload, "}");
    ctx->rpc_state.requests->payload = payload.data;

    return C4_PENDING;
  }

  // fallback to local proving in case of an error, unless the host excluded it
  // (`VERIFY_FLAG_NO_LOCAL_FALLBACK`) or the build has no prover
  if (ctx->rpc_state.requests->error) {
#ifdef PROVER
    if (ctx->verify_flags & VERIFY_FLAG_NO_LOCAL_FALLBACK) {
      ctx->error = bprintf(NULL, "remote proof failed (no local proving): %s", ctx->rpc_state.requests->error);
      ctx->phase = RPC_PHASE_DONE;
      return C4_ERROR;
    }
    c4_request_free(ctx->rpc_state.requests);
    ctx->rpc_state.requests = NULL;
    ctx->prover             = c4_prover_create(ctx->method, ctx->params, ctx->chain_id, ctx->prover_flags);
    ctx->phase              = RPC_PHASE_PROVING;
    return rpc_handle_proving(ctx);
#else
    // without the prover there is no local proof to fall back to
    ctx->error = bprintf(NULL, "remote proof failed (no local proving): %s", ctx->rpc_state.requests->error);
    ctx->phase = RPC_PHASE_DONE;
    return C4_ERROR;
#endif
  }

  if (ctx->rpc_state.requests->response.data) {
    ctx->proof       = ctx->rpc_state.requests->response;
    ctx->proof_owned = false; // proof is still owned by the rpc_state.requests
    return rpc_start_verifier(ctx, ctx->proof);
  }

  return C4_PENDING;
}

static c4_status_t rpc_handle_unproofable(c4_rpc_ctx_t* ctx) {
  if (!ctx->rpc_state.requests) {
    buffer_t payload = {0};
    bprintf(&payload, "{\"jsonrpc\": \"2.0\",\"id\": 1, \"method\": \"%s\", \"params\": %s}", ctx->method, ctx->params);

    ctx->rpc_state.requests           = safe_calloc(1, sizeof(data_request_t));
    ctx->rpc_state.requests->type     = C4_DATA_TYPE_ETH_RPC;
    ctx->rpc_state.requests->chain_id = ctx->chain_id;
    ctx->rpc_state.requests->method   = C4_DATA_METHOD_POST;
    ctx->rpc_state.requests->encoding = C4_DATA_ENCODING_JSON;
    ctx->rpc_state.requests->payload  = payload.data;

    return C4_PENDING;
  }

  if (ctx->rpc_state.requests->error) {
    ctx->error = bprintf(NULL, "RPC request failed: %s", ctx->rpc_state.requests->error);
    ctx->phase = RPC_PHASE_DONE;
    return C4_ERROR;
  }

  if (ctx->rpc_state.requests->response.data) {
    // make it null terminated
    bytes_t resp = ctx->rpc_state.requests->response;
    char*   tmp  = safe_malloc(resp.len + 1);
    memcpy(tmp, resp.data, resp.len);
    tmp[resp.len] = '\0';

    json_t rpc_json  = json_parse(tmp);
    json_t rpc_error = json_get(rpc_json, "error");

    if (rpc_error.type != JSON_TYPE_NOT_FOUND) {
      json_t msg = json_get(rpc_error, "message");
      ctx->error = (msg.type == JSON_TYPE_STRING)
                       ? bprintf(NULL, "%j", msg)
                       : bprintf(NULL, "RPC error");
      safe_free(tmp);
      ctx->phase = RPC_PHASE_DONE;
      return C4_ERROR;
    }

    json_t rpc_result = json_get(rpc_json, "result");
    if (rpc_result.type != JSON_TYPE_NOT_FOUND) {
      ctx->phase         = RPC_PHASE_DONE;
      ctx->verifier.data = (ssz_ob_t) {.def = &ssz_json_def, .bytes = bytes_dup(bytes((uint8_t*) rpc_result.start, rpc_result.len))};
      ctx->verifier.flags |= VERIFY_FLAG_FREE_DATA;
      safe_free(tmp);
      return C4_SUCCESS;
    }
    else {
      safe_free(tmp);
      ctx->error = bprintf(NULL, "RPC result is not found");
      ctx->phase = RPC_PHASE_DONE;
      return C4_ERROR;
    }
  }

  return C4_PENDING;
}

/* ── Local prover for PROVER requests: emitted by the verifier (PAP), or by a main prover
      that runs locally (proof of another chain, e.g. the L1 proof of an EEZ anchor) ── */

#ifdef PROVER
static data_request_t* find_pending_prover_request(c4_state_t* state) {
  for (data_request_t* req = state->requests; req; req = req->next) {
    if (req->type == C4_DATA_TYPE_PROVER && c4_state_is_pending(req))
      return req;
  }
  return NULL;
}

static prover_ctx_t* create_prover_from_request(c4_rpc_ctx_t* rpc_ctx, data_request_t* req) {
  if (!req->payload.data || !req->payload.len || req->payload.len > (UINT32_MAX - 1)) {
    req->error = strdup("Empty or oversized prover request payload");
    return NULL;
  }
  char* tmp = safe_malloc(req->payload.len + 1);
  memcpy(tmp, req->payload.data, req->payload.len);
  tmp[req->payload.len] = '\0';

  json_t root = json_parse(tmp);
  if (root.type != JSON_TYPE_OBJECT) {
    safe_free(tmp);
    req->error = strdup("Invalid prover request payload");
    return NULL;
  }
  json_t method = json_get(root, "method");
  json_t params = json_get(root, "params");

  if (method.type != JSON_TYPE_STRING || params.type == JSON_TYPE_NOT_FOUND) {
    safe_free(tmp);
    req->error = strdup("Invalid prover request payload");
    return NULL;
  }

  char* method_str = bprintf(NULL, "%j", method);
  char* params_str = bprintf(NULL, "%j", params);
  safe_free(tmp);

  // A verifier may ask for a proof of another chain than the one of the request (the
  // request names it in `chain_id`); without one the proof is for the chain of the request.
  prover_ctx_t* pctx = c4_prover_create(method_str, params_str, req->chain_id ? req->chain_id : rpc_ctx->chain_id, rpc_ctx->prover_flags);
  safe_free(method_str);
  safe_free(params_str);
  if (!pctx) {
    req->error = strdup("Failed to create local prover");
    return NULL;
  }
  // Reuse the snapshot taken at request start so the sub-prover sees the same client_state
  // as the main prover, regardless of any storage updates that happened since.
  pctx->client_state = bytes_dup(rpc_ctx->client_state);
  if (pctx->state.error) {
    req->error        = pctx->state.error;
    pctx->state.error = NULL;
    c4_prover_free(pctx);
    return NULL;
  }
  return pctx;
}

static void free_request_prover(c4_rpc_ctx_t* ctx) {
  if (!ctx->request_prover) return;
  c4_prover_free(ctx->request_prover->ctx);
  safe_free(ctx->request_prover);
  ctx->request_prover = NULL;
}
#endif

bool c4_is_remote_delegated_prover_method(const char* method) {
  if (!method) return false;
  return strcmp(method, "eth_getBlockHeader") == 0 ||
         strcmp(method, "eth_getBlockByNumber") == 0 ||
         strcmp(method, "eth_getBlockByHash") == 0;
}

#ifdef PROVER
static bool is_remote_delegated_method(data_request_t* req) {
  if (req->method != C4_DATA_METHOD_POST) return req->method == C4_DATA_METHOD_GET;
  if (!req->payload.data || !req->payload.len || req->payload.len > (UINT32_MAX - 1)) return false;
  char* tmp = safe_malloc(req->payload.len + 1);
  memcpy(tmp, req->payload.data, req->payload.len);
  tmp[req->payload.len] = '\0';
  json_t root           = json_parse(tmp);
  json_t method         = json_get(root, "method");
  bool   remote         = false;
  if (method.type == JSON_TYPE_STRING) {
    char* m = bprintf(NULL, "%j", method);
    remote  = c4_is_remote_delegated_prover_method(m);
    safe_free(m);
  }
  safe_free(tmp);
  return remote;
}

/**
 * Starts a local prover that answers a pending PROVER request.
 *
 * @param ctx RPC context
 * @param prover_req pending PROVER request of the verifier or of the main prover
 * @return `true` if the prover was created; on failure `prover_req->error` is set
 */
static bool start_request_prover(c4_rpc_ctx_t* ctx, data_request_t* prover_req) {
  prover_ctx_t* pctx = create_prover_from_request(ctx, prover_req);
  if (!pctx) return false;
  request_prover_t* rp = safe_calloc(1, sizeof(request_prover_t));
  rp->request          = prover_req;
  rp->ctx              = pctx;
  ctx->request_prover  = rp;
  return true;
}

#endif

// returns true if there is a prover request which needs to be handled
static bool check_prover_requests(c4_rpc_ctx_t* ctx) {
  if (ctx->request_prover) return true;
  if (ctx->prover_mode == C4_PROVER_MODE_REMOTE || ctx->prover_mode == C4_PROVER_MODE_PROXY) {
    enrich_pending_prover_requests(ctx);
    return false;
  }
#ifndef PROVER
  return false; // not reached: without the prover only remote and proxy contexts are created
#else
  data_request_t* prover_req = find_pending_prover_request(&ctx->verifier.state);
  if (!prover_req) return false;
  if ((ctx->prover_mode == C4_PROVER_MODE_HYBRID || ctx->prover_mode == C4_PROVER_MODE_LIGHT_CLIENT) && is_remote_delegated_method(prover_req)) {
    enrich_pending_prover_requests(ctx);
    return false;
  }
  return start_request_prover(ctx, prover_req);
#endif
}

#ifdef PROVER

/**
 * Checks whether the main prover waits for a proof that is built locally.
 *
 * A prover may need the proof of another chain: an L2 that settles on L1 (EEZ) asks for
 * the L1 proof of its anchor with a PROVER request that carries the L1 chain id. A proof
 * that is built locally is built locally as a whole: the request is answered by a local
 * prover of that chain, no remote prover is involved. Its data requests (execution RPC and
 * Beacon API of the L1) carry the L1 chain id and are routed by the host. This covers
 * local mode and the local fallback of remote and proxy mode.
 *
 * Hybrid and light-client mode are the exception: they have a remote prover and get their
 * header proofs from it, so PROVER requests of the main prover are left to the host.
 *
 * @param ctx RPC context in the proving phase
 * @return `true` if a local prover for a PROVER request of the main prover is running
 */
static bool check_proving_prover_requests(c4_rpc_ctx_t* ctx) {
  if (ctx->request_prover) return true;
  if (ctx->prover_mode == C4_PROVER_MODE_HYBRID || ctx->prover_mode == C4_PROVER_MODE_LIGHT_CLIENT || !ctx->prover) return false;
  data_request_t* prover_req = find_pending_prover_request(&ctx->prover->state);
  // only requests that name method and params; a GET request addresses a prover endpoint
  if (!prover_req || prover_req->method != C4_DATA_METHOD_POST) return false;
  // On failure the request carries the error, and the main prover reports it on its next
  // run. Returning `true` keeps the loop of the caller going instead of handing the failed
  // request to the host.
  if (!start_request_prover(ctx, prover_req) && !prover_req->error) prover_req->error = strdup("Failed to create local prover");
  return true;
}

static c4_status_t handle_request_prover(c4_rpc_ctx_t* ctx) {
  request_prover_t* rp     = ctx->request_prover;
  c4_status_t       status = c4_prover_execute(rp->ctx);
  switch (status) {
    case C4_SUCCESS:
      rp->request->response            = bytes_dup(rp->ctx->proof);
      rp->request->response_node_index = 0;
      free_request_prover(ctx);
      return C4_SUCCESS;
    case C4_ERROR:
      rp->request->error = strdup(rp->ctx->state.error ? rp->ctx->state.error : "local prover failed");
      // make sure the error is also set on the verifier. In the proving phase the request
      // belongs to the main prover, which reports the error of the request itself.
      if (ctx->phase == RPC_PHASE_VERIFYING && !ctx->verifier.state.error)
        ctx->verifier.state.error = bprintf(NULL, "Proof-creating for %s (%j) failed: %s", rp->ctx->method, rp->ctx->params, rp->request->error);
      free_request_prover(ctx);
      return C4_ERROR;
    default:
      return C4_PENDING;
  }
}
#endif

static c4_status_t rpc_handle_verifying(c4_rpc_ctx_t* ctx) {
  for (int i = 0; i < MAX_PROOF_DEPTH; i++) {
#ifdef PROVER
    if (ctx->request_prover) // if the verifier requested proof, we need to handle it first.
      TRY_ASYNC(handle_request_prover(ctx));
#endif

    c4_status_t status = c4_verify(&ctx->verifier);
    if (status == C4_SUCCESS || status == C4_ERROR) { // are we done?
      ctx->phase = RPC_PHASE_DONE;
      return status;
    }
    // so there are pending requests, let's check if the verifier requested proof again.
    // if there was a prover request, we need repeat the loop to handle it.
    if (!check_prover_requests(ctx)) return C4_PENDING;
  }
  ctx->error = bprintf(NULL, "Max proof depth reached");
  ctx->phase = RPC_PHASE_DONE;
  return C4_ERROR;
}

c4_status_t c4_rpc_execute(c4_rpc_ctx_t* ctx) {
  if (!ctx) return C4_ERROR;
  switch (ctx->phase) {
    case RPC_PHASE_INIT: {
      // Classify the method FIRST. `c4_get_method_type` is a pure
      // string-matching dispatcher (chain plugins run `strcmp` over a
      // static method-name table) and does NOT touch `c4_chain_fork_id`,
      // so it is safe to run before the Beacon-API refresh. Classify
      // only once per request: the recursive re-entry from
      // RPC_PHASE_FORK_SCHEDULE already has `method_type` populated and
      // must not re-parse `params` (that would redo work and could
      // confuse diagnostic output if the caller mutated `params`).
      if (ctx->method_type == METHOD_UNDEFINED)
        ctx->method_type = c4_get_method_type(ctx->chain_id, ctx->method,
                                              json_parse(ctx->params), ctx->verify_flags);

      // Only methods that actually reach into the fork-id lookups during
      // proving / verifying need the Beacon-API fork schedule to be fresh:
      //   - METHOD_PROOFABLE: the prover walks consensus data.
      //   - METHOD_LOCAL: PAP call simulation and signed-tx packaging may
      //     consult chain-fork rules (evmone hardfork gating, tx-type
      //     selection), so keep the refresh on the safe side.
      // UNPROOFABLE goes straight to the host RPC, and UNDEFINED /
      // NOT_SUPPORTED short-circuits to an error below — skipping the
      // refresh for them avoids forcing offline mocks / direct-passthrough
      // proxies to serve a Beacon endpoint they never need.
      if (ctx->method_type == METHOD_PROOFABLE || ctx->method_type == METHOD_LOCAL) {
        if (rpc_check_fork_schedule(ctx) == C4_PENDING) {
          ctx->phase = RPC_PHASE_FORK_SCHEDULE;
          return C4_PENDING;
        }
      }

      // Must run before `get_last_block_hash` / hybrid cache lookups so a replay
      // advertises the same `last_block_hash` the original request did.
      rpc_load_header_cache(ctx);
      switch (ctx->method_type) {
        case METHOD_PROOFABLE:
          // Capture client_state + chain-specific cache snapshots ONCE per request, before any
          // network I/O. Verifier-issued sub-provers and the verifier itself reuse this snapshot
          // so concurrent storage updates cannot taint an in-flight request (race-free design).
          rpc_capture_snapshots(ctx);
          if (ctx->proof.data) // the user passed in a proof
            return rpc_start_verifier(ctx, ctx->proof);
          else if (ctx->prover_mode == C4_PROVER_MODE_REMOTE || ctx->prover_mode == C4_PROVER_MODE_PROXY) {
            ctx->phase = RPC_PHASE_RPC;
            return rpc_handle_remote_proof(ctx);
          }
          else { // local or hybrid: create the proof locally
#ifdef PROVER
            ctx->prover               = c4_prover_create(ctx->method, ctx->params, ctx->chain_id, ctx->prover_flags);
            ctx->phase                = RPC_PHASE_PROVING;
            ctx->prover->client_state = bytes_dup(ctx->client_state);
            return rpc_handle_proving(ctx);
#else
            // not reached: `c4_rpc_ctx_create` refuses these modes without the prover
            ctx->error = strdup("local proving is not available (PROVER=OFF)");
            ctx->phase = RPC_PHASE_DONE;
            return C4_ERROR;
#endif
          }

        case METHOD_LOCAL:
          return rpc_start_verifier(ctx, NULL_BYTES);

        case METHOD_UNPROOFABLE:
          ctx->phase = RPC_PHASE_RPC;
          return rpc_handle_unproofable(ctx);

        case METHOD_UNDEFINED:
        case METHOD_NOT_SUPPORTED:
          ctx->error = bprintf(NULL, "Method %s is not supported", ctx->method);
          ctx->phase = RPC_PHASE_DONE;
          return C4_ERROR;
      }
      break;
    }

    case RPC_PHASE_FORK_SCHEDULE: {
      c4_status_t fs = rpc_check_fork_schedule(ctx);
      if (fs == C4_PENDING) return C4_PENDING;
      // Fork schedule settled (success or degraded to built-in): resume
      // the INIT path from the top so the normal classification runs.
      // The recursive call is bounded: after a successful apply /
      // mark_unavailable, `is_fresh` returns true and the INIT branch
      // will not re-enter RPC_PHASE_FORK_SCHEDULE on this call.
      ctx->phase = RPC_PHASE_INIT;
      return c4_rpc_execute(ctx);
    }

    case RPC_PHASE_PROVING:
#ifdef PROVER
      return rpc_handle_proving(ctx);
#else
      return C4_ERROR; // not reached: no context enters this phase without the prover
#endif

    case RPC_PHASE_VERIFYING:
      return rpc_handle_verifying(ctx);

    case RPC_PHASE_RPC:
      if (ctx->method_type == METHOD_PROOFABLE)
        return rpc_handle_remote_proof(ctx);
      return rpc_handle_unproofable(ctx);

    case RPC_PHASE_DONE:
      if (ctx->error) return C4_ERROR;
      return C4_SUCCESS;
  }

  return C4_ERROR;
}

c4_state_t* c4_rpc_get_state(c4_rpc_ctx_t* ctx) {
  switch (ctx->phase) {
#ifdef PROVER
    case RPC_PHASE_PROVING:
      // a local prover for a PROVER request of the main prover runs first
      if (ctx->request_prover)
        return &ctx->request_prover->ctx->state;
      return ctx->prover ? &ctx->prover->state : NULL;
#endif
    case RPC_PHASE_VERIFYING:
#ifdef PROVER
      if (ctx->request_prover)
        return &ctx->request_prover->ctx->state;
#endif
      return &ctx->verifier.state;
    case RPC_PHASE_RPC:
    case RPC_PHASE_FORK_SCHEDULE:
      return &ctx->rpc_state;
    case RPC_PHASE_DONE:
      return &ctx->verifier.state;
    default:
      return NULL;
  }
}

void c4_rpc_ctx_free(c4_rpc_ctx_t* ctx) {
  if (!ctx) return;
  rpc_save_header_cache(ctx);
  // No fork-schedule cleanup needed: the cache no longer holds any
  // per-context state (the former "fetch in progress" dedup flag was
  // removed because it could starve a concurrent RPC into verifying
  // with a stale `fork_epochs` table — see the long comment above
  // `enqueue_fork_schedule_request`).
#ifdef PROVER
  free_request_prover(ctx);
#endif
  if (ctx->method) free(ctx->method);
  if (ctx->params) free(ctx->params);
#ifdef PROVER
  if (ctx->prover) c4_prover_free(ctx->prover);
#endif
  c4_verify_free_data(&ctx->verifier);
  if (ctx->proof_owned && ctx->proof.data) free(ctx->proof.data);
  if (ctx->witness_keys.data) free(ctx->witness_keys.data);
  if (ctx->proxy_rpc_urls) free(ctx->proxy_rpc_urls);
  if (ctx->proxy_beacon_urls) free(ctx->proxy_beacon_urls);
  if (ctx->rpc_state.requests)
    c4_request_free(ctx->rpc_state.requests);
  if (ctx->rpc_state.error) safe_free(ctx->rpc_state.error);
  // Snapshots are normally transferred to verifier.state.requests in rpc_start_verifier;
  // this cleanup only triggers if the request errored out before the verifier started.
  while (ctx->snapshots) {
    data_request_t* next = ctx->snapshots->next;
    c4_request_free(ctx->snapshots);
    ctx->snapshots = next;
  }
  if (ctx->client_state.data) safe_free(ctx->client_state.data);
  if (ctx->error) free(ctx->error);
  free(ctx);
}

/* ── Unified JSON status for rpc_ctx ── */

char* c4_rpc_build_json_status(c4_rpc_ctx_t* ctx, bool req_ptr_as_string) {
  c4_status_t status = c4_rpc_execute(ctx);
  buffer_t    buf    = {0};

  // EVM revert: the call ran to completion but reverted. Surface as a
  // distinct `revert` status with the raw revert bytes in `data`. Hosts map
  // this to JSON-RPC error code 3 (used by ethers for CCIP-Read / EIP-3668).
  if (status == C4_SUCCESS && (ctx->verifier.flags & VERIFY_FLAG_REVERTED))
    return bprintf(&buf, "{\"status\": \"revert\", \"data\": %Z}", ctx->verifier.data);

  bprintf(&buf, "{\"status\": \"%s\",", status_to_string(status));

  switch (status) {
    case C4_SUCCESS:
      bprintf(&buf, "\"result\": %Z", ctx->verifier.data);
      break;

    case C4_ERROR:
      if (ctx->error)
        bprintf(&buf, "\"error\": \"%S\"", ctx->error);
      else if (ctx->phase == RPC_PHASE_VERIFYING || ctx->phase == RPC_PHASE_DONE)
        bprintf(&buf, "\"error\": \"%S\"", ctx->verifier.state.error);
#ifdef PROVER
      else if (ctx->prover && ctx->prover->state.error)
        bprintf(&buf, "\"error\": \"%S\"", ctx->prover->state.error);
#endif
      else
        bprintf(&buf, "\"error\": \"unknown error\"");
      break;

    case C4_PENDING: {
      c4_state_t* state = c4_rpc_get_state(ctx);
      if (state)
        append_pending_requests(&buf, state, req_ptr_as_string);
      else
        bprintf(&buf, "\"requests\": []");
      break;
    }
  }

  return bprintf(&buf, "}");
}

char* c4i_decode_proof(bytes_t proof) {
  const ssz_def_t* def = c4_get_req_type_from_req(proof);
  if (!def)
    return bprintf(NULL, "{\"error\": \"Unknown proof format: no proof type for chain type %d\"}",
                   (int) c4_get_chain_type_from_req(proof));
  ssz_ob_t request = {.def = def, .bytes = proof};
  // Checked as the verifier checks a proof before it reads one (`c4_verify_init`): the
  // JSON encoder trusts the offsets and lengths it walks.
  c4_state_t state = {0};
  if (!ssz_is_valid(request, true, &state)) {
    char* status = bprintf(NULL, "{\"error\": \"Invalid proof: %S\"}",
                           state.error ? state.error : "not a valid SSZ object of its type");
    c4_state_free(&state);
    return status;
  }
  return bprintf(NULL, "{\"result\": %Z}", request);
}
