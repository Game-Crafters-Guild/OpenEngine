// WaitForThreadsCreatedSince (Source/ThreadStartWait.h): a device waits with it before its destruction, so that
// no thread that was created during its lifetime runs first after the destruction.

#include <gtest/gtest.h>

#include "ThreadStartWait.h"

#if defined(_WIN32)

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <thread>

using namespace GameEngine;

namespace
{

using Clock = std::chrono::steady_clock;

// How long the releasing thread holds the late thread suspended.
constexpr std::chrono::milliseconds kReleaseDelay{200};
// The bound of the waits below that must return before it.
constexpr std::chrono::seconds kLongBound{10};
// Far below kLongBound: a wait that ignores the mark waits for the bound.
constexpr std::chrono::seconds kPromptReturn{5};
// The bound of the wait that must reach it.
constexpr std::chrono::milliseconds kShortBound{200};
// Longer than a tick of the coarse system clock (15.6 ms), so the mark comes after the earlier thread's creation.
constexpr std::chrono::milliseconds kPastOneClockTick{50};

DWORD WINAPI DoNothing(LPVOID)
{
    return 0;
}

// Resumes `thread` after kReleaseDelay and stores the time just before the resume.
void ReleaseLater(HANDLE thread, std::atomic<Clock::rep>& resumedAt)
{
    std::this_thread::sleep_for(kReleaseDelay);
    resumedAt.store(Clock::now().time_since_epoch().count());
    ::ResumeThread(thread);
}

void ResumeAndClose(HANDLE thread)
{
    ::ResumeThread(thread);
    ::WaitForSingleObject(thread, INFINITE);
    ::CloseHandle(thread);
}

} // namespace

TEST(ThreadStartWait, ReturnsOnlyAfterAThreadCreatedSinceTheMarkRuns)
{
    const std::uint64_t mark = Platform::ThreadCreationClockNow();
    HANDLE late = ::CreateThread(nullptr, 0, DoNothing, nullptr, CREATE_SUSPENDED, nullptr);
    ASSERT_NE(late, nullptr);
    std::atomic<Clock::rep> resumedAt{0};
    std::thread releaser(ReleaseLater, late, std::ref(resumedAt));

    const Platform::ThreadStartWaitResult result = Platform::WaitForThreadsCreatedSince(mark, kLongBound);
    const Clock::rep returnedAt = Clock::now().time_since_epoch().count();

    releaser.join();
    ::WaitForSingleObject(late, INFINITE);
    ::CloseHandle(late);
    ASSERT_NE(resumedAt.load(), 0);
    EXPECT_GE(returnedAt, resumedAt.load()) << "the wait returned while a thread created after the mark had not run";
    EXPECT_GE(result.NotStartedAtFirstLook, 1u);
    EXPECT_EQ(result.NotStarted, 0u);
}

TEST(ThreadStartWait, IgnoresAThreadCreatedBeforeTheMark)
{
    HANDLE early = ::CreateThread(nullptr, 0, DoNothing, nullptr, CREATE_SUSPENDED, nullptr);
    ASSERT_NE(early, nullptr);
    std::this_thread::sleep_for(kPastOneClockTick);
    const std::uint64_t mark = Platform::ThreadCreationClockNow();

    const Clock::time_point start = Clock::now();
    const Platform::ThreadStartWaitResult result = Platform::WaitForThreadsCreatedSince(mark, kLongBound);
    const Clock::duration waited = Clock::now() - start;

    ResumeAndClose(early);
    EXPECT_LT(waited, kPromptReturn) << "the wait waited for a thread created before the mark";
    EXPECT_EQ(result.NotStarted, 0u);
}

// The device's warning names the threads that had not run at the bound: the count and their ids.
TEST(ThreadStartWait, NamesTheThreadThatHasNotRunWhenTheBoundPasses)
{
    const std::uint64_t mark = Platform::ThreadCreationClockNow();
    DWORD stuckId = 0;
    HANDLE stuck = ::CreateThread(nullptr, 0, DoNothing, nullptr, CREATE_SUSPENDED, &stuckId);
    ASSERT_NE(stuck, nullptr);

    const Platform::ThreadStartWaitResult result = Platform::WaitForThreadsCreatedSince(mark, kShortBound);

    ResumeAndClose(stuck);
    EXPECT_GE(result.Waited, kShortBound);
    EXPECT_GE(result.NotStarted, 1u);
    EXPECT_NE(std::find(result.NotStartedIds.begin(), result.NotStartedIds.end(), stuckId), result.NotStartedIds.end())
        << "the result does not name the thread that has not run";
}

#endif
