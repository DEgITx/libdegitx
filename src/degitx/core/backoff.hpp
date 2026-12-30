#pragma once

// Backoff: the growing pauses between attempts at something that keeps failing.
//
//   Backoff backoff({.initial = 1s, .max = 30s});
//   while (!connect()) {
//       sleep(backoff.next());          // 1 s, 2 s, 4 s ... 30 s, 30 s
//   }
//   backoff.reset();                    // it works: the next failure waits 1 s again
//
// Reset it when the work succeeded, not when the attempt merely began to: a server that accepts
// every connection and drops it at once would otherwise be asked in a tight loop.
//
// Jitter keeps many clients of one server from returning together after it restarts: with
// `jitter` j, next(rng) takes a uniformly random share of the pause out of [1 - j, 1]. It never
// waits longer than next() would. Nothing here reads a clock or sleeps. Not thread-safe.

#include <degitx/core/assert.hpp>
#include <degitx/core/random.hpp>

#include <chrono>
#include <cstdint>

namespace degitx {

struct BackoffOptions {
    // The first pause; must be positive.
    std::chrono::nanoseconds initial = std::chrono::seconds{1};
    // The pauses grow up to this one; at least `initial`.
    std::chrono::nanoseconds max = std::chrono::seconds{30};
    // Each pause is this many times the one before; at least 1.
    double factor = 2.0;
    // The share of a pause that next(rng) may cut off, in [0, 1].
    double jitter = 0.0;
};

class Backoff {
public:
    using Duration = std::chrono::nanoseconds;

    constexpr explicit Backoff(const BackoffOptions& options = {}) noexcept
        : options_(options), pause_(options.initial) {
        DEGITX_CHECK_MSG(options.initial > Duration::zero() && options.max >= options.initial,
                         "Backoff: pauses must satisfy 0 < initial <= max");
        DEGITX_CHECK_MSG(options.factor >= 1.0, "Backoff: factor {} below 1", options.factor);
        DEGITX_CHECK_MSG(options.jitter >= 0.0 && options.jitter <= 1.0,
                         "Backoff: jitter {} outside [0, 1]", options.jitter);
    }

    // The pause before the next attempt; the one after it will be longer. Without jitter.
    constexpr Duration next() noexcept {
        const Duration pause = pause_;
        // Compared before multiplying: the product may not fit into a Duration.
        const double room =
            static_cast<double>(options_.max.count()) / static_cast<double>(pause.count());
        pause_ = room <= options_.factor
                     ? options_.max
                     : Duration(static_cast<Duration::rep>(static_cast<double>(pause.count()) *
                                                           options_.factor));
        ++attempts_;
        return pause;
    }

    // The same with jitter; at least one nanosecond.
    template <RandomGenerator64 G>
    constexpr Duration next(G& rng) noexcept(noexcept(rng())) {
        const auto pause = static_cast<double>(next().count());
        const double kept = 1.0 - (options_.jitter * uniform_double(rng));
        const Duration cut(static_cast<Duration::rep>(pause * kept));
        return cut > Duration::zero() ? cut : Duration(1);
    }

    // Back to the first pause.
    constexpr void reset() noexcept {
        pause_ = options_.initial;
        attempts_ = 0;
    }

    // Pauses taken since the last reset().
    [[nodiscard]] constexpr std::uint32_t attempts() const noexcept { return attempts_; }
    [[nodiscard]] constexpr const BackoffOptions& options() const noexcept { return options_; }

private:
    BackoffOptions options_;
    Duration pause_;
    std::uint32_t attempts_ = 0;
};

} // namespace degitx
