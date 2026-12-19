#include "nix/expr/value-to-json.hh"
#include "nix/expr/eval-inline.hh"
#include "nix/store/store-api.hh"
#include "nix/util/signals.hh"

#include <cstdlib>
#include <nlohmann/json.hpp>

namespace nix {
using json = nlohmann::json;

// This function does not make the recursive call.
// It is not inlined, so that its locals take no space in the stack frames of the recursion.
// See "Stack frames of recursive functions" at `EvalState::addCallDepth`.
[[gnu::noinline]]
static json
leafToJSON(EvalState & state, bool strict, Value & v, const PosIdx pos, NixStringContext & context, bool copyToStore)
{
    switch (v.type()) {

    case nInt:
        return v.integer().value;

    case nBool:
        return v.boolean();

    case nString:
        copyContext(v, context);
        return v.string_view();

    case nPath:
        if (copyToStore)
            return state.store->printStorePath(state.copyPathToStore(context, v.path()));
        else
            return v.path().path.abs();

    case nNull:
        return nullptr;

    case nExternal:
        return v.external()->printValueAsJSON(state, strict, context, copyToStore);

    case nFloat:
        return v.fpoint();

    case nAttrs:
    case nList:
        // `printValueAsJSON` handles these before it calls this function.
        unreachable();

    case nThunk:
    case nFailed:
    case nFunction:
        state.error<TypeError>("cannot convert %1% to JSON", showType(v)).atPos(v.determinePos(pos)).debugThrow();
    }
    unreachable();
}

// This function does not make the recursive call.
// It is not inlined, so that its locals take no space in the stack frames of the recursion.
// See "Stack frames of recursive functions" at `EvalState::addCallDepth`.
[[gnu::noinline, gnu::cold]]
static void addAttrTrace(EvalState & state, Error & e, const Attr & a)
{
    e.addTrace(state.positions[a.pos], HintFmt("while evaluating attribute '%1%'", state.symbols[a.name]));
}

// This function does not make the recursive call.
// It is not inlined, so that its locals take no space in the stack frames of the recursion.
// See "Stack frames of recursive functions" at `EvalState::addCallDepth`.
[[gnu::noinline, gnu::cold]]
static void addListElementTrace(EvalState & state, Error & e, const PosIdx pos, int i)
{
    e.addTrace(state.positions[pos], HintFmt("while evaluating list element at index %1%", i));
}

// This function is part of the recursion.
// It is not inlined, so that its locals take no space in the stack frames of the other recursive functions.
// See "Stack frames of recursive functions" at `EvalState::addCallDepth`.
[[gnu::noinline]]
static json
listToJSON(EvalState & state, bool strict, Value & v, const PosIdx pos, NixStringContext & context, bool copyToStore)
{
    json out = json::array();
    int i = 0;
    for (auto elem : v.listView()) {
        try {
            out.push_back(printValueAsJSON(state, strict, *elem, pos, context, copyToStore));
        } catch (Error & e) {
            addListElementTrace(state, e, pos, i);
            throw;
        }
        i++;
    }
    return out;
}

// TODO: rename. It doesn't print.
// This function is part of the recursion.
// It is not inlined, so that its locals take no space in the stack frames of the other recursive functions.
// See "Stack frames of recursive functions" at `EvalState::addCallDepth`.
[[gnu::noinline]]
json printValueAsJSON(
    EvalState & state, bool strict, Value & v, const PosIdx pos, NixStringContext & context, bool copyToStore)
{
    checkInterrupt();

    auto _level = state.addCallDepth(pos);

    if (strict)
        state.forceValue(v, pos);

    if (v.type() == nAttrs)
        return state.peelToStringOutPath(
            pos,
            v,
            /*checkToStringReturn=*/true,
            // This function is part of the recursion.
            // It is not inlined, so that its locals take no space in the stack frames of the other recursive functions.
            // See "Stack frames of recursive functions" at `EvalState::addCallDepth`.
            [&] [[gnu::noinline]] (Value * peeled, bool cameThroughToString) -> json {
                if (peeled->type() != nAttrs) {
                    // Historical quirk preserved here for reproducibility:
                    // In some coercions, Nix would coerce paths to a raw string
                    // if they came from a __toString result.
                    auto copyToStore2 = copyToStore && !cameThroughToString;
                    return printValueAsJSON(state, strict, *peeled, pos, context, copyToStore2);
                }
                // Peelable attrs handled. Returned attrs are not peelable.
                // Quirk: builtins.toJSON { outPath.foo = true; } == "{\"foo\":true}"
                // All that remains is to return a JSON object.
                json obj = json::object();
                for (auto & a : peeled->attrs()->lexicographicOrder(state.symbols)) {
                    try {
                        obj.emplace(
                            state.symbols[a->name],
                            printValueAsJSON(state, strict, *a->value, a->pos, context, copyToStore));
                    } catch (Error & e) {
                        addAttrTrace(state, e, *a);
                        throw;
                    }
                }
                return obj;
            });

    if (v.type() == nList)
        return listToJSON(state, strict, v, pos, context, copyToStore);

    return leafToJSON(state, strict, v, pos, context, copyToStore);
}

void JSONSerializationError::anchor() {}

void printValueAsJSON(
    EvalState & state,
    bool strict,
    Value & v,
    const PosIdx pos,
    std::ostream & str,
    NixStringContext & context,
    bool copyToStore)
{
    try {
        str << printValueAsJSON(state, strict, v, pos, context, copyToStore);
    } catch (nlohmann::json::exception & e) {
        throw JSONSerializationError("JSON serialization error: %s", e.what());
    }
}

json ExternalValueBase::printValueAsJSON(
    EvalState & state, bool strict, NixStringContext & context, bool copyToStore) const
{
    state.error<TypeError>("cannot convert %1% to JSON", showType()).debugThrow();
}

} // namespace nix
