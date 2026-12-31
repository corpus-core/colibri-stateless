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

// Heze through the light-client builders of prover and server.
//
// A synthetic beacon chain answers every request: three blocks (finalized,
// attested, signing) derived from the spec fixtures `ssz/block_{gloas,heze}.ssz`,
// and a state tree that is only real where the light client looks (both sync
// committees and the finalized root). The registered test chain activates Gloas
// at period 1 (epoch 256) and Heze in the middle of it (epoch 384), so period 2
// starts in Heze.
//
// The server part drives the real entry points (`c4_ps_build_lcu`,
// `c4_handle_finalized_checkpoint`) on a server loop owned by the test.

#include "unity.h"

#if defined(HTTP_SERVER) && defined(PROVER) && defined(PROVER_CACHE)

#include "beacon_types.h"
#include "bytes.h"
#include "c4_assert.h"
#include "chains.h"
#include "chains/eth/prover/bootstrap_gloas.h"
#include "chains/eth/prover/lcu_gloas.h"
#include "chains/eth/server/eth_conf.h"
#include "chains/eth/server/handler.h"
#include "chains/eth/server/period_store.h"
#include "crypto.h"
#include "el_header.h"
#include "json.h"
#include "rlp.h"
#include "ssz.h"
#include "state.h"
#include "test_server_helper.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#define RMDIR(p) _rmdir(p)
#else
#define MKDIR(p) mkdir(p, 0755)
#define RMDIR(p) rmdir(p)
#endif

#define TEST_CHAIN       ((chain_id_t) 424243)
#define GLOAS_EPOCH      256ULL
#define HEZE_EPOCH       384ULL
#define SLOTS_PER_EPOCH  32ULL
#define SLOTS_PER_PERIOD 8192ULL

static const char CHAIN_JSON[] =
    "{\"chain_id\":424243,"
    "\"genesis_validators_root\":\"0x4b363db94e286120d76eb905340fdd4e54bfe9f06bf33ff6cf5ad27f511bfe95\","
    "\"fork_epochs\":[0,0,0,0,0,0,256,384],"
    "\"fork_versions\":[\"0x11223300\",\"0x11223301\",\"0x11223302\",\"0x11223303\",\"0x11223304\","
    "\"0x11223305\",\"0x11223306\",\"0x11223307\",\"0x11223308\"],"
    "\"slots_per_epoch_bits\":5,\"epochs_per_period_bits\":8,\"blob_params\":[[0,9]]}";

// :: Synthetic beacon chain

typedef struct {
  ssz_ob_t  signed_block;
  bytes32_t root;
  bytes32_t state_root;
  bytes32_t finalized_root; // leaf of the state tree at gindex 735
} test_block_t;

enum { FINALIZED = 0,
       ATTESTED  = 1,
       SIGNING   = 2 };

static test_block_t blocks[3];
static char*        raw_block_json; // answer to debug_getRawBlock
static bytes32_t    el_hash;
static int          request_count;
static char         unexpected_request[256];
static char         work_dir[512];
static int          mock_file_count;

/**
 * Computes a node of the SyncCommittee subtree. Pubkey `i` starts with the bytes
 * of `i`; the aggregate key is the constant 0xaa.
 *
 * @param g gindex relative to the SyncCommittee root
 * @param out receives the node hash
 */
static void sync_committee_node(gindex_t g, bytes32_t out) {
  memset(out, 0, 32);
  if (g >= 2048) { // chunk of a pubkey: 32 bytes, then 16 bytes and padding
    uint32_t chunk = (uint32_t) (g - 2048);
    memset(out, 0x11, chunk % 2 ? 16 : 32);
    out[0] = (uint8_t) (chunk / 2);
    out[1] = (uint8_t) ((chunk / 2) >> 8);
  }
  else if (g == 6 || g == 7) // chunks of the aggregate pubkey
    memset(out, 0xaa, g == 6 ? 32 : 16);
  else {
    bytes32_t left = {0}, right = {0};
    sync_committee_node(g * 2, left);
    sync_committee_node(g * 2 + 1, right);
    sha256_merkle(bytes(left, 32), bytes(right, 32), out);
  }
}

/**
 * Checks whether `ancestor` lies on the path from `g` to the root.
 *
 * @param ancestor gindex of the possible ancestor
 * @param g gindex of the node
 * @return `true` if `ancestor` is `g` or above it
 */
static bool is_ancestor(gindex_t ancestor, gindex_t g) {
  while (g > ancestor) g >>= 1;
  return g == ancestor;
}

/**
 * Computes a node of the state tree of a block. Subtrees the light client does
 * not read are replaced by a constant derived from their gindex.
 *
 * @param block block the state belongs to
 * @param g gindex in the `BeaconState`
 * @param out receives the node hash
 */
static void state_node(const test_block_t* block, gindex_t g, bytes32_t out) {
  if (g == 735)
    memcpy(out, block->finalized_root, 32);
  else if (is_ancestor(2945, g) || is_ancestor(2946, g)) {
    gindex_t rel = 1;
    int      len = 0;
    for (gindex_t n = g; n > 2946; n >>= 1) len++;
    for (int i = len - 1; i >= 0; i--) rel = rel * 2 + ((g >> i) & 1);
    sync_committee_node(rel, out);
  }
  else if (is_ancestor(g, 735) || is_ancestor(g, 2945) || is_ancestor(g, 2946)) {
    bytes32_t left = {0}, right = {0};
    state_node(block, g * 2, left);
    state_node(block, g * 2 + 1, right);
    sha256_merkle(bytes(left, 32), bytes(right, 32), out);
  }
  else {
    memset(out, 0, 32);
    uint64_to_le(out, g);
  }
}

/**
 * Appends the leaves a compact multiproof descriptor asks for, in preorder.
 *
 * @param block block whose state is proven
 * @param descriptor descriptor bits, most significant bit first
 * @param bit cursor into the descriptor
 * @param g current gindex
 * @param leaves receives 32 bytes per leaf
 */
static void append_leaves(const test_block_t* block, bytes_t descriptor, uint32_t* bit, gindex_t g, buffer_t* leaves) {
  TEST_ASSERT_TRUE_MESSAGE(*bit < descriptor.len * 8, "descriptor ended early");
  bool is_leaf = (descriptor.data[*bit >> 3] >> (7 - (*bit & 7))) & 1;
  (*bit)++;
  if (is_leaf) {
    bytes32_t node = {0};
    state_node(block, g, node);
    buffer_append(leaves, bytes(node, 32));
    return;
  }
  append_leaves(block, descriptor, bit, g * 2, leaves);
  append_leaves(block, descriptor, bit, g * 2 + 1, leaves);
}

/**
 * Creates a block for `slot` from the fixture of the fork active at that slot.
 *
 * @param block block to fill; `finalized_root` must be set
 * @param slot slot of the block
 * @param parent_root root of the parent block
 */
static void make_block(test_block_t* block, uint64_t slot, const uint8_t* parent_root) {
  fork_id_t fork      = c4_chain_fork_id(TEST_CHAIN, slot / SLOTS_PER_EPOCH);
  block->signed_block = (ssz_ob_t) {
      .bytes = read_testdata(fork == C4_FORK_HEZE ? "ssz/block_heze.ssz" : "ssz/block_gloas.ssz"),
      .def   = eth_ssz_type_for_fork(ETH_SSZ_SIGNED_BEACON_BLOCK_CONTAINER, fork, TEST_CHAIN)};
  TEST_ASSERT_NOT_NULL(block->signed_block.bytes.data);
  TEST_ASSERT_NOT_NULL(block->signed_block.def);

  // all patched fields have a fixed size, so they are overwritten in place
  ssz_ob_t message = ssz_get(&block->signed_block, "message");
  ssz_ob_t body    = ssz_get(&message, "body");
  ssz_ob_t bid     = ssz_get(&body, "signedExecutionPayloadBid");
  bid              = ssz_get(&bid, "message");
  state_node(block, 1, block->state_root);
  uint64_to_le(ssz_get(&message, "slot").bytes.data, slot);
  memcpy(ssz_get(&message, "parentRoot").bytes.data, parent_root, 32);
  memcpy(ssz_get(&message, "stateRoot").bytes.data, block->state_root, 32);
  memcpy(ssz_get(&bid, "parentBlockHash").bytes.data, el_hash, 32);
  memset(ssz_get(&body, "syncAggregate").bytes.data, 0xff, 64); // a block without votes is skipped as signing block
  ssz_hash_tree_root(message, block->root);
}

/** Frees all blocks of the synthetic chain. */
static void free_chain(void) {
  for (int i = 0; i < 3; i++) safe_free(blocks[i].signed_block.bytes.data);
  memset(blocks, 0, sizeof(blocks));
}

/**
 * Builds the finalized, attested and signing block.
 *
 * @param finalized_slot slot of the finalized block
 * @param attested_slot slot of the attested block; the signing block follows directly
 */
static void make_chain(uint64_t finalized_slot, uint64_t attested_slot) {
  free_chain();
  bytes32_t zero = {0};
  make_block(&blocks[FINALIZED], finalized_slot, zero);
  memcpy(blocks[ATTESTED].finalized_root, blocks[FINALIZED].root, 32);
  make_block(&blocks[ATTESTED], attested_slot, blocks[FINALIZED].root);
  make_block(&blocks[SIGNING], attested_slot + 1, blocks[ATTESTED].root);
}

/** Creates the execution block every bid refers to. */
static void make_execution_block(void) {
  bytes_t raw = read_testdata("eth_getLogs_electra/eth_getBlockByNumber_0x1564967_false.json");
  TEST_ASSERT_NOT_NULL(raw.data);
  char* block = json_new_string(json_get(json_parse((char*) raw.data), "result"));
  char* gloas = bprintf(NULL, "{\"slotNumber\":\"0x1\",\"blockAccessListHash\":\"0x1111111111111111111111111111111111111111111111111111111111111111\",%s", block + 1);

  c4_state_t state  = {0};
  bytes_t    header = {0};
  TEST_ASSERT_EQUAL_INT(C4_SUCCESS, eth_el_header_build_from_json(&state, &header, C4_FORK_GLOAS, json_parse(gloas)));
  keccak(header, el_hash);

  uint8_t  empty_lists[3] = {0xc0, 0xc0, 0xc0}; // transactions, ommers, withdrawals
  buffer_t rlp            = {0};
  buffer_append(&rlp, header);
  buffer_append(&rlp, bytes(empty_lists, 3));
  rlp_to_list(&rlp);
  raw_block_json = bprintf(NULL, "{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":\"0x%x\"}", rlp.data);

  buffer_free(&rlp);
  c4_state_free(&state);
  safe_free(header.data);
  safe_free(gloas);
  safe_free(block);
  safe_free(raw.data);
}

/**
 * Finds the block whose root (or state root) follows `prefix` in a URL.
 *
 * @param url requested URL
 * @param prefix text directly before the hex value
 * @param by_state compare with the state root instead of the block root
 * @return index into `blocks`, or -1
 */
static int find_block(const char* url, const char* prefix, bool by_state) {
  const char* hex = strstr(url, prefix);
  if (!hex) return -1;
  bytes32_t root = {0};
  hex_to_bytes(hex + strlen(prefix), 64, bytes(root, 32));
  for (int i = 0; i < 3; i++)
    if (memcmp(root, by_state ? blocks[i].state_root : blocks[i].root, 32) == 0) return i;
  return -1;
}

/**
 * Answers a beacon or RPC request from the synthetic chain.
 *
 * @param url requested URL (absolute or relative)
 * @param payload request body or NULL
 * @return heap-allocated response, or empty if the request is unknown
 */
static bytes_t answer(const char* url, const char* payload) {
  int idx;
  if (payload && strstr(payload, "debug_getRawBlock"))
    return bytes_dup(bytes(raw_block_json, strlen(raw_block_json)));
  if (strstr(url, "beacon/blocks/head"))
    return bytes_dup(blocks[SIGNING].signed_block.bytes);
  if ((idx = find_block(url, "beacon/blocks/0x", false)) >= 0)
    return bytes_dup(blocks[idx].signed_block.bytes);
  if (strstr(url, "states/head/finality_checkpoints")) {
    bytes_t root = bytes(blocks[FINALIZED].root, 32);
    char*   json = bprintf(NULL, "{\"data\":{\"current_justified\":{\"epoch\":\"1\",\"root\":\"0x%x\"},\"finalized\":{\"epoch\":\"1\",\"root\":\"0x%x\"}}}", root, root);
    return bytes(json, strlen(json));
  }
  if ((idx = find_block(url, "headers?parent_root=0x", false)) >= 0 && idx < SIGNING) {
    test_block_t* child     = &blocks[idx + 1];
    ssz_ob_t      message   = ssz_get(&child->signed_block, "message");
    bytes32_t     body_root = {0};
    ssz_hash_tree_root(ssz_get(&message, "body"), body_root);
    char* json = bprintf(NULL, "{\"data\":[{\"root\":\"0x%x\",\"canonical\":true,\"header\":{\"message\":{\"slot\":\"%l\",\"proposer_index\":\"%l\",\"parent_root\":\"0x%x\",\"state_root\":\"0x%x\",\"body_root\":\"0x%x\"}}}]}",
                         bytes(child->root, 32), ssz_get_uint64(&message, "slot"), ssz_get_uint64(&message, "proposerIndex"),
                         bytes(blocks[idx].root, 32), bytes(child->state_root, 32), bytes(body_root, 32));
    return bytes(json, strlen(json));
  }
  if ((idx = find_block(url, "beacon/proof/state/0x", true)) >= 0) {
    const char* format = strstr(url, "format=0x");
    TEST_ASSERT_NOT_NULL(format);
    format += 9;
    bytes_t  descriptor = bytes(safe_malloc(strlen(format) / 2), strlen(format) / 2);
    uint32_t bit        = 0;
    buffer_t leaves     = {0};
    buffer_t response   = {0};
    uint8_t  offsets[8] = {8};
    hex_to_bytes(format, (int) strlen(format), descriptor);
    append_leaves(&blocks[idx], descriptor, &bit, 1, &leaves);
    uint32_to_le(offsets + 4, 8 + leaves.data.len);
    buffer_append(&response, bytes(offsets, 8));
    buffer_append(&response, leaves.data);
    buffer_append(&response, descriptor);
    buffer_free(&leaves);
    safe_free(descriptor.data);
    return response.data;
  }
  return NULL_BYTES;
}

// :: Harness

/**
 * Returns the path of a mock response file.
 *
 * @param index number of the response
 * @param out buffer of 600 bytes
 */
static void mock_path(int index, char* out) {
  snprintf(out, 600, "%s/response_%d", work_dir, index);
}

/**
 * URL rewriter of the server's HTTP client: stores the answer in a file and
 * returns its file:// URL. Unknown requests point to a missing file (HTTP 404).
 *
 * @param url requested URL
 * @param payload request body or NULL
 * @return heap-allocated file:// URL
 */
static char* rewrite_url(const char* url, const char* payload) {
  char path[600];
  request_count++;
  mock_path(mock_file_count++, path);
  bytes_t response = answer(url, payload);
  if (response.data) {
    FILE* f = fopen(path, "wb");
    fwrite("# HTTP 200\n", 1, 11, f);
    fwrite(response.data, 1, response.len, f);
    fclose(f);
    safe_free(response.data);
  }
  else
    snprintf(unexpected_request, sizeof(unexpected_request), "%s %s", url, payload ? payload : "");
  char* result = safe_malloc(700);
  snprintf(result, 700, "file://%s", path);
  return result;
}

void setUp(void) {
  c4_state_t state = {0};
  TEST_ASSERT_TRUE_MESSAGE(c4_register_chain(&state, C4_CHAIN_TYPE_ETHEREUM, json_parse(CHAIN_JSON)), state.error ? state.error : "register chain");
  make_execution_block();
  snprintf(work_dir, sizeof(work_dir), "%s/server/heze_lcu_tests", TESTDATA_DIR);
  MKDIR(work_dir);
  mock_file_count       = 0;
  unexpected_request[0] = 0;

  memset(&http_server, 0, sizeof(http_server));
  http_server.port                       = TEST_PORT;
  http_server.host                       = TEST_HOST;
  http_server.chain_id                   = TEST_CHAIN;
  http_server.rpc_nodes                  = "http://eth-rpc-1:8545";
  http_server.beacon_nodes               = "http://beacon-1:5051";
  http_server.prover_flags               = C4_PROVER_FLAG_LODESTAR;
  eth_config.period_store                = NULL;
  eth_config.period_backfill_max_periods = 0;
  c4_test_url_rewriter                   = rewrite_url;
  c4_prover_cache_cleanup(0xffffffffffffffffULL, 0);
  TEST_ASSERT_EQUAL_INT(0, c4_server_start(&server_instance, http_server.port));
  request_count = 0;
}

void tearDown(void) {
  c4_server_stop(&server_instance);
  c4_test_url_rewriter    = NULL;
  eth_config.period_store = NULL;
  for (int i = 0; i < mock_file_count; i++) {
    char path[600];
    mock_path(i, path);
    remove(path);
  }
  for (int period = 0; period < 3; period++) {
    char path[600];
    snprintf(path, sizeof(path), "%s/%d/" C4_PS_LCU_SSZ, work_dir, period);
    remove(path);
    snprintf(path, sizeof(path), "%s/%d", work_dir, period);
    RMDIR(path);
  }
  RMDIR(work_dir);
  free_chain();
  safe_free(raw_block_json);
  raw_block_json = NULL;
  c4_prover_cache_cleanup(0xffffffffffffffffULL, 0);
  c4_eth_reset_chain_spec_registry();
  c4_reset_chain_registry();
}

/** Runs one iteration of the server loop. */
static void run_loop_once(void) {
  c4_server_run_once(&server_instance);
  c4_sleep_us(1000);
}

/**
 * Checks a light-client header against the block it was built from.
 *
 * @param header Gloas-layout light-client header
 * @param block expected block
 */
static void assert_lc_header(ssz_ob_t header, test_block_t* block) {
  ssz_ob_t  beacon = ssz_get(&header, "beacon");
  bytes32_t root = {0}, leaf = {0}, body_root = {0};
  ssz_hash_tree_root(beacon, root);
  TEST_ASSERT_EQUAL_UINT8_ARRAY_MESSAGE(block->root, root, 32, "header root");
  memcpy(leaf, ssz_get(&header, "executionBlockHash").bytes.data, 32);
  TEST_ASSERT_EQUAL_UINT8_ARRAY_MESSAGE(el_hash, leaf, 32, "execution block hash");
  ssz_verify_single_merkle_proof(ssz_get(&header, "executionBranch").bytes, leaf, 2856, body_root);
  TEST_ASSERT_EQUAL_UINT8_ARRAY_MESSAGE(ssz_get(&beacon, "bodyRoot").bytes.data, body_root, 32, "execution branch");
}

/**
 * Checks a sync committee and its branch against the state root of a block.
 *
 * @param committee sync committee
 * @param branch Merkle branch
 * @param gindex position in the `BeaconState`
 * @param block block whose state root is expected
 */
static void assert_committee(ssz_ob_t committee, ssz_ob_t branch, gindex_t gindex, test_block_t* block) {
  bytes32_t leaf = {0}, root = {0};
  ssz_hash_tree_root(committee, leaf);
  ssz_verify_single_merkle_proof(branch.bytes, leaf, gindex, root);
  TEST_ASSERT_EQUAL_UINT8_ARRAY_MESSAGE(block->state_root, root, 32, "sync committee branch");
}

/**
 * Checks a bootstrap for the finalized block.
 *
 * @param data bootstrap bytes
 * @param fork fork used to resolve the type
 */
static void assert_bootstrap(bytes_t data, fork_id_t fork) {
  ssz_ob_t bootstrap = {.bytes = data, .def = eth_get_light_client_bootstrap(fork)};
  TEST_ASSERT_EQUAL_UINT32(C4_GLOAS_BOOTSTRAP_SIZE, data.len);
  TEST_ASSERT_TRUE(ssz_is_valid(bootstrap, true, NULL));
  assert_lc_header(ssz_get(&bootstrap, "header"), &blocks[FINALIZED]);
  assert_committee(ssz_get(&bootstrap, "currentSyncCommittee"), ssz_get(&bootstrap, "currentSyncCommitteeBranch"), 2945, &blocks[FINALIZED]);
}

/**
 * Lets the server build the update of a period and checks the stored file.
 *
 * @param period sync committee period
 * @param fork expected fork of the attested header
 */
static void assert_self_built_lcu(uint64_t period, fork_id_t fork) {
  char        path[600];
  struct stat st = {0};
  snprintf(path, sizeof(path), "%s/%d/" C4_PS_LCU_SSZ, work_dir, (int) period);
  eth_config.period_store = work_dir;
  c4_ps_build_lcu(period);
  for (int i = 0; i < 5000 && !(stat(path, &st) == 0 && st.st_size == C4_GLOAS_LCU_WIRE_SIZE); i++) run_loop_once();
  TEST_ASSERT_EQUAL_STRING_MESSAGE("", unexpected_request, "request without an answer");
  TEST_ASSERT_EQUAL_INT_MESSAGE(C4_GLOAS_LCU_WIRE_SIZE, (int) st.st_size, "the update was not written");
  for (int i = 0; i < 20; i++) run_loop_once(); // let the write callback release its data

  uint8_t wire[C4_GLOAS_LCU_WIRE_SIZE];
  FILE*   f = fopen(path, "rb");
  TEST_ASSERT_NOT_NULL(f);
  TEST_ASSERT_EQUAL_size_t(sizeof(wire), fread(wire, 1, sizeof(wire), f));
  fclose(f);

  uint8_t digest[4] = {0};
  TEST_ASSERT_TRUE(c4_eth_compute_fork_digest(TEST_CHAIN, fork, digest));
  TEST_ASSERT_EQUAL_UINT8_ARRAY_MESSAGE(digest, wire + 8, 4, "fork digest of the attested slot");

  ssz_ob_t update = {.bytes = bytes(wire + C4_GLOAS_LCU_WIRE_PREFIX_SIZE, C4_GLOAS_LCU_SSZ_SIZE), .def = eth_get_light_client_update(fork)};
  TEST_ASSERT_TRUE(ssz_is_valid(update, true, NULL));
  assert_lc_header(ssz_get(&update, "attestedHeader"), &blocks[ATTESTED]);
  assert_lc_header(ssz_get(&update, "finalizedHeader"), &blocks[FINALIZED]);
  assert_committee(ssz_get(&update, "nextSyncCommittee"), ssz_get(&update, "nextSyncCommitteeBranch"), 2946, &blocks[ATTESTED]);
  bytes32_t root = {0};
  ssz_verify_single_merkle_proof(ssz_get(&update, "finalityBranch").bytes, blocks[FINALIZED].root, 735, root);
  TEST_ASSERT_EQUAL_UINT8_ARRAY_MESSAGE(blocks[ATTESTED].state_root, root, 32, "finality branch");
}

// :: Tests

/** The test chain resolves to the forks the scenarios below rely on. */
void test_heze_chain_schedule(void) {
  uint8_t gloas[4] = {0}, heze[4] = {0};
  TEST_ASSERT_EQUAL_INT(C4_FORK_FULU, c4_chain_fork_id(TEST_CHAIN, GLOAS_EPOCH - 1));
  TEST_ASSERT_EQUAL_INT(C4_FORK_GLOAS, c4_chain_fork_id(TEST_CHAIN, HEZE_EPOCH - 1));
  TEST_ASSERT_EQUAL_INT(C4_FORK_HEZE, c4_chain_fork_id(TEST_CHAIN, HEZE_EPOCH));
  TEST_ASSERT_TRUE(c4_eth_compute_fork_digest(TEST_CHAIN, C4_FORK_GLOAS, gloas));
  TEST_ASSERT_TRUE(c4_eth_compute_fork_digest(TEST_CHAIN, C4_FORK_HEZE, heze));
  TEST_ASSERT_NOT_EQUAL_INT(0, memcmp(gloas, heze, 4));
}

/** The prover builds a bootstrap for a Heze block root. */
void test_heze_bootstrap_by_root(void) {
  make_chain(2 * SLOTS_PER_PERIOD + 100, 2 * SLOTS_PER_PERIOD + 164);
  prover_ctx_t ctx       = {.chain_id = TEST_CHAIN, .flags = C4_PROVER_FLAG_LODESTAR};
  bytes_t      bootstrap = NULL_BYTES;
  c4_status_t  status;
  while ((status = c4_create_gloas_bootstrap_by_root(&ctx, blocks[FINALIZED].root, &bootstrap)) == C4_PENDING) {
    data_request_t* req = c4_state_get_pending_request(&ctx.state);
    TEST_ASSERT_NOT_NULL(req);
    for (; req; req = c4_state_get_pending_request(&ctx.state)) {
      char* payload = req->payload.data ? bprintf(NULL, "%J", json_parse((char*) req->payload.data)) : NULL;
      req->response = answer(req->url ? req->url : "", payload);
      TEST_ASSERT_NOT_NULL_MESSAGE(req->response.data, req->url ? req->url : payload);
      safe_free(payload);
    }
  }
  TEST_ASSERT_EQUAL_INT_MESSAGE(C4_SUCCESS, status, ctx.state.error ? ctx.state.error : "bootstrap failed");
  assert_bootstrap(bootstrap, C4_FORK_HEZE);
  safe_free(bootstrap.data);
  c4_state_free(&ctx.state);
}

/** A period that starts in Heze is built and carries the Heze digest. */
void test_heze_lcu(void) {
  make_chain(2 * SLOTS_PER_PERIOD + 100, 2 * SLOTS_PER_PERIOD + 164);
  assert_self_built_lcu(2, C4_FORK_HEZE);
}

/**
 * The period starts in Gloas and the finalized block is still Gloas, but the
 * attested block is already Heze: the digest must follow the attested block.
 */
void test_heze_lcu_across_the_fork(void) {
  make_chain(HEZE_EPOCH * SLOTS_PER_EPOCH - 32, HEZE_EPOCH * SLOTS_PER_EPOCH + 1);
  assert_self_built_lcu(1, C4_FORK_HEZE);
}

/** Gloas updates keep the Gloas digest. */
void test_gloas_lcu_keeps_its_digest(void) {
  make_chain(GLOAS_EPOCH * SLOTS_PER_EPOCH + 32, GLOAS_EPOCH * SLOTS_PER_EPOCH + 96);
  assert_self_built_lcu(1, C4_FORK_GLOAS);
}

/** A period before Gloas has another light-client layout and is not self-built. */
void test_pre_gloas_period_is_not_built(void) {
  eth_config.period_store = work_dir;
  c4_ps_build_lcu(0);
  for (int i = 0; i < 50; i++) run_loop_once();
  TEST_ASSERT_EQUAL_INT(0, request_count);
}

/** A finalized Heze checkpoint precomputes the bootstrap into the prover cache. */
void test_heze_finalized_checkpoint_precomputes_bootstrap(void) {
  make_chain(2 * SLOTS_PER_PERIOD + 96, 2 * SLOTS_PER_PERIOD + 164);
  prover_ctx_t ctx    = {.chain_id = TEST_CHAIN};
  bytes32_t    key    = {0};
  const void*  cached = NULL;
  c4_gloas_bootstrap_cache_key(blocks[FINALIZED].root, key);
  char* checkpoint = bprintf(NULL, "{\"block\":\"0x%x\",\"state\":\"0x%x\",\"epoch\":\"%l\"}",
                             bytes(blocks[FINALIZED].root, 32), bytes(blocks[FINALIZED].state_root, 32),
                             (2 * SLOTS_PER_PERIOD + 96) / SLOTS_PER_EPOCH);
  c4_handle_finalized_checkpoint(json_parse(checkpoint));
  for (int i = 0; i < 5000 && !(cached = c4_prover_cache_get(&ctx, key)); i++) run_loop_once();
  TEST_ASSERT_NOT_NULL_MESSAGE(cached, unexpected_request[0] ? unexpected_request : "bootstrap was not cached");
  assert_bootstrap(bytes((uint8_t*) cached, C4_GLOAS_BOOTSTRAP_SIZE), C4_FORK_HEZE);
  safe_free(checkpoint);
  c4_state_free(&ctx.state);
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_heze_chain_schedule);
  RUN_TEST(test_heze_bootstrap_by_root);
  RUN_TEST(test_heze_lcu);
  RUN_TEST(test_heze_lcu_across_the_fork);
  RUN_TEST(test_gloas_lcu_keeps_its_digest);
  RUN_TEST(test_pre_gloas_period_is_not_built);
  RUN_TEST(test_heze_finalized_checkpoint_precomputes_bootstrap);
  return UNITY_END();
}

#else

void setUp(void) {}
void tearDown(void) {}

int main(void) {
  UNITY_BEGIN();
  return UNITY_END();
}

#endif
