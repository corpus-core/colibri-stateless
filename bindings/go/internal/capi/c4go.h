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

#ifndef c4go_h__
#define c4go_h__

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// The C interface between the Go bindings and the Colibri core.
//
// It uses plain C types only, so cgo never sees `bytes_t`, `buffer_t` or `storage_plugin_t`.
// The implementation (`bindings/go/bridge/c4go.c`) is compiled against the real headers and is
// part of `libcolibri_<os>_<arch>.a`. These functions are the only global symbols of that
// archive: everything else (blst, evmone, the crypto library) is local, so it can not collide
// with the copies other Go modules such as go-ethereum link into the same program.
//
// The core keeps process-wide caches without a mutex. The caller must not run two of these
// functions at the same time.

/**
 * Reads a value from the host's storage. After a failure the current call into the core still
 * continues, but its result must not be used.
 *
 * @param key NUL-terminated storage key
 * @param data receives a buffer allocated with `malloc`, which the bridge frees
 * @param len receives the length of `data`
 * @return 1 if the key was found, otherwise 0
 */
typedef int (*c4go_storage_get_fn)(char* key, uint8_t** data, size_t* len);

/**
 * Writes a value to the host's storage. The value is only valid during the call.
 *
 * @param key NUL-terminated storage key
 * @param data the bytes to store
 * @param len the length of `data`
 */
typedef void (*c4go_storage_set_fn)(char* key, uint8_t* data, size_t len);

/**
 * Deletes a value from the host's storage.
 *
 * @param key NUL-terminated storage key
 */
typedef void (*c4go_storage_del_fn)(char* key);

/**
 * Frees a string returned by one of the functions below.
 *
 * @param ptr the string, may be NULL
 */
void c4go_free(char* ptr);

/**
 * Creates a prover context.
 *
 * @param method RPC method name
 * @param params JSON array with the parameters
 * @param chain_id chain the request is for
 * @param flags prover flags
 * @return the context, or NULL if it could not be created
 */
void* c4go_prover_create(char* method, char* params, uint64_t chain_id, uint32_t flags);

/**
 * Executes one step of a prover context.
 *
 * @param ctx the prover context
 * @return the JSON status, to be freed with `c4go_free`
 */
char* c4go_prover_execute(void* ctx);

/**
 * Returns the proof of a prover context that reported `success`.
 *
 * @param ctx the prover context
 * @param len receives the length of the proof
 * @return the proof bytes, owned by the context
 */
const uint8_t* c4go_prover_proof(void* ctx, uint32_t* len);

/**
 * Frees a prover context.
 *
 * @param ctx the prover context, may be NULL
 */
void c4go_prover_free(void* ctx);

/**
 * Creates a context which verifies a proof. The proof is copied.
 *
 * @param proof the proof bytes
 * @param proof_len the length of `proof`
 * @param method RPC method name
 * @param params JSON array with the parameters
 * @param chain_id chain the request is for
 * @param checkpoint trusted checkpoint as hex string, or NULL
 * @param flags verify flags
 * @return the context, or NULL if it could not be created
 */
void* c4go_verify_create(const uint8_t* proof, uint32_t proof_len, char* method, char* params,
                         uint64_t chain_id, char* checkpoint, uint32_t flags);

/**
 * Sets the maximum age of the block of a `"latest"` request.
 *
 * @param ctx the verify context
 * @param seconds maximum age in seconds, 0 disables the check
 */
void c4go_verify_set_max_latest_age(void* ctx, uint64_t seconds);

/**
 * Sets the witness signer keys of a verify context.
 *
 * @param ctx the verify context
 * @param keys hex string with one or more 20-byte addresses
 */
void c4go_verify_set_witness_keys(void* ctx, char* keys);

/**
 * Executes one step of a verify context.
 *
 * @param ctx the verify context
 * @return the JSON status, to be freed with `c4go_free`
 */
char* c4go_verify_execute(void* ctx);

/**
 * Frees a verify context.
 *
 * @param ctx the verify context, may be NULL
 */
void c4go_verify_free(void* ctx);

/**
 * Creates a context which proves and verifies an RPC request.
 *
 * @param method RPC method name
 * @param params JSON array with the parameters
 * @param chain_id chain the request is for
 * @param prover_flags prover flags
 * @param verify_flags verify flags
 * @param prover_mode one of `c4_prover_mode_t`
 * @return the context, or NULL if it could not be created
 */
void* c4go_rpc_create(char* method, char* params, uint64_t chain_id, uint32_t prover_flags,
                      uint32_t verify_flags, int prover_mode);

/**
 * Sets the witness signer keys of an RPC context.
 *
 * @param ctx the RPC context
 * @param keys hex string with one or more 20-byte addresses
 */
void c4go_rpc_set_witness_keys(void* ctx, char* keys);

/**
 * Sets the endpoints a prover uses in proxy mode.
 *
 * @param ctx the RPC context
 * @param rpc_urls comma-separated execution RPC URLs
 * @param beacon_urls comma-separated Beacon API URLs
 */
void c4go_rpc_set_proxy_urls(void* ctx, char* rpc_urls, char* beacon_urls);

/**
 * Sets the maximum age of the block of a `"latest"` request.
 *
 * @param ctx the RPC context
 * @param seconds maximum age in seconds, 0 disables the check
 */
void c4go_rpc_set_max_latest_age(void* ctx, uint64_t seconds);

/**
 * Executes one step of an RPC context.
 *
 * @param ctx the RPC context
 * @return the JSON status, to be freed with `c4go_free`
 */
char* c4go_rpc_execute(void* ctx);

/**
 * Frees an RPC context.
 *
 * @param ctx the RPC context, may be NULL
 */
void c4go_rpc_free(void* ctx);

/**
 * Answers a pending data request. The data is copied.
 *
 * @param req the `req_ptr` of the request; its context must still exist
 * @param data the response bytes
 * @param len the length of `data`
 * @param node_index index of the server that answered
 */
void c4go_req_set_response(uint64_t req, const uint8_t* data, uint32_t len, uint16_t node_index);

/**
 * Answers a pending data request with an error.
 *
 * @param req the `req_ptr` of the request; its context must still exist
 * @param error the error message
 * @param node_index index of the server that failed
 */
void c4go_req_set_error(uint64_t req, char* error, uint16_t node_index);

/**
 * Decodes a proof into JSON without verifying it.
 *
 * @param proof the proof bytes
 * @param len the length of `proof`
 * @return `{"result": ...}` or `{"error": "..."}`, to be freed with `c4go_free`
 */
char* c4go_decode_proof(const uint8_t* proof, uint32_t len);

/**
 * Returns how a method is supported.
 *
 * @param chain_id chain to check
 * @param method RPC method name
 * @param params JSON array with the parameters, or NULL
 * @param flags verify flags
 * @return the method type, see `c4_get_method_support`
 */
int c4go_method_support(uint64_t chain_id, char* method, char* params, uint32_t flags);

/**
 * Returns the L1 chain that settles a chain.
 *
 * @param chain_id the chain
 * @return the id of its L1, or `chain_id` itself
 */
uint64_t c4go_l1_chain_id(uint64_t chain_id);

/**
 * Returns the version of the core, encoded as `major << 16 | minor << 8 | patch`.
 *
 * @return the version number
 */
uint32_t c4go_version_number(void);

/**
 * Sets the trusted checkpoint of a chain, process-wide.
 *
 * @param chain_id the chain
 * @param checkpoint beacon block root as hex string
 */
void c4go_set_checkpoint(uint64_t chain_id, char* checkpoint);

/**
 * Fixes the clock of the verifier, process-wide.
 *
 * @param unix_seconds the fixed time, or 0 for the system clock
 */
void c4go_set_fixed_time(uint64_t unix_seconds);

/** Clears the in-process caches of the prover and the verifier. */
void c4go_reset_caches(void);

/**
 * Registers a chain configuration, process-wide.
 *
 * @param conf JSON object, see `c4_configure_chain`
 * @return NULL on success, otherwise an error message to be freed with `c4go_free`
 */
char* c4go_configure_chain(char* conf);

/**
 * Registers the host's storage, process-wide.
 *
 * @param get reads a value
 * @param set writes a value
 * @param del deletes a value
 */
void c4go_set_storage(c4go_storage_get_fn get, c4go_storage_set_fn set, c4go_storage_del_fn del);

#ifdef __cplusplus
}
#endif

#endif
