// Procedural terrain grass blade vertex modifier.
// Uses TerrainGPUParams + splatmap red channel (terrain grass layer) to place
// tapered blades only where the terrain material says grass is present.

#extension GL_EXT_nonuniform_qualifier : require

// Procedural grass has no tangent vertex attribute (VertexFlags::None), so reuse the
// adapter's unused tangent location. Keep locations below 16 for WebGPU compatibility. The full
// profile carries the blade's ROOT GROUND COLOUR in the same location, beside the wind gate: one
// colour per blade, which the surface blends the blade's base into (#4206), resolved by the
// placement compute and read from the blade instance. The compat profile resolves that colour per
// fragment in the surface and carries the wind gate alone.
#if defined(GE_COMPAT_PROFILE)
layout(location = 3) flat out float vGrassWindStrength;
#else
layout(location = 3) flat out vec4 vGrassBlade; // x = wind gate, yzw = root ground colour
#endif
// Blades have no vertex colors. Use that slot for the normal map's spine direction
// and the field coverage at the root, which is identical at every vertex.
layout(location = 4) GE_SURFACE_CENTROID out vec4 vGrassSpineAndCoverage;

layout(location = 0) in vec2 aBlade; // x = side -1..1, y = height fraction 0..1

struct TerrainParamsEntry
{
    float WorldOriginX;
    float WorldOriginZ;
    float WorldSizeX;
    float WorldSizeZ;
    float HeightScale;
    float InvHeightmapWidth;
    float InvHeightmapHeight;
    float TexelSize;
    float WorldOriginY;
    uint SplatmapBindless;
    float MaterialTiling;
    uint LayerCount;
    uint LayerRole[4];
    float GridDimHalf;
    uint Flags;
    uint NormalmapBindless;
    uint HeightmapBindless;
    uint GrassEnabled;
    float GrassDensity;
    float GrassBladeHeight;
    float GrassBladeWidth;
    float GrassMaskThreshold;
    float GrassDensityFalloff;
    float GrassRange;
    float GrassWindStrength;
    uint GrassLayerIndex;
    float GrassBrightness;
    float GrassGroundingStrength;
    float GrassRandomScale;
    float GrassRandomBrightness;
    float GrassTranslucency;
    uint GrassRootColor;
    uint GrassTipColor;
    uint GrassBacklightColor;
    float GrassWindRestingLean;
    float GrassWindFlutterAmount;
    float GrassWindFlutterSpeed;
    uint GrassBladeSegments;
    uint GrassAlbedoBindless;
    uint GrassAlphaBindless;
    uint GrassNormalBindless;
    uint GrassAtlasColumns;
    uint GrassAtlasRows;
    uint GrassAtlasTileCount;
    float GrassAlphaCutoff;
    float GrassNormalStrength;
    float GrassTextureCardsPerSquareMeter;
    float GrassTextureSize;
    float GrassPlacementSeed;
    float GrassBladeTilt;
    float GrassBladeBend;
    float GrassBladeTwist;
    float GrassBladeTaperStart;
    float GrassTuftFan;
    float GrassClumpSize;
    float GrassClumpHeightVariance;
    float GrassClumpAlignment;
    float GrassClumpTaper;
    float GrassHueVariation;
    float GrassCanopyOcclusion;
    float GrassRootFadeStart;
    float GrassRootFadeEnd;
    uint GrassControlBindless;
    uint ColorMapBindless;
    float GrassGroundTintHeight;
    float LatticeOverhangX;
    float LatticeOverhangZ;
    float GrassInvLightBlendHeight;
};

layout(std430, set = 2, binding = 1) readonly buffer TerrainParamsBuffer
{
    TerrainParamsEntry terrains[];
};

struct GrassBladeInstance
{
    float WorldX;
    float WorldZ;
    float RootY;
    float BladeHeight;
    float BladeWidth;
    float Yaw;
    uint RandAndCoverage; // grass_clump.glsl owns the layout (per-blade random, field coverage)
    uint BladeShape; // grass_clump.glsl owns the bit layout (tilt, twist, tuft fan)
    uint TerrainIndex;
    // Terrain surface normal (world nx/nz; ny reconstructed) baked by the placement compute for a blade
    // on surface pages (Flags kGrassFlagGroundFromPages). 0 otherwise: the stage re-samples it below.
    float NormalX;
    float NormalZ;
    uint Flags; // LOD index + clump colour code; grass_clump.glsl owns the bit layout
    // The ground colour under the root, resolved once per blade by the placement compute on the
    // full profile (grass_root_ground_color.glsl); grass_clump.glsl owns the packing. 0 on compat.
    uint RootColor;
};

layout(std430, set = 2, binding = 3) readonly buffer TerrainGrassInstances
{
    GrassBladeInstance grassInstances[];
};

// The per-view budget fit shortens the AUTHORED range, and the placement compute spawns against
// the shortened one. This is the draw's copy of that scale so the distance band below can be built
// on the same radius: keyed to the authored range instead, the band is still mid-ramp where the
// last blades stand and the blade-to-ground handover never completes, which reads as a hard edge
// at the field boundary. Carries an INSTANCE name, so reflection reports it as `GrassDraw`.
layout(std140, set = 2, binding = 7) uniform GrassDrawParamsBuffer
{
    float RangeFitScale; // plan.Params.FarRadius / summary.MaxRange; 1 = the fit changed nothing
    // 1 when the view's previous rendered frame is a valid previous motion endpoint
    // (TerrainGrassRenderFeature::ResolvePreviousEndpoint); 0 refuses it.
    uint PreviousEndpointValid;
    float _Pad1;
    float _Pad2;
} GrassDraw;

// Full profile only: this stage's taps go through GE_BTEX, and the compat half of that header
// declares a biased sampler helper, which GLSL does not allow in a vertex shader (no implicit
// LOD here). The compat arm below reads named bindings instead and needs nothing from it.
#if !defined(GE_COMPAT_PROFILE)
#include "Includes/bindless_textures.glsl"
#endif
#include "TerrainGrass/grass_clump.glsl"
#include "TerrainGrass/grass_blade_wind.glsl"

// One wind record per slot of the instance pool, written this frame by terrain_grass_wind.comp. It holds
// the lean at this frame's clock and at the clock of the view's previous frame.
// Declared nameless, so reflection reports the block name.
layout(std430, set = 2, binding = 8) readonly buffer TerrainGrassBladeWind
{
    GrassBladeWind grassBladeWinds[];
};

// CBT_LatticeTextureUV: where the unified height and normal maps are read for a terrain UV.
#include "CBT/cbt_atlas.glsl"

#if defined(GE_COMPAT_PROFILE)
// WebGPU exposes no binding array; the two data maps this stage reads are named set-2 bindings.
// Bindings continue the surface's block (20-25) so one layout serves the whole material.
// Separate texture + sampler, sharing the surface's sampler at binding 28 (one binding, both
// stages) — see the surface for why a combined sampler2D is not affordable here.
layout(set = 2, binding = 26) uniform texture2D gGrassVtxHeightmap;
layout(set = 2, binding = 27) uniform texture2D gGrassVtxNormalmap;
layout(set = 2, binding = 28) uniform sampler gGrassMapSampler;
#endif

float hash11(float p)
{
    p = fract(p * 0.1031);
    p *= p + 33.33;
    p *= p + p;
    return fract(p);
}

// Mirror of kGrassLod1RadiusFraction in TerrainGrass/GrassPlacementModel.h: LOD 1 begins at this
// fraction of the FITTED range, and the surface's far-LOD colour blend ramps from there to that
// same range. Fitted, not authored, on both sides: the CPU derives GrassPlacementPlan::
// Lod1StartDistance from the fitted radius and hands it to the compute as Place.Bounds.z, so a band
// built on the authored radius would start the colour blend somewhere the geometry LOD does not.
const float kGrassLod1RadiusFraction = 0.18;
// The lean a blade takes toward one of its faces, in the same angle units as the wind's resting
// lean: what breaks one field-wide lean direction into many (a field leaning one way draws as a
// starburst straight down).
const float kGrassLeanJitter = 0.3;
// The largest tilt a blade takes at its root once its tuft's fan is added: past it the base lies on
// the ground. Mirror of Components::kMaxTerrainGrassBladeTilt.
const float kGrassMaxBladeTilt = 1.2;

// A unified height or normal map read at a terrain UV: those maps are terrain lattices
// (CBT_LatticeTextureUV), so the blade's root follows the surface the terrain draws.
#if defined(GE_COMPAT_PROFILE)
#define GRASS_VTX_LATTICE_TAP(mapIndex, mapTex, uv) \
    textureLod(sampler2D(mapTex, gGrassMapSampler), \
               CBT_LatticeTextureUV(uv, vec2(textureSize(sampler2D(mapTex, gGrassMapSampler), 0))), 0.0)
#else
#define GRASS_VTX_LATTICE_TAP(mapIndex, mapTex, uv) \
    textureLod(GE_BTEX(mapIndex, GE_TS_CLAMP), \
               CBT_LatticeTextureUV(uv, vec2(textureSize(GE_BTEX(mapIndex, GE_TS_CLAMP), 0))), 0.0)
#endif

float sampleHeight01(TerrainParamsEntry tp, vec2 uv)
{
    if (tp.HeightmapBindless == 0u)
        return 0.0;
    return GRASS_VTX_LATTICE_TAP(tp.HeightmapBindless, gGrassVtxHeightmap, uv).r;
}

vec3 sampleTerrainNormalWS(TerrainParamsEntry tp, vec2 uv)
{
    if (tp.NormalmapBindless != 0u)
        return CBT_DecodeTerrainNormal(GRASS_VTX_LATTICE_TAP(tp.NormalmapBindless, gGrassVtxNormalmap, uv).rg);

    if (tp.HeightmapBindless == 0u)
        return vec3(0.0, 1.0, 0.0);

    float texelSize = tp.TexelSize;
    float hL = sampleHeight01(tp, uv + vec2(-texelSize, 0.0));
    float hR = sampleHeight01(tp, uv + vec2( texelSize, 0.0));
    float hD = sampleHeight01(tp, uv + vec2(0.0, -texelSize));
    float hU = sampleHeight01(tp, uv + vec2(0.0,  texelSize));
    float spacingX = max(tp.WorldSizeX * texelSize * 2.0, 0.0001);
    float normalScaleX = tp.HeightScale / spacingX;
    return normalize(vec3(
        (hL - hR) * normalScaleX,
        1.0,
        (hD - hU) * normalScaleX
    ));
}

// THE BLADE'S SHAPE at one vertex: the spine at angle tilt + bend t^2 + droop t^4 from the terrain
// normal over the height fraction t, the leaf's side bent with the spine and twisted about it, the
// edge offset across it, the rounded shading normal at that edge, and the point this vertex takes
// its GROUND COLOUR from. Lifted verbatim into the host suite (GrassBladeVertexTests), so its
// literals carry the `f` suffix and it reads no buffer, texture or global.
// GE_SHARED_GRASS_BLADE_VERTEX_BEGIN
// The root sinks slightly INTO the terrain along its normal rather than standing on it: a blade
// that starts exactly at the surface still shows a lit sliver of its own base through the ground
// silhouette at grazing angles. Negative = embed.
const float kGrassRootEmbed = -0.01f;
// A blade's leaf is never wider than this fraction of its height, so a short blade cannot become a
// square whatever BladeWidth asks for. A leaf is 3 to 8 mm wide on a 0.4 to 0.8 m blade, so a
// fifth is well above any leaf and only intervenes at extreme aspect ratios.
const float kGrassMaxBladeAspect = 0.2f;
// The tip droop as a share of the bend: a cantilever loaded by its own weight bends more toward
// its free end than a uniform curvature does.
const float kGrassBladeDroopRatio = 0.6f;
// How far the shading normal turns about the spine at each edge of the leaf: a shallow channel, as a
// grass leaf is. Shading only: the strip stays two vertices wide and the hardware interpolates the
// two edge normals across it, so the normal turns smoothly from one edge to the other and the leaf
// shades as a rounded surface. A wider turn splits a blade into a sunlit half and a dark half.
const float kGrassBladeFoldRadians = 0.34906585f; // 20 degrees
// Projected leaf width in pixels over which the fold fades in: none at 3 px, all of it from 8 px.
const float kGrassFoldFadePixels0 = 3.0f;
const float kGrassFoldFadePixels1 = 8.0f;

struct GrassBladeVertex
{
    vec3 Position;          // position of this vertex, in the frame of the root
    vec3 Tangent;           // unit spine direction at this height
    vec3 Normal;            // unit folded shading normal at this vertex's edge (unflipped)
};

// The spine's angle from the terrain normal at height fraction t, in radians.
float GrassBladeSpineAngle(float tilt, float bend, float t)
{
    float t2 = t * t;
    return tilt + bend * t2 + bend * kGrassBladeDroopRatio * t2 * t2;
}

// The angle of the chord from the root to height fraction t: the spine angle's mean over [0, t].
// A vertex placed along it lies on the arc the angle law describes, to first order in how far the
// angle turns over the blade, with one sine and cosine instead of a sum over the rows below it.
float GrassBladeChordAngle(float tilt, float bend, float t)
{
    float t2 = t * t;
    return tilt + bend * t2 * (1.0f / 3.0f) + bend * kGrassBladeDroopRatio * t2 * t2 * 0.2f;
}

// The largest angle the chord from the root to the tip may take from the terrain normal: the tip
// stays above the ground plane, short of horizontal, in the strongest gust at a tuft's edge.
const float kGrassMaxTipChordRadians = 1.4f; // 80 degrees

// The tilt a blade of this bend may take: what is left of the tip's chord angle after the bend
// takes its share (GrassBladeChordAngle at t = 1). Applied after the fan, the wind and the per-blade
// draws are summed.
float GrassBladeCappedTilt(float tilt, float bend)
{
    float bendShare = bend * (1.0f / 3.0f) + bend * kGrassBladeDroopRatio * 0.2f;
    return clamp(tilt, 0.0f, max(kGrassMaxTipChordRadians - bendShare, 0.0f));
}

// The leaf's width at height fraction t as a fraction of its base width: parallel sides up to
// taperStart, then a smooth taper to a point at the tip. taperStart stays below 1
// (kMaxTerrainGrassBladeTaperStart), where smoothstep's span would be empty.
float GrassBladeWidthProfile(float taperStart, float t)
{
    float s = smoothstep(taperStart, 1.0f, t);
    return 1.0f - s * s;
}

// Half the leaf's width at height fraction t, in metres: the strip spans this on each side of the
// spine. `bladeWidth` is the whole leaf's width at its base (TerrainGrass::BladeWidth), capped at
// kGrassMaxBladeAspect of the height.
float GrassBladeHalfWidth(float bladeWidth, float bladeHeight, float taperStart, float t)
{
    return 0.5f * min(bladeWidth, bladeHeight * kGrassMaxBladeAspect) * GrassBladeWidthProfile(taperStart, t);
}

// The pixel floor and the fold's fade, per vertex. The placement measures how wide a blade projects
// from its ROOT facing (`sideDir`, terrain_grass_place.comp) and hands over the half-width that
// keeps the leaf kGrassMinPixelWidth wide there; the twist turns the face along the blade, so the
// floor is rescaled by how far this vertex's face is turned toward the camera against the root's.
// A blade widened while edge-on at its root keeps a thin edge where it twists face-on, instead of
// opening into a leaf several times its width. The fold fades out as the leaf's projected width
// falls toward a few pixels, where its two shades would only draw noise.
struct GrassBladeFloor
{
    float MinHalfWidth;  // half-width that projects to the pixel floor at the root facing; 0 = none
    float MaxExpansion;  // ceiling on the widening, a multiple of the blade's own half-width
    float RootPixels;    // projected width in pixels of the whole authored leaf at the root facing; 0 = unknown
    vec3 CameraPos;      // the eye, in the frame of the root
};

// Projected pixels of the vertex's face against the root's: |side x view| is how far a side
// direction is turned across the view. For a unit side and any view vector w, |side x w|^2 is
// |w|^2 - (side . w)^2, so the ratio needs no normalize and no cross product. The root edge has a
// floor that stays above zero for a zero-length or underflowing view, so the ratio is always finite.
float GrassBladeFacingRatio(vec3 rootSide, vec3 vertexSide, vec3 view)
{
    float viewSq = dot(view, view);
    float rootDot = dot(rootSide, view);
    float vertexDot = dot(vertexSide, view);
    float rootEdgeSq = max(viewSq - rootDot * rootDot, 1e-6f * viewSq + 1e-12f);
    return sqrt(max(viewSq - vertexDot * vertexDot, 0.0f) / rootEdgeSq);
}

// `bendDir` and `sideDir` are unit vectors in the terrain's tangent plane; `side` is the vertex's
// edge, -1 or +1, and `halfWidth` the half-width at this height before the pixel floor.
// `twistRadians` is the torsion over the whole blade, applied in proportion to t.
GrassBladeVertex GrassBuildBladeVertex(vec3 root, vec3 terrainNormal, vec3 bendDir, vec3 sideDir,
                                       float tilt, float bend, float twistRadians, float t,
                                       float bladeHeight, float side, float halfWidth,
                                       GrassBladeFloor pixelFloor, bool texturedCard)
{
    float angle;
    float width = halfWidth;
    if (texturedCard)
    {
        // A card is as wide as it is tall. Keep one width from root to tip so that
        // widening a single row for the pixel floor cannot fold it over its neighbor.
        width = max(halfWidth, min(pixelFloor.MinHalfWidth, halfWidth * pixelFloor.MaxExpansion));
        // The droop concentrates the turn near the tip. Above 0.4 radians, spread
        // the extra turn evenly so the inside edge keeps advancing on a square card.
        const float kCardCurvedBend = 0.4f;
        float curved = min(bend, kCardCurvedBend);
        float turn = GrassBladeSpineAngle(0.0f, curved, t) + (bend - curved) * t;
        // A wider card sweeps a longer arc. Reduce its turn as it widens while
        // keeping the same wind displacement at the center of every row.
        float ratio = halfWidth / max(width, 1e-6f);
        angle = turn * ratio * ratio;
    }
    else
    {
        angle = GrassBladeSpineAngle(tilt, bend, t);
    }
    float chord = GrassBladeChordAngle(tilt, bend, t);
    float ca = cos(angle);
    float sa = sin(angle);
    vec3 chordDir = terrainNormal * cos(chord) + bendDir * sin(chord);
    vec3 spine = root + chordDir * (t * bladeHeight);
    vec3 tangent = terrainNormal * ca + bendDir * sa;

    // A leaf turns its width with the spine. A card uses the gentler turn above.
    vec3 axis = cross(terrainNormal, bendDir);
    vec3 bentSide = sideDir * ca + cross(axis, sideDir) * sa + axis * (dot(axis, sideDir) * (1.0f - ca));
    vec3 twistedSide = bentSide;
    if (texturedCard)
    {
        // Differentiate t * chordDir. Since chord is the mean angle on [0, t],
        // t * chord' is the end angle minus that mean. Project the slope off the
        // actual width so widening a card cannot flatten its shading along the wind.
        float slope = GrassBladeSpineAngle(tilt, bend, t) - chord;
        vec3 along = chordDir + cross(axis, chordDir) * slope;
        tangent = normalize(along - bentSide * dot(along, bentSide));
    }
    else
    {
        float twist = twistRadians * t;
        twistedSide = bentSide * cos(twist) + cross(tangent, bentSide) * sin(twist);
    }
    vec3 face = cross(twistedSide, tangent);

    float facing = GrassBladeFacingRatio(sideDir, twistedSide, spine - pixelFloor.CameraPos);
    if (!texturedCard)
    {
        float floorHalf = pixelFloor.MinHalfWidth / max(facing, 1e-3f);
        width = max(halfWidth, min(floorHalf, halfWidth * pixelFloor.MaxExpansion));
    }
    float pixels = pixelFloor.RootPixels > 0.0f ? pixelFloor.RootPixels * facing : 1e6f;
    float fold = kGrassBladeFoldRadians * smoothstep(kGrassFoldFadePixels0, kGrassFoldFadePixels1, pixels);

    GrassBladeVertex bv;
    bv.Position = spine + twistedSide * (side * width);
    bv.Tangent = texturedCard ? tangent : normalize(tangent);
    // The face normal rotated about the tangent by +fold at the edge side = -1 and by -fold at
    // side = +1: rotating `face` about the tangent by an angle f gives face cos f + twistedSide sin f.
    bv.Normal = normalize(face * cos(fold) - twistedSide * (side * sin(fold)));
    return bv;
}
// GE_SHARED_GRASS_BLADE_VERTEX_END

#if defined(GE_MOTION_VECTORS)
// A capped current width cannot be rescaled to recover the previous one.
float GrassFloorScaleAtPreviousEndpoint(vec3 fromEye, vec3 dir, float bladeWidth)
{
    mat4 rows = transpose(MotionParams.uMotionPrevViewProj);
    float scale = GrassPreviousWidthScale(fromEye, dir, rows[3].xyz, rows[1].xyz,
                                          MotionParams.uMotionViewportRect.w, bladeWidth);
    return GrassMinWidthScaleFromFlags(GrassPackFlags(0u, 0u, scale));
}
#endif

vec3 tangentPlaneDir(vec3 dir, vec3 normalWS)
{
    vec3 projected = dir - normalWS * dot(dir, normalWS);
    float len2 = dot(projected, projected);
    if (len2 > 0.0001)
        return projected * inversesqrt(len2);
    return normalize(cross(abs(normalWS.y) < 0.95 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0), normalWS));
}

void ModifyVertex(inout VertexOutput v, InstanceData inst)
{
    uint instanceIdx = uint(gl_InstanceIndex);
    GrassBladeInstance blade = grassInstances[instanceIdx];
    // The draw covers every reserved slot, and placement writes a rejected candidate as a blade of zero height
    // and width. Such a blade has no area, so put every vertex on one point and skip the terrain, wind and
    // noise reads. The condition reads only instance data, so every pass puts the blade on the same point.
    if (blade.BladeHeight <= 0.0 && blade.BladeWidth <= 0.0)
    {
        v.position = vec3(0.0);
        v.normal = vec3(0.0, 1.0, 0.0);
        v.uv0 = vec2(0.0);
        v.custom0 = vec4(0.0);
        vGrassSpineAndCoverage = vec4(0.0);
#if defined(GE_COMPAT_PROFILE)
        vGrassWindStrength = 0.0;
#else
        vGrassBlade = vec4(0.0);
#endif
        return;
    }
    uint terrainIdx = blade.TerrainIndex;
    TerrainParamsEntry tp = terrains[terrainIdx];

    float worldX = blade.WorldX;
    float worldZ = blade.WorldZ;
    vec2 terrainUV = clamp(vec2(
        (worldX - tp.WorldOriginX) / max(tp.WorldSizeX, 0.0001),
        (worldZ - tp.WorldOriginZ) / max(tp.WorldSizeZ, 0.0001)
    ), vec2(0.0), vec2(1.0));
    // A blade on surface pages carries its ground: the placement compute read the root height and
    // the normal from the pages the terrain draws. Other blades re-sample the unified maps.
    bool groundFromPages = (blade.Flags & kGrassFlagGroundFromPages) != 0u;
    float rootY = blade.RootY;
    if (!groundFromPages && tp.HeightmapBindless != 0u)
        rootY = tp.WorldOriginY + sampleHeight01(tp, terrainUV) * tp.HeightScale;
    vec3 terrainNormal;
    if (groundFromPages)
    {
        float ny = sqrt(max(1.0 - blade.NormalX * blade.NormalX - blade.NormalZ * blade.NormalZ, 0.0));
        terrainNormal = normalize(vec3(blade.NormalX, ny, blade.NormalZ));
    }
    else
    {
        terrainNormal = sampleTerrainNormalWS(tp, terrainUV);
    }
    float r = GrassUnpackRand(blade.RandAndCoverage);
    uint shape = blade.BladeShape;
    vec3 yawDir = vec3(cos(blade.Yaw), 0.0, sin(blade.Yaw));
    vec3 sideDir = tangentPlaneDir(yawDir, terrainNormal);

    // The wind at the blade's root, resolved once per frame by terrain_grass_wind.comp. Every tier
    // reads the animated wind: a distance band with a constant lean reads as a painted backdrop.
    // The rest of the blade is a function of its record and the camera, so the record and the camera
    // are the only inputs that differ between two endpoints.
    GrassBladeWind bladeWind = grassBladeWinds[instanceIdx];

    float bladeHeight = max(0.0, blade.BladeHeight);
    // The whole leaf's width at its base (a card's edge for a textured card).
    float bladeWidth = max(0.0, blade.BladeWidth);
    // Half-width this blade may not project narrower than, sized once per blade by the placement
    // compute and carried as a multiple of half the width above. Taken from the AUTHORED width,
    // before the aspect cap, because the floor is a screen-space quantity: it is the same number of
    // world metres whichever width the blade goes on to take. 0 = no floor.
    float minWidthScale = GrassMinWidthScaleFromFlags(blade.Flags);
    float t = clamp(aBlade.y, 0.0, 1.0);
    bool texturedCard = (tp.GrassEnabled & 4u) != 0u;
    if (texturedCard)
        bladeHeight = max(bladeWidth, 0.001);
    float width = texturedCard ? 0.5 * bladeWidth
                               : GrassBladeHalfWidth(bladeWidth, bladeHeight, tp.GrassBladeTaperStart, t);
    float windGate = bladeWind.Gate;
    // Per-blade ±4% lean variation from data that is a pure function of the blade's site.
    // NEVER from gl_InstanceIndex: the compacted slot a blade lands in is reallocated by a
    // subgroup atomicAdd every frame, so anything derived from it re-rolls per frame and reads
    // as field-wide jitter on a static camera.
    float bladeLean = mix(0.96, 1.04, hash11(r + blade.Yaw * 0.37));
    // The motion pass evaluates this modifier at two endpoints: the previous one takes the lean the wind
    // pass resolved at the previous frame's clock.
    vec2 leanVec = GE_IsPreviousMotionEndpoint() ? bladeWind.PrevLean : bladeWind.Lean;
    float leanMag = length(leanVec);

    // The blade's own shape, from its site: tilt and bend about the authored values, a twist in
    // one direction or the other, a lean toward one of its faces, and, in a tuft, a fan away from
    // the tuft's site that grows with the distance from it. A textured card is a picture of
    // blades, so it keeps the wind's lean alone and stays flat.
    float tilt = 0.0;
    float bendShape = 0.0;
    float twistRadians = 0.0;
    vec2 shapeLean = vec2(0.0);
    if (!texturedCard)
    {
        tilt = tp.GrassBladeTilt * mix(0.6, 1.4, GrassBladeShapeTiltRand(shape));
        bendShape = tp.GrassBladeBend * mix(0.6, 1.4, GrassBladeShapeBendRand(shape));
        float twistSigned = GrassBladeShapeTwistSigned(shape);
        twistRadians = tp.GrassBladeTwist * 6.28318530718 * (twistSigned < 0.0 ? -1.0 : 1.0)
            * (0.5 + abs(twistSigned));
        vec3 faceDir = cross(sideDir, terrainNormal);
        shapeLean = faceDir.xz * (kGrassLeanJitter * GrassBladeShapeJitterSign(shape));
        if (tp.GrassClumpSize > 0.0)
        {
            float distanceCells = GrassBladeShapeDistanceCells(shape);
            float fanTurn = GrassBladeShapeFanTurn(shape) * 6.28318530718;
            float fanAngle = tp.GrassTuftFan * distanceCells;
            shapeLean += vec2(cos(fanTurn), sin(fanTurn)) * fanAngle;
            tilt += fanAngle;
        }
    }
    // One lean plane per blade, from the sum of every reason to lean: the shape's above and the
    // wind's. A windless field keeps its blades where their shape puts them, and a gust swings the
    // plane toward the wind as its share of the sum grows.
    vec2 planeVec = shapeLean + leanVec;
    float planeLen = length(planeVec);
    vec2 leanDir2 = planeLen > 0.0001 ? planeVec / planeLen : GrassBladeWindRestDir(bladeWind);
    vec3 bendDir = tangentPlaneDir(vec3(leanDir2.x, 0.0, leanDir2.y), terrainNormal);
    // The wind bends the blade on top of its shape. The sign of a backward gust lives in the
    // direction, so the magnitude clamp keeps only an upper bound.
    float bend = min(bendShape + leanMag * bladeLean, 1.15);
    tilt = GrassBladeCappedTilt(min(tilt, kGrassMaxBladeTilt), bend);

    // The blade is built relative to the render origin, the frame of the relative eye, and moved back to
    // world meters for the adapter. The origin is a whole sector, exact in fp32 and zero in sector (0,0,0).
    vec3 originWorld = GE_RenderOriginWorld();
    vec3 eyeRel = GE_EndpointCameraEyeRel();
    vec3 root = vec3(worldX, rootY, worldZ) + terrainNormal * kGrassRootEmbed - originWorld;
#if defined(GE_MOTION_VECTORS)
    // The previous camera sets its own floor even if this one has none.
    if (GE_IsPreviousMotionEndpoint() && GrassDraw.PreviousEndpointValid != 0u)
    {
        vec3 center = GrassWidthCenter(vec3(worldX, blade.RootY, worldZ), blade.BladeHeight, originWorld);
        minWidthScale = GrassFloorScaleAtPreviousEndpoint(center - eyeRel, yawDir, bladeWidth);
    }
    // ResolvePreviousEndpoint refuses the previous endpoint: no deforming-motion pass for the view last frame, other
    // terrain, or wind volumes the ring no longer holds.
    if (GE_IsPreviousMotionEndpoint() && GrassDraw.PreviousEndpointValid == 0u)
        GE_RefusePreviousMotionEndpoint();
#endif
    // A tapered blade takes the pixel floor per vertex, adjusted for the twisted face.
    // A square card takes the root floor across all rows.
    GrassBladeFloor pixelFloor;
    pixelFloor.MinHalfWidth = 0.5 * bladeWidth * minWidthScale;
    pixelFloor.MaxExpansion = kGrassMaxWidthExpansion;
    pixelFloor.RootPixels = minWidthScale > 0.0 ? kGrassMinPixelWidth / minWidthScale : 0.0;
    pixelFloor.CameraPos = eyeRel;
    GrassBladeVertex bladeVertex = GrassBuildBladeVertex(root, terrainNormal, bendDir, sideDir, tilt,
                                                         bend, twistRadians, t, bladeHeight,
                                                         aBlade.x, width, pixelFloor, texturedCard);
    vGrassSpineAndCoverage = vec4(bladeVertex.Tangent, GrassUnpackCoverage(blade.RandAndCoverage));
#if defined(GE_COMPAT_PROFILE)
    vGrassWindStrength = windGate;
#else
    // Every vertex of the blade reads the same instance word, so the flat varying carries one
    // ground colour for the whole blade whichever vertex provokes a triangle.
    vGrassBlade = vec4(windGate, GrassUnpackRootColor(blade.RootColor));
#endif

    // Distance LOD term the surface reads: 1 at the camera, 0 at the range placement actually
    // spawned to. It drives the blade-to-ground COLOUR blend, which keeps the far field from
    // reading as noise. It is NOT an opacity fade — the surface no longer routes it into alpha —
    // because blades leave by not being spawned and the placement compute scales the outermost
    // slots to nothing. The band is derived from the range rather than being its own knob, so there
    // is one distance control on this component, not two that can disagree — and it is the FITTED
    // range, the same one the compute used, not the authored ceiling.
    float dist = distance(eyeRel.xz, root.xz);
    float fieldRange = max(tp.GrassRange * GrassDraw.RangeFitScale, 1.0);
    float lodStart = fieldRange * kGrassLod1RadiusFraction;
    float farLodTerm = 1.0 - smoothstep(lodStart, max(lodStart + 1.0, fieldRange), dist);

    v.position = bladeVertex.Position + originWorld;
    v.normal = bladeVertex.Normal;
    v.uv0 = vec2(t, aBlade.x * 0.5 + 0.5);
    // Three of the four components carry packed payloads — grass_clump.glsl owns the whole
    // layout and states why each field is sized the way it is.
    //
    // The terrain normal goes through here rather than being resampled in the fragment stage
    // because this stage can resolve it on every terrain and that one cannot: the fragment side
    // has no heightmap-gradient fallback, so on a heightmap-only terrain it answers world-up and
    // would reintroduce exactly the base-versus-ground mismatch the settle exists to remove. It is
    // also the FOOT's normal that the surface wants, which is constant along a blade; a fragment
    // resample would drift with the bend.
    v.custom0 = vec4(GrassPackFarLodAndGust(farLodTerm, GrassBladeWindGust(bladeWind)),
                     r,
                     GrassPackTerrainNormal(terrainNormal),
                     GrassPackTerrainAndClump(terrainIdx, GrassClumpCodeFromFlags(blade.Flags)));
}
