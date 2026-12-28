# degitx::json

JSON (RFC 8259) for configuration (JSONC), API payloads and storage. Headers:

| Header | Contents |
|---|---|
| `reader.hpp` | `parse_sax`, `ParseOptions`, `DuplicateKeys`, the `Handler` concept |
| `value.hpp` | `Value`, `Array`, `Object`, `Member`, `Kind`, `json::array()`, `json::object()` |
| `parse.hpp` | `parse()`: text → `Value` |
| `patch.hpp` | `merge_patch()` (RFC 7396) |
| `writer.hpp` | `Writer` (streaming), `write()`, `append_string()`, `WriteOptions` |
| `pointer.hpp` | `find_pointer()`, `validate_pointer()` (RFC 6901) |
| `bind.hpp` | struct binding: `DEGITX_JSON_FIELDS`, `DEGITX_JSON_ENUM`, `Codec`, `write(T)`, `parse<T>()`, `to_value` / `from_value` |
| `json.hpp` | all of the above |

## One parsing core

`parse_sax` is the only parser. The DOM parser is a handler on top of it, and struct binding
reads the DOM. Grammar, limits and error messages are therefore identical everywhere.

- **Not recursive.** An explicit stack of one byte per level holds the open containers. A deep
  document costs memory bounded by `max_depth` (default 512), never stack frames. 1 MB of `[`
  fails cleanly with `limit_exceeded`.
- **Template plus scanner.** `parse_sax` is a template, so handler calls inline. The work that
  does not depend on the handler is in a compiled `detail::Scanner`: whitespace and comments,
  strings, numbers and error formatting.
- **Strings.** A word-at-a-time scan looks for `"`, `\` and control characters. UTF-8 is
  validated only when a non-ASCII byte was seen.
  - A string without escapes is passed as a view into the input (zero copy).
  - With escapes, it is decoded once into a buffer the parser reuses.
  - Lone surrogates in `\u` escapes are errors: they cannot be represented in UTF-8.
- **Numbers.**
  - Integers accumulate while the grammar is scanned: `on_int64`, or `on_uint64` above
    `INT64_MAX`.
  - Fractions, exponents and integers beyond `uint64_t` go to `degitx::parse_double`, which is
    correctly rounded and locale-free.
  - A literal that overflows `double` (`1e400`) is an error. `-0` stays a `-0.0` double.
- **Errors** read `invalid JSON at line L, column C: <what>`, with columns counted in bytes.
  Line and column are computed only when an error happens. Handlers can stop parsing:
  - with a `stop_reason()` member, the result is a `parse_error` carrying that reason, at the
    token that triggered it (this is how duplicate keys are reported);
  - without one, the result is `cancelled`.
- **JSONC** (`ParseOptions::jsonc()`) allows `//` and `/* */` comments and one trailing comma.
  Nothing else is relaxed.

## Document model

`Value` is 16 bytes:
- its memory resource and kind in one word: the kind sits in the three low bits of the
  `memory_resource*`, which its alignment leaves free on 64-bit targets (on 32-bit targets the
  kind is a separate byte and the value is 16 bytes anyway);
- a union of `bool`, `int64_t`, `uint64_t`, `double`, or a pointer to `String` / `Array` /
  `Object`.

An object `Member` is 40 bytes: a `Value` and its key. A key of up to 20 bytes is stored in
place, a longer one in its value's memory resource, so a member holds one resource pointer, not
two. `Member::key()` is a `std::string_view`.

The design decisions:

- **One representation per number.** An integer is `int64` when it fits and `uint64` only above
  `INT64_MAX`. Equality compares numbers by value (`1 == 1.0`).
- **Usage close to nlohmann/json.** The API follows its idioms: literals, building on write,
  `value(key, default)`, structured-binding iteration. Exceptions are replaced by total reads,
  `std::optional` and checked `as<T>()` (see below).
- **Objects** keep insertion order and unique keys:
  - up to 16 members, lookup is a linear scan with no extra memory;
  - above 16, an open-addressing index is added (load ≤ ½). Each slot holds a member position
    and 32 bits of the key's rapidhash, which choose the slot and are compared before the key:
    a probe reads a member only when the hash matches, and growing the index hashes no key
    again;
  - keys are compared in 4- and 8-byte pieces up to 16 bytes, without a call to `memcmp`;
  - `erase` keeps the order and rebuilds the index from the stored hashes;
  - an object built member by member grows its storage by doubling from 4.
- **Allocators follow `std::pmr`.** Every node allocates from its allocator, containers pass it
  to their elements, copies without an allocator use the default resource, and moves between
  different resources copy.
  - `parse(text, options, &arena)` builds the whole tree in a `MonotonicArena`. The test
    verifies this with the default resource set to `null_memory_resource`.
- **Duplicate keys** are an error by default. `keep_first` and `keep_last` are opt-in.
  `keep_first` parses and drops the later value, including nested duplicates inside it.
- **Recursion.** Destruction, copy, equality and writing recurse. The parser's depth limit
  bounds that for parsed documents.
- **The parser builds every container at its final size.** The elements and members of all
  open containers collect on two stacks; when a container closes, its node is allocated and
  they move into it in one step. No container grows while it is parsed, none keeps spare
  capacity, and the stacks (in the parser, on the machine stack for small documents) are the
  only memory that is not the result. Duplicate keys are found as members arrive: by scanning
  the open object's members, and past 16 with the index the finished object then keeps.

## Reading and building documents

The API follows nlohmann/json closely enough that its idioms carry over. Reads never throw and
never change the document.

```cpp
// Reading: chains that never fail. A missing key or index, or another kind, yields null.
const json::Value& doc = *result;
auto title = doc["items"][0]["title"].get<std::string_view>();  // std::optional
auto same = doc.get("items").get(0).get("title").get<std::string_view>(); // non-const docs too
int port = doc.value("port", 8080);                    // absent or not an int -> 8080
std::string_view host = doc.value("host", "localhost");
for (const auto& [key, value] : doc["headers"].items()) { ... }  // empty unless an object
for (const json::Value& item : doc["items"].elements()) { ... }  // empty unless an array
int count = doc["count"].as<int>();                    // when the kind is known: checked

// Building: literals and writes create structure as needed.
json::Value reply = {{"id", 7}, {"tags", {"a", "b"}}};
reply["user"]["name"] = "x";          // null -> object, at each level
reply["user"]["roles"].push_back("a"); // null -> array
reply["grid"][2] = 1;                 // null -> array, grown with nulls: [null,null,1]
reply.erase("tags");
```

- **`get<T>()`** returns `std::optional<T>` for `bool`, any integer type, `float`/`double`,
  `std::string_view` and `std::string`.
  - Integers are range-checked: `get<std::int8_t>()` of 300 is empty, not wrapped.
  - Doubles are never truncated to integers.
- **`as<T>()`** is the same conversion for callers that know the kind. A mismatch is a checked
  failure (`DEGITX_CHECK`), where nlohmann's `get<T>()` throws.
- **`value(key, fallback)`** treats a present value of the wrong kind like an absent one. That
  suits optional settings. Code that must report a wrong type should use struct binding (below)
  or `find` + `get<T>`.
- **`operator[]` reads and writes differently:**
  - on a const value it is a total read, like `get` (serde_json's `Index`);
  - on a mutable value it builds: a null becomes an object or array, and arrays grow;
  - reading through a mutable reference therefore inserts, as in nlohmann. Read through a
    `const json::Value&` or with `get()` to leave the document untouched;
  - only null changes kind implicitly: `[key]` on a string or number is a checked failure, never
    a silent replacement.
- **Literals** use nlohmann's rule: a list of two-element arrays that start with a string is an
  object, anything else an array. Braces always mean a list (`Value{5}` is `[5]`); write
  `Value(5)` for a scalar, and `json::array()` / `json::object()` when the guess is wrong.
- **Indexes** take any integer type, so `doc[i]` with an `int` needs no cast. A negative index is
  a checked failure on write and null on read.
- **Logging:** `std::format("{}", value)` writes compact JSON.
- **Merge Patch:** `merge_patch(target, patch)` (RFC 7396) applies a partial document. A null
  removes a key, objects merge recursively, everything else replaces. This is the standard way
  to lay user configuration over defaults.

Not taken from nlohmann:
- implicit conversions (`int x = doc["x"]`): they make overloads ambiguous and hide type errors;
- exceptions: replaced by `std::optional`, total reads and checked `as<T>()`;
- silent replacement of non-null values by `operator[]`.

## Struct binding

```cpp
enum class Color { red, green, blue };
DEGITX_JSON_ENUM(Color, red, green, blue);          // written as "red", "green", "blue"

struct Item {
    std::string title;
    std::optional<std::string> url;                 // may be absent or null
    std::vector<std::string> tags;
    Color color = Color::red;
};
DEGITX_JSON_FIELDS(Item, title, url, tags, color);  // namespace scope, next to Item

std::string text = json::write(item);
DEGITX_TRY_ASSIGN(Item item, json::parse<Item>(text));
Result<Item> same = json::from_value<Item>(doc["item"]);
json::Value node = json::to_value(item);

// Configuration: JSONC, absent fields keep their defaults, unknown fields are errors.
json::parse<AppConfig>(text, json::ParseOptions::jsonc(), json::DecodeOptions::config());
```

- **One customization point.** `Codec<T>` has `write(Writer&, const T&)` and
  `read(const Value&, T&, Decoder&)`.
  - The macros generate a field or enumerator table (`degitx_json_fields` /
    `degitx_json_enum`), found by argument-dependent lookup. Writing the table by hand gives
    other JSON names (`"Content-Type"`) or a subset of the members.
  - Standard types are built in: integers (range-checked), floating point, strings,
    `std::optional`, sequences, `std::array`, maps with string keys, `json::Value` and
    `UtcTime` (RFC 3339).
  - Anything else is a `Codec` specialization.
- **Errors say where and what,** as `Errc::parse_error`: `items[3].title: expected string, got 5`,
  `port: expected integer in [0, 65535], got 70000`, `color: expected one of "red", "green",
  "blue", got "purple"`, `server.prot: unknown field`. The `Decoder` keeps the path as a stack of
  views and formats it only when an error happens. Strings in messages are cut at 32 bytes.
- **Policies.**
  - A missing field is an error by default (as in serde); `std::optional` fields may always be
    absent. `MissingFields::keep` leaves fields at their current values, so default member
    initializers act as defaults.
  - Unknown members are ignored by default, for forward compatibility of protocols.
    `UnknownFields::error` catches typos in configuration.
  - `DecodeOptions::config()` combines `keep` and `error`.
- **Writing** goes straight to the `Writer`, with no document in between. Empty
  `std::optional` fields are omitted. An enum value missing from its table is written as its
  number rather than failing.
- **Reading** builds the document in a `MonotonicArena` that starts in a 4 KiB stack buffer, then
  decodes it. Small messages therefore allocate only what the result holds.
  - A binder driven directly by SAX events would skip the document. That is roughly 2x on
    reading, an option if a consumer needs it.
- **Macros** take up to 64 fields. They are written for the traditional MSVC preprocessor too:
  a test compiles them with `/Zc:preprocessor-`.

Compared with nlohmann/json's `NLOHMANN_DEFINE_TYPE_*`:
- reading reports the path and the expected type instead of throwing `type_error.302`;
- enums are written by name instead of by number;
- missing and unknown fields are policies, not separate macros.

## Writer

- `Writer` appends to a `std::string`. Structure misuse is a debug assertion.
- Integers are written eight digits per 64-bit division, as four independent digit pairs.
  `std::to_chars` in MSVC's library divides once per digit, a dependent chain of 19 divisions
  for a large `int64_t`.
- `write(value)` and `write(out, value)` serialise a tree.
- Output is always valid JSON:
  - strings are escaped;
  - invalid UTF-8 becomes U+FFFD per maximal subpart (`validate_utf8`, on by default);
  - `escape_unicode` writes pure ASCII, using surrogate pairs above U+FFFF;
  - doubles are written shortest round-trip via `std::to_chars`, with `.0` added to integral
    values so they read back as doubles. A `float` gets the shortest text of a float (`0.1`, not
    `0.10000000149011612`); one of the 2^32 of them needs the digits of a double, because readers
    round twice (every float was tried);
  - NaN and ±∞ are written as `null`, as `JSON.stringify` does.
- Pretty output (`indent > 0`) matches `JSON.stringify(v, null, indent)`.
- Writing into a generic sink (a socket buffer) arrives with the async streams.

## Verification

- **Tests:** grammar, numbers, strings, UTF-8 and every error message with its position; limits
  and JSONC; handler stops; long strings with escapes and non-ASCII between them; the DOM API,
  the object index across the threshold and through every change (erase, copies and moves
  between resources), keys of every length up to 24 bytes, every kind keeping its resource,
  equality, self-assignment, arena allocation, the three duplicate-key policies (in large and
  nested large objects too), documents deeper and wider than the parser's inline stacks; every
  integer digit-group boundary written; writer output and
  round trips; the RFC 6901 examples; struct binding (every built-in codec, error paths and
  messages, both field policies, reading into existing objects, renamed fields, base members,
  recursive types, a custom `Codec`, 64 fields under the traditional MSVC preprocessor).
- **Fuzz target `json`:**
  - SAX and DOM must agree;
  - every parsed document survives write → parse unchanged in compact, pretty and ASCII form;
  - output is valid UTF-8;
  - struct binding reads every document without crashing, and what it accepts writes back and
    reads back equal.
- **Benchmarks** (`bench/json`) cover three generated documents:
  - an API feed of 500 items;
  - 10k coordinate pairs;
  - 2000 strings with escapes and Cyrillic.

  Each runs through SAX, DOM (heap and arena), compact and pretty writing, and object lookup.
  With the vcpkg feature `bench-baselines`, nlohmann/json and RapidJSON run on the same
  documents.

## Performance

Windows x64, MSVC release, MiB/s (median of 3), same generated documents for all libraries.

| Benchmark | api (500 items) | numbers (10k pairs) | strings (2000) |
|---|---|---|---|
| `parse_sax` (no DOM) | 1204 | 301 | 2380 |
| `parse` → Value, default heap | 321 | 201 | 1010 |
| `parse` → Value, `MonotonicArena` | 576 | 268 | 1967 |
| nlohmann/json 3.12 `parse` | 116 | 84 | 276 |
| RapidJSON `Parse` (full precision) | 624 | 372 | 1020 |
| `write` (compact) | 872 | 357 | 1648 |
| nlohmann/json `dump` | 452 | 268 | 402 |
| RapidJSON `Writer` | 936 | 300 | 1854 |

Struct binding on the api document (the same 500 items as structs):

| Benchmark | MiB/s |
|---|---|
| `parse<Feed>` (parse into an arena + decode) | 349 |
| nlohmann/json `parse(...).get<Feed>()` | 101 |
| `write(feed)` | 833 |
| nlohmann/json `json(feed).dump()` | 169 |

Object lookup (`find` of the last key): 9 ns at 4 members, 16 ns at 16 (linear scan), 14–16 ns
from 17 to 1024 members (index).

librats' `bench_json` / `bench_mem` measure this library against the JSON it replaced
(`librats::Json`, a 16-byte value over `std::string` / `std::vector`) on librats' own messages
and files: parsing is up to 2.9x faster (escaped strings at parity, a 256-level nesting
1.15–1.2x slower), keyed lookup 2.5x, building objects 1.4x, writing integers 1.35x; a parsed
document holds less memory on every dataset but 2000 arrays of two numbers (+6%: a
`std::pmr::vector` node is 8 bytes larger than a `std::vector`).

- **Numbers.** Clinger's fast path (mantissa ≤ 2^53, power of ten ≤ 10^22: one exact IEEE
  operation) took the numbers document from 186 to 313 MiB/s in SAX. A randomized test checks it
  against the full conversion. The remaining doubles (17 significant digits) use `from_chars`.
  Integers skip the overflow check for their first 19 digits.
- **DOM.** Every container is allocated once, at its final size, from the parser's stacks; a
  16-byte value and a 40-byte member keep the document small. With the default heap the DOM is
  2.4–3.7x faster than nlohmann and 0.5–1x the speed of RapidJSON; with an arena it is within 10%
  of RapidJSON on the api document and faster on strings.
  - The remaining cost is allocation: a long string takes two allocations (the
    `std::pmr::string` object and its buffer). Single-allocation strings would be an API change
    (`as_string()` would return `std::string_view`).
  - Eisel–Lemire would bring 17-digit doubles to the fast path.
- **Keys travel as pointer and size.** MSVC copies a `std::string_view` (an argument passed on by
  value, a lambda capture, an output parameter read back) with one 16-byte load, right after the
  caller stored it as two 8-byte halves. The load cannot take its data from the store buffer
  and waits for the stores to retire: lookup in a large object was 3.5 times slower for that
  alone. The lookup and parsing paths therefore read a key's data and size once, as scalars.

## Not yet

- A SAX-driven binder that reads structs without building a document (see Struct binding).
