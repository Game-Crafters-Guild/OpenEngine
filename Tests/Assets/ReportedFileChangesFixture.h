// The fixture of the tests that report file changes to a FileWatcher as a platform does, without a watch thread.
#pragma once

#include "FileWatcher/ChangeRecords.h"
#include "FileWatcher/FileWatcher.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine
{

// The events as sorted "Type path" lines relative to `root`; a rename also names its old path.
inline std::vector<std::string> DescribeEvents(const std::vector<FileChangeEvent>& events,
                                               const std::filesystem::path& root)
{
    std::vector<std::string> lines;
    for (const FileChangeEvent& event : events)
    {
        static const char* const kTypeNames[] = {"Created", "Modified", "Deleted", "Renamed"};
        std::string line = std::string(kTypeNames[static_cast<int>(event.Type)]) + " ";
        if (!event.OldPath.empty())
            line += event.OldPath.lexically_relative(root).generic_string() + " -> ";
        line += event.Path.lexically_relative(root).generic_string();
        lines.push_back(std::move(line));
    }
    std::sort(lines.begin(), lines.end());
    return lines;
}

// A platform can lose change events: on Windows the notification buffer
// overflows and the request fails with ERROR_NOTIFY_ENUM_DIR or completes with
// no records. The watcher answers with a rescan of its tree that reports what
// changed as ordinary events. The fixture plays the backend's part on the
// calling thread (it reports some changes, loses others, then signals the
// loss), so the reaction is tested on every platform, without a watch thread.
class FileWatcherLostEventsTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Root = TestUtils::MakeUniqueTempDirectory("ge_fw_lost");
        ASSERT_TRUE(std::filesystem::create_directories(m_Root / "sub"));
        // What StartWatching sets, without starting the watch thread.
        m_Watcher.m_WatchDirectory = m_Root;
        m_Watcher.m_NormalizedWatchBase = m_Root.lexically_normal();
        m_Watcher.m_Recursive = true;
        m_Watcher.SetCallback([this](const FileChangeEvent& event) { m_Events.push_back(event); });
    }

    void TearDown() override
    {
        std::error_code ec;
        // A test that stops early can leave a directory unreadable, which
        // remove_all cannot clear.
        std::filesystem::permissions(m_Root / "sub", std::filesystem::perms::owner_all, ec);
        std::filesystem::remove_all(m_Root, ec);
    }

    void Write(const char* name, const char* text)
    {
        std::ofstream(m_Root / name, std::ios::binary | std::ios::trunc) << text;
    }

    // A rewrite moves the timestamp a second on, so the scan sees it whatever
    // the filesystem's timestamp resolution.
    void Rewrite(const char* name, const char* text)
    {
        const std::filesystem::path path = m_Root / name;
        const auto before = std::filesystem::last_write_time(path);
        Write(name, text);
        std::filesystem::last_write_time(path, before + std::chrono::seconds(1));
    }

    void Remove(const char* name) { std::filesystem::remove(m_Root / name); }

    void Rename(const char* from, const char* to) { std::filesystem::rename(m_Root / from, m_Root / to); }

    void SetReadable(const char* directory, bool readable)
    {
        std::filesystem::permissions(m_Root / directory, readable ? std::filesystem::perms::owner_all
                                                                  : std::filesystem::perms::none);
    }

    bool CanList(const char* directory) const
    {
        std::error_code ec;
        std::filesystem::directory_iterator listing(m_Root / directory, ec);
        return !ec;
    }

    void WatchWithoutSubfolders() { m_Watcher.m_Recursive = false; }

    void Snapshot() { m_Watcher.SnapshotWatchedFiles(); }

    // One tick of the polling backend, on the calling thread.
    void Poll() { m_Watcher.PollOnce(); }

    size_t SnapshotFileCount() const { return m_Watcher.m_PolledFiles.size(); }

    // A change the platform reported, handed on the way the Windows backend does.
    void Report(FileChangeType type, const char* name, const char* oldName = nullptr)
    {
        FileChangeEvent event;
        event.Path = m_Root / name;
        if (oldName != nullptr)
            event.OldPath = m_Root / oldName;
        event.Type = type;
        event.Timestamp = std::filesystem::file_time_type::clock::now();
        m_Watcher.NotifyReportedChange(event);
    }

    // The records of one request, as the Windows backend hands them on.
    void Request(const std::vector<std::pair<ChangeRecordAction, const char*>>& actions)
    {
        std::vector<ChangeRecord> records;
        for (const auto& [action, name] : actions)
            records.push_back({action, m_Root / name});
        const auto isWatched = [this](const std::filesystem::path& path) { return m_Watcher.ShouldWatchFile(path); };
        for (const FileChangeEvent& event : EventsOfRecords(records, isWatched))
            m_Watcher.NotifyReportedChange(event);
    }

    void LoseEvents() { m_Watcher.RescanAfterLostEvents(); }

    // What the Windows watch loop does when its wait times out with no change
    // record: a quiet span ended.
    void QuietSpanEnds() { m_Watcher.RetryOwedLostEventsRescan(); }

    // A quiet span that ends one poll interval after the last walk for an owed rescan.
    void QuietSpanEndsAPollIntervalLater()
    {
        m_Watcher.m_LastOwedRescanWalk -= std::chrono::milliseconds(m_Watcher.m_PollingInterval);
        m_Watcher.RetryOwedLostEventsRescan();
    }

    // The state a rescan whose walk has just failed leaves, without a walk that fails.
    void OweARescanThatJustWalked()
    {
        m_Watcher.m_LostEventsRescanOwed = true;
        m_Watcher.m_LastOwedRescanWalk = std::chrono::steady_clock::now();
    }

    bool RescanOwed() const { return m_Watcher.m_LostEventsRescanOwed; }

    void PutTheSnapshotOnAnotherVolume() { ++m_Watcher.m_TreeVolume; }

#ifdef PLATFORM_MACOS
    // The wait of the notice loop, on the calling thread. Returns false on a stop.
    bool WaitForNotice() { return m_Watcher.WaitForNotice(); }

    // A notice for one file, queued as the FSEvents callback queues it. Any thread.
    void Notice(const char* name)
    {
        m_Watcher.QueueChangeNotice(FileWatcher::ChangeNotice{m_Root / name, FileWatcher::NoticeScope::FileFolder});
    }
#endif

    // Walks the tree with a visitor that requests a stop at its first visit, as a
    // stop from another thread in the middle of a walk. Returns what the walk returns.
    bool WalkThatStopsAtItsFirstVisit(int& visits)
    {
        return m_Watcher.ForEachWatchedFile(
            [this, &visits](const std::filesystem::path&, std::filesystem::file_time_type) {
                ++visits;
                m_Watcher.RequestStop();
            });
    }

    // A Deleted is held before it fires, in case the path comes back. Waits out the hold, and a
    // margin past it so the event is due when the dispatch runs.
    void FireHeldEvents()
    {
        constexpr auto kPastTheHold = std::chrono::milliseconds(50);
        std::this_thread::sleep_for(FileWatcher::kDeletedEventHold + kPastTheHold);
        m_Watcher.ProcessReadyDebouncedEvents();
    }

    std::chrono::steady_clock::time_point StartOfHold(const char* name) const
    {
        return m_Watcher.m_PendingDeletedEvents.at(m_Root / name).Deadline - FileWatcher::kDeletedEventHold;
    }

    std::chrono::steady_clock::time_point TimeOfLastEvent(const char* name) const
    {
        return m_Watcher.m_LastEventTimes.at(m_Root / name);
    }

    std::vector<std::string> Heard() const { return DescribeEvents(m_Events, m_Root); }

    bool HasPendingDeadline() const
    {
        return m_Watcher.NextDebounceDeadline() != std::chrono::steady_clock::time_point::max();
    }

    std::filesystem::path m_Root;
    FileWatcher m_Watcher;
    std::vector<FileChangeEvent> m_Events;
};

} // namespace GameEngine
