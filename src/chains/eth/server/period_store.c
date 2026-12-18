
#include "period_store.h"
#include "eth_conf.h"
#include "period_store_zk_prover.h"

bool c4_ps_file_exists(uint64_t period, const char* filename) {
  char*       path = bprintf(NULL, "%s/%l/%s", eth_config.period_store, period, filename);
  struct stat buffer;
  bool        exists = stat(path, &buffer) == 0;
  safe_free(path);
  return exists;
}

void c4_period_sync_on_head(uint64_t slot, const uint8_t block_root[32], const uint8_t header112[112]) {
  if (!eth_config.period_store) return;

  block_t block = {.slot = slot};
  memcpy(block.root, block_root, 32);
  memcpy(block.header, header112, 112);
  memcpy(block.parent_root, header112 + 16, 32);

  c4_ps_set_block(&block, false);
}

void c4_period_sync_on_checkpoint(uint64_t slot) {
  uint64_t period = slot >> 13;
  if (!eth_config.period_store) return;

  if (!eth_config.period_master_url) {
    if (!c4_ps_file_exists(period, C4_PS_LCU_SSZ)) c4_ps_schedule_fetch_lcu(period);
    // Period N-1 is finished once a checkpoint falls in period N. If its LCU was
    // refused earlier (no same-period finality yet), fetch it now.
    if (period > 0 && !c4_ps_file_exists(period - 1, C4_PS_LCU_SSZ)) c4_ps_schedule_fetch_lcu(period - 1);
    if (!c4_ps_file_exists(period, C4_PS_HISTORICAL_ROOT_JSON)) c4_ps_schedule_fetch_historical_root(period);
    // Pack missing C4_PS_ZK_PROOF_SSZ files. Groth16 inputs of recent periods may
    // arrive after this checkpoint already ran, so walk backwards from period + 1
    // until we hit an already-packed period (or the oldest known period).
    uint64_t oldest_period, newest_period;
    if (c4_ps_period_index_get_contiguous_from(0, &oldest_period, &newest_period)) {
      for (uint64_t p = period + 1;; p--) {
        // A file packed for a previous guest counts as not packed, so it is rebuilt.
        bool packed  = c4_ps_zk_proof_ssz_is_current(p);
        bool pending = !packed && c4_ps_file_exists(p, C4_PS_ZK_PROOF_G16);
        if (pending)
          c4_build_zk_sync_proof_data(p);
        else if (packed)
          break;
        if (p <= oldest_period) break;
      }
    }
    else {
      if (c4_ps_file_exists(period, C4_PS_ZK_PROOF_G16)) c4_build_zk_sync_proof_data(period);
      if (c4_ps_file_exists(period + 1, C4_PS_ZK_PROOF_G16)) c4_build_zk_sync_proof_data(period + 1);
    }
    c4_period_prover_on_checkpoint(period);
  }
  else {
    // Slave instance: optionally full-sync the period store from master for backup purposes.
    c4_ps_full_sync_on_checkpoint(period);
  }
}
