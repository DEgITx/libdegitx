// A routing socket (route(4)): the kernel tells every one of them about addresses, interfaces and
// routes.

#include <degitx/net/detail/owned_socket.hpp>
#include <degitx/net/platform/interface_events.hpp>

#include <fcntl.h>
#include <sys/socket.h>

#include <array>
#include <cerrno>
#include <cstddef>
#include <memory>
#include <utility>

namespace degitx::net::detail {
namespace {

// From <net/route.h>, which the iOS SDK does not have: the byte of every message that says what it
// is, and the values of interest. They are part of the kernel's interface.
constexpr std::size_t kTypeOffset = 3;
constexpr std::byte kNewAddress{0xc};     // RTM_NEWADDR
constexpr std::byte kDeletedAddress{0xd}; // RTM_DELADDR
constexpr std::byte kInterfaceInfo{0xe};  // RTM_IFINFO

class RouteEvents final : public InterfaceEvents {
public:
    explicit RouteEvents(InplaceFunction<void()> changed) : changed_(std::move(changed)) {}

    Status start(async::EventLoop& loop) {
        const int fd = ::socket(PF_ROUTE, SOCK_RAW, AF_UNSPEC);
        if (fd < 0) {
            return Error::from_errno(errno).with_context("opening a routing socket");
        }
        DEGITX_TRY_ASSIGN(socket_, OwnedSocket::create(loop, static_cast<async::SocketHandle>(fd)));
        if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 || ::fcntl(fd, F_SETFL, O_NONBLOCK) != 0) {
            return Error::from_errno(errno).with_context("setting up a routing socket");
        }
        return socket_.watch(async::Interest::read, [this](async::IoEvents) { read(); });
    }

private:
    void read() {
        std::array<std::byte, 2048> message{}; // one at a time; the rest of a longer one is dropped
        bool any = false;
        while (true) {
            const ssize_t count =
                ::recv(static_cast<int>(socket_.get()), message.data(), message.size(), 0);
            if (count < 0 && errno == ENOBUFS) {
                any = true; // there were more than it could keep
            } else if (count < 0 && errno == EINTR) {
                continue;
            } else if (count <= 0) {
                if (count == 0 || errno != EAGAIN) {
                    socket_.unwatch(); // it would be ready forever; the monitor looks now and then
                }
                break;
            } else if (static_cast<std::size_t>(count) > kTypeOffset) {
                const std::byte type = message[kTypeOffset];
                any =
                    any || type == kNewAddress || type == kDeletedAddress || type == kInterfaceInfo;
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
    auto events = std::make_unique<RouteEvents>(std::move(changed));
    DEGITX_TRY(events->start(loop));
    return events;
}

} // namespace degitx::net::detail
