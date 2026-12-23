#include <degitx/core/ascii.hpp>
#include <degitx/core/assert.hpp>
#include <degitx/http/detail/syntax.hpp>
#include <degitx/http/parser.hpp>

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace degitx::http::detail {
namespace {

// Headers keeps 32-bit offsets; no sane limit comes near this.
constexpr std::size_t kMaxText = std::size_t{1} << 30U;
// Below this a reservation is not worth a search for the end of the head.
constexpr std::size_t kMinHeadReserve = 64;

Error parse_error(StaticText what) {
    return Error{Errc::parse_error, what};
}

// The end of the first line in input[pos..] ('\n' included), or input.size() if it does not end.
std::size_t line_end(std::string_view input, std::size_t pos) noexcept {
    const void* found = std::memchr(input.data() + pos, '\n', input.size() - pos);
    return found == nullptr
               ? input.size()
               : static_cast<std::size_t>(static_cast<const char*>(found) - input.data()) + 1;
}

int hex_value(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    return ascii_to_lower(c) - 'a' + 10;
}

// HTTP-version = "HTTP/" DIGIT "." DIGIT
Result<Version> parse_version(std::string_view text) {
    if (text.size() != 8 || !text.starts_with("HTTP/") || !ascii_is_digit(text[5]) ||
        text[6] != '.' || !ascii_is_digit(text[7])) {
        return parse_error("http: malformed HTTP version");
    }
    if (text[5] != '1') {
        return Error{Errc::unsupported, "http: only HTTP/1.x is supported"};
    }
    return text[7] == '0' ? Version::http_1_0 : Version::http_1_1;
}

// authority-form = uri-host ":" port, for CONNECT.
bool is_authority_form(std::string_view target) noexcept {
    const std::size_t colon = target.rfind(':');
    if (colon == std::string_view::npos || colon == 0 || colon + 1 == target.size() ||
        target.size() - colon - 1 > 5) {
        return false;
    }
    const std::string_view port = target.substr(colon + 1);
    return std::ranges::all_of(port, ascii_is_digit) &&
           target.find_first_of("/?@") == std::string_view::npos;
}

// absolute-form starts with a scheme: ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ) ":"
bool has_scheme(std::string_view target) noexcept {
    const std::size_t colon = target.find(':');
    if (colon == std::string_view::npos || colon == 0 || !ascii_is_alpha(target[0])) {
        return false;
    }
    return std::ranges::all_of(target.substr(0, colon), [](char c) {
        return ascii_is_alnum(c) || c == '+' || c == '-' || c == '.';
    });
}

// chunk-ext = *( BWS ";" BWS chunk-ext-name [ BWS "=" BWS chunk-ext-val ] )
Status check_chunk_extensions(std::string_view text) {
    std::size_t i = 0;
    const auto skip_bws = [&] {
        while (i < text.size() && is_ows(text[i])) {
            ++i;
        }
    };
    const auto skip_token = [&] {
        const std::size_t start = i;
        while (i < text.size() && is_tchar(text[i])) {
            ++i;
        }
        return i > start;
    };
    const auto bad = [] {
        return parse_error("http: malformed chunk extension");
    };
    for (;;) {
        skip_bws();
        if (i == text.size()) {
            // Whitespace only before an extension.
            return text.empty() || !is_ows(text.back()) ? Status{} : Status{bad()};
        }
        if (text[i] != ';') {
            return bad();
        }
        ++i;
        skip_bws();
        if (!skip_token()) {
            return bad();
        }
        skip_bws();
        if (i == text.size() || text[i] != '=') {
            continue;
        }
        ++i;
        skip_bws();
        if (i < text.size() && text[i] == '"') {
            ++i;
            for (;;) {
                if (i == text.size()) {
                    return bad();
                }
                const char c = text[i];
                if (c == '"') {
                    ++i;
                    break;
                }
                if (c == '\\') {
                    if (i + 1 == text.size() || !has_class(text[i + 1], kFieldChar)) {
                        return bad();
                    }
                    i += 2;
                    continue;
                }
                if (!has_class(c, kQdtext)) {
                    return bad();
                }
                ++i;
            }
        } else if (!skip_token()) {
            return bad();
        }
    }
}

} // namespace

ParserCore::ParserCore(bool requests, const ParserLimits& limits)
    : limits_(limits), requests_(requests) {
    limits_.max_head_size = std::min(limits_.max_head_size, kMaxText);
    limits_.max_trailer_size = std::min(limits_.max_trailer_size, kMaxText);
}

Result<ParseResult> ParserCore::parse(std::string_view input) {
    switch (state_) {
    case State::upgraded:
        return Error{Errc::invalid_state, "http: the connection changed protocol"};
    case State::closed:
        return Error{Errc::invalid_state, "http: the connection was closed"};
    case State::failed:
        return Error{Errc::invalid_state, "http: the parser failed earlier"};
    default:
        break;
    }
    Result<ParseResult> result = step(input);
    if (!result) {
        error_status_ = status_for(result.error().code());
        state_ = State::failed;
    }
    return result;
}

int ParserCore::status_for(Errc code) const noexcept {
    if (status_hint_ != 0) {
        return status_hint_;
    }
    switch (code) {
    case Errc::limit_exceeded:
        switch (state_) {
        case State::head:
            // Before the end of the first line, the request line itself is too long.
            return line_count_ == 0 ? 414 : 431;
        case State::trailers:
            return 431;
        default:
            return 413;
        }
    case Errc::unsupported:
        return 501;
    default:
        return 400;
    }
}

Result<ParseResult> ParserCore::step(std::string_view input) {
    switch (state_) {
    case State::head:
        return read_head(input);
    case State::length_body: {
        if (input.empty()) {
            return ParseResult{};
        }
        const auto size =
            static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, input.size()));
        remaining_ -= size;
        if (remaining_ == 0) {
            state_ = State::complete;
        }
        return ParseResult{
            .status = ParseStatus::body, .consumed = size, .body = input.substr(0, size)};
    }
    case State::close_body: {
        if (input.empty()) {
            return ParseResult{};
        }
        // Up to the limit the bytes are body, whatever the split: the error comes only when a
        // byte past it arrives, so a body read whole and in pieces reports the same.
        const auto size = static_cast<std::size_t>(
            std::min<std::uint64_t>(limits_.max_body_size - body_size_, input.size()));
        if (size == 0) {
            return Error{Errc::limit_exceeded, "http: body too large"};
        }
        body_size_ += size;
        return ParseResult{
            .status = ParseStatus::body, .consumed = size, .body = input.substr(0, size)};
    }
    case State::chunk_line:
    case State::chunk_data:
    case State::chunk_data_end:
    case State::trailers:
        return read_chunked(input);
    case State::complete:
        return complete_message(0);
    case State::upgraded:
    case State::closed:
    case State::failed:
        break;
    }
    DEGITX_UNREACHABLE();
}

Result<ParseResult> ParserCore::read_head(std::string_view input) {
    if (text_.empty() && text_.capacity() < kMinHeadReserve) {
        // The text becomes the message's Headers, so it is new for every message: size it
        // once, by the head when it is all here, instead of growing it line by line.
        const std::size_t end = input.find("\r\n\r\n");
        text_.reserve(std::min(limits_.max_head_size,
                               end == std::string_view::npos ? input.size() : end + 4));
    }
    std::size_t pos = 0;
    while (pos < input.size()) {
        const std::size_t end = line_end(input, pos);
        if (end - pos > limits_.max_head_size - text_.size() - skipped_) {
            return Error{Errc::limit_exceeded, "http: head too large"};
        }
        text_.append(input.substr(pos, end - pos));
        pos = end;
        if (text_.back() != '\n') {
            break;
        }
        const std::size_t size = text_.size();
        if (size - line_start_ < 2 || text_[size - 2] != '\r') {
            return parse_error("http: line not ended by CRLF");
        }
        if (size - line_start_ > 2) {
            line_start_ = size;
            if (++line_count_ > limits_.max_header_count + 1) {
                return Error{Errc::limit_exceeded, "http: too many header fields"};
            }
            continue;
        }
        if (line_start_ == 0) {
            // An empty line before the start line: RFC 9112 §2.2 lets servers skip it.
            if (!requests_) {
                return parse_error("http: empty line before the status line");
            }
            skipped_ += 2;
            text_.clear();
            continue;
        }
        DEGITX_TRY(parse_head());
        return ParseResult{.status = ParseStatus::head, .consumed = pos};
    }
    return ParseResult{.consumed = input.size()};
}

Status ParserCore::parse_head() {
    const std::size_t first_end = text_.find("\r\n");
    const std::string_view start_line = std::string_view(text_).substr(0, first_end);
    trailers.clear();
    Headers headers;
    headers.entries_.reserve(line_count_);
    if (requests_) {
        DEGITX_TRY(parse_request_line(start_line));
        DEGITX_TRY(parse_fields(text_, first_end + 2, headers, false));
        request.headers = std::move(headers);
        DEGITX_TRY(decide_request_framing());
    } else {
        DEGITX_TRY(parse_status_line(start_line));
        DEGITX_TRY(parse_fields(text_, first_end + 2, headers, true));
        response.headers = std::move(headers);
        DEGITX_TRY(decide_response_framing());
    }
    text_.clear();
    switch (framing_) {
    case Framing::none:
        state_ = State::complete;
        break;
    case Framing::length:
        remaining_ = length_;
        state_ = State::length_body;
        break;
    case Framing::chunked:
        state_ = State::chunk_line;
        break;
    case Framing::until_close:
        state_ = State::close_body;
        break;
    }
    return {};
}

Status ParserCore::parse_request_line(std::string_view line) {
    const std::size_t method_end = line.find(' ');
    if (method_end == std::string_view::npos) {
        return parse_error("http: malformed request line");
    }
    const std::string_view method = line.substr(0, method_end);
    const std::string_view rest = line.substr(method_end + 1);
    const std::size_t target_end = rest.find(' ');
    if (target_end == std::string_view::npos) {
        return parse_error("http: malformed request line");
    }
    const std::string_view target = rest.substr(0, target_end);
    if (!is_token(method)) {
        return parse_error("http: invalid method");
    }
    const Result<Version> parsed_version = parse_version(rest.substr(target_end + 1));
    if (!parsed_version) {
        if (parsed_version.error().code() == Errc::unsupported) {
            status_hint_ = 505;
        }
        return parsed_version.error();
    }
    const Version version = *parsed_version;
    if (target.empty() || !is_target_text(target)) {
        return parse_error("http: invalid request target");
    }
    bool form_ok = false;
    if (method == "CONNECT") {
        form_ok = is_authority_form(target);
    } else if (target == "*") {
        form_ok = method == "OPTIONS";
    } else {
        form_ok = target.front() == '/' || has_scheme(target);
    }
    if (!form_ok) {
        return parse_error("http: request target of the wrong form for the method");
    }
    request.method.assign(method);
    request.target.assign(target);
    request.version = version;
    return {};
}

Status ParserCore::parse_status_line(std::string_view line) {
    // status-line = HTTP-version SP status-code SP [ reason-phrase ]; the second SP is often
    // missing when the reason is empty, which does not affect framing.
    if (line.size() < 12 || line[8] != ' ' || (line.size() > 12 && line[12] != ' ')) {
        return parse_error("http: malformed status line");
    }
    DEGITX_TRY_ASSIGN(const Version version, parse_version(line.substr(0, 8)));
    const std::string_view code = line.substr(9, 3);
    if (!std::ranges::all_of(code, ascii_is_digit) || code[0] < '1' || code[0] > '5') {
        return parse_error("http: invalid status code");
    }
    const std::string_view reason = line.size() > 12 ? line.substr(13) : std::string_view{};
    if (!is_field_text(reason)) {
        return parse_error("http: invalid reason phrase");
    }
    response.status = ((code[0] - '0') * 100) + ((code[1] - '0') * 10) + (code[2] - '0');
    response.reason.assign(reason);
    response.version = version;
    return {};
}

Status ParserCore::parse_fields(std::string& text, std::size_t begin, Headers& headers,
                                bool allow_fold) {
    const std::size_t end = text.size() - 2; // the empty line
    std::size_t pos = begin;
    while (pos < end) {
        const std::size_t eol = text.find("\r\n", pos);
        // Not empty: only the last line is.
        const std::string_view line = std::string_view(text).substr(pos, eol - pos);
        if (is_ows(line.front())) {
            // obs-fold: the value goes on. A user agent replaces it with spaces (RFC 9112 §5.2).
            if (!allow_fold || headers.entries_.empty()) {
                return parse_error("http: header line folded (obs-fold)");
            }
            if (!is_field_text(line)) {
                return parse_error("http: invalid character in a header value");
            }
            text[pos - 2] = ' ';
            text[pos - 1] = ' ';
            Headers::Entry& last = headers.entries_.back();
            const std::string_view value =
                trim_ows(std::string_view(text).substr(last.value_begin, eol - last.value_begin));
            last.value_begin = static_cast<std::uint32_t>(value.data() - text.data());
            last.value_size = static_cast<std::uint32_t>(value.size());
            pos = eol + 2;
            continue;
        }
        const std::size_t colon = line.find(':');
        if (colon == std::string_view::npos) {
            return parse_error("http: header line without a colon");
        }
        if (!is_token(line.substr(0, colon))) {
            return parse_error("http: invalid header name");
        }
        if (!is_field_text(line.substr(colon + 1))) {
            return parse_error("http: invalid character in a header value");
        }
        const std::string_view value = trim_ows(line.substr(colon + 1));
        headers.entries_.push_back(
            Headers::Entry{.name_begin = static_cast<std::uint32_t>(pos),
                           .name_size = static_cast<std::uint32_t>(colon),
                           .value_begin = static_cast<std::uint32_t>(value.data() - text.data()),
                           .value_size = static_cast<std::uint32_t>(value.size())});
        pos = eol + 2;
    }
    headers.text_ = std::move(text);
    return {};
}

Result<bool> ParserCore::transfer_chunked(const Headers& headers) const {
    bool any = false;
    bool chunked_last = false;
    int chunked_count = 0;
    bool other = false;
    for (const Field field : headers) {
        if (!iequals(field.name, "Transfer-Encoding")) {
            continue;
        }
        any = true;
        std::string_view rest = field.value;
        while (!rest.empty()) {
            const std::size_t comma = rest.find(',');
            const std::string_view element = trim_ows(rest.substr(0, comma));
            rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
            if (element.empty()) {
                continue; // empty list elements do not count (RFC 9110 §5.6.1)
            }
            if (iequals(element, "chunked")) {
                ++chunked_count;
                chunked_last = true;
            } else {
                other = true;
                chunked_last = false;
            }
        }
    }
    if (!any) {
        return false;
    }
    if (chunked_count > 1) {
        return parse_error("http: chunked applied more than once");
    }
    if (!chunked_last) {
        // A request cannot be framed then (RFC 9112 §6.3); a response would run until the
        // close in a coding we cannot decode.
        if (requests_) {
            return parse_error("http: the final transfer coding is not chunked");
        }
        return Error{Errc::unsupported, "http: transfer coding other than chunked"};
    }
    if (other) {
        return Error{Errc::unsupported, "http: transfer coding other than chunked"};
    }
    return true;
}

Status ParserCore::read_content_length(const Headers& headers) {
    std::optional<std::uint64_t> length;
    for (const Field field : headers) {
        if (!iequals(field.name, "Content-Length")) {
            continue;
        }
        // A list of the same value ("42, 42") is the same length (RFC 9110 §8.6).
        std::string_view rest = field.value;
        for (;;) {
            const std::size_t comma = rest.find(',');
            const std::string_view element = trim_ows(rest.substr(0, comma));
            if (element.empty() || !std::ranges::all_of(element, ascii_is_digit)) {
                return parse_error("http: invalid Content-Length");
            }
            std::uint64_t value = 0;
            for (const char c : element) {
                const auto digit = static_cast<std::uint64_t>(c - '0');
                if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10) {
                    return parse_error("http: Content-Length too large");
                }
                value = (value * 10) + digit;
            }
            if (length && *length != value) {
                return parse_error("http: conflicting Content-Length values");
            }
            length = value;
            if (comma == std::string_view::npos) {
                break;
            }
            rest = rest.substr(comma + 1);
        }
    }
    length_ = length.value_or(0);
    if (length_ > limits_.max_body_size) {
        status_hint_ = 413;
        return Error{Errc::limit_exceeded, "http: body too large"};
    }
    framing_ = length_ > 0 ? Framing::length : Framing::none;
    return {};
}

Status ParserCore::decide_request_framing() {
    const Headers& headers = request.headers;
    const std::size_t hosts = headers.count("Host");
    if (hosts > 1 || (hosts == 0 && request.version == Version::http_1_1)) {
        return parse_error("http: a request needs exactly one Host");
    }
    keep_alive_ = request.version == Version::http_1_1
                      ? !headers.has_token("Connection", "close")
                      : headers.has_token("Connection", "keep-alive");
    length_ = 0;
    DEGITX_TRY_ASSIGN(const bool chunked, transfer_chunked(headers));
    if (chunked) {
        // Either would let two parsers disagree about where the request ends (RFC 9112 §6.1).
        if (headers.contains("Content-Length")) {
            return parse_error("http: both Transfer-Encoding and Content-Length");
        }
        if (request.version == Version::http_1_0) {
            return parse_error("http: Transfer-Encoding in an HTTP/1.0 request");
        }
        framing_ = Framing::chunked;
        return {};
    }
    return read_content_length(headers);
}

Status ParserCore::decide_response_framing() {
    const Headers& headers = response.headers;
    const int status = response.status;
    keep_alive_ = response.version == Version::http_1_1
                      ? !headers.has_token("Connection", "close")
                      : headers.has_token("Connection", "keep-alive");
    length_ = 0;
    framing_ = Framing::none;
    upgrade_after_ = status == 101 || (connect_request_ && status / 100 == 2);
    if (upgrade_after_) {
        keep_alive_ = false;
        return {};
    }
    // RFC 9112 §6.3: these never have a body, whatever the fields say.
    if (head_request_ || status / 100 == 1 || status == 204 || status == 304) {
        return {};
    }
    DEGITX_TRY_ASSIGN(const bool chunked, transfer_chunked(headers));
    if (chunked) {
        // Transfer-Encoding wins over Content-Length, but the connection is suspect after it.
        if (headers.contains("Content-Length") || response.version == Version::http_1_0) {
            keep_alive_ = false;
        }
        framing_ = Framing::chunked;
        return {};
    }
    if (headers.contains("Content-Length")) {
        return read_content_length(headers);
    }
    framing_ = Framing::until_close;
    keep_alive_ = false;
    return {};
}

Result<ParseResult> ParserCore::read_chunked(std::string_view input) {
    std::size_t pos = 0;
    for (;;) {
        if (pos == input.size()) {
            return ParseResult{.consumed = pos};
        }
        switch (state_) {
        case State::chunk_line: {
            const std::size_t end = line_end(input, pos);
            if (end - pos > kMaxChunkLine - chunk_line_.size()) {
                return Error{Errc::limit_exceeded, "http: chunk size line too long"};
            }
            chunk_line_.append(input.substr(pos, end - pos));
            pos = end;
            if (chunk_line_.back() == '\n') {
                DEGITX_TRY(parse_chunk_line());
            }
            break;
        }
        case State::chunk_data: {
            const auto size =
                static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, input.size() - pos));
            remaining_ -= size;
            if (remaining_ == 0) {
                state_ = State::chunk_data_end;
                crlf_seen_ = 0;
            }
            return ParseResult{.status = ParseStatus::body,
                               .consumed = pos + size,
                               .body = input.substr(pos, size)};
        }
        case State::chunk_data_end:
            if (input[pos] != (crlf_seen_ == 0 ? '\r' : '\n')) {
                return parse_error("http: chunk data not followed by CRLF");
            }
            ++pos;
            if (++crlf_seen_ == 2) {
                state_ = State::chunk_line;
            }
            break;
        case State::trailers: {
            const std::size_t end = line_end(input, pos);
            if (end - pos > limits_.max_trailer_size - text_.size()) {
                return Error{Errc::limit_exceeded, "http: trailer section too large"};
            }
            text_.append(input.substr(pos, end - pos));
            pos = end;
            if (text_.back() != '\n') {
                break;
            }
            const std::size_t size = text_.size();
            if (size - line_start_ < 2 || text_[size - 2] != '\r') {
                return parse_error("http: line not ended by CRLF");
            }
            if (size - line_start_ == 2) {
                DEGITX_TRY(parse_fields(text_, 0, trailers, false));
                text_.clear();
                return complete_message(pos);
            }
            line_start_ = size;
            if (++line_count_ > limits_.max_header_count) {
                return Error{Errc::limit_exceeded, "http: too many trailer fields"};
            }
            break;
        }
        default:
            DEGITX_UNREACHABLE();
        }
    }
}

Status ParserCore::parse_chunk_line() {
    std::string_view line(chunk_line_);
    if (line.size() < 2 || line[line.size() - 2] != '\r') {
        return parse_error("http: chunk size line not ended by CRLF");
    }
    line.remove_suffix(2);
    std::uint64_t size = 0;
    std::size_t digits = 0;
    while (digits < line.size() && is_hex_digit(line[digits])) {
        if (size > (std::numeric_limits<std::uint64_t>::max() >> 4U)) {
            return parse_error("http: chunk size too large");
        }
        size = (size << 4U) | static_cast<std::uint64_t>(hex_value(line[digits]));
        ++digits;
    }
    if (digits == 0) {
        return parse_error("http: chunk size missing");
    }
    DEGITX_TRY(check_chunk_extensions(line.substr(digits)));
    if (size > limits_.max_body_size - body_size_) {
        return Error{Errc::limit_exceeded, "http: body too large"};
    }
    body_size_ += size;
    chunk_line_.clear();
    if (size == 0) {
        state_ = State::trailers;
        text_.clear();
        line_start_ = 0;
        line_count_ = 0;
    } else {
        remaining_ = size;
        state_ = State::chunk_data;
    }
    return {};
}

ParseResult ParserCore::complete_message(std::size_t consumed) noexcept {
    if (upgrade_after_) {
        state_ = State::upgraded;
    } else {
        start_message();
    }
    return ParseResult{.status = ParseStatus::complete, .consumed = consumed};
}

void ParserCore::start_message() noexcept {
    state_ = State::head;
    text_.clear();
    line_start_ = 0;
    line_count_ = 0;
    skipped_ = 0;
    chunk_line_.clear();
    remaining_ = 0;
    body_size_ = 0;
    crlf_seen_ = 0;
    upgrade_after_ = false;
}

Result<bool> ParserCore::finish() {
    switch (state_) {
    case State::head:
        if (idle()) {
            state_ = State::closed;
            return false;
        }
        break;
    case State::close_body:
    case State::complete:
        state_ = State::closed;
        return true;
    case State::upgraded:
        state_ = State::closed;
        return false;
    case State::closed:
        return Error{Errc::invalid_state, "http: the connection was closed"};
    case State::failed:
        return Error{Errc::invalid_state, "http: the parser failed earlier"};
    default:
        break;
    }
    state_ = State::failed;
    return Error{Errc::protocol_error, "http: connection closed in the middle of a message"};
}

void ParserCore::reset() noexcept {
    start_message();
    error_status_ = 0;
    status_hint_ = 0;
    framing_ = Framing::none;
    keep_alive_ = false;
    head_request_ = false;
    connect_request_ = false;
    length_ = 0;
    request = {};
    response = {};
    trailers.clear();
}

void ParserCore::set_request_method(std::string_view method) noexcept {
    head_request_ = method == "HEAD";
    connect_request_ = method == "CONNECT";
}

bool ParserCore::idle() const noexcept {
    return state_ == State::head && text_.empty() && skipped_ == 0;
}

std::optional<std::uint64_t> ParserCore::content_length() const noexcept {
    if (framing_ == Framing::none || framing_ == Framing::length) {
        return length_;
    }
    return std::nullopt;
}

} // namespace degitx::http::detail
