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

#include "beacon_types.h"
#include "historic_proof.h"
#include "period_store_paths.h"
#include "prover.h"
#include <stdlib.h>
#include <string.h>
#ifdef ETH_ZKPROOF
#include "../zk_verifier/zk_verifier_constants.h"
#endif
#define MAX_SIGNATURES   5
#define SIGNATURE_LENGTH 65

c4_status_t c4_fetch_zk_proof_data(prover_ctx_t* ctx, zk_proof_data_t* zk_proof, uint64_t period) {
  c4_status_t status                                        = C4_SUCCESS;
  char        sig_buffer[MAX_SIGNATURES * SIGNATURE_LENGTH] = {0};
  buffer_t    signatures                                    = stack_buffer(sig_buffer);
  char        buffer[1000]                                  = {0};
  buffer_t    buf                                           = stack_buffer(buffer);

  // Fetch packed ZK sync-data as `ZKSyncDataV6`.
  zk_proof->sync_proof.def = eth_ssz_verification_type(ETH_SSZ_VERIFY_ZK_SYNCDATA);

  c4_status_t proof_status = c4_send_internal_request(ctx, bprintf(&buf, C4_PS_INTERNAL_PREFIX "%l/" C4_PS_ZK_PROOF_SSZ, period), NULL, 0, &zk_proof->sync_proof.bytes);
  if (proof_status == C4_ERROR)
    THROW_ERROR("no zk sync proof has been generated for this period yet");
  TRY_ADD_ASYNC(status, proof_status);
#ifdef ETH_ZKPROOF
  // A file packed before a guest rotation still carries the previous vk_hash. Every
  // client pinning the current guest rejects it, so treat it like a missing proof
  // instead of shipping it.
  if (proof_status == C4_SUCCESS &&
      (zk_proof->sync_proof.bytes.len < sizeof(VK_PROGRAM_HASH) ||
       memcmp(zk_proof->sync_proof.bytes.data, VK_PROGRAM_HASH, sizeof(VK_PROGRAM_HASH)) != 0))
    THROW_ERROR_WITH("the zk sync proof of period %l was built by another guest program", period);
#endif

  if (ctx->witness_key.len && ctx->witness_key.len % 20 == 0) {
    for (uint32_t i = 0; i < ctx->witness_key.len; i += 20) {
      buffer_reset(&buf);
      bytes_t     sig_data   = {0};
      c4_status_t sig_status = c4_send_internal_request(ctx, bprintf(&buf, C4_PS_INTERNAL_PREFIX "%l/sig_%x", period, bytes(ctx->witness_key.data + i, 20)), NULL, 0, &sig_data);
      if (sig_status == C4_ERROR) THROW_ERROR_WITH("There is no signature from 0x%x for period %l", bytes(ctx->witness_key.data + i, 20), period);
      TRY_ADD_ASYNC(status, sig_status);
      buffer_append(&signatures, sig_data);
    }
  }
  if (status == C4_SUCCESS)
    zk_proof->signatures = signatures.data.len ? bytes_dup(signatures.data) : NULL_BYTES;

  return status;
}
