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

#include "sync_committee.h" // Includes c4_process_update_fn typedef
#include "beacon_types.h"
#include "crypto.h"
#include "eth_verify.h"
#include "json.h"
#include "logger.h"
#include "plugin.h"
#include "ssz.h"
#include "version.h"
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#ifdef ETH_ZKPROOF
#include "zk_verifier.h"
#endif

#define C4_ETH_DENEB_BOOTSTRAP_FIXED_SIZE   24788u
#define C4_ETH_ELECTRA_BOOTSTRAP_FIXED_SIZE 24820u
#define C4_ETH_GLOAS_BOOTSTRAP_SIZE         25472u // must equal `C4_GLOAS_BOOTSTRAP_SIZE` in bootstrap_gloas.h

// Fork-specific BeaconState gindices have moved to `chain_spec.c` so all
// fork-aware selections live in one place. See:
//   `c4_current_sync_committee_gindex`, `c4_next_sync_committee_gindex`,
//   `c4_finalized_root_gindex`.

void c4_eth_eip191_digest_32(const bytes32_t message, bytes32_t out_digest) {
  static const char prefix[]                       = "\x19"
                                                     "Ethereum Signed Message:\n32";
  uint8_t           buf[(sizeof(prefix) - 1) + 32] = {0};
  memcpy(buf, prefix, sizeof(prefix) - 1);
  memcpy(buf + (sizeof(prefix) - 1), message, 32);
  keccak(bytes(buf, sizeof(buf)), out_digest);
}

// True if `ob` is the checkpoint variant of either ETH_HEADER_PROOFS_UNION
// (`checkpoint`) or C4_ETH_SYNCDATA_BOOTSTRAP_UNION (`CheckpointProof`).
// Single source of truth for the union-variant discrimination so a future rename of
// the SSZ field cannot silently bypass the cross-check at one of the call sites.
//
// Defined outside the `USE_CHECKPOINTZ` gate because `update_from_lc_sync_data` calls
// it unconditionally (to disambiguate the `bootstrap` union variant from a full
// LightClientBootstrap that would still be handled when USE_CHECKPOINTZ is OFF).
static inline bool is_checkpoint_proof_variant(ssz_ob_t ob) {
  return ob.def &&
         ob.def->type == SSZ_TYPE_CONTAINER &&
         (strcmp(ob.def->name, ETH_SSZ_NAME_CHECKPOINT_PROOF) == 0 ||
          strcmp(ob.def->name, ETH_SSZ_NAME_CHECKPOINT) == 0);
}

#ifdef USE_CHECKPOINTZ
// SSZ ByteVector[48] -> two 32-byte chunks: chunk0 = bytes[0..32], chunk1 = bytes[32..48] || zero[16]
#define AGGREGATE_PUBKEY_FIRST_CHUNK 32
#define AGGREGATE_PUBKEY_TAIL_BYTES  16 // = 48 - 32
#define BEACON_BLOCK_HEADER_SIZE     112

INTERNAL c4_status_t c4_verify_checkpoint_proof(verify_ctx_t* ctx, ssz_ob_t checkpoint_proof, bytes32_t pubkeys_root, uint64_t keys_period) {
  // Defense-in-depth: surface malformed inputs as explicit errors before invoking the
  // `void`-returning `ssz_verify_single_merkle_proof`. All structural checks run *before*
  // the `ssz_get_uint64`/`ssz_get` field reads so a misshaped container cannot silently
  // produce a zero `slot` that turns into a Genesis-block lookup later.
  if (!checkpoint_proof.def || checkpoint_proof.def->type != SSZ_TYPE_CONTAINER)
    RETURN_VERIFY_ERROR_STATUS(ctx, "checkpoint_proof: missing or wrong SSZ type");

  ssz_ob_t header    = ssz_get(&checkpoint_proof, "header");
  ssz_ob_t aggregate = ssz_get(&checkpoint_proof, "aggregate_pubkey");
  ssz_ob_t proof_ob  = ssz_get(&checkpoint_proof, "proof");

  // BeaconBlockHeader is exactly 112 bytes (slot+proposer+parent+state+body = 8+8+32+32+32)
  // across all forks; reject anything else before any field read.
  if (header.bytes.len != BEACON_BLOCK_HEADER_SIZE || aggregate.bytes.len != 48)
    RETURN_VERIFY_ERROR_STATUS(ctx, "checkpoint_proof: malformed header/aggregate_pubkey");
  if (proof_ob.bytes.len == 0 || (proof_ob.bytes.len % 32) != 0)
    RETURN_VERIFY_ERROR_STATUS(ctx, "checkpoint_proof: malformed merkle proof");

  ssz_ob_t state_root = ssz_get(&header, "stateRoot");
  uint64_t slot       = ssz_get_uint64(&header, "slot");
  if (state_root.bytes.len != 32)
    RETURN_VERIFY_ERROR_STATUS(ctx, "checkpoint_proof: malformed state_root");
  // slot == 0 would address Genesis, which has neither a currentSyncCommittee nor a useful
  // checkpointz route; reject explicitly so a struct-truncation cannot reach the network.
  if (slot == 0)
    RETURN_VERIFY_ERROR_STATUS(ctx, "checkpoint_proof: slot is zero");

  // The pubkeys belong to `keys_period`. A header in that period authenticates them
  // as currentSyncCommittee. A header one period earlier authenticates them as
  // nextSyncCommittee (the finalized head has not entered the new period yet).
  // Any other gap is a different committee, so the branch cannot be the anchor.
  const chain_spec_t* spec = c4_eth_get_chain_spec(ctx->chain_id);
  if (!spec)
    RETURN_VERIFY_ERROR_STATUS(ctx, "checkpoint_proof: missing chain spec");
  uint64_t header_period = period_for_slot(slot, spec);
  gindex_t gindex        = 0;
  if (header_period == keys_period)
    gindex = c4_current_sync_committee_gindex(ctx->chain_id, slot);
  else if (header_period + 1 == keys_period)
    gindex = c4_next_sync_committee_gindex(ctx->chain_id, slot);
  else
    RETURN_VERIFY_ERROR_STATUS(ctx, "checkpoint_proof: header period does not match sync committee period");
  if (gindex == 0)
    RETURN_VERIFY_ERROR_STATUS(ctx, "checkpoint_proof: unknown fork gindex");

  // 1. hash_tree_root(aggregate_pubkey) -- ByteVector[48] pads to 64 bytes (2 chunks).
  bytes32_t aggregate_root = {0};
  uint8_t   chunk1[32]     = {0};
  memcpy(chunk1, aggregate.bytes.data + AGGREGATE_PUBKEY_FIRST_CHUNK, AGGREGATE_PUBKEY_TAIL_BYTES);
  sha256_merkle(bytes_slice(aggregate.bytes, 0, AGGREGATE_PUBKEY_FIRST_CHUNK), bytes(chunk1, 32), aggregate_root);

  // 2. sync_committee_root = SHA256(pubkeys_root || aggregate_root) -- SyncCommittee has
  //    exactly two fields, so the container root is a single Merkle node.
  bytes32_t sync_committee_root = {0};
  sha256_merkle(bytes(pubkeys_root, 32), bytes(aggregate_root, 32), sync_committee_root);

  // 3. Walk the currentSyncCommittee or nextSyncCommittee branch up to the anchor
  //    header's state_root. The gindex selected above is the one the branch was built for.
  bytes32_t computed_state_root = {0};
  ssz_verify_single_merkle_proof(proof_ob.bytes, sync_committee_root, gindex, computed_state_root);
  if (memcmp(computed_state_root, state_root.bytes.data, 32) != 0)
    RETURN_VERIFY_ERROR_STATUS(ctx, "checkpoint_proof: merkle proof does not match header.stateRoot");

  // 4. Anchor the header itself against the canonical chain via checkpointz. Wrap ERROR
  //    in RETURN_VERIFY_ERROR_STATUS so callers that inspect `ctx->success` see a uniform
  //    signal regardless of which step failed.
  bytes32_t header_root = {0};
  ssz_hash_tree_root(header, header_root);
  c4_status_t anchor_status = c4_verify_checkpointz_root(ctx, slot, header_root);
  if (anchor_status == C4_ERROR)
    RETURN_VERIFY_ERROR_STATUS(ctx, "checkpoint_proof: checkpointz anchor mismatch");
  return anchor_status; // SUCCESS or PENDING
}

// If `update` is the LCU whose `nextSyncCommittee.pubkeys` are the keys for
// `target_period`, hash those pubkeys into `out_root` and return true. Used by
// both the LCSyncData pre-scan and the verifier-driven WSP cross-check so they
// agree on the exact `attested_period` mapping.
static bool try_extract_lcu_pubkeys_root(ssz_ob_t update, const chain_spec_t* spec, uint32_t target_period, bytes32_t out_root) {
  ssz_ob_t attested        = ssz_get(&update, "attestedHeader");
  ssz_ob_t attested_beacon = ssz_get(&attested, "beacon");
  uint64_t attested_slot   = ssz_get_uint64(&attested_beacon, "slot");
  if ((uint32_t) period_for_slot(attested_slot, spec) != target_period) return false;
  ssz_ob_t next_sync    = ssz_get(&update, "nextSyncCommittee");
  ssz_ob_t next_pubkeys = ssz_get(&next_sync, "pubkeys");
  ssz_hash_tree_root(next_pubkeys, out_root);
  return true;
}
#endif // USE_CHECKPOINTZ

/**
 * Extract the `finalizedHeader.beacon` token from a light client update. Centralized so the
 * apply path and the WSP pre-scan agree on the same SSZ accessor sequence.
 */
static ssz_ob_t lcu_finalized_beacon(ssz_ob_t* update) {
  ssz_ob_t finalized = ssz_get(update, "finalizedHeader");
  return ssz_get(&finalized, "beacon");
}

/**
 * Check that a light client update continues a batch with the next attested period.
 *
 * A batch must name every period exactly once and in order. A repeated period would let
 * an attacker holding an old committee's keys put a matching update first (where the
 * WSP cross-check looks) and a forged one later (which the apply loop would persist last).
 *
 * @param ctx Verification context receiving the error
 * @param update SSZ-validated light client update
 * @param spec Chain spec used to map the attested slot to its period
 * @param last_period Attested period of the previous update; updated on success
 * @param has_last false for the first update of a batch; set to true on success
 * @return true if the update's attested period is the first or the previous one plus one
 */
static bool check_lcu_sequence(verify_ctx_t* ctx, ssz_ob_t* update, const chain_spec_t* spec, uint32_t* last_period, bool* has_last) {
  ssz_ob_t attested        = ssz_get(update, "attestedHeader");
  ssz_ob_t attested_beacon = ssz_get(&attested, "beacon");
  uint32_t period          = (uint32_t) period_for_slot(ssz_get_uint64(&attested_beacon, "slot"), spec);
  if (*has_last && period != *last_period + 1)
    RETURN_VERIFY_ERROR(ctx, "light client updates must cover contiguous periods without duplicates!");
  *last_period = period;
  *has_last    = true;
  return true;
}

static bool update_light_client_update(verify_ctx_t* ctx, ssz_ob_t* update) {

  bytes32_t sync_root             = {0};
  bytes32_t merkle_root           = {0};
  bytes32_t attested_blockhash    = {0};
  bytes32_t finalized_blockhash   = {0};
  bytes32_t finalized_header_root = {0};
  bytes32_t previous_pubkeys_hash = {0};
  // Extract components (no need for ssz_is_error checks after validation in c4_handle_client_updates)
  ssz_ob_t attested            = ssz_get(update, "attestedHeader");
  ssz_ob_t attested_header     = ssz_get(&attested, "beacon");
  ssz_ob_t finalized_header    = lcu_finalized_beacon(update);
  ssz_ob_t finality_branch     = ssz_get(update, "finalityBranch");
  ssz_ob_t sync_aggregate      = ssz_get(update, "syncAggregate");
  ssz_ob_t signature           = ssz_get(&sync_aggregate, "syncCommitteeSignature");
  ssz_ob_t sync_bits           = ssz_get(&sync_aggregate, "syncCommitteeBits");
  ssz_ob_t next_sync_branch    = ssz_get(update, "nextSyncCommitteeBranch");
  ssz_ob_t sync_committee      = ssz_get(update, "nextSyncCommittee");
  ssz_ob_t attested_state_root = ssz_get(&attested_header, "stateRoot");
  uint64_t attested_slot       = ssz_get_uint64(&attested_header, "slot");

  // calculate the attested blockhash
  ssz_hash_tree_root(attested_header, attested_blockhash);

  // verify the signature of the old sync committee against the attested header
  if (c4_verify_blockroot_signature(ctx, &attested_header, &sync_bits, &signature, attested_slot, previous_pubkeys_hash) != C4_SUCCESS)
    return false;

  // verify nextSyncCommittee merkle proof against attested state root
  ssz_hash_tree_root(sync_committee, sync_root);
  ssz_verify_single_merkle_proof(next_sync_branch.bytes, sync_root, c4_next_sync_committee_gindex(ctx->chain_id, attested_slot), merkle_root);
  if (memcmp(merkle_root, attested_state_root.bytes.data, 32))
    RETURN_VERIFY_ERROR(ctx, "invalid merkle root for next sync committee!");

  // verify finalizedHeader merkle proof against attested state root
  ssz_hash_tree_root(finalized_header, finalized_header_root);
  ssz_verify_single_merkle_proof(finality_branch.bytes, finalized_header_root, c4_finalized_root_gindex(ctx->chain_id, attested_slot), merkle_root);
  if (memcmp(merkle_root, attested_state_root.bytes.data, 32))
    RETURN_VERIFY_ERROR(ctx, "invalid merkle root for finalized header!");

  // calculate finalized blockhash and store it with the next sync committee
  // +1 because nextSyncCommittee is for the next period
  const chain_spec_t* spec   = c4_eth_get_chain_spec(ctx->chain_id);
  uint32_t            period = (attested_slot >> (spec->slots_per_epoch_bits + spec->epochs_per_period_bits)) + 1;
  return c4_set_sync_period(period, ssz_get(&sync_committee, "pubkeys").bytes, ctx->chain_id, previous_pubkeys_hash);
}
static bool verify_signatures(verify_ctx_t* ctx, ssz_ob_t checkpoint_ob, ssz_ob_t attested_header, ssz_ob_t signatures) {
  if (!checkpoint_ob.def || strcmp(checkpoint_ob.def->name, ETH_SSZ_NAME_HEADER_CHAIN))
    RETURN_VERIFY_ERROR(ctx, "invalid checkpoint, must be a headerChain!");
  ssz_ob_t  signed_header = ssz_get(&checkpoint_ob, "header");
  bytes32_t checkpoint    = {0};
  if (memcmp(attested_header.bytes.data, signed_header.bytes.data, 112)) {
    ssz_ob_t  headers           = ssz_get(&checkpoint_ob, "headers"); // the intermediate headers between the current block and the block with the signature
    uint32_t  header_count      = ssz_len(headers);                   // the number of intermediate headers
    bytes32_t last_block_root   = {0};                                // last block root calculated from the current header
    uint8_t   header_bytes[112] = {0};                                // temp blockheader while calculating
    ssz_ob_t  header_ob         = {.bytes = bytes(header_bytes, 112), .def = attested_header.def};
    ssz_hash_tree_root(attested_header, last_block_root);

    for (size_t i = 0; i < header_count; i++) {
      ssz_ob_t h = ssz_at(headers, i);                  // we copy into the ssz header structure because the headers are only 80 bytes since the do not hold the parentRoot.
      memcpy(header_bytes, h.bytes.data, 16);           // slot and proposerIndex
      memcpy(header_bytes + 16, last_block_root, 32);   // parent root
      memcpy(header_bytes + 48, h.bytes.data + 16, 64); // state root and body root
      ssz_hash_tree_root(header_ob, last_block_root);   // compute the root of the header
    }

    if (memcmp(last_block_root, ssz_get(&signed_header, "parentRoot").bytes.data, 32))
      RETURN_VERIFY_ERROR(ctx, "invalid parent root in zkproof for header proof!");
    log_debug_full("verified all %d headers", header_count);
  }

  if (signatures.def->type != SSZ_TYPE_LIST) RETURN_VERIFY_ERROR(ctx, "invalid signatures!");
  ssz_hash_tree_root(signed_header, checkpoint);
  uint32_t signatures_len = ssz_len(signatures);
  if (signatures_len == 0) return ctx->witness_keys.len == 0;
  if (signatures_len > 16) RETURN_VERIFY_ERROR(ctx, "invalid number of signatures!");
  uint32_t witness_keys_found = 0;
  for (uint32_t i = 0; i < signatures_len; i++) {
    uint8_t   pub_keys[64] = {0};
    address_t address      = {0};
    bytes32_t digest       = {0};
    log_debug_full("verifiy %d of %d signatures", i, signatures_len);

    c4_eth_eip191_digest_32(checkpoint, digest);
    if (!secp256k1_recover(digest, ssz_at(signatures, i).bytes, pub_keys))
      RETURN_VERIFY_ERROR(ctx, "invalid signature!");
    keccak(bytes(pub_keys, 64), pub_keys);
    memcpy(address, pub_keys + 12, 20);
    if (bytes_all_zero(bytes(address, 20)))
      RETURN_VERIFY_ERROR(ctx, "invalid signature!");
    for (int j = 0, i = 0; j < ctx->witness_keys.len; j += 20, i++) {
      if (memcmp(address, ctx->witness_keys.data + j, 20) == 0) {
        witness_keys_found |= 1 << i;
        break;
      }
    }
  }
  if (witness_keys_found != (1 << ctx->witness_keys.len / 20) - 1) RETURN_VERIFY_ERROR(ctx, "some witness keys are missing!");
  return true;
}
/**
 * Determine the highest cached sync committee period for the given chain.
 * Returns 0 if no periods are stored.
 */
static uint32_t cached_highest_period(chain_id_t chain_id) {
  c4_chain_state_t chain_state = c4_get_chain_state(chain_id);
  if (chain_state.status != C4_STATE_SYNC_PERIODS) return 0;
  uint32_t highest = 0;
  for (int i = 0; i < MAX_SYNC_PERIODS && chain_state.data.periods[i] != 0; i++)
    if (chain_state.data.periods[i] > highest) highest = chain_state.data.periods[i];
  return highest;
}

/**
 * Check whether the gap between `highest_known_period` and `target_period` exceeds the
 * Weak Subjectivity Period for the given chain. Used to decide whether the prover-supplied
 * sync data requires a checkpointz anchor.
 */
// Same predicate as `c4_eth_wsp_exceeded`. LCSyncData consults it: inside the WSP the BLS
// chain from the stored committee is the anchor. ZKSyncData does not, while the proof is
// Groth16, because Groth16 on BN254 is not a second factor; that path anchors every update
// until the proofs are SP1 compressed proofs.
static bool wsp_exceeded(const chain_spec_t* spec, uint32_t highest_known_period, uint32_t target_period) {
  return c4_eth_wsp_exceeded(spec, highest_known_period, target_period);
}

static c4_status_t update_from_lc_sync_data(verify_ctx_t* ctx) {
  ssz_ob_t            bootstrap             = ssz_get(&ctx->sync_data, "bootstrap");
  ssz_ob_t            updates               = ssz_get(&ctx->sync_data, "update");
  const chain_spec_t* spec                  = c4_eth_get_chain_spec(ctx->chain_id);
  bool                have_checkpoint_proof = is_checkpoint_proof_variant(bootstrap);

  if (bootstrap.def && bootstrap.def->type == SSZ_TYPE_CONTAINER && !have_checkpoint_proof) {
    // Full LightClientBootstrap from a trusted checkpoint -- that checkpoint is itself
    // the trust anchor, so no WSP round-trip is required for the bootstrap step.
    c4_chain_state_t chain_state = c4_get_chain_state(ctx->chain_id);
    if (chain_state.status == C4_STATE_SYNC_EMPTY) RETURN_VERIFY_ERROR_STATUS(ctx, "bootstrap data found, but no checkpoint set!");
    if (chain_state.status == C4_STATE_SYNC_CHECKPOINT && c4_handle_bootstrap(ctx, bootstrap.bytes, chain_state.data.checkpoint) != C4_SUCCESS) return C4_ERROR;
  }

  uint32_t updates_len = ssz_len(updates);

  // Reject duplicate or skipped periods before the pre-scan below picks "the" LCU of a
  // period and before the apply loop persists anything.
  uint32_t last_period = 0;
  bool     has_last    = false;
  for (uint32_t i = 0; i < updates_len; i++) {
    ssz_ob_t update = ssz_union(ssz_at(updates, i));
    if (!check_lcu_sequence(ctx, &update, spec, &last_period, &has_last)) return C4_ERROR;
  }

#ifdef USE_CHECKPOINTZ
  // CheckpointProof pre-scan: run the bootstrap-pubkeys cross-check *before* the apply
  // loop persists any new sync committee period via `update_light_client_update` ->
  // `c4_set_sync_period`. The SSZ-level reads below are safe at this point because no
  // BLS trust is required to extract `attestedHeader.beacon.slot` and
  // `nextSyncCommittee.pubkeys` from the SSZ-validated updates -- the bytes either parse
  // or they do not. Without this ordering, a long-range attack with compromised pre-WSP
  // validator keys could persist forged committees on the first PENDING/ERROR round and
  // bypass the check on subsequent retries.
  if (have_checkpoint_proof && spec) {
    ssz_ob_t cp_header = ssz_get(&bootstrap, "header");
    uint64_t cp_slot   = ssz_get_uint64(&cp_header, "slot");
    uint32_t cp_period = (uint32_t) period_for_slot(cp_slot, spec);
    if (cp_period == 0) RETURN_VERIFY_ERROR_STATUS(ctx, "CheckpointProof: bootstrap period is zero");
    uint32_t target_lcu_period = cp_period - 1;

    bytes32_t lcu_pubkeys_root = {0};
    bool      found_lcu        = false;
    for (uint32_t i = 0; i < updates_len; i++) {
      ssz_ob_t update = ssz_union(ssz_at(updates, i));
      if (try_extract_lcu_pubkeys_root(update, spec, target_lcu_period, lcu_pubkeys_root)) {
        found_lcu = true;
        break;
      }
    }
    if (!found_lcu) RETURN_VERIFY_ERROR_STATUS(ctx, "CheckpointProof: no LCU covers the bootstrap period");

    // The extracted pubkeys are nextSyncCommittee of period `cp_period - 1`, which is
    // currentSyncCommittee of the checkpoint header's own period.
    TRY_ASYNC(c4_verify_checkpoint_proof(ctx, bootstrap, lcu_pubkeys_root, cp_period));
  }
  else if (spec && updates_len) {
    // Legacy WSP pre-scan: only kicks in when the prover did NOT send a CheckpointProof.
    // Anchors the highest finalized header against checkpointz (weaker than the
    // pubkeys-cross-check above, but backwards-compatible with provers that have not
    // been upgraded to send `checkpoint_proof`).
    uint32_t  highest_known          = cached_highest_period(ctx->chain_id);
    uint64_t  highest_finalized_slot = 0;
    bytes32_t highest_finalized_root = {0};

    for (uint32_t i = 0; i < updates_len; i++) {
      ssz_ob_t update           = ssz_union(ssz_at(updates, i));
      ssz_ob_t finalized_beacon = lcu_finalized_beacon(&update);
      uint64_t slot             = ssz_get_uint64(&finalized_beacon, "slot");
      if (slot > highest_finalized_slot) {
        highest_finalized_slot = slot;
        ssz_hash_tree_root(finalized_beacon, highest_finalized_root);
      }
    }

    if (highest_finalized_slot) {
      // Map the finalized header to the period whose next sync committee these updates would
      // teach us about; matches the period that update_light_client_update() will persist.
      // Inside the WSP the BLS chain from the stored committee is the anchor, so checkpointz
      // runs only when that gap is exceeded. ZKSyncData stays unconditional while the proof
      // is Groth16, because Groth16 on BN254 is not a second factor.
      uint32_t target_period = (uint32_t) period_for_slot(highest_finalized_slot, spec) + 1;
      if (wsp_exceeded(spec, highest_known, target_period)) {
        c4_status_t wsp_status = c4_verify_checkpointz_root(ctx, highest_finalized_slot, highest_finalized_root);
        if (wsp_status != C4_SUCCESS) return wsp_status; // PENDING re-enters cleanly; ERROR is already recorded on ctx->state
      }
    }
  }
#else
  (void) spec;
#endif

  // WSP anchor passed (or not required) -- now it is safe to apply and persist the updates.
  for (uint32_t i = 0; i < updates_len; i++) {
    ssz_ob_t update = ssz_union(ssz_at(updates, i));
    if (!update_light_client_update(ctx, &update)) return C4_ERROR;
  }

  // we may want to clean up the sync data, so we don't sync again.
  ctx->sync_data.def = &ssz_none;
  return C4_SUCCESS;
}

static c4_status_t update_from_zk_sync_data(verify_ctx_t* ctx) {
#ifdef ETH_ZKPROOF
  bytes32_t           previous_pubkeys_hash = {0};
  const chain_spec_t* spec                  = c4_eth_get_chain_spec(ctx->chain_id);
  bytes_t             vk_hash               = ssz_get(&ctx->sync_data, "vk_hash").bytes;
  bytes_t             proof                 = ssz_get(&ctx->sync_data, "proof").bytes;
  ssz_ob_t            header                = ssz_get(&ctx->sync_data, "header");
  uint64_t            attested_slot         = ssz_get_uint64(&header, "slot");
  ssz_ob_t            pub_keys              = ssz_get(&ctx->sync_data, "pubkeys");
  ssz_ob_t            signatures            = ssz_get(&ctx->sync_data, "signatures");
  uint32_t            period                = (attested_slot >> (spec->slots_per_epoch_bits + spec->epochs_per_period_bits)) + 1;
  c4_chain_state_t    chain_state           = c4_get_chain_state(ctx->chain_id);

  // do we already have this period?
  if (chain_state.status == C4_STATE_SYNC_PERIODS) {
    for (int i = 0; i < MAX_SYNC_PERIODS; i++) {
      if (chain_state.data.periods[i] == period) {
        log_debug_full("period %d already exists", period);
        ctx->sync_data.def = &ssz_none;
        return C4_SUCCESS;
      }
    }
  }

  // Trust-anchor first, ZK-proof second. The ZK-proof verification is the heaviest
  // operation in this function (~hundreds of ms for a Groth16 verify). If the WSP
  // anchor returns C4_PENDING (checkpointz round-trip in flight), the host re-enters
  // this function on the next loop iteration -- so any work done *before* a PENDING
  // return is paid for twice. Pushing the ZK-proof past every PENDING-capable step
  // makes the second pass cheap (cached checkpointz response → straight through to
  // the ZK-proof). Witness-anchor and synchronous SSZ accessors stay first because
  // they cannot return PENDING.
  bool have_witness_anchor = ctx->witness_keys.len > 0 && ssz_len(signatures) > 0;
  if (have_witness_anchor) {
    if (!verify_signatures(ctx, ssz_get(&ctx->sync_data, "checkpoint"), header, signatures))
      RETURN_VERIFY_ERROR_STATUS(ctx, "invalid checkpoint signatures!");
  }
  else if (ctx->witness_keys.len > 0) {
    // Witness keys configured but no signatures supplied -- this is a configuration mismatch.
    RETURN_VERIFY_ERROR_STATUS(ctx, "checkpoint_witness_keys configured but prover did not deliver witness signatures");
  }
  else {
#ifdef USE_CHECKPOINTZ
    // Groth16 on BN254 is not a second factor, so the anchor runs for every ZK sync,
    // not only when `wsp_exceeded(spec, cached_highest_period(ctx->chain_id), period)`.
    // Restore that gate once sync proofs are SP1 compressed proofs. Witness signatures
    // above stay the anchor for that path; this branch has none.
    {
      ssz_ob_t checkpoint = ssz_get(&ctx->sync_data, "checkpoint");

      // CheckpointProof variant: anchor with full pubkeys-cross-check.
      // The double-trust model requires the chain-of-trust (ZK proof public output =
      // `pubkeys`) and the canonical anchor (checkpointz-confirmed header) to vouch
      // for the same committee: `currentSyncCommittee` when the header is already in
      // `period`, or `nextSyncCommittee` when the header is still in the period before.
      // The cross-check happens *before* ZK-proof verification, so a forged `pubkeys`
      // blob would be caught here without having to first absorb the cost of a
      // 100 ms+ Groth16 verify on bogus data.
      if (is_checkpoint_proof_variant(checkpoint)) {
        bytes32_t zk_pubkeys_root = {0};
        ssz_hash_tree_root(pub_keys, zk_pubkeys_root);
        TRY_ASYNC(c4_verify_checkpoint_proof(ctx, checkpoint, zk_pubkeys_root, period));
      }
      else {
        // Legacy headerChain / signature / historic variants are rejected. They anchored
        // only the checkpoint header itself against checkpointz (no committee cross-check):
        // the checkpoint header (epoch boundary by construction in `period_store_zk_ssz.c`),
        // NOT the attested header (typically mid-epoch), because checkpointz only serves
        // epoch-boundary blocks; `historic` carries the same `header` field as
        // `headerChain`, and `signature` has no embedded anchor header and fell back to the
        // attested header. A real header does not bind `pubkeys`: only the Groth16 proof
        // did, so a prover could downgrade to one of these variants and pair a canonical
        // header with a committee from a forged proof. Provers send `CheckpointProof` to
        // clients from version 1.1.28 on whenever no witness keys are configured.
        RETURN_VERIFY_ERROR_STATUS(ctx, "ZK sync data requires a CheckpointProof anchor binding the sync committee");
      }
    }
#else
    // Without checkpointz and without witness keys nothing but the Groth16 proof would vouch
    // for `pubkeys`, so ZK sync data is rejected instead of only logging a warning.
    // Hosts in such builds keep syncing with light client updates (zk_proof disabled).
    RETURN_VERIFY_ERROR_STATUS(ctx, "ZK sync data requires a checkpointz anchor or checkpoint witness keys, but USE_CHECKPOINTZ is disabled");
#endif
  }

  // Trust anchor passed; now the expensive ZK-proof verification.
  uint8_t pub_inputs[136] = {0};
  memcpy(pub_inputs, spec->zk_sync_keys_root, 32); // root-anchor
  ssz_hash_tree_root(pub_keys, pub_inputs + 32);   // next_keys_root
  uint64_to_le(pub_inputs + 64, period);           // next_period
  ssz_hash_tree_root(header, pub_inputs + 72);     // attested_header_root
  if (!eth_calculate_domain(ctx->chain_id, attested_slot, pub_inputs + 104)) RETURN_VERIFY_ERROR_STATUS(ctx, "unsupported chain!");
  if (!c4_verify_zk_proof(proof, bytes(pub_inputs, 136), vk_hash.data)) RETURN_VERIFY_ERROR_STATUS(ctx, "invalid zk_proof!");

  if (!c4_set_sync_period(period, pub_keys.bytes, ctx->chain_id, previous_pubkeys_hash)) RETURN_VERIFY_ERROR_STATUS(ctx, "failed to store next sync committee!");
  log_debug_full("zk proof verified successfully for period %d!", period);

  // we may want to clean up the sync data, so we don't sync again.
  ctx->sync_data.def = &ssz_none;
  return C4_SUCCESS;
#else
  RETURN_VERIFY_ERROR_STATUS(ctx, "zk_proof not supported!");
#endif
}

/**
 * Applies `ctx->sync_data` to the sync committee state of `ctx->chain_id`.
 *
 * Empty sync data succeeds immediately. Non-empty sync data on a chain without
 * a beacon chain spec is rejected. Callers that settle on an L1 switch
 * `ctx->chain_id` to that L1 first (`TRY_AS_L1`).
 *
 * @param ctx verification context; `ctx->chain_id` must be the chain that owns the sync committee
 * @return `C4_SUCCESS`, `C4_PENDING`, or `C4_ERROR`
 */
static c4_status_t update_from_sync_data(verify_ctx_t* ctx) {
  if (ssz_is_error(ctx->sync_data)) RETURN_VERIFY_ERROR_STATUS(ctx, "invalid sync_data!");
  if (ctx->sync_data.def->type == SSZ_TYPE_NONE) return C4_SUCCESS;
  // LC and ZK updates read slots_per_epoch_bits from the spec. OP has none;
  // failing here avoids that dereference. EEZ and Arbitrum One already run as their L1.
  if (c4_eth_get_chain_spec(ctx->chain_id) == NULL)
    RETURN_VERIFY_ERROR_STATUS(ctx, "sync data requires a chain spec");

  log_debug_full("c4_update_from_sync_data: %s", (char*) ctx->sync_data.def->name);
  if (strcmp(ctx->sync_data.def->name, ETH_SSZ_NAME_LC_SYNC_DATA) == 0)
    return update_from_lc_sync_data(ctx);
  else if (strcmp(ctx->sync_data.def->name, ETH_SSZ_NAME_ZK_SYNC_DATA) == 0) {
    // A prover-supplied Groth16 sync proof is accepted only when the caller opted in.
    // Otherwise a malicious prover can deliver one after the host set zk_proof to false.
    if ((ctx->flags & VERIFY_FLAG_ACCEPT_ZK_PROOF) == 0)
      RETURN_VERIFY_ERROR_STATUS(ctx, "zk_proof rejected: verifier did not allow zk sync data");
    return update_from_zk_sync_data(ctx);
  }
  else
    RETURN_VERIFY_ERROR_STATUS(ctx, "unknown sync_data type!");
}

INTERNAL c4_status_t c4_update_from_sync_data(verify_ctx_t* ctx) {
  // Sync data always describes the sync committee of the chain that finalizes the
  // blocks. For an L2 that settles on L1 (EEZ, Arbitrum One) this is the L1 chain: periods, the
  // chain state and every request issued while syncing must use the L1 chain id.
  // `c4_get_l1_chain_id_for_l2` returns the chain itself for all other chains.
  // The caller's chain id is restored on every path, including PENDING and ERROR.
  TRY_AS_L1(update_from_sync_data(ctx));
  return C4_SUCCESS;
}

fork_id_t c4_eth_get_fork_for_lcb(chain_id_t chain_id, bytes_t data) {
  if (!chain_id) return C4_FORK_INVALID;
  if (data.len == C4_ETH_GLOAS_BOOTSTRAP_SIZE) return C4_FORK_GLOAS;
  if (data.len < C4_ETH_DENEB_BOOTSTRAP_FIXED_SIZE) return C4_FORK_INVALID;
  uint32_t hdr_offset = uint32_from_le(data.data);
  // The header offset must lie strictly inside the buffer.
  if (hdr_offset >= data.len) return C4_FORK_INVALID;
  if (hdr_offset == C4_ETH_DENEB_BOOTSTRAP_FIXED_SIZE) return C4_FORK_DENEB;
  if (hdr_offset == C4_ETH_ELECTRA_BOOTSTRAP_FIXED_SIZE) return C4_FORK_ELECTRA;
  return C4_FORK_INVALID;
}

void c4_eth_unknown_lcu_fork_error(c4_state_t* state, const uint8_t digest[4]) {
  uint8_t        zero[4] = {0};
  const uint8_t* d       = digest ? digest : zero;
  char*          msg     = bprintf(NULL, C4_ETH_UNKNOWN_LCU_FORK_FMT,
                                   bytes((uint8_t*) d, 4), c4_client_version);
  c4_state_add_error(state, msg);
  safe_free(msg);
}

/**
 * Process light client updates with a callback for each Beacon-API entry:
 * `[uint64 LE length][ForkDigest 4][SSZ payload]`.
 *
 * @param ctx Verification context
 * @param light_client_updates Raw bytes containing one or more light client updates
 * @param process_update Callback function to process each individual update
 * @return true if all updates were processed successfully, false otherwise
 */
INTERNAL bool c4_process_light_client_updates(verify_ctx_t* ctx, bytes_t light_client_updates, bool (*process_update)(verify_ctx_t*, ssz_ob_t*)) {
  uint64_t            length      = 0;
  bool                success     = true;
  const chain_spec_t* spec        = c4_eth_get_chain_spec(ctx->chain_id);
  uint32_t            last_period = 0;
  bool                has_last    = false;

  // Per-update ssz_is_valid only. The enclosing list request stays
  // unvalidated until a list-level check exists.
  for (uint32_t pos = 0; pos + UPDATE_PREFIX_SIZE < light_client_updates.len; pos += length + SSZ_LENGTH_SIZE) {
    uint32_t data_offset = pos + SSZ_LENGTH_SIZE + SSZ_OFFSET_SIZE;

    length = uint64_from_le(light_client_updates.data + pos);

    // `length` is the digest+payload size. Values below 4 underflow
    // `length - SSZ_OFFSET_SIZE` into a huge `bytes_t.len`.
    if (length < SSZ_OFFSET_SIZE ||
        pos + SSZ_LENGTH_SIZE + length > light_client_updates.len ||
        pos + SSZ_LENGTH_SIZE + length < pos) {
      success = false;
      c4_state_add_error(&ctx->state, "invalid length causes overflow or exceeds bounds!");
      break;
    }

    bytes_t          light_client_update_bytes = bytes(light_client_updates.data + data_offset, length - SSZ_OFFSET_SIZE);
    bytes_t          fork_digest               = bytes(light_client_updates.data + pos + SSZ_LENGTH_SIZE, 4);
    fork_id_t        fork                      = c4_eth_fork_from_digest(ctx->chain_id, fork_digest.data);
    const ssz_def_t* light_client_update_def   = eth_get_light_client_update(fork);

    if (!light_client_update_def) {
      c4_eth_unknown_lcu_fork_error(&ctx->state, fork_digest.data);
      success = false;
      break;
    }

    ssz_ob_t light_client_update_ob = {.bytes = light_client_update_bytes, .def = light_client_update_def};

    if (!ssz_is_valid(light_client_update_ob, true, &ctx->state)) {
      success = false;
      c4_state_add_error(&ctx->state, "Invalid SSZ structure in light client update");
      break;
    }

    // The verifier-driven WSP cross-check reads the first LCU of the bootstrap period;
    // a later duplicate of that period must not reach the apply callback.
    if (!check_lcu_sequence(ctx, &light_client_update_ob, spec, &last_period, &has_last)) {
      success = false;
      break;
    }

    // Process this update using the callback
    if (!process_update(ctx, &light_client_update_ob)) {
      success = false;
      break;
    }
  }

  return success;
}

INTERNAL bool c4_handle_client_updates(verify_ctx_t* ctx, bytes_t light_client_updates) {
  // Check for JSON error message
  if (light_client_updates.len && light_client_updates.data[0] == '{') {
    json_t json = json_parse((char*) light_client_updates.data);
    json_t msg  = json_get(json, "message");
    if (msg.start) {
      ctx->state.error = bprintf(NULL, "Invalid light client updates: %j", msg);
      return false;
    };
  }

  // Process all light client updates using the general processor
  return c4_process_light_client_updates(ctx, light_client_updates, update_light_client_update);
}
