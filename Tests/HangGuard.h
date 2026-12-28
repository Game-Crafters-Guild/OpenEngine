#pragma once

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <thread>

namespace GameEngine::Tests
{

// The time limit of a wait for a result that a test expects. It only ends a wait whose result never comes, so it is
// long enough for a machine with every core busy. It is never the limit that a test measures.
inline constexpr std::chrono::seconds kHangGuard{120};

// Yields until `pred` holds or `timeout` passes; false on the timeout.
inline bool WaitUntil(const std::function<bool()>& pred, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred())
    {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::yield();
    }
    return true;
}

// The assertion result of a wait that came to its end, or that the hang guard ended.
inline testing::AssertionResult ResultOfGuardedWait(bool ended)
{
    if (ended)
        return testing::AssertionSuccess();
    return testing::AssertionFailure() << "the result did not come in " << kHangGuard.count()
                                       << " s. This limit is a hang guard, not a performance bound";
}

// Yields until `pred` holds, for at most kHangGuard.
inline testing::AssertionResult HoldsBeforeHangGuard(const std::function<bool()>& pred)
{
    return ResultOfGuardedWait(WaitUntil(pred, kHangGuard));
}

// The guard of a loop that waits for work of other threads and does one turn of its own work, for example a frame, in
// each pass. A count of turns is no time limit: a busy machine makes many turns before the other threads get their time.
class StandstillGuard
{
public:
    // Call once a turn. False when `progress`, a value that changes with each part of the work that arrives, stood
    // still for kHangGuard and for kFewestTurns turns, or when kLongestWait passed. A wait for work without parts gives
    // no progress: its limit starts with the guard.
    bool GoesOn(uint64_t progress = 0)
    {
        const auto now = std::chrono::steady_clock::now();
        if (progress != m_Progress)
        {
            m_Progress = progress;
            m_LastChange = now;
            m_TurnsWithoutChange = 0;
        }
        const bool standsStill = ++m_TurnsWithoutChange > kFewestTurns && now - m_LastChange >= kHangGuard;
        return !standsStill && now - m_Start < kLongestWait;
    }

private:
    // After a pause of the process the time is gone in one turn, but the other threads had no time either.
    static constexpr uint32_t kFewestTurns = 100;
    // The end of a wait whose progress goes back and forth.
    static constexpr std::chrono::minutes kLongestWait{10};

    std::chrono::steady_clock::time_point m_Start = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point m_LastChange = m_Start;
    uint64_t m_Progress = 0;
    uint32_t m_TurnsWithoutChange = 0;
};

// Waits until `future` is ready, for at most kHangGuard.
template <typename T>
testing::AssertionResult IsReadyBeforeHangGuard(const std::future<T>& future)
{
    return ResultOfGuardedWait(future.wait_for(kHangGuard) == std::future_status::ready);
}

} // namespace GameEngine::Tests
