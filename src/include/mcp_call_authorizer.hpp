#pragma once

#include <crow.h>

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

}  // namespace flapi
