// Shared DDGI, GI world radiance cache, and GI reference ray-hit types and math:
// light attenuation, packed instance/material/light records, material map decode,
// and hardware ray-query geometry fetch.
//
// Binding-free so ddgi_trace_hw.comp, ddgi_trace_sw.comp, gi_reference_pathtrace.comp,
// gi_cache_shade.comp, and gi_cache_requests.comp share exact structs and helpers
// without coupling descriptor layouts.
//
// Includers defining GE_DDGI_SOFTWARE_TRACE receive only software-lane extension-free declarations.
// Includers defining GE_DDGI_NO_BUFFER_REFERENCE omit uint64_t / buffer_reference geometry helpers
// while keeping the binding-free material structs and atlas decode helpers.

#ifndef GE_DDGI_TRACE_COMMON_GLSL
#define GE_DDGI_TRACE_COMMON_GLSL

#include "surface_io.glsl"

// std430 packed light record matching Includes/light_packed_fields.glsl (144 B).
struct GE_DDGILightPacked
{
#include "light_packed_fields.glsl"
};

// Local-light attenuation matching clustered_lighting.glsl's GE_LocalLightAttenuation.
float GE_DDGILocalLightAttenuation(float dist, float range, float decay, float falloffMode)
{
    uint mode = uint(clamp(floor(falloffMode + 0.5), 0.0, 3.0));
    if (mode == 1u)  // Linear
        return max(1.0 - dist / max(range, 0.001), 0.0);
    float distNorm = dist / max(range, 0.001);
    float rangeAtten = max(1.0 - distNorm * distNorm, 0.0);
    rangeAtten *= rangeAtten;
    if (mode == 2u)  // Smooth Range
        return rangeAtten;
    float safeDist = max(dist, 1.0);
    if (mode == 3u)  // Custom
    {
        if (decay > 0.01)
            rangeAtten /= pow(safeDist, decay * 0.5);
        return rangeAtten;
    }
    return rangeAtten / (safeDist * safeDist);  // Physical / inverse square
}

// Lambert diffuse albedo: metals have no diffuse lobe.
vec3 GE_DDGIDiffuseAlbedo(vec3 albedo, float metalness)
{
    return max(albedo * (1.0 - clamp(metalness, 0.0, 1.0)), vec3(0.0));
}

// Decodes a 24-bit linear RGB8 mean diffuse stored as -float(rgb24 + 1u) in [-16777216, -1].
vec3 GE_DDGIDecodeMeanDiffuse(float encoded)
{
    uint packed = uint(max(round(-encoded), 1.0)) - 1u;
    float r = float(packed & 0xFFu) * (1.0 / 255.0);
    float g = float((packed >> 8u) & 0xFFu) * (1.0 / 255.0);
    float b = float((packed >> 16u) & 0xFFu) * (1.0 / 255.0);
    return vec3(r, g, b);
}

// Selects an atlas mip level in [0, 6] for a world-space footprint and the uv transform rows.
float GE_DDGIMapLod(float footprintWS, vec4 uvRow0, vec4 uvRow1)
{
    // The largest entry of the uv transform's 2x2 part: the same level unturned and at quarter turns,
    // and at most half a level finer at other angles.
    vec4 linearPart = abs(vec4(uvRow0.xy, uvRow1.xy));
    float maxScale = max(max(max(linearPart.x, linearPart.y), max(linearPart.z, linearPart.w)), 1.0e-3);
    float texels = max(footprintWS * maxScale * 64.0, 1.0);
    return clamp(log2(texels), 0.0, 6.0);
}

#ifndef GE_DDGI_SOFTWARE_TRACE

// GPUInstance mirror -- same field list GPUScene.h locks (gpu_instance_fields.glsl).
struct GE_DDGIInstance
{
#include "gpu_instance_fields.glsl"
};

struct GE_DDGIMaterialData
{
#define GE_FIELD(type, name) type name;
#include "material_params.glsl"
#undef GE_FIELD
    uint TextureIndices[8];
    vec4 TextureST[8];
    vec4 TextureST2[8];
    uint SamplerIndices;
    uint NormalVarianceIndex;
};

// Fixed material-block lane accessors (Includes/material_param_lanes.glsl).
// Trap: surfaces with `// @property` declarations pack params in declaration order rather than
// fixed lanes, so these accessors disagree with DDGISceneService's CPU bake on such materials.
vec4 GE_DDGIMatBaseColor(GE_DDGIMaterialData m) { return m.uParams[0]; }
vec4 GE_DDGIMatMetalRough(GE_DDGIMaterialData m) { return m.uParams[1]; }
vec4 GE_DDGIMatEmission(GE_DDGIMaterialData m) { return m.uParams[19]; }

// Per-material atlas layer table row (DDGIMaterialMapAtlas::MaterialRecord, 16 B). The uv transform
// of the albedo map is the material row's TextureST[0] and TextureST2[0], as in the main pass.
struct GE_DDGIMaterialMapRecord
{
    vec4 Layers;  // x=diffuse layer (-1 none, -3 overflow), y=emissive layer (-1 none, -2 awaited), z=encoded mean diffuse, w=alphaCutoff
};

// Resolves linear diffuse albedo from a baked diffuse layer (>=0), overflow mean (<-2.5), or flat factors.
vec3 GE_DDGIResolveDiffuseAlbedoFromAtlas(sampler2DArray mapAtlas, vec3 baseColorFactor, float metallicFactor,
                                          float diffuseLayer, float meanDiffusePacked, vec2 uv, float lod)
{
    if (diffuseLayer >= 0.0)
        return textureLod(mapAtlas, vec3(uv, diffuseLayer), clamp(lod, 0.0, 6.0)).rgb;
    if (diffuseLayer < -2.5)
        return GE_DDGIDecodeMeanDiffuse(meanDiffusePacked);
    return GE_DDGIDiffuseAlbedo(baseColorFactor, metallicFactor);
}

// Scene-linear emitted radiance at a hit, sampling the emissive atlas layer at `lod` when bound.
// Layer -1 uses flat emissiveFactor; layer -2 (kAwaitedLayer) emits black.
vec3 GE_DDGIApplyEmissiveMapFromAtlas(sampler2DArray mapAtlas, vec3 emissiveFactor, float layer, vec2 uv, float lod)
{
    if (layer < -1.5)
        return vec3(0.0);
    if (layer < 0.0)
        return emissiveFactor;
    return emissiveFactor * textureLod(mapAtlas, vec3(uv, layer), clamp(lod, 0.0, 6.0)).rgb;
}

// Resolves linear diffuse albedo and emitted radiance from a packed material row and atlas record.
void GE_DDGIResolveMaterialSurface(sampler2DArray mapAtlas, GE_DDGIMaterialData mat, GE_DDGIMaterialMapRecord maps,
                                   vec2 hitUV, float footprintWS, bool isEmitter, out vec3 outDiffuse,
                                   out vec3 outEmission)
{
    vec3 baseColor = GE_DDGIMatBaseColor(mat).rgb;
    float metallic = GE_DDGIMatMetalRough(mat).x;
    vec4 emitParam = GE_DDGIMatEmission(mat);
    vec3 emissiveFactor = emitParam.rgb * (emitParam.w * (1.0 / GE_EMISSION_PAPERWHITE_NITS));

    vec2 mapUV = GE_TransformUV(hitUV, mat.TextureST[0], mat.TextureST2[0]);
    float lod = GE_DDGIMapLod(footprintWS, mat.TextureST[0], mat.TextureST2[0]);

    outDiffuse = GE_DDGIResolveDiffuseAlbedoFromAtlas(mapAtlas, baseColor, metallic, maps.Layers.x,
                                                      maps.Layers.z, mapUV, lod);
    outEmission = isEmitter ? vec3(0.0)
                            : GE_DDGIApplyEmissiveMapFromAtlas(mapAtlas, emissiveFactor, maps.Layers.y, mapUV, lod);
}

#ifndef GE_DDGI_NO_BUFFER_REFERENCE

// Per-mesh geometry descriptor row -- GLSL mirror of
// SceneAccelerationStructureService::MeshGeometryDescGPU (std430, 40 B).
struct GE_MeshGeometryDesc
{
    uint64_t VertexAddress;
    uint64_t IndexAddress;
    uint VertexStrideBytes;
    uint FirstVertex;
    uint FirstIndex;
    uint IndexKind;       // 0 = uint16, 1 = uint32 (Rendering::IndexType)
    uint UV0OffsetBytes;  // byte offset of UV0 inside the core vertex, or GE_DDGI_NO_UV0
    uint Pad;
};

// Sentinel UV0OffsetBytes value when a mesh carries no UV0 stream.
const uint GE_DDGI_NO_UV0 = 0xFFFFFFFFu;

layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer GE_DDGIPositionsF32
{
    float values[];
};
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer GE_DDGIIndices16Packed
{
    uint values[];
};
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer GE_DDGIIndices32
{
    uint values[];
};

uint GE_DDGIFetchIndex(GE_MeshGeometryDesc mesh, uint indexInTriangle)
{
    uint idx = mesh.FirstIndex + indexInTriangle;
    if (mesh.IndexKind == 0u)
    {
        GE_DDGIIndices16Packed ib = GE_DDGIIndices16Packed(mesh.IndexAddress);
        uint packed = ib.values[idx >> 1u];
        return (idx & 1u) == 0u ? (packed & 0xFFFFu) : (packed >> 16u);
    }
    GE_DDGIIndices32 ib = GE_DDGIIndices32(mesh.IndexAddress);
    return ib.values[idx];
}

// Fetches pool-space vertex position (always leads the interleaved core vertex).
vec3 GE_DDGIFetchPosition(GE_MeshGeometryDesc mesh, uint poolVertexIndex)
{
    GE_DDGIPositionsF32 vb = GE_DDGIPositionsF32(mesh.VertexAddress);
    uint strideFloats = max(mesh.VertexStrideBytes / 4u, 3u);
    uint base = poolVertexIndex * strideFloats;
    return vec3(vb.values[base + 0u], vb.values[base + 1u], vb.values[base + 2u]);
}

// Fetches pool-space vertex UV0 using the mesh's published UV0 byte offset.
vec2 GE_DDGIFetchUV0(GE_MeshGeometryDesc mesh, uint poolVertexIndex)
{
    GE_DDGIPositionsF32 vb = GE_DDGIPositionsF32(mesh.VertexAddress);
    uint strideFloats = max(mesh.VertexStrideBytes / 4u, 3u);
    uint base = poolVertexIndex * strideFloats + mesh.UV0OffsetBytes / 4u;
    return vec2(vb.values[base + 0u], vb.values[base + 1u]);
}

// Barycentric-interpolated UV0 at a ray-query hit; (0,0) when the mesh has no UV0.
vec2 GE_DDGITriangleUV(GE_MeshGeometryDesc mesh, uint primitiveIndex, vec2 bary)
{
    if (mesh.UV0OffsetBytes == GE_DDGI_NO_UV0)
        return vec2(0.0);
    uint i0 = GE_DDGIFetchIndex(mesh, primitiveIndex * 3u + 0u);
    uint i1 = GE_DDGIFetchIndex(mesh, primitiveIndex * 3u + 1u);
    uint i2 = GE_DDGIFetchIndex(mesh, primitiveIndex * 3u + 2u);
    vec2 uv0 = GE_DDGIFetchUV0(mesh, mesh.FirstVertex + i0);
    vec2 uv1 = GE_DDGIFetchUV0(mesh, mesh.FirstVertex + i1);
    vec2 uv2 = GE_DDGIFetchUV0(mesh, mesh.FirstVertex + i2);
    return uv0 * (1.0 - bary.x - bary.y) + uv1 * bary.x + uv2 * bary.y;
}

// Flat per-triangle geometric normal transformed into world space.
vec3 GE_DDGITriangleNormalWS(GE_MeshGeometryDesc mesh, uint primitiveIndex, mat3 normalMatrix)
{
    uint i0 = GE_DDGIFetchIndex(mesh, primitiveIndex * 3u + 0u);
    uint i1 = GE_DDGIFetchIndex(mesh, primitiveIndex * 3u + 1u);
    uint i2 = GE_DDGIFetchIndex(mesh, primitiveIndex * 3u + 2u);
    vec3 p0 = GE_DDGIFetchPosition(mesh, mesh.FirstVertex + i0);
    vec3 p1 = GE_DDGIFetchPosition(mesh, mesh.FirstVertex + i1);
    vec3 p2 = GE_DDGIFetchPosition(mesh, mesh.FirstVertex + i2);
    vec3 nOS = cross(p1 - p0, p2 - p0);
    float len = length(nOS);
    if (len < 1.0e-12)
        return vec3(0.0, 1.0, 0.0);
    return normalize(normalMatrix * (nOS / len));
}

#endif  // !GE_DDGI_NO_BUFFER_REFERENCE

#endif  // !GE_DDGI_SOFTWARE_TRACE

#endif  // GE_DDGI_TRACE_COMMON_GLSL
