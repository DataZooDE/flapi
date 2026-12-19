"""E2E tests for #309/#310: open_dashboard, set_dashboard_view, stateless round-trip, and model_context_schema."""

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

JWT_SECRET = "dash-view-sync-jwt-secret-must-be-32-bytes"

SYNC_CONTRACT_SQL = """
CREATE TABLE IF NOT EXISTS shipments (
    shipment_id INTEGER,
    carrier VARCHAR,
    route VARCHAR,
    strategy VARCHAR,
    horizon VARCHAR,
    on_time_pct DOUBLE,
    delay_hours DOUBLE
);
INSERT INTO shipments
SELECT * FROM (VALUES
    (1, 'NordicAir',   'EU-US',   'express', '30d', 97.4, 0.5),
    (2, 'AtlanticCo',  'EU-US',   'express', '90d', 84.1, 3.2),
    (3, 'EuroRail',    'APAC-EU', 'economy', '30d', 91.0, 1.4),
    (4, 'PacificShip', 'APAC-EU', 'economy', '90d', 88.5, 2.1)
) AS v(shipment_id, carrier, route, strategy, horizon, on_time_pct, delay_hours)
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
            ),
            json_object(
                'id', 'trends',
                'title', 'Horizon Trends',
                'panels', json_array(
                    json_object(
                        'name', 'horizon_summary',
                        'title', 'Horizon Summary',
                        'subtitle', 'By horizon window',
                        'sql', 'SELECT carrier, horizon, delay_hours FROM shipments WHERE route = getvariable(''route'') AND horizon = getvariable(''horizon'') ORDER BY carrier',
                        'roles', json_object('carrier', 'dimension', 'horizon', 'dimension', 'delay_hours', 'measure')
                    )
                )
            )
        ),
        'vars', json_array(
            json_object('name', 'route', 'type', 'string', 'default', 'EU-US', 'options', json_array('EU-US', 'APAC-EU')),
            json_object('name', 'strategy', 'type', 'string', 'default', 'express', 'options', json_array('express', 'economy')),
            json_object('name', 'horizon', 'type', 'string', 'default', '30d', 'options', json_array('30d', '90d')),
            json_object('name', 'internal_var', 'type', 'string', 'default', 'x', 'options', json_array('x'))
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


@pytest.fixture
def view_server() -> Iterator[str]:
    port = free_port()
    base_url = f"http://127.0.0.1:{port}"
    with tempfile.TemporaryDirectory(prefix="flapi_dash_view_") as tmpdir:
        sqls = os.path.join(tmpdir, "sqls")
        dash_dir = os.path.join(tmpdir, "dashboards")
        assets_dir = os.path.join(tmpdir, "ui-assets")
        os.makedirs(sqls, exist_ok=True)
        os.makedirs(dash_dir, exist_ok=True)
        os.makedirs(assets_dir, exist_ok=True)

        with open(os.path.join(assets_dir, "manifest.json"), "w") as f:
            json.dump({"version": "0.4.2", "entry": "app.js"}, f)
        with open(os.path.join(assets_dir, "app.js"), "w") as f:
            f.write("window.__anofoxRendererBooted = true;\n")
        with open(os.path.join(assets_dir, "renderer.wasm"), "wb") as f:
            f.write(b"\x00asm\x01\x00\x00\x00")
        with open(os.path.join(assets_dir, "theme.css"), "w") as f:
            f.write("body { margin: 0; }\n")

        with open(os.path.join(dash_dir, "carrier.sql"), "w") as f:
            f.write("-- @vars route strategy horizon\nSELECT 1;\n")
        with open(os.path.join(dash_dir, "carrier.yaml"), "w") as f:
            f.write(
                "dashboard:\n"
                "  id: carrier-decision\n"
                "  source: carrier.sql\n"
                "  connection: [ncr]\n"
                "  allowed-roles: [planner]\n"
                "  vars: [route, strategy, horizon]\n"
            )

        cfg_path = os.path.join(tmpdir, "flapi.yaml")
        with open(cfg_path, "w") as f:
            f.write(
                "project-name: dash-view-sync-test\n"
                "project-description: Dashboard view sync E2E\n"
                f"http-port: {port}\n"
                "template:\n"
                "  path: ./sqls\n"
                "dashboards:\n"
                "  ui-assets-dir: ./ui-assets\n"
                "connections:\n"
                "  ncr:\n"
                "    init: |\n"
                + "\n".join(f"      {line}" for line in SYNC_CONTRACT_SQL.strip().splitlines())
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

        proc = subprocess.Popen(
            [flapi_binary(), "--config", cfg_path],
            cwd=tmpdir,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
        )
        try:
            deadline = time.time() + 15.0
            while time.time() < deadline:
                if proc.poll() is not None:
                    out = proc.stdout.read() if proc.stdout else ""
                    pytest.fail(f"flapi exited early: {out}")
                try:
                    if requests.get(f"{base_url}/health/live", timeout=1).status_code == 200:
                        break
                except requests.RequestException:
                    pass
                time.sleep(0.1)
            yield base_url
        finally:
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()


def test_describing_resource_publishes_model_context_and_view_schemas(view_server: str) -> None:
    token = _make_jwt("alice", ["planner"])
    res = _rpc(view_server, "resources/read", {"uri": "flapi://dashboards/carrier-decision"}, token=token)
    assert res.status_code == 200
    spec = json.loads(res.json()["result"]["contents"][0]["text"])
    assert "view_schema" in spec
    assert "model_context_schema" in spec

    mc = spec["model_context_schema"]
    assert mc["max_bytes"] > 0
    assert set(mc["required"]) >= {"dashboard", "view", "visible_panels"}
    vp_props = mc["properties"]["visible_panels"]["items"]["properties"]
    assert {"name", "title", "headline"}.issubset(vp_props.keys())


def test_open_set_view_and_panel_roundtrip_is_stateless_and_capability_aware(view_server: str) -> None:
    planner = _make_jwt("alice", ["planner"])
    viewer = _make_jwt("bob", ["viewer"])

    # Tools list includes open_dashboard, set_dashboard_view, and dashboard_panel
    tools_res = _rpc(view_server, "tools/list", {}, token=planner, msg_id=1)
    assert tools_res.status_code == 200
    tool_names = {t["name"] for t in tools_res.json()["result"]["tools"]}
    assert {"dashboard_panel", "open_dashboard", "set_dashboard_view"}.issubset(tool_names)

    # Non-App session -> open_dashboard returns plain view without _meta.ui
    init_plain = _rpc(
        view_server,
        "initialize",
        {"protocolVersion": "2025-11-25", "capabilities": {}, "clientInfo": {"name": "plain", "version": "1"}},
        token=planner,
        msg_id=2,
    )
    plain_sid = init_plain.headers["Mcp-Session-Id"]
    open_plain = _rpc(
        view_server,
        "tools/call",
        {"name": "open_dashboard", "arguments": {"dashboard": "carrier-decision"}},
        session_id=plain_sid,
        token=planner,
        msg_id=3,
    )
    assert open_plain.status_code == 200
    plain_result = open_plain.json()["result"]
    assert "_meta" not in plain_result or "ui" not in plain_result.get("_meta", {})
    assert plain_result["structuredContent"]["dashboard"] == "carrier-decision"
    assert plain_result["structuredContent"]["view"]["tab"] == "decision"
    assert plain_result["structuredContent"]["view"]["vars"] == {
        "route": "EU-US",
        "strategy": "express",
        "horizon": "30d",
    }

    # App session -> open_dashboard and set_dashboard_view include _meta.ui.resourceUri
    init_app = _rpc(
        view_server,
        "initialize",
        {
            "protocolVersion": "2025-11-25",
            "capabilities": {
                "extensions": {"io.modelcontextprotocol/ui": {"mimeTypes": ["text/html;profile=mcp-app"]}}
            },
            "clientInfo": {"name": "app-host", "version": "1"},
        },
        token=planner,
        msg_id=4,
    )
    app_sid = init_app.headers["Mcp-Session-Id"]

    open_app = _rpc(
        view_server,
        "tools/call",
        {
            "name": "open_dashboard",
            "arguments": {
                "dashboard": "carrier-decision",
                "view": {"tab": "trends", "vars": {"route": "APAC-EU", "horizon": "90d"}},
            },
        },
        session_id=app_sid,
        token=planner,
        msg_id=5,
    )
    assert open_app.status_code == 200
    open_app_res = open_app.json()["result"]
    assert open_app_res["_meta"]["ui"]["resourceUri"] == "ui://flapi/dashboards/carrier-decision"
    assert open_app_res["structuredContent"]["view"]["tab"] == "trends"
    assert open_app_res["structuredContent"]["view"]["vars"]["route"] == "APAC-EU"
    assert open_app_res["structuredContent"]["view"]["vars"]["horizon"] == "90d"

    set_res = _rpc(
        view_server,
        "tools/call",
        {
            "name": "set_dashboard_view",
            "arguments": {
                "dashboard": "carrier-decision",
                "view": {
                    "tab": "trends",
                    "vars": {"route": "APAC-EU", "horizon": "90d"},
                    "selection": {"panel": "horizon_summary", "values": ["PacificShip"]},
                },
            },
        },
        session_id=app_sid,
        token=planner,
        msg_id=6,
    )
    assert set_res.status_code == 200
    set_body = set_res.json()["result"]
    assert set_body["_meta"]["ui"]["resourceUri"] == "ui://flapi/dashboards/carrier-decision"
    norm_view = set_body["structuredContent"]["view"]
    assert norm_view["tab"] == "trends"
    assert norm_view["selection"] == {"panel": "horizon_summary", "values": ["PacificShip"]}

    # Follow-up dashboard_panel call with normalized view runs against that view
    panel_res = _rpc(
        view_server,
        "tools/call",
        {"name": "dashboard_panel", "arguments": {"dashboard": "carrier-decision", "panel": "horizon_summary", "view": norm_view}},
        session_id=app_sid,
        token=planner,
        msg_id=7,
    )
    assert panel_res.status_code == 200
    sc = panel_res.json()["result"]["structuredContent"]
    assert sc["rows"] == [{"carrier": "PacificShip", "horizon": "90d", "delay_hours": 2.1}]

    # Statelessness check: calling dashboard_panel without view still uses defaults, NOT previous set_dashboard_view
    default_panel = _rpc(
        view_server,
        "tools/call",
        {"name": "dashboard_panel", "arguments": {"dashboard": "carrier-decision", "panel": "horizon_summary"}},
        session_id=app_sid,
        token=planner,
        msg_id=8,
    )
    assert default_panel.status_code == 200
    assert default_panel.json()["result"]["structuredContent"]["rows"] == [
        {"carrier": "NordicAir", "horizon": "30d", "delay_hours": 0.5}
    ]

    # RBAC on open_dashboard and set_dashboard_view -> 403 for viewer
    assert _rpc(
        view_server,
        "tools/call",
        {"name": "open_dashboard", "arguments": {"dashboard": "carrier-decision"}},
        token=viewer,
        msg_id=9,
    ).status_code == 403
    assert _rpc(
        view_server,
        "tools/call",
        {"name": "set_dashboard_view", "arguments": {"dashboard": "carrier-decision", "view": {"tab": "decision"}}},
        token=viewer,
        msg_id=10,
    ).status_code == 403


def test_open_and_set_dashboard_view_reject_invalid_inputs(view_server: str) -> None:
    planner = _make_jwt("alice", ["planner"])

    bad_tab = _rpc(
        view_server,
        "tools/call",
        {"name": "set_dashboard_view", "arguments": {"dashboard": "carrier-decision", "view": {"tab": "bogus_tab"}}},
        token=planner,
    )
    assert bad_tab.status_code == 400
    assert bad_tab.json()["error"]["code"] == -32602
    assert "bogus_tab" in bad_tab.json()["error"]["message"]

    bad_var = _rpc(
        view_server,
        "tools/call",
        {
            "name": "open_dashboard",
            "arguments": {"dashboard": "carrier-decision", "view": {"vars": {"route": "INVALID_ROUTE"}}},
        },
        token=planner,
    )
    assert bad_var.status_code == 400
    assert bad_var.json()["error"]["code"] == -32602
    assert "route" in bad_var.json()["error"]["message"]

    bad_sel = _rpc(
        view_server,
        "tools/call",
        {
            "name": "set_dashboard_view",
            "arguments": {"dashboard": "carrier-decision", "view": {"selection": {"sql": "1=1"}}},
        },
        token=planner,
    )
    assert bad_sel.status_code == 400
    assert bad_sel.json()["error"]["code"] == -32602
    assert "sql" in bad_sel.json()["error"]["message"]
