#include "SplineRecipes/Paving/PavingSources.h"

#include "Components/Name.h"
#include "Components/SceneEntityTag.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplineExtrude.h"
#include "Components/Spline/SplineNetworkMember.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/WorldBounds.h"
#include "Spline/SplineData.h"
#include "Spline/SplineEvaluator.h"
#include "Spline/SplineUtility.h"
#include "SplineECS/SplineNetwork.h"
#include "SplineECS/SplineService.h"
#include "SplineRecipes/Paving/PavingRoadTrim.h"
#include "SplineRecipes/Paving/SplinePavingSanitize.h"
#include "SplineRecipes/SplineExtrudeController.h"
#include "SplineRecipes/SplineSurfaceConform.h"
#include "Types/DisjointSets.h"
#include "Types/FormatNumber.h"
#include "../SplineSurfaceConformInternal.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <limits>
#include <numeric>
#include <optional>
#include <span>

namespace GameEngine::SplineRecipes
{
namespace
{

namespace SG = GameEngine::SplineGeometry;
using Mathematics::Matrix4x4;
using Mathematics::Vector2;
using Mathematics::Vector3;

// The network's sampling: a sample at most every quarter meter, at least eight per segment.
constexpr float32 kCurveSpacingMeters = 0.25f;
constexpr uint32 kCurveSamplesPerSegment = 8;
constexpr uint32 kMaxCurveSamples = 8192;

std::string_view NameOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* name = world.GetComponent<Components::Name>(entity);
    return name ? name->View() : std::string_view("a spline");
}

struct SplineRead
{
    const Spline::SplineData* Data = nullptr;
    // The spline's placement in the build frame of the group that reads it (PavingGroup::Anchor).
    Matrix4x4 FrameMatrix;
    SplineObservedInputs Observed{};
    // The strip the spline sweeps, if it has one: a road's width is the top of its strip.
    std::optional<Components::SplineExtrude> Strip;
};

// The rank keys of spline `entity`, whose sampled curve is `curve`.
PavingRank RankOf(const ECS::World& world, ECS::EntityHandle entity, const PavingRoadCurve& curve)
{
    PavingRank rank;
    rank.LengthMeters = curve.Length;
    rank.FirstPoint = Vector2(curve.Points.front().x, curve.Points.front().z);
    if (const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity))
        rank.SceneId = std::string(tag->View());
    rank.Entity = entity;
    return rank;
}

// Reads splines into the build frame of one group and observes each, in its own frame, for the rebuild gate.
class SplineReader
{
public:
    SplineReader(ECS::World& world, PavingGroup& group, std::vector<PavingSplineObservation>& splines)
        : m_World(world), m_Group(group), m_Splines(splines)
    {
    }

    const Mathematics::WorldPosition& Anchor() const { return m_Group.Anchor; }

    // Records the rank keys of road `entity` once.
    void RecordRank(ECS::EntityHandle entity, const PavingRoadCurve& curve)
    {
        const bool known = std::any_of(m_Group.RoadRanks.begin(), m_Group.RoadRanks.end(),
                                       [entity](const PavingRank& rank) { return rank.Entity == entity; });
        if (!known)
            m_Group.RoadRanks.push_back(RankOf(m_World, entity, curve));
    }

    std::optional<SplineRead> Read(ECS::EntityHandle entity)
    {
        const auto found = std::find_if(m_Read.begin(), m_Read.end(),
                                        [entity](const auto& entry) { return entry.first == entity; });
        if (found != m_Read.end())
            return found->second.Data ? std::optional<SplineRead>(found->second) : std::nullopt;
        SplineRead read;
        auto* service = SplineECS::SplineService::TryGet();
        const auto* spline = m_World.GetComponent<Components::SplineComponent>(entity);
        const auto* transform = m_World.GetComponent<Components::WorldTransform>(entity);
        if (service && spline && transform && m_World.IsValid(entity))
        {
            // The gate sees the spline in its own frame, so a move under a 32-bit step of the group's frame
            // still builds again.
            const Mathematics::WorldPosition own = transform->GetPosition().FrameAnchor();
            const Matrix4x4 ownMatrix = transform->ToMatrix4x4(transform->GetPosition() - own);
            read.Observed =
                ObserveSpline(*service, spline->SplineDataIndex, spline->SplineDataGeneration, own, ownMatrix);
            read.FrameMatrix = own == m_Group.Anchor ? ownMatrix
                                                     : transform->ToMatrix4x4(transform->GetPosition() - m_Group.Anchor);
            const Spline::SplineData* data =
                service->GetSplineData(SplineECS::SplineHandle(spline->SplineDataIndex, spline->SplineDataGeneration));
            if (data && data->IsValid() && data->TotalArcLength > 0.0f)
                read.Data = data;
            if (const auto* strip = m_World.GetComponent<Components::SplineExtrude>(entity))
                read.Strip = *strip;
        }
        if (read.Data)
        {
            for (const Spline::SplineControlPoint& knot : read.Data->Points)
                m_Group.CeilingY = std::max(m_Group.CeilingY, read.FrameMatrix.TransformPoint(knot.Position).y);
            m_Group.Bounds.Expand(
                RunFrameBounds(*service, spline->SplineDataIndex, spline->SplineDataGeneration, read.FrameMatrix));
        }
        m_Splines.push_back({entity, read.Observed, read.Strip});
        m_Read.emplace_back(entity, read);
        return read.Data ? std::optional<SplineRead>(read) : std::nullopt;
    }

private:
    ECS::World& m_World;
    PavingGroup& m_Group;
    std::vector<PavingSplineObservation>& m_Splines;
    std::vector<std::pair<ECS::EntityHandle, SplineRead>> m_Read;
};

// A road's half-width at a station, in meters before the road's scale: the top of its strip where it has one
// (SplineExtrudeController::StripTopHalfWidth), else the width channel. It is affine in the width channel.
struct RoadHalfWidth
{
    float32 AtZero = 0.0f;
    float32 PerMeter = 1.0f;

    // The half-width where the width channel is `radius` meters.
    float32 At(float32 radius) const { return AtZero + PerMeter * std::max(radius, 0.0f); }
};

// The half-width of a road; `strip` is its strip, or null when it has none.
RoadHalfWidth RoadHalfWidthOf(const Components::SplineExtrude* strip)
{
    if (!strip)
        return RoadHalfWidth{};
    const float32 atZero = SplineExtrudeController::StripTopHalfWidth(*strip, 0.0f);
    return RoadHalfWidth{atZero, SplineExtrudeController::StripTopHalfWidth(*strip, 1.0f) - atZero};
}

PavingRoadCurve SampleCurve(ECS::EntityHandle entity, const SplineRead& read)
{
    const Spline::SplineData& data = *read.Data;
    PavingRoadCurve curve;
    curve.Road = entity;
    curve.Closed = data.IsEffectivelyClosed();
    const float32 scale = Spline::ArcLengthScale(read.FrameMatrix);
    const RoadHalfWidth halfWidth = RoadHalfWidthOf(read.Strip ? &*read.Strip : nullptr);
    curve.Length = data.TotalArcLength * scale;
    const uint32 bySpacing = static_cast<uint32>(std::ceil(curve.Length / kCurveSpacingMeters));
    const uint32 intervals =
        std::clamp(std::max(bySpacing, data.GetSegmentCount() * kCurveSamplesPerSegment), 1u, kMaxCurveSamples);
    for (uint32 i = 0; i <= intervals; ++i)
    {
        const float32 distance = data.TotalArcLength * static_cast<float32>(i) / static_cast<float32>(intervals);
        const Spline::SplineFrame frame = Spline::EvaluateAtDistance(data, distance);
        curve.Points.push_back(read.FrameMatrix.TransformPoint(frame.Position));
        curve.ArcLengths.push_back(distance * scale);
        curve.HalfWidths.push_back(halfWidth.At(frame.Radius) * scale);
    }
    return curve;
}

// A closed spline's ring on the ground, counter-clockwise from above: a linear spline's knots, a
// curved one's samples.
SG::AreaRing ClosedRing(const SplineRead& read, const PavingRoadCurve& curve)
{
    SG::AreaRing ring;
    if (read.Data->Type == Spline::SplineType::Linear)
    {
        for (const Spline::SplineControlPoint& knot : read.Data->Points)
        {
            const Vector3 point = read.FrameMatrix.TransformPoint(knot.Position);
            ring.emplace_back(point.x, point.z);
        }
    }
    else
    {
        for (size_t i = 0; i + 1 < curve.Points.size(); ++i)
            ring.emplace_back(curve.Points[i].x, curve.Points[i].z);
    }
    if (Mathematics::PolygonDoubledSignedArea(ring) < 0.0f)
        std::reverse(ring.begin(), ring.end());
    return ring;
}

// Whether the paving refuses to join `node`. A paved area that grades its ground meets each entering
// road at the road's height, so only a SplitLevel rule keeps the road apart; elsewhere the heights decide.
bool RefusesJoin(const SplineECS::SplineNode& node, bool areaGradesGround)
{
    if (areaGradesGround && node.Kind == SplineECS::SplineNodeKind::Entry)
        return node.Rule == Components::SplineNodeRule::SplitLevel;
    return node.IsSplitLevel();
}

// The meters `road` lies above the other member of `node`; negative below.
float32 RoadAboveMeters(const SplineECS::SplineNode& node, ECS::EntityHandle road)
{
    // HeightDifferenceMetres is the second member's height minus the first's.
    return node.Members[0] == road ? -node.HeightDifferenceMetres : node.HeightDifferenceMetres;
}

std::string SplitLevelNotice(const ECS::World& world, const SplineECS::SplineNode& node, ECS::EntityHandle road,
                             ECS::EntityHandle body)
{
    const float32 roadMinusBody = RoadAboveMeters(node, road);
    const std::string_view roadName = NameOf(world, road);
    const std::string_view bodyName = NameOf(world, body);
    return std::format("\"{}\" is not paved into \"{}\". Its end is {} {} \"{}\", and a road joins only within {}. "
                       "Raise or lower the road's last point, or choose Join at Grade to pave \"{}\" into \"{}\" at "
                       "the height of \"{}\".",
                       roadName, bodyName, FormatMeters(std::fabs(roadMinusBody), 2),
                       roadMinusBody < 0.0f ? "below" : "above", bodyName,
                       FormatMeters(SplineECS::kSplitLevelToleranceMetres, 2), roadName, bodyName, bodyName);
}

float32 MemberArcLength(const SplineECS::SplineNode& node, ECS::EntityHandle member)
{
    return node.Members[0] == member ? node.ArcLengthMetres.x : node.ArcLengthMetres.y;
}

// Whether arm `a` of the junction `node` is an arm of a paving on `paving`: every arm, except the Area's own
// spline where a road enters it.
bool IsPavingArm(const SplineECS::SplineNode& node, uint32 a, ECS::EntityHandle paving)
{
    return node.Kind != SplineECS::SplineNodeKind::Entry || node.Arms[a].Member != paving;
}

// The arms the junction `node` gives a paving on `self`: on an Area, the entering road's;
// on a Road, every arm of the junction. Each arm records `junction`, the junction's index.
void AddJunctionArms(SplineReader& reader, const SplineECS::SplineNode& node, ECS::EntityHandle self,
                     uint32 junction, PavingSource& source)
{
    const Vector3 nodePosition = node.Position - reader.Anchor();
    const Vector2 nodeXZ(nodePosition.x, nodePosition.z);
    for (uint32 a = 0; a < node.ArmCount; ++a)
    {
        const SplineECS::SplineNodeArm& arm = node.Arms[a];
        if (!IsPavingArm(node, a, self))
            continue;
        const std::optional<SplineRead> read = reader.Read(arm.Member);
        if (!read)
            continue;
        const PavingRoadCurve curve = SampleCurve(arm.Member, *read);
        reader.RecordRank(arm.Member, curve);
        SG::PavedArm built = BuildPavedArm(curve, MemberArcLength(node, arm.Member), arm.Direction, nodeXZ);
        if (built.Stations.size() < 2u)
            continue;
        source.Arms.push_back(std::move(built));
        source.ArmRoads.push_back(arm.Member);
        source.ArmJunctions.push_back(junction);
    }
}

// Whether `recipe` lists `spline` as an Exclude member.
bool IsExcluded(const Components::SplinePaving& recipe, ECS::EntityHandle spline)
{
    const auto end = recipe.Members + std::min(recipe.MemberCount, Components::kMaxPavingMembers);
    return std::any_of(recipe.Members, end, [spline](const Components::SplinePavingMember& member) {
        return member.Entity == spline && member.Mode == Components::SplinePavingMemberMode::Exclude;
    });
}

// Whether a paving on `paving`, an Area when `isArea`, paves the junction `node`: on an Area, a road that enters
// it; on a Road, a crossing or a road that ends on it.
bool PavesAt(const SplineECS::SplineNode& node, ECS::EntityHandle paving, bool isArea)
{
    return isArea ? node.Kind == SplineECS::SplineNodeKind::Entry && node.Members[1] == paving
                  : node.Kind == SplineECS::SplineNodeKind::Crossing || node.Kind == SplineECS::SplineNodeKind::Attachment;
}

// How far, in world meters, an arm of `road` reaches to the side of its centerline: the half-width SampleCurve
// gives it at its widest knot, times its scale, plus kGroundReadSlackMetres; at least the road's strip
// (ExtrudeGroundReach) times its scale.
float32 RoadReachOf(const ECS::World& world, const SplineECS::SplineService& service, ECS::EntityHandle road)
{
    const auto* spline = world.GetComponent<Components::SplineComponent>(road);
    const auto* transform = world.GetComponent<Components::WorldTransform>(road);
    const Spline::SplineData* data =
        spline ? service.GetSplineData(SplineECS::SplineHandle(spline->SplineDataIndex, spline->SplineDataGeneration))
               : nullptr;
    if (!transform || !data)
        return kGroundReadSlackMetres;
    float32 widest = 0.0f;
    for (const Spline::SplineControlPoint& knot : data->Points)
        widest = std::max(widest, knot.Radius);
    const auto* strip = world.GetComponent<Components::SplineExtrude>(road);
    const RoadHalfWidth halfWidth = RoadHalfWidthOf(strip);
    const float32 scale = Spline::ArcLengthScale(transform->ToMatrix4x4(Vector3(0.0f, 0.0f, 0.0f)));
    const float32 arm = std::max(halfWidth.At(0.0f), halfWidth.At(widest)) * scale + kGroundReadSlackMetres;
    return strip ? std::max(arm, ExtrudeGroundReach(*strip) * scale) : arm;
}

// The ground `paving` can pave, in world meters: its outline on an Area and each junction it paves out to
// kPavedArmReachMeters, widened on the ground by the widest reach of a road there (RoadReachOf, at least
// kGroundReadSlackMetres), its curb and its mouth.
Mathematics::WorldBounds PavingReachOf(const ECS::World& world, const SplineECS::SplineNetwork* network,
                                       ECS::EntityHandle paving)
{
    const auto& transform = *world.GetComponent<Components::WorldTransform>(paving);
    const Mathematics::WorldPosition position = transform.GetPosition();
    Mathematics::WorldBounds reach{position, position};
    const auto* member = world.GetComponent<Components::SplineNetworkMember>(paving);
    const auto* service = SplineECS::SplineService::TryGet();
    const bool isArea = member && member->Kind == Components::SplineNetworkMemberKind::Area;
    if (service && isArea)
    {
        const auto& spline = *world.GetComponent<Components::SplineComponent>(paving);
        const Mathematics::WorldPosition own = position.FrameAnchor();
        const Mathematics::AABB outline = RunFrameBounds(*service, spline.SplineDataIndex, spline.SplineDataGeneration,
                                                         transform.ToMatrix4x4(position - own));
        if (!outline.IsEmpty())
        {
            reach.Expand(own + outline.min);
            reach.Expand(own + outline.max);
        }
    }
    float32 roadReach = kGroundReadSlackMetres;
    if (service && network && member)
    {
        const Vector3 armReach(kPavedArmReachMeters, 0.0f, kPavedArmReachMeters);
        for (const SplineECS::SplineNode* node : network->FindNodes(world, paving))
        {
            if (!PavesAt(*node, paving, isArea))
                continue;
            reach.Expand(node->Position + armReach * -1.0f);
            reach.Expand(node->Position + armReach);
            for (uint32 a = 0; a < node->ArmCount; ++a)
            {
                if (IsPavingArm(*node, a, paving))
                    roadReach = std::max(roadReach, RoadReachOf(world, *service, node->Arms[a].Member));
            }
        }
    }
    const Components::SplinePaving recipe = SanitizePavingRecipe(*world.GetComponent<Components::SplinePaving>(paving));
    const float32 mouth = recipe.Mouth == Components::SplinePavingMouth::Flared ? recipe.MouthRadius : 0.0f;
    const float32 widen = roadReach + recipe.BorderWidth + mouth;
    reach.Min = reach.Min + Vector3(-widen, 0.0f, -widen);
    reach.Max = reach.Max + Vector3(widen, 0.0f, widen);
    return reach;
}

// Whether `a` and `b` overlap on the ground (X and Z).
bool OverlapOnGround(const Mathematics::WorldBounds& a, const Mathematics::WorldBounds& b)
{
    return a.Min.X <= b.Max.X && b.Min.X <= a.Max.X && a.Min.Z <= b.Max.Z && b.Min.Z <= a.Max.Z;
}

// Joins every two of `reaches` that overlap on the ground. The sweep goes in the order of the X minimum and tests
// only the pairs whose X ranges overlap.
void JoinReachesThatOverlap(std::span<const Mathematics::WorldBounds> reaches, DisjointSets& sets)
{
    std::vector<uint32> order(reaches.size());
    std::iota(order.begin(), order.end(), 0u);
    std::sort(order.begin(), order.end(),
              [reaches](uint32 a, uint32 b) { return reaches[a].Min.X < reaches[b].Min.X; });
    for (size_t i = 0; i < order.size(); ++i)
    {
        const Mathematics::WorldBounds& first = reaches[order[i]];
        for (size_t j = i + 1; j < order.size() && reaches[order[j]].Min.X <= first.Max.X; ++j)
        {
            if (OverlapOnGround(first, reaches[order[j]]))
                sets.Join(order[i], order[j]);
        }
    }
}

// The pavings of one group, by their index in the world's list, and the group's anchor (PavingGroup::Anchor).
struct PavingMembers
{
    Mathematics::WorldPosition Anchor{};
    std::vector<uint32> Pavings;
    // The members' ground, in world meters.
    Mathematics::WorldBounds Reach;
    // Per axis, whether a member's own anchor (WorldPosition::FrameAnchor) is 0 on it.
    bool BandX = false;
    bool BandY = false;
    bool BandZ = false;
};

// Adds paving `index`, whose ground is `reach` and whose own anchor is `own`, to `members`.
void AddMember(uint32 index, const Mathematics::WorldBounds& reach, const Mathematics::WorldPosition& own,
               PavingMembers& members)
{
    if (members.Pavings.empty())
        members.Reach = reach;
    members.Pavings.push_back(index);
    members.Reach.Expand(reach.Min);
    members.Reach.Expand(reach.Max);
    members.BandX |= own.X == 0.0;
    members.BandY |= own.Y == 0.0;
    members.BandZ |= own.Z == 0.0;
}

// The anchor of `members` (PavingGroup::Anchor).
Mathematics::WorldPosition GroupAnchorOf(const PavingMembers& members)
{
    const Mathematics::WorldBounds& reach = members.Reach;
    const Mathematics::WorldPosition center{0.5 * (reach.Min.X + reach.Max.X), 0.5 * (reach.Min.Y + reach.Max.Y),
                                            0.5 * (reach.Min.Z + reach.Max.Z)};
    const Mathematics::WorldPosition anchor = center.FrameAnchor();
    return Mathematics::WorldPosition{members.BandX ? 0.0 : anchor.X, members.BandY ? 0.0 : anchor.Y,
                                      members.BandZ ? 0.0 : anchor.Z};
}

// `pavings` in groups that can meet (PavingGroup), in the order of the first paving of each.
std::vector<PavingMembers> GroupPavings(const ECS::World& world, const SplineECS::SplineNetwork* network,
                                        std::span<const ECS::EntityHandle> pavings)
{
    std::vector<Mathematics::WorldBounds> reaches;
    reaches.reserve(pavings.size());
    for (const ECS::EntityHandle paving : pavings)
        reaches.push_back(PavingReachOf(world, network, paving));
    DisjointSets sets(pavings.size());
    JoinReachesThatOverlap(reaches, sets);

    // The root of a set is its smallest index, so a group starts at its first paving.
    std::vector<uint32> groupOf(pavings.size(), ~0u);
    std::vector<PavingMembers> groups;
    for (uint32 index = 0; index < pavings.size(); ++index)
    {
        const uint32 root = sets.Find(index);
        if (groupOf[root] == ~0u)
        {
            groupOf[root] = static_cast<uint32>(groups.size());
            groups.emplace_back();
        }
        const Mathematics::WorldPosition own =
            world.GetComponent<Components::WorldTransform>(pavings[index])->GetPosition().FrameAnchor();
        AddMember(index, reaches[index], own, groups[groupOf[root]]);
    }

    // Every group whose anchor is the origin plans as one group, in the order the world gives the pavings.
    std::vector<PavingMembers> merged;
    uint32 worldGroup = ~0u;
    for (PavingMembers& group : groups)
    {
        group.Anchor = GroupAnchorOf(group);
        if (!(group.Anchor == Mathematics::WorldPosition{}) || worldGroup == ~0u)
        {
            if (group.Anchor == Mathematics::WorldPosition{})
                worldGroup = static_cast<uint32>(merged.size());
            merged.push_back(std::move(group));
            continue;
        }
        std::vector<uint32>& into = merged[worldGroup].Pavings;
        into.insert(into.end(), group.Pavings.begin(), group.Pavings.end());
    }
    if (worldGroup != ~0u)
        std::sort(merged[worldGroup].Pavings.begin(), merged[worldGroup].Pavings.end());
    return merged;
}

// Reads the roads of the junction `node` for the gate, as AddJunctionArms reads them.
void ObserveJunctionArms(SplineReader& reader, const SplineECS::SplineNode& node, ECS::EntityHandle self)
{
    for (uint32 a = 0; a < node.ArmCount; ++a)
    {
        if (IsPavingArm(node, a, self))
            reader.Read(node.Arms[a].Member);
    }
}

// Reads `entity`, a paving of the group that `reader` reads into, into `out`.
void GatherPaving(ECS::World& world, bool full, const SplineECS::SplineNetwork* network, ECS::EntityHandle entity,
                  SplineReader& reader, PavingWorld& out)
{
    // A paving finds its junctions through the network: off it, it paves nothing.
    const auto* member = world.GetComponent<Components::SplineNetworkMember>(entity);
    const Components::SplineNetworkMemberKind kind = member ? member->Kind : Components::SplineNetworkMemberKind::Road;
    PavingCandidate candidate;
    if (!member && full)
        candidate.Notices.push_back(std::format(
            "{} is not a network member, so it finds no junction. Add Spline Network Member to it.", NameOf(world, entity)));
    candidate.Entity = entity;
    candidate.Authored = *world.GetComponent<Components::SplinePaving>(entity);
    candidate.Recipe = SanitizePavingRecipe(candidate.Authored);
    PavingSource source;
    source.Entity = entity;
    const std::optional<SplineRead> self = reader.Read(entity);
    if (!self)
    {
        out.Candidates.push_back(std::move(candidate));
        out.Sources.push_back(std::move(source));
        return;
    }
    candidate.FrameMatrix = self->FrameMatrix;
    const bool isArea = kind == Components::SplineNetworkMemberKind::Area;
    const bool areaGradesGround =
        isArea && Components::ResolveGroundAuthority(candidate.Recipe) != Components::SplineGroundAuthority::None;
    if (full)
    {
        const PavingRoadCurve selfCurve = SampleCurve(entity, *self);
        source.Rank = RankOf(world, entity, selfCurve);
        if (isArea && selfCurve.Closed)
            source.Outline = ClosedRing(*self, selfCurve);
    }

    const Components::SplinePaving& recipe = candidate.Recipe;
    source.BorderWidth = recipe.BorderWidth;
    source.MouthRadius = recipe.Mouth == Components::SplinePavingMouth::Flared ? recipe.MouthRadius : 0.0f;
    for (uint32 m = 0; m < recipe.MemberCount; ++m)
    {
        const Components::SplinePavingMember& entry = recipe.Members[m];
        if (entry.Mode == Components::SplinePavingMemberMode::Ignore)
        {
            source.UnpavedRoads.push_back(entry.Entity);
            continue;
        }
        const std::optional<SplineRead> read =
            world.IsValid(entry.Entity) ? reader.Read(entry.Entity) : std::nullopt;
        if (!full)
            continue;
        if (!read || !read->Data->IsEffectivelyClosed())
        {
            candidate.Notices.push_back(std::format(
                "A spline that {} leaves out is not a closed spline in this scene. Switch its row on under "
                "Splines it touches.",
                NameOf(world, entity)));
            continue;
        }
        source.Excludes.push_back(ClosedRing(*read, SampleCurve(entry.Entity, *read)));
        source.UnpavedRoads.push_back(entry.Entity);
    }

    if (network && member)
    {
        for (const SplineECS::SplineNode* node : network->FindNodes(world, entity))
        {
            if (!PavesAt(*node, entity, isArea))
                continue;
            const bool refused = RefusesJoin(*node, areaGradesGround);
            out.Junctions.push_back((uint64{node->Id} << 8) | (uint64{static_cast<uint8>(node->Kind)} << 1) |
                                    (refused ? 1u : 0u));
            if (!full)
            {
                ObserveJunctionArms(reader, *node, entity);
                continue;
            }
            const ECS::EntityHandle other = node->Members[0] == entity ? node->Members[1] : node->Members[0];
            PavingJunctionStatus& junction = candidate.Junctions.emplace_back();
            junction.NodeId = node->Id;
            junction.Kind = node->Kind;
            junction.Road = other;
            junction.RoadMeters = MemberArcLength(*node, other);
            const uint32 junctionIndex = static_cast<uint32>(candidate.Junctions.size() - 1u);
            if (refused)
            {
                junction.State = PavingJunctionState::HeightsDiffer;
                junction.RoadAboveMeters = RoadAboveMeters(*node, other);
                candidate.Notices.push_back(SplitLevelNotice(world, *node, other, entity));
                // The outline is cut under the road, so the road keeps its own height and shares no surface.
                if (source.Outline.empty())
                    continue;
                source.UnpavedRoads.push_back(other);
            }
            else if (IsExcluded(recipe, other))
            {
                junction.State = PavingJunctionState::CutOut;
            }
            AddJunctionArms(reader, *node, entity, junctionIndex, source);
        }
    }
    out.Candidates.push_back(std::move(candidate));
    out.Sources.push_back(std::move(source));
}

} // namespace

bool JunctionHeightsDiffer(const SplineECS::SplineNode& node, const PavingJunctionStatus* junction)
{
    return junction ? junction->State == PavingJunctionState::HeightsDiffer : node.IsSplitLevel();
}

std::string NothingToPaveNotice(std::string_view name)
{
    return std::format("Nothing to pave: {} meets no other road. Draw a road across or into it.", name);
}

PavingWorld GatherPavings(ECS::World& world, PavingGatherDepth depth)
{
    const bool full = depth == PavingGatherDepth::Full;
    PavingWorld out;
    auto* network = SplineECS::SplineNetwork::TryGet();
    std::vector<ECS::EntityHandle> pavings;
    world.Query<ECS::Read<Components::SplinePaving>, ECS::Read<Components::SplineComponent>,
                ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle e, const Components::SplinePaving&, const Components::SplineComponent&,
                  const Components::WorldTransform&) { pavings.push_back(e); });

    for (const PavingMembers& members : GroupPavings(world, network, pavings))
    {
        PavingGroup& group = out.Groups.emplace_back();
        group.Anchor = members.Anchor;
        group.First = static_cast<uint32>(out.Candidates.size());
        group.CeilingY = -std::numeric_limits<float32>::max();
        SplineReader reader(world, group, out.Splines);
        for (const uint32 paving : members.Pavings)
            GatherPaving(world, full, network, pavings[paving], reader, out);
        group.Count = static_cast<uint32>(out.Candidates.size()) - group.First;
    }
    // Each group observes a road it reads, in the road's own frame: two groups give the same observation.
    std::sort(out.Splines.begin(), out.Splines.end(),
              [](const PavingSplineObservation& a, const PavingSplineObservation& b) { return a.Entity < b.Entity; });
    out.Splines.erase(std::unique(out.Splines.begin(), out.Splines.end(),
                                  [](const PavingSplineObservation& a, const PavingSplineObservation& b)
                                  { return a.Entity == b.Entity; }),
                      out.Splines.end());
    return out;
}

} // namespace GameEngine::SplineRecipes
