#include <degitx/core/fnv.hpp>

#include <gtest/gtest.h>

#include <span>
#include <string_view>

namespace degitx {
namespace {

// The published test vectors of FNV-1a. These values are in files: they must never change.
static_assert(fnv1a_64("") == 0xcbf29ce484222325ULL);
static_assert(fnv1a_64("a") == 0xaf63dc4c8601ec8cULL);
static_assert(fnv1a_64("b") == 0xaf63df4c8601f1a5ULL);
static_assert(fnv1a_64("foobar") == 0x85944171f73967e8ULL);

TEST(FnvTest, HashesTextInParts) {
    EXPECT_EQ(fnv1a_64("bar", fnv1a_64("foo")), fnv1a_64("foobar"));
}

TEST(FnvTest, HashesBytesLikeText) {
    constexpr std::string_view kText = "\x01\x7f\x80\xff text";
    EXPECT_EQ(fnv1a_64(std::as_bytes(std::span(kText.data(), kText.size()))), fnv1a_64(kText));
}

} // namespace
} // namespace degitx
