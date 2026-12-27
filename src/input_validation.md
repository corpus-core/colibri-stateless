: Ethereum

:: Input Validation

Every byte that reaches Colibri from outside the library is untrusted. This page documents where such data enters, how and where it is validated before the code reads it, and which rules a new code path must follow. It complements the [Threat Model](chains/eth/threat_model.md), which covers the cryptographic trust model, and the [Limits](limits.md), which list the hard size bounds.

The page is also meant as an index for audits: every entry names the function that validates the data, so a reviewer can check the remaining code paths for reads that happen before or without that validation.

All bindings (JavaScript/WASM, Node.js addon, Python, Kotlin/Java, Swift, Dart, Rust, Go) and the CLI tools reach the core only through the host API in `src/api/` (`colibri.h`, `colibri_common.h`). The HTTP prover server (`src/server/`) is a separate entry point for HTTP clients. It is not covered here.

## Principles

1. **Untrusted by default.** Data from the host, from a remote prover, from RPC or Beacon API nodes and from storage is untrusted for memory safety. The host is trusted only for its own intent (which method to call, which chain, which flags).
2. **Validate before the first access.** A response is checked with `ssz_is_valid()` (SSZ) or `json_validate()` / `CHECK_JSON()` (JSON) before any field is read. Raw binary formats that are not SSZ are parsed with explicit bounds checks on every length field.
3. **Validate once, then trust.** After a successful check the request is marked `req->validated = true`, and later passes read the data without checking again. The validation state belongs to exactly one response buffer: whenever the buffer is replaced or dropped, `validated` is reset.
4. **Fail closed.** Invalid input ends the request with an error. Security-relevant settings that are present but malformed (for example witness keys) are rejected instead of being ignored, because ignoring them would allow more than the caller asked for.
5. **Every text buffer is NUL-terminated.** The JSON parser stops at the end of a token or at the first NUL byte. Every buffer that may be parsed as JSON therefore carries a NUL byte after `len` (see [Response contract](#response-contract)).

## Trust boundaries

| Source | Reaches the core through | Trust | Checked for |
| --- | --- | --- | --- |
| Host application | arguments of the `src/api` functions | intent trusted, data untrusted | shape and size (JSON array, hex length, enum range) |
| Proof | `c4_verify_create_ctx`, remote prover response | untrusted | `ssz_is_valid()` against the request container of the chain |
| Responses to data requests | `c4_req_set_response` / `c4_req_set_error` | untrusted | `ssz_is_valid()` or `json_validate()` per request type |
| Storage plugin | `storage_plugin_t.get` | integrity trusted, structure untrusted | exact sizes, SSZ validity, hashes where available |
| Trusted checkpoint, witness keys | `c4_set_checkpoint`, `c4_rpc_set_witness_keys` | trust anchor chosen by the host | exact hex length |

Storage holds the trust anchor itself (the sync committee keys), so whoever can write to it can replace that anchor. Colibri does not try to detect such a replacement. It does check the structure of everything it loads, so a truncated or corrupted entry leads to a fresh sync instead of a memory error.

## Host API entry points

| Function | Untrusted input | Validation | Where |
| --- | --- | --- | --- |
| `c4_create_prover_ctx` | `method`, `params`, `chain_id`, `flags` | `method` must not be NULL. `params` must parse as a JSON array, the token is copied into its own NUL-terminated buffer. Each prover validates its own parameters. | `c4_prover_create` (`src/prover/prover.c`) |
| `c4_verify_create_ctx` | `proof`, `method`, `args`, `chain_id`, `trusted_checkpoint`, `flags` | `args` is copied and must parse as a JSON array. `method` may only contain `[A-Za-z0-9_]`. The proof is checked recursively with `ssz_is_valid()` before `data`, `proof` and `sync_data` are read. Each verifier validates its parameters with `CHECK_JSON_VERIFY()` (for example `address`, `bytes32`, `block`). | `c4_verify_create_ctx` (`src/api/colibri.c`), `c4_verify_init` (`src/verifier/verify.c`) |
| `c4_create_rpc_ctx` | `method`, `params`, `prover_mode` | empty `method` and out-of-range `prover_mode` are rejected. `params` is parsed again by every consumer. | `c4_rpc_ctx_create` (`src/api/colibri_common.c`) |
| `c4_req_set_response` | response bytes, `node_index` | copied with `bytes_dup()` (always NUL-terminated). An earlier response on the same request is freed and its validation state reset. `node_index` is only used below `C4_MAX_NODES`. | `c4_req_set_response` (`src/api/colibri.c`) |
| `c4_req_set_error` | error string | copied, NULL becomes `"unknown error"`, an earlier error is replaced | `c4_req_set_error` (`src/api/colibri.c`) |
| `c4_set_checkpoint` | checkpoint hex | must be 66 characters (`0x` + 64 hex digits) that decode to 32 bytes, otherwise ignored | `c4_set_checkpoint` (`src/api/colibri_common.c`) |
| `c4_rpc_set_witness_keys` | witness keys hex | `0x` + a multiple of 40 hex digits. Anything else ends the request with an error. | `c4_rpc_ctx_set_witness_keys` (`src/api/colibri_common.c`) |
| WASM / Node.js `witness_keys` of a verify context | witness keys hex | same rule. Malformed keys set an error on the verify context. | `c4i_verify_set_witness_keys` (`src/api/colibri_common.c`) |
| `c4_rpc_set_proxy_urls` | URL lists | copied. Only forwarded to the host in the payload of remote-prover requests. | `c4_rpc_ctx_set_proxy_urls` |
| `c4_decode_proof` | proof | `ssz_is_valid()` before the JSON encoder walks the proof | `c4i_decode_proof` |
| `c4_configure_chain` | JSON configuration | must be a JSON object. `chain_type` is checked, the chain module validates the rest with `json_validate()`. | `c4_configure_chain`, `op_chains_conf.c`, `eez_chains_conf.c` |
| `c4_get_method_support` | `method`, `params` | string matching only, no data is read | `c4_get_method_type` |

The context handles (`prover_t*`, `void*` verify and RPC contexts, `req_ptr`) are opaque pointers handed out by the library. Passing a pointer that the library did not hand out, or one that was freed, is a contract violation of the host and is not detected.

## Response contract

Every external fetch is a `data_request_t` in `ctx->state`. The host reads the pending requests from the JSON status, fetches the data and calls `c4_req_set_response()` or `c4_req_set_error()`. The rules below apply to every response, whichever binding sets it.

### NUL terminator

| Setter | How the terminator is guaranteed |
| --- | --- |
| `c4_req_set_response` (C, Swift, Kotlin, Python, Dart, Rust, Go, CLI) | `bytes_dup()` allocates `len + 1` and sets `data[len] = 0` |
| `c4w_req_set_response` (WASM) | takes ownership of a buffer that `copy_to_c` (`bindings/emscripten/src/wasm_shared.ts`) allocated with `len + 1` and terminated |
| `reqSetResponse` (Node.js addon) | copies into `len + 1` and terminates |
| curl in the CLI tools (`libs/curl/http.c`) | write callback reserves one byte and terminates |
| file reads (`bytes_read`, `uv_util.c`) | one extra zero byte |

The terminator is not counted in `len`. Code that builds a new response (for example a conversion from JSON to SSZ) must keep this rule if the result can be parsed as JSON again.

### Validation before access

| Encoding | Check | Effect |
| --- | --- | --- |
| SSZ | `ssz_is_valid(ob, true, &state)` | checks offsets, fixed sizes, list limits and union selectors recursively. Afterwards `ssz_get()`, `ssz_at()` and the typed accessors trust the layout. |
| JSON | `json_validate(value, schema, prefix)`, wrapped by `CHECK_JSON()` / `CHECK_JSON_VERIFY()` | checks the schema (`bytes32`, `address`, `hexuint`, `hex32`, `suint`, `bytes`, `block`, objects, arrays, optional fields). Afterwards the fields are read with `json_get()`, `json_as_bytes()` and similar. |
| JSON-RPC envelope | `eth_rpc_extract_result` (`src/chains/eth/prover/eth_req.c`) | walks the envelope once, keeps the position of `result` and rejects a malformed body with `c4_data_request_reject()` |
| raw binary | explicit bounds checks | used for the light client update stream (`[uint64 length][fork digest][SSZ]`), see `c4_process_light_client_updates` |

### Validation state

- `req->validated` is set only after the check of the current `req->response` succeeded.
- `c4_req_set_response`, `c4w_req_set_response` and `reqSetResponse` reset `validated`, `result_len` and `result_src` when they replace a response.
- `RETRY_REQUEST()` and `c4_data_request_reject()` free the response and reset `validated`.
- A validator callback (`data_request_validate_fn`, `req->validate`) runs the same check as the inline code, so the HTTP server can move large validations to a worker thread. Its contract is documented at the typedef in `src/util/state.h`.

### Errors

`c4_req_set_error()` stores a copy of the error text. A request with `error` set is never read as data. Error texts are only embedded into status JSON with escaping (`%S`, `%j` in `bprintf`).

## Audit index: verifier

The verifier runs on the end-user device. Every request it creates is listed here.

| Request | Created in | Encoding | Validation |
| --- | --- | --- | --- |
| Light client updates | `req_client_update` (`sync_committee_state.c`) | SSZ stream | `c4_process_light_client_updates` (`sync_committee.c`): every length field is bounds-checked, every update gets `ssz_is_valid()` and a period sequence check before it is applied. A JSON error body is only read for its `message`. |
| Light client bootstrap | `req_bootstrap` | SSZ | `ssz_is_valid()` in `c4_handle_bootstrap` and `c4_check_weak_subjectivity` |
| Finality checkpoints (checkpointz) | `c4_req_checkpointz_status` | JSON | `json_validate("{data:{finalized:{epoch:suint,root:string}}}")`, root length checked |
| Checkpointz block root | `c4_verify_checkpointz_root` | JSON | `CHECK_JSON("{data:{root:string}}")`, root must be 32 bytes |
| Remote proof (`c4_create_rpc_ctx`, remote / proxy / hybrid mode) | `rpc_handle_remote_proof` (`colibri_common.c`) | SSZ | `c4_verify_init` → `ssz_is_valid()` |
| Unproofable RPC result | `rpc_handle_unproofable` | JSON | parsed for `error` / `result`. The result is passed through unverified by design: these methods have no proof. |
| Fork schedule | `enqueue_fork_schedule_request` | JSON | `c4_fork_schedule_cache_apply_beacon_response` (`fork_schedule_cache.c`): size limit, schema, plausibility of the epochs |
| PAP proof requests | `pap_request_proof` (`pap_req.c`) | SSZ | `ssz_is_valid()` against `ETH_SSZ_VERIFY_REQUEST`, then the nested proof is verified like any proof |
| PAP raw GET (tx cache) | `pap_request_get` | SSZ | caller `verify_pap_tx.c`: size limit, `ssz_is_valid()` against `PAP_TX_CACHE_SNAPSHOT` |
| PAP JSON-RPC | `pap_request_eth_rpc` | JSON | size limit `PAP_ETH_RPC_MAX_RESPONSE`, envelope check, `json_validate()` of `result` |
| Code (`eth_getCode`) | `eth_account.c` | JSON | `CHECK_JSON(result, "bytes")`, the code is then bound to the proven code hash |
| Storage values (`eth_getStorageAt` / oblivious `eth_getProof`) | `call_account_lazy_fetch_storage` (`call_ctx.c`) | JSON | `hex32` or `JSON_ETH_PROOF_FIELDS`, decoded into a bounded stack buffer |
| Nested `eth_call` proof | `proof_call` (`verify_call.c`) | SSZ | `pap_verify_proof_response` → `c4_verify_init` → `ssz_is_valid()` |
| Block header (lazy) | `call_lazy_fetch_block_header` | SSZ | via `pap_request_proof` |

## Audit index: prover

The prover runs on the server, and with `PROVER_MODE_LOCAL`, `HYBRID` or `LIGHT_CLIENT` also inside the user's application. Then RPC and Beacon API responses reach it directly from the host.

| Request helper | Encoding | Validation |
| --- | --- | --- |
| `c4_send_eth_rpc` (`eth_req.c`) | JSON-RPC | envelope check in `eth_rpc_extract_result`. Each caller in `eth_req.c` validates `result` with `CHECK_JSON()` against the schemas in `eth_req.h` (`JSON_TX_FIELDS`, `JSON_BLOCK_HEADER_FIELDS`, `JSON_RECEIPTS_FIELDS`, `JSON_LOG_FIELDS`, `JSON_ETH_PROOF_FIELDS`, `JSON_ACCESS_LIST_FIELDS`, ...). Large results use a validator callback (`eth_validate_block_receipts`, `eth_validate_get_logs`, `eth_validate_get_proof`). |
| `c4_send_beacon_json` (`cl_req.c`) | JSON | only checks that the body parses. Every caller validates with `CHECK_JSON()` (`JSON_BEACON_FINALITY`, `JSON_BEACON_HEADER_OBJECT`, `JSON_BEACON_HEADER_LIST`, `JSON_BEACON_HISTORICAL_SUMMARIES`). |
| `c4_send_beacon_ssz` with a type | SSZ (or JSON converted to SSZ by `convert_to_ssz`) | `ssz_is_valid()` in the helper |
| `c4_send_beacon_ssz` without a type, `c4_send_beacon_ssz_no_throw` | SSZ | not validated by the helper. The caller must check: the LCU stream with explicit bounds (`fetch_updates_data` in `historic_proof.c`), signed blocks with `cl_validate_signed_beacon_block_response`, bootstraps in `decode_bootstrap_bytes`. |
| `c4_send_internal_request(_no_throw)` | server internal (period store, preconfs) | not validated by the helper. The callers check sizes and SSZ: `historic_proof.c` (`ssz_is_valid()` of the 8192 block roots, exact 32-byte marker), `arb_proof_block.c` (`ssz_is_valid()`), `op_proof_block.c` (minimum length, then a bounded decompressor), `eez_proof_block.c` (bounded JSON accessors). These requests are only answered by the HTTP server. |
| `beacon_header.c` (prover) | SSZ | `ssz_is_valid()` |
| `arb_batch_poster.c`, `eez_proof_block.c` | JSON / SSZ | schema or `ssz_is_valid()` before use |

## Storage reads

| Key | Read in | Check |
| --- | --- | --- |
| `states_<chain>` | `c4_get_chain_state` → `c4_state_deserialize` | status byte and exact length per status |
| `sync_<chain>_<period>` | `get_validators_from_cache` (`sync_committee_state.c`) | exactly 512 × 48 bytes (compressed, with or without the 32-byte root) or 512 × 96 bytes (deserialized). Any other size clears the sync state, so the next request syncs again. |
| `headers_<chain>` | `header_cache.c` | size limit and `ssz_is_valid()`, entries are bound to their block hash |
| `forksched_<chain>` | `c4_fork_schedule_cache_load_from_storage` | `deserialize_entry` and the same plausibility rules as a fresh Beacon response |
| PAP tx cache and pending entries | `pap_tx_cache.c` | size limits and `parse_snapshot` |
| account cache | `eth_call_account_deserialize` | version byte, minimum length, 64-bit length check for the storage entries |
| `code_<hash>` | `eth_account.c`, `call_ctx.c` | keccak of the content must match the requested code hash |
| batch poster | `c4_get_cached_batch_poster` (`plugin.c`) | exact length (36 bytes) |
| retry delays | `retry_delay.c` | `decode_base` |

## Parsers and what they guarantee

| Function | Guarantee | Precondition |
| --- | --- | --- |
| `json_parse`, `json_next_value`, `json_get`, `json_at` | never read past the first NUL byte, return `JSON_TYPE_INVALID` for broken input | the buffer is NUL-terminated |
| `json_validate` | the value matches the schema, including byte lengths for `bytes32`, `address`, `hex32` | none |
| `json_validate_cached` | skips the check if the same schema and payload passed before | the cache key is a 64-bit FNV-1a hash and not collision-resistant, see [Known limitations](#known-limitations) |
| `ssz_is_valid` | offsets, sizes, list limits and union selectors are consistent | none |
| `ssz_get`, `ssz_at`, `ssz_len` | stay inside the object for fixed-size elements; read offsets as stored | the object passed `ssz_is_valid()` |
| `hex_to_bytes` | writes nothing unless the whole result fits into the buffer, returns `-1` for invalid hex | none |
| `bytes_dup` | copy is NUL-terminated | none |

## Audit checklist

These searches find the places where the rules above must be checked by hand:

- **Reads of a response:** `grep -rn "response\.data\|->response\b" src/chains src/api src/verifier src/prover`. Every hit must be preceded by `ssz_is_valid`, `json_validate` / `CHECK_JSON*` or a `req->validated` check, or must only read under explicit bounds.
- **JSON parsing of other buffers:** `grep -rn "json_parse(" src`. The buffer must be NUL-terminated (string literal, `bprintf` result, a copy with `len + 1`, or a response).
- **Request helpers that do not validate:** callers of `c4_send_beacon_json`, `c4_send_beacon_ssz(..., NULL, ...)`, `c4_send_beacon_ssz_no_throw`, `c4_send_internal_request` and `c4_send_internal_request_no_throw`.
- **Raw length fields:** `uint32_from_le`, `uint64_from_le` and `bytes_slice` on untrusted data. Length arithmetic must be done in 64 bits or checked for overflow.
- **Storage:** `grep -rn "\.get(" src`. Every read needs a size or structure check.
- **Validation state:** every place that assigns `req->response` must also keep `validated`, `result_len` and `result_src` consistent.

## Known limitations

- **Validation cache.** `json_validate_cached` (used for `eth_getBlockReceipts` in the prover) identifies payloads by a 64-bit FNV-1a hash. FNV is not collision-resistant, so an RPC node that controls two payloads could make an invalid one hit the cache entry of a valid one. This affects the prover only.
- **Light client update list.** The stream is checked per update. The enclosing list request itself is not marked as validated.
- **Unproofable methods.** Results of methods without a proof are passed through from the RPC node unverified.
- **Host-controlled payloads.** `method` and `params` of an RPC context are inserted into the JSON-RPC payload that the host sends to its own RPC node. This is not a trust boundary, since the host controls both sides.
- **Storage integrity.** See [Trust boundaries](#trust-boundaries). The sync committee stored by the host is trusted as stored.
