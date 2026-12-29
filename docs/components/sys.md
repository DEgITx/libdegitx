# degitx::sys

The operating system, portably: errors, files, mapped files, shared libraries, standard
directories, environment, OS randomness, the CPU, memory, process and thread information. Everything OS-specific lives in `src/degitx/sys/platform/`;
public headers include no OS headers.

| Header | Contents |
|---|---|
| `error.hpp` | `last_os_error()` |
| `file.hpp` | `File`, `OpenMode`, `read_file`, `write_file`, `write_file_atomic`, `FileAccess`, `copy_file`, `Durability`, `rename_file`, `remove_file`, `remove_all`, `create_directories`, `file_info`, `try_file_info`, `exists`, `FileInfo`, `FileType`, `list_directory`, `DirectoryEntry`, `list_files`, `FileTree`, `TreeFile` |
| `mapped_file.hpp` | `MappedFile` (read-only) |
| `dynamic_library.hpp` | `DynamicLibrary` |
| `paths.hpp` | `join_path`, `parent_path`, `file_name`, `app_dir`, `AppDir`, `temp_dir` |
| `cpu.hpp` | `cpu_info`, `CpuInfo`, `CpuFeature`, `CpuFeatureSet`, `CpuCore`, `CpuCaches` |
| `environment.hpp` | `get_env` |
| `random.hpp` | `secure_random`, `secure_random_u64` |
| `memory.hpp` | `memory_info`, `MemoryInfo`, `process_memory`, `ProcessMemory` |
| `process.hpp` | `process_id`, `executable_path`, `host_name`, `os_description` |
| `thread.hpp` | `set_current_thread_name`, `current_thread_name`, `set_current_thread_priority`, `ThreadPriority`, `current_thread_id`, `set_current_thread_affinity`, `current_cpu` |
| `sys.hpp` | all of the above |

UTF-8 ⇄ UTF-16 conversion is in core (`<degitx/core/utf16.hpp>`). It is pure code, so it is
tested on every platform, not only on Windows.

## Paths and text

- **Paths are UTF-8 strings** (`std::string_view`) on every platform, never
  `std::filesystem::path`.
  - On Windows they are converted to UTF-16 for the `W` functions. A path that is not valid
    UTF-8 is `Errc::invalid_argument`, never a guess in the ANSI code page.
  - On POSIX they are passed through as bytes.
  - An embedded NUL byte is rejected on every platform.
- **`join_path`, `parent_path`, `file_name`** work on the text alone.
  - A trailing separator does not count: the name of `a/b/` is `b`.
  - `join_path` never leaves the directory because its second argument is absolute (unlike
    `std::filesystem::path::operator/`). It does not look at `..`: check a path from outside first.
  - `\` separates only on Windows; elsewhere it is an ordinary character of a name.
- **Errors carry the OS code, the operation and the path,** e.g.
  `opening 'x.json': No such file or directory (posix 2)`. The `Errc` category comes from
  `errc_from_errno` / `errc_from_win32`, so callers test `error.code() == Errc::not_found` the
  same way everywhere.
- **Environment values** on Windows are read as UTF-16. Windows allows unpaired surrogates
  there, so they are converted lossily (U+FFFD).
- **No setter for the environment.** `setenv` races with every `getenv` in the process,
  including those inside the C library.

## Files

- **Handles.** File handles are not inherited by child processes (`O_CLOEXEC`, non-inheritable
  handles). On Windows, files are opened with all sharing modes, so another process can rename
  or delete an open file, as on POSIX.
- **`OpenMode::append`** maps to `O_APPEND` / `FILE_APPEND_DATA` without `FILE_WRITE_DATA`. Each
  write goes to the end, even with several writers (log files).
- **`OpenMode::read_write`** with `read_at` / `write_at` is for files filled in any order
  (downloads). Positions are 64-bit on 32-bit systems too.
  - `read_at` fills the buffer or stops at the end of the file, so a short count always means the
    end. It and `write_at` may be called from several threads (`pread` / `pwrite`; an `OVERLAPPED`
    offset on Windows).
  - `resize` does not write the space it adds. NTFS does write zeros up to the first byte written
    past what was there, at that write.
- **`file_info`** follows links, **`list_directory`** does not: an entry that is a link says so. A
  walk that enters only `FileType::directory` cannot go round in a circle. On Windows junctions are
  links; other reparse points (files kept in the cloud, deduplicated ones) are what they look like.
  Entries are ordered by name, so the result does not depend on the file system.
- **`FileInfo::modified`** is a `system_clock` time on every platform, so an age is
  `system_clock::now() - info.modified`. Compare it for equality to see a change: it may be in the
  future, and file systems store it in steps of up to 2 s.
- **`try_file_info`** and **`exists`** answer without a reason and, for paths under 260 bytes,
  without allocating in either case. They are for programs that ask every frame whether a file
  has changed; `file_info` builds a message when the file is missing.
- **`remove_all`** removes links, not what they lead to. A path that `std::filesystem` would throw
  on is `Errc::invalid_argument`, and so is an empty one.
- **`list_files`** is that walk: the files at any depth, in an order that depends on the names
  alone.
  - A link to a file counts as the file. What is left out (links to directories and to nothing,
    devices) is in `FileTree::skipped`, for the caller to report.
  - A part that cannot be read is an error, not a shorter list.
  - It opens every file on Windows to ask its size, since the directory has an old one while the
    file is being written. A large tree takes time: call it through `offload` from a loop.
- **`copy_file`** writes a temporary file next to the destination and renames it over, like
  `write_file_atomic`. `Durability::unsynced` leaves out the wait for the disk, most of the time a
  copy takes: for a file that can be made again.
- **`read_file`** reads until the end instead of trusting the reported size. Files in `/proc`
  report 0, and a file may grow while it is read. `max_size` bounds memory for untrusted paths.
- **`write_file_atomic`** never leaves a mix of old and new content, for readers or after a
  crash. The steps:
  1. write `<path>.<random>.tmp` in the same directory;
  2. `File::sync()` it;
  3. rename it over the target;
  4. on POSIX, fsync the directory.

  Further details:
  - **Durability.** `File::sync` uses `F_FULLFSYNC` on Apple, where `fsync` stops at the drive
    cache.
  - **Permissions.** On POSIX the permission bits of the replaced file are kept, so a `0600`
    secrets file stays `0600`. `FileAccess::owner_only` makes it `0600` in any case. The
    temporary file is created with the final permissions, not changed to them after it was open
    to others. The set-user-id and set-group-id bits are not carried over.
  - **Windows replacement.** It uses `MoveFileExW(MOVEFILE_REPLACE_EXISTING |
    MOVEFILE_WRITE_THROUGH)` rather than `ReplaceFileW`, which fails when the target does not
    exist and has quirks with attributes.
  - **Open targets.** Replacement fails on Windows while another process holds the target open
    without `FILE_SHARE_DELETE`.

## Mapped files

- **Open and close.** The file handle is closed right after mapping. An empty file gives an
  empty mapping, since both OS APIs reject zero-length mappings.
- **Updating a mapped file.** Replace it (`write_file_atomic`); never rewrite it in place:
  - the mapping keeps the old contents after a replacement (tested);
  - truncation by another process makes reads of the lost pages crash (SIGBUS /
    `EXCEPTION_IN_PAGE_ERROR`).

## Shared libraries

- **The name goes to the loader as is,** without a prefix or suffix and without pre-checks:
  - a bare name uses the OS search path;
  - a path loads that file.
- **On Windows:**
  - a path is made absolute and loaded with `LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR`, so its
    dependencies are found next to it;
  - the "missing DLL" message box is suppressed (`SetThreadErrorMode`).
- **On POSIX:** `RTLD_NOW | RTLD_LOCAL`. `dlopen` has no error code, so the category is
  `not_found` when the message says the file is missing and `invalid_argument` otherwise.
- **`function<F>()`** converts the symbol to a function pointer type.
- **`contains(address)`** tells whether code, a variable or a string literal belongs to the library,
  and **`is_loaded(name)`** whether the OS still has it after the last close. Both are for unloading
  a plugin: first find what points into it, then see whether it is gone. glibc may keep a library
  with unique symbols or pending `thread_local` destructors.

## Standard directories

`app_dir(AppDir::{config, data, cache, logs}, app)` follows each platform's convention:

| | Windows | Linux | macOS / iOS |
|---|---|---|---|
| config | known folder RoamingAppData | `$XDG_CONFIG_HOME` | `~/Library/Application Support` |
| data | known folder LocalAppData | `$XDG_DATA_HOME` | `~/Library/Application Support` |
| cache | LocalAppData `\cache` | `$XDG_CACHE_HOME` | `~/Library/Caches` |
| logs | LocalAppData `\logs` | `$XDG_STATE_HOME/<app>/logs` | `~/Library/Logs` |

Platform details:
- **Linux under systemd.** A unit's `ConfigurationDirectory=`, `StateDirectory=`,
  `CacheDirectory=` and `LogsDirectory=` set environment variables that take precedence over
  XDG. This is how a system service gets `/etc/<app>`, `/var/lib/<app>` and so on without
  configuration.
- **Android.** Native code cannot see an app's directories, so `app_dir` returns
  `Errc::unsupported` with a message pointing to `Context.getFilesDir()` / `getCacheDir()`.
- **iOS** uses the macOS layout inside the sandbox.

`create_directories` makes the result exist. It goes through `std::filesystem` with the error
code overloads; paths that would make it throw (invalid UTF-8) are rejected first.

## CPU

`cpu_info()` is detected once. It reports the vendor, brand, features, core counts with hybrid
cores, the cores with their logical CPUs, and the caches of a performance core. The design comes
from ii.

- **x64 features:**
  - `CPUID` tells what the CPU implements;
  - `XGETBV` tells whether the OS saves the AVX / AVX-512 registers (otherwise the instructions
    fault);
  - macOS enables AVX-512 state lazily, so there it is read from sysctl.
- **arm64 features:**
  - `getauxval(AT_HWCAP/AT_HWCAP2)` on Linux and Android;
  - `hw.optional.arm.FEAT_*` sysctls on Apple;
  - `IsProcessorFeaturePresent` on Windows.
- **Topology:**
  - **Windows:** `GetLogicalProcessorInformationEx`. Its `EfficiencyClass` gives hybrid cores;
    logical CPUs are numbered group × 64 + bit.
  - **Linux and Android:** sysfs, limited to the CPUs the process may run on (cgroups,
    containers). Hybrid classes come from `/sys/devices/cpu_core` (Intel) or `cpu_capacity`
    (arm big.LITTLE).
  - **Apple:** `hw.perflevel*` sysctls; the core-to-CPU mapping is not exposed.
- **Fallbacks.** When the OS does not tell (restricted sandboxes), counts fall back to
  `std::thread::hardware_concurrency()`. Caches stay 0 when unknown (many Android kernels).
- **Thread affinity** uses the same CPU numbers:
  - `SetThreadGroupAffinity` (one processor group) and `sched_setaffinity`;
  - `Errc::unsupported` on Apple, where QoS classes replace affinity.

  `current_cpu()` reports where the thread runs now.

Verified machines:
- Intel Core Ultra 7 265KF on Windows: 8 P + 12 E cores, L2 3 MiB, L3 30 MiB, AVX2 / AVX-VNNI,
  no AVX-512.
- Snapdragon 730 (SM7150) on Android: 2 P + 6 E cores, NEON, dotprod, crypto, LSE.

## Randomness, process, threads

- **`secure_random`.** Sources by platform:
  - `BCryptGenRandom` on Windows;
  - `getrandom` on Linux and Android, falling back to `/dev/urandom` on `ENOSYS` / `EPERM` for
    old kernels and seccomp filters;
  - `arc4random_buf` on Apple.

  A failure means the process has no randomness at all, which is a checked failure, not an
  `Error`.
- **`executable_path`** resolves symbolic links on Linux, Android and Apple (`/proc/self/exe`,
  `_NSGetExecutablePath` + `realpath`).
- **`os_description`** is for logs and bug reports. On Windows it comes from the registry, where
  Windows 11 still calls itself 10: the build number tells them apart. On Linux it is `PRETTY_NAME`
  of `os-release` with the kernel release.
- **`memory_info`, `process_memory`** ask the OS on every call and do not allocate. On Linux the peak
  is `VmHWM`, not `ru_maxrss`: a process inherits the latter from the one that started it.
- **`host_name`** is for display and announcements. On Windows it is the DNS host name, not the
  upper-case NetBIOS one, which stops at 15 characters. Android devices answer `localhost`.
- **Thread names.** Linux and Android keep 15 bytes, Apple 63; names are cut at a UTF-8 boundary.
  Windows uses `SetThreadDescription`.
  `current_thread_name` reads the copy the library keeps (63 bytes) and asks nothing of the OS, so a
  crash handler may call it.
- **`set_current_thread_priority`** has four steps:
  - Windows: `SetThreadPriority`;
  - Linux and Android: the nice value, which Linux has per thread. Raising it needs a right most
    programs do not have (`Errc::permission_denied`), so a lowered thread stays low;
  - Apple: QoS classes.
- **`current_thread_id`** is the id debuggers show: `gettid`, `GetCurrentThreadId` or
  `pthread_threadid_np`.

## Verification

- **Tests** cover:
  - round trips, including binary data and a 1 MiB + 3 byte file;
  - error codes and messages, the size limit, NUL bytes and invalid UTF-8 paths (Windows);
  - non-ASCII paths and every `OpenMode`;
  - atomic replacement with no temporary left behind, and permissions kept (POSIX);
  - positioned I/O: out of order, at and past the end, past 4 GiB, offsets the OS cannot take;
  - `resize` both ways, `copy_file` with every failure leaving the destination as it was;
  - directory lists: order, non-ASCII names, links of every kind (skipped on Windows without the
    right to create them), a path that is not a directory;
  - joining and splitting paths, with the Windows forms there;
  - a mapping surviving the replacement of its file;
  - `/proc` reads;
  - environment values (non-ASCII, longer than the first buffer);
  - randomness distribution;
  - the executable path, thread ids, priorities, and name truncation at a UTF-8 boundary;
  - modification times against `std::filesystem`, `remove_all` next to a link;
  - the resident size growing with 64 MiB of touched memory;
  - CPU count invariants (cores, logical CPUs, P + E), baseline features per architecture;
  - pinning a thread and reading `current_cpu` back;
  - loading a system library and calling a function from it, plus missing libraries and
    symbols;
  - every `AppDir` (absolute, named after the app), `temp_dir`, and `create_directories` with
    nesting, non-ASCII names and a file in the way.
- **Where.** Tests run on Windows (MSVC, clang-cl, ASan) and on an Android device; CI runs them on
  Linux and macOS.
- **No benchmarks or fuzz targets:** these are thin wrappers over system calls, and nothing here
  parses untrusted input.

## Not yet

- **System-wide directories** for services (`ProgramData`, `/var/lib` outside systemd), with the
  service host (stage 13).
