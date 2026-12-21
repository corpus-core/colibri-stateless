#include "handler.h"
#include "chains/eth/server/handler.h" // c4_handle_proof_get_request
#include "logger.h"

void op_server_init(http_server_t* server) {
  OP_HANDLER_CHECK(server);

  log_info("Initializing OP-Stack server handlers...");
  // Cache-friendly GET variant used by hybrid clients to fetch block (header) proofs. The handler
  // belongs to the Ethereum module: it only rebuilds the proof request from the path, and the
  // prover of the chain of this server answers it.
  c4_register_http_handler(c4_handle_proof_get_request);
  c4_register_internal_handler(c4_handle_preconf);
}

void op_server_shutdown(http_server_t* server) {
  OP_HANDLER_CHECK(server);

  log_info("🛑 Shutting down OP server handler...");
  log_info("✅ OP server handler shutdown complete");
}
