#pragma once

// The time zone of this computer, for the local times in log lines. Private to degitx::log.

#include <degitx/core/time.hpp>

#include <chrono>

namespace degitx::log::detail {

// How far local time is ahead of UTC at `time`, daylight saving included: a system call or two.
// Zero if the system cannot say. A change of the zone in the system's settings is noticed.
// `time` is in the years 1601 to 9999.
[[nodiscard]] std::chrono::seconds system_utc_offset(UtcTime time) noexcept;

} // namespace degitx::log::detail
