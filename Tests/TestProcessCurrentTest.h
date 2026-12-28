#pragma once

// The tests that started in a Windows test process, with their times, from the listener of the test framework
// (TestProcessCurrentTestListener_Win32.cpp). The fault report (TestProcessFaultReport_Win32.cpp) reads the counts at the
// fault and the entries after it stops all other threads. The record has no lock: a stopped thread can hold a lock.

#include <atomic>
#include <cstdint>

namespace GameEngine::TestUtils
{

/// One test that started. The listener fills an entry before it publishes it; after that, only EndTime changes.
struct StartedTest
{
    /// "Suite.Name", cut to fit, with a null at the end.
    char FullName[256] = {};
    /// When the test started: system time in 100 ns units, as GetSystemTimePreciseAsFileTime gives it.
    std::int64_t StartTime = 0;
    /// When the test ended, in the units of StartTime; 0 while it runs.
    std::atomic<std::int64_t> EndTime{0};
    /// The system's id of the thread that runs the test.
    std::uint32_t Thread = 0;
};

struct CurrentTestRecord
{
    /// The ring of the last tests that started. The listener writes entry Started % kEntryCount, then increments
    /// Started, so the entries of the last kEntryCount - 1 tests are whole at all times.
    static constexpr std::uint32_t kEntryCount = 128;
    StartedTest Entries[kEntryCount];
    std::atomic<std::uint32_t> Started{0};
    std::atomic<std::uint32_t> Ended{0};
    std::atomic<std::uint32_t> Failed{0};
    /// True when the program has the listener: a program without the test framework has no record.
    std::atomic<bool> HasListener{false};
    /// The one-line file beside the XML record ("<xml>.crash.txt"), or null when the run names no XML file.
    std::atomic<const wchar_t*> MarkerPath{nullptr};
};

/// The record of the process. Constant-initialized: a fault before the first test, or during static destruction,
/// still reads it.
CurrentTestRecord& CurrentTest();

/// The system time now, in the units of StartedTest::StartTime.
std::int64_t SystemTimeNow();

} // namespace GameEngine::TestUtils
