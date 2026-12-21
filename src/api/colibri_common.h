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

#ifndef colibri_common_h__
#define colibri_common_h__

#ifdef __cplusplus
extern "C" {
#endif

#ifdef PROVER
#include "prover.h"
#endif
#include "verify.h"
#include <stdbool.h>
#include <stdint.h>

#ifndef PROVER
// Built without the prover (`PROVER=OFF`): the RPC context only verifies
// proofs fetched from a remote prover and never creates a prover context.
// The types keep the layout of `c4_rpc_ctx_t` the same in both builds.
// The flags sent to a remote prover are the prover's own (`prover_flags.h` has no dependencies).
#include "../prover/prover_flags.h"
typedef struct c4_prover_ctx_s prover_ctx_t; ///< opaque; always NULL without the prover
#endif

/* ── Standalone checkpoint setter (chain-global, not per-context) ── */

/**
 * Sets a trusted checkpoint for a chain (context-independent).
 *
 * Parses a hex checkpoint string and stores it globally for the chain.
 * This must be called before verification if the host has a known checkpoint.
 * For an L2 that settles on L1 (EEZ, Arbitrum One) the checkpoint is stored for the L1 chain
 * (`c4_get_l1_chain_id_for_l2(chain_id)`).
 *
 * @param chain_id target chain ID
 * @param checkpoint_hex hex string with "0x" prefix (66 chars total, e.g. "0xabcd...")
 */
void c4_set_checkpoint(chain_id_t chain_id, const char* checkpoint_hex);

/**
 * Clears all in-process caches used by the prover and verifier.
 *
 * Intended for test isolation when several fixtures share one process
 * (language bindings). Must not run concurrently with `c4_prover_execute`
 * / `rpc()`: the global prover cache has no mutex. Persistent storage
 * (`states_*`, `sync_*`, `header_tags_*`, `headers_*`) is left untouched
 * so the host can still seed the next fixture from disk.
 *
 * Currently resets: EL header cache, prover header-tag cache (`latest` /
 * `safe` / `finalized`), PAP tx cache, ETH tx-index cache, and idle
 * entries of the global prover cache.
 */
void c4_reset_caches(void);

/**
 * Registers a chain configuration at runtime from a JSON blob.
 *
 * The JSON must be an object with a `"chain_type"` selector plus the fields
 * required by that chain-type's registration handler. See
 * [`colibri.h`](colibri.h) for the full schema and examples; the shared
 * declaration is mirrored here so Emscripten / Node.js bindings can call
 * `c4_configure_chain` without pulling in the public ABI header.
 *
 * @param conf JSON object as C string
 * @return `NULL` on success; otherwise a dynamically allocated error message
 *         the caller must free with `free()`.
 */
char* c4_configure_chain(const char* conf);

/**
 * RPC context phases for the unified execution flow.
 */
typedef enum {
  RPC_PHASE_INIT,          ///< Initial phase: method type not yet determined
  RPC_PHASE_FORK_SCHEDULE, ///< Awaiting Beacon-API `/eth/v1/config/fork_schedule` response before INIT proceeds
  RPC_PHASE_PROVING,       ///< Prover is active, waiting for proof
  RPC_PHASE_VERIFYING,     ///< Verifier is active, verifying proof
  RPC_PHASE_RPC,           ///< Forwarding an unproofable request as data_request_t
  RPC_PHASE_DONE           ///< Terminal: result or error available
} c4_rpc_phase_t;

/**
 * Tracks a local prover fulfilling a C4_DATA_TYPE_PROVER request emitted
 * by the verifier (e.g. PAP proofCall). Only one is active at a time.
 */
typedef struct {
  data_request_t* request; ///< borrowed pointer into verifier.state.requests, or into prover->state.requests while the main prover runs
  prover_ctx_t*   ctx;     ///< owned prover context
} request_prover_t;

/**
 * Prover mode controlling how proofs are generated and verified.
 */
typedef enum {
  C4_PROVER_MODE_LOCAL        = 0, ///< proof built locally (requires Beacon API + execution client); no remote prover is used, a proof of another chain the prover needs (L1 proof of an L2 that settles on L1) is built locally as well
  C4_PROVER_MODE_REMOTE       = 1, ///< proof fetched entirely from remote prover server
  C4_PROVER_MODE_HYBRID       = 2, ///< header proof from remote server, execution data from RPC provider
  C4_PROVER_MODE_PROXY        = 3, ///< like remote; client sends RPC/Beacon URLs in proof request (prover server)
  C4_PROVER_MODE_LIGHT_CLIENT = 4, ///< like hybrid; host may prefetch headers (same flags as hybrid in core)
} c4_prover_mode_t;

/**
 * Unified RPC context that manages the full lifecycle of an RPC request:
 * method type determination, proof generation (local or remote), and verification.
 */
typedef struct {
  char*             method;
  char*             params;
  chain_id_t        chain_id;
  prover_flags_t    prover_flags;
  verify_flags_t    verify_flags;
  c4_rpc_phase_t    phase;
  method_type_t     method_type;
  c4_prover_mode_t  prover_mode;

  prover_ctx_t*   prover;
  verify_ctx_t    verifier;
  bytes_t         proof;
  bool            proof_owned;

  c4_state_t      rpc_state;
  char*           error;

  bytes_t         witness_keys;

  /** Comma-separated URLs for `C4_PROVER_MODE_PROXY` (owned; appended to remote proof JSON as `rpc` / `beacon` arrays). */
  char* proxy_rpc_urls;
  char* proxy_beacon_urls;

  request_prover_t* request_prover; ///< active local prover for a verifier-emitted PROVER request (NULL if idle); while the proof is built locally also for a PROVER request of the main prover (proof of another chain, e.g. the L1 proof an EEZ rollup needs; not in hybrid and light-client mode)

  /**
   * Snapshot of `client_state` taken once in `RPC_PHASE_INIT` (owned).
   *
   * Both the main prover and any verifier-issued sub-provers reuse this
   * snapshot so the entire request lifecycle observes a consistent view -
   * even if the underlying storage advances while the request is in flight.
   */
  bytes_t client_state;

  /**
   * Linked list of chain-specific cache snapshots (owned, optional).
   *
   * Filled by `c4_init_rpc_ctx` in `RPC_PHASE_INIT` and transferred to
   * `verifier.state.requests` when the verifier starts. After transfer this
   * pointer is `NULL`. Each entry has `type = C4_DATA_TYPE_CACHE` and uses
   * `id` (32 bytes) as its lookup key (e.g. blockhash for OP cached EPs).
   */
  data_request_t* snapshots;

  /**
   * Lower bound for `block.timestamp` on `"latest"` requests (Unix seconds).
   *
   * The binding sets this to `now - max_latest_age_seconds` using the
   * platform-native wallclock; the value is forwarded 1:1 to
   * `verify_ctx_t.min_latest_block_ts` when the verifier starts. `0`
   * disables the freshness check.
   */
  uint64_t min_latest_block_ts;

  /**
   * Maximum age of the block of a `"latest"` request in seconds, relative to `now_ms` (`0`
   * disables). Forwarded to `verify_ctx_t.max_latest_age`; the verifier computes the bound
   * `now_ms / 1000 - max_latest_age` when it checks, so it does not matter whether the age
   * or the time is set first.
   */
  uint64_t max_latest_age;

  /**
   * "Now" of this request (Unix milliseconds): read once from `c4_now_ms` by
   * `c4_rpc_ctx_create`, or set by the host with `c4_rpc_ctx_set_now_ms`. Every time
   * comparison of the request uses it: the fork-schedule TTL, the batch poster's age in a
   * prover request, and, forwarded to `verify_ctx_t.now_ms`, all checks of the verifier. A
   * slow answer is therefore still checked against the time the request started.
   */
  uint64_t now_ms;
} c4_rpc_ctx_t;

/**
 * Creates a new unified RPC context.
 *
 * In a build without the prover (`PROVER=OFF`) only `C4_PROVER_MODE_REMOTE` and
 * `C4_PROVER_MODE_PROXY` are accepted: a context in another mode ends with an error on
 * its first step, and a failed remote proof ends the context with an error instead of
 * falling back to a local proof.
 *
 * In a build with the prover, `VERIFY_FLAG_NO_LOCAL_FALLBACK` in `verify_flags` gives a
 * remote or proxy context the same behaviour: a failed remote proof ends it with
 * `remote proof failed (no local proving): <error>`.
 *
 * @param method RPC method name (e.g. "eth_getBalance"). Copied internally.
 * @param params JSON array string of params. Copied internally.
 * @param chain_id target chain ID
 * @param prover_flags flags for proof generation (see `prover_flag_types_t`)
 * @param verify_flags flags for verification (see `verify_flag_t`, e.g. `VERIFY_FLAG_PAP`)
 * @param prover_mode proof generation mode (`C4_PROVER_MODE_*`, up to `C4_PROVER_MODE_LIGHT_CLIENT`)
 * @return heap-allocated context, or NULL on allocation failure
 */
c4_rpc_ctx_t* c4_rpc_ctx_create(const char* method, const char* params, chain_id_t chain_id,
                                prover_flags_t prover_flags, verify_flags_t verify_flags,
                                c4_prover_mode_t prover_mode);

/**
 * Executes one step of the unified RPC state machine.
 *
 * @param ctx the RPC context
 * @return `C4_SUCCESS`, `C4_ERROR`, or `C4_PENDING`
 */
c4_status_t c4_rpc_execute(c4_rpc_ctx_t* ctx);

/**
 * Returns a pointer to the `c4_state_t` that currently holds pending requests.
 *
 * Depending on the phase, this is the prover state, the verifier state,
 * or the `rpc_state` holding forwarded requests.
 *
 * @param ctx the RPC context
 * @return pointer to the active state, or NULL if phase is INIT or DONE
 */
c4_state_t* c4_rpc_get_state(c4_rpc_ctx_t* ctx);

/**
 * Sets witness/signer keys on the RPC context (hex-encoded).
 *
 * The keys are used for sync committee weak subjectivity signing during
 * both proving (sent to remote prover) and verification.
 *
 * @param ctx the RPC context
 * @param keys_hex hex string with "0x" prefix (e.g. "0xabcd..."), or NULL to clear
 */
void c4_rpc_ctx_set_witness_keys(c4_rpc_ctx_t* ctx, const char* keys_hex);

/**
 * Sets comma-separated RPC and Beacon API URLs for `C4_PROVER_MODE_PROXY`.
 *
 * @param ctx the RPC context
 * @param rpc_urls comma-separated HTTPS RPC endpoints, or NULL to clear
 * @param beacon_urls comma-separated Beacon API base URLs, or NULL to clear
 */
void c4_rpc_ctx_set_proxy_urls(c4_rpc_ctx_t* ctx, const char* rpc_urls, const char* beacon_urls);

/**
 * Sets the lower bound for `block.timestamp` on `"latest"` requests.
 *
 * The verifier rejects proofs whose block timestamp is older than `ts`
 * for `eth_call`, `eth_estimateGas`, and `colibri_simulateTransaction`
 * when the request uses the `"latest"` block tag. `ts == 0` disables
 * the check. Bindings typically compute `ts = now - max_age_seconds`
 * from the platform wallclock; this function itself never reads the
 * clock so the same code path works on WASM and embedded targets.
 * `c4_rpc_ctx_set_max_latest_age` sets a bound relative to the request's time instead.
 *
 * @param ctx the RPC context
 * @param ts lower bound as Unix timestamp (seconds), or `0` to disable
 */
void c4_rpc_ctx_set_min_latest_block_ts(c4_rpc_ctx_t* ctx, uint64_t ts);

/**
 * Sets the maximum age of the block of a `"latest"` request, relative to the request's
 * time (`ctx->now_ms`). The verifier checks `block.timestamp >= now_ms / 1000 - max_age_seconds`;
 * with `c4_rpc_ctx_set_min_latest_block_ts` set as well, the stricter bound applies. A request
 * time before `C4_CLOCK_MIN_PLAUSIBLE_S` (a clock that was never set) fails the check instead
 * of accepting every block. `0` disables it.
 *
 * @param ctx the RPC context
 * @param max_age_seconds the maximum age in seconds, or `0` to disable the check
 */
void c4_rpc_ctx_set_max_latest_age(c4_rpc_ctx_t* ctx, uint64_t max_age_seconds);

/**
 * Sets the time of this request (Unix milliseconds), replacing the value `c4_rpc_ctx_create`
 * read from `c4_now_ms`. A host that replays recorded traffic sets the time of the recording
 * per request, without touching the process-wide clock (`c4_set_fixed_time`), so contexts
 * with different times can run side by side. Set it before the first `c4_rpc_ctx_execute`.
 * `0` keeps the current value.
 *
 * @param ctx the RPC context
 * @param now_ms the request's time in Unix milliseconds
 */
void c4_rpc_ctx_set_now_ms(c4_rpc_ctx_t* ctx, uint64_t now_ms);

/**
 * Frees the RPC context and all owned resources.
 *
 * @param ctx the RPC context (may be NULL)
 */
void c4_rpc_ctx_free(c4_rpc_ctx_t* ctx);

/**
 * Returns whether a prover request for `method` is delegated to the remote prover
 * in hybrid mode (served via a CDN-cacheable block proof) instead of being handled
 * by the local sub-prover.
 *
 * Only block/header methods that produce immutable, CDN-cacheable proofs are
 * delegated. Internal whole-block methods such as `colibri_proofBlock` are handled
 * locally so they can reuse the prover-side header cache without exposing the
 * caller's intent (e.g. which transaction is being looked up) to the remote prover.
 *
 * @param method the JSON-RPC / internal method name (may be `NULL`)
 * @return `true` if the method is delegated to the remote prover in hybrid mode
 */
bool c4_is_remote_delegated_prover_method(const char* method);

/**
 * Parses hex-encoded witness keys and assigns them to the verify context.
 *
 * Expects `"0x"` followed by at least one 20-byte key (40 hex chars);
 * anything shorter (or NULL) is ignored. The allocated key bytes are owned
 * by the context and freed by `c4_verify_free_data()`.
 *
 * @param ctx the verify context
 * @param witness_keys_hex hex string with "0x" prefix, or NULL
 */
void c4i_verify_set_witness_keys(verify_ctx_t* ctx, const char* witness_keys_hex);

/* ── JSON serialization helpers shared by colibri.c and ems.c ── */

/**
 * Appends a single `data_request_t` as JSON object to the buffer.
 *
 * @param result output buffer
 * @param req the data request
 * @param req_ptr_as_string if true, emit `req_ptr` as a JSON string (for 64-bit safety); otherwise as number
 */
void c4i_add_data_request(buffer_t* result, data_request_t* req, bool req_ptr_as_string);

/**
 * Builds a full JSON status string from the current RPC context state.
 *
 * The caller must `free()` the returned string.
 *
 * @param ctx the RPC context
 * @param req_ptr_as_string if true, emit `req_ptr` values as JSON strings
 * @return heap-allocated JSON string
 */
char* c4_rpc_build_json_status(c4_rpc_ctx_t* ctx, bool req_ptr_as_string);

/**
 * Builds a JSON status string for a prover execution step.
 *
 * @param status the status code from `c4_prover_execute()`
 * @param state the prover state holding pending requests or error
 * @param proof_ptr pointer to proof data (used only on `C4_SUCCESS`)
 * @param proof_len length of proof data
 * @param req_ptr_as_string if true, emit `req_ptr` values as JSON strings
 * @return heap-allocated JSON string (caller must `free()`)
 */
char* c4i_build_prover_json_status(c4_status_t status, c4_state_t* state,
                                   void* proof_ptr, uint32_t proof_len,
                                   bool req_ptr_as_string);

/**
 * Builds a JSON status string for a verifier execution step.
 *
 * When `reverted` is `true` and `status` is `C4_SUCCESS`, the function emits
 * a `{"status":"revert","data":"0x..."}` payload instead of the normal
 * `{"status":"success","result":...}`. The `data` field then carries the
 * raw revert bytes (used for EIP-3668 / CCIP-Read in callers like ethers).
 *
 * @param status the status code from `c4_verify()`
 * @param state the verifier state holding pending requests or error
 * @param result the SSZ result object (used only on `C4_SUCCESS`)
 * @param reverted true if the verified call reverted (carry `result` as `data`)
 * @param req_ptr_as_string if true, emit `req_ptr` values as JSON strings
 * @return heap-allocated JSON string (caller must `free()`)
 */
char* c4i_build_verifier_json_status(c4_status_t status, c4_state_t* state,
                                     ssz_ob_t result, bool reverted,
                                     bool req_ptr_as_string);

/**
 * Decodes a proof (an SSZ `C4Request`) into JSON, without verifying it, once
 * it is checked as an SSZ object of the type its header names. Shared by
 * `c4_decode_proof()` (the C FFI) and the WASM binding's `c4w_decode_proof`,
 * which links `api` but not `api_ffi`.
 *
 * The answer is a JSON status object, as `c4_decode_proof()` documents it:
 * `{"result": <proof>}` or `{"error": "<message>"}`. Its error carries the
 * message `ssz_is_valid` reported, so the bindings can raise a meaningful
 * exception. Earlier versions returned NULL for both errors.
 *
 * @param proof the proof bytes
 * @return heap-allocated JSON status string (caller must `free()`), never NULL
 */
char* c4i_decode_proof(bytes_t proof);

#ifdef __cplusplus
}
#endif

#endif
