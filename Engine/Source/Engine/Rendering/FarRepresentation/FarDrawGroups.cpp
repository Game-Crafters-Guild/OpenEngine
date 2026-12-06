#include "FarDrawGroups.h"

#include "Components/Name.h"
#include "Components/Rendering/FarRepresentation.h"
#include "Components/Rendering/LODGroup.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/SceneViewHidden.h"
#include "Components/Transform.h"
#include "Engine/Rendering/FarRepresentation/FarPlacementResults.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/ModelMaterialState/ModelMaterialStateSetup.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneDrawWarm.h"
#include "Engine/Rendering/ViewLodPolicy.h"
#include "Engine/Rendering/Systems/WorldInstanceRow.h"
#include "Logger/Logger.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Common/MatrixUtils.h"
#include "Rendering/Core/GPUScene.h"

#include <algorithm>
#include <cstring>
#include <format>
#include <string>

namespace GameEngine::Engine::Renderer
{

namespace
{

using Rendering::GPUScene;

// The share of the far form's radius by which a part's stored extreme point may lie outside the sphere before the
// placement is refused: a part may move this far out and still draw as the far form.
constexpr float kContainSlack = 0.02f;

// True when a chunk that holds a far mark wrote its WorldTransform since the gate: a root may have moved.
bool RootsMoved(ECS::World& world, ECS::ChangeGate& gate, uint64 entrySampledVersion)
{
    const bool fired =
        world.Query<ECS::Read<Components::WorldTransform>, ECS::Read<Components::FarRepresentation>>()
            .template ColumnChangedSince<Components::WorldTransform>(gate);
    gate.LastRunVersion = entrySampledVersion;
    return fired;
}

// True when the Scene View eye hides `entity`.
bool IsEditorHidden(const ECS::World& world, ECS::EntityHandle entity)
{
    return world.HasComponent<Components::SceneViewHidden>(entity) ||
           world.HasComponent<Components::SceneViewHiddenInHierarchy>(entity);
}

bool SameMatrix(const Mathematics::Matrix4x4& first, const Mathematics::Matrix4x4& second)
{
    return std::memcmp(first.Data(), second.Data(), sizeof(float) * 16u) == 0;
}

// True when every stored extreme point of a part, moved by `partMatrix`, lies within `farRadius` of `farCenter`
// (both in the part's sector), with kContainSlack. A part where the model puts it passes: its points are vertices
// that the far form's sphere encloses.
bool PartInsideFarSphere(const FarFormPartReach& part, const Mathematics::Matrix4x4& partMatrix,
                         const Mathematics::Vector3& farCenter, float farRadius)
{
    const float limit = farRadius * (1.0f + kContainSlack);
    for (const Mathematics::Vector3& point : part.Points)
        if ((partMatrix.TransformPoint(point) - farCenter).Length() > limit)
            return false;
    return true;
}

// The entity as the Log names it: its name in quotes when it has one, its handle and, with `withPosition`, its
// world position in meters.
std::string EntityLabel(const ECS::World& world, ECS::EntityHandle entity, bool withPosition)
{
    const Components::Name* name = world.GetComponent<Components::Name>(entity);
    std::string label = name != nullptr && !name->View().empty() ? std::format("\"{}\" ", name->View()) : std::string();
    label += std::format("(entity {}", entity.ToString());
    const auto* transform = withPosition ? world.GetComponent<Components::WorldTransform>(entity) : nullptr;
    if (transform != nullptr)
        label += std::format(", at {:.1f}, {:.1f}, {:.1f}", transform->Position.X, transform->Position.Y,
                             transform->Position.Z);
    return label + ")";
}

} // namespace

FarDrawGroups::FarDrawGroups(RenderServices& services) : m_Services(services) {}

bool FarDrawGroups::RootBefore(const FarRow& row, ECS::EntityHandle root)
{
    return row.Root < root;
}

FarDrawGroups::~FarDrawGroups()
{
    Clear();
}

void FarDrawGroups::Update(ECS::World& world, std::span<const std::pair<ECS::EntityHandle, FarPlacementResult>> results,
                           uint64 resultsVersion, const FarFormRenderFeature& farForms)
{
    if (m_Services.GetGPUScene() == nullptr)
        return;
    if (m_WorldId != world.GetWorldId())
    {
        Clear();
        m_WorldId = world.GetWorldId();
        m_RendererGate = {};
        m_BiasGate = {};
        m_RootGate = {};
    }
    // Every gate moves on each update, sampled before the reads, so each written chunk is read once per write.
    const uint64 version = world.GetGlobalSystemVersion();
    const bool renderersWritten = ColumnChangedSince<Components::MeshRenderer>(world, m_RendererGate, version);
    const bool biasWritten = ColumnChangedSince<Components::LODGroup>(world, m_BiasGate, version);
    const bool rootsMoved = RootsMoved(world, m_RootGate, version);
    if (!m_Formed || resultsVersion != m_ResultsVersion || farForms.GetDrawVersion() != m_DrawVersion ||
        renderersWritten || biasWritten)
    {
        Rebuild(world, results, farForms);
        m_ResultsVersion = resultsVersion;
        m_DrawVersion = farForms.GetDrawVersion();
        m_Formed = true;
    }
    else if (rootsMoved)
    {
        FollowRoots(world, farForms);
    }
    if (CollectViews(m_WorldId))
        m_SubmissionsStale = true;
    SubmitFarRows(farForms);
}

void FarDrawGroups::Clear()
{
    if (GPUScene* scene = m_Services.GetGPUScene())
        for (const FarRow& row : m_Rows)
            scene->RemoveInstance(row.Slot);
    m_Rows.clear();
    m_Inputs.Clear();
    m_UsedGroupedRows.Clear();
    ReleaseUnusedGroupedRows();
    m_RefusedRoots.clear();
    m_Overrides.Assign({});
    m_Submissions.Clear();
    m_SubmissionsStale = true;
    m_Formed = false;
}

void FarDrawGroups::Rebuild(const ECS::World& world,
                            std::span<const std::pair<ECS::EntityHandle, FarPlacementResult>> results,
                            const FarFormRenderFeature& farForms)
{
    GPUScene& scene = *m_Services.GetGPUScene();
    Vector<InstanceRowOverride> overrides;
    Vector<FarRow> rows;
    FlatMap<ECS::EntityHandle, FarRowInputs> inputs;
    FlatMap<uint64, Vector<RefusedPlacement>> refusals;
    m_UsedGroupedRows.Clear();
    // Per far form, its stored parts resolved at this forming: they point into the far forms' draws of this forming.
    FlatMap<uint64, Vector<ResolvedPart>> resolvedParts;
    const Rendering::MeshGPURegistry& meshes = m_Services.GetMeshGPURegistry();
    for (const auto& [root, result] : results)
    {
        const Draw* draw = result.Admitted ? farForms.FindDraw(result.Identity) : nullptr;
        if (draw == nullptr)
            continue;
        const std::size_t bound = overrides.size();
        FarRowInputs rowInputs;
        ECS::EntityHandle outsidePart;
        const Refusal refusal = BindPlacement(world, root, result, *draw,
                                              ResolveStoredParts(resolvedParts, meshes, result.Identity,
                                                                 result.Model, *draw),
                                              overrides, rowInputs, outsidePart);
        if (refusal != Refusal::None)
        {
            overrides.resize(bound);
            if (refusal == Refusal::PartOutside)
                refusals.GetOrInsert(result.Identity).push_back({root, outsidePart});
            continue;
        }
        // m_Rows and the results are both sorted by root.
        const auto kept = std::lower_bound(m_Rows.begin(), m_Rows.end(), root, RootBefore);
        FarRow row{root, result.Identity, GPUScene::kInvalidInstanceIndex};
        if (kept != m_Rows.end() && kept->Root == root)
            row = *kept;
        const bool hasSlot = row.Slot != GPUScene::kInvalidInstanceIndex;
        const bool otherFarForm = hasSlot && row.Identity != result.Identity;
        row.Identity = result.Identity;
        if (!WriteFarRow(world, row, *draw, rowInputs, hasSlot))
        {
            overrides.resize(bound);
            continue;
        }
        // Another far form is another quad and another history.
        if (otherFarForm)
            scene.BumpInstanceContinuityStamp(row.Slot);
        rows.push_back(row);
        inputs.InsertOrAssign(root, rowInputs);
    }
    for (const FarRow& old : m_Rows)
    {
        const auto kept = std::lower_bound(rows.begin(), rows.end(), old.Root, RootBefore);
        if (kept == rows.end() || kept->Root != old.Root)
            scene.RemoveInstance(old.Slot);
    }
    m_Rows = std::move(rows);
    m_Inputs = std::move(inputs);
    m_Overrides.Assign(std::move(overrides));
    ReleaseUnusedGroupedRows();
    LogRefusals(world, refusals);
    m_SubmissionsStale = true;
    m_Services.NotifyRenderContentChanged(m_WorldId);
}

std::span<const FarDrawGroups::ResolvedPart>
FarDrawGroups::ResolveStoredParts(FlatMap<uint64, Vector<ResolvedPart>>& resolved,
                                  const Rendering::MeshGPURegistry& meshes, uint64 identity, const GUID& model,
                                  const Draw& draw)
{
    if (const Vector<ResolvedPart>* found = resolved.Find(identity))
        return *found;
    Vector<ResolvedPart>& parts = resolved.GetOrInsert(identity);
    for (const FarFormPartReach& part : draw.Parts)
        parts.push_back({meshes.FindHandle({model, part.Submesh}), &part});
    return parts;
}

FarDrawGroups::Refusal FarDrawGroups::BindPlacement(const ECS::World& world, ECS::EntityHandle root,
                                                    const FarPlacementResult& result, const Draw& draw,
                                                    std::span<const ResolvedPart> parts,
                                                    Vector<InstanceRowOverride>& overrides, FarRowInputs& inputs,
                                                    ECS::EntityHandle& outsidePart)
{
    const auto* rootTransform = EnabledComponent<Components::WorldTransform>(world, root);
    if (rootTransform == nullptr || rootTransform->Version == 0u || result.Parts.empty())
        return Refusal::Ineligible;
    Mathematics::Vector3Int rootSector;
    const Mathematics::Matrix4x4 rootMatrix = SectorLocalMatrix(*rootTransform, rootSector);
    const float farRadius = draw.SphereRadius * Rendering::MatrixUtils::LargestAxisScale(rootMatrix.Data());
    const auto* bias = EnabledComponent<Components::LODGroup>(world, root);
    inputs.LodBias = bias ? bias->Bias : 0.0f;
    Rendering::MeshGPURegistry& meshes = m_Services.GetMeshGPURegistry();
    for (const ECS::EntityHandle part : result.Parts)
    {
        const auto* transform = EnabledComponent<Components::WorldTransform>(world, part);
        const auto* renderer = EnabledComponent<Components::MeshRenderer>(world, part);
        // A row that extraction prepares again every frame from its own components cannot keep an override.
        if (transform == nullptr || transform->Version == 0u || renderer == nullptr ||
            IsRefreshedEachFrame(world, part) || IsEditorHidden(world, part))
            return Refusal::Ineligible;
        const Rendering::MeshGPUHandle source(renderer->meshGpuHandleId);
        const Rendering::MeshGPUEntry* entry = meshes.Find(source);
        if (entry == nullptr)
            return Refusal::Ineligible;
        Mathematics::Vector3Int sector;
        const Mathematics::Matrix4x4 partMatrix = SectorLocalMatrix(*transform, sector);
        const Mathematics::Matrix4x4 rootInSector =
            sector == rootSector ? rootMatrix : PremultiplyTranslationBySectorDelta(rootMatrix, rootSector, sector);
        const Mathematics::Vector3 farCenter = rootInSector.TransformPoint(draw.SphereCenter);
        const float partScale = Rendering::MatrixUtils::LargestAxisScale(partMatrix.Data());
        // A part whose submesh the far form stores no points for was not baked into it.
        const auto stored = std::find_if(parts.begin(), parts.end(),
                                         [source](const ResolvedPart& part) { return part.Handle == source; });
        if (stored == parts.end())
            return Refusal::Ineligible;
        if (!PartInsideFarSphere(*stored->Reach, partMatrix, farCenter, farRadius))
        {
            outsidePart = part;
            return Refusal::PartOutside;
        }
        // The part's row keeps its own sphere and bias for its level, its culls and its shadow. Only its far decision
        // reads the far sphere and the root's bias; a part on its root's frame takes the far row's sphere bytes, so
        // both rows decide from the same bytes.
        InstanceRowOverride rowOverride;
        rowOverride.Entity = part;
        rowOverride.FarLodBias = inputs.LodBias;
        if (SameMatrix(partMatrix, rootInSector))
        {
            rowOverride.FarCenter = draw.SphereCenter;
            rowOverride.FarRadius = draw.SphereRadius;
        }
        else
        {
            rowOverride.FarCenter = Mathematics::Inverse(partMatrix).TransformPoint(farCenter);
            rowOverride.FarRadius = farRadius / partScale;
        }
        rowOverride.Mesh = GroupedRow(source, draw.FarTerms, DrawnMaterialGuid(*renderer, entry));
        if (!rowOverride.Mesh.IsValid())
            return Refusal::Ineligible;
        inputs.Layers = inputs.Layers | renderer->RenderLayers;
        inputs.CastsShadows = inputs.CastsShadows || renderer->shadowCasting != Components::ShadowCasting::Off;
        inputs.ReceivesShadows = inputs.ReceivesShadows || renderer->receiveShadows;
        overrides.push_back(rowOverride);
    }
    return Refusal::None;
}

bool FarDrawGroups::WriteFarRow(const ECS::World& world, FarRow& row, const Draw& draw, const FarRowInputs& inputs,
                                bool hasSlot)
{
    GPUScene& scene = *m_Services.GetGPUScene();
    const auto* transform = EnabledComponent<Components::WorldTransform>(world, row.Root);
    const Rendering::MeshGPUEntry* quad = m_Services.GetMeshGPURegistry().Find(draw.QuadRow);
    const uint32 materialIndex = draw.DrawMaterial->GetGpuSceneMaterialIndex();
    if (transform == nullptr || quad == nullptr || quad->gpuMeshIndex == ~0u || materialIndex == ~0u)
        return false;
    Mathematics::Vector3Int sector;
    const Mathematics::Matrix4x4 matrix = SectorLocalMatrix(*transform, sector);
    // The far row casts where a part casts and a directional cascade can draw it; its card turns to the light, so it is
    // never a dynamic caster.
    const bool casts = inputs.CastsShadows && ViewLodPolicy::CascadesDrawFarForms();
    row.Flags = ComputeInstanceFlags(casts ? Components::ShadowCasting::On : Components::ShadowCasting::Off, true,
                                     inputs.ReceivesShadows,
                                     m_Services.Materials().GetMaterialDepthClass(materialIndex), false, false, false,
                                     false, m_WorldId) |
                Rendering::kInstanceFlagFarQuad;
    // No object motion: the movers pass draws the raw quad at the root, not the quad the surface turns to the eye, so
    // the far row's pixels reproject from the camera.
    Rendering::GPUInstance instance;
    BuildGpuInstancePayload(instance, matrix, matrix, true, draw.SphereCenter, draw.SphereRadius, quad->gpuMeshIndex,
                            materialIndex, row.Flags, inputs.LodBias, 0u, 0u, sector.x, sector.y, sector.z,
                            inputs.Layers);
    if (!hasSlot)
    {
        row.Slot = scene.AddInstance(instance);
        if (row.Slot == GPUScene::kInvalidInstanceIndex)
            return false;
    }
    else if (std::memcmp(&scene.GetInstances()[row.Slot], &instance, sizeof(instance)) != 0)
    {
        scene.UpdateInstance(row.Slot, instance);
    }
    scene.SetInstanceFarSphere(row.Slot, MakeFarSphere(matrix, draw.SphereCenter, draw.SphereRadius, inputs.LodBias));
    row.TransformVersion = transform->Version;
    return true;
}

void FarDrawGroups::FollowRoots(const ECS::World& world, const FarFormRenderFeature& farForms)
{
    for (FarRow& row : m_Rows)
    {
        const auto* transform = EnabledComponent<Components::WorldTransform>(world, row.Root);
        if (transform == nullptr || transform->Version == row.TransformVersion)
            continue;
        const Draw* draw = farForms.FindDraw(row.Identity);
        const FarRowInputs* inputs = m_Inputs.Find(row.Root);
        if (draw != nullptr && inputs != nullptr)
            WriteFarRow(world, row, *draw, *inputs, true);
    }
}

Rendering::MeshGPUHandle FarDrawGroups::GroupedRow(Rendering::MeshGPUHandle source, uint32 farTerms,
                                                   const GUID& material)
{
    const GroupedRowKey key{static_cast<uint64>(source), farTerms};
    m_UsedGroupedRows.Insert(key);
    if (const Rendering::MeshGPUHandle* held = m_GroupedRows.Find(key))
    {
        NoteWarm(*held, material);
        return *held;
    }
    Rendering::MeshGPURegistry& meshes = m_Services.GetMeshGPURegistry();
    if (meshes.Find(source) == nullptr)
        return {};
    // No sphere of its own: the row keeps its source's sphere and level scale.
    Rendering::MeshGPURowOverride row;
    row.FarTerms = farTerms;
    const Rendering::MeshGPUHandle grouped = meshes.AcquireDerivedRow(source, row);
    if (!grouped.IsValid())
        return grouped;
    m_GroupedRows.InsertOrAssign(key, grouped);
    NoteWarm(grouped, material);
    return grouped;
}

void FarDrawGroups::NoteWarm(Rendering::MeshGPUHandle grouped, const GUID& material)
{
    // A grouped row fades to and from its far form even with one level: the scene warm builds its fade variant.
    Vector<GUID>& materials = m_WarmedMaterials.GetOrInsert(static_cast<uint64>(grouped));
    if (std::find(materials.begin(), materials.end(), material) != materials.end())
        return;
    materials.push_back(material);
    m_Services.Materials().SceneWarm().Note(grouped, material);
}

void FarDrawGroups::ReleaseUnusedGroupedRows()
{
    Vector<GroupedRowKey> unused;
    m_GroupedRows.ForEach([this, &unused](const GroupedRowKey& key, Rendering::MeshGPUHandle)
                          {
                              if (!m_UsedGroupedRows.Contains(key))
                                  unused.push_back(key);
                          });
    Rendering::MeshGPURegistry& meshes = m_Services.GetMeshGPURegistry();
    for (const GroupedRowKey& key : unused)
    {
        const Rendering::MeshGPUHandle row = *m_GroupedRows.Find(key);
        m_WarmedMaterials.Erase(static_cast<uint64>(row));
        meshes.ReleaseDerivedRow(row);
        m_GroupedRows.Erase(key);
    }
}

void FarDrawGroups::LogRefusals(const ECS::World& world, const FlatMap<uint64, Vector<RefusedPlacement>>& refusals)
{
    Vector<ECS::EntityHandle> refusedRoots;
    for (const auto& [identity, placements] : refusals)
    {
        const RefusedPlacement* first = nullptr;
        uint32 newlyRefused = 0;
        for (const RefusedPlacement& placement : placements)
        {
            refusedRoots.push_back(placement.Root);
            if (std::binary_search(m_RefusedRoots.begin(), m_RefusedRoots.end(), placement.Root))
                continue;
            first = first != nullptr ? first : &placement;
            ++newlyRefused;
        }
        if (first == nullptr)
            continue;
        if (newlyRefused == 1u)
            Logger::Log::Info("Impostors: {} draws its LODs at every distance, because its part {} was moved outside "
                              "the impostor of its model. Move the part back to draw the impostor again.",
                              EntityLabel(world, first->Root, true), EntityLabel(world, first->Part, false));
        else
            Logger::Log::Info("Impostors: {} and {} more {} of its model draw their LODs at every distance, "
                              "because a part was moved outside the impostor of the model. Move the parts back to draw "
                              "the impostor again.",
                              EntityLabel(world, first->Root, true), newlyRefused - 1u,
                              newlyRefused == 2u ? "placement" : "placements");
    }
    std::sort(refusedRoots.begin(), refusedRoots.end());
    m_RefusedRoots = std::move(refusedRoots);
}

bool FarDrawGroups::CollectViews(uint64 worldId)
{
    m_Views.clear();
    const std::vector<Rendering::ViewDesc>& views = m_Services.Views().GetViews();
    for (const Rendering::ViewDesc& view : views)
        if (ViewDrawsWorld(view, worldId))
            m_Views.push_back(&view);
    const uint64 key = HashWorldViews(views, worldId, false);
    const bool changed = key != m_ViewsKey;
    m_ViewsKey = key;
    return changed;
}

void FarDrawGroups::SubmitFarRows(const FarFormRenderFeature& farForms)
{
    if (m_SubmissionsStale)
    {
        m_Submissions.Clear();
        std::vector<WorldSubmissionRecord> records;
        for (const FarRow& row : m_Rows)
        {
            const Draw* draw = farForms.FindDraw(row.Identity);
            const FarRowInputs* inputs = m_Inputs.Find(row.Root);
            if (draw == nullptr || inputs == nullptr)
                continue;
            records.clear();
            EmitSubmissions(records, m_Views, draw->QuadRow, draw->DrawMaterial, row.Slot, row.Flags, inputs->Layers);
            for (const WorldSubmissionRecord& record : records)
                m_Submissions.Append(record);
        }
        m_SubmissionsStale = false;
    }
    if (m_Submissions.Size() != 0)
        m_Services.SubmitWorldSubmissions(m_Submissions.Records(), m_Submissions.Revision());
}

} // namespace GameEngine::Engine::Renderer
