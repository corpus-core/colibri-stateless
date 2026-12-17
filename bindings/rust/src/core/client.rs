//! High-level [`Colibri`] host: manages HTTP + storage + freshness and
//! drives the C state machine to completion.
//!
//! Mirrors [`bindings/python/src/colibri/client.py`][py] one to one --
//! same URL routing, same flag encoding, same `rpc()` /
//! `create_proof()` / `verify_proof()` surface. Every request loop is
//! entirely asynchronous and fetches pending data in parallel via
//! `futures::future::join_all`.
//!
//! [py]: https://github.com/corpus-core/colibri-stateless/blob/dev/bindings/python/src/colibri/client.py

use std::sync::Arc;
use std::time::{Duration, SystemTime, UNIX_EPOCH};

use async_trait::async_trait;
use futures::future::join_all;
use reqwest::Client as HttpClient;
use serde_json::Value as JsonValue;

use super::helpers::get_current_version_number;
use super::pending::{PendingRequest, Step};
#[cfg(feature = "prover")]
use super::prover::Prover;
use super::rpc::{set_checkpoint, RpcCtx, VERIFY_FLAG_NO_LOCAL_FALLBACK};
use super::verifier::Verifier;
use crate::storage::{register_storage, FileStorage, MemoryStorage, Storage};
use crate::types::{
    default_beacon_apis, default_checkpointz, default_eth_rpcs, default_provers, ColibriError,
    DataRequest, Encoding, HttpMethod, PrivacyMode, ProverMode, RequestType, RevertError, RpcError,
    MAINNET,
};

/// Configuration for a [`Colibri`] client -- endpoint lists, prover
/// flags and freshness policy. Construct via [`Colibri::builder`].
#[derive(Clone)]
#[allow(missing_docs)]
pub struct ColibriConfig {
    pub chain_id: u64,
    pub provers: Vec<String>,
    pub eth_rpcs: Vec<String>,
    /// Execution RPCs for the L1 of an L2. Empty uses the built-in defaults.
    pub l1_eth_rpcs: Vec<String>,
    pub beacon_apis: Vec<String>,
    pub checkpointz: Vec<String>,
    pub oblivious_nodes: Vec<String>,
    pub trusted_checkpoint: Option<String>,
    pub include_code: bool,
    pub use_accesslist: bool,
    pub zk_proof: bool,
    pub privacy_mode: PrivacyMode,
    pub prover_mode: Option<ProverMode>,
    pub checkpoint_witness_keys: Option<String>,
    pub skip_wsp_check: bool,
    /// If true, the client skips the automatic Beacon-API
    /// `/eth/v1/config/fork_schedule` refresh that overlays the built-in
    /// `fork_epochs` table (`VERIFY_FLAG_SKIP_FORK_SCHEDULE`, bit `1 << 13`).
    /// Intended for recorded-fixture tests whose mock data does not include a
    /// fork-schedule response. Production clients should leave this off so
    /// new fork activation epochs are picked up from the Beacon node even when
    /// the local release is not up to date.
    pub skip_fork_schedule: bool,
    /// Never replace a failed remote proof by a local one
    /// (`VERIFY_FLAG_NO_LOCAL_FALLBACK`, bit `1 << 14`). With it, a request
    /// whose remote prover fails ends with an error instead of being
    /// proven locally from the configured RPC and Beacon endpoints, which
    /// would widen who receives the request. Without the `prover` feature
    /// this is always the case, whatever the value here.
    pub no_local_fallback: bool,
    pub logs_completeness: bool,
    /// Upper bound (in seconds) on the age of a `"latest"`-anchored
    /// proof accepted by the verifier. `0` disables the check.
    pub max_latest_age_seconds: u64,
    /// Overall HTTP request timeout.
    pub request_timeout: Duration,
}

impl ColibriConfig {
    /// Fresh configuration with default endpoints for `chain_id`.
    pub fn new(chain_id: u64) -> Self {
        Self {
            chain_id,
            provers: default_provers(chain_id),
            eth_rpcs: default_eth_rpcs(chain_id),
            l1_eth_rpcs: Vec::new(),
            beacon_apis: default_beacon_apis(chain_id),
            checkpointz: default_checkpointz(chain_id),
            oblivious_nodes: Vec::new(),
            trusted_checkpoint: None,
            include_code: false,
            use_accesslist: true,
            zk_proof: false,
            privacy_mode: PrivacyMode::None,
            prover_mode: None,
            checkpoint_witness_keys: None,
            skip_wsp_check: false,
            skip_fork_schedule: false,
            no_local_fallback: false,
            logs_completeness: false,
            max_latest_age_seconds: 60,
            request_timeout: Duration::from_secs(30),
        }
    }

    /// Compute the prover flag bitset from user-facing options. Kept in
    /// sync with `Colibri._get_verify_flags`/`Colibri._get_prover_flags`
    /// in the Python binding.
    fn prover_flags(&self) -> u32 {
        let mut flags: u32 = 0;
        if self.include_code {
            flags |= 1;
        }
        if !self.use_accesslist {
            flags |= 1 << 6;
        }
        if self.zk_proof {
            flags |= 1 << 7;
        }
        if self.logs_completeness {
            flags |= 1 << 12;
        }
        flags
    }

    fn verify_flags(&self) -> u32 {
        let pap = self.privacy_mode == PrivacyMode::Basic || !self.oblivious_nodes.is_empty();
        let mut flags: u32 = 0;
        if pap {
            flags |= 2;
        }
        if !self.oblivious_nodes.is_empty() {
            flags |= 1 << 6;
        }
        if self.skip_wsp_check {
            flags |= 1 << 7;
        }
        if self.logs_completeness {
            flags |= 1 << 9;
        }
        if self.zk_proof {
            flags |= 1 << 12;
        }
        if self.skip_fork_schedule {
            flags |= 1 << 13;
        }
        if self.no_local_fallback {
            flags |= VERIFY_FLAG_NO_LOCAL_FALLBACK;
        }
        flags
    }

    fn min_latest_block_ts(&self) -> u64 {
        if self.max_latest_age_seconds == 0 {
            return 0;
        }
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);
        now.saturating_sub(self.max_latest_age_seconds)
    }
}

/// Trait for injecting a custom request handler (used by the testing
/// module to serve fixtures from disk). Implementors return the
/// response payload as bytes -- errors are turned into
/// `c4_req_set_error` calls.
#[async_trait]
pub trait RequestHandler: Send + Sync {
    /// Serve the given request. Returning `Err` answers the request with
    /// the error ([`PendingRequest::set_error`]).
    async fn handle(&self, request: &DataRequest) -> Result<Vec<u8>, ColibriError>;
}

/// Fluent builder for [`Colibri`].
pub struct ColibriBuilder {
    config: ColibriConfig,
    storage: Option<Box<dyn Storage>>,
    request_handler: Option<Arc<dyn RequestHandler>>,
    http_client: Option<HttpClient>,
}

impl ColibriBuilder {
    fn new(chain_id: u64) -> Self {
        Self {
            config: ColibriConfig::new(chain_id),
            storage: None,
            request_handler: None,
            http_client: None,
        }
    }

    /// Colibri prover endpoints (used for `prover` requests + remote
    /// / hybrid proof modes).
    pub fn provers(mut self, urls: impl IntoIterator<Item = impl Into<String>>) -> Self {
        self.config.provers = urls.into_iter().map(Into::into).collect();
        self
    }
    /// Execution-layer JSON-RPC endpoints.
    pub fn eth_rpcs(mut self, urls: impl IntoIterator<Item = impl Into<String>>) -> Self {
        self.config.eth_rpcs = urls.into_iter().map(Into::into).collect();
        self
    }
    /// Execution RPCs for the L1 of an L2. Empty keeps the built-in defaults.
    pub fn l1_eth_rpcs(mut self, urls: impl IntoIterator<Item = impl Into<String>>) -> Self {
        self.config.l1_eth_rpcs = urls.into_iter().map(Into::into).collect();
        self
    }
    /// Beacon-chain REST endpoints.
    pub fn beacon_apis(mut self, urls: impl IntoIterator<Item = impl Into<String>>) -> Self {
        self.config.beacon_apis = urls.into_iter().map(Into::into).collect();
        self
    }
    /// Beacon checkpoint sync endpoints.
    pub fn checkpointz(mut self, urls: impl IntoIterator<Item = impl Into<String>>) -> Self {
        self.config.checkpointz = urls.into_iter().map(Into::into).collect();
        self
    }
    /// Oblivious-node endpoints for privacy-preserving
    /// `eth_getProof` (PAP).
    pub fn oblivious_nodes(mut self, urls: impl IntoIterator<Item = impl Into<String>>) -> Self {
        self.config.oblivious_nodes = urls.into_iter().map(Into::into).collect();
        self
    }
    /// Set the trusted checkpoint (66-char `0x`-prefixed hex).
    pub fn trusted_checkpoint(mut self, checkpoint: impl Into<String>) -> Self {
        self.config.trusted_checkpoint = Some(checkpoint.into());
        self
    }
    /// Include contract code in state proofs (prover flag 1).
    pub fn include_code(mut self, include: bool) -> Self {
        self.config.include_code = include;
        self
    }
    /// Use `eth_createAccessList` for `eth_call` proofs (default). Set
    /// to `false` to fall back to `debug_traceCall`.
    pub fn use_accesslist(mut self, use_accesslist: bool) -> Self {
        self.config.use_accesslist = use_accesslist;
        self
    }
    /// Request ZK-based sync proofs from a remote prover.
    pub fn zk_proof(mut self, zk: bool) -> Self {
        self.config.zk_proof = zk;
        self
    }
    /// Enable PAP (Pragmatic Adaptive Privacy) mode.
    pub fn privacy_mode(mut self, mode: PrivacyMode) -> Self {
        self.config.privacy_mode = mode;
        self
    }
    /// Force a specific [`ProverMode`]. When unset, the mode is
    /// derived from whether any prover URLs are configured.
    pub fn prover_mode(mut self, mode: ProverMode) -> Self {
        self.config.prover_mode = Some(mode);
        self
    }
    /// Witness signer keys (hex, `0x`-prefixed) for accepting
    /// alternative trust anchors.
    pub fn checkpoint_witness_keys(mut self, keys: impl Into<String>) -> Self {
        self.config.checkpoint_witness_keys = Some(keys.into());
        self
    }
    /// Skip the Weak Subjectivity Period check. SECURITY: only safe
    /// with an alternative trust anchor (witness signatures /
    /// hard-coded checkpoint).
    pub fn skip_wsp_check(mut self, skip: bool) -> Self {
        self.config.skip_wsp_check = skip;
        self
    }
    /// Skip the automatic Beacon-API `/eth/v1/config/fork_schedule`
    /// refresh. Intended for recorded-fixture tests whose mock data
    /// does not include a fork-schedule response. Production clients
    /// should leave this off so new fork activation epochs are picked
    /// up from the Beacon node even when the local release is not up
    /// to date.
    pub fn skip_fork_schedule(mut self, skip: bool) -> Self {
        self.config.skip_fork_schedule = skip;
        self
    }
    /// Never replace a failed remote proof by a local one: the request
    /// then ends with an error instead of being proven locally from the
    /// configured RPC and Beacon endpoints. Always so without the `prover`
    /// feature.
    pub fn no_local_fallback(mut self, no_fallback: bool) -> Self {
        self.config.no_local_fallback = no_fallback;
        self
    }
    /// Enable log-completeness proofs for `eth_getLogs`.
    pub fn logs_completeness(mut self, enable: bool) -> Self {
        self.config.logs_completeness = enable;
        self
    }
    /// Maximum age (in seconds) accepted for a `"latest"`-anchored
    /// proof. `0` disables the freshness check.
    pub fn max_latest_age_seconds(mut self, seconds: u64) -> Self {
        self.config.max_latest_age_seconds = seconds;
        self
    }
    /// Overall HTTP request timeout applied to the default reqwest
    /// client (ignored when a custom [`http_client`] is provided).
    ///
    /// [`http_client`]: ColibriBuilder::http_client
    pub fn request_timeout(mut self, timeout: Duration) -> Self {
        self.config.request_timeout = timeout;
        self
    }
    /// Provide a custom storage backend. Registered globally on
    /// [`build`](ColibriBuilder::build) -- the C core only supports
    /// one storage plugin.
    pub fn storage(mut self, storage: impl Storage + 'static) -> Self {
        self.storage = Some(Box::new(storage));
        self
    }
    /// Inject a mock request handler (used by
    /// `bindings/rust/src/testing.rs`).
    pub fn request_handler(mut self, handler: Arc<dyn RequestHandler>) -> Self {
        self.request_handler = Some(handler);
        self
    }
    /// Provide a pre-configured `reqwest` client (e.g. with custom TLS,
    /// proxies, or connection pooling). When omitted, a plain client
    /// with the configured `request_timeout` is used.
    pub fn http_client(mut self, client: HttpClient) -> Self {
        self.http_client = Some(client);
        self
    }

    /// Consume the builder and return the [`Colibri`].
    pub fn build(self) -> Colibri {
        let http = self.http_client.unwrap_or_else(|| {
            HttpClient::builder()
                .timeout(self.config.request_timeout)
                .build()
                .unwrap_or_else(|_| HttpClient::new())
        });

        let storage: Box<dyn Storage> = match self.storage {
            Some(s) => s,
            None => match FileStorage::new(None) {
                Ok(fs) => Box::new(fs),
                Err(_) => Box::new(MemoryStorage::new()),
            },
        };
        register_boxed_storage(storage);

        Colibri {
            config: self.config,
            http,
            request_handler: self.request_handler,
        }
    }
}

fn register_boxed_storage(storage: Box<dyn Storage>) {
    struct BoxedWrapper(Box<dyn Storage>);
    impl Storage for BoxedWrapper {
        fn get(&self, key: &str) -> Option<Vec<u8>> {
            self.0.get(key)
        }
        fn set(&self, key: &str, value: &[u8]) {
            self.0.set(key, value);
        }
        fn delete(&self, key: &str) {
            self.0.delete(key);
        }
    }
    register_storage(BoxedWrapper(storage));
}

/// High-level Colibri client. Cheap to `clone` once constructed
/// (backed by an `Arc<HttpClient>`).
#[derive(Clone)]
pub struct Colibri {
    config: ColibriConfig,
    http: HttpClient,
    request_handler: Option<Arc<dyn RequestHandler>>,
}

impl Colibri {
    /// Start a builder configured with default endpoints for
    /// `chain_id`. See [`ColibriBuilder`].
    pub fn builder(chain_id: u64) -> ColibriBuilder {
        ColibriBuilder::new(chain_id)
    }

    /// Convenience: default mainnet client.
    pub fn mainnet() -> Self {
        Self::builder(MAINNET).build()
    }

    /// Access the underlying configuration.
    pub fn config(&self) -> &ColibriConfig {
        &self.config
    }

    // ------------------------------------------------------------------
    // High-level API: rpc / create_proof / verify_proof.
    // ------------------------------------------------------------------

    /// Execute an RPC call through the unified state machine (the
    /// recommended entry point). Depending on
    /// [`ColibriConfig::prover_mode`] this runs proof generation and
    /// verification locally, remotely, or in a hybrid mode.
    ///
    /// Returns the verified result as raw JSON. Reverts produce
    /// [`ColibriError::Revert`].
    pub async fn rpc(&self, method: &str, params: &JsonValue) -> Result<JsonValue, ColibriError> {
        let params_json = serde_json::to_string(params)?;
        let resolved_mode = self
            .config
            .prover_mode
            .unwrap_or(if self.config.provers.is_empty() {
                ProverMode::Local
            } else {
                ProverMode::Remote
            });

        let mut ctx = RpcCtx::new(
            method,
            &params_json,
            self.config.chain_id,
            self.config.prover_flags(),
            self.config.verify_flags(),
            resolved_mode,
        )?;

        if resolved_mode == ProverMode::Proxy {
            ctx.set_proxy_urls(
                &self.config.eth_rpcs.join(","),
                &self.config.beacon_apis.join(","),
            )?;
        }
        if let Some(cp) = self.config.trusted_checkpoint.as_deref() {
            set_checkpoint(self.config.chain_id, cp)?;
        }
        if let Some(keys) = self.config.checkpoint_witness_keys.as_deref() {
            ctx.set_witness_keys(keys)?;
        }
        ctx.set_min_latest_block_ts(self.config.min_latest_block_ts());

        loop {
            match ctx.execute()? {
                Step::Pending { requests } => {
                    self.handle_requests(requests, true).await;
                }
                Step::Success { result } => return Ok(result.unwrap_or(JsonValue::Null)),
                Step::Revert { data } => return Err(RevertError { data }.into()),
                Step::Error { message } => {
                    return Err(RpcError::new(message).into());
                }
            }
        }
    }

    /// Generate a proof for `method(params)` and return the raw proof
    /// bytes. Skips verification -- use [`verify_proof`](Self::verify_proof) afterwards.
    /// Needs the `prover` feature.
    #[cfg(feature = "prover")]
    pub async fn create_proof(
        &self,
        method: &str,
        params: &JsonValue,
    ) -> Result<Vec<u8>, ColibriError> {
        let params_json = serde_json::to_string(params)?;
        let mut prover = Prover::new(
            method,
            &params_json,
            self.config.chain_id,
            self.config.prover_flags(),
        )?;

        loop {
            // The step borrows `prover`; it ends with this statement, so the
            // proof can be read afterwards.
            let done = match prover.execute()? {
                Step::Pending { requests } => {
                    self.handle_requests(requests, false).await;
                    false
                }
                Step::Success { .. } => true,
                Step::Revert { data } => return Err(RevertError { data }.into()),
                Step::Error { message } => {
                    return Err(crate::types::ProofError::Generation(message).into());
                }
            };
            if done {
                return prover.get_proof();
            }
        }
    }

    /// Verify a previously generated proof and return the verified
    /// result. Reverts produce [`ColibriError::Revert`].
    pub async fn verify_proof(
        &self,
        proof: &[u8],
        method: &str,
        params: &JsonValue,
    ) -> Result<JsonValue, ColibriError> {
        let params_json = serde_json::to_string(params)?;
        let mut verifier = Verifier::new(
            proof,
            method,
            &params_json,
            self.config.chain_id,
            self.config.trusted_checkpoint.as_deref(),
            self.config.verify_flags(),
        )?;
        verifier.set_min_latest_block_ts(self.config.min_latest_block_ts());

        loop {
            match verifier.execute()? {
                Step::Pending { requests } => {
                    self.handle_requests(requests, true).await;
                }
                Step::Success { result } => return Ok(result.unwrap_or(JsonValue::Null)),
                Step::Revert { data } => return Err(RevertError { data }.into()),
                Step::Error { message } => {
                    return Err(crate::types::VerificationError::Failed(message).into());
                }
            }
        }
    }

    // ------------------------------------------------------------------
    // Request handling.
    // ------------------------------------------------------------------

    async fn handle_requests(&self, requests: Vec<PendingRequest<'_>>, use_prover_fallback: bool) {
        let futs = requests
            .into_iter()
            .map(|req| self.handle_single_request(req, use_prover_fallback));
        // Every request is answered inside its future, with a response
        // or an error.
        join_all(futs).await;
    }

    async fn handle_single_request(&self, req: PendingRequest<'_>, use_prover_fallback: bool) {
        // Respect the delay hint used by e.g. oblivious-node retries.
        if req.delay > 0 {
            tokio::time::sleep(Duration::from_millis(req.delay as u64)).await;
        }

        // Injected mock handler wins -- used by the testing module.
        if let Some(handler) = self.request_handler.as_ref() {
            match handler.handle(&req).await {
                Ok(bytes) => req.set_response(&bytes, 0),
                Err(err) => req.set_error(&err.to_string(), 0),
            }
            return;
        }

        let servers = self.pick_servers(&req, use_prover_fallback);
        if servers.is_empty() {
            let message = if req.request_type == RequestType::EthRpc {
                format!("no RPC configured for chain_id {}", req.chain_id)
            } else {
                format!("no servers configured for {:?}", req.request_type)
            };
            req.set_error(&message, 0);
            return;
        }

        match self.execute_http(&req, &servers).await {
            Ok((bytes, node_index)) => req.set_response(&bytes, node_index),
            Err(err) => req.set_error(&err.to_string(), 0),
        }
    }

    /// RPC list for one ETH-RPC request.
    ///
    /// The configured chain keeps `eth_rpcs`. A request for the L1 of a
    /// different chain uses `l1_eth_rpcs`, or the built-in defaults for the
    /// chain id returned by the C library. Any other chain, and chain id 0,
    /// yields an empty list so the caller reports the missing configuration.
    fn eth_rpc_servers(&self, req: &DataRequest) -> Vec<String> {
        let want = req.chain_id;
        if want == 0 {
            return Vec::new();
        }
        if want == self.config.chain_id {
            if is_get_proof(req) && !self.config.oblivious_nodes.is_empty() {
                return self.config.oblivious_nodes.clone();
            }
            return self.config.eth_rpcs.clone();
        }
        let l1 = unsafe { crate::ffi::c4_get_l1_chain_id_for_l2(self.config.chain_id) };
        if want == l1 {
            if !self.config.l1_eth_rpcs.is_empty() {
                return self.config.l1_eth_rpcs.clone();
            }
            let defaults = default_eth_rpcs(l1);
            if !defaults.is_empty() {
                return defaults;
            }
        }
        Vec::new()
    }

    fn pick_servers(&self, req: &DataRequest, use_prover_fallback: bool) -> Vec<String> {
        match req.request_type {
            RequestType::Checkpointz => {
                let mut v = self.config.checkpointz.clone();
                v.extend(self.config.beacon_apis.iter().cloned());
                v
            }
            RequestType::Prover => self.config.provers.clone(),
            RequestType::BeaconApi => {
                if use_prover_fallback && !self.config.provers.is_empty() {
                    self.config.provers.clone()
                } else {
                    self.config.beacon_apis.clone()
                }
            }
            RequestType::EthRpc => self.eth_rpc_servers(req),
            // `intern`, `cache`, `rest_api` -- fall back to the generic
            // eth_rpc list; the C core does not normally emit these to
            // the host.
            _ => self.config.eth_rpcs.clone(),
        }
    }

    async fn execute_http(
        &self,
        req: &DataRequest,
        servers: &[String],
    ) -> Result<(Vec<u8>, u16), ColibriError> {
        let mut last_error: Option<ColibriError> = None;

        // The C core caps the node list at C4_MAX_NODES (currently 16)
        // and the exclude_mask is a `u32`. We cap our iteration at 32
        // so `1u32 << i` never overflows -- Rust `<<` on out-of-range
        // shifts panics in debug and yields `0` in release, silently
        // dropping the exclusion.
        for (i, server) in servers.iter().enumerate().take(32) {
            if req.exclude_mask & (1u32 << i) != 0 {
                continue;
            }
            let url = if req.url.is_empty() {
                server.trim_end_matches('/').to_string()
            } else {
                format!(
                    "{}/{}",
                    server.trim_end_matches('/'),
                    req.url.trim_start_matches('/')
                )
            };

            let mut builder = match req.method {
                HttpMethod::Get => self.http.get(&url),
                HttpMethod::Post => self.http.post(&url),
                HttpMethod::Put => self.http.put(&url),
                HttpMethod::Delete => self.http.delete(&url),
            };

            builder = builder.header(
                reqwest::header::ACCEPT,
                match req.encoding {
                    Encoding::Json => "application/json",
                    Encoding::Ssz => "application/octet-stream",
                },
            );
            if req.ttl > 0 {
                builder = builder.header(
                    reqwest::header::CACHE_CONTROL,
                    format!("max-age={}", req.ttl),
                );
            }
            if req.request_type == RequestType::Prover {
                // Hint to the prover that the caller supports the
                // current wire format.
                builder =
                    builder.header("Colibri-Version", get_current_version_number().to_string());
            }

            if let Some(payload) = req.payload.as_ref() {
                builder = builder
                    .header(reqwest::header::CONTENT_TYPE, "application/json")
                    .json(payload);
            }

            match builder.send().await {
                Ok(resp) => {
                    let status = resp.status();
                    match resp.bytes().await {
                        Ok(bytes) if status.is_success() => {
                            return Ok((bytes.to_vec(), i as u16));
                        }
                        Ok(bytes) => {
                            last_error = Some(
                                crate::types::HttpError::full(
                                    String::from_utf8_lossy(&bytes).into_owned(),
                                    status.as_u16(),
                                    &url,
                                )
                                .into(),
                            );
                        }
                        Err(e) => last_error = Some(e.into()),
                    }
                }
                Err(e) => last_error = Some(e.into()),
            }
        }

        Err(last_error.unwrap_or_else(|| crate::types::HttpError::new("all servers failed").into()))
    }
}

fn is_get_proof(req: &DataRequest) -> bool {
    matches!(
        req.payload.as_ref().and_then(|p| p.get("method")),
        Some(JsonValue::String(m)) if m == "eth_getProof"
    )
}

#[cfg(test)]
mod tests {
    use super::*;

    fn assert_send<T: Send>(_: &T) {}

    // `Colibri`'s futures hold pending requests across awaits; they must
    // stay `Send` so callers can spawn them on a multi-threaded runtime.
    #[test]
    fn client_futures_are_send() {
        // Built by hand: `ColibriBuilder::build` registers a global storage.
        let client = Colibri {
            config: ColibriConfig::new(MAINNET),
            http: HttpClient::new(),
            request_handler: None,
        };
        let params = JsonValue::Array(Vec::new());
        assert_send(&client.rpc("eth_blockNumber", &params));
        #[cfg(feature = "prover")]
        assert_send(&client.create_proof("eth_blockNumber", &params));
        assert_send(&client.verify_proof(&[], "eth_blockNumber", &params));
    }
}
