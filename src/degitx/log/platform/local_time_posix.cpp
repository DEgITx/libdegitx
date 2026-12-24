#include <degitx/core/compiler.hpp>
#include <degitx/log/platform/local_time.hpp>

#include <chrono>
#include <ctime>
#include <utility>

#if DEGITX_TSAN_ENABLED
#include <mutex>
#endif

namespace degitx::log::detail {

std::chrono::seconds system_utc_offset(UtcTime time) noexcept {
    const auto seconds = std::chrono::floor<std::chrono::seconds>(time).time_since_epoch().count();
    if (!std::in_range<std::time_t>(seconds)) {
        return {}; // 32-bit time_t
    }
    const auto unix_time = static_cast<std::time_t>(seconds);
#if DEGITX_TSAN_ENABLED
    // tzset locks inside of the C library, where TSan does not see it: it takes the memory that
    // glibc keeps the zone in for a data race. A lock that it does see tells it the order.
    static constinit std::mutex zone;
    const std::scoped_lock lock(zone);
#endif
    // localtime_r need not look at the settings again after its first call; tzset does.
    ::tzset();
    std::tm local{};
    if (::localtime_r(&unix_time, &local) == nullptr) {
        return {};
    }
    return std::chrono::seconds(local.tm_gmtoff);
}

} // namespace degitx::log::detail
