#include "nix/fetchers/fetch-settings.hh"
#include "nix/fetchers/attrs.hh"
#include "nix/fetchers/fetchers.hh"
#include "nix/fetchers/fetch-settings.hh"
#include "nix/store/tests/libstore.hh"
#include "nix/util/tests/gmock-matchers.hh"
#include "nix/util/url.hh"

#include <gtest/gtest.h>
#include <gmock/gmock.h>

#include <string>

namespace nix {

using fetchers::Attr;

struct InputFromAttrsTestCase
{
    fetchers::Attrs attrs;
    std::string expectedUrl;
    std::string description;
    fetchers::Attrs expectedAttrs = attrs;
    bool needsFlakes = false;
};

class InputFromAttrsTest : public ::testing::WithParamInterface<InputFromAttrsTestCase>, public ::testing::Test
{};

TEST_P(InputFromAttrsTest, attrsAreCorrectAndRoundTrips)
{
    std::optional<EnableExperimentalFeature> enableFlakesMaybe;
    auto & testCase = GetParam();
    if (testCase.needsFlakes)
        enableFlakesMaybe.emplace("flakes");

    auto input = fetchers::Input::fromAttrs(fetchers::Attrs(testCase.attrs));

    EXPECT_EQ(input.toAttrs(), testCase.expectedAttrs);
    EXPECT_EQ(input.toURLString(), testCase.expectedUrl);

    auto input2 = fetchers::Input::fromAttrs(input.toAttrs());
    EXPECT_EQ(input, input2);
    EXPECT_EQ(input.toAttrs(), input2.toAttrs());

    auto url = input.toURL();
    auto inputFromUrl = fetchers::Input::fromURL(url);

#if 0
    // Roundtripping doesn't hold (and never can) because there are multiple
    // equivalent representations. At least the idempotency holds (next assertions).
    EXPECT_EQ(inputFromUrl.toAttrs(), input.toAttrs());
#endif
    EXPECT_EQ(inputFromUrl.toURL(), url);
    EXPECT_EQ(fetchers::Input::fromAttrs(inputFromUrl.toAttrs()).toAttrs(), inputFromUrl.toAttrs());

    enableFlakesMaybe.reset();
}

INSTANTIATE_TEST_SUITE_P(
    InputFromAttrs,
    InputFromAttrsTest,
    ::testing::Values(
        // Test for issue #14429.
        InputFromAttrsTestCase{
            .attrs =
                {
                    {"url", Attr("git+ssh://git@github.com/NixOS/nixpkgs")},
                    {"type", Attr("git")},
                },
            .expectedUrl = "git+ssh://git@github.com/NixOS/nixpkgs",
            .description = "strips_git_plus_prefix",
            .expectedAttrs =
                {
                    {"url", Attr("ssh://git@github.com/NixOS/nixpkgs")},
                    {"type", Attr("git")},
                },
        },
        InputFromAttrsTestCase{
            .attrs =
                {
                    {"url", Attr("git://user@github.com/NixOS/nixpkgs")},
                    {"type", Attr("git")},
                    {"rev", Attr("0000000000000000000000000000000000000000")},
                },
            .expectedUrl = "git://user@github.com/NixOS/nixpkgs?rev=0000000000000000000000000000000000000000",
            .description = "plain_git_scheme",
            .expectedAttrs =
                {
                    {"url", Attr("git://user@github.com/NixOS/nixpkgs")},
                    {"type", Attr("git")},
                    {"rev", Attr("0000000000000000000000000000000000000000")},
                },
        },
        InputFromAttrsTestCase{
            .attrs =
                {
                    {"url", Attr("git+https://user@github.com/NixOS/nix.git")},
                    {"type", Attr("git")},
                    {"rev", Attr("0000000000000000000000000000000000000000")},
                },
            .expectedUrl = "git+https://user@github.com/NixOS/nix.git?rev=0000000000000000000000000000000000000000",
            .description = "git_https_with_user",
            .expectedAttrs =
                {
                    {"url", Attr("https://user@github.com/NixOS/nix.git")},
                    {"type", Attr("git")},
                    {"rev", Attr("0000000000000000000000000000000000000000")},
                },
        },
        InputFromAttrsTestCase{
            .attrs =
                {
                    {"url", Attr("git+something://user@github.com/NixOS/nix.git")},
                    {"type", Attr("git")},
                    // sha256, some upper case letter mixed in
                    {"rev", Attr("E7343b7d008763547860aa32f87a580c95819123dd07c9cb3fe9a47f0d23c15f")},
                },
            .expectedUrl =
                "git+something://user@github.com/NixOS/nix.git?rev=e7343b7d008763547860aa32f87a580c95819123dd07c9cb3fe9a47f0d23c15f",
            .description = "git_helper_scheme_sha256",
            .expectedAttrs =
                {
                    // Remote helpers can be specified this way (a.k.a custom schemes).
                    {"url", Attr("something://user@github.com/NixOS/nix.git")},
                    {"type", Attr("git")},
                    {"rev", Attr("E7343b7d008763547860aa32f87a580c95819123dd07c9cb3fe9a47f0d23c15f")},
                },
        },
        InputFromAttrsTestCase{
            .attrs =
                {
                    {"url", Attr("git+http://somewhere/some/repo/path%2Fwith%2Fspaces")},
                    {"type", Attr("git")},
                    {"rev", Attr("4242424242424242424242424242424242424242")},
                },
            .expectedUrl =
                "git+http://somewhere/some/repo/path%2Fwith%2Fspaces?rev=4242424242424242424242424242424242424242",
            .description = "git_http_pct_encoded_path",
            .expectedAttrs =
                {
                    {"url", Attr("http://somewhere/some/repo/path%2Fwith%2Fspaces")},
                    {"type", Attr("git")},
                    {"rev", Attr("4242424242424242424242424242424242424242")},
                },
        },
        InputFromAttrsTestCase{
            .attrs =
                {
                    {"url", Attr("http://somewhere?something=abcd#a")},
                    {"type", Attr("git")},
                    {"rev", Attr("4242424242424242424242424242424242424242")},
                },
            // Query parameters are merged and fragments are accepted too?
            .expectedUrl = "git+http://somewhere?rev=4242424242424242424242424242424242424242&something=abcd#a",
            .description = "git_http_sketchy_query_parameters_and_fragment",
            .expectedAttrs =
                {
                    {"url", Attr("http://somewhere?something=abcd#a")},
                    {"type", Attr("git")},
                    {"rev", Attr("4242424242424242424242424242424242424242")},
                },
        },
        InputFromAttrsTestCase{
            .attrs =
                {
                    {"url", Attr("proprietaryhelper:///something///else///?hello=goodbye&test=%2F%3f")},
                    {"type", Attr("git")},
                    {"rev", Attr("4242424242424242424242424242424242424242")},
                },
            /// XXX: Is it ok that the query parameter loses pct-encoding there? Seems very sketchy.
            .expectedUrl =
                "git+proprietaryhelper:///something///else///?hello=goodbye&rev=4242424242424242424242424242424242424242&test=/?",
            .description = "git_non_prefixed_scheme_pct_encoded_query",
            .expectedAttrs =
                {
                    {"url", Attr("proprietaryhelper:///something///else///?hello=goodbye&test=/?")},
                    {"type", Attr("git")},
                    {"rev", Attr("4242424242424242424242424242424242424242")},
                },
        },
        InputFromAttrsTestCase{
            .attrs =
                {
                    {"type", Attr("indirect")},
                    {"id", Attr("some_Id_-1234567890")},
                    // And again, but now in base64.
                    {"ref", Attr("sOmE/BRANCH%2f/definitely/Not1/HEAD")},
                    {"rev", Attr("fb6ee81f9f3cf4f391cb2e955020294004e5c338d660eb43c4e43363a7a922de")},
                },
            .expectedUrl =
                "flake:some_Id_-1234567890/sOmE%2FBRANCH%252f%2Fdefinitely%2FNot1%2FHEAD/fb6ee81f9f3cf4f391cb2e955020294004e5c338d660eb43c4e43363a7a922de",
            .description = "indirect_sha256_rev",
            .expectedAttrs =
                {
                    {"type", Attr("indirect")},
                    {"id", Attr("some_Id_-1234567890")},
                    {"ref", Attr("sOmE/BRANCH%2f/definitely/Not1/HEAD")},
                    {"rev", Attr("fb6ee81f9f3cf4f391cb2e955020294004e5c338d660eb43c4e43363a7a922de")},
                },
            .needsFlakes = true,
        }),
    [](const ::testing::TestParamInfo<InputFromAttrsTestCase> & info) { return info.param.description; });

namespace fetchers {

class GitHubInputTest : public ::testing::Test
{};

TEST_F(GitHubInputTest, throwOnInvalidURLParam)
{
    EXPECT_THAT(
        []() { Input::fromURL("github:a/b?tag=foo"); },
        ::testing::ThrowsMessage<BadURL>(testing::HasSubstrIgnoreANSIMatcher("tag")));
}

/* A git input whose `rev` is all zeros is not locked, whether the `rev` has
   40 hex characters (SHA-1) or 64 (SHA-256). */
TEST(GitInputTest, zeroRevIsNotLocked)
{
    Settings settings;
    auto isLocked = [&](const std::string & rev) {
        return Input::fromAttrs({
                                    {"type", Attr("git")},
                                    {"url", Attr("https://example.org/repo.git")},
                                    {"rev", Attr(rev)},
                                })
            .isLocked(settings);
    };

    EXPECT_FALSE(isLocked(std::string(40, '0')));
    EXPECT_FALSE(isLocked(std::string(64, '0')));
    EXPECT_TRUE(isLocked(std::string(39, '0') + "1"));
    EXPECT_TRUE(isLocked(std::string(63, '0') + "1"));
}

} // namespace fetchers

} // namespace nix
