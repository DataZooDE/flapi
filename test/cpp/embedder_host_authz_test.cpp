// flapi::Embedder::Options::host_authorizes_mcp_calls: the host's
// authorize_mcp_call is the only authorization of MCP calls.
//
// A host such as erpl-gateway admits callers by its own rules (issuer#subject,
// say, not roles). Without the option flAPI applies its per-endpoint
// `allowed-roles` check after the host said yes, so the host has to bake roles
// into every endpoint file and a caller it admitted is still refused with
// flAPI's text. With the option the host decides alone; flAPI's MCP
// authentication (who the caller is) still runs. Every test runs a real
// Embedder and talks to it over real HTTP.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "duckdb.hpp"
#include "embedder.hpp"
#include "http_client.hpp"
#include "test_utils.hpp"

using namespace flapi;
using flapi::test::TempTestConfig;
using Catch::Matchers::ContainsSubstring;

namespace {

int freePort() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
    socklen_t len = sizeof(addr);
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    const int port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

// alice has the admin role, bob only analyst; carol has no role at all.
const char* kConfig = R"(
project-name: embed-host-authz-test
template:
  path: ./sqls
connections:
  host:
    properties: {}
duckdb:
  default-extensions: []
mcp:
  enabled: true
  auth:
    enabled: true
    type: basic
    users:
      - username: alice
        password: alice-pw
        roles: [admin]
      - username: bob
        password: bob-pw
        roles: [analyst]
      - username: carol
        password: carol-pw
)";

std::map<std::string, std::string> basic(const std::string& user, const std::string& password) {
    return {{"Authorization", "Basic " + crow::utility::base64encode(user + ":" + password, user.size() + 1 + password.size())}};
}

const auto kAlice = basic("alice", "alice-pw");
const auto kBob = basic("bob", "bob-pw");
const auto kCarol = basic("carol", "carol-pw");

struct Fixture {
    TempTestConfig config{kConfig, "flapi_embed_host_authz"};
    Fixture() {
        // Gated to admin; answers with the caller flAPI authenticated.
        config.writeSqlTemplate("whoami.sql", "SELECT '{{{ auth.username }}}' AS who");
        config.writeEndpoint("admin_tool.yaml",
                             "mcp-tool:\n  name: admin_tool\n  description: Admin only\n  allowed-roles: [admin]\n"
                             "template-source: whoami.sql\nconnection:\n  - host\n");
        // No allowed-roles: flAPI refuses everyone while mcp.auth is on.
        config.writeEndpoint("unroled_tool.yaml",
                             "mcp-tool:\n  name: unroled_tool\n  description: No roles configured\n"
                             "template-source: whoami.sql\nconnection:\n  - host\n");
        // Gated to admin and run as an MCP task for a client that can poll.
        config.writeEndpoint("async_admin.yaml",
                             "mcp-tool:\n  name: async_admin\n  description: Admin only, as a task\n"
                             "  allowed-roles: [admin]\n  async: true\n"
                             "template-source: whoami.sql\nconnection:\n  - host\n");
        config.writeSqlTemplate("report.sql", "SELECT 'report-row' AS line");
        config.writeEndpoint("admin_resource.yaml",
                             "template-source: report.sql\nconnection: [host]\n"
                             "mcp-resource:\n  name: admin_report\n  description: Admin only\n"
                             "  mime-type: application/json\n  allowed-roles: [admin]\n");
        config.writeEndpoint("admin_prompt.yaml",
                             "mcp-prompt:\n  name: admin_prompt\n  description: Admin only\n"
                             "  template: \"Hello {{name}}\"\n  arguments: [name]\n  allowed-roles: [admin]\n");
    }
};

struct Reply {
    int status = 0;
    std::string body;
    crow::json::rvalue json;
    bool hasError() const { return json && json.has("error"); }
    std::string errorMessage() const { return hasError() ? std::string(json["error"]["message"].s()) : ""; }
    bool toolFailed() const {
        return hasError() || (json && json.has("result") && json["result"].has("isError") && json["result"]["isError"].b());
    }
};

struct Served {
    duckdb::DuckDB db{nullptr};
    std::unique_ptr<Embedder> embedder;
    std::thread server;
    std::string base;

    Served(const std::string& config_file, Embedder::Options options) {
        options.config_file = config_file;
        options.port = freePort();
        options.host = "127.0.0.1";
        options.persist_mcp_tasks = false;
        options.load_cloud_credentials = false;
        base = "http://127.0.0.1:" + std::to_string(options.port);
        embedder = std::make_unique<Embedder>(db, options);
        server = std::thread([this] { embedder->serve(); });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (std::chrono::steady_clock::now() < deadline) {
            if (auto r = HTTPClient::post_json(base + "/mcp/jsonrpc", R"({"jsonrpc":"2.0","id":0,"method":"ping"})", kAlice);
                r && r->status_code == 200) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        FAIL("the embedded server did not come up");
    }

    ~Served() {
        embedder->stop();
        server.join();
        embedder.reset();
    }

    Reply rpc(const std::string& method, const std::string& params_json,
              const std::map<std::string, std::string>& headers) const {
        const auto r = HTTPClient::post_json(
            base + "/mcp/jsonrpc", R"({"jsonrpc":"2.0","id":1,"method":")" + method + R"(","params":)" + params_json + "}",
            headers);
        REQUIRE(r);
        Reply reply;
        reply.status = r->status_code;
        reply.body = r->body;
        reply.json = crow::json::load(r->body);
        return reply;
    }

    Reply callTool(const std::string& tool, const std::map<std::string, std::string>& headers) const {
        return rpc("tools/call", R"({"name":")" + tool + R"(","arguments":{}})", headers);
    }

    // A 2026-07-28 client that declared the tasks extension.
    Reply modern(const std::string& method, const std::string& name, const std::string& params_without_meta,
                 std::map<std::string, std::string> headers) const {
        headers["MCP-Protocol-Version"] = "2026-07-28";
        headers["Mcp-Method"] = method;
        if (!name.empty()) {
            headers["Mcp-Name"] = name;
        }
        const std::string meta =
            R"("_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28",)"
            R"("io.modelcontextprotocol/clientCapabilities":{"extensions":{"io.modelcontextprotocol/tasks":{}}}})";
        return rpc(method, "{" + params_without_meta + (params_without_meta.empty() ? "" : ",") + meta + "}", headers);
    }

    // Runs `tool` as a task and polls it; the finished task's result, or the
    // reply that refused it.
    Reply callToolAsTask(const std::string& tool, const std::map<std::string, std::string>& headers) const {
        auto submitted = modern("tools/call", tool, R"("name":")" + tool + R"(","arguments":{})", headers);
        if (submitted.hasError() || !submitted.json || !submitted.json.has("result") ||
            !submitted.json["result"].has("task")) {
            return submitted;
        }
        const std::string task_id = submitted.json["result"]["task"]["taskId"].s();
        for (int i = 0; i < 100; ++i) {
            auto polled = modern("tasks/get", "", R"("taskId":")" + task_id + R"(")", headers);
            if (polled.hasError() || !polled.json || std::string(polled.json["result"]["task"]["status"].s()) != "working") {
                return polled;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        FAIL("the task did not finish");
        return submitted;
    }
};

// Admits callers by subject, the way a host that keys on issuer#subject does.
struct SubjectAuthorizer {
    std::vector<std::string> admitted;
    std::mutex mutex;
    std::vector<std::string> asked;   // "<method> <name> <subject>"

    McpCallAuthorizer make() {
        return [this](const McpCall& call) -> std::optional<McpCallRefusal> {
            {
                std::lock_guard<std::mutex> lock(mutex);
                asked.push_back(call.method + " " + call.name + " " + call.principal.subject);
            }
            for (const auto& subject : admitted) {
                if (call.principal.authenticated && call.principal.subject == subject) {
                    return std::nullopt;
                }
            }
            McpCallRefusal refusal;
            refusal.code = -32042;
            refusal.message = "HOST-403 " + call.principal.subject + " may not " + call.method + " " + call.name;
            refusal.data_json = R"({"reason":"not admitted"})";
            return refusal;
        };
    }
};

}  // namespace

TEST_CASE("by default flAPI's allowed-roles check still runs after the host said yes",
          "[embedder][mcp_authz]") {
    Fixture fx;
    SubjectAuthorizer host;
    host.admitted = {"alice", "bob", "carol"};
    Embedder::Options options;
    options.authorize_mcp_call = host.make();
    REQUIRE_FALSE(options.host_authorizes_mcp_calls);   // the default
    Served served(fx.config.configPath(), options);

    SECTION("a caller with the role runs the tool") {
        const auto reply = served.callTool("admin_tool", kAlice);
        INFO(reply.body);
        CHECK(reply.status == 200);
        CHECK_FALSE(reply.toolFailed());
        CHECK_THAT(reply.body, ContainsSubstring("alice"));
    }
    SECTION("a caller the host admits but without the role is refused by flAPI") {
        const auto reply = served.callTool("admin_tool", kBob);
        INFO(reply.body);
        CHECK(reply.status == 403);
        CHECK_THAT(reply.errorMessage(), ContainsSubstring("Permission denied"));
        CHECK_THAT(reply.errorMessage(), ContainsSubstring("requires one of [admin]"));
        // The host was asked first and said yes.
        std::lock_guard<std::mutex> lock(host.mutex);
        CHECK(host.asked == std::vector<std::string>{"tools/call admin_tool bob"});
    }
    SECTION("a tool without allowed-roles is refused while mcp.auth is on") {
        const auto reply = served.callTool("unroled_tool", kAlice);
        INFO(reply.body);
        CHECK(reply.status == 403);
        CHECK_THAT(reply.errorMessage(), ContainsSubstring("has no allowed-roles configured"));
    }
    SECTION("a task keeps its role check") {
        const auto reply = served.callToolAsTask("async_admin", kBob);
        INFO(reply.body);
        CHECK(reply.status == 403);
        CHECK_THAT(reply.errorMessage(), ContainsSubstring("requires one of [admin]"));
    }
    SECTION("resources and prompts keep their role checks") {
        const auto resource = served.rpc("resources/read", R"({"uri":"flapi://admin_report"})", kBob);
        INFO(resource.body);
        CHECK(resource.status == 403);
        CHECK_THAT(resource.errorMessage(), ContainsSubstring("requires one of [admin]"));
        const auto prompt = served.rpc("prompts/get", R"({"name":"admin_prompt","arguments":{"name":"x"}})", kBob);
        INFO(prompt.body);
        CHECK(prompt.status == 403);
        CHECK_THAT(prompt.errorMessage(), ContainsSubstring("requires one of [admin]"));
    }
}

TEST_CASE("host_authorizes_mcp_calls makes the host's authorizer the only authorization",
          "[embedder][mcp_authz]") {
    Fixture fx;
    SubjectAuthorizer host;
    host.admitted = {"bob", "carol"};   // admitted by subject, whatever their roles
    Embedder::Options options;
    options.authorize_mcp_call = host.make();
    options.host_authorizes_mcp_calls = true;
    Served served(fx.config.configPath(), options);

    SECTION("a caller the host admits runs a tool whose allowed-roles they lack") {
        const auto reply = served.callTool("admin_tool", kBob);
        INFO(reply.body);
        CHECK(reply.status == 200);
        CHECK_FALSE(reply.toolFailed());
        // Authentication still ran: the template saw the caller.
        CHECK_THAT(reply.body, ContainsSubstring("bob"));
        std::lock_guard<std::mutex> lock(host.mutex);
        CHECK(host.asked == std::vector<std::string>{"tools/call admin_tool bob"});
    }
    SECTION("a caller with no role at all runs a tool without allowed-roles") {
        const auto reply = served.callTool("unroled_tool", kCarol);
        INFO(reply.body);
        CHECK(reply.status == 200);
        CHECK_FALSE(reply.toolFailed());
        CHECK_THAT(reply.body, ContainsSubstring("carol"));
    }
    SECTION("a task the host admits runs without the role") {
        const auto reply = served.callToolAsTask("async_admin", kBob);
        INFO(reply.body);
        CHECK(reply.status == 200);
        REQUIRE_FALSE(reply.hasError());
        CHECK(std::string(reply.json["result"]["task"]["status"].s()) == "completed");
        CHECK_THAT(reply.body, ContainsSubstring("bob"));
    }
    SECTION("resources and prompts follow the host too") {
        const auto resource = served.rpc("resources/read", R"({"uri":"flapi://admin_report"})", kBob);
        INFO(resource.body);
        CHECK(resource.status == 200);
        CHECK_FALSE(resource.hasError());
        CHECK_THAT(resource.body, ContainsSubstring("report-row"));
        const auto prompt = served.rpc("prompts/get", R"({"name":"admin_prompt","arguments":{"name":"x"}})", kBob);
        INFO(prompt.body);
        CHECK(prompt.status == 200);
        CHECK_FALSE(prompt.hasError());
        CHECK_THAT(prompt.body, ContainsSubstring("Hello x"));
    }
    SECTION("a caller the host refuses gets the host's error, even one flAPI's roles would admit") {
        const auto reply = served.callTool("admin_tool", kAlice);   // alice HAS the admin role
        INFO(reply.body);
        REQUIRE(reply.hasError());
        CHECK(reply.json["error"]["code"].i() == -32042);
        CHECK(reply.errorMessage() == "HOST-403 alice may not tools/call admin_tool");
        CHECK(std::string(reply.json["error"]["data"]["reason"].s()) == "not admitted");
        CHECK_THAT(reply.body, !ContainsSubstring("allowed-roles"));
        CHECK_THAT(reply.body, !ContainsSubstring("admin-result"));
    }
    SECTION("authentication is unchanged: a caller without credentials never reaches the host") {
        const auto reply = served.callTool("admin_tool", {});
        INFO(reply.body);
        CHECK(reply.status == 401);
        CHECK(reply.hasError());
        std::lock_guard<std::mutex> lock(host.mutex);
        CHECK(host.asked.empty());
    }
    SECTION("wrong credentials are refused by authentication, not admitted by subject") {
        const auto reply = served.callTool("admin_tool", basic("bob", "wrong"));
        INFO(reply.body);
        CHECK(reply.status == 401);
        std::lock_guard<std::mutex> lock(host.mutex);
        CHECK(host.asked.empty());
    }
}

TEST_CASE("host_authorizes_mcp_calls without authorize_mcp_call is refused at construction",
          "[embedder][mcp_authz]") {
    Fixture fx;
    duckdb::DuckDB db(nullptr);
    Embedder::Options options;
    options.config_file = fx.config.configPath();
    options.port = freePort();
    options.host = "127.0.0.1";
    options.persist_mcp_tasks = false;
    options.load_cloud_credentials = false;
    options.host_authorizes_mcp_calls = true;

    try {
        Embedder embedder(db, options);
        FAIL("the Embedder was constructed with no authorization of MCP calls at all");
    } catch (const std::invalid_argument& e) {
        CHECK_THAT(std::string(e.what()), ContainsSubstring("host_authorizes_mcp_calls"));
        CHECK_THAT(std::string(e.what()), ContainsSubstring("authorize_mcp_call"));
    }

    // The refusal left no Embedder behind: the next one may be built.
    options.authorize_mcp_call = [](const McpCall&) -> std::optional<McpCallRefusal> { return std::nullopt; };
    CHECK_NOTHROW(Embedder(db, options));
}

TEST_CASE("an Embedder stopped right after it came up does not take its host down", "[embedder][mcp_authz]") {
    // Crow's first tick (50 ms after the bind) announced the server with
    // app.port(); a stop() before it closed the acceptor and that call threw on
    // Crow's io thread: std::terminate in the host. Found by the tests above.
    Fixture fx;
    Embedder::Options options;
    options.authorize_mcp_call = [](const McpCall&) -> std::optional<McpCallRefusal> { return std::nullopt; };
    for (int i = 0; i < 20; ++i) {
        Served served(fx.config.configPath(), options);
    }
    SUCCEED("twenty Embedders came up and stopped at once");
}

TEST_CASE("public_tool_error lets the host explain a failed tool call", "[embedder][mcp_tool_error]") {
    // A host whose tools fail for reasons the caller can act on (erpl-gateway:
    // "GW-S120 sap_unavailable: SAP is unavailable ...") needs that line to
    // reach the caller; flAPI otherwise answers a generic line with the request id.
    Fixture fx;
    fx.config.writeSqlTemplate("fails.sql", "SELECT error('HOST-503 backend down: try later - see /healthz')");
    fx.config.writeEndpoint("failing_tool.yaml",
                            "mcp-tool:\n  name: failing_tool\n  description: Always fails\n  allowed-roles: [admin]\n"
                            "template-source: fails.sql\nconnection:\n  - host\n");
    fx.config.writeEndpoint("async_failing.yaml",
                            "mcp-tool:\n  name: async_failing\n  description: Always fails, as a task\n"
                            "  allowed-roles: [admin]\n  async: true\n"
                            "template-source: fails.sql\nconnection:\n  - host\n");
    auto text_of = [](const Reply& r) { return r.body; };

    SECTION("without the callback the caller gets the generic line") {
        Served served(fx.config.configPath(), {});
        const auto r = served.callTool("failing_tool", kAlice);
        CHECK(r.toolFailed());
        CHECK_THAT(text_of(r), ContainsSubstring("Tool execution failed on the server"));
        CHECK_THAT(text_of(r), !ContainsSubstring("HOST-503"));
    }

    SECTION("the host's answer replaces the generic line; an empty answer keeps it") {
        std::mutex mutex;
        std::vector<std::string> asked;
        Embedder::Options options;
        options.public_tool_error = [&](const std::string& tool, const std::string& error) -> std::string {
            {
                std::lock_guard<std::mutex> lock(mutex);
                asked.push_back(tool);
            }
            const auto at = error.find("HOST-503");
            if (at == std::string::npos) {
                return "";
            }
            if (tool == "async_failing") {
                throw std::runtime_error("a throwing host counts as no answer");
            }
            return error.substr(at, error.find('\n', at) - at);
        };
        Served served(fx.config.configPath(), options);
        const auto r = served.callTool("failing_tool", kAlice);
        CHECK(r.toolFailed());
        CHECK_THAT(text_of(r), ContainsSubstring("HOST-503 backend down: try later - see /healthz"));
        CHECK_THAT(text_of(r), !ContainsSubstring("Tool execution failed on the server"));

        const auto t = served.callToolAsTask("async_failing", kAlice);
        CHECK_THAT(text_of(t), !ContainsSubstring("HOST-503"));
        std::lock_guard<std::mutex> lock(mutex);
        CHECK(asked.size() >= 2);
    }
}
