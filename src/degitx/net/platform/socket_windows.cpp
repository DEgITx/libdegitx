// Winsock.

#include <degitx/core/assert.hpp>
#include <degitx/net/platform/native.hpp>
#include <degitx/net/platform/socket_api.hpp>

#include <mstcpip.h>

// Not declared by every SDK configuration; the value is fixed by the Winsock ABI.
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
#ifndef SIO_UDP_NETRESET
#define SIO_UDP_NETRESET _WSAIOW(IOC_VENDOR, 15)
#endif

#include <algorithm>
#include <array>
#include <climits>

namespace degitx::net::detail {
namespace {

[[nodiscard]] Error os_error(const char* what) {
    return socket_error(last_error(), what);
}

// Winsock takes int and ULONG lengths: a larger buffer is passed in part (the call reports how
// much it took).
[[nodiscard]] int clamp_length(std::size_t size) noexcept {
    return static_cast<int>(std::min<std::size_t>(size, INT_MAX));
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
        // Never: there SO_REUSEADDR shares the port, which is share_port.
        return {.level = -1, .name = -1};
    case SocketOption::exclusive_address:
        return {.level = SOL_SOCKET, .name = SO_EXCLUSIVEADDRUSE};
    case SocketOption::v6_only:
        return {.level = IPPROTO_IPV6, .name = IPV6_V6ONLY};
    case SocketOption::share_port:
        return {.level = SOL_SOCKET, .name = SO_REUSEADDR};
    case SocketOption::broadcast:
        return {.level = SOL_SOCKET, .name = SO_BROADCAST};
    case SocketOption::receive_buffer:
        return {.level = SOL_SOCKET, .name = SO_RCVBUF};
    case SocketOption::send_buffer:
        return {.level = SOL_SOCKET, .name = SO_SNDBUF};
    case SocketOption::unsent_limit:
        return {.level = -1, .name = -1};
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
    // Process-wide and never undone: sockets may live until exit, and WSACleanup with sockets
    // open would break them.
    static const int kStartup = [] {
        WSADATA data{};
        return ::WSAStartup(MAKEWORD(2, 2), &data);
    }();
    if (kStartup != 0) {
        return Error::from_win32(static_cast<std::uint32_t>(kStartup)).with_context("WSAStartup");
    }
    return {};
}

Result<SocketHandle> open_socket(IpFamily family, SocketKind kind) {
    DEGITX_TRY(init_sockets());
    const int type = kind == SocketKind::tcp ? SOCK_STREAM : SOCK_DGRAM;
    const int protocol = kind == SocketKind::tcp ? IPPROTO_TCP : IPPROTO_UDP;
    const NativeSocket socket = ::WSASocketW(native_family(family), type, protocol, nullptr, 0,
                                             WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (socket == INVALID_SOCKET) {
        return os_error("WSASocket");
    }
    u_long on = 1;
    if (::ioctlsocket(socket, static_cast<long>(FIONBIO), &on) != 0) {
        Error error = os_error("ioctlsocket(FIONBIO)");
        ::closesocket(socket);
        return error;
    }
    if (kind == SocketKind::udp) {
        // An ICMP "port unreachable" or "time exceeded" for an earlier datagram would otherwise
        // fail the next receive (WSAECONNRESET, WSAENETRESET), which a datagram socket has no
        // use for.
        for (const DWORD code : {SIO_UDP_CONNRESET, SIO_UDP_NETRESET}) {
            BOOL report = FALSE;
            DWORD returned = 0;
            ::WSAIoctl(socket, code, &report, sizeof(report), nullptr, 0, &returned, nullptr,
                       nullptr);
        }
    }
    return static_cast<SocketHandle>(socket);
}

void close_socket(SocketHandle socket) noexcept {
    if (socket != kInvalidSocket) {
        ::closesocket(native(socket));
    }
}

Status set_option(SocketHandle socket, SocketOption option, int value) {
    const OptionName name = option_name(option);
    if (name.level < 0) {
        return {};
    }
    int result = 0;
    if (option == SocketOption::linger_reset) {
        linger setting{};
        setting.l_onoff = value != 0 ? 1 : 0;
        setting.l_linger = 0;
        result = ::setsockopt(native(socket), name.level, name.name,
                              reinterpret_cast<const char*>(&setting), sizeof(setting));
    } else {
        // BOOL and DWORD options are both int-sized.
        result = ::setsockopt(native(socket), name.level, name.name,
                              reinterpret_cast<const char*>(&value), sizeof(value));
    }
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
        int length = sizeof(setting);
        if (::getsockopt(native(socket), name.level, name.name, reinterpret_cast<char*>(&setting),
                         &length) != 0) {
            return os_error("getsockopt");
        }
        return setting.l_onoff != 0 && setting.l_linger == 0 ? 1 : 0;
    }
    int value = 0;
    int length = sizeof(value);
    if (::getsockopt(native(socket), name.level, name.name, reinterpret_cast<char*>(&value),
                     &length) != 0) {
        return os_error("getsockopt");
    }
    // Boolean options may be reported as one byte.
    return length == 1 ? (value & 0xFF) : value;
}

Status bind_socket(SocketHandle socket, const Address& address) {
    const SockAddr raw = to_sockaddr(address);
    if (::bind(native(socket), raw.get(), raw.length) != 0) {
        const int error = ::WSAGetLastError();
        if (error == WSAEACCES) {
            // Not a matter of rights, as on POSIX: the port is held exclusively, or lies in a
            // range the system reserved (Hyper-V, WSL). Another port may do.
            return Error{Errc::address_in_use, ErrorDomain::win32, error}.with_context("bind");
        }
        return socket_error(error, "bind");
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
    if (::connect(native(socket), raw.get(), raw.length) == 0 ||
        ::WSAGetLastError() == WSAEWOULDBLOCK) {
        return {};
    }
    return os_error("connect");
}

Status connect_result(SocketHandle socket, async::IoEvents events) {
    // A failed connect is reported as an error, never as writable, so writable is the answer.
    // SO_ERROR must not be asked then: the event comes a moment before Winsock has finished the
    // connect on its side, and getsockopt could block the loop for about 10 ms.
    if (events.writable()) {
        return {};
    }
    int error = 0;
    int length = sizeof(error);
    if (::getsockopt(native(socket), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error),
                     &length) != 0) {
        return os_error("getsockopt(SO_ERROR)");
    }
    if (error != 0) {
        return Error::from_win32(static_cast<std::uint32_t>(error)).with_context("connect");
    }
    return Error{Errc::connection_reset, "the connection ended as soon as it was made"};
}

Result<SocketHandle> accept_socket(SocketHandle listener) {
    while (true) {
        const NativeSocket socket = ::accept(native(listener), nullptr, nullptr);
        if (socket != INVALID_SOCKET) {
            // Accepted sockets inherit the listener's non-blocking mode; set it anyway rather
            // than depend on that. Handle inheritance is off for WSASocket's flag only, so turn
            // it off here too.
            u_long on = 1;
            if (::ioctlsocket(socket, static_cast<long>(FIONBIO), &on) != 0) {
                Error error = os_error("ioctlsocket(FIONBIO)");
                ::closesocket(socket);
                return error;
            }
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            ::SetHandleInformation(reinterpret_cast<HANDLE>(socket), HANDLE_FLAG_INHERIT, 0);
            return static_cast<SocketHandle>(socket);
        }
        const int error = ::WSAGetLastError();
        if (error == WSAEWOULDBLOCK) {
            return kInvalidSocket;
        }
        if (error == WSAECONNRESET || error == WSAEINTR) {
            continue; // reset before it was accepted: not the listener's failure
        }
        return Error::from_win32(static_cast<std::uint32_t>(error)).with_context("accept");
    }
}

Result<IoResult> receive(SocketHandle socket, MutableBuffer buffer) {
    const int received = ::recv(native(socket), reinterpret_cast<char*>(buffer.data()),
                                clamp_length(buffer.size()), 0);
    if (received >= 0) {
        return IoResult::done(static_cast<std::size_t>(received));
    }
    if (::WSAGetLastError() == WSAEWOULDBLOCK) {
        return IoResult::blocked();
    }
    return os_error("recv");
}

Result<IoResult> send(SocketHandle socket, ConstBuffer data) {
    const int sent = ::send(native(socket), reinterpret_cast<const char*>(data.data()),
                            clamp_length(data.size()), 0);
    if (sent >= 0) {
        return IoResult::done(static_cast<std::size_t>(sent));
    }
    if (::WSAGetLastError() == WSAEWOULDBLOCK) {
        return IoResult::blocked();
    }
    return os_error("send");
}

Result<IoResult> send_vectored(SocketHandle socket, std::span<const ConstBuffer> buffers) {
    const std::size_t count = std::min(buffers.size(), kMaxIoBuffers);
    std::array<WSABUF, kMaxIoBuffers> vectors{};
    for (std::size_t i = 0; i < count; ++i) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
        vectors[i].buf = reinterpret_cast<CHAR*>(const_cast<std::byte*>(buffers[i].data()));
        vectors[i].len = static_cast<ULONG>(std::min<std::size_t>(buffers[i].size(), ULONG_MAX));
        if (vectors[i].len != buffers[i].size()) {
            // A buffer of 4 GiB or more: send the part that fits, and nothing after it.
            return send(socket, buffers[i].first(vectors[i].len));
        }
    }
    DWORD sent = 0;
    if (::WSASend(native(socket), vectors.data(), static_cast<DWORD>(count), &sent, 0, nullptr,
                  nullptr) == 0) {
        return IoResult::done(sent);
    }
    if (::WSAGetLastError() == WSAEWOULDBLOCK) {
        return IoResult::blocked();
    }
    return os_error("WSASend");
}

Status shutdown_send(SocketHandle socket) {
    if (::shutdown(native(socket), SD_SEND) != 0) {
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

Result<TcpInfo> tcp_info(SocketHandle /*socket*/) {
    return Error{Errc::unsupported};
}

} // namespace degitx::net::detail
