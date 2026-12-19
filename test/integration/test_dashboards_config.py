"""E2E tests for #307: loading dashboard scripts, resources, reload, and lint failures."""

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

CONFIG_TOKEN = "dash-cfg-token-123456"

# Real DuckDB SQL macros implementing the versioned planner/lint contract
# (anofox_lint_dashboard / anofox_plan_dashboard) against realistic SQL scripts.
CONTRACT_MACROS_SQL = """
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
    (1, 'NordicAir', 'EU-US', 'express', 97.4, 0.5, 'margin-a'),
    (2, 'AtlanticCargo', 'EU-US', 'express', 84.1, 3.2, 'margin-b'),
    (3, 'EuroRail', 'EU-US', 'economy', 91.0, 1.4, 'margin-c'),
    (4, 'PacificShip', 'APAC-EU', 'economy', 88.5, 2.1, 'margin-d')
) AS v(shipment_id, carrier, route, strategy, on_time_pct, delay_hours, margin_secret)
WHERE NOT EXISTS (SELECT 1 FROM shipments);

CREATE OR REPLACE MACRO anofox_lint_dashboard(script_sql) AS (
    CASE
        WHEN instr(script_sql, 'BROKEN_PANEL_TOKEN') > 0 THEN
            '[{"severity":"error","panel":"broken_kpi","message":"Column missing_metric not found in shipments"}]'
        WHEN instr(script_sql, 'WARN_UNNAMED_PANEL') > 0 THEN
            '[{"severity":"warning","panel":"panel_2","message":"Unnamed panel addressed by position"}]'
        ELSE '[]'
    END
);

CREATE OR REPLACE MACRO anofox_plan_dashboard(script_sql) AS (
    json_object(
        'version', '1.0',
        'setup_sql', 'SELECT 1;',
        'tabs', json_array(
            json_object(
                'id', 'decision',
                'title', 'Carrier Decision',
                'panels', CASE
                    WHEN instr(script_sql, 'UPDATED_DASH_V2') > 0 THEN json_array(
                        json_object(
                            'name', 'carrier_scorecard',
                            'title', 'Carrier Scorecard v2',
                            'subtitle', 'Updated on-time rank',
                            'sql', 'SELECT carrier, on_time_pct, delay_hours, margin_secret FROM shipments WHERE route = getvariable(''route'') AND strategy = getvariable(''strategy'') ORDER BY on_time_pct DESC',
                            'roles', json_object('carrier', 'dimension', 'on_time_pct', 'measure', 'delay_hours', 'measure')
                        ),
                        json_object(
                            'name', 'route_summary',
                            'title', 'Route Summary',
                            'subtitle', 'Aggregate metrics',
                            'sql', 'SELECT route, count(*) AS total_carriers FROM shipments GROUP BY route ORDER BY route',
                            'roles', json_object('route', 'dimension', 'total_carriers', 'measure')
                        )
                    )
                    ELSE json_array(
                        json_object(
                            'name', 'carrier_scorecard',
                            'title', 'Carrier Scorecard',
                            'subtitle', 'On-time vs delay by carrier',
                            'sql', 'SELECT carrier, on_time_pct, delay_hours, margin_secret FROM shipments WHERE route = getvariable(''route'') AND strategy = getvariable(''strategy'') ORDER BY on_time_pct DESC',
                            'roles', json_object('carrier', 'dimension', 'on_time_pct', 'measure', 'delay_hours', 'measure')
                        )
                    )
                END
            )
        ),
        'vars', json_array(
            json_object('name', 'route', 'type', 'string', 'default', 'EU-US', 'options', json_array('EU-US', 'APAC-EU')),
            json_object('name', 'strategy', 'type', 'string', 'default', 'express', 'options', json_array('express', 'economy')),
            json_object('name', 'hidden_internal', 'type', 'string', 'default', 'x', 'options', json_array('x'))
        )
    )::VARCHAR
);
"""


def _write_dashboard_project(
    dirpath: str,
    port: int,
    *,
    broken_lint: bool = False,
    warn_lint: bool = False,
) -> str:
    sqls = os.path.join(dirpath, "sqls")
    dash_dir = os.path.join(dirpath, "dashboards")
    os.makedirs(sqls, exist_ok=True)
    os.makedirs(dash_dir, exist_ok=True)

    init_path = os.path.join(dirpath, "init_contract.sql")
    with open(init_path, "w") as f:
        f.write(CONTRACT_MACROS_SQL)

    script_flags = []
    if broken_lint:
        script_flags.append("-- BROKEN_PANEL_TOKEN")
    if warn_lint:
        script_flags.append("-- WARN_UNNAMED_PANEL")
    with open(os.path.join(sqls, "carrier-decision.sql"), "w") as f:
        f.write(
            "-- @vars route strategy\n"
            + "\n".join(script_flags)
            + "\nSELECT carrier, on_time_pct, delay_hours FROM shipments;\n"
        )

    with open(os.path.join(sqls, "carrier-decision.yaml"), "w") as f:
        f.write(
            "dashboard:\n"
            "  id: carrier-decision\n"
            "  source: carrier-decision.sql\n"
            "  connection: [ncr]\n"
            "  allowed-roles: [planner, viewer]\n"
            "  vars: [route, strategy]\n"
            "  max-rows: 100\n"
            "  redact-columns: [margin_secret]\n"
        )

    if not broken_lint:
        with open(os.path.join(dash_dir, "regional-overview.sql"), "w") as f:
            f.write("SELECT route, count(*) AS total_carriers FROM shipments GROUP BY route;\n")
        with open(os.path.join(dash_dir, "regional-overview.yaml"), "w") as f:
            f.write(
                "dashboard:\n"
                "  id: regional-overview\n"
                "  source: regional-overview.sql\n"
                "  connection: [ncr]\n"
                "  vars: [route]\n"
            )

    cfg_path = os.path.join(dirpath, "flapi.yaml")
    init_escaped = init_path.replace("'", "''")
    with open(cfg_path, "w") as f:
        f.write(
            "project-name: dash-config-test\n"
            "project-description: Dashboard config loading E2E test\n"
            f"http-port: {port}\n"
            "template:\n"
            "  path: ./sqls\n"
            "connections:\n"
            "  ncr:\n"
            f"    init: |\n"
            + "\n".join(f"      {line}" for line in CONTRACT_MACROS_SQL.strip().splitlines())
            + "\n"
            "    properties:\n"
            "      database: ':memory:'\n"
            "mcp:\n"
            "  enabled: true\n"
        )
    return cfg_path


def _rpc(base_url: str, method: str, params=None):
    return requests.post(
        f"{base_url}/mcp/jsonrpc",
        headers={"Content-Type": "application/json"},
        json={"jsonrpc": "2.0", "id": f"id-{method}", "method": method, "params": params or {}},
        timeout=10,
    )


@pytest.mark.standalone_server
class TestDashboardConfig:
    def test_dashboard_loads_and_exposes_describing_resource_and_hot_reload(self):
        port = free_port()
        with tempfile.TemporaryDirectory(prefix="flapi_dash_cfg_") as tmpdir:
            cfg_path = _write_dashboard_project(tmpdir, port, warn_lint=True)
            log_path = os.path.join(tmpdir, "server.log")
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
                ],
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

                # 1. resources/list includes both template.path and dashboards/ dir dashboards
                rlist = _rpc(base_url, "resources/list")
                assert rlist.status_code == 200, rlist.text
                uris = [r["uri"] for r in rlist.json()["result"]["resources"]]
                assert "flapi://dashboards/carrier-decision" in uris
                assert "flapi://dashboards/regional-overview" in uris

                # 2. resources/read returns tabs, panels, roles, vars (filtered), view_schema; never row data
                rread = _rpc(base_url, "resources/read", {"uri": "flapi://dashboards/carrier-decision"})
                assert rread.status_code == 200, rread.text
                content = rread.json()["result"]["contents"][0]
                assert content["mimeType"] == "application/json"
                spec = json.loads(content["text"])
                assert spec["id"] == "carrier-decision"
                assert len(spec["tabs"]) == 1
                assert spec["tabs"][0]["panels"][0]["name"] == "carrier_scorecard"
                assert spec["tabs"][0]["panels"][0]["roles"]["carrier"] == "dimension"
                var_names = [v["name"] for v in spec["vars"]]
                assert var_names == ["route", "strategy"]
                assert "view_schema" in spec
                assert "NordicAir" not in content["text"]

                # 3. Hot reload picks up updated dashboard script and pushes SSE notifications
                ev_q: queue.Queue = queue.Queue()
                stop_evt = threading.Event()
                ready_evt = threading.Event()

                def _sse():
                    with httpx.Client(timeout=httpx.Timeout(connect=5.0, read=None, write=5.0, pool=5.0)) as c:
                        with c.stream("GET", f"{base_url}/mcp/jsonrpc", headers={"Accept": "text/event-stream"}) as resp:
                            assert resp.status_code == 200
                            ready_evt.set()
                            for line in resp.iter_lines():
                                if stop_evt.is_set():
                                    break
                                if line.startswith("data: "):
                                    ev_q.put(json.loads(line[6:]))

                t = threading.Thread(target=_sse, daemon=True)
                t.start()
                assert ready_evt.wait(timeout=5)

                with open(os.path.join(tmpdir, "sqls", "carrier-decision.sql"), "w") as f:
                    f.write("-- UPDATED_DASH_V2\nSELECT 1;\n")

                rel = requests.post(
                    f"{base_url}/api/v1/_config/endpoints/reload-file",
                    headers={"X-Config-Token": CONFIG_TOKEN, "Content-Type": "application/json"},
                    json={"file": "sqls/carrier-decision.yaml"},
                    timeout=10,
                )
                assert rel.status_code == 200, rel.text

                seen_methods = set()
                dl = time.time() + 2.0
                while time.time() < dl and len(seen_methods) < 2:
                    try:
                        seen_methods.add(ev_q.get(timeout=0.2).get("method"))
                    except queue.Empty:
                        pass
                stop_evt.set()
                t.join(timeout=2)
                assert "notifications/resources/list_changed" in seen_methods
                assert "notifications/tools/list_changed" in seen_methods

                rread2 = _rpc(base_url, "resources/read", {"uri": "flapi://dashboards/carrier-decision"})
                spec2 = json.loads(rread2.json()["result"]["contents"][0]["text"])
                panel_names = [p["name"] for p in spec2["tabs"][0]["panels"]]
                assert "route_summary" in panel_names

                # 4. Cross-type reload: REST endpoint <-> dashboard cleans up stale entries
                with open(os.path.join(tmpdir, "sqls", "morph.sql"), "w") as f:
                    f.write("SELECT 42 AS answer\n")
                with open(os.path.join(tmpdir, "sqls", "morph.yaml"), "w") as f:
                    f.write("url-path: /morph\nmethod: GET\ntemplate-source: morph.sql\nconnection: [ncr]\n")
                r_ep = requests.post(
                    f"{base_url}/api/v1/_config/endpoints/reload-file",
                    headers={"X-Config-Token": CONFIG_TOKEN, "Content-Type": "application/json"},
                    json={"file": "sqls/morph.yaml"},
                    timeout=10,
                )
                assert r_ep.status_code in (200, 201), r_ep.text
                assert requests.get(f"{base_url}/morph", timeout=5).status_code == 200

                with open(os.path.join(tmpdir, "sqls", "morph.yaml"), "w") as f:
                    f.write("dashboard:\n  id: morphed-dash\n  source: morph.sql\n  connection: [ncr]\n")
                r_dash = requests.post(
                    f"{base_url}/api/v1/_config/endpoints/reload-file",
                    headers={"X-Config-Token": CONFIG_TOKEN, "Content-Type": "application/json"},
                    json={"file": "sqls/morph.yaml"},
                    timeout=10,
                )
                assert r_dash.status_code in (200, 201), r_dash.text
                assert requests.get(f"{base_url}/morph", timeout=5).status_code == 404
                rlist_after = _rpc(base_url, "resources/list")
                assert "flapi://dashboards/morphed-dash" in [r["uri"] for r in rlist_after.json()["result"]["resources"]]
            finally:
                if proc.poll() is None:
                    proc.send_signal(signal.SIGTERM)
                    proc.wait(timeout=10)
                log_file.close()

            with open(log_path) as f:
                log_text = f.read()
            assert "panel_2" in log_text or "Unnamed panel" in log_text

    def test_lint_error_fails_startup_and_validate_config_naming_panel(self):
        port = free_port()
        with tempfile.TemporaryDirectory(prefix="flapi_dash_bad_") as tmpdir:
            cfg_path = _write_dashboard_project(tmpdir, port, broken_lint=True)

            # 1. --validate-config fails non-zero and names the offending panel
            val = subprocess.run(
                [flapi_binary(), "-c", cfg_path, "--validate-config", "--no-telemetry"],
                cwd=tmpdir,
                capture_output=True,
                text=True,
                timeout=30,
            )
            combined_val = val.stdout + val.stderr
            assert val.returncode != 0, combined_val
            assert "broken_kpi" in combined_val, combined_val

            # 2. Normal server startup also fails non-zero and names the offending panel
            srv = subprocess.run(
                [flapi_binary(), "-c", cfg_path, "-p", str(port), "--no-telemetry"],
                cwd=tmpdir,
                capture_output=True,
                text=True,
                timeout=30,
            )
            combined_srv = srv.stdout + srv.stderr
            assert srv.returncode != 0, combined_srv
            assert "broken_kpi" in combined_srv, combined_srv
