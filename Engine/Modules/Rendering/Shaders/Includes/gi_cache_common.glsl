// Shared 2-SSBO SoA layout (56 B/cell), dual 32-bit hash, 8-slot linear probe,
// split-plane lookup, RGB9E5/fp16 packing, and radiance evaluation for GIWorldRadianceCache.
// Required macros before include: GE_GI_CACHE_{PARAMS,CHECK,PAYLOAD}_BINDING (optional: REQUESTS, WORKLIST, CHANGEBOX, GENCELLS, NONSTATIC_MASK).

#ifndef GE_GI_CACHE_COMMON_GLSL
#define GE_GI_CACHE_COMMON_GLSL

#include "ddgi_common.glsl"

const uint GE_GI_CACHE_EMPTY = 0u;
const uint GE_GI_CACHE_TOMBSTONE = 0xFFFFFFFFu;
const uint GE_GI_CACHE_INVALID_SLOT = 0xFFFFFFFFu;
const uint GE_GI_CACHE_PROBE_WINDOW = 8u;
const uint GE_GI_CACHE_PAYLOAD_PLANES = 13u;
const uint GE_GI_CACHE_MAX_LEVEL = 12u;
const float GE_GI_CACHE_SECTOR_SIZE = 1024.0;
const float GE_GI_CACHE_FINEST_CELL_SIZE = 0.25;
const float GE_GI_CACHE_FINEST_RANGE = 16.0;
// Maximum off-plane distance from a primary cell's surface, as a fraction of the cell size.
const float GE_GI_CACHE_PLANE_THICKNESS_CELLS = 0.25;
const float GE_GI_CACHE_PI = 3.14159265358979323846;

// Plane 4 flags (stored in bits 28..31 of Plane 4).
const uint GE_GI_CELL_FLAG_HAS_SIBLING = 1u;
const uint GE_GI_CELL_FLAG_UNTESTED_SPLIT = 2u;
const uint GE_GI_CELL_FLAG_SEES_MOVER_OR_MOVING_LIGHT = 4u;
const uint GE_GI_CELL_FLAG_IS_EMITTER = 8u;

// Plane 6 high-nibble control flags (bits 28..31 of Plane 6).
const uint GE_GI_P6_PENDING_LIGHT_RESET = 0x10000000u;
const uint GE_GI_P6_PENDING_BOUNCE_RESET = 0x20000000u;
const uint GE_GI_P6_STAMP_LIVE_GEN = 0x40000000u;
const uint GE_GI_P6_PAYLOAD_READY = 0x80000000u;
// Plane 6 mask covering sunVis (0..7), bounceN (8..15), and lightN (24..27): all zero before first shade.
const uint GE_GI_P6_UNSHADED_MASK = 0x0F00FFFFu;
// Maximum unread age (in frames) for a cache cell to count as recently read.
const uint GE_GI_CACHE_RECENT_READ_FRAMES = 16u;

// State flags packed into GICacheParams.uStateFlags.y.
const uint GE_GI_STATE_SUN_MODE_ACTIVE = 1u;
const uint GE_GI_STATE_SUN_JUMPED = 2u;
const uint GE_GI_STATE_USE_PROBE_TERM = 4u;
const uint GE_GI_STATE_HAS_MOVERS = 8u;
const uint GE_GI_STATE_HAS_FOLIAGE = 16u;
const uint GE_GI_STATE_ENABLE_SPLIT_TEST = 32u;
const uint GE_GI_STATE_HAS_NONSTATIC_MASK = 64u;

// Counter offsets inside one 32-uint slot of GICacheWorklists[0..63].
const uint GE_GI_COUNTER_SLOT_STRIDE = 32u;
const uint GE_GI_COUNTER_HEADER_UINTS = 64u;
const uint GE_GI_CNT_P0 = 0u;
const uint GE_GI_CNT_P1 = 1u;
const uint GE_GI_CNT_P2 = 2u;
const uint GE_GI_CNT_P3 = 3u;
const uint GE_GI_CNT_SPLIT_QUEUED = 4u;
const uint GE_GI_CNT_LIVE_CELLS = 5u;
const uint GE_GI_CNT_PENDING_SPLITS = 6u;
const uint GE_GI_CNT_SIBLING_COUNT = 7u;
const uint GE_GI_CNT_PENDING_RESETS = 8u;
const uint GE_GI_CNT_RECENT_READ_CELLS = 9u;
const uint GE_GI_CNT_TOMBSTONES_MARKED = 10u;
const uint GE_GI_CNT_TOMBSTONES_FREED = 11u;
const uint GE_GI_CNT_FULL_UPDATES = 12u;
const uint GE_GI_CNT_SUN_ONLY_UPDATES = 13u;
// Nominal ray budget: 4 rays per full update, 1 ray per sun-only update.
const uint GE_GI_CNT_RAYS_TRACED = 14u;
const uint GE_GI_CNT_SPLITS_FOUND = 15u;
const uint GE_GI_CNT_SPLITS_TESTED = 16u;
const uint GE_GI_CNT_LATE_SPLIT_RESETS = 17u;
const uint GE_GI_CNT_RECENTER_PRESERVED = 18u;
const uint GE_GI_CNT_RECENTER_EVICTED = 19u;
const uint GE_GI_CNT_REQUESTS_INGESTED = 20u;
const uint GE_GI_CNT_REQUESTS_INSERTED = 21u;
const uint GE_GI_CNT_FAILED_INSERTS = 22u;

// Request Meta.y bit flags.
const uint GE_GI_REQ_SUB_BIT = 0x10u;
const uint GE_GI_REQ_PREBAKED_BIT = 0x20u;
const uint GE_GI_REQ_EMITTER_BIT = 0x40u;

// Shade commit staging write mask bits (shared by gi_cache_shade.comp and gi_cache_commit.comp).
const uint GE_GI_SHADE_WRITE_FULL_PLANES = 1u;
const uint GE_GI_SHADE_WRITE_SUN_AND_P = 2u;
const uint GE_GI_SHADE_WRITE_CHANGE_STAMP = 4u;
const uint GE_GI_SHADE_WRITE_SET_MOVER = 8u;
const uint GE_GI_SHADE_WRITE_CLEAR_MOVER = 16u;

struct GE_GICacheShadeStaging
{
    uint Slot;
    uint WriteMask;
    uint Plane6;
    uint Plane7;
    uint Plane8;
    uint Plane9;
    uint Plane10;
    uint FrameStamp16;
};

struct GE_GICacheRequest
{
    vec4 PosAndNormalBody;  // xyz = anchor-relative pos, w = uintBitsToFloat(packedNormalBody)
    uvec4 Meta;             // x = instanceIdx (0xFFFFFFFF if prebaked), y = level|flags|(matOrRgb24<<8),
                            // z = packHalf2x16(uv), w = cellSizeBits or prebakedEmissionRGB9E5
};

struct GE_GIChangeBox
{
    vec4 MinAndStamp;  // xyz = min relative to anchorSector, w = uintBitsToFloat(frameStamp16)
    vec4 MaxAndPad;    // xyz = max relative to anchorSector, w = uintBitsToFloat(flags)
};

struct GE_GIGenerationCell
{
    ivec3 Cell;
    uint Generation;
};

layout(std140, set = 0, binding = GE_GI_CACHE_PARAMS_BINDING) uniform GICacheParamsBlock
{
    uvec4 uConfig;           // x=capacity, y=maxRequests, z=frameIndex, w=enabled
    uvec4 uBudgets;          // x=stillBudget, y=shadeBudget, z=splitBudget, w=scanCursor
    uvec4 uWorklistOffsets;  // x=p0Offset, y=p1Offset, z=p2Offset, w=p3Offset
    uvec4 uWorklistCaps;     // x=p0Cap, y=p1Cap, z=p2Cap, w=p3Cap
    uvec4 uQueueMeta;        // x=splitOffset, y=levelBias, z=changeBoxCount, w=genCellCount
    uvec4 uStateFlags;       // x=globalGen, y=stateFlags, z=evictAgeThreshold, w=counterSlotCur
    ivec4 uOriginSector;     // xyz=originSector, w=primarySunLightIndex (as int; -1 when none)
    ivec4 uAnchorSector;     // xyz=anchorSector
    ivec4 uPrevAnchorSector; // xyz=previous frame's anchorSector (for 1-frame-delayed requests)
    ivec4 uSectorDelta;      // xyz=newOriginSector - oldOriginSector
    vec4 uAnchorLocal;       // xyz=anchorLocal (rel anchorSector), w=baseCellSize (0.25)
    vec4 uSunDirWS;          // xyz=sun travel direction (toSun = -xyz), w=sunAngularSpeedDegPerSec
    vec4 uSunRadiance;       // rgb=sun color * intensity, w=bounceCap [8..32]
    vec4 uShadeParams;       // x=traceBiasWS, y=skyScale, z=radianceClamp, w=bounceIntensity
    uvec4 uMisc;             // x=frameStamp16, y=counterSlotPrev, z=totalLightCount, w=instanceCount
} GICacheParams;

#ifdef GE_GI_CACHE_CHECK_READONLY
layout(std430, set = 0, binding = GE_GI_CACHE_CHECK_BINDING) readonly coherent buffer GICacheCheck
{
    uint ge_giCacheCheck[];
};
#else
layout(std430, set = 0, binding = GE_GI_CACHE_CHECK_BINDING) coherent buffer GICacheCheck
{
    uint ge_giCacheCheck[];
};
#endif

#ifdef GE_GI_CACHE_PAYLOAD_READONLY
layout(std430, set = 0, binding = GE_GI_CACHE_PAYLOAD_BINDING) readonly coherent buffer GICachePayload
{
    uint ge_giCachePayload[];
};
#else
layout(std430, set = 0, binding = GE_GI_CACHE_PAYLOAD_BINDING) coherent buffer GICachePayload
{
    uint ge_giCachePayload[];
};
#endif

#ifdef GE_GI_CACHE_REQUESTS_BINDING
#ifdef GE_GI_CACHE_REQUESTS_READONLY
layout(std430, set = 0, binding = GE_GI_CACHE_REQUESTS_BINDING) readonly buffer GICacheRequests
{
    uvec4 ge_giCacheReqHeader[2];
    GE_GICacheRequest ge_giCacheRequests[];
};
#else
layout(std430, set = 0, binding = GE_GI_CACHE_REQUESTS_BINDING) buffer GICacheRequests
{
    uvec4 ge_giCacheReqHeader[2];
    GE_GICacheRequest ge_giCacheRequests[];
};
#endif
#endif

#ifdef GE_GI_CACHE_WORKLIST_BINDING
layout(std430, set = 0, binding = GE_GI_CACHE_WORKLIST_BINDING) buffer GICacheWorklists
{
    uint ge_giCacheWorklists[];
};
#endif

#ifdef GE_GI_CACHE_CHANGEBOX_BINDING
layout(std430, set = 0, binding = GE_GI_CACHE_CHANGEBOX_BINDING) readonly buffer GIChangeBoxes
{
    GE_GIChangeBox ge_giChangeBoxes[];
};
#endif

#ifdef GE_GI_CACHE_GENCELLS_BINDING
layout(std430, set = 0, binding = GE_GI_CACHE_GENCELLS_BINDING) readonly buffer GIGenerationCells
{
    GE_GIGenerationCell ge_giGenCells[];
};
#endif

#ifdef GE_GI_CACHE_NONSTATIC_MASK_BINDING
layout(std430, set = 0, binding = GE_GI_CACHE_NONSTATIC_MASK_BINDING) readonly buffer GICacheNonStaticMask
{
    uint ge_giCacheNonStaticMask[];
};

bool GE_GICacheIsNonStaticInstance(uint instanceIdx)
{
    if ((GICacheParams.uStateFlags.y & GE_GI_STATE_HAS_NONSTATIC_MASK) == 0u)
        return false;
    uint wordIdx = instanceIdx >> 5u;
    if (wordIdx >= uint(ge_giCacheNonStaticMask.length()))
        return false;
    return ((ge_giCacheNonStaticMask[wordIdx] >> (instanceIdx & 31u)) & 1u) != 0u;
}
#endif

// ---------------------------------------------------------------------------
// Packing & Unpacking (RGB9E5, Position, Normal+Body, Albedo+Level+Flags,
// Plane 6, Signed fp16 Bounce Residual, Split Plane)
// ---------------------------------------------------------------------------

// Bit-level IEEE-754 exponent check safe under Metal -ffast-math.
bool GE_GICacheIsNonFiniteVec3(vec3 v)
{
    return any(equal(floatBitsToUint(v) & uvec3(0x7F800000u), uvec3(0x7F800000u)));
}

vec3 GE_GICacheSafeNormalize(vec3 v, vec3 fallback)
{
    float lenSq = dot(v, v);
    return (lenSq > 1.0e-12) ? (v * inversesqrt(lenSq)) : fallback;
}

uint GE_PackRGB9E5(vec3 rgb)
{
    if (GE_GICacheIsNonFiniteVec3(rgb))
        rgb = vec3(0.0);
    vec3 c = clamp(rgb, vec3(0.0), vec3(65408.0));
    float maxC = max(c.r, max(c.g, c.b));
    if (maxC <= 0.0)
        return 0u;
    int expShared = max(-16, int(floor(log2(maxC)))) + 16;
    expShared = clamp(expShared, 0, 31);
    float denom = exp2(float(expShared - 24));
    int maxM = int(floor(maxC / denom + 0.5));
    if (maxM == 512)
    {
        expShared = min(expShared + 1, 31);
        denom = exp2(float(expShared - 24));
    }
    uint rm = uint(clamp(int(floor(c.r / denom + 0.5)), 0, 511));
    uint gm = uint(clamp(int(floor(c.g / denom + 0.5)), 0, 511));
    uint bm = uint(clamp(int(floor(c.b / denom + 0.5)), 0, 511));
    return rm | (gm << 9u) | (bm << 18u) | (uint(expShared) << 27u);
}

vec3 GE_UnpackRGB9E5(uint p)
{
    int expShared = int(p >> 27u) - 24;
    float scale = exp2(float(expShared));
    return vec3(float(p & 0x1FFu), float((p >> 9u) & 0x1FFu), float((p >> 18u) & 0x1FFu)) * scale;
}

uint GE_GICacheNormalBin(vec3 n)
{
    vec3 a = abs(n);
    if (a.x >= a.y && a.x >= a.z)
        return n.x >= 0.0 ? 0u : 1u;
    if (a.y >= a.z)
        return n.y >= 0.0 ? 2u : 3u;
    return n.z >= 0.0 ? 4u : 5u;
}

float GE_GICacheCellSize(uint level)
{
    return GICacheParams.uAnchorLocal.w * exp2(float(min(level, GE_GI_CACHE_MAX_LEVEL)));
}

uint GE_GICacheLevelForDistance(float dist, uint levelBias)
{
    uint lvl = 0u;
    if (dist > GE_GI_CACHE_FINEST_RANGE)
        lvl = uint(floor(log2(dist / GE_GI_CACHE_FINEST_RANGE))) + 1u;
    return min(lvl + levelBias, GE_GI_CACHE_MAX_LEVEL);
}

uint GE_GICacheLevelForHit(vec3 hitPosRelAnchor, float hitT)
{
    float dist = length(hitPosRelAnchor - GICacheParams.uAnchorLocal.xyz);
    uint lvl = GE_GICacheLevelForDistance(dist, GICacheParams.uQueueMeta.y);
    // Short-ray corner rule: a ray shorter than the cell at its hit uses the finest level.
    if (hitT > 0.0 && hitT < GE_GICacheCellSize(lvl))
        lvl = 0u;
    return lvl;
}

// Splits a position relative to `anchorSector` into (sectorOffset from table origin, local in [0, 1024)).
void GE_GICacheSplitPositionFromAnchor(vec3 posRelAnchor, ivec3 anchorSector, out ivec3 outSectorOffset,
                                       out vec3 outLocalInSector)
{
    ivec3 anchorMinusOrigin = anchorSector - GICacheParams.uOriginSector.xyz;
    ivec3 relSec = ivec3(floor(posRelAnchor / GE_GI_CACHE_SECTOR_SIZE));
    vec3 local = posRelAnchor - vec3(relSec) * GE_GI_CACHE_SECTOR_SIZE;
    if (local.x >= GE_GI_CACHE_SECTOR_SIZE) { relSec.x += 1; local.x -= GE_GI_CACHE_SECTOR_SIZE; }
    if (local.y >= GE_GI_CACHE_SECTOR_SIZE) { relSec.y += 1; local.y -= GE_GI_CACHE_SECTOR_SIZE; }
    if (local.z >= GE_GI_CACHE_SECTOR_SIZE) { relSec.z += 1; local.z -= GE_GI_CACHE_SECTOR_SIZE; }
    if (local.x < 0.0) { relSec.x -= 1; local.x += GE_GI_CACHE_SECTOR_SIZE; }
    if (local.y < 0.0) { relSec.y -= 1; local.y += GE_GI_CACHE_SECTOR_SIZE; }
    if (local.z < 0.0) { relSec.z -= 1; local.z += GE_GI_CACHE_SECTOR_SIZE; }
    outSectorOffset = anchorMinusOrigin + relSec;
    outLocalInSector = clamp(local, vec3(0.0), vec3(GE_GI_CACHE_SECTOR_SIZE - 1.0e-4));
}

// Splits a current-frame anchor-relative position into (sectorOffset from table origin, local in [0, 1024)).
void GE_GICacheSplitPosition(vec3 posRelAnchor, out ivec3 outSectorOffset, out vec3 outLocalInSector)
{
    GE_GICacheSplitPositionFromAnchor(posRelAnchor, GICacheParams.uAnchorSector.xyz, outSectorOffset,
                                      outLocalInSector);
}

uint GE_GICachePackPosAxis(int sectorOffset, float localInSector)
{
    uint secBits = uint(clamp(sectorOffset, -512, 511) + 512) & 0x3FFu;
    uint locBits = uint(clamp(floor(localInSector * (4194304.0 / GE_GI_CACHE_SECTOR_SIZE)), 0.0, 4194303.0));
    return (secBits << 22u) | locBits;
}

void GE_GICacheUnpackPosAxis(uint word, out int outSectorOffset, out float outLocalInSector)
{
    outSectorOffset = int(word >> 22u) - 512;
    outLocalInSector = (float(word & 0x3FFFFFu) + 0.5) * (GE_GI_CACHE_SECTOR_SIZE / 4194304.0);
}

void GE_GICacheUnpackPosition(uint slot, uint capacity, out ivec3 outSectorOffset, out vec3 outLocalInSector,
                              out vec3 outPosRelAnchor)
{
    uint w0 = ge_giCachePayload[0u * capacity + slot];
    uint w1 = ge_giCachePayload[1u * capacity + slot];
    uint w2 = ge_giCachePayload[2u * capacity + slot];
    GE_GICacheUnpackPosAxis(w0, outSectorOffset.x, outLocalInSector.x);
    GE_GICacheUnpackPosAxis(w1, outSectorOffset.y, outLocalInSector.y);
    GE_GICacheUnpackPosAxis(w2, outSectorOffset.z, outLocalInSector.z);
    ivec3 secRelAnchor = (GICacheParams.uOriginSector.xyz - GICacheParams.uAnchorSector.xyz) + outSectorOffset;
    outPosRelAnchor = vec3(secRelAnchor) * GE_GI_CACHE_SECTOR_SIZE + outLocalInSector;
}

// Packs octahedral surface normal (24 bits) and bodyId (8 bits).
// bodyId is the 8-bit rigid-body frame index reserved for per-body local-frame cell keys
// (0 = world static frame; non-zero populated when moving-body/planet local-frame registration runs).
uint GE_GICachePackNormalBody(vec3 normalWS, uint bodyId)
{
    vec2 oct = GE_OctEncode(GE_GICacheSafeNormalize(normalWS, vec3(0.0, 1.0, 0.0)));
    uint ox = uint(clamp(round(oct.x * 4095.0), 0.0, 4095.0));
    uint oy = uint(clamp(round(oct.y * 4095.0), 0.0, 4095.0));
    return ox | (oy << 12u) | ((bodyId & 0xFFu) << 24u);
}

void GE_GICacheUnpackNormalBody(uint word, out vec3 outNormalWS, out uint outBodyId)
{
    vec2 oct = vec2(float(word & 0xFFFu), float((word >> 12u) & 0xFFFu)) * (1.0 / 4095.0);
    outNormalWS = GE_OctDecode(oct);
    outBodyId = (word >> 24u) & 0xFFu;
}

uint GE_GICachePackDiffuseLevelFlags(vec3 diffuse, uint level, uint flags)
{
    uint r = uint(clamp(round(diffuse.r * 255.0), 0.0, 255.0));
    uint g = uint(clamp(round(diffuse.g * 255.0), 0.0, 255.0));
    uint b = uint(clamp(round(diffuse.b * 255.0), 0.0, 255.0));
    return r | (g << 8u) | (b << 16u) | ((level & 0xFu) << 24u) | ((flags & 0xFu) << 28u);
}

void GE_GICacheUnpackDiffuseLevelFlags(uint word, out vec3 outDiffuse, out uint outLevel, out uint outFlags)
{
    outDiffuse = vec3(float(word & 0xFFu), float((word >> 8u) & 0xFFu), float((word >> 16u) & 0xFFu)) * (1.0 / 255.0);
    outLevel = (word >> 24u) & 0xFu;
    outFlags = (word >> 28u) & 0xFu;
}

uint GE_GICachePackPlane6(float sunVis, uint bounceN, uint gen8, uint lightN, uint ctrlFlags)
{
    uint sv = uint(clamp(round(sunVis * 255.0), 0.0, 255.0));
    return sv | ((bounceN & 0xFFu) << 8u) | ((gen8 & 0xFFu) << 16u) | ((lightN & 0xFu) << 24u) |
           (ctrlFlags & 0xF0000000u);
}

void GE_GICacheUnpackPlane6(uint word, out float outSunVis, out uint outBounceN, out uint outGen8,
                            out uint outLightN, out uint outCtrlFlags)
{
    outSunVis = float(word & 0xFFu) * (1.0 / 255.0);
    outBounceN = (word >> 8u) & 0xFFu;
    outGen8 = (word >> 16u) & 0xFFu;
    outLightN = (word >> 24u) & 0xFu;
    outCtrlFlags = word & 0xF0000000u;
}

bool GE_GICacheIsUnshaded(uint plane6)
{
    return (plane6 & GE_GI_P6_UNSHADED_MASK) == 0u;
}

void GE_GICachePackBounceResidual(vec3 residual, uint lastResetStamp, out uint outPlane8, out uint outPlane9)
{
    if (GE_GICacheIsNonFiniteVec3(residual))
        residual = vec3(0.0);
    vec3 clamped = clamp(residual, vec3(-65000.0), vec3(65000.0));
    outPlane8 = packHalf2x16(clamped.rg);
    outPlane9 = (packHalf2x16(vec2(clamped.b, 0.0)) & 0xFFFFu) | ((lastResetStamp & 0xFFFFu) << 16u);
}

void GE_GICacheUnpackBounceResidual(uint plane8, uint plane9, out vec3 outResidual, out uint outLastResetStamp)
{
    vec2 rg = unpackHalf2x16(plane8);
    float b = unpackHalf2x16(plane9 & 0xFFFFu).x;
    outResidual = vec3(rg, b);
    outLastResetStamp = (plane9 >> 16u) & 0xFFFFu;
}

// Packs split plane (normal pointing toward primary cell side, signed dist from cell center).
// Biased distance in [1..4095] guarantees a packed split plane is never 0u (0u means unsplit).
uint GE_GICachePackSplitPlane(vec3 splitNormalWS, float signedDistFromCenter, float cellSize)
{
    vec2 oct = GE_OctEncode(GE_GICacheSafeNormalize(splitNormalWS, vec3(0.0, 1.0, 0.0)));
    uint nx = uint(clamp(round(oct.x * 1023.0), 0.0, 1023.0));
    uint ny = uint(clamp(round(oct.y * 1023.0), 0.0, 1023.0));
    float stepUnit = max(cellSize * (1.0 / 2048.0), 1.0e-6);
    int qd = clamp(int(round(signedDistFromCenter / stepUnit)), -2047, 2047);
    return nx | (ny << 10u) | (uint(qd + 2048) << 20u);
}

void GE_GICacheUnpackSplitPlane(uint word, float cellSize, out vec3 outNormalWS, out float outDistFromCenter)
{
    vec2 oct = vec2(float(word & 0x3FFu), float((word >> 10u) & 0x3FFu)) * (1.0 / 1023.0);
    outNormalWS = GE_OctDecode(oct);
    outDistFromCenter = float(int(word >> 20u) - 2048) * (cellSize * (1.0 / 2048.0));
}

// ---------------------------------------------------------------------------
// Lossless 115-bit Key + Independent Dual 32-bit Hash
// ---------------------------------------------------------------------------

// Packs the 115-bit cell key: bodyId (8-bit rigid-body local-frame index, 0 = world static frame),
// level (4b), normalBin (3b), subBit (1b), absSector (3x21b), and localCell (3x12b).
uvec4 GE_GICachePackKeyWords(uint bodyId, uint level, uint normalBin, uint subBit, ivec3 absSector,
                             uvec3 localCell)
{
    uint sx = uint(absSector.x) & 0x1FFFFFu;
    uint sy = uint(absSector.y) & 0x1FFFFFu;
    uint sz = uint(absSector.z) & 0x1FFFFFu;
    uint lx = localCell.x & 0xFFFu;
    uint ly = localCell.y & 0xFFFu;
    uint lz = localCell.z & 0xFFFu;

    uint w0 = (bodyId & 0xFFu) | ((level & 0xFu) << 8u) | ((normalBin & 0x7u) << 12u) |
              ((subBit & 1u) << 15u) | (lx << 16u) | ((ly & 0xFu) << 28u);
    uint w1 = ((ly >> 4u) & 0xFFu) | (lz << 8u) | ((sx & 0xFFFu) << 20u);
    uint w2 = ((sx >> 12u) & 0x1FFu) | (sy << 9u) | ((sz & 0x3u) << 30u);
    uint w3 = (sz >> 2u) & 0x7FFFFu;
    return uvec4(w0, w1, w2, w3);
}

uint GE_GICacheMix32A(uint x)
{
    x ^= x >> 16u;
    x *= 0x7FEB352Du;
    x ^= x >> 15u;
    x *= 0x846CA68Bu;
    x ^= x >> 16u;
    return x;
}

uint GE_GICacheMix32B(uint x)
{
    x ^= x >> 17u;
    x *= 0xED5AD4BBu;
    x ^= x >> 11u;
    x *= 0xAC4C1B51u;
    x ^= x >> 15u;
    x *= 0x31848BABu;
    x ^= x >> 14u;
    return x;
}

uint GE_GICacheSanitizeCheckHash(uint h)
{
    if (h == GE_GI_CACHE_EMPTY || h == GE_GI_CACHE_TOMBSTONE)
        return 1u;
    return h;
}

void GE_GICacheHashKey(uvec4 keyWords, out uint outHash1, out uint outCheckHash)
{
    uint h1 = 0x9E3779B9u;
    h1 = GE_GICacheMix32A(h1 ^ keyWords.x);
    h1 = GE_GICacheMix32A(h1 ^ keyWords.y);
    h1 = GE_GICacheMix32A(h1 ^ keyWords.z);
    h1 = GE_GICacheMix32A(h1 ^ keyWords.w);

    uint h2 = 0x85EBCA6Bu;
    h2 = GE_GICacheMix32B(h2 ^ keyWords.w);
    h2 = GE_GICacheMix32B(h2 ^ keyWords.z);
    h2 = GE_GICacheMix32B(h2 ^ keyWords.y);
    h2 = GE_GICacheMix32B(h2 ^ keyWords.x);

    outHash1 = h1;
    outCheckHash = GE_GICacheSanitizeCheckHash(h2);
}

void GE_GICacheComputeKeyFullFromAnchor(vec3 posRelAnchor, ivec3 anchorSector, vec3 normalWS, uint level,
                                        uint bodyId, uint subBit, out uint outHash1, out uint outCheckHash,
                                        out ivec3 outStoreSecOff, out vec3 outStoreLocInSec,
                                        out ivec3 outKeySecOff, out vec3 outKeyLocInSec, out uvec3 outLocalCell)
{
    // Store exact surface position, but offset the cell-key lookup by 1 mm along the surface normal
    // so hits on axis-aligned cell boundaries never split across two cells due to 1-ULP ray noise.
    vec3 safeNormal = GE_GICacheSafeNormalize(normalWS, vec3(0.0, 1.0, 0.0));
    GE_GICacheSplitPositionFromAnchor(posRelAnchor, anchorSector, outStoreSecOff, outStoreLocInSec);
    GE_GICacheSplitPositionFromAnchor(posRelAnchor + safeNormal * 0.001, anchorSector, outKeySecOff, outKeyLocInSec);
    ivec3 absSector = GICacheParams.uOriginSector.xyz + outKeySecOff;
    float cellSize = GE_GICacheCellSize(level);
    uint maxCell = (4096u >> min(level, GE_GI_CACHE_MAX_LEVEL)) - 1u;
    outLocalCell = uvec3(clamp(ivec3(floor(outKeyLocInSec / cellSize)), ivec3(0), ivec3(int(maxCell))));
    uint normalBin = GE_GICacheNormalBin(safeNormal);
    uvec4 kw = GE_GICachePackKeyWords(bodyId, level, normalBin, subBit, absSector, outLocalCell);
    GE_GICacheHashKey(kw, outHash1, outCheckHash);
}

void GE_GICacheComputeKeyFull(vec3 posRelAnchor, vec3 normalWS, uint level, uint bodyId, uint subBit,
                              out uint outHash1, out uint outCheckHash,
                              out ivec3 outStoreSecOff, out vec3 outStoreLocInSec,
                              out ivec3 outKeySecOff, out vec3 outKeyLocInSec, out uvec3 outLocalCell)
{
    GE_GICacheComputeKeyFullFromAnchor(posRelAnchor, GICacheParams.uAnchorSector.xyz, normalWS, level,
                                       bodyId, subBit, outHash1, outCheckHash,
                                       outStoreSecOff, outStoreLocInSec, outKeySecOff, outKeyLocInSec,
                                       outLocalCell);
}

void GE_GICacheComputeKey(vec3 posRelAnchor, vec3 normalWS, uint level, uint bodyId, uint subBit,
                          out uint outHash1, out uint outCheckHash, out ivec3 outSectorOffset,
                          out vec3 outLocalInSector, out uvec3 outLocalCell)
{
    ivec3 keySecOff;
    vec3 keyLocInSec;
    GE_GICacheComputeKeyFull(posRelAnchor, normalWS, level, bodyId, subBit,
                             outHash1, outCheckHash, outSectorOffset, outLocalInSector,
                             keySecOff, keyLocInSec, outLocalCell);
}

// 8-slot linear probe lookup. Never stops early on 0u: tombstones freed on frame N+1 can leave
// empty slots ahead of live entries inside the 8-slot window.
uint GE_GICacheFindSlot(uint hash1, uint checkHash, uint capacity)
{
    uint mask = capacity - 1u;
    uint baseSlot = hash1 & mask;
    for (uint p = 0u; p < GE_GI_CACHE_PROBE_WINDOW; ++p)
    {
        uint slot = (baseSlot + p) & mask;
        if (ge_giCacheCheck[slot] == checkHash)
            return slot;
    }
    return GE_GI_CACHE_INVALID_SLOT;
}

#ifndef GE_GI_CACHE_CHECK_READONLY
// Concurrent 32-bit atomicCompSwap insert into an 8-slot linear probe window.
// Scans all 8 slots for an existing match first so freed tombstones ahead of an entry never duplicate it.
uint GE_GICacheFindOrInsertSlot(uint hash1, uint checkHash, uint capacity, out bool outInserted)
{
    outInserted = false;
    uint mask = capacity - 1u;
    uint baseSlot = hash1 & mask;

    for (uint p = 0u; p < GE_GI_CACHE_PROBE_WINDOW; ++p)
    {
        uint slot = (baseSlot + p) & mask;
        if (ge_giCacheCheck[slot] == checkHash)
            return slot;
    }

    for (uint p = 0u; p < GE_GI_CACHE_PROBE_WINDOW; ++p)
    {
        uint slot = (baseSlot + p) & mask;
        uint prev = atomicCompSwap(ge_giCacheCheck[slot], GE_GI_CACHE_EMPTY, checkHash);
        if (prev == GE_GI_CACHE_EMPTY)
        {
            outInserted = true;
            return slot;
        }
        if (prev == checkHash)
        {
            outInserted = false;
            return slot;
        }
    }
    return GE_GI_CACHE_INVALID_SLOT;
}
#endif

// Looks up primary cell (subBit=0) with normal agreement (dot >= 0.5) and split-plane side test.
// If primary fails either test, routes to sibling (subBit=1). Returns GE_GI_CACHE_INVALID_SLOT on miss
// and sets outNeedSubBit (0 or 1) and outPrimarySlot (if primary exists).
uint GE_GICacheLookupWithSplit(vec3 posRelAnchor, vec3 normalWS, uint level, uint bodyId, uint capacity,
                               out uint outNeedSubBit, out uint outPrimarySlot)
{
    outNeedSubBit = 0u;
    outPrimarySlot = GE_GI_CACHE_INVALID_SLOT;

    uint h1, chk;
    ivec3 secOff, keySecOff;
    vec3 locInSec, keyLocInSec;
    uvec3 locCell;
    GE_GICacheComputeKeyFull(posRelAnchor, normalWS, level, bodyId, 0u, h1, chk,
                             secOff, locInSec, keySecOff, keyLocInSec, locCell);

    uint primarySlot = GE_GICacheFindSlot(h1, chk, capacity);
    if (primarySlot == GE_GI_CACHE_INVALID_SLOT)
        return GE_GI_CACHE_INVALID_SLOT;

    outPrimarySlot = primarySlot;
#ifdef GE_GI_CACHE_PAYLOAD_READONLY
    uint p6 = ge_giCachePayload[6u * capacity + primarySlot];
#else
    uint p6 = atomicOr(ge_giCachePayload[6u * capacity + primarySlot], 0u);
#endif
    memoryBarrierBuffer();
    if ((p6 & GE_GI_P6_PAYLOAD_READY) == 0u)
        return GE_GI_CACHE_INVALID_SLOT;

    vec3 entryNormal;
    uint entryBody;
    GE_GICacheUnpackNormalBody(ge_giCachePayload[3u * capacity + primarySlot], entryNormal, entryBody);
    bool normalOk = dot(normalWS, entryNormal) >= 0.5;

    float cellSize = GE_GICacheCellSize(level);
    vec3 posInKeySec = locInSec + vec3(secOff - keySecOff) * GE_GI_CACHE_SECTOR_SIZE;

    ivec3 entrySecOff;
    vec3 entryLocInSec;
    GE_GICacheUnpackPosAxis(ge_giCachePayload[0u * capacity + primarySlot], entrySecOff.x, entryLocInSec.x);
    GE_GICacheUnpackPosAxis(ge_giCachePayload[1u * capacity + primarySlot], entrySecOff.y, entryLocInSec.y);
    GE_GICacheUnpackPosAxis(ge_giCachePayload[2u * capacity + primarySlot], entrySecOff.z, entryLocInSec.z);
    vec3 entryPosInKeySec = entryLocInSec + vec3(entrySecOff - keySecOff) * GE_GI_CACHE_SECTOR_SIZE;
    bool planeOk = abs(dot(posInKeySec - entryPosInKeySec, entryNormal)) <=
                   GE_GI_CACHE_PLANE_THICKNESS_CELLS * cellSize;

    bool sideOk = true;
    uint plane12 = ge_giCachePayload[12u * capacity + primarySlot];
    if (plane12 != 0u)
    {
        vec3 splitN;
        float splitD;
        GE_GICacheUnpackSplitPlane(plane12, cellSize, splitN, splitD);
        vec3 cellCenterInSec = (vec3(locCell) + vec3(0.5)) * cellSize;
        sideOk = dot(splitN, posInKeySec - cellCenterInSec) >= splitD;
    }

    if (normalOk && planeOk && sideOk)
        return primarySlot;

    // Route to sibling (subBit = 1).
    outNeedSubBit = 1u;
    uint sibH1, sibChk;
    ivec3 absSector = GICacheParams.uOriginSector.xyz + keySecOff;
    uvec4 sibKw = GE_GICachePackKeyWords(bodyId, level, GE_GICacheNormalBin(normalWS), 1u, absSector, locCell);
    GE_GICacheHashKey(sibKw, sibH1, sibChk);
    uint sibSlot = GE_GICacheFindSlot(sibH1, sibChk, capacity);
    if (sibSlot == GE_GI_CACHE_INVALID_SLOT)
        return GE_GI_CACHE_INVALID_SLOT;
#ifdef GE_GI_CACHE_PAYLOAD_READONLY
    uint sibP6 = ge_giCachePayload[6u * capacity + sibSlot];
#else
    uint sibP6 = atomicOr(ge_giCachePayload[6u * capacity + sibSlot], 0u);
#endif
    memoryBarrierBuffer();
    if ((sibP6 & GE_GI_P6_PAYLOAD_READY) == 0u)
        return GE_GI_CACHE_INVALID_SLOT;
    return sibSlot;
}

// Evaluates outgoing radiance (E/PI folded into diffuse * irradiance) at a ready cache cell
// using the caller's current-frame sun direction, radiance, and post-average bounce shaping.
vec3 GE_GICacheEvaluateRadiance(uint slot, uint capacity, vec3 sunDirWS, vec3 sunRadiance,
                                float bounceIntensity, float radianceClamp)
{
    vec3 normalWS;
    uint bodyId;
    GE_GICacheUnpackNormalBody(ge_giCachePayload[3u * capacity + slot], normalWS, bodyId);

    vec3 diffuse;
    uint level, flags;
    GE_GICacheUnpackDiffuseLevelFlags(ge_giCachePayload[4u * capacity + slot], diffuse, level, flags);

    vec3 emission = GE_UnpackRGB9E5(ge_giCachePayload[5u * capacity + slot]);

    float sunVis;
    uint bounceN, gen8, lightN, ctrlFlags;
    GE_GICacheUnpackPlane6(ge_giCachePayload[6u * capacity + slot], sunVis, bounceN, gen8, lightN, ctrlFlags);

    vec3 lightMean = GE_UnpackRGB9E5(ge_giCachePayload[7u * capacity + slot]);
    vec3 bounceResidual;
    uint lastResetStamp;
    GE_GICacheUnpackBounceResidual(ge_giCachePayload[8u * capacity + slot],
                                   ge_giCachePayload[9u * capacity + slot], bounceResidual, lastResetStamp);
    vec3 probeTermP = GE_UnpackRGB9E5(ge_giCachePayload[10u * capacity + slot]);

    float ndotlSun = max(dot(normalWS, GE_GICacheSafeNormalize(-sunDirWS, vec3(0.0, 1.0, 0.0))), 0.0);
    vec3 safeSunRad = GE_GICacheIsNonFiniteVec3(sunRadiance) ? vec3(0.0) : max(sunRadiance, vec3(0.0));
    vec3 sunIrradianceOverPi = sunVis * safeSunRad * (ndotlSun / GE_GI_CACHE_PI);
    vec3 directRadiance = diffuse * (sunIrradianceOverPi + lightMean);
    vec3 incomingBounce = (bounceN == 0u) ? probeTermP : max(vec3(0.0), bounceResidual + probeTermP);
    vec3 bounceRadiance = GE_DDGIShapeBounce(diffuse, bounceIntensity, incomingBounce, radianceClamp);

    return emission + directRadiance + bounceRadiance;
}

#if defined(GE_GI_CACHE_REQUESTS_BINDING) && !defined(GE_GI_CACHE_REQUESTS_READONLY)
void GE_GICacheEnqueueRequest(vec3 posRelAnchor, vec3 normalWS, uint bodyId, uint level, uint subBit,
                              uint instanceIndex, uint materialIndex, vec2 hitUV, float cellSize,
                              bool isEmitter, bool isPrebaked, vec3 prebakedDiffuse, vec3 prebakedEmission)
{
    uint writeSlot = GICacheParams.uStateFlags.w & 1u;
    uint maxReqs = GICacheParams.uConfig.y;
    uint idx = atomicAdd(ge_giCacheReqHeader[0][writeSlot], 1u);
    if (idx >= maxReqs)
    {
        atomicAdd(ge_giCacheReqHeader[0][2u + writeSlot], 1u);
        return;
    }

    GE_GICacheRequest req;
    req.PosAndNormalBody = vec4(posRelAnchor, uintBitsToFloat(GE_GICachePackNormalBody(normalWS, bodyId)));
    req.Meta.x = isPrebaked ? 0xFFFFFFFFu : instanceIndex;

    uint metaFlags = (level & 0xFu) | ((subBit & 1u) << 4u);
    if (isPrebaked)
        metaFlags |= GE_GI_REQ_PREBAKED_BIT;
    if (isEmitter)
        metaFlags |= GE_GI_REQ_EMITTER_BIT;

    if (isPrebaked)
    {
        uint r = uint(clamp(round(prebakedDiffuse.r * 255.0), 0.0, 255.0));
        uint g = uint(clamp(round(prebakedDiffuse.g * 255.0), 0.0, 255.0));
        uint b = uint(clamp(round(prebakedDiffuse.b * 255.0), 0.0, 255.0));
        uint rgb24 = r | (g << 8u) | (b << 16u);
        req.Meta.y = metaFlags | (rgb24 << 8u);
        req.Meta.z = 0u;
        req.Meta.w = GE_PackRGB9E5(prebakedEmission);
    }
    else
    {
        req.Meta.y = metaFlags | ((materialIndex & 0xFFFFFFu) << 8u);
        req.Meta.z = packHalf2x16(hitUV);
        req.Meta.w = floatBitsToUint(cellSize);
    }
    ge_giCacheRequests[idx] = req;
}
#endif

#ifndef GE_GI_CACHE_PAYLOAD_READONLY
// Initializes all 13 payload planes for a newly inserted slot, publishing Plane 6 atomically last.
void GE_GICacheWriteNewCell(uint slot, uint capacity, ivec3 sectorOffset, vec3 localInSector,
                            vec3 normalWS, uint bodyId, vec3 diffuse, vec3 emission, uint level,
                            uint flags4, uint gen8, vec3 initialProbeTermP, uint frameStamp16,
                            uint extraCtrlFlags)
{
    ge_giCachePayload[0u * capacity + slot] = GE_GICachePackPosAxis(sectorOffset.x, localInSector.x);
    ge_giCachePayload[1u * capacity + slot] = GE_GICachePackPosAxis(sectorOffset.y, localInSector.y);
    ge_giCachePayload[2u * capacity + slot] = GE_GICachePackPosAxis(sectorOffset.z, localInSector.z);
    ge_giCachePayload[3u * capacity + slot] = GE_GICachePackNormalBody(normalWS, bodyId);
    ge_giCachePayload[4u * capacity + slot] = GE_GICachePackDiffuseLevelFlags(diffuse, level, flags4);
    ge_giCachePayload[5u * capacity + slot] = GE_PackRGB9E5(emission);
    ge_giCachePayload[7u * capacity + slot] = 0u;  // lightMean = 0
    uint p8, p9;
    GE_GICachePackBounceResidual(vec3(0.0), frameStamp16, p8, p9);
    ge_giCachePayload[8u * capacity + slot] = p8;
    ge_giCachePayload[9u * capacity + slot] = p9;
    ge_giCachePayload[10u * capacity + slot] = GE_PackRGB9E5(initialProbeTermP);
    ge_giCachePayload[11u * capacity + slot] = (frameStamp16 & 0xFFFFu) | ((frameStamp16 & 0xFFFFu) << 16u);
    ge_giCachePayload[12u * capacity + slot] = 0u;  // unsplit
    memoryBarrierBuffer();
    atomicExchange(ge_giCachePayload[6u * capacity + slot],
                   GE_GICachePackPlane6(0.0, 0u, gen8, 0u, GE_GI_P6_PAYLOAD_READY | extraCtrlFlags));
}
#endif

#ifdef GE_GI_CACHE_CHANGEBOX_BINDING
// True when 16-bit frame stamp `a` is strictly newer than `b` under 32,768-frame wrap semantics.
bool GE_GICacheStampNewer(uint a16, uint b16)
{
    uint diff = (a16 - b16) & 0xFFFFu;
    return diff > 0u && diff < 32768u;
}

bool GE_GICachePointInsideNewerBox(vec3 posRelAnchor, uint sinceStamp16)
{
    uint count = GICacheParams.uQueueMeta.z;
    for (uint i = 0u; i < count; ++i)
    {
        GE_GIChangeBox box = ge_giChangeBoxes[i];
        uint boxStamp = floatBitsToUint(box.MinAndStamp.w) & 0xFFFFu;
        if (!GE_GICacheStampNewer(boxStamp, sinceStamp16))
            continue;
        if (all(greaterThanEqual(posRelAnchor, box.MinAndStamp.xyz)) &&
            all(lessThanEqual(posRelAnchor, box.MaxAndPad.xyz)))
        {
            return true;
        }
    }
    return false;
}

bool GE_GICacheSegmentCrossesNewerBox(vec3 p0, vec3 p1, uint sinceStamp16)
{
    uint count = GICacheParams.uQueueMeta.z;
    if (count == 0u)
        return false;
    vec3 dir = p1 - p0;
    vec3 invDir = vec3(abs(dir.x) > 1.0e-8 ? 1.0 / dir.x : 1.0e30,
                       abs(dir.y) > 1.0e-8 ? 1.0 / dir.y : 1.0e30,
                       abs(dir.z) > 1.0e-8 ? 1.0 / dir.z : 1.0e30);
    for (uint i = 0u; i < count; ++i)
    {
        GE_GIChangeBox box = ge_giChangeBoxes[i];
        uint boxStamp = floatBitsToUint(box.MinAndStamp.w) & 0xFFFFu;
        if (!GE_GICacheStampNewer(boxStamp, sinceStamp16))
            continue;
        vec3 t0 = (box.MinAndStamp.xyz - p0) * invDir;
        vec3 t1 = (box.MaxAndPad.xyz - p0) * invDir;
        vec3 tmin = min(t0, t1);
        vec3 tmax = max(t0, t1);
        float enterT = max(max(tmin.x, tmin.y), max(tmin.z, 0.0));
        float exitT = min(min(tmax.x, tmax.y), min(tmax.z, 1.0));
        if (enterT <= exitT)
            return true;
    }
    return false;
}
#endif

#ifdef GE_GI_CACHE_GENCELLS_BINDING
// Strict lexicographic comparison over (x, y, z) matching CPU-sorted GenerationCellGPU entries.
int GE_GICacheCompareGenCell(ivec3 a, ivec3 b)
{
    if (a.x != b.x)
        return (a.x < b.x) ? -1 : 1;
    if (a.y != b.y)
        return (a.y < b.y) ? -1 : 1;
    if (a.z != b.z)
        return (a.z < b.z) ? -1 : 1;
    return 0;
}

// Resolves the 32 m streaming generation into disjoint 4-bit global and per-cell lanes
// via O(log N) binary search over CPU-sorted ge_giGenCells.
uint GE_GICacheResolveGeneration(ivec3 absSector, vec3 localInSector)
{
    // 1024 m sector = 32 cells of 32 m per axis.
    ivec3 genCell = absSector * 32 + ivec3(floor(localInSector * (1.0 / 32.0)));
    uint gen = GICacheParams.uStateFlags.x;
    uint cellGen = 0u;
    uint count = GICacheParams.uQueueMeta.w;
    uint lo = 0u;
    uint hi = count;
    while (lo < hi)
    {
        uint mid = lo + ((hi - lo) >> 1u);
        int cmp = GE_GICacheCompareGenCell(ge_giGenCells[mid].Cell, genCell);
        if (cmp < 0)
            lo = mid + 1u;
        else if (cmp > 0)
            hi = mid;
        else
        {
            cellGen = ge_giGenCells[mid].Generation;
            break;
        }
    }
    return ((gen & 0xFu) << 4u) | (cellGen & 0xFu);
}
#endif

#endif  // GE_GI_CACHE_COMMON_GLSL
