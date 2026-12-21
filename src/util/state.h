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

#ifndef C4_STATE_H
#define C4_STATE_H

#ifdef __cplusplus
extern "C" {
#endif

#include "bytes.h"
#include "chains.h"
#include "crypto.h"
#include "json.h"
#include <string.h>

// : APIs

// :: Internal APIs

// ::: state.h
//
// ## Architecture
//
// ### Asynchronous Execution Model
//
// This module implements an asynchronous state machine for proof generation and verification.
// The state object (`c4_state_t`) is typically part of a context struct (`prover_ctx_t` or
// `verify_ctx_t`) and manages external data requests that cannot be fulfilled synchronously.
//
// #### Execution Flow
//
// The main execution function (e.g., `c4_prover_execute`) is called repeatedly in a loop until
// it returns either `C4_SUCCESS` or `C4_ERROR`. When external data is needed, the function:
//
// 1. Creates a `data_request_t` and adds it to the state
// 2. Returns `C4_PENDING` to signal that data is required
// 3. The host system fetches the required data
// 4. The host system calls the execution function again
// 5. The function resumes and processes the now-available data
//
// This design allows the host system to use native async technologies (promises, async/await,
// futures, etc.) in the language bindings while keeping the C core synchronous and portable.
//
// #### Request Lifecycle
//
// ```mermaid
// stateDiagram-v2
//     [*] --> Executing: c4_prover_execute()
//     Executing --> NeedData: Data required
//     NeedData --> CreateRequest: Create data_request_t
//     CreateRequest --> AddToState: c4_state_add_request()
//     AddToState --> ReturnPending: return C4_PENDING
//     ReturnPending --> HostFetch: Host system fetches data
//     HostFetch --> SetResponse: Set response/error in request
//     SetResponse --> Executing: c4_prover_execute() again
//     Executing --> CheckData: Check if data available
//     CheckData --> ProcessData: Data available
//     ProcessData --> Executing: Continue processing
//     Executing --> ReturnSuccess: All done
//     Executing --> ReturnError: Error occurred
//     ReturnSuccess --> [*]
//     ReturnError --> [*]
// ```
//
// ### Host System Implementation
//
// The host system is responsible for executing data requests. When `C4_PENDING` is returned,
// the host system should iterate through all pending requests using `c4_state_get_pending_request()`
// and execute them according to the following rules:
//
// #### Request Execution
//
// For each `data_request_t`, the host system must:
//
// 1. **Select Node**: The host system maintains a list of nodes (max 16) for each `data_request_type_t`
//    - Beacon API nodes for `C4_DATA_TYPE_BEACON_API`
//    - Ethereum RPC nodes for `C4_DATA_TYPE_ETH_RPC`
//    - Checkpointz servers for `C4_DATA_TYPE_CHECKPOINTZ`
//    - etc.
//
// 2. **Apply Filters**:
//    - Skip nodes where `node_exclude_mask & (1 << node_index)` is set
//    - Prefer nodes matching `preferred_client_type` (if set, 0 = any client)
//
// 3. **Build Request**:
//    - Use `method` field for HTTP method (`C4_DATA_METHOD_GET`, `POST`, etc.)
//    - Use `url` field for the endpoint path (if set)
//    - Use `payload` for POST body (if set, typically JSON-RPC for `C4_DATA_TYPE_ETH_RPC`)
//    - Set Content-Type and Accept headers based on `encoding`:
//      - `C4_DATA_ENCODING_JSON`: application/json
//      - `C4_DATA_ENCODING_SSZ`: application/octet-stream
//
// 4. **Execute Request**:
//    - Try the selected node
//    - On failure: try next available node (respecting exclude mask)
//    - On success: set `response` and `response_node_index`
//    - If all nodes fail: set `error`
//
// 5. **Caching**:
//    - If `ttl` is set (> 0), the response may be cached for the specified duration
//    - Cache key should include request type, URL, and payload
//
// 6. **Set Result**:
//    - **Success**: Allocate memory for `response.data`, copy data, set `response.len` and `response_node_index`
//    - **Failure**: Allocate memory for `error` string describing the failure
//    - **Important**: Both `response.data` and `error` will be freed by `c4_state_free()` - use `malloc`/`strdup`
//
// #### Example Implementation
//
// See `bindings/emscripten/src/index.ts` function `handle_request()` for a complete TypeScript implementation.
//
// ### Best Practices
//
// To minimize the number of execution cycles, developers should:
//
// - Collect all required data requests as early as possible in the execution
// - Use `TRY_ADD_ASYNC` to queue multiple requests before returning `C4_PENDING`
// - The host system should fetch all pending requests in parallel when possible
// - Cache responses according to `ttl` to avoid redundant network requests
// - Implement smart node selection (e.g., prefer faster nodes, track reliability)
//
// ### Example Usage
//
// ```c
// prover_ctx_t* ctx = c4_prover_create("eth_getBlockByNumber", "[\"latest\", false]", chain_id, C4_PROVER_FLAG_INCLUDE_CODE);
//
// // Execute prover in a loop:
// data_request_t* data_request = NULL;
// bytes_t proof = {0};
// while (true) {
//   switch (c4_prover_execute(ctx)) {
//     case C4_SUCCESS:
//       proof = bytes_dup(ctx->proof);
//       break;
//     case C4_PENDING:
//       // Fetch all pending requests (can be done in parallel)
//       while ((data_request = c4_state_get_pending_request(&ctx->state)))
//          fetch_data(data_request);
//       break;
//     case C4_ERROR:
//       printf("Error: %s\n", ctx->state.error);
//       break;
//   }
// }
// c4_prover_free(ctx);
// ```
//
// ### Macros for Async Control Flow
//
// The `TRY_ASYNC` family of macros simplifies error handling and control flow:
//
// - `TRY_ASYNC(fn)`: Execute function, return immediately if not C4_SUCCESS
// - `TRY_ADD_ASYNC(status, fn)`: Queue multiple requests, only fail on C4_ERROR
// - `TRY_2_ASYNC(fn1, fn2)`: Execute two functions in parallel
// - `TRY_ASYNC_FINAL(fn, cleanup)`: Always run cleanup regardless of result
// - `TRY_ASYNC_CATCH(fn, cleanup)`: Run cleanup only on failure
//
// These macros handle the repetitive pattern of checking status codes and allow
// the developer to focus on the business logic.

// Constants for state management
#define C4_BYTES32_SIZE     32  ///< Size of a 32-byte hash/identifier
#define C4_MAX_NODES        16  ///< Maximum number of nodes that can be tracked in node_exclude_mask
#define C4_MAX_MOCKNAME_LEN 100 ///< Maximum length of mock request names in test mode

/**
 * Defines the type of data source for a request.
 */
typedef enum {
  C4_DATA_TYPE_BEACON_API  = 0, ///< Request is handled by the Beacon API
  C4_DATA_TYPE_ETH_RPC     = 1, ///< Request is handled by the Ethereum RPC
  C4_DATA_TYPE_REST_API    = 2, ///< Request is handled by a generic REST API
  C4_DATA_TYPE_INTERN      = 3, ///< Request is handled internally within the prover server
  C4_DATA_TYPE_PROVER      = 4, ///< Request is handled by the prover server
  C4_DATA_TYPE_CHECKPOINTZ = 5, ///< Request is handled by a checkpointz server
  C4_DATA_TYPE_CACHE       = 6  ///< In-process snapshot of locally cached data; `id` identifies the entry, `response` carries the cached bytes (no I/O)

} data_request_type_t;

/**
 * Defines the encoding format for request/response data.
 */
typedef enum {
  C4_DATA_ENCODING_JSON = 0, ///< Data is encoded in JSON format
  C4_DATA_ENCODING_SSZ  = 1  ///< Data is encoded in SSZ (Simple Serialize) format
} data_request_encoding_t;

/**
 * HTTP methods for data requests.
 */
typedef enum {
  C4_DATA_METHOD_GET    = 0, ///< HTTP GET method
  C4_DATA_METHOD_POST   = 1, ///< HTTP POST method
  C4_DATA_METHOD_PUT    = 2, ///< HTTP PUT method
  C4_DATA_METHOD_DELETE = 3  ///< HTTP DELETE method
} data_request_method_t;

/**
 * Status codes for asynchronous operations.
 */
typedef enum {
  C4_SUCCESS = 0,  ///< Operation completed successfully
  C4_ERROR   = -1, ///< Operation failed with an error
  C4_PENDING = 2   ///< Operation is pending and requires external data
} c4_status_t;

/**
 * Response size threshold (bytes) at which response validation is offloaded to
 * a worker thread by the HTTP server.
 *
 * A batch that contains at least one response of this size or larger is
 * validated entirely in one worker thread, including the shorter responses
 * of that batch. A batch of only shorter responses stays on the libuv event
 * loop, because scheduling a worker would cost more than the check itself.
 */
#define C4_RESPONSE_VALIDATE_INLINE_MAX 30000u

/** Forward declaration so the validator typedef can refer to the request. */
struct data_request;

/**
 * Optional validator callback attached to a `data_request_t`.
 *
 * Invoked by the host (or the request-producing helper as a fallback) once a
 * response has arrived. Contract:
 *
 * - On success set `req->validated = true` and leave `req->response` intact.
 * - On a hard failure call `c4_data_request_reject`. That covers a schema/SSZ
 *   mismatch and a body that is not a JSON object (or whose tokens do not
 *   parse) when the validator expects a JSON-RPC envelope. The call frees
 *   `req->response`. Any `json_t`
 *   previously parsed out of that buffer (for example the `result` view from
 *   `c4_send_eth_rpc`) is then invalid and must not be read after the caller
 *   returns `C4_ERROR`. `req->response.data`, when non-NULL, must come from a
 *   `safe_malloc`-family allocator (`bytes_dup`, the HTTP client buffer, SSZ
 *   output).
 * - On a well-formed non-result response (JSON-RPC `error`, `result: null`,
 *   missing `result`) the callback MUST leave both `response` and `validated`
 *   untouched so the request-producing helper can still decide to retry.
 *
 * The callback is intentionally restricted to the request itself (no
 * `prover_ctx_t`) so it can safely run from a worker thread without touching
 * prover-local state.
 *
 * @param req the request whose `response` should be validated
 */
typedef void (*data_request_validate_fn)(struct data_request* req);

/**
 * Represents a single asynchronous data request in the state machine.
 *
 * This structure encapsulates all information needed to make, track, and retry
 * external data requests. Requests can be to various data sources (Beacon API,
 * Eth RPC, etc.) and support retry logic with node exclusion.
 */
typedef struct data_request {
  chain_id_t               chain_id;              ///< The blockchain chain ID for this request. The creator copies it from the prover, verifier, or RPC context. For `C4_DATA_TYPE_ETH_RPC` the host selects the RPC list for this chain. `0` means the creator did not set it and is not a valid routing key.
  data_request_type_t      type;                  ///< Type of data source (Beacon API, Eth RPC, etc.)
  data_request_encoding_t  encoding;              ///< Encoding format for request/response (JSON or SSZ)
  char*                    url;                   ///< URL endpoint for the request (may be NULL for RPC)
  data_request_method_t    method;                ///< HTTP method to use (GET, POST, etc.)
  bytes_t                  payload;               ///< Request payload data (e.g., for POST requests)
  bytes_t                  response;              ///< Response data received from the request
  uint16_t                 response_node_index;   ///< Index of the node that responded with the result
  uint16_t                 node_exclude_mask;     ///< Bitlist marking nodes to exclude when retrying (bit 0 = index 0, max 16 nodes)
  uint32_t                 preferred_client_type; ///< Preferred beacon client type bitmask (0 = any client)
  char*                    error;                 ///< Error message if request failed (NULL if no error)
  struct data_request*     next;                  ///< Pointer to next request in linked list
  bytes32_t                id;                    ///< Unique identifier for this request (32-byte hash)
  uint32_t                 ttl;                   ///< Cache time-to-live in seconds (0 = not cacheable). Used server-side to cache the response (e.g. memcached) and forwarded by hosts as a `Cache-Control: max-age=<n>` request header so a shared cache/CDN never returns a response older than this bound (e.g. short bound for `latest` block proofs).
  uint32_t                 delay;                 ///< Milliseconds the host must wait before (re-)executing this request (0 = no delay). Used for delayed same-node retries (e.g. oblivious node warm-up, or an Arbitrum header the feed already signed but the execution node has not imported). The HTTP server waits on a libuv timer and does not block its event loop. Bindings and the CLI sleep before issuing the request.
  uint16_t                 retry_count;           ///< Number of delayed *same-node* retries already performed (see `c4_state_retry_after`); managed by the chain module, not the host
  bool                     validated;             ///< Whether the response has been validated
  data_request_validate_fn validate;              ///< Optional response validator; NULL = no offload candidate. Request producers set this to the same schema/SSZ check they would otherwise run inline, so the HTTP server can offload large validations to a worker thread. See `data_request_validate_fn` for the full contract.
  const uint8_t*           result_src;            ///< `response.data` the cached result position below was taken from (NULL = nothing cached). The position is only used while `response.data` is still this buffer.
  uint32_t                 result_offset;         ///< Offset of the JSON-RPC `result` value within `response`, stored by the first walk over the envelope so the following prover passes do not scan a large response again. Only valid while `result_src` matches.
  uint32_t                 result_len;            ///< Length of the JSON-RPC `result` value in bytes (0 = nothing cached)
} data_request_t;

/**
 * Global state container for asynchronous operations.
 *
 * Contains all pending data requests and accumulated error messages.
 * Used by the async state machine to track operations that require
 * external data.
 */
typedef struct c4_state {
  data_request_t* requests; ///< Linked list of data requests (NULL if no requests)
  char*           error;    ///< Accumulated error messages (NULL if no errors)
} c4_state_t;

/**
 * Frees all resources associated with a state object.
 *
 * Releases all memory allocated for data requests, URLs, payloads, responses,
 * and error messages. Safe to call with partially initialized state objects.
 *
 * @param state Pointer to the state object to free
 */
void c4_state_free(c4_state_t* state);

/**
 * Frees all resources associated with a data request.
 *
 * Releases all memory allocated for the request URL, error message, payload, and response.
 * Safe to call with partially initialized requests.
 * Only use it if this is not associated with a state object, since it will not free the request from the state object.
 *
 * @param req Pointer to the request to free
 */
void c4_request_free(data_request_t* req);

/**
 * Rejects a `data_request_t` response from a validator callback.
 *
 * Frees `req->response` (if any) and sets `req->error` to a freshly allocated
 * copy of `error`. Existing `req->error` is replaced. `req->validated` is left
 * at `false`. Safe to call from a worker thread because it only touches the
 * request itself.
 *
 * Use this from `data_request_validate_fn` implementations when the response
 * is structurally invalid (schema or SSZ check failed) and must not be
 * consumed. For a non-result response (JSON-RPC `error`, `result: null`,
 * missing `result`) do NOT call this helper: leave `response` intact so the
 * request-producing helper can still decide to retry.
 *
 * @param req the request to reject (ignored if NULL)
 * @param error human-readable error message; copied internally
 */
void c4_data_request_reject(data_request_t* req, const char* error);

/**
 * Bit positions for `flags` passed to `c4_append_prover_request_props`.
 * Must stay in sync with `prover_flag_types_t` in `prover.h`.
 */
#define C4_PROVER_REQ_FLAG_INCLUDE_CODE      (1u << 0)
#define C4_PROVER_REQ_FLAG_ZK_PROOF          (1u << 7)
#define C4_PROVER_REQ_FLAG_LOGS_COMPLETENESS (1u << 12)

/** A cached batch poster older than this is omitted from the prover request. */
#define C4_BATCH_POSTER_MAX_AGE_MS (24ull * 60ull * 60ull * 1000ull)

/**
 * Appends common remote-prover JSON fields to an open object (after `method` / `params`).
 *
 * Writes: `,"version"`, optional `,"c4"`, optional `zk_proof`, `include_code`, `signers`,
 * optional `last_block_hash` and, for Arbitrum, optional `batch_poster`. Caller must
 * finish the JSON object with `}`.
 *
 * @param payload growable buffer; current content must not include the closing `}`
 * @param client_state pre-captured snapshot of the chain's client_state; pass `NULL_BYTES`
 *                    to fall back to `c4_get_client_state` of the L1 chain (legacy behaviour)
 * @param chain_id client chain. The `c4` fallback uses `c4_get_l1_chain_id_for_l2`. Arbitrum
 *                 also reads `batch_poster_<chain_id>` and appends it while
 *                 `now_ms - timestamp <= C4_BATCH_POSTER_MAX_AGE_MS` (or the timestamp lies after `now_ms`)
 * @param flags bitmask using `C4_PROVER_REQ_FLAG_*` (same bit layout as `prover_flags_t`)
 * @param witness_key witness bytes for `signers` (may be `NULL_BYTES`)
 * @param last_block_hash 32-byte hash of the newest execution block header the client has
 *                        verified and cached; allows the prover to omit the block proof
 *                        (`blockHash` union variant). Pass `NULL_BYTES` to omit the field.
 * @param now_ms the caller's time in Unix milliseconds (the request's `now_ms`), compared with
 *               the batch poster's timestamp; this function reads no clock itself
 */
void c4_append_prover_request_props(buffer_t* payload, bytes_t client_state, chain_id_t chain_id, uint32_t flags, bytes_t witness_key, bytes_t last_block_hash, uint64_t now_ms);

/**
 * Finds a data request by its unique identifier.
 *
 * Performs a linear search through the request list to find a request
 * with the matching 32-byte ID.
 *
 * @param state Pointer to the state object
 * @param id 32-byte identifier to search for
 * @return Pointer to the matching request, or NULL if not found
 */
data_request_t* c4_state_get_data_request_by_id(c4_state_t* state, bytes32_t id);

/**
 * Finds a data request whose `response` pointer matches the given bytes.
 *
 * Used to attach `validated` to the request that produced a consumed buffer
 * without changing every consume-function signature.
 *
 * @param state Pointer to the state object
 * @param response Response bytes (matched by `data` pointer, not contents)
 * @return Pointer to the matching request, or NULL if not found
 */
data_request_t* c4_state_get_data_request_by_response(c4_state_t* state, bytes_t response);

/**
 * Gets a `C4_DATA_TYPE_CACHE` snapshot from the request list.
 *
 * Walks the request list and matches only `C4_DATA_TYPE_CACHE` entries with a
 * non-empty `response`. A real I/O request that happens to share the same `id`
 * is skipped (unlike `c4_state_get_data_request_by_id`, which returns the first
 * id match regardless of type).
 *
 * @param state Pointer to the state object
 * @param key 32-byte identifier to search for
 * @return The cached bytes, or `NULL_BYTES` if not found
 */
bytes_t c4_state_cache_get(c4_state_t* state, bytes32_t key);

/**
 * Stores a `C4_DATA_TYPE_CACHE` snapshot in the request list.
 *
 * Replaces the response of an existing cache entry with the same `id`. If the
 * `id` belongs to a non-cache request, a new cache entry is appended at the
 * end of the list instead of overwriting the I/O request. Appending keeps
 * `c4_state_get_data_request_by_id` pointing at the I/O request (first match).
 * Callers that want the snapshot must use `c4_state_cache_get`.
 *
 * Ownership of `value.data` transfers to the state (freed by `c4_state_free`).
 *
 * @param state Pointer to the state object
 * @param key 32-byte identifier to store the value under
 * @param value The value to store
 * @return The stored value
 */
bytes_t c4_state_cache_set(c4_state_t* state, bytes32_t key, bytes_t value);

/**
 * Finds a data request by its URL.
 *
 * Performs a linear search through the request list to find a request
 * with the matching URL string.
 *
 * @param state Pointer to the state object
 * @param url URL string to search for
 * @return Pointer to the matching request, or NULL if not found
 */
data_request_t* c4_state_get_data_request_by_url(c4_state_t* state, char* url);

/**
 * Checks if a request is still pending.
 *
 * A request is considered pending if it has no error and no response data yet.
 *
 * @param req Pointer to the request to check
 * @return true if pending, false if completed or failed
 */
bool c4_state_is_pending(data_request_t* req);

/**
 * Schedules a delayed retry of a request on the **same** node.
 *
 * Unlike `RETRY_REQUEST`, this does **not** set `node_exclude_mask`: the request
 * is meant to hit the same endpoint again after a short pause (e.g. an oblivious
 * TEE node that needs a few seconds to make the requested state available).
 *
 * On success the response and error are cleared, `delay` is set and
 * `retry_count` is incremented, so the host re-executes the request after
 * waiting `delay_ms` milliseconds. The retry budget is bounded by `max_retries`
 * to avoid endless loops.
 *
 * ```c
 * if (eth_is_oblivious_unavailable(response) &&
 *     !c4_state_retry_after(req, eth_oblivious_retry_delay(req->chain_id, req->retry_count), ETH_OBLIVIOUS_MAX_RETRIES))
 *   THROW_ERROR("oblivious node did not provide the proof in time");
 * ```
 *
 * @param req Pointer to the request to retry
 * @param delay_ms Milliseconds the host should wait before re-executing
 * @param max_retries Maximum number of delayed retries allowed
 * @return `true` if a retry was scheduled, `false` if the retry budget is exhausted
 */
bool c4_state_retry_after(data_request_t* req, uint32_t delay_ms, uint16_t max_retries);

/**
 * Builds a 32-byte request id bound to one chain.
 *
 * The chain id is prefixed to `material` before hashing, so the same payload
 * on two chains does not share one `data_request_t`. `material` is not modified.
 *
 * @param out 32-byte id written by this function
 * @param chain_id chain that owns the request
 * @param material payload or URL that identifies the request on that chain
 */
void c4_chain_request_id(bytes32_t out, chain_id_t chain_id, bytes_t material);

/**
 * Adds a new data request to the state.
 *
 * Automatically generates a unique ID for the request if not already set
 * (hash of payload or URL). Adds the request to the front of the linked list.
 *
 * @param state Pointer to the state object
 * @param data_request Pointer to the request to add (ownership transfers to state)
 */
void c4_state_add_request(c4_state_t* state, data_request_t* data_request);

/**
 * Gets the first pending request from the state.
 *
 * Searches through the request list and returns the first request that
 * is still pending (has no error and no response).
 *
 * @param state Pointer to the state object
 * @return Pointer to the first pending request, or NULL if none pending
 */
data_request_t* c4_state_get_pending_request(c4_state_t* state);

/**
 * Adds an error message to the state.
 *
 * Appends the error message to any existing error messages, separated by newlines.
 * Handles NULL error parameter gracefully by using a generic message.
 *
 * @param state Pointer to the state object
 * @param error Error message to add (can be NULL)
 * @return Always returns C4_ERROR
 */
c4_status_t c4_state_add_error(c4_state_t* state, const char* error);

/**
 * Moves all pending data requests from `src` to `dst`.
 *
 * Appends `dst`'s existing request list to the tail of `src`'s request list and then
 * transfers ownership of the resulting list to `dst`. `src->requests` is set to NULL.
 * Use this when forwarding requests from a temporary sub-context (e.g. a nested
 * `verify_ctx_t` used for PAP sub-proofs) to its parent so the host can fulfil them.
 *
 * No-op when `src->requests` is NULL.
 *
 * @param dst Destination state (receives the merged request list)
 * @param src Source state (request list is detached)
 */
void c4_state_take_requests(c4_state_t* dst, c4_state_t* src);

/**
 * **TRY_ASYNC(fn)** - Executes an async function and returns early if not successful.
 *
 * This macro is used to chain asynchronous operations. If the function
 * returns anything other than C4_SUCCESS (i.e., C4_ERROR or C4_PENDING),
 * the current function returns immediately with that status.
 *
 * @param fn Function call that returns c4_status_t
 *
 * ```c
 * TRY_ASYNC(fetch_block_header(ctx, block_number));
 * TRY_ASYNC(validate_block_header(ctx));
 * ```
 */
#define TRY_ASYNC(fn)                      \
  do {                                     \
    c4_status_t state = fn;                \
    if (state != C4_SUCCESS) return state; \
  } while (0)

/**
 * **TRY_AS_L1(fn)** - Runs `fn` with `ctx->chain_id` set to the L1 of the current chain.
 *
 * Saves `ctx->chain_id`, sets it to `c4_get_l1_chain_id_for_l2`, evaluates `fn`, and restores
 * the saved id before doing anything else. The restore happens on every path, including
 * `C4_PENDING` and `C4_ERROR`. A chain that is its own L1 is left unchanged.
 *
 * `ctx` must be in scope and point at a context with a `chain_id` field (`verify_ctx_t` or
 * `prover_ctx_t`). A status other than `C4_SUCCESS` returns from the enclosing function,
 * same as `TRY_ASYNC`.
 *
 * @param fn function call that returns `c4_status_t`
 *
 * ```c
 * TRY_AS_L1(c4_verify_block(ctx, l1_proof, &header, hash));
 * ```
 */
#define TRY_AS_L1(fn)                                                      \
  do {                                                                     \
    chain_id_t saved_chain_id = ctx->chain_id;                             \
    ctx->chain_id             = c4_get_l1_chain_id_for_l2(saved_chain_id); \
    c4_status_t status        = fn;                                        \
    ctx->chain_id             = saved_chain_id;                            \
    if (status != C4_SUCCESS) return status;                               \
  } while (0)

/**
 * **TRY_ADD_ASYNC(status, fn)** - Executes an async function but continues unless an error occurs.
 *
 * This macro is used when you want to create multiple async requests in parallel.
 * It updates the status variable to C4_PENDING if the function is pending, but
 * only returns immediately on C4_ERROR. This allows multiple requests to be
 * queued before returning.
 *
 * @param status Variable to store the cumulative status (should be c4_status_t)
 * @param fn Function call that returns c4_status_t
 *
 * ```c
 * c4_status_t status = C4_SUCCESS;
 * TRY_ADD_ASYNC(status, fetch_block_header(ctx, block1));
 * TRY_ADD_ASYNC(status, fetch_block_header(ctx, block2));
 * return status; // Returns C4_PENDING if any request is pending
 * ```
 */
#define TRY_ADD_ASYNC(status, fn)            \
  do {                                       \
    c4_status_t state = fn;                  \
    if (state == C4_ERROR) return C4_ERROR;  \
    if (state == C4_PENDING) status = state; \
  } while (0)

/**
 * **TRY_2_ASYNC(fn1, fn2)** - Executes two async functions in parallel and returns first non-success status.
 *
 * Both functions are executed before checking results, allowing them to potentially
 * run in parallel. Returns the first non-success status encountered.
 *
 * @param fn1 First function call that returns c4_status_t
 * @param fn2 Second function call that returns c4_status_t
 *
 * ```c
 * TRY_2_ASYNC(
 *   fetch_block_header(ctx, block_number),
 *   fetch_state_root(ctx, block_number)
 * );
 * ```
 */
#define TRY_2_ASYNC(fn1, fn2)                \
  do {                                       \
    c4_status_t state1 = fn1;                \
    c4_status_t state2 = fn2;                \
    if (state1 != C4_SUCCESS) return state1; \
    if (state2 != C4_SUCCESS) return state2; \
  } while (0)

/**
 * **TRY_ASYNC_FINAL(fn, final)** - Executes an async function and always runs a cleanup statement.
 *
 * The final statement is always executed regardless of whether the function
 * succeeds or fails. This is useful for cleanup operations that must happen
 * in all cases.
 *
 * @param fn Function call that returns c4_status_t
 * @param final Statement to always execute (e.g., cleanup code)
 *
 * ```c
 * TRY_ASYNC_FINAL(
 *   process_data(ctx, temp_buffer),
 *   safe_free(temp_buffer)
 * );
 * ```
 */
#define TRY_ASYNC_FINAL(fn, final)         \
  do {                                     \
    c4_status_t state = fn;                \
    final;                                 \
    if (state != C4_SUCCESS) return state; \
  } while (0)

/**
 * **TRY_ASYNC_CATCH(fn, cleanup)** - Executes an async function and runs cleanup only on failure.
 *
 * If the function returns anything other than C4_SUCCESS, the cleanup
 * statement is executed before returning the error status. This is useful
 * for error-path-only cleanup.
 *
 * @param fn Function call that returns c4_status_t
 * @param cleanup Statement to execute only on error
 *
 * ```c
 * TRY_ASYNC_CATCH(
 *   allocate_and_process(ctx),
 *   safe_free(ctx->temp_data)
 * );
 * ```
 */
#define TRY_ASYNC_CATCH(fn, cleanup) \
  do {                               \
    c4_status_t state = fn;          \
    if (state != C4_SUCCESS) {       \
      cleanup;                       \
      return state;                  \
    }                                \
  } while (0)

/**
 * Helper function to set the error message safely, handling memory ownership.
 * This avoids "use after free" issues in macros where the old error is read
 * while formulating the new one.
 */
static inline c4_status_t c4_state_set_error_msg(c4_state_t* state, char* msg) {
  if (state->error) safe_free(state->error);
  state->error = msg;
  return C4_ERROR;
}

/**
 * **THROW_ERROR(msg)** - Adds an error message to the state and returns C4_ERROR.
 *
 * This is a convenience macro for error handling that assumes a context
 * variable named 'ctx' with a 'state' field exists in scope.
 *
 * @param msg Error message string
 *
 * ```c
 * if (invalid_input) {
 *   THROW_ERROR("Invalid block number");
 * }
 * ```
 */
#define THROW_ERROR(msg) return c4_state_add_error(&ctx->state, msg)

/**
 * **THROW_ERROR_WITH(fmt, ...)** - Formats and adds an error message to the state and returns C4_ERROR.
 *
 * This macro allows printf-style formatting of error messages. The fmt parameter
 * MUST be a string literal (not a variable) due to compile-time string concatenation.
 * If fmt were a variable, compilation would fail, preventing format string vulnerabilities.
 *
 * @param fmt Format string (MUST be a string literal, e.g., "Error: %d")
 * @param ... Format arguments
 *
 * @warning The fmt parameter must be a compile-time string literal. Using a variable
 *          will result in a compilation error. This is a security feature.
 *
 * ```c
 * // CORRECT - string literal:
 * THROW_ERROR_WITH("Invalid block number: %u", block_num);
 *
 * // WRONG - will not compile:
 * char* msg = "Invalid block number: %u";
 * THROW_ERROR_WITH(msg, block_num);  // Compilation error!
 * ```
 */
#define THROW_ERROR_WITH(fmt, ...) \
  return c4_state_set_error_msg(&ctx->state, bprintf(NULL, "%s" fmt, ctx->state.error ? ctx->state.error : "", ##__VA_ARGS__))

/**
 * Static inline helpers for JSON validation macros to avoid static analyzer warnings.
 * These functions handle memory ownership of the validation error string.
 */
static inline c4_status_t c4_check_json_inline(c4_state_t* state, json_t val, const char* def, const char* prefix) {
  char* err = (char*) json_validate(val, def, prefix);
  if (err) return c4_state_set_error_msg(state, err);
  return C4_SUCCESS;
}

static inline c4_status_t c4_check_json_cached_inline(c4_state_t* state, json_t val, const char* def, const char* prefix) {
  char* err = (char*) json_validate_cached(val, def, prefix);
  if (err) return c4_state_set_error_msg(state, err);
  return C4_SUCCESS;
}

static inline bool c4_check_json_verify_inline(c4_state_t* state, bool* success, json_t val, const char* def, const char* prefix) {
  char* err = (char*) json_validate(val, def, prefix);
  if (err) {
    c4_state_set_error_msg(state, err);
    if (success) *success = false;
    return false;
  }
  return true;
}

static inline bool c4_check_json_verify_cached_inline(c4_state_t* state, bool* success, json_t val, const char* def, const char* prefix) {
  char* err = (char*) json_validate_cached(val, def, prefix);
  if (err) {
    c4_state_set_error_msg(state, err);
    if (success) *success = false;
    return false;
  }
  return true;
}

/**
 * **CHECK_JSON(val, def, error_prefix)** - Validates JSON data against a definition and returns on error.
 *
 * This macro validates JSON structure and returns C4_ERROR if validation fails.
 * Assumes a context variable named 'ctx' with a 'state' field exists in scope.
 *
 * @param val JSON value to validate
 * @param def JSON definition/schema to validate against
 * @param error_prefix String prefix for error messages
 *
 * ```c
 * CHECK_JSON(response_json, block_header_def, "Block header");
 * ```
 */
#define CHECK_JSON(val, def, error_prefix)                                                        \
  do {                                                                                            \
    if (c4_check_json_inline(&ctx->state, val, def, error_prefix) != C4_SUCCESS) return C4_ERROR; \
  } while (0)

/**
 * **CHECK_JSON_CACHED(val, def, error_prefix)** - Cached JSON validation for large payloads.
 *
 * Uses json_validate_cached() which skips validation if the same payload+schema
 * was recently validated successfully.
 */
#define CHECK_JSON_CACHED(val, def, error_prefix)                                                        \
  do {                                                                                                   \
    if (c4_check_json_cached_inline(&ctx->state, val, def, error_prefix) != C4_SUCCESS) return C4_ERROR; \
  } while (0)

/**
 * **CHECK_JSON_VERIFY(val, def, error_prefix)** - Validates JSON data and sets verification failure on error.
 *
 * Similar to CHECK_JSON but used in verification context. Sets ctx->success
 * to false and returns false instead of C4_ERROR.
 *
 * @param val JSON value to validate
 * @param def JSON definition/schema to validate against
 * @param error_prefix String prefix for error messages
 *
 * ```c
 * CHECK_JSON_VERIFY(proof_json, proof_def, "Proof structure");
 * ```
 */
#define CHECK_JSON_VERIFY(val, def, error_prefix)                                                       \
  do {                                                                                                  \
    if (!c4_check_json_verify_inline(&ctx->state, &ctx->success, val, def, error_prefix)) return false; \
  } while (0)

/**
 * **CHECK_JSON_VERIFY_CACHED(val, def, error_prefix)** - Cached variant for verification codepaths.
 */
#define CHECK_JSON_VERIFY_CACHED(val, def, error_prefix)                                                       \
  do {                                                                                                         \
    if (!c4_check_json_verify_cached_inline(&ctx->state, &ctx->success, val, def, error_prefix)) return false; \
  } while (0)

/**
 * **RETRY_REQUEST(req)** - Marks current node as excluded and retries the request.
 *
 * This macro is used to retry a failed request with a different node.
 * It excludes the node that just responded by setting the corresponding
 * bit in the node_exclude_mask, clears the response, and returns C4_PENDING
 * to trigger a retry.
 *
 * @param req Pointer to the data_request_t to retry
 *
 * @note Only nodes with index < C4_MAX_NODES (16) can be excluded.
 *       Higher indices are ignored for safety.
 *
 * ```c
 * if (response_invalid) {
 *   RETRY_REQUEST(req);
 * }
 * ```
 */
#define RETRY_REQUEST(req)                                                                                                                                                                    \
  do {                                                                                                                                                                                        \
    if (req->response_node_index < C4_MAX_NODES)                                                                                                                                              \
      req->node_exclude_mask |= (1 << req->response_node_index);                                                                                                                              \
    log_warn("   [retry] request (%s) returned invalid response (%r) from node index=%d, retrying", c4_req_info(req->type, req->url, req->payload), req->response, req->response_node_index); \
    safe_free(req->response.data);                                                                                                                                                            \
    req->response   = NULL_BYTES;                                                                                                                                                             \
    req->result_len = 0;                                                                                                                                                                      \
    req->validated  = false;                                                                                                                                                                  \
    return C4_PENDING;                                                                                                                                                                        \
  } while (0)

#ifdef TEST
/**
 * Generates a mock filename for a request (test mode only).
 *
 * Creates a sanitized filename based on the request URL or payload,
 * suitable for storing mock responses. Characters that are invalid
 * in filenames are replaced with underscores.
 *
 * @param req Pointer to the data request
 * @return Allocated string with the mock filename (caller must free)
 *
 * **Note:** Only available when compiled with TEST flag.
 */
char* c4_req_mockname(data_request_t* req);
#endif

#ifdef __cplusplus
}
#endif

#endif
