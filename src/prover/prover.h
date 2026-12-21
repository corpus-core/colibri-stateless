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

#ifndef C4_PROVER_H
#define C4_PROVER_H

#ifdef __cplusplus
extern "C" {
#endif

#include "../util/chains.h"
#include "../util/state.h"

// : APIs

// :: Internal APIs

// ::: prover.h
// The prover API is used to create proofs for a given method and parameters.
//
// Example:
//
// ```c
// prover_ctx_t* ctx = c4_prover_create("eth_getBlockByNumber", "[\"latest\", false]", chain_id, C4_PROVER_FLAG_INCLUDE_CODE);
//
// // Execute prover in a loop:
// data_request_t* data_request = NULL;
// bytes_t proof = {0};
// while (true) {
//   switch (c4_prover_execute(ctx)) {
//     case C4_SUCCESS:
//       proof = bytes_dup(ctx->proof);
//       break;
//     case C4_PENDING:
//       while ((data_request = c4_state_get_pending_request(&ctx->state)))
//          fetch_data(data_request);
//       break;
//     case C4_ERROR:
//       printf("Error: %s\n", ctx->state.error);
//       break;
//   }
// }
// c4_prover_free(ctx);
// ```

// `prover_flag_types_t` and `prover_flags_t` live in `prover_flags.h`, so a build without the
// prover (`PROVER=OFF`) reads the same bits for its remote proof requests.
#include "prover_flags.h"

/**
 * **CHECK_JSON_INPUT(val, def, error_prefix)** - Validate request input params once per context.
 *
 * Validates `val` against the schema `def`, but only if the input parameters have not been
 * validated yet for this prover context. On success it sets `C4_PROVER_FLAG_INPUT_VALIDATED`
 * so async re-entries (repeated `C4_PENDING` executions) and nested dispatch skip re-validation.
 *
 * Prefer this over `CHECK_JSON_CACHED` for request parameters: it avoids hashing the payload on
 * every call and instead relies on a single per-context flag. `CHECK_JSON_CACHED` remains the
 * right choice for large *results* (e.g. `eth_getBlockReceipts`) which are validated once but are
 * not the request input. Assumes a `prover_ctx_t* ctx` is in scope.
 *
 * ```c
 * CHECK_JSON_INPUT(json_at(ctx->params, 0), JSON_GET_LOGS_FILTER_FIELDS, "Invalid eth_getLogs filter: ");
 * ```
 */
#define CHECK_JSON_INPUT(val, def, error_prefix)          \
  do {                                                    \
    if (!(ctx->flags & C4_PROVER_FLAG_INPUT_VALIDATED)) { \
      CHECK_JSON(val, def, error_prefix);                 \
      ctx->flags |= C4_PROVER_FLAG_INPUT_VALIDATED;       \
    }                                                     \
  } while (0)

#ifdef PROVER_CACHE
typedef union {
  uint8_t  bytes32[32];
  uint64_t uint64[4];
} prover_cache_key_t;

typedef void (*cache_free_cb)(void*);
typedef struct cache_entry {
  prover_cache_key_t  key;               ///< 32-byte cache key
  void*               value;             ///< Cached payload (ownership per `free` callback)
  uint32_t            size;              ///< Size of `value` in bytes
  uint64_t            timestamp;         ///< TTL: relative ms until global promotion, or absolute expiry in global cache; `0` = local-only or invalidated
  cache_free_cb       free;              ///< Frees `value` when the entry is evicted
  uint32_t            use_counter;       ///< References from local copies of a global entry
  uint64_t            last_used;         ///< Global cache only: value of the cache access counter when the entry was added or last hit (higher = more recent); drives least-recently-used eviction
  struct cache_entry* next;              ///< Next entry in the per-context linked list
  bool                from_global_cache; ///< True if this local entry mirrors a global cache hit
} cache_entry_t;
#endif

/**
 * State for a single proof generation run.
 *
 * Create with `c4_prover_create`, drive `c4_prover_execute` until not `C4_PENDING`,
 * then read `proof`. On failure, inspect `state.error`.
 */
#ifdef PROVER_TRACE
// Forward declaration for pointer fields
typedef struct prover_trace_span prover_trace_span_t;
#endif
typedef struct {
  char*          method;          ///< RPC method name (heap-owned)
  json_t         params;          ///< RPC parameters as parsed JSON array (owns `start` buffer)
  bytes_t        proof;           ///< Encoded proof bytes when generation succeeds (heap-owned)
  chain_id_t     chain_id;        ///< Target chain for module dispatch
  c4_state_t     state;           ///< Pending requests and error message
  prover_flags_t flags;           ///< Bitmask of `prover_flag_types_t`
  bytes_t        client_state;    ///< Optional synced-period / checkpoint snapshot from the client
  bytes32_t      last_block_hash; ///< Cached EL block hash; skips redundant block proofs when it matches the request
  bytes_t        witness_key;     ///< Witness signer key material for checkpoint signing
#ifdef PROVER_CACHE
  cache_entry_t* cache; ///< Per-request cache list (server builds; promotes to global on free)
#endif
#ifdef HTTP_SERVER
  uint32_t client_type; ///< Beacon client compatibility hint for server-side routing
#endif
  uint32_t version;       ///< Requesting client version (affects proof URL layout and features)
  uint64_t compute_units; ///< Work units accumulated for the `Compute-Units` HTTP response header

#ifdef PROVER_TRACE
  prover_trace_span_t* trace_spans; ///< Finished spans (consumed by server export)
  prover_trace_span_t* trace_open;  ///< Currently open span, if any
#endif
} prover_ctx_t;

/**
 * Allocates and initializes a prover context for one RPC proof request.
 *
 * Always returns a non-NULL context. On invalid input, `ctx->state.error` is set
 * and subsequent `c4_prover_execute` calls return `C4_ERROR`.
 * `ctx->version` starts as this build's client version. A server replaces it
 * with the requesting client's version before execution.
 *
 * @param method RPC method to prove (must not be NULL)
 * @param params JSON array string, or NULL for `"[]"`
 * @param chain_id target chain id
 * @param flags bitmask of `prover_flag_types_t`
 * @return newly allocated context; release with `c4_prover_free`
 */
// The context is zero-filled with safe_calloc(). Do not mark this M_RET:
// ownership_returns(malloc) tells scan-build the block is uninitialized, so
// reads of state.error are reported as garbage. That report is not a real bug.
prover_ctx_t* c4_prover_create(char* method, char* params, chain_id_t chain_id, prover_flags_t flags);

/**
 * Releases all resources owned by `ctx`, including the context struct.
 *
 * @param ctx prover context to destroy (may be NULL)
 */
void c4_prover_free(prover_ctx_t* ctx);

/**
 * Runs one step of proof generation for the chain module selected by `ctx->chain_id`.
 *
 * When the return value is `C4_PENDING`, satisfy requests in `ctx->state` and call
 * again. Repeat until `C4_SUCCESS` (`ctx->proof` populated) or `C4_ERROR`
 * (`ctx->state.error`).
 *
 * @param ctx prover context (must not be NULL)
 * @return `C4_PENDING`, `C4_SUCCESS`, or `C4_ERROR`
 */
c4_status_t c4_prover_execute(prover_ctx_t* ctx);

/**
 * Derives the current prover state without advancing execution.
 *
 * @param ctx prover context (must not be NULL)
 * @return `C4_ERROR` if `state.error` is set, `C4_SUCCESS` if `proof` is ready, otherwise `C4_PENDING`
 */
c4_status_t c4_prover_status(prover_ctx_t* ctx);

#ifdef PROVER_CACHE
/**
 * Retrieve a cached value by key from the local list, then the global cache.
 *
 * If found globally, copies metadata into the local list for thread-safe reuse.
 *
 * @param ctx prover context
 * @param key 32-byte cache key
 * @return read-only pointer to cached value, or NULL if not found (do not mutate; valid until cache cleanup or `c4_prover_free`)
 */
const void* c4_prover_cache_get(prover_ctx_t* ctx, bytes32_t key);

/**
 * Retrieve a cached value by key from the local per-context list only.
 *
 * @param ctx prover context
 * @param key 32-byte cache key
 * @return read-only pointer to cached value, or NULL if not found
 */
const void* c4_prover_cache_get_local(prover_ctx_t* ctx, bytes32_t key);
/**
 * Store a value in the local cache.
 *
 * Entries with `duration_ms > 0` may be promoted to the global cache when
 * `c4_prover_free` runs; `duration_ms == 0` keeps the entry local-only.
 *
 * @param ctx prover context
 * @param key 32-byte cache key
 * @param value cached payload (`free` takes ownership)
 * @param size size of `value` in bytes
 * @param duration_ms TTL in milliseconds for global promotion (`0` = local-only)
 * @param free callback invoked when the entry is evicted
 */
void c4_prover_cache_set(prover_ctx_t* ctx, bytes32_t key, void* value, uint32_t size, uint64_t duration_ms, cache_free_cb free);

/**
 * Evicts expired or oversized entries from the global cache.
 *
 * Expired and invalidated entries are removed first. If the remaining entries still
 * exceed the size cap, the least recently used entries are evicted until the cache
 * is 10% below the cap, so a full cache does not run a cleanup on every insert.
 * Entries referenced by a running request (`use_counter > 0`) are never removed.
 *
 * @param now current time in milliseconds (same clock as `current_ms`)
 * @param extra_size reserve this many bytes before enforcing the size cap
 */
void c4_prover_cache_cleanup(uint64_t now, uint64_t extra_size);

/**
 * Sets the maximum total payload size of the global prover cache (default: 100 MB).
 *
 * A smaller value takes effect with the next insert or cleanup; nothing is evicted here.
 * Must be called from the event-loop thread, like all global cache functions.
 *
 * @param max_size size cap in bytes
 */
void c4_prover_cache_set_max_size(uint64_t max_size);

/**
 * Marks a global cache entry as invalid (immediate expiry).
 *
 * @param key 32-byte cache key to invalidate
 */
void c4_prover_cache_invalidate(bytes32_t key);

/**
 * Returns statistics for the global prover cache.
 *
 * @param entries number of entries in the global cache
 * @param size total bytes stored in cached payloads
 * @param max_size configured maximum cache size in bytes
 * @param capacity allocated slot capacity of the global array
 */
void c4_prover_cache_stats(uint64_t* entries, uint64_t* size, uint64_t* max_size, uint64_t* capacity);
#endif

/**
 * Clears chain-specific in-process prover caches.
 *
 * Each chain module may register a `RESET_CACHES` hook via CMake. Hooks
 * are invoked in registration order. Persistent storage is left untouched.
 */
void c4_reset_prover_caches(void);

/**
 * Monotonic millisecond clock for cache TTL and server timing.
 *
 * Uses libuv when `C4_PROVER_USE_UV_TIME` is defined, otherwise `current_unix_ms`.
 *
 * For durations and for in-memory caches within one process only (prover caches, request
 * timing, metrics, node selection): it is cheap to read (`uv_now` is cached per loop
 * iteration), but with libuv its epoch is arbitrary, so it must never be compared with a
 * timestamp from the chain or from storage. Those comparisons use the time of the request,
 * which its context reads once from the verifier's clock `c4_now_ms` (`plugin.h`, section
 * "Time and clocks"). It also deliberately ignores `c4_set_fixed_time` and `c4_set_clock`: a
 * fixed time would freeze cache TTLs and make every duration 0.
 *
 * @return milliseconds since an implementation-defined epoch (consistent within the process)
 */
uint64_t current_ms();

#ifdef PROVER_TRACE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct prover_trace_kv {
  char*                   key;
  char*                   value; // stringified
  struct prover_trace_kv* next;
} prover_trace_kv_t;

struct prover_trace_span {
  char*                     name;
  uint64_t                  start_ms;
  uint64_t                  duration_ms;
  prover_trace_kv_t*        tags;
  struct prover_trace_span* next;
};

static inline void prover_trace_start(prover_ctx_t* ctx, const char* name) {
  if (!ctx || !name) return;
  uint64_t start_ms = current_unix_ms();
  if (ctx->trace_open) {
    ctx->trace_open->duration_ms = start_ms - ctx->trace_open->start_ms;
    ctx->trace_open->next        = ctx->trace_spans;
    ctx->trace_spans             = ctx->trace_open;
    ctx->trace_open              = NULL;
  }
  struct prover_trace_span* s = (struct prover_trace_span*) safe_calloc(sizeof(struct prover_trace_span), 1);
  s->name                     = strdup(name);
  s->start_ms                 = start_ms;
  ctx->trace_open             = s;
}

static inline void prover_trace_add_str(prover_ctx_t* ctx, const char* key, const char* value) {
  if (!ctx || !ctx->trace_open || !key || !value) return;
  prover_trace_kv_t* kv = (prover_trace_kv_t*) safe_malloc(sizeof(prover_trace_kv_t));
  kv->key               = strdup(key);
  kv->value             = strdup(value);
  kv->next              = ctx->trace_open->tags;
  ctx->trace_open->tags = kv;
}

static inline void prover_trace_add_u64(prover_ctx_t* ctx, const char* key, uint64_t value) {
  if (!ctx || !ctx->trace_open || !key) return;
  char buf[32];
  sbprintf(buf, "%l", value);
  prover_trace_add_str(ctx, key, buf);
}

static inline void prover_trace_end(prover_ctx_t* ctx) {
  if (!ctx || !ctx->trace_open) return;
  ctx->trace_open->duration_ms = current_unix_ms() - ctx->trace_open->start_ms;
  ctx->trace_open->next        = ctx->trace_spans;
  ctx->trace_spans             = ctx->trace_open;
  ctx->trace_open              = NULL;
}

#define TRACE_START(ctx, name)      prover_trace_start((ctx), (name))
#define TRACE_ADD_UINT64(ctx, k, v) prover_trace_add_u64((ctx), (k), (v))
#define TRACE_ADD_STR(ctx, k, v)    prover_trace_add_str((ctx), (k), (v))
#define TRACE_END(ctx)              prover_trace_end((ctx))
#else
#define TRACE_START(ctx, name) \
  do {                         \
  } while (0)
#define TRACE_ADD_UINT64(ctx, k, v) \
  do {                              \
  } while (0)
#define TRACE_ADD_STR(ctx, k, v) \
  do {                           \
  } while (0)
#define TRACE_END(ctx) \
  do {                 \
  } while (0)
#endif

/**
 * Macro to request execution in a worker thread for CPU-intensive operations.
 *
 * This macro should be used before computationally expensive operations that would
 * block the libuv event loop. It sets the C4_PROVER_FLAG_UV_WORKER_REQUIRED flag
 * and returns C4_PENDING to signal that the operation should be retried in a worker thread.
 *
 * IMPORTANT: All required cache entries MUST be fetched using c4_prover_cache_get()
 * BEFORE calling this macro, as cache access from worker threads is restricted to
 * prevent race conditions.
 *
 * @param ctx the prover context
 * @param cleanup optional cleanup code to execute before returning
 *
 * Usage:
 *   // Fetch all needed cache data first
 *   merkle_tree_t* tree = c4_prover_cache_get(ctx, tree_key);
 *
 *   if (tree == NULL) {
 *     // Request worker thread for heavy computation
 *     REQUEST_WORKER_THREAD(ctx);
 *
 *     tree = build_merkle_tree(...);
 *   }
 *
 *   // Now safe to do CPU-intensive work...
 */
#define REQUEST_WORKER_THREAD_CATCH(ctx, cleanup)                                                         \
  {                                                                                                       \
    if (ctx->flags & C4_PROVER_FLAG_UV_SERVER_CTX && !(ctx->flags & C4_PROVER_FLAG_UV_WORKER_REQUIRED)) { \
      ctx->flags |= C4_PROVER_FLAG_UV_WORKER_REQUIRED;                                                    \
      cleanup;                                                                                            \
      return C4_PENDING;                                                                                  \
    }                                                                                                     \
  }

/**
 * Simplified version of REQUEST_WORKER_THREAD_CATCH without cleanup code.
 * @param ctx the prover context
 */
#define REQUEST_WORKER_THREAD(ctx) REQUEST_WORKER_THREAD_CATCH(ctx, );

#ifdef __cplusplus
}
#endif

#endif