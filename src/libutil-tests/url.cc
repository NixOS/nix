#include "nix/util/url.hh"
#include "nix/util/tests/capture-logging.hh"
#include "nix/util/tests/gmock-matchers.hh"

#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include <cctype>
#include <ranges>
#include <optional>

namespace nix {

/* ----------- tests for url.hh --------------------------------------------------*/

using Authority = ParsedURL::Authority;
using HostType = Authority::HostType;

struct FixGitURLParam
{
    std::string input;
    std::string expected;
    ParsedURL parsed;
};

std::ostream & operator<<(std::ostream & os, const FixGitURLParam & param)
{
    return os << "Input: \"" << param.input << "\", Expected: \"" << param.expected << "\"";
}

class FixGitURLTestSuite : public ::testing::TestWithParam<FixGitURLParam>
{
    std::optional<testing::CaptureLogging> captureLogging;

    void SetUp() override
    {
        captureLogging.emplace();
    }

    void TearDown() override
    {
        captureLogging.reset();
    }
};

INSTANTIATE_TEST_SUITE_P(
    FixGitURLs,
    FixGitURLTestSuite,
    ::testing::Values(
        // https://github.com/NixOS/nix/issues/5958
        // Already proper URL with git+ssh
        FixGitURLParam{
            .input = "git+ssh://user@domain:1234/path",
            .expected = "ssh://user@domain:1234/path",
            .parsed =
                ParsedURL{
                    .scheme = "ssh",
                    .authority =
                        ParsedURL::Authority{
                            .host = "domain",
                            .user = "user",
                            .port = 1234,
                        },
                    .path = {"", "path"},
                },
        },
        // SCP-like URL (rewritten to ssh://)
        FixGitURLParam{
            .input = "git@github.com:owner/repo.git",
            .expected = "ssh://git@github.com/owner/repo.git",
            .parsed =
                ParsedURL{
                    .scheme = "ssh",
                    .authority =
                        ParsedURL::Authority{
                            .host = "github.com",
                            .user = "git",
                        },
                    .path = {"", "owner", "repo.git"},
                },
        },
        // SCP-like URL, no user (rewritten to ssh://)
        FixGitURLParam{
            .input = "github.com:owner/repo.git",
            .expected = "ssh://github.com/owner/repo.git",
            .parsed =
                ParsedURL{
                    .scheme = "ssh",
                    .authority =
                        ParsedURL::Authority{
                            .host = "github.com",
                        },
                    .path = {"", "owner", "repo.git"},
                },
        },
        // SCP-like URL, no user, absolute path (rewritten to ssh://)
        FixGitURLParam{
            .input = "github.com:/owner/repo.git",
            .expected = "ssh://github.com/owner/repo.git",
            .parsed =
                ParsedURL{
                    .scheme = "ssh",
                    .authority =
                        ParsedURL::Authority{
                            .host = "github.com",
                        },
                    .path = {"", "owner", "repo.git"},
                },
        },
        // SCP-like URL (rewritten to ssh://)
        FixGitURLParam{
            .input = "user@server.com:/path/to/repo",
            .expected = "ssh://user@server.com/path/to/repo",
            .parsed =
                ParsedURL{
                    .scheme = "ssh",
                    .authority =
                        ParsedURL::Authority{
                            .host = "server.com",
                            .user = "user",
                        },
                    .path = {"", "path", "to", "repo"},
                },
        },
#ifndef _WIN32
        // Absolute path (becomes file:)
        FixGitURLParam{
            .input = "/home/me/repo",
            .expected = "file:///home/me/repo",
            .parsed =
                ParsedURL{
                    .scheme = "file",
                    .authority = ParsedURL::Authority{},
                    .path = {"", "home", "me", "repo"},
                },
        },
#else
        // Absolute path (becomes file:) (Windows)
        FixGitURLParam{
            .input = "C:\\home\\me\\repo",
            .expected = "file:///C:/home/me/repo",
            .parsed =
                ParsedURL{
                    .scheme = "file",
                    .authority = ParsedURL::Authority{},
                    .path = {"", "C:", "home", "me", "repo"},
                },
        },
#endif
        // Already file: scheme
        FixGitURLParam{
            .input = "file:/var/repos/x",
            .expected = "file:/var/repos/x",
            .parsed =
                ParsedURL{
                    .scheme = "file",
                    .authority = std::nullopt,
                    .path = {"", "var", "repos", "x"},
                },
        },
        // git+file scheme
        FixGitURLParam{
            .input = "git+file:///var/repos/x",
            .expected = "file:///var/repos/x",
            .parsed =
                ParsedURL{
                    .scheme = "file",
                    .authority = ParsedURL::Authority{},
                    .path = {"", "var", "repos", "x"},
                },
        },
#ifndef _WIN32
        // absolute path with a space
        FixGitURLParam{
            .input = "/repos/git repo",
            .expected = "file:///repos/git%20repo",
            .parsed =
                ParsedURL{
                    .scheme = "file",
                    .authority = ParsedURL::Authority{},
                    .path = {"", "repos", "git repo"},
                },
        },
        // quoted path
        FixGitURLParam{
            .input = "/repos/\"git repo\"",
            .expected = "file:///repos/%22git%20repo%22",
            .parsed =
                ParsedURL{
                    .scheme = "file",
                    .authority = ParsedURL::Authority{},
                    .path = {"", "repos", "\"git repo\""},
                },
        },
#else
        // absolute path with a space (Windows)
        FixGitURLParam{
            .input = "C:\\repos\\git repo",
            .expected = "file:///C:/repos/git%20repo",
            .parsed =
                ParsedURL{
                    .scheme = "file",
                    .authority = ParsedURL::Authority{},
                    .path = {"", "C:", "repos", "git repo"},
                },
        },
        // quoted path (Windows)
        FixGitURLParam{
            .input = "C:\\repos\\\"git repo\"",
            .expected = "file:///C:/repos/%22git%20repo%22",
            .parsed =
                ParsedURL{
                    .scheme = "file",
                    .authority = ParsedURL::Authority{},
                    .path = {"", "C:", "repos", "\"git repo\""},
                },
        },
#endif
        // IPV6 test case
        FixGitURLParam{
            .input = "user@[2001:db8:1::2]:/home/file",
            .expected = "ssh://user@[2001:db8:1::2]/home/file",
            .parsed =
                ParsedURL{
                    .scheme = "ssh",
                    .authority =
                        ParsedURL::Authority{
                            .hostType = HostType::IPv6,
                            .host = "2001:db8:1::2",
                            .user = "user",
                        },
                    .path = {"", "home", "file"},
                },
        },
        // https://github.com/NixOS/nix/issues/14867
        // Verify input doesn't trigger an assert.
        // Intent is git@github, but gets parsed as git scheme with a relative path
        FixGitURLParam{
            .input = "git:github.com:nixos/nixpkgs",
            .expected = "git:github.com:nixos/nixpkgs",
            .parsed =
                ParsedURL{
                    .scheme = "git",
                    .authority = std::nullopt,
                    .path = {"github.com:nixos", "nixpkgs"},
                },
        },
        // https://github.com/NixOS/nix/issues/14867#issuecomment-3699499232
        // Verify input doesn't trigger an assert.
        // The authority should have a "//" prefix, but instead gets parsed as a path component
        FixGitURLParam{
            .input = "git+https:/codeberg.org/forgejo/forgejo",
            .expected = "https:/codeberg.org/forgejo/forgejo",
            .parsed =
                ParsedURL{
                    .scheme = "https",
                    .authority = std::nullopt,
                    .path = {"", "codeberg.org", "forgejo", "forgejo"},
                },
        },
        FixGitURLParam{
            .input = "user%20@[::1]:repo/path",
            .expected = "ssh://user%2520@[::1]/repo/path",
            .parsed =
                ParsedURL{
                    .scheme = "ssh",
                    .authority =
                        ParsedURL::Authority{
                            .hostType = ParsedURL::Authority::HostType::IPv6,
                            .host = "::1",
                            .user = "user%20",
                        },
                    .path = {"", "repo", "path"},
                },
        },
        // IPv6 SCP-like. Looks like a port but is actually a path.
        FixGitURLParam{
            .input = "[2a02:8071:8192:c100:311d:192d:81ac:11ea]:12345",
            .expected = "ssh://[2a02:8071:8192:c100:311d:192d:81ac:11ea]/12345",
            .parsed =
                ParsedURL{
                    .scheme = "ssh",
                    .authority =
                        ParsedURL::Authority{
                            .hostType = ParsedURL::Authority::HostType::IPv6,
                            .host = "2a02:8071:8192:c100:311d:192d:81ac:11ea",
                            .user = std::nullopt,
                        },
                    .path = {"", "12345"},
                },
        },
#ifndef _WIN32
        // Treats percent as a literal and not pct-encoding.
        FixGitURLParam{
            .input = "/a/b/%20",
            .expected = "file:///a/b/%2520",
            .parsed =
                ParsedURL{
                    .scheme = "file",
                    .authority = ParsedURL::Authority{},
                    .path = {"", "a", "b", "%20"},
                },
        },
#else
        // Treats percent as a literal and not pct-encoding (Windows).
        FixGitURLParam{
            .input = "C:\\a\\b\\%20",
            .expected = "file:///C:/a/b/%2520",
            .parsed =
                ParsedURL{
                    .scheme = "file",
                    .authority = ParsedURL::Authority{},
                    .path = {"", "C:", "a", "b", "%20"},
                },
        },
#endif
        // Brackets in hostname (not IPv6). SSH's valid_hostname() accepts
        // brackets, so these are legal SSH aliases, even if they are not legal
        // DNS domains.
        FixGitURLParam{
            .input = "host[1]:repo",
            .expected = "ssh://host%5B1%5D/repo",
            .parsed =
                ParsedURL{
                    .scheme = "ssh",
                    .authority =
                        ParsedURL::Authority{
                            .host = "host[1]",
                        },
                    .path = {"", "repo"},
                },
        },
        // Leading `[` with `@[` later: git prefers `@[` (see host_end()
        // in connect.c), so `[user]` is the username and `[::1]` is IPv6.
        FixGitURLParam{
            .input = "[user]@[::1]:path",
            .expected = "ssh://%5Buser%5D@[::1]/path",
            .parsed =
                ParsedURL{
                    .scheme = "ssh",
                    .authority =
                        ParsedURL::Authority{
                            .hostType = HostType::IPv6,
                            .host = "::1",
                            .user = "[user]",
                        },
                    .path = {"", "path"},
                },
        },
        // Colon in the path part, not the host. Git splits at the first
        // `:`, so `notuser` is the host and the rest is path.
        // $ GIT_TRACE=1 git ls-remote 'notuser:notpass@notjusthost:restofpath'
        // → ssh notuser 'git-upload-pack notpass@notjusthost:restofpath'
        FixGitURLParam{
            .input = "notuser:notpass@notjusthost:restofpath",
            .expected = "ssh://notuser/notpass@notjusthost:restofpath",
            .parsed =
                ParsedURL{
                    .scheme = "ssh",
                    .authority =
                        ParsedURL::Authority{
                            .host = "notuser",
                        },
                    .path = {"", "notpass@notjusthost:restofpath"},
                },
        }));

TEST_P(FixGitURLTestSuite, parsesVariedGitUrls)
{
    auto & p = GetParam();
    const auto actual = fixGitURL(p.input);
    EXPECT_EQ(actual, p.parsed);
    EXPECT_EQ(actual.to_string(), p.expected);
}

// This is an idempotence-like condition: every SCP URL has a corresponding bona fide URL that will parse correctly.
TEST_P(FixGitURLTestSuite, parsedNormalized)
{
    auto & p = GetParam();
    const auto actual = fixGitURL(p.expected);
    EXPECT_EQ(actual, p.parsed);
    EXPECT_EQ(actual.to_string(), p.expected);
}

TEST_F(FixGitURLTestSuite, rejectFileURLWithAuthority)
{
    /* From the underlying `parseURL` validations. */
    EXPECT_THAT(
        []() { fixGitURL("file://var/repos/x"); },
        ::testing::ThrowsMessage<BadURL>(
            testing::HasSubstrIgnoreANSIMatcher("file:// URL 'file://var/repos/x' has unexpected authority 'var'")));
}

TEST_F(FixGitURLTestSuite, rejectRelativePath)
{
    /* From the underlying `parseURL` validations. */
    EXPECT_THAT(
        []() { fixGitURL("relative/repo"); },
        ::testing::ThrowsMessage<BadURL>(testing::HasSubstrIgnoreANSIMatcher("doesn't have a scheme")));
}

TEST_F(FixGitURLTestSuite, rejectEmptyPathGitScp)
{
    /* Reject SCP-style URLs with no path component. */
    EXPECT_THAT(
        []() { fixGitURL("host:"); },
        ::testing::ThrowsMessage<BadURL>(
            testing::HasSubstrIgnoreANSIMatcher("SCP-style Git URL 'host:' has an empty path")));
}

TEST_F(FixGitURLTestSuite, rejectMalformedBracketedURLs)
{
    /* Brackets not in host position go through the colon-based path,
       consistent with git (which also finds the first colon). These
       are garbage parses, but SSH's `valid_hostname()` accepts brackets
       so they can't be rejected outright. */

    /* First colon is inside brackets → schemeOrHost = "user[2001". */
    auto parsed1 = fixGitURL("user[2001:db8:1::2]:/home/@file");
    EXPECT_EQ(parsed1.scheme, "ssh");
    EXPECT_EQ(parsed1.authority->host, "user[2001");

    /* First colon is before brackets → schemeOrHost = "user". */
    auto parsed2 = fixGitURL("user:[2001:db8:1::2]:/home/@file");
    EXPECT_EQ(parsed2.scheme, "ssh");
    EXPECT_EQ(parsed2.authority->host, "user");

    /* `user:@[...]` has `@[` so enters the IPv6 bracket path.
       The bracket regex matches on `[2001:db8:1::2]:/home/file`,
       and everything before `@[` becomes the username (`user:`). */
    auto parsed3 = fixGitURL("user:@[2001:db8:1::2]:/home/file");
    EXPECT_EQ(parsed3.scheme, "ssh");
    EXPECT_EQ(parsed3.authority->host, "2001:db8:1::2");
    EXPECT_EQ(parsed3.authority->user, "user:");
}

TEST_F(FixGitURLTestSuite, mismatchedBrackets)
{
    /* Missing `]`: git's `host_end()` falls back to `end = host` and
       finds the first `:` as separator. We do the same — fall through
       to the colon-based path.
       $ GIT_TRACE=1 git ls-remote 'user@[host:path'
       → ssh 'user@[host' 'git-upload-pack path' */
    auto parsed1 = fixGitURL("user@[host:path");
    EXPECT_EQ(parsed1.scheme, "ssh");
    EXPECT_EQ(parsed1.authority->user, "user");
    EXPECT_EQ(parsed1.authority->host, "[host");

    /* Leading `[` with no `]`: same fallback to colon-based path.
       $ GIT_TRACE=1 git ls-remote '[:path'
       → ssh '[' 'git-upload-pack path' */
    auto parsed2 = fixGitURL("[:path");
    EXPECT_EQ(parsed2.scheme, "ssh");
    EXPECT_EQ(parsed2.authority->host, "[");

    /* `]` present but not followed by `:` — not SCP-style, let
       parseURL handle it. */
    EXPECT_THAT(
        []() { fixGitURL("user@[::1]/path"); },
        ::testing::ThrowsMessage<BadURL>(testing::HasSubstrIgnoreANSIMatcher("is not a valid URL")));

    /* Nested `[` inside brackets: `[[]:path` has `]` at position 2
       followed by `:`. Parsed as bracketed host `[[]`, but `[` is
       not valid IPv6. Git also parses this way (strips brackets,
       gets host `[`, SSH rejects).
       $ GIT_TRACE=1 git ls-remote '[[]:path'
       → ssh '[' 'git-upload-pack path' */
    EXPECT_THAT(
        []() { fixGitURL("[[]:path"); },
        ::testing::ThrowsMessage<BadURL>(testing::HasSubstrIgnoreANSIMatcher("is not a valid IPv6 address")));
}

TEST_F(FixGitURLTestSuite, slashBeforeColonIsNotScp)
{
    /* A slash before the first colon means it's not SCP — consistent
       with git's `url_is_local_not_ssh()`. */
    EXPECT_THAT(
        []() { fixGitURL("x@foo/bar:baz"); },
        ::testing::ThrowsMessage<BadURL>(testing::HasSubstrIgnoreANSIMatcher("doesn't have a scheme")));
}

TEST_F(FixGitURLTestSuite, noColonIsNotScp)
{
    /* No `:` at all means not SCP — consistent with git's
       `url_is_local_not_ssh()` in `connect.c`.
       $ GIT_TRACE=1 git ls-remote 'user@[host]'
       → git-upload-pack ']'  (treated as local, not SCP)
       $ GIT_TRACE=1 git ls-remote 'user@[host]/path'
       → git-upload-pack ']/path'  (treated as local, not SCP) */
    EXPECT_THAT(
        []() { fixGitURL("user@[host]"); },
        ::testing::ThrowsMessage<BadURL>(testing::HasSubstrIgnoreANSIMatcher("is not a valid URL")));
    EXPECT_THAT(
        []() { fixGitURL("user@[host]/path"); },
        ::testing::ThrowsMessage<BadURL>(testing::HasSubstrIgnoreANSIMatcher("is not a valid URL")));
}

TEST_F(FixGitURLTestSuite, gitBugDiscardedCharsBetweenBracketAndColon)
{
    /* Git's `host_end()` returns `end` past `]`, then `strchr(end, ':')`
       finds `:` anywhere after — silently discarding characters between
       `]` and `:`. This is a git bug; we refuse to parse as SCP.
       $ GIT_TRACE=1 git ls-remote 'user@[::1]foo:path'
       → ssh user@::1 'git-upload-pack path'  (git discards `foo`) */
    EXPECT_THAT(
        []() { fixGitURL("user@[::1]foo:path"); },
        ::testing::ThrowsMessage<BadURL>(testing::HasSubstrIgnoreANSIMatcher("is not a valid URL")));
}

struct ParseURLSuccessCase
{
    std::string_view input;
    ParsedURL expected;
};

class ParseURLSuccess : public ::testing::TestWithParam<ParseURLSuccessCase>
{};

INSTANTIATE_TEST_SUITE_P(
    ParseURLSuccessCases,
    ParseURLSuccess,
    ::testing::Values(
        ParseURLSuccessCase{
            .input = "http://www.example.org/file.tar.gz",
            .expected =
                ParsedURL{
                    .scheme = "http",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "www.example.org",
                        },
                    .path = {"", "file.tar.gz"},
                    .query = (StringMap) {},
                    .fragment = "",
                },
        },
        ParseURLSuccessCase{
            .input = "https://www.example.org/file.tar.gz",
            .expected =
                ParsedURL{
                    .scheme = "https",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "www.example.org",
                        },
                    .path = {"", "file.tar.gz"},
                    .query = (StringMap) {},
                    .fragment = "",
                },
        },
        ParseURLSuccessCase{
            .input = "https://www.example.org/file.tar.gz?download=fast&when=now#hello",
            .expected =
                ParsedURL{
                    .scheme = "https",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "www.example.org",
                        },
                    .path = {"", "file.tar.gz"},
                    .query = (StringMap) {{"download", "fast"}, {"when", "now"}},
                    .fragment = "hello",
                },
        },
        ParseURLSuccessCase{
            .input = "file+https://www.example.org/video.mp4",
            .expected =
                ParsedURL{
                    .scheme = "file+https",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "www.example.org",
                        },
                    .path = {"", "video.mp4"},
                    .query = (StringMap) {},
                    .fragment = "",
                },
        },
        ParseURLSuccessCase{
            .input = "http://127.0.0.1:8080/file.tar.gz?download=fast&when=now#hello",
            .expected =
                ParsedURL{
                    .scheme = "http",
                    .authority =
                        Authority{
                            .hostType = HostType::IPv4,
                            .host = "127.0.0.1",
                            .port = 8080,
                        },
                    .path = {"", "file.tar.gz"},
                    .query = (StringMap) {{"download", "fast"}, {"when", "now"}},
                    .fragment = "hello",
                },
        },
        ParseURLSuccessCase{
            .input = "http://[fe80::818c:da4d:8975:415c\%25enp0s25]:8080",
            .expected =
                ParsedURL{
                    .scheme = "http",
                    .authority =
                        Authority{
                            .hostType = HostType::IPv6,
                            .host = "fe80::818c:da4d:8975:415c\%enp0s25",
                            .port = 8080,
                        },
                    .path = {""},
                    .query = (StringMap) {},
                    .fragment = "",
                },

        },
        ParseURLSuccessCase{
            .input = "http://[2a02:8071:8192:c100:311d:192d:81ac:11ea]:8080",
            .expected =
                ParsedURL{
                    .scheme = "http",
                    .authority =
                        Authority{
                            .hostType = HostType::IPv6,
                            .host = "2a02:8071:8192:c100:311d:192d:81ac:11ea",
                            .port = 8080,
                        },
                    .path = {""},
                    .query = (StringMap) {},
                    .fragment = "",
                },
        }));

TEST_P(ParseURLSuccess, parsesAsExpected)
{
    auto & p = GetParam();
    const auto parsed = parseURL(p.input);
    EXPECT_EQ(parsed, p.expected);
}

TEST_P(ParseURLSuccess, toStringRoundTrips)
{
    auto & p = GetParam();
    const auto parsed = parseURL(p.input);
    EXPECT_EQ(p.input, parsed.to_string());
}

TEST_P(ParseURLSuccess, makeSureFixGitURLDoesNotModify)
{
    auto & p = GetParam();
    const auto parsed = fixGitURL(std::string{p.input});
    EXPECT_EQ(p.input, parsed.to_string());
}

TEST(parseURL, parsesSimpleHttpUrlWithComplexFragment)
{
    auto s = "http://www.example.org/file.tar.gz?field=value#?foo=bar%23";
    auto parsed = parseURL(s);

    ParsedURL expected{
        .scheme = "http",
        .authority =
            Authority{
                .hostType = HostType::Name,
                .host = "www.example.org",
            },
        .path = {"", "file.tar.gz"},
        .query = (StringMap) {{"field", "value"}},
        .fragment = "?foo=bar#",
    };

    ASSERT_EQ(parsed, expected);
}

TEST(parseURL, rejectsAuthorityInUrlsWithFileTransportation)
{
    EXPECT_THAT(
        []() { parseURL("file://www.example.org/video.mp4"); },
        ::testing::ThrowsMessage<BadURL>(
            testing::HasSubstrIgnoreANSIMatcher("has unexpected authority 'www.example.org'")));
}

TEST(parseURL, parseEmptyQueryParams)
{
    auto s = "http://127.0.0.1:8080/file.tar.gz?&&&&&";
    auto parsed = parseURL(s);
    ASSERT_EQ(parsed.query, (StringMap) {});
}

TEST(parseURL, parseUserPassword)
{
    auto s = "http://user:pass@www.example.org:8080/file.tar.gz";
    auto parsed = parseURL(s);

    ParsedURL expected{
        .scheme = "http",
        .authority =
            Authority{
                .hostType = HostType::Name,
                .host = "www.example.org",
                .user = "user",
                .password = "pass",
                .port = 8080,
            },
        .path = {"", "file.tar.gz"},
        .query = (StringMap) {},
        .fragment = "",
    };

    ASSERT_EQ(parsed, expected);
    ASSERT_EQ(s, parsed.to_string());
}

TEST(parseURL, parseFileURLWithQueryAndFragment)
{
    auto s = "file:///none/of//your/business";
    auto parsed = parseURL(s);

    ParsedURL expected{
        .scheme = "file",
        .authority = Authority{},
        .path = {"", "none", "of", "", "your", "business"},
        .query = (StringMap) {},
        .fragment = "",
    };

    ASSERT_EQ(parsed.renderPath(), "/none/of//your/business");
    ASSERT_EQ(parsed, expected);
    ASSERT_EQ(s, parsed.to_string());
}

TEST(parseURL, parseFileURL)
{
    auto s = "file:/none/of/your/business/";
    auto parsed = parseURL(s);

    ParsedURL expected{
        .scheme = "file",
        .authority = std::nullopt,
        .path = {"", "none", "of", "your", "business", ""},
    };

    ASSERT_EQ(parsed.renderPath(), "/none/of/your/business/");
    ASSERT_EQ(parsed, expected);
    ASSERT_EQ(s, parsed.to_string());
}

TEST(parseURL, emptyFilePathIsRoot)
{
    auto url = parseURL("file://");
    EXPECT_EQ(url.path, (std::vector<std::string>{"", ""}));
    EXPECT_EQ(url.to_string(), "file:///");
}

TEST(parseURL, parseFileURLWithAuthority)
{
    auto s = "file://///of/your/business//";
    auto parsed = parseURL(s);

    ParsedURL expected{
        .scheme = "file",
        .authority = Authority{.host = ""},
        .path = {"", "", "", "of", "your", "business", "", ""},
    };

    ASSERT_EQ(parsed.path, expected.path);
    ASSERT_EQ(parsed.renderPath(), "///of/your/business//");
    ASSERT_EQ(parsed, expected);
    ASSERT_EQ(s, parsed.to_string());
}

TEST(parseURL, parseFileURLNoLeadingSlash)
{
    auto s = "file:none/of/your/business/";
    auto parsed = parseURL(s);

    ParsedURL expected{
        .scheme = "file",
        .authority = std::nullopt,
        .path = {"none", "of", "your", "business", ""},
    };

    ASSERT_EQ(parsed.renderPath(), "none/of/your/business/");
    ASSERT_EQ(parsed, expected);
    ASSERT_EQ("file:none/of/your/business/", parsed.to_string());
}

TEST(parseURL, parseHttpTrailingSlash)
{
    auto s = "http://example.com/";
    auto parsed = parseURL(s);

    ParsedURL expected{
        .scheme = "http",
        .authority = Authority{.host = "example.com"},
        .path = {"", ""},
    };

    ASSERT_EQ(parsed.renderPath(), "/");
    ASSERT_EQ(parsed, expected);
    ASSERT_EQ(s, parsed.to_string());
}

TEST(parseURL, parsedUrlsIsEqualToItself)
{
    auto s = "http://www.example.org/file.tar.gz";
    auto url = parseURL(s);

    ASSERT_TRUE(url == url);
}

TEST(parseURL, parsedUrlsWithUnescapedChars)
{
    /* Test for back-compat. Behavior is rather questionable, but
     * is ingrained pretty deep into how URL parsing is shared between
     * flakes and libstore.
     * 1. Unescaped spaces, quotes and shevron (^) in fragment.
     * 2. Unescaped spaces and quotes in query.
     */
    auto s = "http://www.example.org/file.tar.gz?query \"= 123\"#shevron^quote\"space ";

    /* Without leniency for back compat, this should throw. */
    EXPECT_THROW(parseURL(s), Error);

    /* With leniency for back compat, this should parse. */
    auto url = parseURL(s, /*lenient=*/true);

    EXPECT_EQ(url.fragment, "shevron^quote\"space ");

    auto query = StringMap{
        {"query \"", " 123\""},
    };

    EXPECT_EQ(url.query, query);
}

TEST(parseURL, parseFTPUrl)
{
    auto s = "ftp://ftp.nixos.org/downloads/nixos.iso";
    auto parsed = parseURL(s);

    ParsedURL expected{
        .scheme = "ftp",
        .authority = Authority{.hostType = HostType::Name, .host = "ftp.nixos.org"},
        .path = {"", "downloads", "nixos.iso"},
        .query = (StringMap) {},
        .fragment = "",
    };

    ASSERT_EQ(parsed, expected);
    ASSERT_EQ(s, parsed.to_string());
}

TEST(parseURL, parsesAnythingInUriFormat)
{
    auto s = "whatever://github.com/NixOS/nixpkgs.git";
    auto parsed = parseURL(s);
    ASSERT_EQ(s, parsed.to_string());
}

TEST(parseURL, parsesAnythingInUriFormatWithoutDoubleSlash)
{
    auto s = "whatever:github.com/NixOS/nixpkgs.git";
    auto parsed = parseURL(s);
    ASSERT_EQ(s, parsed.to_string());
}

TEST(parseURL, emptyStringIsInvalidURL)
{
    ASSERT_THROW(parseURL(""), Error);
}

TEST(parseURL, parsesHttpUrlWithEmptyPort)
{
    auto s = "http://www.example.org:/file.tar.gz?foo=bar";
    auto parsed = parseURL(s);

    ParsedURL expected{
        .scheme = "http",
        .authority =
            Authority{
                .hostType = HostType::Name,
                .host = "www.example.org",
            },
        .path = {"", "file.tar.gz"},
        .query = (StringMap) {{"foo", "bar"}},
        .fragment = "",
    };

    ASSERT_EQ(parsed, expected);
    ASSERT_EQ("http://www.example.org/file.tar.gz?foo=bar", parsed.to_string());
}

/* ----------------------------------------------------------------------------
 * parseURLRelative
 * --------------------------------------------------------------------------*/

struct ParseURLRelativeParam
{
    std::string_view base;
    std::string_view relative;
    ParsedURL expected;
    std::string description;
};

class ParseURLRelativeTestSuite : public ::testing::TestWithParam<ParseURLRelativeParam>
{};

TEST_P(ParseURLRelativeTestSuite, baseRoundTrips)
{
    auto & p = GetParam();
    auto base = parseURL(p.base);
    EXPECT_EQ(base.to_string(), p.base);
}

TEST_P(ParseURLRelativeTestSuite, relativeRoundTrips)
{
    auto & p = GetParam();
    auto parsed = parsePossiblyRelativeURL(p.relative);
    auto str = renderURL(parsed);
    EXPECT_EQ(str, p.relative);
}

TEST_P(ParseURLRelativeTestSuite, resolve)
{
    auto & p = GetParam();
    auto base = parseURL(p.base);
    auto parsed = parseURLRelative(p.relative, base);
    EXPECT_EQ(parsed, p.expected);
}

INSTANTIATE_TEST_SUITE_P(
    parseURLRelative,
    ParseURLRelativeTestSuite,
    ::testing::Values(
        ParseURLRelativeParam{
            .base = "http://example.org/dir/page.html",
            .relative = "subdir/file.txt",
            .expected =
                ParsedURL{
                    .scheme = "http",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "example.org",
                        },
                    .path = {"", "dir", "subdir", "file.txt"},
                },
            .description = "resolvesRelativePath",
        },
        ParseURLRelativeParam{
            .base = "http://[fe80::818c:da4d:8975:415c]/dir/page.html",
            .relative = "subdir/file.txt",
            .expected =
                ParsedURL{
                    .scheme = "http",
                    .authority =
                        Authority{
                            .hostType = HostType::IPv6,
                            .host = "fe80::818c:da4d:8975:415c",
                        },
                    .path = {"", "dir", "subdir", "file.txt"},
                },
            .description = "baseUrlIpv6AddressWithoutZoneId",
        },
        ParseURLRelativeParam{
            .base = "http://[fe80::818c:da4d:8975:415c\%25enp0s25]:8080/dir/page.html",
            .relative = "subdir/file2.txt",
            .expected =
                ParsedURL{
                    .scheme = "http",
                    .authority =
                        Authority{
                            .hostType = HostType::IPv6,
                            .host = "fe80::818c:da4d:8975:415c%enp0s25",
                            .port = 8080,
                        },
                    .path = {"", "dir", "subdir", "file2.txt"},
                },
            .description = "resolvesRelativePathIpv6AddressWithZoneId",
        },
        ParseURLRelativeParam{
            .base = "http://example.org/dir/page.html",
            .relative = "./subdir/file.txt",
            .expected =
                ParsedURL{
                    .scheme = "http",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "example.org",
                        },
                    .path = {"", "dir", "subdir", "file.txt"},
                },
            .description = "resolvesRelativePathWithDot",
        },
        ParseURLRelativeParam{
            .base = "http://example.org:234/dir/page.html",
            .relative = "../up.txt",
            .expected =
                ParsedURL{
                    .scheme = "http",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "example.org",
                            .port = 234,
                        },
                    .path = {"", "up.txt"},
                },
            .description = "resolvesParentDirectory",
        },
        ParseURLRelativeParam{
            .base = "http://example.org:234/dir\%2Ffirst-trick/another-dir\%2Fsecond-trick/page.html",
            .relative = "../up.txt",
            .expected =
                ParsedURL{
                    .scheme = "http",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "example.org",
                            .port = 234,
                        },
                    .path = {"", "dir/first-trick", "up.txt"},
                },
            .description = "resolvesParentDirectoryNotTrickedByEscapedSlash",
        },
        ParseURLRelativeParam{
            .base = "http://example.org/dir/page.html",
            .relative = "/rooted.txt",
            .expected =
                ParsedURL{
                    .scheme = "http",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "example.org",
                        },
                    .path = {"", "rooted.txt"},
                },
            .description = "replacesPathWithAbsoluteRelative",
        },
        ParseURLRelativeParam{
            .base = "https://www.example.org/path/index.html?z=3",
            .relative = "other.html?x=1&y=2#frag",
            .expected =
                ParsedURL{
                    .scheme = "https",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "www.example.org",
                        },
                    .path = {"", "path", "other.html"},
                    .query = {{"x", "1"}, {"y", "2"}},
                    .fragment = "frag",
                },
            .description = "keepsQueryAndFragmentFromRelative",
        },
        ParseURLRelativeParam{
            .base = "http://example.org/path/page.html",
            .relative = "https://127.0.0.1.org/secure",
            .expected =
                ParsedURL{
                    .scheme = "https",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "127.0.0.1.org",
                        },
                    .path = {"", "secure"},
                },
            .description = "absOverride",
        },
        ParseURLRelativeParam{
            .base = "http://example.org/path/page.html",
            .relative = "https://[fe80::818c:da4d:8975:415c\%25enp0s25]/secure?foo=bar",
            .expected =
                ParsedURL{
                    .scheme = "https",
                    .authority =
                        Authority{
                            .hostType = HostType::IPv6,
                            .host = "fe80::818c:da4d:8975:415c%enp0s25",
                        },
                    .path = {"", "secure"},
                    .query = {{"foo", "bar"}},
                },
            .description = "absOverrideWithZoneId",
        },
        ParseURLRelativeParam{
            .base = "mailto:mail-base@bar.baz?bcc=alice@asdf.com",
            .relative = "mailto:mail-override@foo.bar?subject=url-testing",
            .expected =
                ParsedURL{
                    .scheme = "mailto",
                    .path = {"mail-override@foo.bar"},
                    .query = {{"subject", "url-testing"}},
                },
            .description = "bothWithoutAuthority",
        },
        ParseURLRelativeParam{
            .base = "https://www.example.org/path/index.html?a\%20b=5\%206&x\%20y=34#frag",
            .relative = "",
            .expected =
                ParsedURL{
                    .scheme = "https",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "www.example.org",
                        },
                    .path = {"", "path", "index.html"},
                    .query = {{"a b", "5 6"}, {"x y", "34"}},
                },
            .description = "emptyRelative",
        },
        ParseURLRelativeParam{
            .base = "https://www.example.org/path/index.html?a\%20b=5\%206&x\%20y=34#frag",
            .relative = "#frag2",
            .expected =
                ParsedURL{
                    .scheme = "https",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "www.example.org",
                        },
                    .path = {"", "path", "index.html"},
                    .query = {{"a b", "5 6"}, {"x y", "34"}},
                    .fragment = "frag2",
                },
            .description = "fragmentRelative",
        },
        ParseURLRelativeParam{
            .base = "https://www.example.org/path/index.html?a\%20b=5\%206&x\%20y=34#frag",
            .relative = "#",
            .expected =
                ParsedURL{
                    .scheme = "https",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "www.example.org",
                        },
                    .path = {"", "path", "index.html"},
                    .query = {{"a b", "5 6"}, {"x y", "34"}},
                    .fragment = "",
                },
            .description = "emptyFragmentRelative",
        },
        ParseURLRelativeParam{
            .base = "https://www.example.org/path/index.html?a\%20b=5\%206&x\%20y=34#frag",
            .relative = "?",
            .expected =
                ParsedURL{
                    .scheme = "https",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "www.example.org",
                        },
                    .path = {"", "path", "index.html"},
                    .query = {},
                },
            .description = "emptyQueryRelative",
        },
        ParseURLRelativeParam{
            .base = "https://www.example.org/path/index.html?a\%20b=5\%206&x\%20y=34#frag",
            .relative = "?asdf\%20qwer=1\%202\%203",
            .expected =
                ParsedURL{
                    .scheme = "https",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "www.example.org",
                        },
                    .path = {"", "path", "index.html"},
                    .query = {{"asdf qwer", "1 2 3"}},
                },
            .description = "queryRelative",
        },
        ParseURLRelativeParam{
            .base = "https://www.example.org/path/index.html?a\%20b=5\%206&x\%20y=34#frag",
            .relative = "?asdf\%20qwer=1\%202\%203#frag2",
            .expected =
                ParsedURL{
                    .scheme = "https",
                    .authority =
                        Authority{
                            .hostType = HostType::Name,
                            .host = "www.example.org",
                        },
                    .path = {"", "path", "index.html"},
                    .query = {{"asdf qwer", "1 2 3"}},
                    .fragment = "frag2",
                },
            .description = "queryFragmentRelative",
        }),
    [](const auto & info) { return info.param.description; });

/**
 * A test name from @p index and @p s, keeping only what gtest allows.
 */
static std::string testName(size_t index, std::string_view s)
{
    std::string res = std::to_string(index);
    for (char c : s)
        res += std::isalnum(static_cast<unsigned char>(c)) ? c : '_';
    return res;
}

struct ResolveParam
{
    std::string_view base;
    std::string_view relative;
    std::string_view expected;
};

class ParseURLRelativeResolve : public ::testing::TestWithParam<ResolveParam>
{};

TEST_P(ParseURLRelativeResolve, resolves)
{
    auto & [base, relative, expected] = GetParam();
    auto resolved = parseURLRelative(relative, parseURL(base));
    EXPECT_EQ(resolved, parseURL(expected));
    EXPECT_EQ(resolved.to_string(), expected);
}

TEST_P(ParseURLRelativeResolve, resolvesParsed)
{
    auto & [base, relative, expected] = GetParam();
    auto parsed = parsePossiblyRelativeURL(relative);
    auto * ref = std::get_if<ParsedRelativeUrl>(&parsed);
    if (!ref)
        GTEST_SKIP() << "has a scheme, so is not a relative reference";
    EXPECT_EQ(resolveParsedRelativeUrl(*ref, parseURL(base)), parseURL(expected));
}

/**
 * The examples of RFC 3986, section 5.4, which all resolve against the
 * same base, plus some with empty segments (`//`), which dot segment
 * removal keeps (section 5.2.4) but the examples do not cover.
 *
 * Where Nix differs from the RFC, the expected value is what Nix gives,
 * with the RFC's in a comment. Most of these are not about resolution:
 * Nix drops queries without `=` (`?y`, and the base's `?q`), and
 * percent-encodes `;` and `=` in paths (`;x`, and the base's `d;p`) and
 * `/` in fragments (`g#s/./x`).
 */
INSTANTIATE_TEST_SUITE_P(
    rfc3986Examples,
    ParseURLRelativeResolve,
    ::testing::ValuesIn([] {
        static constexpr std::string_view base = "http://a/b/c/d;p?q";
        return std::vector<ResolveParam>{
            /* 5.4.1. Normal Examples */
            {base, "g:h", "g:h"},
            {base, "g", "http://a/b/c/g"},
            {base, "./g", "http://a/b/c/g"},
            {base, "g/", "http://a/b/c/g/"},
            {base, "/g", "http://a/g"},
            {base, "//g", "http://g"},
            {base, "?y", "http://a/b/c/d%3Bp"},   // RFC: http://a/b/c/d;p?y
            {base, "g?y", "http://a/b/c/g"},      // RFC: http://a/b/c/g?y
            {base, "#s", "http://a/b/c/d%3Bp#s"}, // RFC: http://a/b/c/d;p?q#s
            {base, "g#s", "http://a/b/c/g#s"},
            {base, "g?y#s", "http://a/b/c/g#s"},       // RFC: http://a/b/c/g?y#s
            {base, ";x", "http://a/b/c/%3Bx"},         // RFC: http://a/b/c/;x
            {base, "g;x", "http://a/b/c/g%3Bx"},       // RFC: http://a/b/c/g;x
            {base, "g;x?y#s", "http://a/b/c/g%3Bx#s"}, // RFC: http://a/b/c/g;x?y#s
            {base, "", "http://a/b/c/d%3Bp"},          // RFC: http://a/b/c/d;p?q
            {base, ".", "http://a/b/c/"},
            {base, "./", "http://a/b/c/"},
            {base, "..", "http://a/b/"},
            {base, "../", "http://a/b/"},
            {base, "../g", "http://a/b/g"},
            {base, "../..", "http://a/"},
            {base, "../../", "http://a/"},
            {base, "../../g", "http://a/g"},
            /* 5.4.2. Abnormal Examples */
            {base, "../../../g", "http://a/g"},
            {base, "../../../../g", "http://a/g"},
            {base, "/./g", "http://a/g"},
            {base, "/../g", "http://a/g"},
            {base, "g.", "http://a/b/c/g."},
            {base, ".g", "http://a/b/c/.g"},
            {base, "g..", "http://a/b/c/g.."},
            {base, "..g", "http://a/b/c/..g"},
            {base, "./../g", "http://a/b/g"},
            {base, "./g/.", "http://a/b/c/g/"},
            {base, "g/./h", "http://a/b/c/g/h"},
            {base, "g/../h", "http://a/b/c/h"},
            {base, "g;x=1/./y", "http://a/b/c/g%3Bx%3D1/y"}, // RFC: http://a/b/c/g;x=1/y
            {base, "g;x=1/../y", "http://a/b/c/y"},
            {base, "g?y/./x", "http://a/b/c/g"},             // RFC: http://a/b/c/g?y/./x
            {base, "g?y/../x", "http://a/b/c/g"},            // RFC: http://a/b/c/g?y/../x
            {base, "g#s/./x", "http://a/b/c/g#s%2F.%2Fx"},   // RFC: http://a/b/c/g#s/./x
            {base, "g#s/../x", "http://a/b/c/g#s%2F..%2Fx"}, // RFC: http://a/b/c/g#s/../x
            {base, "http:g", "http:g"},
            /* Empty segments are kept, unlike by `CanonPath`. */
            {base, "g//h", "http://a/b/c/g//h"},
            {base, "g//h/../i", "http://a/b/c/g//i"},
            {base, "g//../i", "http://a/b/c/g/i"},
            {base, "g//.", "http://a/b/c/g//"},
            /* A network-path reference has its own path. */
            {base, "//g/x/../y", "http://g/y"},
            /* So does a reference with a scheme, and its dot segments are
               removed too (section 5.2.2). */
            {base, "http://g/x/../y", "http://g/y"},
        };
    }()),
    [](const auto & info) { return testName(info.index, info.param.relative); });

/**
 * The empty-path branch of section 5.2.2, which the RFC's base, with its
 * `;` and its query without `=`, cannot show.
 */
INSTANTIATE_TEST_SUITE_P(
    emptyPath,
    ParseURLRelativeResolve,
    ::testing::Values(
        ResolveParam{"http://a/b/c/d?k=v", "", "http://a/b/c/d?k=v"},
        ResolveParam{"http://a/b/c/d?k=v", "#s", "http://a/b/c/d?k=v#s"},
        ResolveParam{"http://a/b/c/d?k=v", "?y=1", "http://a/b/c/d?y=1"}),
    [](const auto & info) { return testName(info.index, info.param.relative); });

/**
 * Only an empty path keeps the base's query: the network-path,
 * absolute-path and merge branches of section 5.2.2 do not.
 */
INSTANTIATE_TEST_SUITE_P(
    baseQuery,
    ParseURLRelativeResolve,
    ::testing::Values(
        ResolveParam{
            "https://www.example.org/path/index.html?z=3", "other.html", "https://www.example.org/path/other.html"},
        ResolveParam{
            "https://www.example.org/path/index.html?z=3", "/other.html", "https://www.example.org/other.html"},
        ResolveParam{"https://www.example.org/path/index.html?z=3", "//other.org/x", "https://other.org/x"},
        /* An empty base path, with an authority, merges as `/`
           (section 5.2.3). */
        ResolveParam{"http://example.org?z=3", "g", "http://example.org/g"},
        /* Going above the root of a cache without a path. */
        ResolveParam{"https://cache.example", "../nar/x", "https://cache.example/nar/x"}),
    [](const auto & info) { return testName(info.index, info.param.relative); });

/**
 * Bases without an authority, where removing dot segments has to be
 * careful about the start of the path.
 */
INSTANTIATE_TEST_SUITE_P(
    noAuthority,
    ParseURLRelativeResolve,
    ::testing::Values(
        ResolveParam{"foo:a/b", "../c", "foo:/c"},
        ResolveParam{"foo:a/b/c", "../../g", "foo:/g"},
        /* A `.` is kept in front of a `//`, which would otherwise be read
           as an authority. */
        ResolveParam{"foo:/a", "/.//x", "foo:/.//x"},
        ResolveParam{"foo:/a", "/.///x", "foo:/.///x"}),
    [](const auto & info) { return testName(info.index, info.param.relative); });

TEST(parseURLRelative, networkPathRefKeepsAuthority)
{
    /* A network-path reference keeps its authority as a relative URL too. */
    EXPECT_EQ(ParsedRelativeUrl::parse("//g/x").to_string(), "//g/x");
}

struct ResolveErrorParam
{
    std::string_view base;
    std::string_view relative;
    std::string_view message;
};

class ParseURLRelativeResolveError : public ::testing::TestWithParam<ResolveErrorParam>
{};

TEST_P(ParseURLRelativeResolveError, throws)
{
    auto & [base, relative, message] = GetParam();
    EXPECT_THAT(
        [&] { parseURLRelative(relative, parseURL(base)); },
        ::testing::ThrowsMessage<BadURL>(testing::HasSubstrIgnoreANSIMatcher(std::string{message})));
}

INSTANTIATE_TEST_SUITE_P(
    parseURLRelative,
    ParseURLRelativeResolveError,
    ::testing::Values(
        /* As for `parseURL`, a `file:` URL may not get a host. */
        ResolveErrorParam{"file:///foo", "//evil/x", "has unexpected authority 'evil'"},
        /* Errors name the base URL. */
        ResolveErrorParam{
            "http://a/b",
            "http://[bad",
            "while resolving possibly-relative url 'http://[bad' against base URL 'http://a/b'"}),
    [](const auto & info) { return testName(info.index, info.param.relative); });

/* ----------------------------------------------------------------------------
 * ParsedURL::canonicalise
 * --------------------------------------------------------------------------*/

struct CanonicaliseParam
{
    std::string_view url;
    std::string_view expected;
};

class ParsedURLCanonicalise : public ::testing::TestWithParam<CanonicaliseParam>
{};

TEST_P(ParsedURLCanonicalise, canonicalises)
{
    auto & [url, expected] = GetParam();
    EXPECT_EQ(parseURL(url).canonicalise(), parseURL(expected));
    EXPECT_EQ(parseURL(url).canonicalise().to_string(), expected);
}

/* RFC 3986's dot segment removal (section 5.2.4): empty segments and a
   trailing `/` are kept. */
INSTANTIATE_TEST_SUITE_P(
    ParsedURL,
    ParsedURLCanonicalise,
    ::testing::Values(
        CanonicaliseParam{"http://a/b/./c/../d", "http://a/b/d"},
        CanonicaliseParam{"http://a/b/c/..", "http://a/b/"},
        CanonicaliseParam{"http://a/b/c/.", "http://a/b/c/"},
        CanonicaliseParam{"http://a/../../g", "http://a/g"},
        CanonicaliseParam{"http://a/b//c/./d/", "http://a/b//c/d/"},
        CanonicaliseParam{"http://a/b//../c", "http://a/b/c"},
        CanonicaliseParam{"http://a/b/", "http://a/b/"},
        CanonicaliseParam{"foo:a/../b", "foo:/b"},
        CanonicaliseParam{"foo:/.///x", "foo:/.///x"}),
    [](const auto & info) { return testName(info.index, info.param.url); });

/* What Git LFS gets from a remote URL: `Fetch` canonicalises it, and the
   ssh branch passes the path to `git-lfs-authenticate` as is. */
class GitLfsRemotePath : public ::testing::TestWithParam<CanonicaliseParam>
{};

TEST_P(GitLfsRemotePath, canonicalised)
{
    auto & [remote, path] = GetParam();
    EXPECT_EQ(fixGitURL(std::string{remote}).canonicalise().renderPath(false), path);
}

INSTANTIATE_TEST_SUITE_P(
    ParsedURL,
    GitLfsRemotePath,
    ::testing::Values(
        CanonicaliseParam{"git@host:owner/repo/", "/owner/repo/"},
        CanonicaliseParam{"ssh://git@host/owner/repo/", "/owner/repo/"},
        CanonicaliseParam{"git@host:owner//repo", "/owner//repo"},
        CanonicaliseParam{"https://git-server.com//", "//"}),
    [](const auto & info) { return testName(info.index, info.param.url); });

/* ----------------------------------------------------------------------------
 * decodeQuery
 * --------------------------------------------------------------------------*/

TEST(decodeQuery, emptyStringYieldsEmptyMap)
{
    auto d = decodeQuery("");
    ASSERT_EQ(d, (StringMap) {});
}

TEST(decodeQuery, simpleDecode)
{
    auto d = decodeQuery("yi=one&er=two");
    ASSERT_EQ(d, ((StringMap) {{"yi", "one"}, {"er", "two"}}));
}

TEST(decodeQuery, decodeUrlEncodedArgs)
{
    auto d = decodeQuery("arg=%3D%3D%40%3D%3D");
    ASSERT_EQ(d, ((StringMap) {{"arg", "==@=="}}));
}

TEST(decodeQuery, decodeArgWithEmptyValue)
{
    auto d = decodeQuery("arg=");
    ASSERT_EQ(d, ((StringMap) {{"arg", ""}}));
}

/* ----------------------------------------------------------------------------
 * percentDecode
 * --------------------------------------------------------------------------*/

TEST(percentDecode, decodesUrlEncodedString)
{
    std::string s = "==@==";
    std::string d = percentDecode("%3D%3D%40%3D%3D");
    ASSERT_EQ(d, s);
}

TEST(percentDecode, multipleDecodesAreIdempotent)
{
    std::string once = percentDecode("%3D%3D%40%3D%3D");
    std::string twice = percentDecode(once);

    ASSERT_EQ(once, twice);
}

TEST(percentDecode, trailingPercent)
{
    std::string s = "==@==%";
    std::string d = percentDecode("%3D%3D%40%3D%3D%25");

    ASSERT_EQ(d, s);
}

TEST(percentDecode, incompleteEncoding)
{
    ASSERT_THAT(
        []() { percentDecode("%1"); },
        ::testing::ThrowsMessage<BadURL>(
            testing::HasSubstrIgnoreANSIMatcher("error: invalid URI parameter '%1': incomplete pct-encoding")));
}

/* ----------------------------------------------------------------------------
 * percentEncode
 * --------------------------------------------------------------------------*/

TEST(percentEncode, encodesUrlEncodedString)
{
    std::string s = percentEncode("==@==");
    std::string d = "%3D%3D%40%3D%3D";
    ASSERT_EQ(d, s);
}

TEST(percentEncode, keepArgument)
{
    std::string a = percentEncode("abd / def");
    std::string b = percentEncode("abd / def", "/");
    ASSERT_EQ(a, "abd%20%2F%20def");
    ASSERT_EQ(b, "abd%20/%20def");
}

TEST(percentEncode, inverseOfDecode)
{
    std::string original = "%3D%3D%40%3D%3D";
    std::string once = percentEncode(original);
    std::string back = percentDecode(once);

    ASSERT_EQ(back, original);
}

TEST(percentEncode, trailingPercent)
{
    std::string s = percentEncode("==@==%");
    std::string d = "%3D%3D%40%3D%3D%25";

    ASSERT_EQ(d, s);
}

TEST(percentEncode, yen)
{
    // https://en.wikipedia.org/wiki/Percent-encoding#Character_data
    std::string s = reinterpret_cast<const char *>(u8"円");
    std::string e = "%E5%86%86";

    ASSERT_EQ(percentEncode(s), e);
    ASSERT_EQ(percentDecode(e), s);
}

TEST(parseURL, gitlabNamespacedProjectUrls)
{
    // Test GitLab URL patterns with namespaced projects
    // These should preserve %2F encoding in the path
    auto s = "https://gitlab.example.com/api/v4/projects/group%2Fsubgroup%2Fproject/repository/archive.tar.gz";
    auto parsed = parseURL(s);

    ParsedURL expected{
        .scheme = "https",
        .authority = Authority{.hostType = HostType::Name, .host = "gitlab.example.com"},
        .path = {"", "api", "v4", "projects", "group/subgroup/project", "repository", "archive.tar.gz"},
        .query = {},
        .fragment = "",
    };

    ASSERT_EQ(parsed, expected);
    ASSERT_EQ(s, parsed.to_string());
}

/* ----------------------------------------------------------------------------
 * pathSegments
 * --------------------------------------------------------------------------*/

struct ParsedURLPathSegmentsTestCase
{
    std::string url;
    std::vector<std::string> segments;
    std::string path;
    bool skipEmpty;
    std::string description;
};

class ParsedURLPathSegmentsTest : public ::testing::TestWithParam<ParsedURLPathSegmentsTestCase>
{};

TEST_P(ParsedURLPathSegmentsTest, segmentsAreCorrect)
{
    const auto & testCase = GetParam();
    auto segments = parseURL(testCase.url).pathSegments(/*skipEmpty=*/testCase.skipEmpty)
                    | std::ranges::to<decltype(testCase.segments)>();
    EXPECT_EQ(segments, testCase.segments);
    EXPECT_EQ(encodeUrlPath(segments), testCase.path);
}

TEST_P(ParsedURLPathSegmentsTest, to_string)
{
    const auto & testCase = GetParam();
    EXPECT_EQ(testCase.url, parseURL(testCase.url).to_string());
}

INSTANTIATE_TEST_SUITE_P(
    ParsedURL,
    ParsedURLPathSegmentsTest,
    ::testing::Values(
        ParsedURLPathSegmentsTestCase{
            .url = "scheme:",
            .segments = {""},
            .path = "",
            .skipEmpty = false,
            .description = "no_authority_empty_path",
        },
        ParsedURLPathSegmentsTestCase{
            .url = "scheme://",
            .segments = {""},
            .path = "",
            .skipEmpty = false,
            .description = "empty_authority_empty_path",
        },
        ParsedURLPathSegmentsTestCase{
            .url = "path:/",
            .segments = {"", ""},
            .path = "/",
            .skipEmpty = false,
            .description = "empty_authority_root_path",
        },
        ParsedURLPathSegmentsTestCase{
            .url = "scheme:///",
            .segments = {"", ""},
            .path = "/",
            .skipEmpty = false,
            .description = "empty_authority_empty_path_trailing",
        },
        ParsedURLPathSegmentsTestCase{
            .url = "scheme://example.com/",
            .segments = {"", ""},
            .path = "/",
            .skipEmpty = false,
            .description = "non_empty_authority_empty_path",
        },
        ParsedURLPathSegmentsTestCase{
            .url = "scheme://example.com//",
            .segments = {"", "", ""},
            .path = "//",
            .skipEmpty = false,
            .description = "non_empty_authority_non_empty_path",
        },
        ParsedURLPathSegmentsTestCase{
            .url = "scheme://example.com///path///with//strange/empty///segments////",
            .segments = {"path", "with", "strange", "empty", "segments"},
            .path = "path/with/strange/empty/segments",
            .skipEmpty = true,
            .description = "skip_all_empty_segments_with_authority",
        },
        ParsedURLPathSegmentsTestCase{
            .url = "scheme://example.com///lots///empty///",
            .segments = {"", "", "", "lots", "", "", "empty", "", "", ""},
            .path = "///lots///empty///",
            .skipEmpty = false,
            .description = "empty_segments_with_authority",
        },
        ParsedURLPathSegmentsTestCase{
            .url = "scheme:/path///with//strange/empty///segments////",
            .segments = {"path", "with", "strange", "empty", "segments"},
            .path = "path/with/strange/empty/segments",
            .skipEmpty = true,
            .description = "skip_all_empty_segments_no_authority_starts_with_slash",
        },
        ParsedURLPathSegmentsTestCase{
            .url = "scheme:path///with//strange/empty///segments////",
            .segments = {"path", "with", "strange", "empty", "segments"},
            .path = "path/with/strange/empty/segments",
            .skipEmpty = true,
            .description = "skip_all_empty_segments_no_authority_doesnt_start_with_slash",
        }),
    [](const auto & info) { return info.param.description; });

TEST(nix, isValidSchemeName)

{
    ASSERT_TRUE(isValidSchemeName("http"));
    ASSERT_TRUE(isValidSchemeName("https"));
    ASSERT_TRUE(isValidSchemeName("file"));
    ASSERT_TRUE(isValidSchemeName("file+https"));
    ASSERT_TRUE(isValidSchemeName("fi.le"));
    ASSERT_TRUE(isValidSchemeName("file-ssh"));
    ASSERT_TRUE(isValidSchemeName("file+"));
    ASSERT_TRUE(isValidSchemeName("file."));
    ASSERT_TRUE(isValidSchemeName("file1"));
    ASSERT_FALSE(isValidSchemeName("file:"));
    ASSERT_FALSE(isValidSchemeName("file/"));
    ASSERT_FALSE(isValidSchemeName("+file"));
    ASSERT_FALSE(isValidSchemeName(".file"));
    ASSERT_FALSE(isValidSchemeName("-file"));
    ASSERT_FALSE(isValidSchemeName("1file"));
    // regex ok?
    ASSERT_FALSE(isValidSchemeName("\nhttp"));
    ASSERT_FALSE(isValidSchemeName("\nhttp\n"));
    ASSERT_FALSE(isValidSchemeName("http\n"));
    ASSERT_FALSE(isValidSchemeName("http "));
}

TEST(VerbatimURL, lastPathSegment)
{
    auto last = [](std::string s) { return VerbatimURL(std::move(s)).lastPathSegment(); };
    EXPECT_EQ(last("https://example.org/foo/bar.tar.gz"), "bar.tar.gz");
    EXPECT_EQ(last("https://example.org/foo/bar/"), "bar");
    EXPECT_EQ(last("https://example.org"), std::nullopt);
    // Unparsable URLs fall back to baseNameOf().
    EXPECT_EQ(last("link-656"), "link-656");
    EXPECT_EQ(last("some/relative/path-with-a-long-name-that-is-not-sso"), "path-with-a-long-name-that-is-not-sso");
}

/* ----------------------------------------------------------------------------
 * pathToUrlPath / urlPathToPath
 * --------------------------------------------------------------------------*/

struct UrlPathTestCase
{
    std::string_view urlString;
    ParsedURL urlParsed;
    std::filesystem::path path;
    std::string description;
};

class UrlPathTest : public ::testing::TestWithParam<UrlPathTestCase>
{};

TEST_P(UrlPathTest, pathToUrlPath)
{
    const auto & testCase = GetParam();
    auto urlPath = pathToUrlPath(testCase.path);
    EXPECT_EQ(urlPath, testCase.urlParsed.path);
}

TEST_P(UrlPathTest, urlPathToPath)
{
    const auto & testCase = GetParam();
    auto path = urlPathToPath(testCase.urlParsed.path);
    EXPECT_EQ(path, testCase.path);
}

TEST_P(UrlPathTest, urlToString)
{
    const auto & testCase = GetParam();
    EXPECT_EQ(testCase.urlParsed.to_string(), testCase.urlString);
}

TEST_P(UrlPathTest, stringToUrl)
{
    const auto & testCase = GetParam();
    auto parsed = parseURL(std::string{testCase.urlString});
    EXPECT_EQ(parsed, testCase.urlParsed);
}

#ifndef _WIN32

INSTANTIATE_TEST_SUITE_P(
    Unix,
    UrlPathTest,
    ::testing::Values(
        UrlPathTestCase{
            .urlString = "file:///foo/bar/baz",
            .urlParsed =
                ParsedURL{
                    .scheme = "file",
                    .authority = ParsedURL::Authority{},
                    .path = {"", "foo", "bar", "baz"},
                },
            .path = "/foo/bar/baz",
            .description = "absolute_path",
        },
        UrlPathTestCase{
            .urlString = "file:///",
            .urlParsed =
                ParsedURL{
                    .scheme = "file",
                    .authority = ParsedURL::Authority{},
                    .path = {"", ""},
                },
            .path = "/",
            .description = "root_path",
        }),
    [](const auto & info) { return info.param.description; });

#else // _WIN32

INSTANTIATE_TEST_SUITE_P(
    Windows,
    UrlPathTest,
    ::testing::Values(
        UrlPathTestCase{
            .urlString = "file:///C:/foo/bar/baz",
            .urlParsed =
                ParsedURL{
                    .scheme = "file",
                    .authority = ParsedURL::Authority{},
                    .path = {"", "C:", "foo", "bar", "baz"},
                },
            .path = L"C:\\foo\\bar\\baz",
            .description = "absolute_path",
        },
        UrlPathTestCase{
            .urlString = "file:///C:/",
            .urlParsed =
                ParsedURL{
                    .scheme = "file",
                    .authority = ParsedURL::Authority{},
                    .path = {"", "C:", ""},
                },
            .path = L"C:\\",
            .description = "drive_root",
        }),
    [](const auto & info) { return info.param.description; });

#endif // _WIN32

/* ----------------------------------------------------------------------------
 * pathToUrlPath / urlPathToPath for relative URLs
 * --------------------------------------------------------------------------*/

struct RelativeUrlPathTestCase
{
    std::string_view urlString;
    ParsedRelativeUrl urlParsed;
    std::filesystem::path path;
    std::string description;
};

class RelativeUrlPathTest : public ::testing::TestWithParam<RelativeUrlPathTestCase>
{};

TEST_P(RelativeUrlPathTest, pathToUrlPath)
{
    const auto & testCase = GetParam();
    auto urlPath = pathToUrlPath(testCase.path);
    EXPECT_EQ(urlPath, testCase.urlParsed.path);
}

TEST_P(RelativeUrlPathTest, urlPathToPath)
{
    const auto & testCase = GetParam();
    auto path = urlPathToPath(testCase.urlParsed.path);
    EXPECT_EQ(path, testCase.path);
}

TEST_P(RelativeUrlPathTest, urlToString)
{
    const auto & testCase = GetParam();
    EXPECT_EQ(testCase.urlParsed.to_string(), testCase.urlString);
}

TEST_P(RelativeUrlPathTest, stringToUrl)
{
    const auto & testCase = GetParam();
    auto parsed = ParsedRelativeUrl::parse(testCase.urlString);
    EXPECT_EQ(parsed, testCase.urlParsed);
}

INSTANTIATE_TEST_SUITE_P(
    RelativeUrlPathTestSuite,
    RelativeUrlPathTest,
    ::testing::Values(
        RelativeUrlPathTestCase{
            .urlString = "nar/abc123.nar.xz",
            .urlParsed =
                ParsedRelativeUrl{
                    .path = {"nar", "abc123.nar.xz"},
                },
#ifdef _WIN32
            .path = L"nar\\abc123.nar.xz",
#else
            .path = "nar/abc123.nar.xz",
#endif
            .description = "simple_relative",
        },
        RelativeUrlPathTestCase{
            .urlString = "foo",
            .urlParsed =
                ParsedRelativeUrl{
                    .path = {"foo"},
                },
            .path = "foo",
            .description = "single_segment",
        },
        RelativeUrlPathTestCase{
            .urlString = "a/b/c",
            .urlParsed =
                ParsedRelativeUrl{
                    .path = {"a", "b", "c"},
                },
#ifdef _WIN32
            .path = L"a\\b\\c",
#else
            .path = "a/b/c",
#endif
            .description = "multiple_segments",
        },
        RelativeUrlPathTestCase{
            .urlString = "/foo/bar",
            .urlParsed =
                ParsedRelativeUrl{
                    .path = {"", "foo", "bar"},
                },
#ifdef _WIN32
            /* Note this is not an absolute path on Windows, but the
               leading slash still matters (current drive vs current
               directory). */
            .path = L"\\foo\\bar",
#else
            .path = "/foo/bar",
#endif
            .description = "absolute_path_relative_url",
        }),
    [](const auto & info) { return info.param.description; });

} // namespace nix
