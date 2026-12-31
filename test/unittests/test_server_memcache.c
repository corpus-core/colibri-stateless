/*
 * Copyright 2025 corpus.core
 * SPDX-License-Identifier: MIT
 *
 * Contract of `memcache_get()`: a zero return means the callback runs exactly
 * once, a non-zero return means it never runs. The HTTP client starts the
 * upstream request itself on a non-zero return, so running the callback as well
 * dispatched the same request twice and freed it twice on completion.
 *
 * Everything runs on the libuv default loop in the main thread, so no memcached
 * and no server thread are needed.
 */

#include "unity.h"
#include <stdio.h>

#ifdef HTTP_SERVER

#include "../../src/server/cache.h"
#include "test_server_helper.h"

#define RPC_FIXTURE "test_server_memcache_rpc.json"

typedef struct {
  int    calls;     // how often the callback ran
  size_t value_len; // length passed to the last call
} cb_counter_t;

static uv_tcp_t fake_listener;
static uv_tcp_t fake_peer;
static bool     fake_accepted;
static bool     fake_received;
static char     fixture_url[1200];
static int      rpc_calls;
static bool     rpc_has_response;

void setUp(void) {}
void tearDown(void) {}

/**
 * Counts how often a memcached GET completed.
 *
 * @param data the `cb_counter_t` of the operation
 * @param value cached value or NULL
 * @param value_len length of `value`
 */
static void count_cb(void* data, char* value, size_t value_len) {
  (void) value;
  cb_counter_t* counter = (cb_counter_t*) data;
  counter->calls++;
  counter->value_len = value_len;
}

/**
 * Runs the default loop without blocking until `flag` is set or the time is up.
 *
 * @param flag condition to wait for, or NULL to always use the full time
 * @param timeout_ms maximum time to run
 */
static void run_loop_until(const bool* flag, int timeout_ms) {
  for (int i = 0; i < timeout_ms && !(flag && *flag); i++) {
    uv_run(uv_default_loop(), UV_RUN_NOWAIT);
    c4_sleep_us(1000);
  }
}

/**
 * Hands libuv a static read buffer.
 *
 * @param handle unused
 * @param suggested_size unused
 * @param buf receives the buffer
 */
static void fake_alloc(uv_handle_t* handle, size_t suggested_size, uv_buf_t* buf) {
  static char storage[1024];
  (void) handle;
  (void) suggested_size;
  *buf = uv_buf_init(storage, sizeof(storage));
}

/**
 * Records that the client sent a command. Never answers.
 *
 * @param stream unused
 * @param nread number of bytes received, negative on error
 * @param buf unused
 */
static void fake_read(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf) {
  (void) stream;
  (void) buf;
  if (nread > 0) fake_received = true;
}

/**
 * Accepts the client connection.
 *
 * @param listener listening socket
 * @param status libuv status of the connection attempt
 */
static void fake_connection(uv_stream_t* listener, int status) {
  TEST_ASSERT_EQUAL_INT(0, status);
  TEST_ASSERT_EQUAL_INT(0, uv_tcp_init(listener->loop, &fake_peer));
  TEST_ASSERT_EQUAL_INT(0, uv_accept(listener, (uv_stream_t*) &fake_peer));
  TEST_ASSERT_EQUAL_INT(0, uv_read_start((uv_stream_t*) &fake_peer, fake_alloc, fake_read));
  fake_accepted = true;
}

/**
 * Starts a listener on a free loopback port that accepts one memcached connection.
 *
 * @return the port
 */
static int fake_memcached_start(void) {
  struct sockaddr_in addr;
  int                len = sizeof(addr);
  fake_accepted          = false;
  fake_received          = false;
  TEST_ASSERT_EQUAL_INT(0, uv_tcp_init(uv_default_loop(), &fake_listener));
  TEST_ASSERT_EQUAL_INT(0, uv_ip4_addr("127.0.0.1", 0, &addr));
  TEST_ASSERT_EQUAL_INT(0, uv_tcp_bind(&fake_listener, (struct sockaddr*) &addr, 0));
  TEST_ASSERT_EQUAL_INT(0, uv_listen((uv_stream_t*) &fake_listener, 1, fake_connection));
  TEST_ASSERT_EQUAL_INT(0, uv_tcp_getsockname(&fake_listener, (struct sockaddr*) &addr, &len));
  return ntohs(addr.sin_port);
}

/** A full queue is reported by the return value only. */
void test_full_queue_does_not_run_callback(void) {
  cb_counter_t counter = {0};
  mc_t*        client  = memcache_new(0, "127.0.0.1", 11211); // pool 0 also means queue size 0
  TEST_ASSERT_NOT_NULL(client);
  TEST_ASSERT_NOT_EQUAL(0, memcache_get(client, "key", 3, &counter, count_cb));
  TEST_ASSERT_EQUAL_INT(0, counter.calls);
  memcache_free(&client);
  TEST_ASSERT_EQUAL_INT(0, counter.calls);
}

/** Invalid arguments, including a missing client, are reported by the return value only. */
void test_invalid_arguments_do_not_run_callback(void) {
  cb_counter_t counter = {0};
  mc_t*        client  = memcache_new(0, "127.0.0.1", 11211);
  TEST_ASSERT_NOT_NULL(client);
  TEST_ASSERT_NOT_EQUAL(0, memcache_get(NULL, "key", 3, &counter, count_cb));
  TEST_ASSERT_NOT_EQUAL(0, memcache_get(client, NULL, 3, &counter, count_cb));
  TEST_ASSERT_NOT_EQUAL(0, memcache_get(client, "key", 0, &counter, count_cb));
  TEST_ASSERT_NOT_EQUAL(0, memcache_get(client, "key", 3, &counter, NULL));
  TEST_ASSERT_EQUAL_INT(0, counter.calls);
  memcache_free(&client);
}

/**
 * The second GET is accepted into the queue (return 0) and fails only when the
 * queue is processed, because the reset connection rejects the write. Nobody sees
 * the return value of that second attempt, so the callback has to report it.
 */
void test_queued_get_failing_later_runs_callback_once(void) {
  cb_counter_t first  = {0};
  cb_counter_t queued = {0};
  mc_t*        client = memcache_new(1, "127.0.0.1", fake_memcached_start());
  TEST_ASSERT_NOT_NULL(client);
  run_loop_until(&fake_accepted, 2000);
  run_loop_until(NULL, 20); // let the client side see the established connection

  int ret_first  = memcache_get(client, "a", 1, &first, count_cb);
  int ret_queued = memcache_get(client, "b", 1, &queued, count_cb);
  run_loop_until(&fake_received, 2000);
  int early_calls = first.calls + queued.calls;

  if (fake_accepted) uv_tcp_close_reset(&fake_peer, NULL);
  run_loop_until(NULL, 50);
  int first_calls  = first.calls;
  int queued_calls = queued.calls;

  // Close everything before asserting: a handle left on the default loop would block the server stop of the next test.
  memcache_free(&client);
  uv_close((uv_handle_t*) &fake_listener, NULL);
  run_loop_until(NULL, 5);

  TEST_ASSERT_TRUE(fake_accepted);
  TEST_ASSERT_TRUE(fake_received);
  TEST_ASSERT_EQUAL_INT(0, ret_first);
  TEST_ASSERT_EQUAL_INT(0, ret_queued);
  TEST_ASSERT_EQUAL_INT(0, early_calls);
  TEST_ASSERT_EQUAL_INT(1, first_calls);
  TEST_ASSERT_EQUAL_INT(1, queued_calls);
  // memcache_free() must not complete them a second time
  TEST_ASSERT_EQUAL_INT(1, first.calls);
  TEST_ASSERT_EQUAL_INT(1, queued.calls);
}

/**
 * Redirects every upstream request to the RPC fixture.
 *
 * @param url unused
 * @param payload unused
 * @return allocated `file://` URL
 */
static char* fixture_rewriter(const char* url, const char* payload) {
  (void) url;
  (void) payload;
  return strdup(fixture_url);
}

/**
 * Counts completions of the RPC request.
 *
 * @param client unused
 * @param data unused
 * @param req the completed request
 */
static void rpc_done(client_t* client, void* data, data_request_t* req) {
  (void) client;
  (void) data;
  rpc_calls++;
  rpc_has_response = req->response.data != NULL && req->error == NULL;
}

/** With an unusable memcached, a cacheable request must still be sent and completed exactly once. */
void test_request_is_dispatched_once_without_memcached(void) {
  char   cwd[1024];
  size_t cwd_len = sizeof(cwd);
  TEST_ASSERT_EQUAL_INT(0, uv_cwd(cwd, &cwd_len));
  snprintf(fixture_url, sizeof(fixture_url), "file://%s%s/%s", cwd[0] == '/' ? "" : "/", cwd, RPC_FIXTURE);
  FILE* f = fopen(RPC_FIXTURE, "wb");
  TEST_ASSERT_NOT_NULL(f);
  fputs("{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":\"0x1\"}", f);
  fclose(f);

  memset(&http_server, 0, sizeof(http_server));
  http_server.host           = "127.0.0.1";
  http_server.port           = 0; // no HTTP client connects, so any free port will do
  http_server.memcached_host = "localhost";
  http_server.memcached_port = 11211;
  http_server.memcached_pool = 0;
  http_server.chain_id       = 1;
  http_server.rpc_nodes      = "http://eth-rpc-1:8545";
  http_server.beacon_nodes   = "http://beacon-1:5051";
  c4_test_url_rewriter       = fixture_rewriter;
  TEST_ASSERT_EQUAL_INT(0, c4_server_start(&server_instance, http_server.port));

  char*          payload = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"eth_getBalance\",\"params\":[\"0x00\",\"0x1\"]}";
  data_request_t req     = {0};
  req.type               = C4_DATA_TYPE_ETH_RPC;
  req.encoding           = C4_DATA_ENCODING_JSON;
  req.method             = C4_DATA_METHOD_POST;
  req.chain_id           = 1;
  req.payload            = bytes(payload, strlen(payload));
  req.url                = "";
  req.ttl                = 60; // makes the request cacheable
  rpc_calls              = 0;
  rpc_has_response       = false;

  c4_add_request(NULL, &req, NULL, rpc_done);
  for (int i = 0; i < 300 && (i < 50 || !rpc_calls); i++) {
    c4_server_run_once(&server_instance);
    c4_sleep_us(1000);
  }
  int  calls        = rpc_calls;
  bool has_response = rpc_has_response;

  c4_server_stop(&server_instance);
  c4_test_url_rewriter = NULL;
  safe_free(req.response.data);
  remove(RPC_FIXTURE);
  TEST_ASSERT_EQUAL_INT(1, calls);
  TEST_ASSERT_TRUE(has_response);
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_full_queue_does_not_run_callback);
  RUN_TEST(test_invalid_arguments_do_not_run_callback);
  RUN_TEST(test_queued_get_failing_later_runs_callback_once);
  RUN_TEST(test_request_is_dispatched_once_without_memcached);
  return UNITY_END();
}

#else // !HTTP_SERVER

int main(void) {
  fprintf(stderr, "test_server_memcache: Skipped (HTTP_SERVER not enabled)\n");
  return 0;
}

#endif // HTTP_SERVER
