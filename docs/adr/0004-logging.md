# 0004. Logging: one process-wide logger, serialized sinks, scoped asynchronous delivery

Status: Accepted
Date: 2026-12-13

## Context
Every component and consumer logs: dxdaemon (service, sources, API), librats (network
reactors), library code itself. ARCHITECTURE §6.7 sets the requirements:
- a disabled statement costs about a load and a branch;
- per-category runtime levels;
- formatting once, and only when enabled;
- sinks that can be changed while logging;
- optional asynchronous delivery with an explicit lifecycle;
- platform sinks.

The reference implementations fail in known ways (PLAN appendix A):
- **dx `log`:**
  - `setAsyncLogging` races with logging threads: use-after-free of the queue, a reassigned
    `std::thread`;
  - every message allocates a `std::string`;
  - `flushLogs` busy-waits on an approximate size and returns early;
  - truncation splits UTF-8;
  - sinks are called under the registry lock.
- **librats `Logger`:** a singleton in a heavy header (`<windows.h>`, iostreams). One global
  level, iostream formatting under a mutex, `localtime` (not thread-safe on POSIX).

## Decision
1. **One process-wide logger, free functions.**
   - Logs are the inherently global facility CLAUDE.md allows. They must work before `main`,
     in static destructors and in every library without plumbing a logger through every
     constructor.
   - State lives in function-local "immortal" objects that are never destroyed, so there is
     no destruction-order problem at exit.
   - There is no `Logger` class for consumers to instantiate: a second logger could not be
     reached by the macros anyway.
2. **Categories carry the level.**
   - Each `DEGITX_LOG_CATEGORY` object holds an atomic level, so the disabled path is exactly
     one relaxed load.
   - A single process-wide *specification* (`"info,net=debug"`) sets them. It is
     hierarchical by dotted names and remembered for categories registered later.
   - There is no separate global threshold, which would cost a second load per statement.
   - Registration is a small static object next to the constant-initialized category, so the
     category is usable during static initialization.
3. **Sinks are called one at a time, under the delivery lock.**
   - Sinks need no locking and can buffer per batch.
   - After `remove_sink` returns, the sink is no longer called, a stronger guarantee than a
     copy-on-write list gives.
   - Sink code cannot recurse into the logger: records logged from a sink are dropped and
     counted, and changing sinks from a sink is a checked failure. Recursion is detected with
     a thread-local flag.
   - The cost is that synchronous logging threads serialize on the sinks. That is inherent
     (the console and files are serial resources), and asynchronous mode removes it from the
     logging threads.
4. **Asynchronous delivery is a scoped object** (`AsyncLogging`), not a toggle:
   - **queue:** a bounded Vyukov MPMC queue with 256-byte slots, inline messages up to 192
     bytes, longer ones in blocks of 1 KiB allocated with the queue, or on the heap when none is
     free (changed 2026-12-28; they were always allocated, which a game cannot do in a frame).
     Free blocks are a stack with a change count, not a second `MpmcQueue`: that queue reports
     itself full while another thread is in the middle of taking an element, and the block that
     could not be given back would be lost;
   - **worker:** one thread that spins briefly after a batch (spin-then-sleep, as in
     §6.5's ThreadPool), then sleeps on an atomic wait (a wake-up epoch) and is woken only
     when it announced its sleep. It reads the epoch *before* announcing the sleep, so a
     producer that takes the flag always changes the epoch the worker waits on;
   - **overflow:** a full queue drops and counts, then reports.
   - **flush:** a flush token goes into the queue behind everything already there, and the
     flusher waits on a condition variable until the worker passes it. Counting delivered
     records instead would be fooled by drops and by producers preempted between claiming a
     slot and counting it.
   - **Stopping:** `stop` takes the delivery lock and switches the mode. It then waits for
     producers that announced themselves before the switch (an in-flight counter; a
     nanosecond window), drains the queue, and only then joins the worker and frees the queue.
     So no producer can touch a freed queue, no record is stranded, and synchronous producers
     blocked on the lock deliver after the queue: per-thread order holds across the switch.
5. **The disabled path and formatting stay out of templates.** The macro checks the
   compile-time limit (in the macro, so it may differ per translation unit without ODR
   issues) and the category level, then calls one non-template function with
   `std::format_args`. Formatting goes to a 1 KiB stack buffer; there is no
   thread-local buffer, whose destruction would break logging from thread-exit destructors.
6. **Escaping is the layout's job.** `append_line` escapes control characters and invalid
   UTF-8, so every record is one line in every sink. This defends against log injection from
   untrusted text. `LineFormat::multiline` (2026-12-28) keeps line breaks and indents the lines
   after them, which defends as well.
7. **Platform sinks exist everywhere** and return `Errc::unsupported` off their platform, so
   consumer code needs no `#if`.

8. **Lines have local time** (changed 2026-12-21; it was UTC in the form of RFC 3339).
   - A log is mostly read by a person, next to a clock that shows local time. The console
     and files have it in the same short form, without the zone.
   - The price: a file does not say which zone it is from, and the hour before clocks are set back
     is in it twice. Where that matters, `TimeFormat::local_offset` or `utc` is one option away.
   - The offset is cached per minute instead of calling `localtime` per line, which takes a
     process-wide lock in glibc.
   - Colors of categories are chosen by a hash of the name that `Category` computes at compile
     time, not by a table to configure.

## Consequences
- **Costs on the producer:**
  - a disabled statement is about a nanosecond;
  - an enabled synchronous one costs formatting plus the sinks;
  - an asynchronous one costs formatting plus one enqueue, with the shared in-flight counter
    and queue position as contention points (measured in `bench/log`).
- **Lifetime and capacity:**
  - Records queued when the process exits without destroying `AsyncLogging` are lost.
    Consumers keep the object in `main`.
  - Under sustained overload, asynchronous mode loses records by design and says so.
    Consumers that cannot lose records stay synchronous.
- **Unloading a shared library:** its categories unregister, but records already queued still
  point at its category names and file names. Flush before unloading a library that logs.
- **Open work:** JSON-lines output, time-based rotation and per-sink thresholds can be added
  without changing these decisions.
