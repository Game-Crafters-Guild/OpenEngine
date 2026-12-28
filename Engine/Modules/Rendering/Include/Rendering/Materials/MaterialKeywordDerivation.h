#pragma once

#include "Rendering/Materials/MaterialAlphaMode.h"
#include "Rendering/Materials/MaterialBlend/MaterialBlend.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace GameEngine
{
struct MaterialDocument;
}

namespace GameEngine::Rendering
{
struct MaterialBuildContext;

/// Set the one vertex-modifier keyword a variant key may carry for `doc`: the form of its
/// `vertexModifier`, or, when it names none, the simple form for a shader graph surface that
/// emits ModifyVertex (ShaderGraph::SgGraphCompiler::EmitsVertexModifier). ShaderComposer binds
/// such a surface as the vertex modifier, so the key and the compiled program agree.
///
/// The modifier form is a property of the resolved FILE — whether it defines the extended
/// `void ModifyVertex(inout VertexOutput, InstanceData)` or the simple
/// `vec3 ModifyVertex(vec3, InstanceData)` — not of the material document, which only
/// records a reference. Any site that builds a variant key for a modifier material must
/// therefore resolve that reference through the same root chain the composer uses
/// (ShaderComposer::ResolveShaderReference), or its key names a different shader than the
/// one that compiles.
///
/// Exactly one of HasVertexMod / HasVertexOutputMod survives the call and an empty
/// reference clears both: the two defines select mutually exclusive adapter paths, so a
/// key carrying both describes a variant no single derivation produces. The call is
/// idempotent and clears before it sets, which is what lets it normalise a key that
/// reached it with the other form already on (pipeline keywords merged in by a caller).
///
/// An unresolvable or unreadable modifier reference takes the simple form. A surface that
/// cannot be read is not a modifier.
///
/// `materialDir` may be empty when the material has no asset path; the material-relative
/// probe is then skipped and resolution walks project roots -> packages -> engine tree.
void ApplyVertexModifierKeyword(ShaderVariantKey& key,
                                const MaterialDocument& doc,
                                const std::filesystem::path& materialDir,
                                const MaterialBuildContext& context);

/// Add the keywords a material's alpha mode and blend compile into its variant key: AlphaTest for
/// Mask (the adapter discards below the cutoff) and AlphaBlend for Blend (the adapter keeps the
/// surface opacity as the output alpha the blend state reads). Opaque adds neither, and its output
/// alpha is full coverage. A Blend material also takes the keyword of how its blend composites it
/// (ClassifyBlendComposite): PremultipliedBlend, AdditiveBlend, MultiplyBlend or UnfoggedBlend, none
/// for straight alpha over; the fog reads it to fade the surface toward its blend's identity. Every
/// site that derives a key from a material's alpha mode calls this, so registration, prewarm and the
/// build service agree on the variant.
void ApplyAlphaModeKeywords(ShaderVariantKey& key, MaterialAlphaMode alphaMode,
                            const std::optional<MaterialBlendState>& blend);

/// The texture name the relief march reads its height map through, on every surface that
/// declares one (`// @texture heightMap`).
inline constexpr const char* kParallaxHeightMapSlot = "heightMap";

/// Why ApplyParallaxKeyword left a bound height map without the march.
enum class ParallaxRefusal : uint8_t
{
    None,
    SurfaceHasNoHeightMap, // the surface declares no heightMap slot
    HexTiling,             // hex tiling is on, and the two do not combine
};

/// Set MaterialKeyword::Parallax exactly when `doc` binds a `heightMap` and the surface declares
/// that slot; clear it otherwise. Binding the map is the whole opt-in: there is no enable flag,
/// and a relief depth of 0 still compiles the variant.
///
/// `surfaceSlots` is the resolved `@texture` set of the surface `doc` composes with
/// (ShaderComposer::ResolveTextureSlots), or null when that surface does not resolve, cannot be
/// read or is rejected. Nothing is refused then: the compose reports that surface by name, and a
/// height-map refusal would name the wrong cause. The caller owns the surface read, so
/// registration derives the keyword from the same table it installs as the material's slot map.
ParallaxRefusal ApplyParallaxKeyword(ShaderVariantKey& key,
                                     const MaterialDocument& doc,
                                     const std::vector<std::pair<std::string, uint8_t>>* surfaceSlots);

/// The message for a refusal, stating the fix; empty for ParallaxRefusal::None. `surfaceName` is
/// the surface as the user knows it, its root-relative reference without the extension
/// ("Surfaces/triplanar_pbr").
std::string DescribeParallaxRefusal(ParallaxRefusal refusal, const std::string& surfaceName);

/// The pass keywords a color variant of a material whose own keywords are `materialKeywords`
/// compiles with. The Parallax steps view (MaterialKeyword::ParallaxStepsView) and the relief's depth
/// (ParallaxDepthOffset, ParallaxDepthFromPrepass, ParallaxPrepassDepthMultisample, ParallaxDepthTolerance) reach only a material that marches, so turning the
/// view on recompiles the parallax variants alone and every other material keeps the variant it
/// already draws. A surface shaded along the view ray (SurfaceShadesAlongRay) keeps the depth offset
/// and its tolerance, and never the prepass read. The compatibility profile never carries the relief's depth: WGSL has no conservative
/// depth, and a depth-writing fragment there would lose early depth testing. The forward volumetric fog
/// (MaterialKeyword::VolumetricFog) reaches only blended and transmissive materials: every other
/// surface takes the volumetric fog from its composite. The clouds in front of a far surface (MaterialKeyword::VolumetricClouds)
/// reach the same two, in the passes that draw after the clouds' composite.
MaterialKeyword NarrowColorPassKeywords(MaterialKeyword materialKeywords, MaterialKeyword passKeywords);

/// The state of a view that adds keywords to its world pass. The renderer reads it from the view each
/// frame (Pipeline::Nodes::ReadWorldPassViewState); the material cook gives the states it cooks for.
struct WorldPassViewState
{
    /// The world pass writes all three reflection slices (location 1..3): screen-space reflections are active
    /// on a single-sample view (ReflectionsProvider::ContributeWorldPassTargets).
    bool Reflections = false;
    /// The world pass writes the shading-normal slice alone (location 1, no specular slices): a DDGI volume
    /// keeps a shading-normal history on a multisampled view or on a single-sample view with screen-space
    /// reflections inactive (ReflectionsProvider::ContributeWorldPassTargets).
    bool NormalRoughness = false;
    /// An ambient occlusion volume is active for the view.
    bool AmbientOcclusion = false;
    /// The height fog is active for the view and its parameters are published.
    bool HeightFog = false;
    /// A converged DDGI volume lights the view's world. Only an IBL pass takes it.
    bool DDGI = false;
    /// The sky light keyword of the pass (SkyLightSphere, SkyLightFlatHeight or None). Only an IBL pass takes it.
    MaterialKeyword SkyLight = MaterialKeyword::None;
    /// The Parallax steps debug view is on for the view.
    bool ParallaxStepsView = false;
};

/// The keywords of a world pass with `passKeywords` in a view with `state`. The renderer and the material
/// cook both form the world pass's key with this function, so a cooked row is the key the renderer asks for.
constexpr MaterialKeyword ComposeWorldPassViewKeywords(MaterialKeyword passKeywords, const WorldPassViewState& state)
{
    MaterialKeyword keywords = passKeywords;
    if (state.Reflections)
        keywords |= MaterialKeyword::SSSRNormalRoughness;
    if (state.NormalRoughness)
        keywords |= MaterialKeyword::NormalRoughness;
    if (state.AmbientOcclusion)
        keywords |= MaterialKeyword::GTAO;
    if (state.HeightFog)
        keywords |= MaterialKeyword::HeightFog;
    if (HasKeyword(passKeywords, MaterialKeyword::IBL))
    {
        if (state.DDGI)
            keywords |= MaterialKeyword::DDGI;
        keywords |= state.SkyLight;
    }
    if (state.ParallaxStepsView)
        keywords |= MaterialKeyword::ParallaxStepsView;
    return keywords;
}

/// The keywords that ComposeWorldPassViewKeywords sets from the view's state.
inline constexpr MaterialKeyword kWorldPassViewStateKeywords =
    MaterialKeyword::SSSRNormalRoughness | MaterialKeyword::NormalRoughness | MaterialKeyword::GTAO |
    MaterialKeyword::HeightFog | MaterialKeyword::DDGI | MaterialKeyword::SkyLightSphere |
    MaterialKeyword::SkyLightFlatHeight | MaterialKeyword::ParallaxStepsView;
static_assert((ComposeWorldPassViewKeywords(MaterialKeyword::IBL,
                                            {true, true, true, true, true,
                                             MaterialKeyword::SkyLightSphere | MaterialKeyword::SkyLightFlatHeight,
                                             true}) &
               ~MaterialKeyword::IBL) == kWorldPassViewStateKeywords,
              "kWorldPassViewStateKeywords names each keyword that ComposeWorldPassViewKeywords sets");

/// What the content of a project can turn on in the views of one world pass. The export reads it from the
/// staged render graph and the staged scenes and prefabs; the material cook cooks the world pass of each
/// state it gives. A view-state input that is true gives its keyword both on and off, as a view can be in either.
struct WorldPassViewReach
{
    /// The keywords the graph's world pass node declares.
    MaterialKeyword PassKeywords = MaterialKeyword::None;
    bool AmbientOcclusion = false;
    bool HeightFog = false;
    bool Reflections = false;
    bool DDGI = false;
    /// True when an ocean in these views can draw the planar reflection pass: a world pass of its own, derived from
    /// this one (Ocean::PlanarReflectionWorldPassKeywords). It is not a view state.
    bool PlanarReflectionPass = false;
};

/// Every view state that `reach` gives: each combination of the view-state inputs it can turn on. The sky light and
/// the Parallax steps debug view stay off: the material cook adds the sky light rows to every IBL row itself.
inline std::vector<WorldPassViewState> ReachedWorldPassViewStates(const WorldPassViewReach& reach)
{
    std::vector<WorldPassViewState> states;
    for (const bool reflections : {false, true})
        for (const bool ambientOcclusion : {false, true})
            for (const bool heightFog : {false, true})
                for (const bool ddgi : {false, true})
                {
                    if ((reflections && !reach.Reflections) || (ambientOcclusion && !reach.AmbientOcclusion) ||
                        (heightFog && !reach.HeightFog) || (ddgi && !reach.DDGI))
                        continue;
                    states.push_back({.Reflections = reflections,
                                      .AmbientOcclusion = ambientOcclusion,
                                      .HeightFog = heightFog,
                                      .DDGI = ddgi});
                    // A DDGI volume without SSR (or on a multisampled view) attaches the shading-normal
                    // slice alone (MaterialKeyword::NormalRoughness), so cook that variant too without
                    // widening WorldPassViewReach's serialized columns.
                    if (ddgi && !reflections)
                        states.push_back({.NormalRoughness = true,
                                          .AmbientOcclusion = ambientOcclusion,
                                          .HeightFog = heightFog,
                                          .DDGI = true});
                }
    return states;
}

/// Keywords the color-variant cache uses for a forward contributor draw.
/// Strips Instanced for mesh-free contributors (CBT, ocean, grass) to match cooked rows.
constexpr MaterialKeyword ContributorColorKeywords(MaterialKeyword passKeywords,
                                                   MaterialKeyword commandKeywords,
                                                   bool meshBacked)
{
    MaterialKeyword keywords = passKeywords | commandKeywords;
    if (!meshBacked)
        keywords = keywords & ~MaterialKeyword::Instanced;
    return keywords;
}

} // namespace GameEngine::Rendering
