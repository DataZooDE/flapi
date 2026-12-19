// A host program that embeds flAPI on its own DuckDB instance.
//
//     embed_host --config <flapi.yaml> --port <port> [options]
//
// It opens an in-memory DuckDB, creates and fills `host_orders` in it, then
// hands the instance to flAPI, which serves the configuration's endpoints over
// that table, plus a route of its own (/host/ping). SIGINT/SIGTERM stop it.
// test/integration/test_embed_host.py drives it as a real process.
//
// Options the tests use to exercise the embedding contract:
//   --try-config <yaml>      first build an Embedder from this configuration
//                            and report how that went, then go on as usual
//   --try-throwing-routes    first build an Embedder whose register_routes
//                            throws, and report how that went
//   --extension-key <key>    Options::endpoint_extension_keys (repeatable)
//   --harden-host-database   Options::harden_host_database
//   --lifecycle-checks       try a second live Embedder, serve() twice, and a
//                            new Embedder once the first is gone
//   --destroy-while-serving  on SIGTERM, destroy the Embedder while serve()
//                            still runs instead of calling stop()
//   --refuse-mcp-calls       Options::authorize_mcp_call refuses every call
//   --allow-mcp-calls        Options::authorize_mcp_call allows every call
//   --throwing-mcp-authorizer  Options::authorize_mcp_call throws
//   --refuse-mcp-tool <name> with --allow-mcp-calls, refuse calls to <name>
//   --audit-hooks            record Options::mcp_call_finished & mcp_auth_failed
//                            and serve GET /host/audit as JSON
//   --throwing-audit-hooks   Options::mcp_call_finished & mcp_auth_failed throw
//   --mcp-only               Options::mcp_only
//   --no-task-persistence    Options::persist_mcp_tasks = false
//   --no-cloud-credentials   Options::load_cloud_credentials = false
//   --no-service-routes      Options::service_routes = false
//   --max-request-body <n>   Options::max_request_body_bytes = n
//   --cors-allow-origin <o>  Options::cors_allow_origins gains o (repeatable)
//   --cors-deny-all          Options::cors_allow_origins = {} (refuse every Origin)
//   --reload-route           serve POST /host/reload, which calls
//                            Embedder::reloadEndpoints() and answers its result
//                            as JSON (a host installing a tool pack does this).
//                            UNAUTHENTICATED: flAPI does not guard host routes;
//                            a real host checks the caller first.
// Each authorizer prints "embed_host: asked about <method> <name>
// principal=<subject[roles]|-> endpoint=<name@file|-> arguments=<json|->".
// At exit it prints the host's tables and secrets.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include <filesystem>

#include "config_manager.hpp"
#include "duckdb.hpp"
#include "embedder.hpp"

namespace {

std::atomic<bool> g_stop{false};
// The Embedder /host/reload reloads; set once it is constructed.
std::atomic<flapi::Embedder*> g_embedder{nullptr};

// The first value of a one-row query, or its error.
std::string queryScalar(duckdb::DuckDB& db, const std::string& sql) {
    duckdb::Connection con(db);
    auto result = con.Query(sql);
    if (result->HasError()) {
        return result->GetError();
    }
    auto chunk = result->Fetch();
    return chunk && chunk->size() > 0 ? chunk->GetValue(0, 0).ToString() : std::string("(no rows)");
}

void onSignal(int) {
    g_stop.store(true);
}

crow::json::wvalue reloadResultJson(const flapi::EndpointsReloadResult& result) {
    crow::json::wvalue body;
    body["ok"] = result.ok;
    body["outcome"] = result.outcome == flapi::EndpointsReloadResult::Outcome::Published  ? "published"
                      : result.outcome == flapi::EndpointsReloadResult::Outcome::Conflict ? "conflict"
                                                                                           : "invalid";
    body["endpoint_count"] = result.endpoint_count;
    std::vector<crow::json::wvalue> errors;
    for (const auto& problem : result.errors) {
        crow::json::wvalue error;
        // Relative to template.path: two packs may both ship a tools.yaml.
        error["file"] = problem.relative_file;
        error["message"] = problem.message;
        errors.push_back(std::move(error));
    }
    body["errors"] = std::move(errors);
    const auto list = [](const std::vector<std::string>& items) {
        std::vector<crow::json::wvalue> values(items.begin(), items.end());
        return crow::json::wvalue(std::move(values));
    };
    body["warnings"] = list(result.warnings);
    body["added"] = list(result.added);
    body["removed"] = list(result.removed);
    return body;
}

int usage() {
    std::cerr << "usage: embed_host --config <flapi.yaml> --port <port> [--try-config <yaml>] "
                 "[--try-throwing-routes] [--extension-key <key>]... [--harden-host-database] [--lifecycle-checks] "
                 "[--destroy-while-serving] [--refuse-mcp-calls|--allow-mcp-calls|--throwing-mcp-authorizer] "
                 "[--refuse-mcp-tool <name>]... [--audit-hooks|--throwing-audit-hooks] [--mcp-only] "
                 "[--no-task-persistence] [--no-cloud-credentials] [--no-service-routes] [--max-request-body <n>] "
                 "[--cors-allow-origin <origin>]... [--cors-deny-all] [--reload-route]\n";
    return 2;
}

struct RecordedAuditState {
    struct CallRecord {
        std::string method;
        std::string name;
        std::string principal;
        bool authenticated = false;
        std::string endpoint;
        std::string outcome;
        std::string error_text;
        std::int64_t rows = 0;
        std::int64_t duration_ms = 0;
    };
    struct AuthFailureRecord {
        std::string url;
        std::string reason;
        std::string issuer;
        bool has_auth_header = false;
    };

    std::mutex mutex;
    std::vector<CallRecord> calls;
    std::vector<AuthFailureRecord> auth_failures;

    crow::json::wvalue toJson() {
        std::lock_guard<std::mutex> lock(mutex);
        crow::json::wvalue out;
        crow::json::wvalue calls_arr = crow::json::wvalue::list();
        for (size_t i = 0; i < calls.size(); ++i) {
            const auto& c = calls[i];
            crow::json::wvalue item;
            item["method"] = c.method;
            item["name"] = c.name;
            item["principal"] = c.principal;
            item["authenticated"] = c.authenticated;
            item["endpoint"] = c.endpoint;
            item["outcome"] = c.outcome;
            item["error_text"] = c.error_text;
            item["rows"] = c.rows;
            item["duration_ms"] = c.duration_ms;
            calls_arr[i] = std::move(item);
        }
        crow::json::wvalue auth_arr = crow::json::wvalue::list();
        for (size_t i = 0; i < auth_failures.size(); ++i) {
            const auto& f = auth_failures[i];
            crow::json::wvalue item;
            item["url"] = f.url;
            item["reason"] = f.reason;
            item["issuer"] = f.issuer;
            item["has_auth_header"] = f.has_auth_header;
            auth_arr[i] = std::move(item);
        }
        out["calls"] = std::move(calls_arr);
        out["auth_failures"] = std::move(auth_arr);
        return out;
    }
};

// The host's own view of its instance, printed so the tests can check what
// flAPI left behind.
std::string hostDatabases(duckdb::DuckDB& db) {
    return queryScalar(db, "SELECT string_agg(database_name, ', ' ORDER BY database_name) "
                           "FROM duckdb_databases() WHERE NOT internal");
}

std::string hostTables(duckdb::DuckDB& db) {
    return queryScalar(db, "SELECT coalesce(string_agg(table_name, ', ' ORDER BY table_name), '(none)') "
                           "FROM duckdb_tables()");
}

std::string hostSecrets(duckdb::DuckDB& db) {
    return queryScalar(db, "SELECT coalesce(string_agg(name, ', ' ORDER BY name), '(none)') FROM duckdb_secrets()");
}

// "<name>@<file>" of the endpoint a call resolves to, or "-".
std::string endpointIdentity(const flapi::EndpointConfig* endpoint) {
    if (endpoint == nullptr) {
        return "-";
    }
    std::string name = endpoint->isMCPTool()       ? endpoint->mcp_tool->name
                       : endpoint->isMCPResource() ? endpoint->mcp_resource->name
                       : endpoint->isMCPPrompt()   ? endpoint->mcp_prompt->name
                                                   : endpoint->urlPath;
    return name + "@" + std::filesystem::path(endpoint->config_file_path).filename().string();
}

std::string principalText(const flapi::McpPrincipal& principal) {
    if (!principal.authenticated) {
        return "-";
    }
    std::string roles;
    for (const auto& role : principal.roles) {
        roles += (roles.empty() ? "" : ",") + role;
    }
    return principal.subject + "[" + roles + "]";
}

std::string hostSetting(duckdb::DuckDB& db, const std::string& name) {
    return queryScalar(db, "SELECT current_setting('" + name + "')::VARCHAR");
}

}  // namespace

int main(int argc, char* argv[]) {
    flapi::Embedder::Options options;
    std::string try_config;
    bool try_throwing_routes = false;
    bool lifecycle_checks = false;
    bool destroy_while_serving = false;
    std::string mcp_authorizer;
    std::unordered_set<std::string> refused_mcp_tools;
    bool audit_hooks = false;
    bool throwing_audit_hooks = false;
    bool reload_route = false;
    for (int i = 1; i < argc; ++i) {
        const std::string flag = argv[i];
        const bool has_value = i + 1 < argc;
        if (flag == "--config" && has_value) {
            options.config_file = argv[++i];
        } else if (flag == "--port" && has_value) {
            options.port = std::atoi(argv[++i]);
        } else if (flag == "--try-config" && has_value) {
            try_config = argv[++i];
        } else if (flag == "--extension-key" && has_value) {
            options.endpoint_extension_keys.push_back(argv[++i]);
        } else if (flag == "--try-throwing-routes") {
            try_throwing_routes = true;
        } else if (flag == "--harden-host-database") {
            options.harden_host_database = true;
        } else if (flag == "--lifecycle-checks") {
            lifecycle_checks = true;
        } else if (flag == "--destroy-while-serving") {
            destroy_while_serving = true;
        } else if (flag == "--refuse-mcp-calls" || flag == "--allow-mcp-calls" || flag == "--throwing-mcp-authorizer") {
            mcp_authorizer = flag;
        } else if (flag == "--refuse-mcp-tool" && has_value) {
            refused_mcp_tools.insert(argv[++i]);
        } else if (flag == "--audit-hooks") {
            audit_hooks = true;
        } else if (flag == "--throwing-audit-hooks") {
            throwing_audit_hooks = true;
        } else if (flag == "--mcp-only") {
            options.mcp_only = true;
        } else if (flag == "--no-task-persistence") {
            options.persist_mcp_tasks = false;
        } else if (flag == "--no-cloud-credentials") {
            options.load_cloud_credentials = false;
        } else if (flag == "--no-service-routes") {
            options.service_routes = false;
        } else if (flag == "--max-request-body" && has_value) {
            options.max_request_body_bytes = static_cast<std::size_t>(std::stoull(argv[++i]));
        } else if (flag == "--cors-allow-origin" && has_value) {
            if (!options.cors_allow_origins) {
                options.cors_allow_origins.emplace();
            }
            options.cors_allow_origins->push_back(argv[++i]);
        } else if (flag == "--cors-deny-all") {
            options.cors_allow_origins.emplace();
        } else if (flag == "--reload-route") {
            reload_route = true;
        } else {
            return usage();
        }
    }
    if (options.config_file.empty() || options.port <= 0) {
        return usage();
    }

    // The host's own database. flAPI must serve what is in here.
    duckdb::DuckDB db(nullptr);
    {
        duckdb::Connection con(db);
        auto created = con.Query(
            "CREATE TABLE host_orders AS "
            "SELECT * FROM (VALUES (1, 'alpha', 10.5), (2, 'beta', 20.0), (3, 'gamma', 30.25)) "
            "AS t(order_id, customer, amount)");
        if (created->HasError()) {
            std::cerr << "embed_host: " << created->GetError() << "\n";
            return 1;
        }
    }

    auto audit_state = std::make_shared<RecordedAuditState>();

    // A route of the host's own, next to flAPI's endpoints.
    options.register_routes = [reload_route, audit_hooks, audit_state](flapi::FlapiApp& app) {
        CROW_ROUTE(app, "/host/ping")([] { return crow::response(200, "text/plain", "pong"); });
        if (audit_hooks) {
            CROW_ROUTE(app, "/host/audit")([audit_state] {
                crow::response response(200, audit_state->toJson().dump());
                response.set_header("Content-Type", "application/json");
                return response;
            });
        }
        if (reload_route) {
            // Host routes are not authenticated by flAPI: a real host guards this.
            CROW_ROUTE(app, "/host/reload").methods(crow::HTTPMethod::Post)([] {
                auto* embedder = g_embedder.load();
                if (embedder == nullptr) {
                    return crow::response(503, "text/plain", "not ready");
                }
                const auto result = embedder->reloadEndpoints();
                std::cerr << "embed_host: reload " << (result.ok ? "ok" : "refused") << std::endl;
                // 422: the files are wrong, a retry changes nothing; 409: another
                // writer raced the reload, a retry may succeed.
                const int status = result.ok ? 200
                                   : result.outcome == flapi::EndpointsReloadResult::Outcome::Conflict ? 409
                                                                                                        : 422;
                crow::response response(status, reloadResultJson(result).dump());
                response.set_header("Content-Type", "application/json");
                return response;
            });
        }
    };

    if (!mcp_authorizer.empty()) {
        options.authorize_mcp_call =
            [mcp_authorizer, refused_mcp_tools](const flapi::McpCall& call) -> std::optional<flapi::McpCallRefusal> {
            std::cerr << "embed_host: asked about " << call.method << " " << call.name
                      << " principal=" << principalText(call.principal)
                      << " endpoint=" << endpointIdentity(call.endpoint) << " arguments="
                      << (call.arguments ? crow::json::wvalue(*call.arguments).dump() : std::string("-"))
                      << std::endl;
            if (mcp_authorizer == "--throwing-mcp-authorizer") {
                throw std::runtime_error("the host's authorizer failed on purpose");
            }
            if (mcp_authorizer == "--allow-mcp-calls" && refused_mcp_tools.count(call.name) == 0) {
                return std::nullopt;
            }
            flapi::McpCallRefusal refusal;
            refusal.message = "HOST-001 refused: " + call.method + " " + call.name;
            crow::json::wvalue data;
            data["code"] = "refused";
            data["method"] = call.method;
            data["name"] = call.name;
            refusal.data_json = data.dump();
            return refusal;
        };
    }

    if (throwing_audit_hooks) {
        options.mcp_call_finished = [](const flapi::McpCall&, flapi::McpCallOutcome, const std::string&,
                                       std::int64_t, std::int64_t) {
            throw std::runtime_error("the host's call-finished audit hook failed on purpose");
        };
        options.mcp_auth_failed = [](const crow::request&, const std::string&, const std::string&) {
            throw std::runtime_error("the host's auth-failed audit hook failed on purpose");
        };
    } else if (audit_hooks) {
        options.mcp_call_finished = [audit_state](const flapi::McpCall& call,
                                                  flapi::McpCallOutcome outcome,
                                                  const std::string& error_text,
                                                  std::int64_t rows,
                                                  std::int64_t duration_ms) {
            const std::string outcome_str = (outcome == flapi::McpCallOutcome::Ok) ? "ok" : "error";
            std::cerr << "embed_host: mcp_call_finished " << call.method << " " << call.name
                      << " outcome=" << outcome_str << " rows=" << rows << " duration_ms=" << duration_ms
                      << std::endl;
            std::lock_guard<std::mutex> lock(audit_state->mutex);
            audit_state->calls.push_back(RecordedAuditState::CallRecord{
                call.method,
                call.name,
                principalText(call.principal),
                call.principal.authenticated,
                endpointIdentity(call.endpoint),
                outcome_str,
                error_text,
                rows,
                duration_ms,
            });
        };
        options.mcp_auth_failed = [audit_state](const crow::request& req,
                                                const std::string& reason,
                                                const std::string& issuer) {
            std::cerr << "embed_host: mcp_auth_failed url=" << req.url
                      << " reason=" << reason << " issuer=" << issuer << std::endl;
            std::lock_guard<std::mutex> lock(audit_state->mutex);
            audit_state->auth_failures.push_back(RecordedAuditState::AuthFailureRecord{
                req.url,
                reason,
                issuer,
                !req.get_header_value("Authorization").empty(),
            });
        };
    }

    if (!try_config.empty() || try_throwing_routes) {
        auto first = options;
        if (!try_config.empty()) {
            first.config_file = try_config;
        }
        if (try_throwing_routes) {
            first.register_routes = [](flapi::FlapiApp&) {
                throw std::runtime_error("the host's routes failed on purpose");
            };
        }
        try {
            flapi::Embedder attempt(db, first);
            std::cerr << "embed_host: first attempt succeeded\n";
        } catch (const std::exception& e) {
            std::cerr << "embed_host: first attempt failed: " << e.what() << "\n";
        }
        std::cerr << "embed_host: host databases after the first attempt: " << hostDatabases(db) << "\n";
    }

    std::unique_ptr<flapi::Embedder> flapi;
    try {
        flapi = std::make_unique<flapi::Embedder>(db, options);
    } catch (const std::exception& e) {
        std::cerr << "embed_host: " << e.what() << "\n";
        return 1;
    }
    g_embedder.store(flapi.get());
    std::cerr << "embed_host: host lock_configuration=" << hostSetting(db, "lock_configuration") << "\n";

    if (lifecycle_checks) {
        try {
            flapi::Embedder second(db, options);
            std::cerr << "embed_host: second Embedder: constructed\n";
        } catch (const std::exception& e) {
            std::cerr << "embed_host: second Embedder: " << e.what() << "\n";
        }
    }

    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    std::thread watcher([&flapi, destroy_while_serving] {
        while (!g_stop.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (destroy_while_serving) {
            g_embedder.store(nullptr);
            flapi.reset();   // ~Embedder stops the server and waits for serve() to return
            std::cerr << "embed_host: Embedder destroyed while serving\n";
        } else {
            flapi->stop();
        }
    });

    int rc = 0;
    // With --destroy-while-serving the Embedder is destroyed while this call
    // runs; that is the case under test, so call through a raw pointer.
    auto* serving = flapi.get();
    try {
        serving->serve();
    } catch (const std::exception& e) {
        std::cerr << "embed_host: " << e.what() << "\n";
        rc = 1;
    }
    g_stop.store(true);
    watcher.join();

    if (lifecycle_checks && flapi) {
        try {
            flapi->serve();
            std::cerr << "embed_host: second serve(): returned\n";
        } catch (const std::exception& e) {
            std::cerr << "embed_host: second serve(): " << e.what() << "\n";
        }
    }
    g_embedder.store(nullptr);
    flapi.reset();
    std::cerr << "embed_host: host databases after flAPI: " << hostDatabases(db) << "\n";
    std::cerr << "embed_host: host tables after flAPI: " << hostTables(db) << "\n";
    std::cerr << "embed_host: host secrets after flAPI: " << hostSecrets(db) << "\n";
    if (lifecycle_checks) {
        try {
            flapi::Embedder again(db, options);
            std::cerr << "embed_host: a new Embedder after the first: constructed\n";
        } catch (const std::exception& e) {
            std::cerr << "embed_host: a new Embedder after the first: " << e.what() << "\n";
        }
    }
    return rc;
}
