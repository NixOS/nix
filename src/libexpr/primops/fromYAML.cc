#include "nix/expr/primops.hh"
#include "nix/expr/eval-inline.hh"
#include "nix/util/signals.hh"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <map>
#include <memory>
#include <fast_float/fast_float.h>
#include <libfyaml/libfyaml-core.h>

namespace nix {
namespace {

// Each nested collection adds a recursive node() call on the evaluator's stack.
constexpr size_t maxDepth = 64;

struct Location
{
    int line;
    int column;
};

struct FreeEvent
{
    fy_parser * parser;

    void operator()(fy_event * event) const
    {
        fy_parser_event_free(parser, event);
    }
};

class YAMLReader
{
    EvalState & state;
    std::unique_ptr<fy_parser, decltype(&fy_parser_destroy)> parser;
    std::unique_ptr<fy_diag, decltype(&fy_diag_unref)> diag;
    std::unique_ptr<fy_event, FreeEvent> event;

    [[noreturn]] void fail(std::string_view message, std::optional<Location> at = {}) const
    {
        if (!at && event)
            if (auto mark = fy_event_start_mark(event.get()))
                at = Location{mark->line + 1, mark->column + 1};
        if (at)
            state.error<EvalError>("while parsing YAML at %d:%d: %s", at->line, at->column, message).debugThrow();
        state.error<EvalError>("while parsing YAML: %s", message).debugThrow();
    }

    fy_event_type next()
    {
        checkInterrupt();
        event.reset(fy_parser_parse(parser.get()));
        if (!event || fy_parser_get_stream_error(parser.get())) {
            void * cursor = nullptr;
            while (auto err = fy_diag_errors_iterate(diag.get(), &cursor))
                if (err->type == FYET_ERROR && err->line > 0 && err->column > 0)
                    fail("invalid YAML syntax", Location{err->line, err->column});
            fail("invalid YAML syntax");
        }
        if (event->type == FYET_ALIAS)
            fail("aliases are unsupported");
        if (fy_event_get_anchor_token(event.get()))
            fail("anchors are unsupported");
        if (fy_event_get_tag_token(event.get()))
            fail("explicit tags are unsupported");
        return event->type;
    }

    // Resolve plain scalars here so a change to libfyaml's default schema
    // cannot change the Nix type of an existing value.
    void plainScalar(std::string_view text, Value & v)
    {
        if (text.empty() || text == "~" || text == "null" || text == "Null" || text == "NULL")
            return v.mkNull();
        if (text == "true" || text == "True" || text == "TRUE")
            return v.mkBool(true);
        if (text == "false" || text == "False" || text == "FALSE")
            return v.mkBool(false);

        auto magnitude = text.substr(text.starts_with('+') || text.starts_with('-'));
        if (magnitude == ".inf" || magnitude == ".Inf" || magnitude == ".INF" || text == ".nan" || text == ".NaN"
            || text == ".NAN")
            fail("non-finite numbers are unsupported");

        auto digits = [](std::string_view s, std::string_view alphabet) {
            return !s.empty() && s.find_first_not_of(alphabet) == s.npos;
        };
        int base = 10;
        if (text.starts_with("0x") && digits(text.substr(2), "0123456789abcdefABCDEF"))
            base = 16;
        else if (text.starts_with("0o") && digits(text.substr(2), "01234567"))
            base = 8;

        auto number = text.substr(text.starts_with('+'));
        auto end = text.data() + text.size();
        if (base != 10 || digits(magnitude, "0123456789")) {
            NixInt::Inner i;
            auto [ptr, ec] = std::from_chars(base == 10 ? number.data() : text.data() + 2, end, i, base);
            if (ec != std::errc{} || ptr != end)
                fail("integer outside the signed 64-bit range");
            return v.mkInt(i);
        }
        if (magnitude.find_first_of(".0123456789") == 0) {
            NixFloat f;
            auto [ptr, ec] = fast_float::from_chars(number.data(), end, f);
            if (ptr == end) {
                if (ec != std::errc{} || !std::isfinite(f) || std::fpclassify(f) == FP_SUBNORMAL)
                    fail("floating-point number out of range");
                return v.mkFloat(f);
            }
        }
        v.mkString(text, state.mem);
    }

    void scalar(Value & v, bool root = false, bool key = false)
    {
        auto token = fy_event_get_token(event.get());
        size_t size = 0;
        auto data = token ? fy_token_get_text(token, &size) : "";
        if (!data)
            fail("could not decode scalar");
        std::string_view text(data, size);
        if (text.find('\0') != text.npos)
            fail("strings cannot contain NUL bytes");
        if (token && fy_event_get_node_style(event.get()) != FYNS_PLAIN)
            return v.mkString(text, state.mem);
        if (root && text.empty())
            fail("empty document");
        if (key && text == "<<")
            fail("merge keys are unsupported");
        plainScalar(text, v);
    }

    void makeList(Value & v, const ValueVector & values)
    {
        auto list = state.buildList(values.size());
        std::ranges::copy(values, list.begin());
        v.mkList(list);
    }

    void node(Value & v, size_t depth)
    {
        if (event->type == FYET_SCALAR)
            return scalar(v, depth == 0);
        if (depth >= maxDepth)
            fail("maximum nesting depth exceeded");

        ValueVector values;
        if (event->type == FYET_SEQUENCE_START) {
            while (next() != FYET_SEQUENCE_END) {
                values.push_back(state.allocValue());
                node(*values.back(), depth + 1);
            }
            makeList(v, values);
        } else if (event->type == FYET_MAPPING_START) {
            struct Entry
            {
                size_t index;
                Location location;
            };

            std::map<Symbol, Entry> keys;
            while (next() != FYET_MAPPING_END) {
                if (event->type != FYET_SCALAR)
                    fail("mapping keys must be strings");
                Value key;
                scalar(key, false, true);
                if (key.type() != nString)
                    fail("mapping keys must be strings");
                auto mark = fy_event_start_mark(event.get());
                if (!mark)
                    fail("missing mapping key location");
                auto name = state.symbols.create(key.string_view());
                auto [it, inserted] = keys.emplace(name, Entry{values.size(), {mark->line + 1, mark->column + 1}});
                if (!inserted) {
                    auto first = it->second.location;
                    fail(fmt("duplicate mapping key, first defined at %d:%d", first.line, first.column));
                }
                next();
                values.push_back(state.allocValue());
                node(*values.back(), depth + 1);
            }
            auto attrs = state.buildBindings(keys.size());
            for (auto & [name, entry] : keys)
                attrs.insert(name, values[entry.index]);
            v.mkAttrs(attrs);
        } else
            fail("expected a scalar, sequence or mapping");
    }

    void document(Value & v)
    {
        if (event->type != FYET_DOCUMENT_START)
            fail("expected document start");
        auto doc = event->document_start.document_state;
        if (fy_document_state_version_explicit(doc) || fy_document_state_tags_explicit(doc))
            fail("YAML and TAG directives are unsupported");
        next();
        node(v, 0);
        if (next() != FYET_DOCUMENT_END)
            fail("expected document end");
    }

    static fy_parser * createParser()
    {
        fy_parse_cfg cfg{};
        cfg.flags = fy_parse_cfg_flags(FYPCF_QUIET | FYPCF_DEFAULT_VERSION_1_2 | FYPCF_JSON_NONE);
        return fy_parser_create(&cfg);
    }

public:
    YAMLReader(EvalState & state, std::string_view input)
        : state(state)
        , parser(createParser(), fy_parser_destroy)
        , diag(parser ? fy_parser_get_diag(parser.get()) : nullptr, fy_diag_unref)
        , event(nullptr, FreeEvent{parser.get()})
    {
        if (!parser || !diag)
            throw Error("cannot initialize the YAML parser");
        // Keep error locations, but suppress libfyaml's source excerpts.
        // The input may contain secrets.
        auto config = *fy_diag_get_cfg(diag.get());
        config.fp = nullptr;
        config.output_fn = [](fy_diag *, void *, const char *, size_t) {};
        fy_diag_set_cfg(diag.get(), &config);
        fy_diag_set_collect_errors(diag.get(), true);

        if (fy_parser_set_string(parser.get(), input.data(), input.size()))
            fail("cannot read input");
        if (next() != FYET_STREAM_START)
            fail("expected stream start");
    }

    void parse(Value & v)
    {
        if (next() == FYET_STREAM_END)
            fail("expected exactly one document, got none");
        document(v);
        if (next() != FYET_STREAM_END)
            fail("expected exactly one document, use builtins.fromYAMLAll for multiple documents");
    }

    void parseAll(Value & v)
    {
        ValueVector documents;
        while (next() != FYET_STREAM_END) {
            documents.push_back(state.allocValue());
            document(*documents.back());
        }
        makeList(v, documents);
    }
};

void prim_fromYAML(EvalState & state, CallSite, Value * const * args, Value & v)
{
    auto input = state.forceStringNoCtx(*args[0], noPos, "while evaluating the argument passed to builtins.fromYAML");
    YAMLReader(state, input).parse(v);
}

void prim_fromYAMLAll(EvalState & state, CallSite, Value * const * args, Value & v)
{
    auto input =
        state.forceStringNoCtx(*args[0], noPos, "while evaluating the argument passed to builtins.fromYAMLAll");
    YAMLReader(state, input).parseAll(v);
}

RegisterPrimOp primop_fromYAML({
    .name = "__fromYAML",
    .args = {"e"},
    .doc = R"(
      Parse exactly one document from a string *e* using a subset of YAML 1.2.

      ```nix
      builtins.fromYAML "items: [true, 'true', yes]"
      ```

      returns `{ items = [ true "true" "yes" ]; }`.

      Sequences become lists. Mappings become attribute sets. Keys must resolve to
      unique strings, so quote keys such as `true` or `42` to keep them as strings.
      Quoted and block scalars always produce strings.

      For streams with zero or multiple documents, use [`builtins.fromYAMLAll`](#builtins-fromYAMLAll).

      Empty documents, anchors, aliases, merge keys, explicit tags and directives
      are unsupported. Each document can contain up to 64 levels
      of nested mappings and sequences.
    )",
    .impl = prim_fromYAML,
    .experimentalFeature = Xp::FromYaml,
});

RegisterPrimOp primop_fromYAMLAll({
    .name = "__fromYAMLAll",
    .args = {"e"},
    .doc = R"(
      Parse a YAML stream *e* and return a list of its documents in source order.
      Each document follows the same rules as [`builtins.fromYAML`](#builtins-fromYAML).

      ```nix
      builtins.fromYAMLAll ""          # [ ]
      builtins.fromYAMLAll "[a, b]"    # [ [ "a" "b" ] ]
      builtins.fromYAMLAll "a\n---\nb" # [ "a" "b" ]
      ```

      An empty or invalid document fails the entire call.
    )",
    .impl = prim_fromYAMLAll,
    .experimentalFeature = Xp::FromYaml,
});

} // namespace
} // namespace nix
