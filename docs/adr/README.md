# Architecture decision records

One file per decision: `NNNN-short-title.md`, numbered sequentially, never renumbered.
A superseded ADR stays in place with its status changed to `Superseded by NNNN`.

Template:

```markdown
# NNNN. Title

Status: Proposed | Accepted | Superseded by NNNN
Date: YYYY-MM-DD

## Context
What forces the decision: requirements, constraints, measurements.

## Decision
What we do.

## Consequences
What becomes easier or harder; follow-up work.
```

| # | Title | Status |
|---|---|---|
| [0001](0001-error-model.md) | Error model: one Error type, Result<T> mirroring std::expected | Accepted |
| [0002](0002-non-cryptographic-hash.md) | Non-cryptographic hash: rapidhash V3 | Accepted |
| [0003](0003-non-cryptographic-prng.md) | Non-cryptographic PRNG: xoshiro256++ with our own distributions | Accepted |
| [0004](0004-logging.md) | Logging: one process-wide logger, serialized sinks, scoped asynchronous delivery | Accepted |
| [0005](0005-metrics.md) | Metrics: plain atomics, a registry of stable references, programming errors are fatal | Accepted |
| [0006](0006-event-loop.md) | Event loop: readiness on every OS, registration tokens, AFD on Windows | Accepted |
| [0007](0007-coroutines.md) | Coroutines: lazy tasks, structured concurrency, loop-affine cancellation | Accepted |
| [0008](0008-networking.md) | Networking: loop-bound sockets on Readiness, OS resolver on the pool, Happy Eyeballs | Accepted |
| [0009](0009-cryptographic-primitives.md) | Cryptographic primitives: own portable SHA family, generic HMAC/HKDF, explicit wiping | Accepted |
| [0010](0010-tls.md) | TLS: linked OpenSSL, memory BIOs over any Stream, the operating system's roots | Accepted |
| [0011](0011-urls.md) | URLs: strict RFC 3986, an explicit repair step, one owned string with offsets | Accepted |
| [0012](0012-compression.md) | Compression: zlib behind a small streaming API with a hard output limit | Accepted |
| [0013](0013-http-messages.md) | HTTP/1.1 messages: one strict incremental parser, the head copied once | Accepted |
| [0014](0014-http-server.md) | HTTP/1.1 server: one task per connection, streamed exchanges, the server owns framing | Accepted |
| [0015](0015-http-client.md) | HTTP/1.1 client: a per-origin pool, streamed responses, redirects and decompression built in | Accepted |
| [0016](0016-websocket-frames.md) | WebSocket frames: an incremental parser that unmasks in place and checks text as it arrives | Accepted |
| [0017](0017-websocket-connections.md) | WebSocket connections: one reader drives control frames and keep-alive, sends wait for their write | Accepted |
| [0018](0018-32-bit-targets.md) | 32-bit targets: x86 and ARMv7 beside the 64-bit ones, MSVC only on 32-bit Windows | Accepted |
| [0019](0019-install-and-package.md) | Install and the CMake package: one export set, public headers as file sets, embed or find but never both | Accepted |
| [0020](0020-shared-library-exports.md) | Shared library: one degitx library, DEGITX_API on out-of-line functions, a shared preset that proves it | Accepted |
| [0021](0021-ciphers-and-key-agreement.md) | Ciphers and key agreement: X25519, ChaCha20-Poly1305 and BLAKE2 from the RFCs, vector kernels chosen at run time | Accepted |
| [0022](0022-shared-containers-and-estimators.md) | Shared containers and estimators: Swiss-layout HashMap, SlotMap, BitSet, IntervalSet, TypeId, LRU and expiry, windowed estimators | Accepted |
| [0023](0023-sockets-from-callbacks.md) | Sockets from callbacks: the socket owns its watch, a connect in two steps, a thread per loop | Accepted |
| [0024](0024-udp-batches-and-multicast.md) | UDP batches and multicast: runs the kernel may cut, one behaviour on every OS | Accepted |
| [0025](0025-array-and-allocators.md) | One growable array, allocators that move with the container, no hidden allocations | Accepted |
| [0026](0026-hash-tables-that-do-not-allocate.md) | Hash tables that stop allocating: rebuild in place, an allocator, no implicit copies | Accepted |
| [0027](0027-errors-from-literals.md) | Errors from literals without the heap, queues with an allocator, a fixed-size bit set | Accepted |
| [0028](0028-strings-arenas-pools.md) | A string with room inside, an arena over address space, pools and ranges | Accepted |
| [0029](0029-slot-map-as-a-fixed-pool.md) | SlotMap as a pool of a fixed size: one block, an allocator, insertion that never grows | Accepted |
| [0030](0030-text-of-a-fixed-size.md) | FixedString: text of a fixed size that is cut and says so | Accepted |
