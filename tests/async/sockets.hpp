#pragma once

// Minimal loopback sockets for the event loop tests and benchmarks (degitx::net comes later).
// An unexpected OS error is a checked failure (DEGITX_CHECK): the test or benchmark dies.

#include <degitx/async/socket_handle.hpp>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <utility>

namespace degitx::async::test {

// An owned socket, closed on destruction.
class Socket {
public:
    Socket() noexcept = default;
    explicit Socket(SocketHandle handle) noexcept : handle_(handle) {}
    Socket(Socket&& other) noexcept : handle_(std::exchange(other.handle_, kInvalidSocket)) {}
    Socket& operator=(Socket&& other) noexcept {
        if (this != &other) {
            close();
            handle_ = std::exchange(other.handle_, kInvalidSocket);
        }
        return *this;
    }
    Socket(const Socket&) = delete;
    Socket& operator=(const Socket&) = delete;
    ~Socket() { close(); }

    [[nodiscard]] SocketHandle get() const noexcept { return handle_; }
    [[nodiscard]] bool valid() const noexcept { return handle_ != kInvalidSocket; }
    // Gives up ownership (the caller closes the socket).
    [[nodiscard]] SocketHandle release() noexcept { return std::exchange(handle_, kInvalidSocket); }
    void close() noexcept;

private:
    SocketHandle handle_ = kInvalidSocket;
};

// Two connected, non-blocking TCP sockets over 127.0.0.1.
struct TcpPair {
    Socket a;
    Socket b;
};
[[nodiscard]] TcpPair make_tcp_pair();

// A non-blocking TCP socket listening on 127.0.0.1; `port` receives its port.
[[nodiscard]] Socket make_listener(std::uint16_t& port);

// A non-blocking TCP socket connecting to 127.0.0.1:`port` (the connect is in progress or done).
[[nodiscard]] Socket start_connect(std::uint16_t port);

// Accepts one pending connection (non-blocking), or returns an invalid socket.
[[nodiscard]] Socket accept_one(const Socket& listener);

// A non-blocking UDP socket bound to 127.0.0.1; `port` receives its port.
[[nodiscard]] Socket make_udp(std::uint16_t& port);
bool send_datagram(const Socket& socket, std::uint16_t port, std::string_view data);

// Bytes sent / received, 0 at the end of stream, -1 if the call would block, -2 on an error.
std::ptrdiff_t send_some(const Socket& socket, std::string_view data);
std::ptrdiff_t receive_some(const Socket& socket, std::span<char> buffer);

// Reads until the call would block; returns the bytes read (the end of stream stops it too).
std::size_t drain(const Socket& socket);

// The pending error of the socket (SO_ERROR), 0 if none.
[[nodiscard]] int pending_error(const Socket& socket);

// Sets SO_SNDBUF and SO_RCVBUF: small ones fill quickly.
void set_buffer_sizes(const Socket& socket, int send, int receive);

// Closes with a reset instead of an orderly shutdown (SO_LINGER 0).
void close_with_reset(Socket& socket);

} // namespace degitx::async::test
