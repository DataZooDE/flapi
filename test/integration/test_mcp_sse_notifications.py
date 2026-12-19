"""End-to-end tests for MCP SSE transport & server-initiated list_changed (#232)."""

import json
import os
import queue
import signal
import subprocess
import tempfile
import threading
import time
from typing import Iterator

import httpx
import pytest
import requests

from otel_helpers import flapi_binary, free_port

CONFIG_TOKEN = "sse-test-config-token-12345"


def _write_project(dirpath: str, port: int, *, with_auth: bool = False) -> str:
    sqls = os.path.join(dirpath, "sqls")
    os.makedirs(sqls, exist_ok=True)
    with open(os.path.join(sqls, "alpha.yaml"), "w") as f:
        f.write(
            "url-path: /alpha\n"
            "method: GET\n"
            "mcp-tool:\n"
            "  name: alpha_tool\n"
            "  description: Returns alpha row\n"
            "  allowed-roles: [analyst]\n"
            "template-source: alpha.sql\n"
            "connection: [inmem]\n"
        )
    with open(os.path.join(sqls, "alpha.sql"), "w") as f:
        f.write("SELECT 1 AS a\n")

    auth_block = ""
    if with_auth:
        auth_block = (
            "  auth:\n"
            "    enabled: true\n"
            "    type: bearer\n"
            "    jwt-secret: test-sse-jwt-secret-must-be-32-bytes\n"
            "    jwt-issuer: flapi\n"
        )

    cfg_path = os.path.join(dirpath, "flapi.yaml")
    with open(cfg_path, "w") as f:
        f.write(
            "project-name: sse-test\n"
            "project-description: MCP SSE notifications test\n"
            f"http-port: {port}\n"
            "template:\n"
            "  path: ./sqls\n"
            "connections:\n"
            "  inmem:\n"
            "    properties:\n"
            "      database: ':memory:'\n"
            "mcp:\n"
            "  enabled: true\n"
            f"{auth_block}"
        )
    return cfg_path


def _start_server(dirpath: str, cfg_path: str, port: int):
    log_path = os.path.join(dirpath, "server.log")
    log_file = open(log_path, "w")
    proc = subprocess.Popen(
        [
            flapi_binary(),
            "-c",
            cfg_path,
            "-p",
            str(port),
            "--config-service",
            "--config-service-token",
            CONFIG_TOKEN,
            "--no-telemetry",
            "--log-level",
            "info",
        ],
        cwd=dirpath,
        stdout=log_file,
        stderr=subprocess.STDOUT,
    )
    base_url = f"http://127.0.0.1:{port}"
    deadline = time.time() + 30
    while time.time() < deadline:
        if proc.poll() is not None:
            break
        try:
            r = requests.get(f"{base_url}/mcp/health", timeout=1)
            if r.status_code < 500:
                return proc, base_url, log_file, log_path
        except requests.RequestException:
            time.sleep(0.2)
    proc.kill()
    proc.wait()
    log_file.close()
    with open(log_path) as f:
        raise RuntimeError(f"flapi failed to start:\n{f.read()}")


def _stop_server(proc, log_file) -> int:
    try:
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
            try:
                return proc.wait(timeout=15)
            except subprocess.TimeoutExpired:
                proc.kill()
                return proc.wait()
        return proc.returncode
    finally:
        log_file.close()


@pytest.fixture
def sse_server() -> Iterator[tuple[str, str]]:
    port = free_port()
    with tempfile.TemporaryDirectory(prefix="flapi_sse_") as tmpdir:
        cfg_path = _write_project(tmpdir, port, with_auth=False)
        proc, base_url, log_file, _ = _start_server(tmpdir, cfg_path, port)
        try:
            yield base_url, tmpdir
        finally:
            _stop_server(proc, log_file)


@pytest.fixture
def sse_auth_server() -> Iterator[str]:
    port = free_port()
    with tempfile.TemporaryDirectory(prefix="flapi_sse_auth_") as tmpdir:
        cfg_path = _write_project(tmpdir, port, with_auth=True)
        proc, base_url, log_file, _ = _start_server(tmpdir, cfg_path, port)
        try:
            yield base_url
        finally:
            _stop_server(proc, log_file)


def _rpc(base_url: str, method: str, params=None, headers=None, endpoint="/mcp/jsonrpc"):
    hdrs = {"Content-Type": "application/json", **(headers or {})}
    return requests.post(
        f"{base_url}{endpoint}",
        headers=hdrs,
        json={"jsonrpc": "2.0", "id": f"req-{method}", "method": method, "params": params or {}},
        timeout=10,
    )


def _make_jwt(secret: str = "test-sse-jwt-secret-must-be-32-bytes", roles=("analyst",)) -> str:
    import jwt

    return jwt.encode(
        {
            "sub": "alice",
            "iss": "flapi",
            "roles": list(roles),
            "exp": int(time.time()) + 3600,
        },
        secret,
        algorithm="HS256",
    )


def _start_sse_reader(url: str, headers: dict, event_q: queue.Queue, stop_evt: threading.Event):
    ready_evt = threading.Event()
    err_box = []

    def _run():
        try:
            with httpx.Client(timeout=httpx.Timeout(connect=5.0, read=None, write=5.0, pool=5.0)) as client:
                with client.stream("GET", url, headers={"Accept": "text/event-stream", **headers}) as resp:
                    if resp.status_code != 200:
                        err_box.append(RuntimeError(f"Unexpected SSE status {resp.status_code}: {resp.read().decode()}"))
                        ready_evt.set()
                        return
                    assert "text/event-stream" in resp.headers.get("content-type", ""), dict(resp.headers)
                    ready_evt.set()
                    for line in resp.iter_lines():
                        if stop_evt.is_set():
                            break
                        if line.startswith("data: "):
                            event_q.put(json.loads(line[6:]))
                        elif line.startswith(":"):
                            event_q.put({"_comment": line})
        except Exception as exc:
            if not stop_evt.is_set():
                err_box.append(exc)
            ready_evt.set()

    t = threading.Thread(target=_run, daemon=True)
    t.start()
    assert ready_evt.wait(timeout=5), "SSE stream did not connect within 5s"
    if err_box:
        raise err_box[0]
    return t


@pytest.mark.standalone_server
class TestMcpSseNotifications:
    def test_capabilities_advertise_list_changed_true(self, sse_server):
        base_url, _ = sse_server
        init = _rpc(
            base_url,
            "initialize",
            {"protocolVersion": "2025-11-25", "capabilities": {}, "clientInfo": {"name": "sse", "version": "1"}},
        )
        assert init.status_code == 200, init.text
        caps = init.json()["result"]["capabilities"]
        assert caps["tools"]["listChanged"] is True
        assert caps["resources"]["listChanged"] is True
        assert caps["prompts"]["listChanged"] is True

        disc = _rpc(
            base_url,
            "server/discover",
            {
                "_meta": {
                    "io.modelcontextprotocol/protocolVersion": "2026-07-28",
                    "io.modelcontextprotocol/clientCapabilities": {},
                }
            },
            headers={
                "MCP-Protocol-Version": "2026-07-28",
                "Mcp-Method": "server/discover",
            },
        )
        assert disc.status_code == 200, disc.text
        assert "result" in disc.json(), disc.text
        dcaps = disc.json()["result"]["capabilities"]
        assert dcaps["tools"]["listChanged"] is True
        assert dcaps["resources"]["listChanged"] is True
        assert dcaps["prompts"]["listChanged"] is True

    def test_get_without_sse_accept_returns_405(self, sse_server):
        base_url, _ = sse_server
        r = requests.get(f"{base_url}/mcp/jsonrpc", timeout=5)
        assert r.status_code == 405

    def test_sse_get_enforces_mcp_auth(self, sse_auth_server):
        r = requests.get(
            f"{sse_auth_server}/mcp/jsonrpc",
            headers={"Accept": "text/event-stream"},
            timeout=5,
        )
        assert r.status_code == 401
        assert "Bearer" in r.headers.get("WWW-Authenticate", "")

        token = _make_jwt()
        ev_q: queue.Queue = queue.Queue()
        stop_evt = threading.Event()
        t = _start_sse_reader(
            f"{sse_auth_server}/mcp",
            {"Authorization": f"Bearer {token}"},
            ev_q,
            stop_evt,
        )
        stop_evt.set()
        t.join(timeout=2)

    def test_endpoint_create_update_delete_push_list_changed_over_sse(self, sse_server):
        base_url, tmpdir = sse_server
        init = _rpc(
            base_url,
            "initialize",
            {"protocolVersion": "2025-11-25", "capabilities": {}, "clientInfo": {"name": "sse", "version": "1"}},
        )
        sid = init.headers.get("Mcp-Session-Id")
        assert sid

        ev_q: queue.Queue = queue.Queue()
        stop_evt = threading.Event()
        t = _start_sse_reader(
            f"{base_url}/mcp/jsonrpc",
            {"Mcp-Session-Id": sid},
            ev_q,
            stop_evt,
        )
        try:
            # 1. Create a new MCP tool endpoint on disk & reload via Config Service
            sqls = os.path.join(tmpdir, "sqls")
            with open(os.path.join(sqls, "beta.sql"), "w") as f:
                f.write("SELECT 2 AS b\n")
            with open(os.path.join(sqls, "beta.yaml"), "w") as f:
                f.write(
                    "url-path: /beta\n"
                    "method: GET\n"
                    "mcp-tool:\n"
                    "  name: beta_tool\n"
                    "  description: Initial beta description\n"
                    "template-source: beta.sql\n"
                    "connection: [inmem]\n"
                )
            cfg_headers = {"X-Config-Token": CONFIG_TOKEN}
            beta_yaml = os.path.join(sqls, "beta.yaml")
            rel = requests.post(
                f"{base_url}/api/v1/_config/endpoints/reload-file",
                headers=cfg_headers,
                json={"file": beta_yaml},
                timeout=10,
            )
            assert rel.status_code in (200, 201), rel.text

            deadline = time.time() + 2.0
            got_create = False
            while time.time() < deadline:
                try:
                    msg = ev_q.get(timeout=0.2)
                    if msg.get("method") == "notifications/tools/list_changed":
                        got_create = True
                        break
                except queue.Empty:
                    pass
            assert got_create, "Expected notifications/tools/list_changed after create/reload"

            tools_res = _rpc(base_url, "tools/list", headers={"Mcp-Session-Id": sid}).json()
            names = [tool["name"] for tool in tools_res["result"]["tools"]]
            assert "beta_tool" in names

            # 2. Update the MCP tool description on disk & reload -> another list_changed
            with open(beta_yaml, "w") as f:
                f.write(
                    "url-path: /beta\n"
                    "method: GET\n"
                    "mcp-tool:\n"
                    "  name: beta_tool\n"
                    "  description: Updated beta description\n"
                    "template-source: beta.sql\n"
                    "connection: [inmem]\n"
                )
            upd = requests.post(
                f"{base_url}/api/v1/_config/endpoints/-beta/reload",
                headers=cfg_headers,
                timeout=10,
            )
            assert upd.status_code == 200, upd.text

            deadline = time.time() + 2.0
            got_update = False
            while time.time() < deadline:
                try:
                    msg = ev_q.get(timeout=0.2)
                    if msg.get("method") == "notifications/tools/list_changed":
                        got_update = True
                        break
                except queue.Empty:
                    pass
            assert got_update, "Expected notifications/tools/list_changed after update/reload"

            tools_upd = _rpc(base_url, "tools/list", headers={"Mcp-Session-Id": sid}).json()
            beta_def = next(t for t in tools_upd["result"]["tools"] if t["name"] == "beta_tool")
            assert beta_def["description"] == "Updated beta description"

            # 3. Delete the endpoint via Config Service -> another list_changed
            del_res = requests.delete(
                f"{base_url}/api/v1/_config/endpoints/-beta",
                headers=cfg_headers,
                timeout=10,
            )
            assert del_res.status_code in (200, 204), del_res.text

            deadline = time.time() + 2.0
            got_delete = False
            while time.time() < deadline:
                try:
                    msg = ev_q.get(timeout=0.2)
                    if msg.get("method") == "notifications/tools/list_changed":
                        got_delete = True
                        break
                except queue.Empty:
                    pass
            assert got_delete, "Expected notifications/tools/list_changed after delete"

            tools_after = _rpc(base_url, "tools/list", headers={"Mcp-Session-Id": sid}).json()
            names_after = [tool["name"] for tool in tools_after["result"]["tools"]]
            assert "beta_tool" not in names_after
        finally:
            stop_evt.set()
            t.join(timeout=2)

    def test_sigterm_while_sse_connected_exits_promptly(self):
        port = free_port()
        with tempfile.TemporaryDirectory(prefix="flapi_sse_shutdown_") as tmpdir:
            cfg_path = _write_project(tmpdir, port, with_auth=False)
            proc, base_url, log_file, log_path = _start_server(tmpdir, cfg_path, port)
            ev_q: queue.Queue = queue.Queue()
            stop_evt = threading.Event()
            t = _start_sse_reader(f"{base_url}/mcp/jsonrpc", {}, ev_q, stop_evt)
            try:
                t0 = time.time()
                rc = _stop_server(proc, log_file)
                elapsed = time.time() - t0
                assert rc == 0, f"Expected exit 0, got {rc}"
                assert elapsed < 5.0, f"Shutdown hung with active SSE stream ({elapsed:.2f}s)"
                with open(log_path) as f:
                    log = f.read()
                assert log.count("Closing acceptor") == 1, log[-2000:]
            finally:
                stop_evt.set()
                t.join(timeout=2)

    def test_unauthenticated_delete_cannot_kill_authenticated_sse_stream(self, sse_auth_server):
        token = _make_jwt()
        init = _rpc(
            sse_auth_server,
            "initialize",
            {"protocolVersion": "2025-11-25", "capabilities": {}, "clientInfo": {"name": "sse", "version": "1"}},
            headers={"Authorization": f"Bearer {token}"},
        )
        assert init.status_code == 200, init.text
        sid = init.headers.get("Mcp-Session-Id")
        assert sid

        ev_q: queue.Queue = queue.Queue()
        stop_evt = threading.Event()
        t = _start_sse_reader(
            f"{sse_auth_server}/mcp/jsonrpc",
            {"Authorization": f"Bearer {token}", "Mcp-Session-Id": sid},
            ev_q,
            stop_evt,
        )
        try:
            # Unauthenticated DELETE must fail with 401 and leave session/SSE alive.
            r_del = requests.delete(
                f"{sse_auth_server}/mcp/jsonrpc",
                headers={"Mcp-Session-Id": sid},
                timeout=5,
            )
            assert r_del.status_code == 401, r_del.text
            assert "Bearer" in r_del.headers.get("WWW-Authenticate", "")
            # Stream must still be alive (thread did not exit due to remote close).
            time.sleep(0.15)
            assert t.is_alive(), "SSE stream was killed by unauthenticated DELETE"
        finally:
            stop_evt.set()
            t.join(timeout=2)
