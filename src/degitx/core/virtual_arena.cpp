#include <degitx/core/assert.hpp>
#include <degitx/core/detail/poison.hpp>
#include <degitx/core/memory.hpp>
#include <degitx/core/platform/virtual_memory.hpp>
#include <degitx/core/virtual_arena.hpp>

#include <algorithm>
#include <cstddef>
#include <limits>
#include <memory_resource>
#include <utility>

namespace degitx {
namespace {

// Larger reservations cannot succeed; the limit keeps the rounding from overflowing.
constexpr std::size_t kMaxReserve = (std::numeric_limits<std::size_t>::max)() / 2;

} // namespace

VirtualArena::VirtualArena() noexcept = default;

VirtualArena::VirtualArena(std::size_t reserve_bytes, std::size_t commit_step) noexcept {
    if (reserve_bytes == 0 || reserve_bytes > kMaxReserve) {
        return;
    }
    const std::size_t page = detail::virtual_page_size();
    const std::size_t size = align_up(reserve_bytes, page);
    base_ = detail::virtual_reserve(size);
    if (base_ == nullptr) {
        return;
    }
    top_ = base_;
    committed_end_ = base_;
    reserved_ = size;
    commit_step_ = align_up(std::clamp(commit_step, page, size), page);
}

VirtualArena::VirtualArena(VirtualArena&& other) noexcept {
    take(other);
}

VirtualArena& VirtualArena::operator=(VirtualArena&& other) noexcept {
    if (this != &other) {
        release();
        take(other);
    }
    return *this;
}

VirtualArena::~VirtualArena() {
    release();
}

void VirtualArena::take(VirtualArena& other) noexcept {
    base_ = std::exchange(other.base_, nullptr);
    top_ = std::exchange(other.top_, nullptr);
    committed_end_ = std::exchange(other.committed_end_, nullptr);
    reserved_ = std::exchange(other.reserved_, 0);
    peak_ = std::exchange(other.peak_, 0);
    commit_step_ = std::exchange(other.commit_step_, 0);
}

void VirtualArena::release() noexcept {
    if (base_ != nullptr) {
        // Whoever gets these addresses next must not find them poisoned.
        detail::unpoison(base_, committed());
        detail::virtual_release(base_, reserved_);
    }
}

bool VirtualArena::commit_for(std::size_t padding, std::size_t bytes) noexcept {
    const std::size_t left = reserved_ - used();
    if (padding > left || bytes > left - padding) {
        return false;
    }
    const std::size_t old_size = committed();
    const std::size_t missing = used() + padding + bytes - old_size;
    const std::size_t steps = (missing + commit_step_ - 1) / commit_step_;
    const std::size_t room = reserved_ - old_size;
    const std::size_t size = steps > room / commit_step_ ? room : steps * commit_step_;
    if (!detail::virtual_commit(committed_end_, size)) {
        return false;
    }
    detail::poison(committed_end_, size);
    committed_end_ += size;
    return true;
}

void VirtualArena::trim() noexcept {
    const std::size_t keep = align_up(used(), detail::virtual_page_size());
    const std::size_t size = committed() - keep;
    if (size != 0) {
        detail::unpoison(base_ + keep, size);
        detail::virtual_decommit(base_ + keep, size);
        committed_end_ = base_ + keep;
    }
}

void VirtualArena::throw_exhausted(std::size_t bytes, std::size_t alignment) {
    // The library does not throw; this resource is the standard way to fail an allocation.
    static_cast<void>(std::pmr::null_memory_resource()->allocate(bytes, alignment));
    DEGITX_UNREACHABLE();
}

void VirtualArena::poison(const std::byte* memory, std::size_t size) noexcept {
    detail::poison(memory, size);
}

void VirtualArena::unpoison(const std::byte* memory, std::size_t size) noexcept {
    detail::unpoison(memory, size);
}

} // namespace degitx
