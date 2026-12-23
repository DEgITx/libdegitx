#include <degitx/core/error.hpp>
#include <degitx/core/platform.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <format>
#include <iterator>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using degitx::Errc;
using degitx::Error;
using degitx::ErrorDomain;

// A text-less Error is a literal type.
constexpr Error kTimedOut{Errc::timed_out};
static_assert(kTimedOut.code() == Errc::timed_out);
static_assert(kTimedOut.domain() == ErrorDomain::none);
static_assert(kTimedOut == Errc::timed_out);
static_assert(Error{Errc::io_error, ErrorDomain::posix, 5} != Error{Errc::io_error});

// With a literal it still is one, so it holds nothing from the heap.
constexpr Error kTruncated{Errc::parse_error, "the header is cut off"};
constexpr Error kTruncatedCopy = kTruncated;
static_assert(kTruncatedCopy == Errc::parse_error);
static_assert([] {
    Error a{Errc::busy, "a"};
    Error b{Errc::closed};
    b = a;
    a = Error{Errc::cancelled};
    b = std::move(a);
    return b == Errc::cancelled;
}());

TEST(Error, LiteralIsKeptByPointer) {
    EXPECT_EQ(kTruncated.message(), "the header is cut off");
    EXPECT_EQ(kTruncatedCopy.message(), "the header is cut off");
    EXPECT_EQ((Error{Errc::busy, ""}.message()), "");
    Error error = kTruncated;
    const Error moved = std::move(error);
    EXPECT_EQ(moved.message(), "the header is cut off");
}

TEST(Error, LiteralUnderContext) {
    const Error outer = kTruncated.with_context("reading {}", 7).with_context("loading");
    EXPECT_EQ(outer.message(), "loading: reading 7: the header is cut off");
    EXPECT_EQ(outer.code(), Errc::parse_error);
    EXPECT_EQ(kTruncated.message(), "the header is cut off");
    Error copy = outer;
    copy = kTruncated; // from a chain to a literal and back
    EXPECT_EQ(copy.message(), "the header is cut off");
    copy = outer;
    EXPECT_EQ(copy.message(), outer.message());
}

Error with_static_text(degitx::StaticText what) {
    return Error{Errc::invalid_state, what};
}

TEST(Error, OtherStringsAreCopied) {
    const auto dangling = [] {
        std::vector<Error> errors;
        std::string text = "a string that lives in a block of its own";
        char buffer[] = "a local buffer";
        const char* const pointer = buffer;
        errors.emplace_back(Errc::busy, text);
        errors.emplace_back(Errc::busy, std::string_view{text}.substr(2, 6));
        errors.emplace_back(Errc::busy, buffer);
        errors.emplace_back(Errc::busy, pointer);
        errors.push_back(Error{Errc::busy, std::string{"a temporary"}});
        text.assign(text.size(), '#');
        std::fill(std::begin(buffer), std::end(buffer) - 1, '#');
        return errors;
    }();
    ASSERT_EQ(dangling.size(), 5U);
    EXPECT_EQ(dangling[0].message(), "a string that lives in a block of its own");
    EXPECT_EQ(dangling[1].message(), "string");
    EXPECT_EQ(dangling[2].message(), "a local buffer");
    EXPECT_EQ(dangling[3].message(), "a local buffer");
    EXPECT_EQ(dangling[4].message(), "a temporary");
    EXPECT_EQ(with_static_text("passed on").message(), "passed on");
}

TEST(Error, BareCodeMessage) {
    const Error error{Errc::not_found};
    EXPECT_EQ(error.code(), Errc::not_found);
    EXPECT_EQ(error.native_code(), 0);
    EXPECT_EQ(error.message(), "not found");
}

TEST(Error, DescriptionReplacesCategoryText) {
    const Error error{Errc::parse_error, "unexpected '}' at 3:5"};
    EXPECT_EQ(error.code(), Errc::parse_error);
    EXPECT_EQ(error.message(), "unexpected '}' at 3:5");
}

TEST(Error, ContextIsPrependedOutermostFirst) {
    Error error = Error{Errc::parse_error, "bad token"}
                      .with_context("parsing 'x.json'")
                      .with_context("loading config");
    EXPECT_EQ(error.message(), "loading config: parsing 'x.json': bad token");
    EXPECT_EQ(error.code(), Errc::parse_error);
}

TEST(Error, ContextOnBareCode) {
    const Error error = Error{Errc::timed_out}.with_context("connecting to {}:{}", "host", 443);
    EXPECT_EQ(error.message(), "connecting to host:443: timed out");
}

TEST(Error, LvalueWithContextLeavesOriginalUnchanged) {
    const Error base{Errc::busy, "locked"};
    const Error outer = base.with_context("writing");
    EXPECT_EQ(base.message(), "locked");
    EXPECT_EQ(outer.message(), "writing: locked");
    EXPECT_EQ(outer, base); // text is not compared
}

TEST(Error, CopiesShareTheChainAndOutliveTheOriginal) {
    std::vector<Error> copies;
    {
        Error original = Error{Errc::io_error, "disk"}.with_context("saving");
        copies.assign(4, original);
        Error moved = std::move(original);
        copies.push_back(moved.with_context("more"));
    }
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_EQ(copies[i].message(), "saving: disk");
    }
    EXPECT_EQ(copies[4].message(), "more: saving: disk");
}

TEST(Error, AssignmentReleasesPreviousChain) {
    Error a{Errc::busy, "a"};
    Error b = Error{Errc::closed, "b"}.with_context("ctx");
    a = b;
    EXPECT_EQ(a.message(), "ctx: b");
    a = Error{Errc::cancelled};
    EXPECT_EQ(a.message(), "cancelled");
    Error& alias = b;
    b = std::move(alias); // self-move must leave a valid error
    EXPECT_EQ(b.message(), "ctx: b");
    a = std::move(b);
    EXPECT_EQ(a.message(), "ctx: b");
}

TEST(Error, LongChainDestructionDoesNotRecurse) {
    Error error{Errc::internal, "root"};
    for (int i = 0; i < 200'000; ++i) {
        error = std::move(error).with_context("c");
    }
    EXPECT_EQ(error.code(), Errc::internal);
}

TEST(Error, ConcurrentCopiesOfOneChain) {
    const Error shared = Error{Errc::io_error, "shared"}.with_context("ctx");
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&shared] {
            for (int i = 0; i < 10'000; ++i) {
                Error copy = shared;
                Error extended = std::move(copy).with_context("x");
                static_cast<void>(extended);
            }
        });
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    EXPECT_EQ(shared.message(), "ctx: shared");
}

TEST(Error, FromErrno) {
    const Error error = Error::from_errno(ENOENT);
    EXPECT_EQ(error.code(), Errc::not_found);
    EXPECT_EQ(error.domain(), ErrorDomain::posix);
    EXPECT_EQ(error.native_code(), ENOENT);
    const std::string message = error.message();
    EXPECT_TRUE(message.ends_with(std::format(" (posix {})", ENOENT))) << message;
    EXPECT_GT(message.size(), std::format(" (posix {})", ENOENT).size()) << message;
}

TEST(Error, ErrnoMapping) {
    EXPECT_EQ(degitx::errc_from_errno(EACCES), Errc::permission_denied);
    EXPECT_EQ(degitx::errc_from_errno(EEXIST), Errc::already_exists);
    EXPECT_EQ(degitx::errc_from_errno(EINVAL), Errc::invalid_argument);
    EXPECT_EQ(degitx::errc_from_errno(ECONNREFUSED), Errc::connection_refused);
    EXPECT_EQ(degitx::errc_from_errno(ECONNRESET), Errc::connection_reset);
    EXPECT_EQ(degitx::errc_from_errno(EPIPE), Errc::connection_reset);
    EXPECT_EQ(degitx::errc_from_errno(ETIMEDOUT), Errc::timed_out);
    EXPECT_EQ(degitx::errc_from_errno(EAGAIN), Errc::busy);
    EXPECT_EQ(degitx::errc_from_errno(ENOMEM), Errc::resource_exhausted);
    EXPECT_EQ(degitx::errc_from_errno(EILSEQ), Errc::parse_error);
    EXPECT_EQ(degitx::errc_from_errno(0), Errc::unknown);
    EXPECT_EQ(degitx::errc_from_errno(-1), Errc::unknown);
}

TEST(Error, FromWin32) {
    constexpr std::uint32_t kFileNotFound = 2;    // ERROR_FILE_NOT_FOUND
    constexpr std::uint32_t kConnRefused = 10061; // WSAECONNREFUSED
    const Error error = Error::from_win32(kFileNotFound);
    EXPECT_EQ(error.domain(), ErrorDomain::win32);
    EXPECT_EQ(error.native_code(), 2);
#if DEGITX_OS_WINDOWS
    EXPECT_EQ(error.code(), Errc::not_found);
    EXPECT_EQ(degitx::errc_from_win32(kConnRefused), Errc::connection_refused);
    // English system text, without the trailing period.
    EXPECT_EQ(error.message(), "The system cannot find the file specified (win32 2)");
#else
    EXPECT_EQ(error.code(), Errc::unknown);
    EXPECT_EQ(degitx::errc_from_win32(kConnRefused), Errc::unknown);
    EXPECT_EQ(error.message(), "unknown error (win32 2)");
#endif
}

TEST(Error, DomainWithoutSystemTextUsesCategory) {
    const Error error{Errc::busy, ErrorDomain::sqlite, 5};
    EXPECT_EQ(error.message(), "busy (sqlite 5)");
    EXPECT_EQ(error.with_context("query").message(), "query: busy (sqlite 5)");
}

TEST(Error, Formatter) {
    const Error error = Error{Errc::closed}.with_context("socket");
    EXPECT_EQ(std::format("[{}]", error), "[socket: closed]");
    EXPECT_EQ(std::format("{:>12}", Errc::closed), "      closed");
}

TEST(Error, EveryCodeHasDistinctText) {
    std::set<std::string_view> texts;
    const auto last = static_cast<int>(Errc::internal);
    for (int i = 0; i <= last; ++i) {
        const std::string_view text = degitx::to_string(static_cast<Errc>(i));
        EXPECT_FALSE(text.empty());
        EXPECT_TRUE(texts.insert(text).second) << text;
    }
    EXPECT_EQ(degitx::to_string(ErrorDomain::openssl), "openssl");
}

} // namespace
