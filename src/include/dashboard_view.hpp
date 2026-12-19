#pragma once

#include <crow/json.h>
#include <cstddef>
#include <map>
#include <string>

#include "dashboard_config.hpp"

namespace flapi {

struct NormalizedDashboardView {
    std::string tab;
    std::map<std::string, std::string> vars;
    std::string selection_json = "{}";

    crow::json::wvalue toJson() const;
};

struct DashboardViewValidationResult {
    bool valid = false;
    int error_code = 0;
    int http_status = 200;
    std::string error_message;
    NormalizedDashboardView view;
};

/// Validates and normalizes stateless dashboard views `{tab, vars, selection}`.
/// All errors carry JSON-RPC code -32602 and HTTP 400 naming the offending field.
class DashboardViewValidator {
public:
    static constexpr std::size_t kMaxSelectionBytes = 4096;
    static constexpr std::size_t kMaxSelectionValues = 64;
    static constexpr std::size_t kMaxSelectionScalarBytes = 256;

    static DashboardViewValidationResult validateAndNormalize(
        const DashboardConfig& dashboard,
        const crow::json::rvalue* maybe_view,
        bool require_view = false);
};

}  // namespace flapi
