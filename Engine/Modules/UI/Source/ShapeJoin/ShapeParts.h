#pragma once

#include <cstdint>

namespace GameEngine::UI
{

// A joined shape (`shape-group`, `shape-join`) joins at most this many parts, the group's own box
// included. UI/shape_parts.glsl loops to the same bound.
constexpr uint32_t kMaxShapeParts = 8;
// A `shape-part: polygon()` takes at most this many points.
constexpr uint32_t kMaxShapePartPoints = 8;

// The shape of a part record.
enum class ShapePartKind : uint32_t
{
    Box = 0,     // a rounded box: HalfSize, RadiiX, RadiiY
    Polygon = 1, // the points of the record's point slot
};

// How a part joins what the parts before it built.
enum class ShapePartOperation : uint32_t
{
    Add = 0,
    Subtract = 1,
    Intersect = 2,
};

// The bits of ShapePartRecord::Bits.
constexpr uint32_t kShapePartKindMask = 0x0000000Fu; // ShapePartKind
constexpr uint32_t kShapePartOperationShift = 4;
constexpr uint32_t kShapePartOperationMask = 0x000000F0u; // ShapePartOperation
constexpr uint32_t kShapePartPointCountShift = 8;
constexpr uint32_t kShapePartPointCountMask = 0x00000F00u; // polygon point count
// A subtract or an intersect follows in the list, so the shader cannot end its loop early.
constexpr uint32_t kShapePartCutFollowsBit = 0x00001000u;
// The polygon is convex: its inner contour takes one inset for each edge.
constexpr uint32_t kShapePartConvexBit = 0x00002000u;
// The part touches another along only part of an edge: two such parts join with one pixel of blend,
// so the dip at the touching line is at most a quarter. Other parts join exactly.
constexpr uint32_t kShapePartTouchBit = 0x00004000u;

// One part of a joined shape in the shape part buffer (binding 4 of the UI pass): 96 bytes, 6 x vec4
// in GLSL std430 (UI/shape_parts.glsl). Part space is the part's border box, centered on 0, in
// physical px before the part's own transform.
struct ShapePartRecord
{
    // The 2 x 2 part of the affine map from the group's paint space to part space:
    // x' = ToPart[0] x + ToPart[2] y + ToPartOffset[0], y' = ToPart[1] x + ToPart[3] y + ToPartOffset[1].
    float ToPart[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    float ToPartOffset[2] = {0.0f, 0.0f};
    float HalfSize[2] = {0.0f, 0.0f};
    // Corner semi-axes of a box part (TL, TR, BR, BL), part-space px.
    float RadiiX[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float RadiiY[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    // A box part: how far its inner contour lies inside each side (L, T, R, B), part-space px. A
    // negative value moves that side out: a side on or inside the rest of the shape has no ring.
    // A polygon part: Inset[0] is its inset when it is not convex.
    float Inset[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    // Meta.x bits (above), the join's blend width in group-space px, the slot of the point
    // record (a polygon), and the group-space px per part-space px.
    uint32_t Bits = 0;
    float BlendWidth = 0.0f;
    uint32_t PointSlot = 0;
    float DistanceScale = 1.0f;
};

static_assert(sizeof(ShapePartRecord) == 96, "ShapePartRecord must be 96 bytes (6 x vec4)");

// The points of a polygon part, in the slot after its group's part records: kMaxShapePartPoints
// points (x, y) in part-space px, then the inset of the inner contour along each edge (edge i runs
// from point i to point i + 1). A negative inset moves the edge out (see ShapePartRecord::Inset).
struct ShapePartPoints
{
    float Points[kMaxShapePartPoints * 2] = {};
    float EdgeInsets[kMaxShapePartPoints] = {};
};

static_assert(sizeof(ShapePartPoints) == sizeof(ShapePartRecord), "a point record fills one part slot");

} // namespace GameEngine::UI
