#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "nix/expr/tests/libexpr.hh"
#include "nix/util/environment-variables.hh"

namespace nix {

namespace {

/**
 * A recursion of the evaluator whose stack use per nesting level the test measures.
 */
struct Measurement
{
    /**
     * The name of this measurement. It is the last part of the test name, so it must consist of letters, digits
     * and underscores. It is also the key of the limit in `_NIX_TEST_RECURSION_STACK_USE_LIMITS`.
     */
    std::string name;
    /**
     * A Nix expression. It must evaluate to a function of two arguments:
     *
     * 1. A probe function of one argument. It must be called once, while the result is evaluated.
     * 2. A number of nesting levels. The stack use at that call must grow by the same amount for each level.
     */
    std::string expr;
};

// gtest finds this function by its name and prints a `Measurement` with it. `PrintToStringParamName` below makes the
// name of each test from that.
void PrintTo(const Measurement & measurement, std::ostream * os)
{
    *os << measurement.name;
}

const Measurement measurements[] = {
    {
        "toJSON_attrs",
        R"(
            probe: depth:
            builtins.toJSON (
              builtins.foldl' (inner: _: { inherit inner; }) [ (probe null) ] (builtins.genList (x: x) depth)
            )
        )",
    },
    {
        "toJSON_lists",
        R"(
            probe: depth:
            builtins.toJSON (
              builtins.foldl' (inner: _: [ inner ]) [ (probe null) ] (builtins.genList (x: x) depth)
            )
        )",
    },
    {
        // A level of this value is two levels of the recursion of `printValueAsJSON`: it follows `outPath`, and
        // then goes into `inner`.
        "toJSON_outPath",
        R"(
            probe: depth:
            builtins.toJSON (
              builtins.foldl' (inner: _: { outPath = { inherit inner; }; }) [ (probe null) ] (
                builtins.genList (x: x) depth
              )
            )
        )",
    },
    {
        "toXML_attrs",
        R"(
            probe: depth:
            builtins.toXML (
              builtins.foldl' (inner: _: { inherit inner; }) [ (probe null) ] (builtins.genList (x: x) depth)
            )
        )",
    },
    {
        "toXML_lists",
        R"(
            probe: depth:
            builtins.toXML (
              builtins.foldl' (inner: _: [ inner ]) [ (probe null) ] (builtins.genList (x: x) depth)
            )
        )",
    },
    {
        // `peelSlowPath` follows `outPath` at each level, by calling itself.
        "toString_outPath",
        R"(
            probe: depth:
            toString (
              builtins.foldl' (inner: _: { outPath = inner; }) { outPath = probe null; } (
                builtins.genList (x: x) depth
              )
            )
        )",
    },
    {
        // `peelSlowPath` calls `__toString` at each level, and calls itself on the result.
        "toString_toString",
        R"(
            probe: depth:
            toString (
              builtins.foldl' (inner: _: { __toString = self: inner; }) { __toString = self: probe null; } (
                builtins.genList (x: x) depth
              )
            )
        )",
    },
};

} // namespace

/**
 * Measures the stack use per nesting level of a recursion of the evaluator, prints it, and checks it against a
 * limit.
 *
 * By default the limit of each measurement is `defaultLimit`. That is for a user who validates their build of Nix
 * by running the tests: they get plenty of margin, even if the stack use of their build is above the levels that
 * we would want to know about.
 *
 * `_NIX_TEST_RECURSION_STACK_USE_LIMITS` replaces the default with a JSON object that has a limit in bytes for
 * each measurement. The jobs in `tests/recursion-stack-use` set more restrictive limits that way. They are a
 * canary for us, the developers, to notice when the stack use increases. Those limits depend on the platform,
 * the compiler and its flags.
 */
class RecursionStackUseTest : public LibExprTest, public ::testing::WithParamInterface<Measurement>
{
protected:
    /**
     * Applies `expr` of the measurement to a function that records its frame address, and to `depth`. Forces the
     * result, and returns the recorded address.
     */
    uintptr_t addressAtDepth(NixInt::Inner depth)
    {
        auto & measurement = GetParam();

        uintptr_t address = 0;
        PrimOp primOp{
            .name = "probe",
            .arity = 1,
            .impl =
                [&](EvalState &, CallSite, Value * const *, Value & v) {
                    address = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
                    v.mkNull();
                },
        };
        Value probe;
        probe.mkPrimOp(&primOp);

        Value fun = eval(measurement.expr);
        Value vDepth, vResult;
        vDepth.mkInt(depth);
        Value * args[] = {&probe, &vDepth};
        state.callFunction(fun, args, vResult, noPos);
        state.forceValue(vResult, noPos);
        return address;
    }
};

TEST_P(RecursionStackUseTest, perNestingLevel)
{
    auto & measurement = GetParam();

    // The most lenient limit with which a stack overflow is still certain to hit a guard page of 4096 bytes: every
    // nesting level writes to the stack, so the recursion cannot step over the page. That also holds in a build
    // without `-fstack-clash-protection`, the flag that makes a function touch each page of a large stack frame.
    const uintptr_t defaultLimit = 4096;

    // Two depths, so that the stack in use before the recursion starts does not count.
    const NixInt::Inner shallow = 100, deep = 1100;
    auto shallowAddress = addressAtDepth(shallow);
    auto deepAddress = addressAtDepth(deep);
    ASSERT_NE(shallowAddress, 0u);
    ASSERT_NE(deepAddress, 0u);
    // The stack grows down.
    ASSERT_GT(shallowAddress, deepAddress);

    auto bytes = shallowAddress - deepAddress;
    auto levels = static_cast<uintptr_t>(deep - shallow);
    auto bytesPerLevel = bytes / levels;

    std::cout << measurement.name << ": " << bytesPerLevel << " bytes of stack per nesting level" << std::endl;

    auto limit = defaultLimit;
    if (auto limitsJSON = getEnv("_NIX_TEST_RECURSION_STACK_USE_LIMITS")) {
        auto limits = nlohmann::json::parse(*limitsJSON);
        // `at` throws when this measurement has no limit.
        limit = limits.at(measurement.name).get<uintptr_t>();
        EXPECT_EQ(limits.size(), std::size(measurements))
            << "the number of limits does not match the number of measurements. Make sure _NIX_TEST_RECURSION_STACK_USE_LIMITS names line up with measurements[] in the test.";
    }
    EXPECT_LE(bytesPerLevel, limit) << "See \"Stack frames of recursive functions\" at EvalState::addCallDepth.";
}

INSTANTIATE_TEST_SUITE_P(
    RecursionStackUse, RecursionStackUseTest, ::testing::ValuesIn(measurements), ::testing::PrintToStringParamName());

} // namespace nix
