// Copyright (c) 2026 corpus.core GmbH
// SPDX-License-Identifier: MIT

#include "beacon_types.h"
#include "bytes.h"
#include "eth_verify.h"
#include "plugin.h"
#include "unity.h"
#include <stdint.h>
#include <string.h>

static const char* GLOAS_500000 =
    "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"500000\"}]}";

static void drop_schedules(void) {
  c4_eth_fork_schedule_drop(C4_CHAIN_MAINNET);
  c4_eth_fork_schedule_drop(C4_CHAIN_SEPOLIA);
  c4_eth_fork_schedule_drop(0);
}

void setUp(void) {
  drop_schedules();
}

void tearDown(void) {
  drop_schedules();
}

static int count_requests(c4_state_t* state) {
  int n = 0;
  for (data_request_t* req = state->requests; req; req = req->next) n++;
  return n;
}

static bool install(chain_id_t chain_id, const char* json, uint64_t fetched_at_ms) {
  return c4_eth_fork_schedule_install_json(chain_id, bytes((uint8_t*) json, (uint32_t) strlen(json)), fetched_at_ms);
}

static void test_cold_ensure_enqueues_one_request(void) {
  verify_ctx_t ctx = {0};
  ctx.chain_id     = C4_CHAIN_MAINNET;

  TEST_ASSERT_FALSE(c4_eth_ensure_fork_schedule(&ctx));
  TEST_ASSERT_EQUAL_INT(1, count_requests(&ctx.state));
  TEST_ASSERT_EQUAL_STRING(C4_FORK_SCHEDULE_PATH, ctx.state.requests->url);
  TEST_ASSERT_EQUAL_INT(C4_DATA_TYPE_BEACON_API, ctx.state.requests->type);
  TEST_ASSERT_EQUAL_INT(C4_DATA_METHOD_GET, ctx.state.requests->method);
  TEST_ASSERT_EQUAL_INT(C4_DATA_ENCODING_JSON, ctx.state.requests->encoding);
  TEST_ASSERT_EQUAL_UINT64((uint64_t) C4_CHAIN_MAINNET, (uint64_t) ctx.state.requests->chain_id);

  TEST_ASSERT_FALSE(c4_eth_ensure_fork_schedule(&ctx));
  TEST_ASSERT_EQUAL_INT(1, count_requests(&ctx.state));
  c4_state_free(&ctx.state);
}

static void test_response_schedules_gloas_and_keeps_builtin_altair(void) {
  verify_ctx_t ctx = {0};
  ctx.chain_id     = C4_CHAIN_MAINNET;
  TEST_ASSERT_FALSE(c4_eth_ensure_fork_schedule(&ctx));

  const char* json =
      "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"500000\"}]}";
  ctx.state.requests->response = bytes_dup(bytes((uint8_t*) json, (uint32_t) strlen(json)));
  TEST_ASSERT_TRUE(c4_eth_ensure_fork_schedule(&ctx));

  TEST_ASSERT_EQUAL_UINT64(74240, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_ALTAIR));
  TEST_ASSERT_EQUAL_UINT64(411392, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_FULU));
  TEST_ASSERT_EQUAL_UINT64(500000, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  TEST_ASSERT_EQUAL_INT(C4_FORK_FULU, c4_chain_fork_id(C4_CHAIN_MAINNET, 499999));
  TEST_ASSERT_EQUAL_INT(C4_FORK_GLOAS, c4_chain_fork_id(C4_CHAIN_MAINNET, 500000));
  TEST_ASSERT_TRUE(c4_chain_schedules_fork(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_fresh(C4_CHAIN_MAINNET));
  TEST_ASSERT_TRUE(c4_eth_ensure_fork_schedule(&ctx));
  TEST_ASSERT_EQUAL_INT(1, count_requests(&ctx.state));
  c4_state_free(&ctx.state);
}

static void test_fresh_ram_adds_no_request(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET,
                           "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"500000\"}]}",
                           current_unix_ms()));
  verify_ctx_t ctx = {0};
  ctx.chain_id     = C4_CHAIN_MAINNET;
  TEST_ASSERT_TRUE(c4_eth_ensure_fork_schedule(&ctx));
  TEST_ASSERT_NULL(ctx.state.requests);
}

static void test_stale_ram_requests_again(void) {
  uint64_t old = current_unix_ms() - (25ULL * 60ULL * 60ULL * 1000ULL);
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET,
                           "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"500000\"}]}",
                           old));
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_fresh(C4_CHAIN_MAINNET));

  verify_ctx_t ctx = {0};
  ctx.chain_id     = C4_CHAIN_MAINNET;
  TEST_ASSERT_FALSE(c4_eth_ensure_fork_schedule(&ctx));
  TEST_ASSERT_EQUAL_INT(1, count_requests(&ctx.state));
  c4_state_free(&ctx.state);
}

static void test_unknown_fork_version_is_ignored(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET,
                           "{\"data\":["
                           "{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"500000\"},"
                           "{\"previous_version\":\"0x07000000\",\"current_version\":\"0x09000000\",\"epoch\":\"600000\"}"
                           "]}",
                           current_unix_ms()));
  TEST_ASSERT_EQUAL_UINT64(500000, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  TEST_ASSERT_EQUAL_INT(C4_FORK_GLOAS, c4_chain_fork_id(C4_CHAIN_MAINNET, 600000));
  TEST_ASSERT_FALSE(c4_chain_schedules_fork(C4_CHAIN_MAINNET, C4_FORK_HEZE));

  c4_eth_fork_schedule_clear_ram();
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_load(C4_CHAIN_MAINNET, false));
  TEST_ASSERT_EQUAL_UINT64(500000, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  TEST_ASSERT_EQUAL_INT(C4_FORK_GLOAS, c4_chain_fork_id(C4_CHAIN_MAINNET, 600000));
  TEST_ASSERT_FALSE(c4_chain_schedules_fork(C4_CHAIN_MAINNET, C4_FORK_HEZE));
}

static void test_sepolia_heze_matches_by_fork_version(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_SEPOLIA,
                           "{\"data\":[{\"previous_version\":\"0x90000076\",\"current_version\":\"0x90000077\",\"epoch\":\"400000\"}]}",
                           current_unix_ms()));
  TEST_ASSERT_EQUAL_UINT64(353024, c4_eth_fork_activation_epoch(C4_CHAIN_SEPOLIA, C4_FORK_GLOAS));
  TEST_ASSERT_EQUAL_UINT64(400000, c4_eth_fork_activation_epoch(C4_CHAIN_SEPOLIA, C4_FORK_HEZE));
  TEST_ASSERT_EQUAL_INT(C4_FORK_HEZE, c4_chain_fork_id(C4_CHAIN_SEPOLIA, 400000));
}

static void test_far_future_does_not_clear_builtin_epoch(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_SEPOLIA,
                           "{\"data\":[{\"previous_version\":\"0x90000075\",\"current_version\":\"0x90000076\",\"epoch\":\"18446744073709551615\"}]}",
                           current_unix_ms()));
  TEST_ASSERT_EQUAL_UINT64(353024, c4_eth_fork_activation_epoch(C4_CHAIN_SEPOLIA, C4_FORK_GLOAS));
  TEST_ASSERT_TRUE(c4_chain_schedules_fork(C4_CHAIN_SEPOLIA, C4_FORK_GLOAS));
}

static void test_non_monotonic_schedule_is_rejected(void) {
  TEST_ASSERT_FALSE(install(C4_CHAIN_MAINNET,
                            "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"100\"}]}",
                            current_unix_ms()));
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_loaded(C4_CHAIN_MAINNET));
  TEST_ASSERT_EQUAL_INT(C4_FORK_FULU, c4_chain_fork_id(C4_CHAIN_MAINNET, 411392));
  TEST_ASSERT_FALSE(c4_chain_schedules_fork(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
}

static void test_storage_roundtrip_and_rejects_short_record(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET,
                           "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"500000\"}]}",
                           current_unix_ms()));
  c4_eth_fork_schedule_clear_ram();
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_loaded(C4_CHAIN_MAINNET));
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_load(C4_CHAIN_MAINNET, false));
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_fresh(C4_CHAIN_MAINNET));
  TEST_ASSERT_EQUAL_UINT64(500000, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));

  storage_plugin_t storage = {0};
  c4_get_storage_config(&storage);
  TEST_ASSERT_NOT_NULL(storage.set);
  char key[64];
  sbprintf(key, C4_FORK_SCHEDULE_STORAGE_KEY_FMT, (uint64_t) C4_CHAIN_MAINNET);
  storage.set(key, bytes((uint8_t*) "bad", 3));
  c4_eth_fork_schedule_clear_ram();
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_load(C4_CHAIN_MAINNET, true));
  TEST_ASSERT_FALSE(c4_chain_schedules_fork(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
}

static void test_stale_storage_loads_only_when_allowed(void) {
  uint64_t old = current_unix_ms() - (25ULL * 60ULL * 60ULL * 1000ULL);
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET,
                           "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"500000\"}]}",
                           old));
  c4_eth_fork_schedule_clear_ram();
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_load(C4_CHAIN_MAINNET, false));
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_loaded(C4_CHAIN_MAINNET));
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_load(C4_CHAIN_MAINNET, true));
  TEST_ASSERT_TRUE(c4_chain_schedules_fork(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
}

static void test_digest_cache_sees_newly_scheduled_fork(void) {
  uint8_t fulu[4] = {0};
  TEST_ASSERT_TRUE(c4_eth_compute_fork_digest(C4_CHAIN_MAINNET, C4_FORK_FULU, fulu));
  TEST_ASSERT_EQUAL_INT(C4_FORK_FULU, c4_eth_fork_from_digest(C4_CHAIN_MAINNET, fulu));

  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET,
                           "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"500000\"}]}",
                           current_unix_ms()));
  uint8_t gloas[4] = {0};
  TEST_ASSERT_TRUE(c4_eth_compute_fork_digest(C4_CHAIN_MAINNET, C4_FORK_GLOAS, gloas));
  TEST_ASSERT_EQUAL_INT(C4_FORK_GLOAS, c4_eth_fork_from_digest(C4_CHAIN_MAINNET, gloas));
}

static void test_request_error_keeps_builtin_then_stale_storage(void) {
  verify_ctx_t ctx = {0};
  ctx.chain_id     = C4_CHAIN_MAINNET;
  TEST_ASSERT_FALSE(c4_eth_ensure_fork_schedule(&ctx));
  ctx.state.requests->error = bprintf(NULL, "beacon down");
  TEST_ASSERT_TRUE(c4_eth_ensure_fork_schedule(&ctx));
  TEST_ASSERT_FALSE(c4_chain_schedules_fork(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  c4_state_free(&ctx.state);

  uint64_t old = current_unix_ms() - (25ULL * 60ULL * 60ULL * 1000ULL);
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET,
                           "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"500000\"}]}",
                           old));
  c4_eth_fork_schedule_clear_ram();

  verify_ctx_t again = {0};
  again.chain_id     = C4_CHAIN_MAINNET;
  TEST_ASSERT_FALSE(c4_eth_ensure_fork_schedule(&again));
  again.state.requests->error = bprintf(NULL, "beacon down");
  TEST_ASSERT_TRUE(c4_eth_ensure_fork_schedule(&again));
  TEST_ASSERT_TRUE(c4_chain_schedules_fork(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  c4_state_free(&again.state);
}

static void test_empty_schedule_is_rejected(void) {
  TEST_ASSERT_FALSE(install(C4_CHAIN_MAINNET, "{\"data\":[]}", current_unix_ms()));
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_loaded(C4_CHAIN_MAINNET));
}

static void test_reset_caches_reloads_fresh_storage_without_request(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET, GLOAS_500000, current_unix_ms()));
  c4_eth_reset_caches();
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_loaded(C4_CHAIN_MAINNET));

  verify_ctx_t ctx = {0};
  ctx.chain_id     = C4_CHAIN_MAINNET;
  TEST_ASSERT_TRUE(c4_eth_ensure_fork_schedule(&ctx));
  TEST_ASSERT_NULL(ctx.state.requests);
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_fresh(C4_CHAIN_MAINNET));
  TEST_ASSERT_EQUAL_UINT64(500000, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
}

static void test_zero_and_future_timestamps_are_not_fresh(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET, GLOAS_500000, 0));
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_loaded(C4_CHAIN_MAINNET));
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_fresh(C4_CHAIN_MAINNET));
  c4_eth_fork_schedule_clear_ram();
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_load(C4_CHAIN_MAINNET, false));
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_loaded(C4_CHAIN_MAINNET));
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_load(C4_CHAIN_MAINNET, true));
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_fresh(C4_CHAIN_MAINNET));
  TEST_ASSERT_EQUAL_UINT64(500000, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  c4_eth_fork_schedule_drop(C4_CHAIN_MAINNET);

  uint64_t future = current_unix_ms() + (60ULL * 60ULL * 1000ULL);
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET, GLOAS_500000, future));
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_loaded(C4_CHAIN_MAINNET));
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_fresh(C4_CHAIN_MAINNET));

  verify_ctx_t ctx = {0};
  ctx.chain_id     = C4_CHAIN_MAINNET;
  TEST_ASSERT_FALSE(c4_eth_ensure_fork_schedule(&ctx));
  TEST_ASSERT_EQUAL_INT(1, count_requests(&ctx.state));
  TEST_ASSERT_EQUAL_UINT64(500000, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  c4_state_free(&ctx.state);
}

static void assert_gloas_still_500000(const char* why) {
  TEST_ASSERT_TRUE_MESSAGE(c4_eth_fork_schedule_loaded(C4_CHAIN_MAINNET), why);
  TEST_ASSERT_EQUAL_UINT64_MESSAGE(500000, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS), why);
  TEST_ASSERT_FALSE_MESSAGE(c4_chain_schedules_fork(C4_CHAIN_MAINNET, C4_FORK_HEZE), why);
}

static void test_rejected_install_keeps_previous_schedule(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET, GLOAS_500000, current_unix_ms()));

  TEST_ASSERT_FALSE(install(C4_CHAIN_MAINNET,
                            "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"100\"}]}",
                            current_unix_ms()));
  assert_gloas_still_500000("decreasing epoch");

  TEST_ASSERT_FALSE(install(C4_CHAIN_MAINNET,
                            "{\"data\":[{\"previous_version\":\"0x07000000\",\"current_version\":\"0x08000000\",\"epoch\":\"600000\"}]}",
                            current_unix_ms()));
  assert_gloas_still_500000("heze while gloas is unassigned in the builtin table");

  TEST_ASSERT_FALSE(install(C4_CHAIN_MAINNET,
                            "{\"data\":["
                            "{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"500000\"},"
                            "{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"510000\"}"
                            "]}",
                            current_unix_ms()));
  assert_gloas_still_500000("duplicate fork version");

  TEST_ASSERT_FALSE(install(C4_CHAIN_MAINNET,
                            "{\"data\":[{\"previous_version\":\"0x06\",\"current_version\":\"0x07\",\"epoch\":\"500000\"}]}",
                            current_unix_ms()));
  assert_gloas_still_500000("fork version is not 4 bytes");

  TEST_ASSERT_FALSE(install(C4_CHAIN_MAINNET,
                            "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"18446744073709551614\"}]}",
                            current_unix_ms()));
  assert_gloas_still_500000("epoch equal to the table sentinel");

  TEST_ASSERT_FALSE(install(C4_CHAIN_MAINNET,
                            "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"nope\"}]}",
                            current_unix_ms()));
  assert_gloas_still_500000("epoch is not decimal");

  TEST_ASSERT_FALSE(install(C4_CHAIN_MAINNET,
                            "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":500000}]}",
                            current_unix_ms()));
  assert_gloas_still_500000("epoch is a json number");

  TEST_ASSERT_FALSE(install(C4_CHAIN_MAINNET, "[]", current_unix_ms()));
  assert_gloas_still_500000("body is not a fork schedule object");

  TEST_ASSERT_FALSE(install(C4_CHAIN_MAINNET,
                            "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"1234567890123456789012345678901234567890\"}]}",
                            current_unix_ms()));
  assert_gloas_still_500000("epoch longer than the digit buffer");

  c4_eth_fork_schedule_clear_ram();
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_load(C4_CHAIN_MAINNET, false));
  assert_gloas_still_500000("storage still holds the accepted schedule");
}

static void test_bad_response_loads_stale_storage(void) {
  uint64_t old = current_unix_ms() - (25ULL * 60ULL * 60ULL * 1000ULL);
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET, GLOAS_500000, old));
  c4_eth_fork_schedule_clear_ram();

  verify_ctx_t ctx = {0};
  ctx.chain_id     = C4_CHAIN_MAINNET;
  TEST_ASSERT_FALSE(c4_eth_ensure_fork_schedule(&ctx));
  ctx.state.requests->response = bytes_dup(bytes((uint8_t*) "[]", 2));
  TEST_ASSERT_TRUE(c4_eth_ensure_fork_schedule(&ctx));
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_loaded(C4_CHAIN_MAINNET));
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_fresh(C4_CHAIN_MAINNET));
  TEST_ASSERT_EQUAL_UINT64(500000, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  c4_state_free(&ctx.state);
}

static void test_stale_ram_survives_failed_refresh(void) {
  uint64_t old = current_unix_ms() - (25ULL * 60ULL * 60ULL * 1000ULL);
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET, GLOAS_500000, old));

  storage_plugin_t storage = {0};
  c4_get_storage_config(&storage);
  TEST_ASSERT_NOT_NULL(storage.set);
  char key[64];
  sbprintf(key, C4_FORK_SCHEDULE_STORAGE_KEY_FMT, (uint64_t) C4_CHAIN_MAINNET);
  storage.set(key, bytes((uint8_t*) "bad", 3));

  verify_ctx_t ctx = {0};
  ctx.chain_id     = C4_CHAIN_MAINNET;
  TEST_ASSERT_FALSE(c4_eth_ensure_fork_schedule(&ctx));
  TEST_ASSERT_EQUAL_INT(1, count_requests(&ctx.state));
  ctx.state.requests->error = bprintf(NULL, "beacon down");
  TEST_ASSERT_TRUE(c4_eth_ensure_fork_schedule(&ctx));
  TEST_ASSERT_EQUAL_UINT64(500000, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  c4_state_free(&ctx.state);

  verify_ctx_t again = {0};
  again.chain_id     = C4_CHAIN_MAINNET;
  TEST_ASSERT_FALSE(c4_eth_ensure_fork_schedule(&again));
  const char* bad                = "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"100\"}]}";
  again.state.requests->response = bytes_dup(bytes((uint8_t*) bad, (uint32_t) strlen(bad)));
  TEST_ASSERT_TRUE(c4_eth_ensure_fork_schedule(&again));
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_loaded(C4_CHAIN_MAINNET));
  TEST_ASSERT_EQUAL_UINT64(500000, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  c4_state_free(&again.state);
}

static void test_schedules_are_isolated_per_chain(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET, GLOAS_500000, current_unix_ms()));
  TEST_ASSERT_TRUE(install(C4_CHAIN_SEPOLIA,
                           "{\"data\":[{\"previous_version\":\"0x90000076\",\"current_version\":\"0x90000077\",\"epoch\":\"400000\"}]}",
                           current_unix_ms()));

  uint8_t gloas_digest[4] = {0};
  uint8_t heze_digest[4]  = {0};
  TEST_ASSERT_TRUE(c4_eth_compute_fork_digest(C4_CHAIN_MAINNET, C4_FORK_GLOAS, gloas_digest));
  TEST_ASSERT_TRUE(c4_eth_compute_fork_digest(C4_CHAIN_SEPOLIA, C4_FORK_HEZE, heze_digest));
  TEST_ASSERT_EQUAL_INT(C4_FORK_GLOAS, c4_eth_fork_from_digest(C4_CHAIN_MAINNET, gloas_digest));
  TEST_ASSERT_EQUAL_INT(C4_FORK_HEZE, c4_eth_fork_from_digest(C4_CHAIN_SEPOLIA, heze_digest));

  c4_eth_fork_schedule_drop(C4_CHAIN_MAINNET);
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_loaded(C4_CHAIN_MAINNET));
  TEST_ASSERT_FALSE(c4_chain_schedules_fork(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  TEST_ASSERT_EQUAL_INT(C4_FORK_INVALID, c4_eth_fork_from_digest(C4_CHAIN_MAINNET, gloas_digest));
  TEST_ASSERT_EQUAL_UINT64(400000, c4_eth_fork_activation_epoch(C4_CHAIN_SEPOLIA, C4_FORK_HEZE));
  TEST_ASSERT_EQUAL_UINT64(353024, c4_eth_fork_activation_epoch(C4_CHAIN_SEPOLIA, C4_FORK_GLOAS));
  TEST_ASSERT_EQUAL_INT(C4_FORK_HEZE, c4_eth_fork_from_digest(C4_CHAIN_SEPOLIA, heze_digest));

  c4_eth_fork_schedule_clear_ram();
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_load(C4_CHAIN_MAINNET, true));
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_load(C4_CHAIN_SEPOLIA, false));
  TEST_ASSERT_EQUAL_UINT64(400000, c4_eth_fork_activation_epoch(C4_CHAIN_SEPOLIA, C4_FORK_HEZE));
  TEST_ASSERT_FALSE(c4_chain_schedules_fork(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
}

static void test_bad_storage_record_is_ignored(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET, GLOAS_500000, current_unix_ms()));

  storage_plugin_t storage = {0};
  c4_get_storage_config(&storage);
  TEST_ASSERT_NOT_NULL(storage.get);
  TEST_ASSERT_NOT_NULL(storage.set);
  char key[64];
  sbprintf(key, C4_FORK_SCHEDULE_STORAGE_KEY_FMT, (uint64_t) C4_CHAIN_MAINNET);
  buffer_t buf = {0};
  TEST_ASSERT_TRUE(storage.get(key, &buf));
  TEST_ASSERT_NOT_NULL(buf.data.data);
  TEST_ASSERT_TRUE(buf.data.len > 9);
  TEST_ASSERT_TRUE(buf.data.len < 128);

  uint8_t  raw[128];
  uint32_t len = buf.data.len;
  memcpy(raw, buf.data.data, len);
  buffer_free(&buf);

  uint8_t version = raw[0];
  raw[0]          = (uint8_t) (version + 1);
  storage.set(key, bytes(raw, len));
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_load(C4_CHAIN_MAINNET, true));
  TEST_ASSERT_EQUAL_UINT64(500000, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));

  c4_eth_fork_schedule_clear_ram();
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_load(C4_CHAIN_MAINNET, true));
  TEST_ASSERT_FALSE(c4_chain_schedules_fork(C4_CHAIN_MAINNET, C4_FORK_GLOAS));

  raw[0] = version;
  raw[9] = 0xff;
  storage.set(key, bytes(raw, len));
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_load(C4_CHAIN_MAINNET, true));
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_loaded(C4_CHAIN_MAINNET));
  TEST_ASSERT_EQUAL_INT(C4_FORK_FULU, c4_chain_fork_id(C4_CHAIN_MAINNET, 411392));
}

static void test_even_hex_epoch_replaces_altair(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET,
                           "{\"data\":["
                           "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x00000000\",\"epoch\":\"0\"},"
                           "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x01000000\",\"epoch\":\"0xffff\"}"
                           "]}",
                           current_unix_ms()));
  TEST_ASSERT_EQUAL_UINT64(65535, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_ALTAIR));
  TEST_ASSERT_EQUAL_UINT64(144896, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_BELLATRIX));
  TEST_ASSERT_EQUAL_INT(C4_FORK_PHASE0, c4_chain_fork_id(C4_CHAIN_MAINNET, 65534));
  TEST_ASSERT_EQUAL_INT(C4_FORK_ALTAIR, c4_chain_fork_id(C4_CHAIN_MAINNET, 65535));
}

static void test_odd_length_hex_epoch_is_not_parsed_as_zero(void) {
  // 74240 is 0x12200. An odd number of significant hex digits must not become epoch 0.
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET,
                           "{\"data\":[{\"previous_version\":\"0x00000000\",\"current_version\":\"0x01000000\",\"epoch\":\"0x12200\"}]}",
                           current_unix_ms()));
  TEST_ASSERT_EQUAL_UINT64(74240, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_ALTAIR));
}

static void test_equal_epochs_select_later_fork(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET,
                           "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"411392\"}]}",
                           current_unix_ms()));
  TEST_ASSERT_EQUAL_UINT64(411392, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_FULU));
  TEST_ASSERT_EQUAL_UINT64(411392, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  TEST_ASSERT_EQUAL_INT(C4_FORK_ELECTRA, c4_chain_fork_id(C4_CHAIN_MAINNET, 411391));
  TEST_ASSERT_EQUAL_INT(C4_FORK_GLOAS, c4_chain_fork_id(C4_CHAIN_MAINNET, 411392));
}

static void test_far_future_on_unscheduled_fork_stays_unscheduled(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET,
                           "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"18446744073709551615\"}]}",
                           current_unix_ms()));
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_fresh(C4_CHAIN_MAINNET));
  TEST_ASSERT_FALSE(c4_chain_schedules_fork(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  TEST_ASSERT_EQUAL_UINT64(74240, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_ALTAIR));
  TEST_ASSERT_EQUAL_UINT64(411392, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_FULU));
}

static void test_activation_epoch_edges(void) {
  TEST_ASSERT_EQUAL_UINT64(0, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_PHASE0));
  TEST_ASSERT_EQUAL_UINT64(194048, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_CAPELLA));
  TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, (fork_id_t) (C4_FORK_MAX + 1)));
  TEST_ASSERT_EQUAL_UINT64(0, c4_eth_fork_activation_epoch(0, C4_FORK_PHASE0));
  TEST_ASSERT_EQUAL_UINT64(UINT64_MAX, c4_eth_fork_activation_epoch(0, C4_FORK_CAPELLA));
  TEST_ASSERT_EQUAL_INT(C4_FORK_ALTAIR, c4_chain_fork_id(0, 1));
  TEST_ASSERT_FALSE(install(0, GLOAS_500000, current_unix_ms()));
  TEST_ASSERT_FALSE(c4_eth_fork_schedule_loaded(0));
  TEST_ASSERT_FALSE(c4_chain_schedules_fork(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
}

static void test_null_and_non_ethereum_skip_schedule(void) {
  TEST_ASSERT_FALSE(c4_eth_ensure_fork_schedule(NULL));
  TEST_ASSERT_FALSE(c4_eth_verify(NULL));

  verify_ctx_t ctx = {0};
  ctx.chain_id     = C4_CHAIN_OP_MAINNET;
  TEST_ASSERT_FALSE(c4_eth_verify(&ctx));
  TEST_ASSERT_NULL(ctx.state.requests);
}

static void test_ensure_ignores_unrelated_pending_request(void) {
  verify_ctx_t ctx = {0};
  ctx.chain_id     = C4_CHAIN_MAINNET;

  data_request_t* other = safe_calloc(1, sizeof(data_request_t));
  other->url            = bprintf(NULL, "%s", "eth/v1/beacon/headers/head");
  other->chain_id       = C4_CHAIN_MAINNET;
  c4_state_add_request(&ctx.state, other);

  TEST_ASSERT_FALSE(c4_eth_ensure_fork_schedule(&ctx));
  TEST_ASSERT_EQUAL_INT(2, count_requests(&ctx.state));
  data_request_t* sched = c4_state_get_data_request_by_url(&ctx.state, (char*) C4_FORK_SCHEDULE_PATH);
  TEST_ASSERT_NOT_NULL(sched);
  TEST_ASSERT_TRUE(c4_state_is_pending(sched));

  TEST_ASSERT_FALSE(c4_eth_ensure_fork_schedule(&ctx));
  TEST_ASSERT_EQUAL_INT(2, count_requests(&ctx.state));
  c4_state_free(&ctx.state);
}

static void test_body_is_parsed_only_up_to_len(void) {
  const char* raw = "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"500000\"}]}NOT-JSON";
  uint32_t    len = (uint32_t) (strlen(raw) - strlen("NOT-JSON"));
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_install_json(C4_CHAIN_MAINNET, bytes((uint8_t*) raw, len), current_unix_ms()));
  TEST_ASSERT_EQUAL_UINT64(500000, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
}

static void test_bad_hex_epoch_is_rejected(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET, GLOAS_500000, current_unix_ms()));
  TEST_ASSERT_FALSE(install(C4_CHAIN_MAINNET,
                            "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"0xzzzz\"}]}",
                            current_unix_ms()));
  TEST_ASSERT_EQUAL_UINT64(500000, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  TEST_ASSERT_EQUAL_UINT64(74240, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_ALTAIR));
}

static void test_uppercase_hex_epoch_is_accepted(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET,
                           "{\"data\":["
                           "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x00000000\",\"epoch\":\"0\"},"
                           "{\"previous_version\":\"0x00000000\",\"current_version\":\"0x01000000\",\"epoch\":\"0XFFFF\"}"
                           "]}",
                           current_unix_ms()));
  TEST_ASSERT_EQUAL_UINT64(65535, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_ALTAIR));
}

static void test_stored_far_future_does_not_clear_builtin(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET, GLOAS_500000, current_unix_ms()));
  storage_plugin_t storage = {0};
  c4_get_storage_config(&storage);
  char key[64];
  sbprintf(key, C4_FORK_SCHEDULE_STORAGE_KEY_FMT, (uint64_t) C4_CHAIN_MAINNET);
  buffer_t buf = {0};
  TEST_ASSERT_TRUE(storage.get(key, &buf));
  TEST_ASSERT_TRUE(buf.data.len > 9 + 8);
  memset(buf.data.data + 9, 0xff, buf.data.len - 9 - 5);
  storage.set(key, buf.data);
  buffer_free(&buf);
  c4_eth_fork_schedule_clear_ram();
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_load(C4_CHAIN_MAINNET, true));
  TEST_ASSERT_EQUAL_UINT64(74240, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_ALTAIR));
  TEST_ASSERT_FALSE(c4_chain_schedules_fork(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
}

static void test_older_timestamp_does_not_replace_fresh_ram(void) {
  TEST_ASSERT_TRUE(install(C4_CHAIN_MAINNET, GLOAS_500000, current_unix_ms()));
  uint64_t old = current_unix_ms() - (25ULL * 60ULL * 60ULL * 1000ULL);
  TEST_ASSERT_FALSE(install(C4_CHAIN_MAINNET,
                            "{\"data\":[{\"previous_version\":\"0x06000000\",\"current_version\":\"0x07000000\",\"epoch\":\"600000\"}]}",
                            old));
  TEST_ASSERT_EQUAL_UINT64(500000, c4_eth_fork_activation_epoch(C4_CHAIN_MAINNET, C4_FORK_GLOAS));
  TEST_ASSERT_TRUE(c4_eth_fork_schedule_fresh(C4_CHAIN_MAINNET));
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_cold_ensure_enqueues_one_request);
  RUN_TEST(test_response_schedules_gloas_and_keeps_builtin_altair);
  RUN_TEST(test_fresh_ram_adds_no_request);
  RUN_TEST(test_stale_ram_requests_again);
  RUN_TEST(test_unknown_fork_version_is_ignored);
  RUN_TEST(test_sepolia_heze_matches_by_fork_version);
  RUN_TEST(test_far_future_does_not_clear_builtin_epoch);
  RUN_TEST(test_non_monotonic_schedule_is_rejected);
  RUN_TEST(test_storage_roundtrip_and_rejects_short_record);
  RUN_TEST(test_stale_storage_loads_only_when_allowed);
  RUN_TEST(test_digest_cache_sees_newly_scheduled_fork);
  RUN_TEST(test_request_error_keeps_builtin_then_stale_storage);
  RUN_TEST(test_empty_schedule_is_rejected);
  RUN_TEST(test_reset_caches_reloads_fresh_storage_without_request);
  RUN_TEST(test_zero_and_future_timestamps_are_not_fresh);
  RUN_TEST(test_rejected_install_keeps_previous_schedule);
  RUN_TEST(test_bad_response_loads_stale_storage);
  RUN_TEST(test_stale_ram_survives_failed_refresh);
  RUN_TEST(test_schedules_are_isolated_per_chain);
  RUN_TEST(test_bad_storage_record_is_ignored);
  RUN_TEST(test_even_hex_epoch_replaces_altair);
  RUN_TEST(test_odd_length_hex_epoch_is_not_parsed_as_zero);
  RUN_TEST(test_equal_epochs_select_later_fork);
  RUN_TEST(test_far_future_on_unscheduled_fork_stays_unscheduled);
  RUN_TEST(test_activation_epoch_edges);
  RUN_TEST(test_null_and_non_ethereum_skip_schedule);
  RUN_TEST(test_ensure_ignores_unrelated_pending_request);
  RUN_TEST(test_body_is_parsed_only_up_to_len);
  RUN_TEST(test_bad_hex_epoch_is_rejected);
  RUN_TEST(test_uppercase_hex_epoch_is_accepted);
  RUN_TEST(test_stored_far_future_does_not_clear_builtin);
  RUN_TEST(test_older_timestamp_does_not_replace_fresh_ram);
  return UNITY_END();
}
