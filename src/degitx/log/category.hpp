#pragma once

// Levels and categories: the filtering half of degitx::log.
//
//   DEGITX_LOG_CATEGORY(kLogNet, "net");                  // in a header or a .cpp
//   DEGITX_LOG_INFO(kLogNet, "connected to {}", peer);    // see logger.hpp
//
//   DEGITX_TRY(log::set_levels("info,net=debug,degitx=warn"));
//
// Every category has its own runtime level, an atomic read on each log statement: a statement
// below it costs one relaxed load and a branch, and its arguments are not evaluated. Levels come
// from one process-wide specification (set_levels): a default level plus overrides per category
// name, where an override for "a.b" also covers "a.b.c" (the longest matching name wins). A
// category declared with DEGITX_LOG_CATEGORY registers itself during static initialization and
// takes its level from the specification then, so it can be declared in any module, including
// a shared library loaded later.
//
// Thread-safety: everything here is thread-safe. Category levels are relaxed atomics: a level
// change is seen by other threads promptly but without ordering against their other memory.

#include <degitx/core/export.hpp>
#include <degitx/core/hash.hpp>
#include <degitx/core/result.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

// Numeric levels for the compile-time cut-off. Define DEGITX_LOG_MIN_LEVEL (for example to
// DEGITX_LOG_LEVEL_DEBUG in release builds) to remove less severe statements from the binary:
// they are still type-checked, but generate no code. It is read where a statement is expanded,
// so it may differ between translation units.
#define DEGITX_LOG_LEVEL_TRACE 0
#define DEGITX_LOG_LEVEL_DEBUG 1
#define DEGITX_LOG_LEVEL_INFO 2
#define DEGITX_LOG_LEVEL_WARN 3
#define DEGITX_LOG_LEVEL_ERROR 4
#define DEGITX_LOG_LEVEL_OFF 5

#ifndef DEGITX_LOG_MIN_LEVEL
#define DEGITX_LOG_MIN_LEVEL DEGITX_LOG_LEVEL_TRACE
#endif

namespace degitx::log {

enum class Level : std::uint8_t {
    trace = DEGITX_LOG_LEVEL_TRACE,
    debug = DEGITX_LOG_LEVEL_DEBUG,
    info = DEGITX_LOG_LEVEL_INFO,
    warn = DEGITX_LOG_LEVEL_WARN,
    error = DEGITX_LOG_LEVEL_ERROR,
    off = DEGITX_LOG_LEVEL_OFF, // as a threshold: nothing passes
};

// "trace", "debug", "info", "warn", "error", "off".
[[nodiscard]] DEGITX_API std::string_view to_string(Level level) noexcept;

// The names above, case-insensitive, plus "warning". Errc::invalid_argument otherwise.
[[nodiscard]] DEGITX_API Result<Level> parse_level(std::string_view text);

// The level of categories that no specification names, until set_levels() changes it.
inline constexpr Level kDefaultLevel = Level::info;

// A named log channel with its own threshold. Declare categories with DEGITX_LOG_CATEGORY,
// which also registers them; an unregistered Category works, but keeps kDefaultLevel unless
// set_level() is called on it directly. Categories are const handles: the level is an atomic
// inside, changed through const objects like any synchronization state.
//
// The name is ASCII letters, digits and "_-." (dots make a hierarchy for set_levels); it must
// outlive the category, which a string literal does.
class Category {
public:
    // Constant-evaluated in DEGITX_LOG_CATEGORY: an invalid name fails to compile.
    constexpr explicit Category(std::string_view name) noexcept
        : name_(name), name_hash_(static_cast<std::uint8_t>(hash_bytes(name, kNameHashSeed))) {
        if (!is_valid_name(name)) {
            invalid_category_name(); // not constexpr: a compile error in constant evaluation
        }
    }
    // A string literal (the usual case), measured without a strlen-style scan.
    template <std::size_t N>
    constexpr explicit Category(const char (&name)[N]) noexcept
        : Category(std::string_view(&name[0], N - 1)) {}

    Category(const Category&) = delete;
    Category& operator=(const Category&) = delete;
    Category(Category&&) = delete;
    Category& operator=(Category&&) = delete;
    ~Category() = default;

    [[nodiscard]] constexpr std::string_view name() const noexcept { return name_; }

    // A small hash of the name, computed at compile time: sinks choose the color of a category by
    // it. The same in every process, but not a stable format: a new version may change it.
    [[nodiscard]] constexpr std::uint8_t name_hash() const noexcept { return name_hash_; }

    [[nodiscard]] Level level() const noexcept { return level_.load(std::memory_order_relaxed); }

    // True if a record of `level` passes this category's threshold.
    [[nodiscard]] bool enabled(Level level) const noexcept {
        return level != Level::off && level >= level_.load(std::memory_order_relaxed);
    }

    // Overrides the level of this category only, until the next set_levels().
    void set_level(Level level) const noexcept { level_.store(level, std::memory_order_relaxed); }

    [[nodiscard]] static constexpr bool is_valid_name(std::string_view name) noexcept {
        return !name.empty() && std::ranges::all_of(name, [](char c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                   c == '_' || c == '-' || c == '.';
        });
    }

private:
    // Chosen so that the related categories of librats (its transport, its DHT, its BitTorrent)
    // differ in color among themselves (format.cpp); any other value works as well.
    static constexpr std::uint64_t kNameHashSeed = 2'405'662;

    DEGITX_API static void invalid_category_name() noexcept;

    std::string_view name_;
    std::uint8_t name_hash_;
    mutable std::atomic<Level> level_{kDefaultLevel};
};

// Replaces the level specification: comma-separated items, each either a level (the default
// for all categories) or "name=level" (that category and its dotted descendants). Whitespace
// around items is ignored, later items win, an omitted default is kDefaultLevel:
//   "warn"                     everything at warn
//   "info, net=debug"          net and net.* at debug, the rest at info
//   "net=trace,net.tls=info"   net.tls (and net.tls.*) at info, other net.* at trace
// Every registered category is updated, including those changed with Category::set_level.
// Errc::invalid_argument for a malformed item, naming it; the current levels are kept then.
[[nodiscard]] DEGITX_API Status set_levels(std::string_view specification);

struct CategoryInfo {
    std::string_view name;
    Level level = kDefaultLevel;
};

// The registered categories, sorted by name (duplicates appear once per declaration), for
// diagnostics and "--log-level help". Names stay valid while their modules are loaded.
[[nodiscard]] DEGITX_API std::vector<CategoryInfo> categories();

namespace detail {

// Registers a category for the lifetime of this object; created by DEGITX_LOG_CATEGORY.
class CategoryRegistration {
public:
    DEGITX_API explicit CategoryRegistration(const Category& category) noexcept;
    CategoryRegistration(const CategoryRegistration&) = delete;
    CategoryRegistration& operator=(const CategoryRegistration&) = delete;
    CategoryRegistration(CategoryRegistration&&) = delete;
    CategoryRegistration& operator=(CategoryRegistration&&) = delete;
    DEGITX_API ~CategoryRegistration();

private:
    friend class CategoryRegistry;

    const Category* category_;
    CategoryRegistration* next_ = nullptr;
};

} // namespace detail
} // namespace degitx::log

// Declares a registered category at namespace scope, in a header or a source file:
//   DEGITX_LOG_CATEGORY(kLogHttp, "http");
// The category itself is constant-initialized, so it may be used from any static initializer;
// it starts at kDefaultLevel and takes its configured level when its registration runs.
#define DEGITX_LOG_CATEGORY(variable, name)                                                        \
    inline constinit const ::degitx::log::Category variable{name};                                 \
    inline const ::degitx::log::detail::CategoryRegistration variable##Registration {              \
        variable                                                                                   \
    }
