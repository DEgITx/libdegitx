#pragma once

// Files: a RAII handle, whole-file reads and writes, positioned I/O, atomic replacement,
// directories.
//
//   DEGITX_TRY_ASSIGN(std::string text, sys::read_file("config.jsonc"));
//   DEGITX_TRY(sys::write_file_atomic("state.json", json::write(state)));
//
//   DEGITX_TRY_ASSIGN(sys::File log, sys::File::open("app.log", sys::OpenMode::append));
//   DEGITX_TRY(log.write("started\n"));
//
//   DEGITX_TRY_ASSIGN(sys::File part, sys::File::open("film.part", sys::OpenMode::read_write));
//   DEGITX_TRY(part.resize(total_size));
//   DEGITX_TRY(part.write_at(offset, chunk));
//
// Paths are UTF-8 on every platform (UTF-16 for the Windows API is internal); a path that is
// not valid UTF-8 on Windows, or contains a NUL byte, is Errc::invalid_argument. Relative paths
// are resolved by the OS against the current directory. Errors carry the OS code and name the
// operation and the path: "opening 'x.json': No such file or directory (posix 2)".
//
// Handles are not inherited by child processes. On Windows, files are opened with all sharing
// modes (read, write, delete), so other processes may rename or delete a file while it is open,
// as on POSIX.
//
// Thread-safety: a File is used by one thread at a time, except that read_at, write_at and size
// may be called from several threads at once; the free functions use only their arguments (but
// concurrent writers to the same path race, as with any file API).

#include <degitx/core/export.hpp>
#include <degitx/core/result.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace degitx::sys {

// A file descriptor (POSIX) or HANDLE (Windows) as an integer.
using NativeHandle = std::uintptr_t;

enum class OpenMode : std::uint8_t {
    read,       // an existing file, for reading
    write,      // created or truncated, for writing
    append,     // created if absent, every write goes to the end (O_APPEND / FILE_APPEND_DATA)
    create_new, // created, for writing; Errc::already_exists if the path exists
    read_write, // created if absent, the contents kept, for reading and writing
};

// Who may open a file this library creates.
enum class FileAccess : std::uint8_t {
    // Whoever the system lets by default: 0666 & ~umask on POSIX, the directory's ACL on Windows.
    standard,
    // The owner alone, for keys and other secrets: 0600 on POSIX. The same as `standard` on
    // Windows, where a directory of the user's profile is closed to other users already.
    owner_only,
};

class File {
public:
    // Opens or creates `path`; new files get the default permissions (0666 & ~umask on POSIX).
    [[nodiscard]] DEGITX_API static Result<File> open(std::string_view path, OpenMode mode);

    // Takes over an open handle: the File closes it.
    [[nodiscard]] static File adopt(NativeHandle handle) noexcept { return File(handle); }

    File() noexcept = default;
    File(File&& other) noexcept : handle_(std::exchange(other.handle_, kInvalidHandle)) {}
    File& operator=(File&& other) noexcept {
        if (this != &other) {
            close_quietly();
            handle_ = std::exchange(other.handle_, kInvalidHandle);
        }
        return *this;
    }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
    ~File() { close_quietly(); }

    [[nodiscard]] bool is_open() const noexcept { return handle_ != kInvalidHandle; }

    // Reads up to buffer.size() bytes at the current position; 0 means the end of the file.
    [[nodiscard]] DEGITX_API Result<std::size_t> read(std::span<std::byte> buffer);
    // Writes all of `data` (retrying short writes).
    [[nodiscard]] DEGITX_API Status write(std::span<const std::byte> data);
    [[nodiscard]] Status write(std::string_view bytes) {
        return write(std::as_bytes(std::span(bytes)));
    }

    // Positioned I/O: at `offset` from the start, wherever read() and write() stand. Those two
    // must not be mixed with it on one File: on Windows it moves their position. Not for a file
    // opened with OpenMode::append, whose writes go to the end on some systems.
    //
    // Fills `buffer`; fewer bytes mean that the file ends there.
    [[nodiscard]] DEGITX_API Result<std::size_t> read_at(std::uint64_t offset,
                                                         std::span<std::byte> buffer) const;
    // Writes all of `data`. Past the end the file grows; a gap reads as zeros.
    [[nodiscard]] DEGITX_API Status write_at(std::uint64_t offset, std::span<const std::byte> data);
    // Sets the size: cuts the file, or extends it with zeros. Where the file system can, the
    // added space is not written (nor, on most POSIX ones, reserved).
    [[nodiscard]] DEGITX_API Status resize(std::uint64_t size);

    // Makes written data and metadata durable: FlushFileBuffers / fsync (F_FULLFSYNC on Apple,
    // where fsync does not flush the drive cache). Slow: milliseconds on most storage.
    [[nodiscard]] DEGITX_API Status sync();
    // The current size in bytes.
    [[nodiscard]] DEGITX_API Result<std::uint64_t> size() const;
    // Closes the file, reporting errors (writes on network file systems may fail only here).
    // The destructor closes too, ignoring errors.
    [[nodiscard]] DEGITX_API Status close();

    [[nodiscard]] NativeHandle native_handle() const noexcept { return handle_; }

private:
    // -1 as a file descriptor, INVALID_HANDLE_VALUE as a HANDLE.
    static constexpr NativeHandle kInvalidHandle = (std::numeric_limits<NativeHandle>::max)();

    explicit File(NativeHandle handle) noexcept : handle_(handle) {}
    DEGITX_API void close_quietly() noexcept;

    NativeHandle handle_ = kInvalidHandle;
};

// The whole file. Errc::limit_exceeded if it is larger than `max_size` bytes. Works for files
// whose reported size is wrong (/proc, pipes): it reads until the end.
[[nodiscard]] DEGITX_API Result<std::string>
read_file(std::string_view path, std::size_t max_size = (std::numeric_limits<std::size_t>::max)());

// Creates or truncates `path` and writes `bytes`. Not durable and not atomic: after a crash the
// file may be empty or partial. Use write_file_atomic for state that must survive.
[[nodiscard]] DEGITX_API Status write_file(std::string_view path, std::string_view bytes);

// Replaces `path` with `bytes` so that readers and a crash at any point see either the old or
// the new content, never a mix:
//   1. writes a temporary file "<path>.<random>.tmp" in the same directory;
//   2. syncs it (File::sync);
//   3. renames it over `path` (rename / MoveFileExW with MOVEFILE_REPLACE_EXISTING |
//      MOVEFILE_WRITE_THROUGH);
//   4. on POSIX, syncs the directory so the rename itself is durable.
// An existing file's permission bits are kept (POSIX), unless `access` is owner_only, which
// closes the file to others whatever it was before. On failure the temporary file is removed; a
// crash may leave it behind. On Windows the replacement fails (Errc::permission_denied) while
// another process has `path` open without FILE_SHARE_DELETE.
[[nodiscard]] DEGITX_API Status write_file_atomic(std::string_view path, std::string_view bytes,
                                                  FileAccess access = FileAccess::standard);

// What of a finished operation a power cut may undo.
enum class Durability : std::uint8_t {
    synced,   // nothing: the data is on the disk (File::sync), which takes milliseconds
    unsynced, // whatever the OS had not written yet: for a file that can be made again
};

// Copies the file `from` to `to`, with its permission bits (POSIX). An existing `to` is replaced
// as by write_file_atomic: other programs never see it half copied, and a failure leaves it as it
// was. After a power cut that holds only for a synced copy.
[[nodiscard]] DEGITX_API Status copy_file(std::string_view from, std::string_view to,
                                          Durability durability = Durability::synced);

// Renames `from` to `to`, replacing an existing `to` atomically (same file system only).
[[nodiscard]] DEGITX_API Status rename_file(std::string_view from, std::string_view to);

// Removes a file. Errc::not_found if it does not exist.
[[nodiscard]] DEGITX_API Status remove_file(std::string_view path);

// Removes the file or the directory `path` with everything in it; a link itself, not what it leads
// to. Success if nothing is there. If it fails, part of the tree may be gone already.
[[nodiscard]] DEGITX_API Status remove_all(std::string_view path);

// Creates `path` and any missing parents; success if it already exists as a directory.
[[nodiscard]] DEGITX_API Status create_directories(std::string_view path);

enum class FileType : std::uint8_t {
    file,
    directory,
    symlink, // a symbolic link, or a junction on Windows; only in a DirectoryEntry
    other,   // a device, a pipe, a socket
};

struct FileInfo {
    FileType type = FileType::other;
    std::uint64_t size = 0; // in bytes; 0 unless `type` is file
    // The last write, by the clock of whoever wrote; the epoch if the file system does not tell. It
    // may be in the future, and a changed file may have the same one: file systems store it in
    // steps of up to 2 s.
    std::chrono::system_clock::time_point modified;
};

// What `path` leads to, symbolic links followed. Errc::not_found if nothing is there.
[[nodiscard]] DEGITX_API Result<FileInfo> file_info(std::string_view path);

// The same without the reason: nullopt if nothing is there, or the OS does not tell. For questions
// asked over and over, such as "has it changed yet?": with a path under 260 bytes neither answer
// allocates.
[[nodiscard]] DEGITX_API std::optional<FileInfo> try_file_info(std::string_view path);

// Whether something is at `path`. It may be gone by the time the answer is used: to read a file,
// open it and look at the error.
[[nodiscard]] inline bool exists(std::string_view path) {
    return try_file_info(path).has_value();
}

struct DirectoryEntry {
    std::string name; // the last component alone, without the directory
    // What the entry itself is: a link is a symlink whatever it leads to (file_info tells), so
    // a walk that enters only directories never goes round in a circle.
    FileType type = FileType::other;
};

// The entries of the directory `path`, without "." and "..", ordered by the bytes of their names:
// the same directory gives the same list on every system. Names that are not valid UTF-16 on
// Windows have U+FFFD in place of the invalid units (and cannot be opened by that name).
[[nodiscard]] DEGITX_API Result<std::vector<DirectoryEntry>> list_directory(std::string_view path);

struct TreeFile {
    std::string relative_path; // from the directory listed, separated by '/' on every system
    std::string path;          // where to open it
    std::uint64_t size = 0;
    std::chrono::system_clock::time_point modified; // as in FileInfo
};

struct FileTree {
    std::vector<TreeFile> files;
    // What is there and not in `files`, as paths to open: links to directories or to nothing, and
    // what is neither a file nor a directory.
    std::vector<std::string> skipped;
};

// The files under `directory`, at any depth: of each directory its own first, then those of its
// subdirectories, both ordered by the bytes of their names, so that the same tree gives the same
// list on every system. Directories without files leave no trace.
//
// A link to a file counts as that file; a link to a directory is not followed, since it may lead
// back to where it stands. Fails if any part of the tree cannot be read: an incomplete list would
// pass for the whole.
[[nodiscard]] DEGITX_API Result<FileTree> list_files(std::string_view directory);

} // namespace degitx::sys
