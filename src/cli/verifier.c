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

#include "beacon.h"
#include "beacon_types.h"
#include "bytes.h"
#include "colibri_common.h"
#include "config.h"
#include "crypto.h"
#include "header_cache.h"
#include "logger.h"
#include "plugin.h"
#include "ssz.h"
#include "state.h"
#include "sync_committee.h"
#include "version.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef USE_CURL
#include "../../libs/curl/http.h"
#ifdef TEST
#include "../chains/eth/prover/cl_req.h"
#include "historic_proof.h"
#include "sync_committee.h"
static void init_one_sync_period(prover_ctx_t* ctx, chain_id_t chain_id, uint64_t period) {
  bytes_t   updates               = {0};
  bytes32_t previous_pubkeys_hash = {0};
  while (c4_fetch_client_updates(ctx, period - 1, 1, &updates) == C4_PENDING)
    curl_fetch_all(&ctx->state);

  if (ctx->state.error || updates.len < 25000) {
    fprintf(stderr, "Error loading light client updates for period %llu: %s\n",
            (unsigned long long) period, ctx->state.error ? ctx->state.error : "updates too short");
    exit(EXIT_FAILURE);
  }

  uint64_t length = uint64_from_le(updates.data);
  if (length < 4 || 8 + length > updates.len || 8 + length < length) {
    fprintf(stderr, "Error loading light client updates: invalid length\n");
    exit(EXIT_FAILURE);
  }
  bytes_t  fork_digest = bytes(updates.data + 8, 4);
  ssz_ob_t update      = {.bytes = bytes(updates.data + 12, length - 4), .def = NULL};
  update.def           = eth_get_light_client_update(c4_eth_fork_from_digest(chain_id, fork_digest.data));
  if (!update.def) {
    c4_eth_unknown_lcu_fork_error(&ctx->state, fork_digest.data);
    fprintf(stderr, "Error loading light client updates: %s\n", ctx->state.error);
    exit(EXIT_FAILURE);
  }
  if (!ssz_is_valid(update, true, &ctx->state)) {
    fprintf(stderr, "invalid light client updates: %s\n", ctx->state.error ? ctx->state.error : "updates too short");
    exit(EXIT_FAILURE);
  }
  ssz_ob_t next_sync_committee = ssz_get(&update, "nextSyncCommittee");
  c4_set_sync_period((uint32_t) period, ssz_get(&next_sync_committee, "pubkeys").bytes, chain_id, previous_pubkeys_hash);
}

void init_state(chain_id_t chain_id, const char* period_offsets) {
  json_t        finality_checkpoints = {0};
  chain_spec_t* chain_spec           = c4_eth_get_chain_spec(chain_id);
  prover_ctx_t  ctx                  = {.chain_id = chain_id};
  if (!period_offsets || !chain_spec) return;

  while (cl_get_finality_checkpoints(&ctx, &finality_checkpoints) == C4_PENDING)
    curl_fetch_all(&ctx.state);
  if (ctx.state.error) {
    fprintf(stderr, "Error fetching the period: %s\n", ctx.state.error);
    exit(EXIT_FAILURE);
  }

  finality_checkpoints      = json_get(finality_checkpoints, "finalized");
  uint64_t finalized_epoch  = json_get_uint64(finality_checkpoints, "epoch");
  uint64_t finalized_period = finalized_epoch >> chain_spec->epochs_per_period_bits;

  uint32_t    offsets[MAX_SYNC_PERIODS] = {0};
  uint32_t    n                         = 0;
  const char* p                         = period_offsets;
  while (*p && n < MAX_SYNC_PERIODS) {
    char*         end = NULL;
    unsigned long off = strtoul(p, &end, 10);
    if (end == p) {
      fprintf(stderr, "invalid -I offset list: %s\n", period_offsets);
      exit(EXIT_FAILURE);
    }
    offsets[n++] = (uint32_t) off;
    if (*end == ',')
      p = end + 1;
    else if (*end == '\0')
      break;
    else {
      fprintf(stderr, "invalid -I offset list: %s\n", period_offsets);
      exit(EXIT_FAILURE);
    }
  }

  // Oldest first (largest offset) so cleanup_old_periods keeps the gap.
  for (uint32_t i = 0; i + 1 < n; i++) {
    for (uint32_t j = i + 1; j < n; j++) {
      if (offsets[j] > offsets[i]) {
        uint32_t tmp = offsets[i];
        offsets[i]   = offsets[j];
        offsets[j]   = tmp;
      }
    }
  }

  for (uint32_t i = 0; i < n; i++) {
    if (offsets[i] > finalized_period) {
      fprintf(stderr, "Error: -I offset %u is larger than finalized period %llu\n",
              offsets[i], (unsigned long long) finalized_period);
      exit(EXIT_FAILURE);
    }
    uint64_t period = finalized_period - offsets[i];
    if (!period) {
      fprintf(stderr, "Error: -I offset %u would initialize period 0\n", offsets[i]);
      exit(EXIT_FAILURE);
    }
    init_one_sync_period(&ctx, chain_id, period);
  }
  c4_state_free(&ctx.state);
}
#endif
#endif

// : Bindings

// :: CLI

// ::: colibri-verifier
// The colibri-verifier command is used to verify a proof for a given method and parameters.
// You can pass either a proof file as input or a url to a prover-service. If none are specified the default prover-service will be used.
//
// ````sh
//     # Verify a proof for the eth_getBlockByNumber method
//     colibri-verifier -i block_proof.ssz eth_getBlockByNumber latest false
// ````
//
// ## Options
//
// | Option         | Argument        | Description                | Default |
// |----------------|-----------------|----------------------------|---------|
// | `-c`           | `<chain_id>`    | Chain name or ID           |         |
// | `-l`           | `<log_level>`   | Log level (0=silent, 1=error, 2=info, 3=debug, 4=debug_full)                 |         |
// | `-C`           | `<block_hash>`  | Trusted checkpoint         |         |
// | `-s`           | `<cache_dir>`  | cache-directory   |         |
// | `-t`           | `<test_dir>`    | Test directory (if -DTEST=1)|         |
// | `-i`           | `<proof_file>`  | Proof file to verify       |
// | `-o`           | `<proof_file>`  | Proof file to write        |         |
// | `-p`           | `<prover_url>` | URL of the prover           |         |
// | `-r`           | `<rpc_url>` | URL of the rpc-prover          |         |
// | `--rpc-l1`     | `<rpc_url>` | Optional execution RPC for the L1 of an L2. Comma-separated like `-r`. When omitted, the built-in defaults for `c4_get_l1_chain_id_for_l2` are used. |         |
// | `-b`           | `<beacon_url>` | URL of the beacon-api|         |
// | `-x`           | `<checkpointz_url>` | URL of a checkpointz or beacon-api|         |
// | `-m`           | `<mode>`        | Prover mode: `local`, `remote`, `hybrid` |         |
// | `-P`           |                 | Enable PAP (Pragmatic Adaptive Privacy) mode       |         |
// | `-W`           |                 | Skip the Weak Subjectivity Period check (sets `VERIFY_FLAG_SKIP_WSP_CHECK`). **SECURITY:** only safe when another trust anchor (witness signatures, hard-coded checkpoint, signed package) is in place; raises the risk of long-range attacks across periods older than the WSP. |         |
// | `-A`           | `<seconds>`     | Maximum age (in seconds) accepted for proofs whose request uses the `"latest"` block tag. Currently active for `eth_call`, `eth_estimateGas`, and `colibri_simulateTransaction`. `0` disables the check. | `60` |
// | `-G`           |                 | Generate and require an `eth_getLogs` completeness proof over the requested block range (proves no matching log was omitted). Sets `C4_PROVER_FLAG_LOGS_COMPLETENESS` and `VERIFY_FLAG_LOGS_COMPLETENESS`. | |
// | `-N`           |                 | Nimbus CL compatibility for local proofs (slot-scan parent lookup, nimbus historical_summaries; sets `C4_PROVER_FLAG_NIMBUS`). | |
// | `-D`           |                 | Lodestar CL compatibility for local proofs (self-build fallback for LC bootstrap/update via CompactMultiProof; sets `C4_PROVER_FLAG_LODESTAR`). | |
// | `-h`           |                 | Display this help message  |         |
// | `<method>`     |                 | Method to verify           |         |
// | `<args>`       |                 | Arguments for the method   |         |
int main(int argc, char* argv[]) {

  // Check for --version
  if (argc >= 2 && (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0)) {
    c4_print_version(stdout, "colibri-verifier");
    exit(EXIT_SUCCESS);
  }

#ifdef FILE_STORAGE
  /* Prefer file storage so sync committee state is persisted across runs. */
  storage_plugin_t file_plugin = {0};
  c4_get_file_storage_plugin(&file_plugin);
  c4_set_storage_config(&file_plugin);
#endif

  if (argc == 1 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
    fprintf(stderr, "Usage: %s <OPTIONS> <method> <args> \n", argv[0]);
    fprintf(stderr, "OPTIONS: \n");
    fprintf(stderr, "  -c <chain_id> \n");
    fprintf(stderr, "  -l <log_level> log level (0=silent, 1=error, 2=info, 3=debug, 4=debug_full)\n");
#ifdef FILE_STORAGE
    fprintf(stderr, "  -s <states_dir> directory to store states\n");
#endif
    fprintf(stderr, "  -C <block_hash> trusted checkpoint\n");
#ifdef TEST
    fprintf(stderr, "  -t <test_dir>  test directory\n");
#endif
#ifdef ETH_ZKPROOF
    fprintf(stderr, "  -z use zk_proof (sets C4_PROVER_FLAG_ZK_PROOF and VERIFY_FLAG_ACCEPT_ZK_PROOF)\n");
#endif
    fprintf(stderr, "  -i <proof_file> proof file to read\n");
    fprintf(stderr, "  -s <cache_dir> cache directory\n");
    fprintf(stderr, "  -o <proof_file> proof file to write\n");
    fprintf(stderr, "  -I <offsets> comma-separated offsets from the finalized period (TEST). -I 2 = two periods ago; -I 3,0 = oldest and current (gap in between)\n");
    fprintf(stderr, "  -p url of the prover\n");
    fprintf(stderr, "  --prover-l1 <url> prover of the L1 chain of an L2 (EEZ). Comma-separated like -p. Defaults to the built-in provers of the L1 chain\n");
    fprintf(stderr, "  -m <mode> prover mode: local, remote, hybrid\n");
    fprintf(stderr, "  -L local proof (shorthand for -m local)\n");
    fprintf(stderr, "  -r rpc url\n");
    fprintf(stderr, "  --rpc-l1 <url> execution rpc of the L1 chain of an L2. Comma-separated like -r. Defaults to the built-in rpcs of the L1 chain\n");
    fprintf(stderr, "  -Z oblivious node url (TEE RPC for eth_getProof during eth_call; sets VERIFY_FLAG_OBLIVIOUS)\n");
    fprintf(stderr, "  -b beacon url (for an L2 that settles on L1 (EEZ): beacon url of the L1 chain)\n");
    fprintf(stderr, "  -x checkpointz url (for an L2 that settles on L1 (EEZ): checkpointz url of the L1 chain)\n");
    fprintf(stderr, "  -n <SIGNERS> if set, the verifier uses checkpoints signed by the given signers (multiple addresses are concatinated bytes with 20 bytes each)\n");
    fprintf(stderr, "  -P enable PAP (Pragmatic Adaptive Privacy) mode\n");
    fprintf(stderr, "  -W skip the Weak Subjectivity Period check (VERIFY_FLAG_SKIP_WSP_CHECK). SECURITY: only safe with an alternative trust anchor (witness signatures, hard-coded checkpoint, signed package).\n");
    fprintf(stderr, "  -F skip the beacon fork-schedule refresh (VERIFY_FLAG_SKIP_FORK_SCHEDULE_CHECK). The built-in fork epochs are used.\n");
    fprintf(stderr, "  -A <seconds> max age accepted for proofs targeting the \"latest\" block tag (eth_call/eth_estimateGas/colibri_simulateTransaction; default 60, 0 = disabled)\n");
    fprintf(stderr, "  -G generate and require an eth_getLogs completeness proof over the requested block range (proves no matching log was omitted)\n");
    fprintf(stderr, "  -N Nimbus CL compatibility for local proofs (slot-scan parent lookup, nimbus historical_summaries)\n");
    fprintf(stderr, "  -D Lodestar CL compatibility for local proofs (self-build fallback for LC bootstrap/update via CompactMultiProof)\n");
    fprintf(stderr, "  -O no verifier, just return the proof\n");
    fprintf(stderr, "  --version, -v display version information\n");
    fprintf(stderr, "  -h help\n");
    exit(EXIT_FAILURE);
  }
#ifdef USE_CURL
  char     tmp[1000] = {0};
  buffer_t buf       = stack_buffer(tmp);
#endif
  const char*      period_init            = NULL;
  char*            method                 = NULL;
  chain_id_t       chain_id               = C4_CHAIN_MAINNET;
  buffer_t         args                   = {0};
  char*            input                  = NULL;
  char*            test_dir               = NULL;
  char*            chain_name             = NULL;
  char*            output                 = NULL;
  char*            signers                = NULL;
  bytes32_t        trusted_checkpoint     = {0};
  bool             has_checkpoint         = false;
  bool             use_zk_proof           = false;
  verify_flags_t   verify_flags           = 0;
  char*            oblivious_url          = NULL;
  char*            rpc_url                = NULL;
  char*            rpc_l1_url             = NULL;
  char*            prover_l1_url          = NULL;
  char*            beacon_url             = NULL;
  char*            checkpointz_url        = NULL;
  char*            prover_url             = NULL;
  char*            trace_id               = NULL;
  c4_prover_mode_t prover_mode            = C4_PROVER_MODE_REMOTE;
  bool             prover_mode_set        = false;
  bool             logs_completeness      = false; // enable eth_getLogs completeness proof (prover + verifier flag)
  bool             use_nimbus             = false; // Nimbus CL compatibility for local proofs
  bool             use_lodestar           = false; // Lodestar CL compatibility for local proofs (self-build fallback via CompactMultiProof)
  uint64_t         max_latest_age_seconds = 60;    // 0 disables the freshness check for "latest" proofs
  c4_set_log_level(LOG_ERROR);
  buffer_add_chars(&args, "[");

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--rpc-l1") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "--rpc-l1 requires a URL\n");
        exit(EXIT_FAILURE);
      }
      rpc_l1_url = argv[++i];
      continue;
    }
    if (strcmp(argv[i], "--prover-l1") == 0) {
      if (i + 1 >= argc) {
        fprintf(stderr, "--prover-l1 requires a URL\n");
        exit(EXIT_FAILURE);
      }
      prover_l1_url = argv[++i];
      continue;
    }
    if (*argv[i] == '-') {
      for (char* c = argv[i] + 1; *c; c++) {
        switch (*c) {
          case 'l':
            c4_set_log_level(atoi(argv[++i]));
            break;
#ifdef FILE_STORAGE
          case 's':
            state_data_dir = argv[++i];
            break;
#endif
          case 'c':
            chain_name = argv[++i];
            break;
          case 'i':
            input = argv[++i];
            if (input && (strncmp(input, "http://", 7) == 0 || strncmp(input, "https://", 8) == 0)) {
              prover_url = input;
              input      = NULL;
            }
            break;
          case 'L':
            prover_mode     = C4_PROVER_MODE_LOCAL;
            prover_mode_set = true;
            break;
          case 'm': {
            char* mode = argv[++i];
            if (strcmp(mode, "local") == 0) {
              prover_mode = C4_PROVER_MODE_LOCAL;
            }
            else if (strcmp(mode, "remote") == 0) {
              prover_mode = C4_PROVER_MODE_REMOTE;
            }
            else if (strcmp(mode, "hybrid") == 0) {
              prover_mode = C4_PROVER_MODE_HYBRID;
            }
            else {
              fprintf(stderr, "invalid prover mode: %s (expected: local, remote, hybrid)\n", mode);
              exit(EXIT_FAILURE);
            }
            prover_mode_set = true;
            break;
          }
          case 'p':
            prover_url = argv[++i];
            break;
#ifdef USE_CURL
          case 'n':
            signers = argv[++i];
            break;
          case 'x':
            checkpointz_url = argv[++i];
            break;
          case 'r':
            rpc_url = argv[++i];
            break;
          case 'b':
            beacon_url = argv[++i];
            break;
          case 'Z':
            oblivious_url = argv[++i];
            verify_flags |= VERIFY_FLAG_OBLIVIOUS | VERIFY_FLAG_PAP;
            break;
          case 'T':
            curl_set_config(json_parse(bprintf(&buf, "{\"trace_config\":{\"level\":\"%s\"}}", argv[++i])));
            break;
#endif
#ifdef ETH_ZKPROOF
          case 'z':
            use_zk_proof = true;
            break;
#endif
          case 'P':
            verify_flags |= VERIFY_FLAG_PAP;
            break;
          case 'W':
            verify_flags |= VERIFY_FLAG_SKIP_WSP_CHECK;
            break;
          case 'F':
            verify_flags |= VERIFY_FLAG_SKIP_FORK_SCHEDULE_CHECK;
            break;
          case 'G':
            logs_completeness = true;
            break;
          case 'N':
            use_nimbus = true;
            break;
          case 'D':
            // Lodestar CL compatibility: enables the unofficial CompactMultiProof
            // endpoint used to self-build LC bootstrap/update when the standard
            // beacon endpoints do not return data. Do NOT set for other clients.
            use_lodestar = true;
            break;
          case 'A': {
            if (i + 1 >= argc) {
              fprintf(stderr, "-A requires a value (non-negative integer seconds; 0 disables the check)\n");
              exit(EXIT_FAILURE);
            }
            const char* val = argv[++i];
            // strtoull happily parses "-1" as UINT64_MAX -- explicitly reject signs.
            if (val[0] == '\0' || val[0] == '-' || val[0] == '+') {
              fprintf(stderr, "invalid value for -A: %s (expected non-negative integer seconds)\n", val);
              exit(EXIT_FAILURE);
            }
            char*              end    = NULL;
            unsigned long long parsed = strtoull(val, &end, 10);
            if (end == val || !end || *end != '\0') {
              fprintf(stderr, "invalid value for -A: %s (expected non-negative integer seconds)\n", val);
              exit(EXIT_FAILURE);
            }
            max_latest_age_seconds = (uint64_t) parsed;
            break;
          }
          case 'O':
            verify_flags |= VERIFY_FLAG_PROOF_ONLY;
            break;
          case 'C':
            if (hex_to_bytes(argv[++i], -1, bytes(trusted_checkpoint, 32)) == 32)
              has_checkpoint = true;
            else {
              fprintf(stderr, "invalid blockhash: %s\n", argv[--i]);
              exit(EXIT_FAILURE);
            }
            break;
#ifdef TEST
#ifdef USE_CURL
          case 'I':
            period_init = argv[++i];
            break;
          case 'o':
            output = argv[++i];
            break;
          case 't':
            test_dir = curl_set_test_dir(argv[++i]);
            break;
#endif
#endif
          default:
            fprintf(stderr, "Unknown option: %c\n", *c);
            exit(EXIT_FAILURE);
        }
      }
    }
    else if (method == NULL)
      method = argv[i];
    else {
      if (args.data.len > 1) buffer_add_chars(&args, ",");
      if (*argv[i] == '{' || *argv[i] == '[' || strcmp(argv[i], "true") == 0 || strcmp(argv[i], "false") == 0)
        bprintf(&args, "%s", argv[i]);
      else
        bprintf(&args, "\"%s\"", argv[i]);
    }
  }
  buffer_add_chars(&args, "]");
  json_t default_config = json_parse(get_default_config(chain_name, &chain_id, NULL));
  // An L2 that settles on L1 (EEZ) has no sync committee of its own: the sync state, the
  // trusted checkpoint and all beacon / checkpointz requests belong to its L1 chain.
  // For every other chain this is the chain itself.
  chain_id_t sync_chain_id = c4_get_l1_chain_id_for_l2(chain_id);
#ifdef EL_HEADER_CACHE
  c4_header_cache_load(chain_id);
  c4_prover_header_tags_load(chain_id);
#endif

  if (prover_url)
    set_config("prover", prover_url);
  else {
    json_t provers = json_get(default_config, "prover");
    if (json_len(provers) > 0)
      prover_url = (char*) json_at(provers, 0).start;
  }
  if (prover_mode_set && prover_mode == C4_PROVER_MODE_LOCAL) prover_url = NULL;
  if (rpc_url) set_config("eth_rpc", rpc_url);
  if (rpc_l1_url) set_config("eth_rpc_l1", rpc_l1_url);
  if (prover_l1_url) set_config("prover_l1", prover_l1_url);
#ifdef USE_CURL
  curl_set_chain_id(chain_id);
#endif
  if (beacon_url) set_config("beacon_api", beacon_url);
  if (checkpointz_url) set_config("checkpointz", checkpointz_url);
  if (sync_chain_id != chain_id) {
    // the only consensus layer such an L2 talks to is the one of its L1
    if (beacon_url) set_config("beacon_api_l1", beacon_url);
    if (checkpointz_url) set_config("checkpointz_l1", checkpointz_url);
  }
  if (oblivious_url) set_config("oblivious", oblivious_url);
#ifdef USE_CURL
  if (curl_has_oblivious_nodes()) verify_flags |= VERIFY_FLAG_OBLIVIOUS | VERIFY_FLAG_PAP;
#ifdef TEST
  if (period_init) init_state(sync_chain_id, period_init);
#endif
#endif
  if (c4_chain_type(chain_id) == C4_CHAIN_TYPE_OP) has_checkpoint = true;

  if (has_checkpoint)
    c4_eth_set_trusted_checkpoint(sync_chain_id, trusted_checkpoint);
  else if (c4_get_chain_state(sync_chain_id).status == C4_STATE_SYNC_EMPTY && !use_zk_proof) {
    bytes32_t  checkpoint = {0};
    uint64_t   epoch      = 0;
    c4_state_t state      = {0};
#ifdef USE_CURL
    if (!c4_req_checkpointz_status(&state, sync_chain_id, &epoch, checkpoint) && !state.error) {
      curl_fetch_all(&state);
      if (c4_req_checkpointz_status(&state, sync_chain_id, &epoch, checkpoint))
        c4_eth_set_trusted_checkpoint(sync_chain_id, checkpoint);
    }
    c4_state_free(&state);
#endif
    if (!epoch) {
      fprintf(stderr, "failed to get checkpoint from checkpointz : %s\n", state.error);
      exit(EXIT_FAILURE);
    }
  }
  if (!method) {
    fprintf(stderr, "method is required\n");
    exit(EXIT_FAILURE);
  }

  prover_flags_t prover_flags = 0; // eth_createAccessList is the prover default
  if (use_zk_proof) {
    prover_flags |= C4_PROVER_FLAG_ZK_PROOF;
    verify_flags |= VERIFY_FLAG_ACCEPT_ZK_PROOF;
  }
  if (logs_completeness) {
    prover_flags |= C4_PROVER_FLAG_LOGS_COMPLETENESS;
    verify_flags |= VERIFY_FLAG_LOGS_COMPLETENESS;
  }
  if (use_nimbus) prover_flags |= C4_PROVER_FLAG_NIMBUS;
  if (use_lodestar) prover_flags |= C4_PROVER_FLAG_LODESTAR;
  if (!prover_mode_set) {
    if (input != NULL)
      prover_mode = C4_PROVER_MODE_LOCAL;
    else if (prover_url != NULL)
      prover_mode = C4_PROVER_MODE_REMOTE;
    else
      prover_mode = C4_PROVER_MODE_LOCAL;
  }

  c4_rpc_ctx_t* ctx = c4_rpc_ctx_create(method, (char*) args.data.data, chain_id,
                                        prover_flags, verify_flags, prover_mode);

  if (max_latest_age_seconds > 0) {
    // Compute the lower bound on the host wallclock and forward to the verifier.
    // The C core never reads the clock so it stays portable for WASM/embedded.
    time_t  now   = time(NULL);
    int64_t lower = (int64_t) now - (int64_t) max_latest_age_seconds;
    c4_rpc_ctx_set_min_latest_block_ts(ctx, lower > 0 ? (uint64_t) lower : 0);
  }

  if (input) {
    ctx->proof       = bytes_read(input);
    ctx->proof_owned = true;
  }

  if (signers) {
    c4_rpc_ctx_set_witness_keys(ctx, signers);
    if (!ctx->witness_keys.data || ctx->witness_keys.len % 20 != 0) {
      fprintf(stderr, "invalid signers: %s\n", signers);
      c4_rpc_ctx_free(ctx);
      exit(EXIT_FAILURE);
    }
  }

  c4_status_t status;
  while ((status = c4_rpc_execute(ctx)) == C4_PENDING) {
#ifdef USE_CURL
    c4_state_t* state = c4_rpc_get_state(ctx);
    if (state) curl_fetch_all(state);
#else
    fprintf(stderr, "require data, but no curl installed");
    c4_rpc_ctx_free(ctx);
    exit(EXIT_FAILURE);
#endif
  }

  if (output && ctx->proof.data)
    bytes_write(ctx->proof, fopen(output, "w"), true);

  if (status == C4_SUCCESS && (ctx->verifier.flags & VERIFY_FLAG_REVERTED)) {
    // EVM revert is a fully verified outcome but signals failure to the user.
    // We surface the revert data on stderr (so it doesn't get mixed into the
    // result stream) and exit with a non-zero status. test_dir captures the
    // revert as a regression fixture.
    if (test_dir) {
      char* filename = bprintf(NULL, "%s/test.json", test_dir);
      char* content  = bprintf(NULL, "{\n  \"method\":\"%s\",\n  \"params\":%J,\n  \"chain_id\": %l,\n  \"pap\": %s,\n  \"prover_mode\": \"%s\",\n  \"remote_prover\": %s,\n  \"reverted\": true,\n  \"revert_data\": %Z\n}",
                               ctx->verifier.method, ctx->verifier.args, chain_id,
                              verify_flags & VERIFY_FLAG_PAP ? "true" : "false",
                              prover_mode == C4_PROVER_MODE_LOCAL ? "local" : (prover_mode == C4_PROVER_MODE_HYBRID ? "hybrid" : "remote"),
                              (prover_mode == C4_PROVER_MODE_REMOTE || prover_mode == C4_PROVER_MODE_PROXY) ? "true" : "false",
                               ctx->verifier.data);
      bytes_write(bytes(content, strlen(content)), fopen(filename, "w"), true);
      safe_free(filename);
      safe_free(content);
    }
    fprintf(stderr, "execution reverted\n");
    if (ctx->verifier.data.bytes.len)
      print_hex(stderr, ctx->verifier.data.bytes, "revert data: 0x", "\n");
    else
      fprintf(stderr, "revert data: (empty)\n");
    c4_rpc_ctx_free(ctx);
#ifdef EL_HEADER_CACHE
    c4_header_cache_save(chain_id);
    c4_prover_header_tags_save(chain_id);
#endif
    return EXIT_FAILURE;
  }

  if (status == C4_SUCCESS) {
    if (test_dir) {
      char* filename = bprintf(NULL, "%s/test.json", test_dir);
      char* content  = bprintf(NULL, "{\n  \"method\":\"%s\",\n  \"params\":%J,\n  \"chain_id\": %l,\n  \"pap\": %s,\n  \"prover_mode\": \"%s\",\n  \"remote_prover\": %s,\n  \"expected_result\": %Z\n}",
                               ctx->verifier.method, ctx->verifier.args, chain_id,
                              verify_flags & VERIFY_FLAG_PAP ? "true" : "false",
                              prover_mode == C4_PROVER_MODE_LOCAL ? "local" : (prover_mode == C4_PROVER_MODE_HYBRID ? "hybrid" : "remote"),
                              (prover_mode == C4_PROVER_MODE_REMOTE || prover_mode == C4_PROVER_MODE_PROXY) ? "true" : "false",
                               ctx->verifier.data);
      bytes_write(bytes(content, strlen(content)), fopen(filename, "w"), true);
      safe_free(filename);
      safe_free(content);
    }
    if (verify_flags & VERIFY_FLAG_PROOF_ONLY)
      fwrite(ctx->proof.data, 1, ctx->proof.len, stdout);
    else
      ssz_dump_to_file_no_quotes(stdout, ctx->verifier.data);
    fflush(stdout);
    c4_rpc_ctx_free(ctx);
#ifdef EL_HEADER_CACHE
    c4_header_cache_save(chain_id);
    c4_prover_header_tags_save(chain_id);
#endif

    return EXIT_SUCCESS;
  }

  c4_state_t* state = c4_rpc_get_state(ctx);
  char*       error = state ? state->error : ctx->error;
  fprintf(stderr, "Error: %s\n", error ? error : "unknown error");

  c4_rpc_ctx_free(ctx);
  return EXIT_FAILURE;
}
