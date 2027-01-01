/*
 * Copyright 2025 corpus.core
 * SPDX-License-Identifier: MIT
 *
 * Contract of `memcache_get()`: a zero return means the callback runs exactly
 * once, a non-zero return means it never runs. The HTTP client starts the
 * upstream request itself on a non-zero return, so running the callback as well
 * dispatched the same request twice and freed it twice on completion.
 *
 * Also covers the connection pool: a lost connection is replaced, and no accepted
 * operation is left without a result while memcached is unreachable.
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
  char   value[32]; // value passed to the last call
} cb_counter_t;

// One accepted connection of the fake memcached
typedef struct {
  uv_tcp_t tcp;
  bool     open;
  bool     stale; // a broken reply was sent, so the real one is still outstanding
} fake_peer_t;

#define FAKE_MAX_PEERS 16

static uv_tcp_t    fake_listener;
static fake_peer_t fake_peers[FAKE_MAX_PEERS];
static int         fake_peer_count;
static bool        fake_answers; // reply to commands, or stay silent
static bool        fake_accepted;
static bool        fake_received;
static char        fixture_url[1200];
static int         rpc_calls;
static bool        rpc_has_response;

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
  cb_counter_t* counter = (cb_counter_t*) data;
  counter->calls++;
  counter->value_len = value_len;
  snprintf(counter->value, sizeof(counter->value), "%.*s", (int) value_len, value ? value : "");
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
 * Sends a string on a fake connection.
 *
 * @param peer connection to write to
 * @param text NUL-terminated reply
 */
static void fake_send(fake_peer_t* peer, const char* text) {
  uv_buf_t buf = uv_buf_init((char*) text, (unsigned int) strlen(text));
  uv_try_write((uv_stream_t*) &peer->tcp, &buf, 1);
}

/**
 * Records that the client sent a command and answers `get <key>` with the key as value.
 *
 * `get broken` is answered with an error line only. The next command on that connection
 * then receives the outstanding reply first, as a client out of step would see it.
 *
 * @param stream connection the command arrived on
 * @param nread number of bytes received, negative on error
 * @param buf received bytes
 */
static void fake_read(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf) {
  fake_peer_t* peer = (fake_peer_t*) stream->data;
  char         key[32];
  char         reply[128];
  if (nread <= 0) return;
  fake_received = true;
  if (!fake_answers || nread >= (ssize_t) buf->len) return;
  buf->base[nread] = '\0';
  if (sscanf(buf->base, "get %31s", key) != 1) return;
  if (peer->stale) {
    peer->stale = false;
    fake_send(peer, "VALUE broken 0 5\r\nstale\r\nEND\r\n");
    return;
  }
  if (strcmp(key, "broken") == 0) {
    peer->stale = true;
    fake_send(peer, "SERVER_ERROR object too large for cache\r\n");
    return;
  }
  snprintf(reply, sizeof(reply), "VALUE %s 0 %d\r\n%s\r\nEND\r\n", key, (int) strlen(key), key);
  fake_send(peer, reply);
}

/**
 * Accepts the client connection.
 *
 * @param listener listening socket
 * @param status libuv status of the connection attempt
 */
static void fake_connection(uv_stream_t* listener, int status) {
  if (status != 0 || fake_peer_count >= FAKE_MAX_PEERS) return;
  fake_peer_t* peer = fake_peers + fake_peer_count++;
  uv_tcp_init(listener->loop, &peer->tcp);
  peer->tcp.data = peer;
  peer->open     = true;
  peer->stale    = false;
  uv_accept(listener, (uv_stream_t*) &peer->tcp);
  uv_read_start((uv_stream_t*) &peer->tcp, fake_alloc, fake_read);
  fake_accepted = true;
}

/**
 * Starts a fake memcached on loopback. Stop it with `fake_memcached_stop()`.
 *
 * @param port port to listen on, 0 for any free one
 * @param answers whether commands are answered
 * @return the port
 */
static int fake_memcached_start(int port, bool answers) {
  struct sockaddr_in addr;
  int                len = sizeof(addr);
  fake_accepted          = false;
  fake_received          = false;
  fake_answers           = answers;
  fake_peer_count        = 0;
  TEST_ASSERT_EQUAL_INT(0, uv_tcp_init(uv_default_loop(), &fake_listener));
  TEST_ASSERT_EQUAL_INT(0, uv_ip4_addr("127.0.0.1", port, &addr));
  TEST_ASSERT_EQUAL_INT(0, uv_tcp_bind(&fake_listener, (struct sockaddr*) &addr, 0));
  TEST_ASSERT_EQUAL_INT(0, uv_listen((uv_stream_t*) &fake_listener, 16, fake_connection));
  TEST_ASSERT_EQUAL_INT(0, uv_tcp_getsockname(&fake_listener, (struct sockaddr*) &addr, &len));
  return ntohs(addr.sin_port);
}

/** Resets every accepted connection, as a killed memcached would. The listener stays open. */
static void fake_memcached_reset_peers(void) {
  for (int i = 0; i < fake_peer_count; i++) {
    if (fake_peers[i].open) uv_tcp_close_reset(&fake_peers[i].tcp, NULL);
    fake_peers[i].open = false;
  }
}

/** Closes the listener and all connections. */
static void fake_memcached_stop(void) {
  fake_memcached_reset_peers();
  uv_close((uv_handle_t*) &fake_listener, NULL);
  run_loop_until(NULL, 5);
}

/**
 * Repeats a GET until it returns a value or the time is up.
 *
 * Every attempt must follow the contract, whether memcached is reachable or not.
 *
 * @param client memcached client
 * @param key key to read
 * @param timeout_ms how long to keep trying
 * @return true if a value equal to `key` arrived and no attempt broke the contract
 */
static bool get_until_hit(mc_t* client, char* key, int timeout_ms) {
  static cb_counter_t counters[256]; // static, because a late callback may still write to it
  static int          used = 0;
  for (int waited = 0; waited < timeout_ms && used < 256; waited += 50) {
    cb_counter_t* counter = counters + used++;
    int           ret     = memcache_get(client, key, strlen(key), counter, count_cb);
    run_loop_until(NULL, 50);
    if (counter->calls != (ret ? 0 : 1)) return false;
    if (counter->value_len) return strcmp(counter->value, key) == 0;
  }
  return false;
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
  mc_t*        client = memcache_new(1, "127.0.0.1", fake_memcached_start(0, false));
  TEST_ASSERT_NOT_NULL(client);
  run_loop_until(&fake_accepted, 2000);
  run_loop_until(NULL, 20); // let the client side see the established connection

  int ret_first  = memcache_get(client, "a", 1, &first, count_cb);
  int ret_queued = memcache_get(client, "b", 1, &queued, count_cb);
  run_loop_until(&fake_received, 2000);
  int early_calls = first.calls + queued.calls;

  fake_memcached_reset_peers();
  run_loop_until(NULL, 50);
  int first_calls  = first.calls;
  int queued_calls = queued.calls;

  // Close everything before asserting: a handle left on the default loop would block the server stop of the next test.
  memcache_free(&client);
  fake_memcached_stop();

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

/** GETs issued right after creating the client wait for the first connection and are then sent. */
void test_get_before_first_connect_is_sent(void) {
  cb_counter_t a      = {0};
  cb_counter_t b      = {0};
  mc_t*        client = memcache_new(1, "127.0.0.1", fake_memcached_start(0, true));
  TEST_ASSERT_NOT_NULL(client);
  int ret_a = memcache_get(client, "a", 1, &a, count_cb);
  int ret_b = memcache_get(client, "b", 1, &b, count_cb);
  run_loop_until(NULL, 100);
  cb_counter_t a_done = a, b_done = b;
  memcache_free(&client);
  fake_memcached_stop();

  TEST_ASSERT_EQUAL_INT(0, ret_a);
  TEST_ASSERT_EQUAL_INT(0, ret_b);
  TEST_ASSERT_EQUAL_INT(1, a_done.calls);
  TEST_ASSERT_EQUAL_STRING("a", a_done.value);
  TEST_ASSERT_EQUAL_INT(1, b_done.calls);
  TEST_ASSERT_EQUAL_STRING("b", b_done.value);
}

/** If memcached is down at startup, waiting GETs complete as a miss, and the pool connects once it is up. */
void test_unreachable_at_start_then_recovers(void) {
  cb_counter_t counter = {0};
  int          port    = fake_memcached_start(0, true);
  fake_memcached_stop(); // the port is now known to be closed
  mc_t* client = memcache_new(2, "127.0.0.1", port);
  TEST_ASSERT_NOT_NULL(client);
  int ret = memcache_get(client, "a", 1, &counter, count_cb);
  run_loop_until(NULL, 100);
  cb_counter_t done = counter;
  fake_memcached_start(port, true);
  bool recovered = get_until_hit(client, "back", 4000);
  memcache_free(&client);
  fake_memcached_stop();

  TEST_ASSERT_EQUAL_INT(0, ret);
  TEST_ASSERT_EQUAL_INT(1, done.calls);
  TEST_ASSERT_EQUAL_INT(0, done.value_len);
  TEST_ASSERT_TRUE(recovered);
}

/** After every connection was lost, the pool reconnects and serves values again. */
void test_pool_recovers_after_connection_loss(void) {
  mc_t* client = memcache_new(2, "127.0.0.1", fake_memcached_start(0, true));
  TEST_ASSERT_NOT_NULL(client);
  bool before = get_until_hit(client, "before", 1000);
  fake_memcached_reset_peers();
  run_loop_until(NULL, 20);
  bool after = get_until_hit(client, "after", 4000);
  memcache_free(&client);
  fake_memcached_stop();

  TEST_ASSERT_TRUE(before);
  TEST_ASSERT_TRUE(after);
}

/** Without any connection left, waiting GETs complete as a miss and new ones are rejected at once. */
void test_no_connection_left_fails_queued_operations(void) {
  cb_counter_t counters[4] = {0};
  cb_counter_t late        = {0};
  mc_t*        client      = memcache_new(1, "127.0.0.1", fake_memcached_start(0, false));
  TEST_ASSERT_NOT_NULL(client);
  run_loop_until(&fake_accepted, 2000);
  run_loop_until(NULL, 20);
  int rejected = 0;
  for (int i = 0; i < 4; i++) rejected += memcache_get(client, "key", 3, counters + i, count_cb) != 0;
  run_loop_until(&fake_received, 2000);
  fake_memcached_stop();
  run_loop_until(NULL, 100);
  int calls[4];
  for (int i = 0; i < 4; i++) calls[i] = counters[i].calls;
  int late_ret = memcache_get(client, "key", 3, &late, count_cb);
  memcache_free(&client);
  run_loop_until(NULL, 5);

  TEST_ASSERT_EQUAL_INT(0, rejected);
  for (int i = 0; i < 4; i++) TEST_ASSERT_EQUAL_INT(1, calls[i]);
  TEST_ASSERT_NOT_EQUAL(0, late_ret);
  TEST_ASSERT_EQUAL_INT(0, late.calls);
}

/** Freeing the client while a GET waits for its reply drops the GET without running the callback. */
void test_free_drops_get_waiting_for_reply(void) {
  cb_counter_t counter = {0};
  mc_t*        client  = memcache_new(1, "127.0.0.1", fake_memcached_start(0, false));
  TEST_ASSERT_NOT_NULL(client);
  int ret = memcache_get(client, "key", 3, &counter, count_cb);
  run_loop_until(&fake_received, 2000);
  memcache_free(&client);
  run_loop_until(NULL, 5);
  fake_memcached_stop();

  TEST_ASSERT_TRUE(fake_received);
  TEST_ASSERT_EQUAL_INT(0, ret);
  TEST_ASSERT_EQUAL_INT(0, counter.calls);
}

/** A reply that is not understood must not leave its remainder to the next GET on that connection. */
void test_broken_reply_does_not_leak_into_next_get(void) {
  cb_counter_t broken = {0};
  mc_t*        client = memcache_new(1, "127.0.0.1", fake_memcached_start(0, true));
  TEST_ASSERT_NOT_NULL(client);
  bool before = get_until_hit(client, "before", 1000);
  int  ret    = memcache_get(client, "broken", 6, &broken, count_cb);
  run_loop_until(NULL, 50);
  cb_counter_t done  = broken;
  bool         after = get_until_hit(client, "after", 4000);
  memcache_free(&client);
  fake_memcached_stop();

  TEST_ASSERT_TRUE(before);
  TEST_ASSERT_EQUAL_INT(0, ret);
  TEST_ASSERT_EQUAL_INT(1, done.calls);
  TEST_ASSERT_EQUAL_INT(0, done.value_len);
  TEST_ASSERT_TRUE(after);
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

/** Retrying an unreachable memcached must not keep the event loop alive when the server stops. */
void test_server_stops_while_memcached_is_unreachable(void) {
  int port = fake_memcached_start(0, true);
  fake_memcached_stop();
  memset(&http_server, 0, sizeof(http_server));
  http_server.host           = "127.0.0.1";
  http_server.memcached_host = "localhost";
  http_server.memcached_port = port;
  http_server.memcached_pool = 2;
  http_server.chain_id       = 1;
  http_server.rpc_nodes      = "http://eth-rpc-1:8545";
  http_server.beacon_nodes   = "http://beacon-1:5051";
  c4_test_url_rewriter       = fixture_rewriter;
  TEST_ASSERT_EQUAL_INT(0, c4_server_start(&server_instance, 0));
  for (int i = 0; i < 100; i++) {
    c4_server_run_once(&server_instance);
    c4_sleep_us(1000);
  }
  uint64_t start = uv_hrtime();
  c4_server_stop(&server_instance);
  uint64_t stop_ms     = (uv_hrtime() - start) / 1000000;
  c4_test_url_rewriter = NULL;
  TEST_ASSERT_TRUE(stop_ms < 2000);
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_full_queue_does_not_run_callback);
  RUN_TEST(test_invalid_arguments_do_not_run_callback);
  RUN_TEST(test_queued_get_failing_later_runs_callback_once);
  RUN_TEST(test_get_before_first_connect_is_sent);
  RUN_TEST(test_unreachable_at_start_then_recovers);
  RUN_TEST(test_pool_recovers_after_connection_loss);
  RUN_TEST(test_no_connection_left_fails_queued_operations);
  RUN_TEST(test_free_drops_get_waiting_for_reply);
  RUN_TEST(test_broken_reply_does_not_leak_into_next_get);
  RUN_TEST(test_request_is_dispatched_once_without_memcached);
  RUN_TEST(test_server_stops_while_memcached_is_unreachable);
  return UNITY_END();
}

#else // !HTTP_SERVER

int main(void) {
  fprintf(stderr, "test_server_memcache: Skipped (HTTP_SERVER not enabled)\n");
  return 0;
}

#endif // HTTP_SERVER
