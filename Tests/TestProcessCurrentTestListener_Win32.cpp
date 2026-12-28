// Compiled into every Windows test executable that links GoogleTest and Logger (cmake/TestProcessFaultReport.cmake).
// Keeps the record of the tests that started, with their times (TestProcessCurrentTest.h), for the fault report of
// the process.
#if defined(GE_LOGGER_LINKED)

#include "TestProcessCurrentTest.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace
{
using GameEngine::TestUtils::CurrentTestRecord;
using GameEngine::TestUtils::StartedTest;

constexpr std::string_view kXmlOutputPrefix = "xml:";
constexpr std::wstring_view kMarkerSuffix = L".crash.txt";

// The marker file beside the XML file that `output` (the value of --gtest_output) names, or an empty path when it names
// no XML file: a folder, or a format other than XML. The test framework reads the value in the system code page, and so
// does the path's constructor.
std::filesystem::path MarkerPathFor(const std::string& output)
{
    if (!output.starts_with(kXmlOutputPrefix))
        return {};
    const std::filesystem::path xml(output.substr(kXmlOutputPrefix.size()));
    if (!xml.has_filename())
        return {};
    std::error_code error;
    std::filesystem::path marker = std::filesystem::absolute(xml, error);
    if (error)
        return {};
    return marker += kMarkerSuffix;
}

// The NT form of the absolute path `path`: "\??\C:\..." for a drive, "\??\UNC\server\share\..." for a share. The fault
// report opens it with NtCreateFile, which does not convert a path on the heap.
std::wstring NtPathOf(const std::filesystem::path& path)
{
    constexpr std::wstring_view kNtPrefix = L"\\??\\";
    constexpr std::wstring_view kLocalDevicePrefix = L"\\\\?\\";
    constexpr std::wstring_view kSharePrefix = L"\\\\";
    const std::wstring text = path.lexically_normal().native();
    if (text.starts_with(kLocalDevicePrefix))
        return std::wstring(kNtPrefix) + text.substr(kLocalDevicePrefix.size());
    if (text.starts_with(kSharePrefix))
        return std::wstring(kNtPrefix) + L"UNC\\" + text.substr(kSharePrefix.size());
    return std::wstring(kNtPrefix) + text;
}

void CopyFullName(const ::testing::TestInfo& info, StartedTest& entry)
{
    const std::string_view suite = info.test_suite_name();
    const std::string_view name = info.name();
    const std::size_t capacity = sizeof(entry.FullName) - 1;
    std::size_t length = std::min(suite.size(), capacity);
    std::memcpy(entry.FullName, suite.data(), length);
    if (length < capacity)
        entry.FullName[length++] = '.';
    const std::size_t nameLength = std::min(name.size(), capacity - length);
    std::memcpy(entry.FullName + length, name.data(), nameLength);
    entry.FullName[length + nameLength] = '\0';
}

class CurrentTestListener final : public ::testing::EmptyTestEventListener
{
  public:
    void OnTestProgramStart(const ::testing::UnitTest&) override
    {
        const std::filesystem::path marker = MarkerPathFor(GTEST_FLAG_GET(output));
        if (marker.empty())
            return;
        // Never destroyed: a fault during static destruction still reads it.
        const auto* path = new std::wstring(NtPathOf(marker));
        GameEngine::TestUtils::CurrentTest().MarkerPath.store(path->c_str());
    }

    void OnTestStart(const ::testing::TestInfo& info) override
    {
        CurrentTestRecord& record = GameEngine::TestUtils::CurrentTest();
        const std::uint32_t started = record.Started.load();
        StartedTest& entry = record.Entries[started % CurrentTestRecord::kEntryCount];
        CopyFullName(info, entry);
        entry.StartTime = GameEngine::TestUtils::SystemTimeNow();
        entry.EndTime.store(0);
        entry.Thread = ::GetCurrentThreadId();
        record.Started.store(started + 1);
    }

    void OnTestEnd(const ::testing::TestInfo& info) override
    {
        CurrentTestRecord& record = GameEngine::TestUtils::CurrentTest();
        const std::uint32_t started = record.Started.load();
        if (started == 0)
            return;
        record.Entries[(started - 1) % CurrentTestRecord::kEntryCount].EndTime.store(
            GameEngine::TestUtils::SystemTimeNow());
        if (info.result() != nullptr && info.result()->Failed())
            record.Failed.fetch_add(1);
        record.Ended.fetch_add(1);
    }
};

// The test framework owns the listener and deletes it after the last test.
bool AppendCurrentTestListener()
{
    ::testing::UnitTest::GetInstance()->listeners().Append(new CurrentTestListener());
    GameEngine::TestUtils::CurrentTest().HasListener.store(true);
    return true;
}

[[maybe_unused]] const bool kCurrentTestListenerAppended = AppendCurrentTestListener();
} // namespace

#endif // defined(GE_LOGGER_LINKED)
