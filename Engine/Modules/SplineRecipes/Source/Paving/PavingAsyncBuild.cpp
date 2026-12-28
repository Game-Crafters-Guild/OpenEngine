#include "PavingAsyncBuild.h"

#include "Assets/AssetManager.h"
#include "Assets/MaterialAsset.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "ECS/World.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "PavingMesh.h"
#include "PavingRoadUV.h"
#include "SplineLayout/PieceEntity.h"
#include "SplineRecipes/GeneratedSplineMesh.h"
#include "SplineRecipes/SplineExtrudeSanitize.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <string>

namespace GameEngine::SplineRecipes
{
namespace
{

namespace SG = GameEngine::SplineGeometry;
using Mathematics::Vector2;
using Mathematics::Vector3;

SharedPtr<const MaterialAsset> MaterialAssetOf(const Components::MaterialRef& material)
{
    AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
    if (!assets || material.IsNull())
        return nullptr;
    return std::dynamic_pointer_cast<const MaterialAsset>(assets->GetAsset(material.ToGuid()));
}

const Components::SplinePaving& SeamRecipeOf(const PavingRoadUV& road, std::span<const PavingCandidate> candidates,
                                             const Components::SplinePaving& owner)
{
    for (const PavingCandidate& candidate : candidates)
    {
        if (candidate.Entity == road.Entity)
            return candidate.Recipe;
    }
    return owner;
}

void RecordSeamSymmetry(std::span<const PavingRoadUV> roads, std::span<const PavingCandidate> candidates,
                        ECS::EntityHandle owner, MaterialPatternSymmetry symmetry,
                        FlatMap<ECS::EntityHandle, PavingSeamSymmetryRead>& reads)
{
    for (const PavingRoadUV& road : roads)
    {
        const bool ownPaving = std::any_of(candidates.begin(), candidates.end(), [&road](const PavingCandidate& candidate)
                                           { return candidate.Entity == road.Entity; });
        const ECS::EntityHandle paving = ownPaving ? road.Entity : owner;
        if (PavingSeamSymmetryRead* read = reads.Find(paving))
        {
            read->Mixed |= read->Symmetry != symmetry;
            read->MixedOwners |= read->Owner != owner;
            continue;
        }
        reads.GetOrInsert(paving) = PavingSeamSymmetryRead{symmetry, false, owner, false};
    }
}

std::vector<PavingRoadSeam> RoadSeamsOf(std::span<const PavingRoadUV> roads, std::span<const PavingCandidate> candidates,
                                        const Components::SplinePaving& owner)
{
    std::vector<PavingRoadSeam> seams;
    seams.reserve(roads.size());
    for (const PavingRoadUV& road : roads)
    {
        const Components::SplinePaving& recipe = SeamRecipeOf(road, candidates, owner);
        seams.push_back({recipe.Seam, recipe.SeamBandTiles, recipe.SeamCourseWidth, !recipe.SeamCourseMaterial.IsNull()});
    }
    return seams;
}

void AppendLidMesh(const PavingLidMesh& from, PavingLidMesh& into)
{
    if (from.Vertices.empty())
        return;
    if (into.Vertices.empty())
    {
        into.MinBounds = from.MinBounds;
        into.MaxBounds = from.MaxBounds;
    }
    const uint32 base = static_cast<uint32>(into.Vertices.size());
    into.Vertices.insert(into.Vertices.end(), from.Vertices.begin(), from.Vertices.end());
    for (const uint32 index : from.Indices)
        into.Indices.push_back(base + index);
    into.SecondUV.insert(into.SecondUV.end(), from.SecondUV.begin(), from.SecondUV.end());
    into.Colors.insert(into.Colors.end(), from.Colors.begin(), from.Colors.end());
    into.MinBounds = Vector3(std::min(into.MinBounds.x, from.MinBounds.x), std::min(into.MinBounds.y, from.MinBounds.y),
                             std::min(into.MinBounds.z, from.MinBounds.z));
    into.MaxBounds = Vector3(std::max(into.MaxBounds.x, from.MaxBounds.x), std::max(into.MaxBounds.y, from.MaxBounds.y),
                             std::max(into.MaxBounds.z, from.MaxBounds.z));
}

Mesh ToEngineLidMesh(const PavingLidMesh& part, const std::string& name)
{
    Mesh mesh = ToEngineMesh(part, name);
    for (const Vector2& uv : part.SecondUV)
        mesh.TexCoords1.insert(mesh.TexCoords1.end(), {uv.x, uv.y});
    for (const Mathematics::Vector4& color : part.Colors)
        mesh.Color0.insert(mesh.Color0.end(), {color.x, color.y, color.z, color.w});
    return mesh;
}

template <typename Entries>
auto FindCourse(Entries& courses, const Components::MaterialRef& material)
{
    return std::find_if(courses.begin(), courses.end(),
                        [&material](const auto& entry) { return entry.first == material; });
}

void AddCourses(const PavingLidParts& lid, std::span<const PavingRoadUV> roads,
                std::span<const PavingCandidate> candidates, const Components::SplinePaving& owner,
                const std::string& name, size_t slot,
                std::vector<std::pair<Components::MaterialRef, std::vector<Mesh>>>& slotsByMaterial)
{
    std::vector<std::pair<Components::MaterialRef, PavingLidMesh>> courses;
    for (size_t road = 0; road < roads.size(); ++road)
    {
        if (lid.Courses[road].Indices.empty())
            continue;
        const Components::MaterialRef& chosen = SeamRecipeOf(roads[road], candidates, owner).SeamCourseMaterial;
        const Components::MaterialRef material = chosen.IsNull() ? owner.Material : chosen;
        auto course = FindCourse(courses, material);
        if (course == courses.end())
            course = courses.insert(courses.end(), {material, PavingLidMesh{}});
        AppendLidMesh(lid.Courses[road], course->second);
    }
    for (const auto& [material, course] : courses)
    {
        auto slots = FindCourse(slotsByMaterial, material);
        if (slots == slotsByMaterial.end())
            slots = slotsByMaterial.insert(slotsByMaterial.end(), {material, {}});
        slots->second.resize(slot + 1u);
        slots->second[slot] = ToEngineLidMesh(course, name + "_Course");
    }
}

void AppendInOwnerSpace(const SG::SplineStripMesh& strip, const Mathematics::Matrix4x4& toLocal, PavingLidMesh& out)
{
    const uint32 base = static_cast<uint32>(out.Vertices.size());
    const Vector3 origin = toLocal.TransformPoint(Vector3(0.0f, 0.0f, 0.0f));
    for (SG::SplineVertex vertex : strip.Vertices)
    {
        vertex.Position = toLocal.TransformPoint(vertex.Position);
        vertex.Normal = (toLocal.TransformPoint(vertex.Normal) - origin).NormalizeOrZero();
        const Vector3 tangent =
            (toLocal.TransformPoint(Vector3(vertex.Tangent.x, vertex.Tangent.y, vertex.Tangent.z)) - origin)
                .NormalizeOrZero();
        vertex.Tangent = Mathematics::Vector4(tangent.x, tangent.y, tangent.z, vertex.Tangent.w);
        if (out.Vertices.empty())
        {
            out.MinBounds = vertex.Position;
            out.MaxBounds = vertex.Position;
        }
        out.MinBounds = Vector3(std::min(out.MinBounds.x, vertex.Position.x), std::min(out.MinBounds.y, vertex.Position.y),
                                std::min(out.MinBounds.z, vertex.Position.z));
        out.MaxBounds = Vector3(std::max(out.MaxBounds.x, vertex.Position.x), std::max(out.MaxBounds.y, vertex.Position.y),
                                std::max(out.MaxBounds.z, vertex.Position.z));
        out.Vertices.push_back(vertex);
    }
    for (const uint32 index : strip.Indices)
        out.Indices.push_back(base + index);
}

void AddRoadWithStrip(const PavingRoadRead& road, std::vector<ECS::EntityHandle>& out)
{
    if (road.Strip)
        out.push_back(road.Road);
}

std::vector<SG::PavedVerge> ArmVerges(const PavingPlan& plan, std::span<const PavingSplineObservation> splines)
{
    std::vector<SG::PavedVerge> verges(plan.ArmRoads.size());
    for (uint32 armIndex = 0; armIndex < plan.ArmRoads.size(); ++armIndex)
    {
        const ECS::EntityHandle armRoad = plan.ArmRoads[armIndex];
        const auto found = std::find_if(splines.begin(), splines.end(), [armRoad](const PavingSplineObservation& spline)
                                        { return spline.Entity == armRoad; });
        if (found == splines.end() || !found->Strip)
            continue;
        const Components::SplineExtrude strip = SanitizeExtrudeRecipe(*found->Strip);
        if (Components::BuildsVerge(strip))
            verges[armIndex] = SG::PavedVerge{true, strip.VergeWidth, strip.VergeHeight};
    }
    return verges;
}

// The trims of every arm a region takes over, keyed by road; the Open edges at the paving's
// heights under each region's owner (`groundAt`, by owner index), in the group's frame `anchor`, curbed
// when the owner builds a curb.
PavingRoadTrims RoadTrimsOf(const PavingPlan& plan, std::span<const SG::GroundSampler> groundAt,
                            std::span<const PavingCandidate> owners, const Mathematics::WorldPosition& anchor)
{
    PavingRoadTrims trims;
    for (uint32 armIndex = 0; armIndex < plan.Footprint.Arms.size(); ++armIndex)
    {
        const SG::PavedArmStop& stop = plan.Footprint.Arms[armIndex];
        if (stop.Region == SG::kNoPavedRegion)
            continue;
        const SG::GroundSampler& ground = groundAt[plan.RegionOwners[stop.Region]];
        PavingRoadTrim trim;
        trim.NodeDistance = stop.NodeDistance;
        trim.StopDistance = stop.StopDistance;
        trim.Open = stop.Open;
        trim.Curbed = stop.Open && owners[plan.RegionOwners[stop.Region]].Recipe.BorderWidth > 0.0f;
        trim.Anchor = anchor;
        if (stop.Open)
        {
            trim.OpenLeft = Vector3(stop.OpenLeft.x, ground(stop.OpenLeft), stop.OpenLeft.y);
            trim.OpenRight = Vector3(stop.OpenRight.x, ground(stop.OpenRight), stop.OpenRight.y);
        }
        trims.GetOrInsert(plan.ArmRoads[armIndex]).push_back(trim);
    }
    return trims;
}

// The approaches of the regions that an Area owns: each arm from where it leaves the outline to its stop,
// on the ground under the owner (`groundAt`, by owner index), in the group's frame `anchor`. An arm whose stop
// is not open and not at its road's end lies in another arm's band and gets no approach.
std::vector<PavingApproach> ApproachesOf(const PavingPlan& plan, std::span<const SG::GroundSampler> groundAt,
                                         std::span<const PavingCandidate> owners, std::span<const PavingSource> sources,
                                         const Mathematics::WorldPosition& anchor)
{
    std::vector<PavingApproach> approaches;
    for (uint32 armIndex = 0; armIndex < plan.Footprint.Arms.size(); ++armIndex)
    {
        const SG::PavedArmStop& stop = plan.Footprint.Arms[armIndex];
        const SG::PavedArm& arm = plan.Arms[armIndex];
        const bool deadEnd = arm.EndsRoad && !arm.Stations.empty() &&
                             std::abs(stop.StopDistance - arm.Stations.back().Distance) <= SG::kPavedTouchMeters;
        if (stop.Region == SG::kNoPavedRegion || plan.Footprint.Regions[stop.Region].Outlines.empty() ||
            (!stop.Open && !deadEnd))
            continue;
        const uint32 owner = plan.RegionOwners[stop.Region];
        const float32 edge = sources[owner].BorderWidth + sources[owner].MouthRadius;
        PavingApproach approach = BuildPavingApproach(arm, stop, edge, groundAt[owner], sources[owner].Outline);
        if (approach.Points.size() < 2)
            continue;
        approach.Owner = owners[owner].Entity;
        approach.Anchor = anchor;
        approach.Road = plan.ArmRoads[armIndex];
        approaches.push_back(std::move(approach));
    }
    return approaches;
}

// Adds `from` to `into`: the trims of a road from a later group follow its trims from the groups before.
void AppendRoadTrims(PavingRoadTrims from, PavingRoadTrims& into)
{
    for (auto& [road, trims] : from)
    {
        std::vector<PavingRoadTrim>& roadTrims = into.GetOrInsert(road);
        roadTrims.insert(roadTrims.end(), trims.begin(), trims.end());
    }
}

// One paving's live height at a point: the ground under its conform target, or its entity's height
// where no ray hits, plus kGroundSurfaceLiftMeters.
struct LiftedGround
{
    ECS::World* World = nullptr;
    // The build frame of the paving's group (PavingGroup::Anchor): the frame of the point and of the height.
    Mathematics::WorldPosition Anchor{};
    ConformMissTally* Misses = nullptr;
    float32 CeilingY = 0.0f;
    float32 FallbackY = 0.0f;
    Components::SplineConformTarget Target = Components::SplineConformTarget::TerrainOnly;

    float32 operator()(const Vector2& xz) const
    {
        Vector3 hit;
        if (ConformRayDown(*World, Anchor, Vector3(xz.x, CeilingY, xz.y), hit, nullptr, Misses, Target))
            return hit.y + kGroundSurfaceLiftMeters;
        return FallbackY + kGroundSurfaceLiftMeters;
    }
};

// Builds the meshes of region `regionIndex` of group `groupIndex`, in the group's build frame.
void BuildOneRegionMeshes(PavingJobPayload& payload, uint32 groupIndex, uint32 regionIndex,
                          const SG::AreaGround& ground, std::span<const SG::PavedBorderRun> borderRuns)
{
    BuiltPaving& built = payload.Built;
    const PavingPlan& plan = built.Groups[groupIndex].Plan;
    const PavingWorld& paved = built.Paved;
    const PavingGroup& group = paved.Groups[groupIndex];
    const SG::PavedRegion& region = plan.Footprint.Regions[regionIndex];
    const uint32 ownerIndex = group.First + plan.RegionOwners[regionIndex];
    const PavingCandidate& owner = paved.Candidates[ownerIndex];
    const Components::SplinePaving& recipe = owner.Recipe;

    const std::string name = "SplinePaving_" + owner.Entity.ToString() + "_" + std::to_string(regionIndex);
    const std::vector<PavingRoadUV> roads = RegionRoadUVs(plan, regionIndex, paved.Splines, group.RoadRanks);
    std::vector<SG::AreaRing> outlines;
    outlines.reserve(region.Outlines.size());
    for (const uint32 outline : region.Outlines)
        outlines.push_back(plan.Outlines[outline]);
    const std::vector<PavingRoadSeam> seams = RoadSeamsOf(roads, paved.Candidates, recipe);
    const PavingSeamMaterial seamMaterial = built.SeamMaterials[ownerIndex];
    RecordSeamSymmetry(roads, paved.Candidates, owner.Entity, seamMaterial.Symmetry, built.SeamSymmetries);
    PavingLidParts lid;
    {
        GE_CPU_PROFILE_SCOPE("SplinePaving.Rebuild.LidMesh");
        lid = BuildPavingLidMesh(ground, roads, seams, outlines, owner.FrameMatrix, PavingPatternPhase(recipe.Seed),
                                 seamMaterial);
    }

    PavingLidMesh border;
    if (recipe.BorderWidth > 0.0f && !borderRuns.empty())
    {
        const SG::SplineProfile profile = SG::BuildPavedBorderProfile(BorderSettingsFor(recipe));
        const Mathematics::Matrix4x4 toLocal = SplineLayout::InvertPlacerWorld(owner.FrameMatrix);
        for (const SG::PavedBorderRun& run : borderRuns)
            AppendInOwnerSpace(SG::BuildSplineStrip(profile, run.Stations, run.Strip), toLocal, border);
    }

    for (const PavingHardCutSeam& seam : lid.HardCutSeams)
        built.HardCuts.push_back({seam.Road, seam.PartnerRoad.value_or(owner.Entity)});

    PavingOwnerMeshes& meshes = built.MeshesByOwner.GetOrInsert(owner.Entity);
    meshes.Lids.push_back(ToEngineLidMesh(lid.Lid, name + "_Lid"));
    meshes.Borders.push_back(ToEngineMesh(border, name + "_Border"));
    meshes.Bands.push_back(ToEngineLidMesh(lid.Band, name + "_Band"));
    AddCourses(lid, roads, paved.Candidates, recipe, name, meshes.Lids.size() - 1u, meshes.Courses);
}

} // namespace

void PavingJobPayload::ResetMeshOutputs()
{
    Built.MeshesByOwner.Clear();
    Built.SeamSymmetries.Clear();
    Built.HardCuts.clear();
    Built.RoadTrims.Clear();
    Built.Approaches.clear();
    Built.Misses = {};
    for (PavingGroupGround& ground : Grounds)
    {
        ground.PrebuiltGrounds.clear();
        ground.PrebuiltBorderRuns.clear();
    }
}

std::optional<MaterialDocument> PavingMaterialDocumentOf(const Components::MaterialRef& material)
{
    const SharedPtr<const MaterialAsset> asset = MaterialAssetOf(material);
    if (!asset)
        return std::nullopt;
    return asset->GetDocument();
}

PavingSeamMaterial PavingSeamMaterialOf(const Components::MaterialRef& material)
{
    PavingSeamMaterial seamMaterial;
    const SharedPtr<const MaterialAsset> asset = MaterialAssetOf(material);
    if (!asset)
        return seamMaterial;
    const MaterialDocument& document = asset->GetDocument();
    seamMaterial.Symmetry = document.patternSymmetry;
    const auto transform = document.textureTransforms.find("albedoMap");
    if (transform == document.textureTransforms.end())
        return seamMaterial;
    // MaterialDocument stores 2x4 row-major UV transform {m00, m01, offsetX, unused, m10, m11, offsetY, unused}.
    const std::array<float, 8>& rows = transform->second;
    if (rows[1] != 0.0f || rows[4] != 0.0f || rows[0] == 0.0f || rows[5] == 0.0f)
    {
        seamMaterial.Symmetry = MaterialPatternSymmetry::None;
        return seamMaterial;
    }
    seamMaterial.TilesPerUV = Vector2(std::abs(rows[0]), std::abs(rows[5]));
    return seamMaterial;
}

std::vector<PavingSeamMaterial> SnapshotSeamMaterials(std::span<const PavingCandidate> candidates)
{
    std::vector<PavingSeamMaterial> materials;
    materials.reserve(candidates.size());
    for (const PavingCandidate& candidate : candidates)
        materials.push_back(PavingSeamMaterialOf(candidate.Recipe.Material));
    return materials;
}

SG::PavedBorderSettings BorderSettingsFor(const Components::SplinePaving& recipe)
{
    SG::PavedBorderSettings settings;
    settings.Width = recipe.BorderWidth;
    settings.Height = recipe.BorderHeight;
    settings.Corner = recipe.BorderCorner == Components::SplineWallCorner::Round ? SG::SplineCornerStyle::Round
                                                                                 : SG::SplineCornerStyle::Miter;
    return settings;
}

std::span<const PavingCandidate> CandidatesOf(const PavingWorld& pavings, const PavingGroup& group)
{
    return std::span<const PavingCandidate>(pavings.Candidates).subspan(group.First, group.Count);
}

std::span<const PavingSource> SourcesOf(const PavingWorld& pavings, const PavingGroup& group)
{
    return std::span<const PavingSource>(pavings.Sources).subspan(group.First, group.Count);
}

bool PlansNoRegion(const BuiltPaving& built)
{
    return std::all_of(built.Groups.begin(), built.Groups.end(),
                       [](const PavingGroupBuild& group) { return group.Plan.Footprint.Regions.empty(); });
}

bool LandsOnSceneMeshes(const BuiltPaving& built)
{
    return !PlansNoRegion(built) &&
           std::any_of(built.Paved.Candidates.begin(), built.Paved.Candidates.end(), [](const PavingCandidate& candidate)
                       { return candidate.Recipe.ConformTarget == Components::SplineConformTarget::Scene; });
}

std::vector<PavingJunctionStatus> ResolvePavingJunctions(std::span<const PavingCandidate> candidates,
                                                         std::span<const PavingSource> sources, const PavingPlan& plan,
                                                         uint32 sourceIndex,
                                                         std::span<const ResolvedHardCutSeam> hardCuts)
{
    const PavingSource& source = sources[sourceIndex];
    std::vector<PavingJunctionStatus> junctions = candidates[sourceIndex].Junctions;
    for (uint32 junctionIndex = 0; junctionIndex < junctions.size(); ++junctionIndex)
    {
        PavingJunctionStatus& junction = junctions[junctionIndex];
        if (junction.State != PavingJunctionState::Paved)
            continue;
        if (std::find(source.UnpavedRoads.begin(), source.UnpavedRoads.end(), junction.Road) !=
            source.UnpavedRoads.end())
        {
            junction.State = PavingJunctionState::Ignored;
            continue;
        }
        junction.State = PavingJunctionState::TooNarrow;
        for (uint32 armIndex = 0; armIndex < source.ArmJunctions.size(); ++armIndex)
        {
            if (source.ArmJunctions[armIndex] != junctionIndex)
                continue;
            const uint32 footprintArm = plan.SourceArms[sourceIndex][armIndex];
            if (footprintArm == kNoPavedArm)
                continue;
            const uint32 region = plan.Footprint.Arms[footprintArm].Region;
            if (region == SG::kNoPavedRegion)
                continue;
            const uint32 owner = plan.RegionOwners[region];
            junction.State = owner == sourceIndex ? PavingJunctionState::Paved : PavingJunctionState::PavedByOther;
            if (owner != sourceIndex)
                junction.PavedBy = candidates[owner].Entity;
            const ECS::EntityHandle sourceEntity = candidates[sourceIndex].Entity;
            junction.SeamDrawsHardCut =
                std::any_of(hardCuts.begin(), hardCuts.end(), [&junction, sourceEntity](const ResolvedHardCutSeam& seam)
                            { return seam.Joins(junction.Road, sourceEntity); });
            break;
        }
    }
    return junctions;
}

bool PavingHeightsLanded(ECS::World& world, const BuiltPaving& built)
{
    bool landed = true;
    for (uint32 groupIndex = 0; groupIndex < built.Paved.Groups.size(); ++groupIndex)
        landed = PlanHeightsLanded(world, built.Paved, built.Paved.Groups[groupIndex], built.Groups[groupIndex].Plan) &&
                 landed;
    return landed;
}

bool SnapshotPavingGround(ECS::World& world, PavingJobPayload& payload)
{
    const PavingWorld& paved = payload.Built.Paved;
    payload.Grounds.resize(paved.Groups.size());
    // One sample cap for the whole rebuild, as for one world-wide snapshot.
    size_t totalSamples = 0;
    for (uint32 groupIndex = 0; groupIndex < paved.Groups.size(); ++groupIndex)
    {
        if (BuildPlanarGroundSnapshot(world, paved, paved.Groups[groupIndex], payload.Built.Groups[groupIndex].Plan,
                                      totalSamples, payload.Grounds[groupIndex].Snapshot))
            continue;
        for (PavingGroupGround& ground : payload.Grounds)
            ground.Snapshot = {};
        return false;
    }
    return true;
}

void HoldRoads(const PavingRoadTrims& previous, const PavingRoadTrims& next, std::vector<ECS::EntityHandle>& out)
{
    out.clear();
    for (const auto& [road, trims] : previous)
        out.push_back(road);
    for (const auto& [road, trims] : next)
        out.push_back(road);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
}

void HoldCandidateRoads(const PavingRoadTrims& previous, const PavingWorld& pavings,
                        std::vector<ECS::EntityHandle>& out)
{
    out.clear();
    for (const auto& [road, trims] : previous)
        out.push_back(road);
    for (const PavingGroup& group : pavings.Groups)
    {
        for (uint32 i = group.First; i < group.First + group.Count; ++i)
        {
            const PavingSourceReads& reads = pavings.SourceReads[i];
            if (reads.Own)
                AddRoadWithStrip(group.Roads[*reads.Own], out);
            for (const uint32 excluded : reads.Excludes)
                AddRoadWithStrip(group.Roads[excluded], out);
            for (const PavingSourceReads::Arm& arm : reads.Arms)
                AddRoadWithStrip(group.Roads[arm.Road], out);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
}

void RunPavingPlanning(PavingJobPayload& payload)
{
    GE_CPU_PROFILE_SCOPE("SplinePaving.Async.Plan");
    SamplePavingRoads(payload.Built.Paved);
    const PavingWorld& paved = payload.Built.Paved;
    payload.Built.Groups.clear();
    payload.Built.Groups.reserve(paved.Groups.size());
    // Each group plans alone, in its frame.
    for (const PavingGroup& group : paved.Groups)
    {
        if (payload.Cancelled.load(std::memory_order_acquire))
            return;
        PavingGroupBuild& build = payload.Built.Groups.emplace_back();
        build.Plan = PlanPavings(SourcesOf(paved, group));
        build.ArmVerges = ArmVerges(build.Plan, paved.Splines);
    }
}

void RunPavingMeshing(PavingJobPayload& payload)
{
    GE_CPU_PROFILE_SCOPE("SplinePaving.Async.Mesh");
    BuiltPaving& built = payload.Built;
    const PavingWorld& paved = built.Paved;

    for (uint32 groupIndex = 0; groupIndex < paved.Groups.size(); ++groupIndex)
    {
        const PavingGroup& group = paved.Groups[groupIndex];
        const PavingGroupBuild& build = built.Groups[groupIndex];
        const PavingPlan& plan = build.Plan;
        PavingGroupGround& groundOfGroup = payload.Grounds[groupIndex];

        // The group's samplers, by its local owner index, in its build frame.
        std::vector<SG::GroundSampler> snapshotSamplers;
        if (payload.UseGroundSnapshot)
        {
            snapshotSamplers.reserve(group.Count);
            for (const PavingCandidate& candidate : CandidatesOf(paved, group))
            {
                const float32 fallbackY = candidate.FrameMatrix.TransformPoint(Vector3(0.0f, 0.0f, 0.0f)).y;
                snapshotSamplers.push_back(SnapshotGround{&groundOfGroup.Snapshot, &built.Misses,
                                                          &payload.SnapshotIncomplete, group.CeilingY, fallbackY});
            }
        }

        for (uint32 regionIndex = 0; regionIndex < plan.Footprint.Regions.size(); ++regionIndex)
        {
            if (payload.Cancelled.load(std::memory_order_acquire))
                return;
            if (payload.UseGroundSnapshot)
            {
                const SG::PavedRegion& region = plan.Footprint.Regions[regionIndex];
                const uint32 localOwner = plan.RegionOwners[regionIndex];
                const Components::SplinePaving& recipe = paved.Candidates[group.First + localOwner].Recipe;
                const SG::GroundSampler& groundAt = snapshotSamplers[localOwner];
                SG::AreaGround ground;
                {
                    GE_CPU_PROFILE_SCOPE("SplinePaving.Rebuild.AreaGround");
                    ground = SG::BuildAreaGround(region.Pieces, SG::AreaGroundSettings{}, groundAt);
                }
                if (payload.Cancelled.load(std::memory_order_acquire) || payload.SnapshotIncomplete)
                    return;
                std::vector<SG::PavedBorderRun> borderRuns;
                if (recipe.BorderWidth > 0.0f)
                    borderRuns =
                        SG::BuildPavedBorder(region.Runs, BorderSettingsFor(recipe), groundAt, build.ArmVerges);
                if (payload.Cancelled.load(std::memory_order_acquire) || payload.SnapshotIncomplete)
                    return;
                BuildOneRegionMeshes(payload, groupIndex, regionIndex, ground, borderRuns);
            }
            else
            {
                BuildOneRegionMeshes(payload, groupIndex, regionIndex, groundOfGroup.PrebuiltGrounds[regionIndex],
                                     groundOfGroup.PrebuiltBorderRuns[regionIndex]);
            }
        }

        if (payload.UseGroundSnapshot && !payload.Cancelled.load(std::memory_order_acquire) &&
            !payload.SnapshotIncomplete)
        {
            AppendRoadTrims(RoadTrimsOf(plan, snapshotSamplers, CandidatesOf(paved, group), group.Anchor),
                            built.RoadTrims);
            if (payload.SnapshotIncomplete)
                return;
            for (PavingApproach& approach : ApproachesOf(plan, snapshotSamplers, CandidatesOf(paved, group),
                                                         SourcesOf(paved, group), group.Anchor))
                built.Approaches.push_back(std::move(approach));
        }
    }
}

bool PreparePavingLiveGround(ECS::World& world, PavingJobPayload& payload, ConformHold& hold,
                             const PavingRoadTrims& previousTrims, std::vector<ECS::EntityHandle>& heldRoads)
{
    BuiltPaving& built = payload.Built;
    const PavingWorld& paved = built.Paved;

    payload.Grounds.resize(paved.Groups.size());
    PavingRoadTrims trims;
    std::vector<PavingApproach> approaches;
    for (uint32 groupIndex = 0; groupIndex < paved.Groups.size(); ++groupIndex)
    {
        const PavingGroup& group = paved.Groups[groupIndex];
        const PavingGroupBuild& build = built.Groups[groupIndex];
        const PavingPlan& plan = build.Plan;
        PavingGroupGround& groundOfGroup = payload.Grounds[groupIndex];

        // The ground under each paving of the group, by its local index, in the group's frame.
        std::vector<SG::GroundSampler> groundUnder;
        groundUnder.reserve(group.Count);
        for (const PavingCandidate& candidate : CandidatesOf(paved, group))
        {
            const float32 fallbackY = candidate.FrameMatrix.TransformPoint(Vector3(0.0f, 0.0f, 0.0f)).y;
            groundUnder.push_back(LiftedGround{&world, group.Anchor, &built.Misses, group.CeilingY, fallbackY,
                                               candidate.Recipe.ConformTarget});
        }

        groundOfGroup.PrebuiltGrounds.resize(plan.Footprint.Regions.size());
        groundOfGroup.PrebuiltBorderRuns.resize(plan.Footprint.Regions.size());
        for (uint32 regionIndex = 0; regionIndex < plan.Footprint.Regions.size(); ++regionIndex)
        {
            const SG::PavedRegion& region = plan.Footprint.Regions[regionIndex];
            const uint32 localOwner = plan.RegionOwners[regionIndex];
            const Components::SplinePaving& recipe = paved.Candidates[group.First + localOwner].Recipe;
            const SG::GroundSampler& groundAt = groundUnder[localOwner];
            {
                GE_CPU_PROFILE_SCOPE("SplinePaving.Rebuild.AreaGround");
                groundOfGroup.PrebuiltGrounds[regionIndex] =
                    SG::BuildAreaGround(region.Pieces, SG::AreaGroundSettings{}, groundAt);
            }
            if (recipe.BorderWidth > 0.0f)
            {
                groundOfGroup.PrebuiltBorderRuns[regionIndex] =
                    SG::BuildPavedBorder(region.Runs, BorderSettingsFor(recipe), groundAt, build.ArmVerges);
            }
        }
        AppendRoadTrims(RoadTrimsOf(plan, groundUnder, CandidatesOf(paved, group), group.Anchor), trims);
        for (PavingApproach& approach :
             ApproachesOf(plan, groundUnder, CandidatesOf(paved, group), SourcesOf(paved, group), group.Anchor))
            approaches.push_back(std::move(approach));
    }
    if (HoldForPendingBvh(built.Misses, paved.Candidates.front().Entity, hold))
    {
        HoldRoads(previousTrims, trims, heldRoads);
        return false;
    }
    built.RoadTrims = std::move(trims);
    built.Approaches = std::move(approaches);
    return true;
}

} // namespace GameEngine::SplineRecipes
