#include <catch2/catch_test_macros.hpp>

#include "flapi_app.hpp"

// Crow's App::run() registers /static/<path>, serving files under ./static
// relative to the working directory, unless CROW_DISABLE_STATIC_DIR is
// defined. flapi-lib defines it PUBLIC, so this test target - like every
// program linking flapi-lib (flapi, an Embedder host) - compiles crow.h
// without that route. A host whose translation units disagree with flapi-lib
// on it would also break the one-definition rule for App::run().
TEST_CASE("Crow's static directory route is compiled out for flapi-lib's users", "[security][crow]") {
#ifdef CROW_DISABLE_STATIC_DIR
    SUCCEED("CROW_DISABLE_STATIC_DIR is defined");
#else
    FAIL("CROW_DISABLE_STATIC_DIR is not defined: Crow would serve ./static at /static/<path>");
#endif
}
