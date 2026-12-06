#pragma once

// The placement result of a world (designs/rendering/far-representation.md, 3i and 4f): per marked root, the far form
// that its parts form and whether the bound admits it. FarPlacementSystem updates it; between updates the editor's
// tracker or, in a packaged game, PackagedFarForms gives the build ranks. Nothing else writes it.

#include "AssetCore/GUID.h"
#include "Components/Rendering/MeshRenderer.h"
#include "ECS/ChangeFilter.h"
#include "ECS/ECS.h"
#include "ECS/SwapGenerationGuard.h"
#include "Engine/Rendering/FarRepresentation/FarRepresentationPlacement.h"
#include "Types/FlatMap.h"
#include "Types/ScopedSubscription.h"

#include <atomic>
#include <cstddef>
#include <memory>
#include <span>
#include <utility>

namespace GameEngine
{
class AssetManager;
namespace Rendering
{
class MeshGPURegistry;
}
} // namespace GameEngine

namespace GameEngine::Engine::Renderer
{

/// One placement as the last update formed it.
struct FarPlacementResult
{
    GUID Model;
    FarCombinationResult Placement;
    /// The counted parts that the placement's state names (FarReasonParts); empty for every other state.
    Vector<ECS::EntityHandle> ReasonParts;
    /// The counted parts of a Formed placement (FarPlacementParts::Parts): the parts that its far form draws.
    Vector<ECS::EntityHandle> Parts;
    /// ComputeFarIdentityHash of the model and the combination; 0 unless the placement is Formed.
    uint64 Identity = 0;
    /// Formed, and within kMaxFarFormsPerModel by rank.
    bool Admitted = false;
    /// The bound ranked the model's combinations by identity, because no build ranks are given.
    bool RankProvisional = false;
};

/// The placements that form one admitted far form: how many, and the first that the update counted.
struct FarFormPlacements
{
    uint64 Identity = 0;
    uint32 Count = 0;
    ECS::EntityHandle First;
};

/// What the last update found for one model whose Impostor switch is on: the placements of each admitted far form,
/// the placements that the bound refuses, the placements that form no combination, and the parts that draw the
/// model outside a placement.
struct FarModelPlacements
{
    Vector<FarFormPlacements> PlacementsPerFarForm;
    Vector<ECS::EntityHandle> Refused;
    Vector<ECS::EntityHandle> CannotBake;
    /// Every placement that names the model, also one whose parts are pending.
    uint32 Placements = 0;
    uint32 PartsOutside = 0;
    bool RankProvisional = false;
};

class FarPlacementResults;

/// The world singleton through which the world's FarPlacementSystem shares its results. Null before the system's
/// first update, after the system goes, and from a World::Clear to the system's next update.
struct FarPlacementResultsState
{
    FarPlacementResults* Results = nullptr;
};

/// The placement results of one world. Update forms every placement again only when a change reaches a root or a
/// part of a model whose switch is on, a model's switch changes, the mesh registry reloads, or the build ranks
/// change; a placement of a model whose switch is off forms nothing again. While the editor's scene build runs,
/// Update holds such changes and forms once after the build; a reset of the world forms at once.
class FarPlacementResults
{
  public:
    FarPlacementResults(Rendering::MeshGPURegistry& meshes, AssetManager& assets);
    ~FarPlacementResults();
    FarPlacementResults(const FarPlacementResults&) = delete;
    FarPlacementResults& operator=(const FarPlacementResults&) = delete;

    /// On the thread that runs the schedule, with no other system running, before extraction reads the results.
    void Update(ECS::World& world);

    /// The number of placements of each identity in the build's content (3h); an identity that `ranks` does not
    /// hold counts 0. The next Update admits again. The host calls this and ClearBuildRanks between updates, on the
    /// thread that runs the schedule.
    void SetBuildRanks(Vector<FarCombinationRank> ranks);

    /// Drops the build ranks: the bound ranks by identity again, and says so (RankProvisional).
    void ClearBuildRanks();

    /// True when a model has more combinations than kMaxFarFormsPerModel, so its ranking reads the build ranks.
    bool AnyModelOverTheBound() const { return m_AnyModelOverTheBound; }

    /// The placement at `root`; null when `root` is no placement, or its model's Impostor switch is off.
    const FarPlacementResult* Find(ECS::EntityHandle root) const;

    /// Every placement, sorted by root.
    std::span<const std::pair<ECS::EntityHandle, FarPlacementResult>> All() const { return m_Placements; }

    /// The placements of `model`; null when its switch is off, or no placement and no part names it.
    const FarModelPlacements* PlacementsOf(const GUID& model) const;

    /// Moves each time an update forms the placements again. No two results objects of the process give out the same
    /// version, so a reader that keeps the last version sees a new results object as a change.
    uint64 GetVersion() const { return m_Version; }

  private:
    // What the last rebuild read of one part: a change to any of it can change the placement's combination.
    struct PartFacts
    {
        GUID Model;
        GUID Material;
        uint64 Mesh = 0;
        Components::ShadowCasting Shadow = Components::ShadowCasting::On;
        bool operator==(const PartFacts&) const = default;
    };
    // An entity the last rebuild found at or below a root: a part, or a node on a part's way up to its root.
    struct TrackedNode
    {
        ECS::EntityHandle Entity;
        ECS::EntityHandle Parent;
        bool IsPart = false;
        PartFacts Facts;
    };

    // `reset` is set when the world switched, its lifecycle reset generation moved, or a lifecycle window went unseen.
    bool HasChanged(ECS::World& world, bool& reset);
    bool LifecycleChanged(ECS::World& world, bool& reset);
    // Whether a change to these entities can reach a placement or the parts outside one: an entity at or below
    // a root, or a part of a model whose switch is on.
    bool AnyReachesPlacement(ECS::World& world, std::span<const ECS::EntityHandle> entities);
    // Whether one of these entities carries a mark whose model's switch is on.
    bool AnyMarkFollowed(const ECS::World& world, std::span<const ECS::EntityHandle> entities);
    bool AnyTrackedRoot(std::span<const ECS::EntityHandle> entities) const;
    bool AnyTrackedNode(std::span<const ECS::EntityHandle> entities) const;
    bool RootsWritten(ECS::World& world, uint64 version);
    bool PartsWritten(ECS::World& world, uint64 version);
    bool ParentsWritten(ECS::World& world, uint64 version);
    // True when `entity` is a root or a tracked node, or a parent above it within the hierarchy's depth is.
    bool ReachesRoot(const ECS::World& world, ECS::EntityHandle entity) const;
    const TrackedNode* FindNode(ECS::EntityHandle entity) const;
    const GUID* FindRootModel(ECS::EntityHandle entity) const;
    // The tracked node of a part: its parent and the facts that its placement's combination reads.
    static TrackedNode PartNode(const ECS::World& world, ECS::EntityHandle part);
    // The model's Impostor switch, read once and then kept until the registry's meta-value change count moves.
    bool ImpostorOn(const GUID& model);
    // Reads every kept switch again; true when one changed.
    bool SwitchesChanged();
    void Rebuild(ECS::World& world);
    void TrackPlacements(const ECS::World& world, std::span<const FarPlacementParts> placements,
                         std::span<const FarUnplacedPart> outside);
    // Per submesh of `model`, its nodes; empty while the model is not loaded.
    const Vector<uint32>& NodesOf(const GUID& model);
    // The admitted identities of one model's combinations, in rank order (3h).
    Vector<uint64> Admit(std::span<const uint64> identities, bool& provisional) const;

    Rendering::MeshGPURegistry& m_Meshes;
    AssetManager& m_Assets;
    // The id of the world the last update read (World::GetWorldId); 0 names no world.
    uint64 m_WorldId = 0;
    std::size_t m_StructuralVersion = 0;
    uint64 m_ResetGeneration = 0;
    ECS::SwapGenerationGuard m_SwapGuard;
    // Each written chunk of the three columns is read once per write and compared with the tracked sets.
    ECS::ChangeGate m_FarGate;
    ECS::ChangeGate m_RendererGate;
    ECS::ChangeGate m_ParentGate;
    // The last rebuild's roots of switched-on models with their models, and its tracked nodes: the parts, the
    // nodes between a part and its root, and the parts outside a placement; each sorted by handle.
    Vector<std::pair<ECS::EntityHandle, GUID>> m_Roots;
    Vector<TrackedNode> m_Nodes;
    // The Impostor switch of each model a mark or a counting part named, and the registry's meta-value change
    // count it was read at. A part's model counts too: the model's list counts parts outside a placed model (4f).
    FlatMap<GUID, bool> m_Impostor;
    uint64 m_MetaValueChanges = 0;
    // Set by the mesh registry's reload event, on any thread, with the registry's lock held.
    std::shared_ptr<std::atomic<bool>> m_MeshesChanged;
    ScopedSubscription m_MeshSubscription;
    // Sorted by identity; read only while m_HasBuildRanks.
    Vector<FarCombinationRank> m_BuildRanks;
    bool m_HasBuildRanks = false;
    bool m_BuildRanksChanged = false;
    bool m_AnyModelOverTheBound = false;
    // A change that a scene build held: the first update after the build forms the placements.
    bool m_FormHeld = false;
    // Sorted by root.
    Vector<std::pair<ECS::EntityHandle, FarPlacementResult>> m_Placements;
    FlatMap<GUID, FarModelPlacements> m_Models;
    FlatMap<GUID, Vector<uint32>> m_NodesByModel;
    FarCombinationScratch m_Scratch;
    uint64 m_Version = 0;
};

} // namespace GameEngine::Engine::Renderer
