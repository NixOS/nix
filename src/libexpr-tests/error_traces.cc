#include <string>
#include <vector>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "nix/expr/tests/libexpr.hh"
#include "nix/util/finally.hh"
#include "nix/util/logging.hh"
#include "nix/util/terminal.hh"

namespace nix {

// Testing eval of PrimOp's
class ErrorTraceTest : public LibExprTest
{};

TEST_F(ErrorTraceTest, TraceBuilder)
{
    using namespace testing;

    ASSERT_THROW(state.error<EvalError>("puppy").debugThrow(), EvalError);

    ASSERT_THROW(state.error<EvalError>("puppy").withTrace(noPos, "doggy").debugThrow(), EvalError);

    ASSERT_THROW(
        try {
            try {
                state.error<EvalError>("puppy").withTrace(noPos, "doggy").debugThrow();
            } catch (Error & e) {
                e.addTrace(state.positions[noPos], "beans");
                throw;
            }
        } catch (BaseError & e) {
            ASSERT_EQ(PrintToString(e.info().msg), PrintToString(HintFmt("puppy")));
            auto trace = e.info().traces.rbegin();
            ASSERT_EQ(e.info().traces.size(), 2u);
            ASSERT_EQ(PrintToString(trace->hint), PrintToString(HintFmt("doggy")));
            trace++;
            ASSERT_EQ(PrintToString(trace->hint), PrintToString(HintFmt("beans")));
            throw;
        },
        EvalError);
}

TEST_F(ErrorTraceTest, NestedThrows)
{
    try {
        state.error<EvalError>("puppy").withTrace(noPos, "doggy").debugThrow();
    } catch (BaseError & e) {
        try {
            state.error<EvalError>("beans").debugThrow();
        } catch (Error & e2) {
            e.addTrace(state.positions[noPos], "beans2");
            // e2.addTrace(state.positions[noPos], "Something", "");
            ASSERT_TRUE(e.info().traces.size() == 2u);
            ASSERT_TRUE(e2.info().traces.size() == 0u);
            ASSERT_FALSE(&e.info() == &e2.info());
        }
    }
}

TEST_F(ErrorTraceTest, CallFunctionShowTrace)
{
    const auto prev = loggerSettings.showTrace.get();
    Finally restore{[&] { loggerSettings.showTrace.assign(prev); }};

    auto expectTraces = [&](const char * expr, const std::vector<std::string> & expected) {
        SCOPED_TRACE(expr);
        try {
            eval(expr);
            ADD_FAILURE() << "expected ThrownError";
        } catch (const ThrownError & e) {
            std::vector<std::string> actual;
            for (const auto & t : e.info().traces)
                actual.push_back(stripANSIEscapes(t.hint.str()));
            EXPECT_EQ(actual, expected);
        }
    };

    loggerSettings.showTrace.assign(false);
    expectTraces("let f = x: y: g y; g = z: throw z; in f 1 \"boom\"", {"while calling the 'throw' builtin"});
    expectTraces(
        "builtins.all (x: throw x) [ \"boom\" ]",
        {"while calling the 'all' builtin", "while calling the 'throw' builtin"});

    loggerSettings.showTrace.assign(true);
    expectTraces(
        "let f = x: y: g y; g = z: throw z; in f 1 \"boom\"",
        {"from call site",
         "while calling 'f'",
         "from call site",
         "while calling 'g'",
         "while calling the 'throw' builtin"});
    expectTraces(
        "builtins.all (x: throw x) [ \"boom\" ]",
        {"while calling the 'all' builtin", "while calling anonymous lambda", "while calling the 'throw' builtin"});
}

} /* namespace nix */
