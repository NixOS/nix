#include "nix/expr/primops.hh"
#include "nix/expr/eval-inline.hh"
#include "nix/expr/static-string-data.hh"

#include "expr-config-private.hh"

#include <boost/iostreams/device/array.hpp>
#include <boost/iostreams/stream.hpp>

#include <toml.hpp>

namespace nix {

static void prim_fromTOML(EvalState & state, CallSite callSite, Value * const * args, Value & val)
{
    auto toml = state.forceStringNoCtx(*args[0], noPos, "while evaluating the argument passed to builtins.fromTOML");

    auto visit = [&state](this auto & self, Value & v, toml::value t) -> void {
        checkInterrupt();
        switch (t.type()) {
        case toml::value_t::table: {
            auto table = toml::get<toml::table>(t);
            auto attrs = state.buildBindings(table.size());

            for (auto & elem : table) {
                forceNoNullByte(elem.first);
                self(attrs.alloc(elem.first), elem.second);
            }

            v.mkAttrs(attrs);
        } break;
        case toml::value_t::array: {
            auto array = toml::get<std::vector<toml::value>>(t);

            auto list = state.buildList(array.size());
            for (const auto & [n, v] : enumerate(list))
                self(*(v = state.allocValue()), array[n]);
            v.mkList(list);
        } break;
        case toml::value_t::boolean:
            v.mkBool(toml::get<bool>(t));
            break;
        case toml::value_t::integer:
            v.mkInt(toml::get<int64_t>(t));
            break;
        case toml::value_t::floating:
            v.mkFloat(toml::get<NixFloat>(t));
            break;
        case toml::value_t::string: {
            auto s = toml::get<std::string_view>(t);
            forceNoNullByte(s);
            v.mkString(s, state.mem);
        } break;
        case toml::value_t::local_datetime:
        case toml::value_t::offset_datetime:
        case toml::value_t::local_date:
        case toml::value_t::local_time: {
            auto ei = toml::error_info(
                "dates and times cannot be represented as Nix values", t.location(), "encountered here");
            throw toml::syntax_error(toml::format_error(/*errkind=*/"", ei), {ei});
        } break;
        case toml::value_t::empty:
            v.mkNull();
            break;
        }
    };

    /* Until C++26 P2495R3 is supported. */
    boost::iostreams::stream<boost::iostreams::array_source> tomlStream(toml.data(), toml.size());

    try {
        visit(
            val,
            toml::parse(
                tomlStream,
                "fromTOML" /* the "filename" */
#if HAVE_TOML11_4
                ,
                toml::spec::v(1, 0, 0) // Be explicit that we are parsing TOML 1.0.0 without extensions
#endif
                ));
    } catch (toml::syntax_error & e) {
        const auto & errors = e.errors();
        assert(!errors.empty()); /* Seems to be the documented toml11 invariant. */
        const auto & ei = errors.front();
        state.error<EvalError>("while parsing TOML: %s", Uncolored(toml::format_error(/*errkind=*/"", ei)))
            .atPos(noPos)
            .debugThrow();
    } catch (const Interrupted &) {
        throw;
    } catch (const Cancelled &) {
        throw;
    } catch (std::exception & e) {
        state.error<EvalError>("while parsing TOML: %s", Uncolored(e.what())).atPos(noPos).debugThrow();
    }
}

static RegisterPrimOp primop_fromTOML(
    {.name = "fromTOML",
     .args = {"e"},
     .doc = R"(
      Convert a TOML string to a Nix value. For example,

      ```nix
      builtins.fromTOML ''
        x=1
        s="a"
        [table]
        y=2
      ''
      ```

      returns the value `{ s = "a"; table = { y = 2; }; x = 1; }`.
    )",
     .impl = prim_fromTOML});

} // namespace nix
