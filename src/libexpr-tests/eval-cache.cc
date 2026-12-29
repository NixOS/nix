#include <gtest/gtest.h>

#include "nix/expr/eval-cache.hh"
#include "nix/expr/tests/libexpr.hh"
#include "nix/util/environment-variables.hh"
#include "nix/util/file-system.hh"

namespace nix {

class EvalCacheTest : public LibExprTest
{
protected:
    std::filesystem::path tmpDir;
    std::optional<AutoDelete> delTmpDir;
    std::optional<OsString> oldCacheHome;

    void SetUp() override
    {
        LibExprTest::SetUp();
        tmpDir = createTempDir();
        delTmpDir.emplace(tmpDir);
        oldCacheHome = getEnvOs(OS_STR("NIX_CACHE_HOME"));
        setEnvOs(OS_STR("NIX_CACHE_HOME"), tmpDir.native());
    }

    void TearDown() override
    {
        if (oldCacheHome)
            setEnvOs(OS_STR("NIX_CACHE_HOME"), *oldCacheHome);
        else
            unsetEnvOs(OS_STR("NIX_CACHE_HOME"));
        delTmpDir.reset();
        LibExprTest::TearDown();
    }
};

TEST_F(EvalCacheTest, IsCachedFailure)
{
    auto fingerprint = hashString(HashAlgorithm::SHA256, "is-cached-failure-test");
    constexpr std::string_view exprStr = R"(
        {
          ok = { type = "derivation"; name = "ok-1.0"; };
          broken = throw "boom";
        }
    )";

    size_t rootLoads = 0;
    auto makeCache = [&](bool useCache) {
        return make_ref<eval_cache::EvalCache>(
            useCache ? std::optional<std::reference_wrapper<const Hash>>(fingerprint) : std::nullopt, state, [&]() {
                ++rootLoads;
                auto * v = state.allocValue();
                state.eval(state.parseExprFromString(std::string(exprStr), state.rootPath(CanonPath::root)), *v);
                return v;
            });
    };

    // With eval cache disabled, isCachedFailure() is always false.
    {
        auto root = makeCache(/*useCache=*/false)->getRoot();
        auto broken = root->getAttr("broken");
        EXPECT_FALSE(broken->isCachedFailure());
    }

    // Cold cache: populate both a working attribute and a failing attribute,
    // and verify a sibling cursor observes the failure once recorded.
    {
        auto root = makeCache(/*useCache=*/true)->getRoot();
        auto attrs = root->getAttrs();
        ASSERT_EQ(attrs.size(), 2U);

        auto ok = root->getAttr("ok");
        EXPECT_FALSE(ok->isCachedFailure());
        EXPECT_TRUE(ok->isDerivation());
        EXPECT_EQ(ok->getAttr("name")->getString(), "ok-1.0");

        auto broken = root->getAttr("broken");
        EXPECT_FALSE(broken->isCachedFailure());
        EXPECT_THROW(broken->isDerivation(), EvalError);
        EXPECT_TRUE(broken->isCachedFailure());
        EXPECT_TRUE(root->getAttr("broken")->isCachedFailure());
    }

    // Sibling uncached cursors: a prior DB miss does not prevent observing a
    // failure recorded later by another cursor to the same attribute.
    {
        auto failRootFp = hashString(HashAlgorithm::SHA256, "is-cached-failure-root-test");
        auto cache = make_ref<eval_cache::EvalCache>(failRootFp, state, [&]() {
            auto * v = state.allocValue();
            v->mkThunk(
                &state.baseEnv, state.parseExprFromString("throw \"root boom\"", state.rootPath(CanonPath::root)));
            return v;
        });
        auto root1 = cache->getRoot();
        auto root2 = cache->getRoot();
        EXPECT_FALSE(root1->isCachedFailure());
        EXPECT_FALSE(root2->isCachedFailure());
        EXPECT_THROW(root1->forceValue(), EvalError);
        EXPECT_TRUE(root1->isCachedFailure());
        EXPECT_TRUE(root2->isCachedFailure());
    }

    // Warm cache: isCachedFailure() reports the cached failure without forcing
    // rootLoader or throwing, while normal accessors still throw CachedEvalError.
    {
        const size_t loadsBeforeWarm = rootLoads;
        auto root = makeCache(/*useCache=*/true)->getRoot();
        auto attrs = root->getAttrs();
        ASSERT_EQ(attrs.size(), 2U);

        auto ok = root->getAttr("ok");
        EXPECT_FALSE(ok->isCachedFailure());
        EXPECT_TRUE(ok->isDerivation());
        EXPECT_EQ(ok->getAttr("name")->getString(), "ok-1.0");

        auto broken = root->getAttr("broken");
        EXPECT_TRUE(broken->isCachedFailure());
        EXPECT_TRUE(broken->isCachedFailure());
        EXPECT_THROW(broken->isDerivation(), eval_cache::CachedEvalError);
        EXPECT_THROW(broken->getString(), eval_cache::CachedEvalError);
        EXPECT_EQ(rootLoads, loadsBeforeWarm);
    }
}

} // namespace nix
