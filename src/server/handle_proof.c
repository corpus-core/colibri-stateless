/*
 * Copyright 2025 corpus.core
 * SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0
 */

#include "beacon.h"
#include "logger.h"
#include "server.h"
#include "util/compat.h"
#include "verify.h"
#include "version.h"
#include <ctype.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include "../util/win_compat.h"
#endif

#define HANDLE_PROOF_PROXY_MAX_URLS    32
#define HANDLE_PROOF_PROXY_MAX_URL_LEN 2048

static bool proxy_pattern_matches_host(const char* pattern, const char* host) {
  if (!pattern || !host || !*pattern) return false;
  if (pattern[0] == '*' && pattern[1] == '.') {
    const char* base = pattern + 2;
    if (!*base) return false;
    size_t bl = strlen(base);
    size_t hl = strlen(host);
    if (hl < bl + 2) return false;
    if (strcasecmp(host + hl - bl, base) != 0) return false;
    if (host[hl - bl - 1] != '.') return false;
    return true;
  }
  return strcasecmp(host, pattern) == 0;
}

static bool proxy_host_allowed_by_config(const char* host) {
  const char* cfg = http_server.proxy_allowed_domains;
  if (!cfg || !*cfg) return false;
  char* copy = strdup(cfg);
  if (!copy) return false;
  bool  ok   = false;
  char* save = NULL;
  for (char* tok = c4_strtok_r(copy, ",", &save); tok && !ok; tok = c4_strtok_r(NULL, ",", &save)) {
    while (*tok && isspace((unsigned char) *tok)) tok++;
    char* end = tok + strlen(tok);
    while (end > tok && isspace((unsigned char) end[-1])) *--end = '\0';
    if (!*tok) continue;
    if (proxy_pattern_matches_host(tok, host)) ok = true;
  }
  free(copy);
  return ok;
}

/** Extract host from `https://` URL (no userinfo). Returns false if invalid. */
static bool proxy_extract_https_host(const char* url, char* out, size_t cap) {
  const char* p = url;
  while (*p && isspace((unsigned char) *p)) p++;
  if (strncasecmp(p, "https://", 8) != 0) return false;
  p += 8;
  for (const char* q = p; *q && *q != '/' && *q != '?' && *q != '#'; q++) {
    if (*q == '@') return false;
  }
  const char *host_start, *host_end;
  if (*p == '[') {
    host_start = p + 1;
    host_end   = strchr(host_start, ']');
    if (!host_end) return false;
    p = host_end + 1;
    if (*p == ':') {
      while (*p && *p != '/' && *p != '?' && *p != '#') p++;
    }
  }
  else {
    host_start = p;
    host_end   = strpbrk(p, "/?#");
    if (!host_end) host_end = p + strlen(p);
    const char* colon = NULL;
    for (const char* q = host_start; q < host_end; q++) {
      if (*q == ':') colon = q;
    }
    if (colon) {
      bool all_digit = true;
      for (const char* q = colon + 1; q < host_end; q++) {
        if (!isdigit((unsigned char) *q)) {
          all_digit = false;
          break;
        }
      }
      if (all_digit) host_end = colon;
    }
  }
  size_t n = (size_t) (host_end - host_start);
  if (n == 0 || n >= cap) return false;
  memcpy(out, host_start, n);
  out[n] = '\0';
  return true;
}

static bool proxy_url_acceptable(const char* url, char* err, size_t err_len) {
  if (strlen(url) > HANDLE_PROOF_PROXY_MAX_URL_LEN) {
    snprintf(err, err_len, "URL too long");
    return false;
  }
  char host[256];
  if (!proxy_extract_https_host(url, host, sizeof host)) {
    snprintf(err, err_len, "URL must use https:// without credentials");
    return false;
  }
  if (!proxy_host_allowed_by_config(host)) {
    snprintf(err, err_len, "host '%s' is not in proxy_allowed_domains", host);
    return false;
  }
  return true;
}

/** Validate every URL in a comma-separated list, then build a `server_list_t`. */
static bool handle_proof_parse_proxy_csv(char* csv, server_list_t** out_list, char* err, size_t err_len) {
  *out_list = NULL;
  if (!csv || !*csv) return true;

  char*  copy  = strdup(csv);
  char*  save  = NULL;
  size_t count = 0;
  for (char* tok = c4_strtok_r(copy, ",", &save); tok; tok = c4_strtok_r(NULL, ",", &save)) {
    while (*tok && isspace((unsigned char) *tok)) tok++;
    char* end = tok + strlen(tok);
    while (end > tok && isspace((unsigned char) end[-1])) end--;
    *end = '\0';
    if (!*tok) continue;
    if (count >= (size_t) HANDLE_PROOF_PROXY_MAX_URLS) {
      snprintf(err, err_len, "at most %d URLs allowed", HANDLE_PROOF_PROXY_MAX_URLS);
      free(copy);
      return false;
    }
    if (!proxy_url_acceptable(tok, err, err_len)) {
      free(copy);
      return false;
    }
    count++;
  }
  free(copy);
  if (count == 0) return true;

  server_list_t* list = (server_list_t*) safe_calloc(1, sizeof(server_list_t));
  c4_parse_server_config(list, csv);
  if (list->count == 0) {
    c4_free_server_list(list);
    safe_free(list);
    snprintf(err, err_len, "no valid URLs after parsing");
    return false;
  }
  *out_list = list;
  return true;
}

typedef struct {
  // `req` MUST stay the first member. `uv_queue_work` is given `&work->req`, and
  // the after-callback frees that `uv_work_t*`, which only releases this whole
  // struct when `req` is at offset 0.
  uv_work_t     req;
  request_t*    req_obj;
  prover_ctx_t* ctx;
  // tracing for worker execution
  trace_span_t* span;
  uint64_t      start_ms;
} proof_work_t;

typedef struct {
  // `req` MUST stay the first member. `uv_queue_work` is given `&work->req`, and
  // `c4_validate_responses_after` frees that `uv_work_t*`. Both sides of the
  // contract break if another field is inserted above `req`.
  uv_work_t     req;
  request_t*    req_obj;
  prover_ctx_t* ctx;
  trace_span_t* span;
  uint64_t      start_ms;
} validate_work_t;

// MSVC's C frontend rejects `_Static_assert` at file scope.
typedef char c4_proof_work_req_is_first[(offsetof(proof_work_t, req) == 0) ? 1 : -1];
typedef char c4_validate_work_req_is_first[(offsetof(validate_work_t, req) == 0) ? 1 : -1];

#ifdef PROVER_TRACE
// Flush and free collected prover spans, attaching them under 'parent'
static void c4_tracing_flush_prover_spans(trace_span_t* parent, prover_ctx_t* ctx) {
  if (!parent || !ctx) return;
  // Close open span at boundary
  if (ctx->trace_open) {
    ctx->trace_open->duration_ms = current_unix_ms() - ctx->trace_open->start_ms;
    ctx->trace_open->next        = ctx->trace_spans;
    ctx->trace_spans             = ctx->trace_open;
    ctx->trace_open              = NULL;
  }
  for (prover_trace_span_t* s = ctx->trace_spans; s;) {
    trace_span_t* child = tracing_start_child_at(parent, s->name ? s->name : "prover", s->start_ms);
    if (child) {
      for (prover_trace_kv_t* kv = s->tags; kv; kv = kv->next) {
        if (kv->key && kv->value) tracing_span_tag_str(child, kv->key, kv->value);
      }
      tracing_finish_at(child, s->start_ms + s->duration_ms);
    }
    // free collected span
    prover_trace_span_t* next = s->next;
    while (s->tags) {
      prover_trace_kv_t* tnext = s->tags->next;
      if (s->tags->key) free(s->tags->key);
      if (s->tags->value) free(s->tags->value);
      free(s->tags);
      s->tags = tnext;
    }
    if (s->name) free(s->name);
    free(s);
    s = next;
  }
  ctx->trace_spans = NULL;
}
#endif

/**
 * Sends the prover response to the client or to a parent callback.
 *
 * Two modes:
 * 1. DIRECT (parent_cb == NULL): Sends HTTP response directly to client, including
 *    a `Compute-Units` header so an upstream load balancer can forward the value
 *    to API-key based billing without the server itself knowing about API keys.
 * 2. CALLBACK (parent_cb != NULL): Calls parent_cb with result. `compute_units` is
 *    intentionally not propagated to the parent because internal verifier sub-requests
 *    are not subject to billing.
 *
 * When in callback mode:
 * - Used when the prover is called as a sub-request from the verifier
 * - parent_ctx points to verify_request_t
 * - parent_cb is prover_callback (in handle_verify.c)
 * - Cleanup is handled by c4_prover_handle_request() after this returns
 *
 * @param req Request with context and callback info
 * @param result Result bytes (proof or error message)
 * @param status HTTP status code
 * @param content_type Content-Type for direct HTTP response
 * @param compute_units accumulated compute units for billing; emitted as `Compute-Units` header in DIRECT mode
 * @param own_result if true, `result` is a heap buffer whose ownership is transferred
 */
static void respond(request_t* req, bytes_t result, int status, char* content_type, uint64_t compute_units, bool own_result) {
  if (req->parent_cb && req->parent_ctx) {
    // CALLBACK MODE: Call parent_cb instead of responding directly
    data_request_t* data = (data_request_t*) safe_calloc(1, sizeof(data_request_t));
    if (status == 200)
      data->response = own_result ? result : bytes_dup(result);
    else {
      data->error = safe_malloc(result.len + 1);
      memcpy(data->error, result.data, result.len);
      data->error[result.len] = '\0';
      if (own_result) safe_free(result.data);
    }
    req->parent_cb(req->client, req->parent_ctx, data);
  }
  else {
    buffer_t hdr = {0};
    bprintf(&hdr, "Compute-Units: %l\r\n", compute_units);
    // Cache-Control: only cache successful proofs; the value is server-controlled (derived from
    // the block identifier), never from client input, so no header-injection risk.
    if (status == 200 && req->cache_control && *req->cache_control)
      bprintf(&hdr, "Cache-Control: %s\r\n", req->cache_control);
    else if (status != 200)
      bprintf(&hdr, "Cache-Control: no-store\r\n");
    if (own_result)
      c4_http_respond_take(req->client, status, content_type, result, hdr.data);
    else
      c4_http_respond_ex(req->client, status, content_type, result, hdr.data);
    buffer_free(&hdr);
  }
}

// --- executed in worker-thread ---
static void c4_prover_execute_worker(uv_work_t* req) {
  proof_work_t* work = (proof_work_t*) req->data;
  c4_prover_execute(work->ctx);
  work->ctx->flags &= ~C4_PROVER_FLAG_UV_WORKER_REQUIRED;
}

static void c4_prover_execute_after(uv_work_t* req, int status) {
  proof_work_t* work = (proof_work_t*) req->data;
  // finish worker tracing span
  if (work->span) {
    // attach any prover-internal spans to the worker span before finishing it
#ifdef PROVER_TRACE
    c4_tracing_flush_prover_spans(work->span, work->ctx);
#endif
    uint64_t dur_ms = current_unix_ms() - work->start_ms;
    tracing_span_tag_i64(work->span, "duration_ms", (int64_t) dur_ms);
    tracing_span_tag_str(work->span, "thread", "worker");
    tracing_finish(work->span);
    work->span = NULL;
  }
  c4_prover_handle_request(work->req_obj);
  safe_free(req);
}

static void prover_request_free(request_t* req, uint32_t result_len) {
  prover_ctx_t* ctx = (prover_ctx_t*) req->ctx;
  if (req->start_time)
    c4_metrics_add_request(C4_DATA_TYPE_INTERN, ctx->method, ctx->state.error ? strlen(ctx->state.error) : result_len, current_ms() - req->start_time, ctx->state.error == NULL, false);
  c4_prover_free((prover_ctx_t*) req->ctx);
  // NOTE: We do NOT free req->requests here - that's handled elsewhere
  if (req->proxy_rpc_servers) {
    c4_free_server_list(req->proxy_rpc_servers);
    safe_free(req->proxy_rpc_servers);
  }
  if (req->proxy_beacon_servers) {
    c4_free_server_list(req->proxy_beacon_servers);
    safe_free(req->proxy_beacon_servers);
  }
  if (req->cache_control) safe_free(req->cache_control);
  safe_free(req);
}
// --- executed in worker-thread ---
// Validates every data_request_t in ctx->state that has a validator attached,
// no previous error, and a response. Size does not matter here: once a worker
// is scheduled for a large payload, the small ones of the same batch ride
// along. Validators touch only the request, so one worker may run them while
// the event loop handles other clients. Validators for a single prover context
// run serially in that one worker. A second worker on the same context is not
// safe; `response_validate_ran` stops this dispatcher from queuing one.
static void c4_validate_responses_worker(uv_work_t* uv_req) {
  validate_work_t* work = (validate_work_t*) uv_req->data;
  for (data_request_t* d = work->ctx->state.requests; d; d = d->next) {
    if (!d->validate || d->validated || d->error || !d->response.data) continue;
    d->validate(d);
  }
}

static void c4_validate_responses_after(uv_work_t* uv_req, int status) {
  (void) status;
  validate_work_t* work = (validate_work_t*) uv_req->data;
  if (work->span) {
    uint64_t dur_ms = current_unix_ms() - work->start_ms;
    tracing_span_tag_i64(work->span, "duration_ms", (int64_t) dur_ms);
    tracing_span_tag_str(work->span, "thread", "worker");
    tracing_finish(work->span);
    work->span = NULL;
  }
  request_t* req_obj = work->req_obj;
  // `uv_req == &work->req`, which is the first member of `validate_work_t`,
  // so the free below reclaims the whole `work` struct (same pattern as
  // `c4_prover_execute_after`).
  safe_free(uv_req);
  c4_prover_handle_request(req_obj);
}

// Checks whether any response validators need to run before the next
// `prover_execute` pass. A batch that contains at least one response of
// `C4_RESPONSE_VALIDATE_INLINE_MAX` bytes or more is validated entirely in
// one worker, including the smaller responses of that batch. Only a batch
// of exclusively small responses stays on the event loop, because scheduling
// a worker for those alone would cost more than the check.
//
// Returns `true` when the worker has been queued (caller must return and wait
// for the after-callback) and `false` otherwise (either no candidates at all
// or only small ones that were validated inline).
static bool c4_check_validate_request(request_t* req) {
  // Already considered for the current batch of responses; avoid re-queuing
  // the worker when validators intentionally left `validated == false`
  // (non-result JSON-RPC responses, etc.).
  if (req->response_validate_ran) return false;
  prover_ctx_t* ctx = (prover_ctx_t*) req->ctx;

  bool has_large = false;
  bool has_small = false;
  for (data_request_t* d = ctx->state.requests; d; d = d->next) {
    if (!d->validate || d->validated || d->error || !d->response.data) continue;
    if (d->response.len >= C4_RESPONSE_VALIDATE_INLINE_MAX)
      has_large = true;
    else
      has_small = true;
  }

  req->response_validate_ran = true;

  // A large payload already pays for the worker. The small ones of this batch
  // are validated there too, so the event loop does not spend time on them.
  if (!has_large) {
    if (has_small) {
      for (data_request_t* d = ctx->state.requests; d; d = d->next) {
        if (!d->validate || d->validated || d->error || !d->response.data) continue;
        d->validate(d);
      }
    }
    return false;
  }

  validate_work_t* work = (validate_work_t*) safe_calloc(1, sizeof(validate_work_t));
  work->req_obj         = req;
  work->ctx             = ctx;
  work->req.data        = work;
  if (tracing_is_enabled() && req->trace_root) {
    work->start_ms = current_unix_ms();
    work->span     = tracing_start_child(req->trace_root, "worker: validate responses");
  }
  uv_queue_work(uv_default_loop(), &work->req,
                c4_validate_responses_worker,
                c4_validate_responses_after);
  return true;
}

static bool c4_check_worker_request(request_t* req) {
  prover_ctx_t* ctx = (prover_ctx_t*) req->ctx;
  if (ctx->flags & C4_PROVER_FLAG_UV_WORKER_REQUIRED && c4_prover_status(ctx) == C4_PENDING && c4_state_get_pending_request(&ctx->state) == NULL) {
    // no data are required and no pending request, so we can execute the prover in the worker thread
    proof_work_t* work = (proof_work_t*) safe_calloc(1, sizeof(proof_work_t));
    work->req_obj      = req;
    work->ctx          = ctx;
    work->req.data     = work;
    // tracing: worker span for encoding/proof building
    if (tracing_is_enabled() && req->trace_root) {
      work->start_ms = current_unix_ms();
      work->span     = tracing_start_child(req->trace_root, "worker: build proof");
    }

    uv_queue_work(uv_default_loop(), &work->req,
                  c4_prover_execute_worker,
                  c4_prover_execute_after);
    return true;
  }
  return false;
}

static c4_status_t prover_execute(request_t* req, prover_ctx_t* ctx) {
  trace_span_t* exec_span = NULL;
  uint64_t      exec_ms   = 0;
  if (tracing_is_enabled() && req->trace_root) {
    char span_name[100];
    sbprintf(span_name, "prover_execute | # %d", req->prover_step);
    exec_span = tracing_start_child(req->trace_root, span_name);
    if (exec_span) {
      tracing_span_tag_str(exec_span, "thread", "main");
      tracing_span_tag_i64(exec_span, "step", (int64_t) req->prover_step);
    }
    exec_ms = current_unix_ms();
  }
  c4_status_t exec_res = c4_prover_execute(ctx);
  if (exec_span) {
    tracing_span_tag_i64(exec_span, "duration_ms", (int64_t) (current_unix_ms() - exec_ms));
    // add diagnostics: number of data requests in ctx and cache entries (if enabled)
    int req_count = 0;
    for (data_request_t* d = ctx->state.requests; d; d = d->next) req_count++;
    tracing_span_tag_i64(exec_span, "state.requests", (int64_t) req_count);
#ifdef PROVER_CACHE
    int cache_count = 0;
    for (cache_entry_t* ce = ctx->cache; ce; ce = ce->next) cache_count++;
    tracing_span_tag_i64(exec_span, "cache.entries", (int64_t) cache_count);
#endif
#ifdef PROVER_TRACE
    // Flush prover-internal finished spans as children of exec_span
    c4_tracing_flush_prover_spans(exec_span, ctx);
#endif
    switch (exec_res) {
      case C4_SUCCESS: {
        if (exec_span) {
          tracing_span_tag_str(exec_span, "result", "success");
          tracing_finish(exec_span);
        }
        if (req->trace_root) {
          tracing_span_tag_str(req->trace_root, "status", "ok");
          tracing_span_tag_i64(req->trace_root, "proof.size", (int64_t) ctx->proof.len);
          ssz_ob_t proof       = (ssz_ob_t) {.def = c4_get_request_type(c4_get_chain_type_from_req(ctx->proof)), .bytes = ctx->proof};
          ssz_ob_t proof_proof = ssz_get(&proof, "proof");
          ssz_ob_t proof_sync  = ssz_get(&proof, "sync_data");
          tracing_span_tag_str(req->trace_root, "proof_type", proof_proof.def ? proof_proof.def->name : "none");
          tracing_span_tag_i64(req->trace_root, "proof.proof_size", (int64_t) proof_proof.bytes.len);
          tracing_span_tag_i64(req->trace_root, "proof.sync_size", (int64_t) (proof_sync.bytes.len > 0 ? proof_sync.bytes.len : 0));
          tracing_finish(req->trace_root);
          req->trace_root = NULL;
        }
        break;
      }
      case C4_ERROR: {
        if (exec_span) {
          tracing_span_tag_str(exec_span, "result", "error");
          if (ctx->state.error) tracing_span_tag_str(exec_span, "error", ctx->state.error);
          tracing_finish(exec_span);
        }
        if (req->trace_root) {
          tracing_span_tag_str(req->trace_root, "status", "error");
          if (ctx->state.error) tracing_span_tag_str(req->trace_root, "error", ctx->state.error);
          tracing_finish(req->trace_root);
          req->trace_root = NULL;
        }
        break;
      }
      case C4_PENDING: {
        if (exec_span) {
          tracing_span_tag_str(exec_span, "result", "pending");
          tracing_finish(exec_span);
          exec_span = NULL;
        }

        break;
      }
      default:
        break;
    }
  }
  req->prover_step++;
  return exec_res;
}

/**
 * Handler for prover requests.
 * Used in two modes:
 *
 * 1. DIRECT: Called from c4_handle_proof_request() for /proof endpoint
 *    - Sends proof directly as HTTP response via respond()
 *    - prover_request_free() is called to cleanup
 *
 * 2. CALLBACK: Called as sub-request from verifier (handle_verify.c)
 *    - parent_ctx and parent_cb are set
 *    - respond() calls parent_cb instead of sending HTTP response
 *    - prover_request_free() is still called to cleanup
 *
 * @param req Request with prover_ctx_t* as ctx
 */
void c4_prover_handle_request(request_t* req) {
  // Retry first (new HTTP responses may arrive), then validate the responses
  // that already landed on the main thread (offload large ones to a worker),
  // then allow the prover itself to request a worker thread for CPU-heavy
  // proof building.
  if (c4_check_retry_request(req) || c4_check_validate_request(req) || c4_check_worker_request(req)) return;

  prover_ctx_t* ctx = (prover_ctx_t*) req->ctx;
  const char*   req_path =
      (req && req->client && req->client->request.path) ? req->client->request.path : "";
  bytes_t req_payload =
      (req && req->client && req->client->request.payload && req->client->request.payload_len)
          ? bytes(req->client->request.payload, (uint32_t) req->client->request.payload_len)
          : (bytes_t) {0};
  uint64_t client_ptr = (uint64_t) (uintptr_t) (req ? req->client : NULL);
  // measure and trace c4_prover_execute invocation on main thread

  switch (prover_execute(req, ctx)) {
    case C4_SUCCESS: {
      log_info(MAGENTA("::[ OK ]") "%s " GRAY(" (%d bytes in %l ms) :: #%lx"),
               c4_req_info(C4_DATA_TYPE_INTERN, req_path, req_payload),
               ctx->proof.len, (uint64_t) (current_ms() - req->start_time), client_ptr);
      bytes_t proof = ctx->proof;
      ctx->proof    = NULL_BYTES;
      respond(req, proof, 200, "application/octet-stream", ctx->compute_units, true);
      prover_request_free(req, proof.len);
      return;
    }

    case C4_ERROR: {
      log_info(RED("::[ERR ]") "%s " YELLOW("%s") GRAY(" :: #%lx"),
               c4_req_info(C4_DATA_TYPE_INTERN, req_path, req_payload),
               ctx->state.error ? ctx->state.error : "",
               client_ptr);

      buffer_t buf = {0};
      bprintf(&buf, "{\"error\":\"%S\"}", ctx->state.error ? ctx->state.error : "unknown error");
      respond(req, buf.data, 500, "application/json", ctx->compute_units, false);
      buffer_free(&buf);
      prover_request_free(req, 0);
      return;
    }

    case C4_PENDING:
      if (c4_state_get_pending_request(&ctx->state)) // there are pending requests, let's take care of them first
        c4_start_curl_requests(req, &ctx->state);
      else if (ctx->flags & C4_PROVER_FLAG_UV_WORKER_REQUIRED) // worker is required, retry and handle it in the beginning of the next loop
        c4_prover_handle_request(req);
      else {
        // stop here, we don't have anything to do
        char* error = "{\"error\":\"Internal prover error: no prover available\"}";
        respond(req, bytes((uint8_t*) error, strlen(error)), 500, "application/json", ctx->compute_units, false);
        if (req->trace_root) {
          tracing_span_tag_str(req->trace_root, "status", "error");
          tracing_span_tag_str(req->trace_root, "error", "Internal prover error: no prover available");
          tracing_finish(req->trace_root);
          req->trace_root = NULL;
        }
        prover_request_free(req, 0);
      }
  }
}

// Response callback for legacy 2.x proof forwarding. Streams the upstream body back to the
// original client as `application/octet-stream` (SSZ) or reports a `502 Bad Gateway` if the
// forwarded request failed. Upstream error bodies are logged but never leaked to the client,
// so internal state from the legacy prover (hostnames, stack traces, ...) cannot escape.
static void v2_forward_callback(client_t* client, void* data, data_request_t* req) {
  (void) data;
  // A disconnected client is freed inside the respond call. Do not touch it after.
  if (req->response.data && req->response.len)
    c4_http_respond(client, 200, "application/octet-stream", req->response);
  else {
    if (req->error) log_warn("   [v2fwd] upstream error: %s", req->error);
    c4_write_error_response(client, 502, "legacy prover forwarding failed");
  }
  if (req) {
    safe_free(req->url);
    safe_free(req->response.data);
    safe_free(req->error);
    safe_free(req);
  }
}

bool c4_try_forward_legacy_proof(client_t* client, uint32_t version, const char* sub_path) {
  // Version 0 (unknown) is treated as legacy: 3.x clients always send a version >= 3.0.0,
  // so an unknown or below-3 version must not receive a 3.x proof.
  if (version >= c4_version_number(3, 0, 0)) return false;

  // Pre-3.0 clients never reach the local prover. Count them anyway so the version
  // metric still shows which legacy clients are calling.
  c4_metrics_add_client_version(version);

  const char* origin = http_server.v2_prover;
  if (!origin || !*origin) {
    c4_write_error_response(client, 503, "Colibri must be updated to v3 to verify Glamsterdam blocks");
    return true;
  }

  if (!sub_path || sub_path[0] != '/') {
    log_error("   [v2fwd] invalid sub_path passed to c4_try_forward_legacy_proof");
    c4_write_error_response(client, 500, "Internal forwarding error");
    return true;
  }

  // Normalize the origin: strip trailing slashes so we never produce `//proof`. bprintf does not
  // support printf-style width specifiers (e.g. `%.*s`), so copy into a stack-local buffer first.
  size_t olen = strlen(origin);
  while (olen > 0 && origin[olen - 1] == '/') olen--;
  if (olen == 0 || olen >= 512) {
    c4_write_error_response(client, 500, "v2_prover URL is empty or too long");
    return true;
  }
  // Minimal schema sanity check: `http://` or `https://` prefix expected. This is not a strict
  // URL validator (curl will complain otherwise), just a safety net against config typos.
  if (strncasecmp(origin, "http://", 7) != 0 && strncasecmp(origin, "https://", 8) != 0) {
    c4_write_error_response(client, 500, "v2_prover URL must start with http:// or https://");
    return true;
  }
  char origin_buf[512];
  memcpy(origin_buf, origin, olen);
  origin_buf[olen] = '\0';

  data_request_t* req = (data_request_t*) safe_calloc(1, sizeof(data_request_t));
  req->url            = bprintf(NULL, "%s%s", origin_buf, sub_path);
  req->chain_id       = http_server.chain_id;
  req->method         = client->request.method;
  req->type           = C4_DATA_TYPE_REST_API;
  // POST bodies from the client are JSON (JSON-RPC proof request); use JSON encoding so the
  // outgoing `Content-Type` header matches. Legacy proof responses are SSZ but the http_client
  // does not filter by Accept, so this pick is safe for both directions.
  req->encoding = C4_DATA_ENCODING_JSON;
  if (client->request.method == C4_DATA_METHOD_POST && client->request.payload && client->request.payload_len > 0)
    req->payload = bytes(client->request.payload, (uint32_t) client->request.payload_len);

  log_info("   [v2fwd] forwarding legacy proof request (client version=%d) to %s",
           (uint32_t) version, req->url);

  c4_add_request(client, req, NULL, v2_forward_callback);
  return true;
}

static c4_batch_poster_precheck_fn batch_poster_precheck = NULL;

void c4_set_batch_poster_precheck(c4_batch_poster_precheck_fn fn) {
  batch_poster_precheck = fn;
}

void c4_proof_request_dispatch(client_t* client, char* method_str, char* params_str,
                               uint32_t version, prover_flags_t extra_flags,
                               bytes_t client_state, bytes_t witness_key, bytes_t last_block_hash,
                               bytes_t        batch_poster,
                               server_list_t* proxy_rpc, server_list_t* proxy_beacon,
                               const char* cache_control) {
  prover_flags_t flags = C4_PROVER_FLAG_UV_SERVER_CTX | http_server.prover_flags | extra_flags;
  if (proxy_rpc || proxy_beacon) flags |= C4_PROVER_FLAG_PROXY;
  // A client that pins an older guest program hash cannot verify the current ZK sync
  // proof, and it only falls back to light client sync on a "no zk sync proof" error.
  // Serving it as a plain request lets its verifier sync without ZK in every binding.
  // Clearing the flag here also keeps it out of delegated L1 / hybrid prover requests.
  if (!c4_prover_client_accepts_zk_sync(version)) flags &= ~((prover_flags_t) C4_PROVER_FLAG_ZK_PROOF);

  request_t*    req         = (request_t*) safe_calloc(1, sizeof(request_t));
  prover_ctx_t* ctx         = c4_prover_create(method_str, params_str, (chain_id_t) http_server.chain_id, flags);
  req->start_time           = current_ms();
  req->client               = client;
  req->cb                   = c4_prover_handle_request;
  req->ctx                  = ctx;
  req->proxy_rpc_servers    = proxy_rpc;
  req->proxy_beacon_servers = proxy_beacon;
  if (cache_control && *cache_control) req->cache_control = strdup(cache_control);
  ctx->version = version;
  c4_metrics_add_client_version(version);
  if (client_state.data && client_state.len) {
    ctx->client_state = bytes_dup(client_state);
    if (ctx->client_state.len > 4) ctx->flags |= C4_PROVER_FLAG_INCLUDE_SYNC;
  }
  if (witness_key.data && witness_key.len)
    ctx->witness_key = bytes_dup(witness_key);
  // the client advertised the newest block header it has verified and cached: the prover
  // may reference this block by hash only instead of appending the full block proof.
  if (last_block_hash.data && last_block_hash.len == 32)
    memcpy(ctx->last_block_hash, last_block_hash.data, 32);
  if (batch_poster_precheck)
    batch_poster_precheck(ctx, batch_poster.data, batch_poster.len);

  // Tracing: start root span
  if (tracing_is_enabled() && client->trace_level != TRACE_LEVEL_NONE) {
    char name_tmp[256];
    sbprintf(name_tmp, "proof/%s", method_str ? method_str : "unknown");
    bool force_debug = (client->trace_level == TRACE_LEVEL_DEBUG && tracing_debug_quota_try_consume());
    if (client->b3_trace_id) {
      int sampled     = force_debug ? 1 : (client->b3_sampled == 0 ? 0 : 1);
      req->trace_root = tracing_start_root_with_b3(name_tmp, client->b3_trace_id,
                                                   client->b3_span_id ? client->b3_span_id : client->b3_parent_span_id,
                                                   sampled);
    }
    else
      req->trace_root = force_debug ? tracing_start_root_forced(name_tmp) : tracing_start_root(name_tmp);
    if (req->trace_root) {
      tracing_span_tag_str(req->trace_root, "method", method_str ? method_str : "");
      tracing_span_tag_json(req->trace_root, "params", params_str);
      tracing_span_tag_i64(req->trace_root, "chain_id", (int64_t) http_server.chain_id);
      tracing_span_tag_i64(req->trace_root, "flags", (int64_t) ctx->flags);
      tracing_span_tag_i64(req->trace_root, "request.size", (int64_t) client->request.payload_len);
      tracing_span_tag_str(req->trace_root, "trace.level", client->trace_level == TRACE_LEVEL_DEBUG ? "debug" : "min");
      tracing_span_tag_str(req->trace_root, "include_code", (ctx->flags & C4_PROVER_FLAG_INCLUDE_CODE) ? "true" : "false");
      if (ctx->client_state.len) {
        char cs_str[70];
        sbprintf(cs_str, "%x", ctx->client_state);
        tracing_span_tag_str(req->trace_root, "client_state", cs_str);
      }
    }
  }

  safe_free(method_str);
  safe_free(params_str);
  req->cb(req);
}

bool c4_handle_proof_request(client_t* client) {
  if (client->request.method != C4_DATA_METHOD_POST /*|| strncmp(client->request.path, "/proof/", 7) != 0*/)
    return false;

  if (strlen(client->request.path) > 1 && strncmp(client->request.path, "/proof", 6) != 0)
    return false;

  json_t rpc_req = json_parse((char*) client->request.payload);
  if (rpc_req.type != JSON_TYPE_OBJECT) {
    c4_write_error_response(client, 400, "Invalid request");
    return true;
  }
  json_t method       = json_get(rpc_req, "method");
  json_t params       = json_get(rpc_req, "params");
  json_t version      = json_get(rpc_req, "version");
  json_t client_state = json_get(rpc_req, "c4");
  json_t include_code = json_get(rpc_req, "include_code");
  json_t zk_proof     = json_get(rpc_req, "zk_proof");
  json_t logs_compl   = json_get(rpc_req, "logs_completeness");
  json_t signers      = json_get(rpc_req, "signers");
  json_t last_block   = json_get(rpc_req, "last_block_hash");
  json_t batch_poster = json_get(rpc_req, "batch_poster");
  if (method.type != JSON_TYPE_STRING || params.type != JSON_TYPE_ARRAY) {
    c4_write_error_response(client, 400, "Invalid request");
    return true;
  }

  // Validate client-supplied rpc/beacon proxy fields BEFORE deciding whether to forward the
  // request to a legacy prover: otherwise a legacy client could smuggle these fields past the
  // `proxy_enabled=false` gate by relying on the v2 backend to interpret them.
  json_t rpc_proxy_j    = json_get(rpc_req, "rpc");
  json_t beacon_proxy_j = json_get(rpc_req, "beacon");
  if (rpc_proxy_j.type != JSON_TYPE_NOT_FOUND && rpc_proxy_j.type != JSON_TYPE_STRING) {
    c4_write_error_response(client, 400, "Invalid rpc field (expected comma-separated URL string)");
    return true;
  }
  if (beacon_proxy_j.type != JSON_TYPE_NOT_FOUND && beacon_proxy_j.type != JSON_TYPE_STRING) {
    c4_write_error_response(client, 400, "Invalid beacon field (expected comma-separated URL string)");
    return true;
  }

  bool wants_rpc_proxy    = rpc_proxy_j.type == JSON_TYPE_STRING && rpc_proxy_j.len > 2;
  bool wants_beacon_proxy = beacon_proxy_j.type == JSON_TYPE_STRING && beacon_proxy_j.len > 2;
  if ((wants_rpc_proxy || wants_beacon_proxy) && !http_server.proxy_enabled) {
    c4_write_error_response(client, 403, "Client rpc/beacon URL lists are disabled on this server");
    return true;
  }

  // If the client requests a proof format from before the 3.x breaking change, forward the
  // request to the configured legacy prover (or reject with 503 if not configured). We forward
  // only the fixed `/proof` path, never `client->request.path`, so a legacy client cannot use
  // path traversal (e.g. `POST /proof/../metrics`) to reach unrelated endpoints on the v2 host.
  {
    uint32_t v = version.type == JSON_TYPE_NUMBER ? (uint32_t) json_as_uint32(version) : 0;
    if (c4_try_forward_legacy_proof(client, v, "/proof")) return true;
  }

  server_list_t* proxy_rpc    = NULL;
  server_list_t* proxy_beacon = NULL;
  char           proxy_err[256];
  char*          rpc_csv    = wants_rpc_proxy ? json_new_string(rpc_proxy_j) : NULL;
  char*          beacon_csv = wants_beacon_proxy ? json_new_string(beacon_proxy_j) : NULL;

  if (rpc_csv && !handle_proof_parse_proxy_csv(rpc_csv, &proxy_rpc, proxy_err, sizeof proxy_err)) {
    safe_free(rpc_csv);
    safe_free(beacon_csv);
    c4_write_error_response(client, 400, proxy_err);
    return true;
  }
  if (beacon_csv && !handle_proof_parse_proxy_csv(beacon_csv, &proxy_beacon, proxy_err, sizeof proxy_err)) {
    safe_free(rpc_csv);
    safe_free(beacon_csv);
    if (proxy_rpc) {
      c4_free_server_list(proxy_rpc);
      safe_free(proxy_rpc);
    }
    c4_write_error_response(client, 400, proxy_err);
    return true;
  }
  safe_free(rpc_csv);
  safe_free(beacon_csv);
  /* Per-request proxy lists keep BEACON_CLIENT_UNKNOWN: c4_detect_server_client_types uses sync curl and would block
   * libuv. Planned: per-host cache + async detection (track via GitHub issue on corpus-core/colibri-stateless). */

  prover_flags_t extra_flags = 0;
  if (include_code.type == JSON_TYPE_BOOLEAN && include_code.start[0] == 't') extra_flags |= C4_PROVER_FLAG_INCLUDE_CODE;
  if (zk_proof.type == JSON_TYPE_BOOLEAN && zk_proof.start[0] == 't') extra_flags |= C4_PROVER_FLAG_ZK_PROOF;
  if (logs_compl.type == JSON_TYPE_BOOLEAN && logs_compl.start[0] == 't') extra_flags |= C4_PROVER_FLAG_LOGS_COMPLETENESS;

  buffer_t client_state_buf = {0};
  bytes_t  cs               = NULL_BYTES;
  if (client_state.type == JSON_TYPE_STRING && client_state.len > 4) cs = json_as_bytes(client_state, &client_state_buf);

  buffer_t witness_buf = {0};
  bytes_t  wk          = NULL_BYTES;
  if (signers.type == JSON_TYPE_STRING && signers.len > 43 && signers.start[1] == '0' && signers.start[2] == 'x')
    wk = json_as_bytes(signers, &witness_buf);
  else if (!bytes_all_zero(bytes(http_server.witness_key, 32)))
    wk = bytes(http_server.witness_key, 32);

  uint32_t version_num = version.type == JSON_TYPE_NUMBER ? (uint32_t) json_as_uint32(version) : 0;

  // optional: the newest block hash the client has verified and cached ("0x" + 64 hex chars);
  // anything else is ignored and the prover simply includes the full block proof.
  bytes32_t lbh_data = {0};
  buffer_t  lbh_buf  = stack_buffer(lbh_data);
  bytes_t   lbh      = NULL_BYTES;
  if (last_block.type == JSON_TYPE_STRING && last_block.len == 68) {
    bytes_t parsed = json_as_bytes(last_block, &lbh_buf);
    if (parsed.len == 32) lbh = parsed;
  }

  // "0x" + 40 hex chars. Anything else is treated as a missing poster.
  uint8_t  poster_data[20] = {0};
  buffer_t poster_buf      = stack_buffer(poster_data);
  bytes_t  poster          = NULL_BYTES;
  if (batch_poster.type == JSON_TYPE_STRING && batch_poster.len == 44) {
    bytes_t parsed = json_as_bytes(batch_poster, &poster_buf);
    if (parsed.len == 20) poster = parsed;
  }

  c4_proof_request_dispatch(client, bprintf(NULL, "%j", method), bprintf(NULL, "%J", params),
                            version_num, extra_flags, cs, wk, lbh, poster, proxy_rpc, proxy_beacon, NULL);

  buffer_free(&client_state_buf);
  buffer_free(&witness_buf);
  return true;
}
