#pragma once

// The current thread.
//
// Thread-safety: all functions act on the calling thread only.

#include <degitx/core/export.hpp>
#include <degitx/core/result.hpp>

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace degitx::sys {

// Names the calling thread for debuggers, profilers, crash dumps and `top -H`. The first 63 bytes
// are kept, the OS itself has 15 of them on Linux and Android; both are cut at a UTF-8 boundary.
// Windows uses SetThreadDescription. Failures of the OS are ignored.
DEGITX_API void set_current_thread_name(std::string_view name);

// The name given by set_current_thread_name(); empty if there was none. Valid until the thread is
// renamed or ends. Asks nothing of the OS, so a crash handler may call it.
[[nodiscard]] DEGITX_API std::string_view current_thread_name() noexcept;

enum class ThreadPriority : std::uint8_t {
    low,           // work nobody waits for: indexing, sampling, housekeeping
    normal,        // what a thread starts with, unless it is created by one with another priority
    high,          // work somebody is waiting for
    time_critical, // short work with a deadline, such as filling an audio buffer
};

// Asks the scheduler to prefer the calling thread, or to spare it. A hint: how much it does depends
// on the OS and on the load.
//   Windows: SetThreadPriority, from BELOW_NORMAL to TIME_CRITICAL.
//   Linux, Android: the nice value of the thread (10, 0, -10, -19). Errc::permission_denied for
//   one below the current value, unless the process may raise priorities (CAP_SYS_NICE,
//   RLIMIT_NICE; apps on Android may): there is no way back from `low` without that.
//   Apple: the QoS class (utility, default, user-initiated, user-interactive).
[[nodiscard]] DEGITX_API Status set_current_thread_priority(ThreadPriority priority);

// The OS id of the calling thread, as debuggers and logs show it: gettid (Linux, Android),
// GetCurrentThreadId (Windows), pthread_threadid_np (Apple). Unique among running threads;
// ids of exited threads are reused. A system call on Linux and Android: to tell threads apart many
// times a second, compare std::this_thread::get_id().
[[nodiscard]] DEGITX_API std::uint64_t current_thread_id() noexcept;

// Restricts the calling thread to the given logical CPUs (numbers as in CpuInfo::cores).
// Errc::invalid_argument for an empty set or a CPU out of range; Windows: all CPUs must be in one
// processor group (64 CPUs). Apple: Errc::unsupported (the OS schedules by QoS class instead).
[[nodiscard]] DEGITX_API Status set_current_thread_affinity(std::span<const int> cpus);

// The logical CPU the calling thread is running on right now (it may move at any time), or
// nullopt where the OS does not tell (Apple).
[[nodiscard]] DEGITX_API std::optional<int> current_cpu() noexcept;

} // namespace degitx::sys
