/*
 * Copyright 2025 corpus.core
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#define _GNU_SOURCE
#include "cache.h"
#include "logger.h"
#include "server.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>

// Platform-specific includes
#ifdef _WIN32
#include "../util/win_compat.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#define UV_TRY(cmd, msg, catch)                          \
  do {                                                   \
    int r = cmd;                                         \
    if (r != 0) {                                        \
      log_error(":: error %s: %s", msg, uv_strerror(r)); \
      catch;                                             \
    }                                                    \
  } while (0)

#define MC_RETRY_INTERVAL_MS  1000 // how often lost connections are reopened
#define MC_CONNECT_TIMEOUT_MS 3000 // give up on a connection attempt after this time

// Lifecycle of a pooled connection
typedef enum mc_conn_state {
  MC_CONN_CLOSED = 0, // no open handle, the retry timer opens a new one
  MC_CONN_CONNECTING, // uv_tcp_connect is pending
  MC_CONN_CONNECTED,  // usable, either idle or in_use
  MC_CONN_CLOSING     // uv_close is pending
} mc_conn_state_t;

// Connection structure
typedef struct mc_conn_s {
  mc_t*           client;
  void*           data; // request currently using the connection, which owns itself
  uv_tcp_t        tcp;
  bool            in_use;
  bool            first_attempt_done; // the first connection attempt succeeded or failed
  uint64_t        connect_start;      // uv_now() when the current attempt started
  mc_conn_state_t state;
} mc_conn_t;

// Define the operation types
typedef enum mc_op_type {
  QUEUE_OP_GET = 1,
  QUEUE_OP_SET = 2
} mc_op_type_t;

// Enum for request types (distinct from queue op types)
typedef enum req_type {
  REQ_GET = 10,
  REQ_SET = 11
} req_type_e;

// Simple queued operation structure - NO callback list, just basic fields
typedef struct mc_queued_op_s {
  mc_op_type_t type;
  union {
    struct {
      char*       key;
      size_t      keylen;
      void*       data;
      memcache_cb cb;
    } get;
    struct {
      char*    key;
      size_t   keylen;
      char*    value;
      size_t   value_len;
      uint32_t ttl;
    } set;
  } op;
  struct mc_queued_op_s* next;
} mc_queued_op_t;

// Memcached client structure
typedef struct mc_s {
  uv_loop_t*         loop;
  mc_conn_t*         connections;
  unsigned int       size;
  unsigned int       connected; // connections in state MC_CONN_CONNECTED
  unsigned int       available; // connected and not in_use
  uv_timer_t         retry_timer;
  unsigned int       open_handles; // libuv handles that were not reported as closed yet
  bool               freed;        // memcache_free was called, the last closed handle frees the client
  bool               stopped;      // no new connections are opened anymore
  bool               down_logged;  // the current outage was already logged
  struct sockaddr_in server_addr;
  mc_queued_op_t*    queue_head;     // Operation queue head
  mc_queued_op_t*    queue_tail;     // Operation queue tail
  unsigned int       queue_size;     // Current queue size
  unsigned int       max_queue_size; // Maximum queue size (limit)
} mc_t;

// Request structure for set operations (Moved earlier)
typedef struct {
  req_type_e  type; // Type identifier (must be first)
  mc_t*       client;
  mc_conn_t*  connection;
  uv_buf_t    msg[3];
  uv_write_t* write_req; // Pointer to the write request struct
} mc_set_req_t;

// Request structure for get operations (Moved earlier)
typedef struct {
  req_type_e  type; // Type identifier (must be first)
  mc_t*       client;
  void*       data;
  memcache_cb cb;
  mc_conn_t*  connection;
  char*       key; // key to get
  size_t      keylen;
  uv_buf_t    msg[3];
  buffer_t    buffer;    // data received
  uv_write_t* write_req; // Pointer to the write request struct
} mc_get_req_t;

// Forward declarations for static free functions
static void req_get_free(mc_get_req_t* req);
static void req_set_free(mc_set_req_t* req);
// Forward declarations for connection handling
static void mc_release_connection(mc_conn_t* connection);
static void mc_connect(mc_conn_t* connection);
static void mc_process_queue(mc_t* client);
static void mc_fail_queue(mc_t* client);

/**
 * Frees the client once `memcache_free` was called and libuv released its last handle.
 *
 * The handles are part of the client, so the memory must stay valid until then.
 *
 * @param client memcached client
 */
static void mc_handle_closed(mc_t* client) {
  client->open_handles--;
  if (!client->freed || client->open_handles > 0) return;
  safe_free(client->connections);
  safe_free(client);
}

/**
 * uv_close callback for memcached connections. The retry timer may reuse the handle from here on.
 *
 * @param handle closed TCP handle
 */
static void on_conn_close(uv_handle_t* handle) {
  mc_conn_t* connection = (mc_conn_t*) handle->data;
  connection->state     = MC_CONN_CLOSED;
  // Failed requests were detached before. What is left is a GET that memcache_free() dropped while it waited for its
  // reply, because pending writes end with UV_ECANCELED before this callback.
  if (connection->data) req_get_free((mc_get_req_t*) connection->data);
  connection->data = NULL;
  mc_handle_closed(connection->client);
}

/**
 * uv_close callback for the retry timer.
 *
 * @param handle closed timer handle
 */
static void on_timer_close(uv_handle_t* handle) {
  mc_handle_closed((mc_t*) handle->data);
}

/**
 * Tells whether a queued operation can still be sent: either a connection exists
 * that will be released, or a connection is being opened for the first time.
 *
 * Later attempts do not count. While memcached is down, operations fail at once
 * instead of waiting for the outage to end.
 *
 * @param client memcached client
 * @return true if waiting makes sense
 */
static bool mc_can_wait(mc_t* client) {
  if (client->connected > 0) return true;
  for (unsigned int i = 0; i < client->size; i++) {
    mc_conn_t* connection = client->connections + i;
    if (connection->state == MC_CONN_CONNECTING && !connection->first_attempt_done) return true;
  }
  return false;
}

/**
 * Reopens closed connections and gives up on attempts that take too long.
 *
 * @param timer retry timer of the client
 */
static void on_retry_timer(uv_timer_t* timer) {
  mc_t* client = (mc_t*) timer->data;
  for (unsigned int i = 0; i < client->size && !client->stopped; i++) {
    mc_conn_t* connection = client->connections + i;
    if (connection->state == MC_CONN_CLOSED)
      mc_connect(connection);
    else if (connection->state == MC_CONN_CONNECTING &&
             uv_now(client->loop) - connection->connect_start >= MC_CONNECT_TIMEOUT_MS &&
             !uv_is_closing((uv_handle_t*) &connection->tcp))
      uv_close((uv_handle_t*) &connection->tcp, on_conn_close); // reports UV_ECANCELED to on_connection first
  }
  if (client->connected == client->size) uv_timer_stop(timer);
}

/**
 * Closes a connection that must not be used anymore and has it reopened by the retry timer.
 *
 * The caller still owns the request that was using the connection. Queued operations
 * fail here if no other connection is left.
 *
 * @param connection connection in any state
 */
static void mc_drop_connection(mc_conn_t* connection) {
  mc_t* client = connection->client;
  if (connection->state == MC_CONN_CONNECTED) {
    client->connected--;
    if (!connection->in_use) client->available--;
  }
  connection->state  = MC_CONN_CLOSING;
  connection->in_use = false;
  connection->data   = NULL;
  if (!uv_is_closing((uv_handle_t*) &connection->tcp))
    uv_close((uv_handle_t*) &connection->tcp, on_conn_close);
  if (!client->stopped && !uv_is_active((uv_handle_t*) &client->retry_timer))
    uv_timer_start(&client->retry_timer, on_retry_timer, MC_RETRY_INTERVAL_MS, MC_RETRY_INTERVAL_MS);
  if (client->connected == 0 && !client->down_logged && !client->stopped) {
    client->down_logged = true;
    log_error(":: no memcached connection left, retrying every %d ms", (uint32_t) MC_RETRY_INTERVAL_MS);
  }
  if (!mc_can_wait(client)) mc_fail_queue(client);
}

// memcache connecting
static void on_alloc(uv_handle_t* handle, size_t suggested_size, uv_buf_t* buf) {
  if (!handle || !buf) {
    log_error("Error: on_alloc called with invalid parameters");
    if (buf) {
      buf->base = NULL;
      buf->len  = 0;
    }
    return;
  }

  // Cap the allocation size to prevent excessive memory usage
  size_t safe_size = suggested_size;
  if (safe_size > 64 * 1024) {
    safe_size = 64 * 1024; // Limit to 64KB
  }

  buf->base = (char*) safe_malloc(safe_size);
  if (!buf->base) {
    log_error("Error: Failed to allocate memory in on_alloc");
    buf->len = 0;
    return;
  }

  buf->len = safe_size;
}
static void on_connection(uv_connect_t* req, int status) {
  mc_conn_t* connection = (mc_conn_t*) req->data;
  mc_t*      client     = connection->client;
  safe_free(req);

  connection->first_attempt_done = true;

  if (status != 0) {
    if (!client->down_logged && !client->stopped)
      log_error(":: error connecting to memcached: %s", uv_strerror(status));
    mc_drop_connection(connection);
    return;
  }

  connection->state   = MC_CONN_CONNECTED;
  client->down_logged = false;
  client->connected++;
  client->available++;

  if (client->connected == client->size)
    log_info(":: connected all connections to memcached server");

  // Operations may have been queued while there was no connection
  mc_process_queue(client);
}

/**
 * Opens a connection. A failure is retried by the retry timer.
 *
 * @param connection connection in state MC_CONN_CLOSED
 */
static void mc_connect(mc_conn_t* connection) {
  mc_t* client = connection->client;
  UV_TRY(uv_tcp_init(client->loop, &connection->tcp), "error initializing tcp", return);
  client->open_handles++;
  connection->tcp.data      = connection;
  connection->state         = MC_CONN_CONNECTING;
  connection->connect_start = uv_now(client->loop);

  uv_connect_t* req = (uv_connect_t*) safe_calloc(1, sizeof(uv_connect_t));
  req->data         = connection;
  UV_TRY(uv_tcp_connect(req, &connection->tcp, (const struct sockaddr*) &client->server_addr, on_connection),
         "error connecting to memcached",
         {
           safe_free(req);
           connection->first_attempt_done = true;
           mc_drop_connection(connection);
         });
}

// Create a new memcached client
mc_t* memcache_new(unsigned int pool_size, const char* host, int port) {
  // On Windows, creating the loop initializes Winsock, which getaddrinfo needs
  uv_loop_t*      loop  = uv_default_loop();
  struct addrinfo hints = {0};
  hints.ai_family       = AF_INET;     // IPv4
  hints.ai_socktype     = SOCK_STREAM; // TCP

  // resolve address
  struct addrinfo* result;
  int              r = getaddrinfo(host, NULL, &hints, &result);
  if (r != 0) {
    log_error("Failed to resolve hostname %s: %s", host, gai_strerror(r));
    return NULL;
  }
  struct sockaddr_in addr;
  memcpy(&addr, result->ai_addr, sizeof(struct sockaddr_in));
  addr.sin_port = htons(port);
  freeaddrinfo(result);

  // create client
  mc_t* client = (mc_t*) safe_calloc(1, sizeof(mc_t));
  if (!client) return NULL;

  client->loop           = loop;
  client->size           = pool_size;
  client->server_addr    = addr;
  client->connections    = (mc_conn_t*) safe_calloc(pool_size, sizeof(mc_conn_t));
  client->queue_head     = NULL;
  client->queue_tail     = NULL;
  client->queue_size     = 0;
  client->max_queue_size = pool_size * 10; // Allow 10x the pool size for queued operations

  if (!client->connections) {
    safe_free(client);
    return NULL;
  }

  uv_timer_init(client->loop, &client->retry_timer);
  client->retry_timer.data = client;
  client->open_handles     = 1;
  // The server stops by running the loop until nothing is active, so the timer must not count.
  uv_unref((uv_handle_t*) &client->retry_timer);
  if (pool_size > 0)
    uv_timer_start(&client->retry_timer, on_retry_timer, MC_RETRY_INTERVAL_MS, MC_RETRY_INTERVAL_MS);

  for (unsigned int i = 0; i < pool_size; i++)
    client->connections[i].client = client;
  for (unsigned int i = 0; i < pool_size; i++)
    mc_connect(client->connections + i);

  return client;
}

/**
 * Completes all queued operations as failed: a GET reports NULL, a SET is dropped.
 *
 * @param client memcached client
 */
static void mc_fail_queue(mc_t* client) {
  if (!client) return;

  // Detach the queue first, a callback may start new operations
  mc_queued_op_t* current = client->queue_head;
  client->queue_head      = NULL;
  client->queue_tail      = NULL;
  client->queue_size      = 0;

  while (current) {
    mc_queued_op_t* next = current->next;

    if (current->type == QUEUE_OP_GET) {
      safe_free(current->op.get.key);
      // Call callback with NULL to indicate failure
      if (current->op.get.cb) {
        current->op.get.cb(current->op.get.data, NULL, 0);
      }
    }
    else { // QUEUE_OP_SET
      safe_free(current->op.set.key);
      safe_free(current->op.set.value);
    }

    safe_free(current);
    current = next;
  }
}

void memcache_stop_reconnect(mc_t* client) {
  if (!client || client->stopped) return;
  client->stopped = true;
  uv_timer_stop(&client->retry_timer);
  for (unsigned int i = 0; i < client->size; i++) {
    mc_conn_t* connection = client->connections + i;
    if (connection->state == MC_CONN_CONNECTING && !uv_is_closing((uv_handle_t*) &connection->tcp))
      uv_close((uv_handle_t*) &connection->tcp, on_conn_close);
  }
}

// Free the memcached client
void memcache_free(mc_t** client_p) {
  if (!client_p || !*client_p) return;

  mc_t* client = *client_p;

  memcache_stop_reconnect(client);
  client->freed = true;
  uv_close((uv_handle_t*) &client->retry_timer, on_timer_close);

  // Clean up any queued operations
  mc_fail_queue(client);

  // Close connections (only if not already closing)
  // During shutdown, uv_walk may have already closed these handles
  for (unsigned int i = 0; i < client->size; i++) {
    if (client->connections[i].state != MC_CONN_CLOSED && !uv_is_closing((uv_handle_t*) &client->connections[i].tcp)) {
      uv_close((uv_handle_t*) &client->connections[i].tcp, on_conn_close);
    }
  }

  // Do not free the client here: libuv references the handles inside of it until their close callbacks ran.
  // The last of these callbacks frees it, see mc_handle_closed().
  *client_p = NULL; // Clear the pointer to prevent double-free attempts
}

static mc_conn_t* mc_get_connection(mc_t* client) {
  if (!client) {
    log_error("Error: mc_get_connection called with NULL client");
    return NULL;
  }

  // If no connections are available, log it (rate-limited to avoid log spam under heavy load)
  if (client->available == 0) {
    static uint64_t last_pool_warn_ms    = 0;
    static uint32_t pool_warn_suppressed = 0;
    static bool     first_warn           = true;
    uint64_t        now                  = uv_now(client->loop);
    if (first_warn || now - last_pool_warn_ms > 1000) {
      first_warn = false;
      if (pool_warn_suppressed > 0)
        log_warn("No available connections in pool (size: %d, connected: %d) - %d warnings suppressed",
                 (uint32_t) client->size, (uint32_t) client->connected, pool_warn_suppressed);
      else
        log_warn("No available connections in pool (size: %d, connected: %d)",
                 (uint32_t) client->size, (uint32_t) client->connected);
      last_pool_warn_ms    = now;
      pool_warn_suppressed = 0;
    }
    else
      pool_warn_suppressed++;
    return NULL;
  }

  // Find an available connection
  for (unsigned int i = 0; i < client->size; i++) {
    mc_conn_t* connection = client->connections + i;

    // Skip connections that are in use or not connected
    if (connection->in_use || connection->state != MC_CONN_CONNECTED) {
      continue;
    }

    // Connection looks valid, mark it as in use
    client->available--;
    connection->in_use = true;
    return connection;
  }

  return NULL;
}

// Function to add an operation to the queue
static int mc_queue_operation(mc_t* client, mc_queued_op_t* op) {
  if (!client || !op) return -1;

  // Nothing would ever process the queue (already logged when the last connection was lost)
  if (client->size > 0 && !mc_can_wait(client)) return -1;

  // Check if queue is full (safety limit to prevent memory exhaustion)
  if (client->queue_size >= client->max_queue_size) {
    log_warn("Memcached operation queue is full (%d operations waiting)", (uint32_t) client->queue_size);
    return -1;
  }

  // Add to queue
  op->next = NULL;
  if (client->queue_tail) {
    client->queue_tail->next = op;
  }
  else {
    client->queue_head = op;
  }
  client->queue_tail = op;
  client->queue_size++;

  return 0;
}

/**
 * Sends queued operations as long as connections are available.
 *
 * @param client memcached client
 */
static void mc_process_queue(mc_t* client) {
  // Every round either uses up a connection or drops a broken one, so this ends.
  while (client && client->queue_head && client->available > 0) {
    mc_queued_op_t* op = client->queue_head;
    client->queue_head = op->next;
    if (!client->queue_head) {
      client->queue_tail = NULL;
    }
    client->queue_size--;

    if (op->type == QUEUE_OP_GET) {
      int result = memcache_get(client, op->op.get.key, op->op.get.keylen, op->op.get.data, op->op.get.cb);
      safe_free(op->op.get.key);
      // The original memcache_get() already returned 0 for this operation, so its caller relies on the callback.
      if (result != 0) op->op.get.cb(op->op.get.data, NULL, 0);
    }
    else { // QUEUE_OP_SET
      memcache_set(client, op->op.set.key, op->op.set.keylen,
                   op->op.set.value, op->op.set.value_len,
                   op->op.set.ttl);
      safe_free(op->op.set.key);
      safe_free(op->op.set.value);
    }

    safe_free(op);
  }
}

/// -------- SET ---------

static void req_set_free(mc_set_req_t* req) {
  if (!req) return;
  safe_free(req->msg[0].base);
  safe_free(req->msg[1].base);
  // Free the associated write request if it hasn't been freed yet
  if (req->write_req) {
    safe_free(req->write_req);
    req->write_req = NULL; // Avoid double free if somehow called again
  }
  safe_free(req);
}

static void on_set_write(uv_write_t* req, int status) {
  mc_set_req_t* req_data   = (mc_set_req_t*) req->data;
  mc_conn_t*    connection = req_data->connection;
  req_data->write_req      = NULL;
  safe_free(req);
  req_set_free(req_data);

  if (status != 0) {
    if (status != UV_ECANCELED) log_error("Error writing SET to memcached: %s", uv_strerror(status));
    mc_drop_connection(connection);
    return;
  }

  // With "noreply" flag, memcached won't send a response.
  // Release the connection immediately -- no read phase needed.
  mc_release_connection(connection);
}

// Set value in memcached
int memcache_set(mc_t* client, char* key, size_t keylen, char* value, size_t value_len,
                 uint32_t ttl) {
  if (!client || !key || keylen == 0 || !value) return -1;

  mc_conn_t* connection = mc_get_connection(client);
  if (!connection) {
    // No connections available, queue the operation
    mc_queued_op_t* op = (mc_queued_op_t*) safe_calloc(1, sizeof(mc_queued_op_t));
    if (!op) {
      return -1;
    }

    op->type       = QUEUE_OP_SET;
    op->op.set.key = strndup(key, keylen);
    if (!op->op.set.key) {
      safe_free(op);
      return -1;
    }
    op->op.set.keylen = keylen;
    // values may be binary (SSZ) and contain NUL bytes, so strndup would truncate the copy
    op->op.set.value = (char*) bytes_dup(bytes(value, value_len)).data;
    if (!op->op.set.value) {
      safe_free(op->op.set.key);
      safe_free(op);
      return -1;
    }
    op->op.set.value_len = value_len;
    op->op.set.ttl       = ttl;

    // Try to add to queue
    int result = mc_queue_operation(client, op);
    if (result != 0) {
      // Queue is full or other error, clean up and fail
      safe_free(op->op.set.key);
      safe_free(op->op.set.value);
      safe_free(op);
      return -1;
    }

    return 0;
  }

  // Use existing connection
  mc_set_req_t* req_data = (mc_set_req_t*) safe_calloc(1, sizeof(mc_set_req_t));
  if (!req_data) {
    mc_release_connection(connection);
    return -1;
  }

  req_data->client     = client;
  req_data->connection = connection;
  req_data->type       = REQ_SET;

  buffer_t command_buf  = {0};
  req_data->msg[0].base = bprintf(&command_buf, "set %s 0 %d %d noreply\r\n", key, (uint32_t) ttl, (uint32_t) value_len);
  // Assuming bprintf allocates; need to handle its failure if it can fail
  // For now, assume it succeeds or crashes

  // --- Allocation Path 2: value buffer ---
  req_data->msg[1].base = (char*) bytes_dup(bytes(value, value_len)).data;
  if (!req_data->msg[1].base) {       // Check allocation success for value dup
    safe_free(req_data->msg[0].base); // Free command buffer
    safe_free(req_data);              // Free req_data struct
    mc_release_connection(connection);
    return -1;
  }
  req_data->msg[0].len  = command_buf.data.len;
  req_data->msg[1].len  = value_len;
  req_data->msg[2].base = "\r\n";
  req_data->msg[2].len  = 2;
  req_data->write_req   = NULL;

  // Associate req_data with connection *AFTER* most allocations
  connection->data = req_data;

  // --- Allocation Path 3: write request struct ---
  uv_write_t* req = (uv_write_t*) safe_calloc(1, sizeof(uv_write_t));
  if (!req) {
    req_set_free(req_data); // Free buffers inside req_data
    mc_release_connection(connection);
    // req_data struct itself is freed by req_set_free
    return -1;
  }
  req_data->write_req = req;      // Store pointer to write request
  req->data           = req_data; // Link req back to req_data

  // --- uv_write Path ---
  int r = uv_write(req, (uv_stream_t*) &connection->tcp, req_data->msg, 3, on_set_write);
  if (r != 0) {
    log_error("Error uv_write in memcache_set: %s", uv_strerror(r));
    req_set_free(req_data); // also frees req
    mc_drop_connection(connection);
    return -1;
  }

  return 0;
}

/// -------- GET ---------

static void req_get_free(mc_get_req_t* req) {
  if (!req) {
    return; // Prevent double-free
  }
  safe_free(req->key);
  buffer_free(&req->buffer);
  // Free the associated write request if it hasn't been freed yet
  if (req->write_req) {
    safe_free(req->write_req);
    req->write_req = NULL; // Avoid double free
  }
  safe_free(req);
}

static void on_get_read(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf) {
  // Safety check for stream
  if (!stream) {
    log_error("Error: on_get_read called with null stream");
    if (buf && buf->base) safe_free(buf->base);
    return;
  }

  mc_conn_t* connection = (mc_conn_t*) stream->data;
  // Check if connection is valid
  if (!connection) {
    log_error("Error: Invalid connection in on_get_read");
    if (buf && buf->base) safe_free(buf->base);
    return;
  }

  // Get req_data BEFORE potential release
  mc_get_req_t* req_data = (mc_get_req_t*) connection->data;

  // Check if request data is valid
  if (!req_data) {
    log_error("Error: Invalid request data in on_get_read");
    if (buf && buf->base) safe_free(buf->base);
    uv_read_stop(stream); // Stop reading if request is bad
    return;
  }

  bool    done   = false;
  bool    broken = false; // the connection is lost or out of step with the protocol
  bytes_t result = NULL_BYTES;

  // Check for connection errors
  if (nread < 0 && nread != UV_EOF) {
    log_error("Connection error in get operation: %s", uv_strerror(nread));
    done   = true;
    broken = true;
    uv_read_stop(stream); // Stop reading on error
  }
  else if (nread == UV_EOF) {
    // Consider EOF without proper END protocol message an error/incomplete response
    log_warn("EOF received during get operation before END");
    done   = true;
    broken = true;
    uv_read_stop(stream); // Stop reading on EOF
  }
  else if (nread > 0 && buf && buf->base) {
    // Only append data if we have valid buffer and positive read length
    buffer_append(&req_data->buffer, bytes(buf->base, nread));
  }

  // Free the read buffer now, we've appended its content or handled error
  if (buf && buf->base) {
    safe_free(buf->base);
  }

  // Only proceed with parsing if we have data and aren't already done due to error/EOF
  if (!done && req_data->buffer.data.len > 0) {
    char* response   = (char*) req_data->buffer.data.data;
    char* end_header = NULL;

    // Find end of header
    for (size_t i = 0; i + 1 < req_data->buffer.data.len; i++) { // Use size_t for index
      if (response[i] == '\r' && response[i + 1] == '\n') {
        end_header = &response[i];
        break;
      }
    }

    // Check for "END" response (cache miss)
    // Need to check for "\r\n" after END for robustness
    // Only an END at the very beginning means "miss". Searching the whole buffer for it (memmem) on every
    // read callback rescans everything received so far, which is quadratic for large values (> 1MB receipts).
    if (req_data->buffer.data.len >= 5 && memcmp(response, "END\r\n", 5) == 0) {
      done = true;
      uv_read_stop(stream); // Stop reading if protocol END received
    }
    else if (end_header) { // Found a potential header line
      size_t value_len = 0;
      char   key[256]  = {0}; // Ensure buffer is large enough or dynamically size
      char   flags[32] = {0};
      // Optional CAS value
      // char   cas[32]   = {0};

      // Create a null-terminated copy of the header for sscanf
      size_t header_len = end_header - response;
      char*  header     = (char*) safe_malloc(header_len + 1);
      if (header) {
        memcpy(header, response, header_len);
        header[header_len] = '\0';

        // Parse header: VALUE <key> <flags> <bytes> [<cas unique>]\r\n
        // sscanf might be fragile; consider manual parsing for robustness
        // We primarily need the <bytes> field (value_len)
        int scan_res = sscanf(header, "VALUE %255s %31s %zu", key, flags, &value_len);

        if (scan_res >= 3) {                                              // Successfully parsed key, flags, and value_len
          size_t header_data_offset = header_len + 2;                     // Offset of data after header + \r\n
          size_t expected_total_len = header_data_offset + value_len + 7; // + \r\nEND\r\n (worst case)

          // Check if we have received the complete value data AND the trailing \r\nEND\r\n
          char* end_of_value = (char*) req_data->buffer.data.data + header_data_offset + value_len;
          if (req_data->buffer.data.len >= header_data_offset + value_len + 2 && // Check for at least \r\n after value
              memcmp(end_of_value, "\r\n", 2) == 0) {

            // Check for END\r\n after the value's \r\n
            if (req_data->buffer.data.len >= header_data_offset + value_len + 7 &&
                memcmp(end_of_value + 2, "END\r\n", 5) == 0) {
              done   = true;
              result = bytes_slice(req_data->buffer.data, header_data_offset, value_len);
              uv_read_stop(stream); // Stop reading, we got the value and END
            }
            // Handle cases where just \r\n exists after value (maybe lenient servers?)
            // Or if we only have value + \r\n but not END yet - continue reading?
            // For now, require END\r\n
          }
          // If not enough data yet for value + \r\nEND\r\n, continue reading (done remains false)
        }
        else {
          log_warn("Failed to parse memcached VALUE header: '%s'", header);
          // E.g. the late error reply of a "noreply" set. The answer to this get is still to come and would be
          // taken for the answer to the next one, so the connection cannot be used anymore.
          done   = true;
          broken = true;
          uv_read_stop(stream);
        }
        safe_free(header);
      }
      else {
        // Failed to allocate header copy - treat as error
        log_error("Error: Failed to allocate memory for header parsing");
        done   = true;
        broken = true;
        uv_read_stop(stream);
      }
    }
    // If no END and no valid VALUE header found yet, continue reading (done remains false)
  }

  if (done) {
    // Give the connection back before the callback, which may start new operations
    if (broken)
      mc_drop_connection(connection);
    else
      mc_release_connection(connection);

    // result points into the buffer of req_data, so free it last
    req_data->cb(req_data->data, (char*) result.data, result.len);
    req_get_free(req_data);
  }
}

/**
 * Ends a GET whose connection failed: drops the connection and reports NULL.
 *
 * @param req_data the request, freed here
 */
static void mc_get_failed(mc_get_req_t* req_data) {
  memcache_cb cb      = req_data->cb;
  void*       cb_data = req_data->data;
  mc_drop_connection(req_data->connection);
  req_get_free(req_data);
  cb(cb_data, NULL, 0);
}

static void on_get_write(uv_write_t* req, int status) {
  mc_get_req_t* req_data   = (mc_get_req_t*) req->data;
  mc_conn_t*    connection = req_data->connection;
  req_data->write_req      = NULL;
  safe_free(req); // Free the write request struct itself

  if (status != 0) {
    if (status != UV_ECANCELED) log_error("Error writing GET request to memcached: %s", uv_strerror(status));
    mc_get_failed(req_data);
    return;
  }

  int r = uv_read_start((uv_stream_t*) &connection->tcp, on_alloc, on_get_read);
  if (r != 0) {
    log_error("Error starting read after GET request: %s", uv_strerror(r));
    mc_get_failed(req_data);
  }
}

// Get value from memcached
int memcache_get(mc_t* client, char* key, size_t keylen, void* data, memcache_cb cb) {
  // Every `return -1` below must leave `cb` uncalled: the caller handles the failure (see cache.h).
  if (!client || !key || keylen == 0 || !cb) return -1;

  mc_conn_t* connection = mc_get_connection(client);
  if (!connection) {
    // No connections available, queue the operation
    mc_queued_op_t* op = (mc_queued_op_t*) safe_calloc(1, sizeof(mc_queued_op_t));
    if (!op) {
      return -1;
    }

    // Initialize the operation
    op->type       = QUEUE_OP_GET;
    op->op.get.key = strndup(key, keylen);
    if (!op->op.get.key) {
      safe_free(op);
      return -1;
    }
    op->op.get.keylen = keylen;
    op->op.get.data   = data;
    op->op.get.cb     = cb;

    // Try to add to queue
    int result = mc_queue_operation(client, op);
    if (result != 0) {
      // Queue is full or other error, clean up and fail
      safe_free(op->op.get.key);
      safe_free(op);
      return -1;
    }

    return 0;
  }

  // Rest of the function remains unchanged - existing implementation for when a connection is available
  mc_get_req_t* req_data = (mc_get_req_t*) safe_calloc(1, sizeof(mc_get_req_t));
  if (!req_data) {
    mc_release_connection(connection);
    return -1;
  }

  req_data->client     = client;
  req_data->data       = data;
  req_data->cb         = cb;
  req_data->connection = connection;
  req_data->key        = strndup(key, keylen);
  if (!req_data->key) { // Check allocation success for key dup
    safe_free(req_data);
    mc_release_connection(connection);
    return -1;
  }
  req_data->keylen      = keylen;
  req_data->type        = REQ_GET;
  req_data->msg[0].base = "get ";
  req_data->msg[0].len  = 4;
  req_data->msg[1].base = req_data->key;
  req_data->msg[1].len  = req_data->keylen;
  req_data->msg[2].base = "\r\n";
  req_data->msg[2].len  = 2;
  req_data->write_req   = NULL; // Initialize to NULL

  uv_write_t* req = (uv_write_t*) safe_calloc(1, sizeof(uv_write_t));
  if (!req) {
    req_get_free(req_data); // Frees key
    mc_release_connection(connection);
    return -1;
  }
  req_data->write_req = req; // Store pointer to write request

  req->data        = req_data;
  connection->data = req_data;

  int r = uv_write(req, (uv_stream_t*) &connection->tcp, req_data->msg, 3, on_get_write);
  if (r != 0) {
    log_error("Error uv_write in memcache_get: %s", uv_strerror(r));
    req_get_free(req_data); // also frees req
    mc_drop_connection(connection);
    return -1;
  }

  return 0;
}

// Helper function to release a connection back to the pool
static void mc_release_connection(mc_conn_t* connection) {
  if (!connection || !connection->client) {
    log_error("Error: mc_release_connection called with invalid connection/client");
    return;
  }
  mc_t* client = connection->client;

  // Only release if it was actually in use
  if (connection->in_use) {
    connection->in_use = false;
    client->available++;

    // Clear associated request data as it's being handled by the caller
    connection->data = NULL;

    // If there are queued operations, try to process one now
    if (client->queue_head) {
      mc_process_queue(client);
    }
  }
  else {
    log_debug_full("mc_release_connection called on connection 0x%lx already released or never used?", (uint64_t) (uintptr_t) connection);
    // Still clear data just in case
    connection->data = NULL;
  }
}
// --- END NEW FUNCTION ---
