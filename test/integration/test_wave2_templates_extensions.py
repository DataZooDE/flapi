"""Wave 2 Group 5 E2E tests (#277 Templates & #278 Extensions & Connections).

All tests drive the real built `flapi` binary over HTTP or CLI (`--validate-config`,
`extensions install`, `pack --with-extensions`).
"""
import functools
import http.server
import os
import shutil
import socketserver
import subprocess
import tempfile
import threading
import time

import pytest
import requests

from otel_helpers import flapi_binary, free_port

pytestmark = pytest.mark.standalone_server

TOKEN = "wave2-token"


def _start_server(cfg_path, cwd, port, extra_args=None, extra_env=None):
    log_path = os.path.join(cwd, "server.log")
    cmd = [
        flapi_binary(), "-c", cfg_path, "-p", str(port),
        "--log-level", "info",
    ] + (extra_args or [])
    env = {**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1", **(extra_env or {})}
    proc = subprocess.Popen(
        cmd, stdout=open(log_path, "w"), stderr=subprocess.STDOUT, cwd=cwd, env=env
    )
    base = f"http://127.0.0.1:{port}"
    deadline = time.time() + 60
    while time.time() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"server exited early ({proc.returncode}):\n{open(log_path).read()}")
        try:
            if requests.get(f"{base}/health/live", timeout=2).status_code == 200:
                return proc, base, log_path
        except requests.RequestException:
            pass
        time.sleep(0.15)
    proc.terminate()
    proc.wait(timeout=15)
    raise RuntimeError(f"server timed out:\n{open(log_path).read()}")


def _stop_server(proc):
    if proc and proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=10)


def test_double_brace_enum_literal_and_returning_literal_e2e(tmp_path):
    """#277.1 & #277.3: double braces in enum/literal/DATE sites work AND 'RETURNING' literal does not spoof RETURNING."""
    sqls = tmp_path / "sqls"
    sqls.mkdir()
    (sqls / "items.yaml").write_text(
        "url-path: /items\n"
        "method: GET\n"
        "template-source: items.sql\n"
        "connection: [mem]\n"
        "with-pagination: false\n"
        "request:\n"
        "  - field-name: sort\n"
        "    field-in: query\n"
        "    required: false\n"
        "    default: id\n"
        "    validators:\n"
        "      - type: enum\n"
        "        allowedValues: [id, name]\n"
        "  - field-name: label\n"
        "    field-in: query\n"
        "    required: false\n"
        "    default: ok\n"
        "    validators:\n"
        "      - type: string\n"
        "  - field-name: since\n"
        "    field-in: query\n"
        "    required: false\n"
        "    default: '2024-01-01'\n"
        "    validators:\n"
        "      - type: date\n"
    )
    (sqls / "items.sql").write_text(
        "SELECT * FROM (\n"
        "  VALUES (1, 'ok', DATE '2024-05-01'), (2, 'ok', DATE '2024-06-01')\n"
        ") AS t(id, name, d)\n"
        "WHERE name = '{{ params.label }}' AND d >= DATE '{{ params.since }}'\n"
        "ORDER BY {{ params.sort }} DESC\n"
    )
    (sqls / "write_item.yaml").write_text(
        "url-path: /items\n"
        "method: POST\n"
        "operation:\n"
        "  type: write\n"
        "  returns-data: false\n"
        "request:\n"
        "  - field-name: name\n"
        "    field-in: body\n"
        "    required: true\n"
        "    validators:\n"
        "      - type: string\n"
        "template-source: write_item.sql\n"
        "connection: [mem]\n"
    )
    (sqls / "write_item.sql").write_text(
        "CREATE TABLE IF NOT EXISTS log_items (name VARCHAR);\n"
        "INSERT INTO log_items VALUES ('{{{ params.name }}}');\n"
    )
    cfg = tmp_path / "flapi.yaml"
    cfg.write_text(
        "project-name: w2-tpl\nproject-description: t\ntemplate:\n  path: ./sqls\n"
        "connections:\n  mem:\n    properties:\n      database: ':memory:'\n"
    )
    port = free_port()
    proc, base, _ = _start_server(str(cfg), str(tmp_path), port)
    try:
        r = requests.get(f"{base}/items?sort=id&label=ok&since=2024-01-01", timeout=15)
        assert r.status_code == 200, r.text
        rows = r.json()
        assert [row["id"] for row in rows] == [2, 1], rows

        w = requests.post(f"{base}/items", json={"name": "RETURNING"}, timeout=15)
        assert w.status_code in (200, 201), w.text
        body = w.json()
        assert body["rows_affected"] == 1, body
        assert "data" not in body or body["data"] is None, body
    finally:
        _stop_server(proc)


def test_validate_only_triple_brace_conn_and_supplied_params(tmp_path):
    """#277.4: validate_only=1 does not report '{conn.path' or supplied params as undefined variables."""
    sqls = tmp_path / "sqls"
    sqls.mkdir()
    (tmp_path / "data.csv").write_text("id,name\n1,alice\n")
    (sqls / "q.yaml").write_text(
        "url-path: /q\nmethod: GET\ntemplate-source: q.sql\nconnection: [src]\n"
        "request:\n"
        "  - field-name: id\n    field-in: query\n    required: false\n    validators: [{type: int}]\n"
    )
    (sqls / "q.sql").write_text("SELECT 1\n")
    cfg = tmp_path / "flapi.yaml"
    cfg.write_text(
        "project-name: w2-val\nproject-description: t\ntemplate:\n  path: ./sqls\n"
        "connections:\n  src:\n    properties:\n      path: ./data.csv\n"
    )
    port = free_port()
    proc, base, _ = _start_server(
        str(cfg), str(tmp_path), port,
        extra_args=["--config-service", "--config-service-token", TOKEN]
    )
    try:
        tpl = (
            "SELECT * FROM read_csv('{{{ conn.path }}}') "
            "WHERE 1=1 {{#params.id}}AND id = {{ params.id }}{{/params.id}}"
        )
        r = requests.post(
            f"{base}/api/v1/_config/endpoints/-q/template/expand?validate_only=1",
            headers={"Authorization": f"Bearer {TOKEN}"},
            json={"parameters": {"id": "1"}, "template": tpl},
            timeout=15,
        )
        assert r.status_code == 200, r.text
        res = r.json()
        assert res["valid"] is True, res
        undefined = [w for w in res.get("warnings", []) if w.get("type") == "undefined_variable"]
        assert undefined == [], f"Unexpected undefined_variable warnings: {undefined}"
    finally:
        _stop_server(proc)


def test_validate_config_warnings_for_html_escaping_dollar_env_and_unsigned_restricted(tmp_path):
    """#277.2, #278.2, #278.3: --validate-config warns on {{ }} string/conn, ${VAR}, and unsigned+restricted."""
    sqls = tmp_path / "sqls"
    sqls.mkdir()
    (tmp_path / "data.csv").write_text("id,name\n1,a\n")
    (sqls / "ep.yaml").write_text(
        "url-path: /ep\nmethod: GET\ntemplate-source: ep.sql\nconnection: [src]\n"
        "x-note: ${EP_RAW_ENV}\n"
        "request:\n"
        "  - field-name: name\n    field-in: query\n    required: false\n    validators: [{type: string}]\n"
    )
    (sqls / "ep.sql").write_text(
        "SELECT * FROM read_csv('{{ conn.path }}') WHERE name = '{{ params.name }}'\n"
    )
    cfg = tmp_path / "flapi.yaml"
    cfg.write_text(
        "project-name: w2-warn\n"
        "project-description: ${MAIN_RAW_ENV}\n"
        "template:\n  path: ./sqls\n"
        "duckdb-hardening:\n  external-access: restricted\n  allowed-directories: [.]\n"
        "connections:\n  src:\n    properties:\n      path: ./data.csv\n"
    )
    res = subprocess.run(
        [flapi_binary(), "-c", str(cfg), "--validate-config"],
        cwd=str(tmp_path),
        env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"},
        capture_output=True, text=True, timeout=30,
    )
    output = res.stdout + "\n" + res.stderr
    assert res.returncode == 0, output
    assert "conn.path" in output and "{{{" in output, output
    assert "params.name" in output, output
    assert "MAIN_RAW_ENV" in output and "{{env." in output, output
    assert "EP_RAW_ENV" in output and "{{env." in output, output
    assert "allow-unsigned-extensions" in output, output


def test_allow_unsigned_extensions_false_via_server(tmp_path):
    """#278.2: duckdb.allow-unsigned-extensions: false configures DuckDB allow_unsigned_extensions=false."""
    sqls = tmp_path / "sqls"
    sqls.mkdir()
    (sqls / "chk.yaml").write_text(
        "url-path: /chk\nmethod: GET\ntemplate-source: chk.sql\nconnection: [mem]\nwith-pagination: false\n"
    )
    (sqls / "chk.sql").write_text(
        "SELECT current_setting('allow_unsigned_extensions') AS allow_unsigned\n"
    )
    cfg = tmp_path / "flapi.yaml"
    cfg.write_text(
        "project-name: w2-unsigned\nproject-description: t\ntemplate:\n  path: ./sqls\n"
        "duckdb:\n  allow-unsigned-extensions: false\n"
        "connections:\n  mem:\n    properties:\n      database: ':memory:'\n"
    )
    port = free_port()
    proc, base, _ = _start_server(str(cfg), str(tmp_path), port)
    try:
        r = requests.get(f"{base}/chk", timeout=15)
        assert r.status_code == 200, r.text
        assert r.json() == [{"allow_unsigned": False}], r.json()
    finally:
        _stop_server(proc)


def test_missing_sqlite_file_fails_fast_at_startup(tmp_path):
    """#278.4: ATTACH IF NOT EXISTS pointing to a missing SQLite file fails fast at startup."""
    sqls = tmp_path / "sqls"
    sqls.mkdir()
    (sqls / "q.yaml").write_text("url-path: /q\nmethod: GET\ntemplate-source: q.sql\nconnection: [shop]\n")
    (sqls / "q.sql").write_text("SELECT 1\n")
    missing_sqlite = tmp_path / "missing_shop.sqlite"
    cfg = tmp_path / "flapi.yaml"
    cfg.write_text(
        "project-name: w2-sqlite\nproject-description: t\ntemplate:\n  path: ./sqls\n"
        "connections:\n  shop:\n    init: |\n"
        "      INSTALL sqlite;\n      LOAD sqlite;\n"
        f"      ATTACH IF NOT EXISTS '{missing_sqlite}' AS shop (TYPE sqlite);\n"
    )
    res = subprocess.run(
        [flapi_binary(), "-c", str(cfg), "-p", str(free_port())],
        cwd=str(tmp_path),
        env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"},
        capture_output=True, text=True, timeout=30,
    )
    out = res.stdout + "\n" + res.stderr
    assert res.returncode != 0, out
    assert "missing_shop.sqlite" in out, out
    assert not missing_sqlite.exists(), "must not silently create an empty SQLite file"


def test_extensions_install_from_url_repository_hits_http_server(tmp_path):
    """#278.1: `flapi extensions install` and `--config` accept URL repositories from init SQL."""
    hits = []

    class RecordingHandler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            hits.append(self.path)
            self.send_response(404)
            self.end_headers()

        def log_message(self, *args):
            pass

    httpd = socketserver.TCPServer(("127.0.0.1", 0), RecordingHandler)
    repo_port = httpd.server_address[1]
    t = threading.Thread(target=httpd.serve_forever, daemon=True)
    t.start()
    try:
        ext_dir = tmp_path / "exts"
        ext_dir.mkdir()
        sqls = tmp_path / "sqls"
        sqls.mkdir()
        cfg = tmp_path / "flapi.yaml"
        cfg.write_text(
            "project-name: w2-exturl\nproject-description: t\ntemplate:\n  path: ./sqls\n"
            "duckdb:\n  default-extensions: []\n"
            "connections:\n  custom:\n    init: |\n"
            f"      INSTALL 'mycustomext' FROM 'http://127.0.0.1:{repo_port}';\n"
        )
        res = subprocess.run(
            [flapi_binary(), "extensions", "install", "--config", str(cfg), "--dir", str(ext_dir)],
            cwd=str(tmp_path),
            env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"},
            capture_output=True, text=True, timeout=30,
        )
        out = res.stdout + "\n" + res.stderr
        assert any("mycustomext" in h for h in hits), f"URL repo never contacted; hits={hits}, out={out}"
        # Also verify CLI spec form `erpl@http://...` reaches the HTTP repository.
        hits.clear()
        res2 = subprocess.run(
            [flapi_binary(), "extensions", "install", "--dir", str(ext_dir),
             f"erpl@http://127.0.0.1:{repo_port}"],
            cwd=str(tmp_path),
            env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"},
            capture_output=True, text=True, timeout=30,
        )
        out2 = res2.stdout + "\n" + res2.stderr
        assert any("erpl" in h for h in hits), f"CLI URL spec never contacted repo; hits={hits}, out={out2}"
    finally:
        httpd.shutdown()
        httpd.server_close()


def test_init_error_preserves_driver_filename_while_redacting_secret(tmp_path):
    """#278.5: init failure referencing 'snowflake' does not turn libadbc_driver_snowflake.so into <redacted>."""
    sqls = tmp_path / "sqls"
    sqls.mkdir()
    cfg = tmp_path / "flapi.yaml"
    cfg.write_text(
        "project-name: w2-redact\nproject-description: t\ntemplate:\n  path: ./sqls\n"
        "connections:\n  sf:\n    init: |\n"
        "      SET VARIABLE drv = 'snowflake';\n"
        "      SET VARIABLE pw = 'TopSecretPass99';\n"
        "      INSTALL 'missing_libadbc_driver_snowflake_probe' FROM 'http://127.0.0.1:9';\n"
    )
    # Use a connection init that echoes both a literal and a library filename in DuckDB's error:
    # e.g., ATTACH a non-existent extension/file naming libadbc_driver_snowflake.so.
    cfg.write_text(
        "project-name: w2-redact\nproject-description: t\ntemplate:\n  path: ./sqls\n"
        "connections:\n  sf:\n    init: |\n"
        "      CREATE SECRET s (TYPE s3, KEY_ID 'snowflake', SECRET 'TopSecretPass99');\n"
        "      LOAD '/nonexistent/libadbc_driver_snowflake.so';\n"
    )
    res = subprocess.run(
        [flapi_binary(), "-c", str(cfg), "-p", str(free_port())],
        cwd=str(tmp_path),
        env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"},
        capture_output=True, text=True, timeout=30,
    )
    out = res.stdout + "\n" + res.stderr
    assert res.returncode != 0, out
    assert "libadbc_driver_snowflake.so" in out, out
    assert "libadbc_driver_<redacted>.so" not in out, out
    assert "TopSecretPass99" not in out, out


def test_sql_comments_with_question_mark_in_writes_and_get_param_1_e2e(tmp_path):
    """CC-02: SQL comments with '?'/';' don't break prepared writes and GET ?1=x doesn't 500."""
    sqls = tmp_path / "sqls"
    sqls.mkdir()
    (sqls / "read_comment.yaml").write_text(
        "url-path: /read-comment\nmethod: GET\ntemplate-source: read_comment.sql\n"
        "connection: [mem]\nwith-pagination: false\n"
    )
    (sqls / "read_comment.sql").write_text(
        "-- why does this need a comment? ; with semicolon\n"
        "/* block ? comment; */\n"
        "SELECT 7 AS val\n"
    )
    (sqls / "write_comment.yaml").write_text(
        "url-path: /write-comment\nmethod: POST\ntemplate-source: write_comment.sql\n"
        "connection: [mem]\noperation:\n  type: write\n  returns-data: true\n  transaction: false\n"
        "request:\n"
        "  - field-name: name\n    field-in: body\n    required: true\n    validators: [{type: string}]\n"
    )
    (sqls / "write_comment.sql").write_text(
        "CREATE TEMP TABLE IF NOT EXISTS _w_cc02 (name VARCHAR);\n"
        "-- insert comment with ? and ; inside\n"
        "/* another ? ; block comment */\n"
        "INSERT INTO _w_cc02 VALUES ('{{{ params.name }}}') RETURNING name;\n"
    )
    cfg = tmp_path / "flapi.yaml"
    cfg.write_text(
        "project-name: w2-cc02\nproject-description: t\ntemplate:\n  path: ./sqls\n"
        "connections:\n  mem:\n    properties:\n      database: ':memory:'\n"
    )
    port = free_port()
    proc, base, _ = _start_server(str(cfg), str(tmp_path), port)
    try:
        r_get = requests.get(f"{base}/read-comment?1=x", timeout=10)
        assert r_get.status_code == 200, r_get.text
        assert r_get.json() == [{"val": 7}], r_get.json()

        r_post = requests.post(f"{base}/write-comment", json={"name": "alice"}, timeout=10)
        assert r_post.status_code in (200, 201), r_post.text
        assert r_post.json()["rows_affected"] == 1, r_post.json()
    finally:
        _stop_server(proc)


def test_sqlite_attachment_validation_bypasses_fail_fast(tmp_path):
    """CC-11: CREATE TABLE in another DB and sqlite: prefix without TYPE sqlite still fail fast."""
    sqls = tmp_path / "sqls"
    sqls.mkdir()
    (sqls / "q.yaml").write_text("url-path: /q\nmethod: GET\ntemplate-source: q.sql\nconnection: [shop]\n")
    (sqls / "q.sql").write_text("SELECT 1\n")
    missing_a = tmp_path / "missing_a.sqlite"
    missing_b = tmp_path / "missing_b.sqlite"

    for idx, init_sql in enumerate([
        f"CREATE TABLE local_tbl (id INT);\nATTACH '{missing_a}' AS shop (TYPE sqlite);",
        f"ATTACH 'sqlite:{missing_b}' AS shop;",
    ]):
        cfg = tmp_path / f"flapi_{idx}.yaml"
        cfg.write_text(
            "project-name: w2-cc11\nproject-description: t\ntemplate:\n  path: ./sqls\n"
            f"connections:\n  shop:\n    init: |\n"
            + "\n".join(f"      {line}" for line in init_sql.splitlines())
            + "\n"
        )
        res = subprocess.run(
            [flapi_binary(), "-c", str(cfg), "-p", str(free_port())],
            cwd=str(tmp_path),
            env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"},
            capture_output=True, text=True, timeout=30,
        )
        assert res.returncode != 0, res.stdout + res.stderr
    assert not missing_a.exists()
    assert not missing_b.exists()
