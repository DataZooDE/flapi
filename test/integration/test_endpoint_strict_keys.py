"""Unknown keys in an endpoint file: a warning by default, a load error in strict mode.

An endpoint YAML key that nothing reads used to be dropped without a word. A
typo such as `allowed-role:` (for `allowed-roles:`) under `mcp-tool:` then
silently left the tool open to every caller, and a key meant for another tool
(a gateway that reads pack metadata from the same files) could not be told
apart from a typo.

Now:
- by default an unknown key is logged as a warning and the file still loads
  (the same rule as unknown top-level keys in flapi.yaml, #160);
- `template.strict-endpoint-keys: true` makes it a load error that names the
  file, the key and the keys that are known there - at startup, on
  `--validate-config` and on reload;
- `template.endpoint-extension-keys` registers top-level keys that other tools
  read, so strict mode accepts them (a host embedding flAPI can also register
  them through `ConfigManager::registerEndpointExtensionKey`).
"""
import os
import re
import shutil
import signal
import subprocess
import tempfile
import time

import pytest
import requests

from otel_helpers import flapi_binary, free_port

pytestmark = pytest.mark.standalone_server

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))

TOP_LEVEL_KEYS = ("allow-shadowing, auth, cache, connection, description, heartbeat, "
                  "mcp-prompt, mcp-resource, mcp-tool, method, operation, rate-limit, "
                  "request, request-fields-validation, template-source, total-count, "
                  "url-path, with-pagination")
MCP_TOOL_KEYS = ("allowed-roles, async, async-after-ms, description, name, rate-limit, "
                 "response, result-mime-type, tracing")


def main_config(port, strict=None, extension_keys=None):
    template = "template:\n  path: ./sqls\n"
    if strict is not None:
        template += f"  strict-endpoint-keys: {'true' if strict else 'false'}\n"
    if extension_keys is not None:
        template += f"  endpoint-extension-keys: [{', '.join(extension_keys)}]\n"
    return ("project-name: strict-keys\n"
            f"http-port: {port}\n" + template +
            "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n")


ENDPOINT = ("url-path: /pack\nmethod: GET\ntemplate-source: pack.sql\n"
            "connection: [inmem]\n")


def make_project(endpoint_yaml, **cfg):
    tmp = tempfile.mkdtemp(prefix="flapi_strict_keys_")
    port = free_port()
    os.makedirs(os.path.join(tmp, "sqls"))
    with open(os.path.join(tmp, "flapi.yaml"), "w") as f:
        f.write(main_config(port, **cfg))
    with open(os.path.join(tmp, "sqls", "pack.yaml"), "w") as f:
        f.write(endpoint_yaml)
    with open(os.path.join(tmp, "sqls", "pack.sql"), "w") as f:
        f.write("SELECT 42 AS answer\n")
    return tmp, port


def endpoint_file(project):
    return os.path.join(project, "sqls", "pack.yaml")


def run_flapi(project, *args, timeout=120):
    return subprocess.run(
        [flapi_binary(), "-c", os.path.join(project, "flapi.yaml"), *args],
        cwd=project, capture_output=True, text=True, timeout=timeout,
        env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"})


def unknown_top_level(project, key):
    return (f"unknown key '{key}' in endpoint file '{endpoint_file(project)}' "
            f"(template.strict-endpoint-keys is true). Known keys: {TOP_LEVEL_KEYS}. "
            f"A key another tool reads belongs in template.endpoint-extension-keys.")


class Server:
    def __init__(self, project, port):
        self.project, self.port = project, port
        self.log_path = os.path.join(project, "server.log")
        self.proc = subprocess.Popen(
            [flapi_binary(), "-c", os.path.join(project, "flapi.yaml"), "-p", str(port),
             "--log-level", "info"],
            stdout=open(self.log_path, "w"), stderr=subprocess.STDOUT, cwd=project,
            env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"}, preexec_fn=os.setsid)
        deadline = time.time() + 90
        while time.time() < deadline and self.proc.poll() is None:
            try:
                if requests.get(f"http://127.0.0.1:{port}/health/live", timeout=2).ok:
                    return
            except requests.RequestException:
                pass
            time.sleep(0.2)
        self.stop()
        pytest.fail(f"flapi did not start:\n{self.log()[-3000:]}")

    def log(self):
        with open(self.log_path) as f:
            return f.read()

    def stop(self):
        try:
            os.killpg(os.getpgid(self.proc.pid), signal.SIGKILL)
        except ProcessLookupError:
            pass
        self.proc.wait(timeout=30)


class TestStrictModeRefusesUnknownKeys:
    def test_startup_fails_and_says_file_key_and_known_keys(self):
        project, _ = make_project(ENDPOINT + "x-gateway-pack: sap-finance\n", strict=True)
        r = run_flapi(project, "-p", "0", "--log-level", "warning")
        out = r.stdout + r.stderr
        assert r.returncode == 1, out[-2000:]
        assert unknown_top_level(project, "x-gateway-pack") in out, out[-2000:]

    def test_validate_config_reports_it(self):
        project, _ = make_project(ENDPOINT + "x-gateway-pack: sap-finance\n", strict=True)
        r = run_flapi(project, "--validate-config", "--log-level", "error")
        out = r.stdout + r.stderr
        assert r.returncode == 1, out[-2000:]
        assert unknown_top_level(project, "x-gateway-pack") in out, out[-2000:]

    def test_a_typo_inside_mcp_tool_is_named_with_its_block(self):
        # `allowed-role` (singular) is not read: the tool would be open to all.
        yaml = (ENDPOINT + "mcp-tool:\n  name: pack\n  description: The answer.\n"
                "  allowed-role: [analyst]\n")
        project, _ = make_project(yaml, strict=True)
        r = run_flapi(project, "--validate-config", "--log-level", "error")
        out = r.stdout + r.stderr
        assert r.returncode == 1, out[-2000:]
        expected = (f"unknown key 'mcp-tool.allowed-role' in endpoint file "
                    f"'{endpoint_file(project)}' (template.strict-endpoint-keys is true). "
                    f"Known keys in mcp-tool: {MCP_TOOL_KEYS}.")
        assert expected in out, out[-2000:]

    def test_every_unknown_key_is_listed_in_one_message(self):
        project, _ = make_project(ENDPOINT + "zeta: 1\nalpha: 2\n", strict=True)
        r = run_flapi(project, "--validate-config", "--log-level", "error")
        out = r.stdout + r.stderr
        assert r.returncode == 1, out[-2000:]
        assert unknown_top_level(project, "alpha', 'zeta").replace(
            "unknown key", "unknown keys") in out, out[-2000:]


class TestRegisteredExtensionKeys:
    def test_a_registered_key_loads_in_strict_mode(self):
        project, port = make_project(ENDPOINT + "x-gateway-pack: sap-finance\n",
                                     strict=True, extension_keys=["x-gateway-pack"])
        srv = Server(project, port)
        try:
            r = requests.get(f"http://127.0.0.1:{port}/pack", timeout=15)
            assert r.status_code == 200, r.text[:300]
            assert "x-gateway-pack" not in srv.log(), srv.log()[-2000:]
        finally:
            srv.stop()

    def test_registered_keys_are_listed_among_the_known_keys(self):
        project, _ = make_project(ENDPOINT + "x-gateway-pack: a\nx-typo: b\n",
                                  strict=True, extension_keys=["x-gateway-pack"])
        r = run_flapi(project, "--validate-config", "--log-level", "error")
        out = r.stdout + r.stderr
        assert r.returncode == 1, out[-2000:]
        assert "unknown key 'x-typo'" in out, out[-2000:]
        known = re.search(r"Known keys: ([^.]*)\.", out)
        assert known, out[-2000:]
        assert "x-gateway-pack" in known.group(1).split(", "), known.group(1)

    def test_an_extension_key_that_flapi_already_reads_is_refused(self):
        # Registering `auth` would not make flAPI ignore it; say so at load.
        project, _ = make_project(ENDPOINT, strict=True, extension_keys=["auth"])
        r = run_flapi(project, "--validate-config", "--log-level", "error")
        out = r.stdout + r.stderr
        assert r.returncode == 1, out[-2000:]
        assert ("template.endpoint-extension-keys: 'auth' is an endpoint key flAPI "
                "reads itself") in out, out[-2000:]


class TestDefaultModeStillLoads:
    @pytest.mark.parametrize("strict", [None, False])
    def test_the_same_file_loads_with_strict_off_and_warns(self, strict):
        project, port = make_project(ENDPOINT + "x-gateway-pack: sap-finance\n", strict=strict)
        srv = Server(project, port)
        try:
            r = requests.get(f"http://127.0.0.1:{port}/pack", timeout=15)
            assert r.status_code == 200, r.text[:300]
            assert r.json()["data"][0]["answer"] == 42, r.text[:300]
            assert (f"Endpoint file '{endpoint_file(project)}' has an unknown key "
                    f"'x-gateway-pack'; nothing reads it") in srv.log(), srv.log()[-2000:]
        finally:
            srv.stop()

    def test_validate_config_passes_with_strict_off(self):
        project, _ = make_project(ENDPOINT + "x-gateway-pack: sap-finance\n", strict=False)
        r = run_flapi(project, "--validate-config", "--log-level", "error")
        assert r.returncode == 0, (r.stdout + r.stderr)[-2000:]


class TestShippedExamplesAreStrictClean:
    def test_examples_validate_the_same_with_strict_on(self):
        # Every key the shipped examples use must be one flAPI knows, or
        # strict mode would refuse a project flAPI itself ships.
        src = os.path.join(REPO, "examples")
        results = {}
        for strict in (False, True):
            tmp = tempfile.mkdtemp(prefix="flapi_strict_examples_")
            dst = os.path.join(tmp, "examples")
            shutil.copytree(src, dst, symlinks=True)
            cfg = os.path.join(dst, "flapi.yaml")
            with open(cfg) as f:
                text = f.read()
            text, n = re.subn(r"^template:\n",
                              f"template:\n  strict-endpoint-keys: {'true' if strict else 'false'}\n",
                              text, count=1, flags=re.M)
            assert n == 1
            with open(cfg, "w") as f:
                f.write(text)
            results[strict] = run_flapi(dst, "--validate-config", "--log-level", "error")
        strict_out = results[True].stdout + results[True].stderr
        assert "unknown key" not in strict_out, strict_out[-3000:]
        assert results[True].returncode == results[False].returncode, strict_out[-3000:]
