<img src="https://github.com/corpus-core/colibri-stateless/raw/dev/c4_logo.png" alt="Colibri Logo" width="300"/>

# colibri-stateless

[![Crates.io](https://img.shields.io/crates/v/colibri-stateless.svg)](https://crates.io/crates/colibri-stateless)
[![Documentation](https://docs.rs/colibri-stateless/badge.svg)](https://docs.rs/colibri-stateless)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](../../LICENSE)
[![ETH2.0 Spec 1.4.0](https://img.shields.io/badge/ETH2.0_Spec_Version-1.4.0-2e86c1.svg)](https://github.com/ethereum/consensus-specs)

Rust bindings for [Colibri Stateless](https://github.com/corpus-core/colibri-stateless) --
an ultra-light prover / verifier for Ethereum and OP-Stack chains.

- Cryptographically verifies every RPC response against Merkle / SSZ
  proofs -- no reliance on centralised RPC providers.
- `async/await` API on `tokio`, using `reqwest` (rustls) internally.
- Same C core, same test fixtures as the Python / Dart / Kotlin /
  Swift bindings; nothing chain-specific lives in the Rust layer.
- Ships without vendored C sources on crates.io; `build.rs`
  downloads a matching prebuilt archive from the corresponding GitHub
  Release (`prebuilt` feature, on by default), or builds from source
  inside the monorepo.

## Quick start

```toml
[dependencies]
colibri-stateless = "3.2"
tokio = { version = "1", features = ["rt-multi-thread", "macros"] }
```

```rust
use colibri_stateless::Colibri;

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    let client = Colibri::builder(1)
        .provers(vec!["https://mainnet.colibri-proof.tech".into()])
        .build();

    let block = client.rpc("eth_blockNumber", &[]).await?;
    println!("current block = {block}");
    Ok(())
}
```

### Local proof generation (no remote prover)

```rust
use colibri_stateless::Colibri;
use serde_json::json;

let client = Colibri::builder(1)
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
```

## Features

| | |
|---|---|
| **Verified RPC** | `eth_call`, `eth_getBalance`, `eth_getLogs`, `eth_getProof`, `eth_getTransactionReceipt`, etc. |
| **Multiple modes** | `Local`, `Remote`, `Hybrid`, `Proxy` proof strategies |
| **Pluggable storage** | In-memory, file-system, or a custom `Storage` impl |
| **Pluggable transport** | Default `reqwest` handler, or your own `RequestHandler` |
| **PAP privacy** | Optional Pragmatic Adaptive Privacy mode (experimental) |
| **L1 RPCs** | Optional `l1_eth_rpcs` for the L1 of the configured chain. Empty uses the built-in defaults. Only an EEZ L2 such as RollupX has an L1 that differs from the chain itself (Ethereum mainnet). The configured chain keeps `eth_rpcs`. |
| **Shared fixtures** | Replays the monorepo `test/data/*` corpus via `colibri_stateless::testing` |

See the full API tour in the crate-level docs on
[docs.rs](https://docs.rs/colibri-stateless) or the developer guide on
[GitBook](https://corpus-core.gitbook.io/specification-colibri-stateless/developer-guide/bindings/rust).

## Native library distribution

The Rust crate is a thin `unsafe` shim on top of the `libc4.a` C
static archive. Where that archive comes from depends on your build:

- **`crates.io` install** -- with the `prebuilt` feature (on by
  default), `build.rs` downloads `colibri-native-<target>.tar.gz` from
  the GitHub Release matching the crate version. Supported targets:
  `x86_64-unknown-linux-gnu`, `aarch64-apple-darwin`,
  `x86_64-apple-darwin`, `x86_64-pc-windows-msvc`. Without the feature
  `build.rs` never downloads anything itself. The archive is linked only
  if its SHA-256 matches the digest in `native-checksums.txt`, which the
  release workflow ships inside the published crate; a mismatch fails the
  build, and a crate without that file does not download at all. The
  download is HTTPS-only with connect and total timeouts.
- **Monorepo checkout** (including a Cargo git dependency) --
  `build.rs` shells out to CMake and links the just-built archives.
  Requires CMake ≥ 3.20 and a C compiler. The CMake tree is placed
  under Cargo's `OUT_DIR`, so the source checkout stays untouched. On
  Windows hosts it stays in `build-rust/<target>/` at the repository
  root, because the vendored dependencies create paths that exceed
  Windows' 260-character `MAX_PATH` limit under `target/`. Override the
  location with `COLIBRI_CMAKE_BUILD_DIR`.
  - The C core is built with `C4_VERSION` set to the crate version
    (override with the `C4_VERSION` environment variable), not
    `git describe`; remote provers pick the proof format by it.
  - Third-party sources (blst, evmone, intx, ...) are fetched by CMake
    at pinned commits. These environment variables are passed to
    CMake: `FETCHCONTENT_SOURCE_DIR_<NAME>=<dir>` (names in
    `fetchcontent-deps.txt`) builds that dependency from a local copy,
    `FETCHCONTENT_FULLY_DISCONNECTED=ON` forbids any download, and
    `FETCHCONTENT_UPDATES_DISCONNECTED` and `FETCHCONTENT_BASE_DIR`
    work as in CMake.
- **BYO archives** -- set `COLIBRI_LIB_DIR=/path/to/dir/with/archives`;
  every static archive in that directory is linked. Handy for embedded
  or cross-compilation targets not covered by the Release matrix.
- **docs.rs** -- the native build is skipped (`DOCS_RS` env var);
  only the API docs are produced.

## Cargo features

- `op` (default) -- enables the OP-Stack verifier and prover
  (`CHAIN_OP=ON`) in the CMake build. Required to verify Base,
  OP Mainnet and other OP-Stack rollups. Disable with
  `--no-default-features` for Ethereum-only consumers; that turns every
  default feature off, so name the ones to keep:

  ```toml
  colibri-stateless = { version = "3.2", default-features = false, features = ["prover", "prebuilt"] }
  ```

  The flag only affects the CMake path (monorepo checkout). The
  pre-built release tarballs downloaded from GitHub Releases are
  built with `CHAIN_OP=ON` and always contain OP support. Archives
  supplied via `COLIBRI_LIB_DIR` are linked as-is, so OP support in
  that mode depends on how those archives were produced.

  When the feature is disabled, the generated dispatcher reports
  `Unsupported chain` for any OP-Stack chain ID (10 / 8453 / 480 /
  …); Ethereum-family chain IDs (1, 11155111, 100, …) are unaffected.

- `prover` (default) -- the prover: `Prover`, `Colibri::create_proof`
  and, in the CMake build, the prover libraries. Without it the C core
  is built with `PROVER=OFF`: no prover code is compiled, contexts run
  in remote or proxy mode only (local and hybrid mode end with an
  error), and a failed remote proof ends the request with an error
  instead of a local proof:

  ```toml
  colibri-stateless = { version = "3.2", default-features = false, features = ["op"] }
  ```

  Like `op`, it only affects the CMake path; prebuilt and
  `COLIBRI_LIB_DIR` archives are linked as they are.

- `prebuilt` (default) -- lets `build.rs` download the release
  archive matching the crate version when neither C sources nor
  `COLIBRI_LIB_DIR` are available (crates.io install). Turn it off for
  builds that must not download anything.

- `http` (default) -- the high-level async `Colibri` client, which
  fetches pending data with `reqwest` on `tokio`, and the
  `ColibriError::HttpClient` variant. Hosts that do their own I/O can
  turn it off and drive `RpcCtx` / `Verifier` / `Prover` themselves;
  tokio, reqwest, futures and async-trait then drop out of the
  dependency tree:

  ```toml
  colibri-stateless = { version = "3.2", default-features = false, features = ["op", "prover", "prebuilt"] }
  ```

## Testing against shared fixtures

The same fixtures in `test/data/*` used by the C / Python / Dart /
Swift test suites are exposed as [`colibri_stateless::testing`](https://docs.rs/colibri-stateless/latest/colibri_stateless/testing/):

```rust
use std::sync::Arc;
use colibri_stateless::{Colibri, PrivacyMode};
use colibri_stateless::testing::{
    discover_tests, find_test_data_root,
    FileBackedMockRequestHandler, FileBackedMockStorage,
};

let root  = find_test_data_root().expect("test/data/ found");
let cases = discover_tests(&root);

for tc in cases {
    let handler = Arc::new(FileBackedMockRequestHandler::new(tc.directory.clone()));
    let storage = FileBackedMockStorage::new(tc.directory.clone());

    let client = Colibri::builder(tc.chain_id)
        .provers(if tc.remote_prover { vec!["http://mock-prover".into()] } else { vec![] })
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
```

## Documentation

- **Crate docs** -- [docs.rs/colibri-stateless](https://docs.rs/colibri-stateless)
- **User guide** -- [GitBook -- Rust bindings](https://corpus-core.gitbook.io/specification-colibri-stateless/developer-guide/bindings/rust)
- **Core repository** -- [github.com/corpus-core/colibri-stateless](https://github.com/corpus-core/colibri-stateless)

## Feedback

Bug reports and feature ideas go into the
[shared issue tracker](https://github.com/corpus-core/colibri-stateless/issues).
Please label Rust-specific issues with `bindings:rust`.

## License

Licensed under the MIT License (see [LICENSE](../../LICENSE)). Some
third-party libraries bundled with the C core carry their own
licenses -- see `libs/*/LICENSE` for details.
