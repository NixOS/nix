#include "nix/store/build/remote-machine-build.hh"
#include "nix/store/machines.hh"
#include "nix/store/tests/libstore.hh"

#include <gtest/gtest.h>

namespace nix {

static bool runsInProcess(const std::string & storeUri)
{
    auto machines = Machine::parseConfig({"TEST_ARCH-TEST_OS"}, storeUri);
    EXPECT_EQ(machines.size(), 1u);
    return machineRunsInProcess(machines.at(0));
}

TEST(machineRunsInProcess, onlySshNgStores)
{
    EXPECT_TRUE(runsInProcess("ssh-ng://nix@example.org"));
    EXPECT_TRUE(runsInProcess("ssh-ng://nix@example.org?remote-store=/tmp/store"));

    EXPECT_FALSE(runsInProcess("ssh://nix@example.org"));
    /* A bare host name means `ssh://`. */
    EXPECT_FALSE(runsInProcess("nix@example.org"));
}

/* Its config is derived from the one of `ssh-ng`. */
TEST(machineRunsInProcess, notMountedSshNgStores)
{
    EnableExperimentalFeature mountedSSHStore{"mounted-ssh-store"};
    std::string storeUri = "mounted-ssh-ng://nix@example.org";
    /* Make sure it resolves: one that does not would give `false` too. */
    EXPECT_NO_THROW(resolveStoreConfig(StoreReference::parse(storeUri)));
    EXPECT_FALSE(runsInProcess(storeUri));
}

} // namespace nix
