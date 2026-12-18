#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include "nix/expr/search-path.hh"
#include "nix/expr/eval-settings.hh"

namespace nix {

static bool isFlakeScheme(std::string_view scheme)
{
    return scheme == "flake";
}

TEST(LookupPathElem, parse_justPath)
{
    ASSERT_EQ(
        LookupPath::Elem::parse("foo", isFlakeScheme),
        (LookupPath::Elem{
            .prefix = LookupPath::Prefix{.s = ""},
            .path = LookupPath::Path{.raw = LookupPath::Path::PlainPath{.path = "foo"}},
        }));
}

TEST(LookupPathElem, parse_emptyPrefix)
{
    ASSERT_EQ(
        LookupPath::Elem::parse("=foo", isFlakeScheme),
        (LookupPath::Elem{
            .prefix = LookupPath::Prefix{.s = ""},
            .path = LookupPath::Path{.raw = LookupPath::Path::PlainPath{.path = "foo"}},
        }));
}

TEST(LookupPathElem, parse_oneEq)
{
    ASSERT_EQ(
        LookupPath::Elem::parse("foo=bar", isFlakeScheme),
        (LookupPath::Elem{
            .prefix = LookupPath::Prefix{.s = "foo"},
            .path = LookupPath::Path{.raw = LookupPath::Path::PlainPath{.path = "bar"}},
        }));
}

TEST(LookupPathElem, parse_twoEqs)
{
    ASSERT_EQ(
        LookupPath::Elem::parse("foo=bar=baz", isFlakeScheme),
        (LookupPath::Elem{
            .prefix = LookupPath::Prefix{.s = "foo"},
            .path = LookupPath::Path{.raw = LookupPath::Path::PlainPath{.path = "bar=baz"}},
        }));
}

TEST(LookupPathElem, suffixIfPotentialMatch_justPath)
{
    LookupPath::Prefix prefix{.s = ""};
    ASSERT_EQ(prefix.suffixIfPotentialMatch("any/thing"), std::optional{"any/thing"});
}

TEST(LookupPathElem, suffixIfPotentialMatch_misleadingPrefix1)
{
    LookupPath::Prefix prefix{.s = "foo"};
    ASSERT_EQ(prefix.suffixIfPotentialMatch("fooX"), std::nullopt);
}

TEST(LookupPathElem, suffixIfPotentialMatch_misleadingPrefix2)
{
    LookupPath::Prefix prefix{.s = "foo"};
    ASSERT_EQ(prefix.suffixIfPotentialMatch("fooX/bar"), std::nullopt);
}

TEST(LookupPathElem, suffixIfPotentialMatch_partialPrefix)
{
    LookupPath::Prefix prefix{.s = "fooX"};
    ASSERT_EQ(prefix.suffixIfPotentialMatch("foo"), std::nullopt);
}

TEST(LookupPathElem, suffixIfPotentialMatch_exactPrefix)
{
    LookupPath::Prefix prefix{.s = "foo"};
    ASSERT_EQ(prefix.suffixIfPotentialMatch("foo"), std::optional{""});
}

TEST(LookupPathElem, suffixIfPotentialMatch_multiKey)
{
    LookupPath::Prefix prefix{.s = "foo/bar"};
    ASSERT_EQ(prefix.suffixIfPotentialMatch("foo/bar/baz"), std::optional{"baz"});
}

TEST(LookupPathElem, suffixIfPotentialMatch_trailingSlash)
{
    LookupPath::Prefix prefix{.s = "foo"};
    ASSERT_EQ(prefix.suffixIfPotentialMatch("foo/"), std::optional{""});
}

TEST(LookupPathElem, suffixIfPotentialMatch_trailingDoubleSlash)
{
    LookupPath::Prefix prefix{.s = "foo"};
    ASSERT_EQ(prefix.suffixIfPotentialMatch("foo//"), std::optional{"/"});
}

TEST(LookupPathElem, suffixIfPotentialMatch_trailingPath)
{
    LookupPath::Prefix prefix{.s = "foo"};
    ASSERT_EQ(prefix.suffixIfPotentialMatch("foo/bar/baz"), std::optional{"bar/baz"});
}

TEST(ParseNixPath, hookSchemeKeepsColons)
{
    ASSERT_EQ(
        EvalSettings::parseNixPath("nixpkgs=flake:nixpkgs:foo=/bar", {"flake"}),
        (Strings{"nixpkgs=flake:nixpkgs", "foo=/bar"}));
}

TEST(ParseNixPath, unknownSchemeSplits)
{
    ASSERT_EQ(
        EvalSettings::parseNixPath("nixpkgs=flake:nixpkgs:foo=/bar", {}),
        (Strings{"nixpkgs=flake", "nixpkgs", "foo=/bar"}));
}

TEST(ParseNixPath, pseudoUrlKeepsColons)
{
    ASSERT_EQ(
        EvalSettings::parseNixPath("nixpkgs=https://example.org/foo.tar.gz:foo=/bar", {}),
        (Strings{"nixpkgs=https://example.org/foo.tar.gz", "foo=/bar"}));
}

static std::optional<SourcePath> noHook(EvalState &, std::string_view)
{
    return std::nullopt;
}

TEST(ParseNixPath, actualHooks)
{
    bool readOnlyMode = true;
    EvalSettings settings{readOnlyMode, {{"flake", noHook}}};
    ASSERT_EQ(settings.parseNixPath("nixpkgs=flake:nixpkgs:foo=/bar"), (Strings{"nixpkgs=flake:nixpkgs", "foo=/bar"}));
}

TEST(EvalSettings, hookSchemeWithSlashOrColon)
{
    bool readOnlyMode = true;
    ASSERT_THROW((EvalSettings{readOnlyMode, {{"fla/ke", noHook}}}), Error);
    ASSERT_THROW((EvalSettings{readOnlyMode, {{"fla:ke", noHook}}}), Error);
}

TEST(LookupPathElem, parse_prefixWithColonAndSlash)
{
    ASSERT_EQ(
        LookupPath::Elem::parse("/foo/bar/baz:quex=https://example.org/foo.tar.gz", isFlakeScheme),
        (LookupPath::Elem{
            .prefix = LookupPath::Prefix{.s = "/foo/bar/baz:quex"},
            .path =
                LookupPath::Path{
                    .raw = LookupPath::Path::PseudoUrl{.scheme = "https", .rest = "//example.org/foo.tar.gz"}},
        }));
}

static void assertPlainPath(std::string_view s)
{
    auto path = LookupPath::Path::parse(s, isFlakeScheme);
    auto * plainPath = std::get_if<LookupPath::Path::PlainPath>(&path.raw);
    ASSERT_TRUE(plainPath);
    ASSERT_EQ(plainPath->path, std::filesystem::path{s});
}

static void assertPseudoUrl(std::string_view s, std::string_view url)
{
    auto path = LookupPath::Path::parse(s, isFlakeScheme);
    auto * pseudoUrl = std::get_if<LookupPath::Path::PseudoUrl>(&path.raw);
    ASSERT_TRUE(pseudoUrl);
    ASSERT_EQ(pseudoUrl->url().to_string(), url);
}

static void assertHooked(std::string_view s, std::string_view scheme, std::string_view rest)
{
    auto path = LookupPath::Path::parse(s, isFlakeScheme);
    auto * hooked = std::get_if<LookupPath::Path::Hooked>(&path.raw);
    ASSERT_TRUE(hooked);
    ASSERT_EQ(hooked->scheme, scheme);
    ASSERT_EQ(hooked->rest, rest);
}

TEST(LookupPathPath, parse_hooked)
{
    assertHooked("flake:nixpkgs", "flake", "nixpkgs");
    assertHooked("flake:asdfoo/bar", "flake", "asdfoo/bar");
}

TEST(LookupPathPath, parse_plainPath)
{
    assertPlainPath("foo:bar");
    assertPlainPath("fla/ke:nixpkgs");
    assertPlainPath("/foo:bar");
    assertPlainPath("./a:b");
    assertPlainPath("foo");
}

TEST(LookupPathPath, parse_pseudoUrl)
{
    assertPseudoUrl("channel:nixos-unstable", "https://channels.nixos.org/nixos-unstable/nixexprs.tar.xz");
    assertPseudoUrl("channel:foo/bar", "https://channels.nixos.org/foo/bar/nixexprs.tar.xz");
    assertPseudoUrl("https://example.org/foo.tar.gz", "https://example.org/foo.tar.gz");
    assertPseudoUrl("file:///foo.tar.gz", "file:///foo.tar.gz");
}

TEST(LookupPathPath, parse_notPseudoUrl)
{
    assertPlainPath("https:example.org");
    assertPlainPath("foo://example.org");
}

TEST(LookupPathSetting, parsesWithItsHooks)
{
    bool readOnlyMode = true;
    EvalSettings settings{readOnlyMode, {{"flake", noHook}}};

    settings.nixPath.set("nixpkgs=flake:nixpkgs /foo:bar");
    settings.nixPath.set("channel:nixos-unstable", true);

    auto & elements = settings.nixPath.get().elements;
    ASSERT_EQ(elements.size(), 3);
    auto i = elements.begin();
    ASSERT_TRUE(std::holds_alternative<LookupPath::Path::Hooked>((i++)->path.raw));
    ASSERT_TRUE(std::holds_alternative<LookupPath::Path::PlainPath>((i++)->path.raw));
    ASSERT_TRUE(std::holds_alternative<LookupPath::Path::PseudoUrl>((i++)->path.raw));

    ASSERT_EQ(settings.nixPath.to_string(), "nixpkgs=flake:nixpkgs /foo:bar channel:nixos-unstable");
}

} // namespace nix
