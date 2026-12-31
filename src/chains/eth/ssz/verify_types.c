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

// title: C4 ETH Request
// description: The SSZ union type defintions defining datastructure of a proof for eth.

#include "beacon_types.h"
#include "bytes.h"
#include "ssz.h"
#include <stdio.h>
#include <stdlib.h>
// Helper type definition for byte arrays with large maximum size (1GB).
// `ssz_bytes_1gib` is ByteList[1073741824], the same ceiling as `SSZ_MAX_BYTES`.
static const ssz_def_t ssz_bytes_1gib = SSZ_BYTES("Bytes", 1073741824);
// Forward declaration for ETH_LC_SYNCDATA (defined later after includes)
static const ssz_def_t ETH_LC_SYNCDATA[2];
static const ssz_def_t ETH_ZK_SYNCDATA[6];
#include "verify_data_types.h"
#include "verify_proof_types.h"

/**
 * Finds the index of a target definition within an array of SSZ definitions.
 * Searches for a container type whose elements pointer matches the target.
 *
 * @param array Array of SSZ definitions to search
 * @param len Length of the array
 * @param target Target definition to find (compares elements pointer)
 * @return Index of the matching definition, or 0 if not found
 */
static inline size_t array_idx(const ssz_def_t* array, size_t len, const ssz_def_t* target) {
  for (size_t i = 0; i < len; i++) {
    // >= SSZ_TYPE_CONTAINER matches any def whose first union member is a child-def
    // pointer (container, vector, list, union and the progressive variants)
    if (array[i].type >= SSZ_TYPE_CONTAINER && array[i].def.container.elements == target) return i;
  }
  return 0;
}
// Macro to get the index of a target definition in an array
#define ARRAY_IDX(a, target) array_idx(a, sizeof(a) / sizeof(ssz_def_t), target)
// Macro to get a pointer to the definition at the index of the target in an array
#define ARRAY_TYPE(a, target) a + array_idx(a, sizeof(a) / sizeof(ssz_def_t), target)

// : Ethereum

// :: Proofs

// ::: Ethereum Main Proof Request
//
// The proofs are always wrapped into a ssz-container with the name `C4Request`.
// This Container holds the a version (4 bytes) and unions for different proof types.
//
//  The 4 `Version` Bytes are encoded as `dom, major, minor, patch`.
//  - 0 : `domain` . describe which chain-type is used. 1 =  ethereum
//  - 1 : `major` . the major version of the prover.
//  - 2 : `minor` . the minor version of the prover.
//  - 3 : `patch` . the patch version of the prover.
//
// The `data` union can hold different types which represents the final data to be verified.
//
// The `proof` union can hold different types which represents the proof of the data.
//
// The `sync_data` union holds optional data used to update the sync_committee.
// Most of the time, this is empty since syncing the pubkey only is used whenever it is needed. But the structure
// allows to include those sync_proofs enabling a fully stateless proof.
//
//

// A List of possible types of data matching the Proofs
const ssz_def_t C4_ETH_REQUEST_DATA_UNION[12] = {
    SSZ_NONE,
    SSZ_BYTES32("hash"),                                           // the blockhash  which is used for blockhash proof
    SSZ_PROG_BYTES("bytes"),                                       // the bytes of the data
    SSZ_UINT256("value"),                                          // the balance of an account
    SSZ_CONTAINER("EthTransactionData", ETH_TX_DATA),              // the transaction data
    SSZ_CONTAINER("EthReceiptData", ETH_RECEIPT_DATA),             // the transaction receipt
    SSZ_PROG_LIST("EthLogs", ETH_RECEIPT_DATA_LOG_CONTAINER),      // result of eth_getLogs
    SSZ_CONTAINER("EthBlockData", ETH_BLOCK_DATA),                 // the block data
    SSZ_CONTAINER("EthProofData", ETH_PROOF_DATA),                 // the result of an eth_getProof
    SSZ_CONTAINER("SimulationResult", ETH_SIMULATION_RESULT),      // the result of an colibri_simulateTransaction
    SSZ_CONTAINER("EthBlockHeaderData", ETH_BLOCK_HEADER_DATA),    // compact block header data
    SSZ_PROG_LIST("EthBlockReceipts", ETH_RECEIPT_DATA_CONTAINER), // all receipts of a block
};

// A List of possible types of proofs matching the Data.
// Existing indices 1..4 stay frozen (Account/Tx/Receipt/Logs). LogsCompleteness
// sits next to Logs; SyncProof is last. The former top-level WitnessProof was
// removed — witness attestations live as `ETH_EL_PROOF_UNION` index 3.
static const ssz_def_t C4_REQUEST_PROOFS_UNION[] = {
    SSZ_NONE,
    SSZ_CONTAINER("AccountProof", ETH_ACCOUNT_PROOF),                    //  1: Account (eth_getBalance, eth_getStorageAt, ...)
    SSZ_CONTAINER("TransactionProof", ETH_TRANSACTION_PROOF),            //  2: Transaction (eth_getTransactionByHash, ...)
    SSZ_CONTAINER("ReceiptProof", ETH_RECEIPT_PROOF),                    //  3: TransactionReceipt
    SSZ_PROG_LIST("LogsProof", ETH_LOGS_BLOCK_CONTAINER),                //  4: Logs inclusion (eth_getLogs / eth_verifyLogs)
    SSZ_CONTAINER("LogsCompletenessProof", ETH_LOGS_COMPLETENESS_PROOF), //  5: Logs completeness over a contiguous block range
    SSZ_CONTAINER("CallProof", ETH_CALL_PROOF),                          //  6: Call (eth_call)
    SSZ_CONTAINER("BlockProof", ETH_BLOCK_PROOF),                        //  7: BlockData (body union: NONE = header-only proof)
    SSZ_CONTAINER("BlockReceiptsProof", ETH_BLOCK_RECEIPTS_PROOF),       //  8: All receipts of a block
    SSZ_CONTAINER("SyncProof", ETH_SYNC_PROOF),                          //  9: Sync-committee transition input for zk
};

// A List of possible types of sync data used to update the sync state by verifying the transition from the last period to the required.
// Existing indices (1..3) are frozen for wire compatibility with released clients;
// the Gloas variant is appended at index 4.
static const ssz_def_t C4_ETH_SYNCDATA_BOOTSTRAP_UNION[] = {
    SSZ_NONE,
    SSZ_CONTAINER("DenepLightClientBootstrap", DENEP_LIGHT_CLIENT_BOOTSTRAP),     // 1: Deneb-fork structured LightClient Bootstrap
    SSZ_CONTAINER("ElectraLightClientBootstrap", ELECTRA_LIGHT_CLIENT_BOOTSTRAP), // 2: Electra-fork structured LightClient Bootstrap
    SSZ_CONTAINER(ETH_SSZ_NAME_CHECKPOINT_PROOF, ETH_CHECKPOINT_PROOF),           // 3: slim WSP anchor (header + currentSyncCommitteeBranch + aggregate)
    SSZ_CONTAINER("GloasLightClientBootstrap", GLOAS_LIGHT_CLIENT_BOOTSTRAP)      // 4: Gloas-fork structured LightClient Bootstrap
};

// A List of LightClient Updates as returned from light_client/updates endpoint.
static const ssz_def_t C4_ETH_SYNCDATA_UPDATE_UNION[] = {
    SSZ_CONTAINER("DenepLightClientUpdate", DENEP_LIGHT_CLIENT_UPDATE),     // 0: Deneb-fork structured LightClient Update
    SSZ_CONTAINER("ElectraLightClientUpdate", ELECTRA_LIGHT_CLIENT_UPDATE), // 1: Electra-fork structured LightClient Update
    SSZ_CONTAINER("GloasLightClientUpdate", GLOAS_LIGHT_CLIENT_UPDATE)      // 2: Gloas-fork structured LightClient Update
};

// The nested `sync_data` field points at this union. The length is fixed because
// the union also contains the container, so `sizeof` of the union cannot be used.
extern const ssz_def_t C4_ETH_REQUEST_SYNCDATA_UNION[];

// Proves that `signer` is a batch poster. `account` is the L1 account proof.
// `sync_data` is the L1 prover's own sync update (none, light client, or ZK).
static const ssz_def_t ARB_SIGNER_SYNCDATA[] = {
    SSZ_ADDRESS("signer"),
    SSZ_CONTAINER("account", ETH_ACCOUNT_PROOF),
    SSZ_UNION("sync_data", C4_ETH_REQUEST_SYNCDATA_UNION),
};

// A Union of possible types of sync data used to update the sync state by verifying the transition from the last period to the required.
const ssz_def_t C4_ETH_REQUEST_SYNCDATA_UNION[] = {
    SSZ_NONE,
    SSZ_CONTAINER(ETH_SSZ_NAME_LC_SYNC_DATA, ETH_LC_SYNCDATA),             // Light Client Sync Data
    SSZ_CONTAINER(ETH_SSZ_NAME_ZK_SYNC_DATA, ETH_ZK_SYNCDATA),             // ZK Proof Sync Data (356-byte Groth16)
    SSZ_CONTAINER(ETH_SSZ_NAME_ARB_SIGNER_SYNC_DATA, ARB_SIGNER_SYNCDATA), // Arbitrum batch poster, proven on L1
};

// the main container defining the incoming data processed by the verifier
static const ssz_def_t C4_REQUEST[] = {
    SSZ_BYTE_VECTOR("version", 4),                          // the [domain, major, minor, patch] version of the request, domain=1 = eth
    SSZ_UNION("data", C4_ETH_REQUEST_DATA_UNION),           // the data to proof
    SSZ_UNION("proof", C4_REQUEST_PROOFS_UNION),            // the proof of the data
    SSZ_UNION("sync_data", C4_ETH_REQUEST_SYNCDATA_UNION)}; // the sync data containing proofs for the transition between the two periods

// The main container type definition for C4Request, wrapping all request fields
static const ssz_def_t C4_REQUEST_CONTAINER = SSZ_CONTAINER("C4Request", C4_REQUEST);

// Union type for a single LightClient Update, which can be either Deneb or Electra format
static const ssz_def_t C4_ETH_SYNCDATA_UPDATE = SSZ_UNION("updates", C4_ETH_SYNCDATA_UPDATE_UNION);

/**
 * Returns the SSZ definition for a LightClient Update based on the fork ID.
 * Maps fork identifiers to the corresponding update type in the union array.
 *
 * @param fork Fork identifier (C4_FORK_DENEB, C4_FORK_ELECTRA, C4_FORK_FULU, C4_FORK_GLOAS, C4_FORK_HEZE)
 * @return Pointer to the SSZ definition for the update type, or NULL for unsupported forks
 */
const ssz_def_t* eth_get_light_client_update(fork_id_t fork) {
  switch (fork) {
    case C4_FORK_DENEB:
      return C4_ETH_SYNCDATA_UPDATE_UNION;
    case C4_FORK_ELECTRA:
    case C4_FORK_FULU:
      // Fulu keeps the Electra LightClientUpdate layout (branch depths unchanged).
      return C4_ETH_SYNCDATA_UPDATE_UNION + 1;
    case C4_FORK_GLOAS:
    case C4_FORK_HEZE:
      // Heze keeps the Gloas light-client layout and gindices, so it needs no union variant of its own.
      return C4_ETH_SYNCDATA_UPDATE_UNION + 2;
    default:
      return NULL;
  }
}

/**
 * Returns the SSZ definition for a LightClient Bootstrap based on the fork ID.
 * This is the single source of truth for mapping a fork to the correct bootstrap
 * container, so callers do not have to keep local fork -> array-pointer switches
 * in sync when new forks are added.
 *
 * @param fork Fork identifier
 * @return Pointer to the SSZ container definition for the bootstrap variant, or NULL for unsupported forks
 */
const ssz_def_t* eth_get_light_client_finality_update(fork_id_t fork) {
  switch (fork) {
    case C4_FORK_FULU:
      return &FULU_LIGHT_CLIENT_FINALITY_UPDATE_CONTAINER;
    case C4_FORK_GLOAS:
    case C4_FORK_HEZE:
      return &GLOAS_LIGHT_CLIENT_FINALITY_UPDATE_CONTAINER;
    default:
      return NULL;
  }
}

fork_id_t c4_eth_finality_update_fork(bytes_t raw) {
  if (!raw.data || raw.len < 4) return C4_FORK_INVALID;
  // Length wins over the first offset: a Gloas slot can numerically equal the Fulu preamble.
  if (raw.len == C4_GLOAS_LIGHT_CLIENT_FINALITY_UPDATE_SIZE) return C4_FORK_GLOAS;
  if (raw.len > C4_FULU_LIGHT_CLIENT_FINALITY_UPDATE_FIXED &&
      uint32_from_le(raw.data) == C4_FULU_LIGHT_CLIENT_FINALITY_UPDATE_FIXED)
    return C4_FORK_FULU;
  return C4_FORK_INVALID;
}

const ssz_def_t* eth_get_light_client_bootstrap(fork_id_t fork) {
  switch (fork) {
    case C4_FORK_PHASE0:
    case C4_FORK_ALTAIR:
    case C4_FORK_BELLATRIX:
    case C4_FORK_CAPELLA:
    case C4_FORK_DENEB:
      return C4_ETH_SYNCDATA_BOOTSTRAP_UNION + 1; // DenepLightClientBootstrap
    case C4_FORK_ELECTRA:
    case C4_FORK_FULU:
      return C4_ETH_SYNCDATA_BOOTSTRAP_UNION + 2; // ElectraLightClientBootstrap
    case C4_FORK_GLOAS:
    case C4_FORK_HEZE:
      return C4_ETH_SYNCDATA_BOOTSTRAP_UNION + 4; // GloasLightClientBootstrap
    default:
      return NULL;
  }
}

/**
 * Returns the SSZ type definition for a given verification type enum.
 * Maps eth_ssz_type_t enum values to their corresponding SSZ definition pointers.
 * Used to retrieve the correct type definition for parsing and validating SSZ-encoded proof data.
 *
 * @param type The verification type enum value
 * @return Pointer to the corresponding SSZ definition, or NULL for invalid types
 */
const ssz_def_t* eth_ssz_verification_type(eth_ssz_type_t type) {
  switch (type) {
    case ETH_SSZ_VERIFY_REQUEST:
      return &C4_REQUEST_CONTAINER;
    case ETH_SSZ_VERIFY_ACCOUNT_PROOF:
      return ARRAY_TYPE(C4_REQUEST_PROOFS_UNION, ETH_ACCOUNT_PROOF);
    case ETH_SSZ_VERIFY_TRANSACTION_PROOF:
      return ARRAY_TYPE(C4_REQUEST_PROOFS_UNION, ETH_TRANSACTION_PROOF);
    case ETH_SSZ_VERIFY_RECEIPT_PROOF:
      return ARRAY_TYPE(C4_REQUEST_PROOFS_UNION, ETH_RECEIPT_PROOF);
    case ETH_SSZ_VERIFY_LOGS_PROOF:
      return ARRAY_TYPE(C4_REQUEST_PROOFS_UNION, &ETH_LOGS_BLOCK_CONTAINER);
    case ETH_SSZ_VERIFY_CALL_PROOF:
      return ARRAY_TYPE(C4_REQUEST_PROOFS_UNION, ETH_CALL_PROOF);
    case ETH_SSZ_VERIFY_SYNC_PROOF:
      return ARRAY_TYPE(C4_REQUEST_PROOFS_UNION, ETH_SYNC_PROOF);
    case ETH_SSZ_VERIFY_BLOCK_PROOF:
      return ARRAY_TYPE(C4_REQUEST_PROOFS_UNION, ETH_BLOCK_PROOF);
    case ETH_SSZ_DATA_NONE:
      return C4_ETH_REQUEST_DATA_UNION;
    case ETH_SSZ_DATA_HASH32:
      return C4_ETH_REQUEST_DATA_UNION + 1;
    case ETH_SSZ_DATA_BYTES:
      return C4_ETH_REQUEST_DATA_UNION + 2;
    case ETH_SSZ_DATA_UINT256:
      return C4_ETH_REQUEST_DATA_UNION + 3;
    case ETH_SSZ_DATA_TX:
      return C4_ETH_REQUEST_DATA_UNION + 4;
    case ETH_SSZ_DATA_RECEIPT:
      return C4_ETH_REQUEST_DATA_UNION + 5;
    case ETH_SSZ_DATA_LOGS:
      return C4_ETH_REQUEST_DATA_UNION + 6;
    case ETH_SSZ_DATA_BLOCK:
      return C4_ETH_REQUEST_DATA_UNION + 7;
    case ETH_SSZ_DATA_PROOF:
      return C4_ETH_REQUEST_DATA_UNION + 8;
    case ETH_SSZ_DATA_SIMULATION:
      return C4_ETH_REQUEST_DATA_UNION + 9;
    case ETH_SSZ_DATA_BLOCK_HEADER:
      return C4_ETH_REQUEST_DATA_UNION + 10;
    case ETH_SSZ_VERIFY_BLOCK_RECEIPTS_PROOF:
      return ARRAY_TYPE(C4_REQUEST_PROOFS_UNION, ETH_BLOCK_RECEIPTS_PROOF);
    case ETH_SSZ_DATA_BLOCK_RECEIPTS:
      return C4_ETH_REQUEST_DATA_UNION + 11;
    case ETH_SSZ_VERIFY_LOGS_COMPLETENESS_PROOF:
      return ARRAY_TYPE(C4_REQUEST_PROOFS_UNION, ETH_LOGS_COMPLETENESS_PROOF);
    case ETH_SSZ_VERIFY_CHECKPOINT_PROOF:
      return ARRAY_TYPE(ETH_HEADER_PROOFS_UNION, ETH_CHECKPOINT_PROOF);
    case ETH_SSZ_VERIFY_LC_SYNCDATA:
      return C4_ETH_REQUEST_SYNCDATA_UNION + 1;
    case ETH_SSZ_VERIFY_ZK_SYNCDATA:
      return C4_ETH_REQUEST_SYNCDATA_UNION + 2;
    case ETH_SSZ_VERIFY_ARB_SIGNER_SYNC:
      return C4_ETH_REQUEST_SYNCDATA_UNION + 3;
    case ETH_SSZ_CL_HEADER_PROOF:
      return ARRAY_TYPE(ETH_EL_PROOF_UNION, ETH_CL_HEADER_PROOF);
    case ETH_SSZ_EL_BLOCK_CONTENT:
      return ARRAY_TYPE(ETH_BLOCK_BODY_UNION, ETH_BLOCK_BODY_CONTENT);
    case ETH_SSZ_SEQUENCER_PROOF:
      return ARRAY_TYPE(ETH_EL_PROOF_UNION, ETH_SEQUENCER_PROOF);
    case ETH_SSZ_WITNESS_HEADER_PROOF:
      return ARRAY_TYPE(ETH_EL_PROOF_UNION, ETH_WITNESS_HEADER_PROOF);
    case ETH_SSZ_EEZ_L1_PROOF:
      return ARRAY_TYPE(ETH_EL_PROOF_UNION, EEZ_L1_PROOF);
    case ETH_SSZ_EIP2935_PROOF:
      return ARRAY_TYPE(ETH_EL_PROOF_UNION, ETH_EIP2935_PROOF);
    case ETH_SSZ_ARB_FEED_PROOF:
      return ARRAY_TYPE(ETH_EL_PROOF_UNION, ARB_FEED_PROOF);
    default: return NULL;
  }
}

// ::: SyncCommittee Proof
//
// The Verifier always needs the pubkeys of the sync committee for a given period in order to verify the BLS signature of a Beacon BlockHeader. These keys can be fetched as part of the proof for example from a remote prover. While it allows colibri to verify even without any previous state if the pubkeys are part of the proof-response, instead of adding those 25kB for the pubkeys, they easily be cached.
//
// If a verifier requests a proof from a remote prover, the verifier may use the c4-property of the RPC-Request to describe its state of the known periods or checkpoint.
// If the verifier only reports a checkpoint, a bootstrap is added proving the current_sync_committee for the given checkpoint.
// If the requested header has a higher period than the bootstrap or the latest known period, all required lightClientUpdates will be proven.
//
// For the sync-data-section in the proof (C4-Request) there currently 2 ways to verifiy the pubkeys of the sync_committee:

// LC SyncData contains all the proofs needed to bootstrap and update to the  current period.
//
// There are 3 different szenarios what kind og syncdata could be provided.
// 1. cold start - no pubkeys are known. In this case the verifier will use either the configured checkpoint or fetch one from the checkpointz. This checkpoint will be sent to the prover (as c4-property). The prover will then fetch the bootstrap-data and pack it to the syncdata section. If the requested Block is within a newer period, lightclient updates will be provded to reach the target period..
// 2. old pubkeys in the cache. If the verifier already has verified pubkeys for a sync period, but the the target period is newer, only the light client updates will be added to the proof. If the the range of the updates is larger than the weak subjectivity period,the verifier will fetch the checkpoint from the checkpointz and verify the last update against it.
// 3. since the verifier is always sending the last verified sync period, in most cases the prover will simply confirm that this macthes the requested period and leave the syncdata empty.

static const ssz_def_t ETH_LC_SYNCDATA[2] = {
    SSZ_UNION("bootstrap", C4_ETH_SYNCDATA_BOOTSTRAP_UNION), // optional bootstrap data for the sync committee, which is only accepted by the verifier, if it matches the checkpoint set.
    SSZ_PROG_LIST("update", C4_ETH_SYNCDATA_UPDATE)          // optional update data for the sync committee
};

// A Recursive ZK proof of a sync-committee update (356-byte Groth16).
// This proof allows to sync from a fixed trustanchir (hardcoded in the verifier). This also solves the problem of a verifier with a very old pubkeys in the cache to speed up the process.
// It alos adds security, because it uses 2 independend factors to verify. the cryptographic zk proof on the one hand and the checkpointz verification on the other hand.
static const ssz_def_t ETH_ZK_SYNCDATA[6] = {
    SSZ_BYTES32("vk_hash"),        // the hash of the vk used to generate the proof
    SSZ_BYTE_VECTOR("proof", 356), // Groth16 proof of the sync-committee update
    SSZ_CONTAINER("header", BEACON_BLOCK_HEADER),
    SSZ_VECTOR("pubkeys", ssz_bls_pubky, 512),          // the pubkeys of the sync committee
    SSZ_UNION("checkpoint", ETH_HEADER_PROOFS_UNION),   // the proof from the checkpoint to the header
    SSZ_LIST("signatures", ssz_secp256k1_signature, 16) // cap 16 is the witness-key allow-list size, not an encoding limit
};
