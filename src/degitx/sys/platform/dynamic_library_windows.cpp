#include <degitx/sys/dynamic_library.hpp>
#include <degitx/sys/error.hpp>
#include <degitx/sys/platform/windows.hpp>

#include <format>
#include <string>
#include <string_view>
#include <utility>

namespace degitx::sys {

namespace {

struct LoadName {
    std::u16string name;
    DWORD flags = 0;
};

Result<LoadName> load_name(std::string_view name) {
    LoadName result;
    DEGITX_TRY_ASSIGN(result.name, detail::to_wide(name));
    if (name.find_first_of("/\\") == std::string_view::npos) {
        return result; // a bare name: the standard search order
    }
    // A path: dependencies next to it first. These flags need an absolute path.
    const DWORD size = ::GetFullPathNameW(detail::wide_ptr(result.name), 0, nullptr, nullptr);
    std::u16string full(size, u'\0');
    const DWORD length =
        ::GetFullPathNameW(detail::wide_ptr(result.name), size, detail::wide_ptr(full), nullptr);
    if (size == 0 || length == 0 || length >= size) {
        return last_os_error();
    }
    full.resize(length);
    result.name = std::move(full);
    result.flags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
    return result;
}

} // namespace

Result<DynamicLibrary> DynamicLibrary::open(std::string_view name) {
    Result<LoadName> load = load_name(name);
    if (!load) {
        return std::move(load).error().with_context("loading '{}'", name);
    }
    // No "missing DLL" message box, whatever the process error mode is.
    DWORD previous_mode = 0;
    ::SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &previous_mode);
    HMODULE module = ::LoadLibraryExW(detail::wide_ptr(load->name), nullptr, load->flags);
    const Error error = last_os_error();
    ::SetThreadErrorMode(previous_mode, nullptr);
    if (module == nullptr) {
        return error.with_context("loading '{}'", name);
    }
    return DynamicLibrary(static_cast<void*>(module));
}

Result<void*> DynamicLibrary::symbol(std::string_view name) const {
    const std::string c_name(name);
    FARPROC address = ::GetProcAddress(static_cast<HMODULE>(handle_), c_name.c_str());
    if (address == nullptr) {
        return Error{Errc::not_found, std::format("symbol '{}' not found", name)};
    }
    return reinterpret_cast<void*>(address); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
}

bool DynamicLibrary::contains(const void* address) const noexcept {
    HMODULE owner = nullptr;
    return handle_ != nullptr && address != nullptr &&
           ::GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                    GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                static_cast<LPCWSTR>(address), &owner) != 0 &&
           owner == static_cast<HMODULE>(handle_);
}

bool DynamicLibrary::is_loaded(std::string_view name) {
    const Result<LoadName> load = load_name(name);
    return load && ::GetModuleHandleW(detail::wide_ptr(load->name)) != nullptr;
}

void DynamicLibrary::close() noexcept {
    if (handle_ != nullptr) {
        ::FreeLibrary(static_cast<HMODULE>(std::exchange(handle_, nullptr)));
    }
}

} // namespace degitx::sys
