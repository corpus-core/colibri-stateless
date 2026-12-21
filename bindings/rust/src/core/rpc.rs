//! Safe wrapper around `c4_create_rpc_ctx` and friends -- the "unified
//! RPC" entry point that combines proof generation and verification in
//! one context.

use super::pending::Step;
use crate::ffi;
use crate::types::{ColibriError, ProverMode};
use std::ffi::{c_void, CStr, CString};
use std::ptr;

/// RAII wrapper around an RPC context (`void*` in C).
pub struct RpcCtx {
    ctx: *mut c_void,
}

/// `VERIFY_FLAG_NO_LOCAL_FALLBACK`: a failed remote proof ends the context
/// with an error instead of being replaced by a local proof. Pass it in
/// the `verify_flags` of [`RpcCtx::new`]; the `Colibri` client sets it
/// through `ColibriBuilder::no_local_fallback`.
pub const VERIFY_FLAG_NO_LOCAL_FALLBACK: u32 = 1 << 14;

/// Verify flags every context gets without the `prover` feature: the crate
/// then never proves locally, also when it is linked against a prebuilt
/// archive (`COLIBRI_LIB_DIR`) that contains the prover.
#[cfg(not(feature = "prover"))]
const NO_PROVER_VERIFY_FLAGS: u32 = VERIFY_FLAG_NO_LOCAL_FALLBACK;
#[cfg(feature = "prover")]
const NO_PROVER_VERIFY_FLAGS: u32 = 0;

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
                verify_flags | NO_PROVER_VERIFY_FLAGS,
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

    /// Advance the RPC state machine one step. Pending requests come back
    /// as [`PendingRequest`](super::PendingRequest)s that borrow this
    /// context until they are answered.
    pub fn execute(&mut self) -> Result<Step<'_>, ColibriError> {
        self.execute_with_status().map(|(step, _)| step)
    }

    /// Like [`execute`](Self::execute), and also returns the JSON status
    /// text the step was parsed from, as the C core wrote it, for hosts
    /// that log, forward or compare it. Its `req_ptr` values are the
    /// requests' [`req_ptr`](crate::DataRequest::req_ptr).
    pub fn execute_with_status(&mut self) -> Result<(Step<'_>, String), ColibriError> {
        let raw = self.execute_json_status()?;
        // SAFETY: `raw` is the status this context just returned, and the
        // step borrows the context mutably.
        let step = unsafe { Step::from_json(&raw) }?;
        Ok((step, raw))
    }

    /// Advance the RPC state machine one step and return the raw JSON
    /// status. Prefer [`execute`](Self::execute), whose pending requests
    /// can be answered without `unsafe`.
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

    /// Set the maximum age of a `"latest"` block: the verifier rejects a
    /// block older than `now - max_age_seconds`, where `now` is the time of
    /// this request, read once from the verifier's clock (the time fixed by
    /// [`set_fixed_time`], or the system clock) when the context was created,
    /// or set with [`RpcCtx::set_now_ms`]. A slow answer is still checked
    /// against that time. `0` disables the check.
    pub fn set_max_latest_age(&mut self, max_age_seconds: u64) {
        unsafe { ffi::c4_rpc_set_max_latest_age(self.ctx, max_age_seconds) };
    }

    /// Set the time of this request (Unix milliseconds), used for every time
    /// comparison of the request: the `"latest"` bound, the PAP cache, the
    /// fork-schedule cache. Unlike [`set_fixed_time`] it affects only this
    /// context, so requests replayed at different times can run side by
    /// side. Set it before the first `execute`; `0` keeps the current value.
    pub fn set_now_ms(&mut self, now_ms: u64) {
        unsafe { ffi::c4_rpc_set_now_ms(self.ctx, now_ms) };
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
/// same stored bytes. It is process-wide and read once per context, when it
/// is created; a non-zero value is logged as a warning, since a time in the
/// past weakens the `"latest"` check. For one request use
/// [`RpcCtx::set_now_ms`] / [`Verifier::set_now_ms`](crate::Verifier::set_now_ms).
pub fn set_fixed_time(unix_seconds: Option<u64>) {
    unsafe { ffi::c4_set_fixed_time(unix_seconds.unwrap_or(0)) };
}
