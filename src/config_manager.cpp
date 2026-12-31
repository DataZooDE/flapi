#include <regex>
#include <span>
#include "sql_template_processor.hpp"
#include "config_manager.hpp"
#include "route_translator.hpp"
#include "request_context.hpp"
#include "mustache_syntax_check.hpp"
#include "prepared_template_rewriter.hpp"
#include "sql_parameter_classifier.hpp"

#include <set>
#include <string_view>
#include "extension_installer.hpp"
#include "external_access_policy.hpp"
#include "redaction.hpp"
#include "duckdb_http_log_sink.hpp"
#include "endpoint_config_parser.hpp"
#include "config_loader.hpp"
#include "dashboard_app_handler.hpp"
#include "endpoint_repository.hpp"
#include "caching_file_provider.hpp"
#include "oidc_provider_presets.hpp"
#include "vfs_adapter.hpp"
#include "path_validator.hpp"
#include "password_hasher.hpp"
#include <tuple>
#include "mcp_constants.hpp"
#include <algorithm>
#include <cctype>
#include <algorithm>
#include <stdexcept>
#include <filesystem>
#include <yaml-cpp/yaml.h>
#include <fstream>
#include <sstream>
#include <iostream>
#include <crow.h>
#include <iomanip>
#include <crow/logging.h>
#include <openssl/sha.h>
#include <array>

namespace flapi {

namespace {
// `type: basci` matched no authenticator, so every request got 401 and nothing
// was logged anywhere. An enabled block naming a scheme flAPI does not have is
// a configuration error, at load and at reload. `type` is the NORMALISED value
// (`jwt` has already become `bearer`).
void RequireKnownAuthType(const std::string& type, const std::string& location) {
    if (type.empty() || type == "basic" || type == "bearer" || type == "oidc") {
        return;
    }
    throw ConfigurationError(
        "AUTH_UNKNOWN_TYPE: " + location + " has auth type '" + type +
            "', which is not a scheme flAPI supports. Valid types: basic, bearer, jwt (alias of bearer), oidc.",
        "auth.type");
}
}  // namespace

std::optional<CacheWarmupMode> ParseCacheWarmupMode(const std::string& value) {
    if (value == "always") {
        return CacheWarmupMode::Always;
    }
    if (value == "if-empty") {
        return CacheWarmupMode::IfEmpty;
    }
    if (value == "never") {
        return CacheWarmupMode::Never;
    }
    return std::nullopt;
}

std::string CacheWarmupModeToString(CacheWarmupMode mode) {
    switch (mode) {
        case CacheWarmupMode::Always: return "always";
        case CacheWarmupMode::IfEmpty: return "if-empty";
        case CacheWarmupMode::Never: return "never";
    }
    return "always";
}

CacheWarmupMode ConfigManager::getEffectiveCacheWarmupMode(const EndpointConfig& endpoint) const {
    // A read-only replica cannot build anything, whatever else asks it to.
    if (cache_config.ducklake.read_only) {
        return CacheWarmupMode::Never;
    }
    if (cache_warmup_override) {
        return *cache_warmup_override;
    }
    if (endpoint.cache.warmup) {
        return *endpoint.cache.warmup;
    }
    return cache_config.warmup;
}

namespace {

CacheWarmupMode parseWarmupNode(const YAML::Node& node, const std::string& yaml_path) {
    if (!node.IsScalar()) {
        throw ConfigurationError("Expected always, if-empty or never", yaml_path);
    }
    const auto value = node.as<std::string>();
    const auto mode = ParseCacheWarmupMode(value);
    if (!mode) {
        throw ConfigurationError("Invalid warm-up mode '" + value + "'. Expected always, if-empty or never",
                                 yaml_path);
    }
    return *mode;
}

} // namespace

std::chrono::seconds CacheConfig::getRefreshTimeInSeconds() const {
    if (!schedule || schedule->empty()) {
        return std::chrono::seconds::zero();
    }

    auto interval = TimeInterval::parseInterval(*schedule);
    if (!interval) {
        throw std::runtime_error("Invalid cache schedule format: " + *schedule + ". Expected <number>[s|m|h|d]");
    }
    return *interval;
}

// EndpointConfig method implementations
bool EndpointConfig::matchesPath(const std::string& path) const {
    if (isRESTEndpoint()) {
        std::vector<std::string> param_names;
        std::map<std::string, std::string> path_params;
        return RouteTranslator::matchAndExtractParams(urlPath, path, param_names, path_params);
    }
    
    // For MCP endpoints, do simple name comparison
    return getName() == path;
}

ConfigManager::ConfigManager(const std::filesystem::path& config_file)
    : config_file(config_file),
      auth_enabled(false),
      yaml_parser(),
      config_loader(PathSchemeUtils::IsRemotePath(config_file.string())
                        ? std::make_unique<ConfigLoader>(config_file.string(),
                                                         FileProviderFactory::CreateDuckDBProvider())
                        : std::make_unique<ConfigLoader>(config_file.string())),
      endpoint_repository(std::make_unique<EndpointRepository>())
{}

namespace {

// The endpoint table this thread is pinned to (ConfigManager::EndpointTablePin).
struct ThreadEndpointPin {
    const ConfigManager* owner = nullptr;
    std::shared_ptr<const std::vector<EndpointConfig>> snapshot;
    // Pins alive on this thread, on any ConfigManager.
    int depth = 0;
    // Every table this thread's pins let go of while a pin was alive: a
    // `const EndpointConfig*` taken under a pin is promised to live until the
    // pin ends, and moving the pin (a write on this thread) or handing an
    // inner pin's table to the outer one must not free the table it points
    // into. Released when the outermost pin ends.
    std::vector<std::shared_ptr<const std::vector<EndpointConfig>>> retained;

    void retain(std::shared_ptr<const std::vector<EndpointConfig>> table) {
        if (table && std::find(retained.begin(), retained.end(), table) == retained.end()) {
            retained.push_back(std::move(table));
        }
    }
};
thread_local ThreadEndpointPin t_endpoint_pin;

}  // namespace

ConfigManager::EndpointTablePin::EndpointTablePin(const ConfigManager& cm)
    : EndpointTablePin(cm, cm.endpointsSnapshot()) {}

ConfigManager::EndpointTablePin::EndpointTablePin(const ConfigManager& cm,
                                                  std::shared_ptr<const std::vector<EndpointConfig>> snapshot)
    : previous_owner_(t_endpoint_pin.owner), previous_snapshot_(std::move(t_endpoint_pin.snapshot)) {
    ++t_endpoint_pin.depth;
    t_endpoint_pin.owner = &cm;
    t_endpoint_pin.snapshot = snapshot ? std::move(snapshot) : cm.liveEndpointsSnapshot();
}

ConfigManager::EndpointTablePin::~EndpointTablePin() {
    // An outer pin on the same ConfigManager keeps what this thread wrote
    // meanwhile (the write moved the inner pin); otherwise it gets its own
    // table back. The table it gives up stays retained: pointers taken under
    // the outer pin may point into it.
    if (previous_owner_ == t_endpoint_pin.owner) {
        t_endpoint_pin.retain(std::move(previous_snapshot_));
        previous_snapshot_ = std::move(t_endpoint_pin.snapshot);
    }
    t_endpoint_pin.owner = previous_owner_;
    t_endpoint_pin.snapshot = std::move(previous_snapshot_);
    if (--t_endpoint_pin.depth == 0) {
        // Moved out first: freeing a table must not run while the vector is
        // being cleared.
        auto released = std::move(t_endpoint_pin.retained);
        t_endpoint_pin.retained.clear();
    }
}

void ConfigManager::movePinTo(const std::shared_ptr<const std::vector<EndpointConfig>>& published) const {
    if (t_endpoint_pin.owner == this) {
        t_endpoint_pin.retain(std::move(t_endpoint_pin.snapshot));
        t_endpoint_pin.snapshot = published;
    }
}

// Destructor defined here to handle unique_ptr cleanup with complete types
ConfigManager::~ConfigManager() = default;

// Move constructor / assignment. Defaultable again thanks to MovableMutex;
// see the comment on that type in the header.
ConfigManager::ConfigManager(ConfigManager&&) noexcept = default;
ConfigManager& ConfigManager::operator=(ConfigManager&&) noexcept = default;

// Main configuration loading and parsing methods
void ConfigManager::loadConfig() {
    try {
        CROW_LOG_INFO << "Loading configuration file: " << PathSchemeUtils::RedactUrl(config_file.string());
        load_warnings_.clear();

        // Under a restricted floor (#262, #266), refuse an http(s) remote config URL
        // carrying userinfo before even fetching it.
        ExternalAccessFloor floor = ExternalAccessFloor::None;
        try {
            floor = CurrentExternalAccessFloor();
        } catch (const std::invalid_argument& e) {
            throw ConfigurationError(e.what(), "FLAPI_EXTERNAL_ACCESS_FLOOR");
        }
        if (floor == ExternalAccessFloor::Restricted &&
            PathSchemeUtils::IsHttpPath(config_file.string()) &&
            PathSchemeUtils::HasUrlUserinfo(config_file.string())) {
            throw ConfigurationError(
                "URL userinfo is not allowed in remote config URL (`--config` / `FLAPI_CONFIG`) "
                "under external-access: restricted: " + PathSchemeUtils::RedactUrl(config_file.string()),
                "config");
        }

        // BEFORE the main file is read for real: its `{{env.NAME}}` references
        // are checked against a whitelist that lives in that same file.
        applyEnvironmentPolicy();

        // Use ExtendedYamlParser to load the main config file
        auto result = [&] {
            std::lock_guard<MovableMutex> parser_guard(yaml_parser_mutex);
            return yaml_parser.parseFile(config_file);
        }();
        if (!result.success) {
            throw std::runtime_error("Failed to parse config file: " + result.error_message);
        }
        config = result.node;
        for (const auto& warning : result.warnings) {
            if (std::find(load_warnings_.begin(), load_warnings_.end(), warning) == load_warnings_.end()) {
                load_warnings_.push_back(warning);
            }
        }

        parseMainConfig();

        std::filesystem::path template_path = getTemplateConfig().path;
        loadEndpointConfigsRecursively(template_path);
        checkMcpPathAgainstEndpoints();

        // Propagate global OIDC config to endpoints that have type:oidc but no local oidc block
        if (global_auth_config.oidc) {
            mutateEndpointsVoid([&](std::vector<EndpointConfig>& eps) {
                for (auto& ep : eps) {
                    if (ep.auth.type == "oidc" && !ep.auth.oidc) {
                        ep.auth.oidc = global_auth_config.oidc;
                        CROW_LOG_DEBUG << "Propagated global OIDC config to endpoint: " << ep.urlPath;
                    }
                }
            });
        }

        if (auth_enabled) {
            const auto snapshot = endpointsSnapshot();
            std::size_t inherited = 0;
            std::size_t opted_out = 0;
            for (const auto& ep : *snapshot) {
                if (ep.auth.inherited) {
                    ++inherited;
                } else if (ep.auth.declared && !ep.auth.enabled) {
                    ++opted_out;
                }
            }
            CROW_LOG_INFO << "Global auth (type '" << global_auth_config.type << "') applies to "
                          << inherited << " endpoint(s) without their own `auth:` block; "
                          << opted_out << " endpoint(s) opt out with `auth: {enabled: false}`";
        }

        CROW_LOG_INFO << "Configuration loaded successfully";
    } catch (const YAML::Exception& e) {
        std::ostringstream error_msg;
        error_msg << "Error loading configuration file: " << PathSchemeUtils::RedactUrl(config_file.string())
                  << ", Error: " << e.what();
        // Never print the configuration here: any scalar in it can hold a password (a DuckLake
        // metadata-path is often a DSN), and this reaches stdout at every log level.
        CROW_LOG_ERROR << error_msg.str();
        throw std::runtime_error(error_msg.str());
    }
}

// The MCP routes are registered before the endpoints' catch-all, so an endpoint
// on the same path would never be reached.
void ConfigManager::checkMcpPathAgainstEndpoints() const {
    const auto snapshot = endpointsSnapshot();
    for (const auto& mcp_path : {mcp_config.path, std::string(mcp::constants::MCP_LEGACY_PATH)}) {
        for (const auto& endpoint : *snapshot) {
            if (endpoint.urlPath == mcp_path) {
                throw ConfigurationError("the MCP endpoint '" + mcp_path + "' is also the url-path of " +
                                             endpoint.getIdentifier() + ", which it would hide; set mcp.path or "
                                             "change the endpoint's url-path",
                                         "mcp.path");
            }
        }
    }
}

// The whitelist for `{{env.NAME}}` in YAML lives in the file that is about to be
// substituted (template.environment-whitelist), so it has to be read first: a
// probe parse with substitution switched OFF, whose result is used only to lift
// the whitelist out. The real parse then runs under it.
//
// This is what makes the whitelist real for configuration files (#157). It was
// documented as required and never enforced - the parser was built with an empty
// whitelist that meant "allow everything" - so a variable substituted the same
// with a whitelist that excluded it, one that included it, and none at all.
// SQL templates had their own, working, whitelist.
//
// The policy is applied to the parser every endpoint file is loaded through
// too, so the rule holds for all configuration YAML, including runtime
// endpoint creation and reloads.
void ConfigManager::applyEnvironmentPolicy() {
    std::vector<std::string> whitelist;

    // Read from the RAW text, not through the parser that resolves things. A
    // config is often not valid YAML until its `{{env.NAME}}` references are
    // substituted (`{{env.DIR}}/sqls`, an env variable in an include path), and a
    // probe that needed valid YAML lost the whitelist for exactly those files -
    // then the real parse rejected variables that WERE listed.
    YAML::Node root;
    try {
        root = ExtendedYamlParser::loadWithoutResolving(config_file);
    } catch (const std::exception&) {
        // A file that is not YAML even so is not diagnosed here: the real parse
        // that follows reports it, in the ordinary way, under an empty whitelist.
    }

    if (root && root.IsMap()) {
        // Here and not only in parseMainConfig(): no other mistake may be reported instead, because
        // `flapi pack --skip-validation` packs whatever else is wrong.
        refuseRemovedDuckLakeBlock(root);

        // `environment-whitelist:` at the TOP level is read by nothing. The shipped
        // S3/GCS/Azure examples had one, so anyone copying them believed
        // variables were restricted when nothing was - the same trap as a
        // `server:` block (#153), on a security setting, so it fails closed.
        if (root["environment-whitelist"]) {
            throw ConfigurationError(
                "`environment-whitelist` at the top level is never read, so it "
                "restricts nothing. Move it under `template:` as "
                "`template.environment-whitelist`.",
                "environment-whitelist");
        }

        const YAML::Node tmpl = root["template"];
        if (tmpl && tmpl.IsMap() && tmpl["environment-whitelist"]) {
            const YAML::Node list = tmpl["environment-whitelist"];
            if (!list.IsSequence()) {
                throw ConfigurationError(
                    "`template.environment-whitelist` must be a list of regular "
                    "expressions, one per allowed variable name.",
                    "template.environment-whitelist");
            }
            for (const auto& item : list) {
                if (!item.IsScalar()) {
                    throw ConfigurationError(
                        "every entry of `template.environment-whitelist` must be a "
                        "regular expression string.",
                        "template.environment-whitelist");
                }
                const std::string pattern = item.as<std::string>();
                // Compiled here so a typo is a startup error naming the pattern,
                // not a std::regex_error escaping from the middle of a parse.
                try {
                    const std::regex compiled(pattern);
                    (void)compiled;
                } catch (const std::regex_error& e) {
                    throw ConfigurationError(
                        "invalid regular expression '" + pattern +
                            "' in `template.environment-whitelist`: " + e.what(),
                        "template.environment-whitelist");
                }
                whitelist.push_back(pattern);
            }
        }
    }

    std::lock_guard<MovableMutex> parser_guard(yaml_parser_mutex);
    yaml_parser.setEnvironmentPolicy(std::move(whitelist), /*error_on_unlisted=*/true);
}

ExtendedYamlParser ConfigManager::endpointYamlParser() const {
    std::lock_guard<MovableMutex> parser_guard(yaml_parser_mutex);
    return yaml_parser;
}

const std::vector<std::string>& ConfigManager::KnownTopLevelKeys() {
    // Every top-level key this file reads, plus `version` (inert metadata that
    // shipped examples carry) and `environment-whitelist` (rejected with its own
    // error by applyEnvironmentPolicy). scripts/check_known_config_keys.sh fails
    // when a reader is added to this file without its key being listed here.
    // `server` and `ducklake` are read only to be refused with their own error.
    static const std::vector<std::string> keys = {
        "project-name", "project-description", "server-name", "http-port", "http-host",
        "log-level", "stall-timeout-s", "log-format", "log-http-requests", "cache-schema", "telemetry",
        "template", "duckdb", "cache", "ducklake", "audit", "tracing", "storage", "mcp", "http",
        "heartbeat", "connections", "rate_limit", "cors", "enforce-https", "auth",
        "cli", "dashboards", "version", "environment-whitelist", "server", "duckdb-hardening",
        "max-request-body-bytes"};
    return keys;
}

void ConfigManager::warnOnUnknownTopLevelKeys() const {
    // A key nothing reads silently does nothing - the class of bug behind #151,
    // #153 and #157. Warn rather than fail: operators carry their own annotation
    // keys, and this must not stop a working config from starting.
    static const std::vector<std::pair<std::string, std::string>> hints = {
        {"rate-limit", "did you mean the global `rate_limit` (underscore)? `rate-limit` is the per-endpoint key"},
        {"https", "did you mean `enforce-https`?"},
        {"description", "did you mean `project-description`?"},
        {"name", "did you mean `project-name`?"},
        {"port", "did you mean `http-port`?"},
        {"host", "did you mean `http-host`?"},
        {"template-source", "`template-source` belongs in an endpoint file, not the main configuration"},
    };
    if (!config.IsMap()) {
        return;
    }
    const auto& known = KnownTopLevelKeys();
    for (const auto& entry : config) {
        if (!entry.first.IsScalar()) {
            continue;
        }
        const auto key = entry.first.Scalar();
        if (std::find(known.begin(), known.end(), key) != known.end()) {
            continue;
        }
        std::string hint;
        for (const auto& h : hints) {
            if (h.first == key) {
                hint = ": " + h.second;
            }
        }
        CROW_LOG_WARNING << "Unknown top-level configuration key `" << key
                         << "` is ignored; nothing reads it" << hint << ".";
    }
}

void ConfigManager::warnOnInertKeys() const {
    // Keys that are parsed - so they are not "unknown" (#160) - but that no
    // code acts on. An operator who sets one believes it does something.
    // Warn, do not fail: none of them changes how a working config behaves.
    if (config["server-name"]) {
        CROW_LOG_WARNING << "Configuration key `server-name` has no effect: nothing reads it. "
                            "Remove it; the HTTP bind address is `http-host`.";
    }
    if (config["storage"] && !PathSchemeUtils::IsRemotePath(template_config.path)) {
        CROW_LOG_WARNING << "Configuration block `storage:` has no effect: it only configures "
                            "the cache for REMOTE template paths (s3://, gs://, az://, https://), "
                            "and `template.path` is local.";
    }
    const auto connections_node = config["connections"];
    if (connections_node && connections_node.IsMap()) {
        for (const auto& connection : connections_node) {
            if (!connection.second.IsMap()) {
                continue;
            }
            const std::string name = connection.first.as<std::string>();
            for (const char* key : {"log-queries", "log-parameters", "allow"}) {
                if (connection.second[key]) {
                    CROW_LOG_WARNING << "Configuration key `connections." << name << "." << key
                                     << "` has no effect: nothing reads it. Remove it.";
                }
            }
        }
    }
}

void ConfigManager::parseMainConfig() {
    try {
        CROW_LOG_INFO << "Parsing main configuration";
        base_path = config_file.parent_path();
        if (PathSchemeUtils::IsRemotePath(config_file.string())) {
            // The directory of a remote config URL keeps the URL's ?query (a signature that every
            // sibling file needs); parent_path() of the whole URL would drop it.
            const std::string full = config_file.string();
            const std::string no_query = PathSchemeUtils::StripQuery(full);
            const auto slash = no_query.find_last_of('/');
            base_path = no_query.substr(0, slash == std::string::npos ? 0 : slash) + full.substr(no_query.size());
        }

        // flAPI has no `server:` block, and refusing one is deliberate (#153).
        // `server: {port, host}` appeared in the config-system spec and in a
        // shipped example, and NOTHING ever read it: an operator who set
        // `server.port: 9000` got a server on 8080 and no explanation. A bind
        // port is the setting where "silently ignored" does the most damage -
        // traffic goes to the wrong place - and no value of `server:` has ever
        // done anything, so rejecting it changes nothing about how a server
        // behaves - but a config that still carries it will no longer start.
        // Unlike the dead mcp.* keys (#151), which only warn: those are inert
        // metadata, this one misdirects traffic.
        //
        // Presence, not shape: `server: true` and an empty `server:` are as
        // wrong as `server: {port: 9000}`, and one message serves all of them.
        //
        // FIRST, before any other key is read. Checked after project-name and
        // http-port, a config with a `server:` block and one other mistake
        // reported only the other mistake - and the operator fixed that and
        // hit this one on the next run.
        if (config["server"]) {
            throw ConfigurationError(
                "flAPI has no `server:` block; it was never read, so anything set "
                "under it had no effect. Configure the HTTP server with the "
                "top-level `http-port` and `http-host` keys, or with "
                "--port/-p and --host, or the FLAPI_PORT and FLAPI_HOST "
                "environment variables.",
                "server");
        }
        refuseRemovedDuckLakeBlock(config);   // again: an include may have brought it in

        warnOnUnknownTopLevelKeys();

        project_name = safeGet<std::string>(config, "project-name", "project-name");
        project_description = safeGet<std::string>(config, "project-description", "project-description", "");
        server_name = safeGet<std::string>(config, "server-name", "server-name", "localhost");
        http_port = safeGet<int>(config, "http-port", "http-port", 8080);
        http_host = safeGet<std::string>(config, "http-host", "http-host", "0.0.0.0");
        // Top-level and kebab-case, matching http-port / http-host.
        log_level = safeGet<std::string>(config, "log-level", "log-level", "info");
        if (log_level == "warn") {
            log_level = "warning";
        }
        // An unknown level used to fall through set_log_level() to info,
        // silently - the same value on the command line is a startup error.
        if (log_level != "debug" && log_level != "info" &&
            log_level != "warning" && log_level != "error") {
            throw ConfigurationError("invalid log level '" + log_level +
                                         "'; must be one of: debug, info, warning (or warn), error",
                                     "log-level");
        }
        stall_timeout_s = safeGet<int>(config, "stall-timeout-s", "stall-timeout-s", 60);
        if (stall_timeout_s < 0) {
            throw std::runtime_error("stall-timeout-s must be 0 (disabled) or positive; got "
                                     + std::to_string(stall_timeout_s));
        }
        max_request_body_bytes = safeGet<int64_t>(config, "max-request-body-bytes", "max-request-body-bytes",
                                                   kDefaultMaxRequestBodyBytes);
        if (max_request_body_bytes < 0) {
            throw ConfigurationError("max-request-body-bytes must be 0 (no limit) or positive; got " +
                                         std::to_string(max_request_body_bytes),
                                     "max-request-body-bytes");
        }
        log_format = safeGet<std::string>(config, "log-format", "log-format", "text");
        // Read before the endpoint files: a remote template.path is fetched
        // while they load, and those fetches are logged too. The environment
        // variable FLAPI_LOG_HTTP_REQUESTS wins when set.
        log_http_requests = ResolveHttpRequestLog(
            safeGet<bool>(config, "log-http-requests", "log-http-requests", false));
        if (log_http_requests) {
            CROW_LOG_WARNING << "Logging every DuckDB HTTP request (log-http-requests / FLAPI_LOG_HTTP_REQUESTS): "
                                "a debugging switch, not for production - request URLs, and so request "
                                "parameters, reach the log";
        }

        CROW_LOG_DEBUG << "Project Name: " << project_name;
        CROW_LOG_DEBUG << "Server Name: " << server_name;
        CROW_LOG_DEBUG << "HTTP Host: " << http_host;
        CROW_LOG_DEBUG << "HTTP Port: " << http_port;

        parseHttpsConfig();
        parseCorsConfig();
        parseHttpConfig();
        parseConnections();
        parseRateLimitConfig();
        parseAuthConfig();
        parseDuckDBConfig();
        parseDuckDBHardeningConfig();
        parseCacheConfig();
        parseMCPConfig();
        parseAuditConfig();
        parseTracingConfig();
        parseStorageConfig();
        parseTemplateConfig();
        parseDashboardsConfig();
        parseGlobalHeartbeatConfig();
        validateDuckDBHardeningPolicy();
        warnOnInertKeys();

        if (config["cache-schema"]) {
            cache_schema = safeGet<std::string>(config, "cache-schema", "cache-schema");
            CROW_LOG_DEBUG << "Cache Schema: " << cache_schema;
        }

        if (config["telemetry"]) {
            telemetry_enabled = safeGet<bool>(config["telemetry"], "enabled", "telemetry.enabled", true);
            telemetry_sample_rate = safeGet<double>(config["telemetry"], "sample_rate", "telemetry.sample_rate", 1.0);
            CROW_LOG_DEBUG << "Telemetry Enabled: " << telemetry_enabled
                           << ", sample_rate: " << telemetry_sample_rate;
        }
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "Error in parseMainConfig: " << e.what();
        throw;
    }
}

// Template configuration methods
void ConfigManager::parseTemplateConfig() {
    CROW_LOG_INFO << "Parsing template configuration";
    auto template_node = config["template"];
    if (template_node) {
        template_config.path = template_node["path"].as<std::string>();
        if (PathSchemeUtils::IsRemotePath(template_config.path)) {
            // s3://, gs://, az://, http(s)://: NOT a filesystem path. Joining it onto
            // the config directory and normalising turned `s3://bucket/x` into
            // `<cwd>/s3:/bucket/x` (#219). Kept as written, minus a trailing slash.
            while (template_config.path.size() > 1 && template_config.path.back() == '/') {
                template_config.path.pop_back();
            }
        } else {
        std::filesystem::path template_path_relative(template_config.path);
        std::filesystem::path joined;
        if (PathSchemeUtils::IsRemotePath(base_path.string())) {
            // A remote config (--config http://host/dir/flapi.yaml): relative
            // template paths resolve against its URL, textually.
            template_config.path = PathSchemeUtils::JoinUrl(base_path.string(), template_config.path);
        } else {
        joined = (base_path / template_path_relative).lexically_normal();
        // In bundled mode the template path is a bundle-relative key
        // (e.g. "sqls"), not a filesystem path. Calling absolute() would
        // turn it into "/cwd/sqls" which the EmbeddedArchiveFileProvider
        // would fail to look up.
        if (FileProviderFactory::GetBundleContents() != nullptr) {
            template_config.path = joined.string();
        } else {
            // Normalised AFTER absolute(): with a relative base path, `../sqls`
            // stayed `/cwd/../sqls`, and every template under it then "contained
            // path traversal" in --validate-config.
            template_config.path = std::filesystem::absolute(joined).lexically_normal().string();
        }
        }
        }
        CROW_LOG_DEBUG << "Template Path: " << template_config.path;

        if (template_node["environment-whitelist"]) {
            template_config.environment_whitelist = template_node["environment-whitelist"].as<std::vector<std::string>>();
            std::stringstream whitelist_stream;
            for (const auto& item : template_config.environment_whitelist) {
                try {
                    CompiledWhitelistPattern(item);  // validate once, at load
                } catch (const std::regex_error& e) {
                    throw ConfigurationError("Invalid regular expression '" + item + "': " + e.what(),
                                             "template.environment-whitelist");
                }
                whitelist_stream << item << " ";
            }   
            CROW_LOG_DEBUG << "Environment Whitelist: " << whitelist_stream.str();
        }

        template_config.strict_endpoint_keys =
            safeGet<bool>(template_node, "strict-endpoint-keys", "template.strict-endpoint-keys", false);
        template_config.endpoint_extension_keys.clear();
        if (template_node["endpoint-extension-keys"]) {
            const auto keys_node = template_node["endpoint-extension-keys"];
            if (!keys_node.IsSequence()) {
                throw ConfigurationError("must be a list of key names", "template.endpoint-extension-keys");
            }
            for (const auto& key_node : keys_node) {
                const std::string key = key_node.IsScalar() ? key_node.Scalar() : "";
                if (auto problem = EndpointConfigParser::ExtensionKeyProblem(key); !problem.empty()) {
                    throw ConfigurationError(problem, "template.endpoint-extension-keys");
                }
                template_config.endpoint_extension_keys.push_back(key);
            }
        }
    } else {
        CROW_LOG_ERROR << "Template configuration is missing in flapi.yaml";
        throw std::runtime_error("Template configuration is missing in flapi.yaml");
    }
}

const TemplateConfig& ConfigManager::getTemplateConfig() const {
    return template_config;
}

void ConfigManager::registerEndpointExtensionKey(const std::string& key) {
    if (auto problem = EndpointConfigParser::ExtensionKeyProblem(key); !problem.empty()) {
        throw std::invalid_argument("registerEndpointExtensionKey: " + problem);
    }
    registered_endpoint_extension_keys_.push_back(key);
}

std::vector<std::string> ConfigManager::getEndpointExtensionKeys() const {
    std::vector<std::string> keys = template_config.endpoint_extension_keys;
    keys.insert(keys.end(), registered_endpoint_extension_keys_.begin(),
                registered_endpoint_extension_keys_.end());
    std::sort(keys.begin(), keys.end());
    keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
    return keys;
}

// DuckDB configuration methods
void ConfigManager::parseDuckDBConfig() {
    CROW_LOG_INFO << "Parsing DuckDB configuration";

    duckdb_config.default_extensions = DefaultExtensions();
    
    if (config["duckdb"]) {
        auto duckdb_node = config["duckdb"];
        for (const auto& setting : duckdb_node) {
            std::string key = setting.first.as<std::string>();
            if (key == "default-extensions") {
                // A list - read before the scalar conversion below, which throws on one.
                if (!setting.second.IsSequence()) {
                    throw ConfigurationError("duckdb.default-extensions must be a list, e.g. [httpfs, parquet]",
                                             "duckdb.default-extensions");
                }
                duckdb_config.default_extensions.clear();
                for (const auto& extension : setting.second) {
                    duckdb_config.default_extensions.push_back(extension.as<std::string>());
                }
                continue;
            }
            if (key == "allow-unsigned-extensions" || key == "allow_unsigned_extensions") {
                duckdb_config.allow_unsigned_extensions =
                    safeGet<bool>(duckdb_node, key, "duckdb." + key, true);
                CROW_LOG_DEBUG << "\tDuckDB Allow Unsigned Extensions: "
                               << (duckdb_config.allow_unsigned_extensions ? "true" : "false");
                continue;
            }
            std::string value = setting.second.as<std::string>();
            if (key == "db_path") {
                duckdb_config.db_path = value;
                CROW_LOG_DEBUG << "\tDuckDB Path: " << duckdb_config.db_path;
            } else {
                duckdb_config.settings[key] = value;
                CROW_LOG_DEBUG << "\tDuckDB Setting: " << key << " = " << value;
            }
        }
    }

    // Image- and bundle-level defaults. Precedence: config > FLAPI_EXTENSION_DIRECTORY >
    // extensions embedded by `flapi pack --with-extensions`.
    const auto bundled = BundledExtensionDirectory();
    if (duckdb_config.settings.count("extension_directory") == 0) {
        if (const char* dir = std::getenv("FLAPI_EXTENSION_DIRECTORY"); dir != nullptr && *dir != '\0') {
            duckdb_config.settings["extension_directory"] = dir;
        } else if (bundled) {
            duckdb_config.settings["extension_directory"] = bundled->string();
        }
    }
    // A bundle that carries its extensions starts offline unless told otherwise.
    duckdb_config.offline_extensions = ExtensionsOfflineRequested();
}

const DuckDBConfig& ConfigManager::getDuckDBConfig() const {
    return duckdb_config;
}

std::string ConfigManager::getDuckDBPath() const {
    return duckdb_config.db_path.empty() ? ":memory:" : duckdb_config.db_path;
}

std::string ConfigManager::getCacheCatalog() const {
    if (usesDuckLake()) {
        return cache_config.ducklake.alias;
    }
    if (!main_database_name_.empty()) {
        return main_database_name_;
    }
    // Not open yet (or never, for --validate-config).
    const std::string path = getDuckDBPath();
    return path == ":memory:" ? "memory" : std::filesystem::path(path).stem().string();
}

bool ConfigManager::hasNativeCaches() const {
    const auto endpoints = getEndpoints();
    return !usesDuckLake() && std::any_of(endpoints->begin(), endpoints->end(), [](const EndpointConfig& endpoint) {
        return endpoint.cache.enabled && !endpoint.cache.table.empty();
    });
}

bool ConfigManager::isRemoteConfig() const {
    return PathSchemeUtils::IsRemotePath(config_file.string());
}

// duckdb-hardening (#253, #262, #266). Read here, applied by DatabaseManager::applyExternalAccessPolicy
// once startup is done. A security block, so a typo fails instead of silently meaning auto.
void ConfigManager::parseDuckDBHardeningConfig() {
    duckdb_hardening_config = DuckDBHardeningConfig{};
    const auto node = config["duckdb-hardening"];
    if (node) {
        if (!node.IsMap()) {
            throw ConfigurationError("`duckdb-hardening` must be a mapping with external-access, "
                                     "allowed-directories and allowed-paths",
                                     "duckdb-hardening");
        }
        for (const auto& entry : node) {
            const auto key = entry.first.as<std::string>();
            if (key != "external-access" && key != "allowed-directories" && key != "allowed-paths") {
                throw ConfigurationError("unknown key `duckdb-hardening." + key +
                                             "`; the keys are external-access, allowed-directories and allowed-paths",
                                         "duckdb-hardening." + key);
            }
        }

        if (node["external-access"]) {
            const auto mode = safeGet<std::string>(node, "external-access", "duckdb-hardening.external-access");
            if (mode == "auto") {
                duckdb_hardening_config.configured_external_access = ExternalAccessMode::Auto;
            } else if (mode == "full") {
                duckdb_hardening_config.configured_external_access = ExternalAccessMode::Full;
            } else if (mode == "restricted") {
                duckdb_hardening_config.configured_external_access = ExternalAccessMode::Restricted;
            } else {
                throw ConfigurationError("invalid duckdb-hardening.external-access '" + mode +
                                             "'; must be one of: auto, full, restricted",
                                         "duckdb-hardening.external-access");
            }
        }

        // Made absolute HERE, against the working directory, so the startup log line and
        // the allow list show exactly what is allowed (DuckDB 2.0.1 would canonicalise a
        // relative entry the same way). `file://` is stripped: DuckDB compares plain paths.
        const auto read_list = [&](const YAML::Node& list, const char* key, bool directories) {
            std::vector<std::string> out;
            if (!list) {
                return out;
            }
            const std::string yaml_path = std::string("duckdb-hardening.") + key;
            if (!list.IsSequence()) {
                throw ConfigurationError("`" + yaml_path + "` must be a list of paths", yaml_path);
            }
            for (const auto& item : list) {
                if (!item.IsScalar() || item.Scalar().empty()) {
                    throw ConfigurationError("every entry of `" + yaml_path + "` must be a non-empty path", yaml_path);
                }
                std::string value = item.Scalar();
                if (value.rfind("file://", 0) == 0) {
                    value = value.substr(7);
                }
                if (value.find("://") == std::string::npos) {
                    value = std::filesystem::absolute(std::filesystem::path(value)).lexically_normal().string();
                }
                if (directories && value.back() != '/') {
                    value += '/';
                }
                out.push_back(value);
            }
            return out;
        };
        duckdb_hardening_config.allowed_directories =
            read_list(node["allowed-directories"], "allowed-directories", true);
        duckdb_hardening_config.allowed_paths = read_list(node["allowed-paths"], "allowed-paths", false);
    }

    // Apply operator-side external-access floor (#262): effective = max(floor, configured),
    // where restricted > full. Runs even when `duckdb-hardening:` is omitted.
    ExternalAccessFloor floor = ExternalAccessFloor::None;
    try {
        floor = CurrentExternalAccessFloor();
    } catch (const std::invalid_argument& e) {
        throw ConfigurationError(e.what(), "FLAPI_EXTERNAL_ACCESS_FLOOR");
    }
    duckdb_hardening_config.external_access =
        (floor == ExternalAccessFloor::Restricted)
            ? ExternalAccessMode::Restricted
            : duckdb_hardening_config.configured_external_access;
}

void ConfigManager::validateDuckDBHardeningPolicy() const {
    const bool effective_restricted =
        (duckdb_hardening_config.external_access == ExternalAccessMode::Restricted) ||
        (duckdb_hardening_config.external_access == ExternalAccessMode::Auto && isRemoteConfig());
    if (!effective_restricted) {
        return;
    }

    if (duckdb_config.allow_unsigned_extensions) {
        const std::string warning =
            "duckdb.allow-unsigned-extensions is true while external-access is restricted; "
            "unsigned extensions can still load if reachable. Set duckdb.allow-unsigned-extensions: false "
            "to disallow unsigned DuckDB extensions.";
        CROW_LOG_WARNING << warning;
        if (std::find(load_warnings_.begin(), load_warnings_.end(), warning) == load_warnings_.end()) {
            load_warnings_.push_back(warning);
        }
    }

    const auto reject_if_http_userinfo = [](const std::string& url, const std::string& key_label,
                                            const std::string& yaml_path) {
        if (PathSchemeUtils::IsHttpPath(url) && PathSchemeUtils::HasUrlUserinfo(url)) {
            throw ConfigurationError(
                "URL userinfo (user@ or user:pass@) is not allowed in " + key_label +
                    " under external-access: restricted: " + PathSchemeUtils::RedactUrl(url),
                yaml_path);
        }
    };

    reject_if_http_userinfo(config_file.string(), "remote config URL (`--config` / `FLAPI_CONFIG`)", "config");
    for (const auto& dir : duckdb_hardening_config.allowed_directories) {
        reject_if_http_userinfo(dir, "`duckdb-hardening.allowed-directories`", "duckdb-hardening.allowed-directories");
    }
    for (const auto& path : duckdb_hardening_config.allowed_paths) {
        reject_if_http_userinfo(path, "`duckdb-hardening.allowed-paths`", "duckdb-hardening.allowed-paths");
    }
    reject_if_http_userinfo(template_config.path, "`template.path`", "template.path");
    if (cache_config.usesDuckLake()) {
        reject_if_http_userinfo(cache_config.ducklake.data_path, "`cache.ducklake.data-path`",
                                "cache.ducklake.data-path");
    }
}

// Cache configuration methods
namespace {

// Whether `parent.key` has settings to read. A key without a value counts as absent; a scalar or a
// list is refused by name rather than read as "nothing set".
bool hasBlock(const YAML::Node& parent, const std::string& key, const std::string& path) {
    const auto node = parent[key];
    if (!node || node.IsNull()) {
        return false;
    }
    if (!node.IsMap()) {
        throw ConfigurationError("`" + path + "` must be a block of settings", path);
    }
    return true;
}

// Warns about keys of a `cache:` block that nothing reads. Endpoint files have a block of the
// same name, so an endpoint's key in the main configuration is the likeliest mistake.
void warnOnUnknownCacheKeys(const YAML::Node& node, const std::string& path, const std::set<std::string>& known) {
    static const std::set<std::string> endpoint_keys = {
        "table", "schema", "schedule", "primary-key", "cursor", "template-file", "retention",
        "invalidate-on-write", "refresh-on-write", "delete-handling", "rollback-window"};
    for (const auto& entry : node) {
        const auto key = entry.first.Scalar();
        if (known.count(key) > 0) {
            continue;
        }
        std::string hint;
        if (key == "enabled" && (path == "cache" || path == "cache.ducklake")) {
            hint = ": `cache.backend: ducklake` selects DuckLake, and caching itself is switched on per endpoint";
        } else if (path == "cache" && endpoint_keys.count(key) > 0) {
            hint = ": it belongs in the `cache:` block of an endpoint file";
        }
        CROW_LOG_WARNING << "Configuration key `" << path << "." << key << "` is ignored; nothing reads it"
                         << hint << ".";
    }
}

} // namespace

// The top-level `ducklake:` block until v26.12. Refused rather than translated: read as "no cache
// settings" it would silently move every cache to the native backend. Names keys, never values: a
// metadata-path is often a DSN with a password in it.
void ConfigManager::refuseRemovedDuckLakeBlock(const YAML::Node& root) {
    const auto node = root["ducklake"];
    if (!node) {
        return;
    }
    std::ostringstream message;
    message << "the top-level `ducklake:` block was replaced by `cache:`. ";
    // `enabled` was off by default: a block without it configured nothing. A value that is not a
    // boolean was meant as something, so it gets the mapping.
    if (!node.IsMap() || !node["enabled"] || !node["enabled"].as<bool>(true)) {
        message << "Remove the block: without `enabled: true` it configured nothing. To keep caches in DuckLake, set "
                   "`cache.backend: ducklake` and `cache.ducklake`.";
    } else {
        // One line: the log escapes line breaks.
        message << "Set `cache.backend: ducklake` and move the settings";
        const char* separator = ": ";
        for (const auto& entry : node) {
            const auto key = entry.first.Scalar();
            if (key != "enabled") {
                const bool shared = key == "warmup" || key == "scheduler";
                message << separator << "ducklake." << key << " -> " << (shared ? "cache." : "cache.ducklake.") << key;
                separator = ", ";
            }
        }
        message << ".";
    }
    message << " See section 2.5 of https://github.com/DataZooDE/flapi/blob/main/docs/CONFIG_REFERENCE.md";
    throw RemovedDuckLakeBlockError(message.str());
}

void ConfigManager::parseCacheConfig() {
    cache_config = GlobalCacheConfig{};

    const auto node = config["cache"];
    if (!node || node.IsNull()) {
        return;
    }
    if (!node.IsMap()) {
        throw ConfigurationError("`cache` must be a block, e.g. `cache: {backend: ducklake}`", "cache");
    }
    warnOnUnknownCacheKeys(node, "cache", {"backend", "warmup", "scheduler", "ducklake"});

    const auto backend = safeGet<std::string>(node, "backend", "cache.backend", std::string("native"));
    if (backend == "ducklake") {
        cache_config.backend = CacheBackend::DuckLake;
    } else if (backend != "native") {
        throw ConfigurationError("Invalid cache backend '" + backend + "'. Expected native or ducklake", "cache.backend");
    }

    if (node["warmup"]) {
        cache_config.warmup = parseWarmupNode(node["warmup"], "cache.warmup");
    }

    if (hasBlock(node, "scheduler", "cache.scheduler")) {
        const auto scheduler = node["scheduler"];
        warnOnUnknownCacheKeys(scheduler, "cache.scheduler", {"enabled", "scan-interval"});
        if (scheduler["enabled"]) {
            cache_config.scheduler.enabled = safeGet<bool>(scheduler, "enabled", "cache.scheduler.enabled", true);
            cache_config.scheduler.enabled_explicit = true;
        }
        if (scheduler["scan-interval"]) {
            cache_config.scheduler.scan_interval =
                safeGet<std::string>(scheduler, "scan-interval", "cache.scheduler.scan-interval");
            if (!TimeInterval::parseInterval(*cache_config.scheduler.scan_interval)) {
                throw ConfigurationError("Invalid scheduler scan-interval '" + *cache_config.scheduler.scan_interval +
                                         "': expected <positive number>[s|m|h|d], e.g. 1s, 30s, 5m",
                                         "cache.scheduler.scan-interval");
            }
        }
    }

    if (cache_config.usesDuckLake()) {
        if (!node["ducklake"] || !node["ducklake"].IsMap()) {
            if (!host_ducklake_alias_.empty()) {
                cache_config.ducklake.alias = host_ducklake_alias_;
            } else {
                throw ConfigurationError("`cache.backend: ducklake` needs a `cache.ducklake` block with at least "
                                         "`metadata-path` and `data-path`", "cache.ducklake");
            }
        } else {
            parseCacheDuckLakeConfig(node["ducklake"]);
        }
    } else if (node["ducklake"]) {
        // Not a warning: a migration that forgot `backend` would start on the native backend, and
        // instances that shared one cache would each build their own.
        throw ConfigurationError("`cache.ducklake` is only used with `backend: ducklake`. Add that line under "
                                 "`cache:`, or remove the block to use the native backend", "cache.ducklake");
    }
}

void ConfigManager::parseCacheDuckLakeConfig(const YAML::Node& node) {
    auto& ducklake = cache_config.ducklake;
    // Both were in the old `ducklake:` block, so they arrive here when the whole block is moved. Only
    // warned about, `warmup: never` would run the populate queries it was there to prevent.
    for (const std::string key : {"warmup", "scheduler"}) {
        if (node[key]) {
            throw ConfigurationError("`" + key + "` applies to both backends: move it to `cache." + key + "`",
                                     "cache.ducklake." + key);
        }
    }
    warnOnUnknownCacheKeys(node, "cache.ducklake",
                           {"alias", "metadata-path", "data-path", "override-data-path", "read-only", "retention",
                            "compaction", "data-inlining-row-limit"});

    for (const std::string key : {"metadata-path", "data-path"}) {
        // yaml-cpp reads an empty value as the text "null": a catalog of that name would be created.
        if (node[key] && (node[key].IsNull() || (node[key].IsScalar() && node[key].Scalar().empty()))) {
            throw ConfigurationError("`" + key + "` is empty", "cache.ducklake." + key);
        }
    }

    const std::string default_alias = host_ducklake_alias_.empty() ? std::string("cache") : host_ducklake_alias_;
    ducklake.alias = safeGet<std::string>(node, "alias", "cache.ducklake.alias", default_alias);
    if (host_ducklake_alias_.empty()) {
        ducklake.metadata_path = safeGet<std::string>(node, "metadata-path", "cache.ducklake.metadata-path");
        ducklake.data_path = safeGet<std::string>(node, "data-path", "cache.ducklake.data-path");
    } else {
        ducklake.metadata_path = safeGet<std::string>(node, "metadata-path", "cache.ducklake.metadata-path", std::string());
        ducklake.data_path = safeGet<std::string>(node, "data-path", "cache.ducklake.data-path", std::string());
    }
    ducklake.override_data_path = safeGet<bool>(node, "override-data-path", "cache.ducklake.override-data-path", false);
    ducklake.read_only = safeGet<bool>(node, "read-only", "cache.ducklake.read-only", false);

    if (hasBlock(node, "retention", "cache.ducklake.retention")) {
        const auto retention = node["retention"];
        warnOnUnknownCacheKeys(retention, "cache.ducklake.retention", {"keep-last-snapshots", "max-snapshot-age"});
        if (retention["keep-last-snapshots"]) {
            ducklake.retention.keep_last_snapshots = safeGet<std::size_t>(
                retention, "keep-last-snapshots", "cache.ducklake.retention.keep-last-snapshots");
        }
        if (retention["max-snapshot-age"]) {
            ducklake.retention.max_snapshot_age = safeGet<std::string>(
                retention, "max-snapshot-age", "cache.ducklake.retention.max-snapshot-age");
        }
    }

    if (hasBlock(node, "compaction", "cache.ducklake.compaction")) {
        const auto compaction = node["compaction"];
        warnOnUnknownCacheKeys(compaction, "cache.ducklake.compaction", {"enabled", "schedule", "delete-threshold"});
        ducklake.compaction.enabled = safeGet<bool>(compaction, "enabled", "cache.ducklake.compaction.enabled", false);
        if (compaction["schedule"]) {
            ducklake.compaction.schedule =
                safeGet<std::string>(compaction, "schedule", "cache.ducklake.compaction.schedule");
            // Refused at load, like cache.schedule: it used to be checked only for
            // presence, and compaction ran every 24 h whatever it said.
            if (!TimeInterval::parseSchedule(*ducklake.compaction.schedule)) {
                throw ConfigurationError("Invalid compaction schedule '" + *ducklake.compaction.schedule +
                                         "': expected <positive number>[s|m|h|d] or @hourly, @daily, @midnight, @weekly",
                                         "cache.ducklake.compaction.schedule");
            }
            if (!ducklake.compaction.enabled) {
                CROW_LOG_WARNING << "cache.ducklake.compaction.schedule has no effect unless compaction.enabled: true";
            }
        }
        if (compaction["delete-threshold"]) {
            const double threshold =
                safeGet<double>(compaction, "delete-threshold", "cache.ducklake.compaction.delete-threshold");
            if (!(threshold > 0.0 && threshold <= 1.0)) {
                throw ConfigurationError("Invalid compaction delete-threshold " + std::to_string(threshold) +
                                         ": expected a fraction of deleted rows, 0 < x <= 1 (e.g. 0.2)",
                                         "cache.ducklake.compaction.delete-threshold");
            }
            ducklake.compaction.delete_threshold = threshold;
        }
    }

    if (node["data-inlining-row-limit"]) {
        ducklake.data_inlining_row_limit =
            safeGet<std::size_t>(node, "data-inlining-row-limit", "cache.ducklake.data-inlining-row-limit");
    }

    // Resolve relative paths against base path
    ducklake.metadata_path = makePathRelativeToBasePathIfNecessary(ducklake.metadata_path);
    ducklake.data_path = makePathRelativeToBasePathIfNecessary(ducklake.data_path);
}

// Storage configuration methods
std::shared_ptr<AuditLogger> ConfigManager::getAuditLogger() const {
    // Built eagerly at the end of parseAuditConfig() - the comment here used to
    // claim that while the code below it initialised lazily. That was harmless
    // while the only caller was MCPToolHandler's constructor on the bootstrap
    // thread, but RequestContextMiddleware now reaches it from every Crow worker,
    // and a first concurrent burst could construct two AuditLogger objects, each
    // with its own write mutex over the same stream - interleaving lines and
    // defeating the atomic-whole-line guarantee. A plain read cannot race.
    return audit_logger_;
}

void ConfigManager::parseAuditConfig() {
    CROW_LOG_INFO << "Parsing audit configuration";
    audit_config = AuditConfig{};  // Reset to defaults (enabled=false)

    if (!config["audit"]) {
        CROW_LOG_DEBUG << "Audit configuration not found, using defaults (enabled=false)";
        return;
    }

    auto audit_node = config["audit"];
    audit_config.enabled = safeGet<bool>(audit_node, "enabled", "audit.enabled", false);
    audit_config.sink = safeGet<std::string>(audit_node, "sink", "audit.sink", "stdout");
    audit_config.path = safeGet<std::string>(audit_node, "path", "audit.path", "");

    if (audit_node["redact"]) {
        for (const auto& key_node : audit_node["redact"]) {
            audit_config.redact_keys.insert(key_node.as<std::string>());
        }
    }

    CROW_LOG_DEBUG << "Audit enabled: " << (audit_config.enabled ? "true" : "false");
    CROW_LOG_DEBUG << "Audit sink: " << audit_config.sink;
    if (!audit_config.path.empty()) {
        CROW_LOG_DEBUG << "Audit path: " << audit_config.path;
    }

    if (audit_config.enabled) {
        if (audit_config.sink != "stdout" && audit_config.sink != "file" && audit_config.sink != "null") {
            throw std::runtime_error("audit log: unknown sink '" + audit_config.sink + "'");
        }
        if (audit_config.sink == "file" && audit_config.path.empty()) {
            throw std::runtime_error("audit log: cannot open ");
        }
    }

    // Construct here, on the single-threaded configuration path, so that
    // getAuditLogger() is a plain read for every request thread. Skipped
    // during --validate-config / pack validation so no audit file is created.
    if (open_audit_sink_) {
        audit_logger_ = std::make_shared<AuditLogger>(audit_config);
    } else {
        audit_logger_.reset();
    }
}

void ConfigManager::parseHttpConfig() {
    http_config = HttpConfig{};
    if (!config["http"]) {
        return;
    }
    const auto& http_node = config["http"];
    if (!http_node.IsMap()) {
        throw ConfigurationError("'http' must be a YAML map", "http");
    }
    for (const auto& kv : http_node) {
        if (!kv.first.IsScalar()) {
            continue;
        }
        const std::string key = kv.first.Scalar();
        if (key != "trusted-proxies") {
            CROW_LOG_WARNING << "Unknown configuration key `http." << key << "` is ignored; nothing reads it.";
        }
    }
    if (const auto proxies = http_node["trusted-proxies"]) {
        if (!proxies.IsSequence()) {
            throw ConfigurationError("'http.trusted-proxies' must be a list of IP addresses or CIDRs",
                                     "http.trusted-proxies");
        }
        for (const auto& item : proxies) {
            if (!item.IsScalar()) {
                throw ConfigurationError("'http.trusted-proxies' entries must be strings",
                                         "http.trusted-proxies");
            }
            const std::string cidr = item.as<std::string>();
            TrustedProxyRule rule;
            std::string err;
            if (!ParseTrustedProxyRule(cidr, rule, &err)) {
                throw ConfigurationError(err, "http.trusted-proxies");
            }
            http_config.trusted_proxies.push_back(cidr);
            http_config.trusted_proxy_rules.push_back(rule);
        }
    }
}

std::string ConfigManager::resolveClientIp(const crow::request& req) const {
    if (http_config.trusted_proxy_rules.empty()) {
        return ResolveClientIp(req.remote_ip_address, {}, http_config.trusted_proxy_rules);
    }
    std::vector<std::string_view> xff_headers;
    auto range = req.headers.equal_range("X-Forwarded-For");
    for (auto it = range.first; it != range.second; ++it) {
        xff_headers.emplace_back(it->second);
    }
    return ResolveClientIp(req.remote_ip_address, xff_headers, http_config.trusted_proxy_rules);
}

const CapturePolicy& ConfigManager::getCapturePolicy() const {
    if (!capture_policy_) {
        // Reuses the audit.redact list deliberately: operators already configure
        // that list, and a second one would diverge the moment somebody added a key
        // to only one of them - leaking whatever they forgot to add twice.
        capture_policy_ = std::make_unique<CapturePolicy>(
            tracing_config.capture,
            audit_config.redact_keys,
            tracing_config.payload_max_value_bytes);
    }
    return *capture_policy_;
}

void ConfigManager::parseTracingConfig() {
    CROW_LOG_INFO << "Parsing tracing configuration";
    if (!config["tracing"]) {
        return;   // BR-6: absent means off, and off means no provider at all
    }
    const auto& node = config["tracing"];

    tracing_config.enabled = node["enabled"] ? node["enabled"].as<bool>() : false;
    if (node["service_name"])      { tracing_config.service_name = node["service_name"].as<std::string>(); }
    if (node["service_namespace"]) { tracing_config.service_namespace = node["service_namespace"].as<std::string>(); }
    if (node["exporter"])          { tracing_config.exporter = node["exporter"].as<std::string>(); }
    // std::optional, deliberately: "absent from YAML" must stay distinguishable
    // from "set to the default", or a YAML default silently beats an operator's
    // injected OTEL_EXPORTER_OTLP_ENDPOINT and Kubernetes auto-configuration does
    // nothing at all.
    if (node["endpoint"])          { tracing_config.endpoint = node["endpoint"].as<std::string>(); }
    if (node["protocol"])          { tracing_config.protocol = node["protocol"].as<std::string>(); }
    if (node["timeout_ms"])        { tracing_config.timeout_ms = node["timeout_ms"].as<int>(); }
    if (node["capture"])           { tracing_config.capture = parseCaptureTier(node["capture"].as<std::string>()); }
    if (node["openinference"])     { tracing_config.openinference = node["openinference"].as<bool>(); }
    if (node["db_profiling"])      { tracing_config.db_profiling = parseDbProfiling(node["db_profiling"].as<std::string>()); }

    if (node["headers"] && node["headers"].IsMap()) {
        for (const auto& entry : node["headers"]) {
            tracing_config.headers[entry.first.as<std::string>()] = entry.second.as<std::string>();
        }
    }
    if (node["resource_attributes"] && node["resource_attributes"].IsMap()) {
        for (const auto& entry : node["resource_attributes"]) {
            tracing_config.resource_attributes[entry.first.as<std::string>()] =
                entry.second.as<std::string>();
        }
    }
    if (node["exclude_routes"] && node["exclude_routes"].IsSequence()) {
        tracing_config.exclude_routes.clear();
        for (const auto& entry : node["exclude_routes"]) {
            tracing_config.exclude_routes.push_back(entry.as<std::string>());
        }
    }
    if (const auto& s = node["sample"]) {
        if (s["type"])  { tracing_config.sample.type = s["type"].as<std::string>(); }
        if (s["ratio"]) { tracing_config.sample.ratio = s["ratio"].as<double>(); }
    }
    if (const auto& f = node["flush"]) {
        if (f["mode"])           { tracing_config.flush.mode = f["mode"].as<std::string>(); }
        if (f["timeout_ms"]) {
            const int ms = f["timeout_ms"].as<int>();
            // Range-checked because this value is now the SIGTERM force-flush
            // budget as well as the batch interval. 0 makes ForceFlush treat the
            // timeout as unbounded - an indefinite wait inside a signal handler -
            // and also spins the batch worker with a zero schedule delay. A very
            // large value overruns the platform's shutdown grace and earns a
            // SIGKILL, which is strictly worse than the 2s it replaced.
            if (ms < 1 || ms > 60000) {
                throw std::runtime_error(
                    "tracing.flush.timeout_ms must be between 1 and 60000 ms; got "
                    + std::to_string(ms));
            }
            tracing_config.flush.timeout_ms = ms;
        }
        if (f["max_queue_size"]) { tracing_config.flush.max_queue_size = f["max_queue_size"].as<int>(); }
        if (f["blocking_timeout_ms"]) {
            const int ms = f["blocking_timeout_ms"].as<int>();
            // Capped hard. This value lands directly in every caller's latency,
            // so an operator must not be able to set 30s and discover it in
            // production.
            if (ms <= 0 || ms > 1000) {
                throw std::runtime_error(
                    "tracing.flush.blocking_timeout_ms must be between 1 and 1000 ms; got "
                    + std::to_string(ms));
            }
            tracing_config.flush.blocking_timeout_ms = ms;
        }
    }
    if (const auto& file = node["file"]) {
        if (file["path"]) { tracing_config.file_path = file["path"].as<std::string>(); }
    }
    if (const auto& payload = node["payload"]) {
        if (payload["max_value_bytes"]) {
            tracing_config.payload_max_value_bytes = payload["max_value_bytes"].as<std::size_t>();
        }
    }

    CROW_LOG_DEBUG << "Tracing enabled: " << (tracing_config.enabled ? "true" : "false")
                   << ", exporter: " << tracing_config.exporter
                   << ", capture: " << captureTierName(tracing_config.capture);
}

void ConfigManager::parseStorageConfig() {
    CROW_LOG_INFO << "Parsing storage configuration";
    storage_config = StorageConfig{};  // Reset to defaults

    if (!config["storage"]) {
        CROW_LOG_DEBUG << "Storage configuration not found, using defaults (cache.enabled=true, cache.ttl=300s, cache.max_size_mb=50)";
        return;
    }

    auto storage_node = config["storage"];

    if (storage_node["cache"]) {
        auto cache_node = storage_node["cache"];
        storage_config.cache.enabled = safeGet<bool>(cache_node, "enabled", "storage.cache.enabled", true);

        if (cache_node["ttl"]) {
            int ttl_seconds = safeGet<int>(cache_node, "ttl", "storage.cache.ttl", 300);
            storage_config.cache.ttl = std::chrono::seconds(ttl_seconds);
            CROW_LOG_DEBUG << "Storage cache TTL: " << ttl_seconds << " seconds";
        }

        if (cache_node["max_size_mb"]) {
            int max_mb = safeGet<int>(cache_node, "max_size_mb", "storage.cache.max_size_mb", 50);
            storage_config.cache.max_size_bytes = static_cast<size_t>(max_mb) * 1024UL * 1024UL;
            CROW_LOG_DEBUG << "Storage cache max size: " << max_mb << " MB";
        }

        CROW_LOG_DEBUG << "Storage cache enabled: " << (storage_config.cache.enabled ? "true" : "false");
    }
}

// MCP configuration methods
void ConfigManager::parseMCPConfig() {
    CROW_LOG_INFO << "Parsing MCP configuration";
    mcp_config = MCPConfig{};  // Initialize with defaults

    if (!config["mcp"]) {
        CROW_LOG_DEBUG << "MCP configuration not found, using defaults (enabled=true, auth.enabled=false)";
        return;
    }

    auto mcp = config["mcp"];
    mcp_config.enabled = safeGet<bool>(mcp, "enabled", "mcp.enabled", true);
    // Keys that were documented but never read (#151). An operator who set one
    // believed it took effect: a launch tutorial set mcp.port and pointed every
    // MCP command at it, and got "connection refused". Say so, rather than
    // accept a value nothing uses. None is an error - the configuration still
    // works, it just does not do what the key promised.
    struct IgnoredKey { const char* key; const char* why; };
    static constexpr IgnoredKey kIgnoredMcpKeys[] = {
        {"port", "MCP is served on the HTTP port, alongside the REST API. Set that "
                 "with http-port, -p/--port or FLAPI_PORT"},
        {"host", "MCP binds wherever the HTTP server binds. Set that with the "
                 "HTTP host (--host or FLAPI_HOST)"},
        {"allow-list-changed-notifications",
                 "flAPI has no server-to-client notification transport, so it "
                 "always advertises listChanged: false"},
    };
    for (const auto& ignored : kIgnoredMcpKeys) {
        if (mcp[ignored.key]) {
            CROW_LOG_WARNING << "mcp." << ignored.key << " is set but ignored: "
                             << ignored.why << ". Remove it from the configuration.";
        }
    }
    if (mcp["path"]) {
        const auto path = safeGet<std::string>(mcp, "path", "mcp.path");
        const bool valid = path.size() > 1 && path.front() == '/' &&
                           std::all_of(path.begin(), path.end(), [](unsigned char c) {
                               return std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.';
                           });
        if (!valid) {
            throw ConfigurationError("mcp.path must be a URL path such as /mcp: '/' followed by letters, digits, "
                                     "'-', '_', '.' or '/', got '" + path + "'",
                                     "mcp.path");
        }
        bool odd_segment = path.back() == '/';
        for (std::size_t start = 1; start <= path.size() && !odd_segment; ) {
            const auto end = std::min(path.find('/', start), path.size());
            const auto segment = path.substr(start, end - start);
            odd_segment = segment.empty() || segment == "." || segment == "..";
            start = end + 1;
        }
        if (odd_segment) {
            throw ConfigurationError("mcp.path '" + path + "' must not end with '/' or contain an empty, '.' or "
                                     "'..' segment: clients and proxies normalise those differently",
                                     "mcp.path");
        }
        // flAPI's own routes: MCP there would hide them, or they it.
        const auto under = [&path](const std::string& route) {
            return path == route || path.rfind(route + "/", 0) == 0;
        };
        if (under("/health") || under("/doc") || path == "/doc.yaml" || under("/config") ||
            under("/api/v1/_config") || path == "/api/v1/doc.yaml" || under("/.well-known") ||
            under("/mcp/health")) {
            throw ConfigurationError("mcp.path '" + path + "' is a route flAPI serves itself (/health, /doc, "
                                     "/doc.yaml, /config, /api/v1/_config, /api/v1/doc.yaml, /.well-known, "
                                     "/mcp/health); choose another path",
                                     "mcp.path");
        }
        mcp_config.path = path;
    }
    mcp_config.strict_descriptions = safeGet<bool>(mcp, "strict-descriptions", "mcp.strict-descriptions", false);
    mcp_config.page_size = safeGet<int>(mcp, "page-size", "mcp.page-size", 0);
    if (mcp["tasks"]) {
        auto tasks = mcp["tasks"];
        mcp_config.tasks_workers = safeGet<int>(tasks, "workers", "mcp.tasks.workers", 2);
        mcp_config.tasks_queue_depth = safeGet<int>(tasks, "queue-depth", "mcp.tasks.queue-depth", 32);
        mcp_config.tasks_default_ttl_ms = safeGet<int>(tasks, "default-ttl-ms", "mcp.tasks.default-ttl-ms", 3600000);
        // A non-positive TTL would disable expiry entirely and let the task store
        // grow without bound; clamp to the default so tasks are always reaped.
        if (mcp_config.tasks_default_ttl_ms <= 0) {
            CROW_LOG_WARNING << "mcp.tasks.default-ttl-ms must be positive; using 3600000";
            mcp_config.tasks_default_ttl_ms = 3600000;
        }
        mcp_config.tasks_poll_interval_ms = safeGet<int>(tasks, "poll-interval-ms", "mcp.tasks.poll-interval-ms", 1000);
    }
    if (mcp["sessions"]) {
        auto sessions = mcp["sessions"];
        mcp_config.sessions_max_count = safeGet<int>(sessions, "max-count", "mcp.sessions.max-count", 1000);
        mcp_config.sessions_idle_timeout_s = safeGet<int>(sessions, "idle-timeout-s", "mcp.sessions.idle-timeout-s", 1800);
        if (mcp_config.sessions_max_count < 1) {
            throw ConfigurationError("mcp.sessions.max-count must be at least 1", "mcp.sessions.max-count");
        }
        if (mcp_config.sessions_idle_timeout_s < 1) {
            throw ConfigurationError("mcp.sessions.idle-timeout-s must be at least 1", "mcp.sessions.idle-timeout-s");
        }
    }

    CROW_LOG_DEBUG << "MCP Enabled: " << (mcp_config.enabled ? "true" : "false");
    CROW_LOG_DEBUG << "MCP Strict descriptions: " << (mcp_config.strict_descriptions ? "true" : "false");

    // Parse MCP authentication configuration
    if (mcp["auth"]) {
        auto auth = mcp["auth"];
        mcp_config.auth.enabled = safeGet<bool>(auth, "enabled", "mcp.auth.enabled", false);
        mcp_config.auth.type = normalizeAuthType(safeGet<std::string>(auth, "type", "mcp.auth.type", "bearer"));
        PasswordVerificationCache::instance().clear();
        if (mcp_config.auth.enabled) {
            RequireKnownAuthType(mcp_config.auth.type, "mcp.auth");
        }

        // RFC 9728 protected-resource metadata (optional; derived at runtime
        // from the request host when canonical-resource-uri is unset).
        mcp_config.auth.canonical_resource_uri =
            safeGet<std::string>(auth, "canonical-resource-uri", "mcp.auth.canonical-resource-uri", "");
        if (auth["scopes-supported"]) {
            for (const auto& scope : auth["scopes-supported"]) {
                mcp_config.auth.scopes_supported.push_back(scope.as<std::string>());
            }
        }

        CROW_LOG_DEBUG << "MCP Auth Enabled: " << (mcp_config.auth.enabled ? "true" : "false");
        CROW_LOG_DEBUG << "MCP Auth Type: " << mcp_config.auth.type;

        // Parse Basic auth users if configured
        if (mcp_config.auth.type == "basic") {
            if (auth["users"]) {
                auto users = auth["users"];
                for (const auto& user_entry : users) {
                    AuthUser user;
                    user.username = safeGet<std::string>(user_entry, "username", "mcp.auth.users[].username");
                    user.password = safeGet<std::string>(user_entry, "password", "mcp.auth.users[].password");

                    if (user.username.empty() || user.password.empty()) {
                        throw std::runtime_error(
                            "mcp.auth.users: a user has an empty username or password. If it comes from "
                            "{{env.NAME}}, that variable is unset or empty.");
                    }

                    // Parse roles if present
                    if (user_entry["roles"]) {
                        for (const auto& role : user_entry["roles"]) {
                            user.roles.push_back(role.as<std::string>());
                        }
                    }

                    mcp_config.auth.users.push_back(user);
                    CROW_LOG_DEBUG << "MCP Basic Auth User: " << user.username << " with " << user.roles.size() << " roles";
                }
            } else if (mcp_config.auth.enabled) {
                CROW_LOG_WARNING << "MCP auth enabled with basic type but no users configured";
            }
        }

        // Parse JWT-specific configuration if bearer type
        if (mcp_config.auth.type == "bearer") {
            if (auth["jwt-secret"]) {
                mcp_config.auth.jwt_secret = safeGet<std::string>(auth, "jwt-secret", "mcp.auth.jwt-secret");
                CROW_LOG_DEBUG << "MCP JWT Secret configured";
            } else if (mcp_config.auth.enabled) {
                CROW_LOG_WARNING << "MCP auth enabled with bearer type but jwt-secret not configured";
            }

            mcp_config.auth.jwt_issuer = safeGet<std::string>(auth, "jwt-issuer", "mcp.auth.jwt-issuer", "flapi");
            CROW_LOG_DEBUG << "MCP JWT Issuer: " << mcp_config.auth.jwt_issuer;
            if (auth["allowed-audiences"]) {
                mcp_config.auth.allowed_audiences = safeGet<std::vector<std::string>>(
                    auth, "allowed-audiences", "mcp.auth.allowed-audiences", std::vector<std::string>{});
            }
            mcp_config.auth.require_exp = safeGet<bool>(auth, "require-exp", "mcp.auth.require-exp", false);
        }

        // Parse OIDC configuration if present
        if (auth["oidc"]) {
            CROW_LOG_INFO << "Parsing MCP OIDC configuration";
            mcp_config.auth.oidc = parseOIDCConfigNode(auth["oidc"], "MCP ");
            CROW_LOG_INFO << "MCP OIDC configuration parsed successfully";
        }

        // Parse per-method authentication requirements
        if (auth["methods"]) {
            auto methods = auth["methods"];
            for (const auto& kv : methods) {
                std::string method_name = kv.first.as<std::string>();
                bool required = safeGet<bool>(kv.second, "required", "mcp.auth.methods." + method_name + ".required", true);
                mcp_config.auth.methods[method_name] = MCPMethodAuthConfig{required};
                CROW_LOG_DEBUG << "MCP Method Auth: " << method_name << " required=" << (required ? "true" : "false");
            }
        }
        if (mcp_config.auth.enabled) {
            // mcp.auth has ONE scheme too: users under bearer, or jwt-secret
            // under basic, used to be dropped without a word.
            warnIgnoredAuthKeys(auth, mcp_config.auth.type, "mcp.auth");
        }
    } else if (mcp_config.enabled) {
        CROW_LOG_DEBUG << "MCP authentication not configured, auth is disabled by default";
    }

    // Parse MCP server instructions (inline)
    if (mcp["instructions"]) {
        mcp_config.instructions = safeGet<std::string>(mcp, "instructions", "mcp.instructions");
        CROW_LOG_DEBUG << "Loaded inline MCP instructions ("
                       << mcp_config.instructions.length() << " characters)";
    }

    // Parse MCP instructions file path
    if (mcp["instructions-file"]) {
        mcp_config.instructions_file = safeGet<std::string>(mcp, "instructions-file", "mcp.instructions-file");
        CROW_LOG_DEBUG << "MCP instructions file: " << mcp_config.instructions_file;
    }
}

// The endpoint YAML files under a REMOTE template.path.
//
// s3://, gs:// and az:// are listed with a recursive glob. Plain http(s) has no
// listing, so a `manifest.txt` at the root of template.path names them, one path
// per line, relative to it (`#` starts a comment). The manifest is also the
// fallback when a glob finds nothing: some stores and proxies do not list.
std::vector<std::string> ConfigManager::listRemoteEndpointFiles(const std::string& root) const {
    auto provider = FileProviderFactory::CreateDuckDBProvider();
    // Object names live in the path; a `?query` (SAS token, signature) belongs to every
    // object URL and is re-attached by JoinUrl.
    const std::string base = PathSchemeUtils::StripQuery(root) + (PathSchemeUtils::StripQuery(root).back() == '/' ? "" : "/");

    std::vector<std::string> found;
    std::string listing_error;
    if (!PathSchemeUtils::IsHttpPath(root)) {
        // One listing request for the whole prefix, filtered here: two globs (`*.yaml`, `*.yml`) cost two
        // identical round trips to the store.
        try {
            for (const auto& file : provider->ListFiles(root, "**/*")) {
                const auto dot = file.find_last_of('.');
                const std::string ext = dot == std::string::npos ? "" : file.substr(dot);
                if (ext == ".yaml" || ext == ".yml") {
                    found.push_back(file);
                }
            }
        } catch (const std::exception& e) {
            listing_error = e.what();
            CROW_LOG_WARNING << "Remote listing of " << PathSchemeUtils::RedactUrl(root) << " failed: " << e.what();
        }
    }

    if (found.empty()) {
        const std::string manifest = PathSchemeUtils::JoinUrl(root, "manifest.txt");
        std::string text;
        try {
            text = provider->ReadFile(manifest);
        } catch (const std::exception& e) {
            throw std::runtime_error(
                "Cannot list endpoint files under " + PathSchemeUtils::RedactUrl(root) + ": " +
                (listing_error.empty() ? std::string("no files matched")
                                       : "listing failed (" + listing_error + ")") +
                " and the manifest " + PathSchemeUtils::RedactUrl(manifest) + " could not be read (" + e.what() + "). " +
                (PathSchemeUtils::IsHttpPath(root)
                     ? std::string("A plain http(s) template.path has no listing: put a manifest.txt at its root naming each "
                                   "endpoint YAML, one relative path per line.")
                     : std::string("Check the bucket/container name and prefix, the region, and the credentials in the "
                                   "environment (AWS_* for s3://, GCS_ACCESS_KEY_ID/GCS_SECRET_ACCESS_KEY for gs://, "
                                   "AZURE_STORAGE_* for az://); a manifest.txt at the root is only the fallback for "
                                   "stores that cannot be listed.")));
        }
        std::istringstream lines(text);
        std::string line;
        while (std::getline(lines, line)) {
            if (const auto hash = line.find('#'); hash != std::string::npos) {
                line.erase(hash);
            }
            const auto first = line.find_first_not_of(" \t\r");
            if (first == std::string::npos) {
                continue;
            }
            const auto last = line.find_last_not_of(" \t\r");
            std::string entry = line.substr(first, last - first + 1);
            // `..` as a path segment (a name like `a..b.yaml` is fine); an entry that is
            // a full URL must stay under template.path, or a tampered manifest could
            // point the server at another bucket or host with this server's credentials.
            const bool dotdot = PathSchemeUtils::HasDotDotSegment(entry);
            if (dotdot) {
                throw std::runtime_error("Manifest entry escapes template.path: " + entry);
            }
            if (PathSchemeUtils::IsRemotePath(entry)) {
                if (PathSchemeUtils::StripQuery(entry).rfind(base, 0) != 0) {
                    throw std::runtime_error("Manifest entry is outside template.path: " + entry);
                }
                found.push_back(entry);
            } else {
                if (std::filesystem::path(entry).is_absolute() || entry.front() == '/') {
                    throw std::runtime_error("Manifest entry must be relative to template.path: " + entry);
                }
                found.push_back(PathSchemeUtils::JoinUrl(root, entry));
            }
        }
    }

    std::sort(found.begin(), found.end());
    found.erase(std::unique(found.begin(), found.end()), found.end());
    return found;
}

// Endpoint configuration methods
void ConfigManager::loadEndpointConfigsRecursively(const std::filesystem::path& template_path) {
    CROW_LOG_INFO << "Loading endpoint configs recursively from: " << PathSchemeUtils::RedactUrl(template_path.string());
    {
        std::vector<std::function<void()>> listeners;
        std::shared_ptr<const std::vector<EndpointConfig>> published;
        {
            std::lock_guard<MovableMutex> guard(endpoints_mutex);
            endpoints_snapshot = std::make_shared<const std::vector<EndpointConfig>>();
            dashboards_snapshot = std::make_shared<const std::vector<DashboardConfig>>();
            published = endpoints_snapshot;
            listeners = endpoints_changed_listeners;
        }
        movePinTo(published);
        notifyEndpointsChanged(listeners);
    }

    size_t total_yaml_files = 0;
    size_t loaded_endpoints = 0;
    load_errors_.clear();
    VFSReadMemoScope read_memo;  // each remote file is fetched once for the whole load
    // Refusing a template-source outside template.path protects a REMOTE origin (a bucket or URL that
    // someone else can write). A local configuration is the operator's own: `../shared/x.sql` there is
    // legitimate, so it stays a --validate-config warning.
    struct ContainmentScope {
        bool& flag;
        ContainmentScope(bool& f, bool enforce) : flag(f) { flag = enforce; }
        ~ContainmentScope() { flag = false; }
    } containment_scope(enforce_template_containment_,
                        PathSchemeUtils::IsRemotePath(getTemplatePath()) || PathSchemeUtils::IsRemotePath(base_path.string()));

    // One file at a time: normally the first failure aborts the load (a server
    // must not start with a file it could not read), but --validate-config
    // collects them all.
    auto loadOne = [this](const std::string& file) {
        try {
            loadEndpointConfig(file);
        } catch (const std::exception& e) {
            if (!collect_load_errors_) {
                throw;
            }
            load_errors_.emplace_back(e.what());
        }
    };

    const std::vector<std::string> files = endpointFilesUnder(template_path);
    const bool remote = PathSchemeUtils::IsRemotePath(template_path.string());
    if (remote) {
        CROW_LOG_INFO << "Found " << files.size() << " endpoint file(s) under "
                      << PathSchemeUtils::RedactUrl(template_path.string());
    }
    for (const auto& file : files) {
        total_yaml_files++;
        if (remote && total_yaml_files % 10 == 0) {
            CROW_LOG_INFO << "Loading remote endpoint files: " << total_yaml_files << "/" << files.size();
        }
        size_t endpoints_before = endpointsSnapshot()->size();
        loadOne(file);
        if (endpointsSnapshot()->size() > endpoints_before) {
            loaded_endpoints++;
        }
    }

    // Also scan sibling `<base_path>/dashboards` directory (if not already scanned under template_path).
    for (const auto& dash_file : dashboardFilesToScan()) {
        if (std::find(files.begin(), files.end(), dash_file) == files.end()) {
            loadOne(dash_file);
        }
    }

    size_t skipped_files = total_yaml_files - loaded_endpoints;
    CROW_LOG_INFO << "Loaded " << loaded_endpoints << " endpoint configurations";
    if (skipped_files > 0) {
        CROW_LOG_INFO << "Skipped " << skipped_files << " non-endpoint YAML files (shared configs, templates, etc.)";
    }
}

std::vector<std::string> ConfigManager::endpointFilesUnder(const std::filesystem::path& template_path) const {
    const std::string remote_root = template_path.string();
    if (PathSchemeUtils::IsRemotePath(remote_root)) {
        // Remote templates (#219): no directory to walk.
        return listRemoteEndpointFiles(remote_root);
    }
    // Bundled mode: enumerate endpoint YAMLs by prefix-matching the
    // in-memory archive. EmbeddedArchiveFileProvider::ListFiles is
    // non-recursive on purpose, so we walk the bundle directly here.
    if (auto bundle = FileProviderFactory::GetBundleContents(); bundle != nullptr) {
        std::string prefix = normalizeBundleKey(template_path.string());
        if (!prefix.empty()) {
            prefix += '/';
        }
        // Sorted, so the load order (and with it the order of log lines and
        // load errors) is the same on every machine.
        std::vector<std::string> names;
        for (const auto& [name, _data] : *bundle) {
            if (!prefix.empty() && name.rfind(prefix, 0) != 0) {
                continue;
            }
            const auto extension = std::filesystem::path(name).extension();
            if (extension != ".yaml" && extension != ".yml") {
                continue;
            }
            names.push_back(name);
        }
        std::sort(names.begin(), names.end());
        return names;
    }
    if (std::filesystem::exists(template_path) && std::filesystem::is_directory(template_path)) {
        // Sorted by path: recursive_directory_iterator order is whatever the
        // file system returns (creation order on tmpfs), and routing used to
        // depend on it. It no longer does, but load errors and log lines
        // should still come out the same everywhere.
        std::vector<std::filesystem::path> files;
        for (const auto& entry : std::filesystem::recursive_directory_iterator(template_path)) {
            if (entry.is_regular_file()) {
                const auto extension = entry.path().extension();
                if (extension == ".yaml" || extension == ".yml") {
                    files.push_back(entry.path());
                }
            }
        }
        std::sort(files.begin(), files.end());
        std::vector<std::string> names;
        names.reserve(files.size());
        for (const auto& file : files) {
            names.push_back(file.string());
        }
        return names;
    }
    CROW_LOG_ERROR << "Template path does not exist or is not a directory: " << template_path;
    throw std::runtime_error("Template path does not exist or is not a directory: " + template_path.string());
}

void ConfigManager::loadEndpointConfig(const std::string& config_file) {
    try {
        CROW_LOG_DEBUG << "\tLoading endpoint config from file: " << PathSchemeUtils::RedactUrl(config_file);

        // Detect `dashboard:` configs before EndpointConfigParser so strict-endpoint-keys
        // never rejects them and dashboard loading handles its own schema & SQL script.
        auto yaml = endpointYamlParser();
        auto raw_parse = yaml.parseFile(config_file);
        if (raw_parse.success && DashboardLoader::isDashboardYaml(raw_parse.node)) {
            auto dash = loadDashboardCandidate(config_file, yaml, nullptr);
            std::vector<std::function<void()>> listeners;
            {
                std::lock_guard<MovableMutex> guard(endpoints_mutex);
                for (const auto& existing : *dashboards_snapshot) {
                    if (existing.id == dash.id) {
                        throw std::runtime_error("Duplicate dashboard id '" + dash.id + "' in '" +
                                                 config_file + "' (already defined in '" +
                                                 existing.config_file_path + "')");
                    }
                }
                auto next = std::make_shared<std::vector<DashboardConfig>>(*dashboards_snapshot);
                next->push_back(std::move(dash));
                dashboards_snapshot = std::shared_ptr<const std::vector<DashboardConfig>>(std::move(next));
                listeners = endpoints_changed_listeners;
            }
            notifyEndpointsChanged(listeners);
            return;
        }

        // Use EndpointConfigParser for consistent path resolution
        EndpointConfigParser parser(yaml, this);
        auto parse_result = parser.parseFromFile(config_file);
        
        if (!parse_result.success) {
            // Check if it's just not an endpoint file (vs a real error)
            if (IsNotAnEndpointFile(parse_result.error_message)) {
            CROW_LOG_DEBUG << "\t\tSkipping non-endpoint configuration file: " << config_file;
            return; // Skip this file - it's likely a shared config or template
        }
            std::string error_msg = "Parsing failed (no error message provided)";
            if (!parse_result.error_message.empty()) {
                error_msg = parse_result.error_message;
            }
            throw std::runtime_error(error_msg);
        }
        
        const auto& endpoint = parse_result.config;
        
        // Log parsed endpoint details
        CROW_LOG_DEBUG << "\t\t" << endpoint.getShortDescription();
        
        if (endpoint.isMCPPrompt()) {
            CROW_LOG_DEBUG << "\t\tTemplate Content: embedded in config";
            } else {
            CROW_LOG_DEBUG << "\t\tTemplate Source: " << PathSchemeUtils::RedactUrl(endpoint.templateSource);
        }
        
        // Two files serving the same url-path and method used to load silently,
        // both listed, and only one answered - whichever routing found first.
        if (const auto duplicate = DuplicateEndpointProblem(endpoint); !duplicate.empty()) {
            throw std::runtime_error(duplicate);
        }
        LogRouteOverlaps(endpoint);

        // A template-source outside template.path (an absolute local path, `../..`, another bucket or
        // host) would be read and run as SQL; the config-service API already refuses it, and the
        // startup load must too (a remote config could otherwise point it at local files).
        if (enforce_template_containment_ && !endpoint.isMCPPrompt() && !endpoint.templateSource.empty()) {
            if (const auto problem = TemplatePathProblem(endpoint.templateSource); !problem.empty()) {
                throw std::runtime_error("Template source escapes template.path (" + getTemplatePath() + "): " + problem);
            }
        }

        // Add to endpoints list
        mutateEndpointsVoid([&](std::vector<EndpointConfig>& eps) { eps.push_back(endpoint); });

        if (!endpoint.isMCPPrompt() && !endpoint.templateSource.empty()) {
            for (const auto& warning : collectHtmlEscapingWarnings(endpoint, endpoint.templateSource)) {
                CROW_LOG_WARNING << warning;
            }
        }
        for (const auto& warning : collectDuckLakeOnlyWarnings(endpoint)) {
            CROW_LOG_WARNING << warning;
        }

        // Log configuration summary
        CROW_LOG_DEBUG << "\t\tConfiguration loaded: " << endpoint.getShortDescription();
        
    } catch (const std::exception& e) {
        std::string what_msg = e.what();
        if (what_msg.empty()) {
            what_msg = "(empty exception message)";
        }
        throw std::runtime_error("Error loading endpoint config from file: " + PathSchemeUtils::RedactUrl(config_file) + ", Error: " + RedactUrlsInText(what_msg));
    }
}

void ConfigManager::parseEndpointRequestFields(const YAML::Node& endpoint_config, EndpointConfig& endpoint) {
    if (endpoint_config["request"]) {
        for (const auto& req : endpoint_config["request"]) {
            RequestFieldConfig field;
            field.fieldName = safeGet<std::string>(req, "field-name", "request.field-name");
            field.fieldIn = safeGet<std::string>(req, "field-in", "request.field-in");
            field.description = safeGet<std::string>(req, "description", "request.description", "");
            field.required = safeGet<bool>(req, "required", "request.required", false);
            
            if (req["default"]) {
                if (req["default"].IsScalar()) {
                    field.defaultValue = req["default"].as<std::string>();
                } else {
                    CROW_LOG_WARNING << "Default value for field " << field.fieldName << " must be a scalar value";
                }
            }
            
            field.mcp_header = safeGet<std::string>(req, "mcp-header", "request.mcp-header", "");

            // `field-type` appears in older examples but nothing reads it: it
            // neither types nor validates the value. Say so at load.
            if (req["field-type"]) {
                CROW_LOG_WARNING << "Request field `" << field.fieldName
                                 << "`: `field-type` has no effect (nothing reads it). "
                                    "Use `validators:` (e.g. `- type: int`) to constrain the value.";
            }

            parseEndpointValidators(req, field);

            endpoint.request_fields.push_back(field);
        }
    }

    validateMcpHeaderAnnotations(endpoint);
}

void ConfigManager::validateMcpHeaderAnnotations(const EndpointConfig& endpoint) const {
    // Enforce the x-mcp-header constraints at config load: a bad annotation
    // makes clients hide the tool, so fail loudly. Header names must be valid
    // RFC 9110 tokens, unique case-insensitively, and never mirror a secret.
    static const std::vector<std::string> kSecretMarkers = {
        "token", "secret", "password", "passwd", "pwd", "key", "credential", "auth"};
    std::set<std::string> seen_lower;
    for (const auto& field : endpoint.request_fields) {
        if (field.mcp_header.empty()) {
            continue;
        }
        const std::string& h = field.mcp_header;
        // RFC 9110 token characters (a reasonable subset).
        for (char c : h) {
            if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')) {
                throw std::runtime_error("mcp-header '" + h + "' on field '" + field.fieldName +
                    "' contains an invalid character; use letters, digits, '-' or '_'.");
            }
        }
        std::string lower;
        for (char c : h) {
            lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        if (!seen_lower.insert(lower).second) {
            throw std::runtime_error("Duplicate mcp-header '" + h +
                "' (case-insensitive) in endpoint request fields.");
        }
        // A parameter is a secret risk if EITHER the header name OR the mirrored
        // field's own name looks like a credential — mirroring a field called
        // `api_key` into a header named `Tenant` still exposes the secret.
        std::string field_lower;
        for (char c : field.fieldName) {
            field_lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        for (const auto& marker : kSecretMarkers) {
            if (lower.find(marker) != std::string::npos || field_lower.find(marker) != std::string::npos) {
                throw std::runtime_error("mcp-header on field '" + field.fieldName +
                    "' (header '" + h + "') looks like a secret; header values are visible to "
                    "every intermediary and must never mirror credentials.");
            }
        }
    }
}

void ConfigManager::parseEndpointValidators(const YAML::Node& req, RequestFieldConfig& field) {
    if (req["validators"]) {
        for (const auto& validator : req["validators"]) {
            ValidatorConfig validatorConfig;
            validatorConfig.type = safeGet<std::string>(validator, "type", "validators.type");
            
            if (validatorConfig.type == "int" || validatorConfig.type == "integer") {
                validatorConfig.min = safeGet<int>(validator, "min", "validators.min", std::numeric_limits<int>::min());
                validatorConfig.max = safeGet<int>(validator, "max", "validators.max", std::numeric_limits<int>::max());
            } else if (validatorConfig.type == "number" || validatorConfig.type == "float" ||
                       validatorConfig.type == "double") {
                // Parsed as double: `min: 0.5` is a meaningful bound for a number.
                if (validator["min"]) {
                    validatorConfig.minNumber = safeGet<double>(validator, "min", "validators.min");
                }
                if (validator["max"]) {
                    validatorConfig.maxNumber = safeGet<double>(validator, "max", "validators.max");
                }
            } else if (validatorConfig.type == "string") {
                // `regex` is the documented spelling; `pattern` an accepted alias.
                // `regex` wins when a validator carries both.
                validatorConfig.regex = safeGet<std::string>(validator, "regex", "validators.regex",
                    safeGet<std::string>(validator, "pattern", "validators.pattern", ""));
                validatorConfig.min = safeGet<int>(validator, "min", "validators.min", 0);
                validatorConfig.max = safeGet<int>(validator, "max", "validators.max", 0);
                if (validator["min-length"]) {
                    validatorConfig.min = safeGet<int>(validator, "min-length", "validators.min-length", validatorConfig.min);
                }
                if (validator["max-length"]) {
                    validatorConfig.max = safeGet<int>(validator, "max-length", "validators.max-length", validatorConfig.max);
                }
            } else if (validatorConfig.type == "enum") {
                // `values` is the documented spelling; `allowedValues` the original.
                if (validator["allowedValues"]) {
                    validatorConfig.allowedValues = safeGet<std::vector<std::string>>(validator, "allowedValues", "validators.allowedValues");
                } else if (validator["values"]) {
                    validatorConfig.allowedValues = safeGet<std::vector<std::string>>(validator, "values", "validators.values");
                } else {
                    throw ConfigurationError("Missing required key: values (or allowedValues)", "validators.values");
                }
            } else if (validatorConfig.type == "date") {
                validatorConfig.minDate = safeGet<std::string>(validator, "min", "validators.min", "");
                validatorConfig.maxDate = safeGet<std::string>(validator, "max", "validators.max", "");
            } else if (validatorConfig.type == "time") {
                validatorConfig.minTime = safeGet<std::string>(validator, "min", "validators.min", "");
                validatorConfig.maxTime = safeGet<std::string>(validator, "max", "validators.max", "");
            }
            
            validatorConfig.preventSqlInjection = safeGet<bool>(validator, "preventSqlInjection", "validators.preventSqlInjection", true);
            field.validators.push_back(validatorConfig);
        }
    }
}

void ConfigManager::parseEndpointConnection(const YAML::Node& endpoint_config, EndpointConfig& endpoint) {
    if (endpoint_config["connection"]) {
        endpoint.connection = safeGet<std::vector<std::string>>(endpoint_config, "connection", "connection");
    }
}

void ConfigManager::parseEndpointRateLimit(const YAML::Node& endpoint_config, EndpointConfig& endpoint) {
    if (endpoint_config["rate-limit"]) {
        auto rate_limit_node = endpoint_config["rate-limit"];
        endpoint.rate_limit.declared = true;
        endpoint.rate_limit.enabled = safeGet<bool>(rate_limit_node, "enabled", "rate-limit.enabled", false);
        endpoint.rate_limit.max = safeGet<int>(rate_limit_node, "max", "rate-limit.max", 100);
        endpoint.rate_limit.interval = safeGet<int>(rate_limit_node, "interval", "rate-limit.interval", 60);
        endpoint.rate_limit.key_strategy = safeGet<std::string>(
            rate_limit_node, "key", "rate-limit.key", rate_limit_config.key_strategy);
    }
}

std::string ConfigManager::normalizeAuthType(const std::string& type) {
    // `jwt` is what the docs and the shipped customer example call HS256 bearer
    // tokens; it matched no authenticator and so refused every request with 401.
    if (type == "jwt") {
        return "bearer";
    }
    return type;
}

namespace {

// Keys that only mean something when authentication is on. A block that sets
// any of them and leaves out `enabled` wants authentication: `enabled` used to
// default to false there, so `auth: {type: basic, users: [...]}` left the
// endpoint OPEN - and, under a global auth block, counted it as an opt-out.
// Only an explicit `enabled: false` turns authentication off.
bool DeclaresAuthentication(const YAML::Node& auth_node) {
    if (!auth_node || !auth_node.IsMap()) {
        return false;
    }
    for (const char* key : {"type", "roles", "users", "jwt-secret", "jwt-issuer",
                            "allowed-audiences", "require-exp", "oidc",
                            "from-aws-secretmanager"}) {
        if (auth_node[key]) {
            return true;
        }
    }
    return false;
}

// Keys that say HOW to authenticate: a scheme or credentials. A block without
// any of them (`roles:` only, or just `enabled: true`) has nothing to check a
// request against on its own.
bool DeclaresCredentials(const YAML::Node& auth_node) {
    if (!auth_node || !auth_node.IsMap()) {
        return false;
    }
    for (const char* key : {"type", "users", "jwt-secret", "jwt-issuer",
                            "allowed-audiences", "require-exp", "oidc",
                            "from-aws-secretmanager"}) {
        if (auth_node[key]) {
            return true;
        }
    }
    return false;
}


}  // namespace

void ConfigManager::inheritGlobalCredentials(AuthConfig& auth, bool declares_credentials,
                                             bool declares_roles, const std::string& location) const {
    if (!auth.enabled) {
        return;
    }
    if (declares_credentials) {
        if (auth.type.empty()) {
            // Users or a secret without a scheme: no authenticator matches an
            // empty type, so every request would be refused with 401.
            throw ConfigurationError(
                "AUTH_NO_TYPE: " + location + " configures authentication credentials but no `type`. "
                "Set `type: basic`, `bearer` or `oidc`.",
                "auth.type");
        }
        return;
    }
    // `auth: {roles: [admin]}` used to end up with type "" - an endpoint that
    // answered 401 to every request, valid credentials included, without a
    // word at startup. It means "the global credentials, and these roles".
    if (!auth_enabled) {
        throw ConfigurationError(
            "AUTH_NO_TYPE: " + location + " enables authentication but names no `type` or credentials, "
            "and there is no enabled top-level `auth:` block to inherit them from. Set `type:` (basic, "
            "bearer or oidc) with its credentials on the endpoint, or configure the top-level `auth:` block.",
            "auth.type");
    }
    const std::vector<std::string> own_roles = auth.roles;
    auth.type = global_auth_config.type;
    auth.users = global_auth_config.users;
    auth.jwt_secret = global_auth_config.jwt_secret;
    auth.jwt_issuer = global_auth_config.jwt_issuer;
    auth.allowed_audiences = global_auth_config.allowed_audiences;
    auth.require_exp = global_auth_config.require_exp;
    auth.oidc = global_auth_config.oidc;
    auth.from_aws_secretmanager = global_auth_config.from_aws_secretmanager;
    auth.roles = declares_roles ? own_roles : global_auth_config.roles;
    auth.credentials_inherited = true;
    CROW_LOG_INFO << location << ": `auth:` names no type or credentials, so it uses the top-level "
                  << "`auth:` block (type '" << auth.type << "')"
                  << (declares_roles ? " with its own roles" : "");
}

void ConfigManager::warnIgnoredAuthKeys(const YAML::Node& auth_node, const std::string& type,
                                        const std::string& location) {
    if (!auth_node || !auth_node.IsMap()) {
        return;
    }
    // What each scheme reads. Anything else in this list is set but unread.
    std::vector<const char*> unread;
    if (type == "basic") {
        unread = {"jwt-secret", "jwt-issuer", "allowed-audiences", "require-exp", "oidc"};
    } else if (type == "bearer") {
        unread = {"users", "oidc", "from-aws-secretmanager"};
    } else if (type == "oidc") {
        unread = {"users", "jwt-secret", "jwt-issuer", "allowed-audiences", "require-exp",
                  "from-aws-secretmanager"};
    } else {
        return;
    }
    std::string names;
    for (const char* key : unread) {
        if (auth_node[key]) {
            names += (names.empty() ? "" : ", ") + std::string(key);
        }
    }
    if (names.empty()) {
        return;
    }
    CROW_LOG_WARNING << location << ": auth type '" << type << "' ignores " << names
                     << ". One authentication scheme applies per block; these keys have no effect. "
                        "Remove them, or change `type:` to the scheme they belong to.";
}

void ConfigManager::applyGlobalAuthDefault(EndpointConfig& endpoint) const {
    // The top-level `auth:` block is the default for every endpoint that does
    // not declare its own. Before this it protected nothing: only the endpoint
    // block was ever checked, so `auth: {enabled: true, ...}` in flapi.yaml
    // left every endpoint open while reading as a protected server.
    if (endpoint.auth.declared || !auth_enabled) {
        return;
    }
    endpoint.auth = global_auth_config;
    endpoint.auth.enabled = true;
    endpoint.auth.declared = false;
    endpoint.auth.inherited = true;
}

void ConfigManager::parseEndpointAuth(const YAML::Node& endpoint_config, EndpointConfig& endpoint) {
    CROW_LOG_DEBUG << "\tParsing endpoint auth configuration";
    if (!endpoint_config["auth"] || endpoint_config["auth"].IsNull()) {
        applyGlobalAuthDefault(endpoint);
        return;
    }
    {
        auto auth_node = endpoint_config["auth"];
        endpoint.auth.declared = true;
        endpoint.auth.inherited = false;
        endpoint.auth.enabled = safeGet<bool>(auth_node, "enabled", "auth.enabled",
                                              DeclaresAuthentication(auth_node));
        if (!auth_node["enabled"] && endpoint.auth.enabled) {
            CROW_LOG_INFO << "Endpoint " << (endpoint.urlPath.empty() ? endpoint.templateSource : endpoint.urlPath)
                          << ": `auth:` has no `enabled` key but configures authentication, so it is ON "
                             "(write `enabled: false` to turn it off)";
        }
        endpoint.auth.type = normalizeAuthType(safeGet<std::string>(auth_node, "type", "auth.type", ""));
        // Remembered Basic-auth verifications belong to the configuration they
        // were made under; any (re)parse of an auth block starts them afresh.
        PasswordVerificationCache::instance().clear();
        endpoint.auth.roles = safeGet<std::vector<std::string>>(auth_node, "roles", "auth.roles", std::vector<std::string>());
        if (auth_node["jwt-secret"]) {
            endpoint.auth.jwt_secret = safeGet<std::string>(auth_node, "jwt-secret", "auth.jwt-secret");
        }
        if (auth_node["jwt-issuer"]) {
            endpoint.auth.jwt_issuer = safeGet<std::string>(auth_node, "jwt-issuer", "auth.jwt-issuer");
        }
        if (auth_node["allowed-audiences"]) {
            endpoint.auth.allowed_audiences = safeGet<std::vector<std::string>>(
                auth_node, "allowed-audiences", "auth.allowed-audiences", std::vector<std::string>{});
        }
        if (auth_node["require-exp"]) {
            endpoint.auth.require_exp = safeGet<bool>(auth_node, "require-exp", "auth.require-exp", false);
        }
        
        if (auth_node["from-aws-secretmanager"]) {
            endpoint.auth.from_aws_secretmanager = parseAwsSecretManagerNode(auth_node["from-aws-secretmanager"]);
        }

        // Parse OIDC configuration if present
        if (auth_node["oidc"]) {
            CROW_LOG_DEBUG << "\t\tParsing OIDC configuration for endpoint";
            endpoint.auth.oidc = parseOIDCConfigNode(auth_node["oidc"]);
        }

        // Parse inline users if present
        if (auth_node["users"]) {
            CROW_LOG_DEBUG << "\t\tParsing inline users configuration";
            for (const auto& user : auth_node["users"]) {
                AuthUser auth_user;
                auth_user.username = safeGet<std::string>(user, "username", "auth.users.username");
                auth_user.password = safeGet<std::string>(user, "password", "auth.users.password");
                if (auth_user.username.empty() || auth_user.password.empty()) {
                    throw std::runtime_error(
                        "auth.users: a user has an empty username or password. If it comes from "
                        "{{env.NAME}}, that variable is unset or empty.");
                }
                auth_user.roles = safeGet<std::vector<std::string>>(user, "roles", "auth.users.roles", std::vector<std::string>());
                endpoint.auth.users.push_back(auth_user);
                CROW_LOG_DEBUG << "\t\t\tAdded user: " << auth_user.username << " with " << auth_user.roles.size() << " roles";
            }
        }

        const std::string location = "Endpoint " +
            (endpoint.urlPath.empty() ? endpoint.templateSource
                                      : (endpoint.method.empty() ? std::string("GET") : endpoint.method) + " " +
                                            endpoint.urlPath);
        if (endpoint.auth.enabled) {
            RequireKnownAuthType(endpoint.auth.type, location);
        }
        inheritGlobalCredentials(endpoint.auth, DeclaresCredentials(auth_node),
                                 static_cast<bool>(auth_node["roles"]), location);
        if (endpoint.auth.enabled) {
            warnIgnoredAuthKeys(auth_node, endpoint.auth.type, location);
        }
    }
}

std::string ConfigManager::secretNameToSecretId(const std::string& secret_name) 
{
    // Sanitize the secret name, such that it can be duckdb secret identifier
    std::string sanitized_name = secret_name;
    std::replace_if(sanitized_name.begin(), sanitized_name.end(), 
                    [](char c) { return !std::isalnum(c); }, '_');
    return sanitized_name;
}

AuthFromSecretManagerConfig ConfigManager::parseAwsSecretManagerNode(const YAML::Node& aws_node) const {
    CROW_LOG_DEBUG << "\t\tParsing AWS Secrets Manager configuration";
    AuthFromSecretManagerConfig aws_config;
    aws_config.secret_name = safeGet<std::string>(aws_node, "secret-name", "auth.from-aws-secretmanager.secret-name");
    if (aws_config.secret_name.empty()) {
        throw ConfigurationError("auth.from-aws-secretmanager.secret-name is not set", "auth.from-aws-secretmanager");
    }
    if (aws_node["region"]) {
        aws_config.region = safeGet<std::string>(aws_node, "region", "auth.from-aws-secretmanager.region");
    }
    if (aws_node["secret-id"]) {
        aws_config.secret_id = safeGet<std::string>(aws_node, "secret-id", "auth.from-aws-secretmanager.secret-id");
    }
    if (aws_node["secret-key"]) {
        aws_config.secret_key = safeGet<std::string>(aws_node, "secret-key", "auth.from-aws-secretmanager.secret-key");
    }
    if (aws_config.secret_id.empty() != aws_config.secret_key.empty()) {
        // One without the other used to fall back to the ambient credential
        // chain silently - a different identity than the one configured.
        throw ConfigurationError(
            "auth.from-aws-secretmanager: secret-id and secret-key go together; set both, or neither to use the "
            "AWS SDK's default credential chain. If one comes from {{env.NAME}}, that variable is unset or empty.",
            "auth.from-aws-secretmanager");
    }
    if (aws_node["secret-table"]) {
        // The user list is no longer a table in the main database, where every
        // SQL template could read it (#254).
        aws_config.secret_table = safeGet<std::string>(aws_node, "secret-table", "auth.from-aws-secretmanager.secret-table");
        CROW_LOG_WARNING << "auth.from-aws-secretmanager.secret-table is ignored: the fetched user list is kept "
                            "in flAPI's memory, not in a table. Remove the key.";
    }
    if (aws_node["init"]) {
        // Legacy: SQL that creates a DuckDB secret named after secret-name. It
        // runs in a private DuckDB instance, never in the main database.
        aws_config.init = safeGet<std::string>(aws_node, "init", "auth.from-aws-secretmanager.init");
        aws_config.init_declared = true;
    }
    if (aws_node["refresh"]) {
        const std::string refresh_str = safeGet<std::string>(
            aws_node, "refresh", "auth.from-aws-secretmanager.refresh");
        if (!TimeInterval::parseInterval(refresh_str)) {
            throw ConfigurationError(
                "auth.from-aws-secretmanager.refresh: invalid duration '" + refresh_str +
                "'; expected a positive duration such as '30s', '5m', '1h', or '1d'",
                "auth.from-aws-secretmanager.refresh");
        }
        aws_config.refresh = refresh_str;
    }
    // Never the init SQL or a credential itself: both are secrets.
    CROW_LOG_DEBUG << "\t\tAWS Secrets Manager configuration: secret " << aws_config.secret_name
                   << ", region " << (aws_config.region.empty() ? std::string("(from the environment)") : aws_config.region)
                   << ", credentials "
                   << (aws_config.init_declared ? "from the legacy init"
                                                : (aws_config.secret_id.empty() ? "from the AWS SDK default chain"
                                                                                : "configured (secret-id/secret-key)"));
    return aws_config;
}

void ConfigManager::parseEndpointCache(const YAML::Node& endpoint_config, const std::filesystem::path& endpoint_dir, EndpointConfig& endpoint) {
    CROW_LOG_DEBUG << "\tParsing endpoint cache configuration";
    if (!endpoint_config["cache"]) {
        endpoint.cache.enabled = false;
        return;
    }

        auto cache_node = endpoint_config["cache"];

    endpoint.cache.enabled = safeGet<bool>(cache_node, "enabled", "cache.enabled", true);
    endpoint.cache.table = safeGet<std::string>(cache_node, "table", "cache.table");
    endpoint.cache.schema = safeGet<std::string>(cache_node, "schema", "cache.schema", std::string("cache"));

    if (cache_node["warmup"]) {
        endpoint.cache.warmup = parseWarmupNode(cache_node["warmup"], "cache.warmup");
    }

    if (cache_node["schedule"]) {
        endpoint.cache.schedule = safeGet<std::string>(cache_node, "schedule", "cache.schedule");
        // Refuse it at load. An invalid schedule used to be accepted here and then threw
        // inside the heartbeat worker, which terminated the whole process (#193).
        if (!TimeInterval::parseInterval(*endpoint.cache.schedule)) {
            throw ConfigurationError("Invalid cache schedule '" + *endpoint.cache.schedule +
                                     "': expected <positive number>[s|m|h|d], e.g. 30s, 5m, 6h, 1d",
                                     "cache.schedule");
        }
    }

    if (cache_node["primary-key"]) {
        endpoint.cache.primary_keys = safeGet<std::vector<std::string>>(cache_node, "primary-key", "cache.primary-key");
    } else if (cache_node["primaryKey"]) {
        endpoint.cache.primary_keys = safeGet<std::vector<std::string>>(cache_node, "primaryKey", "cache.primaryKey");
    }

    if (cache_node["cursor"]) {
        auto cursor_node = cache_node["cursor"];
        CacheConfig::CursorConfig cursor;
        cursor.column = safeGet<std::string>(cursor_node, "column", "cache.cursor.column");
        cursor.type = safeGet<std::string>(cursor_node, "type", "cache.cursor.type");
        endpoint.cache.cursor = cursor;
    }

    // `rollback-window` and `delete-handling` are DEPRECATED: they were parsed
    // and echoed back by the config service, but nothing ever read them, so an
    // operator who set `delete-handling: soft` got no delete handling at all.
    // They stay parsed so existing configs and config-service round trips keep
    // working, and say so loudly at load time instead of silently doing nothing.
    for (const char* deprecated : {"rollback-window", "rollbackWindow", "delete-handling", "deleteHandling"}) {
        if (cache_node[deprecated]) {
            CROW_LOG_WARNING << "Endpoint " << endpoint.urlPath << ": cache key `" << deprecated
                             << "` is deprecated and has no effect. "
                             << (std::string(deprecated).rfind("delete", 0) == 0
                                     ? "Handle deletes in the cache template (see the MERGE delete pattern in docs/guides/caching.md)."
                                     : "Use DuckLake time travel over retained snapshots instead (docs/guides/caching.md).");
        }
    }

    if (cache_node["rollback-window"]) {
        endpoint.cache.rollback_window = safeGet<std::string>(cache_node, "rollback-window", "cache.rollback-window");
    } else if (cache_node["rollbackWindow"]) {
        endpoint.cache.rollback_window = safeGet<std::string>(cache_node, "rollbackWindow", "cache.rollbackWindow");
    }

    if (cache_node["retention"]) {
        auto retention_node = cache_node["retention"];
        if (retention_node["keep-last-snapshots"]) {
            endpoint.cache.retention.keep_last_snapshots = safeGet<std::size_t>(retention_node, "keep-last-snapshots", "cache.retention.keep-last-snapshots");
        }
        if (retention_node["max-snapshot-age"]) {
            endpoint.cache.retention.max_snapshot_age = safeGet<std::string>(retention_node, "max-snapshot-age", "cache.retention.max-snapshot-age");
        }
    }

    if (cache_node["delete-handling"]) {
        endpoint.cache.delete_handling = safeGet<std::string>(cache_node, "delete-handling", "cache.delete-handling");
    } else if (cache_node["deleteHandling"]) {
        endpoint.cache.delete_handling = safeGet<std::string>(cache_node, "deleteHandling", "cache.deleteHandling");
    }

    if (cache_node["template-file"]) {
        std::string template_file_value = safeGet<std::string>(cache_node, "template-file", "cache.template-file");
        std::filesystem::path template_file_path(template_file_value);
        
        // If absolute path, keep as-is; otherwise resolve relative to endpoint_dir
        if (PathSchemeUtils::IsRemotePath(template_file_value)) {
            endpoint.cache.template_file = template_file_value;
        } else if (PathSchemeUtils::IsRemotePath(endpoint_dir.string())) {
            endpoint.cache.template_file = PathSchemeUtils::JoinUrl(endpoint_dir.string(), template_file_value);
        } else if (template_file_path.is_absolute()) {
            endpoint.cache.template_file = template_file_value;
        } else {
            endpoint.cache.template_file = (endpoint_dir / template_file_path).string();
        }
    }

    if (endpoint.cache.enabled && !endpoint.cache.table.empty() && !endpoint.cache.template_file) {
        const std::string name = !endpoint.urlPath.empty() ? endpoint.urlPath : endpoint.templateSource;
        CROW_LOG_WARNING << "cache on " << name
                         << " has no template-file: its endpoint template is materialised with a full refresh; "
                            "declare template-file for incremental refreshes and read the cache table from "
                            "template-source";
    }

    CROW_LOG_DEBUG << "\t\tCache Enabled: " << (endpoint.cache.enabled ? "true" : "false");
    CROW_LOG_DEBUG << "\t\tCache Table: " << endpoint.cache.table;
    CROW_LOG_DEBUG << "\t\tCache Schema: " << endpoint.cache.schema;
    if (endpoint.cache.schedule) {
        CROW_LOG_DEBUG << "\t\tSchedule: " << endpoint.cache.schedule.value();
    }
    if (endpoint.cache.cursor) {
        CROW_LOG_DEBUG << "\t\tCursor Column: " << endpoint.cache.cursor->column << " Type: " << endpoint.cache.cursor->type;
    }
    if (endpoint.cache.rollback_window) {
        CROW_LOG_DEBUG << "\t\tRollback Window: " << endpoint.cache.rollback_window.value();
    }
    if (!endpoint.cache.primary_keys.empty()) {
        CROW_LOG_DEBUG << "\t\tPrimary Keys: " << endpoint.cache.primary_keys.size();
    }
    if (endpoint.cache.template_file) {
        CROW_LOG_DEBUG << "\t\tTemplate File: " << endpoint.cache.template_file.value();
    }
    
    // Parse write operation cache options
    if (cache_node["invalidate-on-write"]) {
        endpoint.cache.invalidate_on_write = safeGet<bool>(cache_node, "invalidate-on-write", "cache.invalidate-on-write", false);
    }
    
    if (cache_node["refresh-on-write"]) {
        endpoint.cache.refresh_on_write = safeGet<bool>(cache_node, "refresh-on-write", "cache.refresh-on-write", false);
    }
    
    if (endpoint.cache.invalidate_on_write) {
        CROW_LOG_DEBUG << "\t\tInvalidate on Write: true";
    }
    if (endpoint.cache.refresh_on_write) {
        CROW_LOG_DEBUG << "\t\tRefresh on Write: true";
    }
}

void ConfigManager::parseEndpointHeartbeat(const YAML::Node& endpoint_config, EndpointConfig& endpoint) {
    CROW_LOG_DEBUG << "\tParsing endpoint heartbeat configuration";
    if (endpoint_config["heartbeat"]) {
        auto heartbeat_node = endpoint_config["heartbeat"];
        endpoint.heartbeat.enabled = safeGet<bool>(heartbeat_node, "enabled", "heartbeat.enabled", false);
        if (endpoint.heartbeat.enabled) {
            CROW_LOG_DEBUG << "\t\tHeartbeat enabled for endpoint: " << endpoint.urlPath;
        }

        if (heartbeat_node["params"]) {
            for (const auto& param : heartbeat_node["params"]) {
                endpoint.heartbeat.params[param.first.as<std::string>()] = param.second.as<std::string>();
            }
        }
    }
}

// Connection configuration methods

namespace {

// Lowercased with runs of whitespace collapsed to a single space, so the scan
// below is not defeated by formatting. Connection `init` blocks are typically
// multi-line YAML literals.
std::string normaliseSql(const std::string& sql) {
    std::string out;
    out.reserve(sql.size());
    bool in_space = false;
    for (const char c : sql) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            in_space = true;
            continue;
        }
        if (in_space && !out.empty()) {
            out.push_back(' ');
        }
        in_space = false;
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

// True when `init` attaches a SQLite database. Deliberately narrow: a false
// positive costs throughput on a connection that did not need it, so we match
// the documented DuckDB spelling rather than guessing from file extensions.
bool attachesSqlite(const std::string& init) {
    const std::string sql = normaliseSql(init);
    if (sql.find("attach") == std::string::npos) {
        return false;
    }
    return sql.find("type sqlite") != std::string::npos ||
           sql.find("type 'sqlite'") != std::string::npos ||
           sql.find("type \"sqlite\"") != std::string::npos;
}

}  // namespace

bool ConnectionConfig::serialisesAccess() const {
    // An explicit setting always wins - both ways. An operator who has measured
    // their own backend should not have to argue with our heuristic.
    if (serialize_access.has_value()) {
        return *serialize_access;
    }
    return attachesSqlite(init);
}

void ConfigManager::parseConnections() {
    CROW_LOG_INFO << "Parsing connections";
    if (config["connections"]) {
        auto connections_node = config["connections"];
        for (const auto& connection : connections_node) {
            std::string name = connection.first.as<std::string>();
            CROW_LOG_DEBUG << "Parsing connection: " << name;
            ConnectionConfig conn_config;
            
            conn_config.init = safeGet<std::string>(connection.second, "init", "connections." + name + ".init", "");
            conn_config.log_queries = safeGet<bool>(connection.second, "log-queries", "connections." + name + ".log-queries", false);
            conn_config.log_parameters = safeGet<bool>(connection.second, "log-parameters", "connections." + name + ".log-parameters", false);

            if (connection.second["serialize-access"]) {
                conn_config.serialize_access =
                    safeGet<bool>(connection.second, "serialize-access",
                                  "connections." + name + ".serialize-access", false);
            }
            
            CROW_LOG_DEBUG << "Connection " << name << ": log_queries=" << conn_config.log_queries 
                           << ", log_parameters=" << conn_config.log_parameters;

            if (connection.second["properties"]) {
                auto properties = connection.second["properties"];
                for (const auto& prop : properties) {
                    conn_config.properties[prop.first.as<std::string>()] = prop.second.as<std::string>();
                }
            }

            connections[name] = conn_config;
        }
    }
    CROW_LOG_INFO << "Parsed " << connections.size() << " connections";
}

// Rate limit configuration methods
void ConfigManager::parseRateLimitConfig() {
    CROW_LOG_INFO << "Parsing rate limit configuration";
    if (config["rate_limit"]) {
        auto rate_limit_node = config["rate_limit"];
        // Same defaults and named errors as the endpoint-level `rate-limit:`.
        // These were bare .as<>() calls, so `rate_limit: {enabled: false}` -
        // switching the limiter OFF - stopped startup with "bad conversion"
        // and no key name, because `max` and `interval` were absent.
        rate_limit_config.enabled = safeGet<bool>(rate_limit_node, "enabled", "rate_limit.enabled", false);
        rate_limit_config.max = safeGet<int>(rate_limit_node, "max", "rate_limit.max", 100);
        rate_limit_config.interval = safeGet<int>(rate_limit_node, "interval", "rate_limit.interval", 60);
        if (rate_limit_node["key"]) {
            rate_limit_config.key_strategy = safeGet<std::string>(rate_limit_node, "key", "rate_limit.key");
        }
        CROW_LOG_DEBUG << "Rate Limit: enabled=" << rate_limit_config.enabled
                       << ", max=" << rate_limit_config.max
                       << ", interval=" << rate_limit_config.interval
                       << ", key=" << rate_limit_config.key_strategy;
    }
}

// Auth configuration methods
void ConfigManager::parseAuthConfig() {
    CROW_LOG_INFO << "Parsing auth configuration";
    PasswordVerificationCache::instance().clear();
    if (config["auth"]) {
        auto auth_node = config["auth"];
        // Same rule as an endpoint block (DeclaresAuthentication). A missing
        // `enabled` used to be a yaml-cpp conversion error at startup.
        auth_enabled = safeGet<bool>(auth_node, "enabled", "auth.enabled", DeclaresAuthentication(auth_node));
        if (!auth_node["enabled"]) {
            CROW_LOG_INFO << "Global `auth:` has no `enabled` key: authentication is "
                          << (auth_enabled ? "ON (it configures authentication; write `enabled: false` to turn it off)"
                                           : "OFF (it configures nothing)");
        }
        CROW_LOG_DEBUG << "Auth enabled: " << auth_enabled;

        if (auth_node["type"]) {
            global_auth_config.type = normalizeAuthType(auth_node["type"].as<std::string>());
            CROW_LOG_DEBUG << "Auth type: " << global_auth_config.type;
        }
        global_auth_config.roles = safeGet<std::vector<std::string>>(auth_node, "roles", "auth.roles", std::vector<std::string>());
        if (auth_node["jwt-secret"]) {
            global_auth_config.jwt_secret = auth_node["jwt-secret"].as<std::string>();
        }
        if (auth_node["jwt-issuer"]) {
            global_auth_config.jwt_issuer = auth_node["jwt-issuer"].as<std::string>();
            CROW_LOG_DEBUG << "JWT issuer: " << global_auth_config.jwt_issuer;
        }
        if (auth_node["allowed-audiences"]) {
            global_auth_config.allowed_audiences = safeGet<std::vector<std::string>>(
                auth_node, "allowed-audiences", "auth.allowed-audiences", std::vector<std::string>{});
        }
        if (auth_node["require-exp"]) {
            global_auth_config.require_exp = safeGet<bool>(auth_node, "require-exp", "auth.require-exp", false);
        }

        if (auth_node["users"]) {
            for (const auto& user : auth_node["users"]) {
                AuthUser auth_user;
                auth_user.username = user["username"].as<std::string>();
                auth_user.password = user["password"].as<std::string>();
                if (auth_user.username.empty() || auth_user.password.empty()) {
                    throw std::runtime_error(
                        "auth.users: a user has an empty username or password. If it comes from "
                        "{{env.NAME}}, that variable is unset or empty.");
                }
                if (user["roles"]) {
                    auth_user.roles = user["roles"].as<std::vector<std::string>>();
                }
                global_auth_config.users.push_back(auth_user);
                CROW_LOG_DEBUG << "Added user: " << auth_user.username << " with " << auth_user.roles.size() << " roles";
            }
        }

        if (auth_node["from-aws-secretmanager"]) {
            global_auth_config.from_aws_secretmanager = parseAwsSecretManagerNode(auth_node["from-aws-secretmanager"]);
        }

        // Parse OIDC configuration if present — store in global_auth_config
        if (auth_node["oidc"]) {
            CROW_LOG_INFO << "Parsing global OIDC configuration";
            global_auth_config.oidc = parseOIDCConfigNode(auth_node["oidc"]);
            CROW_LOG_INFO << "Global OIDC configuration parsed: issuer=" << global_auth_config.oidc->issuer_url;
        }
        if (auth_enabled) {
            RequireKnownAuthType(global_auth_config.type, "Top-level `auth:`");
            warnIgnoredAuthKeys(auth_node, global_auth_config.type, "Top-level `auth:`");
        }
    }
}

// Helper to parse OIDC configuration from a YAML node
OIDCConfig ConfigManager::parseOIDCConfigNode(const YAML::Node& oidc_node, const std::string& log_prefix) const {
    OIDCConfig oidc_config;

    // Basic OIDC settings
    if (oidc_node["issuer-url"]) {
        oidc_config.issuer_url = oidc_node["issuer-url"].as<std::string>();
        CROW_LOG_DEBUG << log_prefix << "OIDC issuer URL: " << oidc_config.issuer_url;
    }

    if (oidc_node["client-id"]) {
        oidc_config.client_id = oidc_node["client-id"].as<std::string>();
        CROW_LOG_DEBUG << log_prefix << "OIDC client ID: " << oidc_config.client_id;
    }

    if (oidc_node["client-secret"]) {
        oidc_config.client_secret = oidc_node["client-secret"].as<std::string>();
    }

    // Provider type for presets
    if (oidc_node["provider-type"]) {
        oidc_config.provider_type = oidc_node["provider-type"].as<std::string>();
        CROW_LOG_DEBUG << log_prefix << "OIDC provider type: " << oidc_config.provider_type;
    }

    // Preset placeholder values ({tenant}, {realm}, {domain} in issuer-url).
    if (oidc_node["tenant-id"]) {
        oidc_config.tenant_id = oidc_node["tenant-id"].as<std::string>();
    } else if (oidc_node["tenant"]) {
        oidc_config.tenant_id = oidc_node["tenant"].as<std::string>();
    }
    if (oidc_node["realm"]) {
        oidc_config.realm = oidc_node["realm"].as<std::string>();
    }
    if (oidc_node["domain"]) {
        oidc_config.domain = oidc_node["domain"].as<std::string>();
    }

    // Token validation settings
    if (oidc_node["allowed-audiences"]) {
        oidc_config.allowed_audiences = oidc_node["allowed-audiences"].as<std::vector<std::string>>();
    }

    if (oidc_node["verify-expiration"]) {
        oidc_config.verify_expiration = oidc_node["verify-expiration"].as<bool>();
    }

    if (oidc_node["clock-skew-seconds"]) {
        oidc_config.clock_skew_seconds = oidc_node["clock-skew-seconds"].as<int>();
    }

    // Claim mapping
    if (oidc_node["username-claim"]) {
        oidc_config.username_claim = oidc_node["username-claim"].as<std::string>();
        oidc_config.username_claim_explicit = true;
    }

    if (oidc_node["email-claim"]) {
        oidc_config.email_claim = oidc_node["email-claim"].as<std::string>();
    }

    if (oidc_node["roles-claim"]) {
        oidc_config.roles_claim = oidc_node["roles-claim"].as<std::string>();
        oidc_config.roles_claim_explicit = true;
    }

    if (oidc_node["groups-claim"]) {
        oidc_config.groups_claim = oidc_node["groups-claim"].as<std::string>();
    }

    if (oidc_node["role-claim-path"]) {
        oidc_config.role_claim_path = oidc_node["role-claim-path"].as<std::string>();
        CROW_LOG_DEBUG << log_prefix << "OIDC role claim path: " << oidc_config.role_claim_path;
    }

    // OAuth flows
    if (oidc_node["enable-client-credentials"]) {
        oidc_config.enable_client_credentials = oidc_node["enable-client-credentials"].as<bool>();
    }

    if (oidc_node["enable-refresh-tokens"]) {
        oidc_config.enable_refresh_tokens = oidc_node["enable-refresh-tokens"].as<bool>();
    }

    if (oidc_node["scopes"]) {
        oidc_config.scopes = oidc_node["scopes"].as<std::vector<std::string>>();
    }

    // JWKS caching
    if (oidc_node["jwks-cache-hours"]) {
        oidc_config.jwks_cache_hours = oidc_node["jwks-cache-hours"].as<int>();
    }
    if (oidc_node["jwks-cooldown-seconds"]) {
        oidc_config.jwks_cooldown_seconds = oidc_node["jwks-cooldown-seconds"].as<int>();
        if (oidc_config.jwks_cooldown_seconds < 0) {
            throw ConfigurationError("must be >= 0", "auth.oidc.jwks-cooldown-seconds");
        }
    }

    // Warn on OIDC keys that are parsed for config completeness / presets but unused by token validation.
    std::string unused_oidc_keys;
    for (const char* key : {"client-secret", "groups-claim", "enable-client-credentials",
                            "enable-refresh-tokens", "scopes"}) {
        if (oidc_node[key]) {
            unused_oidc_keys += (unused_oidc_keys.empty() ? "" : ", ") + std::string(key);
        }
    }
    if (!unused_oidc_keys.empty()) {
        CROW_LOG_WARNING << log_prefix << "OIDC configuration sets key(s) that are not enforced during "
                         << "request token validation and have no effect: " << unused_oidc_keys;
    }

    // Validate at LOAD, against the preset as it will be applied at request
    // time. Before, a preset issuer-url with an unsubstitutable placeholder
    // was only logged ("OIDC configuration error") on the first request and
    // every token was then refused - a config that read as protected and
    // could authenticate nobody.
    {
        OIDCConfig effective = oidc_config;
        OIDCProviderPresets::applyPreset(effective);
        const std::string problem = OIDCProviderPresets::validateProviderConfig(effective);
        if (!problem.empty()) {
            throw ConfigurationError(log_prefix + "OIDC: " + problem, "auth.oidc");
        }
    }

    return oidc_config;
}

// HTTPS configuration methods
void ConfigManager::parseCorsConfig() {
    CROW_LOG_INFO << "Parsing CORS configuration";
    cors_config = CorsConfig{};  // defaults to empty allowlist → wildcard

    if (!config["cors"]) {
        CROW_LOG_DEBUG << "CORS configuration not found, using defaults (Access-Control-Allow-Origin: *)";
        return;
    }

    auto cors_node = config["cors"];
    if (cors_node["allow-origins"]) {
        for (const auto& entry : cors_node["allow-origins"]) {
            cors_config.allow_origins.push_back(entry.as<std::string>());
        }
    }
    if (cors_node["allow-headers"]) {
        for (const auto& entry : cors_node["allow-headers"]) {
            cors_config.allow_headers.push_back(entry.as<std::string>());
        }
    }
    if (cors_node["allow-methods"]) {
        for (const auto& entry : cors_node["allow-methods"]) {
            cors_config.allow_methods.push_back(entry.as<std::string>());
        }
    }
    cors_config.reject_disallowed_origins =
        safeGet<bool>(cors_node, "reject-disallowed-origins", "cors.reject-disallowed-origins", false);
    CROW_LOG_DEBUG << "CORS allow-origins count: " << cors_config.allow_origins.size();
}

void ConfigManager::parseHttpsConfig() {
    if (config["enforce-https"]) {
        auto https_node = config["enforce-https"];
        if (https_node.IsMap()) {
            https_config.enabled = safeGet<bool>(https_node, "enabled", "enforce-https.enabled", false);
            
            if (https_config.enabled) {
                https_config.ssl_cert_file = safeGet<std::string>(https_node, "ssl-cert-file", "enforce-https.ssl-cert-file", "");
                https_config.ssl_key_file = safeGet<std::string>(https_node, "ssl-key-file", "enforce-https.ssl-key-file", "");

                if (https_config.ssl_cert_file.empty() || https_config.ssl_key_file.empty()) {
                    throw ConfigurationError("SSL certificate and key files must be specified when HTTPS is enabled", "enforce-https");
                }
            }
        } else {
            throw ConfigurationError("'enforce-https' must be a map", "enforce-https");
        }
    } else {
        https_config.enabled = false;
    }
}

// Global heartbeat configuration methods
void ConfigManager::parseGlobalHeartbeatConfig() {
    CROW_LOG_INFO << "Parsing global heartbeat configuration";
    if (config["heartbeat"]) {
        auto heartbeat_node = config["heartbeat"];

        global_heartbeat_config.enabled = safeGet<bool>(heartbeat_node, "enabled", "heartbeat.enabled", false);
        if (global_heartbeat_config.enabled) {
            CROW_LOG_DEBUG << "Global heartbeat enabled";
        }

        const int worker_interval = safeGet<int>(heartbeat_node, "worker-interval", "heartbeat.worker-interval",
                                                 static_cast<int>(GlobalHeartbeatConfig::kDefaultWorkerInterval.count()));
        if (worker_interval <= 0) {
            throw ConfigurationError("heartbeat.worker-interval must be a positive number of seconds",
                                     "heartbeat.worker-interval");
        }
        global_heartbeat_config.workerInterval = std::chrono::seconds(worker_interval);
    }
    CROW_LOG_INFO << "Heartbeat worker interval: " << global_heartbeat_config.workerInterval.count()
                  << " s" << (config["heartbeat"] && config["heartbeat"]["worker-interval"] ? "" : " (default)");
}

// Utility methods
std::string ConfigManager::makePathRelativeToBasePathIfNecessary(const std::string& value) const {
    if (value.find("./") == 0 || value.find("../") == 0) {
        std::filesystem::path relativePath(value);
        // A remote config (--config s3://...) has no directory on disk: `./data/x.ducklake` means
        // the server's working directory, not `<cwd>/s3:/bucket/data/x.ducklake`.
        const bool remote_base = PathSchemeUtils::IsRemotePath(base_path.string());
        std::filesystem::path absolutePath =
            std::filesystem::absolute(remote_base ? relativePath : base_path / relativePath).lexically_normal();
        return absolutePath.string();
    }
    return value;
}

std::unordered_map<std::string, std::string> ConfigManager::getPropertiesForTemplates(const std::string& connectionName) const {
    // Add validation for empty connection name
    if (connectionName.empty()) {
        CROW_LOG_WARNING << "getPropertiesForTemplates called with empty connection name";
        return {};
    }

    // Add validation for connections map
    if (connections.empty()) {
        CROW_LOG_WARNING << "getPropertiesForTemplates called with empty connections map";
        return {};
    }

    // Use find() instead of at() to avoid potential exceptions
    auto connIt = connections.find(connectionName);
    if (connIt == connections.end()) {
        CROW_LOG_WARNING << "No connection found for name: " << connectionName;
        return {};
    }

    try {
        const auto& props = connIt->second.properties;
        std::unordered_map<std::string, std::string> propsForTemplates;

        for (const auto& [key, value] : props) {
            if (key.empty()) {
                CROW_LOG_WARNING << "Empty key found in properties for connection: " << connectionName;
                continue;
            }
            try {
                propsForTemplates[key] = makePathRelativeToBasePathIfNecessary(value);
            } catch (const std::exception& e) {
                CROW_LOG_ERROR << "Error processing property " << key << ": " << e.what();
                continue;
            }
        }

        return propsForTemplates;
    } catch (const std::exception& e) {
        CROW_LOG_ERROR << "Exception in getPropertiesForTemplates: " << e.what();
        return {};
    }
}

std::string ConfigManager::getFullCacheSourcePath(const EndpointConfig& endpoint) const {
    if (!endpoint.cache.enabled || endpoint.cache.table.empty()) {
        return "";
    }
    // Cache templates now resolved via YAML; this helper is deprecated in DuckLake flow
    return "";
}

// Safe getter methods
template<typename T>
T ConfigManager::safeGet(const YAML::Node& node, const std::string& key, const std::string& path, const T& defaultValue) const {
    if (!node[key]) {
        return defaultValue;
    }
    try {
        return node[key].as<T>();
    } catch (const YAML::Exception& e) {
        throw ConfigurationError("Invalid value for key: " + key + ", Error: " + e.what(), path);
    }
}

template<typename T>
T ConfigManager::safeGet(const YAML::Node& node, const std::string& key, const std::string& path) const {
    if (!node[key]) {
        throw ConfigurationError("Missing required key: " + key, path);
    }
    try {
        return node[key].as<T>();
    } catch (const YAML::Exception& e) {
        throw ConfigurationError("Invalid value for key: " + key + ", Error: " + e.what(), path);
    }
}

// Getter methods
std::string ConfigManager::getProjectName() const { return project_name; }
std::string ConfigManager::getProjectDescription() const { return project_description; }
std::string ConfigManager::getServerName() const { return server_name; }
int ConfigManager::getHttpPort() const { return http_port; }
void ConfigManager::setHttpPort(int port) { http_port = port; }
std::string ConfigManager::getHttpHost() const { return http_host; }
void ConfigManager::setHttpHost(const std::string& host) { http_host = host; }
std::string ConfigManager::getTemplatePath() const { return template_config.path; }
std::filesystem::path ConfigManager::getFullTemplatePath() const {
    // Never join a URL as a filesystem path (on Windows `path("s3://b") / x` becomes `s3:\\b`): a remote
    // template.path is returned as written.
    if (PathSchemeUtils::IsRemotePath(template_config.path)) {
        return std::filesystem::path(template_config.path);
    }
    return std::filesystem::path(base_path) / template_config.path;
}
std::shared_ptr<IFileProvider> ConfigManager::getFileProvider() const {
    // For remote template paths with caching enabled, wrap with CachingFileProvider
    if (storage_config.cache.enabled && PathSchemeUtils::IsRemotePath(template_config.path)) {
        FileCacheConfig cache_config;
        cache_config.enabled = true;
        cache_config.ttl = storage_config.cache.ttl;
        cache_config.max_size_bytes = storage_config.cache.max_size_bytes;

        std::lock_guard<MovableMutex> guard(remote_provider_mutex);
        if (!remote_caching_provider_) {
            remote_caching_provider_ =
                std::make_shared<CachingFileProvider>(FileProviderFactory::CreateDuckDBProvider(), cache_config);
        }
        return remote_caching_provider_;
    }

    // Remote template path without a file cache: read straight through the VFS.
    // (It fell through to the local provider, so every render of a remote
    // template failed with "file not found".)
    if (PathSchemeUtils::IsRemotePath(template_config.path)) {
        return FileProviderFactory::CreateDuckDBProvider();
    }

    // Bundled mode (#62): templates live in the in-memory archive, not on
    // disk. Route through the factory so SQLTemplateProcessor gets an
    // EmbeddedArchiveFileProvider when SetBundleContents has been called.
    // Falls back to LocalFileProvider when no bundle is active, which
    // matches the pre-bundled behaviour.
    if (FileProviderFactory::GetBundleContents() != nullptr) {
        return FileProviderFactory::CreateProvider(template_config.path);
    }

    return config_loader->getFileProvider();
}
std::string ConfigManager::getCacheSchema() const { return cache_schema; }
const std::unordered_map<std::string, ConnectionConfig>& ConfigManager::getConnections() const { return connections; }
const RateLimitConfig& ConfigManager::getRateLimitConfig() const { return rate_limit_config; }
bool ConfigManager::isHttpsEnforced() const { return https_config.enabled; }
const HttpsConfig& ConfigManager::getHttpsConfig() const { return https_config; }
bool ConfigManager::isAuthEnabled() const { return auth_enabled; }
std::optional<OIDCConfig> ConfigManager::getGlobalOIDCConfig() const { return global_auth_config.oidc; }
std::shared_ptr<const std::vector<EndpointConfig>> ConfigManager::getEndpoints() const {
    return endpointsSnapshot();
}

std::shared_ptr<const std::vector<EndpointConfig>> ConfigManager::endpointsSnapshot() const {
    if (t_endpoint_pin.owner == this && t_endpoint_pin.snapshot) {
        return t_endpoint_pin.snapshot;
    }
    return liveEndpointsSnapshot();
}

std::shared_ptr<const std::vector<EndpointConfig>> ConfigManager::liveEndpointsSnapshot() const {
    std::lock_guard<MovableMutex> guard(endpoints_mutex);
    return endpoints_snapshot;
}

std::shared_ptr<const std::vector<DashboardConfig>> ConfigManager::getDashboards() const {
    return liveDashboardsSnapshot();
}

std::shared_ptr<const std::vector<DashboardConfig>> ConfigManager::liveDashboardsSnapshot() const {
    std::lock_guard<MovableMutex> guard(endpoints_mutex);
    return dashboards_snapshot;
}

std::optional<DashboardConfig> ConfigManager::getDashboardById(const std::string& id) const {
    auto snap = liveDashboardsSnapshot();
    for (const auto& d : *snap) {
        if (d.id == id) {
            return d;
        }
    }
    return std::nullopt;
}

void ConfigManager::setDashboardPlanner(std::function<void(DashboardConfig&)> planner) {
    std::lock_guard<MovableMutex> guard(endpoints_mutex);
    dashboard_planner_ = std::move(planner);
}

DashboardConfig ConfigManager::loadDashboardCandidate(
    const std::string& config_file,
    ExtendedYamlParser& yaml,
    const std::function<void(DashboardConfig&)>& planner) const {
    auto provider = getFileProvider();
    if (!provider) {
        provider = std::make_shared<LocalFileProvider>();
    }
    auto dash = DashboardLoader::parseFromFile(config_file, base_path, yaml, *provider);
    for (const auto& conn_name : dash.connections) {
        if (connections.find(conn_name) == connections.end()) {
            throw std::runtime_error("Dashboard '" + dash.id + "' references unknown connection '" +
                                     conn_name + "'");
        }
    }
    if (planner) {
        planner(dash);
    }
    if (!dashboards_global_config.ui_assets_dir.empty() && dash.planned) {
        auto asset_provider = FileProviderFactory::CreateProvider(dashboards_global_config.ui_assets_dir);
        const auto manifest =
            DashboardAppHandler::loadManifest(dashboards_global_config.ui_assets_dir, *asset_provider);
        if (!dashboards_global_config.extension_version.empty()) {
            DashboardAppHandler::verifyAssetVersionMatch(
                manifest.version, dashboards_global_config.extension_version, "anofox_visualization");
        } else if (!dash.plan.version.empty()) {
            DashboardAppHandler::verifyAssetVersionMatch(
                manifest.version, dash.plan.version, "dashboard '" + dash.id + "' plan");
        }
    }
    return dash;
}

std::vector<std::string> ConfigManager::planLoadedDashboards(bool collect_errors) {
    std::function<void(DashboardConfig&)> planner;
    std::shared_ptr<const std::vector<DashboardConfig>> base_snapshot;
    std::shared_ptr<std::vector<DashboardConfig>> next;
    {
        std::lock_guard<MovableMutex> guard(endpoints_mutex);
        planner = dashboard_planner_;
        base_snapshot = dashboards_snapshot;
        next = std::make_shared<std::vector<DashboardConfig>>(*base_snapshot);
    }
    if (!planner || next->empty()) {
        return {};
    }
    std::vector<std::string> errors;
    for (auto& dash : *next) {
        try {
            planner(dash);
        } catch (const std::exception& e) {
            if (!collect_errors) {
                throw;
            }
            errors.emplace_back(e.what());
        }
    }
    std::vector<std::function<void()>> listeners;
    {
        std::lock_guard<MovableMutex> guard(endpoints_mutex);
        if (dashboards_snapshot != base_snapshot) {
            throw std::runtime_error("Concurrent dashboard modification during planning");
        }
        dashboards_snapshot = std::shared_ptr<const std::vector<DashboardConfig>>(std::move(next));
        listeners = endpoints_changed_listeners;
    }
    notifyEndpointsChanged(listeners);
    return errors;
}

void ConfigManager::parseDashboardsConfig() {
    dashboards_global_config = DashboardsGlobalConfig{};
    auto dash_node = config["dashboards"];
    std::string raw_dir;
    bool explicit_dir = false;
    if (dash_node) {
        if (!dash_node.IsMap()) {
            throw ConfigurationError("'dashboards' must be a mapping", "dashboards");
        }
        for (const auto& entry : dash_node) {
            const std::string k = entry.first.IsScalar() ? entry.first.Scalar() : "<non-scalar>";
            if (k != "ui-assets-dir" && k != "public-origin") {
                throw ConfigurationError("Unknown key 'dashboards." + k + "'", "dashboards." + k);
            }
        }
        if (dash_node["ui-assets-dir"]) {
            if (!dash_node["ui-assets-dir"].IsScalar()) {
                throw ConfigurationError("dashboards.ui-assets-dir must be a string path", "dashboards.ui-assets-dir");
            }
            raw_dir = dash_node["ui-assets-dir"].as<std::string>();
            if (raw_dir.empty()) {
                throw ConfigurationError("dashboards.ui-assets-dir must not be empty", "dashboards.ui-assets-dir");
            }
            for (const auto& part : std::filesystem::path(raw_dir)) {
                if (part == "..") {
                    throw ConfigurationError("dashboards.ui-assets-dir must not contain '..'", "dashboards.ui-assets-dir");
                }
            }
            explicit_dir = true;
        }
        if (dash_node["public-origin"]) {
            if (!dash_node["public-origin"].IsScalar()) {
                throw ConfigurationError("dashboards.public-origin must be a string origin", "dashboards.public-origin");
            }
            try {
                dashboards_global_config.public_origin =
                    DashboardAppHandler::normalizePublicOrigin(dash_node["public-origin"].as<std::string>());
            } catch (const std::exception& e) {
                throw ConfigurationError(e.what(), "dashboards.public-origin");
            }
        }
    }

    auto resolve_dir = [&](const std::string& raw) -> std::string {
        if (PathSchemeUtils::IsRemotePath(raw)) {
            std::string trimmed = raw;
            while (trimmed.size() > 1 && trimmed.back() == '/') {
                trimmed.pop_back();
            }
            return trimmed;
        }
        if (raw.rfind("embed://", 0) == 0) {
            return raw;
        }
        std::filesystem::path rel(raw);
        if (FileProviderFactory::GetBundleContents() != nullptr) {
            std::string key = normalizeBundleKey(
                rel.is_absolute() ? rel.lexically_normal().generic_string()
                                  : (base_path / rel).lexically_normal().generic_string());
            auto provider = FileProviderFactory::CreateProvider(key);
            const std::string manifest_candidate = key.empty() ? "manifest.json" : (key + "/manifest.json");
            if (!provider->FileExists(manifest_candidate) && provider->FileExists("ui-assets/manifest.json")) {
                return "ui-assets";
            }
            return key;
        }
        if (rel.is_absolute()) {
            return rel.lexically_normal().string();
        }
        if (PathSchemeUtils::IsRemotePath(base_path.string())) {
            return PathSchemeUtils::JoinUrl(base_path.string(), raw);
        }
        return std::filesystem::absolute((base_path / rel).lexically_normal()).lexically_normal().string();
    };

    if (explicit_dir) {
        dashboards_global_config.ui_assets_dir = resolve_dir(raw_dir);
        dashboards_global_config.ui_assets_dir_explicit = true;
        auto provider = FileProviderFactory::CreateProvider(dashboards_global_config.ui_assets_dir);
        const auto manifest = DashboardAppHandler::loadManifest(dashboards_global_config.ui_assets_dir, *provider);
        dashboards_global_config.ui_assets_version = manifest.version;
        if (!manifest.entry.empty()) {
            dashboards_global_config.ui_assets_entry = manifest.entry;
        }
        CROW_LOG_INFO << "Configured dashboard UI assets dir '" << dashboards_global_config.ui_assets_dir
                      << "' (version " << dashboards_global_config.ui_assets_version << ")";
    } else {
        const std::string auto_dir = resolve_dir("ui-assets");
        auto provider = FileProviderFactory::CreateProvider(auto_dir);
        const std::string clean_probe = normalizeBundleKey(auto_dir);
        const std::string manifest_probe = clean_probe.empty() ? "manifest.json" : (clean_probe + "/manifest.json");
        if (provider->FileExists(manifest_probe)) {
            const auto manifest = DashboardAppHandler::loadManifest(auto_dir, *provider);
            dashboards_global_config.ui_assets_dir = auto_dir;
            dashboards_global_config.ui_assets_version = manifest.version;
            if (!manifest.entry.empty()) {
                dashboards_global_config.ui_assets_entry = manifest.entry;
            }
            CROW_LOG_INFO << "Auto-detected dashboard UI assets dir '" << dashboards_global_config.ui_assets_dir
                          << "' (version " << dashboards_global_config.ui_assets_version << ")";
        }
    }

    DashboardAppHandler::setOriginPolicy(http_config.trusted_proxy_rules, dashboards_global_config.public_origin);
    DashboardAppHandler::setDefaultAssetsEntry(dashboards_global_config.ui_assets_entry);
}

void ConfigManager::validateDashboardAssets(DatabaseManager& db_manager) {
    if (dashboards_global_config.ui_assets_dir.empty()) {
        return;
    }
    auto provider = FileProviderFactory::CreateProvider(dashboards_global_config.ui_assets_dir);
    const auto manifest = DashboardAppHandler::loadManifest(dashboards_global_config.ui_assets_dir, *provider);
    dashboards_global_config.ui_assets_version = manifest.version;
    if (!manifest.entry.empty()) {
        dashboards_global_config.ui_assets_entry = manifest.entry;
    }
    DashboardAppHandler::setDefaultAssetsEntry(dashboards_global_config.ui_assets_entry);

    const std::string ext_version = DashboardAppHandler::queryExtensionVersion(db_manager);
    dashboards_global_config.extension_version = ext_version;
    if (!ext_version.empty()) {
        DashboardAppHandler::verifyAssetVersionMatch(
            manifest.version, ext_version, "anofox_visualization");
        return;
    }

    auto dashboards = liveDashboardsSnapshot();
    if (!dashboards) {
        return;
    }
    for (const auto& dash : *dashboards) {
        if (dash.planned && !dash.plan.version.empty()) {
            DashboardAppHandler::verifyAssetVersionMatch(
                manifest.version, dash.plan.version, "dashboard '" + dash.id + "' plan");
        }
    }
}

std::vector<std::string> ConfigManager::dashboardFilesToScan() const {
    if (PathSchemeUtils::IsRemotePath(base_path.string())) {
        return {};
    }
    if (FileProviderFactory::GetBundleContents() != nullptr) {
        return endpointFilesUnder("dashboards");
    }
    const std::filesystem::path dash_dir = base_path / "dashboards";
    std::error_code ec;
    if (!std::filesystem::exists(dash_dir, ec) || !std::filesystem::is_directory(dash_dir, ec)) {
        return {};
    }
    return endpointFilesUnder(dash_dir);
}

namespace {

// Of the endpoints in `endpoints` that match `path` (and `accept`), the one
// that answers it: the most specific route (RouteTranslator::compareSpecificity),
// never simply the first in the table. First-match made precedence depend on
// load order - recursive_directory_iterator order, and a reload moved the
// file to the end - so an open `/customers/7` or `/:z/:x/b` could answer the
// URLs of a protected `/customers/:id` or `/a/:x/b`, and a reload of the
// protected file could flip a live URL from 401 to 200. Every request-time
// lookup (rate limit, auth, the handler) goes through here, so all three
// always resolve the same endpoint.
template <typename Accept>
const EndpointConfig* mostSpecificMatch(const std::vector<EndpointConfig>& endpoints, const std::string& path,
                                        Accept accept) {
    const EndpointConfig* best = nullptr;
    for (const auto& endpoint : endpoints) {
        if (!accept(endpoint) || !endpoint.matchesPath(path)) {
            continue;
        }
        if (best == nullptr) {
            best = &endpoint;
            continue;
        }
        // MCP-only entries match by name and have no route to compare.
        if (endpoint.isRESTEndpoint() && best->isRESTEndpoint() &&
            RouteTranslator::compareSpecificity(endpoint.urlPath, best->urlPath) < 0) {
            best = &endpoint;
        }
    }
    return best;
}

}  // namespace

const EndpointConfig* ConfigManager::findEndpoint(const std::vector<EndpointConfig>& endpoints,
                                                  const std::string& path) {
    return mostSpecificMatch(endpoints, path, [](const EndpointConfig&) { return true; });
}

const EndpointConfig* ConfigManager::findEndpoint(const std::vector<EndpointConfig>& endpoints,
                                                  const std::string& path,
                                                  const std::string& httpMethod) {
    // Case-insensitive, empty means GET - on both sides, for endpoints built
    // in code; the parsers already store the canonical form.
    const std::string wanted = CanonicalHttpMethod(httpMethod);
    return mostSpecificMatch(endpoints, path, [&](const EndpointConfig& endpoint) {
        return CanonicalHttpMethod(endpoint.method) == wanted;
    });
}

std::string ConfigManager::CanonicalHttpMethod(const std::string& method) {
    const auto first = method.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) {
        return "GET";
    }
    const auto last = method.find_last_not_of(" \t\r\n");
    std::string out = method.substr(first, last - first + 1);
    std::transform(out.begin(), out.end(), out.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return out;
}

std::string ConfigManager::HttpMethodProblem(const std::string& method, const std::string& endpoint) {
    const std::string canonical = CanonicalHttpMethod(method);
    for (const char* allowed : {"GET", "POST", "PUT", "PATCH", "DELETE"}) {
        if (canonical == allowed) {
            return "";
        }
    }
    return "Endpoint " + endpoint + ": method '" + method +
           "' is not supported; use one of GET, POST, PUT, PATCH, DELETE";
}
std::string ConfigManager::getBasePath() const { return base_path.string(); }

std::string ConfigManager::loadMCPInstructions() const {
    // Priority 1: Inline instructions (if provided)
    if (!mcp_config.instructions.empty()) {
        return mcp_config.instructions;
    }

    // Priority 2: Load from file (if provided)
    if (!mcp_config.instructions_file.empty()) {
        std::string file_path = mcp_config.instructions_file;

        // Make path absolute if relative
        if (file_path[0] != '/') {
            file_path = (std::filesystem::path(base_path) / file_path).string();
        }

        // Read file content
        std::ifstream file(file_path);
        if (!file.is_open()) {
            CROW_LOG_WARNING << "Failed to open MCP instructions file: " << file_path;
            return "";
        }

        std::stringstream buffer;
        buffer << file.rdbuf();
        std::string content = buffer.str();

        CROW_LOG_DEBUG << "Loaded MCP instructions from file ("
                       << content.length() << " characters): " << file_path;

        return content;
    }

    // No instructions configured
    return "";
}

std::string RedactConnectionSecrets(const std::string& text) {
    static const std::regex url_password(R"(([A-Za-z][A-Za-z0-9+.\-]*://[^:/@\s'"]*):([^@\s'"]*)@)");
    // A key naming a secret, `=`, then a single-quoted value or one running to
    // the next separator (space, `;`, `&`, quote).
    static const std::regex key_value(
        R"(\b([A-Za-z_]*(?:password|passwd|secret|token|api_?key|access_?key)[A-Za-z_]*|pwd)(\s*=\s*)('(?:[^'\\]|\\.)*'|[^\s;&'"]+))",
        std::regex::icase);
    std::string out = std::regex_replace(text, url_password, "$1:<redacted>@");
    out = std::regex_replace(out, key_value, "$1$2<redacted>");
    return out;
}

// JSON configuration methods
crow::json::wvalue ConfigManager::getFlapiConfig() const {
    crow::json::wvalue result;
    
    // Manually construct the JSON object from the YAML data
    result["name"] = project_name;
    result["description"] = project_description;
    result["template-path"] = PathSchemeUtils::RedactUrl(template_config.path);
    
    // Add connections
    crow::json::wvalue connectionsJson;
    for (const auto& [name, conn] : connections) {
        crow::json::wvalue connJson;
        // An init script can carry credentials as literals (the shipped SAP
        // example puts a PASSWD there); no key-name predicate finds them.
        connJson["init"] = redactSqlLiterals(conn.init);
        connJson["log-queries"] = conn.log_queries;
        connJson["log-parameters"] = conn.log_parameters;
        connJson["allow"] = conn.allow;

        // connections.*.properties carries passwords, API keys and connection
        // strings. This projection is reachable from GET /config, which was
        // served unauthenticated, so the credentials went to anyone who could
        // reach the port. Redacted at the source rather than at the route, so
        // a future caller of getFlapiConfig() cannot reintroduce the leak by
        // forgetting to filter.
        //
        // Same predicate as the audit log and the span path, so a key that is
        // hidden in a trace is hidden here too.
        crow::json::wvalue propertiesJson;
        for (const auto& [key, value] : conn.properties) {
            propertiesJson[key] = isCredentialKey(key) ? std::string("<redacted>") : value;
        }
        connJson["properties"] = std::move(propertiesJson);
        connectionsJson[name] = std::move(connJson);
    }
    result["connections"] = std::move(connectionsJson);

    // Add cache configuration
    crow::json::wvalue cacheJson;
    cacheJson["backend"] = cache_config.usesDuckLake() ? "ducklake" : "native";
    cacheJson["warmup"] = CacheWarmupModeToString(cache_config.warmup);
    // What actually happens: a read-only replica never warms (it cannot build),
    // and --cache-warmup / FLAPI_CACHE_WARMUP override the file. `warmup` alone
    // showed "always" on a replica that warms nothing.
    {
        CacheWarmupMode effective = cache_config.warmup;
        if (cache_config.ducklake.read_only) {
            effective = CacheWarmupMode::Never;
        } else if (cache_warmup_override) {
            effective = *cache_warmup_override;
        }
        cacheJson["warmup_effective"] = CacheWarmupModeToString(effective);
    }
    if (cache_config.scheduler.enabled_explicit || cache_config.scheduler.scan_interval) {
        crow::json::wvalue schedulerJson;
        schedulerJson["enabled"] = cache_config.scheduler.enabled;
        if (cache_config.scheduler.scan_interval) {
            schedulerJson["scan-interval"] = cache_config.scheduler.scan_interval.value();
        }
        cacheJson["scheduler"] = std::move(schedulerJson);
    }
    if (cache_config.usesDuckLake()) {
        const auto& ducklake = cache_config.ducklake;
        crow::json::wvalue ducklakeJson;
        ducklakeJson["alias"] = ducklake.alias;
        // A Postgres/MySQL metadata-path is a DSN with `password=...`, and both paths
        // may be RESOLVED {{env.X}} values - this answered the secret in clear.
        ducklakeJson["metadata-path"] = RedactConnectionSecrets(ducklake.metadata_path);
        ducklakeJson["data-path"] = RedactConnectionSecrets(ducklake.data_path);
        ducklakeJson["override-data-path"] = ducklake.override_data_path;
        ducklakeJson["read-only"] = ducklake.read_only;
        if (ducklake.data_inlining_row_limit) {
            ducklakeJson["data-inlining-row-limit"] = static_cast<int64_t>(*ducklake.data_inlining_row_limit);
        }
        if (ducklake.retention.keep_last_snapshots || ducklake.retention.max_snapshot_age) {
            crow::json::wvalue retentionJson;
            if (ducklake.retention.keep_last_snapshots) {
                retentionJson["keep-last-snapshots"] = static_cast<int64_t>(*ducklake.retention.keep_last_snapshots);
            }
            if (ducklake.retention.max_snapshot_age) {
                retentionJson["max-snapshot-age"] = *ducklake.retention.max_snapshot_age;
            }
            ducklakeJson["retention"] = std::move(retentionJson);
        }
        if (ducklake.compaction.enabled || ducklake.compaction.schedule) {
            crow::json::wvalue compactionJson;
            compactionJson["enabled"] = ducklake.compaction.enabled;
            if (ducklake.compaction.schedule) {
                compactionJson["schedule"] = *ducklake.compaction.schedule;
            }
            if (ducklake.compaction.delete_threshold) {
                compactionJson["delete-threshold"] = *ducklake.compaction.delete_threshold;
            }
            ducklakeJson["compaction"] = std::move(compactionJson);
        }
        cacheJson["ducklake"] = std::move(ducklakeJson);
    }
    result["cache"] = std::move(cacheJson);
    
    // Add other configurations
    result["auth"]["enabled"] = auth_enabled;
    
    return result;
}

std::string ConfigManager::RemoteTemplateStorageProblem() const {
    if (!PathSchemeUtils::IsRemotePath(getTemplatePath())) {
        return "";
    }
    return "template.path is remote storage (" + PathSchemeUtils::RedactUrl(getTemplatePath()) +
           "): endpoint files there are read-only through the config service and MCP tools. Create, edit or delete "
           "the .yaml and .sql files in the bucket (add the YAML to manifest.txt on plain http(s)), then restart flAPI.";
}

std::string ConfigManager::TemplatePathProblem(const std::string& source) const {
    if (source.empty()) {
        return "";
    }
    if (PathSchemeUtils::IsRemotePath(getTemplatePath()) || PathSchemeUtils::IsRemotePath(source)) {
        // A URL has no symlinks and no cwd: judged as text. Inside means "starts with
        // template.path and never steps up with `..`".
        if (PathSchemeUtils::HasDotDotSegment(source)) {
            return "template path '" + source + "' is outside the templates directory";
        }
        // A local absolute path would be read from this machine's disk, not from
        // the remote template directory: it is never "inside" a remote root.
        if (!PathSchemeUtils::IsRemotePath(source) &&
            (std::filesystem::path(source).is_absolute() || source.front() == '/' || source.front() == '\\')) {
            return "template path '" + source + "' is outside the templates directory";
        }
        if (PathSchemeUtils::IsRemotePath(source)) {
            std::string root = PathSchemeUtils::StripQuery(getTemplatePath());
            if (root.empty() || root.back() != '/') {
                root += '/';
            }
            if (PathSchemeUtils::StripQuery(source).rfind(root, 0) != 0) {
                return "template path '" + source + "' is outside the templates directory";
            }
        }
        return "";
    }
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path root = fs::weakly_canonical(fs::path(getTemplatePath()), ec);
    if (ec) {
        return "the templates directory cannot be resolved";
    }
    const fs::path candidate(source);
    // weakly_canonical resolves symlinks in the part that exists, so a link inside the
    // directory that points outside it is caught as well.
    const fs::path resolved = fs::weakly_canonical(candidate.is_absolute() ? candidate : root / candidate, ec);
    if (ec) {
        return "the template path cannot be resolved";
    }
    const fs::path rel = resolved.lexically_relative(root);
    if (rel.empty() || rel == "." || *rel.begin() == "..") {
        return "template path '" + source + "' is outside the templates directory";
    }
    return "";
}

crow::json::wvalue ConfigManager::getEndpointsConfig() const {
    crow::json::wvalue endpointsJson;
    // Pin the snapshot: this is reachable from the config service on a request
    // thread, concurrently with a writer swapping the table.
    const auto snapshot = endpointsSnapshot();
    std::map<std::string, int> per_path;
    for (const auto& endpoint : *snapshot) {
        if (!endpoint.urlPath.empty()) {
            ++per_path[endpoint.urlPath];
        }
    }
    for (const auto& endpoint : *snapshot) {
        // An MCP tool/resource/prompt has no url-path. Keying by it put every one
        // of them on "" so only the last survived and the CLI could not list the
        // rest; they are keyed by their MCP name instead.
        //
        // A url-path several endpoints share (GET + POST /orders) is keyed
        // "METHOD /path" for each of them: keyed by the path alone, all but the
        // last were dropped from the listing. A path served once keeps its
        // plain key, so existing clients see the same shape.
        std::string key = endpoint.urlPath.empty() ? endpoint.getName() : endpoint.urlPath;
        if (!endpoint.urlPath.empty() && per_path[endpoint.urlPath] > 1) {
            key = EndpointKey(endpoint);
        }
        endpointsJson[key] = serializeEndpointConfig(endpoint, EndpointJsonStyle::CamelCase);
    }
    return endpointsJson;
}

crow::json::wvalue ConfigManager::serializeEndpointConfig(const EndpointConfig& config, EndpointJsonStyle style) const {
    crow::json::wvalue json = crow::json::wvalue::object();

    auto set = [&](const std::string& hyphen_key, const std::string& camel_key, const auto& value) {
        if (style == EndpointJsonStyle::HyphenCase) {
            json[hyphen_key] = value;
        } else {
            json[camel_key] = value;
        }
    };

    if (config.isRESTEndpoint()) {
        set("url-path", "urlPath", config.urlPath);
        set("method", "method", config.method);
        if (!config.description.empty()) {
            set("description", "description", config.description);
        }
        set("template-source", "templateSource", PathSchemeUtils::RedactUrl(config.templateSource));

        if (!config.connection.empty()) {
            auto connection_list = crow::json::wvalue::list();
            for (const auto& conn : config.connection) {
                connection_list.push_back(conn);
            }
            json["connection"] = std::move(connection_list);
        }

        set("with-pagination", "withPagination", config.with_pagination);
        set("total-count", "totalCount", config.total_count);
        if (config.allow_shadowing) {
            set("allow-shadowing", "allowShadowing", true);
        }
        set("request-fields-validation", "requestFieldsValidation", config.request_fields_validation);
    } else {
        // An MCP-only tool/resource runs a template on a connection too; both
        // were left out, so `flapii endpoints list` showed every resource on
        // connection "N/A".
        if (!config.templateSource.empty()) {
            set("template-source", "templateSource", PathSchemeUtils::RedactUrl(config.templateSource));
        }
        if (!config.connection.empty()) {
            auto connection_list = crow::json::wvalue::list();
            for (const auto& conn : config.connection) {
                connection_list.push_back(conn);
            }
            json["connection"] = std::move(connection_list);
        }
    }

    std::vector<crow::json::wvalue> requestFields;
    for (const auto& field : config.request_fields) {
            crow::json::wvalue fieldJson;
        if (style == EndpointJsonStyle::HyphenCase) {
            fieldJson["field-name"] = field.fieldName;
            fieldJson["field-in"] = field.fieldIn;
        } else {
            fieldJson["fieldName"] = field.fieldName;
            fieldJson["fieldIn"] = field.fieldIn;
        }
        fieldJson[(style == EndpointJsonStyle::HyphenCase) ? "description" : "description"] = field.description;
        fieldJson[(style == EndpointJsonStyle::HyphenCase) ? "required" : "required"] = field.required;
        if (!field.defaultValue.empty()) {
            fieldJson[(style == EndpointJsonStyle::HyphenCase) ? "default" : "defaultValue"] = field.defaultValue;
        }

            std::vector<crow::json::wvalue> validatorsJson;
        for (const auto& validator : field.validators) {
            crow::json::wvalue validatorJson;
            validatorJson["type"] = validator.type;
            // The same key names the endpoint YAML uses, so GET -> PUT loses nothing.
            if (validator.type == "string") {
                validatorJson["regex"] = validator.regex;
                if (validator.min > 0) {
                    validatorJson["min-length"] = validator.min;
                }
                if (validator.max > 0) {
                    validatorJson["max-length"] = validator.max;
                }
            } else if (validator.type == "int" || validator.type == "integer") {
                validatorJson["min"] = validator.min;
                validatorJson["max"] = validator.max;
            } else if (validator.type == "number" || validator.type == "float" || validator.type == "double") {
                if (validator.minNumber) {
                    validatorJson["min"] = *validator.minNumber;
                }
                if (validator.maxNumber) {
                    validatorJson["max"] = *validator.maxNumber;
                }
            } else if (validator.type == "enum") {
                crow::json::wvalue::list allowed;
                for (const auto& v : validator.allowedValues) {
                    allowed.push_back(v);
                }
                validatorJson["allowedValues"] = std::move(allowed);
            } else if (validator.type == "date") {
                validatorJson["min"] = validator.minDate;
                validatorJson["max"] = validator.maxDate;
            } else if (validator.type == "time") {
                validatorJson["min"] = validator.minTime;
                validatorJson["max"] = validator.maxTime;
            }
            validatorJson["preventSqlInjection"] = validator.preventSqlInjection;
            validatorsJson.push_back(std::move(validatorJson));
        }
        fieldJson[(style == EndpointJsonStyle::HyphenCase) ? "validators" : "validators"] = std::move(validatorsJson);
        requestFields.push_back(std::move(fieldJson));
    }

    auto request_list = crow::json::wvalue::list();
    for (auto& field_json : requestFields) {
        request_list.push_back(std::move(field_json));
    }
    if (!request_list.empty()) {
        json["request"] = std::move(request_list);
    }

    // Always include auth section
    crow::json::wvalue authJson;
    authJson["enabled"] = config.auth.enabled;
    authJson["type"] = config.auth.type;
    {
        auto roles = crow::json::wvalue::list();
        for (const auto& role : config.auth.roles) {
            roles.push_back(role);
        }
        authJson["roles"] = std::move(roles);
    }
    // Marks auth copied from the top-level `auth:` block. A client that sends
    // this object back unchanged keeps the endpoint inheriting; without the
    // marker a GET-then-PUT round trip would turn inheritance into a
    // declaration (and `enabled: false` into a silent opt-out).
    authJson["inherited"] = config.auth.inherited;
    if (config.auth.from_aws_secretmanager) {
        crow::json::wvalue awsJson;
        awsJson[(style == EndpointJsonStyle::HyphenCase) ? "secret-name" : "secretName"] = config.auth.from_aws_secretmanager->secret_name;
        awsJson[(style == EndpointJsonStyle::HyphenCase) ? "region" : "region"] = config.auth.from_aws_secretmanager->region;
        if (config.auth.from_aws_secretmanager->refresh) {
            awsJson["refresh"] = *config.auth.from_aws_secretmanager->refresh;
        }
        authJson[(style == EndpointJsonStyle::HyphenCase) ? "from-aws-secretmanager" : "fromAwsSecretmanager"] = std::move(awsJson);
    }
    json["auth"] = std::move(authJson);

    // Always include cache section
    crow::json::wvalue cacheJson;
    cacheJson["enabled"] = config.cache.enabled;
    cacheJson[(style == EndpointJsonStyle::HyphenCase) ? "table" : "table"] = config.cache.table;
    cacheJson[(style == EndpointJsonStyle::HyphenCase) ? "schema" : "schema"] = config.cache.schema;
    if (config.cache.schedule) {
        cacheJson[(style == EndpointJsonStyle::HyphenCase) ? "schedule" : "schedule"] = config.cache.schedule.value();
    }
    if (!config.cache.primary_keys.empty()) {
        auto pk_list = crow::json::wvalue::list();
        for (const auto& pk : config.cache.primary_keys) {
            pk_list.push_back(pk);
        }
        cacheJson[(style == EndpointJsonStyle::HyphenCase) ? "primary-key" : "primaryKey"] = std::move(pk_list);
    }
    if (config.cache.cursor) {
        crow::json::wvalue cursorJson;
        cursorJson[(style == EndpointJsonStyle::HyphenCase) ? "column" : "column"] = config.cache.cursor->column;
        cursorJson[(style == EndpointJsonStyle::HyphenCase) ? "type" : "type"] = config.cache.cursor->type;
        cacheJson[(style == EndpointJsonStyle::HyphenCase) ? "cursor" : "cursor"] = std::move(cursorJson);
    }
    if (config.cache.rollback_window) {
        cacheJson[(style == EndpointJsonStyle::HyphenCase) ? "rollback-window" : "rollbackWindow"] = config.cache.rollback_window.value();
    }
    if (config.cache.retention.keep_last_snapshots || config.cache.retention.max_snapshot_age) {
        crow::json::wvalue retentionJson;
        if (config.cache.retention.keep_last_snapshots) {
            retentionJson[(style == EndpointJsonStyle::HyphenCase) ? "keep-last-snapshots" : "keepLastSnapshots"] = static_cast<int64_t>(config.cache.retention.keep_last_snapshots.value());
        }
        if (config.cache.retention.max_snapshot_age) {
            retentionJson[(style == EndpointJsonStyle::HyphenCase) ? "max-snapshot-age" : "maxSnapshotAge"] = config.cache.retention.max_snapshot_age.value();
        }
        cacheJson[(style == EndpointJsonStyle::HyphenCase) ? "retention" : "retention"] = std::move(retentionJson);
    }
    if (config.cache.delete_handling) {
        cacheJson[(style == EndpointJsonStyle::HyphenCase) ? "delete-handling" : "deleteHandling"] = config.cache.delete_handling.value();
    }
    if (config.cache.template_file) {
        cacheJson[(style == EndpointJsonStyle::HyphenCase) ? "template-file" : "templateFile"] = config.cache.template_file.value();
    }
    json[(style == EndpointJsonStyle::HyphenCase) ? "cache" : "cache"] = std::move(cacheJson);

    if (config.isMCPTool()) {
        crow::json::wvalue toolJson;
        toolJson[(style == EndpointJsonStyle::HyphenCase) ? "name" : "name"] = config.mcp_tool->name;
        toolJson[(style == EndpointJsonStyle::HyphenCase) ? "description" : "description"] = config.mcp_tool->description;
        json[(style == EndpointJsonStyle::HyphenCase) ? "mcp-tool" : "mcpTool"] = std::move(toolJson);
    }
    if (config.isMCPResource()) {
        crow::json::wvalue resourceJson;
        resourceJson[(style == EndpointJsonStyle::HyphenCase) ? "name" : "name"] = config.mcp_resource->name;
        resourceJson[(style == EndpointJsonStyle::HyphenCase) ? "description" : "description"] = config.mcp_resource->description;
        json[(style == EndpointJsonStyle::HyphenCase) ? "mcp-resource" : "mcpResource"] = std::move(resourceJson);
    }
    if (config.isMCPPrompt()) {
        crow::json::wvalue promptJson;
        promptJson[(style == EndpointJsonStyle::HyphenCase) ? "name" : "name"] = config.mcp_prompt->name;
        promptJson[(style == EndpointJsonStyle::HyphenCase) ? "description" : "description"] = config.mcp_prompt->description;
        promptJson[(style == EndpointJsonStyle::HyphenCase) ? "template" : "template"] = config.mcp_prompt->template_content;
        json[(style == EndpointJsonStyle::HyphenCase) ? "mcp-prompt" : "mcpPrompt"] = std::move(promptJson);
    }

    // Always include rate-limit section
    crow::json::wvalue rateJson;
    rateJson["enabled"] = config.rate_limit.enabled;
    rateJson[(style == EndpointJsonStyle::HyphenCase) ? "max" : "max"] = config.rate_limit.max;
    rateJson[(style == EndpointJsonStyle::HyphenCase) ? "interval" : "interval"] = config.rate_limit.interval;
    json[(style == EndpointJsonStyle::HyphenCase) ? "rate-limit" : "rateLimit"] = std::move(rateJson);

    // Always include heartbeat section
    crow::json::wvalue heartbeatJson;
    heartbeatJson["enabled"] = config.heartbeat.enabled;
    json["heartbeat"] = std::move(heartbeatJson);

    return json;
}

namespace {
std::string firstExistingKey(const crow::json::rvalue& json, std::initializer_list<std::string> keys) {
    for (const auto& key : keys) {
        if (json.has(key)) {
            return key;
        }
    }
    return {};
}

std::string requireStringField(const crow::json::rvalue& json, std::initializer_list<std::string> keys) {
    auto key = firstExistingKey(json, keys);
    if (key.empty()) {
        throw std::runtime_error("Missing required field in endpoint config");
    }
    return key;
}
}

namespace {

// Validators as GET returns them (and as the endpoint YAML spells them).
ValidatorConfig validatorFromJson(const crow::json::rvalue& v) {
    ValidatorConfig out;
    out.type = v.has("type") ? std::string(v["type"].s()) : std::string();
    auto str = [&](const char* key) { return v.has(key) ? std::string(v[key].s()) : std::string(); };
    if (out.type == "int" || out.type == "integer") {
        out.min = v.has("min") ? static_cast<int>(v["min"].i()) : std::numeric_limits<int>::min();
        out.max = v.has("max") ? static_cast<int>(v["max"].i()) : std::numeric_limits<int>::max();
    } else if (out.type == "number" || out.type == "float" || out.type == "double") {
        if (v.has("min")) {
            out.minNumber = v["min"].d();
        }
        if (v.has("max")) {
            out.maxNumber = v["max"].d();
        }
    } else if (out.type == "string") {
        out.regex = v.has("regex") ? str("regex") : str("pattern");
        out.min = v.has("min-length") ? static_cast<int>(v["min-length"].i())
                                      : (v.has("min") ? static_cast<int>(v["min"].i()) : 0);
        out.max = v.has("max-length") ? static_cast<int>(v["max-length"].i())
                                      : (v.has("max") ? static_cast<int>(v["max"].i()) : 0);
    } else if (out.type == "enum") {
        const char* key = v.has("allowedValues") ? "allowedValues"
                        : (v.has("allowed-values") ? "allowed-values"
                        : (v.has("values") ? "values" : nullptr));
        if (key) {
            for (const auto& item : v[key]) {
                out.allowedValues.push_back(item.s());
            }
        }
    } else if (out.type == "date") {
        out.minDate = str("min");
        out.maxDate = str("max");
    } else if (out.type == "time") {
        out.minTime = str("min");
        out.maxTime = str("max");
    }
    if (v.has("preventSqlInjection")) {
        out.preventSqlInjection = v["preventSqlInjection"].b();
    }
    return out;
}

}  // namespace

EndpointConfig ConfigManager::deserializeEndpointConfig(const crow::json::rvalue& json, bool merge_existing) const {
    EndpointConfig config;

    auto getBool = [&](std::initializer_list<std::string> keys, bool defaultValue) -> bool {
        auto key = firstExistingKey(json, keys);
        if (!key.empty()) {
            return json[key].b();
        }
        return defaultValue;
    };

    auto getList = [&](std::initializer_list<std::string> keys) -> std::vector<std::string> {
        std::vector<std::string> result;
        auto key = firstExistingKey(json, keys);
        if (!key.empty()) {
            for (const auto& item : json[key]) {
                result.push_back(item.s());
            }
        }
        return result;
    };

    auto urlKey = requireStringField(json, {"url-path", "urlPath", "url_path"});
    const std::string url_path = json[urlKey].s();
    auto methodKey = firstExistingKey(json, {"method", "Method"});
    const std::string raw_method = methodKey.empty() ? std::string("GET") : std::string(json[methodKey].s());
    // The same canonical form and the same five methods as the YAML loader.
    if (auto problem = HttpMethodProblem(raw_method, url_path); !problem.empty()) {
        throw std::runtime_error(problem);
    }
    if (auto problem = RouteTranslator::urlPathProblem(url_path); !problem.empty()) {
        throw std::runtime_error(problem);
    }
    std::string method = CanonicalHttpMethod(raw_method);

    // PUT semantics: start from the endpoint being replaced, so what the JSON cannot
    // carry (auth users and their passwords - never serialised -, per-field defaults,
    // anything the caller simply left out) is kept rather than silently dropped.
    std::optional<EndpointConfig> base;
    if (merge_existing) {
        if (const auto existing = getEndpointForPathAndMethod(url_path, method)) {
            base = *existing;
            config = *existing;
        }
    }

    config.urlPath = url_path;
    config.method = std::move(method);
    if (json.has("description") && json["description"].t() == crow::json::type::String) {
        config.description = json["description"].s();
    } else if (base) {
        config.description = base->description;
    }
    auto templateKey = requireStringField(json, {"template-source", "templateSource", "template_source"});
    config.templateSource = json[templateKey].s();
    if (!firstExistingKey(json, {"connection", "connections"}).empty()) {
        config.connection = getList({"connection", "connections"});
    }
    config.with_pagination = getBool({"with-pagination", "withPagination", "with_pagination"}, base ? base->with_pagination : true);
    config.total_count = getBool({"total-count", "totalCount", "total_count"}, base ? base->total_count : true);
    config.allow_shadowing = getBool({"allow-shadowing", "allowShadowing", "allow_shadowing"},
                                     base ? base->allow_shadowing : false);
    config.request_fields_validation = getBool({"request-fields-validation", "requestFieldsValidation"},
                                               base ? base->request_fields_validation : false);

    if (json.has("request")) {
        std::vector<RequestFieldConfig> fields;
        for (const auto& field : json["request"]) {
            RequestFieldConfig fieldConfig;
            auto fieldNameKey = requireStringField(field, {"field-name", "fieldName"});
            auto fieldInKey = requireStringField(field, {"field-in", "fieldIn"});
            fieldConfig.fieldName = field[fieldNameKey].s();
            fieldConfig.fieldIn = field[fieldInKey].s();

            // The same field as it was, so anything this JSON omits for it is kept.
            const RequestFieldConfig* previous = nullptr;
            if (base) {
                for (const auto& candidate : base->request_fields) {
                    if (candidate.fieldName == fieldConfig.fieldName && candidate.fieldIn == fieldConfig.fieldIn) {
                        previous = &candidate;
                        break;
                    }
                }
            }
            if (previous) {
                fieldConfig = *previous;
            }

            auto descKey = firstExistingKey(field, {"description"});
            if (!descKey.empty()) {
                fieldConfig.description = field[descKey].s();
            }
            auto requiredKey = firstExistingKey(field, {"required"});
            if (!requiredKey.empty()) {
                fieldConfig.required = field[requiredKey].b();
            }
            auto defaultKey = firstExistingKey(field, {"default", "defaultValue"});
            if (!defaultKey.empty()) {
                fieldConfig.defaultValue = field[defaultKey].s();
            }
            // Validators: what the caller sends REPLACES the field's list (an empty list
            // removes them on purpose); absent keeps the existing ones.
            if (field.has("validators")) {
                fieldConfig.validators.clear();
                for (const auto& v : field["validators"]) {
                    fieldConfig.validators.push_back(validatorFromJson(v));
                }
            }
            fields.push_back(std::move(fieldConfig));
        }
        config.request_fields = std::move(fields);
    }

    if (json.has("cache") || json.has("cache-config") || json.has("cacheConfig")) {
        auto key = firstExistingKey(json, {"cache", "cache-config", "cacheConfig"});
        const auto& cacheJson = json[key];
        // From the cache OBJECT: this read the endpoint's top level, where `enabled` does
        // not exist, so the default (true) re-enabled a cache that GET reported disabled.
        config.cache.enabled = cacheJson.has("enabled") ? cacheJson["enabled"].b() : true;

        auto tableKey = firstExistingKey(cacheJson, {"table"});
        if (!tableKey.empty()) {
            config.cache.table = cacheJson[tableKey].s();
        }
        auto schemaKey = firstExistingKey(cacheJson, {"schema"});
        if (!schemaKey.empty()) {
            config.cache.schema = cacheJson[schemaKey].s();
        }
        auto scheduleKey = firstExistingKey(cacheJson, {"schedule"});
        if (!scheduleKey.empty()) {
            config.cache.schedule = cacheJson[scheduleKey].s();
        }
        auto pkKey = firstExistingKey(cacheJson, {"primary-key", "primaryKey"});
        if (!pkKey.empty()) {
            std::vector<std::string> pks;
            for (const auto& item : cacheJson[pkKey]) {
                pks.push_back(item.s());
            }
            config.cache.primary_keys = std::move(pks);
        }
        auto cursorKey = firstExistingKey(cacheJson, {"cursor"});
        if (!cursorKey.empty()) {
            CacheConfig::CursorConfig cursor;
            const auto& cursorJson = cacheJson[cursorKey];
            cursor.column = cursorJson[requireStringField(cursorJson, {"column"})].s();
            cursor.type = cursorJson[requireStringField(cursorJson, {"type"})].s();
            config.cache.cursor = std::move(cursor);
        }
        auto rollbackKey = firstExistingKey(cacheJson, {"rollback-window", "rollbackWindow"});
        if (!rollbackKey.empty()) {
            config.cache.rollback_window = cacheJson[rollbackKey].s();
        }
        if (cacheJson.has("retention")) {
            const auto& retentionJson = cacheJson["retention"];
            auto keepKey = firstExistingKey(retentionJson, {"keep-last-snapshots", "keepLastSnapshots"});
            if (!keepKey.empty()) {
                config.cache.retention.keep_last_snapshots = static_cast<std::size_t>(retentionJson[keepKey].i());
            }
            auto ageKey = firstExistingKey(retentionJson, {"max-snapshot-age", "maxSnapshotAge"});
            if (!ageKey.empty()) {
                config.cache.retention.max_snapshot_age = retentionJson[ageKey].s();
            }
        }
        auto deleteKey = firstExistingKey(cacheJson, {"delete-handling", "deleteHandling"});
        if (!deleteKey.empty()) {
            config.cache.delete_handling = cacheJson[deleteKey].s();
        }
        auto templateFileKey = firstExistingKey(cacheJson, {"template-file", "templateFile"});
        if (!templateFileKey.empty()) {
            config.cache.template_file = cacheJson[templateFileKey].s();
        }
    }

    const bool auth_inherited_in_json =
        json.has("auth") && json["auth"].has("inherited") &&
        json["auth"]["inherited"].t() == crow::json::type::True;
    if (json.has("auth") && !auth_inherited_in_json) {
        const auto& authJson = json["auth"];
        // enabled/type/roles from the JSON; users and secrets (never serialised) stay.
        if (base && base->auth.inherited) {
            // Turning an inherited config into a declared one: start clean so
            // the global users/secrets are not frozen into this endpoint.
            config.auth = AuthConfig{};
        }
        config.auth.declared = true;
        config.auth.inherited = false;
        if (authJson.has("enabled")) {
            config.auth.enabled = authJson["enabled"].b();
        } else if (!base || !base->auth.declared) {
            // A block that configures authentication is on unless it says
            // `enabled: false` (DeclaresAuthentication, for YAML).
            config.auth.enabled = authJson.has("type") || authJson.has("roles");
        }
        if (authJson.has("type")) {
            config.auth.type = normalizeAuthType(authJson["type"].s());
        }
        PasswordVerificationCache::instance().clear();
        if (config.auth.enabled) {
            RequireKnownAuthType(config.auth.type, "Endpoint " + config.method + " " + config.urlPath);
        }
        if (authJson.has("roles")) {
            config.auth.roles.clear();
            for (const auto& role : authJson["roles"]) {
                config.auth.roles.push_back(role.s());
            }
        }
        auto awsKey = firstExistingKey(authJson, {"from-aws-secretmanager", "fromAwsSecretmanager"});
        if (!awsKey.empty()) {
            const auto& awsJson = authJson[awsKey];
            AuthFromSecretManagerConfig aws_cfg;
            if (auto snKey = firstExistingKey(awsJson, {"secret-name", "secretName"}); !snKey.empty()) {
                aws_cfg.secret_name = awsJson[snKey].s();
            }
            if (aws_cfg.secret_name.empty()) {
                throw std::invalid_argument("auth.from-aws-secretmanager.secret-name is required");
            }
            if (awsJson.has("region")) {
                aws_cfg.region = awsJson["region"].s();
            }
            if (awsJson.has("refresh")) {
                const std::string refresh_str = awsJson["refresh"].s();
                if (!TimeInterval::parseInterval(refresh_str)) {
                    throw std::invalid_argument(
                        "auth.from-aws-secretmanager.refresh: invalid duration '" + refresh_str + "'");
                }
                aws_cfg.refresh = refresh_str;
            }
            static const std::regex env_ref_only(
                R"(^[ \t]*\{\{[ \t]*env\.[A-Za-z_][A-Za-z0-9_]*[ \t]*\}\}[ \t]*$)");
            for (const auto& cred_keys : {
                     std::pair<const char*, const char*>{"secret-id", "secretId"},
                     std::pair<const char*, const char*>{"secret-key", "secretKey"},
                 }) {
                if (auto k = firstExistingKey(awsJson, {cred_keys.first, cred_keys.second}); !k.empty()) {
                    const std::string val = awsJson[k].s();
                    if (!val.empty() && !std::regex_match(val, env_ref_only)) {
                        throw std::invalid_argument(
                            "Refusing plaintext credentials in auth.from-aws-secretmanager over the API; "
                            "use IAM roles or '{{env.VAR_NAME}}' references.");
                    }
                    if (cred_keys.first == std::string("secret-id")) {
                        aws_cfg.secret_id = val;
                    } else {
                        aws_cfg.secret_key = val;
                    }
                }
            }
            config.auth.from_aws_secretmanager = std::move(aws_cfg);
        }
        // Same rule as YAML (inheritGlobalCredentials): a block without a type
        // takes the top-level credentials. A GET-then-PUT of such an endpoint
        // sends the inherited type back; that keeps inheriting too.
        const bool resends_inherited_type = base && base->auth.credentials_inherited &&
                                            config.auth.type == base->auth.type;
        config.auth.credentials_inherited = false;
        const bool has_own_aws = config.auth.from_aws_secretmanager.has_value();
        if (config.auth.enabled && !has_own_aws && (config.auth.type.empty() || resends_inherited_type)) {
            inheritGlobalCredentials(config.auth, /*declares_credentials=*/false,
                                     authJson.has("roles") || resends_inherited_type,
                                     "Endpoint " + config.method + " " + config.urlPath);
        }
    } else if (!base || auth_inherited_in_json || base->auth.inherited) {
        // No auth of its own: inherit the global block (re-applied so a PUT
        // picks up the current global config rather than a stale copy).
        config.auth = AuthConfig{};
        applyGlobalAuthDefault(config);
    }

    auto rateKey = firstExistingKey(json, {"rate-limit", "rateLimit"});
    if (!rateKey.empty()) {
        const auto& rateJson = json[rateKey];
        config.rate_limit.declared = true;
        if (rateJson.has("enabled")) {
            config.rate_limit.enabled = rateJson["enabled"].b();
        }
        if (rateJson.has("max")) {
            config.rate_limit.max = static_cast<int>(rateJson["max"].i());
        }
        if (rateJson.has("interval")) {
            config.rate_limit.interval = static_cast<int>(rateJson["interval"].i());
        }
        if (rateJson.has("key")) {
            config.rate_limit.key_strategy = rateJson["key"].s();
        }
    }
    if (json.has("heartbeat") && json["heartbeat"].has("enabled")) {
        config.heartbeat.enabled = json["heartbeat"]["enabled"].b();
    }

    return config;
}

// MCP configuration methods

// Other methods
void ConfigManager::refreshConfig() {
    throw std::runtime_error("Not implemented");
}

std::string ConfigManager::RouteShape(const std::string& url_path) {
    // The regex RouteTranslator compiles, with parameter names discarded: two
    // url-paths with the same shape match the same requests.
    std::vector<std::string> ignored_names;
    return RouteTranslator::translateRoutePath(url_path, ignored_names);
}

namespace {

// An endpoint's effective auth (inheritance already applied), reduced to what
// decides who gets in: enabled, scheme, roles AND the identity source the
// credentials are checked against. Two basic blocks with different users, or
// bearer blocks with different secrets, admit different people even when
// scheme and roles match - comparing only those let a literal route with its
// own `guest` user serve the protected endpoint's URL to guest. Secret values
// (passwords, jwt-secret, client-secret) are held only as SHA-256 digests and
// are never part of a message.
// One `auth.users[]` entry. `stored` is the password as configured (plaintext,
// MD5 or PBKDF2 hash); it is only ever compared, never part of a message.
struct UserSig {
    std::string name;
    std::string roles;
    std::string stored;

    bool operator<(const UserSig& o) const {
        return std::tie(name, roles, stored) < std::tie(o.name, o.roles, o.stored);
    }
};

// Whether two stored passwords admit the same secret. Equal strings do. A
// salted hash cannot be compared with another salted hash (PBKDF2 is one-way:
// two salts of one password look like two passwords), but a PLAINTEXT entry
// can be verified against the other's hash or digest - the migration case,
// `password: s3cret` on one endpoint and its hash on the other. Anything that
// cannot be proven the same counts as different (fail closed).
bool StoredPasswordsEquivalent(const std::string& a, const std::string& b) {
    if (a == b) {
        return true;
    }
    const auto is_plain = [](const std::string& v) {
        return !v.empty() && PasswordHasher::classifyFormat(v) == PasswordFormat::PlaintextDeprecated;
    };
    if (is_plain(a)) {
        return PasswordHasher{}.verify(a, b);
    }
    if (is_plain(b)) {
        return PasswordHasher{}.verify(b, a);
    }
    return false;
}

bool UsersEquivalent(const std::vector<UserSig>& a, const std::vector<UserSig>& b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i].name != b[i].name || a[i].roles != b[i].roles ||
            !StoredPasswordsEquivalent(a[i].stored, b[i].stored)) {
            return false;
        }
    }
    return true;
}

struct AuthSignature {
    bool enabled = false;
    std::string type;
    std::vector<std::string> roles;   // sorted
    std::vector<UserSig> users;       // sorted; compared by UsersEquivalent
    std::string jwt_secret_digest;
    std::string jwt_issuer;
    std::vector<std::string> allowed_audiences;  // sorted
    bool require_exp = false;
    std::string oidc;                 // issuer/audience/client fields, joined
    std::string aws_secret;           // from-aws-secretmanager source, joined

    bool operator==(const AuthSignature& other) const { return differences(other).empty(); }

    // The names of the parts that differ ("type", "users", "jwt-secret", ...),
    // never their values.
    std::vector<std::string> differences(const AuthSignature& other) const {
        std::vector<std::string> out;
        if (enabled != other.enabled) {
            out.emplace_back("enabled");
            return out;
        }
        if (!enabled) {
            return out;
        }
        const auto check = [&](bool same, const char* name) {
            if (!same) {
                out.emplace_back(name);
            }
        };
        check(type == other.type, "type");
        check(roles == other.roles, "roles");
        check(UsersEquivalent(users, other.users), "users");
        check(jwt_secret_digest == other.jwt_secret_digest, "jwt-secret");
        check(jwt_issuer == other.jwt_issuer, "jwt-issuer");
        check(allowed_audiences == other.allowed_audiences, "allowed-audiences");
        check(require_exp == other.require_exp, "require-exp");
        check(oidc == other.oidc, "oidc");
        check(aws_secret == other.aws_secret, "from-aws-secretmanager");
        return out;
    }
};

std::string digestOf(const std::string& secret) {
    if (secret.empty()) {
        return "";
    }
    std::array<unsigned char, SHA256_DIGEST_LENGTH> digest{};
    ::SHA256(reinterpret_cast<const unsigned char*>(secret.data()), secret.size(), digest.data());
    return std::string(reinterpret_cast<const char*>(digest.data()), digest.size());
}

std::vector<std::string> sortedUnique(std::vector<std::string> values) {
    std::sort(values.begin(), values.end());
    values.erase(std::unique(values.begin(), values.end()), values.end());
    return values;
}

std::string joined(const std::vector<std::string>& parts) {
    std::string out;
    for (const auto& part : parts) {
        out += part;
        out += '\x1f';
    }
    return out;
}

AuthSignature authSignature(const EndpointConfig& ep) {
    AuthSignature sig;
    sig.enabled = ep.auth.enabled;
    if (!sig.enabled) {
        return sig;
    }
    const auto& auth = ep.auth;
    sig.type = auth.type == "jwt" ? std::string("bearer") : auth.type;
    sig.roles = sortedUnique(auth.roles);
    for (const auto& user : auth.users) {
        sig.users.push_back({user.username, joined(sortedUnique(user.roles)), user.password});
    }
    std::sort(sig.users.begin(), sig.users.end());
    sig.jwt_secret_digest = digestOf(auth.jwt_secret);
    sig.jwt_issuer = auth.jwt_issuer;
    sig.allowed_audiences = sortedUnique(auth.allowed_audiences);
    sig.require_exp = auth.require_exp;
    if (auth.oidc) {
        // The provider as requests will see it: the preset applied, as
        // AuthMiddleware does per request, so `provider-type: keycloak` with a
        // domain and realm is the same provider as the spelled-out issuer-url
        // with the claim settings the preset fills in. provider-type, tenant-id,
        // realm and domain only feed that preset and are not compared on their
        // own. email-claim, jwks-cache-hours, enable-client-credentials and
        // enable-refresh-tokens do not decide who is admitted (a display claim,
        // a key-cache lifetime and two token-endpoint flows), so they are not
        // part of the identity either.
        OIDCConfig o = *auth.oidc;
        OIDCProviderPresets::applyPreset(o);
        sig.oidc = joined({o.issuer_url, o.client_id, digestOf(o.client_secret),
                           joined(sortedUnique(o.allowed_audiences)), o.username_claim,
                           o.roles_claim, o.groups_claim, o.role_claim_path,
                           // token-validation settings decide who gets in as much as the issuer does
                           o.verify_expiration ? "exp" : "no-exp", std::to_string(o.clock_skew_seconds),
                           joined(sortedUnique(o.scopes))});
    }
    if (auth.from_aws_secretmanager) {
        const auto& s = *auth.from_aws_secretmanager;
        sig.aws_secret = joined({s.secret_name, s.region, s.secret_id, digestOf(s.secret_key), digestOf(s.init),
                                  s.init_declared ? "init" : ""});
    }
    return sig;
}

std::string describeAuth(const AuthSignature& sig) {
    if (!sig.enabled) {
        return "open";
    }
    std::string out = sig.type.empty() ? std::string("auth") : sig.type;
    if (!sig.roles.empty()) {
        out += ", roles [";
        for (std::size_t i = 0; i < sig.roles.size(); ++i) {
            out += (i == 0 ? "" : ", ") + sig.roles[i];
        }
        out += "]";
    }
    return out;
}

// A request path both routes match, for the messages: the winner's literals
// filled into the loser's parameters (`/customers/7`, `/a/{x}/b`).
std::string sampleOverlapPath(const std::string& winner, const std::string& loser) {
    std::vector<std::string> w;
    std::vector<std::string> l;
    for (const auto* route : {&winner, &loser}) {
        auto& out = route == &winner ? w : l;
        std::size_t start = 1;
        while (true) {
            const auto end = route->find('/', start);
            out.push_back(route->substr(start, end == std::string::npos ? std::string::npos : end - start));
            if (end == std::string::npos) {
                break;
            }
            start = end + 1;
        }
    }
    std::string path;
    for (std::size_t i = 0; i < w.size() && i < l.size(); ++i) {
        const bool w_param = w[i].size() > 1 && w[i].front() == ':';
        const bool l_param = l[i].size() > 1 && l[i].front() == ':';
        const std::string& literal = !w_param ? w[i] : (!l_param ? l[i] : w[i]);
        path += "/" + (w_param && l_param ? "{" + w[i].substr(1) + "}" : literal);
    }
    return path;
}

struct RouteOverlap {
    const EndpointConfig* winner;
    const EndpointConfig* loser;
    AuthSignature winner_auth;
    AuthSignature loser_auth;
};

std::optional<RouteOverlap> overlapOf(const EndpointConfig& candidate, const EndpointConfig& ep) {
    if (candidate.urlPath.empty() || ep.urlPath.empty() ||
        ConfigManager::CanonicalHttpMethod(candidate.method) != ConfigManager::CanonicalHttpMethod(ep.method) ||
        !RouteTranslator::routesOverlap(candidate.urlPath, ep.urlPath)) {
        return std::nullopt;
    }
    const int order = RouteTranslator::compareSpecificity(candidate.urlPath, ep.urlPath);
    if (order == 0) {
        return std::nullopt;   // the same shape: a duplicate, reported as such
    }
    RouteOverlap overlap;
    overlap.winner = order < 0 ? &candidate : &ep;
    overlap.loser = order < 0 ? &ep : &candidate;
    overlap.winner_auth = authSignature(*overlap.winner);
    overlap.loser_auth = authSignature(*overlap.loser);
    return overlap;
}

// Another request path the LESS specific route answers although it names the
// same record as the winner's literal (`/customers/07` for `/customers/7`), or
// "" when no obvious one exists. Path parameters are matched as strings and
// the SQL usually casts or compares loosely, so a literal route protects one
// path string, not one record.
std::string otherSpelling(const std::string& winner, const std::string& loser) {
    const std::string sample = sampleOverlapPath(winner, loser);
    std::vector<std::string> w;
    std::vector<std::string> l;
    std::vector<std::string> out;
    for (const auto& [route, parts] : {std::pair<const std::string*, std::vector<std::string>*>{&winner, &w},
                                       {&loser, &l}, {&sample, &out}}) {
        std::size_t start = 1;
        while (true) {
            const auto end = route->find('/', start);
            parts->push_back(route->substr(start, end == std::string::npos ? std::string::npos : end - start));
            if (end == std::string::npos) {
                break;
            }
            start = end + 1;
        }
    }
    for (std::size_t i = 0; i < w.size() && i < l.size() && i < out.size(); ++i) {
        const bool w_literal = w[i].empty() || w[i].front() != ':';
        const bool l_param = l[i].size() > 1 && l[i].front() == ':';
        if (!w_literal || !l_param || w[i].empty()) {
            continue;
        }
        const std::string& lit = w[i];
        if (std::all_of(lit.begin(), lit.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
            out[i] = "0" + lit;
        } else {
            auto alt = lit;
            const auto letter = std::find_if(alt.begin(), alt.end(), [](unsigned char c) { return std::isalpha(c); });
            if (letter == alt.end()) {
                continue;
            }
            *letter = std::isupper(static_cast<unsigned char>(*letter)) ? std::tolower(*letter) : std::toupper(*letter);
            out[i] = alt;
        }
        std::string path;
        for (const auto& part : out) {
            path += "/" + part;
        }
        return path;
    }
    return "";
}

std::string describeOverlap(const RouteOverlap& o) {
    const std::string method = ConfigManager::CanonicalHttpMethod(o.winner->method);
    std::string text = method + " " + o.winner->urlPath + " (" + describeAuth(o.winner_auth) +
                       ") takes precedence over " + method + " " + o.loser->urlPath + " (" +
                       describeAuth(o.loser_auth) + ") for " + sampleOverlapPath(o.winner->urlPath, o.loser->urlPath);
    const auto differs = o.winner_auth.differences(o.loser_auth);
    if (differs.empty()) {
        return text;
    }
    text += " (auth differs in:";
    for (std::size_t i = 0; i < differs.size(); ++i) {
        text += (i == 0 ? " " : ", ") + differs[i];
    }
    text += "); " + o.loser->urlPath + " still serves every other URL its pattern matches, including other " +
            "spellings of the same value";
    const auto other = otherSpelling(o.winner->urlPath, o.loser->urlPath);
    if (!other.empty()) {
        text += " such as " + other;
    }
    text += " - a literal route protects that exact path string, not a record";
    return text;
}

bool skippedFor(const EndpointConfig& ep, const EndpointConfig& candidate, const EndpointConfig* replacing);

// Whether another endpoint already answers every URL the winner shares with the
// loser, with the winner's own auth: then the winner changes nothing for the
// loser's callers. Three levels: protected `/a/:x/:y`, open `/a/b/:y`
// (allow-shadowing) and open `/a/b/c` - `/a/b/c` is judged against `/a/b/:y`,
// which answers it today, not against `/a/:x/:y`. The middle route must cover
// the winner, beat the loser, lose to the winner and carry the same auth.
// Only endpoints already known are considered, so the middle route has to be
// loaded (or created) before the literal.
bool answeredByEquivalentRoute(const RouteOverlap& o, const EndpointConfig& candidate,
                               const EndpointConfig* replacing,
                               std::span<const EndpointConfig> known) {
    const std::string method = ConfigManager::CanonicalHttpMethod(o.winner->method);
    const auto fits = [&](const EndpointConfig& mid) {
        if (&mid == o.winner || &mid == o.loser || mid.urlPath.empty() ||
            ConfigManager::CanonicalHttpMethod(mid.method) != method ||
            !RouteTranslator::routeCovers(mid.urlPath, o.winner->urlPath) ||
            RouteTranslator::compareSpecificity(o.winner->urlPath, mid.urlPath) >= 0 ||
            !RouteTranslator::routesOverlap(mid.urlPath, o.loser->urlPath) ||
            RouteTranslator::compareSpecificity(mid.urlPath, o.loser->urlPath) >= 0) {
            return false;
        }
        return authSignature(mid) == o.winner_auth;
    };
    if (fits(candidate)) {
        return true;
    }
    for (const auto& mid : known) {
        if (!skippedFor(mid, candidate, replacing) && fits(mid)) {
            return true;
        }
    }
    return false;
}

bool skippedFor(const EndpointConfig& ep, const EndpointConfig& candidate, const EndpointConfig* replacing) {
    if (!candidate.config_file_path.empty() && ep.config_file_path == candidate.config_file_path) {
        return true;   // the same file, e.g. a reload of it
    }
    // The endpoint an update replaces is not a conflict with its new version.
    return replacing != nullptr && ConfigManager::EndpointKey(ep) == ConfigManager::EndpointKey(*replacing) &&
           ep.config_file_path == replacing->config_file_path;
}

}  // namespace

std::string ConfigManager::DuplicateEndpointProblem(const EndpointConfig& candidate,
                                                    const EndpointConfig* replacing) const {
    // The live table, not this thread's pin: the write this check guards lands there.
    const auto snapshot = liveEndpointsSnapshot();
    return DuplicateEndpointProblemIn(*snapshot, candidate, replacing);
}

std::string ConfigManager::DuplicateEndpointProblemIn(std::span<const EndpointConfig> table,
                                                      const EndpointConfig& candidate,
                                                      const EndpointConfig* replacing) {
    const auto where = [](const EndpointConfig& ep) {
        return ep.config_file_path.empty() ? std::string("(in memory)") : ep.config_file_path;
    };
    // An MCP name is the tool/resource/prompt's whole identity to a client:
    // two `northwind_order` tools loaded silently and tools/call ran whichever
    // came first. Checked per kind - a tool and a resource may share a name.
    const auto same_name = [](const auto& a, const auto& b) {
        return a.has_value() && b.has_value() && !a->name.empty() && a->name == b->name;
    };
    const std::string candidate_method = CanonicalHttpMethod(candidate.method);
    for (const auto& ep : table) {
        if (skippedFor(ep, candidate, replacing)) {
            continue;
        }
        // Compared as the ROUTE the router compiles, not as text: `/customers/:id`
        // and `/customers/:cid` match exactly the same requests. Compared as
        // strings both loaded, and after a restart load order decided which one
        // served - an endpoint with `auth: {enabled: false}` could shadow the
        // authenticated one and answer without credentials. Methods are
        // compared canonically for the same reason: `get` is routed as GET.
        if (!candidate.urlPath.empty() && !ep.urlPath.empty() && CanonicalHttpMethod(ep.method) == candidate_method &&
            RouteShape(ep.urlPath) == RouteShape(candidate.urlPath)) {
            const std::string same_path = ep.urlPath == candidate.urlPath
                ? candidate.urlPath
                : candidate.urlPath + " (same route as " + ep.urlPath + ")";
            return "Duplicate endpoint " + candidate_method + " " + same_path + ": declared in " +
                   where(ep) + " and " + where(candidate);
        }
        // Overlapping routes (`/customers/7` and `/customers/:id`): the more
        // specific one answers the URLs both match, the other one every other
        // URL its pattern matches. Refused in EITHER direction when their auth
        // differs at all, unless the winner opts in: an open literal serves a
        // protected record, and a protected literal (`/customers/7` over an open
        // `/customers/:id`) protects only that string - `/customers/07` and
        // `/customers/+7` still reach the open endpoint and name the same row.
        if (const auto overlap = overlapOf(candidate, ep)) {
            if (!(overlap->winner_auth == overlap->loser_auth) && !overlap->winner->allow_shadowing &&
                !answeredByEquivalentRoute(*overlap, candidate, replacing, table)) {
                return "Overlapping routes with different auth: " + describeOverlap(*overlap) + " (declared in " +
                       where(*overlap->winner) + " and " + where(*overlap->loser) +
                       "). Give both the same auth, make the routes disjoint, filter rows by auth.* inside " +
                       overlap->loser->urlPath + ", or set `allow-shadowing: true` on " + overlap->winner->urlPath +
                       " if this split is intended";
            }
        }
        const char* kind = nullptr;
        std::string name;
        if (same_name(ep.mcp_tool, candidate.mcp_tool)) {
            kind = "tool";
            name = candidate.mcp_tool->name;
        } else if (same_name(ep.mcp_resource, candidate.mcp_resource)) {
            kind = "resource";
            name = candidate.mcp_resource->name;
        } else if (same_name(ep.mcp_prompt, candidate.mcp_prompt)) {
            kind = "prompt";
            name = candidate.mcp_prompt->name;
        }
        if (kind != nullptr) {
            return std::string("Duplicate MCP ") + kind + " name '" + name + "': declared in " +
                   where(ep) + " and " + where(candidate);
        }
    }
    return "";
}

void ConfigManager::LogRouteOverlaps(const EndpointConfig& candidate, const EndpointConfig* replacing) const {
    const auto snapshot = liveEndpointsSnapshot();
    LogRouteOverlapsIn(*snapshot, candidate, replacing);
}

void ConfigManager::LogRouteOverlapsIn(std::span<const EndpointConfig> known, const EndpointConfig& candidate,
                                       const EndpointConfig* replacing) {
    for (const auto& ep : known) {
        if (skippedFor(ep, candidate, replacing)) {
            continue;
        }
        const auto overlap = overlapOf(candidate, ep);
        if (!overlap) {
            continue;
        }
        if (overlap->winner_auth == overlap->loser_auth) {
            CROW_LOG_INFO << "Overlapping routes (same auth): " << describeOverlap(*overlap);
        } else if (!overlap->winner->allow_shadowing &&
                   answeredByEquivalentRoute(*overlap, candidate, replacing, known)) {
            CROW_LOG_INFO << "Overlapping routes (the winner's auth is already what a more general route "
                          << "answers with): " << describeOverlap(*overlap);
        } else {
            CROW_LOG_WARNING << "Overlapping routes with different auth: " << describeOverlap(*overlap)
                             << (overlap->winner->allow_shadowing ? " (allow-shadowing: true)" : "");
        }
    }
}

void ConfigManager::addEndpoint(const EndpointConfig& endpoint) {
    mutateEndpointsVoid([&](std::vector<EndpointConfig>& eps) { eps.push_back(endpoint); });
    // Also add to repository for unified access
    if (endpoint_repository) {
        endpoint_repository->addEndpoint(endpoint);
    }
}

bool ConfigManager::removeEndpointByPath(const std::string& path) {
    // Two bugs lived here.
    //
    // 1. `before` and `after` were read from endpoints_snapshot WITHOUT the
    //    mutex the writer takes, so a concurrent addEndpoint could make this
    //    report a removal that never happened (and TSan would flag the race).
    // 2. The repository cleanup below called getEndpointForPath(path) AFTER the
    //    erase, so the lookup always returned null and the branch never ran -
    //    leaving endpoint_repository permanently stale for every removal.
    //
    // Both are fixed by deciding inside the mutation, under the lock, and
    // carrying the removed endpoints out by value.
    const auto removed = mutateEndpoints(
        [&](std::vector<EndpointConfig>& eps) -> std::vector<EndpointConfig> {
            std::vector<EndpointConfig> taken;
            auto it = std::stable_partition(eps.begin(), eps.end(),
                                            [&](const EndpointConfig& endpoint) {
                                                return !endpoint.matchesPath(path);
                                            });
            taken.assign(std::make_move_iterator(it), std::make_move_iterator(eps.end()));
            eps.erase(it, eps.end());
            return taken;
        });

    // Repository updates happen outside the endpoints lock: EndpointRepository
    // takes its own shared_mutex, and holding two locks in an unspecified order
    // invites a deadlock.
    if (endpoint_repository) {
        for (const auto& endpoint : removed) {
            if (endpoint.isRESTEndpoint()) {
                endpoint_repository->removeRestEndpoint(endpoint.urlPath, endpoint.method);
            } else if (endpoint.isMCPTool()) {
                endpoint_repository->removeMCPEndpoint(endpoint.mcp_tool->name);
            } else if (endpoint.isMCPResource()) {
                endpoint_repository->removeMCPEndpoint(endpoint.mcp_resource->name);
            } else if (endpoint.isMCPPrompt()) {
                endpoint_repository->removeMCPEndpoint(endpoint.mcp_prompt->name);
            }
        }
    }

    return !removed.empty();
}

bool ConfigManager::replaceEndpoint(const EndpointConfig& endpoint) {
    // The repository update is deliberately kept OUT of the copy-modify-swap
    // lambda: that lambda may be retried or run under the endpoints mutex, and
    // EndpointRepository takes its own shared_mutex. Decide inside, act outside.
    const bool replaced = mutateEndpoints([&](std::vector<EndpointConfig>& eps) -> bool {
        for (auto& candidate : eps) {
            // The method too: isSameEndpoint compares the url-path only, so a
            // PUT to POST /orders replaced GET /orders when it came first.
            if (endpoint.isSameEndpoint(candidate) &&
                (!endpoint.isRESTEndpoint() || EndpointKey(endpoint) == EndpointKey(candidate))) {
                candidate = endpoint;
                return true;
            }
        }
        return false;
    });

    if (replaced && endpoint_repository) {
        if (endpoint.isRESTEndpoint()) {
            endpoint_repository->removeRestEndpoint(endpoint.urlPath, endpoint.method);
            endpoint_repository->addEndpoint(endpoint);
        } else if (endpoint.isMCPTool()) {
            endpoint_repository->removeMCPEndpoint(endpoint.mcp_tool->name);
            endpoint_repository->addEndpoint(endpoint);
        } else if (endpoint.isMCPResource()) {
            endpoint_repository->removeMCPEndpoint(endpoint.mcp_resource->name);
            endpoint_repository->addEndpoint(endpoint);
        } else if (endpoint.isMCPPrompt()) {
            endpoint_repository->removeMCPEndpoint(endpoint.mcp_prompt->name);
            endpoint_repository->addEndpoint(endpoint);
        }
    }

    return replaced;
}


ConfigManager::EndpointRef ConfigManager::getEndpointForPath(const std::string& path) const {
    auto snapshot = endpointsSnapshot();
    return EndpointRef(snapshot, findEndpoint(*snapshot, path));
}

ConfigManager::EndpointRef ConfigManager::getEndpointForPathAndMethod(const std::string& path, const std::string& httpMethod) const {
    auto snapshot = endpointsSnapshot();
    return EndpointRef(snapshot, findEndpoint(*snapshot, path, httpMethod));
}

ConfigManager::EndpointRef ConfigManager::getEndpointForRequest(const std::string& path,
                                                               const std::string& httpMethod) const {
    RequestContext* rc = RequestContextScope::current();
    // Only for the request's own path and method: a caller asking about some
    // other route gets a plain lookup and leaves the recorded answer alone.
    const bool this_request = rc != nullptr && rc->raw_path == path && httpMethod == rc->http_method;
    if (this_request && rc->endpoint_resolved && rc->resolved_by == this) {
        return EndpointRef(rc->resolved_snapshot, rc->resolved_endpoint);
    }
    auto snapshot = endpointsSnapshot();
    const EndpointConfig* endpoint = findEndpoint(*snapshot, path, httpMethod);
    if (this_request) {
        rc->endpoint_resolved = true;
        rc->resolved_by = this;
        rc->resolved_snapshot = snapshot;
        rc->resolved_endpoint = endpoint;
    }
    return EndpointRef(std::move(snapshot), endpoint);
}

// YAML Serialization
std::string ConfigManager::serializeEndpointConfigToYaml(const EndpointConfig& config) const {
    YAML::Emitter out;
    out << YAML::BeginMap;
    
    // REST endpoint fields
    if (config.isRESTEndpoint()) {
        out << YAML::Key << "url-path" << YAML::Value << config.urlPath;
        out << YAML::Key << "method" << YAML::Value << CanonicalHttpMethod(config.method);
        if (config.allow_shadowing) {
            out << YAML::Key << "allow-shadowing" << YAML::Value << true;
        }
        if (!config.total_count) {
            out << YAML::Key << "total-count" << YAML::Value << false;
        }
    }
    
    // MCP Tool fields
    if (config.isMCPTool()) {
        out << YAML::Key << "mcp-tool" << YAML::Value << YAML::BeginMap;
        out << YAML::Key << "name" << YAML::Value << config.mcp_tool->name;
        if (!config.mcp_tool->description.empty()) {
            out << YAML::Key << "description" << YAML::Value << config.mcp_tool->description;
        }
        if (!config.mcp_tool->result_mime_type.empty()) {
            out << YAML::Key << "result-mime-type" << YAML::Value << config.mcp_tool->result_mime_type;
        }
        if (!config.mcp_tool->ui_resource.empty()) {
            out << YAML::Key << "ui-resource" << YAML::Value << config.mcp_tool->ui_resource;
        }
        out << YAML::EndMap;
    }
    
    // MCP Resource fields
    if (config.isMCPResource()) {
        out << YAML::Key << "mcp-resource" << YAML::Value << YAML::BeginMap;
        out << YAML::Key << "name" << YAML::Value << config.mcp_resource->name;
        if (!config.mcp_resource->description.empty()) {
            out << YAML::Key << "description" << YAML::Value << config.mcp_resource->description;
        }
        if (!config.mcp_resource->mime_type.empty()) {
            out << YAML::Key << "mime-type" << YAML::Value << config.mcp_resource->mime_type;
        }
        out << YAML::EndMap;
    }
    
    // MCP Prompt fields
    if (config.isMCPPrompt()) {
        out << YAML::Key << "mcp-prompt" << YAML::Value << YAML::BeginMap;
        out << YAML::Key << "name" << YAML::Value << config.mcp_prompt->name;
        if (!config.mcp_prompt->description.empty()) {
            out << YAML::Key << "description" << YAML::Value << config.mcp_prompt->description;
        }
        out << YAML::EndMap;
    }
    
    // Common fields
    out << YAML::Key << "template-source" << YAML::Value << config.templateSource;
    
    if (!config.connection.empty()) {
        out << YAML::Key << "connection" << YAML::Value << YAML::BeginSeq;
        for (const auto& conn : config.connection) {
            out << conn;
        }
        out << YAML::EndSeq;
    }
    
    // Request fields
    if (!config.request_fields.empty()) {
        out << YAML::Key << "request" << YAML::Value << YAML::BeginSeq;
        for (const auto& field : config.request_fields) {
            out << YAML::BeginMap;
            out << YAML::Key << "field-name" << YAML::Value << field.fieldName;
            out << YAML::Key << "field-in" << YAML::Value << field.fieldIn;
            if (!field.description.empty()) {
                out << YAML::Key << "description" << YAML::Value << field.description;
            }
            out << YAML::Key << "required" << YAML::Value << field.required;
            out << YAML::EndMap;
        }
        out << YAML::EndSeq;
    }
    
    // Auth configuration
    // Inherited auth is NOT written: the file keeps inheriting the global
    // block. A declared `enabled: false` IS written - it is an explicit opt-out
    // from the global block, and dropping it would re-protect the endpoint on
    // the next load (or protect it with something other than intended).
    if (!config.auth.inherited && (config.auth.enabled || config.auth.declared)) {
        out << YAML::Key << "auth" << YAML::Value << YAML::BeginMap;
        out << YAML::Key << "enabled" << YAML::Value << config.auth.enabled;
        if (config.auth.enabled) {
            // An inherited type is not written, so the file keeps inheriting
            // the top-level block (and does not freeze one copy of it).
            if (!config.auth.credentials_inherited) {
                out << YAML::Key << "type" << YAML::Value << config.auth.type;
            }
            if (!config.auth.roles.empty()) {
                out << YAML::Key << "roles" << YAML::Value << YAML::Flow << config.auth.roles;
            }
            if (!config.auth.credentials_inherited && config.auth.from_aws_secretmanager) {
                const auto& aws = *config.auth.from_aws_secretmanager;
                out << YAML::Key << "from-aws-secretmanager" << YAML::Value << YAML::BeginMap;
                out << YAML::Key << "secret-name" << YAML::Value << aws.secret_name;
                if (!aws.region.empty()) {
                    out << YAML::Key << "region" << YAML::Value << aws.region;
                }
                if (aws.refresh) {
                    out << YAML::Key << "refresh" << YAML::Value << *aws.refresh;
                }
                // Never write resolved plaintext credentials to disk; only {{env.*}} refs pass.
                static const std::regex env_ref_only(
                    R"(^[ \t]*\{\{[ \t]*env\.[A-Za-z_][A-Za-z0-9_]*[ \t]*\}\}[ \t]*$)");
                if (!aws.secret_id.empty() && std::regex_match(aws.secret_id, env_ref_only)) {
                    out << YAML::Key << "secret-id" << YAML::Value << aws.secret_id;
                }
                if (!aws.secret_key.empty() && std::regex_match(aws.secret_key, env_ref_only)) {
                    out << YAML::Key << "secret-key" << YAML::Value << aws.secret_key;
                }
                out << YAML::EndMap;
            }
        }
        out << YAML::EndMap;
    }
    
    // Cache configuration
    if (config.cache.enabled) {
        out << YAML::Key << "cache" << YAML::Value << YAML::BeginMap;
        out << YAML::Key << "enabled" << YAML::Value << true;
        out << YAML::Key << "table" << YAML::Value << config.cache.table;
        out << YAML::Key << "schema" << YAML::Value << config.cache.schema;
        if (config.cache.template_file) {
            out << YAML::Key << "template-file" << YAML::Value << config.cache.template_file.value();
        }
        out << YAML::EndMap;
    }
    
    out << YAML::EndMap;
    return out.c_str();
}

// YAML Deserialization
EndpointConfig ConfigManager::deserializeEndpointConfigFromYaml(const std::string& yaml_content) const {
    YAML::Node node = YAML::Load(yaml_content);
    
    EndpointConfig config;
    
    // Parse using existing loadEndpointConfig logic
    // Reuse the parsing code from loadEndpointConfig
    bool is_rest_endpoint = node["url-path"].IsDefined();
    bool is_mcp_tool = node["mcp-tool"].IsDefined();
    bool is_mcp_resource = node["mcp-resource"].IsDefined();
    bool is_mcp_prompt = node["mcp-prompt"].IsDefined();
    
    if (!is_rest_endpoint && !is_mcp_tool && !is_mcp_resource && !is_mcp_prompt) {
        throw std::runtime_error("Invalid endpoint configuration: must define url-path, mcp-tool, mcp-resource, or mcp-prompt");
    }
    
    // Parse REST endpoint
    if (is_rest_endpoint) {
        config.urlPath = node["url-path"].as<std::string>();
        const std::string raw_method =
            (node["method"] && !node["method"].IsNull()) ? node["method"].as<std::string>() : "GET";
        if (auto problem = HttpMethodProblem(raw_method, config.urlPath); !problem.empty()) {
            throw std::runtime_error(problem);
        }
        config.method = CanonicalHttpMethod(raw_method);
        if (auto problem = RouteTranslator::urlPathProblem(config.urlPath); !problem.empty()) {
            throw std::runtime_error(problem);
        }
        config.allow_shadowing = node["allow-shadowing"] && node["allow-shadowing"].as<bool>();
        config.total_count = !node["total-count"] || node["total-count"].as<bool>();
    }
    
    // Parse MCP Tool
    if (is_mcp_tool) {
        EndpointConfig::MCPToolInfo tool;
        tool.name = node["mcp-tool"]["name"].as<std::string>();
        tool.description = node["mcp-tool"]["description"] ? node["mcp-tool"]["description"].as<std::string>() : "";
        tool.result_mime_type = node["mcp-tool"]["result-mime-type"] ? node["mcp-tool"]["result-mime-type"].as<std::string>() : "application/json";
        tool.ui_resource = node["mcp-tool"]["ui-resource"] ? node["mcp-tool"]["ui-resource"].as<std::string>() : "";
        config.mcp_tool = tool;
    }
    
    // Parse MCP Resource
    if (is_mcp_resource) {
        EndpointConfig::MCPResourceInfo resource;
        resource.name = node["mcp-resource"]["name"].as<std::string>();
        resource.description = node["mcp-resource"]["description"] ? node["mcp-resource"]["description"].as<std::string>() : "";
        resource.mime_type = node["mcp-resource"]["mime-type"] ? node["mcp-resource"]["mime-type"].as<std::string>() : "text/plain";
        config.mcp_resource = resource;
    }
    
    // Parse MCP Prompt
    if (is_mcp_prompt) {
        EndpointConfig::MCPPromptInfo mcp_prompt_config;
        mcp_prompt_config.name = node["mcp-prompt"]["name"].as<std::string>();
        mcp_prompt_config.description = node["mcp-prompt"]["description"] ? node["mcp-prompt"]["description"].as<std::string>() : "";
        // A prompt carries its template INLINE, under `template:`. The loader
        // (EndpointConfigParser) reads it from there; this deserializer ignored it.
        if (node["mcp-prompt"]["template"]) {
            mcp_prompt_config.template_content = node["mcp-prompt"]["template"].as<std::string>();
        }
        config.mcp_prompt = mcp_prompt_config;
    }
    
    // Common fields. A prompt has no template-source; anything else that omits one
    // is left EMPTY so validateEndpointConfig reports "template-source cannot be
    // empty" - this used to throw a raw yaml-cpp "invalid node" exception instead.
    if (!is_mcp_prompt && node["template-source"]) {
        config.templateSource = node["template-source"].as<std::string>();
    }
    
    if (node["connection"]) {
        for (const auto& conn : node["connection"]) {
            config.connection.push_back(conn.as<std::string>());
        }
    }
    
    // Parse cache config
    if (node["cache"] && node["cache"]["enabled"].as<bool>(false)) {
        config.cache.enabled = true;
        config.cache.table = node["cache"]["table"].as<std::string>();
        config.cache.schema = node["cache"]["schema"].as<std::string>("cache");
        if (node["cache"]["template-file"]) {
            config.cache.template_file = node["cache"]["template-file"].as<std::string>();
        }
    }
    
    return config;
}

std::vector<std::string> ConfigManager::collectHtmlEscapingWarnings(const EndpointConfig& config,
                                                                        const std::string& source) const {
    std::vector<std::string> problems;
    const std::filesystem::path as_is(source);
    std::vector<std::filesystem::path> candidates{as_is};
    if (!as_is.is_absolute() && !PathSchemeUtils::IsRemotePath(source)) {
        candidates.push_back(std::filesystem::path(template_config.path) / as_is);
    }
    std::optional<std::string> text;
    std::string label = source;
    for (const auto& candidate : candidates) {
        if ((text = ReadTemplateText(candidate.string()))) {
            label = candidate.string();
            break;
        }
    }
    if (!text || CheckMustacheSyntax(*text)) {
        return problems;
    }
    // Unquoted value-site `{{ params.x }}` tags are rewritten to prepared `?`
    // placeholders and bound directly by DuckDB — Mustache never HTML-escapes them.
    // Only warn on `{{ conn.* }}` or string-typed `{{ params.* }}` tags that stay
    // in the rewritten template (e.g. inside quotes `'{{ params.x }}'`, sections, etc.).
    const PreparedTemplateRewriter rewriter;
    const SqlParameterClassifier classifier;
    const auto rewritten = rewriter.rewrite(*text, config.request_fields, classifier);
    auto isStringTypedField = [](const RequestFieldConfig& field) {
        if (field.validators.empty()) {
            return true;
        }
        for (const auto& v : field.validators) {
            if (v.type == "string" || v.type == "email" || v.type == "uuid") {
                return true;
            }
        }
        return false;
    };
    std::set<std::string> reported;
    for (const auto& variable : CollectMustacheVariables(rewritten.rewritten_template)) {
        if (!variable.html_escaped) {
            continue;
        }
        bool warn = false;
        if (variable.name.rfind("conn.", 0) == 0) {
            warn = true;
        } else if (variable.name.rfind("params.", 0) == 0) {
            const std::string rest = variable.name.substr(7);
            const std::string first = rest.substr(0, rest.find('.'));
            for (const auto& field : config.request_fields) {
                if (field.fieldName == first && isStringTypedField(field)) {
                    warn = true;
                    break;
                }
            }
        }
        if (warn && reported.insert(variable.name).second) {
            problems.push_back(
                "Template " + label + ":" + std::to_string(variable.line) + ":" +
                std::to_string(variable.column) + ": '{{" + variable.name +
                "}}' HTML-escapes characters like quotes and '&'; use triple braces '{{{" +
                variable.name + "}}}' instead unless HTML escaping is intended");
        }
    }
    return problems;
}

std::vector<std::string> ConfigManager::collectDuckLakeOnlyWarnings(const EndpointConfig& config) const {
    std::vector<std::string> problems;
    if (usesDuckLake() || !config.cache.enabled || config.cache.table.empty()) {
        return problems;
    }
    const std::string endpoint = "Endpoint " + config.getIdentifier() + ": ";
    if (config.cache.retention.keep_last_snapshots || config.cache.retention.max_snapshot_age) {
        problems.push_back(endpoint + "`cache.retention` has no effect, a native cache keeps no snapshots; it needs "
                                      "`cache.backend: ducklake`");
    }
    std::filesystem::path source(config.templateSource);
    auto text = source.empty() ? std::nullopt : ReadTemplateText(source.string());
    if (!text && source.is_relative() && !PathSchemeUtils::IsRemotePath(config.templateSource)) {
        text = ReadTemplateText((std::filesystem::path(template_config.path) / source).string());
    }
    static const std::regex time_travel(R"(cache\.table\s*\}\}+"?\s*(\{\{[#^][^}]*\}\}\s*)*AT\s*\()", std::regex::icase);
    if (text && std::regex_search(*text, time_travel)) {
        problems.push_back(endpoint + "the template reads an earlier state of the cache with `AT (...)`, which answers "
                                      "400 on a native cache; it needs `cache.backend: ducklake`");
    }
    return problems;
}

// Validation
ConfigManager::ValidationResult ConfigManager::validateEndpointConfig(const EndpointConfig& config) const {
    ValidationResult result;
    result.valid = true;
    result.warnings = config.unknown_key_warnings;
    
    // Use endpoint's self-validation for type-specific checks
    auto self_errors = config.validateSelf();
    if (!self_errors.empty()) {
        result.valid = false;
        result.errors.insert(result.errors.end(), self_errors.begin(), self_errors.end());
    }
    
    // Whether a template file exists, and the path to name when it does not.
    //
    // The parser has ALREADY resolved the path against the YAML's directory.
    // Prepending template.path to that unconditionally double-prefixed every
    // relative one - in a packed bundle all paths are relative archive keys, so
    // `--validate-config` warned "Template file does not exist:
    // sqls/sqls/x.sql" for every endpoint of a bundle that served fine - and it
    // looked only at the disk, never in the bundle. The resolved path is tried
    // first; template.path/<source> only for a source parsed without a
    // directory (validateEndpointConfigFromYaml).
    auto templateFileExists = [this](const std::string& source, std::string& reported) {
        if (PathSchemeUtils::IsRemotePath(source)) {
            reported = source;
            try {
                return FileProviderFactory::CreateDuckDBProvider()->FileExists(source);
            } catch (const std::exception&) {
                return false;
            }
        }
        const std::filesystem::path as_is(source);
        std::vector<std::filesystem::path> candidates{as_is};
        if (!as_is.is_absolute() && !PathSchemeUtils::IsRemotePath(source)) {
            candidates.push_back(std::filesystem::path(template_config.path) / as_is);
        }
        const bool bundled = FileProviderFactory::GetBundleContents() != nullptr;
        for (const auto& candidate : candidates) {
            std::error_code ec;
            if (std::filesystem::exists(candidate, ec)) {
                return true;
            }
            if (bundled) {
                try {
                    if (FileProviderFactory::CreateProvider(candidate.string())->FileExists(candidate.string())) {
                        return true;
                    }
                } catch (const std::exception&) {
                    // not resolvable through the bundle either
                }
            }
        }
        // Name the as-is path when it already lies under template.path (it was
        // resolved), the prefixed one otherwise - never a doubled prefix.
        const std::string prefix = std::filesystem::path(template_config.path).lexically_normal().string();
        const std::string normal = as_is.lexically_normal().string();
        reported = (as_is.is_absolute() || (!prefix.empty() && normal.rfind(prefix, 0) == 0))
                       ? as_is.string()
                       : candidates.back().string();
        return false;
    };

    // The same candidates as templateFileExists; the first that exists is checked.
    auto templateSyntaxError = [this](const std::string& source) -> std::optional<std::string> {
        const std::filesystem::path as_is(source);
        std::vector<std::filesystem::path> candidates{as_is};
        if (!as_is.is_absolute() && !PathSchemeUtils::IsRemotePath(source)) {
            candidates.push_back(std::filesystem::path(template_config.path) / as_is);
        }
        for (const auto& candidate : candidates) {
            if (auto error = CheckMustacheTemplateFile(candidate.string())) {
                return error;
            }
        }
        return std::nullopt;
    };
    auto templateAuthPlacementError = [this](const std::string& source) -> std::optional<std::string> {
        const std::filesystem::path as_is(source);
        std::vector<std::filesystem::path> candidates{as_is};
        if (!as_is.is_absolute() && !PathSchemeUtils::IsRemotePath(source)) {
            candidates.push_back(std::filesystem::path(template_config.path) / as_is);
        }
        for (const auto& candidate : candidates) {
            if (auto error = CheckAuthPlacementInTemplateFile(candidate.string())) {
                return error;
            }
        }
        return std::nullopt;
    };

    // `{{ params.x }}` names a request parameter; one the endpoint does not declare
    // is either always empty or an unvalidated raw query parameter - a typo in
    // practice. Only the first segment after `params.` is judged (`params.items.id`
    // is `items`), and only names under `params.`: conn.*, env.*, cache.*,
    // context.*, comments and names scoped by a section are never looked at.
    // Always set by the request handler besides the declared fields: the paging
    // defaults, and the `:name`s of the url-path.
    auto undeclaredParamWarnings = [this, &config](const std::string& source) {
        std::vector<std::string> problems;
        const std::filesystem::path as_is(source);
        std::vector<std::filesystem::path> candidates{as_is};
        if (!as_is.is_absolute() && !PathSchemeUtils::IsRemotePath(source)) {
            candidates.push_back(std::filesystem::path(template_config.path) / as_is);
        }
        std::optional<std::string> text;
        std::string label = source;
        for (const auto& candidate : candidates) {
            if ((text = ReadTemplateText(candidate.string()))) {
                label = candidate.string();
                break;
            }
        }
        if (!text || CheckMustacheSyntax(*text)) {
            return problems;   // missing / malformed: reported by the checks around this one
        }
        std::set<std::string> known{"limit", "offset"};
        for (const auto& field : config.request_fields) {
            known.insert(field.fieldName);
        }
        std::vector<std::string> path_names;
        RouteTranslator::translateRoutePath(config.urlPath, path_names);
        known.insert(path_names.begin(), path_names.end());

        std::set<std::string> reported;
        for (const auto& variable : CollectMustacheVariables(*text)) {
            constexpr std::string_view kPrefix = "params.";
            if (variable.name.rfind(kPrefix, 0) != 0) {
                continue;
            }
            const std::string rest = variable.name.substr(kPrefix.size());
            const std::string first = rest.substr(0, rest.find('.'));
            if (first.empty() || known.count(first) != 0 || !reported.insert(first).second) {
                continue;
            }
            std::string declared;
            for (const auto& field : config.request_fields) {
                declared += (declared.empty() ? "" : ", ") + field.fieldName;
            }
            problems.push_back(
                "Template " + label + ":" + std::to_string(variable.line) + ":" + std::to_string(variable.column) +
                ": '" + variable.name + "' uses request parameter '" + first + "', which endpoint " +
                config.getIdentifier() + " does not declare in its request: fields" +
                (declared.empty() ? " (it declares none)" : " (declared: " + declared + ")"));
        }
        return problems;
    };

    // Validate template source. NOT for an MCP prompt: it carries its template
    // inline and touches no database, and the loader already knows that (it skips
    // the template-source parse). This held every prompt to the REST rule, so
    // `flapi --validate-config` rejected flAPI's own shipped example with
    // "template-source cannot be empty" (#156). A prompt is still required to HAVE
    // a template - just not a file for it.
    if (config.isMCPPrompt()) {
        if (config.mcp_prompt->template_content.empty()) {
            result.valid = false;
            result.errors.emplace_back("mcp-prompt.template cannot be empty");
        }
    } else if (config.templateSource.empty()) {
        result.valid = false;
        result.errors.emplace_back("template-source cannot be empty");
    } else {
        // Traversal means ESCAPING template.path, not a `..` somewhere in the
        // configured path: `template.path: ../sqls` flagged every template it
        // held - and then claimed the existing files did not exist.
        const bool remote_source = PathSchemeUtils::IsRemotePath(config.templateSource);
        const std::string normalised = remote_source
                                           ? config.templateSource
                                           : std::filesystem::path(config.templateSource).lexically_normal().string();
        std::string escape;
        if (remote_source) {
            escape = TemplatePathProblem(normalised);
        } else if (FileProviderFactory::GetBundleContents() != nullptr) {
            if (PathValidator::ContainsTraversal(normalised)) {
                escape = "template path '" + config.templateSource + "' is outside the templates directory";
            }
        } else {
            escape = TemplatePathProblem(normalised);
        }
        if (!escape.empty()) {
            result.warnings.emplace_back("Template source escapes template.path (" + getTemplatePath() +
                                         "): " + RedactUrlsInText(escape));
        }
        {
            std::string reported;
            if (!templateFileExists(config.templateSource, reported)) {
                result.warnings.emplace_back("Template file does not exist: " + PathSchemeUtils::RedactUrl(reported));
            } else if (auto syntax = templateSyntaxError(config.templateSource)) {
                // crow would segfault or hang rendering it; an error, not a warning.
                result.valid = false;
                result.errors.push_back(*syntax);
            } else if (auto unsafe = templateAuthPlacementError(config.templateSource)) {
                // auth.* outside a plain '...' literal is never safe (see
                // SQLTemplateProcessor::createTemplateContext): an error.
                result.valid = false;
                result.errors.push_back(*unsafe);
            } else {
                // A WARNING, not an error: shipped examples share one template
                // between endpoints that declare different subsets of its
                // parameters (and MCP tools that declare none), where the rest
                // arrive as optional undeclared query parameters.
                for (auto& problem : undeclaredParamWarnings(config.templateSource)) {
                    result.warnings.push_back(std::move(problem));
                }
                for (auto& problem : collectHtmlEscapingWarnings(config, config.templateSource)) {
                    result.warnings.push_back(std::move(problem));
                }
            }
        }
    }

    // Validate connections. A prompt has no database, so "none specified" is not a
    // finding for it - but a connection it DOES name must still exist.
    if (config.connection.empty()) {
        if (!config.isMCPPrompt()) {
            result.warnings.emplace_back("No database connection specified");
        }
    } else {
        for (const auto& conn_name : config.connection) {
            if (connections.find(conn_name) == connections.end()) {
                result.valid = false;
                result.errors.emplace_back("Connection '" + conn_name + "' not found in configuration");
            }
        }
    }

    // Validate cache template if specified
    if (config.operation.type == OperationConfig::Write && config.cache.enabled &&
        (!config.cache.template_file || config.cache.template_file->empty())) {
        const std::string endpoint_name = !config.urlPath.empty() ? config.urlPath : config.getIdentifier();
        result.valid = false;
        result.errors.emplace_back(
            "Write endpoint '" + endpoint_name + "' has cache.enabled: true without cache.template-file; "
            "specify cache.template-file so cache refreshes do not run the write template");
    }
    if (config.cache.enabled && config.cache.template_file) {
        std::string reported;
        if (!templateFileExists(config.cache.template_file.value(), reported)) {
            result.warnings.emplace_back("Cache template file does not exist: " + reported);
        } else if (auto syntax = templateSyntaxError(config.cache.template_file.value())) {
            result.valid = false;
            result.errors.push_back(*syntax);
        }
    }
    for (auto& problem : collectDuckLakeOnlyWarnings(config)) {
        result.warnings.push_back(std::move(problem));
    }

    return result;
}

// Persistence
void ConfigManager::persistEndpointConfigToFile(const EndpointConfig& config, const std::filesystem::path& file_path) const {
    std::string yaml_content = serializeEndpointConfigToYaml(config);
    
    // Ensure parent directory exists
    if (file_path.has_parent_path()) {
        std::filesystem::create_directories(file_path.parent_path());
    }
    
    // Write to file
    std::ofstream file(file_path);
    if (!file.is_open()) {
        throw std::runtime_error("Failed to open file for writing: " + file_path.string());
    }
    
    file << yaml_content;
    if (!file.good()) {
        throw std::runtime_error("Failed to write to file: " + file_path.string());
    }
    
    CROW_LOG_INFO << "Persisted endpoint configuration to: " << file_path;
}

// Validate from YAML string (does not modify files)
ConfigManager::ValidationResult ConfigManager::validateEndpointConfigFromYaml(const std::string& yaml_content) const {
    try {
        EndpointConfig config = deserializeEndpointConfigFromYaml(yaml_content);
        // The same key check the loader runs (the config service lands here in
        // a packed bundle, where there is no directory for a scratch file).
        auto* mutable_this = const_cast<ConfigManager*>(this);
        auto yaml = endpointYamlParser();
        EndpointConfigParser parser(yaml, mutable_this);
        const auto keys = parser.findUnknownKeys(YAML::Load(yaml_content), "");
        if (!keys.error.empty()) {
            ValidationResult result;
            result.valid = false;
            result.errors.push_back(keys.error);
            return result;
        }
        config.unknown_key_warnings = keys.warnings;
        return validateEndpointConfig(config);
    } catch (const std::exception& e) {
        ValidationResult result;
        result.valid = false;
        result.errors.emplace_back(std::string("YAML parsing error: ") + e.what());
        return result;
    }
}

// Validate from file (reads but does not modify)
ConfigManager::ValidationResult ConfigManager::validateEndpointConfigFile(const std::filesystem::path& file_path) const {
    ValidationResult result;
    
    // Check if file exists
    if (!std::filesystem::exists(file_path)) {
        result.valid = false;
        result.errors.emplace_back("File does not exist: " + file_path.string());
        return result;
    }
    
    try {
        // Use EndpointConfigParser for consistent path resolution
        // Note: We const_cast here because parsing doesn't logically modify ConfigManager state
        auto* mutable_this = const_cast<ConfigManager*>(this);
        auto yaml = endpointYamlParser();
        EndpointConfigParser parser(yaml, mutable_this);
        auto parse_result = parser.parseFromFile(file_path);
        
        if (!parse_result.success) {
            result.valid = false;
            result.errors.emplace_back(parse_result.error_message);
            return result;
        }
        
        // Now validate the properly resolved configuration
        return validateEndpointConfig(parse_result.config);
        
    } catch (const std::exception& e) {
        result.valid = false;
        result.errors.emplace_back(std::string("Validation error: ") + e.what());
        return result;
    }
}

std::string ConfigManager::EndpointKey(const EndpointConfig& endpoint) {
    if (endpoint.urlPath.empty()) {
        return endpoint.getName();
    }
    std::string method = endpoint.method.empty() ? std::string("GET") : endpoint.method;
    std::transform(method.begin(), method.end(), method.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    return method + " " + endpoint.urlPath;
}

ConfigManager::EndpointRef ConfigManager::getEndpointForKey(const std::string& key) const {
    auto snapshot = endpointsSnapshot();
    for (const auto& ep : *snapshot) {
        if (EndpointKey(ep) == key) {
            return EndpointRef(snapshot, &ep);
        }
    }
    // "METHOD /path" naming a templated path (/orders/:id addressed as
    // "GET /orders/7") resolves by route match, method included.
    const auto space = key.find(' ');
    if (space != std::string::npos && key.find('/') == space + 1) {
        return EndpointRef(snapshot, findEndpoint(*snapshot, key.substr(space + 1), key.substr(0, space)));
    }
    return EndpointRef(snapshot, findEndpoint(*snapshot, key));
}

void ConfigManager::addEndpointsChangedListener(std::function<void()> listener) {
    std::lock_guard<MovableMutex> guard(endpoints_mutex);
    endpoints_changed_listeners.push_back(std::move(listener));
}

void ConfigManager::notifyEndpointsChanged(const std::vector<std::function<void()>>& listeners) {
    for (const auto& listener : listeners) {
        // A listener's failure must not turn a successful reload into an error.
        try {
            listener();
        } catch (const std::exception& ex) {
            CROW_LOG_WARNING << "Endpoint change listener failed: " << ex.what();
        } catch (...) {
            CROW_LOG_WARNING << "Endpoint change listener failed";
        }
    }
}

bool ConfigManager::removeEndpoint(const EndpointConfig& endpoint) {
    const std::string key = EndpointKey(endpoint);
    const auto removed = mutateEndpoints(
        [&](std::vector<EndpointConfig>& eps) -> std::vector<EndpointConfig> {
            std::vector<EndpointConfig> taken;
            auto it = std::stable_partition(eps.begin(), eps.end(),
                                            [&](const EndpointConfig& ep) { return EndpointKey(ep) != key; });
            taken.assign(std::make_move_iterator(it), std::make_move_iterator(eps.end()));
            eps.erase(it, eps.end());
            return taken;
        });
    if (endpoint_repository) {
        for (const auto& ep : removed) {
            if (ep.isRESTEndpoint()) {
                endpoint_repository->removeRestEndpoint(ep.urlPath, ep.method);
            } else if (!ep.getName().empty()) {
                endpoint_repository->removeMCPEndpoint(ep.getName());
            }
        }
    }
    return !removed.empty();
}

namespace {

std::string canonicalOrSelf(const std::filesystem::path& p) {
    std::error_code ec;
    auto canonical = std::filesystem::weakly_canonical(p, ec);
    return ec ? std::filesystem::absolute(p).lexically_normal().string() : canonical.string();
}

}  // namespace

ConfigManager::FileReloadResult ConfigManager::reloadEndpointFile(const std::filesystem::path& file) {
    // A reload re-reads templates too: drop the cached text rather than trust
    // a stat that cannot tell two writes within one timestamp tick apart (#243).
    SQLTemplateProcessor::clearTemplateCache();
    FileReloadResult result;
    const std::string wanted = canonicalOrSelf(file);
    if (!std::filesystem::exists(file)) {
        // A deleted endpoint file: unload what it declared. It used to answer
        // 404 and leave the endpoints loaded - a route still served from a file
        // that no longer exists, 500-ing once its template went with it.
        std::vector<EndpointConfig> removed;
        mutateEndpointsVoid([&](std::vector<EndpointConfig>& eps) {
            removed.clear();
            auto it = std::stable_partition(eps.begin(), eps.end(), [&](const EndpointConfig& ep) {
                return ep.config_file_path.empty() || canonicalOrSelf(ep.config_file_path) != wanted;
            });
            removed.assign(it, eps.end());
            eps.erase(it, eps.end());
        });
        if (removed.empty()) {
            bool removed_dashboard = false;
            std::vector<std::function<void()>> listeners;
            {
                std::lock_guard<MovableMutex> guard(endpoints_mutex);
                auto next = std::make_shared<std::vector<DashboardConfig>>();
                for (const auto& d : *dashboards_snapshot) {
                    if (!d.config_file_path.empty() && canonicalOrSelf(d.config_file_path) == wanted) {
                        removed_dashboard = true;
                        result.removed.push_back("dashboard:" + d.id);
                    } else {
                        next->push_back(d);
                    }
                }
                if (removed_dashboard) {
                    dashboards_snapshot = std::shared_ptr<const std::vector<DashboardConfig>>(std::move(next));
                    listeners = endpoints_changed_listeners;
                }
            }
            if (removed_dashboard) {
                notifyEndpointsChanged(listeners);
                result.ok = true;
                result.status = 200;
                return result;
            }
            result.status = 404;
            result.error = "YAML file not found: " + file.string();
            return result;
        }
        for (const auto& ep : removed) {
            if (endpoint_repository) {
                if (ep.isRESTEndpoint()) {
                    endpoint_repository->removeRestEndpoint(ep.urlPath, ep.method);
                } else if (!ep.getName().empty()) {
                    endpoint_repository->removeMCPEndpoint(ep.getName());
                }
            }
            result.removed.push_back(EndpointKey(ep));
        }
        result.ok = true;
        result.status = 200;
        CROW_LOG_INFO << "Endpoint file " << file << " was deleted; unloaded " << removed.size() << " endpoint(s)";
        return result;
    }

    // Handle `dashboard:` YAML files before validateEndpointConfigFile rejects them as non-endpoints.
    {
        auto yaml = endpointYamlParser();
        auto raw_parse = yaml.parseFile(file.string());
        if (raw_parse.success && DashboardLoader::isDashboardYaml(raw_parse.node)) {
            try {
                std::function<void(DashboardConfig&)> planner;
                {
                    std::lock_guard<MovableMutex> guard(endpoints_mutex);
                    planner = dashboard_planner_;
                }
                auto fresh = loadDashboardCandidate(file.string(), yaml, planner);
                bool loaded_new = true;
                std::vector<std::function<void()>> listeners;
                {
                    std::lock_guard<MovableMutex> guard(endpoints_mutex);
                    for (const auto& existing : *dashboards_snapshot) {
                        const bool same_file = !existing.config_file_path.empty() &&
                                               canonicalOrSelf(existing.config_file_path) == wanted;
                        if (existing.id == fresh.id && !same_file) {
                            result.status = 409;
                            result.error = "Duplicate dashboard id '" + fresh.id + "' (already defined in '" +
                                           existing.config_file_path + "')";
                            return result;
                        }
                    }
                    auto next = std::make_shared<std::vector<DashboardConfig>>();
                    for (const auto& existing : *dashboards_snapshot) {
                        const bool same_file = !existing.config_file_path.empty() &&
                                               canonicalOrSelf(existing.config_file_path) == wanted;
                        if (same_file) {
                            if (loaded_new) {
                                next->push_back(fresh);
                                loaded_new = false;
                            }
                        } else {
                            next->push_back(existing);
                        }
                    }
                    if (loaded_new) {
                        next->push_back(fresh);
                    }
                    dashboards_snapshot = std::shared_ptr<const std::vector<DashboardConfig>>(std::move(next));
                    listeners = endpoints_changed_listeners;
                }
                // Cross-type cleanup: if this file previously held REST/MCP endpoint(s), unload them.
                std::vector<EndpointConfig> stale_eps;
                mutateEndpointsVoid([&](std::vector<EndpointConfig>& eps) {
                    auto it = std::stable_partition(eps.begin(), eps.end(), [&](const EndpointConfig& ep) {
                        return ep.config_file_path.empty() || canonicalOrSelf(ep.config_file_path) != wanted;
                    });
                    stale_eps.assign(it, eps.end());
                    eps.erase(it, eps.end());
                });
                for (const auto& ep : stale_eps) {
                    if (endpoint_repository) {
                        if (ep.isRESTEndpoint()) {
                            endpoint_repository->removeRestEndpoint(ep.urlPath, ep.method);
                        } else if (!ep.getName().empty()) {
                            endpoint_repository->removeMCPEndpoint(ep.getName());
                        }
                    }
                    result.removed.push_back(EndpointKey(ep));
                }
                notifyEndpointsChanged(listeners);
                result.ok = true;
                result.loaded_new = loaded_new && stale_eps.empty();
                result.status = result.loaded_new ? 201 : 200;
                result.endpoints.push_back("dashboard:" + fresh.id);
                return result;
            } catch (const std::exception& e) {
                result.status = 400;
                result.error = file.string() + ": " + e.what();
                CROW_LOG_ERROR << "Failed to reload dashboard: " << e.what();
                return result;
            }
        }
    }

    // Validate the file first
    ValidationResult validation = validateEndpointConfigFile(file);
    if (!validation.valid) {
        std::string joined;
        for (const auto& e : validation.errors) {
            joined += (joined.empty() ? "" : "; ") + e;
        }
        result.status = 400;
        result.error = file.string() + ": " + joined;
        CROW_LOG_ERROR << "Validation failed for " << file << ": " << joined;
        return result;
    }

    try {
        auto yaml = endpointYamlParser();
        EndpointConfigParser parser(yaml, this);
        auto parse_result = parser.parseFromFile(file);
        if (!parse_result.success) {
            result.status = 400;
            result.error = IsNotAnEndpointFile(parse_result.error_message)
                ? file.string() + " is not an endpoint file (no url-path, mcp-tool, mcp-resource or mcp-prompt)"
                : file.string() + ": " + parse_result.error_message;
            return result;
        }
        EndpointConfig fresh = parse_result.config;

        // The file's identity, so the duplicate check skips the endpoint this
        // file already holds - and only that one.
        {
            const auto snapshot = liveEndpointsSnapshot();
            for (const auto& ep : *snapshot) {
                if (!ep.config_file_path.empty() && canonicalOrSelf(ep.config_file_path) == wanted) {
                    fresh.config_file_path = ep.config_file_path;
                    break;
                }
            }
        }
        if (const auto duplicate = DuplicateEndpointProblem(fresh); !duplicate.empty()) {
            result.status = 409;
            result.error = duplicate;
            CROW_LOG_ERROR << "Failed to reload " << file << ": " << duplicate;
            return result;
        }
        LogRouteOverlaps(fresh);

        // Replace by FILE, not by name. Matching by url-path replaced the first
        // endpoint with that path, so reloading the POST /orders file overwrote
        // GET /orders and answered 200 - the POST change silently not applied.
        std::vector<EndpointConfig> replaced;
        mutateEndpointsVoid([&](std::vector<EndpointConfig>& eps) {
            replaced.clear();
            const auto from_file = [&](const EndpointConfig& ep) {
                return !ep.config_file_path.empty() && canonicalOrSelf(ep.config_file_path) == wanted;
            };
            // Back where it was: a reload used to move the endpoint to the end
            // of the table, which - with first-match routing - changed which
            // endpoint answered overlapping URLs. Routing no longer depends on
            // order, but listings should not reshuffle on every reload either.
            const auto position = static_cast<std::size_t>(
                std::find_if(eps.begin(), eps.end(), from_file) - eps.begin());
            auto it = std::stable_partition(eps.begin(), eps.end(),
                                            [&](const EndpointConfig& ep) { return !from_file(ep); });
            replaced.assign(it, eps.end());
            eps.erase(it, eps.end());
            eps.insert(eps.begin() + static_cast<std::ptrdiff_t>(std::min(position, eps.size())), fresh);
        });

        if (endpoint_repository) {
            for (const auto& ep : replaced) {
                if (ep.isRESTEndpoint()) {
                    endpoint_repository->removeRestEndpoint(ep.urlPath, ep.method);
                } else if (!ep.getName().empty()) {
                    endpoint_repository->removeMCPEndpoint(ep.getName());
                }
            }
            endpoint_repository->addEndpoint(fresh);
        }

        // Cross-type cleanup: if this file previously held a dashboard, unload it.
        bool removed_stale_dashboard = false;
        std::vector<std::function<void()>> dash_listeners;
        {
            std::lock_guard<MovableMutex> guard(endpoints_mutex);
            auto next_dash = std::make_shared<std::vector<DashboardConfig>>();
            for (const auto& d : *dashboards_snapshot) {
                if (!d.config_file_path.empty() && canonicalOrSelf(d.config_file_path) == wanted) {
                    removed_stale_dashboard = true;
                    result.removed.push_back("dashboard:" + d.id);
                } else {
                    next_dash->push_back(d);
                }
            }
            if (removed_stale_dashboard) {
                dashboards_snapshot = std::shared_ptr<const std::vector<DashboardConfig>>(std::move(next_dash));
                dash_listeners = endpoints_changed_listeners;
            }
        }
        if (removed_stale_dashboard) {
            notifyEndpointsChanged(dash_listeners);
        }

        result.ok = true;
        result.loaded_new = replaced.empty() && !removed_stale_dashboard;
        result.status = result.loaded_new ? 201 : 200;
        result.endpoints.push_back(EndpointKey(fresh));
        for (const auto& w : validation.warnings) {
            result.warnings.push_back(w);
        }
        for (const auto& w : parse_result.warnings) {
            result.warnings.push_back(w);
        }
        CROW_LOG_INFO << (result.loaded_new ? "Loaded new endpoint configuration from: "
                                            : "Reloaded endpoint configuration from: ")
                      << file;
        for (const auto& warning : result.warnings) {
            CROW_LOG_WARNING << "  - " << warning;
        }
        return result;
    } catch (const std::exception& e) {
        result.status = 400;
        result.error = file.string() + ": " + e.what();
        CROW_LOG_ERROR << "Failed to reload endpoint: " << e.what();
        return result;
    }
}

// Reload endpoint from disk (after external edit)
bool ConfigManager::reloadEndpointConfig(const std::string& slug_or_path) {
    const auto target = getEndpointForKey(slug_or_path);
    if (!target) {
        CROW_LOG_WARNING << "Endpoint not found for reload: " << slug_or_path;
        return false;
    }

    // Get the YAML configuration file path
    std::filesystem::path yaml_file;
    if (!target->config_file_path.empty()) {
        // Use the stored config file path (set during initial load by EndpointConfigParser)
        yaml_file = target->config_file_path;
    } else {
        // Fallback for endpoints loaded before the refactoring (derive from templateSource)
        yaml_file = std::filesystem::path(template_config.path) / target->templateSource;

        // If templateSource is a .sql file, look for the corresponding .yaml file
        if (yaml_file.extension() == ".sql") {
            auto yaml_candidate = yaml_file;
            yaml_candidate.replace_extension(".yaml");
            if (std::filesystem::exists(yaml_candidate)) {
                yaml_file = yaml_candidate;
            } else {
                yaml_candidate = yaml_file;
                yaml_candidate.replace_extension(".yml");
                if (std::filesystem::exists(yaml_candidate)) {
                    yaml_file = yaml_candidate;
                } else {
                    // Neither .yaml nor .yml exists, default to .yaml
                    yaml_file.replace_extension(".yaml");
                }
            }
        }
    }

    const auto result = reloadEndpointFile(yaml_file);
    if (!result.ok) {
        CROW_LOG_ERROR << "Failed to reload endpoint " << slug_or_path << ": " << result.error;
    }
    return result.ok;
}

// Template method implementations
template<typename T>
T ConfigManager::getValueOrThrow(const YAML::Node& node, const std::string& key, const std::string& yamlPath) const {
    if (!node[key]) {
        throw std::runtime_error("Missing required configuration: " + yamlPath + "." + key);
    }
    try {
        return node[key].as<T>();
    } catch (const YAML::Exception& e) {
        throw std::runtime_error("Invalid configuration value at " + yamlPath + "." + key + ": " + e.what());
    }
}

// Explicit template instantiations
template std::string ConfigManager::getValueOrThrow<std::string>(const YAML::Node& node, const std::string& key, const std::string& yamlPath) const;
template bool ConfigManager::getValueOrThrow<bool>(const YAML::Node& node, const std::string& key, const std::string& yamlPath) const;
template int ConfigManager::getValueOrThrow<int>(const YAML::Node& node, const std::string& key, const std::string& yamlPath) const;

// Explicit template instantiations for safeGet (required by EndpointConfigParser)
template std::string ConfigManager::safeGet<std::string>(const YAML::Node& node, const std::string& key, const std::string& path) const;
template std::string ConfigManager::safeGet<std::string>(const YAML::Node& node, const std::string& key, const std::string& path, const std::string& defaultValue) const;
template bool ConfigManager::safeGet<bool>(const YAML::Node& node, const std::string& key, const std::string& path, const bool& defaultValue) const;
template int ConfigManager::safeGet<int>(const YAML::Node& node, const std::string& key, const std::string& path, const int& defaultValue) const;

} // namespace flapi

namespace flapi {

// The validator's own wording (validateEndpointConfig): change both together.
bool ConfigManager::IsMissingTemplateWarning(const std::string& warning) {
    return warning.rfind("Template file does not exist:", 0) == 0;
}

bool ConfigManager::IsNotAnEndpointFile(const std::string& parse_error) {
    return parse_error.find("Not a valid endpoint configuration") != std::string::npos;
}

namespace {

// `file` relative to `root` ("pack_a/tools.yaml"): packs in subdirectories
// often share file names, so the bare name does not say which one is meant.
std::string relativeToTemplatePath(const std::string& file, const std::filesystem::path& root) {
    if (file.empty()) {
        return {};
    }
    const std::string root_text = root.string();
    if (PathSchemeUtils::IsRemotePath(file) || PathSchemeUtils::IsRemotePath(root_text)) {
        std::string prefix = root_text;
        if (!prefix.empty() && prefix.back() != '/') {
            prefix += '/';
        }
        return file.rfind(prefix, 0) == 0 ? file.substr(prefix.size()) : file;
    }
    std::error_code ec;
    const auto canonical_root = std::filesystem::weakly_canonical(root, ec);
    if (!ec) {
        const auto relative = std::filesystem::weakly_canonical(file, ec).lexically_relative(canonical_root);
        if (!ec && !relative.empty() && *relative.begin() != "..") {
            return relative.generic_string();
        }
    }
    return std::filesystem::path(file).filename().string();
}

}  // namespace

EndpointsReloadResult ConfigManager::reloadEndpoints(const EndpointAdmissionCheck& check) {
    std::lock_guard<MovableMutex> reload_guard(reload_mutex);
    // The table this reload replaces. Another writer (the config service,
    // reloadEndpointFile, the MCP config tools) does not take reload_mutex; if
    // it publishes while the new set is built, the swap below is refused
    // rather than silently overwriting that write.
    const auto base = liveEndpointsSnapshot();
    const auto base_dashboards = liveDashboardsSnapshot();
    EndpointsReloadResult result;
    const std::filesystem::path template_path = getTemplateConfig().path;
    const auto addProblem = [&](const std::string& file, const std::string& message) {
        result.errors.push_back({PathSchemeUtils::RedactUrl(file), RedactUrlsInText(message),
                                 PathSchemeUtils::RedactUrl(relativeToTemplatePath(file, template_path))});
    };
    const auto refusedResult = [&](EndpointsReloadResult::Outcome outcome) {
        result.outcome = outcome;
        result.endpoint_count = liveEndpointsSnapshot()->size();
        CROW_LOG_ERROR << "Endpoint reload refused, nothing changed (" << result.errors.size() << " problem(s)):";
        for (const auto& problem : result.errors) {
            CROW_LOG_ERROR << "  - " << (problem.file.empty() ? problem.message : problem.file + ": " + problem.message);
        }
        return result;
    };

    std::vector<std::string> files;
    try {
        files = endpointFilesUnder(template_path);
    } catch (const std::exception& e) {
        addProblem("", e.what());
        return refusedResult(EndpointsReloadResult::Outcome::Invalid);
    }

    // Validation reads the templates as they are now, not as a cache remembers them.
    SQLTemplateProcessor::clearTemplateCache();
    VFSReadMemoScope read_memo;
    const bool enforce_containment =
        PathSchemeUtils::IsRemotePath(getTemplatePath()) || PathSchemeUtils::IsRemotePath(base_path.string());

    // `next` is what will be served; `seen` also holds endpoints refused for
    // another reason, so a duplicate name is reported even then.
    auto next = std::make_shared<std::vector<EndpointConfig>>();
    auto next_dashboards = std::make_shared<std::vector<DashboardConfig>>();
    std::vector<EndpointConfig> seen;

    std::vector<std::string> all_files = files;
    for (const auto& df : dashboardFilesToScan()) {
        if (std::find(all_files.begin(), all_files.end(), df) == all_files.end()) {
            all_files.push_back(df);
        }
    }
    std::function<void(DashboardConfig&)> planner;
    {
        std::lock_guard<MovableMutex> guard(endpoints_mutex);
        planner = dashboard_planner_;
    }

    for (const auto& file : all_files) {
        try {
            auto yaml = endpointYamlParser();
            auto raw_parse = yaml.parseFile(file);
            if (raw_parse.success && DashboardLoader::isDashboardYaml(raw_parse.node)) {
                auto dash = loadDashboardCandidate(file, yaml, planner);
                for (const auto& existing : *next_dashboards) {
                    if (existing.id == dash.id) {
                        addProblem(file, "Duplicate dashboard id '" + dash.id + "'");
                    }
                }
                next_dashboards->push_back(std::move(dash));
                continue;
            }
        } catch (const std::exception& e) {
            addProblem(file, e.what());
            continue;
        }
        if (std::find(files.begin(), files.end(), file) == files.end()) {
            continue;  // dashboard-only file outside template_path
        }

        EndpointConfig endpoint;
        try {
            auto yaml = endpointYamlParser();
            EndpointConfigParser parser(yaml, this);
            auto parsed = parser.parseFromFile(file);
            if (!parsed.success) {
                if (IsNotAnEndpointFile(parsed.error_message)) {
                    continue;   // a shared config or template, as at startup
                }
                addProblem(file, parsed.error_message.empty() ? "Parsing failed (no error message provided)"
                                                          : parsed.error_message);
                continue;
            }
            endpoint = std::move(parsed.config);
            for (const auto& warning : parsed.warnings) {
                result.warnings.push_back(PathSchemeUtils::RedactUrl(file) + ": " + warning);
            }
        } catch (const std::exception& e) {
            addProblem(file, e.what());
            continue;
        }

        const std::size_t problems_before = result.errors.size();
        const auto validation = validateEndpointConfig(endpoint);
        for (const auto& error : validation.errors) {
            addProblem(file, error);
        }
        for (const auto& warning : validation.warnings) {
            if (IsMissingTemplateWarning(warning)) {
                addProblem(file, warning);
            } else {
                result.warnings.push_back(PathSchemeUtils::RedactUrl(file) + ": " + warning);
            }
        }
        if (enforce_containment && !endpoint.isMCPPrompt() && !endpoint.templateSource.empty()) {
            if (const auto problem = TemplatePathProblem(endpoint.templateSource); !problem.empty()) {
                addProblem(file, "Template source escapes template.path (" + getTemplatePath() + "): " + problem);
            }
        }
        for (const auto& mcp_path : {mcp_config.path, std::string(mcp::constants::MCP_LEGACY_PATH)}) {
            if (!endpoint.urlPath.empty() && endpoint.urlPath == mcp_path) {
                addProblem(file, "the MCP endpoint '" + mcp_path + "' is also the url-path of " +
                                 endpoint.getIdentifier() + ", which it would hide; set mcp.path or change the endpoint's url-path");
            }
        }
        if (check) {
            if (const auto why = check(endpoint); !why.empty()) {
                addProblem(file, why);
            }
        }
        if (const auto duplicate = DuplicateEndpointProblemIn(seen, endpoint); !duplicate.empty()) {
            addProblem(file, duplicate);
        }
        seen.push_back(endpoint);
        if (result.errors.size() == problems_before) {
            next->push_back(std::move(endpoint));
        }
    }
    if (!result.errors.empty()) {
        return refusedResult(EndpointsReloadResult::Outcome::Invalid);
    }

    // As loadConfig() does after the startup scan (keep the two in step).
    if (global_auth_config.oidc) {
        for (auto& ep : *next) {
            if (ep.auth.type == "oidc" && !ep.auth.oidc) {
                ep.auth.oidc = global_auth_config.oidc;
            }
        }
    }
    for (std::size_t i = 0; i < next->size(); ++i) {
        LogRouteOverlapsIn(std::span<const EndpointConfig>(next->data(), i), (*next)[i]);
    }

    // One swap: a lookup gets the old table or the new one, never a mix.
    std::shared_ptr<const std::vector<EndpointConfig>> published = next;
    std::shared_ptr<const std::vector<EndpointConfig>> previous;
    std::vector<std::function<void()>> listeners;
    {
        std::lock_guard<MovableMutex> guard(endpoints_mutex);
        if (endpoints_snapshot != base || dashboards_snapshot != base_dashboards) {
            addProblem("", "the endpoint or dashboard table changed while it was reloaded (a file was created, updated, "
                       "deleted or reloaded meanwhile); nothing changed. Reloading again serves the files under "
                       "template.path, so a retry replaces that change unless it was written to a file there");
        } else {
            previous = endpoints_snapshot;
            endpoints_snapshot = published;
            dashboards_snapshot = std::shared_ptr<const std::vector<DashboardConfig>>(std::move(next_dashboards));
            listeners = endpoints_changed_listeners;
        }
    }
    if (!result.errors.empty()) {
        return refusedResult(EndpointsReloadResult::Outcome::Conflict);
    }
    movePinTo(published);
    SQLTemplateProcessor::clearTemplateCache();
    if (endpoint_repository) {
        endpoint_repository->clear();
        for (const auto& ep : *published) {
            endpoint_repository->addEndpoint(ep);
        }
    }

    std::set<std::string> old_keys;
    std::set<std::string> new_keys;
    for (const auto& ep : *previous) {
        old_keys.insert(EndpointKey(ep));
    }
    for (const auto& ep : *published) {
        new_keys.insert(EndpointKey(ep));
    }
    std::set_difference(new_keys.begin(), new_keys.end(), old_keys.begin(), old_keys.end(),
                        std::back_inserter(result.added));
    std::set_difference(old_keys.begin(), old_keys.end(), new_keys.begin(), new_keys.end(),
                        std::back_inserter(result.removed));
    result.ok = true;
    result.outcome = EndpointsReloadResult::Outcome::Published;
    result.endpoint_count = published->size();
    CROW_LOG_INFO << "Reloaded endpoints from " << PathSchemeUtils::RedactUrl(template_path.string()) << ": "
                  << published->size() << " endpoint(s), " << result.added.size() << " added, "
                  << result.removed.size() << " removed";
    for (const auto& warning : result.warnings) {
        CROW_LOG_WARNING << "  - " << warning;
    }
    if (published->empty() && !previous->empty()) {
        CROW_LOG_WARNING << "The reload found no endpoint files under "
                         << PathSchemeUtils::RedactUrl(template_path.string()) << ": all " << previous->size()
                         << " endpoint(s) were removed and nothing is served";
    }
    notifyEndpointsChanged(listeners);
    return result;
}

}  // namespace flapi
