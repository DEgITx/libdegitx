#include <degitx/core/array.hpp>
#include <degitx/core/assert.hpp>
#include <degitx/core/compiler.hpp>
#include <degitx/core/cpu_relax.hpp>
#include <degitx/core/detail/immortal.hpp>
#include <degitx/core/mpmc_queue.hpp>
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

DEGITX_DISABLE_PADDING_WARNING_BEGIN

// An entry of the asynchronous queue, 256 bytes: a record with its message (inline up to
// kInlineSize bytes), or a flush token that tells flush() everything before it was delivered.
class QueuedRecord {
public:
    static constexpr std::size_t kInlineSize = 192;

    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): inline_ is filled as far as used
    explicit QueuedRecord(const Record& record) noexcept
        : category_(record.category),
          file_(record.file),
          time_(record.time),
          thread_id_(record.thread_id),
          line_(record.line),
          size_(static_cast<std::uint32_t>(record.message.size())),
          level_(record.level) {
        char* target = inline_.data();
        if (record.message.size() > kInlineSize) {
            heap_ = std::make_unique<char[]>(record.message.size());
            target = heap_.get();
        }
        if (!record.message.empty()) {
            std::memcpy(target, record.message.data(), record.message.size());
        }
    }

    // A flush token: no category, the ticket in place of the thread id.
    struct FlushToken {
        std::uint64_t ticket = 0;
    };
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-member-init): a token has no message
    explicit QueuedRecord(FlushToken token) noexcept
        : category_(nullptr), thread_id_(token.ticket), line_(0), size_(0), level_(Level::off) {}

    [[nodiscard]] bool is_flush_token() const noexcept { return category_ == nullptr; }
    [[nodiscard]] std::uint64_t ticket() const noexcept { return thread_id_; }

    [[nodiscard]] Record record() const noexcept {
        const char* const data = heap_ ? heap_.get() : inline_.data();
        return Record{
            .level = level_,
            .category = category_,
            .time = time_,
            .thread_id = thread_id_,
            .message = std::string_view(data, size_),
            .file = file_,
            .line = line_,
        };
    }

private:
    const Category* category_;
    std::string_view file_; // __FILE__: a string literal, alive for the whole program
    UtcTime time_;
    std::uint64_t thread_id_;
    std::uint32_t line_;
    std::uint32_t size_;
    Level level_;
    std::unique_ptr<char[]> heap_;         // messages longer than kInlineSize
    std::array<char, kInlineSize> inline_; // not initialized: only size_ bytes are used
};

DEGITX_DISABLE_PADDING_WARNING_END

static_assert(sizeof(QueuedRecord) <= 256);

using RecordQueue = MpmcQueue<QueuedRecord>;

// cpu_relax() rounds the worker spins for more records before it sleeps (about 2-10 us).
constexpr int kSpinRounds = 256;

// Larger queues are a configuration mistake, not a wish: 16M slots would be 4 GiB.
constexpr std::size_t kMaxQueueCapacity = std::size_t{1} << 22;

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
        bool complete = true;
        if (async_active_.load(std::memory_order_acquire) && !t_worker) {
            complete = wait_for_worker(deadline);
        }
        std::unique_lock lock(delivery_, std::defer_lock);
        if (deadline) {
#if defined(__GLIBCXX__) && DEGITX_TSAN_ENABLED
            // libstdc++ 14 under TSan declares timed_mutex::_M_clocklock on a different
            // condition than the steady-clock try_lock_until that calls it, which then fails to
            // compile. Wait on the system clock there; a clock jump only moves this deadline.
            const auto until =
                std::chrono::system_clock::now() + (*deadline - std::chrono::steady_clock::now());
#else
            const auto until = *deadline;
#endif
            if (!lock.try_lock_until(until)) {
                return false;
            }
        } else {
            lock.lock();
        }
        const DeliveringScope delivering;
        finish_batch_locked();
        return complete;
    }

    // --- asynchronous delivery ---------------------------------------------------------------

    [[nodiscard]] Status start_async(const AsyncOptions& options) {
        DEGITX_CHECK_MSG(!t_delivering, "log::AsyncLogging started from a sink");
        if (options.queue_capacity == 0 || options.queue_capacity > kMaxQueueCapacity) {
            return Error{Errc::invalid_argument,
                         std::format("log queue capacity {} is not in 1..{}",
                                     options.queue_capacity, kMaxQueueCapacity)};
        }
        const std::lock_guard lifecycle(lifecycle_);
        if (async_active_.load(std::memory_order_relaxed)) {
            return Error{Errc::invalid_state, "asynchronous logging is already running"};
        }
        // The analyzer loses track of unique_ptr ownership across this block (a false leak).
        // NOLINTBEGIN(clang-analyzer-cplusplus.NewDeleteLeaks)
        queue_owner_ = std::make_unique<RecordQueue>(options.queue_capacity);
        queue_.store(queue_owner_.get(), std::memory_order_release);
        stop_requested_.store(false, std::memory_order_relaxed);
        worker_sleeping_.store(false, std::memory_order_relaxed);
        // NOLINTEND(clang-analyzer-cplusplus.NewDeleteLeaks)
        try {
            worker_ = std::thread([this] { worker_main(); });
        } catch (const std::system_error& error) {
            queue_.store(nullptr, std::memory_order_relaxed);
            queue_owner_.reset();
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
            static_cast<void>(drain_locked(std::numeric_limits<std::size_t>::max()));
            finish_batch_locked();
        }
        stop_requested_.store(true, std::memory_order_release);
        wake_worker_now();
        worker_.join();
        queue_.store(nullptr, std::memory_order_relaxed);
        queue_owner_.reset();
        notify_flush_waiters();
    }

private:
    friend class degitx::detail::Immortal<Logger>;
    Logger() = default;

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
        RecordQueue* const queue = queue_.load(std::memory_order_acquire);
        const bool pushed = queue->try_emplace(entry);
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
        const RecordQueue* const queue = queue_.load(std::memory_order_acquire);
        const int rounds = spin_rounds_.load(std::memory_order_relaxed);
        for (int i = 0; i < rounds; ++i) {
            if (queue->size_approx() != 0 || stop_requested_.load(std::memory_order_relaxed)) {
                return true;
            }
            cpu_relax();
        }
        return false;
    }

    // Delivers up to one queue's worth of entries; returns how many were taken.
    std::size_t drain_batch() noexcept {
        std::size_t taken = 0;
        {
            const std::lock_guard lock(delivery_);
            const DeliveringScope delivering;
            const RecordQueue* const queue = queue_.load(std::memory_order_acquire);
            // Bounded, so sinks are flushed and the lock is released under sustained load.
            taken =
                drain_locked(queue == nullptr ? 0 : std::max<std::size_t>(queue->capacity(), 256));
            if (taken != 0) {
                finish_batch_locked();
            }
        }
        if (taken != 0) {
            notify_flush_waiters(); // tokens may have passed, or room for one appeared
        }
        return taken;
    }

    std::size_t drain_locked(std::size_t limit) noexcept {
        RecordQueue* const queue = queue_.load(std::memory_order_acquire);
        if (queue == nullptr) {
            return 0;
        }
        std::size_t taken = 0;
        while (taken < limit) {
            const std::optional<QueuedRecord> entry = queue->try_pop();
            if (!entry) {
                break;
            }
            ++taken;
            if (entry->is_flush_token()) {
                // Tokens of concurrent flushes may pass in any order; each waits for its own
                // number or a later one, which also covers everything before its own token.
                if (entry->ticket() > completed_ticket_.load(std::memory_order_relaxed)) {
                    completed_ticket_.store(entry->ticket(), std::memory_order_seq_cst);
                }
            } else {
                deliver_locked(entry->record());
            }
        }
        return taken;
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

    // Puts a flush token behind everything queued so far and waits until the worker reaches
    // it. Records whose statements returned before this call were pushed before the token, so
    // the queue's FIFO order delivers them first. A full queue is retried whenever the worker
    // frees room.
    [[nodiscard]] bool
    wait_for_worker(std::optional<std::chrono::steady_clock::time_point> deadline) noexcept {
        const std::uint64_t ticket = next_ticket_.fetch_add(1, std::memory_order_relaxed) + 1;
        flush_waiters_.fetch_add(1, std::memory_order_seq_cst);
        const ScopeExit unregister{
            [this] { flush_waiters_.fetch_sub(1, std::memory_order_relaxed); }};
        bool pushed = false;
        std::unique_lock lock(flush_mutex_);
        while (true) {
            if (!async_active_.load(std::memory_order_seq_cst)) {
                return true; // stop() delivered everything
            }
            if (pushed && completed_ticket_.load(std::memory_order_seq_cst) >= ticket) {
                return true;
            }
            if (!pushed) {
                const PushResult result = push(QueuedRecord::FlushToken{ticket});
                if (result == PushResult::inactive) {
                    return true;
                }
                if (result == PushResult::pushed) {
                    pushed = true;
                    continue; // the worker may be done already
                }
            }
            if (!deadline) {
                flush_cv_.wait(lock);
            } else if (flush_cv_.wait_until(lock, *deadline) == std::cv_status::timeout) {
                return pushed && completed_ticket_.load(std::memory_order_seq_cst) >= ticket;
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
    std::atomic<RecordQueue*> queue_{nullptr};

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
    alignas(kDestructiveInterferenceSize) std::timed_mutex delivery_;
    std::vector<std::shared_ptr<Sink>> sinks_;
    std::uint64_t reported_dropped_ = 0;

    // Asynchronous delivery. lifecycle_ serializes start and stop.
    std::mutex lifecycle_;
    std::unique_ptr<RecordQueue> queue_owner_;
    std::thread worker_;

    // flush() waiting for the worker.
    std::mutex flush_mutex_;
    std::condition_variable flush_cv_;
    std::atomic<std::uint32_t> flush_waiters_{0};
    std::atomic<std::uint64_t> next_ticket_{0};
    std::atomic<std::uint64_t> completed_ticket_{0};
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
    // Most messages fit the inline buffer; longer ones grow it on the heap.
    Array<char, 512> message;
    try {
        std::vformat_to(std::back_inserter(message), format, args);
    } catch (const std::format_error& error) {
        // Only runtime-checked parts can fail (e.g. a dynamic width argument).
        message.clear();
        std::format_to(std::back_inserter(message), "<format error: {}> {}", error.what(), format);
    }
    logger.submit(Record{
        .level = level,
        .category = &category,
        .time = utc_now(),
        .thread_id = this_thread_id(),
        .message = std::string_view(message.data(), message.size()),
        .file = file,
        .line = line,
    });
}

} // namespace detail
} // namespace degitx::log
