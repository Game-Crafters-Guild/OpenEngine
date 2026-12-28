#include "Markups/MarkupRegion/MarkupRegionPort.h"

#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/SceneEntityTag.h"
#include "Components/Spline/SplineComponent.h"
#include "DebugServer/DebugServerReply.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "MarkupECS/MarkupRegionArea.h"
#include "MarkupECS/MarkupRegionBoolean.h"
#include "MarkupECS/MarkupRegionOutline.h"
#include "MarkupECS/MarkupService.h"
#include "Markups/MarkupPresentation.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Quaternion.h"
#include "SceneView/SceneViewProjection.h"
#include "Spline/SplineEvaluator.h"
#include "SplineECS/SplineService.h"

#include <algorithm>
#include <cmath>
#include <iterator>

namespace GameEngine::Editor
{

namespace
{

using Components::MarkupMemberMode;
using Components::MarkupRegion;
using Components::MarkupRegionMember;
using Mathematics::Vector2;
using Mathematics::Vector3;
using nlohmann::json;

// The world [x, z] of `point`, a ground-plane point in meters from `anchor`.
json XZJson(const Mathematics::WorldPosition& anchor, const Vector2& point)
{
    return json::array({anchor.X + point.x, anchor.Z + point.y});
}

json RingJson(const Mathematics::WorldPosition& anchor, std::span<const Vector2> ring)
{
    json out = json::array();
    for (const Vector2& point : ring)
        out.push_back(XZJson(anchor, point));
    return out;
}

// Invalid when `entity` has no spline.
SplineECS::SplineHandle SplineHandleOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* spline = world.GetComponent<Components::SplineComponent>(entity);
    return spline ? SplineECS::SplineHandle(spline->SplineDataIndex, spline->SplineDataGeneration)
                  : SplineECS::SplineHandle{};
}

Spline::SplineData* SplineDataOf(const ECS::World& world, ECS::EntityHandle entity)
{
    auto* service = SplineECS::SplineService::TryGet();
    return service ? service->GetSplineData(SplineHandleOf(world, entity)) : nullptr;
}

// Writes the knots of `outline` into the spline `handle`, local to the world pose `placement`: each knot's offset
// from the placement is taken in double and rounded once. An empty outline keeps the knots.
void WriteKnots(SplineECS::SplineHandle handle, const Components::WorldTransform& placement,
                const RegionOutline& outline)
{
    SplineECS::SplineService& splines = SplineECS::SplineService::Get();
    Spline::SplineData& data = *splines.GetSplineData(handle);
    if (!outline.Knots.empty())
        data.Points.clear();
    const Mathematics::Matrix4x4 worldToLocal = Mathematics::Inverse(placement.ToMatrix4x4(Vector3(0.0f, 0.0f, 0.0f)));
    for (const Vector2& knot : outline.Knots)
    {
        const Vector3 offset = (outline.Frame + Vector3(knot.x, 0.0f, knot.y)) - placement.GetPosition();
        const Vector3 local = worldToLocal.TransformPoint(offset);
        data.AddPoint(Vector3(local.x, 0.0f, local.z), 0.0f);
    }
    data.MarkDirty();
    splines.RebuildCache(handle);
}

const char* TypeName(Spline::SplineType type)
{
    switch (type)
    {
    case Spline::SplineType::Linear: return "linear";
    case Spline::SplineType::CatmullRom: return "smooth";
    case Spline::SplineType::CubicBezier: return "bezier";
    }
    return "linear";
}

// The mark-up whose scene id is `tag`; invalid when none has it.
ECS::EntityHandle FindMarkupByTag(const ECS::World& world, const std::string& tag)
{
    for (const ECS::EntityHandle entity : MarkupECS::MarkupService::Get().GetMarkups(world))
    {
        const auto* entityTag = world.GetComponent<Components::SceneEntityTag>(entity);
        if (entityTag && entityTag->View() == tag)
            return entity;
    }
    return {};
}

std::optional<std::string> ReadMember(const ECS::World& world, const json& value, MarkupRegionMember& out)
{
    if (!value.is_object())
        return std::string("Each member is {entityId or tag, mode: \"include\" or \"exclude\"}");
    if (const auto id = value.find("entityId"); id != value.end())
    {
        std::string error;
        if (!ReadEntityJson(*id, "A member's entityId", out.Entity, error))
            return error;
    }
    else if (const auto tag = value.find("tag"); tag != value.end() && tag->is_string())
    {
        out.Entity = FindMarkupByTag(world, tag->get<std::string>());
        if (!out.Entity.IsValid())
            return "No mark-up has the tag \"" + tag->get<std::string>() + "\"; markup_list returns each one's tag";
    }
    else
    {
        return std::string("Each member names its mark-up by entityId or tag");
    }
    const auto mode = value.find("mode");
    if (mode == value.end() || (*mode != "include" && *mode != "exclude"))
        return std::string("A member's mode must be \"include\" or \"exclude\"");
    out.Mode = *mode == "exclude" ? MarkupMemberMode::Exclude : MarkupMemberMode::Include;
    return std::nullopt;
}

json FootprintJson(const MarkupECS::MarkupFootprint& footprint)
{
    if (footprint.IsCircle())
        return json{{"center", XZJson(footprint.Anchor, footprint.Center)}, {"radius", footprint.Radius}};
    return json{{"outline", RingJson(footprint.Anchor, footprint.Ring)}};
}

json MemberJson(const ECS::World& world, const MarkupECS::MarkupRegionArea::Member& member)
{
    json out{{"entityId", EntityJson(member.Entity)}, {"mode", member.Mode == MarkupMemberMode::Exclude ? "exclude" : "include"}};
    if (!member.Footprint)
    {
        // Deleted (undo revives it), or no longer a mark-up with a shape: skipped by the area.
        out["deleted"] = true;
        return out;
    }
    const auto* name = world.GetComponent<Components::Name>(member.Entity);
    const auto* tag = world.GetComponent<Components::SceneEntityTag>(member.Entity);
    out["deleted"] = false;
    out["title"] = name ? std::string(name->View()) : std::string();
    out["tag"] = tag ? std::string(tag->View()) : std::string();
    out["tags"] = MarkupTagNames(world, member.Entity);
    out["kind"] = world.GetComponent<MarkupRegion>(member.Entity) ? "region" : "volume";
    out["footprint"] = FootprintJson(*member.Footprint);
    return out;
}

// The area and the perimeter of `area` with its members applied (CombineRegionArea, the area
// markup_contains tests and the display draws): the pieces' outer rings less their holes, and every
// ring's length.
std::pair<float32, float32> AreaAndPerimeterWithMembers(const MarkupECS::MarkupRegionArea& area)
{
    std::vector<MarkupECS::MarkupFootprint> includes;
    std::vector<MarkupECS::MarkupFootprint> excludes;
    for (const MarkupECS::MarkupRegionArea::Member& member : area.GetMembers())
    {
        if (member.Footprint)
            (member.Mode == MarkupMemberMode::Exclude ? excludes : includes)
                .push_back(member.Footprint->InFrameOf(area.GetBase().Anchor));
    }
    float32 squareMeters = 0.0f;
    float32 meters = 0.0f;
    for (const SplineGeometry::AreaPiece& piece : MarkupECS::CombineRegionArea(area.GetBase().Ring, includes, excludes))
    {
        squareMeters += MarkupECS::RegionOutlineArea(piece.Outer);
        meters += MarkupECS::RegionOutlinePerimeter(piece.Outer);
        for (const std::vector<Vector2>& hole : piece.Holes)
        {
            squareMeters -= MarkupECS::RegionOutlineArea(hole);
            meters += MarkupECS::RegionOutlinePerimeter(hole);
        }
    }
    return {squareMeters, meters};
}

} // namespace

std::optional<std::string> ReadRegionOutline(const json& value, RegionOutline& out)
{
    out = RegionOutline{};
    if (!value.is_array())
        return std::string("outline must be an array of [x, z] points in meters, in order around the area");
    for (const json& point : value)
    {
        if (!point.is_array() || (point.size() != 2 && point.size() != 3) ||
            !std::all_of(point.begin(), point.end(), [](const json& part) { return part.is_number(); }))
            return std::string("Each outline point is [x, z] (or [x, y, z], y ignored) in meters");
        const Mathematics::WorldPosition knot{point[0].get<float64>(), 0.0, point[point.size() - 1].get<float64>()};
        if (out.Knots.empty())
            out.Frame = SceneTools::PointerAnchorOf(knot);
        const Vector3 offset = knot - out.Frame;
        out.Knots.emplace_back(offset.x, offset.z);
    }
    return MarkupECS::CheckRegionOutline(out.Knots);
}

std::optional<std::string> ReadRegionType(const json& value, Spline::SplineType& out)
{
    if (value == "linear")
        out = Spline::SplineType::Linear;
    else if (value == "smooth")
        out = Spline::SplineType::CatmullRom;
    else
        return std::string("type must be \"linear\" or \"smooth\"");
    return std::nullopt;
}

std::optional<std::string> ReadExtrudeHeight(const json& value, float32& out)
{
    if (!value.is_number() || !(value.get<float32>() >= kMinExtrudeHeight && value.get<float32>() <= kMaxExtrudeHeight))
        return std::string("extrudeHeight must be meters from 1 to 100");
    out = value.get<float32>();
    return std::nullopt;
}

std::optional<std::string> ReadRegionMembers(const ECS::World& world, ECS::EntityHandle region, const json& value,
                                             std::vector<MarkupRegionMember>& out)
{
    out.clear();
    if (!value.is_array())
        return std::string("members must be an array of {entityId or tag, mode}");
    for (const json& entry : value)
    {
        MarkupRegionMember member{};
        if (auto refusal = ReadMember(world, entry, member))
            return refusal;
        out.push_back(member);
    }
    return MarkupECS::CheckRegionMembers(world, region, out);
}

std::optional<std::string> ReadExclusions(const json& value, std::vector<RegionOutline>& out)
{
    out.clear();
    if (!value.is_array())
        return std::string("exclusions must be an array of outlines, each [[x, z], ...]");
    for (const json& polygon : value)
    {
        RegionOutline outline;
        if (auto refusal = ReadRegionOutline(polygon, outline))
            return "Exclusion " + std::to_string(out.size()) + ": " + *refusal;
        out.push_back(std::move(outline));
    }
    return std::nullopt;
}

RegionPlacement NewRegionPlacement(const RegionOutline& outline, const Components::WorldTransform* parent,
                                   float64 groundY)
{
    const Vector2 label = MarkupECS::RegionLabelPoint(outline.Knots);
    RegionPlacement placement;
    placement.World.Position = outline.Frame + Vector3(label.x, 0.0f, label.y);
    placement.World.Position.Y = groundY;
    placement.Local = Components::LocalTransformUnder(placement.World, parent);
    return placement;
}

std::optional<BoxRegionShape> BoxAsRegion(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* volume = world.GetComponent<Components::MarkupVolume>(entity);
    if (!volume || volume->Shape != Components::MarkupVolumeShape::Box)
        return std::nullopt;
    const std::optional<MarkupECS::MarkupFootprint> footprint = MarkupECS::ReadMarkupFootprint(world, entity);
    const std::optional<MarkupWorldVolume> placed = ReadMarkupWorldVolume(world, entity);
    if (!footprint || !placed)
        return std::nullopt;
    return BoxRegionShape{RegionOutline{footprint->Anchor, footprint->Ring},
                          std::clamp(2.0f * placed->HalfExtents.y, kMinExtrudeHeight, kMaxExtrudeHeight)};
}

Components::WorldTransform::Frame MarkupPlacementFrame(const ECS::World& world, ECS::EntityHandle entity)
{
    return MarkupPose(world, entity).ToFrame();
}

Components::WorldTransform MarkupPose(const ECS::World& world, ECS::EntityHandle entity)
{
    if (const auto* placed = world.GetComponent<Components::WorldTransform>(entity))
        return *placed;
    if (const auto* local = world.GetComponent<Components::Transform>(entity))
        return RootPose(*local);
    return Components::WorldTransform{};
}

Components::WorldTransform RootPose(const Components::Transform& transform)
{
    Components::WorldTransform pose{};
    pose.Position = transform.Position;
    pose.Basis = transform.Basis;
    return pose;
}

void AddRegionParts(ECS::World& world, ECS::EntityHandle entity, const Components::WorldTransform& placement,
                    const RegionOutline& outline, Spline::SplineType type, float32 extrudeHeight)
{
    SplineECS::SplineService& splines = SplineECS::SplineService::Get();
    const SplineECS::SplineHandle handle = splines.CreateSpline(type, true);
    WriteKnots(handle, placement, outline);
    Components::SplineComponent spline{};
    spline.SplineDataIndex = handle.Index();
    spline.SplineDataGeneration = handle.Generation();
    spline.DefaultRadius = 0.0f; // a region has no swept band
    Components::WorldTransform placed{};
    placed.Position = placement.Position;
    placed.Basis = placement.Basis;
    MarkupRegion region{};
    region.ExtrudeHeight = extrudeHeight;
    world.AddComponentImmediate(entity, placed);
    world.AddComponentImmediate(entity, spline);
    world.AddComponentImmediate(entity, region);
}

void RewriteRegionOutline(ECS::World& world, ECS::EntityHandle region, const RegionOutline& outline,
                          std::optional<Spline::SplineType> type)
{
    Spline::SplineData* data = SplineDataOf(world, region);
    if (!data)
        return;
    if (type)
        data->Type = *type;
    WriteKnots(SplineHandleOf(world, region), MarkupPose(world, region), outline);
}

void SetRegionMembers(ECS::World& world, ECS::EntityHandle region, std::span<const MarkupRegionMember> members)
{
    MarkupRegion updated = *world.GetComponent<MarkupRegion>(region);
    updated.MemberCount = static_cast<uint32>(std::min<std::size_t>(members.size(), Components::kMaxRegionMembers));
    std::fill(std::begin(updated.Members), std::end(updated.Members), MarkupRegionMember{});
    std::copy_n(members.begin(), updated.MemberCount, updated.Members);
    world.AddComponentImmediate(region, updated);
}

std::optional<RegionExtent> ReadRegionExtent(const ECS::World& world, ECS::EntityHandle region)
{
    const std::optional<MarkupECS::MarkupFootprint> base = MarkupECS::ReadMarkupFootprint(world, region);
    if (!base)
        return std::nullopt;
    const Vector2 label = MarkupECS::RegionLabelPoint(base->Ring);
    RegionExtent extent;
    extent.Center = base->Anchor + Vector3(label.x, 0.0f, label.y);
    extent.Center.Y = MarkupPose(world, region).GetPosition().Y;
    for (const Vector2& point : base->Ring)
        extent.Radius = std::max(extent.Radius, std::hypot(point.x - label.x, point.y - label.y));
    return extent;
}

json RegionShapeJson(const ECS::World& world, ECS::EntityHandle region)
{
    const auto* component = world.GetComponent<MarkupRegion>(region);
    const Spline::SplineData* data = SplineDataOf(world, region);
    json shape{{"shape", "region"}, {"extrudeHeight", component ? component->ExtrudeHeight : 0.0f}};
    json knots = json::array();
    if (data)
    {
        const Components::WorldTransform::Frame placement = MarkupPlacementFrame(world, region);
        for (const Spline::SplineControlPoint& point : data->Points)
        {
            const Vector3 placed = placement.Matrix.TransformPoint(point.Position);
            knots.push_back(XZJson(placement.Anchor, Vector2(placed.x, placed.z)));
        }
        shape["type"] = TypeName(data->Type);
    }
    shape["knots"] = std::move(knots);

    const std::optional<MarkupECS::MarkupRegionArea> area = MarkupECS::MarkupRegionArea::Read(world, region);
    if (!area)
    {
        // Fewer than three knots: no ring, so no area until the outline is fixed.
        shape["outline"] = json::array();
        shape["members"] = json::array();
        return shape;
    }
    const MarkupECS::MarkupFootprint& base = area->GetBase();
    // The ring MarkupRegionArea tests: the knots of a linear outline, else the decimated ring.
    shape["outline"] = RingJson(base.Anchor, base.Ring);
    const auto [squareMeters, meters] = AreaAndPerimeterWithMembers(*area);
    shape["area"] = squareMeters;
    shape["perimeter"] = meters;
    shape["bounds"] = json{{"min", XZJson(base.Anchor, base.Min)}, {"max", XZJson(base.Anchor, base.Max)}};
    json members = json::array();
    for (const MarkupECS::MarkupRegionArea::Member& member : area->GetMembers())
        members.push_back(MemberJson(world, member));
    shape["members"] = std::move(members);
    return shape;
}

} // namespace GameEngine::Editor
