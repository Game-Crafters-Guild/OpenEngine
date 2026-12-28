#include "Engine/Rendering/FarRepresentation/FarPlacementResults.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Rendering/FarRepresentation.h"
#include "Core/CpuProfiler.h"
#include "ECS/Components.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/ModelRenderSetup.h"

#include <algorithm>

namespace GameEngine::Engine::Renderer
{

namespace
{

template <typename C>
bool HasLifecycleEvents(const ECS::World& world)
{
    return world.IsLifecycleEventsEnabledFor(ECS::GetComponentTypeId<C>());
}

// The combinations one model's placements form, each once.
struct ModelCombinations
{
    GUID Model;
    Vector<uint64> Identities;
};

void AddCombination(Vector<ModelCombinations>& models, const GUID& model, uint64 identity)
{
    auto entry = std::find_if(models.begin(), models.end(),
                              [&model](const ModelCombinations& candidate) { return candidate.Model == model; });
    if (entry == models.end())
        entry = models.insert(models.end(), ModelCombinations{model, {}});
    if (std::find(entry->Identities.begin(), entry->Identities.end(), identity) == entry->Identities.end())
        entry->Identities.push_back(identity);
}

// Counts `root` as a placement of the far form `identity`; the far form keeps the first root counted.
void CountPlacement(FarModelPlacements& model, uint64 identity, ECS::EntityHandle root)
{
    for (FarFormPlacements& farForm : model.PlacementsPerFarForm)
        if (farForm.Identity == identity)
        {
            ++farForm.Count;
            return;
        }
    model.PlacementsPerFarForm.push_back({identity, 1u, root});
}

bool RankBefore(const FarCombinationRank& first, const FarCombinationRank& second)
{
    return first.Identity < second.Identity;
}

// The last version that any results object of the process gave out.
std::atomic<uint64> s_LastVersion{0};

} // namespace

FarPlacementResults::FarPlacementResults(Rendering::MeshGPURegistry& meshes, AssetManager& assets)
    : m_Meshes(meshes), m_Assets(assets)
{
}

FarPlacementResults::~FarPlacementResults() = default;

void FarPlacementResults::Update(ECS::World& world)
{
    GE_CPU_PROFILE_SCOPE("FarPlacementResults.Update");
    const bool ranksChanged = std::exchange(m_BuildRanksChanged, false);
    bool reset = false;
    m_FormHeld = HasChanged(world, reset) || ranksChanged || m_FormHeld;
    // A scene build binds parts in slices over many frames: hold their changes and form once when the build ends.
    // A reset forms at once, so the held results never name an entity of a cleared world.
    // A change outside a scene build (streaming, painting) forms every placement again in the same update.
    if (!m_FormHeld || (IsSceneBuildPumpActive() && !reset))
        return;
    m_FormHeld = false;
    Rebuild(world);
}

void FarPlacementResults::SetBuildRanks(Vector<FarCombinationRank> ranks)
{
    std::sort(ranks.begin(), ranks.end(), RankBefore);
    m_BuildRanks = std::move(ranks);
    m_HasBuildRanks = true;
    m_BuildRanksChanged = true;
}

void FarPlacementResults::ClearBuildRanks()
{
    if (!m_HasBuildRanks)
        return;
    m_BuildRanks.clear();
    m_HasBuildRanks = false;
    m_BuildRanksChanged = true;
}

const FarPlacementResult* FarPlacementResults::Find(ECS::EntityHandle root) const
{
    const auto found = std::lower_bound(m_Placements.begin(), m_Placements.end(), root,
                                        [](const auto& entry, ECS::EntityHandle key) { return entry.first < key; });
    return found != m_Placements.end() && found->first == root ? &found->second : nullptr;
}

const FarModelPlacements* FarPlacementResults::PlacementsOf(const GUID& model) const
{
    return m_Models.Find(model);
}

bool FarPlacementResults::HasChanged(ECS::World& world, bool& reset)
{
    if (m_WorldId != world.GetWorldId())
    {
        m_WorldId = world.GetWorldId();
        m_FarGate = {};
        m_RendererGate = {};
        m_ParentGate = {};
        reset = true;
    }
    const uint64 resetGeneration = world.GetLifecycleResetGeneration();
    reset = reset || resetGeneration != m_ResetGeneration;
    m_ResetGeneration = resetGeneration;
    bool changed = reset;
    const bool events = HasLifecycleEvents<Components::FarRepresentation>(world) &&
                        HasLifecycleEvents<Components::MeshRenderer>(world) &&
                        HasLifecycleEvents<Components::Parent>(world);
    if (events)
        changed = LifecycleChanged(world, reset) || changed;
    else if (world.GetStructuralChangeVersion() != m_StructuralVersion)
    {
        // A world that records no lifecycle events: any structural change may move a placement.
        m_StructuralVersion = world.GetStructuralChangeVersion();
        changed = true;
    }
    // Every gate moves on each update, so each written chunk is read once per write. The version is sampled
    // before the reads, as the gate's contract asks.
    const uint64 version = world.GetGlobalSystemVersion();
    const bool rootsWritten = RootsWritten(world, version);
    const bool partsWritten = PartsWritten(world, version);
    const bool parentsWritten = ParentsWritten(world, version);
    changed = MeshesChanged() || changed;
    // A model's switch is a kv value; it changes only when the registry's meta-value change count moves.
    const uint64 metaValueChanges = m_Assets.GetRegistry().GetMetaValueChangeCount();
    if (metaValueChanges != m_MetaValueChanges)
    {
        m_MetaValueChanges = metaValueChanges;
        changed = SwitchesChanged() || changed;
    }
    return changed || rootsWritten || partsWritten || parentsWritten;
}

bool FarPlacementResults::LifecycleChanged(ECS::World& world, bool& reset)
{
    // The guard is consumed on every update, so a window that the results missed is healed by a full rebuild.
    reset = m_SwapGuard.ConsumeAndCheckMissed(world.GetWorldId(), world.GetLifecycleSwapGeneration()) || reset;
    if (reset)
        return true;
    // A mark that arrived or turned on again counts when its model's switch is on; one that left or turned off
    // counts when it is a tracked root. A placement of a model whose switch is off forms nothing again.
    if (AnyMarkFollowed(world, world.GetAdded<Components::FarRepresentation>()) ||
        AnyMarkFollowed(world, world.GetRemoved<ECS::ComponentDisabled<Components::FarRepresentation>>()) ||
        AnyTrackedRoot(world.GetRemoved<Components::FarRepresentation>()) ||
        AnyTrackedRoot(world.GetDisabled<Components::FarRepresentation>()))
        return true;
    // A part or a node that left, or turned off: the entity is gone or off, so only the tracked sets know it.
    if (AnyTrackedNode(world.GetRemoved<Components::MeshRenderer>()) ||
        AnyTrackedNode(world.GetDisabled<Components::MeshRenderer>()) ||
        AnyTrackedNode(world.GetRemoved<Components::Parent>()))
        return true;
    // An entity that arrived, moved or turned on again: it counts when it is at or below a root.
    return AnyReachesPlacement(world, world.GetAdded<Components::MeshRenderer>()) ||
           AnyReachesPlacement(world, world.GetRemoved<ECS::ComponentDisabled<Components::MeshRenderer>>()) ||
           AnyReachesPlacement(world, world.GetAdded<Components::Parent>()) ||
           AnyReachesPlacement(world, world.GetRemoved<ECS::Disabled>()) ||
           AnyReachesPlacement(world, world.GetRemoved<ECS::DisabledInHierarchy>());
}

bool FarPlacementResults::AnyMarkFollowed(const ECS::World& world, std::span<const ECS::EntityHandle> entities)
{
    for (ECS::EntityHandle entity : entities)
    {
        const Components::FarRepresentation* far = world.GetComponent<Components::FarRepresentation>(entity);
        if (far && !far->Model.IsNull() && ImpostorOn(far->Model.ToGuid()))
            return true;
    }
    return false;
}

bool FarPlacementResults::AnyTrackedRoot(std::span<const ECS::EntityHandle> entities) const
{
    return std::any_of(entities.begin(), entities.end(), [this](ECS::EntityHandle entity) { return FindRootModel(entity); });
}

bool FarPlacementResults::AnyTrackedNode(std::span<const ECS::EntityHandle> entities) const
{
    return std::any_of(entities.begin(), entities.end(),
                       [this](ECS::EntityHandle entity) { return FindRootModel(entity) || FindNode(entity); });
}

bool FarPlacementResults::AnyReachesPlacement(ECS::World& world, std::span<const ECS::EntityHandle> entities)
{
    for (ECS::EntityHandle entity : entities)
    {
        const Components::MeshRenderer* renderer = world.GetComponent<Components::MeshRenderer>(entity);
        const bool counts = renderer && renderer->shadowCasting != Components::ShadowCasting::ShadowsOnly &&
                            !renderer->modelAssetGuid.IsNull();
        if ((counts && ImpostorOn(renderer->modelAssetGuid.ToGuid())) || (!m_Roots.empty() && ReachesRoot(world, entity)))
            return true;
    }
    return false;
}

bool FarPlacementResults::RootsWritten(ECS::World& world, uint64 version)
{
    bool reaches = false;
    auto query = world.Query<ECS::Read<Components::FarRepresentation>>();
    query.Changed<Components::FarRepresentation>(m_FarGate);
    query.Each(
        [this, &reaches](ECS::EntityHandle root, const Components::FarRepresentation& far)
        {
            const GUID* model = FindRootModel(root);
            reaches = reaches || (model ? *model != far.Model.ToGuid() : !far.Model.IsNull() && ImpostorOn(far.Model.ToGuid()));
        });
    m_FarGate.LastRunVersion = version;
    return reaches;
}

bool FarPlacementResults::PartsWritten(ECS::World& world, uint64 version)
{
    bool reaches = false;
    auto query = world.Query<ECS::Read<Components::MeshRenderer>>();
    query.Changed<Components::MeshRenderer>(m_RendererGate);
    query.Each(
        [this, &reaches](ECS::EntityHandle part, const Components::MeshRenderer& renderer)
        {
            if (reaches)
                return;
            const PartFacts facts{renderer.modelAssetGuid.ToGuid(), renderer.materialAssetGuid.ToGuid(),
                                  renderer.meshGpuHandleId, renderer.shadowCasting};
            const TrackedNode* node = FindNode(part);
            if (node && node->IsPart)
                reaches = node->Facts != facts;
            else
                reaches = facts.Shadow != Components::ShadowCasting::ShadowsOnly && !facts.Model.IsNull() &&
                          ImpostorOn(facts.Model);
        });
    m_RendererGate.LastRunVersion = version;
    return reaches;
}

bool FarPlacementResults::ParentsWritten(ECS::World& world, uint64 version)
{
    bool reaches = false;
    auto query = world.Query<ECS::Read<Components::Parent>>();
    query.Changed<Components::Parent>(m_ParentGate);
    query.Each(
        [this, &world, &reaches](ECS::EntityHandle entity, const Components::Parent& parent)
        {
            if (reaches || m_Roots.empty())
                return;
            const TrackedNode* node = FindNode(entity);
            reaches = node ? node->Parent != parent.Entity : ReachesRoot(world, entity);
        });
    m_ParentGate.LastRunVersion = version;
    return reaches;
}

bool FarPlacementResults::ReachesRoot(const ECS::World& world, ECS::EntityHandle entity) const
{
    for (std::size_t depth = 0; depth < Components::kMaxHierarchyDepth && entity.IsValid(); ++depth)
    {
        if (FindRootModel(entity) || FindNode(entity))
            return true;
        const Components::Parent* parent = world.GetComponent<Components::Parent>(entity);
        entity = parent ? parent->Entity : ECS::EntityHandle{};
    }
    return false;
}

const FarPlacementResults::TrackedNode* FarPlacementResults::FindNode(ECS::EntityHandle entity) const
{
    const auto found = std::lower_bound(m_Nodes.begin(), m_Nodes.end(), entity,
                                        [](const TrackedNode& node, ECS::EntityHandle key) { return node.Entity < key; });
    return found != m_Nodes.end() && found->Entity == entity ? &*found : nullptr;
}

const GUID* FarPlacementResults::FindRootModel(ECS::EntityHandle entity) const
{
    const auto found = std::lower_bound(m_Roots.begin(), m_Roots.end(), entity,
                                        [](const auto& root, ECS::EntityHandle key) { return root.first < key; });
    return found != m_Roots.end() && found->first == entity ? &found->second : nullptr;
}

bool FarPlacementResults::ImpostorOn(const GUID& model)
{
    if (const bool* on = m_Impostor.Find(model))
        return *on;
    return m_Impostor.InsertOrAssign(model, IsImpostorOn(m_Assets.GetRegistry(), model));
}

bool FarPlacementResults::MeshesChanged()
{
    const Rendering::MeshGPUChangeReader::Result read = m_MeshChanges.Read(m_Meshes);
    if (read == Rendering::MeshGPUChangeReader::Result::Lost)
    {
        m_NodesByModel.Clear();
        return true;
    }
    // Every part belongs to a placement of its own model or is counted under that model, so m_Models names each model
    // that a result was formed from.
    bool changed = false;
    for (const Rendering::MeshGPUChange& change : m_MeshChanges.Changes())
    {
        m_NodesByModel.Erase(change.AssetGuid);
        changed = changed || m_Models.Find(change.AssetGuid) != nullptr;
    }
    return changed;
}

bool FarPlacementResults::SwitchesChanged()
{
    bool changed = false;
    for (auto& [model, on] : m_Impostor)
    {
        const bool now = IsImpostorOn(m_Assets.GetRegistry(), model);
        changed = changed || now != on;
        on = now;
    }
    return changed;
}

void FarPlacementResults::Rebuild(ECS::World& world)
{
    m_Version = s_LastVersion.fetch_add(1, std::memory_order_relaxed) + 1;
    // Only the roots and parts of a model whose Impostor switch is on are gathered and tracked (4f).
    const FarPlacementGather gather = GatherFarPlacements(world, [this](const GUID& model) { return ImpostorOn(model); });
    const Vector<FarPlacementParts>& placements = gather.Placements;
    TrackPlacements(world, placements, gather.Unplaced);
    m_Placements.clear();
    m_Placements.reserve(placements.size());
    m_Models.Clear();
    for (const FarUnplacedPart& part : gather.Unplaced)
        ++m_Models.GetOrInsert(part.Model).PartsOutside;
    Vector<ModelCombinations> models;
    for (const FarPlacementParts& placement : placements)
    {
        FarPlacementResult result;
        result.Model = placement.Model;
        result.Placement = FormFarCombination(world, placement, m_Meshes, NodesOf(placement.Model), m_Scratch);
        if (result.Placement.State == FarPlacementState::Formed)
        {
            result.Identity = ComputeFarIdentityHash(placement.Model, result.Placement.Combination);
            result.Parts = placement.Parts;
            AddCombination(models, placement.Model, result.Identity);
        }
        result.ReasonParts = FarReasonParts(world, placement, m_Meshes, result.Placement);
        ++m_Models.GetOrInsert(placement.Model).Placements;
        m_Placements.emplace_back(placement.Root, std::move(result));
    }

    m_AnyModelOverTheBound = false;
    Vector<uint64> admitted;
    for (const ModelCombinations& model : models)
    {
        bool provisional = false;
        const Vector<uint64> modelAdmitted = Admit(model.Identities, provisional);
        admitted.insert(admitted.end(), modelAdmitted.begin(), modelAdmitted.end());
        m_Models.GetOrInsert(model.Model).RankProvisional = provisional;
        m_AnyModelOverTheBound = m_AnyModelOverTheBound || model.Identities.size() > kMaxFarFormsPerModel;
    }
    for (auto& [root, result] : m_Placements)
    {
        if (result.Placement.State == FarPlacementState::PartsPending)
            continue;
        FarModelPlacements& model = m_Models.GetOrInsert(result.Model);
        if (result.Placement.State != FarPlacementState::Formed)
        {
            model.CannotBake.push_back(root);
            continue;
        }
        result.RankProvisional = model.RankProvisional;
        result.Admitted = std::find(admitted.begin(), admitted.end(), result.Identity) != admitted.end();
        if (result.Admitted)
            CountPlacement(model, result.Identity, root);
        else
            model.Refused.push_back(root);
    }
    std::sort(m_Placements.begin(), m_Placements.end(),
              [](const auto& first, const auto& second) { return first.first < second.first; });
}

FarPlacementResults::TrackedNode FarPlacementResults::PartNode(const ECS::World& world, ECS::EntityHandle part)
{
    const Components::MeshRenderer* renderer = world.GetComponent<Components::MeshRenderer>(part);
    const Components::Parent* parent = world.GetComponent<Components::Parent>(part);
    TrackedNode node{part, parent ? parent->Entity : ECS::EntityHandle{}, true, {}};
    if (renderer)
        node.Facts = {renderer->modelAssetGuid.ToGuid(), renderer->materialAssetGuid.ToGuid(),
                      renderer->meshGpuHandleId, renderer->shadowCasting};
    return node;
}

void FarPlacementResults::TrackPlacements(const ECS::World& world, std::span<const FarPlacementParts> placements,
                                          std::span<const FarUnplacedPart> outside)
{
    m_Roots.clear();
    m_Nodes.clear();
    // A part outside a placement is tracked alone: a move or a write of it can bring it into one.
    for (const FarUnplacedPart& part : outside)
        m_Nodes.push_back(PartNode(world, part.Part));
    for (const FarPlacementParts& placement : placements)
    {
        m_Roots.emplace_back(placement.Root, placement.Model);
        for (ECS::EntityHandle part : placement.Parts)
        {
            const TrackedNode node = PartNode(world, part);
            m_Nodes.push_back(node);
            // The nodes between the part and its root: a move of one of them moves the part.
            ECS::EntityHandle above = node.Parent;
            for (std::size_t depth = 0; depth < Components::kMaxHierarchyDepth && above.IsValid() && above != placement.Root;
                 ++depth)
            {
                const Components::Parent* next = world.GetComponent<Components::Parent>(above);
                m_Nodes.push_back({above, next ? next->Entity : ECS::EntityHandle{}, false, {}});
                above = next ? next->Entity : ECS::EntityHandle{};
            }
        }
    }
    std::sort(m_Roots.begin(), m_Roots.end(), [](const auto& first, const auto& second) { return first.first < second.first; });
    // A part that is also a node above another part is kept once, as the part.
    std::sort(m_Nodes.begin(), m_Nodes.end(), [](const TrackedNode& first, const TrackedNode& second)
              { return first.Entity < second.Entity || (first.Entity == second.Entity && first.IsPart > second.IsPart); });
    m_Nodes.erase(std::unique(m_Nodes.begin(), m_Nodes.end(),
                              [](const TrackedNode& first, const TrackedNode& second) { return first.Entity == second.Entity; }),
                  m_Nodes.end());
}

const Vector<uint32>& FarPlacementResults::NodesOf(const GUID& model)
{
    static const Vector<uint32> kNotLoaded;
    if (const Vector<uint32>* nodes = m_NodesByModel.Find(model))
        return *nodes;
    const SharedPtr<Asset> asset = m_Assets.GetAsset(model);
    const auto* modelAsset = dynamic_cast<const ModelAsset*>(asset.get());
    if (!modelAsset)
        return kNotLoaded;
    return m_NodesByModel.InsertOrAssign(model, CountFarModelNodes(*modelAsset));
}

Vector<uint64> FarPlacementResults::Admit(std::span<const uint64> identities, bool& provisional) const
{
    provisional = false;
    if (identities.size() <= kMaxFarFormsPerModel)
        return Vector<uint64>(identities.begin(), identities.end());
    // Until the build ranks are given, every combination ranks with no build placement: by identity.
    provisional = !m_HasBuildRanks;
    Vector<FarCombinationRank> ranks;
    ranks.reserve(identities.size());
    for (uint64 identity : identities)
    {
        const auto found = std::lower_bound(m_BuildRanks.begin(), m_BuildRanks.end(), FarCombinationRank{identity, 0u},
                                            RankBefore);
        const bool counted = found != m_BuildRanks.end() && found->Identity == identity;
        ranks.push_back({identity, counted ? found->BuildPlacements : 0u});
    }
    return AdmitFarCombinations(ranks);
}

} // namespace GameEngine::Engine::Renderer
