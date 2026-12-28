#version 450

// Engine-provided forward fragment adapter for the flexible render pipeline.
//
// Supports:
//   - Conditional varyings matching adapter_vertex.glsl
//   - Calls user-provided EvaluateSurface(SurfaceInput) -> SurfaceOutput
//   - Applies the selected lighting model BRDF
//   - Forward+ clustered lighting (when FORWARD_PLUS is defined)
//   - Single directional light fallback (when FORWARD_PLUS is not defined)
//   - Alpha test / blend support

// In the unshadowed directional pass (including planar reflections), the material and
// specular AA finish the gradient reads. The two single-mip environment lookups below
// use level zero so they never need a discarded neighbor.
#if defined(ALPHA_TEST) && defined(LIGHTING_MODEL_STANDARD_PBR) && !defined(FORWARD_PLUS) \
    && !defined(HAS_SHADOWS) && !defined(GE_GTAO_ENABLED) && !defined(GE_COMPAT_PROFILE) \
    && !defined(GE_DEPTH_ONLY_FRAGMENT) && !defined(GE_MOTION_VECTORS) && !defined(GE_SURFACE_CAPTURE)
#define GE_MASK_BEFORE_LIGHTING
#endif

// --- Varyings from vertex shader ---
// Shade at a covered location on MSAA boundary pixels. Pixel-center
// interpolation can extrapolate UVs/normals outside thin triangles; centroid
// preserves one fragment invocation per pixel and is a no-op at single sample.

// Alpha-tested surfaces evaluate coverage in separate depth and color passes.
// Centroid interpolation can select different locations after sample rejection,
// so those passes can disagree on opacity and leave sky-filled MSAA samples.
// Keep all surface inputs at pixel center for cutouts, including procedural
// opacity based on world position. Opaque shading uses centroid on desktop;
// GE_COMPAT_PROFILE has no centroid (naga drops the decoration).
//
// The motion variant joins them for the same reason at a different pairing: its
// current endpoint is gl_FragCoord, which is the pixel center, and its previous
// endpoint rides components of these same locations. Centroid there would build
// the delta from two different sample positions on a partially covered pixel.
//
// A surface whose inputs are continuous across its triangles (the terrain) asks for the pixel
// center too: extrapolation past a triangle edge stays on the same field, and a centroid value
// on a partly covered pixel reads a sharp field (a splat border, a shadow edge) off the center.
#ifdef ALPHA_TEST
#define GE_SURFACE_CENTROID
#elif defined(GE_COMPAT_PROFILE)
#define GE_SURFACE_CENTROID
#elif defined(GE_MOTION_VECTORS)
#define GE_SURFACE_CENTROID
#elif defined(GE_SURFACE_INPUTS_AT_PIXEL_CENTER)
#define GE_SURFACE_CENTROID
#else
#define GE_SURFACE_CENTROID centroid
#define GE_SURFACE_INPUTS_AT_CENTROID
#endif

// A surface input at the pixel centre, for screen derivatives that must hold across a triangle edge. On a partly
// covered MSAA pixel a centroid input sits at the covered samples' centroid, which moves along the edge, so its
// derivatives there are wrong. Without GE_INTERPOLATION_FUNCTIONS the input stays at its centroid and keeps that error.
#if defined(GE_SURFACE_INPUTS_AT_CENTROID) && defined(GE_INTERPOLATION_FUNCTIONS)
#define GE_SURFACE_INPUT_AT_CENTRE(input) interpolateAtOffset(input, vec2(0.0))
#else
#define GE_SURFACE_INPUT_AT_CENTRE(input) (input)
#endif

layout(location = 0) GE_SURFACE_CENTROID in vec2 vUV0;

#if defined(HAS_NORMAL) || defined(HAS_VERTEX_OUTPUT_MODIFIER)
layout(location = 1) GE_SURFACE_CENTROID in vec3 vNormalWS;
#endif

layout(location = 2) GE_SURFACE_CENTROID in vec3 vPosWS;

#ifdef HAS_TANGENT
layout(location = 3) GE_SURFACE_CENTROID in vec4 vTangentWS;
#endif

#ifdef HAS_COLOR
layout(location = 4) GE_SURFACE_CENTROID in vec4 vColor;
#endif

#ifdef HAS_UV1
layout(location = 5) GE_SURFACE_CENTROID in vec2 vUV1;
#endif

flat layout(location = 6) in uint vMaterialIndex;

#ifdef GE_USER_PARTICLE_BUFFER
layout(location = 7) in vec4 vCustom0; // ribbon endpoint colors interpolate
#else
flat layout(location = 7) in vec4 vCustom0;
#endif

// Instance flags (bit0=castShadows, bit1=receiveShadows), the vertex adapter's location 14: the whole word.
// Under GE_LOD_CROSSFADE: flag bits 0..15 and the fade code in bits 24..31 (GE_LodFadeCodeOf),
// without the world tag (flag bits 16..31): no fragment stage reads the tag.
flat layout(location = 14) in uint vInstanceFlags;

#ifdef GE_LOD_CROSSFADE
// GE_LodCrossfadeKeep lives here: the depth prepass and the colour pass compile
// the SAME definition against the same record's code, which is what makes
// early-Z admit exactly the fragments the colour pass keeps.
#include "../Includes/lod_crossfade.glsl"
#endif

// Render-origin-relative world position (Earth-scale precision). The shadow
// receiver projects THIS through the rebased ge_shadowVP so caster and receiver
// agree at fp32-of-small-magnitude far from the origin (no self-shadow acne).
// Equals vPosWS when the origin is inactive. Matches the vertex adapter's loc 15.
// A shading variant of a surface shaded along the view ray (GE_SHADES_ALONG_RAY, surface_io.glsl) that writes
// its depth reads the polygon's position from vPolygonPosRel; main moves vPosRel to the shaded point once the
// depth is written, so the lighting, the shadows and the fog read that point.
#if defined(GE_SURFACE_SHADES_ALONG_RAY) && defined(GE_PARALLAX_DEPTH_OFFSET) && !defined(GE_DEPTH_ONLY_FRAGMENT) \
    && !defined(GE_MOTION_VECTORS) && !defined(GE_SURFACE_CAPTURE) && !defined(GE_GLASS_SHADOW_COLOR)
#define GE_LIT_ALONG_RAY
layout(location = 15) GE_SURFACE_CENTROID in vec3 vPolygonPosRel;
vec3 vPosRel;
#else
layout(location = 15) GE_SURFACE_CENTROID in vec3 vPosRel;
#endif

#ifdef GE_USER_PARTICLE_BUFFER
flat layout(location = 8) in vec4 vParticleAnimation;
#if defined(GE_COMPAT_PROFILE)
// The basis as columns on the compatibility profile; see adapter_vertex.glsl.
flat layout(location = 9) in vec3 vParticleBasis0;
flat layout(location = 10) in vec3 vParticleBasis1;
flat layout(location = 11) in vec3 vParticleBasis2;
#else
flat layout(location = 9) in mat3 vParticleBasis;
#endif
flat layout(location = 12) in float vParticleColorScale;
flat layout(location = 13) in float vParticleColorFade;
#endif

#if defined(HAS_UV2) && !defined(GE_USER_PARTICLE_BUFFER)
layout(location = 8) GE_SURFACE_CENTROID in vec2 vUV2;
#endif

#if defined(HAS_UV3) && !defined(GE_USER_PARTICLE_BUFFER)
layout(location = 9) GE_SURFACE_CENTROID in vec2 vUV3;
#endif

#if defined(HAS_UV4) && !defined(GE_USER_PARTICLE_BUFFER)
layout(location = 10) GE_SURFACE_CENTROID in vec2 vUV4;
#endif

#if defined(HAS_UV5) && !defined(GE_USER_PARTICLE_BUFFER)
layout(location = 11) GE_SURFACE_CENTROID in vec2 vUV5;
#endif

#if defined(HAS_UV6) && !defined(GE_USER_PARTICLE_BUFFER)
layout(location = 12) GE_SURFACE_CENTROID in vec2 vUV6;
#endif

#if defined(HAS_UV7) && !defined(GE_USER_PARTICLE_BUFFER)
layout(location = 13) GE_SURFACE_CENTROID in vec2 vUV7;
#endif

// Depth-only fragment variants attach NO color target (DepthPrepass + the
// shadow cascades): declaring a Location-0 output there is a dead interface
// variable that spams Undefined-Value-ShaderOutputNotConsumed per draw under
// validation. GlassTint depth variants (GE_GLASS_SHADOW_COLOR) keep their
// transmittance attachment and so keep the output — the two defines are
// mutually exclusive (DepthDrawRecorder sets one or the other).
//
// The motion variant is a third shape: exactly one colour target, carrying the
// motion payload rather than shaded radiance. It is not a colour pass — no
// lighting, no image-based lighting, no reflection G-buffer — so it declares
// neither the shading output nor the reflection slices, either of which would
// be a dead interface variable on every draw it is compiled into.
//
// The three shapes are mutually exclusive, and every pair is refused by name
// rather than composed into whichever write happens to win or failing on an
// undeclared output that names neither keyword.
#if defined(GE_DEPTH_ONLY_FRAGMENT) && defined(GE_GLASS_SHADOW_COLOR)
#error "GE_DEPTH_ONLY_FRAGMENT and GE_GLASS_SHADOW_COLOR are different attachment shapes: a depth-only variant attaches NO colour target and the glass tint writes the transmittance attachment. The tint pass is a light-space cascade and draws no crossfade tail (DepthPassDrawsCrossfadeTails); compose the tint variant without GE_DEPTH_ONLY_FRAGMENT."
#endif
// The surface capture is a fourth shape: three colour targets that hold the surface's own channels
// for the far representation's bake. It shades nothing and draws into no camera pass.
#ifdef GE_SURFACE_CAPTURE
#ifdef GE_DEPTH_ONLY_FRAGMENT
#error "GE_SURFACE_CAPTURE and GE_DEPTH_ONLY_FRAGMENT are different attachment shapes: a depth-only variant attaches NO colour target and a capture variant attaches three. Compose the capture variant without GE_DEPTH_ONLY_FRAGMENT."
#endif
#ifdef GE_MOTION_VECTORS
#error "GE_SURFACE_CAPTURE and GE_MOTION_VECTORS both claim the colour output at location 0. The bake draws no motion; compose them as separate variants."
#endif
#ifdef GE_GLASS_SHADOW_COLOR
#error "GE_SURFACE_CAPTURE and GE_GLASS_SHADOW_COLOR both claim the colour output at location 0. The glass tint is a light-space cascade write and the bake draws no cascade; compose them as separate variants."
#endif
#endif
#ifdef GE_MOTION_VECTORS
#ifdef GE_DEPTH_ONLY_FRAGMENT
#error "GE_MOTION_VECTORS and GE_DEPTH_ONLY_FRAGMENT are different attachment shapes: a depth-only variant attaches NO colour target and a motion variant attaches exactly one. Compose the motion variant without GE_DEPTH_ONLY_FRAGMENT - it already runs the depth variant's coverage block."
#endif
#ifdef GE_GLASS_SHADOW_COLOR
#error "GE_MOTION_VECTORS and GE_GLASS_SHADOW_COLOR both claim the single colour output at location 0. The glass tint is a light-space cascade write and a motion variant is never drawn into a cascade; compose them as separate variants."
#endif

layout(location = 0) out vec4 oMotion;

// The PREVIOUS deformation endpoint's UNJITTERED clip position, packed into the
// four smooth components the 0..15 block leaves free — see the vertex adapter
// for which hosts they are and why the motion variant takes no location of its
// own. The current endpoint is gl_FragCoord.
layout(location = 0, component = 2) GE_SURFACE_CENTROID in vec2 vMotionPrevClipXY;
layout(location = 2, component = 3) GE_SURFACE_CENTROID in float vMotionPrevClipZ;
layout(location = 15, component = 3) GE_SURFACE_CENTROID in float vMotionPrevClipW;

// The per-view block: the fragment reads the viewport rect and the jitter from
// it, the vertex stage the previous view-projection and clock.
#include "../Includes/deformation_motion.glsl"
#include "../Includes/motion_vector_payload.glsl"

// The payload this fragment exports, from the one endpoint it carries and its
// own position. Named so the two write sites — the opaque early-out and the
// shared coverage block — cannot drift apart.
vec4 ge_DeformationMotionPayload()
{
    GE_ScreenRect viewport;
    viewport.originPx = MotionParams.uMotionViewportRect.xy;
    viewport.sizePx = MotionParams.uMotionViewportRect.zw;
    return GE_MotionVectorPayload(
        viewport, MotionParams.uMotionJitterUv.xy,
        vec4(vMotionPrevClipXY, vMotionPrevClipZ, vMotionPrevClipW));
}
#elif defined(GE_SURFACE_CAPTURE)
// Base colour, linear (the bake's target is sRGB), and coverage.
layout(location = 0) out vec4 oCaptureColor;
// The shading normal in the frame the draw places the model in, and the depth from the view's front
// plane, 0 at the front and 1 at the back.
layout(location = 1) out vec4 oCaptureNormalDepth;
// Roughness, metallic, occlusion and the transmission share.
layout(location = 2) out vec4 oCaptureSurface;
#else
#ifndef GE_DEPTH_ONLY_FRAGMENT
layout(location = 0) out vec4 oColor;
// Normal-roughness / SSR G-buffer slices, attached by ReflectionsProvider:
// GE_NORMAL_ROUGHNESS writes location 1 alone (shading-normal history without
// SSR); GE_SSSR_NORMAL_ROUGHNESS writes all three slices. Nested in the same
// guard as oColor: a depth-only variant attaches no color target at all, so
// these would be dead interface variables.
#if defined(GE_NORMAL_ROUGHNESS) || defined(GE_SSSR_NORMAL_ROUGHNESS)
#include "../Includes/octahedral_normal.glsl"
layout(location = 1) out vec4 oNormalRoughness;
#endif
#ifdef GE_SSSR_NORMAL_ROUGHNESS
layout(location = 2) out vec4 oSpecularWeight;
layout(location = 3) out vec4 oSpecularRadiance;
#endif
// The reactive mask (reactive_mask.glsl), attached by TemporalReactiveMask to the late transparent pass. The
// pipeline blends it with the colour's blend, so .a is the colour's alpha.
#ifdef GE_REACTIVE_MASK
#if defined(GE_NORMAL_ROUGHNESS) || defined(GE_SSSR_NORMAL_ROUGHNESS) || defined(GE_SCENECOLOR_GRAB)
#error "GE_REACTIVE_MASK takes location 1, which the normal-roughness slices own; only the late transparent pass sets it, and that pass has no slices and no scene grab."
#endif
#include "../Includes/reactive_mask.glsl"
layout(location = 1) out vec4 oReactive;
#endif
#endif
#endif

// --- Includes ---

#include "../Includes/surface_io.glsl"

#if defined(GE_LIT_ALONG_RAY) != (defined(GE_SHADES_ALONG_RAY) && defined(GE_PARALLAX_WRITES_DEPTH) \
    && !defined(GE_DEPTH_ONLY_FRAGMENT))
#error "adapter_forward.glsl: GE_LIT_ALONG_RAY must name exactly the shading variants that write the depth of a surface shaded along the view ray"
#endif

// The Parallax steps view's colour (GE_ParallaxStepsViewShade), for the variants that draw it.
#ifdef GE_PARALLAX_STEPS_VIEW
#include "../Includes/parallax_steps_view.glsl"
#endif

// The relief's depth. Reverse-Z: the relief is carved below the polygon, so its hit lies farther
// along the view ray and its depth is never larger than the fragment's own; depth_less tells the
// driver so, which keeps early depth testing sound under the GreaterOrEqual compare. A colour variant
// that reads the prepass's depth tests at exactly the depth it read: one value for the whole pixel, as
// the prepass wrote it, where the polygon's own depth would differ from sample to sample.
#ifdef GE_PARALLAX_RELIEF_DEPTH
layout(depth_less) out float gl_FragDepth;
#endif

// The depth the camera prepass wrote, attached read-only to this pass: a colour variant that reads the
// relief's depth (ParallaxDepthFromPrepass) rebuilds its hit from it. Multisampled, the relief's sample
// is the farthest covered one: every covered sample holds this surface's hit or something nearer.
#ifdef GE_PARALLAX_READS_DEPTH
  #ifdef GE_PARALLAX_PREPASS_DEPTH_MULTISAMPLE
layout(set = 0, binding = 49) uniform sampler2DMS ge_prepassDepth;
  #else
layout(set = 0, binding = 49) uniform sampler2D ge_prepassDepth;
  #endif
#endif

// Geometric specular AA (GE_ApplySpecularAA). Self-contained — no descriptor bindings;
// needs SurfaceOutput from surface_io.glsl above. Included unconditionally (the guard
// makes it free); the call site gates the work to the lit, normal-bearing path.
#include "../Includes/specular_aa.glsl"

// Glass caustic helpers (GE_GlassFocus / GE_GlassCaustic + constants). Self-contained — no
// descriptor bindings — and included unconditionally so the glass-tint WRITE path
// (GE_GLASS_SHADOW_COLOR) resolves them: that variant pulls in neither shadow_sampling.glsl
// nor clustered_lighting.glsl (the receiver paths that otherwise bring caustics.glsl in
// transitively). The include guard makes the transitive double-include a no-op.
#include "../Includes/caustics.glsl"

// clustered_lighting.glsl references GE_EvaluateSurfaceLight; include it whenever that header is
// compiled in.
#if defined(LIGHTING_MODEL_STANDARD_PBR) \
    || (defined(FORWARD_PLUS) && defined(LIGHTING_MODEL_SHADOW_ONLY))
#include "../Includes/surface_light_response.glsl"
#endif

// (clustered_lighting.glsl is included below, AFTER LightUBO is declared,
//  so GE_AccumulateClusteredLighting can shade the directional light from
//  LightUBO outside the cluster loop. Directionals are no longer in the
//  cluster index list as of the Phase D step 1 directional-out-of-band change.)

// Shadow sampling for the non-clustered-lighting path. The Forward+ lit arm is
// excluded because clustered_lighting.glsl — included below for exactly that arm —
// includes shadow_sampling.glsl itself whenever HAS_SHADOWS is set.
#if defined(HAS_SHADOWS) \
    && !(defined(FORWARD_PLUS) && (defined(LIGHTING_MODEL_STANDARD_PBR) || defined(LIGHTING_MODEL_SHADOW_ONLY)))
#include "../Includes/shadow_sampling.glsl"
#endif

// --- Engine resources ---

#if !defined(FORWARD_PLUS) \
    || (!defined(LIGHTING_MODEL_STANDARD_PBR) && !defined(LIGHTING_MODEL_SHADOW_ONLY))
layout(set = 0, binding = 5) uniform CameraUBO {
#include "../Includes/camera_ubo_fields.glsl"
} Cam;
#include "../Includes/camera_relative.glsl" // GE_RenderOriginWorld: the origin of the pass's camera
#endif

// Always bound: per-view light data (directionals + ambient). Layout is locked
// against the C++ mirror ForwardLightUBO (RenderServices.h) by static_asserts.
// Secondary directionals are additive and UNSHADOWED (cascades belong to the
// primary only); their colors arrive premultiplied by intensity.
layout(set = 0, binding = 6) uniform LightUBO {
    mat4 uLightVP;
    vec4 uLightDirWorld;    // xyz=direction, w=intensity (primary)
    vec4 uLightColorWorld;  // xyz=color, w=castsShadows (1.0 if true) (primary)
    vec4 uAmbient;          // xyz=color, w=intensity
    vec4 uTimeParams;       // x=elapsed time (seconds), yzw reserved
    vec4 uSecondaryCount;   // x=valid secondary directional count (as float)
    vec4 uSecondaryDirs[3];   // xyz=light->surface direction
    vec4 uSecondaryColors[3]; // rgb=color*intensity (premultiplied)
    vec4 uWind;               // xy=the steady scene wind at the world's main camera, m/s along world X and Z
    vec4 uWaterLight;         // xyz=the water's attenuation of the light that comes down, per meter; w=its surface's world Y
    vec4 uWaterDryMin[4];     // xyz=the lower corners of the dry boxes in that water, world space
    vec4 uWaterDryMax[4];     // xyz=their upper corners; an unused box has equal corners
} Light;

#include "../Includes/view_params.glsl"
#if !defined(FORWARD_PLUS) \
    || (!defined(LIGHTING_MODEL_STANDARD_PBR) && !defined(LIGHTING_MODEL_SHADOW_ONLY))
#include "../Includes/view_linear_depth.glsl"
#endif

// The sector of the render origin that SurfaceInput.positionRelWS is relative to in this pass. A shadow pass draws
// from its light's sector, so the camera block gives it. The Forward+ lit arm draws with the view's own camera and
// declares no camera block, so the view parameters give it there.
#if !defined(FORWARD_PLUS) \
    || (!defined(LIGHTING_MODEL_STANDARD_PBR) && !defined(LIGHTING_MODEL_SHADOW_ONLY))
ivec3 GE_SurfaceOriginSector()
{
    return Cam.uRenderOriginSector.xyz;
}
#else
ivec3 GE_SurfaceOriginSector()
{
    return ivec3(ge_renderOrigin.xyz);
}
#endif

// Every shape that shades colour reads the view's exposure state: its output is scene colour,
// stored at the frame's pre-exposure P (GE_PreExposure). Shapes that shade no colour (depth only,
// motion vectors, the surface capture, the glass shadow colour, a transmittance rather than a
// radiance) read none. Included ahead of the IBL and the surface,
// whose scene-colour grabs are stored at P too.
#if !defined(GE_DEPTH_ONLY_FRAGMENT) && !defined(GE_MOTION_VECTORS) && !defined(GE_GLASS_SHADOW_COLOR) \
    && !defined(GE_SURFACE_CAPTURE)
#define GE_SHADES_SCENE_COLOUR
#include "../Includes/view_exposure.glsl"
// The fog by this surface's own distance, under the HeightFog and VolumetricFog pass keywords: no pass
// fogs a surface after it is drawn. Declared ahead of the IBL, which keeps the glass's view of the
// scene grab apart for it.
#if defined(GE_HEIGHT_FOG) || defined(GE_VOLUMETRIC_FOG_FORWARD) || defined(GE_CLOUDS_IN_FRONT)
#define GE_FORWARD_FOG
#include "../Includes/forward_fog.glsl"
#endif
#elif defined(GE_GLASS_SHADOW_COLOR)
// The glass shadow colour returns a transmittance before the shading code, which still compiles but
// never runs; it binds no exposure state.
float GE_PreExposure()
{
    return 1.0;
}
#endif

#if defined(LIGHTING_MODEL_STANDARD_PBR)
#include "../Includes/view_origin.glsl" // GE_ViewOrigin: the water is in world space
#include "../Includes/water_light.glsl"
#endif

// Forward+ clustered lighting (when available and a lit model is active).
// Included AFTER LightUBO so GE_AccumulateClusteredLighting can read
// Light.uLightDirWorld / uLightColorWorld for the out-of-band directional.
#if defined(FORWARD_PLUS) && (defined(LIGHTING_MODEL_STANDARD_PBR) || defined(LIGHTING_MODEL_SHADOW_ONLY))
#include "../Includes/clustered_lighting.glsl"
#endif

// Image-based lighting (M1). Declared only for variants with an IBL consumer
// so the descriptor set-0 layout stays minimal for all other materials.
#if defined(GE_IBL_ENABLED) && defined(LIGHTING_MODEL_STANDARD_PBR)
#include "../Includes/ibl.glsl"
#include "../Includes/glass_occlusion.glsl"
#endif

// Screen-space GTAO consumer (declares ge_gtao at set-0 b27 and GE_ApplyGTAO). Only
// the GTAO variant declares it, so non-AO pipelines reflect no b27 binding and pay no
// fetch. The world pass binds the AO result on MaterialKeyword::GTAO passes, else (0,0,0,1).
#if defined(LIGHTING_MODEL_STANDARD_PBR) && defined(GE_GTAO_ENABLED)
#include "../Includes/gtao_consume.glsl"
#endif

// --- Material data ---

// Descriptor indexing does not exist on the compat target; the material
// texture bindings there are fixed (bindless_textures.glsl).
#if !defined(GE_COMPAT_PROFILE)
#extension GL_EXT_nonuniform_qualifier : require
#endif

// Material params + texture indices + texture ST from the shared SSBO,
// indexed per-instance by vMaterialIndex.
struct MaterialData
{
    // Param block — shared field list (see Includes/material_params.glsl).
#define GE_FIELD(type, name) type name;
#include "../Includes/material_params.glsl"
#undef GE_FIELD
    uint TextureIndices[8];
    vec4 TextureST[8];  // per-texture affine row 0: x'=dot(vec3(uv,1), xyz)
    vec4 TextureST2[8]; // per-texture affine row 1: y'=dot(vec3(uv,1), xyz)
    uint SamplerIndices; // 8 × 4-bit sampler-preset indices into ge_BindlessSamplers (slot i = bits[i*4..i*4+4))
    uint NormalVarianceIndex; // bindless index of the normal map's BC4 variance companion (black when none)
};

layout(std430, set = 0, binding = 13) readonly buffer MaterialParamsSSBO
{
    MaterialData ge_Materials[];
} MaterialParams;
#include "../Includes/material_row_index.glsl"

// Global bindless arrays (set 1) — single declaration site (guarded include).
#include "../Includes/bindless_textures.glsl"

// Runtime-populated from SSBO in main().
MaterialData ge_MatData;
#define Mat ge_MatData
#include "../Includes/material_param_lanes.glsl"

// The adapter's own material reads, declared like any other producer's. A
// surface that declares one of these names (same type) shares the slot; a name
// no surface declares reads its default as a compile-time constant.
// @property float alphaCutoff        "Alpha Cutoff" default=0.5 range=0,1 visibleIf=alphaMode=Mask
// @property float specularIor        default=1.5 hidden
// @property color transmissionColor  default=1,1,1 hidden
// @property float transmissionWeight default=0 hidden

// The composer replaces the marker line below with this program's GE_Props
// struct, the `Props` accessor and GE_LoadDeclaredProperties() — see
// ShaderComposer::GenerateDeclaredPropertiesBlock.
// GE_DECLARED_PROPERTIES

// Raw bindless-slot access (dynamic-ordinal helpers: triplanar/collapse). Use only
// as a direct sampler2D(...) constructor operand inside a texture()/textureLod()
// call — never assign to a sampler2D local (the nonuniformEXT decoration must land
// on the sampled operand).
#if !defined(GE_COMPAT_PROFILE)
#define GE_SLOT_SAMPLER(slot) ge_BindlessSamplers[nonuniformEXT((ge_MatData.SamplerIndices >> ((slot)*4u)) & 0xFu)]
#define GE_SLOT_TEX(slot)     ge_BindlessTextures[nonuniformEXT(ge_MatData.TextureIndices[slot])]
#endif

// Texture aliases: surface shaders use these names unchanged. Each expands to a
// GE_MaterialTexture — the slot's bindless texture index plus its sampler index
// (from the material's packed SamplerIndices) — consumed by the texture()/
// textureLod() overloads below. Use only as a direct texture()/textureLod()
// operand.
// Compat carries the slot ordinal itself: the texture and its sampler are
// bound at fixed slot-indexed bindings, so there is no index to look up.
#if defined(GE_COMPAT_PROFILE)
struct GE_MaterialTexture
{
    uint Slot;
};
#else
struct GE_MaterialTexture
{
    uint TexIdx;
    uint SamplerIdx;
};
#endif
// Signals includes composed after this point (shader-graph node library) that
// they may declare GE_MaterialTexture overloads.
#define GE_MATERIAL_TEXTURE_DEFINED 1
#if defined(GE_COMPAT_PROFILE)
#define GE_MATERIAL_TEXTURE(slot) GE_MaterialTexture(uint(slot))
#else
#define GE_MATERIAL_TEXTURE(slot) GE_MaterialTexture(ge_MatData.TextureIndices[slot], (ge_MatData.SamplerIndices >> ((slot)*4u)) & 0xFu)
#endif
#define albedoMap             GE_MATERIAL_TEXTURE(0)
#define normalMap             GE_MATERIAL_TEXTURE(1)
#define metallicRoughnessMap  GE_MATERIAL_TEXTURE(2)
#define emissiveMap           GE_MATERIAL_TEXTURE(3)
#define aoMap                 GE_MATERIAL_TEXTURE(4)
#define coatNormalMap         GE_MATERIAL_TEXTURE(5)
#define roughnessMap          GE_MATERIAL_TEXTURE(6)
#define metallicMap           GE_MATERIAL_TEXTURE(7)

// User-declared texture slots (project surfaces). A surface declares its set with
// `// @texture <name>` comment tags; the composer resolves each name to an ordinal
// and injects `#define GE_TEXSLOT_<name> <ordinal>` above. GE_USER_TEXTURE(name)
// builds the GE_MaterialTexture for a declared name exactly like the fixed aliases,
// routing through that composed ordinal. Use only as a direct texture()/textureLod()
// operand.
#define GE_USER_TEXTURE(name) GE_MATERIAL_TEXTURE(GE_TEXSLOT_##name)

// Material texture sampling. Every slot-alias sample funnels through these
// overloads (user overloads of the builtins on a novel first-parameter type),
// so the per-view TAAU mip bias (ge_mipBiasParams.x, ViewParams) applies at
// every material sampling site and ONLY there — screen grabs, environment
// cubes, and shadow maps resolve to the builtins unbiased. nonuniformEXT is
// applied here, at the descriptor access, so the NonUniform decoration lands
// on the sampled operand regardless of the call shape.
#if defined(GE_COMPAT_PROFILE)
vec4 texture(GE_MaterialTexture t, vec2 uv)
{
    return ge_CompatSampleSlot(t.Slot, uv, ge_mipBiasParams.x);
}
#else
vec4 texture(GE_MaterialTexture t, vec2 uv)
{
    return texture(sampler2D(ge_BindlessTextures[nonuniformEXT(t.TexIdx)],
                             ge_BindlessSamplers[nonuniformEXT(t.SamplerIdx)]),
                   uv, ge_mipBiasParams.x);
}
#endif

// Explicit-gradient variant of the alias contract, for samples at a UV whose own
// derivatives are meaningless (the relief march's displaced UV): the caller supplies
// the footprint in repeats per pixel along x and y. The view's TAAU bias scales it,
// so a gradient sample and a texture() sample of the same footprint pick the same mip.
#if defined(GE_COMPAT_PROFILE)
vec4 textureGrad(GE_MaterialTexture t, vec2 uv, vec2 uvPerPixelX, vec2 uvPerPixelY)
{
    float biasScale = exp2(ge_mipBiasParams.x);
    return ge_CompatSampleSlotGrad(t.Slot, uv, uvPerPixelX * biasScale, uvPerPixelY * biasScale);
}
#else
vec4 textureGrad(GE_MaterialTexture t, vec2 uv, vec2 uvPerPixelX, vec2 uvPerPixelY)
{
    float biasScale = exp2(ge_mipBiasParams.x);
    return textureGrad(sampler2D(ge_BindlessTextures[nonuniformEXT(t.TexIdx)],
                                 ge_BindlessSamplers[nonuniformEXT(t.SamplerIdx)]),
                       uv, uvPerPixelX * biasScale, uvPerPixelY * biasScale);
}
#endif

// A material texture's size at a mip level, in texels.
#if defined(GE_COMPAT_PROFILE)
ivec2 textureSize(GE_MaterialTexture t, int lod)
{
    return ge_CompatSlotSize(t.Slot, lod);
}
#else
ivec2 textureSize(GE_MaterialTexture t, int lod)
{
    return textureSize(ge_BindlessTextures[nonuniformEXT(t.TexIdx)], lod);
}
#endif

// Explicit-LOD variant of the alias contract. The caller pinned the LOD, so the
// TAAU bias intentionally does not apply.
#if defined(GE_COMPAT_PROFILE)
vec4 textureLod(GE_MaterialTexture t, vec2 uv, float lod)
{
    return ge_CompatSampleSlotLod(t.Slot, uv, lod);
}
#else
vec4 textureLod(GE_MaterialTexture t, vec2 uv, float lod)
{
    return textureLod(sampler2D(ge_BindlessTextures[nonuniformEXT(t.TexIdx)],
                                ge_BindlessSamplers[nonuniformEXT(t.SamplerIdx)]),
                      uv, lod);
}
#endif

// --- Surface shader include ---

#ifndef GE_SURFACE_SHADER_PATH
#define GE_SURFACE_SHADER_PATH "../Surfaces/standard_surface.glsl"
#endif
#include GE_SURFACE_SHADER_PATH

// A surface whose emission follows the view's exposure only partly defines
// GE_SURFACE_EMISSIVE_EXPOSURE_WEIGHT as the expression that reads its weight, in [0, 1]. The
// shading shape then reads the view's exposure (one frame behind the tonemap: the forward passes run
// before this frame's metering) to scale the emission by exposure^(weight - 1).
#if defined(GE_SURFACE_EMISSIVE_EXPOSURE_WEIGHT) && defined(GE_SHADES_SCENE_COLOUR)
#define GE_EMISSION_FOLLOWS_EXPOSURE_WEIGHT
#endif

// A surface whose coverage the colour variant resolves by alpha-to-coverage (it defines
// GE_SURFACE_ALPHA_TO_COVERAGE under the keyword that selects that pipeline, as terrain grass's
// GRASS_A2C does) gets a depth-only variant that writes the same alpha at location 0. The hardware
// derives the sample mask from that output whether or not a colour target is attached, so a depth
// pipeline that enables alpha-to-coverage keeps exactly the samples the colour draw keeps. The value
// lands in no attachment.
#if defined(GE_DEPTH_ONLY_FRAGMENT) && defined(GE_SURFACE_ALPHA_TO_COVERAGE)
layout(location = 0) out vec4 oCoverageAlpha;
#endif

#ifdef GE_PARALLAX_RELIEF_DEPTH
#include "../Includes/parallax_depth.glsl"
#endif

#ifdef GE_PARALLAX_RELIEF_DEPTH
// The sample floor of this pixel (GE_ParallaxSampleFloor). main sets it before any branch; a directional cascade
// is single-sampled and keeps the fragment's own depth. Every written depth stays at or under it, so
// depth_less holds at each sample.
float ge_parallaxSampleFloor;
#endif

#ifdef GE_PARALLAX_WRITES_DEPTH
// The fragment depth a marching variant writes (Includes/parallax_depth.glsl), from this fragment's
// depth and the view's projection: the hit's depth, in the prepass and in a colour pass that is the
// depth's sole writer; the tolerant test value in a colour pass after a prepass whose depth it cannot
// read (GE_PARALLAX_DEPTH_TOLERANCE, depth write off).
float GE_ParallaxFragmentDepth(SurfaceOutput so, float eyeDistance)
{
  #ifdef GE_DIRECTIONAL_CASCADE
    // A directional cascade binds identity view and projection; its orthographic light view-projection is Cam.uVPRel,
    // and the length of the depth row of its 3x3 part is the depth change per meter along the light (reverse-Z: farther
    // is smaller).
    float depthPerMeter = length(vec3(Cam.uVPRel[0][2], Cam.uVPRel[1][2], Cam.uVPRel[2][2]));
    return GE_ParallaxExactDepth(gl_FragCoord.z, -depthPerMeter, false, so.depthOffset, eyeDistance,
                                 gl_FragCoord.z);
  #else
    bool perspective = ge_proj[2][3] != 0.0;
    #ifdef GE_PARALLAX_DEPTH_TOLERANCE
    return GE_ParallaxToleratedDepth(gl_FragCoord.z, ge_proj[2][2], perspective, so.depthOffset,
                                     so.depthOffsetStep, eyeDistance, ge_parallaxSampleFloor);
    #else
    return GE_ParallaxExactDepth(gl_FragCoord.z, ge_proj[2][2], perspective, so.depthOffset, eyeDistance,
                                 ge_parallaxSampleFloor);
    #endif
  #endif
}
#endif

#ifdef GE_PARALLAX_READS_DEPTH
// The depth the prepass wrote at this pixel, never nearer than the sample floor: the relief's hit, unless
// something nearer covers it. Multisampled, the farthest (reverse-Z: smallest) sample that coveredSamples marks;
// main reads gl_SampleMaskIn, because Metal does not compile the array parameter SPIRV-Cross makes for a helper.
float GE_ParallaxPrepassDepth(int coveredSamples)
{
    ivec2 pixel = ivec2(gl_FragCoord.xy);
  #ifdef GE_PARALLAX_PREPASS_DEPTH_MULTISAMPLE
    float depth = ge_parallaxSampleFloor;
    int samples = textureSamples(ge_prepassDepth);
    for (int s = 0; s < samples; ++s)
    {
        if ((coveredSamples & (1 << s)) != 0)
            depth = min(depth, texelFetch(ge_prepassDepth, pixel, s).r);
    }
    return depth;
  #else
    return min(ge_parallaxSampleFloor, texelFetch(ge_prepassDepth, pixel, 0).r);
  #endif
}
#endif

// --- Main ---

#ifdef GE_SHADOW_SEARCH_SHARED_BY_QUAD
// The quad's lanes run together again after the shared shadow search's loop (shadow_quad_search.glsl).
void main() [[maximally_reconverges]]
#else
void main()
#endif
{
#ifdef GE_LIT_ALONG_RAY
    vPosRel = vPolygonPosRel;
#endif
#if defined(HAS_SHADOWS) && (defined(GE_COMPAT_PROFILE) || defined(GE_LIT_ALONG_RAY))
    ge_shadowReceiverDx = dFdx(vPosRel);
    ge_shadowReceiverDy = dFdy(vPosRel);
#endif
#if defined(HAS_SHADOWS) && defined(GE_SCREEN_SPACE_SHADOWS_ENABLED)
    ge_contactReceiverDepthFootprint = fwidth(gl_FragCoord.z);
#endif
#ifdef GE_PARALLAX_RELIEF_DEPTH
    ge_parallaxSampleFloor = GE_ParallaxSampleFloor(gl_FragCoord.z, vec2(dFdx(gl_FragCoord.z), dFdy(gl_FragCoord.z)),
                                                    ge_mipBiasParams.z);
#endif
#ifdef GE_PARALLAX_MARCH
    // The relief march's footprint, taken before any branch: WGSL admits derivatives only in
    // uniform control flow, and the march itself runs in non-uniform flow. uv0 in repeats and the
    // render-origin-relative position in metres (the precise one far from the origin), per pixel.
    // Both at the pixel centre, so the footprint holds along a triangle's MSAA edge pixels.
    vec2 parallaxUv0AtCentre = GE_SURFACE_INPUT_AT_CENTRE(vUV0);
    vec3 parallaxPositionAtCentre = GE_SURFACE_INPUT_AT_CENTRE(vPosRel);
    vec4 parallaxUvFootprint = vec4(dFdx(parallaxUv0AtCentre), dFdy(parallaxUv0AtCentre));
    vec3 parallaxPositionFootprintX = dFdx(parallaxPositionAtCentre);
    vec3 parallaxPositionFootprintY = dFdy(parallaxPositionAtCentre);
#endif
#if defined(GE_DEPTH_ONLY_FRAGMENT) && defined(GE_LOD_CROSSFADE) && !defined(ALPHA_TEST)     && !defined(GE_PARALLAX_WRITES_DEPTH) \
    && !defined(GE_SURFACE_ALPHA_TO_COVERAGE) && !defined(GE_SURFACE_DISCARD)
    // Crossfade-only depth fragment (the prepass draw of a fading tail on an
    // opaque material). Coverage is the dither alone, so nothing below this
    // point can change it: no material fetch, no surface eval, no varying use
    // beyond the fade code. An opaque material's depth draw has no fragment
    // shader at all when it is not fading, so this is the whole added cost and
    // it is paid only by tail records. A tail that writes the relief's depth
    // takes the full path: its depth comes from the surface, and the shared
    // coverage block below runs the same dither.
    if (!GE_LodCrossfadeKeep(GE_LodFadeCodeOf(vInstanceFlags), gl_FragCoord.xy))
        discard;
    return;
#endif
#if defined(GE_MOTION_VECTORS) && !defined(ALPHA_TEST) && !defined(GE_SURFACE_DISCARD) \
    && !defined(GE_SURFACE_DISCARDS_IN_EVALUATE)
    // Opaque motion draw. Coverage is the crossfade dither alone, so nothing
    // below this point can change it: no material fetch, no surface evaluation,
    // no varying use beyond the fade code and the previous endpoint. A surface
    // whose own evaluation discards defines GE_SURFACE_DISCARDS_IN_EVALUATE
    // and takes the coverage block below instead.
  #ifdef GE_LOD_CROSSFADE
    if (!GE_LodCrossfadeKeep(GE_LodFadeCodeOf(vInstanceFlags), gl_FragCoord.xy))
        discard;
  #endif
    oMotion = ge_DeformationMotionPayload();
    return;
#endif

#if defined(GE_NORMAL_ROUGHNESS) || defined(GE_SSSR_NORMAL_ROUGHNESS)
    // Safe value for every adapter early-out below (glass transmittance, alpha
    // discard, debug); regular opaque shading overwrites it once EvaluateSurface
    // has finalized the normal. .rg = oct(+Z view normal) = (0.5,0.5);
    // .b = roughness 1 (SSR classify skips it); .a = metallic 0.
    oNormalRoughness = vec4(0.5, 0.5, 1.0, 0.0);
#endif
#ifdef GE_SSSR_NORMAL_ROUGHNESS
    oSpecularWeight = vec4(0.0);
    oSpecularRadiance = vec4(0.0);
#endif
    // Fetch material data from shared SSBO using per-instance material index.
    ge_MatData = MaterialParams.ge_Materials[GE_MATERIAL_ROW_INDEX(
        MaterialParams.ge_Materials, vMaterialIndex)];
    GE_LoadDeclaredProperties();

#ifdef GE_GLASS_SHADOW_COLOR
    // Light-space glass transmittance (translucent shadows): emit the tinted
    // fraction of light that survives the glass — transmissionColor × weight —
    // into the per-cascade transmittance array. Multiplicatively blended so stacked
    // glass compounds (Beer-Lambert product); the receiver multiplies its lit colour
    // by this sample. White (= no glass) leaves the light unchanged. No surface eval.
    //
    // SURFACE TINT ONLY. The Beer-Lambert VOLUME colour (attenuationColor/attenuationDistance,
    // uParams21) is not in this write and has no route into the cascade — absorption needs the
    // in-glass path length in light space, and this is one unpaired front-face fragment with no
    // back face to difference against. So a glass whose colour lives in attenuationColor with
    // transmissionColor left at white (Examples/Materials/OpenPBR/glass_thick_absorbing) reads
    // deep green through and casts a COLOURLESS shadow. Give it a transmissionColor if you want
    // its shadow coloured.
    //
    // Alpha (C1.5): the refraction convergence at this glass texel — how sharply it focuses
    // the light. GE_GlassFocus returns [1, kGlassCausticFocusMax]; dividing by the cap encodes
    // it as [1/cap, 1] for the 8-bit MAX-blended presence/focus mask (0 = no glass; gates the
    // receiver caustic). The cascade upload carries the light direction in Cam.uShadowPass.xyz;
    // IOR = Props.specularIor.
    //
    // While the dapple is off (kGlassCausticStrength = 0, caustics.glsl) the focus term
    // constant-folds out here too — its only consumer is the receiver caustic, so the
    // cascade pass pays none of its derivative work. Flat focus (1.0) keeps the encode
    // contract for re-enablement.
#if defined(HAS_NORMAL)
    float glassFocus = (kGlassCausticStrength > 0.0)
        ? GE_GlassFocus(vPosRel, vNormalWS, Cam.uShadowPass.xyz, Props.specularIor)
        : 1.0;
#else
    float glassFocus = 1.0; // no normals -> flat (parity with the un-focused dapple)
#endif
    oColor = vec4(Props.transmissionColor * Props.transmissionWeight, glassFocus / kGlassCausticFocusMax);
    return;
#endif

    // Build SurfaceInput from varyings.
    SurfaceInput si = DefaultSurfaceInput();

#if defined(HAS_UV0) || defined(HAS_VERTEX_OUTPUT_MODIFIER)
    si.uv0 = vUV0;
#endif

    si.positionWS = vPosWS;
    si.positionRelWS = vPosRel; // == vPosWS when the render origin is inactive

#if defined(HAS_NORMAL) || defined(HAS_VERTEX_OUTPUT_MODIFIER)
    si.normalWS = normalize(vNormalWS);
#endif

    si.custom0 = vCustom0;
#ifdef GE_USER_PARTICLE_BUFFER
    si.particleAnimation = vParticleAnimation;
#if defined(GE_COMPAT_PROFILE)
    si.particleBasis = mat3(vParticleBasis0, vParticleBasis1, vParticleBasis2);
#else
    si.particleBasis = vParticleBasis;
#endif
    si.particleColorScale = vParticleColorScale;
    si.particleColorFade = vParticleColorFade;
#endif

#ifdef HAS_COLOR
    si.vertexColor = vColor;
#endif

#ifdef HAS_UV1
    si.uv1 = vUV1;
#endif

#if defined(HAS_UV2) && !defined(GE_USER_PARTICLE_BUFFER)
    si.uv2 = vUV2;
#endif

#if defined(HAS_UV3) && !defined(GE_USER_PARTICLE_BUFFER)
    si.uv3 = vUV3;
#endif

#if defined(HAS_UV4) && !defined(GE_USER_PARTICLE_BUFFER)
    si.uv4 = vUV4;
#endif

#if defined(HAS_UV5) && !defined(GE_USER_PARTICLE_BUFFER)
    si.uv5 = vUV5;
#endif

#if defined(HAS_UV6) && !defined(GE_USER_PARTICLE_BUFFER)
    si.uv6 = vUV6;
#endif

#if defined(HAS_UV7) && !defined(GE_USER_PARTICLE_BUFFER)
    si.uv7 = vUV7;
#endif

#ifdef HAS_TANGENT
    si.tangentWS = vTangentWS;
    // Build TBN matrix from tangent + normal.
    vec3 T = normalize(vTangentWS.xyz);
    vec3 N = si.normalWS;
    vec3 B = cross(N, T) * vTangentWS.w;
    si.TBN = mat3(T, B, N);
#endif

    // View direction, from the eye relative to the render origin, the frame of vPosRel.
#if defined(FORWARD_PLUS) \
    && (defined(LIGHTING_MODEL_STANDARD_PBR) || defined(LIGHTING_MODEL_SHADOW_ONLY))
    // The lit Forward+ path reads the view's precise eye from ViewParams.
    vec3 eyeRel = ge_cameraPosRel.xyz;
    si.linearDepth = (ge_viewRel * vec4(vPosRel, 1.0)).z;
#else
    // Every other shape reads the eye of the camera that draws the pass: in a shadow pass (keyword-less)
    // that is the light's camera, while ViewParams holds the receiver view.
    vec3 eyeRel = GE_CameraEyeRel();
    si.linearDepth = GE_ViewLinearDepth(vPosRel);
#endif
    si.viewVectorWS = eyeRel - vPosRel;
    si.viewDirWS = normalize(si.viewVectorWS);
    si.screenUV = gl_FragCoord.xy * ge_screenSize.zw;

    // Populate per-texture UV transforms.
#ifdef GE_COMPAT_PROFILE
    // Whole-array copies, no loop (see DefaultSurfaceInput in surface_io.glsl).
    si.textureST = ge_MatData.TextureST;
    si.textureST2 = ge_MatData.TextureST2;
#else
    for (int i = 0; i < 8; ++i)
    {
        si.textureST[i] = ge_MatData.TextureST[i];
        si.textureST2[i] = ge_MatData.TextureST2[i];
    }
#endif

#ifdef GE_PARALLAX_MARCH
    si.uvFootprint = parallaxUvFootprint;
    si.positionFootprintX = parallaxPositionFootprintX;
    si.positionFootprintY = parallaxPositionFootprintY;
#endif
#if (defined(GE_PARALLAX_MARCH) && !defined(GE_DEPTH_ONLY_FRAGMENT)) || defined(GE_LIT_ALONG_RAY)
    // The relief's self-shadow marches toward the light both lighting paths below shade as the
    // shadowed directional term, gated like them on the light it delivers; a surface lit along the
    // view ray places its shadow receiver by it. The prepass shades nothing: its direction stays zero.
    {
        vec3 primaryLight = Light.uLightColorWorld.rgb * Light.uLightDirWorld.w;
        si.primaryLightDirectionWS = max(primaryLight.r, max(primaryLight.g, primaryLight.b)) > 0.0
            ? normalize(-Light.uLightDirWorld.xyz)
            : vec3(0.0);
    }
#endif

#ifdef GE_PARALLAX_READS_DEPTH
  #ifdef GE_PARALLAX_PREPASS_DEPTH_MULTISAMPLE
    float parallaxPrepassDepth = GE_ParallaxPrepassDepth(gl_SampleMaskIn[0]);
  #else
    float parallaxPrepassDepth = GE_ParallaxPrepassDepth(0);
  #endif
    {
        bool perspective = ge_proj[2][3] != 0.0;
        float eyeDistance = length(eyeRel - vPosRel);
        if (GE_ParallaxStoresFloor(gl_FragCoord.z, parallaxPrepassDepth, ge_parallaxSampleFloor))
        {
            si.prepassDepthOffsetError = -1.0;
        }
        else
        {
            si.prepassDepthOffset = GE_ParallaxOffsetToDepth(gl_FragCoord.z, ge_proj[2][2], perspective,
                                                             parallaxPrepassDepth, eyeDistance);
            si.prepassDepthOffsetError = GE_ParallaxOffsetError(gl_FragCoord.z, ge_proj[2][2], perspective,
                                                                parallaxPrepassDepth, eyeDistance);
        }
    }
#endif

    // Call user surface shader. DefaultSurfaceOutput starts the shading normal from the interpolated normal.
    ge_InterpolatedNormalWS = si.normalWS;
    SurfaceOutput so = EvaluateSurface(si);

#ifdef GE_PARALLAX_READS_DEPTH
    // Tested at the depth read: the samples holding this surface's hit pass, a nearer surface's fail.
    gl_FragDepth = parallaxPrepassDepth;
    // Something nearer stands inside the relief here (a prop sunk into it): its depth is what the
    // prepass kept, and the relief's colour must not cover it.
    if (so.reliefHidden)
        discard;
#endif

#ifdef GE_PARALLAX_WRITES_DEPTH
    // Written before any discard, on every path that reaches the end, so no covered sample keeps an
    // undefined depth.
    gl_FragDepth = GE_ParallaxFragmentDepth(so, length(eyeRel - vPosRel));
#endif
#ifdef GE_LIT_ALONG_RAY
    // The shaded point, on the polygon's view ray: the lighting, the shadows, the irradiance and the fog read it.
    vPosRel -= si.viewDirWS * so.depthOffset;
    si.positionRelWS = vPosRel;
  #ifdef HAS_SHADOWS
    // The surface's receiver of the primary light's shadow: a move along the view ray, away from the eye, then a lift.
    ge_shadowReceiverLift = so.shadowReceiverLift;
    ge_shadowReceiverOffset = -si.viewDirWS * so.shadowReceiverAlongRay;
    // View depth grows with the distance along a ray from the eye.
    ge_shadowReceiverDepthScale = 1.0 + so.shadowReceiverAlongRay / max(length(eyeRel - vPosRel), 1e-4);
  #endif
  #if defined(HAS_SHADOWS) && defined(GE_SCREEN_SPACE_SHADOWS_ENABLED)
    ge_contactReceiverDepth = gl_FragDepth;
  #endif
#endif

#if defined(GE_DEPTH_ONLY_FRAGMENT) || defined(GE_MOTION_VECTORS)
  // Coverage, shared by every variant that decides it and shades nothing: the
  // depth prepass, the shadow cascades and the motion variant. One block, so a
  // motion vector is written for exactly the fragments the prepass gave depth.
  #ifdef ALPHA_TEST
    if (so.opacity < clamp(Props.alphaCutoff, 0.0, 1.0))
        discard;
  #endif
  // A surface that discards fragments after screen-space derivatives (ocean clip holes) defines
  // GE_SURFACE_DISCARD as a boolean expression set by EvaluateSurface; materials without it keep
  // early-Z. The shading path executes this discard below, after specular AA, lighting and IBL.
  #ifdef GE_SURFACE_DISCARD
    if (GE_SURFACE_DISCARD)
        discard;
  #endif
  #ifdef GE_LOD_CROSSFADE
    // Same call, same inputs, same file as the colour pass's discard below: the
    // prepass writes depth for exactly the fragments the colour pass will keep,
    // so each level of a fading pair is admitted by early-Z on its own dither
    // half and neither ever writes where the other does. Reached only on the
    // masked path — an opaque crossfade tail took the early-out at the top of
    // main() and never evaluated the surface.
    if (!GE_LodCrossfadeKeep(GE_LodFadeCodeOf(vInstanceFlags), gl_FragCoord.xy))
        discard;
  #endif
  #ifdef GE_MOTION_VECTORS
    // Masked motion draw: the payload is exported after the same cutoff the
    // prepass ran, so the deforming surface and its depth agree on coverage.
    oMotion = ge_DeformationMotionPayload();
  #endif
  #if defined(GE_DEPTH_ONLY_FRAGMENT) && defined(GE_SURFACE_ALPHA_TO_COVERAGE)
    // The alpha the shading path writes (outputAlpha), which alpha-to-coverage turns into this
    // fragment's sample mask.
    oCoverageAlpha = vec4(0.0, 0.0, 0.0, so.opacity);
  #endif
#elif defined(GE_SURFACE_CAPTURE)
    // The far representation's bake: the surface's channels where the alpha test keeps the fragment; coverage is the
    // test's result, or the opacity for a surface that defines GE_SURFACE_CAPTURES_COVERAGE. Limit: si.viewDirWS points
    // at a perspective eye at the capture camera's origin, not along the frame's orthographic view.
  #if defined(ALPHA_TEST) && !defined(GE_SURFACE_CAPTURES_COVERAGE)
    if (so.opacity < clamp(Props.alphaCutoff, 0.0, 1.0))
        discard;
  #endif
  #ifdef GE_SURFACE_DISCARD
    if (GE_SURFACE_DISCARD)
        discard;
  #endif
    // The shading path's normalization and two-sided flip, so the bake keeps the normal that the colour
    // pass shades with.
    so.normalWS = normalize(so.normalWS);
  #ifndef GE_TWO_SIDED_KEEP_NORMAL
    if (!gl_FrontFacing)
        so.normalWS = -so.normalWS;
  #endif
  #ifdef GE_SURFACE_CAPTURES_COVERAGE
    oCaptureColor = vec4(so.baseColor, clamp(so.opacity, 0.0, 1.0));
  #else
    oCaptureColor = vec4(so.baseColor, 1.0);
  #endif
    // Reverse-Z: the orthographic view's front plane is depth 1 and its back plane depth 0. A surface whose normals
    // spread writes their unnormalized mean, so the match check reads the length that its lighting reads.
  #ifdef GE_SURFACE_NORMAL_DISTRIBUTION
    oCaptureNormalDepth = vec4(so.normalWS * so.meanNormalLength, 1.0 - gl_FragCoord.z);
  #else
    oCaptureNormalDepth = vec4(so.normalWS, 1.0 - gl_FragCoord.z);
  #endif
    // The transmission share: the subsurface amount that the shading path's back-light term scales by
    // (GE_SubsurfaceTransmission), without its tint; 0 for a surface that lets no light through.
    float transmissionShare = 0.0;
  #ifdef GE_SUBSURFACE_ENABLED
    transmissionShare = clamp(so.thickness, 0.0, 1.0);
  #endif
    oCaptureSurface = vec4(clamp(so.roughness, 0.0, 1.0), clamp(so.metallic, 0.0, 1.0), clamp(so.ao, 0.0, 1.0),
                           transmissionShare);
#else // the shading path — the only one that declares oColor

    so.normalWS = normalize(so.normalWS);
    so.geometricNormalWS = dot(so.geometricNormalWS, so.geometricNormalWS) > 1e-12
        ? normalize(so.geometricNormalWS)
        : so.normalWS;
#ifndef GE_TWO_SIDED_KEEP_NORMAL
    if (!gl_FrontFacing)
    {
        so.normalWS = -so.normalWS;
        so.geometricNormalWS = -so.geometricNormalWS;
    }
#endif
#ifdef GE_COAT_NORMAL_ENABLED
    // The coat normal rides the same surface: re-normalize and apply the identical two-sided
    // flip so the coat lobe agrees with the (already-flipped) base normal on backfaces.
    so.coatNormalWS = normalize(so.coatNormalWS);
  #ifndef GE_TWO_SIDED_KEEP_NORMAL
    if (!gl_FrontFacing)
        so.coatNormalWS = -so.coatNormalWS;
  #endif
#endif
    // Default the bent normal to the shading normal; GTAO refines it below. Keeps
    // GE_EvaluateIBL's irradiance lookup identical to N on non-GTAO pipelines.
    so.bentNormalWS = so.normalWS;

    // Geometric specular AA: floor roughness by the screen-space normal variance now
    // that so.normalWS is final, before any lobe / IBL-LOD reads so.roughness.
#if defined(LIGHTING_MODEL_STANDARD_PBR) && defined(HAS_NORMAL)
    GE_ApplySpecularAA(so);
#endif

    // Coat roughening: a rough clear coat blurs the base reflection. Raise so.roughness by the
    // coat variance now (unconditional, not HAS_NORMAL-gated) before any lobe / IBL-LOD reads it.
#if defined(LIGHTING_MODEL_STANDARD_PBR) && defined(GE_CLEARCOAT_ENABLED)
    GE_ApplyCoatRoughening(so);
#endif

#if defined(GE_NORMAL_ROUGHNESS) || defined(GE_SSSR_NORMAL_ROUGHNESS)
    // Material-derived signal for SSSR / DDGI shading-normal history, written
    // AFTER the roughness modifiers so the SSR lobe matches the one the BRDF
    // and IBL actually shade with: the specular-AA floor and coat roughening
    // both widen so.roughness, and a narrower SSR lobe would re-introduce the
    // specular aliasing the AA floor exists to suppress. Normals are stored in
    // VIEW space so the stochastic intersection and denoise taps avoid a matrix
    // multiply per sample.
    vec3 sssrNormalVS = normalize(mat3(ge_viewRel) * so.normalWS);
    // .rg = octahedral view normal, .b = roughness, .a = metallic. SSR reads the
    // normal and the roughness; the DDGI glossy resolve reads the normal.
    oNormalRoughness = vec4(GE_OctEncode(sssrNormalVS), clamp(so.roughness, 0.0, 1.0),
                            clamp(so.metallic, 0.0, 1.0));
#endif

    // Per-instance receiveShadows (instance flags bit 1): when clear, the global
    // ge_ReceiveShadows makes GE_SampleShadow return fully-lit (1.0) so this mesh
    // ignores all cast shadows. The global lives in shadow_sampling.glsl, whose
    // include above is conditional — so gate on the declaration's own
    // announcement rather than on a second copy of those conditions. A variant
    // without the header has no shadow sampler to read the mask either.
#ifdef GE_RECEIVE_SHADOWS_DECLARED
    ge_ReceiveShadows = ((vInstanceFlags & 2u) != 0u) ? 1.0 : 0.0;
#endif

#if defined(ALPHA_TEST) && defined(GE_MASK_BEFORE_LIGHTING)
    if (so.opacity < clamp(Props.alphaCutoff, 0.0, 1.0))
        discard;
#endif

    // --- Evaluate lighting ---

    vec3 finalColor = vec3(0.0);
    vec3 V = normalize(si.viewDirWS);
#ifdef GE_USER_PARTICLE_LIT
    // The response maps hold the puff as seen from its +Z. Seen from behind, +Z turns toward the eye, so the
    // side toward the eye reads the front response. X and Y stay: the texels do not move in the world.
    // The eye's side decides, not gl_FrontFacing: the quad's winding differs between billboard modes.
    if (dot(so.particleBasis[2], V) < 0.0)
        so.particleBasis[2] = -so.particleBasis[2];
#endif
    float ambientMultiplier = 1.0;
    float emissiveMultiplier = 1.0;
    float outputAlpha = so.opacity;

#if defined(LIGHTING_MODEL_STANDARD_PBR) && !defined(GE_SURFACE_IS_WATER)
    // The branch is uniform: a world whose water takes no light pays the compare alone.
    if (any(greaterThan(Light.uWaterLight.xyz, vec3(0.0))))
        ge_waterLight = GE_WaterLight(Light.uWaterLight.xyz,
                                      GE_WaterDepthAbove(vPosRel + GE_ViewOrigin(), Light.uWaterLight.w,
                                                         Light.uWaterDryMin, Light.uWaterDryMax));
#endif

#ifdef LIGHTING_MODEL_STANDARD_PBR

  #ifdef FORWARD_PLUS
    // Forward+ path: traverse the cluster's light list.
    // Use view-space Z (not Euclidean distance) so cascade splits match.
    float linearDepth = (ge_viewRel * vec4(vPosRel, 1.0)).z;
    finalColor = GE_AccumulateClusteredLighting(
        so, V, vPosRel,
        gl_FragCoord.xy, linearDepth);
  #else
    // Fallback: single directional light.
    vec3 L = normalize(-Light.uLightDirWorld.xyz);
    g_BaseMultiscatter = GE_ComputeBaseMultiscatter(
        mix(GE_DielectricF0(so.specularWeight, so.specularColor, so.specularIor), so.baseColor, so.metallic),
        max(dot(so.normalWS, V), 0.0), so.roughness);
    float shadowFactor = 1.0;
    vec3 shadowTint = vec3(1.0); // glass transmittance between the light and this surface
    float cloudShadow = 1.0;     // the light the volumetric clouds let through
    vec3 sunColor = Light.uLightColorWorld.rgb * GE_WaterSunShare(ge_waterLight, L.y);
    #ifdef HAS_SHADOWS
    // Use view-space Z (not Euclidean distance) so cascade splits match.
    float viewZ = (Cam.uVRel * vec4(vPosRel, 1.0)).z;
    shadowFactor = GE_SampleShadow(vPosRel, so.geometricNormalWS, viewZ, L, gl_FragCoord.xy);
    shadowTint = ge_lastShadowTint;
    cloudShadow = ge_lastCloudShadow;
    #endif
    #ifdef GE_PARALLAX_MARCH
    // The surface's own relief shadows the primary light as its cascade shadow does.
    shadowFactor *= so.primaryLightOcclusion;
    #endif
    // Subsurface transmission takes the shadow where the light enters, not shadowFactor/shadowTint,
    // so a back-lit thin object glows through its own front. A cloud takes the light before either side.
  #ifdef GE_SUBSURFACE_ENABLED
    vec3 sunThrough = GE_SubsurfaceTransmission(so, V, L);
    #ifdef HAS_SHADOWS
      #ifdef GE_LIT_ALONG_RAY
    // A far form takes the front's shadow, as a near leaf's diffuse transmission does: the far form's own caster
    // would shadow the whole crown at the point where light enters.
    sunThrough *= ge_lastSceneShadowResult;
      #else
    // A face toward the light takes no light through, also when it casts no shadow on its own back.
    sunThrough *= 1.0 - smoothstep(0.0, 0.25, dot(so.geometricNormalWS, L));
    if (any(greaterThan(sunThrough, vec3(0.0))))
        sunThrough *= GE_SampleShadowWhereLightEnters(vPosRel, so.geometricNormalWS, viewZ, L);
      #endif
    #endif
    finalColor = GE_EvaluateSurfaceLight(so, V, L)
                 * sunColor * Light.uLightDirWorld.w * shadowFactor * shadowTint
                 + sunThrough
                 * sunColor * Light.uLightDirWorld.w * cloudShadow;
  #else
    finalColor = GE_EvaluateSurfaceLight(so, V, L)
                 * sunColor * Light.uLightDirWorld.w * shadowFactor * shadowTint
                 + GE_SubsurfaceTransmission(so, V, L)
                 * sunColor * Light.uLightDirWorld.w * cloudShadow;
  #endif
    #ifdef HAS_SHADOWS
    // Glass caustics: focused-light dapple (see GE_GlassCaustic) — gated by presence + NdotL,
    // tinted by the glass, x the shadow factor so there is no caustic in an opaque shadow, and
    // returned through the receiver's own diffuse albedo.
    finalColor += GE_GlassCaustic(vPosRel, so.normalWS, L, ge_lastGlassPresence,
                                  shadowTint, so.baseColor * (1.0 - so.metallic),
                                  sunColor, Light.uLightDirWorld.w, shadowFactor);
    #endif
    // Secondary directionals: same BRDF, additive, UNSHADOWED (cascades belong to
    // the primary only). Colors arrive premultiplied (color * intensity).
    {
        int secondaryCount = int(Light.uSecondaryCount.x);
        for (int i = 0; i < secondaryCount; ++i)
        {
            vec3 secL = normalize(-Light.uSecondaryDirs[i].xyz);
            vec3 secCol = Light.uSecondaryColors[i].rgb * GE_WaterSunShare(ge_waterLight, secL.y);
            finalColor += GE_EvaluateSurfaceLight(so, V, secL) * secCol
                        + GE_SubsurfaceTransmission(so, V, secL) * secCol;
        }
    }
  #endif
    // The share of the light that reaches the surface scales its whole response: the direct light
    // here, the ambient light and the reflections that replace part of it through ambientMultiplier.
    finalColor *= so.lightVisibility;
    ambientMultiplier = so.lightVisibility;

#elif defined(LIGHTING_MODEL_SHADOW_ONLY)
    // Shadow catcher: transparent where lit, tinted only where the directional
    // cascaded shadow map reports occlusion. Requires Blend alpha mode.
    float shadowFactorRs = 1.0;
#ifdef HAS_SHADOWS
    vec3 Lrs = normalize(-Light.uLightDirWorld.xyz);
  #ifdef FORWARD_PLUS
    float linearDepthRs = (ge_viewRel * vec4(vPosRel, 1.0)).z;
    shadowFactorRs = GE_SampleShadow(vPosRel, so.geometricNormalWS, linearDepthRs, Lrs, gl_FragCoord.xy);
  #else
    float viewZRs = (Cam.uVRel * vec4(vPosRel, 1.0)).z;
    shadowFactorRs = GE_SampleShadow(vPosRel, so.geometricNormalWS, viewZRs, Lrs, gl_FragCoord.xy);
  #endif
#endif
    float shadowOpacity = clamp(1.0 - shadowFactorRs, 0.0, 1.0) * so.opacity;
    finalColor = so.baseColor;
    outputAlpha = shadowOpacity;
    ambientMultiplier = 0.0;
    emissiveMultiplier = 0.0;

#elif defined(LIGHTING_MODEL_UNLIT)
    finalColor = so.baseColor;
#else
    finalColor = so.baseColor;
#endif

    // Shadow debug visualization: override finalColor if a debug mode is active.
    // ge_lastCascadeIndex and ge_lastShadowResult are set by GE_SampleShadow
    // inside the lighting paths above.
#ifdef HAS_SHADOWS
    {
        vec3 debugColor;
        if (GE_GetShadowDebugColor(ge_lastShadowResult, debugColor))
        {
            oColor = vec4(debugColor * GE_PreExposure(), 1.0);
#ifdef GE_REACTIVE_MASK
            oReactive = vec4(GE_ReactiveLight(oColor.rgb), 0.0, 0.0, oColor.a);
#endif
            return;
        }
    }
#endif

    // Screen-space GTAO: min the visibility into so.ao and fold the bent normal into
    // so.bentNormalWS, so the whole ambient term (diffuse, sheen, specular AO) sees it.
    // Only the GTAO variant (AO active for the view) compiles this; otherwise so.ao
    // stays the material's own occlusion map — which the ambient term applies either
    // way — and so.bentNormalWS stays the shading normal.
#if defined(LIGHTING_MODEL_STANDARD_PBR) && defined(GE_GTAO_ENABLED)
    GE_ApplyGTAO(so, si.screenUV);
#endif

    // Ambient / environment. When IBL is enabled, the split-sum environment term
    // replaces the flat analytic ambient; the IBLSet's fallback cube is ambient-
    // seeded so an unbaked scene still matches the old look (never black).
    // ambientMultiplier (0 for SHADOW_ONLY) still suppresses both paths.
#if defined(LIGHTING_MODEL_STANDARD_PBR)
  #if defined(GE_USER_PARTICLE_LIT)
    vec3 responseAmbient = vec3(0.0);
    for (int axis = 0; axis < 3; ++axis)
    {
      #ifdef GE_IBL_ENABLED
        // Each signed axis takes the sum that GE_EvaluateIBL takes along a normal: the irradiance times the
        // ambient gradient tint, plus the Ambient Light floor.
        vec3 axisDirection = so.particleBasis[axis];
        responseAmbient += (GE_SampleEnvironmentIrradiance(axisDirection, 0.0) * GE_AmbientGradientTint(axisDirection)
                            + GE_AmbientFloor(axisDirection)) * so.particlePositive[axis];
        responseAmbient += (GE_SampleEnvironmentIrradiance(-axisDirection, 0.0) * GE_AmbientGradientTint(-axisDirection)
                            + GE_AmbientFloor(-axisDirection)) * so.particleNegative[axis];
      #else
        responseAmbient += Light.uAmbient.xyz * Light.uAmbient.w * (so.particlePositive[axis] + so.particleNegative[axis]);
      #endif
    }
    finalColor += so.baseColor * responseAmbient * GE_WaterSkyShare(ge_waterLight) * (1.0 / 6.0) * ambientMultiplier;
  #elif defined(GE_IBL_ENABLED)
    finalColor += GE_EvaluateIBL(so, V, si.positionRelWS) * ambientMultiplier;
    #ifdef GE_SSSR_NORMAL_ROUGHNESS
    // RGB is the exact replaceable lobe: radiance * weight. The two alpha
    // channels carry its oct-encoded VIEW-space reflection direction, including
    // the anisotropy bend used by IBL, without adding a direction attachment.
    vec2 reflectionOct = GE_OctEncode(normalize(mat3(ge_viewRel) * ge_sssrReflectionDirection));
    oSpecularWeight = vec4(ge_sssrSpecularWeight * ambientMultiplier, reflectionOct.x);
    // Scene colour units: SSR composites this against the stored scene colour.
    oSpecularRadiance = vec4(ge_sssrIncidentRadiance * GE_PreExposure(), reflectionOct.y);
      #ifdef GE_SCENECOLOR_GRAB
    // Glass drawn before the reflections: the slices hold the opaque surface behind it, which is not in the
    // depth buffer, and a zero weight keeps the reflections from replacing that surface's probe lobe. Only this
    // slice's RGB is written (ReflectionsProvider::ApplyTransmissivePassWriteMasks).
    oSpecularWeight.rgb = vec3(0.0);
      #endif
    #endif
  #else
    finalColor += so.baseColor * so.ao * Light.uAmbient.xyz * Light.uAmbient.w * GE_WaterSkyShare(ge_waterLight)
                  * ambientMultiplier;
  #endif
#endif

    // Emissive contribution. Under an exposure weight below 1 the emission is divided by part of the
    // view's exposure; the branch is uniform per material and costs nothing at the physical default.
    vec3 emission = so.emissive;
#ifdef GE_EMISSION_FOLLOWS_EXPOSURE_WEIGHT
    float emissiveExposureWeight = GE_SURFACE_EMISSIVE_EXPOSURE_WEIGHT;
    if (emissiveExposureWeight < 1.0)
        emission *= GE_EmissiveExposureScale(emissiveExposureWeight, GE_ViewExposureScale());
#endif
    finalColor += emission * emissiveMultiplier;

    // Alpha handling.
    float alpha = outputAlpha;

#ifdef ALPHA_TEST
  #ifndef GE_MASK_BEFORE_LIGHTING
    if (alpha < clamp(Props.alphaCutoff, 0.0, 1.0))
        discard;
  #endif
    alpha = 1.0;
#elif !defined(GE_ALPHA_BLEND) && !defined(GE_SURFACE_ALPHA_TO_COVERAGE)
    // An opaque surface without an explicit coverage contract covers its pixel: texture or vertex
    // alpha has nothing to blend with. Consumers that keep this target's alpha
    // (transparent-background previews, the planar reflection weight) read it
    // as coverage.
    alpha = 1.0;
#endif

#ifdef GE_LOD_CROSSFADE
    // Independent of the alpha test above — a plain conjunction of coverage, so
    // the order does not matter. The depth-only form of this shader runs the
    // identical test, so this discard never removes a fragment whose depth the
    // prepass wrote.
    if (!GE_LodCrossfadeKeep(GE_LodFadeCodeOf(vInstanceFlags), gl_FragCoord.xy))
        discard;
#endif

#ifdef GE_SURFACE_DISCARD
    // Deferred surface discard: runs after EvaluateSurface, specular AA, lighting and IBL
    // so surviving quad lanes read valid values for every screen-space derivative above.
    if (GE_SURFACE_DISCARD)
        discard;
#endif

#ifdef GE_PARALLAX_STEPS_VIEW
    // The Parallax steps view: the height samples the view march and the self-shadow took, as a
    // palette colour at the lit colour's luminance. The reflection G-buffer's weight is zeroed so
    // screen-space reflections leave the palette colour as written.
    finalColor = GE_ParallaxStepsViewShade(finalColor, so.parallaxHeightSamples);
  #ifdef GE_SSSR_NORMAL_ROUGHNESS
    oSpecularWeight.rgb = vec3(0.0);
  #endif
#endif

    // Guard matches the ibl.glsl include condition (line ~126) so ge_sceneColor/ge_sceneDepth and
    // the eye-depth helper are always declared when this block compiles.
#if defined(GE_SCENECOLOR_GRAB) && defined(GE_IBL_ENABLED) && defined(LIGHTING_MODEL_STANDARD_PBR)
    // Glass-behind-opaque occlusion — the MSAA fallback for the hardware depth test. The dedicated
    // transmissive pass attaches the opaque depth read-only and hardware-tests against it whenever
    // that depth matches the resolved colour's sample count. Under MSAA it attaches none (the
    // multisampled depth cannot share a pass with the resolved colour, and View.DepthResolved is
    // R32F, not an attachable depth format), and only then does this block do the occluding,
    // against View.DepthResolved, which is resolved after the depth prepass. It stays compiled
    // in both cases: with the attachment bound, hardware rejects these fragments before this stage
    // runs, so the test never fires.
    // Glass is peeled from the depth prepass, so ge_sceneDepth at this
    // pixel is the OPAQUE surface; where that opaque is NEARER (reverse-Z: larger raw depth) than the
    // glass fragment, emit the opaque colour — a no-op over the loaded framebuffer (the grab IS that
    // framebuffer), so the glass vanishes behind the occluder. Only the compare SIGN matters, so
    // GE_OpaqueHidesGlass tests raw reverse-Z directly and skips two eye-depth un-projections (glass is
    // absent from the depth, so no self-occlusion).
    // NOTE: this no-op is exact for a SINGLE glass layer (dst == grab). Overlapping transmissive is
    // order-dependent — the pass sorts nothing and writes no depth — so a partially-occluded
    // stack reads approximately; accepted until stacked glass is a target.
    // The grab is already stored at P, so it bypasses the multiply below.
    {
        float sceneRaw = texelFetch(ge_sceneDepth, ivec2(gl_FragCoord.xy), 0).r;
        if (GE_OpaqueHidesGlass(sceneRaw, gl_FragCoord.z))
        {
            oColor = vec4(texelFetch(ge_sceneColor, ivec2(gl_FragCoord.xy), 0).rgb, alpha);
            return;
        }
    }
#endif

#if defined(GE_FORWARD_FOG) && !defined(GE_PARALLAX_STEPS_VIEW)
    // The fog in front of this surface, after its lighting and emission, on the radiance it writes.
    {
        GE_ForwardFog fog = GE_EvaluateForwardFog(vPosRel, gl_FragCoord.xy * ge_screenSize.zw);
  #if defined(GE_IBL_TRACKS_GRAB)
        // Glass: the scene grab seen through it already carries the fog of what is behind it, so
        // only the glass's own radiance takes this fog, and the fog's light only as far as the
        // glass hides the grab.
        vec3 grabRadiance = ge_iblGrabRadiance * ambientMultiplier;
        finalColor = GE_ApplyForwardFog(finalColor - grabRadiance, alpha,
                                        vec3(1.0) - ge_iblGrabThroughput * ambientMultiplier, fog) +
                     grabRadiance;
  #else
        finalColor = GE_ApplyForwardFog(finalColor, alpha, vec3(1.0), fog);
  #endif
  #ifdef GE_SSSR_NORMAL_ROUGHNESS
        // The reflection the screen-space pass adds later replaces part of this surface's own
        // radiance, so it takes the same fog: the composite's weight carries the transmittance.
        oSpecularWeight.rgb *= fog.Transmittance;
  #endif
  #ifdef GE_CLOUDS_IN_FRONT
    #if defined(GE_IBL_TRACKS_GRAB)
        // Glass does not blend: beyond the clouds it keeps the pixel as loaded by the share they hide.
        finalColor = GE_GlassBehindClouds(vPosRel, gl_FragCoord.xy * ge_screenSize.zw, finalColor,
                                          texelFetch(ge_sceneColor, ivec2(gl_FragCoord.xy), 0).rgb / GE_PreExposure());
    #else
        GE_ApplyCloudsInFront(vPosRel, gl_FragCoord.xy * ge_screenSize.zw, finalColor, alpha);
    #endif
  #endif
    }
#endif

    // finalColor is absolute scene-linear radiance; scene colour stores it at P.
    oColor = vec4(finalColor * GE_PreExposure(), alpha);
#ifdef GE_REACTIVE_MASK
    oReactive = vec4(GE_ReactiveLight(oColor.rgb), 0.0, 0.0, oColor.a);
#endif
#endif // GE_DEPTH_ONLY_FRAGMENT || GE_MOTION_VECTORS, GE_SURFACE_CAPTURE, the shading path
}
