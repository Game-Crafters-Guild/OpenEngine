#pragma once

// The far rows of one world (designs/rendering/far-representation.md, 4a and 4f): a far row per placement whose far
// form is resident, and overrides that put its parts on grouped mesh rows with the far terms. Every row of the
// placement holds the far sphere and the root's bias for the far decision; a part keeps its own sphere and bias.

#include "ECS/ChangeFilter.h"
#include "ECS/ECS.h"
#include "ECSModules/Rendering/Systems/KeyedWorldSubmissions.h"
#include "Engine/Rendering/FarRepresentation/FarFormRenderFeature.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/Systems/InstanceRowOverrides.h"
#include "Mathematics/Vector3Int.h"
#include "Rendering/RenderLayerMask.h"
#include "Types/FlatMap.h"
#include "Types/FlatSet.h"
#include "Types/Types.h"

#include <span>
#include <utility>
#include <vector>

namespace GameEngine::Rendering
{
struct ViewDesc;
}

namespace GameEngine::Engine::Renderer
{

class RenderServices;
struct FarPlacementResult;

/// Runs on the thread that runs the schedule, with no other system running, before extraction.
class FarDrawGroups
{
  public:
    explicit FarDrawGroups(RenderServices& services);
    ~FarDrawGroups();
    FarDrawGroups(const FarDrawGroups&) = delete;
    FarDrawGroups& operator=(const FarDrawGroups&) = delete;

    /// Forms the far rows and the row overrides again when `resultsVersion` (FarPlacementResults::GetVersion), the
    /// resident far forms, a part's renderer or a root's level bias change; moves the far rows of moved roots; and
    /// submits the far rows to the views of the world. `results` is FarPlacementResults::All of `world`.
    void Update(ECS::World& world, std::span<const std::pair<ECS::EntityHandle, FarPlacementResult>> results,
                uint64 resultsVersion, const FarFormRenderFeature& farForms);

    /// The parts that draw through grouped rows.
    const InstanceRowOverrides& Overrides() const { return m_Overrides; }

    /// Frees every far row and grouped row: the world draws no more.
    void Clear();

  private:
    using Draw = FarFormRenderFeature::Draw;

    // One placement that draws its far form.
    struct FarRow
    {
        ECS::EntityHandle Root;
        uint64 Identity = 0;
        uint32 Slot = 0;
        uint32 TransformVersion = 0;
        // The GPUInstance flags that its submissions carry.
        uint32 Flags = 0;
    };
    // What one far row draws, from its root, its parts and its far form.
    struct FarRowInputs
    {
        Rendering::RenderLayerMask Layers = Rendering::RenderLayerMask::None();
        bool CastsShadows = false;
        bool ReceivesShadows = false;
        float LodBias = 0.0f;
    };
    // One grouped row that this world holds: a part mesh with the far terms of one far form.
    struct GroupedRowKey
    {
        uint64 Source = 0;
        uint32 FarTerms = 0;

        bool operator==(const GroupedRowKey&) const = default;
        auto operator<=>(const GroupedRowKey&) const = default;
    };
    // Why a placement draws its own rows.
    enum class Refusal : uint8
    {
        None,
        Ineligible,
        PartOutside,
    };
    // A placement that a part outside its far form's sphere refuses, and the first such part.
    struct RefusedPlacement
    {
        ECS::EntityHandle Root;
        ECS::EntityHandle Part;
    };

    // A stored part of a far form (FarFormLayout::Parts) and the registry handle of its submesh at this forming.
    struct ResolvedPart
    {
        Rendering::MeshGPUHandle Handle;
        const FarFormPartReach* Reach = nullptr;
    };

    // The order of m_Rows, which is the order of the results: by root.
    static bool RootBefore(const FarRow& row, ECS::EntityHandle root);
    // Forms the far rows and the overrides of every placement whose far form is resident.
    void Rebuild(const ECS::World& world, std::span<const std::pair<ECS::EntityHandle, FarPlacementResult>> results,
                 const FarFormRenderFeature& farForms);
    // The overrides of `result`'s parts and the inputs of its far row; Refusal::None when the placement draws far.
    // Ineligible: a part is animated, hidden by the Scene View eye, or not resolved; the placement draws its own rows.
    // PartOutside: `outsidePart` lies outside the far form's sphere.
    Refusal BindPlacement(const ECS::World& world, ECS::EntityHandle root, const FarPlacementResult& result,
                          const Draw& draw, std::span<const ResolvedPart> parts, Vector<InstanceRowOverride>& overrides,
                          FarRowInputs& inputs, ECS::EntityHandle& outsidePart);
    // The stored parts of the far form `identity` of `model` with the handles of their submeshes, resolved into
    // `resolved` once per forming: a mesh registered again has a new handle at the next forming.
    static std::span<const ResolvedPart> ResolveStoredParts(FlatMap<uint64, Vector<ResolvedPart>>& resolved,
                                                            const Rendering::MeshGPURegistry& meshes, uint64 identity,
                                                            const GUID& model, const Draw& draw);
    // Writes the GPUScene row of `row` from its root's transform; with `hasSlot` its slot holds the row of last frame.
    bool WriteFarRow(const ECS::World& world, FarRow& row, const Draw& draw, const FarRowInputs& inputs, bool hasSlot);
    // Moves the far rows whose roots moved.
    void FollowRoots(const ECS::World& world, const FarFormRenderFeature& farForms);
    // The grouped row of `source` for a far form with `farTerms`: the source's row with the far terms. Each pair of a
    // row and a part's `material` is noted to the scene warm once, so its fade variant builds before it fades.
    Rendering::MeshGPUHandle GroupedRow(Rendering::MeshGPUHandle source, uint32 farTerms, const GUID& material);
    // Notes the pair of `grouped` and `material` to the scene warm, once while the row is held.
    void NoteWarm(Rendering::MeshGPUHandle grouped, const GUID& material);
    // Releases the grouped rows that the last Rebuild did not use.
    void ReleaseUnusedGroupedRows();
    // Logs one Info line per far form that has placements newly refused by a part outside its sphere: it names the
    // first such placement and its part, and counts the others. `refusals` lists each far form's refused placements
    // in root order.
    void LogRefusals(const ECS::World& world, const FlatMap<uint64, Vector<RefusedPlacement>>& refusals);
    // The views that draw this world, and true when they differ from the last frame's.
    bool CollectViews(uint64 worldId);
    void SubmitFarRows(const FarFormRenderFeature& farForms);

    RenderServices& m_Services;
    uint64 m_WorldId = 0;
    uint64 m_ResultsVersion = 0;
    uint64 m_DrawVersion = 0;
    bool m_Formed = false;
    ECS::ChangeGate m_RendererGate;
    ECS::ChangeGate m_BiasGate;
    ECS::ChangeGate m_RootGate;
    Vector<FarRow> m_Rows;
    FlatMap<ECS::EntityHandle, FarRowInputs> m_Inputs;
    FlatMap<GroupedRowKey, Rendering::MeshGPUHandle> m_GroupedRows;
    FlatSet<GroupedRowKey> m_UsedGroupedRows;
    // Per held grouped row, the materials that the scene warm was told of: it builds the row's fade variant for each.
    FlatMap<uint64, Vector<GUID>> m_WarmedMaterials;
    // The roots that a part outside their far form's sphere refused at the last forming, sorted.
    Vector<ECS::EntityHandle> m_RefusedRoots;
    InstanceRowOverrides m_Overrides;
    std::vector<const Rendering::ViewDesc*> m_Views;
    uint64 m_ViewsKey = 0;
    KeyedWorldSubmissions m_Submissions;
    bool m_SubmissionsStale = true;
};

} // namespace GameEngine::Engine::Renderer
