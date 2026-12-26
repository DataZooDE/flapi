"""The top-level `cache:` block on the real binary, and the removed `ducklake:` block (#322).

Every way into flAPI that reads flapi.yaml - the server, --validate-config, `flapi cache refresh`,
`flapi pack` - refuses the old block with the same migration message and exit code 1, before it
opens or creates a database.
"""
import os
import subprocess
import sys
import time

import pytest

from flapi_process import FlapiProcess
from otel_helpers import flapi_binary, free_port

pytestmark = [pytest.mark.standalone_server,
              pytest.mark.skipif(sys.platform == "win32", reason="POSIX process handling")]

MAIN = """\
project-name: cache-block
template:
  path: ./sqls
connections:
  src:
    properties:
      path: ./orders.csv
"""

NEW = """\
cache:
  backend: ducklake
  warmup: always
  scheduler:
    scan-interval: 1s
  ducklake:
    alias: lake
    metadata-path: ./meta.ducklake
    data-path: ./lake_files
    data-inlining-row-limit: 0   # DuckLake keeps small tables in the catalog file otherwise
"""

OLD = """\
ducklake:
  enabled: {enabled}
  alias: lake
  metadata-path: "postgres:host=db user=flapi password=hunter2"
  data-path: ./lake_files
  warmup: always
  scheduler:
    scan-interval: 1s
"""


@pytest.fixture
def project(tmp_path):
    def write(cache):
        (tmp_path / "sqls").mkdir()
        (tmp_path / "flapi.yaml").write_text(MAIN + cache)
        (tmp_path / "orders.csv").write_text("id,amount\n1,10\n2,20\n")
        (tmp_path / "sqls/orders.yaml").write_text(
            "url-path: /orders\nmethod: GET\ntemplate-source: orders.sql\nconnection: [src]\n"
            "cache:\n  enabled: true\n  table: orders\n  schema: analytics\n  template-file: orders_cache.sql\n"
            "  schedule: 1s\n")
        (tmp_path / "sqls/orders_cache.sql").write_text(
            "CREATE OR REPLACE TABLE {{cache.catalog}}.{{cache.schema}}.{{cache.table}} AS\n"
            "SELECT id, amount FROM read_csv('{{{ conn.path }}}')\n")
        (tmp_path / "sqls/orders.sql").write_text(
            "SELECT * FROM {{cache.catalog}}.{{cache.schema}}.{{cache.table}} ORDER BY id\n")
        return tmp_path
    return write


def run(cwd, *args):
    r = subprocess.run([str(flapi_binary()), *args], cwd=cwd, capture_output=True, text=True, timeout=60,
                       env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"})
    return r.returncode, r.stdout + r.stderr


ENTRY_POINTS = {
    "server": lambda: ["-c", "flapi.yaml", "-p", str(free_port())],
    "validate-config": lambda: ["-c", "flapi.yaml", "--validate-config"],
    "cache refresh": lambda: ["cache", "refresh", "-c", "flapi.yaml", "--all"],
    "pack": lambda: ["pack", "--in", ".", "--out", "../bundled"],
}


@pytest.mark.parametrize("entry", ENTRY_POINTS)
@pytest.mark.parametrize("enabled", ["true", "false"])
def test_the_old_block_is_refused_with_a_migration_message(project, entry, enabled):
    root = project(OLD.format(enabled=enabled))
    before = sorted(p.name for p in root.iterdir())
    code, output = run(root, *ENTRY_POINTS[entry]())
    assert code == 1, output
    assert "cache.ducklake" in output and "ducklake" in output, output
    if enabled == "true":
        for old, new in {"ducklake.alias": "cache.ducklake.alias", "ducklake.warmup": "cache.warmup",
                         "ducklake.metadata-path": "cache.ducklake.metadata-path",
                         "ducklake.scheduler": "cache.scheduler"}.items():
            assert f"{old} -> {new}" in output, output
    assert "hunter2" not in output, output
    assert sorted(p.name for p in root.iterdir()) == before, "a refused configuration must not leave files behind"
    assert not (root.parent / "bundled").exists()


@pytest.mark.parametrize("skip", [[], ["--skip-validation"]], ids=["validated", "skip-validation"])
def test_pack_never_bundles_a_configuration_with_the_old_block(project, skip):
    # Its catalog and data directory would not be recognised, and cached data would ship in the binary.
    # `server:` is refused as well: whatever else is wrong, the old block has to be found first.
    root = project(OLD.format(enabled="true") + "server:\n  port: 9000\n")
    (root / "lake_files").mkdir()
    (root / "lake_files/orders.parquet").write_bytes(b"cached rows")
    code, output = run(root, "pack", "--in", ".", "--out", "../bundled", *skip)
    assert code == 1, output
    assert "ducklake.data-path -> cache.ducklake.data-path" in output, output
    assert not (root.parent / "bundled").exists()


def test_pack_says_when_it_cannot_tell_what_to_leave_out(project):
    root = project(NEW.replace("warmup: always", "warmup: sometimes"))
    code, output = run(root, "pack", "--in", ".", "--out", "../bundled", "--skip-validation")
    assert code == 0, output   # --skip-validation packs a broken configuration, as documented
    assert "warning" in output and "cache.warmup" in output and "--exclude" in output, output


@pytest.mark.parametrize("broken", [
    ("  scheduler:\n    scan-interval: 1s\n", "  scheduler: false\n"),
    ("  warmup: always\n", "  warmup: [never]\n"),
    ("template:\n  path: ./sqls\n", "template: ./sqls\n"),   # any other block
], ids=["scheduler", "warmup", "template"])
def test_a_malformed_value_never_prints_the_configuration(project, broken):
    root = project(NEW.replace("./meta.ducklake", "postgres:host=db user=flapi password=hunter2"))
    config = root / "flapi.yaml"
    assert broken[0] in config.read_text()
    config.write_text(config.read_text().replace(*broken))
    for entry in ("server", "validate-config", "cache refresh"):
        code, output = run(root, *ENTRY_POINTS[entry]())
        assert code == 1, output
        assert "hunter2" not in output, f"{entry} printed the catalog password:\n{output}"


def test_a_half_finished_migration_is_refused(project):
    root = project(NEW.replace("  backend: ducklake\n", ""))
    code, output = run(root, "-c", "flapi.yaml", "--validate-config")
    assert code == 1, output
    assert "backend: ducklake" in output, output


def test_the_new_block_configures_ducklake(project):
    root = project(NEW)
    with FlapiProcess("flapi.yaml", root) as server:
        server.wait_for("/health")
        assert [r["amount"] for r in server.get("/orders").json()["data"]] == [10, 20]
        # The scheduler reads cache.scheduler: a changed source arrives without anyone asking.
        (root / "orders.csv").write_text("id,amount\n1,10\n2,20\n3,30\n")
        deadline = time.time() + 30
        while time.time() < deadline and len(server.get("/orders").json()["data"]) != 3:
            time.sleep(0.3)
        assert len(server.get("/orders").json()["data"]) == 3, server.log()[-3000:]

        shown = server.config("GET", "/project").json()
        assert shown["cache"]["backend"] == "ducklake", shown
        assert shown["cache"]["ducklake"]["alias"] == "lake", shown
        assert "ducklake" not in shown, shown
    assert (root / "meta.ducklake").exists()
    assert list((root / "lake_files").rglob("*.parquet"))


def test_the_server_reads_warmup_and_scheduler_from_the_cache_block(project):
    # Values that nothing else would produce: the schedule alone would give a scan every second.
    root = project(NEW.replace("scan-interval: 1s", "scan-interval: 3s"))
    with FlapiProcess("flapi.yaml", root) as server:
        server.wait_for("/health")
        assert "checked every 3 s (cache.scheduler.scan-interval)" in server.log(), server.log()[-3000:]
    (root / "flapi.yaml").write_text(
        MAIN + NEW.replace("warmup: always", "warmup: never").replace("    scan-interval: 1s\n", "    enabled: false\n")
        .replace("./meta.ducklake", "./other.ducklake"))
    with FlapiProcess("flapi.yaml", root) as server:
        server.wait_for("/health")
        assert "Cache scheduler off (cache.scheduler.enabled: false)" in server.log(), server.log()[-3000:]
        assert server.request("GET", "/orders", expect=503).json()["error"] == "cache_not_built"


def test_misplaced_keys_are_named(project):
    root = project("cache:\n  schedule: 6h\n  backnd: native\n")
    code, output = run(root, "-c", "flapi.yaml", "--validate-config")
    assert code == 0, output
    assert "cache.schedule" in output and "cache.backnd" in output, output
