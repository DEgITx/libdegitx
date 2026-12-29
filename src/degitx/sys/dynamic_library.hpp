#pragma once

// A shared library loaded at run time (plugins, optional system libraries).
//
//   DEGITX_TRY_ASSIGN(sys::DynamicLibrary lib, sys::DynamicLibrary::open("libsqlite3.so.0"));
//   DEGITX_TRY_ASSIGN(auto version, lib.function<const char* (*)()>("sqlite3_libversion"));
//
// `name` is passed to the loader as is (UTF-8):
//   - a bare name ("libfoo.so.1", "foo.dll") is looked up on the OS search path;
//   - a path loads that file; on Windows its own dependencies are then looked up next to it
//     first (LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR).
// No platform prefix or suffix is added and nothing is checked beforehand: the loader decides.
// Errors carry the loader's message (dlerror / the Windows error). On POSIX the category is
// Errc::not_found when the message says the file is missing and Errc::invalid_argument
// otherwise (dlopen reports no error code). Windows never shows a "missing DLL" dialog.
//
// Symbols are resolved when loading (RTLD_NOW) and kept local (RTLD_LOCAL). The library is
// unloaded when the object is destroyed: pointers obtained from it must not be used after that.
// Thread-safety: loading and lookups are thread-safe; the object itself is not synchronized.

#include <degitx/core/export.hpp>
#include <degitx/core/result.hpp>

#include <string_view>
#include <type_traits>
#include <utility>

namespace degitx::sys {

class DynamicLibrary {
public:
    [[nodiscard]] DEGITX_API static Result<DynamicLibrary> open(std::string_view name);

    DynamicLibrary() noexcept = default;
    DynamicLibrary(DynamicLibrary&& other) noexcept
        : handle_(std::exchange(other.handle_, nullptr)) {}
    DynamicLibrary& operator=(DynamicLibrary&& other) noexcept {
        if (this != &other) {
            close();
            handle_ = std::exchange(other.handle_, nullptr);
        }
        return *this;
    }
    DynamicLibrary(const DynamicLibrary&) = delete;
    DynamicLibrary& operator=(const DynamicLibrary&) = delete;
    ~DynamicLibrary() { close(); }

    [[nodiscard]] bool is_open() const noexcept { return handle_ != nullptr; }

    // The address of an exported symbol; Errc::not_found if it does not exist.
    [[nodiscard]] DEGITX_API Result<void*> symbol(std::string_view name) const;

    // An exported function as a function pointer type F, e.g. int (*)(int).
    template <class F>
        requires std::is_pointer_v<F> && std::is_function_v<std::remove_pointer_t<F>>
    [[nodiscard]] Result<F> function(std::string_view name) const {
        DEGITX_TRY_ASSIGN(void* address, symbol(name));
        // Object-to-function pointer conversion: conditionally supported, valid on every target.
        return reinterpret_cast<F>(address); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
    }

    // Whether `address` lies in this library: in its code, its variables or its string literals.
    // Finds what still points into a library before it is unloaded.
    // What a library only passes on from another one (all of Apple's libSystem) is not in it.
    [[nodiscard]] DEGITX_API bool contains(const void* address) const noexcept;

    // Whether the library `name` (as in open) is in the process now, whoever loaded it. Closing the
    // last DynamicLibrary does not always unload one: glibc keeps those with unique symbols or
    // pending thread_local destructors, and then their variables keep their values.
    [[nodiscard]] DEGITX_API static bool is_loaded(std::string_view name);

    // The OS handle (HMODULE / dlopen handle).
    [[nodiscard]] void* native_handle() const noexcept { return handle_; }

private:
    explicit DynamicLibrary(void* handle) noexcept : handle_(handle) {}
    DEGITX_API void close() noexcept;

    void* handle_ = nullptr;
};

} // namespace degitx::sys
