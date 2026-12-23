# 0030. FixedString: text of a fixed size that is cut and says so

Status: Accepted
Date: 2026-12-23

## Context
The string builder of the engine dx has a mode that writes into a `char` array of the caller, cuts
what does not fit and remembers that it did. About 15 places use it: captions rewritten every frame,
URLs, the head of an HTTP request. `String` (ADR 0028) cannot take its place, as it grows, and
beyond 23 characters that means the heap. `std::format_to_n` cuts too, but leaves the terminator,
the size and appending to the caller.

The builder cuts at any byte. The captions are UTF-8 and mostly not English, so a cut leaves half a
character, which a text renderer shows as garbage.

## Decision
**`FixedString<N>`** (`fixed_string.hpp`): at most N characters inside the object, no allocator.

1. **The storage is in the object**, not behind a pointer: it can be a member, an element, a payload
   of a queue, and nothing dangles. It is trivially copyable; the price is that all of it is copied.
2. **What does not fit is cut, and `truncated()` stays true** until `clear()` or an assignment.
   Nothing is appended after a cut, even if it would fit into what the cut left free: the text is
   always a prefix of the whole one.
3. **A cut never splits a UTF-8 sequence**, also when it is appended byte by byte. The first
   character that does not fit goes where the terminator will be, and `utf8_truncate()` decides.
4. **The interface is that of `String`**, less what concerns memory. Literals convert implicitly,
   views explicitly, because they may be cut.
5. The size takes one byte up to N = 255 and four beyond. `FixedString<61>` is 64 bytes.
6. The characters behind the terminator are indeterminate: a buffer of 512 is not cleared first.

## Measurements
Windows x64, MSVC 19.44, `/O2`, Intel Core Ultra 7 265KF, pinned to a performance core, ns. Every
text is built in a new local object; words have 6 to 14 characters.

| | dx builder, 128 / 512 | `FixedString<127>` / `<511>` | `String` |
|---|---|---|---|
| caption with two numbers | 144 / 147 | 116 / 116 | 275 |
| one small number | 32 / 34 | 26 / 26 | 35 |
| one word | 4.1 / 6.4 | 1.4 / 1.4 | 5.3 |
| six words with separators | 40 / 44 | 11 / 10 | 64 |
| one character at a time, each | 1.8 / 1.8 | 1.35 / 0.7 | 0.8 |
| 70 words, most of which do not fit 128 | 159 / 234 | 64 / 106 | 279 |

`String` allocates here for all but the short texts, which is what the comparison is about: rewritten
in place, a caption costs it 104 (ADR 0028).

## Consequences
- Text that must stay whole does not belong here. Code that builds a URL or a request checks
  `truncated()`.
- After a cut the text can be up to 3 bytes shorter than N.
- Copying a large one costs what copying an array of that size costs.
