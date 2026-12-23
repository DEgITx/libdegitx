# 0026. Hash tables that stop allocating: rebuild in place, an allocator, no implicit copies

Status: Accepted
Date: 2026-12-23

## Context
The game engine (dx) replaces its hash table with `HashMap` (PLAN stage 15b). ADR 0025 gave `Array`
the rules that move needs, and the table of ADR 0022 broke all of them:
- a table whose keys come and go fills up with tombstones, and cleaning them out took a new block of
  the same size. A map that never grows still went to the heap every few thousand inserts, at a
  moment nobody chose. dx's own table does the same, far more often;
- it took memory from `operator new` only;
- it was copyable by accident.

ADR 0022 also concluded that `std::unordered_map` is faster for integer keys in small tables, and an
early comparison said the same of dx's table (3.1 against 4.8 ns with 1000 keys). That had to be
understood before changing the lookup.

## Decision
1. **Rebuild in place.** When the load limit is reached and at most 25/32 of the slots hold
   elements, the tombstones are cleaned out inside the block. Elements are marked "not placed yet", then each
   goes to the first slot on its probe sequence that is free or not placed yet, changing places with
   the element there if need be. Every step places one element for good, so it costs one hash and at
   most one swap per element.
   - The new element is built first, in the empty slot its probe found, because its arguments may
     refer to elements that are about to move. The table is one slot over its limit for that moment;
     an eighth of the slots is empty, so lookups still end.
   - An insert returns its element, so the rebuild follows it through both ends of every exchange.
     It is not enough to follow it from the slot it leaves. The group of the new element was never
     full, and it is tempting to conclude that nothing can move into it; but an element that loses
     its place in a full group goes on to groups it never probed before, and that can be this one.
     The first version assumed otherwise and now and then returned another element, so that
     `map[key] = value` wrote to the wrong key.
   - A rebuild in place cannot be undone, so it needs noexcept moves and a noexcept hasher. Other
     element types keep the rebuild through a new block and the strong guarantee.
2. **`reserve(n)` is a promise**: while `size()` stays within n, no sequence of inserts and erases
   allocates. For that `reserve` puts n under the 25/32 limit instead of 7/8, so n between the two
   takes a table twice the size. A rebuild then frees at least 3/32 of the slots, which bounds its
   cost per insert; with 7/8 a full table could rebuild itself on every insert.
3. **An allocator parameter** with the rules of ADR 0025: `std::allocator` by default, which takes
   no room, `PmrAllocator` for a memory resource, and it travels with the memory on move and swap.
4. **No implicit copies**: `clone()` and `clone(allocator)`.
5. **The lookup stays as it is.** The small-table loss was the benchmark's: it looked up the same
   1000 keys in the same order again and again, and the CPU learned the branches of every probe. A
   table with a branch per slot (dx) or per node (`std`) gains most from that. In an order that does
   not repeat ours is twice as fast as `std` with 1000 keys; `std` keeps an edge of 1 ns only with a
   dozen. `BM_IntLookupHitRandom` measures that now.

Measured on Windows x64 (MSVC 19.44, `/O2`, Intel Core Ultra 7 265KF, pinned to one efficiency core, `uint64`
keys and values unless noted).

Lookup that hits, ns:

| Keys | order | `std::unordered_map` | `HashMap` |
|---|---|---|---|
| 1000 | repeats | 2.4 | 3.8 |
| 14 | random | 2.1 | 3.0 |
| 1000 | random | 6.9 | 3.4 |
| 100 000 | random | 8.2 | 4.7 |

Against dx's table, random order, ns:

| Keys | hit: dx / ours | miss: dx / ours | hit, each lookup waiting for the last: dx / ours |
|---|---|---|---|
| 14 | 9.7 / 4.0 | 13.4 / 2.9 | 11.5 / 11.5 |
| 200 | 8.4 / 3.9 | 13.1 / 3.4 | 11.1 / 11.6 |
| 1000 | 5.0 / 3.6 | 9.5 / 2.6 | 8.8 / 11.8 |
| 1700 | 9.8 / 4.1 | 17.1 / 7.0 | 12.6 / 12.3 |
| 100 000 | 9.9 / 4.8 | 16.4 / 4.1 | 15.4 / 18.1 |

Erase the oldest and insert a new key at a constant size, after `reserve(size)`; allocations in the
6.5 million replacements of the run:

| Size | ns: dx / ours | allocations: dx / ours | longest replacement, µs: dx / ours | slots: dx / ours |
|---|---|---|---|---|
| 14 | 38.8 / 18.4 | 467 100 / 0 | 1.3 / 1.5 | 32 / 16 |
| 100 | 35.9 / 40.1 | 52 244 / 0 | 1.9 / 1.8 | 256 / 128 |
| 800 | 35.8 / 44.1 | 6538 / 0 | 10.1 / 7.5 | 2048 / 1024 |
| 10 000 | 33.5 / 31.7 | 332 / 0 | 105 / 68 | 32768 / 16384 |
| 100 000 | 44.2 / 45.8 | 50 / 0 | 1271 / 737 | 262144 / 131072 |

A rebuild at 3/4 of the slots, µs, through a new block and in place:

| Elements | `uint64` values | 64-byte values |
|---|---|---|
| 768 | 5.6 / 5.4 | 7.4 / 5.5 |
| 12 288 | 89 / 87 | 209 / 89 |
| 98 304 | 898 / 701 | 1543 / 744 |

On ARM the table uses the NEON group of ADR 0022. Android phone (Snapdragon 732G, NDK r30, arm64),
`uint64` keys and values, ns, `std::unordered_map` / `HashMap`:

| | Cortex-A76 | Cortex-A55 |
|---|---|---|
| hit, random order, 14 keys | 12.4 / 7.0 | 32 / 31 |
| hit, random order, 1000 keys | 14.8 / 7.4 | 35 / 32 |
| hit, random order, 100 000 keys | 94 / 35 | 449 / 155 |
| hit, each lookup waiting for the last, 1000 keys | 20.8 / 15.3 | 33 / 26 |
| miss, 1000 keys | 24.0 / 5.4 | 47 / 25 |
| replace a key, 768 keys | 140 / 63 | 392 / 151 |
| replace a key, 12 288 keys | 188 / 64 | 530 / 186 |
| replace a key, 30 000 keys | 227 / 41 | 913 / 242 |

768 and 12 288 keys fill 3/4 of the slots, where rebuilds are most frequent. Through a new block, as
before, a replacement there took 64 and 73 ns on the A76, 153 and 258 on the A55.

## Consequences
- Breaking: `HashMap`, `HashSet`, `LruCache` and `ExpiringMap` are move-only.
- `reserve(n)` with n between 25/32 and 7/8 of a power of two takes twice the memory it did.
- Pointers and iterators to elements were never safe across an insert that rebuilds, and that can
  happen below the reserved size, as before. `reserve` saves allocations, not addresses.
- In a chain where each lookup waits for the last, dx's table is up to 3 ns faster while it is no
  more than a third full (it takes twice the slots): it has no group of control bytes to load and
  compare, and the CPU guesses the slot. Fuller, they are level. On a performance core, 1000 keys:
  6.6 against 9.1 ns; 1700 keys: 9.7 against 8.9. This is the price of comparing 16 slots at once:
  with a hash that costs nothing it would still be 6.9. A cheaper hash for integers was tried and
  rejected. One multiplication folded to 64 bits saves 0.5 ns, but keys in steps of 4096 (aligned
  addresses, packed handles) then visit twice the groups; the mixers that spread such keys as well
  as `hash_mix` cost as much as it does.
- `get()` takes the address of the value where the key is found, and probes count in slots: a hit
  among 1000 keys went from 2.1 to 1.7 ns, the chain above from 9.5 to 9.1.
- Replacing an element costs up to a quarter more than in dx's table where ours has half the slots
  (100 to 800 elements above). Given the same slots ours is 19–28% faster (26.7 against 36.9 ns with
  100 elements, 29.2 against 36.0 with 800).
- `LruCache` and `ExpiringMap` take no allocator yet: nobody needs it.
- On ARM ours is ahead of `std` in every row above, also with a dozen keys. The tests, with those for
  the rebuild in place, pass on the phone in 64-bit and 32-bit code.
- Replaces two parts of ADR 0022: the follow-up "a true in-place rehash" and the conclusion about
  small tables.
