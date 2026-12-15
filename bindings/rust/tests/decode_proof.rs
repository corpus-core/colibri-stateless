//! `decode_proof`: the shared fixtures' stored proofs decode into JSON
//! objects with a C4Request's fields; bytes that aren't a valid proof are
//! rejected with the C core's reason.

use colibri_stateless::{decode_proof, ColibriError, ProofError};
use std::path::{Path, PathBuf};

fn stored_proofs() -> Vec<PathBuf> {
    fn walk(dir: &Path, out: &mut Vec<PathBuf>) {
        let Ok(entries) = std::fs::read_dir(dir) else {
            return;
        };
        for entry in entries.flatten() {
            let path = entry.path();
            if path.is_dir() {
                walk(&path, out);
            } else if path.extension().is_some_and(|e| e == "ssz") {
                out.push(path);
            }
        }
    }
    let mut out = Vec::new();
    walk(
        &Path::new(env!("CARGO_MANIFEST_DIR")).join("../../test/data"),
        &mut out,
    );
    out.sort();
    out
}

#[test]
fn stored_proofs_decode_into_json_objects() {
    let mut decoded = 0;
    for path in stored_proofs() {
        let bytes = std::fs::read(&path).expect("fixture");
        // Not every stored `.ssz` is a whole proof (some are sub-proofs or
        // other SSZ objects); those decode into nothing.
        let Ok(value) = decode_proof(&bytes) else {
            continue;
        };
        let object = value
            .as_object()
            .unwrap_or_else(|| panic!("{}: not a JSON object", path.display()));
        for field in ["data", "proof"] {
            assert!(
                object.contains_key(field),
                "{}: no `{field}`",
                path.display()
            );
        }
        decoded += 1;
    }
    assert!(decoded > 0, "no stored proof decoded");
}

#[test]
fn invalid_bytes_are_rejected_with_their_reason() {
    assert!(rejection(&[]).starts_with("Invalid proof: "));
    assert!(rejection(&[0xff; 5]).starts_with("Unknown proof format: "));
    for path in stored_proofs() {
        let mut bytes = std::fs::read(&path).expect("fixture");
        if decode_proof(&bytes).is_err() {
            continue;
        }
        bytes.truncate(bytes.len() / 2);
        let reason = rejection(&bytes);
        assert!(
            reason.starts_with("Invalid proof: "),
            "{}: half of it gave {reason:?}",
            path.display()
        );
    }
}

/// The reason `decode_proof` gives for rejecting `bytes`.
fn rejection(bytes: &[u8]) -> String {
    match decode_proof(bytes) {
        Err(ColibriError::Proof(ProofError::InvalidData(reason))) => reason,
        other => panic!("expected a rejected proof, got {other:?}"),
    }
}
