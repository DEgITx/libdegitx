#include <degitx/async/event_loop.hpp>
#include <degitx/async/stop.hpp>
#include <degitx/net/detail/parse.hpp>
#include <degitx/net/platform/socket_api.hpp>
#include <degitx/net/resolve.hpp>

#include <algorithm>
#include <coroutine>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

namespace degitx::net {
namespace {

using Addresses = std::vector<IpAddress>;

// Shared by the waiting task and the worker, which may outlive the task (after cancellation).
struct Lookup {
    Lookup(std::string name, ResolveOptions lookup_options) noexcept
        : host(std::move(name)), options(lookup_options) {}

    const std::string host;
    const ResolveOptions options;

    std::mutex mutex;
    // Where to deliver the result; null once the task gave up waiting. Guarded by `mutex`.
    async::EventLoop* loop = nullptr;
    // Written by the worker before it posts the delivery (the post orders it for the loop).
    std::optional<Result<Addresses>> result;

    // Loop thread only.
    std::coroutine_handle<> waiter;
    bool abandoned = false;
};

class LookupAwaiter {
public:
    LookupAwaiter(std::shared_ptr<Lookup> lookup, async::ThreadPool& pool, async::EventLoop& loop,
                  async::StopToken stop) noexcept
        : lookup_(std::move(lookup)), pool_(&pool), loop_(&loop), stop_token_(stop) {}
    LookupAwaiter(const LookupAwaiter&) = delete;
    LookupAwaiter& operator=(const LookupAwaiter&) = delete;
    LookupAwaiter(LookupAwaiter&&) = delete;
    LookupAwaiter& operator=(LookupAwaiter&&) = delete;
    ~LookupAwaiter() = default;

    [[nodiscard]] bool await_ready() const noexcept { return stop_token_.stop_requested(); }

    void await_suspend(std::coroutine_handle<> awaiting) {
        lookup_->waiter = awaiting;
        {
            const std::lock_guard lock(lookup_->mutex);
            lookup_->loop = loop_;
        }
        pool_->submit([lookup = lookup_] {
            {
                const std::lock_guard lock(lookup->mutex);
                if (lookup->loop == nullptr) {
                    return; // abandoned while it waited for a worker
                }
            }
            Result<Addresses> result = detail::os_resolve(lookup->host, lookup->options.family);
            const std::lock_guard lock(lookup->mutex);
            if (lookup->loop == nullptr) {
                return; // abandoned: nobody waits
            }
            lookup->result.emplace(std::move(result));
            // Under the lock: the task cannot abandon the lookup (and its loop go away) meanwhile.
            lookup->loop->post([lookup] {
                if (!lookup->abandoned) {
                    lookup->waiter.resume();
                }
            });
        });
        registration_.attach(
            stop_token_,
            [](void* context) noexcept {
                auto& self = *static_cast<LookupAwaiter*>(context);
                {
                    const std::lock_guard lock(self.lookup_->mutex);
                    self.lookup_->loop = nullptr;
                }
                self.lookup_->abandoned = true;
                // A delivery posted already finds the lookup abandoned and does nothing.
                self.loop_->defer([handle = self.lookup_->waiter] { handle.resume(); });
            },
            this);
    }

    [[nodiscard]] Result<Addresses> await_resume() {
        registration_.detach();
        if (!lookup_->result) {
            return Errc::cancelled;
        }
        return std::move(*lookup_->result); // NOLINT(bugprone-unchecked-optional-access): checked
    }

private:
    std::shared_ptr<Lookup> lookup_;
    async::ThreadPool* pool_;
    async::EventLoop* loop_;
    async::StopToken stop_token_;
    async::detail::StopRegistration registration_;
};

[[nodiscard]] Status check_host(std::string_view host) {
    if (host.empty()) {
        return Error(Errc::invalid_argument, "resolving an empty host name");
    }
    if (host.find('\0') != std::string_view::npos) {
        return Error(Errc::invalid_argument, "a host name with a NUL character");
    }
    return {};
}

[[nodiscard]] Addresses filter_numeric(const IpAddress& address, const ResolveOptions& options) {
    if (options.family && address.family() != *options.family) {
        return {};
    }
    return {address};
}

} // namespace

namespace detail {

void remove_duplicates(std::vector<IpAddress>& addresses) {
    // Few addresses: quadratic and order-preserving is the right trade.
    std::size_t kept = 0;
    for (std::size_t i = 0; i < addresses.size(); ++i) {
        if (std::find(addresses.begin(), addresses.begin() + static_cast<std::ptrdiff_t>(kept),
                      addresses[i]) == addresses.begin() + static_cast<std::ptrdiff_t>(kept)) {
            addresses[kept++] = addresses[i];
        }
    }
    addresses.resize(kept);
}

} // namespace detail

Result<std::vector<IpAddress>> resolve_blocking(std::string_view host, ResolveOptions options) {
    DEGITX_TRY(check_host(host));
    if (const auto numeric = detail::parse_ip(host)) {
        Addresses addresses = filter_numeric(*numeric, options);
        if (addresses.empty()) {
            return Error(Errc::not_found,
                         std::format("resolving '{}': not an address of that family", host));
        }
        return addresses;
    }
    return detail::os_resolve(std::string(host), options.family);
}

// The pool outlives the task. BEGIN/END: the signature spans two lines.
// NOLINTBEGIN(cppcoreguidelines-avoid-reference-coroutine-parameters)
async::Task<Result<std::vector<IpAddress>>>
resolve(async::ThreadPool& pool, std::string_view host_text, ResolveOptions options) {
    // NOLINTEND(cppcoreguidelines-avoid-reference-coroutine-parameters)
    // Copied before the first suspension, so the caller's text may go away.
    std::string host(host_text);
    DEGITX_CO_TRY(check_host(host));
    if (const auto numeric = detail::parse_ip(host)) {
        co_return resolve_blocking(host, options);
    }
    async::EventLoop& loop = co_await async::current_loop();
    const async::StopToken stop = co_await async::current_stop_token();
    auto lookup = std::make_shared<Lookup>(std::move(host), options);
    co_return co_await LookupAwaiter(std::move(lookup), pool, loop, stop);
}

} // namespace degitx::net
