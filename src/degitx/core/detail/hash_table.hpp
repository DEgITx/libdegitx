#pragma once

// The open-addressing table behind HashMap and HashSet (ADR 0022). Not API.
//
// Layout: `capacity` slots in groups of 16, and one control byte per slot: kEmpty, kDeleted, or
// for a full slot the low 7 bits of its hash (h2). A lookup goes over whole groups: it compares
// the 16 control bytes of a group with h2 at once (SSE2, NEON on AArch64, or SWAR on two 64-bit
// words elsewhere) and touches a slot only where they match, so most misses never read a key. The
// group to start in comes from the remaining hash bits (h1); the probe sequence visits groups in
// triangular steps, which reach every group of a power-of-two table. A lookup ends at the first
// group that has an empty slot: no key was ever placed past such a group.
//
// Erase marks a slot kEmpty if its group already has an empty slot (then no probe sequence
// passed this group), otherwise kDeleted (a tombstone, reused by later inserts). Once a group
// has no empty slot it never gets one back until the table is rebuilt; that is what keeps the
// rule sound. The table is rebuilt when inserts have used up 7/8 of the slots, counting
// tombstones: at twice the capacity when more than 25/32 of the slots hold elements, otherwise at
// the same capacity, in place and without the allocator (ADR 0026). reserve(n) keeps n elements
// under 25/32, so no number of inserts and erases allocates after it. The 3/32 of the slots
// between the two limits are the least such a rebuild frees, which bounds its cost per insert.
//
// After the control bytes come 16 bytes of kSentinel, so iteration can scan by groups and stop
// at end() without a bounds check. An empty table owns no memory: its control bytes point at a
// static group whose first byte is the sentinel.

#include <degitx/core/assert.hpp>
#include <degitx/core/compiler.hpp>
#include <degitx/core/endian.hpp>
#include <degitx/core/hash.hpp>
#include <degitx/core/scope_exit.hpp>

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <tuple>
#include <type_traits>
#include <utility>

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#define DEGITX_DETAIL_HASH_TABLE_SSE2 1
#include <emmintrin.h>
#else
#define DEGITX_DETAIL_HASH_TABLE_SSE2 0
#endif
#if !DEGITX_DETAIL_HASH_TABLE_SSE2 && defined(__aarch64__) && defined(__ARM_NEON)
#define DEGITX_DETAIL_HASH_TABLE_NEON 1
#include <arm_neon.h>
#else
#define DEGITX_DETAIL_HASH_TABLE_NEON 0
#endif
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
// MSVC /GS puts a stack cookie on a function with a range-for over a BitMask next to a Group (a
// store, a load and a call to __security_check_cookie on every lookup), though nothing in it is
// an array. The lookups index nothing on the stack, so it is turned off for them. The range-for
// stays on purpose: written as a plain loop, MSVC's string lookups in a large table came out 30%
// slower (ADR 0022).
#define DEGITX_DETAIL_HASH_TABLE_NO_GS __declspec(safebuffers)
#else
#define DEGITX_DETAIL_HASH_TABLE_NO_GS
#endif

namespace degitx::detail::hash_table {

using Ctrl = std::int8_t;
inline constexpr Ctrl kEmpty = -128;  // 0x80
inline constexpr Ctrl kDeleted = -2;  // 0xfe
inline constexpr Ctrl kSentinel = -1; // 0xff
inline constexpr std::size_t kGroupWidth = 16;

// The control bytes of an empty table: the sentinel first (begin() == end()), then empty slots
// (a lookup stops at once). Never written.
alignas(kGroupWidth) inline constexpr Ctrl kEmptyGroup[kGroupWidth] = {
    kSentinel, kEmpty, kEmpty, kEmpty, kEmpty, kEmpty, kEmpty, kEmpty,
    kEmpty,    kEmpty, kEmpty, kEmpty, kEmpty, kEmpty, kEmpty, kEmpty,
};

// The slots of a group that match a condition: bit i << Shift is slot i (NEON gives one bit per
// 4-bit nibble, Shift 2; SSE2 and SWAR one bit per slot). Iterable over slot indices.
template <class Word, int Shift>
class BasicBitMask {
public:
    constexpr explicit BasicBitMask(Word bits) noexcept : bits_(bits) {}

    [[nodiscard]] constexpr explicit operator bool() const noexcept { return bits_ != 0; }
    // Requires a non-empty mask.
    [[nodiscard]] std::size_t lowest() const noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
        // MSVC's std::countr_zero checks the CPU on every call (tzcnt or bsf); the mask is never
        // zero here, where bsf is exact. `index` is left uninitialized: an initializer becomes a
        // store to the stack in every probe.
        static_assert(sizeof(Word) == 4 && Shift == 0);
        unsigned long index;
        _BitScanForward(&index, bits_);
        return index;
#else
        return static_cast<std::size_t>(std::countr_zero(bits_)) >> Shift;
#endif
    }

    [[nodiscard]] std::size_t operator*() const noexcept { return lowest(); }
    constexpr BasicBitMask& operator++() noexcept {
        bits_ &= bits_ - 1;
        return *this;
    }
    [[nodiscard]] constexpr BasicBitMask begin() const noexcept { return *this; }
    [[nodiscard]] static constexpr BasicBitMask end() noexcept { return BasicBitMask(0); }
    [[nodiscard]] friend constexpr bool operator==(BasicBitMask, BasicBitMask) noexcept = default;

private:
    Word bits_;
};

#if DEGITX_DETAIL_HASH_TABLE_NEON
using BitMask = BasicBitMask<std::uint64_t, 2>;
#else
using BitMask = BasicBitMask<std::uint32_t, 0>;
#endif

#if DEGITX_DETAIL_HASH_TABLE_SSE2

class Group {
public:
    explicit Group(const Ctrl* ctrl) noexcept
        : ctrl_(_mm_loadu_si128(reinterpret_cast<const __m128i*>(ctrl))) {}

    // Full slots whose h2 equals `h2`.
    [[nodiscard]] BitMask match(Ctrl h2) const noexcept {
        return mask(_mm_cmpeq_epi8(_mm_set1_epi8(static_cast<char>(h2)), ctrl_));
    }
    [[nodiscard]] BitMask match_empty() const noexcept {
        return mask(_mm_cmpeq_epi8(_mm_set1_epi8(static_cast<char>(kEmpty)), ctrl_));
    }
    [[nodiscard]] BitMask match_empty_or_deleted() const noexcept {
        // Signed: kEmpty and kDeleted are below kSentinel, full slots (0..127) are above it.
        return mask(_mm_cmpgt_epi8(_mm_set1_epi8(static_cast<char>(kSentinel)), ctrl_));
    }
    // Where iteration stops: a full slot or the sentinel.
    [[nodiscard]] BitMask match_full_or_sentinel() const noexcept {
        return BitMask(~static_cast<std::uint32_t>(_mm_movemask_epi8(
                           _mm_cmpgt_epi8(_mm_set1_epi8(static_cast<char>(kSentinel)), ctrl_))) &
                       0xffffU);
    }

private:
    [[nodiscard]] static BitMask mask(__m128i bytes) noexcept {
        return BitMask(static_cast<std::uint32_t>(_mm_movemask_epi8(bytes)));
    }

    __m128i ctrl_;
};

#elif DEGITX_DETAIL_HASH_TABLE_NEON

// NEON has no movemask: a compare gives 0x00/0xff per byte, and a shift-right-narrow of the
// 16-bit lanes by 4 packs it into 4 bits per byte in one 64-bit word. Only the top bit of each
// nibble is kept, so clearing the lowest set bit steps to the next slot.
class Group {
public:
    explicit Group(const Ctrl* ctrl) noexcept : ctrl_(vld1q_s8(ctrl)) {}

    [[nodiscard]] BitMask match(Ctrl h2) const noexcept {
        return mask(vceqq_s8(vdupq_n_s8(h2), ctrl_));
    }
    [[nodiscard]] BitMask match_empty() const noexcept {
        return mask(vceqq_s8(vdupq_n_s8(kEmpty), ctrl_));
    }
    [[nodiscard]] BitMask match_empty_or_deleted() const noexcept {
        return mask(vcltq_s8(ctrl_, vdupq_n_s8(kSentinel)));
    }
    [[nodiscard]] BitMask match_full_or_sentinel() const noexcept {
        return mask(vcgeq_s8(ctrl_, vdupq_n_s8(kSentinel)));
    }

private:
    [[nodiscard]] static BitMask mask(uint8x16_t bytes) noexcept {
        const uint8x8_t nibbles = vshrn_n_u16(vreinterpretq_u16_u8(bytes), 4);
        return BitMask(vget_lane_u64(vreinterpret_u64_u8(nibbles), 0) & 0x8888888888888888ULL);
    }

    int8x16_t ctrl_;
};

#else

// SWAR: the 16 control bytes as two little-endian words; a condition yields the high bit of each
// matching byte, which pack() gathers into one bit per slot.
class Group {
public:
    explicit Group(const Ctrl* ctrl) noexcept
        : low_(read_le<std::uint64_t>(ctrl)), high_(read_le<std::uint64_t>(ctrl + 8)) {}

    // May report a full slot whose h2 differs (a borrow out of a matching byte), never an empty
    // or deleted one: the caller compares keys anyway.
    [[nodiscard]] BitMask match(Ctrl h2) const noexcept {
        const std::uint64_t pattern = kLsbs * std::uint64_t{static_cast<std::uint8_t>(h2)};
        return combine(zero_bytes(low_ ^ pattern), zero_bytes(high_ ^ pattern));
    }
    [[nodiscard]] BitMask match_empty() const noexcept {
        // 0x80 is the only control byte with bit 7 set and bit 1 clear.
        return combine(low_ & ~(low_ << 6) & kMsbs, high_ & ~(high_ << 6) & kMsbs);
    }
    [[nodiscard]] BitMask match_empty_or_deleted() const noexcept {
        // 0x80 and 0xfe have bit 7 set and bit 0 clear; 0xff (sentinel) and full bytes do not.
        return combine(low_ & ~(low_ << 7) & kMsbs, high_ & ~(high_ << 7) & kMsbs);
    }
    [[nodiscard]] BitMask match_full_or_sentinel() const noexcept {
        return combine(~(low_ & ~(low_ << 7)) & kMsbs, ~(high_ & ~(high_ << 7)) & kMsbs);
    }

private:
    static constexpr std::uint64_t kLsbs = 0x0101010101010101ULL;
    static constexpr std::uint64_t kMsbs = 0x8080808080808080ULL;

    [[nodiscard]] static constexpr std::uint64_t zero_bytes(std::uint64_t x) noexcept {
        return (x - kLsbs) & ~x & kMsbs;
    }
    // Bit 8i+7 of `bits` -> bit i: the multiply lands every byte's flag in the top byte.
    [[nodiscard]] static constexpr std::uint32_t pack(std::uint64_t bits) noexcept {
        return static_cast<std::uint32_t>(((bits >> 7) * 0x0102040810204080ULL) >> 56);
    }
    [[nodiscard]] static constexpr BitMask combine(std::uint64_t low, std::uint64_t high) noexcept {
        return BitMask(pack(low) | (pack(high) << 8));
    }

    std::uint64_t low_;
    std::uint64_t high_;
};

#endif

// --- Element policies -------------------------------------------------------------------------

// Moves an element into new storage during a rebuild: by move if that cannot throw (or the
// element cannot be copied), else by copy, so a throwing copy leaves the old table intact.
template <class K>
struct SetPolicy {
    using key_type = K;
    using value_type = K;

    static constexpr bool kNothrowTransfer = std::is_nothrow_move_constructible_v<K>;

    // Called on stored elements only.
    // NOLINTNEXTLINE(bugprone-return-const-ref-from-parameter)
    [[nodiscard]] static const K& key(const K& value) noexcept { return value; }

    static void transfer(K* target, K* source) {
        if constexpr (kNothrowTransfer || !std::is_copy_constructible_v<K>) {
            std::construct_at(target, std::move(*source));
        } else {
            std::construct_at(target, std::as_const(*source));
        }
    }
};

template <class K, class V>
struct MapPolicy {
    using key_type = K;
    using mapped_type = V;
    using value_type = std::pair<const K, V>;

    static constexpr bool kNothrowTransfer =
        std::is_nothrow_move_constructible_v<K> && std::is_nothrow_move_constructible_v<V>;

    [[nodiscard]] static const K& key(const value_type& value) noexcept { return value.first; }

    static void transfer(value_type* target, value_type* source) {
        if constexpr (kNothrowTransfer || !std::is_copy_constructible_v<value_type>) {
            // The source is destroyed right after this, as with a std node handle's key(): moving
            // from the const key is what keeps a rebuild from copying every std::string key.
            std::construct_at(target, std::piecewise_construct,
                              // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
                              std::forward_as_tuple(std::move(const_cast<K&>(source->first))),
                              std::forward_as_tuple(std::move(source->second)));
        } else {
            std::construct_at(target, std::as_const(*source));
        }
    }
};

// --- Iterator ---------------------------------------------------------------------------------

template <class Value, class Reference>
class Iterator {
public:
    using iterator_category = std::forward_iterator_tag;
    using value_type = std::remove_const_t<Value>;
    using difference_type = std::ptrdiff_t;
    using reference = Reference;
    using pointer = std::remove_reference_t<Reference>*;

    Iterator() noexcept = default;
    Iterator(const Ctrl* ctrl, Value* slot) noexcept : ctrl_(ctrl), slot_(slot) { skip_free(); }

    // iterator -> const_iterator
    template <class OtherValue, class OtherReference>
        requires(!std::is_same_v<OtherValue, Value> && std::is_convertible_v<OtherValue*, Value*>)
    Iterator(const Iterator<OtherValue, OtherReference>& other) noexcept
        : ctrl_(other.ctrl_), slot_(other.slot_) {}

    [[nodiscard]] reference operator*() const noexcept { return *slot_; }
    [[nodiscard]] pointer operator->() const noexcept { return slot_; }

    Iterator& operator++() noexcept {
        ++ctrl_;
        ++slot_;
        skip_free();
        return *this;
    }
    Iterator operator++(int) noexcept {
        Iterator old = *this;
        ++*this;
        return old;
    }

    [[nodiscard]] friend bool operator==(const Iterator& a, const Iterator& b) noexcept {
        return a.ctrl_ == b.ctrl_;
    }

private:
    template <class, class>
    friend class Iterator;
    template <class, class, class, class>
    friend class Table;

    struct NoSkip {};
    // An iterator to a full slot (a lookup or insert result) or to end(): nothing to skip.
    Iterator(const Ctrl* ctrl, Value* slot, NoSkip /*tag*/) noexcept : ctrl_(ctrl), slot_(slot) {}

    // Skips empty and deleted slots, a group at a time; the sentinel group after the last
    // control byte stops the scan.
    void skip_free() noexcept {
        while (*ctrl_ < kSentinel) {
            const BitMask stops = Group(ctrl_).match_full_or_sentinel();
            const std::size_t shift = stops ? stops.lowest() : kGroupWidth;
            ctrl_ += shift;
            slot_ += shift;
        }
    }

    const Ctrl* ctrl_ = nullptr;
    Value* slot_ = nullptr;
};

// --- Table ------------------------------------------------------------------------------------

template <class Policy, class Hasher, class KeyEqual, class Alloc>
class Table {
    using AllocTraits = std::allocator_traits<Alloc>;

public:
    using key_type = typename Policy::key_type;
    using value_type = typename Policy::value_type;
    using size_type = std::size_t;

    static_assert(std::is_nothrow_destructible_v<value_type>,
                  "hash table elements must not throw on destruction");
    static_assert(std::is_same_v<typename AllocTraits::value_type, value_type> &&
                      std::is_same_v<typename AllocTraits::pointer, value_type*>,
                  "the allocator must hand out value_type* (std::pair<const K, V>* for a map)");
    static_assert(AllocTraits::propagate_on_container_move_assignment::value ||
                      AllocTraits::is_always_equal::value,
                  "the allocator must move with the table (PmrAllocator instead of "
                  "std::pmr::polymorphic_allocator), or a move would copy the elements");

    // Lookups by any type the hasher and the equality accept, without converting to key_type.
    static constexpr bool kTransparent = requires {
        typename Hasher::is_transparent;
        typename KeyEqual::is_transparent;
    };
    // The hasher spreads its output over all bits (degitx::Hash, rapidhash): used as is.
    // Otherwise (std::hash is the identity for integers in libstdc++) it is mixed first.
    static constexpr bool kAvalanching = requires { typename Hasher::is_avalanching; };
    // A rebuild in place cannot be undone halfway, so nothing in it may throw. Otherwise a rebuild
    // at the same capacity goes through a new block.
    static constexpr bool kRebuildsInPlace =
        Policy::kNothrowTransfer &&
        noexcept(std::declval<const Hasher&>()(std::declval<const key_type&>()));

    explicit Table(const Alloc& allocator) noexcept(
        std::is_nothrow_default_constructible_v<Hasher> &&
        std::is_nothrow_default_constructible_v<KeyEqual>)
        : alloc_(allocator) {}

    Table(const Hasher& hasher, const KeyEqual& equal, const Alloc& allocator)
        : hasher_(hasher), equal_(equal), alloc_(allocator) {}

    // A copy with the capacity and layout of `other`, the elements copied in place.
    Table(const Table& other, const Alloc& allocator)
        : hasher_(other.hasher_), equal_(other.equal_), alloc_(allocator) {
        if (other.size_ == 0) {
            return;
        }
        Block block(alloc_, other.capacity_);
        std::memcpy(block.ctrl, other.ctrl_, other.capacity_ + kGroupWidth);
        std::size_t copied = 0;
        auto undo = ScopeExit{[&]() noexcept {
            for (std::size_t i = 0; i < copied; ++i) {
                if (block.ctrl[i] >= 0) {
                    std::destroy_at(block.slots + i);
                }
            }
        }};
        for (; copied < other.capacity_; ++copied) {
            if (other.ctrl_[copied] >= 0) {
                std::construct_at(block.slots + copied, std::as_const(other.slots_[copied]));
            }
        }
        undo.release();
        adopt(block);
        size_ = other.size_;
        growth_left_ = other.growth_left_;
    }

    Table(Table&& other) noexcept
        : hasher_(std::move(other.hasher_)),
          equal_(std::move(other.equal_)),
          alloc_(other.alloc_),
          ctrl_(std::exchange(other.ctrl_, empty_ctrl())),
          slots_(std::exchange(other.slots_, nullptr)),
          capacity_(std::exchange(other.capacity_, 0)),
          size_(std::exchange(other.size_, 0)),
          growth_left_(std::exchange(other.growth_left_, 0)) {}

    Table(const Table&) = delete;
    Table& operator=(const Table&) = delete;
    Table& operator=(Table&& other) noexcept {
        if (this != &other) {
            Table(std::move(other)).swap(*this);
        }
        return *this;
    }

    ~Table() {
        destroy_elements();
        deallocate();
    }

    // --- Iteration ----------------------------------------------------------------------------

    using iterator = Iterator<value_type, value_type&>;
    using const_iterator = Iterator<const value_type, const value_type&>;

    [[nodiscard]] iterator begin() noexcept { return iterator(ctrl_, slots_); }
    [[nodiscard]] const_iterator begin() const noexcept { return const_iterator(ctrl_, slots_); }
    [[nodiscard]] iterator end() noexcept {
        return iterator(ctrl_ + capacity_, slots_ + capacity_, typename iterator::NoSkip{});
    }
    [[nodiscard]] const_iterator end() const noexcept {
        return const_iterator(ctrl_ + capacity_, slots_ + capacity_,
                              typename const_iterator::NoSkip{});
    }

    // --- Capacity -----------------------------------------------------------------------------

    [[nodiscard]] size_type size() const noexcept { return size_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
    // The number of slots (a power of two, at least 16, or 0). Up to 7/8 of them hold elements.
    [[nodiscard]] size_type capacity() const noexcept { return capacity_; }
    [[nodiscard]] static constexpr size_type max_size() noexcept { return max_load(kMaxCapacity); }

    // Makes room for `count` elements in total: until there are more, inserts do not allocate, no
    // matter how many erases come between them (if kRebuildsInPlace).
    void reserve(size_type count) {
        const size_type needed = capacity_for(count);
        if (needed > capacity_) {
            rebuild(needed);
        }
    }

    // Rebuilds at the capacity reserve(size()) would choose, if that is smaller; an empty table
    // frees its memory.
    void shrink_to_fit() {
        if (size_ == 0) {
            const Table released(std::move(*this)); // takes the block and frees it
            return;
        }
        const size_type needed = capacity_for(size_);
        if (needed < capacity_) {
            rebuild(needed);
        }
    }

    // --- Lookup -------------------------------------------------------------------------------

    // These are forced inline, though not tiny: MSVC calls them out of line otherwise (it does not
    // inline a safebuffers function on its own), which costs a lookup in a small table 25%
    // (ADR 0022).
    template <class K>
    [[nodiscard]] DEGITX_FORCEINLINE DEGITX_DETAIL_HASH_TABLE_NO_GS value_type*
    find_slot(const K& key) const {
        return find_as(key, [](value_type& element) noexcept { return std::addressof(element); });
    }

    // project(element) for the element of `key`, a pointer, or null. The projection is applied
    // where the element is found: `slot ? &slot->second : nullptr` after the lookup becomes a
    // conditional move, which everything that needs the value waits for (0.5 ns).
    template <class K, class Project>
    [[nodiscard]] DEGITX_FORCEINLINE DEGITX_DETAIL_HASH_TABLE_NO_GS auto
    find_as(const K& key, const Project& project) const
        -> std::invoke_result_t<const Project&, value_type&> {
        if (size_ == 0) {
            return nullptr;
        }
        const std::uint64_t hash = hash_of(key);
        const Ctrl h2 = h2_of(hash);
        for (Probe probe(hash, capacity_);; probe.next()) {
            const std::size_t base = probe.base();
            const Group group(ctrl_ + base);
            for (const std::size_t i : group.match(h2)) {
                value_type* const slot = slots_ + base + i;
                if (equal_(Policy::key(*slot), key)) {
                    return project(*slot);
                }
            }
            if (group.match_empty()) {
                return nullptr;
            }
        }
    }

    // One iterator built from an index, not `slot ? iterator_at(slot) : end()`: MSVC merges the
    // two branches through a stack temporary written as two 8-byte stores and read back as one
    // 16-byte load, a store-forwarding stall that tripled the cost of a hit.
    template <class K>
    [[nodiscard]] DEGITX_FORCEINLINE DEGITX_DETAIL_HASH_TABLE_NO_GS iterator
    find(const K& key) noexcept {
        const std::size_t index = index_or_end(find_slot(key));
        return iterator(ctrl_ + index, slots_ + index, typename iterator::NoSkip{});
    }
    template <class K>
    [[nodiscard]] DEGITX_FORCEINLINE DEGITX_DETAIL_HASH_TABLE_NO_GS const_iterator
    find(const K& key) const noexcept {
        const std::size_t index = index_or_end(find_slot(key));
        return const_iterator(ctrl_ + index, slots_ + index, typename const_iterator::NoSkip{});
    }

    // --- Insertion ----------------------------------------------------------------------------

    // Finds `key`, or calls construct(slot) to build a new element in a free slot. The table
    // grows before construction (never when the key is present); if construction throws,
    // nothing else changes.
    template <class K, class Construct>
    DEGITX_DETAIL_HASH_TABLE_NO_GS std::pair<iterator, bool>
    find_or_construct(const K& key, const Construct& construct) {
        const std::uint64_t hash = hash_of(key);
        const Ctrl h2 = h2_of(hash);
        std::size_t target = kNone;
        if (capacity_ != 0) {
            for (Probe probe(hash, capacity_);; probe.next()) {
                const std::size_t base = probe.base();
                const Group group(ctrl_ + base);
                for (const std::size_t i : group.match(h2)) {
                    value_type* const slot = slots_ + base + i;
                    if (equal_(Policy::key(*slot), key)) {
                        return {iterator_at(slot), false};
                    }
                }
                if (target == kNone) {
                    const BitMask free = group.match_empty_or_deleted();
                    if (free) {
                        target = base + free.lowest();
                    }
                }
                if (group.match_empty()) {
                    break;
                }
            }
        }
        // A tombstone can always be reused; an empty slot needs room under the load limit.
        if (target == kNone || (ctrl_[target] == kEmpty && growth_left_ == 0)) {
            target = construct_and_rebuild(target, hash, construct);
            --growth_left_;
            ++size_;
            return {iterator_at(slots_ + target), true};
        }
        construct(slots_ + target);
        if (ctrl_[target] == kEmpty) {
            --growth_left_;
        }
        ctrl_[target] = h2;
        ++size_;
        return {iterator_at(slots_ + target), true};
    }

    // --- Erasure ------------------------------------------------------------------------------

    template <class K>
    size_type erase_key(const K& key) noexcept {
        value_type* const slot = find_slot(key);
        if (slot == nullptr) {
            return 0;
        }
        erase_slot(slot);
        return 1;
    }

    void erase_slot(value_type* slot) noexcept {
        const auto index = static_cast<std::size_t>(slot - slots_);
        DEGITX_ASSERT(index < capacity_ && ctrl_[index] >= 0);
        std::destroy_at(slot);
        --size_;
        if (Group(ctrl_ + (index & ~(kGroupWidth - 1))).match_empty()) {
            ctrl_[index] = kEmpty;
            ++growth_left_;
        } else {
            ctrl_[index] = kDeleted;
        }
    }

    // Erases every element for which pred(element) is true; returns how many.
    template <class Predicate>
    size_type erase_if(Predicate& pred) {
        size_type erased = 0;
        for (std::size_t i = 0; i < capacity_; ++i) {
            if (ctrl_[i] >= 0 && pred(std::as_const(slots_[i]))) {
                erase_slot(slots_ + i);
                ++erased;
            }
        }
        return erased;
    }

    // Destroys every element; keeps the slots.
    void clear() noexcept {
        if (capacity_ == 0) {
            return;
        }
        destroy_elements();
        std::memset(ctrl_, static_cast<std::uint8_t>(kEmpty), capacity_);
        size_ = 0;
        growth_left_ = max_load(capacity_);
    }

    void swap(Table& other) noexcept {
        using std::swap;
        swap(hasher_, other.hasher_);
        swap(equal_, other.equal_);
        swap(alloc_, other.alloc_);
        swap(ctrl_, other.ctrl_);
        swap(slots_, other.slots_);
        swap(capacity_, other.capacity_);
        swap(size_, other.size_);
        swap(growth_left_, other.growth_left_);
    }

    [[nodiscard]] const Hasher& hasher() const noexcept { return hasher_; }
    [[nodiscard]] const KeyEqual& key_equal() const noexcept { return equal_; }
    [[nodiscard]] const Alloc& allocator() const noexcept { return alloc_; }

    // The index of a slot, or capacity() (end) for null.
    [[nodiscard]] std::size_t index_or_end(const value_type* slot) const noexcept {
        return slot != nullptr ? static_cast<std::size_t>(slot - slots_) : capacity_;
    }

    // Iterators to a full slot.
    [[nodiscard]] iterator iterator_at(value_type* slot) noexcept {
        const auto index = static_cast<std::size_t>(slot - slots_);
        return iterator(ctrl_ + index, slot, typename iterator::NoSkip{});
    }
    [[nodiscard]] const_iterator const_iterator_at(const value_type* slot) const noexcept {
        const auto index = static_cast<std::size_t>(slot - slots_);
        return const_iterator(ctrl_ + index, slot, typename const_iterator::NoSkip{});
    }
    [[nodiscard]] static value_type* slot_of(const const_iterator& it) noexcept {
        return const_cast<value_type*>(it.slot_); // NOLINT(cppcoreguidelines-pro-type-const-cast)
    }

private:
    static constexpr std::size_t kNone = (std::numeric_limits<std::size_t>::max)();
    static constexpr std::size_t kSlotAlignment = alignof(value_type);
    // Slots, control bytes and the sentinel group must fit in a ptrdiff_t.
    static constexpr std::size_t kMaxCapacity =
        std::bit_floor((static_cast<std::size_t>((std::numeric_limits<std::ptrdiff_t>::max)()) -
                        std::size_t{128}) /
                       (sizeof(value_type) + 1));

    // Never written through: an empty table has no slot to fill and grows before it writes.
    [[nodiscard]] static Ctrl* empty_ctrl() noexcept {
        return const_cast<Ctrl*>(&kEmptyGroup[0]); // NOLINT(cppcoreguidelines-pro-type-const-cast)
    }

    [[nodiscard]] static constexpr size_type max_load(size_type capacity) noexcept {
        return capacity - (capacity / 8);
    }

    // The most elements with which a full table is rebuilt at the same capacity. One group never
    // has tombstones (an erase there finds an empty slot), so with 14 elements it always grows.
    [[nodiscard]] static constexpr size_type steady_load(size_type capacity) noexcept {
        return capacity == kGroupWidth ? max_load(capacity) - 1 : capacity / 32 * 25;
    }

    // The least capacity at which up to `count` elements come and go without the table growing:
    // the insert that makes them `count` finds count - 1.
    [[nodiscard]] static size_type capacity_for(size_type count) {
        if (count == 0) {
            return 0;
        }
        DEGITX_CHECK_MSG(count <= max_size(), "hash table: {} elements exceed max_size()", count);
        size_type capacity = kGroupWidth;
        while (steady_load(capacity) < count - 1 && capacity < kMaxCapacity) {
            capacity *= 2;
        }
        return capacity;
    }

    // What the allocator is asked for: the alignment of the slots, and that of a group where
    // plain operator new gives it anyway.
    static constexpr std::size_t kBlockAlignment =
        (std::max)(alignof(value_type),
                   (std::min)(kGroupWidth, std::size_t{__STDCPP_DEFAULT_NEW_ALIGNMENT__}));
    struct alignas(kBlockAlignment) Unit {
        std::byte bytes[kBlockAlignment];
    };
    using UnitAlloc = typename AllocTraits::template rebind_alloc<Unit>;
    using UnitTraits = std::allocator_traits<UnitAlloc>;

    // One allocation: the slots, then the control bytes and the sentinel group.
    struct Block {
        Block(const Alloc& allocator, std::size_t slot_count)
            : alloc(allocator),
              memory(UnitTraits::allocate(alloc, unit_count(slot_count))),
              slots(reinterpret_cast<value_type*>(memory)),
              ctrl(reinterpret_cast<Ctrl*>(memory) + ctrl_offset(slot_count)),
              capacity(slot_count) {}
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
        value_type* slots;
        Ctrl* ctrl;
        std::size_t capacity;
    };

    [[nodiscard]] static constexpr std::size_t ctrl_offset(std::size_t capacity) noexcept {
        const std::size_t slot_bytes = capacity * sizeof(value_type);
        return (slot_bytes + kGroupWidth - 1) & ~(kGroupWidth - 1);
    }
    [[nodiscard]] static constexpr std::size_t unit_count(std::size_t capacity) noexcept {
        const std::size_t bytes = ctrl_offset(capacity) + capacity + kGroupWidth;
        return (bytes + sizeof(Unit) - 1) / sizeof(Unit);
    }

    // Takes over a block whose control bytes are set up.
    void adopt(Block& block) noexcept {
        ctrl_ = block.ctrl;
        slots_ = block.slots;
        capacity_ = block.capacity;
        block.memory = nullptr;
    }

    void deallocate() noexcept {
        if (capacity_ != 0) {
            UnitAlloc alloc(alloc_);
            UnitTraits::deallocate(alloc, reinterpret_cast<Unit*>(slots_), unit_count(capacity_));
        }
    }

    void destroy_elements() noexcept {
        if constexpr (!std::is_trivially_destructible_v<value_type>) {
            for (std::size_t i = 0; i < capacity_; ++i) {
                if (ctrl_[i] >= 0) {
                    std::destroy_at(slots_ + i);
                }
            }
        }
    }

    template <class K>
    [[nodiscard]] std::uint64_t hash_of(const K& key) const {
        const auto hash = static_cast<std::uint64_t>(hasher_(key));
        if constexpr (kAvalanching) {
            return hash;
        } else {
            return hash_mix(hash);
        }
    }
    [[nodiscard]] static constexpr Ctrl h2_of(std::uint64_t hash) noexcept {
        return static_cast<Ctrl>(hash & 0x7fU);
    }

    // Groups in triangular steps from the one h1 selects: 0, +1, +2, +3, ... (mod group count).
    // Counted in slots: bit 7 of the hash, the lowest of h1, lands on the bit worth one group.
    class Probe {
    public:
        Probe(std::uint64_t hash, std::size_t capacity) noexcept
            : mask_(capacity - kGroupWidth), base_(static_cast<std::size_t>(hash >> 3) & mask_) {}
        [[nodiscard]] std::size_t base() const noexcept { return base_; }
        void next() noexcept {
            step_ += kGroupWidth;
            base_ = (base_ + step_) & mask_;
        }

    private:
        std::size_t mask_;
        std::size_t base_;
        std::size_t step_ = 0;
    };

    // The first empty or deleted slot on the probe sequence of `hash` (there always is one).
    [[nodiscard]] static std::size_t find_free(const Ctrl* ctrl, std::size_t capacity,
                                               std::uint64_t hash) noexcept {
        for (Probe probe(hash, capacity);; probe.next()) {
            const BitMask free = Group(ctrl + probe.base()).match_empty_or_deleted();
            if (free) {
                return probe.base() + free.lowest();
            }
        }
    }

    // Builds a new element when the load limit is reached; returns its slot in the rebuilt table.
    // The element is built before the others move, because the constructor arguments may refer to
    // them. `target` is the empty slot the probe found (kNone without memory). The caller accounts
    // for the new element.
    template <class Construct>
    DEGITX_NOINLINE std::size_t construct_and_rebuild(std::size_t target, std::uint64_t hash,
                                                      const Construct& construct) {
        if (capacity_ == 0) {
            return rebuild(kGroupWidth, hash, &construct);
        }
        if (size_ > steady_load(capacity_)) {
            DEGITX_CHECK_MSG(capacity_ < kMaxCapacity, "hash table: size overflow");
            return rebuild(capacity_ * 2, hash, &construct);
        }
        if constexpr (kRebuildsInPlace) {
            // One slot over the load limit for a moment: an eighth of the slots is still empty.
            construct(slots_ + target);
            ctrl_[target] = h2_of(hash);
            return rebuild_in_place(target);
        } else {
            return rebuild(capacity_, hash, &construct);
        }
    }

    // Cleans out the tombstones without a second block. Every element is first marked kDeleted
    // ("not placed yet") and every free slot kEmpty; then each one goes to the first slot on its
    // probe sequence that is free or not placed yet. If that is in the group where the element is,
    // it stays; if the slot is empty, it moves there; if another element waits there, the two
    // change places and the one that came here is next. Every step places one element for good,
    // and an element passes only groups full of placed ones, so the lookup rule holds.
    // `tracked` is the slot of the element just inserted; returns where it ended up.
    std::size_t rebuild_in_place(std::size_t tracked) noexcept {
        for (std::size_t i = 0; i < capacity_; ++i) {
            ctrl_[i] = ctrl_[i] >= 0 ? kDeleted : kEmpty;
        }
        for (std::size_t i = 0; i < capacity_; ++i) {
            while (ctrl_[i] == kDeleted) {
                const std::uint64_t hash = hash_of(Policy::key(slots_[i]));
                const std::size_t to = find_free(ctrl_, capacity_, hash);
                if (to / kGroupWidth == i / kGroupWidth) {
                    ctrl_[i] = h2_of(hash);
                    break;
                }
                // Both ends: the element at i goes to `to`, and the one waiting there comes to i.
                // The new one can be either, though its group was never full: an element that lost
                // its place in a full group goes on to groups it never probed before.
                if (tracked == i) {
                    tracked = to;
                } else if (tracked == to) {
                    tracked = i;
                }
                if (ctrl_[to] == kEmpty) {
                    relocate(slots_ + to, slots_ + i);
                    ctrl_[i] = kEmpty;
                } else {
                    alignas(value_type) std::byte storage[sizeof(value_type)];
                    auto* const spare = reinterpret_cast<value_type*>(&storage);
                    relocate(spare, slots_ + to);
                    relocate(slots_ + to, slots_ + i);
                    relocate(slots_ + i, spare);
                }
                ctrl_[to] = h2_of(hash);
            }
        }
        growth_left_ = max_load(capacity_) - size_;
        return tracked;
    }

    static void relocate(value_type* target, value_type* source) noexcept {
        Policy::transfer(target, source);
        std::destroy_at(source);
    }

    struct NoElement {
        void operator()(value_type* /*slot*/) const noexcept {}
    };

    void rebuild(std::size_t capacity) {
        const NoElement none;
        rebuild(capacity, 0, &none);
    }

    // Moves every element into a new block of `capacity` slots, after first building a new
    // element with `construct` in the slot for `hash` (none for NoElement); returns that slot.
    // Strong exception guarantee: elements are moved only when that cannot throw, otherwise
    // copied, so the old block is intact until the end. The caller accounts for the new element.
    template <class Construct>
    std::size_t rebuild(std::size_t capacity, std::uint64_t hash, const Construct* construct) {
        DEGITX_CHECK_MSG(capacity <= kMaxCapacity, "hash table: {} slots exceed the maximum",
                         capacity);
        Block block(alloc_, capacity);
        std::memset(block.ctrl, static_cast<std::uint8_t>(kEmpty), capacity);
        std::memset(block.ctrl + capacity, static_cast<std::uint8_t>(kSentinel), kGroupWidth);
        const std::size_t target = [&] {
            if constexpr (std::is_same_v<Construct, NoElement>) {
                return kNone;
            } else {
                const std::size_t slot = find_free(block.ctrl, capacity, hash);
                (*construct)(block.slots + slot);
                block.ctrl[slot] = h2_of(hash);
                return slot;
            }
        }();
        auto undo = ScopeExit{[&]() noexcept {
            for (std::size_t i = 0; i < capacity; ++i) {
                if (block.ctrl[i] >= 0) {
                    std::destroy_at(block.slots + i);
                }
            }
        }};
        for (std::size_t i = 0; i < capacity_; ++i) {
            if (ctrl_[i] >= 0) {
                const std::uint64_t element_hash = hash_of(Policy::key(slots_[i]));
                const std::size_t slot = find_free(block.ctrl, capacity, element_hash);
                Policy::transfer(block.slots + slot, slots_ + i);
                block.ctrl[slot] = h2_of(element_hash);
            }
        }
        undo.release();
        destroy_elements();
        deallocate();
        adopt(block);
        growth_left_ = max_load(capacity) - size_;
        return target;
    }

    DEGITX_NO_UNIQUE_ADDRESS Hasher hasher_{};
    DEGITX_NO_UNIQUE_ADDRESS KeyEqual equal_{};
    DEGITX_NO_UNIQUE_ADDRESS Alloc alloc_;
    Ctrl* ctrl_ = empty_ctrl();
    value_type* slots_ = nullptr;
    std::size_t capacity_ = 0;
    std::size_t size_ = 0;
    std::size_t growth_left_ = 0; // empty slots that may still be filled before a rebuild
};

} // namespace degitx::detail::hash_table
