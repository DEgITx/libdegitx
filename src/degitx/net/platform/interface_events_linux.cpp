// rtnetlink(7) multicast: addresses and the state of links. Which ones does not matter, so the
// messages are only counted, not read.

#include <degitx/net/detail/owned_socket.hpp>
#include <degitx/net/platform/interface_events.hpp>

#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <sys/socket.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <memory>
#include <utility>

namespace degitx::net::detail {
namespace {

class NetlinkEvents final : public InterfaceEvents {
public:
    explicit NetlinkEvents(InplaceFunction<void()> changed) : changed_(std::move(changed)) {}

    Status start(async::EventLoop& loop) {
        const int fd = ::socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC | SOCK_NONBLOCK, NETLINK_ROUTE);
        if (fd < 0) {
            return Error::from_errno(errno).with_context("opening a netlink socket");
        }
        DEGITX_TRY_ASSIGN(socket_, OwnedSocket::create(loop, static_cast<async::SocketHandle>(fd)));
        sockaddr_nl address{};
        address.nl_family = AF_NETLINK;
        address.nl_groups = RTMGRP_LINK | RTMGRP_IPV4_IFADDR | RTMGRP_IPV6_IFADDR;
        // Refused to the applications of Android 11 and later.
        if (::bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
            return Error::from_errno(errno).with_context("listening to netlink");
        }
        return socket_.watch(async::Interest::read, [this](async::IoEvents) { read(); });
    }

private:
    void read() {
        std::array<std::byte, 8192> buffer{};
        bool any = false;
        while (true) {
            if (::recv(static_cast<int>(socket_.get()), buffer.data(), buffer.size(), 0) >= 0 ||
                errno == ENOBUFS) {
                any = true; // ENOBUFS: there were more than it could keep
            } else if (errno != EINTR) {
                if (errno != EAGAIN) {
                    socket_.unwatch(); // it would be ready forever; the monitor looks now and then
                }
                break;
            }
        }
        if (any) {
            changed_();
        }
    }

    InplaceFunction<void()> changed_;
    OwnedSocket socket_;
};

} // namespace

Result<std::unique_ptr<InterfaceEvents>> InterfaceEvents::create(async::EventLoop& loop,
                                                                 InplaceFunction<void()> changed) {
    auto events = std::make_unique<NetlinkEvents>(std::move(changed));
    DEGITX_TRY(events->start(loop));
    return events;
}

} // namespace degitx::net::detail
