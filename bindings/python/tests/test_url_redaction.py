"""Request failures must not print RPC URLs that embed API keys."""

import json
import logging
from typing import Any, Optional
from unittest.mock import patch

import pytest
from yarl import URL

from colibri import Colibri, RPCError
from colibri.client import _log_endpoint, _scrub_for_log, _scrub_url_secrets
from colibri.types import DataRequest, HTTPError

_SECRET = "k" * 32
_BLOCK = "ab" * 32  # 64 hex chars, like a beacon state root


def _client() -> Colibri:
    return Colibri(
        chain_id=1,
        provers=["https://prover.example"],
        eth_rpcs=[f"https://rpc.example/v2/{_SECRET}"],
        beacon_apis=["https://beacon.example"],
        checkpointz=["https://checkpoint.example"],
    )


def _assert_secret_absent(secret: str, caplog: pytest.LogCaptureFixture, capsys: pytest.CaptureFixture) -> None:
    captured = capsys.readouterr()
    blob = captured.out + captured.err + caplog.text
    assert secret not in blob
    for record in caplog.records:
        assert secret not in record.getMessage()
        assert secret not in str(record.args)


class _FakeResponse:
    def __init__(self, status: int, body: bytes):
        self.status = status
        self._body = body

    async def text(self) -> str:
        return self._body.decode()

    async def read(self) -> bytes:
        return self._body

    async def json(self) -> Any:
        return json.loads(self._body.decode())

    async def __aenter__(self) -> "_FakeResponse":
        return self

    async def __aexit__(self, *args: Any) -> bool:
        return False


class _FakeSession:
    """Stand-in for ``aiohttp.ClientSession`` that never touches the network."""

    def __init__(
        self,
        *,
        status: int = 500,
        body: bytes = b"",
        error: Optional[BaseException] = None,
    ):
        self._status = status
        self._body = body
        self._error = error

    async def __aenter__(self) -> "_FakeSession":
        return self

    async def __aexit__(self, *args: Any) -> bool:
        return False

    def _call(self) -> _FakeResponse:
        if self._error is not None:
            raise self._error
        return _FakeResponse(self._status, self._body)

    def request(self, method: str, url: str, **kwargs: Any) -> _FakeResponse:
        return self._call()

    def post(self, url: str, **kwargs: Any) -> _FakeResponse:
        return self._call()


class TestLogEndpoint:
    def test_drops_path_query_userinfo_and_fragment(self) -> None:
        secret = _SECRET
        assert _log_endpoint(f"https://rpc.example/v2/{secret}") == "https://rpc.example"
        assert (
            _log_endpoint(f"https://rpc.example/eth?apiKey={secret}#frag")
            == "https://rpc.example"
        )
        assert (
            _log_endpoint(f"https://alice:{secret}@rpc.example/eth")
            == "https://rpc.example"
        )

    def test_keeps_explicit_port_and_ipv6(self) -> None:
        assert (
            _log_endpoint(f"http://127.0.0.1:8545/{_SECRET}")
            == "http://127.0.0.1:8545"
        )
        assert (
            _log_endpoint(f"https://[2001:db8::1]:8545/{_SECRET}")
            == "https://[2001:db8::1]:8545"
        )

    def test_invalid_url_does_not_echo_the_secret(self) -> None:
        assert _log_endpoint(f"/{_SECRET}") == "<invalid-url>"
        assert _log_endpoint(f"https://host:not-a-port/{_SECRET}") == "<invalid-url>"
        assert _SECRET not in _log_endpoint(f"https://[::1/{_SECRET}")


class TestScrubUrlSecrets:
    def test_timeout_message_keeps_host_and_drops_key(self) -> None:
        url = f"https://eth-mainnet.example/v2/{_SECRET}"
        text = f"Connection timeout to host {url}"
        scrubbed = _scrub_url_secrets(text, url)
        assert _SECRET not in scrubbed
        assert "https://eth-mainnet.example" in scrubbed

    def test_normalized_host_still_drops_key_but_keeps_block_root(self) -> None:
        # aiohttp/yarl lowercases the host, so the exact URL string does not match.
        server = f"HTTPS://Beacon.Example/v2/{_SECRET}"
        requested = f"{server}/eth/v1/beacon/states/{_BLOCK}/headers"
        leaked = (
            "Connection timeout to host "
            f"https://beacon.example/v2/{_SECRET}/eth/v1/beacon/states/{_BLOCK}/headers"
        )
        scrubbed = _scrub_for_log(leaked, server, requested)
        assert _SECRET not in scrubbed
        assert _BLOCK in scrubbed
        assert "beacon.example" in scrubbed

    def test_query_key_is_removed_and_short_values_stay(self) -> None:
        url = f"https://rpc.example/eth?apiKey={_SECRET}&block=latest"
        # "latest" also appears outside the URL, so a short query value must
        # not be blanked everywhere. The URL itself is reduced to scheme+host.
        scrubbed = _scrub_url_secrets(
            f"rejected {url} key {_SECRET} block latest", url
        )
        assert _SECRET not in scrubbed
        assert "https://rpc.example" in scrubbed
        assert "latest" in scrubbed

    def test_query_without_equals_is_removed(self) -> None:
        url = f"https://rpc.example/eth?{_SECRET}"
        assert _SECRET not in _scrub_url_secrets(f"bad token {_SECRET}", url)

    def test_userinfo_password_is_removed(self) -> None:
        url = f"https://alice:{_SECRET}@rpc.example/eth"
        scrubbed = _scrub_url_secrets(f"auth {url} password {_SECRET}", url)
        assert _SECRET not in scrubbed
        assert "alice:" not in scrubbed
        assert "https://rpc.example" in scrubbed

    def test_public_path_suffix_is_not_treated_as_a_secret(self) -> None:
        url = "https://mainnet.colibri-proof.tech/execution"
        plain = "waiting for the execution payload"
        assert _scrub_url_secrets(plain, url) == plain
        scrubbed = _scrub_url_secrets(f"HTTP 500 from {url}: boom", url)
        assert scrubbed == "HTTP 500 from https://mainnet.colibri-proof.tech: boom"

    def test_configured_client_urls_are_scrubbed(self) -> None:
        client = _client()
        url = client.eth_rpcs[0]
        text = client._scrub_configured_urls(f"Connection timeout to host {url}")
        assert _SECRET not in text
        assert "https://rpc.example" in text

    def test_yarl_requoted_percent_encoding_is_removed(self) -> None:
        # yarl requotes protected escapes to uppercase hex (`%2b` -> `%2B`).
        # That spelling is what aiohttp embeds in ConnectionTimeoutError.
        # unquote() yields `+`, which is not the text in the timeout.
        token = "abc%2bdefghijklmnop"
        decoded = "abc+defghijklmnop"
        requoted = "abc%2Bdefghijklmnop"

        path = f"https://rpc.example/v2/{token}"
        path_leak = f"Connection timeout to host {URL(path)}"
        scrubbed = _scrub_for_log(path_leak, path, path)
        assert token not in scrubbed
        assert requoted not in scrubbed
        assert decoded not in scrubbed
        assert "https://rpc.example" in scrubbed

        query = f"https://rpc.example/eth?apiKey={token}&block=latest"
        # "latest" is repeated after the URL so a short query value is not
        # blanked when the URL itself is reduced to scheme and host.
        query_leak = f"Connection timeout to host {URL(query)} block latest"
        scrubbed = _scrub_for_log(query_leak, query, query)
        assert token not in scrubbed
        assert requoted not in scrubbed
        assert decoded not in scrubbed
        assert "latest" in scrubbed
        assert "https://rpc.example" in scrubbed

    def test_userinfo_username_is_removed(self) -> None:
        assert _SECRET not in _scrub_url_secrets(
            f"invalid api key {_SECRET}", f"https://{_SECRET}@rpc.example/eth"
        )
        encoded = "abc%2bdefghijklmnop"
        url = f"https://{encoded}@rpc.example/eth"
        scrubbed = _scrub_for_log(
            f"Connection timeout to host {URL(url)}", url, url
        )
        assert encoded not in scrubbed
        assert "abc+defghijklmnop" not in scrubbed
        assert "https://rpc.example" in scrubbed

    def test_host_label_is_not_blanked(self) -> None:
        url = "https://Eth-Mainnet.Example/v2/Eth-Mainnet"
        scrubbed = _scrub_url_secrets(
            "failed contacting Eth-Mainnet.Example for Eth-Mainnet", url
        )
        assert "Eth-Mainnet.Example" in scrubbed
        collapsed = _scrub_url_secrets(f"timeout {url}", url)
        assert "https://eth-mainnet.example" in collapsed
        assert "/v2/Eth-Mainnet" not in collapsed


class TestRequestFailureLogs:
    @pytest.mark.asyncio
    async def test_http_status_log_hides_api_key(
        self, caplog: pytest.LogCaptureFixture, capsys: pytest.CaptureFixture
    ) -> None:
        server = f"https://eth-mainnet.example/v2/{_SECRET}"
        body = f"upstream failed for {server}/eth/v1?x=%s".encode()
        session = _FakeSession(status=502, body=body)
        request = DataRequest(req_ptr=1, url="eth/v1", method="GET")
        client = _client()

        caplog.set_level(logging.WARNING, logger="colibri.client")
        with patch("colibri.client.aiohttp.ClientSession", return_value=session):
            with pytest.raises(HTTPError) as exc_info:
                await client._execute_http_request(request, [server])

        assert _SECRET not in str(exc_info.value)
        _assert_secret_absent(_SECRET, caplog, capsys)
        assert any(
            "HTTP 502 from https://eth-mainnet.example" in rec.getMessage()
            for rec in caplog.records
        )

    @pytest.mark.asyncio
    async def test_http_timeout_log_hides_api_key(
        self, caplog: pytest.LogCaptureFixture, capsys: pytest.CaptureFixture
    ) -> None:
        server = f"HTTPS://Beacon.Example/v2/{_SECRET}"
        block_path = f"eth/v1/beacon/states/{_BLOCK}/headers"
        # yarl lowercases the host and embeds the full URL in the timeout.
        leaked = TimeoutError(
            "Connection timeout to host "
            f"https://beacon.example/v2/{_SECRET}/{block_path}"
        )
        session = _FakeSession(error=leaked)
        request = DataRequest(req_ptr=1, url=block_path, method="GET")
        client = _client()

        caplog.set_level(logging.WARNING, logger="colibri.client")
        with patch("colibri.client.aiohttp.ClientSession", return_value=session):
            with pytest.raises(HTTPError):
                await client._execute_http_request(request, [server])

        _assert_secret_absent(_SECRET, caplog, capsys)
        assert any(_BLOCK in rec.getMessage() for rec in caplog.records)
        assert any("beacon.example" in rec.getMessage() for rec in caplog.records)

    @pytest.mark.asyncio
    async def test_rpc_status_and_error_hide_api_key(
        self, caplog: pytest.LogCaptureFixture, capsys: pytest.CaptureFixture
    ) -> None:
        url = f"https://rpc.example/v2/{_SECRET}"
        body = json.dumps(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "error": {"code": -32000, "message": f"missing key {_SECRET} %s"},
            }
        ).encode()
        # 200 + JSON-RPC error is logged via the exception path.
        session = _FakeSession(status=200, body=body)
        client = _client()

        caplog.set_level(logging.WARNING, logger="colibri.client")
        with patch("colibri.client.aiohttp.ClientSession", return_value=session):
            with pytest.raises(RPCError) as exc_info:
                await client._fetch_rpc([url], "eth_getProof", ["0xabc", [], "latest"])

        assert _SECRET not in str(exc_info.value)
        _assert_secret_absent(_SECRET, caplog, capsys)
        assert any("rpc.example" in rec.getMessage() for rec in caplog.records)
        assert any(rec.levelno == logging.WARNING for rec in caplog.records)

    @pytest.mark.asyncio
    async def test_rpc_non_200_hides_api_key(
        self, caplog: pytest.LogCaptureFixture, capsys: pytest.CaptureFixture
    ) -> None:
        url = f"https://rpc.example/v2/{_SECRET}?apikey={_SECRET}"
        session = _FakeSession(status=401, body=f"denied {url}".encode())
        client = _client()

        caplog.set_level(logging.WARNING, logger="colibri.client")
        with patch("colibri.client.aiohttp.ClientSession", return_value=session):
            with pytest.raises(RPCError):
                await client._fetch_rpc([url], "eth_getProof", [])

        _assert_secret_absent(_SECRET, caplog, capsys)
        assert any(
            "RPC HTTP 401 from https://rpc.example" in rec.getMessage()
            for rec in caplog.records
        )

    @pytest.mark.asyncio
    async def test_success_is_unchanged(
        self, caplog: pytest.LogCaptureFixture
    ) -> None:
        url = f"https://rpc.example/v2/{_SECRET}"
        session = _FakeSession(
            status=200,
            body=b'{"jsonrpc":"2.0","id":1,"result":"0x10"}',
        )
        client = _client()
        caplog.set_level(logging.WARNING, logger="colibri.client")
        with patch("colibri.client.aiohttp.ClientSession", return_value=session):
            result = await client._fetch_rpc([url], "eth_blockNumber", [])
        assert result == "0x10"
        assert caplog.records == []
