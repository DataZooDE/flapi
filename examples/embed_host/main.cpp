// A host program that embeds flAPI on its own DuckDB instance.
//
//     embed_host --config <flapi.yaml> --port <port>
//
// It opens an in-memory DuckDB, creates and fills `host_orders` in it, then
// hands the instance to flAPI, which serves the configuration's endpoints over
// that table. SIGINT/SIGTERM stop it. test/integration/test_embed_host.py
// drives it as a real process.

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <thread>

#include "duckdb.hpp"
#include "embedder.hpp"

namespace {

std::atomic<bool> g_stop{false};

void onSignal(int) {
    g_stop.store(true);
}

int usage() {
    std::cerr << "usage: embed_host --config <flapi.yaml> --port <port>\n";
    return 2;
}

}  // namespace

int main(int argc, char* argv[]) {
    flapi::Embedder::Options options;
    for (int i = 1; i + 1 < argc; i += 2) {
        const std::string flag = argv[i];
        if (flag == "--config") {
            options.config_file = argv[i + 1];
        } else if (flag == "--port") {
            options.port = std::atoi(argv[i + 1]);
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

    std::unique_ptr<flapi::Embedder> flapi;
    try {
        flapi = std::make_unique<flapi::Embedder>(db, options);
    } catch (const std::exception& e) {
        std::cerr << "embed_host: " << e.what() << "\n";
        return 1;
    }

    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    std::thread watcher([&flapi] {
        while (!g_stop.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        flapi->stop();
    });

    int rc = 0;
    try {
        flapi->serve();
    } catch (const std::exception& e) {
        std::cerr << "embed_host: " << e.what() << "\n";
        rc = 1;
    }
    g_stop.store(true);
    watcher.join();
    return rc;
}
