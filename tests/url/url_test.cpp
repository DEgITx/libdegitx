// Url: RFC 3986 parsing, reference resolution (the examples of §5.4) and normalization.

#include <degitx/url/url.hpp>

#include <gtest/gtest.h>

#include <cstdint>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>

namespace degitx::url {
namespace {

Url parsed(std::string_view text) {
    Result<Url> url = Url::parse_reference(text);
    EXPECT_TRUE(url.has_value()) << text << ": " << (url ? "" : url.error().message());
    return url ? std::move(url).value() : Url{};
}

void expect_parse_error(std::string_view text) {
    const Result<Url> url = Url::parse_reference(text);
    EXPECT_FALSE(url.has_value()) << text;
    if (!url) {
        EXPECT_EQ(url.error().code(), Errc::parse_error) << text;
    }
}

TEST(UrlTest, SplitsAFullUrl) {
    const Url url = parsed("https://user:pw@Example.com:8443/a/b;c?x=1&y#frag");
    EXPECT_EQ(url.scheme(), "https");
    EXPECT_TRUE(url.has_scheme());
    EXPECT_TRUE(url.has_authority());
    EXPECT_EQ(url.authority(), "user:pw@Example.com:8443");
    EXPECT_EQ(url.userinfo(), "user:pw");
    EXPECT_EQ(url.host(), "Example.com");
    EXPECT_EQ(url.hostname(), "Example.com");
    EXPECT_EQ(url.host_kind(), HostKind::name);
    EXPECT_EQ(url.port(), 8443);
    EXPECT_EQ(url.port_or_default(), 8443);
    EXPECT_EQ(url.path(), "/a/b;c");
    EXPECT_EQ(url.query(), "x=1&y");
    EXPECT_EQ(url.fragment(), "frag");
    EXPECT_EQ(url.path_and_query(), "/a/b;c?x=1&y");
    EXPECT_EQ(url.without_fragment(), "https://user:pw@Example.com:8443/a/b;c?x=1&y");
    EXPECT_EQ(url.text(), "https://user:pw@Example.com:8443/a/b;c?x=1&y#frag");
    EXPECT_EQ(url.str(), url.text());
}

TEST(UrlTest, AbsentAndEmptyComponentsDiffer) {
    const Url plain = parsed("http://h");
    EXPECT_EQ(plain.path(), "");
    EXPECT_EQ(plain.userinfo(), std::nullopt);
    EXPECT_EQ(plain.port(), std::nullopt);
    EXPECT_EQ(plain.port_or_default(), 80);
    EXPECT_EQ(plain.query(), std::nullopt);
    EXPECT_EQ(plain.fragment(), std::nullopt);
    EXPECT_EQ(plain.path_and_query(), "");
    EXPECT_EQ(plain.without_fragment(), "http://h");

    const Url empty = parsed("http://@h:/?#");
    EXPECT_EQ(empty.userinfo(), "");
    EXPECT_EQ(empty.port(), std::nullopt); // "h:" has an empty port
    EXPECT_EQ(empty.authority(), "@h:");
    EXPECT_EQ(empty.path(), "/");
    EXPECT_EQ(empty.query(), "");
    EXPECT_EQ(empty.fragment(), "");
    EXPECT_EQ(empty.path_and_query(), "/?");
    EXPECT_EQ(empty.without_fragment(), "http://@h:/?");

    const Url none;
    EXPECT_EQ(none.text(), "");
    EXPECT_FALSE(none.has_scheme());
    EXPECT_FALSE(none.has_authority());
    EXPECT_EQ(none.host_kind(), HostKind::none);
    EXPECT_EQ(none, parsed(""));
}

TEST(UrlTest, HostKinds) {
    EXPECT_EQ(parsed("http://10.0.0.1/").host_kind(), HostKind::ipv4);
    EXPECT_EQ(parsed("http://255.255.255.255/").host_kind(), HostKind::ipv4);
    // Not dotted quads in RFC 3986 terms, so registered names.
    for (const std::string_view text : {"http://1.2.3.04/", "http://1.2.3.256/", "http://1.2.3/",
                                        "http://1.2.3.4.5/", "http://0x7f.1/", "http://1..2.3/"}) {
        EXPECT_EQ(parsed(text).host_kind(), HostKind::name) << text;
    }

    const Url v6 = parsed("http://[2001:DB8::1]:8080/x");
    EXPECT_EQ(v6.host_kind(), HostKind::ipv6);
    EXPECT_EQ(v6.host(), "[2001:DB8::1]");
    EXPECT_EQ(v6.hostname(), "2001:DB8::1");
    EXPECT_EQ(v6.port(), 8080);

    const Url future = parsed("http://[v7.a:b!]/");
    EXPECT_EQ(future.host_kind(), HostKind::ip_future);
    EXPECT_EQ(future.hostname(), "v7.a:b!");

    const Url file = parsed("file:///etc/hosts");
    EXPECT_EQ(file.host_kind(), HostKind::name);
    EXPECT_EQ(file.host(), "");
    EXPECT_EQ(file.path(), "/etc/hosts");
    EXPECT_EQ(file.port_or_default(), std::nullopt);
}

TEST(UrlTest, IpLiterals) {
    for (const std::string_view address :
         {"::", "::1", "1::", "1:2:3:4:5:6:7:8", "1::8", "1:2:3:4:5:6::8",
          "1:2:3:4:5:6:7::", "::2:3:4:5:6:7:8", "::ffff:1.2.3.4", "1:2:3:4:5:6:1.2.3.4",
          "::1.2.3.4", "fe80::1", "ABCD:ef01::"}) {
        EXPECT_EQ(parsed(std::format("http://[{}]/", address)).host_kind(), HostKind::ipv6)
            << address;
    }
    for (const std::string_view literal : {"",
                                           "1:2:3:4:5:6:7:8:9",
                                           "1:2:3:4:5:6:7",
                                           ":1",
                                           "1:",
                                           "1:::2",
                                           "1::2::3",
                                           "12345::",
                                           "::1.2.3",
                                           "1.2.3.4::",
                                           "::1.2.3.4:1",
                                           "1:2:3:4:5:6:7:1.2.3.4",
                                           "g::",
                                           "::01.2.3.4",
                                           "fe80::1%25eth0",
                                           "v.x",
                                           "v1.",
                                           "v1x",
                                           "vg.x",
                                           "v1.x/"}) {
        expect_parse_error(std::format("http://[{}]/", literal));
    }
}

TEST(UrlTest, Ports) {
    EXPECT_EQ(parsed("http://h:0/").port(), 0);
    EXPECT_EQ(parsed("http://h:65535/").port(), 65535);
    EXPECT_EQ(parsed("http://h:00080/").port(), 80);
    EXPECT_EQ(parsed("wss://h/").port_or_default(), 443);
    EXPECT_EQ(parsed("FTP://h/").port_or_default(), 21);
    EXPECT_EQ(parsed("foo://h/").port_or_default(), std::nullopt);
    EXPECT_EQ(default_port("HTTPS"), 443);
    EXPECT_EQ(default_port("gopher"), std::nullopt);
    for (const std::string_view text :
         {"http://h:65536/", "http://h:99999999999999999999/", "http://h:+1/", "http://h:-1/",
          "http://h:1a/", "http://h:1:2/", "http://[::1]:x/"}) {
        expect_parse_error(text);
    }
}

TEST(UrlTest, RelativeReferences) {
    const Url network = parsed("//cdn.example/x.js");
    EXPECT_FALSE(network.has_scheme());
    EXPECT_EQ(network.host(), "cdn.example");
    EXPECT_EQ(network.path(), "/x.js");

    EXPECT_EQ(parsed("../a/b").path(), "../a/b");
    EXPECT_EQ(parsed("./a:b").path(), "./a:b");
    EXPECT_EQ(parsed("?q").query(), "q");
    EXPECT_EQ(parsed("#f").fragment(), "f");
    EXPECT_EQ(parsed("a/b:c").path(), "a/b:c");

    EXPECT_EQ(Url::parse("//h/x").error().code(), Errc::parse_error); // parse needs a scheme
    EXPECT_EQ(Url::parse("x").error().code(), Errc::parse_error);
    EXPECT_TRUE(Url::parse("urn:isbn:0451450523").has_value());
}

TEST(UrlTest, RejectsMalformedText) {
    for (const std::string_view text : {
             "http://h/a b",    // space
             "http://h/%",      // incomplete escapes
             "http://h/%4",     //
             "http://h/%4g",    //
             "http://h/?%",     //
             "http://h/#%2",    //
             "http://h/é",      // non-ASCII
             "http://h/a|b",    // not allowed anywhere
             "http://h/<>",     //
             "http://h/\\",     //
             "http://h/a[b]",   // brackets outside the host
             "http://h/?a[]=1", //
             "#a#b",            // a second '#'
             "http://a b/",     // host characters
             "http://h%/",      //
             "http://us er@h/", // user information
             "http://u@v@h/",   //
             "http://[::1/",    // unclosed literal
             "http://[::1]x/",  // junk after it
             "http://h]/",      //
             "1a:b",            // a scheme must start with a letter, so a relative path,
             ":b",              // whose first segment must not hold ':'
             "a/b c",           //
             "http:///x",       // http needs a host
             "http:x",          //
             "https://:443/",   //
             "ws:?x",           //
         }) {
        expect_parse_error(text);
    }
    const Result<Url> url = Url::parse("http://h/a b");
    ASSERT_FALSE(url.has_value());
    EXPECT_NE(url.error().message().find("offset 10"), std::string::npos) << url.error().message();
}

// RFC 3986 §5.4.1 and §5.4.2, against the base of §5.4.
// The parser finds the end of the path and of the query while it checks their characters.
TEST(UrlTest, ErrorsPointAtTheFirstBadCharacter) {
    const auto message = [](std::string_view text) {
        const Result<Url> url = Url::parse(text);
        return url ? std::string("parsed") : url.error().message();
    };
    constexpr std::string_view kPath = "URL: invalid character in the path at offset 9";
    constexpr std::string_view kQuery = "URL: invalid character in the query at offset 10";
    EXPECT_EQ(message("http://h/ ?q#f"), kPath);
    EXPECT_EQ(message("http://h/%?41"), kPath); // the escape does not go on behind the '?'
    EXPECT_EQ(message("http://h/%4#1"), kPath);
    EXPECT_EQ(message("http://h/%4"), kPath);
    EXPECT_EQ(message("http://h/? #f"), kQuery);
    EXPECT_EQ(message("http://h/?%#41"), kQuery);
    EXPECT_EQ(message("http://h/?%4#1"), kQuery);
    EXPECT_EQ(message("http://h/%41?%41?/#%41?/"), "parsed");
}

TEST(UrlTest, ResolvesTheRfcExamples) {
    const Url base = parsed("http://a/b/c/d;p?q");
    const std::pair<std::string_view, std::string_view> examples[] = {
        {"g:h", "g:h"},
        {"g", "http://a/b/c/g"},
        {"./g", "http://a/b/c/g"},
        {"g/", "http://a/b/c/g/"},
        {"/g", "http://a/g"},
        {"//g", "http://g"},
        {"?y", "http://a/b/c/d;p?y"},
        {"g?y", "http://a/b/c/g?y"},
        {"#s", "http://a/b/c/d;p?q#s"},
        {"g#s", "http://a/b/c/g#s"},
        {"g?y#s", "http://a/b/c/g?y#s"},
        {";x", "http://a/b/c/;x"},
        {"g;x", "http://a/b/c/g;x"},
        {"g;x?y#s", "http://a/b/c/g;x?y#s"},
        {"", "http://a/b/c/d;p?q"},
        {".", "http://a/b/c/"},
        {"./", "http://a/b/c/"},
        {"..", "http://a/b/"},
        {"../", "http://a/b/"},
        {"../g", "http://a/b/g"},
        {"../..", "http://a/"},
        {"../../", "http://a/"},
        {"../../g", "http://a/g"},
        // §5.4.2
        {"../../../g", "http://a/g"},
        {"../../../../g", "http://a/g"},
        {"/./g", "http://a/g"},
        {"/../g", "http://a/g"},
        {"g.", "http://a/b/c/g."},
        {".g", "http://a/b/c/.g"},
        {"g..", "http://a/b/c/g.."},
        {"..g", "http://a/b/c/..g"},
        {"./../g", "http://a/b/g"},
        {"./g/.", "http://a/b/c/g/"},
        {"g/./h", "http://a/b/c/g/h"},
        {"g/../h", "http://a/b/c/h"},
        {"g;x=1/./y", "http://a/b/c/g;x=1/y"},
        {"g;x=1/../y", "http://a/b/c/y"},
        {"g?y/./x", "http://a/b/c/g?y/./x"},
        {"g?y/../x", "http://a/b/c/g?y/../x"},
        {"g#s/./x", "http://a/b/c/g#s/./x"},
        {"g#s/../x", "http://a/b/c/g#s/../x"},
    };
    for (const auto& [reference, expected] : examples) {
        const Result<Url> resolved = base.resolve(reference);
        ASSERT_TRUE(resolved.has_value()) << reference;
        EXPECT_EQ(resolved->text(), expected) << reference;
        EXPECT_EQ(base.resolve(parsed(reference)).value(), *resolved) << reference;
    }
    // §5.4.2 "http:g": a strict parser reads a scheme, which leaves an http URL without a host.
    EXPECT_EQ(base.resolve("http:g").error().code(), Errc::parse_error);
}

TEST(UrlTest, ResolvesEdgeCases) {
    // An empty base path with an authority merges as "/".
    EXPECT_EQ(parsed("http://a").resolve("g").value().text(), "http://a/g");
    EXPECT_EQ(parsed("http://a?q").resolve("").value().text(), "http://a?q");
    // No authority: the base path is merged as it is.
    EXPECT_EQ(parsed("mailto:x").resolve("y").value().text(), "mailto:y");
    EXPECT_EQ(parsed("urn:a/b").resolve("c").value().text(), "urn:a/c");
    // A result without an authority whose path starts with "//" keeps it a path.
    const Url protected_path = parsed("s:/a/b").resolve("..//c").value();
    EXPECT_EQ(protected_path.text(), "s:/.//c");
    EXPECT_FALSE(protected_path.has_authority());
    EXPECT_EQ(protected_path.path(), "/.//c");
    // A reference's own scheme or authority wins; its dot segments still go.
    EXPECT_EQ(parsed("http://a/b").resolve("https://c/./d/../e").value().text(), "https://c/e");
    EXPECT_EQ(parsed("http://a/b").resolve("//c/x/../y?z").value().text(), "http://c/y?z");
    EXPECT_EQ(parsed("http://a/b").resolve("//").error().code(), Errc::parse_error);
    EXPECT_EQ(parsed("http://a/b").resolve("a b").error().code(), Errc::parse_error);
    // The base must have a scheme.
    EXPECT_EQ(parsed("/a/b").resolve("c").error().code(), Errc::invalid_argument);
}

TEST(UrlTest, Normalizes) {
    const std::pair<std::string_view, std::string_view> cases[] = {
        {"HTTP://Example.COM:80/a/./b/../c", "http://example.com/a/c"},
        {"http://example.com", "http://example.com/"},
        {"https://example.com:443/", "https://example.com/"},
        {"https://example.com:0443/", "https://example.com/"},
        {"https://example.com:08443", "https://example.com:8443/"},
        {"http://h:/x", "http://h/x"},
        {"wss://h:443", "wss://h/"},
        {"ftp://h", "ftp://h/"},
        {"http://%7Euser@h/%7e%41%2f%2F?%61=%3d#%7E", "http://~user@h/~A%2F%2F?a=%3D#~"},
        {"http://H%41.COM/", "http://ha.com/"},
        {"http://[2001:DB8::A]/", "http://[2001:db8::a]/"},
        {"http://h/%2E%2E/a/%2e/b", "http://h/a/b"},
        {"foo://h", "foo://h"},
        {"mailto:A@B.com", "mailto:A@B.com"},
        {"s:/a/..//b", "s:/.//b"},
        {"../A%2f%7E", "../A%2F~"},
        {"//H/./x", "//h/./x"},
        {"http://h/?q=A%2b#F%2f", "http://h/?q=A%2B#F%2F"},
    };
    for (const auto& [text, expected] : cases) {
        const Url normal = parsed(text).normalized();
        EXPECT_EQ(normal.text(), expected) << text;
        EXPECT_EQ(normal.normalized(), normal) << text; // idempotent
    }
    EXPECT_EQ(parsed("HTTP://h:80").normalized(), parsed("http://H/").normalized());
}

TEST(UrlTest, ValueSemantics) {
    const Url a = parsed("http://h/a");
    Url b = a;
    EXPECT_EQ(a, b);
    EXPECT_EQ(b.host(), "h"); // views follow the copy
    const Url c = std::move(b);
    EXPECT_EQ(c.path(), "/a");
    EXPECT_LT(parsed("http://h/a"), parsed("http://h/b"));
    EXPECT_NE(parsed("http://h/a"), parsed("http://H/a"));

    const std::unordered_set<Url> set{a, parsed("http://h/b"), a};
    EXPECT_EQ(set.size(), 2U);
    EXPECT_EQ(std::format("<{}>", a), "<http://h/a>");
}

} // namespace
} // namespace degitx::url
