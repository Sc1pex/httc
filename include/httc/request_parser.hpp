#pragma once

#include <asio.hpp>
#include <cctype>
#include <charconv>
#include <expected>
#include <functional>
#include <optional>
#include <string_view>
#include "httc/headers.hpp"
#include "httc/io.hpp"
#include "httc/request.hpp"
#include "httc/status.hpp"
#include "httc/validation.hpp"

namespace httc {

enum class RequestParserError : uint8_t {
    READER_CLOSED,
    INVALID_REQUEST_LINE,
    INVALID_HEADER,
    UNSUPPORTED_TRANSFER_ENCODING,
    CONTENT_TOO_LARGE,
    HEADER_TOO_LARGE,
    INVALID_CHUNK_ENCODING,
};

StatusCode parse_error_to_status_code(RequestParserError error);

using ParseResult = std::expected<Request, RequestParserError>;

template<Reader R = SocketReader>
class RequestParser {
public:
    RequestParser(std::size_t max_headers_size, std::size_t max_body_size, R& reader);

    asio::awaitable<std::optional<ParseResult>> next();

private:
    enum class State : uint8_t {
        PARSE_REQUEST_LINE,
        PARSE_HEADERS,
        PARSE_BODY_CHUNKED_SIZE,
        PARSE_BODY_CHUNKED_DATA,
        PARSE_CHUNKED_TRAILERS,
        PARSE_BODY_CONTENT_LENGTH,
        PARSE_COMPLETE,
    };

    // Which section of the message a field line belongs to.
    enum class FieldSection : uint8_t {
        HEADERS,
        TRAILERS,
    };

    asio::awaitable<std::optional<RequestParserError>> parse_request_line();
    asio::awaitable<std::optional<RequestParserError>> parse_headers();
    asio::awaitable<std::optional<RequestParserError>> prepare_parse_body();
    asio::awaitable<std::optional<RequestParserError>> parse_body_content_length();
    asio::awaitable<std::optional<RequestParserError>> parse_body_chunked_size();
    asio::awaitable<std::optional<RequestParserError>> parse_body_chunked_data();
    asio::awaitable<std::optional<RequestParserError>> parse_chunked_trailers();

    void reset();
    void reset_err();

    void advance_view(std::size_t n);

    void add_cookies(std::string_view cookie_value);

    // Case-insensitive comparison of a field name against a lowercase name.
    static bool field_name_is(std::string_view name, std::string_view lowercase_name);
    // Strip leading and trailing spaces and tabs.
    static std::string_view trim_ows(std::string_view str);

    asio::awaitable<std::expected<std::size_t, RequestParserError>> pull_until(
        std::string_view chars, std::size_t max_size,
        RequestParserError overflow_error = RequestParserError::HEADER_TOO_LARGE
    );

    asio::awaitable<std::optional<RequestParserError>>
        parse_header(std::string_view header_line, FieldSection section);

    Request m_req;
    State m_state;

    std::string m_buffer;

    std::string_view m_view;
    std::size_t m_view_start = 0;

    std::size_t m_chunk_bytes_remaining = 0;

    std::size_t m_max_headers_size;
    // Current headers size, including request line and CRLFs
    std::size_t m_current_headers_size = 0;
    std::size_t m_max_body_size;

    std::reference_wrapper<R> m_reader;
};

}

namespace httc {

template<Reader R>
RequestParser<R>::RequestParser(std::size_t max_headers_size, std::size_t max_body_size, R& reader)
: m_state(State::PARSE_REQUEST_LINE), m_max_headers_size(max_headers_size),
  m_max_body_size(max_body_size), m_reader(reader) {
}

template<Reader R>
asio::awaitable<std::optional<ParseResult>> RequestParser<R>::next() {
    while (m_state != State::PARSE_COMPLETE) {
        std::optional<RequestParserError> result;

        switch (m_state) {
        case State::PARSE_REQUEST_LINE:
            result = co_await parse_request_line();
            break;
        case State::PARSE_HEADERS:
            result = co_await parse_headers();
            break;
        case State::PARSE_BODY_CHUNKED_SIZE:
            result = co_await parse_body_chunked_size();
            break;
        case State::PARSE_BODY_CHUNKED_DATA:
            result = co_await parse_body_chunked_data();
            break;
        case State::PARSE_CHUNKED_TRAILERS:
            result = co_await parse_chunked_trailers();
            break;
        case State::PARSE_BODY_CONTENT_LENGTH:
            result = co_await parse_body_content_length();
            break;
        default:
            break;
        }

        if (result.has_value()) {
            reset_err();

            // If the reader is closed, return nullopt to indicate end of stream
            if (*result == RequestParserError::READER_CLOSED) {
                co_return std::nullopt;
            } else {
                co_return std::unexpected(*result);
            }
        }
    }

    m_buffer.erase(0, m_view_start);
    m_view_start = 0;
    m_view = std::string_view(m_buffer.data(), m_buffer.size());

    auto req = std::move(m_req);
    reset();
    co_return req;
}

template<Reader R>
asio::awaitable<std::optional<RequestParserError>> RequestParser<R>::parse_request_line() {
    std::size_t crlf = 0;
    while (true) {
        auto crlf_res = co_await pull_until("\r\n", m_max_headers_size);
        if (!crlf_res.has_value()) {
            co_return crlf_res.error();
        }
        crlf = crlf_res.value();

        if (crlf == 0) {
            // https://www.rfc-editor.org/rfc/rfc9112.html#section-2.2-6
            // A server SHOULD ignore at least one empty line (CRLF)
            // received prior to the request-line
            advance_view(2);
        } else {
            break;
        }
    }

    std::string_view request_line = m_view.substr(0, crlf);

    m_current_headers_size += request_line.size() + 2;
    if (m_current_headers_size > m_max_headers_size) {
        co_return RequestParserError::HEADER_TOO_LARGE;
    }

    auto method_end = request_line.find(' ');
    if (method_end == std::string::npos) {
        co_return RequestParserError::INVALID_REQUEST_LINE;
    }
    m_req.method = request_line.substr(0, method_end);
    if (!valid_token(m_req.method)) {
        co_return RequestParserError::INVALID_REQUEST_LINE;
    }

    auto uri_start = method_end + 1;
    auto uri_end = request_line.find(' ', uri_start);
    if (uri_end == std::string::npos) {
        co_return RequestParserError::INVALID_REQUEST_LINE;
    }

    auto uri_str = request_line.substr(uri_start, uri_end - uri_start);
    auto uri = URI::parse(uri_str);
    if (!uri.has_value()) {
        co_return RequestParserError::INVALID_REQUEST_LINE;
    }
    m_req.uri = *uri;

    auto version_start = uri_end + 1;
    auto version = request_line.substr(version_start);
    if (version != "HTTP/1.1") {
        co_return RequestParserError::INVALID_REQUEST_LINE;
    }

    // Remove the request line and CRLF from the buffer
    advance_view(crlf + 2);
    m_state = State::PARSE_HEADERS;

    co_return std::nullopt;
}

template<Reader R>
asio::awaitable<std::optional<RequestParserError>> RequestParser<R>::parse_headers() {
    auto first_header_end_res =
        co_await pull_until("\r\n", m_max_headers_size - m_current_headers_size);
    if (!first_header_end_res.has_value()) {
        co_return first_header_end_res.error();
    }
    if (*first_header_end_res == 0) {
        // No headers
        advance_view(2);
        co_return co_await prepare_parse_body();
    }

    auto headers_end_res =
        co_await pull_until("\r\n\r\n", m_max_headers_size - m_current_headers_size);
    if (!headers_end_res.has_value()) {
        co_return headers_end_res.error();
    }
    auto headers_end = headers_end_res.value();

    // Copy the raw header string in the request for storing refrences to it in the headers map
    // NOLINTNEXTLINE(modernize-avoid-c-arrays,cppcoreguidelines-avoid-c-arrays)
    m_req.m_raw_headers = std::make_unique<char[]>(headers_end + 4);
    // NOLINTNEXTLINE(bugprone-suspicious-stringview-data-usage)
    std::memcpy(m_req.m_raw_headers.get(), m_view.data(), headers_end + 4);
    auto headers = std::string_view(m_req.m_raw_headers.get(), headers_end + 4);

    advance_view(headers_end + 4);

    m_current_headers_size += headers.size();
    if (m_current_headers_size > m_max_headers_size) {
        co_return RequestParserError::HEADER_TOO_LARGE;
    }

    while (true) {
        auto newline = headers.find("\r\n");
        auto header_lines = headers.substr(0, newline);
        headers = headers.substr(newline + 2);

        // End of headers
        if (header_lines.empty()) {
            co_return co_await prepare_parse_body();
        }

        auto result = co_await parse_header(header_lines, FieldSection::HEADERS);

        if (result.has_value()) {
            co_return result;
        }
    }
}

template<Reader R>
asio::awaitable<std::optional<RequestParserError>> RequestParser<R>::parse_chunked_trailers() {
    // Loop until the empty line that ends the trailers. pull_until reads more data whenever
    // the buffer holds no complete line, including when it is empty.
    while (true) {
        auto crlf_res = co_await pull_until("\r\n", m_max_headers_size);
        if (!crlf_res.has_value()) {
            co_return crlf_res.error();
        }
        auto crlf = crlf_res.value();

        std::string_view header_line = m_view.substr(0, crlf);

        // End of trailers
        if (header_line.empty()) {
            advance_view(crlf + 2);
            m_state = State::PARSE_COMPLETE;
            co_return std::nullopt;
        }

        auto result = co_await parse_header(header_line, FieldSection::TRAILERS);
        advance_view(crlf + 2);

        if (result.has_value()) {
            co_return result;
        }
    }
}

template<Reader R>
asio::awaitable<std::optional<RequestParserError>>
    RequestParser<R>::parse_header(std::string_view header_line, FieldSection section) {
    auto colon_pos = header_line.find(':');
    if (colon_pos == std::string::npos) {
        co_return RequestParserError::INVALID_HEADER;
    }
    std::string_view name = header_line.substr(0, colon_pos);
    if (!valid_token(name)) {
        co_return RequestParserError::INVALID_HEADER;
    }

    // Skip the colon and optional spaces
    std::size_t value_start = colon_pos + 1;
    while (value_start < header_line.size()
           && (header_line[value_start] == ' ' || header_line[value_start] == '\t')) {
        value_start++;
    }

    std::string_view value = header_line.substr(value_start);
    // Trim trailing spaces
    while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
        value.remove_suffix(1);
    }

    try {
        if (section == FieldSection::TRAILERS) {
            // Trailer lines live in the read buffer, which is reused for later reads, so they
            // are copied. They are also never merged into header-derived data such as cookies
            // (RFC 9110 section 6.5.1): a Cookie trailer stays a plain trailer field.
            m_req.trailers.set(name, value);
            co_return std::nullopt;
        }

        if (field_name_is(name, "cookie")) {
            if (!valid_header_value(value)) {
                co_return RequestParserError::INVALID_HEADER;
            }

            add_cookies(value);
            co_return std::nullopt;
        }

        // Conflicting Content-Length values make the message length ambiguous (RFC 9110
        // section 8.6), so reject them instead of letting the last one win. Repeated identical
        // values are allowed.
        if (field_name_is(name, "content-length")) {
            auto existing = m_req.headers.get_one(name);
            if (existing.has_value() && *existing != value) {
                co_return RequestParserError::INVALID_HEADER;
            }
        }

        // Header lines point into m_req.m_raw_headers, which lives as long as the request.
        m_req.headers.set_view(name, value);
    } catch (const std::invalid_argument& e) {
        co_return RequestParserError::INVALID_HEADER;
    }
    co_return std::nullopt;
}

template<Reader R>
asio::awaitable<std::optional<RequestParserError>> RequestParser<R>::prepare_parse_body() {
    auto encoding_opt = m_req.headers.get_one("Transfer-Encoding");
    auto content_length_opt = m_req.headers.get_one("Content-Length");

    // Both Content-Length and Transfer-Encoding present
    if (content_length_opt.has_value() && encoding_opt.has_value()) {
        co_return RequestParserError::INVALID_HEADER;
    }

    if (encoding_opt.has_value()) {
        // Only chunked encoding is supported
        if (*encoding_opt != "chunked") {
            co_return RequestParserError::UNSUPPORTED_TRANSFER_ENCODING;
        }

        m_state = State::PARSE_BODY_CHUNKED_SIZE;
    } else if (content_length_opt.has_value()) {
        m_state = State::PARSE_BODY_CONTENT_LENGTH;
    } else {
        // No body
        m_state = State::PARSE_COMPLETE;
    }

    co_return std::nullopt;
}

template<Reader R>
asio::awaitable<std::optional<RequestParserError>> RequestParser<R>::parse_body_content_length() {
    // We know Content-Length is present because of the state machine
    // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
    auto content_length_sv = *m_req.headers.get_one("Content-Length");
    std::size_t content_length = 0;

    // Content-Length = 1*DIGIT (RFC 9110 section 8.6). from_chars only accepts digits, but stops
    // at the first non-digit, so also require that it consumed the whole value: otherwise
    // "3abc" or "0x3" would be read as a prefix.
    auto res = std::from_chars(
        content_length_sv.data(), content_length_sv.data() + content_length_sv.size(),
        content_length
    );
    if (res.ec != std::errc() || res.ptr != content_length_sv.data() + content_length_sv.size()) {
        co_return RequestParserError::INVALID_HEADER;
    }
    if (content_length > m_max_body_size) {
        co_return RequestParserError::CONTENT_TOO_LARGE;
    }

    while (m_view.size() < content_length) {
        auto data_opt = co_await m_reader.get().pull();
        if (!data_opt.has_value()) {
            co_return RequestParserError::READER_CLOSED;
        }
        m_buffer.append(*data_opt);
        m_view = std::string_view(m_buffer.data() + m_view_start, m_buffer.size() - m_view_start);
    }

    m_req.body = m_view.substr(0, content_length);
    advance_view(content_length);
    m_state = State::PARSE_COMPLETE;
    co_return std::nullopt;
}

template<Reader R>
asio::awaitable<std::optional<RequestParserError>> RequestParser<R>::parse_body_chunked_size() {
    auto crlf_res = co_await pull_until("\r\n", 1024, RequestParserError::INVALID_CHUNK_ENCODING);
    if (!crlf_res.has_value()) {
        co_return crlf_res.error();
    }
    auto crlf = crlf_res.value();

    std::string_view size_line = m_view.substr(0, crlf);
    std::size_t chunk_size = 0;
    auto res =
        std::from_chars(size_line.data(), size_line.data() + size_line.size(), chunk_size, 16);
    const char* size_end = size_line.data() + size_line.size();
    if (res.ec != std::errc()) {
        co_return RequestParserError::INVALID_CHUNK_ENCODING;
    }

    // chunk-size = 1*HEXDIG, optionally followed by chunk extensions, which start with ";"
    // after optional whitespace (RFC 9112 section 7.1.1). Extensions are ignored.
    std::string_view rest(res.ptr, static_cast<std::size_t>(size_end - res.ptr));
    while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
        rest.remove_prefix(1);
    }
    if (res.ptr != size_end && !rest.starts_with(';')) {
        co_return RequestParserError::INVALID_CHUNK_ENCODING;
    }
    if (chunk_size > m_max_body_size || m_req.body.size() + chunk_size > m_max_body_size) {
        co_return RequestParserError::CONTENT_TOO_LARGE;
    }

    m_chunk_bytes_remaining = chunk_size;
    m_state = State::PARSE_BODY_CHUNKED_DATA;
    advance_view(crlf + 2);

    co_return std::nullopt;
}

template<Reader R>
asio::awaitable<std::optional<RequestParserError>> RequestParser<R>::parse_body_chunked_data() {
    while (m_view.size() < m_chunk_bytes_remaining + 2) {
        auto data_opt = co_await m_reader.get().pull();
        if (!data_opt.has_value()) {
            co_return RequestParserError::READER_CLOSED;
        }
        m_buffer.append(*data_opt);
        m_view = std::string_view(m_buffer.data() + m_view_start, m_buffer.size() - m_view_start);
    }

    // Last chunk
    if (m_chunk_bytes_remaining == 0) {
        m_state = State::PARSE_CHUNKED_TRAILERS;
        co_return std::nullopt;
    }

    m_req.body.append(m_view.substr(0, m_chunk_bytes_remaining));
    advance_view(m_chunk_bytes_remaining);
    m_chunk_bytes_remaining = 0;

    // Expecting CRLF after chunk data
    if (!m_view.starts_with("\r\n")) {
        co_return RequestParserError::INVALID_CHUNK_ENCODING;
    }
    advance_view(2);

    m_state = State::PARSE_BODY_CHUNKED_SIZE;
    co_return std::nullopt;
}

template<Reader R>
void RequestParser<R>::reset() {
    m_req = Request();
    m_state = State::PARSE_REQUEST_LINE;
    m_current_headers_size = 0;
}

template<Reader R>
void RequestParser<R>::reset_err() {
    reset();
    m_buffer = {};
    m_view = {};
    m_view_start = 0;
}

template<Reader R>
void RequestParser<R>::advance_view(std::size_t n) {
    m_view_start += n;
    m_view = std::string_view(m_buffer.data() + m_view_start, m_buffer.size() - m_view_start);
}

// Parse a Cookie header value (RFC 6265 section 4.2.1) into m_req.cookies.
// Clients do not always follow the "name=value; name=value" grammar exactly, and one odd pair
// should not fail the whole request, so this is lenient: pairs may be separated by ";" with
// any whitespace, empty pairs are ignored, and pairs that have no "=" (nameless cookies, which
// cannot be looked up by name) or whose name is not a token are skipped. Values are kept
// verbatim, including surrounding double quotes, which are part of the value.
template<Reader R>
void RequestParser<R>::add_cookies(std::string_view cookie_value) {
    while (!cookie_value.empty()) {
        auto semicolon_pos = cookie_value.find(';');
        auto cookie_pair = trim_ows(cookie_value.substr(0, semicolon_pos));
        cookie_value = semicolon_pos == std::string_view::npos
                           ? std::string_view{}
                           : cookie_value.substr(semicolon_pos + 1);

        auto equal_pos = cookie_pair.find('=');
        if (equal_pos == std::string_view::npos) {
            continue;
        }

        auto name = trim_ows(cookie_pair.substr(0, equal_pos));
        auto value = trim_ows(cookie_pair.substr(equal_pos + 1));
        if (!valid_token(name)) {
            continue;
        }

        m_req.cookies.emplace(name, value);
    }
}

template<Reader R>
bool RequestParser<R>::field_name_is(std::string_view name, std::string_view lowercase_name) {
    return std::ranges::equal(name, lowercase_name, [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == b;
    });
}

template<Reader R>
std::string_view RequestParser<R>::trim_ows(std::string_view str) {
    while (!str.empty() && (str.front() == ' ' || str.front() == '\t')) {
        str.remove_prefix(1);
    }
    while (!str.empty() && (str.back() == ' ' || str.back() == '\t')) {
        str.remove_suffix(1);
    }
    return str;
}

template<Reader R>
asio::awaitable<std::expected<std::size_t, RequestParserError>> RequestParser<R>::pull_until(
    std::string_view chars, std::size_t max_size, RequestParserError overflow_error
) {
    while (true) {
        auto crlf = m_view.find(chars);
        if (crlf != std::string::npos) {
            co_return crlf;
        }

        if (m_view.size() > max_size) {
            co_return std::unexpected(overflow_error);
        }

        auto data_opt = co_await m_reader.get().pull();
        if (!data_opt.has_value()) {
            co_return std::unexpected(RequestParserError::READER_CLOSED);
        }

        m_buffer.append(*data_opt);
        m_view = std::string_view(m_buffer.data() + m_view_start, m_buffer.size() - m_view_start);
    }
}

}
