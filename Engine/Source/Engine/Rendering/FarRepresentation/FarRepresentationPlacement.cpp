#include "Engine/Rendering/FarRepresentation/FarRepresentationPlacement.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/LodAssetSettings.h"
#include "Assets/ModelAsset.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Rendering/FarRepresentation.h"
#include "Components/Rendering/MeshRenderer.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelRenderSetup.h"
#include "Logger/Logger.h"
#include "Mathematics/Geometry.h"
#include "Rendering/Common/MatrixUtils.h"
#include "Scene/SceneIO.h"
#include "SplineECS/SplineService.h"
#include "Types/FlatMap.h"
#include "Types/PathUtils.h"

#include <algorithm>
#include <utility>

namespace GameEngine::Engine::Renderer
{

namespace
{

using RootIndex = Vector<std::pair<ECS::EntityHandle, uint32>>;

// Orders by the handle only. The pair's own order does not: EntityHandle converts to bool, so the pair
// compares the handles as two equal bools and sorts by the index.
bool RootBefore(const RootIndex::value_type& first, const RootIndex::value_type& second)
{
    return first.first < second.first;
}

const uint32* FindRoot(const RootIndex& roots, ECS::EntityHandle entity)
{
    const auto found = std::lower_bound(roots.begin(), roots.end(), entity,
                                        [](const auto& entry, ECS::EntityHandle key) { return entry.first < key; });
    return found != roots.end() && found->first == entity ? &found->second : nullptr;
}

// The placement of the nearest root at or above `part` whose model is `model`, or null.
FarPlacementParts* FindOwner(const ECS::World& world, ECS::EntityHandle part, const GUID& model, const RootIndex& roots,
                             Vector<FarPlacementParts>& placements)
{
    ECS::EntityHandle entity = part;
    for (std::size_t depth = 0; depth < Components::kMaxHierarchyDepth && entity.IsValid(); ++depth)
    {
        if (const uint32* index = FindRoot(roots, entity); index && placements[*index].Model == model)
            return &placements[*index];
        const Components::Parent* parent = world.GetComponent<Components::Parent>(entity);
        entity = parent ? parent->Entity : ECS::EntityHandle{};
    }
    return nullptr;
}

// The submesh whose registered handle `part` is bound to, or submeshCount when it is bound to none of them.
uint32 BoundSubmesh(const Rendering::MeshGPURegistry& registry, const GUID& model, uint32 submeshCount,
                    const Components::MeshRenderer& part)
{
    for (uint32 submesh = 0; submesh < submeshCount; ++submesh)
    {
        const Rendering::MeshGPUHandle handle = registry.FindHandle({model, submesh});
        if (handle.IsValid() && static_cast<uint64>(handle) == part.meshGpuHandleId)
            return submesh;
    }
    return submeshCount;
}

bool RanksBefore(const FarCombinationRank& first, const FarCombinationRank& second)
{
    const bool firstBuilt = first.BuildPlacements > 0;
    const bool secondBuilt = second.BuildPlacements > 0;
    if (firstBuilt != secondBuilt)
        return firstBuilt;
    if (first.BuildPlacements != second.BuildPlacements)
        return first.BuildPlacements > second.BuildPlacements;
    return first.Identity < second.Identity;
}

void CountCombination(Vector<FarCombinationCount>& counts, const GUID& model, const FarCombination& combination,
                      float reach)
{
    for (FarCombinationCount& count : counts)
    {
        if (count.Model == model && count.Combination == combination)
        {
            ++count.Placements;
            count.Reach = std::max(count.Reach, reach);
            return;
        }
    }
    counts.push_back({model, combination, 1u, reach});
}

// The box of the world positions of every entity of `world` with a Transform, relative to `origin`, the first of them.
Mathematics::AABB EntityPositionBox(ECS::World& world, Mathematics::WorldPosition& origin)
{
    Vector<ECS::EntityHandle> entities;
    world.Query<ECS::Read<Components::Transform>>().Each(
        [&entities](ECS::EntityHandle entity, const Components::Transform&) { entities.push_back(entity); });
    Mathematics::AABB box = Mathematics::AABB::Empty();
    for (ECS::EntityHandle entity : entities)
    {
        const Mathematics::WorldPosition position = Components::ComputeWorldPose(world, entity).Position;
        if (box.IsEmpty())
            origin = position;
        box.Expand(position - origin);
    }
    return box;
}

// The reach of the placement at `root` (FarCombinationCount::Reach) in a scene whose entity box is `box` from `origin`.
float PlacementReach(ECS::World& world, ECS::EntityHandle root, const Mathematics::AABB& box,
                     const Mathematics::WorldPosition& origin)
{
    const Components::WorldTransform pose = Components::ComputeWorldPose(world, root);
    const Mathematics::Vector3 at = pose.Position - origin;
    const Mathematics::Vector3 toFarthest{std::max(at.x - box.min.x, box.max.x - at.x),
                                          std::max(at.y - box.min.y, box.max.y - at.y),
                                          std::max(at.z - box.min.z, box.max.z - at.z)};
    const float scale = Rendering::MatrixUtils::LargestAxisScale(pose.ToMatrix4x4(Mathematics::Vector3{}).Data());
    return scale > 0.0f ? toFarthest.Length() / scale : 0.0f;
}

// Binds each part of a scratch world to the submesh entry the registry already holds for it; a part of a
// model that is not resident or not registered stays unbound, so its placement stays pending.
void BindRegisteredParts(ECS::World& world, const Rendering::MeshGPURegistry& registry, AssetManager& assets)
{
    world.Query<ECS::Write<Components::MeshRenderer>>().Each(
        [&registry, &assets](Components::MeshRenderer& part)
        {
            if (part.meshGpuHandleId != 0u || part.modelAssetGuid.IsNull())
                return;
            const GUID model = part.modelAssetGuid.ToGuid();
            const SharedPtr<Asset> asset = assets.GetAsset(model);
            const auto* modelAsset = dynamic_cast<const ModelAsset*>(asset.get());
            if (!modelAsset)
                return;
            const Rendering::MeshGPUHandle handle = registry.FindHandle({model, ResolveSubmeshIndex(model, *modelAsset, part)});
            if (handle.IsValid())
                part.meshGpuHandleId = static_cast<uint64>(handle);
        });
}

} // namespace

void EnableFarPlacementLifecycleEvents(ECS::World& world)
{
    world.EnableLifecycleEvents<Components::FarRepresentation>();
    world.EnableLifecycleEvents<Components::MeshRenderer>();
    world.EnableLifecycleEvents<Components::Parent>();
}

FarPlacementGather GatherFarPlacements(ECS::World& world, FunctionRef<bool(const GUID&)> follows)
{
    FarPlacementGather gather;
    Vector<FarPlacementParts>& placements = gather.Placements;
    RootIndex roots;
    world.Query<ECS::Read<Components::FarRepresentation>>().Each(
        [&placements, &roots, follows](ECS::EntityHandle root, const Components::FarRepresentation& far)
        {
            if (far.Model.IsNull() || !follows(far.Model.ToGuid()))
                return;
            roots.emplace_back(root, static_cast<uint32>(placements.size()));
            placements.push_back({root, far.Model.ToGuid(), {}});
        });
    std::sort(roots.begin(), roots.end(), RootBefore);

    // The hierarchy walk reads other entities, so it runs after the query, not inside it. A part finds only a root
    // of its own model, so a part of a model that is not followed is skipped before the walk.
    world.Query<ECS::Read<Components::MeshRenderer>>().Each(
        [&gather, follows](ECS::EntityHandle part, const Components::MeshRenderer& renderer)
        {
            if (renderer.shadowCasting != Components::ShadowCasting::ShadowsOnly && !renderer.modelAssetGuid.IsNull() &&
                follows(renderer.modelAssetGuid.ToGuid()))
                gather.Unplaced.push_back({part, renderer.modelAssetGuid.ToGuid()});
        });
    if (roots.empty())
        return gather;
    std::size_t kept = 0;
    for (const FarUnplacedPart& candidate : gather.Unplaced)
    {
        if (FarPlacementParts* owner = FindOwner(world, candidate.Part, candidate.Model, roots, placements))
            owner->Parts.push_back(candidate.Part);
        else
            gather.Unplaced[kept++] = candidate;
    }
    gather.Unplaced.resize(kept);
    return gather;
}

bool IsImpostorOn(const AssetRegistry& registry, const GUID& model)
{
    AssetMetadata metadata{};
    if (!registry.TryGetAssetMetadata(model, metadata) || metadata.Path.empty())
        return false;
    return LodAssetSettings::LoadImpostor(registry, metadata.Path);
}

Vector<ECS::EntityHandle> FarReasonParts(const ECS::World& world, const FarPlacementParts& placement,
                                         const Rendering::MeshGPURegistry& registry, const FarCombinationResult& result)
{
    Vector<ECS::EntityHandle> parts;
    if (result.State != FarPlacementState::TwoMaterials && result.State != FarPlacementState::PartWithoutMaterial)
        return parts;
    const Rendering::MeshGPUHandle submesh = registry.FindHandle({placement.Model, result.Submesh});
    if (!submesh.IsValid())
        return parts;
    for (ECS::EntityHandle entity : placement.Parts)
    {
        const Components::MeshRenderer* part = world.GetComponent<Components::MeshRenderer>(entity);
        if (!part || part->meshGpuHandleId != static_cast<uint64>(submesh))
            continue;
        if (result.State == FarPlacementState::TwoMaterials || DrawnMaterialGuid(registry, *part).IsNull())
            parts.push_back(entity);
    }
    return parts;
}

Vector<uint32> CountFarModelNodes(const ModelAsset& model)
{
    Vector<uint32> nodes;
    nodes.reserve(model.GetMeshCount());
    for (const Mesh& mesh : model.GetMeshes())
        nodes.push_back(1u + static_cast<uint32>(mesh.ExtraPlacements.size()));
    return nodes;
}

FarCombinationResult FormFarCombination(const ECS::World& world, const FarPlacementParts& placement,
                                        const Rendering::MeshGPURegistry& registry,
                                        std::span<const uint32> nodesPerSubmesh, FarCombinationScratch& scratch)
{
    FarCombinationResult result;
    // With no counted part the model may never load, so this does not wait for it.
    if (placement.Parts.empty())
    {
        result.State = FarPlacementState::NothingDrawn;
        return result;
    }
    if (nodesPerSubmesh.empty())
        return result;
    const uint32 submeshCount = static_cast<uint32>(nodesPerSubmesh.size());
    scratch.Materials.assign(submeshCount, GUID{});
    scratch.DrawingParts.assign(submeshCount, 0u);
    scratch.PartsWithoutMaterial.assign(submeshCount, 0u);
    scratch.TwoMaterials.assign(submeshCount, 0u);
    Vector<GUID>& materials = scratch.Materials;
    Vector<uint32>& drawingParts = scratch.DrawingParts;
    Vector<uint8>& twoMaterials = scratch.TwoMaterials;
    for (ECS::EntityHandle entity : placement.Parts)
    {
        const Components::MeshRenderer* part = world.GetComponent<Components::MeshRenderer>(entity);
        if (!part)
            continue;
        const Rendering::MeshGPUEntry* entry = part->meshGpuHandleId != 0u ? FindRendererMeshEntry(registry, *part) : nullptr;
        const uint32 submesh = entry ? BoundSubmesh(registry, placement.Model, submeshCount, *part) : submeshCount;
        // A part with no material of its own is resolved once its model's slot materials are kept.
        if (submesh == submeshCount || (part->materialAssetGuid.IsNull() && !entry->FollowMaterialKept))
            return result;
        const GUID material = DrawnMaterialGuid(registry, *part);
        if (material.IsNull())
        {
            ++scratch.PartsWithoutMaterial[submesh];
            continue;
        }
        ++drawingParts[submesh];
        if (materials[submesh].IsNull())
            materials[submesh] = material;
        else if (materials[submesh] != material)
            twoMaterials[submesh] = 1u;
    }

    bool drawsAny = false;
    for (uint32 submesh = 0; submesh < submeshCount; ++submesh)
    {
        result.Submesh = submesh;
        if (twoMaterials[submesh])
        {
            result.State = FarPlacementState::TwoMaterials;
            return result;
        }
        if (drawingParts[submesh] != 0u && drawingParts[submesh] < nodesPerSubmesh[submesh])
        {
            // A node short of a drawing part either has a part that draws no material, or has no part.
            const bool partsCoverNodes =
                drawingParts[submesh] + scratch.PartsWithoutMaterial[submesh] >= nodesPerSubmesh[submesh];
            result.State =
                partsCoverNodes ? FarPlacementState::PartWithoutMaterial : FarPlacementState::NodeWithoutPart;
            return result;
        }
        drawsAny = drawsAny || drawingParts[submesh] != 0u;
    }
    result.Submesh = 0;
    if (!drawsAny)
    {
        result.State = FarPlacementState::NothingDrawn;
        return result;
    }
    result.State = FarPlacementState::Formed;
    result.Combination.Materials.assign(materials.begin(), materials.end());
    return result;
}

void CountFarCombinations(const Scene::SceneDocument& document, const Rendering::MeshGPURegistry& registry,
                          AssetManager& assets, Vector<FarCombinationCount>& counts)
{
    ECS::World world;
    SplineECS::SplineService::RegisterWorldHooks(world);
    const Scene::SceneInstantiateResult placed = Scene::InstantiateSceneDocument(world, document);
    if (!placed)
    {
        Logger::Log::Warning("Impostors: scene '{}' does not load; its placements are not counted",
                             PathToUtf8(document.Path));
        return;
    }
    BindRegisteredParts(world, registry, assets);
    Mathematics::WorldPosition origin;
    const Mathematics::AABB box = EntityPositionBox(world, origin);
    FlatMap<GUID, Vector<uint32>> nodesByModel;
    FarCombinationScratch scratch;
    for (const FarPlacementParts& placement : GatherFarPlacements(world, [](const GUID&) { return true; }).Placements)
    {
        Vector<uint32>* nodes = nodesByModel.Find(placement.Model);
        if (!nodes)
        {
            const SharedPtr<Asset> asset = assets.GetAsset(placement.Model);
            const auto* model = dynamic_cast<const ModelAsset*>(asset.get());
            nodes = &nodesByModel.InsertOrAssign(placement.Model, model ? CountFarModelNodes(*model) : Vector<uint32>{});
        }
        const FarCombinationResult formed = FormFarCombination(world, placement, registry, *nodes, scratch);
        if (formed.State == FarPlacementState::Formed)
            CountCombination(counts, placement.Model, formed.Combination,
                             PlacementReach(world, placement.Root, box, origin));
    }
}

Vector<GUID> FarPlacedModels(ECS::World& world)
{
    Vector<GUID> models;
    world.Query<ECS::Read<Components::FarRepresentation>>().Each(
        [&models](const Components::FarRepresentation& far)
        {
            if (!far.Model.IsNull())
                models.push_back(far.Model.ToGuid());
        });
    std::sort(models.begin(), models.end());
    models.erase(std::unique(models.begin(), models.end()), models.end());
    return models;
}

Vector<FarCombinationCount> AdmitBuiltFarCombinations(std::span<const FarCombinationCount> counts)
{
    FlatMap<GUID, Vector<FarCombinationRank>> ranksByModel;
    for (const FarCombinationCount& count : counts)
    {
        Vector<FarCombinationRank>* ranks = ranksByModel.Find(count.Model);
        if (!ranks)
            ranks = &ranksByModel.InsertOrAssign(count.Model, {});
        ranks->push_back({ComputeFarIdentityHash(count.Model, count.Combination), count.Placements});
    }
    FlatMap<GUID, Vector<uint64>> keptByModel;
    for (const auto& [model, ranks] : ranksByModel)
        keptByModel.InsertOrAssign(model, AdmitFarCombinations(ranks));
    Vector<FarCombinationCount> admitted;
    for (const FarCombinationCount& count : counts)
    {
        const Vector<uint64>& kept = *keptByModel.Find(count.Model);
        if (std::find(kept.begin(), kept.end(), ComputeFarIdentityHash(count.Model, count.Combination)) != kept.end())
            admitted.push_back(count);
    }
    return admitted;
}

Vector<uint64> AdmitFarCombinations(std::span<const FarCombinationRank> combinations)
{
    Vector<FarCombinationRank> ranked(combinations.begin(), combinations.end());
    std::sort(ranked.begin(), ranked.end(), RanksBefore);
    Vector<uint64> admitted;
    admitted.reserve(std::min<size_t>(ranked.size(), kMaxFarFormsPerModel));
    for (size_t index = 0; index < ranked.size() && index < kMaxFarFormsPerModel; ++index)
        admitted.push_back(ranked[index].Identity);
    return admitted;
}

} // namespace GameEngine::Engine::Renderer
