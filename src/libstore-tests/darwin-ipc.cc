#include <gmock/gmock.h>

#include "nix/store/darwin-ipc-impl.hh"
#include "nix/util/finally.hh"

#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/sem.h>
#include <sys/shm.h>
#include <unistd.h>

namespace nix {

TEST(DarwinSysVIPC, findsPrivateObjectsById)
{
    const int shm = shmget(IPC_PRIVATE, 1024, 0600);
    ASSERT_NE(shm, -1);
    Finally removeShm([&] { shmctl(shm, IPC_RMID, nullptr); });

    const int msg = msgget(IPC_PRIVATE, 0600);
    ASSERT_NE(msg, -1);
    Finally removeMsg([&] { msgctl(msg, IPC_RMID, nullptr); });

    const int sem = semget(IPC_PRIVATE, 1, 0600);
    ASSERT_NE(sem, -1);
    Finally removeSem([&] { semctl(sem, 0, IPC_RMID); });

    const auto ids = getDarwinSysVIPCIds(geteuid());
    EXPECT_THAT(ids.sharedMemory, ::testing::Contains(shm));
    EXPECT_THAT(ids.messageQueues, ::testing::Contains(msg));
    EXPECT_THAT(ids.semaphores, ::testing::Contains(sem));

    const auto other = getDarwinSysVIPCIds(geteuid() == 0 ? 1 : 0);
    EXPECT_THAT(other.sharedMemory, ::testing::Not(::testing::Contains(shm)));
    EXPECT_THAT(other.messageQueues, ::testing::Not(::testing::Contains(msg)));
    EXPECT_THAT(other.semaphores, ::testing::Not(::testing::Contains(sem)));
}

} // namespace nix
