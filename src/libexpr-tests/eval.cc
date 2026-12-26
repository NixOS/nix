#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <gtest/gtest-spi.h>

#include <stdexcept>

#include "nix/expr/eval.hh"
#include "nix/expr/tests/libexpr.hh"
#include "nix/expr/tests/gc.hh"
#include "nix/util/memory-source-accessor.hh"
#include "nix/util/finally.hh"
#include "nix/util/signals.hh"

namespace nix {

TEST(nix_isAllowedURI, http_example_com)
{
    Strings allowed;
    allowed.push_back("http://example.com");

    ASSERT_TRUE(isAllowedURI("http://example.com", allowed));
    ASSERT_TRUE(isAllowedURI("http://example.com/foo", allowed));
    ASSERT_TRUE(isAllowedURI("http://example.com/foo/", allowed));
    ASSERT_FALSE(isAllowedURI("/", allowed));
    ASSERT_FALSE(isAllowedURI("http://example.co", allowed));
    ASSERT_FALSE(isAllowedURI("http://example.como", allowed));
    ASSERT_FALSE(isAllowedURI("http://example.org", allowed));
    ASSERT_FALSE(isAllowedURI("http://example.org/foo", allowed));
}

TEST(nix_isAllowedURI, http_example_com_foo)
{
    Strings allowed;
    allowed.push_back("http://example.com/foo");

    ASSERT_TRUE(isAllowedURI("http://example.com/foo", allowed));
    ASSERT_TRUE(isAllowedURI("http://example.com/foo/", allowed));
    ASSERT_FALSE(isAllowedURI("/foo", allowed));
    ASSERT_FALSE(isAllowedURI("http://example.com", allowed));
    ASSERT_FALSE(isAllowedURI("http://example.como", allowed));
    ASSERT_FALSE(isAllowedURI("http://example.org/foo", allowed));
    // Broken?
    // ASSERT_TRUE(isAllowedURI("http://example.com/foo?ok=1", allowed));
}

TEST(nix_isAllowedURI, http)
{
    Strings allowed;
    allowed.push_back("http://");

    ASSERT_TRUE(isAllowedURI("http://", allowed));
    ASSERT_TRUE(isAllowedURI("http://example.com", allowed));
    ASSERT_TRUE(isAllowedURI("http://example.com/foo", allowed));
    ASSERT_TRUE(isAllowedURI("http://example.com/foo/", allowed));
    ASSERT_TRUE(isAllowedURI("http://example.com", allowed));
    ASSERT_FALSE(isAllowedURI("/", allowed));
    ASSERT_FALSE(isAllowedURI("https://", allowed));
    ASSERT_FALSE(isAllowedURI("http:foo", allowed));
}

TEST(nix_isAllowedURI, https)
{
    Strings allowed;
    allowed.push_back("https://");

    ASSERT_TRUE(isAllowedURI("https://example.com", allowed));
    ASSERT_TRUE(isAllowedURI("https://example.com/foo", allowed));
    ASSERT_FALSE(isAllowedURI("http://example.com", allowed));
    ASSERT_FALSE(isAllowedURI("http://example.com/https:", allowed));
}

TEST(nix_isAllowedURI, absolute_path)
{
    Strings allowed;
    allowed.push_back("/var/evil"); // bad idea

    ASSERT_TRUE(isAllowedURI("/var/evil", allowed));
    ASSERT_TRUE(isAllowedURI("/var/evil/", allowed));
    ASSERT_TRUE(isAllowedURI("/var/evil/foo", allowed));
    ASSERT_TRUE(isAllowedURI("/var/evil/foo/", allowed));
    ASSERT_FALSE(isAllowedURI("/", allowed));
    ASSERT_FALSE(isAllowedURI("/var/evi", allowed));
    ASSERT_FALSE(isAllowedURI("/var/evilo", allowed));
    ASSERT_FALSE(isAllowedURI("/var/evilo/", allowed));
    ASSERT_FALSE(isAllowedURI("/var/evilo/foo", allowed));
    ASSERT_FALSE(isAllowedURI("http://example.com/var/evil", allowed));
    ASSERT_FALSE(isAllowedURI("http://example.com//var/evil", allowed));
    ASSERT_FALSE(isAllowedURI("http://example.com//var/evil/foo", allowed));
}

TEST(nix_isAllowedURI, file_url)
{
    Strings allowed;
    allowed.push_back("file:///var/evil"); // bad idea

    ASSERT_TRUE(isAllowedURI("file:///var/evil", allowed));
    ASSERT_TRUE(isAllowedURI("file:///var/evil/", allowed));
    ASSERT_TRUE(isAllowedURI("file:///var/evil/foo", allowed));
    ASSERT_TRUE(isAllowedURI("file:///var/evil/foo/", allowed));
    ASSERT_FALSE(isAllowedURI("/", allowed));
    ASSERT_FALSE(isAllowedURI("/var/evi", allowed));
    ASSERT_FALSE(isAllowedURI("/var/evilo", allowed));
    ASSERT_FALSE(isAllowedURI("/var/evilo/", allowed));
    ASSERT_FALSE(isAllowedURI("/var/evilo/foo", allowed));
    ASSERT_FALSE(isAllowedURI("http://example.com/var/evil", allowed));
    ASSERT_FALSE(isAllowedURI("http://example.com//var/evil", allowed));
    ASSERT_FALSE(isAllowedURI("http://example.com//var/evil/foo", allowed));
    ASSERT_FALSE(isAllowedURI("http://var/evil", allowed));
    ASSERT_FALSE(isAllowedURI("http:///var/evil", allowed));
    ASSERT_FALSE(isAllowedURI("http://var/evil/", allowed));
    ASSERT_FALSE(isAllowedURI("file:///var/evi", allowed));
    ASSERT_FALSE(isAllowedURI("file:///var/evilo", allowed));
    ASSERT_FALSE(isAllowedURI("file:///var/evilo/", allowed));
    ASSERT_FALSE(isAllowedURI("file:///var/evilo/foo", allowed));
    ASSERT_FALSE(isAllowedURI("file:///", allowed));
    ASSERT_FALSE(isAllowedURI("file://", allowed));
}

TEST(nix_isAllowedURI, github_all)
{
    Strings allowed;
    allowed.push_back("github:");
    ASSERT_TRUE(isAllowedURI("github:", allowed));
    ASSERT_TRUE(isAllowedURI("github:foo/bar", allowed));
    ASSERT_TRUE(isAllowedURI("github:foo/bar/feat-multi-bar", allowed));
    ASSERT_TRUE(isAllowedURI("github:foo/bar?ref=refs/heads/feat-multi-bar", allowed));
    ASSERT_TRUE(isAllowedURI("github://foo/bar", allowed));
    ASSERT_FALSE(isAllowedURI("https://github:443/foo/bar/archive/master.tar.gz", allowed));
    ASSERT_FALSE(isAllowedURI("file://github:foo/bar/archive/master.tar.gz", allowed));
    ASSERT_FALSE(isAllowedURI("file:///github:foo/bar/archive/master.tar.gz", allowed));
    ASSERT_FALSE(isAllowedURI("github", allowed));
}

TEST(nix_isAllowedURI, github_org)
{
    Strings allowed;
    allowed.push_back("github:foo");
    ASSERT_FALSE(isAllowedURI("github:", allowed));
    ASSERT_TRUE(isAllowedURI("github:foo/bar", allowed));
    ASSERT_TRUE(isAllowedURI("github:foo/bar/feat-multi-bar", allowed));
    ASSERT_TRUE(isAllowedURI("github:foo/bar?ref=refs/heads/feat-multi-bar", allowed));
    ASSERT_FALSE(isAllowedURI("github://foo/bar", allowed));
    ASSERT_FALSE(isAllowedURI("https://github:443/foo/bar/archive/master.tar.gz", allowed));
    ASSERT_FALSE(isAllowedURI("file://github:foo/bar/archive/master.tar.gz", allowed));
    ASSERT_FALSE(isAllowedURI("file:///github:foo/bar/archive/master.tar.gz", allowed));
}

TEST(nix_isAllowedURI, non_scheme_colon)
{
    Strings allowed;
    allowed.push_back("https://foo/bar:");
    ASSERT_TRUE(isAllowedURI("https://foo/bar:", allowed));
    ASSERT_TRUE(isAllowedURI("https://foo/bar:/baz", allowed));
    ASSERT_FALSE(isAllowedURI("https://foo/bar:baz", allowed));
}

class EvalStateTest : public LibExprTest
{};

TEST_F(EvalStateTest, getBuiltins_ok)
{
    auto evaled = maybeThunk("builtins");
    auto & builtins = state.getBuiltins();
    ASSERT_TRUE(builtins.type() == nAttrs);
    ASSERT_EQ(evaled, &builtins);
}

TEST_F(EvalStateTest, getBuiltin_ok)
{
    auto & builtin = state.getBuiltin("toString");
    ASSERT_TRUE(builtin.type() == nFunction);
    // FIXME
    // auto evaled = maybeThunk("builtins.toString");
    // ASSERT_EQ(evaled, &builtin);
    auto & builtin2 = state.getBuiltin("true");
    ASSERT_EQ(state.forceBool(builtin2, noPos, "in unit test"), true);
}

TEST_F(EvalStateTest, getBuiltin_fail)
{
    ASSERT_THROW(state.getBuiltin("nonexistent"), EvalError);
}

struct TestExtension : EvalState::Extension
{
    static inline std::atomic<size_t> instances = 0;

    EvalState & state;

    size_t nrResets = 0;

    TestExtension(EvalState & state)
        : state(state)
    {
        instances++;
    }

    ~TestExtension()
    {
        instances--;
    }

    void resetFileCache() override
    {
        nrResets++;
    }
};

static EvalState::RegisterExtension<TestExtension> rTestExtension;

TEST_F(EvalStateTest, getExtension)
{
    auto & ext = state.getExtension(rTestExtension);
    ASSERT_EQ(&ext.state, &state);
    ASSERT_EQ(&state.getExtension(rTestExtension), &ext);

    auto instances = TestExtension::instances.load();

    {
        EvalState state2({}, store, fetchSettings, evalSettings, nullptr);
        ASSERT_EQ(TestExtension::instances, instances + 1);
        auto & ext2 = state2.getExtension(rTestExtension);
        ASSERT_NE(&ext2, &ext);
        ASSERT_EQ(&ext2.state, &state2);
    }

    ASSERT_EQ(TestExtension::instances, instances);
}

TEST_F(EvalStateTest, extensionHooks)
{
    auto & ext = state.getExtension(rTestExtension);
    ASSERT_EQ(ext.nrResets, 0);
    state.resetFileCache();
    ASSERT_EQ(ext.nrResets, 1);
}

class PureEvalTest : public LibExprTest
{
public:
    PureEvalTest()
        : LibExprTest(openStore("dummy://", {{"read-only", "false"}}), [](bool & readOnlyMode) {
            EvalSettings settings{readOnlyMode};
            settings.pureEval = true;
            settings.restrictEval = true;
            return settings;
        })
    {
    }
};

TEST_F(PureEvalTest, pathExists)
{
    ASSERT_THAT(eval("builtins.pathExists /."), IsFalse());
    ASSERT_THAT(eval("builtins.pathExists /nix"), IsFalse());
    ASSERT_THAT(eval("builtins.pathExists /nix/store"), IsFalse());

    {
        std::string contents = "Lorem ipsum";

        StringSource s{contents};
        auto path = state.store->addToStoreFromDump(
            s, "source", FileSerialisationMethod::Flat, ContentAddressMethod::Raw::Text, HashAlgorithm::SHA256);
        auto printed = store->printStorePath(path);

        ASSERT_THROW(eval(fmt("builtins.readFile %s", printed)), RestrictedPathError);
        ASSERT_THAT(eval(fmt("builtins.pathExists %s", printed)), IsFalse());

        ASSERT_THROW(eval("builtins.readDir /."), RestrictedPathError);
        state.allowPath(path); // FIXME: This shouldn't behave this way.
        ASSERT_THAT(eval("builtins.readDir /."), IsAttrsOfSize(0));
    }
}

#if NIX_USE_BOEHMGC
TEST_F(LibExprTest, gcThreadReportsFatalAssertion)
{
    EXPECT_FATAL_FAILURE_ON_ALL_THREADS(runOnGCThread([] { FAIL() << "worker assertion"; }), "worker assertion");
}

TEST_F(LibExprTest, gcThreadPropagatesException)
{
    EXPECT_THROW(runOnGCThread([] { throw std::runtime_error("worker exception"); }), std::runtime_error);
}

TEST_F(LibExprTest, resetFileCacheReleasesValues)
{
    auto accessor = make_ref<MemorySourceAccessor>();
    auto file = SourcePath{accessor, CanonPath("/test.nix")};
    accessor->addFile(file.path, "{ a = 1; }");

    auto weak = static_cast<void **>(GC_MALLOC_ATOMIC(sizeof(void *)));
    ASSERT_NE(nullptr, weak);
    *weak = nullptr;
    Finally cleanup([&] {
        GC_unregister_disappearing_link(weak);
        GC_FREE(weak);
    });

    runOnGCThread([&] {
        Value v;
        state.evalFile(file, v);
        ASSERT_EQ(nAttrs, v.type());
        auto attrs = const_cast<Bindings *>(v.attrs());
        *weak = attrs;
        ASSERT_EQ(GC_SUCCESS, GC_GENERAL_REGISTER_DISAPPEARING_LINK(weak, attrs));
    });
    ASSERT_FALSE(HasFatalFailure());

    /* The cached value keeps the attribute set alive. */
    GC_gcollect();
    ASSERT_NE(nullptr, *weak);

    /* Clearing the cache must not leave stale roots in its storage. */
    state.resetFileCache();
    for (int i = 0; i < 3; ++i)
        GC_gcollect();

    EXPECT_EQ(nullptr, *weak);
}
#endif

TEST_F(LibExprTest, interruptRecursion)
{
    size_t checks = 0;
    ScopedInterruptCheck guard([&]() { return ++checks >= 50; });

    EXPECT_THROW(eval("let f = n: if n == 0 then 0 else f (n - 1); in f 1000"), Interrupted);
}

TEST_F(LibExprTest, tryEvalDoesNotCatchInterrupted)
{
    size_t checks = 0;
    ScopedInterruptCheck guard([&]() { return ++checks >= 50; });

    EXPECT_THROW(eval("builtins.tryEval (let f = n: if n == 0 then 0 else f (n - 1); in f 1000)"), Interrupted);
}

TEST_F(LibExprTest, thunkAndAppRecoverAfterInterrupt)
{
    Value v = eval(R"(
        let
          sumTo = n: builtins.foldl' (a: b: a + b) 0 (builtins.genList (x: x) n);
        in
        {
          thunkVal = sumTo 200;
          appList = builtins.map sumTo [ 200 ];
        }
    )");
    ASSERT_EQ(v.type(), nAttrs);

    Value * thunkVal = v.attrs()->get(state.symbols.create("thunkVal"))->value;
    Value * appList = v.attrs()->get(state.symbols.create("appList"))->value;
    state.forceList(*appList, noPos, "in test");
    Value * appVal = appList->listView()[0];
    ASSERT_TRUE(thunkVal->isThunk());
    ASSERT_TRUE(appVal->isApp());

    {
        size_t checks = 0;
        ScopedInterruptCheck guard([&]() { return ++checks >= 50; });
        EXPECT_THROW(state.forceValue(*thunkVal, noPos), Interrupted);
    }
    {
        size_t checks = 0;
        ScopedInterruptCheck guard([&]() { return ++checks >= 50; });
        EXPECT_THROW(state.forceValue(*appVal, noPos), Interrupted);
    }

    /* Re-forcing the same Values after interruption clears must succeed
       (e.g. in `nix repl`) rather than blackholing or rethrowing Interrupted. */
    state.forceValue(*thunkVal, noPos);
    state.forceValue(*appVal, noPos);
    EXPECT_THAT(*thunkVal, IsIntEq(19900));
    EXPECT_THAT(*appVal, IsIntEq(19900));
}

TEST_F(LibExprTest, interruptIterativePrimops)
{
    /* Pre-evaluate inputs outside `ScopedInterruptCheck` so each test case
       genuinely exercises the target primop's own loop-body `checkInterrupt()`
       rather than failing earlier while constructing its arguments. */
    Value inputs = eval(R"(
        let
          nums = builtins.genList (x: 500 - x) 500;
          lists = builtins.genList (x: [ x ]) 200;
          attrsList = builtins.genList (x: { name = "k${toString x}"; value = x; a = x; }) 200;
          bigSet = builtins.listToAttrs attrsList;
          bigStr = builtins.concatStringsSep "" (builtins.genList (_: "xa") 200);
        in
        {
          inherit nums lists attrsList bigSet bigStr;
        }
    )");
    state.forceValueDeep(inputs);

    struct Case
    {
        const char * name;
        const char * fnExpr;
    };

    const Case cases[] = {
        {"genList", "_: builtins.genList (x: x) 500"},
        {"map", "inp: builtins.map (x: x) inp.nums"},
        {"concatLists", "inp: builtins.concatLists inp.lists"},
        {"mapAttrs", "inp: builtins.mapAttrs (_: v: v) inp.bigSet"},
        {"listToAttrs", "inp: builtins.listToAttrs inp.attrsList"},
        {"catAttrs", "inp: builtins.catAttrs \"a\" inp.attrsList"},
        {"intersectAttrs", "inp: builtins.intersectAttrs inp.bigSet inp.bigSet"},
        {"zipAttrsWith", "inp: builtins.zipAttrsWith (_: vs: vs) inp.attrsList"},
        {"sortLessThan", "inp: builtins.sort builtins.lessThan inp.nums"},
        {"replaceStrings", "inp: builtins.replaceStrings [\"b\"] [\"c\"] inp.bigStr"},
        {"split", "inp: builtins.split \"a\" inp.bigStr"},
        {"fromJSON", "_: builtins.fromJSON \"[1,2,3,4,5,6,7,8,9,10]\""},
        {"fromTOML", "_: builtins.fromTOML \"a = [1, 2, 3, 4, 5, 6, 7, 8]\\n\""},
    };

    for (const auto & c : cases) {
        SCOPED_TRACE(c.name);
        Value fn = eval(c.fnExpr);
        state.forceValue(fn, noPos);

        /* Threshold > 2 skips the outer `callFunction(fn)` + single primop
           dispatch and fires inside the primop's internal iteration loop. */
        size_t checks = 0;
        ScopedInterruptCheck guard([&]() { return ++checks >= 5; });
        Value res;
        EXPECT_THROW(state.callFunction(fn, inputs, res, noPos), Interrupted);
    }
}

} // namespace nix
