#pragma once

#include <sys/types.h>
#include <vector>

namespace nix {

struct DarwinSysVIPCIds
{
    std::vector<int> sharedMemory;
    std::vector<int> messageQueues;
    std::vector<int> semaphores;
};

DarwinSysVIPCIds getDarwinSysVIPCIds(uid_t uid);

} // namespace nix
