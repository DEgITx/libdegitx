#include <degitx/core/ascii.hpp>
#include <degitx/core/assert.hpp>
#include <degitx/url/detail/chars.hpp>
#include <degitx/url/url.hpp>

#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace degitx::url {
namespace {

constexpr std::size_t kNpos = std::string_view::npos;

[[nodiscard]] Error parse_failure(std::string_view what, std::size_t offset) {
    return {Errc::parse_error, std::format("URL: {} at offset {}", what, offset)};
}

[[nodiscard]] constexpr bool is_scheme_char(char c) noexcept {
    return ascii_is_alnum(c) || c == '+' || c == '-' || c == '.';
}

// The offset of the first byte in [begin, end) that is neither in `mask` nor part of a
// complete percent-escape; kNpos if there is none.
[[nodiscard]] std::size_t find_invalid(std::string_view s, std::size_t begin, std::size_t end,
                                       std::uint8_t mask) noexcept {
    for (std::size_t i = begin; i < end; ++i) {
        const char c = s[i];
        if (c == '%') {
            if (i + 2 >= end || !ascii_is_hex_digit(s[i + 1]) || !ascii_is_hex_digit(s[i + 2])) {
                return i;
            }
            i += 2;
        } else if (!detail::in_class(c, mask)) {
            return i;
        }
    }
    return kNpos;
}

// dec-octet "." dec-octet "." dec-octet "." dec-octet; no leading zeros (RFC 3986 §3.2.2).
[[nodiscard]] bool is_ipv4(std::string_view s) noexcept {
    for (int part = 0; part < 4; ++part) {
        if (part != 0) {
            if (s.empty() || s.front() != '.') {
                return false;
            }
            s.remove_prefix(1);
        }
        std::size_t digits = 0;
        unsigned value = 0;
        while (digits < s.size() && digits < 4 && ascii_is_digit(s[digits])) {
            value = (value * 10) + static_cast<unsigned>(s[digits] - '0');
            ++digits;
        }
        if (digits == 0 || digits > 3 || value > 255 || (digits > 1 && s.front() == '0')) {
            return false;
        }
        s.remove_prefix(digits);
    }
    return s.empty();
}

// IPv6address of RFC 3986 §3.2.2: eight groups of 1-4 hex digits, or fewer around one "::",
// with an optional dotted quad as the last two groups.
[[nodiscard]] bool is_ipv6(std::string_view s) noexcept {
    std::size_t i = 0;
    int groups = 0;
    bool compressed = false;
    if (s.starts_with("::")) {
        compressed = true;
        i = 2;
        if (i == s.size()) {
            return true;
        }
    }
    while (true) {
        const std::size_t colon = s.find(':', i);
        const std::size_t end = colon == kNpos ? s.size() : colon;
        const std::string_view piece = s.substr(i, end - i);
        if (piece.find('.') != kNpos) {
            if (colon != kNpos || !is_ipv4(piece)) {
                return false;
            }
            groups += 2;
            break;
        }
        if (piece.empty() || piece.size() > 4) {
            return false;
        }
        for (const char c : piece) {
            if (!ascii_is_hex_digit(c)) {
                return false;
            }
        }
        ++groups;
        if (colon == kNpos) {
            break;
        }
        i = colon + 1;
        if (i < s.size() && s[i] == ':') {
            if (compressed) {
                return false;
            }
            compressed = true;
            ++i;
            if (i == s.size()) {
                break;
            }
        } else if (i == s.size()) {
            return false; // a single trailing ':'
        }
    }
    return compressed ? groups <= 7 : groups == 8;
}

// IPvFuture = "v" 1*HEXDIG "." 1*( unreserved / sub-delims / ":" )
[[nodiscard]] bool is_ip_future(std::string_view s) noexcept {
    if (s.size() < 4 || ascii_to_lower(s[0]) != 'v') {
        return false;
    }
    std::size_t i = 1;
    while (i < s.size() && ascii_is_hex_digit(s[i])) {
        ++i;
    }
    if (i == 1 || i + 1 >= s.size() || s[i] != '.') {
        return false;
    }
    for (++i; i < s.size(); ++i) {
        if (!detail::in_class(s[i], detail::kUserinfo)) {
            return false;
        }
    }
    return true;
}

// Schemes whose URLs identify a host (RFC 9110 §4.2, RFC 6455 §3).
[[nodiscard]] bool needs_host(std::string_view scheme) noexcept {
    return iequals(scheme, "http") || iequals(scheme, "https") || iequals(scheme, "ws") ||
           iequals(scheme, "wss");
}

[[nodiscard]] bool empty_path_is_root(std::string_view scheme) noexcept {
    return needs_host(scheme) || iequals(scheme, "ftp");
}

// RFC 3986 §5.2.4, appending to `out`; never removes what `out` held before.
void remove_dot_segments(std::string_view in, std::string& out) {
    const std::size_t base = out.size();
    const auto pop_segment = [&out, base] {
        const std::size_t slash = out.rfind('/');
        out.resize(slash == kNpos || slash < base ? base : slash);
    };
    while (!in.empty()) {
        if (in.starts_with("../")) {
            in.remove_prefix(3);
        } else if (in.starts_with("./") || in.starts_with("/./")) {
            in.remove_prefix(2);
        } else if (in == "/.") {
            out += '/';
            break;
        } else if (in.starts_with("/../")) {
            in.remove_prefix(3);
            pop_segment();
        } else if (in == "/..") {
            pop_segment();
            out += '/';
            break;
        } else if (in == "." || in == "..") {
            break;
        } else {
            const std::size_t next = in.find('/', 1);
            const std::size_t length = next == kNpos ? in.size() : next;
            out.append(in.substr(0, length));
            in.remove_prefix(length);
        }
    }
}

// A path without an authority must not start with "//", which would read as one: "/." in
// front keeps the meaning (as the WHATWG URL standard does).
void protect_path(std::string& out, std::size_t path_begin, bool has_authority) {
    if (!has_authority && out.size() - path_begin >= 2 && out[path_begin] == '/' &&
        out[path_begin + 1] == '/') {
        out.insert(path_begin, "/.");
    }
}

// Percent-escapes with upper-case hex, unreserved characters decoded; optionally lower case
// for the rest (hosts).
void append_normalized(std::string& out, std::string_view s, bool lower) {
    for (std::size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c != '%') {
            out += lower ? ascii_to_lower(c) : c;
            continue;
        }
        const auto byte =
            static_cast<char>((detail::hex_value(s[i + 1]) << 4U) | detail::hex_value(s[i + 2]));
        if (detail::in_class(byte, detail::kUnreserved)) {
            out += lower ? ascii_to_lower(byte) : byte;
        } else {
            out += '%';
            out += ascii_to_upper(s[i + 1]);
            out += ascii_to_upper(s[i + 2]);
        }
        i += 2;
    }
}

} // namespace

struct Parser {
    [[nodiscard]] static Result<Url> run(std::string text, bool require_scheme);
    [[nodiscard]] static Status authority(Url& url, std::size_t begin, std::size_t end);

    [[nodiscard]] static Url::Range range(std::size_t begin, std::size_t end) noexcept {
        return {.begin = static_cast<std::uint32_t>(begin), .end = static_cast<std::uint32_t>(end)};
    }
};

Status Parser::authority(Url& url, std::size_t begin, std::size_t end) {
    const std::string_view s = url.text_;
    std::size_t host_begin = begin;
    if (const std::size_t at = s.substr(begin, end - begin).find('@'); at != kNpos) {
        if (const std::size_t bad = find_invalid(s, begin, begin + at, detail::kUserinfo);
            bad != kNpos) {
            return parse_failure("invalid character in the user information", bad);
        }
        url.userinfo_ = range(begin, begin + at);
        url.flags_ |= Url::kHasUserinfo;
        host_begin = begin + at + 1;
    }

    std::size_t host_end = 0;
    if (host_begin < end && s[host_begin] == '[') {
        const std::size_t close = s.find(']', host_begin);
        if (close == kNpos || close >= end) {
            return parse_failure("unclosed IP literal", host_begin);
        }
        const std::string_view literal = s.substr(host_begin + 1, close - host_begin - 1);
        if (is_ipv6(literal)) {
            url.host_kind_ = HostKind::ipv6;
        } else if (is_ip_future(literal)) {
            url.host_kind_ = HostKind::ip_future;
        } else {
            return parse_failure("invalid IP literal", host_begin);
        }
        host_end = close + 1;
        if (host_end < end && s[host_end] != ':') {
            return parse_failure("unexpected character after the IP literal", host_end);
        }
    } else {
        const std::size_t colon = s.substr(host_begin, end - host_begin).find(':');
        host_end = colon == kNpos ? end : host_begin + colon;
        if (const std::size_t bad = find_invalid(s, host_begin, host_end, detail::kRegName);
            bad != kNpos) {
            return parse_failure("invalid character in the host", bad);
        }
        url.host_kind_ =
            is_ipv4(s.substr(host_begin, host_end - host_begin)) ? HostKind::ipv4 : HostKind::name;
    }
    url.host_ = range(host_begin, host_end);

    if (host_end < end) { // s[host_end] == ':'
        url.flags_ |= Url::kHasPort;
        url.port_ = range(host_end + 1, end);
        std::uint32_t value = 0;
        for (std::size_t i = host_end + 1; i < end; ++i) {
            if (!ascii_is_digit(s[i])) {
                return parse_failure("invalid character in the port", i);
            }
            value = (value * 10) + static_cast<std::uint32_t>(s[i] - '0');
            if (value > std::numeric_limits<std::uint16_t>::max()) {
                return parse_failure("port above 65535", host_end + 1);
            }
        }
        if (end > host_end + 1) {
            url.port_value_ = static_cast<std::uint16_t>(value);
            url.flags_ |= Url::kHasPortValue;
        }
    }
    return {};
}

Result<Url> Parser::run(std::string text, bool require_scheme) {
    if (text.size() >= std::numeric_limits<std::uint32_t>::max()) {
        return Error(Errc::limit_exceeded, "URL: 4 GiB or longer");
    }
    Url url;
    url.text_ = std::move(text);
    const std::string_view s = url.text_;
    std::size_t i = 0;

    if (!s.empty() && ascii_is_alpha(s[0])) {
        std::size_t j = 1;
        while (j < s.size() && is_scheme_char(s[j])) {
            ++j;
        }
        if (j < s.size() && s[j] == ':') {
            url.scheme_ = range(0, j);
            url.flags_ |= Url::kHasScheme;
            i = j + 1;
        }
    }
    if (require_scheme && !url.has_scheme()) {
        return parse_failure("no scheme", 0);
    }

    if (s.substr(i, 2) == "//") {
        const std::size_t begin = i + 2;
        std::size_t end = s.find_first_of("/?#", begin);
        end = end == kNpos ? s.size() : end;
        DEGITX_TRY(authority(url, begin, end));
        i = end;
    }

    // One pass: '?' and '#' are not path characters, so the check stops where the path ends.
    std::size_t path_end = find_invalid(s, i, s.size(), detail::kPath);
    if (path_end == kNpos) {
        path_end = s.size();
    } else if (s[path_end] != '?' && s[path_end] != '#') {
        return parse_failure("invalid character in the path", path_end);
    }
    if (!url.has_scheme() && !url.has_authority()) {
        // path-noscheme: a ':' in the first segment would make it a scheme.
        const std::size_t slash = s.substr(i, path_end - i).find('/');
        const std::size_t segment_end = slash == kNpos ? path_end : i + slash;
        if (const std::size_t colon = s.substr(i, segment_end - i).find(':'); colon != kNpos) {
            return parse_failure("':' in the first segment of a relative path", i + colon);
        }
    }
    url.path_ = range(i, path_end);
    i = path_end;

    if (i < s.size() && s[i] == '?') {
        std::size_t end = find_invalid(s, i + 1, s.size(), detail::kQuery);
        if (end == kNpos) {
            end = s.size();
        } else if (s[end] != '#') {
            return parse_failure("invalid character in the query", end);
        }
        url.query_ = range(i + 1, end);
        url.flags_ |= Url::kHasQuery;
        i = end;
    }
    if (i < s.size()) { // s[i] == '#'
        if (const std::size_t bad = find_invalid(s, i + 1, s.size(), detail::kQuery);
            bad != kNpos) {
            return parse_failure("invalid character in the fragment", bad);
        }
        url.fragment_ = range(i + 1, s.size());
        url.flags_ |= Url::kHasFragment;
    }

    if (url.has_scheme() && needs_host(url.scheme()) && url.host().empty()) {
        return parse_failure("the scheme needs a host", url.scheme_.end);
    }
    return url;
}

std::optional<std::uint16_t> default_port(std::string_view scheme) noexcept {
    if (iequals(scheme, "http") || iequals(scheme, "ws")) {
        return std::uint16_t{80};
    }
    if (iequals(scheme, "https") || iequals(scheme, "wss")) {
        return std::uint16_t{443};
    }
    if (iequals(scheme, "ftp")) {
        return std::uint16_t{21};
    }
    return std::nullopt;
}

Result<Url> Url::parse(std::string_view text) {
    return Parser::run(std::string(text), true);
}

Result<Url> Url::parse_reference(std::string_view text) {
    return Parser::run(std::string(text), false);
}

std::string_view Url::authority() const noexcept {
    if (!has_authority()) {
        return {};
    }
    const std::uint32_t begin = has(kHasUserinfo) ? userinfo_.begin : host_.begin;
    const std::uint32_t end = has(kHasPort) ? port_.end : host_.end;
    return view({.begin = begin, .end = end});
}

std::string_view Url::hostname() const noexcept {
    std::string_view host = view(host_);
    if (host_kind_ == HostKind::ipv6 || host_kind_ == HostKind::ip_future) {
        host = host.substr(1, host.size() - 2);
    }
    return host;
}

std::optional<std::uint16_t> Url::port_or_default() const noexcept {
    if (const std::optional<std::uint16_t> explicit_port = port()) {
        return explicit_port;
    }
    return default_port(scheme());
}

std::string_view Url::path_and_query() const noexcept {
    return view({.begin = path_.begin, .end = has(kHasQuery) ? query_.end : path_.end});
}

std::string_view Url::without_fragment() const noexcept {
    if (!has(kHasFragment)) {
        return text_;
    }
    return std::string_view{text_}.substr(0, fragment_.begin - 1);
}

Result<Url> Url::resolve(std::string_view reference) const {
    DEGITX_TRY_ASSIGN(const Url parsed, parse_reference(reference));
    return resolve(parsed);
}

Result<Url> Url::resolve(const Url& reference) const {
    if (!has_scheme()) {
        return Error(Errc::invalid_argument, "URL: resolving against a base without a scheme");
    }
    const Url& r = reference;
    std::string out;
    out.reserve(text_.size() + r.text_.size());
    out += r.has_scheme() ? r.scheme() : scheme();
    out += ':';

    bool authority_defined = false;
    const auto put_authority = [&](const Url& from) {
        out += "//";
        out += from.authority();
        authority_defined = true;
    };
    const auto put_query = [&out](const Url& from) {
        if (const std::optional<std::string_view> query = from.query()) {
            out += '?';
            out += *query;
        }
    };

    std::size_t path_begin = 0;
    if (r.has_scheme() || r.has_authority()) {
        if (r.has_authority()) {
            put_authority(r);
        }
        path_begin = out.size();
        remove_dot_segments(r.path(), out);
        protect_path(out, path_begin, authority_defined);
        put_query(r);
    } else {
        if (has_authority()) {
            put_authority(*this);
        }
        path_begin = out.size();
        if (r.path().empty()) {
            out += path();
            put_query(r.has(kHasQuery) ? r : *this);
        } else {
            if (r.path().front() == '/') {
                remove_dot_segments(r.path(), out);
            } else {
                // §5.2.3 merge: the base path up to its last '/', then the reference.
                std::string merged;
                if (has_authority() && path().empty()) {
                    merged = "/";
                } else if (const std::size_t slash = path().rfind('/'); slash != kNpos) {
                    merged = path().substr(0, slash + 1);
                }
                merged += r.path();
                remove_dot_segments(merged, out);
            }
            protect_path(out, path_begin, authority_defined);
            put_query(r);
        }
    }
    if (const std::optional<std::string_view> fragment = r.fragment()) {
        out += '#';
        out += *fragment;
    }
    return Parser::run(std::move(out), true);
}

Url Url::normalized() const {
    std::string out;
    out.reserve(text_.size() + 1);
    if (has_scheme()) {
        for (const char c : scheme()) {
            out += ascii_to_lower(c);
        }
        out += ':';
    }
    if (has_authority()) {
        out += "//";
        if (const std::optional<std::string_view> info = userinfo()) {
            append_normalized(out, *info, false);
            out += '@';
        }
        append_normalized(out, host(), true);
        if (const std::optional<std::uint16_t> value = port();
            value && value != default_port(scheme())) {
            std::array<char, 8> digits{};
            out += ':';
            out.append(digits.data(),
                       std::to_chars(digits.data(), digits.data() + digits.size(), *value).ptr);
        }
    }
    const std::size_t path_begin = out.size();
    if (has_scheme()) {
        std::string decoded;
        decoded.reserve(path_.end - path_.begin);
        append_normalized(decoded, path(), false);
        remove_dot_segments(decoded, out);
        protect_path(out, path_begin, has_authority());
        if (has_authority() && out.size() == path_begin && empty_path_is_root(scheme())) {
            out += '/';
        }
    } else {
        append_normalized(out, path(), false);
    }
    if (const std::optional<std::string_view> text = query()) {
        out += '?';
        append_normalized(out, *text, false);
    }
    if (const std::optional<std::string_view> text = fragment()) {
        out += '#';
        append_normalized(out, *text, false);
    }
    Result<Url> url = Parser::run(std::move(out), false);
    DEGITX_CHECK_MSG(url.has_value(), "URL normalization produced an invalid URL");
    return std::move(url).value();
}

} // namespace degitx::url
