"""End-to-end tests for Bearer JWT hardening (#281) on REST and MCP.

Covers:
  - Default `jwt-issuer` is `"flapi"` on REST (parity with MCP) when omitted.
  - Explicit `jwt-issuer: ""` disables `iss` matching rather than demanding `iss: ""`.
  - `allowed-audiences` enforced on REST and MCP (string or array `aud`).
  - `require-exp: true` rejects tokens missing `exp` on REST and MCP (default false allows).
  - REST Bearer makes `roles` optional and exposes `auth.email` in templates (parity with MCP).
"""

import base64
import hashlib
import hmac
import json
import os
import signal
import socket
import subprocess
import tempfile
import time
from typing import Any, Dict, List, Optional

import pytest
import requests


SECRET = "bearer-hardening-secret-long-enough-for-hs256"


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


def _b64url(data: bytes) -> str:
    return base64.urlsafe_b64encode(data).rstrip(b"=").decode("utf-8")


def _make_jwt(
    *,
    sub: Optional[str] = "alice",
    iss: Optional[str] = "flapi",
    aud: Optional[Any] = None,
    exp: Optional[int] = None,
    nbf: Optional[int] = None,
    iat: Optional[int] = None,
    roles: Optional[List[str]] = None,
    email: Optional[str] = None,
    secret: str = SECRET,
    alg: str = "HS256",
) -> str:
    header = {"alg": alg, "typ": "JWT"}
    payload: Dict[str, Any] = {}
    if sub is not None:
        payload["sub"] = sub
    if iss is not None:
        payload["iss"] = iss
    if aud is not None:
        payload["aud"] = aud
    if exp is not None:
        payload["exp"] = exp
    if nbf is not None:
        payload["nbf"] = nbf
    if iat is not None:
        payload["iat"] = iat
    if roles is not None:
        payload["roles"] = roles
    if email is not None:
        payload["email"] = email

    h_b64 = _b64url(json.dumps(header, separators=(",", ":")).encode("utf-8"))
    p_b64 = _b64url(json.dumps(payload, separators=(",", ":")).encode("utf-8"))
    if alg == "none":
        return f"{h_b64}.{p_b64}."
    digest = hashlib.sha384 if alg == "HS384" else (hashlib.sha512 if alg == "HS512" else hashlib.sha256)
    sig = hmac.new(secret.encode("utf-8"), f"{h_b64}.{p_b64}".encode("utf-8"), digest).digest()
    return f"{h_b64}.{p_b64}.{_b64url(sig)}"


def _write(path: str, content: str) -> None:
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w") as f:
        f.write(content)


@pytest.fixture(scope="module")
def bearer_server():
    tmp = tempfile.mkdtemp(prefix="flapi_bearer_hardening_")
    port = _free_port()
    sqls = os.path.join(tmp, "sqls")

    _write(
        os.path.join(tmp, "flapi.yaml"),
        f"project-name: bearer-hardening\n"
        f"http-port: {port}\n"
        f"template:\n  path: ./sqls\n"
        f"connections:\n  inmem:\n    properties:\n      database: ':memory:'\n"
        f"mcp:\n"
        f"  enabled: true\n"
        f"  auth:\n"
        f"    enabled: true\n"
        f"    type: bearer\n"
        f"    jwt-secret: {SECRET}\n"
        f"    allowed-audiences: [mcp-api, mcp-alt]\n"
        f"    require-exp: true\n",
    )

    _write(
        os.path.join(sqls, "whoami.sql"),
        "SELECT '{{{ auth.username }}}' AS username, '{{{ auth.email }}}' AS email\n",
    )

    _write(
        os.path.join(sqls, "default_iss.yaml"),
        f"url-path: /default-iss\nmethod: GET\ntemplate-source: whoami.sql\nconnection: [inmem]\n"
        f"auth:\n  enabled: true\n  type: bearer\n  jwt-secret: {SECRET}\n",
    )

    _write(
        os.path.join(sqls, "empty_iss.yaml"),
        f"url-path: /empty-iss\nmethod: GET\ntemplate-source: whoami.sql\nconnection: [inmem]\n"
        f"auth:\n  enabled: true\n  type: bearer\n  jwt-secret: {SECRET}\n  jwt-issuer: ''\n",
    )

    _write(
        os.path.join(sqls, "strict.yaml"),
        f"url-path: /strict\nmethod: GET\ntemplate-source: whoami.sql\nconnection: [inmem]\n"
        f"auth:\n  enabled: true\n  type: bearer\n  jwt-secret: {SECRET}\n"
        f"  jwt-issuer: strict-iss\n  allowed-audiences: [api-a, api-b]\n  require-exp: true\n"
        f"mcp-tool:\n  name: strict_whoami\n  description: Echo auth context\n  allowed-roles: [analyst]\n",
    )

    log_path = os.path.join(tmp, "server.log")
    env = {**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"}
    proc = subprocess.Popen(
        [_flapi_binary(), "-c", os.path.join(tmp, "flapi.yaml"), "-p", str(port), "--no-telemetry"],
        cwd=tmp,
        stdout=open(log_path, "w"),
        stderr=subprocess.STDOUT,
        env=env,
        preexec_fn=os.setsid,
    )
    base_url = f"http://127.0.0.1:{port}"
    deadline = time.time() + 60
    try:
        while True:
            if proc.poll() is not None or time.time() > deadline:
                pytest.fail(f"flapi did not start:\n{open(log_path).read()[-3000:]}")
            try:
                if requests.get(f"{base_url}/health/live", timeout=2).status_code == 200:
                    break
            except requests.RequestException:
                pass
            time.sleep(0.2)
        yield {"base_url": base_url, "log_path": log_path}
    finally:
        try:
            os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
        except ProcessLookupError:
            pass
        proc.wait(timeout=30)


def _get(server, path: str, token: str):
    return requests.get(
        f"{server['base_url']}{path}",
        headers={"Authorization": f"Bearer {token}"},
        timeout=10,
    )


def _mcp_call(server, tool_name: str, token: str):
    return requests.post(
        f"{server['base_url']}/mcp/jsonrpc",
        headers={"Authorization": f"Bearer {token}", "Content-Type": "application/json"},
        json={
            "jsonrpc": "2.0",
            "id": 1,
            "method": "tools/call",
            "params": {"name": tool_name, "arguments": {}},
        },
        timeout=10,
    )


@pytest.mark.standalone_server
class TestJwtBearerHardening:
    def test_rest_default_issuer_matches_flapi_and_rejects_mismatch(self, bearer_server):
        ok = _get(bearer_server, "/default-iss", _make_jwt(iss="flapi"))
        assert ok.status_code == 200, ok.text

        bad = _get(bearer_server, "/default-iss", _make_jwt(iss="wrong-issuer"))
        assert bad.status_code == 401, bad.text

    def test_rest_explicit_empty_issuer_accepts_any_or_missing_issuer(self, bearer_server):
        r1 = _get(bearer_server, "/empty-iss", _make_jwt(iss="external-idp"))
        assert r1.status_code == 200, r1.text

        r2 = _get(bearer_server, "/empty-iss", _make_jwt(iss=None))
        assert r2.status_code == 200, r2.text

    def test_rest_optional_roles_and_email_template_context(self, bearer_server):
        token = _make_jwt(iss="flapi", sub="alice", email="alice@acme.test", roles=None)
        r = _get(bearer_server, "/default-iss", token)
        assert r.status_code == 200, r.text
        row = r.json()["data"][0]
        assert row["username"] == "alice"
        assert row["email"] == "alice@acme.test"

    def test_rest_allowed_audiences_and_require_exp(self, bearer_server):
        future = int(time.time()) + 3600

        # Valid string aud + exp
        ok1 = _get(bearer_server, "/strict", _make_jwt(iss="strict-iss", aud="api-b", exp=future))
        assert ok1.status_code == 200, ok1.text

        # Valid array aud + exp
        ok2 = _get(
            bearer_server,
            "/strict",
            _make_jwt(iss="strict-iss", aud=["other", "api-a"], exp=future),
        )
        assert ok2.status_code == 200, ok2.text

        # Missing aud -> 401
        no_aud = _get(bearer_server, "/strict", _make_jwt(iss="strict-iss", aud=None, exp=future))
        assert no_aud.status_code == 401, no_aud.text

        # Wrong aud -> 401
        bad_aud = _get(bearer_server, "/strict", _make_jwt(iss="strict-iss", aud="api-c", exp=future))
        assert bad_aud.status_code == 401, bad_aud.text

        # Missing exp with require-exp: true -> 401
        no_exp = _get(bearer_server, "/strict", _make_jwt(iss="strict-iss", aud="api-a", exp=None))
        assert no_exp.status_code == 401, no_exp.text

    def test_mcp_allowed_audiences_and_require_exp(self, bearer_server):
        future = int(time.time()) + 3600

        ok = _mcp_call(
            bearer_server,
            "strict_whoami",
            _make_jwt(iss="flapi", aud="mcp-alt", exp=future, roles=["analyst"], email="a@mcp.test"),
        )
        assert ok.status_code == 200, ok.text
        assert "a@mcp.test" in ok.text

        bad_aud = _mcp_call(
            bearer_server,
            "strict_whoami",
            _make_jwt(iss="flapi", aud="wrong-aud", exp=future, roles=["analyst"]),
        )
        assert bad_aud.status_code == 401, bad_aud.text

        no_exp = _mcp_call(
            bearer_server,
            "strict_whoami",
            _make_jwt(iss="flapi", aud="mcp-api", exp=None, roles=["analyst"]),
        )
        assert no_exp.status_code == 401, no_exp.text

    def test_rest_and_mcp_reject_alg_confusion_expired_future_nbf_iat_empty_sub_and_emit_www_authenticate(
        self, bearer_server
    ):
        now = int(time.time())

        # Missing Authorization header -> bare Bearer realm="flAPI"
        no_hdr = requests.get(f"{bearer_server['base_url']}/default-iss", timeout=10)
        assert no_hdr.status_code == 401
        assert no_hdr.headers.get("WWW-Authenticate") == 'Bearer realm="flAPI"'

        bad_tokens = [
            _make_jwt(alg="none", exp=now + 3600),
            _make_jwt(alg="HS384", exp=now + 3600),
            _make_jwt(alg="HS512", exp=now + 3600),
            _make_jwt(exp=now - 600),
            _make_jwt(nbf=now + 600, exp=now + 1200),
            _make_jwt(iat=now + 600, exp=now + 1200),
            _make_jwt(sub="", exp=now + 3600),
        ]
        for tok in bad_tokens:
            r = _get(bearer_server, "/default-iss", tok)
            assert r.status_code == 401, r.text
            assert 'error="invalid_token"' in r.headers.get("WWW-Authenticate", ""), dict(r.headers)

        # Also verify MCP rejects expired / future nbf / alg none / empty sub
        for tok in (
            _make_jwt(alg="none", aud="mcp-api", exp=now + 3600, roles=["analyst"]),
            _make_jwt(aud="mcp-api", exp=now - 600, roles=["analyst"]),
            _make_jwt(aud="mcp-api", nbf=now + 600, exp=now + 1200, roles=["analyst"]),
            _make_jwt(sub="", aud="mcp-api", exp=now + 3600, roles=["analyst"]),
        ):
            r = _mcp_call(bearer_server, "strict_whoami", tok)
            assert r.status_code == 401, r.text
