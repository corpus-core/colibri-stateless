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

#ifndef C4_BEACON_H
#define C4_BEACON_H

#include "../util/json.h"
#include "../util/ssz.h"
#include "../util/version.h"
#include "cl_req.h"
#include "header_cache.h"
#include "prover.h"
#include <stdbool.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FINALITY_KEY "FinalityRoots"
// beacon block including the relevant parts for the proof

typedef struct {
  uint64_t  slot; // slot of the block
  bytes32_t root; // root of the block
} beacon_head_t;

typedef enum {
  C4_BLOCK_PROOF_TYPE_NONE      = 0, // hybrid / cache: only `el_header` is set, and `el_body` if requested
  C4_BLOCK_PROOF_TYPE_BEACON    = 1, // `beacon` is set; a consensus-layer block proof can be built
  C4_BLOCK_PROOF_TYPE_SEQUENCER = 2, // `sequencer` is set
  C4_BLOCK_PROOF_TYPE_EEZ       = 3, // `eez` is set; the block hash is proven by an L1 account proof, or by an `eip2935` proof on top of it
} c4_block_proof_type_t;

// Which `signatureFinalized` branch a request wants. `NONE` is also an older client
// that still receives the plain `signature` header proof. `"finalized"` and `"safe"`
// cannot both apply.
typedef enum {
  C4_BLOCK_CHECKPOINT_NONE      = 0,
  C4_BLOCK_CHECKPOINT_FINALIZED = 1, // tag is "finalized"; branch is `finalized_checkpoint.root`
  C4_BLOCK_CHECKPOINT_SAFE      = 2, // tag is "safe"; same container, branch is `current_justified_checkpoint.root`
} c4_block_checkpoint_t;

typedef struct {
  bytes_t   block_hash_branch;        // merkle branch from execution blockHash to the CL body root
  uint64_t  block_hash_branch_gindex; // gindex of that branch
  bytes32_t cl_body_root;             // hash tree root of the beacon body
  ssz_ob_t  cl_header;                // beacon block header
  ssz_ob_t  cl_body;                  // beacon block body
  ssz_ob_t  sync_aggregate;           // sync aggregate that signs this (or the parent) block
  bytes32_t sign_parent_root;         // parentRoot of the block that carries the signature
  bytes32_t data_block_root;          // block root of the data block
} eth_block_beacon_t;

// Inputs of an `eip2935` block proof (see `c4_eth_add_eip2935_proof`). Both fields are unset
// when the block is proven directly.
typedef struct {
  bytes_t newer_header;  // RLP header of the newer block whose state holds the hash of the block
  json_t  history_proof; // `eth_getProof` of the EIP-2935 history contract at the newer block (`c4_eth_get_eip2935_proof`); only set with `newer_header`
} eth_block_eip2935_t;

typedef struct {
  bytes_t payload;   // OP preconf payload (no signature), or the Arbitrum `arbFeedProof` container; borrowed from the request
  bytes_t signature; // 65-byte sequencer signature, borrowed from the request
  // Set when the requested block is older than the signed head and is nested in an `eip2935` proof.
  // Both fields stay unset when `payload` itself is the requested block (OP, and Arbitrum `latest`).
  eth_block_eip2935_t history;
} eth_block_sequencer_t;

// Further EEZ block proofs (blocks newer than the L1 anchor or older than the EIP-2935
// window) add their fields here.
typedef struct {
  ssz_ob_t            account;   // L1 `EthAccountProof` of the EEZ proxy storage slot, borrowed from the L1 prover response
  ssz_ob_t            sync_data; // `sync_data` of the L1 prover response (selected union variant, may be `none`), borrowed
  eth_block_eip2935_t history;   // only set for a block older than the anchor (`eip2935` proof): `newer_header` is the RLP header of the anchor
} eth_block_eez_t;

typedef struct {
  c4_block_proof_type_t proof_type; // which side of the union is valid
  // Not part of the cache: cleared before the store, written after it, and overwritten on every hit.
  c4_block_checkpoint_t checkpoint;
  bytes_t               el_header;     // RLP-serialized execution-layer header
  ssz_ob_t              el_body;       // execution payload, or at least transactions + withdrawals
  bytes32_t             el_block_hash; // keccak(el_header)
  uint64_t              slot;          // beacon slot, or EL block number when no CL header exists
  union {
    eth_block_beacon_t    beacon;
    eth_block_sequencer_t sequencer;
    eth_block_eez_t       eez;
  };
} eth_block_t;

/**
 * Selects the finalized-header proof for a prover client version.
 *
 * Only versions newer than 3.1.1 get `signatureFinalized`. Older 3.x clients keep
 * the plain `signature` header proof so their verifier can still parse it.
 * Clients below 3.0.0 never reach this prover: the server forwards them to the
 * legacy prover. A local proof uses the same build for prover and verifier.
 *
 * @param version `prover_ctx_t.version`
 * @return `true` when a finalized request must be proven with `signatureFinalized`
 */
static inline bool c4_prover_uses_signature_finalized(uint32_t version) {
  return version > c4_version_number(3, 1, 1);
}

/**
 * Selects the safe-header proof for a prover client version.
 *
 * Versions newer than 3.1.2 prove `"safe"` with the same `signatureFinalized`
 * container as `"finalized"`, but the branch is `current_justified_checkpoint.root`.
 * A 3.1.2 verifier always checks that container at the finalized gindex, so it
 * still receives the plain `signature` header proof.
 *
 * @param version `prover_ctx_t.version`
 * @return `true` when a safe request must be proven with `signatureFinalized`
 */
static inline bool c4_prover_uses_signature_safe(uint32_t version) {
  return version > c4_version_number(3, 1, 2);
}

/**
 * Oldest client version that pins the `VK_PROGRAM_HASH` of the guest program this
 * prover serves ZK sync proofs for.
 *
 * Bump it in the same release that rotates the guest program (see
 * `src/chains/eth/zk_proof/HOWTO.md`). A client below it pins an older program hash
 * and would reject the current Groth16 proof.
 */
#define C4_ZK_SYNC_MIN_CLIENT_VERSION c4_version_number(3, 2, 5)

/**
 * Decides whether a requesting client can verify the ZK sync proofs of this prover.
 *
 * A server clears `C4_PROVER_FLAG_ZK_PROOF` for clients below
 * `C4_ZK_SYNC_MIN_CLIENT_VERSION`. Such a client is then served like a client that
 * did not ask for a ZK proof: light client updates, a `CheckpointProof` bootstrap
 * when the weak subjectivity period is exceeded, or no sync data at all for an empty
 * client, which then bootstraps from its own checkpointz anchor. Version 0 (unknown)
 * is treated as too old.
 *
 * @param version `prover_ctx_t.version` (the requesting client's version)
 * @return `true` when the client may receive `ZKSyncData`
 */
static inline bool c4_prover_client_accepts_zk_sync(uint32_t version) {
  return version >= C4_ZK_SYNC_MIN_CLIENT_VERSION;
}

/**
 * Returns the checkpoint branch this prover request must build.
 *
 * `"finalized"` selects `C4_BLOCK_CHECKPOINT_FINALIZED` when `version` is newer
 * than 3.1.1. `"safe"` selects `C4_BLOCK_CHECKPOINT_SAFE` when `version` is newer
 * than 3.1.2; that proof uses the same `signatureFinalized` container, with the
 * branch of `current_justified_checkpoint.root`. A 3.1.2 verifier always checks
 * that container at the finalized gindex, so it still receives the plain
 * `signature` header proof. Any other tag does the same.
 *
 * @param version `prover_ctx_t.version`
 * @param block JSON block tag from the RPC arguments
 * @return the checkpoint the request names, or `C4_BLOCK_CHECKPOINT_NONE`
 */
static inline c4_block_checkpoint_t c4_prover_block_checkpoint(uint32_t version, json_t block) {
  if (block.type != JSON_TYPE_STRING || !block.start) return C4_BLOCK_CHECKPOINT_NONE;
  if (c4_prover_uses_signature_finalized(version) && block.len == 11 && strncmp(block.start, "\"finalized\"", 11) == 0)
    return C4_BLOCK_CHECKPOINT_FINALIZED;
  if (c4_prover_uses_signature_safe(version) && block.len == 6 && strncmp(block.start, "\"safe\"", 6) == 0)
    return C4_BLOCK_CHECKPOINT_SAFE;
  return C4_BLOCK_CHECKPOINT_NONE;
}

// :: Verified Header Cache
//
// The cache of verified headers lives in the verifier (`verifier/header_cache.h`,
// included above), since the verifier resolves `blockHash`-only block proofs from it.
// The prover uses the same cache for hybrid-mode header/execution reuse. The
// tag-to-block-hash mapping (`latest`/`safe`/`finalized` with TTLs) is prover-only
// and stays private to `prover/beacon_header.c`.

/**
 * Locates the signed beacon block and its parent for a `(sig_root, data_root)` pair.
 *
 * Used when the sync aggregate signs a parent header while the payload lives in a child block.
 *
 * @param ctx prover context
 * @param sig_root block root whose sync aggregate is used for verification
 * @param data_root block root of the block carrying execution data
 * @param sig_block output signed block for `sig_root`
 * @param data_block output signed block for `data_root`
 * @param data_root_result receives the resolved data block root (may differ from input when redirected)
 * @return `C4_PENDING`, `C4_SUCCESS`, or `C4_ERROR`
 */
c4_status_t c4_eth_get_signblock_and_parent(prover_ctx_t* ctx, bytes32_t sig_root, bytes32_t data_root, ssz_ob_t* sig_block, ssz_ob_t* data_block, bytes32_t data_root_result);

/**
 * Resolves an execution-layer block identifier into `eth_block_t`.
 * `proof_type` may be `BEACON` (default), `NONE` (hybrid / header cache),
 * `SEQUENCER` (OP preconf), or `EEZ` (L1 account proof of the EEZ proxy).
 * Callers must check `proof_type` before reading `.beacon`, `.sequencer`
 * or `.eez`.
 *
 * @param ctx prover context
 * @param block JSON block identifier
 * @param beacon_block output block
 * @return `C4_SUCCESS`, `C4_PENDING`, or `C4_ERROR`
 */
c4_status_t c4_beacon_get_block_for_eth(prover_ctx_t* ctx, json_t block, eth_block_t* beacon_block);

/**
 * Like `c4_beacon_get_block_for_eth`, but always requests the execution payload body
 * (transactions and withdrawals) in addition to the EL header.
 *
 * @param ctx prover context
 * @param block JSON block identifier
 * @param beacon_block output block with `el_body` populated when available
 * @return `C4_SUCCESS`, `C4_PENDING`, or `C4_ERROR`
 */
c4_status_t c4_beacon_get_block_for_eth_with_body(prover_ctx_t* ctx, json_t block, eth_block_t* beacon_block);

// :: Hybrid Mode (beacon_header.c)

/**
 * Resolves the block identifier and fetches/caches the verified block header
 * from the remote prover. Returns an `eth_block_t` with `proof_type = NONE`.
 *
 * Handles all block identifier formats: `"latest"`, `"safe"`, `"justified"`,
 * `"finalized"`, block hash (`0x...` 32 bytes), and block number (`0x...`).
 * Tag-based identifiers are cached with TTLs (latest ~ block_time/2,
 * safe ~ half epoch, finalized ~ one epoch).
 *
 * @param ctx prover context (must have `C4_PROVER_FLAG_HYBRID` set)
 * @param block JSON block identifier
 * @param beacon_block output: populated with EL header (and body if requested)
 * @return `C4_SUCCESS` when header is ready, `C4_PENDING` while waiting, `C4_ERROR` on failure
 */
c4_status_t c4_hybrid_get_block_for_eth(prover_ctx_t* ctx, json_t block, eth_block_t* beacon_block, bool with_body);

/**
 * Persists the process-global tag → block-hash cache (`latest` / `safe` / `finalized`)
 * via the configured `storage_plugin_t` under the key `header_tags_<chain_id>`.
 * The payload is the raw bytes of the tag cache array (fixed size), so the
 * consumer must be built with a matching layout. In-flight sentinels
 * (`fetching_since_ms`, `fetching_ctx`) are dropped on save because they are
 * only meaningful within a single process.
 *
 * No-op when no storage backend is configured.
 *
 * @param chain_id the chain whose tag cache should be persisted
 */
void c4_prover_header_tags_save(chain_id_t chain_id);

/**
 * Restores the tag cache from persistent storage (key `header_tags_<chain_id>`).
 * Rejects payloads that do not match the expected fixed size. In-flight
 * sentinels are always cleared on load so the fresh process starts without
 * any stale "fetching" state.
 *
 * @param chain_id the chain to load
 * @return true if a valid payload was found and applied
 */
bool c4_prover_header_tags_load(chain_id_t chain_id);

/**
 * Clears the in-process header-tag cache (`latest` / `safe` / `finalized`).
 *
 * Does not delete persisted `header_tags_<chain_id>` blobs from storage.
 */
void c4_prover_header_tags_clear(void);

#ifdef TEST
// Test-only introspection into the header-tag cache. Not part of the public API; only the
// unit tests link against these. The `tag` parameter is a raw index (0=LATEST, 1=SAFE,
// 2=FINALIZED) so tests do not need to import the private enum from beacon_header.c.
void c4_prover_header_tags_test_set(uint32_t tag, const uint8_t* hash, uint64_t block_number, uint64_t cached_at_ms);
void c4_prover_header_tags_test_get(uint32_t tag, uint8_t* hash_out, uint64_t* block_number_out, uint64_t* cached_at_ms_out);
bool c4_prover_header_tags_test_apply_write(uint32_t tag, uint64_t new_number, uint64_t now_ms, uint64_t ttl_ms);

// Drives the private `resolve_el_header_from_block` helper against a synthesized
// `blockHash`-variant proof. Only linked when `TEST=ON`.
c4_status_t c4_hybrid_test_resolve_block_hash(prover_ctx_t* ctx, const uint8_t* hash, bytes_t* el_header);
#endif

/**
 * Clones `header` with an overridden `body_root` for header-chain proofs.
 *
 * @param header source beacon header SSZ object
 * @param body_root new `bodyRoot` to embed in the clone
 * @return SSZ builder owning the new header; caller must free via `ssz_builder_free`
 */
ssz_builder_t c4_proof_add_header(ssz_ob_t header, bytes32_t body_root);

#ifdef PROVER_CACHE
/**
 * Records the latest execution block number in the prover cache (tag `latest`).
 *
 * @param ctx prover context
 * @param latest_block_number execution block number to cache
 * @return `C4_PENDING`, `C4_SUCCESS`, or `C4_ERROR`
 */
c4_status_t c4_set_latest_block(prover_ctx_t* ctx, uint64_t latest_block_number);

/**
 * Updates finality checkpoint roots in the prover cache after a checkpoint fetch.
 *
 * @param ctx prover context
 * @param checkpoint finalized checkpoint root to anchor
 * @param slot receives the beacon slot associated with the checkpoint (optional output)
 * @return `C4_PENDING`, `C4_SUCCESS`, or `C4_ERROR`
 */
c4_status_t c4_eth_update_finality(prover_ctx_t* ctx, bytes32_t checkpoint, uint64_t* slot);

/**
 * Updates the beacon block data in the cache.
 *
 * This uses the following keys in the cache:
 * - B&lt;beacon_block_root&gt; -&gt; eth_block_t
 * - Slatest -&gt; beacon_head_t
 * - S&lt;exec_block_hash&gt; -&gt; beacon_head_t
 * - S&lt;exec_block_number&gt; -&gt; beacon_head_t
 *
 * @param ctx prover context
 * @param beacon_block populated `eth_block_t` to store
 * @param latest_timestamp execution timestamp used for TTL keys
 * @param block_root beacon block root for the `B&lt;root&gt;` key
 */
void c4_beacon_cache_update_blockdata(prover_ctx_t* ctx, eth_block_t* beacon_block, uint64_t latest_timestamp, bytes32_t block_root);

#endif

/**
 * Fills `beacon_block` beacon-side fields from fetched signed blocks.
 *
 * @param ctx prover context
 * @param beacon_block output block to populate (`.beacon` union)
 * @param data_root expected data block root
 * @param data_block signed block carrying execution payload
 * @param sig_block signed block carrying the sync aggregate
 * @return `C4_SUCCESS`, `C4_PENDING`, or `C4_ERROR`
 */
c4_status_t c4_beacon_fill_becaon_block_from_eth(prover_ctx_t* ctx,
                                                 eth_block_t* beacon_block, bytes32_t data_root, ssz_ob_t data_block, ssz_ob_t sig_block);

#ifdef __cplusplus
}
#endif

#endif