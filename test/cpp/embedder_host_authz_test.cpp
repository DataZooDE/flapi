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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <jwt-cpp/jwt.h>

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
    int port = 0;

    Served(const std::string& config_file, Embedder::Options options) {
        options.config_file = config_file;
        options.port = freePort();
        port = options.port;
        options.host = "127.0.0.1";
        options.persist_mcp_tasks = false;
        options.load_cloud_credentials = false;
        base = "http://127.0.0.1:" + std::to_string(options.port);
        embedder = std::make_unique<Embedder>(db, options);
        server = std::thread([this] { embedder->serve(); });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (std::chrono::steady_clock::now() < deadline) {
            if (auto r = HTTPClient::get(base + "/health");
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

// flapi::Embedder::Options::mcp_list_filter: the host decides, per caller,
// which tools, resources and prompts a listing shows.
namespace {

// The names a list reply carries under `key` ("tools", "resources",
// "resourceTemplates", "prompts"), read from `field` ("name" or "uri").
std::vector<std::string> listed(const Reply& reply, const char* key, const char* field = "name") {
    std::vector<std::string> names;
    if (!reply.json || !reply.json.has("result") || !reply.json["result"].has(key)) {
        return names;
    }
    for (const auto& item : reply.json["result"][key]) {
        names.push_back(item[field].s());
    }
    return names;
}

bool contains(const std::vector<std::string>& names, const std::string& name) {
    return std::find(names.begin(), names.end(), name) != names.end();
}

// Hides admin_* items from everyone but alice and records what it was asked.
struct AdminOnlyFilter {
    std::mutex mutex;
    std::vector<std::string> asked;   // "<kind> <method> <name> <subject> <has endpoint>"

    McpListFilter make() {
        return [this](const McpListItem& item) {
            const char* kind = item.kind == McpListItem::Kind::Tool       ? "tool"
                               : item.kind == McpListItem::Kind::Resource ? "resource"
                                                                          : "prompt";
            {
                std::lock_guard<std::mutex> lock(mutex);
                asked.push_back(std::string(kind) + " " + item.method + " " + item.name + " " + item.principal.subject +
                                " " + (item.endpoint ? "endpoint" : "none"));
            }
            const bool admin_item = item.name.find("admin") != std::string::npos;
            return !admin_item || item.principal.subject == "alice";
        };
    }
    bool wasAsked(const std::string& line) {
        std::lock_guard<std::mutex> lock(mutex);
        return std::find(asked.begin(), asked.end(), line) != asked.end();
    }
};

// A fixture with a uri-templated resource on top, for resources/templates/list.
void addTemplatedResource(Fixture& fx) {
    fx.config.writeEndpoint("admin_templated.yaml",
                            "template-source: report.sql\nconnection: [host]\n"
                            "mcp-resource:\n  name: admin_by_id\n  description: Admin only, by id\n"
                            "  mime-type: application/json\n  uri-template: \"flapi://admin_by_id/{id}\"\n"
                            "  allowed-roles: [admin]\n");
    fx.config.writeEndpoint("open_resource.yaml",
                            "template-source: report.sql\nconnection: [host]\n"
                            "mcp-resource:\n  name: open_report\n  description: For everyone\n"
                            "  mime-type: application/json\n  allowed-roles: [admin, analyst]\n");
}

}  // namespace

TEST_CASE("mcp_list_filter hides a tool from one caller and shows it to another", "[embedder][mcp_list_filter]") {
    Fixture fx;
    AdminOnlyFilter filter;
    Embedder::Options options;
    options.mcp_list_filter = filter.make();
    Served served(fx.config.configPath(), options);

    const auto for_alice = listed(served.rpc("tools/list", "{}", kAlice), "tools");
    const auto for_bob = listed(served.rpc("tools/list", "{}", kBob), "tools");
    INFO("alice: " << for_alice.size() << " tools, bob: " << for_bob.size() << " tools");
    CHECK(contains(for_alice, "admin_tool"));
    CHECK(contains(for_alice, "unroled_tool"));
    CHECK_FALSE(contains(for_bob, "admin_tool"));
    CHECK_FALSE(contains(for_bob, "async_admin"));
    CHECK(contains(for_bob, "unroled_tool"));
    // The filter saw the caller flAPI authenticated, the kind and the endpoint.
    CHECK(filter.wasAsked("tool tools/list admin_tool bob endpoint"));
    CHECK(filter.wasAsked("tool tools/list admin_tool alice endpoint"));

    SECTION("the modern transport is filtered too") {
        const auto modern = listed(served.modern("tools/list", "", "", kBob), "tools");
        CHECK_FALSE(modern.empty());
        CHECK_FALSE(contains(modern, "admin_tool"));
    }
    SECTION("the filter only shapes listings: a call on a hidden tool still meets the call checks") {
        // bob lacks the admin role: flAPI's own check refuses, not the filter.
        const auto refused = served.callTool("admin_tool", kBob);
        CHECK(refused.status == 403);
        CHECK_THAT(refused.errorMessage(), ContainsSubstring("requires one of [admin]"));
        // The filter is not asked about calls.
        std::lock_guard<std::mutex> lock(filter.mutex);
        for (const auto& line : filter.asked) {
            CHECK_THAT(line, !ContainsSubstring("tools/call"));
        }
    }
}

TEST_CASE("mcp_list_filter filters resources, resource templates and prompts", "[embedder][mcp_list_filter]") {
    Fixture fx;
    addTemplatedResource(fx);
    AdminOnlyFilter filter;
    Embedder::Options options;
    options.mcp_list_filter = filter.make();
    Served served(fx.config.configPath(), options);

    const auto alice_resources = listed(served.rpc("resources/list", "{}", kAlice), "resources", "uri");
    const auto bob_resources = listed(served.rpc("resources/list", "{}", kBob), "resources", "uri");
    CHECK(contains(alice_resources, "flapi://admin_report"));
    CHECK(contains(alice_resources, "flapi://open_report"));
    CHECK_FALSE(contains(bob_resources, "flapi://admin_report"));
    CHECK(contains(bob_resources, "flapi://open_report"));
    // A resource is named by the URI a resources/read would send.
    CHECK(filter.wasAsked("resource resources/list flapi://admin_report bob endpoint"));

    const auto alice_templates = listed(served.rpc("resources/templates/list", "{}", kAlice), "resourceTemplates");
    const auto bob_templates = listed(served.rpc("resources/templates/list", "{}", kBob), "resourceTemplates");
    CHECK(contains(alice_templates, "admin_by_id"));
    CHECK_FALSE(contains(bob_templates, "admin_by_id"));
    CHECK(filter.wasAsked("resource resources/templates/list flapi://admin_by_id/{id} bob endpoint"));

    const auto alice_prompts = listed(served.rpc("prompts/list", "{}", kAlice), "prompts");
    const auto bob_prompts = listed(served.rpc("prompts/list", "{}", kBob), "prompts");
    CHECK(contains(alice_prompts, "admin_prompt"));
    CHECK_FALSE(contains(bob_prompts, "admin_prompt"));
    CHECK(filter.wasAsked("prompt prompts/list admin_prompt bob endpoint"));
}

TEST_CASE("a throwing mcp_list_filter hides the item", "[embedder][mcp_list_filter]") {
    Fixture fx;
    Embedder::Options options;
    options.mcp_list_filter = [](const McpListItem& item) -> bool {
        if (item.name == "admin_tool" || item.name == "admin_prompt" || item.name == "flapi://admin_report") {
            throw std::runtime_error("the host's policy store is down");
        }
        return true;
    };
    Served served(fx.config.configPath(), options);

    const auto tools = served.rpc("tools/list", "{}", kAlice);
    INFO(tools.body);
    CHECK_FALSE(tools.hasError());
    CHECK_FALSE(contains(listed(tools, "tools"), "admin_tool"));
    CHECK(contains(listed(tools, "tools"), "unroled_tool"));
    CHECK_THAT(tools.body, !ContainsSubstring("policy store"));
    CHECK_FALSE(contains(listed(served.rpc("resources/list", "{}", kAlice), "resources", "uri"), "flapi://admin_report"));
    CHECK_FALSE(contains(listed(served.rpc("prompts/list", "{}", kAlice), "prompts"), "admin_prompt"));
}

TEST_CASE("without mcp_list_filter every caller sees every item", "[embedder][mcp_list_filter]") {
    Fixture fx;
    Served served(fx.config.configPath(), {});
    for (const auto& who : {kAlice, kBob, kCarol}) {
        const auto tools = listed(served.rpc("tools/list", "{}", who), "tools");
        CHECK(contains(tools, "admin_tool"));
        CHECK(contains(tools, "unroled_tool"));
        CHECK(contains(tools, "async_admin"));
        CHECK(contains(listed(served.rpc("resources/list", "{}", who), "resources", "uri"), "flapi://admin_report"));
        CHECK(contains(listed(served.rpc("prompts/list", "{}", who), "prompts"), "admin_prompt"));
    }
}

TEST_CASE("paginated listings page over the filtered items", "[embedder][mcp_list_filter]") {
    // page-size 1: every page holds one item. Pages are cut from what the
    // filter lets through, so bob's pages never hold a hidden tool and the
    // page count does not leak how many there are.
    std::string config = kConfig;
    config.replace(config.find("  enabled: true\n"), std::string("  enabled: true\n").size(),
                   "  enabled: true\n  page-size: 1\n");
    TempTestConfig paged{config, "flapi_embed_list_filter_paged"};
    paged.writeSqlTemplate("whoami.sql", "SELECT 1 AS one");
    for (const char* name : {"admin_a", "open_b", "admin_c", "open_d", "admin_e"}) {
        paged.writeEndpoint(std::string(name) + ".yaml",
                            std::string("mcp-tool:\n  name: ") + name + "\n  description: t\n  allowed-roles: [admin]\n"
                                "template-source: whoami.sql\nconnection:\n  - host\n");
    }
    AdminOnlyFilter filter;
    Embedder::Options options;
    options.mcp_list_filter = filter.make();
    Served served(paged.configPath(), options);

    auto walk = [&](const std::map<std::string, std::string>& who) {
        std::vector<std::string> all;
        std::string cursor;
        for (int page = 0; page < 20; ++page) {
            const auto reply = served.rpc("tools/list", cursor.empty() ? "{}" : R"({"cursor":")" + cursor + R"("})", who);
            INFO(reply.body);
            REQUIRE_FALSE(reply.hasError());
            const auto names = listed(reply, "tools");
            CHECK(names.size() == 1);
            all.insert(all.end(), names.begin(), names.end());
            if (!reply.json["result"].has("nextCursor")) {
                return all;
            }
            cursor = reply.json["result"]["nextCursor"].s();
        }
        FAIL("the pages did not end");
        return all;
    };
    auto bob = walk(kBob);
    std::sort(bob.begin(), bob.end());
    CHECK(bob == std::vector<std::string>{"open_b", "open_d"});
    auto alice = walk(kAlice);
    std::sort(alice.begin(), alice.end());
    CHECK(alice == std::vector<std::string>{"admin_a", "admin_c", "admin_e", "open_b", "open_d"});
}

// flapi::Embedder::Options::mcp_task_hooks: the host runs each MCP task inside
// its own code on the worker thread, with what its authorizer learnt on the
// request thread, and explains a cancel that cannot stop the work at once.
namespace {

thread_local std::string t_admitted;   // what the host's authorizer knows, on its thread

struct TaskHost {
    std::mutex mutex;
    std::vector<std::string> made;     // "<tool> <principal> <admitted on the request thread>"
    std::vector<std::string> ran;      // "<task id> <admitted on the worker thread> <same thread as the request?>"
    std::vector<std::string> cancels;  // task ids
    std::thread::id request_thread;

    McpCallAuthorizer authorizer() {
        return [this](const McpCall& call) -> std::optional<McpCallRefusal> {
            t_admitted = call.method + ":" + call.name;
            std::lock_guard<std::mutex> lock(mutex);
            request_thread = std::this_thread::get_id();
            return std::nullopt;
        };
    }
    McpTaskHooksFactory hooks(std::string cancel_answer) {
        return [this, cancel_answer](const std::string& tool, const std::string& principal) {
            if (tool == "async_refused_by_host") {
                throw std::runtime_error("no task for this one");
            }
            const auto admitted = t_admitted;   // captured on the request thread
            {
                std::lock_guard<std::mutex> lock(mutex);
                made.push_back(tool + " " + principal + " " + admitted);
            }
            McpTaskHooks h;
            h.around = [this, admitted](const std::string& task_id, const std::function<std::string()>& run) {
                t_admitted = admitted;
                const bool other_thread = std::this_thread::get_id() != request_thread;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    ran.push_back(task_id + " " + t_admitted + " " + (other_thread ? "worker" : "request"));
                }
                auto out = run();
                t_admitted.clear();
                return out;
            };
            h.on_cancel = [this, cancel_answer](const std::string& task_id) {
                std::lock_guard<std::mutex> lock(mutex);
                cancels.push_back(task_id);
                return cancel_answer;
            };
            return h;
        };
    }
};

void addSlowTask(Fixture& fx) {
    fx.config.writeSqlTemplate("slow.sql", "SELECT count(*) AS n FROM range(100000000000)");
    fx.config.writeEndpoint("async_slow.yaml",
                            "mcp-tool:\n  name: async_slow\n  description: Runs for minutes, as a task\n"
                            "  allowed-roles: [admin]\n  async: true\n"
                            "template-source: slow.sql\nconnection:\n  - host\n");
    fx.config.writeEndpoint("async_refused_by_host.yaml",
                            "mcp-tool:\n  name: async_refused_by_host\n  description: The host starts no task\n"
                            "  allowed-roles: [admin]\n  async: true\n"
                            "template-source: whoami.sql\nconnection:\n  - host\n");
}

}  // namespace

TEST_CASE("mcp_task_hooks runs a task inside the host's code on the worker thread", "[embedder][mcp_task_hooks]") {
    Fixture fx;
    addSlowTask(fx);
    TaskHost host;
    Embedder::Options options;
    options.authorize_mcp_call = host.authorizer();
    options.mcp_task_hooks = host.hooks("");
    Served served(fx.config.configPath(), options);

    const auto submitted = served.modern("tools/call", "async_admin", R"("name":"async_admin","arguments":{})", kAlice);
    INFO(submitted.body);
    REQUIRE(submitted.json["result"].has("task"));
    const std::string task_id = submitted.json["result"]["task"]["taskId"].s();
    const auto done = served.callToolAsTask("async_admin", kAlice);
    INFO(done.body);
    CHECK(std::string(done.json["result"]["task"]["status"].s()) == "completed");
    CHECK_THAT(done.body, ContainsSubstring("alice"));

    std::lock_guard<std::mutex> lock(host.mutex);
    REQUIRE(host.made.size() == 2);
    CHECK(host.made[0] == "async_admin alice tools/call:async_admin");
    REQUIRE(host.ran.size() == 2);
    CHECK(std::find(host.ran.begin(), host.ran.end(), task_id + " tools/call:async_admin worker") != host.ran.end());
    CHECK(host.cancels.empty());
}

TEST_CASE("mcp_task_hooks: on_cancel's answer is the task's statusMessage", "[embedder][mcp_task_hooks]") {
    Fixture fx;
    addSlowTask(fx);
    TaskHost host;
    Embedder::Options options;
    options.authorize_mcp_call = host.authorizer();

    auto start = [&](Served& served) {
        const auto submitted = served.modern("tools/call", "async_slow", R"("name":"async_slow","arguments":{})", kAlice);
        INFO(submitted.body);
        REQUIRE(submitted.json["result"].has("task"));
        const std::string id = submitted.json["result"]["task"]["taskId"].s();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));   // its query runs
        return id;
    };
    auto until_ended = [](Served& served, const std::string& id) {
        for (int i = 0; i < 200; ++i) {
            auto polled = served.modern("tasks/get", id, R"("taskId":")" + id + R"(")", kAlice);
            if (std::string(polled.json["result"]["task"]["status"].s()) != "working") {
                return polled;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        FAIL("the task did not end");
        return Reply{};
    };

    SECTION("a non-empty answer is shown by tasks/cancel and tasks/get") {
        options.mcp_task_hooks = host.hooks("HOST-202 still waiting for the backend: it ends when the backend answers");
        Served served(fx.config.configPath(), options);
        const auto id = start(served);
        const auto cancelled = served.modern("tasks/cancel", id, R"("taskId":")" + id + R"(")", kAlice);
        INFO(cancelled.body);
        CHECK(std::string(cancelled.json["result"]["status"].s()) == "cancelling");
        CHECK(std::string(cancelled.json["result"]["statusMessage"].s()) ==
              "HOST-202 still waiting for the backend: it ends when the backend answers");
        const auto ended = until_ended(served, id);
        INFO(ended.body);
        CHECK(std::string(ended.json["result"]["task"]["status"].s()) == "cancelled");
        CHECK(std::string(ended.json["result"]["task"]["statusMessage"].s()) ==
              "HOST-202 still waiting for the backend: it ends when the backend answers");
        std::lock_guard<std::mutex> lock(host.mutex);
        CHECK(host.cancels == std::vector<std::string>{id});
    }
    SECTION("an empty answer adds nothing") {
        options.mcp_task_hooks = host.hooks("");
        Served served(fx.config.configPath(), options);
        const auto id = start(served);
        const auto cancelled = served.modern("tasks/cancel", id, R"("taskId":")" + id + R"(")", kAlice);
        INFO(cancelled.body);
        CHECK_FALSE(cancelled.json["result"].has("statusMessage"));
        const auto ended = until_ended(served, id);
        CHECK(std::string(ended.json["result"]["task"]["status"].s()) == "cancelled");
        CHECK_FALSE(ended.json["result"]["task"].has("statusMessage"));
    }
}

TEST_CASE("mcp_task_hooks: a factory that throws starts no task", "[embedder][mcp_task_hooks]") {
    Fixture fx;
    addSlowTask(fx);
    TaskHost host;
    Embedder::Options options;
    options.authorize_mcp_call = host.authorizer();
    options.mcp_task_hooks = host.hooks("");
    Served served(fx.config.configPath(), options);
    const auto reply = served.modern("tools/call", "async_refused_by_host",
                                     R"("name":"async_refused_by_host","arguments":{})", kAlice);
    INFO(reply.body);
    CHECK(reply.hasError());
    CHECK(reply.errorMessage() == "Internal error: the host could not start the task");
    CHECK_THAT(reply.body, !ContainsSubstring("no task for this one"));
}

// flapi::Embedder::Options::mcp_call_finished & mcp_auth_failed (#304):
// host audit hooks for every host-allowed MCP call and every 401 auth failure.
namespace {

struct RecordedCall {
    std::string method;
    std::string name;
    std::string subject;
    bool has_endpoint = false;
    bool has_arguments = false;
    McpCallOutcome outcome = McpCallOutcome::Ok;
    std::string error_text;
    std::int64_t rows = -1;
    std::int64_t duration_ms = -1;
};

struct RecordedAuthFailure {
    std::string url;
    std::string reason;
    std::string issuer;
};

struct AuditRecorder {
    std::mutex mutex;
    std::vector<RecordedCall> calls;
    std::vector<RecordedAuthFailure> auth_failures;

    McpCallFinished onCallFinished() {
        return [this](const McpCall& call, McpCallOutcome outcome, const std::string& error_text,
                      std::int64_t rows, std::int64_t duration_ms) {
            std::lock_guard<std::mutex> lock(mutex);
            calls.push_back(RecordedCall{
                call.method,
                call.name,
                call.principal.subject,
                call.endpoint != nullptr,
                call.arguments != nullptr,
                outcome,
                error_text,
                rows,
                duration_ms,
            });
        };
    }

    McpAuthFailed onAuthFailed() {
        return [this](const crow::request& req, const std::string& reason, const std::string& issuer) {
            std::lock_guard<std::mutex> lock(mutex);
            auth_failures.push_back(RecordedAuthFailure{req.url, reason, issuer});
        };
    }

    std::vector<RecordedCall> snapshotCalls() {
        std::lock_guard<std::mutex> lock(mutex);
        return calls;
    }

    std::vector<RecordedAuthFailure> snapshotAuthFailures() {
        std::lock_guard<std::mutex> lock(mutex);
        return auth_failures;
    }
};

std::string makeHs256Jwt(const std::string& secret, const std::string& issuer, const std::string& sub,
                         std::chrono::system_clock::time_point exp) {
    return jwt::create()
        .set_issuer(issuer)
        .set_subject(sub)
        .set_issued_at(std::chrono::system_clock::now())
        .set_expires_at(exp)
        .sign(jwt::algorithm::hs256{secret});
}

}  // namespace

TEST_CASE("mcp_call_finished fires once per host-allowed MCP call with outcome, error, rows and duration",
          "[embedder][mcp_audit]") {
    Fixture fx;
    fx.config.writeSqlTemplate("rows3.sql", "SELECT * FROM (VALUES (1, 'a'), (2, 'b'), (3, 'c')) AS t(id, name)");
    fx.config.writeEndpoint("rows3.yaml",
                            "mcp-tool:\n  name: rows3\n  description: Three rows\n  allowed-roles: [admin]\n"
                            "template-source: rows3.sql\nconnection:\n  - host\n");
    fx.config.writeSqlTemplate("rows0.sql", "SELECT 1 AS id WHERE 1 = 0");
    fx.config.writeEndpoint("rows0.yaml",
                            "mcp-tool:\n  name: rows0\n  description: Zero rows\n  allowed-roles: [admin]\n"
                            "template-source: rows0.sql\nconnection:\n  - host\n");
    fx.config.writeSqlTemplate("validated.sql", "SELECT {{{ params.n }}} AS n");
    fx.config.writeEndpoint("validated.yaml",
                            "mcp-tool:\n  name: validated\n  description: Int param\n  allowed-roles: [admin]\n"
                            "request:\n  - field-name: n\n    field-in: query\n    required: true\n"
                            "    validators:\n      - type: int\n        min: 1\n"
                            "template-source: validated.sql\nconnection:\n  - host\n");
    fx.config.writeSqlTemplate("boom.sql", "SELECT error('SQL_BOOM_123')");
    fx.config.writeEndpoint("boom.yaml",
                            "mcp-tool:\n  name: boom\n  description: SQL failure\n  allowed-roles: [admin]\n"
                            "template-source: boom.sql\nconnection:\n  - host\n");

    AuditRecorder recorder;
    std::atomic<bool> throw_in_authorizer{false};
    Embedder::Options options;
    options.authorize_mcp_call = [&](const McpCall& call) -> std::optional<McpCallRefusal> {
        if (throw_in_authorizer.load()) {
            throw std::runtime_error("authorizer exploded");
        }
        if (call.name == "denied_tool") {
            return McpCallRefusal{-32042, "HOST-DENIED", ""};
        }
        return std::nullopt;
    };
    options.mcp_call_finished = recorder.onCallFinished();
    Served served(fx.config.configPath(), options);

    // Listing and negotiation skip the host authorizer and must not fire mcp_call_finished.
    REQUIRE_FALSE(served.rpc("initialize", R"({"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"0"}})", kAlice).hasError());
    REQUIRE_FALSE(served.rpc("ping", "{}", kAlice).hasError());
    REQUIRE_FALSE(served.rpc("tools/list", "{}", kAlice).hasError());
    REQUIRE_FALSE(served.rpc("resources/list", "{}", kAlice).hasError());
    REQUIRE_FALSE(served.rpc("prompts/list", "{}", kAlice).hasError());
    CHECK(recorder.snapshotCalls().empty());

    // 1. Host-denied call must NOT fire mcp_call_finished.
    {
        const auto denied = served.callTool("denied_tool", kAlice);
        REQUIRE(denied.hasError());
        CHECK(recorder.snapshotCalls().empty());
    }

    // 2. Authorizer throwing must NOT fire mcp_call_finished.
    {
        throw_in_authorizer.store(true);
        const auto failed_authz = served.callTool("rows3", kAlice);
        throw_in_authorizer.store(false);
        REQUIRE(failed_authz.hasError());
        CHECK(recorder.snapshotCalls().empty());
    }

    // 3. Allowed tool returning 3 real DuckDB rows.
    {
        const auto r = served.callTool("rows3", kAlice);
        REQUIRE_FALSE(r.toolFailed());
        auto calls = recorder.snapshotCalls();
        REQUIRE(calls.size() == 1);
        CHECK(calls[0].method == "tools/call");
        CHECK(calls[0].name == "rows3");
        CHECK(calls[0].subject == "alice");
        CHECK(calls[0].has_endpoint);
        CHECK(calls[0].has_arguments);
        CHECK(calls[0].outcome == McpCallOutcome::Ok);
        CHECK(calls[0].error_text.empty());
        CHECK(calls[0].rows == 3);
        CHECK(calls[0].duration_ms >= 0);
    }

    // 4. Allowed tool returning 0 rows.
    {
        const auto r = served.callTool("rows0", kAlice);
        REQUIRE_FALSE(r.toolFailed());
        auto calls = recorder.snapshotCalls();
        REQUIRE(calls.size() == 2);
        CHECK(calls[1].outcome == McpCallOutcome::Ok);
        CHECK(calls[1].rows == 0);
        CHECK(calls[1].duration_ms >= 0);
    }

    // 5. Allowed tool with SQL error (isError: true).
    {
        const auto r = served.callTool("boom", kAlice);
        REQUIRE(r.toolFailed());
        auto calls = recorder.snapshotCalls();
        REQUIRE(calls.size() == 3);
        CHECK(calls[2].name == "boom");
        CHECK(calls[2].outcome == McpCallOutcome::Error);
        CHECK_FALSE(calls[2].error_text.empty());
        CHECK(calls[2].rows == 0);
        CHECK(calls[2].duration_ms >= 0);
    }

    // 6. Allowed tool with validation error (isError: true).
    {
        const auto r = served.rpc("tools/call", R"({"name":"validated","arguments":{"n":"not_an_int"}})", kAlice);
        REQUIRE(r.toolFailed());
        auto calls = recorder.snapshotCalls();
        REQUIRE(calls.size() == 4);
        CHECK(calls[3].name == "validated");
        CHECK(calls[3].outcome == McpCallOutcome::Error);
        CHECK_FALSE(calls[3].error_text.empty());
        CHECK(calls[3].rows == 0);
    }

    // 7. Allowed unknown tool (JSON-RPC -32602 error).
    {
        const auto r = served.callTool("no_such_tool", kAlice);
        REQUIRE(r.hasError());
        auto calls = recorder.snapshotCalls();
        REQUIRE(calls.size() == 5);
        CHECK(calls[4].outcome == McpCallOutcome::Error);
        CHECK_THAT(calls[4].error_text, ContainsSubstring("no_such_tool"));
        CHECK(calls[4].rows == 0);
    }

    // 8. Allowed by host authorizer, then refused by flAPI role check (HTTP 403).
    {
        const auto r = served.callTool("rows3", kBob);
        REQUIRE(r.status == 403);
        auto calls = recorder.snapshotCalls();
        REQUIRE(calls.size() == 6);
        CHECK(calls[5].outcome == McpCallOutcome::Error);
        CHECK_THAT(calls[5].error_text, ContainsSubstring("Permission denied"));
        CHECK(calls[5].rows == 0);
    }

    // 9. resources/read success (1 row) & error.
    {
        const auto ok = served.rpc("resources/read", R"({"uri":"flapi://admin_report"})", kAlice);
        REQUIRE_FALSE(ok.hasError());
        const auto missing = served.rpc("resources/read", R"({"uri":"flapi://missing_resource"})", kAlice);
        REQUIRE(missing.hasError());
        auto calls = recorder.snapshotCalls();
        REQUIRE(calls.size() == 8);
        CHECK(calls[6].method == "resources/read");
        CHECK(calls[6].outcome == McpCallOutcome::Ok);
        CHECK(calls[6].rows == 1);
        CHECK(calls[7].method == "resources/read");
        CHECK(calls[7].outcome == McpCallOutcome::Error);
        CHECK_THAT(calls[7].error_text, ContainsSubstring("missing_resource"));
        CHECK(calls[7].rows == 0);
    }

    // 10. prompts/get success & error.
    {
        const auto ok = served.rpc("prompts/get", R"({"name":"admin_prompt","arguments":{"name":"world"}})", kAlice);
        REQUIRE_FALSE(ok.hasError());
        const auto missing = served.rpc("prompts/get", R"({"name":"missing_prompt","arguments":{}})", kAlice);
        REQUIRE(missing.hasError());
        auto calls = recorder.snapshotCalls();
        REQUIRE(calls.size() == 10);
        CHECK(calls[8].method == "prompts/get");
        CHECK(calls[8].outcome == McpCallOutcome::Ok);
        CHECK(calls[8].rows == 0);
        CHECK(calls[9].method == "prompts/get");
        CHECK(calls[9].outcome == McpCallOutcome::Error);
        CHECK_THAT(calls[9].error_text, ContainsSubstring("missing_prompt"));
        CHECK(calls[9].rows == 0);
    }

    // 11. Async tool submission fires once on submission, then tasks/get fires once when polled.
    {
        const auto submitted = served.modern("tools/call", "async_admin", R"("name":"async_admin","arguments":{})", kAlice);
        REQUIRE_FALSE(submitted.hasError());
        REQUIRE(submitted.json["result"].has("task"));
        const std::string task_id = submitted.json["result"]["task"]["taskId"].s();
        const auto polled = served.modern("tasks/get", "", R"("taskId":")" + task_id + R"(")", kAlice);
        REQUIRE_FALSE(polled.hasError());
        auto calls = recorder.snapshotCalls();
        REQUIRE(calls.size() == 12);
        CHECK(calls[10].method == "tools/call");
        CHECK(calls[10].name == "async_admin");
        CHECK(calls[10].outcome == McpCallOutcome::Ok);
        CHECK(calls[10].rows == 0);
        CHECK(calls[11].method == "tasks/get");
        CHECK(calls[11].name == task_id);
        CHECK(calls[11].outcome == McpCallOutcome::Ok);
        CHECK(calls[11].rows == 0);
    }
}

TEST_CASE("mcp_call_finished exceptions are caught without breaking the client response", "[embedder][mcp_audit]") {
    Fixture fx;
    Embedder::Options options;
    options.authorize_mcp_call = [](const McpCall&) -> std::optional<McpCallRefusal> { return std::nullopt; };
    options.mcp_call_finished = [](const McpCall&, McpCallOutcome, const std::string&, std::int64_t, std::int64_t) {
        throw std::runtime_error("audit callback failed on purpose");
    };
    Served served(fx.config.configPath(), options);
    const auto r = served.callTool("admin_tool", kAlice);
    INFO(r.body);
    CHECK(r.status == 200);
    CHECK_FALSE(r.toolFailed());
    CHECK_THAT(r.body, ContainsSubstring("alice"));
}

TEST_CASE("mcp_auth_failed fires on 401 for initialize and authenticated methods with reason and issuer",
          "[embedder][mcp_audit]") {
    SECTION("basic auth") {
        Fixture fx;
        AuditRecorder recorder;
        Embedder::Options options;
        options.mcp_auth_failed = recorder.onAuthFailed();
        Served served(fx.config.configPath(), options);

        const auto init = served.rpc(
            "initialize", R"({"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"0"}})", {});
        CHECK(init.status == 401);
        const auto bad_pw = served.callTool("admin_tool", basic("alice", "wrong-pw"));
        CHECK(bad_pw.status == 401);

        auto failures = recorder.snapshotAuthFailures();
        REQUIRE(failures.size() == 2);
        CHECK(failures[0].reason == "missing_token");
        CHECK(failures[0].issuer.empty());
        CHECK(failures[1].reason == "invalid_credentials");
        CHECK(failures[1].issuer.empty());
    }

    SECTION("bearer JWT auth extracts reason and unverified iss claim") {
        const std::string bearer_cfg = R"(
project-name: embed-host-bearer-audit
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
    type: bearer
    jwt-secret: audit-test-secret
    jwt-issuer: https://trusted.issuer.test
)";
        TempTestConfig cfg{bearer_cfg, "flapi_embed_bearer_audit"};
        cfg.writeSqlTemplate("ok.sql", "SELECT 1 AS n");
        cfg.writeEndpoint("ok.yaml",
                          "mcp-tool:\n  name: ok_tool\n  description: ok\n"
                          "template-source: ok.sql\nconnection:\n  - host\n");

        AuditRecorder recorder;
        Embedder::Options options;
        options.mcp_auth_failed = recorder.onAuthFailed();
        Served served(cfg.configPath(), options);

        const auto now = std::chrono::system_clock::now();
        // 1. Missing token on initialize.
        CHECK(served.rpc("initialize", R"({"protocolVersion":"2025-06-18","capabilities":{},"clientInfo":{"name":"t","version":"0"}})", {}).status == 401);
        // 2. Invalid signature (wrong secret) with trusted issuer.
        const auto bad_sig = makeHs256Jwt("wrong-secret", "https://trusted.issuer.test", "alice", now + std::chrono::minutes(5));
        CHECK(served.callTool("ok_tool", {{"Authorization", "Bearer " + bad_sig}}).status == 401);
        // 3. Expired token with trusted issuer.
        const auto expired = makeHs256Jwt("audit-test-secret", "https://trusted.issuer.test", "alice", now - std::chrono::minutes(5));
        CHECK(served.callTool("ok_tool", {{"Authorization", "Bearer " + expired}}).status == 401);
        // 4. Unknown issuer (signed with right secret, wrong iss).
        const auto wrong_iss = makeHs256Jwt("audit-test-secret", "https://rogue.issuer.test", "alice", now + std::chrono::minutes(5));
        CHECK(served.callTool("ok_tool", {{"Authorization", "Bearer " + wrong_iss}}).status == 401);

        auto failures = recorder.snapshotAuthFailures();
        REQUIRE(failures.size() == 4);
        CHECK(failures[0].reason == "missing_token");
        CHECK(failures[0].issuer.empty());
        CHECK(failures[1].reason == "invalid_token");
        CHECK(failures[1].issuer == "https://trusted.issuer.test");
        CHECK(failures[2].reason == "token_expired");
        CHECK(failures[2].issuer == "https://trusted.issuer.test");
        CHECK(failures[3].reason == "unknown_issuer");
        CHECK(failures[3].issuer == "https://rogue.issuer.test");
    }

    SECTION("oidc auth falls back to configured issuer when token has none") {
        const std::string oidc_cfg = R"(
project-name: embed-host-oidc-audit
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
    type: oidc
    oidc:
      provider-type: generic
      issuer-url: http://127.0.0.1:9/realms/audit-test
      client-id: flapi
)";
        TempTestConfig cfg{oidc_cfg, "flapi_embed_oidc_audit"};
        cfg.writeSqlTemplate("ok.sql", "SELECT 1 AS n");
        cfg.writeEndpoint("ok.yaml",
                          "mcp-tool:\n  name: ok_tool\n  description: ok\n"
                          "template-source: ok.sql\nconnection:\n  - host\n");

        AuditRecorder recorder;
        Embedder::Options options;
        options.mcp_auth_failed = recorder.onAuthFailed();
        Served served(cfg.configPath(), options);

        CHECK(served.callTool("ok_tool", {}).status == 401);
        const auto rogue = makeHs256Jwt("any-secret", "https://rogue-oidc.example", "bob",
                                        std::chrono::system_clock::now() + std::chrono::minutes(5));
        CHECK(served.callTool("ok_tool", {{"Authorization", "Bearer " + rogue}}).status == 401);

        auto failures = recorder.snapshotAuthFailures();
        REQUIRE(failures.size() == 2);
        CHECK(failures[0].reason == "missing_token");
        CHECK(failures[0].issuer == "http://127.0.0.1:9/realms/audit-test");
        CHECK(failures[1].reason == "unknown_issuer");
        CHECK(failures[1].issuer == "https://rogue-oidc.example");
    }
}

TEST_CASE("mcp_auth_failed exceptions are caught without breaking the 401 response", "[embedder][mcp_audit]") {
    Fixture fx;
    Embedder::Options options;
    options.mcp_auth_failed = [](const crow::request&, const std::string&, const std::string&) {
        throw std::runtime_error("auth audit sink failed on purpose");
    };
    Served served(fx.config.configPath(), options);
    const auto r = HTTPClient::post_json(
        served.base + "/mcp/jsonrpc",
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"admin_tool","arguments":{}}})",
        {});
    REQUIRE(r);
    CHECK(r->status_code == 401);
    CHECK(r->headers.count("WWW-Authenticate") + r->headers.count("www-authenticate") > 0);
}

namespace {

std::string rawHttpExchange(int port, const std::string& raw_request) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return "";
    }
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return "";
    }
    timeval tv{5, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    size_t sent = 0;
    while (sent < raw_request.size()) {
        ssize_t n = ::send(fd, raw_request.data() + sent, raw_request.size() - sent, 0);
        if (n <= 0) break;
        sent += static_cast<size_t>(n);
    }
    std::string resp;
    char buf[4096];
    for (;;) {
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        resp.append(buf, static_cast<size_t>(n));
    }
    ::close(fd);
    return resp;
}

int parseRawStatus(const std::string& raw_http) {
    const auto sp1 = raw_http.find(' ');
    if (sp1 == std::string::npos) return 0;
    return std::atoi(raw_http.c_str() + sp1 + 1);
}

std::string rawBody(const std::string& raw_http) {
    const auto sep = raw_http.find("\r\n\r\n");
    return sep == std::string::npos ? "" : raw_http.substr(sep + 4);
}

std::string rawHeaderValue(const std::string& raw_http, const std::string& header_name_lower) {
    const auto hdr_end = raw_http.find("\r\n\r\n");
    const std::string hdrs = hdr_end == std::string::npos ? raw_http : raw_http.substr(0, hdr_end);
    std::istringstream iss(hdrs);
    std::string line;
    std::getline(iss, line);  // status line
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string key = line.substr(0, colon);
        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) {
            return static_cast<char>(std::tolower(c));
        });
        if (key == header_name_lower) {
            std::string val = line.substr(colon + 1);
            const auto first = val.find_first_not_of(" \t");
            return first == std::string::npos ? "" : val.substr(first);
        }
    }
    return "";
}

}  // namespace

TEST_CASE("templated resources/read passes real McpCall::endpoint to authorizer and finished hooks (V-03)", "[embedder][mcp_audit]") {
    Fixture fx;
    fx.config.writeSqlTemplate("item_by_id.sql", "SELECT {{{ params.id }}} AS item_id");
    fx.config.writeEndpoint("templated_item.yaml",
                            "template-source: item_by_id.sql\n"
                            "connection: [host]\n"
                            "request:\n"
                            "  - field-name: id\n"
                            "    field-in: path\n"
                            "    required: true\n"
                            "    validators:\n"
                            "      - type: int\n"
                            "        min: 1\n"
                            "mcp-resource:\n"
                            "  name: templated_item\n"
                            "  description: Item by id\n"
                            "  uri-template: flapi://items/{id}\n"
                            "  mime-type: application/json\n"
                            "  allowed-roles: [admin]\n");

    std::string auth_ep_name;
    std::string finished_ep_name;
    bool auth_saw_endpoint = false;
    bool finished_saw_endpoint = false;

    Embedder::Options options;
    options.authorize_mcp_call = [&](const McpCall& call) -> std::optional<McpCallRefusal> {
        if (call.method == "resources/read") {
            auth_saw_endpoint = (call.endpoint != nullptr);
            if (call.endpoint && call.endpoint->mcp_resource) {
                auth_ep_name = call.endpoint->mcp_resource->name;
            }
        }
        return std::nullopt;
    };
    options.mcp_call_finished = [&](const McpCall& call, McpCallOutcome, const std::string&,
                                    std::int64_t, std::int64_t) {
        if (call.method == "resources/read") {
            finished_saw_endpoint = (call.endpoint != nullptr);
            if (call.endpoint && call.endpoint->mcp_resource) {
                finished_ep_name = call.endpoint->mcp_resource->name;
            }
        }
    };

    Served served(fx.config.configPath(), options);
    const auto r = served.rpc("resources/read", R"({"uri":"flapi://items/42"})", kAlice);
    INFO(r.body);
    REQUIRE(r.status == 200);
    REQUIRE_FALSE(r.hasError());
    CHECK(auth_saw_endpoint);
    CHECK(auth_ep_name == "templated_item");
    CHECK(finished_saw_endpoint);
    CHECK(finished_ep_name == "templated_item");
}

TEST_CASE("DELETE /mcp and /mcp/jsonrpc enforce auth and session ownership (V-05)", "[embedder][mcp_auth]") {
    Fixture fx;
    Served served(fx.config.configPath(), Embedder::Options{});

    auto init_alice = served.rpc("initialize",
                                 R"({"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"t","version":"1"}})",
                                 kAlice);
    REQUIRE(init_alice.status == 200);

    // Get session ID via raw HTTP POST so we capture Mcp-Session-Id header.
    const std::string init_body = R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"t","version":"1"}}})";
    const std::string raw_init = rawHttpExchange(
        served.port,
        "POST /mcp/jsonrpc HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Content-Type: application/json\r\n"
        "Authorization: " + kAlice.at("Authorization") + "\r\n"
        "Connection: close\r\n"
        "Content-Length: " + std::to_string(init_body.size()) + "\r\n\r\n" + init_body);
    REQUIRE(parseRawStatus(raw_init) == 200);
    const std::string sid = rawHeaderValue(raw_init, "mcp-session-id");
    REQUIRE_FALSE(sid.empty());

    for (const std::string path : {"/mcp", "/mcp/jsonrpc"}) {
        // 1. Unauthenticated DELETE must be rejected with 401 + WWW-Authenticate.
        const std::string unauth_del = rawHttpExchange(
            served.port,
            "DELETE " + path + " HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Mcp-Session-Id: " + sid + "\r\n"
            "Connection: close\r\n\r\n");
        INFO(unauth_del);
        CHECK(parseRawStatus(unauth_del) == 401);
        CHECK_FALSE(rawHeaderValue(unauth_del, "www-authenticate").empty());

        // 2. Different authenticated principal (bob) deleting alice's session must be refused (403).
        const std::string other_del = rawHttpExchange(
            served.port,
            "DELETE " + path + " HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Authorization: " + kBob.at("Authorization") + "\r\n"
            "Mcp-Session-Id: " + sid + "\r\n"
            "Connection: close\r\n\r\n");
        INFO(other_del);
        CHECK(parseRawStatus(other_del) == 403);
    }

    // 3. Owner (alice) can still delete her own session.
    const std::string owner_del = rawHttpExchange(
        served.port,
        "DELETE /mcp/jsonrpc HTTP/1.1\r\n"
        "Host: 127.0.0.1\r\n"
        "Authorization: " + kAlice.at("Authorization") + "\r\n"
        "Mcp-Session-Id: " + sid + "\r\n"
        "Connection: close\r\n\r\n");
    INFO(owner_del);
    CHECK(parseRawStatus(owner_del) == 200);
}

TEST_CASE("WWW-Authenticate validates Host/X-Forwarded headers and trusts proxies only when configured (V-04)", "[embedder][mcp_auth]") {
    const std::string oidc_cfg = R"(
project-name: embed-www-auth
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
    type: oidc
    oidc:
      provider-type: generic
      issuer-url: http://127.0.0.1:9/realms/www-test
      client-id: flapi
)";
    TempTestConfig cfg{oidc_cfg, "flapi_embed_www_auth"};
    cfg.writeSqlTemplate("ok.sql", "SELECT 1 AS n");
    cfg.writeEndpoint("ok.yaml",
                      "mcp-tool:\n  name: ok_tool\n  description: ok\n"
                      "template-source: ok.sql\nconnection:\n  - host\n");

    Served served(cfg.configPath(), Embedder::Options{});
    const std::string body = R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})";

    // Untrusted proxy headers and quoted Host must not appear in WWW-Authenticate.
    const std::string resp = rawHttpExchange(
        served.port,
        "POST /mcp/jsonrpc HTTP/1.1\r\n"
        "Host: evil.example\"foo=\"bar\r\n"
        "X-Forwarded-Proto: https\r\n"
        "X-Forwarded-Host: spoofed.attacker.test\r\n"
        "Content-Type: application/json\r\n"
        "Connection: close\r\n"
        "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
    INFO(resp);
    REQUIRE(parseRawStatus(resp) == 401);
    const std::string www = rawHeaderValue(resp, "www-authenticate");
    CHECK(www.find("spoofed.attacker.test") == std::string::npos);
    CHECK(www.find("evil.example") == std::string::npos);
    CHECK(www.find("https://") == std::string::npos);
    CHECK(www.find("http://localhost:" + std::to_string(served.port)) != std::string::npos);
}

TEST_CASE("JSON-RPC error escaping, Invalid Request vs Parse error, _dryRun+async, and completed task cancel (V-11, V-12, V-13)", "[embedder][mcp]") {
    Fixture fx;
    Served served(fx.config.configPath(), Embedder::Options{});

    SECTION("tasks/cancel on completed task reports completed, not cancelling (V-12)") {
        auto submitted = served.modern("tools/call", "async_admin", R"("name":"async_admin","arguments":{})", kAlice);
        REQUIRE(submitted.status == 200);
        REQUIRE(submitted.json["result"].has("task"));
        const std::string task_id = submitted.json["result"]["task"]["taskId"].s();
        for (int i = 0; i < 100; ++i) {
            auto polled = served.modern("tasks/get", "", R"("taskId":")" + task_id + R"(")", kAlice);
            if (std::string(polled.json["result"]["task"]["status"].s()) == "completed") {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        auto cancelled = served.modern("tasks/cancel", "", R"("taskId":")" + task_id + R"(")", kAlice);
        INFO(cancelled.body);
        REQUIRE(cancelled.status == 200);
        CHECK(std::string(cancelled.json["result"]["status"].s()) == "completed");
    }

    SECTION("_dryRun:true on async tool executes synchronously without task or rows wrapper (V-13)") {
        auto r = served.modern("tools/call", "async_admin",
                               R"("name":"async_admin","arguments":{"_dryRun":true})", kAlice);
        INFO(r.body);
        REQUIRE(r.status == 200);
        REQUIRE_FALSE(r.hasError());
        CHECK(std::string(r.json["result"]["resultType"].s()) == "complete");
        CHECK_FALSE(r.json["result"].has("task"));
        REQUIRE(r.json["result"].has("structuredContent"));
        CHECK(r.json["result"]["structuredContent"]["dry_run"].b() == true);
    }

    SECTION("valid JSON missing method or wrong jsonrpc returns -32600 Invalid Request (V-11)") {
        const std::string missing_method = R"({"jsonrpc":"2.0","id":7})";
        const std::string raw = rawHttpExchange(
            served.port,
            "POST /mcp/jsonrpc HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Content-Type: application/json\r\n"
            "Authorization: " + kAlice.at("Authorization") + "\r\n"
            "Connection: close\r\n"
            "Content-Length: " + std::to_string(missing_method.size()) + "\r\n\r\n" + missing_method);
        INFO(raw);
        auto parsed = crow::json::load(rawBody(raw));
        REQUIRE(parsed);
        REQUIRE(parsed.has("error"));
        CHECK(parsed["error"]["code"].i() == -32600);
    }

    SECTION("control characters in JSON-RPC error messages are valid JSON escaped (V-11)") {
        // Task not found with control char in taskId echoes taskId in error message.
        std::string bad_id = std::string("task_bad") + '\x01' + '\x07';
        std::string payload = R"({"jsonrpc":"2.0","id":1,"method":"tasks/get","params":{"taskId":"task_bad\u0001\u0007","_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28","io.modelcontextprotocol/clientCapabilities":{}}}})";
        const std::string raw = rawHttpExchange(
            served.port,
            "POST /mcp/jsonrpc HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Content-Type: application/json\r\n"
            "MCP-Protocol-Version: 2026-07-28\r\n"
            "Mcp-Method: tasks/get\r\n"
            "Authorization: " + kAlice.at("Authorization") + "\r\n"
            "Connection: close\r\n"
            "Content-Length: " + std::to_string(payload.size()) + "\r\n\r\n" + payload);
        INFO(raw);
        const std::string b = rawBody(raw);
        auto parsed = crow::json::load(b);
        REQUIRE(parsed);
        REQUIRE(parsed.has("error"));
        CHECK(parsed["error"]["code"].i() == -32602);
        // Must contain valid JSON (no unescaped 0x01 or 0x07).
        CHECK(b.find('\x01') == std::string::npos);
        CHECK(b.find('\x07') == std::string::npos);
    }
}

TEST_CASE("SSE connect, abrupt client disconnect, and shutdown stress (V-01, V-02)", "[embedder][sse]") {
    Fixture fx;
    Served served(fx.config.configPath(), Embedder::Options{});

    // Open several SSE streams, trigger endpoint reload broadcasts while closing sockets abruptly.
    std::vector<int> fds;
    for (int i = 0; i < 6; ++i) {
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(fd >= 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(static_cast<uint16_t>(served.port));
        REQUIRE(::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        const std::string req =
            "GET /mcp/jsonrpc HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Accept: text/event-stream\r\n"
            "Authorization: " + kAlice.at("Authorization") + "\r\n\r\n";
        REQUIRE(::send(fd, req.data(), req.size(), 0) == static_cast<ssize_t>(req.size()));
        fds.push_back(fd);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    // Trigger list_changed notifications while closing half the sockets abruptly.
    fx.config.writeEndpoint("extra_tool.yaml",
                            "mcp-tool:\n  name: extra_tool\n  description: Extra\n  allowed-roles: [admin]\n"
                            "template-source: whoami.sql\nconnection:\n  - host\n");
    auto rel = served.embedder->reloadEndpoints();
    REQUIRE(rel.ok);
    for (size_t i = 0; i < fds.size() / 2; ++i) {
        ::close(fds[i]);
    }
    // Keep remaining sockets open through Served::~Served() shutdown!
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    for (size_t i = fds.size() / 2; i < fds.size(); ++i) {
        ::close(fds[i]);
    }
}

TEST_CASE("GET /mcp/jsonrpc Accept header MIME parsing for SSE (acceptsEventStream)", "[embedder][mcp][sse]") {
    Fixture fx;
    Served served(fx.config.configPath(), Embedder::Options{});

    // Because MCP auth is enabled and no Authorization header is sent:
    //   accepted MIME -> 401 Unauthorized (passed acceptsEventStream check)
    //   rejected MIME -> 405 Method Not Allowed (rejected by acceptsEventStream)
    auto get_status = [&](const std::string& accept_header, bool send_header = true) {
        std::string req = "GET /mcp/jsonrpc HTTP/1.1\r\nHost: 127.0.0.1\r\n";
        if (send_header) {
            req += "Accept: " + accept_header + "\r\n";
        }
        req += "Connection: close\r\n\r\n";
        return parseRawStatus(rawHttpExchange(served.port, req));
    };

    SECTION("accepts valid text/event-stream media ranges") {
        CHECK(get_status("text/event-stream") == 401);
        CHECK(get_status("text/event-stream;q=0.9") == 401);
        CHECK(get_status("TEXT/EVENT-STREAM") == 401);
        CHECK(get_status("application/json, text/event-stream") == 401);
        CHECK(get_status("application/json, Text/Event-Stream; q=0.5") == 401);
        CHECK(get_status("text/event-stream;charset=utf-8;q=0.8") == 401);
    }

    SECTION("rejects missing, non-SSE, wildcard, q=0, and prefix-matching media types") {
        CHECK(get_status("", false) == 405);
        CHECK(get_status("") == 405);
        CHECK(get_status("application/json") == 405);
        // MCP Streamable HTTP requires explicit text/event-stream on GET
        // (verified by test_get_without_sse_accept_returns_405 in integration tests).
        CHECK(get_status("*/*") == 405);
        CHECK(get_status("text/event-stream;q=0") == 405);
        CHECK(get_status("text/event-stream; q=0.0") == 405);
        CHECK(get_status("text/event-stream; q=0.000") == 405);
        CHECK(get_status("text/event-stream-extra") == 405);
        CHECK(get_status("application/json, text/event-stream;q=0") == 405);
    }
}
