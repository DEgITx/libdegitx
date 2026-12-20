#pragma once

// degitx::net: IP addresses with and without a port, TCP and UDP sockets on the event loop, name
// resolution, Happy Eyeballs connect, I/O buffers. See docs/components/net.md.

#include <degitx/net/address.hpp>
#include <degitx/net/any_stream.hpp>
#include <degitx/net/connect.hpp>
#include <degitx/net/interface_monitor.hpp>
#include <degitx/net/interfaces.hpp>
#include <degitx/net/io.hpp>
#include <degitx/net/ip_address.hpp>
#include <degitx/net/receive_buffer.hpp>
#include <degitx/net/resolve.hpp>
#include <degitx/net/send_buffer.hpp>
#include <degitx/net/stream.hpp>
#include <degitx/net/tcp.hpp>
#include <degitx/net/token_bucket.hpp>
#include <degitx/net/udp.hpp>
#include <degitx/net/udp_batch.hpp>
