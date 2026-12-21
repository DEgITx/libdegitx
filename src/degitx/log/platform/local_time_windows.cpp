// MinGW's headers offer the API of Windows 7 unless told otherwise; this must come before any
// header.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif

#include <degitx/log/platform/local_time.hpp>

#include <windows.h>

#include <chrono>
#include <cstdint>

namespace degitx::log::detail {

std::chrono::seconds system_utc_offset(UtcTime time) noexcept {
    const UtcDateTime date = to_date_time(time);
    SYSTEMTIME utc{};
    utc.wYear = static_cast<WORD>(date.year);
    utc.wMonth = date.month;
    utc.wDay = date.day;
    utc.wHour = date.hour;
    utc.wMinute = date.minute;
    utc.wSecond = date.second;
    SYSTEMTIME local{};
    // Null: the zone in the system's settings, with the daylight saving rules of that year.
    if (SystemTimeToTzSpecificLocalTimeEx(nullptr, &utc, &local) == 0) {
        return {};
    }
    // Seconds since 1970, in 64 bits: MSVC's std::chrono::minutes would overflow in the year 6053.
    const auto since_epoch = [](const SYSTEMTIME& at) {
        const std::int64_t days = degitx::detail::days_from_civil(at.wYear, at.wMonth, at.wDay);
        return std::chrono::seconds((((((days * 24) + at.wHour) * 60) + at.wMinute) * 60) +
                                    at.wSecond);
    };
    return since_epoch(local) - since_epoch(utc);
}

} // namespace degitx::log::detail
