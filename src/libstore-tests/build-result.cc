#include <gtest/gtest.h>

#include "nix/store/build-result.hh"
#include "nix/util/tests/characterization.hh"
#include "nix/util/tests/json-characterization.hh"

namespace nix {

class BuildResultTest : public virtual CharacterizationTest
{
    std::filesystem::path unitTestData = getUnitTestData() / "build-result";

public:
    std::filesystem::path goldenMaster(std::string_view testStem) const override
    {
        return unitTestData / testStem;
    }
};

using nlohmann::json;

struct BuildResultJsonTest : BuildResultTest,
                             JsonCharacterizationTest<BuildResult>,
                             ::testing::WithParamInterface<std::pair<std::string_view, BuildResult>>
{};

TEST_P(BuildResultJsonTest, from_json)
{
    auto & [name, expected] = GetParam();
    readJsonTest(name, expected);
}

TEST_P(BuildResultJsonTest, to_json)
{
    auto & [name, value] = GetParam();
    writeJsonTest(name, value);
}

INSTANTIATE_TEST_SUITE_P(
    BuildResultJSON,
    BuildResultJsonTest,
    ::testing::Values(
        std::pair{
            "not-deterministic",
            BuildResult{build_error::withTimings(
                build_error::NotDeterministic("no idea why"),
                BuildTimings{
                    .timesBuilt = 1,
                })},
        },
        std::pair{
            "output-rejected",
            BuildResult{build_error::withTimings(
                build_error::OutputRejected("no idea why"),
                BuildTimings{
                    .timesBuilt = 3,
                    .startTime = 30,
                    .stopTime = 50,
                })},
        },
        std::pair{
            "success",
            BuildResult{BuildSuccess{build_success::DerivationOutputs{
                .built =
                    build_success::Built<SingleDrvOutputs>{
                        .value =
                            {
                                {
                                    "foo",
                                    {
                                        .outPath = StorePath{"g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-foo"},
                                    },
                                },
                                {
                                    "bar",
                                    {
                                        .outPath = StorePath{"g1w7hy3qg1w7hy3qg1w7hy3qg1w7hy3q-bar"},
                                    },
                                },
                            },
                        .timings =
                            BuildTimings{
                                .timesBuilt = 3,
                                .startTime = 30,
                                .stopTime = 50,
                                .cpuUser = std::chrono::seconds(500),
                                .cpuSystem = std::chrono::seconds(604),
                            },
                    },
            }}},
        }));

} // namespace nix
