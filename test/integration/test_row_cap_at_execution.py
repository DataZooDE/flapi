"""A row cap stops the query, not the response (B3).

`mcp-tool.response.max-rows` and `mcp-resource.response.max-rows` used to be applied after the
whole result was materialised: a tool over a 10M-row source made flAPI build all 10M rows, turn
them into JSON text, parse that text again, and then keep 100. For an agent calling a tool over
a large SAP-backed table that is minutes of work and gigabytes of memory for 100 rows.

The cap now applies while the result is read: flAPI fetches max-rows + 1 rows from a streaming
result (the extra row says whether the answer was cut) and closes the result, which stops
DuckDB. These tests run a real flapi process over a 10M-row source that cannot be answered
from a LIMIT pushdown (a projection with md5 and a join), and over a real 2M-row parquet file,
and check: the call returns within a second, with exactly max-rows rows and an explicit
truncated flag, and the process's peak RSS stays far below what the 10M rows cost.

REST pages have always run under `LIMIT limit+1 OFFSET offset`; their tests here pin that
`next` (REST's truncation signal) and the memory bound stay that way.
"""
import json
import os
import pathlib
import shutil
import subprocess
import tempfile
import time

import pytest
import requests

from otel_helpers import flapi_binary
from test_duckdb_upgrade import AUTH, ENV, Run

pytestmark = [
    pytest.mark.standalone_server,
    pytest.mark.skipif(not os.path.exists("/proc/self/status"), reason="needs /proc"),
]

ROWS = 10_000_000
PARQUET_ROWS = 2_000_000   # enough to cost >1 GB materialised; cheap to write per run
CAP = 100

# Not answerable by a LIMIT pushdown into range(): every row is projected through md5 and
# joined against a small table, so DuckDB has to run the pipeline row by row.
BIG_SQL = (
    "SELECT r.i AS id, r.i * 2 AS twice, md5(r.i::VARCHAR) AS h, d.label\n"
    f"FROM range({ROWS}) r(i) JOIN (VALUES (0, 'even'), (1, 'odd')) d(k, label) ON r.i % 2 = d.k\n"
)
PARQUET_SQL = (
    "SELECT p.id, p.amount * 2 AS doubled, upper(p.category) AS cat, md5(p.id::VARCHAR) AS h\n"
    "FROM read_parquet('{{{ conn.path }}}') p WHERE p.amount >= 0\n"
)
N_SQL = "SELECT i AS id, md5(i::VARCHAR) AS h FROM range({{ params.n }}) t(i)\n"

# Materialising 10M rows of these shapes costs well over a gigabyte; reading 101 of them costs
# DuckDB's per-thread morsel state and a streaming buffer. 150 MB leaves room for the allocator
# and the thread pool while staying an order of magnitude under the old cost.
RSS_GROWTH_LIMIT_KB = 150 * 1024
# The memory bound is the one that matters and holds on any build. Time is bounded too, but a
# debug DuckDB is many times slower, so its limit is the release one times ten (the uncapped
# path took 49 s on release).
TIME_LIMIT_S = 1.0 if "/release/" in flapi_binary() else 10.0

MEASUREMENTS = []


def write_project(root, parquet_path):
    sqls = os.path.join(root, "sqls")
    os.makedirs(sqls)
    with open(os.path.join(root, "flapi.yaml"), "w") as f:
        f.write(
            "project-name: row-cap\n"
            "template:\n  path: ./sqls\n"
            "connections:\n"
            "  c:\n    properties: {}\n"
            "  pq:\n    properties:\n"
            f"      path: '{parquet_path}'\n"
            "rate_limit:\n  enabled: false\n"
        )
    files = {
        "big.sql": BIG_SQL,
        "pq.sql": PARQUET_SQL,
        "n.sql": N_SQL,
        "big.yaml": (
            "url-path: /big\nmethod: GET\ntemplate-source: big.sql\nconnection: [c]\n"
            f"mcp-tool:\n  name: big_tool\n  description: 10M rows\n  response:\n    max-rows: {CAP}\n"
        ),
        "big_nocount.yaml": (
            "url-path: /big_nocount\nmethod: GET\ntemplate-source: big.sql\nconnection: [c]\n"
            "total-count: false\n"
        ),
        "big_res.yaml": (
            "template-source: big.sql\nconnection: [c]\n"
            f"mcp-resource:\n  name: big_res\n  description: 10M rows\n  response:\n    max-rows: {CAP}\n"
        ),
        "pq.yaml": (
            "url-path: /pq\nmethod: GET\ntemplate-source: pq.sql\nconnection: [pq]\n"
            f"mcp-tool:\n  name: pq_tool\n  description: 10M parquet rows\n  response:\n    max-rows: {CAP}\n"
        ),
        "n.yaml": (
            "url-path: /n\nmethod: GET\ntemplate-source: n.sql\nconnection: [c]\n"
            "request:\n  - field-name: n\n    field-in: query\n    required: true\n"
            "    validators:\n      - type: int\n        min: 0\n        max: 100000000\n"
            f"mcp-tool:\n  name: n_tool\n  description: n rows\n  response:\n    max-rows: {CAP}\n"
        ),
        # Fails at row `fail_at`: past the cap the stream is closed before DuckDB gets there.
        "boom.sql": "SELECT CASE WHEN i < {{ params.fail_at }} THEN i ELSE error('boom') END AS id "
                    "FROM range(10000000) t(i)\n",
        "boom.yaml": (
            "template-source: boom.sql\nconnection: [c]\n"
            "request:\n  - field-name: fail_at\n    field-in: query\n    required: true\n"
            "    validators:\n      - type: int\n        min: 0\n        max: 100000000\n"
            f"mcp-tool:\n  name: boom_tool\n  description: fails at fail_at\n  response:\n    max-rows: {CAP}\n"
        ),
        "small.yaml": (
            "url-path: /small\nmethod: GET\ntemplate-source: n.sql\nconnection: [c]\n"
            "request:\n  - field-name: n\n    field-in: query\n    required: true\n"
            "    validators:\n      - type: int\n        min: 0\n        max: 1000\n"
            "mcp-tool:\n  name: small_tool\n  description: warm-up\n"
        ),
    }
    for name, text in files.items():
        with open(os.path.join(sqls, name), "w") as f:
            f.write(text)


@pytest.fixture(scope="module")
def parquet_path():
    import numpy as np
    import pyarrow as pa
    import pyarrow.parquet as pq

    d = tempfile.mkdtemp(prefix="flapi_rowcap_pq_")
    path = os.path.join(d, "big.parquet")
    ids = np.arange(PARQUET_ROWS, dtype=np.int64)
    categories = pa.DictionaryArray.from_arrays(pa.array(ids % 4, pa.int32()), pa.array(["a", "b", "c", "d"]))
    pq.write_table(pa.table({"id": ids, "amount": ids * 0.5, "category": categories}), path)
    yield path
    shutil.rmtree(d, ignore_errors=True)


@pytest.fixture
def server(parquet_path):
    """A fresh process per test: VmHWM is a process-lifetime peak."""
    root = tempfile.mkdtemp(prefix="flapi_rowcap_")
    write_project(root, parquet_path)
    run = Run(flapi_binary(), root)
    yield run
    run.stop()
    shutil.rmtree(root, ignore_errors=True)


def status_kb(pid, key):
    with open(f"/proc/{pid}/status") as f:
        return next(int(line.split()[1]) for line in f if line.startswith(key + ":"))


def rpc(base, method, params, timeout=180):
    r = requests.post(f"{base}/mcp/jsonrpc",
                      json={"jsonrpc": "2.0", "id": 1, "method": method, "params": params}, timeout=timeout)
    assert r.status_code == 200, r.text
    body = r.json()
    assert "result" in body, body
    return body["result"]


def call_tool(base, name, arguments=None):
    return rpc(base, "tools/call", {"name": name, "arguments": arguments or {}})


def warm_up(run):
    """Load extensions, plan once and start the thread pool before the peak is measured."""
    call_tool(run.base, "small_tool", {"n": 10})
    requests.get(f"{run.base}/small?n=10", timeout=30)


def measured(run, label, request):
    """Run `request` against a warmed-up server; return (result, seconds, peak growth in KB)."""
    warm_up(run)
    pid = run.proc.pid
    before = status_kb(pid, "VmHWM")
    start = time.monotonic()
    result = request()
    seconds = time.monotonic() - start
    grown = status_kb(pid, "VmHWM") - before
    MEASUREMENTS.append((label, seconds, grown))
    print(f"\n[row-cap] {label}: {seconds * 1000:.0f} ms, peak RSS grew {grown / 1024:.1f} MB")
    return result, seconds, grown


def assert_bounded(label, seconds, grown, timed=True):
    if timed:
        assert seconds < TIME_LIMIT_S, f"{label} took {seconds:.2f} s"
    assert grown < RSS_GROWTH_LIMIT_KB, f"{label}: peak RSS grew {grown / 1024:.0f} MB"


def tool_rows(result):
    assert not result.get("isError"), result
    rows = json.loads(result["content"][0]["text"])
    assert result["structuredContent"]["rows"] == rows
    assert result["structuredContent"]["row_count"] == len(rows)
    return rows


def assert_tool_truncated(result, truncated):
    """The cap is said in the result: structuredContent.truncated, and on the text block the
    same `_meta` a capped resources/read carries."""
    assert result["structuredContent"]["truncated"] is truncated, result["structuredContent"].keys()
    meta = result["content"][0].get("_meta", {})
    if truncated:
        assert meta.get("truncated") is True, result["content"][0].keys()
        assert meta.get("max_rows") == CAP
    else:
        assert "truncated" not in meta


# --- MCP tools/call ---------------------------------------------------------------------------

def test_mcp_tool_over_10m_rows_reads_only_the_cap(server):
    result, seconds, grown = measured(server, "MCP tools/call range+md5+join",
                                      lambda: call_tool(server.base, "big_tool"))
    rows = tool_rows(result)
    assert len(rows) == CAP
    assert rows[0].keys() == {"id", "twice", "h", "label"}
    assert_tool_truncated(result, True)
    assert_bounded("MCP tools/call range+md5+join", seconds, grown)


def test_mcp_tool_over_a_large_parquet_file_reads_only_the_cap(server):
    result, seconds, grown = measured(server, "MCP tools/call parquet",
                                      lambda: call_tool(server.base, "pq_tool"))
    rows = tool_rows(result)
    assert len(rows) == CAP
    assert rows[0].keys() == {"id", "doubled", "cat", "h"}
    assert_tool_truncated(result, True)
    assert_bounded("MCP tools/call parquet", seconds, grown)


@pytest.mark.parametrize("n, truncated", [(CAP - 1, False), (CAP, False), (CAP + 1, True)])
def test_mcp_tool_is_truncated_only_past_the_cap(server, n, truncated):
    rows = tool_rows(result := call_tool(server.base, "n_tool", {"n": n}))
    assert len(rows) == min(n, CAP)
    assert [r["id"] for r in rows] == list(range(min(n, CAP)))
    assert_tool_truncated(result, truncated)


def test_an_uncapped_tool_says_nothing_about_truncation(server):
    result = call_tool(server.base, "small_tool", {"n": 3})
    assert len(tool_rows(result)) == 3
    assert "truncated" not in result["structuredContent"]
    assert "_meta" not in result["content"][0]


def test_a_capped_tool_still_pages_with_limit_and_offset(server):
    rows = tool_rows(result := call_tool(server.base, "n_tool", {"n": 1000, "limit": 10, "offset": 20}))
    assert [r["id"] for r in rows] == list(range(20, 30))
    assert_tool_truncated(result, False)   # the page, not the cap, bounded it


def test_a_page_larger_than_the_cap_is_cut_by_the_cap(server):
    rows = tool_rows(result := call_tool(server.base, "n_tool", {"n": 1000, "limit": 500, "offset": 3}))
    assert [r["id"] for r in rows] == list(range(3, 3 + CAP))
    assert_tool_truncated(result, True)


def test_an_error_well_past_the_cap_is_never_reached(server):
    rows = tool_rows(call_tool(server.base, "boom_tool", {"fail_at": 5_000_000}))
    assert len(rows) == CAP


def test_an_error_just_past_the_cap_still_fails_the_call(server):
    """DuckDB evaluates whole chunks (~2048 rows): the query stops within about a chunk of the
    cap, not at row max-rows + 1, so an error in row max-rows + 1 still surfaces."""
    result = call_tool(server.base, "boom_tool", {"fail_at": CAP + 1})
    assert result.get("isError") is True, result


def test_an_error_within_the_cap_is_a_tool_error(server):
    """A streaming result reports a runtime error only when a fetch fails; it must not
    turn into a short, successful answer."""
    result = call_tool(server.base, "boom_tool", {"fail_at": 10})
    assert result.get("isError") is True, result
    # And the connection is usable afterwards.
    assert len(tool_rows(call_tool(server.base, "small_tool", {"n": 2}))) == 2


def test_the_process_serves_on_after_a_capped_call(server):
    """Closing the stream mid-query must leave the pooled connection usable."""
    for _ in range(3):
        assert len(tool_rows(call_tool(server.base, "big_tool"))) == CAP
        assert len(tool_rows(call_tool(server.base, "small_tool", {"n": 5}))) == 5
        r = requests.get(f"{server.base}/small?n=7", timeout=30)
        assert r.status_code == 200 and len(r.json()["data"]) == 7


def test_a_capped_multi_statement_template_streams_without_connection_reuse(parquet_path, monkeypatch):
    """Without the pooled connection (and its prepared-statement cache) the streaming statement
    is prepared from the extracted statements and owned by the executor until the stream is
    closed; every statement but the last runs first."""
    import test_duckdb_upgrade
    monkeypatch.setattr(test_duckdb_upgrade, "ENV", {**test_duckdb_upgrade.ENV, "FLAPI_NO_CONNECTION_REUSE": "1"})
    root = tempfile.mkdtemp(prefix="flapi_rowcap_multi_")
    write_project(root, parquet_path)
    with open(os.path.join(root, "sqls", "multi.sql"), "w") as f:
        f.write("SET VARIABLE factor = 3;\n"
                "SELECT i * getvariable('factor') AS v, md5(i::VARCHAR) AS h FROM range(10000000) t(i)\n")
    with open(os.path.join(root, "sqls", "multi.yaml"), "w") as f:
        f.write("template-source: multi.sql\nconnection: [c]\n"
                f"mcp-tool:\n  name: multi_tool\n  description: two statements\n  response:\n    max-rows: {CAP}\n")
    run = Run(flapi_binary(), root)
    try:
        for _ in range(3):
            result, seconds, grown = measured(run, "MCP tools/call multi-statement, no reuse",
                                              lambda: call_tool(run.base, "multi_tool"))
            rows = tool_rows(result)
            assert [r["v"] for r in rows] == [i * 3 for i in range(CAP)]
            assert_tool_truncated(result, True)
            assert_bounded("MCP tools/call multi-statement, no reuse", seconds, grown)
    finally:
        run.stop()
        shutil.rmtree(root, ignore_errors=True)


# --- MCP resources/read -----------------------------------------------------------------------

def test_mcp_resource_over_10m_rows_reads_only_the_cap(server):
    result, seconds, grown = measured(server, "MCP resources/read",
                                      lambda: rpc(server.base, "resources/read", {"uri": "flapi://big_res"}))
    content = result["contents"][0]
    assert len(json.loads(content["text"])) == CAP
    assert content["_meta"]["truncated"] is True
    assert content["_meta"]["max_rows"] == CAP
    # The total is not computed any more: that would be the full scan the cap avoids.
    assert "row_count" not in content["_meta"]
    assert_bounded("MCP resources/read", seconds, grown)


# --- REST -------------------------------------------------------------------------------------

@pytest.mark.parametrize("path", ["/big", "/big_nocount"], ids=["total-count", "no-total-count"])
def test_rest_page_over_10m_rows_is_bounded(server, path):
    r, seconds, grown = measured(server, f"REST GET {path}?limit={CAP}",
                                 lambda: requests.get(f"{server.base}{path}?limit={CAP}", timeout=180))
    assert r.status_code == 200, r.text
    body = r.json()
    assert len(body["data"]) == CAP
    assert body["next"], body.keys()   # REST says "there is more" with `next`
    if path == "/big":
        assert body["total_count"] == ROWS
    # total-count runs a full COUNT(*) over the 10M rows: not what the cap bounds, so untimed.
    assert_bounded(f"REST GET {path}", seconds, grown, timed=path != "/big")


@pytest.mark.parametrize("n, more", [(CAP, False), (CAP + 1, True)])
def test_rest_page_says_more_only_past_the_limit(server, n, more):
    body = requests.get(f"{server.base}/n?n={n}&limit={CAP}", timeout=30).json()
    assert len(body["data"]) == CAP
    assert bool(body["next"]) is more
    assert body["total_count"] == n


def test_rest_parquet_page_is_bounded(server):
    r, seconds, grown = measured(server, "REST GET /pq",
                                 lambda: requests.get(f"{server.base}/pq?limit={CAP}", timeout=180))
    assert r.status_code == 200, r.text
    assert len(r.json()["data"]) == CAP and r.json()["next"]
    assert_bounded("REST GET /pq", seconds, grown)


# --- configuration ----------------------------------------------------------------------------

@pytest.mark.parametrize("block", ["mcp-tool", "mcp-resource"])
@pytest.mark.parametrize("max_rows", [0, -1])
def test_max_rows_below_one_is_refused_at_validation(tmp_path, block, max_rows):
    """max-rows: 0 would answer every call with [] and truncated:true, and a paged tool with a
    `next` that names the same page: an agent following it pages forever."""
    root = str(tmp_path)
    write_project(root, os.path.join(root, "unused.parquet"))
    with open(os.path.join(root, "sqls", "zero.yaml"), "w") as f:
        f.write(f"template-source: n.sql\nconnection: [c]\n"
                f"{block}:\n  name: zero\n  description: zero\n  response:\n    max-rows: {max_rows}\n")
    r = subprocess.run([flapi_binary(), "-c", "flapi.yaml", "--validate-config", "--log-level", "error"],
                       cwd=root, capture_output=True, text=True, timeout=120, env=ENV)
    out = r.stdout + r.stderr
    assert r.returncode == 1, out[-3000:]
    assert f"{block}.response.max-rows must be at least 1" in out, out[-3000:]


def test_max_rows_of_one_is_accepted(tmp_path):
    root = str(tmp_path)
    write_project(root, os.path.join(root, "unused.parquet"))
    with open(os.path.join(root, "sqls", "one.yaml"), "w") as f:
        f.write("template-source: n.sql\nconnection: [c]\n"
                "mcp-tool:\n  name: one\n  description: one\n  response:\n    max-rows: 1\n")
    r = subprocess.run([flapi_binary(), "-c", "flapi.yaml", "--validate-config", "--log-level", "error"],
                       cwd=root, capture_output=True, text=True, timeout=120, env=ENV)
    assert r.returncode == 0, (r.stdout + r.stderr)[-3000:]


# --- edge paths of the streaming read ---------------------------------------------------------

def edge_project(root, connections, endpoints, extra=""):
    """A project with its own connections and endpoints: {file name: text} under sqls/."""
    sqls = os.path.join(root, "sqls")
    os.makedirs(sqls, exist_ok=True)
    with open(os.path.join(root, "flapi.yaml"), "w") as f:
        f.write("project-name: row-cap-edges\ntemplate:\n  path: ./sqls\n"
                f"connections:\n{connections}{extra}rate_limit:\n  enabled: false\n")
    for name, text in endpoints.items():
        with open(os.path.join(sqls, name), "w") as f:
            f.write(text)


def capped_tool_yaml(name, sql_file, connection="c", extra=""):
    return (f"template-source: {sql_file}\nconnection: [{connection}]\n{extra}"
            f"mcp-tool:\n  name: {name}\n  description: {name}\n  response:\n    max-rows: {CAP}\n")


@pytest.fixture
def edge_root():
    root = tempfile.mkdtemp(prefix="flapi_rowcap_edge_")
    yield root
    shutil.rmtree(root, ignore_errors=True)


def test_a_capped_template_that_parses_only_after_its_prelude_ran(edge_root):
    """Uncapped, DuckDB parses a multi-statement template one statement at a time, so an earlier
    statement can change how a later one parses. Adding max-rows must not change whether the
    template works."""
    deep = "(" + "+".join(["i"] * 1500) + ")"   # deeper than the default max_expression_depth
    sql = f"SET max_expression_depth TO 100000;\nSELECT {deep} AS v FROM range(10000000) t(i)\n"
    edge_project(edge_root, "  c:\n    properties: {}\n", {
        "deep.sql": sql,
        "deep.yaml": capped_tool_yaml("deep_tool", "deep.sql"),
        "deep_free.yaml": ("template-source: deep.sql\nconnection: [c]\n"
                           "mcp-tool:\n  name: deep_free\n  description: uncapped, small\n"),
        "deep_small.sql": sql.replace("range(10000000)", "range(3)"),
        "deep_small.yaml": ("template-source: deep_small.sql\nconnection: [c]\n"
                            "mcp-tool:\n  name: deep_small\n  description: uncapped\n"),
    })
    run = Run(flapi_binary(), edge_root)
    try:
        # Precondition: the template works uncapped.
        assert [r["v"] for r in tool_rows(call_tool(run.base, "deep_small"))] == [0, 1500, 3000], run.output()[-2000:]
        for _ in range(2):
            result = call_tool(run.base, "deep_tool")
            assert not result.get("isError"), run.output()[-2000:]
            rows = tool_rows(result)
            assert [r["v"] for r in rows] == [i * 1500 for i in range(CAP)]
            assert_tool_truncated(result, True)
    finally:
        run.stop()


def test_a_capped_template_with_a_multi_statement_pragma_before_it(edge_root):
    """PRAGMA copy_database expands into two COPY statements before the final SELECT runs."""
    sql = ("DETACH DATABASE IF EXISTS pdst;\n"
           "ATTACH IF NOT EXISTS ':memory:' AS psrc;\n"
           "CREATE OR REPLACE TABLE psrc.t AS SELECT i FROM range(100000) t(i);\n"
           "ATTACH ':memory:' AS pdst;\n"
           "PRAGMA copy_database(psrc, pdst);\n"
           "SELECT i FROM pdst.t ORDER BY i\n")
    edge_project(edge_root, "  c:\n    properties: {}\n", {
        "prag.sql": sql,
        "prag.yaml": capped_tool_yaml("prag_tool", "prag.sql"),
    })
    run = Run(flapi_binary(), edge_root)
    try:
        for _ in range(3):
            result = call_tool(run.base, "prag_tool")
            assert [r["i"] for r in tool_rows(result)] == list(range(CAP)), run.output()[-3000:]
            assert_tool_truncated(result, True)
    finally:
        run.stop()


def test_a_capped_tool_over_a_ducklake_cache_is_read_twice_and_refreshed(edge_root):
    """Closing the stream aborts a read inside a DuckLake snapshot: the cache must stay readable
    and refreshable afterwards."""
    edge_project(edge_root, "  c:\n    properties: {}\n", {
        "lake.yaml": ("url-path: /lake\nmethod: GET\ntemplate-source: lake.sql\nconnection: [c]\n"
                      "cache:\n  enabled: true\n  table: lake_cache\n  schedule: 1h\n"
                      "  template-file: lake_populate.sql\n"
                      f"mcp-tool:\n  name: lake_tool\n  description: cached\n  response:\n    max-rows: {CAP}\n"),
        "lake.sql": "SELECT * FROM {{{cache.catalog}}}.{{{cache.schema}}}.{{{cache.table}}} ORDER BY id\n",
        "lake_populate.sql": ("CREATE OR REPLACE TABLE {{{cache.catalog}}}.{{{cache.schema}}}.{{{cache.table}}} AS "
                              "SELECT i AS id, md5(i::VARCHAR) AS h FROM range(1000000) t(i)\n"),
    }, extra=("ducklake:\n  enabled: true\n  alias: cache\n  metadata-path: ./cache.ducklake\n"
              "  data-path: ./cache\n"))
    run = Run(flapi_binary(), edge_root)

    def refresh():
        # The startup populate (or the previous refresh) may still be running: 409 until it is done.
        deadline = time.time() + 60
        while True:
            r = requests.post(f"{run.base}/api/v1/_config/endpoints/-lake/cache/refresh",
                              headers=AUTH, timeout=120)
            if r.status_code != 409 or time.time() > deadline:
                break
            time.sleep(0.2)
        assert r.status_code == 200, f"refresh: {r.status_code} {r.text}\n{run.output()[-3000:]}"

    try:
        refresh()
        for round_ in range(2):
            for _ in range(2):
                result = call_tool(run.base, "lake_tool")
                assert [r["id"] for r in tool_rows(result)] == list(range(CAP)), run.output()[-3000:]
                assert_tool_truncated(result, True)
            r = requests.get(f"{run.base}/lake?limit=5", timeout=60)
            assert r.status_code == 200 and [x["id"] for x in r.json()["data"]] == list(range(5)), r.text
            if round_ == 0:
                refresh()
    finally:
        run.stop()


def test_capped_tools_on_a_serialised_sqlite_connection(edge_root):
    """A SQLite attachment serialises access to its connection (#116): a capped read holds that
    lock while its stream is open and must release it when the stream is closed early."""
    import concurrent.futures
    import sqlite3
    db_path = os.path.join(edge_root, "shop.db")
    with sqlite3.connect(db_path) as db:
        db.execute("CREATE TABLE items (id INTEGER PRIMARY KEY, name TEXT)")
        db.executemany("INSERT INTO items VALUES (?, ?)", ((i, f"item{i}") for i in range(200_000)))
    edge_project(edge_root,
                 "  shop:\n    init: |\n      INSTALL sqlite;\n      LOAD sqlite;\n"
                 f"      ATTACH IF NOT EXISTS '{db_path}' AS shop (TYPE sqlite);\n", {
                     "items.sql": "SELECT id, name FROM shop.items ORDER BY id\n",
                     "items.yaml": ("url-path: /items\nmethod: GET\n"
                                    + capped_tool_yaml("items_tool", "items.sql", connection="shop")),
                 })
    run = Run(flapi_binary(), edge_root)
    try:
        def one():
            result = call_tool(run.base, "items_tool")
            assert [r["id"] for r in tool_rows(result)] == list(range(CAP))
            assert_tool_truncated(result, True)
        for _ in range(3):
            one()
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            for f in [pool.submit(one) for _ in range(8)]:
                f.result(timeout=60)
        r = requests.get(f"{run.base}/items?limit=3", timeout=30)
        assert r.status_code == 200 and [x["id"] for x in r.json()["data"]] == [0, 1, 2], r.text
    finally:
        run.stop()


def test_tasks_cancel_while_a_capped_task_is_reading_then_the_next_call_works(edge_root):
    """The task's query is interrupted (#111) while its stream is being fetched - one row came
    early, the rest are a scan away - and the connection serves the next call."""
    from test_mcp_tasks import META_TASKS, _headers, _wait_status
    edge_project(edge_root, "  c:\n    properties: {}\n", {
        # Row 7 arrives at once; the next match is never found, so the fetch scans on.
        "slow.sql": "SELECT i FROM range(100000000000) t(i) WHERE i = 7 OR i = 99999999999\n",
        "slow.yaml": capped_tool_yaml("slow_capped", "slow.sql").replace(
            "mcp-tool:\n", "mcp-tool:\n  async: true\n"),
        "fast.sql": N_SQL,
        "fast.yaml": capped_tool_yaml("fast_capped", "fast.sql", extra=(
            "request:\n  - field-name: n\n    field-in: query\n    required: true\n"
            "    validators:\n      - type: int\n        min: 0\n        max: 100000000\n")),
    }, extra="duckdb:\n  threads: 2\n")
    run = Run(flapi_binary(), edge_root)
    try:
        r = requests.post(f"{run.base}/mcp/jsonrpc", headers=_headers("tools/call", "slow_capped"),
                          json={"jsonrpc": "2.0", "id": 1, "method": "tools/call",
                                "params": {"name": "slow_capped", "arguments": {}, "_meta": META_TASKS}},
                          timeout=30)
        result = r.json()["result"]
        assert result["resultType"] == "task", result
        task_id = result["task"]["taskId"]
        time.sleep(1.0)
        c = requests.post(f"{run.base}/mcp/jsonrpc", headers=_headers("tasks/cancel"),
                          json={"jsonrpc": "2.0", "id": 3, "method": "tasks/cancel",
                                "params": {"taskId": task_id, "_meta": META_TASKS}}, timeout=10)
        assert "error" not in c.json(), c.text
        assert _wait_status(run.base, task_id, "cancelled", tries=40) is not None, run.output()[-3000:]
        for n in (CAP + 1, 5):
            result = call_tool(run.base, "fast_capped", {"n": n})
            assert len(tool_rows(result)) == min(n, CAP)
            assert_tool_truncated(result, n > CAP)
    finally:
        run.stop()
