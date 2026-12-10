#include <doctest/doctest.h>
#include <asio.hpp>
#include <httc/router.hpp>
#include <httc/server.hpp>
#include <memory>
#include <string>

namespace {

// Ask the OS for a free local port. bind_and_listen does not report the port it bound when
// given port 0, so pick one here and bind it again right after.
uint16_t free_port() {
    asio::io_context io_ctx;
    asio::ip::tcp::acceptor acceptor(
        io_ctx, asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0)
    );
    return acceptor.local_endpoint().port();
}

// Start a server with `router`, send `request` on one connection, close our sending side and
// return everything the server sent until it closed the connection.
std::string send_raw_request(std::shared_ptr<httc::Router> router, const std::string& request) {
    asio::io_context io_ctx;
    auto port = free_port();
    httc::bind_and_listen("127.0.0.1", port, std::move(router), io_ctx);

    std::string response;
    bool timed_out = false;
    asio::steady_timer timeout(io_ctx, std::chrono::seconds(10));
    timeout.async_wait([&](asio::error_code ec) {
        if (!ec) {
            timed_out = true;
            io_ctx.stop();
        }
    });

    asio::co_spawn(
        io_ctx,
        [&]() -> asio::awaitable<void> {
            asio::ip::tcp::socket socket(io_ctx);
            co_await socket.async_connect(
                { asio::ip::make_address("127.0.0.1"), port }, asio::use_awaitable
            );
            co_await asio::async_write(socket, asio::buffer(request), asio::use_awaitable);
            socket.shutdown(asio::ip::tcp::socket::shutdown_send);

            std::array<char, 4096> buf{};
            for (;;) {
                auto [ec, n] = co_await socket.async_read_some(
                    asio::buffer(buf), asio::as_tuple(asio::use_awaitable)
                );
                response.append(buf.data(), n);
                if (ec) {
                    break;
                }
            }
            io_ctx.stop();
        },
        asio::detached
    );
    io_ctx.run();

    REQUIRE_FALSE(timed_out);
    return response;
}

}

// A HEAD response has the same head as the GET response would, but no body
// (RFC 9110 section 9.3.2). A body would be read by the client as the start of the next
// response on the connection.
TEST_CASE("Server - HEAD request gets no body") {
    auto router = std::make_shared<httc::Router>();
    router->route(
        "/buffered",
        httc::methods::get([](const httc::Request&, httc::Response& res) -> asio::awaitable<void> {
            res.set_body("Hello World");
            co_return;
        })
    );
    router->route(
        "/fixed",
        httc::methods::get([](const httc::Request&, httc::Response& res) -> asio::awaitable<void> {
            auto stream = co_await res.send_fixed(11);
            co_await stream.write("Hello World");
        })
    );
    router->route(
        "/chunked",
        httc::methods::get([](const httc::Request&, httc::Response& res) -> asio::awaitable<void> {
            auto stream = co_await res.send_chunked();
            co_await stream.write("Hello World");
            co_await stream.end();
        })
    );

    for (const std::string path : { "/buffered", "/fixed", "/chunked" }) {
        CAPTURE(path);
        auto response =
            send_raw_request(router, "HEAD " + path + " HTTP/1.1\r\nHost: localhost\r\n\r\n");

        auto head_end = response.find("\r\n\r\n");
        REQUIRE(head_end != std::string::npos);
        CHECK(response.starts_with("HTTP/1.1 200 OK\r\n"));
        CHECK(response.substr(head_end + 4) == "");
    }
}
