#include "OceanRingMesh.h"

#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Common/Frustum.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace GameEngine::Ocean
{

namespace
{

// Concentric patch topology adapted from Wave Harmonic's Crest OceanBuilder
// (MIT, Copyright (c) 2019 Wave Harmonic and contributors; see Ocean/NOTICE).
// Fat/slim patch borders weld adjacent resolutions without cracks.
enum class PatchType : uint8
{
    Interior,
    Fat,
    FatX,
    FatXSlimZ,
    FatXOuter,
    FatXZ,
    FatXZOuter,
    SlimX,
    SlimXZ,
    SlimXFatZ,
};

struct PatchPlacement
{
    float32 X = 0.0f;
    float32 Z = 0.0f;
    PatchType Type = PatchType::Interior;
};

struct PatchSkirts
{
    int32 XMinus = 0;
    int32 XPlus = 0;
    int32 ZMinus = 0;
    int32 ZPlus = 0;
};

constexpr uint32 kGeometryLodCount = static_cast<uint32>(OceanRingIndexCounts{}.size());
// GE_OCEAN_RING_MIN_ROOT_SCALE and GE_OCEAN_RING_OCTAVE_BIAS of ocean_ring_layout.glsl.
constexpr float32 kRingMinRootScale = 20.0f;
constexpr float32 kRingOctaveBias = 1.0e-4f;
// The minimum cells per tile and the coarse cell (twice the snap width) of ocean_ring_layout.glsl.
constexpr float32 kRingMinCellsPerTile = 8.0f;
constexpr float32 kRingCoarseCellsPerGridCell = 4.0f;
constexpr float32 kHorizonSkirtMultiplier = 4.0f;

bool IsSidePatch(PatchType type)
{
    return type == PatchType::FatX || type == PatchType::FatXOuter ||
           type == PatchType::SlimX || type == PatchType::SlimXFatZ;
}

bool IsCornerPatch(PatchType type)
{
    return type == PatchType::FatXZ || type == PatchType::SlimXZ ||
           type == PatchType::FatXSlimZ || type == PatchType::FatXZOuter;
}

// Patch variants put their skirt on local +X (and, for corners, +Z). Rotates
// the point toward this tile's side or corner of the ring; .x is X, .y is Z.
Mathematics::Vector2 RotateOutward(float32 x, float32 z, const PatchPlacement& placement)
{
    int quarterTurns = 0;
    if (IsSidePatch(placement.Type))
    {
        if (std::abs(placement.Z) >= std::abs(placement.X))
            quarterTurns = placement.Z > 0.0f ? 3 : 1;
        else if (placement.X < 0.0f)
            quarterTurns = 2;
    }
    else if (IsCornerPatch(placement.Type))
    {
        if (placement.X < 0.0f && placement.Z > 0.0f)
            quarterTurns = 3;
        else if (placement.X < 0.0f && placement.Z < 0.0f)
            quarterTurns = 2;
        else if (placement.X > 0.0f && placement.Z < 0.0f)
            quarterTurns = 1;
    }

    switch (quarterTurns)
    {
    case 1: return Mathematics::Vector2(z, -x);
    case 2: return Mathematics::Vector2(-x, -z);
    case 3: return Mathematics::Vector2(-z, x);
    default: return Mathematics::Vector2(x, z);
    }
}

PatchSkirts ResolvePatchSkirts(PatchType type)
{
    PatchSkirts skirts;
    switch (type)
    {
    case PatchType::Fat:
        skirts.XMinus = skirts.XPlus = skirts.ZMinus = skirts.ZPlus = 1;
        break;
    case PatchType::FatX:
    case PatchType::FatXOuter:
        skirts.XPlus = 1;
        break;
    case PatchType::FatXZ:
    case PatchType::FatXZOuter:
        skirts.XPlus = skirts.ZPlus = 1;
        break;
    case PatchType::FatXSlimZ:
        skirts.XPlus = 1;
        skirts.ZPlus = -1;
        break;
    case PatchType::SlimX:
        skirts.XPlus = -1;
        break;
    case PatchType::SlimXZ:
        skirts.XPlus = skirts.ZPlus = -1;
        break;
    case PatchType::SlimXFatZ:
        skirts.XPlus = -1;
        skirts.ZPlus = 1;
        break;
    default:
        break;
    }
    return skirts;
}

void AppendPatch(OceanRingMesh& mesh, const PatchPlacement& placement, uint32 lodIndex,
                 uint32 cellsPerTile)
{
    const PatchSkirts skirts = ResolvePatchSkirts(placement.Type);
    const uint32 vertsX = static_cast<uint32>(
        static_cast<int32>(cellsPerTile + 1u) + skirts.XMinus + skirts.XPlus);
    const uint32 vertsZ = static_cast<uint32>(
        static_cast<int32>(cellsPerTile + 1u) + skirts.ZMinus + skirts.ZPlus);
    const float32 cell = 1.0f / static_cast<float32>(cellsPerTile);
    const float32 startX = -0.5f - static_cast<float32>(skirts.XMinus) * cell;
    const float32 endX = 0.5f + static_cast<float32>(skirts.XPlus) * cell;
    const float32 startZ = -0.5f - static_cast<float32>(skirts.ZMinus) * cell;
    const float32 endZ = 0.5f + static_cast<float32>(skirts.ZPlus) * cell;
    const float32 lodScale = static_cast<float32>(1u << lodIndex);
    const uint32 vertexBase = static_cast<uint32>(mesh.Vertices.size());
    const bool outerX = placement.Type == PatchType::FatXOuter ||
                        placement.Type == PatchType::FatXZOuter;

    for (uint32 z = 0; z < vertsZ; ++z)
    {
        float32 localZ = Math::Lerp(startZ, endZ,
                                    static_cast<float32>(z) / static_cast<float32>(vertsZ - 1u));
        const bool horizonZ = placement.Type == PatchType::FatXZOuter && z == vertsZ - 1u;
        if (horizonZ)
            localZ *= kHorizonSkirtMultiplier;

        for (uint32 x = 0; x < vertsX; ++x)
        {
            float32 localX = Math::Lerp(startX, endX,
                                        static_cast<float32>(x) / static_cast<float32>(vertsX - 1u));
            const bool horizonX = outerX && x == vertsX - 1u;
            if (horizonX)
                localX *= kHorizonSkirtMultiplier;

            const Mathematics::Vector2 rotated = RotateOutward(localX, localZ, placement);
            mesh.Vertices.emplace_back((placement.X + rotated.x) * lodScale,
                                       (placement.Z + rotated.y) * lodScale,
                                       static_cast<float32>(lodIndex),
                                       horizonX || horizonZ ? kHorizonSkirtMultiplier : 1.0f);
        }
    }

    for (uint32 z = 0; z + 1u < vertsZ; ++z)
    {
        for (uint32 x = 0; x + 1u < vertsX; ++x)
        {
            const uint32 tl = vertexBase + z * vertsX + x;
            const uint32 tr = tl + 1u;
            const uint32 bl = vertexBase + (z + 1u) * vertsX + x;
            const uint32 br = bl + 1u;
            if (((x ^ z) & 1u) == 0u)
                mesh.Indices.insert(mesh.Indices.end(), {tl, bl, br, tl, br, tr});
            else
                mesh.Indices.insert(mesh.Indices.end(), {tl, bl, tr, tr, bl, br});
        }
    }
}

void AppendLod(OceanRingMesh& mesh, uint32 lod, uint32 cellsPerTile)
{
    const bool outermost = lod + 1u == kGeometryLodCount;
    const PatchType leadSide = outermost ? PatchType::FatXOuter : PatchType::SlimX;
    const PatchType trailSide = outermost ? PatchType::FatXOuter : PatchType::FatX;
    const PatchType leadCorner = outermost ? PatchType::FatXZOuter : PatchType::SlimXZ;
    const PatchType trailCorner = outermost ? PatchType::FatXZOuter : PatchType::FatXZ;
    const PatchType topLeftCorner = outermost ? PatchType::FatXZOuter : PatchType::SlimXFatZ;
    const PatchType bottomRightCorner = outermost ? PatchType::FatXZOuter : PatchType::FatXSlimZ;

    // LOD 0 is the full 4 x 4 square; every coarser LOD drops its 2 x 2 center.
    const PatchPlacement placements[] = {
        {-1.5f,  1.5f, topLeftCorner}, {-0.5f,  1.5f, leadSide},
        { 0.5f,  1.5f, leadSide},      { 1.5f,  1.5f, leadCorner},
        {-1.5f,  0.5f, trailSide},     {-0.5f,  0.5f, PatchType::Interior},
        { 0.5f,  0.5f, PatchType::Interior}, {1.5f, 0.5f, leadSide},
        {-1.5f, -0.5f, trailSide},     {-0.5f, -0.5f, PatchType::Interior},
        { 0.5f, -0.5f, PatchType::Interior}, {1.5f, -0.5f, leadSide},
        {-1.5f, -1.5f, trailCorner},   {-0.5f, -1.5f, trailSide},
        { 0.5f, -1.5f, trailSide},     { 1.5f, -1.5f, bottomRightCorner},
    };
    for (const PatchPlacement& placement : placements)
    {
        if (lod > 0u && placement.Type == PatchType::Interior)
            continue;
        AppendPatch(mesh, placement, lod, cellsPerTile);
    }
}

} // namespace

uint32 OceanRingIndexCount(const OceanRingIndexCounts& counts, const OceanParamsGPU& params,
                           const Rendering::CameraData& camera)
{
    // Only the FFT path clamps both axes. A dynamic horizontal slope is unbounded.
    const bool dynamic = params.DynamicWavesAvailable != 0u;
    if (params.FFTCascadeCount == 0u || camera.ShadowPass.w < 0.0f ||
        (dynamic && (params.DynWavesHorizontalDisplacement != 0.0f || !(params.DynWavesDisplacementClamp >= 0.0f))) ||
        !(params.MaxHorizontalDisplacement >= 0.0f && params.MaxVerticalDisplacement >= 0.0f))
        return counts.back();

    // The adapter projects sector-relative XZ and rebases the displaced world Y.
    // Allow for rounding the two additions to sea level before the sector subtraction.
    const float32 originY = static_cast<float32>(camera.renderOriginSector[1]) *
                            static_cast<float32>(Mathematics::kWorldSectorSize);
    const float32 sea = params.SeaLevel - originY;
    const float32 vertical = params.MaxVerticalDisplacement + (dynamic ? params.DynWavesDisplacementClamp : 0.0f);
    const float32 pad = 1.0f + 8.0f * std::numeric_limits<float32>::epsilon() * (std::abs(params.SeaLevel) + vertical);
    Mathematics::Vector4 planes[6];
    Rendering::ExtractFrustumPlanes(camera.viewProjRel, planes);

    // Split the water into four wedges about the ring eye. In the +X wedge, x >= |z|, a plane
    // with -nx > |nz| loses at least (-nx - |nz|) per meter outward. Bound the last possible
    // intersection even with maximum wave displacement. Every wedge needs a closing side plane.
    float32 reach = 0.0f;
    uint32 closed = 0u;
    for (uint32 i = 0; i < 4u; ++i)
    {
        const auto& plane = planes[i];
        const float32 x = std::abs(plane.x);
        const float32 z = std::abs(plane.z);
        const float32 slope = std::abs(x - z);
        if (!(slope > 0.01f))
            return counts.back();
        const float32 distance = plane.x * params.RingEyeX + plane.y * sea + plane.z * params.RingEyeZ + plane.w;
        const float32 margin = (x + z) * params.MaxHorizontalDisplacement + std::abs(plane.y) * vertical + pad;
        const float32 limit = (distance + margin) / slope;
        if (!std::isfinite(limit))
            return counts.back();
        reach = std::max(reach, limit);
        closed |= x > z ? (plane.x < 0.0f ? 1u : 2u) : (plane.z < 0.0f ? 4u : 8u);
    }
    if (closed != 0xFu)
        return counts.back();

    // OceanPlaceRingVertex rounds the height down to an octave, at least half the clamped
    // height. Each outer tile starts at least one tile out on one axis. Snap takes at most two
    // cells inward and morph less than 1.5. Skirts extend only on the outside.
    const float32 height = std::max(std::abs(params.RingEyeY - params.SeaLevel), kRingMinRootScale);
    if (!std::isfinite(height))
        return counts.back();
    const float32 cells = std::max(params.RingCellsPerTile, kRingMinCellsPerTile);
    float32 inner = height * (1.0f - 4.0f / cells); // LOD 1 is twice the root scale.
    for (uint32 lod = 1; lod < kGeometryLodCount; ++lod, inner *= 2.0f)
        if (inner > reach)
            return counts[lod - 1u];
    return counts.back();
}

float32 OceanRingSnapPeriod(float32 patchExtent, float32 cellsPerTile, float32 eyeHeightAboveSea)
{
    const float32 outermostLodScale = std::exp2(static_cast<float32>(kGeometryLodCount - 1u));
    const float32 baseTileScale =
        std::max(patchExtent * 5.0f / std::exp2(static_cast<float32>(kGeometryLodCount)), 1.0f);
    const float32 viewerHeight = std::max(std::abs(eyeHeightAboveSea), kRingMinRootScale);
    const float32 octave = std::floor(std::log2(viewerHeight / baseTileScale) + kRingOctaveBias);
    const float32 rootScaleAbove = baseTileScale * std::exp2(octave + 1.0f);
    const float32 cells = std::max(cellsPerTile, kRingMinCellsPerTile);
    return kRingCoarseCellsPerGridCell * ((rootScaleAbove * outermostLodScale) / cells);
}

OceanRingMesh BuildOceanRingMesh(uint32 cellsPerTile)
{
    OceanRingMesh mesh;
    const size_t patchCount = 16u + 12u * (kGeometryLodCount - 1u);
    mesh.Vertices.reserve(patchCount * static_cast<size_t>(cellsPerTile + 2u) *
                          static_cast<size_t>(cellsPerTile + 2u));
    mesh.Indices.reserve(patchCount * static_cast<size_t>(cellsPerTile + 1u) *
                         static_cast<size_t>(cellsPerTile + 1u) * 6u);
    for (uint32 lod = 0; lod < kGeometryLodCount; ++lod)
    {
        AppendLod(mesh, lod, cellsPerTile);
        mesh.IndexCounts[lod] = static_cast<uint32>(mesh.Indices.size());
    }
    return mesh;
}

} // namespace GameEngine::Ocean
