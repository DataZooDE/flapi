#pragma once

#include <cstddef>
#include <crow.h>
#include <type_traits>
#include "crow/middlewares/cors.h"
#include "crow/compression.h"

#include "auth_middleware.hpp"
#include "cors_middleware.hpp"
#include "rate_limit_middleware.hpp"
#include "request_context_middleware.hpp"

namespace flapi {

// The one and only spelling of flAPI's Crow application type.
//
// NEVER spell `crow::App<...>` out anywhere else. Every mention of the
// middleware list must be this alias, because `crow::App<A,B,C>` and
// `crow::App<A,B,C,D>` are two *distinct, valid* types: adding a middleware
// to one spelling and not another compiles, and silently produces a second
// middleware tuple that is default-constructed and never configured. The
// symptom is a middleware that mysteriously does nothing on some routes.
// This header exists so the alias can be shared by api_server.hpp,
// mcp_route_handlers.hpp and open_api_doc_generator.hpp without the include
// cycle that reaching for api_server.hpp would create.
// Guarded in CI by scripts/check_crow_app_alias.sh.
//
// Middleware order matters: `after_handle` runs in reverse order, so
// `FlapiCorsMiddleware` is declared BEFORE `crow::CORSHandler` to get the LAST word:
// Crow's handler writes its wildcard defaults first, then ours overwrites the origin
// for an allowed Origin and REMOVES them for a disallowed one. (It used to run
// before Crow's handler, which could not undo the `Access-Control-Allow-Origin: *`
// it then added - so a non-allowlisted origin was still granted access, #189.)
// RequestContextMiddleware is FIRST, deliberately: Crow runs before_handle in
// declaration order, so first position brackets auth and rate limiting and
// therefore sees every 401/403/429 rejection. AuthMiddleware runs BEFORE
// RateLimitMiddleware so `key: user` / `user-or-ip` buckets key on verified
// authenticated principals rather than forged or rotated raw Authorization headers (#281).
using FlapiApp = crow::App<RequestContextMiddleware, FlapiCorsMiddleware, crow::CORSHandler, AuthMiddleware, RateLimitMiddleware>;

namespace detail {

template <typename Target, typename AppT>
struct MiddlewareIndex;

template <typename Target, typename... Middlewares>
struct MiddlewareIndex<Target, crow::App<Middlewares...>> {
    static constexpr std::size_t find() {
        constexpr bool matches[] = {std::is_same_v<Target, Middlewares>...};
        for (std::size_t i = 0; i < sizeof...(Middlewares); ++i) {
            if (matches[i]) {
                return i;
            }
        }
        return sizeof...(Middlewares);
    }
    static constexpr std::size_t value = find();
};

}  // namespace detail

static_assert(detail::MiddlewareIndex<RequestContextMiddleware, FlapiApp>::value == 0,
              "RequestContextMiddleware must be first in FlapiApp so it brackets auth and rate limiting");
static_assert(detail::MiddlewareIndex<FlapiCorsMiddleware, FlapiApp>::value <
                  detail::MiddlewareIndex<crow::CORSHandler, FlapiApp>::value,
              "FlapiCorsMiddleware must precede crow::CORSHandler so its after_handle runs last");
static_assert(detail::MiddlewareIndex<AuthMiddleware, FlapiApp>::value <
                  detail::MiddlewareIndex<RateLimitMiddleware, FlapiApp>::value,
              "AuthMiddleware must precede RateLimitMiddleware so rate limits key on verified principals");

// Derive the exact crow::Connection specialization from FlapiApp so callers
// casting res.connection_keepalive stay locked to the middleware list above.
template <typename AppT>
struct TcpConnectionForApp;

template <typename... Middlewares>
struct TcpConnectionForApp<crow::App<Middlewares...>> {
    using type = crow::Connection<crow::SocketAdaptor, crow::App<Middlewares...>, Middlewares...>;
};

using FlapiTcpConnection = typename TcpConnectionForApp<FlapiApp>::type;

}  // namespace flapi

// OPTIONS is answered after the request's headers are read, not at the request
// line, so CORS preflights reach the middlewares with `Origin` and
// `Access-Control-Request-*` (defined and explained in cors_middleware.cpp).
// Declared here, before any use can instantiate the generic members.
template<>
std::unique_ptr<crow::routing_handle_result> flapi::FlapiApp::handle_initial(crow::request& req,
                                                                              crow::response& res);
template<>
void flapi::FlapiApp::handle(crow::request& req, crow::response& res,
                             std::unique_ptr<crow::routing_handle_result>& found);
