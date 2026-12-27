"""Unknown keys in an endpoint file: a warning by default, a load error in strict mode.

An endpoint YAML key that nothing reads used to be dropped without a word. A
typo such as `redact-column:` (for `redact-columns:`) under
`mcp-tool.response:` then silently switched redaction off and returned the
column, and a key meant for another tool (a gateway that reads pack metadata
from the same files) could not be told apart from a typo. (`allowed-role:` for
`allowed-roles:` fails closed when MCP auth is on - the tool answers 403 to
everyone - which is confusing rather than dangerous.)

Now:
- by default an unknown key is logged as a warning and the file still loads
  (the same rule as unknown top-level keys in flapi.yaml, #160), and
  `--validate-config` lists it whatever the log level;
- `template.strict-endpoint-keys: true` makes it a load error that names the
  file, the key and the keys that are known there - at startup, on
  `--validate-config`, on reload and in the config service's validate call,
  also in a packed bundle. Checked: the top level, the mcp-tool /
  mcp-resource / mcp-prompt blocks and their response, tracing and
  rate-limit blocks;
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
                 "response, result-mime-type, tracing, ui-resource")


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
        # `allowed-role` (singular) is not read: with MCP auth on, nobody gets in.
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


class TestNestedBlocks:
    """The blocks inside mcp-tool / mcp-resource whose keys flAPI reads."""

    REDACT_TYPO = (ENDPOINT + "mcp-tool:\n  name: pack\n  description: The answer.\n"
                   "  response:\n    redact-column: [answer]\n")

    def test_a_redact_columns_typo_is_refused_in_strict_mode(self):
        project, _ = make_project(self.REDACT_TYPO, strict=True)
        r = run_flapi(project, "--validate-config", "--log-level", "error")
        out = r.stdout + r.stderr
        assert r.returncode == 1, out[-2000:]
        assert (f"unknown key 'mcp-tool.response.redact-column' in endpoint file "
                f"'{endpoint_file(project)}' (template.strict-endpoint-keys is true). "
                f"Known keys in mcp-tool.response: max-rows, redact-columns, sample.") in out, out[-2000:]

    def test_a_redact_columns_typo_warns_with_strict_off(self):
        project, port = make_project(self.REDACT_TYPO)
        srv = Server(project, port)
        try:
            assert (f"Endpoint file '{endpoint_file(project)}' has an unknown key "
                    f"'mcp-tool.response.redact-column'; nothing reads it") in srv.log(), srv.log()[-2000:]
        finally:
            srv.stop()

    @pytest.mark.parametrize("block, typo, known", [
        ("mcp-tool", "  tracing:\n    captur: payload\n", ("mcp-tool.tracing", "capture")),
        ("mcp-tool", "  rate-limit:\n    maximum: 5\n", ("mcp-tool.rate-limit", "enabled, interval, max")),
        ("mcp-resource", "  response:\n    max-row: 5\n", ("mcp-resource.response", "max-rows, redact-columns")),
    ])
    def test_other_nested_typos_are_refused_in_strict_mode(self, block, typo, known):
        yaml = ENDPOINT + f"{block}:\n  name: pack\n  description: The answer.\n" + typo
        project, _ = make_project(yaml, strict=True)
        r = run_flapi(project, "--validate-config", "--log-level", "error")
        out = r.stdout + r.stderr
        assert r.returncode == 1, out[-2000:]
        key = typo.strip().splitlines()[-1].split(":")[0].strip()
        assert f"unknown key '{known[0]}.{key}'" in out, out[-2000:]
        assert f"Known keys in {known[0]}: {known[1]}." in out, out[-2000:]


class TestCacheHeartbeatAndOperation:
    """A typo here used to be silent, and `curser:` for `cursor:` loses rows: the watermark is
    then the time of the last refresh, and a row that arrives late is never read (#333)."""

    CASES = [
        ("cache", "curser: {column: updated_at, type: timestamp}", "cache.curser", "cache.cursor"),
        ("cache", "shedule: 1h", "cache.shedule", "cache.schedule"),
        ("cache", "primary_key: [id]", "cache.primary_key", "cache.primary-key"),
        ("cache", "enable: true", "cache.enable", "cache.enabled"),
        ("cache", "cursor: {column: id, type: integer, typ: x}", "cache.cursor.typ", "cache.cursor.type"),
        ("cache", "retention: {keep_last_snapshots: 3}", "cache.retention.keep_last_snapshots",
         "cache.retention.keep-last-snapshots"),
        ("heartbeat", "enable: true", "heartbeat.enable", "heartbeat.enabled"),
        ("operation", "validate-before-writes: true", "operation.validate-before-writes",
         "operation.validate-before-write"),
    ]

    @staticmethod
    def _project(block, line, strict):
        base = {"cache": "  enabled: true\n  table: t\n  template-file: pack.sql\n",
                "heartbeat": "  params: {anything: goes}\n", "operation": "  type: read\n"}[block]
        if line.startswith("enable:"):
            base = base.replace("  enabled: true\n", "")
        return make_project(ENDPOINT + f"{block}:\n{base}  {line}\n", strict=strict)[0]

    @pytest.mark.parametrize("block, line, key, meant", CASES, ids=[c[2] for c in CASES])
    def test_a_typo_warns_and_names_the_key_that_was_meant(self, block, line, key, meant):
        project = self._project(block, line, strict=False)
        r = run_flapi(project, "--validate-config", "--log-level", "error")
        out = r.stdout + r.stderr
        assert r.returncode == 0, out[-2000:]
        assert (f"Endpoint file '{endpoint_file(project)}' has an unknown key '{key}'; nothing reads it. "
                f"Did you mean '{meant}'?") in out, out[-2000:]

    @pytest.mark.parametrize("block, line, key, meant", CASES, ids=[c[2] for c in CASES])
    def test_a_typo_is_refused_in_strict_mode(self, block, line, key, meant):
        project = self._project(block, line, strict=True)
        r = run_flapi(project, "--validate-config", "--log-level", "error")
        out = r.stdout + r.stderr
        assert r.returncode == 1, out[-2000:]
        assert f"unknown key '{key}' in endpoint file '{endpoint_file(project)}'" in out, out[-2000:]
        assert f"Did you mean '{meant}'?" in out, out[-2000:]

    def test_a_key_that_resembles_nothing_gets_no_suggestion(self):
        project = self._project("cache", "ttl: 300", strict=False)
        r = run_flapi(project, "--validate-config", "--log-level", "error")
        out = r.stdout + r.stderr
        assert "has an unknown key 'cache.ttl'; nothing reads it. Set " in out, out[-2000:]

    def test_every_key_flapi_reads_is_accepted_in_strict_mode(self):
        # With the old spellings, which are still read.
        project, _ = make_project(ENDPOINT + """cache:
  enabled: true
  table: t
  schema: cache
  warmup: never
  schedule: 1h
  primary-key: [id]
  primaryKey: [id]
  cursor: {column: id, type: integer}
  rollback-window: 1d
  rollbackWindow: 1d
  retention: {keep-last-snapshots: 3, max-snapshot-age: 1d}
  delete-handling: soft
  deleteHandling: soft
  template-file: pack.sql
  invalidate-on-write: false
  refresh-on-write: false
heartbeat:
  enabled: false
  params: {anything: goes}
operation: {type: read, returns-data: true, returnsData: true, transaction: true, validate-before-write: true}
""", strict=True)
        r = run_flapi(project, "--validate-config", "--log-level", "error")
        out = r.stdout + r.stderr
        assert r.returncode == 0 and "unknown key" not in out, out[-2000:]


class TestValidateConfigListsUnknownKeys:
    def test_warnings_are_printed_at_log_level_error(self):
        # A CI gate runs --validate-config quietly; the unknown key must still show.
        project, _ = make_project(ENDPOINT + "x-gateway-pack: sap-finance\n", strict=False)
        r = run_flapi(project, "--validate-config", "--log-level", "error")
        out = r.stdout + r.stderr
        assert r.returncode == 0, out[-2000:]
        assert (f"Endpoint file '{endpoint_file(project)}' has an unknown key "
                f"'x-gateway-pack'; nothing reads it") in out, out[-2000:]
        assert "1 warning(s)" in out, out[-2000:]


class TestConfigServiceInAPackedBundle:
    """The config service validates a YAML body from a string when there is no
    directory to write a scratch file to - a packed bundle. That path skipped
    the key check, so it called valid what the loader refuses."""

    TOKEN = "strict-keys-bundle-token-0123456789"

    def _bundle(self, strict):
        project, _ = make_project(ENDPOINT, strict=strict)
        out = os.path.join(project, "bundled")
        r = subprocess.run([flapi_binary(), "pack", "--in", project, "--out", out],
                           capture_output=True, text=True, timeout=120)
        assert r.returncode == 0, r.stdout + r.stderr
        clean = tempfile.mkdtemp(prefix="flapi_strict_bundle_run_")
        port = free_port()
        log = os.path.join(clean, "server.log")
        proc = subprocess.Popen(
            [out, "--port", str(port), "--config-service", "--config-service-token", self.TOKEN],
            cwd=clean, stdout=open(log, "w"), stderr=subprocess.STDOUT, preexec_fn=os.setsid,
            env={k: v for k, v in os.environ.items() if not k.startswith("FLAPI_")}
                | {"DATAZOO_DISABLE_TELEMETRY": "1"})
        deadline = time.time() + 90
        while time.time() < deadline and proc.poll() is None:
            try:
                if requests.get(f"http://127.0.0.1:{port}/health/live", timeout=2).ok:
                    return proc, port
            except requests.RequestException:
                pass
            time.sleep(0.2)
        os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
        pytest.fail(f"bundled flapi did not start:\n{open(log).read()[-3000:]}")

    def _validate(self, port, yaml):
        return requests.post(f"http://127.0.0.1:{port}/api/v1/_config/endpoints/-pack/validate",
                             headers={"X-Config-Token": self.TOKEN}, data=yaml, timeout=30)

    @staticmethod
    def _stop(proc):
        try:
            os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
        except ProcessLookupError:
            pass
        proc.wait(timeout=30)

    def test_strict_mode_refuses_an_unknown_key(self):
        proc, port = self._bundle(strict=True)
        try:
            r = self._validate(port, ENDPOINT + "x-typo: 1\n")
            assert r.status_code == 400, r.text
            body = r.json()
            assert body["valid"] is False, body
            assert any("unknown key 'x-typo'" in e and "template.strict-endpoint-keys is true" in e
                       for e in body["errors"]), body
            assert self._validate(port, ENDPOINT).status_code == 200
        finally:
            self._stop(proc)

    def test_strict_off_warns(self):
        proc, port = self._bundle(strict=False)
        try:
            r = self._validate(port, ENDPOINT + "x-typo: 1\n")
            assert r.status_code == 200, r.text
            assert any("has an unknown key 'x-typo'" in w for w in r.json().get("warnings", [])), r.text
        finally:
            self._stop(proc)
