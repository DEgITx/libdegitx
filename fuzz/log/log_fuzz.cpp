// Logging: any message becomes exactly one line of valid UTF-8 without control characters, and
// the level specification parser accepts or rejects any text without side effects on failure.

#include <degitx/core/assert.hpp>
#include <degitx/core/utf8.hpp>
#include <degitx/log/category.hpp>
#include <degitx/log/sink.hpp>

#include <fuzz_target.hpp>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace {

DEGITX_LOG_CATEGORY(kFuzzNet, "fuzz.net");

// True if `text` contains a C0 control, DEL, or a C1 control (U+0080..U+009F as C2 80..C2 9F).
bool has_controls(std::string_view text) {
    for (std::size_t i = 0; i < text.size(); ++i) {
        const auto byte = static_cast<unsigned char>(text[i]);
        if (byte < 0x20 || byte == 0x7F) {
            return true;
        }
        if (byte == 0xC2 && i + 1 < text.size() &&
            static_cast<unsigned char>(text[i + 1]) <= 0x9F) {
            return true;
        }
    }
    return false;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
    using namespace degitx::log;
    const std::string_view input(reinterpret_cast<const char*>(data), size);

    const Record record{
        .level = Level::warn,
        .category = &kFuzzNet,
        .time = degitx::UtcTime{},
        .thread_id = 1,
        .message = input,
        .file = input, // file names are escaped too
        .line = 7,
    };
    std::string line;
    append_line(line, record, {.source = true, .color = true});
    DEGITX_CHECK(degitx::utf8_is_valid(line));
    DEGITX_CHECK(!line.empty() && line.back() == '\n');
    DEGITX_CHECK(line.find('\n') == line.size() - 1);

    // With line breaks: every line after the first is indented, and the rest is escaped as above.
    std::string lines;
    append_line(lines, record, {.time = TimeFormat::none, .multiline = true});
    DEGITX_CHECK(degitx::utf8_is_valid(lines));
    DEGITX_CHECK(!lines.empty() && lines.back() == '\n');
    lines.pop_back();
    for (std::size_t at = lines.find('\n'); at != std::string::npos; at = lines.find('\n', at)) {
        DEGITX_CHECK(std::string_view(lines).substr(at + 1).starts_with("    "));
        lines.erase(at, 1);
    }
    DEGITX_CHECK(!has_controls(lines));

    std::string escaped;
    append_escaped(escaped, input);
    DEGITX_CHECK(degitx::utf8_is_valid(escaped));
    DEGITX_CHECK(!has_controls(escaped));
    // Text that needs no escaping is kept as it is.
    DEGITX_CHECK((escaped == input) == (degitx::utf8_is_valid(input) && !has_controls(input)));

    // A rejected specification changes nothing; an accepted one gives every category a level.
    const Level before = kFuzzNet.level();
    const degitx::Status status = set_levels(input);
    if (!status) {
        DEGITX_CHECK(status.error() == degitx::Errc::invalid_argument);
        DEGITX_CHECK(kFuzzNet.level() == before);
    }
    for (const CategoryInfo& info : categories()) {
        DEGITX_CHECK(info.level <= Level::off);
    }
    static_cast<void>(set_levels("info"));
    return 0;
}
