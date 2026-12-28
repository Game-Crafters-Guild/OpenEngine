#pragma once

#include "../HangGuard.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <thread>
#include <utility>

namespace GameEngine::Tests
{

// A sleep backstop that ends after the hang guard. It rescues no worker whose wake was lost, so a wait for that
// worker's task ends at the hang guard at any machine load.
inline constexpr uint32_t kBackstopPastHangGuardUs =
    static_cast<uint32_t>(std::chrono::microseconds(2 * kHangGuard).count());

// Runs `fork` on a thread of its own and reports whether it returned before
// the hang guard. A caller parked for good then fails the test instead of
// hanging the run: its thread is detached, and whatever `fork` refers to must
// be leaked with it.
inline bool ForkReturnsInTime(std::function<void()> fork)
{
    auto returned = std::make_shared<std::atomic<bool>>(false);
    std::thread thread([fork = std::move(fork), returned] {
        fork();
        returned->store(true);
    });
    if (!HoldsBeforeHangGuard([&returned] { return returned->load(); }))
    {
        thread.detach();
        return false;
    }
    thread.join();
    return true;
}

} // namespace GameEngine::Tests
