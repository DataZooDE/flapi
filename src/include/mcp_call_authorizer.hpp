#pragma once

#include <crow.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace flapi {

struct EndpointConfig;

/// Who sent an MCP request, as flAPI's MCP authentication (`mcp.auth`) found
/// it. Without `mcp.auth`, or for a request it did not authenticate,
/// `authenticated` is false and the rest is empty.
struct McpPrincipal {
    bool authenticated = false;
    /// The user name or token subject.
    std::string subject;
    std::string email;
    std::vector<std::string> roles;
    /// "basic", "bearer" or "oidc".
    std::string auth_type;
};

/// An MCP request flAPI puts to the host program that embeds it
/// (flapi::Embedder::Options::authorize_mcp_call): every method except the
/// fixed set that only lists or negotiates (initialize, ping, server/discover,
/// tools/list, resources/list, resources/templates/list, prompts/list and
/// notifications). That covers tools/call, resources/read, prompts/get,
/// completion/complete, logging/setLevel, tasks/get, tasks/cancel and any
/// method a later flAPI or client adds.
struct McpCall {
    /// The JSON-RPC method, as the client sent it.
    std::string method;
    /// What the call names, as the client sent it: the tool or prompt name
    /// (tools/call, prompts/get), the resource URI (resources/read), the
    /// reference's name or URI (completion/complete), the level
    /// (logging/setLevel), the task id (tasks/*). Empty when the request has
    /// none, or not as a string, and for other methods.
    std::string name;
    /// The HTTP request carrying the call (headers, remote address).
    const crow::request& http_request;
    /// The caller, as flAPI's MCP authentication found it.
    const McpPrincipal& principal;
    /// The call's `params.arguments` (tools/call, prompts/get) when present;
    /// null otherwise. Valid for the duration of the call only.
    const crow::json::rvalue* arguments = nullptr;
    /// The configured endpoint the call resolves to (tools/call: the mcp-tool
    /// with that name; resources/read: the mcp-resource with that URI;
    /// prompts/get: the mcp-prompt with that name); null when none matches or
    /// the method names no endpoint. Its config_file_path and the extension
    /// keys the host registered identify where it came from. Valid for the
    /// duration of the call only.
    const EndpointConfig* endpoint = nullptr;
};

/// The host's refusal, sent to the client as the JSON-RPC error
/// `{"code": code, "message": message, "data": <data_json>}` with HTTP 200.
struct McpCallRefusal {
    int code = -32000;
    std::string message;
    /// A JSON value for the error's `data`; omitted when empty. Text that is not
    /// valid JSON is dropped (the call is still refused) and logged.
    std::string data_json;
};

/// nullopt lets the call go on to flAPI's own checks (none with
/// Embedder::Options::host_authorizes_mcp_calls); a refusal ends it. Runs on
/// flAPI's request threads, concurrently: it must be thread-safe. An exception
/// refuses the call with -32603 "Internal error: the host could not authorize
/// <method>"; the exception's text is logged, not sent.
///
/// It may call flapi::Embedder::reloadEndpoints() (to install a pack on first
/// use, say). McpCall::endpoint stays valid after that reload, and a call the
/// authorizer lets through runs on the endpoint set it was authorized against;
/// the reloaded set serves the next request.
using McpCallAuthorizer = std::function<std::optional<McpCallRefusal>(const McpCall&)>;

/// One item of an MCP listing flAPI puts to the host program that embeds it
/// (flapi::Embedder::Options::mcp_list_filter): a tool in tools/list, a
/// resource in resources/list or resources/templates/list, a prompt in
/// prompts/list.
struct McpListItem {
    enum class Kind { Tool, Resource, Prompt };
    Kind kind;
    /// The listing's JSON-RPC method (tools/list, resources/list,
    /// resources/templates/list, prompts/list).
    std::string method;
    /// What a call on the item would name (McpCall::name): the tool's or
    /// prompt's name; a resource's URI (flapi://<name>), or for a
    /// uri-templated resource its uri-template.
    std::string name;
    /// The HTTP request carrying the listing (headers, remote address).
    const crow::request& http_request;
    /// The caller, as flAPI's MCP authentication found it (as for McpCall).
    const McpPrincipal& principal;
    /// The configured endpoint behind the item; null for flAPI's own tools
    /// (the flapi_* config-service tools). Valid for the duration of the call
    /// only.
    const EndpointConfig* endpoint = nullptr;
};

/// true lists the item, false leaves it out of the listing. Runs on flAPI's
/// request threads, concurrently, once per item and listing: it must be
/// thread-safe and should be cheap. An exception leaves the item out (fail
/// closed); its text is logged, not sent. It only shapes listings: a call on
/// an item left out still goes to authorize_mcp_call and flAPI's own checks.
using McpListFilter = std::function<bool(const McpListItem&)>;

/// How one MCP task runs (a tools/call of an `async` tool that a client offering
/// the 2026-07-28 Tasks extension made), as the host that embeds flAPI wants it
/// (flapi::Embedder::Options::mcp_task_hooks). Both members may be empty.
struct McpTaskHooks {
    /// Runs on the task's worker thread in place of the tool call, with the
    /// task's id. `run` is the tool call: it returns the result envelope (what a
    /// synchronous tools/call answers with). Call it at most once, on this
    /// thread, and return what it returns, or throw (the task then fails with
    /// the exception's text). Empty: flAPI calls `run` itself.
    std::function<std::string(const std::string& task_id, const std::function<std::string()>& run)> around;
    /// Asked when tasks/cancel cancels the task while its work runs (not while
    /// it waits in the queue, and not at shutdown), with the task's id, on the
    /// thread that cancels, before flAPI interrupts the task's query. A
    /// non-empty answer becomes the task's `statusMessage`, in the tasks/cancel
    /// answer and in tasks/get from then on: why it does not stop at once, for
    /// instance. It may run while `around` runs: it must be
    /// thread-safe against it. An exception counts as an empty answer (logged).
    std::function<std::string(const std::string& task_id)> on_cancel;
};

/// Asked on the request thread of a tools/call that becomes a task, after the
/// host's authorize_mcp_call allowed it and before the task is queued, with the
/// tool's name and the caller (the task's owner, as tasks/get checks it). What
/// the host knows about the call on that thread (a thread-local its authorizer
/// set, say) it captures in the hooks it returns. An exception refuses the call
/// with -32603 "Internal error: the host could not start the task" (its text is
/// logged, not sent) and no task is created.
using McpTaskHooksFactory = std::function<McpTaskHooks(const std::string& tool_name, const std::string& principal)>;

/// Outcome of an MCP call reported to flapi::Embedder::Options::mcp_call_finished.
enum class McpCallOutcome { Ok, Error };

/// Notified once per MCP call after the response is built, when the host's
/// authorize_mcp_call allowed the call (or was unset) and the method is one
/// that authorize_mcp_call covers (not listing or negotiation). Never fires
/// when authorize_mcp_call refused or threw, or when MCP authentication
/// rejected the request with 401.
///
/// Runs on flAPI's request threads, concurrently: it must be thread-safe. An
/// exception is caught and logged and never alters or breaks the client
/// response.
using McpCallFinished = std::function<void(const McpCall& call,
                                           McpCallOutcome outcome,
                                           const std::string& error_text,
                                           std::int64_t rows,
                                           std::int64_t duration_ms)>;

/// Notified when MCP protocol authentication fails and flAPI answers HTTP 401
/// (on `initialize` or any authenticated MCP method). `reason` classifies the
/// failure (e.g. "missing_token", "token_expired", "unknown_issuer",
/// "invalid_token", "invalid_credentials"); `issuer_if_known` is the
/// unverified JWT `iss` claim when present, else the configured OIDC issuer
/// URL when OIDC is configured, else empty.
///
/// Runs on flAPI's request threads, concurrently: it must be thread-safe. An
/// exception is caught and logged and never alters or breaks the 401 response.
using McpAuthFailed = std::function<void(const crow::request& http_request,
                                         const std::string& reason,
                                         const std::string& issuer_if_known)>;

/// Descriptor for a host-provided MCP App (`ui://...`) listed by `resources/list`.
struct HostMcpUiApp {
    std::string uri;
    std::string name;
    std::string description;
    std::string mime_type = "text/html;profile=mcp-app";
};

/// Payload returned by the host for a `resources/read` of a host-provided `ui://...` app.
struct HostMcpUiResource {
    std::string uri;
    std::string mime_type = "text/html;profile=mcp-app";
    std::string html;
    /// Optional CSP `connect-src` override (e.g. `"'none'"` for fully sandboxed apps).
    std::optional<std::string> csp_connect_src;
};

using McpUiAppsProvider = std::function<std::vector<HostMcpUiApp>()>;
using McpUiResourceProvider = std::function<std::optional<HostMcpUiResource>(const std::string& uri,
                                                                             const crow::request& http_request)>;
using McpToolUiUriResolver = std::function<std::optional<std::string>(const EndpointConfig& endpoint)>;

}  // namespace flapi
