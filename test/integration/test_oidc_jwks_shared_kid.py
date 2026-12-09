"""OIDC: picking the JWKS key by `kid` AND by the token's `alg`.

RFC 7517 section 4.5 allows keys of different types to share a `kid` (an IdP
rolling from RSA to EC may publish both under one id). flAPI returned the first
key whose `kid` matched and then refused the token when that key did not fit
the `alg`, so depending on the order of the JWKS, valid ES256 or RS256 tokens
got 401.

Now the key is the one whose `kid` matches AND which fits the `alg`. When more
than one key fits, the token is refused rather than verified against a guess.

The issuer here is a small HTTP server on 127.0.0.1 serving a discovery
document and a JWKS built from real keys (the same pattern as
test_oidc_e2e.py); flapi is the real binary.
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
from cryptography.hazmat.primitives.asymmetric import ec, padding, rsa
from cryptography.hazmat.primitives.asymmetric.utils import decode_dss_signature

from otel_helpers import flapi_binary, free_port

pytestmark = pytest.mark.standalone_server

AUDIENCE = "flapi-api"


def _b64url(raw: bytes) -> str:
    return base64.urlsafe_b64encode(raw).rstrip(b"=").decode()


def _uint(value: int, width: int = 0) -> str:
    width = width or (value.bit_length() + 7) // 8
    return _b64url(value.to_bytes(width, "big"))


class RsaKey:
    alg = "RS256"

    def __init__(self, kid):
        self.kid = kid
        self.private = rsa.generate_private_key(public_exponent=65537, key_size=2048)

    def jwk(self):
        n = self.private.public_key().public_numbers()
        return {"kty": "RSA", "use": "sig", "kid": self.kid, "n": _uint(n.n), "e": _uint(n.e)}

    def sign(self, data: bytes) -> bytes:
        return self.private.sign(data, padding.PKCS1v15(), hashes.SHA256())


class EcKey:
    alg = "ES256"

    def __init__(self, kid):
        self.kid = kid
        self.private = ec.generate_private_key(ec.SECP256R1())

    def jwk(self):
        n = self.private.public_key().public_numbers()
        return {"kty": "EC", "use": "sig", "kid": self.kid, "crv": "P-256",
                "x": _uint(n.x, 32), "y": _uint(n.y, 32)}

    def sign(self, data: bytes) -> bytes:
        r, s = decode_dss_signature(self.private.sign(data, ec.ECDSA(hashes.SHA256())))
        return r.to_bytes(32, "big") + s.to_bytes(32, "big")


class Issuer:
    def __init__(self):
        self.port = free_port()
        self.url = f"http://127.0.0.1:{self.port}"
        # Same kid, RSA listed first / EC listed first / two EC keys.
        self.rsa_first = (RsaKey("shared-a"), EcKey("shared-a"))
        self.ec_first = (EcKey("shared-b"), RsaKey("shared-b"))
        self.twins = (EcKey("dup"), EcKey("dup"))
        self.keys = [*self.rsa_first, *self.ec_first, *self.twins]
        self.discovery_fetches = 0
        issuer = self

        class Handler(http.server.BaseHTTPRequestHandler):
            def do_GET(self):  # noqa: N802
                if self.path == "/.well-known/openid-configuration":
                    issuer.discovery_fetches += 1
                    time.sleep(0.2)  # widen the window concurrent first requests race in
                    body = {"issuer": issuer.url, "jwks_uri": f"{issuer.url}/jwks",
                            "authorization_endpoint": f"{issuer.url}/authorize",
                            "token_endpoint": f"{issuer.url}/token",
                            "response_types_supported": ["code"],
                            "subject_types_supported": ["public"],
                            "id_token_signing_alg_values_supported": ["RS256", "ES256"]}
                elif self.path == "/jwks":
                    body = {"keys": [k.jwk() for k in issuer.keys]}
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

    def token(self, key, sub="alice") -> str:
        now = int(time.time())
        claims = {"iss": self.url, "aud": AUDIENCE, "sub": sub, "iat": now, "exp": now + 600}
        header = {"alg": key.alg, "typ": "JWT", "kid": key.kid}
        signing_input = (_b64url(json.dumps(header, separators=(",", ":")).encode()) + "." +
                         _b64url(json.dumps(claims, separators=(",", ":")).encode()))
        return signing_input + "." + _b64url(key.sign(signing_input.encode()))


class Flapi:
    def __init__(self, issuer: Issuer):
        self.tmp = tempfile.mkdtemp(prefix="flapi_oidc_kid_")
        self.port = free_port()
        self.base = f"http://127.0.0.1:{self.port}"
        self.log_path = os.path.join(self.tmp, "server.log")
        os.makedirs(os.path.join(self.tmp, "sqls"))
        with open(os.path.join(self.tmp, "sqls", "whoami.yaml"), "w") as f:
            f.write("url-path: /whoami\ntemplate-source: whoami.sql\nconnection: [inmem]\n")
        with open(os.path.join(self.tmp, "sqls", "whoami.sql"), "w") as f:
            f.write("SELECT '{{{ auth.username }}}' AS who\n")
        with open(os.path.join(self.tmp, "flapi.yaml"), "w") as f:
            f.write("project-name: oidc-kid\ntemplate:\n  path: ./sqls\n"
                    "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n"
                    "auth:\n  enabled: true\n  type: oidc\n  oidc:\n"
                    f"    issuer-url: {issuer.url}\n    client-id: flapi\n"
                    f"    allowed-audiences: [{AUDIENCE}]\n")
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

    def get(self, token):
        return requests.get(f"{self.base}/whoami", timeout=15,
                            headers={"Authorization": f"Bearer {token}"})


@pytest.fixture(scope="module")
def issuer():
    idp = Issuer()
    yield idp
    idp.stop()


@pytest.fixture(scope="module")
def server(issuer):
    srv = Flapi(issuer)
    yield srv
    srv.stop()


@pytest.mark.parametrize("order", ["rsa_first", "ec_first"])
@pytest.mark.parametrize("alg", ["RS256", "ES256"])
def test_rsa_and_ec_keys_sharing_a_kid_both_verify(server, issuer, order, alg):
    key = next(k for k in getattr(issuer, order) if k.alg == alg)
    r = server.get(issuer.token(key, sub=f"{order}-{alg}"))
    assert r.status_code == 200, f"{r.status_code} {r.text[:200]}\n{server.log()[-2000:]}"
    body = r.json()
    rows = body["data"] if isinstance(body, dict) else body
    assert rows[0]["who"] == f"{order}-{alg}", body


@pytest.mark.parametrize("which", [0, 1])
def test_two_keys_that_both_fit_are_refused_not_guessed(server, issuer, which):
    mark = len(server.log())
    r = server.get(issuer.token(issuer.twins[which]))
    assert r.status_code == 401, r.text[:200]
    assert ("OIDC error: JWKS has 2 keys with kid 'dup' that fit ES256; "
            "refusing the token rather than guessing") in server.log()[mark:], server.log()[-2000:]


def test_an_alg_no_key_with_that_kid_fits_is_refused(server, issuer):
    # RS256 under the kid of the two EC twins.
    mark = len(server.log())
    imposter = RsaKey("dup")
    r = server.get(issuer.token(imposter))
    assert r.status_code == 401, r.text[:200]
    assert "OIDC error: JWT alg 'RS256' does not match JWKS key 'dup'" in server.log()[mark:], \
        server.log()[-2000:]


def test_concurrent_first_requests_share_one_discovery(issuer):
    """#289: the first requests ran discovery unsynchronised on several threads."""
    from concurrent.futures import ThreadPoolExecutor
    srv = Flapi(issuer)
    try:
        before = issuer.discovery_fetches
        key = issuer.ec_first[0]
        tokens = [issuer.token(key, sub=f"c{i}") for i in range(16)]
        with ThreadPoolExecutor(max_workers=16) as pool:
            codes = list(pool.map(lambda t: srv.get(t).status_code, tokens))
        assert codes == [200] * 16, f"{codes}\n{srv.log()[-2000:]}"
        assert issuer.discovery_fetches - before == 1, issuer.discovery_fetches - before
    finally:
        srv.stop()
