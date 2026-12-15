"""
decode_proof: stored proofs decode into dicts with a C4Request's fields;
bytes that aren't a valid proof raise ProofError with the C core's reason.
"""

from pathlib import Path

import pytest

import colibri
from colibri import ProofError, decode_proof

pytestmark = pytest.mark.skipif(
    not (colibri._native and hasattr(colibri._native, "decode_proof")),
    reason="native module with decode_proof not available",
)

TEST_DATA = Path(__file__).resolve().parents[3] / "test" / "data"


def _decodable_proofs():
    """Every stored `.ssz` that decodes as a whole proof, with its bytes."""
    found = []
    for path in sorted(TEST_DATA.rglob("*.ssz")):
        data = path.read_bytes()
        try:
            found.append((path, data, decode_proof(data)))
        except ProofError:
            continue  # sub-proofs and other SSZ objects are no whole proof
    return found


def test_stored_proofs_decode_into_dicts():
    proofs = _decodable_proofs()
    assert proofs, "no stored proof decoded"
    for path, _, decoded in proofs:
        assert isinstance(decoded, dict), path
        for field in ("data", "proof"):
            assert field in decoded, f"{path}: no {field}"


def test_invalid_bytes_raise_with_reason():
    with pytest.raises(ProofError, match="^Invalid proof: "):
        decode_proof(b"")
    with pytest.raises(ProofError, match="^Unknown proof format: "):
        decode_proof(b"\xff" * 5)
    for path, data, _ in _decodable_proofs():
        with pytest.raises(ProofError, match="^Invalid proof: "):
            decode_proof(data[: len(data) // 2])
