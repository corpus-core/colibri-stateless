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

#include <pybind11/chrono.h>
#include <pybind11/functional.h>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <cstring>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>

extern "C" {
#include "colibri.h"
#include "plugin.h"
}

// Undefine the bytes macro to avoid conflicts with pybind11::bytes
#ifdef bytes
#undef bytes
#endif

namespace py = pybind11;

// Helper function to create bytes_t without using the macro
static bytes_t make_bytes_t(uint8_t* data, uint32_t len) {
  bytes_t result;
  result.data = data;
  result.len  = len;
  return result;
}

// Global storage callbacks
static std::function<py::bytes(const std::string&)>       python_storage_get;
static std::function<void(const std::string&, py::bytes)> python_storage_set;
static std::function<void(const std::string&)>            python_storage_delete;

// C callback functions for storage
extern "C" {
static bool storage_get_callback(char* key, buffer_t* buffer) {
  if (!python_storage_get || !key) return false;

  try {
    py::bytes result = python_storage_get(std::string(key));
    // Storage get callback executed

    if (result.ptr() == nullptr) return false;

    char*      data = nullptr;
    Py_ssize_t size;
    if (PyBytes_AsStringAndSize(result.ptr(), &data, &size) != 0) {
      // PyBytes_AsStringAndSize failed
      return false;
    }

    // Allocate buffer and copy data
    buffer_grow(buffer, size + 1);
    memcpy(buffer->data.data, data, size);
    buffer->data.len = size;
    // Storage data copied to buffer
    return true;
  } catch (...) {
    // Storage get callback failed
    return false;
  }
}

static void storage_set_callback(char* key, bytes_t value) {
  if (!python_storage_set || !key) return;

  try {
    py::bytes data = py::bytes(reinterpret_cast<const char*>(value.data), value.len);
    python_storage_set(std::string(key), data);
  } catch (...) {
    // Ignore exceptions in callback
  }
}

static void storage_delete_callback(char* key) {
  if (!python_storage_delete || !key) return;

  try {
    python_storage_delete(std::string(key));
  } catch (...) {
    // Ignore exceptions in callback
  }
}
}

// Helper function to convert bytes_t to Python bytes
py::bytes bytes_t_to_python(bytes_t data) {
  return py::bytes(reinterpret_cast<const char*>(data.data), data.len);
}

// Helper function to convert Python bytes to bytes_t
bytes_t python_to_bytes_t(py::bytes data) {
  char*      buffer = nullptr;
  Py_ssize_t size;
  PyBytes_AsStringAndSize(data.ptr(), &buffer, &size);

  bytes_t result;
  result.data = reinterpret_cast<uint8_t*>(buffer);
  result.len  = static_cast<uint32_t>(size);
  return result;
}

// Returns the JSON status of `c4_decode_proof`: {"result": <proof>} or {"error": "<message>"}.
std::string decode_proof_wrapper(py::bytes proof) {
  char* result = c4_decode_proof(python_to_bytes_t(proof));
  if (!result) throw std::runtime_error("c4_decode_proof returned NULL");
  std::string status(result);
  free(result);
  return status;
}

// Wrapper functions with proper memory management
std::string prover_execute_json_status_wrapper(prover_t* ctx) {
  char* result = c4_prover_execute_json_status(ctx);
  if (!result) return "";

  std::string str(result);
  free(result);
  return str;
}

std::string verify_execute_json_status_wrapper(void* ctx) {
  char* result = c4_verify_execute_json_status(ctx);
  if (!result) return "";

  std::string str(result);
  free(result);
  return str;
}

py::bytes prover_get_proof_wrapper(prover_t* ctx) {
  bytes_t proof = c4_prover_get_proof(ctx);
  return bytes_t_to_python(proof);
}

void req_set_response_wrapper(uintptr_t req_ptr, py::bytes data, uint16_t node_index) {
  bytes_t bytes_data = python_to_bytes_t(data);
  c4_req_set_response(reinterpret_cast<void*>(req_ptr), bytes_data, node_index);
}

void req_set_error_wrapper(uintptr_t req_ptr, const std::string& error, uint16_t node_index) {
  c4_req_set_error(reinterpret_cast<void*>(req_ptr), const_cast<char*>(error.c_str()), node_index);
}

void* verify_create_ctx_wrapper(py::bytes proof, const std::string& method, const std::string& args, uint64_t chain_id, const std::string& trusted_checkpoint, uint32_t flags) {
  bytes_t proof_data = python_to_bytes_t(proof);
  return c4_verify_create_ctx(
      proof_data,
      const_cast<char*>(method.c_str()),
      const_cast<char*>(args.c_str()),
      chain_id,
      const_cast<char*>(trusted_checkpoint.c_str()),
      flags);
}

prover_t* create_prover_ctx_wrapper(const std::string& method, const std::string& params, uint64_t chain_id, uint32_t flags) {
  return c4_create_prover_ctx(
      const_cast<char*>(method.c_str()),
      const_cast<char*>(params.c_str()),
      chain_id,
      flags);
}

int get_method_support_wrapper(uint64_t chain_id, const std::string& method, const std::string& params, uint32_t flags) {
  return c4_get_method_support(chain_id, const_cast<char*>(method.c_str()),
      params.empty() ? nullptr : const_cast<char*>(params.c_str()), flags);
}

void* create_rpc_ctx_wrapper(const std::string& method, const std::string& params, uint64_t chain_id,
                             uint32_t prover_flags, uint32_t verify_flags, int use_remote_prover) {
  return c4_create_rpc_ctx(
      const_cast<char*>(method.c_str()),
      const_cast<char*>(params.c_str()),
      chain_id, prover_flags, verify_flags, use_remote_prover);
}

std::string rpc_execute_json_status_wrapper(void* ctx) {
  char* result = c4_rpc_execute_json_status(ctx);
  if (!result) return "";
  std::string str(result);
  free(result);
  return str;
}

void set_checkpoint_wrapper(uint64_t chain_id, const std::string& checkpoint) {
  c4_set_checkpoint(chain_id, checkpoint.empty() ? nullptr : checkpoint.c_str());
}

void reset_caches_wrapper() {
  c4_reset_caches();
}

void rpc_set_witness_keys_wrapper(void* ctx, const std::string& keys) {
  c4_rpc_set_witness_keys(ctx, keys.empty() ? nullptr : keys.c_str());
}

void rpc_set_proxy_urls_wrapper(void* ctx, const std::string& rpc_urls, const std::string& beacon_urls) {
  c4_rpc_set_proxy_urls(ctx, rpc_urls.empty() ? nullptr : rpc_urls.c_str(),
                        beacon_urls.empty() ? nullptr : beacon_urls.c_str());
}

void rpc_set_min_latest_block_ts_wrapper(void* ctx, uint64_t ts) {
  c4_rpc_set_min_latest_block_ts(ctx, ts);
}

void verify_set_min_latest_block_ts_wrapper(void* ctx, uint64_t ts) {
  c4_verify_set_min_latest_block_ts(ctx, ts);
}

void rpc_set_max_latest_age_wrapper(void* ctx, uint64_t max_age_seconds) {
  c4_rpc_set_max_latest_age(ctx, max_age_seconds);
}

void verify_set_max_latest_age_wrapper(void* ctx, uint64_t max_age_seconds) {
  c4_verify_set_max_latest_age(ctx, max_age_seconds);
}

void set_fixed_time_wrapper(uint64_t unix_seconds) {
  c4_set_fixed_time(unix_seconds);
}

// Storage registration function
void register_storage(
    std::function<py::bytes(const std::string&)>       get_func,
    std::function<void(const std::string&, py::bytes)> set_func,
    std::function<void(const std::string&)>            delete_func) {
  python_storage_get    = get_func;
  python_storage_set    = set_func;
  python_storage_delete = delete_func;

  // Configure the C storage plugin
  storage_plugin_t plugin{};
  plugin.get             = storage_get_callback;
  plugin.set             = storage_set_callback;
  plugin.del             = storage_delete_callback;
  plugin.max_sync_states = 3;
  c4_set_storage_config(&plugin);
}

// Storage cleanup function to prevent segfaults on exit
void clear_storage() {
  python_storage_get    = nullptr;
  python_storage_set    = nullptr;
  python_storage_delete = nullptr;

  // Clear the C storage plugin
  storage_plugin_t plugin{};
  plugin.get             = nullptr;
  plugin.set             = nullptr;
  plugin.del             = nullptr;
  plugin.max_sync_states = 0;
  c4_set_storage_config(&plugin);
}

PYBIND11_MODULE(_native, m) {
  m.doc() = "Colibri native bindings for Python";

  // Storage registration
  m.def("register_storage", &register_storage,
        "Register Python storage callbacks with the C library",
        py::arg("get_func"), py::arg("set_func"), py::arg("delete_func"));

  m.def("clear_storage", &clear_storage,
        "Clear Python storage callbacks to prevent segfaults on exit");

  // Prover functions
  m.def("create_prover_ctx", &create_prover_ctx_wrapper,
        "Create a new prover context",
        py::arg("method"), py::arg("params"), py::arg("chain_id"), py::arg("flags"),
        py::return_value_policy::take_ownership);

  m.def("prover_execute_json_status", &prover_execute_json_status_wrapper,
        "Execute the prover and return JSON status",
        py::arg("ctx"));

  m.def("prover_get_proof", &prover_get_proof_wrapper,
        "Get the proof from the prover context",
        py::arg("ctx"));

  m.def("free_prover_ctx", &c4_free_prover_ctx,
        "Free the prover context",
        py::arg("ctx"));

  // Verifier functions
  m.def("create_verify_ctx", &verify_create_ctx_wrapper,
        "Create a new verification context",
        py::arg("proof"), py::arg("method"), py::arg("args"), py::arg("chain_id"), py::arg("trusted_checkpoint"), py::arg("flags") = 0,
        py::return_value_policy::take_ownership);

  m.def("verify_execute_json_status", &verify_execute_json_status_wrapper,
        "Execute verification and return JSON status",
        py::arg("ctx"));

  m.def("verify_free_ctx", &c4_verify_free_ctx,
        "Free the verification context",
        py::arg("ctx"));

  // Request handling functions
  m.def("req_set_response", &req_set_response_wrapper,
        "Set response data for a request",
        py::arg("req_ptr"), py::arg("data"), py::arg("node_index"));

  m.def("req_set_error", &req_set_error_wrapper,
        "Set error for a request",
        py::arg("req_ptr"), py::arg("error"), py::arg("node_index"));

  // Utility functions
  m.def("get_method_support", &get_method_support_wrapper,
        "Check method support type",
        py::arg("chain_id"), py::arg("method"), py::arg("params") = "", py::arg("flags") = 0);

  m.def("decode_proof", &decode_proof_wrapper,
        "Decode a proof into JSON without verifying it, once it is checked as an SSZ object. "
        "Returns the JSON status {\"result\": <proof>} or {\"error\": \"<message>\"}.",
        py::arg("proof"));

  m.def("get_l1_chain_id_for_l2", &c4_get_l1_chain_id_for_l2,
        "L1 chain id that settles the given chain: Ethereum mainnet for an EEZ L2 such as RollupX, the chain itself otherwise.",
        py::arg("chain_id"));

  m.def("get_current_version_number", &c4_get_current_version_number,
        "Return the current Colibri library version number (uint32 as int).");

  // Unified RPC API
  m.def("create_rpc_ctx", &create_rpc_ctx_wrapper,
        "Create a unified RPC context",
        py::arg("method"), py::arg("params"), py::arg("chain_id"),
        py::arg("prover_flags"), py::arg("verify_flags"), py::arg("use_remote_prover"),
        py::return_value_policy::take_ownership);

  m.def("rpc_execute_json_status", &rpc_execute_json_status_wrapper,
        "Execute the unified RPC state machine and return JSON status",
        py::arg("ctx"));

  m.def("free_rpc_ctx", &c4_free_rpc_ctx,
        "Free the unified RPC context",
        py::arg("ctx"));

  m.def("set_checkpoint", &set_checkpoint_wrapper,
        "Set a trusted checkpoint for a chain",
        py::arg("chain_id"), py::arg("checkpoint"));

  m.def("reset_caches", &reset_caches_wrapper,
        "Clear in-process prover/verifier caches (for test isolation)");

  m.def("rpc_set_witness_keys", &rpc_set_witness_keys_wrapper,
        "Set witness/signer keys on an RPC context",
        py::arg("ctx"), py::arg("keys"));

  m.def("rpc_set_proxy_urls", &rpc_set_proxy_urls_wrapper,
        "Set proxy RPC and Beacon API URLs on an RPC context",
        py::arg("ctx"), py::arg("rpc_urls"), py::arg("beacon_urls"));

  m.def("rpc_set_min_latest_block_ts", &rpc_set_min_latest_block_ts_wrapper,
        "Set the lower bound for block.timestamp on \"latest\" requests (Unix seconds; 0 disables)",
        py::arg("ctx"), py::arg("ts"));

  m.def("verify_set_min_latest_block_ts", &verify_set_min_latest_block_ts_wrapper,
        "Set the lower bound for block.timestamp on \"latest\" requests (Unix seconds; 0 disables)",
        py::arg("ctx"), py::arg("ts"));

  m.def("rpc_set_max_latest_age", &rpc_set_max_latest_age_wrapper,
        "Set the lower bound for block.timestamp on \"latest\" requests to now - max_age_seconds, "
        "now from the verifier's clock (0 disables)",
        py::arg("ctx"), py::arg("max_age_seconds"));

  m.def("verify_set_max_latest_age", &verify_set_max_latest_age_wrapper,
        "Set the lower bound for block.timestamp on \"latest\" requests to now - max_age_seconds, "
        "now from the verifier's clock (0 disables)",
        py::arg("ctx"), py::arg("max_age_seconds"));

  m.def("set_fixed_time", &set_fixed_time_wrapper,
        "Fix the clock the verifier reads (Unix seconds); 0 uses the system clock",
        py::arg("unix_seconds"));
}
