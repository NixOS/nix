#include "nix/store/machine-selection.hh"
#include "nix/util/file-system.hh"

#include <gtest/gtest.h>

#include <set>

namespace nix {

static Machine testMachine(
    const std::string & storeUri,
    float speedFactor = 1.0f,
    unsigned int maxJobs = 1,
    StringSet supportedFeatures = {},
    StringSet mandatoryFeatures = {})
{
    return Machine(
        storeUri,
        {"TEST_ARCH-TEST_OS"},
        std::nullopt,
        maxJobs,
        speedFactor,
        std::move(supportedFeatures),
        std::move(mandatoryFeatures),
        /*sshPublicHostKey=*/"");
}

TEST(machineSelection, candidateMustMatchTheSystem)
{
    auto m = testMachine("ssh://localhost");
    EXPECT_TRUE(machineIsCandidate(m, "TEST_ARCH-TEST_OS", {}));
    EXPECT_TRUE(machineIsCandidate(m, "builtin", {}));
    EXPECT_FALSE(machineIsCandidate(m, "OTHER_ARCH-OTHER_OS", {}));
}

TEST(machineSelection, candidateMustBeEnabled)
{
    auto m = testMachine("ssh://localhost");
    m.enabled = false;
    EXPECT_FALSE(machineIsCandidate(m, "TEST_ARCH-TEST_OS", {}));
}

TEST(machineSelection, candidateMustSupportTheFeatures)
{
    auto m = testMachine("ssh://localhost", 1.0f, 1, {"big-parallel"});
    EXPECT_TRUE(machineIsCandidate(m, "TEST_ARCH-TEST_OS", {"big-parallel"}));
    EXPECT_FALSE(machineIsCandidate(m, "TEST_ARCH-TEST_OS", {"big-parallel", "kvm"}));
}

TEST(machineSelection, candidateRejectsUnrequestedMandatoryFeature)
{
    auto m = testMachine("ssh://localhost", 1.0f, 1, {}, {"benchmark"});
    EXPECT_FALSE(machineIsCandidate(m, "TEST_ARCH-TEST_OS", {}));
    EXPECT_TRUE(machineIsCandidate(m, "TEST_ARCH-TEST_OS", {"benchmark"}));
}

TEST(machineSelection, betterPrefersTheLessLoadedOfTwoEqualMachines)
{
    auto cand = testMachine("ssh://a");
    auto best = testMachine("ssh://b");
    EXPECT_TRUE(machineIsBetter(cand, 0, best, 1));
    EXPECT_FALSE(machineIsBetter(cand, 1, best, 0));
    /* An exact tie keeps the machine listed first. */
    EXPECT_FALSE(machineIsBetter(cand, 1, best, 1));
}

TEST(machineSelection, betterWeighsLoadBySpeedFactor)
{
    auto fast = testMachine("ssh://fast", 10.0f);
    auto slow = testMachine("ssh://slow", 1.0f);
    /* Five builds on the ten-times-faster machine (5/10) are a lighter
       load than one build on the slow one (1/1). */
    EXPECT_TRUE(machineIsBetter(fast, 5, slow, 1));
    EXPECT_FALSE(machineIsBetter(slow, 1, fast, 5));
}

TEST(machineSelection, betterBreaksWeightedTiesBySpeedFactor)
{
    auto fast = testMachine("ssh://fast", 2.0f);
    auto slow = testMachine("ssh://slow", 1.0f);
    /* 2/2 == 1/1, so the faster machine wins. */
    EXPECT_TRUE(machineIsBetter(fast, 2, slow, 1));
    EXPECT_FALSE(machineIsBetter(slow, 1, fast, 2));
}

TEST(machineSelection, escapeUriMakesAStoreUriAPathComponent)
{
    EXPECT_EQ(escapeUri("ssh://user@host"), "ssh:__user@host");
    EXPECT_EQ(escapeUri("/var/lib/nix"), "_var_lib_nix");
}

#ifndef _WIN32 // Slot locks are named after the store URI, whose `:` Windows does not allow.

class MachineSlotTest : public ::testing::Test
{
protected:
    AutoDelete currentLoad{createTempDir()};

    std::variant<AcquiredMachine, NoMachine> acquire(Machines & machines)
    {
        return acquireMachineSlot(currentLoad.path(), machines, "TEST_ARCH-TEST_OS", {});
    }
};

TEST_F(MachineSlotTest, aFullMachineIsBusyUntilASlotIsReleased)
{
    Machines machines{testMachine("ssh://a", 1.0f, /*maxJobs=*/2)};

    auto first = acquire(machines);
    auto second = acquire(machines);
    ASSERT_TRUE(std::holds_alternative<AcquiredMachine>(first));
    ASSERT_TRUE(std::holds_alternative<AcquiredMachine>(second));
    EXPECT_EQ(std::get<NoMachine>(acquire(machines)), NoMachine::AllBusy);

    std::get<AcquiredMachine>(first).slotLock.close();
    EXPECT_TRUE(std::holds_alternative<AcquiredMachine>(acquire(machines)));
}

TEST_F(MachineSlotTest, takenSlotsCountAsLoad)
{
    Machines machines{testMachine("ssh://a", 1.0f, /*maxJobs=*/2), testMachine("ssh://b", 1.0f, /*maxJobs=*/2)};

    auto first = acquire(machines);
    auto second = acquire(machines);
    EXPECT_EQ(std::get<AcquiredMachine>(first).machine, &machines[0]);
    EXPECT_EQ(std::get<AcquiredMachine>(second).machine, &machines[1]);
}

TEST_F(MachineSlotTest, anIdleFasterMachineWinsWhateverTheOrder)
{
    Machines machines{testMachine("ssh://slow"), testMachine("ssh://fast", 2.0f)};
    EXPECT_EQ(std::get<AcquiredMachine>(acquire(machines)).machine, &machines[1]);
}

TEST_F(MachineSlotTest, noMatchingMachineIsNotReportedAsBusy)
{
    Machines machines{testMachine("ssh://a")};
    auto result = acquireMachineSlot(currentLoad.path(), machines, "OTHER_ARCH-OTHER_OS", {});
    EXPECT_EQ(std::get<NoMachine>(result), NoMachine::WrongType);
}

TEST_F(MachineSlotTest, skippedMachinesArePassedOver)
{
    Machines machines{testMachine("ssh://fast", 2.0f), testMachine("ssh://slow")};
    auto acquireSkipping = [&](const std::set<const Machine *> & skip) {
        return acquireMachineSlot(currentLoad.path(), machines, "TEST_ARCH-TEST_OS", {}, skip);
    };

    auto slow = acquireSkipping({&machines[0]});
    EXPECT_EQ(std::get<AcquiredMachine>(slow).machine, &machines[1]);

    /* The slow machine is busy, so waiting for it may help. */
    EXPECT_EQ(std::get<NoMachine>(acquireSkipping({&machines[0]})), NoMachine::AllBusy);
    /* Waiting cannot help if every machine is skipped. */
    EXPECT_EQ(std::get<NoMachine>(acquireSkipping({&machines[0], &machines[1]})), NoMachine::WrongType);

    /* Skipping a machine once does not disable it. */
    EXPECT_EQ(std::get<AcquiredMachine>(acquire(machines)).machine, &machines[0]);
}

TEST_F(MachineSlotTest, uploadLockIsPerMachine)
{
    auto first = openUploadLock(currentLoad.path(), "ssh-ng://a");
    auto second = openUploadLock(currentLoad.path(), "ssh-ng://a");
    auto other = openUploadLock(currentLoad.path(), "ssh-ng://b");
    ASSERT_TRUE(lockFile(first.get(), ltWrite, false));
    EXPECT_FALSE(lockFile(second.get(), ltWrite, false));
    EXPECT_TRUE(lockFile(other.get(), ltWrite, false));
}

/* The URI is too long for a file name, so the lock is named after its hash. */
TEST_F(MachineSlotTest, uploadLockOfAnOverlongStoreUri)
{
    auto uri = "ssh-ng://" + std::string(300, 'a');
    auto first = openUploadLock(currentLoad.path(), uri);
    auto second = openUploadLock(currentLoad.path(), uri);
    ASSERT_TRUE(lockFile(first.get(), ltWrite, false));
    EXPECT_FALSE(lockFile(second.get(), ltWrite, false));
}

#endif

} // namespace nix
