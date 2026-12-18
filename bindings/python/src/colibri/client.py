"""
Main Colibri client implementation
"""

import asyncio
import json
import logging
import re
import time
from typing import Any, Dict, List, Optional, Union
from urllib.parse import unquote, unquote_plus, urlsplit, urlunsplit

import aiohttp

from .default_chains import (
    default_beacon_apis,
    default_checkpointz,
    default_eth_rpcs,
    default_provers,
)
from .storage import ColibriStorage, DefaultStorage
from .types import (
    ColibriError,
    DataRequest,
    HTTPError,
    MethodType,
    PrivacyMode,
    ProofError,
    ProverMode,
    RevertError,
    RPCError,
    VerificationError,
)

# Import the native module (will be built with pybind11)
# Use lazy import to avoid circular import issues
_native = None

def _get_native():
    """Lazy import of native module to avoid circular imports"""
    global _native
    if _native is None:
        try:
            from . import _native as native_module
            _native = native_module
        except ImportError:
            # Fallback for development/testing without compiled module
            _native = False  # Mark as attempted but failed
    return _native if _native is not False else None


# Path segments shorter than this are public route suffixes on the built-in
# endpoints (`execution`, `consensus` are 9 characters), not API keys.
_MIN_PATH_SECRET_LEN = 10
# Query values and passwords shorter than this collide with ordinary words.
_MIN_TOKEN_LEN = 8

logger = logging.getLogger(__name__)

# yarl rewrites `%2f` as `%2F`. Both spellings have to match.
_PERCENT_HEX = re.compile(r"%[0-9A-Fa-f]{2}")


def _log_endpoint(url: str) -> str:
    """Return ``scheme://host[:port]`` safe to write to logs.

    Userinfo, path, query, and fragment are omitted. Hosted RPC providers put
    the API key in one of those (``https://host/<key>`` or ``?apikey=``).
    """
    try:
        parts = urlsplit(url)
        hostname = parts.hostname
        port = parts.port
    except ValueError:
        return "<invalid-url>"
    if not parts.scheme or not hostname:
        return "<invalid-url>"
    host = f"[{hostname}]" if ":" in hostname else hostname
    netloc = host if port is None else f"{host}:{port}"
    return urlunsplit((parts.scheme, netloc, "", "", ""))


def _escape_case_variants(value: str) -> List[str]:
    """Return ``value`` with percent-hex in both cases (``%2f`` and ``%2F``)."""
    if not value:
        return []
    found = [value]
    if "%" not in value:
        return found
    upper = _PERCENT_HEX.sub(lambda match: match.group(0).upper(), value)
    lower = _PERCENT_HEX.sub(lambda match: match.group(0).lower(), value)
    for item in (upper, lower):
        if item not in found:
            found.append(item)
    return found


def _url_variants(url: str) -> List[str]:
    """Spellings aiohttp may emit for the same URL.

    Covers a trailing slash and yarl's uppercase percent-hex (``%2f`` → ``%2F``).
    """
    if not url:
        return []
    stripped = url.rstrip("/")
    found: List[str] = []
    candidates = [url, stripped]
    if stripped:
        candidates.append(stripped + "/")
    for variant in candidates:
        for form in _escape_case_variants(variant):
            if form not in found:
                found.append(form)
    found.sort(key=len, reverse=True)
    return found


def _replace_token(
    text: str,
    token: str,
    endpoint: str,
    min_len: int,
    plus: bool = False,
) -> str:
    """Replace a credential embedded in ``text``.

    Tokens shorter than ``min_len`` are left in place. A token that appears in
    the logged host (compared case-insensitively) is also left in place, so a
    host label is not blanked when it differs only by case. Percent-escapes
    are matched in both hex cases, because yarl uppercases them.
    """
    if not token or not text:
        return text
    forms: List[str] = []

    def add(value: str) -> None:
        for variant in _escape_case_variants(value):
            if variant not in forms:
                forms.append(variant)

    add(token)
    decoded = unquote(token)
    if decoded != token:
        add(decoded)
    if plus:
        decoded_plus = unquote_plus(token)
        if decoded_plus != token and decoded_plus != decoded:
            add(decoded_plus)
    forms.sort(key=len, reverse=True)
    endpoint_cf = endpoint.casefold()
    for candidate in forms:
        if len(candidate) < min_len:
            continue
        if candidate.casefold() in endpoint_cf:
            continue
        text = text.replace(candidate, "***")
    return text


def _scrub_url_secrets(text: str, url: str) -> str:
    """Remove credential-bearing pieces of a configured server URL from ``text``.

    Scheme and host are kept. Only the server URL is scrubbed this way: a
    beacon or RPC request path may contain block hashes that are not secrets.
    """
    if not text or not url:
        return text
    endpoint = _log_endpoint(url)
    for variant in _url_variants(url):
        text = text.replace(variant, endpoint)
    try:
        parts = urlsplit(url)
        # hostname and port raise ValueError for malformed IPv6 or ports.
        _ = (parts.hostname, parts.port)
    except ValueError:
        return text

    if "@" in parts.netloc:
        userinfo = parts.netloc.rsplit("@", 1)[0]
        if userinfo:
            for form in _escape_case_variants(userinfo):
                text = text.replace(form + "@", "***@")
            decoded_userinfo = unquote(userinfo)
            if decoded_userinfo != userinfo:
                for form in _escape_case_variants(decoded_userinfo):
                    text = text.replace(form + "@", "***@")
            # The API key may be the username (`https://<key>@host`) or the password.
            text = _replace_token(
                text, userinfo.split(":", 1)[0], endpoint, _MIN_TOKEN_LEN
            )
            if ":" in userinfo:
                text = _replace_token(
                    text, userinfo.split(":", 1)[1], endpoint, _MIN_TOKEN_LEN
                )
            # `https://***@host/path` still names the host; drop the marker.
            text = text.replace("***@", "")

    if parts.path and parts.path not in ("", "/"):
        for segment in parts.path.split("/"):
            text = _replace_token(text, segment, endpoint, _MIN_PATH_SECRET_LEN)

    if parts.query:
        for form in _escape_case_variants(parts.query):
            text = text.replace("?" + form, "")
        decoded_query = unquote_plus(parts.query)
        if decoded_query != parts.query:
            text = text.replace("?" + decoded_query, "")
        if "=" not in parts.query:
            text = _replace_token(
                text, parts.query, endpoint, _MIN_TOKEN_LEN, plus=True
            )
        for pair in parts.query.split("&"):
            if not pair or "=" not in pair:
                continue
            value = pair.split("=", 1)[1]
            if (
                len(value) < _MIN_TOKEN_LEN
                and len(unquote(value)) < _MIN_TOKEN_LEN
                and len(unquote_plus(value)) < _MIN_TOKEN_LEN
            ):
                continue
            for form in _escape_case_variants(pair):
                text = text.replace(form, "***")
            text = _replace_token(text, value, endpoint, _MIN_TOKEN_LEN, plus=True)

    if parts.fragment and len(unquote(parts.fragment)) >= _MIN_PATH_SECRET_LEN:
        text = text.replace("#" + parts.fragment, "")
        text = _replace_token(text, parts.fragment, endpoint, _MIN_PATH_SECRET_LEN)
    return text


def _scrub_for_log(text: str, server: str, requested_url: str) -> str:
    """Scrub a failure message down to the server scheme and host.

    ``server`` is the configured endpoint (where the API key lives).
    ``requested_url`` is the URL passed to aiohttp; connection timeouts embed
    that exact string. Its path is not treated as a secret, so a block hash in
    the request path stays available in the response body.
    """
    if not text:
        return text
    endpoint = _log_endpoint(requested_url or server)
    for variant in _url_variants(requested_url):
        text = text.replace(variant, endpoint)
    return _scrub_url_secrets(text, server)


def _log_http_failure(
    server: str,
    requested_url: str,
    status: int,
    body: str,
    rpc: bool = False,
) -> None:
    """Log a non-200 response without credentials embedded in the URL."""
    kind = "RPC HTTP" if rpc else "HTTP"
    logger.warning(
        "%s %s from %s: %s",
        kind,
        status,
        _log_endpoint(requested_url),
        _scrub_for_log(body, server, requested_url),
    )


def _log_request_exception(
    server: str,
    requested_url: str,
    exc: Exception,
    rpc: bool = False,
) -> None:
    """Log a transport failure without credentials embedded in the URL.

    aiohttp's ``ConnectionTimeoutError`` includes the full request URL, so the
    exception text is scrubbed before it is formatted.
    """
    detail = _scrub_for_log(str(exc), server, requested_url) or type(exc).__name__
    label = "RPC request failed" if rpc else "Request failed"
    logger.warning("%s for %s: %s", label, _log_endpoint(requested_url), detail)


class Colibri:
    """
    Main Colibri client for stateless Ethereum proof generation and verification
    """

    def __init__(
        self,
        chain_id: int = 1,
        provers: List[str] = None,
        eth_rpcs: List[str] = None,
        l1_eth_rpcs: Optional[List[str]] = None,
        beacon_apis: List[str] = None,
        checkpointz: List[str] = None,
        oblivious_nodes: Optional[List[str]] = None,
        trusted_checkpoint: Optional[str] = None,
        include_code: bool = False,
        use_accesslist: bool = True,
        zk_proof: bool = False,
        privacy_mode: Optional[PrivacyMode] = None,
        prover_mode: Optional['ProverMode'] = None,
        checkpoint_witness_keys: Optional[str] = None,
        skip_wsp_check: bool = False,
        skip_fork_schedule: bool = False,
        logs_completeness: bool = False,
        max_latest_age_seconds: int = 60,
        storage: Optional[ColibriStorage] = None,
        request_handler: Optional[Any] = None,  # For testing
    ):
        """
        Initialize Colibri client
        
        Args:
            chain_id: Blockchain chain ID (default: 1 for Ethereum Mainnet)
            provers: List of prover server URLs
            eth_rpcs: List of Ethereum RPC URLs
            l1_eth_rpcs: Optional execution RPCs for the L1 of an L2. None or empty
                uses the built-in defaults for that L1.
            beacon_apis: List of beacon chain API URLs
            checkpointz: List of checkpointz server URLs
            oblivious_nodes: TEE RPC endpoints for eth_getProof (privacy-preserving storage reads)
            trusted_checkpoint: Optional trusted checkpoint as hex string (0x-prefixed, 66 chars)
            include_code: Whether to include code in proofs
            use_accesslist: Whether to use eth_createAccessList (default True). Set False
                to opt into the legacy debug_traceCall path (C4_PROVER_FLAG_USE_DEBUG_TRACE).
            zk_proof: Whether to request ZK sync proofs from remote provers.
                Also sets VERIFY_FLAG_ACCEPT_ZK_PROOF (bit 1<<12) so the verifier accepts ZKSyncData.
            privacy_mode: PAP mode (PrivacyMode.NONE or PrivacyMode.BASIC). Default NONE.
            checkpoint_witness_keys: Optional hex-encoded witness signer keys (0x-prefixed)
            skip_wsp_check: If True, set VERIFY_FLAG_SKIP_WSP_CHECK (bit 1<<7) and skip the
                Weak Subjectivity Period check. SECURITY: only safe with an alternative trust
                anchor (witness signatures, hard-coded checkpoint, signed package); disabling
                raises the risk of long-range attacks across periods older than the WSP.
                Default: False.
            skip_fork_schedule: If True, set VERIFY_FLAG_SKIP_FORK_SCHEDULE (bit 1<<13) and skip
                the automatic Beacon-API ``/eth/v1/config/fork_schedule`` refresh that overlays the
                built-in ``fork_epochs`` table. Intended for recorded-fixture tests whose mock
                data does not include a fork-schedule response. Production clients should leave
                this off so new fork activation epochs are picked up even when the local release
                is not up to date. Default: False.
            logs_completeness: If True, eth_getLogs produces and requires a completeness proof
                over the requested block range (prover flag 1<<12, verify flag 1<<9), guaranteeing
                that no matching log was omitted. Default: False.
            max_latest_age_seconds: Maximum age (in seconds) accepted for a proof whose
                request uses the ``"latest"`` block tag. The verifier rejects proofs whose
                ``block.timestamp`` is older than ``time.time() - max_latest_age_seconds``
                with ``"proof for latest too old"``. ``now`` is the verifier's clock
                (``colibri.set_fixed_time``, else ``time.time()``), read once when the
                request starts. Set to ``0`` to disable the check
                (e.g. when working with proof formats that lack a block context). Currently
                active for ``eth_call``, ``eth_estimateGas``, and
                ``colibri_simulateTransaction``. Default: 60 (~5 Ethereum slots).
            storage: Storage implementation (defaults to DefaultStorage)
            request_handler: Optional request handler for testing
        """
        self.chain_id = chain_id
        # Fix Python falsy-array bug: [] or default returns default!
        self.provers = provers if provers is not None else self._get_default_provers(chain_id)
        self.eth_rpcs = eth_rpcs if eth_rpcs is not None else self._get_default_eth_rpcs(chain_id)
        self.l1_eth_rpcs = list(l1_eth_rpcs) if l1_eth_rpcs else None
        self.beacon_apis = beacon_apis if beacon_apis is not None else self._get_default_beacon_apis(chain_id)
        self.checkpointz = checkpointz if checkpointz is not None else self._get_default_checkpointz(chain_id)
        self.oblivious_nodes = oblivious_nodes if oblivious_nodes is not None else []
        self.trusted_checkpoint = trusted_checkpoint
        self.include_code = include_code
        self.use_accesslist = use_accesslist
        self.zk_proof = zk_proof
        self.privacy_mode = privacy_mode if privacy_mode is not None else PrivacyMode.NONE
        self.prover_mode = prover_mode
        self.checkpoint_witness_keys = checkpoint_witness_keys
        self.skip_wsp_check = skip_wsp_check
        self.skip_fork_schedule = skip_fork_schedule
        self.logs_completeness = logs_completeness
        self.max_latest_age_seconds = max_latest_age_seconds
        self.request_handler = request_handler
        self._light_client_task: Optional[asyncio.Task] = None

        # Initialize storage - registration is global in C
        # The first instance determines the global storage type for C operations
        from . import _register_global_storage
        
        if storage is None:
            storage = DefaultStorage()
            
        # Register storage globally (first call sets it, subsequent calls return the global one)
        global_storage = _register_global_storage(storage)
        
        # For local operations, we use the requested storage
        # For C operations, the global storage is used automatically
        self.storage = storage
        
        # Store reference to global storage for clarity
        self._global_storage = global_storage

    @staticmethod
    def _get_default_provers(chain_id: int) -> List[str]:
        """Get default prover URLs for chain"""
        return default_provers(chain_id)

    @staticmethod
    def _get_default_eth_rpcs(chain_id: int) -> List[str]:
        """Get default Ethereum RPC URLs for chain"""
        return default_eth_rpcs(chain_id)

    @staticmethod
    def _get_default_beacon_apis(chain_id: int) -> List[str]:
        """Get default beacon API URLs for chain"""
        return default_beacon_apis(chain_id)

    @staticmethod
    def _get_default_checkpointz(chain_id: int) -> List[str]:
        """Get default checkpointz URLs for chain"""
        return default_checkpointz(chain_id)

    def _scrub_configured_urls(self, text: str) -> str:
        """Remove API keys embedded in this client's configured endpoint URLs."""
        groups = (
            self.provers,
            self.eth_rpcs,
            self.l1_eth_rpcs,
            self.beacon_apis,
            self.checkpointz,
            self.oblivious_nodes,
        )
        for group in groups:
            if not group:
                continue
            for url in group:
                text = _scrub_url_secrets(text, url)
        return text

    def _l1_chain_id(self) -> int:
        """L1 chain id that settles this client, from the native library."""
        native = _get_native()
        if native is None:
            return 1
        return int(native.get_l1_chain_id_for_l2(int(self.chain_id)))

    def _eth_rpc_servers(self, request: DataRequest) -> List[str]:
        """RPC list for one ETH-RPC request.

        The configured chain keeps ``eth_rpcs``. A request for the L1 of a
        different chain uses ``l1_eth_rpcs``, or the built-in defaults for the
        chain id returned by the native library. Any other chain, and chain id
        0, is an error.
        """
        want = int(request.chain_id or 0)
        if want == 0:
            raise HTTPError("chain_id was not set on the eth_rpc request")
        if want == int(self.chain_id):
            if (
                request.payload
                and request.payload.get("method") == "eth_getProof"
                and self.oblivious_nodes
            ):
                return list(self.oblivious_nodes)
            return list(self.eth_rpcs)
        if want == self._l1_chain_id():
            if self.l1_eth_rpcs:
                return list(self.l1_eth_rpcs)
            defaults = self._get_default_eth_rpcs(want)
            if defaults:
                return list(defaults)
        raise HTTPError(f"no RPC configured for chain_id {want}")

    def _get_verify_flags(self) -> int:
        """Return verify flags for C API (e.g. VERIFY_FLAG_PAP = 2, VERIFY_FLAG_OBLIVIOUS = 64, VERIFY_FLAG_SKIP_WSP_CHECK = 128, VERIFY_FLAG_ACCEPT_ZK_PROOF = 4096)."""
        pap = self.privacy_mode == PrivacyMode.BASIC or bool(self.oblivious_nodes)
        flags = 2 if pap else 0
        if self.oblivious_nodes:
            flags |= 1 << 6
        if self.skip_wsp_check:
            flags |= 1 << 7
        if self.logs_completeness:
            flags |= 1 << 9
        if self.zk_proof:
            flags |= 1 << 12
        if self.skip_fork_schedule:
            flags |= 1 << 13
        return flags

    def _set_latest_bound(self, native, ctx, rpc: bool) -> None:
        """Set the lower bound for block.timestamp accepted on "latest" proofs.

        The bound (``now - max_latest_age_seconds``) is computed by the C core
        from the verifier's clock (``colibri.set_fixed_time``, or the system
        clock) once, when the request starts, so a slow answer is still checked
        against it. A native module without the ``*_set_max_latest_age``
        functions gets the bound from ``_get_min_latest_block_ts``.
        """
        prefix = "rpc" if rpc else "verify"
        max_age = max(0, int(self.max_latest_age_seconds))
        if hasattr(native, f"{prefix}_set_max_latest_age"):
            getattr(native, f"{prefix}_set_max_latest_age")(ctx, max_age)
        elif hasattr(native, f"{prefix}_set_min_latest_block_ts"):
            getattr(native, f"{prefix}_set_min_latest_block_ts")(ctx, self._get_min_latest_block_ts())

    def _get_min_latest_block_ts(self) -> int:
        """Compute the lower bound for block.timestamp accepted on "latest" proofs.

        Returns ``now - max_latest_age_seconds`` in Unix seconds, or ``0`` when
        the host disables the check (``max_latest_age_seconds <= 0``). The
        wallclock is read here in the binding so the C/WASM core stays
        clock-free.
        """
        if self.max_latest_age_seconds <= 0:
            return 0
        now = int(time.time())
        return max(0, now - self.max_latest_age_seconds)

    def get_method_support(self, method: str, params: Optional[List[Any]] = None) -> MethodType:
        """
        Check what type of support a method has.

        In PAP mode the result may depend on cached data for the given params
        (e.g. `eth_call` can become LOCAL when storage values are cached).

        @param method RPC method name
        @param params Optional method parameters (used in PAP mode for cache lookup)
        @return MethodType indicating the support level
        """
        native = _get_native()
        if native and hasattr(native, 'get_method_support'):
            try:
                import json
                params_str = json.dumps(params) if params else ""
                type_int = native.get_method_support(self.chain_id, method, params_str, self._get_verify_flags())
                return MethodType(type_int)
            except (ValueError, TypeError):
                return MethodType.UNDEFINED
        
        # Fallback implementation for testing
        proofable_methods = {
            "eth_getBalance", "eth_getCode", "eth_getStorageAt",
            "eth_getTransactionByHash", "eth_getTransactionReceipt",
            "eth_getBlockByHash", "eth_getBlockByNumber", "eth_getLogs",
            "eth_call", "eth_getProof", "eth_getTransactionCount"
        }
        
        local_methods = {"eth_chainId", "net_version"}
        
        if method in proofable_methods:
            return MethodType.PROOFABLE
        elif method in local_methods:
            return MethodType.LOCAL
        elif method.startswith("eth_"):
            return MethodType.UNPROOFABLE
        else:
            return MethodType.UNDEFINED

    async def create_proof(self, method: str, params: List[Any]) -> bytes:
        """
        Create a proof for the given method and parameters
        
        Args:
            method: RPC method name
            params: Method parameters
            
        Returns:
            Proof data as bytes
            
        Raises:
            ProofError: If proof creation fails
        """
        native = _get_native()
        if not native:
            raise ProofError("Native module not available")

        try:
            # Create prover context
            params_json = json.dumps(params)
            prover_flags = (1 if self.include_code else 0) | ((1 << 6) if not self.use_accesslist else 0) | ((1 << 12) if self.logs_completeness else 0)
            ctx = native.create_prover_ctx(
                method, 
                params_json, 
                self.chain_id, 
                prover_flags
            )
            
            if not ctx:
                raise ProofError(f"Failed to create prover context for {method}")

            try:
                # Execute proof generation with request handling
                while True:
                    status_json = native.prover_execute_json_status(ctx)
                    if not status_json:
                        raise ProofError("Prover execution returned null")
                    
                    status = json.loads(status_json)
                    
                    if status["status"] == "success":
                        return native.prover_get_proof(ctx)
                    elif status["status"] == "error":
                        raise ProofError(status.get("error", "Unknown proof error"))
                    elif status["status"] == "pending":
                        await self._handle_requests(status.get("requests", []))
                    else:
                        raise ProofError(f"Unknown status: {status['status']}")
            
            finally:
                native.free_prover_ctx(ctx)
                
        except json.JSONDecodeError as e:
            raise ProofError(f"Invalid JSON in proof response: {e}") from e
        except Exception as e:
            if isinstance(e, ProofError):
                raise
            raise ProofError(f"Proof creation failed: {e}") from e

    async def verify_proof(
        self, 
        proof: bytes, 
        method: str, 
        params: List[Any]
    ) -> Any:
        """
        Verify a proof and return the result
        
        Args:
            proof: Proof data as bytes
            method: RPC method name
            params: Method parameters
            
        Returns:
            Verification result
            
        Raises:
            VerificationError: If verification fails
        """
        native = _get_native()
        if not native:
            raise VerificationError("Native module not available")

        try:
            # Create verification context
            params_json = json.dumps(params)
            trusted_checkpoint_str = self.trusted_checkpoint if self.trusted_checkpoint else ""
            
            ctx = native.create_verify_ctx(
                proof,
                method,
                params_json,
                self.chain_id,
                trusted_checkpoint_str,
                self._get_verify_flags()
            )
            
            if not ctx:
                raise VerificationError(f"Failed to create verification context for {method}")

            self._set_latest_bound(native, ctx, rpc=False)

            try:
                # Execute verification with request handling
                while True:
                    status_json = native.verify_execute_json_status(ctx)
                    if not status_json:
                        raise VerificationError("Verification execution returned null")
                    
                    # Parse JSON response from C library
                    try:
                        status = json.loads(status_json)
                    except json.JSONDecodeError as e:
                        # JSON parsing failed - this indicates a bug in the C library
                        raise VerificationError(f"Invalid JSON from C library: {e}") from e
                    
                    if status["status"] == "success":
                        return status.get("result")
                    elif status["status"] == "revert":
                        raise RevertError(status.get("data", "0x"))
                    elif status["status"] == "error":
                        raise VerificationError(status.get("error", "Unknown verification error"))
                    elif status["status"] == "pending":
                        await self._handle_requests(status.get("requests", []), use_prover_fallback=True)
                    else:
                        raise VerificationError(f"Unknown status: {status['status']}")
            
            finally:
                native.verify_free_ctx(ctx)
                
        # Propagate VerificationError and RevertError as-is. RevertError is a
        # fully verified outcome (the EVM ran to completion but reverted) --
        # callers need it intact to decode the data for EIP-3668 / CCIP-Read or
        # custom Solidity errors.
        except (VerificationError, RevertError):
            raise
        except json.JSONDecodeError as e:
            raise VerificationError(f"Invalid JSON in verification response: {e}") from e
        except Exception as e:
            raise VerificationError(f"Proof verification failed: {e}") from e

    async def rpc(self, method: str, params: List[Any]) -> Any:
        """
        Execute an RPC call via the unified C core state machine.
        
        Args:
            method: RPC method name
            params: Method parameters
            
        Returns:
            Verified RPC result
            
        Raises:
            ColibriError: If the RPC call fails
        """
        native = _get_native()
        if not native:
            raise ColibriError("Native module not available")

        params_json = json.dumps(params)
        prover_flags = (1 if self.include_code else 0) | ((1 << 6) if not self.use_accesslist else 0) | ((1 << 7) if self.zk_proof else 0) | ((1 << 12) if self.logs_completeness else 0)
        resolved_mode = self.prover_mode if self.prover_mode is not None else (ProverMode.REMOTE if self.provers else ProverMode.LOCAL)
        native_mode = int(ProverMode.HYBRID) if resolved_mode == ProverMode.LIGHT_CLIENT else int(resolved_mode)

        ctx = native.create_rpc_ctx(method, params_json, self.chain_id,
                                    prover_flags, self._get_verify_flags(), native_mode)
        if not ctx:
            raise ColibriError(f"Failed to create RPC context for {method}")

        if resolved_mode == ProverMode.PROXY:
            native.rpc_set_proxy_urls(ctx, ",".join(self.eth_rpcs), ",".join(self.beacon_apis))

        if self.trusted_checkpoint:
            native.set_checkpoint(self.chain_id, self.trusted_checkpoint)
        if self.checkpoint_witness_keys:
            native.rpc_set_witness_keys(ctx, self.checkpoint_witness_keys)
        self._set_latest_bound(native, ctx, rpc=True)

        try:
            while True:
                status_json = native.rpc_execute_json_status(ctx)
                if not status_json:
                    raise ColibriError("RPC execution returned null")

                status = json.loads(status_json)

                if status["status"] == "success":
                    return status.get("result")
                elif status["status"] == "revert":
                    raise RevertError(status.get("data", "0x"))
                elif status["status"] == "error":
                    raise ColibriError(status.get("error", "Unknown RPC error"))
                elif status["status"] == "pending":
                    await self._handle_requests(status.get("requests", []), use_prover_fallback=True)
                else:
                    raise ColibriError(f"Unknown status: {status['status']}")
        finally:
            native.free_rpc_ctx(ctx)

    async def start_light_client(self, interval: float = 12.0, full_block: bool = False) -> None:
        """
        Start background polling to keep the block header cache warm.
        Useful for ``ProverMode.LIGHT_CLIENT``.

        By default polls ``eth_getBlockHeader("latest")`` which fetches only the
        compact header proof. Set *full_block* to ``True`` to poll
        ``eth_getBlockByNumber("latest")`` instead -- useful when many
        ``eth_getTransactionByHash`` / ``eth_getTransactionReceipt`` calls follow,
        since those need the full block data.

        Args:
            interval: polling interval in seconds (default: 12 = one Ethereum slot)
            full_block: if True, fetch the full block instead of just the header
        """
        self.stop_light_client()
        method = "eth_getBlockByNumber" if full_block else "eth_getBlockHeader"
        params = ["latest", False] if full_block else ["latest"]

        async def _poll():
            while True:
                try:
                    await self.rpc(method, params)
                except Exception:
                    pass
                await asyncio.sleep(interval)

        self._light_client_task = asyncio.create_task(_poll())

    def stop_light_client(self) -> None:
        """Stop background light client polling."""
        if self._light_client_task is not None:
            self._light_client_task.cancel()
            self._light_client_task = None

    async def _handle_requests(
        self, 
        requests: List[Dict[str, Any]], 
        use_prover_fallback: bool = False
    ) -> None:
        """
        Handle pending data requests from the C library
        
        Args:
            requests: List of request dictionaries
            use_prover_fallback: Whether to use prover URLs for beacon API requests
        """
        async def handle_single_request(request_dict: Dict[str, Any]) -> None:
            try:
                request = DataRequest.from_dict(request_dict)

                # Honor a requested delay before (re-)executing (e.g. oblivious-node retry backoff).
                if getattr(request, "delay", 0):
                    await asyncio.sleep(request.delay / 1000.0)

                # Mock request handling for testing
                if self.request_handler:
                    try:
                        response_data = await self.request_handler.handle_request(request)
                        native = _get_native()
                        if native:
                            native.req_set_response(request.req_ptr, response_data, 0)
                        return
                    except Exception as e:
                        native = _get_native()
                        if native:
                            native.req_set_error(request.req_ptr, str(e), 0)
                        return

                # Determine server list
                if request.request_type == "checkpointz":
                    servers = list(self.checkpointz) + list(self.beacon_apis)
                elif request.request_type == "prover":
                    servers = self.provers
                elif request.request_type == "beacon_api":
                    if use_prover_fallback and self.provers:
                        servers = self.provers
                    else:
                        servers = self.beacon_apis
                elif request.request_type == "eth_rpc":
                    servers = self._eth_rpc_servers(request)
                else:
                    servers = self.eth_rpcs

                # Execute HTTP request
                try:
                    response_data = await self._execute_http_request(request, servers)
                    native = _get_native()
                    if native:
                        native.req_set_response(request.req_ptr, response_data, 0)
                except Exception as e:
                    native = _get_native()
                    if native:
                        native.req_set_error(
                            request.req_ptr, self._scrub_configured_urls(str(e)), 0
                        )

            except Exception as e:
                # Handle any unexpected errors in request processing.
                # Scrub configured endpoints: a transport error can embed the
                # full server URL, including an API key.
                message = self._scrub_configured_urls(str(e))
                logger.warning("Error handling request: %s", message)
                native = _get_native()
                if native and "req_ptr" in request_dict:
                    try:
                        native.req_set_error(request_dict["req_ptr"], message, 0)
                    except Exception:
                        pass  # Ignore errors in error reporting

        # Execute all requests concurrently
        await asyncio.gather(
            *[handle_single_request(req) for req in requests],
            return_exceptions=True
        )

    async def _execute_http_request(
        self, 
        request: DataRequest, 
        servers: List[str]
    ) -> bytes:
        """
        Execute a single HTTP request against multiple servers
        
        Args:
            request: The data request to execute
            servers: List of server URLs to try
            
        Returns:
            Response data as bytes
            
        Raises:
            HTTPError: If all servers fail
        """
        async with aiohttp.ClientSession() as session:
            for i, server in enumerate(servers):
                # Skip excluded servers
                if request.exclude_mask & (1 << i):
                    continue
                
                # Build URL
                if request.url:
                    url = f"{server.rstrip('/')}/{request.url.lstrip('/')}"
                else:
                    url = server
                
                # Prepare headers
                headers = {
                    "Accept": "application/octet-stream" if request.encoding == "ssz" else "application/json"
                }
                # Forward the cache freshness bound so a shared cache/CDN never returns a
                # response older than `ttl` seconds (e.g. short bound for `latest` blocks).
                if getattr(request, "ttl", 0):
                    headers["Cache-Control"] = f"max-age={request.ttl}"
                
                try:
                    async with session.request(
                        request.method,
                        url,
                        json=request.payload,
                        headers=headers,
                        timeout=aiohttp.ClientTimeout(total=30)
                    ) as response:
                        if response.status == 200:
                            return await response.read()
                        else:
                            error_text = await response.text()
                            _log_http_failure(server, url, response.status, error_text)

                except Exception as e:
                    _log_request_exception(server, url, e)
                    continue
        
        raise HTTPError(f"All servers failed for request: {request.url}")

    async def _fetch_rpc(
        self, 
        urls: List[str], 
        method: str, 
        params: List[Any], 
        as_proof: bool = False
    ) -> Union[bytes, Any]:
        """
        Fetch RPC result directly from servers
        
        Args:
            urls: List of server URLs
            method: RPC method name
            params: Method parameters
            as_proof: Whether to request proof (binary) or JSON result
            
        Returns:
            Response data (bytes if as_proof, otherwise JSON result)
            
        Raises:
            RPCError: If all servers fail
        """
        payload = {
            "id": 1,
            "jsonrpc": "2.0",
            "method": method,
            "params": params
        }
        if as_proof:
            native = _get_native()
            if native is not None and hasattr(native, "get_current_version_number"):
                payload["version"] = native.get_current_version_number()

        headers = {
            "Content-Type": "application/json",
            "Accept": "application/octet-stream" if as_proof else "application/json"
        }

        async with aiohttp.ClientSession() as session:
            for url in urls:
                try:
                    async with session.post(
                        url,
                        json=payload,
                        headers=headers,
                        timeout=aiohttp.ClientTimeout(total=30)
                    ) as response:
                        if response.status == 200:
                            if as_proof:
                                return await response.read()
                            else:
                                result = await response.json()
                                if "error" in result:
                                    raise RPCError(
                                        result["error"].get("message", "RPC error"),
                                        result["error"].get("code")
                                    )
                                return result.get("result")
                        else:
                            error_text = await response.text()
                            _log_http_failure(
                                url, url, response.status, error_text, rpc=True
                            )

                except Exception as e:
                    _log_request_exception(url, url, e, rpc=True)
                    continue
        
        raise RPCError(f"All RPC servers failed for {method}")