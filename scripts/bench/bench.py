#!/usr/bin/env python3
"""Black-box benchmark of a flapi binary: latency, throughput, startup and memory.

    scripts/bench/bench.py --binary build/release/flapi --out /tmp/new.json [--quick]
    scripts/bench/bench.py --binary build/release/flapi --out /tmp/c.json --cache ducklake
    scripts/bench/compare.py old.json new.json        # exits 1 past a threshold

`--cache` measures cached endpoints instead: reads from a full-refresh cache at rest and while it is
being rebuilt, and how long full and merge refreshes take. The project is written in the dialect the
binary understands, so a released binary and the current one can be compared.

Pure standard library, real HTTP against a real server. Run one benchmark at a time
on an idle machine; the harness takes the median of --runs runs per scenario.
"""
import argparse
import http.client
import json
import os
import shutil
import signal
import socket
import statistics
import subprocess
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "test" / "integration"))
from cache_dialect import cache_block  # noqa: E402

ENDPOINTS = 50
ROWS = 2_000_000
CACHE_ROWS = 1_000_000
MERGE_ROWS = 20_000         # rows each merge refresh changes
TOKEN = "bench-token"


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def write_project(root: Path, endpoints: int, with_init: bool):
    (root / "sqls").mkdir(parents=True, exist_ok=True)
    (root / "data").mkdir(exist_ok=True)
    init = ""
    if with_init:
        init = (
            "    init: |\n"
            f"      COPY (SELECT i AS id, i % 1000 AS grp, (i * 7919) % 100003 AS val, "
            f"'name_' || (i % 5000) AS name FROM range({ROWS}) t(i)) "
            "TO 'data/big.parquet' (FORMAT parquet);\n"
        )
    (root / "flapi.yaml").write_text(
        "project-name: bench\n"
        "template:\n  path: ./sqls\n"
        "connections:\n  big:\n" + init +
        "    properties:\n      path: ./data/big.parquet\n"
        "duckdb:\n  db_path: ./bench.db\n"
        "log-level: warning\n"
    )
    if with_init:
        return
    for i in range(endpoints):
        (root / "sqls" / f"ep{i}.yaml").write_text(
            f"url-path: /ep{i}\nmethod: GET\ntemplate-source: ep{i}.sql\nconnection: [big]\n"
            "request:\n  - field-name: n\n    field-in: query\n    required: false\n"
            "    validators:\n      - type: int\n        min: 0\n        max: 1000000\n"
        )
        (root / "sqls" / f"ep{i}.sql").write_text("SELECT {{{ params.n }}}::INT + %d AS v" % i if False else
                                                   "SELECT 1 AS v")
    scenarios = {
        "scan": "SELECT grp, count(*) AS c, avg(val) AS a FROM read_parquet('{{{ conn.path }}}') "
                "WHERE grp < 50 GROUP BY grp ORDER BY grp",
        "paged": "SELECT id, name, val FROM read_parquet('{{{ conn.path }}}') WHERE grp = 7",
        "point": "SELECT id, name, val FROM read_parquet('{{{ conn.path }}}') WHERE id = 123456",
    }
    for name, sql in scenarios.items():
        (root / "sqls" / f"{name}.yaml").write_text(
            f"url-path: /{name}\nmethod: GET\ntemplate-source: {name}.sql\nconnection: [big]\n"
        )
        (root / "sqls" / f"{name}.sql").write_text(sql)


TARGET = "{{cache.catalog}}.{{cache.schema}}.{{cache.table}}"
CACHED_READS = {
    "cached_scan": "SELECT grp, count(*) AS c, avg(val) AS a FROM %s WHERE grp < 50 GROUP BY grp ORDER BY grp",
    "cached_paged": "SELECT id, name, val FROM %s WHERE grp = 7 ORDER BY id",
    "cached_point": "SELECT id, name, val FROM %s WHERE id = 123456",
}


def write_cache_project(root: Path, binary, backend, db_path):
    """Three reads of one full-refresh cache of CACHE_ROWS rows, and one merge cache."""
    ducklake = {"alias": "cache", "metadata-path": "./cache.ducklake", "data-path": "./cache_data"}
    db = f"duckdb:\n  db_path: '{db_path}'\n" if db_path else ""
    (root / "flapi.yaml").write_text(
        "project-name: bench\ntemplate:\n  path: ./sqls\n"
        "connections:\n  big:\n    properties:\n      path: ./data/big.parquet\n"
        + db + "log-level: warning\n"
        + cache_block(binary, backend, warmup="never", ducklake=ducklake if backend == "ducklake" else None))
    for old in (root / "sqls").iterdir():
        old.unlink()
    source = f"SELECT id, grp, val, name FROM read_parquet('{{{{{{ conn.path }}}}}}') WHERE id < {CACHE_ROWS}"
    (root / "sqls" / "full_cache.sql").write_text(f"CREATE OR REPLACE TABLE {TARGET} AS\n{source}\n")
    # Every refresh rewrites the same MERGE_ROWS rows with a new value, as an upstream update would.
    (root / "sqls" / "merge_cache.sql").write_text(
        "{{^cache.previousSnapshotTimestamp}}\n"
        f"CREATE OR REPLACE TABLE {TARGET} AS {source};\n"
        "{{/cache.previousSnapshotTimestamp}}\n{{#cache.previousSnapshotTimestamp}}\n"
        f"MERGE INTO {TARGET} AS t USING (SELECT id, grp, (random() * 1000)::BIGINT AS val, name "
        f"FROM ({source}) WHERE id < {MERGE_ROWS}) AS s ON t.id = s.id\n"
        "WHEN MATCHED THEN UPDATE SET val = s.val;\n{{/cache.previousSnapshotTimestamp}}\n")
    cache = "cache:\n  enabled: true\n  table: {t}\n  template-file: {f}\n"
    for name, sql in CACHED_READS.items():
        (root / "sqls" / f"{name}.yaml").write_text(
            f"url-path: /{name}\nmethod: GET\ntemplate-source: {name}.sql\nconnection: [big]\n"
            + cache.format(t=name, f="full_cache.sql"))
        (root / "sqls" / f"{name}.sql").write_text(sql % TARGET)
    (root / "sqls" / "merged.yaml").write_text(
        "url-path: /merged\nmethod: GET\ntemplate-source: merged.sql\nconnection: [big]\n"
        + cache.format(t="merged", f="merge_cache.sql")
        + "  primary-key: [id]\n  cursor:\n    column: id\n    type: bigint\n")
    (root / "sqls" / "merged.sql").write_text(f"SELECT id, val FROM {TARGET} WHERE id = 7")


def refresh_ms(port, slug):
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=300)
    t = time.perf_counter()
    c.request("POST", f"/api/v1/_config/endpoints/-{slug}/cache/refresh",
              headers={"Authorization": f"Bearer {TOKEN}", "Content-Length": "0"})
    r = c.getresponse()
    body = r.read()
    if r.status != 200:
        raise SystemExit(f"refresh of {slug}: {r.status} {body[:500]!r}")
    return (time.perf_counter() - t) * 1000


def disk_bytes(root: Path):
    """The cache on disk: DuckLake catalog and data files, or the database file."""
    skip = {root / "data", root / "sqls"}
    return sum(f.stat().st_size for d in root.iterdir() if d not in skip
               for f in ([d] if d.is_file() else d.rglob("*")) if f.is_file())


def bench_cache(binary, work, backend, db_path, runs, secs, refreshes):
    result = {"cache": backend, "db_path": db_path, "scenarios": {}, "refresh_ms": {}}
    write_cache_project(work, binary, backend, db_path)
    port = free_port()
    proc, _ = start(binary, work, port, config_service=True)
    PID[0] = proc.pid
    try:
        for name in (*CACHED_READS, "merged"):
            result["refresh_ms"][f"first_{name}"] = refresh_ms(port, name)
        for name in CACHED_READS:
            load(port, f"/{name}", 1, 1)
            for conc in (1, 8, 64):
                result["scenarios"][f"{name}@{conc}"] = median_of(
                    [load(port, f"/{name}", conc, secs) for _ in range(runs)])
        for slug, key in (("cached_paged", "full"), ("merged", "merge")):
            took = [refresh_ms(port, slug) for _ in range(refreshes)]
            result["refresh_ms"][key] = statistics.median(took)
        # Reads while the same table is rebuilt over and over.
        done, took = threading.Event(), []

        def rebuild():
            while not done.is_set():
                took.append(refresh_ms(port, "cached_paged"))

        t = threading.Thread(target=rebuild)
        t.start()
        result["scenarios"]["cached_paged_during_refresh@8"] = load(port, "/cached_paged", 8, secs * runs)
        done.set()
        t.join()
        result["refresh_ms"]["full_under_load"] = statistics.median(took)
        time.sleep(2)
        result["after_load"] = proc_info(proc.pid)
        result["disk_bytes"] = disk_bytes(work)
    finally:
        stop(proc)
    return result


def rss_kb(pid):
    try:
        for line in Path(f"/proc/{pid}/status").read_text().splitlines():
            if line.startswith("VmRSS:"):
                return int(line.split()[1])
    except OSError:
        pass
    return 0


def proc_info(pid):
    info = {"rss_kb": rss_kb(pid)}
    try:
        info["fds"] = len(os.listdir(f"/proc/{pid}/fd"))
        info["threads"] = len(os.listdir(f"/proc/{pid}/task"))
        for line in Path(f"/proc/{pid}/status").read_text().splitlines():
            if line.startswith("VmHWM:"):
                info["hwm_kb"] = int(line.split()[1])
    except OSError:
        pass
    return info


def start(binary, root, port, config_service=False):
    env = dict(os.environ, FLAPI_EXTENSION_DIRECTORY=os.environ.get("FLAPI_EXTENSION_DIRECTORY", str(Path.home() / ".duckdb/extensions")))
    t0 = time.time()
    extra = ["--config-service", "--config-service-token", TOKEN] if config_service else []
    proc = subprocess.Popen([binary, "-c", str(root / "flapi.yaml"), "--port", str(port), *extra],
                            cwd=root, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
    deadline = t0 + 300
    while time.time() < deadline:
        if proc.poll() is not None:
            raise SystemExit("flapi exited during startup")
        try:
            c = http.client.HTTPConnection("127.0.0.1", port, timeout=2)
            c.request("GET", "/health/live")
            if c.getresponse().status == 200:
                return proc, time.time() - t0
        except OSError:
            time.sleep(0.05)
    raise SystemExit("startup timeout")


def stop(proc):
    proc.send_signal(signal.SIGTERM)
    try:
        proc.wait(20)
    except subprocess.TimeoutExpired:
        proc.kill()


def load(port, path, conc, seconds):
    lat, errors = [], [0]
    lock = threading.Lock()
    stop_at = time.time() + seconds

    def worker():
        mine = []
        c = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
        while time.time() < stop_at:
            t = time.perf_counter()
            try:
                c.request("GET", path)
                r = c.getresponse()
                r.read()
                if r.status >= 500:
                    with lock:
                        errors[0] += 1
            except OSError:
                with lock:
                    errors[0] += 1
                c = http.client.HTTPConnection("127.0.0.1", port, timeout=30)
            mine.append((time.perf_counter() - t) * 1000)
        with lock:
            lat.extend(mine)

    threads = [threading.Thread(target=worker) for _ in range(conc)]
    t0 = time.time()
    for t in threads:
        t.start()
    peak = [0]

    def sampler():
        while any(t.is_alive() for t in threads):
            peak[0] = max(peak[0], rss_kb(PID[0]))
            time.sleep(0.2)

    s = threading.Thread(target=sampler)
    s.start()
    for t in threads:
        t.join()
    s.join()
    wall = time.time() - t0
    lat.sort()
    q = lambda p: lat[min(len(lat) - 1, int(len(lat) * p))] if lat else None
    return {"requests": len(lat), "rps": len(lat) / wall, "p50_ms": q(0.50), "p95_ms": q(0.95),
            "p99_ms": q(0.99), "errors": errors[0], "peak_rss_kb": peak[0]}


PID = [0]


def median_of(runs):
    out = {}
    for k in runs[0]:
        vals = [r[k] for r in runs if r[k] is not None]
        out[k] = statistics.median(vals) if vals else None
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--quick", action="store_true")
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--seconds", type=float, default=5)
    ap.add_argument("--cache", choices=["ducklake", "native"], help="measure cached endpoints on this backend")
    ap.add_argument("--db-path", default="./bench.db", help="duckdb.db_path with --cache ('' = the binary's default)")
    ap.add_argument("--refreshes", type=int, default=15)
    a = ap.parse_args()
    runs, secs = (1, 2) if a.quick else (a.runs, a.seconds)
    binary = str(Path(a.binary).resolve())
    work = Path(tempfile.mkdtemp(prefix="flapi-bench-"))
    result = {"binary": binary, "endpoints": ENDPOINTS, "rows": ROWS, "scenarios": {}}
    try:
        # generate the dataset once with a throwaway server (init runs COPY)
        write_project(work, 0, True)
        port = free_port()
        proc, _ = start(binary, work, port)
        stop(proc)
        shutil.rmtree(work / "bench.db", ignore_errors=True)
        (work / "bench.db").unlink(missing_ok=True)
        if a.cache:
            result = {"binary": binary, "rows": CACHE_ROWS,
                      **bench_cache(binary, work, a.cache, a.db_path, runs, secs, 3 if a.quick else a.refreshes)}
            return report(a.out, result)
        write_project(work, ENDPOINTS, False)

        startups, idle = [], []
        for _ in range(runs):
            port = free_port()
            proc, t = start(binary, work, port)
            PID[0] = proc.pid
            time.sleep(1)
            startups.append(t)
            idle.append(rss_kb(proc.pid))
            stop(proc)
        result["startup_s"] = statistics.median(startups)
        result["idle_rss_kb"] = statistics.median(idle)

        port = free_port()
        proc, _ = start(binary, work, port)
        PID[0] = proc.pid
        for path in ("/ep0", "/scan", "/paged", "/point"):  # warm up (extensions, page cache)
            load(port, path, 1, 1)
        for path in ("/ep0", "/scan", "/paged", "/point"):
            for conc in (1, 8, 64):
                rs = [load(port, path, conc, secs) for _ in range(runs)]
                result["scenarios"][f"{path[1:]}@{conc}"] = median_of(rs)
        time.sleep(2)
        result["after_load"] = proc_info(proc.pid)
        stop(proc)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    report(a.out, result)


def report(out, result):
    Path(out).write_text(json.dumps(result, indent=2))
    print(json.dumps({k: v for k, v in result.items() if k != "scenarios"}, indent=2))
    for k, v in result["scenarios"].items():
        print(f"{k:30s} rps={v['rps']:9.1f} p50={v['p50_ms']:.2f} p95={v['p95_ms']:.2f} p99={v['p99_ms']:.2f} err={v['errors']:.0f} peak_rss={v['peak_rss_kb']/1024:.0f}MB")


if __name__ == "__main__":
    main()
