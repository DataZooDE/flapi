#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace flapi {

/// One reason an endpoint set was refused: the file it is about (empty when the
/// problem is not one file's, e.g. a missing template directory) and what is wrong.
struct EndpointLoadProblem {
    std::string file;
    std::string message;
    /// `file` relative to template.path ("pack_a/tools.yaml"); empty with `file`.
    std::string relative_file;
};

/// What ConfigManager::reloadEndpoints() / flapi::Embedder::reloadEndpoints() did.
///
/// `ok` false: the new set was refused and NOTHING changed - the endpoints that
/// were served before are served still. `errors` names every problem found, not
/// just the first. `outcome` says why: Invalid (the files are wrong; reloading
/// again changes nothing until they are fixed) or Conflict (another writer
/// changed the table meanwhile; the files may be fine - but a retry replaces
/// that writer's in-memory change with the files).
///
/// `ok` true: the new set is published. `added` and `removed` list the
/// EndpointKey() ("GET /orders", or the MCP name) of every endpoint that came or
/// went; an endpoint in both sets (it may have changed) is in neither.
struct EndpointsReloadResult {
    enum class Outcome {
        /// The new set is served (`ok` true).
        Published,
        /// The set under template.path is not valid; fix the files, then reload.
        Invalid,
        /// Another writer (the config service, the MCP config tools) changed the
        /// endpoint table while the new set was built. A retry may succeed, and
        /// then reverts that change unless it was written to a file.
        Conflict,
    };
    Outcome outcome = Outcome::Invalid;
    bool ok = false;
    std::vector<EndpointLoadProblem> errors;
    /// Non-fatal findings, each prefixed with its file.
    std::vector<std::string> warnings;
    std::vector<std::string> added;
    std::vector<std::string> removed;
    /// Endpoints in the published set (ok) or in the set still served (not ok).
    std::size_t endpoint_count = 0;
};

}  // namespace flapi
