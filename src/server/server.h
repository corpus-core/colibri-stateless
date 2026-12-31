/*
 * Copyright 2025 corpus.core
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#ifndef C4_SERVER_H
#define C4_SERVER_H
#include "configure.h"
#include "prover.h"
#include "tracing.h"
#include <curl/curl.h>
#include <llhttp.h>
#include <stdlib.h>
#include <uv.h>
typedef struct {
  char*                 path;
  data_request_method_t method;
  char*                 content_type;
  char*                 accept;
#ifdef HTTP_SERVER_GEO
  char* geo_city;
  char* geo_country;
  char* geo_latitude;
  char* geo_longitude;
#endif
  uint8_t* payload;
  size_t   payload_len;
} http_request_t;

typedef struct {
  char*    city;
  char*    country;
  char*    latitude;
  char*    longitude;
  uint64_t count;
  uint64_t last_access;
} geo_location_t;

typedef struct {
  uint64_t total_requests;
  uint64_t total_errors;
  uint64_t last_sync_event;
  uint64_t last_request_time;
  uint64_t open_requests;
  // Event-loop health metrics
  uint64_t loop_idle_ns_total; // cumulative idle time (requires UV_METRICS_IDLE_TIME)
  double   loop_idle_ratio;    // idle ratio over last sampling window (0..1)
  uint64_t loop_lag_ns_last;   // last measured loop lag (ns)
  uint64_t loop_lag_ns_max;    // max observed loop lag since start (ns)
  // Beacon watcher event counters (TEST and runtime diagnostics)
  uint64_t beacon_events_total;
  uint64_t beacon_events_head;
  uint64_t beacon_events_finalized;
  // Period store sync metrics/state (for Prometheus export)
  uint64_t period_sync_last_slot;              // last slot persisted
  uint64_t period_sync_last_slot_ts;           // timestamp (ms) of last persisted slot (unix ms)
  uint64_t period_sync_lag_slots;              // latest_known_slot - last_persisted_slot
  uint64_t period_sync_queue_depth;            // queued write tasks
  uint64_t period_sync_written_slots_total;    // direct writes from new_head
  uint64_t period_sync_backfilled_slots_total; // writes from backfill
  uint64_t period_sync_errors_total;           // fs or processing errors
  uint64_t period_sync_retries_total;          // backfill retry-ish scheduling counter
#ifdef HTTP_SERVER_GEO
  geo_location_t* geo_locations;
  size_t          geo_locations_count;
  size_t          geo_locations_capacity;
#endif
} server_stats_t;

// Trace levels for request-scoped tracing
typedef enum {
  TRACE_LEVEL_MIN   = 0, // default minimal
  TRACE_LEVEL_DEBUG = 1, // verbose
  TRACE_LEVEL_NONE  = 2  // disabled
} trace_level_t;

#define STR_BYTES(msg) bytes(msg, strlen(msg) - 1)
// Global cURL connection pool configuration and runtime statistics
typedef struct {
  int   http2_enabled;         // enable HTTP/2 if available (1/0)
  int   pool_max_host;         // CURLMOPT_MAX_HOST_CONNECTIONS
  int   pool_max_total;        // CURLMOPT_MAX_TOTAL_CONNECTIONS
  int   pool_maxconnects;      // CURLMOPT_MAXCONNECTS
  int   upkeep_interval_ms;    // CURLOPT_UPKEEP_INTERVAL_MS for easy handles
  int   tcp_keepalive_enabled; // CURLOPT_TCP_KEEPALIVE (1/0)
  int   tcp_keepidle_s;        // CURLOPT_TCP_KEEPIDLE
  int   tcp_keepintvl_s;       // CURLOPT_TCP_KEEPINTVL
  int   tls_insecure;          // disable TLS cert/host verification (0/1, default 0)
  char* ca_file;               // optional CA bundle (CURLOPT_CAINFO), empty = system default
  char* ca_path;               // optional CA directory (CURLOPT_CAPATH), empty = system default
  // Counters
  uint64_t total_requests;           // all transfers via libcurl
  uint64_t total_connects;           // sum of CURLINFO_NUM_CONNECTS
  uint64_t reused_connections_total; // number of reused connections
  uint64_t http2_requests_total;     // transfers over HTTP/2
  uint64_t http1_requests_total;     // transfers over HTTP/1.x
  uint64_t tls_handshakes_total;     // heuristic: !reused && appconnect_time>0
  // Running averages (EWMA)
  double avg_connect_time_ms;    // avg TCP connect time
  double avg_appconnect_time_ms; // avg TLS handshake time
} curl_stats_t;

typedef struct {
  uint32_t       prover_flags;
  char*          host; // Host/IP to bind to (default: 127.0.0.1 for security)
  char*          memcached_host;
  int            memcached_port;
  int            memcached_pool;
  int            prover_cache_mb; // max size of the global prover cache in MB
  int            port;
  int            loglevel;
  int            req_timeout;
  uint64_t       chain_id;
  char*          rpc_nodes;
  char*          prover_nodes;
  char*          v2_prover; // base URL of a legacy 2.x prover to forward proof requests for clients with version < 3.0.0 (empty = disabled)
  char*          beacon_nodes;
  char*          checkpointz_nodes;
  bytes32_t      witness_key;
  server_stats_t stats;
  // Preconf storage configuration

  // Web UI configuration
  int web_ui_enabled; // 0=disabled, 1=enabled (default: 0 for security)

  // Heuristic load-balancing configuration (ENV-driven)
  int max_concurrency_default;    // default per-server concurrency limit
  int max_concurrency_cap;        // absolute cap for dynamic concurrency
  int latency_target_ms;          // target latency for AIMD increase
  int conc_cooldown_ms;           // cooldown for concurrency adjustments
  int overflow_slots;             // allowed overflow slots when saturated
  int saturation_wait_ms;         // short wait before overflow on saturation
  int method_stats_half_life_sec; // half-life for method statistics EWMA
  int block_availability_window;  // optional bitmap window size
  int block_availability_ttl_sec; // TTL for block availability learning
  int rpc_head_poll_interval_ms;  // interval for eth_blockNumber polling
  int rpc_head_poll_enabled;      // enable/disable head polling
  // Latency bias configuration
  int latency_bias_power_x100;         // exponent*100 for latency bias (e.g. 200 => 2.0)
  int latency_backpressure_power_x100; // exponent*100 for backpressure penalty (e.g. 200 => 2.0)
  int latency_bias_offset_ms;          // offset added to latency for stability

#ifdef TEST
  // Test recording mode: if set, all responses are written to TESTDATA_DIR/server/<test_dir>/
  char* test_dir;
#endif
  // Request dispatch throttling
  int max_parallel_requests; // max requests dispatched per batch (0 = unlimited)

  // Global cURL pool configuration and metrics
  curl_stats_t curl;
  // Tracing configuration
  int   tracing_enabled;        // 0/1
  char* tracing_url;            // Zipkin v2 endpoint
  char* tracing_service_name;   // service name
  int   tracing_sample_percent; // 0..100

  /** If 1, `/proof` may accept client `rpc` / `beacon` JSON arrays (proxy mode). */
  int proxy_enabled;
  /** Comma-separated domain patterns allowed for proxy URLs (e.g. `*.alchemy.com,infura.io`). */
  char* proxy_allowed_domains;
} http_server_t;

// Method support tracking for RPC methods
typedef struct method_support {
  char*                  method_name;
  bool                   is_supported;
  struct method_support* next;
} method_support_t;

// Server health tracking structure
typedef struct {
  uint64_t          total_requests;
  uint64_t          successful_requests;
  uint64_t          total_response_time; // in milliseconds
  uint64_t          last_used;           // timestamp
  uint64_t          consecutive_failures;
  uint64_t          marked_unhealthy_at; // timestamp when marked unhealthy
  bool              is_healthy;          // false if too many consecutive failures
  bool              recovery_allowed;    // true if recovery attempt is allowed
  double            weight;              // calculated weight for load balancing
  method_support_t* unsupported_methods; // linked list of unsupported RPC methods
  // Dynamic capacity and latency tracking
  uint32_t inflight;            // current concurrent requests
  uint32_t max_concurrency;     // dynamic concurrency limit
  uint32_t min_concurrency;     // minimum concurrency (>=1)
  double   ewma_latency_ms;     // smoothed response latency
  uint64_t last_adjust_ms;      // last AIMD adjustment time
  bool     rate_limited_recent; // rate limit seen recently
  uint64_t rate_limited_at_ms;  // timestamp of last 429/limit
  // Head polling (RPC): latest observed head and staleness
  uint64_t latest_block;      // last known head block number
  uint64_t head_last_seen_ms; // timestamp when head was last observed
  // Per-method statistics (linked list)
  struct method_stats* method_stats;
  // Archive status: node has limited transaction history (e.g. Geth --history.transactions)
  bool pruned;
} server_health_t;

/**
 * @brief Per-method statistics entry maintained per server.
 *
 * Tracks smoothed latency and success/not-found rates for a specific method.
 */
typedef struct method_stats {
  char*                name;                // method name key
  double               ewma_latency_ms;     // smoothed latency for this method
  double               success_ewma;        // success ratio EWMA
  double               not_found_ewma;      // not-found ratio EWMA
  double               null_result_ewma;    // JSON-RPC null result rate EWMA (-1.0 = no data)
  bool                 rate_limited_recent; // method recently rate limited
  uint64_t             last_update_ms;      // last stats update timestamp
  struct method_stats* next;                // next entry in list
} method_stats_t;

typedef uint32_t beacon_client_type_t;

// Generic structure for mapping client names to their type values (defined by the chain handler)
typedef struct {
  const char*          config_name;  // "NIMBUS", "GETH", etc. for URL suffixes
  const char*          display_name; // "Nimbus", "Geth", etc. for logs
  beacon_client_type_t value;        // The actual bitmask value
} client_type_mapping_t;

// Bitmask-based beacon client types for feature detection
#define BEACON_CLIENT_UNKNOWN      0x00000000 // No specific client requirement
#define BEACON_CLIENT_EVENT_SERVER 0x01000000 // defines the first or server detecting the events

#define MAX_SERVERS 32
typedef struct {
  char**                urls;
  size_t                count;
  server_health_t*      health_stats; // health tracking per server
  beacon_client_type_t* client_types; // client type per server (for beacon API only)
  uint32_t              next_index;   // for round-robin fallback
} server_list_t;

extern http_server_t         http_server;
extern volatile sig_atomic_t graceful_shutdown_in_progress;
// Magic number to identify valid HTTP client structs (0xC4C11E47 = "C4 CLIENT")
#define C4_CLIENT_MAGIC 0xC4C11E47

/**
 * Lifetime of one accepted HTTP connection.
 *
 * `C4_CLIENT_ABANDONED` means the peer closed the socket while a handler is still
 * running. The struct and the parsed request stay allocated until that handler
 * reaches `c4_http_respond`, which discards the response and frees the struct.
 * A second request on the same connection is rejected until the phase is back at
 * `C4_CLIENT_IDLE` (the write of the previous response has finished).
 */
typedef enum {
  C4_CLIENT_IDLE = 0,   // no request in progress; a new message may start
  C4_CLIENT_RECEIVING,  // parsing a request that has not completed yet
  C4_CLIENT_IN_FLIGHT,  // handler is running; `open_requests` counts this request
  C4_CLIENT_RESPONDING, // response is queued or was dropped because the socket is closing
  C4_CLIENT_ABANDONED,  // socket is gone; waiting for the handler to finish
} c4_client_phase_t;

typedef struct {
  uint32_t          magic; // Magic number to identify valid client structs
  uv_tcp_t          handle;
  llhttp_t          parser;
  llhttp_settings_t settings;
  http_request_t    request;
  uv_write_t        write_req;
  // Heap snapshots for the in-flight uv_write. libuv does not copy buffer
  // contents; these stay valid until on_write_complete / on_close.
  bytes_t           write_header;
  bytes_t           write_extra;
  bytes_t           write_body;
  char              current_header[128];
  c4_client_phase_t phase;                    // see `c4_client_phase_t`
  bool              being_closed;             // Flag to track if this client is being closed
  bool              message_complete_reached; // True if on_message_complete was called for the current request
  bool              keep_alive_idle;          // True if the connection is idle in keep-alive mode, awaiting next request
  size_t            headers_size_received;    // Total size of headers received (for DoS protection)
  size_t            body_size_received;       // Actual body bytes received (for request smuggling protection)
  uint64_t          request_start_ms;         // `current_ms()` when the active request finished parsing; 0 if none
  // Incoming b3 context (optional)
  char* b3_trace_id;
  char* b3_span_id;
  char* b3_parent_span_id;
  int   b3_sampled; // -1 unknown, 0 false, 1 true
  // Tracing level (default: minimal)
  int trace_level; // trace_level_t
} client_t;

/**
 * HTTP route handler: return `true` if the handler consumed the request.
 *
 * @param client parsed request and connection state
 * @return `true` if handled (response may be async), `false` to try the next registered handler
 */
typedef bool (*http_handler)(client_t*);

typedef struct request_t request_t;
typedef void (*http_client_cb)(request_t*);
typedef void (*http_request_cb)(client_t*, void* data, data_request_t*);
typedef void (*handle_stored_data_cb)(void* u_ptr, uint64_t period, bytes_t data, const char* error);
typedef struct {
  char*              url;
  data_request_t*    req;
  CURL*              curl; // list of pending handles
  buffer_t           buffer;
  buffer_t           post_body; // rewritten JSON-RPC body (Nethermind access list); empty = use req->payload
  request_t*         parent;    // pointer to parent request_t
  struct curl_slist* headers;   // Store the headers list to free it later
  uint64_t           start_time;
  uint64_t           end_time;
  bool               success;
  bool               cached;
  trace_span_t*      attempt_span; // tracing span for this single HTTP attempt
  // Tracing for cache/pending waits
  trace_span_t* cache_span;
  uint64_t      cache_start_ms;
  trace_span_t* wait_span;
  uint64_t      wait_start_ms;
} single_request_t;

typedef struct request_t {
  client_t*         client; // client request
  void*             ctx;    // prover
  single_request_t* requests;
  size_t            request_count; // count of handles
  size_t            batch_started; // how many requests have been dispatched so far (for throttled dispatch)
  uint64_t          start_time;
  http_client_cb    cb;          // callback function to call when all requests are done
  void*             parent_ctx;  // pointer to parent context or parent caller
  http_request_cb   parent_cb;   // callback function to call when the ctx (mostly prover) has a result
  trace_span_t*     trace_root;  // root tracing span for the overall proof request
  uint32_t          prover_step; // counts c4_prover_execute invocations for this request
  /** Per-request backend lists when client sends `rpc` / `beacon` in proxy mode (owned). */
  server_list_t* proxy_rpc_servers;
  server_list_t* proxy_beacon_servers;
  /** Optional `Cache-Control` header value emitted on a successful direct response (owned, may be NULL). */
  char* cache_control;
  /** Set to `true` after the response-validator worker has been considered for
   *  the current batch of HTTP responses. Reset in `c4_start_curl_requests` and
   *  in the retry branch of `c4_check_retry_request` once new responses are
   *  being requested. Prevents re-queuing the worker on recursive
   *  `c4_prover_handle_request` calls (worker completion, `UV_WORKER_REQUIRED`
   *  self-dispatch) when some validators intentionally left `validated == false`
   *  (e.g. a JSON-RPC error that the request helper will retry). */
  bool response_validate_ran;
} request_t;

typedef enum {
  STORE_TYPE_BLOCK_ROOTS  = 1,
  STORE_TYPE_BLOCK_ROOT   = 2,
  STORE_TYPE_BLOCK_HEADER = 3,
  STORE_TYPE_LCU          = 4,
} store_type_t;

typedef enum {
  C4_RESPONSE_SUCCESS                    = 0, // Request was successful
  C4_RESPONSE_ERROR_RETRY                = 1, // Error occurred, but retry may fix it
  C4_RESPONSE_ERROR_USER                 = 2, // User error, retry does not make sense
  C4_RESPONSE_ERROR_METHOD_NOT_SUPPORTED = 3  // Method not supported by this server, exclude for this method
} c4_response_type_t;

/**
 * Runs the prover state machine for an in-flight HTTP request (may schedule libcurl or worker thread).
 *
 * @param req active request wrapping `prover_ctx_t` and outbound HTTP attempts
 */
void c4_prover_handle_request(request_t* req);

/**
 * Dispatches pending `data_request_t` entries from `state` through the libcurl multi interface.
 *
 * @param req parent request tracking completion
 * @param state prover/verifier state with linked pending requests
 */
void c4_start_curl_requests(request_t* req, c4_state_t* state);

/**
 * Returns whether failed outbound attempts should be retried with another backend.
 *
 * @param req request whose attempts and error classification are inspected
 * @return `true` if a retry should be attempted
 */
bool c4_check_retry_request(request_t* req);

/**
 * Initializes the libcurl multi handle and periodic upkeep timer on the libuv loop.
 *
 * @param timer libuv timer handle used for curl socket polling
 */
void c4_init_curl(uv_timer_t* timer);

/** Tears down libcurl multi state (call on server shutdown). */
void c4_cleanup_curl();

/** Stops reopening memcached connections. Called before the server drains the event loop. */
void c4_stop_memcached_reconnect(void);

/**
 * Effective TLS options applied by `c4_curl_configure_ssl`.
 */
typedef struct {
  long        verify_peer; // CURLOPT_SSL_VERIFYPEER (1 = verify)
  long        verify_host; // CURLOPT_SSL_VERIFYHOST (2 = hostname must match)
  long        ssl_version; // CURLOPT_SSLVERSION
  const char* ca_file;     // CURLOPT_CAINFO, or NULL for system default
  const char* ca_path;     // CURLOPT_CAPATH, or NULL for system default
} c4_curl_ssl_options_t;

/**
 * Resolve the TLS options that `c4_curl_configure_ssl` will apply from `http_server.curl`.
 *
 * @param out filled with the effective libcurl TLS options
 */
void c4_curl_ssl_options(c4_curl_ssl_options_t* out);

/**
 * Apply TLS settings from `http_server.curl` to a libcurl easy handle.
 *
 * Default: certificate and hostname verification enabled, TLS 1.2 minimum.
 * Set `http_server.curl.tls_insecure` to disable verification (lab/self-signed only).
 * All outbound server curl handles must use this helper so TLS policy cannot drift.
 *
 * @param easy libcurl easy handle
 */
void c4_curl_configure_ssl(CURL* easy);

/**
 * libuv connection callback: accepts a TCP client and starts llhttp parsing.
 *
 * @param server listening stream handle
 * @param status libuv accept status (`0` on success)
 */
void c4_on_new_connection(uv_stream_t* server, int status);

/**
 * Sends an HTTP response with a copied body (see `c4_http_respond_ex` with no extra headers).
 *
 * If the peer already disconnected, the response is discarded and `client` is freed.
 * The caller must not use `client` after this returns.
 *
 * @param client connected client
 * @param status HTTP status code
 * @param content_type `Content-Type` header value
 * @param body response payload (copied)
 */
void c4_http_respond(client_t* client, int status, char* content_type, bytes_t body);
/**
 * Like `c4_http_respond`, but allows the caller to inject additional response headers.
 *
 * The extra header buffer is forwarded as-is. Each header line MUST already be terminated
 * with `\r\n`; the function appends the empty line that terminates the header block.
 * Pass `NULL_BYTES` (or `{0}`) to omit extra headers -- in that case the output is byte-identical to `c4_http_respond`.
 *
 * Example:
 *
 * ```c
 * char hdr[64];
 * int  n = snprintf(hdr, sizeof(hdr), "Compute-Units: %llu\r\n", (unsigned long long) units);
 * c4_http_respond_ex(client, 200, "application/octet-stream", body, bytes((uint8_t*) hdr, (uint32_t) n));
 * ```
 *
 * If the peer already disconnected, the response is discarded and `client` is freed.
 * The caller must not use `client` after this returns. `body` is only copied when a
 * response is actually queued.
 *
 * @param client       the client to respond to
 * @param status       HTTP status code
 * @param content_type Content-Type header value
 * @param body         response body (copied; caller may free immediately)
 * @param extra_headers additional CRLF-terminated header lines, or `NULL_BYTES` for none (copied)
 */
void c4_http_respond_ex(client_t* client, int status, char* content_type, bytes_t body, bytes_t extra_headers);
/**
 * Like `c4_http_respond_ex`, but takes ownership of `body` instead of copying it.
 *
 * Use this for large heap buffers (SSZ proofs) so the peak memory stays at one
 * copy. `body` must be heap-allocated or `NULL_BYTES`. It is freed when the
 * write completes, or immediately if the response cannot be queued.
 * Extra headers are still copied when a response is queued.
 * If the peer already disconnected, the response is discarded, `body` and `client`
 * are freed, and the caller must not use `client` afterwards.
 *
 * @param client       the client to respond to
 * @param status       HTTP status code
 * @param content_type Content-Type header value
 * @param body         heap-owned response body (transferred)
 * @param extra_headers additional CRLF-terminated header lines, or `NULL_BYTES` for none (copied)
 */
void c4_http_respond_take(client_t* client, int status, char* content_type, bytes_t body, bytes_t extra_headers);

/**
 * Sends a JSON or plain-text error body and closes the keep-alive cycle for this request.
 *
 * If the peer already disconnected, the response is discarded and `client` is freed.
 * The caller must not use `client` after this returns.
 *
 * @param client connected client
 * @param status HTTP status code (4xx/5xx)
 * @param error human-readable error string (not escaped; must be safe for logs)
 */
void c4_write_error_response(client_t* client, int status, const char* error);

/**
 * libuv close callback that frees `client_t` and associated parse buffers.
 * If a handler is still in flight, the struct and the parsed request stay allocated
 * until `c4_http_respond` discards the response.
 */
void c4_http_server_on_close_callback(uv_handle_t* handle);

/**
 * Registers an HTTP handler tried in FIFO order until one returns `true`.
 *
 * @param handler callback invoked for each incoming request on a connection
 */
void c4_register_http_handler(http_handler handler);

/**
 * Starts an async prover/verifier flow tied to the HTTP client (proof, verify, or RPC bridge).
 *
 * `client` may already be disconnected. The callback is still invoked and is expected to
 * reach `c4_http_respond` (or to ignore `client` when it is only a stand-in for an internal call).
 *
 * @param client HTTP client that will receive the final response; may be NULL or already disconnected
 * @param req initial pending data request (copied into prover state)
 * @param data opaque pointer passed to `cb`
 * @param cb invoked when the prover finishes or needs more HTTP fetches
 */
void c4_add_request(client_t* client, data_request_t* req, void* data, http_request_cb cb);

typedef bool (*call_handler)(single_request_t*);

// Config parameter registry: see `configure.h` (`c4_get_config_params`, `c4_get_config_file_path`, `c4_save_config_file`).

// HTTP route handlers (return `true` when the request path/method matches).

/** `POST /verify` — verify an SSZ proof and return JSON result. */
bool c4_handle_verify_request(client_t* client);
/** `POST /proof` — generate a proof (may use worker thread). */
bool c4_handle_proof_request(client_t* client);
/**
 * Shared dispatch for direct `/proof` requests (POST and GET variants).
 *
 * Creates the `prover_ctx_t` + `request_t`, applies flags/client_state/witness key, wires up
 * tracing and finally kicks off `c4_prover_handle_request`. Takes ownership of `method_str`,
 * `params_str`, the two proxy server lists (may be NULL) and duplicates the `client_state` /
 * `witness_key` byte views. On a successful direct response the (copied) `cache_control` value
 * is emitted as a `Cache-Control` header.
 *
 * @param client       the HTTP client to respond to
 * @param method_str   the RPC method (ownership transferred, freed here)
 * @param params_str   the RPC params JSON array (ownership transferred, freed here)
 * @param version      the requesting client version (0 = unknown)
 * @param extra_flags  additional prover flags (e.g. INCLUDE_CODE / ZK_PROOF)
 * @param client_state client_state snapshot (copied, may be empty)
 * @param witness_key  witness/signer keys (copied, may be empty)
 * @param last_block_hash 32-byte hash of the newest block header the client has verified
 *                     and cached (copied, pass `NULL_BYTES` if unknown); lets the prover
 *                     omit the block proof (blockHash union variant) for matching blocks
 * @param batch_poster 20-byte batch poster the client already trusts, or empty
 * @param proxy_rpc    per-request RPC proxy list (ownership transferred, may be NULL)
 * @param proxy_beacon per-request Beacon proxy list (ownership transferred, may be NULL)
 * @param cache_control optional `Cache-Control` header value for the direct response (copied, may be NULL)
 */
void c4_proof_request_dispatch(client_t* client, char* method_str, char* params_str,
                               uint32_t version, prover_flags_t extra_flags,
                               bytes_t client_state, bytes_t witness_key, bytes_t last_block_hash,
                               bytes_t        batch_poster,
                               server_list_t* proxy_rpc, server_list_t* proxy_beacon,
                               const char* cache_control);

/**
 * Decides whether this proof must carry a batch-poster update.
 *
 * Called once, before the prover runs. The hook may set
 * `C4_PROVER_FLAG_ARB_BATCH_POSTER` when the server already knows that the
 * client's cached batch poster is outdated. The actual signer address is then
 * resolved by the prover through `arb_register_signer_lookup`, so the hook
 * does not have to pass it along. `batch_poster` is the client value (20
 * bytes) or empty when the client omitted it.
 *
 * @param ctx prover context of this request
 * @param batch_poster client address, or NULL
 * @param len length of `batch_poster`
 */
typedef void (*c4_batch_poster_precheck_fn)(prover_ctx_t* ctx, const uint8_t* batch_poster, uint32_t len);

/**
 * Registers the batch-poster precheck. The last registration wins.
 *
 * @param fn hook, or NULL to clear
 */
void c4_set_batch_poster_precheck(c4_batch_poster_precheck_fn fn);
/**
 * Forwards a proof request to a legacy 2.x prover server when the client version is below 3.0.0.
 *
 * Uses `http_server.v2_prover` (base URL / origin, without `/proof`) and appends a caller-supplied,
 * pre-validated sub-path (starts with `/`, e.g. `/proof` or `/proof/<method>/<block>/...`). The
 * request body (for POST) and method are forwarded 1:1; the response is streamed back as
 * `application/octet-stream`.
 *
 * Rationale: callers must not pass `client->request.path` unfiltered here to avoid path traversal
 * on the legacy prover (e.g. `POST /proof/../metrics`). Instead, callers pass a fixed or freshly
 * rebuilt sub-path.
 *
 * @param client   the HTTP client (used for reading request payload/method and writing the response)
 * @param version  the version number requested by the client (`0` if not provided)
 * @param sub_path pre-validated sub-path to append to the configured v2_prover origin (e.g. `/proof`)
 *
 * @return `true` if the request was handled here (either forwarded or rejected with an HTTP error),
 *         `false` if `version >= 3.0.0` and the caller should continue with the local prover.
 */
bool c4_try_forward_legacy_proof(client_t* client, uint32_t version, const char* sub_path);
/** `GET /health` — liveness and statistics JSON. */
bool c4_handle_status(client_t* client);
/** `GET /metrics` — Prometheus text exposition. */
bool c4_handle_metrics(client_t* client);
/** `GET /config` — read config (requires `web_ui_enabled`). */
bool c4_handle_get_config(client_t* client);
/** `POST /config` — patch config keys (requires `web_ui_enabled`). */
bool c4_handle_post_config(client_t* client);
/** `POST /restart` — graceful shutdown for process manager restart. */
bool c4_handle_restart_server(client_t* client);
/** `GET /` or static config UI (requires `web_ui_enabled`). */
bool c4_handle_config_ui(client_t* client);
/** `GET /openapi.yaml` — OpenAPI 3.1 specification. */
bool c4_handle_openapi(client_t* client);
/** `GET /version` — build/version metadata. */
bool c4_handle_version(client_t* client);
/** `POST /rpc` — JSON-RPC with optional verification. */
bool c4_handle_unverified_rpc_request(client_t* client);

/**
 * Parses a decimal unsigned integer query parameter from a URL query string.
 *
 * @param query full query string (without leading `?`)
 * @param param parameter name to find
 * @return parsed value, or `0` if missing or invalid
 */
uint64_t c4_get_query(char* query, char* param);

/**
 * Dispatches `C4_DATA_TYPE_INTERN` requests to registered internal call handlers.
 *
 * @param r single outbound attempt wrapping the internal request
 */
void c4_handle_internal_request(single_request_t* r);

/**
 * Returns the global backend list for RPC, Beacon, Checkpointz, or prover nodes.
 *
 * For `C4_DATA_TYPE_ETH_RPC`, a chain other than `0` and other than the server's own
 * chain selects a list registered with `c4_register_eth_rpc_list` (used by L2 modules
 * to add the L1 RPC of their anchor chain). All other combinations fall back to the
 * built-in list configured with `-r` / `rpc_nodes` / `prover_nodes` / `beacon_nodes`
 * / `checkpointz_nodes`.
 *
 * @param type request type determining which configured URL list is used
 * @param chain_id chain of the request, or `0` when the caller has no request handy
 * @return static list owned by the server (do not free), or `NULL` for unknown types
 */
server_list_t* c4_get_server_list(data_request_type_t type, chain_id_t chain_id);

/**
 * Registers an eth RPC server list for `chain_id`.
 *
 * Called by L2 server handlers (for example EEZ) to add the RPC of their L1 chain, so
 * `c4_get_server_list(C4_DATA_TYPE_ETH_RPC, l1_chain_id)` returns it instead of the
 * list of the server itself. The list is parsed from `csv` (same format as
 * `rpc_nodes`) and owned by the server; it is freed in `c4_cleanup_curl`.
 *
 * Passing the chain of the server, chain `0` or an empty `csv` is a no-op.
 *
 * @param chain_id chain of the RPC endpoints (typically the L1 of an L2 server)
 * @param csv comma-separated list of URLs
 */
void c4_register_eth_rpc_list(chain_id_t chain_id, char* csv);

/**
 * Returns proxy override lists from the current `request_t` when present, else the global list.
 *
 * @param type request type (RPC or Beacon for proxy mode)
 * @param req optional request carrying per-client proxy lists
 * @param chain_id chain of the current request (for the chain-aware RPC lookup)
 * @return list to use for server selection (do not free unless it is a proxy list owned by `req`)
 */
server_list_t* c4_get_effective_server_list(data_request_type_t type, request_t* req, chain_id_t chain_id);

/**
 * Frees URLs, health stats, and client-type arrays allocated by `c4_parse_server_config`.
 * Also frees the per-method statistics linked from each health entry. Those nodes are
 * allocated when a request completes and are not part of the arrays above.
 *
 * @param list list constructed for proxy mode or tests (not the static global lists)
 */
void c4_free_server_list(server_list_t* list);

/**
 * Records request latency/size metrics for Prometheus and tracing aggregates.
 *
 * @param type backend type (RPC, Beacon, …)
 * @param method JSON-RPC method name or path fragment (may be NULL)
 * @param size response bytes
 * @param duration wall time in milliseconds
 * @param success whether the attempt succeeded
 * @param cached whether the response came from memcached
 */
void c4_metrics_add_request(data_request_type_t type, const char* method, uint64_t size, uint64_t duration, bool success, bool cached);

/**
 * Distinct packed client versions retained for `colibri_client_version_requests_total`.
 * Further versions increment the `overflow` label instead of a new series.
 */
#define C4_METRICS_MAX_CLIENT_VERSIONS 128

/**
 * Counts one proof request for the client version in `prover_ctx_t.version`.
 *
 * Packed versions (`(major << 16) | (minor << 8) | patch`, high byte clear) are exported
 * as the Prometheus label `v<major>.<minor>.<patch>`. `0` is `v0.0.0` (the client omitted
 * the field). A value with bits 24..31 set is counted as `invalid`. At most
 * `C4_METRICS_MAX_CLIENT_VERSIONS` distinct packed versions are kept; the rest increment
 * `overflow`.
 *
 * Call from the libuv thread only, same as `c4_metrics_add_request`.
 *
 * @param version packed client version (`0` when the client omitted it)
 */
void c4_metrics_add_client_version(uint32_t version);

/**
 * Appends `colibri_client_version_requests_total` to a Prometheus text buffer.
 *
 * Series are ordered by the packed version. `invalid` and `overflow` follow the
 * `v<major>.<minor>.<patch>` series when their counters are non-zero.
 *
 * @param data buffer to append to (must not be NULL)
 */
void c4_metrics_write_client_version_metrics(buffer_t* data);

/**
 * Extracts a short display name from a backend URL (host part, without scheme).
 *
 * @param url full URL string
 * @return pointer into `url` or static buffer (valid until next call)
 */
const char* c4_extract_server_name(const char* url);

/**
 * Selects a backend index using health, weights, and optional client-type preference.
 *
 * @param servers backend list
 * @param exclude_mask bitmask of indices to skip (bit `i` excludes server `i`)
 * @param preferred_client_type bitmask of acceptable beacon/RPC client types (`0` = any)
 * @return server index, or `-1` if none available
 */
int c4_select_best_server(server_list_t* servers, uint32_t exclude_mask, uint32_t preferred_client_type);

/**
 * Like `c4_select_best_server` but prefers nodes that support `method` and optional block availability.
 *
 * @param servers backend list
 * @param exclude_mask bitmask of indices to skip
 * @param preferred_client_type client-type bitmask
 * @param method JSON-RPC method name (may be NULL)
 * @param requested_block block number for archive-aware routing
 * @param has_block whether `requested_block` is meaningful
 * @return server index, or `-1` if none available
 */
int c4_select_best_server_for_method(server_list_t* servers, uint32_t exclude_mask, uint32_t preferred_client_type, const char* method, uint64_t requested_block, bool has_block);

/** Records that `method` is not supported by the given backend (sticky exclusion for routing). */
void c4_mark_method_unsupported(server_list_t* servers, int server_index, const char* method);
/** Returns whether `method` has not been marked unsupported on this backend. */
bool c4_is_method_supported(server_list_t* servers, int server_index, const char* method);
/** Frees the unsupported-method linked list on a health struct. */
void c4_cleanup_method_support(server_health_t* health);
/** Updates EWMA latency and failure counters after an attempt completes. */
void c4_update_server_health(server_list_t* servers, int server_index, uint64_t response_time, bool success);
/** Recomputes load-balancing weights from health stats (call after batch updates). */
void c4_calculate_server_weights(server_list_t* servers);
/** Returns whether health stats should be reset after long idle periods. */
bool c4_should_reset_health_stats(server_list_t* servers);
/** Resets per-server health counters while keeping URL lists. */
void c4_reset_server_health_stats(server_list_t* servers);
/** Returns whether any server outside `exclude_mask` is healthy enough to use. */
bool c4_has_available_servers(server_list_t* servers, uint32_t exclude_mask);
/** Attempts to mark recently failed servers healthy again after cooldown. */
void c4_attempt_server_recovery(server_list_t* servers);

/**
 * Increments inflight count if under the dynamic concurrency cap (optional overflow slots).
 *
 * @return `false` if the server is saturated and the caller should pick another backend or wait
 */
bool c4_on_request_start(server_list_t* servers, int idx, bool allow_overflow);

/**
 * Updates AIMD concurrency, method stats, and health after an HTTP attempt finishes.
 *
 * @param cls response classification from `c4_classify_response`
 * @param http_code HTTP status from libcurl
 * @param method JSON-RPC method name (may be NULL)
 * @param method_context optional disambiguator for metrics (may be NULL)
 */
void c4_on_request_end(server_list_t* servers, int idx, uint64_t resp_time_ms,
                       bool success, c4_response_type_t cls, long http_code,
                       const char* method, const char* method_context);

/** Marks a backend (and optionally a method) as recently rate-limited (HTTP 429). */
void c4_signal_rate_limited(server_list_t* servers, int idx, const char* method);

/**
 * Parses a comma-separated URL list into `list` (allocates urls and health arrays).
 *
 * @param list output list (must be zeroed before first use)
 * @param servers comma-separated URLs (modified in place for tokenization)
 */
void c4_parse_server_config(server_list_t* list, char* servers);
/** Probes backends to detect beacon/RPC client types (`web3_clientVersion`, node metadata). */
void c4_detect_server_client_types(server_list_t* servers, data_request_type_t type);
/** Marks RPC nodes as pruned when transaction history is limited. */
void c4_detect_archive_status(server_list_t* servers);
/** Parses client version JSON into a `beacon_client_type_t` or RPC client bitmask. */
beacon_client_type_t c4_parse_client_version_response(const char* response, data_request_type_t type);
/** Finds or creates per-method EWMA stats on a server health entry. */
method_stats_t* c4_find_method_stats(server_health_t* h, const char* method);
/** Returns whether the node is treated as archive for `method` (not pruned / supports history). */
bool c4_is_verified_archive(server_health_t* h, const char* method);
/** Maps a client-type bitmask to a display name for logs/metrics. */
const char* c4_client_type_to_name(beacon_client_type_t client_type, http_server_t* http_server);
/** Starts periodic `eth_blockNumber` polling on RPC backends. */
bool c4_start_rpc_head_poller(server_list_t* servers);
/** Stops the RPC head poller timer. */
void c4_stop_rpc_head_poller(void);

/** Applies beacon-client-specific URL tweaks (path suffixes, API versions). Caller frees returned string if different from input. */
char* c4_request_fix_url(char* url, single_request_t* r, beacon_client_type_t client_type);
/** Adjusts SSZ/JSON encoding expectations per beacon client. */
data_request_encoding_t c4_request_fix_encoding(data_request_encoding_t encoding, single_request_t* r, beacon_client_type_t client_type);
/** Normalizes beacon API response bytes (e.g. client-specific wrappers). */
bytes_t c4_request_fix_response(bytes_t response, single_request_t* r, beacon_client_type_t client_type);
/**
 * Classifies an HTTP response for retry routing and metrics.
 *
 * @param servers_opt optional list for marking method unsupported (`NULL` to skip)
 */
c4_response_type_t c4_classify_response(long http_code, const char* url, bytes_t response_body, data_request_t* req,
                                        server_list_t* servers_opt);
/** Heuristic: JSON-RPC / REST response indicates missing block or resource. */
bool c4_error_indicates_not_found(long http_code, data_request_t* req, bytes_t response_body);

/** Registers a handler for `C4_DATA_TYPE_INTERN` paths (see `c4_handle_internal_request`). */
void c4_register_internal_handler(call_handler handler);
/** Completes an internal call and resumes the prover with the response set on `r->req`. */
void c4_internal_call_finish(single_request_t* r);

/** Initializes period store, memcached client, and related server-side caches. */
void c4_init_server_storage();

// Server control functions for testing
typedef struct {
  uv_loop_t*  loop;
  uv_tcp_t    server;
  uv_timer_t  curl_timer;
  uv_timer_t  prover_cleanup_timer;
  uv_timer_t  graceful_timer;
  uv_timer_t  loop_metrics_timer;
  uv_signal_t sigterm_handle;
  uv_signal_t sigint_handle;
  uv_idle_t   init_idle_handle;
  bool        is_running;
  int         port;
} server_instance_t;

/**
 * Binds TCP, registers signal handlers, and starts libuv timers (curl, metrics, graceful shutdown).
 *
 * @param instance server instance struct (zeroed before first use)
 * @param port listen port (overrides config when `> 0`)
 * @return `0` on success, negative libuv error code on failure
 */
int c4_server_start(server_instance_t* instance, int port);

/** Stops accept, drains connections, and closes handles (non-blocking; completes on loop iterations). */
void c4_server_stop(server_instance_t* instance);

/** Runs one libuv loop iteration (for unit tests; does not block indefinitely). */
void c4_server_run_once(server_instance_t* instance);

#ifdef TEST
// Test hook for URL rewriting (file:// mocking)
// Set this to a custom function to intercept and rewrite URLs before curl uses them
// This allows replacing real URLs with file:// URLs pointing to mock responses
// Example: c4_test_url_rewriter = my_url_rewriter_function;
extern char* (*c4_test_url_rewriter)(const char* url, const char* payload);

// Test helper: Generate deterministic filename for mock/recorded responses
// Returns: allocated string "test_data_dir/server/test_name/host_hash.json"
// Caller must free the returned string
char* c4_file_mock_get_filename(const char* host, const char* url,
                                const char* payload, const char* test_name);

// Test helper: Clear the storage cache (for test isolation)
void c4_clear_storage_cache(void);
#endif

#endif // C4_SERVER_H
