: Ethereum

:: Limits

Hard bounds that make Colibri reject a request, a proof, or an SSZ object. Beacon-spec list capacities (`MAX_ATTESTATIONS`, `MAX_BLOBS_PER_BLOCK`, and the rest in `beacon_denep.c`, `beacon_electra.c`, `beacon_gloas.c`) follow the consensus types. `ssz_is_valid` enforces a `List` capacity only when the element type has a fixed size.

## Enforcement

`ssz_is_valid` (`src/util/ssz.c`) is the check behind `Invalid length for list`.

| List kind | Element | What is enforced |
| --- | --- | --- |
| `List[T, N]` | fixed size (`uint`, `Vector`, container of fixed fields) | byte length must be a multiple of the element size and at most `N` elements |
| `List[T, N]` | dynamic (`List`, `Bitlist`, `Union`, container with a dynamic field) | offset bounds only |
| `ProgressiveList[T]` | either | unbounded element count (EIP-7916) |
| `ByteList[N]` (`SSZ_BYTES`) | `uint8` (fixed) | at most `N` bytes. This is the check that produces `Invalid length for list` |

## Encoding bounds

Defined in `src/util/ssz.h` and `src/util/ssz.c`. Values are bytes unless noted.

| Bound | Value | Applies to |
| --- | --- | --- |
| `SSZ_MAX_BYTES` | 1 GiB (`1024 * 1024 * 1024`) | any single SSZ object passed to `ssz_is_valid` |
| `SSZ_MAX_NESTING` | 32 (compile-time override) | recursion depth of `ssz_is_valid`. The test suite's deepest object is 10 |
| `SSZ_MAX_UINT_SIZE` | 32 | largest `uint` type, in bytes |
| `SSZ_MAX_PROG_BITLIST_BYTES` | `(1 << 29) - 1` (512 MiB − 1) | one `ProgressiveBitlist`, so its bit length fits in 32 bits |
| `ssz_bytes_list`, `ssz_string_def`, `ssz_json_def` | 256 KiB (262144) | shared `ByteList` for strings, JSON, and smaller byte lists. GitBook renders this as `ByteList[262144]` |
| `ssz_bytes_1gib`, `ssz_transactions_bytes` | 1 GiB (1073741824) | same ceiling as `SSZ_MAX_BYTES`. Patricia nodes, raw transactions, and raw receipts. GitBook renders this as `ByteList[1073741824]` |

`ProgressiveList` fields in the proof schema have no element count. The Merkle-Patricia builder declares `List[ByteList, 1024]` while it writes nodes (`mpt_builder_init`). That capacity is not applied: the element type is dynamic, and the proof field is a progressive list. Verification indexes at most `MPT_PROOF_MAX_NODES` (65536) nodes.

A trie leaf holds the raw value, so the byte-list limit of that field is the maximum size of one transaction or receipt inside the proof. Contract code in a call proof is a separate 4 MiB byte list (`4194304`), above the EIP-170 code size.

## Ethereum proof limits

### Filter blooms

| Bound | Value | Effect |
| --- | --- | --- |
| `C4_ETH_LOG_MAX_TOPICS` | 4 | EVM log topics |
| `C4_ETH_BLOOM_MAX_VARIANTS` | 16 | address × topic combinations. Above this, a block bloom cannot prove that no matching log exists |

### Sync and history

| Bound | Value | Effect |
| --- | --- | --- |
| `MAX_SYNC_PERIODS` | 8 | sync-committee periods stored in the verifier client state (about 9 days) |
| `MAX_STATES_SIZE` | 41 | serialized size of that client state, in bytes |
| `MAX_PROOF_DEPTH` | 10 | nested prover requests inside one RPC context (`Max proof depth reached`) |
| `SSZ_MAX_NESTING` | 32 | nested proofs inside one SSZ object, including an execution proof that embeds another |
| Header chain on the wire | 128 headers | `List[ProofHeader, 128]`. Fixed-size elements, so `ssz_is_valid` enforces it. Denial-of-service cap |
| Prover header walk | 10 | `MAX_HISTORIC_PROOF_HEADER_DEPTH`. `Max header limit reached!` |
| Witness signatures | 16 | `List` of fixed-size witness containers on `witnessProof`. Product allow-list size, enforced |
| ZK sync-data signatures | 16 | `List` of 65-byte signatures on `ZkSyncData`. Same allow-list size, enforced |
| Historical summaries | 2^24 | consensus `HISTORICAL_ROOTS_LIMIT`. Enforced, because each summary is a fixed-size container |
| Slots per sync period | 8192 | consensus period length used by the period store |

### Calls, accounts, and PAP

| Bound | Value | Effect |
| --- | --- | --- |
| `EVM_JUMPDEST_PC_LIMIT` | 65536 | distinct executed JUMPDEST program counters recorded for a simulation |
| `PAP_ETH_RPC_MAX_RESPONSE` | 256 KiB | one oblivious RPC response |
| `PAP_TX_CACHE_MAX_BLOCKS` | 256 | blocks the verifier keeps in a tx-cache snapshot |
| `PAP_TX_CACHE_MAX_SSZ_SIZE` | 10 MiB | serialized tx-cache snapshot |
| Tx hashes per cached block | 4096 | `List[Bytes32, 4096]`, fixed elements, enforced by `ssz_is_valid` |
| `PAP_PENDING_MAX_ENTRIES` | 256 | pending transactions tracked for PAP. Fixed-size entries, so the list capacity is enforced |
| Server tx-cache blocks | default 256, config up to 10000 | `TX_CACHE_DEFAULT_MAX_BLOCKS`, `TX_CACHE_MAX_BLOCKS_LIMIT`. The snapshot type also declares 10000 blocks, but that count is not checked by `ssz_is_valid` because each block contains a list |
| `ETH_OBLIVIOUS_MAX_RETRIES` | 10 | delayed retries of an oblivious `eth_getProof` |
| `C4_RETRY_DELAY_MAX_MS` | 8000 | cap on one backoff step |
| `CL_STATE_PROOF_MAX_DESCRIPTOR` / `MAX_DESCRIPTOR_BYTES` | 2048 | compact multiproof descriptor |
| `MAX_COMPACT_DESCRIPTOR_GINDICES` | 2048 | gindices in one descriptor computation |

## Server and other chains

The tables below are the limits that reject a request or a proof. In-process cache sizes, curl pools, metrics cardinality, and trace batches stay in the server source.

### HTTP prover

| Bound | Value |
| --- | --- |
| Request body | 10 MiB |
| All headers combined | 64 KiB |
| One header value | 8 KiB |
| Configured backend servers | 32 (`MAX_SERVERS`) |
| `POST /proof` proxy URLs | 32, each at most 2048 characters |
| Block-proof GET path | 512 characters |
| `c4` client-state segment | 512 hex characters |
| `signers` query value | 4096 hex characters |
| Fork-schedule document | 64 KiB, reused for 24 h |
| Response validation on the event loop | responses below 30000 bytes (`C4_RESPONSE_VALIDATE_INLINE_MAX`); larger batches move to a worker |

### OP-Stack, Arbitrum, EEZ

| Bound | Value | Effect |
| --- | --- | --- |
| `OP_ZSTD_MAX_SIZE` | 32 MiB | decompressed preconf / sequencer payload |
| `OP_ISTHMUS_WITHDRAWALS_LIMIT` | 16 | withdrawals list on an Isthmus payload. Fixed-size elements, enforced |
| `ARB_FEED_TAIL_MAX` | 32 MiB | sequencer-feed tail accepted while verifying |
| `FEED_MAX_MESSAGE` | 8 MiB | one feed websocket message |
| `FEED_MAX_HEADER` | 8 KiB | feed upgrade header |
| `ARB_HEADER_MAX` | 16 KiB | preconf header |
| `EEZ_BH_MAX_SCAN_RANGE` | 1024 | block-hash store scan |
