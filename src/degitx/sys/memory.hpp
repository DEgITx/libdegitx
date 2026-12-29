#pragma once

// How much physical memory there is, and how much of it this process holds.
//
//   const sys::ProcessMemory memory = sys::process_memory();
//   log("{} MiB, {} at most", memory.resident >> 20, memory.peak_resident >> 20);
//
// For monitoring and diagnostics: every call asks the OS (microseconds) and none allocates. A
// number the OS does not tell is 0.
//
// Sources: GlobalMemoryStatusEx and GetProcessMemoryInfo on Windows, /proc/meminfo and
// /proc/self/status on Linux and Android, sysctl and Mach on Apple. The limits of a container
// (cgroup) or of an iOS app are not looked at. Thread-safety: safe to call from any thread.

#include <degitx/core/export.hpp>

#include <cstdint>

namespace degitx::sys {

struct MemoryInfo {
    std::uint64_t total = 0; // bytes the OS manages, a little less than is installed
    // What programs can still take without swapping. Not the same as "free", which is near zero on
    // a healthy system: the OS keeps files in whatever nobody uses.
    std::uint64_t available = 0;
};

[[nodiscard]] DEGITX_API MemoryInfo memory_info() noexcept;

struct ProcessMemory {
    std::uint64_t resident = 0;      // bytes in physical memory now, shared libraries included
    std::uint64_t peak_resident = 0; // the most it has been since the process started
};

[[nodiscard]] DEGITX_API ProcessMemory process_memory() noexcept;

} // namespace degitx::sys
