#pragma once

// VirtualArena: a bump allocator over one range of address space, reserved up front and given
// memory page by page as it fills up.
//
//     VirtualArena frame(256 * 1024 * 1024);          // costs address space, not memory
//     ...
//     frame.reset();                                  // every frame
//     std::span<Vertex> vertices = arena_array<Vertex>(frame, count);
//
// Compared with MonotonicArena, whose blocks come from another resource:
//   - Once it has reached its highest use, it never asks the system for anything again, whatever
//     the sizes and their order. MonotonicArena may need one more block when they change.
//   - The memory is contiguous: owns() is a comparison, and offsets from base() can stand for
//     pointers.
//   - Its size is limited: allocate() throws std::bad_alloc beyond reserved() bytes, like any
//     memory_resource, and try_allocate() returns null.
// Take MonotonicArena for a parser or a request, VirtualArena for the arena of a frame, a thread or
// a subsystem that lives as long as the program. On 32-bit targets address space is scarce: reserve
// tens of megabytes, not gigabytes.
//
// Nothing moves: a pointer is valid until the arena is rewound, reset or destroyed. deallocate()
// gives memory back only if it is the last block, which is enough for a temporary buffer; the rest
// comes back with rewind() or reset(). Destructors are not called.
//
// Moving the arena object leaves the memory where it is, but containers refer to the object: move
// it before handing out pointers to it. In AddressSanitizer builds memory that is not handed out is
// poisoned. Not thread-safe: one arena per thread or per task.

#include <degitx/core/arena.hpp>
#include <degitx/core/assert.hpp>
#include <degitx/core/compiler.hpp>
#include <degitx/core/export.hpp>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory_resource>

namespace degitx {

class VirtualArena final : public std::pmr::memory_resource {
public:
    // Memory is taken from the system in steps of this size. Larger steps make fewer system calls,
    // smaller ones waste less.
    static constexpr std::size_t kDefaultCommitStep = std::size_t{64} * 1024;

    // A position in the arena, from marker().
    class Marker {
    public:
        Marker() noexcept = default; // the start of the arena

    private:
        friend class VirtualArena;
        explicit Marker(std::size_t used) noexcept : used_(used) {}

        std::size_t used_ = 0;
    };

    // Reserves nothing: every allocation fails. Defined in the .cpp, because an inline constructor
    // needs the vtable, which a shared library does not export (ADR 0020).
    DEGITX_API VirtualArena() noexcept;

    // Reserves at least `reserve_bytes` of address space. If the system refuses, reserved() is 0
    // and every allocation fails.
    DEGITX_API explicit VirtualArena(std::size_t reserve_bytes,
                                     std::size_t commit_step = kDefaultCommitStep) noexcept;

    DEGITX_API VirtualArena(VirtualArena&& other) noexcept;
    DEGITX_API VirtualArena& operator=(VirtualArena&& other) noexcept;
    VirtualArena(const VirtualArena&) = delete;
    VirtualArena& operator=(const VirtualArena&) = delete;

    DEGITX_API ~VirtualArena() override;

    // Uninitialized memory, or null if the arena is full or the system has no more. Distinct
    // non-null pointers for empty requests.
    [[nodiscard]] void* try_allocate(std::size_t bytes,
                                     std::size_t alignment = alignof(std::max_align_t)) noexcept {
        DEGITX_ASSERT(std::has_single_bit(alignment));
        bytes = (std::max)(bytes, std::size_t{1});
        const std::size_t padding = padding_for(alignment);
        const auto available = static_cast<std::size_t>(committed_end_ - top_);
        if (padding > available || bytes > available - padding) [[unlikely]] {
            if (!commit_for(padding, bytes)) {
                return nullptr;
            }
        }
        std::byte* const result = top_ + padding;
        top_ = result + bytes;
#if DEGITX_ASAN_ENABLED
        unpoison(result, bytes);
#endif
        return result;
    }

    // Hides memory_resource::allocate() to be inlined where the type of the arena is known.
    [[nodiscard]] void* allocate(std::size_t bytes,
                                 std::size_t alignment = alignof(std::max_align_t)) {
        void* const result = try_allocate(bytes, alignment);
        if (result == nullptr) [[unlikely]] {
            throw_exhausted(bytes, alignment);
        }
        return result;
    }

    // Gives the memory back if nothing was allocated after it.
    void deallocate(void* memory, std::size_t bytes,
                    std::size_t /*alignment*/ = alignof(std::max_align_t)) noexcept {
        auto* const begin = static_cast<std::byte*>(memory);
        if (begin + (std::max)(bytes, std::size_t{1}) == top_) {
            set_top(begin);
        }
    }

    [[nodiscard]] Marker marker() const noexcept { return Marker(used()); }

    // Frees everything allocated after `marker`. Does nothing if the arena is below it already,
    // because the last blocks were deallocated.
    void rewind(Marker marker) noexcept {
        if (marker.used_ < used()) {
            set_top(base_ + marker.used_);
        }
    }

    // Frees everything; the memory stays with the arena for the next round.
    void reset() noexcept { rewind(Marker{}); }

    // Returns the memory above used() to the system, for an arena after a peak that will not
    // repeat.
    DEGITX_API void trim() noexcept;

    // Bytes handed out since the last reset, including alignment padding.
    [[nodiscard]] std::size_t used() const noexcept {
        return static_cast<std::size_t>(top_ - base_);
    }
    // The largest used() so far: how much to reserve.
    [[nodiscard]] std::size_t peak() const noexcept { return (std::max)(peak_, used()); }
    // Bytes that have memory behind them.
    [[nodiscard]] std::size_t committed() const noexcept {
        return static_cast<std::size_t>(committed_end_ - base_);
    }
    [[nodiscard]] std::size_t reserved() const noexcept { return reserved_; }

    // The start of the range, null if nothing is reserved.
    [[nodiscard]] std::byte* base() const noexcept { return base_; }

    // Whether `pointer` is into memory that is handed out now.
    [[nodiscard]] bool owns(const void* pointer) const noexcept {
        // std::less gives an order to pointers into different objects.
        const std::less<> less;
        return !less(pointer, base_) && less(pointer, top_);
    }

private:
    void* do_allocate(std::size_t bytes, std::size_t alignment) override {
        return allocate(bytes, alignment);
    }
    void do_deallocate(void* memory, std::size_t bytes, std::size_t alignment) override {
        deallocate(memory, bytes, alignment);
    }
    [[nodiscard]] bool do_is_equal(const std::pmr::memory_resource& other) const noexcept override {
        return this == &other;
    }

    [[nodiscard]] std::size_t padding_for(std::size_t alignment) const noexcept {
        const auto address = reinterpret_cast<std::uintptr_t>(top_);
        return static_cast<std::size_t>((alignment - (address & (alignment - 1))) &
                                        (alignment - 1));
    }

    void set_top(std::byte* top) noexcept {
        peak_ = peak();
#if DEGITX_ASAN_ENABLED
        poison(top, static_cast<std::size_t>(top_ - top));
#endif
        top_ = top;
    }

    // Commits enough for `padding` + `bytes` more; false if that is impossible.
    [[nodiscard]] DEGITX_API DEGITX_NOINLINE bool commit_for(std::size_t padding,
                                                             std::size_t bytes) noexcept;
    [[noreturn]] DEGITX_API static void throw_exhausted(std::size_t bytes, std::size_t alignment);
    DEGITX_API static void poison(const std::byte* memory, std::size_t size) noexcept;
    DEGITX_API static void unpoison(const std::byte* memory, std::size_t size) noexcept;
    void take(VirtualArena& other) noexcept;
    void release() noexcept;

    std::byte* base_ = nullptr;
    std::byte* top_ = nullptr;
    std::byte* committed_end_ = nullptr;
    std::size_t reserved_ = 0;
    std::size_t peak_ = 0;
    std::size_t commit_step_ = 0;
};

} // namespace degitx
