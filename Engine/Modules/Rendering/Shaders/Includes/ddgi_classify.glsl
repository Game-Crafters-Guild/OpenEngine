// DDGI probe classification for ddgi_classify.comp and ddgi_classify_sw.comp.
// Each invocation stores its ray's hit; after a barrier, invocation 0 calls GE_DDGIClassifyFindBackFaces, casts the
// far-side ray when GE_DDGIClassifyNeedsFarSideRay asks for it, then calls GE_DDGIClassifyProposeOffset.
// The instance of a hit is the tracer's own (the TLAS custom index, or the packed instance slot): one per GPUScene row.
// A back face of a single-sided surface is inside a solid; of a double-sided one, a surface unless back faces enclose the probe.
#ifndef GE_DDGI_CLASSIFY_GLSL
#define GE_DDGI_CLASSIFY_GLSL

#include "ddgi_common.glsl"

const uint GE_DDGI_CLASSIFY_RAYS = 32u;
const float GE_DDGI_CLASSIFY_BURIED_FRACTION = 0.25;
const float GE_DDGI_CLASSIFY_MAX_RELOCATE_CELL = 0.45;  // fraction of minCellWS
// Clearance a probe wants from the nearest front face, as a fraction of the
// cell. A probe closer than this steps away; a probe further than this walks
// its offset back toward the lattice point, so a relocation is reversible.
const float GE_DDGI_CLASSIFY_MIN_FRONTFACE_CELL = 0.2;
// A back-face hit with a cosine below this to the closest back-face hit lies beyond the probe: back faces enclose it.
// On the 32-ray set one flat sheet keeps its back-face hits within 114 degrees of the closest; a thin closed shell
// puts its far side past 157 degrees. -0.7 is about 135 degrees.
const float GE_DDGI_CLASSIFY_ENCLOSED_COS = -0.7;

// Marks a slot without a back-face hit in sClassifyBackInstance.
const uint GE_DDGI_CLASSIFY_NO_INSTANCE = 0xFFFFFFFFu;

// One slot per ray: xyz = ray direction, w = hit distance, or GE_DDGI_T_MAX
// when the ray made no hit of that kind. Each invocation writes only its own slot.
shared vec4 sClassifyFront[GE_DDGI_CLASSIFY_RAYS];      // front faces
shared vec4 sClassifySolidBack[GE_DDGI_CLASSIFY_RAYS];  // back faces of single-sided surfaces
shared vec4 sClassifySheetBack[GE_DDGI_CLASSIFY_RAYS];  // back faces of double-sided surfaces
// The tracer's instance of a back-face hit: the TLAS custom index (hardware) or the packed instance slot (software).
shared uint sClassifyBackInstance[GE_DDGI_CLASSIFY_RAYS];

void GE_DDGIClassifyStoreHit(uint ray, vec3 dir, float t, bool hit, bool frontFace, bool doubleSided, uint instance)
{
    vec4 none = vec4(0.0, 0.0, 0.0, GE_DDGI_T_MAX);
    vec4 slot = vec4(dir, t);
    sClassifyFront[ray] = (hit && frontFace) ? slot : none;
    sClassifySolidBack[ray] = (hit && !frontFace && !doubleSided) ? slot : none;
    sClassifySheetBack[ray] = (hit && !frontFace && doubleSided) ? slot : none;
    sClassifyBackInstance[ray] = (hit && !frontFace) ? instance : GE_DDGI_CLASSIFY_NO_INSTANCE;
}

// The back-face hits of the short rays, reduced once by invocation 0 after the barrier.
struct GE_DDGIClassifyBackFaces
{
    vec4 Closest;   // the closest back-face hit (lowest distance, then lowest ray); w = GE_DDGI_T_MAX if none
    bool SheetHit;  // a back-face hit on a double-sided surface exists
    bool Enclosed;  // a back-face hit lies on the far side of the probe from Closest
};

// A ray stores at most one of the two kinds, so the nearer of the two slots is that ray's back-face hit.
vec4 GE_DDGIClassifyBackHit(uint ray)
{
    vec4 solid = sClassifySolidBack[ray];
    vec4 sheet = sClassifySheetBack[ray];
    return solid.w < sheet.w ? solid : sheet;
}

GE_DDGIClassifyBackFaces GE_DDGIClassifyFindBackFaces()
{
    GE_DDGIClassifyBackFaces backFaces;
    backFaces.Closest = vec4(0.0, 0.0, 0.0, GE_DDGI_T_MAX);
    backFaces.SheetHit = false;
    backFaces.Enclosed = false;
    for (uint i = 0u; i < GE_DDGI_CLASSIFY_RAYS; ++i)
    {
        vec4 back = GE_DDGIClassifyBackHit(i);
        backFaces.SheetHit = backFaces.SheetHit || sClassifySheetBack[i].w < GE_DDGI_T_MAX;
        if (back.w < backFaces.Closest.w)
            backFaces.Closest = back;
    }
    for (uint i = 0u; i < GE_DDGI_CLASSIFY_RAYS; ++i)
    {
        vec4 back = GE_DDGIClassifyBackHit(i);
        bool opposite = dot(back.xyz, backFaces.Closest.xyz) < GE_DDGI_CLASSIFY_ENCLOSED_COS;
        backFaces.Enclosed = backFaces.Enclosed || (back.w < GE_DDGI_T_MAX && opposite);
    }
    return backFaces;
}

// True when a double-sided back-face hit exists and the short rays show no back face on the far side. The caller then
// casts one ray along `direction`, away from the closest back-face hit, with the trace's reach; it counts only
// instances for which GE_DDGIClassifyBackInstanceSeen is true and passes whether its closest such hit is a back face.
bool GE_DDGIClassifyNeedsFarSideRay(GE_DDGIClassifyBackFaces backFaces, out vec3 direction)
{
    direction = -backFaces.Closest.xyz;
    return backFaces.SheetHit && !backFaces.Enclosed;
}

// True when a short ray hit `instance` from behind. The far-side ray passes through every other instance, so a
// surface inside or under a closed solid, or a far surface that no short ray reached, does not decide for the solid.
bool GE_DDGIClassifyBackInstanceSeen(uint instance)
{
    bool seen = false;
    for (uint i = 0u; i < GE_DDGI_CLASSIFY_RAYS; ++i)
        seen = seen || sClassifyBackInstance[i] == instance;
    return seen;
}

// The offset the probe proposes from the stored hits, before the caller's crossing test; `buried` is true inside a
// solid. `farSideBackFace` is the result of the far-side ray (false when none was cast). Three branches: step out
// of the solid, step away from a crowding surface, or walk the offset back toward the lattice point once there is room.
vec3 GE_DDGIClassifyProposeOffset(vec3 prevOffset, float minCellWS, GE_DDGIClassifyBackFaces backFaces,
                                  bool farSideBackFace, out bool buried)
{
    uint solidCount = 0u;
    uint sheetCount = 0u;
    vec4 solidClosest = vec4(0.0, 0.0, 0.0, GE_DDGI_T_MAX);
    vec4 sheetClosest = vec4(0.0, 0.0, 0.0, GE_DDGI_T_MAX);
    vec4 sheetFarthest = vec4(0.0);
    vec4 frontClosest = vec4(0.0, 0.0, 0.0, GE_DDGI_T_MAX);
    vec4 frontFarthest = vec4(0.0);
    for (uint i = 0u; i < GE_DDGI_CLASSIFY_RAYS; ++i)
    {
        vec4 front = sClassifyFront[i];
        if (front.w < GE_DDGI_T_MAX)
        {
            if (front.w < frontClosest.w)
                frontClosest = front;
            if (front.w > frontFarthest.w)
                frontFarthest = front;
        }
        vec4 solid = sClassifySolidBack[i];
        if (solid.w < GE_DDGI_T_MAX)
        {
            ++solidCount;
            if (solid.w < solidClosest.w)
                solidClosest = solid;
        }
        vec4 sheet = sClassifySheetBack[i];
        if (sheet.w < GE_DDGI_T_MAX)
        {
            ++sheetCount;
            if (sheet.w < sheetClosest.w)
                sheetClosest = sheet;
            if (sheet.w > sheetFarthest.w)
                sheetFarthest = sheet;
        }
    }

    // Without a double-sided back-face hit this is the single-sided rule.
    uint backCount = solidCount;
    vec4 escape = solidClosest;
    if (sheetCount > 0u)
    {
        if (backFaces.Enclosed || farSideBackFace)
        {
            backCount += sheetCount;
            escape = backFaces.Closest;
        }
        else
        {
            if (sheetClosest.w < frontClosest.w)
                frontClosest = sheetClosest;
            if (sheetFarthest.w > frontFarthest.w)
                frontFarthest = sheetFarthest;
        }
    }

    buried = (float(backCount) / float(GE_DDGI_CLASSIFY_RAYS)) > GE_DDGI_CLASSIFY_BURIED_FRACTION;
    float maxRelocate = minCellWS * GE_DDGI_CLASSIFY_MAX_RELOCATE_CELL;
    float minFront = minCellWS * GE_DDGI_CLASSIFY_MIN_FRONTFACE_CELL;
    vec3 newOffset = prevOffset;
    if (buried && escape.w < GE_DDGI_T_MAX)
    {
        // Past the surface plus half the clearance, so the probe lands outside
        // rather than on the boundary.
        newOffset += escape.xyz * (escape.w + minFront * 0.5);
    }
    else if (frontClosest.w < minFront)
    {
        // Retreat along the farthest front-face ray, and only when it opposes
        // the crowding one: otherwise both directions are blocked.
        if (frontFarthest.w > 0.0 && dot(frontClosest.xyz, frontFarthest.xyz) <= 0.0)
            newOffset += frontFarthest.xyz * min(frontFarthest.w, minFront);
    }
    else if (frontClosest.w > minFront)
    {
        // Give back as much offset as the clearance allows, so a probe moved by
        // geometry that has since moved returns to its cell.
        float offsetLen = length(prevOffset);
        if (offsetLen > 1.0e-5)
            newOffset -= normalize(prevOffset) * min(frontClosest.w - minFront, offsetLen);
    }
    float newLen = length(newOffset);
    if (newLen > maxRelocate)
        newOffset *= maxRelocate / newLen;
    return GE_DDGIStableRelocation(prevOffset, newOffset, minCellWS);
}

#endif // GE_DDGI_CLASSIFY_GLSL
