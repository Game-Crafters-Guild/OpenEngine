#include "GitIntegration.h"
#include "GitCommandExecutor.h"
#include "VCSIntegration/VCSCommandExecutor.h"
#include "VCSIntegration/VCSOperationHelpers.h"
#include "VCSIntegration/VCSPathKey.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <filesystem>
#include <chrono>
#include <sstream>
#include <string_view>
#include <algorithm>
#include <cstdlib>
#include <atomic>
#include <utility>
#if defined(__APPLE__)
#include <thread>
#endif
#include <nlohmann/json.hpp>

namespace GameEngine
{
namespace
{
// The line-end bytes that git prints after a one-line answer.
constexpr std::string_view kLineEndBytes = "\r\n";

// `git status --porcelain --branch` writes this header, never translated, while
// the current branch has no commit. `header` is the text after "## ".
bool IsUnbornBranchHeader(std::string_view header)
{
    return header.starts_with("No commits yet on ");
}

// One entry of `git status --porcelain -z`: the two status letters and the path as git writes it,
// in UTF-8 with '/' and never quoted. The branch header has the status "##" and its text as the path.
struct PorcelainEntry
{
    std::string_view Status;
    std::string_view Path;
};

// Takes the next entry from the front of `output`. A rename or a copy writes its source path as one more
// record after the entry; this takes that record too. Returns false when no entry is left.
bool TakePorcelainEntry(std::string_view& output, PorcelainEntry& entry)
{
    constexpr std::size_t kPathOffset = 3; // "XY "
    while (!output.empty())
    {
        const std::size_t end = output.find('\0');
        const std::string_view record = output.substr(0, end);
        output = end == std::string_view::npos ? std::string_view{} : output.substr(end + 1);
        if (record.size() <= kPathOffset)
            continue;
        entry = {record.substr(0, 2), record.substr(kPathOffset)};
        if (entry.Status != "##" && entry.Status.find_first_of("RC") != std::string_view::npos)
        {
            const std::size_t sourceEnd = output.find('\0');
            output = sourceEnd == std::string_view::npos ? std::string_view{} : output.substr(sourceEnd + 1);
        }
        return true;
    }
    return false;
}

// The field separator of the log format (`%x1f`).
constexpr char kLogFieldSeparator = '\x1f';

// `git rev-parse --quiet --verify <name>` exits with this code, and writes nothing, when the name
// resolves to no object: HEAD does not hold the path, HEAD has no commit, or the HEAD commit or one
// of its trees is missing. The status poll reports a missing commit or tree.
constexpr int kRevParseNoObjectExitCode = 1;

constexpr std::string_view kPushFallbackGuidance =
    "Check the remote connection and the branch's upstream, pull if the remote has newer commits, then push again.";
constexpr std::string_view kPullFallbackGuidance =
    "Check the remote connection and repository status, then try again.";

bool IsAuthenticationFailure(std::string_view errorText, std::string_view outputText)
{
    static constexpr std::string_view kAuthPatterns[] = {
        "could not read username",
        "could not read password",
        "terminal prompts disabled",
        "authentication failed",
        "permission denied (",
        "interactive authentication",
        "logon failed",
        "http basic: access denied",
        "host key verification failed",
    };
    for (const std::string_view pattern : kAuthPatterns)
    {
        if (ContainsIgnoreCase(errorText, pattern) || ContainsIgnoreCase(outputText, pattern))
            return true;
    }
    return false;
}

VCSOperationResult BuildRemoteOperationResult(std::string_view action,
                                              std::string_view gitSubcommand,
                                              const VCSCommandExecutor::Result& cmdResult,
                                              std::string_view fallbackGuidance)
{
    if (cmdResult.success)
        return {VCSOperationOutcome::Succeeded, {}};

    if (cmdResult.stopReason == VCSCommandExecutor::StopReason::Cancelled)
        return {VCSOperationOutcome::Canceled, "Git: " + std::string(action) + " was canceled."};

    if (cmdResult.stopReason == VCSCommandExecutor::StopReason::TimedOut)
    {
        return {VCSOperationOutcome::TimedOut,
                VCS::FormatOperationTimeoutMessage("Git: " + std::string(action), std::nullopt)};
    }

    if (IsAuthenticationFailure(cmdResult.error, cmdResult.output))
    {
        return {VCSOperationOutcome::Failed,
                "Git: " + std::string(action) +
                    " failed because the remote needs authentication, and the Editor cannot show a sign-in prompt. "
                    "Run `git " + std::string(gitSubcommand) +
                    "` once in a terminal in the project folder to sign in (the credential helper keeps the sign-in), "
                    "or use an SSH remote with an SSH agent, then try again."};
    }

    const std::string_view detail = TrimWhitespaceView(FirstLine(cmdResult.error));
    std::string message = "Git: " + std::string(action) + " failed";
    if (!detail.empty())
        message += " (" + std::string(detail) + ")";
    message += ". " + std::string(fallbackGuidance);
    return {VCSOperationOutcome::Failed, std::move(message)};
}
} // namespace

GitIntegration& GitIntegration::GetInstance()
{
    static GitIntegration instance;
    return instance;
}

bool GitIntegration::Initialize(const std::filesystem::path& projectRoot, VCSStatusPollHost& statusPolls,
                                 const std::filesystem::path& gitExecutable)
{
    if (m_IsRepository)
    {
        return true; // Already initialized
    }

    try
    {
        m_ProjectRoot = projectRoot;

        // Use provided git executable or find it
        if (!gitExecutable.empty() && std::filesystem::exists(gitExecutable))
        {
            m_GitExecutable = gitExecutable;
        }
        else
        {
            m_GitExecutable = GitCommandExecutor::FindGitExecutable();
        }

        if (m_GitExecutable.empty())
        {
            Logger::Log::Warning("Git was not found in a PATH folder or in its install folder, so the Git integration is off. Install Git, put the folder of git.exe on PATH, or set the full path of git.exe in the version control settings.");
            m_IsAvailable = false;
            return false;
        }

        m_IsAvailable = true;

        // Detect git repository
        if (!DetectGitRepository(projectRoot))
        {
            Logger::Log::Info("No git repository detected. Git integration disabled.");
            return false;
        }

        m_IsRepository = true;
        StoreStatusCacheSnapshot(std::make_shared<StatusCache>());
        Logger::Log::Info("Git integration initialized. Repository: {}", PathToUtf8(m_RepositoryRoot));

        // Start status tracking (non-blocking): one poll at once, then one per interval.
        m_StatusPoller.Start(statusPolls, "Git Status", [this] { PollStatus(); });

        return true;
    }
    catch (const std::exception& e)
    {
        Logger::Log::Warning("Git integration initialization exception: {}", e.what());
        m_IsAvailable = false;
        m_IsRepository = false;
        return false;
    }
    catch (...)
    {
        Logger::Log::Warning("Git integration initialization failed with unknown error");
        m_IsAvailable = false;
        m_IsRepository = false;
        return false;
    }
}

void GitIntegration::Shutdown()
{
    // Stop waits for a running poll before the callback is cleared, so no
    // poll calls into a listener after Shutdown returns.
    m_IsRepository = false;
    m_StatusPoller.Stop();
    m_StatusChangedCallback = nullptr;

    // Clear all state to allow proper reinitialization
    m_IsAvailable = false;
    m_HeadIsUnborn.store(false, std::memory_order_release);
    m_RepositoryRoot.clear();
    m_ProjectRoot.clear();
    m_LastStatusError.clear();
    m_LastIgnoredError.clear();
    
    // Clear status cache snapshot (reader may still hold a copy; that's fine).
    StoreStatusCacheSnapshot({});
}

bool GitIntegration::DetectGitRepository(const std::filesystem::path& projectRoot)
{
    try
    {
        std::filesystem::path current = projectRoot;
        
        while (!current.empty() && current != current.root_path())
        {
            std::error_code ec;
            std::filesystem::path gitDir = current / ".git";
            // A .git folder, or the .git file of a linked worktree or a submodule that names its repository.
            if (std::filesystem::exists(gitDir, ec))
            {
                m_RepositoryRoot = current;
                return true;
            }
            
            current = current.parent_path();
        }
    }
    catch (...)
    {
        // Silently fail - not a git repository
    }

    return false;
}

VCSFileStatus GitIntegration::GetFileStatus(const std::filesystem::path& filePath)
{
    if (!m_IsRepository)
    {
        return VCSFileStatus::Unversioned;
    }

    // Lexical: this runs per newly visible Assets-panel cell, so no syscalls.
    const std::filesystem::path relPath = VCS::RepoRelative(filePath, m_RepositoryRoot);
    if (relPath.empty())
    {
        return VCSFileStatus::Unversioned;
    }

    std::string key = PathToUtf8(relPath);
    std::replace(key.begin(), key.end(), '\\', '/');

    std::shared_ptr<const StatusCache> snapshot = LoadStatusCacheSnapshot();
    if (!snapshot)
        return VCSFileStatus::Clean;

    const auto* entry = FindInSnapshot(*snapshot, key);
    if (entry)
    {
        return entry->second;
    }

    // git writes an untracked or ignored folder as one line ("?? Assets/"), so
    // the folder and every path under it take the status of the innermost such
    // line: "!! Assets/Cache/" inside "?? Assets/" is Ignored.
    key.push_back('/');
    const std::string_view keyView = key;
    for (size_t slash = keyView.size() - 1; slash != std::string_view::npos;
         slash = slash == 0 ? std::string_view::npos : keyView.rfind('/', slash - 1))
    {
        const auto* folder = FindInSnapshot(*snapshot, keyView.substr(0, slash + 1));
        if (folder && (folder->second == VCSFileStatus::Unversioned || folder->second == VCSFileStatus::Ignored))
            return folder->second;
    }

    // Cache miss - return Clean immediately to avoid blocking the caller (often UI thread).
    // A status poll refreshes the cache.
    return VCSFileStatus::Clean;
}

bool GitIntegration::Add(const std::filesystem::path& filePath)
{
    if (!m_IsRepository)
    {
        return false;
    }

    std::filesystem::path relPath;
    if (!VCS::TryGetPathForAction("Git", "add", filePath, m_RepositoryRoot, relPath))
        return false;
    std::vector<std::string> args = {"add", "--", VCS::PathArgument(PathToNativeUtf8(relPath), VCS::PathArgumentForm::GitPathspec)};
    auto result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true);

    if (result.success)
    {
        RefreshStatus(filePath);
    }

    return result.success;
}

bool GitIntegration::Remove(const std::filesystem::path& filePath)
{
    if (!m_IsRepository)
    {
        return false;
    }

    std::filesystem::path relPath;
    if (!VCS::TryGetPathForAction("Git", "remove", filePath, m_RepositoryRoot, relPath))
        return false;
    std::vector<std::string> args = {"rm", "--", VCS::PathArgument(PathToNativeUtf8(relPath), VCS::PathArgumentForm::GitPathspec)};
    auto result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true);

    if (result.success)
    {
        RefreshStatus(filePath);
    }

    return result.success;
}

bool GitIntegration::Move(const std::filesystem::path& oldPath, const std::filesystem::path& newPath)
{
    if (!m_IsRepository)
    {
        return false;
    }

    std::filesystem::path relOldPath;
    std::filesystem::path relNewPath;
    if (!VCS::TryGetPathForAction("Git", "move", oldPath, m_RepositoryRoot, relOldPath) ||
        !VCS::TryGetPathForAction("Git", "move", newPath, m_RepositoryRoot, relNewPath))
        return false;

    std::vector<std::string> args = {"mv", "--", VCS::PathArgument(PathToNativeUtf8(relOldPath), VCS::PathArgumentForm::GitPath),
                                     VCS::PathArgument(PathToNativeUtf8(relNewPath), VCS::PathArgumentForm::GitPath)};
    auto result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true);

    if (result.success)
    {
        RefreshStatus(oldPath);
        RefreshStatus(newPath);
    }

    return result.success;
}

bool GitIntegration::Commit(const std::string& message)
{
    if (!m_IsRepository)
    {
        return false;
    }

    std::vector<std::string> args = {"commit", "-m", message};
    auto result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true);

    if (result.success)
    {
        RefreshStatus();
    }

    return result.success;
}

VCSOperationResult GitIntegration::Push(const std::atomic<bool>& cancelFlag)
{
    if (!m_IsRepository)
        return {VCSOperationOutcome::Failed, "Git: Push failed because no Git repository is active."};

    const std::vector<std::string> args = {"push"};
    const auto result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true,
        std::chrono::milliseconds(0),
        &cancelFlag);

    return BuildRemoteOperationResult("Push", "push", result, kPushFallbackGuidance);
}

VCSOperationResult GitIntegration::Update(const std::atomic<bool>& cancelFlag)
{
    // IVCSIntegration::Update() maps to Pull() for Git
    return Pull(cancelFlag);
}

VCSOperationResult GitIntegration::Pull(const std::atomic<bool>& cancelFlag)
{
    if (!m_IsRepository)
        return {VCSOperationOutcome::Failed, "Git: Pull failed because no Git repository is active."};

    const std::vector<std::string> args = {"pull"};
    const auto result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true,
        std::chrono::milliseconds(0),
        &cancelFlag);

    if (result.success)
    {
        RefreshStatus();
    }

    return BuildRemoteOperationResult("Pull", "pull", result, kPullFallbackGuidance);
}

bool GitIntegration::Revert(const std::filesystem::path& filePath)
{
    if (!m_IsRepository)
    {
        return false;
    }

    std::filesystem::path relPath;
    if (!VCS::TryGetPathForAction("Git", "revert", filePath, m_RepositoryRoot, relPath))
        return false;
    std::vector<std::string> args = {"checkout", "--", VCS::PathArgument(PathToNativeUtf8(relPath), VCS::PathArgumentForm::GitPathspec)};
    auto result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true);

    if (result.success)
    {
        RefreshStatus(filePath);
    }

    return result.success;
}

bool GitIntegration::Fetch()
{
    if (!m_IsRepository)
    {
        return false;
    }

    std::vector<std::string> args = {"fetch"};
    auto result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true,
        VCSCommandExecutor::kDefaultRemoteOperationTimeout);

    if (result.success)
    {
        RefreshStatus();
    }

    return result.success;
}

std::optional<std::string> GitIntegration::ReadHeadContent(const std::filesystem::path& filePath) const
{
    // A branch with no commit has no base revision: no content, no process.
    if (!m_IsRepository || IsHeadUnborn())
        return std::nullopt;

    // HEAD cannot hold a path outside the repository.
    const VCS::RepositoryPath resolved = VCS::ResolveRepositoryPath(filePath, m_RepositoryRoot);
    if (resolved.Refusal != VCS::RepositoryPathRefusal::None)
        return std::nullopt;
    const std::filesystem::path& relPath = resolved.Relative;

    const std::string headObject = "HEAD:" + PathToUtf8(relPath);
    VCSCommandExecutor::Result shown =
        GitCommandExecutor::Execute(m_GitExecutable, m_RepositoryRoot, {"show", headObject}, true);
    if (shown.success)
        return std::move(shown.output);
    if (shown.stopReason == VCSCommandExecutor::StopReason::Cancelled)
        return std::nullopt;

    // `git show` fails with one exit code for every cause, and its message can be translated.
    // The exit code of rev-parse separates "no object" from a repository that git cannot read
    // (128) and from a missing or damaged blob (0).
    const VCSCommandExecutor::Result verified =
        GitCommandExecutor::Execute(m_GitExecutable, m_RepositoryRoot, {"rev-parse", "--quiet", "--verify", headObject},
                                    true, VCSCommandExecutor::kDefaultStatusTimeout);
    if (verified.exitCode == kRevParseNoObjectExitCode)
        return std::nullopt;

    Logger::Log::Warning("Git: cannot read {} at HEAD: {}. Run git show \"{}\" in '{}' to see the cause, then repair the "
                         "repository or set the full path of git in the version control settings.",
                         PathToUtf8(relPath), FirstLine(shown.error), headObject, PathToUtf8(m_RepositoryRoot));
    return std::nullopt;
}

bool GitIntegration::OpenDiff(const std::filesystem::path& filePath,
                               const std::filesystem::path& externalDiffTool)
{
    if (!m_IsRepository)
    {
        return false;
    }

    std::filesystem::path relPath;
    if (!VCS::TryGetPathForAction("Git", "diff", filePath, m_RepositoryRoot, relPath))
        return false;

    if (!externalDiffTool.empty() && std::filesystem::exists(externalDiffTool))
    {
        // A file that HEAD does not hold, such as a new file, compares with an
        // empty original. The diff tool opens either way.
        const std::string original = ReadHeadContent(filePath).value_or(std::string{});
        return VCS::OpenExternalDiff(externalDiffTool, filePath, original);
    }
    else
    {
        // Use git difftool
        std::vector<std::string> args = {"difftool", "--no-prompt", "--",
                                         VCS::PathArgument(PathToNativeUtf8(relPath), VCS::PathArgumentForm::GitPathspec)};
        auto result = GitCommandExecutor::Execute(
            m_GitExecutable,
            m_RepositoryRoot,
            args,
            false); // Don't capture output - let it open the tool

        return result.success;
    }
}

bool GitIntegration::IsIgnored(const std::filesystem::path& filePath)
{
    if (!m_IsRepository)
    {
        return false;
    }

    std::filesystem::path relPath;
    if (!VCS::TryGetPathForAction("Git", "check the ignore rules for", filePath, m_RepositoryRoot, relPath))
        return false;
    std::vector<std::string> args = {"check-ignore", "-q", "--", VCS::PathArgument(PathToNativeUtf8(relPath), VCS::PathArgumentForm::GitPath)};
    auto result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true,
        VCSCommandExecutor::kDefaultStatusTimeout);

    // check-ignore returns 0 if file is ignored, 1 if not ignored
    return result.exitCode == 0;
}

std::string GitIntegration::GetCurrentBranch() const
{
    if (!m_IsRepository)
    {
        Logger::Log::Debug("GetCurrentBranch: Not a repository");
        return "";
    }

    if (m_RepositoryRoot.empty())
    {
        Logger::Log::Debug("GetCurrentBranch: Repository root is empty");
        return "";
    }

    Logger::Log::Debug("GetCurrentBranch: Querying branch for repo at {}", PathToUtf8(m_RepositoryRoot));

    // Use git symbolic-ref to get current branch name
    std::vector<std::string> args = {"symbolic-ref", "--short", "HEAD"};
    auto result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true,
        VCSCommandExecutor::kDefaultStatusTimeout);

    Logger::Log::Debug("GetCurrentBranch: symbolic-ref result: success={}, exitCode={}, output='{}'", 
                       result.success, result.exitCode, result.output);

    if (result.success && !result.output.empty())
    {
        return std::string(TrimAnyOfView(result.output, kLineEndBytes));
    }

    // Fallback: Try to get detached HEAD state (commit hash)
    args = {"rev-parse", "--short", "HEAD"};
    result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true,
        VCSCommandExecutor::kDefaultStatusTimeout);

    Logger::Log::Debug("GetCurrentBranch: rev-parse result: success={}, exitCode={}, output='{}'", 
                       result.success, result.exitCode, result.output);

    if (result.success && !result.output.empty())
    {
        return "HEAD detached at " + std::string(TrimAnyOfView(result.output, kLineEndBytes));
    }

    return "";
}

void GitIntegration::RefreshStatus(const std::filesystem::path& path)
{
    if (path.empty())
    {
        StatusCache* vec = AcquireSnapshotVec();
        vec->clear(); // empty snapshot, retains capacity
        StoreStatusCacheSnapshot(WrapSnapshotVec(vec));
        m_LastStatusUpdate.store(std::chrono::steady_clock::now(), std::memory_order_release);
        m_StatusPoller.Wake();
        return;
    }

    std::shared_ptr<const StatusCache> snapshot = LoadStatusCacheSnapshot();
    if (snapshot && !snapshot->empty())
    {
        std::filesystem::path relPath = std::filesystem::relative(path, m_RepositoryRoot);
        std::string key = PathToUtf8(relPath);
        std::replace(key.begin(), key.end(), '\\', '/');

        StatusCache* next = AcquireSnapshotVec();
        next->clear();
        next->reserve(snapshot->size());
        for (const auto& e : *snapshot)
        {
            if (e.first != key)
                next->push_back(e);
        }
        StoreStatusCacheSnapshot(WrapSnapshotVec(next));
    }

    m_StatusPoller.Wake();
}

void GitIntegration::PollStatus()
{
    if (!m_IsRepository)
        return;

    RefreshIgnoredSetWhenDue();
    UpdateStatusCache();
    FetchWhenDue();
}

void GitIntegration::RefreshIgnoredSetWhenDue()
{
    // The first poll always refreshes, so the UI has accurate Ignored state at
    // once (about 2 s of work during project init, in a status poll).
    const bool dueByCadence = m_IgnoredTickCounter >= m_IgnoredRefreshRatio;
    if (m_IgnoredNeedsInitialRefresh || dueByCadence)
    {
        try
        {
            RefreshIgnoredSet();
        }
        catch (...)
        {
            // Leave the previous ignored set in place on error.
        }
        m_IgnoredNeedsInitialRefresh = false;
        m_IgnoredTickCounter = 0;
    }
    ++m_IgnoredTickCounter;
}

void GitIntegration::FetchWhenDue()
{
    if (!m_AutoFetchEnabled || m_StatusPoller.IsStopping())
        return;

    const auto now = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(now - m_LastFetch).count();
    if (elapsed >= m_FetchIntervalSeconds)
    {
        Fetch();
        m_LastFetch = now;
    }
}

void GitIntegration::UpdateStatusCache()
{
    // Check if we should stop before doing any work
    if (m_StatusPoller.IsStopping())
    {
        Logger::Log::Debug("Git: UpdateStatusCache aborted - stop tracking requested");
        return;
    }

    // No --ignored here: it walks every ignored path, so RefreshIgnoredSet runs it
    // at a lower cadence. --no-optional-locks prevents the background poll from
    // creating .git/index.lock and blocking user git commands. --branch adds the
    // "## " header that tells whether the branch has a commit; --no-ahead-behind
    // skips the upstream count it costs. -z writes each path raw: no quotes, no escapes, and the
    // new path of a rename first.
    std::vector<std::string> args = {
        "--no-optional-locks", "status", "--porcelain", "-z", "--branch", "--no-ahead-behind"};
    auto result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true,
        VCSCommandExecutor::kDefaultStatusTimeout);

    // Check again after potentially long Git command
    if (m_StatusPoller.IsStopping())
    {
        Logger::Log::Debug("Git: UpdateStatusCache aborted - stop tracking requested after git status");
        return;
    }

    if (!result.success)
    {
        if (result.stopReason != VCSCommandExecutor::StopReason::Cancelled && !result.error.empty() &&
            result.error != m_LastStatusError)
        {
            Logger::Log::Warning("Git: {}", result.error);
            m_LastStatusError = result.error;
        }
        return;
    }
    m_LastStatusError.clear();

    // Reuse the scratch vector to avoid per-cycle heap allocations. We write
    // into existing elements via assignment (reuses string heap storage) and
    // only push_back if we exceed the previous cycle's count.
    m_ScratchCount = 0;

    // Estimate entry count from output (one entry per line, ~40 chars avg).
    // Pre-reserve so push_back at the end doesn't trigger repeated growth.
    const size_t estimatedEntries = result.output.size() / 30 + 8;
    if (m_StatusCacheScratch.capacity() < estimatedEntries)
        m_StatusCacheScratch.reserve(estimatedEntries);

    std::string_view output = result.output;
    PorcelainEntry entry;
    bool headIsUnborn = false;
    while (TakePorcelainEntry(output, entry))
    {
        if (entry.Status == "##")
        {
            headIsUnborn = IsUnbornBranchHeader(entry.Path);
            continue;
        }

        const std::string_view status = entry.Status;
        VCSFileStatus fileStatus = VCSFileStatus::Clean;

        if (status == "!!")
        {
            fileStatus = VCSFileStatus::Ignored;
        }
        else if (status == "??")
        {
            fileStatus = VCSFileStatus::Unversioned;
        }
        else if (status[0] == 'M' || status[1] == 'M')
        {
            fileStatus = VCSFileStatus::Modified;
        }
        else if (status[0] == 'A' || status[0] == 'R' || status[0] == 'C')
        {
            // A rename or a copy adds its new path to the index.
            fileStatus = VCSFileStatus::Added;
        }
        else if (status[0] == 'D' || status[1] == 'D')
        {
            fileStatus = VCSFileStatus::Deleted;
        }
        else if (status[0] == 'U' || status[1] == 'U')
        {
            fileStatus = VCSFileStatus::Conflict;
        }

        // Reuse existing element storage when possible (string::operator=
        // reuses heap allocation if capacity is sufficient).
        if (m_ScratchCount < m_StatusCacheScratch.size())
        {
            m_StatusCacheScratch[m_ScratchCount].first.assign(entry.Path);
            m_StatusCacheScratch[m_ScratchCount].second = fileStatus;
        }
        else
        {
            m_StatusCacheScratch.emplace_back(std::string(entry.Path), fileStatus);
        }
        ++m_ScratchCount;
    }
    // Trim excess entries from previous cycle (destroys their strings, but
    // the vector capacity is retained).
    m_StatusCacheScratch.resize(m_ScratchCount);

    // Sort + deduplicate so the snapshot is binary-searchable.
    std::sort(m_StatusCacheScratch.begin(), m_StatusCacheScratch.end(),
        [](const StatusEntry& a, const StatusEntry& b) { return a.first < b.first; });
    auto last = std::unique(m_StatusCacheScratch.begin(), m_StatusCacheScratch.end(),
        [](const StatusEntry& a, const StatusEntry& b) { return a.first == b.first; });
    m_StatusCacheScratch.erase(last, m_StatusCacheScratch.end());

    // Merge the ignored set (refreshed on its own slower cadence) into the
    // fast-status snapshot. Fast-status entries take precedence — a file
    // that's both tracked-modified and matches .gitignore keeps the
    // Modified status. Only pure-unknown paths become Ignored.
    //
    // Both inputs are sorted by path. We produce the merged output in a
    // second scratch vector via a single linear pass (two-pointer merge).
    // Only a status poll uses the scratch vectors, and one poll runs at a time, so the
    // reserve + swap pattern is safe.
    if (!m_IgnoredScratch.empty())
    {
        const size_t fastSize = m_StatusCacheScratch.size();
        m_MergeScratch.clear();
        m_MergeScratch.reserve(fastSize + m_IgnoredScratch.size());

        size_t fastIdx = 0;
        size_t ignIdx = 0;
        while (fastIdx < fastSize && ignIdx < m_IgnoredScratch.size())
        {
            const StatusEntry& fastEntry = m_StatusCacheScratch[fastIdx];
            const std::string& ignPath = m_IgnoredScratch[ignIdx];
            if (fastEntry.first < ignPath)
            {
                m_MergeScratch.push_back(fastEntry);
                ++fastIdx;
            }
            else if (ignPath < fastEntry.first)
            {
                m_MergeScratch.emplace_back(ignPath, VCSFileStatus::Ignored);
                ++ignIdx;
            }
            else
            {
                // Same path in both — fast-status wins.
                m_MergeScratch.push_back(fastEntry);
                ++fastIdx;
                ++ignIdx;
            }
        }
        for (; fastIdx < fastSize; ++fastIdx)
            m_MergeScratch.push_back(m_StatusCacheScratch[fastIdx]);
        for (; ignIdx < m_IgnoredScratch.size(); ++ignIdx)
            m_MergeScratch.emplace_back(m_IgnoredScratch[ignIdx], VCSFileStatus::Ignored);

        m_StatusCacheScratch.swap(m_MergeScratch);
    }

    StatusCache* vec = AcquireSnapshotVec();
    if (vec->capacity() < m_StatusCacheScratch.size())
        vec->reserve(m_StatusCacheScratch.size());
    *vec = m_StatusCacheScratch; // reuses capacity + string storage
    StoreStatusCacheSnapshot(WrapSnapshotVec(vec));
    m_HeadIsUnborn.store(headIsUnborn, std::memory_order_release);
    m_LastStatusUpdate.store(std::chrono::steady_clock::now(), std::memory_order_release);

    // Notify callbacks. Fire exactly once per refresh (matching SVN/Diversion);
    // listeners should treat this as "snapshot updated, re-query what you need".
    if (m_StatusPoller.IsStopping())
    {
        Logger::Log::Debug("Git: UpdateStatusCache aborted - stop tracking requested after cache update");
        return;
    }

    const auto callback = m_StatusChangedCallback;
    if (callback)
    {
        callback();
    }
}

void GitIntegration::RefreshIgnoredSet()
{
    if (m_StatusPoller.IsStopping() || !m_IsRepository)
        return;

    // `git --no-optional-locks status --porcelain --ignored` walks every ignored
    // path on disk without taking .git/index.lock. On a typical engine checkout
    // this costs ~2s wall-time vs ~60ms for a plain porcelain status — so we only
    // run it on the ignored cadence, not the fast status cadence.
    std::vector<std::string> args = {"--no-optional-locks", "status", "--porcelain", "-z", "--ignored"};
    auto result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true,
        VCSCommandExecutor::kDefaultStatusTimeout);

    if (m_StatusPoller.IsStopping())
        return;

    if (!result.success)
    {
        if (result.stopReason != VCSCommandExecutor::StopReason::Cancelled && !result.error.empty() &&
            result.error != m_LastIgnoredError)
        {
            Logger::Log::Warning("Git: {}", result.error);
            m_LastIgnoredError = result.error;
        }
        return;
    }
    m_LastIgnoredError.clear();

    m_IgnoredScratch.clear();

    std::string_view output = result.output;
    PorcelainEntry entry;
    while (TakePorcelainEntry(output, entry))
    {
        if (entry.Status == "!!")
            m_IgnoredScratch.emplace_back(entry.Path);
    }

    std::sort(m_IgnoredScratch.begin(), m_IgnoredScratch.end());
    m_IgnoredScratch.erase(std::unique(m_IgnoredScratch.begin(), m_IgnoredScratch.end()),
                           m_IgnoredScratch.end());
}

void GitIntegration::SetStatusChangedCallback(StatusChangedCallback callback)
{
    m_StatusChangedCallback = callback;
}

void GitIntegration::SetAutoFetch(bool enabled, int intervalSeconds)
{
    m_AutoFetchEnabled = enabled;
    m_FetchIntervalSeconds = std::max(60, intervalSeconds); // Minimum 60 seconds
    if (enabled)
    {
        m_LastFetch = std::chrono::steady_clock::now();
    }
}

bool GitIntegration::IsLocked(const std::filesystem::path& filePath)
{
    if (!m_IsRepository)
    {
        return false;
    }

    // A refused path has no lock. Its empty form would match any output of the lock list.
    const VCS::RepositoryPath resolved = VCS::ResolveRepositoryPath(filePath, m_RepositoryRoot);
    if (resolved.Refusal != VCS::RepositoryPathRefusal::None)
        return false;
    const std::filesystem::path& relPath = resolved.Relative;

    // Check Git LFS locks
    std::vector<std::string> args = {"lfs", "locks", "--json"};
    auto result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true,
        VCSCommandExecutor::kDefaultStatusTimeout);

    if (!result.success)
    {
        // Git LFS might not be installed or file might not be tracked by LFS
        return false;
    }

    // Simple check: if the file path appears in the locks output, it's locked
    // In a full implementation, we'd parse JSON and check lock owner
    return result.output.find(PathToUtf8(relPath)) != std::string::npos;
}

VCSLockInfo GitIntegration::GetLockInfo(const std::filesystem::path& filePath)
{
    VCSLockInfo info{};
    if (!m_IsRepository)
        return info;

    const VCS::RepositoryPath resolved = VCS::ResolveRepositoryPath(filePath, m_RepositoryRoot);
    if (resolved.Refusal != VCS::RepositoryPathRefusal::None)
        return info;
    const std::string wanted = PathToUtf8(resolved.Relative);

    auto result = GitCommandExecutor::Execute(
        m_GitExecutable, m_RepositoryRoot, {"lfs", "locks", "--json"}, true,
        VCSCommandExecutor::kDefaultStatusTimeout);
    if (!result.success)
        return info;

    info.State = VCSLockState::Unlocked;
    info.CanAcquire = true;

    auto userResult = GitCommandExecutor::Execute(
        m_GitExecutable, m_RepositoryRoot,
        std::vector<std::string>{"config", "user.name"}, true,
        VCSCommandExecutor::kDefaultStatusTimeout);
    const std::string currentUser =
        userResult.success ? std::string(TrimAnyOfView(userResult.output, kLineEndBytes)) : std::string{};

    const auto json = nlohmann::json::parse(result.output, nullptr, false);
    if (json.is_discarded())
        return info;
    const nlohmann::json* locks = &json;
    if (json.is_object() && json.contains("locks"))
        locks = &json["locks"];
    if (!locks->is_array())
        return info;

    for (const auto& lock : *locks)
    {
        if (!lock.is_object() || lock.value("path", std::string{}) != wanted)
            continue;
        if (lock.contains("owner") && lock["owner"].is_object())
            info.Owner = lock["owner"].value("name", std::string{});
        const bool mine = !currentUser.empty() && info.Owner == currentUser;
        info.State = mine ? VCSLockState::LockedByMe : VCSLockState::LockedByOthers;
        info.CanAcquire = false;
        info.CanRelease = mine;
        break;
    }
    return info;
}

bool GitIntegration::LockFile(const std::filesystem::path& filePath)
{
    if (!m_IsRepository)
    {
        return false;
    }

    std::filesystem::path relPath;
    if (!VCS::TryGetPathForAction("Git", "lock", filePath, m_RepositoryRoot, relPath))
        return false;

    std::vector<std::string> args = {"lfs", "lock", "--", VCS::PathArgument(PathToNativeUtf8(relPath), VCS::PathArgumentForm::GitPath)};
    auto result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true);

    return result.success;
}

bool GitIntegration::UnlockFile(const std::filesystem::path& filePath)
{
    if (!m_IsRepository)
    {
        return false;
    }

    std::filesystem::path relPath;
    if (!VCS::TryGetPathForAction("Git", "unlock", filePath, m_RepositoryRoot, relPath))
        return false;

    std::vector<std::string> args = {"lfs", "unlock", "--", VCS::PathArgument(PathToNativeUtf8(relPath), VCS::PathArgumentForm::GitPath)};
    auto result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true);

    return result.success;
}

std::vector<VCSLogEntry> GitIntegration::GetLog(const std::filesystem::path& filePath, int maxEntries)
{
    std::vector<VCSLogEntry> entries;

    if (!m_IsRepository)
    {
        return entries;
    }

    std::vector<std::string> args = {
        "log",
        "--max-count=" + std::to_string(maxEntries),
        // A name or a subject holds the unit separator only when someone typed it; the subject is the last field,
        // so a separator in it stays in the message.
        "--pretty=format:%H%x1f%an%x1f%ad%x1f%s",
        "--date=iso"
    };

    if (!filePath.empty())
    {
        std::filesystem::path relPath;
        if (!VCS::TryGetPathForAction("Git", "read the log of", filePath, m_RepositoryRoot, relPath))
            return entries;
        args.push_back("--");
        // A panel path can differ in case from the committed path (a case-only rename on a case-insensitive file
        // system); icase finds its history, and also the history of a name that differs only in case.
        // PathToUtf8: git pathspecs use '/' on every platform.
        args.push_back(VCS::PathArgument(PathToUtf8(relPath), VCS::PathArgumentForm::GitPathspecIgnoringCase));
    }

    auto result = GitCommandExecutor::Execute(
        m_GitExecutable,
        m_RepositoryRoot,
        args,
        true);

    if (!result.success)
    {
        return entries;
    }

    // Parse log output
    std::istringstream iss(result.output);
    std::string line;
    while (std::getline(iss, line))
    {
        if (line.empty())
            continue;

        VCSLogEntry entry;
        size_t pos1 = line.find(kLogFieldSeparator);
        if (pos1 == std::string::npos)
            continue;
        entry.revision = line.substr(0, pos1);

        size_t pos2 = line.find(kLogFieldSeparator, pos1 + 1);
        if (pos2 == std::string::npos)
            continue;
        entry.author = line.substr(pos1 + 1, pos2 - pos1 - 1);

        size_t pos3 = line.find(kLogFieldSeparator, pos2 + 1);
        if (pos3 == std::string::npos)
            continue;
        entry.date = line.substr(pos2 + 1, pos3 - pos2 - 1);
        entry.message = line.substr(pos3 + 1);

        entries.push_back(entry);
    }

    return entries;
}

GitIntegration::StatusCache* GitIntegration::AcquireSnapshotVec()
{
    return new StatusCache();
}

std::shared_ptr<const GitIntegration::StatusCache> GitIntegration::WrapSnapshotVec(StatusCache* vec)
{
    return std::shared_ptr<const StatusCache>(vec, [](const StatusCache* p) { delete const_cast<StatusCache*>(p); });
}

std::shared_ptr<const GitIntegration::StatusCache> GitIntegration::LoadStatusCacheSnapshot() const noexcept
{
#if defined(__APPLE__)
    while (m_StatusCacheLock.test_and_set(std::memory_order_acquire))
        std::this_thread::yield();
    std::shared_ptr<const StatusCache> snapshot = m_StatusCacheSnapshot;
    m_StatusCacheLock.clear(std::memory_order_release);
    return snapshot;
#else
    return m_StatusCacheSnapshot.load(std::memory_order_acquire);
#endif
}

void GitIntegration::StoreStatusCacheSnapshot(std::shared_ptr<const StatusCache> snapshot) noexcept
{
#if defined(__APPLE__)
    while (m_StatusCacheLock.test_and_set(std::memory_order_acquire))
        std::this_thread::yield();
    m_StatusCacheSnapshot.swap(snapshot);
    m_StatusCacheLock.clear(std::memory_order_release);
#else
    m_StatusCacheSnapshot.store(std::move(snapshot), std::memory_order_release);
#endif
}

} // namespace GameEngine
