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

// Heze (CL part of Hegota) SSZ definitions.
//
// The fixtures `ssz/block_heze.ssz` and `ssz/envelope_heze.ssz`, their roots and
// the generalized indices were produced with the executable consensus spec
// (ethereum/consensus-specs, commit fcc2faa420e03a279afd49b439e8cc03d510c324,
// `heze`, mainnet preset). The block takes the operations of `ssz/block_gloas.ssz`
// and adds one withdrawal, two validator and one builder PQ registration request.
// Heze has no activation epoch yet and the spec may still change; regenerate the
// fixtures if it does.

#include "beacon_types.h"
#include "bytes.h"
#include "c4_assert.h"
#include "chains.h"
#include "ssz.h"
#include "state.h"
#include "unity.h"
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

/**
 * Heze keeps the Gloas light-client layout, so all light-client types resolve to
 * the Gloas definitions and need no new union variant on the wire.
 */
void test_heze_light_client_types(void) {
  TEST_ASSERT_NOT_NULL(eth_get_light_client_update(C4_FORK_HEZE));
  TEST_ASSERT_EQUAL_PTR(eth_get_light_client_update(C4_FORK_GLOAS), eth_get_light_client_update(C4_FORK_HEZE));
  TEST_ASSERT_NOT_NULL(eth_get_light_client_bootstrap(C4_FORK_HEZE));
  TEST_ASSERT_EQUAL_PTR(eth_get_light_client_bootstrap(C4_FORK_GLOAS), eth_get_light_client_bootstrap(C4_FORK_HEZE));
  TEST_ASSERT_NOT_NULL(eth_get_light_client_finality_update(C4_FORK_HEZE));
  TEST_ASSERT_EQUAL_PTR(eth_get_light_client_finality_update(C4_FORK_GLOAS), eth_get_light_client_finality_update(C4_FORK_HEZE));

  TEST_ASSERT_FALSE(c4_fork_has_gloas_light_client(C4_FORK_FULU));
  TEST_ASSERT_TRUE(c4_fork_has_gloas_light_client(C4_FORK_GLOAS));
  TEST_ASSERT_TRUE(c4_fork_has_gloas_light_client(C4_FORK_HEZE));
  TEST_ASSERT_FALSE(c4_fork_has_gloas_light_client((fork_id_t) (C4_FORK_HEZE + 1)));
  TEST_ASSERT_FALSE(c4_fork_has_gloas_light_client(C4_FORK_INVALID));
}

// Positions of the Heze `BeaconState`; only order, count and the nested
// checkpoints matter for the gindices, so all other fields are placeholders.
static const ssz_def_t CHECKPOINT_FIELDS[] = {
    SSZ_UINT64("epoch"),
    SSZ_BYTES32("root")};

/**
 * EIP-8015 leaves gaps at 8, 9, 10 and 28 and EIP-8483 appends 46 and 47. The
 * gindices used by the light client must stay at their Gloas values.
 */
void test_heze_state_gindices(void) {
  ssz_def_t fields[48];
  for (int i = 0; i < 48; i++) fields[i] = (ssz_def_t) SSZ_UINT64("placeholder");
  fields[19]           = (ssz_def_t) SSZ_CONTAINER("current_justified_checkpoint", CHECKPOINT_FIELDS);
  fields[20]           = (ssz_def_t) SSZ_CONTAINER("finalized_checkpoint", CHECKPOINT_FIELDS);
  fields[22]           = (ssz_def_t) SSZ_UINT64("current_sync_committee");
  fields[23]           = (ssz_def_t) SSZ_UINT64("next_sync_committee");
  fields[27]           = (ssz_def_t) SSZ_UINT64("historical_summaries");
  fields[46]           = (ssz_def_t) SSZ_UINT64("validator_pq_registrations");
  fields[47]           = (ssz_def_t) SSZ_UINT64("builder_pq_registrations");
  ssz_def_t      base  = SSZ_CONTAINER("HezeBeaconStateBase", fields);
  const uint64_t mask  = 0xFFFFFFFFFFFFULL & ~((1ULL << 8) | (1ULL << 9) | (1ULL << 10) | (1ULL << 28));
  ssz_def_t      state = SSZ_PROG_CONTAINER("HezeBeaconState", base, mask);

  TEST_ASSERT_EQUAL_UINT64(2945, ssz_gindex(&state, 1, "current_sync_committee"));
  TEST_ASSERT_EQUAL_UINT64(2946, ssz_gindex(&state, 1, "next_sync_committee"));
  TEST_ASSERT_EQUAL_UINT64(735, ssz_gindex(&state, 2, "finalized_checkpoint", "root"));
  TEST_ASSERT_EQUAL_UINT64(733, ssz_gindex(&state, 2, "current_justified_checkpoint", "root"));
  TEST_ASSERT_EQUAL_UINT64(2950, ssz_gindex(&state, 1, "historical_summaries"));
  TEST_ASSERT_EQUAL_UINT64(2969, ssz_gindex(&state, 1, "validator_pq_registrations"));
  TEST_ASSERT_EQUAL_UINT64(2970, ssz_gindex(&state, 1, "builder_pq_registrations"));
}

#ifdef PROVER
/**
 * Loads a fixture and checks its structure against the given definition.
 *
 * @param file test data file
 * @param type SSZ type resolved for Heze
 * @return the validated object; the caller frees `bytes.data`
 */
static ssz_ob_t load_heze(const char* file, eth_ssz_type_t type) {
  ssz_ob_t ob = {.bytes = read_testdata(file), .def = eth_ssz_type_for_fork(type, C4_FORK_HEZE, C4_CHAIN_MAINNET)};
  TEST_ASSERT_NOT_NULL_MESSAGE(ob.bytes.data, file);
  TEST_ASSERT_NOT_NULL(ob.def);
  c4_state_t state = {0};
  TEST_ASSERT_TRUE_MESSAGE(ssz_is_valid(ob, true, &state), state.error ? state.error : "fixture must validate");
  c4_state_free(&state);
  return ob;
}

/**
 * Asserts the hash tree root of an object.
 *
 * @param ob object to hash
 * @param expected expected root as hex string
 * @param message failure message
 */
static void assert_root(ssz_ob_t ob, const char* expected, const char* message) {
  bytes32_t root = {0};
  ssz_hash_tree_root(ob, root);
  ASSERT_HEX_STRING_EQUAL(expected, root, 32, message);
}

/**
 * Checks the EIP-8483 lists of the fixtures' `ExecutionRequests`.
 *
 * @param requests execution requests of the block or the envelope
 */
static void assert_pq_requests(ssz_ob_t requests) {
  TEST_ASSERT_NOT_NULL(requests.def);
  assert_root(requests, "0x3a9e85a033f9f7477b20dc4f2d906c43ec45f4eb28c94a9c55da1f3a3afac88e", "ExecutionRequests root");

  ssz_ob_t validators = ssz_get(&requests, "validatorPqRegistrations");
  TEST_ASSERT_EQUAL_UINT32(2, ssz_len(validators));
  ssz_ob_t second = ssz_at(validators, 1);
  TEST_ASSERT_EQUAL_UINT32(150, second.bytes.len); // record size of the validator predeploy
  TEST_ASSERT_EQUAL_UINT32(80, ssz_get(&second, "pqData").bytes.len);
  TEST_ASSERT_EQUAL_UINT64(2049, ssz_get_uint64(&second, "sweepThreshold"));

  ssz_ob_t builders = ssz_get(&requests, "builderPqRegistrations");
  TEST_ASSERT_EQUAL_UINT32(1, ssz_len(builders));
  ssz_ob_t first = ssz_at(builders, 0);
  TEST_ASSERT_EQUAL_UINT32(108, first.bytes.len); // record size of the builder predeploy
  TEST_ASSERT_EQUAL_UINT32(40, ssz_get(&first, "pqData").bytes.len);
}

/**
 * The spec's Heze block parses, hashes to the spec's roots and no longer has
 * the fields removed by EIP-8015.
 */
void test_heze_signed_beacon_block(void) {
  ssz_ob_t signed_block = load_heze("ssz/block_heze.ssz", ETH_SSZ_SIGNED_BEACON_BLOCK_CONTAINER);
  ssz_ob_t message      = ssz_get(&signed_block, "message");
  ssz_ob_t body         = ssz_get(&message, "body");
  assert_root(message, "0x04fc1f22140e72eee9c14dd78f636256e385228bef700857dd4fd5252523b5f8", "BeaconBlock root");
  assert_root(body, "0x07de8506fa96e2d5268afe4d7b2a8eaa6aca49db0962a396cc711dd748d69f30", "BeaconBlockBody root");

  TEST_ASSERT_NULL(ssz_get(&body, "eth1Data").def);
  TEST_ASSERT_NULL(ssz_get(&body, "deposits").def);
  TEST_ASSERT_EQUAL_UINT32(1, ssz_len(ssz_get(&body, "attestations")));
  assert_pq_requests(ssz_get(&body, "parentExecutionRequests"));
  safe_free(signed_block.bytes.data);
}

/**
 * The Heze envelope carries the extended execution requests as well.
 */
void test_heze_execution_payload_envelope(void) {
  ssz_ob_t signed_envelope = load_heze("ssz/envelope_heze.ssz", ETH_SSZ_SIGNED_EXECUTION_PAYLOAD_ENVELOPE_CONTAINER);
  ssz_ob_t message         = ssz_get(&signed_envelope, "message");
  assert_root(message, "0xe66b9fb09c28873eac164e5c729e0ee2d48a5ab0b5bb7e1b7f699d68409724bb", "ExecutionPayloadEnvelope root");
  TEST_ASSERT_EQUAL_UINT64(32, ssz_get_uint64(&message, "builderIndex"));
  assert_pq_requests(ssz_get(&message, "executionRequests"));
  safe_free(signed_envelope.bytes.data);
}

/**
 * The block-hash proof of a Heze body verifies at the unchanged gindex 2856.
 */
void test_heze_execution_block_hash_proof(void) {
  ssz_ob_t       signed_block = load_heze("ssz/block_heze.ssz", ETH_SSZ_SIGNED_BEACON_BLOCK_CONTAINER);
  ssz_ob_t       message      = ssz_get(&signed_block, "message");
  ssz_ob_t       body         = ssz_get(&message, "body");
  const gindex_t gindex       = ssz_gindex(body.def, 3, "signedExecutionPayloadBid", "message", "parentBlockHash");
  TEST_ASSERT_EQUAL_UINT64(2856, gindex);
  TEST_ASSERT_EQUAL_UINT64(41, ssz_gindex(body.def, 1, "graffiti"));
  TEST_ASSERT_EQUAL_UINT64(355, ssz_gindex(body.def, 1, "syncAggregate"));
  TEST_ASSERT_EQUAL_UINT64(359, ssz_gindex(body.def, 1, "parentExecutionRequests"));

  bytes32_t body_root = {0}, proven_root = {0}, leaf = {0};
  bytes_t   branch     = ssz_create_proof(body, body_root, gindex);
  ssz_ob_t  signed_bid = ssz_get(&body, "signedExecutionPayloadBid");
  ssz_ob_t  bid        = ssz_get(&signed_bid, "message");
  memcpy(leaf, ssz_get(&bid, "parentBlockHash").bytes.data, 32);
  TEST_ASSERT_EQUAL_UINT32(11 * 32, branch.len);
  ssz_verify_single_merkle_proof(branch, leaf, gindex, proven_root);
  TEST_ASSERT_EQUAL_UINT8_ARRAY(body_root, proven_root, 32);
  safe_free(branch.data);
  safe_free(signed_block.bytes.data);
}

/**
 * A Gloas block must not pass as a Heze block and vice versa.
 */
void test_heze_and_gloas_blocks_are_distinct(void) {
  bytes_t          gloas     = read_testdata("ssz/block_gloas.ssz");
  bytes_t          heze      = read_testdata("ssz/block_heze.ssz");
  const ssz_def_t* gloas_def = eth_ssz_type_for_fork(ETH_SSZ_SIGNED_BEACON_BLOCK_CONTAINER, C4_FORK_GLOAS, C4_CHAIN_MAINNET);
  const ssz_def_t* heze_def  = eth_ssz_type_for_fork(ETH_SSZ_SIGNED_BEACON_BLOCK_CONTAINER, C4_FORK_HEZE, C4_CHAIN_MAINNET);
  TEST_ASSERT_NOT_NULL(gloas.data);
  TEST_ASSERT_NOT_NULL(heze.data);
  TEST_ASSERT_FALSE(ssz_is_valid((ssz_ob_t) {.bytes = gloas, .def = heze_def}, true, NULL));
  TEST_ASSERT_FALSE(ssz_is_valid((ssz_ob_t) {.bytes = heze, .def = gloas_def}, true, NULL));
  safe_free(gloas.data);
  safe_free(heze.data);
}
#endif // PROVER

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_heze_light_client_types);
  RUN_TEST(test_heze_state_gindices);
#ifdef PROVER
  RUN_TEST(test_heze_signed_beacon_block);
  RUN_TEST(test_heze_execution_payload_envelope);
  RUN_TEST(test_heze_execution_block_hash_proof);
  RUN_TEST(test_heze_and_gloas_blocks_are_distinct);
#endif
  return UNITY_END();
}
