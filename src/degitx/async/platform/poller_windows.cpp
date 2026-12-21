// Windows backend: readiness from AFD poll requests completing on an I/O completion port.
//
// IOCP reports completed operations, not readiness. IOCTL_AFD_POLL is an operation that
// completes exactly when a socket becomes ready (at once if it already is): the mechanism under
// WSAPoll and select, used the same way by wepoll, libuv and mio. One request per socket covers
// read, write, accept, connect, hang-up and reset on stream, datagram, listening and connecting
// sockets alike. Design: ARCHITECTURE §6.5.
//
// - Requests go through helper handles opened on \Device\Afd and associated with the port, not
//   through the sockets: a socket never has to be associated with this port (an association is
//   for life), and cancelling one request touches nothing else. A helper serves up to
//   kGroupSize sockets.
// - Requests are one-shot. A reported socket is polled again at the start of the NEXT wait(),
//   after the loop has acted on the report: polled at once, it would find the data that
//   triggered it still unread and complete again for nothing. Re-polling then reports what still
//   holds, which makes the backend level-triggered like epoll (one report per burst of data).
// - A request writes its status block and poll info until its completion is dequeued, so the
//   state of a removed socket is freed only after that.
// - wake() posts a completion without an OVERLAPPED.
//
// Single-threaded like every poller: only wake() may be called from other threads.

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <degitx/async/platform/poller.hpp>
#include <degitx/core/assert.hpp>

// Order matters (winsock2 before windows, mswsock after both): keep clang-format from sorting.
// clang-format off
#include <winsock2.h>
#include <windows.h>
#include <mswsock.h>
// clang-format on

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <unordered_map>
#include <vector>

namespace degitx::async::detail {
namespace {

// The slice of the NT and AFD interfaces needed, declared here: <winternl.h> differs between
// SDKs and toolchains.
using NtStatus = LONG;
constexpr NtStatus kStatusSuccess = 0;
constexpr NtStatus kStatusPending = 0x00000103;
constexpr NtStatus kStatusCancelled = static_cast<NtStatus>(0xC0000120);

struct NtIoStatusBlock {
    union {
        NtStatus status;
        PVOID pointer;
    };
    ULONG_PTR information;
};

struct NtUnicodeString {
    USHORT length;
    USHORT maximum_length;
    PWSTR buffer;
};

struct NtObjectAttributes {
    ULONG length;
    HANDLE root_directory;
    NtUnicodeString* object_name;
    ULONG attributes;
    PVOID security_descriptor;
    PVOID security_quality_of_service;
};

constexpr ULONG kFileOpen = 1;
constexpr ULONG kIoctlAfdPoll = 0x00012024;

constexpr ULONG kAfdPollReceive = 0x0001;
constexpr ULONG kAfdPollSend = 0x0004;
constexpr ULONG kAfdPollDisconnect = 0x0008; // the peer's FIN
constexpr ULONG kAfdPollAbort = 0x0010;      // reset
constexpr ULONG kAfdPollLocalClose = 0x0020; // closed under the request
constexpr ULONG kAfdPollAccept = 0x0080;
constexpr ULONG kAfdPollConnectFail = 0x0100;

struct AfdPollHandleInfo {
    HANDLE handle;
    ULONG events;
    NtStatus status;
};

struct AfdPollInfo {
    LARGE_INTEGER timeout;
    ULONG number_of_handles;
    ULONG exclusive;
    AfdPollHandleInfo handles[1]; // NOLINT(modernize-avoid-c-arrays): the driver's layout
};

using NtCreateFileFn = NtStatus(NTAPI*)(PHANDLE, ACCESS_MASK, NtObjectAttributes*, NtIoStatusBlock*,
                                        PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
using NtDeviceIoControlFileFn = NtStatus(NTAPI*)(HANDLE, HANDLE, PVOID, PVOID, NtIoStatusBlock*,
                                                 ULONG, PVOID, ULONG, PVOID, ULONG);
using RtlNtStatusToDosErrorFn = ULONG(NTAPI*)(NtStatus);

struct NtApi {
    NtCreateFileFn create_file = nullptr;
    NtDeviceIoControlFileFn device_io_control = nullptr;
    RtlNtStatusToDosErrorFn status_to_dos_error = nullptr;

    [[nodiscard]] bool ok() const noexcept {
        return create_file != nullptr && device_io_control != nullptr &&
               status_to_dos_error != nullptr;
    }
};

template <class Function>
Function lookup(HMODULE module, const char* name) noexcept {
    // Through void(*)(): the one function pointer type a FARPROC converts to without warnings.
    return reinterpret_cast<Function>(reinterpret_cast<void (*)()>(::GetProcAddress(module, name)));
}

// ntdll is mapped into every process; looked up by name, so no import library is needed.
const NtApi& nt_api() noexcept {
    static const NtApi kApi = [] {
        NtApi result;
        if (const HMODULE ntdll = ::GetModuleHandleW(L"ntdll.dll"); ntdll != nullptr) {
            result.create_file = lookup<NtCreateFileFn>(ntdll, "NtCreateFile");
            result.device_io_control =
                lookup<NtDeviceIoControlFileFn>(ntdll, "NtDeviceIoControlFile");
            result.status_to_dos_error =
                lookup<RtlNtStatusToDosErrorFn>(ntdll, "RtlNtStatusToDosError");
        }
        return result;
    }();
    return kApi;
}

[[nodiscard]] Error nt_error(NtStatus status, std::string_view what) {
    return Error::from_win32(nt_api().status_to_dos_error(status)).with_context(what);
}

[[nodiscard]] Error last_error(std::string_view what) {
    return Error::from_win32(::GetLastError()).with_context(what);
}

// A handle on the AFD driver, associated with `port`, to issue poll requests on.
[[nodiscard]] Result<HANDLE> open_afd_helper(HANDLE port) {
    const NtApi& api = nt_api();
    // Any name under \Device\Afd opens the driver; the suffix only labels the handle.
    static std::array<wchar_t, 19> name{L"\\Device\\Afd\\Degitx"};
    NtUnicodeString path{
        .length = static_cast<USHORT>((name.size() - 1) * sizeof(wchar_t)),
        .maximum_length = static_cast<USHORT>(name.size() * sizeof(wchar_t)),
        .buffer = name.data(),
    };
    NtObjectAttributes attributes{
        .length = sizeof(NtObjectAttributes),
        .root_directory = nullptr,
        .object_name = &path,
        .attributes = 0,
        .security_descriptor = nullptr,
        .security_quality_of_service = nullptr,
    };
    if (!api.ok()) {
        return Error{Errc::unsupported, "ntdll lacks the AFD entry points"};
    }
    HANDLE helper = nullptr;
    NtIoStatusBlock iosb{};
    const NtStatus status =
        api.create_file(&helper, SYNCHRONIZE, &attributes, &iosb, nullptr, 0,
                        FILE_SHARE_READ | FILE_SHARE_WRITE, kFileOpen, 0, nullptr, 0);
    if (status != kStatusSuccess) {
        return nt_error(status, "opening \\Device\\Afd");
    }
    if (::CreateIoCompletionPort(helper, port, 0, 0) == nullptr) {
        const DWORD error = ::GetLastError();
        ::CloseHandle(helper);
        return Error::from_win32(error).with_context("CreateIoCompletionPort(AFD helper)");
    }
    // Nobody waits on the handle itself; spare the kernel signalling it.
    ::SetFileCompletionNotificationModes(helper, FILE_SKIP_SET_EVENT_ON_HANDLE);
    return helper;
}

// The socket AFD knows: below any layered service provider stacked on `socket`.
[[nodiscard]] SOCKET base_socket(SOCKET socket) noexcept {
    // Out-parameters of WSAIoctl (through void*), so not const.
    auto base = INVALID_SOCKET; // NOLINT(misc-const-correctness)
    DWORD bytes = 0;            // NOLINT(misc-const-correctness)
    if (::WSAIoctl(socket, SIO_BASE_HANDLE, nullptr, 0, &base, sizeof(base), &bytes, nullptr,
                   nullptr) == 0 &&
        base != INVALID_SOCKET) {
        return base;
    }
    return socket;
}

// What to ask AFD for. A reset, a failed connect and the socket's own closing are always asked
// for: like epoll, errors and hang-ups are reported whatever the interest.
[[nodiscard]] ULONG to_afd(Interest interest) noexcept {
    ULONG events = kAfdPollAbort | kAfdPollConnectFail | kAfdPollLocalClose;
    if (has(interest, Interest::read)) {
        events |= kAfdPollReceive | kAfdPollAccept | kAfdPollDisconnect;
    }
    if (has(interest, Interest::write)) {
        events |= kAfdPollSend;
    }
    return events;
}

// What AFD reported. The peer's FIN is readable, as on epoll (the read meets the end); a reset
// is readable as well as error and hang-up, so the owner reads what came before it and the
// read reports the reset.
[[nodiscard]] std::uint8_t from_afd(ULONG events) noexcept {
    std::uint8_t bits = 0;
    if ((events & (kAfdPollReceive | kAfdPollAccept | kAfdPollDisconnect)) != 0) {
        bits |= IoEvents::kReadable;
    }
    if ((events & kAfdPollSend) != 0) {
        bits |= IoEvents::kWritable;
    }
    if ((events & kAfdPollAbort) != 0) {
        bits |= IoEvents::kReadable | IoEvents::kError | IoEvents::kHangup;
    }
    if ((events & kAfdPollConnectFail) != 0) {
        bits |= IoEvents::kError | IoEvents::kHangup;
    }
    return bits;
}

[[nodiscard]] std::uint8_t mask(Interest interest) noexcept {
    std::uint8_t bits = IoEvents::kError | IoEvents::kHangup;
    if (has(interest, Interest::read)) {
        bits |= IoEvents::kReadable;
    }
    if (has(interest, Interest::write)) {
        bits |= IoEvents::kWritable;
    }
    return bits;
}

class AfdPoller final : public Poller {
public:
    explicit AfdPoller(HANDLE port) : port_(port) {}
    AfdPoller(const AfdPoller&) = delete;
    AfdPoller& operator=(const AfdPoller&) = delete;
    AfdPoller(AfdPoller&&) = delete;
    AfdPoller& operator=(AfdPoller&&) = delete;

    ~AfdPoller() override {
        // A request in flight writes its state when it ends, so the states must outlive it:
        // cancel all of them, then dequeue the cancellations before anything is freed.
        for (const Group& group : groups_) {
            ::CancelIoEx(group.afd, nullptr);
        }
        drain_in_flight();
        for (const Group& group : groups_) {
            ::CloseHandle(group.afd);
        }
        if (in_flight() > 0) {
            // Not seen to end within the drain's budget: freeing the states would hand the
            // kernel freed memory, so they are leaked.
            for (std::unique_ptr<SocketState>& state : states_) {
                const SocketState* leaked = state.release();
                static_cast<void>(leaked);
            }
        }
        ::CloseHandle(port_);
    }

    Status add(SocketHandle socket, std::uint64_t token, Interest interest) override {
        DEGITX_ASSERT(!active_.contains(token));
        DEGITX_TRY_ASSIGN(const std::size_t group, join_group());
        const auto handle = static_cast<SOCKET>(socket);
        auto owned = std::make_unique<SocketState>(token, base_socket(handle), group);
        SocketState* state = owned.get();
        state->interest = interest;
        const NtStatus status = issue(*state, to_afd(interest));
        if (status != kStatusSuccess && status != kStatusPending) {
            --groups_[group].members;
            return nt_error(status, "AFD poll (not a socket?)");
        }
        states_.push_back(std::move(owned));
        active_.emplace(token, state);
        return {};
    }

    Status modify(SocketHandle /*socket*/, std::uint64_t token, Interest interest) override {
        const auto it = active_.find(token);
        if (it == active_.end()) {
            return Error{Errc::not_found, "AFD poller: not registered"};
        }
        it->second->interest = interest;
        update(*it->second);
        return {};
    }

    void remove(SocketHandle /*socket*/, std::uint64_t token) noexcept override {
        const auto it = active_.find(token);
        if (it == active_.end()) {
            return;
        }
        SocketState& state = *it->second;
        state.removed = true;
        // Before the caller closes the socket. The cancelled request still completes and is
        // discarded then; the state waits for it in states_.
        if (state.pending && !state.cancelling) {
            cancel(state);
        }
        active_.erase(it);
        std::erase(failed_, token);
        ++removed_;
    }

    Result<std::size_t> wait(std::span<PollEvent> out, std::chrono::nanoseconds timeout) override {
        if (out.empty()) {
            return std::size_t{0};
        }
        // Poll again what the last batch reported, now that the loop has dealt with it.
        repoll_reported();
        std::size_t count = report_failures(out);

        const auto start = std::chrono::steady_clock::now();
        for (int pass = 0;; ++pass) {
            DWORD wait_ms = INFINITE;
            if (count > 0) {
                wait_ms = 0;
            } else if (timeout != kWaitForever) {
                const auto spent = std::chrono::steady_clock::now() - start;
                wait_ms = static_cast<DWORD>(timeout_ms(timeout - spent));
            }
            std::array<OVERLAPPED_ENTRY, 128> entries{};
            const auto room =
                static_cast<ULONG>(std::min<std::size_t>(entries.size(), out.size() - count));
            ULONG dequeued = 0;
            if (room > 0 && ::GetQueuedCompletionStatusEx(port_, entries.data(), room, &dequeued,
                                                          wait_ms, FALSE) == FALSE) {
                const DWORD error = ::GetLastError();
                if (error != WAIT_TIMEOUT) {
                    return Error::from_win32(error).with_context("GetQueuedCompletionStatusEx");
                }
                dequeued = 0;
            }

            bool woken = false;
            bool repolled = false;
            for (ULONG i = 0; i < dequeued; ++i) {
                if (entries[i].lpOverlapped == nullptr) {
                    woken = true;
                    continue;
                }
                absorb(entries[i], out, count, repolled);
            }
            count += report_failures(out.subspan(count));
            // Nothing for the loop, so nothing it still has to act on: whatever was absorbed was
            // filtered out, and its socket must be polled again before waiting on, or it would
            // sit without a request for the rest of this wait.
            if (count == 0) {
                repoll_reported();
            }
            collect_garbage();

            // Windows ends a wait on a timer tick, up to a tick (15.6 ms by default) before its
            // timeout: wait out the rest, or run_once() would return before a timer is due.
            if (count == 0 && !woken && dequeued == 0 && wait_ms != 0 && wait_ms != INFINITE &&
                std::chrono::steady_clock::now() - start < timeout) {
                continue;
            }

            // A request cancelled to widen its interest has just been issued again, and its
            // answer (often immediate) is what the loop waits for: look again, a few times
            // within what is left of the timeout.
            if (count > 0 || woken || !repolled || pass >= 3) {
                break;
            }
        }
        return count;
    }

    void wake() noexcept override { ::PostQueuedCompletionStatus(port_, 0, 0, nullptr); }

    std::string_view name() const noexcept override { return "afd"; }

private:
    static constexpr std::size_t kGroupSize = 32; // sockets per helper, as in wepoll and mio

    struct SocketState;

    // One poll request. The status block comes first: its address is the request's APC context,
    // returned as the completion's lpOverlapped, and leads back here.
    struct PollRequest {
        NtIoStatusBlock iosb;
        AfdPollInfo info;
        SocketState* owner;
    };

    struct SocketState {
        SocketState(std::uint64_t registration, SOCKET polled_socket,
                    std::size_t group_index) noexcept
            : token(registration), base(polled_socket), group(group_index) {
            request.owner = this;
        }

        PollRequest request{};
        std::uint64_t token;
        SOCKET base;       // the handle AFD polls
        std::size_t group; // index into groups_
        Interest interest = Interest::none;
        ULONG polled = 0;     // AFD events of the request in flight
        bool pending = false; // a request is in flight
        bool cancelling = false;
        bool removed = false;
        bool closed = false; // closed under its request: nothing left to poll
    };

    struct Group {
        HANDLE afd;
        std::size_t members;
    };

    Result<std::size_t> join_group() {
        for (std::size_t i = 0; i < groups_.size(); ++i) {
            if (groups_[i].members < kGroupSize) {
                ++groups_[i].members;
                return i;
            }
        }
        DEGITX_TRY_ASSIGN(HANDLE afd, open_afd_helper(port_));
        groups_.push_back(Group{.afd = afd, .members = 1});
        return groups_.size() - 1;
    }

    void repoll_reported() {
        for (const std::uint64_t token : reported_) {
            if (const auto it = active_.find(token); it != active_.end()) {
                update(*it->second);
            }
        }
        reported_.clear();
    }

    // Brings the socket's request in line with its interest.
    void update(SocketState& state) {
        if (state.removed || state.closed) {
            return;
        }
        const ULONG want = to_afd(state.interest);
        if (state.pending) {
            // The request in flight covers it already: keep it. It may complete for an event no
            // longer wanted; that is filtered out and the socket polled again.
            if ((want & ~state.polled) == 0) {
                return;
            }
            // It asks for less than is now wanted: it has to go, and is issued again when its
            // cancellation is dequeued.
            if (!state.cancelling) {
                cancel(state);
            }
            return;
        }
        const NtStatus status = issue(state, want);
        if (status != kStatusSuccess && status != kStatusPending) {
            failed_.push_back(state.token);
        }
    }

    NtStatus issue(SocketState& state, ULONG want) noexcept {
        PollRequest& request = state.request;
        request.info.timeout.QuadPart = std::numeric_limits<LONGLONG>::max();
        request.info.number_of_handles = 1;
        request.info.exclusive = FALSE;
        request.info.handles[0].handle =
            reinterpret_cast<HANDLE>(state.base); // NOLINT(performance-no-int-to-ptr)
        request.info.handles[0].events = want;
        request.info.handles[0].status = 0;
        request.iosb.status = kStatusPending;
        request.iosb.information = 0;
        // Success and pending alike leave a completion to come.
        const NtApi& api = nt_api();
        DEGITX_ASSERT(api.ok()); // checked when the poller was created
        const NtStatus status = api.device_io_control(
            groups_[state.group].afd, nullptr, nullptr, &request.iosb, &request.iosb, kIoctlAfdPoll,
            &request.info, sizeof(request.info), &request.info, sizeof(request.info));
        if (status == kStatusSuccess || status == kStatusPending) {
            state.pending = true;
            state.cancelling = false;
            state.polled = want;
        }
        return status;
    }

    void cancel(SocketState& state) noexcept {
        state.cancelling = true;
        // CancelIoEx finds a request by the status block it was issued with.
        ::CancelIoEx(groups_[state.group].afd, reinterpret_cast<LPOVERLAPPED>(&state.request.iosb));
    }

    void absorb(const OVERLAPPED_ENTRY& entry, std::span<PollEvent> out, std::size_t& count,
                bool& repolled) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): see PollRequest
        auto* request = reinterpret_cast<PollRequest*>(entry.lpOverlapped);
        SocketState& state = *request->owner;
        state.pending = false;
        state.cancelling = false;
        state.polled = 0;
        if (state.removed) {
            return; // freed by collect_garbage()
        }
        const NtStatus status = request->iosb.status;
        if (status == kStatusCancelled) {
            update(state); // cancelled to widen the interest: issue the wider request
            repolled = true;
            return;
        }
        std::uint8_t bits = 0;
        if (status < 0) {
            bits = IoEvents::kError; // the request itself failed
        } else if (request->info.number_of_handles >= 1) {
            const ULONG events = request->info.handles[0].events;
            if ((events & kAfdPollLocalClose) != 0) {
                // Closed without being removed first: nothing left to poll.
                state.closed = true;
                return;
            }
            bits = from_afd(events);
        }
        bits &= mask(state.interest);
        reported_.push_back(state.token);
        if (bits != 0 && count < out.size()) {
            out[count++] = PollEvent{.token = state.token, .events = bits};
        }
    }

    // Reports each socket a request could not be issued for, once, as an error: the owner
    // learns at once that it cannot be watched.
    std::size_t report_failures(std::span<PollEvent> out) {
        std::size_t count = 0;
        while (!failed_.empty() && count < out.size()) {
            const std::uint64_t token = failed_.back();
            failed_.pop_back();
            const auto it = active_.find(token);
            if (it == active_.end() || it->second->pending) {
                continue;
            }
            out[count++] = PollEvent{.token = token, .events = IoEvents::kError};
        }
        return count;
    }

    // Frees removed states whose request has ended, once enough have piled up.
    void collect_garbage() {
        if (removed_ == 0 || (removed_ < 64 && removed_ * 2 < states_.size())) {
            return;
        }
        const auto done = [](const std::unique_ptr<SocketState>& state) {
            return state->removed && !state->pending;
        };
        for (const std::unique_ptr<SocketState>& state : states_) {
            if (done(state)) {
                --groups_[state->group].members;
            }
        }
        removed_ -= std::erase_if(states_, done);
    }

    [[nodiscard]] std::size_t in_flight() const noexcept {
        return static_cast<std::size_t>(std::ranges::count_if(
            states_, [](const std::unique_ptr<SocketState>& state) { return state->pending; }));
    }

    // Dequeues completions until no request is in flight, or about a second has passed.
    void drain_in_flight() noexcept {
        for (int tries = 0; tries < 50 && in_flight() > 0; ++tries) {
            std::array<OVERLAPPED_ENTRY, 64> entries{};
            ULONG dequeued = 0;
            if (::GetQueuedCompletionStatusEx(port_, entries.data(),
                                              static_cast<ULONG>(entries.size()), &dequeued, 20,
                                              FALSE) == FALSE) {
                continue;
            }
            for (ULONG i = 0; i < dequeued; ++i) {
                if (entries[i].lpOverlapped != nullptr) {
                    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): see PollRequest
                    reinterpret_cast<PollRequest*>(entries[i].lpOverlapped)->owner->pending = false;
                }
            }
        }
    }

    HANDLE port_;
    std::vector<Group> groups_;
    std::vector<std::unique_ptr<SocketState>> states_; // every state, removed ones too
    std::unordered_map<std::uint64_t, SocketState*> active_;
    std::vector<std::uint64_t> reported_; // polled again at the next wait()
    std::vector<std::uint64_t> failed_;   // a request could not be issued
    std::size_t removed_ = 0;
};

} // namespace

Result<std::unique_ptr<Poller>> create_native_poller() {
    if (!nt_api().ok()) {
        return Error{Errc::unsupported, "ntdll lacks NtCreateFile / NtDeviceIoControlFile"};
    }
    HANDLE port = ::CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    if (port == nullptr) {
        return last_error("CreateIoCompletionPort");
    }
    return std::unique_ptr<Poller>(std::make_unique<AfdPoller>(port));
}

Result<std::unique_ptr<Poller>> create_poll_poller() {
    return Error{Errc::unsupported, "the poll backend is POSIX only"};
}

} // namespace degitx::async::detail
