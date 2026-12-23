#include <degitx/core/array.hpp>
#include <degitx/core/utf8.hpp>
#include <degitx/json/parse.hpp>

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <format>
#include <iterator>
#include <limits>
#include <memory_resource>
#include <string>
#include <utility>
#include <vector>

namespace degitx::json {

namespace detail {

// Builds containers in place: the parser allocates the node first and moves the collected
// elements or members straight into it.
struct DomAccess {
    // A value that owns `node`, allocated from `alloc`'s resource.
    template <class Node>
    static Value adopt(Node* node, const Value::allocator_type& alloc) noexcept {
        Value value(alloc);
        if constexpr (std::same_as<Node, Object>) {
            value.payload_.object = node;
            value.header_.set_kind(Kind::object);
        } else {
            value.payload_.array = node;
            value.header_.set_kind(Kind::array);
        }
        return value;
    }
    static std::pmr::vector<Member>& members(Object& object) noexcept { return object.members_; }
    static KeyIndex& index(Object& object) noexcept { return object.index_; }
};

} // namespace detail

namespace {

using detail::KeyIndex;

// Builds a Value from parse events.
//
// The elements and members of all open containers collect on two stacks and move into an
// exactly sized Array / Object when theirs closes: one allocation per container instead of one
// per growth step, no spare capacity, and small documents build without touching the heap for
// the stacks. Duplicate keys are caught as they arrive, by scanning the open object's members
// and, past Object::kIndexThreshold of them, with a hash index the finished object then keeps.
class DomBuilder {
public:
    DomBuilder(DuplicateKeys duplicates, const Value::allocator_type& alloc)
        : alloc_(alloc), root_(alloc), duplicates_(duplicates) {}
    DomBuilder(const DomBuilder&) = delete;
    DomBuilder& operator=(const DomBuilder&) = delete;
    DomBuilder(DomBuilder&&) = delete;
    DomBuilder& operator=(DomBuilder&&) = delete;
    ~DomBuilder() {
        for (KeyIndex& index : indexes_) { // objects left open by an error
            index.release(alloc_.resource());
        }
    }

    bool on_null() { return scalar(nullptr); }
    bool on_bool(bool value) { return scalar(value); }
    bool on_int64(std::int64_t value) { return scalar(value); }
    bool on_uint64(std::uint64_t value) { return scalar(value); }
    bool on_double(double value) { return scalar(value); }
    bool on_string(std::string_view value) { return scalar(value); }

    bool on_key(std::string_view key_view) {
        if (skipping_) {
            return true;
        }
        // Rebuilt from its two scalars: MSVC copies a view with one 16-byte load, which stalls
        // right after the caller's two 8-byte stores.
        const char* const key_data = key_view.data();
        const std::size_t key_size = key_view.size();
        const std::string_view key(key_data, key_size);
        Frame& frame = frames_.back();
        const std::size_t count = members_.size() - frame.start;
        std::uint32_t hash = 0;
        KeyIndex::Probe probe{.slot = 0, .position = KeyIndex::kAbsent};
        if (frame.index == kNoIndex) {
            for (std::size_t i = 0; i < count; ++i) {
                if (detail::same_key(members_[frame.start + i].key(), key)) {
                    probe.position = i;
                    break;
                }
            }
        } else {
            hash = KeyIndex::hash(key);
            probe = indexes_[frame.index].find(hash, [this, &frame, &key](std::size_t position) {
                return detail::same_key(members_[frame.start + position].key(), key);
            });
        }
        if (probe.position != KeyIndex::kAbsent) {
            return on_duplicate(key, frame, probe.position);
        }
        if (count >= kMaxMembers) {
            reason_ = "an object with too many members";
            return false;
        }

        grow(members_);
        members_.emplace_back(key, alloc_);
        frame.target = static_cast<std::uint32_t>(count);
        if (frame.index != kNoIndex) {
            KeyIndex& index = indexes_[frame.index];
            if (index.fits(count + 1)) {
                index.insert(probe.slot, count, hash);
            } else {
                index.grow(alloc_.resource());
                index.place(count, hash);
            }
        } else if (count + 1 > Object::kIndexThreshold) {
            frame.index = static_cast<std::uint32_t>(indexes_.size());
            indexes_.emplace_back().build(
                count + 1,
                [this, &frame](std::size_t position) -> std::string_view {
                    return members_[frame.start + position].key();
                },
                alloc_.resource());
        }
        return true;
    }

    bool on_begin_object() { return begin(members_.size(), false); }
    bool on_begin_array() { return begin(values_.size(), true); }

    bool on_end_object() {
        if (skipping_) {
            return end_skipped();
        }
        const Frame frame = frames_.back();
        auto* object = alloc_.new_object<Object>();
        Value value = detail::DomAccess::adopt(object, alloc_); // owns the node from here
        auto* const first = members_.begin() + static_cast<std::ptrdiff_t>(frame.start);
        detail::DomAccess::members(*object).assign(std::make_move_iterator(first),
                                                   std::make_move_iterator(members_.end()));
        if (frame.index != kNoIndex) {
            // The innermost open object with an index is this one.
            detail::DomAccess::index(*object) = std::move(indexes_.back());
            indexes_.pop_back();
        }
        frames_.pop_back();
        members_.erase(first, members_.end());
        place(std::move(value));
        return true;
    }

    bool on_end_array() {
        if (skipping_) {
            return end_skipped();
        }
        const std::size_t start = frames_.back().start;
        frames_.pop_back();
        auto* array = alloc_.new_object<Array>();
        Value value = detail::DomAccess::adopt(array, alloc_); // owns the node from here
        auto* const first = values_.begin() + static_cast<std::ptrdiff_t>(start);
        array->assign(std::make_move_iterator(first), std::make_move_iterator(values_.end()));
        values_.erase(first, values_.end());
        place(std::move(value));
        return true;
    }

    [[nodiscard]] std::string_view stop_reason() const noexcept { return reason_; }

    [[nodiscard]] Value take() { return std::move(root_); }

private:
    static constexpr std::uint32_t kNoIndex = (std::numeric_limits<std::uint32_t>::max)();
    // Members of one object, and entries on either stack when a container opens: positions
    // are 32-bit (an Object's limit too), which keeps a frame at 16 bytes.
    static constexpr std::size_t kMaxMembers = kNoIndex - 1;

    struct Frame {
        std::uint32_t start;  // first element in values_ (arrays) or member in members_ (objects)
        std::uint32_t target; // objects: the member the next value goes to, counted from start
        std::uint32_t index;  // objects: their KeyIndex in indexes_, or kNoIndex
        bool array;
    };

    bool begin(std::size_t start, bool array) {
        if (skipping_) {
            ++skip_depth_;
            return true;
        }
        if (start > kMaxMembers) {
            reason_ = "a document with too many values";
            return false;
        }
        grow(frames_);
        frames_.push_back(Frame{.start = static_cast<std::uint32_t>(start),
                                .target = 0,
                                .index = kNoIndex,
                                .array = array});
        return true;
    }

    // The stacks grow fourfold: deep or wide documents move their contents fewer times.
    template <class Stack>
    static void grow(Stack& stack) {
        if (stack.size() == stack.capacity()) {
            stack.reserve(stack.capacity() * 4);
        }
    }

    bool on_duplicate(std::string_view key, Frame& frame, std::size_t existing) {
        switch (duplicates_) {
        case DuplicateKeys::error:
            reason_ = std::format("duplicate key \"{}\"", utf8_truncate(key, 64));
            return false;
        case DuplicateKeys::keep_first:
            skipping_ = true; // parse the value, keep nothing
            return true;
        case DuplicateKeys::keep_last:
            members_[frame.start + existing].value() = Value(alloc_);
            frame.target = static_cast<std::uint32_t>(existing);
            return true;
        }
        return false;
    }

    template <class T>
    bool scalar(const T& value) {
        if (skipping_) {
            skipping_ = skip_depth_ != 0;
            return true;
        }
        place(Value(value, alloc_));
        return true;
    }

    bool end_skipped() {
        --skip_depth_;
        skipping_ = skip_depth_ != 0;
        return true;
    }

    void place(Value&& value) {
        if (frames_.empty()) {
            root_ = std::move(value);
            return;
        }
        const Frame& frame = frames_.back();
        if (frame.array) {
            grow(values_);
            values_.push_back(std::move(value));
        } else {
            members_[std::size_t{frame.start} + frame.target].value() = std::move(value);
        }
    }

    Value::allocator_type alloc_;
    Value root_;
    degitx::Array<Frame, 32> frames_;
    degitx::Array<Value, 32> values_;    // elements of the open arrays
    degitx::Array<Member, 16> members_;  // members of the open objects
    degitx::Array<KeyIndex, 4> indexes_; // hash indexes of the open objects that have one
    DuplicateKeys duplicates_;
    bool skipping_ = false; // inside the value of a dropped duplicate key
    std::size_t skip_depth_ = 0;
    std::string reason_;
};

static_assert(Handler<DomBuilder>);

} // namespace

Result<Value> parse(std::string_view text, const ParseOptions& options,
                    const Value::allocator_type& alloc) {
    DomBuilder builder(options.duplicate_keys, alloc);
    DEGITX_TRY(parse_sax(text, builder, options));
    return builder.take();
}

} // namespace degitx::json
