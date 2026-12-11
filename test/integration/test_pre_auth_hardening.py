"""What an unauthenticated client can make flAPI do before any authorizer runs.

Found in a review of a host that embeds flAPI with a default-deny
`authorize_mcp_call`: before that hook ran, a client could

  * mint an MCP session with every request that carried no Mcp-Session-Id,
    refused calls included, and nothing ever removed one;
  * send a request body of any size, Content-Length or chunked, which Crow
    buffered whole before a route (or the authorizer) saw it;
  * have Crow's run() register /static/<path> (files under ./static) unless
    CROW_DISABLE_STATIC_DIR is defined. flAPI's catch-all endpoint route
    happens to shadow it today, so the static tests below pass before the fix
    as well: they guard against that ever changing;
  * have its raw body written to the log at ERROR by sending invalid JSON;
  * call from any browser origin: an empty CORS allowlist meant `*`, and a
    disallowed Origin only lost the response header - the request still ran.

Every test here runs the real flapi binary (or examples/embed_host, a real host
linking flapi-lib) and talks to it over real HTTP or a raw socket.
"""
import json
import os
import pathlib
import shutil
import signal
import socket
import subprocess
import tempfile
import threading
import time

import pytest
import requests

from conftest import find_free_port
from otel_helpers import flapi_binary
from test_embed_host import EXAMPLE_DIR, EmbedHost

pytestmark = pytest.mark.standalone_server

ALLOWED = "https://app.example.com"
HOSTILE = "https://evil.example.net"
SECRET_FILE_TEXT = "static-dir-secret-7f3a9c"


def _write(path, text):
    pathlib.Path(path).write_text(text)


class FlapiProcess:
    """A flapi server in its own directory, with `extra_yaml` added to flapi.yaml."""

    def __init__(self, extra_yaml: str = ""):
        self.tmp = pathlib.Path(tempfile.mkdtemp(prefix="flapi_pre_auth_"))
        self.port = find_free_port()
        self.base_url = f"http://127.0.0.1:{self.port}"
        self.log_path = self.tmp / "server.log"
        sqls = self.tmp / "sqls"
        sqls.mkdir()
        _write(self.tmp / "flapi.yaml",
               "project-name: pre-auth-hardening\n"
               "project-description: what a client reaches before authorization\n"
               f"http-port: {self.port}\n"
               "template:\n  path: ./sqls\n"
               "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n"
               "duckdb:\n  default-extensions: []\n"
               + extra_yaml)
        _write(sqls / "ping.sql", "SELECT 1 AS ok\n")
        _write(sqls / "ping.yaml",
               "url-path: /ping\nmethod: GET\ntemplate-source: ping.sql\nconnection: [inmem]\n"
               "mcp-tool:\n  name: ping\n  description: Answers one row\n")
        # Crow serves ./static/<path> relative to the working directory unless told not to.
        (self.tmp / "static").mkdir()
        _write(self.tmp / "static" / "secret.txt", SECRET_FILE_TEXT)

    def start(self):
        env = {**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"}
        self._log = open(self.log_path, "w")
        self.proc = subprocess.Popen(
            [flapi_binary(), "-c", str(self.tmp / "flapi.yaml"), "-p", str(self.port), "--log-level", "info"],
            stdout=self._log, stderr=subprocess.STDOUT, cwd=self.tmp, env=env, preexec_fn=os.setsid)
        deadline = time.time() + 90
        while True:
            if self.proc.poll() is not None or time.time() > deadline:
                pytest.fail(f"flapi did not start:\n{self.log()[-3000:]}")
            try:
                if requests.get(f"{self.base_url}/health/live", timeout=2).status_code == 200:
                    return self
            except requests.RequestException:
                pass
            time.sleep(0.2)

    def log(self) -> str:
        return self.log_path.read_text(errors="replace")

    def stop(self):
        try:
            os.killpg(os.getpgid(self.proc.pid), signal.SIGTERM)
            self.proc.wait(timeout=30)
        except (ProcessLookupError, subprocess.TimeoutExpired):
            try:
                os.killpg(os.getpgid(self.proc.pid), signal.SIGKILL)
            except ProcessLookupError:
                pass
            self.proc.wait(timeout=30)
        self._log.close()
        shutil.rmtree(self.tmp, ignore_errors=True)


@pytest.fixture
def flapi_factory():
    started = []

    def start(extra_yaml: str = "") -> FlapiProcess:
        server = FlapiProcess(extra_yaml).start()
        started.append(server)
        return server

    yield start
    for server in started:
        server.stop()


def mcp(base_url, method, params=None, session_id=None, headers=None, rpc_id=1):
    sent = {"Content-Type": "application/json", "Accept": "application/json, text/event-stream"}
    if session_id:
        sent["Mcp-Session-Id"] = session_id
    sent.update(headers or {})
    body = {"jsonrpc": "2.0", "id": rpc_id, "method": method, "params": params or {}}
    return requests.post(f"{base_url}/mcp", json=body, headers=sent, timeout=10)


def initialize(base_url, **kwargs):
    return mcp(base_url, "initialize",
               {"protocolVersion": "2025-06-18", "capabilities": {},
                "clientInfo": {"name": "pre-auth-test", "version": "1"}}, **kwargs)


def mcp_sessions(base_url) -> int:
    response = requests.get(f"{base_url}/health", timeout=10)
    assert response.status_code == 200, response.text
    return response.json()["mcp"]["sessions"]


def raw_exchange(port, payload: bytes, *, keep_sending: bytes = b"", timeout=10.0) -> bytes:
    """Send `payload` on a fresh socket, then `keep_sending` in a loop until the
    server answers or closes; return everything the server sent."""
    sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
    stop = threading.Event()

    def pump():
        try:
            while keep_sending and not stop.is_set():
                sock.sendall(keep_sending)
        except OSError:
            pass

    try:
        sock.sendall(payload)
        sender = threading.Thread(target=pump, daemon=True)
        sender.start()
        received = b""
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                chunk = sock.recv(65536)
            except (ConnectionResetError, socket.timeout):
                break
            if not chunk:
                break
            received += chunk
            if b"\r\n\r\n" in received:
                head, _, rest = received.partition(b"\r\n\r\n")
                length = [int(line.split(b":", 1)[1]) for line in head.split(b"\r\n")
                          if line.lower().startswith(b"content-length:")]
                if length and len(rest) >= length[0]:
                    break
        stop.set()
        return received
    finally:
        sock.close()


def status_of(raw: bytes) -> int:
    assert raw.startswith(b"HTTP/1.1 "), raw[:200]
    return int(raw.split(b" ", 2)[1])


# --- MCP sessions ---------------------------------------------------------------------------


class TestSessions:
    def test_a_request_without_session_header_mints_no_session(self, flapi_factory):
        server = flapi_factory()
        for i in range(25):
            response = mcp(server.base_url, "tools/list", rpc_id=i)
            assert response.status_code == 200, response.text
            assert "Mcp-Session-Id" not in response.headers
        assert mcp_sessions(server.base_url) == 0

    def test_initialize_mints_a_session_that_later_requests_echo(self, flapi_factory):
        server = flapi_factory()
        response = initialize(server.base_url)
        assert response.status_code == 200, response.text
        session_id = response.headers.get("Mcp-Session-Id")
        assert session_id
        assert mcp_sessions(server.base_url) == 1

        listed = mcp(server.base_url, "tools/list", session_id=session_id, rpc_id=2)
        assert listed.status_code == 200, listed.text
        assert listed.headers.get("Mcp-Session-Id") == session_id
        assert mcp_sessions(server.base_url) == 1

    def test_the_session_count_is_capped(self, flapi_factory):
        server = flapi_factory("mcp:\n  sessions:\n    max-count: 3\n")
        ids = []
        for i in range(12):
            response = initialize(server.base_url, rpc_id=i)
            assert response.status_code == 200, response.text
            ids.append(response.headers["Mcp-Session-Id"])
        assert len(set(ids)) == 12
        assert mcp_sessions(server.base_url) == 3
        # The newest session is still in use.
        listed = mcp(server.base_url, "tools/list", session_id=ids[-1], rpc_id=99)
        assert listed.status_code == 200, listed.text

    def test_idle_sessions_expire_without_further_requests(self, flapi_factory):
        server = flapi_factory("mcp:\n  sessions:\n    idle-timeout-s: 1\n")
        for i in range(5):
            assert initialize(server.base_url, rpc_id=i).status_code == 200
        assert mcp_sessions(server.base_url) == 5
        # /health does not touch sessions: only the expiry timer can remove them.
        deadline = time.time() + 10
        while mcp_sessions(server.base_url) and time.time() < deadline:
            time.sleep(0.25)
        assert mcp_sessions(server.base_url) == 0

    def test_an_invalid_sessions_block_stops_startup(self):
        server = FlapiProcess("mcp:\n  sessions:\n    max-count: 0\n")
        env = {**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"}
        try:
            result = subprocess.run(
                [flapi_binary(), "-c", str(server.tmp / "flapi.yaml"), "-p", str(server.port)],
                cwd=server.tmp, env=env, capture_output=True, text=True, timeout=60)
            assert result.returncode != 0
            assert "mcp.sessions.max-count" in result.stdout + result.stderr
        finally:
            shutil.rmtree(server.tmp, ignore_errors=True)


# --- request body limit ---------------------------------------------------------------------


class TestRequestBodyLimit:
    LIMIT = 4096

    @pytest.fixture
    def server(self, flapi_factory):
        return flapi_factory(f"max-request-body-bytes: {self.LIMIT}\n")

    def test_a_body_within_the_limit_is_served(self, server):
        response = initialize(server.base_url)
        assert response.status_code == 200, response.text

    def test_a_declared_length_over_the_limit_is_refused_before_the_body_is_sent(self, server):
        raw = raw_exchange(server.port,
                           b"POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
                           b"Content-Length: 10000000000\r\n\r\n")
        assert status_of(raw) == 413
        assert b"connection: close" in raw.lower()

    def test_an_expect_continue_over_the_limit_gets_413_not_100(self, server):
        raw = raw_exchange(server.port,
                           b"POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
                           b"Expect: 100-continue\r\nContent-Length: 999999\r\n\r\n")
        assert status_of(raw) == 413

    def test_an_endless_chunked_body_is_refused(self, server):
        chunk = b"400\r\n" + b"x" * 0x400 + b"\r\n"
        raw = raw_exchange(server.port,
                           b"POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
                           b"Transfer-Encoding: chunked\r\n\r\n",
                           keep_sending=chunk)
        assert status_of(raw) == 413

    def test_a_client_sending_the_whole_body_reads_the_413(self, server):
        body = json.dumps({"jsonrpc": "2.0", "id": 1, "method": "tools/list",
                           "params": {"pad": "y" * (64 * 1024)}})
        response = requests.post(f"{server.base_url}/mcp", data=body,
                                 headers={"Content-Type": "application/json"}, timeout=10)
        assert response.status_code == 413

    def test_rest_routes_are_limited_too(self, server):
        response = requests.post(f"{server.base_url}/ping", data="z" * (self.LIMIT + 1), timeout=10)
        assert response.status_code == 413

    def test_the_server_keeps_serving_after_refusals(self, server):
        for _ in range(20):
            raw_exchange(server.port,
                         b"POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 99999999\r\n\r\n")
        assert requests.get(f"{server.base_url}/health", timeout=10).status_code == 200
        assert requests.get(f"{server.base_url}/health/live", timeout=10).status_code == 200
        assert initialize(server.base_url).status_code == 200
        assert "has a body over the limit of 4096 bytes" in server.log()

    def test_the_default_limit_is_16_mib(self, flapi_factory):
        server = flapi_factory()
        over = 16 * 1024 * 1024 + 1
        raw = raw_exchange(server.port,
                           b"POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                           + f"Content-Length: {over}\r\n\r\n".encode())
        assert status_of(raw) == 413
        assert initialize(server.base_url).status_code == 200


# --- Crow's static directory ----------------------------------------------------------------


def test_the_static_directory_is_not_served(flapi_factory):
    server = flapi_factory()
    assert (server.tmp / "static" / "secret.txt").exists()
    response = requests.get(f"{server.base_url}/static/secret.txt", timeout=10)
    assert response.status_code == 404
    assert SECRET_FILE_TEXT not in response.text


# --- no request bodies in the log ----------------------------------------------------------


def test_invalid_json_is_logged_without_its_body(flapi_factory):
    server = flapi_factory()
    sentinel = "sk-live-SENTINEL-4242"
    forged = "\n[ERROR] forged log line"
    body = '{"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"token": "' + sentinel + forged
    response = requests.post(f"{server.base_url}/mcp", data=body,
                             headers={"Content-Type": "application/json"}, timeout=10)
    assert response.json()["error"]["code"] == -32700
    time.sleep(0.3)
    log = server.log()
    assert sentinel not in log
    assert "forged log line" not in log
    assert f"MCP request body is not valid JSON ({len(body.encode())} bytes" in log


# --- CORS: refuse a disallowed Origin before dispatch ---------------------------------------


class TestCorsRejection:
    @pytest.fixture
    def server(self, flapi_factory):
        return flapi_factory(f"cors:\n  allow-origins: ['{ALLOWED}']\n  reject-disallowed-origins: true\n")

    def test_a_disallowed_origin_is_refused_before_dispatch(self, server):
        response = initialize(server.base_url, headers={"Origin": HOSTILE})
        assert response.status_code == 403
        assert "Access-Control-Allow-Origin" not in response.headers
        assert "Mcp-Session-Id" not in response.headers
        assert mcp_sessions(server.base_url) == 0
        rest = requests.get(f"{server.base_url}/ping", headers={"Origin": HOSTILE}, timeout=10)
        assert rest.status_code == 403

    def test_a_disallowed_preflight_is_refused(self, server):
        response = requests.options(f"{server.base_url}/mcp", headers={
            "Origin": HOSTILE, "Access-Control-Request-Method": "POST",
            "Access-Control-Request-Headers": "content-type"}, timeout=10)
        assert response.status_code == 403
        assert "Access-Control-Allow-Origin" not in response.headers

    def test_an_allowed_origin_and_its_preflight_are_served(self, server):
        preflight = requests.options(f"{server.base_url}/mcp", headers={
            "Origin": ALLOWED, "Access-Control-Request-Method": "POST",
            "Access-Control-Request-Headers": "content-type"}, timeout=10)
        assert preflight.status_code == 204
        assert preflight.headers.get("Access-Control-Allow-Origin") == ALLOWED
        response = initialize(server.base_url, headers={"Origin": ALLOWED})
        assert response.status_code == 200, response.text
        assert response.headers.get("Access-Control-Allow-Origin") == ALLOWED

    def test_a_request_without_origin_is_served(self, server):
        assert initialize(server.base_url).status_code == 200
        assert requests.get(f"{server.base_url}/ping", timeout=10).status_code == 200

    def test_an_empty_allowlist_refuses_every_origin(self, flapi_factory):
        server = flapi_factory("cors:\n  allow-origins: []\n  reject-disallowed-origins: true\n")
        response = initialize(server.base_url, headers={"Origin": ALLOWED})
        assert response.status_code == 403
        plain = initialize(server.base_url)
        assert plain.status_code == 200
        assert "Access-Control-Allow-Origin" not in plain.headers

    def test_without_the_switch_a_disallowed_origin_still_runs(self, flapi_factory):
        """The historic behaviour stays the default: only the response header is withheld."""
        server = flapi_factory(f"cors:\n  allow-origins: ['{ALLOWED}']\n")
        response = initialize(server.base_url, headers={"Origin": HOSTILE})
        assert response.status_code == 200
        assert "Access-Control-Allow-Origin" not in response.headers


# --- the same, through flapi::Embedder ------------------------------------------------------


@pytest.fixture
def embed_workdir(tmp_path):
    shutil.copy(EXAMPLE_DIR / "flapi.yaml", tmp_path / "flapi.yaml")
    shutil.copytree(EXAMPLE_DIR / "sqls", tmp_path / "sqls")
    (tmp_path / "static").mkdir()
    (tmp_path / "static" / "secret.txt").write_text(SECRET_FILE_TEXT)
    return tmp_path


@pytest.fixture
def hardened_host(embed_workdir):
    host = EmbedHost(embed_workdir, find_free_port()).start(
        "flapi.yaml", "--refuse-mcp-calls", "--no-service-routes",
        "--cors-allow-origin", ALLOWED, "--max-request-body", "2048")
    host.wait_until_serving(probe="/host/ping")
    yield host
    assert host.stop() == 0, host.log()


class TestEmbedder:
    def test_a_hostile_origin_never_reaches_the_authorizer(self, hardened_host):
        response = mcp(hardened_host.base_url, "tools/call", {"name": "list_orders", "arguments": {}},
                       headers={"Origin": HOSTILE})
        assert response.status_code == 403
        assert "Access-Control-Allow-Origin" not in response.headers
        assert "asked about tools/call" not in hardened_host.log()

    def test_a_hostile_preflight_is_refused_and_an_allowed_one_served(self, hardened_host):
        hostile = requests.options(f"{hardened_host.base_url}/mcp", headers={
            "Origin": HOSTILE, "Access-Control-Request-Method": "POST"}, timeout=10)
        assert hostile.status_code == 403
        allowed = requests.options(f"{hardened_host.base_url}/mcp", headers={
            "Origin": ALLOWED, "Access-Control-Request-Method": "POST"}, timeout=10)
        assert allowed.status_code == 204
        assert allowed.headers.get("Access-Control-Allow-Origin") == ALLOWED

    def test_native_clients_without_origin_reach_the_authorizer(self, hardened_host):
        response = mcp(hardened_host.base_url, "tools/call", {"name": "list_orders", "arguments": {}})
        assert response.status_code == 200, response.text
        assert "HOST-001 refused" in response.text
        assert "Mcp-Session-Id" not in response.headers
        assert "asked about tools/call list_orders" in hardened_host.log()

    def test_the_body_limit_option_answers_413_and_the_host_keeps_serving(self, hardened_host):
        raw = raw_exchange(hardened_host.port,
                           b"POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 4096\r\n\r\n")
        assert status_of(raw) == 413
        chunk = b"100\r\n" + b"x" * 0x100 + b"\r\n"
        raw = raw_exchange(hardened_host.port,
                           b"POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nTransfer-Encoding: chunked\r\n\r\n",
                           keep_sending=chunk)
        assert status_of(raw) == 413
        assert requests.get(f"{hardened_host.base_url}/host/ping", timeout=10).text == "pong"
        assert "asked about" not in hardened_host.log()

    def test_the_static_directory_is_not_served(self, hardened_host):
        response = requests.get(f"{hardened_host.base_url}/static/secret.txt", timeout=10)
        assert response.status_code == 404
        assert SECRET_FILE_TEXT not in response.text

    def test_deny_all_origins(self, embed_workdir):
        host = EmbedHost(embed_workdir, find_free_port()).start(
            "flapi.yaml", "--allow-mcp-calls", "--cors-deny-all")
        try:
            host.wait_until_serving()
            response = initialize(host.base_url, headers={"Origin": ALLOWED})
            assert response.status_code == 403
            assert initialize(host.base_url).status_code == 200
        finally:
            assert host.stop() == 0, host.log()
