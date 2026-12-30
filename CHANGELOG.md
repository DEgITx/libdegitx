# Changelog

All notable changes, especially breaking API changes with migration notes for consumers.
Versions are `0.x` until the API settles; consumers pin commits.

## Unreleased

- `core`: `Array<T, N, Alloc>` (`array.hpp`) replaces `SmallVector<T, N>` (ADR 0025).
  - Breaking: `small_vector.hpp` is gone. Migration: include `array.hpp`, write `Array<T, N>`.
  - Breaking: it is not copied implicitly. Migration: `b = a.clone()`, or `b.assign(a.begin(),
    a.end())` to keep the block of b.
  - N may be 0, the default: an array of three pointers with everything on the heap. The element
    type may then be incomplete where the array is a member: `struct Node { Array<Node> children; };`.
  - An allocator parameter, and `PmrAllocator` for a `std::pmr::memory_resource` that moves
    with the container.
  - `append`, `assign(span)`, `erase_unordered`, `clone`, `get_allocator`.
  - An index out of range is reported with the index and the size.
  - Growing moves and destroys the elements in one pass, and `push_back` / `emplace_back` in a loop
    keep the array in registers.
  - Breaking: `json::Writer`, `json::Decoder` and `bencode::Writer` can be moved but not copied.
- `core`: `HashMap` and `HashSet` stop allocating once they have room (ADR 0026).
  - After `reserve(n)` no sequence of inserts and erases that stays within n elements allocates: the
    table cleans out erased slots in place. Needs noexcept moves and a noexcept hasher.
  - An allocator parameter, `get_allocator`, `clone`.
  - Breaking: `HashMap`, `HashSet`, `LruCache` and `ExpiringMap` are not copied implicitly.
    Migration: `b = a.clone()` for the first two.
  - `reserve(n)` may choose twice the capacity it did, for n just under 7/8 of a power of two.
- `core`: `Error` with a string literal does not allocate (ADR 0027).
  - `StaticText`: a parameter that takes literals only, to pass one on to an `Error`.
  - Breaking: `errors.emplace_back(Errc::x, "text")` does not compile with MSVC, and neither does a
    local `const char[]` as a description. Migration: `push_back(Error{Errc::x, "text"})`, and
    `std::string_view{buffer}` for the array.
- `core`: `Result` costs less under MSVC: `value()` no longer writes its source location to the stack
  before the check, and copying a `Result` out of a call no longer waits for the flag to be stored.
- `core`: `MpmcQueue` and `SpscQueue` take an allocator; `FixedBitSet<N>` (`fixed_bit_set.hpp`), the
  bit set with its size in the type.
- `core`: `contains(text, needle)` (`strings.hpp`), `std::string_view::contains` for C++20.
- `core`: strings, arenas and pools for the engine dx (ADR 0028).
  - `String` / `BasicString<Alloc>` (`string.hpp`): 23 characters inside 24 bytes, an allocator.
    `append`, `append_format` and `assign` return the string, for chains.
  - `VirtualArena` (`virtual_arena.hpp`): an arena over reserved address space.
  - `BlockPool` (`block_pool.hpp`): blocks of one size as a `std::pmr::memory_resource`.
  - `OffsetAllocator` (`offset_allocator.hpp`): ranges of something it never touches.
  - `fnv1a_64` (`fnv.hpp`): a hash that may be stored.
  - `arena_array`, `arena_array_for_overwrite`, `arena_create` for both arenas.
  - `ArenaScope` is a template. Migration: `ArenaScope scope(arena)` is unchanged; where the type is
    spelled without an initializer, write `ArenaScope<MonotonicArena>`.
  - `IntervalSet` takes an allocator; `reserve`, `capacity`, `erase_front`.
- `core`: `SlotMap` can be a pool of a fixed size (ADR 0029).
  - `try_emplace`: a null key instead of growth when every slot is in use.
  - An allocator parameter, `get_allocator`, a constructor that takes the capacity; one allocation
    instead of three.
  - Breaking: it is not copied implicitly. Migration: `b = a.clone()`.
  - Fixed: a key made by `SlotKey::from_bits()` from a number with an even generation matched a free
    slot and gave access to a destroyed object. Such a number gives the null key now.
- `core`: `FixedString<N>` (`fixed_string.hpp`, ADR 0030): text of at most N characters inside the
  object. What does not fit is cut at a UTF-8 boundary, and `truncated()` says so.
- `core`: `Backoff` (`backoff.hpp`): growing pauses between attempts, up to a limit, with optional
  jitter.
- `core`: `InplaceFunction` and `FunctionRef` take references to types that are only declared so far
  (`InplaceFunction<void(Owner&)>` as a member of a class that `Owner` contains).
- `tls`: a parent project may bring its own OpenSSL as the targets `OpenSSL::SSL` and
  `OpenSSL::Crypto`; `find_package(OpenSSL)` is called only when they are missing.
- `log`: lines have local time and colored categories.
  - Breaking: `LineFormat::time` is a `TimeFormat` (`none`, `local`, `local_offset`, `utc`), not a
    `bool`. Migration: `false` is `TimeFormat::none`, `true` is `TimeFormat::utc` for the lines as
    they were.
  - The default is `2026-12-13 12:15:30.123`, was `2026-12-13T10:15:30.123Z`. What parses log
    files must expect it, or pass `{.format = {.time = TimeFormat::utc}}` to `file_sink`.
  - On a terminal each category has a color of its own; `LineFormat::category_color` turns that off.
  - Laying out a line takes about a third less time than before.
- `log`: messages of up to 1 KiB never allocate, in asynchronous mode too: `AsyncOptions` has
  `long_messages` (blocks for those over 192 bytes, 256 by default) and `memory` (a
  `std::pmr::memory_resource`). `LineFormat::multiline` keeps the line breaks of a message. A
  synchronous statement costs about 30 ns less with MSVC.
- `log`: `flush()` ends in time under any load: it waits for a queue's length of records at most, and
  not for the delivery lock, which a busy worker holds nearly all the time.
- `json`: a `float` is written with the shortest text that reads back as the same float: `0.1`, was
  `0.10000000149011612`.
- Build:
  - Android is recognized also when CC and CXX are the NDK's clang wrappers and no toolchain file is
    used. Before, such a build took the target for Linux and lacked `logcat_sink`.
  - `net` compiles with the headers of glibc 2.28, which lack `UDP_SEGMENT` and `UDP_GRO`.
  - The static libraries are position-independent unless `CMAKE_POSITION_INDEPENDENT_CODE` says
    otherwise, so that they link into shared ones: a plugin, a language binding.
  - `DEGITX_SANITIZE=thread;undefined` leaves out the `vptr` check, which TSan reported as data
    races.
- `core`: `Array::resize_for_overwrite`, for a block about to be read into: no zeros first.
- `sys`: what the engine dx asked the OS for by itself.
  - `memory.hpp`: `memory_info` (physical memory) and `process_memory` (resident, peak).
  - `os_description` in `process.hpp`: "Windows 11 Pro 24H2 (build 26100.4061)".
  - `current_thread_name`, `ThreadPriority` and `set_current_thread_priority`.
  - `FileInfo::modified` and `TreeFile::modified`, the time of the last write.
  - `try_file_info` and `exists`, which do not allocate, for questions asked every frame.
  - `remove_all`, for a directory with its contents.
  - `copy_file(from, to, Durability::unsynced)`, for a copy that can be made again: it does not
    wait for the disk.
  - `DynamicLibrary::contains(address)` and `DynamicLibrary::is_loaded(name)`.
  - Opening, renaming and removing files do not allocate when the path is under 260 bytes.
  - `create_directories("")` fails with `Errc::invalid_argument`.
- `sys`: `list_files`, the files of a whole directory tree, for librats, whose `util/file_tree` it
  replaces.
- `net`: `resolve` does not look up a name whose task was cancelled before a worker got to it, so a
  pool ends without working through lookups nobody waits for.
- `net`: `TcpSocket::info`, the kernel's measurements of a connection (`TCP_INFO`; Linux and
  Android).
- `net`: binding a port that Windows reserved or another socket holds exclusively fails with
  `Errc::address_in_use`, not `permission_denied`. Migration: drop the special case for it.
- `net`: `InterfaceMonitor` calls back when the addresses of the host change, for librats, whose
  `util/network_monitor` it replaces.
- `net`: datagrams in bulk and multicast (ADR 0024), from librats' `core/udp_io` and for its mDNS.
  - `UdpSendBatch`, `UdpReceiveBatch` with `UdpSocket::try_send` / `send` / `try_receive` /
    `receive`: `sendmmsg` and `recvmmsg` on Linux, and with `UdpOptions::offload` `UDP_SEGMENT`,
    `UDP_GRO` and Windows' USO and URO.
  - `join_group` and `leave_group` per interface, `set_multicast_interface`, `set_multicast_hops`,
    `set_multicast_loopback`; `UdpOptions::packet_info` (`Datagram::to`, `interface_index`).
  - Breaking: `UdpOptions::reuse_address` is now `share_port`, works on Windows too and is ignored
    for port 0. Migration: rename it.
  - Breaking: an IPv4 peer of a dual-stack socket (UDP and TCP) has an IPv4 address, not
    `::ffff:a.b.c.d`. Migration: drop the `unmapped()` calls on peer addresses; a dual-stack
    `UdpSocket` takes IPv4 destinations as they are.
  - A UDP port is exclusive on Windows unless it is shared on purpose, and on Linux a socket hears
    only the multicast groups it joined itself.
- Sockets and loops for callback code (ADR 0023), for librats' transport:
  - `net`: `watch`, `set_interest` and `unwatch` on `TcpSocket`, `TcpListener` and `UdpSocket`;
    `TcpSocket::start_connect` and `finish_connect`; `TcpSocket::set_unsent_limit`
    (`TCP_NOTSENT_LOWAT`).
  - `async`: `LoopThread`, an event loop on a thread of its own.
  - Fixed: on Windows `TcpSocket::connect` could block its event loop for about 10 ms after the
    connection was made.
- `sys`: files, paths and the host, for librats, whose `util/fs` and `util/os` they replace.
  - `File`: `OpenMode::read_write`, `read_at`, `write_at`, `resize`, `adopt` (takes over an open
    handle).
  - `copy_file` (atomic, like `write_file_atomic`), `file_info`, `list_directory`.
  - `write_file_atomic(path, bytes, FileAccess::owner_only)` for keys and other secrets: `0600`
    on POSIX. The temporary file now has the final permissions from the start, and set-user-id
    bits of the replaced file are no longer carried over.
  - `join_path`, `parent_path`, `file_name` in `paths.hpp`; `host_name` in `process.hpp`.
- `net`: `IpAddress::is_public()` and `default_gateways()` (Windows, Linux, Android, macOS;
  `Errc::unsupported` on iOS).
- `core`: the unaligned byte-order functions of `endian.hpp` are named `read_le` / `read_be` and
  `write_le` / `write_be` (were `load_*` and `store_*`), the words `ByteReader` and `ByteWriter`
  already use. Migration: rename the calls; the old names are gone.

- The repository is renamed from `common` to `libdegitx` (github.com/DEgITx/libdegitx; the old
  URL redirects). The CMake project is `libdegitx` (was `degitx_common`), so its variables are
  `libdegitx_VERSION`, `libdegitx_SOURCE_DIR` and so on; the vcpkg manifest name is `libdegitx`.
  Target names (`degitx::<component>`, `degitx::common`), the package (`find_package(degitx)`),
  the namespace and include paths are unchanged. Migration: point the submodule at the new URL
  (`git config -f .gitmodules submodule.<name>.url https://github.com/DEgITx/libdegitx`,
  `git submodule sync`), optionally move it to `external/libdegitx`, and replace any use of
  `degitx_common_*` variables.

- `net`: `SendBuffer::allocated()` no longer grows with every adopted string or vector that has
  free capacity: the capacity was counted when the chunk was queued, only its size was dropped when
  it was sent, so a high-water mark on `allocated()` would in time close a connection that kept up.
  New: `SendBuffer::append(std::vector<std::uint8_t>&&)`, and `SendBuffer::decay()`, which frees
  the block an idle connection keeps for reuse (the counterpart of `ReceiveBuffer::decay()`).
  The first block for small copies is 1 KiB (was 4 KiB, which a header in front of every 16 KiB
  payload wasted), the next ones 4 KiB. `ReceiveBuffer::consume()` is inline.
  For librats, whose transports move onto these buffers.

- New component `bencode` (`degitx::bencode`, BEP 3), for librats' DHT and BitTorrent:
  `decode()` builds a zero-copy index of the input in one pass (8 bytes per value, a reusable
  `Document`, limits on depth, value count and size; dictionary keys accepted in any order,
  repeated keys refused); `Node` reads hostile input without checks at each step and gives the
  verbatim bytes of any value (`raw()`, the info-hash input); `Writer` streams canonical bencode
  into a `std::string` or a byte vector. Fuzz target `bencode`, `docs/components/bencode.md`.
  On librats' documents decoding and reading are 5.5-8.5x faster than its previous decoder, a
  KRPC reply is written 10x faster.

- `core`: containers and estimators that dx and librats each wrote for themselves (ADR 0022,
  stage 14), header-only:
  - `HashMap<K, V>` / `HashSet<K>`: open addressing with 16-slot control-byte groups (SSE2, or
    SWAR elsewhere), heterogeneous lookup and `try_emplace` for string keys, `erase_if`. Against
    `std::unordered_map` with the same hash (MSVC x64), it is faster at:
    - inserts, 2.4-3.7x;
    - insert/erase churn, 2.0-4.9x;
    - iteration, 9.8x;
    - set insert + lookup, 3.5x;
    - lookups in a large table, 1.4x for a hit and 1.1x for a miss;
    - string lookups, at parity to 1.2x.
    Integer lookups in a small table that fits in cache are about 1 ns slower (2.6 vs 1.6 ns for
    a hit). That is after removing MSVC code-generation traps from the lookup: a `/GS` stack
    cookie, a lookup not inlined, and a store-forwarding stall in `find()`. Without those fixes a
    small-table hit took 3.4 ns and a miss 3.1 ns. With GCC 15 and libstdc++ on Linux x86 it is
    faster in every benchmark, small tables included (2.0 vs 3.4 ns for a hit).
  - `SlotMap<T>`: objects addressed by 8-byte generational keys that stop matching once the
    object is erased; 2.3-5.5x faster lookups and 9x faster churn than an id-keyed
    `std::unordered_map`.
  - `BitSet`: run-time size, word-at-a-time `count` / `find_next(_unset)` / `for_each_set`,
    set operations, and the BEP 3 `bitfield` wire form (`from_bytes` is strict; new fuzz target
    `bit_set`).
  - `IntervalSet<T>`: merged half-open intervals with `insert` / `erase` returning the change,
    `contains`, `first_missing`, `gaps`; reassembling reordered chunks is 14x faster than a
    `std::map` of ranges.
  - `TypeId`, `type_name<T>()`, `type_id<T>()`: type identity without RTTI, the same names under
    GCC, Clang and MSVC.
  - `LruCache<K, V>` and `ExpiringMap<K, V, Time>` (entries with deadlines, `expire(now)`,
    `next_expiry()`).
  - `Ewma`, `WindowedMax` / `WindowedMin` (Nichols' windowed filter, as in BBR) and `RateMeter`.
  Other changes: every `degitx::Hash` specialization declares `is_avalanching` (additive), which
  lets the new tables use the hash without mixing it again.

- `json`: faster and smaller, for librats, whose previous JSON it replaces (librats' `bench_json`
  and `bench_mem`, MSVC x64; the old `librats::Json` as the reference): every benchmark is faster
  or at parity except a 256-level nesting (1.15-1.2x slower), most by 1.3-2.9x; a parsed
  document holds less memory on every dataset but arrays of two numbers (+6%). In common's own
  benchmark the DOM parses 1.1-1.6x faster on the heap and 1.1-1.65x in an arena, struct binding
  reads 1.8x faster.
  Breaking:
  - `Member::key()` returns `std::string_view` (was `const String&`), and so does the key of a
    structured binding. A member is 40 bytes: a key of up to 20 bytes is stored in place, a
    longer one in its value's memory resource. Code that used the key as a `std::pmr::string`
    converts explicitly (`std::string(member.key())`).
  - `Value` is 16 bytes (was 24 on 64-bit targets): the memory resource and the kind share a
    word. Same API and `std::pmr` semantics.
  Other changes:
  - The DOM parser builds every array and object at its final size, from two stacks shared by
    the open containers; duplicate keys are still reported at the key.
  - Large objects index members with 32 bits of their key's hash per slot: a probe compares a
    key only when the hash matches, and growing or erasing hashes no key again. An object built
    with `operator[]` grows by doubling from 4 members.
  - Keys and scanned strings are passed between functions as pointer and size. MSVC copies a
    `std::string_view` argument with one 16-byte load right after the caller's two 8-byte
    stores, which stalls store forwarding: that alone made lookup in a large object 3.5 times
    slower.
  - The writer formats integers eight digits per division (MSVC's `std::to_chars` divides once
    per digit); the reader skips the overflow check for an integer's first 19 digits and decodes
    escaped strings without a call per character.
  - `get_bool()` ... `get_object()` and `as_bool()` ... `as_object()` are inline.
  - `hash_bytes` is always inlined, and folds the seed mixing for seed 0 (same values).

- `crypto`: X25519 (`X25519::public_key`, `shared_secret`, which refuses small-order keys, and
  the raw `multiply`), `ChaCha20` (RFC 8439, with AVX2, SSE2 and NEON kernels chosen at run time),
  `Poly1305`, `ChaCha20Poly1305` (`seal` / `open`, in place too; `open` checks the tag before it
  writes anything), `Blake2s` and `Blake2b` (keyed, any digest length; they model
  `HashFunction`). Written from RFC 7748, 8439 and 7693, tested against the RFC vectors and
  Project Wycheproof's; new fuzz target `cipher`. ADR 0021. For librats, which drops its
  ported curve25519-donna, poly1305-donna and noise-c code: ChaCha20 is 4.8 times as fast with
  AVX2, X25519 2.55 times on x64, and every primitive is faster or at parity on an Android phone.
  Other changes:
  - `secure_zero_object()` moved out of `detail` (the same function): wipes a keyed BLAKE2 object.
  - `secure_zero` with MSVC on x86 and x64 is one `rep stosb` instead of a volatile byte loop.
  - Core's private CPU feature set gains `avx2` (with the OS's YMM state).

- Public headers compile after `<windows.h>` without `NOMINMAX`: `(std::min)` /
  `(std::numeric_limits<T>::max)()` throughout, and the random generators declare
  `(min)()` / `(max)()` (same API). `install.consumer` checks it on Windows. librats, which does
  not define `NOMINMAX`, failed on `<degitx/core/random.hpp>` and `<degitx/crypto/hkdf.hpp>`.

- `crypto`: `Sha1` and `Sha256` use the CPU's SHA instructions where it has them (SHA-NI on x86
  and x64, the ARMv8 SHA-1/SHA-256 instructions on arm64), chosen once at run time; same API and
  digests. SHA-256 is about 12 times faster on a CPU with SHA-NI, 5 times on a phone; the
  portable SHA-256 is 4-18% faster than before, depending on the compiler. New for tests and
  benchmarks: `detail::sha1_compress` / `sha256_compress`, `*_compress_portable`,
  `*_is_hardware()`. Core's private CPU feature set gains `ssse3`, `sse41`, `sha`, `arm_sha1`,
  `arm_sha2`.

- Export markup for a shared build (ADR 0020): `<degitx/core/export.hpp>` with `DEGITX_API` /
  `DEGITX_API_FRIEND` on every out-of-line function of the public headers, `DEGITX_SHARED` in
  `<degitx/config.hpp>`, the experimental CMake option `DEGITX_SHARED` (one shared library
  `degitx`; no install rules yet), presets `windows-msvc-shared-debug` and
  `linux-gcc-shared-debug`. Static builds are unchanged: the macros are empty.
  Migration notes:
  - `json::Value` / `json::Object` `operator==` are now inline hidden friends (same behaviour).
  - The one-shot `compress::compress` / `decompress` are declared before `Inflater` /
    `Deflater` (same signatures).
  - `metrics::Family<T>::with(std::initializer_list)` is defined out of line (same behaviour):
    GCC without optimization calls it from the library, which hid it as an inline member, and
    `linux-gcc-shared-debug` failed to link. The `extern template` declarations and the
    instantiations of `Family` carry the new `DEGITX_API_EXTERN_TEMPLATE` /
    `DEGITX_API_INSTANTIATION`: GCC and Clang hid all their members otherwise.

- `http` builds without the `compress` component and without a Clang `-Wunused-private-field`
  warning (an error under `DEGITX_WARNINGS_AS_ERRORS`); seen embedded in librats on Android.

- iOS (P2): presets `ios-arm64-debug`, `ios-arm64-release`, `ios-sim-arm64-debug`, overlay
  triplets `arm64-ios-163` / `arm64-ios-simulator-163`, `tools/ios-sim-test.sh`. The Simulator
  build has no `tls`. `linux-gcc-x86-*` presets register their tests again (the toolchain file no
  longer marks the build as a cross build). Tests use `EXPECT_DEATH_IF_SUPPORTED`: GTest has no
  death tests on iOS, and the bare `EXPECT_DEATH` did not compile there.

- Install rules and a CMake package (ADR 0019): `find_package(degitx 0.1 COMPONENTS ...)` imports
  `degitx::<component>` and `degitx::common`. On by default only as the top-level project
  (`DEGITX_INSTALL`). `degitx_add_component()` takes `PRIVATE_HEADERS`; public headers are the
  targets' `HEADERS` file sets. Tests `install.stage` and `install.consumer`.
  Migration notes:
  - `degitx::kReplacementCharacter` is now spelled `U'\uFFFD'`; before, MSVC consumers without
    `/utf-8` could not compile `<degitx/core/utf8.hpp>` (same value).

- 32-bit targets (ADR 0018): Windows x86 (MSVC), Linux i686, Android armeabi-v7a; presets
  `windows-msvc-x86-{debug,release}`, `linux-gcc-x86-{debug,asan}`, `android-arm-{debug,release}`
  and `. tools/dev-env.ps1 -Arch x86`. New macros `DEGITX_ARCH_X86_32`, `DEGITX_ARCH_ARM32`,
  `DEGITX_ARCH_X86_FAMILY`, `DEGITX_ARCH_ARM_FAMILY`, `DEGITX_ARCH_64BIT`.
  Migration notes:
  - `sys::CpuArch` has new enumerators `x86` and `arm`: exhaustive `switch`es over it need cases.
  - Code that tested `!DEGITX_ARCH_X64` to mean arm64 must test `DEGITX_ARCH_ARM64`.
  - `sys::MappedFile::open` returns `Errc::limit_exceeded` for a file larger than the address
    space.
  - On i686 Linux the libraries add `-msse2 -mfpmath=sse` to their interface.
  - `InplaceFunction` keeps its storage before the function pointers; size and capacity on
    64-bit targets are unchanged.

- Project skeleton: CMake components, presets for Windows/Linux/macOS/Android, vcpkg manifest,
  CI, GTest/Google Benchmark/libFuzzer wiring, `degitx::core` with platform detection and version.
- `degitx::core`: `compiler.hpp` macros, assertions (`DEGITX_ASSERT*`, `DEGITX_CHECK*`,
  `DEGITX_UNREACHABLE`, `set_assert_handler`), `ScopeExit`, `Error`/`Errc`/`ErrorDomain`,
  `Result<T>`/`Status` and the `DEGITX_TRY*` / `DEGITX_CO_TRY*` macros (ADR 0001).
- `degitx::core`: `endian.hpp` (`byteswap`, `read_le/be`, `write_le/be`), `byte_io.hpp`
  (`ByteReader`, `ByteWriter`, `append_le/be/bytes`), `hash.hpp` (`hash_bytes` = rapidhash V3,
  `hash_mix`, `hash_combine`, `Hash<T>`, `TransparentHash`; ADR 0002), `crc.hpp` (`crc32`,
  `crc32c` with SSE4.2 / ARMv8 CRC acceleration).
- `degitx::core` containers: `SmallVector<T, N>`, `FunctionRef<R(Args...)>`,
  `InplaceFunction<R(Args...), Capacity>`, `RingBuffer<T>`, `MpmcQueue<T>`, `SpscQueue<T>`;
  `cpu_relax.hpp` (`cpu_relax`, `kCacheLineSize`, `kDestructiveInterferenceSize`);
  `DEGITX_LIFETIMEBOUND` in `compiler.hpp`.
- `degitx::core` memory: `memory.hpp` (`align_up`, `is_aligned`, `AlignedBuffer`), `arena.hpp`
  (`MonotonicArena` — a `std::pmr::memory_resource` with markers — and `ArenaScope`);
  `DEGITX_ASAN_ENABLED` in `compiler.hpp`.
- `degitx::core` strings: `ascii.hpp` (locale-independent classes, case conversion, `iequals`,
  `AsciiCaseInsensitiveHash` / `AsciiCaseInsensitiveEqual`), `strings.hpp` (`trim`, lazy `split`,
  `split_once`), `utf8.hpp` (validation, decoding with maximal-subpart errors, encoding,
  sanitizing, truncation), `parse.hpp` (`parse_int<T>`, `parse_double`), `encoding.hpp` (hex,
  base64, base64url). Fuzz targets `utf8`, `encoding`, `parse` replace the `smoke` placeholder.
- `degitx::core` time: `time.hpp` (`UtcTime`, `utc_now`, `to_date_time`, `make_utc_time`,
  RFC 3339 format/parse, HTTP date format/parse in all three RFC 9110 forms, tolerant
  `parse_rss_date`), `stopwatch.hpp` (`Stopwatch`, `BasicStopwatch<Clock>`); fuzz target `time`.
- `degitx::core` random: `random.hpp` (`Xoshiro256PlusPlus` with `jump` / `long_jump`,
  `SplitMix64`, `RandomGenerator64`, and platform-independent `uniform_below`, `uniform_int`,
  `uniform_double`, `bernoulli`, `shuffle`, `fill_random`; ADR 0003). The sequences produced for
  a seed are part of the API.
- `degitx::json` (new component): streaming parser `parse_sax` with the `Handler` concept,
  `ParseOptions` (depth/size limits, JSONC comments and trailing commas, duplicate-key policy),
  DOM `Value` / `Object` / `Array` (insertion-ordered objects with a hash index, `std::pmr`
  allocators), `parse`, streaming `Writer` and `write` (compact/pretty, U+FFFD for invalid UTF-8,
  optional `\uXXXX` output), JSON Pointer `find_pointer`, JSON Merge Patch `merge_patch`,
  nlohmann-style ergonomics without exceptions (literals `{{"k", v}}`, building on write,
  total reads through const `operator[]` / `get`, `get<T>()`, checked `as<T>()`,
  `value(key, fallback)`, `contains`, `erase`, `items()` / `elements()` with structured bindings),
  `std::formatter<json::Value>`; struct binding (`DEGITX_JSON_FIELDS`, `DEGITX_JSON_ENUM`, the
  `Codec<T>` customization point, `write(T)`, `parse<T>()`, `to_value` / `from_value`, errors
  with paths such as `items[3].title: expected string, got 5`, `DecodeOptions` for missing and
  unknown fields); fuzz target `json`.
- `json::Value::get<float>()` is empty for numbers beyond the range of `float` (the conversion
  was undefined behaviour).
- `degitx::core`: `utf16.hpp` (`utf8_to_utf16`, `utf16_to_utf8` — strict, with the offset of the
  first invalid unit — and `utf16_to_utf8_lossy`).
- `degitx::sys` (new component): `last_os_error`, `File` / `OpenMode`, `read_file` (with a size
  limit), `write_file`, `write_file_atomic` (temp + sync + rename + directory sync, permissions
  kept), `rename_file`, `remove_file`, `MappedFile`, `get_env`, `secure_random` /
  `secure_random_u64`, `process_id`, `executable_path`, `set_current_thread_name`,
  `current_thread_id`. Paths are UTF-8 on every platform.
- `degitx::sys`: `create_directories`, `DynamicLibrary`, `app_dir` / `AppDir` and `temp_dir`
  (Windows known folders, XDG and systemd directories on Linux, `~/Library` on Apple),
  `cpu_info()` (vendor, brand, ISA features with OS support checked, cores with hybrid
  performance / efficiency classes, caches), `set_current_thread_affinity`, `current_cpu`.
- `degitx::log` (new component, ADR 0004): categories (`DEGITX_LOG_CATEGORY`) with atomic
  levels set by a hierarchical specification (`set_levels("info,net=debug")`),
  `DEGITX_LOG_{TRACE,DEBUG,INFO,WARN,ERROR}` with compile-time removal (`DEGITX_LOG_MIN_LEVEL`),
  sinks (`Sink`, `add_sink`, `remove_sink`, `clear_sinks`, `flush`), escaped one-line layout
  (`append_line`), asynchronous delivery (`AsyncLogging`, `dropped_records`), `assert_handler`,
  and `console_sink`, `file_sink` (size rotation), `logcat_sink`, `os_log_sink`,
  `debug_output_sink`. Fuzz target `log`.
- `degitx::metrics` (new component, ADR 0005): `Counter`, `Gauge`, `Histogram` (fixed
  buckets, `kDefaultBuckets`, `linear_buckets`, `exponential_buckets`), `Registry` with label
  families (`Family<T>::with`) and the process-wide `default_registry()`, `write_prometheus`
  (text format 0.0.4, `kPrometheusContentType`) and `write_json`. Fuzz target `metrics`.
- `degitx::async` (new component, stage 4a, ADR 0006): `EventLoop` with epoll, kqueue, AFD (Windows)
  and poll backends — level-triggered everywhere, events by registration token, `Watch`
  (`set_interest`, `Interest`, `IoEvents`), `Timer` (indexed 4-ary heap, `reset`, `cancel`),
  `post` with coalesced wake-ups, `defer`, `run` / `run_once` / `stop`; `Clock`, `steady_clock()`,
  `ManualClock`; `ThreadPool` (`parallel_for`, FIFO `submit`); `SocketHandle`.
- `degitx::async` coroutines (stage 4b, ADR 0007): `Task<T>`, `sync_wait`, `current_loop`,
  `current_stop_token`, `yield`, `resume_on`; `StopSource` / `StopToken` / `StopCallback`
  (loop-thread cancellation); `TaskScope`; `sleep_for`, `sleep_until`, `with_timeout`,
  `with_deadline`; `when_all`, `when_any`; `Event`, `Semaphore`, `Mutex`; `Channel<T>`
  (cross-thread); `offload`; `Readiness` (socket waits for tasks); `EventLoop::current()`.
- `DEGITX_ASSERT` / `DEGITX_CHECK` no longer force-inline their condition helper, so they compile
  inside coroutines under MSVC `/fsanitize=address` (C4714). No behaviour change.
- Internal: `Immortal` moved from `log/detail` to `core/detail/immortal.hpp`
  (`degitx::detail::Immortal`).
- Tests: the shared `TempDir` helper moved from `tests/sys/` to `tests/support/temp_dir.hpp`.
- Fix: `std::formatter<Error>` / `std::formatter<Errc>` now accept any format context, so
  `std::format("{}", error)` compiles with the libc++ of NDK r28.
