#pragma once

#include <crow.h>

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace flapi {

struct EndpointConfig;

/// Who sent a REST request, as flAPI's authentication (`auth:`) found it.
/// Without `auth:`, or for an unauthenticated request, `authenticated` is false
/// and the rest is empty.
struct RestPrincipal {
    bool authenticated = false;
    std::string subject;
    std::string email;
    std::vector<std::string> roles;
    /// "basic", "bearer", "oidc", or "".
    std::string auth_type;
};

/// A REST request flAPI puts to the host program that embeds it
/// (flapi::Embedder::Options::authorize_rest_call).
struct RestCall {
    /// "GET", "POST", "PUT", "PATCH", "DELETE".
    std::string method;
    /// Raw req.url.
    std::string path;
    /// Matched endpoint->urlPath.
    std::string route_template;
    const crow::request& http_request;
    const RestPrincipal& principal;
    const std::map<std::string, std::string>& path_params;
    /// Non-null, pinned for the duration of the call.
    const EndpointConfig* endpoint = nullptr;
    /// true when invoked from APIServer::warmEndpoint.
    bool is_heartbeat = false;
};

/// The host's refusal for a REST call.
struct RestCallRefusal {
    int status_code = 403;
    std::string content_type = "application/json";
    std::string body;
};

/// nullopt lets the call execute; a refusal ends it with the host's response.
/// Must be thread-safe. An exception fails closed with HTTP 500 without leaking
/// exception text.
using RestCallAuthorizer = std::function<std::optional<RestCallRefusal>(const RestCall&)>;

/// Notified once per allowed REST call (or heartbeat) after handling finishes,
/// on the same worker thread. Never fires when authorize_rest_call refused or
/// threw, or on authentication failure. Exceptions are caught and logged.
using RestCallFinished = std::function<void(const RestCall& call,
                                            int status_code,
                                            std::int64_t rows,
                                            std::int64_t duration_ms)>;

/// Context passed to flapi::Embedder::Options::cache_refresh_hook.
struct CacheRefreshContext {
    const EndpointConfig& endpoint;
    std::string catalog;
    std::string schema;
    std::string table;
    bool full = false;
};

/// Refusal returned by CacheRefreshHook.
struct CacheRefreshRefusal {
    std::string reason;
};

/// Around-style hook (mirrors McpTaskHooks::around) so the host both
/// authorizes AND binds/clears thread-local RouteGuard/audit scope around
/// cache populate execution:
/// - To refuse: return CacheRefreshRefusal WITHOUT calling `run`. Populate SQL
///   never runs and the existing cache stays untouched.
/// - To allow: call `run()` at most once on this thread and return std::nullopt.
/// - Returning std::nullopt without calling `run()` or throwing before `run()`
///   fails closed (refused).
/// - The hook MUST NOT lock `Embedder::Options::host_catalog_write_mutex`:
///   `run()` acquires it itself (locking it in the hook would self-deadlock).
using CacheRefreshHook = std::function<std::optional<CacheRefreshRefusal>(
    const CacheRefreshContext& ctx, const std::function<void()>& run)>;

/// Scopes ONLY flAPI-authored internal bookkeeping/maintenance SQL on the host
/// DuckDB instance (DuckLake metadata/audit/compaction/GC/readiness probes,
/// CountGeneration, startup/teardown probes) — NEVER endpoint/pack SQL
/// templates or executePopulateScript().
using InternalSqlScopeHook = std::function<void(const std::function<void()>& run)>;

}  // namespace flapi
