#include "nix/store/build/build-remote.hh"
#include "nix/store/globals.hh"
#include "nix/store/store-open.hh"
#include "nix/util/finally.hh"

#include <gtest/gtest.h>

namespace nix {

/* If the hook answered before reading the request, it could exit while its
   parent is still writing, which then fails with EPIPE. */
TEST(serveBuildHook, readsTheWholeRequestBeforeDecliningPermanently)
{
    auto & builders = settings.getWorkerSettings().builders;
    Finally restoreBuilders{[&builders, old = builders.get()]() { builders.assign(old); }};
    builders.assign("");

    auto store = openStore("dummy://");

    StringSink request;
    request << "try" << 1 << "TEST_ARCH-TEST_OS" << store->printStorePath(StorePath::dummy)
            << StringSet{"big-parallel"};
    StringSource from(request.s);

    Pipe replies;
    replies.create();
    serveBuildHook(store, /*maxBuildJobs=*/1, from, replies.writeSide.get(), /*sshErrorFd=*/INVALID_DESCRIPTOR);
    replies.writeSide.close();

    EXPECT_EQ(from.pos, request.s.size());
    EXPECT_EQ(drainFD(replies.readSide.get()), "# decline-permanently\n");
}

} // namespace nix
