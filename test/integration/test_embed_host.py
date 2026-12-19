"""flAPI embedded in a host process, on the host's own DuckDB instance.

examples/embed_host is a real C++ program linking flapi-lib: it opens an
in-memory DuckDB, creates `host_orders` in it and hands the instance to
flapi::Embedder. These tests start it as a separate process and talk to it over
real HTTP - REST with requests, MCP with the official `mcp` SDK - so they prove
that flAPI serves the HOST's database, not one it opened itself.
"""

import os
import pathlib
import shutil
import signal
import subprocess
import time

import pytest
import requests
from mcp import ClientSession

try:  # mcp 1.x
    from mcp.client.streamable_http import streamablehttp_client as _streamable_http_client
except ImportError:  # mcp 2.x renamed it
    from mcp.client.streamable_http import streamable_http_client as _streamable_http_client

from conftest import find_free_port, get_flapi_binary

pytestmark = pytest.mark.standalone_server

REPO_ROOT = pathlib.Path(__file__).resolve().parents[2]
EXAMPLE_DIR = REPO_ROOT / "examples" / "embed_host"

HOST_ROWS = [
    {"order_id": 1, "customer": "alpha", "amount": 10.5},
    {"order_id": 2, "customer": "beta", "amount": 20.0},
    {"order_id": 3, "customer": "gamma", "amount": 30.25},
]


def embed_host_binary() -> pathlib.Path:
    """The embed_host built next to flapi; FLAPI_EMBED_HOST_BINARY overrides."""
    override = os.environ.get("FLAPI_EMBED_HOST_BINARY")
    path = pathlib.Path(override) if override else get_flapi_binary().parent / "examples" / "embed_host" / "embed_host"
    if not path.exists():
        # A missing binary is a broken build, not a reason to skip.
        pytest.fail(f"embed_host binary not found at {path}; build it with `make release`")
    return path


class EmbedHost:
    def __init__(self, workdir: pathlib.Path, port: int):
        self.workdir = workdir
        self.port = port
        self.base_url = f"http://127.0.0.1:{port}"
        self.log_path = workdir / "embed_host.log"
        self.process = None

    def start(self, config: str = "flapi.yaml", *extra_args: str):
        self._log = open(self.log_path, "w")
        self.process = subprocess.Popen(
            [str(embed_host_binary()), "--config", config, "--port", str(self.port), *extra_args],
            cwd=self.workdir,
            stdout=self._log,
            stderr=subprocess.STDOUT,
        )
        return self

    def log(self) -> str:
        return self.log_path.read_text(errors="replace")

    def wait_until_serving(self, timeout: float = 30.0, probe: str = "/health"):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                pytest.fail(f"embed_host exited with {self.process.returncode}:\n{self.log()}")
            try:
                if requests.get(f"{self.base_url}{probe}", timeout=2).status_code == 200:
                    return
            except requests.RequestException:
                pass
            time.sleep(0.2)
        pytest.fail(f"embed_host did not serve within {timeout}s:\n{self.log()}")

    def stop(self) -> int:
        if self.process.poll() is None:
            self.process.send_signal(signal.SIGTERM)
            try:
                self.process.wait(timeout=15)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        self._log.close()
        return self.process.returncode


@pytest.fixture
def workdir(tmp_path):
    """A copy of the example configuration, so nothing is written into the repo."""
    shutil.copy(EXAMPLE_DIR / "flapi.yaml", tmp_path / "flapi.yaml")
    shutil.copytree(EXAMPLE_DIR / "sqls", tmp_path / "sqls")
    return tmp_path


@pytest.fixture
def embed_host(workdir):
    host = EmbedHost(workdir, find_free_port()).start()
    host.wait_until_serving()
    yield host
    assert host.stop() == 0, f"embed_host did not shut down cleanly:\n{host.log()}"


def test_rest_endpoint_serves_the_host_table(embed_host):
    response = requests.get(f"{embed_host.base_url}/orders", timeout=10)
    assert response.status_code == 200, response.text
    body = response.json()
    rows = body["data"] if isinstance(body, dict) else body
    assert rows == HOST_ROWS


@pytest.mark.asyncio
async def test_mcp_tools_list_and_call_at_mcp(embed_host):
    async with _streamable_http_client(f"{embed_host.base_url}/mcp") as streams:
        async with ClientSession(streams[0], streams[1]) as session:
            await session.initialize()
            tools = await session.list_tools()
            assert "list_orders" in [tool.name for tool in tools.tools]

            result = await session.call_tool("list_orders", {})
            assert not getattr(result, "is_error", getattr(result, "isError", None)), result  # mcp 2.x / 1.x
            text = "".join(part.text for part in result.content if getattr(part, "text", None))
            for row in HOST_ROWS:
                assert row["customer"] in text


def test_duckdb_open_settings_are_not_applied(workdir):
    """The host opened the instance: flAPI says it ignores db_path and settings."""
    config = (workdir / "flapi.yaml").read_text()
    config = config.replace(
        "duckdb:\n  default-extensions: []\n",
        "duckdb:\n  default-extensions: []\n  db_path: ./flapi_own.db\n  threads: 1\n",
    )
    assert "db_path" in config
    (workdir / "flapi.yaml").write_text(config)

    host = EmbedHost(workdir, find_free_port()).start()
    try:
        host.wait_until_serving()
        response = requests.get(f"{host.base_url}/orders", timeout=10)
        assert response.status_code == 200, response.text
        assert response.json()["data"] == HOST_ROWS
    finally:
        assert host.stop() == 0, host.log()

    assert (
        "flAPI is embedded and uses the host's DuckDB instance: duckdb.db_path and the duckdb "
        "settings [threads] in the configuration are not applied"
    ) in host.log()
    assert not (workdir / "flapi_own.db").exists()


def test_a_configuration_error_stops_the_host(workdir):
    host = EmbedHost(workdir, find_free_port()).start(config="missing.yaml")
    host.process.wait(timeout=30)
    assert host.stop() == 1
    assert "embed_host: Error while loading configuration, Details:" in host.log()


def test_a_failing_connection_init_stops_the_host(workdir):
    config = (workdir / "flapi.yaml").read_text()
    config = config.replace("    properties: {}\n", "    properties: {}\n    init: SELECT * FROM no_such_table\n")
    assert "no_such_table" in config
    (workdir / "flapi.yaml").write_text(config)

    host = EmbedHost(workdir, find_free_port()).start()
    host.process.wait(timeout=30)
    assert host.stop() == 1
    assert "embed_host: Error creating database, Details: connection 'host' init:" in host.log()


def test_a_port_in_use_stops_the_host(workdir):
    import socket

    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as held:
        held.bind(("0.0.0.0", 0))
        held.listen(1)
        host = EmbedHost(workdir, held.getsockname()[1]).start()
        host.process.wait(timeout=30)
    assert host.stop() == 1
    assert "embed_host: the server could not start:" in host.log()


# --- lifecycle and ownership of the host's instance ------------------------------------------

SCRATCH_INIT = "    init: ATTACH ':memory:' AS flapi_scratch\n"


def attach_scratch_in_init(workdir, name="flapi.yaml"):
    """The connection init ATTACHes into the host's instance - what flAPI must undo."""
    config = (workdir / name).read_text()
    config = config.replace("    properties: {}\n", "    properties: {}\n" + SCRATCH_INIT)
    assert SCRATCH_INIT in config
    (workdir / name).write_text(config)


def run_until_serving_then_stop(host):
    host.wait_until_serving()
    response = requests.get(f"{host.base_url}/orders", timeout=10)
    assert response.status_code == 200, response.text + host.log()
    assert response.json()["data"] == HOST_ROWS
    assert host.stop() == 0, host.log()
    return host.log()


def test_a_failed_construction_leaves_nothing_in_the_host_database(workdir):
    # The first configuration gets past the database setup (its init ATTACHes
    # flapi_scratch into the host's instance) and then fails building the server:
    # two endpoints name one Secrets Manager secret but disagree on its region.
    attach_scratch_in_init(workdir)
    bad = (workdir / "flapi.yaml").read_text().replace("path: './sqls'", "path: './sqls_bad'")
    (workdir / "bad.yaml").write_text(bad)
    shutil.copytree(workdir / "sqls", workdir / "sqls_bad")
    for name, region in (("one", "eu-central-1"), ("two", "us-east-1")):
        (workdir / "sqls_bad" / f"{name}.yaml").write_text(
            f"url-path: /{name}\nmethod: GET\ntemplate-source: orders.sql\nconnection: [host]\n"
            "auth:\n  enabled: true\n  type: basic\n  from-aws-secretmanager:\n"
            f"    secret-name: shared/users\n    region: {region}\n")

    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--try-config", "bad.yaml")
    log = run_until_serving_then_stop(host)

    assert ("embed_host: first attempt failed: Error while setting up the server, Details: "
            "auth.from-aws-secretmanager: ") in log, log
    assert "both name secret 'shared/users' but differ in region" in log, log
    # Rolled back: the host's instance is as it was, so the second Embedder's
    # init can ATTACH flapi_scratch again ...
    assert "embed_host: host databases after the first attempt: memory\n" in log, log
    # ... and a normal shutdown DETACHes it too.
    assert "embed_host: host databases after flAPI: memory\n" in log, log


HARDENING = "duckdb-hardening:\n  external-access: restricted\n"


def test_hardening_does_not_lock_the_host_database_unless_the_host_opts_in(workdir):
    (workdir / "flapi.yaml").write_text((workdir / "flapi.yaml").read_text() + HARDENING)
    host = EmbedHost(workdir, find_free_port()).start()
    log = run_until_serving_then_stop(host)

    assert "embed_host: host lock_configuration=false" in log, log
    assert (
        "flAPI is embedded: duckdb-hardening resolves to restricted (duckdb-hardening.external-access: "
        "restricted), but flAPI does not lock the host's DuckDB instance (SET GLOBAL enable_external_access, "
        "allowed_directories, lock_configuration); the host does that, or opts in with "
        "Embedder::Options::harden_host_database. Template statements are still checked."
    ) in log, log


def test_hardening_locks_the_host_database_when_the_host_opts_in(workdir):
    (workdir / "flapi.yaml").write_text((workdir / "flapi.yaml").read_text() + HARDENING)
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--harden-host-database")
    log = run_until_serving_then_stop(host)

    assert "embed_host: host lock_configuration=true" in log, log
    assert "flAPI does not lock the host's DuckDB instance" not in log, log


def test_one_embedder_at_a_time_and_serve_runs_once(workdir):
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--lifecycle-checks")
    log = run_until_serving_then_stop(host)

    assert ("embed_host: second Embedder: only one flapi::Embedder can exist in a process at a time; "
            "destroy the first one before creating another") in log, log
    assert ("embed_host: second serve(): flapi::Embedder::serve() was already called; "
            "an Embedder serves once") in log, log
    # The refused second Embedder did not touch the live one's state, and once
    # the first is gone a new one can be built on the same instance.
    assert "embed_host: a new Embedder after the first: constructed" in log, log


def test_destroying_the_embedder_while_it_serves_waits_for_serve(workdir):
    attach_scratch_in_init(workdir)
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--destroy-while-serving")
    log = run_until_serving_then_stop(host)

    assert "embed_host: Embedder destroyed while serving" in log, log
    assert "embed_host: host databases after flAPI: memory\n" in log, log


EXTENSION_ENDPOINT = (
    "url-path: /packed\nmethod: GET\ntemplate-source: orders.sql\nconnection: [host]\n"
    "x-erpl-pack: demo\n"
)


def test_a_registered_endpoint_extension_key_loads(workdir):
    (workdir / "sqls" / "packed.yaml").write_text(EXTENSION_ENDPOINT)
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--extension-key", "x-erpl-pack")
    host.wait_until_serving()
    try:
        response = requests.get(f"{host.base_url}/packed", timeout=10)
        assert response.status_code == 200, response.text + host.log()
        assert response.json()["data"] == HOST_ROWS
    finally:
        assert host.stop() == 0, host.log()


def test_a_host_route_is_served_next_to_the_endpoints(embed_host):
    ping = requests.get(f"{embed_host.base_url}/host/ping", timeout=10)
    assert ping.status_code == 200, ping.text
    assert ping.text == "pong"
    # flAPI's own endpoints and its catch-all still answer.
    assert requests.get(f"{embed_host.base_url}/orders", timeout=10).json()["data"] == HOST_ROWS
    assert requests.get(f"{embed_host.base_url}/no/such/endpoint", timeout=10).status_code == 404


async def _list_tools(url):
    async with _streamable_http_client(url) as streams:
        async with ClientSession(streams[0], streams[1]) as session:
            await session.initialize()
            return [tool.name for tool in (await session.list_tools()).tools]


@pytest.mark.asyncio
async def test_mcp_jsonrpc_stays_an_alias_of_mcp(embed_host):
    assert "list_orders" in await _list_tools(f"{embed_host.base_url}/mcp/jsonrpc")


def _set_mcp_path(workdir, path):
    config = (workdir / "flapi.yaml").read_text()
    config = config.replace("mcp:\n  enabled: true\n", f"mcp:\n  enabled: true\n  path: {path}\n")
    assert f"path: {path}" in config
    (workdir / "flapi.yaml").write_text(config)


@pytest.mark.asyncio
async def test_the_mcp_path_is_configurable(workdir):
    _set_mcp_path(workdir, "/agents/mcp")
    host = EmbedHost(workdir, find_free_port()).start()
    try:
        host.wait_until_serving()
        assert "list_orders" in await _list_tools(f"{host.base_url}/agents/mcp")
        assert "list_orders" in await _list_tools(f"{host.base_url}/mcp/jsonrpc")
        # Moved, so /mcp is no longer MCP: the catch-all answers there.
        moved = requests.post(f"{host.base_url}/mcp", json={"jsonrpc": "2.0", "id": 1, "method": "ping"}, timeout=10)
        assert moved.status_code == 404
    finally:
        assert host.stop() == 0, host.log()


def test_an_empty_endpoint_extension_key_is_refused(workdir):
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--extension-key", "")
    host.process.wait(timeout=30)
    assert host.stop() == 1
    assert "embed_host: registerEndpointExtensionKey: an extension key must be a non-empty string" in host.log()


def test_strict_endpoint_keys_still_refuse_a_misspelled_extension_key(workdir):
    config = (workdir / "flapi.yaml").read_text().replace(
        "  path: './sqls'\n", "  path: './sqls'\n  strict-endpoint-keys: true\n")
    (workdir / "flapi.yaml").write_text(config)
    (workdir / "sqls" / "packed.yaml").write_text(EXTENSION_ENDPOINT.replace("x-erpl-pack", "x-erpl-pak"))
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--extension-key", "x-erpl-pack")
    host.process.wait(timeout=30)
    assert host.stop() == 1, host.log()
    assert "x-erpl-pak" in host.log()


def test_an_invalid_mcp_path_stops_the_host(workdir):
    _set_mcp_path(workdir, "agents")
    host = EmbedHost(workdir, find_free_port()).start()
    host.process.wait(timeout=30)
    assert host.stop() == 1
    assert (
        "mcp.path must be a URL path such as /mcp: '/' followed by letters, digits, '-', '_', '.' "
        "or '/', got 'agents'"
    ) in host.log()


def test_a_throwing_register_routes_leaves_nothing_in_the_host_database(workdir):
    attach_scratch_in_init(workdir)
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--try-throwing-routes")
    log = run_until_serving_then_stop(host)

    assert ("embed_host: first attempt failed: Error while setting up the server, Details: "
            "the host's routes failed on purpose") in log, log
    assert "embed_host: host databases after the first attempt: memory\n" in log, log
    assert "embed_host: host databases after flAPI: memory\n" in log, log


def test_the_protected_resource_metadata_names_the_configured_mcp_path(workdir):
    # RFC 9728: the `resource` an OAuth client checks against the URL it connected to.
    config = (workdir / "flapi.yaml").read_text().replace(
        "mcp:\n  enabled: true\n",
        "mcp:\n  enabled: true\n  path: /agents/mcp\n  auth:\n    enabled: true\n    type: oidc\n"
        "    oidc:\n      provider-type: generic\n      issuer-url: 'http://127.0.0.1:9/realms/test'\n"
        "      client-id: flapi\n")
    assert "type: oidc" in config
    (workdir / "flapi.yaml").write_text(config)
    host = EmbedHost(workdir, find_free_port()).start()
    try:
        host.wait_until_serving()
        r = requests.get(f"{host.base_url}/.well-known/oauth-protected-resource", timeout=10)
        assert r.status_code == 200, r.text + host.log()
        assert r.json()["resource"] == f"http://127.0.0.1:{host.port}/agents/mcp"
    finally:
        assert host.stop() == 0, host.log()


BIG_TOOL_ENDPOINT = """\
mcp-tool:
  name: big_host_tool
  description: Ten million rows next to the host's table
  response:
    max-rows: 100
template-source: big_host.sql
connection:
  - host
"""
BIG_HOST_SQL = (
    "SELECT r.i AS id, md5(r.i::VARCHAR) AS h, o.customer\n"
    "FROM range(10000000) r(i) JOIN host_orders o ON r.i % 3 = o.order_id - 1\n"
)


def _peak_rss_kb(pid):
    with open(f"/proc/{pid}/status") as f:
        return next(int(line.split()[1]) for line in f if line.startswith("VmHWM:"))


def _jsonrpc_tool_call(base_url, name):
    r = requests.post(f"{base_url}/mcp/jsonrpc", json={
        "jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": name, "arguments": {}}}, timeout=180)
    assert r.status_code == 200, r.text
    return r.json()["result"]


@pytest.mark.skipif(not os.path.exists("/proc/self/status"), reason="needs /proc")
def test_an_embedded_tool_cap_stops_the_query(workdir):
    """B3 through the Embedder: max-rows caps the read on the host's instance, not the response."""
    (workdir / "sqls" / "big_host.yaml").write_text(BIG_TOOL_ENDPOINT)
    (workdir / "sqls" / "big_host.sql").write_text(BIG_HOST_SQL)
    host = EmbedHost(workdir, find_free_port()).start()
    try:
        host.wait_until_serving()
        _jsonrpc_tool_call(host.base_url, "list_orders")   # warm up
        before = _peak_rss_kb(host.process.pid)
        start = time.monotonic()
        result = _jsonrpc_tool_call(host.base_url, "big_host_tool")
        seconds = time.monotonic() - start
        grown = _peak_rss_kb(host.process.pid) - before
        print(f"\n[row-cap] embedded MCP tools/call: {seconds * 1000:.0f} ms, peak RSS grew {grown / 1024:.1f} MB")

        assert not result.get("isError"), result
        assert len(result["structuredContent"]["rows"]) == 100
        assert result["structuredContent"]["truncated"] is True
        assert result["content"][0]["_meta"] == {"truncated": True, "max_rows": 100}
        # Debug DuckDB is many times slower; the memory bound below is the one that holds anywhere.
        limit = 1.0 if "/release/" in str(embed_host_binary()) else 10.0
        assert seconds < limit, f"{seconds:.2f} s"
        assert grown < 150 * 1024, f"peak RSS grew {grown / 1024:.0f} MB"
        # The host's instance still answers after the stream was closed mid-query.
        assert requests.get(f"{host.base_url}/orders", timeout=10).json()["data"] == HOST_ROWS
    finally:
        assert host.stop() == 0, host.log()


# ---------------------------------------------------------------------------
# Options::authorize_mcp_call: the host decides whether an MCP call that runs
# something (tools/call, resources/read, prompts/get) may go ahead.

RESOURCE_ENDPOINT = (
    "mcp-resource:\n"
    "  name: orders_resource\n"
    "  description: The host's orders as a resource\n"
    "  mime-type: application/json\n"
    "template-source: orders.sql\n"
    "connection:\n"
    "  - host\n"
)

PROMPT_ENDPOINT = (
    "mcp-prompt:\n"
    "  name: orders_prompt\n"
    "  description: A prompt about the host's orders\n"
    "  template: |\n"
    "    Summarise the orders.\n"
)


def _jsonrpc(base_url, method, params):
    r = requests.post(f"{base_url}/mcp/jsonrpc", json={
        "jsonrpc": "2.0", "id": 7, "method": method, "params": params}, timeout=30)
    return r.status_code, r.json()


def _start_refusing_host(workdir, *flags):
    (workdir / "sqls" / "orders_resource.yaml").write_text(RESOURCE_ENDPOINT)
    (workdir / "sqls" / "orders_prompt.yaml").write_text(PROMPT_ENDPOINT)
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", *flags)
    host.wait_until_serving()
    return host


@pytest.mark.asyncio
async def test_the_host_refuses_a_tool_call_with_its_own_error(workdir):
    """The official MCP client sees the host's JSON-RPC error: its code, message and data."""
    try:  # mcp < 2 calls it McpError, with the error in .error; 2.x MCPError carries code/message/data itself
        from mcp.shared.exceptions import McpError
    except ImportError:
        from mcp.shared.exceptions import MCPError as McpError

    host = _start_refusing_host(workdir, "--refuse-mcp-calls")
    try:
        async with _streamable_http_client(f"{host.base_url}/mcp") as streams:
            async with ClientSession(streams[0], streams[1]) as session:
                await session.initialize()
                # Listing is not a call: the host is not asked.
                assert "list_orders" in [t.name for t in (await session.list_tools()).tools]
                with pytest.raises(McpError) as refused:
                    await session.call_tool("list_orders", {})
        error = getattr(refused.value, "error", refused.value)
        assert error.code == -32000
        assert error.message == "HOST-001 refused: tools/call list_orders"
        assert error.data == {"code": "refused", "method": "tools/call", "name": "list_orders"}
        assert "embed_host: asked about tools/call list_orders" in host.log()
    finally:
        assert host.stop() == 0, host.log()


def test_the_host_is_asked_before_a_resource_read_and_a_prompt_get(workdir):
    host = _start_refusing_host(workdir, "--refuse-mcp-calls")
    try:
        for method, params, name in (
            ("resources/read", {"uri": "flapi://orders_resource"}, "flapi://orders_resource"),
            ("prompts/get", {"name": "orders_prompt", "arguments": {}}, "orders_prompt"),
        ):
            status, body = _jsonrpc(host.base_url, method, params)
            assert status == 200, body
            assert "result" not in body, body
            assert body["error"]["code"] == -32000, body
            assert body["error"]["message"] == f"HOST-001 refused: {method} {name}"
            assert body["error"]["data"] == {"code": "refused", "method": method, "name": name}
    finally:
        assert host.stop() == 0, host.log()


def test_an_allowing_host_lets_every_call_run(workdir):
    host = _start_refusing_host(workdir, "--allow-mcp-calls")
    try:
        status, body = _jsonrpc(host.base_url, "tools/call", {"name": "list_orders", "arguments": {}})
        assert status == 200 and not body["result"].get("isError"), body
        assert body["result"]["structuredContent"]["rows"] == HOST_ROWS
        status, body = _jsonrpc(host.base_url, "resources/read", {"uri": "flapi://orders_resource"})
        assert status == 200 and "result" in body, body
        assert "alpha" in body["result"]["contents"][0]["text"]
        status, body = _jsonrpc(host.base_url, "prompts/get", {"name": "orders_prompt", "arguments": {}})
        assert status == 200 and "result" in body, body
        assert "asked about tools/call list_orders" in host.log()
        assert "asked about resources/read flapi://orders_resource" in host.log()
        assert "asked about prompts/get orders_prompt" in host.log()
    finally:
        assert host.stop() == 0, host.log()


def test_a_throwing_authorizer_refuses_the_call(workdir):
    """Fail closed: an exception in the host's authorizer never lets the call through."""
    host = _start_refusing_host(workdir, "--throwing-mcp-authorizer")
    try:
        status, body = _jsonrpc(host.base_url, "tools/call", {"name": "list_orders", "arguments": {}})
        assert status == 200, body
        assert "result" not in body, body
        assert body["error"]["code"] == -32603, body
        # Neither the name nor the exception text is sent back: the name is the client's own input.
        assert body["error"]["message"] == "Internal error: the host could not authorize tools/call"
        # The exception text is the host's business: logged, not sent to the client.
        assert "authorizer failed on purpose" not in str(body)
        assert "authorizer failed on purpose" in host.log()
    finally:
        assert host.stop() == 0, host.log()


def test_a_call_without_a_name_is_still_put_to_the_host(workdir):
    """The host sees malformed calls too (an empty name), so it can refuse them before flAPI parses them."""
    host = _start_refusing_host(workdir, "--refuse-mcp-calls")
    try:
        status, body = _jsonrpc(host.base_url, "tools/call", {"arguments": {}})
        assert body["error"]["message"] == "HOST-001 refused: tools/call ", body
        status, body = _jsonrpc(host.base_url, "tools/call", {"name": 42, "arguments": {}})
        assert body["error"]["message"] == "HOST-001 refused: tools/call ", body
    finally:
        assert host.stop() == 0, host.log()


# ---------------------------------------------------------------------------
# Options::mcp_only: a host that authorizes every MCP call must not have queries
# reachable over REST, where authorize_mcp_call is not asked.

def test_mcp_only_refuses_a_configuration_with_a_rest_endpoint(workdir):
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--mcp-only")
    try:
        assert host.process.wait(timeout=30) == 1, host.log()
    finally:
        host.stop()
    log = host.log()
    assert "REST endpoint /orders" in log, log
    assert "orders.yaml" in log, log
    assert "serves MCP only" in log, log


@pytest.mark.asyncio
async def test_mcp_only_serves_mcp_only_tools(workdir):
    orders = workdir / "sqls" / "orders.yaml"
    orders.write_text("\n".join(l for l in orders.read_text().splitlines()
                                if not l.startswith(("url-path:", "method:"))) + "\n")
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--mcp-only")
    try:
        host.wait_until_serving()
        assert "list_orders" in await _list_tools(f"{host.base_url}/mcp")
        assert requests.get(f"{host.base_url}/orders", timeout=10).status_code == 404
    finally:
        assert host.stop() == 0, host.log()


# ---------------------------------------------------------------------------
# Review round on #294 (closes #297): every MCP method but the non-executing ones
# is put to the host; the host learns who calls, with what, and which endpoint;
# the Embedder can keep tasks and cloud credentials out of the host's database
# and leave out flAPI's own service routes.

LISTING = [("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                           "clientInfo": {"name": "t", "version": "0"}}),
           ("ping", {}), ("tools/list", {}), ("resources/list", {}),
           ("resources/templates/list", {}), ("prompts/list", {})]

ASKED = [("logging/setLevel", {"level": "debug"}, "debug"),
         ("completion/complete", {"ref": {"type": "ref/prompt", "name": "orders_prompt"},
                                  "argument": {"name": "x", "value": "y"}}, "orders_prompt"),
         ("completion/complete", {"ref": "list_orders", "argument": "limit"}, "list_orders"),
         ("tasks/get", {"taskId": "t-1"}, "t-1"),
         ("tasks/cancel", {"taskId": "t-1"}, "t-1"),
         ("no/such/method", {}, "")]


def test_every_method_that_is_not_a_listing_is_put_to_the_host(workdir):
    """#297: logging/setLevel changed the process-wide log level for any client; completion and
    tasks were not asked about either. Now only a fixed set of non-executing methods skip the host."""
    host = _start_refusing_host(workdir, "--refuse-mcp-calls")
    try:
        for method, params, name in ASKED:
            status, body = _jsonrpc(host.base_url, method, params)
            assert status == 200, body
            assert body.get("error", {}).get("message") == f"HOST-001 refused: {method} {name}", (method, body)
        for method, params in LISTING:
            status, body = _jsonrpc(host.base_url, method, params)
            assert status == 200 and "result" in body, (method, body)
            assert f"asked about {method} " not in host.log(), method
        assert "Setting log level" not in host.log()
    finally:
        assert host.stop() == 0, host.log()


def test_the_host_learns_the_principal_arguments_and_endpoint(workdir):
    host = _start_refusing_host(workdir, "--allow-mcp-calls")
    try:
        _jsonrpc(host.base_url, "tools/call", {"name": "list_orders", "arguments": {"limit": 2}})
        _jsonrpc(host.base_url, "tools/call", {"name": "no_such_tool", "arguments": {}})
        _jsonrpc(host.base_url, "resources/read", {"uri": "flapi://orders_resource"})
        _jsonrpc(host.base_url, "prompts/get", {"name": "orders_prompt", "arguments": {}})
        log = host.log()
        assert 'asked about tools/call list_orders principal=- endpoint=list_orders@orders.yaml arguments={"limit":2}' in log, log
        assert "asked about tools/call no_such_tool principal=- endpoint=- arguments={}" in log, log
        assert "asked about resources/read flapi://orders_resource principal=- endpoint=orders_resource@orders_resource.yaml arguments=-" in log, log
        assert "asked about prompts/get orders_prompt principal=- endpoint=orders_prompt@orders_prompt.yaml arguments={}" in log, log
    finally:
        assert host.stop() == 0, host.log()


JWT_SECRET = "embed-host-test-secret"
JWT_ISSUER = "embed-host-test"


def _jwt(sub, roles):
    import base64, hashlib, hmac, json
    b64 = lambda d: base64.urlsafe_b64encode(d).rstrip(b"=").decode()
    now = int(time.time())
    head = b64(json.dumps({"alg": "HS256", "typ": "JWT"}).encode())
    body = b64(json.dumps({"iss": JWT_ISSUER, "sub": sub, "roles": roles, "iat": now, "exp": now + 600}).encode())
    sig = b64(hmac.new(JWT_SECRET.encode(), f"{head}.{body}".encode(), hashlib.sha256).digest())
    return f"{head}.{body}.{sig}"


def test_the_host_learns_the_authenticated_principal(workdir):
    config = (workdir / "flapi.yaml").read_text().replace(
        "mcp:\n  enabled: true\n",
        f"mcp:\n  enabled: true\n  auth:\n    enabled: true\n    type: bearer\n"
        f"    jwt-secret: {JWT_SECRET}\n    jwt-issuer: {JWT_ISSUER}\n")
    (workdir / "flapi.yaml").write_text(config)
    host = _start_refusing_host(workdir, "--allow-mcp-calls")
    try:
        r = requests.post(f"{host.base_url}/mcp/jsonrpc", timeout=30,
                          headers={"Authorization": f"Bearer {_jwt('alice', ['analyst'])}"},
                          json={"jsonrpc": "2.0", "id": 1, "method": "tools/call",
                                "params": {"name": "list_orders", "arguments": {}}})
        # The host allows; flAPI's own per-tool role check (no allowed-roles) then refuses.
        assert r.status_code == 403 and "allowed-roles" in r.text, r.text
        assert "asked about tools/call list_orders principal=alice[analyst] endpoint=list_orders@orders.yaml" in host.log()
    finally:
        assert host.stop() == 0, host.log()


def test_client_strings_in_errors_are_json_escaped(workdir):
    host = _start_refusing_host(workdir, "--allow-mcp-calls")
    try:
        nasty = 'x"y\\z\n\u0001'
        status, body = _jsonrpc(host.base_url, "logging/setLevel", {"level": nasty})
        assert body["error"]["message"] == f"Invalid log level: {nasty}", body
        status, body = _jsonrpc(host.base_url, "completion/complete", {"ref": nasty, "argument": "a"})
        assert nasty in body["error"]["message"], body
        status, body = _jsonrpc(host.base_url, nasty, {})
        assert body["error"]["code"] == -32601 and nasty in body["error"]["message"], body
    finally:
        assert host.stop() == 0, host.log()


def test_the_throwing_authorizer_text_is_valid_json_for_any_method(workdir):
    host = _start_refusing_host(workdir, "--throwing-mcp-authorizer")
    try:
        status, body = _jsonrpc(host.base_url, 'odd"method\n', {})
        assert body["error"]["code"] == -32603, body
        assert body["error"]["message"] == 'Internal error: the host could not authorize odd"method\n', body
    finally:
        assert host.stop() == 0, host.log()


def _host_report(host, what):
    """The line embed_host prints at exit: `embed_host: host <what> after flAPI: ...`."""
    for line in host.log().splitlines():
        if line.startswith(f"embed_host: host {what} after flAPI: "):
            return line.split(": ", 2)[2]
    raise AssertionError(host.log())


def test_tasks_persistence_off_leaves_no_table_in_the_host_database(workdir):
    host = _start_refusing_host(workdir, "--allow-mcp-calls")
    assert host.stop() == 0, host.log()
    assert "flapi_mcp_tasks" in _host_report(host, "tables"), "by default the task store is a table"
    host = _start_refusing_host(workdir, "--allow-mcp-calls", "--no-task-persistence")
    assert host.stop() == 0, host.log()
    assert "flapi_mcp_tasks" not in _host_report(host, "tables")


AWS = {"AWS_ACCESS_KEY_ID": "AKIAEMBEDHOSTTEST", "AWS_SECRET_ACCESS_KEY": "not-a-real-secret",
       "AWS_REGION": "eu-central-1"}


def test_cloud_credentials_off_creates_no_secret_from_the_environment(workdir, monkeypatch):
    for k, v in AWS.items():
        monkeypatch.setenv(k, v)
    host = _start_refusing_host(workdir, "--allow-mcp-calls")
    assert host.stop() == 0, host.log()
    assert "zz_flapi_s3" in _host_report(host, "secrets"), "by default flAPI turns them into a secret"
    host = _start_refusing_host(workdir, "--allow-mcp-calls", "--no-cloud-credentials")
    assert host.stop() == 0, host.log()
    # Only flAPI's own: DuckDB may load the user's persistent secrets (~/.duckdb/stored_secrets).
    assert "zz_flapi" not in _host_report(host, "secrets")
    assert "AKIAEMBEDHOSTTEST" not in host.log()


def test_service_routes_off_leaves_only_mcp_and_the_host_routes(workdir):
    (workdir / "sqls" / "orders_resource.yaml").write_text(RESOURCE_ENDPOINT)
    orders = workdir / "sqls" / "orders.yaml"
    orders.write_text("\n".join(l for l in orders.read_text().splitlines()
                                if not l.startswith(("url-path:", "method:"))) + "\n")
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--no-service-routes")
    try:
        host.wait_until_serving(probe="/host/ping")
        for path in ("/", "/health", "/health/live", "/doc", "/doc.yaml", "/doc/assets/swagger-ui.css",
                     "/config", "/mcp/health"):
            assert requests.get(f"{host.base_url}{path}", timeout=10).status_code == 404, path
        status, body = _jsonrpc(host.base_url, "tools/list", {})
        assert "list_orders" in str(body), body
    finally:
        assert host.stop() == 0, host.log()


NOT_AN_OBJECT = ('[{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"list_orders","arguments":{}}}]',
                 "[]", "[1]", '"x"', "42", "null", "true")


@pytest.mark.parametrize("path", ["/mcp", "/mcp/jsonrpc"])
def test_a_body_that_is_not_a_json_object_is_an_invalid_request(workdir, path):
    """A JSON-RPC batch (an array) or any other non-object body crashed the process (SIGSEGV) before it
    reached a handler. It is answered with -32600 Invalid Request, runs nothing and asks nothing."""
    host = _start_refusing_host(workdir, "--refuse-mcp-calls")
    try:
        for body in NOT_AN_OBJECT:
            r = requests.post(f"{host.base_url}{path}", data=body, timeout=10,
                              headers={"Content-Type": "application/json",
                                       "Accept": "application/json, text/event-stream"})
            assert r.status_code == 400, (body, r.status_code, r.text)
            answer = r.json()
            assert answer["error"]["code"] == -32600, (body, answer)
            assert answer["id"] is None, (body, answer)
            assert host.process.poll() is None, (body, host.log())
        assert "asked about" not in host.log()
        assert requests.get(f"{host.base_url}/host/ping", timeout=10).text == "pong"
    finally:
        assert host.stop() == 0, host.log()


# ---------------------------------------------------------------------------
# Embedder::reloadEndpoints(): the host changes the endpoint directory (installs
# or removes a tool pack) and switches the RUNNING server to it. embed_host
# --reload-route calls it from POST /host/reload and answers its result.

def _tool_yaml(name, url_path=None, template="orders.sql"):
    head = f"url-path: {url_path}\nmethod: GET\n" if url_path else ""
    return (f"{head}mcp-tool:\n  name: {name}\n  description: Tool {name} over the host's orders\n"
            f"template-source: {template}\nconnection:\n  - host\n")


def _reload(host):
    r = requests.post(f"{host.base_url}/host/reload", timeout=60)
    assert r.status_code in (200, 409, 422), r.text
    return r.status_code, r.json()


def _mcp_only(workdir):
    orders = workdir / "sqls" / "orders.yaml"
    orders.write_text("\n".join(l for l in orders.read_text().splitlines()
                                if not l.startswith(("url-path:", "method:"))) + "\n")


def _tool_names(base_url):
    status, body = _jsonrpc(base_url, "tools/list", {})
    assert status == 200 and "result" in body, body
    return {t["name"] for t in body["result"]["tools"]}


def _sdk_is_error(result):
    """CallToolResult's error flag: `is_error` in mcp 2.x, `isError` in 1.x."""
    return getattr(result, "is_error", getattr(result, "isError", None))


@pytest.mark.asyncio
async def test_a_reload_adds_and_removes_a_tool_in_an_open_mcp_session(workdir):
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--reload-route")
    try:
        host.wait_until_serving()
        async with _streamable_http_client(f"{host.base_url}/mcp") as streams:
            async with ClientSession(streams[0], streams[1]) as session:
                await session.initialize()
                assert [t.name for t in (await session.list_tools()).tools] == ["list_orders"]

                (workdir / "sqls" / "pack_tool.yaml").write_text(_tool_yaml("pack_tool"))
                status, body = _reload(host)
                assert status == 200 and body["ok"], body
                assert body["added"] == ["pack_tool"] and body["removed"] == [], body
                assert body["endpoint_count"] == 2, body

                # The same session: not dropped, and it sees the new set.
                assert sorted(t.name for t in (await session.list_tools()).tools) == ["list_orders", "pack_tool"]
                added = await session.call_tool("pack_tool", {})
                assert not _sdk_is_error(added), added
                assert getattr(added, "structured_content", getattr(added, "structuredContent", None))["rows"] == HOST_ROWS, added

                (workdir / "sqls" / "pack_tool.yaml").unlink()
                status, body = _reload(host)
                assert status == 200 and body["removed"] == ["pack_tool"], body
                assert [t.name for t in (await session.list_tools()).tools] == ["list_orders"]
                try:
                    gone = await session.call_tool("pack_tool", {})
                    assert _sdk_is_error(gone), gone
                except Exception as e:  # McpError / MCPError, by SDK version
                    assert "pack_tool" in str(e), e
                still = await session.call_tool("list_orders", {})
                assert not _sdk_is_error(still), still
        # REST follows the same set.
        assert requests.get(f"{host.base_url}/orders", timeout=10).status_code == 200
    finally:
        assert host.stop() == 0, host.log()


def test_an_invalid_set_is_refused_with_every_problem_and_nothing_changes(workdir):
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--reload-route")
    try:
        host.wait_until_serving()
        sqls = workdir / "sqls"
        (sqls / "a_good.yaml").write_text(_tool_yaml("good_tool"))
        (sqls / "b_broken.yaml").write_text("mcp-tool:\n  name: [unclosed\n")
        (sqls / "c_no_template.yaml").write_text(_tool_yaml("no_template", template="missing.sql"))
        status, body = _reload(host)
        # 422, not 409: the files are wrong, and reloading again changes nothing.
        assert status == 422 and body["ok"] is False and body["outcome"] == "invalid", body
        files = sorted(e["file"] for e in body["errors"])
        assert files == ["b_broken.yaml", "c_no_template.yaml"], body
        assert any("missing.sql" in e["message"] for e in body["errors"]), body
        assert body["endpoint_count"] == 1, body
        # Nothing changed: not even the good file is served.
        assert _tool_names(host.base_url) == {"list_orders"}
        assert requests.get(f"{host.base_url}/orders", timeout=10).json()["data"] == HOST_ROWS
        # Every problem is in the log, not just the first one.
        log = host.log()
        assert "reload refused" in log
        assert "b_broken.yaml" in log and "c_no_template.yaml: " in log, log
    finally:
        assert host.stop() == 0, host.log()


def test_two_files_with_one_tool_name_are_refused(workdir):
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--reload-route")
    try:
        host.wait_until_serving()
        (workdir / "sqls" / "pack_a.yaml").write_text(_tool_yaml("shared_tool"))
        (workdir / "sqls" / "pack_b.yaml").write_text(_tool_yaml("shared_tool"))
        (workdir / "sqls" / "zz_orders_again.yaml").write_text(_tool_yaml("list_orders"))
        status, body = _reload(host)
        assert status == 422, body
        messages = {e["file"]: e["message"] for e in body["errors"]}
        assert set(messages) == {"pack_b.yaml", "zz_orders_again.yaml"}, body
        assert "Duplicate MCP tool name 'shared_tool'" in messages["pack_b.yaml"], body
        assert "pack_a.yaml" in messages["pack_b.yaml"], body
        assert "Duplicate MCP tool name 'list_orders'" in messages["zz_orders_again.yaml"], body
        assert _tool_names(host.base_url) == {"list_orders"}
    finally:
        assert host.stop() == 0, host.log()


def test_a_refused_pack_file_is_named_by_its_path_under_the_template_directory(workdir):
    """Two packs both ship a tools.yaml: the bare file name does not say which one is wrong."""
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--reload-route")
    try:
        host.wait_until_serving()
        for pack in ("pack_a", "pack_b"):
            (workdir / "sqls" / pack).mkdir()
            shutil.copy(workdir / "sqls" / "orders.sql", workdir / "sqls" / pack / "orders.sql")
            (workdir / "sqls" / pack / "tools.yaml").write_text(_tool_yaml("shared_tool"))
        status, body = _reload(host)
        assert status == 422, body
        assert [e["file"] for e in body["errors"]] == ["pack_b/tools.yaml"], body
    finally:
        assert host.stop() == 0, host.log()


def test_a_reload_to_an_empty_directory_warns_that_nothing_is_served(workdir):
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--reload-route")
    try:
        host.wait_until_serving()
        for endpoint_file in (workdir / "sqls").rglob("*.yaml"):
            endpoint_file.unlink()
        status, body = _reload(host)
        assert status == 200 and body["outcome"] == "published", body
        assert body["endpoint_count"] == 0 and body["removed"], body
        assert "nothing is served" in host.log(), host.log()
    finally:
        assert host.stop() == 0, host.log()


def test_calls_during_reloads_all_succeed_on_the_old_or_the_new_set(workdir):
    import threading

    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--reload-route", "--allow-mcp-calls")
    try:
        host.wait_until_serving()
        failures, calls, lists = [], [0], []
        done = threading.Event()

        def call_stable():
            s = requests.Session()
            while not done.is_set():
                r = s.post(f"{host.base_url}/mcp/jsonrpc", timeout=30, json={
                    "jsonrpc": "2.0", "id": 1, "method": "tools/call",
                    "params": {"name": "list_orders", "arguments": {}}})
                body = r.json()
                if r.status_code != 200 or "result" not in body or body["result"].get("isError"):
                    failures.append(r.text)
                elif body["result"]["structuredContent"]["rows"] != HOST_ROWS:
                    failures.append(r.text)
                calls[0] += 1

        def list_tools():
            while not done.is_set():
                lists.append(frozenset(_tool_names(host.base_url)))

        threads = [threading.Thread(target=call_stable) for _ in range(4)] + [threading.Thread(target=list_tools)]
        for t in threads:
            t.start()
        try:
            sqls = workdir / "sqls"
            for i in range(20):
                if i % 2 == 0:
                    (sqls / "pack_x.yaml").write_text(_tool_yaml("pack_x"))
                    (sqls / "pack_y.yaml").write_text(_tool_yaml("pack_y"))
                else:
                    (sqls / "pack_x.yaml").unlink()
                    (sqls / "pack_y.yaml").unlink()
                status, body = _reload(host)
                assert status == 200, body
                time.sleep(0.02)
        finally:
            done.set()
            for t in threads:
                t.join()
        assert failures == [], failures[:3]
        assert calls[0] > 20
        old, new = frozenset({"list_orders"}), frozenset({"list_orders", "pack_x", "pack_y"})
        assert set(lists) <= {old, new}, set(lists) - {old, new}
        assert host.process.poll() is None
    finally:
        assert host.stop() == 0, host.log()


def test_a_reload_keeps_mcp_only_without_service_routes_or_task_persistence(workdir):
    _mcp_only(workdir)
    host = EmbedHost(workdir, find_free_port()).start(
        "flapi.yaml", "--reload-route", "--mcp-only", "--no-service-routes", "--no-task-persistence")
    try:
        host.wait_until_serving(probe="/host/ping")
        (workdir / "sqls" / "rest_pack.yaml").write_text(_tool_yaml("rest_pack", url_path="/rest_pack"))
        status, body = _reload(host)
        assert status == 422, body
        assert body["errors"][0]["file"] == "rest_pack.yaml", body
        assert "MCP only" in body["errors"][0]["message"], body
        assert requests.get(f"{host.base_url}/rest_pack", timeout=10).status_code == 404

        (workdir / "sqls" / "rest_pack.yaml").write_text(_tool_yaml("mcp_pack"))
        status, body = _reload(host)
        assert status == 200 and body["added"] == ["mcp_pack"], body
        assert _tool_names(host.base_url) == {"list_orders", "mcp_pack"}
        status, body = _jsonrpc(host.base_url, "tools/call", {"name": "mcp_pack", "arguments": {}})
        assert body["result"]["structuredContent"]["rows"] == HOST_ROWS, body
        assert requests.get(f"{host.base_url}/health", timeout=10).status_code == 404
    finally:
        assert host.stop() == 0, host.log()
    assert "flapi_mcp_tasks" not in _host_report(host, "tables")


def test_a_route_that_gains_auth_in_a_reload_is_never_served_unauthenticated(workdir):
    """Crew finding on #298 (F1): the auth middleware, the rate limiter and the handler must judge one
    endpoint per request, so a reload that puts auth on a route can never let a request through the
    open check and into the protected endpoint's handler."""
    import threading

    sqls = workdir / "sqls"
    open_yaml = "url-path: /flip\nmethod: GET\ntemplate-source: orders.sql\nconnection:\n  - host\n"
    protected_yaml = (open_yaml + "auth:\n  enabled: true\n  type: basic\n  users:\n"
                      "    - username: admin\n      password: secret\n")
    secret_rows = "SELECT 'protected' AS marker\n"
    (sqls / "flip_open.sql").write_text("SELECT 'open' AS marker\n")
    (sqls / "flip_protected.sql").write_text(secret_rows)
    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--reload-route")
    try:
        host.wait_until_serving()
        leaks, seen, done = [], {"open": 0, "401": 0}, threading.Event()

        def hammer():
            s = requests.Session()
            while not done.is_set():
                r = s.get(f"{host.base_url}/flip", timeout=30)
                if r.status_code == 200:
                    marker = r.json()["data"][0]["marker"]
                    if marker != "open":
                        leaks.append(r.text)
                    seen["open"] += 1
                elif r.status_code == 401:
                    seen["401"] += 1

        threads = [threading.Thread(target=hammer) for _ in range(4)]
        for t in threads:
            t.start()
        try:
            for i in range(30):
                (sqls / "flip.yaml").write_text(
                    open_yaml.replace("orders.sql", "flip_open.sql") if i % 2 == 0
                    else protected_yaml.replace("orders.sql", "flip_protected.sql"))
                status, body = _reload(host)
                assert status == 200, body
                time.sleep(0.02)
        finally:
            done.set()
            for t in threads:
                t.join()
        assert leaks == [], leaks[:3]
        assert seen["open"] > 0 and seen["401"] > 0, seen
    finally:
        assert host.stop() == 0, host.log()


# ---------------------------------------------------------------------------
# Options::mcp_call_finished & Options::mcp_auth_failed (#304):
# host audit hooks exercised end-to-end against the real embed_host binary.

def _jwt_with_exp(sub, roles, *, secret=JWT_SECRET, issuer=JWT_ISSUER, exp_offset=600):
    import base64, hashlib, hmac, json
    b64 = lambda d: base64.urlsafe_b64encode(d).rstrip(b"=").decode()
    now = int(time.time())
    head = b64(json.dumps({"alg": "HS256", "typ": "JWT"}).encode())
    body = b64(json.dumps({"iss": issuer, "sub": sub, "roles": roles, "iat": now, "exp": now + exp_offset}).encode())
    sig = b64(hmac.new(secret.encode(), f"{head}.{body}".encode(), hashlib.sha256).digest())
    return f"{head}.{body}.{sig}"


def _get_audit(host):
    r = requests.get(f"{host.base_url}/host/audit", timeout=10)
    assert r.status_code == 200, r.text + "\n" + host.log()
    return r.json()


@pytest.mark.asyncio
async def test_audit_hooks_record_allowed_ok_error_and_skip_host_denied(workdir):
    (workdir / "sqls" / "orders_resource.yaml").write_text(RESOURCE_ENDPOINT)
    (workdir / "sqls" / "orders_prompt.yaml").write_text(PROMPT_ENDPOINT)
    (workdir / "sqls" / "broken.sql").write_text("SELECT * FROM table_that_does_not_exist\n")
    (workdir / "sqls" / "broken.yaml").write_text(_tool_yaml("broken_tool", template="broken.sql"))
    (workdir / "sqls" / "denied.yaml").write_text(_tool_yaml("refused_tool"))

    host = EmbedHost(workdir, find_free_port()).start(
        "flapi.yaml", "--allow-mcp-calls", "--audit-hooks", "--refuse-mcp-tool", "refused_tool"
    )
    try:
        host.wait_until_serving()
        async with _streamable_http_client(f"{host.base_url}/mcp") as streams:
            async with ClientSession(streams[0], streams[1]) as session:
                await session.initialize()
                await session.list_tools()

                ok_res = await session.call_tool("list_orders", {})
                assert not _sdk_is_error(ok_res), ok_res

                err_res = await session.call_tool("broken_tool", {})
                assert _sdk_is_error(err_res), err_res

                with pytest.raises(Exception):
                    await session.call_tool("refused_tool", {})

        # Also exercise resources/read (ok + error) and prompts/get (ok) over JSON-RPC.
        status, body = _jsonrpc(host.base_url, "resources/read", {"uri": "flapi://orders_resource"})
        assert status == 200 and "result" in body, body
        status, body = _jsonrpc(host.base_url, "resources/read", {"uri": "flapi://no_such_resource"})
        assert status == 200 and "error" in body, body
        status, body = _jsonrpc(host.base_url, "prompts/get", {"name": "orders_prompt", "arguments": {}})
        assert status == 200 and "result" in body, body

        audit = _get_audit(host)
        calls = audit["calls"]
        assert audit["auth_failures"] == []
        # initialize and tools/list skip host; refused_tool was denied by host -> 5 calls recorded.
        assert [(c["method"], c["name"], c["outcome"]) for c in calls] == [
            ("tools/call", "list_orders", "ok"),
            ("tools/call", "broken_tool", "error"),
            ("resources/read", "flapi://orders_resource", "ok"),
            ("resources/read", "flapi://no_such_resource", "error"),
            ("prompts/get", "orders_prompt", "ok"),
        ], calls

        assert calls[0]["rows"] == 3
        assert calls[0]["error_text"] == ""
        assert calls[0]["duration_ms"] >= 0
        assert calls[0]["endpoint"] == "list_orders@orders.yaml"

        assert calls[1]["rows"] == 0
        assert calls[1]["error_text"] != ""
        assert calls[1]["duration_ms"] >= 0

        assert calls[2]["rows"] == 3
        assert calls[2]["duration_ms"] >= 0

        assert calls[3]["rows"] == 0
        assert "no_such_resource" in calls[3]["error_text"]

        assert calls[4]["rows"] == 0
        assert calls[4]["error_text"] == ""
    finally:
        assert host.stop() == 0, host.log()


def test_audit_hooks_record_401_auth_failures_with_and_without_issuer(workdir):
    config = (workdir / "flapi.yaml").read_text().replace(
        "mcp:\n  enabled: true\n",
        f"mcp:\n  enabled: true\n  auth:\n    enabled: true\n    type: bearer\n"
        f"    jwt-secret: {JWT_SECRET}\n    jwt-issuer: {JWT_ISSUER}\n")
    (workdir / "flapi.yaml").write_text(config)

    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--allow-mcp-calls", "--audit-hooks")
    try:
        host.wait_until_serving()
        # 1. Missing token on initialize
        r = requests.post(
            f"{host.base_url}/mcp/jsonrpc",
            json={"jsonrpc": "2.0", "id": 1, "method": "initialize",
                  "params": {"protocolVersion": "2025-06-18", "capabilities": {},
                             "clientInfo": {"name": "t", "version": "0"}}},
            timeout=10,
        )
        assert r.status_code == 401, r.text

        # 2. Invalid signature JWT (issuer present) on tools/call
        bad_sig = _jwt_with_exp("alice", ["analyst"], secret="wrong-secret", issuer=JWT_ISSUER)
        r = requests.post(
            f"{host.base_url}/mcp/jsonrpc",
            headers={"Authorization": f"Bearer {bad_sig}"},
            json={"jsonrpc": "2.0", "id": 2, "method": "tools/call",
                  "params": {"name": "list_orders", "arguments": {}}},
            timeout=10,
        )
        assert r.status_code == 401, r.text

        # 3. Expired JWT (issuer present)
        expired = _jwt_with_exp("alice", ["analyst"], exp_offset=-60)
        r = requests.post(
            f"{host.base_url}/mcp/jsonrpc",
            headers={"Authorization": f"Bearer {expired}"},
            json={"jsonrpc": "2.0", "id": 3, "method": "tools/call",
                  "params": {"name": "list_orders", "arguments": {}}},
            timeout=10,
        )
        assert r.status_code == 401, r.text

        # 4. Unknown issuer JWT
        rogue = _jwt_with_exp("alice", ["analyst"], issuer="https://rogue.example")
        r = requests.post(
            f"{host.base_url}/mcp/jsonrpc",
            headers={"Authorization": f"Bearer {rogue}"},
            json={"jsonrpc": "2.0", "id": 4, "method": "tools/call",
                  "params": {"name": "list_orders", "arguments": {}}},
            timeout=10,
        )
        assert r.status_code == 401, r.text

        audit = _get_audit(host)
        assert audit["calls"] == []
        assert [(f["reason"], f["issuer"]) for f in audit["auth_failures"]] == [
            ("missing_token", ""),
            ("invalid_token", JWT_ISSUER),
            ("token_expired", JWT_ISSUER),
            ("unknown_issuer", "https://rogue.example"),
        ], audit["auth_failures"]
    finally:
        assert host.stop() == 0, host.log()


def test_audit_hooks_oidc_reports_configured_issuer_when_token_missing(workdir):
    config = (workdir / "flapi.yaml").read_text().replace(
        "mcp:\n  enabled: true\n",
        "mcp:\n  enabled: true\n  auth:\n    enabled: true\n    type: oidc\n"
        "    oidc:\n      provider-type: generic\n      issuer-url: 'http://127.0.0.1:9/realms/audit'\n"
        "      client-id: flapi\n")
    (workdir / "flapi.yaml").write_text(config)

    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--allow-mcp-calls", "--audit-hooks")
    try:
        host.wait_until_serving()
        r = requests.post(
            f"{host.base_url}/mcp/jsonrpc",
            json={"jsonrpc": "2.0", "id": 1, "method": "tools/call",
                  "params": {"name": "list_orders", "arguments": {}}},
            timeout=10,
        )
        assert r.status_code == 401, r.text
        audit = _get_audit(host)
        assert [(f["reason"], f["issuer"]) for f in audit["auth_failures"]] == [
            ("missing_token", "http://127.0.0.1:9/realms/audit"),
        ], audit["auth_failures"]
    finally:
        assert host.stop() == 0, host.log()


def test_throwing_audit_hooks_do_not_break_client_responses(workdir):
    config = (workdir / "flapi.yaml").read_text().replace(
        "mcp:\n  enabled: true\n",
        f"mcp:\n  enabled: true\n  auth:\n    enabled: true\n    type: bearer\n"
        f"    jwt-secret: {JWT_SECRET}\n    jwt-issuer: {JWT_ISSUER}\n")
    (workdir / "flapi.yaml").write_text(config)
    orders = (workdir / "sqls" / "orders.yaml").read_text().replace(
        "  name: list_orders\n",
        "  name: list_orders\n  allowed-roles: [analyst]\n",
    )
    (workdir / "sqls" / "orders.yaml").write_text(orders)

    host = EmbedHost(workdir, find_free_port()).start("flapi.yaml", "--allow-mcp-calls", "--throwing-audit-hooks")
    try:
        host.wait_until_serving()
        r401 = requests.post(
            f"{host.base_url}/mcp/jsonrpc",
            json={"jsonrpc": "2.0", "id": 1, "method": "tools/call",
                  "params": {"name": "list_orders", "arguments": {}}},
            timeout=10,
        )
        assert r401.status_code == 401
        assert "WWW-Authenticate" in r401.headers

        r200 = requests.post(
            f"{host.base_url}/mcp/jsonrpc",
            headers={"Authorization": f"Bearer {_jwt('alice', ['analyst'])}"},
            json={"jsonrpc": "2.0", "id": 2, "method": "tools/call",
                  "params": {"name": "list_orders", "arguments": {}}},
            timeout=10,
        )
        assert r200.status_code == 200, r200.text
        body = r200.json()
        assert not body["result"].get("isError"), body
        assert body["result"]["structuredContent"]["rows"] == HOST_ROWS
    finally:
        assert host.stop() == 0, host.log()
