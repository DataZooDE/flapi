"""Endpoint caches in flAPI's own DuckDB database, the default backend (#321, #323).

Every test starts the real binary on a project written for it and asks through REST, MCP, the config
service or the command line. What the two backends have in common is compared in
test_cache_backends_e2e.py; this file is about what only the native one does: the default database
file, the watermark without snapshots, and what it refuses.
"""
import json
import os
import pathlib
import re
import shutil
import stat
import subprocess
import time
from datetime import datetime, timedelta, timezone

import pytest
import requests

from flapi_process import FlapiProcess
from otel_helpers import flapi_binary

pytestmark = pytest.mark.standalone_server

ORDERS = [(1, 10, "2026-01-01 10:00:00"), (2, 20, "2026-01-02 10:00:00"), (3, 30, "2026-01-03 10:00:00")]
CREATE = "CREATE OR REPLACE TABLE {{cache.catalog}}.{{cache.schema}}.{{cache.table}} AS\n"
SOURCE = "SELECT * FROM read_csv('{{{ conn.path }}}')"
SERVE = "SELECT * FROM {{cache.catalog}}.{{cache.schema}}.{{cache.table}} ORDER BY id"
INCREMENTAL = f"""\
{{{{^cache.previousSnapshotTimestamp}}}}
{CREATE}{SOURCE};
{{{{/cache.previousSnapshotTimestamp}}}}
{{{{#cache.previousSnapshotTimestamp}}}}
INSERT INTO {{{{cache.catalog}}}}.{{{{cache.schema}}}}.{{{{cache.table}}}}
{SOURCE} WHERE updated_at > TIMESTAMP '{{{{{{cache.previousSnapshotTimestamp}}}}}}';
{{{{/cache.previousSnapshotTimestamp}}}}
"""


class Project:
    """A project directory: one CSV source and endpoints that cache it."""

    def __init__(self, root, *, main="", init=""):
        self.root = pathlib.Path(root)
        (self.root / "sqls").mkdir(parents=True)
        self.orders(ORDERS)
        init = f"    init: {json.dumps(init)}\n" if init else ""
        (self.root / "flapi.yaml").write_text(
            "project-name: native\ntemplate:\n  path: ./sqls\nconnections:\n  shop:\n" + init +
            "    properties:\n      path: " + str(self.root / "orders.csv") + "\n" + main)

    def orders(self, rows):
        partial = self.root / "orders.csv.new"
        partial.write_text("id,amount,updated_at\n" + "".join(f"{i},{a},{t}\n" for i, a, t in rows))
        partial.replace(self.root / "orders.csv")

    def endpoint(self, name="orders", *, cache="", populate=CREATE + SOURCE, serve=SERVE, extra="", cached=True):
        text = f"url-path: /{name}\nmethod: GET\ntemplate-source: {name}.sql\nconnection: [shop]\n" + extra
        if cached:
            text += f"cache:\n  enabled: true\n  table: {name}\n  template-file: {name}_cache.sql\n" + cache
            (self.root / f"sqls/{name}_cache.sql").write_text(populate)
        (self.root / f"sqls/{name}.yaml").write_text(text)
        (self.root / f"sqls/{name}.sql").write_text(serve)
        return self

    def start(self, cwd=None, **kwargs):
        return FlapiProcess(self.root / "flapi.yaml", cwd or self.root, **kwargs)

    def run(self, *args, cwd=None, env=None):
        """One command of the binary, to its end."""
        return subprocess.run([str(flapi_binary()), *args], cwd=cwd or self.root, capture_output=True, text=True,
                              timeout=120, env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1", **(env or {})})


@pytest.fixture
def project(tmp_path):
    return lambda name="project", **kwargs: Project(tmp_path / name, **kwargs)


def ids(server, path="/orders"):
    return [row["id"] for row in server.get(path).json()["data"]]


def refresh(server, name="orders", expect=200, query=""):
    return server.config("POST", f"/endpoints/-{name}/cache/refresh{query}", expect).json()


def audit(server, name="orders"):
    return server.config("GET", f"/endpoints/-{name}/cache/audit").json()


def utc(minutes=0):
    return datetime.now(timezone.utc).replace(tzinfo=None) + timedelta(minutes=minutes)


def wait_until(check, timeout=30):
    deadline = time.time() + timeout
    while time.time() < deadline:
        if check():
            return True
        time.sleep(0.1)
    return False


# ── the database file ─────────────────────────────────────────────────────────────────────────────

def test_a_cache_needs_no_cache_settings_and_lands_in_the_start_directory(project, tmp_path):
    p = project().endpoint()
    start = tmp_path / "started-here"
    start.mkdir()
    with p.start(cwd=start) as server:
        server.wait_for()
        assert ids(server) == [1, 2, 3]
        log = server.log()
        assert str(start / "flapi_cache.db") in log, "the log names the file flAPI chose"
        assert ":memory:" in log, "and how to choose otherwise"
        assert "DuckLake" not in log, "a native cache's log does not talk about DuckLake"
        assert server.stop() == 0
    assert (start / "flapi_cache.db").is_file()
    assert not (p.root / "flapi_cache.db").exists(), "the start directory, not the config's"


def test_a_restart_serves_what_is_there(project):
    p = project(main="cache:\n  warmup: if-empty\n").endpoint()
    with p.start() as server:
        server.wait_for()
        assert ids(server) == [1, 2, 3]
        server.stop()
    p.orders([])
    with p.start() as server:
        server.wait_for()
        assert ids(server) == [1, 2, 3], "the table of the last run, not a rebuild from the now empty source"
        assert len(audit(server)) == 1, "no refresh ran in this process"
        assert refresh(server)["rows_affected"] == 0
        assert ids(server) == []


def test_memory_opts_out(project):
    p = project(main="duckdb:\n  db_path: ':memory:'\ncache:\n  warmup: if-empty\n").endpoint()
    for _ in range(2):   # rebuilt from the source by every start
        with p.start() as server:
            server.wait_for()
            assert ids(server) == [1, 2, 3]
            assert len(audit(server)) == 1
            server.stop()
    assert not list(p.root.glob("*.db*"))


def test_a_configured_db_path_is_used(project):
    p = project(main="duckdb:\n  db_path: ./own.db\n").endpoint()
    with p.start() as server:
        server.wait_for()
        assert ids(server) == [1, 2, 3]
    assert (p.root / "own.db").is_file()
    assert not (p.root / "flapi_cache.db").exists()


@pytest.mark.parametrize("db_file", ["my-cache.db", "order.db", "2026.db", "a.b.db", "Shop Cache.db"])
def test_a_db_path_whose_name_is_no_plain_identifier(project, db_file):
    """The file's name is the catalog's name, and templates write {{cache.catalog}} without quotes."""
    p = project(main=f"duckdb:\n  db_path: './{db_file}'\n").endpoint()
    p.endpoint("quoted", populate='CREATE OR REPLACE TABLE "{{cache.catalog}}"."{{cache.schema}}"."{{cache.table}}" AS\n'
               + SOURCE, serve='SELECT *, \'{{cache.catalog}}\' AS catalog FROM '
               '"{{cache.catalog}}"."{{cache.schema}}"."{{cache.table}}" ORDER BY id')
    with p.start() as server:
        server.wait_for()
        assert ids(server) == [1, 2, 3]
        assert server.get("/quoted").json()["data"][0]["catalog"] == db_file.split(".")[0]
        assert refresh(server)["status"] == "refreshed"
        assert len(audit(server)) == 2
        rows = server.config("GET", "/metrics").json()["caches"]
        assert len(rows) == 2 and all("data_age_seconds" in row for row in rows), rows


@pytest.mark.parametrize("case", ["no-cache", "validate", "ducklake", "disabled"])
def test_no_file_unless_a_native_cache_needs_one(project, case):
    if case == "ducklake":
        p = project(main="cache:\n  backend: ducklake\n  ducklake:\n    metadata-path: ./c.ducklake\n"
                         "    data-path: ./c_data\n").endpoint()
    elif case == "disabled":
        p = project().endpoint()
        text = (p.root / "sqls/orders.yaml").read_text().replace("enabled: true", "enabled: false")
        (p.root / "sqls/orders.yaml").write_text(text)
        (p.root / "sqls/orders.sql").write_text(SOURCE)
    else:
        p = project().endpoint(cached=case != "no-cache", serve=SOURCE if case == "no-cache" else SERVE)
    if case == "validate":
        assert p.run("-c", "flapi.yaml", "--validate-config").returncode == 0
    else:
        with p.start() as server:
            server.wait_for()
            assert ids(server) == [1, 2, 3]
    assert not (p.root / "flapi_cache.db").exists()


def test_the_directory_of_the_file_is_created(project):
    """As the one of a DuckLake catalog: a packed binary starts in an empty directory."""
    p = project(main="duckdb:\n  db_path: ./state/new/orders.db\n").endpoint()
    with p.start() as server:
        server.wait_for()
        assert ids(server) == [1, 2, 3]
    assert (p.root / "state/new/orders.db").is_file()

    r = project("one-shot", main="duckdb:\n  db_path: ./state/orders.db\n").endpoint().run("cache", "refresh", "--all")
    assert r.returncode == 0, r.stdout + r.stderr


def test_an_unwritable_start_directory_stops_the_start(project, tmp_path):
    p = project().endpoint()
    start = tmp_path / "read-only"
    start.mkdir()
    if os.geteuid() == 0:   # permissions do not bind root
        (start / "flapi_cache.db").mkdir()
    start.chmod(stat.S_IRUSR | stat.S_IXUSR)
    try:
        r = p.run("-c", str(p.root / "flapi.yaml"), "-p", "0", cwd=start)
    finally:
        start.chmod(stat.S_IRWXU)
    output = r.stdout + r.stderr
    assert r.returncode == 1, output
    assert str(start / "flapi_cache.db") in output
    assert "duckdb.db_path" in output and ":memory:" in output, "what to do about it"


def test_two_servers_do_not_share_the_file(project):
    p = project().endpoint()
    with p.start() as server:
        server.wait_for()
        r = p.run("-c", "flapi.yaml", "-p", "0")
        output = r.stdout + r.stderr
        assert r.returncode == 1, output
        assert str(p.root / "flapi_cache.db") in output
        assert "duckdb.db_path" in output and "cache.backend: ducklake" in output, "both ways to run two"
        assert ids(server) == [1, 2, 3], "the first is unharmed"


def test_init_sql_that_creates_a_table_meets_the_kept_file(project):
    """In memory every start was the first one. The file keeps the table, so CREATE TABLE fails the second time."""
    p = project(init="CREATE TABLE names (id INTEGER)").endpoint()
    with p.start() as server:
        server.wait_for()
        server.stop()
    r = p.run("-c", "flapi.yaml", "-p", "0")
    output = r.stdout + r.stderr
    assert r.returncode == 1, output
    assert "connection 'shop'" in output
    assert "IF NOT EXISTS" in output and ":memory:" in output

    p2 = project("idempotent", init="CREATE TABLE IF NOT EXISTS names (id INTEGER)").endpoint()
    for _ in range(2):
        with p2.start() as server:
            server.wait_for()
            assert ids(server) == [1, 2, 3]
            server.stop()


# ── refreshing ────────────────────────────────────────────────────────────────────────────────────

def test_the_watermark_without_a_cursor_is_the_start_of_the_last_refresh(project):
    p = project().endpoint(populate=INCREMENTAL)
    before = utc()
    with p.start() as server:
        server.wait_for()
        assert ids(server) == [1, 2, 3], "the first build takes the bootstrap branch"
        [first] = audit(server)
        assert first["full"] is True and first["snapshot_id"] is None

        shown = server.config("POST", "/endpoints/-orders/template/expand?target=cache", json={"parameters": {}}).json()
        started = datetime.fromisoformat(first["sync_started_at"][:23])
        assert before - timedelta(seconds=1) <= started <= utc()
        assert started.strftime("%Y-%m-%d %H:%M:%S.%f")[:23] in shown["expanded"], shown

        soon = utc(5).strftime("%Y-%m-%d %H:%M:%S")
        p.orders([(1, 11, ORDERS[0][2]), (4, 40, soon)])
        body = refresh(server)
        assert body["rows_affected"] == 1, "only what changed since the last refresh began"
        assert "snapshot_id" not in body
        assert ids(server) == [1, 2, 3, 4]

        # A refresh that fails does not move it.
        shutil.move(p.root / "orders.csv", p.root / "away")
        refresh(server, expect=400)
        again = server.config("POST", "/endpoints/-orders/template/expand?target=cache", json={"parameters": {}}).json()
        last_good = [e for e in audit(server) if e["status"] == "success"][0]["sync_started_at"][:23]
        assert last_good.replace("T", " ") in again["expanded"]
        shutil.move(p.root / "away", p.root / "orders.csv")

        assert refresh(server, query="?full=true")["full"] is True
        assert ids(server) == [1, 4]
        server.stop()
    p.orders([(5, 50, utc(60).strftime("%Y-%m-%d %H:%M:%S"))])
    with p.start() as server:   # warmup: always, so the start refreshes: incrementally, from the kept audit log
        server.wait_for()
        assert ids(server) == [1, 4, 5], "a rebuild would hold only what the source has now"


def test_a_cursor_reads_the_watermark_from_the_data(project):
    cursor = "  cursor: {column: updated_at, type: timestamp}\n"
    merge = f"""\
{{{{^cache.previousSnapshotTimestamp}}}}
{CREATE}{SOURCE};
{{{{/cache.previousSnapshotTimestamp}}}}
{{{{#cache.previousSnapshotTimestamp}}}}
MERGE INTO {{{{cache.catalog}}}}.{{{{cache.schema}}}}.{{{{cache.table}}}} AS t
USING ({SOURCE} WHERE updated_at > TIMESTAMP '{{{{{{cache.previousSnapshotTimestamp}}}}}}') AS s ON t.id = s.id
WHEN MATCHED THEN UPDATE SET amount = s.amount, updated_at = s.updated_at
WHEN NOT MATCHED THEN INSERT VALUES (s.id, s.amount, s.updated_at);
{{{{/cache.previousSnapshotTimestamp}}}}
"""
    p = project().endpoint(populate=INCREMENTAL, cache=cursor)
    p.endpoint("merged", populate=merge, cache=cursor + "  primary-key: [id]\n")
    with p.start() as server:
        server.wait_for()
        p.orders([(1, 99, "2026-02-01 00:00:00"), (3, 30, ORDERS[2][2]), (4, 40, "2026-02-02 00:00:00")])
        assert refresh(server)["mode"] == "append"
        assert refresh(server, "merged")["mode"] == "merge"
        assert ids(server) == [1, 1, 2, 3, 4]
        merged = {r["id"]: r["amount"] for r in server.get("/merged").json()["data"]}
        assert merged == {1: 99, 2: 20, 3: 30, 4: 40}


def test_a_failed_refresh_changes_nothing(project):
    p = project().endpoint()
    with p.start() as server:
        server.wait_for()
        (p.root / "sqls/orders_cache.sql").write_text(
            "DELETE FROM {{cache.catalog}}.{{cache.schema}}.{{cache.table}};\n"
            "INSERT INTO {{cache.catalog}}.{{cache.schema}}.{{cache.table}} SELECT error('boom'), 1, now()::TIMESTAMP;")
        refresh(server, expect=400)
        assert ids(server) == [1, 2, 3]
        assert server.get("/health").json()["caches"]["stale"] == 1


def test_a_schedule_runs(project):
    p = project(main="cache:\n  scheduler: {scan-interval: 1s}\n").endpoint(cache="  schedule: 1s\n")
    with p.start() as server:
        server.wait_for()
        assert "Cache scheduler on: 1 scheduled cache(s)" in server.log()
        p.orders([(7, 70, "2026-01-07 00:00:00")])
        assert wait_until(lambda: ids(server) == [7]), server.log()[-3000:]


def test_a_schedule_counts_from_the_last_refresh_of_an_earlier_process(project):
    p = project(main="cache:\n  warmup: if-empty\n  scheduler: {scan-interval: 1s}\n").endpoint(cache="  schedule: 12s\n")
    with p.start() as server:
        server.wait_for()
        refreshed = time.time()
        server.stop()
    with p.start() as server:
        server.wait_for()
        time.sleep(2)
        assert len(audit(server)) == 1, "not due yet: the last process refreshed it seconds ago"
        server.stop()
    time.sleep(max(0, refreshed + 13 - time.time()))
    with p.start() as server:
        server.wait_for()
        assert wait_until(lambda: len(audit(server)) == 2, 6), "due at once, not a schedule after this start"


def test_the_scheduler_can_be_turned_off(project):
    p = project(main="cache:\n  scheduler: {enabled: false, scan-interval: 1s}\n").endpoint(cache="  schedule: 1s\n")
    with p.start() as server:
        server.wait_for()
        assert "will NOT be refreshed on schedule" in server.log()
        time.sleep(3)
        assert len(audit(server)) == 1


def test_writes_and_mcp_go_through_the_cache(project):
    db = "ATTACH IF NOT EXISTS '{}' AS shopdb (TYPE sqlite); CREATE TABLE IF NOT EXISTS shopdb.items(id INTEGER, amount INTEGER);"
    p = project()
    config = (p.root / "flapi.yaml").read_text().replace(
        "  shop:\n", "  shop:\n    init: " + json.dumps(db.format(p.root / "shop.sqlite")) + "\n")
    (p.root / "flapi.yaml").write_text(config + "mcp:\n  enabled: true\n")
    p.endpoint("items", populate=CREATE + "SELECT * FROM shopdb.items",
               extra="mcp-tool:\n  name: list_items\n  description: Items\n")
    for name, key in (("refresh", "refresh-on-write"), ("invalidate", "invalidate-on-write")):
        (p.root / f"sqls/{name}.yaml").write_text(
            f"url-path: /{name}\nmethod: POST\noperation: {{type: write}}\nconnection: [shop]\n"
            f"template-source: {name}.sql\nrequest:\n  - field-name: id\n    field-in: body\n    required: true\n"
            f"    validators:\n      - type: int\n"
            f"cache:\n  enabled: true\n  table: items\n  template-file: items_cache.sql\n  {key}: true\n")
        (p.root / f"sqls/{name}.sql").write_text("INSERT INTO shopdb.items VALUES ({{ params.id }}, 1)")
    with p.start() as server:
        server.wait_for()
        assert ids(server, "/items") == []
        for number, name in ((1, "refresh"), (2, "invalidate")):
            server.request("POST", f"/{name}", expect=None, json={"id": number}).raise_for_status()
            assert wait_until(lambda: ids(server, "/items") == list(range(1, number + 1))), server.log()[-3000:]
        [content] = server.tool("list_items")["content"]
        assert [row["id"] for row in json.loads(content["text"])] == [1, 2]


# ── the audit log ─────────────────────────────────────────────────────────────────────────────────

def test_the_audit_log_is_there_from_the_first_refresh_on(project):
    """A refresh asked for while the server still started used to leave no row: the warm-up thread
    created the table a moment later."""
    p = project(main="cache:\n  warmup: never\n").endpoint()
    for _ in range(5):
        with p.start() as server:
            deadline = time.time() + 30
            while True:
                try:
                    refresh(server)
                    break
                except requests.ConnectionError:   # not listening yet
                    assert time.time() < deadline, server.log()
                    time.sleep(0.002)
            assert audit(server), "the refresh is in the audit log"
            server.stop()
        (p.root / "flapi_cache.db").unlink()


def test_the_audit_routes_answer_before_anything_happened(project):
    p = project().endpoint("plain", cached=False, serve=SOURCE)
    with p.start() as server:
        server.wait_for()
        assert server.config("GET", "/cache/audit").json() == []
    p = project("unbuilt", main="cache:\n  warmup: never\n").endpoint()
    with p.start() as server:
        server.wait_for("/health/live")
        assert audit(server) == []


# ── what needs DuckLake ───────────────────────────────────────────────────────────────────────────

def test_what_only_ducklake_can_do_says_so(project):
    p = project(main="mcp:\n  enabled: true\n").endpoint(cache="  retention: {keep-last-snapshots: 2}\n", serve=SERVE)
    p.endpoint("past", serve="SELECT * FROM {{cache.catalog}}.{{cache.schema}}.{{cache.table}} AT (VERSION => 1)",
               extra="mcp-tool: {name: past, description: An earlier state}\n")
    r = p.run("-c", "flapi.yaml", "--validate-config")
    output = r.stdout + r.stderr
    assert r.returncode == 0, output
    warnings = [line for line in output.splitlines() if "WARNING:" in line]
    assert any("retention" in w and "cache.backend: ducklake" in w for w in warnings), output
    assert any("AT (" in w and "cache.backend: ducklake" in w for w in warnings), output
    with p.start() as server:
        server.wait_for()
        log = server.log()
        assert "retention" in log and "cache.backend: ducklake" in log, "said at startup too"
        body = server.get("/past", expect=400).json()
        assert body["error"] == "time_travel_requires_ducklake"
        answer = json.dumps(server.mcp("tools/call", {"name": "past", "arguments": {}}))
        assert "keeps no history" in answer and "cache.backend: ducklake" in answer, answer
        gc = server.config("POST", "/endpoints/-orders/cache/gc").json()
        assert gc["status"] == "not_applicable" and gc["expired_snapshots"] == 0
        assert "cache.backend: ducklake" in gc["message"]
        body = server.config("POST", "/cache/compact", expect=400).json()
        assert body["error"] == "ducklake_disabled" and "cache.backend: ducklake" in body["message"]


def test_drop_table_only_drops_what_flapi_built(project):
    """The main database can hold the user's own tables, so an obsolete cache is told by the audit log."""
    p = project(main="duckdb:\n  db_path: ./main.db\n",
                init="CREATE TABLE IF NOT EXISTS customers AS SELECT 42 AS id").endpoint(cache="  schema: main\n")
    p.endpoint("mine", cached=False, serve="SELECT * FROM customers")
    p.endpoint("admin", cached=False, serve="SELECT * FROM orders")

    def drop(server, table, expect):
        return server.config("POST", "/cache/drop-table", expect, json={"schema": "main", "table": table}).json()

    with p.start() as server:
        server.wait_for()
        assert drop(server, "orders", 409)["error"] == "cache_table_in_use"
        assert drop(server, "customers", 409)["error"] == "not_a_cache_table"
        assert ids(server, "/mine") == [42]
        assert drop(server, "nothing", 404)["error"] == "table_not_found"
        server.stop()
    (p.root / "sqls/orders.yaml").unlink()
    with p.start() as server:
        server.wait_for()
        assert drop(server, "orders", 200)["status"] == "dropped"
        assert drop(server, "orders", 404)["error"] == "table_not_found"
        server.stop()
    # The name is free again: a table the user now creates under it is theirs.
    config = (p.root / "flapi.yaml").read_text()
    (p.root / "flapi.yaml").write_text(config.replace(
        "AS SELECT 42 AS id", "AS SELECT 42 AS id; CREATE TABLE IF NOT EXISTS orders AS SELECT 43 AS id"))
    with p.start() as server:
        server.wait_for()
        assert drop(server, "orders", 409)["error"] == "not_a_cache_table"
        assert ids(server, "/admin") == [43]


def test_drop_table_names_the_schema_the_table_is_in(project):
    """`schema` defaults to `main`, caches live in `cache`."""
    p = project().endpoint(cache="  table: old\n")
    with p.start() as server:
        server.wait_for()
        server.stop()
    (p.root / "sqls/orders.yaml").unlink()
    p.endpoint("other", cache="  table: other\n")
    with p.start() as server:
        server.wait_for()
        missing = server.config("POST", "/cache/drop-table", 404, json={"table": "old"}).json()
        assert missing["error"] == "table_not_found"
        assert missing["message"].startswith("no table main.old in database"), missing
        assert "there is cache.old" in missing["message"] and '"schema": "cache"' in missing["message"], missing
        nowhere = server.config("POST", "/cache/drop-table", 404, json={"table": "nothing"}).json()
        assert "there is" not in nowhere["message"], nowhere
        server.stop()


def test_a_cache_with_a_new_table_says_how_to_build_it(project):
    p = project().endpoint()
    with p.start() as server:
        server.wait_for()
        file = p.root / "sqls/orders.yaml"
        file.write_text(file.read_text().replace("table: orders", "table: orders_v2"))
        server.config("POST", "/endpoints/reload-file", 200, json={"file": "sqls/orders.yaml"})
        body = server.request("GET", "/orders", expect=503).json()
        assert body["error"] == "cache_not_built"
        assert "a reload named a new table" in body["message"] and "refresh the cache" in body["message"], body
        refresh(server)
        assert ids(server) == [1, 2, 3]
        server.stop()


def test_a_db_path_in_a_missing_directory_says_so(project):
    """Without cached endpoints flAPI does not create the directory."""
    p = project(main="duckdb:\n  db_path: ./missing/main.db\n").endpoint(cached=False, serve="SELECT 1 AS id")
    done = p.run()
    out = done.stdout + done.stderr
    assert done.returncode == 1, out
    assert f"the directory {p.root / 'missing'} does not exist" in out, out


@pytest.mark.parametrize("cache", ["", "  template-file: null\n"], ids=["template", "serving-template"])
def test_a_table_of_the_users_own_is_not_overwritten(project, cache):
    """The cache is given the name of a table that was there before it."""
    p = project(main="duckdb:\n  db_path: ./main.db\n",
                init="CREATE TABLE IF NOT EXISTS customers AS SELECT 42 AS id")
    p.endpoint("customers", cache="  schema: main\n", serve=SOURCE if cache else SERVE)
    p.endpoint("mine", cached=False, serve="SELECT * FROM customers")
    if cache:
        config = p.root / "sqls/customers.yaml"
        config.write_text(config.read_text().replace("  template-file: customers_cache.sql\n", ""))
    with p.start() as server:
        server.wait_for("/health/live")
        assert wait_until(lambda: "flAPI did not build it" in server.log()), server.log()[-3000:]
        for query in ("", "?full=true"):
            error = json.dumps(refresh(server, "customers", expect=400, query=query))
            assert "main.customers" in error and "flAPI did not build it" in error, error
        assert ids(server, "/mine") == [42]
        body = server.get("/customers", 503)
        assert body.json()["error"] == "cache_build_failed", "not the rows of somebody else's table"
        server.stop()
    r = p.run("cache", "refresh", "--endpoint", "/customers", "--full")
    assert r.returncode == 1 and "flAPI did not build it" in r.stdout, r.stdout + r.stderr
    with p.start() as server:
        server.wait_for("/health/live")
        assert ids(server, "/mine") == [42]


# ── the command line ──────────────────────────────────────────────────────────────────────────────

def test_the_one_shot_refresh(project):
    p = project(main="cache:\n  warmup: never\n").endpoint()
    r = p.run("cache", "refresh", "--endpoint", "/orders")
    assert r.returncode == 0, r.stdout + r.stderr
    summary = json.loads(r.stdout)
    assert summary["failed"] == 0 and summary["refreshed"][0]["rows_affected"] == 3
    assert summary["database"] == str(p.root / "flapi_cache.db"), "a cron job sees where it wrote"
    with p.start() as server:
        server.wait_for()
        assert ids(server) == [1, 2, 3], "the server started in the same directory serves it"
        assert len(audit(server)) == 1

        r = p.run("cache", "refresh", "--all")
        assert r.returncode == 1, r.stdout + r.stderr
        error = json.loads(r.stdout)["error"]
        assert "flapii cache refresh" in error and str(p.root / "flapi_cache.db") in error
        assert f"PID {server.proc.pid}" in error, error
        assert "DuckLake" not in error


def test_the_one_shot_names_the_file_that_is_locked(project, tmp_path):
    """A database a connection attaches can be the one another process has open."""
    source = tmp_path / "source.db"
    holder = project("holder", main=f"duckdb:\n  db_path: {source}\n").endpoint("plain", cached=False, serve=SOURCE)
    p = project(init=f"ATTACH '{source}' AS source").endpoint()
    with holder.start() as server:
        server.wait_for()
        r = p.run("cache", "refresh", "--all")
        assert r.returncode == 1, r.stdout + r.stderr
        said = r.stdout + r.stderr
        # The file stays redacted: an init statement can hold a password.
        assert "connection 'shop' init" in said and f"PID {server.proc.pid}" in said, said
        assert "flapii cache refresh" not in said, said
    assert p.run("cache", "refresh", "--all").returncode == 0


def test_the_one_shot_refuses_a_database_in_memory(project):
    p = project(main="duckdb:\n  db_path: ':memory:'\n").endpoint()
    r = p.run("cache", "refresh", "--all")
    assert r.returncode == 2, r.stdout + r.stderr
    error = json.loads(r.stdout)["error"]
    assert ":memory:" in error and "duckdb.db_path" in error


@pytest.mark.parametrize("db_path", [None, "./state/own.db"])
def test_pack_leaves_the_cache_out(project, db_path):
    p = project(main=f"duckdb:\n  db_path: {db_path}\n" if db_path else "").endpoint()
    (p.root / "state").mkdir()
    with p.start() as server:
        server.wait_for()
        server.kill()   # so that the .wal is there as well
    file = p.root / (db_path or "flapi_cache.db")
    assert file.is_file() and pathlib.Path(str(file) + ".wal").is_file()
    spilled = pathlib.Path(str(file) + ".tmp")   # what DuckDB leaves of a query that did not fit in memory
    spilled.mkdir(exist_ok=True)
    (spilled / "duckdb_temp_storage-0.tmp").write_text("rows")
    out = p.root.parent / "packed"
    r = p.run("pack", "--in", str(p.root), "--out", str(out), cwd=p.root.parent)
    assert r.returncode == 0, r.stdout + r.stderr
    info = subprocess.run([str(out), "info"], capture_output=True, text=True, timeout=60).stdout
    assert "flapi.yaml" in info
    assert file.name not in info, info

    elsewhere = p.root.parent / "deployed"
    (elsewhere / "state").mkdir(parents=True)
    with FlapiProcess("flapi.yaml", elsewhere, binary=out) as server:
        server.wait_for()
        assert ids(server) == [1, 2, 3]
        assert (elsewhere / file.relative_to(p.root)).is_file() or db_path, "a bundle's cache is in the start directory"


# ── around it ─────────────────────────────────────────────────────────────────────────────────────

def test_restricted_external_access(project):
    p = project(main="duckdb-hardening:\n  external-access: restricted\n").endpoint()
    with p.start() as server:
        server.wait_for()
        p.orders(ORDERS[:1])
        assert refresh(server)["rows_affected"] == 1
        assert ids(server) == [1]
        assert server.stop() == 0
    with p.start() as server:
        server.wait_for()
        assert ids(server) == [1]


def test_a_cache_added_to_a_running_server(project):
    """No cache at the start, so no file: the new one works in memory until the next start."""
    p = project().endpoint("plain", cached=False, serve=SOURCE)
    with p.start() as server:
        server.wait_for()
        p.endpoint()
        server.config("POST", "/endpoints/reload-file", json={"file": "sqls/orders.yaml"}, expect=201)
        server.get("/orders", expect=503)
        warning = refresh(server)["warning"]
        assert "in memory" in warning and str(p.root / "flapi_cache.db") in warning
        assert "in memory" in audit(server)[0]["message"]
        assert ids(server) == [1, 2, 3]
        server.stop()
    with p.start() as server:
        server.wait_for()
        assert ids(server) == [1, 2, 3]
        assert (p.root / "flapi_cache.db").is_file()
        assert "warning" not in refresh(server)


def test_the_log_of_a_time_zone_other_than_utc(project):
    """The watermark is UTC whatever duckdb.timezone says, as DuckLake's snapshot times are."""
    p = project(main="duckdb:\n  TimeZone: America/New_York\n").endpoint(populate=INCREMENTAL)
    with p.start() as server:
        server.wait_for()
        soon = utc(5).strftime("%Y-%m-%d %H:%M:%S")
        old = utc(-5).strftime("%Y-%m-%d %H:%M:%S")
        p.orders([(8, 1, old), (9, 1, soon)])
        assert refresh(server)["rows_affected"] == 1
        assert ids(server) == [1, 2, 3, 9]
        shown = server.config("POST", "/endpoints/-orders/template/expand?target=cache", json={"parameters": {}}).json()
        watermark = datetime.fromisoformat(re.search(r"TIMESTAMP '([^']+)'", shown["expanded"])[1])
        assert utc(-5) < watermark <= utc(), shown["expanded"]
