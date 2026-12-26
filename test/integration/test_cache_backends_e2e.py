"""The same caches on every backend, from a real Postgres, through every public surface (#321).

Each scenario runs on

* ``native``             no cache settings at all: ./flapi_cache.db
* ``memory``             ``duckdb.db_path: ':memory:'``
* ``ducklake``           a DuckLake catalog in a DuckDB file
* ``ducklake-postgres``  a DuckLake catalog in a second Postgres

and must give the same answers, except where the documentation says otherwise. Two Postgres servers
run in Docker (postgres/docker-compose.yml): the source of the caches, and the DuckLake catalog.
"""
import itertools
import json
import os
import pathlib
import re
import shutil
import subprocess
import threading
import time
from concurrent.futures import ThreadPoolExecutor

import pytest
import requests
import yaml

from flapi_process import TOKEN, FlapiProcess, flapii_command
from otel_helpers import flapi_binary, free_port
from postgres_servers import PostgresServers, require_docker

pytestmark = pytest.mark.standalone_server

BACKENDS = ["native", "memory", "ducklake", "ducklake-postgres"]
KEEPS = [b for b in BACKENDS if b != "memory"]
GUIDE = pathlib.Path(__file__).resolve().parents[2] / "docs" / "guides" / "caching.md"
PARQUET = "https://github.com/DataZooDE/flapi/raw/main/examples/data/customers.parquet"

SEED = """
CREATE TABLE orders (id INTEGER PRIMARY KEY, customer TEXT, amount NUMERIC(12, 2), note TEXT,
                     updated_at TIMESTAMP NOT NULL DEFAULT (now() AT TIME ZONE 'UTC'));
INSERT INTO orders SELECT i, 'Kunde ' || i || ' «Ü»', i * 1.25, CASE WHEN i % 5 = 0 THEN NULL ELSE 'it''s "' || i || '"' END,
                          TIMESTAMP '2026-01-01' + i * INTERVAL '1 minute' FROM generate_series(1, 40) i;
CREATE TABLE versions (id INTEGER, version INTEGER);
INSERT INTO versions SELECT i, 1 FROM generate_series(1, 5000) i;
CREATE TABLE delay (seconds DOUBLE PRECISION);
INSERT INTO delay VALUES (0);
CREATE VIEW slow_orders AS SELECT o.* FROM (SELECT pg_sleep(seconds) FROM delay) d, orders o;
"""
SOURCE_ROWS = """SELECT id, customer, amount::float8 AS amount, note,
                 to_char(updated_at, 'YYYY-MM-DD HH24:MI:SS.US') AS updated_at FROM orders ORDER BY id"""

TABLE = "{{cache.catalog}}.{{cache.schema}}.{{cache.table}}"
REBUILD = f"CREATE OR REPLACE TABLE {TABLE} AS SELECT * FROM pg.public.orders;"
FIRST, LATER = "{{^cache.previousSnapshotTimestamp}}", "{{#cache.previousSnapshotTimestamp}}"
END = "{{/cache.previousSnapshotTimestamp}}"
POPULATE = {
    "full": REBUILD,
    "append": f"""{FIRST}{REBUILD}{END}
{LATER}INSERT INTO {TABLE}
SELECT * FROM pg.public.orders WHERE id > {{{{cache.previousSnapshotTimestamp}}}};{END}""",
    "merge": f"""{FIRST}{REBUILD}{END}
{LATER}MERGE INTO {TABLE} AS t
USING (SELECT * FROM pg.public.orders
       WHERE updated_at > TIMESTAMP '{{{{{{cache.previousSnapshotTimestamp}}}}}}') AS s ON t.id = s.id
WHEN MATCHED THEN UPDATE SET customer = s.customer, amount = s.amount, note = s.note, updated_at = s.updated_at
WHEN NOT MATCHED THEN INSERT VALUES (s.id, s.customer, s.amount, s.note, s.updated_at);{END}""",
}
MODES = {
    "full": {},
    "append": {"cursor": {"column": "id", "type": "integer"}},
    "merge": {"cursor": {"column": "updated_at", "type": "timestamp"}, "primary-key": ["id"]},
}
SERVE = f"""SELECT id, customer, amount::DOUBLE AS amount, note, strftime(updated_at, '%Y-%m-%d %H:%M:%S.%f') AS updated_at
FROM {TABLE} ORDER BY id"""


@pytest.fixture(scope="module")
def postgres():
    require_docker()
    with PostgresServers() as servers:
        yield servers


class Shop:
    """One flapi project on one backend, with a database of its own on both Postgres servers."""

    def __init__(self, root, backend, postgres, *, cache=None):
        self.root, self.backend, self.pg = root, backend, postgres
        self.database = postgres.create_database()
        self.source(SEED)
        (root / "sqls").mkdir(parents=True)
        self.configure(**(cache or {}))

    def configure(self, *, name="flapi.yaml", ducklake=None, **cache):
        """Writes the main config; ``cache`` goes into the top-level cache block."""
        dsn = self.pg.dsn("source", self.database)
        config = {
            "project-name": "shop",
            "template": {"path": "./sqls"},
            "connections": {"shop": {
                "init": f"INSTALL postgres; LOAD postgres; ATTACH IF NOT EXISTS '{dsn}' AS pg (TYPE postgres);",
                "properties": {"database": "shop"}}},
            "mcp": {"enabled": True},
        }
        if self.backend == "memory":
            config["duckdb"] = {"db_path": ":memory:"}
        if self.backend.startswith("ducklake"):
            metadata = "./cache.ducklake" if self.backend == "ducklake" else \
                "postgres:" + self.pg.dsn("catalog", self.database)
            cache = {"backend": "ducklake", **cache, "ducklake": {
                "metadata-path": metadata, "data-path": "./cache_data", **(ducklake or {})}}
        if cache:
            config["cache"] = cache
        (self.root / name).write_text(yaml.safe_dump(config, allow_unicode=True))
        return self

    def source(self, text):
        return self.pg.sql("source", self.database, text)

    def source_rows(self):
        return self.pg.rows(self.database, SOURCE_ROWS)

    def reads(self, table="orders"):
        return self.pg.reads(self.database, table)

    def change_source(self):
        """Two new rows and one changed one."""
        self.source("INSERT INTO orders (id, customer, amount) SELECT max(id) + i, 'neu', 7.5 FROM orders, "
                    "generate_series(1, 2) i GROUP BY i; UPDATE orders SET amount = amount + 1, "
                    "updated_at = now() AT TIME ZONE 'UTC' WHERE id = 3")

    def endpoint(self, name, *, populate=REBUILD, serve=SERVE, table=None, tool=True, **cache):
        table = table or name
        config = {"url-path": f"/{name}", "method": "GET", "template-source": f"{name}.sql", "connection": ["shop"],
                  "cache": {"enabled": True, "table": table, "template-file": f"{name}_cache.sql", **cache}}
        if tool:
            config["mcp-tool"] = {"name": name, "description": f"Cached {name}"}
        (self.root / f"sqls/{name}.yaml").write_text(yaml.safe_dump(config))
        (self.root / f"sqls/{name}.sql").write_text(serve)
        (self.root / f"sqls/{name}_cache.sql").write_text(populate)
        return self

    def start(self, config="flapi.yaml", **kwargs):
        return FlapiProcess(config, self.root, **kwargs)

    def one_shot(self, *args):
        return subprocess.run([str(flapi_binary()), "cache", "refresh", "-c", "flapi.yaml", *args], cwd=self.root,
                              capture_output=True, text=True, timeout=120,
                              env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"})


@pytest.fixture
def shop(tmp_path, postgres):
    return lambda backend, **kwargs: Shop(tmp_path / "shop", backend, postgres, **kwargs)


def rest(server, name):
    return server.get(f"/{name}?limit=1000").json()["data"]


def mcp(server, name):
    [content] = server.tool(name)["content"]
    return json.loads(content["text"])


def wait_until(check, timeout=60, server=None):
    deadline = time.time() + timeout
    while not check():
        assert time.time() < deadline, server.log()[-4000:] if server else "timed out"
        time.sleep(0.1)


def appended(before, source):
    """What an append cache holds after a refresh: old rows as they were, and the new ones."""
    last = max(row["id"] for row in before)
    return before + [row for row in source if row["id"] > last]


@pytest.mark.parametrize("backend", BACKENDS)
def test_every_refresh_mode_through_every_trigger(shop, backend):
    s = shop(backend, cache={"scheduler": {"scan-interval": "1s"}})
    for mode, keys in MODES.items():
        s.endpoint(mode, populate=POPULATE[mode], **keys)
        s.endpoint(f"scheduled_{mode}", populate=POPULATE[mode], schedule="1s", **keys)
    # A write endpoint per mode, on the same cache table.
    for mode, keys in MODES.items():
        trigger = "invalidate-on-write" if mode == "full" else "refresh-on-write"
        (s.root / f"sqls/write_{mode}.yaml").write_text(yaml.safe_dump({
            "url-path": f"/write/{mode}", "method": "POST", "template-source": "write.sql", "connection": ["shop"],
            "operation": {"type": "write"},
            "request": [{"field-name": "id", "field-in": "body", "required": True, "validators": [{"type": "int"}]}],
            "cache": {"enabled": True, "table": mode, "template-file": f"{mode}_cache.sql", trigger: True, **keys}}))
    (s.root / "sqls/write.sql").write_text(
        "INSERT INTO pg.public.orders (id, customer, amount, updated_at) "
        "VALUES ({{ params.id }}, 'geschrieben', 1, now() AT TIME ZONE 'UTC')")

    def check(server, previous, prefix=""):
        source = s.source_rows()
        expected = {"full": source, "merge": source, "append": appended(previous, source)}
        wait_until(lambda: all(rest(server, prefix + mode) == expected[mode] for mode in MODES), 30, server)
        for mode in MODES:
            assert mcp(server, prefix + mode) == expected[mode], mode
        return expected["append"]

    with s.start() as server:
        server.wait_for()
        first = s.source_rows()
        rows = check(server, first)
        scheduled = check(server, first, "scheduled_")

        s.change_source()
        scheduled = check(server, scheduled, "scheduled_")
        for mode in MODES:
            result = json.loads(server.flapii("-o", "json", "cache", "refresh", f"/{mode}").stdout)
            assert result["mode"] == mode and result["status"] == "refreshed", result
            assert ("snapshot_id" in result) == backend.startswith("ducklake"), result
        rows = check(server, rows)

        for number, mode in enumerate(MODES):
            server.request("POST", f"/write/{mode}", expect=None, json={"id": 1001 + number}).raise_for_status()
            source, seen = s.source_rows(), rest(server, mode)
            if mode == "full":   # invalidate-on-write: before the answer
                assert seen == source
            wait_until(lambda: [r["id"] for r in rest(server, mode)] == [r["id"] for r in source], 30, server)
        for mode in MODES:
            server.flapii("cache", "refresh", f"/{mode}")
        rows = check(server, rows)

        if backend == "ducklake-postgres":   # the one backend another process can refresh meanwhile
            s.change_source()
            # Not the scheduled ones: when the server commits the same table at that moment, DuckLake refuses one of the two.
            r = s.one_shot(*[arg for mode in MODES for arg in ("--endpoint", f"/{mode}")])
            assert r.returncode == 0, r.stdout + r.stderr
            rows = check(server, rows)
        else:
            r = s.one_shot("--all")
            assert r.returncode == (2 if backend == "memory" else 1), r.stdout + r.stderr
        assert server.stop() == 0

    if backend == "memory":
        return
    s.change_source()
    r = s.one_shot("--all")
    assert r.returncode == 0, r.stdout + r.stderr
    summary = json.loads(r.stdout)
    assert summary["failed"] == 0 and len(summary["refreshed"]) == 6, summary
    with s.configure(warmup="never").start() as server:
        server.wait_for()
        check(server, rows)


@pytest.mark.parametrize("backend", BACKENDS)
def test_the_source_goes_away_and_comes_back(shop, backend):
    s = shop(backend, cache={"scheduler": {"scan-interval": "1s"}}).endpoint("orders", schedule="1s")
    with s.start() as server:
        server.wait_for()
        before = s.source_rows()
        assert rest(server, "orders") == before
        s.pg.stop()
        try:
            wait_until(lambda: server.get("/health").json()["caches"]["stale"] == 1, server=server)
            health = server.get("/health").json()
            assert health["status"] == "degraded" and health["stale"], health
            for _ in range(20):
                assert rest(server, "orders") == before
                assert mcp(server, "orders") == before
        finally:
            s.pg.start()
        s.change_source()
        wait_until(lambda: server.get("/health").json()["status"] == "ready", server=server)
        wait_until(lambda: rest(server, "orders") == s.source_rows(), server=server)


@pytest.mark.parametrize("backend", BACKENDS)
def test_a_restart_with_if_empty(shop, backend):
    s = shop(backend, cache={"warmup": "if-empty"})
    for mode, keys in MODES.items():
        s.endpoint(mode, populate=POPULATE[mode], **keys)
    with s.start() as server:
        server.wait_for()
        built = s.source_rows()
        assert server.stop() == 0
    s.change_source()
    reads = s.reads()
    assert reads >= 3, "the suite sees what is read from the source"
    with s.start() as server:
        server.wait_for()
        served = {mode: rest(server, mode) for mode in MODES}
        if backend == "memory":
            assert s.reads() >= reads + 3 and all(rows == s.source_rows() for rows in served.values())
        else:
            assert s.reads() == reads, "a restart does not query the source"
            assert all(rows == built for rows in served.values())
        # The watermark survived: an incremental refresh is still one.
        for mode in ("append", "merge"):
            result = json.loads(server.flapii("-o", "json", "cache", "refresh", f"/{mode}").stdout)
            assert result["full"] is False, result
        assert rest(server, "merge") == s.source_rows()


@pytest.mark.parametrize("end", ["killed", "stopped"])
@pytest.mark.parametrize("backend", BACKENDS)
def test_ended_in_the_middle_of_a_refresh(shop, backend, end):
    s = shop(backend, cache={"warmup": "if-empty"}).endpoint(
        "orders", populate=f"CREATE TABLE IF NOT EXISTS {TABLE} AS SELECT * FROM pg.public.orders LIMIT 0;\n"
        f"DELETE FROM {TABLE};\nINSERT INTO {TABLE} SELECT * FROM pg.public.slow_orders;")
    with s.start() as server:
        server.wait_for()
        built = s.source_rows()
        assert rest(server, "orders") == built
        s.change_source()
        # A server that is asked to stop does so when the source has answered.
        s.source(f"UPDATE delay SET seconds = {60 if end == 'killed' else 10}")

        def refresh():
            try:
                server.config("POST", "/endpoints/-orders/cache/refresh", expect=None, timeout=90)
            except requests.RequestException:
                pass   # no answer any more

        thread = threading.Thread(target=refresh)
        thread.start()
        # Only here: the query of a server killed in another test goes on in its database.
        active = ("SELECT count(*) FROM pg_stat_activity WHERE datname = current_database() AND state = 'active' "
                  "AND query LIKE 'COPY%slow_orders%'")
        wait_until(lambda: s.source(active) == "1", server=server)
        assert rest(server, "orders") == built, "readers do not see the half-done refresh"
        if end == "killed":
            server.kill()
        else:
            assert server.stop(timeout=60) == 0, server.log()[-3000:]
        thread.join()
    s.source("UPDATE delay SET seconds = 0")
    with s.start() as server:
        server.wait_for()
        assert rest(server, "orders") == (s.source_rows() if backend == "memory" else built)
        server.config("POST", "/endpoints/-orders/cache/refresh")
        assert rest(server, "orders") == s.source_rows()


@pytest.mark.parametrize("backend", BACKENDS)
def test_readers_never_see_a_refresh(shop, backend):
    """25 refreshes, every fifth from scratch, under readers: one complete version per answer."""
    s = shop(backend).endpoint("versions", populate=f"CREATE OR REPLACE TABLE {TABLE} AS SELECT * FROM pg.public.versions",
                               serve=f"SELECT version, count(*) AS n FROM {TABLE} GROUP BY version")
    s.endpoint("page", table="versions", serve=f"SELECT id, version FROM {TABLE} ORDER BY id")
    (s.root / "sqls/page_cache.sql").write_text((s.root / "sqls/versions_cache.sql").read_text())
    problems, done, answers = [], threading.Event(), itertools.count()

    def read(server, surface):
        latest = 0
        while not done.is_set():
            try:
                if surface == "page":
                    body = server.get("/page?limit=1000&offset=3000", timeout=30).json()
                    versions = {row["version"] for row in body["data"]}
                    assert len(body["data"]) == 1000 and body["total_count"] == 5000, body["total_count"]
                else:
                    rows = rest(server, "versions") if surface == "rest" else mcp(server, "versions")
                    versions = {row["version"] for row in rows}
                    assert [row["n"] for row in rows] == [5000], rows
                assert len(versions) == 1 and max(versions) >= latest, (versions, latest)
                latest = max(versions)
                next(answers)
            except Exception as e:   # reported below, not lost in the thread
                problems.append(f"{surface}: {e}")
                return

    with s.start() as server:
        server.wait_for()
        readers = [threading.Thread(target=read, args=(server, surface)) for surface in ("rest", "rest", "page", "mcp")]
        for reader in readers:
            reader.start()
        try:
            for number in range(2, 27):
                s.source(f"UPDATE versions SET version = {number}")
                full = "?full=true" if number % 5 == 0 else ""
                assert server.config("POST", f"/endpoints/-versions/cache/refresh{full}").json()["rows_affected"] == 5000
        finally:
            done.set()
            for reader in readers:
                reader.join()
        assert not problems, problems
        assert next(answers) > 100
        assert rest(server, "versions") == [{"version": 26, "n": 5000}]


@pytest.mark.parametrize("backend", BACKENDS)
def test_every_flapii_cache_command(shop, backend):
    lake = backend.startswith("ducklake")
    s = shop(backend).endpoint("orders", schedule="6h", populate=POPULATE["merge"], **MODES["merge"])
    s.endpoint("old", retention={"keep-last-snapshots": 2} if lake else {}, populate=REBUILD)
    if not lake:
        config = yaml.safe_load((s.root / "sqls/old.yaml").read_text())
        del config["cache"]["retention"]
        (s.root / "sqls/old.yaml").write_text(yaml.safe_dump(config))

    with s.start() as server:
        server.wait_for()

        def flapii(*args, expect=0):
            r = server.flapii("-o", "json", "cache", *args, expect=expect)
            return json.loads(r.stdout) if r.returncode == 0 else r.stdout + r.stderr

        caches = flapii("list")
        assert set(caches) == {"/orders", "/old"} and caches["/orders"]["table"] == "orders"
        assert flapii("get", "/orders")["enabled"] is True
        assert "MERGE INTO" in json.dumps(flapii("template", "/orders"))
        assert "/orders" in server.flapii("cache", "list").stdout

        result = flapii("refresh", "/orders")
        assert (result["mode"], result["full"], result["rows_affected"]) == ("merge", False, 0), result
        result = flapii("refresh", "/orders", "--full")
        assert result["full"] is True and result["rows_affected"] == 40, result

        rows = flapii("audit", "/orders")
        assert [row["full"] for row in rows] == [True, False, True], rows
        # The newest refreshed nothing: no change, no snapshot.
        assert [row["snapshot_id"] is not None for row in rows] == [lake, False, lake], rows
        assert "success" in server.flapii("cache", "audit", "/orders", "--output", "table").stdout
        assert len(flapii("audit", "--table", "old")) == 1

        server.flapii("cache", "update", "/orders", "--schedule", "2h")
        assert flapii("get", "/orders")["schedule"] == "2h"
        new = s.root / "new_template.sql"
        new.write_text(REBUILD + "\n-- edited")
        server.flapii("cache", "update-template", "/orders", "--file", str(new))
        assert "edited" in (s.root / "sqls/orders_cache.sql").read_text()

        for _ in range(3):
            flapii("refresh", "/old")
        gc = flapii("gc", "/old")
        if lake:
            assert gc["status"] in ("expired", "nothing_to_expire"), gc
            assert flapii("compact")["status"] and flapii("compact", "/orders")["status"]
        else:
            assert gc["status"] == "not_applicable" and "cache.backend: ducklake" in gc["message"], gc
            assert "cache.backend: ducklake" in flapii("compact", expect=1)

        assert "cache_table_in_use" in flapii("drop-table", "cache.old", expect=1)
        server.config("DELETE", "/endpoints/-old")
        assert flapii("drop-table", "cache.old")["status"] == "dropped"
        assert "table_not_found" in flapii("drop-table", "cache.old", expect=1)
        assert rest(server, "orders") == s.source_rows()


@pytest.mark.parametrize("backend", BACKENDS)
def test_a_parquet_file_on_the_web(shop, backend):
    columns = "c_custkey, c_name, c_mktsegment, c_acctbal::DOUBLE AS c_acctbal"
    s = shop(backend).endpoint(
        "customers", populate=f"CREATE OR REPLACE TABLE {TABLE} AS SELECT {columns} FROM read_parquet('{PARQUET}')",
        serve=f"SELECT * FROM {TABLE} ORDER BY c_custkey")
    s.endpoint("segments", table="customers", tool=False,
               serve=f"SELECT c_mktsegment AS segment, count(*) AS customers FROM {TABLE} GROUP BY ALL ORDER BY 1")
    shutil.copy(s.root / "sqls/customers_cache.sql", s.root / "sqls/segments_cache.sql")
    local = pathlib.Path(__file__).resolve().parents[2] / "examples/data/customers.parquet"
    (s.root / "sqls/local.yaml").write_text(yaml.safe_dump(
        {"url-path": "/local", "method": "GET", "template-source": "local.sql", "connection": ["shop"]}))
    (s.root / "sqls/local.sql").write_text(f"SELECT {columns} FROM read_parquet('{local}') ORDER BY c_custkey")
    with s.start() as server:
        server.wait_for()
        assert rest(server, "customers") == rest(server, "local") and len(rest(server, "customers")) == 1000
        assert [row["segment"] for row in rest(server, "segments")] == [
            "AUTOMOBILE", "BUILDING", "FURNITURE", "HOUSEHOLD", "MACHINERY"]


def test_the_caching_guide_quick_start_word_for_word(tmp_path):
    """Section 1 of docs/guides/caching.md: its commands and files, in the order they are written."""
    section = GUIDE.read_text().split("\n## 1. ", 1)[1].split("\n## 2. ", 1)[0]
    blocks = re.findall(r"^```(\w+)\n(.*?)^```", section, re.S | re.M)
    port, base = free_port(), None
    flapi, flapii = str(flapi_binary()), flapii_command()
    env = {**os.environ, "NO_COLOR": "1", "DATAZOO_DISABLE_TELEMETRY": "1", "FLAPI_PORT": str(port),
           "FLAPI_BASE_URL": f"http://localhost:{port}", "FLAPI_CONFIG_SERVICE_TOKEN": TOKEN}
    names = f'flapi() {{ exec "{flapi}" "$@"; }}\nflapii() {{ {" ".join(flapii)} "$@"; }}\nset -e\n'
    cwd, server, outputs = tmp_path, None, []
    try:
        for language, body in blocks:
            if language in ("yaml", "sql"):
                name = re.match(r"(?:#|--) (\S+)\n", body).group(1)
                (cwd / name).write_text(body)
                continue
            if language == "text":      # what a command prints
                continue
            assert language == "bash", language
            body = re.sub(r"^export FLAPI_CONFIG_SERVICE_TOKEN=.*\n", "", body, flags=re.M)   # the test's own
            script = names + body.replace("localhost:8080", f"localhost:{port}")
            if re.search(r"^flapi -c", body, re.M):
                server = subprocess.Popen(["bash", "-c", script], cwd=cwd, env=env, text=True,
                                          stdout=open(tmp_path / "server.log", "w"), stderr=subprocess.STDOUT)

                def ready():
                    assert server.poll() is None, (tmp_path / "server.log").read_text()
                    try:
                        return requests.get(f"http://localhost:{port}/health", timeout=5).status_code == 200
                    except requests.RequestException:
                        return False
                wait_until(ready)
                continue
            r = subprocess.run(["bash", "-c", script], cwd=cwd, env=env, capture_output=True, text=True, timeout=120)
            assert r.returncode == 0, f"{body}\n{r.stdout}\n{r.stderr}"
            outputs.append(r.stdout)
            if "cd shop" in body:
                cwd = tmp_path / "shop"
    finally:
        if server:
            server.terminate()
            server.wait(30)
    said = "\n".join(outputs)
    assert '"segment":"AUTOMOBILE"' in said and '"status":"ready"' in said and "Cache refreshed successfully" in said, said
    assert (cwd / "flapi_cache.db").is_file(), "the first cache a reader builds needs no DuckLake"
    assert not list(cwd.glob("*.ducklake"))


def test_the_documented_postgres_connection(shop):
    """Step 5 of docs/guides/data-sources.md: a secret from the environment and a read-only ATTACH."""
    s = shop("native")
    step = (GUIDE.parent / "data-sources.md").read_text().split("\n## 5. ", 1)[1].split("\n## 6. ", 1)[0]
    documented = yaml.safe_load(re.search(r"^```yaml\n(.*?)^```", step, re.S | re.M).group(1))
    init = documented["connections"]["shop"]["init"]
    for theirs, ours in (("PORT 5432", f"PORT {s.pg.ports['source']}"), ("DATABASE 'shop'", f"DATABASE '{s.database}'")):
        assert theirs in init
        init = init.replace(theirs, ours)
    config = yaml.safe_load((s.root / "flapi.yaml").read_text())
    config["template"], config["connections"]["shop"]["init"] = documented["template"], init
    (s.root / "flapi.yaml").write_text(yaml.safe_dump(config))
    s.endpoint("orders")
    s.endpoint("write", populate="INSERT INTO pg.public.orders (id) VALUES (999);", tool=False)
    with s.start(env={"PG_HOST": "127.0.0.1", "PG_USER": "postgres", "PG_PASSWORD": "flapi"}) as server:
        server.wait_for("/orders")
        assert rest(server, "orders") == s.source_rows()
        # READ_ONLY: no template can write through the attachment.
        wait_until(lambda: server.get("/write", 503).json()["error"] == "cache_build_failed", server=server)
    assert "read-only" in server.log()


@pytest.mark.parametrize("readers", [0, 4])
def test_the_native_file_stops_growing(shop, readers):
    """50 rebuilds of a million rows: the file holds the old and the new copy, not every copy. Also when there is no
    moment without a request: each takes about as long as a rebuild, so one is always older than the last commit."""
    slow = f"SELECT sum(hash(a.h, s.i) % 7) FROM {TABLE} a, range(15) s(i)"
    s = shop("native").endpoint(
        "big", populate=f"CREATE OR REPLACE TABLE {TABLE} AS SELECT i AS id, hash(i) AS h, i % 1000 AS bucket, "
        "'text ' || (i % 5000) AS note FROM range(1000000) t(i)",
        serve=f"SELECT count(*) AS n, count(DISTINCT note) AS notes, ({slow}) > 0 AS slow FROM {TABLE}")

    def size():
        return sum(f.stat().st_size for f in s.root.glob("flapi_cache.db*"))

    sizes, answers, done = [], [], threading.Event()

    def read(server):
        while not done.is_set():
            answers.append(rest(server, "big"))

    with s.start() as server:
        server.wait_for()
        sizes.append(size())
        with ThreadPoolExecutor(max(readers, 1)) as pool:
            running = [pool.submit(read, server) for _ in range(readers)]
            try:
                for _ in range(50):
                    assert server.config("POST", "/endpoints/-big/cache/refresh").json()["rows_affected"] == 1000000
                    sizes.append(size())
            finally:
                done.set()
            for reader in running:
                reader.result()
        answers.append(rest(server, "big"))
        assert all(answer == [{"n": 1000000, "notes": 5000, "slow": True}] for answer in answers)
        assert len(answers) > 10 * readers
        assert server.stop() == 0
    # The oldest request can hold one more copy, whenever it comes.
    assert max(sizes[25:]) <= 1.1 * (max(sizes[:25]) + bool(readers) * sizes[0]), sizes
    assert max(sizes) <= 6 * sizes[0], sizes


# ── what only a shared catalog can do ─────────────────────────────────────────────────────────────

def test_one_writer_and_two_replicas(shop, tmp_path):
    s = shop("ducklake-postgres").endpoint("orders", populate=POPULATE["merge"], **MODES["merge"])
    s.configure(name="replica.yaml", ducklake={"read-only": True})
    with s.start() as writer:
        writer.wait_for()
        with s.start("replica.yaml") as one, s.start("replica.yaml") as two:
            replicas = [one.wait_for(), two.wait_for()]
            for _ in range(5):
                s.change_source()
                writer.flapii("cache", "refresh", "/orders")
                expected = s.source_rows()
                for server in (writer, *replicas):
                    assert rest(server, "orders") == expected
                    assert mcp(server, "orders") == expected
            reads = s.reads()
            for replica in replicas:
                assert replica.config("POST", "/endpoints/-orders/cache/refresh", expect=409).json()["error"]
            assert s.reads() == reads, "a replica never reads the source"
            # The writer goes away; the replicas do not notice.
            writer.kill()
            for replica in replicas:
                assert rest(replica, "orders") == expected
                assert replica.stop() == 0
    with s.start() as writer:
        writer.wait_for()
        assert rest(writer, "orders") == s.source_rows()


def test_a_replica_before_its_writer(shop):
    """No catalog yet: the replica says what to start first, and works once that has happened."""
    s = shop("ducklake-postgres").endpoint("orders")
    s.configure(name="replica.yaml", ducklake={"read-only": True})
    r = subprocess.run([str(flapi_binary()), "-c", "replica.yaml", "-p", str(free_port())], cwd=s.root,
                       capture_output=True, text=True, timeout=120, env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"})
    output = r.stdout + r.stderr
    assert r.returncode == 1 and "start the writer first" in output, output
    assert "password=flapi" not in output.split("Failed to attach DuckLake catalog", 1)[-1], output
    assert s.one_shot("--all").returncode == 0
    with s.start("replica.yaml") as replica:
        replica.wait_for()
        assert rest(replica, "orders") == s.source_rows()
