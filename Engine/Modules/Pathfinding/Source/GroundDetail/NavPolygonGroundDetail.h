#pragma once

#include "GroundDetail/NavGroundTriangles.h"
#include "GroundDetail/NavStepHeights.h"
#include "GroundDetail/NavTileGroundDetail.h"
#include "Mathematics/Triangulation.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"
#include "Types/Types.h"

#include <array>
#include <limits>
#include <vector>

struct rcCompactHeightfield;
struct rcPolyMesh;

namespace GameEngine::Pathfinding
{

// Builds the detail mesh of one polygon of a tile at a time: its corners, the points its sides take, and the
// points inside it, with the triangles between them. Its buffers serve each polygon of the tile in turn, and
// it reads the ground at each sample of the tile once. NavTileGroundDetail says what the surface holds to.
class NavPolygonGroundDetail
{
public:
    // Cells of height. Recast joins two corners at one place when their heights differ by this at most.
    static constexpr int32 kJoinedCornerCells = 2;

    // `vertexHeights` holds the ground height of each polygon vertex of `polygons`. Every argument must outlive
    // this object.
    NavPolygonGroundDetail(const rcPolyMesh& polygons, const rcCompactHeightfield& cells, const NavGroundTriangles& ground,
                           const NavTileGroundDetail::Limits& limits, const std::vector<float32>& vertexHeights);

    void Build(int32 polygon);

    // The points in the chart's frame: the polygon's corners first, in the polygon's order.
    const std::vector<Mathematics::Vector3>& GetPoints() const { return m_Points; }
    const std::vector<std::array<uint32, 3>>& GetTriangles() const { return m_Mesh.Triangles; }
    // True when no triangle lies across the side: the side is on the polygon's outline.
    bool IsOutlineSide(size_t triangle, uint32 side) const;

private:
    static constexpr uint32 kNoPoint = std::numeric_limits<uint32>::max();

    // The sample of a triangle that most needs a point, for the corners it was read with.
    struct Scan
    {
        std::array<uint32, 3> Corners{kNoPoint, kNoPoint, kNoPoint};
        // Meters between the ground and the triangle's surface at the sample; 0 when no sample needs a point.
        float32 Need = 0.0f;
        // The sample on the ground.
        Mathematics::Vector3 Place;
    };

    // A place along a side, in sample steps from the side's lower end, with the height of the ground there
    // and the meters that the side's line may be above it.
    struct SideSample
    {
        float32 Step = 0.0f;
        float32 Height = 0.0f;
        float32 Allowance = 0.0f;
    };

    // One side of the polygon as its ground is read: from `Low`, its lower end on X, then Z, in `Count` strides
    // of `StrideLength` meters on X and Z.
    struct SideStrides
    {
        Mathematics::Vector3 Low;
        Mathematics::Vector3 Stride;
        float32 StrideLength = 0.0f;
        int32 Count = 0;
    };

    // A triangle as a scan reads it: its corners in the triangulation's frame, the height of each corner, twice
    // its area, and the doubled area that a sample makes with each side at the least (the outline's margin, or 0).
    struct ScannedTriangle
    {
        std::array<Mathematics::Vector2, 3> Flat;
        Mathematics::Vector3 Heights;
        float32 TwiceArea = 0.0f;
        Mathematics::Vector3 SideMinimum;
    };

    static bool ComesBefore(const SideSample& a, const SideSample& b) { return a.Step < b.Step; }

    uint32 AddPoint(const Mathematics::Vector3& point);
    Mathematics::Vector2 Flatten(const Mathematics::Vector3& point) const;
    void FindSpans(int32 polygon, int32 minCellX, int32 minCellZ, int32 maxCellX, int32 maxCellZ);
    void TakeSpan(int32 patchCell, int32 span);
    void SeedSpansAtCorners(int32 polygon);
    void SpreadSpans(int32 rings);
    bool FindSpanGround(int32 span, float32 x, float32 z, NavGroundTriangles::Ground& outGround) const;
    bool FindGround(float32 x, float32 z, NavGroundTriangles::Ground& outGround) const;
    const NavGroundTriangles::Ground& ReadSample(int32 sampleX, int32 sampleZ);
    float32 SampleX(int32 sampleX) const;
    float32 SampleZ(int32 sampleZ) const;
    bool IsSteep(const NavGroundTriangles::Ground& ground) const;
    bool IsFitted(const NavGroundTriangles::Ground& ground) const;
    float32 DropTo(const NavGroundTriangles::Ground& from, const NavGroundTriangles::Ground& to, float32 dx,
                   float32 dz) const;
    Mathematics::Vector3 FindStepEdge(const Mathematics::Vector3& upper, const NavGroundTriangles::Ground& upperGround,
                                      const Mathematics::Vector3& toward) const;
    void MarkSteps();
    void RefineSide(uint32 from, uint32 to);
    void ReadSideGround(const SideStrides& side);
    void FindSideSamples(const SideStrides& side);
    void KeepFarthestSideSamples(float32 lowHeight, float32 highHeight, int32 strides);
    void RefineInside();
    void ScanTriangle(uint32 triangle);
    bool FindGroundAbove(const ScannedTriangle& triangle, const Mathematics::Vector3& place, float32& outAbove) const;

    const rcPolyMesh& m_Polygons;
    const rcCompactHeightfield& m_Cells;
    const NavGroundTriangles& m_Ground;
    const std::vector<float32>& m_VertexHeights;
    NavTileGroundDetail::Limits m_Limits;
    // Meters between two samples of the ground.
    float32 m_SampleStep = 0.0f;
    NavGroundTriangles::Ground m_NoGround;
    // The ground at each sample of each span of the tile, read once: for each span, rows of samples along X.
    std::vector<NavGroundTriangles::Ground> m_SpanSamples;

    std::vector<Mathematics::Vector3> m_Points;
    // Each point on X and Z from the first corner, with the axes in the order that turns the polygon
    // counter-clockwise: the triangulation's frame.
    std::vector<Mathematics::Vector2> m_Flat;
    Mathematics::Vector3 m_Origin;
    bool m_AxesSwapped = false;
    // The points around the polygon, in its order: each corner, then the points of the side that leaves it.
    std::vector<uint32> m_Outline;
    Mathematics::EarClipMesh m_Mesh;
    std::vector<Scan> m_Scans;

    // The cells around the polygon, and for each the span of the polygon's level, or none.
    int32 m_PatchMinX = 0;
    int32 m_PatchMinZ = 0;
    int32 m_PatchWidth = 0;
    int32 m_PatchDepth = 0;
    std::vector<int32> m_PatchSpans;
    std::vector<int32> m_Frontier;
    std::vector<int32> m_NextFrontier;
    NavStepHeights m_StepHeights;
    // The edge of each step of the patch, on its upper side: the surface is held to the ground there too, so it
    // is not under the step between the last sample below the step and the first sample on it.
    std::vector<Mathematics::Vector3> m_StepEdges;
    // One side's ground at each step along it, the same allowance for each step, the side's samples (its steps
    // with ground to fit, and its step edges) in order along it, and the samples that the side keeps as points.
    std::vector<NavGroundTriangles::Ground> m_SideGround;
    std::vector<float32> m_SideAllowance;
    std::vector<SideSample> m_SideSamples;
    std::vector<SideSample> m_SideKept;
};

} // namespace GameEngine::Pathfinding
