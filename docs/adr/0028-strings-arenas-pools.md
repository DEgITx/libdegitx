# 0028. A string with room inside, an arena over address space, pools and ranges

Status: Accepted
Date: 2026-12-23

## Context
The last pieces the engine dx needs from its base layer (PLAN stage 15e and 15f).

- dx has a string of its own, used about 650 times: 24 bytes, 22 characters inside. The names of
  assets, nodes and passes are 10 to 30 characters long. `std::string` holds 15 in 32 bytes with
  MSVC and GCC and 22 in 24 bytes with libc++; the rest go to the heap. dx's own string has two
  defects: appending a string to itself reads freed memory, and assigning a part of it to itself
  corrupts it.
- Its arenas (per frame, per thread, per subsystem) reserve address space and commit pages as they
  grow. `MonotonicArena` takes blocks from upstream and may need one more in any frame whose sizes
  come in another order.
- It has a pool of equal blocks, an array of pages, an allocator of ranges and two kinds of hash
  whose values are in files. ADR 0002 forbids storing ours.

## Decision
1. **`BasicString<Alloc>` / `String`**: 24 bytes, 23 characters inside, the same on every platform
   (32-bit too). The last byte is the unused capacity, so in a full inline string it is the
   terminating NUL.
   - Copied implicitly, unlike `Array`: most strings are short, and copying those is copying 24
     bytes. But not with an allocator that has state: the copy of an arena string would be in the
     same arena. Those say `clone()`.
   - Every argument may be a part of the string. The tests run random operations against
     `std::string`, with such arguments.
   - `std::string_view` converts explicitly, literals implicitly; there is no `find`, `substr` and
     so on, `view()` has them.
   - `std::string` stays the default of the library itself.
2. **`VirtualArena`**: a `memory_resource` over a reserved range. After its peak it never asks the
   system for memory again. `allocate()` is inlined where the type is known. Exhausted, it throws
   `std::bad_alloc` like `MonotonicArena`; `try_allocate()` returns null.
   - `ArenaScope` works with both arenas. `arena_array`, `arena_array_for_overwrite` and
     `arena_create` make arrays and objects without a container.
3. **`BlockPool`**: blocks of one size as a `memory_resource`, with a `reserve()`, which
   `std::pmr::unsynchronized_pool_resource` lacks. Requests that do not fit a block go to upstream.
4. **`OffsetAllocator`** on top of `IntervalSet`, which merges neighbours already. `IntervalSet` got
   an allocator, `reserve()` and `erase_front()`.
5. **`fnv1a_64`** for names stored in files: the algorithm is in the name and never changes.
6. Not taken over:
   - The array of pages: one user, and `Array<std::unique_ptr<T>>` gives stable addresses for the
     same single indirection.
   - dx's 128-bit content hash. Its two 64-bit lanes never mix within the blocks: one sees only the
     low half of each, so inputs that differ only there collide as easily as with 64 bits, and two
     such inputs with equal hashes were easy to construct. Contents are identified by
     `crypto::Sha256`, cut to 128 bits if need be: 5 GB/s with SHA instructions, 0.45 without.

## Measurements
Windows x64, MSVC 19.44, `/O2`, Intel Core Ultra 7 265KF, **pinned to a performance core**, ns.

| | dx | `String` | `std::string` |
|---|---|---|---|
| from a view, 12 / 22 / 60 characters | 4.7 / 2.7 / 59 | 1.4 / 1.6 / 22 | 2.8 / 22 / 21 |
| copy, 12 / 22 / 60 | 4.5 / 2.2 / 58 | 0.6 / 0.6 / 21 | 0.7 / 20 / 20 |
| move | 1.3 | 0.7 | 1.2 |
| assign into memory it has, 12 / 22 / 60 | 4.8 / 3.2 / 3.9 | 1.0 / 1.4 / 1.8 | 2.0 / 1.6 / 2.0 |
| append a word to a long text | 3.3 | 0.9 | 1.2 |
| `push_back`, per character of a 12-character string | 2.8 | 1.0 | 4.1 |
| short pieces and characters in turn, each | 7.4 | 2.4 | 11.1 |
| `==`, 12 / 60 | 1.2 / 1.6 | 1.8 / 1.7 | 1.7 / 1.3 |
| a caption formatted in place | 145 | 104 | 97 |

The 60 characters of dx include its counters of tagged memory; `String` with the same allocator
takes 57 to 59.

The same operations with other compilers and on ARM (`bench/core/string_bench.cpp`), ns,
`String` / `std::string`. The phone has a Snapdragon 732G; its code is built with NDK r30 and libc++,
whose `std::string` has 22 characters inside, or 10 in 32-bit code.

| | MSVC | clang-cl | Cortex-A76 | Cortex-A55 | A76, 32-bit code |
|---|---|---|---|---|---|
| from a view, 12 characters | 1.3 / 3.4 | 1.1 / 2.4 | 7.0 / 7.4 | 19 / 26 | 12 / 35 |
| from a view, 22 | 1.7 / 22 | 1.4 / 21 | 6.9 / 8.8 | 20 / 29 | 12 / 57 |
| from a view, 60 | 22 / 22 | 22 / 21 | 49 / 42 | 190 / 176 | 70 / 59 |
| copy, 22 | 0.9 / 21 | 0.8 / 20 | 6.5 / 3.5 | 12 / 12 | 8.7 / 58 |
| move, 22 | 1.5 / 1.9 | 0.8 / 1.4 | 6.0 / 3.4 | 19 / 16 | 8.8 / 3.8 |
| assign into memory it has, 22 | 1.8 / 1.6 | 1.8 / 1.1 | 7.5 / 9.7 | 29 / 41 | 10 / 21 |
| append a word to a long text | 1.5 / 2.3 | 1.5 / 2.3 | 7.3 / 9.0 | 24 / 25 | 5.8 / 12 |
| append a literal to a long text | 0.8 / 0.4 | 0.4 / 0.4 | 5.9 / 4.1 | 20 / 11 | 3.9 / 6.2 |
| `push_back`, per character of 12 | 0.7 / 4.7 | 0.8 / 0.4 | 5.1 / 2.7 | 5.8 / 7.4 | 3.5 / 7.0 |
| short pieces and characters, each | 1.2 / 4.3 | 1.1 / 1.4 | 5.5 / 7.0 | 13 / 20 | 6.4 / 18 |
| `==`, 22 | 1.7 / 1.3 | 1.4 / 1.4 | 3.8 / 4.0 | 14 / 15 | 6.9 / 6.4 |
| a caption formatted in place | 124 / 105 | 107 / 93 | 481 / 405 | 1480 / 1330 | 664 / 567 |
| a caption formatted into a new string | 279 / 127 | 236 / 113 | 957 / 448 | 3150 / 1550 | 1390 / 612 |

| | dx | ours | `std` |
|---|---|---|---|
| arena, one allocation | 1.5 | 1.4, through `memory_resource` 1.4 | |
| pool, a block returned and taken | 1.9 | 1.9 | 9.4 (`unsynchronized_pool_resource`), 28 (heap) |
| range returned and taken, 100 / 1000 live | 38 / 105 | 45 / 92 | |

What it took to get there, for the next type of this kind:
- MSVC passes a `std::string_view` in memory, written in two halves. A function that copies it as a
  whole waits for the store buffer: 4 ns per string. Internal functions take a pointer and a size.
- Copying short text as two overlapping pieces costs the same 4 ns when the target is one place on
  the stack, again and again. The words are put together in registers and stored once.
- MSVC moves reads out of a branch to the end of a loop. In a loop of `push_back` it read the three
  words of the heap layout after every character, though the string was inline and a byte of each
  had just been written: 3 ns of waiting per character. The heap members are now read through
  `volatile`, which keeps the reads in their branch, and the growth function takes the character by
  value. Storing whole words instead was as fast, but made `pop_back` followed by `push_back` ten
  times slower.
- `alignof(std::max_align_t)` is 8 with MSVC, so a pool with that default passed ordinary 16-byte
  aligned requests to the heap, silently. The default is 16.

**The core matters.** This CPU has performance and efficiency cores, and the logical CPU 2 used for
ADR 0022 and 0025 to 0027 (`/affinity 0x4`) is an efficiency core. The comparisons with dx of those
ADRs were repeated on a performance core: times are about a quarter lower on both sides and every
conclusion holds (hash table hits 7.9 / 2.7 ns at 14 keys and 7.6 / 3.1 at 100 000, dx / ours;
replacing a key 33 / 17 at 14 and 30 / 36 at 400; an error climbing three levels 2.9 before and 2.5
after). Measure on both kinds.

## Consequences
- What `String` gains in speed over `std::string` comes mostly from the names of 16 to 23 characters
  that MSVC and GCC put on the heap. In 64-bit code with libc++ (Android, Apple) those are inside
  `std::string` too, and what is left is the same size and behaviour everywhere and the allocator. On
  the A76 it is slower at copying, moving and `push_back`, and faster at assigning and appending.
- Appending a word is faster than with `std::string`, but not when the compiler knows its length: it
  then turns the copy into one or two stores, and MSVC does so twice as well for its own string.
- Text formatted into a new `String` that does not fit inside is formatted twice, once to find out
  and once into the block: twice the time of `std::string`. Use `reserve()` first, or a
  `FixedString` (ADR 0030).
- Amends "no own string class" of ARCHITECTURE 6.4.
- Slower than dx: comparing short strings (0.5 ns), ranges among a hundred (7 ns).
- On an efficiency core, copying or making a short string in the same place on the stack over and
  over takes 5 ns, where `std::string` takes 1 for a copy and 4 to make one of 12 characters (dx: 5
  to 9): the tag is one byte of a word just written. Reading it as a word cures that and slows down
  `push_back` on a performance core, so it stays a byte.
- `VirtualArena` needs address space: on 32-bit targets, tens of megabytes at most.
- `OffsetAllocator` checks its input also in release builds: returning a range twice ends the
  process, where dx went on with a corrupted list.
