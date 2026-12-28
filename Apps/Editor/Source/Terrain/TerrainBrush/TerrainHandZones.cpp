#include "Terrain/TerrainBrush/TerrainHandZones.h"

#include "Editor/Entities/EntityDuplicate.h"
#include "Prefabs/PrefabHierarchyRows.h"
#include "Scene/ScenePayloadRoot.h"
#include "Terrain/GroundFile.h"
#include "Terrain/TerrainBrush/TerrainStrokeSaving.h"

#include "AssetCore/GUID.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "Mathematics/Vector3.h"
#include "Scene/PrefabAuthoring.h"
#include "SceneView/SceneViewProjection.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainModifierSystem.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace GameEngine::Editor::SceneTools
{

namespace
{

// The children of `terrain` that hold a `Zone`.
template <typename Zone>
void CollectChildrenHolding(ECS::World& world, ECS::EntityHandle terrain, std::vector<ECS::EntityHandle>& out)
{
    world.Query<ECS::Read<Zone>, ECS::Read<Components::Parent>>().Each(
        [&out, terrain](ECS::EntityHandle zone, const Zone&, const Components::Parent& parent)
        {
            if (parent.Entity == terrain)
                out.push_back(zone);
        });
}

// The payload that the zone component of `zone` names; null when it names none.
GUID ZonePayload(const ECS::World& world, ECS::EntityHandle zone)
{
    if (const auto* paint = world.GetComponent<Components::TerrainPaintZone>(zone))
        return paint->PayloadRef.ToGuid();
    if (const auto* sculpt = world.GetComponent<Components::TerrainSculptZone>(zone))
        return sculpt->PayloadRef.ToGuid();
    return {};
}

// True when `file`, the ground of `zone`, is a file of a package that the scene of its terrain does not own. A terrain
// that no saved scene holds has a null scene, and it owns no file.
bool BelongsToPackage(const ECS::World& world, ECS::EntityHandle zone, const std::filesystem::path& file)
{
    const auto* parent = world.GetComponent<Components::Parent>(zone);
    const auto* terrain = parent ? world.GetComponent<Components::Terrain>(parent->Entity) : nullptr;
    const std::filesystem::path scene = terrain ? GroundFileOf(terrain->BakeOriginScene) : std::filesystem::path{};
    return scene.empty() ? IsFileOfPackage(file) : ScenePayloadRoot(scene, scene, {}).BelongsToPackage(file);
}

// What an answer of HoldsPrefabPayload depends on.
struct PrefabPayloadQuestion
{
    uint64_t WorldId = 0;
    uint64_t ResetGeneration = 0;
    std::size_t StructureVersion = 0;
    ECS::EntityHandle Zone{};
    GUID Payload{};
    bool operator==(const PrefabPayloadQuestion&) const = default;
};

// The last answer of ShowsPrefabPayload; no question while it holds none.
std::optional<PrefabPayloadQuestion> s_PrefabQuestion;
bool s_PrefabAnswer = false;

// HoldsPrefabPayload of `zone`, which names `payload`. It keeps the last answer: the brush asks in each frame and for
// each dab, and a new answer reads every parent of the world.
bool ShowsPrefabPayload(const ECS::World& world, const TerrainHandZones& zones, ECS::EntityHandle zone,
                        const GUID& payload)
{
    const PrefabPayloadQuestion question{world.GetWorldId(), world.GetLifecycleResetGeneration(),
                                         world.GetStructuralChangeVersion(), zone, payload};
    if (s_PrefabQuestion != question)
    {
        s_PrefabAnswer = zones.HoldsPrefabPayload(zone);
        s_PrefabQuestion = question;
    }
    return s_PrefabAnswer;
}

// The half-extents of the zone component `zone` holds; false when it holds none.
bool ZoneExtents(ECS::World& world, ECS::EntityHandle zone, float& outExtentX, float& outExtentZ)
{
    if (const auto* sculpt = world.GetComponent<Components::TerrainSculptZone>(zone))
    {
        outExtentX = sculpt->ExtentX;
        outExtentZ = sculpt->ExtentZ;
        return true;
    }
    if (const auto* paint = world.GetComponent<Components::TerrainPaintZone>(zone))
    {
        outExtentX = paint->ExtentX;
        outExtentZ = paint->ExtentZ;
        return true;
    }
    return false;
}

// The dab's center in the zone's own axes, in meters from the zone's center: the offset is taken in
// double and rounded once.
void ToZoneAxes(const HandZoneRect& rect, const HandZoneDab& dab, float& outX, float& outZ)
{
    const Mathematics::Vector2 local = rect.Turn.ToLocal(static_cast<float>(dab.X - rect.CenterX),
                                                         static_cast<float>(dab.Z - rect.CenterZ));
    outX = local.x;
    outZ = local.y;
}

bool Holds(const HandZoneRect& rect, const HandZoneDab& dab)
{
    float localX = 0.0f;
    float localZ = 0.0f;
    ToZoneAxes(rect, dab, localX, localZ);
    return std::abs(localX) + dab.Radius <= rect.HalfX && std::abs(localZ) + dab.Radius <= rect.HalfZ;
}

} // namespace

TerrainECS::ZoneAuthoringSettings TerrainHandZones::Bound(float radius)
{
    TerrainECS::ZoneAuthoringSettings bound{};
    const float dabHalfExtent = radius + bound.Padding;
    if (dabHalfExtent <= bound.MaxExtent)
        return bound;
    // A dab wider than the default bound gets a zone of its own size at the same texel density.
    bound.MaxExtent = std::ceil(dabHalfExtent * bound.TexelsPerMeter) / bound.TexelsPerMeter;
    const auto spanTexels = static_cast<uint32_t>(std::lround(2.0f * bound.MaxExtent * bound.TexelsPerMeter)) + 1u;
    bound.MaxDim = std::max(bound.MaxDim, spanTexels);
    return bound;
}

Mathematics::WorldPosition TerrainHandZones::FrameOf(const HandZoneDab& dab)
{
    return PointerAnchorOf(Mathematics::WorldPosition{dab.X, 0.0, dab.Z});
}

bool TerrainHandZones::HoldsZone(ECS::EntityHandle entity, HandZoneKind kind) const
{
    if (!entity.IsValid() || !m_World.IsValid(entity))
        return false;
    if (kind == HandZoneKind::Paint)
        return m_World.GetComponent<Components::TerrainPaintZone>(entity) != nullptr;
    return m_World.GetComponent<Components::TerrainSculptZone>(entity) != nullptr;
}

std::vector<ECS::EntityHandle> TerrainHandZones::ZonesOf(ECS::EntityHandle terrain, HandZoneKind kind) const
{
    std::vector<ECS::EntityHandle> zones;
    if (!terrain.IsValid())
        return zones;
    if (kind == HandZoneKind::Paint)
        CollectChildrenHolding<Components::TerrainPaintZone>(m_World, terrain, zones);
    else
        CollectChildrenHolding<Components::TerrainSculptZone>(m_World, terrain, zones);
    return zones;
}

bool TerrainHandZones::Serves(ECS::EntityHandle terrain, ECS::EntityHandle zone, const HandZoneDab& dab) const
{
    if (!HoldsZone(zone, dab.Kind))
        return false;
    const auto* parent = m_World.GetComponent<Components::Parent>(zone);
    if (!parent || parent->Entity != terrain)
        return false;
    if (dab.Kind != HandZoneKind::Paint)
        return true;
    return m_World.GetComponent<Components::TerrainPaintZone>(zone)->LayerIndex == dab.PaintLayer;
}

void TerrainHandZones::ListServing(ECS::EntityHandle terrain, std::span<const ECS::EntityHandle> zones,
                                   ECS::EntityHandle pinned, const HandZoneDab& dab,
                                   std::vector<ECS::EntityHandle>& out) const
{
    out.clear();
    for (const ECS::EntityHandle zone : zones)
    {
        if (Serves(terrain, zone, dab))
            out.push_back(zone);
    }
    std::sort(out.begin(), out.end(),
              [this](ECS::EntityHandle a, ECS::EntityHandle b) { return Components::PrecedesAmongSiblings(m_World, a, b); });
    if (pinned.IsValid() && m_World.IsValid(pinned) && std::find(out.begin(), out.end(), pinned) == out.end())
        out.push_back(pinned);
}

bool TerrainHandZones::ReadRect(ECS::EntityHandle zone, HandZoneRect& outRect) const
{
    float extentX = 0.0f;
    float extentZ = 0.0f;
    const auto* placement = m_World.GetComponent<Components::WorldTransform>(zone);
    if (!placement || !ZoneExtents(m_World, zone, extentX, extentZ))
        return false;
    outRect.CenterX = placement->GetPosition().X;
    outRect.CenterZ = placement->GetPosition().Z;
    outRect.Yaw = TerrainECS::ExtractYaw(*placement);
    outRect.Turn = Mathematics::YawRotation::FromRadians(outRect.Yaw);
    outRect.ScaleX = Vector3(placement->Basis[0]).Length();
    outRect.ScaleZ = Vector3(placement->Basis[2]).Length();
    outRect.HalfX = extentX * (outRect.ScaleX > 0.0f ? outRect.ScaleX : 1.0f);
    outRect.HalfZ = extentZ * (outRect.ScaleZ > 0.0f ? outRect.ScaleZ : 1.0f);
    return true;
}

bool TerrainHandZones::AxisAlignedFootprint(ECS::EntityHandle zone, const Mathematics::WorldPosition& frame,
                                            TerrainECS::ZoneFootprint& outFootprint) const
{
    constexpr float kAlignedEpsilon = 1e-4f;
    HandZoneRect rect;
    if (!ReadRect(zone, rect))
        return false;
    if (std::abs(rect.Yaw) >= kAlignedEpsilon || std::abs(rect.ScaleX - 1.0f) >= kAlignedEpsilon ||
        std::abs(rect.ScaleZ - 1.0f) >= kAlignedEpsilon)
        return false;
    outFootprint = TerrainECS::ZoneFootprint{static_cast<float>(rect.CenterX - frame.X),
                                             static_cast<float>(rect.CenterZ - frame.Z), rect.HalfX, rect.HalfZ};
    return true;
}

bool TerrainHandZones::CanTake(ECS::EntityHandle terrain, ECS::EntityHandle zone, const HandZoneDab& dab) const
{
    HandZoneRect rect;
    if (!Serves(terrain, zone, dab) || !ReadRect(zone, rect))
        return false;
    const bool holds = Holds(rect, dab);
    if (!SaveKeepsStroke(m_World, zone, GUID::Null()))
    {
        const GUID payload = ZonePayload(m_World, zone);
        return holds && SaveKeepsStroke(m_World, zone, payload) &&
               !ShowsPrefabPayload(m_World, *this, zone, payload);
    }
    if (holds)
        return true;
    const Mathematics::WorldPosition frame = FrameOf(dab);
    TerrainECS::ZoneFootprint footprint;
    if (!AxisAlignedFootprint(zone, frame, footprint))
        return false;
    return TerrainECS::GrowZoneToDab(footprint, static_cast<float>(dab.X - frame.X), static_cast<float>(dab.Z - frame.Z),
                                     dab.Radius, Bound(dab.Radius));
}

void TerrainHandZones::ForgetPrefabAnswer()
{
    s_PrefabQuestion.reset();
}

bool TerrainHandZones::HoldsPrefabPayload(ECS::EntityHandle zone) const
{
    if (!FindInstanceRoot(m_World, zone).IsValid())
        return false;
    const Scene::PrefabTemplateEntity prefab = Scene::FindPrefabTemplateEntity(m_World, zone);
    const GUID payload = ZonePayload(m_World, zone);
    return prefab.World && !payload.IsNull() && ZonePayload(*prefab.World, prefab.Entity) == payload;
}

bool TerrainHandZones::SharesPayload(ECS::EntityHandle zone) const
{
    const GUID payload = ZonePayload(m_World, zone);
    if (payload.IsNull() || !SaveKeepsStroke(m_World, zone, GUID::Null()))
        return false;
    // An object that was unpacked from its instance still names the payload of the prefab.
    const std::filesystem::path file = GroundFileOf(payload);
    bool named = HoldsPrefabPayload(zone) || IsGroundOfPrefab(payload, file) || BelongsToPackage(m_World, zone, file);
    TerrainECS::ForEachZoneKind([&]<typename TZone>()
    {
        m_World.Query<ECS::Read<TZone>>().IncludeDisabled().Each(
            [&](ECS::EntityHandle other, const TZone& data)
            { named = named || (other != zone && data.PayloadRef.ToGuid() == payload); });
    });
    return named;
}

float TerrainHandZones::DistanceTo(ECS::EntityHandle zone, const HandZoneDab& dab) const
{
    HandZoneRect rect;
    if (!ReadRect(zone, rect))
        return std::numeric_limits<float>::max();
    float localX = 0.0f;
    float localZ = 0.0f;
    ToZoneAxes(rect, dab, localX, localZ);
    const float outsideX = std::max(std::abs(localX) - rect.HalfX, 0.0f);
    const float outsideZ = std::max(std::abs(localZ) - rect.HalfZ, 0.0f);
    return std::sqrt(outsideX * outsideX + outsideZ * outsideZ);
}

ECS::EntityHandle TerrainHandZones::StrokeTarget(ECS::EntityHandle terrain, std::span<const ECS::EntityHandle> zones,
                                                 ECS::EntityHandle pinned,
                                                 std::span<const ECS::EntityHandle> selection, const HandZoneDab& dab,
                                                 bool newZoneRequested) const
{
    if (newZoneRequested || !terrain.IsValid())
        return {};
    if (pinned.IsValid() && CanTake(terrain, pinned, dab))
        return pinned;
    for (const ECS::EntityHandle entity : selection)
    {
        if (CanTake(terrain, entity, dab))
            return entity;
    }

    ECS::EntityHandle holding{};
    ECS::EntityHandle nearest{};
    float nearestDistance = std::numeric_limits<float>::max();
    for (const ECS::EntityHandle zone : zones)
    {
        if (!Serves(terrain, zone, dab))
            continue;
        HandZoneRect rect;
        if (!ReadRect(zone, rect))
            continue;
        const bool holds = Holds(rect, dab);
        if ((!holds && holding.IsValid()) || !CanTake(terrain, zone, dab))
            continue;
        if (holds)
        {
            if (!holding.IsValid() || Components::PrecedesAmongSiblings(m_World, holding, zone))
                holding = zone;
            continue;
        }
        const float distance = DistanceTo(zone, dab);
        if (distance < nearestDistance ||
            (distance == nearestDistance && Components::PrecedesAmongSiblings(m_World, nearest, zone)))
        {
            nearest = zone;
            nearestDistance = distance;
        }
    }
    return holding.IsValid() ? holding : nearest;
}

std::string TerrainHandZones::KindName(HandZoneKind kind, std::string_view materialName)
{
    std::string name = kind == HandZoneKind::Paint ? kPaintName : kSculptName;
    if (kind == HandZoneKind::Paint && !materialName.empty())
        name += " (" + std::string(materialName) + ")";
    return name;
}

std::string TerrainHandZones::NewZoneName(ECS::EntityHandle terrain, HandZoneKind kind,
                                          std::string_view materialName) const
{
    // The siblings have their names as a Name holds them, so a name that is too long is cut before the compare.
    const std::string base(Components::MakeName(KindName(kind, materialName)).View());
    std::unordered_set<std::string> siblingNames;
    m_World.Query<ECS::Read<Components::Parent>, ECS::Read<Components::Name>>().Each(
        [&siblingNames, terrain](ECS::EntityHandle, const Components::Parent& parent, const Components::Name& name)
        {
            if (parent.Entity == terrain)
                siblingNames.insert(std::string(name.View()));
        });
    if (!siblingNames.contains(base))
        return base;
    // The base is kept whole: a material named "2" makes "Hand Paint (2)", not a copy number.
    return MakeNumberedName(base, siblingNames);
}

ECS::EntityHandle TerrainHandZones::Create(ECS::EntityHandle terrain, HandZoneKind kind,
                                           const TerrainECS::ZoneFootprint& footprint,
                                           const Mathematics::WorldPosition& frame, float64 surfaceY,
                                           const GUID& payload, uint32_t paintLayer, std::string_view materialName)
{
    const std::string name = NewZoneName(terrain, kind, materialName);
    const ECS::EntityHandle zone = m_World.CreateEntity();
    m_World.AddComponentImmediate(zone, Components::MakeName(name));

    // The zone lies along the world axes at the footprint whatever the terrain's rotation and scale:
    // its world transform is set, and the reparent works out the local transform under the terrain.
    Components::WorldTransform world{};
    world.Position = Mathematics::WorldPosition{frame.X + footprint.CenterX, surfaceY, frame.Z + footprint.CenterZ};
    m_World.AddComponentImmediate(zone, world);
    Components::Transform local{};
    local.Position = world.Position;
    local.Basis = world.Basis;
    m_World.AddComponentImmediate(zone, local);

    if (kind == HandZoneKind::Paint)
    {
        Components::TerrainPaintZone paint{};
        paint.ExtentX = footprint.ExtentX;
        paint.ExtentZ = footprint.ExtentZ;
        paint.LayerIndex = paintLayer;
        paint.PayloadRef.Set(payload);
        m_World.AddComponentImmediate(zone, paint);
    }
    else
    {
        Components::TerrainSculptZone sculpt{};
        sculpt.ExtentX = footprint.ExtentX;
        sculpt.ExtentZ = footprint.ExtentZ;
        sculpt.Blend = Components::TerrainModifierBlend::Add;
        sculpt.PayloadRef.Set(payload);
        m_World.AddComponentImmediate(zone, sculpt);
    }
    Components::ReparentKeepingWorldPose(m_World, zone, terrain);
    return zone;
}

void TerrainHandZones::MoveCenter(ECS::EntityHandle zone, float64 centerX, float64 centerZ)
{
    auto* world = m_World.GetComponentForWrite<Components::WorldTransform>(zone);
    const auto* parent = m_World.GetComponent<Components::Parent>(zone);
    if (!world || !parent)
        return;
    world->Position.X = centerX;
    world->Position.Z = centerZ;
    Components::ReparentKeepingWorldPose(m_World, zone, parent->Entity);
}

} // namespace GameEngine::Editor::SceneTools
