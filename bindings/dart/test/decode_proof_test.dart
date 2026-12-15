/// `Colibri.decodeProof`: stored proofs decode into JSON objects with a
/// C4Request's fields; bytes that aren't a valid proof throw a [ProofError]
/// with the C core's reason.
library;

import 'dart:io';
import 'dart:typed_data';

import 'package:colibri_stateless/colibri.dart';
import 'package:test/test.dart';

import 'test_helpers.dart';

/// Resolve the native library path for Colibri, as `integration_test.dart` does.
String _resolveLibraryPath() {
  final env = Platform.environment['COLIBRI_DART_LIBRARY'];
  if (env != null && env.isNotEmpty) return env;
  if (Platform.isWindows) return 'native/colibri.dll';
  if (Platform.isMacOS) return 'native/libcolibri.dylib';
  return 'native/libcolibri.so';
}

Map<String, dynamic> _decode(Uint8List bytes) =>
    Colibri.decodeProof(bytes, libraryPath: _resolveLibraryPath());

/// Every stored `.ssz` that decodes as a whole proof, with its bytes.
List<(File, Uint8List)> _decodableProofs() {
  final root = resolveTestDataRoot();
  if (!root.existsSync()) return [];
  final files = root
      .listSync(recursive: true)
      .whereType<File>()
      .where((f) => f.path.endsWith('.ssz'))
      .toList()
    ..sort((a, b) => a.path.compareTo(b.path));
  final proofs = <(File, Uint8List)>[];
  for (final file in files) {
    final bytes = file.readAsBytesSync();
    try {
      _decode(bytes);
      proofs.add((file, bytes));
    } on ProofError {
      // sub-proofs and other SSZ objects are no whole proof
    }
  }
  return proofs;
}

/// The reason `decodeProof` gives for rejecting [bytes].
String _rejection(Uint8List bytes) {
  try {
    _decode(bytes);
  } on ProofError catch (e) {
    return e.message;
  }
  fail('expected a rejected proof');
}

void main() {
  final skip = File(_resolveLibraryPath()).existsSync()
      ? false
      : 'native library not found';

  test('stored proofs decode into JSON objects', () {
    final proofs = _decodableProofs();
    expect(proofs, isNotEmpty, reason: 'no stored proof decoded');
    for (final (file, bytes) in proofs) {
      final decoded = _decode(bytes);
      for (final field in ['data', 'proof']) {
        expect(decoded.containsKey(field), isTrue, reason: '${file.path}: no $field');
      }
    }
  }, skip: skip);

  test('invalid bytes throw a ProofError with the reason', () {
    expect(_rejection(Uint8List(0)), startsWith('Invalid proof: '));
    expect(_rejection(Uint8List.fromList(List.filled(5, 0xff))),
        startsWith('Unknown proof format: '));
    for (final (file, bytes) in _decodableProofs()) {
      expect(_rejection(Uint8List.sublistView(bytes, 0, bytes.length ~/ 2)),
          startsWith('Invalid proof: '),
          reason: file.path);
    }
  }, skip: skip);
}
