// UdpSocket over loopback, on every event loop backend.

#include <degitx/async/task.hpp>
#include <degitx/async/timeout.hpp>
#include <degitx/net/interfaces.hpp>
#include <degitx/net/udp.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "async/loop_fixture.hpp"

#if defined(__linux__)
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace degitx::net {
namespace {

using namespace std::chrono_literals;
using async::Task;

class UdpTest : public async::test::LoopTest {};

INSTANTIATE_TEST_SUITE_P(Backends, UdpTest, ::testing::ValuesIn(async::test::backends()),
                         async::test::backend_name);

const Address kLoopbackAnyPort{.ip = IpAddress::loopback(IpFamily::v4), .port = 0};

std::span<const std::byte> bytes(std::string_view text) {
    return std::as_bytes(std::span(text));
}

TEST_P(UdpTest, SendsAndReceives) {
    const auto loop = make_loop();
    UdpSocket a = UdpSocket::bind(*loop, kLoopbackAnyPort).value();
    UdpSocket b = UdpSocket::bind(*loop, kLoopbackAnyPort).value();
    const Address a_address = a.local_address().value();
    const Address b_address = b.local_address().value();
    EXPECT_NE(a_address.port, b_address.port);

    const auto scenario = [](UdpSocket* left, UdpSocket* right,
                             Address to) -> Task<Result<Datagram>> {
        DEGITX_CO_TRY(co_await left->send_to(bytes("datagram"), to));
        DEGITX_CO_TRY(co_await left->send_to({}, to)); // empty datagrams are datagrams too
        std::array<std::byte, 64> buffer{};
        DEGITX_CO_TRY_ASSIGN(const Datagram first, co_await right->receive_from(buffer));
        EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(buffer.data()), first.size),
                  "datagram");
        DEGITX_CO_TRY_ASSIGN(const Datagram empty, co_await right->receive_from(buffer));
        EXPECT_EQ(empty.size, 0U);
        co_return first;
    };
    const Result<Datagram> received = async::sync_wait(*loop, scenario(&a, &b, b_address));
    ASSERT_TRUE(received.has_value()) << received.error().message();
    EXPECT_EQ(received->from, a_address);
    EXPECT_FALSE(received->truncated);
}

TEST_P(UdpTest, ReportsTruncation) {
    const auto loop = make_loop();
    UdpSocket a = UdpSocket::bind(*loop, kLoopbackAnyPort).value();
    UdpSocket b = UdpSocket::bind(*loop, kLoopbackAnyPort).value();
    const auto scenario = [](UdpSocket* left, UdpSocket* right,
                             Address to) -> Task<Result<Datagram>> {
        DEGITX_CO_TRY(co_await left->send_to(bytes("0123456789abcdef"), to));
        std::array<std::byte, 10> buffer{};
        co_return co_await right->receive_from(buffer);
    };
    const Result<Datagram> received =
        async::sync_wait(*loop, scenario(&a, &b, b.local_address().value()));
    ASSERT_TRUE(received.has_value()) << received.error().message();
    EXPECT_TRUE(received->truncated);
    EXPECT_EQ(received->size, 10U);
}

TEST_P(UdpTest, TryReceiveAndCancellation) {
    const auto loop = make_loop();
    UdpSocket socket = UdpSocket::bind(*loop, kLoopbackAnyPort).value();
    std::array<std::byte, 16> buffer{};
    EXPECT_FALSE(socket.try_receive_from(buffer).value().has_value());
    EXPECT_EQ(
        async::sync_wait(*loop, async::with_timeout(socket.receive_from(buffer), 20ms)).error(),
        Errc::timed_out);

    const IoResult sent = socket.try_send_to(bytes("self"), socket.local_address().value()).value();
    EXPECT_EQ(sent.bytes, 4U);
    const Datagram received = async::sync_wait(*loop, socket.receive_from(buffer)).value();
    EXPECT_EQ(received.size, 4U);
}

TEST_P(UdpTest, UnreachablePeerDoesNotFailReceives) {
    const auto loop = make_loop();
    UdpSocket socket = UdpSocket::bind(*loop, kLoopbackAnyPort).value();
    Address closed;
    {
        const UdpSocket gone = UdpSocket::bind(*loop, kLoopbackAnyPort).value();
        closed = gone.local_address().value();
    }
    // The ICMP "port unreachable" this provokes must not fail the next receive (Windows).
    EXPECT_TRUE(async::sync_wait(*loop, socket.send_to(bytes("lost"), closed)).has_value());
    std::array<std::byte, 16> buffer{};
    const Result<Datagram> nothing =
        async::sync_wait(*loop, async::with_timeout(socket.receive_from(buffer), 50ms));
    EXPECT_EQ(nothing.error(), Errc::timed_out) << nothing.error().message();
}

TEST_P(UdpTest, OptionsAndDualStack) {
    const auto loop = make_loop();
    UdpSocket socket = UdpSocket::bind(*loop, kLoopbackAnyPort, {.broadcast = true}).value();
    EXPECT_TRUE(socket.set_receive_buffer_size(256 * 1024).has_value());
    EXPECT_TRUE(socket.set_send_buffer_size(256 * 1024).has_value());

    Result<UdpSocket> v6 = UdpSocket::bind(
        *loop, Address{.ip = IpAddress::any(IpFamily::v6), .port = 0}, {.dual_stack = true});
    if (!v6) {
        GTEST_SKIP() << "no IPv6: " << v6.error().message();
    }
    const Address to{.ip = IpAddress::loopback(IpFamily::v4),
                     .port = v6->local_address().value().port};
    EXPECT_EQ(socket.try_send_to(bytes("4to6"), to).value().bytes, 4U);
    std::array<std::byte, 16> buffer{};
    const Datagram received = async::sync_wait(*loop, v6->receive_from(buffer)).value();
    EXPECT_EQ(received.from, socket.local_address().value()); // an IPv4 address, not a mapped one
    // And it can be answered as it is.
    EXPECT_EQ(v6->try_send_to(bytes("6to4"), received.from).value().bytes, 4U);
    const Datagram answer = async::sync_wait(*loop, socket.receive_from(buffer)).value();
    EXPECT_EQ(answer.from, to);
}

TEST_P(UdpTest, OnlyASharedPortIsBoundTwice) {
    const auto loop = make_loop();
    const UdpSocket owner = UdpSocket::bind(*loop, kLoopbackAnyPort).value();
    const Address held = owner.local_address().value();
    EXPECT_FALSE(UdpSocket::bind(*loop, held).has_value());
    // Windows calls this "access denied", as it does a port it has reserved.
    const Result<UdpSocket> sharing = UdpSocket::bind(*loop, held, {.share_port = true});
    ASSERT_FALSE(sharing.has_value());
    EXPECT_EQ(sharing.error(), Errc::address_in_use) << sharing.error().message();

    // Port 0 is never shared, so this is a port of its own, and now free.
    Address shared;
    {
        const UdpSocket probe =
            UdpSocket::bind(*loop, kLoopbackAnyPort, {.share_port = true}).value();
        shared = probe.local_address().value();
        EXPECT_FALSE(UdpSocket::bind(*loop, shared, {.share_port = true}).has_value());
    }
    const Result<UdpSocket> first = UdpSocket::bind(*loop, shared, {.share_port = true});
    ASSERT_TRUE(first.has_value()) << first.error().message();
    const Result<UdpSocket> second = UdpSocket::bind(*loop, shared, {.share_port = true});
    EXPECT_TRUE(second.has_value()) << second.error().message();
    EXPECT_FALSE(UdpSocket::bind(*loop, shared).has_value());
}

// The index of the interface with the loopback address of `family`, or nullopt.
std::optional<std::uint32_t> loopback_index(IpFamily family) {
    const std::vector<NetworkInterface> interfaces = network_interfaces().value();
    for (const NetworkInterface& nic : interfaces) {
        for (const InterfaceAddress& address : nic.addresses) {
            if (nic.loopback && address.ip == IpAddress::loopback(family)) {
                return nic.index;
            }
        }
    }
    return std::nullopt;
}

TEST_P(UdpTest, PacketInfoTellsWhereADatagramWasSentTo) {
    for (const IpFamily family : {IpFamily::v4, IpFamily::v6}) {
        SCOPED_TRACE(family == IpFamily::v4 ? "IPv4" : "IPv6");
        const std::optional<std::uint32_t> index = loopback_index(family);
        if (!index) {
            EXPECT_EQ(family, IpFamily::v6); // which a container may lack
            continue;
        }
        const auto loop = make_loop();
        UdpSocket receiver =
            UdpSocket::bind(*loop, {.ip = IpAddress::any(family), .port = 0}, {.packet_info = true})
                .value();
        UdpSocket sender =
            UdpSocket::bind(*loop, {.ip = IpAddress::loopback(family), .port = 0}).value();
        const Address to{.ip = IpAddress::loopback(family),
                         .port = receiver.local_address().value().port};
        ASSERT_TRUE(sender.try_send_to(bytes("where"), to).has_value());
        std::array<std::byte, 16> buffer{};
        const Datagram received = async::sync_wait(*loop, receiver.receive_from(buffer)).value();
        EXPECT_EQ(received.size, 5U);
        EXPECT_EQ(received.from, sender.local_address().value());
        EXPECT_EQ(received.to, to.ip);
        EXPECT_EQ(received.interface_index, *index);

        // Without the option there is nothing to tell.
        ASSERT_TRUE(receiver.try_send_to(bytes("back"), received.from).has_value());
        const Datagram plain = async::sync_wait(*loop, sender.receive_from(buffer)).value();
        EXPECT_EQ(plain.to, IpAddress());
        EXPECT_EQ(plain.interface_index, 0U);
    }
}

TEST_P(UdpTest, PacketInfoOfIpv4OnADualStackSocket) {
    const auto loop = make_loop();
    Result<UdpSocket> receiver =
        UdpSocket::bind(*loop, {.ip = IpAddress::any(IpFamily::v6), .port = 0},
                        {.dual_stack = true, .packet_info = true});
    if (!receiver) {
        GTEST_SKIP() << "no IPv6: " << receiver.error().message();
    }
    UdpSocket sender = UdpSocket::bind(*loop, kLoopbackAnyPort).value();
    const Address to{.ip = IpAddress::loopback(IpFamily::v4),
                     .port = receiver->local_address().value().port};
    ASSERT_TRUE(sender.try_send_to(bytes("mapped"), to).has_value());
    std::array<std::byte, 16> buffer{};
    const Datagram received = async::sync_wait(*loop, receiver->receive_from(buffer)).value();
    EXPECT_EQ(received.from, sender.local_address().value());
    EXPECT_EQ(received.to, to.ip);
    EXPECT_EQ(received.interface_index, loopback_index(IpFamily::v4));
}

// Linux before 4.20 gives a wildcard-bound IPv6 socket the groups that other sockets joined.
bool leaving_ends_delivery([[maybe_unused]] IpFamily family) {
#if defined(__linux__)
    if (family == IpFamily::v6) {
        const int probe = ::socket(AF_INET6, SOCK_DGRAM, 0);
        const int off = 0;
        constexpr int kIpv6MulticastAll = 29;
        const bool known =
            ::setsockopt(probe, IPPROTO_IPV6, kIpv6MulticastAll, &off, sizeof(off)) == 0;
        ::close(probe);
        return known;
    }
#endif
    return true;
}

// Over the loopback interface only, so nothing leaves the machine. Groups of the private range
// (RFC 2365) and of interface scope.
TEST_P(UdpTest, MulticastReachesEverySocketThatJoined) {
    for (const IpFamily family : {IpFamily::v4, IpFamily::v6}) {
        SCOPED_TRACE(family == IpFamily::v4 ? "IPv4" : "IPv6");
        const std::optional<std::uint32_t> index = loopback_index(family);
        if (!index) {
            EXPECT_EQ(family, IpFamily::v6); // which a container may lack
            continue;
        }
        const auto loop = make_loop();
        const IpAddress group =
            IpAddress::parse(family == IpFamily::v4 ? "239.255.71.13" : "ff01::4713").value();
        Address any{.ip = IpAddress::any(family), .port = 0};
        any.port = UdpSocket::bind(*loop, any).value().local_address().value().port;
        const UdpOptions shared{.share_port = true, .packet_info = true};
        UdpSocket first = UdpSocket::bind(*loop, any, shared).value();
        UdpSocket second = UdpSocket::bind(*loop, any, shared).value();
        for (UdpSocket* socket : {&first, &second}) {
            const Status joined = socket->join_group(group, *index);
            ASSERT_TRUE(joined.has_value()) << joined.error().message();
        }

        UdpSocket sender =
            UdpSocket::bind(*loop, {.ip = IpAddress::any(family), .port = 0}).value();
        ASSERT_TRUE(sender.set_multicast_interface(*index).has_value());
        ASSERT_TRUE(sender.set_multicast_hops(1).has_value());
        ASSERT_TRUE(sender.set_multicast_loopback(true).has_value());
        const Result<IoResult> sent =
            sender.try_send_to(bytes("all"), {.ip = group, .port = any.port});
        if (family == IpFamily::v6 && !sent &&
            (sent.error() == Errc::network_unreachable || sent.error() == Errc::host_unreachable)) {
            continue; // no route for IPv6 multicast over loopback: on Android, on some macOS
        }
        ASSERT_TRUE(sent.has_value()) << sent.error().message();
        std::array<std::byte, 16> buffer{};
        for (UdpSocket* socket : {&first, &second}) {
            const Result<Datagram> received =
                async::sync_wait(*loop, async::with_timeout(socket->receive_from(buffer), 2s));
            ASSERT_TRUE(received.has_value()) << received.error().message();
            EXPECT_EQ(received->size, 3U);
            EXPECT_EQ(received->to.bytes().size(), group.bytes().size());
            EXPECT_TRUE(std::ranges::equal(received->to.bytes(), group.bytes()));
            EXPECT_EQ(received->interface_index, *index);
        }

        // Who left hears nothing more.
        ASSERT_TRUE(first.leave_group(group, *index).has_value());
        EXPECT_FALSE(first.leave_group(group, *index).has_value());
        ASSERT_TRUE(sender.try_send_to(bytes("rest"), {.ip = group, .port = any.port}).has_value());
        EXPECT_EQ(async::sync_wait(*loop, async::with_timeout(second.receive_from(buffer), 2s))
                      .value()
                      .size,
                  4U);
        if (leaving_ends_delivery(family)) {
            EXPECT_FALSE(first.try_receive_from(buffer).value().has_value());
        }
    }
}

#if defined(__APPLE__)
// Where this goes through options of its own. Not run elsewhere: it tells the network.
TEST_P(UdpTest, JoinsAGroupOnTheInterfaceTheSystemPicks) {
    const auto loop = make_loop();
    UdpSocket socket =
        UdpSocket::bind(*loop, {.ip = IpAddress::any(IpFamily::v4), .port = 0}).value();
    const IpAddress group = IpAddress::v4(239, 255, 71, 13);
    const Status joined = socket.join_group(group);
    ASSERT_TRUE(joined.has_value()) << joined.error().message();
    EXPECT_TRUE(socket.leave_group(group).has_value());
    EXPECT_FALSE(socket.leave_group(group).has_value());
}
#endif

TEST_P(UdpTest, OnlyAGroupOfTheSocketsFamilyIsJoined) {
    const auto loop = make_loop();
    UdpSocket socket = UdpSocket::bind(*loop, kLoopbackAnyPort).value();
    for (const char* text : {"10.0.0.1", "ff02::fb"}) {
        const IpAddress address = IpAddress::parse(text).value();
        EXPECT_EQ(socket.join_group(address).error(), Errc::invalid_argument) << text;
        EXPECT_EQ(socket.leave_group(address).error(), Errc::invalid_argument) << text;
    }
    EXPECT_FALSE(socket.join_group(IpAddress::v4(239, 255, 71, 13), 0x7FFF'FFF0).has_value());
}

TEST(UdpDeathTest, ClosedSocketsAreChecked) {
    UdpSocket socket;
    std::array<std::byte, 4> buffer{};
    EXPECT_DEATH_IF_SUPPORTED(static_cast<void>(socket.try_receive_from(buffer)),
                              "closed UdpSocket");
}

} // namespace
} // namespace degitx::net
