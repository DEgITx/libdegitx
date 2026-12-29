#include <degitx/core/platform.hpp>
#include <degitx/sys/file.hpp>
#include <degitx/sys/mapped_file.hpp>
#include <degitx/sys/paths.hpp>

#include <gtest/gtest.h>
#include <support/temp_dir.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace degitx::sys {
namespace {

using test::fs_path;
using test::TempDir;

std::string pattern(std::size_t size) {
    std::string text(size, '\0');
    for (std::size_t i = 0; i < size; ++i) {
        text[i] = static_cast<char>('a' + (i * 7 % 26));
    }
    return text;
}

TEST(FileTest, WriteAndReadBack) {
    const TempDir dir;
    const std::string path = dir.file("a.txt");
    ASSERT_TRUE(write_file(path, "hello\nworld"));
    EXPECT_EQ(read_file(path).value(), "hello\nworld");
    ASSERT_TRUE(write_file(path, "x")); // truncates
    EXPECT_EQ(read_file(path).value(), "x");
    ASSERT_TRUE(write_file(path, ""));
    EXPECT_EQ(read_file(path).value(), "");
    // Binary data, larger than the first read and not a power of two.
    const std::string big = pattern((std::size_t{1} << 20U) + 3) + std::string(5, '\0');
    ASSERT_TRUE(write_file(path, big));
    EXPECT_EQ(read_file(path).value(), big);
}

TEST(FileTest, ReadErrors) {
    const TempDir dir;
    const std::string missing = dir.file("missing.txt");
    const Result<std::string> result = read_file(missing);
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), Errc::not_found);
    EXPECT_TRUE(result.error().message().starts_with("opening '" + missing + "': "))
        << result.error().message();

    const std::string path = dir.file("ten.txt");
    ASSERT_TRUE(write_file(path, "0123456789"));
    EXPECT_EQ(read_file(path, 10).value(), "0123456789");
    const Result<std::string> limited = read_file(path, 9);
    ASSERT_FALSE(limited);
    EXPECT_EQ(limited.error().code(), Errc::limit_exceeded);
    EXPECT_EQ(limited.error().message(),
              "reading '" + path + "': larger than the limit of 9 bytes");
    EXPECT_EQ(read_file(path, 0).error().code(), Errc::limit_exceeded);

    const Result<std::string> nul = read_file(std::string_view("a\0b", 3));
    ASSERT_FALSE(nul);
    EXPECT_EQ(nul.error().code(), Errc::invalid_argument);
}

#if DEGITX_OS_LINUX || DEGITX_OS_ANDROID
TEST(FileTest, ReadsFilesWithoutASize) {
    // /proc files report a size of 0.
    const Result<std::string> status = read_file("/proc/self/status");
    ASSERT_TRUE(status) << status.error().message();
    EXPECT_NE(status->find("Pid:"), std::string::npos);
}
#endif

#if DEGITX_OS_WINDOWS
TEST(FileTest, InvalidUtf8PathOnWindows) {
    const Result<std::string> result = read_file("bad\xFF.txt");
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().code(), Errc::invalid_argument);
}
#endif

TEST(FileTest, NonAsciiPaths) {
    const TempDir dir;
    const std::string path = dir.file("\xD1\x82\xD0\xB5\xD1\x81\xD1\x82 \xF0\x9F\x98\x80.txt");
    ASSERT_TRUE(write_file(path, "ok"));
    EXPECT_TRUE(std::filesystem::exists(fs_path(path)));
    EXPECT_EQ(read_file(path).value(), "ok");
}

TEST(FileTest, OpenModes) {
    const TempDir dir;
    const std::string path = dir.file("log.txt");
    EXPECT_EQ(File::open(path, OpenMode::read).error().code(), Errc::not_found);
    {
        Result<File> file = File::open(path, OpenMode::create_new);
        ASSERT_TRUE(file);
        ASSERT_TRUE(file->write("one\n"));
        EXPECT_EQ(file->size().value(), 4U);
        ASSERT_TRUE(file->sync());
        ASSERT_TRUE(file->close());
        EXPECT_FALSE(file->is_open());
        EXPECT_TRUE(file->close()); // closing twice is harmless
    }
    EXPECT_EQ(File::open(path, OpenMode::create_new).error().code(), Errc::already_exists);
    {
        Result<File> file = File::open(path, OpenMode::append);
        ASSERT_TRUE(file);
        ASSERT_TRUE(file->write("two\n"));
    }
    EXPECT_EQ(read_file(path).value(), "one\ntwo\n");

    Result<File> file = File::open(path, OpenMode::read);
    ASSERT_TRUE(file);
    std::array<std::byte, 3> buffer{};
    std::string text;
    for (;;) {
        const Result<std::size_t> count = file->read(buffer);
        ASSERT_TRUE(count);
        if (*count == 0) {
            break;
        }
        text.append(reinterpret_cast<const char*>(buffer.data()), *count);
    }
    EXPECT_EQ(text, "one\ntwo\n");

    File moved = std::move(*file);
    EXPECT_TRUE(moved.is_open());
    EXPECT_FALSE(file->is_open()); // NOLINT(bugprone-use-after-move): moved-from state
    EXPECT_FALSE(File().is_open());
}

std::span<const std::byte> bytes_of(std::string_view text) {
    return std::as_bytes(std::span(text));
}

// Up to `size` bytes at `offset`, or the error's text.
std::string read_text_at(const File& file, std::uint64_t offset, std::size_t size) {
    std::string text(size, '?');
    const Result<std::size_t> count = file.read_at(offset, std::as_writable_bytes(std::span(text)));
    if (!count) {
        return count.error().message();
    }
    text.resize(*count);
    return text;
}

TEST(FileTest, ReadsAndWritesAtOffsets) {
    const TempDir dir;
    const std::string path = dir.file("part");
    {
        Result<File> file = File::open(path, OpenMode::read_write); // creates
        ASSERT_TRUE(file) << file.error().message();
        ASSERT_TRUE(file->write_at(4, bytes_of("efgh")));
        ASSERT_TRUE(file->write_at(0, bytes_of("abcd")));
        ASSERT_TRUE(file->write_at(2, bytes_of("CD")));
        ASSERT_TRUE(file->write_at(1000, {})); // nothing to write: does not grow
        EXPECT_EQ(file->size().value(), 8U);
        EXPECT_EQ(read_text_at(*file, 0, 8), "abCDefgh");
        EXPECT_EQ(read_text_at(*file, 5, 2), "fg");
        EXPECT_EQ(read_text_at(*file, 5, 100), "fgh"); // the end is not an error
        EXPECT_EQ(read_text_at(*file, 8, 1), "");
        EXPECT_EQ(read_text_at(*file, 1000, 1), "");
    }
    {
        Result<File> file = File::open(path, OpenMode::read_write); // the contents stay
        ASSERT_TRUE(file);
        ASSERT_TRUE(file->write_at(10, bytes_of("!"))); // past the end: zeros between
    }
    EXPECT_EQ(read_file(path).value(), std::string_view("abCDefgh\0\0!", 11));

    Result<File> read_only = File::open(path, OpenMode::read);
    ASSERT_TRUE(read_only);
    EXPECT_FALSE(read_only->write_at(0, bytes_of("x")));
    EXPECT_FALSE(read_only->resize(0));
    EXPECT_EQ(read_file(path)->size(), 11U);
}

TEST(FileTest, Resizes) {
    const TempDir dir;
    const std::string path = dir.file("sized");
    Result<File> file = File::open(path, OpenMode::write);
    ASSERT_TRUE(file);
    ASSERT_TRUE(file->write("0123456789"));
    ASSERT_TRUE(file->resize(4));
    EXPECT_EQ(read_file(path).value(), "0123");
    ASSERT_TRUE(file->resize(6));
    EXPECT_EQ(read_file(path).value(), std::string_view("0123\0\0", 6));
    ASSERT_TRUE(file->resize(0));
    EXPECT_EQ(file->size().value(), 0U);
}

// Offsets do not go through a std::size_t, a long or a 32-bit off_t on the way to the OS.
TEST(FileTest, OffsetsPastFourGiB) {
    const TempDir dir;
    const std::string path = dir.file("huge");
    constexpr std::uint64_t kFar = (std::uint64_t{5} << 30U) + 3;
    Result<File> file = File::open(path, OpenMode::read_write);
    ASSERT_TRUE(file);
    if (const Status resized = file->resize(kFar + 2); !resized) {
        GTEST_SKIP() << "cannot create a 5 GiB file here: " << resized.error().message();
    }
    EXPECT_EQ(file->size().value(), kFar + 2);
    EXPECT_EQ(file_info(path)->size, kFar + 2);
    ASSERT_TRUE(file->write_at(0, bytes_of("near")));
#if !DEGITX_OS_WINDOWS // NTFS would fill the 5 GiB in between with zeros
    ASSERT_TRUE(file->write_at(kFar, bytes_of("ab")));
    EXPECT_EQ(read_text_at(*file, kFar, 10), "ab");
#endif
    EXPECT_EQ(read_text_at(*file, kFar + 1, 10).size(), 1U);
    EXPECT_EQ(read_text_at(*file, 0, 4), "near");

    constexpr std::uint64_t kNowhere = (std::numeric_limits<std::uint64_t>::max)();
    std::array<std::byte, 1> buffer{};
    EXPECT_EQ(file->read_at(kNowhere, buffer).error().code(), Errc::invalid_argument);
    EXPECT_EQ(file->write_at(kNowhere, buffer).error().code(), Errc::invalid_argument);
    EXPECT_EQ(file->resize(kNowhere).error().code(), Errc::invalid_argument);
}

TEST(FileTest, CopyFile) {
    const TempDir dir;
    const std::string from = dir.file("from");
    const std::string to = dir.file("to");
    const std::string data = pattern((std::size_t{1} << 20U) + 7); // several chunks
    ASSERT_TRUE(write_file(from, data));
    ASSERT_TRUE(copy_file(from, to));
    EXPECT_EQ(read_file(to).value(), data);
    EXPECT_EQ(read_file(from).value(), data);

    ASSERT_TRUE(write_file(from, "new"));
    ASSERT_TRUE(copy_file(from, to)); // replaces
    EXPECT_EQ(read_file(to).value(), "new");
    ASSERT_TRUE(write_file(from, "newer"));
    ASSERT_TRUE(copy_file(from, to, Durability::unsynced));
    EXPECT_EQ(read_file(to).value(), "newer");
    ASSERT_TRUE(write_file(to, "new"));

    // A failure leaves the destination and no temporary file.
    EXPECT_EQ(copy_file(dir.file("missing"), to).error().code(), Errc::not_found);
    EXPECT_EQ(read_file(to).value(), "new");
    EXPECT_FALSE(copy_file(dir.path().string(), to)); // a directory
    EXPECT_EQ(read_file(to).value(), "new");
    EXPECT_EQ(copy_file(from, dir.file("no/such/dir")).error().code(), Errc::not_found);
    EXPECT_EQ(dir.count(), 2U);
}

TEST(FileTest, FileInfo) {
    const TempDir dir;
    const std::string path = dir.file("f");
    ASSERT_TRUE(write_file(path, "12345"));
    const Result<FileInfo> file = file_info(path);
    ASSERT_TRUE(file) << file.error().message();
    EXPECT_EQ(file->type, FileType::file);
    EXPECT_EQ(file->size, 5U);
    const Result<FileInfo> directory = file_info(dir.path().string());
    ASSERT_TRUE(directory);
    EXPECT_EQ(directory->type, FileType::directory);
    EXPECT_EQ(directory->size, 0U);
    const Result<FileInfo> missing = file_info(dir.file("missing"));
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().code(), Errc::not_found);
    EXPECT_NE(missing.error().message().find("missing"), std::string::npos);
    EXPECT_FALSE(file_info(""));
}

TEST(FileTest, FileInfoWithoutTheReason) {
    const TempDir dir;
    // Longer than the buffer on the stack, though not than what Windows opens: its "./" are not
    // part of the name.
    std::string long_path = dir.path().string();
    for (int i = 0; i < 150; ++i) {
        long_path += "/.";
    }
    long_path += "/f";
    for (const std::string& path : {dir.file("\xD1\x82\xD0\xB5\xD1\x81\xD1\x82"), dir.file("f")}) {
        EXPECT_FALSE(try_file_info(path));
        EXPECT_FALSE(exists(path));
        ASSERT_TRUE(write_file(path, "12345"));
        const std::optional<FileInfo> file = try_file_info(path);
        ASSERT_TRUE(file);
        EXPECT_EQ(file->type, FileType::file);
        EXPECT_EQ(file->size, 5U);
        EXPECT_EQ(file->modified, file_info(path)->modified);
        EXPECT_TRUE(exists(path));
    }
#if !DEGITX_OS_WINDOWS // GetFileAttributesEx counts the characters before it drops the "."
    ASSERT_TRUE(try_file_info(long_path));
    EXPECT_EQ(try_file_info(long_path)->size, 5U);
#endif
    EXPECT_FALSE(try_file_info(long_path + "missing"));
    EXPECT_TRUE(exists(dir.path().string())); // a directory
    EXPECT_FALSE(exists(""));
    EXPECT_FALSE(exists(std::string_view("f\0g", 3)));
    EXPECT_FALSE(exists("\xFF\xFE"));
}

TEST(FileTest, ModificationTime) {
    using namespace std::chrono_literals;
    const TempDir dir;
    const std::string path = dir.file("f");
    const auto now = std::chrono::system_clock::now();
    ASSERT_TRUE(write_file(path, "1"));
    const auto written = file_info(path)->modified;
    EXPECT_GT(written, now - 5s); // the steps of the file system and of its clock
    EXPECT_LT(written, now + 60s);

    std::error_code error;
    const auto fs_time = std::filesystem::last_write_time(fs_path(path), error);
    std::filesystem::last_write_time(fs_path(path), fs_time - 1h, error);
    ASSERT_FALSE(error);
    const auto older = file_info(path)->modified;
    EXPECT_GT(older, written - 1h - 3s);
    EXPECT_LT(older, written - 1h + 3s);
    EXPECT_EQ(list_files(dir.path().string())->files.front().modified, older);
    // A copy is written anew.
    ASSERT_TRUE(copy_file(path, dir.file("copy")));
    EXPECT_GT(file_info(dir.file("copy"))->modified, older + 30min);
}

TEST(FileTest, RemoveAll) {
    const TempDir dir;
    ASSERT_TRUE(create_directories(dir.file("tree/a/b")));
    ASSERT_TRUE(write_file(dir.file("tree/a/b/f"), "1"));
    ASSERT_TRUE(write_file(dir.file("tree/f"), "1"));
    ASSERT_TRUE(write_file(dir.file("alone"), "1"));
    EXPECT_TRUE(remove_all(dir.file("tree")));
    EXPECT_TRUE(remove_all(dir.file("alone")));
    EXPECT_EQ(dir.count(), 0U);
    EXPECT_TRUE(remove_all(dir.file("tree"))); // nothing is there
    for (const std::string_view path : {std::string_view(), std::string_view("a\0b", 3)}) {
        const Status status = remove_all(path);
        ASSERT_FALSE(status);
        EXPECT_EQ(status.error().code(), Errc::invalid_argument);
    }
}

TEST(FileTest, RemoveAllDoesNotFollowLinks) {
    const TempDir dir;
    ASSERT_TRUE(create_directories(dir.file("kept")));
    ASSERT_TRUE(write_file(dir.file("kept/f"), "1"));
    ASSERT_TRUE(create_directories(dir.file("tree")));
    std::error_code error;
    std::filesystem::create_directory_symlink(fs_path(dir.file("kept")),
                                              fs_path(dir.file("tree/link")), error);
    if (error) {
        GTEST_SKIP() << "links cannot be created here: " << error.message();
    }
    EXPECT_TRUE(remove_all(dir.file("tree")));
    EXPECT_FALSE(exists(dir.file("tree")));
    EXPECT_TRUE(exists(dir.file("kept/f")));
}

TEST(ListDirectoryTest, ListsEntriesInOrder) {
    const TempDir dir;
    EXPECT_TRUE(list_directory(dir.path().string())->empty());
    const std::string cyrillic = "\xD1\x82\xD0\xB5\xD1\x81\xD1\x82";
    for (const std::string_view name : {"b.txt", "a.txt", "Z.txt", ".hidden"}) {
        ASSERT_TRUE(write_file(dir.file(name), "x"));
    }
    ASSERT_TRUE(write_file(dir.file(cyrillic), "x"));
    ASSERT_TRUE(create_directories(dir.file("sub/nested")));

    for (const std::string& path : {dir.path().string(), dir.path().string() + "/"}) {
        const Result<std::vector<DirectoryEntry>> entries = list_directory(path);
        ASSERT_TRUE(entries) << entries.error().message();
        std::vector<std::string> names;
        for (const DirectoryEntry& entry : *entries) {
            names.push_back(entry.name);
            EXPECT_EQ(entry.type, entry.name == "sub" ? FileType::directory : FileType::file)
                << entry.name;
        }
        EXPECT_EQ(names, (std::vector<std::string>{".hidden", "Z.txt", "a.txt", "b.txt", "sub",
                                                   cyrillic}));
    }
    EXPECT_EQ(list_directory(dir.file("missing")).error().code(), Errc::not_found);
    EXPECT_EQ(list_directory("").error().code(), Errc::not_found);
    EXPECT_FALSE(list_directory(dir.file("a.txt"))); // not a directory
}

// Links are reported as links, so that a walk does not follow one back to where it started.
TEST(ListDirectoryTest, TellsLinksApart) {
    const TempDir dir;
    ASSERT_TRUE(write_file(dir.file("target"), "12345"));
    std::error_code error;
    std::filesystem::create_symlink("target", dir.path() / "link", error);
    if (!error) {
        std::filesystem::create_directory_symlink(dir.path(), dir.path() / "loop", error);
    }
    if (!error) {
        std::filesystem::create_symlink("nowhere", dir.path() / "dangling", error);
    }
    if (error) {
        GTEST_SKIP() << "cannot create symbolic links here: " << error.message();
    }
    const Result<std::vector<DirectoryEntry>> entries = list_directory(dir.path().string());
    ASSERT_TRUE(entries) << entries.error().message();
    ASSERT_EQ(entries->size(), 4U);
    for (const DirectoryEntry& entry : *entries) {
        EXPECT_EQ(entry.type, entry.name == "target" ? FileType::file : FileType::symlink)
            << entry.name;
    }
    const Result<FileInfo> link = file_info(dir.file("link"));
    ASSERT_TRUE(link) << link.error().message();
    EXPECT_EQ(link->type, FileType::file);
    EXPECT_EQ(link->size, 5U);
    EXPECT_EQ(file_info(dir.file("loop"))->type, FileType::directory);
    EXPECT_EQ(file_info(dir.file("dangling")).error().code(), Errc::not_found);
}

// What list_files found, as "relative path:size". Each file is opened by its path.
std::vector<std::string> listed(const FileTree& tree) {
    std::vector<std::string> out;
    for (const TreeFile& file : tree.files) {
        const Result<std::string> content = read_file(file.path);
        EXPECT_TRUE(content) << content.error().message();
        EXPECT_EQ(content.value_or("").size(), file.size) << file.path;
        out.push_back(file.relative_path + ":" + std::to_string(file.size));
    }
    return out;
}

TEST(ListFilesTest, ListsTheWholeTreeInOrder) {
    const TempDir dir;
    const std::string root = dir.path().string();
    EXPECT_TRUE(list_files(root)->files.empty());
    for (const std::string_view name : {"b/a", "b/c/deep", "a", "empty/nested"}) {
        ASSERT_TRUE(create_directories(dir.file(name)));
    }
    const std::string cyrillic = "\xD1\x82\xD0\xB5\xD1\x81\xD1\x82";
    ASSERT_TRUE(create_directories(dir.file(cyrillic)));
    ASSERT_TRUE(write_file(dir.file("b/2.txt"), "12"));
    ASSERT_TRUE(write_file(dir.file("b/a/in.txt"), "123"));
    ASSERT_TRUE(write_file(dir.file("b/c/deep/in.txt"), "1234"));
    ASSERT_TRUE(write_file(dir.file("z.txt"), "1"));
    ASSERT_TRUE(write_file(dir.file("a/1.txt"), ""));
    ASSERT_TRUE(write_file(dir.file(join_path(cyrillic, cyrillic)), "12345"));

    for (const std::string& path : {root, root + "/"}) {
        const Result<FileTree> tree = list_files(path);
        ASSERT_TRUE(tree) << tree.error().message();
        EXPECT_EQ(listed(*tree), (std::vector<std::string>{"z.txt:1", "a/1.txt:0", "b/2.txt:2",
                                                           "b/a/in.txt:3", "b/c/deep/in.txt:4",
                                                           join_path(cyrillic, cyrillic) + ":5"}));
        EXPECT_TRUE(tree->skipped.empty());
    }
}

TEST(ListFilesTest, Errors) {
    const TempDir dir;
    ASSERT_TRUE(write_file(dir.file("file"), "x"));
    EXPECT_FALSE(list_files(dir.file("file"))); // not a directory
    EXPECT_EQ(list_files(dir.file("missing")).error().code(), Errc::not_found);
    EXPECT_EQ(list_files("").error().code(), Errc::not_found);
}

TEST(ListFilesTest, DoesNotFollowLinksToDirectories) {
    const TempDir dir;
    ASSERT_TRUE(create_directories(dir.file("sub")));
    ASSERT_TRUE(write_file(dir.file("sub/file"), "1234"));
    std::error_code error;
    std::filesystem::create_directory_symlink("..", dir.path() / "sub" / "loop", error);
    if (!error) {
        std::filesystem::create_symlink("file", dir.path() / "sub" / "link", error);
    }
    if (!error) {
        std::filesystem::create_symlink("nowhere", dir.path() / "sub" / "dangling", error);
    }
    if (error) {
        GTEST_SKIP() << "cannot create symbolic links here: " << error.message();
    }
    const Result<FileTree> tree = list_files(dir.path().string());
    ASSERT_TRUE(tree) << tree.error().message();
    EXPECT_EQ(listed(*tree), (std::vector<std::string>{"sub/file:4", "sub/link:4"}));
    ASSERT_EQ(tree->skipped.size(), 2U);
    EXPECT_EQ(file_name(tree->skipped[0]), "dangling");
    EXPECT_EQ(file_name(tree->skipped[1]), "loop");
}

#if DEGITX_OS_POSIX
// A directory that cannot be read makes the list fail rather than come out shorter.
TEST(ListFilesTest, FailsIfAPartCannotBeRead) {
    const TempDir dir;
    ASSERT_TRUE(create_directories(dir.file("closed")));
    ASSERT_TRUE(write_file(dir.file("open"), "x"));
    std::filesystem::permissions(dir.path() / "closed", std::filesystem::perms::none);
    if (list_directory(dir.file("closed"))) {
        GTEST_SKIP() << "permissions do not hold this user back";
    }
    EXPECT_EQ(list_files(dir.path().string()).error().code(), Errc::permission_denied);
    std::filesystem::permissions(dir.path() / "closed", std::filesystem::perms::owner_all);
}
#endif

TEST(FileTest, AtomicWriteReplaces) {
    const TempDir dir;
    const std::string path = dir.file("state.json");
    ASSERT_TRUE(write_file_atomic(path, "{\"v\":1}")); // creates
    EXPECT_EQ(read_file(path).value(), "{\"v\":1}");
    ASSERT_TRUE(write_file_atomic(path, "{\"v\":2}")); // replaces
    EXPECT_EQ(read_file(path).value(), "{\"v\":2}");
    EXPECT_EQ(dir.count(), 1U); // no temporary file left behind

    // A missing directory: the error names the path, nothing is left behind.
    const Status status = write_file_atomic(dir.file("no/such/dir.json"), "x");
    ASSERT_FALSE(status);
    EXPECT_EQ(status.error().code(), Errc::not_found);
    EXPECT_EQ(dir.count(), 1U);
}

#if DEGITX_OS_POSIX
TEST(FileTest, AtomicWriteKeepsPermissions) {
    const TempDir dir;
    const std::string path = dir.file("secret.json");
    ASSERT_TRUE(write_file(path, "a"));
    std::filesystem::permissions(fs_path(path), std::filesystem::perms::owner_read |
                                                    std::filesystem::perms::owner_write);
    ASSERT_TRUE(write_file_atomic(path, "b"));
    EXPECT_EQ(std::filesystem::status(fs_path(path)).permissions(),
              std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
}

TEST(FileTest, OwnerOnlyFilesAreClosedToOthers) {
    using std::filesystem::perms;
    const TempDir dir;
    const std::string path = dir.file("identity.key");
    const auto permissions = [&] {
        return std::filesystem::status(fs_path(path)).permissions();
    };
    ASSERT_TRUE(write_file_atomic(path, "secret", FileAccess::owner_only));
    EXPECT_EQ(permissions(), perms::owner_read | perms::owner_write);
    // One that was open to others is closed.
    std::filesystem::permissions(fs_path(path), perms::owner_read | perms::others_read);
    ASSERT_TRUE(write_file_atomic(path, "secret", FileAccess::owner_only));
    EXPECT_EQ(permissions(), perms::owner_read | perms::owner_write);
    EXPECT_EQ(read_file(path).value(), "secret");
}

TEST(FileTest, CopyKeepsPermissions) {
    using std::filesystem::perms;
    const TempDir dir;
    const perms mode = perms::owner_read | perms::owner_exec | perms::group_read;
    ASSERT_TRUE(write_file(dir.file("a"), "x"));
    std::filesystem::permissions(fs_path(dir.file("a")), mode); // read-only: still copied
    ASSERT_TRUE(copy_file(dir.file("a"), dir.file("b")));
    EXPECT_EQ(std::filesystem::status(fs_path(dir.file("b"))).permissions(), mode);
}
#endif

TEST(FileTest, RenameAndRemove) {
    const TempDir dir;
    const std::string a = dir.file("a");
    const std::string b = dir.file("b");
    ASSERT_TRUE(write_file(a, "A"));
    ASSERT_TRUE(write_file(b, "B"));
    ASSERT_TRUE(rename_file(a, b)); // replaces b
    EXPECT_EQ(read_file(b).value(), "A");
    EXPECT_EQ(read_file(a).error().code(), Errc::not_found);
    ASSERT_TRUE(remove_file(b));
    const Status again = remove_file(b);
    ASSERT_FALSE(again);
    EXPECT_EQ(again.error().code(), Errc::not_found);
    EXPECT_TRUE(again.error().message().starts_with("removing '" + b + "': "));
    EXPECT_EQ(rename_file(a, b).error().code(), Errc::not_found);
}

TEST(MappedFileTest, MapsContents) {
    const TempDir dir;
    const std::string path = dir.file("data.bin");
    const std::string data = pattern(100000);
    ASSERT_TRUE(write_file(path, data));
    Result<MappedFile> mapped = MappedFile::open(path);
    ASSERT_TRUE(mapped) << mapped.error().message();
    EXPECT_EQ(mapped->size(), data.size());
    EXPECT_EQ(mapped->text(), data);
    EXPECT_EQ(mapped->bytes().size(), data.size());

    // The mapping survives replacing the file (the supported way to update mapped files).
    ASSERT_TRUE(write_file_atomic(path, "new"));
    EXPECT_EQ(mapped->text(), data);
    EXPECT_EQ(read_file(path).value(), "new");

    MappedFile moved = std::move(*mapped);
    EXPECT_EQ(moved.text(), data);
    EXPECT_TRUE(mapped->empty()); // NOLINT(bugprone-use-after-move): moved-from state
}

TEST(MappedFileTest, EmptyAndMissingFiles) {
    const TempDir dir;
    const std::string path = dir.file("empty");
    ASSERT_TRUE(write_file(path, ""));
    Result<MappedFile> empty = MappedFile::open(path);
    ASSERT_TRUE(empty);
    EXPECT_TRUE(empty->empty());
    EXPECT_EQ(empty->text(), "");
    EXPECT_EQ(MappedFile::open(dir.file("missing")).error().code(), Errc::not_found);
}

// A file past 4 GiB: 32-bit targets cannot map it whole, and its size must not be truncated to a
// std::size_t (a 5 GiB file would map its first GiB); 64-bit targets map all of it. Sparse on
// Linux and Android; NTFS reserves the space without writing it.
TEST(MappedFileTest, LargerThanFourGiB) {
    const TempDir dir;
    const std::string path = dir.file("huge.bin");
    ASSERT_TRUE(write_file(path, "x"));
    constexpr std::uint64_t kSize = std::uint64_t{5} << 30U;
    // Not std::filesystem::resize_file: the NDK's cuts the size to a 32-bit off_t.
    Result<File> file = File::open(path, OpenMode::read_write);
    ASSERT_TRUE(file);
    if (const Status resized = file->resize(kSize); !resized) {
        GTEST_SKIP() << "cannot create a 5 GiB file here: " << resized.error().message();
    }
    ASSERT_TRUE(file->close());
    const Result<MappedFile> mapped = MappedFile::open(path);
    if constexpr (DEGITX_ARCH_64BIT) {
        ASSERT_TRUE(mapped) << mapped.error().message();
        EXPECT_EQ(mapped->size(), kSize);
        EXPECT_EQ(mapped->text().front(), 'x');
    } else {
        ASSERT_FALSE(mapped);
        EXPECT_EQ(mapped.error().code(), Errc::limit_exceeded);
        EXPECT_NE(mapped.error().message().find("larger than the address space"),
                  std::string::npos);
    }
}

} // namespace
} // namespace degitx::sys
