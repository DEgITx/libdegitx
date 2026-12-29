#include <degitx/core/assert.hpp>
#include <degitx/core/compiler.hpp>
#include <degitx/core/cpu_relax.hpp>
#include <degitx/core/detail/immortal.hpp>
#include <degitx/core/detail/text.hpp>
#include <degitx/core/detail/uninitialized.hpp>
#include <degitx/core/mpmc_queue.hpp>
#include <degitx/core/pmr_allocator.hpp>
#include <degitx/core/scope_exit.hpp>
#include <degitx/core/time.hpp>
#include <degitx/log/logger.hpp>
#include <degitx/sys/thread.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <format>
#include <iterator>
#include <limits>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace degitx::log {
namespace {

DEGITX_LOG_CATEGORY(kLogSelf, "degitx.log");
DEGITX_LOG_CATEGORY(kLogAssert, "degitx.assert");

// Per-thread state; all trivially destructible, so logging works in thread-exit destructors.
// NOLINTBEGIN(cppcoreguidelines-avoid-non-const-global-variables): per-thread by nature
thread_local bool t_delivering = false; // inside sink calls, holding the delivery lock
thread_local bool t_worker = false;     // the asynchronous delivery thread
thread_local std::uint64_t t_thread_id = 0;
// NOLINTEND(cppcoreguidelines-avoid-non-const-global-variables)

[[nodiscard]] std::uint64_t this_thread_id() noexcept {
    if (t_thread_id == 0) {
        t_thread_id = sys::current_thread_id();
    }
    return t_thread_id;
}

// Marks the calling thread as delivering while it holds the delivery lock.
class DeliveringScope {
public:
    DeliveringScope() noexcept { t_delivering = true; }
    DeliveringScope(const DeliveringScope&) = delete;
    DeliveringScope& operator=(const DeliveringScope&) = delete;
    DeliveringScope(DeliveringScope&&) = delete;
    DeliveringScope& operator=(DeliveringScope&&) = delete;
    ~DeliveringScope() { t_delivering = false; }
};

// Statements format into a buffer of this size on the stack, and the asynchronous queue keeps
// blocks of it for the messages its slots cannot hold: up to here, logging does not allocate.
constexpr std::size_t kMessageBufferSize = 1024;

// The blocks for messages longer than a queue slot holds, allocated once with the queue. The free
// ones are a stack: the block used last is the one still in the cache. Not an MpmcQueue, which
// reports itself full while another thread is in the middle of taking an element: a block that
// could not be given back would be lost.
class LongMessages {
public:
    LongMessages(std::size_t count, std::pmr::memory_resource* memory)
        : text_(count * kMessageBufferSize, memory), next_(count, memory) {
        for (std::size_t i = 0; i < count; ++i) {
            std::construct_at(next_.data() + i);
            push(static_cast<std::uint32_t>(i));
        }
    }

    // A block, or nullptr when all are in use.
    [[nodiscard]] char* take() noexcept {
        std::uint64_t head = head_.load(std::memory_order_acquire);
        while (true) {
            const auto top = static_cast<std::uint32_t>(head);
            if (top == 0) {
                return nullptr;
            }
            // Another thread may take this block first and give it back on top of a different one:
            // the change count in the upper half of the head fails the exchange then.
            const std::uint32_t below = next_.data()[top - 1].load(std::memory_order_relaxed);
            if (head_.compare_exchange_weak(head, successor(head, below), std::memory_order_acquire,
                                            std::memory_order_acquire)) {
                return text_.data() + (std::size_t{top - 1} * kMessageBufferSize);
            }
        }
    }

    void give_back(const char* block) noexcept {
        push(static_cast<std::uint32_t>(static_cast<std::size_t>(block - text_.data()) /
                                        kMessageBufferSize));
    }

private:
    using Link = std::atomic<std::uint32_t>; // the number of a block plus one; 0 ends the stack

    [[nodiscard]] static std::uint64_t successor(std::uint64_t head, std::uint32_t top) noexcept {
        return (((head >> 32U) + 1) << 32U) | top;
    }

    void push(std::uint32_t block) noexcept {
        std::uint64_t head = head_.load(std::memory_order_relaxed);
        do {
            next_.data()[block].store(static_cast<std::uint32_t>(head), std::memory_order_relaxed);
        } while (!head_.compare_exchange_weak(head, successor(head, block + 1),
                                              std::memory_order_release,
                                              std::memory_order_relaxed));
    }

    degitx::detail::RawBuffer<char, PmrAllocator<char>> text_;
    degitx::detail::RawBuffer<Link, PmrAllocator<Link>> next_;
    std::atomic<std::uint64_t> head_{0};
};

// The text of one long message: a block of LongMessages if one is free and large enough, else heap.
class LongText {
public:
    LongText() noexcept = default;
    LongText(std::size_t size, LongMessages& blocks) noexcept {
        if (size <= kMessageBufferSize) {
            data_ = blocks.take();
        }
        if (data_ != nullptr) {
            blocks_ = &blocks;
        } else {
            data_ = std::make_unique_for_overwrite<char[]>(size).release();
        }
    }
    LongText(LongText&& other) noexcept
        : data_(std::exchange(other.data_, nullptr)),
          blocks_(std::exchange(other.blocks_, nullptr)) {}
    LongText(const LongText&) = delete;
    LongText& operator=(const LongText&) = delete;
    LongText& operator=(LongText&&) = delete;
    ~LongText() {
        if (blocks_ != nullptr) {
            blocks_->give_back(data_);
        } else {
            const std::unique_ptr<char[]> heap(data_);
        }
    }

    [[nodiscard]] char* data() const noexcept { return data_; }

private:
    char* data_ = nullptr;
    LongMessages* blocks_ = nullptr; // null: data_ is from the heap
};

DEGITX_DISABLE_PADDING_WARNING_BEGIN

// An entry of the asynchronous queue, 256 bytes: a record with its message (inline up to
// kInlineSize bytes), or a flush token that tells flush() everything before it was delivered.
class QueuedRecord {
public:
    static constexpr std::size_t kInlineSize = 192;

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): inline_ is filled as far as used
    QueuedRecord(const Record& record, LongMessages& long_messages) noexcept
        : category_(record.category),
          file_(record.file.data()),
          time_(record.time),
          thread_id_(record.thread_id),
          line_(record.line),
          size_(static_cast<std::uint32_t>(record.message.size())),
          file_size_(static_cast<std::uint32_t>(record.file.size())),
          level_(record.level),
          long_text_(record.message.size() > kInlineSize
                         ? LongText(record.message.size(), long_messages)
                         : LongText()) {
        char* const target = long_text_.data() != nullptr ? long_text_.data() : inline_.data();
        if (!record.message.empty()) {
            std::memcpy(target, record.message.data(), record.message.size());
        }
    }

    // A flush token: no category, the ticket in place of the thread id.
    struct FlushToken {
        std::uint64_t ticket = 0;
    };
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): a token has no message
    QueuedRecord(FlushToken token, const LongMessages& /*long_messages*/) noexcept
        : category_(nullptr),
          file_(nullptr),
          thread_id_(token.ticket),
          line_(0),
          size_(0),
          file_size_(0),
          level_(Level::off) {}

    [[nodiscard]] bool is_flush_token() const noexcept { return category_ == nullptr; }
    [[nodiscard]] std::uint64_t ticket() const noexcept { return thread_id_; }

    [[nodiscard]] Record record() const noexcept {
        const char* const data = long_text_.data() != nullptr ? long_text_.data() : inline_.data();
        return Record{
            .level = level_,
            .category = category_,
            .time = time_,
            .thread_id = thread_id_,
            .message = std::string_view(data, size_),
            .file = std::string_view(file_, file_size_),
            .line = line_,
        };
    }

private:
    const Category* category_;
    const char* file_; // __FILE__: a string literal, alive for the whole program
    UtcTime time_;
    std::uint64_t thread_id_;
    std::uint32_t line_;
    std::uint32_t size_;
    std::uint32_t file_size_;
    Level level_;
    LongText long_text_;                   // messages longer than kInlineSize
    std::array<char, kInlineSize> inline_; // not initialized: only size_ bytes are used
};

DEGITX_DISABLE_PADDING_WARNING_END

static_assert(sizeof(QueuedRecord) <= 256);

// What exists while delivery is asynchronous. The queue is destroyed first: its entries give their
// blocks back.
struct AsyncBuffers {
    AsyncBuffers(const AsyncOptions& options, std::pmr::memory_resource* memory)
        : long_messages(options.long_messages, memory), queue(options.queue_capacity, memory) {}

    LongMessages long_messages;
    MpmcQueue<QueuedRecord, PmrAllocator<QueuedRecord>> queue;
};

// cpu_relax() rounds the worker spins for more records before it sleeps (about 2-10 us).
constexpr int kSpinRounds = 256;

// Larger queues are a configuration mistake, not a wish: 16M slots would be 4 GiB.
constexpr std::size_t kMaxQueueCapacity = std::size_t{1} << 22;
constexpr std::size_t kMaxLongMessages = std::size_t{1} << 20;

// How often flush() with a deadline looks whether a sink that is being called has returned.
constexpr std::chrono::milliseconds kLockRetryInterval{1};
constexpr int kLockTries = 1000; // per look, some tens of microseconds

enum class PushResult : std::uint8_t {
    pushed,
    full,
    inactive
};

DEGITX_DISABLE_PADDING_WARNING_BEGIN

// The cache-line groups at the end are padded on purpose.
class Logger { // NOLINT(clang-analyzer-optin.performance.Padding)
public:
    static Logger& instance() noexcept {
        static degitx::detail::Immortal<Logger> logger;
        return *logger;
    }

    // --- sinks -------------------------------------------------------------------------------

    [[nodiscard]] bool has_sinks() const noexcept {
        return has_sinks_.load(std::memory_order_relaxed);
    }

    void add_sink(std::shared_ptr<Sink> sink) {
        DEGITX_CHECK_MSG(!t_delivering, "log::add_sink called from a sink");
        if (sink == nullptr) {
            return;
        }
        const std::lock_guard lock(delivery_);
        if (std::ranges::find(sinks_, sink) == sinks_.end()) {
            sinks_.push_back(std::move(sink));
            has_sinks_.store(true, std::memory_order_relaxed);
        }
    }

    bool remove_sink(const Sink& sink) {
        DEGITX_CHECK_MSG(!t_delivering, "log::remove_sink called from a sink");
        std::shared_ptr<Sink> removed; // released after the lock: its destructor may be slow
        const std::lock_guard lock(delivery_);
        const auto it = std::ranges::find_if(
            sinks_, [&sink](const std::shared_ptr<Sink>& entry) { return entry.get() == &sink; });
        if (it == sinks_.end()) {
            return false;
        }
        removed = std::move(*it);
        sinks_.erase(it);
        has_sinks_.store(!sinks_.empty(), std::memory_order_relaxed);
        return true;
    }

    void clear_sinks() {
        DEGITX_CHECK_MSG(!t_delivering, "log::clear_sinks called from a sink");
        std::vector<std::shared_ptr<Sink>> removed;
        const std::lock_guard lock(delivery_);
        removed.swap(sinks_);
        has_sinks_.store(false, std::memory_order_relaxed);
    }

    // --- logging -----------------------------------------------------------------------------

    void set_spin_rounds(int rounds) noexcept {
        spin_rounds_.store(rounds, std::memory_order_relaxed);
    }

    void note_dropped() noexcept { dropped_.fetch_add(1, std::memory_order_relaxed); }

    [[nodiscard]] std::uint64_t dropped() const noexcept {
        return dropped_.load(std::memory_order_relaxed);
    }

    void submit(const Record& record) noexcept {
        if (async_active_.load(std::memory_order_relaxed)) {
            switch (push(record)) {
            case PushResult::pushed:
                return;
            case PushResult::full:
                note_dropped();
                return;
            case PushResult::inactive:
                break; // stopped meanwhile: deliver synchronously
            }
        }
        // Synchronous. If stop() is switching modes, this waits on the lock until it has
        // delivered the queue, so this thread's queued records still come first.
        const std::lock_guard lock(delivery_);
        const DeliveringScope delivering;
        deliver_locked(record);
        finish_batch_locked();
    }

    // --- flushing ----------------------------------------------------------------------------

    // Waits until records logged before the call are delivered and flushes the sinks; with a
    // deadline, gives up there and returns false. Allocation failure terminates (§6.3).
    // NOLINTNEXTLINE(bugprone-exception-escape)
    bool flush(std::optional<std::chrono::steady_clock::time_point> deadline) noexcept {
        if (t_delivering) {
            return false; // the lock is ours further up the stack; sinks are mid-call
        }
        if (async_active_.load(std::memory_order_acquire) && !t_worker) {
            switch (wait_for_worker(deadline)) {
            case Wait::delivered:
                // The worker has flushed the sinks too. Not taking the lock is what makes this end
                // under load: a busy worker holds it nearly all the time.
                return true;
            case Wait::timed_out:
                return false;
            case Wait::stopped:
                break; // stop() delivers everything while it holds the lock
            }
        }
        std::unique_lock lock(delivery_, std::defer_lock);
        if (!deadline) {
            lock.lock();
        } else if (!lock_until(lock, *deadline)) {
            return false;
        }
        const DeliveringScope delivering;
        finish_batch_locked();
        return true;
    }

    // --- asynchronous delivery ---------------------------------------------------------------

    [[nodiscard]] Status start_async(const AsyncOptions& options) {
        DEGITX_CHECK_MSG(!t_delivering, "log::AsyncLogging started from a sink");
        if (options.queue_capacity == 0 || options.queue_capacity > kMaxQueueCapacity) {
            return Error{Errc::invalid_argument,
                         std::format("log queue capacity {} is not in 1..{}",
                                     options.queue_capacity, kMaxQueueCapacity)};
        }
        if (options.long_messages > kMaxLongMessages) {
            return Error{Errc::invalid_argument,
                         std::format("{} long log messages are more than {}", options.long_messages,
                                     kMaxLongMessages)};
        }
        const std::lock_guard lifecycle(lifecycle_);
        if (async_active_.load(std::memory_order_relaxed)) {
            return Error{Errc::invalid_state, "asynchronous logging is already running"};
        }
        // The analyzer loses track of unique_ptr ownership across this block (a false leak).
        // NOLINTBEGIN(clang-analyzer-cplusplus.NewDeleteLeaks)
        buffers_owner_ = std::make_unique<AsyncBuffers>(
            options, options.memory != nullptr ? options.memory : std::pmr::new_delete_resource());
        // The length of the queue, and the batch being delivered, by which taken_ lags behind.
        flush_reach_.store(batch_limit(*buffers_owner_) + buffers_owner_->queue.capacity(),
                           std::memory_order_relaxed);
        buffers_.store(buffers_owner_.get(), std::memory_order_release);
        stop_requested_.store(false, std::memory_order_relaxed);
        worker_sleeping_.store(false, std::memory_order_relaxed);
        // NOLINTEND(clang-analyzer-cplusplus.NewDeleteLeaks)
        try {
            worker_ = std::thread([this] { worker_main(); });
        } catch (const std::system_error& error) {
            buffers_.store(nullptr, std::memory_order_relaxed);
            buffers_owner_.reset();
            return Error{Errc::resource_exhausted,
                         std::format("starting the log thread: {}", error.what())};
        }
        async_active_.store(true, std::memory_order_seq_cst);
        return {};
    }

    void stop_async() noexcept {
        DEGITX_CHECK_MSG(!t_delivering && !t_worker, "log::AsyncLogging stopped from a sink");
        const std::lock_guard lifecycle(lifecycle_);
        if (!async_active_.load(std::memory_order_relaxed)) {
            return;
        }
        {
            // Holding the delivery lock while switching makes synchronous producers wait until
            // the queue is delivered (per-thread order), and keeps the worker out meanwhile.
            const std::lock_guard lock(delivery_);
            const DeliveringScope delivering;
            async_active_.store(false, std::memory_order_seq_cst);
            // Producers that saw the queue as active finish their (non-blocking) push within
            // nanoseconds; this is the only wait for them, and it happens once per stop.
            while (in_flight_.load(std::memory_order_seq_cst) != 0) {
                std::this_thread::yield();
            }
            const Drained drained = drain_locked(std::numeric_limits<std::size_t>::max());
            finish_batch_locked();
            publish_locked(drained);
        }
        stop_requested_.store(true, std::memory_order_release);
        wake_worker_now();
        worker_.join();
        buffers_.store(nullptr, std::memory_order_relaxed);
        buffers_owner_.reset();
        notify_flush_waiters();
    }

private:
    friend class degitx::detail::Immortal<Logger>;
    Logger() = default;

    // Why wait_for_worker() returned.
    enum class Wait : std::uint8_t {
        delivered,
        stopped,
        timed_out
    };

    // What drain_locked() took from the queue.
    struct Drained {
        std::size_t taken = 0;
        std::uint64_t ticket = 0; // the latest flush token among it; 0: none
    };

    // Not a std::timed_mutex: it is a mutex and a condition variable in MSVC's library, and every
    // synchronous statement would pay for a wait that only a flush with a deadline needs.
    [[nodiscard]] static bool lock_until(std::unique_lock<std::mutex>& lock,
                                         std::chrono::steady_clock::time_point deadline) noexcept {
        while (true) {
            // Many looks in a row: while other threads log all the time, the lock is free only for
            // moments between their statements.
            for (int i = 0; i < kLockTries; ++i) {
                if (lock.try_lock()) {
                    return true;
                }
                cpu_relax();
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(kLockRetryInterval); // a sink is busy, or stuck
        }
    }

    // Pushes a record or a flush token, unless asynchronous delivery is (being) stopped.
    template <class Entry>
    PushResult push(const Entry& entry) noexcept {
        // in_flight_ tells stop() that a producer may be about to use the queue; checking
        // async_active_ again after announcing ourselves closes the race with stop().
        in_flight_.fetch_add(1, std::memory_order_seq_cst);
        if (!async_active_.load(std::memory_order_seq_cst)) {
            in_flight_.fetch_sub(1, std::memory_order_release);
            return PushResult::inactive;
        }
        // NOLINTNEXTLINE(misc-const-correctness): try_emplace modifies the queue
        AsyncBuffers* const buffers = buffers_.load(std::memory_order_acquire);
        const bool pushed = buffers->queue.try_emplace(entry, buffers->long_messages);
        in_flight_.fetch_sub(1, std::memory_order_release);
        if (!pushed) {
            return PushResult::full;
        }
        // Pairs with the fence in worker_main(): either the worker sees this entry before it
        // sleeps, or this sees that it sleeps and wakes it.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (worker_sleeping_.load(std::memory_order_relaxed) &&
            worker_sleeping_.exchange(false, std::memory_order_acq_rel)) {
            wake_worker_now();
        }
        return PushResult::pushed;
    }

    // Ends the worker's current or next wait, whatever it is doing.
    void wake_worker_now() noexcept {
        wake_epoch_.fetch_add(1, std::memory_order_release);
        wake_epoch_.notify_one();
    }

    void worker_main() noexcept {
        t_worker = true;
        sys::set_current_thread_name("degitx-log");
        while (true) {
            drain_batch();
            if (stop_requested_.load(std::memory_order_acquire)) {
                break;
            }
            if (spin_for_more()) {
                continue;
            }
            // Read the epoch first: a producer that takes the sleep flag set below increments
            // the epoch after this read (its acquire exchange synchronizes with the release
            // store), so the wait below cannot miss it. Reading it after the announcement would
            // let a stale producer, whose record the last drain already took, consume the flag
            // with an increment the wait never sees: asleep with the flag cleared, no one would
            // wake the worker again.
            const std::uint32_t epoch = wake_epoch_.load(std::memory_order_acquire);
            // Announce the sleep, then look once more: a producer that pushed before seeing
            // the announcement is caught by this drain; one that pushed after it wakes us.
            worker_sleeping_.store(true, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (drain_batch() != 0 || stop_requested_.load(std::memory_order_acquire)) {
                worker_sleeping_.store(false, std::memory_order_relaxed);
                continue;
            }
            wake_epoch_.wait(epoch, std::memory_order_acquire);
            worker_sleeping_.store(false, std::memory_order_relaxed);
        }
    }

    // Spin-then-sleep: a burst of statements usually continues within microseconds, and catching
    // it here spares every producer a wake-up system call. Bounded (a few microseconds), and
    // only right after a batch: an idle worker sleeps.
    [[nodiscard]] bool spin_for_more() const noexcept {
        const AsyncBuffers* const buffers = buffers_.load(std::memory_order_acquire);
        const int rounds = spin_rounds_.load(std::memory_order_relaxed);
        for (int i = 0; i < rounds; ++i) {
            if (buffers->queue.size_approx() != 0 ||
                stop_requested_.load(std::memory_order_relaxed)) {
                return true;
            }
            cpu_relax();
        }
        return false;
    }

    // The most entries a batch takes: bounded, so sinks are flushed and the lock is released under
    // sustained load.
    [[nodiscard]] static std::size_t batch_limit(const AsyncBuffers& buffers) noexcept {
        return std::max<std::size_t>(buffers.queue.capacity(), 256);
    }

    // Delivers up to one queue's worth of entries; returns how many were taken.
    std::size_t drain_batch() noexcept {
        Drained drained;
        {
            const std::lock_guard lock(delivery_);
            const DeliveringScope delivering;
            const AsyncBuffers* const buffers = buffers_.load(std::memory_order_acquire);
            drained = drain_locked(buffers == nullptr ? 0 : batch_limit(*buffers));
            if (drained.taken != 0) {
                finish_batch_locked();
                publish_locked(drained);
            }
        }
        if (drained.taken != 0) {
            notify_flush_waiters(); // tokens may have passed, or room for one appeared
        }
        return drained.taken;
    }

    Drained drain_locked(std::size_t limit) noexcept {
        AsyncBuffers* const buffers = buffers_.load(std::memory_order_acquire);
        if (buffers == nullptr) {
            return {};
        }
        std::size_t taken = 0;
        std::uint64_t ticket = 0;
        while (taken < limit) {
            const std::optional<QueuedRecord> entry = buffers->queue.try_pop();
            if (!entry) {
                break;
            }
            ++taken;
            if (entry->is_flush_token()) {
                // Tokens of concurrent flushes may pass in any order; each waits for its own
                // number or a later one, which also covers everything before its own token.
                ticket = std::max(ticket, entry->ticket());
            } else {
                deliver_locked(entry->record());
            }
        }
        return {.taken = taken, .ticket = ticket};
    }

    // Tells the waiters of flush() how far delivery got. After finish_batch_locked(): what is
    // published here has also been flushed by the sinks.
    void publish_locked(const Drained& drained) noexcept {
        if (drained.ticket > completed_ticket_.load(std::memory_order_relaxed)) {
            completed_ticket_.store(drained.ticket, std::memory_order_seq_cst);
        }
        taken_.fetch_add(drained.taken, std::memory_order_seq_cst);
    }

    void deliver_locked(const Record& record) noexcept {
        for (const std::shared_ptr<Sink>& sink : sinks_) {
            sink->write(record);
        }
    }

    // Ends a delivery batch: reports drops, then flushes the sinks. Allocation failure
    // terminates (§6.3), and the format string is checked at compile time.
    // NOLINTNEXTLINE(bugprone-exception-escape)
    void finish_batch_locked() noexcept {
        const std::uint64_t dropped = dropped_.load(std::memory_order_relaxed);
        if (dropped != reported_dropped_ && kLogSelf.enabled(Level::warn) && !sinks_.empty()) {
            const std::string message =
                std::format("{} log records dropped (queue full or logged from a sink)",
                            dropped - reported_dropped_);
            deliver_locked(Record{
                .level = Level::warn,
                .category = &kLogSelf,
                .time = utc_now(),
                .thread_id = this_thread_id(),
                .message = message,
                .file = __FILE__,
                .line = __LINE__,
            });
        }
        reported_dropped_ = dropped;
        for (const std::shared_ptr<Sink>& sink : sinks_) {
            sink->flush();
        }
    }

    // Puts a flush token behind everything queued so far and waits until the worker reaches it.
    // Records whose statements returned before this call were pushed before the token, so the
    // queue's FIFO order delivers them first.
    //
    // While the queue is full the token does not fit, and with producers that refill it at once it
    // may never do. But whatever was logged before that is within a queue's length: it is enough to
    // wait until the worker has taken that many entries more.
    [[nodiscard]] Wait
    wait_for_worker(std::optional<std::chrono::steady_clock::time_point> deadline) noexcept {
        const std::uint64_t ticket = next_ticket_.fetch_add(1, std::memory_order_relaxed) + 1;
        flush_waiters_.fetch_add(1, std::memory_order_seq_cst);
        const ScopeExit unregister{
            [this] { flush_waiters_.fetch_sub(1, std::memory_order_relaxed); }};
        bool pushed = false;
        std::optional<std::uint64_t> enough;
        const auto delivered = [&] {
            return (pushed && completed_ticket_.load(std::memory_order_seq_cst) >= ticket) ||
                   (enough && taken_.load(std::memory_order_seq_cst) >= *enough);
        };
        std::unique_lock lock(flush_mutex_);
        while (true) {
            if (!async_active_.load(std::memory_order_seq_cst)) {
                return Wait::stopped;
            }
            if (delivered()) {
                return Wait::delivered;
            }
            if (!pushed) {
                const PushResult result = push(QueuedRecord::FlushToken{ticket});
                if (result == PushResult::inactive) {
                    return Wait::stopped;
                }
                if (result == PushResult::pushed) {
                    pushed = true;
                    continue; // the worker may be done already
                }
                if (!enough) {
                    // Not from the queue itself: stop() may be freeing it by now.
                    enough = taken_.load(std::memory_order_seq_cst) +
                             flush_reach_.load(std::memory_order_relaxed);
                }
            }
            if (!deadline) {
                flush_cv_.wait(lock);
            } else if (flush_cv_.wait_until(lock, *deadline) == std::cv_status::timeout) {
                return delivered() ? Wait::delivered : Wait::timed_out;
            }
        }
    }

    void notify_flush_waiters() noexcept {
        if (flush_waiters_.load(std::memory_order_seq_cst) != 0) {
            // Taking the mutex orders this notification after a waiter's predicate check.
            {
                const std::lock_guard lock(flush_mutex_);
            }
            flush_cv_.notify_all();
        }
    }

    // Fields are grouped by who writes them, each group on its own cache lines: producers read
    // the first group on every statement, and must not share a line with the delivery lock or
    // the worker's state, which change on every batch.

    // Read on every statement; written only by configuration changes.
    alignas(kDestructiveInterferenceSize) std::atomic<bool> has_sinks_{false};
    std::atomic<bool> async_active_{false};
    std::atomic<AsyncBuffers*> buffers_{nullptr};

    // Written by every asynchronous statement.
    alignas(kDestructiveInterferenceSize) std::atomic<std::uint32_t> in_flight_{0};

    // Written by producers only when records are dropped.
    alignas(kDestructiveInterferenceSize) std::atomic<std::uint64_t> dropped_{0};

    // The worker's sleep handshake: written when it sleeps or is woken.
    alignas(kDestructiveInterferenceSize) std::atomic<bool> worker_sleeping_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<std::uint32_t> wake_epoch_{0};
    std::atomic<int> spin_rounds_{kSpinRounds};

    // Delivery: guards sinks_ and reported_dropped_, and serializes all calls into sinks.
    alignas(kDestructiveInterferenceSize) std::mutex delivery_;
    std::vector<std::shared_ptr<Sink>> sinks_;
    std::uint64_t reported_dropped_ = 0;

    // Asynchronous delivery. lifecycle_ serializes start and stop.
    std::mutex lifecycle_;
    std::unique_ptr<AsyncBuffers> buffers_owner_;
    std::thread worker_;

    // flush() waiting for the worker.
    std::mutex flush_mutex_;
    std::condition_variable flush_cv_;
    std::atomic<std::uint32_t> flush_waiters_{0};
    std::atomic<std::uint64_t> next_ticket_{0};
    std::atomic<std::uint64_t> completed_ticket_{0};
    std::atomic<std::uint64_t> taken_{0};       // entries delivered, tokens included
    std::atomic<std::uint64_t> flush_reach_{0}; // see wait_for_worker()
};

DEGITX_DISABLE_PADDING_WARNING_END

} // namespace

void add_sink(std::shared_ptr<Sink> sink) {
    Logger::instance().add_sink(std::move(sink));
}

bool remove_sink(const Sink& sink) {
    return Logger::instance().remove_sink(sink);
}

void clear_sinks() {
    Logger::instance().clear_sinks();
}

void flush() {
    static_cast<void>(Logger::instance().flush(std::nullopt));
}

bool flush(std::chrono::milliseconds timeout) {
    return Logger::instance().flush(std::chrono::steady_clock::now() + timeout);
}

std::uint64_t dropped_records() noexcept {
    return Logger::instance().dropped();
}

Result<AsyncLogging> AsyncLogging::start(const AsyncOptions& options) {
    DEGITX_TRY(Logger::instance().start_async(options));
    return AsyncLogging(true);
}

AsyncLogging::AsyncLogging(AsyncLogging&& other) noexcept
    : running_(std::exchange(other.running_, false)) {}

AsyncLogging& AsyncLogging::operator=(AsyncLogging&& other) noexcept {
    if (this != &other) {
        stop();
        running_ = std::exchange(other.running_, false);
    }
    return *this;
}

AsyncLogging::~AsyncLogging() {
    stop();
}

void AsyncLogging::stop() noexcept {
    if (running_) {
        running_ = false;
        Logger::instance().stop_async();
    }
}

void assert_handler(const AssertFailure& failure) noexcept {
    bool logged = false;
    if (Logger::instance().has_sinks() && kLogAssert.enabled(Level::error)) {
        // The layout of write_assert_failure: "check failed: x > 0 - message at file:line in f".
        const std::string_view expression_separator = failure.expression.empty() ? "" : ": ";
        const std::string_view message_separator = failure.message.empty() ? "" : " - ";
        DEGITX_LOG_ERROR(kLogAssert, "{}{}{}{}{} at {}:{} in {}", ::degitx::to_string(failure.kind),
                         expression_separator, failure.expression, message_separator,
                         failure.message, failure.location.file_name(), failure.location.line(),
                         failure.location.function_name());
        logged = flush(std::chrono::seconds(1));
    }
    if (!logged) {
        write_assert_failure(failure);
    }
}

namespace detail {

void set_worker_spin_rounds(int rounds) noexcept {
    Logger::instance().set_spin_rounds(rounds);
}

// Allocation failure terminates (ARCHITECTURE §6.3); format errors are caught.
// NOLINTNEXTLINE(bugprone-exception-escape)
void vwrite(const Category& category, Level level, const char* file, std::uint32_t line,
            std::string_view format, std::format_args args) noexcept {
    Logger& logger = Logger::instance();
    if (!logger.has_sinks()) {
        return;
    }
    if (t_delivering) {
        // Logged from inside a sink: delivering it would recurse into the sinks.
        logger.note_dropped();
        return;
    }
    // Most messages fit the stack buffer; a longer one is formatted again, on the heap.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): used as far as it is written
    std::array<char, kMessageBufferSize> buffer;
    std::string heap;
    std::string_view message;
    try {
        degitx::detail::CountingOutput::Target room{.position = buffer.data(),
                                                    .end = buffer.data() + buffer.size()};
        std::vformat_to(degitx::detail::CountingOutput(room), format, args);
        if (room.total <= buffer.size()) {
            message = std::string_view(buffer.data(), room.total);
        } else {
            heap.reserve(room.total);
            std::vformat_to(std::back_inserter(heap), format, args);
            message = heap;
        }
    } catch (const std::format_error& error) {
        // Only runtime-checked parts can fail (e.g. a dynamic width argument).
        heap = std::format("<format error: {}> {}", error.what(), format);
        message = heap;
    }
    logger.submit(Record{
        .level = level,
        .category = &category,
        .time = utc_now(),
        .thread_id = this_thread_id(),
        .message = message,
        .file = file,
        .line = line,
    });
}

} // namespace detail
} // namespace degitx::log
