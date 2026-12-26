"""One flapi process, driven over its public surfaces: REST, MCP, the config service.

Not a test module. For suites that own their servers and restart, kill or replace them
(test_examples_all, test_cache_backends_e2e).
"""
import os
import pathlib
import signal
import subprocess
import time

import requests

from otel_helpers import flapi_binary, free_port

TOKEN = "integration-config-token"
AUTH = {"Authorization": f"Bearer {TOKEN}"}
FLAPII_JS = pathlib.Path(__file__).resolve().parents[2] / "cli" / "dist" / "index.js"


def flapii_command():
    """The flapii CLI: FLAPII_BIN (a binary or a .js bundle), else cli/dist."""
    path = pathlib.Path(os.environ.get("FLAPII_BIN") or FLAPII_JS)
    assert path.exists(), f"no flapii at {path}: set FLAPII_BIN, or run `npm ci && npm run build` in cli/"
    return ["node", str(path)] if path.suffix == ".js" else [str(path)]


class FlapiProcess:
    def __init__(self, config, cwd, *, binary=None, env=None, args=(), log_level="info", program_args=None):
        self.port = free_port()
        self.base = f"http://127.0.0.1:{self.port}"
        self.log_path = pathlib.Path(cwd, f"flapi-{self.port}.log")
        self._log = open(self.log_path, "w")
        argv = program_args or ["-c", str(config), "-p", str(self.port), "--log-level", log_level,
                                "--config-service", "--config-service-token", TOKEN]
        argv = [a.replace("{port}", str(self.port)) for a in argv]
        self.proc = subprocess.Popen([str(binary or flapi_binary()), *argv, *args], cwd=cwd, stdout=self._log,
                                     stderr=subprocess.STDOUT, start_new_session=True,
                                     env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1", **(env or {})})

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.stop()

    def log(self):
        return self.log_path.read_text(errors="replace")

    def wait_for(self, path="/health", timeout=120):
        """Until `path` answers 200. /health is only 200 once every cache is ready."""
        deadline = time.time() + timeout
        last = "no answer"
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise AssertionError(f"flapi exited with {self.proc.returncode}:\n{self.log()[-4000:]}")
            try:
                r = requests.get(self.base + path, timeout=5)
                if r.status_code == 200:
                    return self
                last = f"{r.status_code} {r.text[:500]}"
            except requests.RequestException as e:
                last = repr(e)
            time.sleep(0.1)
        raise AssertionError(f"{path} never answered 200, last: {last}\n{self.log()[-4000:]}")

    def request(self, method, path, expect=200, **kwargs):
        r = requests.request(method, self.base + path, timeout=kwargs.pop("timeout", 60), **kwargs)
        if expect is not None:
            assert r.status_code == expect, f"{method} {path}: {r.status_code} {r.text[:1500]}\n{self.log()[-3000:]}"
        return r

    def get(self, path, expect=200, **kwargs):
        return self.request("GET", path, expect, **kwargs)

    def config(self, method, path, expect=200, **kwargs):
        """The config service, e.g. config("POST", "/endpoints/-orders/cache/refresh")."""
        return self.request(method, "/api/v1/_config" + path, expect, headers=AUTH, **kwargs)

    def mcp(self, method, params=None, headers=None, path="/mcp"):
        """The result of one MCP call; a JSON-RPC error fails the test."""
        body = self.request("POST", path, headers=headers, json={
            "jsonrpc": "2.0", "id": 1, "method": method, "params": params or {}}).json()
        assert "error" not in body, f"{method} {params}: {body['error']}\n{self.log()[-2000:]}"
        return body["result"]

    def tool(self, name, arguments=None, **kwargs):
        result = self.mcp("tools/call", {"name": name, "arguments": arguments or {}}, **kwargs)
        assert not result.get("isError"), f"tool {name}: {result}\n{self.log()[-2000:]}"
        return result

    def flapii(self, *args, expect=0):
        """One flapii command against this server."""
        r = subprocess.run([*flapii_command(), *args], capture_output=True, text=True, timeout=120, env={
            **os.environ, "NO_COLOR": "1", "FLAPI_BASE_URL": self.base, "FLAPI_CONFIG_SERVICE_TOKEN": TOKEN,
            "DATAZOO_DISABLE_TELEMETRY": "1"})
        assert r.returncode == expect, f"flapii {args}: {r.returncode}\n{r.stdout}\n{r.stderr}\n{self.log()[-2000:]}"
        return r

    def stop(self, timeout=30):
        """SIGTERM; the exit code, or None if it had to be killed."""
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(timeout)
            except subprocess.TimeoutExpired:
                self.kill()
                return None
        self._log.close()
        return self.proc.returncode

    def kill(self):
        """SIGKILL: nothing is flushed, checkpointed or detached."""
        self.proc.kill()
        self.proc.wait()
        self._log.close()
