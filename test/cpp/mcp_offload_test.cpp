#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "api_server.hpp"
#include "database_manager.hpp"
#include "test_utils.hpp"

using namespace flapi;
using flapi::test::TempTestConfig;

namespace {

int freePort() {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(fd >= 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    REQUIRE(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    socklen_t len = sizeof(addr);
    REQUIRE(::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
    const int port = ntohs(addr.sin_port);
    ::close(fd);
    return port;
}

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return s;
}

std::string trim(const std::string& s) {
    const auto start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) {
        return "";
    }
    const auto end = s.find_last_not_of(" \t\r\n");
    return s.substr(start, end - start + 1);
}

struct RawHttpReply {
    bool ok = false;
    int status = 0;
    std::map<std::string, std::string> headers;  // lowercased names
    std::string body;

    std::string header(const std::string& name) const {
        auto it = headers.find(toLower(name));
        return it == headers.end() ? std::string() : it->second;
    }
};

RawHttpReply httpRequest(int port,
                         const std::string& method,
                         const std::string& path,
                         const std::string& body = "",
                         const std::map<std::string, std::string>& req_headers = {},
                         int timeout_ms = 5000) {
    RawHttpReply reply;
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return reply;
    }

    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<uint16_t>(port));
    if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ::close(fd);
        return reply;
    }

    std::ostringstream req;
    req << method << " " << path << " HTTP/1.1\r\n"
        << "Host: 127.0.0.1:" << port << "\r\n"
        << "Connection: close\r\n";
    for (const auto& [k, v] : req_headers) {
        req << k << ": " << v << "\r\n";
    }
    if (!body.empty()) {
        req << "Content-Length: " << body.size() << "\r\n";
    }
    req << "\r\n" << body;
    const std::string wire = req.str();

    std::size_t sent = 0;
    while (sent < wire.size()) {
        const ssize_t n = ::send(fd, wire.data() + sent, wire.size() - sent, MSG_NOSIGNAL);
        if (n <= 0) {
            ::close(fd);
            return reply;
        }
        sent += static_cast<std::size_t>(n);
    }

    std::string raw;
    char buf[4096];
    while (true) {
        const ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
        if (n > 0) {
            raw.append(buf, static_cast<std::size_t>(n));
            continue;
        }
        if (n == 0) {
            break;
        }
        ::close(fd);
        return reply;
    }
    ::close(fd);

    const auto hdr_end = raw.find("\r\n\r\n");
    if (hdr_end == std::string::npos) {
        return reply;
    }

    std::istringstream hdrs(raw.substr(0, hdr_end));
    std::string line;
    if (!std::getline(hdrs, line)) {
        return reply;
    }
    if (!line.empty() && line.back() == '\r') {
        line.pop_back();
    }
    const auto sp1 = line.find(' ');
    if (sp1 == std::string::npos) {
        return reply;
    }
    reply.status = std::atoi(line.c_str() + sp1 + 1);

    while (std::getline(hdrs, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        const auto colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        reply.headers[toLower(trim(line.substr(0, colon)))] = trim(line.substr(colon + 1));
    }

    reply.body = raw.substr(hdr_end + 4);
    reply.ok = true;
    return reply;
}

class EnvGuard {
public:
    EnvGuard(const char* name, const char* value) : name_(name) {
        if (const char* old = std::getenv(name)) {
            had_old_ = true;
            old_ = old;
        }
        ::setenv(name, value, 1);
    }
    ~EnvGuard() {
        if (had_old_) {
            ::setenv(name_.c_str(), old_.c_str(), 1);
        } else {
            ::unsetenv(name_.c_str());
        }
    }

private:
    std::string name_;
    std::string old_;
    bool had_old_ = false;
};

const char* kMcpConfig = R"(
project-name: mcp-offload-test
http-host: 127.0.0.1
template:
  path: ./sqls
connections:
  host:
    properties: {}
duckdb:
  default-extensions: []
mcp:
  enabled: true
  path: /mcp
  auth:
    enabled: true
    type: basic
    users:
      - username: alice
        password: alice-pw
        roles: [admin]
)";

std::string aliceAuth() {
    const std::string creds = "alice:alice-pw";
    return "Basic " + crow::utility::base64encode(creds, creds.size());
}

struct McpTestServer {
    TempTestConfig cfg{kMcpConfig, "flapi_mcp_offload"};
    EnvGuard io_threads{"FLAPI_IO_THREADS", "2"};  // 1 accept thread + 1 Crow io thread
    std::shared_ptr<ConfigManager> cm;
    std::shared_ptr<DatabaseManager> db;
    std::unique_ptr<APIServer> server;
    std::thread thread;
    int port = 0;

    explicit McpTestServer(APIServer::HostOptions host = {}) {
        cfg.writeSqlTemplate("echo.sql", "SELECT 'ok' AS status");
        cfg.writeEndpoint("echo_tool.yaml",
                          "mcp-tool:\n  name: echo_tool\n  description: Echo test tool\n"
                          "  allowed-roles: [admin]\n"
                          "template-source: echo.sql\nconnection:\n  - host\n");

        cm = cfg.createConfigManager();
        cm->setHttpHost("127.0.0.1");
        port = freePort();
        cm->setHttpPort(port);

        db = std::make_shared<DatabaseManager>();
        db->initializeDBManagerFromConfig(cm);

        host.persist_mcp_tasks = false;
        server = std::make_unique<APIServer>(cm, db, false, "", std::move(host));
    }

    void start() {
        thread = std::thread([this] { server->run(port); });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        while (std::chrono::steady_clock::now() < deadline) {
            auto r = httpRequest(port, "GET", "/health", "", {}, 500);
            if (r.ok && r.status == 200) {
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        FAIL("APIServer did not become ready on /health");
    }

    ~McpTestServer() {
        if (server) {
            server->stop();
        }
        if (thread.joinable()) {
            thread.join();
        }
    }
};

}  // namespace

TEST_CASE("slow POST /mcp calls exceeding Crow IO threads do not block GET /health",
          "[mcp][offload]") {
    std::mutex mu;
    std::condition_variable cv;
    std::atomic<bool> release{false};
    int in_flight = 0;

    APIServer::HostOptions host;
    host.authorize_mcp_call = [&](const McpCall& call) -> std::optional<McpCallRefusal> {
        if (call.method == "tools/call" && call.name == "echo_tool") {
            std::unique_lock<std::mutex> lock(mu);
            ++in_flight;
            cv.notify_all();
            cv.wait(lock, [&] { return release.load(); });
        }
        return std::nullopt;
    };

    McpTestServer srv(std::move(host));
    srv.start();

    const std::map<std::string, std::string> auth_headers = {
        {"Authorization", aliceAuth()},
        {"Content-Type", "application/json"},
    };
    const std::string call_body =
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"echo_tool","arguments":{}}})";

    // Two concurrent slow POST /mcp requests exceed the single Crow IO thread.
    RawHttpReply r1, r2;
    std::thread t1([&] { r1 = httpRequest(srv.port, "POST", "/mcp", call_body, auth_headers, 10000); });
    std::thread t2([&] { r2 = httpRequest(srv.port, "POST", "/mcp", call_body, auth_headers, 10000); });

    bool both_entered = false;
    {
        std::unique_lock<std::mutex> lock(mu);
        both_entered = cv.wait_for(lock, std::chrono::seconds(3), [&] { return in_flight >= 2; });
    }

    // Regardless of whether both entered concurrently, /health must respond while blocked.
    const auto health = httpRequest(srv.port, "GET", "/health", "", {}, 1500);

    {
        std::lock_guard<std::mutex> lock(mu);
        release.store(true);
    }
    cv.notify_all();
    t1.join();
    t2.join();

    REQUIRE(both_entered);
    REQUIRE(health.ok);
    REQUIRE(health.status == 200);
    REQUIRE(r1.ok);
    REQUIRE(r1.status == 200);
    REQUIRE(r2.ok);
    REQUIRE(r2.status == 200);
    CHECK(r1.header("Content-Type").find("application/json") != std::string::npos);
    CHECK(r2.header("Content-Type").find("application/json") != std::string::npos);
}

TEST_CASE("MCP POST and DELETE status codes and headers survive handler pool offload",
          "[mcp][offload]") {
    McpTestServer srv;
    srv.start();

    const std::map<std::string, std::string> auth_headers = {
        {"Authorization", aliceAuth()},
        {"Content-Type", "application/json"},
    };

    // 200 initialize with Mcp-Session-Id and Content-Type
    const auto init = httpRequest(
        srv.port, "POST", "/mcp",
        R"({"jsonrpc":"2.0","id":1,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"test","version":"1"}}})",
        auth_headers);
    REQUIRE(init.ok);
    REQUIRE(init.status == 200);
    CHECK(init.header("Content-Type").find("application/json") != std::string::npos);
    const std::string session_id = init.header("Mcp-Session-Id");
    REQUIRE_FALSE(session_id.empty());

    // 202 JSON-RPC notification (no id)
    const auto notif = httpRequest(
        srv.port, "POST", "/mcp",
        R"({"jsonrpc":"2.0","method":"notifications/initialized","params":{}})",
        {{"Authorization", aliceAuth()},
         {"Content-Type", "application/json"},
         {"Mcp-Session-Id", session_id}});
    REQUIRE(notif.ok);
    REQUIRE(notif.status == 202);

    // 401 unauthenticated POST with WWW-Authenticate and Content-Type
    const auto unauth_post = httpRequest(
        srv.port, "POST", "/mcp",
        R"({"jsonrpc":"2.0","id":2,"method":"tools/list","params":{}})",
        {{"Content-Type", "application/json"}});
    REQUIRE(unauth_post.ok);
    REQUIRE(unauth_post.status == 401);
    CHECK(unauth_post.header("Content-Type").find("application/json") != std::string::npos);
    CHECK_FALSE(unauth_post.header("WWW-Authenticate").empty());

    // 401 unauthenticated DELETE with WWW-Authenticate and Content-Type
    const auto unauth_del = httpRequest(
        srv.port, "DELETE", "/mcp", "",
        {{"Mcp-Session-Id", session_id}});
    REQUIRE(unauth_del.ok);
    REQUIRE(unauth_del.status == 401);
    CHECK(unauth_del.header("Content-Type").find("application/json") != std::string::npos);
    CHECK_FALSE(unauth_del.header("WWW-Authenticate").empty());

    // 200 DELETE with Mcp-Session-Id and Content-Type
    const auto del = httpRequest(
        srv.port, "DELETE", "/mcp", "",
        {{"Authorization", aliceAuth()}, {"Mcp-Session-Id", session_id}});
    REQUIRE(del.ok);
    REQUIRE(del.status == 200);
    CHECK(del.header("Content-Type").find("application/json") != std::string::npos);
    CHECK(del.header("Mcp-Session-Id") == session_id);

    // Also verify the legacy /mcp/jsonrpc path.
    const auto legacy_init = httpRequest(
        srv.port, "POST", "/mcp/jsonrpc",
        R"({"jsonrpc":"2.0","id":3,"method":"initialize","params":{"protocolVersion":"2025-11-25","capabilities":{},"clientInfo":{"name":"test","version":"1"}}})",
        auth_headers);
    REQUIRE(legacy_init.ok);
    REQUIRE(legacy_init.status == 200);
    const std::string legacy_sid = legacy_init.header("Mcp-Session-Id");
    REQUIRE_FALSE(legacy_sid.empty());

    const auto legacy_del = httpRequest(
        srv.port, "DELETE", "/mcp/jsonrpc", "",
        {{"Authorization", aliceAuth()}, {"Mcp-Session-Id", legacy_sid}});
    REQUIRE(legacy_del.ok);
    REQUIRE(legacy_del.status == 200);
    CHECK(legacy_del.header("Mcp-Session-Id") == legacy_sid);
}

namespace flapi {

struct APIServerTestAccess {
    static void setHandlerPool(APIServer& server, std::unique_ptr<HandlerPool> pool) {
        server.handlerPool = std::move(pool);
    }
};

}  // namespace flapi

TEST_CASE("MCP offload saturation returns 503 with Retry-After: 1 while GET /health stays 200",
          "[mcp][offload]") {
    std::mutex mu;
    std::condition_variable cv;
    std::atomic<bool> release{false};
    int worker_entered = 0;

    APIServer::HostOptions host;
    host.authorize_mcp_call = [&](const McpCall& call) -> std::optional<McpCallRefusal> {
        if (call.method == "tools/call" && call.name == "echo_tool") {
            std::unique_lock<std::mutex> lock(mu);
            ++worker_entered;
            cv.notify_all();
            cv.wait(lock, [&] { return release.load(); });
        }
        return std::nullopt;
    };

    McpTestServer srv(std::move(host));
    // 1 worker + 1 queued slot: the 3rd concurrent POST /mcp must be shed with 503.
    APIServerTestAccess::setHandlerPool(*srv.server, std::make_unique<HandlerPool>(1, 1));
    srv.start();

    const std::map<std::string, std::string> auth_headers = {
        {"Authorization", aliceAuth()},
        {"Content-Type", "application/json"},
    };
    const std::string call_body =
        R"({"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"echo_tool","arguments":{}}})";

    // Request 1 occupies the single worker thread.
    RawHttpReply r1, r2;
    std::thread t1([&] { r1 = httpRequest(srv.port, "POST", "/mcp", call_body, auth_headers, 10000); });
    {
        std::unique_lock<std::mutex> lock(mu);
        REQUIRE(cv.wait_for(lock, std::chrono::seconds(3), [&] { return worker_entered >= 1; }));
    }

    // Request 2 fills the single queued slot.
    std::thread t2([&] { r2 = httpRequest(srv.port, "POST", "/mcp", call_body, auth_headers, 10000); });
    std::this_thread::sleep_for(std::chrono::milliseconds(150));

    // Request 3 hits saturation and must immediately answer 503 + Retry-After: 1.
    const auto shed = httpRequest(
        srv.port, "POST", "/mcp",
        R"({"jsonrpc":"2.0","id":3,"method":"tools/list","params":{}})",
        auth_headers, 2000);

    // Crow IO thread remains free so /health still returns 200.
    const auto health = httpRequest(srv.port, "GET", "/health", "", {}, 1500);

    {
        std::lock_guard<std::mutex> lock(mu);
        release.store(true);
    }
    cv.notify_all();
    t1.join();
    t2.join();

    REQUIRE(shed.ok);
    REQUIRE(shed.status == 503);
    CHECK(shed.header("Retry-After") == "1");
    REQUIRE(health.ok);
    REQUIRE(health.status == 200);
    REQUIRE(r1.ok);
    REQUIRE(r1.status == 200);
    REQUIRE(r2.ok);
    REQUIRE(r2.status == 200);
}
