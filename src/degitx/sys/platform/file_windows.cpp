#include <degitx/sys/error.hpp>
#include <degitx/sys/file.hpp>
#include <degitx/sys/mapped_file.hpp>
#include <degitx/sys/platform/file_platform.hpp>
#include <degitx/sys/platform/windows.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <format>
#include <optional>
#include <ratio>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace degitx::sys {
namespace {

// ReadFile / WriteFile take a DWORD count.
constexpr std::size_t kMaxChunk = std::size_t{1} << 30U;

constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

// Offsets and sizes are signed in the file API; WriteFile takes all ones for "at the end".
Status check_offset(std::uint64_t value) {
    if (!std::in_range<LONGLONG>(value)) {
        return Error{Errc::invalid_argument,
                     std::format("{} bytes is past the largest file offset", value)};
    }
    return {};
}

OVERLAPPED at_offset(std::uint64_t offset) noexcept {
    OVERLAPPED position{};
    position.Offset = static_cast<DWORD>(offset);
    position.OffsetHigh = static_cast<DWORD>(offset >> 32U);
    return position;
}

constexpr std::uint64_t join_size(DWORD high, DWORD low) noexcept {
    return (std::uint64_t{high} << 32U) | low;
}

FileType type_of(DWORD attributes) noexcept {
    if ((attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return FileType::directory;
    }
    return (attributes & FILE_ATTRIBUTE_DEVICE) != 0 ? FileType::other : FileType::file;
}

// FILETIME counts 100 ns from 1601.
std::chrono::system_clock::time_point to_time(FILETIME time) noexcept {
    using Ticks = std::chrono::duration<std::int64_t, std::ratio<1, 10'000'000>>;
    constexpr std::int64_t kTicksTo1970 = 116'444'736'000'000'000;
    const std::uint64_t ticks = join_size(time.dwHighDateTime, time.dwLowDateTime);
    if (ticks == 0) {
        return {}; // the file system does not keep it
    }
    return std::chrono::system_clock::time_point(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            Ticks(static_cast<std::int64_t>(ticks) - kTicksTo1970)));
}

// WIN32_FILE_ATTRIBUTE_DATA and BY_HANDLE_FILE_INFORMATION name these fields alike.
template <class Attributes>
FileInfo info_of(const Attributes& found) noexcept {
    const FileType type = type_of(found.dwFileAttributes);
    return FileInfo{
        .type = type,
        .size = type == FileType::file ? join_size(found.nFileSizeHigh, found.nFileSizeLow) : 0,
        .modified = to_time(found.ftLastWriteTime)};
}

// What `path` leads to; on failure GetLastError() tells why.
bool query(const wchar_t* path, FileInfo& info) noexcept {
    WIN32_FILE_ATTRIBUTE_DATA found{};
    if (::GetFileAttributesExW(path, GetFileExInfoStandard, &found) == 0) {
        return false;
    }
    if ((found.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        info = info_of(found);
        return true;
    }
    // Those are a link's own attributes; opening it follows it. FILE_FLAG_BACKUP_SEMANTICS lets a
    // directory be opened.
    HANDLE target = ::CreateFileW(path, FILE_READ_ATTRIBUTES, kShareAll, nullptr, OPEN_EXISTING,
                                  FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (target == INVALID_HANDLE_VALUE) {
        return false;
    }
    BY_HANDLE_FILE_INFORMATION opened{};
    const BOOL known = ::GetFileInformationByHandle(target, &opened);
    const DWORD error = ::GetLastError();
    ::CloseHandle(target);
    ::SetLastError(error);
    if (known == 0) {
        return false;
    }
    info = info_of(opened);
    return true;
}

// Reparse points are links only under these two tags: others mark files that are ordinary to
// whoever opens them (kept in the cloud, deduplicated, compressed).
bool is_link(const WIN32_FIND_DATAW& entry) noexcept {
    return (entry.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 &&
           (entry.dwReserved0 == IO_REPARSE_TAG_SYMLINK ||
            entry.dwReserved0 == IO_REPARSE_TAG_MOUNT_POINT);
}

// Closes a search handle on scope exit (FindClose, not CloseHandle).
class FindHandle {
public:
    explicit FindHandle(HANDLE handle) noexcept : handle_(handle) {}
    FindHandle(const FindHandle&) = delete;
    FindHandle& operator=(const FindHandle&) = delete;
    FindHandle(FindHandle&&) = delete;
    FindHandle& operator=(FindHandle&&) = delete;
    ~FindHandle() {
        if (handle_ != INVALID_HANDLE_VALUE) {
            ::FindClose(handle_);
        }
    }
    [[nodiscard]] HANDLE get() const noexcept { return handle_; }

private:
    HANDLE handle_;
};

} // namespace

Result<File> File::open(std::string_view path, OpenMode mode) {
    detail::WideText wide;
    DEGITX_TRY(wide.assign(path));
    DWORD access = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
    DWORD disposition = OPEN_EXISTING;
    switch (mode) {
    case OpenMode::read:
        access |= GENERIC_READ;
        break;
    case OpenMode::write:
        access |= GENERIC_WRITE;
        disposition = CREATE_ALWAYS;
        break;
    case OpenMode::append:
        // Without FILE_WRITE_DATA every write goes to the end, like O_APPEND.
        access |= FILE_APPEND_DATA;
        disposition = OPEN_ALWAYS;
        break;
    case OpenMode::create_new:
        access |= GENERIC_WRITE;
        disposition = CREATE_NEW;
        break;
    case OpenMode::read_write:
        access |= GENERIC_READ | GENERIC_WRITE;
        disposition = OPEN_ALWAYS;
        break;
    }
    // Null security attributes: the handle is not inherited by child processes.
    HANDLE handle = ::CreateFileW(wide.c_str(), access, kShareAll, nullptr, disposition,
                                  FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        return last_os_error().with_context("opening '{}'", path);
    }
    return File(detail::from_handle(handle));
}

// NOLINTNEXTLINE(readability-make-member-function-const): changes the file
Result<std::size_t> File::read(std::span<std::byte> buffer) {
    DWORD count = 0;
    const auto chunk = static_cast<DWORD>(std::min(buffer.size(), kMaxChunk));
    if (::ReadFile(detail::to_handle(handle_), buffer.data(), chunk, &count, nullptr) == 0) {
        const DWORD error = ::GetLastError();
        if (error == ERROR_BROKEN_PIPE || error == ERROR_HANDLE_EOF) {
            return std::size_t{0}; // the writer of a pipe closed it: the end
        }
        return Error::from_win32(error);
    }
    return std::size_t{count};
}

// NOLINTNEXTLINE(readability-make-member-function-const): changes the file
Status File::write(std::span<const std::byte> data) {
    while (!data.empty()) {
        DWORD count = 0;
        const auto chunk = static_cast<DWORD>(std::min(data.size(), kMaxChunk));
        if (::WriteFile(detail::to_handle(handle_), data.data(), chunk, &count, nullptr) == 0) {
            return last_os_error();
        }
        data = data.subspan(count);
    }
    return {};
}

Result<std::size_t> File::read_at(std::uint64_t offset, std::span<std::byte> buffer) const {
    std::size_t done = 0;
    while (done < buffer.size()) {
        DEGITX_TRY(check_offset(offset + done));
        OVERLAPPED position = at_offset(offset + done);
        DWORD count = 0;
        const auto chunk = static_cast<DWORD>(std::min(buffer.size() - done, kMaxChunk));
        if (::ReadFile(detail::to_handle(handle_), buffer.data() + done, chunk, &count,
                       &position) == 0) {
            const DWORD error = ::GetLastError();
            if (error == ERROR_HANDLE_EOF) {
                break;
            }
            return Error::from_win32(error);
        }
        if (count == 0) {
            break;
        }
        done += count;
    }
    return done;
}

// NOLINTNEXTLINE(readability-make-member-function-const): changes the file
Status File::write_at(std::uint64_t offset, std::span<const std::byte> data) {
    while (!data.empty()) {
        DEGITX_TRY(check_offset(offset));
        OVERLAPPED position = at_offset(offset);
        DWORD count = 0;
        const auto chunk = static_cast<DWORD>(std::min(data.size(), kMaxChunk));
        if (::WriteFile(detail::to_handle(handle_), data.data(), chunk, &count, &position) == 0) {
            return last_os_error();
        }
        data = data.subspan(count);
        offset += count;
    }
    return {};
}

// NOLINTNEXTLINE(readability-make-member-function-const): changes the file
Status File::resize(std::uint64_t size) {
    DEGITX_TRY(check_offset(size));
    FILE_END_OF_FILE_INFO end{};
    end.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    if (::SetFileInformationByHandle(detail::to_handle(handle_), FileEndOfFileInfo, &end,
                                     sizeof(end)) == 0) {
        return last_os_error();
    }
    return {};
}

// NOLINTNEXTLINE(readability-make-member-function-const): changes the file
Status File::sync() {
    if (::FlushFileBuffers(detail::to_handle(handle_)) == 0) {
        return last_os_error();
    }
    return {};
}

Result<std::uint64_t> File::size() const {
    LARGE_INTEGER size{};
    if (::GetFileSizeEx(detail::to_handle(handle_), &size) == 0) {
        return last_os_error();
    }
    return static_cast<std::uint64_t>(size.QuadPart);
}

Status File::close() {
    if (!is_open()) {
        return {};
    }
    HANDLE handle = detail::to_handle(std::exchange(handle_, kInvalidHandle));
    if (::CloseHandle(handle) == 0) {
        return last_os_error();
    }
    return {};
}

void File::close_quietly() noexcept {
    if (is_open()) {
        ::CloseHandle(detail::to_handle(std::exchange(handle_, kInvalidHandle)));
    }
}

Status rename_file(std::string_view from, std::string_view to) {
    detail::WideText wide_from;
    DEGITX_TRY(wide_from.assign(from));
    detail::WideText wide_to;
    DEGITX_TRY(wide_to.assign(to));
    if (::MoveFileExW(wide_from.c_str(), wide_to.c_str(),
                      MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) == 0) {
        return last_os_error().with_context("renaming '{}' to '{}'", from, to);
    }
    return {};
}

Status remove_file(std::string_view path) {
    detail::WideText wide;
    DEGITX_TRY(wide.assign(path));
    if (::DeleteFileW(wide.c_str()) == 0) {
        return last_os_error().with_context("removing '{}'", path);
    }
    return {};
}

Result<FileInfo> file_info(std::string_view path) {
    detail::WideText wide;
    DEGITX_TRY(wide.assign(path));
    FileInfo info;
    if (!query(wide.c_str(), info)) {
        return last_os_error().with_context("reading the attributes of '{}'", path);
    }
    return info;
}

std::optional<FileInfo> try_file_info(std::string_view path) {
    detail::WideText wide;
    FileInfo info;
    if (!wide.assign(path) || !query(wide.c_str(), info)) {
        return std::nullopt;
    }
    return info;
}

Result<std::vector<DirectoryEntry>> list_directory(std::string_view path) {
    if (path.empty()) {
        // The pattern would name the root of the current drive.
        return Error::from_win32(ERROR_PATH_NOT_FOUND).with_context("listing directory ''");
    }
    DEGITX_TRY_ASSIGN(std::u16string pattern, detail::to_wide(path));
    if (std::u16string_view(u"/\\:").find(pattern.back()) == std::u16string_view::npos) {
        pattern += u'\\'; // not after "C:", which is the current directory of that drive
    }
    pattern += u'*';
    WIN32_FIND_DATAW entry{};
    const FindHandle search(::FindFirstFileExW(detail::wide_ptr(std::as_const(pattern)),
                                               FindExInfoBasic, &entry, FindExSearchNameMatch,
                                               nullptr, FIND_FIRST_EX_LARGE_FETCH));
    std::vector<DirectoryEntry> entries;
    if (search.get() == INVALID_HANDLE_VALUE) {
        if (::GetLastError() == ERROR_FILE_NOT_FOUND) {
            return entries; // an empty drive: elsewhere there is at least "."
        }
        return last_os_error().with_context("listing directory '{}'", path);
    }
    do {
        std::string name = utf16_to_utf8_lossy(std::u16string_view(
            reinterpret_cast<const char16_t*>(static_cast<const wchar_t*>(entry.cFileName))));
        if (name == "." || name == "..") {
            continue;
        }
        const FileType type = is_link(entry) ? FileType::symlink : type_of(entry.dwFileAttributes);
        entries.push_back(DirectoryEntry{.name = std::move(name), .type = type});
    } while (::FindNextFileW(search.get(), &entry) != 0);
    if (::GetLastError() != ERROR_NO_MORE_FILES) {
        return last_os_error().with_context("listing directory '{}'", path);
    }
    std::ranges::sort(entries, {}, &DirectoryEntry::name);
    return entries;
}

Result<File> detail::create_like(std::string_view path, std::string_view /*like*/,
                                 FileAccess /*access*/) {
    return File::open(path, OpenMode::create_new);
}

Status detail::sync_parent_directory(std::string_view /*path*/) {
    return {};
}

Result<MappedFile> MappedFile::open(std::string_view path) {
    detail::WideText wide;
    DEGITX_TRY(wide.assign(path));
    const detail::UniqueHandle file(::CreateFileW(wide.c_str(), GENERIC_READ, kShareAll, nullptr,
                                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (file.get() == INVALID_HANDLE_VALUE) {
        return last_os_error().with_context("opening '{}'", path);
    }
    LARGE_INTEGER size{};
    if (::GetFileSizeEx(file.get(), &size) == 0) {
        return last_os_error().with_context("mapping '{}'", path);
    }
    if (size.QuadPart == 0) {
        return MappedFile{}; // CreateFileMapping rejects empty files
    }
    if (!std::in_range<std::size_t>(size.QuadPart)) {
        // 32-bit targets: the file does not fit into the address space.
        return Error{Errc::limit_exceeded,
                     std::format("mapping '{}': the file is larger than the address space", path)};
    }
    const detail::UniqueHandle mapping(
        ::CreateFileMappingW(file.get(), nullptr, PAGE_READONLY, 0, 0, nullptr));
    if (mapping.get() == nullptr) {
        return last_os_error().with_context("mapping '{}'", path);
    }
    // The view keeps the mapping and the file alive after both handles are closed.
    const void* view = ::MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, 0);
    if (view == nullptr) {
        return last_os_error().with_context("mapping '{}'", path);
    }
    return MappedFile(static_cast<const std::byte*>(view), static_cast<std::size_t>(size.QuadPart));
}

void MappedFile::unmap() noexcept {
    if (data_ != nullptr) {
        ::UnmapViewOfFile(data_);
        data_ = nullptr;
        size_ = 0;
    }
}

} // namespace degitx::sys
