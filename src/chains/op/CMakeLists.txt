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


if(NOT MSVC)
  set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wno-excess-initializers")
  set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -Wno-excess-initializers")
endif()



# Same rule as in src/chains/eth: the EVM defines only apply together with ETH_CALL.
if (ETH_CALL AND (EVMLIGHT OR EVMONE))
    if (EVMONE) 
       add_definitions(-DEVMONE)
    else()
       add_definitions(-DEVMLIGHT)
    endif()
    add_definitions(-DEVM -DINTX)
    if (PRECOMPILES_RIPEMD160)
        add_definitions(-DPRECOMPILED_RIPEMD160)
    endif()
endif()


set(VERIFIER_SOURCES
  verifier/op_verify.c
  verifier/op_verify_block.c
  verifier/op_zstd.c
  verifier/op_chains_conf.c
)

if(ETH_ACCOUNT)
  add_definitions(-DETH_ACCOUNT)
endif()
if(ETH_TX)
  add_definitions(-DETH_TX)
endif()
if(ETH_BLOCK)
  add_definitions(-DETH_BLOCK)
endif()
if(ETH_RECEIPT)
  add_definitions(-DETH_RECEIPT)
endif()
if(ETH_LOGS)
  add_definitions(-DETH_LOGS)
endif()
if(ETH_CALL)
  add_definitions(-DETH_CALL)
endif()

add_verifier(
  NAME op_verifier
  SOURCES ${VERIFIER_SOURCES}
  DEPENDS util eth_verifier zstd
  GET_REQ_TYPE c4_op_get_request_type
  VERIFY c4_op_verify
  METHOD_TYPE c4_op_get_method_type
  INIT_RPC_CTX op_init_rpc_ctx
  REGISTER_CHAIN c4_op_register_chain
  CHAIN_TYPE C4_CHAIN_TYPE_OP
)


add_prover(
  NAME op_prover
  SOURCES 
    prover/op_prover.c
    prover/op_proof_block.c
  DEPENDS util eth_prover op_verifier
  PROOF op_prover_execute
)


# Determine dependencies based on available bridges
set(OP_SERVER_DEPENDS op_prover eth_server_handler)

# Create server handler with correct dependencies
add_server_handler(
  NAME op_server_handler
  SOURCES 
    server/handler.c
    server/preconf.c
    server/op_conf.c
  DEPENDS ${OP_SERVER_DEPENDS}
  INIT_FUNC op_server_init
  SHUTDOWN_FUNC op_server_shutdown
  CONFIG_FUNC op_configure
)
