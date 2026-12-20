#pragma once

#include <crow/json.h>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>

#include "dashboard_config.hpp"

namespace flapi {

struct NormalizedDashboardView {
    std::string tab;
    std::map<std::string, std::string> vars;
    std::map<std::string, std::string> var_types;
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
    static constexpr std::size_t kMaxVarValueBytes = 1024;

    static DashboardViewValidationResult validateAndNormalize(
        const DashboardConfig& dashboard,
        const crow::json::rvalue* maybe_view,
        bool require_view = false);

    static bool parseStrictInteger(const std::string& s, std::int64_t& out);
    static bool parseStrictDouble(const std::string& s, double& out);
    static bool isScalarJson(const crow::json::rvalue& val);
    static std::string scalarValueToString(const crow::json::rvalue& val, bool& ok);
};

}  // namespace flapi
