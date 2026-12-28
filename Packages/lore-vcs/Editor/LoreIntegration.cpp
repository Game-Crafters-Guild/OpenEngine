#include "LoreIntegration.h"
#include "LoreCommandExecutor.h"
#include "VCSIntegration/VCSCommandExecutor.h"
#include "VCSIntegration/VCSOperationHelpers.h"
#include "VCSIntegration/VCSPathKey.h"
#include "LoreJsonEvents.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <filesystem>
#include <fstream>
#include <chrono>
#include <sstream>
#include <random>

#include <nlohmann/json.hpp>

namespace GameEngine
{
namespace
{
// Workspace marker directories the CLI itself opens (`.urc` is the pre-rename
// name; existing working trees still carry it).
constexpr const char* kMetadataDirNames[] = {".lore", ".urc"};

constexpr const char* kEventStatusFile = "repositoryStatusFile";
constexpr const char* kEventStatusRevision = "repositoryStatusRevision";

// The bytes that ReadConfig trims at each end of a config.toml line, key and value.
constexpr std::string_view kConfigSpaceBytes = " \t\r\n";

// Strip surrounding quotes from a TOML string value.
std::string Unquote(std::string_view text)
{
    text = TrimAnyOfView(text, kConfigSpaceBytes);
    if (text.size() >= 2 && (text.front() == '"' || text.front() == '\'') && text.back() == text.front())
    {
        text = text.substr(1, text.size() - 2);
    }
    return std::string(text);
}

std::string FormatBranchLabel(const LoreRevisionHeader& header)
{
    return header.BranchName + " (revision " + std::to_string(header.RevisionNumber) + ")";
}

std::filesystem::path FindMetadataDir(const std::filesystem::path& root)
{
    std::error_code ec;
    for (const char* name : kMetadataDirNames)
    {
        const std::filesystem::path candidate = root / name;
        if (std::filesystem::is_directory(candidate, ec))
            return candidate;
    }
    return {};
}

std::filesystem::path MakeScratchFilePath(const std::filesystem::path& source)
{
    std::error_code ec;
    std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
    if (ec)
        dir = std::filesystem::current_path();
    std::random_device device;
    std::filesystem::path name = "lore-base-" + std::to_string(device());
    name += source.extension();
    return dir / name;
}
} // namespace

LoreIntegration& LoreIntegration::GetInstance()
{
    static LoreIntegration instance;
    return instance;
}

bool LoreIntegration::Initialize(const std::filesystem::path& projectRoot, VCSStatusPollHost& statusPolls,
                                 const std::filesystem::path& loreExecutable)
{
    if (m_IsRepository)
    {
        return true; // Already initialized
    }

    try
    {
        m_ProjectRoot = projectRoot;

        // Use provided Lore executable or find it
        if (!loreExecutable.empty() && std::filesystem::exists(loreExecutable))
        {
            m_LoreExecutable = loreExecutable;
        }
        else
        {
            m_LoreExecutable = LoreCommandExecutor::FindLoreExecutable();
        }

        if (m_LoreExecutable.empty())
        {
            Logger::Log::Warning("Lore was not found in a PATH folder or in its install folder, so the Lore integration is off. Install Lore, put the folder of lore.exe on PATH, or set the full path of lore.exe in the version control settings.");
            m_IsAvailable = false;
            return false;
        }

        Logger::Log::Info("Lore: Found executable at: {}", PathToUtf8(m_LoreExecutable));
        m_IsAvailable = true;

        if (!DetectLoreRepository(projectRoot))
        {
            Logger::Log::Info("No Lore repository detected. Lore integration disabled.");
            return false;
        }

        m_IsRepository = true;

        // Read remote_url / identity from config.toml for display.
        ReadConfig();

        Logger::Log::Info("Lore integration initialized. Repository: {}", PathToUtf8(m_RepositoryRoot));

        // Start status tracking (non-blocking): one poll at once, then one per interval.
        m_StatusPoller.Start(statusPolls, "Lore Status", [this] { PollStatus(); });

        return true;
    }
    catch (const std::exception& e)
    {
        Logger::Log::Warning("Lore integration initialization exception: {}", e.what());
        m_IsAvailable = false;
        m_IsRepository = false;
        return false;
    }
    catch (...)
    {
        Logger::Log::Warning("Lore integration initialization failed with unknown error");
        m_IsAvailable = false;
        m_IsRepository = false;
        return false;
    }
}

void LoreIntegration::Shutdown()
{
    // Stop waits for a running poll before the callback is cleared, so no
    // poll calls into a listener after Shutdown returns.
    m_IsRepository = false;
    m_StatusPoller.Stop();
    m_StatusChangedCallback = nullptr;

    // Clear all state to allow proper reinitialization
    m_IsAvailable = false;
    m_RepositoryRoot.clear();
    m_MetadataDir.clear();
    m_ProjectRoot.clear();
    m_RemoteUrl.clear();
    m_Identity.clear();

    // Stop waited for the running poll, so the lock is uncontended.
    {
        std::lock_guard<std::mutex> lock(m_StatusCacheMutex);
        m_StatusCache.clear();
        m_BranchLabel.clear();
    }
}

bool LoreIntegration::DetectLoreRepository(const std::filesystem::path& projectRoot)
{
    try
    {
        std::filesystem::path current = projectRoot;

        while (!current.empty() && current != current.root_path())
        {
            const std::filesystem::path metadataDir = FindMetadataDir(current);
            if (!metadataDir.empty())
            {
                m_RepositoryRoot = current;
                m_MetadataDir = metadataDir;
                return true;
            }

            current = current.parent_path();
        }
    }
    catch (...)
    {
        // Silently fail - not a Lore repository
    }

    return false;
}

void LoreIntegration::ReadConfig()
{
    m_RemoteUrl.clear();
    m_Identity.clear();

    std::error_code ec;
    std::filesystem::path configPath = m_MetadataDir / "config.toml";
    if (!std::filesystem::exists(configPath, ec))
    {
        return;
    }

    std::ifstream configFile(configPath);
    if (!configFile.is_open())
    {
        return;
    }

    // remote_url and identity are top-level keys; stop at the first table
    // header so a same-named key inside [store] or [file] cannot shadow them.
    std::string line;
    while (std::getline(configFile, line))
    {
        const std::string_view trimmed = TrimAnyOfView(line, kConfigSpaceBytes);
        if (trimmed.empty() || trimmed[0] == '#')
            continue;
        if (trimmed[0] == '[')
            break;

        size_t eqPos = trimmed.find('=');
        if (eqPos == std::string::npos)
            continue;

        const std::string_view key = TrimAnyOfView(trimmed.substr(0, eqPos), kConfigSpaceBytes);
        std::string value = Unquote(trimmed.substr(eqPos + 1));

        if (key == "remote_url")
        {
            m_RemoteUrl = value;
        }
        else if (key == "identity")
        {
            m_Identity = value;
        }
    }
}

namespace
{
// The path of `filePath` relative to `repositoryRoot` in the form that lore and its status events use: UTF-8 with '/'.
// False for a path that ResolveRepositoryPath refuses.
bool TryGetLorePath(const std::filesystem::path& filePath, const std::filesystem::path& repositoryRoot,
                    std::string& outRelativePath)
{
    const VCS::RepositoryPath resolved = VCS::ResolveRepositoryPath(filePath, repositoryRoot);
    if (resolved.Refusal != VCS::RepositoryPathRefusal::None)
        return false;
    outRelativePath = PathToUtf8(resolved.Relative);
    return true;
}
} // namespace

VCSFileStatus LoreIntegration::GetFileStatus(const std::filesystem::path& filePath)
{
    if (!m_IsRepository)
    {
        return VCSFileStatus::Unversioned;
    }

    // Only status-cache reads use the lexical fast path. Commands resolve
    // each path canonically through VCS::ResolveRepositoryPath.
    const auto relative = VCS::RepoRelative(filePath, m_RepositoryRoot);
    std::string key = PathToUtf8(relative);
    if (key.empty() || key == "." || *relative.begin() == "..")
    {
        return VCSFileStatus::Unversioned;
    }

    std::lock_guard<std::mutex> lock(m_StatusCacheMutex);

    auto it = m_StatusCache.find(key);
    if (it != m_StatusCache.end())
    {
        return it->second;
    }

    // Cache miss - return Clean immediately to avoid blocking.
    // A status poll populates the cache and triggers a UI refresh.
    return VCSFileStatus::Clean;
}

bool LoreIntegration::Add(const std::filesystem::path& filePath)
{
    if (!m_IsRepository)
    {
        return false;
    }

    std::filesystem::path relPath;
    if (!VCS::TryGetPathForAction("Lore", "add", filePath, m_RepositoryRoot, relPath))
    {
        return false;
    }

    // A single file path is checked against the filesystem and staged when it
    // differs from the current revision, whatever its dirty flag.
    std::vector<std::string> args = {"stage", VCS::PathArgument(PathToUtf8(relPath), VCS::PathArgumentForm::NoEndOfOptions)};
    auto result = LoreCommandExecutor::Execute(m_LoreExecutable, m_RepositoryRoot, args, true);

    if (result.success)
    {
        RefreshStatus(filePath);
    }

    return result.success;
}

bool LoreIntegration::Remove(const std::filesystem::path& filePath)
{
    if (!m_IsRepository)
    {
        return false;
    }

    std::filesystem::path relPath;
    if (!VCS::TryGetPathForAction("Lore", "remove", filePath, m_RepositoryRoot, relPath))
    {
        return false;
    }

    // Lore has no separate remove verb: staging a path that is gone from disk
    // records the deletion in the next revision.
    std::vector<std::string> args = {"stage", VCS::PathArgument(PathToUtf8(relPath), VCS::PathArgumentForm::NoEndOfOptions)};
    auto result = LoreCommandExecutor::Execute(m_LoreExecutable, m_RepositoryRoot, args, true);

    if (result.success)
    {
        RefreshStatus(filePath);
    }

    return result.success;
}

bool LoreIntegration::Move(const std::filesystem::path& oldPath, const std::filesystem::path& newPath)
{
    if (!m_IsRepository)
    {
        return false;
    }

    std::filesystem::path relOldPath;
    std::filesystem::path relNewPath;
    if (!VCS::TryGetPathForAction("Lore", "move", oldPath, m_RepositoryRoot, relOldPath) ||
        !VCS::TryGetPathForAction("Lore", "move", newPath, m_RepositoryRoot, relNewPath))
    {
        return false;
    }

    std::vector<std::string> args = {"stage", "move", VCS::PathArgument(PathToUtf8(relOldPath), VCS::PathArgumentForm::NoEndOfOptions),
                                     VCS::PathArgument(PathToUtf8(relNewPath), VCS::PathArgumentForm::NoEndOfOptions)};
    auto result = LoreCommandExecutor::Execute(m_LoreExecutable, m_RepositoryRoot, args, true);

    if (result.success)
    {
        RefreshStatus(oldPath);
        RefreshStatus(newPath);
    }

    return result.success;
}

bool LoreIntegration::Commit(const std::string& message)
{
    if (!m_IsRepository)
    {
        return false;
    }

    // `lore commit <MESSAGE>` takes the message as one positional argument.
    std::vector<std::string> args = {"commit", message};
    auto result = LoreCommandExecutor::Execute(m_LoreExecutable, m_RepositoryRoot, args, true);

    if (result.success)
    {
        RefreshStatus();
    }

    return result.success;
}

VCSOperationResult LoreIntegration::Update(const std::atomic<bool>& cancelFlag)
{
    if (!m_IsRepository)
        return {};

    return VCS::RunRemoteCommand(
        cancelFlag,
        [this]() {
            // `lore sync` synchronizes the working tree with the branch head.
            std::vector<std::string> args = {"sync"};
            auto result = LoreCommandExecutor::Execute(
                m_LoreExecutable,
                m_RepositoryRoot,
                args,
                true,
                std::chrono::milliseconds(0));

            if (result.success)
                RefreshStatus();

            return result.success;
        },
        "Lore: Sync");
}

bool LoreIntegration::Revert(const std::filesystem::path& filePath)
{
    if (!m_IsRepository)
    {
        return false;
    }

    std::filesystem::path relPath;
    if (!VCS::TryGetPathForAction("Lore", "revert", filePath, m_RepositoryRoot, relPath))
    {
        return false;
    }

    // `lore reset <path>` restores the path to the current revision and drops
    // the staged change, which is what Revert means for every other provider.
    std::vector<std::string> args = {"reset", VCS::PathArgument(PathToUtf8(relPath), VCS::PathArgumentForm::NoEndOfOptions)};
    auto result = LoreCommandExecutor::Execute(m_LoreExecutable, m_RepositoryRoot, args, true);

    if (result.success)
    {
        RefreshStatus(filePath);
    }

    return result.success;
}

bool LoreIntegration::IsIgnored(const std::filesystem::path& filePath)
{
    // The CLI exposes no ignore-query command; ignored paths simply never
    // appear in the status stream.
    (void)filePath;
    return false;
}

void LoreIntegration::RefreshStatus(const std::filesystem::path& path)
{
    {
        std::lock_guard<std::mutex> lock(m_StatusCacheMutex);

        if (path.empty())
        {
            // Refresh entire cache
            m_StatusCache.clear();
            m_LastStatusUpdate = std::chrono::steady_clock::now();
        }
        else
        {
            std::string key;
            if (TryGetLorePath(path, m_RepositoryRoot, key))
                m_StatusCache.erase(key);
        }
    }

    m_StatusPoller.Wake();
}

std::string LoreIntegration::GetCurrentBranch() const
{
    if (!m_IsRepository)
    {
        return "";
    }

    {
        std::lock_guard<std::mutex> lock(m_StatusCacheMutex);
        if (!m_BranchLabel.empty())
            return m_BranchLabel;
    }

    // No poll has completed yet: read just the revision header, no tree walk.
    std::vector<std::string> args = {"status", "--revision-only"};
    auto result = LoreCommandExecutor::ExecuteJson(
        m_LoreExecutable, m_RepositoryRoot, args, VCSCommandExecutor::kDefaultStatusTimeout);
    if (!result.success)
        return "";

    for (const auto& event : ParseLoreJsonEvents(result.output))
    {
        if (event.value("tagName", std::string{}) != kEventStatusRevision)
            continue;
        LoreRevisionHeader header;
        if (ParseLoreRevisionHeader(event.value("data", nlohmann::json::object()), header))
            return FormatBranchLabel(header);
    }
    return "";
}

void LoreIntegration::SetStatusChangedCallback(StatusChangedCallback callback)
{
    m_StatusChangedCallback = callback;
}

bool LoreIntegration::Login()
{
    if (!m_IsAvailable || m_LoreExecutable.empty())
    {
        return false;
    }

    // `lore login [remote-url]` authenticates the CLI against the remote. Lore
    // owns its own credential store; we just launch the flow.
    std::vector<std::string> args = {"login"};
    if (!m_RemoteUrl.empty())
    {
        args.push_back(m_RemoteUrl);
    }

    std::filesystem::path wd = m_IsRepository ? m_RepositoryRoot : m_ProjectRoot;
    if (wd.empty())
    {
        wd = std::filesystem::current_path();
    }

    auto result = LoreCommandExecutor::Execute(m_LoreExecutable, wd, args, true);
    if (result.success)
    {
        RefreshStatus();
    }
    return result.success;
}

std::vector<VCSLogEntry> LoreIntegration::GetLog(const std::filesystem::path& filePath,
                                                 int maxEntries)
{
    if (!m_IsRepository)
    {
        return {};
    }

    // `lore history [LENGTH]` is repository-wide; `lore file history <PATH>
    // [LENGTH]` narrows it to one file. Both stream the same event shapes.
    // An empty path asks for the history of the whole repository; a refused path has no history.
    std::vector<std::string> args;
    std::filesystem::path relPath;
    if (!filePath.empty())
    {
        if (!VCS::TryGetPathForAction("Lore", "read the history of", filePath, m_RepositoryRoot, relPath))
            return {};
        args = {"file", "history", VCS::PathArgument(PathToUtf8(relPath), VCS::PathArgumentForm::NoEndOfOptions), std::to_string(maxEntries)};
    }
    else
    {
        args = {"history", std::to_string(maxEntries)};
    }

    auto result = LoreCommandExecutor::ExecuteJson(m_LoreExecutable, m_RepositoryRoot, args);
    if (!result.success)
    {
        Logger::Log::Warning("Lore: history failed: {}", result.error);
        return {};
    }

    return ParseLoreHistoryEvents(ParseLoreJsonEvents(result.output));
}

void LoreIntegration::PollStatus()
{
    if (!m_IsRepository)
        return;

    UpdateStatusCache();
    if (m_StatusChangedCallback)
        m_StatusChangedCallback();
}

void LoreIntegration::UpdateStatusCache()
{
    if (m_StatusPoller.IsStopping())
    {
        return;
    }

    // `lore status --scan` walks the working tree and reconciles dirty flags;
    // the JSON stream carries the revision header plus one event per dirty,
    // staged or conflicted node. The CLI runs outside the lock so UI-thread
    // GetFileStatus lookups keep answering from the previous snapshot.
    std::vector<std::string> args = {"status", "--scan"};
    auto result = LoreCommandExecutor::ExecuteJson(
        m_LoreExecutable, m_RepositoryRoot, args, VCSCommandExecutor::kDefaultStatusTimeout);

    if (m_StatusPoller.IsStopping())
    {
        return;
    }

    if (!result.success)
    {
        Logger::Log::Warning("Lore: Failed to get status: {}", result.error);
        return;
    }

    FastHashMap<std::string, VCSFileStatus> statuses;
    std::string branchLabel;
    for (const auto& event : ParseLoreJsonEvents(result.output))
    {
        const std::string tag = event.value("tagName", std::string{});
        const auto dataIt = event.find("data");
        if (dataIt == event.end())
            continue;

        if (tag == kEventStatusFile)
        {
            LoreFileStatusEntry entry;
            if (ParseLoreStatusFileEvent(*dataIt, entry))
                statuses[entry.Path] = entry.Status;
        }
        else if (tag == kEventStatusRevision)
        {
            LoreRevisionHeader header;
            if (ParseLoreRevisionHeader(*dataIt, header))
                branchLabel = FormatBranchLabel(header);
        }
    }

    std::lock_guard<std::mutex> lock(m_StatusCacheMutex);
    if (m_StatusPoller.IsStopping())
    {
        return;
    }
    m_StatusCache = std::move(statuses);
    if (!branchLabel.empty())
        m_BranchLabel = std::move(branchLabel);
    m_LastStatusUpdate = std::chrono::steady_clock::now();
    Logger::Log::Debug("Lore: Status cache populated with {} files", m_StatusCache.size());
}

std::string LoreIntegration::ReadCommittedContent(const std::filesystem::path& filePath)
{
    if (!m_IsRepository)
    {
        return {};
    }

    std::string relPath;
    if (!TryGetLorePath(filePath, m_RepositoryRoot, relPath))
    {
        return {};
    }

    // `lore file write --path <repo path> --output <file>` extracts the file
    // as recorded in the current revision; it only writes to disk, so a
    // scratch file carries the bytes back.
    const std::filesystem::path scratch = MakeScratchFilePath(filePath);
    std::vector<std::string> args = {"file", "write", "--path", VCS::PathArgument(relPath, VCS::PathArgumentForm::NoEndOfOptions),
                                     "--output", PathToNativeUtf8(scratch)};
    auto result = LoreCommandExecutor::Execute(m_LoreExecutable, m_RepositoryRoot, args, true);

    std::string content;
    if (result.success)
    {
        std::ifstream file(scratch, std::ios::binary);
        if (file.is_open())
        {
            std::ostringstream buffer;
            buffer << file.rdbuf();
            content = buffer.str();
        }
    }
    else if (result.stopReason != VCSCommandExecutor::StopReason::Cancelled)
    {
        Logger::Log::Warning("Lore: file write failed for {}: {}", relPath, result.error);
    }

    std::error_code ec;
    std::filesystem::remove(scratch, ec);
    return content;
}

bool LoreIntegration::OpenDiff(const std::filesystem::path& filePath,
                               const std::filesystem::path& externalDiffTool)
{
    if (!m_IsRepository)
    {
        return false;
    }

    std::filesystem::path relPath;
    if (!VCS::TryGetPathForAction("Lore", "diff", filePath, m_RepositoryRoot, relPath))
    {
        return false;
    }

    if (!externalDiffTool.empty() && std::filesystem::exists(externalDiffTool))
    {
        const std::string base = ReadCommittedContent(filePath);
        return VCS::OpenExternalDiff(externalDiffTool, filePath, base);
    }

    // `lore diff <path>`: current revision against the working file.
    std::vector<std::string> args = {"diff", VCS::PathArgument(PathToUtf8(relPath), VCS::PathArgumentForm::NoEndOfOptions)};
    auto result = LoreCommandExecutor::Execute(m_LoreExecutable, m_RepositoryRoot, args, false);
    return result.success;
}

} // namespace GameEngine
