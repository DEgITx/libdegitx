#pragma once

// IntervalSet<T>: a set of integers kept as disjoint half-open intervals [begin, end).
//
// "Which parts have arrived": the byte ranges of a stream received out of order, the packet
// numbers a peer acknowledged, the pieces of a file already on disk. Inserting [0, 100) and then
// [100, 200) leaves one interval [0, 200); erasing [50, 60) from it leaves two. The questions it
// answers are the ones such code asks: is this range covered, what is missing in [begin, end),
// where does the first gap start, how much is covered in all.
//
// The intervals are a sorted vector, merged on insert (overlapping or touching ones become one):
// in practice there is one interval per hole, few of them, so a vector beats a tree. Lookups are
// O(log n); insert and erase are O(log n) plus the elements moved in the vector.
//
// Intervals with begin > end are a precondition violation (DEGITX_ASSERT); an empty interval
// (begin == end) is ignored. T is an integer type; because intervals are half-open, the maximum
// value of T itself can never be in the set. Not thread-safe.
//
// Alloc supplies the memory of the vector (ResourceAllocator, for one of a memory resource). It is
// touched only when the number of intervals passes capacity(): reserve(n) keeps a set of up to n
// intervals off the heap.

#include <degitx/core/assert.hpp>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <memory>
#include <optional>
#include <type_traits>
#include <vector>

namespace degitx {

template <std::integral T>
struct Interval {
    T begin{};
    T end{};

    [[nodiscard]] constexpr T length() const noexcept { return static_cast<T>(end - begin); }
    [[nodiscard]] constexpr bool contains(T value) const noexcept {
        return begin <= value && value < end;
    }
    [[nodiscard]] friend constexpr bool operator==(const Interval&, const Interval&) = default;
};

template <std::integral T, class Alloc = std::allocator<Interval<T>>>
class IntervalSet {
    using Intervals = std::vector<Interval<T>, Alloc>;

public:
    using value_type = Interval<T>;
    using allocator_type = Alloc;
    using size_type = std::size_t;
    using const_iterator = typename Intervals::const_iterator;
    using iterator = const_iterator;

    IntervalSet() noexcept(std::is_nothrow_default_constructible_v<Alloc>) = default;
    explicit IntervalSet(const Alloc& allocator) noexcept : intervals_(allocator) {}

    [[nodiscard]] Alloc get_allocator() const noexcept { return intervals_.get_allocator(); }

    // --- Intervals, lowest first ------------------------------------------------------------

    [[nodiscard]] const_iterator begin() const noexcept { return intervals_.begin(); }
    [[nodiscard]] const_iterator end() const noexcept { return intervals_.end(); }
    // Whether no value is in the set.
    [[nodiscard]] bool empty() const noexcept { return intervals_.empty(); }
    // The number of disjoint intervals (not of values: see covered()).
    [[nodiscard]] size_type size() const noexcept { return intervals_.size(); }
    [[nodiscard]] const Interval<T>& front() const noexcept {
        DEGITX_ASSERT(!empty());
        return intervals_.front();
    }
    [[nodiscard]] const Interval<T>& back() const noexcept {
        DEGITX_ASSERT(!empty());
        return intervals_.back();
    }
    // How many values are in the set. Disjoint lengths cannot sum past the range of T.
    [[nodiscard]] T covered() const noexcept { return covered_; }

    // How many intervals fit without an allocation.
    [[nodiscard]] size_type capacity() const noexcept { return intervals_.capacity(); }
    void reserve(size_type intervals) { intervals_.reserve(intervals); }

    // Keeps the memory.
    void clear() noexcept {
        intervals_.clear();
        covered_ = T{};
    }

    // --- Modifiers --------------------------------------------------------------------------

    // Adds [begin, end); returns how many of its values were not in the set before.
    T insert(T begin, T end) {
        DEGITX_ASSERT(begin <= end);
        if (begin == end) {
            return T{};
        }
        // Intervals that overlap or touch [begin, end): end >= begin and begin <= end.
        const auto first = std::lower_bound(
            intervals_.begin(), intervals_.end(), begin,
            [](const Interval<T>& interval, T value) { return interval.end < value; });
        const auto last = std::upper_bound(
            first, intervals_.end(), end,
            [](T value, const Interval<T>& interval) { return value < interval.begin; });
        if (first == last) {
            intervals_.insert(first, Interval<T>{begin, end});
            covered_ = static_cast<T>(covered_ + (end - begin));
            return static_cast<T>(end - begin);
        }
        T absorbed{};
        for (auto it = first; it != last; ++it) {
            absorbed = static_cast<T>(absorbed + it->length());
        }
        const Interval<T> merged{(std::min)(begin, first->begin),
                                 (std::max)(end, std::prev(last)->end)};
        const auto added = static_cast<T>(merged.length() - absorbed);
        *first = merged;
        intervals_.erase(std::next(first), last);
        covered_ = static_cast<T>(covered_ + added);
        return added;
    }

    // Removes [begin, end); returns how many of its values were in the set.
    T erase(T begin, T end) {
        DEGITX_ASSERT(begin <= end);
        if (begin == end) {
            return T{};
        }
        // Intervals that overlap [begin, end): end > begin and begin < end.
        const auto first = std::upper_bound(
            intervals_.begin(), intervals_.end(), begin,
            [](T value, const Interval<T>& interval) { return value < interval.end; });
        const auto last = std::lower_bound(
            first, intervals_.end(), end,
            [](const Interval<T>& interval, T value) { return interval.begin < value; });
        if (first == last) {
            return T{};
        }
        T removed{};
        for (auto it = first; it != last; ++it) {
            removed =
                static_cast<T>(removed + ((std::min)(it->end, end) - (std::max)(it->begin, begin)));
        }
        const bool keep_left = first->begin < begin;
        const bool keep_right = std::prev(last)->end > end;
        const Interval<T> left{first->begin, begin};
        const Interval<T> right{end, std::prev(last)->end};
        auto out = first;
        if (keep_left) {
            *out++ = left;
        }
        if (keep_right) {
            if (out == last) { // one interval split in two: the only case that grows the vector
                intervals_.insert(out, right);
                covered_ = static_cast<T>(covered_ - removed);
                return removed;
            }
            *out++ = right;
        }
        intervals_.erase(out, last);
        covered_ = static_cast<T>(covered_ - removed);
        return removed;
    }

    // Removes the `count` lowest values of one interval of this set, all of it at most: erase() for
    // a caller who has found the interval already.
    void erase_front(const_iterator interval, T count) {
        const auto index = static_cast<size_type>(interval - intervals_.cbegin());
        DEGITX_ASSERT(index < size() && count >= T{} && count <= interval->length());
        Interval<T>& target = intervals_[index];
        target.begin = static_cast<T>(target.begin + count);
        covered_ = static_cast<T>(covered_ - count);
        if (target.begin == target.end) {
            intervals_.erase(interval);
        }
    }

    // --- Queries ----------------------------------------------------------------------------

    [[nodiscard]] bool contains(T value) const noexcept {
        const auto it = first_ending_after(value);
        return it != intervals_.end() && it->begin <= value;
    }

    // Whether every value of [begin, end) is in the set (true for an empty range).
    [[nodiscard]] bool contains(T begin, T end) const noexcept {
        DEGITX_ASSERT(begin <= end);
        if (begin == end) {
            return true;
        }
        const auto it = first_ending_after(begin);
        return it != intervals_.end() && it->begin <= begin && end <= it->end;
    }

    // Whether some value of [begin, end) is in the set.
    [[nodiscard]] bool intersects(T begin, T end) const noexcept {
        DEGITX_ASSERT(begin <= end);
        if (begin == end) {
            return false;
        }
        const auto it = first_ending_after(begin);
        return it != intervals_.end() && it->begin < end;
    }

    // The interval that holds `value`, if any.
    [[nodiscard]] std::optional<Interval<T>> find(T value) const noexcept {
        const auto it = first_ending_after(value);
        if (it != intervals_.end() && it->begin <= value) {
            return *it;
        }
        return std::nullopt;
    }

    // The smallest value at or after `from` that is not in the set: "the next byte I need".
    // Always exists, because the maximum of T is never in the set.
    [[nodiscard]] T first_missing(T from) const noexcept {
        const auto it = first_ending_after(from);
        return it != intervals_.end() && it->begin <= from ? it->end : from;
    }

    // Calls fn(gap_begin, gap_end) for every part of [begin, end) that is not in the set,
    // lowest first.
    template <class Fn>
    void for_each_gap(T begin, T end, Fn fn) const {
        DEGITX_ASSERT(begin <= end);
        for (auto it = first_ending_after(begin); begin < end && it != intervals_.end(); ++it) {
            if (it->begin >= end) {
                break;
            }
            if (it->begin > begin) {
                fn(begin, it->begin);
            }
            begin = (std::max)(begin, it->end);
        }
        if (begin < end) {
            fn(begin, end);
        }
    }

    // The parts of [begin, end) that are not in the set, lowest first.
    [[nodiscard]] std::vector<Interval<T>> gaps(T begin, T end) const {
        std::vector<Interval<T>> out;
        for_each_gap(begin, end, [&out](T b, T e) { out.push_back(Interval<T>{b, e}); });
        return out;
    }

    [[nodiscard]] friend bool operator==(const IntervalSet& a, const IntervalSet& b) noexcept {
        return a.intervals_ == b.intervals_;
    }

private:
    // The first interval whose end lies after `value`: the only one that can hold it.
    [[nodiscard]] const_iterator first_ending_after(T value) const noexcept {
        return std::upper_bound(intervals_.begin(), intervals_.end(), value,
                                [](T v, const Interval<T>& interval) { return v < interval.end; });
    }

    Intervals intervals_;
    T covered_{};
};

} // namespace degitx
