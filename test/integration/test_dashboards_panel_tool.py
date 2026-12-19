"""E2E tests for #308: dashboard_panel MCP read tool, RBAC, shaping, and variable isolation."""

import concurrent.futures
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

JWT_SECRET = "dash-panel-jwt-secret-must-be-32-bytes"

PANEL_MACROS_SQL = """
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
    (1, 'NordicAir',   'EU-US',   'express', 97.4, 0.5, 'margin-secret-1'),
    (2, 'AtlanticCo',  'EU-US',   'express', 84.1, 3.2, 'margin-secret-2'),
    (3, 'EuroRail',    'EU-US',   'express', 91.0, 1.4, 'margin-secret-3'),
    (4, 'SlowFreight', 'EU-US',   'economy', 75.2, 6.1, 'margin-secret-4'),
    (5, 'PacificShip', 'APAC-EU', 'economy', 88.5, 2.1, 'margin-secret-5')
) AS v(shipment_id, carrier, route, strategy, on_time_pct, delay_hours, margin_secret)
WHERE NOT EXISTS (SELECT 1 FROM shipments);

CREATE OR REPLACE MACRO anofox_lint_dashboard(script_sql) AS '[]';

CREATE OR REPLACE MACRO anofox_plan_dashboard(script_sql) AS (
    json_object(
        'version', '1.0',
        'setup_sql', 'CREATE OR REPLACE TEMP TABLE _panel_scratch AS SELECT 1 AS ok;',
        'tabs', json_array(
            json_object(
                'id', 'decision',
                'title', 'Carrier Decision',
                'panels', json_array(
                    json_object(
                        'name', 'carrier_scorecard',
                        'title', 'Carrier Scorecard',
                        'subtitle', 'On-time performance by carrier',
                        'sql', 'SELECT carrier, on_time_pct, delay_hours, margin_secret FROM shipments WHERE route = getvariable(''route'') AND strategy = getvariable(''strategy'') ORDER BY on_time_pct DESC',
                        'roles', json_object('carrier', 'dimension', 'on_time_pct', 'measure', 'delay_hours', 'measure')
                    )
                )
            )
        ),
        'vars', json_array(
            json_object('name', 'route', 'type', 'string', 'default', 'EU-US', 'options', json_array('EU-US', 'APAC-EU')),
            json_object('name', 'strategy', 'type', 'string', 'default', 'express', 'options', json_array('express', 'economy')),
            json_object('name', 'unlisted_var', 'type', 'string', 'default', 'val', 'options', json_array('val'))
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


@pytest.fixture
def dash_server() -> Iterator[str]:
    port = free_port()
    with tempfile.TemporaryDirectory(prefix="flapi_dash_panel_") as tmpdir:
        sqls = os.path.join(tmpdir, "sqls")
        dash_dir = os.path.join(tmpdir, "dashboards")
        os.makedirs(sqls, exist_ok=True)
        os.makedirs(dash_dir, exist_ok=True)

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
                "  max-rows: 2\n"
                "  redact-columns: [margin_secret]\n"
            )

        cfg_path = os.path.join(tmpdir, "flapi.yaml")
        with open(cfg_path, "w") as f:
            f.write(
                "project-name: dash-panel-test\n"
                "project-description: Dashboard panel tool E2E test\n"
                f"http-port: {port}\n"
                "template:\n"
                "  path: ./sqls\n"
                "connections:\n"
                "  ncr:\n"
                "    init: |\n"
                + "\n".join(f"      {line}" for line in PANEL_MACROS_SQL.strip().splitlines())
                + "\n"
                "    properties:\n"
                "      database: ':memory:'\n"
                "mcp:\n"
                "  enabled: true\n"
                "  auth:\n"
                "    enabled: true\n"
                "    type: bearer\n"
                "    jwt-secret: " + JWT_SECRET + "\n"
                "    jwt-issuer: flapi\n"
            )

        log_path = os.path.join(tmpdir, "server.log")
        log_file = open(log_path, "w")
        proc = subprocess.Popen(
            [flapi_binary(), "-c", cfg_path, "-p", str(port), "--no-telemetry"],
            cwd=tmpdir,
            stdout=log_file,
            stderr=subprocess.STDOUT,
        )
        base_url = f"http://127.0.0.1:{port}"
        try:
            deadline = time.time() + 30
            while time.time() < deadline:
                if proc.poll() is not None:
                    break
                try:
                    if requests.get(f"{base_url}/mcp/health", timeout=1).status_code < 500:
                        break
                except requests.RequestException:
                    time.sleep(0.2)
            assert proc.poll() is None, open(log_path).read()
            yield base_url
        finally:
            if proc.poll() is None:
                proc.send_signal(signal.SIGTERM)
                proc.wait(timeout=10)
            log_file.close()


def _rpc(base_url: str, token: str, method: str, params=None):
    return requests.post(
        f"{base_url}/mcp/jsonrpc",
        headers={"Authorization": f"Bearer {token}", "Content-Type": "application/json"},
        json={"jsonrpc": "2.0", "id": f"id-{method}", "method": method, "params": params or {}},
        timeout=15,
    )


@pytest.mark.standalone_server
class TestDashboardPanelTool:
    def test_tools_list_exposes_dashboard_panel_without_row_data(self, dash_server):
        tok = _make_jwt("alice", ["planner"])
        res = _rpc(dash_server, tok, "tools/list")
        assert res.status_code == 200, res.text
        tools = res.json()["result"]["tools"]
        dp = next((t for t in tools if t["name"] == "dashboard_panel"), None)
        assert dp is not None, tools
        assert "carrier-decision" in dp["description"]
        assert "carrier_scorecard" in dp["description"]
        # Security: no panel row data leaked in tool description
        assert "NordicAir" not in dp["description"]
        assert "margin-secret" not in dp["description"]
        assert "dashboard" in dp["inputSchema"]["properties"]
        assert "panel" in dp["inputSchema"]["properties"]

    def test_panel_read_shapes_redacts_preserves_order_and_metadata(self, dash_server):
        tok = _make_jwt("alice", ["planner"])
        res = _rpc(
            dash_server,
            tok,
            "tools/call",
            {
                "name": "dashboard_panel",
                "arguments": {
                    "dashboard": "carrier-decision",
                    "panel": "carrier_scorecard",
                    "view": {"tab": "decision", "vars": {"route": "EU-US", "strategy": "express"}},
                },
            },
        )
        assert res.status_code == 200, res.text
        body = res.json()
        sc = body["result"]["structuredContent"]
        assert sc["columns"] == ["carrier", "on_time_pct", "delay_hours", "margin_secret"]
        assert sc["truncated"] is True  # 3 matching rows capped by max-rows=2
        assert sc["row_count"] == 2
        assert sc["title"] == "Carrier Scorecard"
        assert sc["subtitle"] == "On-time performance by carrier"
        assert sc["roles"]["carrier"] == "dimension"
        assert sc["roles"]["on_time_pct"] == "measure"
        assert sc["rows"][0]["carrier"] == "NordicAir"
        assert sc["rows"][0]["margin_secret"] == "<redacted>"
        assert "margin-secret" not in res.text
        # Exact SQL SELECT column order in serialized JSON text
        raw_text = body["result"]["content"][0]["text"]
        positions = [raw_text.index(f'"{c}"') for c in sc["columns"]]
        assert positions == sorted(positions), raw_text

    def test_rbac_denies_unauthorized_role_with_403(self, dash_server):
        viewer_tok = _make_jwt("bob", ["viewer"])
        res = _rpc(
            dash_server,
            viewer_tok,
            "tools/call",
            {
                "name": "dashboard_panel",
                "arguments": {"dashboard": "carrier-decision", "panel": "carrier_scorecard"},
            },
        )
        assert res.status_code == 403, res.text

    def test_invalid_dashboard_panel_var_and_injection_rejected(self, dash_server):
        tok = _make_jwt("alice", ["planner"])

        r_dash = _rpc(
            dash_server,
            tok,
            "tools/call",
            {"name": "dashboard_panel", "arguments": {"dashboard": "missing_dash", "panel": "carrier_scorecard"}},
        )
        assert r_dash.status_code == 400
        assert r_dash.json()["error"]["code"] == -32602
        assert "dashboard" in r_dash.json()["error"]["message"].lower()

        r_panel = _rpc(
            dash_server,
            tok,
            "tools/call",
            {"name": "dashboard_panel", "arguments": {"dashboard": "carrier-decision", "panel": "missing_panel"}},
        )
        assert r_panel.status_code == 400
        assert r_panel.json()["error"]["code"] == -32602
        assert "panel" in r_panel.json()["error"]["message"].lower()

        r_unlisted = _rpc(
            dash_server,
            tok,
            "tools/call",
            {
                "name": "dashboard_panel",
                "arguments": {
                    "dashboard": "carrier-decision",
                    "panel": "carrier_scorecard",
                    "view": {"vars": {"unlisted_var": "val"}},
                },
            },
        )
        assert r_unlisted.status_code == 400
        assert r_unlisted.json()["error"]["code"] == -32602
        assert "unlisted_var" in r_unlisted.json()["error"]["message"]

        r_sqli = _rpc(
            dash_server,
            tok,
            "tools/call",
            {
                "name": "dashboard_panel",
                "arguments": {
                    "dashboard": "carrier-decision",
                    "panel": "carrier_scorecard",
                    "view": {"vars": {"route": "EU-US' OR '1'='1"}},
                },
            },
        )
        assert r_sqli.status_code == 400
        assert r_sqli.json()["error"]["code"] == -32602
        assert "route" in r_sqli.json()["error"]["message"]

    def test_concurrent_calls_isolate_connection_scoped_variables(self, dash_server):
        tok = _make_jwt("alice", ["planner"])

        def _call(route_val: str, strategy_val: str) -> list[str]:
            r = _rpc(
                dash_server,
                tok,
                "tools/call",
                {
                    "name": "dashboard_panel",
                    "arguments": {
                        "dashboard": "carrier-decision",
                        "panel": "carrier_scorecard",
                        "view": {"vars": {"route": route_val, "strategy": strategy_val}},
                    },
                },
            )
            assert r.status_code == 200, r.text
            return [row["carrier"] for row in r.json()["result"]["structuredContent"]["rows"]]

        with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
            futs = []
            for i in range(16):
                if i % 2 == 0:
                    futs.append(("express", pool.submit(_call, "EU-US", "express")))
                else:
                    futs.append(("apac", pool.submit(_call, "APAC-EU", "economy")))
            for kind, fut in futs:
                carriers = fut.result(timeout=15)
                if kind == "express":
                    assert carriers == ["NordicAir", "EuroRail"]
                else:
                    assert carriers == ["PacificShip"]
