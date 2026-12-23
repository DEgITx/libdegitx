# 0022. Shared containers and estimators: Swiss-layout HashMap, SlotMap, BitSet, IntervalSet, TypeId, LRU and expiry, windowed estimators

Status: Accepted
Date: 2026-12-18

## Context
dx (the engine) and librats each carry their own copies of a handful of data structures that
common did not offer:
- a hash table (dx `hash_map`, a simplified Swiss table);
- generational handles (dx `rhi/handle`);
- bit sets (dx `bit_set`, librats `bittorrent/bitfield`);
- interval sets (librats `RangeSet` in `udp_streams.h` and `AckRanges` in `udp_wire.h`, and dx
  `range_allocator` for free ranges);
- type identity without RTTI (dx `reflect/type_id`). librats uses `std::type_index`, that is
  RTTI, for its event bus and service registry.

Beyond that, librats hand-writes EWMAs and BBR's windowed max/min filter. Its 116 uses of
`std::unordered_map` include tables that expire entries by hand (cooldowns, recent dials, a DoS
blocker). Stage 9 of common (`bus`) needs a type key.

ARCHITECTURE §6.3 allows our own containers only where they demonstrably win, each with a
benchmark against the `std` alternative. PLAN appendix B took dx's `HashMap` only "if `std`
loses in benchmarks". This ADR records the measurements and the designs.

## Decision
All of these are header-only templates in `core`, with no new dependency. For each, the
reference code was rewritten, not copied; known defects of the references (PLAN appendix A)
are regression tests.

- **`HashMap<K, V>` / `HashSet<K>`** (`hash_map.hpp`, `hash_set.hpp`, `detail/hash_table.hpp`):
  - Open addressing with one control byte per slot (empty, deleted, or 7 bits of the hash) in
    groups of 16 that are compared at once: SSE2 on x86, NEON on AArch64 (a
    shift-right-narrow gives 4 bits per slot in place of a movemask), SWAR on two 64-bit
    words elsewhere.
  - Triangular probing over power-of-two groups. A lookup stops at the first group with an
    empty slot.
  - Erase leaves an empty slot when its group already had one, else a tombstone. Inserts that
    reach 7/8 of the slots, tombstones included, rebuild the table at the same size when most
    used slots are tombstones, else at double the size.
  - One allocation per table, with a sentinel group after the control bytes, so iteration
    scans a group at a time. An empty table allocates nothing.
  - API: `std::unordered_map`-like, without buckets, allocators and node handles.
    `erase(iterator)` returns `void`; `erase_if(map, pred)` exists. `emplace(k, args...)` is
    `try_emplace`, and `get(key)` returns a pointer or null instead of `at()` throwing.
    Heterogeneous `find`/`erase`/`try_emplace`/`operator[]` work when the hasher and the
    equality are transparent, which the defaults are for strings.
  - Fixes over dx: heterogeneous lookup; no rebuild when emplacing a present key; the new
    element is built before a rebuild moves the others, so arguments that refer to elements
    stay valid; strong exception guarantee on growth.
  - A rebuild moves `pair<const K, V>` from the `const_cast` key, the way node-handle
    `key()` does, so `std::string` keys are never copied (tested: zero copies over 1000
    inserts).
  - A hasher that declares `is_avalanching` is used as is; all `degitx::Hash` specializations
    now do. Any other hasher is mixed with `hash_mix` first, because `std::hash<int>` in
    libstdc++ is the identity.
  - On MSVC the group mask is scanned with `_BitScanForward`. `std::countr_zero` checks
    `__isa_available` on every call, and that alone made a lookup that hits 2.4x slower
    (8.0 → 3.4 ns, 1000 keys).
  - Other MSVC code-generation traps in the lookup, each found in the assembly and measured:
    - `/GS` put a stack cookie on the lookup (a store, a load and a call to
      `__security_check_cookie` on every call), because of the range-for over the match mask
      next to a `Group`, though no array is involved. The lookups are `__declspec(safebuffers)`.
      The range-for itself is kept: written as a plain loop it gets no cookie, but MSVC then
      compiles string lookups in a large table 30% slower.
    - MSVC does not inline a `safebuffers` function by itself, and an out-of-line lookup costs
      about 25% in a small table, so `find_slot()` and `find()` are forced inline.
    - `slot ? iterator_at(slot) : end()` was merged through a stack temporary, written as two
      8-byte stores and read back as one 16-byte load. That store-forwarding stall tripled the
      cost of a hit, so `find()` builds one iterator from an index.
    - A found slot is known to be full, so the iterator no longer re-checks its control byte.
  - Together these took a hit in a 1000-key table from 3.40 to 2.60 ns and a miss from 3.10 to
    2.12 ns. In a 1 000 000-key table a hit went from 32.4 to 23.5 ns and a miss from 3.29 to
    2.30 ns, and string lookups got 5–13% faster.
- **`SlotMap<T, Tag>`** (`slot_map.hpp`; allocator, one block and `try_emplace` since ADR 0029):
  - Keys are `SlotKey<Tag>`: a 32-bit index and a 32-bit generation, 8 bytes, and
    `to_bits()`/`from_bits()` for C APIs.
  - Odd generations are live, even ones are free, and 0 is never live, so a null key matches
    nothing.
  - Erase bumps the generation, so a stale key stops matching even after the slot is reused.
    A slot whose generation would wrap is retired rather than reused.
  - Objects never move on erase; growth moves them with the strong guarantee. Iteration skips
    free slots, and the iterator has `key()`.
  - A separate tag per map gives its keys their own type.
- **`BitSet`** (`bit_set.hpp`):
  - Size chosen at run time, 64-bit words, and unused bits of the last word always zero.
    `count`, `all`, `find_next`, `find_next_unset` and `for_each_set` go a word at a time.
  - Set operations (`&`, `|`, `^`, `subtract`, `intersects`, `is_subset_of`) require equal
    sizes, which is checked.
  - The wire form is `BitOrder::msb_first` (BitTorrent's `bitfield`, BEP 3) or `lsb_first`.
    `from_bytes` is strict: the byte count must match and spare bits must be zero. Fuzz
    target `bit_set`.
  - No fixed-size variant: `std::bitset` covers that. (Since ADR 0027 there is `FixedBitSet`.)
- **`IntervalSet<T>`** (`interval_set.hpp`):
  - Disjoint half-open intervals in a sorted vector, merged on insert when they overlap or
    touch. `insert`/`erase` return how much of the range was added or removed.
  - Queries: `contains` (value or range), `intersects`, `find`, `first_missing`,
    `for_each_gap`/`gaps`, and `covered()` in O(1).
- **`TypeId`, `type_name<T>()`, `type_id<T>()`** (`type_id.hpp`):
  - The name comes from `__PRETTY_FUNCTION__` / `__FUNCSIG__`, normalized at compile time:
    MSVC's `class`/`struct`/`enum`/`union` keywords are dropped, integer types are respelled
    the way Clang prints them (GCC's `long long unsigned int` and MSVC's `__int64`), and
    spaces next to punctuation are removed. The id is `hash_bytes` of that name.
  - GCC 14, Clang 19 and MSVC 19.44 produce the same names for ordinary types (checked).
  - It is an in-process key, not a persistence format: types themselves differ between
    platforms (`std::uint64_t`), and standard-library internals show in names.
  - Same-named types (anonymous namespaces in different translation units, local classes)
    collide. This is documented.
- **`LruCache<K, V>`** (`lru_cache.hpp`):
  - Entries live in one vector linked by indices, with no allocation per node, and a
    `HashMap` from key to index finds them.
  - `get` promotes an entry, `peek` does not, and `put` evicts the least recently used.
    `pop_lru`, `lru_key`/`mru_key`, `for_each` (most recent first) and `set_capacity`.
  - The key is stored twice.
- **`ExpiringMap<K, V, Time>`** (`expiring_map.hpp`):
  - A `HashMap` of entries with a deadline, plus a min-heap of (deadline, key) with lazy
    invalidation. The heap is rebuilt when stale items outnumber live entries.
  - `find(key, now)` treats expired entries as absent. `expire(now[, on_expired])` removes
    them; `next_expiry()` gives the time to arm a timer.
  - Time is passed in, never read from a clock.
- **`Ewma`, `WindowedFilter` / `WindowedMax` / `WindowedMin`, `RateMeter`** (`ewma.hpp`,
  `windowed_filter.hpp`, `rate_meter.hpp`):
  - `Ewma` takes a weight in (0, 1], and its first sample is taken as is.
  - The windowed filter is Kathleen Nichols' algorithm (three estimates, O(1)), written from
    its published description, not from Linux's `win_minmax.c`, which is GPL. Time is a
    time point or a round counter.
  - `RateMeter` counts amounts in time buckets over a window, falls to zero after a quiet
    window, and avoids an infinite rate at start-up.
  - These go in `core`, not `metrics`: librats needs them without the registry.

Measured on Windows x64 (MSVC 19.44, release, AMD Ryzen AI 9 HX 370; ns per operation unless
noted; median of 9 runs). The process is pinned to one logical CPU (`start /affinity 0x4`).
The CPU has two kinds of core, and an unpinned run of the same binary varied by up to 60%
depending on where it landed. `std` uses the same `degitx::Hash`, so the table is what differs:

| Benchmark | `std` | ours |
|---|---|---|
| insert 1000 `uint64` keys (whole map) | 32.4 µs | 13.5 µs |
| insert 100 000 `uint64` keys | 6.77 ms | 1.83 ms |
| lookup hit, 1000 keys (in cache) | 1.60 | 2.60 |
| lookup hit, 1 000 000 keys | 33.3 | 23.5 |
| lookup miss, 1000 / 1 000 000 keys | 1.24 / 2.52 | 2.12 / 2.30 |
| churn (erase + insert), 1000 / 30 000 live | 38.2 / 47.8 | 19.2 / 9.68 |
| iterate 100 000 elements | 753 µs | 76.7 µs |
| insert 10 000 URL-like string keys | 1.25 ms | 0.88 ms |
| string lookup hit, 1000 / 100 000 keys | 21.5 / 141 | 21.2 / 115 |
| string lookup miss, 100 000 keys | 21.4 | 17.5 |
| set: insert + contains, 10 000 keys | 433 µs | 124 µs |

The other structures were measured earlier, unpinned (median of three runs). A pinned rerun
of the `SlotMap` rows agreed within 5%:

| Benchmark | without | with |
|---|---|---|
| id lookup, 1000 / 100 000 objects: `unordered_map<uint64>` vs `SlotMap` | 1.74 / 8.16 | 0.75 / 1.49 |
| erase + insert, 1000 live: `unordered_map` vs `SlotMap` | 39.4 | 4.30 |
| count 100 000 bits: `vector<bool>` vs `BitSet` | 818 | 423 |
| visit set bits, 1% of 100 000: `vector<bool>` vs `BitSet` | 41 267 | 690 |
| reassemble 10 000 reordered chunks: `std::map` of ranges vs `IntervalSet` | 368 µs | 26.7 µs |

`BitSet` writes and reads the wire form at 6.2 and 6.7 GiB/s. `LruCache` get-or-put is 25.5 ns
with about half the keys fitting; `ExpiringMap` insert plus periodic expire is 42.6 ns;
`RateMeter::add` is 2.7 ns and `WindowedMax::update` 2.6 ns.

## Consequences
- (Corrected by ADR 0026: the loss below is that of a benchmark that repeats one order of keys.)
  The hash table wins everywhere except integer lookups in small tables that sit in cache.
  There, MSVC's `std::unordered_map` gets by with fewer instructions (hash, bucket, one node),
  and our table is about 1 ns slower per lookup (2.6 vs 1.6 ns for a hit, 2.1 vs 1.2 for a
  miss). That is the cost of loading and comparing a group of control bytes.
  - In large tables a hit is 1.4x faster and a miss 10% faster.
  - String lookups are at parity or faster.
  - Inserts, churn and iteration are 1.4–10x faster, with one allocation per table instead of
    one per element.
  - `std::unordered_map` stays the default where node stability is needed (pointers into
    elements across inserts).
- The lookup's speed on MSVC depends on code generation more than on the algorithm (see the
  traps above). A change to `find_slot()` or `find()` needs the benchmark before and after,
  pinned to one CPU, and a look at the assembly for a `__security_check_cookie` call.
- The table above is MSVC on x86. Clang on AArch64 (Android, `android-arm64-release`, libc++,
  Snapdragon 732G, pinned to a Cortex-A76 core with `taskset 80`, median of 5) first ran the
  SWAR group, which lost every integer hit to `std`: 14.6 vs 8.2 ns in a 1000-key table, 155
  vs 106 ns in a 1 000 000-key one. Each lookup ran twice the instructions (two multiplies to
  pack the mask), so fewer misses overlapped. A NEON group fixed that:

  | Benchmark (AArch64) | `std` | SWAR | NEON |
  |---|---|---|---|
  | insert 1000 / 100 000 `uint64` keys | 157 µs / 38.2 ms | 49.8 µs / 6.98 ms | 33.6 µs / 5.40 ms |
  | lookup hit, 1000 / 1 000 000 keys | 8.19 / 106 | 14.6 / 155 | 7.64 / 81.7 |
  | lookup hit in shuffled order, 1 000 000 keys | 138 | 158 | 83.8 |
  | lookup miss, 1000 / 1 000 000 keys | 23.7 / 72.0 | 15.5 / 22.1 | 5.58 / 8.67 |
  | churn, 1000 / 30 000 live | 129 / 229 | 68.3 / 64.6 | 47.1 / 47.2 |
  | iterate 100 000 elements | 5.16 ms | 252 µs | 221 µs |
  | string lookup hit, 1000 / 100 000 keys | 56.9 / 318 | 51.4 / 188 | 48.1 / 185 |
  | string lookup miss, 100 000 keys | 95.6 | 48.4 | 41.2 |
  | set: insert + contains, 10 000 keys | 2.10 ms | 676 µs | 437 µs |

  libc++ sizes its buckets to primes, so `std` divides on every lookup. That is why its
  misses are slow there, and also on Apple platforms. The shuffled-order row exists
  because the plain hit benchmark looks keys up in insertion order, the order of `std`'s
  nodes in memory, which the prefetcher rewards (on x86, 1 000 000 keys: 23.3 ns in order,
  30.9 shuffled; ours 14.4 / 15.0). SWAR remains for 32-bit ARM and other targets without
  SSE2 or AArch64 NEON.
- GCC on Linux x86 (GCC 15.2, libstdc++, `linux-gcc-release`, Intel Core Ultra 7 265KF in a
  VirtualBox guest, pinned with `taskset -c 3`, median of 5, CV under 1%) runs the same SSE2
  group, and the table wins every row, the small in-cache lookups included:

  | Benchmark (GCC, x86-64) | `std` | ours |
  |---|---|---|
  | insert 1000 / 100 000 `uint64` keys | 23.6 µs / 5.69 ms | 14.3 µs / 1.25 ms |
  | lookup hit, 1000 / 1 000 000 keys | 3.37 / 26.7 | 1.97 / 14.3 |
  | lookup hit in shuffled order, 1000 / 1 000 000 keys | 3.39 / 32.5 | 1.83 / 13.7 |
  | lookup miss, 1000 / 1 000 000 keys | 4.35 / 8.27 | 1.42 / 1.70 |
  | churn, 1000 / 30 000 live | 35.5 / 39.1 | 18.2 / 7.76 |
  | iterate 100 000 elements | 596 µs | 85.6 µs |
  | insert 10 000 URL-like string keys | 819 µs | 498 µs |
  | string lookup hit, 1000 / 100 000 keys | 12.6 / 30.3 | 8.14 / 15.2 |
  | string lookup miss, 100 000 keys | 14.6 | 5.78 |
  | set: insert + contains, 10 000 keys | 496 µs | 134 µs |

  libstdc++ also sizes its buckets to primes and takes the hash modulo the bucket count on
  every lookup, which is likely why the 1 ns that MSVC's `std` gains in small tables does
  not appear here. The host is virtualized, so the absolute times are approximate; the
  ratios are what to compare.
- Follow-ups:
  - `EventLoop`'s registration table (slot plus generation) can move onto `SlotMap`.
  - librats replaces `Bitfield`, `RangeSet`, its hand-written EWMAs and BBR filters, and its
  expiring maps (stage 13).
  - A true in-place rehash (rather than rebuilding into a new block of the same size) would
    remove the occasional allocation under steady churn; not needed yet. Done in ADR 0026.
- Breaking: none. `degitx::Hash` specializations gained `is_avalanching`, which is additive.
