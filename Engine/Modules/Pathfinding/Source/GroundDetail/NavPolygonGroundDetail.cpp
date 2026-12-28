#include "GroundDetail/NavPolygonGroundDetail.h"

#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Triangulation.h"

#include <algorithm>
#include <cmath>

#if GE_PATHFINDING_BACKEND_DETOUR
#include <Recast.h>
#endif

namespace GameEngine::Pathfinding
{

#if GE_PATHFINDING_BACKEND_DETOUR

namespace
{

using Mathematics::kNoTriangle;
using Mathematics::Vector2;
using Mathematics::Vector3;
using Ground = NavGroundTriangles::Ground;

// Meters. A detail mesh takes points until it is this near the ground at each sample.
constexpr float32 kGroundTolerance = 0.02f;
// The ground is read at kSamplesPerCell x kSamplesPerCell points of each cell.
constexpr int32 kSamplesPerCell = 2;
// The detail triangles of one polygon, at most. Detour reads a height by testing a polygon's detail triangles
// in turn, once for each walking agent in each step: the cap bounds that read. On rough ground twice the
// triangles halve the error left and double the read; Detour holds 255.
constexpr size_t kMaxDetailTriangles = 128;
// Detour names the vertices of a polygon's detail triangles in 8 bits.
constexpr size_t kMaxDetailVertices = 255;
// The points that one side of a polygon takes between its two ends, at most: the six sides together leave
// more than half of the triangles for the points inside.
constexpr size_t kMaxSidePoints = kMaxDetailTriangles / 16;
// A sample nearer an outline side than this share of a sample step belongs to the side's own points.
constexpr float32 kOutlineMarginSteps = 0.125f;
// Meters. A cell's ground reads this far above the top of its span at most, for the rounding of the heights.
constexpr float32 kTopSlack = 0.01f;
// Cells around a polygon's box that its spans are found in: Recast's outline lies up to 1.3 cells off the cells.
constexpr int32 kSpanMarginCells = 2;
// Meters. Two samples have a step between them when the planes of their triangles pass each other by more
// than this at both samples: the planes of a ridge or a valley cross between its two sides.
constexpr float32 kStepJump = 0.05f;
// Meters. The edge of a step is the last place where the ground is this near the upper side's plane.
constexpr float32 kOnPlane = 0.01f;
// The halvings that find a step's edge between two samples: to a 256th of a sample step.
constexpr int32 kEdgeSearchHalvings = 8;
// The four samples beside a sample, as steps on X and Z.
constexpr std::array<std::array<int32, 2>, 4> kBesideSample{{{-1, 0}, {1, 0}, {0, -1}, {0, 1}}};
// Square meters. Twice the area that each triangle of a Delaunay flip must exceed.
constexpr float32 kMinFlipDoubledArea = 1.0e-8f;
constexpr int32 kNoSpan = -1;
// The height of a sample with no ground of the polygon's level under it, and of a sample not read yet.
constexpr float32 kNoGround = std::numeric_limits<float32>::max();
constexpr float32 kNotRead = std::numeric_limits<float32>::lowest();

// Twice the area of triangle (a, b, point): above zero when `point` is on the left of the side from a to b.
float32 DoubledArea(const Vector2& a, const Vector2& b, const Vector2& point)
{
    return (b.x - a.x) * (point.y - a.y) - (b.y - a.y) * (point.x - a.x);
}

// How far the plane of `to` passes the plane of `from` between the two samples, `to` being (dx, dz) meters
// from `from`: above zero when `to` is on the upper side of a step, below zero on the lower side, and zero
// when the two planes cross between the samples (one face, a ridge or a valley) or pass by less than kStepJump.
float32 StepBetween(const Ground& from, const Ground& to, float32 dx, float32 dz)
{
    const float32 atFrom = (to.Height - (to.RiseX * dx + to.RiseZ * dz)) - from.Height;
    const float32 atTo = to.Height - (from.Height + from.RiseX * dx + from.RiseZ * dz);
    if (atFrom > kStepJump && atTo > kStepJump)
        return std::min(atFrom, atTo);
    if (atFrom < -kStepJump && atTo < -kStepJump)
        return std::max(atFrom, atTo);
    return 0.0f;
}

} // namespace

NavPolygonGroundDetail::NavPolygonGroundDetail(const rcPolyMesh& polygons, const rcCompactHeightfield& cells,
                                               const NavGroundTriangles& ground,
                                               const NavTileGroundDetail::Limits& limits,
                                               const std::vector<float32>& vertexHeights)
    : m_Polygons(polygons), m_Cells(cells), m_Ground(ground), m_VertexHeights(vertexHeights), m_Limits(limits),
      m_SampleStep(cells.cs / static_cast<float32>(kSamplesPerCell))
{
    m_NoGround.Height = kNoGround;
    Ground notRead;
    notRead.Height = kNotRead;
    m_SpanSamples.assign(static_cast<size_t>(cells.spanCount) * kSamplesPerCell * kSamplesPerCell, notRead);
}

bool NavPolygonGroundDetail::IsOutlineSide(size_t triangle, uint32 side) const
{
    return m_Mesh.Neighbors[triangle][side] == kNoTriangle;
}

void NavPolygonGroundDetail::Build(int32 polygon)
{
    m_Points.clear();
    m_Flat.clear();
    m_Outline.clear();
    m_Mesh.Triangles.clear();
    m_Mesh.Neighbors.clear();
    m_AxesSwapped = false;

    const uint16* corners = &m_Polygons.polys[static_cast<size_t>(polygon) * m_Polygons.nvp * 2];
    int32 minCellX = m_Cells.width;
    int32 minCellZ = m_Cells.height;
    int32 maxCellX = 0;
    int32 maxCellZ = 0;
    for (int32 corner = 0; corner < m_Polygons.nvp && corners[corner] != RC_MESH_NULL_IDX; ++corner)
    {
        const uint16* vertex = &m_Polygons.verts[static_cast<size_t>(corners[corner]) * 3];
        const Vector3 point(m_Polygons.bmin[0] + static_cast<float32>(vertex[0]) * m_Polygons.cs,
                            m_VertexHeights[corners[corner]],
                            m_Polygons.bmin[2] + static_cast<float32>(vertex[2]) * m_Polygons.cs);
        if (m_Points.empty())
            m_Origin = point;
        AddPoint(point);
        minCellX = std::min(minCellX, vertex[0] + m_Polygons.borderSize);
        minCellZ = std::min(minCellZ, vertex[2] + m_Polygons.borderSize);
        maxCellX = std::max(maxCellX, vertex[0] + m_Polygons.borderSize);
        maxCellZ = std::max(maxCellZ, vertex[2] + m_Polygons.borderSize);
    }
    const uint32 cornerCount = static_cast<uint32>(m_Points.size());
    if (cornerCount < 3)
        return;
    if (Mathematics::PolygonDoubledSignedArea(m_Flat) < 0.0f)
    {
        m_AxesSwapped = true;
        for (Vector2& flat : m_Flat)
            std::swap(flat.x, flat.y);
    }

    FindSpans(polygon, minCellX, minCellZ, maxCellX, maxCellZ);
    MarkSteps();
    for (uint32 corner = 0; corner < cornerCount; ++corner)
    {
        m_Outline.push_back(corner);
        RefineSide(corner, (corner + 1) % cornerCount);
    }
    Mathematics::EarClipLinked(m_Flat, m_Outline, m_Mesh);
    RefineInside();
}

uint32 NavPolygonGroundDetail::AddPoint(const Vector3& point)
{
    m_Points.push_back(point);
    m_Flat.push_back(Flatten(point));
    return static_cast<uint32>(m_Points.size() - 1);
}

Vector2 NavPolygonGroundDetail::Flatten(const Vector3& point) const
{
    const float32 x = point.x - m_Origin.x;
    const float32 z = point.z - m_Origin.z;
    return m_AxesSwapped ? Vector2(z, x) : Vector2(x, z);
}

// Finds, for each cell around the polygon, the span of the polygon's level: the span of the polygon's region,
// and around those the spans that Recast connects to them. A polygon that Recast made from several regions
// starts from the spans at its corners.
void NavPolygonGroundDetail::FindSpans(int32 polygon, int32 minCellX, int32 minCellZ, int32 maxCellX, int32 maxCellZ)
{
    m_PatchMinX = std::max(minCellX - kSpanMarginCells, 0);
    m_PatchMinZ = std::max(minCellZ - kSpanMarginCells, 0);
    m_PatchWidth = std::clamp(maxCellX + kSpanMarginCells, m_PatchMinX, m_Cells.width) - m_PatchMinX;
    m_PatchDepth = std::clamp(maxCellZ + kSpanMarginCells, m_PatchMinZ, m_Cells.height) - m_PatchMinZ;
    m_PatchSpans.assign(static_cast<size_t>(m_PatchWidth) * m_PatchDepth, kNoSpan);
    m_Frontier.clear();

    const uint16 region = m_Polygons.regs[polygon];
    if (region != RC_MULTIPLE_REGS)
    {
        for (int32 z = 0; z < m_PatchDepth; ++z)
        {
            for (int32 x = 0; x < m_PatchWidth; ++x)
            {
                const rcCompactCell& cell = m_Cells.cells[(m_PatchMinX + x) + (m_PatchMinZ + z) * m_Cells.width];
                const int32 end = static_cast<int32>(cell.index + cell.count);
                int32 span = static_cast<int32>(cell.index);
                while (span < end && m_Cells.spans[span].reg != region)
                    ++span;
                if (span < end)
                    TakeSpan(x + z * m_PatchWidth, span);
            }
        }
    }
    if (!m_Frontier.empty())
        return SpreadSpans(kSpanMarginCells);
    SeedSpansAtCorners(polygon);
    SpreadSpans(m_PatchWidth + m_PatchDepth);
}

void NavPolygonGroundDetail::TakeSpan(int32 patchCell, int32 span)
{
    m_PatchSpans[patchCell] = span;
    m_Frontier.push_back(patchCell);
}

// Takes, in each cell that touches a corner of the polygon, the span nearest the corner's voxel height.
void NavPolygonGroundDetail::SeedSpansAtCorners(int32 polygon)
{
    const uint16* corners = &m_Polygons.polys[static_cast<size_t>(polygon) * m_Polygons.nvp * 2];
    for (int32 corner = 0; corner < m_Polygons.nvp && corners[corner] != RC_MESH_NULL_IDX; ++corner)
    {
        const uint16* vertex = &m_Polygons.verts[static_cast<size_t>(corners[corner]) * 3];
        for (int32 cellZ = vertex[2] + m_Polygons.borderSize - 1; cellZ <= vertex[2] + m_Polygons.borderSize; ++cellZ)
        {
            for (int32 cellX = vertex[0] + m_Polygons.borderSize - 1; cellX <= vertex[0] + m_Polygons.borderSize; ++cellX)
            {
                const int32 x = cellX - m_PatchMinX;
                const int32 z = cellZ - m_PatchMinZ;
                if (x < 0 || x >= m_PatchWidth || z < 0 || z >= m_PatchDepth || m_PatchSpans[x + z * m_PatchWidth] != kNoSpan)
                    continue;
                const rcCompactCell& cell = m_Cells.cells[cellX + cellZ * m_Cells.width];
                int32 nearest = kNoSpan;
                int32 nearestCells = kJoinedCornerCells + 1;
                for (int32 span = static_cast<int32>(cell.index); span < static_cast<int32>(cell.index + cell.count); ++span)
                {
                    const int32 apart = std::abs(static_cast<int32>(m_Cells.spans[span].y) - static_cast<int32>(vertex[1]));
                    if (apart >= nearestCells)
                        continue;
                    nearestCells = apart;
                    nearest = span;
                }
                if (nearest != kNoSpan)
                    TakeSpan(x + z * m_PatchWidth, nearest);
            }
        }
    }
}

// Takes, `rings` times, the spans that Recast connects to the spans taken last, in the cells that have none.
void NavPolygonGroundDetail::SpreadSpans(int32 rings)
{
    for (int32 ring = 0; ring < rings && !m_Frontier.empty(); ++ring)
    {
        m_NextFrontier.clear();
        for (const int32 patchCell : m_Frontier)
        {
            const rcCompactSpan& span = m_Cells.spans[m_PatchSpans[patchCell]];
            for (int32 direction = 0; direction < 4; ++direction)
            {
                const int32 connection = rcGetCon(span, direction);
                const int32 x = patchCell % m_PatchWidth + rcGetDirOffsetX(direction);
                const int32 z = patchCell / m_PatchWidth + rcGetDirOffsetY(direction);
                if (connection == RC_NOT_CONNECTED || x < 0 || x >= m_PatchWidth || z < 0 || z >= m_PatchDepth ||
                    m_PatchSpans[x + z * m_PatchWidth] != kNoSpan)
                    continue;
                const rcCompactCell& cell = m_Cells.cells[(m_PatchMinX + x) + (m_PatchMinZ + z) * m_Cells.width];
                m_PatchSpans[x + z * m_PatchWidth] = static_cast<int32>(cell.index) + connection;
                m_NextFrontier.push_back(x + z * m_PatchWidth);
            }
        }
        m_Frontier.swap(m_NextFrontier);
    }
}

// The highest triangle at (x, z) that the span holds: no higher than the span's top, and no lower than the
// ground of the span's cell can lie.
bool NavPolygonGroundDetail::FindSpanGround(int32 span, float32 x, float32 z, Ground& outGround) const
{
    const float32 top = m_Cells.bmin[1] + static_cast<float32>(m_Cells.spans[span].y) * m_Cells.ch;
    return m_Ground.FindHighest(x, z, top - m_Limits.ReachDown, top + kTopSlack, outGround);
}

// The ground of the polygon's level at (x, z). False, with `outGround` as it was, when the point's cell has no
// span of the polygon's level, or no triangle is under the point.
bool NavPolygonGroundDetail::FindGround(float32 x, float32 z, Ground& outGround) const
{
    const float32 cellX = std::floor((x - m_Cells.bmin[0]) / m_Cells.cs) - static_cast<float32>(m_PatchMinX);
    const float32 cellZ = std::floor((z - m_Cells.bmin[2]) / m_Cells.cs) - static_cast<float32>(m_PatchMinZ);
    if (!(cellX >= 0.0f && cellX < static_cast<float32>(m_PatchWidth) && cellZ >= 0.0f &&
          cellZ < static_cast<float32>(m_PatchDepth)))
        return false;
    const int32 span = m_PatchSpans[static_cast<int32>(cellX) + static_cast<int32>(cellZ) * m_PatchWidth];
    return span != kNoSpan && FindSpanGround(span, x, z, outGround);
}

// The ground at sample (sampleX, sampleZ) of the patch, with the height kNoGround when there is none.
const Ground& NavPolygonGroundDetail::ReadSample(int32 sampleX, int32 sampleZ)
{
    const int32 span = m_PatchSpans[sampleX / kSamplesPerCell + (sampleZ / kSamplesPerCell) * m_PatchWidth];
    if (span == kNoSpan)
        return m_NoGround;
    Ground& sample = m_SpanSamples[(static_cast<size_t>(span) * kSamplesPerCell + sampleZ % kSamplesPerCell) *
                                       kSamplesPerCell + sampleX % kSamplesPerCell];
    if (sample.Height == kNotRead && !FindSpanGround(span, SampleX(sampleX), SampleZ(sampleZ), sample))
        sample.Height = kNoGround;
    return sample;
}

// The X of sample column `sampleX` of the patch: the samples lie at the middles of the sample steps, so none
// lies on a cell's side.
float32 NavPolygonGroundDetail::SampleX(int32 sampleX) const
{
    return m_Cells.bmin[0] + (static_cast<float32>(m_PatchMinX * kSamplesPerCell + sampleX) + 0.5f) * m_SampleStep;
}

float32 NavPolygonGroundDetail::SampleZ(int32 sampleZ) const
{
    return m_Cells.bmin[2] + (static_cast<float32>(m_PatchMinZ * kSamplesPerCell + sampleZ) + 0.5f) * m_SampleStep;
}

// True for ground on a face steeper than Max Slope: the side of a step, which the surface is not fitted to.
bool NavPolygonGroundDetail::IsSteep(const Ground& ground) const
{
    return ground.Height != kNoGround &&
           ground.RiseX * ground.RiseX + ground.RiseZ * ground.RiseZ > m_Limits.MaxRise * m_Limits.MaxRise;
}

bool NavPolygonGroundDetail::IsFitted(const Ground& ground) const
{
    return ground.Height != kNoGround && !IsSteep(ground);
}

// How far `to`, (dx, dz) meters from `from`, lies below `from` across a step: the side of the step itself
// when `to` is steep. Zero or less when no step goes down from `from` to `to`.
float32 NavPolygonGroundDetail::DropTo(const Ground& from, const Ground& to, float32 dx, float32 dz) const
{
    if (to.Height == kNoGround)
        return 0.0f;
    return IsSteep(to) ? from.Height - to.Height : -StepBetween(from, to, dx, dz);
}

// The place between `upper`, a point on the upper side of a step, and `toward`, a place below the step, where
// the upper side ends: the last place whose ground is on the upper side's plane.
Vector3 NavPolygonGroundDetail::FindStepEdge(const Vector3& upper, const Ground& upperGround, const Vector3& toward) const
{
    Vector3 edge = upper;
    Vector3 beyond = toward;
    for (int32 halving = 0; halving < kEdgeSearchHalvings; ++halving)
    {
        const float32 x = 0.5f * (edge.x + beyond.x);
        const float32 z = 0.5f * (edge.z + beyond.z);
        const float32 onPlane =
            upperGround.Height + upperGround.RiseX * (x - upper.x) + upperGround.RiseZ * (z - upper.z);
        Ground ground;
        if (FindGround(x, z, ground) && std::abs(ground.Height - onPlane) <= kOnPlane)
            edge = Vector3(x, ground.Height, z);
        else
            beyond = Vector3(x, 0.0f, z);
    }
    return edge;
}

// Finds the steps of the patch. For each sample: how far the surface may be above the ground, which is
// kGroundTolerance, or within StepReach of the lower side of a step the height of that step, so the surface can
// rise to the step's edge and is never above the step's top. For each step: its edge on the upper side.
void NavPolygonGroundDetail::MarkSteps()
{
    const int32 width = m_PatchWidth * kSamplesPerCell;
    const int32 depth = m_PatchDepth * kSamplesPerCell;
    int32 reach = 1;
    if (!Math::TryCeilToInteger(m_Limits.StepReach / m_SampleStep, reach) || reach < 1)
        reach = 1;
    m_StepHeights.BeginPatch(width, depth, reach);
    m_StepEdges.clear();
    for (int32 z = 0; z < depth; ++z)
    {
        for (int32 x = 0; x < width; ++x)
        {
            const Ground& here = ReadSample(x, z);
            if (here.Height == kNoGround)
                continue;
            const bool steep = IsSteep(here);
            float32 lowest = here.Height;
            float32 highest = here.Height;
            for (const std::array<int32, 2>& beside : kBesideSample)
            {
                const int32 besideX = x + beside[0];
                const int32 besideZ = z + beside[1];
                if (besideX < 0 || besideX >= width || besideZ < 0 || besideZ >= depth)
                    continue;
                const Ground& there = ReadSample(besideX, besideZ);
                if (there.Height == kNoGround)
                    continue;
                lowest = std::min(lowest, there.Height);
                highest = std::max(highest, there.Height);
                if (steep || DropTo(here, there, static_cast<float32>(beside[0]) * m_SampleStep,
                                    static_cast<float32>(beside[1]) * m_SampleStep) <= kStepJump)
                    continue;
                // A step goes down from this sample: its height spreads from the sample below it.
                if (!IsSteep(there))
                    m_StepHeights.Mark(besideX, besideZ, here.Height - there.Height);
                m_StepEdges.push_back(FindStepEdge(Vector3(SampleX(x), here.Height, SampleZ(z)), here,
                                                   Vector3(SampleX(besideX), 0.0f, SampleZ(besideZ))));
            }
            // A steep face is the side of a step as high as the ground beside it differs.
            if (steep && highest - lowest > kGroundTolerance)
                m_StepHeights.Mark(x, z, highest - lowest);
        }
    }
}

// Adds to the outline the points of the side between corners `from` and `to`: the samples that the side keeps.
// The side is read from its lower end on X, then Z, so the two polygons that share a side read the same samples.
void NavPolygonGroundDetail::RefineSide(uint32 from, uint32 to)
{
    Vector3 low = m_Points[from];
    Vector3 high = m_Points[to];
    const bool reversed = high.x < low.x || (high.x == low.x && high.z < low.z);
    if (reversed)
        std::swap(low, high);
    const float32 length = std::hypot(high.x - low.x, high.z - low.z);
    SideStrides side;
    if (!Math::TryCeilToInteger(length / m_SampleStep, side.Count) || side.Count < 2)
        return;
    side.Low = low;
    side.Stride = (high - low) * (1.0f / static_cast<float32>(side.Count));
    side.StrideLength = length / static_cast<float32>(side.Count);

    ReadSideGround(side);
    FindSideSamples(side);
    KeepFarthestSideSamples(low.y, high.y, side.Count);
    for (size_t kept = 1; kept + 1 < m_SideKept.size(); ++kept)
    {
        const SideSample& point = m_SideKept[reversed ? m_SideKept.size() - 1 - kept : kept];
        m_Outline.push_back(
            AddPoint({low.x + side.Stride.x * point.Step, point.Height, low.z + side.Stride.z * point.Step}));
    }
}

// Reads the ground at each stride of the side and, as MarkSteps along the side, how far the side's line may be
// above it: kGroundTolerance, or within StepReach of the lower side of a step the height of that step.
void NavPolygonGroundDetail::ReadSideGround(const SideStrides& side)
{
    // The ends are the corners: no ground is read there.
    m_SideGround.assign(static_cast<size_t>(side.Count) + 1, m_NoGround);
    for (int32 step = 1; step < side.Count; ++step)
    {
        const float32 along = static_cast<float32>(step);
        FindGround(side.Low.x + side.Stride.x * along, side.Low.z + side.Stride.z * along, m_SideGround[step]);
    }

    int32 reach = 1;
    if (!Math::TryCeilToInteger(m_Limits.StepReach / side.StrideLength, reach) || reach < 1)
        reach = 1;
    m_SideAllowance.assign(m_SideGround.size(), kGroundTolerance);
    for (int32 step = 1; step < side.Count; ++step)
    {
        const Ground& here = m_SideGround[step];
        const Ground& previous = m_SideGround[step - 1];
        const Ground& next = m_SideGround[step + 1];
        int32 lowerSide = step;
        float32 stepHeight = 0.0f;
        if (IsSteep(here))
        {
            const float32 before = previous.Height != kNoGround ? previous.Height : here.Height;
            const float32 after = next.Height != kNoGround ? next.Height : here.Height;
            stepHeight = std::max({before, here.Height, after}) - std::min({before, here.Height, after});
        }
        else if (IsFitted(here) && IsFitted(next))
        {
            const float32 jump = StepBetween(here, next, side.Stride.x, side.Stride.z);
            lowerSide = jump < 0.0f ? step + 1 : step;
            stepHeight = std::abs(jump);
        }
        const int32 end = std::min(lowerSide + reach + 1, side.Count);
        for (int32 nearby = std::max(lowerSide - reach, 1); nearby < end; ++nearby)
            m_SideAllowance[nearby] = std::max(m_SideAllowance[nearby], stepHeight);
    }
}

// Lists the side's samples in their order along it: each stride with ground to fit, and the edge of each step
// that goes down from one.
void NavPolygonGroundDetail::FindSideSamples(const SideStrides& side)
{
    m_SideSamples.clear();
    for (int32 step = 1; step < side.Count; ++step)
    {
        const Ground& here = m_SideGround[step];
        if (!IsFitted(here))
            continue;
        const float32 along = static_cast<float32>(step);
        m_SideSamples.push_back({along, here.Height, m_SideAllowance[step]});
        const Vector3 place(side.Low.x + side.Stride.x * along, here.Height, side.Low.z + side.Stride.z * along);
        for (const int32 direction : {-1, 1})
        {
            const float32 toward = static_cast<float32>(direction);
            if (DropTo(here, m_SideGround[step + direction], side.Stride.x * toward, side.Stride.z * toward) <= kStepJump)
                continue;
            const Vector3 edge = FindStepEdge(
                place, here, Vector3(place.x + side.Stride.x * toward, 0.0f, place.z + side.Stride.z * toward));
            const float32 moved = std::hypot(edge.x - place.x, edge.z - place.z) / side.StrideLength;
            m_SideSamples.push_back({along + toward * moved, edge.y, m_SideAllowance[step]});
        }
    }
    std::sort(m_SideSamples.begin(), m_SideSamples.end(), ComesBefore);
}

// Keeps the side's two ends, then the sample that is farthest from the line between the kept samples beside it,
// until none is farther than kGroundTolerance (or, above the ground below a step, than that step's height).
void NavPolygonGroundDetail::KeepFarthestSideSamples(float32 lowHeight, float32 highHeight, int32 strides)
{
    m_SideKept.assign({SideSample{0.0f, lowHeight, 0.0f}, SideSample{static_cast<float32>(strides), highHeight, 0.0f}});
    while (m_SideKept.size() < kMaxSidePoints + 2)
    {
        float32 farthest = kGroundTolerance;
        const SideSample* farthestSample = nullptr;
        size_t kept = 0;
        for (const SideSample& sample : m_SideSamples)
        {
            // The two kept samples that the sample lies between.
            while (kept + 2 < m_SideKept.size() && m_SideKept[kept + 1].Step <= sample.Step)
                ++kept;
            const SideSample& first = m_SideKept[kept];
            const SideSample& last = m_SideKept[kept + 1];
            if (!(sample.Step > first.Step && sample.Step < last.Step))
                continue;
            const float32 along = (sample.Step - first.Step) / (last.Step - first.Step);
            const float32 above = sample.Height - Math::Lerp(first.Height, last.Height, along);
            if (std::abs(above) <= farthest || (above < 0.0f && -above <= sample.Allowance))
                continue;
            farthest = std::abs(above);
            farthestSample = &sample;
        }
        if (!farthestSample)
            break;
        const SideSample point = *farthestSample;
        m_SideKept.insert(std::upper_bound(m_SideKept.begin(), m_SideKept.end(), point, ComesBefore), point);
    }
}

// Adds the sample that is farthest from its triangle's surface as a point of the triangle, then turns the sides
// around it to the Delaunay rule, until no sample needs a point or the polygon holds kMaxDetailTriangles.
void NavPolygonGroundDetail::RefineInside()
{
    m_Scans.assign(m_Mesh.Triangles.size(), Scan{});
    while (m_Mesh.Triangles.size() + 2 <= kMaxDetailTriangles && m_Points.size() < kMaxDetailVertices)
    {
        float32 greatestNeed = 0.0f;
        uint32 farthestTriangle = kNoTriangle;
        for (uint32 triangle = 0; triangle < m_Mesh.Triangles.size(); ++triangle)
        {
            if (m_Scans[triangle].Corners != m_Mesh.Triangles[triangle])
                ScanTriangle(triangle);
            if (m_Scans[triangle].Need <= greatestNeed)
                continue;
            greatestNeed = m_Scans[triangle].Need;
            farthestTriangle = triangle;
        }
        if (farthestTriangle == kNoTriangle)
            return;
        const uint32 point = AddPoint(m_Scans[farthestTriangle].Place);
        m_Mesh.Pending.clear();
        Mathematics::SplitTriangleAtPoint(m_Mesh.Triangles, m_Mesh.Neighbors, farthestTriangle, point, m_Mesh.Pending);
        m_Scans.resize(m_Mesh.Triangles.size());
        Mathematics::FlipToDelaunay(m_Flat, m_Mesh.Triangles, m_Mesh.Neighbors, m_Mesh.Pending,
                                     kMinFlipDoubledArea);
    }
}

// Finds the sample inside the triangle that most needs a point: the one whose ground is farthest above the
// triangle's surface, or farthest under it by more than the sample allows. The samples are the patch's samples
// with ground to fit, and the edges of its steps.
void NavPolygonGroundDetail::ScanTriangle(uint32 triangle)
{
    Scan& scan = m_Scans[triangle];
    scan.Corners = m_Mesh.Triangles[triangle];
    scan.Need = 0.0f;
    ScannedTriangle scanned;
    scanned.Flat = {m_Flat[scan.Corners[0]], m_Flat[scan.Corners[1]], m_Flat[scan.Corners[2]]};
    scanned.TwiceArea = DoubledArea(scanned.Flat[0], scanned.Flat[1], scanned.Flat[2]);
    if (!(scanned.TwiceArea > kMinFlipDoubledArea))
        return;
    const std::array<Vector3, 3> corners{m_Points[scan.Corners[0]], m_Points[scan.Corners[1]], m_Points[scan.Corners[2]]};
    scanned.Heights = Vector3(corners[0].y, corners[1].y, corners[2].y);
    for (uint32 side = 0; side < 3; ++side)
    {
        if (IsOutlineSide(triangle, side))
            scanned.SideMinimum[side] =
                kOutlineMarginSteps * m_SampleStep * (scanned.Flat[(side + 1) % 3] - scanned.Flat[side]).Length();
    }

    const int32 width = m_PatchWidth * kSamplesPerCell;
    const float32 lastSampleX = static_cast<float32>(width - 1);
    const float32 lastSampleZ = static_cast<float32>(m_PatchDepth * kSamplesPerCell - 1);
    const float32 minX = std::min({corners[0].x, corners[1].x, corners[2].x});
    const float32 maxX = std::max({corners[0].x, corners[1].x, corners[2].x});
    const float32 minZ = std::min({corners[0].z, corners[1].z, corners[2].z});
    const float32 maxZ = std::max({corners[0].z, corners[1].z, corners[2].z});
    const int32 beginX = static_cast<int32>(std::clamp(std::ceil((minX - SampleX(0)) / m_SampleStep), 0.0f, lastSampleX + 1.0f));
    const int32 beginZ = static_cast<int32>(std::clamp(std::ceil((minZ - SampleZ(0)) / m_SampleStep), 0.0f, lastSampleZ + 1.0f));
    const int32 endX = static_cast<int32>(std::clamp(std::floor((maxX - SampleX(0)) / m_SampleStep), -1.0f, lastSampleX)) + 1;
    const int32 endZ = static_cast<int32>(std::clamp(std::floor((maxZ - SampleZ(0)) / m_SampleStep), -1.0f, lastSampleZ)) + 1;

    for (int32 sampleZ = beginZ; sampleZ < endZ; ++sampleZ)
    {
        for (int32 sampleX = beginX; sampleX < endX; ++sampleX)
        {
            const Ground& ground = ReadSample(sampleX, sampleZ);
            if (!IsFitted(ground))
                continue;
            const Vector3 place(SampleX(sampleX), ground.Height, SampleZ(sampleZ));
            float32 above = 0.0f;
            if (!FindGroundAbove(scanned, place, above) || std::abs(above) <= std::max(scan.Need, kGroundTolerance) ||
                (above < 0.0f && m_StepHeights.Reaches(sampleX, sampleZ, -above)))
                continue;
            scan.Need = std::abs(above);
            scan.Place = place;
        }
    }
    for (const Vector3& edge : m_StepEdges)
    {
        float32 above = 0.0f;
        if (edge.x < minX || edge.x > maxX || edge.z < minZ || edge.z > maxZ || !FindGroundAbove(scanned, edge, above) ||
            above <= std::max(scan.Need, kGroundTolerance))
            continue;
        scan.Need = above;
        scan.Place = edge;
    }
}

// How far the ground at `place` is above the triangle's surface. False when the triangle does not hold the
// place, or holds it nearer an outline side than the outline's margin.
bool NavPolygonGroundDetail::FindGroundAbove(const ScannedTriangle& triangle, const Vector3& place, float32& outAbove) const
{
    const Vector2 sample = Flatten(place);
    // The share of each corner at the place, times the doubled area; the side across from corner 0 is side 1.
    const Vector3 shares(DoubledArea(triangle.Flat[1], triangle.Flat[2], sample),
                         DoubledArea(triangle.Flat[2], triangle.Flat[0], sample),
                         DoubledArea(triangle.Flat[0], triangle.Flat[1], sample));
    if (shares[0] < triangle.SideMinimum[1] || shares[1] < triangle.SideMinimum[2] || shares[2] < triangle.SideMinimum[0])
        return false;
    // A plain sum: a fused multiply-add rounds the surface another way and moves ties in the worst-first choice.
    const float32 surface = (shares.x * triangle.Heights.x + shares.y * triangle.Heights.y +
                             shares.z * triangle.Heights.z) / triangle.TwiceArea;
    outAbove = place.y - surface;
    return true;
}

#endif // GE_PATHFINDING_BACKEND_DETOUR

} // namespace GameEngine::Pathfinding
