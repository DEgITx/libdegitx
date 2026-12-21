// Datagram calls on Linux, Android and Apple platforms.

#include <degitx/net/platform/native.hpp>
#include <degitx/net/platform/socket_api.hpp>

#include <netinet/in.h>
#include <netinet/udp.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <utility>

#if defined(__linux__)
// Not declared by older C libraries (glibc 2.28, which manylinux_2_28 wheels are built on); the
// values are fixed by the kernel's ABI. enable_offload() asks the running kernel for support.
#if !defined(UDP_SEGMENT)
#define UDP_SEGMENT 103 // Linux 4.18
#endif
#if !defined(UDP_GRO)
#define UDP_GRO 104 // Linux 5.0
#endif
#endif

namespace degitx::net::detail {
namespace {

#if defined(__linux__)
#define DEGITX_NET_HAS_MMSG 1 // sendmmsg, recvmmsg, UDP_SEGMENT, UDP_GRO
#else
#define DEGITX_NET_HAS_MMSG 0
#endif

#if defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

template <class T>
[[nodiscard]] Status set_native(SocketHandle socket, int level, int name, const T& value,
                                const char* what) {
    if (::setsockopt(native(socket), level, name, &value, sizeof(value)) != 0) {
        return socket_error(errno, what);
    }
    return {};
}

template <class T>
[[nodiscard]] T read_control(const cmsghdr* header) noexcept {
    T value{};
    std::memcpy(&value, CMSG_DATA(header), sizeof(value));
    return value;
}

// Everything a received message can bring beside its data.
constexpr std::size_t kControlSize =
    CMSG_SPACE(sizeof(in6_pktinfo)) + CMSG_SPACE(sizeof(in_pktinfo)) + CMSG_SPACE(sizeof(int));

// What a message needs beside its data. Left uninitialized: a batch has dozens, and a call sets up
// only those it uses.
template <std::size_t ControlSize>
struct Scratch {
    sockaddr_storage address;
    iovec data;
    alignas(cmsghdr) std::array<std::byte, ControlSize> control;
};

using ReceiveScratch = Scratch<kControlSize>;

void prepare_receive(const ReceiveSlot& slot, ReceiveScratch& scratch, msghdr& message,
                     bool details) noexcept {
    scratch.data.iov_base = slot.buffer.data();
    scratch.data.iov_len = slot.buffer.size();
    message = {};
    message.msg_name = &scratch.address;
    message.msg_namelen = sizeof(scratch.address);
    message.msg_iov = &scratch.data;
    message.msg_iovlen = 1;
    if (details) {
        message.msg_control = scratch.control.data();
        message.msg_controllen = static_cast<decltype(message.msg_controllen)>(kControlSize);
    }
}

void read_details(msghdr& message, ReceiveSlot& slot) noexcept {
    Datagram& datagram = slot.datagram;
    for (cmsghdr* header = CMSG_FIRSTHDR(&message); header != nullptr;
         header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level == IPPROTO_IP && header->cmsg_type == IP_PKTINFO) {
            const auto info = read_control<in_pktinfo>(header);
            std::array<std::uint8_t, 4> bytes{};
            std::memcpy(bytes.data(), &info.ipi_addr, bytes.size());
            datagram.to = IpAddress::v4(bytes[0], bytes[1], bytes[2], bytes[3]);
            datagram.interface_index = static_cast<std::uint32_t>(info.ipi_ifindex);
        } else if (header->cmsg_level == IPPROTO_IPV6 && header->cmsg_type == IPV6_PKTINFO) {
            const auto info = read_control<in6_pktinfo>(header);
            std::array<std::uint8_t, 16> bytes{};
            std::memcpy(bytes.data(), &info.ipi6_addr, bytes.size());
            datagram.interface_index = static_cast<std::uint32_t>(info.ipi6_ifindex);
            datagram.to = from_native_v6(bytes, datagram.interface_index);
        }
#if DEGITX_NET_HAS_MMSG
        else if (header->cmsg_level == SOL_UDP && header->cmsg_type == UDP_GRO) {
            const int segment = read_control<int>(header);
            if (segment > 0 && std::cmp_less(segment, datagram.size)) {
                slot.segment = static_cast<std::size_t>(segment);
            }
        }
#endif
    }
}

void finish_receive(ReceiveSlot& slot, msghdr& message, std::size_t size) noexcept {
    slot.segment = size;
    slot.datagram = {};
    slot.datagram.size = size;
    slot.datagram.truncated = (message.msg_flags & MSG_TRUNC) != 0;
    // socklen_t is a signed int on 32-bit Android; the kernel never returns a negative one.
    slot.datagram.from = from_sockaddr(static_cast<const sockaddr*>(message.msg_name),
                                       static_cast<std::size_t>(message.msg_namelen))
                             .value_or(Address{});
    if (message.msg_control != nullptr) {
        read_details(message, slot);
    }
}

[[nodiscard]] Status change_group(SocketHandle socket, int option, const IpAddress& group,
                                  std::uint32_t interface_index, const char* what) {
    group_req request{};
    request.gr_interface = interface_index;
    const SockAddr address = to_sockaddr(Address{.ip = group, .port = 0});
    std::memcpy(&request.gr_group, &address.storage, sizeof(request.gr_group));
    return set_native(socket, group.is_v4() ? IPPROTO_IP : IPPROTO_IPV6, option, request, what);
}

#if defined(__APPLE__)
// MCAST_JOIN_GROUP and MCAST_LEAVE_GROUP want an interface named there; leaving the choice to the
// system takes the older options.
[[nodiscard]] Status change_group_anywhere(SocketHandle socket, bool join, const IpAddress& group) {
    const auto bytes = group.bytes();
    if (group.is_v4()) {
        ip_mreq request{};
        std::memcpy(&request.imr_multiaddr, bytes.data(), bytes.size());
        return set_native(
            socket, IPPROTO_IP, join ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP, request,
            join ? "setsockopt(IP_ADD_MEMBERSHIP)" : "setsockopt(IP_DROP_MEMBERSHIP)");
    }
    ipv6_mreq request{};
    std::memcpy(&request.ipv6mr_multiaddr, bytes.data(), bytes.size());
    return set_native(socket, IPPROTO_IPV6, join ? IPV6_JOIN_GROUP : IPV6_LEAVE_GROUP, request,
                      join ? "setsockopt(IPV6_JOIN_GROUP)" : "setsockopt(IPV6_LEAVE_GROUP)");
}
#endif

} // namespace

Result<IoResult> send_to(SocketHandle socket, IpFamily family, ConstBuffer data,
                         const Address& to) {
    const SockAddr raw = to_sockaddr(to, family);
    while (true) {
        const ssize_t sent =
            ::sendto(native(socket), data.data(), data.size(), kSendFlags, raw.get(), raw.length);
        if (sent >= 0) {
            return IoResult::done(static_cast<std::size_t>(sent));
        }
        if (would_block(errno)) {
            return IoResult::blocked();
        }
        if (errno != EINTR) {
            return socket_error(errno, "sendto");
        }
    }
}

#if DEGITX_NET_HAS_MMSG

SendOutcome send_messages(SocketHandle socket, IpFamily family,
                          std::span<const OutgoingMessage> messages) {
    const std::size_t count = std::min(messages.size(), kMaxSendMessages);
    // NOLINTBEGIN(cppcoreguidelines-pro-type-member-init): see Scratch
    std::array<Scratch<CMSG_SPACE(sizeof(std::uint16_t))>, kMaxSendMessages> scratch;
    std::array<mmsghdr, kMaxSendMessages> headers;
    // NOLINTEND(cppcoreguidelines-pro-type-member-init)
    for (std::size_t i = 0; i < count; ++i) {
        const OutgoingMessage& message = messages[i];
        auto& [address, data, control] = scratch[i];
        const SockAddr raw = to_sockaddr(*message.to, family);
        std::memcpy(&address, &raw.storage, static_cast<std::size_t>(raw.length));
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
        data.iov_base = const_cast<std::byte*>(message.data.data());
        data.iov_len = message.data.size();
        headers[i] = {};
        msghdr& header = headers[i].msg_hdr;
        header.msg_name = &address;
        header.msg_namelen = raw.length;
        header.msg_iov = &data;
        header.msg_iovlen = 1;
        if (message.segment != 0) {
            control.fill(std::byte{0}); // also the padding, which the kernel gets too
            header.msg_control = control.data();
            header.msg_controllen = control.size();
            cmsghdr* const segment = CMSG_FIRSTHDR(&header);
            segment->cmsg_level = SOL_UDP;
            segment->cmsg_type = UDP_SEGMENT;
            segment->cmsg_len = CMSG_LEN(sizeof(std::uint16_t));
            const auto size = static_cast<std::uint16_t>(message.segment);
            std::memcpy(CMSG_DATA(segment), &size, sizeof(size));
        }
    }
    while (true) {
        const int sent = ::sendmmsg(native(socket), headers.data(),
                                    static_cast<unsigned int>(count), kSendFlags);
        if (sent > 0) {
            // Fewer than asked: the next one failed, but why is told only by sending it again.
            return {.sent = static_cast<std::size_t>(sent)};
        }
        const int error = errno;
        if (error == EINTR) {
            continue;
        }
        if (would_block(error) || error == ENOBUFS) {
            return {.failure = SendFailure::would_block, .error = error};
        }
        if (messages[0].segment != 0) {
            // The route's device has no checksum offload, or the route is an IPsec one.
            if (error == EIO) {
                return {.failure = SendFailure::segments_not_taken, .error = error};
            }
            // The datagrams are larger than the path's MTU. Sent singly, they are fragmented.
            if (error == EINVAL || error == EMSGSIZE) {
                return {.failure = SendFailure::message_not_cut, .error = error};
            }
        }
        return {.failure = SendFailure::refused, .error = error};
    }
}

Result<std::size_t> receive_messages(SocketHandle socket, std::span<ReceiveSlot> slots,
                                     bool details) {
    const std::size_t count = std::min(slots.size(), UdpReceiveBatch::kMaxBuffers);
    // NOLINTBEGIN(cppcoreguidelines-pro-type-member-init): see Scratch
    std::array<ReceiveScratch, UdpReceiveBatch::kMaxBuffers> scratch;
    std::array<mmsghdr, UdpReceiveBatch::kMaxBuffers> messages;
    // NOLINTEND(cppcoreguidelines-pro-type-member-init)
    for (std::size_t i = 0; i < count; ++i) {
        messages[i].msg_len = 0;
        prepare_receive(slots[i], scratch[i], messages[i].msg_hdr, details);
    }
    while (true) {
        // MSG_DONTWAIT: without it recvmmsg waits until the whole array is full.
        const int received = ::recvmmsg(native(socket), messages.data(),
                                        static_cast<unsigned int>(count), MSG_DONTWAIT, nullptr);
        if (received >= 0) {
            const auto filled = static_cast<std::size_t>(received);
            for (std::size_t i = 0; i < filled; ++i) {
                finish_receive(slots[i], messages[i].msg_hdr, messages[i].msg_len);
            }
            return filled;
        }
        if (would_block(errno)) {
            return std::size_t{0};
        }
        if (errno != EINTR) {
            return socket_error(errno, "recvmmsg");
        }
    }
}

UdpOffload enable_offload(SocketHandle socket) {
    UdpOffload offload;
    // A kernel without UDP_SEGMENT (before 4.18) fails this. It would ignore the option on a send,
    // and send one large datagram.
    int segment = 0;
    socklen_t length = sizeof(segment);
    offload.segmented_send =
        ::getsockopt(native(socket), SOL_UDP, UDP_SEGMENT, &segment, &length) == 0;
    const int on = 1;
    offload.merged_receive = ::setsockopt(native(socket), SOL_UDP, UDP_GRO, &on, sizeof(on)) == 0;
    return offload;
}

#else // one call per datagram

SendOutcome send_messages(SocketHandle socket, IpFamily family,
                          std::span<const OutgoingMessage> messages) {
    SendOutcome outcome;
    for (const OutgoingMessage& message : messages) {
        const SockAddr raw = to_sockaddr(*message.to, family);
        while (::sendto(native(socket), message.data.data(), message.data.size(), kSendFlags,
                        raw.get(), raw.length) < 0) {
            outcome.error = errno;
            if (outcome.error == EINTR) {
                continue;
            }
            outcome.failure = would_block(outcome.error) || outcome.error == ENOBUFS
                                  ? SendFailure::would_block
                                  : SendFailure::refused;
            return outcome;
        }
        ++outcome.sent;
    }
    return outcome;
}

Result<std::size_t> receive_messages(SocketHandle socket, std::span<ReceiveSlot> slots,
                                     bool details) {
    std::size_t filled = 0;
    while (filled < slots.size()) {
        ReceiveScratch scratch; // NOLINT(cppcoreguidelines-pro-type-member-init): see Scratch
        msghdr message{};
        prepare_receive(slots[filled], scratch, message, details);
        const ssize_t received = ::recvmsg(native(socket), &message, 0);
        if (received >= 0) {
            finish_receive(slots[filled], message, static_cast<std::size_t>(received));
            ++filled;
        } else if (errno != EINTR) {
            // An error after datagrams arrived is reported by the next call, if it lasts.
            if (filled > 0 || would_block(errno)) {
                break;
            }
            return socket_error(errno, "recvmsg");
        }
    }
    return filled;
}

UdpOffload enable_offload(SocketHandle /*socket*/) {
    return {};
}

#endif

Error send_error(int error) {
    return socket_error(error, "send");
}

Status enable_packet_info(SocketHandle socket, IpFamily family, bool /*dual_stack*/) {
    const int on = 1;
    if (family == IpFamily::v4) {
        return set_native(socket, IPPROTO_IP, IP_PKTINFO, on, "setsockopt(IP_PKTINFO)");
    }
    // Reports the IPv4 datagrams of a dual-stack socket too, with mapped addresses.
    return set_native(socket, IPPROTO_IPV6, IPV6_RECVPKTINFO, on, "setsockopt(IPV6_RECVPKTINFO)");
}

Status join_group(SocketHandle socket, const IpAddress& group, std::uint32_t interface_index) {
#if defined(__APPLE__)
    if (interface_index == 0) {
        return change_group_anywhere(socket, true, group);
    }
#endif
    return change_group(socket, MCAST_JOIN_GROUP, group, interface_index,
                        "setsockopt(MCAST_JOIN_GROUP)");
}

Status leave_group(SocketHandle socket, const IpAddress& group, std::uint32_t interface_index) {
#if defined(__APPLE__)
    if (interface_index == 0) {
        return change_group_anywhere(socket, false, group);
    }
#endif
    return change_group(socket, MCAST_LEAVE_GROUP, group, interface_index,
                        "setsockopt(MCAST_LEAVE_GROUP)");
}

Status set_multicast_interface(SocketHandle socket, IpFamily family,
                               std::uint32_t interface_index) {
    if (family == IpFamily::v6) {
        return set_native(socket, IPPROTO_IPV6, IPV6_MULTICAST_IF, interface_index,
                          "setsockopt(IPV6_MULTICAST_IF)");
    }
#if defined(__APPLE__)
    return set_native(socket, IPPROTO_IP, IP_MULTICAST_IFINDEX, interface_index,
                      "setsockopt(IP_MULTICAST_IFINDEX)");
#else
    ip_mreqn request{};
    request.imr_ifindex = static_cast<int>(interface_index);
    return set_native(socket, IPPROTO_IP, IP_MULTICAST_IF, request, "setsockopt(IP_MULTICAST_IF)");
#endif
}

} // namespace degitx::net::detail
