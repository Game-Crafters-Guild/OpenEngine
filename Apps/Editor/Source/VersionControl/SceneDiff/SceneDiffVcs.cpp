#include "VersionControl/SceneDiff/SceneDiff.h"

#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "VCSIntegration/IVCSIntegration.h"
#include "VCSIntegration/VCSFileStatus.h"
#include "Types/FlatMap.h"

#include <fstream>
#include <mutex>
#include <sstream>

namespace GameEngine::Editor
{
namespace
{
// A base read costs a provider process. Every answer, an empty one too, is
// memoized on the active provider, the file's size and write time, and the file
// status. A base that moves with none of these changing keeps the old answer.
struct CachedSceneDiff
{
    std::string ProviderTypeId;
    std::uintmax_t Size = 0;
    std::filesystem::file_time_type WriteTime{};
    // A commit moves the base revision and leaves the file as it is; most commits
    // show as a status change, such as Modified to Clean.
    VCSFileStatus Status = VCSFileStatus::Clean;
    std::vector<SceneObjectDiff> Objects;
};

std::mutex g_CacheMutex;
FlatMap<std::string, CachedSceneDiff> g_Cache;

bool TryGetFileIdentity(const std::filesystem::path& path, std::uintmax_t& outSize,
                        std::filesystem::file_time_type& outWriteTime)
{
    std::error_code ec;
    outSize = std::filesystem::file_size(path, ec);
    if (ec)
        return false;
    outWriteTime = std::filesystem::last_write_time(path, ec);
    return !ec;
}

bool TryGetCurrentStatus(const std::filesystem::path& scenePath, VCSFileStatus& outStatus)
{
    EditorVcsProviderDescriptor provider;
    if (!EditorVcsProviderRegistry::Get().TryGetActiveProvider(provider) ||
        !provider.Integration)
        return false;
    outStatus = provider.Integration().GetFileStatus(scenePath);
    return true;
}

bool IsCurrent(const CachedSceneDiff& entry, const std::string& providerTypeId, std::uintmax_t size,
               std::filesystem::file_time_type writeTime, VCSFileStatus status)
{
    return entry.ProviderTypeId == providerTypeId && entry.Size == size &&
           entry.WriteTime == writeTime && entry.Status == status;
}

std::vector<SceneObjectDiff> BuildFromProvider(const EditorVcsProviderDescriptor& provider,
                                               VCSFileStatus status,
                                               const std::filesystem::path& scenePath)
{
    if (status == VCSFileStatus::Ignored || status == VCSFileStatus::NotConfigured)
        return {};

    std::ifstream file(scenePath, std::ios::binary);
    if (!file.is_open())
        return {};
    std::ostringstream current;
    current << file.rdbuf();
    // An added or unversioned file has an empty base in every provider. A tracked
    // file needs a base read; an unavailable base is no diff, never a full-file add.
    const bool hasEmptyBaseline = status == VCSFileStatus::Added ||
                                  status == VCSFileStatus::Unversioned;
    if (!hasEmptyBaseline && !provider.GetBaseContent)
        return {};
    const std::string original = hasEmptyBaseline ? std::string{}
                                                   : provider.GetBaseContent(scenePath);
    if (original.empty() && !hasEmptyBaseline)
        return {};
    return BuildSceneDiff(original, current.str());
}
} // namespace

std::vector<SceneObjectDiff> LoadVersionControlledSceneDiff(const std::filesystem::path& scenePath)
{
    if (scenePath.empty() || scenePath.extension() != ".scene")
        return {};

    EditorVcsProviderDescriptor provider;
    if (!EditorVcsProviderRegistry::Get().TryGetActiveProvider(provider) ||
        !provider.Integration)
        return {};
    // Every provider answers status from its polled snapshot, with no process.
    const VCSFileStatus status = provider.Integration().GetFileStatus(scenePath);

    std::uintmax_t size = 0;
    std::filesystem::file_time_type writeTime{};
    const bool hasIdentity = TryGetFileIdentity(scenePath, size, writeTime);
    const std::string key = scenePath.generic_string();

    if (hasIdentity)
    {
        std::lock_guard<std::mutex> lock(g_CacheMutex);
        const CachedSceneDiff* cached = g_Cache.Find(key);
        if (cached && IsCurrent(*cached, provider.TypeId, size, writeTime, status))
            return cached->Objects;
    }

    std::vector<SceneObjectDiff> objects = BuildFromProvider(provider, status, scenePath);
    if (!hasIdentity)
        return objects;

    CachedSceneDiff entry;
    entry.ProviderTypeId = provider.TypeId;
    entry.Size = size;
    entry.WriteTime = writeTime;
    entry.Status = status;
    entry.Objects = objects;
    std::lock_guard<std::mutex> lock(g_CacheMutex);
    g_Cache.InsertOrAssign(key, std::move(entry));
    return objects;
}

void InvalidateVersionControlledSceneDiffCache()
{
    std::lock_guard<std::mutex> lock(g_CacheMutex);
    g_Cache.Clear();
}

bool InvalidateVersionControlledSceneDiffsWhoseStatusChanged()
{
    // Status comes from the provider's cached snapshot, so an idle poll — the
    // common case, since the broadcast fires whether or not anything changed —
    // costs no process here and no refresh downstream.
    std::vector<std::pair<std::string, VCSFileStatus>> current;
    {
        std::lock_guard<std::mutex> lock(g_CacheMutex);
        current.reserve(g_Cache.Size());
        for (const auto& [path, entry] : g_Cache)
            current.emplace_back(path, entry.Status);
    }

    std::vector<std::string> stale;
    for (const auto& [path, cachedStatus] : current)
    {
        VCSFileStatus status = VCSFileStatus::Clean;
        if (TryGetCurrentStatus(path, status) && status != cachedStatus)
            stale.push_back(path);
    }
    if (stale.empty())
        return false;

    std::lock_guard<std::mutex> lock(g_CacheMutex);
    for (const std::string& path : stale)
        g_Cache.Erase(path);
    return true;
}

} // namespace GameEngine::Editor
