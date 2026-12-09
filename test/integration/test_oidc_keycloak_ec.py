"""OIDC against a real Keycloak that signs with EC keys (ES256, ES384) and RSA.

flAPI's JWKS handling only knew RSA: `OIDCJWKSManager::parseJWKSResponse`
skipped every key whose `kty` was not RSA, and `verifySignature` only mapped
RS256/384/512 to a digest. An identity provider that signs with ECDSA - which
Keycloak, Okta, Auth0 and Entra can all be configured to do - therefore got
every token refused ("Key not found in JWKS").

This runs a real Keycloak (docker compose, `keycloak/`), whose realm has an
RSA, a P-256 and a P-384 signing key and one client per algorithm, and a real
flapi binary with `auth: {type: oidc}` for REST and MCP. Tokens come from
Keycloak's token endpoint (password grant for user `alice`); nothing is mocked.

The refusals matter as much as the acceptances: the algorithm allowlist is
explicit (RS256, RS384, RS512, ES256, ES384). `none` and HS* (HMAC with the
public key as the secret - the classic algorithm-confusion attack) are refused
before any key is looked up, and an algorithm that does not fit the key the
`kid` names (ES256 claimed for an RSA key, RS256 for an EC key, ES384 for a
P-256 key) is refused too.

Docker is required. Locally the module is skipped without it; on CI
(`CI=true`) a missing docker is a failure, not a skip.
"""
import base64
import json
import os
import shutil
import signal
import subprocess
import tempfile
import time
import uuid

import pytest
import requests
from cryptography.hazmat.primitives import hashes, hmac
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.asymmetric.utils import (
    decode_dss_signature,
    encode_dss_signature,
)

from otel_helpers import flapi_binary, free_port

pytestmark = pytest.mark.standalone_server

HERE = os.path.dirname(os.path.abspath(__file__))
COMPOSE_DIR = os.path.join(HERE, "keycloak")
REALM = "flapi-test"
AUDIENCE = "flapi-api"
ALLOWED = "RS256, RS384, RS512, ES256, ES384"


def _b64url(raw: bytes) -> str:
    return base64.urlsafe_b64encode(raw).rstrip(b"=").decode()


def _unb64url(text: str) -> bytes:
    return base64.urlsafe_b64decode(text + "=" * (-len(text) % 4))


def _segments(token: str):
    head, payload, sig = token.split(".")
    return json.loads(_unb64url(head)), json.loads(_unb64url(payload)), sig


def _encode(header: dict, claims: dict) -> str:
    return (_b64url(json.dumps(header, separators=(",", ":")).encode()) + "." +
            _b64url(json.dumps(claims, separators=(",", ":")).encode()))


def _docker_available() -> bool:
    if not shutil.which("docker"):
        return False
    return subprocess.run(["docker", "info"], capture_output=True).returncode == 0


class Keycloak:
    """The compose file in keycloak/, on a free port, under a unique project name."""

    def __init__(self):
        self.port = free_port()
        self.project = f"flapi-kc-{uuid.uuid4().hex[:8]}"
        self.issuer = f"http://127.0.0.1:{self.port}/realms/{REALM}"
        self.env = {**os.environ, "KEYCLOAK_PORT": str(self.port)}

    def _compose(self, *args, check=True):
        return subprocess.run(["docker", "compose", "-p", self.project, *args],
                              cwd=COMPOSE_DIR, env=self.env, capture_output=True,
                              text=True, check=check, timeout=600)

    def start(self):
        self._compose("up", "-d")
        deadline = time.time() + 240
        url = f"{self.issuer}/.well-known/openid-configuration"
        while time.time() < deadline:
            try:
                if requests.get(url, timeout=2).status_code == 200:
                    return self
            except requests.RequestException:
                pass
            time.sleep(1)
        logs = self._compose("logs", "--tail", "80", check=False).stdout
        self.stop()
        pytest.fail(f"Keycloak did not come up on {self.port}:\n{logs}")

    def stop(self):
        self._compose("down", "-v", "--remove-orphans", check=False)

    def token(self, client_id: str) -> str:
        r = requests.post(f"{self.issuer}/protocol/openid-connect/token", timeout=15, data={
            "grant_type": "password", "client_id": client_id,
            "client_secret": f"{client_id}-secret",
            "username": "alice", "password": "secret", "scope": "openid"})
        assert r.status_code == 200, r.text
        return r.json()["access_token"]

    def jwks(self) -> dict:
        r = requests.get(f"{self.issuer}/protocol/openid-connect/certs", timeout=15)
        r.raise_for_status()
        return r.json()

    def kid_for(self, alg: str) -> str:
        for key in self.jwks()["keys"]:
            if key.get("alg") == alg and key.get("use", "sig") == "sig":
                return key["kid"]
        raise AssertionError(f"Keycloak publishes no {alg} key")


class FlapiServer:
    def __init__(self, issuer: str):
        self.tmp = tempfile.mkdtemp(prefix="flapi_oidc_kc_")
        self.port = free_port()
        self.base_url = f"http://127.0.0.1:{self.port}"
        self.log_path = os.path.join(self.tmp, "server.log")
        oidc = (f"    issuer-url: {issuer}\n"
                f"    client-id: flapi-es256\n"
                f"    allowed-audiences: [{AUDIENCE}]\n"
                f"    username-claim: preferred_username\n"
                f"    role-claim-path: realm_access.roles\n")
        sqls = os.path.join(self.tmp, "sqls")
        os.makedirs(sqls)
        with open(os.path.join(sqls, "whoami.yaml"), "w") as f:
            f.write("url-path: /whoami\nmethod: GET\n"
                    "template-source: whoami.sql\nconnection: [inmem]\n"
                    "mcp-tool:\n  name: whoami\n  description: Shows the caller.\n"
                    "  allowed-roles: [analyst]\n")
        with open(os.path.join(sqls, "whoami.sql"), "w") as f:
            f.write("SELECT '{{{ auth.username }}}' AS who, "
                    "'{{{ auth.roles }}}' AS roles\n")
        with open(os.path.join(self.tmp, "flapi.yaml"), "w") as f:
            f.write("project-name: oidc-keycloak-ec\n"
                    "project-description: OIDC against a real Keycloak with EC keys\n"
                    f"http-port: {self.port}\n"
                    "template:\n  path: ./sqls\n"
                    "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n"
                    "auth:\n  enabled: true\n  type: oidc\n  oidc:\n" + oidc +
                    "mcp:\n  enabled: true\n  auth:\n    enabled: true\n    type: oidc\n"
                    "    oidc:\n" + "\n".join("  " + line for line in oidc.splitlines()) + "\n")
        self.proc = None

    def start(self):
        env = {**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"}
        self.proc = subprocess.Popen(
            [flapi_binary(), "-c", os.path.join(self.tmp, "flapi.yaml"),
             "-p", str(self.port), "--log-level", "debug"],
            stdout=open(self.log_path, "w"), stderr=subprocess.STDOUT,
            cwd=self.tmp, env=env, preexec_fn=os.setsid)
        deadline = time.time() + 90
        while time.time() < deadline:
            if self.proc.poll() is not None:
                break
            try:
                if requests.get(f"{self.base_url}/health/live", timeout=2).status_code == 200:
                    return self
            except requests.RequestException:
                pass
            time.sleep(0.2)
        pytest.fail(f"flapi did not start:\n{self.log()[-3000:]}")

    def stop(self):
        if self.proc:
            try:
                os.killpg(os.getpgid(self.proc.pid), signal.SIGKILL)
            except ProcessLookupError:
                pass
            self.proc.wait(timeout=30)

    def log(self) -> str:
        with open(self.log_path) as f:
            return f.read()

    def get(self, token=None):
        headers = {"Authorization": f"Bearer {token}"} if token else {}
        return requests.get(f"{self.base_url}/whoami", headers=headers, timeout=15)

    def mcp(self, method, params, token=None):
        headers = {"Content-Type": "application/json"}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        return requests.post(f"{self.base_url}/mcp/jsonrpc", headers=headers, timeout=15,
                             json={"jsonrpc": "2.0", "id": 1, "method": method, "params": params})

    def refused_with(self, token: str, expected_log: str):
        """401 with the RFC 6750 invalid_token challenge, and the reason in the log."""
        mark = len(self.log())
        r = self.get(token)
        assert r.status_code == 401, f"{r.status_code} {r.text[:200]}"
        assert 'error="invalid_token"' in r.headers.get("WWW-Authenticate", ""), r.headers
        assert r.json()["error"] == "Unauthorized", r.text
        new_log = self.log()[mark:]
        assert f"OIDC error: {expected_log}" in new_log, new_log[-2000:]


@pytest.fixture(scope="module")
def keycloak():
    if not _docker_available():
        if os.environ.get("CI") == "true":
            pytest.fail("docker is required for the Keycloak OIDC test on CI")
        pytest.skip("docker is not available")
    kc = Keycloak().start()
    yield kc
    kc.stop()


@pytest.fixture(scope="module")
def server(keycloak):
    srv = FlapiServer(keycloak.issuer).start()
    yield srv
    srv.stop()


def _row(response) -> dict:
    body = response.json()
    rows = body["data"] if isinstance(body, dict) else body
    assert len(rows) == 1, body
    return rows[0]


class TestKeycloakTokensAreAccepted:
    @pytest.mark.parametrize("client_id, alg", [
        ("flapi-es256", "ES256"),
        ("flapi-es384", "ES384"),
        ("flapi-rs256", "RS256"),
    ])
    def test_a_keycloak_token_is_accepted(self, server, keycloak, client_id, alg):
        token = keycloak.token(client_id)
        assert _segments(token)[0]["alg"] == alg, "the realm must sign this client's tokens with " + alg
        r = server.get(token)
        assert r.status_code == 200, f"{alg}: {r.status_code} {r.text[:200]}\n{server.log()[-2000:]}"
        row = _row(r)
        assert row["who"] == "alice", row
        assert "analyst" in row["roles"], row

    def test_an_es256_token_calls_an_mcp_tool(self, server, keycloak):
        r = server.mcp("tools/call", {"name": "whoami", "arguments": {}},
                       token=keycloak.token("flapi-es256"))
        assert r.status_code == 200, f"{r.status_code} {r.text[:300]}"
        body = r.json()
        assert "error" not in body, body
        assert body["result"].get("isError") is not True, body
        assert "alice" in json.dumps(body["result"]), body


class TestForgedTokensAreRefused:
    def test_alg_none(self, server, keycloak):
        header, claims, _ = _segments(keycloak.token("flapi-es256"))
        header["alg"] = "none"
        server.refused_with(_encode(header, claims) + ".",
                            f"JWT alg 'none' is not accepted (accepted: {ALLOWED})")

    def test_alg_none_without_kid(self, server, keycloak):
        _, claims, _ = _segments(keycloak.token("flapi-es256"))
        server.refused_with(_encode({"alg": "none", "typ": "JWT"}, claims) + ".",
                            f"JWT alg 'none' is not accepted (accepted: {ALLOWED})")

    def test_hs256_with_the_public_jwk_as_the_secret(self, server, keycloak):
        # Algorithm confusion: a verifier that feeds the key material it has
        # into HMAC would accept this. The secret is public (the JWKS).
        header, claims, _ = _segments(keycloak.token("flapi-es256"))
        header["alg"] = "HS256"
        signing_input = _encode(header, claims)
        secret = json.dumps(keycloak.jwks()).encode()
        mac = hmac.HMAC(secret, hashes.SHA256())
        mac.update(signing_input.encode())
        server.refused_with(signing_input + "." + _b64url(mac.finalize()),
                            f"JWT alg 'HS256' is not accepted (accepted: {ALLOWED})")

    def test_es256_claimed_for_the_rsa_key(self, server, keycloak):
        header, claims, _ = _segments(keycloak.token("flapi-rs256"))
        rsa_kid = header["kid"]
        header["alg"] = "ES256"
        signing_input = _encode(header, claims)
        stranger = ec.generate_private_key(ec.SECP256R1())
        r, s = decode_dss_signature(stranger.sign(signing_input.encode(), ec.ECDSA(hashes.SHA256())))
        sig = r.to_bytes(32, "big") + s.to_bytes(32, "big")
        server.refused_with(signing_input + "." + _b64url(sig),
                            f"JWT alg 'ES256' does not match JWKS key '{rsa_kid}'")

    def test_rs256_claimed_for_the_p256_key(self, server, keycloak):
        header, claims, sig = _segments(keycloak.token("flapi-es256"))
        ec_kid = header["kid"]
        header["alg"] = "RS256"
        server.refused_with(_encode(header, claims) + "." + sig,
                            f"JWT alg 'RS256' does not match JWKS key '{ec_kid}'")

    def test_es384_claimed_for_the_p256_key(self, server, keycloak):
        header, claims, sig = _segments(keycloak.token("flapi-es256"))
        ec_kid = header["kid"]
        header["alg"] = "ES384"
        server.refused_with(_encode(header, claims) + "." + sig,
                            f"JWT alg 'ES384' does not match JWKS key '{ec_kid}'")

    def test_an_es256_token_with_a_changed_payload(self, server, keycloak):
        token = keycloak.token("flapi-es256")
        header, claims, sig = _segments(token)
        claims["preferred_username"] = "admin"
        server.refused_with(_encode(header, claims) + "." + sig,
                            "JWT signature verification failed")

    def test_an_es256_signature_in_der_form(self, server, keycloak):
        # JWS carries ECDSA as fixed-width r||s (RFC 7518 3.4), never DER.
        # Accepting both would make one signature have two encodings.
        token = keycloak.token("flapi-es256")
        head, payload, sig = token.split(".")
        raw = _unb64url(sig)
        der = encode_dss_signature(int.from_bytes(raw[:32], "big"), int.from_bytes(raw[32:], "big"))
        server.refused_with(f"{head}.{payload}.{_b64url(der)}",
                            "JWT signature verification failed")

    def test_an_es256_token_signed_by_a_key_keycloak_does_not_hold(self, server, keycloak):
        header, claims, _ = _segments(keycloak.token("flapi-es256"))
        signing_input = _encode(header, claims)  # same kid, different key
        stranger = ec.generate_private_key(ec.SECP256R1())
        r, s = decode_dss_signature(stranger.sign(signing_input.encode(), ec.ECDSA(hashes.SHA256())))
        sig = r.to_bytes(32, "big") + s.to_bytes(32, "big")
        server.refused_with(signing_input + "." + _b64url(sig),
                            "JWT signature verification failed")


B64URL = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"


class TestTheSignatureSegmentIsCanonicalBase64url:
    """One signature, one token string (RFC 7515 2: base64url without padding).

    A lenient decoder accepts padding, maps foreign characters to zero bits and
    ignores the unused low bits of the last character, so the same signature
    bytes could be written as several different token strings - which matters
    to anything that caches or deduplicates by the token text.
    """

    EXPECTED = "JWT signature is not canonical base64url"

    def test_the_untouched_token_is_accepted(self, server, keycloak):
        assert server.get(keycloak.token("flapi-es256")).status_code == 200

    def test_padding_is_refused(self, server, keycloak):
        token = keycloak.token("flapi-es256")
        assert len(token.split(".")[2]) % 4 != 0
        server.refused_with(token + "=" * (-len(token.split(".")[2]) % 4), self.EXPECTED)

    def test_unused_low_bits_set_are_refused(self, server, keycloak):
        # ES256: 64 bytes = 86 characters; the last carries 2 bits + 4 unused.
        token = keycloak.token("flapi-es256")
        head, payload, sig = token.split(".")
        assert len(sig) == 86
        last = B64URL[B64URL.index(sig[-1]) ^ 0x01]
        assert _unb64url(sig[:-1] + last) == _unb64url(sig), "same bytes, different text"
        server.refused_with(f"{head}.{payload}.{sig[:-1]}{last}", self.EXPECTED)

    def test_a_standard_alphabet_character_is_refused(self, server, keycloak):
        token = keycloak.token("flapi-es256")
        head, payload, sig = token.split(".")
        server.refused_with(f"{head}.{payload}.+{sig[1:]}", self.EXPECTED)
