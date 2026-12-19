"""E2E tests for #311: Server-rendered SVG fallback (render_dashboard_view, SVG sanitization, table panels)."""

import json
import os
import signal
import subprocess
import tempfile
import time
from typing import Iterator

import jwt
import pytest
import requests

from otel_helpers import flapi_binary, free_port

pytestmark = pytest.mark.standalone_server

JWT_SECRET = "dash-fallback-jwt-secret-must-be-32-bytes"

FALLBACK_CONTRACT_SQL = """
CREATE TABLE IF NOT EXISTS shipments (
    shipment_id INTEGER,
    carrier VARCHAR,
    route VARCHAR,
    strategy VARCHAR,
    on_time_pct DOUBLE,
    delay_hours DOUBLE,
    margin_secret VARCHAR
);
INSERT INTO shipments
SELECT * FROM (VALUES
    (1, 'NordicAir',  'EU-US',   'express', 97.4, 0.5, 'top-secret-1'),
    (2, 'AtlanticCo', 'EU-US',   'express', 84.1, 3.2, 'top-secret-2'),
    (3, 'EuroRail',   'APAC-EU', 'economy', 91.0, 1.4, 'top-secret-3')
) AS v(shipment_id, carrier, route, strategy, on_time_pct, delay_hours, margin_secret)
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
                        'name', 'on_time_chart',
                        'title', 'On-Time Chart',
                        'subtitle', 'On-time percentage',
                        'sql', 'SELECT carrier, on_time_pct FROM shipments WHERE route = getvariable(''route'') AND strategy = getvariable(''strategy'') ORDER BY shipment_id',
                        'roles', json_object('carrier', 'dimension', 'on_time_pct', 'measure')
                    ),
                    json_object(
                        'name', 'carrier_detail_table',
                        'title', 'Carrier Detail Table',
                        'subtitle', 'Selectable rows',
                        'sql', 'SELECT carrier, delay_hours, margin_secret FROM shipments WHERE route = getvariable(''route'') AND strategy = getvariable(''strategy'') ORDER BY shipment_id',
                        'roles', json_object('type', 'table', 'carrier', 'dimension', 'delay_hours', 'measure')
                    )
                )
            ),
            json_object(
                'id', 'audit',
                'title', 'Audit Tab',
                'panels', json_array(
                    json_object(
                        'name', 'delay_summary',
                        'title', 'Delay Summary',
                        'subtitle', 'By carrier',
                        'sql', 'SELECT carrier, delay_hours FROM shipments WHERE route = getvariable(''route'') ORDER BY shipment_id',
                        'roles', json_object('carrier', 'dimension', 'delay_hours', 'measure')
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
CREATE OR REPLACE MACRO anofox_render_dashboard_svg(script_sql, tab_id, view_json) AS (
    '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 320 120" onload="alert(1)">'
    || '<script>alert("xss")</script>'
    || '<foreignObject><div>bad</div></foreignObject>'
    || '<a href="javascript:alert(2)"><rect x="10" y="10" width="80" height="30" fill="#2563eb"/></a>'
    || '<text x="20" y="70">' || tab_id || ':' || getvariable('route') || '/' || getvariable('strategy') || '</text>'
    || '</svg>'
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


@pytest.fixture
def fallback_server() -> Iterator[str]:
    port = free_port()
    base_url = f"http://127.0.0.1:{port}"
    with tempfile.TemporaryDirectory(prefix="flapi_dash_fallback_") as tmpdir:
        sqls = os.path.join(tmpdir, "sqls")
        dash_dir = os.path.join(tmpdir, "dashboards")
        assets_dir = os.path.join(tmpdir, "ui-assets")
        os.makedirs(sqls)
        os.makedirs(dash_dir)
        os.makedirs(assets_dir)

        with open(os.path.join(assets_dir, "manifest.json"), "w") as f:
            json.dump({"version": "0.4.2", "entry": "app.js"}, f)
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
                "  redact-columns: [margin_secret]\n"
            )

        init_sql = os.path.join(tmpdir, "init.sql")
        with open(init_sql, "w") as f:
            f.write(FALLBACK_CONTRACT_SQL)

        cfg_path = os.path.join(tmpdir, "flapi.yaml")
        with open(cfg_path, "w") as f:
            f.write(
                "project-name: dash-fallback-test\n"
                "project-description: Dashboard SVG fallback E2E\n"
                f"http-port: {port}\n"
                "template:\n  path: ./sqls\n"
                "dashboards:\n  ui-assets-dir: ./ui-assets\n"
                "connections:\n  ncr:\n    properties:\n      path: ':memory:'\n    init: |\n"
                + "".join(f"      {line}\n" for line in FALLBACK_CONTRACT_SQL.strip().splitlines())
                + "mcp:\n  enabled: true\n  auth:\n    enabled: true\n    type: bearer\n"
                f"    jwt-secret: {JWT_SECRET}\n"
                "    jwt-issuer: flapi\n"
            )

        log_path = os.path.join(tmpdir, "server.log")
        with open(log_path, "w") as log:
            proc = subprocess.Popen(
                [flapi_binary(), "-c", cfg_path, "-p", str(port)],
                stdout=log,
                stderr=subprocess.STDOUT,
                cwd=tmpdir,
                env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"},
                preexec_fn=os.setsid,
            )
        try:
            deadline = time.time() + 45
            while time.time() < deadline:
                if proc.poll() is not None:
                    with open(log_path) as fh:
                        pytest.fail(f"server exited early:\n{fh.read()}")
                try:
                    if requests.get(f"{base_url}/health/live", timeout=1).status_code == 200:
                        break
                except requests.RequestException:
                    time.sleep(0.2)
            else:
                pytest.fail("server never became live")
            yield base_url
        finally:
            try:
                os.killpg(os.getpgid(proc.pid), signal.SIGTERM)
                proc.wait(timeout=10)
            except Exception:
                try:
                    os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
                except Exception:
                    pass


def test_render_dashboard_view_sanitizes_svg_and_returns_table_panels(fallback_server):
    tok = _make_jwt("alice", ["planner"])
    init = _rpc(
        fallback_server,
        "initialize",
        {
            "protocolVersion": "2025-11-25",
            "capabilities": {
                "extensions": {"io.modelcontextprotocol/ui": {"mimeTypes": ["text/html;profile=mcp-app"]}}
            },
        },
        token=tok,
    )
    assert init.status_code == 200
    sid = init.headers.get("Mcp-Session-Id")

    tools_res = _rpc(fallback_server, "tools/list", {}, session_id=sid, token=tok)
    assert tools_res.status_code == 200
    tool_names = {t["name"] for t in tools_res.json()["result"]["tools"]}
    assert "render_dashboard_view" in tool_names

    call_res = _rpc(
        fallback_server,
        "tools/call",
        {
            "name": "render_dashboard_view",
            "arguments": {
                "dashboard": "carrier-decision",
                "view": {"tab": "decision", "vars": {"route": "APAC-EU", "strategy": "economy"}},
            },
        },
        session_id=sid,
        token=tok,
    )
    assert call_res.status_code == 200, call_res.text
    sc = call_res.json()["result"]["structuredContent"]
    assert sc["dashboard"] == "carrier-decision"
    assert sc["tab"] == "decision"
    svg = sc["svg"]
    assert "<svg" in svg and "decision:APAC-EU/economy" in svg
    assert "<script" not in svg.lower()
    assert "onload" not in svg.lower()
    assert "<foreignobject" not in svg.lower()
    assert "javascript:" not in svg.lower()

    tables = sc["table_panels"]
    assert len(tables) == 1, tables
    assert tables[0]["name"] == "carrier_detail_table"
    assert tables[0]["row_count"] == 1
    assert tables[0]["rows"][0]["carrier"] == "EuroRail"
    assert tables[0]["rows"][0]["margin_secret"] == "<redacted>"


def test_render_dashboard_view_enforces_rbac_and_validation(fallback_server):
    viewer_tok = _make_jwt("bob", ["viewer"])
    denied = _rpc(
        fallback_server,
        "tools/call",
        {"name": "render_dashboard_view", "arguments": {"dashboard": "carrier-decision", "view": {"tab": "decision"}}},
        token=viewer_tok,
    )
    assert denied.status_code == 403

    planner_tok = _make_jwt("alice", ["planner"])
    bad_var = _rpc(
        fallback_server,
        "tools/call",
        {
            "name": "render_dashboard_view",
            "arguments": {
                "dashboard": "carrier-decision",
                "view": {"tab": "decision", "vars": {"route": "SELECT 1 FROM duckdb_secrets()"}},
            },
        },
        token=planner_tok,
    )
    assert bad_var.status_code == 400
    assert bad_var.json()["error"]["code"] == -32602
    assert "route" in bad_var.json()["error"]["message"]


def test_render_dashboard_view_strips_style_breakout_leading_zero_entity_and_xml_data_uris():
    port = free_port()
    base_url = f"http://127.0.0.1:{port}"
    xss_sql = FALLBACK_CONTRACT_SQL.replace(
        "'<svg xmlns=\"http://www.w3.org/2000/svg\" viewBox=\"0 0 320 120\" onload=\"alert(1)\">'\n    || '<script>alert(\"xss\")</script>'\n    || '<foreignObject><div>bad</div></foreignObject>'\n    || '<a href=\"javascript:alert(2)\"><rect x=\"10\" y=\"10\" width=\"80\" height=\"30\" fill=\"#2563eb\"/></a>'\n    || '<text x=\"20\" y=\"70\">' || tab_id || ':' || getvariable('route') || '/' || getvariable('strategy') || '</text>'\n    || '</svg>'",
        "'<svg xmlns=\"http://www.w3.org/2000/svg\"><style><img src=x onerror=alert(1)></style>' || '<x:style><img src=y onerror=alert(2)></x:style>' || '<a href=\"&#x00000000000000006a;avascript:alert(3)\"><text>L</text></a>' || '<a href=\"data:application/xhtml+xml,<script>alert(4)</script>\"><text>X</text></a>' || '<text>' || tab_id || '</text></svg>'",
    )
    # Also test exact replacement if line breaks differed
    if "<x:style>" not in xss_sql:
        xss_sql = FALLBACK_CONTRACT_SQL.split("CREATE OR REPLACE MACRO anofox_render_dashboard_svg")[0] + """
CREATE OR REPLACE MACRO anofox_render_dashboard_svg(script_sql, tab_id, view_json) AS (
    '<svg xmlns="http://www.w3.org/2000/svg">'
    || '<style><img src=x onerror=alert(1)></style>'
    || '<x:style><img src=y onerror=alert(2)></x:style>'
    || '<a href="&#x00000000000000006a;avascript:alert(3)"><text>L</text></a>'
    || '<a href="data:application/xhtml+xml,<script>alert(4)</script>"><text>X</text></a>'
    || '<text>' || tab_id || '</text></svg>'
);
"""
    with tempfile.TemporaryDirectory(prefix="flapi_dash_xss_e2e_") as tmpdir:
        os.makedirs(os.path.join(tmpdir, "sqls"))
        os.makedirs(os.path.join(tmpdir, "dashboards"))
        os.makedirs(os.path.join(tmpdir, "ui-assets"))
        with open(os.path.join(tmpdir, "ui-assets", "manifest.json"), "w") as f:
            json.dump({"version": "0.4.2", "entry": "app.js"}, f)
        with open(os.path.join(tmpdir, "ui-assets", "app.js"), "w") as f:
            f.write("window.__anofoxRendererBooted = true;\n")
        with open(os.path.join(tmpdir, "dashboards", "carrier.sql"), "w") as f:
            f.write("-- @vars route strategy\nSELECT 1;\n")
        with open(os.path.join(tmpdir, "dashboards", "carrier.yaml"), "w") as f:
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
                "project-name: dash-xss-e2e\n"
                f"http-port: {port}\n"
                "template:\n  path: ./sqls\n"
                "dashboards:\n  ui-assets-dir: ./ui-assets\n"
                "connections:\n  ncr:\n    properties:\n      path: ':memory:'\n    init: |\n"
                + "".join(f"      {line}\n" for line in xss_sql.strip().splitlines())
                + "mcp:\n  enabled: true\n  auth:\n    enabled: true\n    type: bearer\n"
                f"    jwt-secret: {JWT_SECRET}\n"
                "    jwt-issuer: flapi\n"
            )
        proc = subprocess.Popen(
            [flapi_binary(), "-c", cfg_path, "-p", str(port)],
            cwd=tmpdir,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"},
            preexec_fn=os.setsid,
        )
        try:
            deadline = time.time() + 30
            while time.time() < deadline:
                try:
                    if requests.get(f"{base_url}/health/live", timeout=1).status_code == 200:
                        break
                except requests.RequestException:
                    time.sleep(0.1)
            tok = _make_jwt("alice", ["planner"])
            res = _rpc(
                base_url,
                "tools/call",
                {"name": "render_dashboard_view", "arguments": {"dashboard": "carrier-decision", "view": {"tab": "decision"}}},
                token=tok,
            )
            assert res.status_code == 200, res.text
            svg = res.json()["result"]["structuredContent"]["svg"]
            assert "<img" not in svg.lower()
            assert "onerror" not in svg.lower()
            assert "href=" not in svg.lower()
            assert "data:application/xhtml+xml" not in svg.lower()
        finally:
            try:
                os.killpg(os.getpgid(proc.pid), signal.SIGTERM)
                proc.wait(timeout=5)
            except Exception:
                proc.kill()
