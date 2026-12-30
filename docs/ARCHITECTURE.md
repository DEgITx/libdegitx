# libdegitx — architecture

libdegitx is a cross-platform C++20 library of reusable building blocks (namespace `degitx`):
foundational types, data structures and algorithms, codecs, and complete shared components.
It exists so that the same things — error handling, containers, JSON, an event loop,
sockets, HTTP, logging — are written **once**, tested and benchmarked properly, and
shared by every project instead of being re-implemented in each of them.

Consumers, in order of adoption:
1. **dxdemon** — background content-aggregation service (first consumer, drives priorities).
2. **librats** — P2P networking library, built on libdegitx since librats 4.0.
3. Other projects (`dx`, `ii`, ...) later, as needed.

Status and the order of the remaining work: `docs/PLAN.md`.
Decisions that change this document are recorded as ADRs in `docs/adr/`.

---

## 1. Scope

**Belongs in libdegitx:** anything generic that more than one project needs or plausibly will:
foundational types, data structures and algorithms, codecs and parsers, OS abstraction,
async runtime, networking and protocols, logging/metrics, storage wrappers, service hosting.

**Does not belong in libdegitx:**
- application or domain logic (content items, P2P overlay, game code);
- protocol logic specific to a single product (Noise handshake of librats, DHT, BitTorrent)
  — it may move here later if it becomes shared.

Code is added to libdegitx **when a consumer needs it**, not speculatively.
The plan orders work by what dxdemon needs first.

---

## 2. Principles

1. **Correct first, then fast, both proven.** Every component has unit tests including error
   paths; every hot path has a benchmark; every parser of untrusted input has a fuzz target.
2. **Efficient by construction.** No needless copies or allocations on hot paths;
   `std::string_view` / `std::span` for read-only input; zero-copy parsing where the format
   allows; batched syscalls; ~0% CPU when idle (no polling loops, no busy-waits).
3. **Minimal dependencies.** The standard library only, by default. External packages are
   allowed only for things not worth re-implementing (TLS, zlib, SQLite), they are
   **optional** (CMake options) and isolated in their own component. GTest/GMock and
   Google Benchmark are build-time only. New dependencies require an ADR.
4. **No exceptions thrown by our code.** Recoverable failures are `Result<T>`; broken
   invariants are assertions. The library is exception-neutral (it does not force
   `-fno-exceptions` on consumers).
5. **One style, one way.** One error type, one async model, one logging facility, one
   naming convention across all components.
6. **Explicit ownership and dependencies.** RAII everywhere, no owning raw pointers, no
   mutable globals except where a process-wide facility is inherent (logging sinks, metrics
   registry) and those are explicit and thread-safe.
7. **Portable public API.** Public headers never include OS headers (`<windows.h>`,
   `<sys/socket.h>`, ...) and contain no OS `#ifdef`s where avoidable. OS code lives in
   `platform/` directories and is selected by CMake.

---

## 3. Platforms and toolchains

| OS | Architectures | Toolchains (minimum) | Status |
|---|---|---|---|
| Windows 10+ | x64, arm64 | MSVC 19.44 (VS 2022 17.14), clang-cl 19 | primary, CI |
| Windows 10+ | x86 | MSVC 19.44 only | CI |
| Linux | x64, arm64 | GCC 14, Clang 19 (libstdc++ or libc++) | CI |
| Linux | i686 | GCC 14, Clang 19 | CI (GCC, multilib) |
| macOS 13.3+ | arm64, x64 | Apple Clang 16 (Xcode 16) | CI |
| Android (API 24+) | arm64-v8a, armeabi-v7a, x86_64, x86 | NDK r28+ (Clang 19+, libc++) | CI build (arm64, armv7); tests on device via adb |
| iOS 16.3+ | arm64 (devices, Simulator) | Apple Clang 16 (Xcode 16) | CI build (device); tests in the Simulator, without `tls` |

32-bit targets (ADR 0018) need SSE2 floating point on x86 and ARMv7-A on arm. Not supported:
clang-cl for 32-bit x86 (Clang miscompiles coroutines for that ABI), 32-bit arm Windows,
big-endian targets. All of these are rejected at configure time and by `platform.hpp`.
iOS: the Simulator build runs the tests through `tools/ios-sim-test.sh` (`xcrun simctl spawn`);
it has no `tls`, because the openssl port of our vcpkg baseline builds every arm64 iOS target for
devices. On iOS `tls::TrustStore::system()` is `Errc::unsupported` (iOS lists no roots; SecTrust
verification is not implemented), so `https` needs explicit roots there.
MinGW is not a supported target; an optional local-only preset (`windows-mingw-debug`)
exists for quick GCC/Clang warning checks on Windows, without CI or guarantees.

Notes:
- macOS 13.3 / iOS 16.3 are the minimums where libc++ ships floating-point `std::to_chars`.
- UTF-8 everywhere. `char` strings are UTF-8; conversion to UTF-16 happens only at the
  Windows API boundary, with invalid input reported as an error (never silently dropped).
  MSVC builds with `/utf-8`.
- C++20 only. No C++23 library or language features (`std::expected`, `std::print`,
  `std::move_only_function`, deducing `this`, ...). Where a C++23 facility would fit, our
  type mirrors its API so a later switch is mechanical.
- Avoid C++20 facilities that are unevenly implemented across our toolchains:
  `<chrono>` time zones / tzdb, `std::jthread` on older Apple libc++ (check), modules.

---

## 4. Repository layout

```
libdegitx/
├── CMakeLists.txt                 # project, options, add_subdirectory(src/tests/bench/fuzz)
├── CMakePresets.json              # configure/build/test + workflow presets per platform
├── vcpkg.json                     # gtest, benchmark; features: tls, zlib, sqlite, bench-baselines
├── CLAUDE.md  README.md  LICENSE (MIT)  THIRD_PARTY_NOTICES.md  CHANGELOG.md
├── .clang-format  .clang-tidy  .editorconfig  .gitignore  .gitattributes
├── .github/workflows/ci.yml
├── cmake/
│   ├── DegitxOptions.cmake        # DEGITX_* options, top-level vs subproject defaults
│   ├── DegitxCompiler.cmake       # warnings, /utf-8, sanitizers (target-scoped, never global)
│   ├── DegitxComponent.cmake      # degitx_add_component / _test / _bench / _fuzz
│   └── config.hpp.in              # generated <degitx/config.hpp>: DEGITX_HAS_TLS, ...
├── src/                           # include root: #include <degitx/json/json.hpp>
│   └── degitx/
│       ├── core/                  # result.hpp, result.cpp, assert.hpp, ...
│       ├── json/
│       ├── async/
│       │   ├── event_loop.hpp
│       │   ├── event_loop.cpp
│       │   ├── detail/            # private-by-convention, may be included by public headers
│       │   └── platform/          # never included by public headers
│       │       ├── epoll_poller.cpp       # linux, android
│       │       ├── kqueue_poller.cpp      # macos, ios
│       │       └── afd_poller.cpp         # windows
│       └── ...                    # one directory per component (see §5)
├── tests/
│   ├── support/                   # degitx_test_support: temp dirs, test clock, fake servers
│   └── <component>/*_test.cpp     # mirrors src/degitx/
├── bench/<component>/*_bench.cpp  # Google Benchmark, mirrors src/degitx/
├── fuzz/
│   ├── <component>/*_fuzz.cpp     # libFuzzer entry points
│   └── corpus/<target>/           # seed corpus + crash reproducers (regression inputs)
├── examples/                      # small runnable examples (later)
├── docs/
│   ├── ARCHITECTURE.md  PLAN.md
│   ├── components/                # per-component design notes for the bigger ones (json, async, http)
│   └── adr/                       # NNNN-title.md
└── tools/                         # dev-env.ps1, android-test.ps1, format scripts
```

### 4.1 Why headers and sources sit together (no `include/` + `src/` split)

Both layouts are legitimate (LLVM and Boost split, Abseil, Folly and Chromium `base` don't).
We co-locate because:
- a component is one directory: header, implementation and its `platform/` code side by side;
  navigation and code review are simpler, and moving or renaming a component is one `git mv`;
- the main way to consume libdegitx is `add_subdirectory` from a submodule, where there is no
  installed-headers boundary to maintain;
- the public/private boundary is still explicit, by rule rather than by tree:
  - `platform/` — private; never included from a public header; never installed;
  - `detail/` — implementation details that public templates need; installed, but not API;
  - everything else under `src/degitx/<component>/` — public API.
- the build enforces the rule: a component's public headers are its CMake `HEADERS` file set,
  which is also the install list (ADR 0019). A private header outside `platform/` (one that
  includes a third-party library's headers) is listed under `PRIVATE_HEADERS`.

The same layout is used by dxdemon (`src/dxd/<module>/`), so both projects feel the same.

`tests/`, `bench/`, `fuzz/` are separate trees (not co-located `*_test.cpp`) so that `src/`
contains only shipped code and test-only dependencies never leak into component targets.

### 4.2 Conventions

- Include root is `src/`. All includes of libdegitx headers — **including inside libdegitx** —
  use angle brackets and the full path: `#include <degitx/net/socket.hpp>`.
  No relative includes.
- Directory = namespace: `src/degitx/json/` ↔ `degitx::json`. Exception: `core` types live
  directly in `degitx` (`degitx::Result`, `degitx::Error`, `degitx::Array`) because
  they are used everywhere. Details go to `degitx::<component>::detail`.
- Each component is a static library target `degitx_<component>` with alias
  `degitx::<component>`. `degitx::common` is an INTERFACE target linking every enabled
  component.
- Shared build (ADR 0020, experimental `DEGITX_SHARED`): every component goes into one shared
  library `degitx`, and `degitx::<component>` links it. Public headers mark each function
  defined out of line with `DEGITX_API` (`<degitx/core/export.hpp>`; empty in a static build).
  Inside `src/`, components link each other by target name `degitx_<component>`.
- Test executables: `degitx_test_<component>`; benchmarks: `degitx_bench_<component>`;
  fuzz targets: `degitx_fuzz_<target>`.
- Generated headers go to the build tree (`<build>/generated/degitx/config.hpp`), never to `src/`.

---

## 5. Components

Dependencies form a DAG enforced by CMake target links; a component may depend only on
components listed in its "depends on" column. `core` depends on the standard library only.

| Component | Namespace | Contents | Depends on | External |
|---|---|---|---|---|
| core | `degitx` | platform/compiler macros, assert, `Result`/`Error`, scope_exit, endian/byte I/O, fast hash (rapidhash), stable hash of names (`fnv1a_64`), crc32/crc32c (hardware-accelerated), containers (`Array`, `String`, `FixedString`, `InplaceFunction`, `FunctionRef`, `RingBuffer`, bounded MPMC/SPSC queues, `HashMap`/`HashSet`, `SlotMap`, `BitSet`, `FixedBitSet`, `IntervalSet`, `LruCache`, `ExpiringMap`), `TypeId` without RTTI, estimators (`Ewma`, windowed min/max, `RateMeter`), retry pauses (`Backoff`), aligned alloc + arenas and pools (`std::pmr`), `OffsetAllocator`, ASCII/UTF-8 string utils, UTF-8 ⇄ UTF-16, number parsing (`from_chars`), hex/base64, time (UTC timestamps, RFC 3339/1123/822 parse & format), non-crypto PRNG | — | — |
| sys | `degitx::sys` | OS error capture, files (read/write, atomic replace), mapped files, dynamic libraries, env, standard paths (incl. Android/iOS sandboxes), CPU info/features, thread naming/affinity, CSPRNG, process info | core | — |
| log | `degitx::log` | leveled, categorized logging, sinks (console, rotating file, logcat, os_log, OutputDebugString), optional async delivery | core, sys | — |
| metrics | `degitx::metrics` | counters, gauges, histograms, registry with labels, Prometheus text and JSON snapshot | core, json | — |
| json | `degitx::json` | SAX parser, DOM, writer, JSONC, struct binding (`DEGITX_JSON_FIELDS`) | core | — |
| bencode | `degitx::bencode` | BEP 3: zero-copy decoding into a token index (limits, verbatim bytes of any value), canonical streaming writer | core | — |
| text | `degitx::text` | charset → UTF-8 decoding, HTML entities, HTML → text, whitespace normalization | core | — |
| xml | `degitx::xml` | pull/SAX parser (XXE-safe), namespaces, light DOM | core, text | — |
| url | `degitx::url` | RFC 3986 parse/normalize/resolve, percent-encoding, query params | core | — |
| crypto | `degitx::crypto` | SHA-1/256/512 (hardware SHA where present), BLAKE2s/b, HMAC, HKDF, ChaCha20 (AVX2/SSE2/NEON), Poly1305, ChaCha20-Poly1305, X25519, constant-time compare, secure zero | core | — |
| compress | `degitx::compress` | deflate/inflate/gzip, streaming, output limits | core | zlib (optional) |
| async | `degitx::async` | event loop + pollers (epoll / kqueue / AFD), timers, `post`, callback API, `Task<T>`, `TaskScope`, cancellation & timeouts, async sync primitives, channels, `ThreadPool` | core, sys | — |
| net | `degitx::net` | IP addresses with and without a port, TCP/UDP sockets, async socket ops, UDP batches, multicast, DNS, Happy Eyeballs connect, receive/send buffers, token bucket, `Stream` abstraction | core, sys, async | — |
| tls | `degitx::tls` | TLS client/server over `net::Stream`, system trust stores | net, crypto | OpenSSL (optional) |
| http | `degitx::http` | incremental HTTP/1.1 parser, client (pool, redirects, gzip, conditional requests), server | net, url, [tls], [compress] | — |
| ws | `degitx::ws` | WebSocket client/server (RFC 6455) | http, crypto, sys | — |
| mail | `degitx::mail` | MIME parser, IMAP client (IDLE) | net, tls, text | — |
| cron | `degitx::cron` | cron expressions, interval jobs, scheduler on the event loop | async | — |
| bus | `degitx::bus` | in-process typed pub/sub with backpressure policies | async | — |
| sqlite | `degitx::sqlite` | RAII connection/statement, typed binding, transactions, migrations, async facade | core, sys, async | SQLite (optional) |
| service | `degitx::service` | service host: Windows Service, systemd, launchd, console mode, graceful shutdown | sys, log, async | — |

Optional components are built only when their dependency is enabled
(`DEGITX_WITH_OPENSSL`, `DEGITX_WITH_ZLIB`, `DEGITX_WITH_SQLITE`). Their availability is
exported in `<degitx/config.hpp>` (`DEGITX_HAS_TLS`, ...). Consumers of `http` without
TLS get `Errc::unsupported` for `https` URLs, not a build failure.

---

## 6. Cross-cutting design

### 6.1 Errors

```cpp
namespace degitx {
enum class Errc : std::uint8_t {      // portable categories; callers branch on these
    unknown, invalid_argument, out_of_range, not_found, already_exists, permission_denied,
    unsupported, invalid_state, parse_error, protocol_error, data_corrupted, limit_exceeded,
    resource_exhausted, busy, io_error, connection_refused, connection_reset, ...,
    closed, timed_out, cancelled, internal,
};
enum class ErrorDomain : std::uint8_t { none, posix, win32, openssl, sqlite, zlib };

class Error {                       // 16 bytes (12 on 32-bit), cheap to move and copy
    std::uint32_t head_;            // Errc, ErrorDomain and the kind of text
    std::int32_t native_;           // errno / GetLastError / WSA / SSL / sqlite code
    const char* text_;              // a literal, or an immutable, ref-counted text chain, or null
public:
    constexpr explicit Error(Errc);                    // no allocation, literal type
    constexpr Error(Errc, StaticText literal);         // "unexpected end": no allocation
    Error(Errc, /* any other string */);               // copied: std::format("... at {}", i)
    constexpr Error(Errc, ErrorDomain, std::int32_t native);
    static Error from_errno(int);  static Error from_win32(std::uint32_t);
    Errc code() const;  ErrorDomain domain() const;  std::int32_t native_code() const;
    Error with_context(std::string_view what) &&;      // prepends "what: ", O(1)
    std::string message() const;    // "loading config: open 'x.jsonc': No such file or directory (posix 2)"
};

template <class T> class [[nodiscard]] Result;   // API mirrors std::expected<T, Error>
using Status = Result<void>;
}
```

- `Error` is the only error type. `error == Errc::x` compares the category; `==` between errors
  compares category, domain and native code (never the text).
- `message()` = contexts (outermost first) + the innermost part: the description if one was
  given, else the OS text of the native code (looked up lazily: `strerror`-equivalent for
  `posix`, `FormatMessageW` in English for `win32`), else the category text; a native code is
  appended as `(domain code)`. Components with their own error tables (OpenSSL, SQLite) attach
  the library's text as context when creating the error.
- A description that is a string literal is kept by pointer: no allocation (ADR 0027). `StaticText`
  accepts literals only, at compile time; every other string is copied.
- The context chain is allocated **only** when other text is attached (cold path). Copying an
  `Error` bumps an atomic refcount; adding context is O(1) (new head node pointing at the old
  chain); destroying a chain is iterative. An `Error` without a chain is a literal type.
- `Result<T>` mirrors the `std::expected` API: `has_value`, `operator bool`, `operator*`/`->`,
  `value`, `error`, `value_or`, `emplace`, `and_then`, `transform`, `or_else`,
  `transform_error`, all ref qualifications; plus `with_context(what)` and comparison with values,
  errors and `Errc`. An error converts implicitly (`return Errc::not_found;`,
  `return Error{...};`); `kUnexpect` constructs one explicitly. `value()` of an error and
  `error()` of a value are checked failures in every build (the message includes the error and
  the caller's location); `operator*` asserts in debug builds only, like `std::expected`.
  Assignment has the strong exception guarantee.
- Propagation: `DEGITX_TRY(expr)` (discards the value), `DEGITX_TRY_ASSIGN(decl, expr)`;
  coroutine variants `DEGITX_CO_TRY`, `DEGITX_CO_TRY_ASSIGN` (use `co_return`). Macros use
  unique names (`__COUNTER__`); an lvalue `Result` is copied from, a temporary is moved from.
  `TRY_ASSIGN` necessarily leaves the moved-from `Result` in the enclosing scope (under its
  unique name): portable C++ has no statement expressions.
- Expected non-error outcomes are **not** errors: "would block", "end of stream",
  "need more input" are part of the respective API's vocabulary (e.g. `IoResult`,
  parser `State`), keeping hot paths free of `Error` construction.
- OS errors are captured via `sys::last_os_error()` / `Error::from_errno(e)` /
  `Error::from_win32(e)`, which map native codes to `Errc` (`errc_from_errno`,
  `errc_from_win32`).

### 6.2 Assertions

- `DEGITX_ASSERT(cond)`, `DEGITX_ASSERT_MSG(cond, fmt, args...)` — debug builds only
  (`DEGITX_ASSERTS_ENABLED`, default `!NDEBUG`); in release the expression is still compiled
  (type-checked, in a discarded `if constexpr` branch) but not evaluated.
- `DEGITX_CHECK(cond)`, `DEGITX_CHECK_MSG(...)` — always on, for cheap checks guarding
  memory safety.
- `DEGITX_UNREACHABLE()` — check failure in debug, `std::unreachable`-equivalent hint in release.
- All of them work in `constexpr` functions (a failure during constant evaluation is a compile
  error). Messages are formatted with `std::format` only on failure; the condition is evaluated
  exactly once.
- The failure handler is replaceable (`set_assert_handler`, e.g. to log and flush before
  abort) but the process is aborted after it returns — there is no "continue" mode, so code
  after a failed check is never executed. A failure inside the handler bypasses it. The default
  handler writes one report to stderr (`write_assert_failure`). Tests use GTest death tests,
  spelled `EXPECT_DEATH_IF_SUPPORTED` (GTest has none on iOS, where they are skipped).

### 6.3 Memory

- Standard containers and `std::string` are the default. A primitive of our own is justified when
  it is measurably faster or smaller, does what `std` does not (an allocator that moves with the
  container, a promise not to allocate, the same behaviour on every platform), or makes the code of
  its users clearly simpler (ADR 0025). Each has a benchmark against the `std` alternative; a small
  loss is acceptable when the header or an ADR says what it buys. Today: `Array`, `String` (ADR
  0028), `FixedString` (ADR 0030), ring buffers, I/O buffers, and the ADR 0022 set
  (`HashMap`/`HashSet`, `SlotMap`, `BitSet`, `IntervalSet`, `LruCache`, `ExpiringMap`).
- Arenas are `std::pmr::memory_resource` implementations (monotonic, with marker/rewind
  scopes), so they work with `std::pmr::vector` / `std::pmr::string` and the other `std::pmr`
  containers. They align the **address**, not the offset, and check size arithmetic for overflow.
  `MonotonicArena` grows by blocks from an upstream resource (or has a fixed capacity with
  `null_memory_resource`), rewinds to markers (`ArenaScope`) keeping its blocks for reuse, and
  poisons memory it is not handing out in AddressSanitizer builds, so use-after-rewind is caught.
  `VirtualArena` (ADR 0028) does the same over one range of reserved address space, committed as it
  grows: after its peak it asks the system for nothing. `BlockPool` hands out blocks of one size.
- Allocators (ADR 0025) are a template parameter of the container, `std::allocator` by default, so
  they cost nothing where they are not used. `PmrAllocator` binds a container to a
  `memory_resource` at run time and moves with it. `Array`, `String`, `HashMap`, `HashSet`,
  `IntervalSet`, `SlotMap` and the queues take one. `RingBuffer` and the others do not take one yet.
- A container with an allocator does not touch it without growth: after `reserve(n)`, holding up
  to n elements allocates nothing, however many come and go (ADR 0026 for hash tables). Such a container is not copied
  implicitly (`clone()`). `SlotMap::try_emplace` never grows at all: a pool of a fixed size with
  stable addresses (ADR 0029).
- No macro changes the layout of a type: parts of one program may be built with different flags.
- Container element types may throw from constructors and copies (strong guarantee on growth,
  `move_if_noexcept` semantics); destructors must not throw. Our own code still never throws.
- Shared immutable data travels as `std::shared_ptr<const T>`; payloads broadcast to many
  receivers are serialized once.
- Out of memory is fatal (terminate); we do not propagate allocation failure as `Result`,
  except for explicitly bounded/limit-checked allocations (e.g. a parser refusing input that
  exceeds a configured size).

### 6.4 Strings, text, time and randomness

- UTF-8 `std::string` / `std::string_view`. `String` (ADR 0028) is for consumers that keep many short
  strings or choose where they live; our own APIs return `std::string`. `char8_t` is not used.
- Number parsing and formatting via `std::from_chars` / `std::to_chars` — never locale-dependent
  functions (`strtod`, `snprintf("%g")`, `iostream`). One exception, hidden in `parse_double`:
  libc++ before 20 (Apple, NDK r28) lacks `from_chars` for `double`, so there it uses `strtod_l`
  with an explicit "C" locale, after validating the grammar itself — results are identical on
  every platform.
- Invalid UTF-8 is handled per "maximal subpart" (Unicode §3.9, WHATWG): decoders report the
  length of the bad subpart, sanitizers replace it with one U+FFFD. Validation is strict
  (no overlongs, surrogates, values above U+10FFFF).
- Text codecs for untrusted input are strict (no whitespace, canonical padding and trailing
  bits); tolerant variants are separate, explicitly named functions where a format needs them
  (MIME, RSS dates).
- `std::format` for formatting; our types provide `std::formatter` specializations.
- Wall time is `std::chrono::system_clock` (UTC, microsecond precision in persisted forms);
  durations and deadlines use `steady_clock`. No tzdb: local time is obtained from the OS
  (`sys`) when needed (cron). `UtcTime` is `sys_time<microseconds>`; leap seconds are not
  counted (a parsed `:60` is the next minute). Calendar math is our own constexpr code
  (Hinnant's algorithms), not `std::chrono::year_month_day` formatting/parsing, which is uneven
  across standard libraries. Strict parsers (`parse_rfc3339`, `parse_http_date`) follow their
  RFCs; `parse_rss_date` is the explicit tolerant one for feeds and mail.
- URLs (ADR 0011): `url::Url` parses RFC 3986 strictly; text from the wild goes through the
  explicit `url::sanitize()` first, the same pattern of a strict parser plus a named tolerant
  step.
- Randomness (ADR 0003): `Xoshiro256PlusPlus` with our own distributions (`uniform_int`,
  `uniform_double`, `shuffle`, ...), so a seeded generator gives the same values on every
  platform; `std::` distributions are implementation-specific and are not used for anything that
  must be reproducible. It is not a secret source: keys, tokens and anti-spoofing ids come from
  the OS CSPRNG (`sys::secure_random`). No process-wide generator: each user owns one per
  thread, streams split with `jump()`.

### 6.5 Concurrency and async

**Model: one event loop per thread, readiness-based I/O, coroutines on top of callbacks**
(ADR 0006 and 0007; details in `docs/components/async.md`).

```
            ┌──────────────────────── degitx::async ───────────────────────────┐
  Task<T> / co_await ─▶ awaiters (socket ready, timer, post, channel, offload) │
            │                       │                                          │
            │        callback API: watch(handle, interest, cb), timers, post   │  ◀── librats-style code
            │                       │                                          │
            │   EventLoop ─▶ Poller: epoll (Linux/Android) │ kqueue (Apple)    │
            │                        AFD_POLL on IOCP (Windows) │ poll (fallback)
            └──────────────────────────────────────────────────────────────────┘
  ThreadPool: fork-join parallel_for (CPU) + blocking-task queue (SQLite, getaddrinfo, files)
```

- **EventLoop** owns all I/O and timer state of its thread; no locks on its internal paths.
  The only thread-safe entry points are `post(fn)` (MPSC queue + one coalesced wake-up per
  batch: eventfd / `EVFILT_USER` / `PostQueuedCompletionStatus`) and `stop()`.
- **Readiness model on every OS**, level-triggered semantics everywhere. On Windows it is
  implemented with `IOCTL_AFD_POLL` on an IOCP (the wepoll/mio technique, proven in librats):
  scalable like IOCP, but with the same semantics and buffer ownership as epoll/kqueue. A
  completion-based (proactor) API is deliberately not offered: it would force kernel-owned
  buffers through every API and complicate TLS layering. `io_uring` may be added later as an
  internal Linux backend if profiling justifies it (ADR).
- Poll results carry a **token** (registration slot + generation), not a bare fd, so a
  closed-and-reused handle can never receive a stale event and dispatch needs no hash lookup.
  Reports of one registration in a batch are merged (one callback per iteration);
  `Interest::none` leaves the OS registration, so a paused socket cannot spin the loop.
- **Timers**: indexed d-ary heap with O(log n) true cancellation (no tombstone growth);
  the loop computes its poll timeout from the nearest deadline, rounded up (no busy-spin);
  the clock is injectable for deterministic tests.
- **Callback API** (`watch`, `add_timer`, `post`, and `watch` on the `net` sockets, ADR 0023) is
  public and stable: librats runs its reactors on it, without coroutines on the data path.
- **`LoopThread`** is a loop and its thread; `stop()` runs what was posted before it. Work for the
  end of an iteration (batched writes) is one `defer` per iteration.
- **Coroutines** (ADR 0007): `Task<T>` is lazy, move-only, single-awaiter, uses symmetric
  transfer. The promise carries the task's loop and stop token, inherited by awaited tasks. An
  awaiter always resumes on its own loop, also when the task it awaited moved elsewhere with
  `resume_on`. `co_await offload(pool, fn)` runs blocking work on the `ThreadPool` and resumes
  back on the loop. `sync_wait(loop, task)` runs a task from non-coroutine code (main, tests).
  Exceptions are not used: `unhandled_exception()` terminates.
- **Structured concurrency**: tasks are spawned into a `TaskScope`, which must be joined
  (`co_await scope.join()`); destroying a scope with running tasks is a `DEGITX_CHECK`.
  Cancellation is `async::StopSource` / `StopToken` (the `std::stop_token` shape, but owned by
  the loop thread: no atomics, no allocation, no completion/cancellation races; other threads
  post the request). It propagates through scopes, `with_timeout`, `when_all`, `when_any`.
  Every wait accepts cancellation, and `with_timeout(task, d)` bounds any operation; they report
  `Errc::cancelled` / `Errc::timed_out`. An extra `StopToken` given to `with_timeout` /
  `with_deadline` cuts one operation short without cancelling its task (a server's wait for the
  next request when it stops).
- Primitives: loop-local `async::Event`, `Semaphore`, `Mutex` (FIFO, allocation-free waits);
  bounded `Channel<T>` (cross-thread capable); `when_all`, `when_any`; `Readiness` (socket waits
  for tasks, the base of stage 5 sockets).
- **ThreadPool**: the fork-join design from `ii` (dynamic chunking, caller participates,
  spin-then-sleep) for CPU work, plus a FIFO queue for blocking tasks on the same workers.
  Pool size and naming are configurable; idle workers sleep (0% CPU).
- No blocking calls on a loop thread — DNS, file I/O and SQLite go through `offload`.

### 6.6 Networking

From librats: `ReceiveBuffer` (prepare/commit/consume, O(1) consume, uninitialized storage,
watermark-based shrink) and `SendBuffer` (librats' `ChainedSendBuffer`: chunk chain, small-append
packing, large strings taken over, `gather()` for vectored writes; `TcpSocket::write_all` drains
it). They are the I/O currency of `net`, `tls`, `http`, `ws`.

`degitx::net` (ADR 0008, `docs/components/net.md`): sockets belong to one event loop and offer
cancellable task operations (`read_some`, `write_all`, `accept`, ...) built on `Readiness`, plus
`try_` operations that never wait. The OS behaves the same everywhere: non-blocking,
close-on-exec, no `SIGPIPE`, explicit `IPV6_V6ONLY`, exclusive listeners on Windows. Names are
resolved by the OS resolver on the `ThreadPool` (cancellation abandons the lookup); connecting
to a name uses Happy Eyeballs (RFC 8305). Protocol layers are written against the `Stream`
concept, which TCP and TLS share; `net::AnyStream` erases it (one allocation per connection, one
virtual call per operation) for code that keeps connections of either kind (ADR 0014).

`degitx::tls` (ADR 0010, `docs/components/tls.md`; optional, OpenSSL 3 linked from vcpkg):
`tls::Stream<Next>` runs TLS over any `Stream` through memory BIOs, so OpenSSL never touches a
socket; ciphertext leaves under an `async::Mutex` in production order, which lets one task read
while another writes. Clients verify against the operating system's roots (`TrustStore`), by
DNS name with SNI or by IP address without it.

`degitx::compress` (ADR 0012; optional, zlib): raw, zlib and gzip deflate, streaming and
one-shot, with a hard limit on decompressed output; no zlib types in its header.

`degitx::http` (ADR 0013): HTTP/1.1 messages and incremental `RequestParser` /
`ResponseParser` that report head, body pieces (views into the input) and completion for any
split of the input. Framing is strict RFC 9112, so the parser cannot be made to disagree with
another about where a message ends; the head is copied once, into the message's `Headers`.
`Headers` and `append_head()` refuse anything that could inject a line.

`http::Server` (ADR 0014) serves any `AnyStream` (TCP, or TLS through a `StreamFactory`): one task
per connection, requests on it in order. The handler gets an `Exchange` with the parsed head,
reads the body as it arrives and answers with `respond`, a streamed body, or `upgrade` (101 or
CONNECT: the handler takes the stream and the bytes after the request, the hook for `ws`). The
server owns framing (`Content-Length`, chunked or close-delimited; HEAD, 204, 304), `Connection`
and `Date`, answers malformed requests with the parser's status, drops small unread bodies to
keep connections, bounds every wait (idle, head, I/O timeouts), lingers before closing, and
drains on stop.

`http::Client` (ADR 0015) pools connections per origin (scheme, host, port) under a
per-origin limit: a request takes a permit, then the most recently used idle connection or a
new one (Happy Eyeballs, TLS through `tls` when built). A connection returns to the pool when
its response body ends; idle ones expire (`idle_timeout`, or the server's `Keep-Alive`) and
are closed lazily, so an idle client runs nothing. Idempotent requests that hit a connection
the server closed meanwhile are sent once more on a new one. `open()` returns the head and a
`ResponseStream` that reads the body as it arrives, `fetch()` the whole body. The client
writes `Host`, `Content-Length`, `User-Agent` and `Accept-Encoding`, follows redirects with
browser method rules (dropping credentials across origins), inflates gzip / deflate it asked
for under the body limit, and bounds connecting and each I/O wait. `ResponseStream::upgrade()`
hands over 101 connections, the hook for the WebSocket client. `http` links `tls` (public:
`ClientOptions` holds a `tls::Context`) and `compress` (private) when they are built.

`degitx::ws` (ADR 0016; stage 7a): frames are written by free functions (`append_frame`,
`append_close`, word-at-a-time `apply_mask`); server frames are unmasked, so one encoding serves
every recipient of a broadcast. `ws::Parser` reads one direction incrementally, like the HTTP
parsers: it unmasks payloads in place and reports data pieces as views into the input, keeps
control frames (at most 125 bytes) until whole, checks every rule of RFC 6455 §5, bounds
messages from their frame headers, and validates text as it arrives (`Utf8Validator` in core),
naming the close code for each failure (1002, 1007, 1009). The opening handshake is checking and
building `http` fields (`check_request`, `accept_response`, `add_request_fields`,
`check_response`); the HTTP exchange is `http::Server` / `http::Client`'s upgrade.

`ws::Connection` (ADR 0017; stage 7b) runs over the upgraded stream. `receive()` is the one
reader: it returns whole messages (a view into the receive buffer when the message arrived in
one piece), answers pings, runs the keep-alive (a ping after `ping_interval` of silence, failure
after `ping_timeout`) and completes the closing handshake. Sends from any number of tasks write
whole frames under a fair async mutex and complete when written, so a slow peer is
backpressure on the sender (bounded by `write_timeout`); a pong due during a send is written
right after it instead of making the reader wait. `PreparedMessage` encodes a server frame once
for a broadcast. A failure is recorded once and cancels the other operations through the
connection's stop source. `ws::accept` (over `http::Exchange`: 400 / 426, subprotocol choice)
and `ws::connect` (ws / wss URLs through `http::Client`) open connections.

### 6.7 Logging and metrics

- `DEGITX_LOG_INFO(category, "fmt {}", args...)`: compile-time minimum level, per-category
  runtime level (constinit atomic), arguments formatted only if enabled. The disabled path is
  a load and a branch. Levels come from one hierarchical specification
  (`set_levels("info,net=debug")`) that also applies to categories registered later.
- One process-wide logger (ADR 0004). Sinks are shared with it, added/removed safely while
  logging, and called one at a time (no locking inside sinks; records logged from a sink are
  dropped and counted). Formatting happens once per record; the layout escapes control
  characters and invalid UTF-8, so a record is one line (or indented ones on request). Async
  delivery (bounded queue, worker thread, drop counter, flush with timeout) lives while an
  `AsyncLogging` object does — no start/stop races, per-thread order kept across mode changes.
- Platform sinks: console with colors, rotating file, Android logcat, Apple `os_log`,
  Windows `OutputDebugString`, systemd journal via stderr. Details: `docs/components/log.md`.
- Metrics (ADR 0005): lock-free counters (`uint64`), gauges (`double`) and fixed-bucket
  histograms; families with label names in a `Registry` (an instance, or the process-wide
  `default_registry()`), whose series are created on first use and never removed, so
  references stay valid and hot paths keep them. Malformed names and conflicting definitions
  are `DEGITX_CHECK`. Prometheus text (dxdemon `/metrics`) and a JSON snapshot, both escaping
  untrusted label values. Details: `docs/components/metrics.md`.

### 6.8 Platform code

- OS-specific code lives only in `src/degitx/<component>/platform/` as `*_windows.cpp`,
  `*_posix.cpp`, `*_linux.cpp`, `*_apple.cpp`, `*_android.cpp`, selected by CMake per target OS.
- Public headers represent native handles as integers (`NativeHandle`, `SocketHandle`
  = `std::uintptr_t`-sized) and never include OS headers.
- `<degitx/core/platform.hpp>` provides `DEGITX_OS_{WINDOWS,LINUX,ANDROID,MACOS,IOS,APPLE,POSIX}`,
  `DEGITX_ARCH_{X64,X86_32,ARM64,ARM32}` with `DEGITX_ARCH_{X86_FAMILY,ARM_FAMILY,64BIT}`, and
  `DEGITX_COMPILER_{MSVC,CLANG,GCC}` for the rare places that need them.
- 32-bit targets (ADR 0018): `std::size_t` is 32-bit there, so sizes that come from outside the
  process (files, protocol lengths) stay `std::uint64_t` and are range-checked before they become
  a `std::size_t`; tests assert sizes relative to `sizeof(void*)`, not fixed numbers.

---

## 7. Build and quality

- **CMake ≥ 3.25, Ninja, presets.** Flags (warnings-as-errors, `/utf-8`, sanitizers) are applied
  per target, never via global `CMAKE_CXX_FLAGS`, so libdegitx never alters a consumer's flags.
  As a subproject, tests/bench/fuzz are off by default.
- **Dependencies** via vcpkg manifest mode for libdegitx's own builds/CI. As a subproject,
  packages come from the consumer (`find_package`). The vcpkg baseline is shared with consumers.
- **Tests:** GTest + GMock, one executable per component, registered with `gtest_discover_tests`.
  `tests/support` provides temp directories, a test clock, loopback helpers and fake servers
  (HTTP, IMAP, WS) that consumers' integration tests can reuse.
- **Benchmarks:** Google Benchmark, one executable per component, release presets only.
  Optional vcpkg feature `bench-baselines` adds reference libraries (e.g. RapidJSON, nlohmann)
  for head-to-head comparisons. Results before/after are quoted in change descriptions.
- **Fuzzing:** libFuzzer targets for every parser of untrusted input, built in the
  `linux-clang-fuzz` preset; CI runs each target for a short time. The corpus (including
  crash reproducers) is replayed as a regular test on every platform.
- **Sanitizers:** ASan+UBSan and TSan presets (Linux/macOS clang), ASan on MSVC.
- **Static analysis / formatting:** clang-tidy profile and `.clang-format`, checked in CI.
  Every public header is also compiled alone in a generated translation unit
  (`degitx_<component>_header_check`), which proves it is self-contained and puts header-only
  code under the warnings and clang-tidy.

## 8. Consumption and versioning

- Primary: git submodule + `add_subdirectory(external/libdegitx)`, link `degitx::<component>` or
  `degitx::common`. Consumers pin a commit; updating is a separate "bump libdegitx" change.
- Installed: `find_package(degitx 0.1 REQUIRED COMPONENTS ...)` imports the same target names
  (ADR 0019). Needed by consumers that install headers including `<degitx/...>` (librats).
  Versions match on major.minor while 0.x.
- One libdegitx per binary: a library that embeds libdegitx adds it only
  `if(NOT TARGET degitx::core)`, so the top-level project decides which copy is used.
- A vcpkg port is added when a consumer needs one.
- Versions are `0.x` until the API settles: no ABI guarantees, breaking changes allowed but
  listed in `CHANGELOG.md` with migration notes.

## 9. Licensing

- MIT. Code ported from elsewhere keeps its license notice in the file header and in
  `THIRD_PARTY_NOTICES.md` (e.g. noise-c-derived hashes: MIT; curve25519-donna: BSD-3).
- Only permissive licenses (MIT, BSD, Apache-2.0, ISC, zlib, public domain). No GPL/LGPL code.
