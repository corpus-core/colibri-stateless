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

#ifndef ETH_SSZ_TYPES_H
#define ETH_SSZ_TYPES_H

#ifdef __cplusplus
extern "C" {
#endif

#include "chain_spec.h"
#include "ssz.h"

typedef enum {
  // beacon (fork-resolved via eth_ssz_type_for_fork)
  ETH_SSZ_SIGNED_BEACON_BLOCK_CONTAINER               = 1,
  ETH_SSZ_BEACON_BLOCK_BODY_CONTAINER                 = 2,
  ETH_SSZ_BEACON_BLOCK_HEADER                         = 3,
  ETH_SSZ_EXECUTION_PAYLOAD_CONTAINER                 = 4,
  ETH_SSZ_SIGNED_EXECUTION_PAYLOAD_ENVELOPE_CONTAINER = 5,

  // C4Request
  ETH_SSZ_VERIFY_REQUEST = 6,

  // C4_REQUEST_PROOFS_UNION (indices 1..9)
  ETH_SSZ_VERIFY_ACCOUNT_PROOF           = 7,  // union 1
  ETH_SSZ_VERIFY_TRANSACTION_PROOF       = 8,  // union 2
  ETH_SSZ_VERIFY_RECEIPT_PROOF           = 9,  // union 3
  ETH_SSZ_VERIFY_LOGS_PROOF              = 10, // union 4
  ETH_SSZ_VERIFY_LOGS_COMPLETENESS_PROOF = 11, // union 5
  ETH_SSZ_VERIFY_CALL_PROOF              = 12, // union 6
  ETH_SSZ_VERIFY_BLOCK_PROOF             = 13, // union 7
  ETH_SSZ_VERIFY_BLOCK_RECEIPTS_PROOF    = 14, // union 8
  ETH_SSZ_VERIFY_SYNC_PROOF              = 15, // union 9

  // C4_ETH_REQUEST_DATA_UNION
  ETH_SSZ_DATA_NONE           = 16,
  ETH_SSZ_DATA_HASH32         = 17,
  ETH_SSZ_DATA_BYTES          = 18,
  ETH_SSZ_DATA_UINT256        = 19,
  ETH_SSZ_DATA_TX             = 20,
  ETH_SSZ_DATA_RECEIPT        = 21,
  ETH_SSZ_DATA_LOGS           = 22,
  ETH_SSZ_DATA_BLOCK          = 23,
  ETH_SSZ_DATA_PROOF          = 24,
  ETH_SSZ_DATA_SIMULATION     = 25,
  ETH_SSZ_DATA_BLOCK_HEADER   = 26,
  ETH_SSZ_DATA_BLOCK_RECEIPTS = 27,

  // C4_ETH_REQUEST_SYNCDATA_UNION
  ETH_SSZ_VERIFY_LC_SYNCDATA = 28, // `LCSyncData`   (union index 1)
  ETH_SSZ_VERIFY_ZK_SYNCDATA         = 29, // `ZKSyncDataV6` (union index 2)
  ETH_SSZ_VERIFY_ARB_SIGNER_SYNC     = 38, // `arbSignerSyncData` (union index 3)

  // Resolves to the `checkpoint` variant of `ETH_HEADER_PROOFS_UNION`
  // (structurally identical to the bootstrap union's CheckpointProof).
  ETH_SSZ_VERIFY_CHECKPOINT_PROOF = 30,

  // ETH_EL_PROOF_UNION / ETH_BLOCK_BODY_UNION
  ETH_SSZ_CL_HEADER_PROOF      = 31, // ETH_EL_PROOF_UNION index 1
  ETH_SSZ_SEQUENCER_PROOF      = 32, // ETH_EL_PROOF_UNION index 2
  ETH_SSZ_WITNESS_HEADER_PROOF = 33, // ETH_EL_PROOF_UNION index 3
  ETH_SSZ_EL_BLOCK_CONTENT     = 34, // ETH_BLOCK_BODY_UNION content variant
  ETH_SSZ_EEZ_L1_PROOF         = 35, // ETH_EL_PROOF_UNION index 4
  ETH_SSZ_EIP2935_PROOF        = 36, // ETH_EL_PROOF_UNION index 5
  ETH_SSZ_ARB_FEED_PROOF       = 37, // ETH_EL_PROOF_UNION index 6

} eth_ssz_type_t;

/**
 * Wire names of SSZ union variants that the prover and verifier recognize by comparing `ssz_def_t.name`.
 *
 * The variant in the union definition and every `strcmp` against that variant use the same macro.
 * Renaming the macro value keeps the definition and the checks on the same spelling.
 * These are variant names, distinct from the `eth_ssz_type_t` ids above.
 *
 * `ETH_EL_PROOF_UNION`:
 */
#define ETH_SSZ_NAME_BLOCK_HASH      "blockHash"
#define ETH_SSZ_NAME_CL_PROOF        "clProof"
#define ETH_SSZ_NAME_SEQUENCER_PROOF "sequencerProof"
#define ETH_SSZ_NAME_WITNESS_PROOF   "witnessProof"
#define ETH_SSZ_NAME_EEZ_L1_PROOF    "eezL1Proof"
#define ETH_SSZ_NAME_EIP2935         "eip2935"
#define ETH_SSZ_NAME_ARB_FEED_PROOF  "arbFeedProof"
/** `ETH_HEADER_PROOFS_UNION`: */
#define ETH_SSZ_NAME_SIGNATURE             "signature"
#define ETH_SSZ_NAME_HISTORIC              "historic"
#define ETH_SSZ_NAME_HEADER_CHAIN          "headerChain"
#define ETH_SSZ_NAME_CHECKPOINT            "checkpoint"
#define ETH_SSZ_NAME_SIGNATURE_FINALIZED   "signatureFinalized"
/** `C4_ETH_SYNCDATA_BOOTSTRAP_UNION` (the checkpoint variant; the header-proof variant is `ETH_SSZ_NAME_CHECKPOINT`): */
#define ETH_SSZ_NAME_CHECKPOINT_PROOF "CheckpointProof"
/** `C4_ETH_REQUEST_SYNCDATA_UNION`: */
#define ETH_SSZ_NAME_LC_SYNC_DATA         "LCSyncData"
#define ETH_SSZ_NAME_ZK_SYNC_DATA         "ZKSyncData"
#define ETH_SSZ_NAME_ARB_SIGNER_SYNC_DATA "arbSignerSyncData"
/** `ETH_SEQUENCER_PAYLOAD_UNION`: */
#define ETH_SSZ_NAME_COMPRESSED_ZSTD "compressed_zstd"
#define ETH_SSZ_NAME_UNCOMPRESSED    "uncompressed"
/** `ETH_COMPLETENESS_BLOCK_UNION`: */
#define ETH_SSZ_NAME_FULL_RECEIPTS "FullReceipts"
/** `ETH_BLOCK_BODY_UNION`: */
#define ETH_SSZ_NAME_BLOCK_CONTENT "content"

const ssz_def_t* eth_ssz_type_for_fork(eth_ssz_type_t type, fork_id_t fork, chain_id_t chain_id);

// forks
const ssz_def_t* eth_ssz_type_for_denep(eth_ssz_type_t type, chain_id_t chain_id);
const ssz_def_t* eth_ssz_type_for_electra(eth_ssz_type_t type, chain_id_t chain_id);
const ssz_def_t* eth_ssz_type_for_gloas(eth_ssz_type_t type, chain_id_t chain_id);
/**
 * Returns the SSZ definition of a beacon type for the Heze fork.
 *
 * Heze changes `BeaconBlockBody` (EIP-8015) and `ExecutionRequests` (EIP-8483).
 * All other types resolve to their Gloas definition.
 *
 * @param type the requested type
 * @param chain_id the chain to resolve
 * @return the SSZ definition, or NULL if the type is not fork-specific
 */
const ssz_def_t* eth_ssz_type_for_heze(eth_ssz_type_t type, chain_id_t chain_id);

#ifdef PROVER
/**
 * Returns the SSZ container definition for the execution payload of the given chain.
 * The returned pointer references the `executionPayload` entry inside the
 * `BeaconBlockBody` container, so it carries the correct container name and child layout.
 *
 * @param chain_id the chain to resolve (Gnosis chains get `GNOSIS_EXECUTION_PAYLOAD`)
 * @return pointer to the `ssz_def_t` container (never NULL for known chains)
 */
const ssz_def_t* c4_eth_execution_payload_def(chain_id_t chain_id);
#endif
/**
 * Checks whether a fork uses the light-client layout introduced with Gloas
 * (header with `executionBlockHash`, same gindices and branch depths).
 *
 * Forks are listed explicitly, so a later fork with another light-client
 * layout does not opt in silently.
 *
 * @param fork fork identifier
 * @return `true` for Gloas and Heze
 */
static inline bool c4_fork_has_gloas_light_client(fork_id_t fork) {
  return fork == C4_FORK_GLOAS || fork == C4_FORK_HEZE;
}
const ssz_def_t* eth_get_light_client_update(fork_id_t fork);
const ssz_def_t* eth_get_light_client_bootstrap(fork_id_t fork);

// Wire size of a Gloas LightClientFinalityUpdate (fully fixed):
// 2 * 496-byte light-client headers + 9 * 32 finality branch + 160-byte sync aggregate + 8-byte signature slot.
#define C4_GLOAS_LIGHT_CLIENT_FINALITY_UPDATE_SIZE 1448u
// Fixed preamble of a Fulu LightClientFinalityUpdate. The first SSZ offset equals this length.
// Two 4-byte offsets + 7 * 32 finality branch + 160-byte sync aggregate + 8-byte signature slot.
#define C4_FULU_LIGHT_CLIENT_FINALITY_UPDATE_FIXED 400u

/**
 * Returns the SSZ container for a `LightClientFinalityUpdate`.
 *
 * Fulu keeps the Electra light-client header and a finality branch of length 7.
 * Gloas uses its own header and a branch of length 9, and Heze keeps that layout. Earlier forks have no definition here.
 *
 * @param fork fork identifier
 * @return container definition, or NULL when `fork` is not Fulu, Gloas or Heze
 */
const ssz_def_t* eth_get_light_client_finality_update(fork_id_t fork);

/**
 * Classifies a raw `LightClientFinalityUpdate` body without the `Eth-Consensus-Version` header.
 *
 * A Gloas update is exactly `C4_GLOAS_LIGHT_CLIENT_FINALITY_UPDATE_SIZE` bytes.
 * Heze shares that layout and is reported as Gloas, since the bytes do not tell them apart.
 * A longer body whose first little-endian offset equals `C4_FULU_LIGHT_CLIENT_FINALITY_UPDATE_FIXED`
 * is Fulu (and Electra, which shares that layout). Anything else is unsupported.
 *
 * @param raw response body
 * @return `C4_FORK_GLOAS`, `C4_FORK_FULU`, or `C4_FORK_INVALID`
 */
fork_id_t c4_eth_finality_update_fork(bytes_t raw);
//  c4 specific
const ssz_def_t*       eth_ssz_verification_type(eth_ssz_type_t type);
extern const ssz_def_t ssz_transactions_bytes;
extern const ssz_def_t BEACON_BLOCK_HEADER[5];
extern const ssz_def_t LIGHT_CLIENT_HEADER[3];
extern const ssz_def_t SYNC_COMMITTEE[2];
extern const ssz_def_t SYNC_AGGREGATE[2];
extern const ssz_def_t DENEP_LIGHT_CLIENT_BOOTSTRAP[3];
extern const ssz_def_t ELECTRA_LIGHT_CLIENT_BOOTSTRAP[3];
extern const ssz_def_t DENEP_LIGHT_CLIENT_UPDATE[7];
extern const ssz_def_t ELECTRA_LIGHT_CLIENT_UPDATE[7];
extern const ssz_def_t GLOAS_LIGHT_CLIENT_HEADER[3];
extern const ssz_def_t GLOAS_LIGHT_CLIENT_BOOTSTRAP[3];
extern const ssz_def_t GLOAS_LIGHT_CLIENT_UPDATE[7];
extern const ssz_def_t FULU_LIGHT_CLIENT_FINALITY_UPDATE_CONTAINER;
extern const ssz_def_t GLOAS_LIGHT_CLIENT_FINALITY_UPDATE_CONTAINER;
extern const ssz_def_t DENEP_EXECUTION_PAYLOAD[17];
extern const ssz_def_t GNOSIS_EXECUTION_PAYLOAD[17];
extern const ssz_def_t DENEP_WITHDRAWAL_CONTAINER;
extern const ssz_def_t C4_ETH_REQUEST_DATA_UNION[12];
extern const ssz_def_t C4_ETH_REQUEST_SYNCDATA_UNION[4];

#define ssz_builder_for_type(typename) \
  (ssz_builder_t) { .def = eth_ssz_verification_type(typename), .fixed = (buffer_t) {.data = (bytes_t) {.data = NULL, .len = 0}, .allocated = 0}, .dynamic = (buffer_t) {.data = (bytes_t) {.data = NULL, .len = 0}, .allocated = 0} }

#define BLOCK_HEADER_FIELD_COUNT 14

#ifdef __cplusplus
}
#endif

#endif
