#include <memory>

#include <benchmark/benchmark.h>

#include "nix/expr/eval-settings.hh"
#include "nix/expr/eval.hh"
#include "nix/fetchers/fetch-settings.hh"
#include "nix/store/store-open.hh"

namespace nix {

static void BM_CallFunction(benchmark::State & bmState, const char * expr)
{
    fetchers::Settings fetchSettings{};
    bool readOnlyMode = true;
    EvalSettings evalSettings{readOnlyMode};
    evalSettings.nixPath = {};
    auto state = std::make_shared<EvalState>(LookupPath{}, openStore("dummy://"), fetchSettings, evalSettings);

    Value vFun;
    state->eval(state->parseExprFromString(expr, state->rootPath(CanonPath::root)), vFun);

    NixInt::Inner iter = 0;
    for (auto _ : bmState) {
        Value vArg, vRes;
        vArg.mkInt(iter++);
        state->callFunction(vFun, vArg, vRes, noPos);
        benchmark::DoNotOptimize(vRes);
    }
}

BENCHMARK_CAPTURE(
    BM_CallFunction,
    ThrowDepth50,
    "let f = n: i: if n == 0 then throw \"boom\" else f (n - 1) i; in i: (builtins.tryEval (f 50 i)).success");
BENCHMARK_CAPTURE(BM_CallFunction, NormalDepth50, "let f = n: i: if n == 0 then i else f (n - 1) i; in i: f 50 i");

} // namespace nix
