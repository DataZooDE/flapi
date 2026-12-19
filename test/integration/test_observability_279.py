"""Wave 3 Group 6B (#279): Observability & HTTP plumbing E2E tests.

Covers all 6 fixes against the real flapi binary:
1. flapi.url.has_query reflects query presence accurately.
2. GET /api/v1/_config/log-level reflects startup --log-level / FLAPI_LOG_LEVEL / flapi.yaml immediately.
3. REST GET/write audit entries and SERVER spans record real row_count / db.response.returned_rows.
4. flapi --validate-config does not create the audit log file (and succeeds when parent dir does not exist).
5. http.trusted-proxies opt-in X-Forwarded-For drives rate limiting and audit client_ip (with spoof resistance).
6. Paginated REST GET over remote HTTP Parquet/CSV avoids redundant double fetch (1 query pass, accurate total_count/next).
"""

import csv
import http.server
import json
import os
import signal
import socket
import subprocess
import tempfile
import threading
import time
from functools import partial
from typing import Any, Dict, Iterator, List, Optional

import pyarrow as pa
import pyarrow.parquet as pq
import pytest
import requests

from otel_helpers import Span, TracedServer, find_span, spans_from_file, traced_server

pytestmark = pytest.mark.standalone_server


def _repo_root() -> str:
    return os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))


def _flapi_binary() -> str:
    env_bin = os.getenv("FLAPI_BINARY")
    if env_bin and os.path.exists(env_bin):
        return env_bin
    build_type = os.getenv("FLAPI_BUILD_TYPE", "release")
    for candidate in (
        os.path.join(_repo_root(), "build", build_type, "flapi"),
        os.path.join(_repo_root(), "build", "release", "flapi"),
        os.path.join(_repo_root(), "build", "debug", "flapi"),
    ):
        if os.path.exists(candidate):
            return candidate
    pytest.skip("flapi binary not found")


def _free_port() -> int:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def _start_server(
    tmp: str,
    config_yaml: str,
    endpoints: Dict[str, str],
    extra_args: Optional[List[str]] = None,
    extra_env: Optional[Dict[str, str]] = None,
) -> Dict[str, Any]:
    sqls = os.path.join(tmp, "sqls")
    os.makedirs(sqls, exist_ok=True)
    for name, content in endpoints.items():
        with open(os.path.join(sqls, name), "w") as f:
            f.write(content)

    cfg_path = os.path.join(tmp, "flapi.yaml")
    with open(cfg_path, "w") as f:
        f.write(config_yaml)

    port = _free_port()
    log_path = os.path.join(tmp, "server.log")
    cmd = [_flapi_binary(), "-c", cfg_path, "-p", str(port), *(extra_args or [])]
    env = {**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1", **(extra_env or {})}

    with open(log_path, "w") as log:
        proc = subprocess.Popen(
            cmd,
            stdout=log,
            stderr=subprocess.STDOUT,
            cwd=tmp,
            env=env,
            preexec_fn=os.setsid,
        )

    base_url = f"http://127.0.0.1:{port}"
    deadline = time.time() + 60
    while time.time() < deadline:
        if proc.poll() is not None:
            with open(log_path) as fh:
                pytest.fail(f"server exited during startup:\n{fh.read()}")
        try:
            if requests.get(f"{base_url}/health/live", timeout=1).status_code == 200:
                return {"proc": proc, "base_url": base_url, "log_path": log_path, "cfg_path": cfg_path}
        except requests.RequestException:
            time.sleep(0.25)
    _stop_server({"proc": proc})
    pytest.fail("server never became live")


def _stop_server(server: Dict[str, Any]) -> None:
    proc = server["proc"]
    try:
        os.killpg(os.getpgid(proc.pid), signal.SIGTERM)
        proc.wait(timeout=10)
    except Exception:
        try:
            os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
        except Exception:
            pass


def _audit_lines(path: str) -> List[Dict[str, Any]]:
    if not os.path.exists(path):
        return []
    with open(path) as f:
        return [json.loads(line) for line in f if line.strip()]


# ---------------------------------------------------------------------------
# 1. flapi.url.has_query
# ---------------------------------------------------------------------------


def test_url_has_query_reflects_query_string():
    endpoints = {
        "items.yaml": "url-path: /items\nmethod: GET\ntemplate-source: items.sql\nconnection: [inmem]\n",
        "items.sql": "SELECT range AS id FROM range(5) ORDER BY id\n",
    }
    for server in traced_server(endpoints=endpoints):
        before_q = {s.span_id for s in server.spans()}
        r_with = requests.get(f"{server.base_url}/items?limit=2", timeout=10)
        assert r_with.status_code == 200
        server.wait_for_spans(
            lambda ss: any(
                s.is_server and s.span_id not in before_q and s.attributes.get("http.route") == "/items"
                for s in ss
            ),
            5,
            "missing span for /items?limit=2",
        )
        span_with = [
            s for s in server.spans()
            if s.is_server and s.span_id not in before_q and s.attributes.get("http.route") == "/items"
        ][-1]
        assert span_with.attributes.get("flapi.url.has_query") is True, span_with.attributes

        before_plain = {s.span_id for s in server.spans()}
        r_plain = requests.get(f"{server.base_url}/items", timeout=10)
        assert r_plain.status_code == 200
        server.wait_for_spans(
            lambda ss: any(
                s.is_server and s.span_id not in before_plain and s.attributes.get("http.route") == "/items"
                for s in ss
            ),
            5,
            "missing span for /items",
        )
        span_plain = [
            s for s in server.spans()
            if s.is_server and s.span_id not in before_plain and s.attributes.get("http.route") == "/items"
        ][-1]
        assert span_plain.attributes.get("flapi.url.has_query") is False, span_plain.attributes


# ---------------------------------------------------------------------------
# 2. GET /api/v1/_config/log-level reflects startup level
# ---------------------------------------------------------------------------


def test_config_service_log_level_reflects_startup_flag():
    token = "obs-279-secret-token-123456"
    with tempfile.TemporaryDirectory(prefix="flapi_loglevel_279_") as tmp:
        cfg = (
            "project-name: log-level-279\n"
            "project-description: test\n"
            "template:\n  path: ./sqls\n"
            "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n"
        )
        srv = _start_server(
            tmp,
            cfg,
            {
                "ping.yaml": "url-path: /ping\nmethod: GET\ntemplate-source: ping.sql\nconnection: [inmem]\n",
                "ping.sql": "SELECT 1 AS ok\n",
            },
            extra_args=["--config-service", "--config-service-token", token, "--log-level", "debug"],
        )
        try:
            r = requests.get(
                f"{srv['base_url']}/api/v1/_config/log-level",
                headers={"X-Config-Token": token},
                timeout=10,
            )
            assert r.status_code == 200, r.text
            assert r.json()["level"] == "debug", r.json()
        finally:
            _stop_server(srv)


# ---------------------------------------------------------------------------
# 3. REST audit row_count and span db.response.returned_rows
# ---------------------------------------------------------------------------


def test_rest_audit_row_count_and_returned_rows_span():
    with tempfile.TemporaryDirectory(prefix="flapi_rowcount_279_") as tmp:
        audit_path = os.path.join(tmp, "audit.jsonl")
        trace_path = os.path.join(tmp, "traces.jsonl")
        cfg = (
            "project-name: rowcount-279\n"
            "project-description: test\n"
            "template:\n  path: ./sqls\n"
            "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n"
            "audit:\n  enabled: true\n  sink: file\n  path: " + audit_path + "\n"
            "tracing:\n  enabled: true\n  exporter: otlp_file\n  capture: metadata\n"
            "  file:\n    path: " + trace_path + "\n"
            "  flush:\n    mode: on_response\n"
            "  sample:\n    type: always_on\n"
        )
        endpoints = {
            "items.yaml": "url-path: /items\nmethod: GET\ntemplate-source: items.sql\nconnection: [inmem]\n",
            "items.sql": "SELECT range AS id FROM range(10) ORDER BY id\n",
            "write_items.yaml": (
                "url-path: /write-items\nmethod: POST\ntemplate-source: write_items.sql\n"
                "connection: [inmem]\noperation:\n  type: write\n  returns-data: false\n  transaction: false\n"
                "request:\n  - field-name: base\n    field-in: body\n    required: true\n"
                "    validators:\n      - type: int\n"
            ),
            "write_items.sql": (
                "CREATE TEMP TABLE IF NOT EXISTS _obs279_w (id INT);\n"
                "INSERT INTO _obs279_w VALUES ({{params.base}}), ({{params.base}} + 1);\n"
            ),
        }
        srv = _start_server(tmp, cfg, endpoints)
        try:
            r1 = requests.get(f"{srv['base_url']}/items?limit=3", timeout=10)
            assert r1.status_code == 200
            assert len(r1.json()["data"]) == 3

            r2 = requests.get(f"{srv['base_url']}/items?limit=0", timeout=10)
            assert r2.status_code == 200
            assert len(r2.json()["data"]) == 0

            r3 = requests.post(f"{srv['base_url']}/write-items", json={"base": 10}, timeout=10)
            assert r3.status_code in (200, 201), r3.text
            assert r3.json()["rows_affected"] == 2

            deadline = time.time() + 5
            spans: List[Span] = []
            while time.time() < deadline:
                spans = spans_from_file(trace_path)
                srv_spans = [s for s in spans if s.is_server and s.attributes.get("http.route") in ("/items", "/write-items")]
                if len(srv_spans) >= 3:
                    break
                time.sleep(0.1)

            audit = _audit_lines(audit_path)
            by_req = {e["request_id"]: e for e in audit}

            id1 = r1.headers["X-Request-Id"]
            assert by_req[id1]["row_count"] == 3, by_req[id1]
            id2 = r2.headers["X-Request-Id"]
            assert by_req[id2]["row_count"] == 0, by_req[id2]
            id3 = r3.headers["X-Request-Id"]
            assert by_req[id3]["row_count"] == 2, by_req[id3]

            item_spans = [
                s for s in spans if s.is_server and s.attributes.get("http.route") == "/items"
            ]
            returned_vals = sorted(
                s.attributes.get("db.response.returned_rows") for s in item_spans
            )
            assert returned_vals == [0, 3], [s.attributes for s in item_spans]

            write_span = find_span(spans, attrs={"http.route": "/write-items"})
            assert write_span is not None
            assert write_span.attributes.get("db.response.returned_rows") == 2, write_span.attributes
        finally:
            _stop_server(srv)


# ---------------------------------------------------------------------------
# 4. --validate-config does not create audit file
# ---------------------------------------------------------------------------


def test_validate_config_does_not_create_audit_file():
    with tempfile.TemporaryDirectory(prefix="flapi_valcfg_279_") as tmp:
        sqls = os.path.join(tmp, "sqls")
        os.makedirs(sqls)
        with open(os.path.join(sqls, "ok.yaml"), "w") as f:
            f.write("url-path: /ok\nmethod: GET\ntemplate-source: ok.sql\nconnection: [inmem]\n")
        with open(os.path.join(sqls, "ok.sql"), "w") as f:
            f.write("SELECT 1 AS n\n")

        missing_parent_audit = os.path.join(tmp, "missing_dir", "nested", "audit.jsonl")
        cfg_path = os.path.join(tmp, "flapi.yaml")
        with open(cfg_path, "w") as f:
            f.write(
                "project-name: validate-audit-279\n"
                "project-description: test\n"
                "template:\n  path: ./sqls\n"
                "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n"
                f"audit:\n  enabled: true\n  sink: file\n  path: {missing_parent_audit}\n"
            )

        res = subprocess.run(
            [_flapi_binary(), "-c", cfg_path, "--validate-config"],
            capture_output=True,
            text=True,
            cwd=tmp,
            env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"},
            timeout=15,
        )
        assert res.returncode == 0, res.stdout + res.stderr
        assert not os.path.exists(os.path.join(tmp, "missing_dir")), "validate-config created audit dir!"
        assert not os.path.exists(missing_parent_audit)

        existing_audit = os.path.join(tmp, "existing_audit.jsonl")
        with open(cfg_path, "w") as f:
            f.write(
                "project-name: validate-audit-279\n"
                "project-description: test\n"
                "template:\n  path: ./sqls\n"
                "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n"
                f"audit:\n  enabled: true\n  sink: file\n  path: {existing_audit}\n"
            )
        res2 = subprocess.run(
            [_flapi_binary(), "-c", cfg_path, "--validate-config"],
            capture_output=True,
            text=True,
            cwd=tmp,
            env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"},
            timeout=15,
        )
        assert res2.returncode == 0, res2.stdout + res2.stderr
        assert not os.path.exists(existing_audit), "validate-config created audit.jsonl!"


# ---------------------------------------------------------------------------
# 5. Trusted-proxy X-Forwarded-For (rate limit + audit client_ip)
# ---------------------------------------------------------------------------


def test_trusted_proxy_xff_for_rate_limit_and_audit():
    ep = {
        "lim.yaml": (
            "url-path: /lim\nmethod: GET\ntemplate-source: lim.sql\nconnection: [inmem]\n"
            "rate-limit:\n  enabled: true\n  max: 2\n  interval: 60\n  key: ip\n"
        ),
        "lim.sql": "SELECT 1 AS n\n",
    }

    # Case A: No trusted-proxies -> X-Forwarded-For must be ignored
    with tempfile.TemporaryDirectory(prefix="flapi_xff_untrusted_") as tmp:
        audit_path = os.path.join(tmp, "audit.jsonl")
        cfg = (
            "project-name: xff-untrusted\n"
            "project-description: test\n"
            "template:\n  path: ./sqls\n"
            "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n"
            f"audit:\n  enabled: true\n  sink: file\n  path: {audit_path}\n"
        )
        srv = _start_server(tmp, cfg, ep)
        try:
            reqs = []
            for idx in range(3):
                r = requests.get(
                    f"{srv['base_url']}/lim",
                    headers={"X-Forwarded-For": f"203.0.113.{10 + idx}"},
                    timeout=10,
                )
                reqs.append(r)
            statuses = [r.status_code for r in reqs]
            assert statuses == [200, 200, 429], f"untrusted XFF bypassed IP limit: {statuses}"

            by_req = {e["request_id"]: e for e in _audit_lines(audit_path)}
            for r in reqs:
                ev = by_req.get(r.headers["X-Request-Id"])
                assert ev is not None, f"missing audit line for {r.headers['X-Request-Id']}"
                assert ev.get("client_ip") == "127.0.0.1", ev
        finally:
            _stop_server(srv)

    # Case B: http.trusted-proxies configured -> right-most untrusted IP used
    with tempfile.TemporaryDirectory(prefix="flapi_xff_trusted_") as tmp:
        audit_path = os.path.join(tmp, "audit.jsonl")
        cfg = (
            "project-name: xff-trusted\n"
            "project-description: test\n"
            "template:\n  path: ./sqls\n"
            "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n"
            f"audit:\n  enabled: true\n  sink: file\n  path: {audit_path}\n"
            "http:\n  trusted-proxies:\n    - \"127.0.0.1/32\"\n    - \"10.0.0.0/8\"\n"
        )
        srv = _start_server(tmp, cfg, ep)
        try:
            # Client A: 203.0.113.10 behind trusted hops, with forged leading IP
            r1 = requests.get(
                f"{srv['base_url']}/lim",
                headers={"X-Forwarded-For": "198.51.100.1, 203.0.113.10, 10.0.0.5"},
                timeout=10,
            )
            r2 = requests.get(
                f"{srv['base_url']}/lim",
                headers={"X-Forwarded-For": "198.51.100.2, 203.0.113.10, 127.0.0.1"},
                timeout=10,
            )
            # Rotating forged left entry still hits 203.0.113.10 -> 429
            r3 = requests.get(
                f"{srv['base_url']}/lim",
                headers={"X-Forwarded-For": "198.51.100.99, 203.0.113.10, 10.0.0.8"},
                timeout=10,
            )
            # Client B: 203.0.113.11 gets independent bucket -> 200
            r4 = requests.get(
                f"{srv['base_url']}/lim",
                headers={"X-Forwarded-For": "198.51.100.99, 203.0.113.11, 10.0.0.8"},
                timeout=10,
            )
            assert [r1.status_code, r2.status_code, r3.status_code, r4.status_code] == [200, 200, 429, 200]

            lines = _audit_lines(audit_path)
            by_req = {e["request_id"]: e for e in lines}
            assert by_req[r1.headers["X-Request-Id"]].get("client_ip") == "203.0.113.10"
            assert by_req[r2.headers["X-Request-Id"]].get("client_ip") == "203.0.113.10"
            assert by_req[r3.headers["X-Request-Id"]].get("client_ip") == "203.0.113.10"
            assert by_req[r4.headers["X-Request-Id"]].get("client_ip") == "203.0.113.11"
        finally:
            _stop_server(srv)


# ---------------------------------------------------------------------------
# 6. Remote HTTP Parquet/CSV paginated REST GET avoids double fetch
# ---------------------------------------------------------------------------


class _CountingHandler(http.server.SimpleHTTPRequestHandler):
    counts: Dict[str, Dict[str, int]] = {}
    lock = threading.Lock()

    def _record(self, method: str) -> None:
        with self.lock:
            bucket = self.counts.setdefault(self.path, {})
            bucket[method] = bucket.get(method, 0) + 1

    def do_HEAD(self) -> None:
        self._record("HEAD")
        super().do_HEAD()

    def do_GET(self) -> None:
        self._record("GET")
        super().do_GET()

    def log_message(self, format: str, *args: Any) -> None:
        pass


def test_remote_http_paginated_get_avoids_double_fetch():
    with tempfile.TemporaryDirectory(prefix="flapi_remote_page_279_") as tmp:
        data_dir = os.path.join(tmp, "http_data")
        os.makedirs(data_dir)
        parquet_path = os.path.join(data_dir, "items.parquet")
        csv_path = os.path.join(data_dir, "items.csv")

        ids = list(range(250))
        names = [f"item_{i}" for i in ids]
        table = pa.table({"id": pa.array(ids, type=pa.int64()), "name": pa.array(names, type=pa.string())})
        pq.write_table(table, parquet_path)
        with open(csv_path, "w", newline="") as cf:
            writer = csv.writer(cf)
            writer.writerow(["id", "name"])
            for i, n in zip(ids, names):
                writer.writerow([i, n])

        handler_cls = partial(_CountingHandler, directory=data_dir)
        httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler_cls)
        http_port = httpd.server_address[1]
        t = threading.Thread(target=httpd.serve_forever, daemon=True)
        t.start()

        trace_path = os.path.join(tmp, "traces.jsonl")
        cfg = (
            "project-name: remote-page-279\n"
            "project-description: test\n"
            "template:\n  path: ./sqls\n"
            "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n"
            "tracing:\n  enabled: true\n  exporter: otlp_file\n  capture: metadata\n"
            f"  file:\n    path: {trace_path}\n"
            "  flush:\n    mode: on_response\n"
            "  sample:\n    type: always_on\n"
        )
        endpoints = {
            "remote_pq.yaml": "url-path: /remote-pq\nmethod: GET\ntemplate-source: remote_pq.sql\nconnection: [inmem]\n",
            "remote_pq.sql": f"SELECT id, name FROM read_parquet('http://127.0.0.1:{http_port}/items.parquet') ORDER BY id\n",
            "remote_csv.yaml": "url-path: /remote-csv\nmethod: GET\ntemplate-source: remote_csv.sql\nconnection: [inmem]\n",
            "remote_csv.sql": f"SELECT id, name FROM read_csv('http://127.0.0.1:{http_port}/items.csv') ORDER BY id\n",
        }

        srv = _start_server(tmp, cfg, endpoints)
        try:
            # Measure single-query HTTP requests via short-page read (limit=1000 > 250 rows)
            with _CountingHandler.lock:
                _CountingHandler.counts.clear()
            r_pq_single = requests.get(f"{srv['base_url']}/remote-pq?limit=1000&offset=0", timeout=15)
            assert r_pq_single.status_code == 200, r_pq_single.text
            assert r_pq_single.json()["total_count"] == 250
            with _CountingHandler.lock:
                single_pq_reqs = dict(_CountingHandler.counts.get("/items.parquet", {}))

            # Parquet first page (10 of 250): must run 1 DuckDB query and match single-query HTTP fetches
            with _CountingHandler.lock:
                _CountingHandler.counts.clear()
            before_pq = {s.span_id for s in spans_from_file(trace_path)}
            r_pq = requests.get(f"{srv['base_url']}/remote-pq?limit=10&offset=0", timeout=15)
            assert r_pq.status_code == 200, r_pq.text
            body_pq = r_pq.json()
            assert [row["id"] for row in body_pq["data"]] == list(range(10)), body_pq
            assert body_pq["total_count"] == 250, body_pq
            assert "offset=10" in body_pq["next"], body_pq
            assert "__flapi_window_total_count" not in body_pq["data"][0]

            with _CountingHandler.lock:
                pq_reqs = dict(_CountingHandler.counts.get("/items.parquet", {}))
            assert pq_reqs.get("HEAD", 0) <= single_pq_reqs.get("HEAD", 0), (
                f"remote Parquet paginated GET fetched twice: paginated={pq_reqs} vs single={single_pq_reqs}"
            )
            assert pq_reqs.get("GET", 0) <= single_pq_reqs.get("GET", 0), (
                f"remote Parquet paginated GET fetched twice: paginated={pq_reqs} vs single={single_pq_reqs}"
            )

            deadline = time.time() + 5
            while time.time() < deadline:
                all_spans = spans_from_file(trace_path)
                srv_sp = [
                    s for s in all_spans
                    if s.is_server and s.span_id not in before_pq and s.attributes.get("http.route") == "/remote-pq"
                ]
                if srv_sp:
                    db_children = [s for s in all_spans if s.parent_span_id == srv_sp[-1].span_id and s.attributes.get("db.system.name") == "duckdb"]
                    assert len(db_children) == 1, f"expected 1 DuckDB span, got {len(db_children)}: {[c.name for c in db_children]}"
                    break
                time.sleep(0.1)
            else:
                pytest.fail("missing trace span for /remote-pq")

            # Measure single-query HTTP requests for CSV
            with _CountingHandler.lock:
                _CountingHandler.counts.clear()
            r_csv_single = requests.get(f"{srv['base_url']}/remote-csv?limit=1000&offset=0", timeout=15)
            assert r_csv_single.status_code == 200, r_csv_single.text
            with _CountingHandler.lock:
                single_csv_reqs = dict(_CountingHandler.counts.get("/items.csv", {}))

            # CSV first page (10 of 250): must fetch CSV in one pass (no double download)
            with _CountingHandler.lock:
                _CountingHandler.counts.clear()
            r_csv = requests.get(f"{srv['base_url']}/remote-csv?limit=10&offset=0", timeout=15)
            assert r_csv.status_code == 200, r_csv.text
            body_csv = r_csv.json()
            assert [row["id"] for row in body_csv["data"]] == list(range(10)), body_csv
            assert body_csv["total_count"] == 250, body_csv
            with _CountingHandler.lock:
                csv_reqs = dict(_CountingHandler.counts.get("/items.csv", {}))
            assert csv_reqs.get("GET", 0) <= single_csv_reqs.get("GET", 0), (
                f"remote CSV paginated GET fetched twice: paginated={csv_reqs} vs single={single_csv_reqs}"
            )

            # Past-the-end page still returns exact total_count=250
            r_end = requests.get(f"{srv['base_url']}/remote-pq?limit=10&offset=300", timeout=15)
            assert r_end.status_code == 200
            body_end = r_end.json()
            assert body_end["data"] == []
            assert body_end["total_count"] == 250
            assert body_end["next"] == ""
        finally:
            _stop_server(srv)
            httpd.shutdown()
            httpd.server_close()


def test_mcp_audit_includes_client_ip_and_log_level_hardening():
    """CC-07 & CC-17: MCP tools/call audit records client_ip; log-level validates types and syncs with MCP."""
    token = "obs-cc07-cc17-token-123456"
    with tempfile.TemporaryDirectory(prefix="flapi_cc07_cc17_") as tmp:
        audit_path = os.path.join(tmp, "audit.jsonl")
        cfg = (
            "project-name: obs-cc07-cc17\n"
            "project-description: test\n"
            "template:\n  path: ./sqls\n"
            "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n"
            "mcp:\n  enabled: true\n"
            f"audit:\n  enabled: true\n  sink: file\n  path: {audit_path}\n"
            "http:\n  trusted-proxies:\n    - \"127.0.0.1/32\"\n"
        )
        srv = _start_server(
            tmp,
            cfg,
            {
                "echo.yaml": (
                    "url-path: /echo\nmethod: GET\ntemplate-source: echo.sql\nconnection: [inmem]\n"
                    "mcp-tool:\n  name: echo_tool\n  description: Echo\n"
                ),
                "echo.sql": "SELECT 1 AS ok\n",
            },
            extra_args=["--config-service", "--config-service-token", token, "--log-level", "info"],
        )
        try:
            # CC-07: non-string level returns 400 (not 500)
            for bad_val in (123, None, True, ["debug"]):
                r_bad = requests.put(
                    f"{srv['base_url']}/api/v1/_config/log-level",
                    headers={"X-Config-Token": token},
                    json={"level": bad_val},
                    timeout=10,
                )
                assert r_bad.status_code == 400, f"{bad_val!r} -> {r_bad.status_code}: {r_bad.text}"

            # CC-07: MCP logging/setLevel is reflected by GET /api/v1/_config/log-level
            r_mcp_lvl = requests.post(
                f"{srv['base_url']}/mcp/jsonrpc",
                json={"jsonrpc": "2.0", "id": "lvl1", "method": "logging/setLevel", "params": {"level": "warning"}},
                timeout=10,
            )
            assert r_mcp_lvl.status_code == 200, r_mcp_lvl.text
            r_get_lvl = requests.get(
                f"{srv['base_url']}/api/v1/_config/log-level",
                headers={"X-Config-Token": token},
                timeout=10,
            )
            assert r_get_lvl.status_code == 200
            assert r_get_lvl.json()["level"] == "warning", r_get_lvl.json()

            # CC-07: concurrent GET / PUT /api/v1/_config/log-level stays consistent & crash-free
            errors = []

            def _toggle(idx: int) -> None:
                lvl = "debug" if idx % 2 == 0 else "info"
                try:
                    rp = requests.put(
                        f"{srv['base_url']}/api/v1/_config/log-level",
                        headers={"X-Config-Token": token},
                        json={"level": lvl},
                        timeout=10,
                    )
                    if rp.status_code != 200:
                        errors.append(f"PUT {rp.status_code}: {rp.text}")
                    rg = requests.get(
                        f"{srv['base_url']}/api/v1/_config/log-level",
                        headers={"X-Config-Token": token},
                        timeout=10,
                    )
                    if rg.status_code != 200 or rg.json().get("level") not in ("debug", "info", "warning", "error"):
                        errors.append(f"GET {rg.status_code}: {rg.text}")
                except Exception as exc:
                    errors.append(str(exc))

            threads = [threading.Thread(target=_toggle, args=(i,)) for i in range(12)]
            for th in threads:
                th.start()
            for th in threads:
                th.join()
            assert not errors, errors

            # CC-17: MCP tools/call audit event includes client_ip
            r_call = requests.post(
                f"{srv['base_url']}/mcp/jsonrpc",
                headers={"X-Forwarded-For": "203.0.113.55"},
                json={"jsonrpc": "2.0", "id": "c1", "method": "tools/call", "params": {"name": "echo_tool", "arguments": {}}},
                timeout=10,
            )
            assert r_call.status_code == 200, r_call.text
            lines = _audit_lines(audit_path)
            mcp_events = [e for e in lines if e.get("method") == "tools/call" and e.get("target") == "echo_tool"]
            assert mcp_events, f"missing MCP audit event in {lines}"
            assert mcp_events[-1].get("client_ip") == "203.0.113.55", mcp_events[-1]
        finally:
            _stop_server(srv)
