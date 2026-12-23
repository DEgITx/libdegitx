#pragma once

// SlotMap<T>: objects addressed by keys that notice when their object is gone.
//
// A key is a slot index plus the slot's generation, 8 bytes. Erasing an object bumps the
// generation of its slot, so the old key stops matching even after the slot is reused: get()
// returns null instead of someone else's object. That is the difference from a pointer or a bare
// index, which silently start to mean the new occupant. For tables of things that die while
// others still hold references to them: connections, timers, pending requests, GPU resources.
//
//   SlotMap<Connection> connections;
//   const auto key = connections.emplace(socket);      // hand the key out, not a pointer
//   ...
//   if (Connection* c = connections.get(key)) { ... }  // null once the connection was erased
//
// Insert, erase and lookup are O(1); objects are not moved on erase. Growth moves the objects
// to a bigger block (keys stay valid, pointers and references do not), with the strong
// exception guarantee. Iteration visits the live objects in slot order and skips the free
// slots. A key fits into a uint64 (to_bits / from_bits) for C APIs and user data fields.
//
// A pool of a fixed size is a map with a capacity that only try_emplace() adds to: it never grows
// the map, so nothing allocates after the constructor, pointers to the objects stay good until
// they are erased, and a full pool is a null key and not a failure:
//
//   SlotMap<Texture> textures(kMaxTextures);
//   const auto key = textures.try_emplace(image);
//   if (key.is_null()) { ... }                         // all kMaxTextures are in use
//
// Everything is in one allocation, from Alloc (PmrAllocator for a memory resource), which moves
// with the map. No implicit copies: clone() copies (ADR 0025).
//
// Each map type has its own key type (SlotMap<T>::Key is SlotKey<T> by default, or name a tag),
// so keys of different maps do not mix. A slot whose 32-bit generation would wrap is retired
// instead of reused, so a stale key can never match again. Using a stale key with operator[]
// is a checked failure; get() and contains() are the way to ask. Not thread-safe.

#include <degitx/core/assert.hpp>
#include <degitx/core/compiler.hpp>
#include <degitx/core/hash.hpp>
#include <degitx/core/scope_exit.hpp>

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>

namespace degitx {

template <class T, class Tag, class Alloc>
class SlotMap;

namespace detail {
template <class Map, bool Const>
class SlotMapIterator;
struct SlotMapTestAccess; // defined by the tests only
} // namespace detail

// The key of an object in a SlotMap. The default key is null and matches nothing.
template <class Tag>
class SlotKey {
public:
    constexpr SlotKey() noexcept = default;

    [[nodiscard]] constexpr std::uint32_t index() const noexcept { return index_; }
    [[nodiscard]] constexpr std::uint32_t generation() const noexcept { return generation_; }
    [[nodiscard]] constexpr bool is_null() const noexcept { return generation_ == 0; }

    // The key as one integer (generation in the high half) and back. from_bits() of a value
    // that no map produced gives a key that matches nothing or the live object in that slot: an
    // even generation, which is that of a free slot, gives the null key. Lookups rely on that.
    [[nodiscard]] constexpr std::uint64_t to_bits() const noexcept {
        return (std::uint64_t{generation_} << 32) | index_;
    }
    [[nodiscard]] static constexpr SlotKey from_bits(std::uint64_t bits) noexcept {
        const auto generation = static_cast<std::uint32_t>(bits >> 32);
        return (generation & 1U) != 0 ? SlotKey(static_cast<std::uint32_t>(bits), generation)
                                      : SlotKey();
    }

    [[nodiscard]] friend constexpr bool operator==(SlotKey, SlotKey) noexcept = default;
    [[nodiscard]] friend constexpr std::strong_ordering operator<=>(SlotKey a, SlotKey b) noexcept {
        return a.to_bits() <=> b.to_bits();
    }

private:
    template <class, class, class>
    friend class SlotMap;
    template <class, bool>
    friend class detail::SlotMapIterator;

    constexpr SlotKey(std::uint32_t index, std::uint32_t generation) noexcept
        : index_(index), generation_(generation) {}

    std::uint32_t index_ = 0;
    std::uint32_t generation_ = 0;
};

template <class Tag>
struct Hash<SlotKey<Tag>> {
    using is_avalanching = void;
    [[nodiscard]] constexpr std::size_t operator()(SlotKey<Tag> key) const noexcept {
        return static_cast<std::size_t>(hash_mix(key.to_bits()));
    }
};

namespace detail {

template <class Map, bool Const>
class SlotMapIterator {
    using MapPointer = std::conditional_t<Const, const Map*, Map*>;

public:
    using iterator_category = std::forward_iterator_tag;
    using value_type = typename Map::value_type;
    using difference_type = std::ptrdiff_t;
    using reference = std::conditional_t<Const, const value_type&, value_type&>;
    using pointer = std::conditional_t<Const, const value_type*, value_type*>;
    using Key = typename Map::Key;

    SlotMapIterator() noexcept = default;
    SlotMapIterator(MapPointer map, std::uint32_t index) noexcept : map_(map), index_(index) {
        skip_free();
    }
    template <bool OtherConst>
        requires(Const && !OtherConst)
    SlotMapIterator(const SlotMapIterator<Map, OtherConst>& other) noexcept
        : map_(other.map_), index_(other.index_) {}

    [[nodiscard]] reference operator*() const noexcept { return map_->values_[index_]; }
    [[nodiscard]] pointer operator->() const noexcept { return map_->values_ + index_; }
    // The key of the object this iterator points to.
    [[nodiscard]] Key key() const noexcept { return Key(index_, map_->generations_[index_]); }

    SlotMapIterator& operator++() noexcept {
        ++index_;
        skip_free();
        return *this;
    }
    SlotMapIterator operator++(int) noexcept {
        SlotMapIterator old = *this;
        ++*this;
        return old;
    }

    [[nodiscard]] friend bool operator==(const SlotMapIterator& a,
                                         const SlotMapIterator& b) noexcept {
        return a.index_ == b.index_;
    }

private:
    template <class, bool>
    friend class SlotMapIterator;
    template <class, class, class>
    friend class degitx::SlotMap;

    void skip_free() noexcept {
        while (index_ < map_->used_ && !Map::is_live(map_->generations_[index_])) {
            ++index_;
        }
    }

    MapPointer map_ = nullptr;
    std::uint32_t index_ = 0;
};

} // namespace detail

template <class T, class Tag = T, class Alloc = std::allocator<T>>
class SlotMap {
    using AllocTraits = std::allocator_traits<Alloc>;

    static_assert(std::is_object_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T>,
                  "SlotMap elements must be non-const, non-volatile object types");
    static_assert(std::is_nothrow_destructible_v<T>,
                  "SlotMap elements must not throw on destruction");
    static_assert(std::is_same_v<typename AllocTraits::value_type, T> &&
                      std::is_same_v<typename AllocTraits::pointer, T*>,
                  "the allocator must hand out T*");
    static_assert(AllocTraits::propagate_on_container_move_assignment::value ||
                      AllocTraits::is_always_equal::value,
                  "the allocator must move with the map (PmrAllocator instead of "
                  "std::pmr::polymorphic_allocator), or a move would copy the objects");

public:
    using Key = SlotKey<Tag>;
    using value_type = T;
    using allocator_type = Alloc;
    using size_type = std::size_t;
    using iterator = detail::SlotMapIterator<SlotMap, false>;
    using const_iterator = detail::SlotMapIterator<SlotMap, true>;

    // A map that grows gets at least this many slots.
    static constexpr size_type kMinCapacity = 8;

    SlotMap() noexcept(std::is_nothrow_default_constructible_v<Alloc>) : SlotMap(Alloc()) {}
    explicit SlotMap(const Alloc& allocator) noexcept : alloc_(allocator) {}
    // With room for `capacity` objects.
    explicit SlotMap(size_type capacity, const Alloc& allocator = Alloc()) : SlotMap(allocator) {
        reserve(capacity);
    }

    SlotMap(const SlotMap&) = delete; // clone() copies
    SlotMap& operator=(const SlotMap&) = delete;
    // By pointer, never object by object; the source is left empty and without a block.
    SlotMap(SlotMap&& other) noexcept
        : alloc_(other.alloc_),
          values_(std::exchange(other.values_, nullptr)),
          generations_(std::exchange(other.generations_, nullptr)),
          capacity_(std::exchange(other.capacity_, 0)),
          used_(std::exchange(other.used_, 0)),
          free_count_(std::exchange(other.free_count_, 0)),
          size_(std::exchange(other.size_, 0)) {}
    SlotMap& operator=(SlotMap&& other) noexcept {
        if (this != &other) {
            SlotMap(std::move(other)).swap(*this);
        }
        return *this;
    }

    ~SlotMap() {
        destroy_all();
        deallocate();
    }

    // A copy with the same capacity, from the allocator of this map or from `allocator`. Keys keep
    // their meaning: a key of this map finds the copy of its object in the copy.
    [[nodiscard]] SlotMap clone() const { return clone(alloc_); }
    [[nodiscard]] SlotMap clone(const Alloc& allocator) const {
        SlotMap copy(allocator);
        if (capacity_ != 0) {
            Block block(allocator, capacity_);
            construct_live(block.values,
                           [](T* to, T& from) { std::construct_at(to, std::as_const(from)); });
            copy.used_ = used_;
            copy.free_count_ = free_count_;
            copy.size_ = size_;
            copy.adopt(block, *this);
        }
        return copy;
    }

    [[nodiscard]] Alloc get_allocator() const noexcept { return alloc_; }

    // --- Capacity ---------------------------------------------------------------------------

    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] size_type size() const noexcept { return size_; }
    [[nodiscard]] size_type capacity() const noexcept { return capacity_; }
    [[nodiscard]] static constexpr size_type max_size() noexcept {
        // An object, its generation and its place on the free list, and room to align.
        constexpr std::size_t kSlot = sizeof(T) + (2 * sizeof(std::uint32_t));
        constexpr auto kBytes =
            static_cast<std::size_t>((std::numeric_limits<std::ptrdiff_t>::max)());
        return (std::min)(size_type{(std::numeric_limits<std::uint32_t>::max)()} - 1,
                          (kBytes - 2 * sizeof(Unit)) / kSlot);
    }

    // Makes room for `count` objects in total: exactly that much, if there is less. Until there are
    // more, no insertion allocates or moves an object.
    void reserve(size_type count) {
        if (count > capacity()) {
            DEGITX_CHECK_MSG(count <= max_size(), "SlotMap: {} objects exceed max_size()", count);
            reallocate(count);
        }
    }

    // --- Lookup -----------------------------------------------------------------------------

    [[nodiscard]] bool contains(Key key) const noexcept {
        // The generation of a key is that of a live slot or 0, which retired slots have too.
        return key.index_ < used_ && generations_[key.index_] == key.generation_ && !key.is_null();
    }

    // The object of `key`, or null if it was erased (or the key is null).
    [[nodiscard]] T* get(Key key) noexcept {
        return contains(key) ? values_ + key.index_ : nullptr;
    }
    [[nodiscard]] const T* get(Key key) const noexcept {
        return contains(key) ? values_ + key.index_ : nullptr;
    }

    // The object of `key`, which must be live (checked).
    [[nodiscard]] T& operator[](Key key) noexcept {
        DEGITX_CHECK_MSG(contains(key), "SlotMap: stale or null key");
        return values_[key.index_];
    }
    [[nodiscard]] const T& operator[](Key key) const noexcept {
        DEGITX_CHECK_MSG(contains(key), "SlotMap: stale or null key");
        return values_[key.index_];
    }

    // --- Modifiers --------------------------------------------------------------------------

    // Constructs an object and returns its key. Grows a full map. Strong exception guarantee.
    template <class... Args>
    Key emplace(Args&&... args) {
        if (is_full()) [[unlikely]] {
            return grow_and_emplace(std::forward<Args>(args)...);
        }
        return emplace_in_free_slot(std::forward<Args>(args)...);
    }

    // The same without growing: a null key if every slot is in use, and the arguments are not
    // touched. Never allocates and never moves an object.
    template <class... Args>
    [[nodiscard]] Key try_emplace(Args&&... args) {
        if (is_full()) {
            return Key();
        }
        return emplace_in_free_slot(std::forward<Args>(args)...);
    }

    Key insert(const T& value) { return emplace(value); }
    Key insert(T&& value) { return emplace(std::move(value)); }

    // Destroys the object of `key`; false if it was not live.
    bool erase(Key key) noexcept {
        if (!contains(key)) {
            return false;
        }
        release(key.index_);
        return true;
    }

    // Erases the object at `pos` and returns an iterator to the next one.
    iterator erase(const_iterator pos) noexcept {
        DEGITX_ASSERT(pos.map_ == this && pos.index_ < used_ && is_live(generations_[pos.index_]));
        release(pos.index_);
        return iterator(this, pos.index_ + 1);
    }

    // Moves the object out and erases it; nullopt if `key` is not live.
    [[nodiscard]] std::optional<T> take(Key key) {
        if (!contains(key)) {
            return std::nullopt;
        }
        std::optional<T> value(std::move(values_[key.index_]));
        release(key.index_);
        return value;
    }

    // Erases every object for which pred(object) is true; returns how many.
    template <class Predicate>
    size_type erase_if(Predicate pred) {
        size_type erased = 0;
        for (std::uint32_t i = 0; i < used_; ++i) {
            if (is_live(generations_[i]) && pred(std::as_const(values_[i]))) {
                release(i);
                ++erased;
            }
        }
        return erased;
    }

    // Destroys every object; every key handed out so far stops matching. Keeps the memory.
    void clear() noexcept {
        for (std::uint32_t i = 0; i < used_; ++i) {
            if (is_live(generations_[i])) {
                release(i);
            }
        }
    }

    void swap(SlotMap& other) noexcept {
        std::swap(alloc_, other.alloc_);
        std::swap(values_, other.values_);
        std::swap(generations_, other.generations_);
        std::swap(capacity_, other.capacity_);
        std::swap(used_, other.used_);
        std::swap(free_count_, other.free_count_);
        std::swap(size_, other.size_);
    }
    friend void swap(SlotMap& a, SlotMap& b) noexcept { a.swap(b); }

    // --- Iteration (slot order; erase(pos) is the only change allowed while iterating) -------

    [[nodiscard]] iterator begin() noexcept { return iterator(this, 0); }
    [[nodiscard]] const_iterator begin() const noexcept { return const_iterator(this, 0); }
    [[nodiscard]] iterator end() noexcept { return iterator(this, used_); }
    [[nodiscard]] const_iterator end() const noexcept { return const_iterator(this, used_); }

private:
    template <class, bool>
    friend class detail::SlotMapIterator;
    friend struct detail::SlotMapTestAccess;

    // Odd generations are live, even ones free; 0 is never live, so a null key matches nothing.
    [[nodiscard]] static constexpr bool is_live(std::uint32_t generation) noexcept {
        return (generation & 1U) != 0;
    }

    // What the allocator is asked for.
    static constexpr std::size_t kBlockAlignment = (std::max)(alignof(T), alignof(std::uint32_t));
    struct alignas(kBlockAlignment) Unit {
        std::byte bytes[kBlockAlignment];
    };
    using UnitAlloc = typename AllocTraits::template rebind_alloc<Unit>;
    using UnitTraits = std::allocator_traits<UnitAlloc>;

    // One allocation: the objects, then a generation for each slot, then the free slots, reused
    // last-freed first. There is room for all slots to be free, so erasing cannot fail.
    struct Block {
        Block(const Alloc& allocator, std::size_t slots)
            : alloc(allocator),
              memory(UnitTraits::allocate(alloc, unit_count(slots))),
              values(reinterpret_cast<T*>(memory)),
              generations(reinterpret_cast<std::uint32_t*>(reinterpret_cast<std::byte*>(memory) +
                                                           generations_offset(slots))),
              capacity(static_cast<std::uint32_t>(slots)) {}
        Block(const Block&) = delete;
        Block& operator=(const Block&) = delete;
        Block(Block&&) = delete;
        Block& operator=(Block&&) = delete;
        ~Block() {
            if (memory != nullptr) {
                UnitTraits::deallocate(alloc, memory, unit_count(capacity));
            }
        }

        DEGITX_NO_UNIQUE_ADDRESS UnitAlloc alloc;
        Unit* memory;
        T* values;
        std::uint32_t* generations;
        std::uint32_t capacity;
    };

    [[nodiscard]] static constexpr std::size_t generations_offset(std::size_t slots) noexcept {
        constexpr std::size_t kAlign = alignof(std::uint32_t);
        return (slots * sizeof(T) + kAlign - 1) / kAlign * kAlign;
    }
    [[nodiscard]] static constexpr std::size_t unit_count(std::size_t slots) noexcept {
        const std::size_t bytes = generations_offset(slots) + (2 * slots * sizeof(std::uint32_t));
        return (bytes + sizeof(Unit) - 1) / sizeof(Unit);
    }

    [[nodiscard]] std::uint32_t* free_slots() const noexcept { return generations_ + capacity_; }

    // Takes over a block that already holds the objects and gives the old one back. Generations and
    // free slots come from `from`, which may be this map.
    void adopt(Block& block, const SlotMap& from) noexcept {
        if (from.used_ != 0) {
            std::memcpy(block.generations, from.generations_, from.used_ * sizeof(std::uint32_t));
        }
        if (from.free_count_ != 0) {
            std::memcpy(block.generations + block.capacity, from.free_slots(),
                        from.free_count_ * sizeof(std::uint32_t));
        }
        deallocate();
        values_ = block.values;
        generations_ = block.generations;
        capacity_ = block.capacity;
        block.memory = nullptr;
    }

    void deallocate() noexcept {
        if (capacity_ != 0) {
            UnitAlloc alloc(alloc_);
            UnitTraits::deallocate(alloc, reinterpret_cast<Unit*>(values_), unit_count(capacity_));
        }
    }

    [[nodiscard]] bool is_full() const noexcept { return free_count_ == 0 && used_ == capacity_; }

    // Forced inline: with several callers MSVC leaves it out of line, and an object handed over by
    // value then goes through the stack, which costs more than all the rest.
    template <class... Args>
    DEGITX_FORCEINLINE Key emplace_in_free_slot(Args&&... args) {
        const bool reuse = free_count_ != 0;
        const std::uint32_t index = reuse ? free_slots()[free_count_ - 1] : used_;
        std::construct_at(values_ + index, std::forward<Args>(args)...); // may throw: goes first
        if (reuse) {
            --free_count_;
        } else {
            generations_[index] = 0;
            ++used_;
        }
        ++size_;
        return Key(index, ++generations_[index]); // odd: live
    }

    void release(std::uint32_t index) noexcept {
        std::destroy_at(values_ + index);
        --size_;
        // The last live generation is 0xffff'ffff: the next one would wrap to 0 and old keys
        // would match again, so the slot is retired (never put back on the free list).
        if (++generations_[index] != 0) {
            free_slots()[free_count_++] = index;
        }
    }

    void destroy_all() noexcept {
        if constexpr (!std::is_trivially_destructible_v<T>) {
            for (std::uint32_t i = 0; i < used_; ++i) {
                if (is_live(generations_[i])) {
                    std::destroy_at(values_ + i);
                }
            }
        }
    }

    // construct(target + i, object i) for every live object. If one throws, those constructed so
    // far are destroyed.
    template <class Construct>
    void construct_live(T* target, Construct construct) const {
        std::uint32_t done = 0;
        auto undo = ScopeExit{[&]() noexcept {
            for (std::uint32_t i = 0; i < done; ++i) {
                if (is_live(generations_[i])) {
                    std::destroy_at(target + i);
                }
            }
        }};
        for (; done < used_; ++done) {
            if (is_live(generations_[done])) {
                construct(target + done, values_[done]);
            }
        }
        undo.release();
    }

    // Moves the live objects to `target` and ends the life of the originals. Strong guarantee: if
    // a move may throw, the objects are copied (unless they cannot be) and destroyed afterwards.
    void relocate_live(T* target) {
        if constexpr (std::is_trivially_copyable_v<T>) {
            if (used_ != 0) { // free slots go along: cheaper than looking for them
                std::memcpy(static_cast<void*>(target), static_cast<const void*>(values_),
                            std::size_t{used_} * sizeof(T));
            }
        } else if constexpr (std::is_nothrow_move_constructible_v<T>) {
            for (std::uint32_t i = 0; i < used_; ++i) {
                if (is_live(generations_[i])) {
                    std::construct_at(target + i, std::move(values_[i]));
                    std::destroy_at(values_ + i);
                }
            }
        } else {
            construct_live(
                target, [](T* to, T& from) { std::construct_at(to, std::move_if_noexcept(from)); });
            destroy_all();
        }
    }

    void reallocate(size_type new_capacity) {
        Block block(alloc_, new_capacity);
        relocate_live(block.values);
        adopt(block, *this);
    }

    // Slow path of emplace on a full map: the new object is constructed first, because the
    // arguments may refer to objects that are about to move.
    template <class... Args>
    DEGITX_NOINLINE Key grow_and_emplace(Args&&... args) {
        DEGITX_CHECK_MSG(used_ < max_size(), "SlotMap: size overflow");
        Block block(alloc_, (std::min)((std::max)(kMinCapacity, size_type{used_} * 2), max_size()));
        T* const element = std::construct_at(block.values + used_, std::forward<Args>(args)...);
        auto destroy_element = ScopeExit{[element]() noexcept { std::destroy_at(element); }};
        relocate_live(block.values);
        destroy_element.release();
        adopt(block, *this);
        const std::uint32_t index = used_++;
        generations_[index] = 1;
        ++size_;
        return Key(index, 1);
    }

    DEGITX_NO_UNIQUE_ADDRESS Alloc alloc_;
    T* values_ = nullptr; // the block
    std::uint32_t* generations_ = nullptr;
    std::uint32_t capacity_ = 0;
    std::uint32_t used_ = 0; // slots that have a generation; the ones behind were never in use
    std::uint32_t free_count_ = 0;
    std::uint32_t size_ = 0; // used_ less the free slots and the retired ones
};

} // namespace degitx
