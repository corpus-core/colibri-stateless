# bindings/ - Language Bindings

All bindings wrap the C API defined in [`src/api/colibri.h`](../src/api/colibri.h) and follow a common architecture pattern.

## Common Architecture

All bindings implement the same lifecycle:

1. **Create context**: Call `c4_create_prover_ctx()` or `c4_verify_create_ctx()` with method, params, and chain ID.
2. **Execute loop**: Call `c4_prover_execute_json_status()` / `c4_verify_execute_json_status()` repeatedly.
3. **Handle pending requests**: When status is `"pending"`, fetch data from network for each request.
4. **Set responses**: Call `c4_req_set_response()` or `c4_req_set_error()` for each request.
5. **Get result**: When status is `"success"`, extract the result.
6. **Cleanup**: Free the context.

The JSON status protocol (returned by `*_execute_json_status()`) uses this format:
```json
{"status": "pending", "requests": [{"url": "...", "method": "POST", "body": "..."}]}
{"status": "success", "result": "0x..."}
{"status": "error", "error": "description"}
```

## Public C API (`src/api/colibri.h`)

| Function | Purpose |
|----------|---------|
| `c4_create_prover_ctx()` | Create prover context |
| `c4_prover_execute_json_status()` | Execute prover, get JSON status |
| `c4_prover_get_proof()` | Get generated proof bytes |
| `c4_free_prover_ctx()` | Free prover context |
| `c4_verify_create_ctx()` | Create verifier context |
| `c4_verify_execute_json_status()` | Execute verifier, get JSON status |
| `c4_verify_free_ctx()` | Free verifier context |
| `c4_req_set_response()` | Set response data for a pending request |
| `c4_req_set_error()` | Set error for a pending request |

## Binding Overview

| Binding | Directory | Language | Build System | Package |
|---------|-----------|----------|-------------|---------|
| Emscripten | `emscripten/` | TypeScript/JS | CMake + Emscripten + Webpack | `@corpus-core/colibri-stateless` (npm) |
| Node addon | `node-addon/` | C (N-API) | CMake (`NODE_ADDON=ON`) | bundled as prebuilds inside the npm package |
| Python | `python/` | Python | CMake + setuptools | `colibri-stateless` (PyPI) |
| Kotlin | `kotlin/` | Kotlin/Java | CMake + Gradle | `com.corpuscore:colibri-jar` / `colibri-aar` |
| Swift | `swift/` | Swift | CMake + SwiftPM | Swift Package |
| Rust | `rust/` | Rust | Cargo (calls CMake in dev, downloads prebuilt archives on crates.io) | `colibri-stateless` (crates.io) |
| Go | `go/` | Go (cgo) | `go/scripts/build_native.sh` (CMake, `GO_BINDING=ON`) | `github.com/corpus-core/colibri-stateless-go/v3` (release repository) |
| Docker | `docker/` | -- | Docker | `ghcr.io/corpus-core/colibri-prover` |

## Emscripten (JavaScript/TypeScript)

**Key files:**
- `src/index.ts` -- Main `C4Client` class, high-level API
- `src/wasm.ts` -- WASM module loading, C API wrappers
- `src/types.ts` -- TypeScript type definitions
- `src/http.ts` -- HTTP request handling (fetch-based)
- `src/chains.ts` -- Chain configuration
- `src/strategy.ts` -- Request strategy (prover vs direct RPC)
- `src/subscriptionManager.ts` -- Ethereum subscription support (`eth_subscribe`)
- `src/transactionVerifier.ts` -- Transaction verification utilities

**Build**: WASM binary built via Emscripten CMake toolchain, wrapped by TypeScript.

**Runtime selection**: `src/runtime.ts` defines a value-level runtime abstraction (`C4Runtime`).
The browser/default entry (`index.js`) uses the WASM runtime (`runtime_wasm.ts`); the Node
entry (`index.node.js`, selected via conditional exports) prefers the native N-API addon
(`runtime_node.ts` + `bindings/node-addon/`) and falls back to WASM if no prebuild matches.

## Node.js Native Addon

**Key files:**
- `node-addon/src/addon.c` -- N-API wrapper mirroring `emscripten/ems.c` (JS-friendly types, `req_ptr` as string for 64-bit safety)
- `node-addon/CMakeLists.txt` -- builds the self-contained `colibri_native.node` (static link, `NODE_ADDON=ON`)

**Build**: `cmake -B build/node-addon -DNODE_ADDON=1 && cmake --build build/node-addon --target colibri_native`.
CI builds prebuilds per platform and bundles them into the npm package (`prebuilds/<platform>-<arch>/`).

## Python

**Key files:**
- `src/colibri/client.py` -- `ColibriClient` class
- `src/colibri/types.py` -- Python type definitions
- `src/colibri/storage.py` -- Storage backends (file, in-memory)
- `src/colibri/testing.py` -- Testing utilities

**Build**: C extension via CMake, packaged with `setup.py` / `pyproject.toml`.

## Kotlin/Java

**Key files:**
- `lib/src/main/kotlin/com/corpuscore/colibri/Colibri.kt` -- Main `Colibri` class
- `lib/src/main/kotlin/com/corpuscore/colibri/NativeLoader.kt` -- Native library loading (JVM + Android)

**Build**: JNI wrapper, built via CMake + Gradle. Produces JAR (JVM) and AAR (Android).

## Swift

**Key files:**
- `Sources/Colibri/Colibri.swift` -- Main `Colibri` class
- `Sources/CColibri/` -- C bridge headers

**Build**: CMake builds static library, Swift Package Manager wraps it.

## Rust

**Key files:**
- `src/lib.rs` -- Crate entry point, re-exports the public API.
- `src/core/client.rs` -- `Colibri` builder + high-level `rpc`,
  `create_proof`, `verify_proof` on top of the Unified RPC API
  (`c4_create_rpc_ctx` / `c4_rpc_execute_json_status`).
- `src/core/{prover,verifier,rpc}.rs` -- RAII wrappers around the C
  prover / verifier / rpc contexts, `Drop`-safe.
- `src/core/pending.rs` -- `Step` / `PendingRequest`: `execute()` on
  the contexts returns pending requests that borrow their context, so
  they are answered without `unsafe`.
- `src/ffi.rs` -- Manually maintained `extern "C"` declarations
  mirroring `src/api/colibri.h` + `src/util/plugin.h`.
- `src/storage/` -- `Storage` trait plus `MemoryStorage` /
  `FileStorage`; a global bridge installs Rust callbacks with the C
  storage plugin.
- `src/testing.rs` -- `discover_tests`, `FileBackedMockStorage`,
  `FileBackedMockRequestHandler` -- replays the shared
  `test/data/*` fixtures used by every binding.
- `build.rs` -- Hybrid: `cmake` build inside the monorepo (tree under
  `OUT_DIR`, `C4_VERSION` = crate version), downloads prebuilt archives
  on `crates.io` (`prebuilt` feature), honours `COLIBRI_LIB_DIR`,
  `COLIBRI_CMAKE_BUILD_DIR`, `FETCHCONTENT_*` and `DOCS_RS`.

**Build**: `cargo build` inside the monorepo drives CMake to produce
`libapi.a` + `libapi_ffi.a` and the individual chain archives, then
links them into the crate. `--no-default-features` builds the C core
verifier-only (`PROVER=OFF`, no `op`). Downstream users on crates.io get prebuilt
native archives from the matching GitHub Release.

## Go

**Key files:**
- `client.go`, `options.go`, `request.go` -- `Client`, its options, and the HTTP requests
  (server selection, retries, `redact.go` removes API keys from errors).
- `internal/capi/` -- The only package with cgo. One process-wide lock around every call into the
  core, because its caches have no mutex; storage callbacks run under this lock.
- `internal/capi/c4go.h`, `bridge/c4go.c` -- C bridge with plain C types.
- `CMakeLists.txt` -- Target `c4go`: one relocatable object in which only `c4go_*` is global, so the
  library does not clash with the blst copy of go-ethereum. `conflicttest/` proves this.
- `fixtures_test.go` -- Replays `test/data/*`.
- `chains.go` -- Generated by `scripts/chain_defaults/generate.js`.

**Build**: `bindings/go/scripts/build_native.sh`, then `go test ./...` in `bindings/go`. A new bridge
function must be declared in `c4go.h`; the script compares the header with the exported symbols.

**Release**: `bindings-go.yml` pushes the assembled module (`scripts/package.sh`) with the release tag
to `corpus-core/colibri-stateless-go`. A new major version needs a new module path.

## Docker

**Key files:**
- `Dockerfile` -- Multi-stage build for prover server
- `docker-compose.yml` -- Production setup with Memcached
- `docker-compose.valgrind.yml` -- Valgrind memory testing

**Image**: `ghcr.io/corpus-core/colibri-prover:latest` (linux/amd64, linux/arm64).

<!-- AUTO:BINDINGS_INDEX:START -->

### Binding Modules (auto-generated)

- `dart/` -- 354 files
- `docker/` -- 10 files
- `emscripten/` -- 219 files
- `go/` -- 32 files
- `kotlin/` -- 38 files
- `node-addon/` -- 3 files
- `python/` -- 29 files
- `rust/` -- 3433 files
- `swift/` -- 15 files

<!-- AUTO:BINDINGS_INDEX:END -->
