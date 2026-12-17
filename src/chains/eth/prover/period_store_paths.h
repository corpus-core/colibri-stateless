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

#ifndef C4_ETH_PROVER_PERIOD_STORE_PATHS_H
#define C4_ETH_PROVER_PERIOD_STORE_PATHS_H

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Period-store request prefix and the artifact filenames under `<period>/` that the prover
 * reads through internal requests (`historic_proof.c`, `historic_proof_zk.c`).
 *
 * They live here, with the MIT-licensed prover, so a prover build includes nothing from
 * `src/chains/eth/server/`. The server's `period_store_files.h` includes this file and
 * defines the remaining period-store names.
 *
 * `C4_PS_INTERNAL_PREFIX` and `C4_PS_HTTP_PREFIX` (in `period_store_files.h`) share the
 * `period_store` path segment, but they are different protocols: the prover talks to the
 * local server via `c4_send_internal_request`, while a slave fetches from a master over
 * HTTP (`c4_handle_period_static`).
 */
#define C4_PS_INTERNAL_PREFIX "period_store/" /**< prover / `c4_handle_period_store` */

/* Beacon artifacts read by the prover */
#define C4_PS_BLOCKS_SSZ      "blocks.ssz"      /**< 8192 block roots */
#define C4_PS_BLOCKS_ROOT_BIN "blocks_root.bin" /**< hash_tree_root of `blocks.ssz`; presence means verified */

/* ZK artifact read by the prover — same name as `scripts/run_zk_proof.sh`. No `_v6` suffix. */
#define C4_PS_ZK_PROOF_SSZ "zk_proof.ssz" /**< packed `ZKSyncDataV6` for the verifier */

#ifdef __cplusplus
}
#endif

#endif /* C4_ETH_PROVER_PERIOD_STORE_PATHS_H */
