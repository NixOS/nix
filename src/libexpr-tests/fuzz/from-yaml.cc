#include "nix/expr/eval-gc.hh"
#include "nix/expr/eval-inline.hh"
#include "nix/fetchers/fetch-settings.hh"
#include "nix/store/globals.hh"
#include "nix/store/store-api.hh"
#include "nix/store/store-open.hh"
#include "nix/util/configuration.hh"

using namespace nix;

extern "C" int LLVMFuzzerInitialize(int *, char ***)
{
    initLibStore(false);
    initGC();
    experimentalFeatureSettings.set("experimental-features", "from-yaml");
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t * data, size_t size)
{
    std::string_view input(reinterpret_cast<const char *>(data), size);
    if (input.contains('\0'))
        return -1;

    static bool readOnly = true;
    static fetchers::Settings fetchSettings;
    static EvalSettings settings{readOnly};
    static EvalState state({}, openStore("dummy://"), fetchSettings, settings, nullptr);
    auto & parse = state.getBuiltin("fromYAML");
    Value arg, result;
    arg.mkString(input, state.mem);
    try {
        state.callFunction(parse, arg, result, noPos);
    } catch (const EvalError &) {
        return 0;
    }
    state.forceValueDeep(result);
    return 0;
}
