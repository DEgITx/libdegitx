# degitx::log

Leveled, categorized logging: statements that cost one atomic load when disabled, one
process-wide set of sinks, synchronous delivery by default and asynchronous delivery on request.
Design decisions: [ADR 0004](../adr/0004-logging.md).

| Header | Contents |
|---|---|
| `category.hpp` | `Level`, `to_string`, `parse_level`, `Category`, `DEGITX_LOG_CATEGORY`, `set_levels`, `categories` |
| `sink.hpp` | `Record`, `Sink`, `LineFormat`, `TimeFormat`, `append_line`, `append_escaped`, `append_timestamp`, `level_label` |
| `logger.hpp` | `DEGITX_LOG_{TRACE,DEBUG,INFO,WARN,ERROR}`, `DEGITX_LOG`, `add_sink`, `remove_sink`, `clear_sinks`, `flush`, `dropped_records`, `AsyncLogging`, `AsyncOptions`, `assert_handler` |
| `sinks.hpp` | `console_sink`, `file_sink`, `logcat_sink`, `os_log_sink`, `debug_output_sink` |
| `log.hpp` | all of the above |

## Usage

```cpp
// net/log.hpp: one category per subsystem, declared once.
DEGITX_LOG_CATEGORY(kLogNet, "net");

DEGITX_LOG_INFO(kLogNet, "connected to {} in {} ms", peer, elapsed.count());
DEGITX_LOG_DEBUG(kLogNet, "frame {}", hex_encode(bytes)); // hex_encode runs only if enabled
```

```cpp
int main(int argc, char** argv) {
    DEGITX_TRY(log::set_levels(config.log_levels));   // "info,net=debug,degitx=warn"
    log::add_sink(log::console_sink());
    DEGITX_TRY_ASSIGN(auto file, log::file_sink(logs + "/dxdaemon.log", {.max_files = 10}));
    log::add_sink(std::move(file));
    set_assert_handler(&log::assert_handler);
    DEGITX_TRY_ASSIGN(log::AsyncLogging async, log::AsyncLogging::start());
    ...
}   // ~AsyncLogging: everything queued is written before main returns
```

## Levels and categories

- Levels: `trace`, `debug`, `info`, `warn`, `error`; `off` is only a threshold.
- A **category** is a constant-initialized `const` handle with a name and an atomic level
  (`mutable`, like any synchronization state).
  - `DEGITX_LOG_CATEGORY(variable, "name")` declares it `inline`, so it can sit in a header.
  - It also registers the category during static initialization, and unregisters it at exit
    or library unload.
  - Names are ASCII letters, digits and `_-.`; an invalid name fails to compile.
  - The library's own categories are `degitx.*`: `degitx.log` (drop reports) and
    `degitx.assert` (`assert_handler`).
- **Levels are configured by one specification**: `set_levels("info,net=debug,net.tls=warn")`.
  - A bare level is the default (`info` if omitted).
  - `name=level` covers the category and its dotted descendants; the longest match wins.
  - The specification is kept, so categories registered later (another shared library) get
    their level on registration.
  - A malformed item is `Errc::invalid_argument` and changes nothing.
  - `Category::set_level` overrides one category until the next `set_levels`.
  - `categories()` lists names and current levels, e.g. for `--log-level help`.
- **Filtering has three stages, cheapest first:**
  1. `DEGITX_LOG_MIN_LEVEL` (for example `DEGITX_LOG_LEVEL_DEBUG` in release builds) removes
     statements at compile time. They stay type-checked; it is read per translation unit.
  2. The category level: one relaxed atomic load and a branch. Arguments are not evaluated.
  3. No sinks at all: formatting is skipped too.

## Records and formatting

- A statement's arguments are formatted with `std::format`, once for all sinks.
  - The format string is checked at compile time.
  - One non-template function formats every statement (`vwrite`), so each call site adds only
    a few instructions.
  - The message is built in a 1 KiB stack buffer; a longer one is formatted a second time, on the
    heap.
  - Nothing is allocated per statement in the steady state, and nothing is thread-local, so
    logging works in thread-exit destructors.
  - A runtime format error (a negative dynamic width) logs `<format error: ...> <format>`
    instead of throwing.
- A `Record` has the level, the category, the UTC time, the OS thread id
  (`sys::current_thread_id`, cached per thread), the message, and `__FILE__`/`__LINE__`.
- `append_line` is the standard layout:
  - default fields: `2026-12-13 12:15:30.123 INFO  [18244] net: message`;
  - `LineFormat` selects fields, adds the source (`(socket.cpp:42)`) and ANSI colors.
- **The time** is local by default, in one of the forms of `TimeFormat`:
  - `local`, `2026-12-13 12:15:30.123`: the default of the console and of files;
  - `local_offset`, `2026-12-13 12:15:30.123+02:00`: for files that are compared with those of
    computers in other zones. It also tells apart the two passes of the hour before clocks are set
    back. `parse_rfc3339` reads this form;
  - `utc`, `2026-12-13T10:15:30.123Z`: for servers in several zones and for log collectors;
  - `none`.
  - The system is asked for the zone once per minute of log time and the answer kept in one atomic
    word, so local time costs a line no more than UTC. Clocks change on a whole minute, so the
    kept offset is exact; a new zone in the system's settings shows within a minute.
- **Colors** (`LineFormat::color`, which `console_sink` sets) are for the level, a dimmed time, and
  the category: each has a color of its own out of 14, legible on dark and light backgrounds and
  none of them a level's. It follows from a hash of the name made at compile time
  (`Category::name_hash()`), so it is the same in every run and costs nothing to find. With more
  categories than colors some share one. `category_color = false` leaves the names plain.
- **Messages are escaped**, because they quote untrusted input (feed titles, peer addresses):
  - C0 controls become `\n`, `\r`, `\t` or `\xNN`;
  - DEL becomes `\x7f`;
  - C1 controls become `\u{NN}`;
  - invalid UTF-8 becomes U+FFFD (maximal subparts).

  So by default a record is always exactly one line of valid UTF-8: a message cannot forge
  records, drive a terminal or break a log parser. Backslashes are not escaped, so escapes are
  readable rather than reversible.
- `LineFormat::multiline` keeps the line breaks of a message (`\n`, `\r\n`): the output of a compiler
  is unreadable without them. Lines after the first are indented by four spaces, so none of them
  can pass for a record; breaks at the end are left out, and everything else is escaped as above.
  The journal gets one line a record anyway.

## Sinks and delivery

- **Sinks are shared with the logger** (`add_sink(std::shared_ptr<Sink>)`).
  - The logger calls sinks one at a time, never concurrently, so a sink needs no locking.
  - When `remove_sink` returns, the sink is no longer called.
  - `Sink::write` may buffer. `Sink::flush` follows every delivery batch (every record in
    synchronous mode) and `log::flush()`, so the console and file sinks issue one system call
    per batch.
- **Records logged from inside a sink are dropped and counted.** Delivering them would recurse
  into the sinks or deadlock. Sinks must not change the sink set or the delivery mode (a
  checked failure).
- **Synchronous mode** (default): the logging thread calls the sinks under the delivery lock
  before the statement returns.
- **Asynchronous mode** lasts while an `AsyncLogging` object lives:
  - `AsyncLogging::start({.queue_capacity})` creates a bounded lock-free queue
    (`MpmcQueue`, 256-byte slots, messages up to 192 bytes inline) and the thread `degitx-log`.
  - **Longer messages** up to 1 KiB go to one of `long_messages` blocks (256 by default) allocated
    with the queue. The free ones are a lock-free stack. With none free, or for a longer message,
    the text is allocated. So a program that must not touch the heap, such as a game in a frame,
    may log messages of any usual length. 192 bytes are only about 96 Cyrillic letters.
  - `memory` is the `std::pmr::memory_resource` of the queue and the blocks.
  - A statement then costs formatting plus one enqueue.
  - A full queue **drops** the record and counts it. A slow disk must not stall a network
    thread. The worker reports `N log records dropped` as a warning in `degitx.log` once it
    catches up, and `dropped_records()` gives the total.
  - The worker spins for a few microseconds after a batch, so a burst costs producers no
    wake-up calls. It then sleeps on an atomic wait (no polling, 0% CPU when idle), and a
    producer wakes it only if it announced its sleep.
  - Destroying the object (or `stop()`) delivers everything queued, joins the worker and
    returns to synchronous mode. Only one can exist (`Errc::invalid_state`).
- **Ordering.** Records of one thread reach the sinks in program order in both modes and
  across start and stop. `stop()` switches modes under the delivery lock and waits for
  producers caught mid-push (a nanosecond-scale window), so no record is lost or overtaken.
  This fixes the races of dx's `setAsyncLogging`: use-after-free of the queue, and records left
  in a stopped queue.
- **`flush()`** waits until everything logged before the call has been delivered, then
  flushes the sinks.
  - In asynchronous mode it enqueues a *flush token* behind everything already queued and waits
    (condition variable, no polling) until the worker reaches it. FIFO order guarantees that
    every record whose statement returned before the call is delivered by then, even under
    continuous logging from other threads.
  - A full queue is retried whenever the worker frees room.
  - The token does not fit into a full queue, and under overload may never do. Then it is enough
    that the worker takes a queue's length of entries more: whatever was logged before is among them.
  - The worker flushes the sinks before it reports, so `flush()` does not take the delivery lock: a
    busy worker holds that nearly all the time.
  - `flush(timeout)` gives up at the deadline: a stuck sink or a dead worker must not hang a
    crash handler. Called from a sink it returns `false` at once. In synchronous
    mode it looks for a free lock a thousand times in a row every millisecond: a `std::timed_mutex`
    would cost every synchronous statement about 30 ns with MSVC.
- **`assert_handler`** (for `set_assert_handler`):
  - logs the failure as an error in `degitx.assert` and flushes, for at most one second;
  - writes the standard stderr report too, if there are no sinks or the flush did not
    complete.
- **Lifetime.** The logger and the category registry are never destroyed, so static
  destructors may log. Records still queued when the process exits without destroying its
  `AsyncLogging` are lost.

## Standard sinks

| Sink | Platforms | Behaviour |
|---|---|---|
| `console_sink` | all | stderr (or stdout); see below |
| `file_sink` | all | appends lines; size-based rotation; see below |
| `logcat_sink(tag)` | Android | `__android_log_write`, priority from the level, `category: message` (logcat adds time, pid, tid) |
| `os_log_sink(subsystem)` | macOS, iOS | `os_log_with_type`, one `os_log_t` per category, messages `%{public}s` |
| `debug_output_sink()` | Windows | `OutputDebugStringW` with the full line |

**`console_sink`:**
- Colors are on terminals only (`ColorMode::automatic`), unless `NO_COLOR` is set.
- On Windows it writes UTF-16 with `WriteConsoleW`, so text shows regardless of the console
  code page, and enables VT processing for colors. The text is converted through a stack buffer. Redirected output gets UTF-8 bytes.
- Under systemd it detects the journal (`JOURNAL_STREAM` matching the descriptor) and writes
  `<N>` priority prefixes without time, thread or colors, which the journal adds itself.

**`file_sink`:**
- It opens the file for appending, and fails if the directory does not exist
  (`sys::create_directories` first).
- **Rotation:** before a record that would grow the file past `max_size` (default 10 MiB), the
  file is renamed:
  - `path.(N-1)` → `path.N`, …, `path` → `path.1`, keeping `max_files` (default 5);
  - `max_files = 0` truncates instead;
  - `rotate_on_open` starts every run with a fresh file;
  - a single record larger than `max_size` is written whole.
- **Errors after open:** a failed write drops that batch, and a failed reopen is retried at the
  next batch. A failed rotation (a file held open without delete sharing on Windows) keeps
  appending and retries after the file grows by `max_size / 8` (at least 64 KiB). Logging
  never stops the program.

Platform sinks report `Errc::unsupported` on other platforms, so the same code compiles
everywhere.

## Verification

- **Tests:** `tests/log/` (GTest).
  - Level names and the specification grammar, with every error.
  - Prefix matching, longest-match and later-item-wins rules.
  - Late registration and unregistration, and the category listing.
  - Escaping of every control class and of invalid UTF-8; line layouts.
  - Local time: both changes of the clocks, zones of 45 and of negative 30 minutes (POSIX), every
    day of a year against the C library, every half hour of a year read back with `parse_rfc3339`,
    several threads, years no zone covers.
  - Arguments of disabled statements are not evaluated; compile-time removal
    (`min_level_test.cpp`).
  - Record fields, runtime format errors, long messages; line breaks kept or escaped.
  - Sink add/remove (including during concurrent logging), recursion from a sink (drop and
    report), per-thread order with concurrent producers.
  - Asynchronous mode:
    - start/stop exclusivity and validation, move semantics;
    - many producers without loss;
    - overflow drops and the report;
    - `flush` with a stuck sink (the deadline holds) and without (it waits), and under overload;
    - stop delivering a blocked backlog;
    - start/stop cycles while three threads log (the dx regression: nothing lost or
      reordered);
    - 32 producers in short bursts with the spin disabled, so the worker sleeps after every
      batch. This is the regression test for a lost wake-up found while benchmarking: a
      producer could consume the sleep flag of a newer sleep with an epoch increment the worker
      had already read, leaving it asleep for good;
    - long multi-byte messages through the queue; messages at the limits of a slot and of a block
      with enough blocks, too few and none; threads that share four blocks.
  - Assertion handler with and without sinks.
  - File sink: buffering, appending across reopen, rotation by size with history,
    truncation, long lines, rotate-on-open, open errors, end-to-end through the asynchronous
    logger.
  - Console and platform sinks (a real logcat on the Android device, `OutputDebugStringW` on
    Windows).
- **Fuzz target `log`:**
  - every input gives one valid UTF-8 line without control characters, or indented lines with
    `multiline`;
  - escaping is the identity exactly on clean text;
  - a rejected level specification changes nothing.
- **Benchmarks:** `bench/log/log_bench.cpp` (numbers in the change description).

## Not yet

- **JSON lines output** for log shippers. A `Sink` can do it today with `json::Writer`; a
  ready-made one when a consumer needs it.
- **Time-based rotation and compression of rotated files.** Size-based rotation covers
  dxdaemon.
- **Blocking overflow policy** (wait for queue space instead of dropping).
- **Per-sink level thresholds.** A sink can filter in `write`.
