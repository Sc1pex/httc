#pragma once

#include <format>
#include <optional>
#include <string>
#include <vector>

namespace httc {

// Represents how well a URI pattern matches a given URI.
enum class URIMatch : uint8_t {
    NO_MATCH,
    WILD_MATCH, // e.g., /path/* matches /path/anything/here
    PARAM_MATCH, // e.g., /path/:param matches /path/value, but better than /path/*
    FULL_MATCH, // e.g., /path/exact matches /path/exact, better than anything else
};

class URI {
public:
    URI() = delete;

    [[nodiscard]] static URI root();
    [[nodiscard]] static std::optional<URI> parse(std::string_view url_decoded);

    // Symmetric match between two route patterns, used to detect overlapping routes.
    // ':param' and '*' segments are special on both sides.
    [[nodiscard]] URIMatch match(const URI& other) const;

    // Match this route pattern against a concrete request URI. Only this URI's ':param' and
    // '*' segments are special; the request's segments are always compared literally.
    // A non-NO_MATCH result guarantees the request has a segment for every ':param'.
    [[nodiscard]] URIMatch match_request(const URI& request) const;

    [[nodiscard]] const std::vector<std::string>& paths() const;
    [[nodiscard]] const std::vector<std::pair<std::string, std::string>>& query() const;
    [[nodiscard]] std::optional<std::string_view> query_param(std::string_view param) const;

    [[nodiscard]] std::string to_string() const;
    [[nodiscard]] std::string path() const;

private:
    URI(std::vector<std::string>&& paths, std::vector<std::pair<std::string, std::string>>&& query)
    : m_paths(std::move(paths)), m_query(std::move(query)) {
    }

    std::vector<std::string> m_paths;
    std::vector<std::pair<std::string, std::string>> m_query;
};

}

template<>
struct std::formatter<httc::URI> : std::formatter<std::string> {
    auto static format(const httc::URI& uri, std::format_context& ctx) {
        auto out = ctx.out();
        for (const auto& path : uri.paths()) {
            out = std::format_to(out, "/{}", path);
        }
        if (!uri.query().empty()) {
            out = std::format_to(out, "?");
            bool first = true;
            for (const auto& [key, value] : uri.query()) {
                if (!first) {
                    out = std::format_to(out, "&");
                }
                out = std::format_to(out, "{}={}", key, value);
                first = false;
            }
        }
        return out;
    }
};
