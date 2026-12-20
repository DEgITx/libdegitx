// TcpSocket and TcpListener over loopback, on every event loop backend.

#include <degitx/async/sleep.hpp>
#include <degitx/async/task.hpp>
#include <degitx/async/timeout.hpp>
#include <degitx/async/when.hpp>
#include <degitx/net/stream.hpp>
#include <degitx/net/tcp.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "async/loop_fixture.hpp"
#include "async/sockets.hpp"

namespace degitx::net {
namespace {

using namespace std::chrono_literals;
using async::Task;

static_assert(Stream<TcpSocket>);

class TcpTest : public async::test::LoopTest {};

INSTANTIATE_TEST_SUITE_P(Backends, TcpTest, ::testing::ValuesIn(async::test::backends()),
                         async::test::backend_name);

const Address kLoopbackAnyPort{IpAddress::loopback(IpFamily::v4), 0};

std::span<const std::byte> bytes(std::string_view text) {
    return std::as_bytes(std::span(text));
}

std::string text(std::span<const std::byte> data) {
    return {reinterpret_cast<const char*>(data.data()), data.size()};
}

// Accepts one connection and echoes it until the peer ends its stream.
Task<Status> echo_one(TcpListener* listener) {
    DEGITX_CO_TRY_ASSIGN(TcpSocket peer, co_await listener->accept());
    std::array<std::byte, 4096> buffer{};
    while (true) {
        DEGITX_CO_TRY_ASSIGN(const std::size_t n, co_await peer.read_some(buffer));
        if (n == 0) {
            break;
        }
        DEGITX_CO_TRY(co_await peer.write_all(std::span(buffer).first(n)));
    }
    co_return peer.shutdown_write();
}

// Reads until the end of the stream.
Task<Result<std::string>> read_to_end(TcpSocket* socket) {
    ReceiveBuffer buffer;
    while (true) {
        DEGITX_CO_TRY_ASSIGN(const std::size_t n, co_await socket->read_some(buffer));
        if (n == 0) {
            co_return std::string(buffer.text());
        }
    }
}

TEST_P(TcpTest, ConnectsAndEchoes) {
    const auto loop = make_loop();
    TcpListener listener = TcpListener::listen(*loop, kLoopbackAnyPort).value();
    const Address target = listener.local_address().value();
    EXPECT_EQ(target.ip, IpAddress::loopback(IpFamily::v4));
    EXPECT_NE(target.port, 0);

    const auto client = [](Address remote) -> Task<Result<std::string>> {
        DEGITX_CO_TRY_ASSIGN(TcpSocket socket, co_await TcpSocket::connect(remote));
        EXPECT_EQ(socket.peer_address().value(), remote);
        EXPECT_EQ(socket.local_address().value().ip, IpAddress::loopback(IpFamily::v4));
        DEGITX_CO_TRY(co_await socket.write_all("hello, "));
        DEGITX_CO_TRY(co_await socket.write_all(bytes("echo")));
        DEGITX_CO_TRY(socket.shutdown_write());
        co_return co_await read_to_end(&socket);
    };
    auto [served, echoed] =
        async::sync_wait(*loop, async::when_all(echo_one(&listener), client(target)));
    EXPECT_TRUE(served.has_value()) << served.error().message();
    ASSERT_TRUE(echoed.has_value()) << echoed.error().message();
    EXPECT_EQ(*echoed, "hello, echo");
}

constexpr std::size_t kTotal = std::size_t{8} * 1024 * 1024;

// A pattern that tells misplaced bytes apart.
char pattern(std::size_t i) {
    return static_cast<char>('a' + ((i * 7) % 26));
}

TEST_P(TcpTest, TransfersMegabytesWithBackpressure) {
    const auto loop = make_loop();
    TcpListener listener = TcpListener::listen(*loop, kLoopbackAnyPort).value();
    const Address target = listener.local_address().value();

    const auto sender = [](Address remote) -> Task<Status> {
        DEGITX_CO_TRY_ASSIGN(TcpSocket socket, co_await TcpSocket::connect(remote));
        DEGITX_CO_TRY(socket.set_send_buffer_size(64 * 1024));
        std::string all(kTotal, '\0');
        for (std::size_t i = 0; i < all.size(); ++i) {
            all[i] = pattern(i);
        }
        const std::string_view view(all);
        // A third through a SendBuffer (copies and an adopted string)...
        SendBuffer out;
        const std::size_t third = kTotal / 3;
        out.append(view.substr(0, 100));
        out.append(std::string(view.substr(100, third - 100)));
        DEGITX_CO_TRY(co_await socket.write_all(out));
        EXPECT_TRUE(out.empty());
        // ...a third as several buffers at once (vectored writes)...
        std::vector<ConstBuffer> pieces;
        for (std::size_t at = third; at < 2 * third; at += 10'000) {
            pieces.push_back(bytes(view.substr(at, std::min<std::size_t>(10'000, 2 * third - at))));
        }
        pieces.insert(pieces.begin() + 3, ConstBuffer()); // an empty one is skipped
        DEGITX_CO_TRY(co_await socket.write_all(std::span<const ConstBuffer>(pieces)));
        // ...and the rest in one call.
        DEGITX_CO_TRY(co_await socket.write_all(bytes(view.substr(2 * third))));
        co_return socket.shutdown_write();
    };
    const auto receiver = [](TcpListener* acceptor) -> Task<Result<std::size_t>> {
        DEGITX_CO_TRY_ASSIGN(TcpSocket socket, co_await acceptor->accept());
        DEGITX_CO_TRY(socket.set_receive_buffer_size(64 * 1024));
        ReceiveBuffer buffer;
        std::size_t received = 0;
        while (true) {
            DEGITX_CO_TRY_ASSIGN(const std::size_t n, co_await socket.read_some(buffer, 7000));
            if (n == 0) {
                co_return received;
            }
            const std::string_view data = buffer.text();
            for (std::size_t i = 0; i < data.size(); ++i) {
                if (data[i] != pattern(received + i)) {
                    co_return Error(Errc::data_corrupted, "unexpected byte");
                }
            }
            received += data.size();
            buffer.consume(data.size());
        }
    };
    auto [sent, received] =
        async::sync_wait(*loop, async::when_all(sender(target), receiver(&listener)));
    EXPECT_TRUE(sent.has_value()) << sent.error().message();
    ASSERT_TRUE(received.has_value()) << received.error().message();
    EXPECT_EQ(*received, kTotal);
}

TEST_P(TcpTest, ReadExactReportsAnEarlyEnd) {
    const auto loop = make_loop();
    TcpListener listener = TcpListener::listen(*loop, kLoopbackAnyPort).value();
    const auto server = [](TcpListener* acceptor) -> Task<Status> {
        DEGITX_CO_TRY_ASSIGN(TcpSocket peer, co_await acceptor->accept());
        DEGITX_CO_TRY(co_await peer.write_all("abcde12"));
        co_return Status(); // closed here
    };
    const auto client = [](Address remote) -> Task<Result<std::string>> {
        DEGITX_CO_TRY_ASSIGN(TcpSocket socket, co_await TcpSocket::connect(remote));
        std::array<std::byte, 5> first{};
        DEGITX_CO_TRY(co_await socket.read_exact(first));
        std::array<std::byte, 5> second{};
        const Status rest = co_await socket.read_exact(second);
        EXPECT_EQ(rest.error(), Errc::closed);
        co_return text(first);
    };
    auto [served, read] = async::sync_wait(
        *loop, async::when_all(server(&listener), client(listener.local_address().value())));
    EXPECT_TRUE(served.has_value());
    EXPECT_EQ(read.value(), "abcde");
}

TEST_P(TcpTest, ConnectionRefused) {
    const auto loop = make_loop();
    Address target;
    {
        const TcpListener listener = TcpListener::listen(*loop, kLoopbackAnyPort).value();
        target = listener.local_address().value();
    }
    const Result<TcpSocket> socket = async::sync_wait(*loop, TcpSocket::connect(target));
    ASSERT_FALSE(socket.has_value());
    EXPECT_EQ(socket.error(), Errc::connection_refused) << socket.error().message();
    EXPECT_NE(socket.error().message().find("connecting to 127.0.0.1:"), std::string::npos)
        << socket.error().message();
}

TEST_P(TcpTest, WaitsAreCancellable) {
    const auto loop = make_loop();
    TcpListener listener = TcpListener::listen(*loop, kLoopbackAnyPort).value();
    // Nobody connects: accept times out.
    EXPECT_EQ(async::sync_wait(*loop, async::with_timeout(listener.accept(), 20ms)).error(),
              Errc::timed_out);

    const auto scenario = [](TcpListener* acceptor) -> Task<Status> {
        DEGITX_CO_TRY_ASSIGN(TcpSocket client,
                             co_await TcpSocket::connect(acceptor->local_address().value()));
        DEGITX_CO_TRY_ASSIGN(TcpSocket server, co_await acceptor->accept());
        std::array<std::byte, 16> buffer{};
        // Nothing sent: the read times out...
        const Result<std::size_t> nothing =
            co_await async::with_timeout(client.read_some(buffer), 20ms);
        EXPECT_EQ(nothing.error(), Errc::timed_out);
        // ...and the socket still works afterwards.
        DEGITX_CO_TRY(co_await server.write_all("late"));
        DEGITX_CO_TRY_ASSIGN(const std::size_t n, co_await client.read_some(buffer));
        EXPECT_EQ(text(std::span(buffer).first(n)), "late");
        co_return Status();
    };
    const Status status = async::sync_wait(*loop, scenario(&listener));
    EXPECT_TRUE(status.has_value()) << status.error().message();
}

TEST_P(TcpTest, ResetIsReported) {
    const auto loop = make_loop();
    TcpListener listener = TcpListener::listen(*loop, kLoopbackAnyPort).value();
    const auto scenario = [](TcpListener* acceptor) -> Task<Result<std::size_t>> {
        DEGITX_CO_TRY_ASSIGN(TcpSocket client,
                             co_await TcpSocket::connect(acceptor->local_address().value()));
        DEGITX_CO_TRY_ASSIGN(TcpSocket server, co_await acceptor->accept());
        server.close_with_reset();
        EXPECT_FALSE(server.is_open());
        std::array<std::byte, 16> buffer{};
        co_return co_await client.read_some(buffer);
    };
    const Result<std::size_t> read = async::sync_wait(*loop, scenario(&listener));
    ASSERT_FALSE(read.has_value());
    EXPECT_EQ(read.error(), Errc::connection_reset) << read.error().message();
}

TEST_P(TcpTest, TryOperationsNeverWait) {
    const auto loop = make_loop();
    TcpListener listener = TcpListener::listen(*loop, kLoopbackAnyPort).value();
    EXPECT_FALSE(listener.try_accept().value().has_value());

    const auto scenario = [](TcpListener* acceptor) -> Task<Status> {
        DEGITX_CO_TRY_ASSIGN(TcpSocket client,
                             co_await TcpSocket::connect(acceptor->local_address().value()));
        DEGITX_CO_TRY_ASSIGN(TcpSocket server, co_await acceptor->accept());
        std::array<std::byte, 8> buffer{};
        DEGITX_CO_TRY_ASSIGN(const IoResult idle, client.try_read_some(buffer));
        EXPECT_TRUE(idle.would_block);
        DEGITX_CO_TRY_ASSIGN(const IoResult empty, client.try_read_some({}));
        EXPECT_FALSE(empty.would_block);
        EXPECT_EQ(empty.bytes, 0U);
        DEGITX_CO_TRY_ASSIGN(const IoResult sent, server.try_write_some(bytes("now")));
        EXPECT_EQ(sent.bytes, 3U);
        const std::array<ConstBuffer, 2> parts = {bytes("ab"), bytes("cd")};
        DEGITX_CO_TRY_ASSIGN(const IoResult vectored, server.try_write_vectored(parts));
        EXPECT_EQ(vectored.bytes, 4U);
        DEGITX_CO_TRY(co_await client.read_exact(std::span(buffer).first(7)));
        EXPECT_EQ(text(std::span(buffer).first(7)), "nowabcd");
        DEGITX_CO_TRY_ASSIGN(const std::size_t some, co_await server.write_some(bytes("x")));
        EXPECT_EQ(some, 1U);
        co_return Status();
    };
    const Status status = async::sync_wait(*loop, scenario(&listener));
    EXPECT_TRUE(status.has_value()) << status.error().message();
}

TEST_P(TcpTest, AdoptsAConnectedSocket) {
    const auto loop = make_loop();
    async::test::TcpPair pair = async::test::make_tcp_pair();
    TcpSocket a = TcpSocket::adopt(*loop, pair.a.release()).value();
    TcpSocket b = TcpSocket::adopt(*loop, pair.b.release()).value();
    EXPECT_EQ(a.loop(), loop.get());
    const auto scenario = [](TcpSocket* left, TcpSocket* right) -> Task<Result<std::string>> {
        DEGITX_CO_TRY(co_await left->write_all("adopted"));
        std::array<std::byte, 7> buffer{};
        DEGITX_CO_TRY(co_await right->read_exact(buffer));
        co_return text(buffer);
    };
    EXPECT_EQ(async::sync_wait(*loop, scenario(&a, &b)).value(), "adopted");
    a.close();
    EXPECT_FALSE(a.is_open());
    EXPECT_EQ(a.loop(), nullptr);
}

TEST_P(TcpTest, MovedSocketsKeepWorking) {
    const auto loop = make_loop();
    TcpListener listener = TcpListener::listen(*loop, kLoopbackAnyPort).value();
    TcpListener moved_listener = std::move(listener);
    EXPECT_FALSE(listener.is_open()); // NOLINT(bugprone-use-after-move): defined state
    const auto scenario = [](TcpListener* acceptor) -> Task<Status> {
        DEGITX_CO_TRY_ASSIGN(TcpSocket client,
                             co_await TcpSocket::connect(acceptor->local_address().value()));
        DEGITX_CO_TRY_ASSIGN(TcpSocket server, co_await acceptor->accept());
        TcpSocket other;
        other = std::move(client);
        DEGITX_CO_TRY(co_await other.write_all("m"));
        std::array<std::byte, 1> buffer{};
        DEGITX_CO_TRY(co_await server.read_exact(buffer));
        co_return Status();
    };
    EXPECT_TRUE(async::sync_wait(*loop, scenario(&moved_listener)).has_value());
}

TEST_P(TcpTest, AddressInUse) {
    const auto loop = make_loop();
    const TcpListener first = TcpListener::listen(*loop, kLoopbackAnyPort).value();
    const Result<TcpListener> second = TcpListener::listen(*loop, first.local_address().value());
    ASSERT_FALSE(second.has_value());
    EXPECT_EQ(second.error(), Errc::address_in_use) << second.error().message();
    EXPECT_NE(second.error().message().find("listening on 127.0.0.1:"), std::string::npos);
}

// A listener comes back on its port at once, though a connection it accepted and closed first
// still waits out TIME_WAIT there: what a program restarted on its configured port meets.
TEST_P(TcpTest, ListensAgainOnAPortItsClosedConnectionsWaitOn) {
    const auto loop = make_loop();
    TcpListener listener = TcpListener::listen(*loop, kLoopbackAnyPort).value();
    const Address address = listener.local_address().value();
    const auto scenario = [](TcpListener* acceptor) -> Task<Status> {
        DEGITX_CO_TRY_ASSIGN(TcpSocket client,
                             co_await TcpSocket::connect(acceptor->local_address().value()));
        DEGITX_CO_TRY_ASSIGN(TcpSocket server, co_await acceptor->accept());
        server.close(); // first: the TIME_WAIT is on the listener's port
        std::array<std::byte, 16> buffer{};
        DEGITX_CO_TRY_ASSIGN(const std::size_t n, co_await client.read_some(buffer));
        EXPECT_EQ(n, 0U);
        client.close();
        static_cast<void>(co_await async::sleep_for(100ms)); // the last FIN in
        co_return Status();
    };
    ASSERT_TRUE(async::sync_wait(*loop, scenario(&listener)).has_value());
    listener.close();
    const Result<TcpListener> again = TcpListener::listen(*loop, address);
    EXPECT_TRUE(again.has_value()) << again.error().message();
}

TEST_P(TcpTest, Options) {
    const auto loop = make_loop();
    TcpListener listener = TcpListener::listen(*loop, kLoopbackAnyPort, {.backlog = 4}).value();
    const auto scenario = [](TcpListener* acceptor) -> Task<Status> {
        DEGITX_CO_TRY_ASSIGN(TcpSocket client,
                             co_await TcpSocket::connect(acceptor->local_address().value()));
        DEGITX_CO_TRY(client.set_no_delay(true));
        DEGITX_CO_TRY(client.set_keep_alive(true));
        DEGITX_CO_TRY(client.set_receive_buffer_size(128 * 1024));
        DEGITX_CO_TRY(client.set_send_buffer_size(128 * 1024));
        DEGITX_CO_TRY(client.set_no_delay(false));
        co_return Status();
    };
    const Status status = async::sync_wait(*loop, scenario(&listener));
    EXPECT_TRUE(status.has_value()) << status.error().message();
}

TEST_P(TcpTest, Info) {
    const auto loop = make_loop();
    TcpListener listener = TcpListener::listen(*loop, kLoopbackAnyPort).value();
    const auto scenario = [](TcpListener* acceptor) -> Task<Status> {
        DEGITX_CO_TRY_ASSIGN(TcpSocket client,
                             co_await TcpSocket::connect(acceptor->local_address().value()));
        DEGITX_CO_TRY_ASSIGN(TcpSocket server, co_await acceptor->accept());
        std::array<std::byte, 10'000> buffer{};
        DEGITX_CO_TRY(co_await client.write_all(buffer));
        DEGITX_CO_TRY(co_await server.read_exact(buffer));
        DEGITX_CO_TRY(co_await server.write_all("got it")); // acknowledges what came, too
        DEGITX_CO_TRY(co_await client.read_exact(std::span(buffer).first(6)));

        DEGITX_CO_TRY_ASSIGN(const TcpInfo info, client.info());
        EXPECT_GT(info.round_trip.count(), 0);
        EXPECT_LT(info.round_trip, 1s);
        EXPECT_LE(info.min_round_trip, 1s);
        EXPECT_GE(info.congestion_window, 10'000U);
        EXPECT_EQ(info.bytes_unsent, 0U);
        EXPECT_EQ(info.bytes_in_flight, 0U);
        // The SYN counts as one.
        EXPECT_GE(info.bytes_acknowledged, 10'000U);
        EXPECT_LE(info.bytes_acknowledged, 10'001U);
        EXPECT_GT(info.delivery_rate.value_or(1), 0U);
        co_return Status();
    };
    const Status status = async::sync_wait(*loop, scenario(&listener));
#if defined(__linux__)
    EXPECT_TRUE(status.has_value()) << status.error().message();
#else
    ASSERT_FALSE(status.has_value());
    EXPECT_EQ(status.error(), Errc::unsupported) << status.error().message();
#endif
}

// IPv6 may be missing on CI machines and containers: those tests skip.
Result<TcpListener> listen_v6(async::EventLoop& loop, const IpAddress& address, bool dual_stack) {
    return TcpListener::listen(loop, Address{address, 0}, {.dual_stack = dual_stack});
}

TEST_P(TcpTest, Ipv6Loopback) {
    const auto loop = make_loop();
    Result<TcpListener> listener = listen_v6(*loop, IpAddress::loopback(IpFamily::v6), false);
    if (!listener) {
        GTEST_SKIP() << "no IPv6: " << listener.error().message();
    }
    const Address target = listener->local_address().value();
    EXPECT_EQ(target.ip, IpAddress::loopback(IpFamily::v6));
    const auto client = [](Address remote) -> Task<Result<std::string>> {
        DEGITX_CO_TRY_ASSIGN(TcpSocket socket, co_await TcpSocket::connect(remote));
        DEGITX_CO_TRY(co_await socket.write_all("six"));
        DEGITX_CO_TRY(socket.shutdown_write());
        co_return co_await read_to_end(&socket);
    };
    auto [served, echoed] =
        async::sync_wait(*loop, async::when_all(echo_one(&*listener), client(target)));
    EXPECT_TRUE(served.has_value());
    EXPECT_EQ(echoed.value(), "six");
}

TEST_P(TcpTest, DualStackListenerSeesIpv4Peers) {
    const auto loop = make_loop();
    Result<TcpListener> listener = listen_v6(*loop, IpAddress::any(IpFamily::v6), true);
    if (!listener) {
        GTEST_SKIP() << "no IPv6: " << listener.error().message();
    }
    const std::uint16_t port = listener->local_address().value().port;
    const auto scenario = [](TcpListener* acceptor,
                             std::uint16_t remote_port) -> Task<Result<Address>> {
        DEGITX_CO_TRY_ASSIGN(
            TcpSocket client,
            co_await TcpSocket::connect(Address{IpAddress::loopback(IpFamily::v4), remote_port}));
        DEGITX_CO_TRY_ASSIGN(TcpSocket server, co_await acceptor->accept());
        co_return server.peer_address();
    };
    const Result<Address> peer = async::sync_wait(*loop, scenario(&*listener, port));
    ASSERT_TRUE(peer.has_value()) << peer.error().message();
    EXPECT_EQ(peer->ip, IpAddress::loopback(IpFamily::v4));
}

TEST(TcpDeathTest, ClosedSocketsAreChecked) {
    TcpSocket socket;
    std::array<std::byte, 4> buffer{};
    EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(socket.try_read_some(buffer)), "closed TcpSocket");
    EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(socket.try_write_some(buffer)), "closed TcpSocket");
    TcpListener listener;
    EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(listener.try_accept()), "closed TcpListener");
}

} // namespace
} // namespace degitx::net
