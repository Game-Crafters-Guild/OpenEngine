// The joined shape of a Rect with SHAPE_PARTS_BIT (ShapeJoin/ShapeParts.h): up to
// kMaxShapeParts part fields joined into one outer and one inner contour.
// Requires ui_sdf_common.glsl and sdf_functions.glsl to be included first.

#ifndef SHAPE_PARTS_GLSL
#define SHAPE_PARTS_GLSL

// UI::ShapePartRecord: 6 x vec4 for each slot. A polygon's points and edge
// insets (UI::ShapePartPoints) fill the slot that ShapePartRecord::PointSlot names.
layout(std430, set = 0, binding = 4) readonly buffer ShapePartBuf {
    vec4 shapeData[];
} spb;

const uint kMaxShapeParts = 8u;
const uint kMaxShapePartPoints = 8u;
const uint kShapePartVec4s = 6u;

const uint SHAPE_PART_BOX = 0u;
const uint SHAPE_OP_ADD = 0u;
const uint SHAPE_OP_SUBTRACT = 1u;
const uint SHAPE_KIND_MASK = 0x0000000Fu;
const uint SHAPE_OP_SHIFT = 4u;
const uint SHAPE_OP_MASK = 0x000000F0u;
const uint SHAPE_POINT_COUNT_SHIFT = 8u;
const uint SHAPE_POINT_COUNT_MASK = 0x00000F00u;
const uint SHAPE_CUT_FOLLOWS_BIT = 0x00001000u;
const uint SHAPE_CONVEX_BIT = 0x00002000u;
const uint SHAPE_TOUCH_BIT = 0x00004000u;

vec2 shapePartPoint(uint pointBase, uint i)
{
    vec4 pair = spb.shapeData[pointBase + (i >> 1u)];
    return (i & 1u) == 0u ? pair.xy : pair.zw;
}

float shapePartEdgeInset(uint pointBase, uint i)
{
    vec4 four = spb.shapeData[pointBase + 4u + (i >> 2u)];
    uint lane = i & 3u;
    return lane == 0u ? four.x : (lane == 1u ? four.y : (lane == 2u ? four.z : four.w));
}

// The outer field (positive inside, exact) and the inner field of a polygon
// part. The inner field of a convex polygon moves each edge in by its own
// inset; any other polygon moves in by `uniformInset`.
vec2 polygonPartFields(vec2 q, uint pointBase, uint count, bool convex, float uniformInset)
{
    vec2 v0 = shapePartPoint(pointBase, 0u);
    float nearest = dot(q - v0, q - v0);
    float inside = -1.0;
    float halfPlanes = 1e30;
    for (uint i = 0u; i < kMaxShapePartPoints; ++i)
    {
        if (i >= count)
            break;
        uint j = (i + 1u < count) ? i + 1u : 0u;
        vec2 vi = shapePartPoint(pointBase, i);
        vec2 vj = shapePartPoint(pointBase, j);
        vec2 e = vj - vi;
        vec2 w = q - vi;
        vec2 b = w - e * clamp(dot(w, e) / max(dot(e, e), 1e-12), 0.0, 1.0);
        nearest = min(nearest, dot(b, b));
        bool crossA = q.y >= vi.y;
        bool crossB = q.y < vj.y;
        bool crossC = e.x * w.y > e.y * w.x;
        if ((crossA && crossB && crossC) || (!crossA && !crossB && !crossC))
            inside = -inside;
        // The distance inside the edge's line; the CPU orders the points so
        // that the inside is on the left of each edge (y down).
        float edgeLength = max(length(e), 1e-6);
        float lineDistance = (e.x * w.y - e.y * w.x) / edgeLength;
        halfPlanes = min(halfPlanes, lineDistance - shapePartEdgeInset(pointBase, i));
    }
    float outer = inside * sqrt(nearest);
    float inner = convex ? halfPlanes : outer - uniformInset;
    return vec2(outer, inner);
}

// Positive-inside union with a fillet `width` wide (the polynomial smooth
// maximum): exact outside the blend band, a lower bound inside it.
float smoothUnion(float a, float b, float width)
{
    float h = max(width - abs(a - b), 0.0) / width;
    return max(a, b) + h * h * width * 0.25;
}

// The outer (x) and inner (y) fields of the joined shape at `p`, the
// fragment in the group's paint space, positive inside. `px` is one device
// pixel in that space: the blend of two parts that touch along part of an edge.
// The fields are exact up to `exactWithin` inside the shape: one pixel for the
// fill and the ring, the shadow's reach for a shadow.
vec2 evaluateJoinedShape(vec2 p, uint firstSlot, uint count, float px, float exactWithin)
{
    vec2 acc = vec2(-1e30);
    // The widest round of the adds so far: a join blends at the wider round of its two sides.
    float blend = 0.0;
    // An add before this one touches another part along only part of an edge.
    bool touchedBefore = false;
    for (uint i = 0u; i < kMaxShapeParts; ++i)
    {
        if (i >= count)
            break;
        uint base = (firstSlot + i) * kShapePartVec4s;
        vec4 toPart = spb.shapeData[base + 0u];
        vec4 offsetAndHalf = spb.shapeData[base + 1u];
        vec4 meta = spb.shapeData[base + 5u];
        uint bits = floatBitsToUint(meta.x);
        uint op = (bits & SHAPE_OP_MASK) >> SHAPE_OP_SHIFT;

        // Once both fields are past `exactWithin` and only adds remain, every
        // later add can only raise them, and no reader needs the depth past it.
        // (A joined edge runs the inner field past the outer one, so both are tested.)
        if (op == SHAPE_OP_ADD && min(acc.x, acc.y) > exactWithin && (bits & SHAPE_CUT_FOLLOWS_BIT) == 0u)
            break;

        vec2 q = vec2(toPart.x * p.x + toPart.z * p.y, toPart.y * p.x + toPart.w * p.y) + offsetAndHalf.xy;
        vec4 inset = spb.shapeData[base + 4u];
        vec2 fields;
        if ((bits & SHAPE_KIND_MASK) == SHAPE_PART_BOX)
        {
            vec2 halfSize = offsetAndHalf.zw;
            vec4 radX = spb.shapeData[base + 2u];
            vec4 radY = spb.shapeData[base + 3u];
            vec4 box = vec4(-halfSize, halfSize * 2.0);
            vec4 innerBox = vec4(box.x + inset.x, box.y + inset.y,
                                 max(0.0, box.z - (inset.x + inset.z)),
                                 max(0.0, box.w - (inset.y + inset.w)));
            vec4 radInnerX = max(vec4(0.0), radX - vec4(inset.x, inset.z, inset.z, inset.x));
            vec4 radInnerY = max(vec4(0.0), radY - vec4(inset.y, inset.y, inset.w, inset.w));
            fields = vec2(roundedRectSDF(q, box, radX, radY), roundedRectSDF(q, innerBox, radInnerX, radInnerY));
        }
        else
        {
            uint pointCount = (bits & SHAPE_POINT_COUNT_MASK) >> SHAPE_POINT_COUNT_SHIFT;
            uint pointBase = floatBitsToUint(meta.z) * kShapePartVec4s;
            fields = polygonPartFields(q, pointBase, pointCount, (bits & SHAPE_CONVEX_BIT) != 0u, inset.x);
        }
        fields *= meta.w;

        if (op == SHAPE_OP_ADD)
        {
            // Two parts that touch along only part of an edge join with one pixel of blend: the dip
            // at the touching line is at most a quarter. Other parts join exactly, so an edge that
            // runs straight across a joint stays straight. The inner contour blends only at an
            // authored round, so a crisp join keeps the ring's width at its corners.
            blend = max(blend, meta.y);
            bool touches = (bits & SHAPE_TOUCH_BIT) != 0u;
            float outerBlend = (touches && touchedBefore) ? max(blend, px) : blend;
            touchedBefore = touchedBefore || touches;
            float inner = blend > 0.0 ? smoothUnion(acc.y, fields.y, blend) : max(acc.y, fields.y);
            float outer = outerBlend > 0.0 ? smoothUnion(acc.x, fields.x, outerBlend) : max(acc.x, fields.x);
            acc = vec2(outer, inner);
        }
        else if (op == SHAPE_OP_SUBTRACT)
        {
            // The hole grows by the ring width, so the ring goes round it.
            acc = vec2(min(acc.x, -fields.x), min(acc.y, -(fields.x + inset.x * meta.w)));
        }
        else
        {
            acc = min(acc, fields);
        }
    }
    return acc;
}

#endif // SHAPE_PARTS_GLSL
