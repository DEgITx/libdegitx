#pragma once

// TokenBucket: a rate kept on average, with bursts up to a depth.
//
//   net::TokenBucket upload(1'000'000, 64 * 1024, clock.now());   // 1 MB/s, 64 KiB bursts
//   if (!upload.take(message.size(), clock.now())) {
//       sleep until upload.fits_at(message.size(), clock.now());
//   }
//
// The bucket fills at `rate` bytes per second up to `depth`; what is sent is taken out. A flow
// that keeps to the rate on average is never held back, a burst of up to `depth` passes at once,
// and only a flow above the rate for longer waits. spend() may overdraw the bucket (for what has
// to go regardless); nothing more fits until the debt is repaid at the rate.
//
// Time is passed in (a loop's clock().now()), so the bucket is deterministic in tests.
// Thread-safety: none.

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace degitx::net {

class TokenBucket {
public:
    using TimePoint = std::chrono::steady_clock::time_point;
    using Duration = std::chrono::steady_clock::duration;

    // Unlimited: everything fits.
    TokenBucket() noexcept = default;

    // Full at `now`. A `rate` of 0 is unlimited; `depth` is at least 1.
    TokenBucket(std::uint64_t rate, std::uint64_t depth, TimePoint now) noexcept
        : rate_(static_cast<double>(rate)),
          depth_(static_cast<double>(std::max<std::uint64_t>(depth, 1))),
          tokens_(depth_),
          at_(now) {}

    [[nodiscard]] bool limited() const noexcept { return rate_ > 0; }

    // Takes `bytes` if they fit now.
    [[nodiscard]] bool take(std::uint64_t bytes, TimePoint now) noexcept {
        if (!limited()) {
            return true;
        }
        refill(now);
        if (tokens_ < static_cast<double>(bytes)) {
            return false;
        }
        tokens_ -= static_cast<double>(bytes);
        return true;
    }

    // Takes `bytes` whether they fit or not, going into debt.
    void spend(std::uint64_t bytes, TimePoint now) noexcept {
        if (!limited()) {
            return;
        }
        refill(now);
        tokens_ -= static_cast<double>(bytes);
    }

    // Whether more was spent than the rate has made up for.
    [[nodiscard]] bool in_debt(TimePoint now) noexcept {
        if (!limited()) {
            return false;
        }
        refill(now);
        return tokens_ < 0;
    }

    // When `bytes` will fit (`now` if they do). Bytes beyond the depth never fit by take(): the
    // time returned for them is when the bucket is full.
    [[nodiscard]] TimePoint fits_at(std::uint64_t bytes, TimePoint now) const noexcept {
        if (!limited()) {
            return now;
        }
        const double have = (std::min)(depth_, tokens_ + (rate_ * seconds(now - at_)));
        const double need = (std::min)(static_cast<double>(bytes), depth_) - have;
        if (need <= 0) {
            return now;
        }
        return now + std::chrono::ceil<Duration>(std::chrono::duration<double>(need / rate_));
    }

private:
    [[nodiscard]] static double seconds(Duration d) noexcept {
        return std::chrono::duration<double>(d).count();
    }

    void refill(TimePoint now) noexcept {
        if (now <= at_) {
            return;
        }
        tokens_ = (std::min)(depth_, tokens_ + (rate_ * seconds(now - at_)));
        at_ = now;
    }

    double rate_ = 0; // bytes per second; 0: unlimited
    double depth_ = 0;
    double tokens_ = 0;
    TimePoint at_;
};

} // namespace degitx::net
