#pragma once

#include <crow.h>

#include <functional>
#include <optional>
#include <string>

namespace flapi {

/// An MCP request that runs something: tools/call, resources/read or
/// prompts/get. A host program embedding flAPI (flapi::Embedder) is asked about
/// each one before flAPI resolves or runs it.
struct McpCall {
    /// "tools/call", "resources/read" or "prompts/get".
    std::string method;
    /// The tool or prompt name, or the resource URI, as the client sent it.
    /// Empty when the request has none, or not as a string.
    std::string name;
    /// The HTTP request carrying the call (headers, remote address).
    const crow::request& http_request;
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

/// nullopt lets the call go on to flAPI's own checks; a refusal ends it. Runs on
/// flAPI's request threads, concurrently: it must be thread-safe. An exception
/// refuses the call with -32603; its text is logged, not sent.
using McpCallAuthorizer = std::function<std::optional<McpCallRefusal>(const McpCall&)>;

}  // namespace flapi
