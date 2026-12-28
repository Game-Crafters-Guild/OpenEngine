// Analytic calm water-plane intersection for the GI trace scene (GI after-release survey, trace scene).
// Includer supplies GE_GIWaterPlaneCount, GE_GIWaterReadPlaneMeta/Bounds/ColorPriority, and GE_GIWaterReadPolyVert.
// Shared block below compiles as both GLSL and C++ (ExtractShaderBlock.cmake + GlslShim.h).

#ifndef GE_GI_WATER_TRACE_GLSL
#define GE_GI_WATER_TRACE_GLSL

// GE_SHARED_GI_WATER_TRACE_BEGIN
const uint kGE_GIWaterShapeUnbounded = 0u;
const uint kGE_GIWaterShapeBox = 1u;
const uint kGE_GIWaterShapePolygon = 2u;
const uint kGE_GIWaterMaxPlanes = 64u;
const uint kGE_GIWaterMaxPolyVerts = 8u;

struct GE_GIWaterHit
{
    bool Hit;
    float HitT;
    vec3 NormalWS;
    vec3 BaseColor;
    float Priority;
};

// Even-odd ray crossing test in XZ; works for both convex and concave polygons up to 8 vertices.
bool GE_GIWaterPointInPolygon(float px, float pz, uint firstVert, uint vertCount)
{
    uint count = min(vertCount, kGE_GIWaterMaxPolyVerts);
    if (count < 3u)
        return false;
    bool inside = false;
    uint prev = count - 1u;
    for (uint curr = 0u; curr < count; ++curr)
    {
        vec2 a = GE_GIWaterReadPolyVert(firstVert + curr);
        vec2 b = GE_GIWaterReadPolyVert(firstVert + prev);
        bool crossesZ = (a.y > pz) != (b.y > pz);
        if (crossesZ)
        {
            float xIntersect = a.x + (pz - a.y) * (b.x - a.x) / (b.y - a.y);
            if (px < xIntersect)
                inside = !inside;
        }
        prev = curr;
    }
    return inside;
}

// Tests all active water planes in [tMin, tMax]; nearest positive hit wins, with higher priority
// breaking coplanar ties within 1e-4 m.
GE_GIWaterHit GE_GIWaterTrace(vec3 rayOrigin, vec3 rayDir, float tMin, float tMax)
{
    GE_GIWaterHit hit;
    hit.Hit = false;
    hit.HitT = tMax;
    hit.NormalWS = vec3(0.0f, 1.0f, 0.0f);
    hit.BaseColor = vec3(0.0f, 0.0f, 0.0f);
    hit.Priority = -1.0e20f;

    if (tMax <= tMin || abs(rayDir.y) <= 1e-7f)
        return hit;

    uint count = min(GE_GIWaterPlaneCount(), kGE_GIWaterMaxPlanes);
    float invDirY = 1.0f / rayDir.y;
    float ny = rayDir.y < 0.0f ? 1.0f : -1.0f;

    for (uint i = 0u; i < count; ++i)
    {
        vec4 meta = GE_GIWaterReadPlaneMeta(i);
        float t = (meta.x - rayOrigin.y) * invDirY;
        if (t < tMin || t > tMax)
            continue;
        vec4 colorPrio = GE_GIWaterReadPlaneColorPriority(i);
        float priority = colorPrio.w;
        if (hit.Hit)
        {
            if (t > hit.HitT + 1e-4f)
                continue;
            // Equal-priority ties favor the later record, matching SortOceanWaterMaterials buffer order.
            if (abs(t - hit.HitT) <= 1e-4f && priority < hit.Priority)
                continue;
        }

        float hx = rayOrigin.x + rayDir.x * t;
        float hz = rayOrigin.z + rayDir.z * t;
        uint shape = uint(meta.y + 0.5f);
        bool inside = false;
        if (shape == kGE_GIWaterShapeUnbounded)
        {
            inside = true;
        }
        else if (shape == kGE_GIWaterShapeBox)
        {
            vec4 bounds = GE_GIWaterReadPlaneBounds(i);
            inside = abs(hx - bounds.x) <= bounds.z && abs(hz - bounds.y) <= bounds.w;
        }
        else if (shape == kGE_GIWaterShapePolygon)
        {
            vec4 bounds = GE_GIWaterReadPlaneBounds(i);
            if (hx >= bounds.x && hx <= bounds.z && hz >= bounds.y && hz <= bounds.w)
            {
                inside = GE_GIWaterPointInPolygon(hx, hz, uint(meta.z + 0.5f), uint(meta.w + 0.5f));
            }
        }

        if (inside)
        {
            hit.Hit = true;
            hit.HitT = t;
            hit.NormalWS = vec3(0.0f, ny, 0.0f);
            hit.BaseColor = vec3(colorPrio.x, colorPrio.y, colorPrio.z);
            hit.Priority = priority;
        }
    }

    return hit;
}
// GE_SHARED_GI_WATER_TRACE_END

#endif // GE_GI_WATER_TRACE_GLSL
