# Copyright (c) 2025,2026 corpus.core GmbH
# SPDX-License-Identifier: MIT
#
# Generates `${CMAKE_BINARY_DIR}/c4_build_config.h` with the effective values of the
# CMake options, printed by `c4_print_version()` (`--version` of the CLI tools and
# the server).
#
# Many feature defines (ETH_*, EVMONE, USE_CHECKPOINTZ, ...) are only set with a
# directory-scoped `add_definitions` and are not visible in src/util, so the values
# are taken from CMake directly. Include this file at the top level after
# `add_subdirectory(src)`, so the options of the chain modules are defined.

# Every option() of the project (outside libs/, bindings/ and test/) must either be
# shown below or be listed here. `scripts/test_cmake_flags.sh --check-build-config`
# enforces this, so a new option can not be forgotten in --version.
set(C4_BUILD_CONFIG_NOT_SHOWN
  # language bindings: they do not build the CLI tools that print --version
  C4_PYTHON DART KOTLIN SWIFT NODE_ADDON GO_BINDING
  # extra build artifacts / packaging, no effect on the library code
  BUILD_KONA_BRIDGE ETH_ZKPROOF_BUILD_HOST INSTALLER COMBINED_STATIC_LIB
  # only selects how the KZG trusted setup is stored (embedded header or file)
  ETH_PRECOMPILE_EMBED
  # has no implementation; without EVMONE the "EVM" line shows "none"
  EVMLIGHT
)

# Appends one line to C4_BUILD_CONFIG_LINES.
#   label: text shown in the output
#   value: printed as-is (use c4_build_config_flag for booleans)
macro(c4_build_config_line label value)
  string(LENGTH "${label}" _len)
  math(EXPR _pad "22 - ${_len}")
  if(_pad LESS 1)
    set(_pad 1)
  endif()
  set(_spaces "")
  foreach(_i RANGE 1 ${_pad})
    string(APPEND _spaces " ")
  endforeach()
  string(APPEND C4_BUILD_CONFIG_LINES "  \"  ${label}:${_spaces}${value}\\n\" \\\n")
endmacro()

# Appends a boolean line ("enabled" / "disabled").
macro(c4_build_config_flag label)
  if(${ARGN})
    c4_build_config_line("${label}" "enabled")
  else()
    c4_build_config_line("${label}" "disabled")
  endif()
endmacro()

# Appends a section header.
macro(c4_build_config_section title)
  string(APPEND C4_BUILD_CONFIG_LINES "  \"\\n${title}:\\n\" \\\n")
endmacro()

set(C4_BUILD_CONFIG_LINES "")

c4_build_config_section("Build")
if(CMAKE_BUILD_TYPE)
  c4_build_config_line("Build Type" "${CMAKE_BUILD_TYPE}")
endif()
c4_build_config_flag("Test Mode" TEST)
c4_build_config_flag("Coverage" COVERAGE)
c4_build_config_flag("Shared Library" SHAREDLIB)
c4_build_config_flag("Error Messages" MESSAGES)
c4_build_config_flag("Static Memory" STATIC_MEMORY)
c4_build_config_flag("Embedded Target" EMBEDDED)
c4_build_config_flag("WebAssembly" WASM)

c4_build_config_section("Components")
c4_build_config_flag("Prover" PROVER)
c4_build_config_flag("Verifier" VERIFIER)
c4_build_config_flag("CLI Tools" CLI)
c4_build_config_flag("CURL Support" CURL)
c4_build_config_flag("HTTP Server" HTTP_SERVER)
c4_build_config_flag("GeoIP Support" HTTP_SERVER AND HTTP_SERVER_GEO)
c4_build_config_flag("Prover Cache" PROVER_CACHE)
c4_build_config_flag("Prover Trace" PROVER_TRACE)

c4_build_config_section("Chain Support")
c4_build_config_flag("Ethereum" CHAIN_ETH)
c4_build_config_flag("OP Stack" CHAIN_OP)
c4_build_config_flag("EEZ" CHAIN_EEZ)
c4_build_config_flag("Arbitrum" CHAIN_ARB)
if(EXTRA_CHAIN)
  c4_build_config_line("Extra Chains" "${EXTRA_CHAIN}")
endif()

if(CHAIN_ETH AND VERIFIER)
  c4_build_config_section("Verified Methods")
  c4_build_config_flag("Account (ETH_ACCOUNT)" ETH_ACCOUNT)
  c4_build_config_flag("Transaction (ETH_TX)" ETH_TX)
  c4_build_config_flag("Block (ETH_BLOCK)" ETH_BLOCK)
  c4_build_config_flag("Receipt (ETH_RECEIPT)" ETH_RECEIPT)
  c4_build_config_flag("Logs (ETH_LOGS)" ETH_LOGS)
  c4_build_config_flag("Call (ETH_CALL)" ETH_CALL)
  c4_build_config_flag("Utils (ETH_UTIL)" ETH_UTIL)

  c4_build_config_section("Verification")
  # The EVM and the precompiles are only built together with ETH_CALL.
  if(ETH_CALL AND EVMONE)
    c4_build_config_line("EVM" "evmone")
  else()
    c4_build_config_line("EVM" "none")
  endif()
  # option names spelled out, so --check-build-config finds them
  set(_precompiles "")
  if(ETH_CALL AND PRECOMPILES_RIPEMD160)
    list(APPEND _precompiles RIPEMD160)
  endif()
  if(ETH_CALL AND PRECOMPILES_BN128)
    list(APPEND _precompiles BN128)
  endif()
  if(ETH_CALL AND PRECOMPILES_KZG)
    list(APPEND _precompiles KZG)
  endif()
  if(_precompiles)
    string(REPLACE ";" ", " _precompiles "${_precompiles}")
  else()
    set(_precompiles "none")
  endif()
  c4_build_config_line("Precompiles" "${_precompiles}")
  c4_build_config_flag("ZK Proofs" ETH_ZKPROOF)
  c4_build_config_flag("MCL" USE_MCL)
  c4_build_config_flag("PAP" PAP AND VERIFIER)
  c4_build_config_flag("Checkpointz" USE_CHECKPOINTZ)
  c4_build_config_flag("Witness Signer" WITNESS_SIGNER)
  c4_build_config_flag("Oblivious Nodes" ETH_OBLIVIOUS)

  c4_build_config_section("Caches & Storage")
  c4_build_config_flag("BLS Deserialize" BLS_DESERIALIZE)
  c4_build_config_flag("Block Hash Cache" BLOCK_HASH_CACHE)
  c4_build_config_flag("EL Header Cache" EL_HEADER_CACHE AND CHAIN_ETH AND NOT EMBEDDED)
  c4_build_config_flag("Zero Hashes" PRECOMPILE_ZERO_HASHES)
  c4_build_config_flag("File Storage" FILE_STORAGE AND NOT WASM)
  c4_build_config_flag("Memory Storage" MEMORY_STORAGE)
endif()

set(_content "// Generated by src/util/build_config.cmake. Do not edit.
#ifndef c4_build_config_h__
#define c4_build_config_h__

// Effective CMake options of this build, as printed by c4_print_version().
#define C4_BUILD_CONFIG \\
${C4_BUILD_CONFIG_LINES}  \"\"

#endif
")
# Only rewrite the header if it changed, so a reconfigure does not rebuild util.
# (file(CONFIGURE) would do this, but needs CMake 3.18; the project supports 3.10.)
set(_header "${CMAKE_BINARY_DIR}/c4_build_config.h")
set(_old "")
if(EXISTS "${_header}")
  file(READ "${_header}" _old)
endif()
if(NOT _old STREQUAL _content)
  file(WRITE "${_header}" "${_content}")
endif()
