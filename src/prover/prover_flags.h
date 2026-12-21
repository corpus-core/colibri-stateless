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

#ifndef C4_PROVER_FLAGS_H
#define C4_PROVER_FLAGS_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

// The prover flags, apart from `prover.h`: this header depends on nothing else, so the host API
// (`src/api`) includes it in a build without the prover (`PROVER=OFF`) too, where it still
// sends flags to a remote prover. `prover.h` includes it.

// The flags stay part of the `prover.h` page of the documentation:

// : APIs

// :: Internal APIs

// ::: prover.h

/**
 * Prover options and runtime flags stored in `prover_ctx_t.flags`.
 *
 * Combine with bitwise OR when calling `c4_prover_create`. Some flags are set
 * internally during execution (e.g. `C4_PROVER_FLAG_UV_WORKER_REQUIRED`,
 * `C4_PROVER_FLAG_INPUT_VALIDATED`); those must not be treated as public request options.
 *
 * Per-flag semantics are documented on each enumerator below.
 */
typedef enum {
  C4_PROVER_FLAG_INCLUDE_CODE       = 1 << 0,  // includes the code of the contracts when creating the proof for eth_call, otherwise the verifier will need to fetch and cache the code as needed
  C4_PROVER_FLAG_UV_SERVER_CTX      = 1 << 1,  // the proofser is running in a UV-server and if the we expect cpu-intensice operations, we should return pending after setting the C4_PROVER_FLAG_UV_WORKER_REQUIRED flag.
  C4_PROVER_FLAG_UV_WORKER_REQUIRED = 1 << 2,  // requests the proof execution to run in a worker thread instead of the main eventloop.
  C4_PROVER_FLAG_CHAIN_STORE        = 1 << 3,  // allows the prover to use internal request with data from the chain stroe
  C4_PROVER_FLAG_UNSTABLE_LATEST    = 1 << 4,  // usually we use latest-1, but if this is set we return the real "latest"
  C4_PROVER_FLAG_INCLUDE_SYNC       = 1 << 5,  // if true, the sync data will be included in the proof (requires the client_state to be set)
  C4_PROVER_FLAG_USE_DEBUG_TRACE    = 1 << 6,  // if true, eth_call uses legacy debug_traceCall (prestateTracer) instead of the default eth_createAccessList
  C4_PROVER_FLAG_ZK_PROOF           = 1 << 7,  // if true, the the prover will try to store the zk_proof within the sync_section
  C4_PROVER_FLAG_CALL_BLOCK_CONTEXT = 1 << 8,  // unused: eth_call now reads EVM block context from the verified RLP EL header
  C4_PROVER_FLAG_HYBRID             = 1 << 9,  // hybrid mode: header proof from remote server, execution data from RPC provider
  C4_PROVER_FLAG_PROXY              = 1 << 10, // server: request used client-supplied RPC/Beacon URLs (proxy mode)
  C4_PROVER_FLAG_LIGHT_CLIENT       = 1 << 11, // light client mode: extended header cache TTL for "latest" (full block_time instead of half)
  C4_PROVER_FLAG_LOGS_COMPLETENESS  = 1 << 12, // if true, eth_getLogs generates a completeness proof over the requested block range (proves no matching log was omitted)
  C4_PROVER_FLAG_INPUT_VALIDATED    = 1 << 13, // internal/transient: set once the request input params have been validated (see CHECK_JSON_INPUT). Prevents re-validation on async re-entries and nested dispatch. Not a request option and never serialized.
  C4_PROVER_FLAG_NIMBUS             = 1 << 14, // Nimbus CL compatibility: find child headers via slot scan instead of `headers?parent_root=` (status-im/nimbus-eth2#7305) and use the Nimbus historical_summaries URL.
  C4_PROVER_FLAG_LODESTAR           = 1 << 15, // Lodestar CL compatibility: enables the unofficial `/eth/v0/beacon/proof/state/{state_id}` (CompactMultiProof) endpoint used as a self-build fallback for LightClientBootstrap and Gloas LightClientUpdate when the standard endpoints do not return data. Must be OFF for non-Lodestar beacon clients so the fallback is never attempted.
  C4_PROVER_FLAG_ARB_BATCH_POSTER   = 1 << 16, // server precheck: prove `batch_poster` on L1 and embed it in sync_data. Not a client request option.
} prover_flag_types_t;

/**
 * Bitmask of `prover_flag_types_t` values stored in `prover_ctx_t.flags`.
 */
typedef uint32_t prover_flags_t;

#ifdef __cplusplus
}
#endif

#endif
