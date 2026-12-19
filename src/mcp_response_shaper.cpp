#include "mcp_response_shaper.hpp"

#include <algorithm>
#include <crow/json.h>
#include <set>

namespace flapi {

namespace {

bool isRedacted(const std::set<std::string>& names, const std::string& key) {
    return names.find(key) != names.end();
}

void appendJsonString(const std::string& str, std::string& out) {
    out += '"';
    for (unsigned char c : str) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    static constexpr char kHex[] = "0123456789abcdef";
                    out += "\\u00";
                    out += kHex[(c >> 4) & 0x0f];
                    out += kHex[c & 0x0f];
                } else {
                    out += static_cast<char>(c);
                }
                break;
        }
    }
    out += '"';
}

// Direct rvalue serialization preserves exact input key order (crow::json::wvalue
// uses std::unordered_map and calling rvalue::has()/operator[] sorts children).
void appendRvalueJson(const crow::json::rvalue& value, std::string& out) {
    switch (value.t()) {
        case crow::json::type::Null:
            out += "null";
            break;
        case crow::json::type::True:
            out += "true";
            break;
        case crow::json::type::False:
            out += "false";
            break;
        case crow::json::type::Number:
            out += static_cast<std::string>(value);
            break;
        case crow::json::type::String:
            appendJsonString(std::string(value.s()), out);
            break;
        case crow::json::type::List: {
            out += '[';
            bool first = true;
            for (const auto& elem : value) {
                if (!first) {
                    out += ',';
                }
                first = false;
                appendRvalueJson(elem, out);
            }
            out += ']';
            break;
        }
        case crow::json::type::Object: {
            out += '{';
            bool first = true;
            for (const auto& child : value) {
                if (!first) {
                    out += ',';
                }
                first = false;
                appendJsonString(std::string(child.key()), out);
                out += ':';
                appendRvalueJson(child, out);
            }
            out += '}';
            break;
        }
        case crow::json::type::Function:
            out += "null";
            break;
    }
}

void appendRowJson(const crow::json::rvalue& row,
                   const std::set<std::string>& redact_set,
                   std::string& out) {
    if (row.t() != crow::json::type::Object) {
        appendRvalueJson(row, out);
        return;
    }
    out += '{';
    bool first = true;
    for (const auto& child : row) {
        if (!first) {
            out += ',';
        }
        first = false;
        const std::string key(child.key());
        appendJsonString(key, out);
        out += ':';
        if (!redact_set.empty() && isRedacted(redact_set, key)) {
            appendJsonString(MCPResponseShaper::kRedactedSentinel, out);
        } else {
            appendRvalueJson(child, out);
        }
    }
    out += '}';
}

std::vector<std::string> collectColumnNames(const crow::json::rvalue& array) {
    std::vector<std::string> names;
    if (array.t() != crow::json::type::List || array.size() == 0) {
        return names;
    }
    const auto& first = array[0];
    if (first.t() != crow::json::type::Object) {
        return names;
    }
    for (const auto& key : first.keys()) {
        names.push_back(key);
    }
    return names;
}

std::string buildSamplePayload(const crow::json::rvalue& array) {
    std::string out = "{\"sampled\":true,\"row_count\":";
    out += std::to_string(array.size());
    out += ",\"columns\":[";
    auto names = collectColumnNames(array);
    for (size_t i = 0; i < names.size(); ++i) {
        if (i > 0) {
            out += ',';
        }
        appendJsonString(names[i], out);
    }
    out += "]}";
    return out;
}

} // namespace

std::string MCPResponseShaper::shape(const std::string& json_payload,
                                     const ResponseShape& config) const {
    if (config.isNoOp()) {
        return json_payload;
    }

    auto parsed = crow::json::load(json_payload);
    if (!parsed || parsed.t() != crow::json::type::List) {
        // Non-array payloads (objects, primitives, malformed JSON) pass
        // through unchanged — we don't impose row-shape semantics on them.
        return json_payload;
    }

    if (config.sample) {
        return buildSamplePayload(parsed);
    }

    const std::set<std::string> redact_set(
        config.redact_columns.begin(), config.redact_columns.end());

    const size_t cap = config.max_rows.has_value() ? *config.max_rows : parsed.size();
    const size_t emit_count = std::min<size_t>(cap, parsed.size());

    std::string out = "[";
    for (size_t i = 0; i < emit_count; ++i) {
        if (i > 0) {
            out += ',';
        }
        appendRowJson(parsed[i], redact_set, out);
    }
    out += ']';
    return out;
}

} // namespace flapi
