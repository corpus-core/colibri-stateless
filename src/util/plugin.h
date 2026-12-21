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

#ifndef __PLUGIN_H__
#define __PLUGIN_H__

#ifdef __cplusplus
extern "C" {
#endif

#include "bytes.h"
#include "chains.h"

// : APIs

// :: Internal APIs

// ::: plugin.h
//
// Hooks a host or a build can replace, so the core needs no platform-specific code:
//
// - **Storage** (`storage_plugin_t`): where the verifier keeps its state between requests (sync
//   committees, client state, the PAP transaction cache and its pending list, the fork schedule,
//   the Arbitrum batch poster). File storage (`FILE_STORAGE`), in-memory storage
//   (`MEMORY_STORAGE`) or a backend the host registers with `c4_set_storage_config`.
// - **Parallel for** (`c4_set_parallel_for`): lets embedded targets spread expensive loops (e.g.
//   deserializing 512 BLS keys) over several cores.
// - **Clock** (`c4_set_clock`, `c4_set_fixed_time`): where the verifier's time comes from.
//
// ## Time and clocks
//
// Proofs and cached data carry timestamps: the `timestamp` of a block, the time a cache or a
// fork schedule was fetched, the time a pending transaction was sent. The verifier compares them
// with "now". To make that deterministic, every request has exactly **one** "now", read once when
// its context is created, and every comparison of that request uses it, across all `C4_PENDING`
// rounds. A request that takes long (a busy prover, a large `eth_getLogs`) is therefore checked
// against the time it started, and replaying the same input at the same time gives the same data
// requests, the same result and the same stored bytes.
//
// ### Who reads which clock
//
// | Clock | Read by | When | Used for |
// |-------|---------|------|----------|
// | `c4_now_ms()` | `c4_rpc_ctx_create`, `c4_verify_init` | once per context, when it is created | the context's `now_ms`; nothing else in the verifier or the host API reads it |
// | `c4_rpc_ctx_t.now_ms` | the host API (`colibri_common.c`) | every comparison of the request | the fork-schedule cache (24h TTL, fetch time, check of the stored blob), the batch poster's age in a prover request (`c4_append_prover_request_props`); forwarded to the verifier the request starts |
// | `verify_ctx_t.now_ms` (`c4_verify_now_ms`) | the verifier and the chain modules | every comparison of the verification | the `"latest"` freshness bound (`max_latest_age`), the PAP transaction cache's age and its pending list, the batch poster's timestamp when a proof is accepted |
// | `current_ms()` (`prover.h`) | the prover and the server | any time | durations and in-memory caches of one process: prover cache TTLs, request timing, metrics, traces, node selection. Cheap (`uv_now` with libuv), but with an arbitrary epoch, and it ignores a fixed time (which would freeze the caches and make every duration 0) |
// | `current_unix_ms()` (`common.h`) | `c4_now_ms`, `current_ms`, server statistics | any time | the raw system clock behind the others |
//
// ### Where `c4_now_ms` takes the time from
//
// 1. a time fixed with `c4_set_fixed_time` (tests and replays; process-wide, logged as a warning),
// 2. else the host's clock set with `c4_set_clock` (devices without a real-time clock, sandboxes,
//    a network time the host trusts more than the device's),
// 3. else the system clock (`current_unix_ms`).
//
// A host gives a single request its own time with `c4_rpc_set_now_ms` / `c4_verify_set_now_ms`
// (`colibri.h`), without touching the process-wide clock, so requests replayed at different
// times can run side by side.
//
// ### Rules
//
// - Verifier code and chain modules never read a clock (`time(NULL)`, `current_unix_ms`,
//   `current_ms`, `gettimeofday`, `clock_gettime`, nor `c4_now_ms`): they take
//   `c4_verify_now_ms(ctx)`. The host API takes the request's `ctx->now_ms`.
// - A function that compares with the time but has no context takes it as a parameter (the PAP
//   cache, the fork-schedule cache, `c4_append_prover_request_props`) instead of reading a
//   clock, so it can be tested at any instant.
// - A nested context (a sub-proof verified inside a verification) takes the outer context's time.
// - A stored timestamp may lie after "now" (written under another clock, before a replay at a
//   time in the past, or after a clock correction). It counts as fresh: never subtract it from
//   "now" without checking which one is larger.
// - A bound relative to "now" fails closed when "now" is before `C4_CLOCK_MIN_PLAUSIBLE_S`: a
//   clock that was never set must not turn the `"latest"` check into one that accepts every block.
// - The prover and the server use `current_ms` for durations and their own in-memory caches,
//   and never compare it with a timestamp from the chain or from storage.
//
// `test_pap_pending_clock` checks the verifier and host API sources for direct clock reads.

// The earliest plausible time of the verifier's clock (2020-01-01, Unix seconds). A "now"
// before it comes from a clock that was never set (an embedded device without a real-time
// clock counting from 1970): a freshness bound relative to it fails closed.
#define C4_CLOCK_MIN_PLAUSIBLE_S 1577836800ull

#ifdef FILE_STORAGE
extern char* state_data_dir;
#endif

/**
 * A storage backend: a key-value store for the state the verifier keeps between requests.
 *
 * Keys are safe basenames (`c4_storage_name_is_safe`), e.g. `states_<chain_id>`,
 * `tx_cache_<chain_id>`, `tx_pending_<chain_id>` or `batch_poster_<chain_id>`.
 */
typedef struct {
  bool (*get)(char* key, buffer_t* buffer); // appends the value stored under `key` to `buffer`; returns false if there is none
  void (*set)(char* key, bytes_t value);    // stores a copy of `value` under `key`
  void (*del)(char* key);                   // deletes the value stored under `key`
  uint32_t max_sync_states;                 // how many sync committee states to keep per chain
} storage_plugin_t;

/**
 * Fills `plugin` with the active storage backend (file, memory, or host-registered).
 *
 * @param plugin output plugin struct (must not be NULL)
 */
void    c4_get_storage_config(storage_plugin_t* plugin);

/**
 * Registers the storage backend used by `c4_get_client_state` and retry-delay persistence.
 *
 * @param plugin plugin vtable copied into global config (must remain valid for process lifetime)
 */
void    c4_set_storage_config(storage_plugin_t* plugin);

/**
 * Loads the persisted client sync snapshot for a chain (`states_<chain_id>` key).
 *
 * @param chain_id target chain
 * @return snapshot bytes, or `NULL_BYTES` if missing or storage unavailable
 */
bytes_t c4_get_client_state(chain_id_t chain_id);

/**
 * Loads the cached batch poster for one chain (`batch_poster_<chain_id>`).
 *
 * The record is 20 address bytes, an 8-byte big-endian Unix timestamp in
 * milliseconds (the verification's `now_ms` when the proof was accepted) and an 8-byte
 * big-endian L1 block number. The API does not check the age. Callers that
 * send the address compare the timestamp with their request's `now_ms`
 * (`c4_append_prover_request_props`).
 *
 * @param chain_id chain the poster belongs to
 * @param address receives the 20-byte address (must not be NULL)
 * @param timestamp receives the Unix timestamp in milliseconds (must not be NULL)
 * @param block_number receives the L1 block number (must not be NULL)
 * @return true when a 36-byte record was stored
 */
bool c4_get_cached_batch_poster(chain_id_t chain_id, uint8_t address[20], uint64_t* timestamp, uint64_t* block_number);

/**
 * Stores the batch poster for one chain under `batch_poster_<chain_id>`.
 *
 * Same record layout as `c4_get_cached_batch_poster`. A missing storage
 * backend drops the write.
 *
 * @param chain_id chain the poster belongs to
 * @param address 20-byte address (must not be NULL)
 * @param timestamp Unix timestamp in milliseconds
 * @param block_number L1 block number of the proof
 */
void c4_set_cached_batch_poster(chain_id_t chain_id, const uint8_t address[20], uint64_t timestamp, uint64_t block_number);

/**
 * Returns whether `name` is a safe basename for file-backed storage.
 *
 * Rejects `NULL`, empty strings, `.`, `..`, and any name containing `/` or `\`.
 * This blocks POSIX path traversal out of `C4_STATES_DIR`; it is not a full
 * allowlist and does not canonicalize Windows drive letters or trailing dots.
 *
 * @param name storage key to check
 * @return true if the name contains no path separators and is not `.` or `..`
 */
bool c4_storage_name_is_safe(const char* name);

#ifdef FILE_STORAGE
/**
 * Fills the given plugin with the file-based storage implementation.
 * Use this when file storage is preferred over the build default (e.g. CLI tools
 * for persistent sync committee state).
 *
 * @param plugin output plugin struct to fill
 */
void c4_get_file_storage_plugin(storage_plugin_t* plugin);
#endif

/**
 * Optional parallel-for hook.
 *
 * This allows embedded targets to parallelize expensive per-item loops (e.g. deserializing 512 BLS pubkeys)
 * without adding platform-specific dependencies to colibri-stateless.
 *
 * The implementation must execute `body(i, ctx)` for all i in [begin, end) and return only after completion.
 * Implementations may execute the work serially.
 *
 * @param i current loop index
 * @param ctx user context pointer
 */
typedef void (*c4_parallel_for_body_fn)(int i, void* ctx);

/**
 * Parallel-for executor.
 *
 * @param begin inclusive begin index
 * @param end exclusive end index
 * @param body loop body callback
 * @param ctx user context pointer passed to body
 */
typedef void (*c4_parallel_for_fn)(int begin, int end, c4_parallel_for_body_fn body, void* ctx);

/**
 * Registers a parallel-for implementation. Pass NULL to disable.
 *
 * @param fn parallel-for implementation or NULL
 */
void c4_set_parallel_for(c4_parallel_for_fn fn);

/**
 * Returns the registered parallel-for implementation, or NULL if none is registered.
 *
 * @return parallel-for implementation or NULL
 */
c4_parallel_for_fn c4_get_parallel_for(void);

/**
 * A clock the host provides instead of the system clock.
 *
 * @param user_data the pointer given to `c4_set_clock`
 * @return the current Unix time in milliseconds
 */
typedef uint64_t (*c4_clock_fn)(void* user_data);

/**
 * Replaces the system clock with a clock of the host's (`clock`, called with `user_data`);
 * NULL (the default) goes back to the system clock.
 *
 * `c4_now_ms` reads it once per context, when the context is created (`c4_rpc_ctx_create`,
 * `c4_verify_init`); that time is then used for every wall-clock comparison of the context: the
 * age of the PAP transaction cache and of its pending list (`pap_tx_cache.c`,
 * `verify_pap_tx.c`), the fork-schedule cache's TTL and fetch time (`fork_schedule_cache.c`,
 * `colibri_common.c`), the Arbitrum batch poster's age (`state.c`, `arb_verify.c`), and the
 * `"latest"` bound of `c4_rpc_set_max_latest_age` / `c4_verify_set_max_latest_age`. A host whose
 * time comes from elsewhere (an embedded device without a real-time clock, a sandbox) provides
 * it here. A time fixed with `c4_set_fixed_time` takes precedence.
 *
 * It is process-wide and not synchronized (the function and `user_data` are two separate
 * writes): set it once, before contexts are created. `clock` is called from the thread that
 * creates a context, so with contexts on several threads it must be thread-safe.
 *
 * @param clock the host's clock, or NULL for the system clock
 * @param user_data passed to `clock` on each call
 */
void c4_set_clock(c4_clock_fn clock, void* user_data);

/**
 * Fixes the wall clock the verifier reads, in Unix seconds; 0 (the default) uses the clock set
 * with `c4_set_clock`, or the system clock.
 *
 * Earlier, the verifier read the wall clock only for the age of the PAP transaction cache and
 * of its pending list (`pap_tx_cache.c`, `verify_pap_tx.c`); every read `c4_set_clock` lists now
 * follows it, through the `now_ms` of each context created while it is set. A host that replays
 * recorded traffic, or a test, sets it to the instant the traffic was recorded, so the same
 * input gives the same data requests and the same stored bytes.
 *
 * It is process-wide and meant for tests and replays: a fixed time in the past lets the
 * `"latest"` check accept blocks older than the maximum age and keeps cache TTLs from expiring,
 * so a non-zero value is logged as a warning. The value is read atomically; a context keeps the
 * time it was created with, so changing it does not affect contexts that already run. To give a
 * single request its own time, use `c4_rpc_set_now_ms` / `c4_verify_set_now_ms` (`colibri.h`).
 *
 * @param unix_seconds the fixed time, or 0 for the system clock
 */
void c4_set_fixed_time(uint64_t unix_seconds);

/**
 * Returns the current Unix time in milliseconds: the time fixed by `c4_set_fixed_time`, else
 * the clock set with `c4_set_clock`, else the system clock. The only wall clock the verifier
 * and the host API read, and only once per context: `c4_rpc_ctx_create` and `c4_verify_init`
 * store it as the context's `now_ms`.
 *
 * Every time that is compared with a timestamp from the chain or from storage (cache ages, TTLs
 * of stored data, freshness bounds) comes from that `now_ms` (`c4_verify_now_ms` in the
 * verifier), so a fixed or host clock applies and one request sees one instant. For durations
 * and in-memory caches within one process (prover, server, traces) use `current_ms`
 * (`prover.h`) instead: cheaper, and not frozen by a fixed time.
 *
 * @return Unix time in milliseconds
 */
uint64_t c4_now_ms(void);

/**
 * Returns the current Unix time in seconds: the time fixed by `c4_set_fixed_time`, or the
 * system clock (`c4_now_ms() / 1000`, so a clock set with `c4_set_clock` counts too).
 *
 * @return Unix time in seconds
 */
uint64_t c4_now_unix_s(void);

#ifdef __cplusplus
}
#endif

#endif