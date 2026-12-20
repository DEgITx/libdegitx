# degitx::net

IP addresses with and without a port, TCP and UDP sockets on the event loop, name resolution, Happy
Eyeballs connect, receive and send buffers, and a token bucket.
Design decisions: [ADR 0008](../adr/0008-networking.md),
[ADR 0023](../adr/0023-sockets-from-callbacks.md) (callbacks),
[ADR 0024](../adr/0024-udp-batches-and-multicast.md) (UDP batches, multicast). Runtime:
[async](async.md).

| Header | Contents |
|---|---|
| `ip_address.hpp` | `IpFamily`, `IpAddress` |
| `address.hpp` | `Address`, `HostPort`, `split_host_port` |
| `io.hpp` | `ConstBuffer`, `MutableBuffer`, `IoResult`, `kMaxIoBuffers` |
| `tcp.hpp` | `TcpSocket`, `TcpInfo`, `TcpListener`, `ListenOptions` |
| `udp.hpp` | `UdpSocket`, `UdpOptions`, `Datagram`, `UdpOffload` |
| `udp_batch.hpp` | `UdpSendBatch`, `UdpReceiveBatch`, `BatchDatagram`, `UdpSendResult` |
| `resolve.hpp` | `resolve`, `resolve_blocking`, `ResolveOptions` |
| `connect.hpp` | `connect` (Happy Eyeballs), `ConnectOptions` |
| `stream.hpp` | the `Stream` concept (TCP now, TLS in stage 5c) |
| `receive_buffer.hpp` | `ReceiveBuffer` |
| `send_buffer.hpp` | `SendBuffer` |
| `token_bucket.hpp` | `TokenBucket` |
| `interface_monitor.hpp` | `InterfaceMonitor` |
| `interfaces.hpp` | `network_interfaces`, `NetworkInterface`, `InterfaceAddress`, `default_gateways` |
| `net.hpp` | all of the above |

## Usage

```cpp
// A client: resolve, connect (Happy Eyeballs), talk, all bounded by one timeout.
async::Task<Result<std::string>> fetch(async::ThreadPool& pool) {
    DEGITX_CO_TRY_ASSIGN(net::TcpSocket socket,
                         co_await async::with_timeout(net::connect(pool, "example.com", 80), 10s));
    DEGITX_CO_TRY(co_await socket.write_all("GET / HTTP/1.0\r\nHost: example.com\r\n\r\n"));
    net::ReceiveBuffer buffer;
    while (true) {
        DEGITX_CO_TRY_ASSIGN(std::size_t n, co_await socket.read_some(buffer));
        if (n == 0) {
            co_return std::string(buffer.text());        // the server closed: done
        }
    }
}

// A server: one task per connection, all cancelled with the scope.
async::Task<Status> serve(async::EventLoop& loop) {
    const net::Address any{net::IpAddress::any(net::IpFamily::v4), 8080};
    DEGITX_CO_TRY_ASSIGN(net::TcpListener listener, net::TcpListener::listen(loop, any));
    async::TaskScope connections(loop, co_await async::current_stop_token());
    while (true) {
        Result<net::TcpSocket> client = co_await listener.accept();
        if (!client) {
            break;                                       // cancelled, or the listener failed
        }
        connections.spawn(handle(std::move(*client)));
    }
    connections.request_stop();
    co_await connections.join();
    co_return Status();
}
```

## Addresses

- **`IpAddress`**: IPv4 or IPv6 (16 bytes, a zone index, a family), 24 bytes, trivially
  copyable, `constexpr` constructors (`v4(127, 0, 0, 1)`, `v6(bytes)`, `any`, `loopback`).
  - Ordering puts IPv4 before IPv6, then compares bytes, then zone. `Hash<IpAddress>` and
    `std::hash` are provided, and so is `std::format`.
  - `parse` is strict and never consults the OS:
    - IPv4 is exactly four decimal parts, with no leading zeros (so `010.0.0.1` is not octal).
    - IPv6 accepts every RFC 4291 form, including `::` for one or more zero groups and a
      dotted-quad tail.
    - A zone must be numeric (`fe80::1%3`).
  - `to_string` follows RFC 5952: lowercase, the longest run of two or more zero groups (the
    first of equal runs) shortened to `::`, and IPv4-mapped addresses written as
    `::ffff:1.2.3.4`. `parse(to_string(a)) == a`.
  - Predicates: `is_unspecified`, `is_loopback`, `is_multicast`, `is_link_local`,
    `is_private` (RFC 1918, RFC 4193), `is_public`, `is_v4_mapped`. Conversions: `unmapped()`, `to_v6()`.
  - `is_public` is not the opposite of `is_private`: addresses that belong to nobody on the
    Internet (carrier-grade NAT, documentation, benchmarks, reserved, IPv6 outside `2000::/3`) are
    neither. The blocks are those of the IANA special-purpose registries.
  - `from_bytes` / `bytes()` give the 4- or 16-byte wire form.
  - Benchmarks (MSVC x64): `parse` takes 25 ns for IPv4 and 39 ns for IPv6. Windows
    `inet_pton` takes 27 ns and 120 ns. Formatting IPv6 takes 37 ns.
- **`Address`**: an IP (`ip`) and a port. Its text form is `a.b.c.d:port` or `[v6]:port`;
  brackets appear exactly for IPv6, and ports have no sign and no leading zeros.
- **`split_host_port`**: splits `host:port` or `[v6]:port` for configuration values. The host
  is a view into the text and is resolved later.
- Fuzz target `address`: every parse round-trips through `to_string`. With glibc, an address
  parses exactly when `inet_pton` accepts it, to the same bytes.

## Sockets

- **One loop per socket.** A socket is used from the thread of the loop that created it: the
  task's loop for `TcpSocket::connect`, the listener's loop for accepted sockets, and the loop
  passed to `listen` and `bind`. `adopt` takes over a connected native socket.
- **Task operations** try the call first and wait only when it would block:
  `read_some` (0 means end of stream), `read_exact` (`Errc::closed` if the stream ends
  early), `write_all` (a buffer, text, a span of buffers, or a `SendBuffer`, which is drained),
  `write_some`, `accept`, `send_to`, `receive_from`.
  - They are cancellable (`Errc::cancelled`), and `with_timeout` bounds them.
  - One task may read while another writes. Two reads, or two writes, at the same time are a
    checked failure.
  - The socket and the buffers passed must outlive the task, so await it at once.
- **`try_` operations** (`try_read_some`, `try_write_some`, `try_write_vectored`,
  `try_accept`, `try_send_to`, `try_receive_from`) never wait. They report `IoResult`
  (`would_block` or `bytes`), or an empty optional. Use them in callback code, or in a protocol
  layer that schedules its own waits.
- **Callbacks** instead of tasks: `watch(interest, callback)` on `TcpSocket`, `TcpListener` and
  `UdpSocket` calls back while the socket is ready.

  ```cpp
  DEGITX_TRY_ASSIGN(socket_, net::TcpSocket::start_connect(loop, address));
  DEGITX_TRY(socket_.watch(async::Interest::write, [this](async::IoEvents events) {
      if (Status connected = socket_.finish_connect(events); !connected) {
          return give_up(connected.error());     // may close or destroy socket_
      }
      on_connected();                            // watches for read, uses try_read_some()
  }));
  ```

  - The socket owns the watch: it moves with the socket and ends before the socket closes. The
    callback may close or destroy its socket, or replace itself by watching again.
  - `set_interest` changes what it waits for, `Interest::none` pauses it, `unwatch` ends it.
    Reports are level-triggered, as in [async](async.md).
  - Tasks and callbacks take turns on a socket. A task that waits on a watched socket, or a
    `watch` while a task waits, is a `DEGITX_CHECK`.
  - `start_connect` returns at once. Nothing but the OS bounds the attempt, so add a timer.
- **Vectored writes** pass up to `kMaxIoBuffers` (64) buffers per call: `sendmsg` with `IOV_MAX`
  respected, `WSASend` on Windows. `write_all(SendBuffer&)` gathers at most 1 MiB per call.
- **Closing**: `close` is a graceful close, and so is destruction. `close_with_reset`
  (`SO_LINGER` 0) makes the peer see `connection_reset`. `shutdown_write` ends the outgoing
  stream and reading goes on. No task may be waiting on a socket when it is closed.
- **Options**: `set_no_delay`, `set_keep_alive`, `set_receive_buffer_size`,
  `set_send_buffer_size`, `set_unsent_limit` (`TCP_NOTSENT_LOWAT`: the kernel takes more data only
  while it holds little that is unsent; not on Windows).
  - `TcpSocket::info` reads what the kernel measures (`TCP_INFO`: round trip, delivery rate, bytes
    in flight); Linux and Android only.
  - `ListenOptions`: `backlog` and `dual_stack`. `UdpOptions`: `dual_stack`, `broadcast`,
    `share_port`, `packet_info` and `offload`.
  - IPv6 sockets are IPv6-only unless `dual_stack` is set. An IPv4 peer of a dual-stack socket has
    an IPv4 address, not `::ffff:a.b.c.d`, and a UDP one sends to IPv4 addresses as they are.
- **The same behaviour on every OS** (ADR 0008):
  - sockets are non-blocking, close-on-exec and never raise `SIGPIPE`;
  - listeners rebind past `TIME_WAIT` on POSIX and are exclusive on Windows;
  - a UDP port is exclusive unless `share_port` is set;
  - a UDP socket receives only the multicast groups it joined (Linux would give it those of every
    socket of the host; for IPv6 this needs Linux 4.20);
  - Windows UDP ignores ICMP reports about earlier datagrams;
  - `WSAStartup` runs once, on first use.
- **`UdpSocket::receive_from`** returns a `Datagram`: its size, its sender, and `truncated` if
  the buffer was too small (the tail is lost).
- **`Stream`** concept: `read_some(MutableBuffer)` and `write_all(ConstBuffer)`. `TcpSocket`
  models it, and so will `tls::Stream`.
- Benchmarks (MSVC x64, loopback):
  - a 32-byte ping-pong through `TcpSocket` takes 14.6 µs per round trip (68 k/s), against
    13.9 µs for the bare `Readiness` benchmark in `async`;
  - the same ping-pong from callbacks takes 13.4 µs;
  - a connection is set up and closed in 88 µs;
  - bulk `write_all` / `read_some` runs at 4.3 GiB/s.

## UDP in bulk

```cpp
DEGITX_TRY_ASSIGN(socket_, net::UdpSocket::bind(loop, any, {.offload = true}));

net::UdpReceiveBatch incoming(1500);             // members, reused for every read
net::UdpSendBatch outgoing;

while (socket_.try_receive(incoming).value_or(false)) {
    for (const net::BatchDatagram& datagram : incoming) {
        handle(datagram.data, datagram.from);    // adds its answers to `outgoing`
    }
}
const net::UdpSendResult result = socket_.try_send(outgoing);
if (result.would_block) {
    outgoing.clear();                            // lost, as on the way; or keep it and send later
}
```

- **`UdpSendBatch`** collects datagrams for any destinations: `add` copies one, `prepare` and
  `commit` let it be written where it leaves from. It holds 256 KiB unless told otherwise, and says
  when there is no room.
- **`try_send`** sends them in order. What a destination refuses is dropped and counted (`refused`,
  `error`); what the send buffer has no room for stays in the batch (`would_block`). The task
  `send` waits until everything is out.
- **`UdpReceiveBatch`** is a range of `BatchDatagram`: a `Datagram` with its `data`, which is
  writable and valid until the next receive. Repeat `try_receive` until it says false.
- **`UdpOptions::offload`** lets the kernel cut a run of datagrams (one destination, equal sizes, the
  last may be shorter) and merge received ones. `UdpSocket::offload()` tells what the system has:
  - Linux and Android: `UDP_SEGMENT` (4.18) and `UDP_GRO` (5.0);
  - Windows: USO (Windows 10 2004) and URO (Windows 11);
  - Apple: nothing, a batch is one call per datagram.
  - Where the kernel refuses to cut, the datagrams go out singly; nothing is lost and nothing needs
    to be done.
  - Merged datagrams need a `UdpReceiveBatch`: `receive_from` on such a socket is a `DEGITX_CHECK`.
- Benchmarks (48 datagrams of 1200 bytes over loopback, sent and received, per datagram):

  | | Windows 11, x64 | Android 13, arm64 |
  |---|---|---|
  | `try_send_to`, `try_receive_from` | 2.5 µs | 6.1 µs |
  | batch | 2.5 µs | 6.1 µs |
  | batch with `offload` | 0.15 µs | 2.8 µs |

## Multicast

```cpp
const net::UdpOptions options{.share_port = true, .packet_info = true};
DEGITX_TRY_ASSIGN(net::UdpSocket socket, net::UdpSocket::bind(loop, any_v4_5353, options));
DEGITX_TRY_ASSIGN(const auto interfaces, net::network_interfaces());
for (const net::NetworkInterface& nic : interfaces) {
    if (nic.up && nic.multicast) {
        static_cast<void>(socket.join_group(group, nic.index));   // one may have no IPv4
    }
}
```

- Groups are joined per interface, by index; 0 lets the OS pick one. A socket serves one family, so
  a service for IPv4 and IPv6 has two.
- `packet_info` tells which interface a datagram came in on and which address it was sent to
  (`Datagram::interface_index`, `to`). Answer on the same one with `set_multicast_interface`.
- `share_port` lets several sockets have the port, as mDNS needs: the system's own service usually
  holds it. All of them get every multicast datagram, but a unicast one goes to just one, so a port
  that serves unicast must not be shared.
- `set_multicast_hops` (1 by default: the local network), `set_multicast_loopback` (on by default:
  sockets of the sending host hear it too; Windows asks the receiving socket, other systems the
  sending one).

## Name resolution and connecting

- **`resolve(pool, host, {.family})`** runs `getaddrinfo` (`GetAddrInfoW` on Windows) on a
  `ThreadPool` worker.
  - Numeric addresses return at once, without the pool.
  - Results come in the resolver's (RFC 6724) order, without duplicates.
  - Errors: `not_found` (unknown name), `invalid_argument` (empty name or NUL), `io_error`
    (resolver failure), each with the resolver's message.
  - Cancellation resumes the task at once. The OS call finishes on its worker and its result
    is dropped, so keep the pool alive until then (its destructor runs pending work).
  - `resolve_blocking` is the same call for threads that may block.
- **`connect(addresses)` / `connect(pool, host, port)`** implement Happy Eyeballs (RFC 8305).
  - Families alternate, starting with the first address's family.
  - A new attempt starts when the previous one fails or after `attempt_delay` (250 ms).
  - The first connection established wins, and the rest are cancelled.
  - If every attempt fails, the error of the first to fail is reported.
  - `with_timeout` bounds the whole operation.
- On Windows a refused connection to a local port is reported only after about 2 s, because
  the OS retries the SYN.

## Buffers and rate limiting

- **`ReceiveBuffer`**: `prepare(n)` gives free space (at least `n` bytes, usually more).
  `commit(n)` appends what was read. `data()` / `text()` show the unparsed bytes, and
  `consume(n)` drops them in O(1).
  - Storage is uninitialized and grows by 1.5×.
  - The buffer shrinks when recent demand (an exponential average sampled at every drain) falls
    below half the allocation.
  - `decay()`, called from a periodic timer, shrinks idle buffers too. A stalled partial message
    keeps its bytes.
  - Benchmark: prepare, commit and consume of a 16 KiB read take 6.4 ns.
- **`SendBuffer`**: a chain of chunks.
  - Small copies are packed into a 1 KiB block, then 4 KiB blocks while they keep coming.
    Strings and vectors of 1 KiB or more are taken over without a copy. `append_slot` builds a
    message in place.
  - One drained small block is kept for reuse; `decay()`, called from a periodic timer, frees it
    once the connection is idle.
  - `gather` describes the front of the queue as buffers for a vectored write, and `pop_front`
    drops what was sent in O(1).
  - `size()` is what is pending and `allocated()` is the memory held, so a high-water mark should
    watch `allocated()`.
  - Benchmarks: append, gather and pop of a 40-byte message take 16 ns. 64 messages packed and
    sent in one gather take 4.3 ns each.
- **`TokenBucket`**: a rate with bursts up to a depth.
  - `take` (only if the bytes fit), `spend` (may go into debt), `in_debt`, and `fits_at` (when
    the bytes will fit).
  - Time is passed in, so tests are deterministic.

## Local interfaces

`network_interfaces()` takes a snapshot of the interfaces: their name, index, the up, loopback
and multicast flags, and their addresses with prefix lengths. IPv6 link-local addresses carry
their scope. It uses `getifaddrs` on POSIX (Android API 24+) and `GetAdaptersAddresses` on
Windows.

`default_gateways()` lists the next hops of the default routes, the preferred route first, IPv4 and
IPv6 together:
- **Windows:** `GetIpForwardTable2`, ordered by route metric plus interface metric; routes of
  interfaces that are down are left out.
- **Linux and Android:** an rtnetlink dump of every table. `/proc/net/route` would not do: it has
  only the IPv4 routes of the main table, which on Android has no default route.
- **macOS:** the `NET_RT_FLAGS` sysctl; routes scoped to secondary interfaces come last.
- **iOS:** `Errc::unsupported`.

A point-to-point link (cellular, many VPNs) has a default route without a router, and then
contributes nothing.

**`InterfaceMonitor`** calls back on its loop, with a new snapshot, when the addresses of the
interfaces that are up have changed.
- The OS reports one change as several, and reports much else. The monitor reads the interfaces
  two seconds after the first report (`settle`) and compares; a different order, a renamed
  interface or one that is down is no change.
- **Windows:** `NotifyUnicastIpAddressChange`. **Linux:** rtnetlink groups for addresses and links.
  **macOS and iOS:** a routing socket.
- **Android** refuses netlink to applications since version 11. There, and wherever else
  `notifications()` is an error, the monitor looks every five seconds (`poll`).
- No thread of its own; `check()` asks for a look, for example after a suspend.
