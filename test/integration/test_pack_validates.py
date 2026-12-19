"""`flapi pack` refuses an invalid config and writes nothing (#162)."""

from contextlib import contextmanager
import glob
import os
import shutil
import subprocess
import tempfile

from otel_helpers import flapi_binary

GOOD = ("project-name: p\nproject-description: d\ntemplate:\n  path: ./sqls\n"
        "connections:\n  inmem:\n    properties:\n      database: ':memory:'\n")


@contextmanager
def _pack(config, *extra):
    tmp = tempfile.mkdtemp(prefix="flapi_packval_")
    try:
        src = os.path.join(tmp, "in")
        os.makedirs(os.path.join(src, "sqls"))
        if config is not None:
            with open(os.path.join(src, "flapi.yaml"), "w") as f:
                f.write(config)
        out = os.path.join(tmp, "out.bin")
        r = subprocess.run([flapi_binary(), "pack", "--in", src, "--out", out, *extra],
                           capture_output=True, text=True, timeout=120)
        yield r.returncode, r.stdout + r.stderr, out
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def test_valid_config_packs():
    with _pack(GOOD) as (code, out, path):
        assert code == 0, out
        assert os.path.exists(path)


def test_invalid_config_is_refused_and_writes_no_file():
    with _pack(GOOD + "server:\n  port: 9000\n") as (code, out, path):
        assert code != 0, out
        assert "server:" in out and "refusing" in out, out
        assert not os.path.exists(path), "a bundle was written for an invalid config"


def test_skip_validation_packs_anyway():
    with _pack(GOOD + "server:\n  port: 9000\n", "--skip-validation") as (code, out, path):
        assert code == 0, out
        assert os.path.exists(path)


def test_pack_leaves_no_temp_dirs():
    temp_root = tempfile.gettempdir()
    before = set(glob.glob(os.path.join(temp_root, "flapi_packval_*")))
    with _pack(GOOD) as (code, out, path):
        assert code == 0, out
        assert os.path.exists(path)
    after = set(glob.glob(os.path.join(temp_root, "flapi_packval_*")))
    leaked = after - before
    assert not leaked, f"Leaked flapi_packval_* temp directories: {leaked}"
