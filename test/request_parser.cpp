#include <doctest/doctest.h>
#include <httc/io.hpp>
#include <httc/request_parser.hpp>
#include <utility>
#include "async_test.hpp"

const std::size_t MAX_HEADER_SIZE = 16UL * 1024;
const std::size_t MAX_BODY_SIZE = 10UL * 1024 * 1024;

class StringReader {
public:
    asio::awaitable<std::expected<std::string_view, httc::ReaderError>> pull() {
        if (read) {
            co_return std::unexpected(httc::ReaderError::CLOSED);
        } else {
            read = true;
            co_return str;
        }
    };

    void set_data(std::string data) {
        str = std::move(data);
        read = false;
    }

private:
    bool read = false;
    std::string str;
};

class StringByteReader {
public:
    asio::awaitable<std::expected<std::string_view, httc::ReaderError>> pull() {
        if (pos >= str.size()) {
            co_return std::unexpected(httc::ReaderError::CLOSED);
        } else {
            co_return std::string_view(&str[pos++], 1);
        }
    };

    void set_data(std::string_view data) {
        str = data;
        pos = 0;
    }

    [[nodiscard]] bool is_eof() const {
        return pos >= str.size();
    }

private:
    std::string_view str;
    std::size_t pos = 0;
};

class StringArrayReader {
public:
    asio::awaitable<std::expected<std::string_view, httc::ReaderError>> pull() {
        if (index >= data.size()) {
            co_return std::unexpected(httc::ReaderError::CLOSED);
        } else {
            co_return data[index++];
        }
    };
    void set_data(const std::vector<std::string>& input_data) {
        data = input_data;
        index = 0;
    }

private:
    std::vector<std::string> data;
    std::size_t index = 0;
};

ASYNC_TEST_CASE("Parse request line") {
    auto reader = StringReader{};
    httc::RequestParser parser{ MAX_HEADER_SIZE, MAX_BODY_SIZE, reader };

    SUBCASE("Valid request line") {
        reader.set_data("GET /index.html HTTP/1.1\r\n\r\n");
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        REQUIRE(req.method == "GET");
        REQUIRE(req.uri.to_string() == "/index.html");
    }

    SUBCASE("Valid request line with url encoding") {
        reader.set_data("GET /abc%20def HTTP/1.1\r\n\r\n");
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        REQUIRE(req.method == "GET");
        REQUIRE(req.uri.to_string() == "/abc def");
    }

    SUBCASE("Invalid HTTP version") {
        reader.set_data("GET /index.html HTTP/2.0\r\n\r\n");
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(!result->has_value());
        REQUIRE(result->error() == httc::RequestParserError::INVALID_REQUEST_LINE);
    }

    SUBCASE("Request line with leading CRLF") {
        reader.set_data("\r\n\r\nGET /index.html HTTP/1.1\r\n\r\n");
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        REQUIRE(req.method == "GET");
        REQUIRE(req.uri.to_string() == "/index.html");
    }

    SUBCASE("Invalid method token") {
        reader.set_data("GE==T /index.html HTTP/1.1\r\n\r\n");
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(!result->has_value());
        REQUIRE(result->error() == httc::RequestParserError::INVALID_REQUEST_LINE);
    }

    SUBCASE("Invalid request line 1") {
        reader.set_data("INVALID_REQUEST_LINE\r\n\r\n");
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(!result->has_value());
        REQUIRE(result->error() == httc::RequestParserError::INVALID_REQUEST_LINE);
    }

    SUBCASE("Invalid request line 2") {
        reader.set_data("GET /index.html\r\n\r\n");
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(!result->has_value());
        REQUIRE(result->error() == httc::RequestParserError::INVALID_REQUEST_LINE);
    }

    SUBCASE("Invalid request line 3") {
        reader.set_data("GET /index.html HTTP/1.1 EXTRA\r\n\r\n");
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(!result->has_value());
        REQUIRE(result->error() == httc::RequestParserError::INVALID_REQUEST_LINE);
    }
}

ASYNC_TEST_CASE("Parse query parameters") {
    auto reader = StringReader{};
    httc::RequestParser parser{ MAX_HEADER_SIZE, MAX_BODY_SIZE, reader };

    SUBCASE("Valid query parameters") {
        reader.set_data("GET /search?q=test&page=1 HTTP/1.1\r\n\r\n");
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        REQUIRE(req.method == "GET");
        auto q = req.uri.query_param("q");
        REQUIRE(q.has_value());
        REQUIRE(q.value() == "test");
        auto page = req.uri.query_param("page");
        REQUIRE(page.has_value());
        REQUIRE(page.value() == "1");
    }

    SUBCASE("Empty query parameter value") {
        reader.set_data("GET /search?q=&p= HTTP/1.1\r\n\r\n");
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        REQUIRE(req.method == "GET");
        auto q = req.uri.query_param("q");
        REQUIRE(q.has_value());
        REQUIRE(q.value() == "");
        auto p = req.uri.query_param("p");
        REQUIRE(p.has_value());
        REQUIRE(p.value() == "");
    }
}

ASYNC_TEST_CASE("Parse headers") {
    StringReader reader;
    httc::RequestParser parser{ MAX_HEADER_SIZE, MAX_BODY_SIZE, reader };

    SUBCASE("Valid headers") {
        reader.set_data(
            "GET /index.html HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "User-Agent: TestAgent/1.0\r\n"
            "\r\n"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        REQUIRE(req.method == "GET");
        REQUIRE(req.uri.to_string() == "/index.html");
        auto host = req.headers.get_one("Host");
        REQUIRE(host.has_value());
        REQUIRE(host.value() == "example.com");
        auto user_agent = req.headers.get_one("User-Agent");
        REQUIRE(user_agent.has_value());
        REQUIRE(user_agent.value() == "TestAgent/1.0");
    }

    SUBCASE("Invalid header name") {
        reader.set_data(
            "GET /index.html HTTP/1.1\r\n"
            "Inva lid-Header: value\r\n"
            "\r\n"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(!result->has_value());
        REQUIRE(result->error() == httc::RequestParserError::INVALID_HEADER);

        REQUIRE(result.has_value());
        REQUIRE(!result->has_value());
        REQUIRE(result->error() == httc::RequestParserError::INVALID_HEADER);
    }

    SUBCASE("Invalid header value") {
        reader.set_data(
            "GET /index.html HTTP/1.1\r\n"
            "Valid-Header: value\x01\x02\x03\r\n"
            "\r\n"
        );
        auto result = co_await parser.next();

        REQUIRE(result.has_value());
        REQUIRE(!result->has_value());
        REQUIRE(result->error() == httc::RequestParserError::INVALID_HEADER);
    }

    SUBCASE("Header whitespace handling 1") {
        reader.set_data(
            "GET /index.html HTTP/1.1\r\n"
            "X-Custom-Header:    value with spaces   \r\n"
            "\r\n"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        REQUIRE(req.method == "GET");
        REQUIRE(req.uri.to_string() == "/index.html");
        auto header = req.headers.get_one("X-Custom-Header");
        REQUIRE(header.has_value());
        REQUIRE(header.value() == "value with spaces");
    }

    SUBCASE("Header whitespace handling 2") {
        reader.set_data(
            "GET /index.html HTTP/1.1\r\n"
            "X-Custom-Header:value with spaces\r\n"
            "\r\n"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        REQUIRE(req.method == "GET");
        REQUIRE(req.uri.to_string() == "/index.html");
        auto header = req.headers.get_one("X-Custom-Header");
        REQUIRE(header.has_value());
        REQUIRE(header.value() == "value with spaces");
    }

    SUBCASE("Header with whitespace 3") {
        reader.set_data(
            "GET /index.html HTTP/1.1\r\n"
            "X-Custom-Header : value with spaces\r\n"
            "\r\n"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(!result->has_value());
        REQUIRE(result->error() == httc::RequestParserError::INVALID_HEADER);
    }

    SUBCASE("Missing colon in header") {
        reader.set_data(
            "GET /index.html HTTP/1.1\r\n"
            "Invalid-Header value\r\n"
            "\r\n"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(!result->has_value());
        REQUIRE(result->error() == httc::RequestParserError::INVALID_HEADER);
    }

    SUBCASE("Empty header name") {
        reader.set_data(
            "GET /index.html HTTP/1.1\r\n"
            ": value\r\n"
            "\r\n"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(!result->has_value());
        REQUIRE(result->error() == httc::RequestParserError::INVALID_HEADER);
    }

    SUBCASE("Empty header value") {
        reader.set_data(
            "GET /index.html HTTP/1.1\r\n"
            "X-Empty-Header: \r\n"
            "\r\n"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        REQUIRE(req.method == "GET");
        REQUIRE(req.uri.to_string() == "/index.html");
        auto header = req.headers.get_one("X-Empty-Header");
        REQUIRE(header.has_value());
        REQUIRE(header.value() == "");
    }

    SUBCASE("Headers exceeding maximum size") {
        std::string large_header_value(MAX_HEADER_SIZE, 'a');
        reader.set_data(
            "GET /index.html HTTP/1.1\r\n"
            "X-Large-Header: "
            + large_header_value
            + "\r\n"
              "\r\n"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(!result->has_value());
        REQUIRE(result->error() == httc::RequestParserError::HEADER_TOO_LARGE);
    }
}

ASYNC_TEST_CASE("Parse Content-length bodies") {
    auto reader = StringReader{};
    httc::RequestParser parser{ MAX_HEADER_SIZE, MAX_BODY_SIZE, reader };

    SUBCASE("Valid Content-Length body") {
        reader.set_data(
            "POST /submit HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "Content-Length: 13\r\n"
            "\r\n"
            "Hello, World!"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        REQUIRE(req.method == "POST");
        REQUIRE(req.uri.to_string() == "/submit");
        auto content_length = req.headers.get_one("Content-Length");
        REQUIRE(content_length.has_value());
        REQUIRE(content_length.value() == "13");
        REQUIRE(req.body == "Hello, World!");
    }

    SUBCASE("Invalid Content-Length value") {
        reader.set_data(
            "POST /submit HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "Content-Length: invalid\r\n"
            "\r\n"
            "Hello, World!"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(!result->has_value());
        REQUIRE(result->error() == httc::RequestParserError::INVALID_HEADER);
    }

    SUBCASE("Content-Length exceeds maximum size") {
        reader.set_data(
            "POST /submit HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "Content-Length: 10485771\r\n" // 10 MB + 1 byte
            "\r\n"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(!result->has_value());
        REQUIRE(result->error() == httc::RequestParserError::CONTENT_TOO_LARGE);
    }
}

ASYNC_TEST_CASE("Parse chunked bodies") {
    auto reader = StringReader{};
    httc::RequestParser parser{ MAX_HEADER_SIZE, MAX_BODY_SIZE, reader };

    SUBCASE("Valid chunked body") {
        reader.set_data(
            "POST /submit HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "Transfer-Encoding: chunked\r\n"
            "\r\n"
            "5\r\n"
            "Hello\r\n"
            "7\r\n"
            ", World\r\n"
            "0\r\n"
            "\r\n"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        REQUIRE(req.method == "POST");
        REQUIRE(req.uri.to_string() == "/submit");
        auto transfer_encoding = req.headers.get_one("Transfer-Encoding");
        REQUIRE(transfer_encoding.has_value());
        REQUIRE(transfer_encoding.value() == "chunked");
        REQUIRE(req.body == "Hello, World");
    }

    SUBCASE("Invalid chunk size") {
        reader.set_data(
            "POST /submit HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "Transfer-Encoding: chunked\r\n"
            "\r\n"
            "invalid\r\n"
            "Hello\r\n"
            "0\r\n"
            "\r\n"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(!result->has_value());
        REQUIRE(result->error() == httc::RequestParserError::INVALID_CHUNK_ENCODING);
    }

    SUBCASE("With trailers") {
        reader.set_data(
            "POST /submit HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "Transfer-Encoding: chunked\r\n"
            "\r\n"
            "5\r\n"
            "Hello\r\n"
            "7\r\n"
            ", World\r\n"
            "0\r\n"
            "Trailer-Header: TrailerValue\r\n"
            "Other-Trailer: AnotherValue\r\n"
            "\r\n"
        );

        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());

        const auto& req = result->value();
        const auto& trailers = &req.trailers;

        auto trailer_header = trailers->get_one("Trailer-Header");
        REQUIRE(trailer_header.has_value());
        REQUIRE(trailer_header.value() == "TrailerValue");
        auto other_trailer = trailers->get_one("Other-Trailer");
        REQUIRE(other_trailer.has_value());
        REQUIRE(other_trailer.value() == "AnotherValue");
    }
}

ASYNC_TEST_CASE("Parse in multiple chunks") {
    auto reader = StringByteReader{};
    httc::RequestParser parser{ MAX_HEADER_SIZE, MAX_BODY_SIZE, reader };

    SUBCASE("Without body") {
        reader.set_data(
            "GET /index.html HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "\r\n"
        );
        auto result = co_await parser.next();

        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        CHECK(req.method == "GET");
        CHECK(req.uri.to_string() == "/index.html");
        auto host = req.headers.get_one("Host");
        CHECK(host.has_value());
        CHECK(host.value() == "example.com");

        REQUIRE(reader.is_eof());
    }

    SUBCASE("With Content-Length body") {
        reader.set_data(
            "POST /submit HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "Content-Length: 13\r\n"
            "\r\n"
            "Hello, World!"
        );
        auto result = co_await parser.next();

        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        CHECK(req.method == "POST");
        CHECK(req.uri.to_string() == "/submit");
        auto content_length = req.headers.get_one("Content-Length");
        CHECK(content_length.has_value());
        CHECK(content_length.value() == "13");
        CHECK(req.body == "Hello, World!");

        REQUIRE(reader.is_eof());
    }

    SUBCASE("With chunked body") {
        reader.set_data(
            "POST /submit HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "Transfer-Encoding: chunked\r\n"
            "\r\n"
            "5\r\n"
            "Hello\r\n"
            "7\r\n"
            ", World\r\n"
            "0\r\n"
            "\r\n"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        CHECK(req.method == "POST");
        CHECK(req.uri.to_string() == "/submit");
        auto transfer_encoding = req.headers.get_one("Transfer-Encoding");
        CHECK(transfer_encoding.has_value());
        CHECK(transfer_encoding.value() == "chunked");
        CHECK(req.body == "Hello, World");

        REQUIRE(reader.is_eof());
    }
}

ASYNC_TEST_CASE("Multiple requests") {
    StringArrayReader reader;
    httc::RequestParser parser{ MAX_HEADER_SIZE, MAX_BODY_SIZE, reader };

    reader.set_data(
        { "POST /abc HTTP/1.1\r\n"
          "Host: example.com\r\n"
          "Content-Length: 5\r\n"
          "\r\n"
          "HelloPOST",

          " /submit HTTP/1.1\r\n"
          "Host: example.com\r\n"
          "Content-Length: 13\r\n"
          "\r\n"
          "Hello, World!" }
    );

    auto result1 = co_await parser.next();
    REQUIRE(result1.has_value());
    REQUIRE(result1->has_value());
    const auto& req1 = result1->value();
    REQUIRE(req1.method == "POST");
    REQUIRE(req1.uri.to_string() == "/abc");
    auto content_length1 = req1.headers.get_one("Content-Length");
    REQUIRE(content_length1.has_value());
    REQUIRE(content_length1.value() == "5");
    REQUIRE(req1.body == "Hello");

    auto result2 = co_await parser.next();
    REQUIRE(result2.has_value());
    REQUIRE(result2->has_value());
    const auto& req2 = result2->value();
    REQUIRE(req2.method == "POST");
    REQUIRE(req2.uri.to_string() == "/submit");
    auto content_length2 = req2.headers.get_one("Content-Length");
    REQUIRE(content_length2.has_value());
    REQUIRE(content_length2.value() == "13");
    REQUIRE(req2.body == "Hello, World!");
}

ASYNC_TEST_CASE("URI with encoded reserved characters") {
    StringReader reader;
    httc::RequestParser parser{ MAX_HEADER_SIZE, MAX_BODY_SIZE, reader };

    // /search?q=hello%26world&key=val%3Due
    // Should be parsed as:
    // path: /search
    // query: q = hello&world
    // query: key = val=ue
    reader.set_data(
        "GET /search?q=hello%26world&key=val%3Due HTTP/1.1\r\n"
        "Host: example.com\r\n"
        "\r\n"
    );

    auto result = co_await parser.next();
    REQUIRE(result.has_value());
    REQUIRE(result->has_value());
    const auto& req = result->value();

    // Check that we got the expected query parameters
    auto q = req.uri.query_param("q");
    REQUIRE(q.has_value());
    // This assertion will fail if the parser decodes before splitting
    // If it decodes first, it sees "q=hello&world", splitting at '&'
    CHECK(q.value() == "hello&world");

    auto key = req.uri.query_param("key");
    REQUIRE(key.has_value());
    CHECK(key.value() == "val=ue");

    // Ensure we didn't accidentally split 'world' into its own parameter
    // (which would happen if %26 was decoded to & early)
    auto world = req.uri.query_param("world");
    CHECK(!world.has_value());
}

ASYNC_TEST_CASE("Many small headers exceeding limit") {
    StringArrayReader reader;
    httc::RequestParser parser{ 1024, MAX_BODY_SIZE, reader };

    auto data = std::vector<std::string>{};
    data.emplace_back("GET / HTTP/1.1\r\n");
    for (int i = 0; i < 200; ++i) {
        data.push_back(std::format("H{}: v\r\n", i));
    }
    data.emplace_back("\r\n");

    reader.set_data(data);
    auto result = co_await parser.next();

    REQUIRE(result.has_value());
    REQUIRE(!result->has_value());
    REQUIRE(result->error() == httc::RequestParserError::HEADER_TOO_LARGE);
}

ASYNC_TEST_CASE("Cookies") {
    StringReader reader;
    httc::RequestParser parser{ MAX_HEADER_SIZE, MAX_BODY_SIZE, reader };

    SUBCASE("Single Cookie header") {
        reader.set_data(
            "GET / HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "Cookie: sessionId=abc123\r\n"
            "\r\n"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        const auto& cookies = req.cookies;
        REQUIRE(cookies.at("sessionId") == "abc123");
        REQUIRE(cookies.size() == 1);
    }

    SUBCASE("Multiple Cookie headers") {
        reader.set_data(
            "GET / HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "Cookie: sessionId=abc123\r\n"
            "Cookie: theme=light\r\n"
            "\r\n"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        const auto& cookies = req.cookies;
        REQUIRE(cookies.size() == 2);
        REQUIRE(cookies.at("sessionId") == "abc123");
        REQUIRE(cookies.at("theme") == "light");
    }

    SUBCASE("Multiple cookies in one header") {
        reader.set_data(
            "GET / HTTP/1.1\r\n"
            "Host: example.com\r\n"
            "Cookie: sessionId=abc123; theme=light; lang=en\r\n"
            "\r\n"
        );
        auto result = co_await parser.next();
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        const auto& cookies = req.cookies;
        REQUIRE(cookies.size() == 3);
        REQUIRE(cookies.at("sessionId") == "abc123");
        REQUIRE(cookies.at("theme") == "light");
        REQUIRE(cookies.at("lang") == "en");
    }
}

// Before the fix, the parser spun forever without yielding when the read buffer ran out
// right after a complete trailer line, instead of pulling more data.
ASYNC_TEST_CASE("Chunked trailers split across reads") {
    const std::string request = "POST /submit HTTP/1.1\r\n"
                                "Transfer-Encoding: chunked\r\n"
                                "\r\n"
                                "5\r\n"
                                "Hello\r\n"
                                "0\r\n"
                                "Trailer-Header: TrailerValue\r\n"
                                "\r\n";

    auto check_request = [](const std::optional<httc::ParseResult>& result) {
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        const auto& req = result->value();
        CHECK(req.body == "Hello");
        auto trailer = req.trailers.get_one("Trailer-Header");
        REQUIRE(trailer.has_value());
        CHECK(trailer.value() == "TrailerValue");
    };

    SUBCASE("Split after trailer line") {
        auto reader = StringArrayReader{};
        httc::RequestParser parser{ MAX_HEADER_SIZE, MAX_BODY_SIZE, reader };

        auto split = request.find("TrailerValue\r\n") + std::string_view("TrailerValue\r\n").size();
        reader.set_data({ request.substr(0, split), request.substr(split) });

        check_request(co_await parser.next());
    }

    SUBCASE("Byte by byte") {
        auto reader = StringByteReader{};
        httc::RequestParser parser{ MAX_HEADER_SIZE, MAX_BODY_SIZE, reader };
        reader.set_data(request);

        check_request(co_await parser.next());
        CHECK(reader.is_eof());
    }
}

// Trailers must stay valid for as long as the Request they belong to, independent of the
// parser that produced it, like regular headers do.
ASYNC_TEST_CASE("Trailers outlive the parser buffer") {
    const std::string chunked_request = "POST /submit HTTP/1.1\r\n"
                                        "Transfer-Encoding: chunked\r\n"
                                        "\r\n"
                                        "5\r\n"
                                        "Hello\r\n"
                                        "0\r\n"
                                        "Trailer-Header: TrailerValue\r\n"
                                        "\r\n";

    auto check_trailer = [](const httc::Request& req) {
        auto trailer = req.trailers.get_one("Trailer-Header");
        REQUIRE(trailer.has_value());
        CHECK(trailer.value() == "TrailerValue");
    };

    SUBCASE("After parsing the next pipelined request") {
        auto reader = StringArrayReader{};
        httc::RequestParser parser{ MAX_HEADER_SIZE, MAX_BODY_SIZE, reader };
        // Same length as the first request, so it is read into the same bytes of the parser's
        // buffer and overwrites the trailer's old location in place.
        const std::string prefix = "GET /";
        const std::string suffix = " HTTP/1.1\r\n\r\n";
        const std::string next_request =
            prefix + std::string(chunked_request.size() - prefix.size() - suffix.size(), 'x')
            + suffix;
        REQUIRE(next_request.size() == chunked_request.size());
        reader.set_data({ chunked_request, next_request });

        auto first = co_await parser.next();
        REQUIRE(first.has_value());
        REQUIRE(first->has_value());
        check_trailer(first->value());

        auto second = co_await parser.next();
        REQUIRE(second.has_value());
        REQUIRE(second->has_value());
        check_trailer(first->value());
    }

    SUBCASE("After the parser is destroyed") {
        std::optional<httc::Request> req;
        {
            auto reader = StringReader{};
            httc::RequestParser parser{ MAX_HEADER_SIZE, MAX_BODY_SIZE, reader };
            reader.set_data(chunked_request);

            auto result = co_await parser.next();
            REQUIRE(result.has_value());
            REQUIRE(result->has_value());
            req = std::move(result->value());
        }
        check_trailer(*req);
    }
}

// A Cookie trailer is an ordinary trailer field: it must not be merged into the request's
// cookies (RFC 9110 section 6.5.1), matching Go net/http and hyper.
ASYNC_TEST_CASE("Cookie trailers are kept as trailers") {
    auto reader = StringReader{};
    httc::RequestParser parser{ MAX_HEADER_SIZE, MAX_BODY_SIZE, reader };
    reader.set_data(
        "POST /submit HTTP/1.1\r\n"
        "Cookie: a=from_header\r\n"
        "Transfer-Encoding: chunked\r\n"
        "\r\n"
        "5\r\n"
        "Hello\r\n"
        "0\r\n"
        "Cookie: a=from_trailer; session=from_trailer\r\n"
        "\r\n"
    );

    auto result = co_await parser.next();
    REQUIRE(result.has_value());
    REQUIRE(result->has_value());
    const auto& req = result->value();

    CHECK(req.cookies.size() == 1);
    CHECK(req.cookies.contains("a"));
    CHECK(req.cookies.at("a") == "from_header");
    CHECK_FALSE(req.cookies.contains("session"));

    auto trailer = req.trailers.get_one("Cookie");
    REQUIRE(trailer.has_value());
    CHECK(trailer.value() == "a=from_trailer; session=from_trailer");
}

namespace {

// Parse a single request from `data` with a fresh parser.
asio::awaitable<std::optional<httc::ParseResult>> parse_once(std::string data) {
    auto reader = StringReader{};
    httc::RequestParser parser{ MAX_HEADER_SIZE, MAX_BODY_SIZE, reader };
    reader.set_data(std::move(data));
    co_return co_await parser.next();
}

void check_rejected(
    const std::optional<httc::ParseResult>& result, httc::RequestParserError expected
) {
    REQUIRE(result.has_value());
    if (result->has_value()) {
        INFO("request was accepted with body \"", result->value().body, "\"");
        CHECK_FALSE(result->has_value());
        return;
    }
    CHECK(static_cast<int>(result->error()) == static_cast<int>(expected));
}

}

// RFC 9110 section 8.6: Content-Length = 1*DIGIT. Anything else is invalid framing and the
// request must be rejected (RFC 9112 section 6.3), never parsed as a prefix of the value.
ASYNC_TEST_CASE("Strict Content-Length parsing") {
    const std::string start = "POST /submit HTTP/1.1\r\n";
    const auto rejected = httc::RequestParserError::INVALID_HEADER;

    SUBCASE("Trailing garbage") {
        check_rejected(co_await parse_once(start + "Content-Length: 3abc\r\n\r\nxyz"), rejected);
    }

    SUBCASE("Hex prefix") {
        check_rejected(co_await parse_once(start + "Content-Length: 0x3\r\n\r\nxyz"), rejected);
    }

    SUBCASE("Two numbers") {
        check_rejected(co_await parse_once(start + "Content-Length: 3 4\r\n\r\nxyz"), rejected);
    }

    SUBCASE("Sign") {
        check_rejected(co_await parse_once(start + "Content-Length: +3\r\n\r\nxyz"), rejected);
    }

    SUBCASE("Empty value") {
        check_rejected(co_await parse_once(start + "Content-Length: \r\n\r\nxyz"), rejected);
    }

    SUBCASE("Conflicting duplicate headers") {
        check_rejected(
            co_await parse_once(start + "Content-Length: 0\r\nContent-Length: 3\r\n\r\nxyz"),
            rejected
        );
    }

    SUBCASE("Surrounding whitespace is allowed") {
        auto result = co_await parse_once(start + "Content-Length:  3 \t\r\n\r\nxyz");
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        CHECK(result->value().body == "xyz");
    }
}

// RFC 9112 section 7.1: chunk-size = 1*HEXDIG, optionally followed by chunk extensions
// (";name" or ";name=value"). Anything else must be rejected.
ASYNC_TEST_CASE("Strict chunk size parsing") {
    const std::string start = "POST /submit HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n";
    const auto rejected = httc::RequestParserError::INVALID_CHUNK_ENCODING;

    SUBCASE("Trailing garbage") {
        check_rejected(co_await parse_once(start + "3zz\r\nxyz\r\n0\r\n\r\n"), rejected);
    }

    SUBCASE("Hex prefix") {
        check_rejected(co_await parse_once(start + "0x3\r\n\r\n"), rejected);
    }

    SUBCASE("Sign") {
        check_rejected(co_await parse_once(start + "+3\r\nxyz\r\n0\r\n\r\n"), rejected);
    }

    SUBCASE("Chunk extensions are allowed") {
        auto result = co_await parse_once(start + "3;name=value\r\nxyz\r\n0;last\r\n\r\n");
        REQUIRE(result.has_value());
        REQUIRE(result->has_value());
        CHECK(result->value().body == "xyz");
    }
}

namespace {

// Render cookies sorted by name as "a=1, b=2" so mismatches are readable in test output.
std::string format_cookies(const httc::Request& req) {
    std::vector<std::pair<std::string_view, std::string_view>> sorted(
        req.cookies.begin(), req.cookies.end()
    );
    std::ranges::sort(sorted);
    std::string out;
    for (const auto& [name, value] : sorted) {
        if (!out.empty()) {
            out += ", ";
        }
        out += std::string(name) + "=" + std::string(value);
    }
    return out;
}

// Parse a request with the given Cookie line. Returns an empty Request (no cookies) if it
// was rejected, after recording a failed check, so the remaining checks still run.
asio::awaitable<httc::Request> parse_with_cookie_line(std::string cookie_line) {
    auto result = co_await parse_once("GET / HTTP/1.1\r\n" + cookie_line + "\r\n\r\n");
    CHECK(result.has_value());
    if (result.has_value()) {
        INFO("request rejected with error ", static_cast<int>(result->error()));
        CHECK(result->has_value());
        if (result->has_value()) {
            co_return std::move(result->value());
        }
    }
    co_return httc::Request{};
}

}

// A slightly malformed Cookie header must never fail the whole request: well-formed pairs are
// kept and malformed ones skipped. Go net/http, axum, actix-web and drogon all accept every
// request below. Where they disagree on the resulting cookies, the expectation follows the RFC.
ASYNC_TEST_CASE("Lenient Cookie header parsing") {
    SUBCASE("No space after semicolon") {
        auto req = co_await parse_with_cookie_line("Cookie: a=1;b=2");
        CHECK(format_cookies(req) == "a=1, b=2");
    }

    SUBCASE("Trailing semicolon") {
        auto req = co_await parse_with_cookie_line("Cookie: a=1;");
        CHECK(format_cookies(req) == "a=1");
    }

    SUBCASE("Empty pair") {
        auto req = co_await parse_with_cookie_line("Cookie: a=1; ; b=2");
        CHECK(format_cookies(req) == "a=1, b=2");
    }

    SUBCASE("Extra spaces") {
        auto req = co_await parse_with_cookie_line("Cookie: a=1;  b=2");
        CHECK(format_cookies(req) == "a=1, b=2");
    }

    SUBCASE("Space inside a value") {
        auto req = co_await parse_with_cookie_line("Cookie: a=x y; b=2");
        CHECK(format_cookies(req) == "a=x y, b=2");
    }

    // Browsers send a nameless cookie (empty name, value "flag"; RFC 6265bis) as just its
    // value. It cannot be looked up by name, so it is dropped, like axum, actix-web and drogon.
    SUBCASE("Pair without '='") {
        auto req = co_await parse_with_cookie_line("Cookie: a=1; flag; b=2");
        CHECK(format_cookies(req) == "a=1, b=2");
    }

    // The quotes are part of the value (RFC 6265 section 4.1.1), so they are kept, like axum
    // and drogon.
    SUBCASE("Quoted value") {
        auto req = co_await parse_with_cookie_line("Cookie: a=\"1\"; b=2");
        CHECK(format_cookies(req) == "a=\"1\", b=2");
    }
}

// Header names are case-insensitive (RFC 9110 section 5.1), and proxies converting from
// HTTP/2 send them lowercase.
ASYNC_TEST_CASE("Cookie header name is case-insensitive") {
    for (const std::string name : { "cookie", "COOKIE", "cOoKiE" }) {
        CAPTURE(name);
        auto req = co_await parse_with_cookie_line(name + ": a=1; b=2");
        CHECK(format_cookies(req) == "a=1, b=2");
        CHECK_FALSE(req.headers.get_one("Cookie").has_value());
    }
}
