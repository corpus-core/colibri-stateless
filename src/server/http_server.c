/*
 * Copyright 2025 corpus.core
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#include "llhttp.h"
#include "logger.h"
#include "server.h"
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#ifdef _WIN32
#include "../util/win_compat.h"
#endif

static http_handler* handlers = NULL;
static int           handlers_count;

// Security limits for DoS protection
#define MAX_BODY_SIZE          (10 * 1024 * 1024) // 10MB for JSON-RPC
#define MAX_HEADERS_SIZE       (64 * 1024)        // 64KB for all headers combined
#define MAX_SINGLE_HEADER_SIZE (8 * 1024)         // 8KB per individual header value

// Function prototypes
static void  on_close(uv_handle_t* handle);
static void  on_write_complete(uv_write_t* req, int status);
static int   on_url(llhttp_t* parser, const char* at, size_t length);
static int   on_method(llhttp_t* parser, const char* at, size_t length);
static int   on_header_field(llhttp_t* parser, const char* at, size_t length);
static int   on_header_value(llhttp_t* parser, const char* at, size_t length);
static int   on_headers_complete(llhttp_t* parser);
static int   on_body(llhttp_t* parser, const char* at, size_t length);
static int   on_message_complete(llhttp_t* parser);
static void  alloc_buffer(uv_handle_t* handle, size_t suggested_size, uv_buf_t* buf);
static void  on_read(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf);
static char* status_text(int status);

static void free_write_payload(client_t* client) {
  if (!client) return;
  safe_free(client->write_header.data);
  safe_free(client->write_extra.data);
  safe_free(client->write_body.data);
  client->write_header = NULL_BYTES;
  client->write_extra  = NULL_BYTES;
  client->write_body   = NULL_BYTES;
}

/**
 * Releases a `client_t` and the request buffers it owns.
 *
 * The TCP handle must already be closed. `client` must not be used afterwards.
 *
 * @param client connection state to free; ignored when NULL
 */
static void client_free(client_t* client) {
  if (!client) return;

  safe_free(client->request.path);
  safe_free(client->request.content_type);
  safe_free(client->request.accept);
  safe_free(client->request.payload);
#ifdef HTTP_SERVER_GEO
  safe_free(client->request.geo_city);
  safe_free(client->request.geo_country);
  safe_free(client->request.geo_latitude);
  safe_free(client->request.geo_longitude);
#endif
  safe_free(client->b3_trace_id);
  safe_free(client->b3_span_id);
  safe_free(client->b3_parent_span_id);
  free_write_payload(client);
  // The handle is embedded in `client`. Drop the back-pointer before the free so a
  // close callback that still runs cannot observe a half-freed struct.
  client->handle.data = NULL;
  client->magic       = 0;
  safe_free(client);
}

/**
 * Drops one request from the in-flight counter.
 *
 * The counter is only raised when a request reaches `on_message_complete`, and it is
 * lowered exactly once: either here when the response is produced, or when the peer
 * disconnects while the handler is still running.
 */
static void release_open_request(void) {
  if (http_server.stats.open_requests > 0)
    http_server.stats.open_requests--;
}

// Centralized function to close a client connection safely
static void close_client_connection(client_t* client) {
  if (client == NULL) {
    return;
  }

  // Check if uv_close has already been called on this handle
  if (uv_is_closing((uv_handle_t*) &client->handle)) {
    // If it's already closing but our flag isn't set, set it for consistency.
    if (!client->being_closed) client->being_closed = true;
    return;
  }

  // Mark that we are initiating the close sequence now from application logic
  client->being_closed = true;

  // Optional: Log if we are closing an inactive handle, though uv_close handles it gracefully.
  // if (!uv_is_active((uv_handle_t*)&client->handle)) {
  //   fprintf(stderr, "Debug: Closing an inactive client handle %p via close_client_connection\n", (void*)client);
  // }

  if (client->handle.data)
    uv_close((uv_handle_t*) &client->handle, on_close);
}

static void reset_client_request_data(client_t* client) {
  safe_free(client->request.path);
  client->request.path = NULL;
  safe_free(client->request.content_type);
  client->request.content_type = NULL;
  safe_free(client->request.accept);
  client->request.accept = NULL;
  safe_free(client->request.payload);
  client->request.payload     = NULL;
  client->request.payload_len = 0;
  // client->request.method is an enum, gets overwritten by parser.
  memset(client->current_header, 0, sizeof(client->current_header));

  // Reset security tracking counters
  client->headers_size_received    = 0;
  client->body_size_received       = 0;
  client->message_complete_reached = false; // Reset for keep-alive
}

void c4_register_http_handler(http_handler handler) {
  handlers                   = (http_handler*) safe_realloc(handlers, (handlers_count + 1) * sizeof(http_handler));
  handlers[handlers_count++] = handler;
}

static void on_close(uv_handle_t* handle) {
  client_t* client = (client_t*) handle->data;
  if (!client) return;

  // Verify this is actually a client_t struct using magic number
  // This prevents accidentally freeing memcache or other handles
  if (client->magic != C4_CLIENT_MAGIC) {
    log_error("on_close called with invalid client (magic: 0x%dx, expected: 0x%dx) - skipping cleanup",
              (uint32_t) client->magic, (uint32_t) C4_CLIENT_MAGIC);
    return;
  }

  // A handler still reads this struct (request path, payload, or the client pointer
  // itself). Keep it until that handler reaches c4_http_respond.
  if (client->phase == C4_CLIENT_IN_FLIGHT) {
    release_open_request();
    client->being_closed = true;
    client->phase        = C4_CLIENT_ABANDONED;
    log_warn("client 0x%lx disconnected during %s after %l ms; response will be discarded",
             (uint64_t) (uintptr_t) client,
             client->request.path ? client->request.path : "",
             (uint64_t) (client->request_start_ms ? current_ms() - client->request_start_ms : 0));
    return;
  }

  client_free(client);
}

// Public wrapper for on_close callback (for use in server_control.c)
void c4_http_server_on_close_callback(uv_handle_t* handle) {
  on_close(handle);
}

/**
 * Rejects a new HTTP message unless the connection is idle.
 *
 * One connection has a single response slot. A second message that arrives while a
 * handler is running, or while its response is still being written, would overwrite
 * `request.path` and `request.payload` out from under that handler.
 *
 * @param parser parser bound to the `client_t`
 * @return 0 when the message may be parsed, -1 to fail the parse and close the connection
 */
static int on_message_begin(llhttp_t* parser) {
  client_t* client = (client_t*) parser->data;
  if (!client || client->phase != C4_CLIENT_IDLE) return -1;
  client->phase = C4_CLIENT_RECEIVING;
  return 0;
}

static int on_url(llhttp_t* parser, const char* at, size_t length) {
  client_t* client     = (client_t*) parser->data;
  client->request.path = strndup(at, length);
  return 0;
}

static int on_method(llhttp_t* parser, const char* at, size_t length) {
  client_t* client = (client_t*) parser->data;
  // Default minimal trace level per request unless overridden by header
  client->trace_level = TRACE_LEVEL_MIN;
  if (strncasecmp(at, "GET", length) == 0)
    client->request.method = C4_DATA_METHOD_GET;
  else if (strncasecmp(at, "POST", length) == 0)
    client->request.method = C4_DATA_METHOD_POST;
  else if (strncasecmp(at, "PUT", length) == 0)
    client->request.method = C4_DATA_METHOD_PUT;
  else if (strncasecmp(at, "DELETE", length) == 0)
    client->request.method = C4_DATA_METHOD_DELETE;
  else
    return HPE_INVALID_METHOD;

  return 0;
}

static int on_header_field(llhttp_t* parser, const char* at, size_t length) {
  client_t* client = (client_t*) parser->data;

  // Track total header size for DoS protection
  client->headers_size_received += length;
  if (client->headers_size_received > MAX_HEADERS_SIZE) {
    log_warn(YELLOW("SECURITY:") " Rejected request with oversized headers (%l bytes, max: %d) from client 0x%lx",
             (uint64_t) client->headers_size_received, MAX_HEADERS_SIZE, (uint64_t) (uintptr_t) client);
    return HPE_USER;
  }

  if (length > sizeof(client->current_header) - 1) return HPE_INVALID_HEADER_TOKEN;
  strncpy(client->current_header, at, length);
  client->current_header[length] = '\0';
  return 0;
}

static int on_header_value(llhttp_t* parser, const char* at, size_t length) {
  client_t* client = (client_t*) parser->data;

  // Track total header size and validate individual header value size
  client->headers_size_received += length;
  if (client->headers_size_received > MAX_HEADERS_SIZE) {
    log_warn(YELLOW("SECURITY:") " Rejected request with oversized headers (%l bytes, max: %d) from client 0x%lx",
             (uint64_t) client->headers_size_received, MAX_HEADERS_SIZE, (uint64_t) (uintptr_t) client);
    return HPE_USER;
  }

  // Also reject individual header values that are too large
  if (length > MAX_SINGLE_HEADER_SIZE) {
    log_warn(YELLOW("SECURITY:") " Rejected request with oversized header value (%l bytes, max: %d) from client 0x%lx",
             (uint64_t) length, MAX_SINGLE_HEADER_SIZE, (uint64_t) (uintptr_t) client);
    return HPE_USER;
  }

  if (strcasecmp(client->current_header, "Content-Type") == 0)
    client->request.content_type = strndup(at, length);
  else if (strcasecmp(client->current_header, "Accept") == 0)
    client->request.accept = strndup(at, length);
#ifdef HTTP_SERVER_GEO
  else if (strcasecmp(client->current_header, "Country-Code") == 0)
    client->request.geo_country = strndup(at, length);
  else if (strcasecmp(client->current_header, "City-Name") == 0)
    client->request.geo_city = strndup(at, length);
  else if (strcasecmp(client->current_header, "Latitude") == 0)
    client->request.geo_latitude = strndup(at, length);
  else if (strcasecmp(client->current_header, "Longitude") == 0)
    client->request.geo_longitude = strndup(at, length);
#endif
  else if (strcasecmp(client->current_header, "X-B3-TraceId") == 0) {
    safe_free(client->b3_trace_id);
    client->b3_trace_id = strndup(at, length);
  }
  else if (strcasecmp(client->current_header, "X-B3-SpanId") == 0) {
    safe_free(client->b3_span_id);
    client->b3_span_id = strndup(at, length);
  }
  else if (strcasecmp(client->current_header, "X-B3-ParentSpanId") == 0) {
    safe_free(client->b3_parent_span_id);
    client->b3_parent_span_id = strndup(at, length);
  }
  else if (strcasecmp(client->current_header, "X-B3-Sampled") == 0) {
    if (length > 0 && (at[0] == '1' || at[0] == 't' || at[0] == 'T' || at[0] == 'y' || at[0] == 'Y'))
      client->b3_sampled = 1;
    else if (length > 0 && (at[0] == '0' || at[0] == 'f' || at[0] == 'F' || at[0] == 'n' || at[0] == 'N'))
      client->b3_sampled = 0;
  }
  else if (strcasecmp(client->current_header, "X-C4-Trace-Level") == 0) {
    // Accept: none|min|debug (case-insensitive)
    if (length >= 4 && strncasecmp(at, "none", 4) == 0)
      client->trace_level = TRACE_LEVEL_NONE;
    else if (length >= 3 && strncasecmp(at, "min", 3) == 0)
      client->trace_level = TRACE_LEVEL_MIN;
    else if (length >= 5 && strncasecmp(at, "debug", 5) == 0)
      client->trace_level = TRACE_LEVEL_DEBUG;
  }
  return 0;
}

static int on_headers_complete(llhttp_t* parser) {
  client_t* client = (client_t*) parser->data;

  // Validate Content-Length before receiving body
  // parser->content_length is set by llhttp from the Content-Length header
  if (parser->content_length != ULLONG_MAX && parser->content_length > MAX_BODY_SIZE) {
    log_warn(YELLOW("SECURITY:") " Rejected request with Content-Length %l (max: %d) from client 0x%lx",
             (uint64_t) parser->content_length, MAX_BODY_SIZE, (uint64_t) (uintptr_t) client);
    return -1; // Info callbacks must return -1 for error → llhttp maps to HPE_CB_HEADERS_COMPLETE
  }

  return 0;
}

static int on_body(llhttp_t* parser, const char* at, size_t length) {
  client_t* client = (client_t*) parser->data;

  // Track actual body bytes received for request smuggling protection
  size_t new_total = client->body_size_received + length;

  // Note: parser->content_length is the REMAINING byte count (llhttp decrements
  // it as body data is delivered). llhttp already enforces Content-Length boundaries
  // and will never deliver more body bytes than the original Content-Length header
  // specified, so a redundant smuggling check here is not needed.

  // Safety check: body should not exceed our maximum
  if (new_total > MAX_BODY_SIZE) {
    log_warn(YELLOW("SECURITY:") " Body size %l exceeds maximum %d from client 0x%lx",
             (uint64_t) new_total, MAX_BODY_SIZE, (uint64_t) (uintptr_t) client);
    return HPE_USER;
  }

  client->body_size_received = new_total;
  // llhttp may call on_body multiple times (chunked encoding or segmented reads).
  // Accumulate the full payload so handlers see a complete request body. We over-allocate one
  // extra byte and NUL-terminate the buffer so consumers that treat the payload as a C-string
  // (e.g. `json_parse`, the TEST-only file-mock URL rewriter, various loggers) do not read past
  // the end. `payload_len` still reports the logical body length; the terminator is a guard byte.
  if (length > 0) {
    uint8_t* new_payload = (uint8_t*) safe_malloc(new_total + 1);
    if (client->request.payload && client->request.payload_len > 0) {
      memcpy(new_payload, client->request.payload, client->request.payload_len);
      safe_free(client->request.payload);
    }
    memcpy(new_payload + (new_total - length), at, length);
    new_payload[new_total]      = '\0';
    client->request.payload     = new_payload;
    client->request.payload_len = new_total;
  }
  return 0;
}

static char* method_str(data_request_method_t method) {
  switch (method) {
    case C4_DATA_METHOD_GET:
      return "GET";
    case C4_DATA_METHOD_POST:
      return "POST";
    case C4_DATA_METHOD_PUT:
      return "PUT";
    case C4_DATA_METHOD_DELETE:
      return "DELETE";
    default:
      return "UNKNOWN";
  }
}

static void log_request(client_t* client) {
  // The incoming-request line is only useful during debugging; the completion log
  // (::[ OK ] / ::[ERR ]) already carries method, path and client id for normal runs.
  if (c4_get_log_level() < LOG_DEBUG) return;
  if (strcmp(client->request.path, "/health") == 0) return;            // no healthcheck logging
  if (strcmp(client->request.path, "/healthcheck") == 0) return;       // no healthcheck logging
  if (strcmp(client->request.path, "/metrics") == 0) return;           // no metrics logging
  if (strncmp(client->request.path, "/period_store", 13) == 0) return; // no period_store logging

#ifdef HTTP_SERVER_GEO
  log_info(MAGENTA("::[%s]") "%s" GRAY(" (%s in %s) :: #%lx"),
           method_str(client->request.method),
           c4_req_info(C4_DATA_TYPE_INTERN, client->request.path, bytes(client->request.payload, client->request.payload_len)),
           client->request.geo_city ? client->request.geo_city : "",
           (client->request.geo_country && client->request.geo_city) ? client->request.geo_country : "",
           (uint64_t) (uintptr_t) client);
#else
  log_info(MAGENTA("::[%s]") "%s :: #%lx",
           method_str(client->request.method),
           c4_req_info(0, client->request.path, bytes(client->request.payload, client->request.payload_len)),
           (uint64_t) (uintptr_t) client);
#endif
}

#ifdef HTTP_SERVER_GEO

static void c4_metrics_prune_geo_locations() {
  const uint64_t GEO_EXPIRY_MS = 24 * 60 * 60 * 1000; // 24 hours
  uint64_t       now           = current_ms();
  size_t         new_count     = 0;
  for (size_t i = 0; i < http_server.stats.geo_locations_count; i++) {
    if (now - http_server.stats.geo_locations[i].last_access > GEO_EXPIRY_MS) {
      // clean up the old location
      safe_free(http_server.stats.geo_locations[i].city);
      safe_free(http_server.stats.geo_locations[i].country);
      safe_free(http_server.stats.geo_locations[i].latitude);
      safe_free(http_server.stats.geo_locations[i].longitude);
    }
    else if (new_count != i)
      http_server.stats.geo_locations[new_count++] = http_server.stats.geo_locations[i];
  }
  http_server.stats.geo_locations_count = new_count;
}

static void c4_metrics_update_geo(client_t* client) {
  // Do not track metrics for internal endpoints
  if (strcmp(client->request.path, "/health") == 0) return;
  if (strcmp(client->request.path, "/healthcheck") == 0) return;
  if (strcmp(client->request.path, "/metrics") == 0) return;
  if (strncmp(client->request.path, "/period_store", 13) == 0) return;
  if (client->request.method != C4_DATA_METHOD_POST) return;
  if (!client->request.geo_city || !client->request.geo_country) return;

  const size_t MAX_GEO_LOCATIONS = 1000; // TODO: make this configurable
  uint64_t     now               = current_ms();

  for (size_t i = 0; i < http_server.stats.geo_locations_count; i++) {
    if (strcmp(http_server.stats.geo_locations[i].city, client->request.geo_city) == 0 && strcmp(http_server.stats.geo_locations[i].country, client->request.geo_country) == 0) {
      geo_location_t* loc = &http_server.stats.geo_locations[i];
      loc->count++;
      loc->last_access = now;
      return;
    }
  }

  // nothing found, so we need to add it
  // but first, clean up the old locations
  if (http_server.stats.geo_locations_count >= http_server.stats.geo_locations_capacity)
    c4_metrics_prune_geo_locations();

  if (http_server.stats.geo_locations_count >= http_server.stats.geo_locations_capacity) {
    size_t new_capacity = http_server.stats.geo_locations_capacity == 0 ? 16 : http_server.stats.geo_locations_capacity * 2;
    if (new_capacity > MAX_GEO_LOCATIONS) new_capacity = MAX_GEO_LOCATIONS;

    if (http_server.stats.geo_locations_count >= new_capacity) {
      log_warn("Geo location list is full. Dropping new location: %s, %s", client->request.geo_city, client->request.geo_country);
      return;
    }

    http_server.stats.geo_locations          = safe_realloc(http_server.stats.geo_locations, new_capacity * sizeof(geo_location_t));
    http_server.stats.geo_locations_capacity = new_capacity;
  }

  geo_location_t* loc = &http_server.stats.geo_locations[http_server.stats.geo_locations_count++];
  loc->city           = strdup(client->request.geo_city);
  loc->country        = strdup(client->request.geo_country);
  loc->latitude       = client->request.geo_latitude ? strdup(client->request.geo_latitude) : NULL;
  loc->longitude      = client->request.geo_longitude ? strdup(client->request.geo_longitude) : NULL;
  loc->count          = 1;
  loc->last_access    = now;
}
#endif

static int on_message_complete(llhttp_t* parser) {
  client_t* client                 = (client_t*) parser->data;
  client->message_complete_reached = true; // Mark that message is complete
  client->phase                    = C4_CLIENT_IN_FLIGHT;
  client->request_start_ms         = current_ms();
  log_request(client);
#ifdef HTTP_SERVER_GEO
  c4_metrics_update_geo(client);
#endif
  http_server.stats.open_requests++;
  http_server.stats.last_request_time = current_ms();
  http_server.stats.total_requests++;

  // During graceful shutdown, reject all new requests with 503 Service Unavailable
  if (graceful_shutdown_in_progress) {
    c4_write_error_response(client, 503, "Server is shutting down, please try another server");
    return 0;
  }

  for (int i = 0; i < handlers_count; i++) {
    if (handlers[i](client)) return 0;
  }
  c4_write_error_response(client, 405, "Method not allowed");
  return 0;
}

static void alloc_buffer(uv_handle_t* handle, size_t suggested_size, uv_buf_t* buf) {
  if (suggested_size > 4096) suggested_size = 4096; // we don't expect more than 4096 bytes
  buf->base = (char*) safe_malloc(suggested_size);
  buf->len  = suggested_size;
}

static void on_read(uv_stream_t* stream, ssize_t nread, const uv_buf_t* buf) {
  client_t*   client                 = (client_t*) stream->data;
  bool        should_call_responder  = false; // Renamed from should_close_client to be more specific
  bool        immediate_close_needed = false; // If true, we close without trying to respond further
  int         error_status_code      = 0;
  const char* error_reason           = NULL;
  char        temp_reason_buffer[256]; // For constructing error messages if needed

  if (nread > 0) {
    client->keep_alive_idle = false; // Activity detected, not idle anymore
    llhttp_errno_t err      = llhttp_execute(&(client->parser), buf->base, nread);
    if (err != HPE_OK) {
      // A handler already owns this connection. An error response here would take
      // its write slot (or read the request it is still using). Just close.
      if (client->phase == C4_CLIENT_IN_FLIGHT || client->phase == C4_CLIENT_RESPONDING || client->phase == C4_CLIENT_ABANDONED) {
        log_warn("closing client 0x%lx: HTTP parser error %s while a request is in flight",
                 (uint64_t) (uintptr_t) client, llhttp_errno_name(err));
        immediate_close_needed = true;
      }
      else {
        // Map specific errors to appropriate HTTP status codes FIRST
        // This allows us to override llhttp's default error messages
        if (err == HPE_CB_HEADERS_COMPLETE) {
          // HPE_CB_HEADERS_COMPLETE: Error from on_headers_complete callback (Content-Length validation)
          error_status_code = 413; // Payload Too Large
          error_reason      = "Request payload too large";
        }
        else if (err == HPE_USER) {
          // HPE_USER is returned from our data callbacks (header/body validation)
          if (client->headers_size_received > MAX_HEADERS_SIZE) {
            error_status_code = 431; // Request Header Fields Too Large
            error_reason      = "Request header fields too large";
          }
          else if (client->body_size_received > 0) {
            error_status_code = 413; // Payload Too Large
            error_reason      = "Request payload too large";
          }
          else {
            error_status_code = 400; // Bad Request
            error_reason      = "Invalid request";
          }
        }
        else {
          // For other errors, use llhttp's error message
          error_status_code = 400; // Bad Request for other parsing errors
          error_reason      = llhttp_get_error_reason(&(client->parser));
          if (error_reason == NULL || strlen(error_reason) == 0) {
            // Provide a more generic error if llhttp_get_error_reason is unhelpful
            snprintf(temp_reason_buffer, sizeof(temp_reason_buffer), "HTTP parsing error: %s", llhttp_errno_name(err));
            error_reason = temp_reason_buffer;
          }
        }

        log_error("llhttp error: %s (code: %d) on client 0x%lx", error_reason, (uint32_t) err, (uint64_t) (uintptr_t) client);

        should_call_responder  = true;
        immediate_close_needed = true;
      }
    }
  }
  else if (nread == 0 || nread == UV_EOF) { // Graceful EOF or libuv's EOF signal (-4095)
    if (client->keep_alive_idle) {
      // Client closed an idle keep-alive connection. This is normal.
      //      fprintf(stderr, "DEBUG: Client %p closed idle keep-alive connection (code: %zd).\n", (void*) client, nread);
      immediate_close_needed = true;
      // should_call_responder remains false, no error response needed.
    }
    else {
      // EOF occurred unexpectedly (e.g., mid-request or before parser was reset for keep-alive idle state)
      // Or, if message_complete_reached is false, it implies an incomplete request.
      if (!client->message_complete_reached) { // Check if a message was even completed in this cycle
        // Client disconnected before completing the request - just log it
        // Don't try to send a 400 response, as the client is already gone (EOF received)
        log_info("Client 0x%lx disconnected before completing request", (uint64_t) (uintptr_t) client);
        // should_call_responder remains false - no point responding to a disconnected client
      }
      else {
        // message_complete_reached is true, but keep_alive_idle was false.
        // This could happen if EOF arrives right after on_message_complete but before on_write_complete could set keep_alive_idle.
        // Or client closed a non-keep-alive connection after response was sent.
        // This is normal behavior for non-keep-alive connections.
        // No error response needed if message was already handled.
      }
      immediate_close_needed = true;
    }
  }
  else { // nread < 0 and not UV_EOF (other libuv errors)
    // Same rule as a parser error mid-flight: do not write an error response over
    // a handler that still owns this client. A reset while a proof is running is
    // how a disconnected peer shows up on some stacks.
    if (client->phase == C4_CLIENT_IN_FLIGHT || client->phase == C4_CLIENT_RESPONDING || client->phase == C4_CLIENT_ABANDONED) {
      log_warn("closing client 0x%lx: read error %s while a request is in flight",
               (uint64_t) (uintptr_t) client, uv_strerror(nread));
      immediate_close_needed = true;
    }
    else {
      error_reason = uv_strerror(nread);
      log_error("uv_read error: %s on client 0x%lx", error_reason, (uint64_t) (uintptr_t) client);
      error_status_code      = 500; // Internal Server Error (could be 400 for some client-side disconnects)
      should_call_responder  = true;
      immediate_close_needed = true;
    }
  }

  if (buf && buf->base) { // Ensure buf and buf->base are valid before freeing
    safe_free(buf->base); // Free the buffer allocated in alloc_buffer
  }

  if (should_call_responder && error_status_code != 0 && error_reason != NULL) {
    // Attempt to inform client. c4_http_respond will handle inactive handles.
    c4_http_respond(client, error_status_code, "text/plain", bytes(error_reason, strlen(error_reason)));
    // If c4_http_respond itself initiated a close (e.g. handle inactive, write failed), immediate_close_needed might be redundant
    // but close_client_connection is idempotent.
  }

  if (immediate_close_needed) {
    close_client_connection(client);
  }
  // If !immediate_close_needed, reading continues, or on_message_complete will be called.
}

static char* status_text(int status) {
  switch (status) {
    case 200:
      return "OK";
    case 400:
      return "Bad Request";
    case 401:
      return "Unauthorized";
    case 403:
      return "Forbidden";
    case 404:
      return "Not Found";
    case 413:
      return "Payload Too Large";
    case 431:
      return "Request Header Fields Too Large";
    default:
      return "Internal Server Error";
  }
}

void c4_write_error_response(client_t* client, int status, const char* error) {
  buffer_t buffer = {0};
  if (!error)
    buffer_add_chars(&buffer, "{\"error\":\"Internal error\"}");
  else if (error[0] == '{' && json_parse(error).type == JSON_TYPE_OBJECT)
    buffer_add_chars(&buffer, error);
  else
    bprintf(&buffer, "{\"error\":\"%S\"}", error);
  c4_http_respond(client, status, "application/json", buffer.data);
  buffer_free(&buffer);
  return;
}

void c4_http_respond(client_t* client, int status, char* content_type, bytes_t body) {
  c4_http_respond_ex(client, status, content_type, body, NULL_BYTES);
}

static void http_respond_ex(client_t* client, int status, char* content_type, bytes_t body, bytes_t extra_headers, bool own_body) {
  if (!client) {
    log_error("Attempted to respond to NULL client");
    if (own_body) safe_free(body.data);
    return;
  }

  // The peer is gone and this response is the handler's last use of the struct.
  if (client->phase == C4_CLIENT_ABANDONED) {
    log_warn("discarding response for disconnected client 0x%lx %s (in flight %l ms)",
             (uint64_t) (uintptr_t) client,
             client->request.path ? client->request.path : "",
             (uint64_t) (client->request_start_ms ? current_ms() - client->request_start_ms : 0));
    if (own_body) safe_free(body.data);
    client_free(client);
    return;
  }

  // Count the request done exactly once. A disconnect that wins the race lowers the
  // counter in on_close instead, and then takes the branch above.
  if (client->phase == C4_CLIENT_IN_FLIGHT) {
    release_open_request();
    client->phase = C4_CLIENT_RESPONDING;
  }

  if (client->being_closed) {
    log_warn("Attempted to respond to a client that is already being closed");
    if (own_body) safe_free(body.data);
    return;
  }

  if (!uv_is_active((uv_handle_t*) &client->handle)) {
    log_error("Attempted to write to inactive client handle for client 0x%lx. Closing connection.",
              (uint64_t) (uintptr_t) client);
    if (own_body) safe_free(body.data);
    close_client_connection(client);
    return;
  }

  // A second respond() while uv_write still owns the previous snapshot would
  // either UAF (if we free) or reuse the embedded write_req (UB). Drop it.
  if (client->write_header.data) {
    log_error("Attempted to respond while a write is still in flight for client 0x%lx",
              (uint64_t) (uintptr_t) client);
    if (own_body) safe_free(body.data);
    return;
  }

  uv_buf_t    uvbuf[4]; // [0]=status+fixed headers, [1]=extra headers, [2]=header block terminator, [3]=body
  const char* conn_header_val = llhttp_should_keep_alive(&client->parser) ? "keep-alive" : "close";
  const char* header_fmt      = "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %d\r\nConnection: %s\r\n";

  int header_n = snprintf(NULL, 0, header_fmt, status, status_text(status), content_type, body.len, conn_header_val);
  if (header_n < 0) {
    log_error("Failed to format HTTP response headers for client 0x%lx", (uint64_t) (uintptr_t) client);
    if (own_body) safe_free(body.data);
    close_client_connection(client);
    return;
  }
  client->write_header = bytes((uint8_t*) safe_malloc((size_t) header_n + 1), (uint32_t) header_n);
  snprintf((char*) client->write_header.data, (size_t) header_n + 1, header_fmt,
           status, status_text(status), content_type, body.len, conn_header_val);
  uvbuf[0].base = (char*) client->write_header.data;
  uvbuf[0].len  = client->write_header.len;

  if (extra_headers.len && extra_headers.data) {
    client->write_extra = bytes_dup(extra_headers);
    uvbuf[1].base       = (char*) client->write_extra.data;
    uvbuf[1].len        = client->write_extra.len;
  }
  else {
    uvbuf[1].base = (char*) "";
    uvbuf[1].len  = 0;
  }

  uvbuf[2].base = "\r\n";
  uvbuf[2].len  = 2;

  if (own_body) {
    client->write_body = body;
  }
  else if (body.len && body.data) {
    client->write_body = bytes_dup(body);
  }
  uvbuf[3].base = (char*) client->write_body.data;
  uvbuf[3].len  = client->write_body.len;

  // Set client->being_closed based on the connection header *before* the write attempt.
  // This informs on_write_complete whether to close or reset for keep-alive.
  if (strcmp(conn_header_val, "close") == 0) {
    client->being_closed = true;
  }
  // If it's "keep-alive", client->being_closed remains false (its initial state or from a previous keep-alive cycle),
  // unless an error has already set it to true.

  // Set up a write callback to safely close the handle after writing or reset for keep-alive
  uv_write_t* write_req = &client->write_req;
  write_req->data       = client; // Ensure client is associated with write_req for on_write_complete

  int result = uv_write(write_req, (uv_stream_t*) &client->handle, uvbuf, 4, on_write_complete);

  if (result < 0) {
    log_error("Failed to write HTTP response for client 0x%lx: %s",
              (uint64_t) (uintptr_t) client, uv_strerror(result));
    free_write_payload(client);
    close_client_connection(client);
    // on_write_complete will not be called, so we must close here.
  }
  // If write succeeds, on_write_complete will handle either closing or resetting for keep-alive.
}

void c4_http_respond_ex(client_t* client, int status, char* content_type, bytes_t body, bytes_t extra_headers) {
  http_respond_ex(client, status, content_type, body, extra_headers, false);
}

void c4_http_respond_take(client_t* client, int status, char* content_type, bytes_t body, bytes_t extra_headers) {
  http_respond_ex(client, status, content_type, body, extra_headers, true);
}

// Callback for when a write completes - close the handle safely or reset for keep-alive
static void on_write_complete(uv_write_t* req, int status) {
  client_t* client = (client_t*) req->data;

  if (!client) {
    log_error("client_t is NULL in on_write_complete");
    if (req->handle) {
      uv_close((uv_handle_t*) req->handle, NULL);
    }
    return;
  }

  free_write_payload(client);

  if (status < 0) {
    log_error("Write completed with error for client 0x%lx: %s",
              (uint64_t) (uintptr_t) client, uv_strerror(status));
    // Ensure `being_closed" is true if a write error occurs, so it's closed below.
    client->being_closed = true;
  }

  // If client->being_closed is true (set by c4_http_respond for Connection:close, or due to write error),
  // or if status itself is an error, then close.
  if (client->being_closed) {
    close_client_connection(client);
  }
  else {
    // Keep-alive path: Reset client state for the next request
    reset_client_request_data(client);
    llhttp_reset(&client->parser); // Reset parser for the next request on this connection
    client->phase            = C4_CLIENT_IDLE;
    client->request_start_ms = 0;
    client->keep_alive_idle  = true; // Now connection is idle, awaiting next keep-alive request
    // The uv_read_start is presumably still active from c4_on_new_connection.
  }
}

void c4_on_new_connection(uv_stream_t* server, int status) {
  if (status < 0) {
    log_error("New connection error %s", uv_strerror(status));
    // No client object created yet to close.
    return;
  }
  uv_loop_t* loop   = server->loop;
  client_t*  client = (client_t*) safe_calloc(1, sizeof(client_t));
  client->magic     = C4_CLIENT_MAGIC; // Set magic number for validation
  uv_tcp_init(loop, &client->handle);
  client->handle.data              = client;
  client->phase                    = C4_CLIENT_IDLE;
  client->being_closed             = false;
  client->message_complete_reached = false;
  client->keep_alive_idle          = false; // Initial state for new connections

  llhttp_settings_init(&client->settings);
  client->settings.on_message_begin    = on_message_begin;
  client->settings.on_url              = on_url;
  client->settings.on_method           = on_method;
  client->settings.on_header_field     = on_header_field;
  client->settings.on_header_value     = on_header_value;
  client->settings.on_headers_complete = on_headers_complete;
  client->settings.on_body             = on_body;
  client->settings.on_message_complete = on_message_complete;

  llhttp_init(&client->parser, HTTP_REQUEST, &client->settings);
  client->parser.data = client;
  int err             = uv_accept(server, (uv_stream_t*) &client->handle);
  if (err == 0) {
    err = uv_read_start((uv_stream_t*) &client->handle, alloc_buffer, on_read);
  }

  if (err < 0) {
    const char* reason = uv_strerror(err);
    log_error("uv_accept/uv_read_start error for new client 0x%lx: %s", (uint64_t) (uintptr_t) client, reason);
    c4_write_error_response(client, 500, reason);
    // Attempt to send an error response. c4_http_respond will handle inactive/problematic handles.
    // Ensure closure, as c4_http_respond might return if handle is inactive without calling on_write_complete.
    close_client_connection(client);
  }
}
