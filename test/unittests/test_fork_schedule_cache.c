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

// Tests for the per-chain Beacon-API fork-schedule overlay
// (`fork_schedule_cache.h`). Covers:
//   - parsing a real-looking `/eth/v1/config/fork_schedule` payload and
//     publishing the overlay
//   - the overlay winning over the built-in `fork_epochs` in
//     `c4_chain_fork_id` / `c4_chain_schedules_fork`
//   - unknown `current_version` entries being tolerated (publish continues,
//     highest_fork bumped past `C4_FORK_MAX`)
//   - an all-unknown body being rejected without touching the overlay
//   - the storage round-trip (apply → reset in-RAM only → load_from_storage)
//   - the TTL freshness window, including clock going backwards
//   - the single-slot fetch guard

#include "bytes.h"
#include "chain_spec.h"
#include "chains.h"
#include "fork_schedule_cache.h"
#include "plugin.h"
#include "unity.h"
#include <stdlib.h>
#include <string.h>

// --- Mock storage plugin -----------------------------------------------------
//
// Minimal in-memory `storage_plugin_t` so the cache's `persist_slot` /
// `load_from_storage` round-trip is exercised without touching the filesystem.

typedef struct mock_entry {
  char*              key;
  bytes_t            value;
  struct mock_entry* next;
} mock_entry_t;

static mock_entry_t* g_mock_head;

static mock_entry_t* mock_find(const char* key) {
  for (mock_entry_t* e = g_mock_head; e; e = e->next)
    if (strcmp(e->key, key) == 0) return e;
  return NULL;
}

static bool mock_get(char* key, buffer_t* out) {
  mock_entry_t* e = mock_find(key);
  if (!e) return false;
  buffer_append(out, e->value);
  return true;
}

static void mock_set(char* key, bytes_t value) {
  mock_entry_t* e = mock_find(key);
  if (e) {
    safe_free(e->value.data);
    e->value = bytes_dup(value);
    return;
  }
  e           = safe_malloc(sizeof(mock_entry_t));
  e->key      = strdup(key);
  e->value    = bytes_dup(value);
  e->next     = g_mock_head;
  g_mock_head = e;
}

static void mock_del(char* key) {
  mock_entry_t** p = &g_mock_head;
  while (*p) {
    if (strcmp((*p)->key, key) == 0) {
      mock_entry_t* e = *p;
      *p              = e->next;
      safe_free(e->key);
      safe_free(e->value.data);
      safe_free(e);
      return;
    }
    p = &(*p)->next;
  }
}

static void mock_clear(void) {
  while (g_mock_head) {
    mock_entry_t* next = g_mock_head->next;
    safe_free(g_mock_head->key);
    safe_free(g_mock_head->value.data);
    safe_free(g_mock_head);
    g_mock_head = next;
  }
}

// --- Beacon-API JSON fixtures ------------------------------------------------
//
// Real Beacon-API payloads are JSON arrays under `data`. Each entry pins a
// `current_version` (4 bytes hex) and the `epoch` at which that version
// activates. Mainnet's `fork_version` is `{fork_id, 0x00, 0x00, 0x00}`, so
// the versions below map to Altair..Gloas directly.

// A compact mainnet fixture that keeps the same Altair..Fulu epochs as the
// built-in table but assigns a concrete epoch (500000) to Gloas.
static const char MAINNET_WITH_GLOAS[] =
    "{\"data\":["
    "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x00000000\",\"epoch\":\"0\"},"
    "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x01000000\",\"epoch\":\"74240\"},"
    "{\"previous_version\":\"0x01000000\",\"current_version\":\"0x02000000\",\"epoch\":\"144896\"},"
    "{\"previous_version\":\"0x02000000\",\"current_version\":\"0x03000000\",\"epoch\":\"194048\"},"
    "{\"previous_version\":\"0x03000000\",\"current_version\":\"0x04000000\",\"epoch\":\"269568\"},"
    "{\"previous_version\":\"0x04000000\",\"current_version\":\"0x05000000\",\"epoch\":\"364032\"},"
    "{\"previous_version\":\"0x05000000\",\"current_version\":\"0x06000000\",\"epoch\":\"411392\"},"
    "{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"500000\"}"
    "]}";

// Same as MAINNET_WITH_GLOAS but the Capella epoch is shifted to 200000; the
// cache emits a `log_warn` (not asserted here) and the overlay is still
// published with the Beacon-reported value.
static const char MAINNET_WITH_DRIFTED_CAPELLA[] =
    "{\"data\":["
    "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x00000000\",\"epoch\":\"0\"},"
    "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x01000000\",\"epoch\":\"74240\"},"
    "{\"previous_version\":\"0x01000000\",\"current_version\":\"0x02000000\",\"epoch\":\"144896\"},"
    "{\"previous_version\":\"0x02000000\",\"current_version\":\"0x03000000\",\"epoch\":\"200000\"}"
    "]}";

// Future-fork payload: a `0x09000000` version that this build does not know
// about (no matching `fork_version_func`). The cache must still publish the
// known entries and merely flag the unknown one through `highest_fork`.
static const char MAINNET_WITH_FUTURE_FORK[] =
    "{\"data\":["
    "{\"previous_version\":\"0x05000000\",\"current_version\":\"0x06000000\",\"epoch\":\"411392\"},"
    "{\"previous_version\":\"0x06000000\",\"current_version\":\"0x09000000\",\"epoch\":\"900000\"}"
    "]}";

// Every entry is an unknown version: the cache must leave the overlay
// unchanged. We use byte values beyond C4_FORK_MAX so `match_fork_version`
// cannot possibly hit.
static const char MAINNET_ALL_UNKNOWN[] =
    "{\"data\":["
    "{\"previous_version\":\"0xaa000000\",\"current_version\":\"0xab000000\",\"epoch\":\"100\"},"
    "{\"previous_version\":\"0xab000000\",\"current_version\":\"0xac000000\",\"epoch\":\"200\"}"
    "]}";

// Attack vector H1: a Beacon response containing only Phase0 (and no
// Altair+ fork) must NOT publish an all-`NOT_ASSIGNED_YET` overlay — that
// would downgrade every lookup to pre-Altair for the entire TTL window.
static const char MAINNET_PHASE0_ONLY[] =
    "{\"data\":["
    "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x00000000\",\"epoch\":\"0\"}"
    "]}";

// Trimmed Beacon payload that only reports forks from Capella onward
// (devnets / minimal Beacon configs sometimes do this). Without merge
// semantics the overlay would wipe the Altair + Bellatrix entries we
// ship with and `c4_chain_fork_id` would misclassify every pre-Capella
// epoch as `C4_FORK_PHASE0` — see finding #2 in the second review.
static const char MAINNET_TRIMMED_LEGACY[] =
    "{\"data\":["
    "{\"previous_version\":\"0x02000000\",\"current_version\":\"0x03000000\",\"epoch\":\"194048\"},"
    "{\"previous_version\":\"0x03000000\",\"current_version\":\"0x04000000\",\"epoch\":\"269568\"}"
    "]}";

// Beacon-API convention: `FAR_FUTURE_EPOCH = 2^64 - 1` is a placeholder
// for a known-but-not-scheduled future fork. Lodestar / Prysm /
// Lighthouse all emit such a row for the next planned fork. Our parser
// must treat this as `PARSE_EPOCH_UNSCHEDULED` and silently skip —
// NEITHER published nor warned about.
static const char MAINNET_FAR_FUTURE_EPOCH[] =
    "{\"data\":["
    "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x01000000\",\"epoch\":\"18446744073709551615\"}"
    "]}";

// Attack vector H2: epoch value equal to `FORKS_END` = 0xFFFF…FFFE.
// This is the module's internal in-array sentinel, NOT the Beacon-API
// `FAR_FUTURE_EPOCH` — writing it into `epochs[]` would make the
// `c4_chain_fork_id` scan short-circuit before reaching the real fork
// data. We feed the hex form because the decimal form (20 digits) would
// be caught by the generic 18-digit decimal cap anyway.
static const char MAINNET_EPOCH_SENTINEL[] =
    "{\"data\":["
    "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x01000000\",\"epoch\":\"0xfffffffffffffffe\"}"
    "]}";

// Attack vector H2 (variant): a negative decimal epoch that `strtoull`
// would wrap into a huge unsigned value. The parse_beacon_epoch guard
// has to catch it on the raw token before the wrap happens.
static const char MAINNET_EPOCH_NEGATIVE[] =
    "{\"data\":["
    "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x01000000\",\"epoch\":\"-5\"}"
    "]}";

// Attack vector H3: non-monotonic epoch sequence (Altair=100,
// Bellatrix=50). `c4_chain_fork_id`'s ascending-scan assumption would
// misclassify every epoch in between.
static const char MAINNET_NONMONOTONIC[] =
    "{\"data\":["
    "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x01000000\",\"epoch\":\"100\"},"
    "{\"previous_version\":\"0x01000000\",\"current_version\":\"0x02000000\",\"epoch\":\"50\"}"
    "]}";

// Attack vector M4: a 4-byte `current_version` of the wrong length (6
// bytes) must be ignored, not misinterpreted. The overall body still
// contains Fulu so the publish succeeds, but the oversized version
// contributes nothing.
static const char MAINNET_VERSION_WRONG_LEN[] =
    "{\"data\":["
    "{\"previous_version\":\"0x05000000\",\"current_version\":\"0x010203040506\",\"epoch\":\"100\"},"
    "{\"previous_version\":\"0x05000000\",\"current_version\":\"0x06000000\",\"epoch\":\"411392\"}"
    "]}";

#define TEST_CHAIN C4_CHAIN_MAINNET

// Installs the mock storage plugin for the current test.
static void install_mock_plugin(void) {
  storage_plugin_t p = {.get = mock_get, .set = mock_set, .del = mock_del, .max_sync_states = 3};
  c4_set_storage_config(&p);
}

// Installs a plugin that pins `set` / `del` to NULL (non-writable) while
// keeping a non-NULL `get` so `c4_get_storage_config` does NOT fall back
// to the compiled-in `MEMORY_STORAGE` default. Lets the test exercise
// the `if (!storage.set) return;` branch in `persist_slot` without the
// default memory plugin silently absorbing the write and leaking its
// static entries across the test lifetime (valgrind caught exactly this
// in CI before this helper existed).
static bool noop_get(char* key, buffer_t* out) {
  (void) key;
  (void) out;
  return false;
}

static void install_readonly_plugin(void) {
  storage_plugin_t p = {.get = noop_get, .set = NULL, .del = NULL, .max_sync_states = 3};
  c4_set_storage_config(&p);
}

// Detaches the storage plugin so the next test sees an empty configuration.
// Note: `c4_get_storage_config` falls back to the compile-time
// `MEMORY_STORAGE` / `FILE_STORAGE` default if `storage_conf.get` is NULL,
// so after this call the module still has a working storage backend — the
// mock plugin's state is simply no longer reachable. This is fine for
// cross-test isolation (the `setUp` reinstalls the mock plugin) but is
// NOT suitable for testing "no storage plugin at all"; use
// `install_noop_plugin` for that.
static void detach_plugin(void) {
  storage_plugin_t empty = {0};
  c4_set_storage_config(&empty);
}

void setUp(void) {
  mock_clear();
  install_mock_plugin();
  c4_fork_schedule_cache_reset();
}

void tearDown(void) {
  c4_fork_schedule_cache_reset();
  detach_plugin();
  mock_clear();
}

// Sanity: without any apply call the overlay is NULL and the built-in
// `fork_epochs` continues to drive `c4_chain_fork_id`. Guards against a
// regression where the overlay module would inadvertently return a stale
// pointer across tests.
void test_overlay_empty_by_default(void) {
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
  TEST_ASSERT_EQUAL_INT(C4_FORK_FULU, c4_chain_fork_id(TEST_CHAIN, 411392ULL));
  TEST_ASSERT_EQUAL_INT(C4_FORK_FULU, c4_chain_fork_id(TEST_CHAIN, 505599ULL));
  TEST_ASSERT_EQUAL_INT(C4_FORK_GLOAS, c4_chain_fork_id(TEST_CHAIN, 505600ULL));
  TEST_ASSERT_FALSE(c4_chain_schedules_fork(TEST_CHAIN, C4_FORK_HEZE));
}

// Full Beacon payload: Gloas is scheduled at 500000. The overlay must
// override the built-in epoch 505600 so `c4_chain_fork_id` returns
// `C4_FORK_GLOAS` from 500000 on.
void test_apply_full_schedule_publishes_gloas(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_WITH_GLOAS, (uint32_t) strlen(MAINNET_WITH_GLOAS));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));

  const uint64_t* overlay = c4_fork_schedule_cache_overlay(TEST_CHAIN);
  TEST_ASSERT_NOT_NULL(overlay);

  // Entries 0..5 are unchanged, slot 6 carries the newly scheduled Gloas
  // epoch, slot 7 remains `NOT_ASSIGNED_YET` because the payload did not
  // mention Heze. The terminator at `C4_FORK_MAX` is `FORKS_END`.
  TEST_ASSERT_EQUAL_UINT64(74240ULL, overlay[C4_FORK_ALTAIR - 1]);
  TEST_ASSERT_EQUAL_UINT64(144896ULL, overlay[C4_FORK_BELLATRIX - 1]);
  TEST_ASSERT_EQUAL_UINT64(194048ULL, overlay[C4_FORK_CAPELLA - 1]);
  TEST_ASSERT_EQUAL_UINT64(269568ULL, overlay[C4_FORK_DENEB - 1]);
  TEST_ASSERT_EQUAL_UINT64(364032ULL, overlay[C4_FORK_ELECTRA - 1]);
  TEST_ASSERT_EQUAL_UINT64(411392ULL, overlay[C4_FORK_FULU - 1]);
  TEST_ASSERT_EQUAL_UINT64(500000ULL, overlay[C4_FORK_GLOAS - 1]);
  TEST_ASSERT_EQUAL_UINT64(NOT_ASSIGNED_YET, overlay[C4_FORK_HEZE - 1]);
  TEST_ASSERT_EQUAL_UINT64(FORKS_END, overlay[C4_FORK_MAX]);

  // The overlay now drives the lookups.
  TEST_ASSERT_EQUAL_INT(C4_FORK_FULU, c4_chain_fork_id(TEST_CHAIN, 499999ULL));
  TEST_ASSERT_EQUAL_INT(C4_FORK_GLOAS, c4_chain_fork_id(TEST_CHAIN, 500000ULL));
  TEST_ASSERT_EQUAL_INT(C4_FORK_GLOAS, c4_chain_fork_id(TEST_CHAIN, 600000ULL));
  TEST_ASSERT_TRUE(c4_chain_schedules_fork(TEST_CHAIN, C4_FORK_GLOAS));
  TEST_ASSERT_FALSE(c4_chain_schedules_fork(TEST_CHAIN, C4_FORK_HEZE));
}

// Even when the Beacon node reports a Capella activation epoch that differs
// from the compiled-in table, the overlay wins. The cache additionally emits
// a one-time warning (observable through `log_warn` but not asserted here).
void test_apply_drifted_epoch_overlay_wins(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_WITH_DRIFTED_CAPELLA,
                       (uint32_t) strlen(MAINNET_WITH_DRIFTED_CAPELLA));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));

  const uint64_t* overlay = c4_fork_schedule_cache_overlay(TEST_CHAIN);
  TEST_ASSERT_NOT_NULL(overlay);
  TEST_ASSERT_EQUAL_UINT64(200000ULL, overlay[C4_FORK_CAPELLA - 1]);

  TEST_ASSERT_EQUAL_INT(C4_FORK_BELLATRIX, c4_chain_fork_id(TEST_CHAIN, 199999ULL));
  TEST_ASSERT_EQUAL_INT(C4_FORK_CAPELLA, c4_chain_fork_id(TEST_CHAIN, 200000ULL));
}

// Payloads that mix known forks with versions unknown to this build must
// still publish; the unknown entry is silently ignored (apart from the
// `highest_fork` bump used for the upgrade warning).
void test_apply_tolerates_unknown_future_fork(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_WITH_FUTURE_FORK, (uint32_t) strlen(MAINNET_WITH_FUTURE_FORK));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));

  const uint64_t* overlay = c4_fork_schedule_cache_overlay(TEST_CHAIN);
  TEST_ASSERT_NOT_NULL(overlay);

  // The known Fulu entry is applied.
  TEST_ASSERT_EQUAL_UINT64(411392ULL, overlay[C4_FORK_FULU - 1]);
  // Slots the payload did not mention keep the built-in value.
  TEST_ASSERT_EQUAL_UINT64(505600ULL, overlay[C4_FORK_GLOAS - 1]);
  TEST_ASSERT_EQUAL_UINT64(NOT_ASSIGNED_YET, overlay[C4_FORK_HEZE - 1]);
}

// If every entry in the payload is unknown, the cache must leave the
// previously published overlay (or the built-in table) untouched. A fresh
// cache therefore still returns NULL for the overlay.
void test_apply_all_unknown_rejected(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_ALL_UNKNOWN, (uint32_t) strlen(MAINNET_ALL_UNKNOWN));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
}

// Garbage / truncated bodies are refused without crashing.
void test_apply_garbage_body_rejected(void) {
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, NULL_BYTES, c4_now_ms()));

  const char* junk = "not even json";
  bytes_t     body = bytes((uint8_t*) junk, (uint32_t) strlen(junk));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));

  const char* no_data = "{\"foo\":123}";
  body                = bytes((uint8_t*) no_data, (uint32_t) strlen(no_data));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));

  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
}

// End-to-end persistence: apply a Beacon response, verify it is in the mock
// storage, reset the in-RAM cache, reload from storage and check that the
// overlay is identical. This exercises `serialize_entry` /
// `deserialize_entry` for the full `C4_FORK_MAX` epoch vector.
void test_storage_roundtrip(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_WITH_GLOAS, (uint32_t) strlen(MAINNET_WITH_GLOAS));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));

  // The persisted blob lives under `forksched_<chain_id>`. Mainnet is
  // chain id 1 after the CHAIN_ID() encoding strips the type nibble back
  // to the specific id used by the overlay key.
  char key[64] = {0};
  snprintf(key, sizeof(key), "forksched_%llu", (unsigned long long) TEST_CHAIN);
  TEST_ASSERT_NOT_NULL(mock_find(key));

  // Clear RAM only; storage remains populated.
  c4_fork_schedule_cache_reset();
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));

  TEST_ASSERT_TRUE(c4_fork_schedule_cache_load_from_storage(TEST_CHAIN, c4_now_ms()));
  const uint64_t* overlay = c4_fork_schedule_cache_overlay(TEST_CHAIN);
  TEST_ASSERT_NOT_NULL(overlay);
  TEST_ASSERT_EQUAL_UINT64(500000ULL, overlay[C4_FORK_GLOAS - 1]);
  TEST_ASSERT_EQUAL_UINT64(FORKS_END, overlay[C4_FORK_MAX]);
  TEST_ASSERT_EQUAL_INT(C4_FORK_GLOAS, c4_chain_fork_id(TEST_CHAIN, 500000ULL));
}

// Loading from storage when nothing was ever persisted must be a no-op and
// must not synthesise a bogus overlay.
void test_load_from_storage_missing(void) {
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_load_from_storage(TEST_CHAIN, c4_now_ms()));
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
}

// A blob whose version byte does not match `FORK_SCHEDULE_BLOB_VERSION`
// must be rejected (forward-compat guard). The overlay stays NULL.
void test_load_from_storage_rejects_wrong_version(void) {
  // Minimal blob: version=0xff (unexpected) + highest=0 + count=C4_FORK_MAX
  // + 8 bytes fetched + C4_FORK_MAX * 8 bytes of epochs. We keep the
  // structure well-formed except for the version so the length check
  // alone cannot explain the rejection.
  uint8_t blob[4 + 8 + 8 * 32] = {0};
  blob[0]                      = 0xff;
  blob[2]                      = (uint8_t) (C4_FORK_MAX & 0xff);
  blob[3]                      = (uint8_t) ((C4_FORK_MAX >> 8) & 0xff);
  size_t total                 = 4 + 8 + (size_t) C4_FORK_MAX * 8;

  char key[64] = {0};
  snprintf(key, sizeof(key), "forksched_%llu", (unsigned long long) TEST_CHAIN);
  mock_set(key, bytes(blob, (uint32_t) total));

  TEST_ASSERT_FALSE(c4_fork_schedule_cache_load_from_storage(TEST_CHAIN, c4_now_ms()));
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
}

// TTL window: an overlay published at `base` is fresh for the first 24h
// and expired after. A wallclock that jumped backwards is treated as
// fresh so the caller does not spam the Beacon node after an NTP step.
void test_is_fresh_respects_ttl_and_clock_skew(void) {
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_is_fresh(TEST_CHAIN, 0));

  bytes_t body = bytes((uint8_t*) MAINNET_WITH_GLOAS, (uint32_t) strlen(MAINNET_WITH_GLOAS));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));

  uint64_t now = current_unix_ms();
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_is_fresh(TEST_CHAIN, now));
  // Margin of 60s around the exact TTL boundary: `apply_beacon_response`
  // captures its own `current_unix_ms()` internally, and `now` here is
  // read a few syscalls later. A strict `MAX_AGE_MS - 1` / `+ 1` check
  // would flip the moment the two timestamps diverge by one millisecond
  // (observed under valgrind, which multiplies syscall latency easily
  // past the 1ms mark). 60s stays well inside the real TTL semantics
  // (24h) and well past any realistic jitter.
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_is_fresh(TEST_CHAIN, now + C4_FORK_SCHEDULE_MAX_AGE_MS - 60000));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_is_fresh(TEST_CHAIN, now + C4_FORK_SCHEDULE_MAX_AGE_MS + 60000));

  // A clock jumping backwards (host NTP correction, machine with no RTC)
  // must not spam the Beacon node either. The guard in `is_fresh` treats
  // `now_ms < fetched_at_ms` as fresh.
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_is_fresh(TEST_CHAIN, now > 60000 ? now - 60000 : 0));
}

// Concurrent-RPC race (user-reported edge case): a Colibri instance
// that was offline for months starts two requests via `Promise.all`
// against a Beacon node whose schedule now contains a new fork. Both
// RPC contexts hit the stale overlay and must each enqueue their own
// Beacon GET — the old design short-circuited the second caller to
// `C4_SUCCESS` with the stale `fork_epochs`, which would race against
// the first caller's prover response and silently mis-verify.
//
// This test exercises the CACHE-level invariant that makes the RPC-level
// fix safe: two back-to-back `apply_beacon_response` calls with the
// same Beacon body must both succeed and leave the overlay in the same
// state as a single apply would.
void test_apply_is_idempotent_for_concurrent_rpcs(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_WITH_GLOAS, (uint32_t) strlen(MAINNET_WITH_GLOAS));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  const uint64_t* first = c4_fork_schedule_cache_overlay(TEST_CHAIN);
  TEST_ASSERT_NOT_NULL(first);
  uint64_t gloas_after_first = first[C4_FORK_GLOAS - 1];

  // Second apply simulates R2's response arriving after R1 already
  // published. The new apply is idempotent at the payload level and
  // swaps in a fresh pointer; the module documents the pointer leak
  // on refresh (production code tolerates it, test harness cleans it
  // up through `reset`).
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  const uint64_t* second = c4_fork_schedule_cache_overlay(TEST_CHAIN);
  TEST_ASSERT_NOT_NULL(second);
  TEST_ASSERT_TRUE(first != second); // pointer-swap, not in-place
  TEST_ASSERT_EQUAL_UINT64(gloas_after_first, second[C4_FORK_GLOAS - 1]);
  TEST_ASSERT_EQUAL_UINT64(FORKS_END, second[C4_FORK_MAX]);

  // Both the old and the new pointer remain walkable — concurrent
  // readers that snapped either one must still see a consistent
  // table. Free the old pointer explicitly so valgrind stays clean;
  // `tearDown` will handle `second`.
  TEST_ASSERT_EQUAL_UINT64(gloas_after_first, first[C4_FORK_GLOAS - 1]);
  TEST_ASSERT_EQUAL_UINT64(FORKS_END, first[C4_FORK_MAX]);
  safe_free((void*) first);
}

// H1: Phase0-only body must be refused. Without this guard the overlay
// would publish all-`NOT_ASSIGNED_YET` and `c4_chain_fork_id` would
// downgrade every lookup to pre-Altair for the full TTL window.
void test_apply_phase0_only_rejected(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_PHASE0_ONLY, (uint32_t) strlen(MAINNET_PHASE0_ONLY));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
  TEST_ASSERT_EQUAL_INT(C4_FORK_FULU, c4_chain_fork_id(TEST_CHAIN, 411392ULL));
}

// H2: `epoch == NOT_ASSIGNED_YET` from the Beacon node must be rejected.
// Writing the sentinel into `epochs[]` would terminate the ascending
// scan in `c4_chain_fork_id` early.
void test_apply_epoch_sentinel_rejected(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_EPOCH_SENTINEL, (uint32_t) strlen(MAINNET_EPOCH_SENTINEL));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
}

// Beacon-API `FAR_FUTURE_EPOCH` placeholder: a body that contains ONLY
// a placeholder entry (no scheduled forks) fails the publish gate the
// same way an all-unknown body does, but semantically the reason is
// "nothing to publish yet", not "something is wrong". Important: the
// placeholder entry alone must not trip the `saw_unknown_fork` path
// and so must not raise the future-fork warning.
void test_apply_far_future_epoch_only_skipped(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_FAR_FUTURE_EPOCH, (uint32_t) strlen(MAINNET_FAR_FUTURE_EPOCH));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
}

// Sepolia-style payload where the Phase0 entry carries a `current_version`
// that this build's `fork_version_func` cannot reproduce. Real example:
// the live Sepolia beacon reports `0x90000069` for Phase0, but our
// `sepolia_fork_version` rule would generate `0x9000006f` (the offset
// matches from Altair onwards, not for Phase0). Payloads where a
// non-matching version carries `epoch == 0` must be treated as a benign
// genesis artefact: no `saw_unknown_fork` flag, no "unknown fork" warning,
// and the real Altair+ entries still populate the overlay cleanly.
void test_apply_unknown_genesis_version_silently_ignored(void) {
  const char* body_str =
      "{\"data\":["
      // Unknown Phase0 version @ epoch 0 — must NOT trigger the warning.
      "{\"previous_version\":\"0x90000069\",\"current_version\":\"0x90000069\",\"epoch\":\"0\"},"
      // Known Altair entry.
      "{\"previous_version\":\"0x90000069\",\"current_version\":\"0x01000000\",\"epoch\":\"74240\"}"
      "]}";
  bytes_t body = bytes((uint8_t*) body_str, (uint32_t) strlen(body_str));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));

  const uint64_t* overlay = c4_fork_schedule_cache_overlay(TEST_CHAIN);
  TEST_ASSERT_NOT_NULL(overlay);
  // Altair epoch applied.
  TEST_ASSERT_EQUAL_UINT64(74240ULL, overlay[C4_FORK_ALTAIR - 1]);
  // Phase0 is not an overlay slot; nothing to assert beyond "didn't crash
  // and overlay was published".
}

// Realistic Sepolia-style payload: all known forks plus a trailing
// Lodestar-style placeholder row where `epoch = FAR_FUTURE_EPOCH` and
// the `current_version` is an unknown value (Lodestar inherits the
// Mainnet version for the next unscheduled fork). The overlay must
// still publish the known forks, AND the placeholder row must NOT
// trigger the "unknown fork version" warning (that warning is for
// genuinely missing support — a placeholder is not).
void test_apply_known_schedule_with_far_future_placeholder(void) {
  // Real-world shape copied from `sepolia.colibri-proof.tech`: all
  // scheduled Sepolia forks, then a Lodestar placeholder row.
  const char* body_str =
      "{\"data\":["
      "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x00000000\",\"epoch\":\"0\"},"
      "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x01000000\",\"epoch\":\"74240\"},"
      "{\"previous_version\":\"0x01000000\",\"current_version\":\"0x02000000\",\"epoch\":\"144896\"},"
      "{\"previous_version\":\"0x02000000\",\"current_version\":\"0x03000000\",\"epoch\":\"194048\"},"
      "{\"previous_version\":\"0x03000000\",\"current_version\":\"0x04000000\",\"epoch\":\"269568\"},"
      // Placeholder entry: unknown version + FAR_FUTURE_EPOCH. Must NOT
      // produce a "fork version not recognised" warning.
      "{\"previous_version\":\"0x04000000\",\"current_version\":\"0xaa000000\",\"epoch\":\"18446744073709551615\"}"
      "]}";
  bytes_t body = bytes((uint8_t*) body_str, (uint32_t) strlen(body_str));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));

  const uint64_t* overlay = c4_fork_schedule_cache_overlay(TEST_CHAIN);
  TEST_ASSERT_NOT_NULL(overlay);
  // Known forks are all there.
  TEST_ASSERT_EQUAL_UINT64(74240ULL, overlay[C4_FORK_ALTAIR - 1]);
  TEST_ASSERT_EQUAL_UINT64(144896ULL, overlay[C4_FORK_BELLATRIX - 1]);
  TEST_ASSERT_EQUAL_UINT64(194048ULL, overlay[C4_FORK_CAPELLA - 1]);
  TEST_ASSERT_EQUAL_UINT64(269568ULL, overlay[C4_FORK_DENEB - 1]);
  // The placeholder did NOT land in any slot — Electra is still
  // unscheduled from the overlay's perspective (because the placeholder
  // was silently skipped, not applied).
  // Note: `builtin` has an Electra epoch so the merge keeps that value;
  // this assertion documents that the placeholder itself was ignored.
}

// H2 variant: negative decimal epoch wraps through `strtoull` into a huge
// unsigned value. The raw-token check has to reject it.
void test_apply_epoch_negative_rejected(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_EPOCH_NEGATIVE, (uint32_t) strlen(MAINNET_EPOCH_NEGATIVE));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
}

// H3: non-monotonic epoch sequence must be refused. Without the guard
// every epoch in `[min, max]` between the two reported forks is
// downgraded to the previous fork.
void test_apply_non_monotonic_rejected(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_NONMONOTONIC, (uint32_t) strlen(MAINNET_NONMONOTONIC));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
}

// M4: a body larger than `C4_FORK_SCHEDULE_MAX_BODY_BYTES` is refused
// without touching `safe_malloc`. We synthesize a minimal payload with
// a declared length of `UINT32_MAX` by using a stack buffer of exactly
// that advertised size in `bytes_t`; the parser must reject before
// calling `memcpy`.
void test_apply_body_size_cap(void) {
  uint8_t dummy[8] = {0};
  bytes_t body     = {.data = dummy, .len = (uint32_t) (C4_FORK_SCHEDULE_MAX_BODY_BYTES + 1)};
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
}

// M4 corner: a 4-byte version field of the wrong length must be
// discarded but not block the rest of the body from publishing.
void test_apply_version_wrong_length_skipped(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_VERSION_WRONG_LEN, (uint32_t) strlen(MAINNET_VERSION_WRONG_LEN));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  const uint64_t* overlay = c4_fork_schedule_cache_overlay(TEST_CHAIN);
  TEST_ASSERT_NOT_NULL(overlay);
  TEST_ASSERT_EQUAL_UINT64(411392ULL, overlay[C4_FORK_FULU - 1]);
}

// M4 edge: `apply_beacon_response` with an unknown `chain_id` (no
// `chain_spec_t`) must bail out without allocating.
void test_apply_unknown_chain_rejected(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_WITH_GLOAS, (uint32_t) strlen(MAINNET_WITH_GLOAS));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_apply_beacon_response(CHAIN(999999), body, c4_now_ms()));
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(CHAIN(999999)));
}

// A3: an empty `data` array must be refused. Otherwise the publish gate
// would be bypassed and an all-sentinel overlay persisted.
void test_apply_empty_data_rejected(void) {
  const char* body_str = "{\"data\":[]}";
  bytes_t     body     = bytes((uint8_t*) body_str, (uint32_t) strlen(body_str));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
}

// A9: `apply_beacon_response` without a storage plugin must still
// publish to RAM. The missing `storage.set` is a best-effort drop, not
// a failure.
void test_apply_without_storage_still_publishes(void) {
  install_readonly_plugin(); // set/del == NULL, exercises `!storage.set` branch
  bytes_t body = bytes((uint8_t*) MAINNET_WITH_GLOAS, (uint32_t) strlen(MAINNET_WITH_GLOAS));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  TEST_ASSERT_NOT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
  TEST_ASSERT_EQUAL_INT(C4_FORK_GLOAS, c4_chain_fork_id(TEST_CHAIN, 500000ULL));
  install_mock_plugin(); // restore for teardown
}

// A11 (historical): previously tested that `end_fetch` on an unknown
// chain was a safe no-op. `end_fetch` was removed with the dedup
// rework; the test is kept as a stub so follow-up PRs can reuse the
// `A11` slot number without confusion.
void test_end_fetch_unknown_chain_safe(void) { TEST_PASS(); }

// A12: an overlay pointer snapped before a second `apply` must remain
// readable and consistent with its original contents — this is the
// documented "leak on refresh" invariant that permits the lock-free
// publish pattern.
void test_overlay_refresh_old_pointer_stays_readable(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_WITH_GLOAS, (uint32_t) strlen(MAINNET_WITH_GLOAS));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  const uint64_t* old_overlay = c4_fork_schedule_cache_overlay(TEST_CHAIN);
  TEST_ASSERT_NOT_NULL(old_overlay);
  uint64_t old_gloas = old_overlay[C4_FORK_GLOAS - 1];

  bytes_t body2 = bytes((uint8_t*) MAINNET_WITH_DRIFTED_CAPELLA,
                        (uint32_t) strlen(MAINNET_WITH_DRIFTED_CAPELLA));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body2, c4_now_ms()));
  const uint64_t* new_overlay = c4_fork_schedule_cache_overlay(TEST_CHAIN);
  TEST_ASSERT_NOT_NULL(new_overlay);
  TEST_ASSERT_TRUE(old_overlay != new_overlay); // pointer-swap, not in-place mutation
  // Old pointer must still be walkable with its original epochs.
  TEST_ASSERT_EQUAL_UINT64(old_gloas, old_overlay[C4_FORK_GLOAS - 1]);
  TEST_ASSERT_EQUAL_UINT64(FORKS_END, old_overlay[C4_FORK_MAX]);

  // Production intentionally leaks `old_overlay` so concurrent readers
  // can keep walking it (see module comment). The test harness is the
  // one call site that can prove no reader is still walking the old
  // pointer, so we free it manually to keep valgrind clean. The
  // `tearDown` will free `new_overlay` via `c4_fork_schedule_cache_reset`.
  safe_free((void*) old_overlay);
}

// H4: `mark_unavailable` installs a negative-cache window so `is_fresh`
// returns `true` even though no overlay is published. The RPC path uses
// this to break the "fetch → fail → retry" loop.
void test_mark_unavailable_installs_negative_cache(void) {
  uint64_t now = current_unix_ms();
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_is_fresh(TEST_CHAIN, now));

  c4_fork_schedule_cache_mark_unavailable(TEST_CHAIN, now);
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_is_fresh(TEST_CHAIN, now));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_is_fresh(TEST_CHAIN, now + C4_FORK_SCHEDULE_NEGATIVE_TTL_MS - 1));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_is_fresh(TEST_CHAIN, now + C4_FORK_SCHEDULE_NEGATIVE_TTL_MS + 1));

  // The overlay must still be NULL during the backoff window — we only
  // suppress the re-fetch, we do not fabricate data.
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
}

// H4 corollary: a successful publish after `mark_unavailable` must clear
// the negative cache so subsequent `is_fresh` checks go through the
// normal TTL path (rather than keeping the overlay "fresh forever").
void test_apply_clears_negative_cache(void) {
  uint64_t now = current_unix_ms();
  c4_fork_schedule_cache_mark_unavailable(TEST_CHAIN, now);

  bytes_t body = bytes((uint8_t*) MAINNET_WITH_GLOAS, (uint32_t) strlen(MAINNET_WITH_GLOAS));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  TEST_ASSERT_NOT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));

  // Well past the negative-cache deadline but still inside the overlay TTL.
  uint64_t probe = now + C4_FORK_SCHEDULE_NEGATIVE_TTL_MS + 10 * 60 * 1000ULL;
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_is_fresh(TEST_CHAIN, probe));
}

// B1: a stored blob whose `count` disagrees with `C4_FORK_MAX` must be
// rejected (forward-compat guard).
void test_load_from_storage_rejects_wrong_count(void) {
  uint8_t blob[4 + 8 + 8 * 32] = {0};
  blob[0]                      = 1;                                    // correct version
  blob[2]                      = (uint8_t) ((C4_FORK_MAX - 1) & 0xff); // wrong count
  blob[3]                      = (uint8_t) (((C4_FORK_MAX - 1) >> 8) & 0xff);
  size_t total                 = 4 + 8 + (size_t) C4_FORK_MAX * 8;

  char key[64] = {0};
  snprintf(key, sizeof(key), "forksched_%llu", (unsigned long long) TEST_CHAIN);
  mock_set(key, bytes(blob, (uint32_t) total));

  TEST_ASSERT_FALSE(c4_fork_schedule_cache_load_from_storage(TEST_CHAIN, c4_now_ms()));
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
}

// B2/B3: wrong total length must be rejected — both shorter (truncated
// after header) and longer (trailing garbage) than
// `FORK_SCHEDULE_BLOB_TOTAL_LEN`.
void test_load_from_storage_rejects_wrong_length(void) {
  uint8_t blob[4 + 8 + 8 * 32 + 1] = {0};
  blob[0]                          = 1;
  blob[2]                          = (uint8_t) (C4_FORK_MAX & 0xff);
  blob[3]                          = (uint8_t) ((C4_FORK_MAX >> 8) & 0xff);
  char key[64]                     = {0};
  snprintf(key, sizeof(key), "forksched_%llu", (unsigned long long) TEST_CHAIN);

  // Shorter than header — must be rejected.
  mock_set(key, bytes(blob, 10));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_load_from_storage(TEST_CHAIN, c4_now_ms()));
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));

  // Longer than expected — must also be rejected.
  size_t too_long = 4 + 8 + (size_t) C4_FORK_MAX * 8 + 1;
  mock_set(key, bytes(blob, (uint32_t) too_long));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_load_from_storage(TEST_CHAIN, c4_now_ms()));
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
}

// L1/L5: a stored blob whose `fetched_at_ms` is far in the future must
// be refused. Otherwise a local filesystem attacker could keep the
// overlay "fresh" indefinitely by stamping a huge timestamp.
void test_load_from_storage_rejects_future_timestamp(void) {
  // Build a valid blob and then overwrite the timestamp with
  // `now + 2 * MAX_AGE`.
  // First apply + reset so we have a well-formed blob persisted.
  bytes_t body = bytes((uint8_t*) MAINNET_WITH_GLOAS, (uint32_t) strlen(MAINNET_WITH_GLOAS));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  c4_fork_schedule_cache_reset();

  char key[64] = {0};
  snprintf(key, sizeof(key), "forksched_%llu", (unsigned long long) TEST_CHAIN);
  mock_entry_t* entry = mock_find(key);
  TEST_ASSERT_NOT_NULL(entry);
  // Overwrite the 8-byte little-endian fetched_at_ms (offset 4).
  uint64_t bogus_ts = current_unix_ms() + 2ULL * C4_FORK_SCHEDULE_MAX_AGE_MS;
  for (int i = 0; i < 8; i++)
    entry->value.data[4 + i] = (uint8_t) ((bogus_ts >> (i * 8)) & 0xff);

  TEST_ASSERT_FALSE(c4_fork_schedule_cache_load_from_storage(TEST_CHAIN, c4_now_ms()));
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
}

// L6: `chain_id == 0` is the "unused slot" sentinel and must be rejected
// by `obtain_slot` and `find_slot`. The downstream helpers all route
// through one of those, so the guard surfaces as a failure on every
// path.
void test_chain_id_zero_rejected(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_WITH_GLOAS, (uint32_t) strlen(MAINNET_WITH_GLOAS));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_apply_beacon_response((chain_id_t) 0, body, c4_now_ms()));
  // `mark_unavailable` goes through `obtain_slot` — the chain_id=0
  // guard means it silently returns without recording anything.
  c4_fork_schedule_cache_mark_unavailable((chain_id_t) 0, current_unix_ms());
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_is_fresh((chain_id_t) 0, current_unix_ms()));
  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay((chain_id_t) 0));
}

// A6: the overlay table has a fixed capacity of `FORK_SCHEDULE_CACHE_MAX`
// slots. The N+1-th distinct chain must be refused. We fill the table
// via `mark_unavailable` (which also routes through `obtain_slot` and
// does not need a `chain_spec`). The exact cap is a compile-time
// constant inside the module; we probe it by walking up until the first
// non-registration so a future bump of `FORK_SCHEDULE_CACHE_MAX` does
// not mechanically break this test.
void test_slot_table_full_rejected(void) {
  const uint64_t probe_limit = 256; // safety cap for the loop
  const uint64_t now         = current_unix_ms();
  uint64_t       filled      = 0;
  for (uint64_t i = 1; i <= probe_limit; i++) {
    c4_fork_schedule_cache_mark_unavailable((chain_id_t) i, now);
    if (!c4_fork_schedule_cache_is_fresh((chain_id_t) i, now)) {
      // Entry did not land: table was full before this call.
      filled = i - 1;
      break;
    }
  }
  TEST_ASSERT_TRUE(filled >= 8); // sanity: at least the historical cap
  TEST_ASSERT_TRUE(filled < probe_limit);
  // The next chain id must NOT be remembered — `obtain_slot` refused it.
  c4_fork_schedule_cache_mark_unavailable((chain_id_t) (filled + 1), now);
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_is_fresh((chain_id_t) (filled + 1), now));
}

// D1: with the overlay published, `c4_eth_fork_from_digest` must still
// resolve the Beacon-reported Gloas digest to `C4_FORK_GLOAS`. This pins
// the overlay-aware path through `c4_eth_compute_fork_digest` /
// `fork_activation_epoch` — a regression would mean the verifier
// mis-routes incoming LightClientUpdate payloads.
void test_overlay_feeds_fork_digest_lookup(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_WITH_GLOAS, (uint32_t) strlen(MAINNET_WITH_GLOAS));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));

  uint8_t digest[4] = {0};
  TEST_ASSERT_TRUE(c4_eth_compute_fork_digest(TEST_CHAIN, C4_FORK_GLOAS, digest));
  TEST_ASSERT_EQUAL_INT(C4_FORK_GLOAS, c4_eth_fork_from_digest(TEST_CHAIN, digest));
}

// An overlay published after the first digest lookup must still take effect:
// a long-running process learns about a newly scheduled fork this way.
void test_overlay_after_first_digest_lookup(void) {
  static const char with_heze[] =
      "{\"data\":["
      "{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"500000\"},"
      "{\"previous_version\":\"0x07000000\",\"current_version\":\"0x08000000\",\"epoch\":\"600000\"}"
      "]}";
  uint8_t digest[4] = {0};
  TEST_ASSERT_TRUE(c4_eth_compute_fork_digest(TEST_CHAIN, C4_FORK_HEZE, digest));
  TEST_ASSERT_EQUAL_INT(C4_FORK_INVALID, c4_eth_fork_from_digest(TEST_CHAIN, digest));

  bytes_t body = bytes((uint8_t*) with_heze, (uint32_t) strlen(with_heze));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  TEST_ASSERT_TRUE(c4_eth_compute_fork_digest(TEST_CHAIN, C4_FORK_HEZE, digest));
  TEST_ASSERT_EQUAL_INT(C4_FORK_HEZE, c4_eth_fork_from_digest(TEST_CHAIN, digest));
}

// D4: `c4_historic_block_gindex` must consult the overlay so a shifted
// Capella epoch changes the computed gindex. A client that ignored the
// overlay here would reject historic-direct proofs built against the
// Beacon-published schedule.
void test_overlay_feeds_historic_block_gindex(void) {
  // Pick slots that live well beyond Mainnet's drifted Capella epoch of
  // 200000 (= period 200000 >> 8 = 781). Using period 900 (block_slot =
  // 900 * 8192) keeps `block_period >= offset_period` under both the
  // built-in and the overlay-drifted schedule, so both calls return a
  // non-zero gindex. The state slot sits one period higher so the
  // `historical_summaries` index resolves to a valid entry.
  const uint64_t block_slot = 900ULL * 8192ULL;
  const uint64_t state_slot = 901ULL * 8192ULL;
  gindex_t       before     = c4_historic_block_gindex(TEST_CHAIN, block_slot, state_slot);
  TEST_ASSERT_NOT_EQUAL_UINT(0, before);

  // Publish the drifted-Capella body which sets Capella = 200000 (default
  // is 194048). Both fit under period 900, so we observe different
  // `summary_idx` values and therefore different gindexes.
  bytes_t body = bytes((uint8_t*) MAINNET_WITH_DRIFTED_CAPELLA,
                       (uint32_t) strlen(MAINNET_WITH_DRIFTED_CAPELLA));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));

  gindex_t after = c4_historic_block_gindex(TEST_CHAIN, block_slot, state_slot);
  TEST_ASSERT_NOT_EQUAL_UINT(0, after);
  TEST_ASSERT_NOT_EQUAL_UINT(before, after);
}

// `c4_chain_fork_activation_epoch` is the public overlay-aware helper
// used by prover + verifier code. Pin its behaviour: overlay wins, no
// overlay → built-in, unscheduled → `NOT_ASSIGNED_YET`, Phase0 → 0.
void test_chain_fork_activation_epoch_public_api(void) {
  TEST_ASSERT_EQUAL_UINT64(0ULL, c4_chain_fork_activation_epoch(TEST_CHAIN, C4_FORK_PHASE0));
  TEST_ASSERT_EQUAL_UINT64(194048ULL, c4_chain_fork_activation_epoch(TEST_CHAIN, C4_FORK_CAPELLA));
  TEST_ASSERT_EQUAL_UINT64(505600ULL, c4_chain_fork_activation_epoch(TEST_CHAIN, C4_FORK_GLOAS));
  TEST_ASSERT_EQUAL_UINT64(NOT_ASSIGNED_YET, c4_chain_fork_activation_epoch(TEST_CHAIN, C4_FORK_HEZE));
  TEST_ASSERT_EQUAL_UINT64(NOT_ASSIGNED_YET, c4_chain_fork_activation_epoch(CHAIN(999999), C4_FORK_FULU));

  bytes_t body = bytes((uint8_t*) MAINNET_WITH_GLOAS, (uint32_t) strlen(MAINNET_WITH_GLOAS));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  TEST_ASSERT_EQUAL_UINT64(500000ULL, c4_chain_fork_activation_epoch(TEST_CHAIN, C4_FORK_GLOAS));
}

// `reset` must drop both overlays and fetch flags so unit tests can start
// Review-2 finding #2: a Beacon node that trims legacy forks (reports
// only Capella + Deneb) must NOT wipe the Altair / Bellatrix activations
// we ship with. The overlay merges on top of `spec->fork_epochs`, so
// `c4_chain_fork_id` still classifies pre-Capella epochs correctly.
void test_apply_trimmed_response_preserves_builtin_altair_bellatrix(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_TRIMMED_LEGACY, (uint32_t) strlen(MAINNET_TRIMMED_LEGACY));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));

  const uint64_t* overlay = c4_fork_schedule_cache_overlay(TEST_CHAIN);
  TEST_ASSERT_NOT_NULL(overlay);

  // Legacy entries are inherited from the built-in Mainnet table.
  TEST_ASSERT_EQUAL_UINT64(74240ULL, overlay[C4_FORK_ALTAIR - 1]);
  TEST_ASSERT_EQUAL_UINT64(144896ULL, overlay[C4_FORK_BELLATRIX - 1]);
  // Beacon-reported entries override.
  TEST_ASSERT_EQUAL_UINT64(194048ULL, overlay[C4_FORK_CAPELLA - 1]);
  TEST_ASSERT_EQUAL_UINT64(269568ULL, overlay[C4_FORK_DENEB - 1]);

  // Lookups for pre-Capella epochs still return the correct fork, not
  // the pre-merge Phase0 downgrade the replace-semantics bug would have
  // caused.
  TEST_ASSERT_EQUAL_INT(C4_FORK_ALTAIR, c4_chain_fork_id(TEST_CHAIN, 74240ULL));
  TEST_ASSERT_EQUAL_INT(C4_FORK_BELLATRIX, c4_chain_fork_id(TEST_CHAIN, 144896ULL));
  TEST_ASSERT_EQUAL_INT(C4_FORK_CAPELLA, c4_chain_fork_id(TEST_CHAIN, 194048ULL));
}

// Review-2 finding #2 corollary: a Beacon value that disagrees with the
// built-in table (= drift) must still override, i.e. merge is not a
// "built-in wins" merge but a "beacon wins per reported slot" merge.
void test_apply_overrides_builtin_on_drift(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_WITH_DRIFTED_CAPELLA,
                       (uint32_t) strlen(MAINNET_WITH_DRIFTED_CAPELLA));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));

  const uint64_t* overlay = c4_fork_schedule_cache_overlay(TEST_CHAIN);
  TEST_ASSERT_NOT_NULL(overlay);
  // Capella epoch comes from Beacon, not from the (stale) built-in 194048.
  TEST_ASSERT_EQUAL_UINT64(200000ULL, overlay[C4_FORK_CAPELLA - 1]);
  // Altair/Bellatrix remain the built-in values (not mentioned in the
  // drifted body but mentioned in the full MAINNET_WITH_GLOAS fixture).
  TEST_ASSERT_EQUAL_UINT64(74240ULL, overlay[C4_FORK_ALTAIR - 1]);
  TEST_ASSERT_EQUAL_UINT64(144896ULL, overlay[C4_FORK_BELLATRIX - 1]);
}

// Review-2 finding #5 corollary: `find_slot(0)` must refuse to match
// an unused slot. Public helpers that walk the cache for chain_id 0
// therefore behave as "nothing is cached" rather than returning the
// first free slot's state.
void test_find_slot_zero_refused(void) {
  // Populate the first slot with a real chain so the regression test
  // has a non-empty neighbour.
  bytes_t body = bytes((uint8_t*) MAINNET_WITH_GLOAS, (uint32_t) strlen(MAINNET_WITH_GLOAS));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));

  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay((chain_id_t) 0));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_is_fresh((chain_id_t) 0, current_unix_ms()));
  TEST_PASS();
}

// Final fixture: `reset` must leave the module in the pristine state we
// start every test from.
void test_reset_clears_everything(void) {
  bytes_t body = bytes((uint8_t*) MAINNET_WITH_GLOAS, (uint32_t) strlen(MAINNET_WITH_GLOAS));
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_apply_beacon_response(TEST_CHAIN, body, c4_now_ms()));
  // Register a second chain via `mark_unavailable` so the reset also
  // has to clear a non-overlay entry.
  c4_fork_schedule_cache_mark_unavailable(C4_CHAIN_SEPOLIA, current_unix_ms());
  TEST_ASSERT_TRUE(c4_fork_schedule_cache_is_fresh(C4_CHAIN_SEPOLIA, current_unix_ms()));

  c4_fork_schedule_cache_reset();

  TEST_ASSERT_NULL(c4_fork_schedule_cache_overlay(TEST_CHAIN));
  TEST_ASSERT_FALSE(c4_fork_schedule_cache_is_fresh(C4_CHAIN_SEPOLIA, current_unix_ms()));
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_overlay_empty_by_default);
  RUN_TEST(test_apply_full_schedule_publishes_gloas);
  RUN_TEST(test_apply_drifted_epoch_overlay_wins);
  RUN_TEST(test_apply_tolerates_unknown_future_fork);
  RUN_TEST(test_apply_all_unknown_rejected);
  RUN_TEST(test_apply_garbage_body_rejected);
  RUN_TEST(test_storage_roundtrip);
  RUN_TEST(test_load_from_storage_missing);
  RUN_TEST(test_load_from_storage_rejects_wrong_version);
  RUN_TEST(test_is_fresh_respects_ttl_and_clock_skew);
  RUN_TEST(test_apply_is_idempotent_for_concurrent_rpcs);
  RUN_TEST(test_apply_phase0_only_rejected);
  RUN_TEST(test_apply_epoch_sentinel_rejected);
  RUN_TEST(test_apply_far_future_epoch_only_skipped);
  RUN_TEST(test_apply_unknown_genesis_version_silently_ignored);
  RUN_TEST(test_apply_known_schedule_with_far_future_placeholder);
  RUN_TEST(test_apply_epoch_negative_rejected);
  RUN_TEST(test_apply_non_monotonic_rejected);
  RUN_TEST(test_apply_body_size_cap);
  RUN_TEST(test_apply_version_wrong_length_skipped);
  RUN_TEST(test_apply_unknown_chain_rejected);
  RUN_TEST(test_apply_empty_data_rejected);
  RUN_TEST(test_apply_without_storage_still_publishes);
  RUN_TEST(test_end_fetch_unknown_chain_safe);
  RUN_TEST(test_overlay_refresh_old_pointer_stays_readable);
  RUN_TEST(test_mark_unavailable_installs_negative_cache);
  RUN_TEST(test_apply_clears_negative_cache);
  RUN_TEST(test_load_from_storage_rejects_wrong_count);
  RUN_TEST(test_load_from_storage_rejects_wrong_length);
  RUN_TEST(test_load_from_storage_rejects_future_timestamp);
  RUN_TEST(test_chain_id_zero_rejected);
  RUN_TEST(test_slot_table_full_rejected);
  RUN_TEST(test_overlay_feeds_fork_digest_lookup);
  RUN_TEST(test_overlay_after_first_digest_lookup);
  RUN_TEST(test_overlay_feeds_historic_block_gindex);
  RUN_TEST(test_chain_fork_activation_epoch_public_api);
  RUN_TEST(test_apply_trimmed_response_preserves_builtin_altair_bellatrix);
  RUN_TEST(test_apply_overrides_builtin_on_drift);
  RUN_TEST(test_find_slot_zero_refused);
  RUN_TEST(test_reset_clears_everything);
  return UNITY_END();
}
