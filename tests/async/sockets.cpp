#include "async/sockets.hpp"

#include <degitx/core/assert.hpp>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#endif

#include <array>
#include <cstring>

namespace degitx::async::test {
namespace {

#if defined(_WIN32)
using NativeSocket = SOCKET;
using Length = int;

[[nodiscard]] NativeSocket native(SocketHandle handle) noexcept {
    return static_cast<SOCKET>(handle);
}

[[nodiscard]] int last_error() noexcept {
    return ::WSAGetLastError();
}

[[nodiscard]] bool would_block(int error) noexcept {
    return error == WSAEWOULDBLOCK;
}

[[nodiscard]] bool in_progress(int error) noexcept {
    return error == WSAEWOULDBLOCK;
}

void init_sockets() {
    static const bool initialized = [] {
        WSADATA data{};
        return ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }();
    DEGITX_CHECK(initialized);
}

void make_nonblocking(NativeSocket socket) {
    u_long on = 1;
    DEGITX_CHECK(::ioctlsocket(socket, static_cast<long>(FIONBIO), &on) == 0);
}

void close_native(NativeSocket socket) noexcept {
    ::closesocket(socket);
}

constexpr NativeSocket kBad = INVALID_SOCKET;
#else
using NativeSocket = int;
using Length = socklen_t;

[[nodiscard]] NativeSocket native(SocketHandle handle) noexcept {
    return static_cast<int>(handle);
}

[[nodiscard]] int last_error() noexcept {
    return errno;
}

[[nodiscard]] bool would_block(int error) noexcept {
#if EAGAIN == EWOULDBLOCK
    return error == EAGAIN; // GCC -Wlogical-op rejects comparing with the same value twice
#else
    return error == EAGAIN || error == EWOULDBLOCK;
#endif
}

[[nodiscard]] bool in_progress(int error) noexcept {
    return error == EINPROGRESS;
}

void init_sockets() {}

void make_nonblocking(NativeSocket socket) {
    const int flags = ::fcntl(socket, F_GETFL); // NOLINT(cppcoreguidelines-pro-type-vararg)
    DEGITX_CHECK(flags >= 0);
    DEGITX_CHECK(::fcntl(socket, F_SETFL, flags | O_NONBLOCK) ==
                 0);                      // NOLINT(cppcoreguidelines-pro-type-vararg)
    ::fcntl(socket, F_SETFD, FD_CLOEXEC); // NOLINT(cppcoreguidelines-pro-type-vararg)
}

void close_native(NativeSocket socket) noexcept {
    ::close(socket);
}

constexpr NativeSocket kBad = -1;
#endif

[[nodiscard]] SocketHandle handle(NativeSocket socket) noexcept {
    return socket == kBad ? kInvalidSocket : static_cast<SocketHandle>(socket);
}

[[nodiscard]] sockaddr_in loopback(std::uint16_t port) noexcept {
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return address;
}

[[nodiscard]] std::uint16_t bound_port(NativeSocket socket) {
    sockaddr_in address{};
    Length length = sizeof(address);
    DEGITX_CHECK(::getsockname(socket, reinterpret_cast<sockaddr*>(&address), &length) == 0);
    return ntohs(address.sin_port);
}

} // namespace

void Socket::close() noexcept {
    if (handle_ != kInvalidSocket) {
        close_native(native(std::exchange(handle_, kInvalidSocket)));
    }
}

Socket make_listener(std::uint16_t& port) {
    init_sockets();
    const NativeSocket socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    DEGITX_CHECK(socket != kBad);
    Socket owned(handle(socket));
    const sockaddr_in address = loopback(0);
    DEGITX_CHECK(::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
    DEGITX_CHECK(::listen(socket, 16) == 0);
    make_nonblocking(socket);
    port = bound_port(socket);
    return owned;
}

Socket start_connect(std::uint16_t port) {
    init_sockets();
    const NativeSocket socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    DEGITX_CHECK(socket != kBad);
    Socket owned(handle(socket));
    make_nonblocking(socket);
    const sockaddr_in address = loopback(port);
    if (::connect(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        const int error = last_error();
        DEGITX_CHECK_MSG(in_progress(error), "connect: {}", error);
    }
    return owned;
}

Socket accept_one(const Socket& listener) {
    const NativeSocket socket = ::accept(native(listener.get()), nullptr, nullptr);
    if (socket == kBad) {
        return Socket();
    }
    make_nonblocking(socket);
    return Socket(handle(socket));
}

TcpPair make_tcp_pair() {
    std::uint16_t port = 0;
    const Socket listener = make_listener(port);
    Socket client = start_connect(port);
    Socket server;
    // Loopback connects complete quickly; poll accept for up to two seconds.
    for (int i = 0; i < 2000 && !server.valid(); ++i) {
        server = accept_one(listener);
        if (!server.valid()) {
#if defined(_WIN32)
            ::Sleep(1);
#else
            ::usleep(1000);
#endif
        }
    }
    DEGITX_CHECK(server.valid());
    const int one = 1;
    ::setsockopt(native(client.get()), IPPROTO_TCP, TCP_NODELAY,
                 reinterpret_cast<const char*>(&one), sizeof(one));
    ::setsockopt(native(server.get()), IPPROTO_TCP, TCP_NODELAY,
                 reinterpret_cast<const char*>(&one), sizeof(one));
    return TcpPair{.a = std::move(client), .b = std::move(server)};
}

Socket make_udp(std::uint16_t& port) {
    init_sockets();
    const NativeSocket socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    DEGITX_CHECK(socket != kBad);
    Socket owned(handle(socket));
    const sockaddr_in address = loopback(0);
    DEGITX_CHECK(::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
    make_nonblocking(socket);
    port = bound_port(socket);
    return owned;
}

bool send_datagram(const Socket& socket, std::uint16_t port, std::string_view data) {
    const sockaddr_in address = loopback(port);
#if defined(_WIN32)
    const int length = static_cast<int>(data.size());
#else
    const std::size_t length = data.size();
#endif
    const auto sent = ::sendto(native(socket.get()), data.data(), length, 0,
                               reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    return sent >= 0 && static_cast<std::size_t>(sent) == data.size();
}

std::ptrdiff_t send_some(const Socket& socket, std::string_view data) {
#if defined(_WIN32)
    const int sent = ::send(native(socket.get()), data.data(), static_cast<int>(data.size()), 0);
#else
    const ssize_t sent = ::send(native(socket.get()), data.data(), data.size(), MSG_NOSIGNAL);
#endif
    if (sent >= 0) {
        return static_cast<std::ptrdiff_t>(sent);
    }
    return would_block(last_error()) ? -1 : -2;
}

std::ptrdiff_t receive_some(const Socket& socket, std::span<char> buffer) {
#if defined(_WIN32)
    const int received =
        ::recv(native(socket.get()), buffer.data(), static_cast<int>(buffer.size()), 0);
#else
    const ssize_t received = ::recv(native(socket.get()), buffer.data(), buffer.size(), 0);
#endif
    if (received >= 0) {
        return static_cast<std::ptrdiff_t>(received);
    }
    return would_block(last_error()) ? -1 : -2;
}

std::size_t drain(const Socket& socket) {
    std::array<char, 4096> buffer{};
    std::size_t total = 0;
    for (;;) {
        const std::ptrdiff_t received = receive_some(socket, buffer);
        if (received <= 0) {
            return total;
        }
        total += static_cast<std::size_t>(received);
    }
}

int pending_error(const Socket& socket) {
    int error = 0;
    Length length = sizeof(error);
    ::getsockopt(native(socket.get()), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error),
                 &length);
    return error;
}

void set_buffer_sizes(const Socket& socket, int send, int receive) {
    DEGITX_CHECK(::setsockopt(native(socket.get()), SOL_SOCKET, SO_SNDBUF,
                              reinterpret_cast<const char*>(&send), sizeof(send)) == 0);
    DEGITX_CHECK(::setsockopt(native(socket.get()), SOL_SOCKET, SO_RCVBUF,
                              reinterpret_cast<const char*>(&receive), sizeof(receive)) == 0);
}

void close_with_reset(Socket& socket) {
    linger option{};
    option.l_onoff = 1;
    option.l_linger = 0;
    ::setsockopt(native(socket.get()), SOL_SOCKET, SO_LINGER,
                 reinterpret_cast<const char*>(&option), sizeof(option));
    socket.close();
}

} // namespace degitx::async::test
