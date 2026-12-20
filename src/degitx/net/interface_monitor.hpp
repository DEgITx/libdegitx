#pragma once

// InterfaceMonitor: tells when the addresses of this host change: Wi-Fi came or went, a cable, a
// VPN, another network.
//
//   net::InterfaceMonitor monitor(loop, [&](const std::vector<net::NetworkInterface>& now) {
//       rejoin_groups(now);
//   });
//
// The OS says that something about the interfaces has changed, a few times over for one change and
// also when nothing of interest did. The monitor waits until that has settled, reads
// network_interfaces(), and calls back only if the addresses of the interfaces that are up are
// others than before. Where the OS does not say (see notifications()), it looks every few seconds.
//
// Sources: NotifyUnicastIpAddressChange on Windows, an rtnetlink socket on Linux and Android, a
// routing socket on macOS and iOS. No thread of its own.
//
// Threads: made, used and destroyed on the loop's thread. The callback runs there too; it
// must not destroy the monitor.

#include <degitx/async/event_loop.hpp>
#include <degitx/core/export.hpp>
#include <degitx/core/inplace_function.hpp>
#include <degitx/core/result.hpp>
#include <degitx/net/interfaces.hpp>
#include <degitx/net/ip_address.hpp>

#include <chrono>
#include <memory>
#include <vector>

namespace degitx::net {

namespace detail {
class InterfaceEvents; // platform/interface_events.hpp
} // namespace detail

struct InterfaceMonitorOptions {
    // From the OS's first word of a change until the interfaces are read: one change comes as
    // several, and an address may take a second to be usable.
    async::Clock::Duration settle = std::chrono::seconds(2);
    // How often to look when the OS does not say.
    async::Clock::Duration poll = std::chrono::seconds(5);
    // How often to look although it does, should a word of it get lost.
    async::Clock::Duration recheck = std::chrono::minutes(1);
    // What to read instead of network_interfaces(), for tests.
    InplaceFunction<Result<std::vector<NetworkInterface>>()> interfaces = nullptr;
};

class InterfaceMonitor {
public:
    // Gets all interfaces, as network_interfaces() gives them.
    using Callback = InplaceFunction<void(const std::vector<NetworkInterface>& interfaces)>;

    DEGITX_API InterfaceMonitor(async::EventLoop& loop, Callback callback,
                                InterfaceMonitorOptions options = {});
    InterfaceMonitor(const InterfaceMonitor&) = delete;
    InterfaceMonitor& operator=(const InterfaceMonitor&) = delete;
    InterfaceMonitor(InterfaceMonitor&&) = delete;
    InterfaceMonitor& operator=(InterfaceMonitor&&) = delete;
    DEGITX_API ~InterfaceMonitor();

    // Looks once it has settled, as if the OS had said that something changed: after a suspended
    // program runs again, say.
    DEGITX_API void check();

    // OK while the OS reports changes; else why the monitor polls. Android, for one, has no
    // netlink for applications.
    [[nodiscard]] const Status& notifications() const noexcept { return notifications_; }

private:
    DEGITX_API void look();

    Callback callback_;
    InterfaceMonitorOptions options_;
    std::unique_ptr<detail::InterfaceEvents> events_;
    Status notifications_;
    std::vector<IpAddress> addresses_; // of the interfaces that are up, sorted
    bool settling_ = false;
    async::Timer timer_; // for the next look
};

} // namespace degitx::net
