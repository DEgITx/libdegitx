#include <degitx/net/interface_monitor.hpp>
#include <degitx/net/platform/interface_events.hpp>

#include <algorithm>
#include <utility>

namespace degitx::net {
namespace {

std::vector<IpAddress> usable_addresses(const std::vector<NetworkInterface>& interfaces) {
    std::vector<IpAddress> addresses;
    for (const NetworkInterface& nic : interfaces) {
        if (nic.up) {
            for (const InterfaceAddress& address : nic.addresses) {
                addresses.push_back(address.ip);
            }
        }
    }
    std::ranges::sort(addresses);
    return addresses;
}

} // namespace

InterfaceMonitor::InterfaceMonitor(async::EventLoop& loop, Callback callback,
                                   InterfaceMonitorOptions options)
    : callback_(std::move(callback)), options_(std::move(options)) {
    if (!options_.interfaces) {
        options_.interfaces = [] {
            return network_interfaces();
        };
    }
    // Before the first look, so that nothing between the two is missed.
    auto events = detail::InterfaceEvents::create(loop, [this] { check(); });
    if (events) {
        events_ = *std::move(events);
    } else {
        notifications_ = std::move(events).error();
    }
    if (const auto interfaces = options_.interfaces()) {
        addresses_ = usable_addresses(*interfaces);
    }
    timer_ = loop.add_timer(events_ ? options_.recheck : options_.poll, [this] { look(); });
}

InterfaceMonitor::~InterfaceMonitor() = default;

void InterfaceMonitor::check() {
    if (!settling_) {
        settling_ = true;
        timer_.reset(options_.settle);
    }
}

void InterfaceMonitor::look() {
    settling_ = false;
    timer_.reset(events_ ? options_.recheck : options_.poll);
    const auto interfaces = options_.interfaces();
    if (!interfaces) {
        return; // the next look may do better
    }
    std::vector<IpAddress> addresses = usable_addresses(*interfaces);
    if (addresses != addresses_) {
        addresses_ = std::move(addresses);
        callback_(*interfaces);
    }
}

} // namespace degitx::net
