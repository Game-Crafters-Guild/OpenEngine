// CBT vertex output modifier (graphics side of the CBT/LEB terrain renderer).
// Included by adapter_vertex.glsl via GE_VERTEX_MODIFIER_PATH when the material's
// customVertexShader=true (which the clamp turns into HAS_VERTEX_OUTPUT_MODIFIER +
// CUSTOM_VERTEX_SHADER). There is NO vertex buffer: geometry is decoded entirely
// from the CBT SSBOs the compute update wrote this frame.
//
// Draw contract (plan §8 C3/C6): the camera forward pass issues DrawIndexedIndirectCount
// over the VISIBLE bisector stream (Classify frustum-culls into it) with an identity
// index buffer, so gl_VertexIndex walks 0..(3*visibleBisectors-1). Each run of three
// consecutive vertex ids is one bisector triangle:
//   triangle = gl_VertexIndex / 3     -> bisector slot via IndicesVisible[triangle]
//   corner   = CBT_DrawnCorner(gl_VertexIndex % 3, planet) -> the stored LEB corner (reversed on a planet)
//
// C4: the compute VertexEval already displaced each corner to its real WORLD
// position (height sampled from the SAME terrain heightmap CDLOD samples) and stored
// the terrain UV alongside. Those cached corners are camera-independent, so the update
// keeps them while the camera moves. The draw then moves a far planar vertex to the
// prefiltered height its distance asks for (CBT_DrawnCornerHeight, cbt_height_chain.glsl):
// the surface at the detail the screen can show there, so far facets stop aliasing the
// level-0 relief. Near vertices keep the cached corner bit for bit.
//
// Set 2 (the DrawBindings route terrain uses): CBT_DESCRIPTOR_SET=2 puts the draw's
// buffers on set 2, resolved by the MaterialBinder from DrawBindings by instance
// name (gIdxVis / gVertex / TerrainParamsBuffer for the flags, and gCbtChain / gCbtDrawLevel
// outside the compat profile). CBT_GRAPHICS_INCLUDE keeps the include int64-free and
// strips every compute-only write/atomic helper.
#define CBT_GRAPHICS_INCLUDE
#define CBT_DESCRIPTOR_SET 2
#include "cbt_layout.glsl"
#include "cbt_terrain_params.glsl"

// GE_SHARED_CBT_INSTANCE_FLAGS_BEGIN
// The terrain params flags set bit 0 for receive shadows (Terrain/TerrainTypes.h). The instance
// flags set bit 1 for receive shadows (the fragment gate reads it).
// The other bits have different meanings in the two words.
const uint kCBTTerrainFlagReceiveShadows = 1u;
const uint kCBTInstanceFlagReceiveShadows = 2u;
uint CBT_InstanceFlags(uint terrainFlags)
{
    return (terrainFlags & kCBTTerrainFlagReceiveShadows) != 0u ? kCBTInstanceFlagReceiveShadows : 0u;
}
// GE_SHARED_CBT_INSTANCE_FLAGS_END

// GE_SHARED_CBT_DRAWN_CORNER_BEGIN
// The stored LEB corner that draw corner `corner` reads. A planar facet's corners face the rasterizer
// from above the ground, a planet facet's corners face it from the planet's center: the planet draws
// them in reverse, so every facet is front-facing from outside the ground and the draw culls back faces.
uint CBT_DrawnCorner(uint corner, bool planet)
{
    return planet ? 2u - corner : corner;
}

// The world position the height chain takes for a planar corner: `pos` in the world store, and
// sector x GE_SECTOR_SIZE + `pos` in the (sector, local) store, whose height rides sector 0. A corner that
// both stores hold gives one position in each, so it draws at one height.
vec3 CBT_DrawnCornerChainPosition(vec3 pos, vec3 sector, bool deep)
{
    return deep ? sector * GE_SECTOR_SIZE + pos : pos;
}
// GE_SHARED_CBT_DRAWN_CORNER_END

#if defined(CBT_DRAW_HEIGHT_CHAIN)
// The height of a planar corner at world `pos`, terrain `uv`: the chain level of its distance from the CBT camera,
// or the cached height `pos.y` at level 0, with no chain (lattice 0) or a chain of another lattice. A pure function
// of (uv, pos, the frame's eye), so every facet that shares the corner draws it at one height.
float CBT_DrawnCornerHeight(vec3 pos, vec2 uv)
{
    CBTDrawLevelParamsData p = gCbtDrawLevel.Params;
    if (p.lattice.x == 0u || !(p.eye.w > 0.0) || gCbtChain.Words[0] != p.lattice.x)
        return pos.y;
    precise float d = distance(pos, p.eye.xyz);
    float lambda = CBT_ChainLevel(d, p.eye.w);
    return CBT_ChainDrawnHeight(uv.x, uv.y, pos.y, lambda, p.lattice.x & 0xFFFFu, p.lattice.x >> 16u,
                                gCbtChain.Words[1], p.height.x, p.height.y);
}
#endif

// inst is inout: the draw has no instance record, so the terrain's own row sets the flags the
// fragment reads.
void ModifyVertex(inout VertexOutput v, inout InstanceData inst)
{
    inst.flags = CBT_InstanceFlags(terrains[0].Flags);

    uint vid = uint(gl_VertexIndex);
    uint triangle = vid / 3u;
    uint slot = gIdxVis.IndicesVisible[triangle];
    CBTVertexData vd = gVertex.Vertex[slot];
    // meta.w is -1 on a planet facet (the sentinel cbt_surface.glsl reads) and a texture index on a planar one.
    uint corner = CBT_DrawnCorner(vid - triangle * 3u, vd.meta.w < -0.5);

    // This vertex's position + terrain UV (corner.w = uv.x, meta[k] = uv.y). The compute
    // VertexEval already displaced the position (height baked in). The per-pixel normal is
    // sampled from the terrain normalmap in the surface (meta.w = its bindless index),
    // matching CDLOD — smooth + crack-free (plan §8 C4).
    vec3 pos;
    vec2 uv;
    uvec2 packedSector;
    if (corner == 0u)      { pos = vd.corner0.xyz; uv = vec2(vd.corner0.w, vd.meta.x); packedSector = vd.sector0; }
    else if (corner == 1u) { pos = vd.corner1.xyz; uv = vec2(vd.corner1.w, vd.meta.y); packedSector = vd.sector1; }
    else                   { pos = vd.corner2.xyz; uv = vec2(vd.corner2.w, vd.meta.z); packedSector = vd.sector2; }

    // deepTag 0: pos is the fp32 WORLD position and the adapter projects through GE_ClipFromWorld.
    // deepTag 1: pos is the SECTOR-LOCAL offset and v.sector holds the corner's integer sector,
    // so the adapter projects through GE_ClipFromSectorLocal (fp32-precise at Earth magnitude).
    v.position = pos;
    bool deep = vd.deepTag.x != 0u;
    if (deep)
    {
        v.sector = CBT_UnpackCornerSector(packedSector);
        v.useSector = true;
    }
#if defined(CBT_DRAW_HEIGHT_CHAIN)
    // A world-store corner and a planar (sector, local) corner (meta.w is not the planet's -1) take the chain at
    // their world position, as Classify's drawn-facet cull does.
    if (!deep || vd.meta.w > -0.5)
    {
        vec3 sector = deep ? vec3(v.sector) : vec3(0.0);
        v.position.y = CBT_DrawnCornerHeight(CBT_DrawnCornerChainPosition(pos, sector, deep), uv);
    }
#endif
    v.normal = vec3(0.0, 1.0, 0.0);              // placeholder; the surface samples the normalmap
    v.uv0 = uv;                                  // terrain UV: normalmap + future splat lookups
    v.custom0 = vec4(float(slot), 0.0, 0.0, vd.meta.w); // .x = slot (debug), .w = normalmap index
#if defined(GE_CLIP_DISTANCE) && defined(CBT_DRAW_HEIGHT_CHAIN)
    // The terrain ends at its authored size. uv is linear in world X and Z, so the clip is exact;
    // the rasterizer keeps a distance >= 0 (uv at or inside the extent).
    gl_ClipDistance[0] = gCbtDrawLevel.Params.surfaceExtent.x - uv.x;
    gl_ClipDistance[1] = gCbtDrawLevel.Params.surfaceExtent.y - uv.y;
    // A probe face's far terrain draw clips the planar ground under the water's surface
    // (farDraw.y = 1 at world Y farDraw.z): a face draws no ocean and cuts a water mesh at its far plane,
    // so the cube keeps the sky's floor there.
    float worldY = deep ? float(v.sector.y) * GE_SECTOR_SIZE + v.position.y : v.position.y;
    bool clipsWater = gCbtDrawLevel.Params.farDraw.y > 0.0 && vd.meta.w > -0.5;
    gl_ClipDistance[2] = clipsWater ? worldY - gCbtDrawLevel.Params.farDraw.z : 1.0;
#endif
#if defined(CBT_DRAW_HEIGHT_CHAIN)
    // A reflection probe face's far terrain draw has no far plane: NDC depth farDraw.x / w is behind every other
    // draw of the face and keeps the depth order of the far terrain.
    if (gCbtDrawLevel.Params.farDraw.x > 0.0)
        v.clipDepth = gCbtDrawLevel.Params.farDraw.x;
#endif
}
