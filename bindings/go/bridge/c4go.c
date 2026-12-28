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

#include "c4go.h"
#include "colibri.h"
#include "colibri_common.h"
#include "plugin.h"

#include <stdlib.h>
#include <string.h>

// Number of sync committee states kept per chain, the same as in the other bindings.
#define C4GO_MAX_SYNC_STATES 3

static c4go_storage_get_fn host_get = NULL;
static c4go_storage_set_fn host_set = NULL;
static c4go_storage_del_fn host_del = NULL;

/**
 * Creates a view on host memory. The core copies the bytes and never writes to them.
 *
 * @param data the bytes, may be NULL if `len` is 0
 * @param len the length of `data`
 * @return the view
 */
static bytes_t view(const uint8_t* data, uint32_t len) {
  return (bytes_t) {.len = data ? len : 0, .data = (uint8_t*) data};
}

/**
 * `storage_plugin_t.get`: appends the value the host returned to `buffer`.
 *
 * @param key storage key
 * @param buffer target buffer
 * @return true if the host has a value for the key
 */
static bool storage_get(char* key, buffer_t* buffer) {
  uint8_t* data  = NULL;
  size_t   len   = 0;
  bool     found = host_get(key, &data, &len) != 0 && len <= UINT32_MAX;
  if (found && len) buffer_append(buffer, view(data, (uint32_t) len));
  free(data);
  return found;
}

/**
 * `storage_plugin_t.set`: passes the value to the host.
 *
 * @param key storage key
 * @param value the bytes to store
 */
static void storage_set(char* key, bytes_t value) {
  host_set(key, value.data, value.len);
}

/**
 * `storage_plugin_t.del`: deletes the value of the host.
 *
 * @param key storage key
 */
static void storage_del(char* key) {
  host_del(key);
}

void c4go_free(char* ptr) {
  free(ptr);
}

void* c4go_prover_create(char* method, char* params, uint64_t chain_id, uint32_t flags) {
  return c4_create_prover_ctx(method, params, chain_id, flags);
}

char* c4go_prover_execute(void* ctx) {
  return c4_prover_execute_json_status(ctx);
}

const uint8_t* c4go_prover_proof(void* ctx, uint32_t* len) {
  bytes_t proof = c4_prover_get_proof(ctx);
  *len          = proof.len;
  return proof.data;
}

void c4go_prover_free(void* ctx) {
  if (ctx) c4_free_prover_ctx(ctx);
}

void* c4go_verify_create(const uint8_t* proof, uint32_t proof_len, char* method, char* params,
                         uint64_t chain_id, char* checkpoint, uint32_t flags) {
  return c4_verify_create_ctx(view(proof, proof_len), method, params, chain_id, checkpoint, flags);
}

void c4go_verify_set_max_latest_age(void* ctx, uint64_t seconds) {
  c4_verify_set_max_latest_age(ctx, seconds);
}

void c4go_verify_set_witness_keys(void* ctx, char* keys) {
  c4_verify_set_witness_keys(ctx, keys);
}

char* c4go_verify_execute(void* ctx) {
  return c4_verify_execute_json_status(ctx);
}

void c4go_verify_free(void* ctx) {
  if (ctx) c4_verify_free_ctx(ctx);
}

void* c4go_rpc_create(char* method, char* params, uint64_t chain_id, uint32_t prover_flags,
                      uint32_t verify_flags, int prover_mode) {
  return c4_create_rpc_ctx(method, params, chain_id, prover_flags, verify_flags, prover_mode);
}

void c4go_rpc_set_witness_keys(void* ctx, char* keys) {
  c4_rpc_set_witness_keys(ctx, keys);
}

void c4go_rpc_set_proxy_urls(void* ctx, char* rpc_urls, char* beacon_urls) {
  c4_rpc_set_proxy_urls(ctx, rpc_urls, beacon_urls);
}

void c4go_rpc_set_max_latest_age(void* ctx, uint64_t seconds) {
  c4_rpc_set_max_latest_age(ctx, seconds);
}

char* c4go_rpc_execute(void* ctx) {
  return c4_rpc_execute_json_status(ctx);
}

void c4go_rpc_free(void* ctx) {
  if (ctx) c4_free_rpc_ctx(ctx);
}

void c4go_req_set_response(uint64_t req, const uint8_t* data, uint32_t len, uint16_t node_index) {
  c4_req_set_response((void*) (uintptr_t) req, view(data, len), node_index);
}

void c4go_req_set_error(uint64_t req, char* error, uint16_t node_index) {
  c4_req_set_error((void*) (uintptr_t) req, error, node_index);
}

char* c4go_decode_proof(const uint8_t* proof, uint32_t len) {
  return c4_decode_proof(view(proof, len));
}

int c4go_method_support(uint64_t chain_id, char* method, char* params, uint32_t flags) {
  return c4_get_method_support(chain_id, method, params, flags);
}

uint64_t c4go_l1_chain_id(uint64_t chain_id) {
  return c4_get_l1_chain_id_for_l2(chain_id);
}

uint32_t c4go_version_number(void) {
  return c4_get_current_version_number();
}

void c4go_set_checkpoint(uint64_t chain_id, char* checkpoint) {
  c4_set_checkpoint(chain_id, checkpoint);
}

void c4go_set_fixed_time(uint64_t unix_seconds) {
  c4_set_fixed_time(unix_seconds);
}

void c4go_reset_caches(void) {
  c4_reset_caches();
}

char* c4go_configure_chain(char* conf) {
  return c4_configure_chain(conf);
}

void c4go_set_storage(c4go_storage_get_fn get, c4go_storage_set_fn set, c4go_storage_del_fn del) {
  host_get                = get;
  host_set                = set;
  host_del                = del;
  storage_plugin_t plugin = {
      .get             = storage_get,
      .set             = storage_set,
      .del             = storage_del,
      .max_sync_states = C4GO_MAX_SYNC_STATES};
  c4_set_storage_config(&plugin);
}
