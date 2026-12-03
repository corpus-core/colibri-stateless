/*
 * Copyright 2025 corpus.core
 * SPDX-License-Identifier: MIT
 *
 * A client that goes away while a proof or proxy request is still waiting on
 * an upstream must not crash the server, and must not leave `open_requests`
 * stuck. The upstream accepts the connection and answers only after the client
 * has disconnected, which is the window that used to free `client_t` out from
 * under the handler.
 */

#include "unity.h"
#include <stdio.h>

#ifdef HTTP_SERVER
#ifndef _WIN32

#include "test_server_helper.h"
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <strings.h>

#define SERVER_PORT 28561

typedef struct {
  int             listen_fd;
  int             port;
  pthread_t       thread;
  pthread_mutex_t mu;
  pthread_cond_t  cv;
  int             accepted;
  int             responded;
  int             conns;
  int             release;
  int             stop;
} mock_upstream_t;

static mock_upstream_t g_mock;
static char            g_upstream_url[80];
static char            g_http[2048];
static int             g_wait_target;
static const char*     g_mock_response;

static char* passthrough_rewriter(const char* url, const char* payload) {
  (void) payload;
  return strdup(url);
}

static bool send_all(int fd, const char* data) {
  size_t off = 0;
  size_t n   = strlen(data);
  while (off < n) {
    ssize_t w = send(fd, data + off, n - off, 0);
    if (w < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    off += (size_t) w;
  }
  return true;
}

static int tcp_connect(int port) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_port   = htons((uint16_t) port);
  if (inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr) != 1) {
    close(fd);
    return -1;
  }
  if (connect(fd, (struct sockaddr*) &addr, sizeof(addr)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

/** Reads one HTTP request, including a Content-Length body. Returns 0 on success. */
static int read_http_request(int fd) {
  char   buf[8192];
  size_t n          = 0;
  int    body_len   = -1;
  size_t header_end = 0;
  while (n + 1 < sizeof(buf)) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    if (poll(&pfd, 1, 2000) <= 0) return -1;
    ssize_t r = recv(fd, buf + n, sizeof(buf) - 1 - n, 0);
    if (r <= 0) return -1;
    n += (size_t) r;
    buf[n]       = '\0';
    char* end    = strstr(buf, "\r\n\r\n");
    if (!end) continue;
    header_end = (size_t) (end - buf) + 4;
    body_len   = 0;
    for (char* line = buf; line < end; line = strchr(line, '\n') ? strchr(line, '\n') + 1 : end) {
      if (strncasecmp(line, "Content-Length:", 15) == 0) {
        body_len = atoi(line + 15);
        break;
      }
    }
    if (n >= header_end + (size_t) body_len) return 0;
  }
  return -1;
}

static void* mock_conn(void* arg) {
  int fd = (int) (intptr_t) arg;
#ifdef SO_NOSIGPIPE
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
  int ok = read_http_request(fd) == 0;

  pthread_mutex_lock(&g_mock.mu);
  if (ok) g_mock.accepted++;
  pthread_cond_broadcast(&g_mock.cv);
  while (ok && !g_mock.release && !g_mock.stop)
    pthread_cond_wait(&g_mock.cv, &g_mock.mu);
  int         respond = ok && g_mock.release && !g_mock.stop;
  const char* resp    = g_mock_response;
  pthread_mutex_unlock(&g_mock.mu);

  if (respond) {
    if (!resp)
      resp = "HTTP/1.1 500 Internal Server Error\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
    send_all(fd, resp);
    pthread_mutex_lock(&g_mock.mu);
    g_mock.responded++;
    pthread_cond_broadcast(&g_mock.cv);
    pthread_mutex_unlock(&g_mock.mu);
  }
  close(fd);

  pthread_mutex_lock(&g_mock.mu);
  g_mock.conns--;
  pthread_cond_broadcast(&g_mock.cv);
  pthread_mutex_unlock(&g_mock.mu);
  return NULL;
}

static void* mock_accept_loop(void* arg) {
  (void) arg;
  for (;;) {
    pthread_mutex_lock(&g_mock.mu);
    int stopping = g_mock.stop;
    pthread_mutex_unlock(&g_mock.mu);
    if (stopping) break;

    int fd = accept(g_mock.listen_fd, NULL, NULL);
    if (fd < 0) {
      if (g_mock.stop) break;
      continue;
    }
    pthread_mutex_lock(&g_mock.mu);
    g_mock.conns++;
    pthread_mutex_unlock(&g_mock.mu);
    pthread_t thread;
    if (pthread_create(&thread, NULL, mock_conn, (void*) (intptr_t) fd) != 0) {
      close(fd);
      pthread_mutex_lock(&g_mock.mu);
      g_mock.conns--;
      pthread_cond_broadcast(&g_mock.cv);
      pthread_mutex_unlock(&g_mock.mu);
      continue;
    }
    pthread_detach(thread);
  }
  return NULL;
}

static bool mock_start(void) {
  memset(&g_mock, 0, sizeof(g_mock));
  g_mock.listen_fd = -1;
  pthread_mutex_init(&g_mock.mu, NULL);
  pthread_cond_init(&g_mock.cv, NULL);

  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return false;
  int on = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port        = 0;
  if (bind(fd, (struct sockaddr*) &addr, sizeof(addr)) != 0 || listen(fd, 32) != 0) {
    close(fd);
    return false;
  }
  socklen_t len = sizeof(addr);
  if (getsockname(fd, (struct sockaddr*) &addr, &len) != 0) {
    close(fd);
    return false;
  }
  g_mock.listen_fd = fd;
  g_mock.port      = ntohs(addr.sin_port);
  return pthread_create(&g_mock.thread, NULL, mock_accept_loop, NULL) == 0;
}

static void mock_stop(void) {
  pthread_mutex_lock(&g_mock.mu);
  g_mock.stop    = 1;
  g_mock.release = 1;
  pthread_cond_broadcast(&g_mock.cv);
  pthread_mutex_unlock(&g_mock.mu);
  if (g_mock.listen_fd >= 0) {
    shutdown(g_mock.listen_fd, SHUT_RDWR);
    close(g_mock.listen_fd);
    g_mock.listen_fd = -1;
  }
  pthread_join(g_mock.thread, NULL);
  pthread_mutex_lock(&g_mock.mu);
  while (g_mock.conns > 0)
    pthread_cond_wait(&g_mock.cv, &g_mock.mu);
  pthread_mutex_unlock(&g_mock.mu);
  pthread_mutex_destroy(&g_mock.mu);
  pthread_cond_destroy(&g_mock.cv);
}

static void mock_release(void) {
  pthread_mutex_lock(&g_mock.mu);
  g_mock.release = 1;
  pthread_cond_broadcast(&g_mock.cv);
  pthread_mutex_unlock(&g_mock.mu);
}

static int mock_accepted(void) {
  pthread_mutex_lock(&g_mock.mu);
  int n = g_mock.accepted;
  pthread_mutex_unlock(&g_mock.mu);
  return n;
}

static int accepted_reached(void) {
  return mock_accepted() >= g_wait_target;
}

static bool wait_until(int (*pred)(void), int timeout_ms) {
  int waited = 0;
  while (waited < timeout_ms) {
    if (pred()) return true;
    usleep(20000);
    waited += 20;
  }
  return pred() != 0;
}

/** True once every accepted upstream connection has been answered and no new one arrived for a beat. */
static bool wait_mock_settled(int timeout_ms) {
  int last    = -1;
  int stable  = 0;
  int waited  = 0;
  while (waited < timeout_ms) {
    pthread_mutex_lock(&g_mock.mu);
    int accepted  = g_mock.accepted;
    int responded = g_mock.responded;
    int conns     = g_mock.conns;
    pthread_mutex_unlock(&g_mock.mu);
    if (accepted > 0 && accepted == responded && conns == 0 && accepted == last)
      stable += 20;
    else {
      last   = accepted;
      stable = 0;
    }
    if (stable >= 400) return true;
    usleep(20000);
    waited += 20;
  }
  return false;
}

static const char* build_post(const char* path, const char* json) {
  snprintf(g_http, sizeof(g_http),
           "POST %s HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
           "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
           path, strlen(json), json);
  return g_http;
}

static int response_complete(const char* buf, size_t n) {
  const char* end = NULL;
  for (size_t i = 0; i + 3 < n; i++) {
    if (buf[i] == '\r' && buf[i + 1] == '\n' && buf[i + 2] == '\r' && buf[i + 3] == '\n') {
      end = buf + i;
      break;
    }
  }
  if (!end) return 0;
  size_t header_len = (size_t) (end - buf) + 4;
  int    body_len   = 0;
  for (const char* line = buf; line < end; line++) {
    if (strncasecmp(line, "Content-Length:", 15) == 0) {
      body_len = atoi(line + 15);
      break;
    }
    const char* nl = strchr(line, '\n');
    if (!nl || nl >= end) break;
    line = nl;
  }
  return n >= header_len + (size_t) body_len;
}

static int recv_response(int fd, char* out, size_t cap, int timeout_ms) {
  size_t got    = 0;
  int    waited = 0;
  if (cap == 0) return -1;
  out[0] = '\0';
  while (got + 1 < cap && waited < timeout_ms) {
    if (response_complete(out, got)) break;
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    int           rc  = poll(&pfd, 1, 50);
    if (rc < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (rc == 0) {
      waited += 50;
      continue;
    }
    ssize_t r = recv(fd, out + got, cap - 1 - got, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (r == 0) break;
    got += (size_t) r;
    out[got] = '\0';
    waited   = 0;
  }
  return (int) got;
}

static void assert_server_idle(void) {
  int fd = tcp_connect(SERVER_PORT);
  TEST_ASSERT_TRUE(fd >= 0);
  TEST_ASSERT_TRUE(send_all(fd, "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"));
  char buf[4096];
  int  n = recv_response(fd, buf, sizeof(buf), 2000);
  close(fd);
  TEST_ASSERT_TRUE(n > 0);
  // The health handler reads the counter before its own respond() lowers it,
  // so a finished previous request shows up as exactly this one open request.
  TEST_ASSERT_NOT_NULL(strstr(buf, "\"status\":\"ok\""));
  TEST_ASSERT_NOT_NULL(strstr(buf, "\"open_requests\":1"));
}

/**
 * Reads `open_requests` from a `/health` response that includes its headers.
 *
 * @param buf response bytes, NUL-terminated
 * @return the counter, or -1 when the field is absent
 */
static int parse_open_requests(const char* buf) {
  const char* p = strstr(buf, "\"open_requests\":");
  if (!p) return -1;
  return atoi(p + (int) strlen("\"open_requests\":"));
}

/**
 * Performs one `GET /health` and returns the counter the handler observed.
 *
 * The handler increments the counter for itself before reading it.
 *
 * @return the counter, or -1 when the exchange failed
 */
static int fetch_open_requests(void) {
  int fd = tcp_connect(SERVER_PORT);
  if (fd < 0) return -1;
  if (!send_all(fd, "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n")) {
    close(fd);
    return -1;
  }
  char buf[4096];
  int  n = recv_response(fd, buf, sizeof(buf), 2000);
  close(fd);
  if (n <= 0 || !strstr(buf, "\"status\":\"ok\"")) return -1;
  return parse_open_requests(buf);
}

/**
 * Polls `/health` until `open_requests` equals `expected`, or a lower value appears.
 *
 * A value below `expected` is returned immediately. The disconnect path clamps the
 * counter at zero, so waiting out the timeout would hide a double decrement.
 *
 * @param expected counter value that means the disconnect released the request once
 * @param timeout_ms how long a not-yet-processed close may keep the old value
 * @return the last counter read, or -1 when `/health` itself failed
 */
static int wait_open_requests(int expected, int timeout_ms) {
  int last   = -1;
  int waited = 0;
  while (waited < timeout_ms) {
    last = fetch_open_requests();
    if (last < 0) return -1;
    if (last == expected || last < expected) return last;
    usleep(20000);
    waited += 20;
  }
  return last;
}

/**
 * Reads until the peer closes or `timeout_ms` elapses.
 *
 * @param fd connected socket
 * @param out buffer for bytes that arrive before the close
 * @param cap size of `out` in bytes
 * @param timeout_ms how long to wait for the peer to close
 * @return bytes read when the peer closed, -1 on a read error, -2 on timeout
 */
static int recv_until_closed(int fd, char* out, size_t cap, int timeout_ms) {
  size_t got    = 0;
  int    waited = 0;
  if (cap == 0) return -1;
  out[0] = '\0';
  while (waited < timeout_ms && got + 1 < cap) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    int           rc  = poll(&pfd, 1, 50);
    if (rc < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (rc == 0) {
      waited += 50;
      continue;
    }
    ssize_t r = recv(fd, out + got, cap - 1 - got, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
      return -1;
    }
    if (r == 0) return (int) got;
    got += (size_t) r;
    out[got] = '\0';
    waited   = 0;
  }
  return got > 0 ? (int) got : -2;
}

/**
 * Sends `request`, waits until the upstream has it, closes the client, then lets the upstream answer.
 *
 * The pause between the close and the upstream response is the use-after-free window.
 */
static void run_disconnect_case(const char* request) {
  int before = mock_accepted();
  int fd     = tcp_connect(SERVER_PORT);
  TEST_ASSERT_TRUE(fd >= 0);
  TEST_ASSERT_TRUE(send_all(fd, request));
  g_wait_target = before + 1;
  TEST_ASSERT_TRUE_MESSAGE(wait_until(accepted_reached, 5000), "upstream was not contacted");
  close(fd);
  usleep(80000);
  mock_release();
  TEST_ASSERT_TRUE_MESSAGE(wait_mock_settled(8000), "request did not finish after the upstream answered");
  assert_server_idle();
}

void setUp(void) {
  signal(SIGPIPE, SIG_IGN);
  g_mock_response = NULL;
  if (!mock_start()) {
    fprintf(stderr, "mock upstream failed to start\n");
    exit(1);
  }
  snprintf(g_upstream_url, sizeof(g_upstream_url), "http://127.0.0.1:%d", g_mock.port);

  http_server_t config          = {0};
  config.port                   = SERVER_PORT;
  config.host                   = TEST_HOST;
  config.chain_id               = 1;
  config.rpc_nodes              = g_upstream_url;
  config.beacon_nodes           = g_upstream_url;
  config.rpc_head_poll_enabled  = 0;
  c4_test_server_setup(&config);
  // Replace the file-mock rewriter. It was set before startup, so client-type
  // detection stayed disabled, and requests now hit the hanging upstream.
  c4_test_url_rewriter = passthrough_rewriter;
}

void tearDown(void) {
  // A failed assertion returns here while the mock is still holding the upstream
  // socket. Release it first, otherwise the server thread never leaves curl.
  mock_release();
  c4_test_server_teardown();
  mock_stop();
}

void test_disconnect_during_unverified_rpc(void) {
  run_disconnect_case(build_post(
      "/unverified_rpc",
      "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"eth_blockNumber\",\"params\":[]}"));
}

void test_disconnect_during_proof(void) {
  // version 196608 is 3.0.0, so the request is handled locally and not forwarded.
  run_disconnect_case(build_post(
      "/proof",
      "{\"method\":\"eth_getBalance\",\"params\":[\"0x0000000000000000000000000000000000000001\",\"latest\"],\"version\":196608}"));
}

void test_disconnect_during_rpc_verify(void) {
  run_disconnect_case(build_post(
      "/rpc",
      "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"eth_getBalance\",\"params\":[\"0x0000000000000000000000000000000000000001\",\"latest\"]}"));
}

void test_pipelined_requests_are_rejected(void) {
  int fd = tcp_connect(SERVER_PORT);
  TEST_ASSERT_TRUE(fd >= 0);
  TEST_ASSERT_TRUE(send_all(fd,
                            "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"
                            "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n"));
  char buf[4096];
  recv_response(fd, buf, sizeof(buf), 1000);
  close(fd);
  usleep(50000);
  assert_server_idle();
}

void test_keepalive_sequential_requests(void) {
  int fd = tcp_connect(SERVER_PORT);
  TEST_ASSERT_TRUE(fd >= 0);
  const char* req = "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: keep-alive\r\n\r\n";
  char        buf[4096];
  for (int i = 0; i < 2; i++) {
    TEST_ASSERT_TRUE(send_all(fd, req));
    int n = recv_response(fd, buf, sizeof(buf), 2000);
    if (n <= 0 || !strstr(buf, "\"status\":\"ok\""))
      fprintf(stderr, "KEEPALIVE RESPONSE %d (%d bytes):\n%.*s\n", i, n, n > 0 ? n : 0, buf);
    TEST_ASSERT_TRUE(n > 0);
    TEST_ASSERT_NOT_NULL(strstr(buf, "\"status\":\"ok\""));
    TEST_ASSERT_NOT_NULL(strstr(buf, "\"open_requests\":1"));
    usleep(30000);
  }
  close(fd);
}

/**
 * A reset while the handler is blocked used to take the read-error path, write a 500,
 * and free `client_t` because the phase was no longer in flight.
 *
 * The idle health check cannot see a double decrement: the counter clamps at zero.
 * A second request that is still running makes one release show up as 2 and two releases as 1.
 */
void test_reset_releases_open_requests_once(void) {
  // Different bodies: identical in-flight RPC calls are joined onto one upstream connection.
  const char* json_a = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"eth_blockNumber\",\"params\":[]}";
  const char* json_b = "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"eth_chainId\",\"params\":[]}";
  char        post_a[1024];
  char        post_b[1024];
  int         wrote_a = snprintf(post_a, sizeof(post_a),
                                 "POST /unverified_rpc HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                                 "Content-Type: application/json\r\nContent-Length: %zu\r\n"
                                 "Connection: close\r\n\r\n%s",
                                 strlen(json_a), json_a);
  int         wrote_b = snprintf(post_b, sizeof(post_b),
                                 "POST /unverified_rpc HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                                 "Content-Type: application/json\r\nContent-Length: %zu\r\n"
                                 "Connection: close\r\n\r\n%s",
                                 strlen(json_b), json_b);
  TEST_ASSERT_TRUE(wrote_a > 0 && (size_t) wrote_a < sizeof(post_a));
  TEST_ASSERT_TRUE(wrote_b > 0 && (size_t) wrote_b < sizeof(post_b));

  int before = mock_accepted();
  int fd_a   = tcp_connect(SERVER_PORT);
  int fd_b   = tcp_connect(SERVER_PORT);
  TEST_ASSERT_TRUE(fd_a >= 0);
  TEST_ASSERT_TRUE(fd_b >= 0);
  TEST_ASSERT_TRUE(send_all(fd_a, post_a));
  TEST_ASSERT_TRUE(send_all(fd_b, post_b));
  g_wait_target = before + 2;
  TEST_ASSERT_TRUE_MESSAGE(wait_until(accepted_reached, 5000), "upstream was not contacted");

  struct linger ling = {.l_onoff = 1, .l_linger = 0};
  TEST_ASSERT_EQUAL_INT(0, setsockopt(fd_a, SOL_SOCKET, SO_LINGER, &ling, sizeof(ling)));
  close(fd_a);

  int seen = wait_open_requests(2, 2000);
  TEST_ASSERT_EQUAL_INT_MESSAGE(2, seen,
                                "expected the surviving request plus this health check; 1 means the reset decremented twice, 3 means it did not decrement");

  close(fd_b);
  usleep(80000);
  mock_release();
  TEST_ASSERT_TRUE_MESSAGE(wait_mock_settled(8000), "requests did not finish after the upstream answered");
  assert_server_idle();
}

/**
 * Two GETs only observe a parser error while a response is already being written.
 * A second message that arrives while the handler still owns the payload must close
 * the socket without a write; an error response here would free the client early.
 */
void test_pipeline_rejected_while_in_flight(void) {
  const char* json = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"eth_blockNumber\",\"params\":[]}";
  char        req[2048];
  int         wrote = snprintf(req, sizeof(req),
                               "POST /unverified_rpc HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                               "Content-Type: application/json\r\nContent-Length: %zu\r\n"
                               "Connection: keep-alive\r\n\r\n%s"
                               "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n",
                               strlen(json), json);
  TEST_ASSERT_TRUE(wrote > 0 && (size_t) wrote < sizeof(req));

  int before = mock_accepted();
  int fd     = tcp_connect(SERVER_PORT);
  TEST_ASSERT_TRUE(fd >= 0);
  TEST_ASSERT_TRUE(send_all(fd, req));
  g_wait_target = before + 1;
  TEST_ASSERT_TRUE_MESSAGE(wait_until(accepted_reached, 5000), "upstream was not contacted");

  char buf[4096];
  int  n = recv_until_closed(fd, buf, sizeof(buf), 2000);
  if (n > 0)
    fprintf(stderr, "IN-FLIGHT PIPELINE RESPONSE (%d bytes):\n%.*s\n", n, n, buf);
  close(fd);
  TEST_ASSERT_TRUE_MESSAGE(n == 0 || n == -1,
                           "pipelined request must close the connection without a response");

  usleep(80000);
  mock_release();
  TEST_ASSERT_TRUE_MESSAGE(wait_mock_settled(8000), "request did not finish after the upstream answered");
  assert_server_idle();
}

/**
 * Keep-alive for `/health` never leaves the synchronous respond path.
 * An upstream callback has to answer and return the same connection to idle.
 */
void test_keepalive_after_upstream_request(void) {
  const char* json = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"eth_blockNumber\",\"params\":[]}";
  char        req[1024];
  int         wrote = snprintf(req, sizeof(req),
                               "POST /unverified_rpc HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                               "Content-Type: application/json\r\nContent-Length: %zu\r\n"
                               "Connection: keep-alive\r\n\r\n%s",
                               strlen(json), json);
  TEST_ASSERT_TRUE(wrote > 0 && (size_t) wrote < sizeof(req));

  int before = mock_accepted();
  int fd     = tcp_connect(SERVER_PORT);
  TEST_ASSERT_TRUE(fd >= 0);
  TEST_ASSERT_TRUE(send_all(fd, req));
  g_wait_target = before + 1;
  TEST_ASSERT_TRUE_MESSAGE(wait_until(accepted_reached, 5000), "upstream was not contacted");
  mock_release();

  char buf[4096];
  int  n = recv_response(fd, buf, sizeof(buf), 5000);
  if (n <= 0 || !strstr(buf, "keep-alive"))
    fprintf(stderr, "UPSTREAM KEEPALIVE RESPONSE (%d bytes):\n%.*s\n", n, n > 0 ? n : 0, buf);
  TEST_ASSERT_TRUE(n > 0);
  TEST_ASSERT_NOT_NULL(strstr(buf, "HTTP/1.1"));
  TEST_ASSERT_NOT_NULL(strstr(buf, "keep-alive"));
  usleep(30000);

  TEST_ASSERT_TRUE(send_all(fd, "GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n"));
  n = recv_response(fd, buf, sizeof(buf), 2000);
  if (n <= 0 || !strstr(buf, "\"status\":\"ok\""))
    fprintf(stderr, "KEEPALIVE AFTER UPSTREAM (%d bytes):\n%.*s\n", n, n > 0 ? n : 0, buf);
  close(fd);
  TEST_ASSERT_TRUE(n > 0);
  TEST_ASSERT_NOT_NULL(strstr(buf, "\"status\":\"ok\""));
  TEST_ASSERT_NOT_NULL(strstr(buf, "\"open_requests\":1"));
}

void test_disconnect_during_beacon_proxy(void) {
  run_disconnect_case("GET /eth/v1/beacon/headers/head HTTP/1.1\r\n"
                      "Host: 127.0.0.1\r\nAccept: application/json\r\nConnection: close\r\n\r\n");
}

/**
 * The other disconnect cases answer with an empty 500, so the callbacks take the error branch.
 * A 200 body is freed by the callback after `c4_http_respond`. The respond path must not free it too.
 */
void test_disconnect_discards_upstream_body(void) {
  const char* body = "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":\"0x1\"}";
  char        resp[256];
  int         wrote = snprintf(resp, sizeof(resp),
                               "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                               "Content-Length: %zu\r\nConnection: close\r\n\r\n%s",
                               strlen(body), body);
  TEST_ASSERT_TRUE(wrote > 0 && (size_t) wrote < sizeof(resp));
  g_mock_response = resp;
  run_disconnect_case(build_post(
      "/unverified_rpc",
      "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"eth_blockNumber\",\"params\":[]}"));
}

void test_disconnect_during_legacy_proof_forward(void) {
  http_server.v2_prover = g_upstream_url;
  // version 0 is treated as a legacy client and forwarded to v2_prover.
  run_disconnect_case(build_post(
      "/proof",
      "{\"method\":\"eth_blockNumber\",\"params\":[],\"version\":0}"));
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_disconnect_during_unverified_rpc);
  RUN_TEST(test_disconnect_during_proof);
  RUN_TEST(test_disconnect_during_rpc_verify);
  RUN_TEST(test_pipelined_requests_are_rejected);
  RUN_TEST(test_keepalive_sequential_requests);
  RUN_TEST(test_reset_releases_open_requests_once);
  RUN_TEST(test_pipeline_rejected_while_in_flight);
  RUN_TEST(test_keepalive_after_upstream_request);
  RUN_TEST(test_disconnect_during_beacon_proxy);
  RUN_TEST(test_disconnect_discards_upstream_body);
  RUN_TEST(test_disconnect_during_legacy_proof_forward);
  return UNITY_END();
}

#else // _WIN32

void setUp(void) {}
void tearDown(void) {}

void test_skipped_on_windows(void) {
  TEST_IGNORE_MESSAGE("client disconnect test uses POSIX sockets");
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_skipped_on_windows);
  return UNITY_END();
}

#endif // _WIN32
#else  // !HTTP_SERVER

int main(void) {
  fprintf(stderr, "test_server_client_disconnect: Skipped (HTTP_SERVER not enabled)\n");
  return 0;
}

#endif // HTTP_SERVER
