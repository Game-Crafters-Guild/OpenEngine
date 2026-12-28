#pragma once

#include "FileSystem/FileIdentity.h"
#include "Types/FunctionRef.h"
#include "Types/Types.h"
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef PLATFORM_WINDOWS
struct _OVERLAPPED;
#endif

namespace GameEngine
{
#ifndef PLATFORM_WINDOWS
class DirectoryTreeWalk;
#endif

/**
 * @brief File change event types
 */
enum class FileChangeType
{
    Created,
    Modified,
    Deleted,
    Renamed
};

/**
 * @brief File change event data
 */
struct FileChangeEvent
{
    std::filesystem::path Path;
    std::filesystem::path OldPath; // For rename events
    FileChangeType Type;
    std::filesystem::file_time_type Timestamp;
};

/**
 * @brief Callback function for file change events
 */
using FileChangeCallback = Function<void(const FileChangeEvent&)>;

/**
 * @brief Cross-platform file system watcher.
 *
 * Each file under a directory that is created or deleted has an event of its own, on every
 * platform; the directory itself can have one too. A directory renamed can arrive as one event
 * for the directory or as per-file events. After the platform loses change events, the lost changes
 * arrive later as ordinary per-file events from a rescan, with no event of their own for the loss.
 * A change can occasionally be heard twice.
 *
 * A file is reported Deleted only when the watcher looked at its path and no file was there, after a scan that
 * could read its folder. In each other case the watcher does not know, and it reports nothing: a root that is gone
 * or not mounted, a folder that cannot be read, a link that points to nothing. The next scan looks again.
 */
class FileWatcher
{
  public:
    FileWatcher();
    ~FileWatcher();

    /**
     * @brief Start watching a directory
     */
    bool StartWatching(const std::filesystem::path& directory, bool recursive = true);

    /**
     * @brief Stop watching and join the watch thread.
     * The change callback runs on that thread, so it must not call this or
     * wait on a thread that is calling this.
     */
    void StopWatching();

    /**
     * @brief Ask the watch thread to exit, without waiting for it.
     * Safe from any thread, including the change callback on the watch thread.
     * The thread still has to be joined by StopWatching from another thread.
     */
    void RequestStop();

    /**
     * @brief Check if currently watching
     */
    bool IsWatching() const
    {
        return m_WatchThread.joinable();
    }

    /**
     * @brief True from StartWatching until the watch thread returns.
     * Once it is false, StopWatching joins without waiting.
     */
    bool IsThreadRunning() const
    {
        return m_Watching.load();
    }

    /**
     * @brief Set callback for file change events.
     * Call only while not watching: the watch thread reads the callback with
     * no lock, so replacing it while that thread runs is a data race. To stop
     * deliveries, call StopWatching instead of clearing the callback.
     */
    void SetCallback(FileChangeCallback callback)
    {
        m_Callback = std::move(callback);
    }

    /**
     * @brief Add file extension filter (only watch these extensions)
     */
    void AddExtensionFilter(const String& extension);

    /**
     * @brief Clear extension filters (watch all files)
     */
    void ClearExtensionFilters();

    /**
     * @brief Set polling interval in milliseconds (for polling-based watching)
     */
    void SetPollingInterval(uint32 intervalMs)
    {
        m_PollingInterval = intervalMs;
    }

  private:
    // The snapshot key. Outside Windows it is the path's native text, so a poll finds an entry by the walk's
    // text and makes no std::filesystem::path (libstdc++ allocates in each one). On Windows it is the path.
#ifdef PLATFORM_WINDOWS
    using PolledFileKey = std::filesystem::path;
#else
    using PolledFileKey = std::string;
#endif
    struct PolledFile;
    struct AppearedFile;
    struct PendingDeletedEvent;

    /**
     * @brief Platform-specific watching implementation
     */
    void WatchingThread();

    /**
     * @brief Check the name rules and the excluded-directory rules for a path that the platform reported
     */
    bool ShouldWatchFile(const std::filesystem::path& path) const;

    /**
     * @brief Check if directory should be excluded from watching (obj/, bin/, etc.)
     */
    bool ShouldExcludeDirectory(const std::filesystem::path& path) const;

    /**
     * @brief Notify callback of file change
     */
    void NotifyFileChange(const FileChangeEvent& event);

#ifdef PLATFORM_WINDOWS
    /**
     * @brief Windows-specific watching using ReadDirectoryChangesW
     */
    void WatchWindows();

    /**
     * @brief Arm the next ReadDirectoryChangesW request on the watched directory.
     * @return ERROR_SUCCESS when a request is pending, otherwise the reason there is none.
     */
    uint32 IssueDirectoryRead(void* directory, _OVERLAPPED& overlapped, std::vector<uint8>& buffer);

    /**
     * @brief Process Windows file change notifications
     */
    void ProcessWindowsFileChanges(uint8* buffer, uint32 bufferSize);
#endif

    /**
     * @brief Polling-based watching for other platforms
     */
    void WatchPolling();

    /**
     * @brief Record every watched file in the snapshot the next scan diffs against.
     */
    void SnapshotWatchedFiles();

    /**
     * @brief Notify a change the platform reported itself, after recording it in the
     * snapshot, so a later rescan reports only the changes whose events were lost.
     * A Created file that a held Deleted waits for is reported as Renamed. A folder that is
     * created or deleted is reported with each file in it, and so is a renamed one whose new
     * path is gone again.
     */
    void NotifyReportedChange(FileChangeEvent event);

    /**
     * @brief Move the snapshot entries of the files under a renamed directory to its
     * new path.
     * @return The moved files, relative to the directory.
     */
    std::vector<std::filesystem::path> MoveSnapshotEntriesUnder(const std::filesystem::path& oldDirectory,
                                                                const std::filesystem::path& newDirectory);

    /**
     * @brief Drop the snapshot entries of the files under a deleted folder, and hold a Deleted event for each file.
     */
    void HoldDeletedEventsUnder(const FileChangeEvent& deletedFolder);

    /**
     * @brief Read a folder that was created or renamed, and report each file in it that subscribers did not hear of.
     * A walk that fails leaves a rescan owed to RetryOwedLostEventsRescan.
     */
    void ReportFilesOfNewFolder(const FileChangeEvent& folder);

    /**
     * @brief React to the platform reporting that change events were lost (its
     * notification buffer overflowed): rescan the tree against the snapshot and report
     * every difference as an ordinary Created / Modified / Deleted / Renamed event, so
     * subscribers see the lost changes the way they see any other. A walk that
     * fails leaves the rescan owed to RetryOwedLostEventsRescan.
     */
    void RescanAfterLostEvents();

    /**
     * @brief PollOnce for a caller that is not on the poll timer. A walk that fails leaves
     * a rescan owed to RetryOwedLostEventsRescan.
     */
    void ScanWholeTree();

    /**
     * @brief Ask for one more rescan, one poll interval from now (RetryOwedLostEventsRescan).
     */
    void OweRescan();

    /**
     * @brief Walk again for a rescan that is owed (m_LostEventsRescanOwed), if one is
     * and the last walk for it is at least one poll interval old. The Windows loop
     * and the notice loop wait until that walk is due and call it, until a walk
     * succeeds. The polling backend does not call it: its next poll reads the whole tree.
     */
    void RetryOwedLostEventsRescan();

    /**
     * @brief Check the name rules of a watched file: the engine's own files, build
     *        artifacts, hidden files and the extension filters.
     */
    bool IsWatchedFileName(std::string_view fileName) const;

    /**
     * @brief Visits every regular file under the watch directory that passes
     *        the extension and excluded-directory filters, with its last write time.
     * @return false when the watcher was asked to stop before the walk finished.
     */
    bool ForEachWatchedFile(FunctionRef<void(const PolledFileKey&, std::filesystem::file_time_type)> visit);

    /**
     * @brief Visit each watched file in one folder under the root (the root when empty),
     * and in its subfolders when wholeSubtree. A folder that does not exist has no files.
     */
    bool ForEachWatchedFileUnder(const std::filesystem::path& folder, bool wholeSubtree,
                                 FunctionRef<void(const PolledFileKey&, std::filesystem::file_time_type)> visit);

    /**
     * @brief One polling scan: diffs the tree against the previous scan and
     *        reports Created / Modified / Deleted / Renamed.
     */
    void PollOnce();

    /**
     * @brief Start a new scan: nothing of the last one is left.
     */
    void BeginScan();

    /**
     * @brief Record a file that no subscriber heard of, for ReportAppearedFiles.
     */
    void RecordAppearedFile(const PolledFileKey& path, std::filesystem::file_time_type lastWrite);

    /**
     * @brief Compare one file that the scan found with the snapshot. Record a change
     *        for ReportScanChanges and change no snapshot entry.
     */
    void RecordScannedFile(const PolledFileKey& path, std::filesystem::file_time_type lastWrite);

    /**
     * @brief Report the changes of a complete scan and apply them to the snapshot.
     * With inScanFoldersOnly, a snapshot file outside m_ScanFolders is not gone: the scan did not read it.
     */
    void ReportScanChanges(bool inScanFoldersOnly);

    /**
     * @brief The parts of ReportScanChanges: the files with another write time, the files that this scan
     * missed, and the files at a new path, which can be a held Deleted's file.
     */
    void ReportModifiedFiles();
    void ReportGoneFiles(bool inScanFoldersOnly);
    void ReportAppearedFiles();

    /**
     * @brief The file of the current scan that is `file` after a move from `oldPath`, or null.
     */
    AppearedFile* FindNewPathOf(const PolledFileKey& oldPath, const PolledFile& file);

    /**
     * @brief Report that the file at `oldPath` is now at the path of `moved`.
     */
    void ReportMove(const std::filesystem::path& oldPath, AppearedFile& moved);

    /**
     * @brief Hold a Deleted event until it is certain (see PendingDeletedEvent). `file` is what
     * the snapshot held for the path.
     */
    void HoldDeletedEvent(const FileChangeEvent& event, const PolledFile& file);

    /**
     * @brief End the held Deleted of the file that is now at `newPath`, and return its old path.
     */
    std::optional<std::filesystem::path> TakeHeldDeletedOf(const std::filesystem::path& newPath,
                                                           const PolledFile& file);

    /**
     * @brief Whether the watcher has looked for a new path of the file of a held Deleted, or has tried often enough.
     */
    bool IsNewPathRuledOut(const PendingDeletedEvent& held) const;

    /**
     * @brief Take the held Deleted events that are due and certain. A file that is not certainly deleted goes back
     *        into the snapshot, and one more scan looks at it again.
     */
    std::vector<FileChangeEvent> TakeCertainDeletes();

    /**
     * @brief Whether the root is there and is the folder that was scanned. The folder of a volume that is not
     *        mounted is empty and is on another volume.
     */
    bool IsWatchedTreeThere();

    /**
     * @brief Read the whole tree once when a held Deleted is due and its file can have a new path
     * in a folder that no scan has read since.
     */
    void LookForNewPathsOfDueDeletes();

    /**
     * @brief Sleep until the next poll is due, the watcher is stopping, or the
     * platform signals that something under the watch root changed.
     * Also wakes at each pending debounce deadline to fire ProcessReadyDebouncedEvents.
     */
    void WaitForNextPoll();

    /**
     * @brief The earliest deadline of a pending debounced or held event, or
     * time_point::max() when none is pending.
     */
    std::chrono::steady_clock::time_point NextDebounceDeadline() const;

    /**
     * @brief Count the watch loop's waits for tests (GE_DEBUG_INSTRUMENTATION only).
     * A wake with no signal, before periodicDue and before every pending
     * deadline is a wake with nothing due. Call it before the pending events fire.
     */
    void NoteWaitStarted();
    void NoteWaitEnded(bool signalled, std::chrono::steady_clock::time_point periodicDue);

#ifndef PLATFORM_WINDOWS
    /**
     * @brief What a platform notice asks the watcher to read.
     */
    enum class NoticeScope : uint8
    {
        FileFolder, ///< The folder that holds the named file.
        Folder,     ///< The named folder, without its subfolders.
        Subtree,    ///< The named folder and everything under it.
    };

    struct ChangeNotice
    {
        std::filesystem::path Path;
        NoticeScope Scope = NoticeScope::FileFolder;
    };

    /**
     * @brief The folders that one scan reads. A Subtree folder holds no other folder of the list.
     */
    struct ScanFolder
    {
        // Under the watch root, with '/' between names; empty for the root.
        std::filesystem::path Relative;
        // m_WatchDirectory / Relative, spelled as the snapshot spells its paths.
        std::filesystem::path Absolute;
        bool WholeSubtree = false;
    };

    /**
     * @brief Queue a change that the platform named, and wake the watch loop. Any thread.
     */
    void QueueChangeNotice(ChangeNotice notice);

    /**
     * @brief Queue a notice that the platform lost changes: the next scan walks the whole tree. Any thread.
     */
    void QueueLostChanges();

    /**
     * @brief Watch loop for a platform whose notices name each change: no timed walk.
     */
    void WatchNotices();

    /**
     * @brief Sleep until a notice arrives or the watcher stops. Wakes on time only while
     * debounced events or an owed rescan wait. False when the watcher stops.
     */
    bool WaitForNotice();

    /**
     * @brief Read the folders that the queued notices name, and report what changed in them.
     */
    void ScanNoticedChanges();

    /**
     * @brief Put the folder that one notice names into m_ScanFolders. False when the
     * notice names a path that is not under the watch root.
     */
    bool AddNoticedFolder(const ChangeNotice& notice);

    /**
     * @brief Remove the folders of m_ScanFolders that a Subtree folder of the list already covers.
     */
    void MergeScanFolders();

    /**
     * @brief Diff the folders of m_ScanFolders against the snapshot and report the changes.
     */
    void ScanFolders();

    /**
     * @brief Whether a snapshot path is in a folder that the current scan reads.
     */
    bool IsInScanFolders(std::string_view text) const;
#endif

    /**
     * @brief Log a missing or returned watch root once per change. True when the root exists.
     */
    bool CheckWatchRootPresent();

#ifdef PLATFORM_MACOS
    /**
     * @brief Start/stop the FSEvents stream that queues a ChangeNotice for each change.
     * False when the stream does not start or the volume is not local: FSEvents
     * does not report a change that another computer makes on a network volume.
     */
    bool StartChangeSignal();
    void StopChangeSignal();

    /**
     * @brief Queue the notices of one FSEvents callback (paths and FSEventStreamEventFlags).
     */
    void QueueChangeSignal(size_t count, const char* const* paths, const uint32* flags);
#endif

    /**
     * @brief Debounced file change notification.
     * Modified events within the debounce window are deferred; other types fire immediately.
     */
    void NotifyFileChangeDebounced(const FileChangeEvent& event);

    /**
     * @brief Fire any pending debounced events whose deadline has elapsed.
     * Called from the watcher thread's loop so no separate debounce thread is needed.
     */
    void ProcessReadyDebouncedEvents();

  private:
    std::filesystem::path m_WatchDirectory;
    // Pre-computed normalized absolute watch root (set once in StartWatching, read-only after).
    std::filesystem::path m_NormalizedWatchBase;
    bool m_Recursive;
    // Set by StartWatching before the thread starts; the thread clears it as it returns.
    std::atomic<bool> m_Watching;
    std::atomic<bool> m_ShouldStop;
    std::thread m_WatchThread;
    FileChangeCallback m_Callback;
    Vector<String> m_ExtensionFilters;
    uint32 m_PollingInterval; // milliseconds
    mutable std::mutex m_Mutex;

    // Wake channel from a platform change signal to the polling loop's sleep.
    // The flag is the state; the condition variable only avoids a spin.
    std::mutex m_WakeMutex;
    std::condition_variable m_WakeCv;
    bool m_WakeRequested = false;
#ifdef PLATFORM_WINDOWS
    // Manual-reset event HANDLE that RequestStop sets, so the Windows loop's
    // wait ends at once. Held opaquely so this header stays free of windows.h.
    void* m_StopEvent = nullptr;
#endif
#if GE_DEBUG_INSTRUMENTATION
    // Watch-loop waits started, and wakes that found nothing due. Tests only.
    std::atomic<uint32> m_WaitsStarted{0};
    std::atomic<uint32> m_WakesWithNothingDue{0};
#endif
#ifdef PLATFORM_MACOS
    // FSEventStreamRef / dispatch_queue_t, held opaquely so this header stays
    // free of CoreServices and libdispatch.
    void* m_ChangeSignalStream = nullptr;
    void* m_ChangeSignalQueue = nullptr;
#endif
#ifndef PLATFORM_WINDOWS
    // Notices that the platform queued for the next scan. Guarded by m_WakeMutex.
    std::vector<ChangeNotice> m_QueuedNotices;
    bool m_QueuedLostChanges = false;
    // The watch root as the platform spells the paths of its notices (symbolic links resolved).
    std::filesystem::path m_NoticeRoot;
    // Watcher thread only: the notices taken from the queue, and the folders that the scan reads.
    std::vector<ChangeNotice> m_TakenNotices;
    std::vector<ScanFolder> m_ScanFolders;
#endif
    // Directories that the walks opened. Read by tests.
    std::atomic<uint64> m_DirectoriesOpened{0};

    // Snapshot of the watched tree: what the last scan, or the last event the
    // platform reported, saw for each watched file. The polling backend diffs
    // every scan against it. The Windows backend keeps it current from the
    // events it reports, an event for a directory moving or dropping the entries
    // of the files under it, and diffs a rescan against it when the platform
    // says events were lost. The identity pairs a path that vanished with one that
    // appears in the same scan, or in a later one while its Deleted is held, into
    // a single Renamed event. It is read when a path is first seen and again when
    // its timestamp changes, because a safe-save replaces the file behind the path
    // and with it the identity. Watcher thread only.
    struct PolledFile
    {
        std::filesystem::file_time_type LastWrite;
        FileIdentity Identity;
        // The number of the last scan that found the file. 0 when only the first snapshot or an event did.
        uint64 LastScan;

        // Whether a file at another path is this file after a move. An inode is not unique over time: ext4 and
        // xfs hand a deleted file's inode to the next file created. rename() keeps the write time and a new file
        // has a new one, so the time is part of the match. A file that was moved and then written is no match.
        bool IsMovedTo(const PolledFile& other) const
        {
            return Identity.Valid && Identity == other.Identity && LastWrite == other.LastWrite;
        }
    };
    using PolledFileMap = FastHashMap<PolledFileKey, PolledFile>;
    PolledFileMap m_PolledFiles;

    // The state of one scan, kept from scan to scan so that a scan of a tree
    // that did not change allocates nothing. Watcher thread only.
    struct ModifiedFile
    {
        // The snapshot entry. It stays valid until the snapshot gets or loses an entry.
        PolledFileMap::value_type* Entry;
        PolledFile Scanned;
    };
    struct AppearedFile
    {
        PolledFileKey Path;
        PolledFile Scanned;
        bool IsRenameTarget;
    };
    uint64 m_ScanNumber = 0;
    // The number of the last scan that read the whole tree.
    uint64 m_LastWholeScan = 0;
    std::vector<ModifiedFile> m_ScanModified;
    // Files that are not in the snapshot, in walk order. Their Created events wait
    // until the scan is complete: a file with the identity of a file that went in
    // this scan, or that a held Deleted waits for, is that file's new name, not a new file.
    std::vector<AppearedFile> m_ScanAppeared;
    FastHashMap<FileIdentity, size_t> m_ScanAppearedByIdentity;
#ifndef PLATFORM_WINDOWS
    std::unique_ptr<DirectoryTreeWalk> m_Walk;
    // The relative path that the excluded-directory rules read.
    String m_ExclusionScratch;
#endif
    // The volume of the root when it last had an entry.
    uint64 m_TreeVolume = 0;
    // Whether the watch root was absent on the previous poll, so its going and
    // coming back are each logged once instead of every poll. A missing root is
    // a state (an asset mount mid-restage), not an error. Watcher thread only.
    bool m_WatchDirectoryMissing = false;
    // Whether a lost-events rescan's walk failed, or a file could not be checked, and no walk
    // has succeeded since: a change can still be unreported. Watcher thread only.
    bool m_LostEventsRescanOwed = false;
    // When an owed rescan last walked. A walk of a large tree takes
    // hundreds of milliseconds, so an owed rescan walks at most once per poll
    // interval. Watcher thread only.
    std::chrono::steady_clock::time_point m_LastOwedRescanWalk;

    // Debouncing and duplicate prevention. All accessed from watcher thread only.
    HashMap<std::filesystem::path, std::chrono::steady_clock::time_point> m_LastEventTimes;
    static constexpr std::chrono::milliseconds DEBOUNCE_DELAY{100}; // 100ms debounce
    HashMap<std::filesystem::path, std::chrono::steady_clock::time_point> m_PendingEvents;

    // A replace-rename (safe-save: write a temp file, rename it over the
    // target) reports the clobbered target as Deleted immediately before the
    // Renamed that gives it new content — often in a separate notification
    // batch, so it can't be detected by lookahead. Deleted events are held
    // briefly so the follow-up event can cancel them; only a Deleted that
    // survives the hold is a real deletion.
    // A move to another folder is seen the same way: the file goes from one folder before
    // it comes in the other. A new path with the file's identity ends the hold as a rename.
    // Folders are read one after the other, so the hold also waits for one scan of the
    // whole tree that started after the file was missed. While a folder cannot be read,
    // that scan fails, so the wait ends after kMaxScansOfAHold scans.
    struct PendingDeletedEvent
    {
        FileChangeEvent Event;
        // The file at the path before it went. A deleted folder has no identity.
        PolledFile File;
        // The scan that missed the file, or the last scan before the platform reported the deletion.
        uint64 MissedInScan;
        std::chrono::steady_clock::time_point Deadline;
        // The scans of the whole tree that started after the file was missed.
        uint32 ScansStarted = 0;
    };
    static constexpr std::chrono::milliseconds kDeletedEventHold{200};
    static constexpr uint32 kMaxScansOfAHold = 5;
    HashMap<std::filesystem::path, PendingDeletedEvent> m_PendingDeletedEvents;

    DISALLOW_COPY_AND_ASSIGN(FileWatcher);

    friend class FileWatcherExclusionTest;
    friend class FileWatcherLostEventsTest;
    friend class FileWatcherIdleTest;
    friend class FileWatcherNoticeTest;
};

} // namespace GameEngine
