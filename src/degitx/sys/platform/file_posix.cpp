#include <degitx/core/platform.hpp>
#include <degitx/sys/error.hpp>
#include <degitx/sys/file.hpp>
#include <degitx/sys/mapped_file.hpp>
#include <degitx/sys/platform/file_platform.hpp>
#include <degitx/sys/platform/posix.hpp>

#include <dirent.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace degitx::sys {
namespace {

// read / write may transfer less than asked above this; keep requests within ssize_t.
constexpr std::size_t kMaxChunk = std::size_t{1} << 30U;

int to_fd(NativeHandle handle) noexcept {
    return static_cast<int>(handle);
}

// An offset or a size for a call that takes off_t, which is signed.
Result<off_t> to_off_t(std::uint64_t value) {
    if (!std::in_range<off_t>(value)) {
        return Error{Errc::invalid_argument,
                     std::format("{} bytes is past the largest file offset", value)};
    }
    return static_cast<off_t>(value);
}

FileType type_of(unsigned mode) noexcept { // st_mode is not always a mode_t (32-bit Android)
    switch (mode & S_IFMT) {
    case S_IFREG:
        return FileType::file;
    case S_IFDIR:
        return FileType::directory;
    case S_IFLNK:
        return FileType::symlink;
    default:
        return FileType::other;
    }
}

FileInfo info_of(const struct stat& info) noexcept {
#if DEGITX_OS_APPLE
    const timespec& written = info.st_mtimespec;
#else
    const timespec& written = info.st_mtim;
#endif
    const FileType type = type_of(info.st_mode);
    return FileInfo{
        .type = type,
        .size = type == FileType::file ? static_cast<std::uint64_t>(info.st_size) : 0,
        .modified = std::chrono::system_clock::time_point(
            std::chrono::duration_cast<std::chrono::system_clock::duration>(
                std::chrono::seconds(written.tv_sec) + std::chrono::nanoseconds(written.tv_nsec)))};
}

struct CloseDirectory {
    void operator()(DIR* directory) const noexcept { ::closedir(directory); }
};

// The type readdir gives with the name; nullopt when the file system does not tell.
std::optional<FileType> type_of(const dirent& entry) noexcept {
    switch (entry.d_type) {
    case DT_UNKNOWN:
        return std::nullopt;
    case DT_REG:
        return FileType::file;
    case DT_DIR:
        return FileType::directory;
    case DT_LNK:
        return FileType::symlink;
    default:
        return FileType::other;
    }
}

} // namespace

Result<File> File::open(std::string_view path, OpenMode mode) {
    detail::CText c_path;
    DEGITX_TRY(c_path.assign(path));
    int flags = O_CLOEXEC;
    switch (mode) {
    case OpenMode::read:
        flags |= O_RDONLY;
        break;
    case OpenMode::write:
        flags |= O_WRONLY | O_CREAT | O_TRUNC;
        break;
    case OpenMode::append:
        flags |= O_WRONLY | O_CREAT | O_APPEND;
        break;
    case OpenMode::create_new:
        flags |= O_WRONLY | O_CREAT | O_EXCL;
        break;
    case OpenMode::read_write:
        flags |= O_RDWR | O_CREAT;
        break;
    }
    const int fd = detail::open_fd(c_path.c_str(), flags, 0666);
    if (fd < 0) {
        return last_os_error().with_context("opening '{}'", path);
    }
    return File(static_cast<NativeHandle>(fd));
}

// NOLINTNEXTLINE(readability-make-member-function-const): changes the file
Result<std::size_t> File::read(std::span<std::byte> buffer) {
    const std::size_t chunk = std::min(buffer.size(), kMaxChunk);
    const ssize_t count =
        detail::retry_on_eintr([&] { return ::read(to_fd(handle_), buffer.data(), chunk); });
    if (count < 0) {
        return last_os_error();
    }
    return static_cast<std::size_t>(count);
}

// NOLINTNEXTLINE(readability-make-member-function-const): changes the file
Status File::write(std::span<const std::byte> data) {
    while (!data.empty()) {
        const std::size_t chunk = std::min(data.size(), kMaxChunk);
        const ssize_t count =
            detail::retry_on_eintr([&] { return ::write(to_fd(handle_), data.data(), chunk); });
        if (count < 0) {
            return last_os_error();
        }
        data = data.subspan(static_cast<std::size_t>(count));
    }
    return {};
}

Result<std::size_t> File::read_at(std::uint64_t offset, std::span<std::byte> buffer) const {
    std::size_t done = 0;
    while (done < buffer.size()) {
        DEGITX_TRY_ASSIGN(const off_t position, to_off_t(offset + done));
        const std::size_t chunk = std::min(buffer.size() - done, kMaxChunk);
        const ssize_t count = detail::retry_on_eintr(
            [&] { return ::pread(to_fd(handle_), buffer.data() + done, chunk, position); });
        if (count < 0) {
            return last_os_error();
        }
        if (count == 0) {
            break;
        }
        done += static_cast<std::size_t>(count);
    }
    return done;
}

// NOLINTNEXTLINE(readability-make-member-function-const): changes the file
Status File::write_at(std::uint64_t offset, std::span<const std::byte> data) {
    while (!data.empty()) {
        DEGITX_TRY_ASSIGN(const off_t position, to_off_t(offset));
        const std::size_t chunk = std::min(data.size(), kMaxChunk);
        const ssize_t count = detail::retry_on_eintr(
            [&] { return ::pwrite(to_fd(handle_), data.data(), chunk, position); });
        if (count < 0) {
            return last_os_error();
        }
        data = data.subspan(static_cast<std::size_t>(count));
        offset += static_cast<std::uint64_t>(count);
    }
    return {};
}

// NOLINTNEXTLINE(readability-make-member-function-const): changes the file
Status File::resize(std::uint64_t size) {
    DEGITX_TRY_ASSIGN(const off_t length, to_off_t(size));
    if (detail::retry_on_eintr([&] { return ::ftruncate(to_fd(handle_), length); }) != 0) {
        return last_os_error();
    }
    return {};
}

// NOLINTNEXTLINE(readability-make-member-function-const): changes the file
Status File::sync() {
#if DEGITX_OS_APPLE
    // fsync only reaches the drive's cache on Apple platforms; F_FULLFSYNC flushes it. Some file
    // systems (network, FAT) do not support it: fall back to fsync there.
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
    if (detail::retry_on_eintr([&] { return ::fcntl(to_fd(handle_), F_FULLFSYNC); }) == 0) {
        return {};
    }
#endif
    if (detail::retry_on_eintr([&] { return ::fsync(to_fd(handle_)); }) != 0) {
        return last_os_error();
    }
    return {};
}

Result<std::uint64_t> File::size() const {
    struct stat info{};
    if (::fstat(to_fd(handle_), &info) != 0) {
        return last_os_error();
    }
    return static_cast<std::uint64_t>(info.st_size);
}

Status File::close() {
    if (!is_open()) {
        return {};
    }
    const int fd = to_fd(std::exchange(handle_, kInvalidHandle));
    // After EINTR the descriptor is closed on Linux and must not be closed again.
    if (::close(fd) != 0 && errno != EINTR) {
        return last_os_error();
    }
    return {};
}

void File::close_quietly() noexcept {
    if (is_open()) {
        ::close(to_fd(std::exchange(handle_, kInvalidHandle)));
    }
}

Status rename_file(std::string_view from, std::string_view to) {
    detail::CText c_from;
    DEGITX_TRY(c_from.assign(from));
    detail::CText c_to;
    DEGITX_TRY(c_to.assign(to));
    if (::rename(c_from.c_str(), c_to.c_str()) != 0) {
        return last_os_error().with_context("renaming '{}' to '{}'", from, to);
    }
    return {};
}

Status remove_file(std::string_view path) {
    detail::CText c_path;
    DEGITX_TRY(c_path.assign(path));
    if (::unlink(c_path.c_str()) != 0) {
        return last_os_error().with_context("removing '{}'", path);
    }
    return {};
}

Result<FileInfo> file_info(std::string_view path) {
    detail::CText c_path;
    DEGITX_TRY(c_path.assign(path));
    struct stat info{};
    if (::stat(c_path.c_str(), &info) != 0) {
        return last_os_error().with_context("reading the attributes of '{}'", path);
    }
    return info_of(info);
}

std::optional<FileInfo> try_file_info(std::string_view path) {
    detail::CText c_path;
    struct stat info{};
    if (!c_path.assign(path) || ::stat(c_path.c_str(), &info) != 0) {
        return std::nullopt;
    }
    return info_of(info);
}

Result<std::vector<DirectoryEntry>> list_directory(std::string_view path) {
    detail::CText c_path;
    DEGITX_TRY(c_path.assign(path));
    const std::unique_ptr<DIR, CloseDirectory> directory(::opendir(c_path.c_str()));
    if (directory == nullptr) {
        return last_os_error().with_context("listing directory '{}'", path);
    }
    const int directory_fd = ::dirfd(directory.get());
    if (directory_fd < 0) {
        return last_os_error().with_context("listing directory '{}'", path);
    }
    std::vector<DirectoryEntry> entries;
    for (;;) {
        errno = 0; // the only way to tell the end from an error
        // NOLINTNEXTLINE(concurrency-mt-unsafe): the stream belongs to this call
        const dirent* entry = ::readdir(directory.get());
        if (entry == nullptr) {
            if (errno != 0) {
                return last_os_error().with_context("listing directory '{}'", path);
            }
            break;
        }
        const char* name = static_cast<const char*>(entry->d_name);
        if (std::string_view(name) == "." || std::string_view(name) == "..") {
            continue;
        }
        std::optional<FileType> type = type_of(*entry);
        if (!type) {
            struct stat info{};
            if (::fstatat(directory_fd, name, &info, AT_SYMLINK_NOFOLLOW) != 0) {
                if (errno == ENOENT) {
                    continue; // removed since it was read
                }
                return last_os_error().with_context("listing directory '{}'", path);
            }
            type = type_of(info.st_mode);
        }
        entries.push_back(DirectoryEntry{.name = name, .type = *type});
    }
    std::ranges::sort(entries, {}, &DirectoryEntry::name);
    return entries;
}

Result<File> detail::create_like(std::string_view path, std::string_view like, FileAccess access) {
    CText c_path;
    DEGITX_TRY(c_path.assign(path));
    CText c_like;
    DEGITX_TRY(c_like.assign(like));
    mode_t mode = access == FileAccess::owner_only ? 0600 : 0666;
    bool exact = false; // `mode` is what the file must end up with, whatever the umask
    if (access == FileAccess::standard) {
        struct stat info{};
        if (::stat(c_like.c_str(), &info) == 0) {
            // Without the set-user-id bits: the new file may have another owner.
            mode = static_cast<mode_t>(info.st_mode & 0777U);
            exact = true;
        } else if (errno != ENOENT) {
            return last_os_error().with_context("reading the permissions of '{}'", like);
        }
    }
    // Opened with `mode` at once: a descriptor another process got while the file was still open
    // to it would go on reading after a later fchmod.
    const int fd = open_fd(c_path.c_str(), O_CLOEXEC | O_WRONLY | O_CREAT | O_EXCL, mode);
    if (fd < 0) {
        return last_os_error().with_context("opening '{}'", path);
    }
    if (exact && ::fchmod(fd, mode) != 0) {
        Error error = last_os_error().with_context("copying the permissions of '{}'", like);
        ::close(fd);
        ::unlink(c_path.c_str());
        return error;
    }
    return File::adopt(static_cast<NativeHandle>(fd));
}

Status detail::sync_parent_directory(std::string_view path) {
    const std::size_t slash = path.rfind('/');
    std::string_view directory = ".";
    if (slash == 0) {
        directory = "/";
    } else if (slash != std::string_view::npos) {
        directory = path.substr(0, slash);
    }
    CText c_directory;
    DEGITX_TRY(c_directory.assign(directory));
    const int fd = open_fd(c_directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        return last_os_error().with_context("opening directory '{}'", directory);
    }
    Status status;
    // Some file systems cannot sync a directory (EINVAL); the rename is then as durable as it gets.
    if (::fsync(fd) != 0 && errno != EINVAL) {
        status = last_os_error().with_context("syncing directory '{}'", directory);
    }
    ::close(fd);
    return status;
}

Result<MappedFile> MappedFile::open(std::string_view path) {
    detail::CText c_path;
    DEGITX_TRY(c_path.assign(path));
    const int fd = detail::open_fd(c_path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return last_os_error().with_context("opening '{}'", path);
    }
    struct stat info{};
    if (::fstat(fd, &info) != 0) {
        Error error = last_os_error().with_context("mapping '{}'", path);
        ::close(fd);
        return error;
    }
    if (info.st_size == 0) {
        ::close(fd);
        return MappedFile{}; // mmap rejects a zero length
    }
    if (!std::in_range<std::size_t>(info.st_size)) {
        ::close(fd); // 32-bit targets: the file does not fit into the address space
        return Error{Errc::limit_exceeded,
                     std::format("mapping '{}': the file is larger than the address space", path)};
    }
    const auto size = static_cast<std::size_t>(info.st_size);
    const void* view = ::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    // The mapping keeps the file alive; the descriptor is not needed any more.
    Error error = last_os_error();
    ::close(fd);
    if (view == MAP_FAILED) {
        return std::move(error).with_context("mapping '{}'", path);
    }
    return MappedFile(static_cast<const std::byte*>(view), size);
}

void MappedFile::unmap() noexcept {
    if (data_ != nullptr) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): munmap takes void*
        ::munmap(const_cast<std::byte*>(data_), size_);
        data_ = nullptr;
        size_ = 0;
    }
}

} // namespace degitx::sys
