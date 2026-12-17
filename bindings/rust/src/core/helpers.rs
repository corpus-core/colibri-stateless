//! Free-standing helpers around the C API that don't need a context.

use crate::ffi;
use crate::types::{ColibriError, MethodType, ProofError};
use std::ffi::CString;
use std::ptr;

/// Query whether an RPC method can be handled by Colibri for the given
/// chain, and how (see [`MethodType`]).
///
/// Wraps [`c4_get_method_support`](crate::ffi::c4_get_method_support).
/// `params` (JSON array string) and `flags` are forwarded to the C core
/// -- they only matter for the small set of methods whose classification
/// depends on PAP/cache state (e.g. `eth_call` may become
/// `MethodType::Local` when its result is cached).
pub fn get_method_support(
    chain_id: u64,
    method: &str,
    params: Option<&str>,
    flags: u32,
) -> Result<MethodType, ColibriError> {
    let c_method = CString::new(method)?;
    let c_params = params.map(CString::new).transpose()?;
    let params_ptr = c_params
        .as_ref()
        .map(|c| c.as_ptr() as *mut _)
        .unwrap_or(ptr::null_mut());
    let raw = unsafe {
        ffi::c4_get_method_support(chain_id, c_method.as_ptr() as *mut _, params_ptr, flags)
    };
    Ok(MethodType::from_support_code(raw))
}

/// Convenience wrapper: no params, no verify flags.
pub fn get_method_type(chain_id: u64, method: &str) -> Result<MethodType, ColibriError> {
    get_method_support(chain_id, method, None, 0)
}

/// Return the compiled-in Colibri version number
/// (`c4_get_current_version_number`).
pub fn get_current_version_number() -> u32 {
    unsafe { ffi::c4_get_current_version_number() }
}

/// Decode a proof (an SSZ `C4Request`) into JSON without verifying it
/// (`c4_decode_proof`). The bytes are checked as an SSZ object of the type
/// the proof's header names before they are decoded.
///
/// Returns the decoded proof, a JSON object with the `C4Request` fields
/// (`version`, `data`, `proof`, `sync_data`).
///
/// # Errors
///
/// [`ProofError::InvalidData`](crate::ProofError::InvalidData) with the C
/// core's reason when the header names no known proof type
/// (`Unknown proof format: ...`) or the bytes are not a valid object of that
/// type (`Invalid proof: ...`, the message of `ssz_is_valid`).
pub fn decode_proof(proof: &[u8]) -> Result<serde_json::Value, ColibriError> {
    // `bytes_t` holds a 32-bit length.
    if u32::try_from(proof.len()).is_err() {
        return Err(ProofError::InvalidData("Invalid proof: longer than 4 GiB".into()).into());
    }
    let ptr = unsafe { ffi::c4_decode_proof(slice_as_bytes(proof)) };
    if ptr.is_null() {
        return Err(ColibriError::NullPointer);
    }
    // SAFETY: a non-NULL result is a NUL-terminated string the C core
    // allocated with `malloc` and hands over to the caller.
    let text = unsafe { std::ffi::CStr::from_ptr(ptr) }
        .to_string_lossy()
        .into_owned();
    unsafe { libc::free(ptr as *mut libc::c_void) };
    // `{"result": <proof>}` or `{"error": "<why the proof was rejected>"}`
    let mut status: serde_json::Value = serde_json::from_str(&text)?;
    if let Some(error) = status.get("error").and_then(|e| e.as_str()) {
        return Err(ProofError::InvalidData(error.to_string()).into());
    }
    match status.get_mut("result") {
        Some(result) => Ok(result.take()),
        None => Err(ProofError::InvalidData(format!("unexpected decoder answer: {text}")).into()),
    }
}

// ---------------------------------------------------------------------
// bytes_t helpers used by the low-level context wrappers.
// ---------------------------------------------------------------------

/// Copy the memory referenced by `bytes` into an owned [`Vec<u8>`].
#[cfg(feature = "prover")]
pub(crate) fn bytes_to_vec(bytes: ffi::bytes_t) -> Vec<u8> {
    if bytes.data.is_null() || bytes.len == 0 {
        Vec::new()
    } else {
        unsafe { std::slice::from_raw_parts(bytes.data, bytes.len as usize).to_vec() }
    }
}

/// Build a `bytes_t` **view** over the given slice. The returned
/// struct does not own its memory -- the caller must keep `data`
/// alive for the duration of the FFI call.
pub(crate) fn slice_as_bytes(data: &[u8]) -> ffi::bytes_t {
    ffi::bytes_t {
        len: data.len() as u32,
        data: data.as_ptr() as *mut u8,
    }
}
