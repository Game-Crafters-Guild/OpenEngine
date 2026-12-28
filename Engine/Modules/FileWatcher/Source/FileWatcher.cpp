#include "FileWatcher/FileWatcher.h"
#include "FileWatcher/ChangeRecords.h"
#include "FileSystem/FileSystem.h"
#include "Logger/Logger.h"
#include "Platform/Thread.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#ifdef PLATFORM_WINDOWS
#include <windows.h>
#else
#include "DirectoryTreeWalk.h"
#endif

#ifdef PLATFORM_MACOS
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <sys/mount.h>
#endif

namespace GameEngine
{

namespace
{
#ifdef PLATFORM_WINDOWS
// An owed rescan walks only after this long with no change record, so that the
// burst of changes that failed the last walk has landed.
constexpr std::chrono::milliseconds kOwedRescanQuietSpan{50};

// A Win32 wait timeout for the deadline, rounded up so that the rounding never ends the wait early.
DWORD MillisecondsUntil(std::chrono::steady_clock::time_point deadline)
{
    if (deadline == std::chrono::steady_clock::time_point::max())
        return INFINITE;
    const auto remaining = deadline - std::chrono::steady_clock::now();
    if (remaining <= std::chrono::steady_clock::duration::zero())
        return 0;
    const auto milliseconds = std::chrono::ceil<std::chrono::milliseconds>(remaining).count();
    return static_cast<DWORD>(std::min<long long>(milliseconds, INFINITE - 1));
}

// The default Win32 timer period, rounded up: a timed wait can end up to this long before its deadline.
constexpr std::chrono::milliseconds kWin32TimerTick{16};

// True when a timed wait ended before the deadline, but by no more than one timer tick.
bool EndedWithinATimerTick(std::chrono::steady_clock::time_point deadline)
{
    const auto remaining = deadline - std::chrono::steady_clock::now();
    return remaining > std::chrono::steady_clock::duration::zero() && remaining <= kWin32TimerTick;
}
#endif

// Build artifacts that can appear next to watched assets: the editor's own .pdb
// and .ilk, and the .tmp siblings of atomic saves. Compared without case, because
// ReplaceFile-style saves (Photoshop, Office) write "name~RFxxxx.TMP".
constexpr std::string_view kBuildExtensions[] = {
    ".tmp", ".pdb", ".ilk", ".exp", ".obj", ".lib", ".exe", ".dll",
};

// Directories of build artifacts and caches, matched anywhere in the path under
// the watch root. A change in them does not trigger a hot reload.
constexpr std::string_view kExcludedDirectories[] = {
    "/obj/",           // .NET build intermediate files
    "/bin/",           // .NET build output files
    "/.vs/",           // Visual Studio files
    "/.vscode/",       // VS Code files
    "/node_modules/",  // Node.js dependencies
    "/.git/",          // Git repository files
    "/.Cache/",        // Engine/Editor derived caches (AssetDbCache.sqlite, shader cache, etc.)
    "/.Editor/",       // Editor derived cache (thumbnails, layout, etc.)
    "/__pycache__/",   // Python bytecode cache (common inside scripts/venv)
    "/site-packages/", // Python venv packages (can be huge; never engine assets)
    "/.venv/",         // Python virtualenv (common naming)
    "/venv/",          // Python virtualenv (common naming)
    "/__MACOSX/",      // macOS archive metadata folder
    "/build/",         // CMake build directory (relative to watch dir)
    "/Debug/",         // Debug build artifacts
    "/Release/"        // Release build artifacts
};

// The extension of a file name, as std::filesystem::path::extension finds it:
// from the last '.', and none when that '.' starts the name.
std::string_view FileNameExtension(std::string_view fileName)
{
    if (fileName == "." || fileName == "..")
        return {};
    const size_t dot = fileName.rfind('.');
    if (dot == std::string_view::npos || dot == 0)
        return {};
    return fileName.substr(dot);
}

// Whether a path under the watch root is in an excluded directory, or is one.
// relative uses '/' between names. scratch keeps its capacity between calls.
bool IsExcludedRelativePath(std::string_view relative, String& scratch)
{
    // A path that is not under the root is not excluded here. Higher layers can filter it.
    if (relative.empty() || relative == "." || relative.starts_with(".."))
        return false;

    // A leading '/' lets a pattern like "/obj/" match a directory at the root.
    scratch.assign(relative);
    std::replace(scratch.begin(), scratch.end(), '\\', '/');
    if (scratch.front() != '/')
        scratch.insert(scratch.begin(), '/');

    // Demo resources stay watched for hot reload, also in an excluded parent.
    if (scratch.find("/Demo/Resources") != String::npos)
        return false;

    for (const std::string_view excluded : kExcludedDirectories)
    {
        if (scratch.find(excluded) != String::npos)
            return true;

        // Also match the directory itself (no trailing slash): Windows can report
        // a change on the directory entry, e.g. "/submodule/.git" for "/.git/".
        if (scratch.ends_with(excluded.substr(0, excluded.size() - 1)))
            return true;
    }
    return false;
}

#ifndef PLATFORM_WINDOWS
// Closes the walk's directories when a walk stops early or throws.
class CloseWalkOnExit
{
  public:
    explicit CloseWalkOnExit(DirectoryTreeWalk& walk) : m_Walk(walk) {}
    ~CloseWalkOnExit() { m_Walk.Close(); }
    CloseWalkOnExit(const CloseWalkOnExit&) = delete;
    CloseWalkOnExit& operator=(const CloseWalkOnExit&) = delete;

  private:
    DirectoryTreeWalk& m_Walk;
};
#endif

// The snapshot key of a reported path (FileWatcher::PolledFileKey): the path on Windows, its native text elsewhere.
#ifdef PLATFORM_WINDOWS
const std::filesystem::path& SnapshotKeyOf(const std::filesystem::path& path)
{
    return path;
}
#else
const std::string& SnapshotKeyOf(const std::filesystem::path& path)
{
    return path.native();
}
#endif

// What is at `path` itself, not at the target of a link. `none` when the path cannot be looked at.
std::filesystem::file_type ReadEntryType(const std::filesystem::path& path)
{
    std::error_code ec;
    std::filesystem::path extended;
    return std::filesystem::symlink_status(FileSystem::SystemPathOf(path, extended), ec).type();
}

// Whether it is certain that no file is at `path`. A link that points to nothing is an entry, and so is a path that
// cannot be looked at.
bool IsNoFileAt(const std::filesystem::path& path)
{
    const std::filesystem::file_type type = ReadEntryType(path);
    return type == std::filesystem::file_type::not_found || type == std::filesystem::file_type::directory;
}

// Whether the file of `oldPath` moved to `newPath`. A path that still has an entry of its own did not move: a symbolic
// link to the file, a second name of it (a hard link), or a new file.
bool HasLeftFor(const std::filesystem::path& oldPath, const std::filesystem::path& newPath)
{
    if (IsNoFileAt(oldPath))
        return true;
    // A filesystem that ignores case finds one entry under both spellings.
    std::error_code ec;
    return std::filesystem::is_regular_file(std::filesystem::symlink_status(oldPath, ec)) &&
           std::filesystem::is_regular_file(std::filesystem::symlink_status(newPath, ec)) &&
           std::filesystem::equivalent(oldPath, newPath, ec) && std::filesystem::hard_link_count(newPath, ec) == 1;
}
} // namespace

#ifdef PLATFORM_MACOS
namespace
{
// FSEvents coalescing window. Small enough that an editor save reaches the
// rescan in well under a frame's worth of human latency, large enough that a
// multi-file save wakes the loop once rather than per file.
constexpr CFAbsoluteTime kChangeSignalLatencySeconds = 0.05;
} // namespace

bool FileWatcher::StartChangeSignal()
{
    // FSEvents reports only this computer's own writes on a network volume.
    struct statfs volume{};
    if (statfs(m_WatchDirectory.c_str(), &volume) != 0 || (volume.f_flags & MNT_LOCAL) == 0)
        return false;
    std::error_code resolveError;
    m_NoticeRoot = std::filesystem::canonical(m_WatchDirectory, resolveError);
    if (resolveError)
        m_NoticeRoot = m_WatchDirectory;

    CFStringRef path = CFStringCreateWithCString(nullptr, m_WatchDirectory.c_str(),
                                                 kCFStringEncodingUTF8);
    if (path == nullptr)
        return false;
    CFArrayRef paths = CFArrayCreate(nullptr, reinterpret_cast<const void**>(&path), 1,
                                     &kCFTypeArrayCallBacks);
    CFRelease(path);
    if (paths == nullptr)
        return false;

    FSEventStreamContext context{};
    context.info = this;
    auto onEvent = [](ConstFSEventStreamRef, void* info, size_t count, void* eventPaths,
                      const FSEventStreamEventFlags* flags, const FSEventStreamEventId*)
    { static_cast<FileWatcher*>(info)->QueueChangeSignal(count, static_cast<const char* const*>(eventPaths), flags); };

    FSEventStreamRef stream = FSEventStreamCreate(
        nullptr, onEvent, &context, paths, kFSEventStreamEventIdSinceNow,
        kChangeSignalLatencySeconds,
        kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer | kFSEventStreamCreateFlagWatchRoot);
    CFRelease(paths);
    if (stream == nullptr)
        return false;

    // FSEvents delivers on a dispatch queue, not on a job. The callback on this serial queue only queues
    // a notice and wakes the watch thread.
    dispatch_queue_t queue =
        dispatch_queue_create("com.gameengine.filewatcher.fsevents", DISPATCH_QUEUE_SERIAL);
    FSEventStreamSetDispatchQueue(stream, queue);
    if (!FSEventStreamStart(stream))
    {
        FSEventStreamInvalidate(stream);
        FSEventStreamRelease(stream);
        dispatch_release(queue);
        return false;
    }

    m_ChangeSignalStream = stream;
    m_ChangeSignalQueue = queue;
    return true;
}

void FileWatcher::StopChangeSignal()
{
    if (m_ChangeSignalStream != nullptr)
    {
        auto stream = static_cast<FSEventStreamRef>(m_ChangeSignalStream);
        FSEventStreamStop(stream);
        // Invalidate while the stream still has its queue: FSEvents refuses it otherwise (FSEvents.h,
        // FSEventStreamSetDispatchQueue), and a later stream of this process can then deliver nothing.
        // Stop and invalidate do not wait for a callback that runs now; the drain below does.
        FSEventStreamInvalidate(stream);
        FSEventStreamRelease(stream);
        m_ChangeSignalStream = nullptr;
    }
    if (m_ChangeSignalQueue != nullptr)
    {
        auto queue = static_cast<dispatch_queue_t>(m_ChangeSignalQueue);
        // Serial queue: this empty block runs only after a callback already on the queue returns.
        // After it, no callback uses the watcher (the stream's context pointer), so the queue and the
        // watcher can go.
        dispatch_sync_f(queue, nullptr, [](void*) {});
        dispatch_release(queue);
        m_ChangeSignalQueue = nullptr;
    }
}

void FileWatcher::QueueChangeSignal(size_t count, const char* const* paths, const uint32* flags)
{
    // These flags say that FSEvents did not report every change, or that the root itself moved.
    constexpr FSEventStreamEventFlags kLostChanges = kFSEventStreamEventFlagUserDropped |
                                                     kFSEventStreamEventFlagKernelDropped |
                                                     kFSEventStreamEventFlagRootChanged |
                                                     kFSEventStreamEventFlagMount | kFSEventStreamEventFlagUnmount;
    constexpr FSEventStreamEventFlags kFolderContentsMoved =
        kFSEventStreamEventFlagItemCreated | kFSEventStreamEventFlagItemRemoved | kFSEventStreamEventFlagItemRenamed;
    constexpr FSEventStreamEventFlags kFileItem = kFSEventStreamEventFlagItemIsFile |
                                                  kFSEventStreamEventFlagItemIsSymlink |
                                                  kFSEventStreamEventFlagItemIsHardlink;
    for (size_t eventIndex = 0; eventIndex < count; ++eventIndex)
    {
        const FSEventStreamEventFlags flag = flags[eventIndex];
        if ((flag & kLostChanges) != 0)
        {
            QueueLostChanges();
            continue;
        }
        ChangeNotice notice;
        notice.Path = paths[eventIndex];
        if ((flag & kFSEventStreamEventFlagMustScanSubDirs) != 0)
            notice.Scope = NoticeScope::Subtree;
        else if ((flag & kFSEventStreamEventFlagItemIsDir) != 0)
        {
            // A change to a folder's own attributes changes no file in it.
            if ((flag & kFolderContentsMoved) == 0)
                continue;
            notice.Scope = NoticeScope::Subtree;
        }
        else if ((flag & kFileItem) != 0)
            notice.Scope = NoticeScope::FileFolder;
        else
        {
            // A report with no item type can name a file or a folder: read the path and its parent folder.
            QueueChangeNotice(ChangeNotice{notice.Path, NoticeScope::FileFolder});
            notice.Scope = NoticeScope::Folder;
        }
        QueueChangeNotice(std::move(notice));
    }
}
#endif // PLATFORM_MACOS


FileWatcher::FileWatcher()
    : m_Recursive(false), m_Watching(false), m_ShouldStop(false), m_PollingInterval(1000) // 1 second default
{
#ifndef PLATFORM_WINDOWS
    m_Walk = std::make_unique<DirectoryTreeWalk>();
#endif
}

FileWatcher::~FileWatcher()
{
    StopWatching();
#ifdef PLATFORM_WINDOWS
    if (m_StopEvent != nullptr)
        CloseHandle(static_cast<HANDLE>(m_StopEvent));
#endif
}

bool FileWatcher::StartWatching(const std::filesystem::path& directory, bool recursive)
{
    if (m_WatchThread.joinable())
    {
        Logger::Log::Warning("FileWatcher already has a running thread");
        return true;
    }

    if (!std::filesystem::exists(directory))
    {
        Logger::Log::Error("Directory does not exist: {}", PathToUtf8(directory));
        return false;
    }

    m_WatchDirectory = directory;
    m_Recursive = recursive;
    m_ShouldStop = false;
#ifdef PLATFORM_WINDOWS
    // Manual reset: a stop stays signalled until the next start.
    if (m_StopEvent == nullptr)
        m_StopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (m_StopEvent == nullptr)
    {
        Logger::Log::Error("FileWatcher: cannot create the stop event (error {})", GetLastError());
        return false;
    }
    ResetEvent(static_cast<HANDLE>(m_StopEvent));
#endif

    // Pre-compute normalized absolute base path once (read-only after this point).
    std::error_code ec;
    m_NormalizedWatchBase = std::filesystem::absolute(m_WatchDirectory, ec);
    if (ec)
        m_NormalizedWatchBase = m_WatchDirectory;
    m_NormalizedWatchBase = m_NormalizedWatchBase.lexically_normal();

    // A thread of its own, not a job: it waits for change notices, wakes at debounce deadlines and owed
    // rescans, and walks on a timer where no notices arrive. The job system has no timed job.
    m_Watching = true;
    m_WatchThread = std::thread(&FileWatcher::WatchingThread, this);

    Logger::Log::Debug("Started watching directory: {} (recursive: {})",
                       PathToUtf8(directory), recursive);
    return true;
}

void FileWatcher::StopWatching()
{
    if (m_WatchThread.joinable())
    {
        Logger::Log::Debug("Stopping file watcher");

        // RequestStop ends every wait in the watch loops at once: the timed and notice loops wait on m_WakeCv,
        // the Windows loop also on m_StopEvent. Stop returns after a running callback; a new wait must end on it too.
        RequestStop();
        m_WatchThread.join();
        m_Watching = false;

        Logger::Log::Debug("File watcher stopped");
    }

    // No watch thread runs now, so its pending state is safe to clear.
    m_PendingEvents.clear();
    m_PendingDeletedEvents.clear();
    m_LostEventsRescanOwed = false;
}

void FileWatcher::RequestStop()
{
    m_ShouldStop = true;
    {
        std::lock_guard<std::mutex> lock(m_WakeMutex);
        m_WakeRequested = true;
    }
    m_WakeCv.notify_all();
#ifdef PLATFORM_WINDOWS
    if (m_StopEvent != nullptr)
        SetEvent(static_cast<HANDLE>(m_StopEvent));
#endif
}

void FileWatcher::AddExtensionFilter(const String& extension)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_ExtensionFilters.push_back(extension);
}

void FileWatcher::ClearExtensionFilters()
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_ExtensionFilters.clear();
}

void FileWatcher::WatchingThread()
{
    Platform::SetCurrentThreadName("File Watcher");
    Logger::Log::Debug("FileWatcher thread started for directory: {}", PathToUtf8(m_WatchDirectory));

#ifdef PLATFORM_WINDOWS
    WatchWindows();
#else
#ifdef PLATFORM_MACOS
    // Owned by this thread so the stream's lifetime is strictly inside the
    // loop that its callback wakes.
    if (StartChangeSignal())
    {
        Logger::Log::Debug("FileWatcher: '{}' is read where FSEvents reports a change", PathToUtf8(m_WatchDirectory));
        WatchNotices();
    }
    else
    {
        Logger::Log::Info("FileWatcher: no FSEvents stream for '{}' (it did not start, or the volume is not local); "
                          "walking it every {} ms",
                          PathToUtf8(m_WatchDirectory), m_PollingInterval);
        WatchPolling();
    }
    StopChangeSignal();
#else
    Logger::Log::Info("FileWatcher: no change notices are read on this platform; walking '{}' every {} ms",
                      PathToUtf8(m_WatchDirectory), m_PollingInterval);
    WatchPolling();
#endif
#endif

    m_Watching = false;
}

bool FileWatcher::ShouldWatchFile(const std::filesystem::path& path) const
{
    return IsWatchedFileName(PathToUtf8(path.filename())) && !ShouldExcludeDirectory(path);
}

bool FileWatcher::IsWatchedFileName(std::string_view fileName) const
{
    // The engine's own persistence file: watching it makes a feedback loop. Its temporary file has a build extension.
    if (fileName == "AssetDatabase.assetdb")
        return false;

    // Hidden files (.DS_Store, .gitkeep), as AssetRegistry ignores them. An asset root's
    // .assetignore is watched: the registry loads its rules again when it changes.
    if (!fileName.empty() && fileName.front() == '.' && !EqualsIgnoreCase(fileName, ".assetignore"))
        return false;

    // A build-artifact intermediate that passes takes the identity of the asset it replaces.
    const std::string_view extension = FileNameExtension(fileName);
    for (const std::string_view buildExtension : kBuildExtensions)
    {
        if (EqualsIgnoreCase(extension, buildExtension))
            return false;
    }

    std::lock_guard<std::mutex> lock(m_Mutex);
    // With no filters, every file is watched.
    if (m_ExtensionFilters.empty())
        return true;
    for (const String& filter : m_ExtensionFilters)
    {
        if (EqualsIgnoreCase(extension, filter))
            return true;
    }
    return false;
}

bool FileWatcher::ShouldExcludeDirectory(const std::filesystem::path& path) const
{
    // A lexical path under the watch root. std::filesystem::relative can throw for a path that is gone,
    // and an absolute path can match "/build/" above the root.
    // This allocates; the POSIX walk does not call it.
    const auto& base = m_NormalizedWatchBase;
    std::error_code ec;
    std::filesystem::path abs = std::filesystem::absolute(path, ec);
    if (ec)
        abs = path;
    abs = abs.lexically_normal();

    // UTF-8, not the code page: a conversion through the code page throws for a name it cannot hold.
    String scratch;
    return IsExcludedRelativePath(PathToUtf8(abs.lexically_relative(base)), scratch);
}

void FileWatcher::NotifyFileChange(const FileChangeEvent& event)
{
    if (m_Callback && ShouldWatchFile(event.Path))
    {
        // RACE CONDITION FIX: Use debounced notification to prevent multiple triggers
        NotifyFileChangeDebounced(event);
    }
}

#ifdef PLATFORM_WINDOWS
namespace
{
// Open a watch root for ReadDirectoryChangesW. INVALID_HANDLE_VALUE on failure; GetLastError gives the reason.
HANDLE OpenWatchRoot(const std::filesystem::path& directory)
{
    return CreateFileW(directory.wstring().c_str(), FILE_LIST_DIRECTORY,
                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                       FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
}

// An action that is not known counts as a modification.
ChangeRecordAction ActionOf(DWORD action)
{
    switch (action)
    {
    case FILE_ACTION_ADDED:
        return ChangeRecordAction::Added;
    case FILE_ACTION_REMOVED:
        return ChangeRecordAction::Removed;
    case FILE_ACTION_RENAMED_OLD_NAME:
        return ChangeRecordAction::RenamedOldName;
    case FILE_ACTION_RENAMED_NEW_NAME:
        return ChangeRecordAction::RenamedNewName;
    default:
        return ChangeRecordAction::Modified;
    }
}
} // namespace

uint32 FileWatcher::IssueDirectoryRead(void* directory, OVERLAPPED& overlapped, std::vector<uint8>& buffer)
{
    // Reset overlapped state (except for the event handle) before re-issuing.
    HANDLE evt = overlapped.hEvent;
    overlapped = {};
    overlapped.hEvent = evt;
    ResetEvent(overlapped.hEvent);

    // Start async directory change monitoring. When using OVERLAPPED, lpBytesReturned is ignored.
    BOOL result = ReadDirectoryChangesW(
        directory,
        buffer.data(),
        static_cast<DWORD>(buffer.size()),
        m_Recursive ? TRUE : FALSE,
        FILE_NOTIFY_CHANGE_FILE_NAME |
            FILE_NOTIFY_CHANGE_DIR_NAME |
            FILE_NOTIFY_CHANGE_LAST_WRITE |
            FILE_NOTIFY_CHANGE_SIZE,
        nullptr,
        &overlapped,
        nullptr);

    if (result)
    {
        return ERROR_SUCCESS;
    }

    const DWORD error = GetLastError();
    if (error == ERROR_IO_PENDING)
    {
        return ERROR_SUCCESS; // Expected for overlapped I/O
    }
    if (error == ERROR_OPERATION_ABORTED || m_ShouldStop.load())
    {
        Logger::Log::Debug("ReadDirectoryChangesW operation aborted (shutdown)");
        return error;
    }
    if (error != ERROR_NOTIFY_ENUM_DIR)
    {
        Logger::Log::Error("ReadDirectoryChangesW failed: {}", error);
    }
    return error;
}

void FileWatcher::WatchWindows()
{
    HANDLE hDir = OpenWatchRoot(m_WatchDirectory);
    if (hDir == INVALID_HANDLE_VALUE)
    {
        DWORD error = GetLastError();
        Logger::Log::Error("Failed to open directory for watching: {} (error: {})", PathToUtf8(m_WatchDirectory), error);
        return;
    }

    // Buffer for change notifications
    constexpr DWORD bufferSize = 64 * 1024; // 64KB buffer
    std::vector<uint8> buffer(bufferSize);
    OVERLAPPED overlapped = {};
    // Manual-reset event simplifies re-issuing overlapped operations safely.
    overlapped.hEvent = CreateEvent(nullptr, TRUE, FALSE, nullptr);

    if (!overlapped.hEvent)
    {
        Logger::Log::Error("Failed to create event for file watching: {}", GetLastError());
        CloseHandle(hDir);
        return;
    }

    Logger::Log::Debug("FileWatcher: ReadDirectoryChangesW armed for {}", PathToUtf8(m_WatchDirectory));

    // Issue the first async read; then only re-issue after we have processed a completion.
    if (IssueDirectoryRead(hDir, overlapped, buffer) != ERROR_SUCCESS)
    {
        // Cleanup below
        CancelIoEx(hDir, &overlapped);
        CloseHandle(overlapped.hEvent);
        CloseHandle(hDir);
        Logger::Log::Debug("Windows file watching stopped");
        return;
    }

    // The snapshot a lost-events rescan diffs against. Taken after the first
    // request is armed, so a change made during the walk is either in the
    // snapshot or reported by an event.
    try
    {
        SnapshotWatchedFiles();
    }
    catch (const std::filesystem::filesystem_error& e)
    {
        // A rescan then reports the files this walk missed as created.
        Logger::Log::Error("FileWatcher: initial scan of '{}' failed: {}", PathToUtf8(m_WatchDirectory), e.what());
    }

    bool hasPendingRead = true;
    // A reopen that keeps failing while the root is there logs once, until a reopen succeeds.
    bool reopenFailureLogged = false;
    while (!m_ShouldStop.load())
    {
        if (hDir == INVALID_HANDLE_VALUE)
        {
            // No handle: open the root again. Look for it once per poll interval; held deletes still fire,
            // and a stop ends the wait at once. Nothing is walked until a request is armed.
            WaitForNextPoll();
            // A file at the root's path is not the root: it counts as not there.
            std::error_code typeError;
            const bool notAFolder = std::filesystem::exists(m_WatchDirectory, typeError) &&
                                    !std::filesystem::is_directory(m_WatchDirectory, typeError);
            if (m_ShouldStop.load() || notAFolder || !CheckWatchRootPresent())
                continue;
            hDir = OpenWatchRoot(m_WatchDirectory);
            if (hDir == INVALID_HANDLE_VALUE)
            {
                const DWORD openError = GetLastError();
                if (!reopenFailureLogged && CheckWatchRootPresent())
                {
                    reopenFailureLogged = true;
                    Logger::Log::Warning("FileWatcher: '{}' is back but cannot be opened (error: {}); trying again "
                                         "each poll interval",
                                         PathToUtf8(m_WatchDirectory), openError);
                }
                continue;
            }
            reopenFailureLogged = false;
            if (IssueDirectoryRead(hDir, overlapped, buffer) != ERROR_SUCCESS)
            {
                CloseHandle(hDir);
                hDir = INVALID_HANDLE_VALUE;
                if (m_ShouldStop.load() || CheckWatchRootPresent())
                    break;
                continue;
            }
            hasPendingRead = true;
            // The request is armed before the walk, so a change made during the walk is in the walk or
            // in the request. The walk reports what changed while the root was gone.
            RescanAfterLostEvents();
            continue;
        }

        // Sleep until a change record, stop, or the earliest deadline: a pending
        // debounce, or an owed rescan's next walk after a quiet span.
        auto rescanAt = std::chrono::steady_clock::time_point::max();
        if (m_LostEventsRescanOwed)
        {
            const auto rescanDue = m_LastOwedRescanWalk + std::chrono::milliseconds(m_PollingInterval);
            rescanAt = std::max(rescanDue, std::chrono::steady_clock::now() + kOwedRescanQuietSpan);
        }
        const auto wakeAt = std::min(NextDebounceDeadline(), rescanAt);
        const HANDLE waitHandles[] = {overlapped.hEvent, static_cast<HANDLE>(m_StopEvent)};
        NoteWaitStarted();
        DWORD waitResult = WaitForMultipleObjects(2, waitHandles, FALSE, MillisecondsUntil(wakeAt));
        // A timeout that ends up to one timer tick early waits out the rest of the same deadline. A wait that
        // ends earlier than that is not absorbed, so the debug count still sees it.
        while (waitResult == WAIT_TIMEOUT && EndedWithinATimerTick(wakeAt))
            waitResult = WaitForMultipleObjects(2, waitHandles, FALSE, MillisecondsUntil(wakeAt));
        NoteWaitEnded(waitResult == WAIT_OBJECT_0 || waitResult == WAIT_OBJECT_0 + 1, rescanAt);

        // Change records come first: they can hold the new path of a held Deleted that is due.
        if (waitResult != WAIT_OBJECT_0)
            ProcessReadyDebouncedEvents();

        if (waitResult == WAIT_OBJECT_0 + 1)
            break; // RequestStop

        if (waitResult == WAIT_TIMEOUT)
        {
            // A quiet span: the burst a failed rescan walk ran into has likely
            // landed, so an owed rescan walks again, at most once per poll interval.
            RetryOwedLostEventsRescan();
            continue; // keep waiting on the same pending read
        }

        if (waitResult != WAIT_OBJECT_0)
        {
            DWORD error = GetLastError();
            if (error == ERROR_OPERATION_ABORTED || m_ShouldStop.load())
            {
                Logger::Log::Debug("WaitForMultipleObjects operation aborted (shutdown)");
                break;
            }
            Logger::Log::Error("WaitForMultipleObjects failed: {}", error);
            break;
        }

        // The platform reports lost events in two shapes: the request fails with
        // ERROR_NOTIFY_ENUM_DIR, or it completes with no records because its
        // buffer overflowed and was discarded. Either way the changes it held are
        // reported by a rescan.
        DWORD bytesReturned = 0;
        if (!GetOverlappedResult(hDir, &overlapped, &bytesReturned, FALSE))
        {
            const DWORD error = GetLastError();
            if (error == ERROR_OPERATION_ABORTED || m_ShouldStop.load())
            {
                Logger::Log::Debug("GetOverlappedResult operation aborted (shutdown)");
                break;
            }
            if (error == ERROR_NOTIFY_ENUM_DIR)
            {
                RescanAfterLostEvents();
            }
            else
            {
                Logger::Log::Error("GetOverlappedResult failed: {}", error);
            }
        }
        else if (bytesReturned == 0)
        {
            RescanAfterLostEvents();
        }
        else
        {
            ProcessWindowsFileChanges(buffer.data(), bytesReturned);
        }
        ProcessReadyDebouncedEvents();

        hasPendingRead = false;

        if (m_ShouldStop.load())
        {
            break;
        }

        // Re-issue for the next set of changes. A request refused because events
        // were already lost is answered the same way, then issued again.
        DWORD issueError = IssueDirectoryRead(hDir, overlapped, buffer);
        while (issueError == ERROR_NOTIFY_ENUM_DIR && !m_ShouldStop.load())
        {
            RescanAfterLostEvents();
            issueError = IssueDirectoryRead(hDir, overlapped, buffer);
        }
        if (issueError != ERROR_SUCCESS)
        {
            // The folder of this handle cannot be watched, whatever is now at the path. Close the handle
            // first, because a deletion is not complete while a handle to the root is open, then reopen.
            CloseHandle(hDir);
            hDir = INVALID_HANDLE_VALUE;
            continue;
        }
        hasPendingRead = true;
    }

    // Cancel any pending overlapped operations before cleanup
    if (hasPendingRead && hDir != INVALID_HANDLE_VALUE)
    {
        CancelIoEx(hDir, &overlapped);
    }

    // Cleanup
    CloseHandle(overlapped.hEvent);
    if (hDir != INVALID_HANDLE_VALUE)
        CloseHandle(hDir);
    Logger::Log::Debug("Windows file watching stopped");
}

void FileWatcher::ProcessWindowsFileChanges(uint8* buffer, uint32 bufferSize)
{
    if (!buffer || bufferSize == 0)
    {
        return;
    }

    const uint8* const begin = buffer;
    const uint8* const end = buffer + bufferSize;
    const uint8* ptr = begin;

    constexpr size_t kHeaderSize = offsetof(FILE_NOTIFY_INFORMATION, FileName);
    std::vector<ChangeRecord> records;

    while (ptr + kHeaderSize <= end)
    {
        const FILE_NOTIFY_INFORMATION* info =
            reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(ptr);

        const uint32 fileNameBytes = info->FileNameLength;
        if ((fileNameBytes % sizeof(wchar_t)) != 0)
        {
            Logger::Log::Warning("Malformed FILE_NOTIFY_INFORMATION (odd FileNameLength={}): ignoring remaining data", fileNameBytes);
            break;
        }

        const size_t recordSize = kHeaderSize + static_cast<size_t>(fileNameBytes);
        if (ptr + recordSize > end)
        {
            Logger::Log::Warning("Truncated FILE_NOTIFY_INFORMATION (recordSize={} > remaining={}): ignoring remaining data",
                                 recordSize, static_cast<size_t>(end - ptr));
            break;
        }

        // Convert filename from wide string to regular string (not null-terminated)
        std::wstring wfilename(info->FileName, fileNameBytes / sizeof(wchar_t));
        std::filesystem::path filePath = m_WatchDirectory / std::filesystem::path(wfilename);

        records.push_back({ActionOf(info->Action), filePath});

        // Move to next notification
        const uint32 next = info->NextEntryOffset;
        if (next == 0)
        {
            break;
        }

        // Validate next offset stays within the returned buffer and makes forward progress.
        if ((next % 4) != 0)
        {
            Logger::Log::Warning("Malformed FILE_NOTIFY_INFORMATION (NextEntryOffset={} not 4-byte aligned): ignoring remaining data", next);
            break;
        }
        if (next < recordSize)
        {
            Logger::Log::Warning("Malformed FILE_NOTIFY_INFORMATION (NextEntryOffset={} < recordSize={}): ignoring remaining data", next, recordSize);
            break;
        }
        if (ptr + next > end)
        {
            Logger::Log::Warning("Malformed FILE_NOTIFY_INFORMATION (NextEntryOffset={} exceeds remaining={}): ignoring remaining data",
                                 next, static_cast<size_t>(end - ptr));
            break;
        }

        ptr += next;
    }

    // An excluded path (build output, a .tmp file) can change very often, so nothing is logged for it.
    const auto isWatched = [this](const std::filesystem::path& path) { return ShouldWatchFile(path); };
    for (const FileChangeEvent& event : EventsOfRecords(records, isWatched))
    {
        Logger::Log::Debug("Windows file change detected: {} ({})", PathToUtf8(event.Path),
                           static_cast<int>(event.Type));
        NotifyReportedChange(event);
    }
}
#endif

bool FileWatcher::ForEachWatchedFile(FunctionRef<void(const PolledFileKey&, std::filesystem::file_time_type)> visit)
{
    return ForEachWatchedFileUnder({}, true, visit);
}

#ifdef PLATFORM_WINDOWS
bool FileWatcher::ForEachWatchedFileUnder(
    const std::filesystem::path& folder, bool wholeSubtree,
    FunctionRef<void(const PolledFileKey&, std::filesystem::file_time_type)> visit)
{
    const std::filesystem::path start = folder.empty() ? m_WatchDirectory : m_WatchDirectory / folder;
    // A folder that a change named can be gone already: its files are gone with it.
    std::error_code ec;
    if (!folder.empty() && !std::filesystem::is_directory(start, ec))
        return true;
    // A stop is checked at every entry: a walk of a large tree takes hundreds of
    // milliseconds, and StopWatching waits for the walk.
    m_DirectoriesOpened.fetch_add(1, std::memory_order_relaxed);
    if (m_Recursive && wholeSubtree)
    {
        std::filesystem::recursive_directory_iterator iter(start);
        const std::filesystem::recursive_directory_iterator end;
        for (; iter != end; ++iter)
        {
            if (m_ShouldStop.load(std::memory_order_relaxed))
                return false;
            const auto& entry = *iter;
            if (entry.is_directory())
            {
                if (ShouldExcludeDirectory(entry.path()))
                {
                    iter.disable_recursion_pending();
                    continue;
                }
                m_DirectoriesOpened.fetch_add(1, std::memory_order_relaxed);
            }
            if (entry.is_regular_file() && ShouldWatchFile(entry.path()))
                visit(entry.path(), entry.last_write_time());
        }
        return true;
    }

    for (const auto& entry : std::filesystem::directory_iterator(start))
    {
        if (m_ShouldStop.load(std::memory_order_relaxed))
            return false;
        if (entry.is_regular_file() && ShouldWatchFile(entry.path()))
            visit(entry.path(), entry.last_write_time());
    }
    return true;
}
#else
bool FileWatcher::ForEachWatchedFileUnder(
    const std::filesystem::path& folder, bool wholeSubtree,
    FunctionRef<void(const PolledFileKey&, std::filesystem::file_time_type)> visit)
{
    // A stop is checked at every entry: a walk of a large tree takes hundreds of
    // milliseconds, and StopWatching waits for the walk.
    DirectoryTreeWalk& walk = *m_Walk;
    const CloseWalkOnExit closeWalk(walk);
    const bool descend = m_Recursive && wholeSubtree;
    m_DirectoriesOpened.fetch_add(1, std::memory_order_relaxed);
    try
    {
        walk.Begin(m_WatchDirectory, folder.native());
    }
    catch (const std::filesystem::filesystem_error& e)
    {
        // A folder that a notice named can be gone already: its files are gone with it.
        const bool gone = e.code() == std::errc::no_such_file_or_directory || e.code() == std::errc::not_a_directory;
        if (folder.empty() || !gone)
            throw;
        return true;
    }
    while (walk.Next())
    {
        if (m_ShouldStop.load(std::memory_order_relaxed))
            return false;

        const DirectoryTreeWalk::EntryType type = walk.CurrentType();
        if (type == DirectoryTreeWalk::EntryType::Directory)
        {
            if (descend && !IsExcludedRelativePath(walk.CurrentRelativePath(), m_ExclusionScratch))
            {
                m_DirectoriesOpened.fetch_add(1, std::memory_order_relaxed);
                walk.Descend();
            }
            continue;
        }

        if (type != DirectoryTreeWalk::EntryType::RegularFile && type != DirectoryTreeWalk::EntryType::Symlink)
            continue;
        if (!IsWatchedFileName(walk.CurrentName()) ||
            IsExcludedRelativePath(walk.CurrentRelativePath(), m_ExclusionScratch))
            continue;

        // A link to a file is watched as that file. The walk does not follow a link to a directory.
        std::error_code error;
        const std::optional<std::filesystem::file_time_type> lastWrite =
            FileSystem::ReadRegularFileWriteTime(walk.CurrentPathText().c_str(), error);
        // A file removed after its folder was listed is gone, as a file that was not listed.
        if (error == std::errc::no_such_file_or_directory)
            continue;
        if (error)
            throw std::filesystem::filesystem_error("stat", std::filesystem::path(walk.CurrentPathText()), error);
        if (lastWrite)
            visit(walk.CurrentPathText(), *lastWrite);
    }
    return true;
}
#endif

void FileWatcher::SnapshotWatchedFiles()
{
    ForEachWatchedFile([this](const PolledFileKey& path, std::filesystem::file_time_type lastWrite) {
        m_PolledFiles[path] = PolledFile{lastWrite, ReadFileIdentity(path), 0};
    });
    m_TreeVolume = ReadFileIdentity(m_WatchDirectory).Volume;
}

void FileWatcher::NotifyReportedChange(FileChangeEvent event)
{
    // The snapshot holds what subscribers have been told, recorded before they
    // are told: a write that lands after the record moves the timestamp, so a
    // later rescan still reports it. A path with no entry of its own is, in the
    // common case, a directory: the platform reports a directory renamed or
    // deleted as one event, and the files under it move or go with it.
    PolledFile renamedFile{std::filesystem::file_time_type::min(), FileIdentity{}, 0};
    bool isFolderRenamed = false;
    if (!event.OldPath.empty())
    {
        if (const auto old = m_PolledFiles.find(SnapshotKeyOf(event.OldPath)); old != m_PolledFiles.end())
        {
            renamedFile = old->second;
            renamedFile.LastScan = 0;
            m_PolledFiles.erase(old);
        }
        else
        {
            isFolderRenamed = true;
            const std::vector<std::filesystem::path> files = MoveSnapshotEntriesUnder(event.OldPath, event.Path);
            // A subscriber lists the files of a renamed folder itself, but not of one whose new name is gone again.
            if (ReadEntryType(event.Path) == std::filesystem::file_type::not_found)
            {
                for (const std::filesystem::path& file : files)
                    NotifyFileChange({event.Path / file, event.OldPath / file, event.Type, event.Timestamp});
            }
        }
    }
    if (event.Type == FileChangeType::Deleted)
    {
        PolledFile file{};
        if (const auto entry = m_PolledFiles.find(SnapshotKeyOf(event.Path)); entry != m_PolledFiles.end())
        {
            file = entry->second;
            m_PolledFiles.erase(entry);
        }
        else if (m_PendingDeletedEvents.contains(event.Path))
        {
            // The file went with its folder. The held event has the file's identity.
            return;
        }
        else
        {
            HoldDeletedEventsUnder(event);
        }
        HoldDeletedEvent(event, file);
    }
    else
    {
        // A new name without its old one: the watcher ignores the old one, or its record came in another request.
        const bool hasLostOldName = event.Type == FileChangeType::Renamed && event.OldPath.empty();
        if (hasLostOldName)
            event.Type = FileChangeType::Created;
        bool isReplaced = false;
        std::error_code ec;
        const std::filesystem::file_status status = std::filesystem::status(event.Path, ec);
        if (!std::filesystem::exists(status))
        {
            // Gone again already. Subscribers are about to hear the path exists,
            // so it keeps an entry, and a rescan that finds it missing reports the
            // deletion. The event of the next path of a renamed file needs its identity.
            if (!isFolderRenamed)
                m_PolledFiles[SnapshotKeyOf(event.Path)] = renamedFile;
        }
        else if (std::filesystem::is_regular_file(status))
        {
            const auto lastWrite = std::filesystem::last_write_time(event.Path, ec);
            const PolledFile file{ec ? std::filesystem::file_time_type::min() : lastWrite,
                                  ReadFileIdentity(event.Path), 0};
            PolledFile& known = m_PolledFiles[SnapshotKeyOf(event.Path)];
            isReplaced = m_PendingDeletedEvents.contains(event.Path) ||
                         (known.Identity.Valid && file.Identity.Valid && known.Identity != file.Identity);
            if (event.Type == FileChangeType::Created && known.LastScan != 0 && file.Identity.Valid &&
                known.Identity == file.Identity)
            {
                // Subscribers heard of the file when a scan found it.
                if (known.LastWrite == file.LastWrite)
                    return;
                event.Type = FileChangeType::Modified;
            }
            known = file;
            // Windows reports a move to another folder as a removal and an addition. A file that moved twice at once
            // was never seen at the path between.
            if (event.Type != FileChangeType::Modified && !renamedFile.Identity.Valid)
            {
                if (const std::optional<std::filesystem::path> oldPath = TakeHeldDeletedOf(event.Path, file))
                {
                    event.Type = FileChangeType::Renamed;
                    event.OldPath = *oldPath;
                }
            }
        }
        else
        {
            // An event that came while this folder was gone left an entry for it.
            m_PolledFiles.erase(SnapshotKeyOf(event.Path));
        }
        // Many programs save under an ignored name and then give the new file the name of the old one. Subscribers did
        // not hear that the old one went.
        if (hasLostOldName && isReplaced && event.Type == FileChangeType::Created)
            event.Type = FileChangeType::Modified;
        NotifyFileChange(event);
        // A directory gets no entry: a scan sees files only. The platform does not
        // name the files in a directory that comes in one step.
        const bool hasNewPath = event.Type == FileChangeType::Created || event.Type == FileChangeType::Renamed;
        if (hasNewPath && m_Recursive && ReadEntryType(event.Path) == std::filesystem::file_type::directory)
            ReportFilesOfNewFolder(event);
    }
}

void FileWatcher::ReportFilesOfNewFolder(const FileChangeEvent& folder)
{
    const auto record = [&](const PolledFileKey& path, std::filesystem::file_time_type lastWrite)
    {
        // The first snapshot can have a file of a folder that came during its walk. No subscriber heard of it.
        const auto known = m_PolledFiles.find(path);
        if (folder.Type == FileChangeType::Created && known != m_PolledFiles.end() && known->second.LastScan == 0)
            RecordAppearedFile(path, lastWrite);
        else
            RecordScannedFile(path, lastWrite);
    };
    BeginScan();
    try
    {
        if (!ForEachWatchedFileUnder(RelativePathUnderRoot(folder.Path, m_WatchDirectory), true, record))
            return;
    }
    catch (const std::filesystem::filesystem_error& e)
    {
        OweRescan();
        Logger::Log::Warning("FileWatcher: the new folder '{}' could not be read ({}); a rescan reports its files",
                             PathToUtf8(folder.Path), e.what());
        return;
    }
    ReportModifiedFiles();
    ReportAppearedFiles();
}

std::vector<std::filesystem::path> FileWatcher::MoveSnapshotEntriesUnder(const std::filesystem::path& oldDirectory,
                                                                         const std::filesystem::path& newDirectory)
{
    std::vector<std::filesystem::path> files;
    std::vector<PolledFile> entries;
    for (auto it = m_PolledFiles.begin(); it != m_PolledFiles.end();)
    {
        std::filesystem::path relative = RelativePathUnderRoot(it->first, oldDirectory);
        if (relative.empty())
        {
            ++it;
            continue;
        }
        files.push_back(std::move(relative));
        entries.push_back(it->second);
        it = m_PolledFiles.erase(it);
    }
    // Renaming a directory keeps its files' timestamps and identities.
    for (size_t index = 0; index < files.size(); ++index)
        m_PolledFiles[SnapshotKeyOf(newDirectory / files[index])] = entries[index];
    return files;
}

void FileWatcher::HoldDeletedEventsUnder(const FileChangeEvent& deletedFolder)
{
    bool hasHeldAny = false;
    for (auto it = m_PolledFiles.begin(); it != m_PolledFiles.end();)
    {
        if (RelativePathUnderRoot(it->first, deletedFolder.Path).empty())
        {
            ++it;
            continue;
        }
        FileChangeEvent event = deletedFolder;
        event.Path = it->first;
        HoldDeletedEvent(event, it->second);
        hasHeldAny = true;
        it = m_PolledFiles.erase(it);
    }
    if (!hasHeldAny)
        return;
    // For a large folder this loop takes longer than the hold, and no new path is read meanwhile. So each hold
    // starts now.
    const auto deadline = std::chrono::steady_clock::now() + kDeletedEventHold;
    for (auto& [path, held] : m_PendingDeletedEvents)
        held.Deadline = deadline;
}

void FileWatcher::RescanAfterLostEvents()
{
    Logger::Log::Warning("FileWatcher: change events under '{}' were lost; rescanning to report what changed",
                         PathToUtf8(m_WatchDirectory));
    ScanWholeTree();
}

void FileWatcher::ScanWholeTree()
{
    try
    {
        PollOnce();
    }
    catch (const std::filesystem::filesystem_error& e)
    {
        // A walk fails when a directory vanishes or cannot be read under it,
        // which is likely while the burst of changes that overflowed the
        // platform's buffer is still landing. A failed walk reports nothing, so
        // walking again reports every change once.
        OweRescan();
        Logger::Log::Warning("FileWatcher: rescan of '{}' failed ({}); while the watcher is idle it walks again "
                             "once per poll interval, until a walk succeeds",
                             PathToUtf8(m_WatchDirectory), e.what());
    }
}

void FileWatcher::OweRescan()
{
    m_LostEventsRescanOwed = true;
    m_LastOwedRescanWalk = std::chrono::steady_clock::now();
}

void FileWatcher::RetryOwedLostEventsRescan()
{
    if (!m_LostEventsRescanOwed)
        return;
    const auto now = std::chrono::steady_clock::now();
    if (now - m_LastOwedRescanWalk < std::chrono::milliseconds(m_PollingInterval))
        return;
    m_LastOwedRescanWalk = now;
    try
    {
        PollOnce();
    }
    catch (const std::filesystem::filesystem_error&)
    {
        // Still owed. The failure was logged when the rescan fell due; a walk
        // that keeps failing would repeat it every poll interval.
        return;
    }
    Logger::Log::Info("FileWatcher: the owed rescan of '{}' has reported what changed",
                      PathToUtf8(m_WatchDirectory));
}

void FileWatcher::WatchPolling()
{
    Logger::Log::Debug("Using polling-based file watching");

    try
    {
        SnapshotWatchedFiles();
    }
    catch (const std::filesystem::filesystem_error& e)
    {
        Logger::Log::Error("Error during initial file scan: {}", e.what());
        return;
    }

    while (!m_ShouldStop.load())
    {
        if (CheckWatchRootPresent())
        {
            try
            {
                PollOnce();
            }
            catch (const std::filesystem::filesystem_error& e)
            {
                // The root can vanish between the check above and the walk;
                // report only a genuine error, not that narrow race.
                if (std::filesystem::exists(m_WatchDirectory))
                    Logger::Log::Error("Error during file watching: {}", e.what());
            }
        }

        WaitForNextPoll();
    }
}

bool FileWatcher::CheckWatchRootPresent()
{
    std::error_code ec;
    const bool present = std::filesystem::exists(m_WatchDirectory, ec) && !ec;
    if (!present)
    {
        // A missing root is a state, not an error: an asset mount can be deleted
        // and re-staged as a unit. Keep m_PolledFiles so the tree is diffed
        // against it when the root returns rather than replayed as new.
        if (!m_WatchDirectoryMissing)
        {
            m_WatchDirectoryMissing = true;
            Logger::Log::Warning("FileWatcher: '{}' is gone; watching pauses until it returns",
                                 PathToUtf8(m_WatchDirectory));
        }
        return false;
    }
    if (m_WatchDirectoryMissing)
    {
        m_WatchDirectoryMissing = false;
        Logger::Log::Info("FileWatcher: '{}' is back; watching resumes", PathToUtf8(m_WatchDirectory));
    }
    return true;
}

#ifndef PLATFORM_WINDOWS
void FileWatcher::QueueChangeNotice(ChangeNotice notice)
{
    {
        std::lock_guard<std::mutex> lock(m_WakeMutex);
        m_QueuedNotices.push_back(std::move(notice));
        m_WakeRequested = true;
    }
    m_WakeCv.notify_one();
}

void FileWatcher::QueueLostChanges()
{
    {
        std::lock_guard<std::mutex> lock(m_WakeMutex);
        m_QueuedLostChanges = true;
        m_WakeRequested = true;
    }
    m_WakeCv.notify_one();
}

void FileWatcher::WatchNotices()
{
    try
    {
        SnapshotWatchedFiles();
    }
    catch (const std::filesystem::filesystem_error& e)
    {
        Logger::Log::Error("Error during initial file scan: {}", e.what());
        return;
    }

    while (WaitForNotice())
    {
        try
        {
            ScanNoticedChanges();
        }
        catch (const std::filesystem::filesystem_error& e)
        {
            // A folder that cannot be read: the whole tree is read again, as after lost notices.
            Logger::Log::Warning("FileWatcher: a notice under '{}' could not be read ({})",
                                 PathToUtf8(m_WatchDirectory), e.what());
            QueueLostChanges();
        }
    }
}

bool FileWatcher::WaitForNotice()
{
    // A wake on time (a debounced event or an owed rescan) is not a notice: wait again.
    bool woken = false;
    while (!woken)
    {
        // An owed rescan walks again one poll interval after its last walk, as RetryOwedLostEventsRescan gates it.
        auto rescanDue = std::chrono::steady_clock::time_point::max();
        if (m_LostEventsRescanOwed)
            rescanDue = m_LastOwedRescanWalk + std::chrono::milliseconds(m_PollingInterval);
        const auto wakeAt = std::min(NextDebounceDeadline(), rescanDue);
        {
            std::unique_lock<std::mutex> lock(m_WakeMutex);
            const auto requested = [this] { return m_WakeRequested || m_ShouldStop.load(); };
            NoteWaitStarted();
            // With no deadline, only a notice or a stop wakes.
            if (wakeAt == std::chrono::steady_clock::time_point::max())
            {
                m_WakeCv.wait(lock, requested);
                woken = true;
            }
            else
            {
                woken = m_WakeCv.wait_until(lock, wakeAt, requested);
            }
            m_WakeRequested = false;
        }
        NoteWaitEnded(woken, rescanDue);
        if (m_ShouldStop.load())
            return false;
        ProcessReadyDebouncedEvents();
        RetryOwedLostEventsRescan();
    }
    return true;
}

void FileWatcher::ScanNoticedChanges()
{
    bool lostChanges = false;
    {
        std::lock_guard<std::mutex> lock(m_WakeMutex);
        m_TakenNotices.swap(m_QueuedNotices);
        m_QueuedNotices.clear();
        lostChanges = m_QueuedLostChanges;
        m_QueuedLostChanges = false;
    }

    m_ScanFolders.clear();
    for (const ChangeNotice& notice : m_TakenNotices)
    {
        // A path that cannot be placed under the root could hide any change: read the whole tree.
        if (!AddNoticedFolder(notice))
            lostChanges = true;
    }
    m_TakenNotices.clear();

    if (!lostChanges && m_ScanFolders.empty())
        return;
    const bool wasMissing = m_WatchDirectoryMissing;
    if (!CheckWatchRootPresent())
        return;
    if (lostChanges || wasMissing)
    {
        RescanAfterLostEvents();
        return;
    }
    MergeScanFolders();
    ScanFolders();
}

bool FileWatcher::AddNoticedFolder(const ChangeNotice& notice)
{
    std::filesystem::path relative = RelativePathUnderRoot(notice.Path, m_WatchDirectory);
    if (relative.empty() && !m_NoticeRoot.empty())
        relative = RelativePathUnderRoot(notice.Path, m_NoticeRoot);
    const bool isRoot = notice.Path == m_WatchDirectory || (!m_NoticeRoot.empty() && notice.Path == m_NoticeRoot);
    if (relative.empty() && !isRoot)
        return false;

    ScanFolder folder;
    folder.Relative = notice.Scope == NoticeScope::FileFolder ? relative.parent_path() : relative;
    folder.WholeSubtree = notice.Scope == NoticeScope::Subtree;
    if (!m_Recursive)
    {
        // A watcher without subfolders reads only the root's own files.
        if (!folder.Relative.empty())
            return true;
        folder.WholeSubtree = false;
    }
    if (!folder.Relative.empty() && IsExcludedRelativePath(PathToUtf8(folder.Relative), m_ExclusionScratch))
        return true;
    folder.Absolute = folder.Relative.empty() ? m_WatchDirectory : m_WatchDirectory / folder.Relative;
    m_ScanFolders.push_back(std::move(folder));
    return true;
}

void FileWatcher::MergeScanFolders()
{
    // A Subtree folder sorts before its own path's plain entry and before every folder under it.
    std::sort(m_ScanFolders.begin(), m_ScanFolders.end(), [](const ScanFolder& a, const ScanFolder& b)
              { return a.Relative != b.Relative ? a.Relative < b.Relative : a.WholeSubtree > b.WholeSubtree; });
    size_t kept = 0;
    for (size_t candidateIndex = 0; candidateIndex < m_ScanFolders.size(); ++candidateIndex)
    {
        const ScanFolder& candidate = m_ScanFolders[candidateIndex];
        const bool covered = std::any_of(m_ScanFolders.begin(), m_ScanFolders.begin() + kept,
                                         [&candidate](const ScanFolder& keptFolder)
                                         {
                                             if (keptFolder.Relative == candidate.Relative)
                                                 return true;
                                             return keptFolder.WholeSubtree &&
                                                    (keptFolder.Relative.empty() ||
                                                     !RelativePathUnderRoot(candidate.Relative, keptFolder.Relative).empty());
                                         });
        if (covered)
            continue;
        // A self-move would empty the paths.
        if (kept != candidateIndex)
            m_ScanFolders[kept] = std::move(m_ScanFolders[candidateIndex]);
        ++kept;
    }
    m_ScanFolders.resize(kept);
}

void FileWatcher::ScanFolders()
{
    // As PollOnce: nothing is reported until every folder is read.
    BeginScan();
    const auto record = [this](const PolledFileKey& path, std::filesystem::file_time_type lastWrite)
    { RecordScannedFile(path, lastWrite); };
    for (const ScanFolder& folder : m_ScanFolders)
    {
        if (!ForEachWatchedFileUnder(folder.Relative, folder.WholeSubtree, record))
            return;
    }
    ReportScanChanges(true);
}

bool FileWatcher::IsInScanFolders(std::string_view text) const
{
    // The walk and m_WatchDirectory / Relative spell a folder the same way, so a text compare
    // is exact. It runs once per snapshot file per scan, so it allocates nothing.
    for (const ScanFolder& folder : m_ScanFolders)
    {
        std::string_view base = folder.Absolute.native();
        if (base.ends_with('/'))
            base.remove_suffix(1);
        if (text.size() <= base.size() + 1 || !text.starts_with(base) || text[base.size()] != '/')
            continue;
        if (folder.WholeSubtree || text.find('/', base.size() + 1) == std::string_view::npos)
            return true;
    }
    return false;
}
#endif

void FileWatcher::WaitForNextPoll()
{
    // Sleep until a wake request, stop, the earliest pending debounce deadline or
    // the next poll. A stop request ends the wait at once.
    const auto pollDue = std::chrono::steady_clock::now() + std::chrono::milliseconds(m_PollingInterval);
    while (!m_ShouldStop.load())
    {
        const auto wakeAt = std::min(pollDue, NextDebounceDeadline());
        bool signalled = false;
        {
            std::unique_lock<std::mutex> lock(m_WakeMutex);
            NoteWaitStarted();
            signalled = m_WakeCv.wait_until(lock, wakeAt, [this] { return m_WakeRequested; });
            m_WakeRequested = false;
        }
        NoteWaitEnded(signalled, pollDue);
        ProcessReadyDebouncedEvents();
        if (signalled || std::chrono::steady_clock::now() >= pollDue)
            return;
    }
}

std::chrono::steady_clock::time_point FileWatcher::NextDebounceDeadline() const
{
    auto earliest = std::chrono::steady_clock::time_point::max();
    for (const auto& pending : m_PendingEvents)
        earliest = std::min(earliest, pending.second);
    for (const auto& [path, held] : m_PendingDeletedEvents)
    {
        // A deletion that waits for an owed rescan is due when that rescan has read the tree.
        if (!m_LostEventsRescanOwed || IsNewPathRuledOut(held))
            earliest = std::min(earliest, held.Deadline);
    }
    return earliest;
}

void FileWatcher::NoteWaitStarted()
{
#if GE_DEBUG_INSTRUMENTATION
    m_WaitsStarted.fetch_add(1, std::memory_order_relaxed);
#endif
}

void FileWatcher::NoteWaitEnded([[maybe_unused]] bool signalled,
                                [[maybe_unused]] std::chrono::steady_clock::time_point periodicDue)
{
#if GE_DEBUG_INSTRUMENTATION
    // Compared with what is due, not with the wait's own deadline, so a wait that ends before its deadline counts too.
    const auto now = std::chrono::steady_clock::now();
    if (!signalled && !m_ShouldStop.load() && now < periodicDue && now < NextDebounceDeadline())
        m_WakesWithNothingDue.fetch_add(1, std::memory_order_relaxed);
#endif
}

void FileWatcher::PollOnce()
{
    // Nothing is reported until the walk completes: a walk that throws or stops
    // reports nothing and leaves the snapshot as it was, so the next walk reports
    // each change once.
    BeginScan();
    for (auto& [path, held] : m_PendingDeletedEvents)
        ++held.ScansStarted;
    const bool walked = ForEachWatchedFile(
        [this](const PolledFileKey& path, std::filesystem::file_time_type lastWrite)
        { RecordScannedFile(path, lastWrite); });
    if (!walked)
        return;
    m_LastWholeScan = m_ScanNumber;
    m_LostEventsRescanOwed = false;
    ReportScanChanges(false);
}

void FileWatcher::BeginScan()
{
    ++m_ScanNumber;
    m_ScanModified.clear();
    m_ScanAppeared.clear();
    m_ScanAppearedByIdentity.clear();
}

void FileWatcher::RecordAppearedFile(const PolledFileKey& path, std::filesystem::file_time_type lastWrite)
{
    const PolledFile scanned{lastWrite, ReadFileIdentity(path), m_ScanNumber};
    // The first file with an identity wins: hard links share one.
    if (scanned.Identity.Valid)
        m_ScanAppearedByIdentity.emplace(scanned.Identity, m_ScanAppeared.size());
    m_ScanAppeared.push_back(AppearedFile{path, scanned, false});
}

void FileWatcher::RecordScannedFile(const PolledFileKey& path, std::filesystem::file_time_type lastWrite)
{
    const auto previous = m_PolledFiles.find(path);
    if (previous == m_PolledFiles.end())
    {
        RecordAppearedFile(path, lastWrite);
        return;
    }

    previous->second.LastScan = m_ScanNumber;
    if (previous->second.LastWrite == lastWrite)
        return;
    m_ScanModified.push_back(ModifiedFile{&*previous, PolledFile{lastWrite, ReadFileIdentity(path), m_ScanNumber}});
}

void FileWatcher::ReportScanChanges(bool inScanFoldersOnly)
{
    ReportModifiedFiles();
    ReportGoneFiles(inScanFoldersOnly);
    ReportAppearedFiles();
}

void FileWatcher::ReportModifiedFiles()
{
    for (const ModifiedFile& modified : m_ScanModified)
    {
        modified.Entry->second = modified.Scanned;
        FileChangeEvent event;
        event.Path = modified.Entry->first;
        event.Type = FileChangeType::Modified;
        event.Timestamp = modified.Scanned.LastWrite;
        NotifyFileChange(event);
    }
}

void FileWatcher::ReportGoneFiles(bool inScanFoldersOnly)
{
#ifndef PLATFORM_WINDOWS
    // A file that the scan did not read keeps its entry: mark it as found, so the gone pass skips it.
    if (inScanFoldersOnly)
    {
        for (auto& [path, polled] : m_PolledFiles)
        {
            if (polled.LastScan != m_ScanNumber && !IsInScanFolders(path))
                polled.LastScan = m_ScanNumber;
        }
    }
#else
    (void)inScanFoldersOnly;
#endif
    // Every path the previous scan saw that is gone now. The file at a new path in this scan is
    // a rename; anything else is deleted, until a later scan finds the file. A scan can miss a path that has a file:
    // a link without its target, or the old spelling on a filesystem that ignores case.
    bool anyGone = false;
    for (auto& [path, polled] : m_PolledFiles)
    {
        const bool found = polled.LastScan == m_ScanNumber;
        // A file that moves during the scan can be found at its old path and at its new one, and so can a file whose
        // old folder this scan did not read.
        AppearedFile* const moved = FindNewPathOf(path, polled);
        if (moved == nullptr && (found || !IsNoFileAt(path)))
        {
            polled.LastScan = m_ScanNumber;
            continue;
        }
        anyGone = true;
        if (moved != nullptr)
        {
            // Drops the entry below, also when the scan found the old path.
            polled.LastScan = 0;
            ReportMove(path, *moved);
            continue;
        }
        FileChangeEvent event;
        event.Path = path;
        event.Type = FileChangeType::Deleted;
        event.Timestamp = std::filesystem::file_time_type::clock::now();
        HoldDeletedEvent(event, polled);
    }

    if (anyGone)
        erase_if(m_PolledFiles, [this](const auto& entry) { return entry.second.LastScan != m_ScanNumber; });
}

void FileWatcher::ReportAppearedFiles()
{
    // A path that came back is a replaced file, whatever became of the file that was there.
    if (!m_PendingDeletedEvents.empty())
    {
        for (const AppearedFile& appeared : m_ScanAppeared)
            m_PendingDeletedEvents.erase(appeared.Path);
    }

    // The files that an earlier scan missed.
    for (auto held = m_PendingDeletedEvents.begin(); held != m_PendingDeletedEvents.end();)
    {
        AppearedFile* const moved = FindNewPathOf(SnapshotKeyOf(held->first), held->second.File);
        if (moved == nullptr)
        {
            ++held;
            continue;
        }
        const std::filesystem::path oldPath = held->first;
        held = m_PendingDeletedEvents.erase(held);
        ReportMove(oldPath, *moved);
    }

    for (AppearedFile& appeared : m_ScanAppeared)
    {
        if (!appeared.IsRenameTarget)
        {
            FileChangeEvent event;
            event.Path = appeared.Path;
            event.Type = FileChangeType::Created;
            event.Timestamp = appeared.Scanned.LastWrite;
            NotifyFileChange(event);
        }
        m_PolledFiles.insert_or_assign(std::move(appeared.Path), appeared.Scanned);
    }
}

FileWatcher::AppearedFile* FileWatcher::FindNewPathOf(const PolledFileKey& oldPath, const PolledFile& file)
{
    if (m_ScanAppearedByIdentity.empty() || !file.Identity.Valid)
        return nullptr;
    const auto found = m_ScanAppearedByIdentity.find(file.Identity);
    if (found == m_ScanAppearedByIdentity.end() || !file.IsMovedTo(m_ScanAppeared[found->second].Scanned))
        return nullptr;
    AppearedFile& appeared = m_ScanAppeared[found->second];
    return HasLeftFor(oldPath, appeared.Path) ? &appeared : nullptr;
}

void FileWatcher::ReportMove(const std::filesystem::path& oldPath, AppearedFile& moved)
{
    moved.IsRenameTarget = true;
    m_ScanAppearedByIdentity.erase(moved.Scanned.Identity);

    FileChangeEvent event;
    event.Path = moved.Path;
    event.OldPath = oldPath;
    event.Type = FileChangeType::Renamed;
    event.Timestamp = moved.Scanned.LastWrite;
    Logger::Log::Debug("FileWatcher: '{}' -> '{}' paired as a rename by file identity",
                       PathToUtf8(event.OldPath), PathToUtf8(event.Path));
    NotifyFileChange(event);
}

void FileWatcher::HoldDeletedEvent(const FileChangeEvent& event, const PolledFile& file)
{
    if (!m_Callback || !ShouldWatchFile(event.Path))
        return;

    // A replace-rename (or a delete-then-rewrite save) makes the path reappear within the hold
    // window, and tearing down the asset's registration in between would lose
    // its identity. ProcessReadyDebouncedEvents fires the survivors.
    const auto now = std::chrono::steady_clock::now();
    m_PendingEvents.erase(event.Path);
    m_LastEventTimes[event.Path] = now;
    m_PendingDeletedEvents[event.Path] = {event, file, m_ScanNumber, now + kDeletedEventHold, 0};
}

std::optional<std::filesystem::path> FileWatcher::TakeHeldDeletedOf(const std::filesystem::path& newPath,
                                                                    const PolledFile& file)
{
    const auto held = std::find_if(m_PendingDeletedEvents.begin(), m_PendingDeletedEvents.end(),
                                   [&](const auto& entry)
                                   {
                                       return entry.first != newPath && entry.second.File.IsMovedTo(file) &&
                                              HasLeftFor(entry.first, newPath);
                                   });
    if (held == m_PendingDeletedEvents.end())
        return std::nullopt;
    std::filesystem::path oldPath = held->first;
    m_PendingDeletedEvents.erase(held);
    return oldPath;
}

bool FileWatcher::IsNewPathRuledOut([[maybe_unused]] const PendingDeletedEvent& held) const
{
#ifdef PLATFORM_WINDOWS
    // The platform reports the new path itself, right after the removal, unless that event was lost.
    if (!m_LostEventsRescanOwed)
        return true;
#endif
    // Under a root that is gone no scan can look for a new path.
    return m_LastWholeScan > held.MissedInScan || held.ScansStarted >= kMaxScansOfAHold || m_WatchDirectoryMissing;
}

std::vector<FileChangeEvent> FileWatcher::TakeCertainDeletes()
{
    const auto now = std::chrono::steady_clock::now();
    std::vector<PendingDeletedEvent> due;
    for (auto held = m_PendingDeletedEvents.begin(); held != m_PendingDeletedEvents.end();)
    {
        if (now < held->second.Deadline || !IsNewPathRuledOut(held->second))
        {
            ++held;
            continue;
        }
        due.push_back(std::move(held->second));
        held = m_PendingDeletedEvents.erase(held);
    }
    if (due.empty())
        return {};

    const auto uncertain = std::stable_partition(due.begin(), due.end(), [](const PendingDeletedEvent& held)
                                                 { return IsNoFileAt(held.Event.Path); });
    // The root is the last look: under a root that goes meanwhile no path has a file.
    const bool isTreeThere = IsWatchedTreeThere();
    const auto firstKept = isTreeThere ? uncertain : due.begin();
    for (auto kept = firstKept; kept != due.end(); ++kept)
    {
        // A deleted folder has no entry.
        if (kept->File.Identity.Valid)
            m_PolledFiles.try_emplace(SnapshotKeyOf(kept->Event.Path), kept->File);
    }
    // A platform that reports each change makes no scan by itself. A root that comes back is scanned.
    if (isTreeThere && firstKept != due.end())
        OweRescan();

    std::vector<FileChangeEvent> deleted;
    deleted.reserve(static_cast<size_t>(firstKept - due.begin()));
    for (auto gone = due.begin(); gone != firstKept; ++gone)
        deleted.push_back(std::move(gone->Event));
    return deleted;
}

bool FileWatcher::IsWatchedTreeThere()
{
    std::error_code ec;
    if (!std::filesystem::exists(m_WatchDirectory, ec) || ec)
        return false;
    const bool isEmpty = std::filesystem::is_empty(m_WatchDirectory, ec);
    if (ec)
        return false;
    const uint64 volume = ReadFileIdentity(m_WatchDirectory).Volume;
    if (!isEmpty)
        m_TreeVolume = volume;
    return volume == m_TreeVolume;
}

void FileWatcher::LookForNewPathsOfDueDeletes()
{
    const auto now = std::chrono::steady_clock::now();
    const bool scanDue = std::any_of(m_PendingDeletedEvents.begin(), m_PendingDeletedEvents.end(),
                                     [&](const auto& entry)
                                     { return now >= entry.second.Deadline && !IsNewPathRuledOut(entry.second); });
    if (scanDue && !m_LostEventsRescanOwed && CheckWatchRootPresent())
        ScanWholeTree();
}

void FileWatcher::NotifyFileChangeDebounced(const FileChangeEvent& event)
{
    if (!m_Callback)
        return;

    const auto now = std::chrono::steady_clock::now();

    // Preserve semantics for Created/Renamed and ensure oldPath isn't lost:
    // only debounce Modified events.
    if (event.Type != FileChangeType::Modified)
    {
        // The path reappeared — this was a replacement, not a deletion.
        if (m_PendingDeletedEvents.erase(event.Path) > 0)
        {
            Logger::Log::Debug("FileWatcher: '{}' reappeared before its Deleted fired "
                               "(replace-rename); suppressing the delete",
                               PathToUtf8(event.Path));
        }

        // Drop any pending debounced Modified event for this path (and oldPath for rename)
        m_PendingEvents.erase(event.Path);
        if (!event.OldPath.empty())
        {
            m_PendingEvents.erase(event.OldPath);
        }

        m_LastEventTimes[event.Path] = now;
        if (!event.OldPath.empty())
        {
            m_LastEventTimes[event.OldPath] = now;
        }

        m_Callback(event);
        return;
    }

    // A Modified event also proves the path exists again (Created records can
    // be coalesced away) — cancel any held Deleted for it.
    if (m_PendingDeletedEvents.erase(event.Path) > 0)
    {
        Logger::Log::Debug("FileWatcher: '{}' reappeared before its Deleted fired "
                           "(replace-rename); suppressing the delete",
                           PathToUtf8(event.Path));
    }

    // Debounce Modified events to prevent multiple triggers.
    bool shouldSchedule = false;
    bool shouldFireNow = false;
    auto& lastEventTime = m_LastEventTimes[event.Path];
    if (now - lastEventTime < DEBOUNCE_DELAY)
    {
        shouldSchedule = true;
    }
    else
    {
        lastEventTime = now;
        shouldFireNow = true;
    }

    if (shouldSchedule)
    {
        Logger::Log::Debug("Debouncing file change event for: {} (too soon)", PathToUtf8(event.Path));
        m_PendingEvents[event.Path] = now + DEBOUNCE_DELAY;
        return;
    }

    if (shouldFireNow)
    {
        Logger::Log::Debug("File change event passed debounce check: {}", PathToUtf8(event.Path));
        m_Callback(event);
    }
}

void FileWatcher::ProcessReadyDebouncedEvents()
{
    if (m_PendingEvents.empty() && m_PendingDeletedEvents.empty())
        return;
    LookForNewPathsOfDueDeletes();

    auto now = std::chrono::steady_clock::now();
    std::vector<std::filesystem::path> readyEvents;

    for (auto it = m_PendingEvents.begin(); it != m_PendingEvents.end();)
    {
        if (now >= it->second)
        {
            readyEvents.push_back(it->first);
            it = m_PendingEvents.erase(it);
        }
        else
        {
            ++it;
        }
    }

    for (const auto& path : readyEvents)
    {
        if (m_Callback && ShouldWatchFile(path))
        {
            FileChangeEvent event;
            event.Path = path;
            event.Type = FileChangeType::Modified;
            event.Timestamp = std::filesystem::file_time_type::clock::now();

            Logger::Log::Debug("Firing debounced file change event: {}", PathToUtf8(path));

            m_LastEventTimes[path] = now;
            m_Callback(event);
        }
    }

    for (const FileChangeEvent& event : TakeCertainDeletes())
    {
        if (m_Callback && ShouldWatchFile(event.Path))
        {
            Logger::Log::Debug("Firing held Deleted event: {}", PathToUtf8(event.Path));
            m_LastEventTimes[event.Path] = now;
            m_Callback(event);
        }
    }
}

} // namespace GameEngine
