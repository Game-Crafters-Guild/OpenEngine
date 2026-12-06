#pragma once

#include "AssetCore/GUID.h"
#include "ECS/ECS.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ShadowCasterChanges.h"
#include "EZTree/EZTreeGenerator.h"
#include "Rendering/Core/GPUScene.h"
#include "Types/FlatMap.h"
#include "Types/Fnv1a.h"
#include "Types/Types.h"

#include <atomic>
#include <mutex>
#include <optional>
#include <span>
#include <vector>

namespace GameEngine
{
namespace Components
{
struct EZTree;
}

namespace Engine::Renderer
{
class RenderServices;
}

namespace EZTreeECS
{

// The service owns this state. The component holds a copy for editor readers.
// A zero hash or a zero mesh id on the component is a rebuild request.
struct TreeRuntimeState
{
    uint64 OptionsHash = 0;
    uint64 MaterialHash = 0;
    uint64 CombinedMeshHandleId = 0;
    uint64 BranchMeshHandleId = 0;
    uint64 LeafMeshHandleId = 0;
    uint64 TrellisMeshHandleId = 0;
    uint32 BranchInstanceIndex = Rendering::GPUScene::kInvalidInstanceIndex;
    uint32 LeafInstanceIndex = Rendering::GPUScene::kInvalidInstanceIndex;
    uint32 TrellisInstanceIndex = Rendering::GPUScene::kInvalidInstanceIndex;
    GUID MeshGuid{};
    bool MaterialsAwaitLoad = false;
};

void ResetTreeComponentRuntimeFields(Components::EZTree& tree);
void SyncTreeComponentRuntimeFields(Components::EZTree& tree, const TreeRuntimeState& state);

class EZTreeService
{
public:
    static EZTreeService& Get();
    static EZTreeService* TryGet();

    void Initialize(Engine::Renderer::RenderServices* renderServices);
    void Shutdown();

    Rendering::MeshGPUHandle RegenerateMesh(const GUID& key,
                                            const EZTree::TreeOptions& options,
                                            EZTree::GeneratedTree* outTree);
    void ReleaseMesh(const GUID& key);

    std::optional<TreeRuntimeState> FindTreeRuntime(uint64 worldId, ECS::EntityHandle entity) const;
    void StoreTreeRuntime(uint64 worldId, ECS::EntityHandle entity, const TreeRuntimeState& state);
    void EraseTreeRuntime(uint64 worldId, ECS::EntityHandle entity);

    // Removes live GPU scene rows in `state`, appends their departing shadow-caster spheres,
    // and resets the row indices. Returns the count of rows that could not be freed because
    // GPUScene was unavailable.
    uint32 ReleasePartInstances(Engine::Renderer::RenderServices& renderServices,
                                TreeRuntimeState& state,
                                std::vector<Engine::Renderer::ShadowCasterChangeSphere>& changedCasters);

    // Shared full-release path used by extraction regeneration, component removal, and shutdown:
    // releases live GPU scene rows, unregisters the procedural mesh, and clears `state`.
    uint32 ReleaseTreeResources(Engine::Renderer::RenderServices& renderServices,
                                TreeRuntimeState& state,
                                std::vector<Engine::Renderer::ShadowCasterChangeSphere>& changedCasters);

    // World removal hook entry point: removes ownership for `(worldId, entity)`, releases its
    // GPU resources, queues departing shadow-caster spheres for `worldId`, and clears `tree`.
    void ReleaseTreeForEntity(uint64 worldId, ECS::EntityHandle entity, Components::EZTree& tree);

    // Appends and clears any hook-queued shadow-caster spheres for `worldId`.
    void DrainPendingCasterChanges(uint64 worldId,
                                   std::vector<Engine::Renderer::ShadowCasterChangeSphere>& outChanges);

private:
    struct TreeRuntimeKey
    {
        uint64 WorldId = 0;
        uint64 EntityBits = 0;

        bool operator==(const TreeRuntimeKey&) const = default;
    };

    struct TreeRuntimeKeyHash
    {
        std::size_t operator()(const TreeRuntimeKey& key) const noexcept
        {
            return static_cast<std::size_t>(
                Hashing::HashCombine(Hashing::SplitMix64(key.WorldId), Hashing::SplitMix64(key.EntityBits)));
        }
    };

    using RuntimeMap = FastHashMap<TreeRuntimeKey, TreeRuntimeState, TreeRuntimeKeyHash>;

    Engine::Renderer::RenderServices* ResolveRenderServices() const;
    std::optional<TreeRuntimeState> TakeTreeRuntime(uint64 worldId, ECS::EntityHandle entity);
    void QueuePendingCasterChanges(uint64 worldId,
                                   std::span<const Engine::Renderer::ShadowCasterChangeSphere> spheres);
    void ClearPendingCasterChanges(uint64 worldId);
    void WarnUnfreedOnServiceDown(uint32 unfreedRows, uint32 unfreedMeshes);

    mutable std::mutex m_Mutex;
    Engine::Renderer::RenderServices* m_RenderServices = nullptr;
    RuntimeMap m_TreeRuntimes;
    // A world that is not drained keeps at most three spheres per released tree until Shutdown.
    FlatMap<uint64, std::vector<Engine::Renderer::ShadowCasterChangeSphere>> m_PendingCasterChanges;
    std::atomic<bool> m_WarnedServiceDown{false};
};

} // namespace EZTreeECS
} // namespace GameEngine
