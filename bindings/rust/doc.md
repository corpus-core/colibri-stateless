: Bindings

:: Rust

Rust bindings for the Colibri stateless prover/verifier. Ergonomic
`async/await` API on top of the shared C core, so you can generate and
cryptographically verify Ethereum / OP-Stack RPC responses from Rust
without trusting any centralised infrastructure.

## Overview

The `colibri-stateless` crate wraps the same C library that powers the
Dart, Python, Kotlin, Swift and Emscripten bindings. It exposes:

- A high-level [`Colibri`] client with a fluent builder, driven over
  the **Unified RPC API** (`c4_create_rpc_ctx` / `c4_rpc_execute_json_status`).
- Low-level [`Prover`] and [`Verifier`] wrappers for hosts that want to
  drive the JSON status protocol themselves.
- A pluggable [`Storage`] trait plus in-memory / file-system defaults.
- A [`RequestHandler`] trait so hosts can plug their own HTTP stack.
- File-backed mocks in [`colibri_stateless::testing`][testing] that
  replay the shared `test/data/*` fixtures used by every other binding.

### Core features

- **Cryptographic verification** -- every RPC response is validated
  against Merkle / SSZ proofs.
- **Async/await** -- built on `tokio` with an internal `reqwest`
  transport (rustls) that fetches pending requests in parallel.
- **Zero-copy FFI** -- thin `unsafe` shim around the C API; all Rust
  types are `Send`.
- **Hybrid distribution** -- in a local checkout the crate builds the
  native library via CMake, in published crates it downloads a
  prebuilt static archive from the matching GitHub Release.
- **Shared test corpus** -- the same fixtures under `test/data/*`
  power the Rust integration tests too.

## Architecture

```mermaid
flowchart TD
    APP["Rust application"]
    CLIENT["<b>colibri_stateless::Colibri</b><br/>builder + rpc / create_proof / verify_proof<br/>parallel request fetching via reqwest<br/>Storage and RequestHandler traits"]
    FFI["<b>Rust FFI wrappers</b> (src/core/*)<br/>Prover / Verifier / RpcCtx as Drop-safe RAII handles<br/>c4_req_set_response / c4_req_set_error shims"]
    NATIVE["<b>Static archive</b> (libapi_ffi.a + libapi.a)<br/>prover, verifier, chain modules, crypto libs<br/>loaded via build.rs (CMake dev build or release asset)"]
    APP --> CLIENT
    CLIENT --> FFI
    FFI --> NATIVE
```

## Installation

Add the crate to your `Cargo.toml`:

```toml
[dependencies]
colibri-stateless = "3.2"
tokio = { version = "1", features = ["rt-multi-thread", "macros"] }
```

Pre-built native archives are published as GitHub Release assets and
downloaded automatically by `build.rs` for the following targets:

- **Linux** (`x86_64-unknown-linux-gnu`)
- **macOS** (`aarch64-apple-darwin`, `x86_64-apple-darwin`)
- **Windows** (`x86_64-pc-windows-msvc`)

For unsupported targets or when you already have locally-built
static libraries, set `COLIBRI_LIB_DIR` before `cargo build`. Every
static archive found in that directory is linked (works both for a
single combined `libc4.a` and the multi-archive release layout):

```bash
export COLIBRI_LIB_DIR=/path/to/dir/with/static/archives
cargo build --release
```

### Development installation (from the monorepo)

Inside the `colibri-stateless` repository the crate builds the native
library from source using CMake:

```bash
git clone https://github.com/corpus-core/colibri-stateless
cd colibri-stateless/bindings/rust
cargo build --release
cargo test  --release
```

`build.rs` invokes CMake with `-DCLI=OFF -DHTTP_SERVER=OFF
-DCURL=OFF` and then links every static archive under
`target/.../build/default/src/` into the crate. No extra scripts
required.

## Quick start

### Verified RPC call (remote prover)

```rust
use colibri_stateless::Colibri;

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    let client = Colibri::builder(1)
        .provers(vec!["https://mainnet.colibri-proof.tech".into()])
        .build();

    let block: serde_json::Value = client.rpc("eth_blockNumber", &[]).await?;
    println!("current block = {}", block);
    Ok(())
}
```

### Local proof generation

```rust
use colibri_stateless::Colibri;
use serde_json::json;

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    let client = Colibri::builder(1)
        // empty provers list = local proof generation
        .provers(Vec::<String>::new())
        .eth_rpcs(vec!["https://eth.llamarpc.com".into()])
        .beacon_apis(vec!["https://lodestar-mainnet.chainsafe.io".into()])
        .build();

    let balance = client
        .rpc(
            "eth_getBalance",
            &json!(["0x95222290DD7278Aa3Ddd389Cc1E1d165CC4BAfe5", "latest"]),
        )
        .await?;

    println!("balance = {balance}");
    Ok(())
}
```

## API reference

### `Colibri` builder

```rust
use colibri_stateless::{Colibri, PrivacyMode, ProverMode};

let client = Colibri::builder(1)
    // Remote proof generation (fastest, still verified locally).
    .provers(vec!["https://mainnet.colibri-proof.tech".into()])

    // Optional local sources for local / hybrid proofs.
    .eth_rpcs(vec!["https://eth.llamarpc.com".into()])
    // Optional L1 execution RPCs. This mainnet client keeps using `eth_rpcs`.
    // An EEZ L2 client (e.g. RollupX) sends L1 requests here; an empty list uses
    // the built-in defaults for that L1 (Ethereum mainnet).
    .l1_eth_rpcs(vec!["https://eth.llamarpc.com".into()])
    .beacon_apis(vec!["https://lodestar-mainnet.chainsafe.io".into()])
    .checkpointz(vec!["https://checkpointz.example".into()])

    // Optional trust anchor.
    .trusted_checkpoint(
        "0x4232db57354ddacec40adda0a502f7732ede19ba0687482a1e15ad20e5e7d1e7",
    )

    // Local eth_call proof options.
    .include_code(false)
    .use_accesslist(true)

    // Privacy / prover / freshness knobs.
    .privacy_mode(PrivacyMode::None)
    .prover_mode(ProverMode::Remote)
    .skip_wsp_check(false)
    .max_latest_age_seconds(60)
    .logs_completeness(false)
    .build();
```

The builder is fully chainable; every setter has a sensible default so
you only override what you need.

`l1_eth_rpcs` is optional. A request whose chain id is the L1 returned by
`c4_get_l1_chain_id_for_l2`, and different from the client chain, uses that
list. The function currently always returns Ethereum mainnet (`1`). An empty
list uses the built-in default execution RPCs for that L1. Requests for the
configured chain keep using `eth_rpcs`, including when that chain is already
mainnet. Any other chain id is an error.

### Core methods

| Method | Description |
|--------|-------------|
| `client.rpc(method, params)` | Runs the unified RPC path (recommended). Handles proof creation + verification transparently. |
| `client.create_proof(method, params)` | Builds a proof only; returns the SSZ bytes. |
| `client.verify_proof(method, params, proof)` | Verifies an externally supplied proof. |
| `colibri_stateless::get_method_support(chain, method)` | Look up whether a method is proofable / unproofable / local. |
| `colibri_stateless::version()` | Returns the underlying C core version. |

`params` accepts anything that serialises to a JSON array
(`serde_json::Value`, `&[serde_json::Value]`, `Vec<T: Serialize>`, ...).

### Prover / verifier (low level)

If you need to drive the state machine yourself -- for instance in an
embedded host that already owns the HTTP stack -- use the raw wrappers:

```rust
use colibri_stateless::{Prover, Step, Verifier};

let params = r#"["0xd8dA6BF26964aF9D7eEd9e03E53415D37aA96045", "latest"]"#;
let mut prover = Prover::new("eth_getBalance", params, 1, /* flags */ 0)?;
loop {
    match prover.execute()? {
        Step::Pending { requests } => {
            for request in requests {
                // Fetch what `request` describes (type, url, payload, ...),
                // then answer it -- no `unsafe` needed, the request borrows
                // the prover until it is answered:
                // request.set_response(&body, node_index) or
                // request.set_error(&message, node_index)
            }
        }
        Step::Success { .. } => break,
        Step::Revert { data } => panic!("reverted: {data}"),
        Step::Error { message } => panic!("{message}"),
    }
}
let proof: Vec<u8> = prover.get_proof()?;

let mut verifier = Verifier::new(&proof, "eth_getBalance", params, 1, None, 0)?;
// Same loop; `Step::Success { result }` carries the verified result.
```

`execute_json_status()` and the `unsafe` `req_set_response` /
`req_set_error` functions remain for hosts that parse the JSON status
themselves.

### Storage

The C core stores sync-committee state and a few caches via a
storage-plugin callback. The Rust binding registers a global adapter
that dispatches to a `Storage` implementation you supply:

```rust
use colibri_stateless::storage::{MemoryStorage, FileStorage, register_storage};

// In-memory (lost on restart).
register_storage(MemoryStorage::new());

// File-based, using $C4_STATES_DIR or std::env::temp_dir().
register_storage(FileStorage::new()?);
```

Provide a fully custom implementation by implementing the trait:

```rust
use colibri_stateless::storage::Storage;

struct MyStorage { /* ... */ }

impl Storage for MyStorage {
    fn get(&self, key: &str) -> Option<Vec<u8>> { /* ... */ todo!() }
    fn set(&self, key: &str, value: &[u8]) { /* ... */ }
    fn delete(&self, key: &str) { /* ... */ }
}
```

> The storage plug-in slot is a **process-wide global** (matching the C
> API). Registering a new storage overrides the previous one; running
> tests concurrently requires `#[serial_test::serial]` (as in the
> shipped integration tests).

### Custom HTTP transport

Implement `RequestHandler` if the default `reqwest`-based transport
does not fit -- for instance to inject retry logic, custom TLS, or a
mocked handler for tests:

```rust
use async_trait::async_trait;
use colibri_stateless::{Colibri, ColibriError, DataRequest};
use colibri_stateless::core::RequestHandler;
use std::sync::Arc;

struct MyHandler;

#[async_trait]
impl RequestHandler for MyHandler {
    async fn handle(&self, req: &DataRequest) -> Result<Vec<u8>, ColibriError> {
        // fetch req.url with req.method / req.payload ...
        Ok(vec![])
    }
}

let client = Colibri::builder(1)
    .request_handler(Arc::new(MyHandler))
    .build();
```

### Access list vs `debug_traceCall`

Same semantics as every other binding:

- `use_accesslist(true)` (**default**) -- uses `eth_createAccessList`.
- `use_accesslist(false)` -- opts into the legacy `debug_traceCall`
  prestateTracer path (`C4_PROVER_FLAG_USE_DEBUG_TRACE`).

### Prover mode

Controls how proofs are built and verified:

- **`ProverMode::Local`** -- proof built entirely on the client
  (requires Beacon API + RPC).
- **`ProverMode::Remote`** -- proof fetched from a Colibri prover
  server, verified locally.
- **`ProverMode::Hybrid`** -- consensus proof from the prover server,
  execution data from your own RPC provider.
- **`ProverMode::Proxy`** -- like `Remote`, but the client forwards
  its own RPC / Beacon URLs to the prover.

Default: `Remote` when `provers` is non-empty, otherwise `Local`.

### Weak subjectivity check

Whenever a sync crosses the Weak Subjectivity Period (~2-4 months on
Ethereum mainnet), the verifier anchors against `checkpointz`. Set
`skip_wsp_check(true)` to bypass this **only** if you have another
trust anchor (witness signatures, pinned checkpoint, signed package).

### Freshness window for `latest` proofs

`max_latest_age_seconds` (default `60` ≈ 5 slots) bounds how old a
`latest`-tagged proof may be. Set to `0` to disable the check (e.g.
when replaying recorded fixtures where `latest` is inevitably stale).

### Logs completeness

`logs_completeness(true)` enables the `eth_getLogs` completeness proof
over the requested block range (`1 << 12` prover flag, `1 << 9`
verifier flag). Requires a prover that supports it.

### Privacy (PAP)

`privacy_mode(PrivacyMode::Basic)` enables PAP-style optimistic
execution over cached storage. Experimental -- see the
[GitBook chapter on PAP](https://corpus-core.gitbook.io/specification-colibri-stateless/specifications/ethereum/pap).

## Testing

Shared fixtures under `test/data/*` are replayable from Rust via
[`colibri_stateless::testing`][testing]:

```rust
use std::sync::Arc;
use colibri_stateless::{Colibri, PrivacyMode};
use colibri_stateless::testing::{
    discover_tests, find_test_data_root,
    FileBackedMockRequestHandler, FileBackedMockStorage,
};

#[tokio::test(flavor = "current_thread")]
async fn replay_fixtures() {
    let root  = find_test_data_root().expect("test/data/ found");
    let cases = discover_tests(&root);

    for tc in cases {
        let handler = Arc::new(FileBackedMockRequestHandler::new(tc.directory.clone()));
        let storage = FileBackedMockStorage::new(tc.directory.clone());

        let client = Colibri::builder(tc.chain_id)
            .provers(if tc.remote_prover {
                vec!["http://mock-prover".into()]
            } else {
                Vec::<String>::new()
            })
            .privacy_mode(if tc.pap { PrivacyMode::Basic } else { PrivacyMode::None })
            .include_code(tc.include_code)
            .use_accesslist(tc.use_accesslist)
            .max_latest_age_seconds(0)
            .storage(storage)
            .request_handler(handler)
            .build();

        let result = client.rpc(&tc.method, &tc.params).await.unwrap();
        if let Some(expected) = tc.expected_result {
            assert_eq!(result, expected);
        }
    }
}
```

Because the storage plug-in slot is global, fixture-driven tests
should be marked `#[serial_test::serial]` (like the shipped
`tests/integration_test.rs`).

## Error handling

All fallible calls return `Result<_, ColibriError>`:

```rust
use colibri_stateless::{ColibriError, RpcError, RevertError, HttpError};

match client.rpc(method, &params).await {
    Ok(value) => { /* verified result */ }
    Err(ColibriError::Revert(RevertError { data, .. })) => {
        // Verified EVM revert -- decode `data` with the contract ABI.
    }
    Err(ColibriError::Rpc(RpcError { code, message, .. })) => {
        eprintln!("rpc error {code}: {message}");
    }
    Err(ColibriError::Http(HttpError { status, .. })) => {
        eprintln!("network error: {status}");
    }
    Err(e) => eprintln!("{e}"),
}
```

`RevertError` is emitted when the proof itself is valid but the EVM
reverted (same shape as the Geth JSON-RPC error
`{"code":3,"message":"execution reverted","data":"0x..."}`). This is
the mechanism you use to decode CCIP-Read / `OffchainLookup` errors.

## Feature flags

The crate is intentionally lean:

- `default = ["op", "prover", "prebuilt", "http"]`.
- `op` -- enable the OP-Stack verifier and prover in the underlying C
  core (`CHAIN_OP=ON`). On by default so verifying Base, OP Mainnet
  and other OP-Stack rollups works out of the box. Disable with
  `--no-default-features` for Ethereum-only consumers who want to
  avoid pulling the OP module into their binary. Only affects the
  CMake path (monorepo checkout); the pre-built release tarballs
  downloaded from GitHub always contain OP support. When disabled,
  the dispatcher returns `Unsupported chain` for OP-Stack chain
  IDs; Ethereum-family IDs are unaffected.
- `prover` -- the prover (`Prover`, `Colibri::create_proof`). On by
  default. Without it the C core is built with `PROVER=OFF`: it only
  verifies, contexts run in remote or proxy mode, and a failed remote
  proof ends the request with an error instead of a local proof. Only
  affects the CMake path, like `op`.
- `prebuilt` -- let `build.rs` download the release archive matching
  the crate version when neither C sources nor `COLIBRI_LIB_DIR` are
  available (crates.io install). On by default; without it the build
  never downloads anything itself.
- `http` -- the high-level async `Colibri` client (reqwest on tokio)
  and the `ColibriError::HttpClient` variant. On by default. Without
  it the crate keeps `RpcCtx`, `Verifier`, `Prover`, storage and the
  helpers, and tokio, reqwest, futures and async-trait drop out of
  the dependency tree, for hosts that do their own I/O.
- All the heavy lifting -- rustls, tokio, reqwest -- is pulled in
  through minimal feature selections so cross-compilation and audits
  stay predictable.

## Further reading

- **Online documentation**: [GitBook -- Rust bindings](https://corpus-core.gitbook.io/specification-colibri-stateless/developer-guide/bindings/rust)
- **Core repository**: [colibri-stateless](https://github.com/corpus-core/colibri-stateless)
- **Issue tracker**: [GitHub Issues](https://github.com/corpus-core/colibri-stateless/issues)
- **crates.io**: [colibri-stateless](https://crates.io/crates/colibri-stateless)

[testing]: https://docs.rs/colibri-stateless/latest/colibri_stateless/testing/
