#include <benchmark/benchmark.h>

#include "nix/expr/eval.hh"
#include "nix/expr/eval-settings.hh"
#include "nix/fetchers/fetch-settings.hh"
#include "nix/store/store-open.hh"

namespace nix {

namespace {

struct BenchEvalEnv
{
    ref<Store> store = openStore("dummy://");
    fetchers::Settings fetchSettings{};
    bool readOnlyMode = true;
    EvalSettings evalSettings{readOnlyMode};
    std::shared_ptr<EvalState> state;

    BenchEvalEnv()
    {
        evalSettings.nixPath = {};
        state = std::make_shared<EvalState>(LookupPath{}, store, fetchSettings, evalSettings, nullptr);
    }
};

} // namespace

static void BM_EvalRecursion(benchmark::State & bState)
{
    BenchEvalEnv env;
    auto & st = *env.state;
    const auto depth = bState.range(0);

    /* Evaluate a tight tail-recursive function `depth` times per iteration. */
    Expr * expr =
        st.parseExprFromString("let f = n: if n == 0 then 0 else f (n - 1); in f", st.rootPath(CanonPath::root));
    Value vFun;
    st.eval(expr, vFun);

    for (auto _ : bState) {
        Value vArg, vRes;
        vArg.mkInt(depth);
        st.callFunction(vFun, vArg, vRes, noPos);
        st.forceValue(vRes, noPos);
        benchmark::DoNotOptimize(vRes);
    }

    bState.SetItemsProcessed(bState.iterations() * depth);
}

static void BM_EvalFoldl(benchmark::State & bState)
{
    BenchEvalEnv env;
    auto & st = *env.state;
    const auto count = bState.range(0);

    Expr * expr = st.parseExprFromString("n: builtins.genList (x: x) n", st.rootPath(CanonPath::root));
    Value vGen, vCount, vList;
    st.eval(expr, vGen);
    vCount.mkInt(count);
    st.callFunction(vGen, vCount, vList, noPos);
    st.forceValueDeep(vList);

    Expr * foldExpr = st.parseExprFromString("xs: builtins.foldl' (a: b: a + b) 0 xs", st.rootPath(CanonPath::root));
    Value vFold;
    st.eval(foldExpr, vFold);

    for (auto _ : bState) {
        Value vRes;
        st.callFunction(vFold, vList, vRes, noPos);
        st.forceValue(vRes, noPos);
        benchmark::DoNotOptimize(vRes);
    }

    bState.SetItemsProcessed(bState.iterations() * count);
}

static void BM_EvalSortLessThan(benchmark::State & bState)
{
    BenchEvalEnv env;
    auto & st = *env.state;
    const auto count = bState.range(0);

    Expr * expr = st.parseExprFromString("n: builtins.genList (x: n - x) n", st.rootPath(CanonPath::root));
    Value vGen, vCount, vList;
    st.eval(expr, vGen);
    vCount.mkInt(count);
    st.callFunction(vGen, vCount, vList, noPos);
    st.forceValueDeep(vList);

    Expr * sortExpr = st.parseExprFromString("xs: builtins.sort builtins.lessThan xs", st.rootPath(CanonPath::root));
    Value vSort;
    st.eval(sortExpr, vSort);

    for (auto _ : bState) {
        Value vRes;
        st.callFunction(vSort, vList, vRes, noPos);
        st.forceValue(vRes, noPos);
        benchmark::DoNotOptimize(vRes);
    }

    bState.SetItemsProcessed(bState.iterations() * count);
}

BENCHMARK(BM_EvalRecursion)->Arg(2'000);
BENCHMARK(BM_EvalFoldl)->Arg(10'000);
BENCHMARK(BM_EvalSortLessThan)->Arg(10'000);

} // namespace nix
