#include "EZTreeECS/EZTreeService.h"

#include "Core/Engine.h"
#include "EZTreeECS/Components/EZTreeComponent.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"

#include <algorithm>
#include <array>
#include <cassert>

namespace GameEngine::EZTreeECS
{
namespace
{

uint32 CountLivePartRows(const TreeRuntimeState& state)
{
    constexpr uint32 kInvalidSlot = Rendering::GPUScene::kInvalidInstanceIndex;
    uint32 count = 0;
    if (state.BranchInstanceIndex != kInvalidSlot)
        ++count;
    if (state.LeafInstanceIndex != kInvalidSlot)
        ++count;
    if (state.TrellisInstanceIndex != kInvalidSlot)
        ++count;
    return count;
}

void ReleasePartInstance(const Rendering::GPUScene& scene,
                         std::span<const float> deformationMargins,
                         uint32& index,
                         std::array<uint32, 3>& slots,
                         std::size_t& slotCount,
                         std::vector<Engine::Renderer::ShadowCasterChangeSphere>& changedCasters)
{
    if (index == Rendering::GPUScene::kInvalidInstanceIndex)
        return;
    assert(index < scene.GetInstances().size() &&
           "EZTree runtime row index exceeds GPUScene instance count");
    const Rendering::GPUInstance row = scene.GetInstances()[index];
    changedCasters.push_back(Engine::Renderer::EnclosingCasterSphere(
        row, row, Engine::Renderer::ShadowCasterChangeSource::Presence, deformationMargins));
    slots[slotCount++] = index;
    index = Rendering::GPUScene::kInvalidInstanceIndex;
}

void ReleaseMeshFrom(Engine::Renderer::RenderServices* renderServices, const GUID& key)
{
    if (!renderServices || key.IsNull())
        return;
    renderServices->GetMeshGPURegistry().UnregisterModel(key);
}

} // namespace

void ResetTreeComponentRuntimeFields(Components::EZTree& tree)
{
    constexpr uint32 kInvalidSlot = Rendering::GPUScene::kInvalidInstanceIndex;
    tree.RuntimeBranchInstanceIndex = kInvalidSlot;
    tree.RuntimeLeafInstanceIndex = kInvalidSlot;
    tree.RuntimeTrellisInstanceIndex = kInvalidSlot;
    tree.RuntimeMeshGuid.fill(0u);
    tree.RuntimeMeshHandleId = 0u;
    tree.RuntimeBranchMeshHandleId = 0u;
    tree.RuntimeLeafMeshHandleId = 0u;
    tree.RuntimeTrellisMeshHandleId = 0u;
    tree.RuntimeOptionsHash = 0u;
    tree.RuntimeMaterialHash = 0u;
    tree.RuntimeMaterialsAwaitLoad = false;
}

void SyncTreeComponentRuntimeFields(Components::EZTree& tree, const TreeRuntimeState& state)
{
    tree.RuntimeOptionsHash = state.OptionsHash;
    tree.RuntimeMaterialHash = state.MaterialHash;
    tree.RuntimeMeshHandleId = state.CombinedMeshHandleId;
    tree.RuntimeBranchMeshHandleId = state.BranchMeshHandleId;
    tree.RuntimeLeafMeshHandleId = state.LeafMeshHandleId;
    tree.RuntimeTrellisMeshHandleId = state.TrellisMeshHandleId;
    tree.RuntimeBranchInstanceIndex = state.BranchInstanceIndex;
    tree.RuntimeLeafInstanceIndex = state.LeafInstanceIndex;
    tree.RuntimeTrellisInstanceIndex = state.TrellisInstanceIndex;
    std::copy(state.MeshGuid.GetData().begin(), state.MeshGuid.GetData().end(), tree.RuntimeMeshGuid.begin());
    tree.RuntimeMaterialsAwaitLoad = state.MaterialsAwaitLoad;
}

EZTreeService& EZTreeService::Get()
{
    static EZTreeService service;
    return service;
}

EZTreeService* EZTreeService::TryGet()
{
    return &Get();
}

void EZTreeService::Initialize(Engine::Renderer::RenderServices* renderServices)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    assert(m_TreeRuntimes.empty() && "EZTreeService::Initialize expects Shutdown before re-initializing");
    assert(m_PendingCasterChanges.Empty() && "EZTreeService::Initialize expects empty pending caster changes");
    m_RenderServices = renderServices;
    m_WarnedServiceDown.store(false, std::memory_order_release);
}

void EZTreeService::Shutdown()
{
    Engine::Renderer::RenderServices* renderServices = nullptr;
    RuntimeMap remaining;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        renderServices = m_RenderServices;
        m_RenderServices = nullptr;
        remaining.swap(m_TreeRuntimes);
        m_PendingCasterChanges.Clear();
    }

    if (renderServices)
    {
        std::vector<Engine::Renderer::ShadowCasterChangeSphere> ignoredCasters;
        uint32 totalUnfreedRows = 0u;
        for (auto& [key, state] : remaining)
        {
            ignoredCasters.clear();
            totalUnfreedRows += ReleaseTreeResources(*renderServices, state, ignoredCasters);
        }
        if (totalUnfreedRows != 0u)
            WarnUnfreedOnServiceDown(totalUnfreedRows, 0u);
    }
    else
    {
        uint32 totalUnfreedRows = 0u;
        uint32 totalUnfreedMeshes = 0u;
        for (const auto& [key, state] : remaining)
        {
            totalUnfreedRows += CountLivePartRows(state);
            if (!state.MeshGuid.IsNull())
                ++totalUnfreedMeshes;
        }
        if (totalUnfreedRows != 0u || totalUnfreedMeshes != 0u)
            WarnUnfreedOnServiceDown(totalUnfreedRows, totalUnfreedMeshes);
    }

    m_WarnedServiceDown.store(false, std::memory_order_release);
}

Rendering::MeshGPUHandle EZTreeService::RegenerateMesh(const GUID& key,
                                                       const EZTree::TreeOptions& options,
                                                       EZTree::GeneratedTree* outTree)
{
    EZTree::Generator generator;
    EZTree::GeneratedTree tree = generator.Generate(options);
    Rendering::MeshGPUHandle handle{};
    Engine::Renderer::RenderServices* renderServices = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        renderServices = m_RenderServices;
    }
    if (renderServices)
    {
        handle = renderServices->GetMeshGPURegistry().RegisterSubmesh(
            Rendering::MeshGPUKey{key, 0u},
            tree.combined,
            true);
    }
    if (outTree)
        *outTree = std::move(tree);
    return handle;
}

void EZTreeService::ReleaseMesh(const GUID& key)
{
    ReleaseMeshFrom(ResolveRenderServices(), key);
}

std::optional<TreeRuntimeState> EZTreeService::FindTreeRuntime(uint64 worldId, ECS::EntityHandle entity) const
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    const auto found = m_TreeRuntimes.find(TreeRuntimeKey{worldId, entity.Bits()});
    if (found == m_TreeRuntimes.end())
        return std::nullopt;
    return found->second;
}

void EZTreeService::StoreTreeRuntime(uint64 worldId, ECS::EntityHandle entity, const TreeRuntimeState& state)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_TreeRuntimes.insert_or_assign(TreeRuntimeKey{worldId, entity.Bits()}, state);
}

void EZTreeService::EraseTreeRuntime(uint64 worldId, ECS::EntityHandle entity)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_TreeRuntimes.erase(TreeRuntimeKey{worldId, entity.Bits()});
}

uint32 EZTreeService::ReleasePartInstances(Engine::Renderer::RenderServices& renderServices,
                                           TreeRuntimeState& state,
                                           std::vector<Engine::Renderer::ShadowCasterChangeSphere>& changedCasters)
{
    constexpr uint32 kInvalidSlot = Rendering::GPUScene::kInvalidInstanceIndex;
    auto* scene = renderServices.GetGPUScene();
    if (!scene)
    {
        const uint32 unfreedRows = CountLivePartRows(state);
        state.BranchInstanceIndex = kInvalidSlot;
        state.LeafInstanceIndex = kInvalidSlot;
        state.TrellisInstanceIndex = kInvalidSlot;
        return unfreedRows;
    }

    const std::span<const float> margins = renderServices.Materials().MaterialDeformationMarginSpanAsLastCulled();
    std::array<uint32, 3> slots{};
    std::size_t slotCount = 0;
    ReleasePartInstance(*scene, margins, state.BranchInstanceIndex, slots, slotCount, changedCasters);
    ReleasePartInstance(*scene, margins, state.LeafInstanceIndex, slots, slotCount, changedCasters);
    ReleasePartInstance(*scene, margins, state.TrellisInstanceIndex, slots, slotCount, changedCasters);
    if (slotCount != 0)
        scene->RemoveInstances(std::span<const uint32>(slots.data(), slotCount));
    return 0u;
}

uint32 EZTreeService::ReleaseTreeResources(Engine::Renderer::RenderServices& renderServices,
                                           TreeRuntimeState& state,
                                           std::vector<Engine::Renderer::ShadowCasterChangeSphere>& changedCasters)
{
    const uint32 unfreedRows = ReleasePartInstances(renderServices, state, changedCasters);
    ReleaseMeshFrom(&renderServices, state.MeshGuid);
    state.MeshGuid = GUID::Null();
    state.CombinedMeshHandleId = 0u;
    state.BranchMeshHandleId = 0u;
    state.LeafMeshHandleId = 0u;
    state.TrellisMeshHandleId = 0u;
    state.OptionsHash = 0u;
    state.MaterialHash = 0u;
    state.MaterialsAwaitLoad = false;
    return unfreedRows;
}

void EZTreeService::ReleaseTreeForEntity(uint64 worldId, ECS::EntityHandle entity, Components::EZTree& tree)
{
    std::optional<TreeRuntimeState> state = TakeTreeRuntime(worldId, entity);
    if (state.has_value())
    {
        if (Engine::Renderer::RenderServices* renderServices = ResolveRenderServices())
        {
            std::vector<Engine::Renderer::ShadowCasterChangeSphere> releasedCasters;
            releasedCasters.reserve(3u);
            const uint32 unfreedRows = ReleaseTreeResources(*renderServices, *state, releasedCasters);
            if (unfreedRows != 0u)
            {
                ClearPendingCasterChanges(worldId);
                WarnUnfreedOnServiceDown(unfreedRows, 0u);
            }
            else if (!releasedCasters.empty())
            {
                QueuePendingCasterChanges(worldId, releasedCasters);
            }
        }
        else
        {
            const uint32 unfreedRows = CountLivePartRows(*state);
            const uint32 unfreedMeshes = state->MeshGuid.IsNull() ? 0u : 1u;
            ClearPendingCasterChanges(worldId);
            WarnUnfreedOnServiceDown(unfreedRows, unfreedMeshes);
        }
    }
    ResetTreeComponentRuntimeFields(tree);
}

void EZTreeService::DrainPendingCasterChanges(uint64 worldId,
                                              std::vector<Engine::Renderer::ShadowCasterChangeSphere>& outChanges)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    auto* queued = m_PendingCasterChanges.Find(worldId);
    if (!queued)
        return;
    outChanges.insert(outChanges.end(), queued->begin(), queued->end());
    m_PendingCasterChanges.Erase(worldId);
}

Engine::Renderer::RenderServices* EZTreeService::ResolveRenderServices() const
{
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        if (m_RenderServices)
            return m_RenderServices;
    }
    return EngineCore::GetInstance().GetRenderServices();
}

std::optional<TreeRuntimeState> EZTreeService::TakeTreeRuntime(uint64 worldId, ECS::EntityHandle entity)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    const auto found = m_TreeRuntimes.find(TreeRuntimeKey{worldId, entity.Bits()});
    if (found == m_TreeRuntimes.end())
        return std::nullopt;
    TreeRuntimeState state = found->second;
    m_TreeRuntimes.erase(found);
    return state;
}

void EZTreeService::QueuePendingCasterChanges(uint64 worldId,
                                              std::span<const Engine::Renderer::ShadowCasterChangeSphere> spheres)
{
    if (spheres.empty())
        return;
    std::lock_guard<std::mutex> lock(m_Mutex);
    auto& queue = m_PendingCasterChanges.GetOrInsert(worldId);
    queue.insert(queue.end(), spheres.begin(), spheres.end());
}

void EZTreeService::ClearPendingCasterChanges(uint64 worldId)
{
    std::lock_guard<std::mutex> lock(m_Mutex);
    m_PendingCasterChanges.Erase(worldId);
}

void EZTreeService::WarnUnfreedOnServiceDown(uint32 unfreedRows, uint32 unfreedMeshes)
{
    if (unfreedRows == 0u && unfreedMeshes == 0u)
        return;
    bool expected = false;
    if (!m_WarnedServiceDown.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
        return;
    Logger::Log::Warning(
        "[EZTree] RenderServices is unavailable during tree release; {} GPU scene row(s) and {} mesh(es) "
        "could not be freed (further warnings suppressed until RenderServices restarts)",
        unfreedRows, unfreedMeshes);
}

} // namespace GameEngine::EZTreeECS
