"""End-to-end tests for per-user rate limiting (issue #23, W1.4).

Boots flapi with a REST endpoint configured with a very low per-user
rate limit. Two clients share the same IP but present different Bearer
tokens. With `rate-limit.key: user-or-ip`, each gets its own quota; with
the historic `ip` strategy, both would compete for one bucket.

Marked `standalone_server` so the conftest autouse fixture does not
spin up the shared api_configuration server. Skips cleanly when flapi
cannot boot (local DuckDB extension cache mismatch); CI runs against
fresh extensions.
"""

import base64
import hashlib
import hmac
import json
import os
import socket
import subprocess
import tempfile
import time
from typing import Dict, Iterator, List, Optional

import pytest
import requests

JWT_SECRET = "per-user-rate-limit-secret-long-enough-for-hs256"
JWT_ISSUER = "flapi"


def _b64url(data: bytes) -> str:
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode("utf-8")


def _make_jwt(sub: str, jti: str, exp_offset: int = 3600) -> str:
    header = {"alg": "HS256", "typ": "JWT"}
    payload = {
        "iss": JWT_ISSUER,
        "sub": sub,
        "jti": jti,
        "roles": ["user"],
        "exp": int(time.time()) + exp_offset,
    }
    h = _b64url(json.dumps(header, separators=(",", ":")).encode("utf-8"))
    p = _b64url(json.dumps(payload, separators=(",", ":")).encode("utf-8"))
    sig = hmac.new(JWT_SECRET.encode("utf-8"), f"{h}.{p}".encode("utf-8"), hashlib.sha256).digest()
    return f"{h}.{p}.{_b64url(sig)}"


def _repo_root() -> str:
    return os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))


def _flapi_binary() -> str:
    candidates: List[str] = []
    for build_type in ("release", "debug"):
        path = os.path.join(_repo_root(), "build", build_type, "flapi")
        if os.path.exists(path):
            candidates.append(path)
    if not candidates:
        pytest.skip("flapi binary not found in build/release or build/debug")
    candidates.sort(key=os.path.getmtime, reverse=True)
    return candidates[0]


def _free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def _write_config(dirpath: str, port: int, key_strategy: str, with_auth: bool = False) -> str:
    sqls = os.path.join(dirpath, "sqls")
    os.makedirs(sqls)

    with open(os.path.join(dirpath, "flapi.yaml"), "w") as f:
        f.write(
            f"project-name: per-user-rate-limit-test\n"
            f"project-description: Per-user rate limit E2E\n"
            f"http-port: {port}\n"
            f"template:\n"
            f"  path: ./sqls\n"
            f"connections:\n"
            f"  inmem:\n"
            f"    properties:\n"
            f"      database: ':memory:'\n"
        )

    auth_block = ""
    if with_auth:
        auth_block = (
            f"auth:\n"
            f"  enabled: true\n"
            f"  type: bearer\n"
            f"  jwt-secret: {JWT_SECRET}\n"
            f"  jwt-issuer: {JWT_ISSUER}\n"
        )

    # A trivial REST endpoint with a strict per-user rate limit (2 reqs / 60s).
    # The limit is tight so the test finishes fast.
    with open(os.path.join(sqls, "ping.yaml"), "w") as f:
        f.write(f"""
url-path: /ping
method: GET
template-source: ping.sql
connection: [inmem]
{auth_block}rate-limit:
  enabled: true
  max: 2
  interval: 60
  key: {key_strategy}
""")
    with open(os.path.join(sqls, "ping.sql"), "w") as f:
        f.write("SELECT 1 AS ok\n")

    return os.path.join(dirpath, "flapi.yaml")


def _spawn_server(binary: str, config_path: str, log_path: str) -> subprocess.Popen:
    return subprocess.Popen(
        [binary, "-c", config_path, "--no-telemetry"],
        cwd=os.path.dirname(config_path),
        stdout=open(log_path, "w"),
        stderr=subprocess.STDOUT,
    )


def _wait_for_server(proc: subprocess.Popen, base_url: str, log_path: str) -> bool:
    deadline = time.time() + 30
    while time.time() < deadline:
        if proc.poll() is not None:
            return False
        try:
            # Probe the root path, NOT /ping — /ping is the rate-limited
            # endpoint under test and the probe must not consume a slot.
            r = requests.get(f"{base_url}/", timeout=1)
            if r.status_code < 500:
                return True
        except requests.exceptions.RequestException:
            time.sleep(0.5)
    return False


def _maybe_skip_on_ddb_mismatch(log_path: str) -> None:
    with open(log_path) as f:
        log_text = f.read()
    if "core_functions_duckdb_cpp_init" in log_text and "unique_ptr that is NULL" in log_text:
        pytest.skip(
            "flapi could not boot: local DuckDB extension cache is "
            "incompatible with the in-tree DuckDB submodule. CI exercises this path."
        )
    raise RuntimeError(f"flapi failed to start. Log:\n{log_text}")


@pytest.fixture
def server_factory():
    """Yield a callable that starts a flapi server with a given key strategy."""
    binary = _flapi_binary()
    started: List[subprocess.Popen] = []
    tmpdirs: List[tempfile.TemporaryDirectory] = []

    def _start(key_strategy: str, with_auth: bool = False) -> Dict[str, str]:
        port = _free_port()
        tmp = tempfile.TemporaryDirectory(prefix="flapi_rl_")
        tmpdirs.append(tmp)
        config_path = _write_config(tmp.name, port, key_strategy, with_auth=with_auth)
        log_path = os.path.join(tmp.name, "server.log")
        proc = _spawn_server(binary, config_path, log_path)
        started.append(proc)
        base_url = f"http://127.0.0.1:{port}"
        if not _wait_for_server(proc, base_url, log_path):
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
            _maybe_skip_on_ddb_mismatch(log_path)
        return {"base_url": base_url}

    yield _start

    for proc in started:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
    for tmp in tmpdirs:
        tmp.cleanup()


def _hammer(base_url: str, token: str, attempts: int) -> List[int]:
    """Issue `attempts` GETs with the given Bearer token; return status codes."""
    codes: List[int] = []
    for _ in range(attempts):
        headers = {"Authorization": f"Bearer {token}"} if token else {}
        r = requests.get(f"{base_url}/ping", headers=headers, timeout=5)
        codes.append(r.status_code)
    return codes


@pytest.mark.standalone_server
class TestPerUserRateLimit:
    """End-to-end coverage for `rate-limit.key`."""

    def test_user_or_ip_isolates_two_authenticated_users_from_same_ip(self, server_factory):
        # With `key: user-or-ip` and auth enabled, two verified users sharing
        # localhost each get their own 2-request quota.
        server = server_factory("user-or-ip", with_auth=True)
        alice_tokens = [_make_jwt("alice", f"jti-a-{i}") for i in range(3)]
        bob_tokens = [_make_jwt("bob", f"jti-b-{i}") for i in range(3)]

        codes_a = [
            requests.get(
                f"{server['base_url']}/ping",
                headers={"Authorization": f"Bearer {tok}"},
                timeout=5,
            ).status_code
            for tok in alice_tokens
        ]
        codes_b = [
            requests.get(
                f"{server['base_url']}/ping",
                headers={"Authorization": f"Bearer {tok}"},
                timeout=5,
            ).status_code
            for tok in bob_tokens
        ]

        assert codes_a[:2] == [200, 200], f"alice's first two calls failed: {codes_a}"
        assert codes_a[2] == 429, f"alice's third call (rotated token) must hit shared bucket: {codes_a}"

        assert codes_b[:2] == [200, 200], f"bob's first two calls failed: {codes_b}"
        assert codes_b[2] == 429, f"bob's third call (rotated token) must hit shared bucket: {codes_b}"

    def test_user_strategy_shares_bucket_across_rotated_valid_jwts(self, server_factory):
        # #281: Rotating valid tokens (distinct jti/header) for the same verified
        # user MUST NOT mint fresh buckets under `key: user`.
        server = server_factory("user", with_auth=True)
        t1 = _make_jwt("alice", "rot-1", exp_offset=3600)
        t2 = _make_jwt("alice", "rot-2", exp_offset=7200)
        t3 = _make_jwt("alice", "rot-3", exp_offset=10800)

        r1 = requests.get(f"{server['base_url']}/ping", headers={"Authorization": f"Bearer {t1}"}, timeout=5)
        r2 = requests.get(f"{server['base_url']}/ping", headers={"Authorization": f"Bearer {t2}"}, timeout=5)
        r3 = requests.get(f"{server['base_url']}/ping", headers={"Authorization": f"Bearer {t3}"}, timeout=5)
        assert [r1.status_code, r2.status_code, r3.status_code] == [200, 200, 429]

        # Distinct verified user gets a separate bucket.
        r_bob = requests.get(
            f"{server['base_url']}/ping",
            headers={"Authorization": f"Bearer {_make_jwt('bob', 'bob-1')}"},
            timeout=5,
        )
        assert r_bob.status_code == 200

    def test_user_or_ip_falls_back_to_ip_when_unauthenticated_despite_raw_headers(self, server_factory):
        # #281: On an unauthenticated endpoint, varying raw Authorization headers
        # are NOT verified principals and must collapse onto the caller's IP bucket.
        server = server_factory("user-or-ip", with_auth=False)
        codes = [
            requests.get(
                f"{server['base_url']}/ping",
                headers={"Authorization": f"Bearer spoofed-{i}"},
                timeout=5,
            ).status_code
            for i in range(3)
        ]
        assert codes[:2] == [200, 200], codes
        assert codes[2] == 429, f"spoofed Authorization headers bypassed IP fallback: {codes}"

    def test_ip_strategy_pools_two_users_into_one_bucket(self, server_factory):
        # With the historic `key: ip` strategy, the same 4 requests share
        # ONE bucket because the IP is identical. The third request
        # (regardless of which user sent it) must be 429.
        server = server_factory("ip", with_auth=True)
        codes_a = _hammer(server["base_url"], _make_jwt("alice", "a-1"), attempts=2)
        codes_b = _hammer(server["base_url"], _make_jwt("bob", "b-1"), attempts=2)

        assert codes_a[0] != 429, f"alice's first call: {codes_a}"
        assert codes_a[1] != 429, f"alice's second call: {codes_a}"
        assert codes_b[0] == 429, (
            f"bob's first call should be limited (3rd overall) under ip strategy: {codes_b}"
        )
