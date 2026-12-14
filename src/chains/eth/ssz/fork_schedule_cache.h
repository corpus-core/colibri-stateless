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

#ifndef fork_schedule_cache_h__
#define fork_schedule_cache_h__

#ifdef __cplusplus
extern "C" {
#endif

#include "bytes.h"
#include "chains.h"
#include <stdbool.h>
#include <stdint.h>

/**
 * Overlay store for Beacon-API `/eth/v1/config/fork_schedule` responses.
 *
 * The built-in per-chain `fork_epochs` arrays in [`chain_spec.c`](chain_spec.c)
 * are compiled into the binary and only change with a release. This cache
 * keeps a parallel per-chain overlay (RAM + storage via `storage_plugin_t`)
 * that newer releases can refresh from a Beacon node. Lookups in
 * `c4_chain_fork_id`, `c4_chain_schedules_fork` and `fork_activation_epoch`
 * consult the overlay first, so a client that has never been updated still
 * observes the correct fork once the Beacon node reports it.
 *
 * All helpers are prefixed with `c4_fork_schedule_cache_*`. The module is
 * intentionally lock-free on the READ side: pointers are published with a
 * single store after the new table is fully initialised, and replaced
 * tables are leaked rather than freed in production so a concurrent
 * reader can safely continue to walk its local copy of the pointer.
 *
 * **Writer-side concurrency is the caller's responsibility.** Two writers
 * racing against each other — e.g. two concurrent
 * `c4_fork_schedule_cache_apply_beacon_response` calls for the same
 * chain, or two different chain ids landing in the same free slot while
 * `obtain_slot` scans — are NOT serialised by this module. The HTTP
 * server guarantees this by running all phase-machine transitions on a
 * single libuv event loop; standalone library callers that spawn threads
 * must provide equivalent serialisation around the cache write path.
 *
 * `c4_fork_schedule_cache_reset` frees every published array; it is
 * safe to call from the global `c4_reset_caches` hook as long as no
 * verifier / prover request is in flight (see its own doc block for the
 * use-after-free constraint).
 *
 * Storage key: `forksched_<chain_id>` (fixed-size blob, see
 * [`fork_schedule_cache.c`](fork_schedule_cache.c) for the layout).
 */

/** Time-to-live for a RAM entry before a background refresh is scheduled. */
#define C4_FORK_SCHEDULE_MAX_AGE_MS (24ULL * 60ULL * 60ULL * 1000ULL)

/**
 * Negative-cache window after a failed Beacon fetch. Without this guard
 * every subsequent `c4_rpc_execute` call would immediately re-issue the
 * Beacon request (`is_fresh` stays false → `try_begin_fetch` succeeds →
 * fetch → fails → ...), amplifying a single garbage endpoint into a
 * per-request DoS. See `c4_fork_schedule_cache_mark_unavailable`.
 */
#define C4_FORK_SCHEDULE_NEGATIVE_TTL_MS (60ULL * 1000ULL)

/**
 * Suggested upstream `data_request_t.ttl` (seconds) for an in-flight
 * fork-schedule request. Deliberately much shorter than the RAM-cache
 * TTL (`C4_FORK_SCHEDULE_MAX_AGE_MS`, 24h) because the request is only
 * emitted when the local overlay has expired — so an upstream proxy /
 * cluster can serve the same payload to concurrent clients within this
 * window without us pinning a stale response for a full day.
 */
#define C4_FORK_SCHEDULE_UPSTREAM_TTL_SEC (15U * 60U)

/**
 * Relative Beacon-API path for the fork schedule endpoint. Exposed in
 * the public header so the RPC phase machine in
 * `src/api/colibri_common.c` can recognise an in-flight fork-schedule
 * request by matching its `url` without duplicating the string literal.
 */
#define C4_FORK_SCHEDULE_BEACON_PATH "eth/v1/config/fork_schedule"

/**
 * Upper bound on the Beacon-API body we are willing to parse. The real
 * `/eth/v1/config/fork_schedule` response is measured in hundreds of
 * bytes; anything larger is either a hostile endpoint or a routing
 * mistake. Rejecting early avoids `uint32_t` overflow in the scratch
 * allocation.
 */
#define C4_FORK_SCHEDULE_MAX_BODY_BYTES (64ULL * 1024ULL)

/**
 * Returns the overlay `fork_epochs` array for `chain_id`, or NULL if no
 * overlay was published.
 *
 * The returned pointer is `FORKS_END`-terminated and shares the ABI of
 * `chain_spec_t.fork_epochs`. Callers must copy the pointer into a local
 * variable once and walk that copy, so a concurrent publish cannot swap the
 * array mid-scan.
 *
 * @param chain_id consensus chain to look up
 * @return pointer to the overlay array, or NULL
 */
const uint64_t* c4_fork_schedule_cache_overlay(chain_id_t chain_id);

/**
 * Returns `true` when the RAM overlay for `chain_id` exists and was
 * published less than `C4_FORK_SCHEDULE_MAX_AGE_MS` before `now_ms`.
 *
 * @param chain_id consensus chain to look up
 * @param now_ms current wall-clock time in milliseconds
 * @return `true` when a fresh entry exists
 */
bool c4_fork_schedule_cache_is_fresh(chain_id_t chain_id, uint64_t now_ms);

/**
 * Attempts to populate the RAM overlay for `chain_id` from persistent
 * storage. Returns `true` if a well-formed blob was found, `false` when
 * the storage entry is missing or malformed (in that case the overlay
 * stays unchanged).
 *
 * When the stored blob reports a fork id beyond `C4_FORK_MAX`, a
 * `log_warn` is emitted exactly once per publish.
 *
 * @param chain_id consensus chain to load
 * @return `true` if storage held a valid entry
 */
bool c4_fork_schedule_cache_load_from_storage(chain_id_t chain_id);

/**
 * Parses a Beacon-API `/eth/v1/config/fork_schedule` response, publishes
 * the resulting overlay for `chain_id` and persists it via the storage
 * plugin. Emits `log_warn` when the Beacon node reports forks the local
 * build does not know about.
 *
 * @param chain_id consensus chain the response belongs to
 * @param response raw Beacon-API JSON body
 * @return `true` on successful publish, `false` when the body could not
 *         be parsed (in that case the overlay stays unchanged)
 */
bool c4_fork_schedule_cache_apply_beacon_response(chain_id_t chain_id, bytes_t response);

/**
 * Attempts to claim the single-slot "fetch in progress" flag for
 * `chain_id`. Only the caller that observes a `false` → `true`
 * transition is responsible for issuing a Beacon-API request; every other
 * caller must proceed with the data it already has.
 *
 * The flag is a plain `int` without atomics; two callers can lose the
 * race and both start a fetch. That is acceptable because the publish
 * step is idempotent.
 *
 * @param chain_id consensus chain to claim
 * @return `true` if the caller claimed the slot
 */
bool c4_fork_schedule_cache_try_begin_fetch(chain_id_t chain_id);

/**
 * Releases a previously claimed fetch slot for `chain_id`. Safe to call
 * even when the slot was not claimed by this caller.
 *
 * @param chain_id consensus chain to release
 */
void c4_fork_schedule_cache_end_fetch(chain_id_t chain_id);

/**
 * Suppresses further Beacon fetches for `chain_id` for the next
 * `C4_FORK_SCHEDULE_NEGATIVE_TTL_MS` after a failed attempt (bad body,
 * HTTP error, no URL configured). The RPC path will fall back to the
 * built-in `fork_epochs` table for that window instead of hammering the
 * broken endpoint on every call.
 *
 * @param chain_id consensus chain to back off on
 * @param now_ms current wall-clock time in milliseconds
 */
void c4_fork_schedule_cache_mark_unavailable(chain_id_t chain_id, uint64_t now_ms);

/**
 * Releases every overlay entry and every "fetch in progress" flag.
 *
 * The deliberate "leak on publish" design (see module comment) exists
 * precisely so a concurrent reader can keep walking an overlay array
 * that was just replaced. `reset` violates that invariant by freeing
 * every published pointer, so calling it while any thread may still be
 * inside `c4_chain_fork_id` / `c4_chain_schedules_fork` is a
 * use-after-free.
 *
 * Call sites: the per-module cache-clear hook wired into
 * `c4_eth_reset_caches`, plus unit-test tear-down. Both the public
 * `c4_reset_caches` entry point and the test harness must ensure no
 * verifier / prover request is in flight when they call it.
 */
void c4_fork_schedule_cache_reset(void);

#ifdef __cplusplus
}
#endif

#endif
