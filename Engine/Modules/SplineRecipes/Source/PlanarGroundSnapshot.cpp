#include "PlanarGroundSnapshot.h"

#include "Components/Terrain/Terrain.h"
#include "Components/Transform.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "SplineRecipes/Paving/PavingPlan.h"
#include "SplineRecipes/Paving/PavingSources.h"
#include "SplineSurfaceConformInternal.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "TerrainECS/TerrainService.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <span>
#include <vector>

namespace GameEngine::SplineRecipes
{
namespace
{

namespace SG = GameEngine::SplineGeometry;
using Mathematics::AABB;
using Mathematics::Rect;
using Mathematics::Vector2;
using Mathematics::Vector3;

// Cap copied lattice samples per rebuild (~1 MB) so an ultra-fine terrain falls back to live rays.
constexpr size_t kMaxPlanarSnapshotSamples = 262144u;
constexpr float32 kRegionGroundPaddingMeters = 4.0f;
constexpr float32 kBorderMiterPaddingScale = 6.0f;
constexpr float32 kClippedFootprintEdgeEpsilon = 1.0e-4f;

bool RectContains(const Rect& rect, const Vector2& point)
{
    return point.x >= rect.X && point.x <= rect.Right() && point.y >= rect.Y && point.y <= rect.Bottom();
}

void ExpandPlanarBox(AABB& box, const Vector2& point)
{
    box.Expand(Vector3(point.x, 0.0f, point.y));
}

// Collects one padded XZ box per region of `group`'s plan, in the group's frame, covering its lid, border runs,
// open stops and approach arms.
std::vector<AABB> CollectPlanGroundBoxes(const PavingWorld& paved, const PavingGroup& group, const PavingPlan& plan)
{
    std::vector<AABB> boxes(plan.Footprint.Regions.size(), AABB::Empty());
    for (uint32 regionIndex = 0; regionIndex < plan.Footprint.Regions.size(); ++regionIndex)
    {
        const SG::PavedRegion& region = plan.Footprint.Regions[regionIndex];
        AABB& box = boxes[regionIndex];
        for (const SG::AreaPiece& piece : region.Pieces)
        {
            for (const Vector2& point : piece.Outer)
                ExpandPlanarBox(box, point);
            for (const SG::AreaRing& hole : piece.Holes)
            {
                for (const Vector2& point : hole)
                    ExpandPlanarBox(box, point);
            }
        }
        for (const SG::PavedBoundaryRun& run : region.Runs)
        {
            for (const Vector2& point : run.Points)
                ExpandPlanarBox(box, point);
        }
    }
    for (uint32 armIndex = 0; armIndex < plan.Footprint.Arms.size(); ++armIndex)
    {
        const SG::PavedArmStop& stop = plan.Footprint.Arms[armIndex];
        if (stop.Region == SG::kNoPavedRegion || stop.Region >= boxes.size())
            continue;
        AABB& box = boxes[stop.Region];
        if (stop.Open)
        {
            ExpandPlanarBox(box, stop.OpenLeft);
            ExpandPlanarBox(box, stop.OpenRight);
        }
        if (!plan.Footprint.Regions[stop.Region].Outlines.empty())
        {
            ExpandPlanarBox(box, plan.Arms[armIndex].Node);
            for (const SG::PavedArmStation& station : plan.Arms[armIndex].Stations)
                ExpandPlanarBox(box, station.Position);
        }
    }
    for (uint32 regionIndex = 0; regionIndex < boxes.size(); ++regionIndex)
    {
        const float32 borderWidth = paved.Candidates[group.First + plan.RegionOwners[regionIndex]].Recipe.BorderWidth;
        const float32 margin =
            std::max(kRegionGroundPaddingMeters, borderWidth * kBorderMiterPaddingScale + kRegionGroundPaddingMeters);
        boxes[regionIndex].Inflate(Vector3(margin, 0.0f, margin));
    }
    return boxes;
}

// Fetches the level-0 pages under `overlap`, a rectangle in the frame of `anchor`.
void FetchPagesForOverlap(TerrainECS::TerrainService& terrainService, const Components::Terrain& terrain,
                          const Mathematics::WorldPosition& anchor, const Rect& overlap, float32 spacingX,
                          float32 spacingZ)
{
    const float32 stepX = std::max(spacingX, static_cast<float32>(PageStreaming::kPageOwnedSamples) * spacingX);
    const float32 stepZ = std::max(spacingZ, static_cast<float32>(PageStreaming::kPageOwnedSamples) * spacingZ);
    const float32 maxX = overlap.Right();
    const float32 maxZ = overlap.Bottom();
    for (float32 worldZ = overlap.Y;; worldZ += stepZ)
    {
        const float32 sampleZ = std::min(worldZ, maxZ);
        for (float32 worldX = overlap.X;; worldX += stepX)
        {
            const float32 sampleX = std::min(worldX, maxX);
            terrainService.FetchFinestHeightPage(terrain, anchor + Vector3(sampleX, 0.0f, sampleZ));
            if (sampleX >= maxX)
                break;
        }
        if (sampleZ >= maxZ)
            break;
    }
}

// A world height in the frame whose anchor height is `anchorY`. An anchor at height 0 keeps the 32-bit value.
float32 FrameHeight(float32 worldHeight, float64 anchorY)
{
    return anchorY == 0.0 ? worldHeight : static_cast<float32>(static_cast<float64>(worldHeight) - anchorY);
}

// One lattice axis in a group's frame. On an axis whose anchor is 0 the corner and the steps are the terrain's
// 32-bit values, as a 32-bit world reader computes them; else the exact corner minus the anchor in double.
struct LatticeAxis
{
    float32 Corner32 = 0.0f;
    float64 CornerExact = 0.0;
    float64 Anchor = 0.0;
    float32 Spacing = 1.0f;

    // The frame coordinate of lattice sample `index`.
    float32 At(uint32 index) const
    {
        if (Anchor == 0.0)
            return Corner32 + static_cast<float32>(index) * Spacing;
        return static_cast<float32>(CornerExact + static_cast<float64>(index) * Spacing - Anchor);
    }

    // The lattice coordinate, in samples, of frame coordinate `frame`.
    float64 IndexOf(float32 frame) const
    {
        if (Anchor == 0.0)
            return static_cast<float64>((frame - Corner32) / Spacing);
        return (static_cast<float64>(frame) + Anchor - CornerExact) / Spacing;
    }
};

void FillPatchFromWholeMap(const TerrainECS::SurfaceHeightQuery& surface, uint32 indexMinX, uint32 indexMinZ,
                           float64 anchorY, PlanarGroundPatch& patch)
{
    const Terrain::HeightfieldData& heightfield = surface.WholeMap()->Heightfield;
    const float32 originY = surface.OriginY();
    const float32 heightScale = surface.HeightScale();
    for (uint32 localZ = 0; localZ < patch.CountZ; ++localZ)
    {
        const size_t rowOffset = static_cast<size_t>(localZ) * patch.CountX;
        const uint32 latticeZ = indexMinZ + localZ;
        for (uint32 localX = 0; localX < patch.CountX; ++localX)
            patch.Heights[rowOffset + localX] =
                FrameHeight(originY + heightfield.GetSample(indexMinX + localX, latticeZ) * heightScale, anchorY);
    }
}

void FillSubRectBySampling(const TerrainECS::SurfaceHeightQuery& surface, const Mathematics::WorldPosition& anchor,
                           uint32 indexMinX, uint32 indexMinZ, uint32 subMinX, uint32 subMaxX, uint32 subMinZ,
                           uint32 subMaxZ, PlanarGroundPatch& patch)
{
    const float32 maxX = patch.Footprint.Right();
    const float32 maxZ = patch.Footprint.Bottom();
    for (uint32 latticeZ = subMinZ; latticeZ <= subMaxZ; ++latticeZ)
    {
        const uint32 localZ = latticeZ - indexMinZ;
        const float32 worldZ = std::min(patch.OriginZ + static_cast<float32>(localZ) * patch.SpacingZ, maxZ);
        const size_t rowOffset = static_cast<size_t>(localZ) * patch.CountX;
        for (uint32 latticeX = subMinX; latticeX <= subMaxX; ++latticeX)
        {
            const uint32 localX = latticeX - indexMinX;
            const float32 worldX = std::min(patch.OriginX + static_cast<float32>(localX) * patch.SpacingX, maxX);
            TerrainECS::SurfaceHeightSample sample;
            if (surface.SampleHeight(anchor + Vector3(worldX, 0.0f, worldZ),
                                     TerrainECS::SurfaceHeightPolicy::AcceptCoarse, sample))
            {
                patch.Heights[rowOffset + localX] = FrameHeight(sample.Height, anchor.Y);
                patch.Coarse[rowOffset + localX] = sample.Detail == TerrainECS::SurfaceHeightDetail::Coarse ? 1u : 0u;
            }
        }
    }
}

void FillPatchFromPages(const TerrainECS::SurfaceHeightQuery& surface, const Mathematics::WorldPosition& anchor,
                        uint32 indexMinX, uint32 indexMaxX, uint32 indexMinZ, uint32 indexMaxZ,
                        std::vector<float32>& pageScratch, PlanarGroundPatch& patch)
{
    constexpr uint32 kOwned = PageStreaming::kPageOwnedSamples;
    constexpr uint32 kGrid = TerrainECS::kFinestPageGridSamples;
    const float32 originY = surface.OriginY();
    const float32 heightScale = surface.HeightScale();
    const uint32 pageMinX = indexMinX / kOwned;
    const uint32 pageMaxX = indexMaxX / kOwned;
    const uint32 pageMinZ = indexMinZ / kOwned;
    const uint32 pageMaxZ = indexMaxZ / kOwned;
    pageScratch.resize(static_cast<size_t>(kGrid) * kGrid);

    for (uint32 pageZ = pageMinZ; pageZ <= pageMaxZ; ++pageZ)
    {
        const uint32 pageStartZ = pageZ * kOwned;
        const uint32 subMinZ = std::max(indexMinZ, pageStartZ);
        const uint32 subMaxZ = std::min(indexMaxZ, pageStartZ + kOwned);
        for (uint32 pageX = pageMinX; pageX <= pageMaxX; ++pageX)
        {
            const uint32 pageStartX = pageX * kOwned;
            const uint32 subMinX = std::max(indexMinX, pageStartX);
            const uint32 subMaxX = std::min(indexMaxX, pageStartX + kOwned);
            if (!surface.FillFinestPage(pageX, pageZ, pageScratch))
            {
                FillSubRectBySampling(surface, anchor, indexMinX, indexMinZ, subMinX, subMaxX, subMinZ, subMaxZ, patch);
                continue;
            }
            for (uint32 latticeZ = subMinZ; latticeZ <= subMaxZ; ++latticeZ)
            {
                const size_t dstRow = static_cast<size_t>(latticeZ - indexMinZ) * patch.CountX;
                const size_t srcRow = static_cast<size_t>(latticeZ - pageStartZ) * kGrid;
                for (uint32 latticeX = subMinX; latticeX <= subMaxX; ++latticeX)
                {
                    const float32 normalized = pageScratch[srcRow + (latticeX - pageStartX)];
                    patch.Heights[dstRow + (latticeX - indexMinX)] =
                        FrameHeight(originY + normalized * heightScale, anchor.Y);
                }
            }
        }
    }
}

bool TrySamplePatch(const PlanarGroundPatch& patch, const Vector2& xz, float32& outHeight, bool& outCoarse)
{
    if (patch.CountX == 0u || patch.CountZ == 0u)
        return false;
    const float32 gridX = (xz.x - patch.OriginX) / patch.SpacingX;
    const float32 gridZ = (xz.y - patch.OriginZ) / patch.SpacingZ;
    const float32 maxGridX = static_cast<float32>(patch.CountX - 1u);
    const float32 maxGridZ = static_cast<float32>(patch.CountZ - 1u);
    if (gridX < -kClippedFootprintEdgeEpsilon || gridZ < -kClippedFootprintEdgeEpsilon ||
        gridX > maxGridX + kClippedFootprintEdgeEpsilon || gridZ > maxGridZ + kClippedFootprintEdgeEpsilon)
        return false;

    const float32 clampedX = std::clamp(gridX, 0.0f, maxGridX);
    const float32 clampedZ = std::clamp(gridZ, 0.0f, maxGridZ);
    const uint32 x0 = std::min(static_cast<uint32>(std::floor(clampedX)), patch.CountX - 1u);
    const uint32 z0 = std::min(static_cast<uint32>(std::floor(clampedZ)), patch.CountZ - 1u);
    const uint32 x1 = std::min(x0 + 1u, patch.CountX - 1u);
    const uint32 z1 = std::min(z0 + 1u, patch.CountZ - 1u);
    const float32 fractionX = clampedX - static_cast<float32>(x0);
    const float32 fractionZ = clampedZ - static_cast<float32>(z0);
    const size_t row0 = static_cast<size_t>(z0) * patch.CountX;
    const size_t row1 = static_cast<size_t>(z1) * patch.CountX;
    const float32 h00 = patch.Heights[row0 + x0];
    const float32 h10 = patch.Heights[row0 + x1];
    const float32 h01 = patch.Heights[row1 + x0];
    const float32 h11 = patch.Heights[row1 + x1];
    if (std::isnan(h00) || std::isnan(h10) || std::isnan(h01) || std::isnan(h11))
    {
        outHeight = std::numeric_limits<float32>::quiet_NaN();
        outCoarse = false;
        return true;
    }
    const float32 bottom = Math::Lerp(h00, h10, fractionX);
    const float32 top = Math::Lerp(h01, h11, fractionX);
    outHeight = Math::Lerp(bottom, top, fractionZ);
    outCoarse = (patch.Coarse[row0 + x0] | patch.Coarse[row0 + x1] | patch.Coarse[row1 + x0] | patch.Coarse[row1 + x1]) != 0u;
    return true;
}

bool CopyTerrainPatches(TerrainECS::TerrainService& terrainService, const Components::Terrain& terrain,
                        const Components::WorldTransform& worldTransform, const Mathematics::WorldPosition& anchor,
                        std::span<const AABB> boxes,
                        std::vector<float32>& pageScratch, size_t& totalSamples, PlanarGroundSnapshot& outSnapshot)
{
    if (terrain.Domain == Components::TerrainDomain::Spherical)
        return false;
    TerrainECS::SurfaceHeightQuery surface = terrainService.SurfaceQuery(terrain, worldTransform);
    if (!surface.IsValid())
        return true;
    const float32 spacingX = surface.LatticeSpacingX();
    const float32 spacingZ = surface.LatticeSpacingZ();
    const uint32 samplesX = surface.LatticeSamplesX();
    const uint32 samplesZ = surface.LatticeSamplesZ();
    if (!(spacingX > 0.0f) || !(spacingZ > 0.0f) || samplesX < 2u || samplesZ < 2u)
        return false;
    // The footprint in the group's frame: on an axis whose anchor is 0, the terrain's 32-bit corner (Footprint()).
    const TerrainECS::TerrainCorner& corner = surface.Corner();
    const Rect footprint{corner.FrameX(anchor), corner.FrameZ(anchor), surface.FootprintSizeX(),
                         surface.FootprintSizeZ()};
    const LatticeAxis axisX{footprint.X, corner.ExactX(), anchor.X, spacingX};
    const LatticeAxis axisZ{footprint.Y, corner.ExactZ(), anchor.Z, spacingZ};
    const uint32 terrainIndex = static_cast<uint32>(outSnapshot.TerrainFootprints.size());
    outSnapshot.TerrainFootprints.push_back(footprint);

    for (const AABB& box : boxes)
    {
        if (box.IsEmpty())
            continue;
        const Rect boxRect = Rect::FromEdges(box.min.x, box.min.z, box.max.x, box.max.z);
        const Rect overlap = footprint.Intersection(boxRect);
        if (overlap.Width < 0.0f || overlap.Height < 0.0f)
            continue;

        const uint32 indexMinX = static_cast<uint32>(
            std::clamp<int64>(static_cast<int64>(std::floor(axisX.IndexOf(overlap.X))), 0,
                              static_cast<int64>(samplesX - 1u)));
        const uint32 indexMaxX = static_cast<uint32>(
            std::clamp<int64>(static_cast<int64>(std::ceil(axisX.IndexOf(overlap.Right()))), 0,
                              static_cast<int64>(samplesX - 1u)));
        const uint32 indexMinZ = static_cast<uint32>(
            std::clamp<int64>(static_cast<int64>(std::floor(axisZ.IndexOf(overlap.Y))), 0,
                              static_cast<int64>(samplesZ - 1u)));
        const uint32 indexMaxZ = static_cast<uint32>(
            std::clamp<int64>(static_cast<int64>(std::ceil(axisZ.IndexOf(overlap.Bottom()))), 0,
                              static_cast<int64>(samplesZ - 1u)));

        if (axisX.At(indexMaxX) > footprint.Right() + kClippedFootprintEdgeEpsilon ||
            axisZ.At(indexMaxZ) > footprint.Bottom() + kClippedFootprintEdgeEpsilon)
            return false;

        const uint32 countX = indexMaxX - indexMinX + 1u;
        const uint32 countZ = indexMaxZ - indexMinZ + 1u;
        const size_t patchSamples = static_cast<size_t>(countX) * static_cast<size_t>(countZ);
        if (patchSamples == 0u || totalSamples + patchSamples > kMaxPlanarSnapshotSamples)
            return false;
        totalSamples += patchSamples;

        if (surface.HasPageSource())
        {
            FetchPagesForOverlap(terrainService, terrain, anchor, overlap, spacingX, spacingZ);
            surface = terrainService.SurfaceQuery(terrain, worldTransform);
            if (!surface.IsValid())
                continue;
        }

        PlanarGroundPatch patch;
        patch.TerrainIndex = terrainIndex;
        patch.OriginX = axisX.At(indexMinX);
        patch.OriginZ = axisZ.At(indexMinZ);
        patch.SpacingX = spacingX;
        patch.SpacingZ = spacingZ;
        patch.Footprint = footprint;
        patch.CountX = countX;
        patch.CountZ = countZ;
        patch.Heights.assign(patchSamples, std::numeric_limits<float32>::quiet_NaN());
        patch.Coarse.assign(patchSamples, 0u);

        if (surface.WholeMap())
            FillPatchFromWholeMap(surface, indexMinX, indexMinZ, anchor.Y, patch);
        else if (surface.HasPageSource())
            FillPatchFromPages(surface, anchor, indexMinX, indexMaxX, indexMinZ, indexMaxZ, pageScratch, patch);
        else
            FillSubRectBySampling(surface, anchor, indexMinX, indexMinZ, indexMinX, indexMaxX, indexMinZ, indexMaxZ,
                                  patch);

        outSnapshot.Patches.push_back(std::move(patch));
    }
    return true;
}

} // namespace

float32 PlanarGroundSnapshot::Sample(const Vector2& xz, float32 ceilingY, float32 fallbackY, ConformMissTally& misses,
                                     bool& outIncomplete) const
{
    const float32 rayOriginY = ceilingY + kConformRayLift;
    const float32 rayMinY = rayOriginY - kConformRayMaxDistance;
    bool hit = false;
    float32 bestDistance = kConformRayMaxDistance;
    float32 bestY = fallbackY;
    bool bestCoarse = false;

    for (uint32 terrainIndex = 0; terrainIndex < TerrainFootprints.size(); ++terrainIndex)
    {
        if (!RectContains(TerrainFootprints[terrainIndex], xz))
            continue;
        bool coveredByPatch = false;
        for (const PlanarGroundPatch& patch : Patches)
        {
            if (patch.TerrainIndex != terrainIndex)
                continue;
            float32 heightY = 0.0f;
            bool coarse = false;
            if (!TrySamplePatch(patch, xz, heightY, coarse))
                continue;
            coveredByPatch = true;
            if (std::isnan(heightY) || heightY > rayOriginY || heightY < rayMinY)
                break;
            const float32 distance = rayOriginY - heightY;
            if (distance < bestDistance)
            {
                bestDistance = distance;
                bestY = heightY;
                bestCoarse = coarse;
                hit = true;
            }
            break;
        }
        if (!coveredByPatch)
            outIncomplete = true;
    }

    misses.Record(hit, false, Vector3(xz.x, ceilingY, xz.y));
    if (hit && bestCoarse)
        ++misses.CoarseHeights;
    return (hit ? bestY : fallbackY) + kGroundSurfaceLiftMeters;
}

bool BuildPlanarGroundSnapshot(ECS::World& world, const PavingWorld& paved, const PavingGroup& group,
                               const PavingPlan& plan, size_t& totalSamples, PlanarGroundSnapshot& outSnapshot)
{
    outSnapshot.TerrainFootprints.clear();
    outSnapshot.Patches.clear();
    const std::span<const PavingCandidate> candidates =
        std::span<const PavingCandidate>(paved.Candidates).subspan(group.First, group.Count);
    for (const PavingCandidate& candidate : candidates)
    {
        if (candidate.Recipe.ConformTarget != Components::SplineConformTarget::TerrainOnly)
            return false;
    }
    auto* terrainService = TerrainECS::TerrainService::TryGet();
    if (!terrainService)
        return true;

    const std::vector<AABB> boxes = CollectPlanGroundBoxes(paved, group, plan);
    const Mathematics::WorldPosition anchor = group.Anchor;
    std::vector<float32> pageScratch;
    bool snapshotOk = true;

    world.Query<ECS::Read<Components::Terrain>, ECS::Read<Components::WorldTransform>>().Each(
        [terrainService, &anchor, &boxes, &pageScratch, &outSnapshot, &snapshotOk, &totalSamples](
            ECS::EntityHandle, const Components::Terrain& terrain, const Components::WorldTransform& worldTransform)
        {
            if (snapshotOk)
                snapshotOk = CopyTerrainPatches(*terrainService, terrain, worldTransform, anchor, boxes, pageScratch,
                                                totalSamples, outSnapshot);
        });

    if (!snapshotOk)
    {
        outSnapshot.TerrainFootprints.clear();
        outSnapshot.Patches.clear();
    }
    return snapshotOk;
}

} // namespace GameEngine::SplineRecipes
