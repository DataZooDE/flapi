"""The two Postgres servers of postgres/docker-compose.yml.

Not a test module. Without Docker the tests that need it are skipped locally and fail on CI, as
test_oidc_keycloak_ec.py does it.
"""
import json
import os
import pathlib
import shutil
import subprocess
import uuid

import pytest

from otel_helpers import free_port

COMPOSE_DIR = pathlib.Path(__file__).resolve().parent / "postgres"


def require_docker():
    if shutil.which("docker") and subprocess.run(["docker", "info"], capture_output=True).returncode == 0:
        return
    if os.environ.get("CI"):
        pytest.fail("Docker is required on CI")
    pytest.skip("Docker is not available")


class PostgresServers:
    def __init__(self):
        self.ports = {"source": free_port(), "catalog": free_port()}
        self.project = f"flapi-pg-{uuid.uuid4().hex[:8]}"
        self.env = {**os.environ, **{f"{name.upper()}_PORT": str(port) for name, port in self.ports.items()}}

    def _compose(self, *args, check=True, **kwargs):
        r = subprocess.run(["docker", "compose", "-p", self.project, *args], cwd=COMPOSE_DIR, env=self.env,
                           capture_output=True, text=True, timeout=600, **kwargs)
        assert not check or r.returncode == 0, f"docker compose {args}: {r.stdout}\n{r.stderr}"
        return r

    def __enter__(self):
        try:
            self._compose("up", "-d", "--wait")
        except BaseException:
            self.__exit__()
            raise
        return self

    def __exit__(self, *_):
        self._compose("down", "-v", "--remove-orphans", check=False)

    def stop(self, server="source"):
        self._compose("stop", "-t", "2", server)

    def start(self, server="source"):
        self._compose("up", "-d", "--wait", server)

    def dsn(self, server, database):
        return f"host=127.0.0.1 port={self.ports[server]} dbname={database} user=postgres password=flapi"

    def sql(self, server, database, text):
        return self._compose("exec", "-T", server, "psql", "-U", "postgres", "-d", database, "-v",
                             "ON_ERROR_STOP=1", "-qAt", input=text).stdout.strip()

    def rows(self, database, query):
        """The source's own answer, as JSON objects."""
        return json.loads(self.sql("source", database, f"SELECT coalesce(json_agg(t), '[]') FROM ({query}) t"))

    def create_database(self):
        """A fresh database of the same name on both servers."""
        name = f"t{uuid.uuid4().hex[:12]}"
        for server in self.ports:
            self.sql(server, "postgres", f"CREATE DATABASE {name}")
        return name

    def reads(self, database, table):
        """How often DuckDB has read this source table (it reads with COPY (SELECT ...) TO STDOUT)."""
        log = self._compose("logs", "--no-log-prefix", "source")
        return sum(line.startswith(f"{database}|") and "COPY (SELECT" in line and f'"{table}"' in line
                   for line in (log.stdout + log.stderr).splitlines())
