#pragma once

// The OS socket calls behind TcpSocket, TcpListener and UdpSocket (private; no OS headers).
// Implemented by socket_windows.cpp and socket_posix.cpp, what only UDP has by udp_windows.cpp
// and udp_posix.cpp. Every socket is non-blocking, not
// inherited by child processes, and never raises SIGPIPE. Failures are OS errors (Error with
// the native code); "would block" is IoResult::blocked() or kInvalidSocket from accept.

#include <degitx/async/event_loop.hpp>
#include <degitx/async/socket_handle.hpp>
#include <degitx/core/export.hpp>
#include <degitx/core/function_ref.hpp>
#include <degitx/core/result.hpp>
#include <degitx/net/address.hpp>
#include <degitx/net/io.hpp>
#include <degitx/net/tcp.hpp>
#include <degitx/net/udp.hpp>
#include <degitx/net/udp_batch.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace degitx::net::detail {

using async::kInvalidSocket;
using async::SocketHandle;

enum class SocketKind : std::uint8_t {
    tcp,
    udp,
};

enum class SocketOption : std::uint8_t {
    no_delay,          // TCP_NODELAY
    keep_alive,        // SO_KEEPALIVE
    reuse_address,     // SO_REUSEADDR (POSIX listeners: rebinding past TIME_WAIT)
    share_port,        // SO_REUSEADDR, and SO_REUSEPORT where it exists: several sockets, one port
    exclusive_address, // SO_EXCLUSIVEADDRUSE (Windows listeners: no port hijacking)
    v6_only,           // IPV6_V6ONLY
    broadcast,         // SO_BROADCAST
    receive_buffer,    // SO_RCVBUF
    send_buffer,       // SO_SNDBUF
    unsent_limit,      // TCP_NOTSENT_LOWAT (not on Windows)
    multicast_hops_v4, // IP_MULTICAST_TTL
    multicast_hops_v6, // IPV6_MULTICAST_HOPS
    multicast_loop_v4, // IP_MULTICAST_LOOP
    multicast_loop_v6, // IPV6_MULTICAST_LOOP
    linger_reset,      // SO_LINGER {1, 0}: close() resets instead of a graceful shutdown
};

[[nodiscard]] Result<SocketHandle> open_socket(IpFamily family, SocketKind kind);
void close_socket(SocketHandle socket) noexcept;

[[nodiscard]] Status set_option(SocketHandle socket, SocketOption option, int value);
[[nodiscard]] Result<int> get_option(SocketHandle socket, SocketOption option);

// A port that cannot be had is Errc::address_in_use, whatever the OS calls it.
[[nodiscard]] Status bind_socket(SocketHandle socket, const Address& address);
[[nodiscard]] Status listen_socket(SocketHandle socket, int backlog);
// Starts connecting. The socket is writable when the attempt ends (at once if it already has);
// then connect_result() tells how, from the events reported and the socket itself.
[[nodiscard]] Status connect_socket(SocketHandle socket, const Address& address);
[[nodiscard]] Status connect_result(SocketHandle socket, async::IoEvents events);
// An accepted socket (non-blocking), or kInvalidSocket if none is pending.
[[nodiscard]] Result<SocketHandle> accept_socket(SocketHandle listener);

[[nodiscard]] Result<IoResult> receive(SocketHandle socket, MutableBuffer buffer);
[[nodiscard]] Result<IoResult> send(SocketHandle socket, ConstBuffer data);
// At most kMaxIoBuffers buffers are passed on.
[[nodiscard]] Result<IoResult> send_vectored(SocketHandle socket,
                                             std::span<const ConstBuffer> buffers);
[[nodiscard]] Status shutdown_send(SocketHandle socket);

[[nodiscard]] Result<Address> local_address(SocketHandle socket);
[[nodiscard]] Result<Address> peer_address(SocketHandle socket);
[[nodiscard]] Result<TcpInfo> tcp_info(SocketHandle socket);

// ---- UDP ----

// `family` is the socket's, so that an IPv6 socket can send to an IPv4 address.
[[nodiscard]] Result<IoResult> send_to(SocketHandle socket, IpFamily family, ConstBuffer data,
                                       const Address& to);

// One message of a batch: `datagrams` of them back to back, each `segment` bytes but the last,
// which the kernel is to cut apart; or a single datagram, with no segment.
struct OutgoingMessage {
    ConstBuffer data;
    const Address* to = nullptr;
    std::uint32_t segment = 0;
    std::uint32_t datagrams = 1;
};

enum class SendFailure : std::uint8_t {
    none,
    would_block,        // no room now
    refused,            // this destination; the messages after it are not affected
    message_not_cut,    // the kernel does not cut this message (its datagrams exceed the MTU)
    segments_not_taken, // it cuts none here (the device or the route cannot)
};

struct SendOutcome {
    std::size_t sent = 0; // messages, from the front
    // Of the message after them. `none` with messages left: ask again from there.
    SendFailure failure = SendFailure::none;
    int error = 0;
};

inline constexpr std::size_t kMaxSendMessages = 64;

// At most kMaxSendMessages, in one system call where the OS has one.
[[nodiscard]] SendOutcome send_messages(SocketHandle socket, IpFamily family,
                                        std::span<const OutgoingMessage> messages);
// The Error for SendOutcome::error.
[[nodiscard]] Error send_error(int error);

// UdpSocket::try_send without the socket. `send_messages` is the function above, or a test's own
// that fails in ways which loopback never does.
struct BatchSender {
    using SendFunction = FunctionRef<SendOutcome(std::span<const OutgoingMessage> messages)>;
    [[nodiscard]] DEGITX_API static UdpSendResult send(UdpSendBatch& batch, UdpOffload& offload,
                                                       SendFunction send_messages);
};

// Receives into the slots from the front, in one system call where the OS has one; returns how
// many were filled, 0 if nothing is pending. `details`: also ask for what travels beside the data
// (the size of merged datagrams, the packet information).
[[nodiscard]] Result<std::size_t> receive_messages(SocketHandle socket,
                                                   std::span<ReceiveSlot> slots, bool details);

// Turns on what the running kernel offers; nothing offered is not a failure.
[[nodiscard]] UdpOffload enable_offload(SocketHandle socket);
// Received datagrams say where they were sent to and which interface they came in on.
[[nodiscard]] Status enable_packet_info(SocketHandle socket, IpFamily family, bool dual_stack);

// `group` is of the socket's family; interface 0 leaves the choice to the OS.
[[nodiscard]] Status join_group(SocketHandle socket, const IpAddress& group,
                                std::uint32_t interface_index);
[[nodiscard]] Status leave_group(SocketHandle socket, const IpAddress& group,
                                 std::uint32_t interface_index);
[[nodiscard]] Status set_multicast_interface(SocketHandle socket, IpFamily family,
                                             std::uint32_t interface_index);

// ---- Names ----

// getaddrinfo (GetAddrInfoW on Windows): the addresses of `host`, without duplicates.
[[nodiscard]] Result<std::vector<IpAddress>> os_resolve(const std::string& host,
                                                        std::optional<IpFamily> family);
// Removes repeated addresses, keeping the first of each (and the order).
void remove_duplicates(std::vector<IpAddress>& addresses);

// WSAStartup once per process on Windows (never undone: sockets may live until exit); nothing
// elsewhere.
[[nodiscard]] Status init_sockets();

} // namespace degitx::net::detail
