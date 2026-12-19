#include "dashboard_view.hpp"

#include <algorithm>
#include <cctype>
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

bool validateSelectionScalar(const crow::json::rvalue& val,
                             const std::string& field_path,
                             std::string& error_out) {
    if (!DashboardViewValidator::isScalarJson(val)) {
        error_out = "Parameter '" + field_path + "' must contain scalar values";
        return false;
    }
    bool ok = false;
    const std::string text = DashboardViewValidator::scalarValueToString(val, ok);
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

bool isValidDecimalFloatGrammar(const std::string& s) {
    if (s.empty()) {
        return false;
    }
    std::size_t i = 0;
    const std::size_t n = s.size();
    if (s[i] == '+' || s[i] == '-') {
        ++i;
    }
    if (i >= n) {
        return false;
    }
    // Reject hex floats (0x... / 0X...) and non-decimal prefixes.
    if (s[i] == '0' && i + 1 < n && (s[i + 1] == 'x' || s[i + 1] == 'X')) {
        return false;
    }
    bool has_digits = false;
    while (i < n && std::isdigit(static_cast<unsigned char>(s[i]))) {
        has_digits = true;
        ++i;
    }
    if (i < n && s[i] == '.') {
        ++i;
        while (i < n && std::isdigit(static_cast<unsigned char>(s[i]))) {
            has_digits = true;
            ++i;
        }
    }
    if (!has_digits) {
        return false;
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        ++i;
        if (i < n && (s[i] == '+' || s[i] == '-')) {
            ++i;
        }
        bool has_exp_digits = false;
        while (i < n && std::isdigit(static_cast<unsigned char>(s[i]))) {
            has_exp_digits = true;
            ++i;
        }
        if (!has_exp_digits) {
            return false;
        }
    }
    return i == n;
}

}  // namespace

bool DashboardViewValidator::parseStrictInteger(const std::string& s, std::int64_t& out) {
    if (s.empty()) {
        return false;
    }
    std::size_t i = 0;
    if (s[i] == '+' || s[i] == '-') {
        ++i;
    }
    if (i >= s.size()) {
        return false;
    }
    for (; i < s.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(s[i]))) {
            return false;
        }
    }
    std::size_t idx = 0;
    try {
        out = std::stoll(s, &idx, 10);
        return idx == s.size();
    } catch (...) {
        return false;
    }
}

bool DashboardViewValidator::parseStrictDouble(const std::string& s, double& out) {
    if (!isValidDecimalFloatGrammar(s)) {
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

bool DashboardViewValidator::isScalarJson(const crow::json::rvalue& val) {
    return val.t() == crow::json::type::String ||
           val.t() == crow::json::type::Number ||
           val.t() == crow::json::type::True ||
           val.t() == crow::json::type::False;
}

std::string DashboardViewValidator::scalarValueToString(const crow::json::rvalue& val, bool& ok) {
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

crow::json::wvalue NormalizedDashboardView::toJson() const {
    crow::json::wvalue out;
    out["tab"] = tab;
    crow::json::wvalue vars_obj = crow::json::wvalue::object();
    for (const auto& [k, v] : vars) {
        auto type_it = var_types.find(k);
        const std::string vtype = (type_it != var_types.end()) ? type_it->second : "string";
        if (vtype == "integer") {
            std::int64_t parsed = 0;
            if (DashboardViewValidator::parseStrictInteger(v, parsed)) {
                vars_obj[k] = parsed;
            } else {
                vars_obj[k] = v;
            }
        } else if (vtype == "number") {
            double parsed = 0.0;
            if (DashboardViewValidator::parseStrictDouble(v, parsed)) {
                vars_obj[k] = parsed;
            } else {
                vars_obj[k] = v;
            }
        } else if (vtype == "boolean") {
            if (v == "true" || v == "false") {
                vars_obj[k] = (v == "true");
            } else {
                vars_obj[k] = v;
            }
        } else {
            vars_obj[k] = v;
        }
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
        normalized.var_types[v.name] = v.type.empty() ? "string" : v.type;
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
            if (vstr.size() > kMaxVarValueBytes) {
                return makeViewError("Variable '" + vname + "' exceeds maximum length (" +
                                     std::to_string(kMaxVarValueBytes) + " bytes)");
            }
            const auto& def = def_it->second;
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
            if (!def.options.empty()) {
                bool matched = std::find(def.options.begin(), def.options.end(), vstr) != def.options.end();
                if (!matched && def.type == "integer") {
                    std::int64_t v_int = 0;
                    if (parseStrictInteger(vstr, v_int)) {
                        for (const auto& opt : def.options) {
                            std::int64_t o_int = 0;
                            if (parseStrictInteger(opt, o_int) && o_int == v_int) {
                                matched = true;
                                break;
                            }
                        }
                    }
                } else if (!matched && def.type == "number") {
                    double v_num = 0.0;
                    if (parseStrictDouble(vstr, v_num)) {
                        for (const auto& opt : def.options) {
                            double o_num = 0.0;
                            if (parseStrictDouble(opt, o_num) && o_num == v_num) {
                                matched = true;
                                break;
                            }
                        }
                    }
                }
                if (!matched) {
                    return makeViewError("Invalid value for variable '" + vname + "': not in declared options");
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
