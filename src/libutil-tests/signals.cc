#include <gtest/gtest.h>

#include "nix/util/signals.hh"

#include <atomic>
#include <chrono>
#include <future>
#include <thread>

namespace nix {

/**
 * Clear the interrupt flag set by `triggerInterrupt()`, so that it
 * doesn't affect other tests.
 */
struct ClearInterrupt
{
    ~ClearInterrupt()
    {
        setInterrupted(false);
    }
};

TEST(SignalCallbacks, deregistrationWaitsForRunningCallback)
{
    ClearInterrupt clearInterrupt;

    std::promise<void> started, release;
    auto releaseFuture = release.get_future();
    std::atomic<bool> finished = false;

    auto callback = createInterruptCallback([&]() {
        started.set_value();
        releaseFuture.wait();
        finished = true;
    });

    std::thread trigger([]() { triggerInterrupt(); });
    started.get_future().wait();

    /* Let the callback finish (probably) after deregistration has
       started. */
    std::thread releaser([&]() {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        release.set_value();
    });

    callback.reset();
    EXPECT_TRUE(finished);

    trigger.join();
    releaser.join();
}

TEST(InterruptState, flagAndScopedChecksAreIndependent)
{
    ClearInterrupt clearInterrupt;
    setInterrupted(false);

    EXPECT_FALSE(getInterrupted());
    EXPECT_FALSE(isInterrupted());
    EXPECT_NO_THROW(checkInterrupt());

    bool cancelOuter = false;
    bool cancelInner = false;
    {
        ScopedInterruptCheck outer([&]() { return cancelOuter; });
        EXPECT_FALSE(getInterrupted());
        EXPECT_FALSE(isInterrupted());

        {
            ScopedInterruptCheck inner([&]() { return cancelInner; });
            cancelInner = true;
            EXPECT_FALSE(getInterrupted());
            EXPECT_TRUE(isInterrupted());
            EXPECT_THROW(checkInterrupt(), Interrupted);

            /* Toggling the global interrupt flag must not clobber live
               ScopedInterruptCheck counts. */
            setInterrupted(true);
            EXPECT_TRUE(getInterrupted());
            EXPECT_TRUE(isInterrupted());
            setInterrupted(false);
            EXPECT_FALSE(getInterrupted());
            EXPECT_TRUE(isInterrupted());
        }

        /* Inner guard destroyed; outer guard is still false. */
        EXPECT_FALSE(isInterrupted());
        EXPECT_NO_THROW(checkInterrupt());

        cancelOuter = true;
        EXPECT_TRUE(isInterrupted());
        EXPECT_THROW(checkInterrupt(), Interrupted);
    }

    EXPECT_FALSE(getInterrupted());
    EXPECT_FALSE(isInterrupted());
    EXPECT_NO_THROW(checkInterrupt());
    EXPECT_EQ(detail::interruptState.load(std::memory_order_relaxed), 0u);
}

} // namespace nix
