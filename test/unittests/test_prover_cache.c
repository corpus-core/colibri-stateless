/*
 * Copyright 2025,2026 corpus.core
 * SPDX-License-Identifier: MIT
 *
 * Tests for the global prover cache (src/prover/prover.c):
 *  - a full cache evicts the least recently used entries, not the newest ones
 *  - entries in use are never evicted
 *  - a reference to an invalidated entry is released again
 */

#include "unity.h"
#include <stdio.h>

#ifdef PROVER_CACHE

#include "../../src/prover/prover.h"
#include <stdlib.h>
#include <string.h>

#define ENTRY_SIZE 1000
#define TTL_MS     (24 * 3600 * 1000ULL)

/**
 * Builds the cache key for a test entry.
 *
 * @param key output key
 * @param id number identifying the entry
 */
static void make_key(bytes32_t key, uint32_t id) {
  memset(key, 0, 32);
  key[0] = 'T';
  memcpy(key + 1, &id, sizeof(id));
}

/**
 * Stores one entry through a short-lived prover context, the way a request does it:
 * the entry is promoted to the global cache when the context is freed.
 *
 * @param id number identifying the entry
 */
static void add_entry(uint32_t id) {
  bytes32_t key;
  make_key(key, id);
  prover_ctx_t* ctx = c4_prover_create("eth_blockNumber", "[]", 1, 0);
  c4_prover_cache_set(ctx, key, calloc(1, ENTRY_SIZE), ENTRY_SIZE, TTL_MS, free);
  c4_prover_free(ctx);
}

/**
 * Checks whether an entry is in the global cache. A hit also marks it as recently used.
 *
 * @param id number identifying the entry
 * @return true if the entry was found
 */
static bool has_entry(uint32_t id) {
  bytes32_t key;
  make_key(key, id);
  prover_ctx_t* ctx   = c4_prover_create("eth_blockNumber", "[]", 1, 0);
  bool          found = c4_prover_cache_get(ctx, key) != NULL;
  c4_prover_free(ctx);
  return found;
}

/**
 * Reads the current total payload size of the global cache.
 *
 * @return size in bytes
 */
static uint64_t cache_size(void) {
  uint64_t entries = 0, size = 0, max_size = 0, capacity = 0;
  c4_prover_cache_stats(&entries, &size, &max_size, &capacity);
  return size;
}

void setUp(void) {
  c4_prover_cache_cleanup(0xffffffffffffffffULL, 0); // drop everything
  c4_prover_cache_set_max_size(10 * ENTRY_SIZE);
}

void tearDown(void) {
  c4_prover_cache_cleanup(0xffffffffffffffffULL, 0);
  c4_prover_cache_set_max_size(100 * 1024 * 1024);
}

// The bug this guards against: a full cache kept its oldest entries and dropped every new one.
void test_full_cache_keeps_newest(void) {
  for (uint32_t i = 0; i < 30; i++) {
    add_entry(i);
    TEST_ASSERT_TRUE_MESSAGE(has_entry(i), "an entry just added must be served from the cache");
    TEST_ASSERT_TRUE(cache_size() <= 10 * ENTRY_SIZE);
  }
  TEST_ASSERT_FALSE(has_entry(0));
  TEST_ASSERT_FALSE(has_entry(1));
  TEST_ASSERT_TRUE(has_entry(29));
  TEST_ASSERT_TRUE(has_entry(28));
}

// An entry which is read all the time (like the latest block) survives, however old it is.
void test_recently_used_entry_survives(void) {
  add_entry(1000);
  for (uint32_t i = 0; i < 50; i++) {
    add_entry(i);
    TEST_ASSERT_TRUE(has_entry(1000));
  }
  TEST_ASSERT_FALSE(has_entry(0));
}

// The cleanup frees some headroom, so a full cache does not clean up on every single insert.
void test_cleanup_leaves_headroom(void) {
  for (uint32_t i = 0; i < 10; i++) add_entry(i);
  TEST_ASSERT_EQUAL_UINT64(10 * ENTRY_SIZE, cache_size());
  add_entry(10); // exceeds the limit -> cleanup down to 90% of (limit - new entry)
  TEST_ASSERT_TRUE(cache_size() <= 9 * ENTRY_SIZE);
  uint64_t after_cleanup = cache_size();
  add_entry(11); // fits without another cleanup
  TEST_ASSERT_EQUAL_UINT64(after_cleanup + ENTRY_SIZE, cache_size());
}

void test_entry_in_use_is_not_evicted(void) {
  bytes32_t key;
  make_key(key, 500);
  add_entry(500);
  prover_ctx_t* holder = c4_prover_create("eth_blockNumber", "[]", 1, 0);
  const void*   value  = c4_prover_cache_get(holder, key);
  TEST_ASSERT_NOT_NULL(value);
  for (uint32_t i = 0; i < 50; i++) add_entry(i);
  c4_prover_cache_cleanup(0xffffffffffffffffULL, 0);   // even "everything expired" must keep it
  TEST_ASSERT_EQUAL_UINT8(0, *(const uint8_t*) value); // still valid memory (checked by ASAN/valgrind)
  TEST_ASSERT_EQUAL_UINT64(ENTRY_SIZE, cache_size());
  c4_prover_free(holder);
  c4_prover_cache_cleanup(0xffffffffffffffffULL, 0);
  TEST_ASSERT_EQUAL_UINT64(0, cache_size());
}

// A request holding an entry which gets invalidated (as happens with the "latest" tag on every new
// head) must release its reference, otherwise the entry stays in the cache forever.
void test_invalidated_entry_is_released(void) {
  bytes32_t key;
  make_key(key, 600);
  add_entry(600);
  prover_ctx_t* holder = c4_prover_create("eth_blockNumber", "[]", 1, 0);
  TEST_ASSERT_NOT_NULL(c4_prover_cache_get(holder, key));
  c4_prover_cache_invalidate(key);
  TEST_ASSERT_FALSE(has_entry(600));
  c4_prover_free(holder);
  c4_prover_cache_cleanup(1, 0); // removes invalidated entries (timestamp 0) only
  TEST_ASSERT_EQUAL_UINT64(0, cache_size());
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_full_cache_keeps_newest);
  RUN_TEST(test_recently_used_entry_survives);
  RUN_TEST(test_cleanup_leaves_headroom);
  RUN_TEST(test_entry_in_use_is_not_evicted);
  RUN_TEST(test_invalidated_entry_is_released);
  return UNITY_END();
}

#else

void setUp(void) {}
void tearDown(void) {}

int main(void) {
  UNITY_BEGIN();
  printf("PROVER_CACHE disabled, skipping prover cache tests\n");
  return UNITY_END();
}

#endif
