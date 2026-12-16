#include "nix/expr/tests/libexpr.hh"
#include "nix/expr/value-to-json.hh"
#include "nix/util/tests/test-data.hh"

#include <fstream>
#include <nlohmann/json.hpp>

namespace nix {

class FromYAMLTest : private EnableExperimentalFeature, public LibExprTest
{
protected:
    FromYAMLTest()
        : EnableExperimentalFeature("from-yaml")
    {
    }
};

TEST_F(FromYAMLTest, yamlTestSuite)
{
    auto cases = nlohmann::json::parse(std::ifstream(getUnitTestData() / "yaml-test-suite.json"));
    ASSERT_EQ(cases.size(), 402);
    auto & parse = state.getBuiltin("fromYAML");
    for (auto & [id, test] : cases.items()) {
        SCOPED_TRACE(id);
        Value arg, result;
        arg.mkString(test.at("input").get_ref<const std::string &>(), state.mem);
        try {
            state.callFunction(parse, arg, result, noPos);
        } catch (const EvalError & e) {
            ASSERT_TRUE(test.contains("error")) << e.what();
            auto error = test.at("error").get<std::string>();
            EXPECT_THAT(e.what(), testing::HasSubstr(error == "invalid" ? "while parsing YAML" : error));
            continue;
        }
        ASSERT_TRUE(test.contains("value")) << "unexpectedly accepted";
        NixStringContext context;
        auto actual = printValueAsJSON(state, true, result, noPos, context);
        EXPECT_EQ(actual.dump(), test.at("value").dump());
    }
}

} // namespace nix
