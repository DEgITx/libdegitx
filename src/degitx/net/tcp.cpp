#include <degitx/core/assert.hpp>
#include <degitx/net/platform/socket_api.hpp>
#include <degitx/net/stream.hpp>
#include <degitx/net/tcp.hpp>

#include <algorithm>
#include <array>
#include <format>
#include <utility>

namespace degitx::net {

static_assert(Stream<TcpSocket>);

namespace detail {

Result<OwnedSocket> OwnedSocket::create(async::EventLoop& loop, async::SocketHandle socket) {
    DEGITX_ASSERT_MSG(loop.in_loop_thread(), "socket created outside its loop thread");
    if (socket == async::kInvalidSocket) {
        return Error{Errc::invalid_argument, "not a socket"};
    }
    OwnedSocket owned;
    owned.socket_ = socket;
    owned.loop_ = &loop;
    return owned;
}

void OwnedSocket::close() noexcept {
    if (socket_ != async::kInvalidSocket) {
        // Unregister before closing: the OS may reuse the number at once.
        watch_.reset();
        readiness_.reset();
        close_socket(std::exchange(socket_, async::kInvalidSocket));
        loop_ = nullptr;
    }
}

async::Readiness& OwnedSocket::readiness() {
    DEGITX_CHECK_MSG(!watch_.active(), "a task waits on a socket that a callback watches");
    if (!readiness_.active()) {
        // Cannot fail: nothing is registered with the OS before the first wait.
        readiness_ = async::Readiness::create(*loop_, socket_).value();
    }
    return readiness_;
}

Status OwnedSocket::watch(async::Interest interest, async::EventLoop::IoCallback callback) {
    DEGITX_CHECK_MSG(is_open(), "watch on a closed socket");
    // A registration with the OS outlives the watch or the wait that asked for it.
    watch_.reset();
    readiness_.reset();
    DEGITX_TRY_ASSIGN(watch_, loop_->watch(socket_, interest, std::move(callback)));
    return {};
}

Status OwnedSocket::set_interest(async::Interest interest) {
    DEGITX_CHECK_MSG(watch_.active(), "set_interest on a socket without a watch");
    return watch_.set_interest(interest);
}

} // namespace detail

namespace {

// Opens a socket of `kind` for `family` and prepares waits on `loop`.
[[nodiscard]] Result<detail::OwnedSocket> open_owned(async::EventLoop& loop, IpFamily family,
                                                     detail::SocketKind kind) {
    DEGITX_TRY_ASSIGN(const async::SocketHandle socket, detail::open_socket(family, kind));
    return detail::OwnedSocket::create(loop, socket);
}

[[nodiscard]] Error connect_failed(const Address& address, Error error) {
    return std::move(error).with_context(std::format("connecting to {}", address));
}

} // namespace

// --- TcpSocket -------------------------------------------------------------------------------

Result<TcpSocket> TcpSocket::adopt(async::EventLoop& loop, async::SocketHandle socket) {
    DEGITX_TRY_ASSIGN(detail::OwnedSocket owned, detail::OwnedSocket::create(loop, socket));
    return TcpSocket(std::move(owned));
}

Result<TcpSocket> TcpSocket::start_connect(async::EventLoop& loop, const Address& address) {
    Result<detail::OwnedSocket> socket =
        open_owned(loop, address.ip.family(), detail::SocketKind::tcp);
    if (!socket) {
        return connect_failed(address, std::move(socket).error());
    }
    if (Status status = detail::connect_socket(socket->get(), address); !status) {
        return connect_failed(address, std::move(status).error());
    }
    return TcpSocket(std::move(*socket));
}

Status TcpSocket::finish_connect(async::IoEvents events) {
    DEGITX_CHECK_MSG(is_open(), "finish_connect on a closed TcpSocket");
    return detail::connect_result(socket_.get(), events);
}

async::Task<Result<TcpSocket>> TcpSocket::connect(Address address) {
    async::EventLoop& loop = co_await async::current_loop();
    DEGITX_CO_TRY_ASSIGN(TcpSocket socket, start_connect(loop, address));
    const Result<async::IoEvents> events = co_await socket.socket_.readiness().writable();
    if (!events) {
        co_return connect_failed(address, events.error());
    }
    if (Status status = socket.finish_connect(*events); !status) {
        co_return connect_failed(address, std::move(status).error());
    }
    co_return socket;
}

Result<IoResult> TcpSocket::try_read_some(MutableBuffer buffer) {
    DEGITX_CHECK_MSG(is_open(), "read from a closed TcpSocket");
    if (buffer.empty()) {
        return IoResult::done(0);
    }
    return detail::receive(socket_.get(), buffer);
}

async::Task<Result<std::size_t>> TcpSocket::read_some(MutableBuffer buffer) {
    while (true) {
        DEGITX_CO_TRY_ASSIGN(const IoResult result, try_read_some(buffer));
        if (!result.would_block) {
            co_return result.bytes;
        }
        DEGITX_CO_TRY(co_await socket_.readiness().readable());
    }
}

// NOLINTNEXTLINE(cppcoreguidelines-avoid-reference-coroutine-parameters): outlives the task
async::Task<Result<std::size_t>> TcpSocket::read_some(ReceiveBuffer& buffer,
                                                      std::size_t min_space) {
    const MutableBuffer space = buffer.prepare(std::max<std::size_t>(min_space, 1));
    DEGITX_CO_TRY_ASSIGN(const std::size_t bytes, co_await read_some(space));
    buffer.commit(bytes);
    co_return bytes;
}

async::Task<Status> TcpSocket::read_exact(MutableBuffer buffer) {
    while (!buffer.empty()) {
        DEGITX_CO_TRY_ASSIGN(const std::size_t bytes, co_await read_some(buffer));
        if (bytes == 0) {
            co_return Error(Errc::closed, "the stream ended before the expected bytes");
        }
        buffer = buffer.subspan(bytes);
    }
    co_return Status();
}

Result<IoResult> TcpSocket::try_write_some(ConstBuffer data) {
    DEGITX_CHECK_MSG(is_open(), "write to a closed TcpSocket");
    if (data.empty()) {
        return IoResult::done(0);
    }
    return detail::send(socket_.get(), data);
}

Result<IoResult> TcpSocket::try_write_vectored(std::span<const ConstBuffer> buffers) {
    DEGITX_CHECK_MSG(is_open(), "write to a closed TcpSocket");
    if (buffers.empty()) {
        return IoResult::done(0);
    }
    if (buffers.size() == 1) {
        return try_write_some(buffers.front());
    }
    return detail::send_vectored(socket_.get(), buffers);
}

async::Task<Result<std::size_t>> TcpSocket::write_some(ConstBuffer data) {
    while (true) {
        DEGITX_CO_TRY_ASSIGN(const IoResult result, try_write_some(data));
        if (!result.would_block) {
            co_return result.bytes;
        }
        DEGITX_CO_TRY(co_await socket_.readiness().writable());
    }
}

async::Task<Status> TcpSocket::write_all(ConstBuffer data) {
    while (!data.empty()) {
        DEGITX_CO_TRY_ASSIGN(const IoResult result, try_write_some(data));
        if (result.would_block) {
            DEGITX_CO_TRY(co_await socket_.readiness().writable());
            continue;
        }
        data = data.subspan(result.bytes);
    }
    co_return Status();
}

async::Task<Status> TcpSocket::write_all(std::string_view text) {
    co_return co_await write_all(std::as_bytes(std::span(text)));
}

async::Task<Status> TcpSocket::write_all(std::span<const ConstBuffer> buffers) {
    std::array<ConstBuffer, kMaxIoBuffers> batch{};
    std::size_t index = 0;  // the first buffer not fully written
    std::size_t offset = 0; // bytes of it already written
    while (true) {
        // Skip empty buffers so that a batch never starts with one.
        while (index < buffers.size() && offset == buffers[index].size()) {
            ++index;
            offset = 0;
        }
        if (index == buffers.size()) {
            co_return Status();
        }
        std::size_t count = 0;
        for (std::size_t i = index; i < buffers.size() && count < batch.size(); ++i) {
            batch[count++] = i == index ? buffers[i].subspan(offset) : buffers[i];
        }
        DEGITX_CO_TRY_ASSIGN(const IoResult result,
                             try_write_vectored(std::span(batch.data(), count)));
        if (result.would_block) {
            DEGITX_CO_TRY(co_await socket_.readiness().writable());
            continue;
        }
        std::size_t written = result.bytes;
        while (written > 0) {
            const std::size_t left = buffers[index].size() - offset;
            if (written < left) {
                offset += written;
                break;
            }
            written -= left;
            ++index;
            offset = 0;
        }
    }
}

// NOLINTNEXTLINE(cppcoreguidelines-avoid-reference-coroutine-parameters): outlives the task
async::Task<Status> TcpSocket::write_all(SendBuffer& buffer) {
    std::array<ConstBuffer, kMaxIoBuffers> batch{};
    while (!buffer.empty()) {
        const std::size_t count = buffer.gather(batch);
        DEGITX_CO_TRY_ASSIGN(const IoResult result,
                             try_write_vectored(std::span(batch.data(), count)));
        if (result.would_block) {
            DEGITX_CO_TRY(co_await socket_.readiness().writable());
            continue;
        }
        buffer.pop_front(result.bytes);
    }
    co_return Status();
}

Status TcpSocket::shutdown_write() {
    DEGITX_CHECK_MSG(is_open(), "shutdown of a closed TcpSocket");
    return detail::shutdown_send(socket_.get());
}

void TcpSocket::close_with_reset() noexcept {
    if (is_open()) {
        // Best effort: if the option cannot be set, the close is graceful.
        static_cast<void>(detail::set_option(socket_.get(), detail::SocketOption::linger_reset, 1));
        socket_.close();
    }
}

Result<Address> TcpSocket::local_address() const {
    DEGITX_CHECK_MSG(is_open(), "local_address of a closed TcpSocket");
    return detail::local_address(socket_.get());
}

Result<TcpInfo> TcpSocket::info() const {
    DEGITX_CHECK_MSG(is_open(), "info of a closed TcpSocket");
    return detail::tcp_info(socket_.get());
}

Result<Address> TcpSocket::peer_address() const {
    DEGITX_CHECK_MSG(is_open(), "peer_address of a closed TcpSocket");
    return detail::peer_address(socket_.get());
}

Status TcpSocket::set_no_delay(bool enabled) {
    DEGITX_CHECK_MSG(is_open(), "option of a closed TcpSocket");
    return detail::set_option(socket_.get(), detail::SocketOption::no_delay, enabled ? 1 : 0);
}

Status TcpSocket::set_keep_alive(bool enabled) {
    DEGITX_CHECK_MSG(is_open(), "option of a closed TcpSocket");
    return detail::set_option(socket_.get(), detail::SocketOption::keep_alive, enabled ? 1 : 0);
}

Status TcpSocket::set_receive_buffer_size(int bytes) {
    DEGITX_CHECK_MSG(is_open(), "option of a closed TcpSocket");
    return detail::set_option(socket_.get(), detail::SocketOption::receive_buffer, bytes);
}

Status TcpSocket::set_send_buffer_size(int bytes) {
    DEGITX_CHECK_MSG(is_open(), "option of a closed TcpSocket");
    return detail::set_option(socket_.get(), detail::SocketOption::send_buffer, bytes);
}

Status TcpSocket::set_unsent_limit(int bytes) {
    DEGITX_CHECK_MSG(is_open(), "option of a closed TcpSocket");
    return detail::set_option(socket_.get(), detail::SocketOption::unsent_limit, bytes);
}

// --- TcpListener -----------------------------------------------------------------------------

Result<TcpListener> TcpListener::listen(async::EventLoop& loop, const Address& address,
                                        const ListenOptions& options) {
    const auto failed = [&address](Error error) {
        return std::move(error).with_context(std::format("listening on {}", address));
    };
    Result<detail::OwnedSocket> socket =
        open_owned(loop, address.ip.family(), detail::SocketKind::tcp);
    if (!socket) {
        return failed(std::move(socket).error());
    }
    const async::SocketHandle handle = socket->get();
    Status status = detail::set_option(handle, detail::SocketOption::reuse_address, 1);
    if (status) {
        status = detail::set_option(handle, detail::SocketOption::exclusive_address, 1);
    }
    if (status && address.ip.is_v6()) {
        status =
            detail::set_option(handle, detail::SocketOption::v6_only, options.dual_stack ? 0 : 1);
    }
    if (status) {
        status = detail::bind_socket(handle, address);
    }
    if (status) {
        status = detail::listen_socket(handle, std::max(options.backlog, 1));
    }
    if (!status) {
        return failed(std::move(status).error());
    }
    return TcpListener(std::move(*socket));
}

Result<std::optional<TcpSocket>> TcpListener::try_accept() {
    DEGITX_CHECK_MSG(is_open(), "accept on a closed TcpListener");
    DEGITX_TRY_ASSIGN(const async::SocketHandle accepted, detail::accept_socket(socket_.get()));
    if (accepted == async::kInvalidSocket) {
        return std::optional<TcpSocket>();
    }
    DEGITX_TRY_ASSIGN(detail::OwnedSocket owned,
                      detail::OwnedSocket::create(*socket_.loop(), accepted));
    return std::optional<TcpSocket>(TcpSocket(std::move(owned)));
}

async::Task<Result<TcpSocket>> TcpListener::accept() {
    while (true) {
        DEGITX_CO_TRY_ASSIGN(std::optional<TcpSocket> socket, try_accept());
        if (socket) {
            co_return std::move(*socket);
        }
        DEGITX_CO_TRY(co_await socket_.readiness().readable());
    }
}

Result<Address> TcpListener::local_address() const {
    DEGITX_CHECK_MSG(is_open(), "local_address of a closed TcpListener");
    return detail::local_address(socket_.get());
}

} // namespace degitx::net
