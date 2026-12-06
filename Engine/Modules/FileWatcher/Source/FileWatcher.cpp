#include "FileWatcher/FileWatcher.h"
#include "Logger/Logger.h"
#include "Platform/Thread.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <string_view>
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

    // Start watching thread
    m_Watching = true;
    m_WatchThread = std::thread(&FileWatcher::WatchingThread, this);

    Logger::Log::Debug("Started watching directory: {} (recursive: {})",
                       PathToUtf8(directory), recursive);
    return true;
}

void FileWatcher::StopWatching()
{
    if (!m_WatchThread.joinable())
    {
        m_PendingEvents.clear();
        m_LostEventsRescanOwed = false;
#ifdef PLATFORM_WINDOWS
        m_PendingRenameOldPath.clear();
        m_HasPendingRenameOldPath = false;
#endif
        return;
    }

    Logger::Log::Debug("Stopping file watcher");

    // RequestStop ends every wait in the watch loops at once: the timed and notice loops wait on m_WakeCv,
    // the Windows loop also on m_StopEvent. Stop returns after a running callback; a new wait must end on it too.
    RequestStop();
    m_WatchThread.join();

    m_Watching = false;

    // The watch thread has exited, so its pending state is safe to clear.
    m_PendingEvents.clear();
    m_LostEventsRescanOwed = false;
#ifdef PLATFORM_WINDOWS
    m_PendingRenameOldPath.clear();
    m_HasPendingRenameOldPath = false;
#endif

    Logger::Log::Debug("File watcher stopped");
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
    // The engine's own persistence files: watching them makes a feedback loop.
    if (fileName == "AssetDatabase.assetdb" || fileName == "AssetDatabase.assetdb.tmp")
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
        Logger::Log::Error("❌ Failed to open directory for watching: {} (error: {})", PathToUtf8(m_WatchDirectory), error);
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

        // Skip if this is in an excluded directory OR the specific file is filtered
        // (build artifacts, persistence .tmp files, hidden files, etc.). ShouldWatchFile
        // catches file-level exclusions that ShouldExcludeDirectory doesn't (e.g.
        // AssetDatabase.assetdb.tmp in the watch root itself).
        if (ShouldExcludeDirectory(filePath) || !ShouldWatchFile(filePath))
        {
            // Avoid log spam: excluded paths (build output, .tmp files, etc.) can
            // change very frequently and are not interesting to the asset system.
        }
        else
        {
            auto emit = [this](FileChangeEvent& event)
            {
                Logger::Log::Debug("Windows file change detected: {} ({})",
                                   PathToUtf8(event.Path), static_cast<int>(event.Type));
                NotifyReportedChange(event);
            };

            const auto nowTs = std::filesystem::file_time_type::clock::now();

            switch (info->Action)
            {
            case FILE_ACTION_ADDED:
            {
                FileChangeEvent event;
                event.Path = filePath;
                event.Type = FileChangeType::Created;
                event.Timestamp = nowTs;
                emit(event);
                break;
            }
            case FILE_ACTION_REMOVED:
            {
                FileChangeEvent event;
                event.Path = filePath;
                event.Type = FileChangeType::Deleted;
                event.Timestamp = nowTs;
                emit(event);
                break;
            }
            case FILE_ACTION_MODIFIED:
            {
                FileChangeEvent event;
                event.Path = filePath;
                event.Type = FileChangeType::Modified;
                event.Timestamp = nowTs;
                emit(event);
                break;
            }
            case FILE_ACTION_RENAMED_OLD_NAME:
            {
                // Store for pairing with FILE_ACTION_RENAMED_NEW_NAME.
                // If an old name is already pending (unexpected), flush it as a delete
                // so the system does not get stuck with a stale pending path.
                if (m_HasPendingRenameOldPath && !m_PendingRenameOldPath.empty())
                {
                    FileChangeEvent flush;
                    flush.Path = m_PendingRenameOldPath;
                    flush.Type = FileChangeType::Deleted;
                    flush.Timestamp = nowTs;
                    emit(flush);
                }
                m_PendingRenameOldPath = filePath;
                m_HasPendingRenameOldPath = true;
                break;
            }
            case FILE_ACTION_RENAMED_NEW_NAME:
            {
                FileChangeEvent event;
                event.Path = filePath;
                event.Type = FileChangeType::Renamed;
                event.Timestamp = nowTs;
                if (m_HasPendingRenameOldPath)
                {
                    event.OldPath = m_PendingRenameOldPath;
                    m_PendingRenameOldPath.clear();
                    m_HasPendingRenameOldPath = false;
                }
                emit(event);
                break;
            }
            default:
            {
                // Treat unknown actions as modified.
                FileChangeEvent event;
                event.Path = filePath;
                event.Type = FileChangeType::Modified;
                event.Timestamp = nowTs;
                emit(event);
                break;
            }
            }
        }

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
}
#endif

#ifdef PLATFORM_WINDOWS
bool FileWatcher::ForEachWatchedFile(
    FunctionRef<void(const std::filesystem::path&, std::filesystem::file_time_type)> visit)
{
    // A stop is checked at every entry: a walk of a large tree takes hundreds of
    // milliseconds, and StopWatching waits for the walk.
    m_DirectoriesOpened.fetch_add(1, std::memory_order_relaxed);
    if (m_Recursive)
    {
        std::filesystem::recursive_directory_iterator iter(m_WatchDirectory);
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

    for (const auto& entry : std::filesystem::directory_iterator(m_WatchDirectory))
    {
        if (m_ShouldStop.load(std::memory_order_relaxed))
            return false;
        if (entry.is_regular_file() && ShouldWatchFile(entry.path()))
            visit(entry.path(), entry.last_write_time());
    }
    return true;
}
#else
bool FileWatcher::ForEachWatchedFile(
    FunctionRef<void(const std::filesystem::path&, std::filesystem::file_time_type)> visit)
{
    return ForEachWatchedFileUnder({}, true, visit);
}

bool FileWatcher::ForEachWatchedFileUnder(
    const std::filesystem::path& folder, bool wholeSubtree,
    FunctionRef<void(const std::filesystem::path&, std::filesystem::file_time_type)> visit)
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

        std::error_code error;
        if (type == DirectoryTreeWalk::EntryType::Symlink)
        {
            // A link to a file is watched as that file. The walk does not follow a link to a directory.
            const std::filesystem::file_status target = std::filesystem::status(walk.CurrentPath(), error);
            if (error && target.type() != std::filesystem::file_type::not_found)
                throw std::filesystem::filesystem_error("status", walk.CurrentPath(), error);
            if (!std::filesystem::is_regular_file(target))
                continue;
        }
        else if (type != DirectoryTreeWalk::EntryType::RegularFile)
        {
            continue;
        }

        if (!IsWatchedFileName(walk.CurrentName()) ||
            IsExcludedRelativePath(walk.CurrentRelativePath(), m_ExclusionScratch))
            continue;
        const std::filesystem::file_time_type lastWrite = std::filesystem::last_write_time(walk.CurrentPath(), error);
        // A file removed after its folder was listed is gone, as a file that was not listed.
        if (error == std::errc::no_such_file_or_directory)
            continue;
        if (error)
            throw std::filesystem::filesystem_error("last_write_time", walk.CurrentPath(), error);
        visit(walk.CurrentPath(), lastWrite);
    }
    return true;
}
#endif

void FileWatcher::SnapshotWatchedFiles()
{
    ForEachWatchedFile([this](const std::filesystem::path& path, std::filesystem::file_time_type lastWrite) {
        m_PolledFiles[path] = PolledFile{lastWrite, ReadFileIdentity(path), 0};
    });
}

void FileWatcher::NotifyReportedChange(const FileChangeEvent& event)
{
    // The snapshot holds what subscribers have been told, recorded before they
    // are told: a write that lands after the record moves the timestamp, so a
    // later rescan still reports it. A path with no entry of its own is, in the
    // common case, a directory: the platform reports a directory renamed or
    // deleted as one event, and the files under it move or go with it.
    if (!event.OldPath.empty() && m_PolledFiles.erase(event.OldPath) == 0)
        MoveSnapshotEntriesUnder(event.OldPath, event.Path);
    if (event.Type == FileChangeType::Deleted)
    {
        if (m_PolledFiles.erase(event.Path) == 0)
            EraseSnapshotEntriesUnder(event.Path);
    }
    else
    {
        std::error_code ec;
        const std::filesystem::file_status status = std::filesystem::status(event.Path, ec);
        if (!std::filesystem::exists(status))
        {
            // Gone again already. Subscribers are about to hear the path exists,
            // so it keeps an entry with no timestamp, and a rescan that finds it
            // missing reports the deletion.
            m_PolledFiles[event.Path] = PolledFile{std::filesystem::file_time_type::min(), FileIdentity{}, 0};
        }
        else if (std::filesystem::is_regular_file(status))
        {
            const auto lastWrite = std::filesystem::last_write_time(event.Path, ec);
            m_PolledFiles[event.Path] =
                PolledFile{ec ? std::filesystem::file_time_type::min() : lastWrite, ReadFileIdentity(event.Path), 0};
        }
        // A directory gets no entry: a scan sees files only. So the files in a
        // directory that appears are reported by a rescan as created.
    }
    NotifyFileChange(event);
}

void FileWatcher::MoveSnapshotEntriesUnder(const std::filesystem::path& oldDirectory,
                                           const std::filesystem::path& newDirectory)
{
    std::vector<std::pair<std::filesystem::path, PolledFile>> moved;
    for (auto it = m_PolledFiles.begin(); it != m_PolledFiles.end();)
    {
        const std::filesystem::path relative = RelativePathUnderRoot(it->first, oldDirectory);
        if (relative.empty())
        {
            ++it;
            continue;
        }
        // Renaming a directory keeps its files' timestamps and identities.
        moved.emplace_back(newDirectory / relative, it->second);
        it = m_PolledFiles.erase(it);
    }
    for (auto& [path, polled] : moved)
        m_PolledFiles[std::move(path)] = polled;
}

void FileWatcher::EraseSnapshotEntriesUnder(const std::filesystem::path& directory)
{
    erase_if(m_PolledFiles, [&directory](const auto& entry)
             { return !RelativePathUnderRoot(entry.first, directory).empty(); });
}

void FileWatcher::RescanAfterLostEvents()
{
    Logger::Log::Warning("FileWatcher: change events under '{}' were lost; rescanning to report what changed",
                         PathToUtf8(m_WatchDirectory));
#ifdef PLATFORM_WINDOWS
    // An old name still waiting for its new one may have lost it. The rescan
    // reports that rename, or the deletion, itself.
    m_PendingRenameOldPath.clear();
    m_HasPendingRenameOldPath = false;
#endif
    try
    {
        PollOnce();
        m_LostEventsRescanOwed = false;
    }
    catch (const std::filesystem::filesystem_error& e)
    {
        // A walk fails when a directory vanishes or cannot be read under it,
        // which is likely while the burst of changes that overflowed the
        // platform's buffer is still landing. A failed walk reports nothing, so
        // walking again reports every change once.
        m_LostEventsRescanOwed = true;
        m_LastOwedRescanWalk = std::chrono::steady_clock::now();
        Logger::Log::Warning("FileWatcher: rescan of '{}' failed ({}); while the watcher is idle it walks again "
                             "once per poll interval, until a walk succeeds",
                             PathToUtf8(m_WatchDirectory), e.what());
    }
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
    m_LostEventsRescanOwed = false;
    Logger::Log::Info("FileWatcher: the rescan of '{}' owed since events were lost has reported what changed",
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
    ++m_ScanNumber;
    m_ScanModified.clear();
    m_ScanAppeared.clear();
    m_ScanAppearedByIdentity.clear();
    const auto record = [this](const std::filesystem::path& path, std::filesystem::file_time_type lastWrite)
    { RecordScannedFile(path, lastWrite); };
    for (const ScanFolder& folder : m_ScanFolders)
    {
        if (!ForEachWatchedFileUnder(folder.Relative, folder.WholeSubtree, record))
            return;
    }
    ReportScanChanges(true);
}

bool FileWatcher::IsInScanFolders(const std::filesystem::path& path) const
{
    // The walk and m_WatchDirectory / Relative spell a folder the same way, so a text compare
    // is exact. It runs once per snapshot file per scan, so it allocates nothing.
    const std::string_view text = path.native();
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
    for (const auto& held : m_PendingDeletedEvents)
        earliest = std::min(earliest, held.second.Deadline);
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
    ++m_ScanNumber;
    m_ScanModified.clear();
    m_ScanAppeared.clear();
    m_ScanAppearedByIdentity.clear();
    const bool walked = ForEachWatchedFile(
        [this](const std::filesystem::path& path, std::filesystem::file_time_type lastWrite)
        { RecordScannedFile(path, lastWrite); });
    if (!walked)
        return;
    ReportScanChanges(false);
}

void FileWatcher::RecordScannedFile(const std::filesystem::path& path, std::filesystem::file_time_type lastWrite)
{
    const auto previous = m_PolledFiles.find(path);
    if (previous == m_PolledFiles.end())
    {
        const PolledFile scanned{lastWrite, ReadFileIdentity(path), m_ScanNumber};
        // The first file with an identity wins: hard links share one.
        if (scanned.Identity.Valid)
            m_ScanAppearedByIdentity.emplace(scanned.Identity, m_ScanAppeared.size());
        m_ScanAppeared.push_back(AppearedFile{path, scanned, false});
        return;
    }

    previous->second.LastScan = m_ScanNumber;
    if (previous->second.LastWrite == lastWrite)
        return;
    m_ScanModified.push_back(ModifiedFile{&*previous, PolledFile{lastWrite, ReadFileIdentity(path), m_ScanNumber}});
}

void FileWatcher::ReportScanChanges(bool inScanFoldersOnly)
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
    for (const ModifiedFile& modified : m_ScanModified)
    {
        modified.Entry->second = modified.Scanned;
        FileChangeEvent event;
        event.Path = modified.Entry->first;
        event.Type = FileChangeType::Modified;
        event.Timestamp = modified.Scanned.LastWrite;
        NotifyFileChange(event);
    }

    // Every path the previous scan saw that is gone now. Its identity showing
    // up under a new path in this scan, with the timestamp it had, is a
    // rename; anything else was deleted. The timestamp is part of the match
    // because an inode is not unique over time: ext4 and xfs hand a deleted
    // file's inode to the next file created, so within one poll "delete A,
    // create B" can present B under A's identity. rename() preserves mtime
    // and a new file has a new one, so a mismatch falls through to
    // Deleted + Created; a rename followed by an edit inside one poll takes
    // that path too, which is what every poll reported before pairing.
    bool anyGone = false;
    for (const auto& [path, polled] : m_PolledFiles)
    {
        if (polled.LastScan == m_ScanNumber)
            continue;
        anyGone = true;

        FileChangeEvent event;
        auto renamedTo = polled.Identity.Valid ? m_ScanAppearedByIdentity.find(polled.Identity)
                                               : m_ScanAppearedByIdentity.end();
        if (renamedTo != m_ScanAppearedByIdentity.end() &&
            m_ScanAppeared[renamedTo->second].Scanned.LastWrite != polled.LastWrite)
        {
            renamedTo = m_ScanAppearedByIdentity.end();
        }
        if (renamedTo != m_ScanAppearedByIdentity.end())
        {
            AppearedFile& renamed = m_ScanAppeared[renamedTo->second];
            renamed.IsRenameTarget = true;
            event.Path = renamed.Path;
            event.OldPath = path;
            event.Type = FileChangeType::Renamed;
            event.Timestamp = renamed.Scanned.LastWrite;
            m_ScanAppearedByIdentity.erase(renamedTo);
            Logger::Log::Debug("FileWatcher: '{}' -> '{}' paired as a rename by file identity",
                               PathToUtf8(event.OldPath), PathToUtf8(event.Path));
        }
        else
        {
            event.Path = path;
            event.Type = FileChangeType::Deleted;
            event.Timestamp = std::filesystem::file_time_type::clock::now();
        }
        NotifyFileChange(event);
    }
    if (anyGone)
        erase_if(m_PolledFiles, [this](const auto& entry) { return entry.second.LastScan != m_ScanNumber; });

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

void FileWatcher::NotifyFileChangeDebounced(const FileChangeEvent& event)
{
    if (!m_Callback)
        return;

    const auto now = std::chrono::steady_clock::now();

    // Hold Deleted events instead of firing them: a replace-rename (or a
    // delete-then-rewrite save) makes the path reappear within the hold
    // window, and tearing down the asset's registration in between would lose
    // its identity. ProcessReadyDebouncedEvents fires the survivors.
    if (event.Type == FileChangeType::Deleted)
    {
        m_PendingEvents.erase(event.Path);
        m_LastEventTimes[event.Path] = now;
        m_PendingDeletedEvents[event.Path] = {event, now + kDeletedEventHold};
        return;
    }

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

    // Held Deleted events that survived the hold window are real deletions.
    std::vector<FileChangeEvent> readyDeleted;
    for (auto it = m_PendingDeletedEvents.begin(); it != m_PendingDeletedEvents.end();)
    {
        if (now >= it->second.Deadline)
        {
            readyDeleted.push_back(it->second.Event);
            it = m_PendingDeletedEvents.erase(it);
        }
        else
        {
            ++it;
        }
    }

    for (const auto& event : readyDeleted)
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
