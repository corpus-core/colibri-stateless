import 'dart:ffi' as ffi;
import 'dart:io';
import 'dart:typed_data';

import 'package:ffi/ffi.dart';

import 'storage.dart';

/// Mirror of `bytes_t` from the C API.
/// C layout on 64-bit has 4 bytes padding after len so that data is 8-byte aligned.
final class BytesT extends ffi.Struct {
  @ffi.Uint32()
  external int len;

  @ffi.Uint32()
  // ignore: unused_field - padding for C ABI alignment of data pointer
  external int _padding;

  external ffi.Pointer<ffi.Uint8> data;
}

/// Mirror of `buffer_t` from the C API.
final class BufferT extends ffi.Struct {
  external BytesT data;

  @ffi.Int32()
  external int allocated;
}

typedef _StorageGetNative = ffi.Uint8 Function(
  ffi.Pointer<ffi.Int8>,
  ffi.Pointer<BufferT>,
);
typedef _StorageSetNative = ffi.Void Function(
  ffi.Pointer<ffi.Int8>,
  BytesT,
);
typedef _StorageDeleteNative = ffi.Void Function(
  ffi.Pointer<ffi.Int8>,
);

/// Mirror of `storage_plugin_t` from the C API.
final class StoragePluginT extends ffi.Struct {
  external ffi.Pointer<ffi.NativeFunction<_StorageGetNative>> get;
  external ffi.Pointer<ffi.NativeFunction<_StorageSetNative>> set;
  external ffi.Pointer<ffi.NativeFunction<_StorageDeleteNative>> del;

  @ffi.Uint32()
  external int maxSyncStates;
}

typedef _CreateProverCtxNative = ffi.Pointer<ffi.Void> Function(
  ffi.Pointer<ffi.Int8>,
  ffi.Pointer<ffi.Int8>,
  ffi.Uint64,
  ffi.Uint32,
);
typedef _CreateProverCtx = ffi.Pointer<ffi.Void> Function(
  ffi.Pointer<ffi.Int8>,
  ffi.Pointer<ffi.Int8>,
  int,
  int,
);

typedef _ExecuteStatusNative = ffi.Pointer<ffi.Int8> Function(ffi.Pointer<ffi.Void>);
typedef _ExecuteStatus = ffi.Pointer<ffi.Int8> Function(ffi.Pointer<ffi.Void>);

typedef _GetProofNative = BytesT Function(ffi.Pointer<ffi.Void>);
typedef _GetProof = BytesT Function(ffi.Pointer<ffi.Void>);

typedef _FreeCtxNative = ffi.Void Function(ffi.Pointer<ffi.Void>);
typedef _FreeCtx = void Function(ffi.Pointer<ffi.Void>);

typedef _ReqSetResponseNative = ffi.Void Function(
  ffi.Pointer<ffi.Void>,
  BytesT,
  ffi.Uint16,
);
typedef _ReqSetResponse = void Function(ffi.Pointer<ffi.Void>, BytesT, int);

typedef _ReqSetErrorNative = ffi.Void Function(
  ffi.Pointer<ffi.Void>,
  ffi.Pointer<ffi.Int8>,
  ffi.Uint16,
);
typedef _ReqSetError = void Function(ffi.Pointer<ffi.Void>, ffi.Pointer<ffi.Int8>, int);

typedef _VerifyCreateNative = ffi.Pointer<ffi.Void> Function(
  BytesT,
  ffi.Pointer<ffi.Int8>,
  ffi.Pointer<ffi.Int8>,
  ffi.Uint64,
  ffi.Pointer<ffi.Int8>,
  ffi.Uint32,
);
typedef _VerifyCreate = ffi.Pointer<ffi.Void> Function(
  BytesT,
  ffi.Pointer<ffi.Int8>,
  ffi.Pointer<ffi.Int8>,
  int,
  ffi.Pointer<ffi.Int8>,
  int,
);

typedef _GetMethodSupportNative = ffi.Int32 Function(
  ffi.Uint64,
  ffi.Pointer<ffi.Int8>,
  ffi.Pointer<ffi.Int8>,
  ffi.Uint32,
);
typedef _GetMethodSupport = int Function(
  int,
  ffi.Pointer<ffi.Int8>,
  ffi.Pointer<ffi.Int8>,
  int,
);

typedef _L1ChainIdNative = ffi.Uint64 Function(ffi.Uint64);
typedef _L1ChainId = int Function(int);

typedef _FreeNative = ffi.Void Function(ffi.Pointer<ffi.Void>);
typedef _Free = void Function(ffi.Pointer<ffi.Void>);

typedef _SetStorageConfigNative = ffi.Void Function(ffi.Pointer<StoragePluginT>);
typedef _SetStorageConfig = void Function(ffi.Pointer<StoragePluginT>);

typedef _BufferAppendNative = ffi.Uint32 Function(ffi.Pointer<BufferT>, BytesT);
typedef _BufferAppend = int Function(ffi.Pointer<BufferT>, BytesT);

typedef _CreateRpcCtxNative = ffi.Pointer<ffi.Void> Function(
  ffi.Pointer<ffi.Int8>,
  ffi.Pointer<ffi.Int8>,
  ffi.Uint64,
  ffi.Uint32,
  ffi.Uint32,
  ffi.Int32,
);
typedef _CreateRpcCtx = ffi.Pointer<ffi.Void> Function(
  ffi.Pointer<ffi.Int8>,
  ffi.Pointer<ffi.Int8>,
  int,
  int,
  int,
  int,
);

typedef _SetCheckpointNative = ffi.Void Function(ffi.Uint64, ffi.Pointer<ffi.Int8>);
typedef _SetCheckpoint = void Function(int, ffi.Pointer<ffi.Int8>);

typedef _ResetCachesNative = ffi.Void Function();
typedef _ResetCaches = void Function();
typedef _DecodeProofNative = ffi.Pointer<ffi.Int8> Function(BytesT);
typedef _DecodeProof = ffi.Pointer<ffi.Int8> Function(BytesT);

typedef _RpcSetWitnessKeysNative = ffi.Void Function(ffi.Pointer<ffi.Void>, ffi.Pointer<ffi.Int8>);
typedef _RpcSetWitnessKeys = void Function(ffi.Pointer<ffi.Void>, ffi.Pointer<ffi.Int8>);

typedef _RpcSetProxyUrlsNative = ffi.Void Function(ffi.Pointer<ffi.Void>, ffi.Pointer<ffi.Int8>, ffi.Pointer<ffi.Int8>);
typedef _RpcSetProxyUrls = void Function(ffi.Pointer<ffi.Void>, ffi.Pointer<ffi.Int8>, ffi.Pointer<ffi.Int8>);

typedef _SetMinLatestBlockTsNative = ffi.Void Function(ffi.Pointer<ffi.Void>, ffi.Uint64);
typedef _SetMinLatestBlockTs = void Function(ffi.Pointer<ffi.Void>, int);

typedef _SetFixedTimeNative = ffi.Void Function(ffi.Uint64);
typedef _SetFixedTime = void Function(int);

// Global storage bridge used by native callbacks.
ColibriStorage? _storageHandler;
late _BufferAppend _bufferAppend;

/// Native storage get callback. Returns 1 on success, 0 on miss/error.
int _storageGet(ffi.Pointer<ffi.Int8> keyPtr, ffi.Pointer<BufferT> bufferPtr) {
  final storage = _storageHandler;
  if (storage == null) {
    return 0;
  }
  try {
    final key = keyPtr.cast<Utf8>().toDartString();
    final data = storage.get(key);
    if (data == null) {
      return 0;
    }
    if (data.isEmpty) {
      return 1;
    }
    final dataPtr = malloc<ffi.Uint8>(data.length);
    dataPtr.asTypedList(data.length).setAll(0, data);
    final bytes = calloc<BytesT>();
    bytes.ref
      ..len = data.length
      ..data = dataPtr;
    _bufferAppend(bufferPtr, bytes.ref);
    malloc.free(dataPtr);
    calloc.free(bytes);
    return 1;
  } catch (_) {
    return 0;
  }
}

/// Native storage set callback.
void _storageSet(ffi.Pointer<ffi.Int8> keyPtr, BytesT value) {
  final storage = _storageHandler;
  if (storage == null) {
    return;
  }
  try {
    final key = keyPtr.cast<Utf8>().toDartString();
    final bytes = value.data == ffi.nullptr || value.len == 0
        ? Uint8List(0)
        : Uint8List.fromList(value.data.asTypedList(value.len));
    storage.set(key, bytes);
  } catch (_) {
    return;
  }
}

/// Native storage delete callback.
void _storageDelete(ffi.Pointer<ffi.Int8> keyPtr) {
  final storage = _storageHandler;
  if (storage == null) {
    return;
  }
  try {
    final key = keyPtr.cast<Utf8>().toDartString();
    storage.delete(key);
  } catch (_) {
    return;
  }
}

final ffi.Pointer<ffi.NativeFunction<_StorageGetNative>> _storageGetPtr =
    ffi.Pointer.fromFunction<_StorageGetNative>(_storageGet, 0);
final ffi.Pointer<ffi.NativeFunction<_StorageSetNative>> _storageSetPtr =
    ffi.Pointer.fromFunction<_StorageSetNative>(_storageSet);
final ffi.Pointer<ffi.NativeFunction<_StorageDeleteNative>> _storageDeletePtr =
    ffi.Pointer.fromFunction<_StorageDeleteNative>(_storageDelete);

/// Low-level FFI bindings for the Colibri C API.
class ColibriNative {
  ColibriNative._(this._lib, this._libc) {
    _createProverCtx = _lib.lookupFunction<_CreateProverCtxNative, _CreateProverCtx>(
      'c4_create_prover_ctx',
    );
    _proverExecuteJsonStatus =
        _lib.lookupFunction<_ExecuteStatusNative, _ExecuteStatus>('c4_prover_execute_json_status');
    _proverGetProof = _lib.lookupFunction<_GetProofNative, _GetProof>('c4_prover_get_proof');
    _freeProverCtx = _lib.lookupFunction<_FreeCtxNative, _FreeCtx>('c4_free_prover_ctx');
    _reqSetResponse =
        _lib.lookupFunction<_ReqSetResponseNative, _ReqSetResponse>('c4_req_set_response');
    _reqSetError = _lib.lookupFunction<_ReqSetErrorNative, _ReqSetError>('c4_req_set_error');
    _verifyCreateCtx = _lib.lookupFunction<_VerifyCreateNative, _VerifyCreate>(
      'c4_verify_create_ctx',
    );
    _verifyExecuteJsonStatus =
        _lib.lookupFunction<_ExecuteStatusNative, _ExecuteStatus>('c4_verify_execute_json_status');
    _verifyFreeCtx = _lib.lookupFunction<_FreeCtxNative, _FreeCtx>('c4_verify_free_ctx');
    _getMethodSupport =
        _lib.lookupFunction<_GetMethodSupportNative, _GetMethodSupport>('c4_get_method_support');
    _l1ChainId = _lib.lookupFunction<_L1ChainIdNative, _L1ChainId>('c4_get_l1_chain_id_for_l2');
    _free = _libc.lookupFunction<_FreeNative, _Free>('free');
    _setStorageConfig =
        _lib.lookupFunction<_SetStorageConfigNative, _SetStorageConfig>('c4_set_storage_config');
    _bufferAppend = _lib.lookupFunction<_BufferAppendNative, _BufferAppend>('buffer_append');
    _createRpcCtx = _lib.lookupFunction<_CreateRpcCtxNative, _CreateRpcCtx>('c4_create_rpc_ctx');
    _rpcExecuteJsonStatus =
        _lib.lookupFunction<_ExecuteStatusNative, _ExecuteStatus>('c4_rpc_execute_json_status');
    _freeRpcCtx = _lib.lookupFunction<_FreeCtxNative, _FreeCtx>('c4_free_rpc_ctx');
    _setCheckpoint =
        _lib.lookupFunction<_SetCheckpointNative, _SetCheckpoint>('c4_set_checkpoint');
    _resetCaches = _lib.lookupFunction<_ResetCachesNative, _ResetCaches>('c4_reset_caches');
    _decodeProof = _lib.lookupFunction<_DecodeProofNative, _DecodeProof>('c4_decode_proof');
    _rpcSetWitnessKeys =
        _lib.lookupFunction<_RpcSetWitnessKeysNative, _RpcSetWitnessKeys>('c4_rpc_set_witness_keys');
    _rpcSetProxyUrls =
        _lib.lookupFunction<_RpcSetProxyUrlsNative, _RpcSetProxyUrls>('c4_rpc_set_proxy_urls');
    _rpcSetMinLatestBlockTs = _lib
        .lookupFunction<_SetMinLatestBlockTsNative, _SetMinLatestBlockTs>('c4_rpc_set_min_latest_block_ts');
    _verifySetMinLatestBlockTs = _lib
        .lookupFunction<_SetMinLatestBlockTsNative, _SetMinLatestBlockTs>('c4_verify_set_min_latest_block_ts');
    _rpcSetMaxLatestAge =
        _lib.lookupFunction<_SetMinLatestBlockTsNative, _SetMinLatestBlockTs>('c4_rpc_set_max_latest_age');
    _verifySetMaxLatestAge =
        _lib.lookupFunction<_SetMinLatestBlockTsNative, _SetMinLatestBlockTs>('c4_verify_set_max_latest_age');
    _setFixedTime = _lib.lookupFunction<_SetFixedTimeNative, _SetFixedTime>('c4_set_fixed_time');
  }

  final ffi.DynamicLibrary _lib;
  final ffi.DynamicLibrary _libc;

  late final _CreateProverCtx _createProverCtx;
  late final _ExecuteStatus _proverExecuteJsonStatus;
  late final _GetProof _proverGetProof;
  late final _FreeCtx _freeProverCtx;
  late final _ReqSetResponse _reqSetResponse;
  late final _ReqSetError _reqSetError;
  late final _VerifyCreate _verifyCreateCtx;
  late final _ExecuteStatus _verifyExecuteJsonStatus;
  late final _FreeCtx _verifyFreeCtx;
  late final _GetMethodSupport _getMethodSupport;
  late final _L1ChainId _l1ChainId;
  late final _Free _free;
  late final _SetStorageConfig _setStorageConfig;
  late final _CreateRpcCtx _createRpcCtx;
  late final _ExecuteStatus _rpcExecuteJsonStatus;
  late final _FreeCtx _freeRpcCtx;
  late final _SetCheckpoint _setCheckpoint;
  late final _ResetCaches _resetCaches;
  late final _DecodeProof _decodeProof;
  late final _RpcSetWitnessKeys _rpcSetWitnessKeys;
  late final _RpcSetProxyUrls _rpcSetProxyUrls;
  late final _SetMinLatestBlockTs _rpcSetMinLatestBlockTs;
  late final _SetMinLatestBlockTs _verifySetMinLatestBlockTs;
  late final _SetMinLatestBlockTs _rpcSetMaxLatestAge;
  late final _SetMinLatestBlockTs _verifySetMaxLatestAge;
  late final _SetFixedTime _setFixedTime;

  /// Load the native shared library from [libraryPath] or platform defaults.
  static ColibriNative load({String? libraryPath}) {
    if (Platform.isIOS) {
      // iOS: static XCFramework is linked into the Flutter runner binary.
      // Try executable() first (dlsym RTLD_MAIN_ONLY), fall back to process()
      // (dlsym RTLD_DEFAULT) which works on some simulator configurations.
      ffi.DynamicLibrary lib;
      try {
        lib = ffi.DynamicLibrary.executable();
        lib.lookup<ffi.Void>('c4_create_rpc_ctx');
      } catch (_) {
        lib = ffi.DynamicLibrary.process();
      }
      final libc = _openLibc();
      return ColibriNative._(lib, libc);
    }
    if (Platform.isAndroid) {
      // Android: plugin loads libcolibri.so via System.loadLibrary("colibri");
      // open by name so symbol lookup finds it (process() can miss plugin-loaded libs).
      final lib = ffi.DynamicLibrary.open('libcolibri.so');
      final libc = _openLibc();
      return ColibriNative._(lib, libc);
    }
    final resolvedPath = libraryPath ?? _resolveDefaultLibraryPath();
    final lib = ffi.DynamicLibrary.open(resolvedPath);
    final libc = _openLibc();
    return ColibriNative._(lib, libc);
  }

  /// Create a prover context for a method + params JSON string.
  ffi.Pointer<ffi.Void> createProverCtx(
    String method,
    String params,
    int chainId,
    int flags,
  ) {
    final methodPtr = method.toNativeUtf8();
    final paramsPtr = params.toNativeUtf8();
    final ctx = _createProverCtx(
      methodPtr.cast(),
      paramsPtr.cast(),
      chainId,
      flags,
    );
    malloc.free(methodPtr);
    malloc.free(paramsPtr);
    return ctx;
  }

  /// Execute a prover step and return the JSON status string.
  String proverExecuteJsonStatus(ffi.Pointer<ffi.Void> ctx) {
    final resultPtr = _proverExecuteJsonStatus(ctx);
    final result = resultPtr.cast<Utf8>().toDartString();
    _free(resultPtr.cast());
    return result;
  }

  /// Read the proof bytes after a successful prover execution.
  Uint8List proverGetProof(ffi.Pointer<ffi.Void> ctx) {
    final proof = _proverGetProof(ctx);
    if (proof.len == 0 || proof.data == ffi.nullptr) {
      return Uint8List(0);
    }
    return Uint8List.fromList(proof.data.asTypedList(proof.len));
  }

  /// Free the prover context.
  void freeProverCtx(ffi.Pointer<ffi.Void> ctx) => _freeProverCtx(ctx);

  /// Create a verification context for [proof] and method/args.
  ffi.Pointer<ffi.Void> verifyCreateCtx(
    Uint8List proof,
    String method,
    String args,
    int chainId,
    String trustedCheckpoint, {
    int flags = 0,
  }) {
    final proofPtr = proof.isEmpty ? ffi.nullptr : malloc<ffi.Uint8>(proof.length);
    if (proof.isNotEmpty) {
      proofPtr.asTypedList(proof.length).setAll(0, proof);
    }
    final bytes = calloc<BytesT>();
    bytes.ref
      ..len = proof.length
      ..data = proofPtr;

    final methodPtr = method.toNativeUtf8();
    final argsPtr = args.toNativeUtf8();
    final checkpointPtr = trustedCheckpoint.toNativeUtf8();

    final ctx = _verifyCreateCtx(
      bytes.ref,
      methodPtr.cast(),
      argsPtr.cast(),
      chainId,
      checkpointPtr.cast(),
      flags,
    );

    if (proofPtr != ffi.nullptr) {
      malloc.free(proofPtr);
    }
    calloc.free(bytes);
    malloc.free(methodPtr);
    malloc.free(argsPtr);
    malloc.free(checkpointPtr);

    return ctx;
  }

  /// Execute a verifier step and return the JSON status string.
  String verifyExecuteJsonStatus(ffi.Pointer<ffi.Void> ctx) {
    final resultPtr = _verifyExecuteJsonStatus(ctx);
    final result = resultPtr.cast<Utf8>().toDartString();
    _free(resultPtr.cast());
    return result;
  }

  /// Free the verification context.
  void verifyFreeCtx(ffi.Pointer<ffi.Void> ctx) => _verifyFreeCtx(ctx);

  /// Submit response bytes for a pending native request.
  void reqSetResponse(int reqPtr, Uint8List data, int nodeIndex) {
    final dataPtr = data.isEmpty ? ffi.nullptr : malloc<ffi.Uint8>(data.length);
    if (data.isNotEmpty) {
      dataPtr.asTypedList(data.length).setAll(0, data);
    }
    final bytes = calloc<BytesT>();
    bytes.ref
      ..len = data.length
      ..data = dataPtr;

    _reqSetResponse(ffi.Pointer.fromAddress(reqPtr), bytes.ref, nodeIndex);
    if (dataPtr != ffi.nullptr) {
      malloc.free(dataPtr);
    }
    calloc.free(bytes);
  }

  /// Submit an error for a pending native request.
  void reqSetError(int reqPtr, String error, int nodeIndex) {
    final errorPtr = error.toNativeUtf8();
    _reqSetError(ffi.Pointer.fromAddress(reqPtr), errorPtr.cast(), nodeIndex);
    malloc.free(errorPtr);
  }

  /// Ask the native library how a method is supported.
  ///
  /// [params] is the optional JSON params string (used e.g. in PAP mode to
  /// check cached data availability). [flags] are verify flags (0 = default,
  /// 2 = VERIFY_FLAG_PAP).
  /// L1 chain id that settles [chainId]: Ethereum mainnet for an EEZ L2 such as RollupX,
  /// [chainId] itself for every other chain.
  int l1ChainId(int chainId) => _l1ChainId(chainId);

  int getMethodSupport(int chainId, String method, {String? params, int flags = 0}) {
    final methodPtr = method.toNativeUtf8();
    final paramsPtr = params?.toNativeUtf8();
    final result = _getMethodSupport(
      chainId,
      methodPtr.cast(),
      paramsPtr?.cast() ?? ffi.nullptr,
      flags,
    );
    malloc.free(methodPtr);
    if (paramsPtr != null) {
      malloc.free(paramsPtr);
    }
    return result;
  }

  /// Register Dart storage callbacks with the native library.
  void registerStorage(ColibriStorage storage, {int maxSyncStates = 3}) {
    _storageHandler = storage;
    final plugin = calloc<StoragePluginT>();
    plugin.ref
      ..get = _storageGetPtr
      ..set = _storageSetPtr
      ..del = _storageDeletePtr
      ..maxSyncStates = maxSyncStates;
    _setStorageConfig(plugin);
    calloc.free(plugin);
  }

  /// Clear storage callbacks to avoid using a stale handler.
  void clearStorage() {
    _storageHandler = null;
    final plugin = calloc<StoragePluginT>();
    plugin.ref
      ..get = ffi.nullptr
      ..set = ffi.nullptr
      ..del = ffi.nullptr
      ..maxSyncStates = 0;
    _setStorageConfig(plugin);
    calloc.free(plugin);
  }

  /// Create a unified RPC context.
  ffi.Pointer<ffi.Void> createRpcCtx(
    String method,
    String params,
    int chainId,
    int proverFlags,
    int verifyFlags,
    int proverMode,
  ) {
    final methodPtr = method.toNativeUtf8();
    final paramsPtr = params.toNativeUtf8();
    final ctx = _createRpcCtx(
      methodPtr.cast(),
      paramsPtr.cast(),
      chainId,
      proverFlags,
      verifyFlags,
      proverMode,
    );
    malloc.free(methodPtr);
    malloc.free(paramsPtr);
    return ctx;
  }

  /// Execute a unified RPC step and return the JSON status string.
  String rpcExecuteJsonStatus(ffi.Pointer<ffi.Void> ctx) {
    final resultPtr = _rpcExecuteJsonStatus(ctx);
    final result = resultPtr.cast<Utf8>().toDartString();
    _free(resultPtr.cast());
    return result;
  }

  /// Free the unified RPC context.
  void freeRpcCtx(ffi.Pointer<ffi.Void> ctx) => _freeRpcCtx(ctx);

  /// Clears in-process prover/verifier caches (for fixture isolation).
  void resetCaches() => _resetCaches();

  /// Decode a proof without verifying it, once it is checked as an SSZ object
  /// (`c4_decode_proof`). Returns its JSON status: `{"result": <proof>}` or
  /// `{"error": "<message>"}`.
  String decodeProofJsonStatus(Uint8List proof) {
    final proofPtr = proof.isEmpty ? ffi.nullptr : malloc<ffi.Uint8>(proof.length);
    if (proof.isNotEmpty) {
      proofPtr.asTypedList(proof.length).setAll(0, proof);
    }
    final bytes = calloc<BytesT>();
    bytes.ref
      ..len = proof.length
      ..data = proofPtr;
    try {
      final resultPtr = _decodeProof(bytes.ref);
      if (resultPtr == ffi.nullptr) {
        throw StateError('c4_decode_proof returned NULL');
      }
      final result = resultPtr.cast<Utf8>().toDartString();
      _free(resultPtr.cast());
      return result;
    } finally {
      if (proofPtr != ffi.nullptr) {
        malloc.free(proofPtr);
      }
      calloc.free(bytes);
    }
  }

  /// Set a trusted checkpoint for a chain (context-independent).
  void setCheckpoint(int chainId, String checkpoint) {
    final checkpointPtr = checkpoint.toNativeUtf8();
    _setCheckpoint(chainId, checkpointPtr.cast());
    malloc.free(checkpointPtr);
  }

  /// Set witness/signer keys on an RPC context.
  void rpcSetWitnessKeys(ffi.Pointer<ffi.Void> ctx, String keys) {
    final keysPtr = keys.toNativeUtf8();
    _rpcSetWitnessKeys(ctx, keysPtr.cast());
    malloc.free(keysPtr);
  }

  /// Set proxy RPC and Beacon API URLs on an RPC context.
  void rpcSetProxyUrls(ffi.Pointer<ffi.Void> ctx, String rpcUrls, String beaconUrls) {
    final rpcPtr = rpcUrls.toNativeUtf8();
    final beaconPtr = beaconUrls.toNativeUtf8();
    _rpcSetProxyUrls(ctx, rpcPtr.cast(), beaconPtr.cast());
    malloc.free(rpcPtr);
    malloc.free(beaconPtr);
  }

  /// Sets the lower bound for `block.timestamp` accepted on `"latest"` proofs.
  ///
  /// Pass `0` to disable the freshness check. Bindings typically compute
  /// `ts = now - maxLatestAgeSeconds` from the platform wallclock; this
  /// function itself reads no clock. [rpcSetMaxLatestAge] computes `ts` from
  /// the verifier's clock instead.
  void rpcSetMinLatestBlockTs(ffi.Pointer<ffi.Void> ctx, int ts) {
    _rpcSetMinLatestBlockTs(ctx, ts);
  }

  /// Sets the lower bound for `block.timestamp` accepted on `"latest"` proofs.
  ///
  /// Same semantics as [rpcSetMinLatestBlockTs] but for the standalone verifier
  /// context returned by [verifyCreateCtx].
  void verifySetMinLatestBlockTs(ffi.Pointer<ffi.Void> ctx, int ts) {
    _verifySetMinLatestBlockTs(ctx, ts);
  }

  /// Sets the lower bound for `block.timestamp` accepted on `"latest"` proofs
  /// to `now - maxAgeSeconds`, with `now` read once, here, by the C core from
  /// the verifier's clock ([setFixedTime], or the system clock). Pass `0` to
  /// disable the freshness check.
  void rpcSetMaxLatestAge(ffi.Pointer<ffi.Void> ctx, int maxAgeSeconds) {
    _rpcSetMaxLatestAge(ctx, maxAgeSeconds);
  }

  /// Same semantics as [rpcSetMaxLatestAge] but for the standalone verifier
  /// context returned by [verifyCreateCtx].
  void verifySetMaxLatestAge(ffi.Pointer<ffi.Void> ctx, int maxAgeSeconds) {
    _verifySetMaxLatestAge(ctx, maxAgeSeconds);
  }

  /// Fixes the clock the verifier reads, in Unix seconds; `0` goes back to the
  /// system clock (`c4_set_fixed_time`). Process-wide.
  void setFixedTime(int unixSeconds) => _setFixedTime(unixSeconds);

  /// Resolve the platform-specific library path.
  static String _resolveDefaultLibraryPath() {
    final envPath = Platform.environment['COLIBRI_DART_LIBRARY'];
    if (envPath != null && envPath.isNotEmpty) {
      return envPath;
    }

    if (Platform.isAndroid || Platform.isIOS) {
      // Should not reach here: iOS uses executable(), Android uses open() in load().
      throw UnsupportedError(
        'Colibri native library: use package colibri_flutter on Android/iOS so the plugin loads the library',
      );
    }
    if (Platform.isMacOS) {
      return 'native/libcolibri.dylib';
    }
    if (Platform.isLinux) {
      return 'native/libcolibri.so';
    }
    if (Platform.isWindows) {
      return 'native/colibri.dll';
    }
    throw UnsupportedError(
      'Unsupported platform for Colibri native library. '
      'Colibri is supported on Android, iOS, macOS, Linux, and Windows only. '
      'Flutter web (Chrome) is not supported. Run on a device or desktop target.',
    );
  }

  /// Resolve the platform-specific libc for `free()`.
  static ffi.DynamicLibrary _openLibc() {
    if (Platform.isIOS || Platform.isMacOS) {
      return ffi.DynamicLibrary.open('/usr/lib/libc.dylib');
    }
    if (Platform.isAndroid) {
      return ffi.DynamicLibrary.open('libc.so');
    }
    if (Platform.isLinux) {
      return ffi.DynamicLibrary.open('libc.so.6');
    }
    if (Platform.isWindows) {
      return ffi.DynamicLibrary.open('msvcrt.dll');
    }
    throw UnsupportedError('Unsupported platform for libc');
  }
}
