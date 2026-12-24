#include <degitx/core/platform/virtual_memory.hpp>

#include <sys/mman.h>
#include <unistd.h>

namespace degitx::detail {
namespace {

#ifdef MAP_NORESERVE
// A reservation of a gigabyte must not count as a gigabyte of swap.
constexpr int kReserveFlags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
#else
constexpr int kReserveFlags = MAP_PRIVATE | MAP_ANONYMOUS;
#endif

} // namespace

std::size_t virtual_page_size() noexcept {
    static const std::size_t kSize = [] {
        const long size = ::sysconf(_SC_PAGESIZE);
        return size > 0 ? static_cast<std::size_t>(size) : std::size_t{4096};
    }();
    return kSize;
}

std::byte* virtual_reserve(std::size_t size) noexcept {
    void* const address = ::mmap(nullptr, size, PROT_NONE, kReserveFlags, -1, 0);
    return address == MAP_FAILED ? nullptr : static_cast<std::byte*>(address);
}

bool virtual_commit(std::byte* address, std::size_t size) noexcept {
    return ::mprotect(address, size, PROT_READ | PROT_WRITE) == 0;
}

void virtual_decommit(std::byte* address, std::size_t size) noexcept {
    // A new mapping in place of the old one drops the pages at once on every system; what
    // MADV_DONTNEED does differs between Linux and macOS.
    // If the system refuses, the pages stay as they are: memory not given back, nothing worse.
    [[maybe_unused]] const void* const mapped =
        ::mmap(address, size, PROT_NONE, kReserveFlags | MAP_FIXED, -1, 0);
}

void virtual_release(std::byte* address, std::size_t size) noexcept {
    ::munmap(address, size);
}

} // namespace degitx::detail
