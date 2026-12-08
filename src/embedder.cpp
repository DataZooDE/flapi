#include "embedder.hpp"

#include <stdexcept>

namespace flapi {

struct Embedder::Impl {};

Embedder::Embedder(duckdb::DuckDB&, Options) {
    throw std::logic_error("flapi::Embedder is not implemented yet");
}

Embedder::~Embedder() = default;

void Embedder::serve() {}

void Embedder::stop() {}

}  // namespace flapi
