#pragma once

#include <duckdb.h>
#include <utility>

#include "duckdb_raii.hpp"

namespace flapi {

/// RAII wrapper for a duckdb_connection handle.
class DashboardDuckConnection {
public:
    DashboardDuckConnection() noexcept = default;
    explicit DashboardDuckConnection(duckdb_connection conn) noexcept : conn_(conn) {}
    ~DashboardDuckConnection() { reset(); }

    DashboardDuckConnection(const DashboardDuckConnection&) = delete;
    DashboardDuckConnection& operator=(const DashboardDuckConnection&) = delete;

    DashboardDuckConnection(DashboardDuckConnection&& other) noexcept : conn_(other.conn_) {
        other.conn_ = nullptr;
    }
    DashboardDuckConnection& operator=(DashboardDuckConnection&& other) noexcept {
        if (this != &other) {
            reset();
            conn_ = other.conn_;
            other.conn_ = nullptr;
        }
        return *this;
    }

    duckdb_connection get() const noexcept { return conn_; }
    explicit operator bool() const noexcept { return conn_ != nullptr; }

    void reset() noexcept {
        if (conn_) {
            duckdb_disconnect(&conn_);
            conn_ = nullptr;
        }
    }

private:
    duckdb_connection conn_ = nullptr;
};

/// RAII wrapper for a duckdb_prepared_statement handle.
class DashboardDuckPrepared {
public:
    DashboardDuckPrepared() noexcept = default;
    explicit DashboardDuckPrepared(duckdb_prepared_statement stmt) noexcept : stmt_(stmt) {}
    ~DashboardDuckPrepared() { reset(); }

    DashboardDuckPrepared(const DashboardDuckPrepared&) = delete;
    DashboardDuckPrepared& operator=(const DashboardDuckPrepared&) = delete;

    DashboardDuckPrepared(DashboardDuckPrepared&& other) noexcept : stmt_(other.stmt_) {
        other.stmt_ = nullptr;
    }
    DashboardDuckPrepared& operator=(DashboardDuckPrepared&& other) noexcept {
        if (this != &other) {
            reset();
            stmt_ = other.stmt_;
            other.stmt_ = nullptr;
        }
        return *this;
    }

    duckdb_prepared_statement get() const noexcept { return stmt_; }
    duckdb_prepared_statement* out() noexcept { return &stmt_; }
    explicit operator bool() const noexcept { return stmt_ != nullptr; }

    void reset() noexcept {
        if (stmt_) {
            duckdb_destroy_prepare(&stmt_);
            stmt_ = nullptr;
        }
    }

private:
    duckdb_prepared_statement stmt_ = nullptr;
};

}  // namespace flapi
