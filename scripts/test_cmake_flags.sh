#!/usr/bin/env bash
# Copyright (c) 2025,2026 corpus.core GmbH
# SPDX-License-Identifier: MIT
#
# CMake flag matrix test.
#
# Configures and builds colibri with a list of CMake option combinations. Each
# combination must either
#   - configure, build and pass the runtime check (`cmake_flags_check`, see
#     test/cmake_flags/), which asserts that methods of disabled ETH_* modules are
#     rejected with a clear "not supported" error, or
#   - fail at configure time with an expected, readable error message
#     (`config-error:<regex>`), never with a cryptic compile or link error.
#
# Usage:
#   scripts/test_cmake_flags.sh                 run all cases
#   scripts/test_cmake_flags.sh <name>...       run only the named cases
#   scripts/test_cmake_flags.sh --list          print the case names
#   scripts/test_cmake_flags.sh --list-json     print the case names as JSON array (CI matrix)
#   scripts/test_cmake_flags.sh --check-build-config
#                                               only check that every option() is shown by
#                                               --version (src/util/build_config.cmake) or
#                                               listed there as not shown (fast, no build)
#
# A full run (no case names) starts with --check-build-config.
#
# Environment:
#   BUILD_ROOT   directory for the build trees (default: build-flags)
#   JOBS         parallel build jobs (default: number of CPUs)
#   KEEP_BUILDS  keep each build tree after a successful case (default: 0)

set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_ROOT="${BUILD_ROOT:-$ROOT/build-flags}"
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)}"
KEEP_BUILDS="${KEEP_BUILDS:-0}"

# Options passed to every case. TEST stays OFF: it adds -DTEST globally and changes
# the code under test. The runtime check is added through INCLUDE instead.
COMMON_FLAGS="-DINCLUDE=test/cmake_flags -DTEST=OFF -DETH_ZKPROOF_BUILD_HOST=OFF"

# Chains other than ETH are switched off in most cases to keep the matrix fast;
# they get their own cases below.
NO_L2="-DCHAIN_OP=OFF -DCHAIN_EEZ=OFF -DCHAIN_ARB=OFF"

# Case list: <name>|<expectation>|<cmake flags>
#   expectation: `build` or `config-error:<extended regex>`. A config error only passes if
#   CMake stopped with our own "Invalid CMake option combination: ..." message (see the
#   top-level CMakeLists.txt) and that message matches the regex.
CASES=(
  "defaults|build|"
  "eth-only|build|$NO_L2"
  "no-eth-call|build|$NO_L2 -DETH_CALL=OFF"
  "no-eth-account|build|$NO_L2 -DETH_ACCOUNT=OFF"
  "no-eth-block|build|$NO_L2 -DETH_BLOCK=OFF -DPRECOMPILE_ZERO_HASHES=OFF"
  "no-eth-tx|build|$NO_L2 -DETH_TX=OFF"
  "no-eth-receipt|build|$NO_L2 -DETH_RECEIPT=OFF"
  "no-eth-logs|build|$NO_L2 -DETH_LOGS=OFF"
  "no-eth-util|build|$NO_L2 -DETH_UTIL=OFF"
  "no-eth-features|build|$NO_L2 -DETH_CALL=OFF -DETH_ACCOUNT=OFF -DETH_BLOCK=OFF -DETH_TX=OFF -DETH_RECEIPT=OFF -DETH_LOGS=OFF -DETH_UTIL=OFF"
  "only-eth-tx-minimal|build|$NO_L2 -DCMAKE_BUILD_TYPE=MinSizeRel -DPROVER=OFF -DCLI=OFF -DCURL=OFF -DETH_CALL=OFF -DETH_ACCOUNT=OFF -DETH_BLOCK=OFF -DETH_RECEIPT=OFF -DETH_LOGS=OFF -DETH_OBLIVIOUS=OFF -DEVMONE=OFF -DETH_ZKPROOF=OFF -DPRECOMPILE_ZERO_HASHES=OFF -DUSE_CHECKPOINTZ=OFF -DPROVER_CACHE=OFF"
  "evmlight|build|$NO_L2 -DEVMONE=OFF -DEVMLIGHT=ON"
  "no-evm|build|$NO_L2 -DEVMONE=OFF -DEVMLIGHT=OFF"
  "no-evm-no-call|build|$NO_L2 -DEVMONE=OFF -DEVMLIGHT=OFF -DETH_CALL=OFF"
  "no-precompiles|build|$NO_L2 -DPRECOMPILES_BN128=OFF -DPRECOMPILES_KZG=OFF -DPRECOMPILES_RIPEMD160=OFF"
  "no-zkproof|build|$NO_L2 -DETH_ZKPROOF=OFF"
  "no-zkproof-no-bn128|build|$NO_L2 -DETH_ZKPROOF=OFF -DPRECOMPILES_BN128=OFF"
  "use-mcl|build|$NO_L2 -DUSE_MCL=ON"
  "no-pap|build|$NO_L2 -DPAP=OFF"
  "no-optional-runtime|build|$NO_L2 -DETH_OBLIVIOUS=OFF -DUSE_CHECKPOINTZ=OFF -DWITNESS_SIGNER=OFF -DMESSAGES=OFF"
  "no-caches|build|$NO_L2 -DBLOCK_HASH_CACHE=OFF -DEL_HEADER_CACHE=OFF -DBLS_DESERIALIZE=OFF -DPRECOMPILE_ZERO_HASHES=OFF"
  "memory-storage-only|build|$NO_L2 -DFILE_STORAGE=OFF -DMEMORY_STORAGE=ON"
  "no-storage|build|$NO_L2 -DFILE_STORAGE=OFF -DMEMORY_STORAGE=OFF"
  "static-memory|build|$NO_L2 -DSTATIC_MEMORY=ON"
  "no-curl|build|$NO_L2 -DCURL=OFF"
  "no-cli|build|$NO_L2 -DCLI=OFF"
  "no-prover|build|$NO_L2 -DPROVER=OFF -DCLI=OFF"
  "verifier-only|build|$NO_L2 -DPROVER=OFF -DCLI=ON"
  "no-verifier|config-error:PROVER requires VERIFIER|$NO_L2 -DVERIFIER=OFF"
  "no-chain-eth|config-error:CHAIN_ETH=OFF is not supported|-DCHAIN_ETH=OFF"
  "chain-op|build|-DCHAIN_OP=ON -DCHAIN_EEZ=OFF -DCHAIN_ARB=OFF"
  "chain-eez|build|-DCHAIN_OP=OFF -DCHAIN_EEZ=ON -DCHAIN_ARB=OFF"
  "chain-arb|build|-DCHAIN_OP=OFF -DCHAIN_EEZ=OFF -DCHAIN_ARB=ON"
  "chain-op-reduced|build|-DCHAIN_OP=ON -DCHAIN_EEZ=OFF -DCHAIN_ARB=OFF -DETH_CALL=OFF -DETH_LOGS=OFF -DETH_RECEIPT=OFF"
  "prover-cache-trace|build|$NO_L2 -DPROVER_CACHE=ON -DPROVER_TRACE=ON"
  "http-server|build|-DHTTP_SERVER=ON -DPROVER_CACHE=ON"
  "http-server-no-prover|config-error:HTTP_SERVER=ON needs the prover|$NO_L2 -DHTTP_SERVER=ON -DPROVER=OFF -DCLI=OFF"
  "installer-no-server|build|$NO_L2 -DINSTALLER=ON -DHTTP_SERVER=OFF"
  "sharedlib|build|$NO_L2 -DSHAREDLIB=ON"
  "go-binding|build|$NO_L2 -DGO_BINDING=ON"
  "go-binding-no-prover|config-error:GO_BINDING=ON needs the prover|$NO_L2 -DGO_BINDING=ON -DPROVER=OFF -DCLI=OFF"
  "minsizerel|build|$NO_L2 -DCMAKE_BUILD_TYPE=MinSizeRel"
)

# Checks that every option() of the project (outside libs/, bindings/, test/) is either
# used in src/util/build_config.cmake (shown by --version) or listed in its
# C4_BUILD_CONFIG_NOT_SHOWN, and that this list names no option that does not exist.
check_build_config() {
  local cfg="$ROOT/src/util/build_config.cmake"
  local options not_shown used o missing="" stale=""
  options="$(cd "$ROOT" && find . \( -path ./libs -o -path ./bindings -o -path ./test -o -path './build*' -o -path ./.git -o -path ./.claude \) -prune \
    -o \( -name CMakeLists.txt -o -name '*.cmake' \) -print |
    xargs grep -hoE '^[[:space:]]*option\([[:space:]]*[A-Za-z0-9_]+' | sed -E 's/.*option\([[:space:]]*//' | sort -u)"
  # names inside the set(C4_BUILD_CONFIG_NOT_SHOWN ...) block, without comments
  not_shown="$(awk '/set\(C4_BUILD_CONFIG_NOT_SHOWN/{f=1;next} f&&/^\)/{f=0} f' "$cfg" | sed 's/#.*//' |
    tr -s ' \t' '\n' | grep -E '^[A-Za-z0-9_]+$' | sort -u)"
  # the rest of the file without comments and quoted labels: an option counts as shown
  # if its variable is used there
  used="$(awk '/set\(C4_BUILD_CONFIG_NOT_SHOWN/{f=1;next} f&&/^\)/{f=0;next} !f' "$cfg" | sed -e 's/#.*//' -e 's/"[^"]*"//g')"

  for o in $options; do
    echo "$not_shown" | grep -qx "$o" && continue
    echo "$used" | grep -qw "$o" || missing="$missing $o"
  done
  for o in $not_shown; do
    echo "$options" | grep -qx "$o" || stale="$stale $o"
  done

  if [ -n "$missing" ] || [ -n "$stale" ]; then
    [ -n "$missing" ] && echo "build config check: options not shown by --version:$missing" >&2
    [ -n "$stale" ] && echo "build config check: C4_BUILD_CONFIG_NOT_SHOWN names unknown options:$stale" >&2
    echo "  -> add them to src/util/build_config.cmake (or to C4_BUILD_CONFIG_NOT_SHOWN with a reason)" >&2
    return 1
  fi
  echo "build config check: all $(echo "$options" | wc -l | tr -d ' ') options are covered by src/util/build_config.cmake"
  return 0
}

case_field() { # <case> <index 1..3>
  echo "$1" | cut -d'|' -f"$2"
}

list_names() {
  for c in "${CASES[@]}"; do case_field "$c" 1; done
}

if [ "${1:-}" = "--list" ]; then
  list_names
  exit 0
fi
if [ "${1:-}" = "--list-json" ]; then
  printf '['
  first=1
  for n in $(list_names); do
    [ $first -eq 1 ] || printf ','
    printf '"%s"' "$n"
    first=0
  done
  printf ']\n'
  exit 0
fi

if [ "${1:-}" = "--check-build-config" ]; then
  check_build_config
  exit $?
fi

SELECTED=("$@")
is_selected() {
  [ ${#SELECTED[@]} -eq 0 ] && return 0
  for s in "${SELECTED[@]}"; do [ "$s" = "$1" ] && return 0; done
  return 1
}

# Validate the requested names before starting long builds. The names are collected
# first: piping list_names into `grep -q` would let grep exit early and make `cut`
# report "write error: Broken pipe".
ALL_NAMES="$(list_names)"
for s in "${SELECTED[@]+"${SELECTED[@]}"}"; do
  if ! echo "$ALL_NAMES" | grep -qx "$s"; then
    echo "unknown case: $s (use --list)" >&2
    exit 2
  fi
done

if [ ${#SELECTED[@]} -eq 0 ]; then
  check_build_config || exit 1
fi

mkdir -p "$BUILD_ROOT"
SUMMARY="$BUILD_ROOT/summary.md"
echo "| Case | Expected | Result | Details |" >"$SUMMARY"
echo "|------|----------|--------|---------|" >>"$SUMMARY"

passed=0
failed=0
failed_names=""

# Prints the last lines of a log, indented, for the console output.
show_log() {
  echo "    --- last lines of $1 ---"
  tail -n "${2:-40}" "$1" | sed 's/^/    /'
}

run_case() {
  local name="$1" expect="$2" flags="$3"
  local dir="$BUILD_ROOT/$name"
  local result="" details=""
  rm -rf "$dir"
  mkdir -p "$dir"

  echo "=== [$name] expect=$expect"
  echo "    flags: $flags"

  # shellcheck disable=SC2086
  (cd "$ROOT" && cmake -S . -B "$dir" $COMMON_FLAGS $flags) >"$dir/configure.log" 2>&1
  local cfg_status=$?

  case "$expect" in
    config-error:*)
      local pattern="${expect#config-error:}"
      if [ $cfg_status -eq 0 ]; then
        result="FAIL"; details="configure succeeded, expected error matching '$pattern'"
      elif grep -Eq "Invalid CMake option combination: .*$pattern" "$dir/configure.log"; then
        result="PASS"; details="$(grep -Eo "$pattern.*" "$dir/configure.log" | head -n 1 | cut -c1-200)"
      else
        result="FAIL"; details="configure failed without the expected message '$pattern'"
        show_log "$dir/configure.log"
      fi
      ;;
    build)
      if [ $cfg_status -ne 0 ]; then
        result="FAIL"; details="configure failed"
        show_log "$dir/configure.log"
      elif ! cmake --build "$dir" --parallel "$JOBS" >"$dir/build.log" 2>&1; then
        result="FAIL"; details="build failed: $(grep -m1 -E 'error:|Error [0-9]|undefined reference|Undefined symbols' "$dir/build.log" | cut -c1-200)"
        show_log "$dir/build.log" 60
      else
        local check
        check="$(find "$dir" -type f -name cmake_flags_check -perm -u+x | head -n 1)"
        if [ -z "$check" ]; then
          result="PASS"; details="built (no runtime check: VERIFIER/CHAIN_ETH off)"
        elif (cd "$dir" && "$check") >"$dir/check.log" 2>&1; then
          result="PASS"; details="built + runtime check ok"
        else
          result="FAIL"; details="runtime check failed: $(grep -m1 FAIL "$dir/check.log" | sed 's/^ *//' | cut -c1-200)"
          show_log "$dir/check.log"
        fi
      fi
      ;;
    *)
      result="FAIL"; details="invalid expectation '$expect'"
      ;;
  esac

  echo "    -> $result: $details"
  details="$(echo "$details" | tr '|' '/')"
  echo "| \`$name\` | $expect | $result | $details |" >>"$SUMMARY"
  if [ "$result" = "PASS" ]; then
    passed=$((passed + 1))
    [ "$KEEP_BUILDS" = "1" ] || rm -rf "$dir"
  else
    failed=$((failed + 1))
    failed_names="$failed_names $name"
  fi
}

for c in "${CASES[@]}"; do
  name="$(case_field "$c" 1)"
  is_selected "$name" || continue
  run_case "$name" "$(case_field "$c" 2)" "$(case_field "$c" 3)"
done

echo
echo "passed: $passed, failed: $failed"
[ -n "${GITHUB_STEP_SUMMARY:-}" ] && cat "$SUMMARY" >>"$GITHUB_STEP_SUMMARY"
if [ $failed -gt 0 ]; then
  echo "failed cases:$failed_names"
  exit 1
fi
exit 0
