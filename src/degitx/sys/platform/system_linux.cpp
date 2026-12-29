// Linux and Android.

#include <degitx/core/assert.hpp>
#include <degitx/core/platform.hpp>
#include <degitx/core/strings.hpp>
#include <degitx/core/utf8.hpp>
#include <degitx/sys/error.hpp>
#include <degitx/sys/file.hpp>
#include <degitx/sys/memory.hpp>
#include <degitx/sys/platform/posix.hpp>
#include <degitx/sys/platform/thread_platform.hpp>
#include <degitx/sys/process.hpp>
#include <degitx/sys/random.hpp>
#include <degitx/sys/thread.hpp>

#include <fcntl.h>
#include <pthread.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <unistd.h>
#if DEGITX_OS_ANDROID
#include <sys/system_properties.h>
#endif

#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <format>
#include <span>
#include <string>
#include <string_view>

namespace degitx::sys {
namespace {

// For kernels before 3.17, which lack getrandom.
void read_urandom(std::span<std::byte> out) {
    Result<File> file = File::open("/dev/urandom", OpenMode::read);
    DEGITX_CHECK_MSG(file.has_value(), "no source of randomness: {}",
                     file ? "" : file.error().message());
    while (!out.empty()) {
        Result<std::size_t> count = file->read(out);
        DEGITX_CHECK_MSG(count.has_value() && *count > 0, "reading /dev/urandom failed");
        out = out.subspan(*count);
    }
}

// The start of a small file of /proc, without allocating; empty if it cannot be read.
std::string_view read_proc(const char* path, std::span<char> buffer) noexcept {
    const int fd = detail::open_fd(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return {};
    }
    std::size_t size = 0;
    while (size < buffer.size()) {
        const ssize_t count = detail::retry_on_eintr(
            [&] { return ::read(fd, buffer.data() + size, buffer.size() - size); });
        if (count <= 0) {
            break;
        }
        size += static_cast<std::size_t>(count);
    }
    ::close(fd);
    return {buffer.data(), size};
}

// The number after `key` in "key   1234 kB", in bytes; 0 if there is none.
std::uint64_t kib_after(std::string_view text, std::string_view key) noexcept {
    const std::size_t at = text.find(key);
    if (at == std::string_view::npos) {
        return 0;
    }
    const std::string_view line = text.substr(at + key.size());
    const std::size_t digit = line.find_first_not_of(" \t");
    std::uint64_t value = 0;
    if (digit != std::string_view::npos) {
        std::from_chars(line.data() + digit, line.data() + line.size(), value);
    }
    return value * 1024;
}

} // namespace

void secure_random(std::span<std::byte> out) {
#ifdef SYS_getrandom
    while (!out.empty()) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): syscall is variadic
        const long count = ::syscall(SYS_getrandom, out.data(), out.size(), 0);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == ENOSYS || errno == EPERM) { // old kernel, or a seccomp filter
                read_urandom(out);
                return;
            }
            DEGITX_CHECK_MSG(false, "getrandom failed: {}", last_os_error().message());
        }
        out = out.subspan(static_cast<std::size_t>(count));
    }
#else
    read_urandom(out);
#endif
}

Result<std::string> executable_path() {
    std::string path(256, '\0');
    for (;;) {
        const ssize_t length = ::readlink("/proc/self/exe", path.data(), path.size());
        if (length < 0) {
            return last_os_error().with_context("reading /proc/self/exe");
        }
        if (static_cast<std::size_t>(length) < path.size()) { // otherwise possibly truncated
            path.resize(static_cast<std::size_t>(length));
            return path;
        }
        path.resize(path.size() * 2);
    }
}

std::string os_description() {
    std::string text;
#if DEGITX_OS_ANDROID
    std::array<char, PROP_VALUE_MAX> version{};
    ::__system_property_get("ro.build.version.release", version.data());
    text = std::format("Android {}", version.data());
#else
    Result<std::string> release = read_file("/etc/os-release", std::size_t{64} * 1024);
    if (!release) {
        release = read_file("/usr/lib/os-release", std::size_t{64} * 1024);
    }
    if (release) {
        // PRETTY_NAME="Debian GNU/Linux 12 (bookworm)"
        for (const std::string_view line : split(*release, '\n')) {
            constexpr std::string_view kKey = "PRETTY_NAME=";
            if (line.starts_with(kKey)) {
                std::string_view value = trim(line.substr(kKey.size()));
                if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
                    value = value.substr(1, value.size() - 2);
                }
                text = value;
            }
        }
    }
#endif
    utsname kernel{};
    if (::uname(&kernel) == 0) {
        text += std::format("{}{} {}", text.empty() ? "" : ", ",
                            static_cast<const char*>(kernel.sysname),
                            static_cast<const char*>(kernel.release));
    }
    return text.empty() ? "Linux" : text;
}

MemoryInfo memory_info() noexcept {
    std::array<char, 2048> buffer; // NOLINT(cppcoreguidelines-pro-type-member-init): read into
    const std::string_view text = read_proc("/proc/meminfo", buffer);
    MemoryInfo info{.total = kib_after(text, "MemTotal:"),
                    .available = kib_after(text, "MemAvailable:")};
    if (info.available == 0) {
        info.available = kib_after(text, "MemFree:"); // kernels before 3.14
    }
    return info;
}

ProcessMemory process_memory() noexcept {
    // Not ru_maxrss of getrusage for the peak: a process inherits it from the one that started it.
    std::array<char, 4096> buffer; // NOLINT(cppcoreguidelines-pro-type-member-init): read into
    const std::string_view text = read_proc("/proc/self/status", buffer);
    return {.resident = kib_after(text, "\nVmRSS:"), .peak_resident = kib_after(text, "\nVmHWM:")};
}

void detail::set_os_thread_name(std::string_view name) noexcept {
    // The kernel keeps 16 bytes including the terminator.
    std::array<char, 16> kept{};
    const std::string_view truncated = utf8_truncate(name, kept.size() - 1);
    truncated.copy(kept.data(), truncated.size());
    ::pthread_setname_np(::pthread_self(), kept.data());
}

Status set_current_thread_priority(ThreadPriority priority) {
    int nice = 0;
    switch (priority) {
    case ThreadPriority::low:
        nice = 10;
        break;
    case ThreadPriority::normal:
        break;
    case ThreadPriority::high:
        nice = -10;
        break;
    case ThreadPriority::time_critical:
        nice = -19;
        break;
    }
    // Linux has a nice value per thread, contrary to POSIX, and "process" here is a thread id.
    if (::setpriority(PRIO_PROCESS, static_cast<id_t>(current_thread_id()), nice) != 0) {
        return last_os_error().with_context("setpriority");
    }
    return {};
}

std::uint64_t current_thread_id() noexcept {
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    return static_cast<std::uint64_t>(::syscall(SYS_gettid));
}

} // namespace degitx::sys
