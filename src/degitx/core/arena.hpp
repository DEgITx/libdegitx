#pragma once

// MonotonicArena: a bump allocator as a std::pmr::memory_resource, with markers to rewind to.
//
//     MonotonicArena arena;                        // grows from the default resource
//     {
//         ArenaScope scope(arena);                 // everything below is freed at scope exit
//         std::pmr::vector<std::pmr::string> parts(&arena);
//         ...
//     }
//
// Allocation is a pointer bump; deallocate() does nothing; memory comes back all at once by
// rewind(marker), reset() (keep the blocks for reuse) or release() (return them upstream).
// Compared with std::pmr::monotonic_buffer_resource it adds rewinding to a marker, so one
// arena serves many short-lived scopes (per request, per parsed document) without returning
// memory to the heap in between.
//
// Memory comes from an optional caller-provided first buffer, then from blocks of `block_size`
// bytes (doubling up to kMaxBlockSize, or larger for a large request) taken from `upstream`.
// With std::pmr::null_memory_resource() as upstream the arena has a fixed capacity and an
// exhausted arena throws std::bad_alloc like any memory_resource. Requests that cannot be
// represented (size + alignment overflow) are a checked failure.
//
// For arrays and objects without a container, on this arena and on VirtualArena:
//
//     std::span<Vertex> vertices = arena_array<Vertex>(arena, count);
//     Node* node = arena_create<Node>(arena, parent);
//
// Rules: objects allocated after a marker must be destroyed before rewinding to it (declare the
// ArenaScope before the containers that use the arena); the arena must outlive everything
// allocated from it. In AddressSanitizer builds memory that is not handed out is poisoned, so
// a use after rewind/reset is reported. Not thread-safe: one arena per thread or per task.

#include <degitx/core/assert.hpp>
#include <degitx/core/export.hpp>

#include <cstddef>
#include <limits>
#include <memory>
#include <memory_resource>
#include <span>
#include <type_traits>
#include <utility>

namespace degitx {

class MonotonicArena final : public std::pmr::memory_resource {
    struct Block;

public:
    static constexpr std::size_t kDefaultBlockSize = 4096;
    // Block growth stops here; larger requests still get a block of their own size.
    static constexpr std::size_t kMaxBlockSize = std::size_t{1} << 20;

    // A position in the arena, from marker(). Valid until the arena is rewound or reset to an
    // earlier position, or released.
    class Marker {
    public:
        Marker() noexcept = default; // the start of the arena

    private:
        friend class MonotonicArena;
        Marker(Block* block, std::byte* cursor, std::size_t used) noexcept
            : block_(block), cursor_(cursor), used_(used) {}

        Block* block_ = nullptr;
        std::byte* cursor_ = nullptr;
        std::size_t used_ = 0;
    };

    // Takes all memory from `upstream` in blocks starting at `block_size` bytes.
    DEGITX_API explicit MonotonicArena(
        std::size_t block_size = kDefaultBlockSize,
        std::pmr::memory_resource* upstream = std::pmr::get_default_resource());

    // Uses `buffer` (any alignment) first, then blocks from `upstream`. The buffer is not owned
    // and must outlive the arena.
    DEGITX_API explicit MonotonicArena(
        std::span<std::byte> buffer,
        std::pmr::memory_resource* upstream = std::pmr::get_default_resource());

    MonotonicArena(const MonotonicArena&) = delete;
    MonotonicArena& operator=(const MonotonicArena&) = delete;
    MonotonicArena(MonotonicArena&&) = delete;
    MonotonicArena& operator=(MonotonicArena&&) = delete;

    DEGITX_API ~MonotonicArena() override;

    [[nodiscard]] Marker marker() const noexcept { return {current_, cursor_, used_}; }

    // Frees everything allocated after `marker`; the blocks stay for reuse.
    DEGITX_API void rewind(const Marker& marker) noexcept;

    // Frees everything; the blocks stay for reuse.
    void reset() noexcept { rewind(Marker{}); }

    // Frees everything and returns all blocks to upstream (the caller's buffer is kept).
    DEGITX_API void release() noexcept;

    // Bytes handed out since the last reset, including alignment padding.
    [[nodiscard]] std::size_t used() const noexcept { return used_; }

    // Total bytes of the caller's buffer and all blocks held.
    [[nodiscard]] DEGITX_API std::size_t capacity() const noexcept;

    [[nodiscard]] std::pmr::memory_resource* upstream() const noexcept { return upstream_; }

private:
    DEGITX_API void* do_allocate(std::size_t bytes, std::size_t alignment) override;
    DEGITX_API void do_deallocate(void* pointer, std::size_t bytes, std::size_t alignment) override;
    [[nodiscard]] DEGITX_API bool
    do_is_equal(const std::pmr::memory_resource& other) const noexcept override;

    [[nodiscard]] DEGITX_API void* try_bump(std::size_t bytes, std::size_t alignment) noexcept;
    [[nodiscard]] DEGITX_API void* allocate_slow(std::size_t bytes, std::size_t alignment);
    [[nodiscard]] DEGITX_API Block* allocate_block(std::size_t bytes, std::size_t alignment);
    DEGITX_API void enter(Block* block) noexcept;

    struct Block {
        Block* next = nullptr;
        std::byte* begin = nullptr;
        std::byte* end = nullptr;
        std::size_t allocation_size = 0; // 0 for the caller's buffer
    };

    Block initial_;            // the caller's buffer; part of the chain when non-empty
    Block* first_ = nullptr;   // head of the block chain
    Block* current_ = nullptr; // block being filled; blocks after it are spare
    std::byte* cursor_ = nullptr;
    std::size_t used_ = 0;
    std::size_t first_block_size_;
    std::size_t next_block_size_;
    std::pmr::memory_resource* upstream_;
};

// Rewinds `arena` (a MonotonicArena or a VirtualArena) to the position at construction when the
// scope ends.
template <class Arena>
class [[nodiscard]] ArenaScope {
public:
    explicit ArenaScope(Arena& arena) noexcept : arena_(&arena), marker_(arena.marker()) {}

    ArenaScope(const ArenaScope&) = delete;
    ArenaScope& operator=(const ArenaScope&) = delete;
    ArenaScope(ArenaScope&&) = delete;
    ArenaScope& operator=(ArenaScope&&) = delete;

    ~ArenaScope() { arena_->rewind(marker_); }

    [[nodiscard]] Arena& arena() const noexcept { return *arena_; }

private:
    Arena* arena_;
    typename Arena::Marker marker_;
};

// Uninitialized room for `count` objects of T in `arena`: write each before reading it. The arena
// calls no destructors, so T must not need one. Fails like the allocate() of the arena.
template <class T, class Arena>
    requires std::is_trivially_destructible_v<T>
[[nodiscard]] std::span<T> arena_array_for_overwrite(Arena& arena, std::size_t count) {
    if (count == 0) {
        return {};
    }
    DEGITX_CHECK_MSG(count <= (std::numeric_limits<std::size_t>::max)() / sizeof(T),
                     "arena_array: {} elements overflow the size", count);
    return {static_cast<T*>(arena.allocate(count * sizeof(T), alignof(T))), count};
}

// The same, value-initialized: zeros for numbers and pointers, the default constructor for classes.
template <class T, class Arena>
    requires std::is_trivially_destructible_v<T>
[[nodiscard]] std::span<T> arena_array(Arena& arena, std::size_t count) {
    const std::span<T> array = arena_array_for_overwrite<T>(arena, count);
    std::uninitialized_value_construct_n(array.data(), array.size());
    return array;
}

// One object in `arena`. Never null; freed, not destroyed, with the rest of the arena.
template <class T, class Arena, class... Args>
    requires std::is_trivially_destructible_v<T>
[[nodiscard]] T* arena_create(Arena& arena, Args&&... args) {
    return std::construct_at(static_cast<T*>(arena.allocate(sizeof(T), alignof(T))),
                             std::forward<Args>(args)...);
}

} // namespace degitx
