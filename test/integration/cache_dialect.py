"""The cache settings of flapi.yaml, written for the binary that is going to read them (#321).

Not a test module. Up to v26.12.20.1 the cache is configured by a top-level ``ducklake:`` block and
DuckLake is the only place a cache can live. Later builds have one top-level ``cache:`` block with
``backend: native | ducklake`` and refuse the old one. Suites that run the released binary next to
the current one (differential, upgrade, load) need the same project in both dialects.

Standard library only: scripts/bench/bench.py uses it too.
"""
import functools
import os
import pathlib
import subprocess
import tempfile

OLD, NEW = "ducklake:", "cache:"

_PROBE = """\
project-name: dialect-probe
template:
  path: ./sqls
connections:
  c:
    properties: {}
ducklake:
  enabled: false
"""


@functools.lru_cache(maxsize=None)
def _probe(binary, _mtime):
    with tempfile.TemporaryDirectory(prefix="flapi_dialect_") as root:
        os.mkdir(os.path.join(root, "sqls"))
        pathlib.Path(root, "flapi.yaml").write_text(_PROBE)
        r = subprocess.run([binary, "-c", "flapi.yaml", "--validate-config"], cwd=root, timeout=60,
                           capture_output=True, text=True,
                           env={**os.environ, "DATAZOO_DISABLE_TELEMETRY": "1"})
    if r.returncode == 0:
        return OLD
    output = r.stdout + r.stderr
    # Any other refusal is a broken probe, not an answer.
    assert "cache.ducklake" in output, f"{binary} refused the dialect probe:\n{output[-2000:]}"
    return NEW


def dialect(binary):
    """OLD or NEW: which top-level block this binary configures its cache with."""
    path = str(pathlib.Path(binary).resolve())
    return _probe(path, os.path.getmtime(path))


def _yaml(settings, indent):
    lines = []
    for key, value in settings.items():
        if isinstance(value, dict):
            lines += [f"{' ' * indent}{key}:"] + _yaml(value, indent + 2)
        else:
            text = str(value).lower() if isinstance(value, bool) else str(value)
            lines.append(f"{' ' * indent}{key}: {text}")
    return lines


def cache_block(binary, backend="ducklake", *, warmup=None, scheduler=None, ducklake=None):
    """The cache settings as YAML text. ``ducklake`` holds alias, metadata-path, data-path, ..."""
    shared = {k: v for k, v in (("warmup", warmup), ("scheduler", scheduler)) if v is not None}
    if dialect(binary) == OLD:
        if backend != "ducklake":
            raise ValueError(f"{binary} has no {backend} cache backend")
        block = {"ducklake": {"enabled": True, **(ducklake or {}), **shared}}
    else:
        block = {"cache": {"backend": backend, **shared}}
        if backend == "ducklake":
            block["cache"]["ducklake"] = dict(ducklake or {})
    return "\n".join(_yaml(block, 0)) + "\n"
