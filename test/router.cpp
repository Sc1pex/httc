#include <doctest/doctest.h>
#include <asio.hpp>
#include <httc/request.hpp>
#include <httc/response.hpp>
#include <httc/router.hpp>
#include <httc/status.hpp>
#include "async_test.hpp"

namespace methods = httc::methods;
using asio::awaitable;

struct MockSocket {
    static asio::awaitable<void> write([[maybe_unused]] std::vector<asio::const_buffer> buffers) {
        // Discard all data
        co_return;
    }
};

asio::awaitable<httc::Response> get_response(httc::Router& router, httc::Request& req) {
    MockSocket mock_sock;
    httc::Response res{ mock_sock };
    co_await router.handle(req, res);
    co_return res;
}

ASYNC_TEST_CASE("Basic routing") {
    httc::Router router;

    SUBCASE("Single path no method") {
        int called = 0;
        router.route("/test", [&](const httc::Request&, httc::Response&) -> awaitable<void> {
            called++;
            co_return;
        });

        httc::Request req;
        req.method = "GET";
        req.uri = *httc::URI::parse("/test");

        {
            auto res = co_await get_response(router, req);
            REQUIRE(res.status.code == 200);
        }

        req.method = "Other method";
        {
            auto res = co_await get_response(router, req);
            REQUIRE(res.status.code == 200);
        }

        REQUIRE(called == 2);
    }

    SUBCASE("Single path with method") {
        int called = 0;
        router.route(
            "/test", httc::MethodWrapper<"GET", "POST">(
                         [&](const httc::Request&, httc::Response&) -> awaitable<void> {
                             called++;
                             co_return;
                         }
                     )
        );

        httc::Request req;
        req.method = "GET";
        req.uri = *httc::URI::parse("/test");

        {
            auto res = co_await get_response(router, req);
            REQUIRE(res.status.code == 200);
        }

        req.method = "POST";
        {
            auto res = co_await get_response(router, req);
            REQUIRE(res.status.code == 200);
        }

        req.method = "Other method";
        {
            auto res = co_await get_response(router, req);
            REQUIRE(res.status.code == 405);
        }

        REQUIRE(called == 2);
    }

    SUBCASE("Single path with method and global") {
        int called_global = 0;
        int called_method = 0;
        router.route("/test", [&](const httc::Request&, httc::Response&) -> awaitable<void> {
            called_global++;
            co_return;
        });
        router.route(
            "/test", httc::MethodWrapper<"GET", "POST">(
                         [&](const httc::Request&, httc::Response&) -> awaitable<void> {
                             called_method++;
                             co_return;
                         }
                     )
        );

        httc::Request req;
        req.method = "GET";
        req.uri = *httc::URI::parse("/test");

        co_await get_response(router, req);
        REQUIRE(called_method == 1);
        REQUIRE(called_global == 0);

        req.method = "POST";
        co_await get_response(router, req);
        REQUIRE(called_method == 2);
        REQUIRE(called_global == 0);

        req.method = "Other method";
        co_await get_response(router, req);
        REQUIRE(called_method == 2);
        REQUIRE(called_global == 1);
    }
}

TEST_CASE("Routing collisions") {
    httc::Router router;

    router.route("/test", [](const httc::Request&, httc::Response&) -> awaitable<void> {
        co_return;
    });

    REQUIRE_THROWS_AS(
        router.route(
            "/test",
            [](const httc::Request&, httc::Response&) -> awaitable<void> {
                co_return;
            }
        ),
        httc::URICollision
    );

    router.route(
        "/method_test", methods::get([](const httc::Request&, httc::Response&) -> awaitable<void> {
            co_return;
        })
    );

    REQUIRE_THROWS_AS(
        router.route(
            "/method_test", httc::MethodWrapper<"GET", "POST">(
                                [](const httc::Request&, httc::Response&) -> awaitable<void> {
                                    co_return;
                                }
                            )
        ),
        httc::URICollision
    );

    // Different method should be fine
    REQUIRE_NOTHROW(router.route(
        "/method_test", methods::post([](const httc::Request&, httc::Response&) -> awaitable<void> {
            co_return;
        })
    ));
}

TEST_CASE("Invalid URIs") {
    httc::Router router;

    REQUIRE_THROWS_AS(
        router.route(
            "invalid uri",
            [](const httc::Request&, httc::Response&) -> awaitable<void> {
                co_return;
            }
        ),
        httc::InvalidURI
    );

    REQUIRE_THROWS_AS(
        router.route(
            "/also/invalid?query=param",
            [](const httc::Request&, httc::Response&) -> awaitable<void> {
                co_return;
            }
        ),
        httc::InvalidURI
    );
}

ASYNC_TEST_CASE("No matching route") {
    httc::Router router;

    SUBCASE("No path") {
        router.route("/test", [](const httc::Request&, httc::Response&) -> awaitable<void> {
            co_return;
        });

        httc::Request req;
        req.method = "GET";
        req.uri = *httc::URI::parse("/nope");

        auto res = co_await get_response(router, req);
        REQUIRE(res.status.code == 404);
    }

    SUBCASE("Path but no method") {
        router.route(
            "/test", methods::post([](const httc::Request&, httc::Response&) -> awaitable<void> {
                co_return;
            })
        );

        httc::Request req;
        req.method = "GET";
        req.uri = *httc::URI::parse("/test");

        auto res = co_await get_response(router, req);
        REQUIRE(res.status.code == 405);
    }
}

ASYNC_TEST_CASE("Complex routing 1") {
    httc::Router router;
    std::unordered_map<int, int> call_count;

    router.route("/abc/def", [&](const httc::Request&, httc::Response&) -> awaitable<void> {
        call_count[0]++;
        co_return;
    });
    router.route("/abc/:param", [&](const httc::Request&, httc::Response&) -> awaitable<void> {
        call_count[1]++;
        co_return;
    });
    router.route("/abc/abc/def", [&](const httc::Request&, httc::Response&) -> awaitable<void> {
        call_count[2]++;
        co_return;
    });
    router.route("/abc/abc/*", [&](const httc::Request&, httc::Response&) -> awaitable<void> {
        call_count[3]++;
        co_return;
    });

    auto verify_called = [&](int index) {
        REQUIRE(call_count.contains(index));
        REQUIRE(call_count[index] == 1);

        for (const auto& [key, value] : call_count) {
            if (key != index) {
                REQUIRE(value == 0);
            }
        }
    };

    httc::Request req;

    SUBCASE("Exact match") {
        req.method = "GET";
        req.uri = *httc::URI::parse("/abc/def");

        auto res = co_await get_response(router, req);
        REQUIRE(res.status.code == 200);
        verify_called(0);
    }

    SUBCASE("Param match") {
        req.method = "GET";
        req.uri = *httc::URI::parse("/abc/value");

        auto res = co_await get_response(router, req);
        REQUIRE(res.status.code == 200);
        verify_called(1);
    }

    SUBCASE("Wildcard match 1") {
        req.method = "GET";
        req.uri = *httc::URI::parse("/abc/abc/abc");

        auto res = co_await get_response(router, req);
        REQUIRE(res.status.code == 200);
        verify_called(3);
    }

    SUBCASE("Wildcard match 2") {
        req.method = "GET";
        req.uri = *httc::URI::parse("/abc/abc/very/deep/path");

        auto res = co_await get_response(router, req);
        REQUIRE(res.status.code == 200);
        verify_called(3);
    }
}

ASYNC_TEST_CASE("Complex routing 2") {
    httc::Router router;
    std::unordered_map<int, int> call_count;

    router.route(
        "/a/b", methods::get([&](const httc::Request&, httc::Response&) -> awaitable<void> {
            call_count[0]++;
            co_return;
        })
    );
    router.route(
        "/a/:param", methods::post([&](const httc::Request&, httc::Response&) -> awaitable<void> {
            call_count[1]++;
            co_return;
        })
    );
    router.route("/a/*", ([&](const httc::Request&, httc::Response&) -> awaitable<void> {
                     call_count[2]++;
                     co_return;
                 }));

    auto verify_called = [&](int index) {
        REQUIRE(call_count.contains(index));
        REQUIRE(call_count[index] == 1);

        for (const auto& [key, value] : call_count) {
            if (key != index) {
                REQUIRE(value == 0);
            }
        }
    };

    httc::Request req;
    SUBCASE("Exact match with method") {
        req.method = "GET";
        req.uri = *httc::URI::parse("/a/b");

        auto res = co_await get_response(router, req);
        REQUIRE(res.status.code == 200);
        verify_called(0);
    }

    SUBCASE("Param match with method") {
        req.method = "POST";
        req.uri = *httc::URI::parse("/a/value");

        auto res = co_await get_response(router, req);
        REQUIRE(res.status.code == 200);
        verify_called(1);
    }

    SUBCASE("Wildcard match no method") {
        req.method = "GET";
        req.uri = *httc::URI::parse("/a/anything/here");

        auto res = co_await get_response(router, req);
        REQUIRE(res.status.code == 200);
        verify_called(2);
    }
}

ASYNC_TEST_CASE("Param and wildcard extraction") {
    httc::Router router;

    router.route(
        "/files/:fileId/*", [](const httc::Request& req, httc::Response&) -> awaitable<void> {
            REQUIRE(req.path_params.contains("fileId"));
            REQUIRE(req.path_params.at("fileId") == "12345");
            REQUIRE(req.wildcard_path == "path/to/file.txt");
            co_return;
        }
    );

    httc::Request req;
    req.method = "GET";
    req.uri = *httc::URI::parse("/files/12345/path/to/file.txt");

    auto res = co_await get_response(router, req);
    REQUIRE(res.status.code == 200);
}

ASYNC_TEST_CASE("Middleware") {
    httc::Router router;
    std::vector<size_t> call_order;

    router
        .wrap([&](const httc::Request& req, httc::Response& res, auto next) -> awaitable<void> {
            call_order.push_back(1);
            co_await next(req, res);
            call_order.push_back(5);
        })
        .wrap([&](const httc::Request& req, httc::Response& res, auto next) -> awaitable<void> {
            call_order.push_back(2);
            co_await next(req, res);
            call_order.push_back(4);
        })
        .route(
            "/test", httc::MethodWrapper<"GET">(
                         [&](const httc::Request&, httc::Response&) -> awaitable<void> {
                             call_order.push_back(3);
                             co_return;
                         }
                     )
        );

    SUBCASE("GET request") {
        httc::Request req;
        req.method = "GET";
        req.uri = *httc::URI::parse("/test");

        auto res = co_await get_response(router, req);
        REQUIRE(res.status.code == 200);

        REQUIRE(call_order.size() == 5);
        for (size_t i = 0; i < 5; i++) {
            CHECK(call_order[i] == i + 1);
        }
    }

    SUBCASE("OPTIONS request") {
        httc::Request req;
        req.method = "OPTIONS";
        req.uri = *httc::URI::parse("/test");
        call_order.clear();

        auto res = co_await get_response(router, req);
        REQUIRE(res.status.code == 200);
        REQUIRE(call_order.size() == 4);
        REQUIRE(call_order[0] == 1);
        REQUIRE(call_order[1] == 2);
        REQUIRE(call_order[2] == 4);
        REQUIRE(call_order[3] == 5);
    }
}

// When a HEAD request falls back to a GET handler, the router rewrites the method to GET, so
// checks written for GET also cover HEAD. original_method() still reports what the client
// sent, and equals `method` whenever no rewrite happened.
ASYNC_TEST_CASE("Original method is kept when HEAD falls back to GET") {
    httc::Router router;
    std::string seen_method;
    std::string seen_original;
    auto record = [&](const httc::Request& req, httc::Response&) -> awaitable<void> {
        seen_method = req.method;
        seen_original = req.original_method();
        co_return;
    };

    router.route("/get-only", methods::get(record));
    router.route("/explicit-head", httc::MethodWrapper<"GET", "HEAD">(record));
    router.route("/any-method", record);

    auto send = [&](std::string method, std::string_view path) -> awaitable<void> {
        httc::Request req;
        req.method = std::move(method);
        req.uri = *httc::URI::parse(path);
        auto res = co_await get_response(router, req);
        CHECK(res.status.code == 200);
    };

    SUBCASE("HEAD to a GET-only route") {
        co_await send("HEAD", "/get-only");
        CHECK(seen_method == "GET");
        CHECK(seen_original == "HEAD");
    }

    SUBCASE("GET to a GET-only route") {
        co_await send("GET", "/get-only");
        CHECK(seen_method == "GET");
        CHECK(seen_original == "GET");
    }

    SUBCASE("HEAD to a route with its own HEAD handler") {
        co_await send("HEAD", "/explicit-head");
        CHECK(seen_method == "HEAD");
        CHECK(seen_original == "HEAD");
    }

    SUBCASE("HEAD to a route for any method") {
        co_await send("HEAD", "/any-method");
        CHECK(seen_method == "HEAD");
        CHECK(seen_original == "HEAD");
    }

    SUBCASE("Request built by hand") {
        httc::Request req;
        req.method = "POST";
        CHECK(req.original_method() == "POST");
    }
}
