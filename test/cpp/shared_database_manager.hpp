#pragma once

#include <memory>

#include "database_manager.hpp"

namespace flapi::test {

// The DatabaseManager the unit tests share. flAPI itself has no global one: the
// server and flapi::Embedder each create theirs and hand it to what needs it.
inline std::shared_ptr<DatabaseManager> SharedDatabaseManager() {
    static const auto instance = std::make_shared<DatabaseManager>();
    return instance;
}

}  // namespace flapi::test
