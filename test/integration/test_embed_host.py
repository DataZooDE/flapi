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

    def start(self, config: str = "flapi.yaml"):
        self._log = open(self.log_path, "w")
        self.process = subprocess.Popen(
            [str(embed_host_binary()), "--config", config, "--port", str(self.port)],
            cwd=self.workdir,
            stdout=self._log,
            stderr=subprocess.STDOUT,
        )
        return self

    def log(self) -> str:
        return self.log_path.read_text(errors="replace")

    def wait_until_serving(self, timeout: float = 30.0):
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                pytest.fail(f"embed_host exited with {self.process.returncode}:\n{self.log()}")
            try:
                if requests.get(f"{self.base_url}/health", timeout=2).status_code == 200:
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
