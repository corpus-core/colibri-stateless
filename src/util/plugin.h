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

#ifdef FILE_STORAGE
extern char* state_data_dir;
#endif
// storage plugin

typedef struct {
  bool (*get)(char* key, buffer_t* buffer);
  void (*set)(char* key, bytes_t value);
  void (*del)(char* key);
  uint32_t max_sync_states;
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
 * milliseconds (`current_unix_ms` when the proof was accepted) and an 8-byte
 * big-endian L1 block number. The API does not check the age. Callers that
 * send the address compare the timestamp with `current_unix_ms`.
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
 * Every wall-clock read of the verifier and the host API goes through `c4_now_ms`: the age of
 * the PAP transaction cache and of its pending list (`pap_tx_cache.c`, `verify_pap_tx.c`), the
 * fork-schedule cache's TTL and fetch time (`fork_schedule_cache.c`, `colibri_common.c`), the
 * Arbitrum batch poster's age (`state.c`, `arb_verify.c`), and the bound
 * `c4_rpc_set_max_latest_age` / `c4_verify_set_max_latest_age` compute. A host whose time
 * comes from elsewhere (an embedded device without a real-time clock, a sandbox) provides it
 * here. A time fixed with `c4_set_fixed_time` takes precedence. It is process-wide: set it
 * before contexts run.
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
 * follows it. A host that replays recorded traffic, or a test, sets it to the instant the
 * traffic was recorded, so the same input gives the same data requests and the same stored
 * bytes. It is process-wide: set it before a context runs, not while one does.
 *
 * @param unix_seconds the fixed time, or 0 for the system clock
 */
void c4_set_fixed_time(uint64_t unix_seconds);

/**
 * Returns the current Unix time in milliseconds: the time fixed by `c4_set_fixed_time`, else
 * the clock set with `c4_set_clock`, else the system clock. The only wall clock the verifier
 * and the host API read.
 *
 * Use it for every time that is compared with a timestamp from the chain or from storage
 * (cache ages, TTLs of stored data, freshness bounds), so a fixed or host clock applies. For
 * durations and in-memory caches within one process (prover, server, traces) use
 * `current_ms` (`prover.h`) instead: cheaper, and not frozen by a fixed time.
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