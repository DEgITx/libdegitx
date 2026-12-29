#include <degitx/core/assert.hpp>
#include <degitx/core/parse.hpp>
#include <degitx/core/utf16.hpp>
#include <degitx/sys/environment.hpp>
#include <degitx/sys/error.hpp>
#include <degitx/sys/memory.hpp>
#include <degitx/sys/platform/thread_platform.hpp>
#include <degitx/sys/platform/windows.hpp>
#include <degitx/sys/process.hpp>
#include <degitx/sys/random.hpp>
#include <degitx/sys/thread.hpp>

#include <bcrypt.h>
#include <psapi.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace degitx::sys {

Error last_os_error() noexcept {
    return Error::from_win32(::GetLastError());
}

std::optional<std::string> get_env(std::string_view name) {
    if (name.empty() || name.find('=') != std::string_view::npos) {
        return std::nullopt;
    }
    Result<std::u16string> wide_name = detail::to_wide(name);
    if (!wide_name) {
        return std::nullopt;
    }
    std::u16string value(64, u'\0');
    for (;;) {
        ::SetLastError(ERROR_SUCCESS);
        const DWORD length =
            ::GetEnvironmentVariableW(detail::wide_ptr(*wide_name), detail::wide_ptr(value),
                                      static_cast<DWORD>(value.size()));
        if (length == 0) {
            if (::GetLastError() == ERROR_ENVVAR_NOT_FOUND) {
                return std::nullopt;
            }
            return std::string(); // set and empty
        }
        if (length < value.size()) {
            value.resize(length);
            return utf16_to_utf8_lossy(value);
        }
        value.resize(length); // the required size, including the terminator
    }
}

void secure_random(std::span<std::byte> out) {
    while (!out.empty()) {
        const std::size_t chunk = std::min<std::size_t>(out.size(), ULONG{0xFFFFFFFF});
        const NTSTATUS status =
            ::BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(out.data()),
                              static_cast<ULONG>(chunk), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
        DEGITX_CHECK_MSG(status >= 0, "BCryptGenRandom failed: NTSTATUS {:#x}",
                         static_cast<std::uint32_t>(status));
        out = out.subspan(chunk);
    }
}

std::uint64_t process_id() noexcept {
    return ::GetCurrentProcessId();
}

Result<std::string> executable_path() {
    std::u16string path(MAX_PATH, u'\0');
    for (;;) {
        const DWORD length =
            ::GetModuleFileNameW(nullptr, detail::wide_ptr(path), static_cast<DWORD>(path.size()));
        if (length == 0) {
            return last_os_error().with_context("GetModuleFileNameW");
        }
        if (length < path.size()) { // otherwise truncated
            path.resize(length);
            return utf16_to_utf8(path);
        }
        path.resize(path.size() * 2);
    }
}

Result<std::string> host_name() {
    DWORD size = 0; // with the terminator in the first call, without it in the second
    ::GetComputerNameExW(ComputerNameDnsHostname, nullptr, &size);
    std::u16string name(size, u'\0');
    if (::GetComputerNameExW(ComputerNameDnsHostname, detail::wide_ptr(name), &size) == 0) {
        return last_os_error().with_context("GetComputerNameExW");
    }
    name.resize(size);
    return utf16_to_utf8(name);
}

std::string os_description() {
    // The registry, because GetVersionEx answers with the version the manifest of the program
    // names. There is no other source for the edition either.
    const char* key = "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    std::string text = detail::registry_string(key, "ProductName");
    const std::string build = detail::registry_string(key, "CurrentBuildNumber");
    if (text.empty()) {
        text = "Windows";
    }
    // Windows 11 still calls itself 10 there; the builds from 22000 are 11.
    constexpr std::string_view kTen = "Windows 10";
    if (text.starts_with(kTen) && parse_int<int>(build).value_or(0) >= 22000) {
        text.replace(0, kTen.size(), "Windows 11");
    }
    if (const std::string release = detail::registry_string(key, "DisplayVersion");
        !release.empty()) {
        text += ' ' + release;
    }
    if (!build.empty()) {
        DWORD revision = 0;
        DWORD size = sizeof(revision);
        const bool known = ::RegGetValueA(HKEY_LOCAL_MACHINE, key, "UBR", RRF_RT_REG_DWORD, nullptr,
                                          &revision, &size) == ERROR_SUCCESS;
        text += known ? std::format(" (build {}.{})", build, revision)
                      : std::format(" (build {})", build);
    }
    return text;
}

MemoryInfo memory_info() noexcept {
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (::GlobalMemoryStatusEx(&status) == 0) {
        return {};
    }
    return {.total = status.ullTotalPhys, .available = status.ullAvailPhys};
}

ProcessMemory process_memory() noexcept {
    PROCESS_MEMORY_COUNTERS counters{};
    if (::K32GetProcessMemoryInfo(::GetCurrentProcess(), &counters, sizeof(counters)) == 0) {
        return {};
    }
    return {.resident = counters.WorkingSetSize, .peak_resident = counters.PeakWorkingSetSize};
}

void detail::set_os_thread_name(std::string_view name) noexcept {
    WideText wide;
    if (wide.assign(name)) {
        ::SetThreadDescription(::GetCurrentThread(), wide.c_str());
    }
}

Status set_current_thread_priority(ThreadPriority priority) {
    int value = THREAD_PRIORITY_NORMAL;
    switch (priority) {
    case ThreadPriority::low:
        value = THREAD_PRIORITY_BELOW_NORMAL;
        break;
    case ThreadPriority::normal:
        break;
    case ThreadPriority::high:
        value = THREAD_PRIORITY_ABOVE_NORMAL;
        break;
    case ThreadPriority::time_critical:
        value = THREAD_PRIORITY_TIME_CRITICAL;
        break;
    }
    if (::SetThreadPriority(::GetCurrentThread(), value) == 0) {
        return last_os_error().with_context("SetThreadPriority");
    }
    return {};
}

std::uint64_t current_thread_id() noexcept {
    return ::GetCurrentThreadId();
}

} // namespace degitx::sys
