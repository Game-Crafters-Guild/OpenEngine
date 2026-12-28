#pragma once

#include "AssetCore/GUID.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Events/Event.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/Types.h"

#include <memory>
#include <span>
#include <utility>

namespace GameEngine
{
class Asset;
class AssetManager;
class AssetRegistry;
} // namespace GameEngine
namespace GameEngine::Engine::Renderer { class RenderServices; }
namespace GameEngine::Rendering { class MeshGPURegistry; }

namespace GameEngine::SplineRecipes
{

// Residency-checked model cache shared by kit-piece spline controllers (placement and fence).
// Keeps weak asset handles so unloaded models never dangle, and tracks headless registrations
// so scene teardown releases them. Main thread only.
class SplinePieceModelCache
{
public:
    SplinePieceModelCache() = default;
    SplinePieceModelCache(const SplinePieceModelCache&) = delete;
    SplinePieceModelCache& operator=(const SplinePieceModelCache&) = delete;

    // Null when the model does not load: the cache then waits for its file (MissedModelChanges).
    const Engine::Renderer::ModelRenderResources* Resolve(
        Engine::Renderer::RenderServices* renderServices,
        Rendering::MeshGPURegistry& meshRegistry,
        const GUID& modelGuid);

    // Rises when the file of a model that did not load comes back or changes: the recipes that missed it can build now.
    uint64 MissedModelChanges() const { return m_MissedModelChanges; }

    void Clear();
    void ReleaseHeadlessModels(Rendering::MeshGPURegistry* meshRegistry);

private:
    struct Entry
    {
        std::weak_ptr<const Asset> AssetHandle;
        Engine::Renderer::ModelRenderResources Resources;
    };

    void WaitForFile(AssetManager& assets, const GUID& missedModel);
    void NoteChangedFiles(const AssetRegistry& registry, std::span<const GUID> changed);

    FlatMap<GUID, Entry> m_Entries;
    FlatSet<GUID> m_HeadlessRegisteredModels;
    FlatSet<GUID> m_MissedModels;
    uint64 m_MissedModelChanges = 0;
    EventSubscription m_FilesChanged; // of the AssetManager, from the first missed model
};

// Opens the gate of each recipe that missed a model when the file of a missed model came back or changed since
// `seenChanges`. True when one did. A state holds a SplineRebuildGate `Gate` and `MissesModel`.
template <typename StateMapT>
bool RetryMissedModels(const SplinePieceModelCache& cache, uint64& seenChanges, StateMapT& states)
{
    if (std::exchange(seenChanges, cache.MissedModelChanges()) == cache.MissedModelChanges())
        return false;
    for (auto& [recipe, state] : states)
    {
        if (state.MissesModel)
            state.Gate.MarkUnbuilt();
    }
    return true;
}

} // namespace GameEngine::SplineRecipes
