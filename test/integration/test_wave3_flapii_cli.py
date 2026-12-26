"""Wave 3 Group 7 (#280: flapii CLI fixes) E2E tests against the real built `flapi` + `flapii` binaries."""
import http.server
import json
import os
import pty
import socketserver
import subprocess
import threading
import time

import pytest
import yaml

from otel_helpers import flapi_binary, free_port

pytestmark = pytest.mark.standalone_server

REPO_ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))
FLAPII_JS = os.path.join(REPO_ROOT, "cli", "dist", "index.js")
TOKEN = "wave3-cfg-token"


def _flapii_cmd(trace_deprecation=True):
    flapii_bin = os.environ.get("FLAPII_BIN")
    if flapii_bin and os.path.exists(flapii_bin):
        if flapii_bin.endswith(".js"):
            return ["node", *(["--trace-deprecation"] if trace_deprecation else []), flapii_bin]
        return [flapii_bin]
    if os.path.exists(FLAPII_JS):
        return ["node", *(["--trace-deprecation"] if trace_deprecation else []), FLAPII_JS]
    pytest.skip("flapii CLI binary not found (set FLAPII_BIN or build cli/dist/index.js)")


def _run_cli(args, cwd=None, env=None, input_text=None, timeout=20):
    merged_env = {**os.environ, "NO_COLOR": "1", **(env or {})}
    return subprocess.run(
        [*_flapii_cmd(trace_deprecation=True), *args],
        cwd=cwd,
        env=merged_env,
        input=input_text,
        capture_output=True,
        text=True,
        timeout=timeout,
    )


@pytest.fixture(scope="module")
def cli_server(tmp_path_factory):
    root = tmp_path_factory.mktemp("flapi_wave3_cli")
    sqls = root / "sqls"
    sqls.mkdir()
    (root / "data.csv").write_text("id,name\n1,alice\n2,bob\n")

    (sqls / "items.yaml").write_text(
        "url-path: /items\n"
        "method: GET\n"
        "template-source: items.sql\n"
        "connection: [items_conn]\n"
        "cache:\n"
        "  enabled: true\n"
        "  table: items_cache\n"
        "  schedule: 6h\n"
        "  template-file: items_cache.sql\n"
    )
    (sqls / "items.sql").write_text("SELECT * FROM {{{cache.catalog}}}.{{{cache.schema}}}.{{{cache.table}}}\n")
    (sqls / "items_cache.sql").write_text(
        "CREATE OR REPLACE TABLE {{cache.catalog}}.{{cache.schema}}.{{cache.table}} AS "
        "SELECT * FROM read_csv('{{{conn.path}}}');\n"
    )
    (root / "duck_extra.duckdb").unlink(missing_ok=True)

    port = free_port()
    cfg = root / "flapi.yaml"
    cfg.write_text(
        "project-name: wave3-cli-test\n"
        "project-description: cli e2e\n"
        f"http-port: {port}\n"
        "template:\n  path: ./sqls\n"
        "cache:\n  backend: ducklake\n  ducklake:\n    alias: cache\n"
        f"    metadata-path: {root / 'cache.ducklake'}\n"
        f"    data-path: {root / 'cache_data'}\n"
        "cli:\n"
        "  http:\n"
        f"    base-url: http://127.0.0.1:{port}\n"
        "connections:\n"
        "  items_conn:\n"
        "    properties:\n"
        f"      path: {root / 'data.csv'}\n"
        "  extra_conn:\n"
        "    init: |\n"
        f"      ATTACH IF NOT EXISTS '{root / 'extra.duckdb'}' AS extra_db;\n"
        "      CREATE TABLE IF NOT EXISTS extra_db.orders (order_id INTEGER, item VARCHAR);\n"
    )

    log_path = root / "server.log"
    proc = subprocess.Popen(
        [
            flapi_binary(), "-c", str(cfg), "-p", str(port),
            "--config-service", "--config-service-token", TOKEN, "--log-level", "warning",
        ],
        stdout=open(log_path, "w"),
        stderr=subprocess.STDOUT,
        cwd=str(root),
        env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"},
    )
    base = f"http://127.0.0.1:{port}"
    import requests
    deadline = time.time() + 60
    while time.time() < deadline:
        if proc.poll() is not None:
            raise RuntimeError(f"server exited early:\n{log_path.read_text()}")
        try:
            if requests.get(f"{base}/health/live", timeout=2).status_code == 200:
                break
        except requests.RequestException:
            pass
        time.sleep(0.2)
    else:
        proc.terminate()
        raise RuntimeError(f"server timed out:\n{log_path.read_text()}")

    yield {"root": root, "sqls": sqls, "cfg": cfg, "base": base, "port": port, "log_path": log_path}
    proc.terminate()
    proc.wait(timeout=15)


def test_cli_section_in_flapi_yaml_produces_no_unknown_key_warning(cli_server):
    cfg = cli_server["cfg"]
    res = subprocess.run(
        [flapi_binary(), "-c", str(cfg), "--validate-config"],
        cwd=str(cli_server["root"]),
        env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"},
        capture_output=True,
        text=True,
        timeout=30,
    )
    out = res.stdout + "\n" + res.stderr
    assert res.returncode == 0, out
    assert "Unknown top-level configuration key `cli`" not in out, out
    assert "cli" not in [line for line in out.splitlines() if "Unknown top-level" in line], out


def test_cache_list_table_shows_real_fields(cli_server):
    res = _run_cli(["cache", "list", "-c", str(cli_server["cfg"]), "-t", TOKEN, "-o", "table"])
    out = res.stdout + "\n" + res.stderr
    assert res.returncode == 0, out
    assert "6h" in out, out
    assert "items_cache" in out, out
    assert "items_cache.sql" in out, out
    assert "DEP0169" not in out, out


def test_schema_get_filters_and_table_and_schema_refresh_output(cli_server):
    base_args = ["-c", str(cli_server["cfg"]), "-t", TOKEN]

    # schema refresh returns valid JSON (not "")
    ref = _run_cli([*base_args, "schema", "refresh", "-o", "json"])
    assert ref.returncode == 0, ref.stderr + ref.stdout
    ref_json = json.loads(ref.stdout)
    assert ref_json.get("status") == "refreshed", ref_json

    # schema get --connection extra_conn --table orders -o table renders actual table/columns
    tbl = _run_cli([*base_args, "schema", "get", "--connection", "extra_conn", "--table", "orders", "-o", "table"])
    out = tbl.stdout + "\n" + tbl.stderr
    assert tbl.returncode == 0, out
    assert "No schema information available" not in out, out
    assert "orders" in out and "order_id" in out, out
    assert "items_cache" not in out, out

    # schema get -d extra_db -o json returns only extra_db schema
    js = _run_cli([*base_args, "schema", "get", "-d", "extra_db", "-o", "json"])
    assert js.returncode == 0, js.stderr
    data = json.loads(js.stdout)
    assert "extra_db" in data and "cache" not in data, data


def test_auth_token_flag_overrides_env_config_service_token(cli_server):
    res = _run_cli(
        ["--base-url", cli_server["base"], "--auth-token", TOKEN, "endpoints", "list", "-o", "json"],
        env={"FLAPI_CONFIG_SERVICE_TOKEN": "wrong-env-token"},
    )
    assert res.returncode == 0, res.stderr + res.stdout
    assert "/items" in res.stdout


def test_endpoints_create_validate_update_and_delete_roundtrip(cli_server):
    root = cli_server["root"]
    sqls = cli_server["sqls"]
    base_args = ["-c", str(cli_server["cfg"]), "-t", TOKEN]

    # 1. endpoints create with missing template-source fails cleanly
    missing_yaml = root / "missing_ep.yaml"
    missing_yaml.write_text(
        "url-path: /missing-tpl\nmethod: GET\ntemplate-source: does_not_exist.sql\nconnection: [items_conn]\n"
    )
    bad = _run_cli([*base_args, "endpoints", "create", "-f", str(missing_yaml)])
    assert bad.returncode != 0, bad.stdout + bad.stderr
    assert "does_not_exist.sql" in (bad.stdout + bad.stderr), bad.stdout + bad.stderr

    # 2. endpoints create with existing template preserves block YAML + comments
    (sqls / "hello.sql").write_text("SELECT 'hi' AS greeting\n")
    good_yaml = root / "hello.yaml"
    good_yaml.write_text(
        "# endpoint comment kept on disk\n"
        "url-path: /hello\n"
        "method: GET\n"
        "template-source: hello.sql\n"
        "connection:\n"
        "  - items_conn\n"
    )
    ok = _run_cli([*base_args, "endpoints", "create", "-f", str(good_yaml)])
    assert ok.returncode == 0, ok.stdout + ok.stderr
    created_file = sqls / "hello.yaml"
    assert created_file.exists()
    created_text = created_file.read_text()
    assert "# endpoint comment kept on disk" in created_text, created_text
    assert "{url-path:" not in created_text, created_text

    # 3. endpoints create via JSON --stdin writes block YAML (not flow style)
    (sqls / "json_ep.sql").write_text("SELECT 1 AS n\n")
    json_res = _run_cli(
        [*base_args, "endpoints", "create", "--stdin"],
        input_text=json.dumps({"url-path": "/json-ep", "method": "GET", "template-source": "json_ep.sql", "connection": ["items_conn"]}),
    )
    assert json_res.returncode == 0, json_res.stdout + json_res.stderr
    json_ep_text = (sqls / "json-ep.yaml").read_text()
    assert "{" not in json_ep_text, json_ep_text

    # 4. endpoints validate without --file on a real TTY does not hang
    master_fd, slave_fd = pty.openpty()
    try:
        proc = subprocess.Popen(
            [*_flapii_cmd(trace_deprecation=False), *base_args, "endpoints", "validate", "/hello"],
            stdin=slave_fd,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env={**os.environ, "NO_COLOR": "1"},
        )
        os.close(slave_fd)
        stdout, stderr = proc.communicate(timeout=15)
        assert proc.returncode == 0, stdout.decode() + stderr.decode()
    finally:
        os.close(master_fd)

    # 5. endpoints update preserves comment & block YAML
    upd = _run_cli(
        [*base_args, "endpoints", "update", "/hello", "--stdin"],
        input_text=json.dumps({"with-pagination": False}),
    )
    assert upd.returncode == 0, upd.stdout + upd.stderr
    updated_text = created_file.read_text()
    assert "# endpoint comment kept on disk" in updated_text, updated_text
    assert "{" not in updated_text, updated_text

    # 6. endpoints delete --force deletes yaml AND unshared .sql
    d1 = _run_cli([*base_args, "endpoints", "delete", "/hello", "--force"])
    assert d1.returncode == 0, d1.stdout + d1.stderr
    assert not (sqls / "hello.yaml").exists()
    assert not (sqls / "hello.sql").exists()

    d2 = _run_cli([*base_args, "endpoints", "delete", "/json-ep", "--force"])
    assert d2.returncode == 0, d2.stdout + d2.stderr
    assert not (sqls / "json-ep.yaml").exists()
    assert not (sqls / "json_ep.sql").exists()


def test_unreachable_localhost_does_not_print_http_error_error():
    closed_port = free_port()
    res = _run_cli(["ping", "--base-url", f"http://localhost:{closed_port}"])
    combined = res.stdout + "\n" + res.stderr
    assert res.returncode != 0
    assert "HTTP Error: Error" not in combined, combined


def test_endpoints_validate_json_stdout_pure_and_update_from_yaml_keeps_comments(cli_server):
    """CC-U3, CC-U4, CC-21: validate -o json emits pure JSON; update -f x.yaml keeps comments; non-TTY validate fetches live."""
    root = cli_server["root"]
    sqls = cli_server["sqls"]
    base_args = ["-c", str(cli_server["cfg"]), "-t", TOKEN]

    (sqls / "c_ep.sql").write_text("SELECT '{{ params.q }}' AS q\n")
    ep_yaml = (
        "# top comment preserved\n"
        "url-path: /commented\n"
        "method: GET\n"
        "template-source: c_ep.sql\n"
        "connection:\n"
        "  - items_conn\n"
        "request:\n"
        "  - field-name: q\n"
        "    field-in: query\n"
        "    required: false\n"
        "    validators:\n"
        "      - type: string\n"
    )
    src_yaml = root / "commented.yaml"
    src_yaml.write_text(ep_yaml)
    assert _run_cli([*base_args, "endpoints", "create", "-f", str(src_yaml)]).returncode == 0

    # CC-U3: endpoints validate -o json with warnings (missing template) must emit pure JSON on stdout
    warn_yaml = root / "warn_ep.yaml"
    warn_yaml.write_text("url-path: /warn\nmethod: GET\ntemplate-source: nope_missing.sql\nconnection: [items_conn]\n")
    v_res = _run_cli([*base_args, "endpoints", "validate", "/commented", "-f", str(warn_yaml), "-o", "json"])
    assert v_res.returncode == 0, v_res.stderr + v_res.stdout
    parsed = json.loads(v_res.stdout)
    assert parsed["valid"] is True and parsed.get("warnings"), parsed

    # CC-21: non-TTY endpoints validate without --file (empty stdin) fetches live config
    v_live = _run_cli([*base_args, "endpoints", "validate", "/commented", "-o", "json"], input_text="")
    assert v_live.returncode == 0, v_live.stderr + v_live.stdout
    assert json.loads(v_live.stdout)["valid"] is True

    # CC-U4 / CC-15: endpoints update -f x.yaml preserves comments
    upd_yaml = root / "commented_upd.yaml"
    upd_yaml.write_text(ep_yaml + "with-pagination: false\n")
    u_res = _run_cli([*base_args, "endpoints", "update", "/commented", "-f", str(upd_yaml)])
    assert u_res.returncode == 0, u_res.stderr + u_res.stdout
    on_disk = (sqls / "c_ep.yaml")
    # File name stem for /commented is commented.yaml
    disk_file = sqls / "commented.yaml"
    assert "# top comment preserved" in disk_file.read_text()

    _run_cli([*base_args, "endpoints", "delete", "/commented", "--force"])
