#include "SplineRecipes/SplinePieceModelCache.h"

#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Core/Engine.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Engine/Rendering/RenderServices.h"

#include <algorithm>
#include <optional>
#include <utility>

namespace GameEngine::SplineRecipes
{

const Engine::Renderer::ModelRenderResources* SplinePieceModelCache::Resolve(
    Engine::Renderer::RenderServices* renderServices,
    Rendering::MeshGPURegistry& meshRegistry,
    const GUID& modelGuid)
{
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (Entry* cached = m_Entries.Find(modelGuid))
    {
        const std::shared_ptr<const Asset> kept = cached->AssetHandle.lock();
        const SharedPtr<Asset> resident = assets ? assets->GetAsset(modelGuid) : SharedPtr<Asset>{};
        const bool assetCurrent =
            kept && resident && kept.get() == resident.get() &&
            cached->Resources.modelAsset == resident.get() &&
            cached->Resources.modelAsset->IsLoaded();
        const bool handleCurrent =
            cached->Resources.meshHandles.empty() ||
            meshRegistry.Find(cached->Resources.meshHandles[0]) != nullptr;
        if (assetCurrent && handleCurrent)
            return &cached->Resources;
        m_Entries.Erase(modelGuid);
    }

    std::optional<Engine::Renderer::ModelRenderResources> resolved =
        renderServices != nullptr
            ? Engine::Renderer::RegisterModelRenderResources(*renderServices, modelGuid)
            : Engine::Renderer::RegisterModelMeshesWithoutDevice(meshRegistry, modelGuid);
    if (!resolved.has_value() || !resolved->modelAsset)
    {
        if (assets)
            WaitForFile(*assets, modelGuid);
        return nullptr;
    }

    SharedPtr<Asset> resident = assets ? assets->GetAsset(modelGuid) : SharedPtr<Asset>{};
    if (!resident || resident.get() != resolved->modelAsset)
        return nullptr;

    if (!renderServices)
        m_HeadlessRegisteredModels.Insert(modelGuid);

    Entry& entry = m_Entries.GetOrInsert(modelGuid);
    entry.AssetHandle = resident;
    entry.Resources = std::move(*resolved);
    return &entry.Resources;
}

void SplinePieceModelCache::WaitForFile(AssetManager& assets, const GUID& missedModel)
{
    if (m_MissedModels.Empty())
        m_FilesChanged = assets.FilesChanged.Subscribe([this, &registry = assets.GetRegistry()](
                                                           std::span<const GUID> changed)
                                                       { NoteChangedFiles(registry, changed); });
    m_MissedModels.Insert(missedModel);
}

void SplinePieceModelCache::NoteChangedFiles(const AssetRegistry& registry, std::span<const GUID> changed)
{
    // A changed file goes by the GUID of its record, and a recipe can name the model by an older one.
    const bool missedModelChanged =
        std::any_of(m_MissedModels.begin(), m_MissedModels.end(),
                    [&registry, changed](const GUID& model)
                    { return std::ranges::find(changed, registry.ResolveRecordGuid(model)) != changed.end(); });
    if (!missedModelChanged)
        return;
    // Each recipe that missed a model tries again, and a model that is still missed is noted again.
    m_MissedModels.Clear();
    ++m_MissedModelChanges;
}

void SplinePieceModelCache::Clear()
{
    m_Entries.Clear();
}

void SplinePieceModelCache::ReleaseHeadlessModels(Rendering::MeshGPURegistry* meshRegistry)
{
    if (meshRegistry)
    {
        for (const GUID& guid : m_HeadlessRegisteredModels)
            meshRegistry->UnregisterModel(guid);
    }
    m_HeadlessRegisteredModels.Clear();
}

} // namespace GameEngine::SplineRecipes
