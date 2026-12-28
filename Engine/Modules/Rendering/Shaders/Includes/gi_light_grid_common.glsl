// Shared constants, structs, and cascade lookup for GIWorldLightGrid.
// Includers define GE_GI_LIGHT_GRID_PARAMS_BINDING, GE_GI_LIGHT_GRID_CELL_META_BINDING,
// and GE_GI_LIGHT_GRID_CELL_INDICES_BINDING before including this file.

#ifndef GE_GI_LIGHT_GRID_COMMON_GLSL
#define GE_GI_LIGHT_GRID_COMMON_GLSL

const uint GE_GI_LIGHT_GRID_DIM = 16u;
const uint GE_GI_LIGHT_GRID_CELLS_PER_CASCADE = 4096u;
const uint GE_GI_LIGHT_GRID_MAX_CASCADES = 8u;

const uint GE_GI_LIGHT_FLAG_STEPPED = 1u;
const uint GE_GI_LIGHT_FLAG_MOVING = 2u;
const uint GE_GI_LIGHT_FLAG_TOMBSTONE = 4u;
const uint GE_GI_LIGHT_FLAG_EMITTER_PROXY = 8u;

const uint GE_GI_CELL_COUNT_MASK = 0xFFu;
const uint GE_GI_CELL_FLAG_MOVING = 0x100u;
const uint GE_GI_CELL_FLAG_RESET_THIS_FRAME = 0x200u;
const uint GE_GI_CELL_FLAG_OVERFLOWED = 0x400u;

struct GE_GILightTemporal
{
    float MeanIntensity;
    float CurrentIntensity;
    uint LastStepFrame;
    uint Flags;
};

struct GE_GILightCullRecord
{
    vec4 PosRange;         // xyz = world position, w = finite range
    vec4 DirSpotCosOuter;  // xyz = normalized light direction, w = cos(outerAngle)
    vec4 ColorMean;        // rgb = color/radiance, w = meanIntensity (or mean ratio for emitter)
    uint LightIndex;
    uint LightType;        // 1=point, 2=spot, 3=emitter proxy, 4=area
    uint Flags;
    float RadiusOrDecay;
};

layout(std140, set = 0, binding = GE_GI_LIGHT_GRID_PARAMS_BINDING) uniform GILightGridParamsBlock
{
    uvec4 uGridConfig;                                        // x=cascadeCount, y=maxLightsPerCell, z=frameIndex, w=enabled
    uvec4 uLightCounts;                                       // x=cullRecordCount, y=temporalCount, z=cooldownFrames, w=dirCount
    vec4 uBaseParams;                                         // x=baseCellSize
    ivec4 uCascadeOrigin[GE_GI_LIGHT_GRID_MAX_CASCADES];      // xyz=originCell
    ivec4 uPrevCascadeOrigin[GE_GI_LIGHT_GRID_MAX_CASCADES];  // xyz=prevOriginCell, w=prevValid
    uvec4 uDirectionalIndices;                                // up to 4 directional light indices
} GILightGridParams;

#ifdef GE_GI_LIGHT_GRID_WRITE_BUFFERS
layout(std430, set = 0, binding = GE_GI_LIGHT_GRID_CELL_META_BINDING) buffer GILightGridCellMeta
{
    uvec2 ge_giCellMeta[];
};

layout(std430, set = 0, binding = GE_GI_LIGHT_GRID_CELL_INDICES_BINDING) buffer GILightGridCellIndices
{
    uint ge_giCellIndices[];
};
#else
layout(std430, set = 0, binding = GE_GI_LIGHT_GRID_CELL_META_BINDING) readonly buffer GILightGridCellMeta
{
    uvec2 ge_giCellMeta[];
};

layout(std430, set = 0, binding = GE_GI_LIGHT_GRID_CELL_INDICES_BINDING) readonly buffer GILightGridCellIndices
{
    uint ge_giCellIndices[];
};
#endif

#ifdef GE_GI_LIGHT_GRID_TEMPORAL_BINDING
layout(std430, set = 0, binding = GE_GI_LIGHT_GRID_TEMPORAL_BINDING) readonly buffer GILightTemporalBuffer
{
    GE_GILightTemporal ge_giLightTemporal[];
};
#endif

// Maps a world-space point to its finest enclosing cascade and toroidal flat cell index.
bool GE_GILightGridLocateCell(vec3 posWS, out uint outCascade, out uint outCellFlat)
{
    uint cascadeCount = min(GILightGridParams.uGridConfig.x, GE_GI_LIGHT_GRID_MAX_CASCADES);
    float cellSize = GILightGridParams.uBaseParams.x;
    for (uint c = 0u; c < cascadeCount; ++c)
    {
        ivec3 origin = GILightGridParams.uCascadeOrigin[c].xyz;
        ivec3 cell = ivec3(floor(posWS / cellSize));
        ivec3 local = cell - origin;
        if (all(greaterThanEqual(local, ivec3(0))) && all(lessThan(local, ivec3(16))))
        {
            uvec3 wrapped = uvec3(cell & ivec3(15));
            outCascade = c;
            outCellFlat = c * GE_GI_LIGHT_GRID_CELLS_PER_CASCADE +
                          (wrapped.z * 256u + wrapped.y * 16u + wrapped.x);
            return true;
        }
        cellSize *= 2.0;
    }
    outCascade = 0u;
    outCellFlat = 0u;
    return false;
}

#endif  // GE_GI_LIGHT_GRID_COMMON_GLSL
