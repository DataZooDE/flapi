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
/// just the first.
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
        /// Another writer changed the endpoint table while the new set was built.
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
