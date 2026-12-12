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

#ifndef chain_spec_h__
#define chain_spec_h__

#ifdef __cplusplus
extern "C" {
#endif

#include "chains.h"
#include "common.h"
#include "json.h"
#include "ssz.h"

typedef enum {
  C4_FORK_PHASE0    = 0,
  C4_FORK_ALTAIR    = 1,
  C4_FORK_BELLATRIX = 2,
  C4_FORK_CAPELLA   = 3,
  C4_FORK_DENEB     = 4,
  C4_FORK_ELECTRA   = 5,
  C4_FORK_FULU      = 6,
  C4_FORK_GLOAS     = 7,
  C4_FORK_HEZE      = 8,
  C4_FORK_MAX       = C4_FORK_HEZE, // last regular fork; bump when adding the next

  C4_FORK_INVALID = -1
} fork_id_t;

// functionpointer for a function calculating the fork version from chain_id, fork and target bytes
typedef void (*fork_version_func_t)(chain_id_t chain_id, fork_id_t fork, uint8_t* version);

// EIP-7892 (Blob Parameter Only) schedule entry. `activation_timestamp` is the
// EL block timestamp at which the fork's `BLOB_BASE_FEE_UPDATE_FRACTION` takes
// effect; per go-ethereum's `params/config.go` all post-Merge forks are
// timestamp-based (not block-based) because PoS aligns slots to real time.
// Tables are terminated by an entry with `activation_timestamp == 0`.
typedef struct {
  uint64_t activation_timestamp;
  uint64_t update_fraction;
} eth_blob_schedule_t;

// Consensus-layer BLOB_SCHEDULE entry (Fulu `get_blob_parameters` / `compute_fork_digest`).
// Distinct from `eth_blob_schedule_t`, which is the EL blob-base-fee table
// (timestamp + update_fraction). Terminated by `max_blobs_per_block == 0`
// because epoch 0 is a valid activation on genesis-at-Fulu devnets.
typedef struct {
  uint64_t epoch;
  uint64_t max_blobs_per_block;
} eth_blob_params_t;

// Per-chain configuration consumed by the verifier / prover. Instances live
// either in the static `chain_data[]` table (fully immutable, protected via
// the array being `static const`) or in the heap-backed runtime extras added
// through `c4_eth_register_chain`. Individual members intentionally do NOT
// carry `const` — writing through a struct-level `const` from the static
// table is still forbidden by the type of the surrounding array, while the
// runtime extras need to be assignable field-by-field without casting away
// qualifiers (which would be UB on genuinely `const` members).
typedef struct {
  chain_id_t                 chain_id;
  const uint64_t*            fork_epochs; // fork activation epochs, FORKS_END-terminated
  bytes32_t                  genesis_validators_root;
  bytes32_t                  zk_sync_keys_root;        // initial zk sync keys root
  int                        slots_per_epoch_bits;     // 5 = 32 slots per epoch
  int                        epochs_per_period_bits;   // 8 = 256 epochs per period
  uint64_t                   weak_subjectivity_epochs; // max epochs before checkpoint validation required
  fork_version_func_t        fork_version_func;
  const uint8_t*             fork_versions;               // optional: pointer to `(C4_FORK_MAX + 1) * 4` bytes; one 4-byte fork version per fork id (phase0 .. HEZE). NULL → use `fork_version_func`. Chains registered through `c4_eth_register_chain` set both: `fork_version_func = generic_fork_version` and this table.
  const eth_blob_schedule_t* blob_schedule;               // EIP-7892 blob schedule, DESCENDING by timestamp, {0,0}-terminated; NULL uses Cancun default
  uint64_t                   min_blob_base_fee;           // MIN_BLOB_BASE_FEE (`minBlobGasPrice`); 0 uses Ethereum's default (1 wei). Gnosis / Chiado use 1e9.
  const eth_blob_params_t*   blob_params;                 // CL BLOB_SCHEDULE, DESCENDING by epoch, {*,0}-terminated; NULL = empty
  uint64_t                   max_blobs_per_block_electra; // MAX_BLOBS_PER_BLOCK_ELECTRA; 0 uses Ethereum's default (9). Gnosis / Chiado use 2.
} chain_spec_t;

/**
 * Registers an additional `chain_spec_t` at runtime from a JSON description.
 *
 * Called via the generated `c4_register_chain(state, C4_CHAIN_TYPE_ETHEREUM,
 * data)` dispatcher. The JSON schema is validated inside the function; see
 * the public header `src/util/chains.h` for the reference layout. All inner
 * arrays (`fork_epochs`, `fork_versions`, `blob_schedule`, `blob_params`)
 * are copied onto the heap and owned by the registry for the lifetime of
 * the process; the caller may free its input immediately.
 *
 * @param state state collecting the error message on failure (must not be NULL)
 * @param data parsed JSON body with one chain description
 * @return true on success, false with `state->error` populated on failure
 */
bool c4_eth_register_chain(c4_state_t* state, json_t data);

/**
 * Resets the runtime-registered Ethereum chain specs.
 *
 * Only intended for tests: frees every heap-allocated side table owned by
 * entries previously added through `c4_eth_register_chain` and empties the
 * extras array. Built-in chains in `chain_data[]` are unaffected.
 */
void c4_eth_reset_chain_spec_registry(void);

bool      c4_chain_genesis_validators_root(chain_id_t chain_id, bytes32_t genesis_validators_root);
fork_id_t c4_chain_fork_id(chain_id_t chain_id, uint64_t epoch);

// Beacon `GET /eth/v1/config/fork_schedule`. The host prepends its beacon base URL.
#define C4_FORK_SCHEDULE_PATH "eth/v1/config/fork_schedule"

// A cached schedule older than this is fetched again. Mainnet publishes fork
// epochs weeks ahead; 24h is short enough for testnets that set an epoch late.
#define C4_FORK_SCHEDULE_MAX_AGE_MS (24ULL * 60ULL * 60ULL * 1000ULL)

// Storage key, one record per chain. `%l` is the full `chain_id_t`.
#define C4_FORK_SCHEDULE_STORAGE_KEY_FMT "fork_sched_%l"

/**
 * Returns true when the in-RAM beacon fork schedule for `chain_id` is present
 * and younger than `C4_FORK_SCHEDULE_MAX_AGE_MS`.
 *
 * A timestamp in the future counts as stale.
 *
 * @param chain_id chain whose schedule to inspect
 * @return true when a fresh RAM copy is installed
 */
bool c4_eth_fork_schedule_fresh(chain_id_t chain_id);

/**
 * Returns true when a beacon fork schedule for `chain_id` is installed in RAM,
 * including one that is older than `C4_FORK_SCHEDULE_MAX_AGE_MS`.
 *
 * @param chain_id chain whose schedule to inspect
 * @return true when a RAM copy is installed
 */
bool c4_eth_fork_schedule_loaded(chain_id_t chain_id);

/**
 * Loads the persisted fork schedule for `chain_id` into RAM.
 *
 * A fresh RAM copy is left in place. When `allow_stale` is false, a storage
 * record older than `C4_FORK_SCHEDULE_MAX_AGE_MS` is not installed. A missing
 * plugin, a bad version, or a non-monotonic table leaves RAM unchanged.
 * A stored far-future epoch does not clear a finite built-in epoch. A fresh
 * RAM schedule with a newer timestamp is not replaced.
 *
 * @param chain_id chain whose record to load
 * @param allow_stale true accepts a record of any age
 * @return true when RAM holds a schedule afterwards
 */
bool c4_eth_fork_schedule_load(chain_id_t chain_id, bool allow_stale);

/**
 * Parses a Beacon API `fork_schedule` body and installs it for `chain_id`.
 *
 * Finite beacon epochs replace the built-in table. A far-future epoch does not
 * clear a finite built-in epoch. A version this build does not know is dropped
 * and reported with `log_warn`. A non-monotonic result is rejected and the
 * previous RAM schedule stays. A fresh RAM schedule with a newer timestamp is
 * kept and this function returns false. Parsing uses only `body.len` bytes.
 *
 * @param chain_id chain the schedule belongs to
 * @param body JSON object `{"data":[...]}`, not necessarily NUL-terminated
 * @param fetched_at_ms Unix timestamp in milliseconds stored with the record
 * @return true when the schedule was installed
 */
bool c4_eth_fork_schedule_install_json(chain_id_t chain_id, bytes_t body, uint64_t fetched_at_ms);

/**
 * Drops every in-RAM beacon fork schedule.
 *
 * Persistent storage is left untouched. `c4_eth_reset_caches` calls this.
 */
void c4_eth_fork_schedule_clear_ram(void);

/**
 * Drops the in-RAM schedule for `chain_id` and deletes its storage record.
 *
 * @param chain_id chain whose schedule to remove
 */
void c4_eth_fork_schedule_drop(chain_id_t chain_id);

/**
 * Loads a beacon fork schedule into RAM before a proof is built or checked.
 *
 * A fresh RAM copy returns immediately. Otherwise a fresh storage record is
 * loaded. When neither is available, a `C4_DATA_TYPE_BEACON_API` GET of
 * `C4_FORK_SCHEDULE_PATH` is added and the function returns false so the host
 * can fill it. A failed or rejected response keeps the previous schedule
 * (stale RAM, else stale storage, else the built-in table) and returns true.
 * The verifier and the local prover share this request.
 *
 * @param state state that collects the beacon request
 * @param chain_id chain whose schedule to load
 * @return true when proof work may continue, false while the beacon request is in flight
 */
bool c4_eth_fork_schedule_ensure(struct c4_state* state, chain_id_t chain_id);

/**
 * Activation epoch of `fork` on `chain_id`.
 *
 * Uses the beacon schedule when one is loaded, otherwise the built-in table.
 * Phase0 returns 0. An unknown chain or a fork that is not on the schedule
 * returns `UINT64_MAX` (`NOT_ASSIGNED_YET`).
 *
 * @param chain_id chain whose schedule to read
 * @param fork fork id (`C4_FORK_PHASE0` .. `C4_FORK_MAX`)
 * @return activation epoch, or `UINT64_MAX` when the fork is not scheduled
 */
uint64_t c4_eth_fork_activation_epoch(chain_id_t chain_id, fork_id_t fork);
/**
 * Returns true if the chain has assigned an activation epoch to `fork`
 * (as opposed to leaving it unscheduled). Phase0 is genesis and always
 * returns false because it is not listed in `fork_epochs`.
 *
 * @param chain_id chain to inspect
 * @param fork fork id (Altair or later)
 * @return true if the fork is on the chain's schedule
 */
bool                c4_chain_schedules_fork(chain_id_t chain_id, fork_id_t fork);
const chain_spec_t* c4_eth_get_chain_spec(chain_id_t id);

/**
 * Reports whether the sync-period gap from `from_period` to `to_period` is
 * strictly longer than the chain's Weak Subjectivity Period.
 *
 * The gap is measured in epochs: `(to_period - from_period) << epochs_per_period_bits`.
 * Equality with `weak_subjectivity_epochs` is not exceeded. A NULL `spec`, or
 * `to_period <= from_period`, is not exceeded.
 *
 * Existing clients anchor prover-supplied sync data against checkpointz only when
 * this is true. A period difference of one (256 epochs on mainnet) is inside the
 * period (`weak_subjectivity_epochs` is 3682).
 *
 * @param spec chain spec supplying `epochs_per_period_bits` and `weak_subjectivity_epochs`
 * @param from_period newest sync period the client already trusts
 * @param to_period sync period the update would install
 * @return true when the epoch gap is greater than `weak_subjectivity_epochs`
 */
bool c4_eth_wsp_exceeded(const chain_spec_t* spec, uint64_t from_period, uint64_t to_period);

/**
 * Computes `hash_tree_root(ForkData(fork_version, genesis_validators_root))`
 * for `fork` on `spec`. Shared by domain calculation and `compute_fork_digest`.
 *
 * @param spec chain spec (genesis validators root and fork-version function)
 * @param fork fork whose 4-byte version is mixed into `ForkData`
 * @param out 32-byte fork-data root
 * @return true on success, false if `spec` is NULL or `fork` is out of range
 */
bool c4_eth_fork_data_root(const chain_spec_t* spec, fork_id_t fork, bytes32_t out);

/**
 * Computes the 4-byte `ForkDigest` for `fork` at its activation epoch
 * (`compute_fork_digest` from the Fulu consensus spec, including the
 * blob-parameter XOR once `epoch >= FULU_FORK_EPOCH`).
 *
 * @param chain_id chain whose spec, genesis validators root and blob params to use
 * @param fork fork whose version and activation epoch drive the digest
 * @param out 4-byte fork digest
 * @return true on success, false if the chain is unknown or `fork` is out of range
 */
bool c4_eth_compute_fork_digest(chain_id_t chain_id, fork_id_t fork, uint8_t out[4]);

/**
 * Resolves a 4-byte Beacon-API `ForkDigest` to the `fork_id_t` whose SSZ
 * type should be used to decode the following LightClientUpdate. BPO
 * digests map to the regular fork they sit on (Fulu / Gloas), not a
 * separate enum value. Unknown digests return `C4_FORK_INVALID`.
 *
 * @param chain_id chain whose cached digest table to search
 * @param digest 4-byte fork digest from the wire
 * @return matching fork, or `C4_FORK_INVALID`
 */
fork_id_t c4_eth_fork_from_digest(chain_id_t chain_id, const uint8_t digest[4]);

#define epoch_for_slot(slot, chain_spec)  ((slot) >> (chain_spec ? chain_spec->slots_per_epoch_bits : 5))
#define period_for_slot(slot, chain_spec) ((slot) >> (chain_spec ? (chain_spec->epochs_per_period_bits + chain_spec->slots_per_epoch_bits) : 13))

#define slot_for_epoch(epoch, chain_spec)   ((epoch) << (chain_spec ? chain_spec->slots_per_epoch_bits : 5))
#define slot_for_period(period, chain_spec) ((period) << (chain_spec ? (chain_spec->epochs_per_period_bits + chain_spec->slots_per_epoch_bits) : 13))

inline static bool is_gnosis_chain(chain_id_t chain_id) {
  return chain_id == C4_CHAIN_GNOSIS || chain_id == C4_CHAIN_GNOSIS_CHIADO;
}

/**
 * Returns the generalized index of `current_sync_committee` within `BeaconState` for the fork active at `slot`.
 *
 * The gindex depends on the BeaconState layout, which changes with each fork:
 * - Deneb:   54
 * - Electra: 86 (Fulu keeps the Electra layout for these fields)
 * - Gloas:   2945 (BeaconState becomes a `ProgressiveContainer`)
 *
 * @param chain_id Chain identifier used to look up fork epochs
 * @param slot Beacon slot; used to derive the epoch and thus the active fork
 * @return Generalized index used to build/verify the sync-committee Merkle proof
 */
gindex_t c4_current_sync_committee_gindex(chain_id_t chain_id, uint64_t slot);

/**
 * Returns the generalized index of `next_sync_committee` (the SyncCommittee
 * container) within `BeaconState` for the fork active at `slot`.
 *
 * That leaf is `hash(pubkeys_root, aggregatePubkey_root)`, not the 512-key
 * vector. ZK sync proofs prove `.pubkeys` (left child, gindex `* 2`).
 *
 * The gindex depends on the BeaconState layout:
 * - Deneb:   55
 * - Electra: 87 (Fulu keeps the Electra layout for these fields)
 * - Gloas:   2946
 *
 * @param chain_id Chain identifier used to look up fork epochs
 * @param slot Beacon slot; used to derive the epoch and thus the active fork
 * @return Generalized index used to build/verify the next-sync-committee Merkle proof
 */
gindex_t c4_next_sync_committee_gindex(chain_id_t chain_id, uint64_t slot);

/**
 * Returns the generalized index of `finalized_checkpoint.root` within `BeaconState` for the fork active at `slot`.
 *
 * The gindex depends on the BeaconState layout:
 * - Deneb:   105
 * - Electra: 169 (Fulu keeps the Electra layout for these fields)
 * - Gloas:   735
 *
 * @param chain_id Chain identifier used to look up fork epochs
 * @param slot Beacon slot; used to derive the epoch and thus the active fork
 * @return Generalized index used to build/verify the finality Merkle proof
 */
gindex_t c4_finalized_root_gindex(chain_id_t chain_id, uint64_t slot);

/**
 * Returns the generalized index of `current_justified_checkpoint.root` within `BeaconState` for the fork active at `slot`.
 *
 * The field sits immediately before `finalized_checkpoint`, so the root is two positions to the left of `c4_finalized_root_gindex` and the branch has the same depth:
 * - Deneb:   103
 * - Electra: 167 (Fulu keeps the Electra layout for these fields)
 * - Gloas:   733
 *
 * A `"safe"` request verifies `signatureFinalized` against this index. A `"finalized"` request keeps `c4_finalized_root_gindex`. The proof does not store the index.
 *
 * @param chain_id Chain identifier used to look up fork epochs
 * @param slot Beacon slot; used to derive the epoch and thus the active fork
 * @return Generalized index used to build/verify the justified-checkpoint Merkle proof
 */
gindex_t c4_current_justified_root_gindex(chain_id_t chain_id, uint64_t slot);

/**
 * Returns the generalized index of the `historical_summaries` field within `BeaconState`
 * for the fork active at `slot`.
 *
 * `historical_summaries` is field 27 of `BeaconState` (unchanged since Capella). EIP-7688
 * deliberately keeps it as a classical `List[HistoricalSummary, HISTORICAL_ROOTS_LIMIT]`
 * so existing verifiers can continue to prove against the same list `hash_tree_root`. Only
 * the outer embedding changes with Gloas, where `BeaconState` becomes a `ProgressiveContainer`:
 * - Capella/Deneb: 32 + 27 = 59
 * - Electra/Fulu:  64 + 27 = 91
 * - Gloas:         2950 (progressive chunk gindex of field 27, mixed under active_fields)
 *
 * @param chain_id Chain identifier used to look up fork epochs
 * @param slot Beacon slot; used to derive the epoch and thus the active fork
 * @return Generalized index of the `historical_summaries` list root within `BeaconState`
 */
gindex_t c4_historical_summaries_gindex(chain_id_t chain_id, uint64_t slot);

/**
 * Returns the generalized index within `BeaconBlockBody` of the leaf that the
 * CL block-hash proof (`ETH_CL_HEADER_PROOF`) anchors against for the fork active
 * at `slot`. Both the prover (when building the branch) and the verifier (when
 * checking it) resolve the gindex through this helper, so the leaf position is
 * bound and cannot be swapped out by a crafted proof.
 *
 * The leaf differs by fork -- both anchors are "safe" in the sense that they
 * require the signed head to be canonical, but they identify different EL blocks:
 * - Deneb / Electra / Fulu: `execution_payload.block_hash` (gindex 812).
 *   Proves the EL block of the CURRENT beacon slot.
 * - Gloas (EIP-7732): `signed_execution_payload_bid.message.parent_block_hash`
 *   (gindex 2856). Under ePBS the current-slot payload is not yet executed at
 *   proposal time; the bid instead commits to the PARENT (head-1) EL block.
 *
 * @param chain_id chain identifier (drives chain spec + fork lookup)
 * @param slot beacon slot; drives the active fork
 * @return generalized index of the EL block-hash leaf inside `BeaconBlockBody`,
 *         or 0 if the fork is unknown / no CL block proof is defined
 */
gindex_t c4_execution_block_hash_gindex(chain_id_t chain_id, uint64_t slot);

/**
 * Computes the expected combined generalized index for a historic-direct block
 * inclusion proof: target `block_root` -> `HistoricalSummary.block_summary_root`
 * -> `historical_summaries` list root -> `BeaconState` root.
 *
 * This is the single source of truth for what a well-formed
 * `HISTORIC_PROOF_DIRECT` MUST hash against. Both the prover (when building the
 * proof) and the verifier (when validating it) resolve the gindex through this
 * helper -- so a proof cannot smuggle in a chosen gindex that happens to point
 * at some other `bytes32` position in the `BeaconState` tree (e.g. `block_roots`,
 * `state_roots`, `latest_block_header.parent_root`, ...).
 *
 * @param chain_id chain identifier (drives chain spec + fork lookup)
 * @param block_slot slot of the block being proven; drives `summary_idx` and `block_idx`
 * @param state_slot slot of the state whose root the proof terminates in; drives
 *                   the fork-dependent `summaries_gidx` (91 pre-Gloas, 2950 from Gloas)
 * @return combined gindex, or 0 if no historic-direct proof is possible for
 *         `block_slot` (chain unknown, Capella not scheduled, or block predates Capella)
 */
gindex_t c4_historic_block_gindex(chain_id_t chain_id, uint64_t block_slot, uint64_t state_slot);

#ifdef __cplusplus
}
#endif

#endif
