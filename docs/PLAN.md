# libdegitx — development plan

Architecture and decisions: `docs/ARCHITECTURE.md`. This document orders the work.

Status: **stages 0–4 done** (all CI jobs green). **Stage 1** — `compiler.hpp`,
`assert`, `scope_exit`, `Error`/`Result`/`Status` + `DEGITX_TRY*`, `endian`/`byte_io`, `hash`
(ADR 0002), `crc32`/`crc32c`, containers (`SmallVector`, since stage 15 `Array`, `FunctionRef`, `InplaceFunction`,
`RingBuffer`, `MpmcQueue`, `SpscQueue`, `cpu_relax`), memory (`AlignedBuffer`, `MonotonicArena`,
`ArenaScope`), strings (`ascii`, `strings`, `utf8`, `parse`, `encoding`; fuzz targets `utf8`,
`encoding`, `parse` replace the placeholder), time (`UtcTime`, RFC 3339, HTTP dates, tolerant
RSS/mail dates; fuzz target `time`), `Stopwatch`, PRNG (`Xoshiro256PlusPlus`, `SplitMix64` and
portable distributions; ADR 0003).
**Stage 2** — `degitx::json` streaming parser (`parse_sax`, JSONC, limits),
DOM (`Value`/`Object`, pmr-aware, `get<T>`, `value(key, fallback)`, chainable `get`), `parse`,
`Writer`/`write`,
`std::format` support, JSON Pointer, Merge Patch, struct binding (`DEGITX_JSON_FIELDS`,
`DEGITX_JSON_ENUM`, `Codec<T>`, `parse<T>`, error paths, field policies), fuzz target `json`,
benchmarks (`docs/components/json.md`).
**Stage 3** — `degitx::sys` (`last_os_error`, `File`, `read_file`,
`write_file`, `write_file_atomic`, `rename_file`, `remove_file`, `create_directories`,
`MappedFile`, `DynamicLibrary`, `app_dir`/`temp_dir`, `get_env`, `secure_random`, `cpu_info`,
`process_id`, `executable_path`, thread name/id/affinity, `current_cpu`;
`docs/components/sys.md`), UTF-8 ⇄ UTF-16 in core (`utf16.hpp`); `degitx::log` (categories
with hierarchical level specification, escaped one-line records, serialized sinks, scoped
asynchronous delivery, console/file/logcat/os_log/debug-output sinks, assertion handler; fuzz
target `log`; ADR 0004, `docs/components/log.md`); `degitx::metrics` (`Counter`, `Gauge`,
`Histogram` with bucket helpers, `Registry` with label families and `default_registry`,
Prometheus text and JSON snapshot; fuzz target `metrics`; ADR 0005,
`docs/components/metrics.md`).
**Stage 4** (split into 4a and 4b). 4a: `degitx::async`
`EventLoop` (epoll / kqueue / AFD on IOCP / poll backends, level-triggered, registration
tokens, coalesced `post`, `defer`, `Watch`), timers (indexed 4-ary heap, `Timer` handles,
`ManualClock`), `ThreadPool` (`parallel_for` + FIFO `submit`); ADR 0006. 4b: coroutines —
`Task<T>`, `sync_wait`, `resume_on`, loop-thread `StopSource`/`StopToken`, `TaskScope`,
`sleep_for`/`sleep_until`, `with_timeout`/`with_deadline`, `when_all`/`when_any`, `Event`,
`Semaphore`, `Mutex`, cross-thread `Channel<T>`, `offload`, `Readiness`; ADR 0007,
`docs/components/async.md`.
**Stage 5a done** (stage 5 is split into 5a `net`, 5b `crypto`, 5c `tls`) —
`degitx::net`: `IpAddress` (strict RFC 4291 parser, RFC 5952 text), `Address`, `split_host_port`,
`TcpSocket` / `TcpListener` / `UdpSocket` on the event loop (task and `try_` operations, vectored
writes, options, dual stack), `resolve` (OS resolver on the pool, abandoned on cancellation),
Happy Eyeballs `connect`, `Stream` concept, `ReceiveBuffer`, `SendBuffer`, `TokenBucket`,
`network_interfaces`; fuzz target `address`; ADR 0008, `docs/components/net.md`.
**Stage 5b done** — `degitx::crypto`: `Sha1`, `Sha256`, `Sha512` (portable,
written from FIPS 180-4), `Hmac<Hash>` over the `HashFunction` concept, `hkdf_extract` /
`hkdf_expand` / `hkdf` (RFC 5869), `secure_zero`, `constant_time_equal`; fuzz target `hash`;
ADR 0009, `docs/components/crypto.md`. Hardware SHA-1/SHA-256 (SHA-NI on x86/x64, ARMv8 on
arm64), selected at run time, added 2026-12-16 for librats; X25519, ChaCha20 (AVX2 / SSE2 /
NEON), Poly1305, ChaCha20-Poly1305 and BLAKE2s/b added 2026-12-17 (13g, ADR 0021).
**Stage 5c done** — `degitx::tls` (OpenSSL 3 from vcpkg, on in our presets
and CI): `Context` (client/server, TLS 1.2+/1.3, ALPN), `TrustStore` (system roots on Windows,
macOS, Android, Linux; PEM/DER), `Stream<Next>` over any `net::Stream` through memory BIOs
(SNI, hostname/IP verification, full duplex, truncation reporting); Android builds use the
overlay triplet `arm64-android-api24`; ADR 0010, `docs/components/tls.md`.
**Stage 6a done** — `degitx::url`: `Url` (strict RFC 3986 parsing of
absolute URLs and references, host kinds incl. IPv6/IPvFuture literals, `resolve` per §5.2,
`normalized` per §6.2.2–6.2.3), `default_port`, percent-encoding with named `EncodeSet`s, form
encoding, `sanitize` for URLs from the wild, lazy `query_params` and `append_query_param`; fuzz
target `url`; ADR 0011.
**Stage 6b done** — `degitx::compress` (zlib, on in our presets and CI):
raw / zlib / gzip and format detection, streaming `Inflater` / `Deflater` (sync flush, window
bits), one-shot `compress` / `decompress`, hard output limit, concatenated gzip members; fuzz
target `inflate`; ADR 0012.
**Stage 6c-1 done** — `degitx::http` messages: `Headers` (ordered, names
ignoring case, `has_token`, injection-proof `add`/`set`), `Request` / `Response`,
`append_head`, chunked writers, `reason_phrase`; incremental `RequestParser` / `ResponseParser`
(strict RFC 9112 framing, chunked with extensions and trailers, obs-fold, HEAD/1xx/204/304,
101 and CONNECT upgrades, keep-alive, `ParserLimits`, `finish` on close); fuzz targets
`http_request`, `http_response`, `http_chunked`; ADR 0013.
**Stage 6c-2a done** — `http::Server` over `net::AnyStream` (new: type-erased
`Stream`): `Exchange` with streamed request bodies, 100-continue, `respond` / streamed responses
/ `upgrade` (101, CONNECT); server-owned framing, keep-alive, unread-body discard, idle / head /
I/O timeouts, error statuses from `RequestParser::error_status()`, lingering close, drain on
stop, connection limit, TLS via `StreamFactory`; `with_timeout` / `with_deadline` with an extra
stop token; ADR 0014.
**Stage 6c-2b code complete** (pending CI) — `http::Client`: connection pool per origin
(`max_connections_per_origin`, idle expiry with the server's `Keep-Alive: timeout`,
`close_idle`), one retry of idempotent requests on stale connections, `open()` with a
`ResponseStream` read as it arrives, `fetch()` / `get()`, redirects (method rules, credentials
dropped across origins, limit), gzip / deflate decompression under the body limit,
connect / I/O timeouts, https through `tls` (system roots loaded on the pool, or
`ClientOptions::tls`), upgrades (`ResponseStream::upgrade`, `Upgraded` now in `upgraded.hpp`),
`Validators` for conditional requests; ADR 0015. CI for 5a–6c-2a is green (2026-12-14).
**Stage 7a code complete** (pending CI; stage 7 is split into 7a frames and handshake, 7b the
connection) — `degitx::ws`: `Opcode`, close codes, `write_header` / `append_frame` /
`append_close`, word-at-a-time `apply_mask`; incremental `Parser` (roles, unmasking in place,
all RFC 6455 §5 rules with their close codes 1002 / 1007 / 1009, message size limit from the
headers, control frames between fragments, UTF-8 checked as it arrives); handshake helpers
(`accept_key`, `make_key`, `check_request`, `accept_response`, `add_request_fields`,
`check_response`, subprotocols); new in core: `Utf8Validator`; fuzz target `ws_frame` (and the
`utf8` target extended); ADR 0016.
**Stage 7b code complete** (pending CI) — `ws::Connection` over an upgraded stream: whole
messages from `receive()` (no copy for one-piece messages; cancellation keeps partial ones),
pings answered, keep-alive (`ping_interval` / `ping_timeout`), closing handshake from either
side with `close_timeout`, sends serialized whole under a fair mutex and completed when
written (backpressure, `write_timeout`), pongs deferred past a send in progress, client masking
in 16 KiB pieces with batched random keys, `PreparedMessage` for broadcast, failures final and
cancelling the other operations; `ws::accept` (400 / 426, subprotocols) and `ws::connect`
(ws / wss through `http::Client`); ADR 0017. Next: stage 8 (XML and text).
**Stage 14 code complete** (pending CI) — shared containers and estimators from dx and librats,
in core: `HashMap` / `HashSet` (open addressing, control-byte groups, heterogeneous lookup),
`SlotMap` (generational keys), `BitSet` (wire form for BitTorrent bitfields; fuzz target
`bit_set`), `IntervalSet`, `TypeId` / `type_name` without RTTI, `LruCache`, `ExpiringMap`,
`Ewma`, `WindowedMax` / `WindowedMin`, `RateMeter`; benchmarks against `std` in
`bench/core/hash_map_bench.cpp` and `collections_bench.cpp`; ADR 0022.
**Stage 15 started** — the base layer of the engine dx: `Array` with an allocator in place of
`SmallVector`, `PmrAllocator` (ADR 0025); `HashMap` / `HashSet` with an allocator and a rebuild
in place (ADR 0026); errors from literals without the heap, queues with an allocator, `FixedBitSet`
(ADR 0027); `String`, `VirtualArena`, `BlockPool`, `OffsetAllocator`, `fnv1a_64` (ADR 0028);
`SlotMap` as a pool of a fixed size (ADR 0029); `FixedString` (ADR 0030).
Living document — update stage status as work lands.

Stage numbers are referenced by `dxdemon/docs/PLAN.md` ("needs from common"); keep them
stable. If a stage is split, use suffixes (`4a`, `4b`) rather than renumbering.

---

## 1. Ground rules for every stage

A stage (and every change inside it) is done when:
1. It builds without warnings (warnings are errors) in all CI presets: Windows (MSVC,
   clang-cl), Linux (GCC, Clang), macOS (Apple Clang), Android (build). Platforms not verified
   locally are named explicitly in the change description.
2. Unit tests cover the new behaviour **including error paths and limits**; known defects of
   the reference implementations (appendix A) have regression tests.
3. Hot paths have Google Benchmark benchmarks; numbers before/after (or vs. a baseline
   library) are quoted in the change description.
4. Every parser of untrusted input has a libFuzzer target and a seed corpus.
5. ASan/UBSan and TSan runs are clean (TSan mandatory for anything with threads).
6. Public API is documented in the header (what, ownership, thread-safety, errors); bigger
   components get `docs/components/<name>.md`. Architecture changes update ARCHITECTURE.md
   and add an ADR.

Reference code from `dx`, `ii`, `crest`, `librats` is **input, not source**: designs and
algorithms are reused, code is rewritten to libdegitx's style, API and error model.

---

## 2. Stages

| # | Stage | Components | Main consumer need | Depends on |
|---|---|---|---|---|
| 0 | Skeleton | build, CI, tooling | everything | — |
| 1 | Core | `core` | all | 0 |
| 2 | JSON | `json` (+ fuzz infrastructure) | dxdemon config, API, storage | 1 |
| 3 | System, logging, metrics | `sys`, `log`, `metrics` | dxdemon app, all services | 1 |
| 4 | Async runtime | `async` | dxdemon pipeline, librats | 3 |
| 5 | Networking, crypto, TLS | `net`, `crypto`, `tls` | everything networked | 4 |
| 6 | URL, compression, HTTP | `url`, `compress`, `http` | dxdemon sources, REST | 5 |
| 7 | WebSocket | `ws` | dxdemon API + client SDK | 6 |
| 8 | XML and text | `xml`, `text` | dxdemon RSS/Atom, normalize | 1 |
| 9 | Scheduling and bus | `cron`, `bus` | dxdemon scheduler, push | 4 |
| 10 | SQLite | `sqlite` | dxdemon storage | 4 |
| 11 | Service host | `service` | dxdemon daemon | 3, 4 |
| 12 | Mail | `mail` | dxdemon IMAP source | 5, 8 |
| 13 | librats migration | install, iOS, `async`/`net` for callbacks, UDP, interface monitor, `crypto` AEAD/X25519/BLAKE2, `bencode` | librats | 4, 5 |
| 14 | Shared containers and estimators | `core`: `HashMap`/`HashSet`, `SlotMap`, `BitSet`, `IntervalSet`, `TypeId`, `LruCache`, `ExpiringMap`, `Ewma`, windowed filters, `RateMeter` | librats, dx, `bus` (stage 9) | 1 |
| 15 | Base layer of dx | `core`: `Array`, allocators in containers, `Error` from literals, strings, arenas; `sys`: crash handler, directory watch | dx | 1, 14 |

Stages 2, 3 and 8 depend only on core and can proceed in parallel with each other;
stages 9–11 can proceed in parallel after 4.

Mapping to dxdemon (from its plan): storage ← 1–4, 9, 10; pipeline ← 4, 9;
RSS ← 5, 6, 8; API ← 6, 7, 9; app/MVP ← 3, 11; client SDK ← 7; sources ← 12; LLM ← 6.

---

### Stage 0 — Skeleton

- Root `CMakeLists.txt`; `cmake/` helpers: `degitx_add_component(name SOURCES ... DEPS ...
  PLATFORM_SOURCES windows=... linux=... apple=... android=...)`, `degitx_add_test`,
  `degitx_add_bench`, `degitx_add_fuzz`; options; target-scoped warnings and sanitizers;
  generated `<degitx/config.hpp>`; configure-time checks (pointer size, little-endian, compiler
  minimums).
- `CMakePresets.json` with configure/build/test/workflow presets:
  - `windows-msvc-{debug,release,asan}`, `windows-clangcl-{debug,release}`
  - `linux-gcc-{debug,release}`, `linux-clang-{debug,release,asan,tsan,fuzz}`
  - `macos-clang-{debug,release,asan,tsan}`
  - `android-arm64-{debug,release}` (NDK toolchain, vcpkg overlay triplet `arm64-android-api24`)
  - `ios-arm64-release` (added in the platform track, see §3)
  - `windows-mingw-debug` — optional, local only, not in CI (quick GCC/Clang warning check)
- `vcpkg.json`: `gtest`, `benchmark`; features `tls` (openssl), `zlib`, `sqlite` (sqlite3[fts5]),
  `bench-baselines`. `builtin-baseline` equal to CI's `VCPKG_COMMIT` and to dxdemon's.
- `.clang-format`, `.clang-tidy`, `.editorconfig`, `.gitattributes` (LF), `.gitignore`
  (`build/`, `reference/`, IDE files).
- CI (`.github/workflows/ci.yml`): Windows, Linux, macOS matrix as in the presets; Android build;
  clang-format check; fuzz smoke job (placeholder target until stage 1 strings).
- `tools/dev-env.ps1` (enter VS Build Tools environment), `tools/android-test.ps1`
  (adb push + run test binaries on a device/emulator, collect results).
- `core` with `platform.hpp` and `version.hpp`; one test, one benchmark, one fuzz target to prove
  the plumbing; `README.md`, `LICENSE` (MIT, Copyright (c) Alexey Kasyanchuk), `CHANGELOG.md`, `THIRD_PARTY_NOTICES.md`.

**Done when:** every CI job is green; the Android test binary runs on a phone via
`tools/android-test.ps1`; a scratch consumer project builds with
`add_subdirectory(libdegitx)` + `target_link_libraries(x degitx::core)` without inheriting flags.

### Stage 1 — Core (`degitx`)

- `platform.hpp`, `compiler.hpp` (force-inline, no-unique-address incl. MSVC spelling,
  likely/unlikely helpers, debug break), `assert.hpp`, `scope_exit.hpp`.
- `Error`, `Errc`, `Result<T>`, `Status`, `DEGITX_TRY*` macros (ARCHITECTURE §6.1).
- `endian.hpp` / `byte_io.hpp`: byteswap, unaligned read/write LE/BE, bounds-checked
  `ByteReader`/`ByteWriter`, append helpers (bit tricks come from `<bit>`).
- Hashing: fast 64-bit non-crypto hash (algorithm chosen by benchmark, ADR), `hash_combine`,
  hasher for heterogeneous lookup in `std::unordered_*`; `crc32` (zlib polynomial) and
  `crc32c` with hardware paths (SSE4.2 / ARMv8 CRC) and slicing-by-8 fallback, constexpr tables.
- Containers: `SmallVector<T, N>` (exception-safe growth via `move_if_noexcept`, overflow
  checks, full insert/erase), `InplaceFunction<Sig, Cap>`, `FunctionRef<Sig>`,
  `RingBuffer<T>` (proper lifetime, iterators), bounded MPMC queue (Vyukov, non-trivial `T`)
  and SPSC queue, cache-line constants, `cpu_relax()`.
- Memory: aligned allocation, `MonotonicArena` / scoped rewind as `std::pmr::memory_resource`.
- Strings: ASCII case-insensitive compare/hash, trim/split without allocation, UTF-8
  validate/decode/encode, `parse_int<T>` / `parse_double` on `from_chars` (whole-input match,
  no locale), hex and base64/base64url encode/decode.
- Time: `UtcTime` (system_clock, µs), format/parse RFC 3339, RFC 1123/822 (HTTP, RSS, mail),
  tolerant RSS date parsing as a separate explicit function.
- Non-crypto PRNG: xoshiro256++ and portable distributions (ADR 0003).

Benchmarks: hash vs. `std::hash` and FNV, crc32/crc32c, base64, UTF-8 validation,
`SmallVector` vs `std::vector`, queue throughput (1P1C, NPNC).
Fuzz: UTF-8, base64, time parsing.

### Stage 2 — JSON (`degitx::json`)

- SAX parser over `std::string_view` (push handler concept) — the single parsing core.
- DOM `json::Value` built from SAX: null/bool/int64/uint64/double/string/array/object,
  object keeps insertion order with a hashed index above a size threshold; heterogeneous
  lookup by `string_view`; nlohmann-like ergonomics without exceptions (literals, building on
  write — only null changes kind implicitly —, total reads, `value(key, default)`, structured
  bindings); allocator-aware (`std::pmr`) for arena-built documents.
- Options: `max_depth`, comments and trailing commas (JSONC), duplicate-key policy
  (error / first / last), maximum input size.
- Writer: streaming, compact and pretty, `to_chars` for numbers (shortest round-trip),
  correct escaping, optional UTF-8 validation, writes into `std::string` or a sink.
- Struct binding: `DEGITX_JSON_FIELDS(Type, field...)` generating to/from JSON with
  error paths (`items[3].title: expected string`), optional fields via `std::optional`,
  enums via explicit name tables, unknown-field policy.
- Fuzz infrastructure: corpus layout, CI fuzz job, corpus replay test on all platforms.

Reference: librats `util/json` (benchmarked vs nlohmann/RapidJSON — the bar to beat),
ii `json` (strict grammar, `from_chars`, depth limit), crest (ergonomics only).
Benchmarks: parse/serialize throughput (MB/s) on realistic documents (API payloads, configs,
large arrays) vs RapidJSON/nlohmann (`bench-baselines`); DOM lookup.
Fuzz: parse; parse→write→parse round-trip equality.

### Stage 3 — System, logging, metrics

- `sys`: `last_os_error()` → `Error`; `read_file`, `write_file`, `write_file_atomic`
  (temp + fsync + rename / `MoveFileExW`); `MappedFile` (read-only, share-delete on Windows);
  `DynamicLibrary` (load by name via the search path, no pre-checks); environment; standard
  directories (config/data/cache/temp/logs, incl. Android/iOS sandbox); `cpu_info()`
  (features, topology, caches, hybrid cores — from ii); thread name/affinity; CSPRNG
  (`BCryptGenRandom` / `getrandom` / `arc4random_buf`); process id, executable path;
  UTF-8 ⇄ UTF-16 for Windows (errors on invalid input; in core, `utf16.hpp`).
- `log`: as ARCHITECTURE §6.7; rotating file sink; platform sinks.
- `metrics`: counter/gauge/histogram (fixed buckets), registry with labels, Prometheus text,
  JSON snapshot.

Reference: ii platform layer (cpu features, mapped file, dynlib), dx log (category filtering,
async design — fix its races), librats `util/os`.
Benchmarks: disabled log statement (target ≈ 1 ns), enabled to null sink, async throughput
with N producers; metric increments under contention.

### Stage 4 — Async runtime (`degitx::async`)

Split in two: **4a** = pollers, `EventLoop`, timers, `ThreadPool` (the callback API librats can
migrate to); **4b** = coroutines and the primitives built on them.

- (4a) Pollers: epoll (Linux/Android), kqueue (macOS/iOS), AFD_POLL + IOCP (Windows), `poll`
  fallback for tests; uniform level-triggered semantics; token-based events (slot + generation).
- (4a) `EventLoop`: `run`, `run_once`, `stop`, `post` (coalesced wake-up), `defer`, timers
  (indexed d-ary heap, real cancel, injectable clock), `watch(handle, interest, cb)` RAII handles.
- (4b) Coroutines: `Task<T>`, `spawn` into `TaskScope`, cancellation (loop-thread
  `StopSource` / `StopToken`, ADR 0007), `with_timeout`, `sleep_for/until`, `when_all`,
  `when_any`, `Event`, `Semaphore`, `Mutex`, bounded `Channel<T>` (cross-thread),
  `offload(pool, fn)`, switching between loops (`resume_on`), `Readiness` (socket waits for
  stage 5).
- (4a) `ThreadPool`: fork-join `parallel_for` (from ii) + blocking FIFO queue; exception-free
  contract; graceful shutdown.

Reference: librats `core/io_poller` (AFD backend!), `bittorrent/reactor` (loop shape),
`transport/reactor` (atomic loop thread id, dirty-flush batching), `timer_queue`, `mpsc_queue`;
ii `thread_pool`; dx `concurrent_queue`.
Benchmarks (librats `bench_poller` methodology): cross-thread post latency/throughput, timer
insert/cancel/fire, coroutine create+resume cost, events/s vs number of registered sockets,
readiness reports per message (expect 1.0), `parallel_for` overhead.
Android: first stage whose tests must also pass on a device (`tools/android-test.ps1`).

### Stage 5 — Networking, crypto, TLS

Split in three: **5a** = `net` (code complete, ADR 0008), **5b** = `crypto` (code complete,
ADR 0009), **5c** = `tls` (code complete, ADR 0010).

- `net`: `IpAddress`, `Address` (parse/format incl. `[v6]:port`, v4-mapped handling,
  `<=>`, hash); RAII `TcpSocket`, `TcpListener`, `UdpSocket`; async `connect` (timeout,
  Happy Eyeballs RFC 8305), `read_some`, `write_all`, vectored writes, `accept`, `send_to`,
  `receive_from`; socket options; DNS via `offload(getaddrinfo)` (`GetAddrInfoExW` async on
  Windows as an optimization); `ReceiveBuffer`, `ChainedSendBuffer`, `TokenBucket`;
  `Stream` concept shared by TCP and TLS; local network interfaces.
- `crypto`: SHA-1, SHA-256, SHA-512, HMAC, HKDF, constant-time compare, secure zero; portable
  implementations written from FIPS 180-4 (ADR 0009), hardware SHA-1/SHA-256 (SHA-NI / ARMv8)
  via runtime dispatch.
- `tls` (optional, OpenSSL): client and server over `Stream`, TLS 1.2+, SNI, hostname
  verification, ALPN, system trust store per OS (Windows cert store, macOS Security,
  Android system CA directory, Linux default paths), custom CA bundles.

Reference: librats `core/socket`, `ip_address`, `address`, `receive_buffer`,
`chained_send_buffer`, `token_bucket`, `crypto/*`; dx `net/socket`, `net/tls` (verification
setup).
Benchmarks: loopback TCP throughput and small-message latency, SHA throughput (vs OpenSSL),
TLS handshake rate and bulk throughput.
Fuzz: IP address and `Address` parsing.

### Stage 6 — URL, compression, HTTP

Split in three: **6a** = `url` (done, ADR 0011), **6b** = `compress` (done, ADR 0012), **6c** =
`http`, itself in two steps: **6c-1** = messages, parser and writing (done, ADR 0013), **6c-2** =
client and server, again in two: **6c-2a** = message I/O over a connection and the server (done,
ADR 0014), **6c-2b** = the client (code complete, ADR 0015).

- `url`: RFC 3986 parsing, normalization, reference resolution (relative → absolute),
  percent-encoding, query parameters; IDNA deferred.
- `compress` (optional, zlib): inflate/deflate, gzip and raw deflate, streaming, hard output
  limits (decompression-bomb safe).
- `http`: incremental HTTP/1.1 parser for requests and responses (strict CR/LF and token
  validation, size limits, chunked with trailer checks); client: connection pool with
  keep-alive per origin, redirects (limit, method rules), per-phase timeouts, gzip/deflate,
  `ETag`/`Last-Modified` conditional request helpers, body limits, cancellation; server:
  keep-alive, limits, request handler interface, upgrade hook (for `ws`). HTTP/2 out of scope.

Reference: dx `net/http` (state machine and test strategy — fix blocking resolve, header
injection, fixed buffers), librats `util/http`, ii `compress` (bounds checks).
Benchmarks: parser MB/s and requests/s; client and server requests/s on loopback.
Fuzz: request parser, response parser, chunked decoder, URL parser.

### Stage 7 — WebSocket (`degitx::ws`)

Split in two: **7a** = frames, the frame parser and the opening handshake, without I/O (code
complete, ADR 0016); **7b** = `ws::Connection` over a stream: messages, backpressure, keep-alive,
closing, broadcast (code complete, ADR 0017). Deferred until a consumer needs them: streaming a
message in pieces, user pings.

- RFC 6455 client and server on top of `http` upgrade: framing, masking, fragmentation,
  control frames, ping/pong keep-alive, close handshake, size limits, UTF-8 validation of text,
  backpressure; sending one pre-serialized frame to many connections without re-encoding.
- permessage-deflate deferred (ADR when needed). Autobahn test suite in CI later.

Benchmarks: frame encode/decode, broadcast of one message to N clients.
Fuzz: frame parser.

### Stage 8 — XML and text

- `text`: charset decoding to UTF-8 (UTF-16LE/BE, Latin-1, Windows-1250..1252, Windows-1251,
  KOI8-R/U, ISO-8859-x as needed — table-driven), full HTML5 named entities, HTML → plain text
  (block structure → newlines, skip script/style, preserve links optionally), whitespace normalization.
- `xml`: pull parser (and SAX adapter) over UTF-8 with encoding detection (BOM, declaration)
  via `text`; predefined/numeric entities only — no DTD processing, no external entities
  (XXE- and billion-laughs-safe); CDATA, comments, PIs; namespace resolution; limits;
  small DOM for convenience (RSS/Atom-sized documents).

Benchmarks: XML MB/s; HTML→text MB/s.
Fuzz: XML parser, HTML→text, charset decoders.

### Stage 9 — Scheduling and bus

- `cron`: cron expressions (5/6 fields, `@hourly`-style aliases), fixed intervals with jitter,
  next-fire computation in UTC or local time, overlap policy (skip / queue / allow), jobs are
  `Task`s on an event loop, deterministic tests via injected clock.
- `bus`: typed topics, publishing `std::shared_ptr<const T>`, async subscribers with bounded
  per-subscriber queues, overflow policies (drop-oldest, coalesce, overflow signal → consumer
  resync), thread-safe publish, RAII subscriptions.

Benchmarks: publish → N subscribers latency/throughput.

### Stage 10 — SQLite (`degitx::sqlite`, optional)

- RAII `Connection`, `Statement`, typed `bind`/`get` via concepts (incl. `std::optional`,
  `string_view`, blobs as `span<const std::byte>`), row iteration, transactions (RAII,
  nested via savepoints), versioned migrations runner, pragma presets (WAL, NORMAL sync),
  busy timeout, statement cache, errors mapped to `Error` (domain `sqlite`).
- Async facade: dedicated writer thread with batching hook + reader connection pool on
  `ThreadPool`, `Task`-returning API.

Benchmarks: batched insert rows/s, point query latency, statement cache hit cost.

### Stage 11 — Service host (`degitx::service`)

- Console mode with Ctrl+C / SIGINT / SIGTERM → cancellation of the root `TaskScope`,
  graceful shutdown with a global timeout, then forced exit.
- Windows Service (SCM control handler, status reporting, install/uninstall helpers).
- systemd (`Type=notify` via the `sd_notify` socket protocol, implemented without libsystemd;
  watchdog), launchd (plist helper).
- Single-instance lock; Android/iOS: unsupported (compile-time `Errc::unsupported`).

### Stage 12 — Mail (`degitx::mail`)

- MIME: header parsing, RFC 2047 encoded words, RFC 2231 parameters, multipart trees,
  base64/quoted-printable, charsets via `text`, safe limits.
- IMAP client (RFC 3501 / 9051 subset): implicit TLS and STARTTLS, LOGIN and
  AUTHENTICATE XOAUTH2, SELECT/EXAMINE, UID SEARCH/FETCH, IDLE, literal handling, robust
  response parser.

Fuzz: MIME parser, IMAP response parser. Tests against a fake IMAP server in `tests/support`.

### Stage 13 — librats migration

Scoped 2026-12-15. librats moves onto libdegitx entirely (C++20, libdegitx as a public dependency;
32-bit Android ABIs stay, through ADR 0018); its own plan is `COMMON_MIGRATION.md` in the librats repository. This stage is what
libdegitx adds for it. Split into steps that can land independently:

- **13a install/export** — **done** (ADR 0019): `install()` + `export()`, a `degitx-config.cmake` for
  `find_package(degitx)` with components, versioned; resolves open question 8. librats installs
  headers that include `<degitx/...>`, so its consumers need libdegitx installed. Consumers that
  embed both (dxdemon + librats) must share one libdegitx: `if(NOT TARGET degitx::core)`, in the
  README. Public headers are file sets (`PRIVATE_HEADERS` for the exceptions); the
  `install.stage` / `install.consumer` tests build a consumer against the installed package.
- **13b iOS** — **done** (P2): presets `ios-arm64-{debug,release}` (device) and
  `ios-sim-arm64-debug` (Simulator, tests via `tools/ios-sim-test.sh`, no `tls`), overlay
  triplets for iOS 16.3, CI builds both and runs the tests in a Simulator. Open: system roots on
  iOS (SecTrust verification), OpenSSL in the Simulator (needs a newer openssl port); librats ships an xcframework and a
  React Native module.
- **13c async for a reactor** (done 2026-12-19, ADR 0023) — `LoopThread`: a loop on a named
  thread, whose `stop()` runs what was posted before it. No group type: several loops are a vector
  of these. No end-of-iteration hook: one `defer` per iteration costs about 10 ns.
  `EventLoopOptions::on_slow_callback` reports a callback that blocks its loop. librats'
  transport suites against their baseline run when its reactor moves (its step 2.4).
- **13d net from callbacks** (done 2026-12-19, ADR 0023) — `watch` / `set_interest` / `unwatch` on
  `TcpSocket`, `TcpListener` and `UdpSocket` (tasks and callbacks take turns on one
  registration), `TcpSocket::start_connect` / `finish_connect`, `set_unsent_limit`
  (`TCP_NOTSENT_LOWAT`). Fixed on the way: `TcpSocket::connect` could block the loop for about
  10 ms on Windows.
- **13e UDP** (done 2026-12-19, ADR 0024) — `UdpSendBatch` / `UdpReceiveBatch` (`sendmmsg` /
  `recvmmsg`, `UDP_SEGMENT` / `UDP_GRO`, Windows USO / URO, single datagrams where the kernel
  refuses); multicast join / leave per interface (v4 and v6), outgoing interface, hops and
  loopback; `share_port` (`SO_REUSEADDR` and `SO_REUSEPORT`); `packet_info` (`IP_PKTINFO`). With
  offload a datagram costs 0.15 µs instead of 2.5 µs on Windows and 2.8 instead of 6.1 µs on a
  phone. Fixed on the way: an IPv4 peer of a dual-stack socket has an IPv4 address; a UDP port is
  exclusive on Windows; Linux sockets hear only the groups they joined.
- **13f interface monitor** (done 2026-12-20) — `net::InterfaceMonitor` on an `EventLoop`: netlink
  (Linux, Android), `PF_ROUTE` (macOS, iOS), `NotifyUnicastIpAddressChange` (Windows), polling
  where none is to be had; debounced change callback with the `network_interfaces()` snapshot.
- **13i files, paths, gateways** (done 2026-12-18) — what librats' `util/fs`, `util/os` and
  `util/network_utils` had beyond `sys` and `net`: positioned I/O and `resize` on `File`,
  `file_info`, `list_directory`, `copy_file`, owner-only files, `join_path` / `parent_path` /
  `file_name`, `host_name`; `IpAddress::is_public`, `default_gateways`. Added 2026-12-20: the walk
  over a whole tree (`list_files`) and `TcpSocket::info` (`TCP_INFO`).
- **13g crypto** (done 2026-12-17, ADR 0021) — X25519, ChaCha20, Poly1305, ChaCha20-Poly1305
  (in place too), BLAKE2s and BLAKE2b (keyed). Test vectors RFC 7748 / 8439 / 7693 plus
  Wycheproof, constant-time code, benchmarks against librats' current implementations (ported
  curve25519-donna, poly1305-donna, noise-c) — not slower. Noise itself stays in librats (one
  consumer).
- **13h bencode** (done 2026-12-18, `docs/components/bencode.md`) — `degitx::bencode`: zero-copy
  decode over a `span` into a token index, with depth / value-count / size limits, `Result`
  errors, a streaming `Writer` producing canonical output, raw-span access to a sub-value
  (BitTorrent hashes the verbatim info dict); fuzz target `bencode`. 5.5–8.5x faster than
  librats' decoder on its documents. Consumers: librats DHT (KRPC) and BitTorrent.

Not in libdegitx: P2P logic, Noise, STUN, the UDP transport protocol, DHT and BitTorrent. librats'
UPnP needs `xml` (stage 8) for robust SOAP / device-description parsing.

### Stage 14 — Shared containers and estimators

Scoped 2026-12-18 from a review of what dx and librats each re-implement. Done in one step
(ADR 0022), all in `core`, header-only:
- `HashMap` / `HashSet` — taken only because they beat `std::unordered_map` in the benchmarks
  (inserts, churn, iteration, sets, large-table and string lookups). Integer lookups in a small
  table that fits in cache are about 1 ns slower under MSVC, after MSVC code-generation traps
  were removed from the lookup; both are recorded in the ADR.
- `SlotMap` (generational keys), `BitSet` (+ BEP 3 wire form, fuzz target `bit_set`),
  `IntervalSet`, `TypeId` without RTTI (names agree across GCC, Clang and MSVC).
- `LruCache`, `ExpiringMap` (deadline heap with lazy invalidation).
- `Ewma`, `WindowedMax` / `WindowedMin` (Nichols' windowed filter), `RateMeter`.

Open: GCC / Clang benchmark numbers for the ADR; moving `EventLoop`'s registration table onto
`SlotMap`; librats adopting them in place of `Bitfield`, `RangeSet`, its EWMAs, BBR filters
and hand-expired maps (stage 13).

Related, not librats-specific: **shared library** — **markup done** (ADR 0020): `DEGITX_API` on
every out-of-line function of the public headers, an experimental `DEGITX_SHARED` build of one
`degitx` library, presets `windows-msvc-shared-debug` and `linux-gcc-shared-debug` in CI. Open:
install rules for the shared mode, when a consumer ships it.

### Stage 15 — Base layer of dx

Scoped 2026-12-23. The game engine dx replaces its own base layer with libdegitx; its plan, with
the checks every step has to pass, is `docs/MIGRATION-LIBDEGITX.md` in its repository. What it needs here:
- **15a `Array`** (code complete) — `SmallVector` grown into the one growable array: N = 0, an
  allocator, no implicit copies, `append`, `erase_unordered`; `PmrAllocator`; ADR 0025.
- **15b `HashMap` / `HashSet`** (code complete) — an allocator, no implicit copies, a rebuild in
  place (no allocation after `reserve(n)`, also under churn); the small-table lookup turned out to
  be faster than dx's once the order of keys does not repeat; ADR 0026.
- **15c `Error` from a string literal** (code complete) — kept by pointer, no allocation;
  `StaticText`; ADR 0027.
- **15d** (code complete) `MpmcQueue` and `SpscQueue` with an allocator, `FixedBitSet`; ADR 0027.
- **15e `String`** (code complete) — 23 characters inside its 24 bytes, an allocator, arguments may be
  parts of the string; ADR 0028.
- **15f** (code complete) `VirtualArena`, `BlockPool`, `OffsetAllocator` over `IntervalSet`, `fnv1a_64`;
  dx's array of pages and its 128-bit hash were not taken over; ADR 0028.
- **15h `SlotMap`** (code complete) — one block, an allocator, `try_emplace` that never grows, in place
  of dx's `HandlePool`; a key from `from_bits()` cannot match a free slot; ADR 0029.
- **15i `FixedString`** (code complete) — text inside the object that is cut at a UTF-8 boundary and says
  so, in place of dx's string builder over a stack buffer; ADR 0030.
- **15g**, when a second project needs them: crash handler, directory watch, running a program,
  service and autostart helpers (stage 11), work-stealing deque.

---

## 3. Platform track

Platform bring-up runs alongside the stages:

| Milestone | When | What |
|---|---|---|
| P0 | stage 0 | Windows, Linux, macOS in CI with tests; Android arm64 build in CI |
| P1 | stage 4 | Android tests run on a device via adb for every stage from here on; consider an emulator job in CI |
| P2 | done 2026-12-16 | iOS arm64 device build in CI; tests in the iOS Simulator in CI (without `tls`) |
| P3 | stage 11 | service integration tested on Windows, Linux (systemd), macOS (launchd) |
| P4 | done 2026-12-15 | 32-bit targets (ADR 0018): Windows x86 (MSVC) and Linux i686 (GCC, ASan) with tests in CI, Android armeabi-v7a build in CI and tests on a device |

Locally available on the development machine: Windows (MSVC Build Tools, clang-cl) and an
Android device via adb. Linux and macOS are verified by CI (and by the user on separate machines).

---

## 4. Open questions

1. ~~PRNG algorithm choice~~ — resolved: xoshiro256++ (ADR 0003).
2. ~~zlib vs zlib-ng; a zero-dependency inflate as a fallback?~~ — resolved: zlib, no own
   inflate; zlib-ng-compat is a drop-in if needed (ADR 0012).
3. ~~Android minimum API level and iOS minimum version~~ — resolved: API 24 and iOS 16.3.
4. ~~DNS: is `getaddrinfo` on the thread pool enough?~~ — resolved: yes, with cancellation that
   abandons the lookup (ADR 0008); revisit only for thousands of concurrent lookups.
5. Charset coverage in `text` (binary size vs. coverage) — stage 8.
6. Local time for cron without tzdb: OS APIs per platform — stage 9.
7. `io_uring` backend on Linux — only if benchmarks show a real benefit.
8. ~~Install/export~~ — resolved: one `degitx` package with components (ADR 0019, stage 13a).
   A vcpkg port still waits for a consumer that needs it.
9. `MpmcQueue` under N:N contention: with 2 producers + 2 consumers it is slower than a
   mutex + `std::deque` on the hybrid x64 dev machine (~150 vs ~95 ns per item; 1P1C: 8 vs
   49 ns). Padding cells and CAS backoff did not help — the shared positions are the limit.
   Revisit (sharded or ticket-based design) if a consumer needs N:N throughput — stage 4.

---

## Appendix A. Reference implementations and known defects

Use these as design input. Every defect listed becomes a regression test in the stage that
implements the corresponding primitive.

| Primitive | Take from | Known defects to avoid |
|---|---|---|
| Result / Error | ii `status` (context, TRY), dx `result` | dx: unconditional `noexcept` moves, non-exception-safe assignment, `value()` on error returns inactive member when handler continues, `DX_TRY` name collision on one line, non-owning message |
| Assert | dx `assert` (pluggable handler, compile-checked in release), ii `assert` (lazy formatting) | dx: `UNREACHABLE` UB when the handler continues; ii: release `ASSERT` drops the expression (unused-variable warnings) |
| SmallVector | ii `small_vector` | growth uses move instead of `move_if_noexcept`; leaks the new block if a move throws; no `capacity*2` overflow check; missing insert/erase |
| Arenas | dx `linear_arena`, `virtual_arena`, `scratch_arena` | aligns the offset, not the address; no `offset + size` overflow check |
| String | dx `string` (stage 15e) | dx `String`: self-append use-after-free, `s = view_into_s` corruption |
| HashMap | dx `hash_map` (only if `std` loses in benchmarks) | no heterogeneous lookup; rehash on `emplace` of an existing key |
| MPMC queue | dx `concurrent_queue` (Vyukov) | trivially-copyable `T` only; shutdown not synchronized with users |
| Ring buffer | dx `ring_buffer`, librats `ring_buffer` | dx: capacity-0 `pushBackOverwrite` UB; librats: objects left alive after pop, default-constructible `T` required |
| Thread pool | ii `thread_pool` | function reference dangles if the submitter's function exits abnormally; no task queue |
| JSON | librats `util/json`, ii `json` | crest: locale-dependent numbers, O(n²) duplicate keys, `operator[]` silently retypes values; ii: no writer, char-by-char strings |
| Logger | dx `log` (filtering design) | async enable/disable races (use-after-free, terminate), per-message allocation, flush busy-wait returning early, UTF-8 split on truncation, sinks called under lock; librats logger: heavy header, singleton |
| Poller | librats `io_poller` (AFD/IOCP, epoll, kqueue) | epoll level- vs kqueue edge-triggered; VLAs on stack; O(n²) kqueue merge; fd-only results (stale events on reuse); bool-only errors |
| Event loop | librats `bittorrent/reactor`, `transport/reactor` | non-atomic loop thread id; `std::function` copy per dispatch |
| Timers | librats `timer_queue` | cancel of a fired id leaks a tombstone forever; cancelled captures live until deadline; untestable clock |
| Wake-up | — | librats `notifier` (loopback TCP pair: connect race, syscall per signal), `wakeup_pipe` (accepts any local sender) |
| Sockets / DNS | librats `core/socket` (`send_vectored`, sockopts), dx `net/socket` (RAII, poll quirks) | blocking `getaddrinfo` on the reactor (both); mixed return conventions |
| Addresses | librats `ip_address`, `address` | `Address(string_view, port)` silently yields unspecified address on bad input |
| I/O buffers | librats `receive_buffer`, `chained_send_buffer` | chunk resize zero-fills |
| HTTP client | dx `net/http` (state machine, tests) | blocking resolve per attempt; no CR/LF validation (header injection); fixed 1 KiB head buffer aborts the process; no `Content-Length: 0` on empty POST; chunk CRLF not verified; unchecked status-line length |
| TLS | dx `net/tls` (verification setup) | runtime `dlopen` of OpenSSL; no Windows support; socket handle truncated to `int` |
| CRC32 / SHA-1 | — (rewrite) | librats: racy lazy table init, bytewise only; SHA-1 one call per byte, UB shift on promoted int |
| Inflate | ii `compress` (bounds checks, output cap) | bit-at-a-time decoding, byte-at-a-time output |
| CPU info | ii `cpu_features_*`, `isa`, topology | Windows `current_cpu()` wrong with groups < 64 CPUs; `widen` without `MB_ERR_INVALID_CHARS` |
| Dynamic libs | ii `dynlib` | POSIX `exists()` pre-check breaks soname search path loads (and is TOCTOU) |
| Mapped file | ii `mapped_file` | Windows share mode blocks writers/rename while mapped |
| Parse numbers | ii `parse` | `strtod` fallback is locale-dependent |

---

## Appendix B. Component catalog (planned names)

Source: L = librats, ii, dx, "new" = written from scratch. Reference code is always rewritten.

**core** (`degitx`)
| File | Types / functions | Source |
|---|---|---|
| `platform.hpp`, `compiler.hpp` | `DEGITX_OS_*`, `DEGITX_ARCH_*`, `DEGITX_COMPILER_*`, `DEGITX_FORCEINLINE`, `DEGITX_NO_UNIQUE_ADDRESS`, `DEGITX_DEBUG_BREAK` | dx, ii |
| `assert.hpp` | `DEGITX_ASSERT[_MSG]`, `DEGITX_CHECK[_MSG]`, `DEGITX_UNREACHABLE`, `set_assert_handler` | dx, ii |
| `error.hpp`, `result.hpp` | `Errc`, `ErrorDomain`, `Error`, `Result<T>`, `Status`, `DEGITX_TRY`, `DEGITX_TRY_ASSIGN`, `DEGITX_CO_TRY[_ASSIGN]` | ii, dx |
| `scope_exit.hpp` | `ScopeExit` | new |
| `endian.hpp`, `byte_io.hpp` | `byteswap`, `read_le/be<T>`, `write_le/be<T>`, `ByteReader`, `ByteWriter`, `append_le/be` (bit tricks: `<bit>`) | L `bittorrent/byte_io` |
| `hash.hpp` | `hash_bytes` (rapidhash V3), `hash_mix`, `hash_combine`, `Hash<T>`, `TransparentHash` | rapidhash (MIT) + dx mixers, ADR 0002 |
| `crc.hpp` | `crc32`, `crc32c` | new |
| `array.hpp`, `pmr_allocator.hpp` | `Array<T, N, Alloc>` (was `SmallVector`), `erase`, `erase_if`; `PmrAllocator<T>` (stage 15) | ii, dx; ADR 0025 |
| `inplace_function.hpp`, `function_ref.hpp` | `InplaceFunction<Sig, Cap>` (move-only), `FunctionRef<Sig>` | dx, ii |
| `ring_buffer.hpp` | `RingBuffer<T>` (growable deque in one block) | L, dx |
| `mpmc_queue.hpp`, `spsc_queue.hpp` | `MpmcQueue<T>` (Vyukov), `SpscQueue<T>` (cached indices) | dx, new |
| `cpu_relax.hpp` | `cpu_relax()`, `kCacheLineSize`, `kDestructiveInterferenceSize` | ii |
| `memory.hpp`, `arena.hpp` | `align_up`, `is_aligned`, `AlignedBuffer`, `MonotonicArena` (`std::pmr::memory_resource`, markers, ASan poisoning), `ArenaScope` | ii, dx |
| `ascii.hpp`, `strings.hpp` | `ascii_is_*`, `ascii_to_lower/upper`, `ascii_lower/upper(_in_place)`, `iequals`, `istarts_with`, `iends_with`, `AsciiCaseInsensitiveHash/Equal`; `contains`, `trim*`, `split` (lazy `SplitView`), `split_once` | new |
| `utf8.hpp` | `utf8_is_valid`, `utf8_valid_prefix`, `utf8_decode`, `utf8_encode`, `utf8_append`, `utf8_sanitize`, `utf8_append_sanitized`, `utf8_truncate`, `Utf8Validator` (stage 7a) | new |
| `utf16.hpp` | `utf8_to_utf16`, `utf16_to_utf8` (strict), `utf16_to_utf8_lossy` | ii (strict) |
| `parse.hpp` | `parse_int<T>`, `parse_double` (strict grammar; `strtod_l` "C" fallback on libc++) | ii |
| `encoding.hpp` | `hex_encode`, `hex_decode(_to)`, `base64_encode/decode`, `base64url_encode/decode` | new |
| `time.hpp` | `UtcTime`, `utc_now`, `UtcDateTime`/`to_date_time`, `make_utc_time`, `format_rfc3339`/`append_rfc3339`, `parse_rfc3339`, `format_http_date`, `parse_http_date`, `parse_rss_date` | new |
| `random.hpp` | `Xoshiro256PlusPlus`, `SplitMix64`, `RandomGenerator64`, `uniform_below`, `uniform_int`, `uniform_double`, `bernoulli`, `shuffle`, `fill_random` | dx (PCG32), new; ADR 0003 |
| `stopwatch.hpp` | `Stopwatch`, `BasicStopwatch<Clock>` (testable clock) | ii |
| `hash_map.hpp`, `hash_set.hpp` | `HashMap<K, V>`, `HashSet<K>`, `erase_if` (stage 14) | dx `hash_map`, new; ADR 0022 |
| `slot_map.hpp` | `SlotMap<T, Tag, Alloc>`, `SlotKey<Tag>` (stages 14, 15) | dx `rhi/handle`; ADR 0029 |
| `bit_set.hpp` | `BitSet`, `BitOrder` (stage 14) | dx `bit_set`, L `bitfield` |
| `interval_set.hpp` | `IntervalSet<T>`, `Interval<T>` (stage 14) | L `RangeSet` |
| `type_id.hpp` | `TypeId`, `type_name<T>()`, `type_id<T>()` (stage 14) | dx `reflect/type_id` |
| `lru_cache.hpp`, `expiring_map.hpp` | `LruCache<K, V>`, `ExpiringMap<K, V, Time>` (stage 14) | new |
| `ewma.hpp`, `windowed_filter.hpp`, `rate_meter.hpp` | `Ewma`, `WindowedFilter`, `WindowedMax`, `WindowedMin`, `RateMeter` (stage 14) | L `bbr`, `file_transfer`, new |
| `backoff.hpp` | `Backoff`, `BackoffOptions` | dx dashboard `data_hub`, new |

**sys** (`degitx::sys`): `last_os_error`, `File`/`OpenMode`, `read_file`, `write_file`,
`write_file_atomic`, `rename_file`, `remove_file`, `create_directories` (new); `MappedFile`,
`DynamicLibrary`, `CpuInfo`/`cpu_info()`, `set_current_thread_affinity`, `current_cpu` (ii);
`app_dir`/`AppDir`, `temp_dir`, `get_env`, `executable_path`, `process_id`,
`secure_random`/`secure_random_u64` (new); `set_current_thread_name`, `current_thread_id`
(ii/new). UTF-16 conversion is `core/utf16.hpp`.

**log / metrics**: `log::Level`, `Category`, `DEGITX_LOG_CATEGORY`, `DEGITX_LOG_{TRACE,DEBUG,INFO,WARN,ERROR}`,
`set_levels`, `Record`, `Sink`, `append_line`, `add_sink`, `flush`, `AsyncLogging`, `assert_handler`, `console_sink`,
`file_sink`, `logcat_sink`, `os_log_sink`, `debug_output_sink` (dx design, new code; ADR 0004);
`metrics::Counter`, `Gauge`, `Histogram`, `linear_buckets`, `exponential_buckets`, `Family`, `Registry`,
`default_registry`, `write_prometheus`, `write_json` (new; ADR 0005).

**json**: `json::Value`, `Object`, `Member`, `Array`, `parse`, `ParseOptions`, `DuplicateKeys`, `parse_sax` +
`Handler` concept, `Writer`, `write`, `WriteOptions`, `find_pointer`, `merge_patch`, `DEGITX_JSON_FIELDS`, `DEGITX_JSON_ENUM`,
`Codec`, `Decoder`, `DecodeOptions`, `parse<T>`, `to_value`/`from_value` (design in `docs/components/json.md`).

**async**: `EventLoop`, `Watch`, `Timer`, internal `EpollPoller`/`KqueuePoller`/`AfdPoller`/`PollPoller`
(L `io_poller`, reactors); timer heap, `Clock`/`ManualClock`, `Task<T>`, `sync_wait`, `resume_on`,
`StopSource`/`StopToken`/`StopCallback`, `TaskScope`, `sleep_for`, `with_timeout`, `when_all`, `when_any`,
`Event`, `Semaphore`, `Mutex`, `Channel<T>`, `Readiness` (new); `ThreadPool`, `offload` (ii + new).

**net / crypto / tls**: `net::IpAddress`, `Address`, `HostPort`/`split_host_port`, `TcpSocket`, `TcpListener`,
`UdpSocket`, `UdpSendBatch`, `UdpReceiveBatch`, `resolve`, `connect` (Happy Eyeballs), `IoResult`, `ReceiveBuffer`, `SendBuffer`, `TokenBucket` (L, dx),
`Stream` concept, `network_interfaces` (new; ADR 0008), `AnyStream` (new; ADR 0014);
`crypto::Sha1`, `Sha256`, `Sha512`, `Hmac<Hash>`, `HashFunction`, `hkdf_extract`, `hkdf_expand`, `hkdf`,
`constant_time_equal`, `secure_zero` (new, from FIPS 180-4 / RFC 2104 / RFC 5869; ADR 0009);
`tls::Context`, `ClientOptions`, `ServerOptions`, `Version`, `tls::Stream<Next>`, `TrustStore` (new, OpenSSL;
ADR 0010).

**protocols and formats** (all new): `url::Url` (`parse`, `parse_reference`, `resolve`, `normalized`), `percent_encode/decode`, `form_decode`, `sanitize`, `QueryParams`, `append_query_param` (done);
`compress::compress`, `decompress`, `Inflater`, `Deflater`, `Format` (done); `http::Request`, `Response`, `Headers`,
`Version`, `reason_phrase`, `append_head`, `append_chunk`, `RequestParser`, `ResponseParser`, `ParserLimits`,
`Server`, `ServerOptions`, `Exchange`, `Upgraded`, `Client`, `ClientOptions`, `ClientRequest`,
`ClientResponse`, `ResponseStream`, `Validators` (done); `ws::Opcode`, `append_frame`,
`append_close`, `apply_mask`, `Parser`, `accept_key`, `check_request`, `accept_response`,
`add_request_fields`, `check_response`, `ws::Connection`, `PreparedMessage`, `connect`, `accept` (done); `text::decode_to_utf8`, `Charset`, `decode_html_entities`,
`html_to_text`, `normalize_whitespace`; `xml::Reader`, `Event`, `Document`; `mail::MimeMessage`,
`MimePart`, `parse_mime`, `ImapClient`; `cron::Expression`, `Scheduler`, `OverlapPolicy`;
`bus::Bus`, `Topic<T>`, `Subscription`, `OverflowPolicy`; `sqlite::Database`, `Statement`,
`Transaction`, `Migrator`, `AsyncDatabase`; `service::Host`, `run`, `install`/`uninstall`.

**Stage 13 (for librats):** `bencode` (13h); `UdpSocket` batches, multicast, `IP_PKTINFO` (13e, L
`core/udp_io`); `InterfaceMonitor` (13f, L `util/network_monitor`); `crypto::X25519`, `ChaCha20`,
`Poly1305`, `ChaCha20Poly1305`, `Blake2s`, `Blake2b` (13g, L `crypto/*`); loop group (13c);
callback connect and watch for `net` sockets (13d); install/export (13a); iOS (13b); positioned
file I/O, directory lists, paths, host name, public addresses and default gateways (13i, L
`util/fs`, `util/os`, `util/network_utils`).

**Not taken:** dx `String`/`StringView`/`Span`/`Array`/`Optional` (std instead), dx math and
game-specific utilities, crest JSON, librats `logger`/`fs`/`notifier`/
`wakeup_pipe`/`service_registry`/`mpsc_queue` (superseded), all P2P logic.
