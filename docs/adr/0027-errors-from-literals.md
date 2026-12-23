# 0027. Errors from literals without the heap, queues with an allocator, a fixed-size bit set

Status: Accepted
Date: 2026-12-23

## Context
Three smaller pieces that the engine dx needs from its base layer (PLAN stage 15c and 15d).

- dx creates 361 of its 366 errors from a string literal, and its `Error` keeps the literal by
  pointer: free to make, and wrong for any other string, which dangles. Ours copied every
  description into a node on the heap (56 ns), literals included.
- dx's queues take their memory from the allocator of their subsystem. Ours used `std::allocator`.
- dx's component masks are bit sets of a size known at compile time. ADR 0022 left those to
  `std::bitset`, which cannot walk its set bits or test for a subset without a temporary.

## Decision
1. **`Error{code, "literal"}` keeps the pointer and does not allocate.** Such an error is a constant
   expression, like one without text.
   - What is a literal is decided by the type `StaticText`, whose constructor is `consteval`, as in
     `std::format_string`: it takes literals and `static constexpr` arrays, and a local
     `const char[]` does not compile (checked with MSVC, Clang and GCC). Every other string
     (`std::string`, `std::string_view`, `const char*`, `char[]`) is copied as before.
   - A function that passes a literal on takes a `StaticText`.
   - Rejected: an overload for `const char (&)[N]`, which takes local arrays too, and a separate
     factory function, which the common case would have to remember.
2. **`Error` stays at 16 bytes and got cheaper to move.** The code, the domain and the kind of text
   share one 32-bit word, and one pointer is either the literal or the chain. A move copies three
   fields and clears the pointer of the source, with no branch.
   - The first version held a flag of its own and a union. It took an error 7.7 ns to climb three
     levels under MSVC, against 4.5 before the change.
3. **`MpmcQueue<T, Alloc>` and `SpscQueue<T, Alloc>`**, with one allocation at construction. The
   queues do not move, so any allocator with plain pointers will do.
4. **`FixedBitSet<N>`**: inside the object, trivially copyable, `constexpr`. It shares its word
   operations with `BitSet` (`detail/bit_words.hpp`), so there is one implementation of each.

Measured on Windows x64 (MSVC 19.44, release, Intel Core Ultra 7 265KF, pinned to one efficiency core, ns):

| | before | now |
|---|---|---|
| error from a literal | 56.2 | 0.9 |
| error climbing three levels | 4.5 | 3.5 |
| adding context | 33.5 | 32.0 |
| copying an error with a chain | 8.1 | 8.2 |
| `message()` of an error with a chain | 9.1 | 11.0 |

"Before" for the literal is the cost of the copy, which any other string still pays.

Against dx's own types (ns, MSVC / GCC 14):

| | dx | ours |
|---|---|---|
| queue, one thread, push and pop | 8.1 / 8.0 | `MpmcQueue` 8.4 / 8.2, `SpscQueue` 1.7 / 1.6 |
| queue, one producer and one consumer | 8.5 / 8.2 | `MpmcQueue` 8.5 / 8.3, `SpscQueue` 2.5 / 2.3 |
| queue, two and two | 122 / 89 | `MpmcQueue` 120 / 90 |
| `FixedBitSet<256>`: subset | 0.93 / 0.88 | 0.92 / 0.92 |
| `FixedBitSet<256>`: equality | 0.78 / 0.75 | 0.79 / 0.74 |
| `FixedBitSet<256>`: walking 6 set bits | 3.7 / 3.7 | 4.2 / 3.7 |

## Consequences
- An error must not outlive the shared library its literal is in. That matters to a program that
  unloads code (dx reloads game code while it runs): such an error is reported or dropped before the
  unloading.
- A literal does not survive perfect forwarding, because a reference parameter is not a constant:
  `errors.emplace_back(Errc::busy, "text")` does not compile with MSVC. Write
  `errors.push_back(Error{Errc::busy, "text"})`. `Result{kUnexpect, code, "text"}` has an overload.
- A choice between two literals of the same length made at run time (`x ? "on" : "no"`) does not
  compile either; with different lengths it is a `const char*` and is copied.
- Replaces "no fixed-size variant" of ADR 0022.
