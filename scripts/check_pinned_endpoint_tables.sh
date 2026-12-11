#!/usr/bin/env bash
# Guard: every walk over the endpoint table owns the table it walks.
#
# getEndpoints() / endpointsSnapshot() return a shared_ptr to an immutable
# table that a writer (the config service, ConfigManager::reloadEndpoints())
# replaces at any time. Under C++20,
#
#     for (const auto& ep : *cm->getEndpoints()) { ... }
#
# destroys that shared_ptr before the loop body runs: nothing owns the table
# being iterated, and a reload frees it under the loop (and under any
# `const EndpointConfig*` taken from it). Two calls for begin() and end() may
# even return two different tables. Bind the snapshot to a named variable first:
#
#     const auto endpoints = cm->getEndpoints();
#     for (const auto& ep : *endpoints) { ... }
set -euo pipefail
cd "$(dirname "$0")/.."

offenders=$( (grep -rnE 'for[[:space:]]*\([^;]*:[[:space:]]*\*[^;]*(getEndpoints|endpointsSnapshot)\(\)[[:space:]]*\)?[[:space:]]*\)' src/ \
                  --include='*.hpp' --include='*.cpp' || true
              # `const auto& eps = *cm->getEndpoints();` and `*(cm->getEndpoints())` bound by reference
              grep -rnE '&[[:space:]]*[A-Za-z_][A-Za-z0-9_]*[[:space:]]*=[[:space:]]*\*[[:space:]]*\(?[^;]*(getEndpoints|endpointsSnapshot)\(\)[[:space:]]*\)?[[:space:]]*;' src/ \
                  --include='*.hpp' --include='*.cpp' || true
              grep -rnE '(getEndpoints|endpointsSnapshot)\(\)->c?(begin|end)\(' src/ \
                  --include='*.hpp' --include='*.cpp' || true) \
            | grep -vE '^[^:]+:[0-9]+:[[:space:]]*(//|\*|/\*)' || true)

if [ -n "$offenders" ]; then
    echo "ERROR: a walk over the endpoint table that does not own the table (bind the snapshot to a variable first):" >&2
    echo "$offenders" >&2
    exit 1
fi
echo "OK: every walk over the endpoint table holds its snapshot"
