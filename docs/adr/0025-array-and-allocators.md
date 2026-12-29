# 0025. One growable array, allocators that move with the container, no hidden allocations

Status: Accepted
Date: 2026-12-23

## Context
The game engine (dx) moves its base layer onto libdegitx. Its rules are stricter than those of the
consumers so far:
- a frame does not touch the heap, and CI checks it. Containers are reserved up front and reused;
- every allocation has an owner: memory comes from an allocator chosen at run time (a subsystem's
  tag with a budget, an arena), not from the global heap;
- a copy of a container is an allocation nobody asked for, so the engine's array cannot be copied
  implicitly.

`SmallVector<T, N>` meets none of them: it required N > 0, had no allocator and was copyable.
ARCHITECTURE §6.3 went further and ruled allocator parameters out for our own containers, and
admitted a container of our own only where it beats `std` in a benchmark. A second array beside
`SmallVector` would have been two copies of the same code.

## Decision
1. **One array: `Array<T, N = 0, Alloc = std::allocator<T>>`** (`array.hpp`), grown out of
   `SmallVector`, which is gone. N elements live inside the object; with N = 0 it is three
   pointers, like `std::vector`. The name is the engine's; it is not `std::array`.
2. **No implicit copies.** The copy operations are deleted; `clone()` copies and `assign()`
   replaces the contents.
3. **No allocation without growth.** While `size() <= capacity()`, only `reserve()`,
   `shrink_to_fit()` and `clone()` may touch the allocator. This is part of the contract, with a
   test, and the containers that get an allocator next (`HashMap`, the queues) make the same promise.
4. **The allocator is a template parameter**, so whoever does not need one pays nothing, not even
   a pointer. It supplies memory only.
5. **`PmrAllocator<T>`** (`pmr_allocator.hpp`) binds a container to a
   `std::pmr::memory_resource` at run time, which is what our arenas already are.
   `std::pmr::polymorphic_allocator` stays behind when its container is moved, so a move between
   resources copies elements one by one and allocates; `PmrAllocator` travels with the memory.
   `Array` rejects allocators that would make a move copy.
6. **No macro changes a layout.** A build flag that switched containers to another allocator would
   give one type two layouts in a program whose parts were built differently (dxdemon and librats
   share one libdegitx). Policies are template parameters.
7. **When a primitive of our own is justified.** Any one of these is enough:
   - it is measurably faster or smaller than the `std` alternative;
   - it does what `std` does not: an allocator that moves, a promise not to allocate, the same
     behaviour on every platform;
   - it makes the code of its users clearly simpler.

   The benchmark against `std` stays mandatory, as a published number and not as a gate: a small
   loss is acceptable when the ADR or the header says what it buys.

8. **Growth moves and destroys in one pass** (`detail::relocate`; `memcpy` for trivially copyable
   types) when moving cannot throw. `SmallVector` moved all elements and then destroyed them.

Measured on Windows x64 (MSVC 19.44, release, Intel Core Ultra 7 265KF, pinned to one efficiency core,
whole operation, with the growth described below; the times of the large blocks, 100 000 elements and
the matrices, vary by half from run to run with the state of the heap, for both types alike):

| Benchmark | `std::vector` | `Array` |
|---|---|---|
| grow to 8 / 1000 / 100 000 `uint64` | 172 ns / 1.40 µs / 489 µs | 31 ns / 0.68 µs / 304 µs |
| grow to 1000 64-byte matrices | 4.86 µs | 2.94 µs |
| grow to 1000 `unique_ptr` | 3.24 µs | 1.47 µs |
| refill 1000 `uint64` within capacity | 446 ns | 371 ns; from a resource 371 ns |
| 16 `int` with N = 16 | 256 ns | 5.7 ns |

GCC 14 (MinGW, -O2, best of 9, ns per element): 0.68 against 0.71 for 1000 `uint64`, 3.3 against
3.2 for 100 000, 1.2 against 1.3 for `unique_ptr`. Growing past N = 16 to 1000 `int` went from 919
to 736 ns against `SmallVector`; JSON and bencode, which keep their stacks in `Array`, are within
±3% of before. Against dx's own array `Array` is level or faster, except that filling reserved room
with 64-byte matrices is 14% slower under MSVC (as fast as `std::vector` there).

**Growth without references.** `emplace_back` used to pass its arguments by reference to a function
that is not inlined and builds the element in the new block. The argument then has to live in
memory, and compilers read data, size and capacity back after every element. Elements that cannot
throw are now built in the caller, between two calls that know nothing of them: one allocates, one
moves the old elements. Order and guarantees are the same. Per `uint64`, 1000 pushed into an empty
array, on a performance core: MSVC 0.89 to 0.69 ns (dx 0.72), GCC 0.68 to 0.42, Clang 0.88 to 0.68;
with dx's counting allocator behind a `memory_resource` 1.20 to 0.98 (dx 0.98). Vertices pushed from
six places of a function: 1.16 to 0.75 (dx 0.75).

**Growth without `this`.** Those two calls got the array itself at first. An array whose address
goes to a function that is not inlined has to live in memory, and Clang then loads and stores the size
for every element. The desktop CPU above hides that; an ARM core does not, least of all when size and
capacity, loaded together, lie across a 16-byte boundary: 6.5 ns per element. The calls now get data,
size and capacity by value. Android phone (Snapdragon 732G, NDK r30, arm64), whole operation:

| Cortex-A76 (performance core) | `std::vector` | `Array` before | `Array` |
|---|---|---|---|
| grow to 8 / 1000 `uint64` | 182 ns / 1.55 µs | 57 ns / 6.52 µs | 48 ns / 1.47 µs |
| grow to 100 000 `uint64` | 687 µs | 1198 µs | 675 µs |
| grow to 1000 64-byte matrices | 4.8 µs | 6.8 µs | 4.8 µs |
| grow to 1000 `unique_ptr` | 2.5 µs | 6.1 µs | 3.5 µs |
| refill 1000 `uint64` within capacity | 882 ns | 2321 ns | 888 ns |
| 16 `int` with N = 16 | 228 ns | 70 ns | 16 ns |

On its efficiency core (Cortex-A55) growing to 1000 `uint64` went from 8.2 to 5.3 µs (`std::vector`
4.5) and 16 `int` from 91 to 44 ns (892). In 32-bit code on the A76: 5.8 to 2.2 µs (1.9), and a
refill 2.8 to 2.4 µs (1.5). JSON and bencode stayed within 2%.

Each of the two functions works out the new capacity for itself. Returning it from the first and
handing it to the second is less work, but it costs the caller registers, also where the array hardly
ever grows: the bencode decoder was 6 to 14% slower on ARM that way.

**Forced inlining under MSVC.** The growth path is now code of the caller, and MSVC weighs it when it
decides whether to inline `emplace_back`. In a loop with some work of its own (a tree walk whose
callback pushes what it finds) it stopped doing so: the element went through memory into a call, 1 ns
for each. `emplace_back` is therefore forced inline under MSVC, except with ASan (C4714 in
coroutines). dx, 10 400 entities found in a tree: 170 to 162 µs, of which the walk itself is 160.
So is `push_back`: with link-time code generation MSVC put `emplace_back` into it and then called
`push_back`, at the same 1 ns. dx again, 14 200 entities out of 65 536: 228 to 218 µs, for 0.2% of the
program's size.
Making the growth path smaller instead cost more elsewhere: filling an array that is a member of an
object went from 0.40 to 0.58 ns per element, under MSVC when both paths ended in the same code, with
GCC and Clang when the growth was a single function that gets `this`.
Programs of dx are 2.5% larger than with its own array, whose growth was one call.

On Windows the times per `uint64` above did not change. Two loops got slower there: 16 `int` with
N = 16 with clang-cl, 5.1 to 6.4 ns (`std::vector` 164), and a refill with MSVC on an efficiency
core, 0.30 to 0.37 ns per element (0.45).

## Consequences
- Consumers write `Array<T, N>` for `SmallVector<T, N>` and `clone()` where they copied. librats and
  dxdemon did not use `SmallVector`.
- Types that hold an `Array` are move-only: `json::Writer`, `json::Decoder`, `bencode::Writer`.
- `degitx::json::Array` (the DOM's array) hides `degitx::Array` inside `degitx::json`: write
  `degitx::Array` there.
- `reserve(n)` allocates exactly n, like `std::vector`: growing by `reserve(size() + k)` in a loop is
  quadratic. `append` grows geometrically.
- Moving from an array takes its resource along, which must outlive the array it moved into.
- On ARM, growing an array of `unique_ptr` takes 1.4 to 1.6 times as long as with `std::vector`: the
  elements are moved and destroyed one by one, not copied as a block.
- Next: an allocator for `HashMap` with a rebuild in place, then the queues (PLAN stage 15).

