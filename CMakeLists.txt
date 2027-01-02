cmake_minimum_required(VERSION 3.15)
set(CMAKE_WARN_DEPRECATED OFF CACHE BOOL "" FORCE)

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Windows-specific settings
if(WIN32)
    # Use static runtime libraries for Windows builds (/MT, matching DuckDB)
    add_definitions(-D_WIN32_WINNT=0x0601)  # Target Windows 7 or later

    # Set vcpkg triplet for Windows
    if(NOT DEFINED VCPKG_TARGET_TRIPLET)
        if(MINGW)
            set(VCPKG_TARGET_TRIPLET "x64-mingw-dynamic" CACHE STRING "")
        else()
            set(VCPKG_TARGET_TRIPLET "x64-windows-static" CACHE STRING "")
        endif()
    endif()

    # Force static CRT (/MT) to match DuckDB's unconditional
    # set(CMAKE_MSVC_RUNTIME_LIBRARY ...) in duckdb/CMakeLists.txt:62.
    # vcpkg's toolchain only sets /MT for packages; flapi's own targets need
    # this explicit setting or MSVC defaults to /MD → LNK2038 at link time.
    if(NOT MINGW)
        set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>" CACHE STRING "")
    endif()
endif()

if(APPLE)
    # On macOS, automatically detect and use native architecture if not specified
    if(NOT CMAKE_OSX_ARCHITECTURES)
        execute_process(COMMAND uname -m OUTPUT_VARIABLE HOST_ARCH OUTPUT_STRIP_TRAILING_WHITESPACE)
        set(CMAKE_OSX_ARCHITECTURES ${HOST_ARCH})
    endif()
    
    # Set vcpkg triplet based on architecture
    if(CMAKE_OSX_ARCHITECTURES MATCHES "arm64")
        set(VCPKG_TARGET_TRIPLET "arm64-osx")
    else()
        set(VCPKG_TARGET_TRIPLET "x64-osx")
    endif()
    
    # Set paths based on triplet
    set(OPENSSL_ROOT_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg/installed/${VCPKG_TARGET_TRIPLET}")
    set(CMAKE_PREFIX_PATH "${CMAKE_PREFIX_PATH};${CMAKE_CURRENT_SOURCE_DIR}/vcpkg/installed/${VCPKG_TARGET_TRIPLET}/share")
    
    message(STATUS "Building for architecture: ${CMAKE_OSX_ARCHITECTURES}")
    message(STATUS "Using vcpkg triplet: ${VCPKG_TARGET_TRIPLET}")
endif()

if(UNIX AND NOT APPLE)
    message(STATUS "Cross compile env variable: $ENV{FLAPI_CROSS_COMPILE}")

    # Check for cross-compilation before project() is called
    if(DEFINED ENV{FLAPI_CROSS_COMPILE} AND "$ENV{FLAPI_CROSS_COMPILE}" STREQUAL "arm64")
        set(CMAKE_SYSTEM_NAME Linux)
        set(CMAKE_SYSTEM_PROCESSOR arm64)
        set(CMAKE_C_COMPILER aarch64-linux-gnu-gcc)
        set(CMAKE_CXX_COMPILER aarch64-linux-gnu-g++)
        set(CMAKE_FIND_ROOT_PATH aarch64-linux-gnu)
        set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
        set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
        set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
        set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

        # Set vcpkg triplets for cross-compilation
        set(VCPKG_TARGET_TRIPLET "arm64-linux")
        set(VCPKG_HOST_TRIPLET "x64-linux")
        
        # Set up search paths for cross-compiled packages
        set(CMAKE_PREFIX_PATH
            "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg/installed/${VCPKG_TARGET_TRIPLET}"
            "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg/installed/${VCPKG_TARGET_TRIPLET}/share"
            "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg/installed/${VCPKG_TARGET_TRIPLET}/lib/cmake"
        )
        set(CMAKE_FIND_ROOT_PATH
            ${CMAKE_FIND_ROOT_PATH}
            "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg/installed/${VCPKG_TARGET_TRIPLET}"
        )
        
        # Set pkg-config path for cross-compilation
        set(ENV{PKG_CONFIG_PATH} "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg/installed/${VCPKG_TARGET_TRIPLET}/lib/pkgconfig")
        set(ENV{PKG_CONFIG_LIBDIR} "${CMAKE_CURRENT_SOURCE_DIR}/vcpkg/installed/${VCPKG_TARGET_TRIPLET}/lib")
        
        message(STATUS "Cross-compiling for arm64")
    else()
        set(VCPKG_TARGET_TRIPLET "x64-linux")
        message(STATUS "Building for native architecture: x86_64")
    endif()

    message(STATUS "Target triplet: ${VCPKG_TARGET_TRIPLET}")
    message(STATUS "Host triplet: ${VCPKG_HOST_TRIPLET}")
    message(STATUS "VCPKG root: $ENV{VCPKG_ROOT}")
    message(STATUS "Toolchain file: $ENV{VCPKG_TOOLCHAIN_PATH}")
endif()

# Set vcpkg toolchain file
if (DEFINED ENV{VCPKG_TOOLCHAIN_PATH})
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_TOOLCHAIN_PATH}" CACHE STRING "Vcpkg toolchain file")
else()
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "Vcpkg toolchain file")
endif()

# Set project name and version
project(flAPI VERSION 26.06.11 LANGUAGES CXX)

# Resolve the version string baked into the binary (FLAPI_VERSION), used for
# telemetry app_version and `flapi --version`. Priority:
#   1. -DFLAPI_VERSION_OVERRIDE=...  (set by CI from the git tag)
#   2. `git describe --tags --dirty` (meaningful versions for local dev builds)
#   3. "latest"                       (fallback: source tarball / no git)
# A leading "v" is stripped so the binary reports clean semver (e.g. 0.4.0),
# matching the wheel pipeline.
if(FLAPI_VERSION_OVERRIDE)
    set(FLAPI_VERSION_STR "${FLAPI_VERSION_OVERRIDE}")
else()
    execute_process(
        COMMAND git describe --tags --dirty --always
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        OUTPUT_VARIABLE FLAPI_VERSION_STR
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET)
    if(NOT FLAPI_VERSION_STR)
        set(FLAPI_VERSION_STR "latest")
    endif()
endif()
string(REGEX REPLACE "^v" "" FLAPI_VERSION_STR "${FLAPI_VERSION_STR}")
message(STATUS "flAPI version (FLAPI_VERSION): ${FLAPI_VERSION_STR}")

# Basic settings
# C++20, project-wide and deliberately.
#
# opentelemetry-cpp pulls in abseil, and abseil's exported targets carry
# INTERFACE_COMPILE_FEATURES "cxx_std_20" (ABSL_PROPAGATE_CXX_STD) because the
# vcpkg abseil binaries are themselves built as C++20. Linking otel PRIVATE into
# flapi-lib therefore raised *only* flapi-lib to C++20 while flapi_tests stayed
# at C++17 - a silent ABI mismatch across the lib/test boundary that corrupted
# struct layouts (it segfaulted auth_middleware_test reading EndpointConfig).
#
# Consuming C++20-built abseil from C++17 translation units is the underlying
# hazard, so the fix is one standard everywhere rather than suppressing the
# propagation. DuckDB is unaffected: flAPI talks to it through its C API, and it
# sets its own standard in duckdb/CMakeLists.txt.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_THREAD_PREFER_PTHREAD TRUE)
set(THREADS_PREFER_PTHREAD_FLAG TRUE)
set(CROW_ENABLE_COMPRESSION ON)
# W3.2: enable Crow's SSL/TLS support so `app.ssl_file()` is compiled in.
# OpenSSL is already a required dependency; turning this on has no runtime
# cost when `enforce-https.enabled` is false.
add_compile_definitions(CROW_ENABLE_SSL)
# CROW_ENABLE_COMPRESSION changes crow::response's layout. It must be defined
# for every translation unit, not per-header, or TUs that reach <crow.h> by a
# different include order disagree about the layout (an ODR violation that
# silently corrupts response state across the lib/test boundary).
add_compile_definitions(CROW_ENABLE_COMPRESSION)

# FLAPI_WITH_TRACING changes the layout of flapi::SpanScope, which is embedded in
# TracingMiddleware::context and therefore in the Crow middleware tuple instantiated
# across several TUs. Like CROW_ENABLE_COMPRESSION above, it must be global and
# defined before any add_subdirectory(), never target-scoped.
option(FLAPI_WITH_TRACING "Build with OpenTelemetry tracing support" ON)
# The value travels in a GENERATED header rather than only as a -D, so a target
# that forgets the define gets a compile error on the missing header instead of a
# silently different SpanScope layout. The global define stays as well, because
# the header is included from headers that some TUs reach indirectly.
if(FLAPI_WITH_TRACING)
    add_compile_definitions(FLAPI_WITH_TRACING=1)
else()
    add_compile_definitions(FLAPI_WITH_TRACING=0)
endif()
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/include/flapi_build_config.hpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/flapi_build_config.hpp"
    @ONLY)
include_directories("${CMAKE_CURRENT_BINARY_DIR}/generated")

# Compiler flags
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    # Disable unused parameter warnings but keep other warnings
    set(COMMON_FLAGS "-Wall -Wextra -Wno-unused-parameter -Wno-redundant-move -Wno-maybe-uninitialized -Wno-cpp -Wno-type-limits")
    
    if(CMAKE_BUILD_TYPE STREQUAL "Debug")
        set(SANITIZER_FLAGS "-fsanitize=address,undefined -fno-omit-frame-pointer")
        set(ENABLE_SANITIZER FALSE)
        set(ENABLE_UBSAN FALSE)
        
        if(APPLE AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
            # Disable sanitizers on macOS/Clang
            set(SANITIZER_FLAGS "-fno-omit-frame-pointer")
            add_definitions(-DDUCKDB_NO_SANITIZER)
        endif()
        
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${COMMON_FLAGS} -O0 -g ${SANITIZER_FLAGS}")
        set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} ${SANITIZER_FLAGS}")
    else()
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} ${COMMON_FLAGS} -O2")
    endif()
endif()

# Linux-specific linker flags
if(UNIX AND NOT APPLE)
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--as-needed -Wl,--no-undefined")
    set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -Wl,--as-needed -Wl,--no-undefined")

    # Check if mold linker is available
    find_program(MOLD_LINKER mold)

    if(MOLD_LINKER)
        message(STATUS "mold linker found: ${MOLD_LINKER}")
        set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -fuse-ld=mold")
        set(CMAKE_SHARED_LINKER_FLAGS "${CMAKE_SHARED_LINKER_FLAGS} -fuse-ld=mold")
    else()
        message(STATUS "mold linker NOT found, using default linker.")
    endif()
endif()

option(ENABLE_SANITIZER "Enable address sanitizer." TRUE)
option(ENABLE_THREAD_SANITIZER "Enable thread sanitizer." FALSE)
option(ENABLE_UBSAN "Enable undefined behavior sanitizer." TRUE)

# Find dependencies
find_package(OpenSSL REQUIRED CONFIG)
find_package(Threads REQUIRED)
find_package(Catch2 CONFIG REQUIRED)
find_package(Crow CONFIG REQUIRED)
find_package(jwt-cpp CONFIG REQUIRED)
find_package(argparse CONFIG REQUIRED)
find_package(fmt CONFIG REQUIRED)
find_package(CURL CONFIG REQUIRED)
find_package(LibArchive REQUIRED)
if(FLAPI_WITH_TRACING)
    find_package(opentelemetry-cpp CONFIG REQUIRED)
endif()

include(FetchContent)
FetchContent_Declare(
  yaml-cpp
  GIT_REPOSITORY https://github.com/jbeder/yaml-cpp.git
  GIT_TAG 2f86d13
)
FetchContent_MakeAvailable(yaml-cpp)

# Add nanoarrow for Arrow IPC streaming support
set(NANOARROW_IPC ON CACHE BOOL "Build nanoarrow IPC extension")
set(NANOARROW_IPC_WITH_ZSTD ON CACHE BOOL "Build nanoarrow with ZSTD compression")
set(NANOARROW_IPC_WITH_LZ4 ON CACHE BOOL "Build nanoarrow with LZ4 compression")
set(NANOARROW_BUILD_TESTS OFF CACHE BOOL "Disable nanoarrow tests")
FetchContent_Declare(
  nanoarrow
  GIT_REPOSITORY https://github.com/apache/arrow-nanoarrow.git
  GIT_TAG apache-arrow-nanoarrow-0.7.0
)
FetchContent_MakeAvailable(nanoarrow)

find_package(AWSSDK CONFIG COMPONENTS core secretsmanager REQUIRED)

# Find compression libraries for Arrow IPC compression
find_package(zstd CONFIG REQUIRED)
find_package(lz4 CONFIG REQUIRED)

# Add DuckDB
set(DUCKDB_EXPLICIT_VERSION 2.0.1)
if (WIN32)
    set(DUCKDB_EXPLICIT_PLATFORM "windows_amd64")
endif()

# DuckDB is built at C++17, NOT flAPI's C++20.
#
# flAPI needs C++20 because abseil (via opentelemetry-cpp) exports cxx_std_20 and
# a split standard across flAPI's own targets is an ABI mismatch. DuckDB has no
# such requirement, and forcing it to C++20 breaks the MSVC build:
# duckdb/src/common/exception.cpp:51 guards std::uncaught_exception() with
# `#if __cplusplus >= 201703L`, but MSVC reports __cplusplus as 199711L unless
# /Zc:__cplusplus is passed - so MSVC always takes the else branch, and C++20
# REMOVED std::uncaught_exception(). It compiled at C++17 (deprecated but
# present) and fails at C++20.
#
# Safe to differ because flAPI talks to DuckDB through its C API (duckdb.h), so
# there is no C++ ABI surface between them. add_subdirectory gets its own scope,
# so restoring the value afterwards keeps flAPI's own targets at C++20.
set(FLAPI_CXX_STANDARD ${CMAKE_CXX_STANDARD})
set(CMAKE_CXX_STANDARD 17)
# flAPI never builds DuckDB's own test runner. Since DuckDB 2.0 its test/api/cpp/CMakeLists.txt
# resolves sources against the TOP-LEVEL source dir (tools/cpp/tests/...), so configuring it
# from a parent project fails; turning it off is correct and faster.
set(BUILD_UNITTESTS OFF CACHE BOOL "" FORCE)
add_subdirectory(duckdb EXCLUDE_FROM_ALL)
set(CMAKE_CXX_STANDARD ${FLAPI_CXX_STANDARD})

# Expose DuckDB paths for posthog-telemetry submodule
set(DUCKDB_SRC_INCLUDE "${CMAKE_CURRENT_SOURCE_DIR}/duckdb/src/include")
set(DUCKDB_THIRD_PARTY "${CMAKE_CURRENT_SOURCE_DIR}/duckdb/third_party")
add_subdirectory(third_party/posthog-telemetry)
if(APPLE)
    # DuckDB 2.0's httplib (0.53) reads root certificates from the macOS keychain by default, which
    # needs -framework Security; posthog-telemetry links only IOKit/CoreFoundation. Keep the
    # previous behaviour (OpenSSL's own store) instead of relying on Security being pulled in.
    target_compile_definitions(posthog_telemetry PRIVATE CPPHTTPLIB_DISABLE_MACOSX_AUTOMATIC_ROOT_CERTIFICATES)
endif()

# Feedback banner (header-only). Telemetry ON so a printed banner counts as a
# banner_shown event through the instance configured above; the include dir is
# carried explicitly because posthog_telemetry is linked without exporting its
# headers to every consumer here.
set(DATAZOO_BANNER_TELEMETRY ON CACHE BOOL "" FORCE)
set(DATAZOO_BANNER_TELEMETRY_INCLUDE_DIR
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/posthog-telemetry/include CACHE PATH "" FORCE)
add_subdirectory(third_party/datazoo-banner)
include_directories(${CMAKE_CURRENT_SOURCE_DIR}/third_party/datazoo-banner/include)

# Include directories
find_path(JWT_CPP_INCLUDE_DIRS "jwt-cpp/base.h")
include_directories(
    src/include
    ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/src/include
    ${CROW_INCLUDE_DIRS}
    ${JWT_CPP_INCLUDE_DIRS}
    ${AWSSDK_INCLUDE_DIRS}
)

# Add web UI
# message(STATUS "Adding web UI subdirectory...")
# add_subdirectory(web)
# message(STATUS "Web UI subdirectory added")


# Swagger UI for /doc: the vendored swagger-ui-dist files are compiled into the
# binary (about 1.8 MB), so the page works offline and on air-gapped hosts.
set(FLAPI_SWAGGER_UI_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/swagger-ui-dist")
set(FLAPI_SWAGGER_UI_FILES
    "swagger-ui.css:text/css"
    "swagger-ui-bundle.js:application/javascript"
    "swagger-ui-standalone-preset.js:application/javascript")
set(FLAPI_SWAGGER_UI_CPP "${CMAKE_CURRENT_BINARY_DIR}/generated/swagger_ui_assets_data.cpp")
# `;` would split the argument on the command line; the script turns `,` back.
string(REPLACE ";" "," FLAPI_SWAGGER_UI_FILES_ARG "${FLAPI_SWAGGER_UI_FILES}")
add_custom_command(
    OUTPUT "${FLAPI_SWAGGER_UI_CPP}"
    COMMAND ${CMAKE_COMMAND}
            "-DDIR=${FLAPI_SWAGGER_UI_DIR}"
            "-DOUT=${FLAPI_SWAGGER_UI_CPP}"
            "-DFILES=${FLAPI_SWAGGER_UI_FILES_ARG}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_swagger_assets.cmake"
    DEPENDS "${FLAPI_SWAGGER_UI_DIR}/swagger-ui.css"
            "${FLAPI_SWAGGER_UI_DIR}/swagger-ui-bundle.js"
            "${FLAPI_SWAGGER_UI_DIR}/swagger-ui-standalone-preset.js"
            "${CMAKE_CURRENT_SOURCE_DIR}/scripts/embed_swagger_assets.cmake"
    COMMENT "flapi: embedding Swagger UI assets")

# Create flapi-lib
add_library(flapi-lib STATIC
    "${FLAPI_SWAGGER_UI_CPP}"
    src/yaml_text_patch.cpp
    src/api_server.cpp
    src/archive_io.cpp
    src/audit_logger.cpp
    src/bundle_locator.cpp
    src/auth_middleware.cpp
    src/embedder.cpp
    src/server_startup.cpp
    src/cache_manager.cpp
    src/cache_refresh_command.cpp
    src/database_health.cpp
    src/extension_installer.cpp
    src/external_access_policy.cpp
    src/database_manager_cache_adapter.cpp
    src/duckdb_embed_fs.cpp
    src/config_loader.cpp
    src/dashboard_loader.cpp
    src/dashboard_executor.cpp
    src/dashboard_fallback.cpp
    src/dashboard_view.cpp
    src/dashboard_app_handler.cpp
    src/endpoint_repository.cpp
    src/config_manager.cpp
    src/config_service.cpp
    src/cors_middleware.cpp
    src/cors_policy.cpp
    src/embedded_archive_file_provider.cpp
    src/database_manager.cpp
    src/endpoint_config_parser.cpp
    src/extended_yaml_parser.cpp
    src/heartbeat_worker.cpp
    src/job_engine.cpp
    src/macho_bundle.cpp
    src/open_api_doc_generator.cpp
    src/pack.cpp
    src/password_hasher.cpp
    src/path_utils.cpp
    src/query_executor.cpp
    src/request_handler.cpp
    src/request_validator.cpp
    src/rate_limit_key_builder.cpp
    src/rate_limit_middleware.cpp
    src/runtime_metrics.cpp
    src/mcp_authorization_policy.cpp
    src/mcp_description_scanner.cpp
    src/mcp_dry_run.cpp
    src/mcp_response_shaper.cpp
    src/prepared_template_rewriter.cpp
    src/prepared_value_converter.cpp
    src/route_translator.cpp
    src/security_auditor.cpp
    src/selfpath.cpp
    src/sql_parameter_classifier.cpp
    src/sql_template_processor.cpp
    src/count_cache.cpp
    src/mustache_syntax_check.cpp
    src/template_secrets.cpp
    src/sql_utils.cpp
    src/mcp_tool_handler.cpp
    src/mcp_tool_rate_limiter.cpp
    src/mcp_route_handlers.cpp
    src/mcp_session_manager.cpp
    src/mcp_client_capabilities.cpp
    src/mcp_schema_builder.cpp
    src/mcp_header_validation.cpp
    src/mcp_task_manager.cpp
    src/config_tool_adapter.cpp
    src/mcp_content_types.cpp
    src/mcp_auth_handler.cpp
    src/oidc_discovery_client.cpp
    src/oidc_jwks_manager.cpp
    src/oidc_auth_handler.cpp
    src/oidc_handler_registry.cpp
    src/oidc_provider_presets.cpp
    src/http_client.cpp
    src/config_token_utils.cpp
    src/type_converter.cpp
    src/vfs_adapter.cpp
    src/path_validator.cpp
    src/vfs_health_checker.cpp
    src/caching_file_provider.cpp
    src/credential_manager.cpp
    src/flapi_telemetry.cpp
    src/flapi_log_handler.cpp
    src/request_context.cpp
    src/time_utils.cpp
    src/trace_context.cpp
    src/trace_capture_policy.cpp
    src/redaction.cpp
    src/duckdb_http_log_sink.cpp
    src/handler_pool.cpp
    src/in_flight_registry.cpp
    src/tracing_config.cpp
    src/request_context_middleware.cpp
)

# Ensure web_ui is built before flapi-lib
#message(STATUS "Setting up web UI dependencies...")
#add_dependencies(flapi-lib web_ui)

# Link against web_ui to get its include directories
#target_link_libraries(flapi-lib PUBLIC web_ui_lib)
#message(STATUS "Web UI dependencies configured")

# DuckDB 2.0 links its static extensions and capabilities into the SHARED `duckdb` target only;
# duckdb_static is a bare archive. Link them into flapi-lib ourselves, BEFORE duckdb_static
# (the archives must precede libduckdb_static.a), and register them from the executables via
# DUCKDB_STATIC_EXTENSION_AUTOREGISTER (an object compiled into the program, not an archive,
# or the linker drops it). flapi-lib's own generated loader defines the register function.
enable_language(C)  # the generated static extension loader is a C source
set(DUCKDB_MODULE_BASE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/duckdb)  # used by duckdb_write_static_extension_loader
# Link the extension ARCHIVES by file, not by target: the targets export their include
# directories (parquet re-exports DuckDB's namespaced zstd headers, which shadow the real
# <zstd.h> flAPI's Arrow code needs), and neither $<LINK_ONLY:> nor BEFORE keeps those out.
# DuckDB 2.0 links core_functions, parquet, json and icu statically by default, but into the shared
# libduckdb only, not into duckdb_static, which is what flAPI links. 1.5.5 had ICU built into the core
# and flAPI fetched core_functions/parquet/json at runtime; linking the set DuckDB itself treats as
# essential makes a fresh host and the unit tests hermetic (no download for the basics) and keeps
# timezone handling working without an extension directory.
set(FLAPI_STATIC_EXTENSIONS core_functions parquet json icu)
set(FLAPI_STATIC_CAPABILITIES httplib loadable_extensions local_extension_repository)
set(FLAPI_STATIC_EXT_FILES "")
set(FLAPI_STATIC_EXT_DEPS "")
foreach(EXT IN LISTS FLAPI_STATIC_EXTENSIONS)
    list(APPEND FLAPI_STATIC_EXT_FILES $<TARGET_FILE:${EXT}_extension>)
    list(APPEND FLAPI_STATIC_EXT_DEPS ${EXT}_extension)
endforeach()
foreach(CAP IN LISTS FLAPI_STATIC_CAPABILITIES)
    list(APPEND FLAPI_STATIC_EXT_FILES $<TARGET_FILE:duckdb_${CAP}>)
    list(APPEND FLAPI_STATIC_EXT_DEPS duckdb_${CAP})
endforeach()
add_dependencies(flapi-lib ${FLAPI_STATIC_EXT_DEPS})
target_link_libraries(flapi-lib PUBLIC ${FLAPI_STATIC_EXT_FILES})
set(FLAPI_EXT_LOADER "${CMAKE_CURRENT_BINARY_DIR}/flapi_static_extension_loader.c")
duckdb_write_static_extension_loader(${FLAPI_EXT_LOADER} ${FLAPI_STATIC_CAPABILITIES} ${FLAPI_STATIC_EXTENSIONS})
target_sources(flapi-lib PRIVATE ${FLAPI_EXT_LOADER})
set(DUCKDB_STATIC_EXTENSION_AUTOREGISTER
    ${CMAKE_CURRENT_SOURCE_DIR}/duckdb/extension/loader/static_extension_autoregister.cpp)

# Link libraries to flapi-lib
target_link_libraries(flapi-lib PUBLIC
    duckdb_static
    Crow::Crow
    yaml-cpp::yaml-cpp
    jwt-cpp::jwt-cpp
    argparse::argparse
    OpenSSL::Crypto
    OpenSSL::SSL
    ${AWSSDK_LIBRARIES}
    fmt::fmt
    CURL::libcurl
    LibArchive::LibArchive
    nanoarrow::nanoarrow
    nanoarrow::nanoarrow_ipc
    $<IF:$<TARGET_EXISTS:zstd::libzstd_shared>,zstd::libzstd_shared,zstd::libzstd_static>
    $<IF:$<TARGET_EXISTS:lz4::lz4>,lz4::lz4,lz4::lz4_shared>
    posthog_telemetry
)

# Exactly one of each twin is compiled. Both define the same versioned-namespace
# anchor symbol, so a mixed build fails to link rather than disagreeing silently
# about SpanScope's layout.
if(FLAPI_WITH_TRACING)
    target_sources(flapi-lib PRIVATE src/trace_scope.cpp src/flapi_tracing.cpp)
else()
    target_sources(flapi-lib PRIVATE src/trace_scope_off.cpp src/flapi_tracing_off.cpp)
endif()

# opentelemetry-cpp is linked PRIVATE - the one exception to the PUBLIC block above.
# Its headers must never reach src/include/*, so nothing downstream needs them and
# protobuf/abseil stay out of the test binary's link surface.
if(FLAPI_WITH_TRACING)
    target_link_libraries(flapi-lib PRIVATE
        opentelemetry-cpp::trace
        opentelemetry-cpp::resources
        opentelemetry-cpp::otlp_http_exporter
        opentelemetry-cpp::otlp_file_exporter
    )
endif()

target_compile_definitions(flapi-lib PRIVATE
    FLAPI_VERSION="${FLAPI_VERSION_STR}"
)
# Crow's App::run() registers /static/<path>, serving files under ./static
# relative to the working directory, unless CROW_DISABLE_STATIC_DIR is defined.
# flAPI serves no such directory, and a route nobody configured must not exist
# before authentication. PUBLIC: the flapi binary, the tests and every host
# that links flapi-lib (flapi::Embedder) compile crow.h the same way - App::run()
# is an inline template, so a TU that saw a different definition would also
# break the one-definition rule.
target_compile_definitions(flapi-lib PUBLIC CROW_DISABLE_STATIC_DIR)

# Add RPATH settings for macOS
if(APPLE)
    set(CMAKE_INSTALL_RPATH "@executable_path/../lib")
    set(CMAKE_BUILD_WITH_INSTALL_RPATH TRUE)
    set(CMAKE_INSTALL_RPATH_USE_LINK_PATH TRUE)
endif()

# Create main executable
add_executable(flapi src/main.cpp ${DUCKDB_STATIC_EXTENSION_AUTOREGISTER})
target_link_libraries(flapi PRIVATE flapi-lib)
target_compile_definitions(flapi PRIVATE FLAPI_VERSION="${FLAPI_VERSION_STR}")
set_target_properties(flapi PROPERTIES ENABLE_EXPORTS TRUE)

# Release artifacts (#244): leave the static symbol table out of the flapi executable
# (~20 MB on Linux). OFF by default so local builds keep their symbols for gdb/perf; CI turns
# it on for the binaries it tests and ships. Done by the linker, not a later `strip`: on macOS
# a post-link strip invalidates the linker's ad-hoc signature (arm64 refuses to run it), and
# `flapi pack` re-signs only after writing its segment. What loadable C++ extensions resolve
# against stays: ENABLE_EXPORTS' dynamic symbols (.dynsym on Linux, the export trie on macOS)
# are not part of the static table. MSVC executables carry no symbol table (it is in the PDB).
option(FLAPI_STRIP_BINARY "Strip the static symbol table from the flapi executable (release artifacts)" OFF)
if(FLAPI_STRIP_BINARY)
    if(APPLE)
        # -x: drop local symbols; ld64 has no switch to drop globals, which stay.
        target_link_options(flapi PRIVATE "LINKER:-x")
    elseif(NOT MSVC)
        target_link_options(flapi PRIVATE "LINKER:--strip-all")
    endif()
endif()

# macOS reserved-segment for self-packaging (#48). Allocates a
# placeholder __FLAPI/__bundle section at link time that `flapi pack`
# overwrites with the user's config tree, then re-signs. Required for
# notarised distribution -- appending after __LINKEDIT invalidates
# the signature.
if(APPLE)
    set(FLAPI_RESERVED_BUNDLE_MIB "16" CACHE STRING
        "Size in MiB of the reserved __FLAPI/__bundle Mach-O segment.")
    set(FLAPI_BUNDLE_PLACEHOLDER
        "${CMAKE_CURRENT_BINARY_DIR}/_flapi_bundle_placeholder.bin")
    # Use dd directly via execve (no shell). The previous `bash -c
    # "... >/dev/null 2>&1"` wrapping broke under ninja-on-macos because
    # the redirect operators were parsed by the outer shell rather than
    # the bash -c subshell, producing "/dev/null 2: Permission denied".
    # dd prints a 2-3 line summary on stderr; that's fine in CI logs.
    add_custom_command(
        OUTPUT "${FLAPI_BUNDLE_PLACEHOLDER}"
        COMMAND dd
                if=/dev/zero
                "of=${FLAPI_BUNDLE_PLACEHOLDER}"
                bs=1m
                count=${FLAPI_RESERVED_BUNDLE_MIB}
        COMMENT "flapi: generating ${FLAPI_RESERVED_BUNDLE_MIB}-MiB __FLAPI/__bundle placeholder")
    add_custom_target(flapi_bundle_placeholder
        DEPENDS "${FLAPI_BUNDLE_PLACEHOLDER}")
    target_link_options(flapi PRIVATE
        "-Wl,-sectcreate,__FLAPI,__bundle,${FLAPI_BUNDLE_PLACEHOLDER}")
    add_dependencies(flapi flapi_bundle_placeholder)
endif()

# Add Windows-specific libraries
if(WIN32)
    target_link_libraries(flapi PRIVATE Dbghelp.lib)
endif()

# Tests
include(CTest)
include(Catch)
if(BUILD_TESTING)
    if(CMAKE_CROSSCOMPILING)
        # Skip running tests when cross-compiling
        message(STATUS "Skipping tests during cross-compilation")
    else()
        # Build tests for all platforms and configurations
        add_subdirectory(test/cpp)
        # A host program embedding flAPI (flapi::Embedder); test_embed_host.py runs it.
        add_subdirectory(examples/embed_host)
    endif()
endif()

# Integration tests
add_custom_target(integration_tests
    COMMAND ${CMAKE_COMMAND} -E env "FLAPI_BUILD_TYPE=$<CONFIG>" uv sync
    COMMAND ${CMAKE_COMMAND} -E env "FLAPI_BUILD_TYPE=$<CONFIG>" uv run python -m pytest "*.tavern.yaml" -v
    WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/test/integration
    DEPENDS flapi
)

# Windows-specific linker flags
if(WIN32)
    if(MSVC)
        set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /SUBSYSTEM:CONSOLE")
        add_compile_options(/W4 /MP)
        # Enable parallel compilation
        set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} /MP /Gy")
        set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} /MP /Gy")
    elseif(MINGW)
        set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -Wl,--subsystem,console")
    endif()
endif()

# Add dependency on web UI
#add_dependencies(flapi-lib web_ui)

# Include embedded UI headers
target_include_directories(flapi-lib PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src/include)
