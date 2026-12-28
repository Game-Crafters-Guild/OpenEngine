#pragma once

// A wait for the threads of this process that were created after a point in time: a device waits with it before
// its destruction, so that no thread that a graphics driver created during the device's lifetime runs first after
// the destruction. Header-only, so that the renderer's standalone test programs need no Platform objects.

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
// tlhelp32.h needs windows.h first.
#  include <tlhelp32.h>
#endif

namespace GameEngine::Platform
{

/// What WaitForThreadsCreatedSince found. A thread has started when the system has scheduled it: it has used
/// cycles, or it has ended. That is a proxy: the loader runs code in a new thread before the thread's start routine.
struct ThreadStartWaitResult
{
    static constexpr std::size_t kIdCount = 4;

    /// The live threads of this process created at or after the mark, at the first look.
    std::uint32_t CreatedSinceMark = 0;
    /// Of those, the threads that had not started at the first look.
    std::uint32_t NotStartedAtFirstLook = 0;
    /// The threads that had not started when the wait returned: above 0 only when the bound passed.
    std::uint32_t NotStarted = 0;
    /// The ids of the first kIdCount threads that NotStarted counts; the other entries are 0.
    std::array<std::uint32_t, kIdCount> NotStartedIds{};
    std::chrono::milliseconds Waited{0};
};

#if defined(_WIN32)

namespace ThreadStartWaitDetail
{

// A thread created suspended reads 0 to about 20,000 cycles; a thread that has run reads over 400,000
// (QueryThreadCycleTime on a thread created suspended and on a thread released to run).
inline constexpr ULONG64 kStartedCycles = 100000;
inline constexpr DWORD kPollMilliseconds = 1;

inline std::uint64_t ToClock(const FILETIME& time)
{
    return (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

struct Census
{
    std::uint32_t CreatedSinceMark = 0;
    std::uint32_t NotStarted = 0;
    std::array<std::uint32_t, ThreadStartWaitResult::kIdCount> NotStartedIds{};
};

// One pass over the live threads of this process that were created at or after `mark`.
inline Census TakeCensus(std::uint64_t mark)
{
    Census census;
    HANDLE snapshot = ::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return census;
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    const DWORD processId = ::GetCurrentProcessId();
    for (BOOL more = ::Thread32First(snapshot, &entry); more; more = ::Thread32Next(snapshot, &entry))
    {
        if (entry.th32OwnerProcessID != processId)
            continue;
        HANDLE thread = ::OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
        if (thread == nullptr)
            continue;
        FILETIME created{}, exited{}, kernel{}, user{};
        ULONG64 cycles = 0;
        if (::GetThreadTimes(thread, &created, &exited, &kernel, &user) && ToClock(created) >= mark)
        {
            ++census.CreatedSinceMark;
            const bool ended = ToClock(exited) != 0;
            const bool scheduled = ::QueryThreadCycleTime(thread, &cycles) && cycles >= kStartedCycles;
            if (!ended && !scheduled)
            {
                if (census.NotStarted < census.NotStartedIds.size())
                    census.NotStartedIds[census.NotStarted] = entry.th32ThreadID;
                ++census.NotStarted;
            }
        }
        ::CloseHandle(thread);
    }
    ::CloseHandle(snapshot);
    return census;
}

} // namespace ThreadStartWaitDetail

/// The current time on the clock that WaitForThreadsCreatedSince compares thread creation times with.
inline std::uint64_t ThreadCreationClockNow()
{
    FILETIME now{};
    // The coarse clock: it is never ahead of a thread creation time that comes later, also when the system
    // stamps creation with the coarse clock.
    ::GetSystemTimeAsFileTime(&now);
    return ThreadStartWaitDetail::ToClock(now);
}

/// Returns when every live thread of this process created at or after `mark` (a ThreadCreationClockNow value)
/// has started, or when `bound` passes. Windows only; elsewhere it returns at once with every count 0.
inline ThreadStartWaitResult WaitForThreadsCreatedSince(std::uint64_t mark, std::chrono::milliseconds bound)
{
    using Clock = std::chrono::steady_clock;
    const Clock::time_point start = Clock::now();
    ThreadStartWaitDetail::Census census = ThreadStartWaitDetail::TakeCensus(mark);
    ThreadStartWaitResult result;
    result.CreatedSinceMark = census.CreatedSinceMark;
    result.NotStartedAtFirstLook = census.NotStarted;
    while (census.NotStarted > 0 && Clock::now() - start < bound)
    {
        ::Sleep(ThreadStartWaitDetail::kPollMilliseconds);
        census = ThreadStartWaitDetail::TakeCensus(mark);
    }
    result.NotStarted = census.NotStarted;
    result.NotStartedIds = census.NotStartedIds;
    result.Waited = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - start);
    return result;
}

#else

inline std::uint64_t ThreadCreationClockNow()
{
    return 0;
}

inline ThreadStartWaitResult WaitForThreadsCreatedSince(std::uint64_t, std::chrono::milliseconds)
{
    return {};
}

#endif

} // namespace GameEngine::Platform
