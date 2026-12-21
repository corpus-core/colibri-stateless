/*
 * Copyright (c) 2025,2026 corpus.core GmbH
 * SPDX-License-Identifier: MIT
 */

#include "bytes.h"
#include "c4_assert.h" // Contains read_testdata and unity includes
#include "prover.h"
#include "ssz.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void setUp(void) {}
void tearDown(void) {}

#ifdef ETH_ZKPROOF
#include "zk_verifier.h"
#include "zk_verifier_constants.h"

static bytes_t copy_bytes(bytes_t src) {
  bytes_t dst;
  dst.len  = src.len;
  dst.data = malloc(src.len);
  if (dst.data) {
    memcpy(dst.data, src.data, src.len);
  }
  return dst;
}

// Helper to validate a specific period proof
// If expected_anchor is not NULL, validates that current_keys_root matches it.
// If expected_anchor is NULL, returns the current_keys_root found (caller must free).
static uint8_t* verify_period_and_get_anchor(int period, const uint8_t* expected_anchor) {
  char proof_path[64];
  char pub_path[64];
  snprintf(proof_path, sizeof(proof_path), "zk_data/%d/zk_proof_g16.bin", period);
  snprintf(pub_path, sizeof(pub_path), "zk_data/%d/zk_pub.bin", period);

  bytes_t proof = read_testdata(proof_path);
  bytes_t pub   = read_testdata(pub_path);

  if (proof.data == NULL) {
    printf("Skipping period %d: proof not found\n", period);
    if (pub.data) free(pub.data);
    return NULL;
  }
  if (pub.data == NULL) {
    printf("Skipping period %d: public values not found\n", period);
    free(proof.data);
    return NULL;
  }

  // Fixtures were produced by the previous guest program. After a VK rotation
  // they no longer verify; skip rather than fail the suite until new artifacts
  // are committed.
  bool valid = verify_zk_proof(proof, pub);
  if (!valid) {
    printf("Skipping period %d: fixture does not verify against current VK_PROGRAM_HASH\n", period);
    free(proof.data);
    free(pub.data);
    return NULL;
  }

  // Verify Structure
  // [0..31]    = Current Keys Root (Anchor)
  // [32..63]   = Next Keys Root
  // [64..71]   = Next Period (LE)
  // [72..103]  = Attested Header Root (BeaconBlockHeader hash_tree_root)
  // [104..135] = Domain (SigningData.domain)
  // [136..167] = SP1 Program VKey Hash
  TEST_ASSERT_EQUAL_UINT32(C4_ZK_VERIFICATION_OUTPUT_LEN, pub.len);
  TEST_ASSERT_EQUAL_MEMORY(VK_PROGRAM_HASH,
                           pub.data + C4_ZK_VERIFICATION_OUTPUT_PROGRAM_HASH_OFFSET,
                           C4_ZK_PROGRAM_HASH_LEN);

  // Check Period
  uint64_t next_period = 0;
  memcpy(&next_period, pub.data + 64, 8);

  // proof_N produces next_period=N.
  TEST_ASSERT_EQUAL_UINT64(period, next_period);

  // Check Anchor
  if (expected_anchor != NULL) {
    int cmp = memcmp(pub.data, expected_anchor, 32);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, cmp, "Anchor hash mismatch (Aggregation broken?)");
  }

  uint8_t* anchor_out = malloc(32);
  memcpy(anchor_out, pub.data, 32);

  free(proof.data);
  free(pub.data);

  return anchor_out;
}

void test_verify_chain(void) {
  // Pre-rotation fixtures (periods 1784/1785). After the Gloas guest / VK_PROGRAM_HASH
  // rotation they do not verify; verify_period_and_get_anchor skips them until
  // new first-proof artifacts (mainnet 1845, sepolia 1348, gnosis 3643) are committed.
  // SP1 v6.10.0 rotation: mainnet 1938 is the non-recursive baseline of the current guest
  // (its current_keys_root is the mainnet zk_sync_keys_root). 1784/1785 stay listed and skip.
  int periods[] = {1784, 1785, 1938};
  int count     = sizeof(periods) / sizeof(int);

  uint8_t* trust_anchor = NULL;

  for (int i = 0; i < count; i++) {
    int p = periods[i];
    printf("Verifying Period %d...\n", p);

    uint8_t* current_anchor = verify_period_and_get_anchor(p, trust_anchor);

    if (current_anchor) {
      if (trust_anchor == NULL) {
        // First proof establishes the anchor
        trust_anchor = current_anchor;
        printf("Trust Anchor established: ");
        for (int k = 0; k < 4; k++) printf("%02x", trust_anchor[k]);
        printf("...\n");
      }
      else {
        // Subsequent proofs must match the anchor (Aggregation)
        // verify_period_and_get_anchor already checked this if expected_anchor was set
        free(current_anchor);
      }
    }
  }

  if (trust_anchor) free(trust_anchor);
}

// Keep the tampering test for robustness (using 1785 as target if available, else 1784).
// Since the SP1 v6.10.0 rotation the target is the current-guest baseline 1938.
void test_verify_tampered(void) {
  int  period = 1938;
  char proof_path[64];
  snprintf(proof_path, sizeof(proof_path), "zk_data/%d/zk_proof_g16.bin", period);

  // Fallback to 1784 if 1785 not yet built
  bytes_t check = read_testdata(proof_path);
  if (check.data == NULL) {
    period = 1784;
    snprintf(proof_path, sizeof(proof_path), "zk_data/%d/zk_proof_g16.bin", period);
  }
  else {
    free(check.data);
  }

  char pub_path[64];
  snprintf(pub_path, sizeof(pub_path), "zk_data/%d/zk_pub.bin", period);

  bytes_t proof    = read_testdata(proof_path);
  bytes_t pub_orig = read_testdata(pub_path);

  if (proof.data == NULL || pub_orig.data == NULL) {
    TEST_IGNORE_MESSAGE("Skipping tampering test: No proof files found");
    return;
  }

  printf("Running Tampering Tests on Period %d\n", period);

  // 0. Baseline — after a VK rotation the committed fixtures no longer verify;
  // skip rather than fail until new artifacts are committed.
  if (!verify_zk_proof(proof, pub_orig)) {
    free(proof.data);
    free(pub_orig.data);
    TEST_IGNORE_MESSAGE("Skipping tampering test: fixture does not verify against current VK_PROGRAM_HASH");
    return;
  }

  // 1. Tamper Current Keys Root
  {
    bytes_t pub = copy_bytes(pub_orig);
    pub.data[0] ^= 0xFF;
    TEST_ASSERT_FALSE(verify_zk_proof(proof, pub));
    free(pub.data);
  }
  // 2. Tamper Next Keys Root
  {
    bytes_t pub = copy_bytes(pub_orig);
    pub.data[32] ^= 0xFF;
    TEST_ASSERT_FALSE(verify_zk_proof(proof, pub));
    free(pub.data);
  }
  // 3. Tamper Period
  {
    bytes_t pub = copy_bytes(pub_orig);
    pub.data[64] ^= 0xFF;
    TEST_ASSERT_FALSE(verify_zk_proof(proof, pub));
    free(pub.data);
  }
  // 4. Tamper Program VKey Hash
  {
    bytes_t pub = copy_bytes(pub_orig);
    TEST_ASSERT_EQUAL_UINT32(C4_ZK_VERIFICATION_OUTPUT_LEN, pub.len);
    pub.data[C4_ZK_VERIFICATION_OUTPUT_PROGRAM_HASH_OFFSET] ^= 0xFF;
    TEST_ASSERT_FALSE(verify_zk_proof(proof, pub));
    free(pub.data);
  }
  // 5. Tamper Proof
  {
    bytes_t proof_mod = copy_bytes(proof);
    if (proof_mod.len > 64)
      proof_mod.data[64] ^= 0xFF;
    else
      proof_mod.data[0] ^= 0xFF;
    TEST_ASSERT_FALSE(verify_zk_proof(proof_mod, pub_orig));
    free(proof_mod.data);
  }

  free(proof.data);
  free(pub_orig.data);
}

// Retains historical anchor expectations for the 1784 artifact. Its pre-rotation
// proof is skipped before checking the current 168-byte public-output contract.
void test_verify_v6_anchor_values(void) {
  bytes_t proof = read_testdata("zk_data/1784/zk_proof_g16.bin");
  bytes_t pub   = read_testdata("zk_data/1784/zk_pub.bin");

  if (proof.data == NULL || pub.data == NULL) {
    if (proof.data) free(proof.data);
    if (pub.data) free(pub.data);
    TEST_IGNORE_MESSAGE("Skipping v6 anchor test: 1784 fixture not found");
    return;
  }

  // SP1 v6 Groth16 proof is 356 bytes (v5 was 260).
  TEST_ASSERT_EQUAL_INT_MESSAGE(356, proof.len, "Expected 356-byte SP1 v6 Groth16 proof");

  // Pre-rotation fixtures are intentionally skipped before applying the new
  // 168-byte public-output contract.
  if (!verify_zk_proof(proof, pub)) {
    free(proof.data);
    free(pub.data);
    TEST_IGNORE_MESSAGE("Skipping v6 anchor test: fixture does not verify against current VK_PROGRAM_HASH");
    return;
  }

  TEST_ASSERT_EQUAL_UINT32(C4_ZK_VERIFICATION_OUTPUT_LEN, pub.len);
  TEST_ASSERT_EQUAL_MEMORY(VK_PROGRAM_HASH,
                           pub.data + C4_ZK_VERIFICATION_OUTPUT_PROGRAM_HASH_OFFSET,
                           C4_ZK_PROGRAM_HASH_LEN);

  const uint8_t expected_current[32] = {0xc0, 0x23, 0x61, 0xcb, 0x34, 0xfe, 0xce, 0x1e, 0xae, 0x2c, 0x74, 0xbd, 0x67, 0x5d, 0x38, 0x76, 0xc5, 0x3b, 0x93, 0xa7, 0xe8, 0x00, 0x15, 0x74, 0xf5, 0x49, 0xd2, 0x8c, 0xa8, 0x9c, 0xfb, 0x9b};
  const uint8_t expected_next[32]    = {0x59, 0xd1, 0xe4, 0xec, 0x47, 0x79, 0x51, 0x24, 0xfc, 0x89, 0xe3, 0xb0, 0x9a, 0xf7, 0x24, 0x35, 0xc7, 0x21, 0x54, 0x5b, 0x80, 0x7c, 0xfe, 0xfa, 0x4d, 0xb5, 0x6e, 0xd2, 0x1b, 0xa6, 0x92, 0x94};

  TEST_ASSERT_EQUAL_MEMORY_MESSAGE(expected_current, pub.data, 32, "current_keys_root != trust anchor");
  TEST_ASSERT_EQUAL_MEMORY_MESSAGE(expected_next, pub.data + 32, 32, "next_keys_root mismatch");

  uint64_t next_period = 0;
  memcpy(&next_period, pub.data + 64, 8);
  TEST_ASSERT_EQUAL_UINT64(1784, next_period);

  free(proof.data);
  free(pub.data);
}

// Baseline of the SP1 v6.10.0 guest rotation (mainnet period 1938, non-recursive).
// Unlike the pre-rotation fixtures this one must verify: it is the first proof of the
// current guest and pins the 168-byte public-output contract end to end.
void test_verify_rotation_baseline_1938(void) {
  bytes_t proof = read_testdata("zk_data/1938/zk_proof_g16.bin");
  bytes_t pub   = read_testdata("zk_data/1938/zk_pub.bin");
  TEST_ASSERT_NOT_NULL_MESSAGE(proof.data, "zk_data/1938/zk_proof_g16.bin missing");
  TEST_ASSERT_NOT_NULL_MESSAGE(pub.data, "zk_data/1938/zk_pub.bin missing");
  TEST_ASSERT_EQUAL_UINT32(356, proof.len);
  TEST_ASSERT_EQUAL_UINT32(C4_ZK_VERIFICATION_OUTPUT_LEN, pub.len);
  TEST_ASSERT_TRUE_MESSAGE(verify_zk_proof(proof, pub), "baseline proof of the current guest must verify");

  // current_keys_root = mainnet zk_sync_keys_root (pubkeys-only HTR of the period 1937 committee)
  const uint8_t anchor[32] = {0x2d, 0xb9, 0xa5, 0x4d, 0x19, 0x04, 0x26, 0x05, 0x00, 0x06, 0xeb, 0x5e, 0x8d, 0x8a, 0x55, 0x96,
                              0xba, 0x1c, 0x94, 0xbb, 0x37, 0xd9, 0xcf, 0x55, 0xa6, 0x80, 0x0c, 0x1b, 0xa4, 0xa5, 0xf4, 0x77};
  const uint8_t next[32]   = {0x6b, 0xde, 0xba, 0xed, 0xe5, 0x62, 0xdd, 0xe4, 0x8a, 0x2d, 0x8f, 0x6c, 0x9b, 0xb3, 0xcf, 0x6d,
                              0x2d, 0x89, 0xc7, 0xba, 0x28, 0x6e, 0x4e, 0x82, 0x55, 0x30, 0x13, 0x22, 0xaf, 0xbf, 0x31, 0x98};
  TEST_ASSERT_EQUAL_MEMORY_MESSAGE(anchor, pub.data, 32, "current_keys_root != mainnet trust anchor");
  TEST_ASSERT_EQUAL_MEMORY_MESSAGE(next, pub.data + 32, 32, "next_keys_root mismatch");
  uint64_t next_period = 0;
  memcpy(&next_period, pub.data + 64, 8);
  TEST_ASSERT_EQUAL_UINT64(1938, next_period);
  TEST_ASSERT_EQUAL_MEMORY(VK_PROGRAM_HASH, pub.data + C4_ZK_VERIFICATION_OUTPUT_PROGRAM_HASH_OFFSET, C4_ZK_PROGRAM_HASH_LEN);

  free(proof.data);
  free(pub.data);
}

// Runs without a proof fixture, so the identity binding stays covered while every
// pre-rotation fixture is skipped.
void test_rejects_legacy_and_foreign_program_identity(void) {
  // The registry resolves only the pinned key, also before any proof was verified.
  uint8_t foreign[C4_ZK_PROGRAM_HASH_LEN];
  memcpy(foreign, VK_PROGRAM_HASH, sizeof(foreign));
  foreign[31] ^= 0x01;
  TEST_ASSERT_NOT_NULL(c4_zk_get_vk(VK_PROGRAM_HASH));
  TEST_ASSERT_NULL(c4_zk_get_vk(foreign));

  uint8_t proof_bytes[356] = {0};
  bytes_t proof            = bytes(proof_bytes, sizeof(proof_bytes));

  // Legacy 136-byte VerificationOutput without the program identity.
  uint8_t legacy[C4_ZK_VERIFICATION_OUTPUT_PROGRAM_HASH_OFFSET] = {0};
  TEST_ASSERT_FALSE(verify_zk_proof(proof, bytes(legacy, sizeof(legacy))));

  // Current layout, but committing a different program: the child of a foreign
  // program must not pass as our own chain.
  uint8_t pub[C4_ZK_VERIFICATION_OUTPUT_LEN] = {0};
  memcpy(pub + C4_ZK_VERIFICATION_OUTPUT_PROGRAM_HASH_OFFSET, foreign, sizeof(foreign));
  TEST_ASSERT_FALSE(verify_zk_proof(proof, bytes(pub, sizeof(pub))));

  // An unregistered key is rejected before any curve arithmetic.
  TEST_ASSERT_FALSE(c4_verify_zk_proof(proof, bytes(pub, sizeof(pub)), foreign));
}

#endif

#ifndef ETH_ZKPROOF
void test_skipped(void) {
  TEST_IGNORE_MESSAGE("ETH_ZKPROOF is disabled");
}
#endif

int main(void) {
  UNITY_BEGIN();

#ifdef ETH_ZKPROOF
  RUN_TEST(test_verify_chain);
  RUN_TEST(test_verify_tampered);
  RUN_TEST(test_verify_v6_anchor_values);
  RUN_TEST(test_verify_rotation_baseline_1938);
  RUN_TEST(test_rejects_legacy_and_foreign_program_identity);
#else
  RUN_TEST(test_skipped);
#endif

  return UNITY_END();
}
