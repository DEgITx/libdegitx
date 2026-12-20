// NotifyUnicastIpAddressChange: an address came, went or became usable.

#include <degitx/net/platform/interface_events.hpp>
#include <degitx/net/platform/native.hpp>

#include <iphlpapi.h>
#include <netioapi.h>

#include <memory>
#include <utility>

namespace degitx::net::detail {
namespace {

class AddressNotifications final : public InterfaceEvents {
public:
    AddressNotifications(async::EventLoop& loop, InplaceFunction<void()> changed)
        : loop_(&loop), changed_(std::make_shared<InplaceFunction<void()>>(std::move(changed))) {}
    AddressNotifications(const AddressNotifications&) = delete;
    AddressNotifications& operator=(const AddressNotifications&) = delete;
    AddressNotifications(AddressNotifications&&) = delete;
    AddressNotifications& operator=(AddressNotifications&&) = delete;
    ~AddressNotifications() override {
        if (handle_ != nullptr) {
            ::CancelMibChangeNotify2(handle_); // waits for notify() to return
        }
        *changed_ = nullptr; // for what it had posted
    }

    Status start() {
        const NETIO_STATUS status =
            ::NotifyUnicastIpAddressChange(AF_UNSPEC, &notify, this, FALSE, &handle_);
        if (status != NO_ERROR) {
            handle_ = nullptr;
            return Error::from_win32(status).with_context("NotifyUnicastIpAddressChange");
        }
        return {};
    }

private:
    // On a thread of the system's.
    static void CALLBACK notify(void* context, MIB_UNICASTIPADDRESS_ROW* /*row*/,
                                MIB_NOTIFICATION_TYPE /*type*/) {
        const auto* self = static_cast<const AddressNotifications*>(context);
        self->loop_->post([changed = self->changed_] {
            if (*changed) {
                (*changed)();
            }
        });
    }

    async::EventLoop* loop_;
    std::shared_ptr<InplaceFunction<void()>> changed_; // the loop's thread calls and clears it
    HANDLE handle_ = nullptr;
};

} // namespace

Result<std::unique_ptr<InterfaceEvents>> InterfaceEvents::create(async::EventLoop& loop,
                                                                 InplaceFunction<void()> changed) {
    auto events = std::make_unique<AddressNotifications>(loop, std::move(changed));
    DEGITX_TRY(events->start());
    return events;
}

} // namespace degitx::net::detail
