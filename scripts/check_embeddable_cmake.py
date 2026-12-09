#!/usr/bin/env python3
"""flapi can be embedded with add_subdirectory() (erpl-gateway does, to link flapi-lib and its DuckDB).

CMAKE_SOURCE_DIR and CMAKE_BINARY_DIR are the *top-level* project's directories and cannot be
shadowed by a parent (CMake resolves them specially), so flapi's own CMakeLists must address its tree
through CMAKE_CURRENT_SOURCE_DIR / CMAKE_CURRENT_BINARY_DIR. Standalone, both pairs are equal.

    scripts/check_embeddable_cmake.py      # exit 1 and list offending lines
"""
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
FILES = [ROOT / "CMakeLists.txt", *sorted((ROOT / "cmake").glob("*.cmake"))]
PATTERN = re.compile(r"\$\{CMAKE_(SOURCE|BINARY)_DIR\}")

bad = []
for f in FILES:
    for n, line in enumerate(f.read_text().splitlines(), 1):
        code = line.split("#", 1)[0]
        if PATTERN.search(code):
            bad.append(f"{f.relative_to(ROOT)}:{n}: {line.strip()}")
if bad:
    print("flapi addresses its tree as the top-level project's (breaks add_subdirectory embedding):")
    print("\n".join("  " + b for b in bad))
    print("use CMAKE_CURRENT_SOURCE_DIR / CMAKE_CURRENT_BINARY_DIR instead")
    sys.exit(1)
print(f"ok: {len(FILES)} CMake files address flapi's tree through CMAKE_CURRENT_*_DIR")
