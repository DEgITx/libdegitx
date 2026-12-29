// macOS and iOS.

#include <degitx/sys/error.hpp>
#include <degitx/sys/memory.hpp>
#include <degitx/sys/platform/thread_platform.hpp>
#include <degitx/sys/process.hpp>
#include <degitx/sys/random.hpp>
#include <degitx/sys/thread.hpp>

#include <TargetConditionals.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <pthread.h>
#include <sys/param.h> // PATH_MAX
#include <sys/sysctl.h>

#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <span>
#include <string>
#include <string_view>

namespace degitx::sys {

void secure_random(std::span<std::byte> out) {
    // Never fails; it blocks only until the kernel pool is seeded at boot.
    ::arc4random_buf(out.data(), out.size());
}

Result<std::string> executable_path() {
    std::uint32_t size = 0;
    ::_NSGetExecutablePath(nullptr, &size); // asks for the size
    std::string path(size, '\0');
    if (::_NSGetExecutablePath(path.data(), &size) != 0) {
        return Error{Errc::internal, "_NSGetExecutablePath failed"};
    }
    std::string resolved(PATH_MAX, '\0');
    if (::realpath(path.c_str(), resolved.data()) == nullptr) {
        return last_os_error().with_context("resolving '{}'", path.c_str());
    }
    resolved.resize(std::string_view(resolved.c_str()).size());
    return resolved;
}

std::string os_description() {
#if TARGET_OS_IPHONE
    std::string text = "iOS";
#else
    std::string text = "macOS";
#endif
    std::array<char, 64> value{};
    std::size_t size = value.size() - 1;
    if (::sysctlbyname("kern.osproductversion", value.data(), &size, nullptr, 0) == 0) {
        text += std::format(" {}", value.data());
    }
    value.fill('\0');
    size = value.size() - 1;
    if (::sysctlbyname("kern.osversion", value.data(), &size, nullptr, 0) == 0) {
        text += std::format(" ({})", value.data());
    }
    return text;
}

MemoryInfo memory_info() noexcept {
    MemoryInfo info;
    std::size_t size = sizeof(info.total);
    if (::sysctlbyname("hw.memsize", &info.total, &size, nullptr, 0) != 0) {
        info.total = 0;
    }
    vm_statistics64_data_t pages{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    const mach_port_t host = ::mach_host_self();
    if (::host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&pages),
                            &count) == KERN_SUCCESS) {
        // Inactive pages are given to whoever asks, after writing out the changed ones.
        info.available =
            (std::uint64_t{pages.free_count} + pages.inactive_count) * std::uint64_t{vm_page_size};
    }
    ::mach_port_deallocate(mach_task_self(), host);
    return info;
}

ProcessMemory process_memory() noexcept {
    mach_task_basic_info_data_t info{};
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (::task_info(mach_task_self(), MACH_TASK_BASIC_INFO, reinterpret_cast<task_info_t>(&info),
                    &count) != KERN_SUCCESS) {
        return {};
    }
    return {.resident = info.resident_size, .peak_resident = info.resident_size_max};
}

void detail::set_os_thread_name(std::string_view name) noexcept {
    ::pthread_setname_np(name.data()); // NUL-terminated, see thread_platform.hpp
}

Status set_current_thread_priority(ThreadPriority priority) {
    qos_class_t qos = QOS_CLASS_DEFAULT;
    switch (priority) {
    case ThreadPriority::low:
        qos = QOS_CLASS_UTILITY;
        break;
    case ThreadPriority::normal:
        break;
    case ThreadPriority::high:
        qos = QOS_CLASS_USER_INITIATED;
        break;
    case ThreadPriority::time_critical:
        qos = QOS_CLASS_USER_INTERACTIVE;
        break;
    }
    if (const int error = ::pthread_set_qos_class_self_np(qos, 0); error != 0) {
        return Error::from_errno(error).with_context("pthread_set_qos_class_self_np");
    }
    return {};
}

std::uint64_t current_thread_id() noexcept {
    std::uint64_t id = 0;
    ::pthread_threadid_np(nullptr, &id);
    return id;
}

} // namespace degitx::sys
