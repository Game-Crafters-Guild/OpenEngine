#pragma once

// ShaderVariantKey: encodes the combination of vertex format, material
// properties, and rendering mode that together select a unique shader variant.
//
// Lighting model is a StringId (FNV-1a hash of the model name string).
// Adding a new lighting model (e.g. "Toon") requires no C++ code changes —
// just a new GLSL include and a .material file referencing it.

#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"
#include "Types/Fnv1a.h"
#include "Types/StringId.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace Rendering
{

// Every copy of a keyword set (a signature, a sort key, a hash input, a log
// line) carries the whole 64-bit field: a narrower copy merges two variants
// that differ only in the bits it drops.
enum class MaterialKeyword : uint64_t
{
    None = 0,

    AlphaTest    = 1ull << 0,  // Alpha masking (discard)
    AlphaBlend   = 1ull << 1,  // Transparent blending: the adapter outputs the surface opacity as alpha (an opaque variant outputs full coverage)
    DoubleSided  = 1ull << 2,  // No backface culling (render-state only, not a SPIR-V variant)
    Instanced    = 1ull << 3,  // Instance-data driven (SSBO fetch vs push constants)
    HasVertexMod       = 1ull << 4,  // Simple vertex modifier (vec3 ModifyVertex)
    ForwardPlus        = 1ull << 5,  // Clustered Forward+ lighting (vs single-light fallback)
    // bit 6 retired (was Bindless): material params + textures are always
    // bindless (shared MaterialParams SSBO), so there is no non-bindless variant.
    Shadows            = 1ull << 7,  // Cascaded shadow map sampling enabled
    HasVertexOutputMod = 1ull << 8,  // Extended vertex output modifier (inout VertexOutput ModifyVertex)
    ProceduralVertexOutput = 1ull << 9, // Vertex output modifier owns draw/instance indexing
    IBL                = 1ull << 10, // Image-based lighting (environment irradiance + specular) enabled
    ClearCoat          = 1ull << 11, // Additive clear-coat lobe on StandardPBR (per-material opt-in)
    Sheen              = 1ull << 12, // Additive Charlie sheen lobe on StandardPBR (per-material opt-in)
    Anisotropy         = 1ull << 13, // Anisotropic GGX reshape of the StandardPBR base lobe (per-material opt-in)
    Subsurface         = 1ull << 14, // Additive NdotL-independent translucency on StandardPBR (per-material opt-in)
    DepthOnlyFragment  = 1ull << 15, // Depth/shadow variant that needs a FRAGMENT stage to decide coverage and attaches NO colour target: the body runs the discards (ALPHA_TEST for a Mask material, GE_LOD_CROSSFADE for a fading tail) and nothing else. It forfeits early-Z on every draw it is compiled into, so the recorder sets it per DRAW SEGMENT, never per pass
    Transmission       = 1ull << 16, // Refractive dielectric (glass) lobe on StandardPBR (per-material opt-in)
    SceneColorGrab     = 1ull << 17, // Pass keyword (transmissive pass only): the post-opaque scene-colour grab is bound (ge_sceneColor), selecting screen-space refraction over the env-cube fallback
    TransmissionThick  = 1ull << 18, // Two-surface (sphere-proxy) thick refraction: walks so.refractionDistance (uParams16.x, world units) through the glass for crystal-ball lensing instead of the single-tap thin bend (implies Transmission)
    DepthOnlyTransmissionColor = 1ull << 19, // Depth/shadow fragment variant (glass-only light-space pass): outputs the glass tint (transmissionColor*weight) into the per-cascade transmittance array for translucent shadows
    GTAO               = 1ull << 20, // Pass keyword (set per-view only when an AO PostProcessVolume is active): the StandardPBR variant declares ge_gtao (set-0 b27) and runs GE_ApplyGTAO, which min()s the screen-space visibility into the surface occlusion; without it, non-AO pipelines pay no fetch and the ambient shades from the material's occlusion map alone (the multi-bounce response is variant-independent)
    Iridescence        = 1ull << 21, // Thin-film interference on the StandardPBR specular Fresnel (per-material opt-in); uParams17 drives film thickness (nm) / IOR / weight
    Fuzz               = 1ull << 22, // Additive Charlie fuzz lobe layered OVER the clear-coat (per-material opt-in); the outermost OpenPBR fuzz layer, distinct from the under-coat Sheen lobe. uParams20 drives fuzzColor / fuzzRoughness
    CoatNormal         = 1ull << 23, // Clear-coat normal map (per-material opt-in): samples coatNormalMap (slot 5) and shades the coat lobe about its own normal while the base keeps the geometry/base normal. Only meaningful alongside ClearCoat; a no-op otherwise.
    CustomVertexShader = 1ull << 24, // Fully-procedural geometry (CBT/LEB, GPU-driven): the vertex modifier supplies all vertex data, there is no vertex buffer. Forces vertexFlags->None, emits CUSTOM_VERTEX_SHADER, routes ge_FetchInstanceData to an identity stub. Always pairs with HasVertexOutputMod (never the simple HasVertexMod form).
    RTShadowMask       = 1ull << 25, // Pass keyword (set per-view only when the RayTraced directional-shadow-mode ray-query lane produced a mask this frame): GE_SampleShadow declares ge_rtShadowMask (set-0 b28) and returns the ray-traced factor instead of cascade sampling; without the keyword the branch compiles out — the variant is bit-identical to the pre-RT shader
    SSSRNormalRoughness = 1ull << 26, // Pass keyword (set per-view only when a PostProcessVolume makes SSSR active): the forward opaque adapter grows three MRT outputs — location 1 (octahedral view normal + roughness + metallic), location 2 (base-lobe specular weight) and location 3 (incident radiance); their alpha channels carry the reflection direction — feeding the screen-space reflection G-buffer. Without the keyword the adapter declares location 0 alone and the variant is bit-identical to the pre-SSSR shader
    LodCrossfade       = 1ull << 27, // Pass keyword, selected per DRAW SEGMENT (BatchDrawRange::Segments marks the crossfade tails; never set view-wide): the vertex adapter unpacks the scatter's per-record fade code and the forward adapter dithers against it, so a level transition dissolves instead of popping. BOTH the depth prepass and the colour pass set it on a tail segment — the shared GE_LodCrossfadeKeep (Includes/lod_crossfade.glsl) is what makes early-Z admit exactly the fragments the colour pass keeps. Only tail records carry a non-zero fade code, and the dither's discard forfeits early-Z on every draw it is compiled into — so heads and forward contributors must never receive it. Without the keyword neither the unpack nor the discard is in the SPIR-V and the variant is bit-identical to the pre-crossfade shader
    DDGI               = 1ull << 28, // Pass keyword (set per-view only when a DDGIVolume component resolved for the view's world): the forward adapter declares the DDGI probe atlas + volume UBO (Includes/ddgi_probes.glsl, set-0 b29/b30) and ibl.glsl folds GE_SampleDDGIIrradiance into the diffuse ambient term; without the keyword neither binding nor the extra sample is in the SPIR-V and the variant is bit-identical to the pre-DDGI shader
    ScreenSpaceShadows = 1ull << 29, // Pass keyword (set per-view only when the view's shadow settings enable screen-space shadows AND the feature produced a mask for this view this frame): GE_SampleShadow declares ge_screenSpaceShadowMask (set-0 b48) and combines the packed depth-validated visibility with the cascade or ray-traced factor; without the keyword neither the binding nor the extra sample is in the SPIR-V and the variant is bit-identical to the pre-contact shader
    MotionVectors      = 1ull << 30, // Pass keyword (set per draw by the producer that writes the motion target): the vertex stage evaluates the vertex modifier at BOTH deformation endpoints — this frame's InstanceData and ge_PreviousEndpoint()'s — projects the previous one through its unjittered view-projection (set-0 b45) and emits that clip position packed into free components of locations 0/2/15, so the variant takes no varying location beyond the 16 every other variant stays inside; the fragment stage recovers the current endpoint from gl_FragCoord, runs the depth-only coverage discard and writes the viewport-space motion delta to ONE colour target instead of shading. Only meaningful alongside a vertex-modifier keyword: a rigid surface's motion comes from the mover lane. Mutually exclusive with DepthOnlyFragment and DepthOnlyTransmissionColor (different attachment shapes; the adapter refuses both by name) and it drops SSSRNormalRoughness and NormalRoughness, which describe the shading path's G-buffer. Without the keyword neither endpoint nor output is in the SPIR-V and the variant is bit-identical to the pre-motion shader
    Parallax           = 1ull << 31, // Relief march, per material and never authored: ApplyParallaxKeyword (MaterialKeywordDerivation.h) derives it from a bound heightMap on a surface that declares one. The standard surface runs Includes/parallax_occlusion.glsl and samples every map at the displaced UV with explicit gradients. Only the shading shapes and the depth-offset prepass march (GE_PARALLAX_MARCH); the other depth-only shapes, the motion and the glass-tint shapes decide coverage on the polygon. Without the keyword none of it is in the SPIR-V and the variant is bit-identical to the pre-parallax shader
    ParallaxStepsView  = 1ull << 32, // Pass keyword, a debug view (set on the world pass of a Scene View whose Parallax steps view is on; NarrowColorPassKeywords drops it for every material without Parallax, so only the marching variants recompile): the shading path draws the height samples its view march and self-shadow took (Includes/parallax_steps_view.glsl), a palette colour at the lit colour's luminance, in place of the lit colour. Never cooked or prewarmed. Without the keyword none of it is in the SPIR-V and the variant is bit-identical to the pre-view shader
    ParallaxDepthOffset = 1ull << 33, // Pass keyword, set per draw (ChooseDepthHeadPipeline and the world pass, WorldPassReliefDepthKeywords; never for a material without Parallax or SurfaceShadesAlongRay, never under the compatibility profile): the variant writes the depth of the relief hit along the view ray, layout(depth_less) gl_FragDepth, clamp(z', 0, f), where f is the least depth of the pixel's samples on the polygon (GE_ParallaxSampleFloor; z in a single-sampled view). The camera prepass sets it with DepthOnlyFragment; the world pass sets it on the colour pass when no prepass wrote this view's depth (the exact writer), or with ParallaxDepthTolerance when the depth it wrote cannot be read. A directional cascade sets it only with DirectionalCascade, for a material shaded along the view ray; every other shadow pass and material casts the flat polygon. Without the keyword neither depth_less nor gl_FragDepth is in the SPIR-V and the variant is bit-identical to the pre-offset shader
    ParallaxDepthFromPrepass = 1ull << 34, // Pass keyword, the colour pass of a parallax material after a camera prepass that wrote the relief depth, with that depth attached read-only: the variant does not march. It reads the depth the prepass wrote at its pixel (ge_prepassDepth, set-0 b49), rebuilds the relief hit from it (Includes/parallax_depth.glsl), and discards where that depth is something else in front of the relief. It tests at the depth it read (layout(depth_less) gl_FragDepth, one value per pixel as the prepass wrote it) and its pipeline writes no depth. Both passes agree on the hit by construction
    ParallaxPrepassDepthMultisample = 1ull << 35, // Pass keyword, beside ParallaxDepthFromPrepass when the depth is multisampled: ge_prepassDepth is a sampler2DMS and the hit comes from the farthest covered sample, the one the relief wrote
    ParallaxDepthTolerance = 1ull << 36, // Pass keyword, beside ParallaxDepthOffset on the colour pass of a view whose prepass wrote the relief depth but whose world pass keeps depth writable, so it cannot read it (forward contributors that draw no prepass depth): the colour variant marches, writes no depth (its pipeline's depth write is off) and tests at min(f, z' + margin), one march step of depth plus 2^-20 relative, so a march that lands a step from the prepass's leaves no hole
    DiffuseTransmission = 1ull << 37, // Diffuse transmission through a thin surface on StandardPBR (per-material opt-in, set by the engine code that registers the material): the diffuse lobe gives so.diffuseTransmission of its light to the far face, which every light behind the surface lights with so.diffuseTransmissionAlbedo (GE_DiffuseTransmissionFarFace). Shading path only; the ambient term keeps the whole diffuse albedo
    HeightFog          = 1ull << 38, // Pass keyword (set per view only when the view's height fog is active, IsHeightFogActive, and its graph uploads the HeightFogParams buffer): every shading variant fogs its own radiance by its own distance (Includes/height_fog_term.glsl: HeightFogParams at set-0 b52, ge_skyBackdrop b53), weighted by its blend (the blend keywords below). Without the keyword neither binding nor term is in the SPIR-V and the variant is bit-identical to the unfogged shader
    VolumetricFog      = 1ull << 39, // Pass keyword (set on the late transparents and the glass pass of a view whose volumetric fog published its froxel volume; NarrowColorPassKeywords keeps it only for blended and transmissive materials): the shading variant takes the volumetric fog by its own distance from that volume (Includes/volumetric_fog_forward.glsl: VolumetricFogParams at set-0 b54, ge_volumetricFog b55, ge_volumetricFogIrradiance b56), before the height fog. Those passes draw after the volumetric fog composite, which fogs everything drawn before them by the opaque depth. Without the keyword none of it is in the SPIR-V
    PremultipliedBlend = 1ull << 40, // Derived per material, never authored (ApplyAlphaModeKeywords, from ClassifyBlendComposite): a Blend material composited as premultiplied over (One, OneMinusSrcAlpha). The fog adds its in-scatter scaled by the output alpha. Read only under HeightFog or VolumetricFog
    AdditiveBlend      = 1ull << 41, // Derived like PremultipliedBlend: a Blend material added onto what is behind it (destination factor One). The fog only fades it toward black, its blend's identity: no in-scatter, which every overlapping sprite would add again. Read only under HeightFog or VolumetricFog
    MultiplyBlend      = 1ull << 42, // Derived like PremultipliedBlend: a Blend material that multiplies what is behind it (DstColor, Zero or Zero, SrcColor). The fog fades its colour toward 1, its blend's identity. Read only under HeightFog or VolumetricFog
    UnfoggedBlend      = 1ull << 43, // Derived like PremultipliedBlend: a Blend material whose blend has no identity colour to fade toward (Min, Max, the subtractions, and every other factor pair): the fog leaves it as it is. Read only under HeightFog or VolumetricFog
    VolumetricClouds   = 1ull << 44, // Pass keyword (set on the late transparents, and on the glass of a node that names an output, of a view whose volumetric clouds composited this frame, drawn after that composite; NarrowColorPassKeywords keeps it only for blended and transmissive materials): a blended surface beyond the clouds' mean distance at its pixel takes the clouds' transmittance on its contribution, and glass there keeps the pixel it was loaded with by the share the clouds hide, so the clouds stand in front of both (Includes/forward_fog.glsl: ge_volumetricClouds at set-0 b57). A nearer surface is drawn over the clouds. Without the keyword neither binding nor test is in the SPIR-V
    SurfaceInputsAtPixelCenter = 1ull << 45, // Per material, set by the engine code that registers it (the CBT terrain): the forward adapter interpolates the surface inputs at the pixel center instead of the centroid (GE_SURFACE_INPUTS_AT_PIXEL_CENTER). Set for a surface whose inputs are continuous across its triangles: a partly covered MSAA pixel then reads its fields at the same place as a covered one
    UV1Crossfade       = 1ull << 46, // Per material (enableUV1Crossfade): a mesh with a second UV and a vertex color mixes the albedo, metallic-roughness, occlusion and normal maps sampled at uv1 by the vertex alpha (GE_UV1_CROSSFADE). The vertex alpha is then a weight, not an opacity. The spline paving's seam bands set it
    SkyLightSphere     = 1ull << 47, // Pass keyword (set on the colour passes that carry IBL in a view of a spherical planet whose share of the planet light is over 0: its camera more than 125 m over the ground, ImageBasedLightingFeature::DecideSkyLightPassKeyword; the share, ge_skyLight.x of the per-view block, mixes the plain light into it under 250 m): the shading variant compiles the sphere's sky light (Includes/sky_light.glsl: the point's frame, the table rows, the night sky) and declares the table at the end of the environment block. The variant compiles no flat planet's sky light. Never set with SkyLightFlatHeight
    SkyLightFlatHeight = 1ull << 48, // Pass keyword (set on the colour passes that carry IBL while the environment block holds a flat planet's sky light, that is while its SkyEnvironment turns IblHeightCorrection on, ImageBasedLightingFeature::DecideSkyLightPassKeyword): the shading variant compiles the flat planet's sky light by height (Includes/sky_light.glsl: the height column) and declares the sky light fields of the environment block. Without it or SkyLightSphere the variant reads the cubes as they are and declares the block without any sky light field
    SurfaceCapture     = 1ull << 49, // Pass keyword (set only by the far representation's bake, FarRepresentationBaker): the colour variant writes the surface's own channels to three targets instead of shading (GE_SURFACE_CAPTURE): base colour and coverage, the normal and the depth from the view's front, and roughness, metallic, occlusion and the transmission share. It runs the material's EvaluateSurface, its alpha test and the two-sided flip of the shading path, and no lighting: the variant composes without FORWARD_PLUS, HAS_SHADOWS, GE_IBL_ENABLED, GTAO, DDGI, the shadow masks, the SSSR G-buffer and the fog, whatever the material and the pass carry. Mutually exclusive with DepthOnlyFragment, MotionVectors and DepthOnlyTransmissionColor (the adapter refuses each pair by name)
    SurfaceShadesAlongRay = 1ull << 50, // Per material, set by the engine code that registers it (the far form's material, FarFormMaterial): the surface's shaded point lies behind its polygon on the view ray, and the surface reports the distance as SurfaceOutput.depthOffset (GE_SURFACE_SHADES_ALONG_RAY). The material writes that depth as a parallax material writes its relief's (WritesReliefDepth: the depth-offset prepass, the exact colour writer, the tolerant colour test), and its shading variants light, shadow and fog the shaded point instead of the polygon. It never reads the prepass's depth and draws no deformation motion: the camera's motion over the written depth is its motion. Without the keyword none of it is in the SPIR-V
    DirectionalCascade = 1ull << 51, // Pass keyword, set per draw by ChooseDepthHeadPipeline on the directional shadow cascade head of a material shaded along the view ray (SurfaceShadesAlongRay), with DepthOnlyFragment and ParallaxDepthOffset, never under the compatibility profile: the pass binds identity view and projection and the cascade's orthographic light view-projection in Cam.uVPRel, so the surface takes its axes and the adapter its depth scale from Cam.uVPRel (GE_DIRECTIONAL_CASCADE). The far form's card turns to the light and writes the depth of its stored surface, pushed away from the light. Without the keyword none of it is in the SPIR-V
    NormalRoughness    = 1ull << 52, // Pass keyword (set per-view when the world pass attaches the shading-normal slice alone — DDGI shading-normal history on a multisampled view or on a single-sample view with SSSR inactive): the forward adapter grows one MRT output — location 1 (octahedral view normal + roughness + metallic) — and omits the specular slices (locations 2 and 3). Without the keyword (and without SSSRNormalRoughness) the adapter declares location 0 alone
    ReactiveMask       = 1ull << 53, // Pass keyword (set per-view on the late transparent pass when the view resolves with TAA, TemporalReactiveMask): the forward adapter grows one output, location 1, the luminance of the colour it writes with the colour's alpha (GE_REACTIVE_MASK, reactive_mask.glsl); the pipeline blends it with the colour's blend. Exclusive with SSSRNormalRoughness, NormalRoughness and SceneColorGrab (the adapter refuses them by name). Without the keyword the adapter declares location 0 alone
};

inline constexpr MaterialKeyword operator|(MaterialKeyword a, MaterialKeyword b)
{
    return static_cast<MaterialKeyword>(static_cast<uint64_t>(a) | static_cast<uint64_t>(b));
}

inline constexpr MaterialKeyword operator&(MaterialKeyword a, MaterialKeyword b)
{
    return static_cast<MaterialKeyword>(static_cast<uint64_t>(a) & static_cast<uint64_t>(b));
}

inline constexpr MaterialKeyword operator~(MaterialKeyword a)
{
    return static_cast<MaterialKeyword>(~static_cast<uint64_t>(a));
}

inline constexpr MaterialKeyword& operator|=(MaterialKeyword& a, MaterialKeyword b)
{
    a = a | b;
    return a;
}

inline constexpr bool HasKeyword(MaterialKeyword flags, MaterialKeyword test)
{
    return (flags & test) == test;
}

// Well-known lighting model StringId constants.
namespace LightingModel
{
    inline const StringId kUnlit       = HashStringId("unlit");
    inline const StringId kStandardPBR = HashStringId("standardpbr");
    inline const StringId kClearCoat   = HashStringId("clearcoat");
    inline const StringId kShadowOnly  = HashStringId("shadowonly");

    // The one spelling of each model a material names. The material parse gives a name that
    // matches one of these in any case this spelling, and the LIGHTING_MODEL_* define comes from it.
    inline constexpr std::string_view kStandardPBRName = "StandardPBR";
    inline constexpr std::string_view kUnlitName       = "Unlit";
    inline constexpr std::string_view kShadowOnlyName  = "ShadowOnly";
    inline constexpr std::array<std::string_view, 3> kNames{kStandardPBRName, kUnlitName, kShadowOnlyName};
}

// Order-independent, non-cancelling combine of a material's enabled user-keyword
// StringIds. Keywords are a SET: de-duplicate + sort so ["A","B"] == ["B","A"],
// then fold with an FNV-1a-style mixer. Raw XOR is forbidden — duplicates would
// cancel ({A,A} == {}), and at the 8-keyword cap structural degeneracy, not
// random collision, is the real risk.
inline uint64_t CombineUserKeywordHash(std::vector<uint64_t> keywordIds)
{
    std::sort(keywordIds.begin(), keywordIds.end());
    keywordIds.erase(std::unique(keywordIds.begin(), keywordIds.end()), keywordIds.end());
    uint64_t h = 1469598103934665603ULL; // FNV-1a offset basis
    for (uint64_t id : keywordIds)
    {
        h ^= id;
        h *= 1099511628211ULL; // FNV-1a prime
        h ^= (h >> 29);        // extra avalanche so set structure does not survive
    }
    return keywordIds.empty() ? 0ULL : h;
}

struct ShaderVariantKey
{
    VertexAttributeFlags vertexFlags = VertexAttributeFlags::None;
    MaterialKeyword materialKeywords = MaterialKeyword::None;
    StringId lightingModel = LightingModel::kUnlit;
    // Separate lane for OPEN, author-minted keyword names (§2). The engine
    // MaterialKeyword bitfield is closed; user keywords cannot map onto fixed
    // bits, so their order-independent set hash rides here. Zero when none.
    uint64_t userKeywordHash = 0;

    bool operator==(const ShaderVariantKey& other) const
    {
        return vertexFlags == other.vertexFlags
            && materialKeywords == other.materialKeywords
            && lightingModel == other.lightingModel
            && userKeywordHash == other.userKeywordHash;
    }

    uint64_t Hash() const
    {
        // Every field enters whole through the combine, so no field shifts
        // another's high bits out of the 64-bit result.
        uint64_t h = static_cast<uint64_t>(vertexFlags);
        h = Hashing::HashCombine(h, static_cast<uint64_t>(materialKeywords));
        h = Hashing::HashCombine(h, static_cast<uint64_t>(lightingModel));
        h = Hashing::HashCombine(h, userKeywordHash);
        // The compat profile is process-wide. Its on-disk cache entries fork
        // through the GE_COMPAT_PROFILE define (GenerateDefines), not through
        // this hash; folding it here only keeps a compat key's hash and its
        // stand-in material path apart from the desktop key's.
        if (IsCompatShaderProfile())
            h ^= 0xC0FFEEULL + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
        return h;
    }
};

// Apply the customVertexShader clamp to a variant key. Fully-procedural
// geometry (CBT/LEB, GPU-driven) has no vertex buffer, so force the layout to
// None, emit CUSTOM_VERTEX_SHADER, and pin the extended-output modifier form —
// the simple HAS_VERTEX_MODIFIER path assumes mesh attributes. Single source of
// truth for the clamp: every site that builds a key for a procedural material
// calls this rather than open-coding the three fields.
//
// What keeps the two modifier defines from co-emitting is
// ApplyVertexModifierKeyword (MaterialKeywordDerivation.h), which clears both
// bits before setting one; this clamp only overrides its answer for procedural
// geometry, and only for the materials that opt in.
inline void ApplyCustomVertexShaderClamp(ShaderVariantKey& key)
{
    key.vertexFlags = VertexAttributeFlags::None;
    key.materialKeywords = (key.materialKeywords & ~MaterialKeyword::HasVertexMod)
                         | MaterialKeyword::CustomVertexShader
                         | MaterialKeyword::HasVertexOutputMod;
}

// The define of each vertex attribute set, in emission order. A row emits when the key has every flag of its mask.
struct VertexAttributeDefine
{
    VertexAttributeFlags Flags;
    std::string_view Name;
};
inline constexpr auto kVertexAttributeDefines = std::to_array<VertexAttributeDefine>({
    {VertexAttributeFlags::HasPosition, "HAS_POSITION"},
    {VertexAttributeFlags::HasNormal, "HAS_NORMAL"},
    {VertexAttributeFlags::HasUV0, "HAS_UV0"},
    {VertexAttributeFlags::HasTangent, "HAS_TANGENT"},
    {VertexAttributeFlags::HasUV1, "HAS_UV1"},
    {VertexAttributeFlags::HasUV2, "HAS_UV2"},
    {VertexAttributeFlags::HasUV3, "HAS_UV3"},
    {VertexAttributeFlags::HasUV4, "HAS_UV4"},
    {VertexAttributeFlags::HasUV5, "HAS_UV5"},
    {VertexAttributeFlags::HasUV6, "HAS_UV6"},
    {VertexAttributeFlags::HasUV7, "HAS_UV7"},
    {VertexAttributeFlags::HasColor, "HAS_COLOR"},
    {VertexAttributeFlags::Skinned, "SKINNED"},
    {VertexAttributeFlags::HasJoints1 | VertexAttributeFlags::HasWeights1, "SKINNED_8"},
});

// The keys that drop a keyword's define. A key that shades nothing (a depth-only, a motion or a surface-capture key)
// has no shading outputs, so it drops the Shading rows. A surface-capture key lights nothing, so it also drops the
// Lighting rows.
enum class MaterialDefineScope : uint8_t
{
    Always,
    Shading,
    Lighting,
};

// The define of each material keyword, in emission order; a keyword can have more than one row.
struct MaterialKeywordDefine
{
    MaterialKeyword Keyword;
    std::string_view Name;
    MaterialDefineScope Scope = MaterialDefineScope::Always;
};
inline constexpr auto kMaterialKeywordDefines = std::to_array<MaterialKeywordDefine>({
    {MaterialKeyword::AlphaTest, "ALPHA_TEST"},
    {MaterialKeyword::AlphaBlend, "GE_ALPHA_BLEND"},
    {MaterialKeyword::Instanced, "GE_INSTANCED"},
    {MaterialKeyword::HasVertexMod, "HAS_VERTEX_MODIFIER"},
    {MaterialKeyword::HasVertexOutputMod, "HAS_VERTEX_OUTPUT_MODIFIER"},
    {MaterialKeyword::HasVertexOutputMod, "HAS_NORMAL"}, // the output modifier always writes a normal
    {MaterialKeyword::ProceduralVertexOutput, "GE_PROCEDURAL_VERTEX_OUTPUT"},
    {MaterialKeyword::ForwardPlus, "FORWARD_PLUS", MaterialDefineScope::Lighting},
    {MaterialKeyword::Shadows, "HAS_SHADOWS", MaterialDefineScope::Lighting},
    {MaterialKeyword::IBL, "GE_IBL_ENABLED", MaterialDefineScope::Lighting},
    {MaterialKeyword::ClearCoat, "GE_CLEARCOAT_ENABLED"},
    {MaterialKeyword::Sheen, "GE_SHEEN_ENABLED"},
    {MaterialKeyword::Anisotropy, "GE_ANISOTROPY_ENABLED"},
    {MaterialKeyword::Subsurface, "GE_SUBSURFACE_ENABLED"},
    {MaterialKeyword::DiffuseTransmission, "GE_DIFFUSE_TRANSMISSION_ENABLED"},
    {MaterialKeyword::SurfaceInputsAtPixelCenter, "GE_SURFACE_INPUTS_AT_PIXEL_CENTER"},
    {MaterialKeyword::SurfaceShadesAlongRay, "GE_SURFACE_SHADES_ALONG_RAY"},
    {MaterialKeyword::DirectionalCascade, "GE_DIRECTIONAL_CASCADE"},
    {MaterialKeyword::DepthOnlyFragment, "GE_DEPTH_ONLY_FRAGMENT"},
    {MaterialKeyword::Transmission, "GE_TRANSMISSION_ENABLED"},
    {MaterialKeyword::SceneColorGrab, "GE_SCENECOLOR_GRAB"},
    {MaterialKeyword::TransmissionThick, "GE_TRANSMISSION_THICK"},
    {MaterialKeyword::DepthOnlyTransmissionColor, "GE_GLASS_SHADOW_COLOR"},
    {MaterialKeyword::GTAO, "GE_GTAO_ENABLED", MaterialDefineScope::Lighting},
    {MaterialKeyword::RTShadowMask, "GE_RT_SHADOW_MASK_ENABLED", MaterialDefineScope::Lighting},
    {MaterialKeyword::ScreenSpaceShadows, "GE_SCREEN_SPACE_SHADOWS_ENABLED", MaterialDefineScope::Lighting},
    // The SSSR G-buffer outputs sit beside the shading output; NormalRoughness writes location 1 alone.
    {MaterialKeyword::SSSRNormalRoughness, "GE_SSSR_NORMAL_ROUGHNESS", MaterialDefineScope::Shading},
    {MaterialKeyword::NormalRoughness, "GE_NORMAL_ROUGHNESS", MaterialDefineScope::Shading},
    {MaterialKeyword::ReactiveMask, "GE_REACTIVE_MASK", MaterialDefineScope::Shading},
    {MaterialKeyword::Iridescence, "GE_IRIDESCENCE_ENABLED"},
    {MaterialKeyword::Fuzz, "GE_FUZZ_ENABLED"},
    {MaterialKeyword::CoatNormal, "GE_COAT_NORMAL_ENABLED"},
    {MaterialKeyword::UV1Crossfade, "GE_UV1_CROSSFADE"},
    {MaterialKeyword::CustomVertexShader, "CUSTOM_VERTEX_SHADER"},
    {MaterialKeyword::LodCrossfade, "GE_LOD_CROSSFADE"},
    {MaterialKeyword::DDGI, "GE_DDGI_ENABLED", MaterialDefineScope::Lighting},
    {MaterialKeyword::MotionVectors, "GE_MOTION_VECTORS"},
    {MaterialKeyword::SurfaceCapture, "GE_SURFACE_CAPTURE"},
    {MaterialKeyword::Parallax, "GE_PARALLAX_ENABLED"},
    {MaterialKeyword::ParallaxStepsView, "GE_PARALLAX_STEPS_VIEW_ENABLED"},
    {MaterialKeyword::ParallaxDepthOffset, "GE_PARALLAX_DEPTH_OFFSET"},
    {MaterialKeyword::ParallaxDepthFromPrepass, "GE_PARALLAX_DEPTH_FROM_PREPASS"},
    {MaterialKeyword::ParallaxPrepassDepthMultisample, "GE_PARALLAX_PREPASS_DEPTH_MULTISAMPLE"},
    {MaterialKeyword::ParallaxDepthTolerance, "GE_PARALLAX_DEPTH_TOLERANCE"},
    {MaterialKeyword::HeightFog, "GE_HEIGHT_FOG", MaterialDefineScope::Shading},
    {MaterialKeyword::VolumetricFog, "GE_VOLUMETRIC_FOG_FORWARD", MaterialDefineScope::Shading},
    {MaterialKeyword::VolumetricClouds, "GE_CLOUDS_IN_FRONT", MaterialDefineScope::Shading},
    {MaterialKeyword::SkyLightSphere, "GE_SKY_LIGHT_SPHERE", MaterialDefineScope::Shading},
    {MaterialKeyword::SkyLightFlatHeight, "GE_SKY_LIGHT_FLAT_HEIGHT", MaterialDefineScope::Shading},
    {MaterialKeyword::PremultipliedBlend, "GE_BLEND_PREMULTIPLIED"},
    {MaterialKeyword::AdditiveBlend, "GE_BLEND_ADDITIVE"},
    {MaterialKeyword::MultiplyBlend, "GE_BLEND_MULTIPLY"},
    {MaterialKeyword::UnfoggedBlend, "GE_BLEND_UNFOGGED"},
});

// The defines that the device's capabilities select (ShaderProfileDefines.h). GenerateDefines adds each one only to
// the keys that read it.
inline constexpr std::string_view kCompatProfileDefine = "GE_COMPAT_PROFILE";
inline constexpr std::string_view kInterpolationFunctionsDefine = "GE_INTERPOLATION_FUNCTIONS";
inline constexpr std::string_view kClipDistanceDefine = "GE_CLIP_DISTANCE";
inline constexpr std::string_view kFragmentQuadOperationsDefine = "GE_FRAGMENT_QUAD_OPERATIONS";
inline constexpr auto kDeviceDefines = std::to_array<std::string_view>(
    {kCompatProfileDefine, kInterpolationFunctionsDefine, kClipDistanceDefine, kFragmentQuadOperationsDefine});

// The device shader inputs: the capabilities whose define reaches only the keys that read it (the compat profile's
// reaches every key). A mask holds one bit for each: the inputs a key reads, or the inputs a device has.
using DeviceShaderInputMask = uint8_t;
inline constexpr DeviceShaderInputMask kInterpolationFunctionsInput = 1u << 0;
inline constexpr DeviceShaderInputMask kClipDistancesInput = 1u << 1;
inline constexpr DeviceShaderInputMask kFragmentQuadOperationsInput = 1u << 2;

struct DeviceShaderInput
{
    DeviceShaderInputMask Bit;
    std::string_view Define;
    // The capability as a log line names it.
    std::string_view Capability;
};

// In the order GenerateDefines adds their defines.
inline constexpr auto kDeviceShaderInputs = std::to_array<DeviceShaderInput>({
    {kInterpolationFunctionsInput, kInterpolationFunctionsDefine, "interpolation functions"},
    {kClipDistancesInput, kClipDistanceDefine, "clip distances"},
    {kFragmentQuadOperationsInput, kFragmentQuadOperationsDefine, "fragment quad operations"},
});

// The device shader inputs this process's device has. None under the compat profile, which composes without them.
inline DeviceShaderInputMask AvailableDeviceShaderInputs()
{
    if (IsCompatShaderProfile())
        return 0;
    return static_cast<DeviceShaderInputMask>(
        (AreInterpolationFunctionsAvailable() ? kInterpolationFunctionsInput : 0) |
        (AreClipDistancesAvailable() ? kClipDistancesInput : 0) |
        (AreFragmentQuadOperationsAvailable() ? kFragmentQuadOperationsInput : 0));
}

// The capabilities of the inputs in `inputs`, named for a log line: "clip distances and fragment quad operations".
inline std::string DeviceShaderInputNames(DeviceShaderInputMask inputs)
{
    std::vector<std::string_view> names;
    for (const DeviceShaderInput& input : kDeviceShaderInputs)
    {
        if (inputs & input.Bit)
            names.push_back(input.Capability);
    }
    return Join(names, ", ", " and ");
}

// A key that shades nothing: a depth-only, a motion-vector or a surface-capture shape.
inline bool ShadesNothing(const ShaderVariantKey& key)
{
    return HasKeyword(key.materialKeywords, MaterialKeyword::DepthOnlyFragment)
        || HasKeyword(key.materialKeywords, MaterialKeyword::MotionVectors)
        || HasKeyword(key.materialKeywords, MaterialKeyword::SurfaceCapture);
}

// The device shader inputs whose define `key` takes on a device that has them. Each reaches only the keys whose
// shaders read it, so every other program, and its on-disk cache entry, stays the same on any device.
inline DeviceShaderInputMask DeviceShaderInputsReadBy(const ShaderVariantKey& key)
{
    const bool shadesNothing = ShadesNothing(key);
    const bool depthOffsetPrepass = HasKeyword(key.materialKeywords, MaterialKeyword::DepthOnlyFragment) &&
                                    HasKeyword(key.materialKeywords, MaterialKeyword::ParallaxDepthOffset);
    // Interpolation functions: only the relief footprint reads them, so the keys that march: a Parallax key in a
    // shading shape or in the depth-offset prepass shape (Includes/surface_io.glsl names it GE_PARALLAX_MARCH).
    const bool marchesParallax = HasKeyword(key.materialKeywords, MaterialKeyword::Parallax) &&
                                 (!shadesNothing || depthOffsetPrepass) &&
                                 !HasKeyword(key.materialKeywords, MaterialKeyword::DepthOnlyTransmissionColor);
    // Clip distances: only the procedural vertex modifiers read them (the terrain clips at its authored edge).
    const bool clipsAtItsEdge = HasKeyword(key.materialKeywords, MaterialKeyword::CustomVertexShader);
    // Fragment quad operations: only the shadow filter reads them (a pixel quad shares the soft shadow search).
    const bool filtersShadows = HasKeyword(key.materialKeywords, MaterialKeyword::Shadows) && !shadesNothing;
    return static_cast<DeviceShaderInputMask>((marchesParallax ? kInterpolationFunctionsInput : 0) |
                                              (clipsAtItsEdge ? kClipDistancesInput : 0) |
                                              (filtersShadows ? kFragmentQuadOperationsInput : 0));
}

// The device-wide defines `key` takes on this device, in the order GenerateDefines adds them: the compat profile's on
// every key, or else the define of each device shader input that the key reads and the device has. The program index
// keys an entry by them, so a device without an input still finds each cooked program that does not read it.
inline std::vector<std::string_view> DeviceDefines(const ShaderVariantKey& key)
{
    // The compat profile selects the fixed material texture bindings and the derivative/LOD fallbacks that the
    // WebGPU-class target needs (Includes/compat_profile.glsl).
    if (IsCompatShaderProfile())
        return {kCompatProfileDefine};
    const auto taken = static_cast<DeviceShaderInputMask>(DeviceShaderInputsReadBy(key) & AvailableDeviceShaderInputs());
    std::vector<std::string_view> defines;
    for (const DeviceShaderInput& input : kDeviceShaderInputs)
    {
        if (taken & input.Bit)
            defines.push_back(input.Define);
    }
    return defines;
}

// The lighting model's define: this prefix, then the model's name in upper snake case.
inline constexpr std::string_view kLightingModelDefinePrefix = "LIGHTING_MODEL_";

// Generate preprocessor #define strings for a variant key.
// `lightingModelName` is the original string (e.g. "StandardPBR") used to
// produce the LIGHTING_MODEL_* define. It must correspond to the StringId
// stored in key.lightingModel.
inline std::vector<std::string> GenerateDefines(const ShaderVariantKey& key,
                                                const std::string& lightingModelName)
{
    std::vector<std::string> defs;
    for (const VertexAttributeDefine& entry : kVertexAttributeDefines)
    {
        if (HasFlag(key.vertexFlags, entry.Flags))
            defs.emplace_back(entry.Name);
    }

    // The world pass ORs its pass keywords onto every key of a view (WorldRenderNode.cpp). A key that shades nothing
    // drops the shading-only ones, so it composes the same program as the same key without them. A surface capture
    // also lights nothing, so it drops the lighting inputs and binds none of their resources.
    const bool capturesSurface = HasKeyword(key.materialKeywords, MaterialKeyword::SurfaceCapture);
    const bool shadesNothing = ShadesNothing(key);
    for (const MaterialKeywordDefine& entry : kMaterialKeywordDefines)
    {
        const bool dropped = (entry.Scope == MaterialDefineScope::Shading && shadesNothing)
                          || (entry.Scope == MaterialDefineScope::Lighting && capturesSurface);
        if (HasKeyword(key.materialKeywords, entry.Keyword) && !dropped)
            defs.emplace_back(entry.Name);
    }

    defs.push_back(std::string(kLightingModelDefinePrefix) + ToUpperSnakeCase(lightingModelName));

    for (const std::string_view define : DeviceDefines(key))
        defs.emplace_back(define);

    return defs;
}

} // namespace Rendering
} // namespace GameEngine

namespace std
{
template <>
struct hash<GameEngine::Rendering::ShaderVariantKey>
{
    size_t operator()(const GameEngine::Rendering::ShaderVariantKey& k) const noexcept
    {
        return static_cast<size_t>(k.Hash());
    }
};
} // namespace std
