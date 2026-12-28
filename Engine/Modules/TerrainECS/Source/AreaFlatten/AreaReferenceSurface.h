#pragma once

#include "Mathematics/Geometry.h"
#include "TerrainECS/TerrainRoutePolyline.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::TerrainECS
{

// A road whose band crosses an area's rim. Where the band covers the rim, the rim takes the road's
// flatten target instead of its own height, blended by the road's shape weight.
struct AreaOpening
{
    // The road's stations near the area, world meters: one polyline per run of consecutive
    // stations, so a road that leaves and re-enters the area keeps its gaps.
    std::vector<RoutePolyline> Runs;
    // The road flatten's target: an offset from the route's height under UseVolumeHeight, else a
    // world Y.
    float32 TargetHeight = 0.0f;
    bool UseVolumeHeight = true;
    // The road volume's shape ramp (ShapeFalloffWeight) and master weight.
    float32 Falloff = 0.0f;
    float32 FalloffInward = 0.0f;
    float32 Weight = 1.0f;
};

// What an area's reference surface is built from. Every field is authored data: the surface never
// reads a baked height, so a second build from the same inputs gives the same surface.
struct AreaSurfaceInputs
{
    // The closed rim, world meters, resampled by arc length; its height is the authored spline's Y.
    RoutePolyline Rim;
    std::vector<AreaOpening> Openings;
    // The world XZ rectangle the surface covers: the rim's stations, each grown by its half width and the falloff.
    // Not the volume's bounds, which hold more than the footprint by an amount that carries no meaning. Its Y says
    // nothing.
    Mathematics::AABB Cover;
    // The volume's falloff, meters: farther outside the rim no bake reads the surface.
    float32 Falloff = 0.0f;
    // The surface's sample step, meters.
    float32 Spacing = 0.5f;
};

// The step of the raster of an area, meters: `spacing`, or for an area of more than 509 such steps a step that
// divides its longer side into 509 to 573.
float64 AreaRasterStep(float64 spacing, float64 longestExtent);

// The height a flatten on a closed spline area levels toward, as a raster over the area: the harmonic (Laplace) fill of
// the rim inside it, the nearest rim height outside it up to the falloff. Where a road's band crosses the rim, the rim
// takes the road's target across the road's full width.
class AreaReferenceSurface
{
public:
    // The content hash of `inputs`. Two inputs with the same key build the same surface.
    static uint64 HashInputs(const AreaSurfaceInputs& inputs);

    // Rasterizes `inputs` and solves the interior. Deterministic: single-threaded, a fixed order.
    void Build(const AreaSurfaceInputs& inputs);

    // The surface's world Y at a world (x, z): bilinear between samples, clamped to the raster.
    float32 Sample(float32 worldX, float32 worldZ) const;

    // The key of the inputs the surface was built from (HashInputs).
    uint64 GetInputKey() const { return m_InputKey; }

    // The work of the build: the sweeps of the solve, and how often a point asked the rim and a road for a height.
    struct BuildWork
    {
        uint32 Sweeps = 0;
        uint32 RimQueries = 0;
        uint32 RoadQueries = 0;
    };
    const BuildWork& GetBuildWorkForTests() const { return m_BuildWork; }

private:
    // 1 for each sample that a bake can read outside `rim`: within its half width and the falloff.
    std::vector<uint8> SamplesBesideRim(const RoutePolyline& rim, float32 falloff) const;

    // The world X of a column, and the world Z of a row: whole multiples of the step from the origin of the area's
    // frame, so they have the same bits for every rectangle that holds them.
    float32 ColumnX(uint32 column) const { return static_cast<float32>((m_FirstColumn + column) * m_Spacing); }
    float32 RowZ(uint32 row) const { return static_cast<float32>((m_FirstRow + row) * m_Spacing); }

    // The grid lines of column 0 and row 0: whole numbers of steps from the frame's origin.
    float64 m_FirstColumn = 0.0;
    float64 m_FirstRow = 0.0;
    float64 m_Spacing = 1.0;
    uint32 m_Width = 0;
    uint32 m_Height = 0;
    // World Y per sample, row-major from column 0 and row 0.
    std::vector<float32> m_Heights;
    uint64 m_InputKey = 0;
    BuildWork m_BuildWork;
};

} // namespace GameEngine::TerrainECS
