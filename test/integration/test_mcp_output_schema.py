"""outputSchema is learned from a tool's first successful result and then
advertised in tools/list (flAPI cannot know a parameterised query's columns
statically, so the schema is derived from real data)."""

import os
import socket
import subprocess
import tempfile
import time
from typing import Iterator

import pytest
import requests
from jsonschema import Draft202012Validator
from mcp import ClientSession

try:  # mcp 1.x
    from mcp.client.streamable_http import streamablehttp_client as _streamable_http_client
except ImportError:  # mcp 2.x renamed it
    from mcp.client.streamable_http import streamable_http_client as _streamable_http_client

# Tools whose rows hold NULLs or values of several JSON types: name -> SQL. `n` is the call's argument.
NULL_TOOLS = {
    "null_first": "SELECT * FROM (VALUES (1, NULL), (2, 'x')) t(id, v) ORDER BY id",
    "null_later": "SELECT * FROM (VALUES (1, 'x'), (2, NULL)) t(id, v) ORDER BY id",
    "null_always": "SELECT * FROM (VALUES (1, NULL), (2, NULL)) t(id, v) ORDER BY id",
    "null_list": "SELECT * FROM (VALUES (1, [1, NULL]), (2, NULL), (3, [])) t(id, v) ORDER BY id",
    "null_struct": "SELECT * FROM (VALUES (1, {'a': 1, 'b': NULL}), (2, NULL)) t(id, v) ORDER BY id",
    "null_by_call": "SELECT 1 AS id, CASE WHEN {{{ params.n }}} = 1 THEN 'x' END AS v",
    "empty_first": "SELECT * FROM (VALUES (1, 'x'), (2, NULL)) t(id, v) WHERE {{{ params.n }}} > 1 ORDER BY id",
}
# Columns whose JSON type depends on the value: JSON, VARIANT, and a DECIMAL too wide for an exact number.
# name -> (SQL of the value for n=1, for n=2).
BY_CALL = {
    "calls_json": ("'{\"a\": 1}'::JSON", "'[1]'::JSON"),
    "calls_variant": ("'x'::VARIANT", "1::VARIANT"),
    "calls_decimal": ("1.5::DECIMAL(38,2)", "999999999999999999999999999999999999.99::DECIMAL(38,2)"),
    "calls_narrow_decimal": ("1.5::DECIMAL(15,2)", "9999999999999.99::DECIMAL(15,2)"),
    "calls_integer_decimal": ("1::DECIMAL(18,0)", "999999999999999999::DECIMAL(18,0)"),
}
# `calls_shape` is SQL that returns another column type for other arguments.
MIXED_TOOLS = {
    "mixed_rows": "SELECT * FROM (VALUES (1, '{\"a\": 1}'::JSON), (2, '[1]'::JSON), (3, '7'::JSON), (4, NULL)) t(id, v) "
                  "ORDER BY id",
    **{name: f"SELECT v FROM (VALUES (1, {a}), (2, {b})) t(i, v) WHERE i = {{{{{{ params.n }}}}}}"
       for name, (a, b) in BY_CALL.items()},
    "calls_shape": "SELECT {{#params.text}}'x'{{/params.text}}{{^params.text}}1{{/params.text}} AS v",
}


def _repo_root() -> str:
    return os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))


def _flapi_binary() -> str:
    for bt in ("release", "debug"):
        p = os.path.join(_repo_root(), "build", bt, "flapi")
        if os.path.exists(p):
            return p
    pytest.skip("flapi binary not found")


def _free_port() -> int:
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


@pytest.fixture
def server() -> Iterator[str]:
    binary = _flapi_binary()
    port = _free_port()
    tmp = tempfile.mkdtemp(prefix="flapi_osch_")
    sqls = os.path.join(tmp, "sqls")
    os.makedirs(sqls)
    with open(os.path.join(tmp, "flapi.yaml"), "w") as f:
        f.write(f"""
project-name: mcp-outputschema-test
project-description: outputSchema E2E
http-port: {port}
template:
  path: ./sqls
connections:
  inmem:
    properties:
      database: ':memory:'
duckdb:
  access_mode: READ_WRITE
  threads: 1
mcp:
  enabled: true
""")
    with open(os.path.join(sqls, "c.sql"), "w") as f:
        f.write("SELECT 42 AS id, 'Alice' AS name, true AS active, 3.14 AS score\n")
    with open(os.path.join(sqls, "c.yaml"), "w") as f:
        f.write("template-source: c.sql\nconnection: [inmem]\nmcp-tool: {name: cust, description: c}\n")

    for name, sql in {**NULL_TOOLS, **MIXED_TOOLS}.items():
        with open(os.path.join(sqls, f"{name}.sql"), "w") as f:
            f.write(sql + "\n")
        with open(os.path.join(sqls, f"{name}.yaml"), "w") as f:
            f.write(f"template-source: {name}.sql\nconnection: [inmem]\nmcp-tool: {{name: {name}, description: t}}\n"
                    "request:\n  - field-name: n\n    field-in: query\n    required: false\n    default: \"1\"\n"
                    "    validators:\n      - type: int\n"
                    "  - field-name: text\n    field-in: query\n    required: false\n")

    log = open(os.path.join(tmp, "server.log"), "w")
    proc = subprocess.Popen([binary, "-c", os.path.join(tmp, "flapi.yaml"), "--no-telemetry"],
                            cwd=tmp, stdout=log, stderr=subprocess.STDOUT)
    base = f"http://127.0.0.1:{port}"
    try:
        deadline = time.time() + 30
        while time.time() < deadline:
            if proc.poll() is not None:
                raise RuntimeError("flapi exited early")
            try:
                if requests.get(f"{base}/mcp/health", timeout=1).status_code < 500:
                    break
            except requests.exceptions.RequestException:
                time.sleep(0.5)
        yield base
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
        log.close()


def _rpc(base, method, params):
    return requests.post(f"{base}/mcp/jsonrpc", headers={"Content-Type": "application/json"},
                         json={"jsonrpc": "2.0", "id": "x", "method": method, "params": params},
                         timeout=10).json()


def _tool(base, name):
    return next(t for t in _rpc(base, "tools/list", {})["result"]["tools"] if t["name"] == name)


def _columns(base, name):
    """The columns of the tool's advertised outputSchema, which must be a valid JSON Schema."""
    schema = _tool(base, name)["outputSchema"]
    Draft202012Validator.check_schema(schema)
    return schema["properties"]["rows"]["items"]["properties"]


async def _call(base, name, *calls):
    """Calls the tool with each `n` in one session of the official client, which checks every answer
    against the advertised outputSchema and raises when it does not fit. Returns the rows per call."""
    out = []
    async with _streamable_http_client(f"{base}/mcp") as streams:
        async with ClientSession(streams[0], streams[1]) as session:
            await session.initialize()
            for n in calls:
                result = await session.call_tool(name, {"n": n})
                assert not getattr(result, "is_error", getattr(result, "isError", None)), result
                structured = getattr(result, "structured_content", getattr(result, "structuredContent", None))
                out.append(structured["rows"])
    return out


@pytest.mark.standalone_server
class TestOutputSchema:
    def test_output_schema_learned_after_first_call(self, server):
        # Absent before any call.
        t = _tool(server, "cust")
        assert "outputSchema" not in t

        # Call the tool, then it appears with correct per-column types.
        _rpc(server, "tools/call", {"name": "cust", "arguments": {}})
        t = _tool(server, "cust")
        assert "outputSchema" in t
        cols = t["outputSchema"]["properties"]["rows"]["items"]["properties"]
        # JSON numbers are typed as "number" (not guessed "integer" from one row's
        # runtime value), so an integer-looking column and a fractional one agree.
        # Any column may be NULL in a later row, so each allows null.
        assert cols["id"] == {"type": ["number", "null"]}
        assert cols["name"] == {"type": ["string", "null"]}
        assert cols["active"] == {"type": ["boolean", "null"]}
        assert cols["score"] == {"type": ["number", "null"]}

    @pytest.mark.asyncio
    @pytest.mark.parametrize("name, schema, values", [
        ("null_first", {"type": ["string", "null"]}, [None, "x"]),
        ("null_later", {"type": ["string", "null"]}, ["x", None]),
        ("null_always", {}, [None, None]),
        ("null_list", {"type": ["array", "null"]}, [[1, None], None, []]),
        ("null_struct", {"type": ["object", "null"]}, [{"a": 1, "b": None}, None]),
        ("mixed_rows", {}, [{"a": 1}, [1], 7, None]),
    ])
    async def test_client_accepts_nulls_and_mixed_types(self, server, name, schema, values):
        for _ in range(2):  # the second session starts with the learned schema
            for rows in await _call(server, name, 1, 1):
                assert [r["v"] for r in rows] == values
            assert _columns(server, name) == {"id": {"type": ["number", "null"]}, "v": schema}

    @pytest.mark.asyncio
    async def test_a_column_null_in_one_call_only(self, server):
        assert await _call(server, "null_by_call", 2, 1, 2) == [
            [{"id": 1, "v": None}], [{"id": 1, "v": "x"}], [{"id": 1, "v": None}]]
        assert _columns(server, "null_by_call")["v"] == {"type": ["string", "null"]}
        assert await _call(server, "null_by_call", 1, 2) == [[{"id": 1, "v": "x"}], [{"id": 1, "v": None}]]

    @pytest.mark.asyncio
    async def test_a_first_call_without_rows_teaches_nothing(self, server):
        assert await _call(server, "empty_first", 1) == [[]]
        assert "outputSchema" not in _tool(server, "empty_first")
        assert [len(rows) for rows in await _call(server, "empty_first", 2, 1, 2)] == [2, 0, 2]
        assert _columns(server, "empty_first")["v"] == {"type": ["string", "null"]}

    @pytest.mark.asyncio
    @pytest.mark.parametrize("name, schema, values", [
        ("calls_json", {}, [{"a": 1}, [1]]),
        ("calls_variant", {}, ["x", 1]),
        ("calls_decimal", {"type": ["number", "string", "null"]}, [1.5, "999999999999999999999999999999999999.99"]),
        ("calls_narrow_decimal", {"type": ["number", "null"]}, [1.5, 9999999999999.99]),
        ("calls_integer_decimal", {"type": ["number", "null"]}, [1, 999999999999999999]),
    ])
    async def test_a_value_of_another_type_in_a_later_call(self, server, name, schema, values):
        """A client reads the schema once per session, so the first call must already allow both."""
        assert await _call(server, name, 1, 2) == [[{"v": v}] for v in values]
        assert _columns(server, name) == {"v": schema}

    def test_a_column_whose_type_the_arguments_change(self, server):
        """Nothing in the first result tells that the SQL can return another type: the schema grows."""
        _rpc(server, "tools/call", {"name": "calls_shape", "arguments": {}})
        assert _columns(server, "calls_shape") == {"v": {"type": ["number", "null"]}}
        _rpc(server, "tools/call", {"name": "calls_shape", "arguments": {"text": "1"}})
        assert _columns(server, "calls_shape") == {"v": {"type": ["number", "string", "null"]}}
