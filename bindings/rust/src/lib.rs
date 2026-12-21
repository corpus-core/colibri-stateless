//! # Colibri Stateless -- Rust bindings
//!
//! Rust bindings for [Colibri Stateless][repo], a high-performance
//! stateless prover / verifier for Ethereum and OP-Stack chains.
//!
//! The main entry point is [`Colibri`]. Configure it via
//! [`Colibri::builder`] and call [`Colibri::rpc`] to execute a
//! cryptographically verified RPC call:
//!
//! ```no_run
//! # #[cfg(feature = "http")]
//! # async fn run() -> Result<(), colibri_stateless::ColibriError> {
//! use colibri_stateless::{Colibri, MAINNET};
//! use serde_json::json;
//!
//! let client = Colibri::builder(MAINNET).build();
//! let balance = client
//!     .rpc("eth_getBalance", &json!(["0xd8dA6BF26964aF9D7eEd9e03E53415D37aA96045", "latest"]))
//!     .await?;
//! println!("balance: {balance}");
//! # Ok(()) }
//! ```
//!
//! [`Colibri`] needs the `http` feature (on by default), which brings in
//! tokio and reqwest. With `default-features = false` the crate keeps
//! the lower-level building blocks below, for hosts that do their own
//! I/O.
//!
//! Lower-level building blocks are also exposed:
//!
//! - [`Prover`] / [`Verifier`] / [`RpcCtx`] wrap the corresponding C
//!   contexts and let you drive the state machine yourself: `execute()`
//!   returns a [`Step`] whose [`PendingRequest`]s are answered without
//!   `unsafe`. [`Prover`] needs the `prover` feature (on by default);
//!   without it the C core is built verifier-only and proofs come from a
//!   remote prover.
//! - [`get_method_support`] classifies an RPC method (proofable, local,
//!   ...).
//! - [`Storage`] plus [`FileStorage`] / [`MemoryStorage`] persist the
//!   sync-committee state used by the verifier.
//!
//! For running the shared integration tests against `test/data`, see
//! the `testing` module (enabled by default in `cargo test`).
//!
//! [repo]: https://github.com/corpus-core/colibri-stateless

//!
// `Prover` exists only with the `prover` feature; without it the docs link to docs.rs.
#![cfg_attr(feature = "prover", doc = "[`Prover`]: crate::Prover")]
#![cfg_attr(
    not(feature = "prover"),
    doc = "[`Prover`]: https://docs.rs/colibri-stateless/latest/colibri_stateless/struct.Prover.html"
)]
// The docs are published with every feature on (docs.rs). Without `http`
// the links to the `Colibri` client have no target; that is not an error.
#![cfg_attr(not(feature = "http"), allow(rustdoc::broken_intra_doc_links))]
#![warn(missing_docs)]
#![allow(clippy::needless_doctest_main)]

pub mod core;
mod ffi;
pub mod storage;
pub mod testing;
pub mod types;

#[cfg(feature = "prover")]
pub use core::Prover;
pub use core::{
    decode_proof, get_current_version_number, get_method_support, get_method_type, req_set_error,
    req_set_response, reset_caches, set_checkpoint, set_fixed_time, PendingRequest, RpcCtx, Step,
    Verifier, VERIFY_FLAG_NO_LOCAL_FALLBACK,
};
#[cfg(feature = "http")]
pub use core::{Colibri, ColibriBuilder, ColibriConfig, RequestHandler};
pub use storage::{
    default_storage, register_storage, register_storage_at, DefaultStorage, FileStorage,
    MemoryStorage, Storage,
};
pub use types::{
    default_beacon_apis, default_checkpointz, default_eth_rpcs, default_provers, ColibriError,
    DataRequest, Encoding, HttpError, HttpMethod, MethodType, PrivacyMode, ProofError, ProverMode,
    RequestType, RevertError, RpcError, Status, StorageError, VerificationError, CHIADO, GNOSIS,
    MAINNET, PLATABERGET, SEPOLIA,
};
