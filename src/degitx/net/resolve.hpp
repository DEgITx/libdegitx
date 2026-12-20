#pragma once

// Host name resolution.
//
//   DEGITX_CO_TRY_ASSIGN(std::vector<net::IpAddress> addresses,
//                        co_await net::resolve(pool, "example.com"));
//
// resolve() asks the OS resolver (getaddrinfo; GetAddrInfoW on Windows), which blocks, on a
// ThreadPool worker, so the loop goes on meanwhile (ADR 0008). A numeric address ("10.0.0.1",
// "::1") is returned at once, without the pool. The addresses come in the resolver's order
// (RFC 6724 preference), without duplicates.
//
// Cancellation (and with_timeout) completes the task at once with Errc::cancelled; the OS call
// cannot be interrupted, so it finishes on its worker and its result is discarded; a lookup that
// no worker has begun yet is not made. Keep the pool alive until then (its destructor runs
// pending work). The name is copied: the task does
// not refer to the caller's text.
//
// Errors: Errc::not_found for an unknown name (or one without addresses of the family asked
// for), Errc::invalid_argument for an empty name or one with a NUL, Errc::io_error for a resolver
// failure (no DNS server reachable), with the resolver's message.

#include <degitx/async/task.hpp>
#include <degitx/async/thread_pool.hpp>
#include <degitx/core/export.hpp>
#include <degitx/core/result.hpp>
#include <degitx/net/ip_address.hpp>

#include <optional>
#include <string_view>
#include <vector>

namespace degitx::net {

struct ResolveOptions {
    // Only addresses of this family; nullopt: both.
    std::optional<IpFamily> family = std::nullopt;
};

[[nodiscard]] DEGITX_API async::Task<Result<std::vector<IpAddress>>>
resolve(async::ThreadPool& pool, std::string_view host, ResolveOptions options = {});

// The blocking call behind resolve(), for threads that may block. Numeric addresses are parsed
// without the resolver.
[[nodiscard]] DEGITX_API Result<std::vector<IpAddress>>
resolve_blocking(std::string_view host, ResolveOptions options = {});

} // namespace degitx::net
