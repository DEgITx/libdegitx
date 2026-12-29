#include <degitx/core/platform.hpp>
#include <degitx/core/utf8.hpp>
#include <degitx/sys/file.hpp>
#include <degitx/sys/paths.hpp>
#include <degitx/sys/platform/file_platform.hpp>
#include <degitx/sys/random.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace degitx::sys {
namespace {

constexpr std::size_t kFirstChunk = 4096;
constexpr std::size_t kCopyChunk = std::size_t{256} * 1024;

Error limit_error(std::string_view path, std::size_t max_size) {
    return Error{Errc::limit_exceeded,
                 std::format("reading '{}': larger than the limit of {} bytes", path, max_size)};
}

std::string temporary_name(std::string_view path) {
    return std::format("{}.{:016x}.tmp", path, secure_random_u64());
}

// The end of a replacement: makes `file`, written as `temp`, durable if that is asked for, and puts
// it at `path`. If that fails, or `written` says that writing did, the temporary file is removed.
Status finish_replacement(File file, const std::string& temp, std::string_view path, Status written,
                          Durability durability) {
    Status status = std::move(written);
    if (status && durability == Durability::synced) {
        status = file.sync();
    }
    if (status) {
        status = file.close();
    }
    if (status) {
        status = rename_file(temp, path);
    }
    if (!status) {
        file = File{}; // closed before removing: Windows cannot delete an open file otherwise
        static_cast<void>(remove_file(temp));
        return status;
    }
    return durability == Durability::synced ? detail::sync_parent_directory(path) : Status{};
}

Status copy_contents(File& from, File& to) {
    std::vector<std::byte> buffer(kCopyChunk);
    for (;;) {
        DEGITX_TRY_ASSIGN(const std::size_t count, from.read(buffer));
        if (count == 0) {
            return {};
        }
        DEGITX_TRY(to.write(std::span<const std::byte>(buffer).first(count)));
    }
}

// A path for a message: up to a NUL byte in it.
std::string_view printable(std::string_view path) noexcept {
    return path.substr(0, path.find('\0'));
}

// For std::filesystem, whose path would throw on these instead of failing.
Status check_path(std::string_view path) {
    if (path.empty() || path.find('\0') != std::string_view::npos || !utf8_is_valid(path)) {
        return Error{Errc::invalid_argument, "invalid path"};
    }
    return {};
}

std::filesystem::path to_fs_path(std::string_view path) {
    return {std::u8string(path.begin(), path.end())};
}

Status to_status(std::error_code code) {
    if (!code) {
        return {};
    }
    // system_category holds the native code: GetLastError() values on Windows, errno elsewhere.
    if (DEGITX_OS_WINDOWS && code.category() == std::system_category()) {
        return Error::from_win32(static_cast<std::uint32_t>(code.value()));
    }
    return Error::from_errno(code.value());
}

} // namespace

Result<std::string> read_file(std::string_view path, std::size_t max_size) {
    DEGITX_TRY_ASSIGN(File file, File::open(path, OpenMode::read));
    // The size is a hint: files in /proc report 0, a file may grow while it is read.
    std::size_t capacity = kFirstChunk;
    if (const Result<std::uint64_t> size = file.size(); size && *size > 0) {
        if (*size > max_size) {
            return limit_error(path, max_size);
        }
        capacity = static_cast<std::size_t>(*size) + 1; // + 1 to see the end without growing
    }
    // Reading max_size + 1 bytes is enough to detect an oversized file.
    const std::size_t ceiling =
        max_size == std::numeric_limits<std::size_t>::max() ? max_size : max_size + 1;

    std::string out;
    std::size_t used = 0;
    for (;;) {
        if (used == out.size()) {
            if (used > max_size) {
                return limit_error(path, max_size);
            }
            std::size_t next = capacity;
            if (used != 0) {
                next = used > std::numeric_limits<std::size_t>::max() / 2
                           ? std::numeric_limits<std::size_t>::max()
                           : used * 2;
            }
            out.resize(std::min(next, ceiling));
        }
        const auto free = std::as_writable_bytes(std::span(out).subspan(used));
        Result<std::size_t> count = file.read(free);
        if (!count) {
            return std::move(count).error().with_context("reading '{}'", path);
        }
        if (*count == 0) {
            break;
        }
        used += *count;
    }
    if (used > max_size) {
        return limit_error(path, max_size);
    }
    out.resize(used);
    return out;
}

Status write_file(std::string_view path, std::string_view bytes) {
    DEGITX_TRY_ASSIGN(File file, File::open(path, OpenMode::write));
    Status status = file.write(bytes);
    if (status) {
        status = file.close();
    }
    if (!status) {
        return std::move(status).error().with_context("writing '{}'", path);
    }
    return {};
}

Status write_file_atomic(std::string_view path, std::string_view bytes, FileAccess access) {
    const std::string temp = temporary_name(path);
    DEGITX_TRY_ASSIGN(File file, detail::create_like(temp, path, access));
    Status written = file.write(bytes);
    Status status =
        finish_replacement(std::move(file), temp, path, std::move(written), Durability::synced);
    if (!status) {
        return std::move(status).error().with_context("replacing '{}'", path);
    }
    return {};
}

Status copy_file(std::string_view from, std::string_view to, Durability durability) {
    DEGITX_TRY_ASSIGN(File source, File::open(from, OpenMode::read));
    const std::string temp = temporary_name(to);
    DEGITX_TRY_ASSIGN(File copy, detail::create_like(temp, from, FileAccess::standard));
    Status written = copy_contents(source, copy);
    Status status = finish_replacement(std::move(copy), temp, to, std::move(written), durability);
    if (!status) {
        return std::move(status).error().with_context("copying '{}' to '{}'", from, to);
    }
    return {};
}

Status remove_all(std::string_view path) {
    Status status = check_path(path);
    if (status) {
        std::error_code code;
        std::filesystem::remove_all(to_fs_path(path), code);
        status = to_status(code);
    }
    if (!status) {
        return std::move(status).error().with_context("removing '{}' with its contents",
                                                      printable(path));
    }
    return {};
}

Status create_directories(std::string_view path) {
    Status status = check_path(path);
    if (status) {
        std::error_code code;
        std::filesystem::create_directories(to_fs_path(path), code);
        status = to_status(code);
    }
    if (!status) {
        return std::move(status).error().with_context("creating directory '{}'", printable(path));
    }
    return {};
}

Result<FileTree> list_files(std::string_view directory) {
    // A directory still to be listed. A stack of them rather than recursion: the depth is whatever
    // is on the disk.
    struct Pending {
        std::string relative_path;
        std::string path;
    };
    FileTree tree;
    std::vector<Pending> pending;
    pending.push_back({.relative_path = {}, .path = std::string(directory)});
    while (!pending.empty()) {
        const Pending current = std::move(pending.back());
        pending.pop_back();
        DEGITX_TRY_ASSIGN(const std::vector<DirectoryEntry> entries, list_directory(current.path));
        const std::size_t first_subdirectory = pending.size();
        for (const DirectoryEntry& entry : entries) {
            std::string path = join_path(current.path, entry.name);
            if (entry.type == FileType::directory) {
                pending.push_back({.relative_path = join_path(current.relative_path, entry.name),
                                   .path = std::move(path)});
                continue;
            }
            // The size is asked of the file itself: Windows has one in the directory too, which
            // is out of date while the file is being written.
            const Result<FileInfo> info = file_info(path);
            if (!info && (entry.type != FileType::symlink || info.error() != Errc::not_found)) {
                return info.error();
            }
            if (!info || info->type != FileType::file) {
                tree.skipped.push_back(std::move(path));
                continue;
            }
            tree.files.push_back({.relative_path = join_path(current.relative_path, entry.name),
                                  .path = std::move(path),
                                  .size = info->size,
                                  .modified = info->modified});
        }
        // Taken from the back: the first by name goes last.
        std::reverse(pending.begin() + static_cast<std::ptrdiff_t>(first_subdirectory),
                     pending.end());
    }
    return tree;
}

} // namespace degitx::sys
