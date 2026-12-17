# CMake Flag Matrix Test

Colibri has many CMake options to strip features from the build (see the option table in
`AGENTS.md`). Rarely used combinations tend to break silently. This test builds a list of
option combinations and expects each one to either

- **build**, and pass the runtime check below, or
- **fail at configure time** with a readable `Invalid CMake option combination: ...`
  message (see the validation block in the top-level `CMakeLists.txt`),

but never to fail with a compile or link error.

## Running

```sh
scripts/test_cmake_flags.sh                    # all cases (takes a while)
scripts/test_cmake_flags.sh no-eth-call evmlight   # selected cases
scripts/test_cmake_flags.sh --list             # list the case names
```

Build trees go to `build-flags/<case>` (`BUILD_ROOT` overrides this). Trees of passing
cases are deleted unless `KEEP_BUILDS=1`. A Markdown summary is written to
`build-flags/summary.md`.

In CI the matrix runs in `.github/workflows/cmake-flags.yml` on pushes to `dev` / `main`
and on manual dispatch (with an optional list of cases), one job per case.

## Runtime check

Every case adds this directory through `-DINCLUDE=test/cmake_flags`, which builds
`cmake_flags_check` (`flag_check.c`). For each RPC method that belongs to an `ETH_*`
option (`ETH_CALL`, `ETH_ACCOUNT`, `ETH_BLOCK`, `ETH_TX`, `ETH_RECEIPT`, `ETH_LOGS`,
`ETH_UTIL`) it checks:

- option **ON**: `c4_get_method_type` classifies the method as supported.
- option **OFF**: the method is `METHOD_NOT_SUPPORTED`, and both `c4_verify_init` and the
  unified RPC API (`c4_rpc_execute`, if `PROVER` is built) fail right away with a
  "not supported" error, without requesting any data.

The call methods (`eth_call`, `eth_estimateGas`, `colibri_simulateTransaction`) also
need `EVMONE=ON`; without an EVM they are reported as not supported.

## Adding a case

Add a line to `CASES` in `scripts/test_cmake_flags.sh`:

```
"<name>|build|<cmake flags>"
"<name>|config-error:<regex of the expected message>|<cmake flags>"
```

If a new combination cannot work, add a check with `c4_invalid_options(...)` to the
top-level `CMakeLists.txt` instead of letting it fail in the compiler or linker.
