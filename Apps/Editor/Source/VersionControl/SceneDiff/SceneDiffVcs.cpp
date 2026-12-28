#include "VersionControl/SceneDiff/SceneDiffVcs.h"

#include "FileSystem/FileIdentity.h"
#include "FileSystem/SharedFileRead.h"
#include "Logger/Logger.h"
#include "Types/PathUtils.h"
#include "VCSIntegration/IVCSIntegration.h"
#include "VCSIntegration/VCSOperationHelpers.h"

#include <chrono>
#include <system_error>
#include <utility>

namespace GameEngine::Editor
{
namespace
{
double MillisecondsSince(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

bool IsStillValid(const SceneChangesInputs& inputs, const SceneDiffSource& now)
{
    if (!inputs.Known || *inputs.Known == now)
        return inputs.Known.has_value();
    // A provider reports Clean before its first poll and right after a save. When the load found changes under such a
    // Clean, the Modified of the next poll tells nothing new.
    SceneDiffSource confirmed = *inputs.Known;
    confirmed.Status = VCSFileStatus::Modified;
    return inputs.KnownNamesChanges && inputs.Known->Status == VCSFileStatus::Clean && confirmed == now;
}

// The base content of the scene. Empty content for a file that version control does not hold yet: every provider has
// an empty base for it. nullopt when no base is available, which is no diff and never a scene of added entities.
std::optional<std::string> ReadBaseContent(const EditorVcsProviderDescriptor& provider, VCSFileStatus status,
                                           const std::filesystem::path& filePath, const std::atomic<bool>& abort)
{
    if (status == VCSFileStatus::Added || status == VCSFileStatus::Unversioned)
        return std::string{};
    if (!provider.GetBaseContent)
        return std::nullopt;
    std::optional<std::string> content;
    // Binds `abort` to the provider's process, so a newer request does not wait for this one.
    (void)VCS::RunRemoteCommand(abort, [&]
                                {
                                    content = provider.GetBaseContent(filePath);
                                    return content.has_value();
                                });
    return content;
}

SceneChanges ReadSceneChanges(const EditorVcsProviderDescriptor& provider, const LoadedSceneChanges& loaded,
                              const std::atomic<bool>& abort)
{
    const VCSFileStatus status = loaded.Source.Status;
    if (!loaded.Source.File || loaded.FilePath.extension() != ".scene" || status == VCSFileStatus::Ignored ||
        status == VCSFileStatus::NotConfigured)
        return {};

    const auto baseStart = std::chrono::steady_clock::now();
    const std::optional<std::string> base = ReadBaseContent(provider, status, loaded.FilePath, abort);
    const double baseMs = MillisecondsSince(baseStart);
    if (!base || abort.load(std::memory_order_acquire))
        return {};

    const auto readStart = std::chrono::steady_clock::now();
    std::string current;
    if (!ReadFileTextShared(loaded.FilePath, current) || abort.load(std::memory_order_acquire))
        return {};
    const double readMs = MillisecondsSince(readStart);

    const auto compareStart = std::chrono::steady_clock::now();
    SceneChanges changes = FindSceneChanges(*base, current, abort);
    if (abort.load(std::memory_order_acquire))
        return {};
    Logger::Log::Debug("Scene diff: {} has {} changed entities, {} sections parsed (base read {:.0f} ms, file read "
                       "{:.0f} ms, compare {:.0f} ms)",
                       PathToUtf8(loaded.FilePath.filename()), changes.Entities.size(), changes.ParsedSections, baseMs,
                       readMs, MillisecondsSince(compareStart));
    return changes;
}
} // namespace

std::filesystem::path ResolveSceneFilePath(const std::filesystem::path& scenePath)
{
    std::error_code error;
    std::filesystem::path resolved = std::filesystem::canonical(scenePath, error);
    return error ? scenePath : resolved;
}

LoadedSceneChanges LoadSceneChanges(const SceneChangesInputs& inputs, const std::atomic<bool>& abort)
{
    LoadedSceneChanges loaded;
    loaded.FilePath = ResolveSceneFilePath(inputs.ScenePath);
    loaded.Source.ProviderTypeId = inputs.Provider.TypeId;
    // Every provider answers from the snapshot of its last status poll, with no process.
    loaded.Source.Status = inputs.Provider.Integration().GetFileStatus(loaded.FilePath);
    // Read before the content, so a write during the load shows as a new source at the next check.
    loaded.Source.File = FileSystem::ReadFileFacts(loaded.FilePath);
    if (IsStillValid(inputs, loaded.Source))
        return loaded;

    auto changes = std::make_unique<const SceneChanges>(ReadSceneChanges(inputs.Provider, loaded, abort));
    if (!abort.load(std::memory_order_acquire))
        loaded.Changes = std::move(changes);
    return loaded;
}

} // namespace GameEngine::Editor
