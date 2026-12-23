#pragma once

// HashSet<K>: the set counterpart of HashMap, on the same open-addressing table (ADR 0022).
//
// The API follows std::unordered_set, with the differences listed in <degitx/core/hash_map.hpp>:
// elements live in the table (a growing insert invalidates all iterators and references),
// erase(iterator) returns nothing, and with a transparent hasher and equality (the default for
// string keys) lookups take any comparable key and insert(key) constructs the element only when
// it is absent: set.insert(std::string_view(...)) allocates no string for a present key.
// Elements are always const through iterators. Not thread-safe.

#include <degitx/core/detail/hash_table.hpp>
#include <degitx/core/hash.hpp>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <type_traits>
#include <utility>

namespace degitx {

template <class K, class Hasher = Hash<K>, class KeyEqual = std::equal_to<>,
          class Alloc = std::allocator<K>>
class HashSet {
    using Table =
        detail::hash_table::Table<detail::hash_table::SetPolicy<K>, Hasher, KeyEqual, Alloc>;

public:
    using key_type = K;
    using value_type = K;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using hasher = Hasher;
    using key_equal = KeyEqual;
    using allocator_type = Alloc;
    using reference = const K&;
    using const_reference = const K&;
    using iterator = typename Table::const_iterator;
    using const_iterator = typename Table::const_iterator;

    HashSet() noexcept(std::is_nothrow_default_constructible_v<Alloc> &&
                       std::is_nothrow_constructible_v<Table, const Alloc&>)
        : HashSet(Alloc()) {}
    explicit HashSet(const Alloc& allocator) noexcept(
        std::is_nothrow_constructible_v<Table, const Alloc&>)
        : table_(allocator) {}
    explicit HashSet(size_type expected_size, const Alloc& allocator = Alloc())
        : HashSet(allocator) {
        table_.reserve(expected_size);
    }
    HashSet(size_type expected_size, const Hasher& hash, const KeyEqual& equal = KeyEqual(),
            const Alloc& allocator = Alloc())
        : table_(hash, equal, allocator) {
        table_.reserve(expected_size);
    }
    HashSet(std::initializer_list<K> values, const Alloc& allocator = Alloc())
        : HashSet(allocator) {
        insert(values.begin(), values.end());
    }
    template <std::input_iterator InputIt>
    HashSet(InputIt first, InputIt last, const Alloc& allocator = Alloc()) : HashSet(allocator) {
        insert(first, last);
    }

    HashSet(const HashSet&) = delete; // clone() copies
    HashSet& operator=(const HashSet&) = delete;
    // By pointer, never element by element; the source is left empty.
    HashSet(HashSet&&) noexcept = default;
    HashSet& operator=(HashSet&&) noexcept = default;
    ~HashSet() = default;

    // A copy with the same capacity, from the allocator of this set or from `allocator`.
    [[nodiscard]] HashSet clone() const { return clone(table_.allocator()); }
    [[nodiscard]] HashSet clone(const Alloc& allocator) const {
        return HashSet(Table(table_, allocator));
    }

    [[nodiscard]] Alloc get_allocator() const noexcept { return table_.allocator(); }

    // --- Iteration ----------------------------------------------------------------------------

    [[nodiscard]] const_iterator begin() const noexcept { return table_.begin(); }
    [[nodiscard]] const_iterator cbegin() const noexcept { return table_.begin(); }
    [[nodiscard]] const_iterator end() const noexcept { return table_.end(); }
    [[nodiscard]] const_iterator cend() const noexcept { return table_.end(); }

    // --- Capacity -----------------------------------------------------------------------------

    [[nodiscard]] bool empty() const noexcept { return table_.empty(); }
    [[nodiscard]] size_type size() const noexcept { return table_.size(); }
    [[nodiscard]] size_type capacity() const noexcept { return table_.capacity(); }
    [[nodiscard]] static constexpr size_type max_size() noexcept { return Table::max_size(); }
    void reserve(size_type count) { table_.reserve(count); }
    void shrink_to_fit() { table_.shrink_to_fit(); }

    // --- Lookup -------------------------------------------------------------------------------

    [[nodiscard]] const_iterator find(const K& key) const { return table_.find(key); }
    template <class K2>
        requires Table::kTransparent
    [[nodiscard]] const_iterator find(const K2& key) const {
        return table_.find(key);
    }

    [[nodiscard]] bool contains(const K& key) const { return table_.find_slot(key) != nullptr; }
    template <class K2>
        requires Table::kTransparent
    [[nodiscard]] bool contains(const K2& key) const {
        return table_.find_slot(key) != nullptr;
    }

    [[nodiscard]] size_type count(const K& key) const { return contains(key) ? 1 : 0; }
    template <class K2>
        requires Table::kTransparent
    [[nodiscard]] size_type count(const K2& key) const {
        return contains(key) ? 1 : 0;
    }

    // --- Insertion ----------------------------------------------------------------------------

    std::pair<const_iterator, bool> insert(const K& key) { return insert_key(key); }
    std::pair<const_iterator, bool> insert(K&& key) { return insert_key(std::move(key)); }
    // Constructs K from `key` only if no equal key is present.
    template <class K2>
        requires Table::kTransparent && (!std::is_same_v<std::remove_cvref_t<K2>, K>) &&
                 std::constructible_from<K, K2&&>
    std::pair<const_iterator, bool> insert(K2&& key) {
        return insert_key(std::forward<K2>(key));
    }
    template <class InputIt>
    void insert(InputIt first, InputIt last) {
        for (; first != last; ++first) {
            insert(*first);
        }
    }
    void insert(std::initializer_list<K> values) { insert(values.begin(), values.end()); }

    // Constructs a K from `args` and inserts it unless an equal key is present.
    template <class... Args>
    std::pair<const_iterator, bool> emplace(Args&&... args) {
        return insert_key(K(std::forward<Args>(args)...));
    }

    // --- Erasure ------------------------------------------------------------------------------

    size_type erase(const K& key) { return table_.erase_key(key); }
    template <class K2>
        requires Table::kTransparent && (!std::is_convertible_v<K2, const_iterator>)
    size_type erase(const K2& key) {
        return table_.erase_key(key);
    }
    void erase(const_iterator pos) noexcept { table_.erase_slot(Table::slot_of(pos)); }

    // Erases every element for which pred(const K&) is true; returns how many.
    template <class Predicate>
    friend size_type erase_if(HashSet& set, Predicate pred) {
        return set.table_.erase_if(pred);
    }

    void clear() noexcept { table_.clear(); }

    void swap(HashSet& other) noexcept { table_.swap(other.table_); }
    friend void swap(HashSet& a, HashSet& b) noexcept { a.swap(b); }

    [[nodiscard]] hasher hash_function() const { return table_.hasher(); }
    [[nodiscard]] key_equal key_eq() const { return table_.key_equal(); }

    [[nodiscard]] friend bool operator==(const HashSet& a, const HashSet& b) {
        if (a.size() != b.size()) {
            return false;
        }
        return std::ranges::all_of(a, [&b](const K& key) { return b.contains(key); });
    }

private:
    explicit HashSet(Table&& table) noexcept : table_(std::move(table)) {}

    template <class KArg>
    std::pair<const_iterator, bool> insert_key(KArg&& key) {
        const auto [it, inserted] = table_.find_or_construct(
            key, [&](K* slot) { std::construct_at(slot, std::forward<KArg>(key)); });
        return {it, inserted};
    }

    Table table_;
};

} // namespace degitx
