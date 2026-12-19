"""E2E tests for #309: MCP App ui:// resource, /ui-assets/<version>/..., CSP, version match, and flapi pack."""

import json
import os
import shutil
import signal
import subprocess
import tempfile
import time
from typing import Iterator

import jwt
import pytest
import requests

from otel_helpers import flapi_binary, free_port

JWT_SECRET = "dash-app-jwt-secret-must-be-at-least-32-bytes"

APP_CONTRACT_SQL = """
CREATE TABLE IF NOT EXISTS shipments (
    shipment_id INTEGER,
    carrier VARCHAR,
    route VARCHAR,
    strategy VARCHAR,
    on_time_pct DOUBLE,
    delay_hours DOUBLE
);
INSERT INTO shipments
SELECT * FROM (VALUES
    (1, 'NordicAir',  'EU-US',   'express', 97.4, 0.5),
    (2, 'AtlanticCo', 'EU-US',   'express', 84.1, 3.2),
    (3, 'EuroRail',   'APAC-EU', 'economy', 91.0, 1.4)
) AS v(shipment_id, carrier, route, strategy, on_time_pct, delay_hours)
WHERE NOT EXISTS (SELECT 1 FROM shipments);

CREATE OR REPLACE MACRO anofox_visualization_version() AS '0.4.2';
CREATE OR REPLACE MACRO anofox_lint_dashboard(script_sql) AS '[]';
CREATE OR REPLACE MACRO anofox_plan_dashboard(script_sql) AS (
    json_object(
        'version', '1.0',
        'setup_sql', 'SELECT 1;',
        'tabs', json_array(
            json_object(
                'id', 'decision',
                'title', 'Carrier Decision',
                'panels', json_array(
                    json_object(
                        'name', 'carrier_scorecard',
                        'title', 'Carrier Scorecard',
                        'subtitle', 'On-time vs delay',
                        'sql', 'SELECT carrier, on_time_pct, delay_hours FROM shipments WHERE route = getvariable(''route'') AND strategy = getvariable(''strategy'') ORDER BY on_time_pct DESC',
                        'roles', json_object('carrier', 'dimension', 'on_time_pct', 'measure', 'delay_hours', 'measure')
                    )
                )
            )
        ),
        'vars', json_array(
            json_object('name', 'route', 'type', 'string', 'default', 'EU-US', 'options', json_array('EU-US', 'APAC-EU')),
            json_object('name', 'strategy', 'type', 'string', 'default', 'express', 'options', json_array('express', 'economy'))
        )
    )::VARCHAR
);
"""


def _make_jwt(username: str, roles: list[str]) -> str:
    return jwt.encode(
        {
            "sub": username,
            "iss": "flapi",
            "roles": roles,
            "exp": int(time.time()) + 3600,
        },
        JWT_SECRET,
        algorithm="HS256",
    )


def _rpc(
    base_url: str,
    method: str,
    params: dict | None = None,
    *,
    session_id: str | None = None,
    token: str | None = None,
    msg_id: int = 1,
) -> requests.Response:
    headers = {"Content-Type": "application/json"}
    if session_id:
        headers["Mcp-Session-Id"] = session_id
    if token:
        headers["Authorization"] = f"Bearer {token}"
    payload = {"jsonrpc": "2.0", "id": msg_id, "method": method}
    if params is not None:
        payload["params"] = params
    return requests.post(f"{base_url}/mcp/jsonrpc", json=payload, headers=headers, timeout=10)


def _write_app_project(
    tmpdir: str,
    port: int,
    *,
    manifest_version: str = "0.4.2",
    ui_assets_rel_dir: str = "ui-assets",
) -> str:
    sqls = os.path.join(tmpdir, "sqls")
    dash_dir = os.path.join(tmpdir, "dashboards")
    assets_dir = os.path.join(tmpdir, ui_assets_rel_dir)
    os.makedirs(sqls, exist_ok=True)
    os.makedirs(dash_dir, exist_ok=True)
    os.makedirs(assets_dir, exist_ok=True)

    with open(os.path.join(assets_dir, "manifest.json"), "w") as f:
        json.dump({"version": manifest_version, "entry": "app.js"}, f)
    with open(os.path.join(assets_dir, "app.js"), "w") as f:
        f.write("window.__anofoxRendererBooted = true;\n")
    with open(os.path.join(assets_dir, "renderer.wasm"), "wb") as f:
        f.write(b"\x00asm\x01\x00\x00\x00")
    with open(os.path.join(assets_dir, "theme.css"), "w") as f:
        f.write("body { font-family: sans-serif; }\n")

    with open(os.path.join(dash_dir, "carrier.sql"), "w") as f:
        f.write("-- @vars route strategy\nSELECT 1;\n")
    with open(os.path.join(dash_dir, "carrier.yaml"), "w") as f:
        f.write(
            "dashboard:\n"
            "  id: carrier-decision\n"
            "  source: carrier.sql\n"
            "  connection: [ncr]\n"
            "  allowed-roles: [planner]\n"
            "  vars: [route, strategy]\n"
        )

    cfg_path = os.path.join(tmpdir, "flapi.yaml")
    with open(cfg_path, "w") as f:
        f.write(
            "project-name: dash-app-test\n"
            "project-description: Dashboard MCP App E2E\n"
            f"http-port: {port}\n"
            "template:\n"
            "  path: ./sqls\n"
            "dashboards:\n"
            f"  ui-assets-dir: ./{ui_assets_rel_dir}\n"
            "connections:\n"
            "  ncr:\n"
            "    init: |\n"
            + "\n".join(f"      {line}" for line in APP_CONTRACT_SQL.strip().splitlines())
            + "\n"
            "    properties:\n"
            "      path: ':memory:'\n"
            "mcp:\n"
            "  enabled: true\n"
            "  auth:\n"
            "    enabled: true\n"
            "    type: bearer\n"
            f"    jwt-secret: {JWT_SECRET}\n"
            "    jwt-issuer: flapi\n"
        )
    return cfg_path


def _start_server(cmd: list[str], cwd: str, base_url: str) -> subprocess.Popen:
    proc = subprocess.Popen(
        cmd,
        cwd=cwd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    deadline = time.time() + 15.0
    while time.time() < deadline:
        if proc.poll() is not None:
            out = proc.stdout.read() if proc.stdout else ""
            pytest.fail(f"flapi exited early ({proc.returncode}): {out}")
        try:
            r = requests.get(f"{base_url}/health/live", timeout=1)
            if r.status_code == 200:
                return proc
        except requests.RequestException:
            pass
        time.sleep(0.1)
    proc.terminate()
    proc.wait(timeout=5)
    pytest.fail("flapi failed to become healthy")


def _stop_server(proc: subprocess.Popen) -> None:
    if proc.poll() is None:
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


@pytest.fixture
def app_server() -> Iterator[tuple[str, str]]:
    port = free_port()
    base_url = f"http://127.0.0.1:{port}"
    with tempfile.TemporaryDirectory(prefix="flapi_dash_app_") as tmpdir:
        cfg_path = _write_app_project(tmpdir, port)
        proc = _start_server([flapi_binary(), "--config", cfg_path], tmpdir, base_url)
        try:
            yield base_url, tmpdir
        finally:
            _stop_server(proc)


def _assert_mcp_app_flow(base_url: str) -> None:
    planner_token = _make_jwt("alice", ["planner"])
    viewer_token = _make_jwt("bob", ["viewer"])

    # 1. Session WITHOUT MCP Apps extension -> only flapi:// describing resource
    init_plain = _rpc(
        base_url,
        "initialize",
        {"protocolVersion": "2025-11-25", "capabilities": {}, "clientInfo": {"name": "plain", "version": "1"}},
        token=planner_token,
    )
    assert init_plain.status_code == 200
    plain_sid = init_plain.headers.get("Mcp-Session-Id")
    assert plain_sid

    res_plain = _rpc(base_url, "resources/list", {}, session_id=plain_sid, token=planner_token, msg_id=2)
    assert res_plain.status_code == 200
    uris_plain = {r["uri"]: r for r in res_plain.json()["result"]["resources"]}
    assert "flapi://dashboards/carrier-decision" in uris_plain
    assert "ui://flapi/dashboards/carrier-decision" not in uris_plain

    # 2. Session WITH MCP Apps extension -> sees ui:// resource with mimeType text/html;profile=mcp-app
    init_app = _rpc(
        base_url,
        "initialize",
        {
            "protocolVersion": "2025-11-25",
            "capabilities": {
                "extensions": {
                    "io.modelcontextprotocol/ui": {
                        "mimeTypes": ["text/html;profile=mcp-app"]
                    }
                }
            },
            "clientInfo": {"name": "app-host", "version": "1"},
        },
        token=planner_token,
        msg_id=3,
    )
    assert init_app.status_code == 200
    app_sid = init_app.headers.get("Mcp-Session-Id")
    assert app_sid

    res_app = _rpc(base_url, "resources/list", {}, session_id=app_sid, token=planner_token, msg_id=4)
    assert res_app.status_code == 200
    uris_app = {r["uri"]: r for r in res_app.json()["result"]["resources"]}
    assert "flapi://dashboards/carrier-decision" in uris_app
    assert "ui://flapi/dashboards/carrier-decision" in uris_app
    assert uris_app["ui://flapi/dashboards/carrier-decision"]["mimeType"] == "text/html;profile=mcp-app"

    # 3. resources/read ui:// enforces RBAC (403 for viewer, 200 + strict CSP + HTML shell for planner)
    denied = _rpc(
        base_url,
        "resources/read",
        {"uri": "ui://flapi/dashboards/carrier-decision"},
        session_id=app_sid,
        token=viewer_token,
        msg_id=5,
    )
    assert denied.status_code == 403

    read_ui = _rpc(
        base_url,
        "resources/read",
        {"uri": "ui://flapi/dashboards/carrier-decision"},
        session_id=app_sid,
        token=planner_token,
        msg_id=6,
    )
    assert read_ui.status_code == 200
    contents = read_ui.json()["result"]["contents"]
    assert len(contents) == 1
    item = contents[0]
    assert item["uri"] == "ui://flapi/dashboards/carrier-decision"
    assert item["mimeType"] == "text/html;profile=mcp-app"
    html = item["text"]
    assert f"{base_url}/ui-assets/0.4.2/app.js" in html
    assert f"{base_url}/ui-assets/0.4.2/renderer.wasm" in html
    assert "ui/initialize" in html
    assert "ui/notifications/tool-result" in html
    assert "tools/call" in html
    assert "ui/update-model-context" in html
    assert "SELECT carrier" not in html
    assert "/api/panel" not in html

    csp = item["_meta"]["ui"]["csp"]
    assert csp["resourceDomains"] == [base_url]
    assert csp["connectDomains"] == [base_url]

    # 4. /ui-assets/<version>/... serves MIME types + Cache-Control + strict CSP + rejects traversal
    js_res = requests.get(f"{base_url}/ui-assets/0.4.2/app.js", timeout=5)
    assert js_res.status_code == 200
    assert "javascript" in js_res.headers.get("Content-Type", "")
    assert "immutable" in js_res.headers.get("Cache-Control", "")
    assert js_res.headers.get("X-Content-Type-Options") == "nosniff"
    assert "default-src 'none'" in js_res.headers.get("Content-Security-Policy", "")
    assert "sandbox" in js_res.headers.get("Content-Security-Policy", "")
    assert "__anofoxRendererBooted" in js_res.text

    # 5. Spoofed Host / X-Forwarded-Proto from untrusted peer cannot inject attacker origin into ui:// shell or CSP
    spoof_res = requests.post(
        f"{base_url}/mcp/jsonrpc",
        headers={
            "Content-Type": "application/json",
            "Mcp-Session-Id": app_sid,
            "Authorization": f"Bearer {planner_token}",
            "Host": "evil.example:9999",
            "X-Forwarded-Proto": "https",
        },
        json={"jsonrpc": "2.0", "id": 99, "method": "resources/read", "params": {"uri": "ui://flapi/dashboards/carrier-decision"}},
        timeout=10,
    )
    assert spoof_res.status_code == 200
    spoof_item = spoof_res.json()["result"]["contents"][0]
    assert "evil.example" not in spoof_item["text"]
    assert "https://evil.example" not in json.dumps(spoof_item["_meta"])
    assert spoof_item["_meta"]["ui"]["csp"]["resourceDomains"] == [base_url]

    wasm_res = requests.get(f"{base_url}/ui-assets/0.4.2/renderer.wasm", timeout=5)
    assert wasm_res.status_code == 200
    assert wasm_res.headers.get("Content-Type", "") == "application/wasm"
    assert wasm_res.content == b"\x00asm\x01\x00\x00\x00"

    css_res = requests.get(f"{base_url}/ui-assets/0.4.2/theme.css", timeout=5)
    assert css_res.status_code == 200
    assert "text/css" in css_res.headers.get("Content-Type", "")

    assert requests.get(f"{base_url}/ui-assets/9.9.9/app.js", timeout=5).status_code == 404
    for bad in ("../flapi.yaml", "%2e%2e/flapi.yaml", "a/../../flapi.yaml"):
        bad_res = requests.get(f"{base_url}/ui-assets/0.4.2/{bad}", timeout=5)
        assert bad_res.status_code in (400, 404)
        assert "dash-panel" not in bad_res.text
        assert "dash-app-test" not in bad_res.text


def test_mcp_app_ui_resource_csp_and_assets_unpacked(app_server: tuple[str, str]) -> None:
    base_url, _ = app_server
    _assert_mcp_app_flow(base_url)


def test_mcp_app_and_assets_work_from_packed_binary_in_tmp() -> None:
    port = free_port()
    base_url = f"http://127.0.0.1:{port}"
    with tempfile.TemporaryDirectory(prefix="flapi_dash_pack_src_") as src_dir, \
         tempfile.TemporaryDirectory(prefix="flapi_dash_pack_run_") as run_dir:
        _write_app_project(src_dir, port)
        packed_bin = os.path.join(run_dir, "flapi-dash-packed")
        pack_proc = subprocess.run(
            [flapi_binary(), "pack", "--in", src_dir, "--out", packed_bin],
            capture_output=True,
            text=True,
            timeout=60,
        )
        assert pack_proc.returncode == 0, f"pack failed: {pack_proc.stdout}\n{pack_proc.stderr}"

        # Delete source tree before running the packed binary from an empty dir.
        shutil.rmtree(src_dir)
        proc = _start_server([packed_bin], run_dir, base_url)
        try:
            _assert_mcp_app_flow(base_url)
            # Also verify dashboard_panel works from the packed binary.
            token = _make_jwt("alice", ["planner"])
            call = _rpc(
                base_url,
                "tools/call",
                {
                    "name": "dashboard_panel",
                    "arguments": {
                        "dashboard": "carrier-decision",
                        "panel": "carrier_scorecard",
                        "view": {"vars": {"route": "EU-US", "strategy": "express"}},
                    },
                },
                token=token,
                msg_id=20,
            )
            assert call.status_code == 200
            sc = call.json()["result"]["structuredContent"]
            assert sc["row_count"] == 2
            assert sc["rows"][0]["carrier"] == "NordicAir"
        finally:
            _stop_server(proc)


def test_ui_assets_version_mismatch_stops_validate_and_startup() -> None:
    port = free_port()
    with tempfile.TemporaryDirectory(prefix="flapi_dash_mismatch_") as tmpdir:
        cfg_path = _write_app_project(tmpdir, port, manifest_version="0.3.9")
        val = subprocess.run(
            [flapi_binary(), "--validate-config", "--config", cfg_path],
            capture_output=True,
            text=True,
            timeout=20,
        )
        assert val.returncode != 0
        combined = val.stdout + val.stderr
        assert "0.3.9" in combined
        assert "0.4.2" in combined

        run = subprocess.run(
            [flapi_binary(), "--config", cfg_path],
            capture_output=True,
            text=True,
            timeout=20,
        )
        assert run.returncode != 0
