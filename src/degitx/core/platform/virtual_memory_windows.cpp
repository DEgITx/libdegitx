#include <degitx/core/platform/virtual_memory.hpp>

#include <windows.h>

namespace degitx::detail {

std::size_t virtual_page_size() noexcept {
    static const std::size_t kSize = [] {
        SYSTEM_INFO info{};
        ::GetSystemInfo(&info);
        return static_cast<std::size_t>(info.dwPageSize);
    }();
    return kSize;
}

std::byte* virtual_reserve(std::size_t size) noexcept {
    return static_cast<std::byte*>(::VirtualAlloc(nullptr, size, MEM_RESERVE, PAGE_NOACCESS));
}

bool virtual_commit(std::byte* address, std::size_t size) noexcept {
    return ::VirtualAlloc(address, size, MEM_COMMIT, PAGE_READWRITE) != nullptr;
}

void virtual_decommit(std::byte* address, std::size_t size) noexcept {
    ::VirtualFree(address, size, MEM_DECOMMIT);
}

void virtual_release(std::byte* address, std::size_t /*size*/) noexcept {
    ::VirtualFree(address, 0, MEM_RELEASE);
}

} // namespace degitx::detail
