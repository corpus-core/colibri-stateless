"""
Colibri Python Bindings

Python bindings for the Colibri stateless Ethereum proof library.
"""

import atexit
from .storage import ColibriStorage, DefaultStorage, MemoryStorage  
from .types import MethodType, ColibriError, ProofError, RPCError, RevertError
from .testing import MockStorage, MockRequestHandler, MockProofData, TestHelper

# Try to import native module
try:
    from . import _native
except ImportError:
    _native = None

__version__ = "0.1.0"
__author__ = "corpus.core"
__email__ = "contact@corpus.core"

# Global storage management
_global_storage = None
_storage_registered = False

def _register_global_storage(storage: ColibriStorage = None):
    """Register global storage (can be changed, but affects all Colibri instances)"""
    global _global_storage, _storage_registered
    
    # Allow storage re-registration for testing
    # Note: This affects ALL Colibri instances as C storage is global
    if _storage_registered and storage is not None:
        if type(storage) != type(_global_storage):
            # Storage type is changing - re-register
            _storage_registered = False
        
    if storage is None:
        if _storage_registered:
            # Return existing storage
            return _global_storage
        storage = DefaultStorage()
    
    _global_storage = storage
    
    # Register with native module if available
    if _native and hasattr(_native, 'register_storage'):
        _native.register_storage(
            storage.get,
            storage.set,
            storage.delete
        )
        _storage_registered = True
        # Global storage registered successfully
    
    return _global_storage

def reset_caches():
    """Clear in-process prover/verifier caches. Call between fixture tests."""
    if _native and hasattr(_native, 'reset_caches'):
        _native.reset_caches()

def set_fixed_time(unix_seconds: int = 0) -> None:
    """
    Fix the clock the verifier reads, in Unix seconds; ``0`` (the default)
    goes back to the system clock.

    Every clock read of the verifier follows it: the PAP transaction cache,
    the fork-schedule cache, the Arbitrum batch poster's age and the
    "latest" freshness bound (``max_latest_age_seconds``). A host that
    replays recorded traffic, or a test, sets it to the time the traffic was
    recorded, so the same input gives the same requests and results. It is
    process-wide: set it before requests run.

    @param unix_seconds the fixed time, or 0 for the system clock
    @raises ColibriError when the native module is not available
    """
    if not _native or not hasattr(_native, 'set_fixed_time'):
        raise ColibriError("the native module is not available")
    _native.set_fixed_time(int(unix_seconds))

def decode_proof(proof: bytes) -> dict:
    """
    Decode a proof (an SSZ `C4Request`) into JSON without verifying it.

    The bytes are checked as an SSZ object of the type the proof's header
    names before they are decoded.

    @param proof the proof bytes
    @return the decoded proof: a dict with the `C4Request` fields
            (`version`, `data`, `proof`, `sync_data`)
    @raises ProofError with the C core's reason when the header names no
            known proof type (`Unknown proof format: ...`) or the bytes are
            not a valid object of that type (`Invalid proof: ...`)
    """
    import json
    if not (_native and hasattr(_native, 'decode_proof')):
        raise ColibriError("decode_proof needs the native module")
    status = json.loads(_native.decode_proof(bytes(proof)))
    if "error" in status:
        raise ProofError(status["error"])
    return status["result"]

def _cleanup_global_storage():
    """Cleanup global storage on module exit"""
    global _storage_registered
    if _storage_registered and _native and hasattr(_native, 'clear_storage'):
        try:
            _native.clear_storage()
            _storage_registered = False
            # Global storage cleaned up
        except:
            pass  # Ignore cleanup errors

# Register cleanup handler
atexit.register(_cleanup_global_storage)

# Import client after storage setup to avoid circular imports
from .client import Colibri

__all__ = [
    "Colibri",
    "ColibriStorage", 
    "DefaultStorage",
    "MemoryStorage",
    "MethodType",
    "ColibriError",
    "ProofError",
    "RPCError",
    "RevertError",
    "MockStorage",
    "MockRequestHandler",
    "MockProofData",
    "TestHelper",
    "reset_caches",
    "set_fixed_time",
    "decode_proof",
]