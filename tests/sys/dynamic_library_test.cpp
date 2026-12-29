#include <degitx/core/platform.hpp>
#include <degitx/sys/dynamic_library.hpp>

#include <gtest/gtest.h>

#include <cstddef>
#include <string_view>
#include <utility>

namespace degitx::sys {
namespace {

// A library every system has, and a function in it.
#if DEGITX_OS_WINDOWS
constexpr std::string_view kLibrary = "kernel32.dll";
constexpr std::string_view kFunction = "lstrlenA";
using LengthFunction = int(__stdcall*)(const char*);
#elif DEGITX_OS_APPLE
constexpr std::string_view kLibrary = "/usr/lib/libSystem.B.dylib";
constexpr std::string_view kFunction = "strlen";
using LengthFunction = std::size_t (*)(const char*);
#elif DEGITX_OS_ANDROID
constexpr std::string_view kLibrary = "libc.so";
constexpr std::string_view kFunction = "strlen";
using LengthFunction = std::size_t (*)(const char*);
#else
constexpr std::string_view kLibrary = "libc.so.6";
constexpr std::string_view kFunction = "strlen";
using LengthFunction = std::size_t (*)(const char*);
#endif

TEST(DynamicLibraryTest, LoadsAndCallsAFunction) {
    Result<DynamicLibrary> library = DynamicLibrary::open(kLibrary);
    ASSERT_TRUE(library) << library.error().message();
    EXPECT_TRUE(library->is_open());
    EXPECT_NE(library->native_handle(), nullptr);

    Result<LengthFunction> length = library->function<LengthFunction>(kFunction);
    ASSERT_TRUE(length) << length.error().message();
    EXPECT_EQ((*length)("hello"), 5U);

    const Result<void*> missing = library->symbol("degitx_no_such_symbol");
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().code(), Errc::not_found);
    EXPECT_EQ(missing.error().message(), "symbol 'degitx_no_such_symbol' not found");

    DynamicLibrary moved = std::move(*library);
    EXPECT_TRUE(moved.is_open());
    EXPECT_FALSE(library->is_open()); // NOLINT(bugprone-use-after-move): moved-from state
}

TEST(DynamicLibraryTest, MissingLibraries) {
    const Result<DynamicLibrary> bare = DynamicLibrary::open("degitx_no_such_library_42");
    ASSERT_FALSE(bare);
    EXPECT_EQ(bare.error().code(), Errc::not_found) << bare.error().message();
    EXPECT_NE(bare.error().message().find("degitx_no_such_library_42"), std::string::npos);

    const Result<DynamicLibrary> path = DynamicLibrary::open("./no/such/dir/library.bin");
    ASSERT_FALSE(path);
    EXPECT_EQ(path.error().code(), Errc::not_found) << path.error().message();
    EXPECT_FALSE(DynamicLibrary().is_open());
}

int own_variable = 0; // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

TEST(DynamicLibraryTest, TellsItsAddresses) {
#if DEGITX_OS_APPLE
    // libSystem only passes on what other libraries have: strlen is not in it.
    constexpr std::string_view kOwner = "/usr/lib/libz.1.dylib";
    constexpr std::string_view kOwned = "zlibVersion";
#else
    constexpr std::string_view kOwner = kLibrary;
    constexpr std::string_view kOwned = kFunction;
#endif
    Result<DynamicLibrary> library = DynamicLibrary::open(kOwner);
    ASSERT_TRUE(library) << library.error().message();
    EXPECT_TRUE(library->contains(library->symbol(kOwned).value()));
    EXPECT_FALSE(library->contains(&own_variable));
    const int local = 0;
    EXPECT_FALSE(library->contains(&local));
    EXPECT_FALSE(library->contains(nullptr));
    EXPECT_FALSE(DynamicLibrary().contains(&own_variable));
}

TEST(DynamicLibraryTest, TellsWhatIsLoaded) {
    EXPECT_TRUE(DynamicLibrary::is_loaded(kLibrary));
    EXPECT_FALSE(DynamicLibrary::is_loaded("degitx_no_such_library_42"));
    EXPECT_FALSE(DynamicLibrary::is_loaded("./no/such/dir/library.bin"));
    EXPECT_FALSE(DynamicLibrary::is_loaded(std::string_view("a\0b", 3)));
#if DEGITX_OS_WINDOWS
    // One this process has no other use for.
    constexpr std::string_view kSpare = "msimg32.dll";
    ASSERT_FALSE(DynamicLibrary::is_loaded(kSpare));
    {
        const Result<DynamicLibrary> spare = DynamicLibrary::open(kSpare);
        ASSERT_TRUE(spare) << spare.error().message();
        EXPECT_TRUE(DynamicLibrary::is_loaded(kSpare));
    }
    EXPECT_FALSE(DynamicLibrary::is_loaded(kSpare));
#endif
}

} // namespace
} // namespace degitx::sys
