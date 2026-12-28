// CBT terrain surface (plan §8 C4/C6). Implements EvaluateSurface() for the CBT
// material adapter pipeline. C6 brings full splatmap parity with the CDLOD surface:
// it samples the SAME RGBA8 splatmap + per-layer albedo/roughness the CDLOD path binds
// (from the shared TerrainParams SSBO the extraction system fills — renderer-blind),
// blended by the CDLOD splat blend formula (terrain_surface.glsl, deleted at the C6
// cutover — see git history), so a painted terrain reads identically. The pre-baked terrain
// normalmap is still sampled per-pixel (bindless index via custom0.w), matching C4.
//
// CBT is single-terrain (terrain 0 — plan §8 C4), so the surface reads terrains[0];
// the vertex modifier's custom0.x carries the bisector slot (debug), not a terrain
// index. The TerrainParams SSBO rides set 2 (binding 1) — the same DrawBindings route
// terrain uses — resolved by MaterialBinder by the reflected block name.
//
// Inputs from cbt_vertex_modifier.glsl:
//   sIn.positionWS = displaced world position
//   sIn.uv0        = terrain UV [0,1] (splatmap + normalmap lookup)
//   sIn.custom0.w  = terrain normalmap bindless index (0 = none)

#extension GL_EXT_nonuniform_qualifier : require

// The terrain's inputs are continuous across its facets, so it reads them at the pixel center
// (MaterialKeyword::SurfaceInputsAtPixelCenter). A centroid input moves off the center on a partly
// covered MSAA pixel: the splat and the shadow then read another place, a line along each facet edge.
#if defined(GE_SURFACE_INPUTS_AT_CENTROID)
#error "cbt_surface.glsl: register the terrain material with MaterialKeyword::SurfaceInputsAtPixelCenter"
#endif

// Global bindless arrays + GE_BTEX — single declaration site (guarded include).
#include "Includes/bindless_textures.glsl"
// GE_ViewOrigin: the origin of positionRelWS in the view's own passes.
#include "Includes/view_origin.glsl"

// Domain math shared with the compute kernels (pure functions, no bindings): the multi-
// octave relief + its analytic gradient (per-pixel sphere normal) and the direction ->
// (face,uv) map. Staged beside this file (Assets/Shaders/CBT).
#include "cbt_domain.glsl"

// Resident-window atlas resolve (terrain UV -> tile -> slot UV). Pure math, no bindings — bit-for-bit
// the SAME resolve the compute height path runs (cbt_layout.glsl includes this file too). The surface
// taps splat/normal at the resolved slot UV; the indirection rows ride set 2 (gAtlasRows) below.
#include "cbt_atlas.glsl"

// ---------------------------------------------------------------------------
// Compat-profile terrain textures (WebGPU class).
// ---------------------------------------------------------------------------
// The full profile reaches every terrain texture through a bindless index carried in the
// terrain params / material table. A WebGPU-class target has no descriptor indexing at all,
// and the compat MATERIAL slots (bindless_textures.glsl) are eight fixed textures reserved
// for a material's own properties — terrain needs more than that and does not author them as
// properties. So the compat arm gives terrain its OWN fixed bindings in the draw set, and the
// CPU resolves the same indices to handles when it fills them (CBTResources DrawBindings).
//
// The index fields stay authoritative for WHICH texture is bound; only the lookup moves.
// A zero index still means "unbound" and still short-circuits before any tap, so a terrain
// with no splatmap or no layer textures costs nothing here.
#if defined(GE_COMPAT_PROFILE)

// Layers x {albedo, normal, orm}. CBT_MAX_BLEND_MATERIALS layers would need 12 sampled
// textures on top of the 6 below, and WebGPU only GUARANTEES 16 per fragment stage — the
// device asks for the adapter's real limit, but the guarantee is what portability rests on.
// Two layers keep the total at 12 and leave headroom; a terrain painted with more blends the
// first two and reports the rest at bring-up rather than failing to compile.
const uint kCBTCompatLayers = 2u;
const uint kCBTLayerTexPerMaterial = 3u; // albedo, normal, orm — the slot stride

// Layer ordinal + texture kind -> compat binding slot. Layers past kCBTCompatLayers wrap
// onto the last bound layer rather than reading an unbound slot: the weights still blend,
// the extra layer just repeats a neighbour's textures instead of vanishing.
#define CBT_LAYER_SLOT(ord, kind) \
    (min(ord, kCBTCompatLayers - 1u) * kCBTLayerTexPerMaterial + (kind))

// SEPARATE texture + sampler, not twelve sampler2D. A combined sampler2D is split by the cook
// into a texture AND a sampler apiece, and WebGPU's per-stage sampler limit is 16 — twelve here
// plus the lit path's own (six shadow maps, IBL, GTAO, SSSR, scene grabs) came to 27 and the
// TERRAIN PIPELINE FAILED TO CREATE, which is a black terrain, not a degraded one. One shared
// sampler is what fits. (Textures are not the scarce resource here; samplers are.)
//
// That one sampler repeats, because the layer maps must tile. The six data maps want clamp, so
// they clamp their UV explicitly at the tap — identical to a clamp-to-edge sampler for a lookup
// that is already inside [0,1], and the atlas resolve is what keeps a slot from bleeding anyway.
layout(set = 2, binding = 20) uniform texture2D cbt_Normalmap;
layout(set = 2, binding = 21) uniform texture2D cbt_Splatmap;
layout(set = 2, binding = 22) uniform texture2D cbt_AtlasNormal;
layout(set = 2, binding = 23) uniform texture2D cbt_AtlasNormalCoarse;
layout(set = 2, binding = 24) uniform texture2D cbt_AtlasSplat;
layout(set = 2, binding = 25) uniform texture2D cbt_AtlasSplatCoarse;
layout(set = 2, binding = 26) uniform texture2D cbt_Layer0Albedo;
layout(set = 2, binding = 27) uniform texture2D cbt_Layer0Normal;
layout(set = 2, binding = 28) uniform texture2D cbt_Layer0Orm;
layout(set = 2, binding = 29) uniform texture2D cbt_Layer1Albedo;
layout(set = 2, binding = 30) uniform texture2D cbt_Layer1Normal;
layout(set = 2, binding = 31) uniform texture2D cbt_Layer1Orm;
layout(set = 2, binding = 32) uniform sampler cbt_MapSampler;
// The unified color map (TerrainColorMap.h). The atlas color map and its coarse map are not bound
// on this profile: an atlas-backed terrain reads no color map here.
layout(set = 2, binding = 33) uniform texture2D cbt_Colormap;

// A data-map lookup: explicit LOD, UV clamped in place of the clamp sampler this profile cannot
// afford.
#define CBT_COMPAT_DATA_TAP(tex, uv) \
    textureLod(sampler2D(tex, cbt_MapSampler), clamp(uv, 0.0, 1.0), 0.0)
// The same lookup into a terrain lattice texture, from a terrain UV (CBT_LatticeTextureUV).
#define CBT_COMPAT_LATTICE_TAP(tex, uv) \
    textureLod(sampler2D(tex, cbt_MapSampler), \
               CBT_LatticeTextureUV(uv, vec2(textureSize(sampler2D(tex, cbt_MapSampler), 0))), 0.0)

// GLSL cannot return an opaque sampler from a function, so the slot walk completes the tap —
// the same shape ge_CompatSampleSlot uses for material slots.
vec3 CBT_CompatLayerSample(uint slot, vec2 uv, vec2 ddx, vec2 ddy)
{
    switch (slot)
    {
    case 0u: return textureGrad(sampler2D(cbt_Layer0Albedo, cbt_MapSampler), uv, ddx, ddy).rgb;
    case 1u: return textureGrad(sampler2D(cbt_Layer0Normal, cbt_MapSampler), uv, ddx, ddy).rgb;
    case 2u: return textureGrad(sampler2D(cbt_Layer0Orm, cbt_MapSampler), uv, ddx, ddy).rgb;
    case 3u: return textureGrad(sampler2D(cbt_Layer1Albedo, cbt_MapSampler), uv, ddx, ddy).rgb;
    case 4u: return textureGrad(sampler2D(cbt_Layer1Normal, cbt_MapSampler), uv, ddx, ddy).rgb;
    default: return textureGrad(sampler2D(cbt_Layer1Orm, cbt_MapSampler), uv, ddx, ddy).rgb;
    }
}

// The six single-purpose terrain lookups. These are DATA maps (height-derived normals, splat
// weights, their atlas variants), not detail color, and every one is read inside an atlas or
// weight branch — so they sample at LOD 0 rather than with an implicit derivative that would be
// illegal there. That is also exactly how the compute side reads the same textures
// (cbt_layout.glsl samples the height ring with textureLod(..., 0.0)). The unified normal map and
// splat map take a terrain UV and read their lattice there; the atlas taps take a resolved UV.
#define CBT_SAMPLE_NORMALMAP(idx, uv) CBT_COMPAT_LATTICE_TAP(cbt_Normalmap, uv)
#define CBT_SAMPLE_SPLATMAP(idx, uv) CBT_COMPAT_LATTICE_TAP(cbt_Splatmap, uv)
#define CBT_SAMPLE_ATLAS_NORMAL(idx, uv) CBT_COMPAT_DATA_TAP(cbt_AtlasNormal, uv)
#define CBT_SAMPLE_ATLAS_NORMAL_COARSE(idx, uv) CBT_COMPAT_DATA_TAP(cbt_AtlasNormalCoarse, uv)
#define CBT_SAMPLE_ATLAS_SPLAT(idx, uv) CBT_COMPAT_DATA_TAP(cbt_AtlasSplat, uv)
#define CBT_SAMPLE_ATLAS_SPLAT_COARSE(idx, uv) CBT_COMPAT_DATA_TAP(cbt_AtlasSplatCoarse, uv)

// Whether a map is there to tap. This profile has no descriptor indexing, so every bindless index
// above reads 0 (TextureService publishes none) and cannot say it. The unified maps' existence
// rides the terrain's flag bits instead (Terrain/TerrainTypes.h mirror), as the grass placement's
// compat arm reads them. The four atlas surface maps need no bit: extraction creates all four
// before it marks a terrain atlas-backed, and a WebGPU texture reads zero until its first upload,
// which the callers take as "no splat" (channel 0) and "no normal" (flat up), the same answers the
// full profile gives before an index is published.
const uint kCBTTerrainFlagHasNormalmap = 8u;
const uint kCBTTerrainFlagHasSplatmap = 16u;
const uint kCBTTerrainFlagHasColorMap = 64u;
#define CBT_HAS_NORMALMAP(tp, idx) ((tp.Flags & kCBTTerrainFlagHasNormalmap) != 0u)
#define CBT_HAS_SPLATMAP(tp) ((tp.Flags & kCBTTerrainFlagHasSplatmap) != 0u)
#define CBT_HAS_ATLAS_MAP(idx) true

#else // full profile — every lookup is a bindless index

const uint kCBTCompatLayers = 4u;
const uint kCBTLayerTexPerMaterial = 3u;

// Unused in this profile — the bindless index identifies the texture on its own.
#define CBT_LAYER_SLOT(ord, kind) 0u

// The unified normal map and splat map read their lattice at a terrain UV (CBT_LatticeTextureUV).
#define CBT_LATTICE_TAP(idx, uv) \
    texture(GE_BTEX(idx, GE_TS_CLAMP), \
            CBT_LatticeTextureUV(uv, vec2(textureSize(GE_BTEX(idx, GE_TS_CLAMP), 0))))
#define CBT_SAMPLE_NORMALMAP(idx, uv) CBT_LATTICE_TAP(idx, uv)
#define CBT_SAMPLE_SPLATMAP(idx, uv) CBT_LATTICE_TAP(idx, uv)
#define CBT_SAMPLE_ATLAS_NORMAL(idx, uv) texture(GE_BTEX(idx, GE_TS_CLAMP), uv)
#define CBT_SAMPLE_ATLAS_NORMAL_COARSE(idx, uv) texture(GE_BTEX(idx, GE_TS_CLAMP), uv)
#define CBT_SAMPLE_ATLAS_SPLAT(idx, uv) texture(GE_BTEX(idx, GE_TS_CLAMP), uv)
#define CBT_SAMPLE_ATLAS_SPLAT_COARSE(idx, uv) texture(GE_BTEX(idx, GE_TS_CLAMP), uv)

// A map is there when its bindless index is published (0 = nothing bound).
#define CBT_HAS_NORMALMAP(tp, idx) ((idx) != 0u)
#define CBT_HAS_SPLATMAP(tp) (tp.SplatmapBindless != 0u)
#define CBT_HAS_ATLAS_MAP(idx) ((idx) != 0u)

// The far-field normal chain: mip m holds the normal of height chain level m + 1, the surface the draw
// shows there (cbt_height_chain.glsl CBT_ChainNormal, built beside the height chain). A far fragment
// reads its normal at the level of its own distance with an explicit level, from level 2 on: one fetch,
// the hardware blending two mips, instead of the level-0 map, whose one mip aliases into a moire where the far ridges
// are drawn as their mean surface. The draw's level rule rides gCbtDrawLevel; scale 0 or a lattice the
// chain was not built for keeps the level-0 map everywhere.
#define CBT_DRAW_NORMAL_CHAIN 1
// The level-0 map at its one mip, explicitly: the same texels as the implicit tap (a one-mip texture
// filters mip 0 whatever the derivatives say), legal inside the branch that skips it far away.
#define CBT_SAMPLE_NORMALMAP_LOD0(idx, uv) \
    textureLod(GE_BTEX(idx, GE_TS_CLAMP), \
               CBT_LatticeTextureUV(uv, vec2(textureSize(GE_BTEX(idx, GE_TS_CLAMP), 0))), 0.0)
#define CBT_CHAIN_LEVEL_RULE_ONLY 1
#include "cbt_height_chain.glsl"
#include "cbt_draw_level.glsl"
// The normal chain's mip for a fragment at continuous level `lambda`: mip m holds level m + 1, read
// from level 2 on.
float CBT_SurfaceNormalChainLod(float lambda, uint normalMips)
{
    return clamp(lambda - 1.0, 1.0, float(max(normalMips, 2u) - 1u));
}
// The smallest view cosine the grazing spread reads: at most 64 times the head-on footprint.
const float kCBTMinGrazingCos = 1.0 / 64.0;
layout(set = 2, binding = 33) uniform sampler2D cbt_NormalChain;

#endif // GE_COMPAT_PROFILE


// Requires: Includes/surface_io.glsl (included by the adapter)

// The blend width (CBT_MAX_BLEND_MATERIALS) and the commentary for that knob. Included before the
// resolve below, which is parameterized by it.
#include "Includes/terrain_blend_width.glsl"

#include "cbt_terrain_params.glsl"

// Layer-albedo sampler access with a PLAIN (dynamically uniform) descriptor index. THIS surface
// draws one terrain, so a layer's bindless index is one per-draw palette/params value — identical
// across every invocation — and the NonUniform decoration GE_BTEX carries is unnecessary here;
// dropping it lets the driver hoist the descriptor load once per draw. The grass surface, whose
// draws span several terrains, defines this differently and must.
#if defined(GE_COMPAT_PROFILE)
// Never expanded on this profile: every layer tap goes through CBT_LAYER_TAP below, which selects
// a NAMED binding by slot because there is no array to index. Defined only because the include
// requires the symbol — expanding it is a compile error that names this line, which is the intent.
#define CBT_LAYER_TEX(texIdx) GE_COMPAT_PROFILE_HAS_NO_BINDLESS_TEXTURE_ARRAY
#else
#define CBT_LAYER_TEX(texIdx) sampler2D(ge_BindlessTextures[texIdx], ge_BindlessSamplers[GE_TS_REPEAT])
#define CBT_LAYER_TEX_EDGE(texIdx) sampler2D(ge_BindlessTextures[texIdx], ge_BindlessSamplers[GE_TS_CLAMP_ANISO])
#endif

// The material record and its ALBEDO resolve — the record layout, the triplanar context, the hex
// lattice, the untextured value-noise variation and CBT_MaterialAlbedo itself. Shared with the
// grass surface, which grounds a blade's base onto the color this file resolves for the ground
// under it: one definition, so the two cannot answer differently. A terrain's materials live in a
// flat table indexed by SLOT ID; the fragment reads the whole record of the few materials a texel
// blends, so per-fragment cost does not grow with the table.
// Texture PRESENCE per slot. Mirrors of kTerrainMaterialFlagHas{Albedo,Normal,Orm}
// (TerrainMaterialRecord.h); CBTLayoutTests pins these to the C++ values.
//
// An index field answers WHICH texture only on a profile that has descriptor indexing. The compat
// profile resolves every index to the unbound sentinel and reaches the texture through a named
// binding instead, so "is a texture bound for this slot" has to ride these flags there — an
// index test reads untextured for every layer and the surface returns its tint before any tap.
const uint CBT_MATFLAG_HAS_ALBEDO = 8u;
const uint CBT_MATFLAG_HAS_NORMAL = 16u;
const uint CBT_MATFLAG_HAS_ORM = 32u;

#if defined(GE_COMPAT_PROFILE)
#define CBT_MAT_HAS_ALBEDO(mat) (((mat).Flags & CBT_MATFLAG_HAS_ALBEDO) != 0u)
#define CBT_MAT_HAS_NORMAL(mat) (((mat).Flags & CBT_MATFLAG_HAS_NORMAL) != 0u)
#define CBT_MAT_HAS_ORM(mat) (((mat).Flags & CBT_MATFLAG_HAS_ORM) != 0u)
#else
// The full profile keeps the index as the test: a GUID that failed to resolve leaves the index at
// the sentinel, and falling back to the tint beats sampling the reserved slot.
#define CBT_MAT_HAS_ALBEDO(mat) ((mat).AlbedoTex != 0u)
#define CBT_MAT_HAS_NORMAL(mat) ((mat).NormalTex != 0u)
#define CBT_MAT_HAS_ORM(mat) ((mat).OrmTex != 0u)
#endif

// One layer-material tap. The two profiles disagree about what identifies a texture, so the tap
// takes BOTH: the bindless index the full profile indexes with, and the layer SLOT the compat
// profile binds by. `slot` is layerOrdinal * kCBTLayerTexPerMaterial + kind (albedo/normal/orm),
// which is dynamically uniform per draw.
vec3 CBT_LayerTap(uint slot, uint tex, vec2 uv, vec2 ddx, vec2 ddy, float bias)
{
#if defined(GE_COMPAT_PROFILE)
    // No descriptor indexing here, so the slot cannot index a binding — it selects one. The switch
    // is the same shape the compat material path uses (ge_CompatSampleSlot). Explicit gradients
    // keep the mip chain live where an implicit tap would be illegal: the caller's control flow is
    // data-dependent, and the bias an implicit tap would carry is folded into the gradients
    // instead (bias b scales the footprint by exp2(b)).
    return CBT_CompatLayerSample(slot, uv, ddx * exp2(bias), ddy * exp2(bias));
#else
    return texture(CBT_LAYER_TEX(tex), uv, bias).rgb;
#endif
}
// The shared include's tap seam resolves to it.
#define CBT_LAYER_TAP(slot, tex, uv, ddx, ddy, bias) CBT_LayerTap(slot, tex, uv, ddx, ddy, bias)
#if defined(GE_COMPAT_PROFILE)
// The compat profile's named layer bindings share one sampler (cbt_MapSampler), so a Planar image
// at Tiling 1 samples REPEAT there and its borders filter in the opposite edge. A documented
// limitation of that profile.
#define CBT_LAYER_TAP_EDGE(slot, tex, uv, ddx, ddy, bias) CBT_LayerTap(slot, tex, uv, ddx, ddy, bias)
#endif

#include "Includes/terrain_material_albedo.glsl"

// Whether this material's ORM map carries metallic in B or padding there. Mirror of
// kTerrainMaterialFlagOrmHasMetallic (TerrainMaterialRecord.h); CBTLayoutTests pins the two
// together. Ungated, a padded white B would shade the whole surface as a black mirror.
const uint CBT_MATFLAG_ORM_HAS_METALLIC = 4u;

// The terrain's material table, authored by TerrainExtractionSystem and owned by
// TerrainRenderFeature — the SAME table the grass surface reads, so a blade and the ground under
// it cannot resolve different materials. Indexed by absolute table index: a splat channel resolves
// through TerrainParamsEntry::LayerRole.
//
// Declared NAMELESS on purpose. MaterialBinder keys set-2 buffers on the REFLECTED INSTANCE name,
// so a block with an instance name would have to be bound under that name instead of this one —
// getting that wrong leaves the binding unresolved, which is a null descriptor and a device loss,
// not a missing texture.
layout(std430, set = 2, binding = 4) readonly buffer TerrainMaterialTableBuffer
{
    TerrainMaterialRecordData TerrainMaterials[];
};

// Planet-shading surface params (plan §planet-shading) — mirror of CBTSurfaceParams
// (CBTLayout.h). Offset-bound to this frame's ring slot, so element [0] is the live struct.
struct CBTSurfaceParamsData
{
    float Radius;
    float ReliefAmplitude;
    float ReliefFrequency;
    uint ReliefOctaves;
    uint DebugMode;          // TerrainDebugView mirror: 0 = off, 1 = facet tint (CBT triangulation)
    uint AtlasBacked;         // Phase E: 1 -> planar terrain resolves splat/normal per-pixel via the atlas
    // Quality-sweep slice 1 atlas geometry + bindless indices (mirror CBTSurfaceParams in CBTLayout.h).
    uint AtlasDim;
    uint AtlasSlotStride;
    uint AtlasSlotsPerRow;
    uint AtlasTileRes;
    uint AtlasTilesPerAxisX;
    uint AtlasTilesPerAxisZ;
    uint AtlasCoarseDim;
    uint AtlasSplatBindless;
    uint AtlasNormalBindless;
    uint AtlasSplatCoarseBindless;
    uint AtlasNormalCoarseBindless;
    // The atlas grass control field and its coarse field, then the atlas color map and its coarse
    // map (mirror CBTSurfaceParams in CBTLayout.h).
    uint AtlasGrassBindless;
    uint AtlasGrassCoarseBindless;
    uint AtlasColorBindless;
    uint AtlasColorCoarseBindless;
    // The planet's height pages (mirror CBTSurfaceParams, cbt_planet_page.glsl): PlanetPaged 1 when the
    // fragment shades from the pages; per cube face the anchor (x, y its texels, z, w the bits of its
    // fractions); the eye planet-local and relative to the render origin. A planar terrain whose surface
    // is paged: the first word of its surface table in gPageTable, and a bit per plane it has
    // (CBT_SURF_PLANE_*); 0 reads the surface textures.
    uint PlanetPaged;
    uint SurfacePageBase;
    uint SurfacePagedPlanes;
    ivec4 PageAnchors[6];
    vec4 PageEye;
    vec4 PageEyeRelative;
    // xyz = the planet's center in world meters, rounded to fp32: the frame of sIn.positionWS. Zero on a planar
    // terrain.
    vec4 PlanetCenter;
};

// CBT debug visualization modes (mirror TerrainDebugView in Terrain.h — keep in lockstep).
const uint CBT_DEBUG_OFF = 0u;
const uint CBT_DEBUG_FACETS = 1u;
const uint CBT_DEBUG_ATLAS_SLOTS = 2u; // tint by the per-pixel resolved atlas slot / grey for coarse
// A uniform block, not a storage buffer: WebGPU allows 8 storage buffers a stage, and past that the terrain
// pipeline is not created. One element (240 B in a 256-aligned ring slot that CBTRenderFeature offset-binds);
// an unsized array would be a storage-buffer shape.
layout(std140, set = 2, binding = 5) uniform CBTSurfaceParamsBuffer
{
    CBTSurfaceParamsData Params;
} gCbtSurf;

// Phase E atlas indirection rows (quality-sweep slice 1) — the SAME per-tile TileAtlasSlot rows the
// compute binds at binding 17, here OFFSET-bound to this frame's ring slot (CBTRenderFeature), so
// Rows[tileIndex] is the live row (element-0 base). Resolves terrain UV -> slot for the per-pixel
// splat/normal tap. CBTTileAtlasSlot comes from cbt_atlas.glsl. std430, set 2.
layout(std430, set = 2, binding = 7) readonly buffer CBTAtlasRowsSurfBuffer
{
    CBTTileAtlasSlot Rows[];
} gAtlasRows;
// The rows are the window of cbt_atlas.glsl (CBT_AtlasRowIndex), shared with the compute path.

#if !defined(GE_COMPAT_PROFILE)
// The planet's height pages (cbt_page.glsl, cbt_planet_page.glsl), the compute's bindings 22 and 23 here
// on set 2: gPageTable is offset-bound to this frame's ring slot, gPageCache is this frame's cache texture
// (CBTRenderFeature). The slot holds the height table, then a paged planar terrain's surface table at
// gCbtSurf.Params.SurfacePageBase.
layout(std430, set = 2, binding = 22) readonly buffer CBTPageTableBuffer
{
    uint Words[];
} gPageTable;
layout(set = 2, binding = 23) uniform sampler2D gPageCache;
// The surface plane caches, read by cbt_surface_pages.glsl. A plane the terrain does not have binds a
// default texture and is not read.
layout(set = 2, binding = 34) uniform sampler2D cbt_SurfaceSplat;
layout(set = 2, binding = 35) uniform sampler2D cbt_SurfaceNormal;
layout(set = 2, binding = 36) uniform sampler2D cbt_SurfaceGrass;
layout(set = 2, binding = 37) uniform sampler2D cbt_SurfaceColor;
#endif
#include "cbt_surface_pages.glsl"
#if !defined(GE_COMPAT_PROFILE)
#include "cbt_planet_page.glsl"

// The level of one level-0 texel of arc a pixel on a planet's `field`, for a pixel `pixelArc` radians across.
float CBT_SurfPlanetLevel(float pixelArc, CBTPageField field)
{
    float texelArc = 1.5707963 / float(max(field.Level0SamplesX, 2u) - 1u);
    return log2(max(pixelArc / texelArc, 1.0));
}

// The planet's surface planes at a fragment at planet-local `position` whose pixel spans `pixelArc` radians:
// one locate on the surface table at the fragment's lattice point, which the height pages' anchors place.
CBTSurfacePages CBT_SurfPlanetSurfacePages(SurfaceInput sIn, vec3 position, float pixelArc, CBTSurfaceParamsData sp)
{
    CBTPageField field = CBT_SurfPageField(sp.SurfacePageBase);
    uint face = CBT_PlanetFaceOf(position);
    ivec4 anchor = sp.PageAnchors[face];
    CBTPlanetPagePoint at = CBT_PlanetPagePointAt(position, sIn.positionRelWS - sp.PageEyeRelative.xyz,
                                                  sp.PageEye.xyz, anchor.x, anchor.y, intBitsToFloat(anchor.z),
                                                  intBitsToFloat(anchor.w), field.Level0SamplesX);
    return CBT_SurfPagesAtPoint(at.Center, CBT_SurfPlanetLevel(pixelArc, field), field, sp.SurfacePageBase,
                                sp.SurfacePagedPlanes);
}

// The planet's paged height and gradient at a fragment at planet-local `position` whose pixel spans `pixelArc`
// radians: the level of one level-0 texel of arc per pixel, so the central difference steps one pixel's footprint.
CBTPlanetPageSurface CBT_SurfPlanetPages(SurfaceInput sIn, vec3 position, float pixelArc, CBTSurfaceParamsData sp)
{
    CBTPageField field = CBT_SurfPageField(0u);
    float lambda = CBT_SurfPlanetLevel(pixelArc, field);
    uint face = CBT_PlanetFaceOf(position);
    ivec4 anchor = sp.PageAnchors[face];
    return CBT_PlanetPageSurfaceAt(position, sIn.positionRelWS - sp.PageEyeRelative.xyz, sp.PageEye.xyz,
                                   anchor.x, anchor.y, intBitsToFloat(anchor.z), intBitsToFloat(anchor.w),
                                   lambda, field);
}
#endif

// Build the atlas params from the surface params (mirror CBTRenderFeature::BuildFrameParams).
CBTAtlasParams CBT_SurfAtlasParams(CBTSurfaceParamsData sp)
{
    CBTAtlasParams ap;
    ap.TileRes = sp.AtlasTileRes;
    ap.SlotStride = sp.AtlasSlotStride;
    ap.SlotsPerRow = sp.AtlasSlotsPerRow;
    ap.AtlasDim = sp.AtlasDim;
    ap.TilesPerAxisX = sp.AtlasTilesPerAxisX;
    ap.TilesPerAxisZ = sp.AtlasTilesPerAxisZ;
    return ap;
}

// Resolve terrain UV -> tile -> slot UV. The rows are offset-bound to this frame's ring slot, so the
// row index is the window row directly. A non-resident row, or a row another tile owns, yields
// Resident=false -> the coarse fallback.
AtlasResolve CBT_SurfResolve(vec2 uv, CBTSurfaceParamsData sp)
{
    CBTAtlasParams ap = CBT_SurfAtlasParams(sp);
    ivec2 tile;
    vec2 localUV;
    CBT_AtlasTile(uv, ap, tile, localUV);
    CBTTileAtlasSlot row = gAtlasRows.Rows[CBT_AtlasRowIndex(tile, ap)];
    return CBT_AtlasResolve(uv, ap, row);
}

// Endpoint-exact coarse-field UV (mirror CBT_AtlasCoarseSample in cbt_layout.glsl): the coarse
// field is a lattice like every terrain texture (CBT_LatticeTextureUV).
vec2 CBT_SurfCoarseUV(vec2 uv, uint coarseDim)
{
    if (coarseDim < 2u)
        return clamp(uv, 0.0, 1.0);
    return CBT_LatticeTextureUV(uv, vec2(float(coarseDim)));
}

// --- The normal of a steep face -------------------------------------------------------------
// A surface page stores a normal's x and z and rebuilds y, which is ill-conditioned near 90 degrees. On a
// steep pixel of a page the normal comes again from the heights, in float.
//
// The block between the markers is compiled as C++ by CBTTerrainTests (CBTSteepFaceNormalTests.cpp,
// GlslShim.h): no swizzles, `f`-suffixed literals, no bindings.
// GE_SHARED_STEEP_FACE_NORMAL_BEGIN
// The band, as the map normal's y: at cos 60 degrees and above the map shades alone (its y is
// well-conditioned there, and the heights are not read), at cos 75 degrees and below the heights alone.
const float kCBTSteepFaceStartUp = 0.5f;
const float kCBTSteepFaceFullUp = 0.258819f;

// The share of the height normal in the shading normal of a pixel whose map normal has y `mapUp`.
float CBT_SteepFaceWeight(float mapUp)
{
    return 1.0f - smoothstep(kCBTSteepFaceFullUp, kCBTSteepFaceStartUp, mapUp);
}

// The unit normal normalize(-dh/dx, 1, -dh/dz) from four normalized heights: `plusX` and `minusX` lie `spanX`
// meters apart along +X, `plusZ` and `minusZ` `spanZ` meters apart along +Z. `heightScale` turns a normalized
// height into meters.
vec3 CBT_HeightCrossNormal(float plusX, float minusX, float plusZ, float minusZ, float spanX, float spanZ,
                           float heightScale)
{
    float slopeX = (plusX - minusX) * heightScale / max(spanX, 1e-6f);
    float slopeZ = (plusZ - minusZ) * heightScale / max(spanZ, 1e-6f);
    return normalize(vec3(-slopeX, 1.0f, -slopeZ));
}

// The shading normal from the map normal `mapNormal` and the height normal `heightNormal` at `weight`
// (CBT_SteepFaceWeight). The caller skips the heights, and keeps the map normal bit for bit, at weight 0.
vec3 CBT_SteepFaceNormal(vec3 mapNormal, vec3 heightNormal, float weight)
{
    return normalize(mix(mapNormal, heightNormal, weight));
}
// GE_SHARED_STEEP_FACE_NORMAL_END

#if !defined(GE_COMPAT_PROFILE)
// The height normal of a paged terrain at terrain UV `uv` (U along +X, V along +Z), for a pixel `footprint`
// meters across: the central difference over 2^level level-0 samples of the height pages, at the level the
// surface locate reads for that footprint (CBT_SurfPagesAt), one-sided at the terrain's edge.
vec3 CBT_SurfPagedHeightNormal(vec2 uv, float footprint, TerrainParamsEntry tp)
{
    CBTPageField field = CBT_SurfPageField(0u);
    float lambda = CBT_SurfPageLevel(footprint, tp.WorldSizeX, tp.WorldSizeZ, field.Level0SamplesX,
                                     field.Level0SamplesZ);
    vec2 intervals = vec2(float(max(field.Level0SamplesX, 2u) - 1u), float(max(field.Level0SamplesZ, 2u) - 1u));
    vec2 reach = exp2(lambda) / intervals;
    vec2 lo = max(uv - reach, vec2(0.0));
    vec2 hi = min(uv + reach, vec2(1.0));
    CBTPageCross points;
    points.Center = CBT_PagePointAtUV(uv.x, uv.y, field);
    points.PlusX = CBT_PagePointAtUV(hi.x, uv.y, field);
    points.MinusX = CBT_PagePointAtUV(lo.x, uv.y, field);
    points.PlusZ = CBT_PagePointAtUV(uv.x, hi.y, field);
    points.MinusZ = CBT_PagePointAtUV(uv.x, lo.y, field);
    CBTPageCrossSample heights = CBT_PageSampleCross(points, lambda, field);
    return CBT_HeightCrossNormal(heights.PlusX, heights.MinusX, heights.PlusZ, heights.MinusZ,
                                 (hi.x - lo.x) * tp.WorldSizeX, (hi.y - lo.y) * tp.WorldSizeZ, tp.HeightScale);
}

#endif

// --- Material normal + ORM ----------------------------------------------------------------
// The ALBEDO half of the material resolve — the triplanar context, the hex lattice, the
// untextured value-noise variation, CBT_MaterialUVs and CBT_MaterialAlbedo — lives in
// Includes/terrain_material_albedo.glsl, included at the top, because the grass surface grounds
// blade bases onto it. The normal and ORM taps below stay here: only the ground shades with them.

// One projection's tangent-space normal, from an already-sampled normal-map texel. NormalStrength
// scales the tangent XY only; Z is left as decoded so the vector still leans the way the map says,
// just less far.
//
// THE SIGN OF TANGENT Y IS THE LOAD-BEARING PART. Negating it is self-consistent across all three
// projections, so it renders every authored bump as a dent and nothing about the geometry looks
// wrong — only the lighting is inverted. The convention is the standard_pbr mesh path's: terrain
// and mesh must light an authored bump the same way. CBTProjNormalSignTests.cpp pins it.
//
// This is split out of the tap below so the host tests can EXECUTE it: the texture sample stays
// outside the block, which is what makes the sign checkable off-GPU
// (CBTProjNormalSign.*, Engine/Modules/CBTTerrain/Tests). Written swizzle-free with `f`-suffixed
// literals for the same reason (GlslShim.h). Change the sign here and that suite reds; change it
// and the A/B record has to be re-run.
// GE_SHARED_PROJ_NORMAL_FROM_SAMPLE_BEGIN
vec3 CBT_ProjNormalFromSample(vec3 sampled, float normalStrength)
{
    vec3 tn = GE_DecodeTangentNormal(vec4(sampled, 1.0f));
    return vec3(tn.x * normalStrength, tn.y * normalStrength, tn.z);
}
// GE_SHARED_PROJ_NORMAL_FROM_SAMPLE_END

// One projection's tangent-space normal, ready for the blend below.
vec3 CBT_DecodeProjNormal(uint layerOrd, TerrainMaterialRecordData mat, vec2 uv,
                          vec2 ddx, vec2 ddy, CBTHexTaps taps)
{
    return CBT_ProjNormalFromSample(
        CBT_ProjTap(CBT_LAYER_SLOT(layerOrd, 1u), mat.NormalTex, mat.HexRotStrength, uv, ddx, ddy, taps),
        mat.NormalStrength);
}

// A material's detail normal, in world space, composed onto the surface normal the terrain already
// has (baked normalmap / atlas tap for a heightfield, analytic for a sphere).
//
// WHITEOUT BLEND, the triplanar_pbr.glsl precedent: fold the base normal into each projection's
// tangent XY, force the tangent Z along that projection's own axis, then swizzle each result into
// world orientation and triblend. No vertex tangent is involved anywhere — the tangent frame IS the
// projection axis pair, which is what lets this run on CBT's tangent-less terrain mesh.
//
// THE SWIZZLES ARE NOT triplanar_pbr's. That shader projects the X-facing plane as pos.zy; this one
// projects it as pos.yz (CBT_MaterialUVs, matching the albedo taps). So for the X projection the
// tangent U axis is world Y and V is world Z, giving .zxy — copying triplanar_pbr's .zyx would swap
// this projection's world Y and Z contributions and tilt cliff detail the wrong way.
//
// NormalStrength scales the tangent XY before the fold: 0 collapses to exactly the base normal, 1
// is the map unmodified. Z is always reconstructed from XY (GE_DecodeTangentNormal), which is what
// makes a BC5 two-channel upload and an RGB8 one decode identically.
vec3 CBT_MaterialNormal(uint layerOrd, TerrainMaterialRecordData mat, CBTTriplanarCtx tc,
                        CBTMaterialUV uv, vec3 baseNormalWS)
{
    vec3 n = baseNormalWS;
    // Planar: one tap at the footprint UV, whose U runs along world +X and V along world -Z (row 0
    // is the north edge; see CBTMaterialUV::Planar). That is the Y-facing projection's frame with V
    // reversed, so tangent V is negated before the same fold and swizzle; keeping +t.y would light
    // every Planar bump from the south. The normal map stays registered with its albedo.
    if (CBT_MatIsPlanar(mat))
    {
        vec3 t = CBT_ProjNormalFromSample(
            CBT_PlanarTap(CBT_LAYER_SLOT(layerOrd, 1u), mat.NormalTex, mat.HexRotStrength, uv),
            mat.NormalStrength);
        return vec3(vec2(t.x, -t.y) + n.xz, abs(t.z) * n.y).xzy;
    }
    vec3 w = tc.weights;
    vec3 acc = vec3(0.0);
    if (w.z > 0.0) // Z-facing: U = world X, V = world Y, axis = world Z
    {
        vec3 t = CBT_DecodeProjNormal(layerOrd, mat, uv.XY, uv.dXYdx, uv.dXYdy, uv.HexXY);
        acc += w.z * vec3(t.xy + n.xy, abs(t.z) * n.z).xyz;
    }
    if (w.y > 0.0) // Y-facing: U = world X, V = world Z, axis = world Y
    {
        vec3 t = CBT_DecodeProjNormal(layerOrd, mat, uv.XZ, uv.dXZdx, uv.dXZdy, uv.HexXZ);
        acc += w.y * vec3(t.xy + n.xz, abs(t.z) * n.y).xzy;
    }
    if (w.x > 0.0) // X-facing: U = world Y, V = world Z, axis = world X
    {
        vec3 t = CBT_DecodeProjNormal(layerOrd, mat, uv.YZ, uv.dYZdx, uv.dYZdy, uv.HexYZ);
        acc += w.x * vec3(t.xy + n.yz, abs(t.z) * n.x).zxy;
    }
    return acc;
}

// A material's ORM tap (R = ambient occlusion, G = roughness, B = metallic), triblended on the same
// UVs and with the same hex opt-in as its albedo so the maps stay registered with each other. The
// caller applies the paired scalars — this returns the raw sampled channels.
vec3 CBT_MaterialOrm(uint layerOrd, TerrainMaterialRecordData mat, CBTTriplanarCtx tc,
                     CBTMaterialUV uv)
{
    const uint slot = CBT_LAYER_SLOT(layerOrd, 2u); // 2 == orm
    if (CBT_MatIsPlanar(mat))
        return CBT_PlanarTap(slot, mat.OrmTex, mat.HexRotStrength, uv);
    vec3 w = tc.weights;
    vec3 orm = vec3(0.0);
    if (w.z > 0.0)
        orm += w.z * CBT_ProjTap(slot, mat.OrmTex, mat.HexRotStrength, uv.XY, uv.dXYdx, uv.dXYdy, uv.HexXY);
    if (w.y > 0.0)
        orm += w.y * CBT_ProjTap(slot, mat.OrmTex, mat.HexRotStrength, uv.XZ, uv.dXZdx, uv.dXZdy, uv.HexXZ);
    if (w.x > 0.0)
        orm += w.x * CBT_ProjTap(slot, mat.OrmTex, mat.HexRotStrength, uv.YZ, uv.dYZdx, uv.dYZdy, uv.HexYZ);
    return orm;
}

// --- Contribution selection --------------------------------------------------------------------
// The resolve is SHARED with the grass surface (Includes/terrain_blend_resolve.glsl): a blade's
// base tint is the ground color under it, so both surfaces fold and rank one splat identically.
//
// Included HERE rather than beside the other includes at the top of the file because it reads
// CBT_MAX_BLEND_MATERIALS, defined above — the preprocessor has no other way to hand a width to an
// include, so the define must precede this line.
//
// It declares CBT_FoldDuplicateRoles, CBT_SelectTopWeights and CBT_ResolveBlendWeights. Those are
// the functions ExtractShaderBlock.cmake lifts out of that file for CBTMaterialBlendTests to compile
// as C++, so the tests execute them exactly as they ship here.
#include "Includes/terrain_blend_resolve.glsl"
// The grass canopy's coverage and occlusion, shared with the placement and the blade surface.
#include "Includes/terrain_grass_canopy.glsl"
// The color map's apply, shared with the blade root.
#include "Includes/terrain_color_map.glsl"

// The terrain's color map at a terrain UV (TerrainColorMap.h): the ground's final color times its
// weight (rgb, decoded from sRGB by the sampler) and the weight (a). The ground becomes
// ground x (1 - a) + rgb; vec4(0) is identity. Read where the splat is read: the unified map on a
// planar terrain, the resident atlas slot (crossfading in from the coarse map on an upgrade, as the
// splat does) or the coarse map out of the window on an atlas-backed one. The compat profile binds
// the unified map only (cbt_Colormap above).
vec4 CBT_ColorMapTap(TerrainParamsEntry tp, vec2 uv)
{
#if defined(GE_COMPAT_PROFILE)
    if (gCbtSurf.Params.AtlasBacked != 0u || (tp.Flags & kCBTTerrainFlagHasColorMap) == 0u)
        return vec4(0.0);
    return CBT_COMPAT_LATTICE_TAP(cbt_Colormap, uv);
#else
    if (gCbtSurf.Params.AtlasBacked != 0u)
    {
        CBTSurfaceParamsData sp = gCbtSurf.Params;
        if (sp.AtlasColorBindless == 0u && sp.AtlasColorCoarseBindless == 0u)
            return vec4(0.0);
        AtlasResolve r = CBT_SurfResolve(uv, sp);
        const bool haveSlot = r.Resident && sp.AtlasColorBindless != 0u;
        const bool haveCoarse = sp.AtlasColorCoarseBindless != 0u;
        vec4 coarse = haveCoarse ? textureLod(GE_BTEX(sp.AtlasColorCoarseBindless, GE_TS_CLAMP),
                                              CBT_SurfCoarseUV(uv, sp.AtlasCoarseDim), 0.0)
                                 : vec4(0.0);
        if (!haveSlot)
            return coarse;
        vec4 slot = textureLod(GE_BTEX(sp.AtlasColorBindless, GE_TS_CLAMP), r.SlotUV, 0.0);
        return (haveCoarse && r.Fade < 1.0) ? mix(coarse, slot, r.Fade) : slot;
    }
    if (tp.ColorMapBindless == 0u)
        return vec4(0.0);
    // One level: the map carries no mip chain, so the tap is the bilinear texel at any distance.
    return textureLod(GE_BTEX(tp.ColorMapBindless, GE_TS_CLAMP),
                      CBT_LatticeTextureUV(uv, vec2(textureSize(GE_BTEX(tp.ColorMapBindless, GE_TS_CLAMP), 0))),
                      0.0);
#endif
}

// The grass control field (RG8: height, density) at a terrain UV, read where the placement reads it:
// the unified map on a planar terrain, the resident atlas slot or its coarse field on an
// atlas-backed one, (1, 1) where no region is authored. The compat profile binds no control map on
// this surface and reads (1, 1): under a grass region its ground takes the field's splat coverage.
vec2 CBT_GrassRegionControls(TerrainParamsEntry tp, vec2 uv)
{
#if defined(GE_COMPAT_PROFILE)
    return vec2(1.0);
#else
    if (gCbtSurf.Params.AtlasBacked != 0u)
    {
        CBTSurfaceParamsData sp = gCbtSurf.Params;
        if (sp.AtlasGrassBindless == 0u && sp.AtlasGrassCoarseBindless == 0u)
            return vec2(1.0);
        AtlasResolve r = CBT_SurfResolve(uv, sp);
        if (r.Resident && sp.AtlasGrassBindless != 0u)
            return texture(GE_BTEX(sp.AtlasGrassBindless, GE_TS_CLAMP), r.SlotUV).rg;
        if (sp.AtlasGrassCoarseBindless != 0u)
            return texture(GE_BTEX(sp.AtlasGrassCoarseBindless, GE_TS_CLAMP),
                           CBT_SurfCoarseUV(uv, sp.AtlasCoarseDim)).rg;
        return vec2(1.0);
    }
    if (tp.GrassControlBindless == 0u)
        return vec2(1.0);
    return CBT_LATTICE_TAP(tp.GrassControlBindless, uv).rg;
#endif
}

#if !defined(GE_COMPAT_PROFILE)
// The view ray at a terrain fragment at `position` seen from `eye`, both in the frame of positionRelWS:
// the distance in meters, the angle per pixel in radians and the unit direction toward the eye. The
// angle is smooth across facets, unlike a derivative of the position. Call it in uniform control flow.
struct CBTSurfViewRay
{
    float Distance;
    float PixelAngle;
    vec3 ToEye;
};

CBTSurfViewRay CBT_SurfViewRay(vec3 position, vec3 eye)
{
    CBTSurfViewRay ray;
    ray.Distance = distance(position, eye);
    ray.PixelAngle = length(fwidth(normalize(position - eye)));
    ray.ToEye = normalize(eye - position);
    return ray;
}

// GE_SHARED_SHADOW_RECEIVER_BEGIN
// What the terrain shadow knows of a far terrain fragment (terrain_shadow.glsl GE_TerrainShadowFootprintLit):
// the head-on footprint in meters, the cosine between the view and the mean surface, the unit direction
// toward the eye and the continuous draw level.
struct CBTShadowReceiver
{
    float Footprint;
    float ViewCos;
    vec3 ToEye;
    float DrawLevel;
};

// The receiver of a fragment `eyeDistance` meters from the eye, whose view ray turns `pixelAngle` radians
// per pixel, seen along the unit direction `toEye` on a mean surface of normal `meanNormal` (any length),
// at the draw level `drawLevel` (cbt_height_chain.glsl CBT_ChainLevel of the distance).
CBTShadowReceiver CBT_ShadowReceiver(float eyeDistance, float pixelAngle, vec3 toEye, vec3 meanNormal,
                                     float drawLevel)
{
    CBTShadowReceiver receiver;
    receiver.Footprint = eyeDistance * pixelAngle;
    receiver.ViewCos = abs(dot(normalize(meanNormal), toEye));
    receiver.ToEye = toEye;
    receiver.DrawLevel = drawLevel;
    return receiver;
}
// GE_SHARED_SHADOW_RECEIVER_END

// The terrain shadow's receiver globals (shadow_sampling.glsl). Both far arms of the planar surface set them
// here, where the draw level is above 0; nearer, the footprint stays 0 and the shadow reads the map once.
void CBT_SetShadowReceiver(CBTShadowReceiver receiver)
{
#ifdef GE_TERRAIN_SHADOW_RECEIVER_DECLARED
    ge_ShadowReceiverFootprint = receiver.Footprint;
    ge_ShadowReceiverViewCos = receiver.ViewCos;
    ge_ShadowReceiverToEye = receiver.ToEye;
    ge_ShadowReceiverDrawLevel = receiver.DrawLevel;
#endif
}
#endif

SurfaceOutput EvaluateSurface(SurfaceInput sIn)
{
    SurfaceOutput o = DefaultSurfaceOutput();

#ifdef GE_TERRAIN_SHADOW_RECEIVER_DECLARED
    // The terrain receives its own shadow on the field at its XZ, not on its facets, except on a wall that
    // the shadow map does not hold, where it reads at its own height.
    ge_ShadowReceiverOnTerrain = 1.0;
#endif

    // CBT single-terrain: the first (and only) params entry, the same terrain
    // BuildFrameParams selected for the height/normal source (plan §8 C4).
    TerrainParamsEntry tp = terrains[0];

    // Per-pixel world normal. custom0.w carries a DOMAIN-DISAMBIGUATED value from
    // VertexEval: a bindless normalmap index (>= 0) for planar terrain, or the C7 sphere
    // sentinel -1. Branch on the sentinel FIRST so a planar terrain that transiently lacks
    // a normalmap keeps the flat (0,1,0) fallback (correct at any world Y) rather than the
    // planet's outward-from-origin derivative normal (which would invert lighting below Y=0).
    vec3 normalWS;
    // World-space pixel footprint (m), evaluated in UNIFORM control flow (the domain branch below is
    // uniform per draw) so the per-layer variation can Nyquist-fade without an fwidth() in the divergent
    // layer loop. Sphere: pixel arc * radius (fwidth(dir) is precision-safe at planetary magnitude,
    // unlike derivatives of the huge world position). 0 => no fade (the pre-slice full-variation look).
    float pixelFootprintWS = 0.0;
    const bool isSphere = sIn.custom0.w < -0.5;
    // A paged surface at this fragment, planar or planet (one locate serves the normal, splat, grass and color).
    CBTSurfacePages surfPages = CBT_SurfPagesNone();
    // The fragment from the planet's center, in the fp32 world frame of positionWS. A planar terrain's center is 0.
    const vec3 planetLocal = sIn.positionWS - gCbtSurf.Params.PlanetCenter.xyz;
#if defined(GE_COMPAT_PROFILE)
    // BOTH footprints, before the branch. `isSphere` varies per fragment and a static uniformity
    // analysis cannot see through it, so a derivative taken inside either arm is non-uniform
    // control flow — which WGSL rejects outright rather than leaving undefined. Taking both costs
    // one extra fwidth on the arm that discards it. dir is unit, so its derivative is
    // precision-safe at any planet radius, unlike a derivative of the huge world position.
    const float pixelArcUnit = length(fwidth(normalize(planetLocal)));
    const float planarFootprintWS = length(fwidth(sIn.positionRelWS));
#endif
    if (isSphere)
    {
        // Spherical planet: the surface is center + dir * (R + h(dir)) and its outward normal is
        // normalize(dir - gradTangential(h) / (R + h)). The height and its gradient come from the height
        // pages (the relief with the planet's layers) or the closed-form relief.
        CBTSurfaceParamsData sp = gCbtSurf.Params;
        vec3 dir = normalize(planetLocal);
#if defined(GE_COMPAT_PROFILE)
        // Angular footprint of this pixel on the unit sphere, taken above the branch.
        float pixelArc = pixelArcUnit;
#else
        // Angular footprint of this pixel on the unit sphere. dir is unit, so fwidth(dir) is
        // precision-safe at any planet radius (unlike derivatives of the huge world position).
        // Evaluated here in the sphere branch's uniform control flow (every CBT sphere fragment
        // takes this branch), so the derivative is well-defined.
        float pixelArc = length(fwidth(dir));
#endif
        pixelFootprintWS = pixelArc * sp.Radius; // arc (rad) * radius (m) = surface footprint (m)
#if !defined(GE_COMPAT_PROFILE)
        if (sp.PlanetPaged != 0u && sp.SurfacePagedPlanes != 0u)
            surfPages = CBT_SurfPlanetSurfacePages(sIn, planetLocal, pixelArc, sp);
        if (surfPages.Resolved)
        {
            // The surface pages carry the normal and the splat, so the fragment taps no height.
            normalWS = CBT_PlanetSurfaceNormal(surfPages.NormalXZ.x, surfPages.NormalXZ.y, dir,
                                               CBT_PlanetFaceOf(planetLocal));
        }
        else
#endif
        {
            float h;
            vec3 gradTangential;
#if !defined(GE_COMPAT_PROFILE)
            if (sp.PlanetPaged != 0u)
            {
                // The relief from the planet's height pages, as VertexEval draws it (planets 3.6).
                CBTPlanetPageSurface paged = CBT_SurfPlanetPages(sIn, planetLocal, pixelArc, sp);
                h = paged.Height;
                gradTangential = paged.Gradient;
            }
            else
#endif
            {
                // The closed-form relief (the narrow arm, and a planet before its pages are drawn).
                uint oct = max(sp.ReliefOctaves, 1u);
                h = CBT_PlanetRelief(dir, sp.ReliefAmplitude, sp.ReliefFrequency, oct);
                vec3 g3 = CBT_PlanetReliefGradient(dir, sp.ReliefAmplitude, sp.ReliefFrequency, oct);
                gradTangential = g3 - dot(g3, dir) * dir;
            }
            normalWS = normalize(dir - gradTangential / (sp.Radius + h));
        }
    }
    else
    {
        // Planar terrain: the pre-baked level-0 normal map (R16G16_FLOAT slope, CBT_DecodeTerrainNormal), or the
        // surface pages' normal. Flat up when no normal map is bound yet (index 0).
#if defined(GE_COMPAT_PROFILE)
        pixelFootprintWS = planarFootprintWS;
#else
        // Derivatives of the relative position: the 32-bit world position steps far from the origin.
        pixelFootprintWS = CBT_SurfPixelFootprint(dFdx(sIn.positionRelWS), dFdy(sIn.positionRelWS));
#endif
        uint normalmapIdx = uint(sIn.custom0.w);
        CBTSurfaceParamsData spN = gCbtSurf.Params;
#if !defined(GE_COMPAT_PROFILE)
        // The draw's level rule: the CBT eye and the level scale (0: none). The paged arm takes its view ray
        // here, in the draw's uniform branch, where the derivatives are defined.
        vec4 levelEye = gCbtDrawLevel.Params.eye;
        CBTSurfViewRay pagedRay = CBTSurfViewRay(0.0, 0.0, vec3(0.0));
        if (spN.SurfacePagedPlanes != 0u)
        {
            if (levelEye.w > 0.0)
                pagedRay = CBT_SurfViewRay(sIn.positionRelWS, levelEye.xyz - GE_ViewOrigin());
            surfPages = CBT_SurfPagesAt(sIn.uv0, pixelFootprintWS, tp.WorldSizeX, tp.WorldSizeZ,
                                        spN.SurfacePageBase, spN.SurfacePagedPlanes);
        }
#endif
        if (surfPages.Resolved)
        {
            // The normal pyramid filters the far field, so the paged arm reads no normal chain.
            vec2 nXZ = surfPages.NormalXZ;
            float ny = sqrt(max(1.0 - dot(nXZ, nXZ), 0.0));
            normalWS = normalize(vec3(nXZ.x, ny, nXZ.y));
#if !defined(GE_COMPAT_PROFILE)
            // Far paged ground hands the terrain shadow its receiver at the draw's level, as the chain arm does.
            // Its mean surface is the page normal: the normal pyramid filtered it to the pixel's footprint.
            float pagedLambda = levelEye.w > 0.0 ? CBT_ChainLevel(pagedRay.Distance, levelEye.w) : 0.0;
            if (pagedLambda > 0.0)
                CBT_SetShadowReceiver(CBT_ShadowReceiver(pagedRay.Distance, pagedRay.PixelAngle, pagedRay.ToEye,
                                                         normalWS, pagedLambda));
            // A steep face takes its normal from the height pages at the same level (CBT_SteepFaceWeight).
            float steepWeight = CBT_SteepFaceWeight(normalWS.y);
            if (steepWeight > 0.0)
                normalWS = CBT_SteepFaceNormal(normalWS, CBT_SurfPagedHeightNormal(sIn.uv0, pixelFootprintWS, tp),
                                               steepWeight);
#endif
        }
        else if (CBT_HAS_NORMALMAP(tp, normalmapIdx))
        {
            // Near the eye (weight 0) the level-0 map alone, read at its one mip: the same texels as the
            // implicit tap, and legal where the far branch skips it; far away the normal chain at the
            // fragment's level (see cbt_NormalChain above).
#if defined(CBT_DRAW_NORMAL_CHAIN)
            vec4 eye = gCbtDrawLevel.Params.eye;
            // The CBT eye (32-bit world) in the frame of positionRelWS in the view's own passes, by an exact
            // subtract: the eye lies within half a sector of its own sector origin.
            vec3 eyeRel = eye.xyz - GE_ViewOrigin();
            uint normalMips = gCbtDrawLevel.Params.lattice.y;
            float lambda = 0.0;
            CBTSurfViewRay ray = CBTSurfViewRay(0.0, 0.0, vec3(0.0));
            if (eye.w > 0.0 && normalMips > 0u)
            {
                ray = CBT_SurfViewRay(sIn.positionRelWS, eyeRel);
                lambda = CBT_ChainLevel(ray.Distance, eye.w);
            }
            float chainWeight = eye.w > 0.0 && normalMips > 0u ? CBT_ChainNormalWeight(lambda) : 0.0;
            float chainLod = CBT_SurfaceNormalChainLod(lambda, normalMips);
            vec2 level0Slope = vec2(0.0);
            if (chainWeight < 1.0)
                level0Slope = CBT_SAMPLE_NORMALMAP_LOD0(normalmapIdx, sIn.uv0).rg;
            // At most two chain reads per fragment: the smooth surface at the distance's level, then the
            // normal at the level of the ground the pixel covers, which is that same read when the two
            // levels agree. Both levels are clamped to the chain's top mip, so the farthest ground, where
            // both reach it, reads the chain once.
            float readWeight = chainWeight;
            float readLod = chainLod;
            float smoothLod = -1.0;
            vec2 smoothXZ = vec2(0.0);
            if (eye.w > 0.0 && normalMips > 0u && lambda > 0.0)
            {
                // A pixel seen at a grazing angle covers 1 / cos more ground along the view than a
                // head-on pixel at its distance. The cosine is taken against the chain's surface at the
                // distance's level, which neighboring facets share, and the pixel reads the chain at
                // the level of the ground it covers: its normal then averages the relief there instead
                // of taking one phase of it per screen row. The terrain shadow averages the same
                // footprint: it takes the head-on footprint, the cosine and lambda, and widens by the
                // same rule (terrain_shadow.glsl GE_TerrainShadowFootprint). The footprint takes over from
                // lambda 0 to lambda 1 (CBT_GrazingShare), so nearer than lambda 0 there is nothing to
                // read here. The grazing level is never finer than the distance's, so it replaces the
                // distance's read.
                // Clamped to the top mip as the sampler clamps the fetch: the same texel, and a level
                // that compares equal to the grazing level once both reach the top.
                smoothLod = clamp(lambda - 1.0, 0.0, float(max(normalMips, 2u) - 1u));
                smoothXZ = textureLod(cbt_NormalChain, sIn.uv0, smoothLod).rg;
                vec3 smoothNormal = vec3(smoothXZ.x, sqrt(max(1.0 - dot(smoothXZ, smoothXZ), 0.0)), smoothXZ.y);
                CBTShadowReceiver receiver =
                    CBT_ShadowReceiver(ray.Distance, ray.PixelAngle, ray.ToEye, smoothNormal, lambda);
                float spread = 1.0 / max(receiver.ViewCos, kCBTMinGrazingCos);
                float grazingLambda = CBT_GrazingLevel(lambda, spread);
                readWeight = CBT_ChainNormalWeight(grazingLambda);
                readLod = CBT_SurfaceNormalChainLod(grazingLambda, normalMips);
                CBT_SetShadowReceiver(receiver);
            }
            // The level-0 map and the chain mix as slopes: the chain stores a unit normal's x and z.
            vec2 slope = level0Slope;
            if (readWeight > 0.0)
            {
                vec2 chainXZ = readLod == smoothLod ? smoothXZ : textureLod(cbt_NormalChain, sIn.uv0, readLod).rg;
                slope = mix(level0Slope, CBT_SlopeOfUnitXZ(chainXZ), readWeight);
            }
#else
            vec2 slope = CBT_SAMPLE_NORMALMAP(normalmapIdx, sIn.uv0).rg;
#endif
            normalWS = CBT_DecodeTerrainNormal(slope);
        }
        else if (spN.AtlasBacked != 0u)
        {
            // The resident-window atlas: resolve terrain UV to a tile's slot UV and read the slot's slope, as the
            // unified map stores it. Out of the resident window the coarse normal field, derived from the coarse
            // heights, matches the coarse geometry.
            AtlasResolve r = CBT_SurfResolve(sIn.uv0, spN);
            // Coarse->slot upgrade crossfade (residency pop killer): a newly-resident tile fades its
            // slot normal in from the coarse-field normal it was rendering a frame earlier, instead of
            // snapping (the flat/dark shading patch that read as a hard tile-aligned pop). r.Fade is 1
            // for a settled resident tile (pure slot) and 1 for an out-of-window tile (pure coarse), so
            // both steady states pay a SINGLE tap; only a tile mid-fade takes the second tap + the mix.
            const bool haveSlot = r.Resident && CBT_HAS_ATLAS_MAP(spN.AtlasNormalBindless);
            const bool haveCoarse = CBT_HAS_ATLAS_MAP(spN.AtlasNormalCoarseBindless);
            vec2 slotSlope = haveSlot ? CBT_SAMPLE_ATLAS_NORMAL(spN.AtlasNormalBindless, r.SlotUV).rg
                                      : vec2(0.0);
            vec2 slope;
            if (haveSlot && haveCoarse && r.Fade < 1.0)
            {
                vec2 coarseSlope = CBT_SAMPLE_ATLAS_NORMAL_COARSE(spN.AtlasNormalCoarseBindless,
                                                   CBT_SurfCoarseUV(sIn.uv0, spN.AtlasCoarseDim)).rg;
                slope = mix(coarseSlope, slotSlope, r.Fade);
            }
            else if (haveSlot)
                slope = slotSlope;
            else if (haveCoarse)
                slope = CBT_SAMPLE_ATLAS_NORMAL_COARSE(spN.AtlasNormalCoarseBindless,
                                              CBT_SurfCoarseUV(sIn.uv0, spN.AtlasCoarseDim)).rg;
            else
                slope = vec2(0.0); // no atlas normal bound yet -> flat up (first frames only)
            normalWS = CBT_DecodeTerrainNormal(slope);
        }
        else
        {
            normalWS = vec3(0.0, 1.0, 0.0);
        }
    }

    // Splat weights:
    //   * PAGED, planar or planet: the surface pages' splat.
    //   * PLANAR painted: sample the shared RGBA8 splatmap at the terrain UV (CDLOD parity).
    //   * No splat bound (a planet before its pages resolve, an unpainted planar terrain): channel 0.
    vec4 weights = vec4(0.0);
    if (surfPages.Resolved)
    {
        weights = surfPages.Splat;
    }
    else if (CBT_HAS_SPLATMAP(tp))
    {
        weights = CBT_SAMPLE_SPLATMAP(tp.SplatmapBindless, sIn.uv0);
    }
    else if (gCbtSurf.Params.AtlasBacked != 0u)
    {
        // Resident-window atlas splat: resolve per-pixel and tap the RGBA8 splat at the slot UV, or the
        // coarse splat field out of window (continuous with resident splat at the frontier). This DELETES
        // the slope-splat stand-in for atlas terrains — painted/procedural splat now reads at full LOD.
        CBTSurfaceParamsData spS = gCbtSurf.Params;
        AtlasResolve r = CBT_SurfResolve(sIn.uv0, spS);
        // Crossfade the slot splat in from the coarse splat field on upgrade (same pop killer as the
        // normal above), so the texture-detail seam where full-res meets coarse arrives gradually. The
        // mix runs in weight space; the wSum normalization below keeps the blended weights valid.
        const bool haveSlotS = r.Resident && CBT_HAS_ATLAS_MAP(spS.AtlasSplatBindless);
        const bool haveCoarseS = CBT_HAS_ATLAS_MAP(spS.AtlasSplatCoarseBindless);
        vec4 wSlot = haveSlotS ? CBT_SAMPLE_ATLAS_SPLAT(spS.AtlasSplatBindless, r.SlotUV)
                               : vec4(1.0, 0.0, 0.0, 0.0);
        if (haveSlotS && haveCoarseS && r.Fade < 1.0)
        {
            vec4 wCoarse = CBT_SAMPLE_ATLAS_SPLAT_COARSE(spS.AtlasSplatCoarseBindless,
                                   CBT_SurfCoarseUV(sIn.uv0, spS.AtlasCoarseDim));
            weights = mix(wCoarse, wSlot, r.Fade);
        }
        else if (haveSlotS)
            weights = wSlot;
        else if (haveCoarseS)
            weights = CBT_SAMPLE_ATLAS_SPLAT_COARSE(spS.AtlasSplatCoarseBindless,
                              CBT_SurfCoarseUV(sIn.uv0, spS.AtlasCoarseDim));
        else
            weights = vec4(1.0, 0.0, 0.0, 0.0); // no atlas splat bound yet (first frames only)
    }
    else
    {
        // No splat bound, planar or planet: channel 0, the same answer the wSum guard
        // below gives an all-zero splat. A terrain whose surface rules have not baked
        // has no material assigned, and that is what it reads as.
        //
        // Do NOT derive weights from slope or altitude here. Authored surface rules own
        // material placement, and a stand-in derived at SHADE time cannot see the rows,
        // the volumes that scope them, or the committed height range they normalize
        // against — so it necessarily disagrees with the bake it stands in for.
        weights = vec4(1.0, 0.0, 0.0, 0.0);
    }

    float wSum = weights.x + weights.y + weights.z + weights.w;
    if (wSum > 0.0)
        weights /= wSum;
    else
        weights.x = 1.0;

    // The grass canopy over this ground: the field coverage here, the probability the placement
    // spawns a blade with. The splat half reads the CHANNEL weights (the placement's mask reads the
    // grass layer as a channel, before any role resolve) with the same splat-or-not answer the
    // placement takes; the region half reads the same grass control field. A sphere places no grass
    // and carries a zero canopy depth. A terrain with no grass pays nothing for the reads.
    float grassCanopy = 1.0;
    if (tp.GrassCanopyOcclusion > 0.0)
    {
        grassCanopy = GrassGroundCanopyOcclusion(
            tp.GrassCanopyOcclusion,
            GrassFieldCoverage(
                GrassSplatCoverage(weights, min(tp.GrassLayerIndex, 3u), tp.GrassMaskThreshold,
                                   !isSphere && (surfPages.Resolved || CBT_HAS_SPLATMAP(tp)
                                                || (gCbtSurf.Params.AtlasBacked != 0u
                                                    && CBT_HAS_ATLAS_MAP(gCbtSurf.Params.AtlasSplatBindless)))),
                surfPages.Resolved ? surfPages.Grass : CBT_GrassRegionControls(tp, sIn.uv0)));
    }

    // The channel -> material indirection (SF2 telemetry seam): the splat carries four channel
    // weights and this is where a weight stops meaning "layer i" and starts meaning "whatever
    // material role i points at". Both domains take it — the sphere's slope+altitude blend and the
    // planar splat write the same four channels — so a material authored once shades a planet and
    // a heightfield identically. When the splat carries slot IDs directly, only this expression
    // changes; everything below it already reads a record.
    //
    // Resolved BEFORE the blend so the resolve can compare records: from here on a weight belongs
    // to a material, not to a channel.
    uint roles[4] = uint[4](tp.LayerRole[0], tp.LayerRole[1], tp.LayerRole[2],
                            tp.LayerRole[3]);
    weights = CBT_ResolveBlendWeights(weights, roles);

    float uvTiling = CBT_MaterialUVTiling(tp.MaterialTiling);
    // Precision-safe UVs + projection weights shared by every textured material (CBTTriplanarCtx).
    CBTTriplanarCtx tpc = CBT_BuildTriplanarCtx(sIn.positionRelWS, normalWS, sIn.uv0);
    vec3 baseColor = vec3(0.0);
    vec3 blendedNormal = vec3(0.0);
    float roughness = 0.0;
    float metallic = 0.0;
    float ao = 0.0;
    bool anyNormalMap = false;
    for (int i = 0; i < 4; ++i)
    {
        // Zeroed entries are the floored and folded-away ones; the survivors carry the whole blend.
        float w = weights[i];
        if (w <= 0.0)
            continue;
        TerrainMaterialRecordData mat = TerrainMaterials[roles[i]];
        // A planet's uv0 is a cube-face UV, so a footprint projection would repeat the image per
        // face. Planar is a heightfield-terrain projection: on a sphere the material shades as
        // Triplanar. isSphere is uniform per draw.
        if (isSphere)
            mat.Flags &= ~CBT_MATFLAG_PLANAR;
        CBTMaterialUV uv = CBT_MaterialUVs(mat, tpc, uvTiling);
        // The blend ordinal, not the role: it is what selects a named binding on a profile with
        // no descriptor indexing (CBT_LAYER_SLOT), and it is ignored on the bindless one.
        const uint layerOrd = uint(i);
        // The variation reads the point from the planet's center, so a planet's ground keeps its pattern
        // wherever its entity stands. A planar terrain's center is 0: there the point is the world position.
        baseColor +=
            CBT_MaterialAlbedo(layerOrd, mat, tpc, uv, planetLocal, pixelFootprintWS) * w;

        // Unbound ORM reads as (1, 1, 0), which leaves the paired scalars AS the value — the
        // record's texture-or-value contract. Bound, the scalars multiply the sampled channels.
        // Metallic has no scalar and no meaning without the author's opt-in, so an ORM whose blue
        // is padding stays dielectric.
        //
        // Roughness and metallic reproduce the pre-ORM shading exactly when nothing is bound.
        // Ambient occlusion does NOT: it was emitted as a constant 1.0 and mat.Ao was never read,
        // so a record authoring Ao < 1 darkens where it previously did not. That is the field
        // becoming live, not a regression.
        vec3 orm =
            CBT_MAT_HAS_ORM(mat) ? CBT_MaterialOrm(layerOrd, mat, tpc, uv) : vec3(1.0, 1.0, 0.0);
        roughness += mat.Roughness * orm.g * w;
        ao += mat.Ao * orm.r * w;
        if ((mat.Flags & CBT_MATFLAG_ORM_HAS_METALLIC) != 0u)
            metallic += orm.b * w;

        // A material with no normal map contributes the terrain's own normal, so a blend of
        // textured and untextured materials interpolates toward the surface rather than toward zero.
        blendedNormal +=
            w * (CBT_MAT_HAS_NORMAL(mat) ? CBT_MaterialNormal(layerOrd, mat, tpc, uv, normalWS)
                                         : normalWS);
        anyNormalMap = anyNormalMap || CBT_MAT_HAS_NORMAL(mat);
    }

    // The color map over the blended ground: its premultiplied color mixes the ground toward the
    // painted color by its weight, the same expression the blade root applies
    // (grass_root_ground_color.glsl).
    vec4 colorMap = surfPages.Resolved ? surfPages.Color : CBT_ColorMapTap(tp, sIn.uv0);
    baseColor = TerrainApplyColorMap(baseColor, colorMap);

    // The canopy shade of the grass standing here, the same depth its blade roots take
    // (terrain_grass_surface.glsl): the soil under a field gets less of the sun and the sky than open
    // ground, and the contact is shaded on both sides or on neither. It is the share of the light that
    // reaches the ground (lightVisibility), so it dims the ground's specular as it dims its diffuse.
    o.baseColor = baseColor;
    o.lightVisibility = grassCanopy;
    // Renormalize only when a map actually contributed. With none bound the accumulation is just
    // normalWS scaled by the weight sum, so leaving it alone keeps every untextured terrain
    // byte-identical to the pre-Phase-B path rather than routing it through a normalize().
    o.geometricNormalWS = normalWS;
    o.normalWS = anyNormalMap ? normalize(blendedNormal) : normalWS;
    o.metallic = metallic;
    o.roughness = roughness;
    o.opacity = 1.0;
    o.ao = ao;
    o.emissive = vec3(0.0);

    // Debug visualization (ledger cleanup): tint each CBT bisector triangle by its slot so the
    // live LEB bisection structure (triangle density, splits) reads directly on the surface.
    // custom0.x carries the bisector slot (flat -> constant per triangle), so adjacent triangles
    // get distinct hues and every edge is visible. Albedo-based (keeps the lit normal) so it
    // reads at any exposure. Off (the default) leaves shading untouched — planar/planet render
    // exactly as normal. Both domains reach this: DebugMode is uploaded for planar and sphere.
    uint debugMode = gCbtSurf.Params.DebugMode;
    if (debugMode == CBT_DEBUG_FACETS)
    {
        uint slot = uint(max(sIn.custom0.x, 0.0));
        vec3 facet = fract(vec3(float(slot) * 0.6180339887,
                                float(slot) * 0.4501836112,
                                float(slot) * 0.7548776662));
        o.baseColor = 0.15 + 0.85 * facet; // lift off near-black so every facet reads
        o.metallic = 0.0;
        o.roughness = 1.0;
        o.emissive = vec3(0.0);
    }
    else if (debugMode == CBT_DEBUG_ATLAS_SLOTS && gCbtSurf.Params.AtlasBacked != 0u)
    {
        // Atlas-resolve visualization (quality-sweep slice 1): run the SAME per-pixel resolve the
        // splat/normal taps use and tint by the resolved slot index (distinct hue per resident slot),
        // grey where the tile is out-of-window (coarse fallback). This is the manual check for the
        // fragment resolve path (offset-bound gAtlasRows + CBT_SurfResolve): slot boundaries and the
        // residency frontier read directly, and a set-2 binding-7 offset regression turns the terrain
        // a flat single color. Albedo-based so it reads at any exposure.
        AtlasResolve r = CBT_SurfResolve(sIn.uv0, gCbtSurf.Params);
        if (r.Resident)
        {
            uint col = uint(r.SlotUV.x * float(gCbtSurf.Params.AtlasSlotsPerRow));
            uint rw = uint(r.SlotUV.y * float(gCbtSurf.Params.AtlasSlotsPerRow));
            uint sid = rw * gCbtSurf.Params.AtlasSlotsPerRow + col;
            o.baseColor = 0.15 + 0.85 * fract(vec3(float(sid) * 0.6180339887,
                                                   float(sid) * 0.4501836112,
                                                   float(sid) * 0.7548776662));
        }
        else
        {
            o.baseColor = vec3(0.4); // out-of-window: coarse fallback
        }
        o.metallic = 0.0;
        o.roughness = 1.0;
        o.emissive = vec3(0.0);
    }
    return o;
}
