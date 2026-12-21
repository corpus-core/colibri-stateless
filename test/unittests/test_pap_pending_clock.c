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

// The verifier's wall clock (`c4_set_fixed_time`, `c4_set_clock`, `c4_now_ms`, `c4_now_unix_s`),
// the time each context reads from it once (`now_ms`), the `"latest"` freshness bound relative to
// that time, and the PAP pending list, whose entries carry the verification's time and expire
// after `PAP_PENDING_TX_TTL_S`. See `plugin.h`, section "Time and clocks".

#include "../../src/api/colibri_common.h"
#include "../../src/util/bytes.h"
#include "../../src/util/plugin.h"
#include "eth_verify.h"
#include "unity.h"
#include "verify.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef PAP
#include "pap_tx_cache.h"
#endif

#define T0 1800000000ull // a fixed instant (2027-01-15), Unix seconds

// One-entry storage, enough for one chain's pending list.
static char    g_key[64];
static bytes_t g_value;

static bool mem_get(char* key, buffer_t* buffer) {
  if (!g_value.data || strcmp(key, g_key) != 0) return false;
  buffer_append(buffer, g_value);
  return true;
}

static void mem_set(char* key, bytes_t value) {
  strncpy(g_key, key, sizeof(g_key) - 1);
  free(g_value.data);
  g_value = value.len ? bytes_dup(value) : NULL_BYTES;
}

static void mem_del(char* key) {
  if (strcmp(key, g_key) != 0) return;
  free(g_value.data);
  g_value = NULL_BYTES;
}

void setUp(void) {
  storage_plugin_t plugin = {.get = mem_get, .set = mem_set, .del = mem_del};
  c4_set_storage_config(&plugin);
  g_key[0] = 0;
  free(g_value.data);
  g_value = NULL_BYTES;
}

void tearDown(void) {
  c4_set_fixed_time(0);
  c4_set_clock(NULL, NULL);
}

/* ── the process-wide clock ── */

void test_fixed_time(void) {
  c4_set_fixed_time(T0);
  TEST_ASSERT_EQUAL_UINT64(T0, c4_now_unix_s());
}

void test_system_clock_by_default(void) {
  c4_set_fixed_time(0);
  uint64_t before = (uint64_t) time(NULL);
  uint64_t now    = c4_now_unix_s();
  uint64_t after  = (uint64_t) time(NULL);
  TEST_ASSERT_TRUE(now >= before && now <= after);
}

// A host clock that returns the time it points to.
static uint64_t host_clock(void* user_data) {
  return *(uint64_t*) user_data;
}

void test_host_clock(void) {
  uint64_t host_ms = T0 * 1000 + 123;
  c4_set_clock(host_clock, &host_ms);
  TEST_ASSERT_EQUAL_UINT64(T0 * 1000 + 123, c4_now_ms());
  TEST_ASSERT_EQUAL_UINT64(T0, c4_now_unix_s());
  host_ms += 5000;
  TEST_ASSERT_EQUAL_UINT64(T0 * 1000 + 5123, c4_now_ms());
}

void test_fixed_time_takes_precedence_over_the_host_clock(void) {
  uint64_t host_ms = T0 * 1000 + 123;
  c4_set_clock(host_clock, &host_ms);
  c4_set_fixed_time(1700000000);
  TEST_ASSERT_EQUAL_UINT64(1700000000000ull, c4_now_ms());
  c4_set_fixed_time(0);
  TEST_ASSERT_EQUAL_UINT64(T0 * 1000 + 123, c4_now_ms());
  c4_set_clock(NULL, NULL);
  uint64_t before = (uint64_t) time(NULL);
  uint64_t now    = c4_now_unix_s();
  TEST_ASSERT_TRUE(now >= before && now <= (uint64_t) time(NULL));
}

/* ── one time per context ── */

// `c4_rpc_ctx_create` reads the clock once: a later change of the clock does not move the
// request's time, and the host can set its own.
void test_rpc_ctx_reads_the_clock_once(void) {
  c4_set_fixed_time(T0);
  c4_rpc_ctx_t* ctx = c4_rpc_ctx_create("eth_blockNumber", "[]", 1, 0, 0, C4_PROVER_MODE_REMOTE);
  TEST_ASSERT_EQUAL_UINT64(T0 * 1000, ctx->now_ms);
  c4_set_fixed_time(T0 + 3600);
  TEST_ASSERT_EQUAL_UINT64(T0 * 1000, ctx->now_ms);

  c4_rpc_ctx_set_now_ms(ctx, 1700000000500ull);
  TEST_ASSERT_EQUAL_UINT64(1700000000500ull, ctx->now_ms);
  c4_rpc_ctx_set_now_ms(ctx, 0); // keeps the value
  TEST_ASSERT_EQUAL_UINT64(1700000000500ull, ctx->now_ms);

  c4_rpc_ctx_set_max_latest_age(ctx, 60);
  TEST_ASSERT_EQUAL_UINT64(60, ctx->max_latest_age);
  c4_rpc_ctx_free(ctx);
}

// The same for a verification: `c4_verify_init` reads the clock once, and a zeroed context takes
// the time on the first `c4_verify_now_ms` and keeps it.
void test_verify_ctx_reads_the_clock_once(void) {
  c4_set_fixed_time(T0);
  verify_ctx_t ctx = {0};
  TEST_ASSERT_EQUAL_INT(C4_SUCCESS, c4_verify_init(&ctx, NULL_BYTES, "eth_chainId", json_parse("[]"), 1, 0));
  c4_set_fixed_time(T0 + 3600);
  TEST_ASSERT_EQUAL_UINT64(T0 * 1000, c4_verify_now_ms(&ctx));
  c4_verify_free_data(&ctx);

  verify_ctx_t zeroed = {0};
  TEST_ASSERT_EQUAL_UINT64((T0 + 3600) * 1000, c4_verify_now_ms(&zeroed));
  c4_set_fixed_time(T0);
  TEST_ASSERT_EQUAL_UINT64((T0 + 3600) * 1000, c4_verify_now_ms(&zeroed));
}

/* ── the "latest" bound relative to the verification's time ── */

static bool fresh(verify_ctx_t* ctx, uint64_t block_ts) {
  bool ok = eth_check_latest_freshness(ctx, true, true, block_ts);
  c4_state_free(&ctx->state); // frees, but does not reset the pointers
  memset(&ctx->state, 0, sizeof(ctx->state));
  return ok;
}

// The edge is exact: a block exactly `max_latest_age` old passes, one second more fails,
// whatever the process clock says.
void test_latest_bound_edge(void) {
  c4_set_fixed_time(1700000000); // the verification's time decides, not this
  verify_ctx_t ctx = {.chain_id = 1, .now_ms = T0 * 1000 + 999, .max_latest_age = 60};
  TEST_ASSERT_TRUE(fresh(&ctx, T0 - 60));
  TEST_ASSERT_FALSE(fresh(&ctx, T0 - 61));
  TEST_ASSERT_TRUE(fresh(&ctx, T0 + 30)); // a block after "now" is fresh
}

void test_latest_bound_disabled(void) {
  verify_ctx_t ctx = {.chain_id = 1, .now_ms = T0 * 1000};
  TEST_ASSERT_TRUE(fresh(&ctx, 1)); // neither bound set
  ctx.max_latest_age = 60;
  TEST_ASSERT_TRUE(eth_check_latest_freshness(&ctx, false, true, 1)); // not "latest"
}

// With both bounds set, the stricter one applies.
void test_latest_bound_takes_the_stricter_bound(void) {
  verify_ctx_t ctx = {.chain_id = 1, .now_ms = T0 * 1000, .max_latest_age = 60, .min_latest_block_ts = T0 - 10};
  TEST_ASSERT_FALSE(fresh(&ctx, T0 - 30)); // relative bound passes, absolute fails
  ctx.min_latest_block_ts = T0 - 3600;
  TEST_ASSERT_TRUE(fresh(&ctx, T0 - 30));
  TEST_ASSERT_FALSE(fresh(&ctx, T0 - 61)); // absolute passes, relative fails
}

// A clock that was never set (an embedded device counting from 1970) fails closed instead of
// putting the bound before every block.
void test_latest_bound_fails_closed_without_a_clock(void) {
  verify_ctx_t ctx = {.chain_id = 1, .now_ms = 3600ull * 1000, .max_latest_age = 60};
  TEST_ASSERT_FALSE(eth_check_latest_freshness(&ctx, true, true, T0));
  TEST_ASSERT_NOT_NULL(ctx.state.error);
  TEST_ASSERT_NOT_NULL(strstr(ctx.state.error, "clock is not set"));
  c4_state_free(&ctx.state);
  memset(&ctx.state, 0, sizeof(ctx.state));

  ctx.now_ms = C4_CLOCK_MIN_PLAUSIBLE_S * 1000;
  TEST_ASSERT_TRUE(fresh(&ctx, C4_CLOCK_MIN_PLAUSIBLE_S));
}

// An RPC context forwards its time and both bounds to the verifier it starts. Here the request
// is started at T0 and verified much later (by the clock): the request's time still decides.
void test_rpc_ctx_forwards_its_time(void) {
  c4_set_fixed_time(T0);
  c4_rpc_ctx_t* ctx = c4_rpc_ctx_create("eth_blockNumber", "[]", 1, 0, 0, C4_PROVER_MODE_REMOTE);
  c4_rpc_ctx_set_max_latest_age(ctx, 60);
  c4_set_fixed_time(T0 + 3600);
  // what `rpc_start_verifier` copies
  verify_ctx_t v = {.chain_id = 1, .now_ms = ctx->now_ms, .max_latest_age = ctx->max_latest_age};
  TEST_ASSERT_TRUE(fresh(&v, T0 - 30));
  c4_rpc_ctx_free(ctx);
}

/* ── no clock read bypasses the context's time ── */

// The files to scan: every verifier and host-API source, globbed by CMake.
static const char* const CLOCK_SCAN_FILES[] = {
#include "clock_scan_files.h"
    NULL};

// How often `needle` occurs in `text`.
static int count(const char* text, const char* needle) {
  int n = 0;
  for (const char* p = strstr(text, needle); p; p = strstr(p + 1, needle)) n++;
  return n;
}

// `c4_now_ms(` is allowed only where a context is created: once in `c4_rpc_ctx_create`, and in
// `c4_verify_init` and `c4_verify_now_ms` (a zeroed context).
static int allowed_now_reads(const char* rel) {
  if (strcmp(rel, "src/verifier/verify.c") == 0) return 2;
  if (strcmp(rel, "src/api/colibri_common.c") == 0) return 1;
  return 0;
}

static char* read_source(const char* rel) {
  char path[2048];
  snprintf(path, sizeof(path), "%s%s", C4_SOURCE_ROOT, rel);
  FILE* f = fopen(path, "rb");
  TEST_ASSERT_NOT_NULL_MESSAGE(f, path);
  fseek(f, 0, SEEK_END);
  long len = ftell(f);
  fseek(f, 0, SEEK_SET);
  char* text = calloc((size_t) len + 1, 1);
  TEST_ASSERT_NOT_NULL(text);
  TEST_ASSERT_EQUAL_UINT64((uint64_t) len, (uint64_t) fread(text, 1, (size_t) len, f));
  fclose(f);
  return text;
}

// No verifier or host-API source reads a clock directly (`time(NULL)`, `current_unix_ms()`,
// `current_ms()`, `gettimeofday`, `clock_gettime`): such a read would escape the context's time,
// `c4_set_fixed_time` and `c4_set_clock`. `current_ms()` is the prover's and server's duration
// clock: with libuv its epoch is arbitrary, so it cannot be compared with chain or stored
// timestamps. And `c4_now_ms(` / `c4_now_unix_s(` appear only where a context is created.
void test_no_source_reads_a_clock_besides_the_context(void) {
  int files = 0;
  for (const char* const* rel = CLOCK_SCAN_FILES; *rel; rel++, files++) {
    char* text   = read_source(*rel);
    bool  direct = strstr(text, "time(NULL)") || strstr(text, "time(0)") || strstr(text, "current_unix_ms(") ||
                  strstr(text, " current_ms(") || strstr(text, "(current_ms(") || strstr(text, "!current_ms(") ||
                  strstr(text, "gettimeofday") || strstr(text, "clock_gettime");
    int now   = count(text, "c4_now_ms(");
    int now_s = count(text, "c4_now_unix_s(");
    free(text);
    TEST_ASSERT_FALSE_MESSAGE(direct, *rel);
    TEST_ASSERT_EQUAL_INT_MESSAGE(allowed_now_reads(*rel), now, *rel);
    TEST_ASSERT_EQUAL_INT_MESSAGE(0, now_s, *rel);
  }
  // The glob found the verifier: the PAP cache, the fork-schedule cache and the host API at least.
  TEST_ASSERT_TRUE(files > 10);
}

/* ── the PAP pending list at the verification's time ── */

#ifdef PAP
// The timestamp of the stored list's only entry: 32 bytes tx_hash, then 8 bytes timestamp (LE).
static uint64_t stored_timestamp(void) {
  uint64_t ts = 0;
  for (int i = 7; i >= 0; i--) ts = (ts << 8) | g_value.data[32 + i];
  return ts;
}

void test_pending_entry_carries_the_verification_time(void) {
  bytes32_t hash;
  memset(hash, 0xab, 32);
  pap_tx_cache_add_pending(1, hash, T0);
  TEST_ASSERT_EQUAL_STRING("tx_pending_1", g_key);
  TEST_ASSERT_EQUAL_UINT32(40, g_value.len);
  TEST_ASSERT_EQUAL_UINT64(T0, stored_timestamp());
}

void test_adding_again_refreshes_the_entry(void) {
  bytes32_t hash;
  memset(hash, 0xef, 32);
  pap_tx_cache_add_pending(1, hash, T0);
  pap_tx_cache_add_pending(1, hash, T0 + 100);
  TEST_ASSERT_EQUAL_UINT32(40, g_value.len);
  TEST_ASSERT_EQUAL_UINT64(T0 + 100, stored_timestamp());
}

void test_removing_prunes_entries_expired_at_that_time(void) {
  bytes32_t old_hash, other;
  memset(old_hash, 0x11, 32);
  memset(other, 0x22, 32);
  pap_tx_cache_add_pending(1, old_hash, T0);
  pap_tx_cache_add_pending(1, other, T0 + 10);
  TEST_ASSERT_EQUAL_UINT32(80, g_value.len);

  // At this time the first entry is past its TTL, the second isn't: removing
  // the second leaves nothing.
  pap_tx_cache_remove_pending(1, other, T0 + PAP_PENDING_TX_TTL_S + 1);
  TEST_ASSERT_EQUAL_UINT32(0, g_value.len);
}

void test_pending_entry_expires_after_its_ttl(void) {
  bytes32_t hash;
  memset(hash, 0xcd, 32);
  pap_tx_cache_add_pending(1, hash, T0);
  TEST_ASSERT_TRUE(pap_tx_cache_is_pending(1, hash, T0 + PAP_PENDING_TX_TTL_S));
  TEST_ASSERT_FALSE(pap_tx_cache_is_pending(1, hash, T0 + PAP_PENDING_TX_TTL_S + 1));
}

// An entry written under a later clock (before a replay at a time in the past) is fresh, not
// dropped: `now - ts` must not underflow into a huge age.
void test_pending_entry_from_the_future_is_kept(void) {
  bytes32_t future, other;
  memset(future, 0x33, 32);
  memset(other, 0x44, 32);
  pap_tx_cache_add_pending(1, future, T0 + 3600);
  TEST_ASSERT_TRUE(pap_tx_cache_is_pending(1, future, T0));
  pap_tx_cache_add_pending(1, other, T0);
  TEST_ASSERT_EQUAL_UINT32(80, g_value.len);
  pap_tx_cache_remove_pending(1, other, T0);
  TEST_ASSERT_EQUAL_UINT32(40, g_value.len);
  TEST_ASSERT_EQUAL_UINT64(T0 + 3600, stored_timestamp());
}
#endif

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_fixed_time);
  RUN_TEST(test_system_clock_by_default);
  RUN_TEST(test_host_clock);
  RUN_TEST(test_fixed_time_takes_precedence_over_the_host_clock);
  RUN_TEST(test_rpc_ctx_reads_the_clock_once);
  RUN_TEST(test_verify_ctx_reads_the_clock_once);
  RUN_TEST(test_latest_bound_edge);
  RUN_TEST(test_latest_bound_disabled);
  RUN_TEST(test_latest_bound_takes_the_stricter_bound);
  RUN_TEST(test_latest_bound_fails_closed_without_a_clock);
  RUN_TEST(test_rpc_ctx_forwards_its_time);
  RUN_TEST(test_no_source_reads_a_clock_besides_the_context);
#ifdef PAP
  RUN_TEST(test_pending_entry_carries_the_verification_time);
  RUN_TEST(test_pending_entry_expires_after_its_ttl);
  RUN_TEST(test_adding_again_refreshes_the_entry);
  RUN_TEST(test_removing_prunes_entries_expired_at_that_time);
  RUN_TEST(test_pending_entry_from_the_future_is_kept);
#endif
  return UNITY_END();
}
