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

#include "fork_schedule_cache.h"
#include "bytes.h"
#include "chain_spec.h"
#include "json.h"
#include "logger.h"
#include "plugin.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// ---------------------------------------------------------------------------
// In-memory overlay store
// ---------------------------------------------------------------------------
//
// We cap the overlay at a small number of simultaneously tracked consensus
// chains. Server deployments routinely see mainnet plus Sepolia, Holesky,
// Gnosis, Chiado and a handful of EEZ rollups, so the cap must comfortably
// fit a typical multi-chain server without hitting the "table full"
// warning. The cost is negligible (16 × sizeof(fork_schedule_entry_t) ≈
// 640 B of BSS); the cap still catches a runaway allocation from a bug
// that cycles through forged chain ids.
#define FORK_SCHEDULE_CACHE_MAX 16

// Fixed on-disk blob layout (little-endian). We write exactly `C4_FORK_MAX`
// uint64 epochs so the blob size does not depend on the Beacon response.
// Fields:
//   [0..1)   version byte (currently 1)
//   [1..2)   highest observed fork id (may be > `C4_FORK_MAX`)
//   [2..4)   number of uint64 epoch slots following (must be `C4_FORK_MAX`)
//   [4..12)  `fetched_at_ms` (little-endian uint64)
//   [12..)   `C4_FORK_MAX` little-endian uint64 epochs (slot n = activation
//            epoch of fork id n+1; `NOT_ASSIGNED_YET` marks unscheduled)
#define FORK_SCHEDULE_BLOB_VERSION    1
#define FORK_SCHEDULE_BLOB_HEADER_LEN 12
#define FORK_SCHEDULE_BLOB_EPOCH_LEN  ((size_t) (C4_FORK_MAX) * 8)
#define FORK_SCHEDULE_BLOB_TOTAL_LEN  (FORK_SCHEDULE_BLOB_HEADER_LEN + FORK_SCHEDULE_BLOB_EPOCH_LEN)

// A published overlay entry. `fork_epochs` is always `(C4_FORK_MAX + 1)`
// uint64 slots: `C4_FORK_MAX` epoch entries followed by `FORKS_END`. A
// published pointer is never mutated: a refresh allocates a fresh array and
// swaps the pointer in a single store. The replaced pointer is intentionally
// leaked in production code (small, documented); `c4_fork_schedule_cache_reset`
// is the only place that frees the array and is reserved for tests.
//
// `unavailable_until_ms` is the negative-cache deadline: when a Beacon
// fetch fails (parse error, HTTP error, missing URL) `is_fresh` reports
// `true` until this instant even without a usable overlay, so the RPC
// path falls back to the built-in `spec->fork_epochs` for a short window
// instead of re-firing the broken request on every `c4_rpc_execute`.
typedef struct {
  chain_id_t      chain_id;             // 0 = slot unused
  const uint64_t* fork_epochs;          // owned, `FORKS_END`-terminated, read-mostly
  uint64_t        fetched_at_ms;        // monotonic enough for TTL purposes
  uint64_t        unavailable_until_ms; // negative-cache deadline (0 = inactive)
  uint8_t         highest_fork;         // highest fork id observed in a Beacon response (may be > C4_FORK_MAX)
  uint8_t         warned_future_fork;   // highest fork id already warned about this session (dedup across apply + load)
} fork_schedule_entry_t;

static fork_schedule_entry_t g_cache[FORK_SCHEDULE_CACHE_MAX] = {0};

// Returns the slot for `chain_id`, or NULL. Does not allocate.
//
// Rejects `chain_id == 0` explicitly: that value is the "slot unused"
// sentinel in `g_cache[]`, so a naive match would hand out whichever
// unused slot comes first and then leak the write through the caller.
// `obtain_slot` duplicates the same guard as a cross-file invariant.
static fork_schedule_entry_t* find_slot(chain_id_t chain_id) {
  if (chain_id == 0) return NULL;
  for (size_t i = 0; i < FORK_SCHEDULE_CACHE_MAX; i++) {
    if (g_cache[i].chain_id == chain_id) return &g_cache[i];
  }
  return NULL;
}

// Returns the slot for `chain_id`, creating it if a free slot is available.
// Returns NULL when the table is full (no eviction, logged once) or when
// `chain_id == 0` (that value is the "unused slot" sentinel, so storing
// it would collide with the find_slot scan). `c4_eth_register_chain`
// already rejects `chain_id == 0`, but this is a cross-file invariant
// that the module defends on its own entry point.
static fork_schedule_entry_t* obtain_slot(chain_id_t chain_id) {
  if (chain_id == 0) return NULL;
  fork_schedule_entry_t* slot = find_slot(chain_id);
  if (slot) return slot;
  for (size_t i = 0; i < FORK_SCHEDULE_CACHE_MAX; i++) {
    if (g_cache[i].chain_id == 0) {
      g_cache[i].chain_id = chain_id;
      return &g_cache[i];
    }
  }
  log_warn("fork_schedule_cache: table full, cannot track chain %l", (uint64_t) chain_id);
  return NULL;
}

// Allocates a fresh epochs array pre-filled with `NOT_ASSIGNED_YET` for
// every fork slot and terminated by `FORKS_END`. Size is
// `(C4_FORK_MAX + 1)` uint64. Used by the storage-reload path, which
// already carries a complete slot table.
static uint64_t* alloc_overlay_epochs(void) {
  uint64_t* buf = (uint64_t*) safe_calloc(C4_FORK_MAX + 1, sizeof(uint64_t));
  for (unsigned i = 0; i < C4_FORK_MAX; i++) buf[i] = NOT_ASSIGNED_YET;
  buf[C4_FORK_MAX] = FORKS_END;
  return buf;
}

// Allocates a fresh overlay pre-populated with the built-in activation
// epochs from `spec->fork_epochs`. Used by the Beacon-response path so
// that an endpoint that trims legacy forks (e.g. returns only Capella +
// Deneb) does not wipe the Altair / Bellatrix entries we already know
// are correct. The caller then overwrites each slot the Beacon payload
// actually reports. The `FORKS_END` terminator sits at position
// `C4_FORK_MAX`, independent of how long the built-in table is.
static uint64_t* alloc_overlay_epochs_from_builtin(const chain_spec_t* spec) {
  uint64_t* buf = alloc_overlay_epochs();
  if (!spec || !spec->fork_epochs) return buf;
  for (unsigned i = 0; i < C4_FORK_MAX; i++) {
    uint64_t e = spec->fork_epochs[i];
    if (e == FORKS_END) break; // built-in table may be shorter than C4_FORK_MAX
    buf[i] = e;                // tolerate NOT_ASSIGNED_YET: a shorter table is fine
  }
  return buf;
}

// Matches a 4-byte Beacon fork version against the chain's
// `fork_version_func` for `PHASE0..C4_FORK_MAX` and returns the matching
// fork id, or `C4_FORK_INVALID` when no fork matches.
static fork_id_t match_fork_version(const chain_spec_t* spec, const uint8_t version[4]) {
  if (!spec || !spec->fork_version_func) return C4_FORK_INVALID;
  uint8_t candidate[4] = {0};
  for (int f = 0; f <= (int) C4_FORK_MAX; f++) {
    spec->fork_version_func(spec->chain_id, (fork_id_t) f, candidate);
    if (memcmp(candidate, version, 4) == 0) return (fork_id_t) f;
  }
  return C4_FORK_INVALID;
}

// Publishes `epochs` as the current overlay for `slot`. The caller passes
// ownership of `epochs` (heap-allocated by `alloc_overlay_epochs`). A
// previously published pointer is NOT freed here: a concurrent reader may
// still be walking it. `c4_fork_schedule_cache_reset` performs the one
// global cleanup allowed (tests only).
//
// Write ordering matters even on strongly-ordered x86: `is_fresh` reads
// `fetched_at_ms` AFTER it sees a non-NULL `fork_epochs`, so update the
// age metadata BEFORE publishing the pointer. On weakly-ordered CPUs the
// bare stores are still insufficient (no release/acquire fence between
// the array initialisation and the pointer publish); the module
// documents this limitation as a known gap.
// TODO(fork_schedule_cache, multi-thread): upgrade `fork_epochs` /
// `fetched_at_ms` / `unavailable_until_ms` to `_Atomic` with explicit
// `memory_order_release` on the publish and `memory_order_acquire` on
// the read side once we can rely on `<stdatomic.h>` on every embedded
// target.
static void publish_overlay(fork_schedule_entry_t* slot, uint64_t* epochs,
                            uint8_t highest_fork, uint64_t fetched_at_ms) {
  slot->highest_fork         = highest_fork;
  slot->fetched_at_ms        = fetched_at_ms;
  slot->unavailable_until_ms = 0;      // a fresh overlay clears any negative cache
  slot->fork_epochs          = epochs; // single-store publish
}

// Writes the little-endian serialization of `slot` into `out` (must be at
// least `FORK_SCHEDULE_BLOB_TOTAL_LEN` bytes).
static void serialize_entry(const fork_schedule_entry_t* slot, uint8_t* out) {
  out[0] = FORK_SCHEDULE_BLOB_VERSION;
  out[1] = slot->highest_fork;
  out[2] = (uint8_t) (C4_FORK_MAX & 0xff);
  out[3] = (uint8_t) ((C4_FORK_MAX >> 8) & 0xff);
  uint64_to_le(out + 4, slot->fetched_at_ms);
  for (unsigned i = 0; i < C4_FORK_MAX; i++)
    uint64_to_le(out + FORK_SCHEDULE_BLOB_HEADER_LEN + i * 8, slot->fork_epochs[i]);
}

// Validates a stored blob. Returns true and fills `*highest`, `*fetched`
// and `*epochs_out` (newly allocated overlay array) on success. On failure
// leaves the outputs untouched.
static bool deserialize_entry(bytes_t blob, uint8_t* highest, uint64_t* fetched, uint64_t** epochs_out) {
  if (blob.len != FORK_SCHEDULE_BLOB_TOTAL_LEN) return false;
  if (blob.data[0] != FORK_SCHEDULE_BLOB_VERSION) return false;
  uint16_t count = (uint16_t) (blob.data[2] | ((uint16_t) blob.data[3] << 8));
  if (count != (uint16_t) C4_FORK_MAX) return false;

  uint64_t* epochs = alloc_overlay_epochs();
  for (unsigned i = 0; i < C4_FORK_MAX; i++)
    epochs[i] = uint64_from_le(blob.data + FORK_SCHEDULE_BLOB_HEADER_LEN + i * 8);

  *highest    = blob.data[1];
  *fetched    = uint64_from_le(blob.data + 4);
  *epochs_out = epochs;
  return true;
}

// Writes the current `slot` to the storage plugin under `forksched_<chain_id>`.
// Best-effort: a missing storage backend is silently ignored (identical to
// how `c4_set_chain_state` treats it). The key format (`"forksched_<decimal>"`)
// is safe by construction, but we still run it through
// `c4_storage_name_is_safe` to match the project convention and to protect
// against a future `%l` format-spec change.
static void persist_slot(const fork_schedule_entry_t* slot) {
  storage_plugin_t storage = {0};
  c4_get_storage_config(&storage);
  if (!storage.set) return;

  uint8_t buf[FORK_SCHEDULE_BLOB_TOTAL_LEN] = {0};
  serialize_entry(slot, buf);

  char key[64] = {0};
  sbprintf(key, "forksched_%l", (uint64_t) slot->chain_id);
  if (!c4_storage_name_is_safe(key)) return;
  storage.set(key, bytes(buf, FORK_SCHEDULE_BLOB_TOTAL_LEN));
}

// Emits a warning when the Beacon node reports forks beyond the local
// build's `C4_FORK_MAX`. Called from both the Beacon-response path and
// the storage-reload path. De-duplicated per `(slot, highest_fork)`
// so an operator who cannot update colibri does not see the same
// warning repeated at every restart and every 24h refresh — the
// warning fires at most once per raised `highest_fork` for the life
// of the process.
//
// Distinguishes two subtypes so the log message is honest:
//   - highest_fork == C4_FORK_MAX + 1 is the "unknown version" sentinel
//     set when the Beacon response contained a `current_version` that
//     did not match any `fork_version_func` output (the fork id itself
//     is NOT 9, we just saw a version we cannot name).
//   - highest_fork > C4_FORK_MAX + 1 means the Beacon node genuinely
//     advertises a fork id higher than this build knows about.
static void warn_on_future_fork(fork_schedule_entry_t* slot, chain_id_t chain_id,
                                uint8_t highest_fork, const char* origin) {
  if (highest_fork <= (uint8_t) C4_FORK_MAX) return;
  if (slot && slot->warned_future_fork >= highest_fork) return; // already reported
  if ((unsigned) highest_fork == (unsigned) C4_FORK_MAX + 1u) {
    log_warn("fork_schedule_cache: %s for chain %l mentions a fork version this build does not recognise; please update colibri",
             origin, (uint64_t) chain_id);
  }
  else {
    log_warn("fork_schedule_cache: %s reports fork id %d for chain %l but this build only supports up to %d; please update colibri",
             origin, (int) highest_fork, (uint64_t) chain_id, (int) C4_FORK_MAX);
  }
  if (slot) slot->warned_future_fork = highest_fork;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

const uint64_t* c4_fork_schedule_cache_overlay(chain_id_t chain_id) {
  fork_schedule_entry_t* slot = find_slot(chain_id);
  if (!slot) return NULL;
  return slot->fork_epochs; // single-load, caller copies to a local
}

bool c4_fork_schedule_cache_is_fresh(chain_id_t chain_id, uint64_t now_ms) {
  fork_schedule_entry_t* slot = find_slot(chain_id);
  if (!slot) return false;
  // Negative cache: a recent failed fetch keeps `is_fresh` true until
  // the cooldown elapses so the RPC path stops hammering the broken
  // endpoint every iteration. The overlay itself may still be NULL
  // during the cooldown (that is the whole point — fall back to the
  // built-in table rather than loop).
  if (slot->unavailable_until_ms && now_ms < slot->unavailable_until_ms)
    return true;
  if (!slot->fork_epochs) return false;
  if (slot->fetched_at_ms == 0) return false;
  // Guard against a wallclock that jumped backwards: treat any `now_ms`
  // earlier than `fetched_at_ms` as "fresh" so we neither spam the Beacon
  // node nor underflow the subtraction.
  if (now_ms < slot->fetched_at_ms) return true;
  // Guard against a wallclock that jumped far forward (e.g. a battery-less
  // device booting without NTP). A bogus `fetched_at_ms` set during that
  // window could otherwise keep `is_fresh` true forever.
  if (slot->fetched_at_ms > now_ms + C4_FORK_SCHEDULE_MAX_AGE_MS) return false;
  return (now_ms - slot->fetched_at_ms) < C4_FORK_SCHEDULE_MAX_AGE_MS;
}

// Rejects an array of epoch slots that violates the ordering assumption of
// `c4_chain_fork_id` (`fork_epochs[0] <= fork_epochs[1] <= ...` where both
// neighbours are below `FORKS_END`). Sentinel-valued slots (`FORKS_END`
// / `NOT_ASSIGNED_YET`) are tolerated anywhere, as they represent
// unscheduled forks. Returns true when the array is acceptable.
static bool epochs_look_sane(const uint64_t* epochs) {
  uint64_t prev      = 0;
  bool     have_prev = false;
  for (unsigned i = 0; i < C4_FORK_MAX; i++) {
    uint64_t e = epochs[i];
    // Anything >= FORKS_END is either a sentinel we never wrote or a
    // sentinel the Beacon input tried to smuggle past us. Treat it as
    // "unscheduled" rather than as an ordered value.
    if (e >= FORKS_END) continue;
    if (have_prev && e < prev) return false;
    prev      = e;
    have_prev = true;
  }
  return true;
}

bool c4_fork_schedule_cache_load_from_storage(chain_id_t chain_id) {
  storage_plugin_t storage = {0};
  c4_get_storage_config(&storage);
  if (!storage.get) return false;

  char key[64] = {0};
  sbprintf(key, "forksched_%l", (uint64_t) chain_id);
  if (!c4_storage_name_is_safe(key)) return false; // defensive; `chain_id` is host-supplied

  buffer_t buf = {0};
  if (!storage.get(key, &buf) || !buf.data.data || buf.data.len == 0) {
    buffer_free(&buf);
    return false;
  }

  uint8_t   highest = 0;
  uint64_t  fetched = 0;
  uint64_t* epochs  = NULL;
  bool      ok      = deserialize_entry(buf.data, &highest, &fetched, &epochs);
  buffer_free(&buf);
  if (!ok) return false;

  // Validate the on-disk payload with the same rules we apply to a fresh
  // Beacon response. A corrupted / tampered blob (filesystem attacker,
  // flaky disk) must not be able to poison the overlay.
  uint64_t now = current_unix_ms();
  if (!epochs_look_sane(epochs) || fetched > now + C4_FORK_SCHEDULE_MAX_AGE_MS) {
    safe_free(epochs);
    return false;
  }

  fork_schedule_entry_t* slot = obtain_slot(chain_id);
  if (!slot) {
    safe_free(epochs);
    return false;
  }
  publish_overlay(slot, epochs, highest, fetched);
  warn_on_future_fork(slot, chain_id, highest, "stored schedule");
  return true;
}

// Looks up the built-in activation epoch for `fork_id` without assuming
// that `spec->fork_epochs` is at least `C4_FORK_MAX` long. Built-in
// chain tables are terminated by `FORKS_END`, so we walk the table
// until we either land on the requested slot or hit the terminator.
//
// Semantics must match `fork_activation_epoch` in `chain_spec.c`:
// only `FORKS_END` ends the table, intermediate `NOT_ASSIGNED_YET`
// slots (unscheduled forks) are tolerated and the walk continues past
// them. A plain `>= FORKS_END` short-circuit would silently diverge from
// the main-path lookup once any built-in table gains a mid-table
// `NOT_ASSIGNED_YET` entry.
static uint64_t builtin_epoch_for(const chain_spec_t* spec, unsigned slot_idx) {
  if (!spec || !spec->fork_epochs) return NOT_ASSIGNED_YET;
  for (unsigned i = 0; i <= slot_idx; i++) {
    if (spec->fork_epochs[i] == FORKS_END) return NOT_ASSIGNED_YET;
  }
  uint64_t e = spec->fork_epochs[slot_idx];
  return (e >= FORKS_END) ? NOT_ASSIGNED_YET : e;
}

// Result of parsing one `epoch` field from a Beacon-API fork-schedule
// entry. Three outcomes, because the caller treats them very differently:
//
//   - PARSE_EPOCH_OK: `*out` holds a usable activation epoch. Caller
//     records it in the overlay slot.
//
//   - PARSE_EPOCH_UNSCHEDULED: the entry is a placeholder for a known
//     future fork that has no scheduled activation yet. The Ethereum
//     consensus-specs call this `FAR_FUTURE_EPOCH = 2^64 - 1` and every
//     major client (Lodestar, Prysm, Lighthouse) emits such a row for
//     the next not-yet-planned fork — it is NOT an error condition.
//     Caller skips the entry silently (no "unknown fork" warning, no
//     `highest_fork` bump) because the fork is simply not active.
//
//   - PARSE_EPOCH_INVALID: the token is malformed, negative, or lands
//     at a value we cannot safely store (`>= FORKS_END`, which would
//     collide with our in-array sentinels). Caller treats it as an
//     unknown-fork entry.
typedef enum {
  PARSE_EPOCH_OK          = 0,
  PARSE_EPOCH_UNSCHEDULED = 1,
  PARSE_EPOCH_INVALID     = 2,
} parse_epoch_result_t;

// Beacon-API fork-schedule JSON schema. Validated once per body in
// `c4_fork_schedule_cache_apply_beacon_response`; after that the loop
// can trust that `data` is an array of objects, each with a 0x-prefixed
// `current_version` hex string and an `epoch` string of decimal digits
// that fits into `uint64`. We DO NOT constrain `current_version` to a
// specific byte length here (`bytes` accepts any length) because the
// loop still needs to react to a wrong-length version with `continue`,
// not with a fatal "whole body invalid".
#define FORK_SCHEDULE_SCHEMA "{data:[{current_version:bytes,epoch:suint64}]}"

// `FAR_FUTURE_EPOCH` as serialised by the consensus-layer clients:
// `UINT64_MAX = 2^64 - 1 = 18446744073709551615` (20 decimal digits).
// Also the exact value of `NOT_ASSIGNED_YET`, so matching it means the
// Beacon node is telling us "fork exists in my config but has no
// activation scheduled yet" (common for Lodestar / Prysm / Lighthouse).
#define FAR_FUTURE_EPOCH_DECIMAL "18446744073709551615"

// Classifies an `epoch` field AFTER `json_validate("suint64")` has
// already accepted it. Pre-conditions guaranteed by the schema:
//   - `epoch_json` is a JSON STRING
//   - its content is `[0-9]+` with length in `[1, 20]`
//   - 20-digit tokens are `<= UINT64_MAX` (lexicographic check)
//
// This function only has to distinguish the three semantic cases:
//   - `PARSE_EPOCH_UNSCHEDULED` for the `FAR_FUTURE_EPOCH` placeholder,
//   - `PARSE_EPOCH_INVALID` for values that cannot fit into the overlay
//     without colliding with the internal `FORKS_END` sentinel,
//   - `PARSE_EPOCH_OK` for everything else, with `*out` set.
//
// 20-digit tokens other than `FAR_FUTURE_EPOCH` are refused up-front
// because `json_as_uint64` has an internal 20-byte stack buffer that
// truncates the token to 19 characters — a `>= FORKS_END` post-check
// on its return value would otherwise miss values like `FORKS_END`
// itself. In practice legitimate activation epochs are well below
// `10^18`, so no real network ever reaches the 20-digit branch.
static parse_epoch_result_t classify_validated_epoch(json_t epoch_json, uint64_t* out) {
  const char* tok     = epoch_json.start + 1;   // skip opening quote
  size_t      tok_len = (size_t) epoch_json.len - 2;

  if (tok_len == 20) {
    if (memcmp(tok, FAR_FUTURE_EPOCH_DECIMAL, 20) == 0) return PARSE_EPOCH_UNSCHEDULED;
    return PARSE_EPOCH_INVALID; // any other 20-digit value is >= 10^19 > FORKS_END
  }

  uint64_t epoch = json_as_uint64(epoch_json);
  if (epoch >= FORKS_END) return PARSE_EPOCH_INVALID; // safety net
  *out = epoch;
  return PARSE_EPOCH_OK;
}

bool c4_fork_schedule_cache_apply_beacon_response(chain_id_t chain_id, bytes_t response) {
  if (!response.data || response.len == 0) return false;
  // Cap the body up front so a hostile endpoint cannot stream a near-4 GiB
  // payload and overflow `response.len + 1` into a zero allocation.
  if (response.len > C4_FORK_SCHEDULE_MAX_BODY_BYTES) {
    // NOTE: project `bprintf` has its own format specifiers: `%l` = uint64,
    // `%d` = uint32. Plain `%u` would consume a `bytes_t` and crash.
    log_warn("fork_schedule_cache: beacon body for chain %l too large (%d bytes); dropping",
             (uint64_t) chain_id, (uint32_t) response.len);
    return false;
  }

  const chain_spec_t* spec = c4_eth_get_chain_spec(chain_id);
  if (!spec) return false;

  // Defensively copy into a NUL-terminated scratch: Beacon bodies arrive
  // via `data_request_t.response` which is a `bytes_t` (len + data) and
  // is not guaranteed to have a NUL beyond `len`. `json_parse` walks the
  // input looking for terminators; a missing NUL on a hostile / truncated
  // payload could otherwise read one byte past the end. The scratch
  // allocation is < 64 KiB (see body-size cap above) so the memory cost
  // is bounded.
  char* scratch = (char*) safe_malloc((size_t) response.len + 1);
  memcpy(scratch, response.data, response.len);
  scratch[response.len] = '\0';

  json_t root = json_parse(scratch);

  // Validate the whole structure in one pass. After this returns NULL:
  //   - `data` is a JSON array,
  //   - every entry is an object with `current_version` (a `0x`-prefixed
  //     hex string of some length) and `epoch` (a decimal digit string
  //     that fits into `uint64`, i.e. negatives, non-digits and values
  //     above `UINT64_MAX` are already rejected by the `suint64` type).
  // All remaining per-entry checks in the loop below are therefore pure
  // semantic concerns (byte length of the version, fork support in this
  // build, FAR_FUTURE_EPOCH placeholder, `>= FORKS_END` sentinel guard).
  const char* verr = json_validate(root, FORK_SCHEDULE_SCHEMA, "fork_schedule");
  if (verr) {
    log_warn("fork_schedule_cache: beacon body for chain %l rejected: %s",
             (uint64_t) chain_id, verr);
    safe_free((char*) verr);
    safe_free(scratch);
    return false;
  }

  json_t data    = json_get(root, "data");
  size_t entries = json_len(data);
  if (entries == 0 || entries > 64) { // defensive upper bound, see plan
    safe_free(scratch);
    return false;
  }

  // Merge semantics: start from the built-in table so a trimmed Beacon
  // response (e.g. a devnet that only reports Capella + Deneb) cannot
  // wipe the Altair / Bellatrix activations we shipped with. Each slot
  // the response actually mentions below overrides the built-in value.
  uint64_t* epochs             = alloc_overlay_epochs_from_builtin(spec);
  uint8_t   highest_fork       = 0;
  bool      saw_unknown_fork   = false;
  bool      any_slot_populated = false; // at least one Altair+ slot was written
  bool      any_known_mismatch = false;

  json_for_each_value(data, entry) {
    uint8_t  version[4]   = {0};
    buffer_t version_buf  = stack_buffer(version);
    // Schema guarantees `current_version` is a hex string, but not its
    // byte length. A version that is not exactly 4 bytes cannot match
    // any `fork_version_func` output and is quietly skipped.
    if (json_as_bytes(json_get(entry, "current_version"), &version_buf).len != 4)
      continue;

    uint64_t epoch = 0;
    switch (classify_validated_epoch(json_get(entry, "epoch"), &epoch)) {
      case PARSE_EPOCH_OK:
        break;
      case PARSE_EPOCH_UNSCHEDULED:
        // `FAR_FUTURE_EPOCH` placeholder: the Beacon node knows the fork
        // but has not scheduled an activation yet. Skip silently —
        // no warning, no `highest_fork` bump, no `saw_unknown_fork`.
        // Common case: Lodestar always emits such a row for the next
        // planned-but-undated fork (e.g. a Sepolia body with a Heze
        // entry at epoch 2^64-1 while the date is still being finalised).
        continue;
      case PARSE_EPOCH_INVALID:
      default:
        // Value sits above `FORKS_END` or in the 20-digit non-placeholder
        // band; treat like an unknown version. See H2 in the security review.
        saw_unknown_fork = true;
        continue;
    }

    fork_id_t fork = match_fork_version(spec, version);
    if (fork == C4_FORK_INVALID) {
      // Phase0 ("genesis") entries are often rendered with a fork version
      // that this build's `fork_version_func` cannot reproduce — e.g.
      // Sepolia emits `0x90000069` while our rule `0x6f + fork_id` would
      // generate `0x9000006f` for fork=0. Treat an unknown version at
      // `epoch == 0` as such a genesis-only artefact: no overlay slot,
      // no `saw_unknown_fork` flag, no warning. The cache never needs a
      // Phase0 version anyway (no fork_epochs slot, no fork_digest usage
      // beyond the initial handshake, which has its own path).
      if (epoch == 0) continue;
      // Version unknown to this build AND at a non-genesis epoch: that is
      // a real future fork we cannot assign to a slot. Record it so the
      // post-publish warning fires.
      saw_unknown_fork = true;
      continue;
    }

    if (fork == C4_FORK_PHASE0) {
      // Phase0 occupies no `fork_epochs` slot (activation at genesis). It
      // deliberately does NOT flip `any_slot_populated` — otherwise a
      // "Phase0-only" response would publish an all-`NOT_ASSIGNED_YET`
      // overlay that downgrades every lookup to pre-Altair for the full
      // TTL window. See H1 in the security review.
      continue;
    }

    // `fork_epochs[n]` activates fork id n+1. Slot index is therefore
    // `fork - 1`. The slot range is validated by the enum bound and the
    // array size above.
    unsigned slot_idx = (unsigned) fork - 1;
    if (slot_idx >= C4_FORK_MAX) {
      saw_unknown_fork = true;
      continue;
    }

    // Diagnose a drift against the built-in table: a change here means the
    // network activated a fork at a different epoch than the constant we
    // shipped with. The overlay still wins; the warning flags the
    // discrepancy once per publish. Walk the built-in table defensively
    // so a plugin-registered chain with a shorter `fork_epochs` array
    // cannot cause an out-of-bounds read (see M6 in the security review).
    uint64_t builtin = builtin_epoch_for(spec, slot_idx);
    if (builtin < FORKS_END && builtin != epoch && !any_known_mismatch) {
      log_warn("fork_schedule_cache: beacon reports fork %d at epoch %l for chain %l but built-in table has %l; overlay wins",
               (int) fork, epoch, (uint64_t) chain_id, builtin);
      any_known_mismatch = true;
    }

    epochs[slot_idx]   = epoch;
    any_slot_populated = true;
    if ((uint8_t) fork > highest_fork) highest_fork = (uint8_t) fork;
  }

  // Require at least one Altair+ slot to have been written. Without this
  // gate the cache would happily publish an empty / all-sentinel overlay
  // for any response that contains only Phase0, only unknown versions, or
  // only malformed entries — turning the DoS described in H1/H2 into a
  // single-request kill switch against the client.
  if (!any_slot_populated) {
    safe_free(epochs);
    safe_free(scratch);
    return false;
  }

  // `c4_chain_fork_id` assumes fork_epochs[] is non-decreasing across
  // populated slots. A Beacon response that reports the forks in the
  // wrong order (`Altair=100, Bellatrix=50`) would otherwise misclassify
  // every epoch between the two values. See H3 in the security review.
  if (!epochs_look_sane(epochs)) {
    log_warn("fork_schedule_cache: beacon response for chain %l is non-monotonic; dropping",
             (uint64_t) chain_id);
    safe_free(epochs);
    safe_free(scratch);
    return false;
  }

  if (saw_unknown_fork && highest_fork <= (uint8_t) C4_FORK_MAX)
    highest_fork = (uint8_t) C4_FORK_MAX + 1;

  fork_schedule_entry_t* slot = obtain_slot(chain_id);
  if (!slot) {
    safe_free(epochs);
    safe_free(scratch);
    return false;
  }

  uint64_t now_ms = current_unix_ms();
  publish_overlay(slot, epochs, highest_fork, now_ms);
  persist_slot(slot);
  warn_on_future_fork(slot, chain_id, highest_fork, "beacon");

  safe_free(scratch);
  return true;
}

void c4_fork_schedule_cache_mark_unavailable(chain_id_t chain_id, uint64_t now_ms) {
  fork_schedule_entry_t* slot = obtain_slot(chain_id);
  if (!slot) return;
  slot->unavailable_until_ms = now_ms + C4_FORK_SCHEDULE_NEGATIVE_TTL_MS;
}

void c4_fork_schedule_cache_reset(void) {
  for (size_t i = 0; i < FORK_SCHEDULE_CACHE_MAX; i++) {
    safe_free((void*) g_cache[i].fork_epochs);
    memset(&g_cache[i], 0, sizeof(g_cache[i]));
  }
}
