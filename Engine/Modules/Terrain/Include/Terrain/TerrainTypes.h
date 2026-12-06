#pragma once

#include "Terrain/TerrainMaterialRecord.h"
#include "Types/Types.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3.h"

#include <algorithm>
#include <cmath>

namespace GameEngine::Terrain
{

// ---- Constants ----

static constexpr uint32 kDefaultGridSize = 64;        // vertices per patch edge (power of 2)
static constexpr uint32 kMaxLODLevels = 16;
static constexpr float32 kDefaultLODRangeScale = 2.0f; // multiplier per LOD level
static constexpr uint32 kMinPatchSize = 8;
static constexpr uint32 kMaxPatchSize = 128;

// ---- Enums ----

enum class HeightfieldFormat : uint32
{
    Float32 = 0,
    UNorm16 = 1,
};

// ---- Structs ----

static constexpr uint32 kMaxHeightmapDimension = 8193;
static constexpr float32 kDefaultSamplesPerMeter = 1.0f;

/// The sparsest sample density a planar terrain builds at: below it, tile world size grows unbounded.
inline constexpr float32 kMinSamplesPerMeter = 0.01f;

/// Clamps a sample density to kMinSamplesPerMeter; non-positive and NaN values clamp to the floor.
inline float32 ClampSamplesPerMeter(float32 samplesPerMeter)
{
    return samplesPerMeter > kMinSamplesPerMeter ? samplesPerMeter : kMinSamplesPerMeter;
}

// The per-tile sample cap. A terrain whose derived resolution exceeds this spans more than one
// tile; the tile's world size follows from this cap and the sample density. Every consumer of
// "does this terrain exceed one tile" must resolve it through TerrainNeedsTiling below.
static constexpr uint32 kMaxTileResolution = 1025;

// Configuration for creating a terrain instance.
struct TerrainConfig
{
    uint32 HeightmapWidth = 1025;
    uint32 HeightmapHeight = 1025;
    float32 WorldSizeX = 1024.0f;
    float32 WorldSizeZ = 1024.0f;
    float32 HeightScale = 256.0f;
    uint32 LODLevels = 6;
    float32 LODRangeScale = kDefaultLODRangeScale;
    uint32 PatchGridSize = kDefaultGridSize;

    // Derive a config from user-facing parameters. Computes HeightmapWidth/Height
    // and LODLevels from world size, samples-per-meter, and patch grid size.
    static TerrainConfig FromSamplesPerMeter(float32 worldSizeX, float32 worldSizeZ,
                                              float32 heightScale, float32 samplesPerMeter,
                                              uint32 patchGridSize = kDefaultGridSize,
                                              float32 lodRangeScale = kDefaultLODRangeScale)
    {
        samplesPerMeter = ClampSamplesPerMeter(samplesPerMeter);
        patchGridSize = std::clamp(patchGridSize, kMinPatchSize, kMaxPatchSize);

        // Counted in float and saturated before the conversion: a side past the float-to-uint32
        // range (or a NaN) takes the largest resolution rather than an undefined one.
        const float32 maxSize = std::max(worldSizeX, worldSizeZ);
        const float32 samples = std::floor(maxSize * samplesPerMeter) + 1.0f;
        uint32 desiredRes = samples < static_cast<float32>(kMaxHeightmapDimension)
                                ? static_cast<uint32>(std::max(samples, 0.0f))
                                : kMaxHeightmapDimension;
        desiredRes = std::clamp(desiredRes, 3u, kMaxHeightmapDimension);

        // Find smallest LODLevels such that gridSize * 2^(N-1) + 1 >= desiredRes.
        uint32 lodLevels = 1;
        while (patchGridSize * (1u << (lodLevels - 1)) + 1 < desiredRes && lodLevels < kMaxLODLevels)
            ++lodLevels;

        uint32 actualRes = patchGridSize * (1u << (lodLevels - 1)) + 1;
        actualRes = std::min(actualRes, kMaxHeightmapDimension);

        TerrainConfig config{};
        config.HeightmapWidth = actualRes;
        config.HeightmapHeight = actualRes;
        config.WorldSizeX = worldSizeX;
        config.WorldSizeZ = worldSizeZ;
        config.HeightScale = heightScale;
        config.LODLevels = lodLevels;
        config.LODRangeScale = lodRangeScale;
        config.PatchGridSize = patchGridSize;
        return config;
    }
};

// Does this terrain exceed the per-tile cap? A planet below the cap keeps one heightfield. Uses the
// FromSamplesPerMeter rounding, never raw size * density: the derived resolution rounds the product
// down before it adds the shared edge sample.
inline bool TerrainNeedsTiling(float32 worldSizeX, float32 worldSizeZ, float32 samplesPerMeter)
{
    const TerrainConfig derived = TerrainConfig::FromSamplesPerMeter(
        worldSizeX, worldSizeZ, /*heightScale*/ 0.0f, samplesPerMeter);
    // FromSamplesPerMeter derives one square resolution from the longer axis, so either
    // dimension answers for both.
    return derived.HeightmapWidth > kMaxTileResolution;
}

// Output of CDLOD selection: one patch to be rendered.
// 48 bytes (12 floats) per patch, matching kFloatsPerPatch in shaders.
struct CDLODPatch
{
    float32 WorldX;             // [0] patch world-space origin X
    float32 WorldZ;             // [1] patch world-space origin Z
    float32 Scale;              // [2] world-space size of this patch
    uint32 TerrainIndex = 0;    // [3] index into TerrainGPUParams SSBO array
    uint32 LODLevel;            // [4] 0 = finest
    float32 MorphStartDist;     // [5] distance at which per-vertex morph begins
    float32 MorphEndDist;       // [6] distance at which per-vertex morph reaches 1.0
    // Sub-quadrant flags packed into a uint32: bits 0-3 = TL, TR, BL, BR.
    // When a coarse node has finer children, only unoccupied quadrants are drawn.
    // 0xF = draw all 4 quadrants (full patch).
    uint32 SubQuadFlags = 0xF;  // [7]
    uint32 HeightmapBindless = 0; // [8] bindless descriptor index for this terrain's heightmap
    uint32 NormalmapBindless = 0; // [9] bindless descriptor index for this terrain's normal map
    uint32 _Reserved2 = 0;     // [10]
    uint32 _Reserved3 = 0;     // [11]
};

static_assert(sizeof(CDLODPatch) == 48, "CDLODPatch must be 48 bytes for GPU SSBO alignment");

// The splat's channel count: how many material layers a terrain can CARRY. How many of them
// actually blend in one fragment is a separate, smaller budget the surface owns
// (CBT_MAX_BLEND_MATERIALS in cbt_surface.glsl).
static constexpr uint32 kMaxTerrainMaterialLayers = 4;
// One role per splat channel: the bake writes channel i, and the surface resolves channel i
// through role i into the material table. The two constants name different concepts
// (storage width vs. semantic roles) and must stay equal.
static_assert(kMaxTerrainMaterialLayers == kTerrainLayerRoleCount,
              "one role per splat channel");

// TerrainGPUParams::Flags bits (shared with the terrain/grass shaders that read the
// per-terrain params SSBO). bit0 = receive shadows; bit1 marks an atlas-backed terrain
// (HeightmapBindless == 0, height/normal/splat resolve through the resident-window atlas),
// which the grass placement compute uses to route its height/normal/mask sampling through
// the atlas resolve instead of the (absent) unified heightmap.
static constexpr uint32 kTerrainFlagReceiveShadows = 1u;
static constexpr uint32 kTerrainFlagAtlasBacked = 2u;
// Unified (non-atlas) source textures exist for this terrain. Backend-agnostic truth about the
// HANDLES: the compat profile has no bindless indices, so *Bindless == 0 there says nothing about
// whether a map exists — these bits do. Mirrored in terrain_grass_place.comp.
static constexpr uint32 kTerrainFlagHasHeightmap = 4u;
static constexpr uint32 kTerrainFlagHasNormalmap = 8u;
static constexpr uint32 kTerrainFlagHasSplatmap = 16u;
static constexpr uint32 kTerrainFlagHasGrassControls = 32u;
// The terrain's unified colour map is uploaded and readable (ColorMapBindless; TerrainColorMap.h).
// Mirrored in cbt_surface.glsl and terrain_grass_surface.glsl.
static constexpr uint32 kTerrainFlagHasColorMap = 64u;

// TerrainGPUParams::GrassEnabled bits (shared with the grass shaders that read the params SSBO).
// bit3 and bit4 are CPU-side only: the upload-time reduction composes the per-view grass draw mode
// from them (TerrainRenderFeature::GrassPlacementSummary), and no shader reads either.
// Set only when the row actually places a blade — see TerrainGrassRowPlaces below, which extraction
// applies and the budget summary reads. "Enabled but placing nothing" is not a state that reaches
// the GPU, because the placement kernels admit a cell on this bit alone.
static constexpr uint32 kTerrainGrassBitEnabled = 1u;
static constexpr uint32 kTerrainGrassBitSplatRootColor = 2u;
static constexpr uint32 kTerrainGrassBitTextureCard = 4u;
static constexpr uint32 kTerrainGrassBitBlendMode = 8u;
// This row's blade texture carries alpha that is not uniformly opaque, so an alpha path (cutout,
// screen-door or alpha-to-coverage) has something to resolve. Clear means the row's blades are
// solid by construction: geometric ribbon grass, which binds no texture at all, and card grass
// whose texture alpha probes uniformly opaque. Set from the PROBED texture, not from the authored
// render mode — the mode says how soft alpha would resolve, this says whether any exists.
static constexpr uint32 kTerrainGrassBitAlphaNeeded = 16u;
// Root Color is Auto. With kTerrainGrassBitSplatRootColor the blade's canopy gradient starts from
// the ground colour at its root (GrassBladeCanopyRoot in terrain_grass_surface.glsl); without it the
// uploaded GrassRootColor, the tip in shade, is the root.
static constexpr uint32 kTerrainGrassBitAutoRootColor = 32u;

// Per-terrain GPU constants stored in an SSBO array (one entry per terrain).
// 280 bytes (70 words). Lighting is in the View UBO, not here; the per-material shading inputs
// are in the material table (TerrainMaterialRecord), which this buffer only points into.
struct TerrainGPUParams
{
    float32 WorldOriginX;
    float32 WorldOriginZ;
    float32 WorldSizeX;
    float32 WorldSizeZ;
    float32 HeightScale;
    float32 InvHeightmapWidth;
    float32 InvHeightmapHeight;
    float32 TexelSize;          // 1.0 / (resolution - 1)
    float32 WorldOriginY;
    uint32 SplatmapBindless = 0;//  bindless index for RGBA8 splatmap (0 = none)
    float32 MaterialTiling = 10.0f; // world-space UV scale for material textures
    uint32 LayerCount = 0;      // number of active material layers (0-4)
    // Material-table index each channel role resolves to: splat channel i shades with record
    // LayerRole[i] of the table bound beside this buffer (TerrainMaterialRecord). Which
    // material a channel means lives HERE rather than in the splat, so re-pointing a channel is
    // a params edit and never a repaint.
    uint32 LayerRole[kTerrainLayerRoleCount] = {}; // [12-15]
    // Grid morph parameter: half the patch grid size (e.g. 16 for grid=32).
    // Used by vertex shaders for CDLOD vertex morphing.
    float32 GridDimHalf = 16.0f;
    uint32 Flags = 0;                  // bit 0 = receive shadows
    uint32 NormalmapBindless = 0;      // bindless index for R16G16_FLOAT normal map (0 = none)
    uint32 HeightmapBindless = 0;      // bindless index for height map (0 = none)
    uint32 GrassEnabled = 1;           // kTerrainGrassBit*: bit0 enabled, bit1 splat root, bit2 texture card, bit3 blend mode, bit4 alpha needed, bit5 auto root
    float32 GrassDensity = 21.0f;      // blades per square metre at the camera
    // [22][23] The authored blade size in metres.
    float32 GrassBladeHeight = 0.72f;
    float32 GrassBladeWidth = 0.036f;
    float32 GrassMaskThreshold = 0.45f;
    // density falloff exponent: 1 = linear to Range, higher spends more of the budget near the camera
    float32 GrassDensityFalloff = 2.0f;
    // metres at which density reaches zero; the hard visibility range
    float32 GrassRange = 500.0f;
    float32 GrassWindStrength = 1.0f;
    uint32 GrassLayerIndex = 0;
    float32 GrassBrightness = 1.0f;    // material brightness multiplier
    // how much a blade reads as growing out of its ground: the light and dark waves of the gusts
    // and the blade's blend into its ground color. Nothing to do with cast shadows.
    float32 GrassGroundingStrength = 1.0f;
    float32 GrassRandomScale = 0.35f;  // random blade scale amount
    float32 GrassRandomBrightness = 0.42f;// per-blade value jitter: the field's tonal separation
    float32 GrassTranslucency = 0.7f; // light through a blade tip over its sunlit face's, 0..1
    uint32 GrassRootColor = 0xFF4E6130u; // resolved root color, sRGB ARGB: the default tip at 0.4 of its linear luminance
    uint32 GrassTipColor = 0xFF79954Du; // tip color, sRGB ARGB (the surface decodes it to linear)
    uint32 GrassBacklightColor = 0xFFBCCE61u;// the colour of the light through a blade, sRGB ARGB
    float32 GrassWindDirection = -2.5f; // radians
    float32 GrassWindGustSpeed = 0.9f;
    float32 GrassWindGustScale = 0.05f;
    float32 GrassWindRestingLean = 0.12f;
    float32 GrassWindFlutterAmount = 0.16f;
    float32 GrassWindFlutterSpeed = 2.2f;
    float32 GrassWindSeed = 3.0f;
    uint32 GrassBladeSegments = 5u;     // shared blade mesh segment request
    uint32 GrassAlbedoBindless = 0u;    // optional grass color/atlas texture
    uint32 GrassAlphaBindless = 0u;     // optional separate grass alpha texture
    uint32 GrassNormalBindless = 0u;    // optional grass normal map
    uint32 GrassAtlasColumns = 1u;
    uint32 GrassAtlasRows = 1u;
    uint32 GrassAtlasTileCount = 1u;
    float32 GrassAlphaCutoff = 0.35f;
    float32 GrassNormalStrength = 0.75f;
    float32 GrassTextureCardsPerSquareMeter = 1.5f; // cards per square metre at the camera
    float32 GrassTextureSize = 1.0f;    // texture card square size
    float32 GrassPlacementSeed = 3.0f;  // authored placement seed; hashed per (cell, slot) so the same seed reproduces the same blades
    // The blade's shape (Components::TerrainGrass carries the units and the physics): tilt from
    // vertical at the root and bend over the length in radians, twist in turns root to tip, the
    // height fraction where the taper starts, and the tuft fan in radians per clump cell.
    float32 GrassBladeTilt = 0.25f;
    float32 GrassBladeBend = 0.35f;
    float32 GrassBladeTwist = 0.25f;
    float32 GrassBladeTaperStart = 0.6f;
    float32 GrassTuftFan = 0.25f;
    // clump lattice edge in metres; <= 0 disables clumping and restores the plain field
    float32 GrassClumpSize = 1.1f;
    float32 GrassClumpHeightVariance = 0.3f;
    float32 GrassClumpAlignment = 0.45f;      // yaw pull toward the clump's common facing
    float32 GrassClumpTaper = 0.35f;          // outer blades of a tuft shorter than its centre ones
    // +/- 30 deg between tufts at 1.0; blades inside a tuft take a fixed share of it
    float32 GrassHueVariation = 0.45f;
    // depth of the canopy shade at a blade root and on the ground under a full field
    // (TerrainGrassCanopyOcclusionDepth); 0 on a row that places no blade
    float32 GrassCanopyOcclusion = 0.0f;
    float32 GrassRootFadeStart = 0.0f;        // height fraction where the ground colour starts to leave
    float32 GrassRootFadeEnd = 0.275f;        // where the tip colour has fully arrived
    uint32 GrassControlBindless = 0;         // optional RG8: height, density; absent means (1,1)
    uint32 ColorMapBindless = 0;             // optional RGBA8 sRGB colour map; absent means identity
    // height fraction where the ground's share of an automatic root's gradient ends (GroundTintHeight)
    float32 GrassGroundTintHeight = 0.5f;
    // Meters the lattice reaches past the terrain's authored edge on each axis: a tiled terrain's
    // WorldSizeX/Z covers whole tiles. Its ground ends at WorldSize - LatticeOverhang.
    float32 LatticeOverhangX = 0.0f;
    float32 LatticeOverhangZ = 0.0f;
};

static_assert(sizeof(TerrainGPUParams) == 296, "TerrainGPUParams must be 296 bytes");

// Blades per square metre at the camera for this row, in the units the row's mode actually places:
// cards for a texture-card terrain, blades otherwise. The placement kernels select the same way, so
// anything that reasons about this row's demand has to read it through here.
inline float32 TerrainGrassNearDensity(const TerrainGPUParams& params)
{
    return (params.GrassEnabled & kTerrainGrassBitTextureCard) != 0u
        ? params.GrassTextureCardsPerSquareMeter
        : params.GrassDensity;
}

// Whether this row places a blade at all. Enabled is not enough: a zero density places nothing, and
// a zero blade height or width places blades with no area.
//
// The single definition of the set. Extraction clears kTerrainGrassBitEnabled on a row this
// rejects, so the GPU classify's cheap bit-0 test admits exactly the rows the CPU budget summary
// reduced over — and the slot bound the plan kernel derives from that summary, which the emit
// kernel spends without a runtime clamp, covers every cell the classify hands it.
inline bool TerrainGrassRowPlaces(const TerrainGPUParams& params)
{
    return (params.GrassEnabled & kTerrainGrassBitEnabled) != 0u
        && TerrainGrassNearDensity(params) > 0.0f
        && params.GrassBladeHeight > 0.0f
        && params.GrassBladeWidth > 0.0f;
}

// The place kernel's largest per-blade jitter factors. Mirror of grass_placement.glsl
// (kGrassBladeHeightJitterMax and the two after it); GrassCellBoxTests holds the two equal.
inline constexpr float32 kTerrainGrassBladeHeightJitterMax = 1.35f;
inline constexpr float32 kTerrainGrassBladeWidthJitterMax = 1.25f;
inline constexpr float32 kTerrainGrassCardSizeJitterMax = 1.15f;
// The vertex stage's leaf width cap as a share of the blade height, its pixel floor's widest
// expansion of the half-width, and how deep it sinks the root along the ground normal, in meters.
// Mirror of kGrassMaxBladeAspect, kGrassMaxWidthExpansion and kGrassRootEmbed.
inline constexpr float32 kTerrainGrassMaxBladeAspect = 0.2f;
inline constexpr float32 kTerrainGrassMaxWidthExpansion = 6.0f;
inline constexpr float32 kTerrainGrassRootEmbedDepth = 0.01f;

/// The farthest, in meters, that any vertex of this row's blades or cards lies from its root: the chord
/// (at most the height, at any lean, bend or wind), the floored half-width and the root embed. Every
/// factor takes its authored value; the growth ramp and the control map's height factor are at most 1.
inline float32 TerrainGrassBladeReach(const TerrainGPUParams& params)
{
    const float32 scale = 1.0f + std::max(params.GrassRandomScale, 0.0f);
    float32 height = 0.0f;
    float32 halfWidth = 0.0f;
    if ((params.GrassEnabled & kTerrainGrassBitTextureCard) != 0u)
    {
        // A card is a square of its width, centered on its root.
        height = std::max(params.GrassTextureSize, 0.0f) * scale * kTerrainGrassCardSizeJitterMax;
        halfWidth = 0.5f * height;
    }
    else
    {
        height = std::max(params.GrassBladeHeight, 0.0f) * scale * kTerrainGrassBladeHeightJitterMax
            * (1.0f + Math::Clamp01(params.GrassClumpHeightVariance));
        const float32 width = std::max(params.GrassBladeWidth, 0.0f) * scale * kTerrainGrassBladeWidthJitterMax;
        halfWidth = 0.5f * std::min(width, height * kTerrainGrassMaxBladeAspect);
    }
    return height + halfWidth * kTerrainGrassMaxWidthExpansion + kTerrainGrassRootEmbedDepth;
}

// The canopy shade a row's field casts on its blade bases and on the ground under it, sun and sky
// alike (Includes/terrain_grass_canopy.glsl): the field's one-sided coverage at its near density,
// blades per square metre x leaf width x blade height (0.54 for the shipped meadow, 0.92 for a
// 64 /m2 lawn of 0.4 m blades with 36 mm leaves), times the scale below and the authored Canopy Shade
// (1 is the shipped amount), and capped so the densest field still leaves its base lit. The scale is
// set on the rendered default meadow.
inline constexpr float32 kTerrainGrassCanopyOcclusionScale = 0.2f;
inline constexpr float32 kTerrainGrassCanopyOcclusionMax = 0.6f;

// 0 for a row that places no blade, and for a texture-card row: a card is not a blade, and its
// coverage is its texture's, which this cannot see. Runs after the enabled bit is final.
inline float32 TerrainGrassCanopyOcclusionDepth(const TerrainGPUParams& params, float32 canopyShade)
{
    if (!TerrainGrassRowPlaces(params) || (params.GrassEnabled & kTerrainGrassBitTextureCard) != 0u)
        return 0.0f;
    const float32 cover = params.GrassDensity * params.GrassBladeWidth * params.GrassBladeHeight;
    return std::clamp(cover * kTerrainGrassCanopyOcclusionScale * std::max(canopyShade, 0.0f), 0.0f,
                      kTerrainGrassCanopyOcclusionMax);
}

} // namespace GameEngine::Terrain
