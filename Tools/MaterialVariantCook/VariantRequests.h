#pragma once

#include "Rendering/Materials/MaterialAlphaMode.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Types/InlineVector.h"
#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::Tools::MaterialCook
{
struct VariantRequest
{
    std::string Name;
    Rendering::MaterialKeyword PassKeywords;
    Rendering::VertexAttributeFlags VertexFlags;
    // False for a depth head that a target lists among its rows: the contact shadows and the sky light reach only a
    // colour pass, so ExpandOptionalPassVariants and ExpandSkyLightVariants give it no twin.
    bool ColorPass = true;
};

inline std::vector<VariantRequest> SelectVariantRequests(
    std::span<const VariantRequest> meshRows, std::span<const VariantRequest> contributorRows,
    std::span<const VariantRequest> maskedMeshDepthRows, MaterialAlphaMode alphaMode)
{
    const auto selected = contributorRows.empty() ? meshRows : contributorRows;
    std::vector<VariantRequest> rows(selected.begin(), selected.end());
    // Contributor rows describe their own geometry/pass contract: mesh depth
    // layouts cannot be appended to terrain or procedural grass. This does NOT
    // suppress alpha mode: BuildMaterialToShaderPackage applies the document's
    // AlphaTest keyword to every selected row, including contributor rows.
    if (contributorRows.empty() && alphaMode == MaterialAlphaMode::Mask)
        rows.insert(rows.end(), maskedMeshDepthRows.begin(), maskedMeshDepthRows.end());
    return rows;
}

// The vertex-colour rows of a mesh material that reads vertex colour: every row whose stages read the
// colour stream when the mesh has one, again with HasColor. Those are the colour pass rows (a mesh with a
// COLOR_0 stream draws its colour pass with it, BoundStreamVertexFlags) and a Mask material's coverage
// depth rows (DepthPassReadsVertexColor, DepthHeadVertexFlags). An opaque depth row draws the stripped
// layout and reads no colour. `readsVertexColor` is false for a material no mesh with a colour stream
// reaches on a cooked-only runtime (only the imported mesh materials do) and for one that ignores vertex
// colour; such a material lists none.
inline void ExpandVertexColorVariants(std::vector<VariantRequest>& rows, bool readsVertexColor)
{
    using Rendering::MaterialKeyword;
    using Rendering::VertexAttributeFlags;
    if (!readsVertexColor)
        return;
    const size_t count = rows.size();
    for (size_t i = 0; i < count; ++i)
    {
        const auto row = rows[i];
        const bool colourPass = Rendering::HasKeyword(row.PassKeywords, MaterialKeyword::ForwardPlus);
        const bool coverageDepth = Rendering::HasKeyword(row.PassKeywords, MaterialKeyword::DepthOnlyFragment);
        const auto flags = row.VertexFlags | VertexAttributeFlags::HasColor;
        if ((!colourPass && !coverageDepth) || flags == row.VertexFlags ||
            std::any_of(rows.begin(), rows.end(), [&](const VariantRequest& existing)
                        { return existing.PassKeywords == row.PassKeywords && existing.VertexFlags == flags; }))
            continue;
        rows.push_back({row.Name + "+color", row.PassKeywords, flags});
    }
}

inline void ExpandOptionalPassVariants(std::vector<VariantRequest>& rows)
{
    using Rendering::MaterialKeyword;
    struct OptionalPassVariant
    {
        MaterialKeyword Required;
        MaterialKeyword Enabled;
        const char* Suffix;
    };
    // A produced contact mask changes descriptor layout. Cook both on/off
    // receiver variants; retain all existing lighting bits and vertex layouts.
    constexpr OptionalPassVariant options[] = {
        {MaterialKeyword::Shadows, MaterialKeyword::ScreenSpaceShadows, "-contact-shadows"}};
    for (const auto& option : options)
    {
        const size_t count = rows.size();
        for (size_t i = 0; i < count; ++i)
        {
            const auto& row = rows[i];
            if (!row.ColorPass || !Rendering::HasKeyword(row.PassKeywords, option.Required) ||
                Rendering::HasKeyword(row.PassKeywords, option.Enabled) ||
                Rendering::HasKeyword(row.PassKeywords, MaterialKeyword::DepthOnlyFragment))
                continue;
            const auto keywords = row.PassKeywords | option.Enabled;
            const auto flags = row.VertexFlags;
            if (std::any_of(rows.begin(), rows.end(), [&](const VariantRequest& existing)
                { return existing.PassKeywords == keywords && existing.VertexFlags == flags; }))
                continue;
            rows.push_back({row.Name + option.Suffix, keywords, flags});
        }
    }
}

// The relief's depth rows of a height-mapped mesh material, for a desktop cook: every camera depth row
// again as the prepass head that marches and writes the relief's depth (DepthOnlyFragment |
// ParallaxDepthOffset), and every forward colour row again as the world pass draws it after that
// prepass: reading the prepass's depth, multisampled and single-sampled (ParallaxDepthFromPrepass, with
// and without ParallaxPrepassDepthMultisample), and marching with a tolerance where forward contributors
// keep the depth writable (ParallaxDepthOffset | ParallaxDepthTolerance). A web cook lists none: the compatibility
// profile never carries the relief's depth. Declared like the rest of the table; the build narrows the
// keywords away from a material whose surface does not march.
inline void ExpandParallaxDepthVariants(std::vector<VariantRequest>& rows, bool bindsHeightMap, bool web)
{
    using Rendering::MaterialKeyword;
    if (!bindsHeightMap || web)
        return;
    const size_t count = rows.size();
    for (size_t i = 0; i < count; ++i)
    {
        const auto row = rows[i];
        const MaterialKeyword coverage = row.PassKeywords & ~MaterialKeyword::DepthOnlyFragment;
        if (Rendering::HasKeyword(row.PassKeywords, MaterialKeyword::ForwardPlus))
        {
            rows.push_back({row.Name + "-prepass-depth", row.PassKeywords | MaterialKeyword::ParallaxDepthFromPrepass,
                            row.VertexFlags});
            rows.push_back({row.Name + "-prepass-depth-msaa",
                            row.PassKeywords | MaterialKeyword::ParallaxDepthFromPrepass |
                                MaterialKeyword::ParallaxPrepassDepthMultisample,
                            row.VertexFlags});
            rows.push_back({row.Name + "-prepass-tolerance",
                            row.PassKeywords | MaterialKeyword::ParallaxDepthOffset |
                                MaterialKeyword::ParallaxDepthTolerance,
                            row.VertexFlags});
        }
        else if (coverage == MaterialKeyword::Instanced)
            rows.push_back({row.Name + "-depth-offset",
                            row.PassKeywords | MaterialKeyword::DepthOnlyFragment | MaterialKeyword::ParallaxDepthOffset,
                            row.VertexFlags});
    }
}

// The per-view keywords an AO, GI volume or contact-shadow pass adds to the world pass and the
// transmissive pass draws without. The transmissive pass draws with its node's keywords, plus the
// reflection keyword when reflections run (ReflectionsProvider::ContributeTransmissivePassTargets).
// The contact-shadow pass skips it (ScreenSpaceShadowWorldPass).
inline constexpr Rendering::MaterialKeyword kPerViewKeywordsWithoutSceneColorGrab =
    Rendering::MaterialKeyword::GTAO | Rendering::MaterialKeyword::DDGI |
    Rendering::MaterialKeyword::NormalRoughness | Rendering::MaterialKeyword::ScreenSpaceShadows;

// The transmissive pass's rows of a transmissive material: every forward colour row the pass can
// draw again with the scene-colour grab bound (SceneColorGrab). Rows carrying a per-view keyword the
// pass draws without (kPerViewKeywordsWithoutSceneColorGrab) get no grab row. The rows without the
// grab stay: the pass drops the keyword when the grab declines (a multisampled source).
inline void ExpandSceneColorGrabVariants(std::vector<VariantRequest>& rows, bool transmission)
{
    using Rendering::MaterialKeyword;
    if (!transmission)
        return;
    const size_t count = rows.size();
    for (size_t i = 0; i < count; ++i)
    {
        const auto row = rows[i];
        if (!Rendering::HasKeyword(row.PassKeywords, MaterialKeyword::ForwardPlus) ||
            (row.PassKeywords & kPerViewKeywordsWithoutSceneColorGrab) != MaterialKeyword::None)
            continue;
        rows.push_back({row.Name + "-scene-grab", row.PassKeywords | MaterialKeyword::SceneColorGrab, row.VertexFlags});
    }
}

// The most keywords SkyLightTwinKeywords gives: the pass and its two sky light twins.
inline constexpr std::size_t kMaxSkyLightTwinKeywords = 3;

// `passKeywords` and, for an IBL pass that holds no sky light, its twins with SkyLightSphere and with
// SkyLightFlatHeight: the keywords a color pass adds for a planet's sky light
// (ImageBasedLightingFeature::DecideSkyLightPassKeyword). The cook does not know the scene, so it cooks both twins.
inline InlineVector<Rendering::MaterialKeyword, kMaxSkyLightTwinKeywords> SkyLightTwinKeywords(
    Rendering::MaterialKeyword passKeywords)
{
    using Rendering::MaterialKeyword;
    constexpr MaterialKeyword kSkyLight = MaterialKeyword::SkyLightSphere | MaterialKeyword::SkyLightFlatHeight;
    InlineVector<MaterialKeyword, kMaxSkyLightTwinKeywords> keywords;
    keywords.PushBack(passKeywords);
    if (!Rendering::HasKeyword(passKeywords, MaterialKeyword::IBL) ||
        (passKeywords & kSkyLight) != MaterialKeyword::None)
        return keywords;
    keywords.PushBack(passKeywords | MaterialKeyword::SkyLightSphere);
    keywords.PushBack(passKeywords | MaterialKeyword::SkyLightFlatHeight);
    return keywords;
}

// Every IBL row again with each of its sky light twins (SkyLightTwinKeywords). A row the set already holds is not
// added twice.
inline void ExpandSkyLightVariants(std::vector<VariantRequest>& rows)
{
    using Rendering::MaterialKeyword;
    const size_t count = rows.size();
    for (size_t i = 0; i < count; ++i)
    {
        const auto row = rows[i];
        if (!row.ColorPass)
            continue;
        for (const MaterialKeyword keywords : SkyLightTwinKeywords(row.PassKeywords))
        {
            if (keywords == row.PassKeywords)
                continue;
            const bool held = std::any_of(rows.begin(), rows.end(), [&row, keywords](const VariantRequest& other) {
                return other.PassKeywords == keywords && other.VertexFlags == row.VertexFlags;
            });
            const char* suffix =
                Rendering::HasKeyword(keywords, MaterialKeyword::SkyLightSphere) ? "-sphere" : "-flat-height";
            if (!held)
                rows.push_back({row.Name + suffix, keywords, row.VertexFlags});
        }
    }
}

// The name suffix of a row on the vertex layout `layout`: "+layout-0x" and the layout's bits in hex.
inline std::string MeshLayoutSuffix(Rendering::VertexAttributeFlags layout)
{
    char digits[16];
    const auto end = std::to_chars(std::begin(digits), std::end(digits), static_cast<uint32_t>(layout), 16).ptr;
    return "+layout-0x" + std::string(digits, end);
}

// A row in each vertex bucket of the mesh table for every world pass key that `reaches` give
// (ComposeWorldPassViewKeywords on each reached state) and that `rows` do not hold. It removes no row.
inline void AddReachedWorldPassVariants(std::vector<VariantRequest>& rows,
                                        std::span<const Rendering::WorldPassViewReach> reaches)
{
    using Rendering::VertexAttributeFlags;
    struct Bucket
    {
        VertexAttributeFlags Flags;
        const char* Suffix;
    };
    constexpr Bucket kBuckets[] = {{VertexAttributeFlags::StandardMesh, ""},
                                   {VertexAttributeFlags::StandardMeshWithTangent, "+tangent"},
                                   {VertexAttributeFlags::SkinnedMesh, "+skin"},
                                   {VertexAttributeFlags::SkinnedMeshWithTangent, "+skin+tangent"}};
    for (const Rendering::WorldPassViewReach& reach : reaches)
        for (const Rendering::WorldPassViewState& state : Rendering::ReachedWorldPassViewStates(reach))
        {
            const Rendering::MaterialKeyword key = Rendering::ComposeWorldPassViewKeywords(reach.PassKeywords, state);
            for (const Bucket& bucket : kBuckets)
            {
                const bool held = std::any_of(rows.begin(), rows.end(), [key, &bucket](const VariantRequest& row) {
                    return row.PassKeywords == key && row.VertexFlags == bucket.Flags;
                });
                if (!held)
                    rows.push_back({"world-pass-" + std::to_string(static_cast<uint64_t>(key)) + bucket.Suffix, key,
                                    bucket.Flags});
            }
        }
}

// The keywords a material's document decides on its own (DeriveBaseVariantKey: its lobes and
// AlphaTest), which registration keeps in every key the material is drawn with, added to every row.
// Applied after the optional-pass, relief and scene-grab expansions: those test the rows' pass keywords,
// and a lobe keyword would hide a row from them. The vertex-colour twins are added last, after
// this and the prewarm rows; that expansion tests keyword bits, which a lobe keyword does not hide.
inline void AddMaterialKeywords(std::vector<VariantRequest>& rows, Rendering::MaterialKeyword materialKeywords)
{
    for (VariantRequest& row : rows)
        row.PassKeywords = row.PassKeywords | materialKeywords;
}
} // namespace GameEngine::Tools::MaterialCook
