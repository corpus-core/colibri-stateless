"""
set_fixed_time: the verifier's clock, and with it the "latest" freshness
bound (`max_latest_age_seconds`), follows the fixed time.
"""

import json
from pathlib import Path

import pytest

import colibri
from colibri import Colibri, reset_caches, set_fixed_time
from colibri.testing import FileBasedMockRequestHandler, FileBasedMockStorage

pytestmark = pytest.mark.skipif(
    not (colibri._native and hasattr(colibri._native, "set_fixed_time")),
    reason="native module with set_fixed_time not available",
)

FIXTURE = Path(__file__).resolve().parents[3] / "test" / "data" / "eth_call1"


@pytest.mark.asyncio
async def test_latest_freshness_follows_the_fixed_time():
    config = json.loads((FIXTURE / "test.json").read_text())
    reset_caches()
    client = Colibri(
        chain_id=config["chain_id"],
        provers=[],
        use_accesslist=config.get("use_accesslist", True),
        storage=FileBasedMockStorage(str(FIXTURE)),
        request_handler=FileBasedMockRequestHandler(str(FIXTURE)),
        max_latest_age_seconds=60,
        skip_fork_schedule=True,
    )
    proof = await client.create_proof(config["method"], config["params"])
    try:
        # A clock long before the recorded block: the block counts as fresh.
        set_fixed_time(1_000_000_000)
        result = await client.verify_proof(proof, config["method"], config["params"])
        assert result == config["expected_result"]
        # A clock long after it: the same proof is too old.
        set_fixed_time(4_000_000_000)
        with pytest.raises(Exception, match="too old"):
            await client.verify_proof(proof, config["method"], config["params"])
    finally:
        set_fixed_time(0)
