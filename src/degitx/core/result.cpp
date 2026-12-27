#include <degitx/core/result.hpp>

namespace degitx::detail {

void bad_result_access(const Error& error, std::source_location location) noexcept {
    assert_failed_fmt(AssertKind::check, "has_value()", location,
                      "Result::value() called on an error: {}", error.message());
}

void bad_error_access(std::source_location location) noexcept {
    assert_failed(AssertKind::check, "!has_value()", "Result::error() called on a value", location);
}

} // namespace degitx::detail
