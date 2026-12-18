//! High-level Rust API around the C core.
//!
//! Structured similarly to [`bindings/python/src/colibri/client.py`][py]:
//! a [`Colibri`] host manages the network side, while low-level context
//! wrappers ([`Prover`], [`Verifier`], [`RpcCtx`]) expose the raw state
//! machine for callers who want to drive the loop themselves.
//!
//! [py]: https://github.com/corpus-core/colibri-stateless/blob/dev/bindings/python/src/colibri/client.py
// `Prover` exists only with the `prover` feature; without it the docs link to docs.rs.
#![cfg_attr(feature = "prover", doc = "[`Prover`]: crate::Prover")]
#![cfg_attr(
    not(feature = "prover"),
    doc = "[`Prover`]: https://docs.rs/colibri-stateless/latest/colibri_stateless/struct.Prover.html"
)]

#[cfg(feature = "http")]
mod client;
mod helpers;
mod pending;
#[cfg(feature = "prover")]
mod prover;
mod request;
mod rpc;
mod verifier;

#[cfg(feature = "http")]
pub use client::{Colibri, ColibriBuilder, ColibriConfig, RequestHandler};
pub use helpers::{decode_proof, get_current_version_number, get_method_support, get_method_type};
pub use pending::{PendingRequest, Step};
#[cfg(feature = "prover")]
pub use prover::Prover;
pub use request::{set_error as req_set_error, set_response as req_set_response};
pub use rpc::{
    reset_caches, set_checkpoint, set_fixed_time, RpcCtx, VERIFY_FLAG_NO_LOCAL_FALLBACK,
};
pub use verifier::Verifier;
