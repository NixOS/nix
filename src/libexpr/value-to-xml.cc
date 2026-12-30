#include "nix/expr/value-to-xml.hh"
#include "nix/util/xml-writer.hh"
#include "nix/expr/eval-inline.hh"
#include "nix/util/signals.hh"

#include <cstdlib>

namespace nix {

static XMLAttrs singletonAttrs(const std::string & name, std::string_view value)
{
    XMLAttrs attrs;
    attrs[name] = value;
    return attrs;
}

// This function is part of the recursion.
// It is not inlined, so that its locals take no space in the stack frames of the other recursive functions.
// See "Stack frames of recursive functions" at `EvalState::addCallDepth`.
[[gnu::noinline]]
static void printValueAsXML(
    EvalState & state,
    bool strict,
    bool location,
    Value & v,
    XMLWriter & doc,
    NixStringContext & context,
    StringSet & drvsSeen,
    const PosIdx pos);

static void posToXML(EvalState & state, XMLAttrs & xmlAttrs, const Pos & pos)
{
    if (auto path = std::get_if<SourcePath>(&pos.origin))
        xmlAttrs["path"] = path->path.abs();
    xmlAttrs["line"] = fmt("%1%", pos.line);
    xmlAttrs["column"] = fmt("%1%", pos.column);
}

// This function does not make the recursive call.
// It is not inlined, so that its locals take no space in the stack frames of the recursion.
// See "Stack frames of recursive functions" at `EvalState::addCallDepth`.
[[gnu::noinline]]
static XMLOpenElement openAttrElement(EvalState & state, bool location, XMLWriter & doc, const Attr & a)
{
    XMLAttrs xmlAttrs;
    xmlAttrs["name"] = state.symbols[a.name];
    if (location && a.pos)
        posToXML(state, xmlAttrs, state.positions[a.pos]);

    return XMLOpenElement(doc, "attr", xmlAttrs);
}

/**
 * Open the `derivation` element for the derivation `v`. With `strict`,
 * force its `drvPath` and `outPath` first.
 *
 * @param[out] repeated Whether `v` lacks a non-empty `drvPath` string, or has
 * one that is in `drvsSeen` already. Otherwise the function adds the
 * `drvPath` to `drvsSeen`.
 */
// This function does not make the recursive call.
// It is not inlined, so that its locals take no space in the stack frames of the recursion.
// See "Stack frames of recursive functions" at `EvalState::addCallDepth`.
[[gnu::noinline]]
static XMLOpenElement
openDerivationElement(EvalState & state, bool strict, Value & v, XMLWriter & doc, StringSet & drvsSeen, bool & repeated)
{
    XMLAttrs xmlAttrs;

    std::string drvPath;
    if (auto a = v.attrs()->get(state.s.drvPath)) {
        if (strict)
            state.forceValue(*a->value, a->pos);
        if (a->value->type() == nString)
            xmlAttrs["drvPath"] = drvPath = a->value->string_view();
    }

    if (auto a = v.attrs()->get(state.s.outPath)) {
        if (strict)
            state.forceValue(*a->value, a->pos);
        if (a->value->type() == nString)
            xmlAttrs["outPath"] = a->value->string_view();
    }

    /* Decided here and not in the caller, which is on the path of the
       recursion: `drvPath` and the insertion stay in this stack frame. */
    repeated = drvPath == "" || !drvsSeen.insert(drvPath).second;

    return XMLOpenElement(doc, "derivation", xmlAttrs);
}

// This function is part of the recursion.
// It is not inlined, so that its locals take no space in the stack frames of the other recursive functions.
// See "Stack frames of recursive functions" at `EvalState::addCallDepth`.
[[gnu::noinline]]
static void writeAttrsAsXML(
    EvalState & state,
    bool strict,
    bool location,
    Value & v,
    XMLWriter & doc,
    NixStringContext & context,
    StringSet & drvsSeen)
{
    bool repeated = false;
    XMLOpenElement element = state.isDerivation(v) ? openDerivationElement(state, strict, v, doc, drvsSeen, repeated)
                                                   : XMLOpenElement(doc, "attrs");

    if (repeated) {
        doc.writeEmptyElement("repeated");
        return;
    }

    for (auto & a : v.attrs()->lexicographicOrder(state.symbols)) {
        XMLOpenElement _ = openAttrElement(state, location, doc, *a);
        printValueAsXML(state, strict, location, *a->value, doc, context, drvsSeen, a->pos);
    }
}

// This function is part of the recursion.
// It is not inlined, so that its locals take no space in the stack frames of the other recursive functions.
// See "Stack frames of recursive functions" at `EvalState::addCallDepth`.
[[gnu::noinline]]
static void writeListAsXML(
    EvalState & state,
    bool strict,
    bool location,
    Value & v,
    XMLWriter & doc,
    NixStringContext & context,
    StringSet & drvsSeen,
    const PosIdx pos)
{
    XMLOpenElement _(doc, "list");
    for (auto v2 : v.listView())
        printValueAsXML(state, strict, location, *v2, doc, context, drvsSeen, pos);
}

/**
 * `v` is not an attribute set or a list.
 */
// This function does not make the recursive call.
// It is not inlined, so that its locals take no space in the stack frames of the recursion.
// See "Stack frames of recursive functions" at `EvalState::addCallDepth`.
[[gnu::noinline]]
static void writeLeafAsXML(
    EvalState & state,
    bool strict,
    bool location,
    Value & v,
    XMLWriter & doc,
    NixStringContext & context,
    StringSet & drvsSeen,
    const PosIdx pos)
{
    switch (v.type()) {

    case nInt:
        doc.writeEmptyElement("int", singletonAttrs("value", fmt("%1%", v.integer())));
        break;

    case nBool:
        doc.writeEmptyElement("bool", singletonAttrs("value", v.boolean() ? "true" : "false"));
        break;

    case nString:
        /* !!! show the context? */
        copyContext(v, context);
        doc.writeEmptyElement("string", singletonAttrs("value", v.string_view()));
        break;

    case nPath: {
        const SourcePath sourcePath = v.path();
        doc.writeEmptyElement(
            "path",
            singletonAttrs(
                "value",
                /* When extending the amount of paths with separate root filesystems, figure out what to show here.
                   We want to avoid leaking the impurities of "mounted" (on rootFS) source paths.
                   corepkgsFS will be shown as <nix/…>. In older nix versions this was /__corepkgs__/… */
                sourcePath.accessor == state.rootFS ? sourcePath.path.abs() : sourcePath.to_string()));
        break;
    }

    case nNull:
        doc.writeEmptyElement("null");
        break;

    case nAttrs:
    case nList:
        unreachable();

    case nFunction: {
        if (!v.isLambda()) {
            // FIXME: Serialize primops and primopapps
            doc.writeEmptyElement("unevaluated");
            break;
        }
        XMLAttrs xmlAttrs;
        if (location)
            posToXML(state, xmlAttrs, state.positions[v.lambda().fun->pos]);
        XMLOpenElement _(doc, "function", xmlAttrs);

        if (auto formals = v.lambda().fun->getFormals()) {
            XMLAttrs attrs;
            if (v.lambda().fun->arg)
                attrs["name"] = state.symbols[v.lambda().fun->arg];
            if (formals->ellipsis)
                attrs["ellipsis"] = "1";
            XMLOpenElement _(doc, "attrspat", attrs);
            for (auto & i : formals->lexicographicOrder(state.symbols))
                doc.writeEmptyElement("attr", singletonAttrs("name", state.symbols[i.name]));
        } else
            doc.writeEmptyElement("varpat", singletonAttrs("name", state.symbols[v.lambda().fun->arg]));

        break;
    }

    case nExternal:
        v.external()->printValueAsXML(state, strict, location, doc, context, drvsSeen, pos);
        break;

    case nFloat:
        doc.writeEmptyElement("float", singletonAttrs("value", fmt("%1%", v.fpoint())));
        break;

    case nThunk:
    // Historically, a tried and then ignored value (e.g. through tryEval) was
    // reverted to the original thunk.
    case nFailed:
        doc.writeEmptyElement("unevaluated");
        break;
    }
}

// This function is part of the recursion.
// It is not inlined, so that its locals take no space in the stack frames of the other recursive functions.
// See "Stack frames of recursive functions" at `EvalState::addCallDepth`.
[[gnu::noinline]]
static void printValueAsXML(
    EvalState & state,
    bool strict,
    bool location,
    Value & v,
    XMLWriter & doc,
    NixStringContext & context,
    StringSet & drvsSeen,
    const PosIdx pos)
{
    checkInterrupt();

    auto _level = state.addCallDepth(pos);

    if (strict)
        state.forceValue(v, pos);

    if (v.type() == nAttrs)
        return writeAttrsAsXML(state, strict, location, v, doc, context, drvsSeen);

    if (v.type() == nList)
        return writeListAsXML(state, strict, location, v, doc, context, drvsSeen, pos);

    writeLeafAsXML(state, strict, location, v, doc, context, drvsSeen, pos);
}

void ExternalValueBase::printValueAsXML(
    EvalState & state,
    bool strict,
    bool location,
    XMLWriter & doc,
    NixStringContext & context,
    StringSet & drvsSeen,
    const PosIdx pos) const
{
    doc.writeEmptyElement("unevaluated");
}

void printValueAsXML(
    EvalState & state,
    bool strict,
    bool location,
    Value & v,
    std::ostream & out,
    NixStringContext & context,
    const PosIdx pos)
{
    XMLWriter doc(true, out);
    XMLOpenElement root(doc, "expr");
    StringSet drvsSeen;
    printValueAsXML(state, strict, location, v, doc, context, drvsSeen, pos);
}

void printValueAsXML(
    EvalState & state,
    bool strict,
    bool location,
    Value & v,
    XMLWriter & doc,
    NixStringContext & context,
    const PosIdx pos)
{
    StringSet drvsSeen;
    printValueAsXML(state, strict, location, v, doc, context, drvsSeen, pos);
}

} // namespace nix
