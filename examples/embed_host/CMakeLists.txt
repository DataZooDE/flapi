# A host program that embeds flAPI on its own DuckDB instance (flapi::Embedder).
# Built with the tests: test/integration/test_embed_host.py runs it.
add_executable(embed_host main.cpp ${DUCKDB_STATIC_EXTENSION_AUTOREGISTER})
target_link_libraries(embed_host PRIVATE flapi-lib)
if(FLAPI_STRIP_BINARY AND NOT APPLE AND NOT MSVC)
    target_link_options(embed_host PRIVATE "LINKER:--strip-all")
endif()
