"""OIDC: every endpoint validates tokens with its own settings (#293).

flapi keeps one OIDCAuthHandler per OIDC configuration (OIDCHandlerRegistry,
one in AuthMiddleware for REST and one in MCPAuthHandler for MCP). The
registry was keyed by `issuer_url:client_id` only, so two endpoints with the
same issuer and client but different `allowed-audiences` or `role-claim-path`
shared whichever handler the first request created:

- endpoint A allows audience `aud-a`, endpoint B only `aud-b`. After a request
  to A, B validated with A's audience list and accepted a token minted for A.
- A reads roles from `realm_access.roles`, B from
  `resource_access.flapi.roles`. After a request to A, B read A's path.

Each scenario runs on a fresh server and in both orders, because the first
request decided which settings won. The discovery document is still fetched
once per issuer: handlers for different settings share the issuer's discovery
and JWKS caches.

The issuer is a small HTTP server on 127.0.0.1 with a real EC key (the pattern
of test_oidc_jwks_shared_kid.py); flapi is the real binary.
"""
import base64
import http.server
import json
import os
import signal
import subprocess
import tempfile
import threading
import time

import pytest
import requests
from cryptography.hazmat.primitives import hashes
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import decode_dss_signature

from otel_helpers import flapi_binary, free_port

pytestmark = pytest.mark.standalone_server

CLIENT_ID = "flapi"
REALM_PATH = "realm_access.roles"
CLIENT_PATH = "resource_access.flapi.roles"


def _b64url(raw: bytes) -> str:
    return base64.urlsafe_b64encode(raw).rstrip(b"=").decode()


class Issuer:
    def __init__(self):
        self.port = free_port()
        self.url = f"http://127.0.0.1:{self.port}"
        self.kid = "k1"
        self.key = ec.generate_private_key(ec.SECP256R1())
        self.discovery_fetches = 0
        self._lock = threading.Lock()
        issuer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):  # noqa: N802
                if self.path == "/.well-known/openid-configuration":
                    with issuer._lock:
                        issuer.discovery_fetches += 1
                    body = {"issuer": issuer.url, "jwks_uri": f"{issuer.url}/jwks",
                            "authorization_endpoint": f"{issuer.url}/authorize",
                            "token_endpoint": f"{issuer.url}/token",
                            "response_types_supported": ["code"],
                            "subject_types_supported": ["public"],
                            "id_token_signing_alg_values_supported": ["ES256"]}
                elif self.path == "/jwks":
                    n = issuer.key.public_key().public_numbers()
                    body = {"keys": [{"kty": "EC", "use": "sig", "kid": issuer.kid,
                                      "crv": "P-256", "x": _b64url(n.x.to_bytes(32, "big")),
                                      "y": _b64url(n.y.to_bytes(32, "big"))}]}
                else:
                    self.send_error(404)
                    return
                raw = json.dumps(body).encode()
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(raw)))
                self.end_headers()
                self.wfile.write(raw)

            def log_message(self, *args):
                pass

        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", self.port), Handler)
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()

    def stop(self):
        self.httpd.shutdown()
        self.httpd.server_close()

    def token(self, aud, realm_roles=(), client_roles=(), sub="alice") -> str:
        now = int(time.time())
        claims = {"iss": self.url, "aud": list(aud), "sub": sub, "iat": now, "exp": now + 600,
                  "realm_access": {"roles": list(realm_roles)},
                  "resource_access": {CLIENT_ID: {"roles": list(client_roles)}}}
        header = {"alg": "ES256", "typ": "JWT", "kid": self.kid}
        signing_input = (_b64url(json.dumps(header, separators=(",", ":")).encode()) + "." +
                         _b64url(json.dumps(claims, separators=(",", ":")).encode()))
        r, s = decode_dss_signature(self.key.sign(signing_input.encode(),
                                                  ec.ECDSA(hashes.SHA256())))
        return signing_input + "." + _b64url(r.to_bytes(32, "big") + s.to_bytes(32, "big"))


def _oidc_block(issuer, audience, role_path, indent):
    pad = " " * indent
    return (f"{pad}issuer-url: {issuer.url}\n{pad}client-id: {CLIENT_ID}\n"
            f"{pad}allowed-audiences: [{audience}]\n{pad}role-claim-path: {role_path}\n")


class Flapi:
    """A flapi with endpoints /ep-a and /ep-b, each with its own `auth.oidc` block.

    `mcp` additionally makes /ep-a the MCP tool `whoami` and turns on MCP OIDC
    auth with its own settings (`mcp_audience`, `mcp_role_path`).
    """

    def __init__(self, issuer, endpoints, mcp=None):
        self.tmp = tempfile.mkdtemp(prefix="flapi_oidc_293_")
        self.port = free_port()
        self.base = f"http://127.0.0.1:{self.port}"
        self.log_path = os.path.join(self.tmp, "server.log")
        sqls = os.path.join(self.tmp, "sqls")
        os.makedirs(sqls)
        with open(os.path.join(sqls, "whoami.sql"), "w") as f:
            f.write("SELECT '{{{ auth.username }}}' AS who\n")
        for name, (audience, role_path) in endpoints.items():
            with open(os.path.join(sqls, f"{name}.yaml"), "w") as f:
                f.write(f"url-path: /{name}\ntemplate-source: whoami.sql\nconnection: [inmem]\n"
                        "auth:\n  enabled: true\n  type: oidc\n  roles: [reader]\n  oidc:\n"
                        + _oidc_block(issuer, audience, role_path, 4))
                if mcp and name == "ep-a":
                    f.write("mcp-tool:\n  name: whoami\n  description: Shows the caller.\n"
                            "  allowed-roles: [reader]\n")
        with open(os.path.join(self.tmp, "flapi.yaml"), "w") as f:
            f.write("project-name: oidc-293\ntemplate:\n  path: ./sqls\n"
                    "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n")
            if mcp:
                audience, role_path = mcp
                f.write("mcp:\n  enabled: true\n  auth:\n    enabled: true\n    type: oidc\n"
                        "    oidc:\n" + _oidc_block(issuer, audience, role_path, 6))
        self.proc = subprocess.Popen(
            [flapi_binary(), "-c", os.path.join(self.tmp, "flapi.yaml"), "-p", str(self.port),
             "--log-level", "debug"],
            stdout=open(self.log_path, "w"), stderr=subprocess.STDOUT, cwd=self.tmp,
            env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"}, preexec_fn=os.setsid)
        deadline = time.time() + 90
        while time.time() < deadline and self.proc.poll() is None:
            try:
                if requests.get(f"{self.base}/health/live", timeout=2).ok:
                    return
            except requests.RequestException:
                pass
            time.sleep(0.2)
        self.stop()
        pytest.fail(f"flapi did not start:\n{self.log()[-3000:]}")

    def log(self):
        with open(self.log_path) as f:
            return f.read()

    def stop(self):
        try:
            os.killpg(os.getpgid(self.proc.pid), signal.SIGKILL)
        except ProcessLookupError:
            pass
        self.proc.wait(timeout=30)

    def rest(self, endpoint, token):
        """The HTTP status of GET /<endpoint> with `token`."""
        r = requests.get(f"{self.base}/{endpoint}", timeout=15,
                         headers={"Authorization": f"Bearer {token}"})
        if r.status_code == 200:
            rows = r.json()["data"] if isinstance(r.json(), dict) else r.json()
            assert rows[0]["who"] == "alice", r.text
        return r.status_code

    def mcp(self, token):
        """'ok', or the HTTP status of a refusal: 401 token refused, 403 role missing."""
        r = requests.post(f"{self.base}/mcp/jsonrpc", timeout=15,
                          headers={"Authorization": f"Bearer {token}",
                                   "Content-Type": "application/json"},
                          json={"jsonrpc": "2.0", "id": 1, "method": "tools/call",
                                "params": {"name": "whoami", "arguments": {}}})
        if r.status_code != 200:
            return r.status_code
        body = r.json()
        assert "error" not in body and not body["result"].get("isError"), body
        return "ok"


@pytest.fixture(scope="module")
def issuer():
    idp = Issuer()
    yield idp
    idp.stop()


def _run_in_order(checks, first):
    """Runs the (surface, call, expected) checks, those of surface `first` first.

    Returns the mismatches as text, so one failure shows them all.
    """
    ordered = sorted(checks, key=lambda c: c[0] != first)
    wrong = []
    for surface, call, expected, what in ordered:
        got = call()
        if got != expected:
            wrong.append(f"{surface}: {what}: expected {expected}, got {got}")
    return wrong


@pytest.mark.parametrize("first", ["ep-a", "ep-b"])
def test_rest_endpoints_sharing_issuer_and_client_apply_their_own_settings(issuer, first):
    srv = Flapi(issuer, {"ep-a": ("aud-a", REALM_PATH), "ep-b": ("aud-b", CLIENT_PATH)})
    try:
        both_roles = dict(realm_roles=["reader"], client_roles=["reader"])
        for_a = issuer.token(["aud-a"], **both_roles)
        for_b = issuer.token(["aud-b"], **both_roles)
        realm_reader = issuer.token(["aud-a", "aud-b"], realm_roles=["reader"])
        client_reader = issuer.token(["aud-a", "aud-b"], client_roles=["reader"])
        before = issuer.discovery_fetches
        checks = [
            ("ep-a", lambda: srv.rest("ep-a", for_a), 200, "token for aud-a"),
            ("ep-a", lambda: srv.rest("ep-a", for_b), 401, "token for aud-b only"),
            ("ep-a", lambda: srv.rest("ep-a", realm_reader), 200, "reader in realm_access"),
            ("ep-a", lambda: srv.rest("ep-a", client_reader), 403, "reader only in resource_access"),
            ("ep-b", lambda: srv.rest("ep-b", for_b), 200, "token for aud-b"),
            ("ep-b", lambda: srv.rest("ep-b", for_a), 401, "token for aud-a only"),
            ("ep-b", lambda: srv.rest("ep-b", client_reader), 200, "reader in resource_access"),
            ("ep-b", lambda: srv.rest("ep-b", realm_reader), 403, "reader only in realm_access"),
        ]
        wrong = _run_in_order(checks, first)
        assert not wrong, "\n".join(wrong) + "\n" + srv.log()[-2000:]
        # Different settings, one issuer: discovery is still fetched once.
        assert issuer.discovery_fetches - before == 1
    finally:
        srv.stop()


@pytest.mark.parametrize("first", ["rest", "mcp"])
def test_mcp_and_rest_sharing_issuer_and_client_apply_their_own_settings(issuer, first):
    """MCP has one OIDC configuration (`mcp.auth.oidc`) and its own registry,
    so it did not share a handler with REST before the fix either; this keeps
    it that way (a registry shared between the two would fail here)."""
    srv = Flapi(issuer, {"ep-a": ("aud-a", REALM_PATH)}, mcp=("aud-b", CLIENT_PATH))
    try:
        both_roles = dict(realm_roles=["reader"], client_roles=["reader"])
        for_a = issuer.token(["aud-a"], **both_roles)
        for_b = issuer.token(["aud-b"], **both_roles)
        realm_reader = issuer.token(["aud-a", "aud-b"], realm_roles=["reader"])
        client_reader = issuer.token(["aud-a", "aud-b"], client_roles=["reader"])
        checks = [
            ("rest", lambda: srv.rest("ep-a", for_a), 200, "token for aud-a"),
            ("rest", lambda: srv.rest("ep-a", for_b), 401, "token for aud-b only"),
            ("rest", lambda: srv.rest("ep-a", realm_reader), 200, "reader in realm_access"),
            ("rest", lambda: srv.rest("ep-a", client_reader), 403, "reader only in resource_access"),
            ("mcp", lambda: srv.mcp(for_b), "ok", "token for aud-b"),
            ("mcp", lambda: srv.mcp(for_a), 401, "token for aud-a only"),
            ("mcp", lambda: srv.mcp(client_reader), "ok", "reader in resource_access"),
            ("mcp", lambda: srv.mcp(realm_reader), 403, "reader only in realm_access"),
        ]
        wrong = _run_in_order(checks, first)
        assert not wrong, "\n".join(wrong) + "\n" + srv.log()[-2000:]
    finally:
        srv.stop()
