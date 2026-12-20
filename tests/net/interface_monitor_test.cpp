// InterfaceMonitor: when it looks, and what it calls a change. The interfaces are made up and the
// clock is set by hand; that the OS reports real changes is not tested, as a test cannot make one.

#include <degitx/async/clock.hpp>
#include <degitx/async/event_loop.hpp>
#include <degitx/net/interface_monitor.hpp>

#include <gtest/gtest.h>

#include <chrono>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace degitx::net {
namespace {

using namespace std::chrono_literals;

NetworkInterface nic(std::string name, std::vector<IpAddress> addresses, bool up = true) {
    NetworkInterface made;
    made.name = std::move(name);
    made.up = up;
    for (const IpAddress& ip : addresses) {
        made.addresses.push_back({.ip = ip, .prefix_length = 24});
    }
    return made;
}

const IpAddress kHome = IpAddress::v4(192, 168, 1, 7);
const IpAddress kOffice = IpAddress::v4(10, 1, 2, 3);

class InterfaceMonitorTest : public testing::Test {
protected:
    void TearDown() override { monitor_.reset(); }

    void start() {
        monitor_.emplace(
            *loop_, [this](const std::vector<NetworkInterface>& now) { told_.push_back(now); },
            InterfaceMonitorOptions{.interfaces = [this] {
                ++looks_;
                return now_;
            }});
        interval_ = monitor_->notifications() ? 1min : 5s;
    }
    // Moves the clock on and lets the loop do what is due. What the OS says meanwhile about this
    // host is done too, which is why tests that count the looks allow for more.
    void advance(async::Clock::Duration time) {
        clock_.advance(time);
        for (int i = 0; i < 3; ++i) {
            ASSERT_TRUE(loop_->run_once(0ns).has_value());
        }
    }

    async::ManualClock clock_;
    std::unique_ptr<async::EventLoop> loop_ = async::EventLoop::create({.clock = &clock_}).value();
    Result<std::vector<NetworkInterface>> now_ =
        std::vector{nic("lo", {IpAddress::loopback(IpFamily::v4)}), nic("eth0", {kHome})};
    std::vector<std::vector<NetworkInterface>> told_;
    int looks_ = 0;
    async::Clock::Duration interval_{};
    std::optional<InterfaceMonitor> monitor_;
};

TEST_F(InterfaceMonitorTest, TellsOfOtherAddressesOnceSettled) {
    start();
    EXPECT_EQ(looks_, 1);
    now_ = std::vector{nic("wlan0", {kOffice})};
    monitor_->check();
    advance(1999ms);
    EXPECT_TRUE(told_.empty());
    advance(1ms);
    ASSERT_EQ(told_.size(), 1U);
    ASSERT_EQ(told_[0].size(), 1U);
    EXPECT_EQ(told_[0][0].name, "wlan0");
    monitor_->check();
    advance(2s);
    EXPECT_EQ(told_.size(), 1U) << "the same again";
}

// A change that goes on and on is told of all the same: the time runs from its first word.
TEST_F(InterfaceMonitorTest, FurtherWordsDoNotPutTheLookOff) {
    start();
    now_ = std::vector{nic("wlan0", {kOffice})};
    for (int i = 0; i < 4; ++i) {
        monitor_->check();
        advance(500ms);
    }
    EXPECT_EQ(told_.size(), 1U);
    EXPECT_EQ(looks_, 2);
}

TEST_F(InterfaceMonitorTest, LooksNowAndThenUnasked) {
    start();
    now_ = std::vector{nic("wlan0", {kOffice})};
    advance(interval_ - 1ms);
    EXPECT_TRUE(told_.empty());
    advance(1ms);
    EXPECT_EQ(told_.size(), 1U);
    now_ = std::vector{nic("eth0", {kHome})};
    advance(interval_);
    EXPECT_EQ(told_.size(), 2U);
}

TEST_F(InterfaceMonitorTest, ComparesTheAddressesOfWhatIsUp) {
    start();
    const auto tells = [&](std::vector<NetworkInterface> next) {
        now_ = std::move(next);
        const std::size_t before = told_.size();
        monitor_->check();
        advance(2s);
        return told_.size() != before;
    };
    const auto lo = nic("lo", {IpAddress::loopback(IpFamily::v4)});
    EXPECT_FALSE(tells({nic("eth0", {kHome}), lo})) << "in another order";
    EXPECT_FALSE(tells({lo, nic("renamed", {kHome})}));
    EXPECT_FALSE(tells({lo, nic("eth0", {kHome}), nic("tun0", {kOffice}, /*up=*/false)}));
    EXPECT_TRUE(tells({lo, nic("eth0", {kHome}), nic("tun0", {kOffice})}));
    EXPECT_TRUE(tells({lo, nic("eth0", {kHome}, /*up=*/false), nic("tun0", {kOffice})}));
    EXPECT_TRUE(tells({}));
}

// Not knowing is not the same as having no addresses.
TEST_F(InterfaceMonitorTest, AFailedLookIsNoChange) {
    start();
    const auto before = now_;
    now_ = Error{Errc::io_error, "no interfaces today"};
    monitor_->check();
    advance(2s);
    now_ = before;
    advance(interval_);
    EXPECT_TRUE(told_.empty());
    now_ = std::vector{nic("wlan0", {kOffice})};
    advance(interval_);
    EXPECT_EQ(told_.size(), 1U);
}

// With the interfaces of this host and its OS.
TEST_F(InterfaceMonitorTest, WatchesThisHost) {
    for (int i = 0; i < 20; ++i) {
        monitor_.emplace(*loop_, [](const std::vector<NetworkInterface>&) {});
        advance(0ms);
    }
#if !DEGITX_OS_ANDROID
    EXPECT_TRUE(monitor_->notifications().has_value())
        << monitor_->notifications().error().message();
#endif
}

} // namespace
} // namespace degitx::net
