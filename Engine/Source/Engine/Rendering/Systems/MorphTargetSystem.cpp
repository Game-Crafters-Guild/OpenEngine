#include "ECSModules/Rendering/Systems/MorphTargetSystem.h"

#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <span>

namespace GameEngine::Engine::Renderer { using namespace ::GameEngine::Rendering; }

namespace GameEngine
{
namespace Engine::Renderer
{

namespace
{

GUID RuntimeMorphGuid(const GUID& modelGuid, uint64 worldId, ECS::EntityHandle entity, uint32 meshId)
{
    return GUID::Derive(
        modelGuid,
        "morph/runtime/" + std::to_string(worldId) + "/" +
            entity.ToString() + "/" + std::to_string(meshId));
}

// Resident-only lookup: never reaches disk, so it is safe under the registry's
// table mutex. Returns nullptr for a model that has not streamed in, which the
// caller treats exactly as an unloaded asset and retries next frame.
ModelAsset* ResidentModelAsset(const GUID& modelGuid)
{
    auto asset = EngineCore::GetInstance().GetAssetManager().GetAsset(modelGuid);
    return asset ? dynamic_cast<ModelAsset*>(asset.get()) : nullptr;
}

// Starts the load of a model that is not resident and does not wait for it.
// This system runs on a job worker, and the load needs workers to finish.
void RequestModelIfNotResident(const GUID& modelGuid)
{
    (void)EngineCore::GetInstance().GetAssetManager().GetAssetOrRequestLoad(modelGuid);
}

// The content hash of a model's mesh: the one its load computed, or a new one when the meshes changed after the load.
uint64 ModelMeshContentHash(const ModelAsset& model, uint32 meshId)
{
    const std::span<const uint64> loaded = model.GetMeshContentHashes();
    return loaded.size() == model.GetMeshCount() ? loaded[meshId] : ComputeMeshContentHash(model.GetMesh(meshId));
}

bool AnyNonZeroWeight(const Components::MorphTargetWeights& weights, uint32 count)
{
    const uint32 clampedCount = std::min(count, Components::MorphTargetWeights::kMaxWeights);
    for (uint32 i = 0; i < clampedCount; ++i)
    {
        if (std::abs(weights.weights[i]) > 1e-6f)
            return true;
    }
    return false;
}

void ClearGuid(uint8 (&bytes)[16])
{
    std::memset(bytes, 0, 16);
}

// Value-gated writes: this system visits every morph-carrying entity every
// frame, and MeshRenderer/LocalBounds are columns Changed<>-gated consumers
// probe. Write grants stamp the whole (chunk, column), so grants are taken
// only when a value actually differs — idle frames must not stamp (same
// idiom as SkyEnvironmentSystem's per-frame sun writes). New vertices are the
// exception: they always take the MeshRenderer grant.
void AssignMeshGpuHandle(ECS::World& world, ECS::EntityHandle entity,
                         const Components::MeshRenderer& meshRenderer, uint64 handleId)
{
    if (meshRenderer.meshGpuHandleId == handleId)
        return;
    if (auto* meshRendererW = world.GetComponentForWrite<Components::MeshRenderer>(entity))
        meshRendererW->meshGpuHandleId = handleId;
}

void WriteBounds(ECS::World& world, ECS::EntityHandle entity,
                 const Components::LocalBounds* localBounds,
                 const Rendering::MeshGPUEntry* entry)
{
    if (!localBounds || !entry)
        return;
    if (std::memcmp(&localBounds->Box, &entry->bounds, sizeof(localBounds->Box)) == 0)
        return;
    if (auto* localBoundsW = world.GetComponentForWrite<Components::LocalBounds>(entity))
        localBoundsW->Box = entry->bounds;
}

// False when the model was imported again in place after the copy was made, and when the upload of the copy failed. An
// empty source makes an empty copy, which is then right.
bool CopyIsCurrent(const Rendering::MeshGPUEntry& copy, const Rendering::MeshGPUEntry& source)
{
    return copy.MorphSourceHash == source.contentHash && (copy.contentHash != 0u || source.contentHash == 0u);
}

// Clears the copy's names in the component. The record of the part removes the copy: a component that was copied or put
// back can name the copy of another part.
void ForgetRuntimeMesh(Components::MorphTargetWeights& morph)
{
    ClearGuid(morph.runtimeModelGuid);
    morph.runtimeMeshGpuHandleId = 0;
}

} // namespace

MorphTargetSystem::MorphTargetSystem(RenderServices* renderServices)
    : m_RenderServices(renderServices)
{
}

MorphTargetSystem::~MorphTargetSystem() = default;

void MorphTargetSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    if (!m_RenderServices)
        return;

    auto& meshRegistry = m_RenderServices->GetMeshGPURegistry();
    const uint64 worldId = world.GetWorldId();

    m_SeenEntities.clear();

    // Request every model before the registry scope: without a job system the
    // load runs on this thread. The pass skips a model that is not resident and
    // uses it on a later frame. The test resolver skips this request.
    if (!m_ModelResolverForTest)
    {
        world.Query<ECS::Read<Components::MeshRenderer>,
                    ECS::Read<Components::MorphTargetWeights>>()
            .Each([](const Components::MeshRenderer& meshRenderer,
                     const Components::MorphTargetWeights& /*morph*/)
        {
            const GUID modelGuid = meshRenderer.modelAssetGuid.ToGuid();
            if (!modelGuid.IsNull())
                RequestModelIfNotResident(modelGuid);
        });
    }

    // This system runs on a job worker: its wave holds several systems, and at
    // least one of them (EZTreeExtraction) registers meshes too. Every lookup
    // below feeds a value used after the call returns — a Find() pointer handed
    // to WriteBounds, a handle written onto a component — so the exclusion has
    // to span the whole pass, not each call. Nothing inside it may block.
    Rendering::MeshGPURegistry::TableScope registryScope(meshRegistry);

    // MeshRenderer and LocalBounds are bound const. They are written through the
    // value-gated helpers above, or with a copy that takes new vertices;
    // MorphTargetWeights is a genuine per-frame write column (the names of the
    // source and of the copy) and stays Write-declared.
    // A switched-off MorphTargetWeights is still visited: the entity has to go
    // back to its source mesh, which only this pass can hand it.
    auto query = world.Query<ECS::Read<Components::MeshRenderer>,
                             ECS::Write<Components::MorphTargetWeights>,
                             ECS::Optional<Components::LocalBounds>,
                             ECS::Optional<ECS::ComponentDisabled<Components::MorphTargetWeights>>>();
    query.IncludeDisabled<Components::MorphTargetWeights>();
    bool meshWithTargetsSeen = false;
    query.Each([&](ECS::EntityHandle entity,
                   const Components::MeshRenderer& meshRenderer,
                   Components::MorphTargetWeights& morph,
                   const Components::LocalBounds* localBounds,
                   const ECS::ComponentDisabled<Components::MorphTargetWeights>* morphOff)
    {
        const GUID modelGuid = meshRenderer.modelAssetGuid.ToGuid();
        if (modelGuid.IsNull())
            return;

        const GUID previousSourceGuid = GUID::FromBytes(morph.sourceModelGuid);
        const bool sourceChanged =
            previousSourceGuid.IsNull() || previousSourceGuid != modelGuid || morph.sourceMeshId != meshRenderer.meshId;
        if (sourceChanged)
        {
            ForgetRuntimeMesh(morph);
            modelGuid.WriteBytes(morph.sourceModelGuid);
            morph.sourceMeshId = meshRenderer.meshId;
            morph.sourceMeshGpuHandleId = 0;
        }

        ModelAsset* modelAsset = m_ModelResolverForTest ? m_ModelResolverForTest(modelGuid)
                                                        : ResidentModelAsset(modelGuid);
        if (!modelAsset || !modelAsset->IsLoaded() || meshRenderer.meshId >= modelAsset->GetMeshCount())
            return;

        const Mesh& sourceMesh = modelAsset->GetMesh(meshRenderer.meshId);
        if (!sourceMesh.HasMorphTargets())
        {
            ForgetRuntimeMesh(morph);
            morph.weightCount = 0;
            return;
        }
        meshWithTargetsSeen = true;

        const uint32 targetCount = std::min<uint32>(
            static_cast<uint32>(sourceMesh.MorphTargets.size()),
            Components::MorphTargetWeights::kMaxWeights);
        morph.weightCount = targetCount;

        Rendering::MeshGPUHandle sourceHandle(morph.sourceMeshGpuHandleId);
        if (!sourceHandle.IsValid() || !meshRegistry.Find(sourceHandle))
        {
            sourceHandle = meshRegistry.FindHandle({modelGuid, meshRenderer.meshId});
            if (!sourceHandle.IsValid())
                sourceHandle = meshRegistry.RegisterSubmesh({modelGuid, meshRenderer.meshId}, sourceMesh);
            morph.sourceMeshGpuHandleId = sourceHandle.IsValid() ? static_cast<uint64>(sourceHandle) : 0;
        }

        if (morphOff || !AnyNonZeroWeight(morph, targetCount))
        {
            ForgetRuntimeMesh(morph);
            if (sourceHandle.IsValid())
            {
                AssignMeshGpuHandle(world, entity, meshRenderer, static_cast<uint64>(sourceHandle));
                WriteBounds(world, entity, localBounds, meshRegistry.Find(sourceHandle));
            }
            return;
        }

        m_SeenEntities.push_back(entity);

        Rendering::MeshGPUHandle runtimeHandle(morph.runtimeMeshGpuHandleId);
        const GUID previousRuntimeGuid = GUID::FromBytes(morph.runtimeModelGuid);
        // The strings of a key take heap memory, so a part that this system gave its copy keeps the key. A part that
        // was copied with its component names the key of another entity, and a changed source has cleared the key.
        const RuntimeMeshRecord* record = m_RuntimeMeshes.Find(entity);
        const bool ownsCopy = record && record->runtimeGuid == previousRuntimeGuid;
        const GUID runtimeGuid =
            ownsCopy ? previousRuntimeGuid : RuntimeMorphGuid(modelGuid, worldId, entity, meshRenderer.meshId);
        // The copy draws the material of its source, so a source with another handle needs another copy.
        const Rendering::MeshGPUEntry* runtimeEntry = meshRegistry.Find(runtimeHandle);
        const bool runtimeMissing = !runtimeEntry || runtimeEntry->MorphSource != sourceHandle;
        const Rendering::MeshGPUEntry* sourceEntry = meshRegistry.Find(sourceHandle);
        const bool runtimeCurrent =
            ownsCopy && !runtimeMissing && (!sourceEntry || CopyIsCurrent(*runtimeEntry, *sourceEntry));
        if (runtimeCurrent && std::memcmp(record->weights.data(), morph.weights, targetCount * sizeof(float)) == 0)
        {
            AssignMeshGpuHandle(world, entity, meshRenderer, static_cast<uint64>(runtimeHandle));
            WriteBounds(world, entity, localBounds, runtimeEntry);
            return;
        }

        // A new weight and new source vertices keep the key, so the copy keeps its handle and its mesh row and only its
        // vertices change.
        // A record with another key holds the copy of a mesh that this part does not draw now.
        if (record && record->runtimeGuid != runtimeGuid)
            meshRegistry.UnregisterSubmesh({record->runtimeGuid, 0});
        if (runtimeMissing)
            meshRegistry.UnregisterSubmesh({runtimeGuid, 0});

        if (!m_MorphBuffers)
            m_MorphBuffers = std::make_unique<MorphedMeshBuffers>();
        MorphMeshInto(sourceMesh, morph.weights, targetCount, *m_MorphBuffers);
        runtimeHandle = meshRegistry.RegisterMorphedSubmesh({runtimeGuid, 0}, m_MorphBuffers->Output, sourceHandle,
                                                            ModelMeshContentHash(*modelAsset, meshRenderer.meshId));
        if (!runtimeHandle.IsValid())
        {
            Logger::Log::Warning("MorphTargetSystem: failed to upload morphed mesh for entity {}", entity.ToString());
            if (sourceHandle.IsValid())
                AssignMeshGpuHandle(world, entity, meshRenderer, static_cast<uint64>(sourceHandle));
            ForgetRuntimeMesh(morph);
            return;
        }

        runtimeGuid.WriteBytes(morph.runtimeModelGuid);
        morph.runtimeMeshGpuHandleId = static_cast<uint64>(runtimeHandle);
        // The write grant alone marks the part: the extraction then reads its row again, also when the handle and the
        // bounds hold.
        if (auto* meshRendererW = world.GetComponentForWrite<Components::MeshRenderer>(entity))
            meshRendererW->meshGpuHandleId = morph.runtimeMeshGpuHandleId;
        WriteBounds(world, entity, localBounds, meshRegistry.Find(runtimeHandle));
        m_RuntimeMeshes.InsertOrAssign(entity, {runtimeGuid, std::to_array(morph.weights)});
    });

    // A face at rest keeps the morph buffers; they go when no visited entity has a resident mesh with targets.
    if (!meshWithTargetsSeen)
        m_MorphBuffers.reset();

    if (m_RuntimeMeshes.Empty())
        return;

    std::sort(m_SeenEntities.begin(), m_SeenEntities.end());
    m_RuntimeMeshes.EraseIf([this, &meshRegistry](ECS::EntityHandle entity, const RuntimeMeshRecord& record) {
        if (std::binary_search(m_SeenEntities.begin(), m_SeenEntities.end(), entity))
            return false;
        if (!record.runtimeGuid.IsNull())
            meshRegistry.UnregisterSubmesh({record.runtimeGuid, 0});
        return true;
    });
}

} // namespace Engine::Renderer
} // namespace GameEngine
