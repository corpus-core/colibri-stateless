# Copyright (c) 2025,2026 corpus.core GmbH
#
# Permission is hereby granted, free of charge, to any person obtaining a copy of
# this software and associated documentation files (the "Software"), to deal in
# the Software without restriction, including without limitation the rights to
# use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of
# the Software, and to permit persons to whom the Software is furnished to do so,
# subject to the following conditions:
#
# The above copyright notice and this permission notice shall be included in all
# copies or substantial portions of the Software.
#
# THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
# IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS
# FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR
# COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER
# IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
# CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
#
# SPDX-License-Identifier: MIT

# Finde alle C-Dateien im aktuellen Verzeichnis
file(GLOB TEST_SOURCES test_*.c)

# A verifier-only build (PROVER=OFF) has no prover to link. It builds the tests
# listed here: those that need the host API and the verifier only.
if(NOT PROVER)
    set(TEST_SOURCES ${CMAKE_CURRENT_SOURCE_DIR}/test_rpc_remote_only.c)
endif()

set(TEST_INCLUDES
  ${unity_SOURCE_DIR}/src 
  ${CMAKE_SOURCE_DIR}/src 
  ${CMAKE_SOURCE_DIR}/libs/crypto
  ${CMAKE_BINARY_DIR}/_deps/blst-src/bindings
)

# Add server-specific includes if HTTP_SERVER is enabled
if(HTTP_SERVER)
  list(APPEND TEST_INCLUDES
    ${CMAKE_SOURCE_DIR}/src/prover
    ${CMAKE_SOURCE_DIR}/src/verifier
    ${CMAKE_BINARY_DIR}/_deps/llhttp-src/include
    ${CMAKE_BINARY_DIR}/_deps/libuv-src/include
  )
endif()

# We build libuv via libs/libuv and expose INTERFACE target 'libuv'
set(HAVE_LIBUV OFF)
if(TARGET libuv)
  set(HAVE_LIBUV ON)
endif()

#add_definitions(-DTEST_DATA_DIR=${CMAKE_SOURCE_DIR}/test/data)

foreach(test_source ${TEST_SOURCES})
    # Extrahiere den Dateinamen ohne Pfad und Suffix
    get_filename_component(test_name ${test_source} NAME_WE)

    # Erstelle eine ausführbare Datei für den Test
    add_executable(${test_name} ${test_source})

    # Füge die Include-Verzeichnisse hinzu
    target_include_directories(${test_name} PRIVATE ${TEST_INCLUDES})


    # GNU ld does not rescan static archives. Chain modules call back into
    # `verifier`/`prover`; tests that never reference `libapi` no longer pull
    # `colibri_common.o` into the executable (it used to be compiled as a
    # source file of every test). `--start-group` keeps scanning until the
    # cycle resolves. ld64 (macOS) and MSVC already rescan, so they skip this.
    target_link_libraries(${test_name} PRIVATE unity)
    if(UNIX AND NOT APPLE)
        target_link_libraries(${test_name} PRIVATE "-Wl,--start-group")
    endif()
    if(PROVER)
        target_link_libraries(${test_name} PRIVATE api verifier prover eth_verifier eth_prover)
    else()
        target_link_libraries(${test_name} PRIVATE api verifier eth_verifier)
    endif()
    # c4_verify_create_ctx lives in api_ffi (colibri.c), not in api.
    if("${test_name}" STREQUAL "test_colibri_ffi" OR "${test_name}" STREQUAL "test_input_validation")
        target_link_libraries(${test_name} PRIVATE api_ffi)
    endif()

    # The eth chain module sets USE_CHECKPOINTZ via directory-scoped add_definitions,
    # which does NOT propagate to consumers. Tests that include eth verifier headers
    # under the `#ifdef USE_CHECKPOINTZ` gate must mirror the flag explicitly.
    if(USE_CHECKPOINTZ)
        target_compile_definitions(${test_name} PRIVATE USE_CHECKPOINTZ)
    endif()
    # Same for ETH_OBLIVIOUS: the oblivious helper declarations in eth_verify.h
    # and the test bodies in test_oblivious_retry*.c are gated on this flag.
    if(ETH_OBLIVIOUS)
        target_compile_definitions(${test_name} PRIVATE ETH_OBLIVIOUS)
    endif()
    # EL_HEADER_CACHE is a global add_definitions in the top-level CMakeLists,
    # so tests (and bindings) inherit it automatically.
    
    if("${test_name}" STREQUAL "test_eth_precompiles")
        target_link_libraries(${test_name} PRIVATE eth_bn254 intx_wrapper eth_precompiles)
    endif()

    if("${test_name}" MATCHES "^test_evmone_" OR "${test_name}" STREQUAL "test_request_validation")
        if(EVMONE)
            target_compile_definitions(${test_name} PRIVATE EVMONE)
            target_link_libraries(${test_name} PRIVATE evmone_wrapper)
        endif()
    endif()

    # Executes bytecode to check JUMPDEST capture. The symbol lives in eth_verifier.
    if("${test_name}" STREQUAL "test_eth_verify_simulate" AND EVMONE)
        target_compile_definitions(${test_name} PRIVATE EVMONE)
    endif()

    if("${test_name}" STREQUAL "test_bn254")
        target_link_libraries(${test_name} PRIVATE eth_bn254 intx_wrapper util)
    endif()

    if("${test_name}" MATCHES "^test_op_")
        if(CHAIN_OP)
            if("${test_name}" STREQUAL "test_op_sequencer_proof")
                target_link_libraries(${test_name} PRIVATE op_verifier op_prover)
                target_include_directories(${test_name} PRIVATE
                    ${CMAKE_SOURCE_DIR}/src/chains/eth/verifier
                    ${CMAKE_SOURCE_DIR}/src/chains/eth/ssz
                    ${CMAKE_SOURCE_DIR}/src/chains/eth/prover
                    ${CMAKE_SOURCE_DIR}/src/chains/op/verifier
                    ${CMAKE_SOURCE_DIR}/src/chains/op/prover
                )
            endif()
        else()
            target_compile_definitions(${test_name} PRIVATE NO_CHAIN_OP=1)
        endif()
    endif()

    # test_register_chain exercises the generated dispatcher from `c4_register_chain`
    # across every available chain-type. It needs the chain-plugin headers and
    # explicit NO_CHAIN_* defines to compile when one of them is disabled.
    if("${test_name}" STREQUAL "test_register_chain")
        target_include_directories(${test_name} PRIVATE
            ${CMAKE_SOURCE_DIR}/src/chains/eth/ssz
            ${CMAKE_SOURCE_DIR}/src/chains/eez/verifier
            ${CMAKE_SOURCE_DIR}/src/chains/op/verifier
            ${CMAKE_SOURCE_DIR}/src/chains/arb/verifier
        )
        if(NOT CHAIN_ETH)
            target_compile_definitions(${test_name} PRIVATE NO_CHAIN_ETH=1)
        endif()
        if(NOT CHAIN_EEZ OR NOT CHAIN_ETH)
            target_compile_definitions(${test_name} PRIVATE NO_CHAIN_EEZ=1)
        else()
            target_link_libraries(${test_name} PRIVATE eez_verifier eez_prover)
        endif()
        if(NOT CHAIN_OP)
            target_compile_definitions(${test_name} PRIVATE NO_CHAIN_OP=1)
        else()
            target_link_libraries(${test_name} PRIVATE op_verifier op_prover)
        endif()
        if(NOT CHAIN_ARB)
            target_compile_definitions(${test_name} PRIVATE NO_CHAIN_ARB=1)
        else()
            target_link_libraries(${test_name} PRIVATE arb_verifier arb_prover)
        endif()
    endif()

    if("${test_name}" STREQUAL "test_arb_batch_poster")
        if(CHAIN_ARB)
            target_link_libraries(${test_name} PRIVATE arb_verifier arb_prover)
            target_include_directories(${test_name} PRIVATE
                ${CMAKE_SOURCE_DIR}/src/prover
                ${CMAKE_SOURCE_DIR}/src/chains/eth/ssz
                ${CMAKE_SOURCE_DIR}/src/chains/eth/verifier
                ${CMAKE_SOURCE_DIR}/src/chains/eth/prover
                ${CMAKE_SOURCE_DIR}/src/chains/arb/verifier
                ${CMAKE_SOURCE_DIR}/src/chains/arb/prover
            )
        else()
            target_compile_definitions(${test_name} PRIVATE NO_CHAIN_ARB=1)
        endif()
    endif()

    # EEZ tests call the module directly (chain table, storage proof, block hooks).
    if("${test_name}" STREQUAL "test_arb_preconf")
        if(CHAIN_ARB AND HTTP_SERVER)
            target_compile_definitions(${test_name} PRIVATE ARB_BLOCK_FIXTURE="${CMAKE_SOURCE_DIR}/test/data/arb_feed/block.json")
            target_include_directories(${test_name} PRIVATE
                ${CMAKE_SOURCE_DIR}/src/chains/eth/ssz
                ${CMAKE_SOURCE_DIR}/src/chains/eth/prover
                ${CMAKE_SOURCE_DIR}/src/chains/eth/verifier
                ${CMAKE_SOURCE_DIR}/src/chains/arb/prover
                ${CMAKE_SOURCE_DIR}/src/chains/arb/verifier
                ${CMAKE_SOURCE_DIR}/src/server
            )
        else()
            target_compile_definitions(${test_name} PRIVATE NO_CHAIN_ARB=1)
        endif()
    endif()

    if("${test_name}" MATCHES "^test_eez_")
        if(CHAIN_EEZ AND CHAIN_ETH)
            target_link_libraries(${test_name} PRIVATE eez_verifier eez_prover)
            target_include_directories(${test_name} PRIVATE
                ${CMAKE_SOURCE_DIR}/src/chains/eth/verifier
                ${CMAKE_SOURCE_DIR}/src/chains/eth/ssz
                ${CMAKE_SOURCE_DIR}/src/chains/eth/prover
                ${CMAKE_SOURCE_DIR}/src/chains/eez/verifier
                ${CMAKE_SOURCE_DIR}/src/chains/eez/prover
            )
        else()
            target_compile_definitions(${test_name} PRIVATE NO_CHAIN_EEZ=1)
        endif()
    endif()
    
    
    # Add server dependencies if HTTP_SERVER is enabled
    if(HTTP_SERVER)
        target_compile_definitions(${test_name} PRIVATE HTTP_SERVER)

        # Stelle sicher, dass GNU-Linker alle Symbole aus statischen Server-Bibliotheken finden:
        # serverlib zuerst, danach Handler, dann serverio, und serverlib am Ende nochmals.
        target_link_libraries(${test_name} PRIVATE
            serverlib
            ${SERVER_HANDLER_LIBS}
            serverio
            serverlib
            llhttp_static
            libuv
        )

        # Sicherheitsgurt: explizit die bekannten Handler-Bibliotheken linken, falls
        # ${SERVER_HANDLER_LIBS} in dieser Konfiguration leer bleibt (z.B. bei
        # fehlerhaften Cache-Werten oder teilweisen Chain-Builds).
        if(TARGET eth_server_handler)
            target_link_libraries(${test_name} PRIVATE eth_server_handler)
        endif()
        if(TARGET op_server_handler)
            target_link_libraries(${test_name} PRIVATE op_server_handler)
        endif()
        if(TARGET eez_server_handler)
            target_link_libraries(${test_name} PRIVATE eez_server_handler)
        endif()

        add_dependencies(${test_name} llhttp_static serverlib)
        if(TARGET serverio)
          add_dependencies(${test_name} serverio)
        endif()
        
        # Find CURL for server tests
        find_package(CURL REQUIRED)
        target_link_libraries(${test_name} PRIVATE CURL::libcurl)
    endif()

    # Special linking for uv_util tests even without HTTP_SERVER
    if("${test_name}" STREQUAL "test_uv_util")
        # If HTTP_SERVER is OFF (minsize/valgrind job), don't pull in libuv or uv_util.c.
        # Build a tiny binary that immediately skips at runtime.
        if(NOT HTTP_SERVER)
          target_compile_definitions(${test_name} PRIVATE NO_LIBUV=1)
        else()
          if(NOT HAVE_LIBUV)
            target_compile_definitions(${test_name} PRIVATE NO_LIBUV=1)
          endif()
          # Prefer linking serverio if available; otherwise compile uv_util.c directly
          if(TARGET serverio)
            target_link_libraries(${test_name} PRIVATE serverio libuv)
            target_include_directories(${test_name} PRIVATE ${CMAKE_BINARY_DIR}/_deps/libuv-src/include)
            add_dependencies(${test_name} serverio)
          else()
            message(WARNING "serverio target not found; compiling uv_util.c directly into ${test_name}")
            target_sources(${test_name} PRIVATE ${CMAKE_SOURCE_DIR}/src/server/uv_util.c)
            target_include_directories(${test_name} PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/src/server ${CMAKE_BINARY_DIR}/_deps/libuv-src/include)
            target_link_libraries(${test_name} PRIVATE util libuv)
          endif()
        endif()
    endif()

    # Suppress MSVC warning C4113 for test targets
    if(MSVC)
        target_compile_options(${test_name} PRIVATE /wd4113)
    endif()

    if(UNIX AND NOT APPLE)
        target_link_libraries(${test_name} PRIVATE "-Wl,--end-group")
    endif()

    # test_pap_pending_clock scans every verifier and host-API source for direct clock reads.
    # The list is globbed here, so a new verifier file is checked without touching the test.
    if(test_name STREQUAL "test_pap_pending_clock")
        file(GLOB _clock_scan_files RELATIVE ${CMAKE_SOURCE_DIR}
            ${CMAKE_SOURCE_DIR}/src/verifier/*.c
            ${CMAKE_SOURCE_DIR}/src/chains/*/verifier/*.c
            ${CMAKE_SOURCE_DIR}/src/api/*.c
            ${CMAKE_SOURCE_DIR}/src/chains/eth/ssz/fork_schedule_cache.c
            ${CMAKE_SOURCE_DIR}/src/util/state.c
            ${CMAKE_SOURCE_DIR}/src/cli/verifier.c)
        set(_clock_scan_header "// generated by test/unittests/CMakeLists.txt\n")
        foreach(_f ${_clock_scan_files})
            string(APPEND _clock_scan_header "\"${_f}\",\n")
        endforeach()
        file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/clock_scan_files.h.tmp "${_clock_scan_header}")
        configure_file(${CMAKE_CURRENT_BINARY_DIR}/clock_scan_files.h.tmp ${CMAKE_CURRENT_BINARY_DIR}/clock_scan_files.h COPYONLY)
        target_include_directories(${test_name} PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
        target_compile_definitions(${test_name} PRIVATE C4_SOURCE_ROOT="${CMAKE_SOURCE_DIR}/")
    endif()

    # Füge den Test zu CTest hinzu
    add_test(NAME ${test_name} COMMAND ${test_name})

    # The server tests all listen on the same port (TEST_PORT 28545 in
    # test_server_helper.h), so two of them at once fail with "Port 28545 is
    # already in use". The shared RESOURCE_LOCK makes `ctest -j N` run them one
    # after another while every other test still runs in parallel.
    file(STRINGS ${test_source} _uses_server_port REGEX "test_server_helper\\.h|PORT=28545")
    if(_uses_server_port)
        set_tests_properties(${test_name} PROPERTIES RESOURCE_LOCK c4_test_server_port)
    endif()
endforeach()

if(MSVC)
    # Add Windows-specific definitions for test compatibility
    add_definitions(-D_CRT_SECURE_NO_WARNINGS)
    add_definitions(-DWIN32_LEAN_AND_MEAN)
endif()



# Erstelle eine ausführbare Datei für den Test
add_executable(verify_only verify_only.c)

# Füge die Include-Verzeichnisse hinzu
target_include_directories(verify_only PRIVATE  ${TEST_INCLUDES})

# Define TESTDATA_DIR
target_compile_definitions(verify_only PRIVATE TESTDATA_DIR="${CMAKE_SOURCE_DIR}/test/data")


# Verknüpfe die Testausführbare mit Unity und deinem Code
target_link_libraries(verify_only verifier)