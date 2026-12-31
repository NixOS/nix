#include <regex>

#include <nlohmann/json.hpp>
#include <gtest/gtest.h>
#include <rapidcheck/gtest.h>

#include "nix/store/path-regex.hh"
#include "nix/store/store-api.hh"
#include "nix/util/tests/gmock-matchers.hh"

#include "nix/util/tests/json-characterization.hh"
#include "nix/store/tests/libstore.hh"
#include "nix/store/tests/path.hh"

namespace nix {

#define STORE_DIR "/nix/store/"
#define HASH_PART "g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q"

class StorePathTest : public virtual CharacterizationTest, public LibStoreTest
{
    std::filesystem::path unitTestData = getUnitTestData() / "store-path";

public:

    std::filesystem::path goldenMaster(std::string_view testStem) const override
    {
        return unitTestData / testStem;
    }
};

static std::regex nameRegex{std::string{nameRegexStr}};

#define TEST_DONT_PARSE(NAME, STR)                                                    \
    TEST_F(StorePathTest, bad_##NAME)                                                 \
    {                                                                                 \
        std::string_view baseName = HASH_PART "-" STR;                                \
        std::string_view str = STORE_DIR HASH_PART "-" STR;                           \
        /* ASSERT_THROW generates a duplicate goto label */                           \
        /* A lambda isolates those labels. */                                         \
        [&]() { ASSERT_THROW(store->parseStorePath(str), BadStorePath); }();          \
        [&]() { ASSERT_THROW(store->parseStorePathCanonical(str), BadStorePath); }(); \
        EXPECT_EQ(store->maybeParseStorePath(str), std::nullopt);                     \
        EXPECT_EQ(StorePath::maybeParse(baseName), std::nullopt);                     \
        [&]() { ASSERT_THROW(StorePath{baseName}, BadStorePath); }();                 \
        std::string name{STR};                                                        \
        [&]() { ASSERT_THROW(nix::checkName(name), BadStorePathName); }();            \
        EXPECT_FALSE(std::regex_match(name, nameRegex));                              \
    }

TEST_DONT_PARSE(empty, "")
TEST_DONT_PARSE(garbage, "&*()")
TEST_DONT_PARSE(double_star, "**")
TEST_DONT_PARSE(star_first, "*,foo")
TEST_DONT_PARSE(star_second, "foo,*")
TEST_DONT_PARSE(bang, "foo!o")
TEST_DONT_PARSE(dot, ".")
TEST_DONT_PARSE(dot_dot, "..")
TEST_DONT_PARSE(dot_dot_dash, "..-1")
TEST_DONT_PARSE(dot_dash, ".-1")
TEST_DONT_PARSE(dot_dot_dash_a, "..-a")
TEST_DONT_PARSE(dot_dash_a, ".-a")
TEST_DONT_PARSE(slash, "a/b")

#undef TEST_DONT_PARSE

#define TEST_DO_PARSE(NAME, STR)                            \
    TEST_F(StorePathTest, good_##NAME)                      \
    {                                                       \
        std::string_view baseName = HASH_PART "-" STR;      \
        std::string_view str = STORE_DIR HASH_PART "-" STR; \
        auto p = store->parseStorePath(str);                \
        std::string name{p.name()};                         \
        EXPECT_EQ(p.name(), STR);                           \
        EXPECT_EQ(p.filename().str(), p.to_string());       \
        EXPECT_EQ(store->parseStorePathCanonical(str), p);  \
        EXPECT_EQ(store->maybeParseStorePath(str), p);      \
        EXPECT_EQ(StorePath::maybeParse(baseName), p);      \
        EXPECT_EQ(StorePath{baseName}, p);                  \
        EXPECT_TRUE(std::regex_match(name, nameRegex));     \
    }

// 0-9 a-z A-Z + - . _ ? =

TEST_DO_PARSE(numbers, "02345")
TEST_DO_PARSE(lower_case, "foo")
TEST_DO_PARSE(upper_case, "FOO")
TEST_DO_PARSE(plus, "foo+bar")
TEST_DO_PARSE(dash, "foo-dev")
TEST_DO_PARSE(underscore, "foo_bar")
TEST_DO_PARSE(period, "foo.txt")
TEST_DO_PARSE(question_mark, "foo?why")
TEST_DO_PARSE(equals_sign, "foo=foo")
TEST_DO_PARSE(dotfile, ".gitignore")
TEST_DO_PARSE(triple_dot_a, "...a")
TEST_DO_PARSE(triple_dot_1, "...1")
TEST_DO_PARSE(triple_dot_dash, "...-")
TEST_DO_PARSE(triple_dot, "...")

#undef TEST_DO_PARSE

/* Non-canonical spellings of an otherwise-valid store path:
   `parseStorePath` normalises them away, `parseStorePathCanonical`
   rejects them. */
#define TEST_ONLY_PARSE_NON_CANONICAL(NAME, STR)                                      \
    TEST_F(StorePathTest, only_non_canonical_##NAME)                                  \
    {                                                                                 \
        std::string_view str = STR;                                                   \
        EXPECT_EQ(store->parseStorePath(str), StorePath{HASH_PART "-foo"});           \
        EXPECT_EQ(store->maybeParseStorePath(str), StorePath{HASH_PART "-foo"});      \
        [&]() { ASSERT_THROW(store->parseStorePathCanonical(str), BadStorePath); }(); \
    }

TEST_ONLY_PARSE_NON_CANONICAL(trailing_slash, STORE_DIR HASH_PART "-foo/")
TEST_ONLY_PARSE_NON_CANONICAL(double_slash, "/nix/store//" HASH_PART "-foo")
TEST_ONLY_PARSE_NON_CANONICAL(dot, STORE_DIR "./" HASH_PART "-foo")
TEST_ONLY_PARSE_NON_CANONICAL(dot_dot, STORE_DIR "bar/../" HASH_PART "-foo")

#undef TEST_ONLY_PARSE_NON_CANONICAL

/* None of the parse functions accept these. */
#define TEST_PARSE_NEITHER(NAME, STR)                                                 \
    TEST_F(StorePathTest, neither_##NAME)                                             \
    {                                                                                 \
        std::string_view str = STR;                                                   \
        [&]() { ASSERT_THROW(store->parseStorePath(str), Error); }();                 \
        [&]() { ASSERT_THROW(store->parseStorePathCanonical(str), BadStorePath); }(); \
        EXPECT_EQ(store->maybeParseStorePath(str), std::nullopt);                     \
    }

TEST_PARSE_NEITHER(empty, "")
TEST_PARSE_NEITHER(relative, HASH_PART "-foo")
TEST_PARSE_NEITHER(outside_store, "/foo/" HASH_PART "-foo")
TEST_PARSE_NEITHER(store_dir_itself, "/nix/store")
TEST_PARSE_NEITHER(store_dir_slash, STORE_DIR)
TEST_PARSE_NEITHER(subdirectory, STORE_DIR HASH_PART "-foo/bin/sh")
TEST_PARSE_NEITHER(prefix_only, "/nix/store" HASH_PART "-foo")
TEST_PARSE_NEITHER(too_short, STORE_DIR "short")
TEST_PARSE_NEITHER(bad_hash_char, STORE_DIR "e1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-foo")

#undef TEST_PARSE_NEITHER

RC_GTEST_FIXTURE_PROP(StorePathTest, prop_canonical_round_trip, (const StorePath & p))
{
    RC_ASSERT(p == store->parseStorePathCanonical(store->printStorePath(p)));
}

RC_GTEST_FIXTURE_PROP(StorePathTest, prop_regex_accept, (const StorePath & p))
{
    RC_ASSERT(std::regex_match(std::string{p.name()}, nameRegex));
}

RC_GTEST_FIXTURE_PROP(StorePathTest, prop_round_rip, (const StorePath & p))
{
    RC_ASSERT(p == store->parseStorePath(store->printStorePath(p)));
}

RC_GTEST_FIXTURE_PROP(StorePathTest, prop_check_regex_eq_parse, ())
{
    /* See below for why path separators are not generated. */
    auto notSeparator = [](char c) {
        return c != '/'
#ifdef _WIN32
               && c != '\\'
#endif
            ;
    };

    static auto nameFuzzer = rc::gen::container<std::string>(rc::gen::oneOf(
        // alphanum, repeated to weigh heavier
        rc::gen::oneOf(rc::gen::inRange('0', '9'), rc::gen::inRange('a', 'z'), rc::gen::inRange('A', 'Z')),
        // valid symbols
        rc::gen::oneOf(
            rc::gen::just('+'),
            rc::gen::just('-'),
            rc::gen::just('.'),
            rc::gen::just('_'),
            rc::gen::just('?'),
            rc::gen::just('=')),
        // symbols for scary .- and ..- cases, repeated for weight
        rc::gen::just('.'),
        rc::gen::just('.'),
        rc::gen::just('.'),
        rc::gen::just('.'),
        rc::gen::just('-'),
        rc::gen::just('-'),
        // ascii symbol ranges, excluding '/' (and '\\' on Windows)
        rc::gen::oneOf(
            rc::gen::inRange(' ', '.'),
            rc::gen::inRange(':', '@'),
            rc::gen::suchThat(rc::gen::inRange('[', '`'), notSeparator),
            rc::gen::inRange('{', '~')),
        // typical whitespace
        rc::gen::oneOf(rc::gen::just(' '), rc::gen::just('\t'), rc::gen::just('\n'), rc::gen::just('\r')),
        // some chance of control codes, non-ascii or other garbage we missed, excluding separators (see below)
        rc::gen::suchThat(rc::gen::inRange('\0', '\xff'), notSeparator)));

    /* Note: names containing '/' are not generated, since `parseStorePath()` canonicalises the path, so such a
       name may be parsed as a different name (e.g. a trailing slash is removed, and `/.` and `/..` components
       are resolved) and can't be compared against the regex. `bad_slash` above covers them. The same goes for
       '\\' on Windows, where it is a path separator too. */
    auto name = *nameFuzzer;

    std::string baseName = "575s52sh487i0ylmbs9pvi606ljdszr0-" + name;
    std::string path = store->storeDir + "/" + baseName;
    bool parsed = false;
    try {
        auto sp = store->parseStorePath(path);
        parsed = true;
        RC_ASSERT(store->maybeParseStorePath(path) == sp);
        RC_ASSERT(StorePath::maybeParse(baseName) == sp);
    } catch (const BadStorePath &) {
        RC_ASSERT(!store->maybeParseStorePath(path).has_value());
        RC_ASSERT(!StorePath::maybeParse(baseName).has_value());
    }
    RC_ASSERT(parsed == std::regex_match(std::string{name}, nameRegex));
}

TEST_F(StorePathTest, mustBeDashAfterHashPart)
{
    std::string hashPart = "575s52sh487i0ylmbs9pvi606ljdszr0";
    for (char c : {'_', '\0'}) {
        EXPECT_THROW(StorePath(hashPart + c + "name"), BadStorePath);
        EXPECT_EQ(StorePath::maybeParse(hashPart + c + "name"), std::nullopt);
    }
    EXPECT_NO_THROW(StorePath(hashPart + "-" + "name"));
    EXPECT_TRUE(StorePath::maybeParse(hashPart + "-" + "name").has_value());
}

TEST_F(StorePathTest, maximumLength)
{
    EXPECT_NO_THROW({
        auto path = StorePath(StorePath::dummy.hashPart() + "-" + std::string(211, 'x'));
        ASSERT_EQ(path.to_string().size(), StorePath::MaxBasenameLen);
        EXPECT_EQ(StorePath::maybeParse(path.to_string()), path);
    });
    EXPECT_THROW(StorePath(StorePath::dummy.hashPart() + "-" + std::string(212, 'x')), BadStorePath);
    EXPECT_EQ(StorePath::maybeParse(StorePath::dummy.hashPart() + "-" + std::string(212, 'x')), std::nullopt);
}

TEST_F(StorePathTest, errorMessagesAndBoundaries)
{
    using namespace std::string_view_literals;

    auto expectBadStorePath = [](auto && fn, const char * substr) {
        EXPECT_THAT(fn, ::testing::ThrowsMessage<BadStorePath>(testing::HasSubstrIgnoreANSIMatcher(substr)));
    };

    EXPECT_EQ(StorePath::maybeParse(HASH_PART), std::nullopt);
    expectBadStorePath([&] { (void) StorePath{HASH_PART}; }, "too short to be a valid store path basename");

    for (char bad : {'e', 'o', 'u', 't', 'G', '_'}) {
        std::string base = std::string(31, 'g') + bad + "-foo";
        EXPECT_EQ(StorePath::maybeParse(base), std::nullopt);
        expectBadStorePath([&] { (void) StorePath{base}; }, "contains illegal base-32 character");
    }

    expectBadStorePath([&] { (void) StorePath{HASH_PART "_foo"}; }, "hash part is not followed by a '-'");
    expectBadStorePath(
        [&] { (void) StorePath{HASH_PART "-a!b"}; },
        "is not a valid store path: name 'a!b' contains illegal character '!'");
    expectBadStorePath(
        [&] { (void) StorePath{Hash{HashAlgorithm::SHA1}, "..-1"}; },
        "is not a valid store path: name '..-1' is not valid: first dash-separated component must not be '..'");
    expectBadStorePath([&] { store->parseStorePath(""); }, "empty path is not a valid store path");

    auto withNul = STORE_DIR HASH_PART "-foo\0bar"sv;
    EXPECT_EQ(store->maybeParseStorePath(withNul), std::nullopt);
    EXPECT_THROW(store->parseStorePath(withNul), BadStorePath);

    auto expectBadName = [](std::string_view name, const char * substr) {
        EXPECT_THAT(
            [&] { checkName(name); },
            ::testing::ThrowsMessage<BadStorePathName>(testing::HasSubstrIgnoreANSIMatcher(substr)));
    };
    expectBadName("", "name must not be empty");
    expectBadName(".", "name '.' is not valid");
    expectBadName(".-1", "must not be '.'");
    expectBadName("..-1", "must not be '..'");
    expectBadName("a!b$", "illegal character '!'");
}

/* ----------------------------------------------------------------------------
 * JSON
 * --------------------------------------------------------------------------*/

using nlohmann::json;

struct StorePathJsonTest : StorePathTest,
                           JsonCharacterizationTest<StorePath>,
                           ::testing::WithParamInterface<std::pair<std::string_view, StorePath>>
{};

TEST_P(StorePathJsonTest, from_json)
{
    auto & [name, expected] = GetParam();
    readJsonTest(name, expected);
}

TEST_P(StorePathJsonTest, to_json)
{
    auto & [name, value] = GetParam();
    writeJsonTest(name, value);
}

INSTANTIATE_TEST_SUITE_P(
    StorePathJSON,
    StorePathJsonTest,
    ::testing::Values(
        std::pair{
            "simple",
            StorePath{"g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-foo.drv"},
        }));

} // namespace nix
