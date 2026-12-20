#pragma once

// What the OS says about the network interfaces, for InterfaceMonitor. Private to degitx::net.

#include <degitx/async/event_loop.hpp>
#include <degitx/core/inplace_function.hpp>
#include <degitx/core/result.hpp>

#include <memory>

namespace degitx::net::detail {

class InterfaceEvents {
public:
    InterfaceEvents() = default;
    InterfaceEvents(const InterfaceEvents&) = delete;
    InterfaceEvents& operator=(const InterfaceEvents&) = delete;
    InterfaceEvents(InterfaceEvents&&) = delete;
    InterfaceEvents& operator=(InterfaceEvents&&) = delete;
    virtual ~InterfaceEvents() = default; // on the loop's thread; nothing is called after it

    // Calls `changed` on the loop's thread when an address or the state of an interface may have
    // changed: too often rather than too rarely. An error where the OS does not tell.
    [[nodiscard]] static Result<std::unique_ptr<InterfaceEvents>>
    create(async::EventLoop& loop, InplaceFunction<void()> changed);
};

} // namespace degitx::net::detail
