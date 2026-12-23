#pragma once

// HashMap<K, V>: an open-addressing hash map (control bytes in groups of 16, the "Swiss table"
// layout; ADR 0022), for maps on hot paths where std::unordered_map's node per element and
// pointer chase per probe cost more than the work: peer and connection tables, caches, indexes.
//
// The API follows std::unordered_map, with these differences:
//   - Elements live in the table itself: an insertion that rebuilds the table moves them and
//     invalidates every iterator, pointer and reference. That may happen below the reserved size
//     too, when erased slots have to be cleaned out. Erase invalidates only the erased one.
//   - No implicit copies: clone() copies (ADR 0025).
//   - After reserve(n), inserts and erases that keep size() within n never allocate, however many
//     there are. This needs a key and a value whose moves are noexcept and a hasher that
//     is; with others, cleaning out goes through a new block.
//   - Alloc (std::allocator<std::pair<const K, V>> by default) supplies memory only and moves with
//     the map: PmrAllocator for a memory resource, as in Array.
//   - erase(iterator) returns nothing (finding the next element is work most callers do not
//     need); erase while iterating with `map.erase(it++)`, or use erase_if(map, pred).
//   - With a transparent hasher and equality (the default for string keys: degitx::Hash and
//     std::equal_to<>), find/contains/count/erase take any comparable key, and try_emplace /
//     operator[] construct the key only when it is inserted: map["text"] or
//     map.try_emplace(std::string_view(...)) allocate no string for a key that is present.
//   - emplace(key, args...) is try_emplace(key, args...): nothing is constructed when the key is
//     present. get(key) returns a pointer to the value or null, instead of at() throwing.
//   - No bucket interface and no node handles. Size overflow is a checked failure. Iteration
//     order is unspecified and changes when the table is rebuilt.
//
// Hashing: a hasher that declares `is_avalanching` (degitx::Hash does) is used as is; any other
// (std::hash, which is the identity for integers in libstdc++) is mixed with hash_mix first.
// Insert and rebuild give the strong exception guarantee (elements move during a rebuild only if
// that cannot throw, else they are copied). Not thread-safe.

#include <degitx/core/assert.hpp>
#include <degitx/core/detail/hash_table.hpp>
#include <degitx/core/hash.hpp>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <tuple>
#include <type_traits>
#include <utility>

namespace degitx {

template <class K, class V, class Hasher = Hash<K>, class KeyEqual = std::equal_to<>,
          class Alloc = std::allocator<std::pair<const K, V>>>
class HashMap {
    using Table =
        detail::hash_table::Table<detail::hash_table::MapPolicy<K, V>, Hasher, KeyEqual, Alloc>;

public:
    using key_type = K;
    using mapped_type = V;
    using value_type = std::pair<const K, V>;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using hasher = Hasher;
    using key_equal = KeyEqual;
    using allocator_type = Alloc;
    using reference = value_type&;
    using const_reference = const value_type&;
    using iterator = typename Table::iterator;
    using const_iterator = typename Table::const_iterator;

    HashMap() noexcept(std::is_nothrow_default_constructible_v<Alloc> &&
                       std::is_nothrow_constructible_v<Table, const Alloc&>)
        : HashMap(Alloc()) {}
    explicit HashMap(const Alloc& allocator) noexcept(
        std::is_nothrow_constructible_v<Table, const Alloc&>)
        : table_(allocator) {}
    explicit HashMap(size_type expected_size, const Alloc& allocator = Alloc())
        : HashMap(allocator) {
        table_.reserve(expected_size);
    }
    HashMap(size_type expected_size, const Hasher& hash, const KeyEqual& equal = KeyEqual(),
            const Alloc& allocator = Alloc())
        : table_(hash, equal, allocator) {
        table_.reserve(expected_size);
    }
    HashMap(std::initializer_list<value_type> values, const Alloc& allocator = Alloc())
        : HashMap(allocator) {
        insert(values.begin(), values.end());
    }
    template <std::input_iterator InputIt>
    HashMap(InputIt first, InputIt last, const Alloc& allocator = Alloc()) : HashMap(allocator) {
        insert(first, last);
    }

    HashMap(const HashMap&) = delete; // clone() copies
    HashMap& operator=(const HashMap&) = delete;
    // By pointer, never element by element; the source is left empty.
    HashMap(HashMap&&) noexcept = default;
    HashMap& operator=(HashMap&&) noexcept = default;
    ~HashMap() = default;

    // A copy with the same capacity, from the allocator of this map or from `allocator`.
    [[nodiscard]] HashMap clone() const { return clone(table_.allocator()); }
    [[nodiscard]] HashMap clone(const Alloc& allocator) const {
        return HashMap(Table(table_, allocator));
    }

    [[nodiscard]] Alloc get_allocator() const noexcept { return table_.allocator(); }

    // --- Iteration ----------------------------------------------------------------------------

    [[nodiscard]] iterator begin() noexcept { return table_.begin(); }
    [[nodiscard]] const_iterator begin() const noexcept { return table_.begin(); }
    [[nodiscard]] const_iterator cbegin() const noexcept { return table_.begin(); }
    [[nodiscard]] iterator end() noexcept { return table_.end(); }
    [[nodiscard]] const_iterator end() const noexcept { return table_.end(); }
    [[nodiscard]] const_iterator cend() const noexcept { return table_.end(); }

    // --- Capacity -----------------------------------------------------------------------------

    [[nodiscard]] bool empty() const noexcept { return table_.empty(); }
    [[nodiscard]] size_type size() const noexcept { return table_.size(); }
    // Slots: a power of two (or 0), of which up to 7/8 hold elements.
    [[nodiscard]] size_type capacity() const noexcept { return table_.capacity(); }
    [[nodiscard]] static constexpr size_type max_size() noexcept { return Table::max_size(); }
    // Makes room for `count` elements in total (see the header comment).
    void reserve(size_type count) { table_.reserve(count); }
    void shrink_to_fit() { table_.shrink_to_fit(); }

    // --- Lookup -------------------------------------------------------------------------------

    [[nodiscard]] iterator find(const K& key) { return table_.find(key); }
    [[nodiscard]] const_iterator find(const K& key) const { return table_.find(key); }
    template <class K2>
        requires Table::kTransparent
    [[nodiscard]] iterator find(const K2& key) {
        return table_.find(key);
    }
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

    // The value of `key`, or null.
    [[nodiscard]] V* get(const K& key) { return table_.find_as(key, ValueOf{}); }
    [[nodiscard]] const V* get(const K& key) const { return table_.find_as(key, ValueOf{}); }
    template <class K2>
        requires Table::kTransparent
    [[nodiscard]] V* get(const K2& key) {
        return table_.find_as(key, ValueOf{});
    }
    template <class K2>
        requires Table::kTransparent
    [[nodiscard]] const V* get(const K2& key) const {
        return table_.find_as(key, ValueOf{});
    }

    // --- Insertion ----------------------------------------------------------------------------

    // Inserts {key, V(args...)} unless `key` is present; nothing is constructed if it is.
    template <class... Args>
    std::pair<iterator, bool> try_emplace(const K& key, Args&&... args) {
        return emplace_key(key, std::forward<Args>(args)...);
    }
    template <class... Args>
    std::pair<iterator, bool> try_emplace(K&& key, Args&&... args) {
        return emplace_key(std::move(key), std::forward<Args>(args)...);
    }
    template <class K2, class... Args>
        requires Table::kTransparent && (!std::is_same_v<std::remove_cvref_t<K2>, K>) &&
                 std::constructible_from<K, K2&&>
    std::pair<iterator, bool> try_emplace(K2&& key, Args&&... args) {
        return emplace_key(std::forward<K2>(key), std::forward<Args>(args)...);
    }

    // Same as try_emplace (see the header comment).
    template <class K2, class... Args>
        requires std::constructible_from<K, K2&&>
    std::pair<iterator, bool> emplace(K2&& key, Args&&... args) {
        if constexpr (Table::kTransparent || std::is_same_v<std::remove_cvref_t<K2>, K>) {
            return emplace_key(std::forward<K2>(key), std::forward<Args>(args)...);
        } else {
            return emplace_key(K(std::forward<K2>(key)), std::forward<Args>(args)...);
        }
    }

    std::pair<iterator, bool> insert(const value_type& value) {
        return emplace_key(value.first, value.second);
    }
    // The key is const in value_type: it is copied, only the mapped value moves.
    // NOLINTNEXTLINE(cppcoreguidelines-rvalue-reference-param-not-moved)
    std::pair<iterator, bool> insert(value_type&& value) {
        return emplace_key(value.first, std::move(value.second));
    }
    template <class P>
        requires(!std::is_same_v<std::remove_cvref_t<P>, value_type>) &&
                std::constructible_from<value_type, P&&>
    std::pair<iterator, bool> insert(P&& pair) {
        return emplace(std::get<0>(std::forward<P>(pair)), std::get<1>(std::forward<P>(pair)));
    }
    template <class InputIt>
    void insert(InputIt first, InputIt last) {
        for (; first != last; ++first) {
            insert(*first);
        }
    }
    void insert(std::initializer_list<value_type> values) { insert(values.begin(), values.end()); }

    // Inserts {key, value}, or assigns `value` to the present key.
    template <class K2, class V2>
        requires std::constructible_from<K, K2&&>
    std::pair<iterator, bool> insert_or_assign(K2&& key, V2&& value) {
        auto result = emplace(std::forward<K2>(key), std::forward<V2>(value));
        if (!result.second) {
            // emplace() used `value` only if it inserted.
            result.first->second = std::forward<V2>(value); // NOLINT(bugprone-use-after-move)
        }
        return result;
    }

    // The value of `key`, value-initialized and inserted first if absent.
    V& operator[](const K& key) { return try_emplace(key).first->second; }
    V& operator[](K&& key) { return try_emplace(std::move(key)).first->second; }
    template <class K2>
        requires Table::kTransparent && (!std::is_same_v<std::remove_cvref_t<K2>, K>) &&
                 std::constructible_from<K, K2&&>
    V& operator[](K2&& key) {
        return try_emplace(std::forward<K2>(key)).first->second;
    }

    // --- Erasure ------------------------------------------------------------------------------

    size_type erase(const K& key) { return table_.erase_key(key); }
    template <class K2>
        requires Table::kTransparent && (!std::is_convertible_v<K2, const_iterator>)
    size_type erase(const K2& key) {
        return table_.erase_key(key);
    }
    // Erases the element at `pos` (an iterator of this map pointing to an element).
    void erase(const_iterator pos) noexcept { table_.erase_slot(Table::slot_of(pos)); }
    void erase(iterator pos) noexcept { erase(const_iterator(pos)); }

    // Erases every element for which pred(const value_type&) is true; returns how many.
    template <class Predicate>
    friend size_type erase_if(HashMap& map, Predicate pred) {
        return map.table_.erase_if(pred);
    }

    void clear() noexcept { table_.clear(); }

    void swap(HashMap& other) noexcept { table_.swap(other.table_); }
    friend void swap(HashMap& a, HashMap& b) noexcept { a.swap(b); }

    [[nodiscard]] hasher hash_function() const { return table_.hasher(); }
    [[nodiscard]] key_equal key_eq() const { return table_.key_equal(); }

    [[nodiscard]] friend bool operator==(const HashMap& a, const HashMap& b)
        requires std::equality_comparable<V>
    {
        if (a.size() != b.size()) {
            return false;
        }
        return std::ranges::all_of(a, [&b](const value_type& element) {
            const V* other = b.get(element.first);
            return other != nullptr && *other == element.second;
        });
    }

private:
    explicit HashMap(Table&& table) noexcept : table_(std::move(table)) {}

    template <class KArg, class... Args>
    std::pair<iterator, bool> emplace_key(KArg&& key, Args&&... args) {
        return table_.find_or_construct(key, [&](value_type* slot) {
            std::construct_at(slot, std::piecewise_construct,
                              std::forward_as_tuple(std::forward<KArg>(key)),
                              std::forward_as_tuple(std::forward<Args>(args)...));
        });
    }

    struct ValueOf {
        [[nodiscard]] V* operator()(value_type& element) const noexcept {
            return std::addressof(element.second);
        }
    };

    Table table_;
};

} // namespace degitx
