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

# Runtime check for the CMake flag matrix (scripts/test_cmake_flags.sh).
# Included via `-DINCLUDE=test/cmake_flags`. It builds `cmake_flags_check`, which
# asserts that every RPC method whose verifier module was disabled by an ETH_*
# option is rejected with a clear "not supported" error, and that every enabled
# method is still accepted.

if(NOT VERIFIER OR NOT CHAIN_ETH)
  message(STATUS "cmake_flags_check skipped (requires VERIFIER=ON and CHAIN_ETH=ON)")
  return()
endif()

add_executable(cmake_flags_check flag_check.c)
target_include_directories(cmake_flags_check PRIVATE
  ${CMAKE_SOURCE_DIR}/src
  ${CMAKE_SOURCE_DIR}/src/util
  ${CMAKE_SOURCE_DIR}/src/verifier
)

# GNU ld does not rescan static archives (chain modules call back into `verifier`).
if(UNIX AND NOT APPLE)
  target_link_libraries(cmake_flags_check PRIVATE "-Wl,--start-group")
endif()
target_link_libraries(cmake_flags_check PRIVATE verifier eth_verifier util)
if(TARGET api)
  target_link_libraries(cmake_flags_check PRIVATE api)
  target_include_directories(cmake_flags_check PRIVATE ${CMAKE_SOURCE_DIR}/src/api)
  target_compile_definitions(cmake_flags_check PRIVATE CHECK_RPC_API=1)
endif()

# Mirror the feature options, so the check knows which methods must work.
# eth_call verification additionally needs an EVM (EVMONE); without it the call
# methods are reported as not supported.
if(ETH_CALL AND EVMONE)
  target_compile_definitions(cmake_flags_check PRIVATE EXPECT_ETH_CALL=1)
else()
  target_compile_definitions(cmake_flags_check PRIVATE EXPECT_ETH_CALL=0)
endif()
foreach(flag ETH_ACCOUNT ETH_BLOCK ETH_TX ETH_RECEIPT ETH_LOGS ETH_UTIL)
  if(${flag})
    target_compile_definitions(cmake_flags_check PRIVATE EXPECT_${flag}=1)
  else()
    target_compile_definitions(cmake_flags_check PRIVATE EXPECT_${flag}=0)
  endif()
endforeach()
