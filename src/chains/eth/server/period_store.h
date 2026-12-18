/*
 * Copyright 2025 corpus.core
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#ifndef C4_ETH_PERIOD_STORE_H
#define C4_ETH_PERIOD_STORE_H

#include "bytes.h"
#include "period_store_files.h"
#include "server.h"
#include "ssz.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Period-store filenames: C4_PS_* in period_store_files.h. */

#define HEADER_SIZE 112

// SSZ manifest definition: list of { period:uint64, filename:string (null-terminated), length:uint32 }.
extern const ssz_def_t C4_PERIOD_STORE_MANIFEST_ITEM_DEF[];
extern const ssz_def_t C4_PERIOD_STORE_MANIFEST_ITEM_CONTAINER;
extern const ssz_def_t C4_PERIOD_STORE_MANIFEST_LIST;

typedef struct {
  uint64_t  slot;
  bytes32_t root;
  uint8_t   header[HEADER_SIZE];
  bytes32_t parent_root;
} block_t;

/** Schedules verification of all block files needed for historical proofs. */
void     c4_ps_schedule_verify_all_blocks_for_historical();
/**
 * Verifies `blocks.ssz` of `target_period` against `historical_root.json` of
 * `hist_period` and writes `blocks_root.bin` on match.
 *
 * Used on period change to close `H-1` as soon as summaries for the new head
 * period exist, without waiting for a full `backfill_done()` sweep.
 *
 * @param hist_period period directory that holds `historical_root.json` (usually `H`)
 * @param target_period completed period to verify (usually `H-1`)
 */
void     c4_ps_schedule_verify_period(uint64_t hist_period, uint64_t target_period);

/** Returns whether initial period backfill has finished. */
bool     c4_ps_backfill_done();

/** Returns the slot where backfill started (for metrics/tests). */
uint64_t c4_ps_backfill_start_slot();

/**
 * Persists a beacon block into the period store and optionally triggers backfill.
 *
 * @param block block metadata and header bytes
 * @param run_backfill non-zero to schedule gap fill after write
 */
void     c4_ps_set_block(block_t* block, bool run_backfill);

/** Returns whether `{period}/{filename}` exists under the period store root. */
bool     c4_ps_file_exists(uint64_t period, const char* filename);

/** Schedules async fetch of LCU SSZ for `period` from the beacon API. */
void     c4_ps_schedule_fetch_lcu(uint64_t period);
/**
 * Kicks off a self-build for `period` (Gloas fork only) and persists the
 * resulting Beacon-API wire-format response into `{period}/lcu.ssz`.
 *
 * Best-effort fallback for when the beacon node returns an error / empty
 * response on `light_client/updates?start_period=P&count=1`. All failures
 * are logged and swallowed; the client-facing path can still fall back to a
 * live fetch via `c4_get_light_client_updates`.
 *
 * No-op on non-Gloas chains, without a period_store, without Beacon API
 * servers, or when the target file already exists.
 *
 * @param period the sync-committee period to build the LCU for.
 */
void     c4_ps_build_lcu(uint64_t period);

/** Schedules fetch of `historical_root.json` for `period`. */
void     c4_ps_schedule_fetch_historical_root(uint64_t period);

/** Creates `{period}/` under the store root if missing; returns allocated path string (caller frees). */
char*    c4_ps_ensure_period_dir(uint64_t period);

/** Builds ZK sync proof artifacts for `period` when ZK prover key is configured. */
void     c4_build_zk_sync_proof_data(uint64_t period);

/**
 * Returns whether `{period}/zk_proof.ssz` exists and was packed for the current guest,
 * i.e. its leading `vk_hash` equals `VK_PROGRAM_HASH`.
 *
 * A file packed before a guest rotation keeps the previous `vk_hash`; it must be
 * rebuilt instead of being treated as packed.
 *
 * @param period sync-committee period whose packed ZK sync data is checked
 * @return true when the file exists and its `vk_hash` is the pinned program hash
 */
bool     c4_ps_zk_proof_ssz_is_current(uint64_t period);

// ---- Blocks root verification marker (`C4_PS_BLOCKS_ROOT_BIN`) ----
//
// The file is written after a period's blocks_root is verified against
// historical summaries. We expose the latest verified period/timestamp for monitoring.

/**
 * Initializes blocks_root verification stats from existing period_store artifacts.
 *
 * Intended to be called on server startup (master only) to avoid zero timestamps
 * after restarts.
 */
void c4_ps_blocks_root_init_from_store(void);

/**
 * Returns the most recent period that has `C4_PS_BLOCKS_ROOT_BIN` present.
 */
uint64_t c4_ps_blocks_root_last_verified_period(void);

/**
 * Returns the mtime of the most recent `C4_PS_BLOCKS_ROOT_BIN` (seconds since epoch).
 */
uint64_t c4_ps_blocks_root_last_verified_timestamp_seconds(void);

// Initializes the in-memory period directory index (lazy). Safe to call multiple times.
void c4_ps_period_index_init_if_needed(void);

// Marks a period directory as existing in the local period_store.
// Intended to be called when the server creates (or ensures) a period directory.
void c4_ps_period_index_on_period_dir(uint64_t period);

// Returns true if the initial scan detected gaps in the period directory sequence.
// If gaps exist, this is considered a critical data integrity issue.
bool c4_ps_period_index_has_gaps(void);

// Fast path for the common case: no gaps in the period directory sequence.
// Returns true and sets [first_period,last_period] to the contiguous range of known periods
// starting at start_period (clamped to the known range), or returns false if there are no periods.
bool c4_ps_period_index_get_contiguous_from(uint64_t start_period, uint64_t* first_period, uint64_t* last_period);

// Triggers a best-effort full-sync for a slave instance.
// The implementation is non-blocking and uses the master period_store endpoint.
void c4_ps_full_sync_on_checkpoint(uint64_t finalized_period);

/**
 * Callback for delivering concatenated LightClientUpdates (SSZ bytes).
 *
 * @param user_data Opaque pointer given to the request function
 * @param updates   Concatenated SSZ bytes of updates (caller takes ownership and must free updates.data)
 * @param error     Optional error message (owned by caller; NULL on success)
 */
typedef void (*light_client_cb)(void* user_data, bytes_t updates, char* error);

/**
 * Called on each new head to persist block root and 112-byte header at the slot position.
 * Safe against reorgs by overwriting the slot index within the current period.
 *
 * @param slot       Beacon slot number
 * @param block_root 32-byte root
 * @param header112  112-byte serialized header (slot, proposer_index, parent_root, state_root, body_root)
 */
void c4_period_sync_on_head(uint64_t slot, const uint8_t block_root[32], const uint8_t header112[112]);

/**
 * Reports whether one Beacon API light-client update body may be stored as `lcu.ssz`.
 *
 * The body is the `light_client/updates` wire format for a single update: 8-byte
 * little-endian payload length, 4-byte fork digest, then `LightClientUpdate` SSZ.
 * It is cacheable when it decodes for `chain_id`, `attestedHeader.beacon.slot` falls
 * in `period`, `finalizedHeader.beacon.slot` is not zero, and both the
 * `nextSyncCommittee` proof and the `finalizedHeader.beacon` proof reconstruct
 * `attestedHeader.beacon.stateRoot`. A zero finalized header is what the beacon
 * serves before same-period finality exists; the verifier rejects that proof.
 *
 * @param chain_id Chain whose fork digest and state gindices are used.
 * @param wire     One update body. Not retained.
 * @param period   Sync-committee period this body would be stored under.
 * @return `true` when the body may be written to the period cache.
 */
bool c4_ps_lcu_wire_is_cacheable(chain_id_t chain_id, bytes_t wire, uint64_t period);

/**
 * Assemble LightClientUpdates from cache for a contiguous range of periods.
 * Missing periods are fetched from Beacon API and saved to cache as `C4_PS_LCU_SSZ`.
 * A cached body that fails `c4_ps_lcu_wire_is_cacheable` is deleted and treated as
 * missing. The callback receives the updates concatenated in period order.
 *
 * @param user_data Passed to callback
 * @param period    Start period
 * @param count     Number of consecutive periods
 * @param cb        Completion callback
 */
void c4_get_light_client_updates(void* user_data, uint64_t period, uint32_t count, light_client_cb cb);

/**
 * Handles the period store request.
 *
 * @param r The single request to handle.
 * @return True if the request was handled, false otherwise.
 */
bool c4_handle_period_store(single_request_t* r);

/**
 * Syncs the period store on a finalized checkpoint.
 *
 * Fetches `lcu.ssz` for the checkpoint period and, when missing, for the previous
 * period as well. The previous period is complete by then, so the beacon's best
 * update includes same-period finality.
 *
 * @param slot The slot of the checkpoint.
 */
void c4_period_sync_on_checkpoint(uint64_t slot);

#ifdef __cplusplus
}
#endif

#endif /* C4_ETH_PERIOD_STORE_H */
