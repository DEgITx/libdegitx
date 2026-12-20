#pragma once

// TCP: TcpSocket (a connection) and TcpListener.
//
//   const net::Address any{net::IpAddress::any(net::IpFamily::v4), 8080};
//   DEGITX_CO_TRY_ASSIGN(net::TcpListener listener, net::TcpListener::listen(loop, any));
//   DEGITX_CO_TRY_ASSIGN(net::TcpSocket client, co_await listener.accept());
//
//   DEGITX_CO_TRY_ASSIGN(net::TcpSocket socket, co_await net::TcpSocket::connect(address));
//   DEGITX_CO_TRY(co_await socket.write_all("ping"));
//   DEGITX_CO_TRY_ASSIGN(std::size_t n, co_await socket.read_some(buffer));   // 0: end of stream
//
//   // The same from callbacks:
//   DEGITX_TRY_ASSIGN(socket_, net::TcpSocket::start_connect(loop, address));
//   DEGITX_TRY(socket_.watch(async::Interest::write, [this](async::IoEvents events) {
//       if (Status connected = socket_.finish_connect(events); !connected) { ... }
//       ... socket_.watch(async::Interest::read, ...) and try_read_some() from there
//   }));
//
// Sockets are non-blocking, belong to one event loop (the loop of the task that connected or of
// the listener) and are used from that loop's thread only. The task operations wait through
// async::Readiness, so they are cancellable (Errc::cancelled) and take a time limit with
// async::with_timeout. One task may read while another writes; two reads (or two writes) at once
// are a checked failure. Callback code uses watch() and the try_ operations, which never wait.
//
// Operations that return a Task refer to the socket and to the buffers passed: both must outlive
// the task (await it at once). An operation that fails or is cancelled part-way has transferred
// an unknown part of the data; write_all(SendBuffer&) keeps what was not sent in the buffer.
//
// Errors are OS errors with their Errc category (connection_refused, connection_reset,
// timed_out, ...); the end of the stream is not an error (read_some returns 0). Closing a socket
// (or destroying it) needs no task waiting on it.

#include <degitx/async/event_loop.hpp>
#include <degitx/async/socket_handle.hpp>
#include <degitx/async/task.hpp>
#include <degitx/core/export.hpp>
#include <degitx/core/result.hpp>
#include <degitx/net/address.hpp>
#include <degitx/net/detail/owned_socket.hpp>
#include <degitx/net/io.hpp>
#include <degitx/net/receive_buffer.hpp>
#include <degitx/net/send_buffer.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace degitx::net {

// What the kernel measures on a connection (TcpSocket::info). Rates are bytes per second.
struct TcpInfo {
    std::chrono::microseconds round_trip{0}; // smoothed; 0 before the first measurement
    std::chrono::microseconds min_round_trip{0};
    std::uint64_t congestion_window = 0; // bytes
    std::uint64_t bytes_in_flight = 0;   // sent and not acknowledged, those taken for lost excluded
    std::uint64_t bytes_unsent = 0;      // written to the socket and not sent yet
    std::uint64_t bytes_acknowledged = 0;
    std::uint64_t bytes_retransmitted = 0;
    // nullopt: not paced.
    std::optional<std::uint64_t> pacing_rate;
    // The latest measurement of what the path delivers; 0 before the first. nullopt: this kernel
    // measures none.
    std::optional<std::uint64_t> delivery_rate;
    // The sender had less to send than the path took when `delivery_rate` was measured, so the path
    // may carry more.
    bool app_limited = false;
};

class TcpSocket {
public:
    // What read_some(ReceiveBuffer&) prepares by default.
    static constexpr std::size_t kReadChunk = std::size_t{16} * 1024;

    // Not open.
    TcpSocket() noexcept = default;

    // Takes a connected, non-blocking socket for use on `loop`. Errc::invalid_argument for
    // kInvalidSocket.
    [[nodiscard]] DEGITX_API static Result<TcpSocket> adopt(async::EventLoop& loop,
                                                            async::SocketHandle socket);

    // Connects to `address` on the task's loop. Cancellable; with_timeout bounds it (an
    // unreachable host otherwise takes the OS's connect timeout, minutes on some systems). To
    // connect by name or to several addresses, use net::connect().
    [[nodiscard]] DEGITX_API static async::Task<Result<TcpSocket>> connect(Address address);

    // Starts connecting to `address` and returns at once, for callback code. The socket becomes
    // writable when the attempt ends: watch it for Interest::write, then call finish_connect().
    // Nothing else bounds the attempt; closing the socket gives it up.
    [[nodiscard]] DEGITX_API static Result<TcpSocket> start_connect(async::EventLoop& loop,
                                                                    const Address& address);
    // How the attempt ended: success, or why it failed. `events`: what the watch reported.
    [[nodiscard]] DEGITX_API Status finish_connect(async::IoEvents events);

    [[nodiscard]] bool is_open() const noexcept { return socket_.is_open(); }
    [[nodiscard]] async::SocketHandle native_handle() const noexcept { return socket_.get(); }
    // The loop the socket belongs to (null if not open).
    [[nodiscard]] async::EventLoop* loop() const noexcept { return socket_.loop(); }

    // --- Reading --------------------------------------------------------------------------

    // Reads what is available (at least one byte), waiting for it if there is none. 0: the
    // peer ended the stream (or `buffer` is empty).
    [[nodiscard]] DEGITX_API async::Task<Result<std::size_t>> read_some(MutableBuffer buffer);
    // Reads into the free space of `buffer` (prepare(min_space), then commit).
    [[nodiscard]] DEGITX_API async::Task<Result<std::size_t>>
    read_some(ReceiveBuffer& buffer, std::size_t min_space = kReadChunk);
    // Reads exactly buffer.size() bytes; Errc::closed if the stream ends first.
    [[nodiscard]] DEGITX_API async::Task<Status> read_exact(MutableBuffer buffer);
    // Reads without waiting.
    [[nodiscard]] DEGITX_API Result<IoResult> try_read_some(MutableBuffer buffer);

    // --- Writing --------------------------------------------------------------------------

    // Writes everything, waiting for the send buffer when it is full.
    [[nodiscard]] DEGITX_API async::Task<Status> write_all(ConstBuffer data);
    [[nodiscard]] DEGITX_API async::Task<Status> write_all(std::string_view text);
    // Writes the buffers in order with vectored calls.
    [[nodiscard]] DEGITX_API async::Task<Status> write_all(std::span<const ConstBuffer> buffers);
    // Writes and drains `buffer` (what is sent is popped from it).
    [[nodiscard]] DEGITX_API async::Task<Status> write_all(SendBuffer& buffer);
    // Writes what fits now (at least one byte), waiting until something fits.
    [[nodiscard]] DEGITX_API async::Task<Result<std::size_t>> write_some(ConstBuffer data);
    // Writes without waiting.
    [[nodiscard]] DEGITX_API Result<IoResult> try_write_some(ConstBuffer data);
    [[nodiscard]] DEGITX_API Result<IoResult>
    try_write_vectored(std::span<const ConstBuffer> buffers);

    // --- Callbacks ------------------------------------------------------------------------

    // Calls `callback` while the socket is ready for `interest`, instead of tasks waiting for it
    // (EventLoop::watch; use the try_ operations in the callback). The socket owns the watch:
    // it moves with the socket and ends with unwatch(), close() or destruction, which the
    // callback may do itself. Watching again replaces the callback. Until unwatch() no task may
    // wait on the socket, and none may be waiting now (DEGITX_CHECK).
    [[nodiscard]] Status watch(async::Interest interest, async::EventLoop::IoCallback callback) {
        return socket_.watch(interest, std::move(callback));
    }
    // Changes what the callback waits for; Interest::none pauses it. The socket must be watched.
    [[nodiscard]] Status set_interest(async::Interest interest) {
        return socket_.set_interest(interest);
    }
    void unwatch() noexcept { socket_.unwatch(); }

    // --- Connection -----------------------------------------------------------------------

    // Ends the outgoing stream (the peer reads its end); reading goes on.
    [[nodiscard]] DEGITX_API Status shutdown_write();
    // Closes the socket; the OS still delivers what was written (a graceful close).
    void close() noexcept { socket_.close(); }
    // Closes with a reset: unsent data is dropped and the peer sees connection_reset.
    DEGITX_API void close_with_reset() noexcept;

    [[nodiscard]] DEGITX_API Result<Address> local_address() const;
    [[nodiscard]] DEGITX_API Result<Address> peer_address() const;

    // What the kernel measures on the connection, by one system call (TCP_INFO). Linux and Android;
    // Errc::unsupported elsewhere. What an older kernel does not count is 0.
    [[nodiscard]] DEGITX_API Result<TcpInfo> info() const;

    // TCP_NODELAY: send small writes at once instead of coalescing them (Nagle).
    [[nodiscard]] DEGITX_API Status set_no_delay(bool enabled);
    // SO_KEEPALIVE with the OS's timing.
    [[nodiscard]] DEGITX_API Status set_keep_alive(bool enabled);
    // SO_RCVBUF / SO_SNDBUF: the OS may round or cap the value.
    [[nodiscard]] DEGITX_API Status set_receive_buffer_size(int bytes);
    [[nodiscard]] DEGITX_API Status set_send_buffer_size(int bytes);
    // TCP_NOTSENT_LOWAT: the socket takes more data (and is writable) only while it holds fewer
    // than `bytes` not sent yet. What waits then waits in the caller's queue, where it can still
    // be reordered or dropped. Nothing happens on Windows, which has no such option.
    [[nodiscard]] DEGITX_API Status set_unsent_limit(int bytes);

private:
    friend class TcpListener;

    explicit TcpSocket(detail::OwnedSocket socket) noexcept : socket_(std::move(socket)) {}

    detail::OwnedSocket socket_;
};

struct ListenOptions {
    // Pending connections the OS queues before accept().
    int backlog = 128;
    // For an IPv6 address: also accept IPv4 connections (peers have IPv4 addresses). Off by
    // default, the same on every OS.
    bool dual_stack = false;
};

class TcpListener {
public:
    // Not open.
    TcpListener() noexcept = default;

    // Binds `address` (port 0: any free port, see local_address()) and listens, for use on
    // `loop`. On POSIX the address is reusable while old connections linger in TIME_WAIT; on
    // Windows it is bound exclusively. Errc::address_in_use if taken, or if Windows keeps the port
    // for itself (Hyper-V and WSL reserve ranges of them).
    [[nodiscard]] DEGITX_API static Result<TcpListener>
    listen(async::EventLoop& loop, const Address& address, const ListenOptions& options = {});

    // The next connection, waiting for one. The socket belongs to the listener's loop.
    [[nodiscard]] DEGITX_API async::Task<Result<TcpSocket>> accept();
    // The next pending connection, nullopt if there is none.
    [[nodiscard]] DEGITX_API Result<std::optional<TcpSocket>> try_accept();

    // Callbacks instead of tasks: see TcpSocket::watch.
    [[nodiscard]] Status watch(async::Interest interest, async::EventLoop::IoCallback callback) {
        return socket_.watch(interest, std::move(callback));
    }
    [[nodiscard]] Status set_interest(async::Interest interest) {
        return socket_.set_interest(interest);
    }
    void unwatch() noexcept { socket_.unwatch(); }

    [[nodiscard]] DEGITX_API Result<Address> local_address() const;

    [[nodiscard]] bool is_open() const noexcept { return socket_.is_open(); }
    [[nodiscard]] async::SocketHandle native_handle() const noexcept { return socket_.get(); }
    [[nodiscard]] async::EventLoop* loop() const noexcept { return socket_.loop(); }
    void close() noexcept { socket_.close(); }

private:
    explicit TcpListener(detail::OwnedSocket socket) noexcept : socket_(std::move(socket)) {}

    detail::OwnedSocket socket_;
};

} // namespace degitx::net
