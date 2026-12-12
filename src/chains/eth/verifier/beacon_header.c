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

#include "../util/bytes.h"
#include "../util/crypto.h"
#include "../util/ssz.h"
#include "beacon_types.h"
#include "eip2935.h"
#include "el_header.h"
#include "eth_verify.h"
#include "header_cache.h"
#include "logger.h"
#include "sync_committee.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef BLOCK_HASH_CACHE
#define BLOCKHASH_COUNT 10
static uint8_t  blockhash_cache[BLOCKHASH_COUNT * 32] = {0};
static uint32_t blockhash_cache_index                 = 0;

static bool is_already_validated(bytes32_t blockhash) {
  for (uint32_t i = 0; i < BLOCKHASH_COUNT; i++) {
    if (memcmp(blockhash_cache + 32 * i, blockhash, 32) == 0) return true;
  }
  return false;
}

static void add_to_blockhash_cache(bytes32_t blockhash) {
  memcpy(blockhash_cache + blockhash_cache_index * 32, blockhash, 32);
  blockhash_cache_index = (blockhash_cache_index + 1) % BLOCKHASH_COUNT;
}
#endif

// Count set bits in a 512-bit sync-committee participation bitvector (64 bytes).
// Returns -1 when the bitvector is not exactly 64 bytes.
static int count_sync_participants(bytes_t bitvector) {
  if (bitvector.len != 64) return -1;
  int count = 0;
  for (int i = 0; i < 64; i++) {
    uint8_t b = bitvector.data[i];
    while (b) {
      count += b & 1;
      b >>= 1;
    }
  }
  return count;
}

// combining the root with a domain to ensure uniqueness of the signing message
static const ssz_def_t SIGNING_DATA[] = {
    SSZ_BYTES32("root"),    // the hashed root of the data to sign
    SSZ_BYTES32("domain")}; // the domain of the data to sign

static const ssz_def_t SIGNING_DATA_CONTAINER = SSZ_CONTAINER("SigningData", SIGNING_DATA);

bool eth_calculate_domain(chain_id_t chain_id, uint64_t slot, bytes32_t domain) {
  bytes32_t           base_digest = {0};
  const chain_spec_t* chain       = c4_eth_get_chain_spec(chain_id);
  if (!chain) return false;

  fork_id_t fork = c4_chain_fork_id(chain_id, epoch_for_slot(slot - 1, chain));
  if (!c4_eth_fork_data_root(chain, fork, base_digest)) return false;

  memcpy(domain, "\x07\x00\x00\x00", 4); // Domain-Type SYNC_COMMITTEE
  memcpy(domain + 4, base_digest, 28);   // last 28 bytes of the fork-data root
  return true;
}

static bool calculate_signing_message(verify_ctx_t* ctx, uint64_t slot, bytes32_t blockhash, bytes32_t signing_message) {
  uint8_t buffer[64] = {0};
  memcpy(buffer, blockhash, 32);
  if (!eth_calculate_domain(ctx->chain_id, slot, buffer + 32)) RETURN_VERIFY_ERROR(ctx, "unsupported chain!");
  ssz_hash_tree_root(ssz_ob(SIGNING_DATA_CONTAINER, bytes(buffer, 64)), signing_message);
  return true;
}

static c4_status_t c4_verify_headers_proof(verify_ctx_t* ctx, ssz_ob_t header, ssz_ob_t sync_committee_bits, ssz_ob_t sync_committee_signature, ssz_ob_t header_proof) {
  ssz_ob_t  headers           = ssz_get(&header_proof, "headers"); // the intermediate headers between the current block and the block with the signature
  ssz_ob_t  signed_header     = ssz_get(&header_proof, "header");  // the block matching the signature
  uint32_t  header_count      = ssz_len(headers);                  // the number of intermediate headers
  bytes32_t last_block_root   = {0};                               // last block root calculated from the current header
  uint8_t   header_bytes[112] = {0};                               // temp blockheader while calculating
  ssz_ob_t  header_ob         = {.bytes = bytes(header_bytes, sizeof(header_bytes)), .def = eth_ssz_type_for_denep(ETH_SSZ_BEACON_BLOCK_HEADER, C4_CHAIN_MAINNET)};
  ssz_hash_tree_root(header, last_block_root);

  for (size_t i = 0; i < header_count; i++) {
    ssz_ob_t h = ssz_at(headers, i);                  // we copy into the ssz header structure because the headers are only 80 bytes since the do not hold the parentRoot.
    memcpy(header_bytes, h.bytes.data, 16);           // slot and proposerIndex
    memcpy(header_bytes + 16, last_block_root, 32);   // parent root
    memcpy(header_bytes + 48, h.bytes.data + 16, 64); // state root and body root
    ssz_hash_tree_root(header_ob, last_block_root);   // compute the root of the header
  }

  if (memcmp(last_block_root, ssz_get(&signed_header, "parentRoot").bytes.data, 32))
    THROW_ERROR("invalid parent root for header proof!");

  return c4_verify_blockroot_signature(ctx, &signed_header, &sync_committee_bits, &sync_committee_signature, 0, NULL);
}

static c4_status_t c4_verify_historic_proof(verify_ctx_t* ctx, ssz_ob_t header, ssz_ob_t sync_committee_bits, ssz_ob_t sync_committee_signature, ssz_ob_t historic_proof) {
  bytes32_t block_root    = {0};
  bytes32_t state_root    = {0};
  ssz_ob_t  signed_header = ssz_get(&historic_proof, "header");

  // Derive the expected combined gindex locally. Never trust the value carried
  // in the proof: without this cross-check an attacker could supply any Merkle
  // path that terminates at some other `bytes32` position inside the BeaconState
  // tree (e.g. `block_roots[i]`, `state_roots[i]`,
  // `latest_block_header.parent_root`, ...) and have the verifier accept an
  // arbitrary `block_root` as a "historic block". The verifier below hashes
  // against `expected_gindex`, so both the position and the leaf are bound.
  uint64_t block_slot    = ssz_get_uint64(&header, "slot");
  uint64_t state_slot    = ssz_get_uint64(&signed_header, "slot");
  gindex_t expected_gidx = c4_historic_block_gindex(ctx->chain_id, block_slot, state_slot);
  uint64_t proof_gidx    = ssz_get_uint64(&historic_proof, "gindex");
  if (expected_gidx == 0)
    THROW_ERROR("invalid slot for historic proof gindex!");
  if (proof_gidx != (uint64_t) expected_gidx)
    THROW_ERROR("invalid gindex for historic proof!");

  ssz_hash_tree_root(header, block_root);
  ssz_verify_single_merkle_proof(ssz_get(&historic_proof, "proof").bytes, block_root, expected_gidx, state_root);

  if (memcmp(state_root, ssz_get(&signed_header, "stateRoot").bytes.data, 32))
    THROW_ERROR("invalid state root for historic proof!");

  return c4_verify_blockroot_signature(ctx, &signed_header, &sync_committee_bits, &sync_committee_signature, 0, NULL);
}

static c4_status_t verify_cl_header(verify_ctx_t* ctx, ssz_ob_t header, ssz_ob_t block_proof, bool safe_gindex) {
  ssz_ob_t cl_header_proof = ssz_get(&block_proof, "clHeaderProof");
  if (!cl_header_proof.def)
    THROW_ERROR("missing clHeaderProof!");

  ssz_ob_t sync_committee_bits      = ssz_get(&cl_header_proof, "sync_committee_bits");
  ssz_ob_t sync_committee_signature = ssz_get(&cl_header_proof, "sync_committee_signature");

  if (strcmp(cl_header_proof.def->name, ETH_SSZ_NAME_SIGNATURE) == 0) // direct proof - the signature matches the current header
    return c4_verify_blockroot_signature(ctx, &header, &sync_committee_bits, &sync_committee_signature, 0, NULL);

  if (strcmp(cl_header_proof.def->name, ETH_SSZ_NAME_HEADER_CHAIN) == 0) // header chain - the signature matches the signed header in the chain
    return c4_verify_headers_proof(ctx, header, sync_committee_bits, sync_committee_signature, cl_header_proof);

  if (strcmp(cl_header_proof.def->name, ETH_SSZ_NAME_HISTORIC) == 0)
    return c4_verify_historic_proof(ctx, header, sync_committee_bits, sync_committee_signature, cl_header_proof);

  if (strcmp(cl_header_proof.def->name, ETH_SSZ_NAME_SIGNATURE_FINALIZED) == 0) {
    // The leaf is the requested header. The gindex follows the attested header's fork
    // and the request tag: `"safe"` is the justified root, every other request is finalized.
    ssz_ob_t attested = ssz_get(&cl_header_proof, "header");
    uint64_t slot     = ssz_get_uint64(&attested, "slot");
    gindex_t gindex   = safe_gindex ? c4_current_justified_root_gindex(ctx->chain_id, slot)
                                    : c4_finalized_root_gindex(ctx->chain_id, slot);
    return c4_verify_signed_checkpoint_header(ctx, header, cl_header_proof, gindex);
  }

  THROW_ERROR("unsupported clHeaderProof variant!");
}

c4_status_t c4_verify_header(verify_ctx_t* ctx, ssz_ob_t header, ssz_ob_t block_proof) {
  return verify_cl_header(ctx, header, block_proof, eth_request_is_safe(ctx));
}

c4_status_t c4_verify_signed_checkpoint_header(verify_ctx_t* ctx, ssz_ob_t leaf_header, ssz_ob_t proof, gindex_t gindex) {
  if (gindex == 0) THROW_ERROR("invalid gindex for checkpoint header proof!");
  bytes32_t leaf       = {0};
  bytes32_t got        = {0};
  ssz_ob_t  attested   = ssz_get(&proof, "header");
  bytes_t   branch     = ssz_get(&proof, "proof").bytes;
  bytes_t   state_root = ssz_get(&attested, "stateRoot").bytes;
  ssz_ob_t  bits       = ssz_get(&proof, "sync_committee_bits");
  ssz_ob_t  sig        = ssz_get(&proof, "sync_committee_signature");

  ssz_hash_tree_root(leaf_header, leaf);
  if (!ssz_verify_multi_merkle_proof(branch, bytes(leaf, 32), &gindex, got) || memcmp(got, state_root.data, 32) != 0)
    THROW_ERROR("invalid state root for checkpoint header proof!");

  return c4_verify_blockroot_signature(ctx, &attested, &bits, &sig, 0, NULL);
}

c4_status_t c4_verify_blockroot_signature(verify_ctx_t* ctx, ssz_ob_t* header, ssz_ob_t* sync_committee_bits, ssz_ob_t* sync_committee_signature, uint64_t slot, bytes32_t pubkey_hash) {
  bytes32_t            root       = {0};
  c4_sync_validators_t sync_state = {0};
  bool                 valid      = false;
  const chain_spec_t*  spec       = c4_eth_get_chain_spec(ctx->chain_id);

  // Before the block-hash cache and the validator fetch: a cached signing root
  // does not say that this aggregate reached a supermajority.
  if (!sync_committee_bits || !c4_sync_committee_supermajority(sync_committee_bits->bytes)) THROW_ERROR("insufficient sync committee participation!");
  if (slot == 0) slot = ssz_get_uint64(header, "slot") + 1;
  if (slot == 0) THROW_ERROR("slot is missing in beacon header!");
  if (!spec) THROW_ERROR("unsupported chain id!");

  uint32_t period = slot >> (spec->slots_per_epoch_bits + spec->epochs_per_period_bits);

  // compute blockhash
  ssz_hash_tree_root(*header, root);

  // compute signing message and store it in root again
  calculate_signing_message(ctx, slot, root, root);

#ifdef BLOCK_HASH_CACHE
  valid = is_already_validated(root);
#endif

  log_debug_full("get validatore for period %d", period);
  // get the validators and make sure we have the right ones for the requested period
  TRY_ASYNC(c4_get_validators(ctx, period, &sync_state, pubkey_hash));

  // Require the light-client acceptance threshold: at least ceil(2/3 * 512) = 342
  // of the 512 sync committee members must have contributed to the aggregate
  // signature. Matches the SP1 guest's participation check so the native and
  // ZK-verified routes enforce the same rule.
  int participants = count_sync_participants(sync_committee_bits->bytes);
  if (participants < 0) {
#ifndef C4_STATIC_MEMORY
    safe_free(sync_state.validators.data);
#endif
    THROW_ERROR("sync_committee_bits must be exactly 64 bytes!");
  }
  if (participants * 3 < 512 * 2) {
#ifndef C4_STATIC_MEMORY
    safe_free(sync_state.validators.data);
#endif
    THROW_ERROR("insufficient sync committee participation!");
  }

  // verify the signature
  log_debug_full("verify bls signature");
  valid = valid || blst_verify(root, sync_committee_signature->bytes.data, sync_state.validators.data, 512, sync_committee_bits->bytes, sync_state.deserialized);
  log_debug_full("bls signature verified: %d", valid);
  // Edge case: Period transition without immediate finality
  // If the signature is invalid, try with the previous period's validators
  // This can happen when finality is delayed at the start of a new period
  // and the old sync committee keys are still valid
  if (!valid && period > 0) {
    log_debug_full("try to get validators from previous period %d", period - 1);
#ifndef C4_STATIC_MEMORY
    safe_free(sync_state.validators.data);
#endif
    // Try to get validators from previous period
    TRY_ASYNC(c4_get_validators(ctx, period - 1, &sync_state, NULL));

    // Verify again with previous period's validators
    valid = blst_verify(root, sync_committee_signature->bytes.data, sync_state.validators.data, 512, sync_committee_bits->bytes, sync_state.deserialized);
  }

#ifndef C4_STATIC_MEMORY
  safe_free(sync_state.validators.data);
#endif

  if (!valid)
    THROW_ERROR("invalid blockhash signature!");
#ifdef BLOCK_HASH_CACHE
  add_to_blockhash_cache(root);
#endif

  return C4_SUCCESS;
}

// Resolves the blockHash union variant: the proof references the block only by hash,
// which means the prover assumed the verifier has already verified and cached this
// header (hybrid mode or a client-provided last_block_hash).
static c4_status_t verify_block_by_blockhash(verify_ctx_t* ctx, ssz_ob_t block, bytes_t* el_header, bytes32_t block_hash) {
  if (block.bytes.len != 32) THROW_ERROR("invalid block hash length!");

  // the header may already be attached to this ctx as a cache snapshot
  // (re-execution after C4_PENDING or multiple proofs referencing the same block)
  bytes_t snapshot = c4_state_cache_get(&ctx->state, block.bytes.data);
  if (snapshot.data) {
    *el_header = snapshot;
    memcpy(block_hash, block.bytes.data, 32);
    return C4_SUCCESS;
  }

#ifdef EL_HEADER_CACHE
  bytes_t cached = c4_header_cache_get_el_header(ctx->chain_id, block.bytes.data, NULL);
  if (cached.data) {
    // hand the copy over to the state as a C4_DATA_TYPE_CACHE snapshot: it stays valid
    // for the lifetime of the verify_ctx and is freed automatically by c4_state_free().
    c4_state_cache_set(&ctx->state, block.bytes.data, cached);

    *el_header = cached;
    memcpy(block_hash, block.bytes.data, 32);
    return C4_SUCCESS;
  }
#endif
  // TODO(cache-miss fallback): instead of failing, a remote-prover verifier could issue
  // an eth_getBlockHeader data request here and verify the full block proof (handles the
  // rare eviction race between advertising last_block_hash and receiving the response).
  THROW_ERROR("referenced block header not found in the verifier cache!");
}

// Verifies the clProof union variant: checks the RLP header against the beacon block
// (merkle proof to the body root) and verifies the CL header signature chain.
// `safe_gindex` follows the request tag. `"safe"` uses the justified root, including
// when this proof is the L1 block nested inside an EEZ proof. The requirement that
// the variant be `signatureFinalized` stays on the outermost block.
static c4_status_t verify_block_by_blockproof(verify_ctx_t* ctx, ssz_ob_t block, bytes_t* el_header, bytes32_t block_hash, bool safe_gindex) {
  bytes_t   raw_header = ssz_get(&block, "elHeader").bytes;
  bytes32_t body_root  = {0};
  gindex_t  gindex     = ssz_get_uint64(&block, "gindex");
  ssz_ob_t  cl_header  = ssz_get(&block, "clHeader");
  keccak(raw_header, block_hash);
  ssz_verify_single_merkle_proof(
      ssz_get(&block, "blockhashBranch").bytes, block_hash,
      gindex,
      body_root);

  if (memcmp(body_root, ssz_get(&cl_header, "bodyRoot").bytes.data, 32))
    THROW_ERROR("invalid body root for cl proof!");

  // Pin the branch target to the fork-specific EL block-hash leaf inside
  // `BeaconBlockBody`. Without this cross-check a crafted proof could point at
  // any other bytes32 in the body (e.g. `graffiti`, `execution_payload.extra_data`)
  // and pass off arbitrary 32 bytes as the block hash. See `chain_spec.h` for
  // the exact per-fork semantics (Deneb..Fulu: `execution_payload.block_hash`,
  // Gloas: `signed_execution_payload_bid.message.parent_block_hash`).
  gindex_t expected_gindex = c4_execution_block_hash_gindex(ctx->chain_id, ssz_get_uint64(&cl_header, "slot"));
  if (expected_gindex == 0)
    THROW_ERROR("unsupported fork for cl proof gindex!");
  if (gindex != expected_gindex)
    THROW_ERROR("invalid gindex for cl proof!");

  TRY_ASYNC(verify_cl_header(ctx, cl_header, block, safe_gindex));

#ifdef EL_HEADER_CACHE
  // the header is now fully verified: cache it so follow-up proofs can reference
  // this block by hash only (blockHash variant of ETH_EL_PROOF_UNION).
  // A block number of 0 indicates an unparsable header field, do not key the cache on it.
  uint64_t block_number = eth_el_header_get_uint64(raw_header, EL_BLOCK_NUMBER);
  if (block_number) c4_header_cache_put(ctx->chain_id, block_number, block_hash, raw_header, NULL);
#endif
  *el_header = raw_header; // borrowed from the proof, valid for the lifetime of the ctx
  return C4_SUCCESS;
}

// C4_BLOCK_PROOF_HOOKS is defined centrally in `src/util/chains.h`.
static c4_verify_block_extra_fn verify_block_hooks[C4_BLOCK_PROOF_HOOKS];

void c4_register_block_proof_verify(chain_type_t chain_type, c4_verify_block_extra_fn fn) {
  if ((unsigned) chain_type >= C4_BLOCK_PROOF_HOOKS) return;
  verify_block_hooks[chain_type] = fn;
}

static c4_status_t verify_block_impl(verify_ctx_t* ctx, ssz_ob_t block, bytes_t* el_header, bytes32_t block_hash, bool outermost) {
  if (!block.def) THROW_ERROR("invalid block type!");
  // Only the request's own block must be the checkpoint the tag names. A nested L1 or
  // eip2935 proof keeps the chain id or the method args of the outer request, so
  // the tag check stays on the outermost call of a chain that has a consensus layer.
  if (outermost && c4_get_l1_chain_id_for_l2(ctx->chain_id) == ctx->chain_id &&
      (eth_request_is_finalized(ctx) || eth_request_is_safe(ctx))) {
    const char* required = eth_request_is_safe(ctx) ? "safe block requires a signatureFinalized proof"
                                                    : "finalized block requires a signatureFinalized proof";
    if (strcmp(block.def->name, ETH_SSZ_NAME_CL_PROOF) != 0)
      THROW_ERROR(required);
    ssz_ob_t cl_header_proof = ssz_get(&block, "clHeaderProof");
    if (!cl_header_proof.def || strcmp(cl_header_proof.def->name, ETH_SSZ_NAME_SIGNATURE_FINALIZED) != 0)
      THROW_ERROR(required);
  }
  if (strcmp(block.def->name, ETH_SSZ_NAME_BLOCK_HASH) == 0)
    return verify_block_by_blockhash(ctx, block, el_header, block_hash);

  if (strcmp(block.def->name, ETH_SSZ_NAME_CL_PROOF) == 0) {
    // A chain that settles on another chain (EEZ, Arbitrum One) has no consensus layer
    // of its own. A clProof would authenticate a block of that other chain, never one
    // of this chain. The chain hook verifies its inner L1 proof with the L1 chain id,
    // so it passes here.
    if (c4_get_l1_chain_id_for_l2(ctx->chain_id) != ctx->chain_id)
      THROW_ERROR("clProof is not valid for a chain without its own consensus layer!");
    return verify_block_by_blockproof(ctx, block, el_header, block_hash, eth_request_is_safe(ctx));
  }

  if (strcmp(block.def->name, ETH_SSZ_NAME_WITNESS_PROOF) == 0)
    THROW_ERROR("witnessProof is not implemented yet");

  // The history contract stores the hash of an older block in the state of a newer
  // block of the same chain. That does not depend on how the newer block was proven,
  // so every chain accepts the variant. A nested eip2935 proof comes back through
  // this function; `ssz_is_valid` bounds that depth before a request is verified.
  if (strcmp(block.def->name, ETH_SSZ_NAME_EIP2935) == 0)
    return c4_verify_eip2935_block(ctx, block, el_header, block_hash);

  unsigned type = (unsigned) c4_chain_type(ctx->chain_id);
  if (type < C4_BLOCK_PROOF_HOOKS && verify_block_hooks[type])
    return verify_block_hooks[type](ctx, block, el_header, block_hash);

  THROW_ERROR("invalid block type!");
}

c4_status_t c4_verify_block(verify_ctx_t* ctx, ssz_ob_t block, bytes_t* el_header, bytes32_t block_hash) {
  // Set for the whole call, including a nested eip2935 or L1 proof, and cleared on
  // every return. A `C4_PENDING` retry therefore starts again at the request's own block.
  // `ssz_is_valid` rejects an object nested past `SSZ_MAX_NESTING` before verification.
  bool outermost = (ctx->flags & VERIFY_FLAG_INNER_BLOCK) == 0;
  if (outermost) ctx->flags |= VERIFY_FLAG_INNER_BLOCK;
  c4_status_t status = verify_block_impl(ctx, block, el_header, block_hash, outermost);
  if (outermost) ctx->flags &= ~VERIFY_FLAG_INNER_BLOCK;
  return status;
}
