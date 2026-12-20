// BSD sockets on Linux, Android and Apple platforms.

#include <degitx/core/assert.hpp>
#include <degitx/net/platform/native.hpp>
#include <degitx/net/platform/socket_api.hpp>

#include <fcntl.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstddef>
#include <cstdint>

namespace degitx::net::detail {
namespace {

// Linux and Android suppress SIGPIPE per call; Apple platforms per socket (SO_NOSIGPIPE).
#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

#if defined(__linux__)
#define DEGITX_NET_HAS_SOCK_FLAGS 1 // SOCK_NONBLOCK | SOCK_CLOEXEC, accept4
#else
#define DEGITX_NET_HAS_SOCK_FLAGS 0
#endif

[[nodiscard]] SocketHandle handle(NativeSocket socket) noexcept {
    return static_cast<SocketHandle>(socket);
}

[[nodiscard]] Error os_error(const char* what) {
    return socket_error(errno, what);
}

#if !DEGITX_NET_HAS_SOCK_FLAGS
// Non-blocking, close-on-exec and (Apple) no SIGPIPE, for platforms without socket flags.
[[nodiscard]] Status prepare_socket(NativeSocket socket) {
    // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg)
    const int flags = ::fcntl(socket, F_GETFL);
    if (flags < 0 || ::fcntl(socket, F_SETFL, flags | O_NONBLOCK) != 0 ||
        ::fcntl(socket, F_SETFD, FD_CLOEXEC) != 0) {
        return os_error("fcntl");
    }
    // NOLINTEND(cppcoreguidelines-pro-type-vararg)
#if defined(SO_NOSIGPIPE)
    const int one = 1;
    if (::setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) != 0) {
        return os_error("setsockopt(SO_NOSIGPIPE)");
    }
#endif
    return {};
}
#endif

// On Linux a UDP socket bound to the wildcard address hears every group that any socket of the
// host has joined, on any interface. After this it hears those it joined itself, as elsewhere.
void hear_joined_groups_only([[maybe_unused]] NativeSocket socket,
                             [[maybe_unused]] IpFamily family) noexcept {
#if defined(__linux__)
#if !defined(IPV6_MULTICAST_ALL)
#define IPV6_MULTICAST_ALL 29
#endif
    const int off = 0;
    if (family == IpFamily::v6) {
        // Linux 4.20; not a failure before: such a kernel only delivers more than was asked for.
        ::setsockopt(socket, IPPROTO_IPV6, IPV6_MULTICAST_ALL, &off, sizeof(off));
    }
    // An IPv6 socket has both: a dual-stack one receives IPv4 groups too.
    ::setsockopt(socket, IPPROTO_IP, IP_MULTICAST_ALL, &off, sizeof(off));
#endif
}

struct OptionName {
    int level;
    int name;
};

[[nodiscard]] OptionName option_name(SocketOption option) noexcept {
    switch (option) {
    case SocketOption::no_delay:
        return {.level = IPPROTO_TCP, .name = TCP_NODELAY};
    case SocketOption::keep_alive:
        return {.level = SOL_SOCKET, .name = SO_KEEPALIVE};
    case SocketOption::reuse_address:
    case SocketOption::share_port:
        return {.level = SOL_SOCKET, .name = SO_REUSEADDR};
    case SocketOption::exclusive_address:
        return {.level = -1, .name = -1}; // Windows only
    case SocketOption::v6_only:
        return {.level = IPPROTO_IPV6, .name = IPV6_V6ONLY};
    case SocketOption::broadcast:
        return {.level = SOL_SOCKET, .name = SO_BROADCAST};
    case SocketOption::receive_buffer:
        return {.level = SOL_SOCKET, .name = SO_RCVBUF};
    case SocketOption::send_buffer:
        return {.level = SOL_SOCKET, .name = SO_SNDBUF};
    case SocketOption::unsent_limit:
        return {.level = IPPROTO_TCP, .name = TCP_NOTSENT_LOWAT};
    case SocketOption::multicast_hops_v4:
        return {.level = IPPROTO_IP, .name = IP_MULTICAST_TTL};
    case SocketOption::multicast_hops_v6:
        return {.level = IPPROTO_IPV6, .name = IPV6_MULTICAST_HOPS};
    case SocketOption::multicast_loop_v4:
        return {.level = IPPROTO_IP, .name = IP_MULTICAST_LOOP};
    case SocketOption::multicast_loop_v6:
        return {.level = IPPROTO_IPV6, .name = IPV6_MULTICAST_LOOP};
    case SocketOption::linger_reset:
        return {.level = SOL_SOCKET, .name = SO_LINGER};
    }
    DEGITX_UNREACHABLE();
}

} // namespace

Status init_sockets() {
    return {};
}

Result<SocketHandle> open_socket(IpFamily family, SocketKind kind) {
    const int type = kind == SocketKind::tcp ? SOCK_STREAM : SOCK_DGRAM;
    const int protocol = kind == SocketKind::tcp ? IPPROTO_TCP : IPPROTO_UDP;
#if DEGITX_NET_HAS_SOCK_FLAGS
    const NativeSocket socket =
        ::socket(native_family(family), type | SOCK_NONBLOCK | SOCK_CLOEXEC, protocol);
    if (socket < 0) {
        return os_error("socket");
    }
#else
    const NativeSocket socket = ::socket(native_family(family), type, protocol);
    if (socket < 0) {
        return os_error("socket");
    }
    if (Status prepared = prepare_socket(socket); !prepared) {
        ::close(socket);
        return prepared.error();
    }
#endif
    if (kind == SocketKind::udp) {
        hear_joined_groups_only(socket, family);
    }
    return handle(socket);
}

void close_socket(SocketHandle socket) noexcept {
    if (socket != kInvalidSocket) {
        // Not retried on EINTR: the descriptor is released either way (POSIX leaves it
        // unspecified, Linux and Apple release it), and a retry could close a reused number.
        ::close(native(socket));
    }
}

Status set_option(SocketHandle socket, SocketOption option, int value) {
    const OptionName name = option_name(option);
    if (name.level < 0) {
        return {}; // not applicable here
    }
    int result = 0;
    if (option == SocketOption::linger_reset) {
        linger setting{};
        setting.l_onoff = value != 0 ? 1 : 0;
        setting.l_linger = 0;
        result = ::setsockopt(native(socket), name.level, name.name, &setting, sizeof(setting));
    } else {
        result = ::setsockopt(native(socket), name.level, name.name, &value, sizeof(value));
    }
#if defined(SO_REUSEPORT)
    // BSD systems share a port only between sockets that set this one.
    if (result == 0 && option == SocketOption::share_port) {
        result = ::setsockopt(native(socket), SOL_SOCKET, SO_REUSEPORT, &value, sizeof(value));
    }
#endif
    if (result != 0) {
        return os_error("setsockopt");
    }
    return {};
}

Result<int> get_option(SocketHandle socket, SocketOption option) {
    const OptionName name = option_name(option);
    if (name.level < 0) {
        return 0;
    }
    if (option == SocketOption::linger_reset) {
        linger setting{};
        socklen_t length = sizeof(setting);
        if (::getsockopt(native(socket), name.level, name.name, &setting, &length) != 0) {
            return os_error("getsockopt");
        }
        return setting.l_onoff != 0 && setting.l_linger == 0 ? 1 : 0;
    }
    int value = 0;
    socklen_t length = sizeof(value);
    if (::getsockopt(native(socket), name.level, name.name, &value, &length) != 0) {
        return os_error("getsockopt");
    }
    return value;
}

Status bind_socket(SocketHandle socket, const Address& address) {
    const SockAddr raw = to_sockaddr(address);
    if (::bind(native(socket), raw.get(), raw.length) != 0) {
        return os_error("bind");
    }
    return {};
}

Status listen_socket(SocketHandle socket, int backlog) {
    if (::listen(native(socket), backlog) != 0) {
        return os_error("listen");
    }
    return {};
}

Status connect_socket(SocketHandle socket, const Address& address) {
    const SockAddr raw = to_sockaddr(address);
    // EINTR: the connect goes on asynchronously, like EINPROGRESS.
    if (::connect(native(socket), raw.get(), raw.length) == 0 || errno == EINPROGRESS ||
        errno == EINTR) {
        return {};
    }
    return os_error("connect");
}

Status connect_result(SocketHandle socket, async::IoEvents /*events*/) {
    int error = 0;
    socklen_t length = sizeof(error);
    if (::getsockopt(native(socket), SOL_SOCKET, SO_ERROR, &error, &length) != 0) {
        return os_error("getsockopt(SO_ERROR)");
    }
    if (error != 0) {
        return Error::from_errno(error).with_context("connect");
    }
    return {};
}

Result<SocketHandle> accept_socket(SocketHandle listener) {
    while (true) {
#if DEGITX_NET_HAS_SOCK_FLAGS
        const NativeSocket socket =
            ::accept4(native(listener), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
        const NativeSocket socket = ::accept(native(listener), nullptr, nullptr);
#endif
        if (socket >= 0) {
#if !DEGITX_NET_HAS_SOCK_FLAGS
            if (Status prepared = prepare_socket(socket); !prepared) {
                ::close(socket);
                return prepared.error();
            }
#endif
            return handle(socket);
        }
        const int error = errno;
        if (would_block(error)) {
            return kInvalidSocket;
        }
        // A connection that was reset before it was accepted is not the listener's failure.
        if (error == EINTR || error == ECONNABORTED || error == EPROTO) {
            continue;
        }
        return Error::from_errno(error).with_context("accept");
    }
}

Result<IoResult> receive(SocketHandle socket, MutableBuffer buffer) {
    while (true) {
        const ssize_t received = ::recv(native(socket), buffer.data(), buffer.size(), 0);
        if (received >= 0) {
            return IoResult::done(static_cast<std::size_t>(received));
        }
        if (would_block(errno)) {
            return IoResult::blocked();
        }
        if (errno != EINTR) {
            return os_error("recv");
        }
    }
}

Result<IoResult> send(SocketHandle socket, ConstBuffer data) {
    while (true) {
        const ssize_t sent = ::send(native(socket), data.data(), data.size(), kSendFlags);
        if (sent >= 0) {
            return IoResult::done(static_cast<std::size_t>(sent));
        }
        if (would_block(errno)) {
            return IoResult::blocked();
        }
        if (errno != EINTR) {
            return os_error("send");
        }
    }
}

Result<IoResult> send_vectored(SocketHandle socket, std::span<const ConstBuffer> buffers) {
    // sendmsg rejects more than IOV_MAX buffers (EINVAL); the rest goes in the next call.
    std::size_t count = std::min(buffers.size(), kMaxIoBuffers);
#if defined(IOV_MAX)
    count = std::min<std::size_t>(count, IOV_MAX);
#endif
    std::array<iovec, kMaxIoBuffers> vectors{};
    for (std::size_t i = 0; i < count; ++i) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
        vectors[i].iov_base = const_cast<std::byte*>(buffers[i].data());
        vectors[i].iov_len = buffers[i].size();
    }
    msghdr message{};
    message.msg_iov = vectors.data();
    message.msg_iovlen = static_cast<decltype(message.msg_iovlen)>(count);
    while (true) {
        const ssize_t sent = ::sendmsg(native(socket), &message, kSendFlags);
        if (sent >= 0) {
            return IoResult::done(static_cast<std::size_t>(sent));
        }
        if (would_block(errno)) {
            return IoResult::blocked();
        }
        if (errno != EINTR) {
            return os_error("sendmsg");
        }
    }
}

Status shutdown_send(SocketHandle socket) {
    if (::shutdown(native(socket), SHUT_WR) != 0) {
        return os_error("shutdown");
    }
    return {};
}

Result<Address> local_address(SocketHandle socket) {
    SockAddr raw;
    raw.length = sizeof(raw.storage);
    if (::getsockname(native(socket), raw.get(), &raw.length) != 0) {
        return os_error("getsockname");
    }
    if (const auto address = from_sockaddr(raw.get(), static_cast<std::size_t>(raw.length))) {
        return *address;
    }
    return Error(Errc::unsupported, "getsockname: not an IP socket");
}

Result<Address> peer_address(SocketHandle socket) {
    SockAddr raw;
    raw.length = sizeof(raw.storage);
    if (::getpeername(native(socket), raw.get(), &raw.length) != 0) {
        return os_error("getpeername");
    }
    if (const auto address = from_sockaddr(raw.get(), static_cast<std::size_t>(raw.length))) {
        return *address;
    }
    return Error(Errc::unsupported, "getpeername: not an IP socket");
}

#if defined(__linux__)

namespace {

// struct tcp_info of the kernel, up to what Linux 4.19 has. Spelled out, as the one of
// <netinet/tcp.h> trails the kernel by years. The layout is the kernel's ABI: fields are only
// added at the end, and the kernel says how many bytes it filled in.
struct KernelTcpInfo {
    std::uint8_t state, ca_state, retransmits, probes, backoff, options;
    std::uint8_t snd_wscale : 4, rcv_wscale : 4;
    std::uint8_t delivery_rate_app_limited : 1, fastopen_client_fail : 2;
    std::uint32_t rto, ato, snd_mss, rcv_mss;
    std::uint32_t unacked, sacked, lost, retrans, fackets;
    std::uint32_t last_data_sent, last_ack_sent, last_data_recv, last_ack_recv;
    std::uint32_t pmtu, rcv_ssthresh, rtt, rttvar, snd_ssthresh, snd_cwnd, advmss, reordering;
    std::uint32_t rcv_rtt, rcv_space, total_retrans;
    std::uint64_t pacing_rate, max_pacing_rate, bytes_acked, bytes_received;
    std::uint32_t segs_out, segs_in;
    std::uint32_t notsent_bytes, min_rtt, data_segs_in, data_segs_out;
    std::uint64_t delivery_rate;
    std::uint64_t busy_time, rwnd_limited, sndbuf_limited;
    std::uint32_t delivered, delivered_ce;
    std::uint64_t bytes_sent, bytes_retrans;
};
static_assert(offsetof(KernelTcpInfo, pacing_rate) == 104);
static_assert(offsetof(KernelTcpInfo, delivery_rate) == 160);
static_assert(offsetof(KernelTcpInfo, bytes_retrans) == 208);

} // namespace

Result<TcpInfo> tcp_info(SocketHandle socket) {
    KernelTcpInfo raw{}; // zeros where the kernel has nothing to say
    socklen_t length = sizeof(raw);
    if (::getsockopt(native(socket), IPPROTO_TCP, TCP_INFO, &raw, &length) != 0) {
        return os_error("getsockopt(TCP_INFO)");
    }
    const auto filled = static_cast<std::size_t>(length);
    const std::uint64_t segment = raw.snd_mss;
    // The kernel's tcp_packets_in_flight().
    const std::uint64_t sent = std::uint64_t{raw.unacked} + raw.retrans;
    const std::uint64_t gone = std::uint64_t{raw.sacked} + raw.lost;

    TcpInfo info;
    info.round_trip = std::chrono::microseconds(raw.rtt);
    // ~0: not measured yet.
    info.min_round_trip = std::chrono::microseconds(raw.min_rtt == ~0U ? 0 : raw.min_rtt);
    info.congestion_window = raw.snd_cwnd * segment;
    info.bytes_in_flight = (sent - std::min(sent, gone)) * segment;
    info.bytes_unsent = raw.notsent_bytes;
    info.bytes_acknowledged = raw.bytes_acked;
    info.bytes_retransmitted = raw.bytes_retrans;
    if (filled >= offsetof(KernelTcpInfo, max_pacing_rate) && raw.pacing_rate != ~0ULL) {
        info.pacing_rate = raw.pacing_rate;
    }
    if (filled >= offsetof(KernelTcpInfo, busy_time)) {
        info.delivery_rate = raw.delivery_rate;
        info.app_limited = raw.delivery_rate_app_limited != 0;
    }
    return info;
}

#else

Result<TcpInfo> tcp_info(SocketHandle /*socket*/) {
    return Error{Errc::unsupported};
}

#endif

} // namespace degitx::net::detail
