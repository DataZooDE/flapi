#include "endpoint_config_parser.hpp"
#include "tracing_config.hpp"
#include "vfs_adapter.hpp"
#include <crow/logging.h>
#include <algorithm>
#include <cctype>
#include <numeric>
#include <stdexcept>
#include <optional>

#include "mcp_description_scanner.hpp"
#include "mustache_syntax_check.hpp"

namespace flapi {

EndpointConfigParser::EndpointConfigParser(
    ExtendedYamlParser& yaml_parser,
    ConfigManager* config_manager
) : yaml_parser_(yaml_parser), config_manager_(config_manager) {}

EndpointConfigParser::ParseResult EndpointConfigParser::parseFromFile(
    const std::filesystem::path& yaml_file_path
) {
    ParseResult result;
    
    try {
        // Parse the YAML file with extended syntax support
        auto parse_result = yaml_parser_.parseFile(yaml_file_path.string());
        if (!parse_result.success) {
            result.success = false;
            result.error_message = "Failed to parse YAML: " + parse_result.error_message;
            return result;
        }
        
        YAML::Node yaml_node = parse_result.node;
        std::filesystem::path endpoint_dir = yaml_file_path.parent_path();
        if (PathSchemeUtils::IsRemotePath(yaml_file_path.string())) {
            // Directory of the YAML's URL, carrying its ?query (a SAS token / signature that
            // every sibling file needs) - parent_path() of the whole URL would drop it.
            const std::string full = yaml_file_path.string();
            const std::string no_query = PathSchemeUtils::StripQuery(full);
            const auto slash = no_query.find_last_of('/');
            endpoint_dir = no_query.substr(0, slash == std::string::npos ? 0 : slash) + full.substr(no_query.size());
        }
        
        // Parse the endpoint configuration with path resolution
        parseEndpointFromYaml(yaml_node, endpoint_dir, result, yaml_file_path.string());

        if (!parse_result.warnings.empty()) {
            result.config.unknown_key_warnings.insert(
                result.config.unknown_key_warnings.end(),
                parse_result.warnings.begin(),
                parse_result.warnings.end());
        }
        
        // Store the config file path for reloading
        if (result.success) {
            // A remote path is not a filesystem path: absolute() would put the cwd in front of it.
            result.config.config_file_path = PathSchemeUtils::IsRemotePath(yaml_file_path.string())
                                                 ? yaml_file_path.string()
                                                 : std::filesystem::absolute(yaml_file_path).string();
        }
        
    } catch (const std::exception& e) {
        result.success = false;
        result.error_message = std::string("Exception during parsing: ") + e.what();
    }
    
    return result;
}

EndpointConfigParser::ParseResult EndpointConfigParser::parseFromString(
    const std::string& yaml_content
) {
    ParseResult result;
    
    try {
        // Parse YAML from string (no path resolution possible)
        YAML::Node yaml_node = YAML::Load(yaml_content);
        
        // Use empty path for endpoint_dir (relative paths won't resolve correctly)
        std::filesystem::path endpoint_dir;
        
        parseEndpointFromYaml(yaml_node, endpoint_dir, result);

        const auto dollar_warnings = ExtendedYamlParser::findDollarEnvVarWarnings(yaml_content);
        result.config.unknown_key_warnings.insert(
            result.config.unknown_key_warnings.end(),
            dollar_warnings.begin(),
            dollar_warnings.end());
        
    } catch (const std::exception& e) {
        result.success = false;
        result.error_message = std::string("Exception during parsing: ") + e.what();
    }
    
    return result;
}

namespace {

// response.max-rows: a positive row count. 0 would answer every call with no rows and
// truncated:true - on a paged tool with a `next` naming the same page, which an agent follows
// forever (B3).
std::size_t parseMaxRows(const YAML::Node& node, const char* block) {
    const long long value = node.as<long long>();
    if (value < 1) {
        throw std::runtime_error(std::string(block) + ".response.max-rows must be at least 1 (got " +
                                 std::to_string(value) + ")");
    }
    return static_cast<std::size_t>(value);
}


std::string joinKeys(const std::vector<std::string>& keys, const std::string& quote = "") {
    std::string out;
    for (const auto& key : keys) {
        out += (out.empty() ? "" : ", ") + quote + key + quote;
    }
    return out;
}

bool contains(const std::vector<std::string>& keys, const std::string& key) {
    return std::find(keys.begin(), keys.end(), key) != keys.end();
}

// Unknown scalar keys of a map node, sorted.
std::vector<std::string> unknownKeys(const YAML::Node& node, const std::vector<std::string>& known,
                                     const std::vector<std::string>& extra = {}) {
    std::vector<std::string> unknown;
    if (!node.IsMap()) {
        return unknown;
    }
    for (const auto& entry : node) {
        const std::string key = entry.first.IsScalar() ? entry.first.Scalar() : "<non-scalar key>";
        if (!contains(known, key) && !contains(extra, key)) {
            unknown.push_back(key);
        }
    }
    std::sort(unknown.begin(), unknown.end());
    return unknown;
}

// Spellings of a block's keys that are still read. Accepted, but not offered as known keys.
const std::vector<std::string>& OldSpellings(const std::string& block) {
    static const std::vector<std::string> none;
    static const std::vector<std::string> cache = {
        "delete-handling", "deleteHandling", "primaryKey", "rollback-window", "rollbackWindow"};
    static const std::vector<std::string> operation = {"returnsData"};
    return block == "cache" ? cache : block == "operation" ? operation : none;
}

// Single-character edits between two keys; case and `_` for `-` don't count.
std::size_t editDistance(const std::string& typed, const std::string& known) {
    const auto normal = [](char c) {
        return c == '_' ? '-' : static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    };
    std::vector<std::size_t> row(known.size() + 1);
    std::iota(row.begin(), row.end(), std::size_t{0});
    for (std::size_t i = 1; i <= typed.size(); ++i) {
        std::size_t diagonal = row[0];
        row[0] = i;
        for (std::size_t j = 1; j <= known.size(); ++j) {
            const std::size_t replaced = diagonal + (normal(typed[i - 1]) == normal(known[j - 1]) ? 0 : 1);
            diagonal = row[j];
            row[j] = std::min({replaced, row[j] + 1, row[j - 1] + 1});
        }
    }
    return row[known.size()];
}

// The known key that `typed` most likely stands for, or "".
std::string closestKey(const std::string& typed, const std::vector<std::string>& known) {
    std::string closest;
    std::size_t best = 3;   // at most two edits
    for (const auto& key : known) {
        const std::size_t distance = editDistance(typed, key);
        if (distance < best && 2 * distance < key.size()) {
            best = distance;
            closest = key;
        }
    }
    return closest;
}

// The node at a dotted block path ("mcp-tool.response"), or nullopt.
// Recursion instead of reassigning a YAML::Node: assignment writes through to
// the node it refers to.
std::optional<YAML::Node> blockAt(const YAML::Node& node, const std::string& path) {
    const auto dot = path.find('.');
    const std::string head = path.substr(0, dot);
    if (!node.IsMap() || !node[head].IsDefined()) {
        return std::nullopt;
    }
    const YAML::Node child = node[head];
    if (dot == std::string::npos) {
        return child;
    }
    return blockAt(child, path.substr(dot + 1));
}

}  // namespace

const std::vector<std::string>& EndpointConfigParser::KnownTopLevelKeys() {
    // Every top-level key parseEndpointFromYaml and the ConfigManager helpers it
    // calls read. scripts/check_known_config_keys.sh keeps this in step.
    static const std::vector<std::string> keys = {
        "allow-shadowing", "auth", "cache", "connection", "description", "heartbeat",
        "mcp-prompt", "mcp-resource", "mcp-tool", "method", "operation", "rate-limit",
        "request", "request-fields-validation", "template-source", "total-count",
        "url-path", "with-pagination"};
    return keys;
}

const std::vector<std::pair<std::string, std::vector<std::string>>>& EndpointConfigParser::KnownBlockKeys() {
    // Every block the parser reads with a fixed set of keys, by dotted path.
    // scripts/check_known_config_keys.sh keeps this in step with the parser.
    static const std::vector<std::pair<std::string, std::vector<std::string>>> blocks = {
        {"mcp-tool", {"allowed-roles", "async", "async-after-ms", "description", "name",
                      "rate-limit", "response", "result-mime-type", "tracing", "ui-resource"}},
        {"mcp-tool.response", {"max-rows", "redact-columns", "sample"}},
        {"mcp-tool.tracing", {"capture"}},
        {"mcp-tool.rate-limit", {"enabled", "interval", "max"}},
        {"mcp-resource", {"allowed-roles", "description", "mime-type", "name", "response",
                          "uri-template"}},
        {"mcp-resource.response", {"max-rows", "redact-columns"}},
        {"mcp-prompt", {"allowed-roles", "arguments", "description", "name", "template"}},
        {"cache", {"cursor", "enabled", "invalidate-on-write", "primary-key", "refresh-on-write",
                   "retention", "schedule", "schema", "table", "template-file", "warmup"}},
        {"cache.cursor", {"column", "type"}},
        {"cache.retention", {"keep-last-snapshots", "max-snapshot-age"}},
        {"heartbeat", {"enabled", "params"}},
        {"operation", {"returns-data", "transaction", "type", "validate-before-write"}},
    };
    return blocks;
}

std::string EndpointConfigParser::ExtensionKeyProblem(const std::string& key) {
    if (key.empty()) {
        return "an extension key must be a non-empty string";
    }
    if (contains(KnownTopLevelKeys(), key)) {
        return "'" + key + "' is an endpoint key flAPI reads itself; extension keys are for "
               "keys only other tools read";
    }
    return "";
}

EndpointConfigParser::UnknownKeys EndpointConfigParser::findUnknownKeys(
    const YAML::Node& yaml_node, const std::string& source_file) const {
    const bool strict = config_manager_ && config_manager_->getTemplateConfig().strict_endpoint_keys;
    const std::vector<std::string> extension_keys =
        config_manager_ ? config_manager_->getEndpointExtensionKeys() : std::vector<std::string>{};
    const std::string where = source_file.empty()
        ? std::string("the endpoint configuration")
        : "endpoint file '" + source_file + "'";
    const std::string subject = source_file.empty()
        ? std::string("The endpoint configuration")
        : "Endpoint file '" + source_file + "'";

    UnknownKeys out;
    std::vector<std::string> problems;
    // `prefix` is the dotted block path with its last dot, or "" for the top level.
    auto report = [&](const std::vector<std::string>& typed, const std::string& prefix, const std::string& known_label,
                      std::vector<std::string> known, const std::string& hint) {
        if (typed.empty()) {
            return;
        }
        std::vector<std::string> unknown;
        std::vector<std::string> suggestions;   // one per key, "" for none
        for (const auto& key : typed) {
            const std::string closest = closestKey(key, known);
            unknown.push_back(prefix + key);
            suggestions.push_back(closest.empty() ? "" : " Did you mean '" + prefix + closest + "'?");
        }
        if (!strict) {
            for (std::size_t i = 0; i < unknown.size(); ++i) {
                out.warnings.push_back(subject + " has an unknown key '" + unknown[i] + "'; nothing reads it." +
                                       suggestions[i] + " Set template.strict-endpoint-keys: true to make this an error" +
                                       (hint.empty() ? "" : ", or " + hint) + ".");
            }
            return;
        }
        std::sort(known.begin(), known.end());
        problems.push_back(std::string(unknown.size() == 1 ? "unknown key " : "unknown keys ") +
                           joinKeys(unknown, "'") + " in " + where +
                           " (template.strict-endpoint-keys is true). " + known_label + ": " +
                           joinKeys(known) + "." + (hint.empty() ? "" : " " + hint) +
                           std::accumulate(suggestions.begin(), suggestions.end(), std::string()));
    };

    std::vector<std::string> top_known = KnownTopLevelKeys();
    top_known.insert(top_known.end(), extension_keys.begin(), extension_keys.end());
    report(unknownKeys(yaml_node, KnownTopLevelKeys(), extension_keys), "", "Known keys", top_known,
           strict ? "A key another tool reads belongs in template.endpoint-extension-keys."
                  : "list a key another tool reads in template.endpoint-extension-keys");

    for (const auto& [block, known] : KnownBlockKeys()) {
        // A block that is absent or not a map is skipped (the parser reports
        // a wrongly typed block itself).
        const auto node = blockAt(yaml_node, block);
        if (!node) {
            continue;
        }
        report(unknownKeys(*node, known, OldSpellings(block)), block + ".", "Known keys in " + block, known, "");
    }

    for (const auto& p : problems) {
        out.error += (out.error.empty() ? "" : " ") + p;
    }
    return out;
}

std::vector<std::string> EndpointConfigParser::checkUnknownKeys(const YAML::Node& yaml_node,
                                                                const std::string& source_file) const {
    auto keys = findUnknownKeys(yaml_node, source_file);
    if (!keys.error.empty()) {
        throw std::runtime_error(keys.error);
    }
    for (const auto& warning : keys.warnings) {
        CROW_LOG_WARNING << warning;
    }
    return keys.warnings;
}

EndpointConfigParser::EndpointType EndpointConfigParser::detectEndpointType(
    const YAML::Node& yaml_node
) const {
    EndpointType type;
    type.is_rest_endpoint = yaml_node["url-path"].IsDefined();
    type.is_mcp_tool = yaml_node["mcp-tool"].IsDefined();
    type.is_mcp_resource = yaml_node["mcp-resource"].IsDefined();
    type.is_mcp_prompt = yaml_node["mcp-prompt"].IsDefined();
    return type;
}

void EndpointConfigParser::parseEndpointFromYaml(
    const YAML::Node& yaml_node,
    const std::filesystem::path& endpoint_dir,
    ParseResult& result,
    const std::string& source_file
) {
    // Detect endpoint type
    EndpointType type = detectEndpointType(yaml_node);
    
    if (!type.isValid()) {
        result.success = false;
        result.error_message = "Not a valid endpoint configuration (missing url-path or mcp-* fields)";
        return;
    }
    
    EndpointConfig& config = result.config;
    
    // Parse type-specific fields with error handling
    try {
        auto unknown_key_warnings = checkUnknownKeys(yaml_node, source_file);

        if (type.is_rest_endpoint) {
            parseRestEndpointFields(yaml_node, config);
        }
        
        if (type.is_mcp_tool) {
            parseMcpToolFields(yaml_node, config);
        }
        
        if (type.is_mcp_resource) {
            parseMcpResourceFields(yaml_node, config);
        }
        
        if (type.is_mcp_prompt) {
            parseMcpPromptFields(yaml_node, config, result);
            // Check if error occurred (parseMcpPromptFields sets error_message on failure)
            if (!result.error_message.empty()) {
                result.success = false;
                return; // Error occurred in prompt parsing
            }
        }
        
        // Parse template source (except for MCP prompts which have embedded templates)
        if (!type.is_mcp_prompt) {
            parseTemplateSource(yaml_node, endpoint_dir, config, result);
        }
        
        // Parse common fields using ConfigManager helper methods
        parseCommonFields(yaml_node, endpoint_dir, config);

        // A template crow cannot render safely is a load/reload error, never a
        // request-time crash or hang. Only with a directory: a string parse has
        // no base to resolve a relative template-source against.
        if (!endpoint_dir.empty()) {
            if (!type.is_mcp_prompt) {
                if (auto error = CheckMustacheTemplateFile(config.templateSource)) {
                    throw std::runtime_error(*error);
                }
                // auth.* outside a plain '...' literal is never safe: a load
                // error, so startup, reload and --validate-config refuse it.
                if (auto error = CheckAuthPlacementInTemplateFile(config.templateSource)) {
                    throw std::runtime_error(*error);
                }
            }
            if (config.cache.template_file) {
                if (auto error = CheckMustacheTemplateFile(*config.cache.template_file)) {
                    throw std::runtime_error(*error);
                }
                if (auto error = CheckAuthPlacementInTemplateFile(*config.cache.template_file)) {
                    throw std::runtime_error(*error);
                }
            }
        }

        config.unknown_key_warnings = std::move(unknown_key_warnings);
        result.success = true;
        
    } catch (const std::exception& e) {
        result.success = false;
        std::string what_msg = e.what();
        if (what_msg.empty()) {
            what_msg = "(empty exception message)";
        }
        result.error_message = std::string("Parse error: ") + what_msg;
    }
}

void EndpointConfigParser::parseRestEndpointFields(
    const YAML::Node& yaml_node,
    EndpointConfig& config
) {
    config.urlPath = config_manager_->safeGet<std::string>(yaml_node, "url-path", "url-path");
    // Canonical (trimmed, upper-case, empty -> GET) from here on, and only the
    // five methods routing knows. `method: get` used to load as "get": the
    // duplicate check compared it case-sensitively against a protected `GET`
    // on the same route and let it in, while routing upper-cases both and
    // could pick it - an open copy answering the protected URL.
    // `method:` with no value is YAML null: the default, like `method: ''`.
    const std::string raw_method = (yaml_node["method"] && yaml_node["method"].IsNull())
        ? std::string("GET")
        : config_manager_->safeGet<std::string>(yaml_node, "method", "method", "GET");
    if (auto problem = ConfigManager::HttpMethodProblem(raw_method, config.urlPath); !problem.empty()) {
        throw std::runtime_error(problem);
    }
    config.method = ConfigManager::CanonicalHttpMethod(raw_method);
    // A url-path the router cannot match literally (`/customers/{cid}`) used
    // to load and then crash every request that reached it in the route scan.
    if (auto problem = RouteTranslator::urlPathProblem(config.urlPath); !problem.empty()) {
        throw std::runtime_error(problem);
    }
    config.allow_shadowing = config_manager_->safeGet<bool>(yaml_node, "allow-shadowing", "allow-shadowing", false);
    config.description = config_manager_->safeGet<std::string>(yaml_node, "description", "description", "");
    config.with_pagination = config_manager_->safeGet<bool>(yaml_node, "with-pagination", "with-pagination", true);
    config.total_count = config_manager_->safeGet<bool>(yaml_node, "total-count", "total-count", true);
    config.request_fields_validation = config_manager_->safeGet<bool>(yaml_node, "request-fields-validation", "request-fields-validation", false);
    
    // Auto-detect write operation based on HTTP method (for backward compatibility)
    // This can be overridden by explicit operation.type in YAML
    std::string method_upper = config.method;
    std::transform(method_upper.begin(), method_upper.end(), method_upper.begin(), ::toupper);
    // DELETE too: REST already runs it through the write path, but an MCP tool
    // over a DELETE endpoint ran as a query, so the row was deleted while the
    // tool reported an error and the endpoint's cache was not refreshed.
    if (method_upper == "POST" || method_upper == "PUT" || method_upper == "PATCH" || method_upper == "DELETE") {
        config.operation.type = OperationConfig::Write;
    }
}

void EndpointConfigParser::parseMcpToolFields(
    const YAML::Node& yaml_node,
    EndpointConfig& config
) {
    auto mcp_tool_node = yaml_node["mcp-tool"];
    EndpointConfig::MCPToolInfo tool_info;
    tool_info.name = config_manager_->safeGet<std::string>(mcp_tool_node, "name", "mcp-tool.name");
    tool_info.description = config_manager_->safeGet<std::string>(mcp_tool_node, "description", "mcp-tool.description");
    tool_info.result_mime_type = config_manager_->safeGet<std::string>(mcp_tool_node, "result-mime-type", "mcp-tool.result-mime-type", "application/json");
    tool_info.ui_resource = config_manager_->safeGet<std::string>(mcp_tool_node, "ui-resource", "mcp-tool.ui-resource", "");
    if (!tool_info.ui_resource.empty() && tool_info.ui_resource.rfind("ui://", 0) != 0) {
        throw std::runtime_error(
            "MCP tool '" + tool_info.name + "' ui-resource must start with 'ui://' (got '" +
            tool_info.ui_resource + "')");
    }

    // W2.3: scan the description for control characters, prompt-injection
    // phrases, and oversize content. Always warn; reject only when the
    // operator has opted into strict mode.
    {
        MCPDescriptionScanner scanner;
        const auto issues = scanner.scan(tool_info.description);
        const bool strict = config_manager_->getMCPConfig().strict_descriptions;
        for (const auto& issue : issues) {
            CROW_LOG_WARNING << "MCP tool '" << tool_info.name << "' description: ["
                             << issue.code << "] " << issue.message;
        }
        if (strict && !issues.empty()) {
            throw std::runtime_error(
                "MCP tool '" + tool_info.name + "' has a description that failed strict "
                "validation (mcp.strict-descriptions is true). First issue: [" +
                issues.front().code + "] " + issues.front().message);
        }
    }

    // Per-tool RBAC (W2.1). Absent key → std::nullopt (deny-by-default under
    // MCP auth, transparent under demo mode). Present-but-empty list is the
    // strict "no role passes this gate" form.
    if (mcp_tool_node["allowed-roles"].IsDefined()) {
        std::vector<std::string> roles;
        for (const auto& role_node : mcp_tool_node["allowed-roles"]) {
            roles.push_back(role_node.as<std::string>());
        }
        tool_info.allowed_roles = std::move(roles);
    }

    // W2.4: parse optional response-shaping block. All fields are independent
    // and default-inert, so leaving the block out preserves existing behaviour.
    if (auto response_node = mcp_tool_node["response"]; response_node.IsDefined()) {
        if (auto mr = response_node["max-rows"]; mr.IsDefined()) {
            tool_info.response.max_rows = parseMaxRows(mr, "mcp-tool");
        }
        if (auto rc = response_node["redact-columns"]; rc.IsDefined()) {
            for (const auto& column : rc) {
                tool_info.response.redact_columns.push_back(column.as<std::string>());
            }
        }
        if (auto sample = response_node["sample"]; sample.IsDefined()) {
            tool_info.response.sample = sample.as<bool>();
        }
    }

    // Per-endpoint tracing capture override. Declared alongside the response
    // block because the redaction it governs reuses response.redact-columns.
    //
    // std::optional, so "unset" stays distinguishable from "set to the global
    // default" - a global `capture: off` must still win over an endpoint that
    // asks for payload.
    if (auto tracing_node = mcp_tool_node["tracing"]; tracing_node.IsDefined()) {
        if (auto capture = tracing_node["capture"]; capture.IsDefined()) {
            tool_info.response.tracing_capture =
                parseCaptureTier(capture.as<std::string>(), CaptureTier::Metadata);
        }
    }

    // W2.5: per-tool rate limit. Absent block → enabled=false (no gate).
    if (auto rl = mcp_tool_node["rate-limit"]; rl.IsDefined()) {
        tool_info.rate_limit.enabled = config_manager_->safeGet<bool>(rl, "enabled", "mcp-tool.rate-limit.enabled", true);
        tool_info.rate_limit.max = config_manager_->safeGet<int>(rl, "max", "mcp-tool.rate-limit.max", 100);
        tool_info.rate_limit.interval = config_manager_->safeGet<int>(rl, "interval", "mcp-tool.rate-limit.interval", 60);
    }

    // MCP 2026-07-28 Tasks: async / async-after-ms. async-after-ms is a plain
    // integer number of milliseconds (`async-after-ms: 5000`); a duration
    // string such as "5s" is NOT accepted and fails the load as a type error.
    tool_info.async = config_manager_->safeGet<bool>(mcp_tool_node, "async", "mcp-tool.async", false);
    tool_info.async_after_ms = config_manager_->safeGet<int>(mcp_tool_node, "async-after-ms", "mcp-tool.async-after-ms", 0);

    config.mcp_tool = tool_info;
}

void EndpointConfigParser::parseMcpResourceFields(
    const YAML::Node& yaml_node,
    EndpointConfig& config
) {
    auto mcp_resource_node = yaml_node["mcp-resource"];
    EndpointConfig::MCPResourceInfo resource_info;
    resource_info.name = config_manager_->safeGet<std::string>(mcp_resource_node, "name", "mcp-resource.name");
    resource_info.description = config_manager_->safeGet<std::string>(mcp_resource_node, "description", "mcp-resource.description");
    resource_info.mime_type = config_manager_->safeGet<std::string>(mcp_resource_node, "mime-type", "mcp-resource.mime-type", "application/json");
    resource_info.uri_template = config_manager_->safeGet<std::string>(mcp_resource_node, "uri-template", "mcp-resource.uri-template", "");

    // Per-resource RBAC (mirrors mcp-tool.allowed-roles). Absent → nullopt
    // (deny-by-default under mcp.auth.enabled, transparent under demo mode).
    if (mcp_resource_node["allowed-roles"].IsDefined()) {
        std::vector<std::string> roles;
        for (const auto& role_node : mcp_resource_node["allowed-roles"]) {
            roles.push_back(role_node.as<std::string>());
        }
        resource_info.allowed_roles = std::move(roles);
    }

    // Response shaping, the same keys as mcp-tool.response. Optional so that
    // "unset" can fall back to the file's mcp-tool.response at read time.
    if (auto response_node = mcp_resource_node["response"]; response_node.IsDefined()) {
        if (auto mr = response_node["max-rows"]; mr.IsDefined()) {
            resource_info.response.max_rows = parseMaxRows(mr, "mcp-resource");
        }
        if (auto rc = response_node["redact-columns"]; rc.IsDefined()) {
            std::vector<std::string> columns;
            for (const auto& column : rc) {
                columns.push_back(column.as<std::string>());
            }
            resource_info.response.redact_columns = std::move(columns);
        }
    }

    config.mcp_resource = resource_info;
}

void EndpointConfigParser::parseMcpPromptFields(
    const YAML::Node& yaml_node,
    EndpointConfig& config,
    ParseResult& result
) {
    try {
        auto mcp_prompt_node = yaml_node["mcp-prompt"];
        if (!mcp_prompt_node) {
            result.success = false;
            result.error_message = "MCP prompt node is missing or invalid";
            return;
        }
        
        EndpointConfig::MCPPromptInfo prompt_info;
        
        // Parse required fields
        try {
            prompt_info.name = config_manager_->safeGet<std::string>(mcp_prompt_node, "name", "mcp-prompt.name");
        } catch (const std::exception& e) {
            result.success = false;
            result.error_message = std::string("Failed to parse mcp-prompt.name: ") + e.what();
            return;
        }
        
        try {
            prompt_info.description = config_manager_->safeGet<std::string>(mcp_prompt_node, "description", "mcp-prompt.description");
        } catch (const std::exception& e) {
            result.success = false;
            result.error_message = std::string("Failed to parse mcp-prompt.description: ") + e.what();
            return;
        }
        
        // Parse template field
        if (mcp_prompt_node["template"]) {
            try {
                prompt_info.template_content = mcp_prompt_node["template"].as<std::string>();
            } catch (const std::exception& e) {
                result.success = false;
                result.error_message = std::string("Failed to parse mcp-prompt.template: ") + e.what();
                return;
            }
        } else {
            result.success = false;
            result.error_message = "MCP prompt must have a 'template' field";
            return;
        }
        
        // Parse optional arguments field
        if (mcp_prompt_node["arguments"]) {
            try {
                for (const auto& arg : mcp_prompt_node["arguments"]) {
                    prompt_info.arguments.push_back(arg.as<std::string>());
                }
            } catch (const std::exception& e) {
                result.success = false;
                result.error_message = std::string("Failed to parse mcp-prompt.arguments: ") + e.what();
                return;
            }
        }
        
        // Per-prompt RBAC (mirrors mcp-tool.allowed-roles). Absent → nullopt
        // (deny-by-default under mcp.auth.enabled, transparent under demo mode).
        if (mcp_prompt_node["allowed-roles"].IsDefined()) {
            std::vector<std::string> roles;
            for (const auto& role_node : mcp_prompt_node["allowed-roles"]) {
                roles.push_back(role_node.as<std::string>());
            }
            prompt_info.allowed_roles = std::move(roles);
        }

        config.mcp_prompt = prompt_info;
    } catch (const std::exception& e) {
        result.success = false;
        result.error_message = std::string("Failed to parse MCP prompt fields: ") + e.what();
    }
}

void EndpointConfigParser::parseTemplateSource(
    const YAML::Node& yaml_node,
    const std::filesystem::path& endpoint_dir,
    EndpointConfig& config,
    ParseResult& result
) {
    // Get template source (will throw ConfigurationError if missing)
    std::string template_source = config_manager_->safeGet<std::string>(yaml_node, "template-source", "template-source");
    
    // Resolve relative paths to absolute, relative to the YAML file's directory
    if (!endpoint_dir.empty()) {
        std::filesystem::path template_path(template_source);
        if (PathSchemeUtils::IsRemotePath(template_source)) {
            config.templateSource = template_source;
        } else if (PathSchemeUtils::IsRemotePath(endpoint_dir.string())) {
            config.templateSource = PathSchemeUtils::JoinUrl(endpoint_dir.string(), template_source);
        } else if (!template_path.is_absolute()) {
            config.templateSource = (endpoint_dir / template_source).string();
        } else {
            config.templateSource = template_source;
        }
    } else {
        // No directory context (parsed from string), use as-is
        config.templateSource = template_source;
    }
}

void EndpointConfigParser::parseCommonFields(
    const YAML::Node& yaml_node,
    const std::filesystem::path& endpoint_dir,
    EndpointConfig& config
) {
    // Use ConfigManager helper methods for complex field parsing
    try {
        config_manager_->parseEndpointRequestFields(yaml_node, config);
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("parseEndpointRequestFields failed: ") + e.what());
    }
    
    try {
        config_manager_->parseEndpointConnection(yaml_node, config);
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("parseEndpointConnection failed: ") + e.what());
    }
    
    try {
        config_manager_->parseEndpointRateLimit(yaml_node, config);
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("parseEndpointRateLimit failed: ") + e.what());
    }
    
    try {
        config_manager_->parseEndpointAuth(yaml_node, config);
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("parseEndpointAuth failed: ") + e.what());
    }
    
    try {
        config_manager_->parseEndpointCache(yaml_node, endpoint_dir, config);
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("parseEndpointCache failed: ") + e.what());
    }
    
    try {
        config_manager_->parseEndpointHeartbeat(yaml_node, config);
    } catch (const std::exception& e) {
        throw std::runtime_error(std::string("parseEndpointHeartbeat failed: ") + e.what());
    }
    
    // Parse operation configuration (can override method-based defaults)
    parseOperationConfig(yaml_node, config);

    if (config.operation.type == OperationConfig::Write && config.cache.enabled &&
        (!config.cache.template_file || config.cache.template_file->empty())) {
        const std::string endpoint_name = !config.urlPath.empty() ? config.urlPath : config.getIdentifier();
        throw std::runtime_error(
            "Write endpoint '" + endpoint_name + "' has cache.enabled: true without cache.template-file; "
            "specify cache.template-file so cache refreshes do not run the write template");
    }
}

void EndpointConfigParser::parseOperationConfig(
    const YAML::Node& yaml_node,
    EndpointConfig& config
) {
    if (!yaml_node["operation"]) {
        // No operation config specified, keep defaults (set by method or default to Read)
        return;
    }
    
    auto operation_node = yaml_node["operation"];
    
    // Parse operation type if specified
    if (operation_node["type"]) {
        std::string type_str = operation_node["type"].as<std::string>();
        std::transform(type_str.begin(), type_str.end(), type_str.begin(), ::tolower);
        if (type_str == "write") {
            config.operation.type = OperationConfig::Write;
        } else if (type_str == "read") {
            config.operation.type = OperationConfig::Read;
        }
        // Otherwise keep existing value (from method-based detection)
    }
    
    // Parse returns_data
    if (operation_node["returns-data"]) {
        config.operation.returns_data = operation_node["returns-data"].as<bool>();
    } else if (operation_node["returnsData"]) {
        config.operation.returns_data = operation_node["returnsData"].as<bool>();
    }
    
    // Parse transaction
    if (operation_node["transaction"]) {
        config.operation.transaction = operation_node["transaction"].as<bool>();
    }
    
    // Parse validate_before_write
    if (operation_node["validate-before-write"]) {
        config.operation.validate_before_write = operation_node["validate-before-write"].as<bool>();
    }
}

} // namespace flapi

