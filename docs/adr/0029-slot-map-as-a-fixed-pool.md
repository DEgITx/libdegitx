# 0029. SlotMap as a pool of a fixed size: one block, an allocator, insertion that never grows

Status: Accepted
Date: 2026-12-23

## Context
The engine dx keeps its GPU resources in a pool of its own (`HandlePool`), a table with generational
handles like `SlotMap` (ADR 0022), which could not take its place:

- The pool has a fixed size. Code holds a pointer to a resource while it creates others, and a pool
  that is full is an ordinary event the caller handles. `SlotMap::emplace()` grows a full map and
  moves every object.
- The pool takes its memory from an arena of the device. `SlotMap` had no allocator, and three
  blocks: a buffer and two `std::vector`.

A review of `SlotMap` for this found a defect. `SlotKey::from_bits()` takes any number, and a number
with the generation of a free slot, which is even, matched that slot: `get()` returned a destroyed
object and `erase()` destroyed it again. No map hands out such a key, but keys go through C APIs
and user data fields.

## Decision
1. **`try_emplace(args...)`** constructs an object only if there is a free slot, and returns a null
   key otherwise, with the arguments untouched. It is what `try_push` is to a queue. A map made with
   a capacity and filled by `try_emplace()` alone is a pool of a fixed size: one allocation, stable
   addresses. A separate type or a flag for that would double the interface for the sake of one
   branch.
2. **One block** for objects, generations and free slots. A map is 32 bytes on 64-bit targets.
3. **An allocator parameter** with the rules of ADR 0025: it moves with the map, and `clone()`
   replaces the implicit copy. `clone()` keeps the capacity.
4. **`from_bits()` gives the null key for an even generation.** The check is there and not in the
   lookup, which stays as short as it was.
5. The capacity is exact for `reserve()` and the constructor, because it is the limit of a pool.

A slot is still retired after 2^31 objects, where dx's pool starts over and lets a very old handle
match again. A pool loses that slot.

## Measurements
Windows x64, MSVC 19.44, `/O2`, Intel Core Ultra 7 265KF, pinned to a performance core, ns; median of
six runs, taken in turns. Move-only objects of 16 / 128 bytes, handed over by value; "before" is
`SlotMap` of ADR 0022.

| | dx `HandlePool` | before | now |
|---|---|---|---|
| look up, 1000 objects | 0.57 / 0.66 | 0.38 / 0.47 | 0.44 / 0.53 |
| look up, 20 000 objects | 1.16 / 1.35 | 0.91 / 1.04 | 0.96 / 1.12 |
| erase and create, 1000 objects | 5.6 / 8.2 | 7.3 / 11.7 | 5.3 / 7.4 |
| erase and create, 20 000 objects | 5.9 / 9.0 | 7.7 / 13.0 | 5.7 / 8.4 |
| walk 4096 slots, a quarter in use or less, per slot | 0.21 / 0.34 | 0.07 / 0.08 | 0.07 / 0.08 |
| grow to 4 objects, each | | 18 / 20 | 6.6 / 9.5 |
| grow to 100 objects, each | | 6.6 / 14 | 3.2 / 11 |
| grow to 10 000 objects, each | | 14 / 82 | 17 / 75 |
| create 10 000 objects after `reserve()`, each | | 4.0 / 23 | 2.6 / 24 |

"Erase and create" depends on whether the compiler inlines the insertion. MSVC did so in a program
with few calls and stopped when there were ten; an object handed over by value then went through the
stack, and the new code took 6 / 11 to 14 ns. The insertion is forced inline for that reason. The
"before" column is the case that is not inlined (6.3 / 8.5 inlined).

## Consequences
- Lookups in a tight loop are 0.05 ns (a quarter of a cycle) slower: MSVC no longer keeps the address
  of the generations in a register across iterations. In our own benchmark they are no slower
  (`BM_SlotMapLookup`, 0.8 and 1.2 ns); `BM_SlotMapChurn` went from 5.4 to 2.1 ns.
- Growing to 10 000 small objects is 15% slower: the time is mostly that of the system handing out
  pages for one larger block.
- Code that copied a `SlotMap` has to say `clone()`. Neither dxdemon nor librats uses the type.
