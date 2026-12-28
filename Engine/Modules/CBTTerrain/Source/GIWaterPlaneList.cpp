#include "CBTTerrain/GIWaterPlaneList.h"

#include "Logger/Logger.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/VectorOps.h"

#include <algorithm>
#include <cmath>

namespace GameEngine::CBTTerrain
{

namespace
{
constexpr float kWaterShallowBlend = 0.25f;
constexpr float kDefaultWaterRoughness = 0.04f;
constexpr float kDefaultWaterIor = 1.333f;

float SanitizeChannel(float value)
{
    return std::isfinite(value) ? std::max(value, 0.0f) : 0.0f;
}

ColorLinear SanitizeColor(const ColorLinear& color)
{
    return ColorLinear(SanitizeChannel(color.r), SanitizeChannel(color.g), SanitizeChannel(color.b), 1.0f);
}

void WritePolyVertex(GIWaterPlaneBufferGPU& out, uint32_t index, const Mathematics::Vector2& vertex)
{
    Mathematics::Vector4& pair = out.PolygonVertPairs[index >> 1u];
    if ((index & 1u) == 0u)
    {
        pair.x = vertex.x;
        pair.y = vertex.y;
    }
    else
    {
        pair.z = vertex.x;
        pair.w = vertex.y;
    }
}

void AppendRecord(GIWaterPlaneBufferGPU& out, const GIWaterPlaneRecordGPU& record, uint32_t& droppedCount)
{
    if (out.Header.PlaneCount >= kGIMaxWaterPlanes)
    {
        ++droppedCount;
        return;
    }
    out.Planes[out.Header.PlaneCount++] = record;
}

bool AppendPolygonRecord(GIWaterPlaneBufferGPU& out, float surfaceY, const ColorLinear& baseColor, int32_t priority,
                         std::span<const Mathematics::Vector2> verts, uint32_t& droppedCount)
{
    const uint32_t count = static_cast<uint32_t>(std::min<size_t>(verts.size(), kGIMaxWaterPolygonVertices));
    if (count < 3u)
        return false;
    if (out.Header.PlaneCount >= kGIMaxWaterPlanes ||
        out.Header.PolygonVertCount + count > kGIMaxWaterTotalPolygonVertices)
    {
        ++droppedCount;
        return false;
    }

    float minX = verts[0].x;
    float maxX = verts[0].x;
    float minZ = verts[0].y;
    float maxZ = verts[0].y;
    const uint32_t firstVert = out.Header.PolygonVertCount;
    for (uint32_t i = 0u; i < count; ++i)
    {
        const Mathematics::Vector2 v = verts[i];
        minX = std::min(minX, v.x);
        maxX = std::max(maxX, v.x);
        minZ = std::min(minZ, v.y);
        maxZ = std::max(maxZ, v.y);
        WritePolyVertex(out, firstVert + i, v);
    }
    out.Header.PolygonVertCount += count;

    const ColorLinear clean = SanitizeColor(baseColor);
    GIWaterPlaneRecordGPU rec{};
    rec.PlaneMeta = Mathematics::Vector4(surfaceY, static_cast<float>(static_cast<uint32_t>(GIWaterPlaneShape::Polygon)),
                                         static_cast<float>(firstVert), static_cast<float>(count));
    rec.BoundsXZ = Mathematics::Vector4(minX, minZ, maxX, maxZ);
    rec.BaseColorPriority = Mathematics::Vector4(clean.r, clean.g, clean.b, static_cast<float>(priority));
    rec.Optics = Mathematics::Vector4(kDefaultWaterRoughness, kDefaultWaterIor, kWaterShallowBlend, 0.0f);
    AppendRecord(out, rec, droppedCount);
    return true;
}

bool ZoneContainsPoint(const GIWaterMaterialZoneInput& zone, const Mathematics::Vector2& pointXZ)
{
    if (pointXZ.x < zone.BoundsMinMaxXZ.x || pointXZ.x > zone.BoundsMinMaxXZ.z ||
        pointXZ.y < zone.BoundsMinMaxXZ.y || pointXZ.y > zone.BoundsMinMaxXZ.w)
        return false;
    const uint32_t count = std::min(zone.VertexCount, kGIMaxWaterPolygonVertices);
    if (count < 3u)
        return true;
    return Mathematics::PointInPolygon(pointXZ, std::span<const Mathematics::Vector2>(zone.VerticesXZ.data(), count));
}

Mathematics::Vector2 FindPolygonInteriorPoint(std::span<const Mathematics::Vector2> verts)
{
    Mathematics::Vector2 centroid(0.0f, 0.0f);
    for (const Mathematics::Vector2& v : verts)
    {
        centroid.x += v.x;
        centroid.y += v.y;
    }
    const float invCount = 1.0f / static_cast<float>(verts.size());
    centroid.x *= invCount;
    centroid.y *= invCount;
    if (Mathematics::PointInPolygon(centroid, verts))
        return centroid;

    // Concave polygon whose centroid lies in an exterior notch: probe consecutive ear centroids.
    const size_t n = verts.size();
    for (size_t i = 0u; i < n; ++i)
    {
        const Mathematics::Vector2& prev = verts[(i + n - 1u) % n];
        const Mathematics::Vector2& curr = verts[i];
        const Mathematics::Vector2& next = verts[(i + 1u) % n];
        const Mathematics::Vector2 earMid((prev.x + curr.x + next.x) / 3.0f, (prev.y + curr.y + next.y) / 3.0f);
        if (Mathematics::PointInPolygon(earMid, verts))
            return earMid;
    }
    return centroid;
}
bool TryResolveWaterMaterialZoneColor(std::span<const GIWaterMaterialZoneInput> zones,
                                      const Mathematics::Vector2& pointXZ, ColorLinear& outColor, int32_t& outPriority)
{
    bool matched = false;
    int32_t bestPriority = 0;
    ColorLinear bestColor{};
    for (const GIWaterMaterialZoneInput& zone : zones)
    {
        if (!ZoneContainsPoint(zone, pointXZ))
            continue;
        if (!matched || zone.Priority >= bestPriority)
        {
            matched = true;
            bestPriority = zone.Priority;
            bestColor = SanitizeColor(zone.BaseColor);
        }
    }
    if (!matched)
        return false;
    outColor = bestColor;
    outPriority = bestPriority;
    return true;
}

void WarnIfRecordsDropped(uint32_t droppedCount)
{
    if (droppedCount == 0u)
        return;
    Logger::Log::Warning(
        "GIWaterPlaneList: water record count exceeds the {} plane limit ({} dropped). "
        "Reduce active water bodies or merge overlapping water material zones.",
        kGIMaxWaterPlanes, droppedCount);
}
} // namespace

ColorLinear ResolveGIWaterBaseColor(const ColorLinear& deepColor, const ColorLinear& shallowColor)
{
    const ColorLinear deep = SanitizeColor(deepColor);
    const ColorLinear shallow = SanitizeColor(shallowColor);
    return ColorLinear(Math::Lerp(deep.r, shallow.r, kWaterShallowBlend),
                       Math::Lerp(deep.g, shallow.g, kWaterShallowBlend),
                       Math::Lerp(deep.b, shallow.b, kWaterShallowBlend), 1.0f);
}

void BuildGIWaterPlaneBuffer(const GIWaterSceneInput& input, GIWaterPlaneBufferGPU& out)
{
    out = GIWaterPlaneBufferGPU{};
    uint32_t droppedCount = 0u;

    if (!input.HasOcean)
    {
        if (!input.HasFallbackPlane)
            return;
        const ColorLinear clean = SanitizeColor(input.FallbackBaseColor);
        GIWaterPlaneRecordGPU rec{};
        rec.PlaneMeta = Mathematics::Vector4(
            input.FallbackSeaLevel, static_cast<float>(static_cast<uint32_t>(GIWaterPlaneShape::Unbounded)), 0.0f, 0.0f);
        rec.BaseColorPriority = Mathematics::Vector4(clean.r, clean.g, clean.b, 0.0f);
        rec.Optics = Mathematics::Vector4(kDefaultWaterRoughness, kDefaultWaterIor, kWaterShallowBlend, 0.0f);
        AppendRecord(out, rec, droppedCount);
        return;
    }

    if (!input.ConstrainSurface)
    {
        // Unbounded global ocean at low base priority so bounded material override zones win ties at the same Y.
        constexpr float kGlobalOceanBasePriority = -1000000.0f;
        const ColorLinear clean = SanitizeColor(input.OceanBaseColor);
        GIWaterPlaneRecordGPU globalRec{};
        globalRec.PlaneMeta = Mathematics::Vector4(
            input.OceanSeaLevel, static_cast<float>(static_cast<uint32_t>(GIWaterPlaneShape::Unbounded)), 0.0f, 0.0f);
        globalRec.BaseColorPriority = Mathematics::Vector4(clean.r, clean.g, clean.b, kGlobalOceanBasePriority);
        globalRec.Optics = Mathematics::Vector4(kDefaultWaterRoughness, kDefaultWaterIor, kWaterShallowBlend, 0.0f);
        AppendRecord(out, globalRec, droppedCount);

        for (const GIWaterMaterialZoneInput& zone : input.MaterialZones)
        {
            const uint32_t count = std::min(zone.VertexCount, kGIMaxWaterPolygonVertices);
            if (count >= 3u)
            {
                AppendPolygonRecord(out, input.OceanSeaLevel, zone.BaseColor, zone.Priority,
                                    std::span<const Mathematics::Vector2>(zone.VerticesXZ.data(), count), droppedCount);
            }
            else if (zone.BoundsMinMaxXZ.z > zone.BoundsMinMaxXZ.x && zone.BoundsMinMaxXZ.w > zone.BoundsMinMaxXZ.y)
            {
                const ColorLinear zCol = SanitizeColor(zone.BaseColor);
                const float cx = 0.5f * (zone.BoundsMinMaxXZ.x + zone.BoundsMinMaxXZ.z);
                const float cz = 0.5f * (zone.BoundsMinMaxXZ.y + zone.BoundsMinMaxXZ.w);
                const float hx = 0.5f * (zone.BoundsMinMaxXZ.z - zone.BoundsMinMaxXZ.x);
                const float hz = 0.5f * (zone.BoundsMinMaxXZ.w - zone.BoundsMinMaxXZ.y);
                GIWaterPlaneRecordGPU rec{};
                rec.PlaneMeta = Mathematics::Vector4(
                    input.OceanSeaLevel, static_cast<float>(static_cast<uint32_t>(GIWaterPlaneShape::Box)), 0.0f, 0.0f);
                rec.BoundsXZ = Mathematics::Vector4(cx, cz, hx, hz);
                rec.BaseColorPriority = Mathematics::Vector4(zCol.r, zCol.g, zCol.b, static_cast<float>(zone.Priority));
                rec.Optics = Mathematics::Vector4(kDefaultWaterRoughness, kDefaultWaterIor, kWaterShallowBlend, 0.0f);
                AppendRecord(out, rec, droppedCount);
            }
        }
        if (input.LogOverflowWarning)
            WarnIfRecordsDropped(droppedCount);
        return;
    }

    for (const GIWaterBoxInput& box : input.Boxes)
    {
        if (box.HalfExtentXZ.x <= 0.0f || box.HalfExtentXZ.y <= 0.0f)
            continue;
        if (out.Header.PlaneCount >= kGIMaxWaterPlanes)
        {
            ++droppedCount;
            continue;
        }
        ColorLinear color = box.BaseColor;
        int32_t priority = box.Priority;
        TryResolveWaterMaterialZoneColor(input.MaterialZones, box.CenterXZ, color, priority);
        const ColorLinear clean = SanitizeColor(color);

        GIWaterPlaneRecordGPU rec{};
        rec.PlaneMeta = Mathematics::Vector4(
            box.SurfaceY, static_cast<float>(static_cast<uint32_t>(GIWaterPlaneShape::Box)), 0.0f, 0.0f);
        rec.BoundsXZ = Mathematics::Vector4(box.CenterXZ.x, box.CenterXZ.y, box.HalfExtentXZ.x, box.HalfExtentXZ.y);
        rec.BaseColorPriority = Mathematics::Vector4(clean.r, clean.g, clean.b, static_cast<float>(priority));
        rec.Optics = Mathematics::Vector4(kDefaultWaterRoughness, kDefaultWaterIor, kWaterShallowBlend, 0.0f);
        AppendRecord(out, rec, droppedCount);
    }

    for (const GIWaterPolygonInput& poly : input.Polygons)
    {
        const uint32_t count = std::min(poly.VertexCount, kGIMaxWaterPolygonVertices);
        if (count < 3u)
            continue;
        if (out.Header.PlaneCount >= kGIMaxWaterPlanes)
        {
            ++droppedCount;
            continue;
        }
        const std::span<const Mathematics::Vector2> polyVerts(poly.VerticesXZ.data(), count);
        const Mathematics::Vector2 probe = FindPolygonInteriorPoint(polyVerts);

        ColorLinear color = poly.BaseColor;
        int32_t priority = poly.Priority;
        TryResolveWaterMaterialZoneColor(input.MaterialZones, probe, color, priority);

        AppendPolygonRecord(out, poly.SurfaceY, color, priority, polyVerts, droppedCount);
    }

    if (input.LogOverflowWarning)
        WarnIfRecordsDropped(droppedCount);
}

} // namespace GameEngine::CBTTerrain
