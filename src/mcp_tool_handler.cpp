#include "mcp_tool_handler.hpp"
#include "runtime_metrics.hpp"
#include "request_context.hpp"
#include <chrono>
#include <sstream>
#include <algorithm>

#include "mcp_dry_run.hpp"
#include "auth_params.hpp"
#include "template_secrets.hpp"
#include "mcp_response_shaper.hpp"
#include "mcp_schema_builder.hpp"
#include "flapi_telemetry.hpp"
#include "request_handler.hpp"

namespace flapi {

std::unordered_map<std::string, std::string> mcpAuthContextFrom(
        const std::optional<MCPSession::AuthContext>& auth) {
    std::unordered_map<std::string, std::string> context;
    if (!auth) {
        return context;
    }
    // Set even when the username is empty, so an authenticated caller with a
    // blank subject is distinguishable from an anonymous one - otherwise
    // `{{#auth.authenticated}}` guards open up for everybody.
    context[MCPToolCallRequest::kAuthenticatedContextKey] =
        auth->authenticated ? "true" : "false";
    if (!auth->auth_type.empty()) {
        context[MCPToolCallRequest::kAuthTypeContextKey] = auth->auth_type;
    }
    if (!auth->username.empty()) {
        context[MCPToolCallRequest::kUsernameContextKey] = auth->username;
    }
    if (!auth->email.empty()) {
        context[MCPToolCallRequest::kEmailContextKey] = auth->email;
    }
    if (!auth->roles.empty()) {
        std::string roles_csv;
        for (std::size_t i = 0; i < auth->roles.size(); ++i) {
            if (i > 0) {
                roles_csv += ",";
            }
            roles_csv += auth->roles[i];
        }
        context[MCPToolCallRequest::kRolesContextKey] = roles_csv;
    }
    return context;
}

void applyMcpAuthContext(std::map<std::string, std::string>& params,
                         const std::unordered_map<std::string, std::string>& context) {
    // 1. `__auth_*` is SERVER data. It must never be accepted from a caller.
    //
    // The REST path strips it in combineParameters. MCP did not, so the same
    // attack the REST fix closed still worked, measured:
    //
    //   tools/call {"__auth_username":"admin","__auth_roles":"admin"}
    //   -> {"who":"admin","roles":"admin"}
    stripReservedAuthParams(params);

    // 2. ...and then inject the identity the transport actually authenticated.
    //
    // Stripping alone left `auth.*` unconditionally EMPTY over MCP, even for
    // an authenticated caller, because nothing put the real principal back.
    // Only the REST path injected. The documented multi-tenant template
    //
    //   {{#auth.username}}WHERE tenant = '{{{ auth.username }}}'{{/auth.username}}
    //
    // therefore rendered NO filter over MCP and returned every tenant's rows
    // to any authenticated caller; the unconditional form rendered
    // `WHERE tenant = ''` and returned none. Both silent.
    //
    // Keys mirror api_server.cpp exactly.
    const auto get = [&context](const char* key) -> const std::string* {
        const auto it = context.find(key);
        return it == context.end() ? nullptr : &it->second;
    };
    const auto* authenticated = get(MCPToolCallRequest::kAuthenticatedContextKey);
    if (authenticated == nullptr || *authenticated != "true") {
        return;
    }
    const auto value = [&get](const char* key) -> std::string {
        const auto* found = get(key);
        return found != nullptr ? *found : std::string();
    };
    params["__auth_authenticated"] = "true";
    params["__auth_username"] = value(MCPToolCallRequest::kUsernameContextKey);
    params["__auth_roles"] = value(MCPToolCallRequest::kRolesContextKey);
    params["__auth_type"] = value(MCPToolCallRequest::kAuthTypeContextKey);
    params["__auth_email"] = value(MCPToolCallRequest::kEmailContextKey);
}

MCPToolExecutionResult MCPToolHandler::executeTool(const MCPToolCallRequest& request) {
    const auto t0 = std::chrono::steady_clock::now();
    // The metric is the request's latency as the client sees it: from the
    // first middleware, so MCP authentication (a PBKDF2 check under Basic) is
    // inside it. A task worker thread has no request in scope and measures
    // the execution alone.
    const auto* request_ctx = RequestContextScope::current();
    const auto metric_t0 = request_ctx != nullptr ? request_ctx->t0 : t0;
    MCPToolExecutionResult result = executeToolImpl(request);
    const double duration_ms =
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
    // Bounded, registered tool name + success/duration only — never arguments,
    // SQL, or results.
    flapi::GlobalTelemetry().mcpToolCalled(request.tool_name, result.success, duration_ms);
    RuntimeMetrics::instance().recordMcpTool(
        request.tool_name, result.success,
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - metric_t0),
        result.failure_kind == MCPToolExecutionResult::FailureKind::PermissionDenied);
    return result;
}

MCPToolHandler::MCPToolHandler(std::shared_ptr<DatabaseManager> db_manager,
                              std::shared_ptr<ConfigManager> config_manager)
    : db_manager(db_manager), config_manager(config_manager),
      validator(std::make_shared<RequestValidator>()),
      sql_processor(std::make_unique<SQLTemplateProcessor>(config_manager)),
      audit_logger(config_manager->getAuditLogger())
{
}

MCPToolExecutionResult MCPToolHandler::executeToolImpl(const MCPToolCallRequest& request) {
    const auto audit_started_at = std::chrono::steady_clock::now();
    const auto emit_audit = [&](const std::string& status, std::int64_t row_count) {
        if (!audit_logger || !audit_logger->isEnabled()) {
            return;
        }
        // One audit line per operation. An MCP tools/call arrives as an HTTP POST,
        // and RequestContextMiddleware would otherwise log that too - reporting
        // the same work twice, once named "POST /mcp/jsonrpc" and once named for
        // the tool. This line is the richer of the two, so it wins and the HTTP
        // one is suppressed. Same reasoning as the trace model's single-span
        // contract for MCP.
        AuditEvent ev;
        if (auto* rc = RequestContextScope::current()) {
            rc->audit_suppressed = true;
            // Carry the identity across so the two subsystems still agree.
            ev.request_id = std::string(rc->requestIdView());
            ev.trace_id = std::string(rc->traceIdView());
            ev.span_id = std::string(rc->spanIdView());
            ev.client_ip = rc->client_ip;
        }
        ev.method = "tools/call";
        ev.target = request.tool_name;
        ev.status = status;
        ev.row_count = row_count;
        ev.latency_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - audit_started_at).count();
        auto principal_it = request.context.find("auth.username");
        if (principal_it != request.context.end() && !principal_it->second.empty()) {
            ev.principal = principal_it->second;
        }
        // Mirror the JSON arguments into the audit params map as strings; the
        // logger applies the configured redaction. We re-wrap each rvalue
        // child as a wvalue so .dump() handles all JSON types uniformly.
        if (request.arguments.t() == crow::json::type::Object) {
            auto parsed = crow::json::load(request.arguments.dump());
            if (parsed) {
                for (const auto& key : parsed.keys()) {
                    crow::json::wvalue tmp(parsed[key]);
                    std::string serialised = tmp.dump();
                    // Strip surrounding quotes for plain string values so the
                    // audit log doesn't contain visually doubled quoting.
                    if (serialised.size() >= 2 && serialised.front() == '"' && serialised.back() == '"') {
                        serialised = serialised.substr(1, serialised.size() - 2);
                    }
                    ev.params[key] = std::move(serialised);
                }
            }
        }
        audit_logger->log(std::move(ev));
    };

    // Everything a response from this function could disclose, from any
    // source. Declared OUT here, not inside the dry-run branch, because the
    // ERROR path leaks the same values: DuckDB quotes the failing statement
    // verbatim in its message ("LINE 1: SELECT 'hunter2' AS pw ..."), and that
    // message went straight back to the caller. MCP is unauthenticated by
    // default, so appending an unbindable column to a template and calling it
    // WITHOUT _dryRun recovered every secret the preview path scrubs.
    TemplateSecrets secrets;

    try {
        // Get the endpoint configuration by tool name
        const auto endpoint_config = getEndpointConfigByToolName(request.tool_name);
        if (!endpoint_config) {
            emit_audit("error:tool_not_found", -1);
            return createErrorResult("Tool not found: " + request.tool_name,
                                     MCPToolExecutionResult::FailureKind::NotFound);
        }

        // Per-tool RBAC check (W2.1). Runs before argument validation so a
        // denied caller never learns the parameter shape of a tool they
        // cannot invoke. Skipped when the embedding host's authorizer is the
        // only authorization; it allowed this call already.
        if (role_checks_) {
            const bool mcp_auth_enabled = config_manager->getMCPConfig().auth.enabled;
            const std::vector<std::string> user_roles = parseRolesFromContext(request.context);
            const auto decision = authorization_policy.authorize(*endpoint_config, user_roles, mcp_auth_enabled);
            if (!decision.allowed) {
                CROW_LOG_WARNING << "MCP tool call denied for '" << request.tool_name
                                 << "': " << decision.reason;
                // A denied call is exactly what an audit log exists to record.
                // This used to return without auditing, and because the
                // HTTP-level line is suppressed for MCP, a denial left NO audit
                // record at all.
                emit_audit("denied", -1);
                return createErrorResult("Permission denied: " + decision.reason,
                                         MCPToolExecutionResult::FailureKind::PermissionDenied);
            }
        }

        // W2.5: per-tool rate limit. Runs before argument validation so a
        // flooded caller never consumes DB or template I/O. The principal
        // key falls back to a stable marker when the request is anonymous
        // so anonymous floods share one bucket per tool.
        if (endpoint_config->mcp_tool && endpoint_config->mcp_tool->rate_limit.enabled) {
            std::string principal = "anonymous";
            auto ctx_it = request.context.find("auth.username");
            if (ctx_it != request.context.end() && !ctx_it->second.empty()) {
                principal = ctx_it->second;
            }
            auto decision = rate_limiter.tryAcquire(request.tool_name,
                                                   principal,
                                                   endpoint_config->mcp_tool->rate_limit);
            if (!decision.allowed) {
                std::unordered_map<std::string, std::string> metadata;
                metadata["tool_name"] = request.tool_name;
                metadata["rate_limited"] = "true";
                metadata["retry_after_seconds"] = std::to_string(decision.retry_after_seconds);
                MCPToolExecutionResult result;
                result.success = false;
                result.failure_kind = MCPToolExecutionResult::FailureKind::RateLimited;
                emit_audit("rate_limited", -1);
                result.error_message = "Rate limit exceeded for tool '" + request.tool_name +
                                       "'. Retry after " +
                                       std::to_string(decision.retry_after_seconds) +
                                       " seconds.";
                result.metadata = std::move(metadata);
                return result;
            }
        }

        if (auto cache_manager = db_manager->getCacheManager()) {
            if (auto readiness = cache_manager->readinessBlock(config_manager, *endpoint_config)) {
                auto body = CacheManager::readinessBlockJson(*readiness);
                emit_audit("error:service_unavailable", -1);
                return createErrorResult(body.dump(),
                                         MCPToolExecutionResult::FailureKind::ServiceUnavailable);
            }
        }

        // W2.2 dry-run: peel `_dryRun` off the arguments before validation so
        // the reserved key never reaches the unknown-parameter check. A copy
        // of the arguments is made because MCPToolCallRequest is const here.
        crow::json::wvalue effective_arguments;
        {
            auto reparsed = crow::json::load(request.arguments.dump());
            if (reparsed) {
                effective_arguments = crow::json::wvalue(reparsed);
            }
        }
        const bool is_dry_run = MCPDryRun::extractFlag(effective_arguments);

        // Defaults go in BEFORE validation, which is the order the REST path
        // uses (combineParameters fills defaults, then RequestValidator runs).
        // Applying them afterwards would leave a second asymmetry in place of
        // the one #124 fixed: a required field carrying a `default:` would
        // pass validation over REST and fail it over MCP.
        applyDefaultArguments(*endpoint_config, effective_arguments);

        // Validate arguments (post-strip).
        std::string validation_error;
        if (!validateToolArguments(request.tool_name, effective_arguments, validation_error)) {
            emit_audit("error:invalid_arguments", -1);
            return createErrorResult(validation_error.empty()
                                         ? ("Invalid arguments for tool: " + request.tool_name)
                                         : validation_error,
                                     MCPToolExecutionResult::FailureKind::InvalidArguments);
        }

        // Prepare parameters for SQL template
        std::map<std::string, std::string> params =
            prepareParameters(*endpoint_config, effective_arguments, request.context);

        // Collected for EVERY path, not just the preview: see the
        // declaration above. collectTemplateSecrets enumerates conn.*, the
        // whitelisted env.* and params in one place, and REST and
        // resources/read call the same function - scrubbing one path and
        // calling it done is how this kept recurring.
        secrets = collectTemplateSecrets(config_manager.get(), *endpoint_config, params);

        // W2.2 dry-run short-circuit: render the SQL via the existing template
        // processor and return it without touching the database. Write tools
        // honour dry-run the same way — no side effects, just the SQL that
        // would have run.
        if (is_dry_run) {
            // Rendered the way it RUNS: prepared, typed params as `?` with the
            // values listed in `bindings`. The values pasted into the SQL were a
            // preview of a statement that never executes.
            std::map<std::string, std::string> bind_values = params;
            std::map<std::string, std::string> render_params = params;
            auto prepared = sql_processor->loadAndProcessTemplatePrepared(*endpoint_config, render_params);
            std::string rendered_sql = std::move(prepared.sql);
            // The rendered SQL goes back to the caller, and MCP is
            // unauthenticated by default, so any credential a template
            // interpolated leaves with it.
            //
            // This covered conn.* only. A template can interpolate three
            // things, and the other two were unguarded:
            //   - `{{{ env.API_KEY }}}`, the documented whitelisted-
            //     environment-variable pattern; and
            //   - `{{ params.token }}`, whose value can come from a request
            //     field's configured `default:`.
            // Both came back verbatim. Enumerating every source in one place
            // is the fix; scrubbing one of them was the bug.

            if (secrets.withhold()) {
                rendered_sql = MCPDryRun::withheldPreview();
            } else {
                rendered_sql = secrets.scrub(std::move(rendered_sql));
            }
            std::string payload = MCPDryRun::formatResult(request.tool_name, rendered_sql, bind_values,
                                                          prepared.bindings, endpoint_config->request_fields,
                                                          secrets);

            std::unordered_map<std::string, std::string> metadata;
            metadata["tool_name"] = request.tool_name;
            metadata["dry_run"] = "true";
            // A dry run is still a call that happened, by a principal, against a
            // named tool; it belongs in the record.
            emit_audit("dry_run", -1);
            metadata["execution_time_ms"] = "0";

            return createSuccessResult(payload, metadata);
        }

        // Check if this is a write operation
        if (endpoint_config->operation.type == OperationConfig::Write) {
            // Execute write operation
            WriteResult write_result;
            if (endpoint_config->operation.transaction) {
                write_result = db_manager->executeWriteInTransaction(*endpoint_config, params);
            } else {
                write_result = db_manager->executeWrite(*endpoint_config, params);
            }

            // Same cache maintenance as the REST write path: invalidate-on-write
            // synchronously, refresh-on-write in the background.
            RequestHandler::handleCacheAfterWrite(db_manager, *endpoint_config);

            // Same body as the REST write, keys in RETURNING column order; and
            // `data` always present, [] when nothing came back, so a client
            // reading structuredContent never has to special-case its absence.
            const std::string write_response =
                RequestHandler::formatWriteResultJson(write_result, /*always_include_data=*/true);

            // Create metadata
            std::unordered_map<std::string, std::string> metadata;
            metadata["tool_name"] = request.tool_name;
            metadata["operation_type"] = "write";
            metadata["rows_affected"] = std::to_string(write_result.rows_affected);
            metadata["execution_time_ms"] = "0"; // Simplified

            emit_audit("success", static_cast<std::int64_t>(write_result.rows_affected));
            return createSuccessResult(write_response, metadata);
        } else {
            // Execute read query
        QueryResult query_result = executeQueryWithEndpoint(*endpoint_config, params);

        // Empty result sets are valid - they just mean no rows matched the criteria
        // Format the result (will be an empty array if no data)
        std::string result_format = endpoint_config->mcp_tool ? endpoint_config->mcp_tool->result_mime_type : "application/json";
        std::string formatted_result = formatResult(query_result, result_format);

        // W2.4 response shaping: redact columns / cap rows / collapse to sample
        // summary per the tool's `mcp-tool.response` config. No-op when the
        // operator hasn't configured anything.
        bool shaped = false;
        if (endpoint_config->mcp_tool) {
            const auto& shape_yaml = endpoint_config->mcp_tool->response;
            ResponseShape shape_config;
            // B3: the executor already capped the rows (executeQueryWithEndpoint); the shaper
            // applying max-rows again would be a second place that decides the cut. Under
            // sample: true the read is uncapped and sampling ignores max-rows anyway.
            shape_config.max_rows = std::nullopt;
            shape_config.redact_columns = shape_yaml.redact_columns;
            shape_config.sample = shape_yaml.sample;
            if (!shape_config.isNoOp()) {
                MCPResponseShaper shaper;
                formatted_result = shaper.shape(formatted_result, shape_config);
                shaped = true;
            }
            shaped = shaped || shape_yaml.max_rows.has_value();
        }

        // Create metadata
        std::unordered_map<std::string, std::string> metadata;
        metadata["tool_name"] = request.tool_name;
        metadata["query_rows"] = std::to_string(query_result.rowCount());
        // B3: a capped tool says whether the cap cut its rows (structuredContent.truncated).
        if (endpoint_config->mcp_tool && endpoint_config->mcp_tool->response.max_rows &&
            !endpoint_config->mcp_tool->response.sample) {
            metadata[kTruncatedMetadataKey] = query_result.truncated ? "true" : "false";
            metadata[kMaxRowsMetadataKey] = std::to_string(*endpoint_config->mcp_tool->response.max_rows);
        }
        metadata["execution_time_ms"] = "0"; // Simplified
        if (shaped) {
            metadata["response_shaped"] = "true";
        }

        emit_audit("success", static_cast<std::int64_t>(query_result.rowCount()));
        auto success = createSuccessResult(formatted_result, metadata);
        success.varying_types = std::move(query_result.varying_types);
        return success;
        }
    } catch (const std::exception& e) {
        emit_audit("error:exception", -1);
        // Scrubbed with the same secret set as the preview. A database error
        // quotes the statement that failed, so this is the same disclosure
        // the dry-run path was fixed for - it just arrives via a different
        // return. When a secret is too short to replace safely the message is
        // withheld entirely rather than mangled.
        // publicErrorMessage, not withheldPreview(): that wording describes a
        // PREVIEW, and reusing it here meant any caller could suppress every
        // diagnostic for a call - validation errors included - just by passing
        // a short value under a credential-shaped name like `token`.
        // Scrubbed before it is LOGGED as well as before it is returned:
        // a DuckDB error quotes the failing statement, and logs are shipped
        // and indexed.
        const std::string public_detail =
            publicErrorMessage("Tool execution error", e.what(), secrets);
        CROW_LOG_ERROR << "for tool " << request.tool_name << ": " << public_detail;
        // What reaches the CALLER is what a REST client gets for the same
        // failure. A bad argument the model can fix keeps its message; anything
        // else is a generic line plus the request id. The detail used to go
        // back verbatim: absolute template paths, "Invalid template
        // /srv/app/sqls/x.sql:4:1 ...", the failing SQL - a map of the
        // deployment for anyone allowed to call a tool. It stays in the log
        // line above, which carries the same request id.
        if (dynamic_cast<const BadRequestError*>(&e) != nullptr) {
            return createErrorResult(public_detail, MCPToolExecutionResult::FailureKind::InvalidArguments);
        }
        if (isLockContentionMessage(e.what())) {
            return createErrorResult("The database is busy; retry shortly.",
                                     MCPToolExecutionResult::FailureKind::ExecutionError);
        }
        if (!config_manager->usesDuckLake() && isTimeTravelWithoutDuckLake(e.what())) {
            return createErrorResult("This cache keeps no history. " + std::string(kDuckLakeNotEnabled),
                                     MCPToolExecutionResult::FailureKind::ExecutionError);
        }
        if (public_tool_error_) {
            std::string shown;
            try {
                shown = public_tool_error_(request.tool_name, public_detail);
            } catch (...) {
                shown.clear();
            }
            if (!shown.empty()) {
                return createErrorResult(shown, MCPToolExecutionResult::FailureKind::ExecutionError);
            }
        }
        std::string generic = "Tool execution failed on the server. The details are in the server log";
        if (const auto* rc = RequestContextScope::current()) {
            generic += " under request_id " + std::string(rc->requestIdView());
        }
        generic += ".";
        return createErrorResult(generic, MCPToolExecutionResult::FailureKind::ExecutionError);
    }
}

bool MCPToolHandler::isKnownTool(const std::string& tool_name) const {
    return getEndpointConfigByToolName(tool_name) != nullptr;
}

ConfigManager::EndpointRef MCPToolHandler::getEndpointConfigByToolName(const std::string& tool_name) const {
    auto endpoints = config_manager->getEndpoints();
    for (const auto& endpoint : *endpoints) {
        if (endpoint.isMCPTool() && endpoint.mcp_tool->name == tool_name) {
            return ConfigManager::EndpointRef(endpoints, &endpoint);
        }
    }
    return ConfigManager::EndpointRef(std::move(endpoints), nullptr);
}

bool MCPToolHandler::validateToolArguments(const std::string& tool_name, const crow::json::wvalue& arguments) const {
    std::string ignored;
    return validateToolArguments(tool_name, arguments, ignored);
}

bool MCPToolHandler::validateToolArguments(const std::string& tool_name, const crow::json::wvalue& arguments,
                                           std::string& error_out) const {
    const auto endpoint_config = getEndpointConfigByToolName(tool_name);
    if (!endpoint_config) {
        error_out = "Tool not found: " + tool_name;
        return false;
    }

    // Convert JSON arguments to parameter map for validation
    std::map<std::string, std::string> params = convertJsonToParams(arguments);

    const std::string joined = validateMcpParams(*endpoint_config, params);
    if (!joined.empty()) {
        CROW_LOG_WARNING << "Tool argument validation failed for " << tool_name << ": " << joined;
        // Surface the actionable per-field messages so a model can self-correct
        // rather than seeing a generic "invalid arguments".
        error_out = "Invalid arguments for tool '" + tool_name + "': " + joined;
        return false;
    }

    return true;
}

std::string validateMcpParams(const EndpointConfig& endpoint,
                              std::map<std::string, std::string>& params) {
    // Defaults first, the order REST uses (combineParameters, then the
    // validator), so a required field with a `default:` passes on every surface.
    for (const auto& field : endpoint.request_fields) {
        if (!field.defaultValue.empty() && params.find(field.fieldName) == params.end()) {
            params[field.fieldName] = field.defaultValue;
        }
    }

    RequestValidator validator;
    std::vector<ValidationError> errors = validator.validateRequestParameters(endpoint.request_fields, params);
    // Unknown parameters are rejected on MCP: a typo must not silently drop a
    // filter, and an undeclared value has no validator standing behind it.
    auto unknown = validator.validateRequestFields(endpoint.request_fields, params);
    errors.insert(errors.end(), unknown.begin(), unknown.end());

    std::ostringstream joined;
    for (size_t i = 0; i < errors.size(); ++i) {
        if (i > 0) {
            joined << "; ";
        }
        joined << errors[i].fieldName << ": " << errors[i].errorMessage;
    }
    return joined.str();
}

std::vector<std::string> MCPToolHandler::getAvailableTools() const {
    const auto endpoints = config_manager->getEndpoints();   // pinned snapshot
    std::vector<std::string> tool_names;

    for (const auto& endpoint : *endpoints) {
        if (endpoint.isMCPTool()) {
            tool_names.push_back(endpoint.mcp_tool->name);
        }
    }

    return tool_names;
}

crow::json::wvalue MCPToolHandler::getToolDefinition(const std::string& tool_name) const {
    const auto endpoint_config = getEndpointConfigByToolName(tool_name);
    if (!endpoint_config) {
        return crow::json::wvalue();
    }

    crow::json::wvalue tool_def;
    tool_def["name"] = endpoint_config->mcp_tool->name;
    tool_def["description"] = endpoint_config->mcp_tool->description;
    // Typed input schema from the field validators (shared with the route
    // handler's tool-list path via MCPSchemaBuilder).
    tool_def["inputSchema"] = MCPSchemaBuilder::buildInputSchema(endpoint_config->request_fields);

    return tool_def;
}

void MCPToolHandler::applyDefaultArguments(const EndpointConfig& endpoint_config,
                                          crow::json::wvalue& arguments) const {
    auto present = crow::json::load(arguments.dump());
    // has() throws on anything that is not a container, so the type is
    // checked rather than just the validity - see MCPDryRun::extractFlag.
    const bool present_is_object =
        present && present.t() == crow::json::type::Object;
    for (const auto& field : endpoint_config.request_fields) {
        if (field.defaultValue.empty()) {
            continue;
        }
        if (present_is_object && present.has(field.fieldName)) {
            continue;
        }
        arguments[field.fieldName] = field.defaultValue;
    }
}

std::map<std::string, std::string> MCPToolHandler::prepareParameters(
        const EndpointConfig& endpoint_config,
        const crow::json::wvalue& arguments,
        const std::unordered_map<std::string, std::string>& context) const {
    // Convert JSON arguments to parameter map
    std::map<std::string, std::string> params = convertJsonToParams(arguments);

    // Strip the caller's `__auth_*` and inject the authenticated identity.
    // Both halves live in applyMcpAuthContext, which resources/read calls too
    // - doing this inline here is what left that surface unprotected.
    applyMcpAuthContext(params, context);

    // Defaults are applied earlier, in executeTool, so that validation sees
    // them - see applyDefaultArguments. This loop stays because prepareParameters
    // is also reached on paths that did not go through executeTool, and applying
    // a default twice is idempotent.
    //
    // There was a loop here that READ as this, with an inverted condition
    // (defaultValue.empty()) and an empty body, so it applied nothing. The
    // same endpoint therefore behaved differently over REST and over MCP: a
    // template writing `LIMIT {{ params.limit }}` with `default-value: 100`
    // rendered `LIMIT 100` over REST and `LIMIT ` over MCP - a template error
    // or an unbounded query, depending on the SQL (#124).
    for (const auto& field : endpoint_config.request_fields) {
        if (!field.defaultValue.empty() && params.find(field.fieldName) == params.end()) {
            params[field.fieldName] = field.defaultValue;
        }
    }

    return params;
}

QueryResult MCPToolHandler::executeQueryWithEndpoint(const EndpointConfig& endpoint_config,
                                                   std::map<std::string, std::string>& params) const {
    // Use the database manager to execute the query
    // The tool result carries only the rows (formatResult), so the COUNT a REST page runs for
    // total_count would be thrown away: skip it.
    // Rows go straight into JSON text (no JSON tree of the whole result).
    std::string text = "[";
    std::vector<std::string> columns;
    bool first = true;
    ResultSink sink;
    sink.reset = [&]() {
        text = "[";
        columns.clear();
        first = true;
    };
    sink.begin = [&](const std::vector<std::string>& names) { columns = names; };
    sink.json_rows = &text;
    sink.row = [&](const crow::json::wvalue& row) {
        if (!first) {
            text += ',';
        }
        QueryResult::appendRow(row, columns, text);
        first = false;
    };
    // B3: `response.max-rows` caps the read itself - the query streams and stops after max-rows + 1
    // rows. `sample: true` reports the row count of the whole result, so it reads uncapped.
    std::optional<idx_t> row_cap;
    if (endpoint_config.mcp_tool && endpoint_config.mcp_tool->response.max_rows &&
        !endpoint_config.mcp_tool->response.sample) {
        row_cap = static_cast<idx_t>(*endpoint_config.mcp_tool->response.max_rows);
    }
    auto result = db_manager->executeQuery(endpoint_config, params, true, DatabaseManager::TotalCount::Skip, &sink,
                                           row_cap);
    text += ']';
    result.streamed_json = std::move(text);
    return result;
}

std::string MCPToolHandler::formatResult(const QueryResult& query_result,
                                       const std::string& format) const {
    // For now, return JSON format
    // JSON for every format, for now. dumpData() keeps the SELECT column
    // order and prints doubles in their shortest form, like the REST path.
    (void)format;
    return query_result.dumpData();
}


std::map<std::string, std::string> MCPToolHandler::convertJsonToParams(const crow::json::wvalue& json_obj) const {
    std::map<std::string, std::string> params;

    if (json_obj.t() != crow::json::type::Object) {
        return params;
    }

    // Convert JSON object to parameter map using static_cast for proper type handling
    for (const auto& key : json_obj.keys()) {
        const auto& value = json_obj[key];
        params[key] = convertJsonValueToString(value);
    }

    return params;
}

std::string MCPToolHandler::convertJsonValueToString(const crow::json::wvalue& value) const {
    switch (value.t()) {
        case crow::json::type::String: {
            std::string str_value = value.dump();
            // Remove quotes if present
            if (str_value.length() >= 2 && str_value.front() == '"' && str_value.back() == '"') {
                str_value = str_value.substr(1, str_value.length() - 2);
            }
            return str_value;
        }

        case crow::json::type::Number:
            // Convert number to string representation without quotes
            return value.dump();  // This gives the numeric string representation

        case crow::json::type::True:
            return "true";

        case crow::json::type::False:
            return "false";

        case crow::json::type::Null:
            return "";  // Empty string for null values

        case crow::json::type::Object:
        case crow::json::type::List:
            // For complex types, return JSON representation
            return value.dump();

        default:
            // Fallback for unknown types
            return value.dump();
    }
}

MCPToolExecutionResult MCPToolHandler::createErrorResult(
    const std::string& error_message,
    MCPToolExecutionResult::FailureKind kind) const {
    MCPToolExecutionResult result;
    result.success = false;
    result.failure_kind = kind;
    result.error_message = error_message;
    return result;
}

MCPToolExecutionResult MCPToolHandler::createSuccessResult(const std::string& result,
                                                          const std::unordered_map<std::string, std::string>& metadata) const {
    MCPToolExecutionResult execution_result;
    execution_result.success = true;
    execution_result.result = result;
    execution_result.metadata = metadata;
    return execution_result;
}

std::vector<std::string> MCPToolHandler::parseRolesFromContext(
    const std::unordered_map<std::string, std::string>& context)
{
    std::vector<std::string> roles;
    auto it = context.find(MCPToolCallRequest::kRolesContextKey);
    if (it == context.end() || it->second.empty()) {
        return roles;
    }

    const std::string& raw = it->second;
    std::string::size_type start = 0;
    while (start <= raw.size()) {
        const auto pos = raw.find(',', start);
        const auto end = (pos == std::string::npos) ? raw.size() : pos;
        const auto begin = raw.find_first_not_of(" \t", start);
        if (begin != std::string::npos && begin < end) {
            const auto trim_end = raw.find_last_not_of(" \t", end == 0 ? 0 : end - 1);
            if (trim_end != std::string::npos && trim_end >= begin) {
                roles.emplace_back(raw.substr(begin, trim_end - begin + 1));
            }
        }
        if (pos == std::string::npos) {
            break;
        }
        start = pos + 1;
    }
    return roles;
}


} // namespace flapi
