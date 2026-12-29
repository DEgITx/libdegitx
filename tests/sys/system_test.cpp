#include <degitx/core/platform.hpp>
#include <degitx/core/utf16.hpp>
#include <degitx/sys/environment.hpp>
#include <degitx/sys/file.hpp>
#include <degitx/sys/memory.hpp>
#include <degitx/sys/process.hpp>
#include <degitx/sys/random.hpp>
#include <degitx/sys/thread.hpp>

#include <gtest/gtest.h>
#include <support/temp_dir.hpp>

#if DEGITX_OS_WINDOWS
#include <windows.h>
#elif DEGITX_OS_APPLE
#include <pthread.h>
#else
#include <sys/resource.h>
#endif

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace degitx::sys {
namespace {

// Sets a variable for one test (tests run single-threaded, so setenv is safe here). The value is
// UTF-8; on Windows it is set as UTF-16 (narrow _putenv_s would use the ANSI code page).
void set_test_env(const char* name, const char* value) {
#if DEGITX_OS_WINDOWS
    const std::u16string wide_name = utf8_to_utf16(name).value();
    const std::u16string wide_value = utf8_to_utf16(value).value();
    ASSERT_EQ(_wputenv_s(reinterpret_cast<const wchar_t*>(wide_name.c_str()),
                         reinterpret_cast<const wchar_t*>(wide_value.c_str())),
              0);
#else
    ASSERT_EQ(setenv(name, value, 1), 0); // NOLINT(concurrency-mt-unsafe)
#endif
}

TEST(EnvironmentTest, GetEnv) {
    EXPECT_TRUE(get_env("PATH").has_value());
    EXPECT_FALSE(get_env("DEGITX_SURELY_NOT_SET_42").has_value());
    EXPECT_FALSE(get_env("").has_value());
    EXPECT_FALSE(get_env("A=B").has_value());
    EXPECT_FALSE(get_env(std::string_view("PATH\0X", 6)).has_value());

    set_test_env("DEGITX_TEST_VALUE", "\xD1\x82\xD0\xB5\xD1\x81\xD1\x82 value");
    EXPECT_EQ(get_env("DEGITX_TEST_VALUE"), "\xD1\x82\xD0\xB5\xD1\x81\xD1\x82 value");
    const std::string long_value(5000, 'x'); // beyond the first buffer on Windows
    set_test_env("DEGITX_TEST_VALUE", long_value.c_str());
    EXPECT_EQ(get_env("DEGITX_TEST_VALUE"), long_value);
}

TEST(SecureRandomTest, FillsBuffers) {
    std::array<std::byte, 32> a{};
    std::array<std::byte, 32> b{};
    secure_random(a);
    secure_random(b);
    EXPECT_NE(a, b);
    EXPECT_NE(secure_random_u64(), secure_random_u64());

    // Roughly uniform: about 1/256 of a large buffer is zero.
    std::vector<std::byte> big(1 << 20);
    secure_random(big);
    const auto zeros = std::count(big.begin(), big.end(), std::byte{0});
    EXPECT_GT(zeros, 3500);
    EXPECT_LT(zeros, 4700);
    secure_random({}); // an empty request is fine
}

TEST(ProcessTest, IdAndExecutable) {
    EXPECT_NE(process_id(), 0U);
    const Result<std::string> path = executable_path();
    ASSERT_TRUE(path) << path.error().message();
    const std::filesystem::path fs = test::fs_path(*path);
    EXPECT_TRUE(fs.is_absolute()) << *path;
    EXPECT_TRUE(std::filesystem::exists(fs)) << *path;
    EXPECT_TRUE(fs.stem() == std::filesystem::path("degitx_test_sys")) << *path;
}

TEST(ProcessTest, HostName) {
    const Result<std::string> name = host_name();
    ASSERT_TRUE(name) << name.error().message();
    EXPECT_FALSE(name->empty());
    EXPECT_EQ(name->find('\0'), std::string::npos);
}

TEST(ProcessTest, OsDescription) {
    const std::string os = os_description();
    std::cout << "os: " << os << '\n'; // for the test log
    EXPECT_EQ(os.find('\0'), std::string::npos);
#if DEGITX_OS_WINDOWS
    EXPECT_TRUE(os.starts_with("Windows ")) << os;
    EXPECT_NE(os.find("(build "), std::string::npos) << os;
#elif DEGITX_OS_ANDROID
    EXPECT_TRUE(os.starts_with("Android ")) << os;
#elif DEGITX_OS_LINUX
    EXPECT_NE(os.find("Linux "), std::string::npos) << os;
#endif
}

TEST(MemoryTest, MachineAndProcess) {
    const MemoryInfo machine = memory_info();
    EXPECT_GT(machine.total, std::uint64_t{64} << 20U);
    EXPECT_GT(machine.available, 0U);
    EXPECT_LE(machine.available, machine.total);

    const ProcessMemory before = process_memory();
    EXPECT_GT(before.resident, std::uint64_t{100} << 10U);
    EXPECT_LT(before.resident, machine.total);
    EXPECT_GE(before.peak_resident + (std::uint64_t{1} << 20U), before.resident); // read apart

    constexpr std::size_t kSize = std::size_t{64} << 20U;
    {
        const std::vector<std::byte> touched(kSize, std::byte{1});
        // Somebody has to be able to look, or Clang leaves the whole allocation out.
        static const void* volatile looked_at = nullptr;
        looked_at = touched.data();
        EXPECT_GT(process_memory().resident, before.resident + (kSize / 2));
        EXPECT_EQ(looked_at, touched.data()); // a variable only written to is a warning
    }
    EXPECT_GT(process_memory().peak_resident, before.resident + (kSize / 2));
}

#if DEGITX_OS_APPLE
std::string thread_name() {
    std::array<char, 64> name{};
    pthread_getname_np(pthread_self(), name.data(), name.size());
    return name.data();
}
#elif DEGITX_OS_POSIX
// pthread_getname_np needs Android API 26; the kernel shows the name in /proc.
std::string thread_name() {
    std::string name =
        read_file(std::format("/proc/self/task/{}/comm", current_thread_id())).value_or("");
    if (name.ends_with('\n')) {
        name.pop_back();
    }
    return name;
}
#endif

TEST(ThreadTest, IdsAndNames) {
    const std::uint64_t main_id = current_thread_id();
    EXPECT_NE(main_id, 0U);
    EXPECT_EQ(current_thread_id(), main_id);
    std::uint64_t other_id = 0;
    std::string short_name;
    std::string long_name;
    std::thread thread([&] {
        other_id = current_thread_id();
        set_current_thread_name("worker-1");
#if DEGITX_OS_POSIX
        short_name = thread_name();
#endif
        // 14 ASCII bytes, then a two-byte character that must not be split at 15.
        set_current_thread_name("abcdefghijklmn\xD0\x96xyz");
#if DEGITX_OS_POSIX
        long_name = thread_name();
#endif
    });
    thread.join();
    EXPECT_NE(other_id, 0U);
    EXPECT_NE(other_id, main_id);
#if DEGITX_OS_POSIX
    EXPECT_EQ(short_name, "worker-1");
#if DEGITX_OS_APPLE
    EXPECT_EQ(long_name, "abcdefghijklmn\xD0\x96xyz");
#else
    EXPECT_EQ(long_name, "abcdefghijklmn");
#endif
#endif
}

TEST(ThreadTest, RemembersItsName) {
    std::thread([] {
        EXPECT_EQ(current_thread_name(), "");
        set_current_thread_name("render");
        EXPECT_EQ(current_thread_name(), "render");
        set_current_thread_name(current_thread_name().substr(2)); // its own storage
        EXPECT_EQ(current_thread_name(), "nder");
        // 62 ASCII bytes, then a two-byte character that must not be split at 63.
        const std::string head(62, 'x');
        set_current_thread_name(head + "\xD0\x96");
        EXPECT_EQ(current_thread_name(), head);
        EXPECT_EQ(current_thread_name().data()[head.size()], '\0');
        set_current_thread_name(std::string_view("a\0b", 3));
        EXPECT_EQ(current_thread_name(), "a");
        set_current_thread_name("");
        EXPECT_EQ(current_thread_name(), "");
    }).join();
#if DEGITX_OS_WINDOWS
    std::thread([] {
        set_current_thread_name("\xD0\x96-1");
        PWSTR name = nullptr;
        ASSERT_GE(::GetThreadDescription(::GetCurrentThread(), &name), 0);
        EXPECT_EQ(std::wstring_view(name), L"\x0416-1");
        ::LocalFree(name);
    }).join();
#endif
}

TEST(ThreadTest, Priority) {
    // A thread of its own: what is lowered cannot always be raised again.
    std::thread([] {
        const Status low = set_current_thread_priority(ThreadPriority::low);
        EXPECT_TRUE(low) << low.error().message();
#if DEGITX_OS_WINDOWS
        EXPECT_EQ(::GetThreadPriority(::GetCurrentThread()), THREAD_PRIORITY_BELOW_NORMAL);
        for (const auto& [priority, expected] :
             {std::pair{ThreadPriority::high, THREAD_PRIORITY_ABOVE_NORMAL},
              std::pair{ThreadPriority::time_critical, THREAD_PRIORITY_TIME_CRITICAL},
              std::pair{ThreadPriority::normal, THREAD_PRIORITY_NORMAL}}) {
            EXPECT_TRUE(set_current_thread_priority(priority));
            EXPECT_EQ(::GetThreadPriority(::GetCurrentThread()), expected);
        }
#elif DEGITX_OS_LINUX || DEGITX_OS_ANDROID
        const auto id = static_cast<id_t>(current_thread_id());
        EXPECT_EQ(::getpriority(PRIO_PROCESS, id), 10);
        const Status high = set_current_thread_priority(ThreadPriority::high);
        if (high) {
            EXPECT_EQ(::getpriority(PRIO_PROCESS, id), -10);
        } else {
            EXPECT_EQ(high.error().code(), Errc::permission_denied) << high.error().message();
        }
#endif
    }).join();
#if DEGITX_OS_LINUX || DEGITX_OS_ANDROID
    EXPECT_EQ(::getpriority(PRIO_PROCESS, static_cast<id_t>(current_thread_id())), 0);
#endif
}

} // namespace
} // namespace degitx::sys
