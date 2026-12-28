#include "VCSIntegration/VCSCommandExecutor.h"
#include "VCSExternalDiffScratch.h"

#include "Core/ApplicationPaths.h"
#include "Logger/Logger.h"
#include "Platform/Process.h"
#include "Platform/Shell.h"
#include "Types/ParseNumber.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <string>
#include <system_error>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace GameEngine::VCS
{
namespace
{

constexpr const char* kAppCacheFolderName = "GameEngine";
constexpr const char* kScratchFolderName = "VcsDiff";
constexpr std::string_view kOriginalMarker = "-original_";
constexpr int kMaxCreateAttempts = 64;
constexpr std::size_t kMaxWriteChunkBytes = 64u * 1024u * 1024u;

enum class ExclusiveWriteOutcome
{
    Succeeded,
    AlreadyExists,
    Failed
};

// Returns the owning process id from `<pid>-<seq>-original_<name>`, or nullopt for any other name.
std::optional<uint64_t> ParseExternalDiffOwnerPid(std::string_view fileName)
{
    const std::size_t firstDash = fileName.find('-');
    if (firstDash == std::string_view::npos || firstDash == 0)
        return std::nullopt;

    const std::string_view pidText = fileName.substr(0, firstDash);
    const std::optional<uint64_t> pid = ParseUnsigned(pidText);
    if (!pid || *pid == 0 || *pid > static_cast<uint64_t>(std::numeric_limits<int>::max()))
        return std::nullopt;

    const std::string_view afterPid = fileName.substr(firstDash + 1);
    const std::size_t markerPos = afterPid.find(kOriginalMarker);
    if (markerPos == std::string_view::npos || markerPos == 0)
        return std::nullopt;

    const std::string_view seqText = afterPid.substr(0, markerPos);
    if (!ParseUnsigned(seqText).has_value())
        return std::nullopt;

    const std::string_view tail = afterPid.substr(markerPos + kOriginalMarker.size());
    if (tail.empty())
        return std::nullopt;

    return *pid;
}

bool PrepareScratchDirectory(const std::filesystem::path& targetDir, std::string& errorReason)
{
    if (targetDir.empty())
    {
        errorReason = "scratch directory path is empty";
        return false;
    }

#if defined(_WIN32)
    std::error_code dirEc;
    std::filesystem::create_directories(targetDir, dirEc);
    if (dirEc)
    {
        errorReason = dirEc.message();
        return false;
    }

    const DWORD attrs = ::GetFileAttributesW(targetDir.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES)
    {
        const DWORD attrError = ::GetLastError();
        errorReason = std::system_category().message(static_cast<int>(attrError));
        return false;
    }
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
    {
        errorReason = "scratch directory path is a symbolic link or reparse point";
        return false;
    }
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0)
    {
        errorReason = "path exists and is not a directory";
        return false;
    }
    return true;
#else
    const std::filesystem::path parentDir = targetDir.parent_path();
    if (!parentDir.empty() && parentDir != targetDir)
    {
        std::error_code parentEc;
        std::filesystem::create_directories(parentDir, parentEc);
        if (parentEc)
        {
            errorReason = parentEc.message();
            return false;
        }
    }

    if (::mkdir(targetDir.c_str(), S_IRWXU) == 0)
        return true;

    const int mkdirErrno = errno;
    if (mkdirErrno != EEXIST)
    {
        errorReason = std::generic_category().message(mkdirErrno);
        return false;
    }

    struct stat st{};
    if (::lstat(targetDir.c_str(), &st) != 0)
    {
        const int statErrno = errno;
        errorReason = std::generic_category().message(statErrno);
        return false;
    }
    if (S_ISLNK(st.st_mode))
    {
        errorReason = "scratch directory path is a symbolic link";
        return false;
    }
    if (!S_ISDIR(st.st_mode))
    {
        errorReason = "path exists and is not a directory";
        return false;
    }
    if (st.st_uid != ::geteuid())
    {
        errorReason = "scratch directory is not owned by the current user";
        return false;
    }
    return true;
#endif
}

ExclusiveWriteOutcome CreateAndWriteExclusiveFile(const std::filesystem::path& candidatePath,
                                                  std::string_view originalContent,
                                                  std::string& errorReason)
{
#if defined(_WIN32)
    const HANDLE fileHandle = ::CreateFileW(
        candidatePath.c_str(),
        GENERIC_WRITE,
        0,
        nullptr,
        CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT,
        nullptr);
    if (fileHandle == INVALID_HANDLE_VALUE)
    {
        const DWORD openError = ::GetLastError();
        errorReason = std::system_category().message(static_cast<int>(openError));
        if (openError == ERROR_FILE_EXISTS || openError == ERROR_ALREADY_EXISTS)
            return ExclusiveWriteOutcome::AlreadyExists;
        return ExclusiveWriteOutcome::Failed;
    }

    std::size_t bytesWritten = 0;
    while (bytesWritten < originalContent.size())
    {
        const std::size_t remaining = originalContent.size() - bytesWritten;
        const DWORD chunkSize = static_cast<DWORD>(std::min(remaining, kMaxWriteChunkBytes));
        DWORD written = 0;
        if (!::WriteFile(fileHandle, originalContent.data() + bytesWritten, chunkSize, &written, nullptr))
        {
            const DWORD writeError = ::GetLastError();
            errorReason = std::system_category().message(static_cast<int>(writeError));
            ::CloseHandle(fileHandle);
            std::error_code removeEc;
            std::filesystem::remove(candidatePath, removeEc);
            return ExclusiveWriteOutcome::Failed;
        }
        if (written == 0)
        {
            errorReason = "short write made no progress";
            ::CloseHandle(fileHandle);
            std::error_code removeEc;
            std::filesystem::remove(candidatePath, removeEc);
            return ExclusiveWriteOutcome::Failed;
        }
        bytesWritten += static_cast<std::size_t>(written);
    }

    if (!::CloseHandle(fileHandle))
    {
        const DWORD closeError = ::GetLastError();
        errorReason = std::system_category().message(static_cast<int>(closeError));
        std::error_code removeEc;
        std::filesystem::remove(candidatePath, removeEc);
        return ExclusiveWriteOutcome::Failed;
    }

    return ExclusiveWriteOutcome::Succeeded;
#else
    int openFlags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW;
#if defined(O_CLOEXEC)
    openFlags |= O_CLOEXEC;
#endif

    int fd = -1;
    do
    {
        fd = ::open(candidatePath.c_str(), openFlags, S_IRUSR | S_IWUSR);
    } while (fd < 0 && errno == EINTR);

    if (fd < 0)
    {
        const int openErrno = errno;
        errorReason = std::generic_category().message(openErrno);
        if (openErrno == EEXIST || openErrno == ELOOP)
            return ExclusiveWriteOutcome::AlreadyExists;
        return ExclusiveWriteOutcome::Failed;
    }

    std::size_t bytesWritten = 0;
    while (bytesWritten < originalContent.size())
    {
        const std::size_t remaining = originalContent.size() - bytesWritten;
        const std::size_t chunkSize = std::min(remaining, kMaxWriteChunkBytes);
        const ssize_t written = ::write(fd, originalContent.data() + bytesWritten, chunkSize);
        if (written < 0)
        {
            if (errno == EINTR)
                continue;
            const int writeErrno = errno;
            errorReason = std::generic_category().message(writeErrno);
            (void)::close(fd);
            std::error_code removeEc;
            std::filesystem::remove(candidatePath, removeEc);
            return ExclusiveWriteOutcome::Failed;
        }
        if (written == 0)
        {
            errorReason = "short write made no progress";
            (void)::close(fd);
            std::error_code removeEc;
            std::filesystem::remove(candidatePath, removeEc);
            return ExclusiveWriteOutcome::Failed;
        }
        bytesWritten += static_cast<std::size_t>(written);
    }

    if (::close(fd) != 0)
    {
        const int closeErrno = errno;
        errorReason = std::generic_category().message(closeErrno);
        std::error_code removeEc;
        std::filesystem::remove(candidatePath, removeEc);
        return ExclusiveWriteOutcome::Failed;
    }

    return ExclusiveWriteOutcome::Succeeded;
#endif
}

} // namespace

std::filesystem::path DefaultExternalDiffScratchDirectory()
{
    const std::filesystem::path cacheRoot = ApplicationPaths::GetUserCacheDirectory();
    if (cacheRoot.empty())
        return {};
    return (cacheRoot / kAppCacheFolderName / kScratchFolderName).lexically_normal();
}

std::size_t SweepOrphanedExternalDiffFiles(const std::filesystem::path& scratchDirectory)
{
    if (scratchDirectory.empty())
        return 0;

    std::error_code iterEc;
    std::filesystem::directory_iterator it(scratchDirectory, iterEc);
    if (iterEc)
        return 0;

    const uint64_t selfPid = Platform::GetCurrentProcessId();
    std::size_t removed = 0;
    for (const std::filesystem::directory_iterator end; it != end; it.increment(iterEc))
    {
        if (iterEc)
            break;

        const std::filesystem::directory_entry& entry = *it;
        std::error_code statusEc;
        const std::filesystem::file_status status = entry.symlink_status(statusEc);
        if (statusEc || !std::filesystem::is_regular_file(status))
            continue;

        const std::string fileName = PathToUtf8(entry.path().filename());
        const std::optional<uint64_t> ownerPid = ParseExternalDiffOwnerPid(fileName);
        if (!ownerPid)
            continue;

        if (*ownerPid == selfPid || Platform::IsProcessRunning(static_cast<int>(*ownerPid)))
            continue;

        std::error_code removeEc;
        if (std::filesystem::remove(entry.path(), removeEc))
            ++removed;
    }
    return removed;
}

std::optional<std::filesystem::path> WriteExternalDiffOriginal(const std::filesystem::path& workingFile,
                                                               std::string_view originalContent,
                                                               const std::filesystem::path& scratchDirectory)
{
    std::filesystem::path targetDir = scratchDirectory;
    if (targetDir.empty())
    {
        targetDir = DefaultExternalDiffScratchDirectory();
        if (targetDir.empty())
        {
            Logger::Log::Warning(
                "VCS OpenDiff: failed to resolve user cache directory for external diff scratch files: "
                "check that HOME, XDG_CACHE_HOME, or LOCALAPPDATA is set to a writable folder");
            return std::nullopt;
        }
    }
    targetDir = NormalizeDirectory(targetDir);

    std::string dirError;
    if (!PrepareScratchDirectory(targetDir, dirError))
    {
        Logger::Log::Warning(
            "VCS OpenDiff: failed to prepare external diff scratch directory '{}' ({}): "
            "check permissions and remove any non-directory or symbolic link at that path",
            PathToUtf8(targetDir), dirError);
        return std::nullopt;
    }

    SweepOrphanedExternalDiffFiles(targetDir);

    static std::atomic<uint64_t> s_NextSequence{1};
    const uint64_t pid = Platform::GetCurrentProcessId();

    // Append workingFile.filename() as a path so non-ASCII names stay in native path encoding.
    std::filesystem::path baseName = workingFile.filename();
    if (baseName.empty() || baseName == "." || baseName == "..")
        baseName = "file";

    std::string lastErrorReason;
    for (int attempt = 0; attempt < kMaxCreateAttempts; ++attempt)
    {
        const uint64_t sequence = s_NextSequence.fetch_add(1, std::memory_order_relaxed);
        std::filesystem::path scratchName(std::to_string(pid) + "-" + std::to_string(sequence) + "-original_");
        scratchName += baseName;
        const std::filesystem::path candidatePath = targetDir / scratchName;

        const ExclusiveWriteOutcome outcome =
            CreateAndWriteExclusiveFile(candidatePath, originalContent, lastErrorReason);
        if (outcome == ExclusiveWriteOutcome::Succeeded)
            return candidatePath;
        if (outcome == ExclusiveWriteOutcome::Failed)
        {
            Logger::Log::Warning(
                "VCS OpenDiff: failed to create or write external diff scratch file '{}' ({}): "
                "check free disk space and permissions on the user cache folder",
                PathToUtf8(candidatePath), lastErrorReason);
            return std::nullopt;
        }
    }

    Logger::Log::Warning(
        "VCS OpenDiff: failed to allocate a unique external diff scratch file in '{}' after {} attempts ({}): "
        "remove stale files from the external diff cache folder and retry",
        PathToUtf8(targetDir), kMaxCreateAttempts, lastErrorReason);
    return std::nullopt;
}

bool OpenExternalDiff(const std::filesystem::path& externalDiffTool,
                      const std::filesystem::path& workingFile,
                      std::string_view originalContent,
                      const std::filesystem::path& scratchDirectory)
{
    const std::optional<std::filesystem::path> scratchPath =
        WriteExternalDiffOriginal(workingFile, originalContent, scratchDirectory);
    if (!scratchPath)
        return false;

    const bool launched = Platform::LaunchDetached(
        externalDiffTool, {PathToNativeUtf8(*scratchPath), PathToNativeUtf8(workingFile)});
    if (!launched)
    {
        std::error_code removeEc;
        std::filesystem::remove(*scratchPath, removeEc);
        Logger::Log::Warning(
            "VCS OpenDiff: failed to launch external diff tool '{}': "
            "check the external diff tool path in Version Control settings",
            PathToUtf8(externalDiffTool));
        return false;
    }
    return true;
}

bool OpenExternalDiff(const std::filesystem::path& externalDiffTool,
                      const std::filesystem::path& workingFile,
                      std::string_view originalContent)
{
    return OpenExternalDiff(externalDiffTool, workingFile, originalContent, {});
}

} // namespace GameEngine::VCS
