#pragma once

// Array<T, N, Alloc>: a growable sequence like std::vector that never copies itself behind your
// back, can keep its first N elements inside the object, and takes its memory where it is told.
//
//     Array<int> ids;                  // on the heap, 24 bytes like std::vector
//     Array<Frame, 16> stack;          // no heap up to 16 elements, moves to the heap beyond
//     Array<int, 0, PmrAllocator<int>> scratch(&arena);   // from a memory resource
//
// Not std::array: the size changes at run time. Semantics follow std::vector, except:
//   - No implicit copies: a copy is an allocation and a copy of every element, and should be
//     visible where it happens. Copy with clone(); replace the contents with assign().
//   - No allocation without growth: as long as size() stays within capacity(), nothing but
//     reserve(), shrink_to_fit() and clone() touches the allocator. reserve(n) up front makes
//     everything up to n elements free of allocations.
//   - Moving an array whose elements are inline moves the elements one by one (O(size)) and
//     invalidates iterators into the source; one on the heap is moved by pointer as usual. The
//     moved-from array is empty. The allocator travels with the memory.
//   - Size overflow (more than max_size() elements) is a checked failure (DEGITX_CHECK), not
//     std::length_error. Out of memory is what the allocator makes of it: std::bad_alloc from
//     std::allocator, i.e. fatal for code built on degitx (ARCHITECTURE 6.3).
//   - With N = 0 the element type may be incomplete where the array is a member, as in a tree:
//     struct Node { Array<Node> children; };
//   - Alloc supplies memory only: elements are constructed directly, without
//     allocator_traits::construct. It must move with the container (ADR 0025), so
//     std::pmr::polymorphic_allocator is rejected: use PmrAllocator.
//
// Exception safety for element types whose operations may throw: growth gives the strong
// guarantee (elements are moved only if their move constructor is noexcept, otherwise copied);
// emplace_back/push_back/append are strong; insert/erase in the middle and assign are basic, as in
// std::vector. Element-access preconditions (index < size(), non-empty for front/back/pop_back,
// iterators into this array) are DEGITX_ASSERTs. A single element argument and the argument of
// append() may refer into the array itself; iterator ranges may not. Not thread-safe.

#include <degitx/core/assert.hpp>
#include <degitx/core/compiler.hpp>
#include <degitx/core/detail/uninitialized.hpp>
#include <degitx/core/scope_exit.hpp>

#include <algorithm>
#include <compare>
#include <concepts>
#include <cstddef>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>

namespace degitx {

// MSVC counts the growth path of emplace_back() against the caller and stops inlining it into
// larger loops: the element then goes through memory into a call, 1 ns for each. GCC and Clang do
// inline it. Not with ASan, where MSVC cannot inline forced-inline functions into coroutines
// (C4714). push_back() needs it as well: with link-time code generation it became the call instead.
#if DEGITX_COMPILER_MSVC && !DEGITX_ASAN_ENABLED
#define DEGITX_DETAIL_ARRAY_INLINE DEGITX_FORCEINLINE
#else
#define DEGITX_DETAIL_ARRAY_INLINE
#endif

// Over-aligned element types pad the object (MSVC C4324).
DEGITX_DISABLE_PADDING_WARNING_BEGIN

namespace detail {

// Room for the first N elements; nothing at all for N == 0.
template <class T, std::size_t N>
struct ArrayInlineStorage {
    // The pointer only names the storage; elements are created there with construct_at.
    [[nodiscard]] T* data() noexcept { return reinterpret_cast<T*>(&bytes); }
    [[nodiscard]] const T* data() const noexcept { return reinterpret_cast<const T*>(&bytes); }

    alignas(T) std::byte bytes[N * sizeof(T)]; // NOLINT(bugprone-sizeof-expression)
};

template <class T>
struct ArrayInlineStorage<T, 0> {
    [[nodiscard]] static constexpr T* data() noexcept { return nullptr; }
};

} // namespace detail

template <class T, std::size_t N = 0, class Alloc = std::allocator<T>>
class Array {
    using AllocTraits = std::allocator_traits<Alloc>;

    static_assert(std::is_object_v<T> && !std::is_const_v<T> && !std::is_volatile_v<T>,
                  "Array elements must be non-const, non-volatile object types");
    static_assert(std::is_same_v<typename AllocTraits::value_type, T> &&
                      std::is_same_v<typename AllocTraits::pointer, T*>,
                  "the allocator must hand out T*");
    static_assert(AllocTraits::propagate_on_container_move_assignment::value ||
                      AllocTraits::is_always_equal::value,
                  "the allocator must move with the array (PmrAllocator instead of "
                  "std::pmr::polymorphic_allocator), or a move would copy the elements");

    // Nothing in the class itself may ask for more of T than its name (see the header comment):
    // that is left to the member functions. The disjunction does not look at T when N is 0; `||`
    // would.
    static constexpr bool kNothrowMove =
        std::disjunction_v<std::bool_constant<N == 0>, std::is_nothrow_move_constructible<T>>;

public:
    using value_type = T;
    using allocator_type = Alloc;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = T&;
    using const_reference = const T&;
    using pointer = T*;
    using const_pointer = const T*;
    using iterator = T*;
    using const_iterator = const T*;
    using reverse_iterator = std::reverse_iterator<iterator>;
    using const_reverse_iterator = std::reverse_iterator<const_iterator>;

    // --- Construction ---------------------------------------------------------------------

    Array() noexcept(std::is_nothrow_default_constructible_v<Alloc>) : Array(Alloc()) {}

    explicit Array(const Alloc& allocator) noexcept : alloc_(allocator), data_(inline_data()) {}

    explicit Array(size_type count, const Alloc& allocator = Alloc()) : Array(allocator) {
        resize(count);
    }

    Array(size_type count, const T& value, const Alloc& allocator = Alloc()) : Array(allocator) {
        assign(count, value);
    }

    template <std::input_iterator It>
    Array(It first, It last, const Alloc& allocator = Alloc()) : Array(allocator) {
        assign(first, last);
    }

    Array(std::initializer_list<T> values, const Alloc& allocator = Alloc()) : Array(allocator) {
        assign(values.begin(), values.end());
    }

    Array(const Array&) = delete; // clone() copies
    Array& operator=(const Array&) = delete;

    Array(Array&& other) noexcept(kNothrowMove) : Array(other.alloc_) { take(other); }

    // Only move-constructs elements (never assigns), so element types with const members work.
    // Inline elements move into the storage this array has: a heap block of its own is kept.
    Array& operator=(Array&& other) noexcept(kNothrowMove) {
        if (this == &other) {
            return *this;
        }
        clear();
        bool keep_block = false;
        if constexpr (N > 0) {
            keep_block = other.is_inline() && alloc_ == other.alloc_;
        }
        if (!keep_block) {
            release_heap();
            if constexpr (AllocTraits::propagate_on_container_move_assignment::value) {
                alloc_ = other.alloc_;
            }
        }
        take(other);
        return *this;
    }

    // An explicit copy, with this array's allocator or another one.
    [[nodiscard]] Array clone() const { return clone(alloc_); }
    [[nodiscard]] Array clone(const Alloc& allocator) const {
        return Array(begin(), end(), allocator);
    }

    Array& operator=(std::initializer_list<T> values) {
        assign(values.begin(), values.end());
        return *this;
    }

    ~Array() {
        static_assert(std::is_nothrow_destructible_v<T>,
                      "Array elements must not throw on destruction");
        clear();
        release_heap();
    }

    void assign(size_type count, const T& value) {
        if (count > capacity_) {
            T copy(value); // `value` may be an element of this array
            clear();
            reallocate(checked_capacity(count));
            std::uninitialized_fill_n(data_, count, copy);
            size_ = count;
            return;
        }
        std::fill_n(data_, (std::min)(count, size_), value);
        if (count > size_) {
            std::uninitialized_fill_n(data_ + size_, count - size_, value);
        } else {
            std::destroy(data_ + count, data_ + size_);
        }
        size_ = count;
    }

    template <std::input_iterator It>
    void assign(It first, It last) {
        if constexpr (std::forward_iterator<It>) {
            const size_type count = checked_capacity(range_size(first, last));
            if (count > capacity_) {
                Block next(alloc_, count);
                std::uninitialized_copy(first, last, next.data);
                replace_storage(next.release(), count);
                size_ = count;
                return;
            }
            if (count <= size_) {
                T* new_end = std::copy(first, last, data_);
                std::destroy(new_end, data_ + size_);
            } else {
                It middle = std::next(first, static_cast<difference_type>(size_));
                std::copy(first, middle, data_);
                std::uninitialized_copy(middle, last, data_ + size_);
            }
            size_ = count;
        } else {
            clear();
            for (; first != last; ++first) {
                emplace_back(*first);
            }
        }
    }

    void assign(std::initializer_list<T> values) { assign(values.begin(), values.end()); }

    // `values` may be a part of this array: it then fits, and is copied towards the front.
    void assign(std::span<const T> values) { assign(values.data(), values.data() + values.size()); }

    // --- Element access -------------------------------------------------------------------

    [[nodiscard]] T& operator[](size_type index) noexcept {
        assert_index(index);
        return data_[index];
    }
    [[nodiscard]] const T& operator[](size_type index) const noexcept {
        assert_index(index);
        return data_[index];
    }
    [[nodiscard]] T& front() noexcept { return (*this)[0]; }
    [[nodiscard]] const T& front() const noexcept { return (*this)[0]; }
    [[nodiscard]] T& back() noexcept {
        DEGITX_ASSERT(size_ > 0);
        return data_[size_ - 1];
    }
    [[nodiscard]] const T& back() const noexcept {
        DEGITX_ASSERT(size_ > 0);
        return data_[size_ - 1];
    }
    [[nodiscard]] T* data() noexcept { return data_; }
    [[nodiscard]] const T* data() const noexcept { return data_; }

    // --- Iterators ------------------------------------------------------------------------

    [[nodiscard]] iterator begin() noexcept { return data_; }
    [[nodiscard]] const_iterator begin() const noexcept { return data_; }
    [[nodiscard]] const_iterator cbegin() const noexcept { return data_; }
    [[nodiscard]] iterator end() noexcept { return data_ + size_; }
    [[nodiscard]] const_iterator end() const noexcept { return data_ + size_; }
    [[nodiscard]] const_iterator cend() const noexcept { return data_ + size_; }
    [[nodiscard]] reverse_iterator rbegin() noexcept { return reverse_iterator(end()); }
    [[nodiscard]] const_reverse_iterator rbegin() const noexcept {
        return const_reverse_iterator(end());
    }
    [[nodiscard]] const_reverse_iterator crbegin() const noexcept { return rbegin(); }
    [[nodiscard]] reverse_iterator rend() noexcept { return reverse_iterator(begin()); }
    [[nodiscard]] const_reverse_iterator rend() const noexcept {
        return const_reverse_iterator(begin());
    }
    [[nodiscard]] const_reverse_iterator crend() const noexcept { return rend(); }

    // --- Capacity -------------------------------------------------------------------------

    [[nodiscard]] Alloc get_allocator() const noexcept { return alloc_; }
    [[nodiscard]] bool empty() const noexcept { return size_ == 0; }
    [[nodiscard]] size_type size() const noexcept { return size_; }
    [[nodiscard]] size_type capacity() const noexcept { return capacity_; }
    [[nodiscard]] static constexpr size_type inline_capacity() noexcept { return N; }
    [[nodiscard]] static constexpr size_type max_size() noexcept {
        // NOLINTNEXTLINE(bugprone-sizeof-expression): T may legitimately be a pointer
        return static_cast<size_type>((std::numeric_limits<difference_type>::max)()) / sizeof(T);
    }
    // True while no heap block is owned: the elements live inside the object, or there are none.
    [[nodiscard]] bool is_inline() const noexcept { return data_ == inline_data(); }

    // Ensures capacity() >= new_capacity, allocating exactly new_capacity if it grows.
    void reserve(size_type new_capacity) {
        if (new_capacity > capacity_) {
            reallocate(checked_capacity(new_capacity));
        }
    }

    // Releases unused heap capacity; moves the elements back inside the object if they fit. An
    // empty Array<T> gives its whole block back.
    void shrink_to_fit() {
        if (is_inline() || size_ == capacity_) {
            return;
        }
        if (size_ <= N) {
            T* const target = inline_data();
            detail::uninitialized_move_if_noexcept(data_, data_ + size_, target);
            std::destroy(data_, data_ + size_);
            AllocTraits::deallocate(alloc_, data_, capacity_);
            data_ = target;
            capacity_ = N;
        } else {
            reallocate(size_);
        }
    }

    // --- Modifiers ------------------------------------------------------------------------

    void clear() noexcept {
        std::destroy(data_, data_ + size_);
        size_ = 0;
    }

    template <class... Args>
    DEGITX_DETAIL_ARRAY_INLINE T& emplace_back(Args&&... args) {
        if (size_ == capacity_) [[unlikely]] {
            // The new element is built here, not in a function that gets references to the
            // arguments: they would have to live in memory, and MSVC then reads data, size and
            // capacity back after every element (a third of the time of filling an array).
            // For the same reason the two calls get the members by value and not `this`: Clang
            // keeps an array whose address leaves the function in memory, and a loop of push_back
            // then took 6.5 ns per element on a Cortex-A76 in place of 1.5.
            if constexpr (std::is_nothrow_move_constructible_v<T> &&
                          std::is_nothrow_constructible_v<T, Args...>) {
                T* const block = allocate_grown(alloc_, size_, capacity_);
                T* const added = std::construct_at(block + size_, std::forward<Args>(args)...);
                capacity_ = move_into_grown(alloc_, data_, size_, capacity_, block);
                data_ = block;
                ++size_;
                return *added;
            } else {
                return grow_and_emplace(size_, std::forward<Args>(args)...);
            }
        }
        T* element = std::construct_at(data_ + size_, std::forward<Args>(args)...);
        ++size_;
        return *element;
    }

    DEGITX_DETAIL_ARRAY_INLINE void push_back(const T& value) { emplace_back(value); }
    DEGITX_DETAIL_ARRAY_INLINE void push_back(T&& value) { emplace_back(std::move(value)); }

    // Adds copies of `values` at the end, with at most one reallocation.
    void append(std::span<const T> values) {
        const size_type count = values.size();
        if (count <= capacity_ - size_) {
            std::uninitialized_copy(values.begin(), values.end(), data_ + size_);
            size_ += count;
            return;
        }
        const size_type new_capacity = next_capacity(count);
        Block next(alloc_, new_capacity);
        // The copies first: `values` may be a part of this array.
        T* const added = next.data + size_;
        T* const added_end = std::uninitialized_copy(values.begin(), values.end(), added);
        auto destroy_added =
            ScopeExit{[added, added_end]() noexcept { std::destroy(added, added_end); }};
        move_elements_to(next, size_, count);
        destroy_added.release();
        size_ += count;
    }

    void pop_back() noexcept {
        DEGITX_ASSERT(size_ > 0);
        --size_;
        std::destroy_at(data_ + size_);
    }

    template <class... Args>
    iterator emplace(const_iterator position, Args&&... args) {
        const size_type index = index_of(position);
        if (size_ == capacity_) {
            return std::addressof(grow_and_emplace(index, std::forward<Args>(args)...));
        }
        if (index == size_) {
            std::construct_at(data_ + size_, std::forward<Args>(args)...);
            ++size_;
            return data_ + index;
        }
        // Build the element first: the arguments may refer to elements about to be shifted.
        T value(std::forward<Args>(args)...);
        std::construct_at(data_ + size_, std::move(data_[size_ - 1]));
        ++size_;
        std::move_backward(data_ + index, data_ + size_ - 2, data_ + size_ - 1);
        data_[index] = std::move(value);
        return data_ + index;
    }

    iterator insert(const_iterator position, const T& value) { return emplace(position, value); }
    iterator insert(const_iterator position, T&& value) {
        return emplace(position, std::move(value));
    }

    iterator insert(const_iterator position, size_type count, const T& value) {
        const size_type index = index_of(position);
        if (count == 0) {
            return data_ + index;
        }
        const size_type old_size = size_;
        if (count > capacity_ - size_) {
            T copy(value); // `value` may be an element of this array
            reallocate(next_capacity(count));
            std::uninitialized_fill_n(data_ + size_, count, copy);
        } else {
            std::uninitialized_fill_n(data_ + size_, count, value);
        }
        size_ += count;
        std::rotate(data_ + index, data_ + old_size, data_ + size_);
        return data_ + index;
    }

    template <std::input_iterator It>
    iterator insert(const_iterator position, It first, It last) {
        const size_type index = index_of(position);
        const size_type old_size = size_;
        if constexpr (std::forward_iterator<It>) {
            const size_type count = range_size(first, last);
            if (count > capacity_ - size_) {
                reallocate(next_capacity(count));
            }
            std::uninitialized_copy(first, last, data_ + size_);
            size_ += count;
        } else {
            for (; first != last; ++first) {
                emplace_back(*first);
            }
        }
        std::rotate(data_ + index, data_ + old_size, data_ + size_);
        return data_ + index;
    }

    iterator insert(const_iterator position, std::initializer_list<T> values) {
        return insert(position, values.begin(), values.end());
    }

    iterator erase(const_iterator position) {
        DEGITX_ASSERT(position != cend());
        return erase(position, position + 1);
    }

    iterator erase(const_iterator first, const_iterator last) {
        const size_type first_index = index_of(first);
        const size_type last_index = index_of(last);
        DEGITX_ASSERT(first_index <= last_index);
        if (first_index != last_index) {
            T* new_end = std::move(data_ + last_index, data_ + size_, data_ + first_index);
            std::destroy(new_end, data_ + size_);
            size_ -= last_index - first_index;
        }
        return data_ + first_index;
    }

    // Erases one element in O(1) by moving the last one into its place: the order changes.
    // Returns an iterator to that place.
    iterator erase_unordered(const_iterator position) {
        DEGITX_ASSERT(position != cend());
        const size_type index = index_of(position);
        if (index + 1 != size_) {
            data_[index] = std::move(data_[size_ - 1]);
        }
        pop_back();
        return data_ + index;
    }

    // New elements are value-initialized (zero for arithmetic types).
    void resize(size_type count) {
        if (count <= size_) {
            std::destroy(data_ + count, data_ + size_);
        } else {
            if (count > capacity_) {
                reallocate(next_capacity(count - size_));
            }
            std::uninitialized_value_construct(data_ + size_, data_ + count);
        }
        size_ = count;
    }

    // As resize(count), but new elements are left as they are in memory: for a block about to be
    // read into. Reading one before it is written is undefined.
    void resize_for_overwrite(size_type count)
        requires std::is_trivially_default_constructible_v<T> && std::is_trivially_destructible_v<T>
    {
        if (count > capacity_) {
            reallocate(next_capacity(count - size_));
        }
        if (count > size_) {
            std::uninitialized_default_construct(data_ + size_, data_ + count);
        }
        size_ = count;
    }

    void resize(size_type count, const T& value) {
        if (count <= size_) {
            std::destroy(data_ + count, data_ + size_);
        } else if (count > capacity_) {
            T copy(value); // `value` may be an element of this array
            reallocate(next_capacity(count - size_));
            std::uninitialized_fill(data_ + size_, data_ + count, copy);
        } else {
            std::uninitialized_fill(data_ + size_, data_ + count, value);
        }
        size_ = count;
    }

    void swap(Array& other) noexcept(kNothrowMove) {
        if (this == &other) {
            return;
        }
        Array tmp(std::move(other));
        other = std::move(*this);
        *this = std::move(tmp);
    }

    friend void swap(Array& a, Array& b) noexcept(noexcept(a.swap(b))) { a.swap(b); }

    // --- Comparison -----------------------------------------------------------------------

    [[nodiscard]] friend bool operator==(const Array& a, const Array& b)
        requires std::equality_comparable<T>
    {
        return std::equal(a.begin(), a.end(), b.begin(), b.end());
    }

    [[nodiscard]] friend auto operator<=>(const Array& a, const Array& b)
        requires std::three_way_comparable<T>
    {
        return std::lexicographical_compare_three_way(a.begin(), a.end(), b.begin(), b.end());
    }

private:
    // The first block of an array without inline storage: a cache line of elements, at least 4.
    [[nodiscard]] static constexpr size_type first_capacity() noexcept {
        return (std::max)(size_type{4}, 64 / sizeof(T)); // NOLINT(bugprone-sizeof-expression)
    }

    // An allocated block that is not the array's yet: freed if an element throws.
    struct Block {
        Block(Alloc& allocator, size_type count)
            : alloc(allocator), data(AllocTraits::allocate(allocator, count)), capacity(count) {}
        Block(const Block&) = delete;
        Block& operator=(const Block&) = delete;
        Block(Block&&) = delete;
        Block& operator=(Block&&) = delete;
        ~Block() {
            if (data != nullptr) {
                AllocTraits::deallocate(alloc, data, capacity);
            }
        }
        [[nodiscard]] T* release() noexcept { return std::exchange(data, nullptr); }

        Alloc& alloc;
        T* data;
        size_type capacity;
    };

    [[nodiscard]] T* inline_data() noexcept { return storage_.data(); }
    [[nodiscard]] const T* inline_data() const noexcept { return storage_.data(); }

    // The copies in the message keep the address of the index and of size_ out of a call: MSVC
    // would otherwise hold them in memory in every loop over the array.
    void assert_index([[maybe_unused]] size_type index) const noexcept {
        DEGITX_ASSERT_MSG(index < size_, "Array: index {} is out of range, the size is {}",
                          size_type{index}, size_type{size_});
    }

    [[nodiscard]] size_type index_of(const_iterator position) const noexcept {
        DEGITX_ASSERT(position >= cbegin() && position <= cend());
        return static_cast<size_type>(position - cbegin());
    }

    template <class It>
    [[nodiscard]] static size_type range_size(It first, It last) {
        const auto distance = std::distance(first, last);
        DEGITX_ASSERT(distance >= 0);
        return static_cast<size_type>(distance);
    }

    [[nodiscard]] static size_type checked_capacity(size_type count) {
        DEGITX_CHECK_MSG(count <= max_size(), "Array: {} elements exceed max_size()", count);
        return count;
    }

    // Capacity for `extra` more elements: geometric growth, never below what is required.
    [[nodiscard]] size_type next_capacity(size_type extra) const {
        return next_capacity(size_, capacity_, extra);
    }
    [[nodiscard]] static size_type next_capacity(size_type size, size_type capacity,
                                                 size_type extra) {
        DEGITX_CHECK_MSG(extra <= max_size() - size, "Array: size overflow");
        const size_type required = size + extra;
        if (capacity == 0) {
            return (std::max)(required, first_capacity());
        }
        const size_type doubled = capacity > max_size() / 2 ? max_size() : capacity * 2;
        return (std::max)(required, doubled);
    }

    void reallocate(size_type new_capacity) {
        Block next(alloc_, new_capacity);
        move_elements_to(next, size_, 0);
    }

    // Moves the elements into `next`, leaving `gap` free slots at `index`, and makes it the storage
    // of this array. Does not count the gap in size_. If an element throws, nothing has changed.
    void move_elements_to(Block& next, size_type index, size_type gap) {
        T* const first = data_;
        T* const middle = first + index;
        T* const last = first + size_;
        T* const after_gap = next.data + index + gap;
        if constexpr (std::is_nothrow_move_constructible_v<T>) {
            detail::relocate(first, middle, next.data);
            detail::relocate(middle, last, after_gap);
        } else {
            T* const prefix_end = detail::uninitialized_move_if_noexcept(first, middle, next.data);
            auto destroy_prefix =
                ScopeExit{[&next, prefix_end]() noexcept { std::destroy(next.data, prefix_end); }};
            detail::uninitialized_move_if_noexcept(middle, last, after_gap);
            destroy_prefix.release();
            std::destroy(first, last);
        }
        release_heap();
        capacity_ = next.capacity;
        data_ = next.release();
    }

    // Destroys the current elements and frees the heap block; the caller sets size_.
    void replace_storage(T* new_data, size_type new_capacity) noexcept {
        std::destroy(data_, data_ + size_);
        release_heap();
        data_ = new_data;
        capacity_ = new_capacity;
    }

    void release_heap() noexcept {
        if (!is_inline()) {
            AllocTraits::deallocate(alloc_, data_, capacity_);
            data_ = inline_data();
            capacity_ = N;
        }
    }

    // Takes the contents of `other`. This array must be empty and either own no block, or have an
    // allocator equal to the other's and get inline elements, which fit: capacity() >= N.
    void take(Array& other) noexcept(kNothrowMove) {
        if constexpr (N > 0) {
            if (other.is_inline()) {
                std::uninitialized_move(other.data_, other.data_ + other.size_, data_);
                size_ = other.size_;
                other.clear();
                return;
            }
        }
        data_ = std::exchange(other.data_, other.inline_data());
        size_ = std::exchange(other.size_, 0);
        capacity_ = std::exchange(other.capacity_, N);
    }

    // The two halves of growing by one element that the caller builds in between, at index `size`
    // of the new block, before the old elements move: its arguments may refer to them. Nothing may
    // throw after the allocation. Both take the members of the array by value (see emplace_back),
    // and each works out the new capacity: handing it from one to the other through the caller
    // costs registers there, 10% of the time of the bencode decoder on ARM.
    [[nodiscard]] DEGITX_NOINLINE static T* allocate_grown(Alloc alloc, size_type size,
                                                           size_type capacity) {
        return AllocTraits::allocate(alloc, next_capacity(size, capacity, 1));
    }
    // Returns the capacity of `block`.
    [[nodiscard]] DEGITX_NOINLINE static size_type
    move_into_grown(Alloc alloc, T* data, size_type size, size_type capacity, T* block) noexcept {
        const size_type new_capacity = next_capacity(size, capacity, 1);
        detail::relocate(data, data + size, block);
        if (capacity > N) { // a block of its own is always larger than the inline storage
            AllocTraits::deallocate(alloc, data, capacity);
        }
        return new_capacity;
    }

    // The same for elements that may throw, and for emplace() in the middle. The new element is
    // constructed in the new block before the old elements move, because the arguments may refer to
    // them.
    template <class... Args>
    DEGITX_NOINLINE T& grow_and_emplace(size_type index, Args&&... args) {
        const size_type new_capacity = next_capacity(1);
        Block next(alloc_, new_capacity);
        T* const element = std::construct_at(next.data + index, std::forward<Args>(args)...);
        auto destroy_element = ScopeExit{[element]() noexcept { std::destroy_at(element); }};
        move_elements_to(next, index, 1);
        destroy_element.release();
        ++size_;
        return *element;
    }

    DEGITX_NO_UNIQUE_ADDRESS Alloc alloc_;
    T* data_;
    size_type size_ = 0;
    size_type capacity_ = N;
    DEGITX_NO_UNIQUE_ADDRESS detail::ArrayInlineStorage<T, N> storage_;
};

DEGITX_DISABLE_PADDING_WARNING_END

#undef DEGITX_DETAIL_ARRAY_INLINE

// Removes every element equal to `value` / satisfying `predicate`, keeping the order; returns how
// many were removed (std::erase / std::erase_if for Array).
template <class T, std::size_t N, class Alloc, class U>
std::size_t erase(Array<T, N, Alloc>& array, const U& value) {
    const auto new_end = std::remove(array.begin(), array.end(), value);
    const auto removed = static_cast<std::size_t>(array.end() - new_end);
    array.erase(new_end, array.end());
    return removed;
}

template <class T, std::size_t N, class Alloc, class Predicate>
std::size_t erase_if(Array<T, N, Alloc>& array, Predicate predicate) {
    const auto new_end = std::remove_if(array.begin(), array.end(), predicate);
    const auto removed = static_cast<std::size_t>(array.end() - new_end);
    array.erase(new_end, array.end());
    return removed;
}

} // namespace degitx
