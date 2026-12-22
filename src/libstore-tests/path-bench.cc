#include <string>
#include <string_view>

#include <benchmark/benchmark.h>

#include "nix/store/store-dir-config.hh"

namespace nix {

static void BM_MaybeParseStorePath(benchmark::State & state, std::string_view input)
{
    const std::string storeDir = "/nix/store";
    const StoreDirConfig storeCfg{storeDir};
    for (auto _ : state) {
        benchmark::DoNotOptimize(input);
        auto res = storeCfg.maybeParseStorePath(input);
        benchmark::DoNotOptimize(res);
    }
}

BENCHMARK_CAPTURE(BM_MaybeParseStorePath, ValidCanonical, "/nix/store/g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-hello-2.12.3");
BENCHMARK_CAPTURE(
    BM_MaybeParseStorePath,
    SubpathNixFile,
    "/nix/store/7n0b3f9vrs5f2bacyn6rmr4gxzrp08fc-source/pkgs/by-name/he/hello/package.nix");
BENCHMARK_CAPTURE(BM_MaybeParseStorePath, OutsideStore, "/home/user/project/pkgs/default.nix");
BENCHMARK_CAPTURE(BM_MaybeParseStorePath, InvalidBasename, "/nix/store/.links");

} // namespace nix
