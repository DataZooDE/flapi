#include "dashboard_view.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <set>

namespace flapi {

namespace {

DashboardViewValidationResult makeViewError(const std::string& message) {
    DashboardViewValidationResult res;
    res.valid = false;
    res.error_code = -32602;
    res.http_status = 400;
    res.error_message = message;
    return res;
}

bool parseStrictInteger(const std::string& s, std::int64_t& out) {
    if (s.empty()) {
        return false;
    }
    std::size_t idx = 0;
    try {
        out = std::stoll(s, &idx, 10);
        return idx == s.size();
    } catch (...) {
        return false;
    }
}

bool parseStrictDouble(const std::string& s, double& out) {
    if (s.empty()) {
        return false;
    }
    std::size_t idx = 0;
    try {
        out = std::stod(s, &idx);
        return idx == s.size() && std::isfinite(out);
    } catch (...) {
        return false;
    }
}

bool isScalarJson(const crow::json::rvalue& val) {
    return val.t() == crow::json::type::String ||
           val.t() == crow::json::type::Number ||
           val.t() == crow::json::type::True ||
           val.t() == crow::json::type::False;
}

std::string scalarValueToString(const crow::json::rvalue& val, bool& ok) {
    ok = true;
    switch (val.t()) {
        case crow::json::type::String:
            return std::string(val.s());
        case crow::json::type::Number:
            return static_cast<std::string>(val);
        case crow::json::type::True:
            return "true";
        case crow::json::type::False:
            return "false";
        default:
            ok = false;
            return "";
    }
}

bool validateSelectionScalar(const crow::json::rvalue& val,
                             const std::string& field_path,
                             std::string& error_out) {
    if (!isScalarJson(val)) {
        error_out = "Parameter '" + field_path + "' must contain scalar values";
        return false;
    }
    bool ok = false;
    const std::string text = scalarValueToString(val, ok);
    if (!ok || text.size() > DashboardViewValidator::kMaxSelectionScalarBytes) {
        error_out = "Parameter '" + field_path + "' exceeds maximum scalar size";
        return false;
    }
    return true;
}

bool validateSelectionObject(const DashboardConfig& dashboard,
                             const crow::json::rvalue& sel,
                             std::string& selection_json_out,
                             std::string& error_out) {
    if (sel.t() == crow::json::type::Null) {
        selection_json_out = "{}";
        return true;
    }
    if (sel.t() != crow::json::type::Object) {
        error_out = "Parameter 'view.selection' must be an object";
        return false;
    }

    static const std::set<std::string> kAllowedSelectionKeys = {
        "panel", "column", "values", "range"
    };

    crow::json::wvalue normalized = crow::json::wvalue::object();
    for (const auto& child : sel) {
        const std::string key(child.key());
        if (kAllowedSelectionKeys.find(key) == kAllowedSelectionKeys.end()) {
            error_out = "Unknown 'view.selection' field '" + key + "'";
            return false;
        }
        if (child.t() == crow::json::type::Null) {
            continue;
        }
        if (key == "panel") {
            if (child.t() != crow::json::type::String) {
                error_out = "Parameter 'view.selection.panel' must be a string";
                return false;
            }
            const std::string panel_name(child.s());
            if (panel_name.empty() || !dashboard.plan.findPanel(panel_name)) {
                error_out = "Unknown panel '" + panel_name + "' in 'view.selection.panel'";
                return false;
            }
            normalized["panel"] = panel_name;
        } else if (key == "column") {
            if (child.t() != crow::json::type::String) {
                error_out = "Parameter 'view.selection.column' must be a string";
                return false;
            }
            const std::string col(child.s());
            if (col.empty() || col.size() > 128) {
                error_out = "Parameter 'view.selection.column' must be 1..128 characters";
                return false;
            }
            normalized["column"] = col;
        } else if (key == "values") {
            if (child.t() != crow::json::type::List) {
                error_out = "Parameter 'view.selection.values' must be an array";
                return false;
            }
            if (child.size() > DashboardViewValidator::kMaxSelectionValues) {
                error_out = "Parameter 'view.selection' values exceed maximum item count";
                return false;
            }
            crow::json::wvalue vals = crow::json::wvalue::list();
            for (std::size_t i = 0; i < child.size(); ++i) {
                if (!validateSelectionScalar(child[i], "view.selection.values", error_out)) {
                    return false;
                }
                vals[i] = crow::json::wvalue(child[i]);
            }
            normalized["values"] = std::move(vals);
        } else if (key == "range") {
            if (child.t() == crow::json::type::List) {
                if (child.size() != 2) {
                    error_out = "Parameter 'view.selection.range' array must contain 2 bounds";
                    return false;
                }
                crow::json::wvalue arr = crow::json::wvalue::list();
                for (std::size_t i = 0; i < 2; ++i) {
                    if (!validateSelectionScalar(child[i], "view.selection.range", error_out)) {
                        return false;
                    }
                    arr[i] = crow::json::wvalue(child[i]);
                }
                normalized["range"] = std::move(arr);
            } else if (child.t() == crow::json::type::Object) {
                static const std::set<std::string> kAllowedRangeKeys = {"min", "max"};
                crow::json::wvalue robj = crow::json::wvalue::object();
                for (const auto& rc : child) {
                    const std::string rkey(rc.key());
                    if (kAllowedRangeKeys.find(rkey) == kAllowedRangeKeys.end()) {
                        error_out = "Unknown 'view.selection.range' field '" + rkey + "'";
                        return false;
                    }
                    if (!validateSelectionScalar(rc, "view.selection.range." + rkey, error_out)) {
                        return false;
                    }
                    robj[rkey] = crow::json::wvalue(rc);
                }
                normalized["range"] = std::move(robj);
            } else {
                error_out = "Parameter 'view.selection.range' must be an object or 2-element array";
                return false;
            }
        }
    }

    const std::string dumped = normalized.dump();
    if (dumped.size() > DashboardViewValidator::kMaxSelectionBytes) {
        error_out = "Parameter 'view.selection' exceeds maximum payload size";
        return false;
    }
    selection_json_out = dumped;
    return true;
}

}  // namespace

crow::json::wvalue NormalizedDashboardView::toJson() const {
    crow::json::wvalue out;
    out["tab"] = tab;
    crow::json::wvalue vars_obj = crow::json::wvalue::object();
    for (const auto& [k, v] : vars) {
        vars_obj[k] = v;
    }
    out["vars"] = std::move(vars_obj);
    auto sel = crow::json::load(selection_json);
    out["selection"] = (sel && sel.t() == crow::json::type::Object)
                           ? crow::json::wvalue(sel)
                           : crow::json::wvalue::object();
    return out;
}

DashboardViewValidationResult DashboardViewValidator::validateAndNormalize(
    const DashboardConfig& dashboard,
    const crow::json::rvalue* maybe_view,
    bool require_view) {
    if (!dashboard.planned) {
        DashboardViewValidationResult err;
        err.valid = false;
        err.error_code = -32603;
        err.http_status = 500;
        err.error_message = "Dashboard '" + dashboard.id + "' has not been planned";
        return err;
    }

    NormalizedDashboardView normalized;
    if (!dashboard.plan.tabs.empty()) {
        normalized.tab = dashboard.plan.tabs.front().id;
    }

    const auto allowed_vars = dashboard.effectiveVars();
    std::map<std::string, DashboardVarDef> var_defs;
    for (const auto& v : allowed_vars) {
        var_defs.emplace(v.name, v);
        if (v.has_default) {
            normalized.vars[v.name] = v.default_value;
        }
    }

    if (maybe_view == nullptr || maybe_view->t() == crow::json::type::Null) {
        if (require_view) {
            return makeViewError("Missing required 'view' parameter");
        }
        DashboardViewValidationResult ok;
        ok.valid = true;
        ok.view = std::move(normalized);
        return ok;
    }

    const auto& view = *maybe_view;
    if (view.t() != crow::json::type::Object) {
        return makeViewError("Parameter 'view' must be an object");
    }
    if (view.has("sql")) {
        return makeViewError("Raw 'sql' arguments are not permitted in 'view'");
    }
    static const std::set<std::string> kAllowedViewKeys = {"tab", "vars", "selection"};
    for (const auto& child : view) {
        const std::string key(child.key());
        if (kAllowedViewKeys.find(key) == kAllowedViewKeys.end()) {
            return makeViewError("Unknown 'view' field '" + key + "'");
        }
    }

    if (view.has("tab") && view["tab"].t() != crow::json::type::Null) {
        if (view["tab"].t() != crow::json::type::String) {
            return makeViewError("Parameter 'view.tab' must be a string");
        }
        const std::string tab_id(view["tab"].s());
        if (!tab_id.empty()) {
            if (!dashboard.plan.hasTab(tab_id)) {
                return makeViewError("Unknown tab '" + tab_id + "' in dashboard '" + dashboard.id + "'");
            }
            normalized.tab = tab_id;
        }
    }

    if (view.has("selection")) {
        std::string sel_err;
        if (!validateSelectionObject(dashboard, view["selection"], normalized.selection_json, sel_err)) {
            return makeViewError(sel_err);
        }
    }

    if (view.has("vars") && view["vars"].t() != crow::json::type::Null) {
        const auto& vars_obj = view["vars"];
        if (vars_obj.t() != crow::json::type::Object) {
            return makeViewError("Parameter 'view.vars' must be an object");
        }
        for (const auto& child : vars_obj) {
            const std::string vname(child.key());
            auto def_it = var_defs.find(vname);
            if (def_it == var_defs.end()) {
                return makeViewError("Unknown or disallowed variable '" + vname + "' for dashboard '" +
                                     dashboard.id + "'");
            }
            bool scalar_ok = false;
            const std::string vstr = scalarValueToString(child, scalar_ok);
            if (!scalar_ok) {
                return makeViewError("Variable '" + vname + "' value must be a scalar");
            }
            const auto& def = def_it->second;
            if (!def.options.empty()) {
                if (std::find(def.options.begin(), def.options.end(), vstr) == def.options.end()) {
                    return makeViewError("Invalid value for variable '" + vname + "': not in declared options");
                }
            } else {
                if (def.type == "integer") {
                    std::int64_t parsed = 0;
                    if (!parseStrictInteger(vstr, parsed)) {
                        return makeViewError("Variable '" + vname + "' must be an integer");
                    }
                } else if (def.type == "number") {
                    double parsed = 0.0;
                    if (!parseStrictDouble(vstr, parsed)) {
                        return makeViewError("Variable '" + vname + "' must be a number");
                    }
                } else if (def.type == "boolean" && vstr != "true" && vstr != "false") {
                    return makeViewError("Variable '" + vname + "' must be a boolean");
                }
            }
            normalized.vars[vname] = vstr;
        }
    }

    DashboardViewValidationResult ok;
    ok.valid = true;
    ok.view = std::move(normalized);
    return ok;
}

}  // namespace flapi
