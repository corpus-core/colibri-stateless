//! Safe wrapper around `c4_create_rpc_ctx` and friends -- the "unified
//! RPC" entry point that combines proof generation and verification in
//! one context.

use crate::ffi;
use crate::types::{ColibriError, ProverMode};
use std::ffi::{c_void, CStr, CString};
use std::ptr;

/// RAII wrapper around an RPC context (`void*` in C).
pub struct RpcCtx {
    ctx: *mut c_void,
}

impl RpcCtx {
    /// Create an RPC context.
    pub fn new(
        method: &str,
        params: &str,
        chain_id: u64,
        prover_flags: u32,
        verify_flags: u32,
        prover_mode: ProverMode,
    ) -> Result<Self, ColibriError> {
        let c_method = CString::new(method)?;
        let c_params = CString::new(params)?;
        let ctx = unsafe {
            ffi::c4_create_rpc_ctx(
                c_method.as_ptr() as *mut _,
                c_params.as_ptr() as *mut _,
                chain_id,
                prover_flags,
                verify_flags,
                prover_mode.as_native(),
            )
        };
        if ctx.is_null() {
            return Err(ColibriError::Ffi(format!(
                "c4_create_rpc_ctx returned NULL for '{method}'"
            )));
        }
        Ok(Self { ctx })
    }

    /// Advance the RPC state machine one step.
    pub fn execute_json_status(&mut self) -> Result<String, ColibriError> {
        unsafe {
            let ptr = ffi::c4_rpc_execute_json_status(self.ctx);
            if ptr.is_null() {
                return Err(ColibriError::Ffi(
                    "rpc_execute_json_status returned NULL".into(),
                ));
            }
            let s = CStr::from_ptr(ptr).to_string_lossy().into_owned();
            libc::free(ptr as *mut libc::c_void);
            Ok(s)
        }
    }

    /// Configure witness signer keys (hex string, `0x`-prefixed) for
    /// verifying alternative trust anchors.
    pub fn set_witness_keys(&mut self, keys: &str) -> Result<(), ColibriError> {
        let c = CString::new(keys)?;
        unsafe { ffi::c4_rpc_set_witness_keys(self.ctx, c.as_ptr()) };
        Ok(())
    }

    /// Configure proxy endpoints (`ProverMode::Proxy`). Both arguments
    /// are comma-separated URL lists.
    pub fn set_proxy_urls(
        &mut self,
        rpc_urls: &str,
        beacon_urls: &str,
    ) -> Result<(), ColibriError> {
        let c_rpc = CString::new(rpc_urls)?;
        let c_bcn = CString::new(beacon_urls)?;
        unsafe { ffi::c4_rpc_set_proxy_urls(self.ctx, c_rpc.as_ptr(), c_bcn.as_ptr()) };
        Ok(())
    }

    /// Update the freshness lower bound (`min_latest_block_ts`).
    pub fn set_min_latest_block_ts(&mut self, ts: u64) {
        unsafe { ffi::c4_rpc_set_min_latest_block_ts(self.ctx, ts) };
    }

    /// Set the freshness lower bound from a maximum age: `now -
    /// max_age_seconds`, with `now` read once, here, from the verifier's
    /// clock (the time fixed by [`set_fixed_time`], or the system clock).
    /// A slow answer is still checked against that bound. `0` disables the
    /// check.
    pub fn set_max_latest_age(&mut self, max_age_seconds: u64) {
        unsafe { ffi::c4_rpc_set_max_latest_age(self.ctx, max_age_seconds) };
    }
}

impl Drop for RpcCtx {
    fn drop(&mut self) {
        if !self.ctx.is_null() {
            unsafe { ffi::c4_free_rpc_ctx(self.ctx) };
            self.ctx = ptr::null_mut();
        }
    }
}

unsafe impl Send for RpcCtx {}

/// Configure the trusted checkpoint for `chain_id` globally. Applies to
/// all future contexts (mirrors `c4_set_checkpoint`).
pub fn set_checkpoint(chain_id: u64, checkpoint: &str) -> Result<(), ColibriError> {
    let c = CString::new(checkpoint)?;
    unsafe { ffi::c4_set_checkpoint(chain_id, c.as_ptr()) };
    Ok(())
}

/// Clears in-process prover/verifier caches. Call between fixture-backed
/// tests that share one process. Persistent storage is left untouched.
pub fn reset_caches() {
    unsafe { ffi::c4_reset_caches() };
}

/// Fixes the wall clock the verifier reads, in Unix seconds; `None` (or
/// `Some(0)`) goes back to the system clock (mirrors `c4_set_fixed_time`).
///
/// Earlier the verifier read the clock only for the age of the PAP
/// transaction cache and of its pending list; every clock read of the
/// verifier now follows it: the PAP cache, the fork-schedule cache, the
/// Arbitrum batch poster's age and the `"latest"` freshness bound
/// (`max_latest_age_seconds`, [`RpcCtx::set_max_latest_age`]). A host that
/// replays recorded traffic, or a test, fixes it to the instant the traffic
/// was recorded, so the same input gives the same data requests and the
/// same stored bytes. It is process-wide: set it before a context runs, not
/// while one does.
pub fn set_fixed_time(unix_seconds: Option<u64>) {
    unsafe { ffi::c4_set_fixed_time(unix_seconds.unwrap_or(0)) };
}
