#include "MeshVariantTable.h"
#include "VariantRequests.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"
#include <gtest/gtest.h>

#include <algorithm>
#include <set>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Tools::MaterialCook;

TEST(MaterialCookVariants, MaskAddsMeshDepthPassWithoutChangingOpaqueRows)
{
    const VariantRequest mesh[] = {{"color", MaterialKeyword::Shadows, VertexAttributeFlags::StandardMesh}};
    const VariantRequest depth[] = {{"depth", MaterialKeyword::DepthOnlyFragment, VertexAttributeFlags::SkinnedMesh}};
    EXPECT_EQ(SelectVariantRequests(mesh, {}, depth, MaterialAlphaMode::Opaque).size(), 1u);
    const auto masked = SelectVariantRequests(mesh, {}, depth, MaterialAlphaMode::Mask);
    ASSERT_EQ(masked.size(), 2u);
    EXPECT_EQ(masked[1].PassKeywords, MaterialKeyword::DepthOnlyFragment);
    EXPECT_EQ(masked[1].VertexFlags, VertexAttributeFlags::SkinnedMesh);
}

TEST(MaterialCookVariants, ContributorMaskKeepsItsGeometryContract)
{
    const VariantRequest mesh[] = {{"mesh", MaterialKeyword::Shadows, VertexAttributeFlags::SkinnedMesh}};
    const VariantRequest custom[] = {{"grass", MaterialKeyword::Shadows | MaterialKeyword::HasVertexMod,
                                     VertexAttributeFlags::None}};
    const VariantRequest depth[] = {{"depth", MaterialKeyword::DepthOnlyFragment, VertexAttributeFlags::SkinnedMesh}};
    auto rows = SelectVariantRequests(mesh, custom, depth, MaterialAlphaMode::Mask);
    ASSERT_EQ(rows.size(), 1u);
    ExpandOptionalPassVariants(rows);
    ASSERT_EQ(rows.size(), 2u);
    for (const auto& row : rows)
    {
        EXPECT_EQ(row.VertexFlags, VertexAttributeFlags::None);
        EXPECT_TRUE(HasKeyword(row.PassKeywords, MaterialKeyword::HasVertexMod));
    }
}

TEST(MaterialCookVariants, OptionalShadowsPreserveLightingAndDoNotDuplicateOrExpandDepth)
{
    const auto lighting = MaterialKeyword::Shadows | MaterialKeyword::IBL |
        MaterialKeyword::SSSRNormalRoughness | MaterialKeyword::GTAO | MaterialKeyword::DDGI;
    std::vector<VariantRequest> rows = {
        {"base", MaterialKeyword::None, VertexAttributeFlags::StandardMesh},
        {"forward", lighting, VertexAttributeFlags::StandardMeshWithTangent},
        {"depth", MaterialKeyword::Shadows | MaterialKeyword::DepthOnlyFragment, VertexAttributeFlags::StandardMesh}};
    ExpandOptionalPassVariants(rows);
    ASSERT_EQ(rows.size(), 4u);
    EXPECT_EQ(rows.back().PassKeywords, lighting | MaterialKeyword::ScreenSpaceShadows);
    EXPECT_EQ(rows.back().VertexFlags, VertexAttributeFlags::StandardMeshWithTangent);
    ExpandOptionalPassVariants(rows);
    EXPECT_EQ(rows.size(), 4u);
}

TEST(MaterialCookVariants, AMaterialReadingVertexColourCooksTheColourStreamRows)
{
    const auto colour = MaterialKeyword::Instanced | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows;
    const auto coverage = MaterialKeyword::Instanced | MaterialKeyword::DepthOnlyFragment;
    const std::vector<VariantRequest> table = {
        {"base", MaterialKeyword::None, VertexAttributeFlags::StandardMesh},
        {"forward-color+tangent", colour, VertexAttributeFlags::StandardMeshWithTangent},
        {"depth", MaterialKeyword::Instanced, VertexAttributeFlags::StandardMesh},
        {"depth-mask+skin", coverage, VertexAttributeFlags::SkinnedMesh}};

    auto rows = table;
    ExpandVertexColorVariants(rows, true);
    ASSERT_EQ(rows.size(), 6u) << "the colour pass and the coverage depth rows, not the base or opaque depth";
    EXPECT_EQ(rows[4].Name, "forward-color+tangent+color");
    EXPECT_EQ(rows[4].PassKeywords, colour);
    EXPECT_EQ(rows[4].VertexFlags, VertexAttributeFlags::StandardMeshWithTangent | VertexAttributeFlags::HasColor);
    EXPECT_EQ(rows[5].PassKeywords, coverage);
    EXPECT_EQ(rows[5].VertexFlags, VertexAttributeFlags::SkinnedMesh | VertexAttributeFlags::HasColor);
    ExpandVertexColorVariants(rows, true);
    EXPECT_EQ(rows.size(), 6u) << "a row that has the colour stream is not twinned again";

    auto ignoring = table;
    ExpandVertexColorVariants(ignoring, false);
    EXPECT_EQ(ignoring.size(), table.size()) << "a material that ignores vertex colour lists none";
}

// The colour passes add SkyLightSphere (a spherical planet) or SkyLightFlatHeight (a flat planet whose sky
// light follows the height) to every IBL row; depth and non-IBL rows stay single, and a row the set already
// holds (the ocean's subsets) is not cooked twice.
TEST(MaterialCookVariants, EveryIblRowGetsOneTwinPerSkyLightKeyword)
{
    const auto colour = MaterialKeyword::Instanced | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows;
    std::vector<VariantRequest> rows = {
        {"forward-color", colour, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl", colour | MaterialKeyword::IBL, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl+skin", colour | MaterialKeyword::IBL, VertexAttributeFlags::SkinnedMesh},
        {"held", colour | MaterialKeyword::IBL | MaterialKeyword::HeightFog, VertexAttributeFlags::None},
        {"held-sphere", colour | MaterialKeyword::IBL | MaterialKeyword::HeightFog | MaterialKeyword::SkyLightSphere,
         VertexAttributeFlags::None},
        {"held-flat-height",
         colour | MaterialKeyword::IBL | MaterialKeyword::HeightFog | MaterialKeyword::SkyLightFlatHeight,
         VertexAttributeFlags::None},
        {"depth", MaterialKeyword::Instanced, VertexAttributeFlags::StandardMesh}};
    ExpandSkyLightVariants(rows);
    ASSERT_EQ(rows.size(), 11u);
    EXPECT_EQ(rows[7].Name, "forward-color-ibl-sphere");
    EXPECT_EQ(rows[7].PassKeywords, colour | MaterialKeyword::IBL | MaterialKeyword::SkyLightSphere);
    EXPECT_EQ(rows[7].VertexFlags, VertexAttributeFlags::StandardMesh);
    EXPECT_EQ(rows[8].Name, "forward-color-ibl-flat-height");
    EXPECT_EQ(rows[8].PassKeywords, colour | MaterialKeyword::IBL | MaterialKeyword::SkyLightFlatHeight);
    EXPECT_EQ(rows[8].VertexFlags, VertexAttributeFlags::StandardMesh);
    EXPECT_EQ(rows[9].Name, "forward-color-ibl+skin-sphere");
    EXPECT_EQ(rows[9].VertexFlags, VertexAttributeFlags::SkinnedMesh);
    EXPECT_EQ(rows[10].Name, "forward-color-ibl+skin-flat-height");
    EXPECT_EQ(rows[10].VertexFlags, VertexAttributeFlags::SkinnedMesh);
    ExpandSkyLightVariants(rows);
    EXPECT_EQ(rows.size(), 11u);
}

// A depth head that a target lists (the CBT terrain's camera prepass head) holds the material's Shadows and IBL, but
// its pass adds neither the contact shadows nor a sky light: it gets no twin. A colour row with the same keywords does.
TEST(MaterialCookVariants, ADepthHeadRowGetsNoContactShadowOrSkyLightTwin)
{
    const auto keywords =
        MaterialKeyword::Instanced | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows | MaterialKeyword::IBL;
    std::vector<VariantRequest> rows = {{"head", keywords, VertexAttributeFlags::None, /*ColorPass=*/false}};
    ExpandOptionalPassVariants(rows);
    ExpandSkyLightVariants(rows);
    ASSERT_EQ(rows.size(), 1u);
    rows.front().ColorPass = true;
    ExpandOptionalPassVariants(rows);
    ExpandSkyLightVariants(rows);
    EXPECT_EQ(rows.size(), 6u) << "the row, its contact shadow twin, and two sky light twins of each";
}

TEST(MaterialCookVariants, ExistingEnabledRowIsNotCookedTwice)
{
    std::vector<VariantRequest> rows = {
        {"on", MaterialKeyword::Shadows | MaterialKeyword::ScreenSpaceShadows, VertexAttributeFlags::StandardMesh},
        {"off", MaterialKeyword::Shadows, VertexAttributeFlags::StandardMesh}};
    ExpandOptionalPassVariants(rows);
    EXPECT_EQ(rows.size(), 2u);
}

TEST(MaterialCookVariants, AHeightMappedMaterialCooksTheReliefDepthOnTheDesktopOnly)
{
    const auto colour = MaterialKeyword::Instanced | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows;
    const std::vector<VariantRequest> table = {
        {"base", MaterialKeyword::None, VertexAttributeFlags::StandardMesh},
        {"forward-color", colour, VertexAttributeFlags::StandardMesh},
        {"depth", MaterialKeyword::Instanced, VertexAttributeFlags::SkinnedMesh},
        {"depth-mask", MaterialKeyword::Instanced | MaterialKeyword::DepthOnlyFragment, VertexAttributeFlags::StandardMesh}};

    auto desktop = table;
    ExpandParallaxDepthVariants(desktop, true, false);
    ASSERT_EQ(desktop.size(), 9u);
    EXPECT_EQ(desktop[4].Name, "forward-color-prepass-depth");
    EXPECT_EQ(desktop[4].PassKeywords, colour | MaterialKeyword::ParallaxDepthFromPrepass);
    EXPECT_EQ(desktop[5].Name, "forward-color-prepass-depth-msaa");
    EXPECT_EQ(desktop[5].PassKeywords, colour | MaterialKeyword::ParallaxDepthFromPrepass |
                                           MaterialKeyword::ParallaxPrepassDepthMultisample);
    EXPECT_EQ(desktop[6].Name, "forward-color-prepass-tolerance");
    EXPECT_EQ(desktop[6].PassKeywords,
              colour | MaterialKeyword::ParallaxDepthOffset | MaterialKeyword::ParallaxDepthTolerance)
        << "the tolerant colour pass of a view whose forward contributors keep the depth writable";
    EXPECT_EQ(desktop[7].Name, "depth-depth-offset");
    EXPECT_EQ(desktop[7].PassKeywords,
              MaterialKeyword::Instanced | MaterialKeyword::DepthOnlyFragment | MaterialKeyword::ParallaxDepthOffset)
        << "the prepass head that marches and writes the relief's depth";
    EXPECT_EQ(desktop[7].VertexFlags, VertexAttributeFlags::SkinnedMesh);
    EXPECT_EQ(desktop[8].Name, "depth-mask-depth-offset");

    for (const bool web : {true, false})
    {
        auto rows = table;
        ExpandParallaxDepthVariants(rows, web, web);
        EXPECT_EQ(rows.size(), table.size()) << (web ? "a web cook never lists the relief's depth"
                                                     : "a material without a height map lists none");
        for (const auto& row : rows)
            EXPECT_FALSE(HasKeyword(row.PassKeywords, MaterialKeyword::ParallaxDepthOffset));
    }
}

TEST(MaterialCookVariants, TransmissionAddsAGrabRowForEveryColourRowTheTransmissivePassDraws)
{
    const auto colour = MaterialKeyword::Instanced | MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows;
    const std::vector<VariantRequest> table = {
        {"base", MaterialKeyword::None, VertexAttributeFlags::StandardMesh},
        {"forward-color", colour, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl", colour | MaterialKeyword::IBL, VertexAttributeFlags::SkinnedMesh},
        {"forward-color-ibl-gtao", colour | MaterialKeyword::IBL | MaterialKeyword::GTAO,
         VertexAttributeFlags::StandardMesh},
        {"forward-color-sssr", colour | MaterialKeyword::SSSRNormalRoughness, VertexAttributeFlags::StandardMesh},
        {"forward-color-normal", colour | MaterialKeyword::NormalRoughness, VertexAttributeFlags::StandardMesh},
        {"forward-color-ibl-ddgi", colour | MaterialKeyword::IBL | MaterialKeyword::DDGI,
         VertexAttributeFlags::StandardMesh},
        {"forward-color-contact-shadows", colour | MaterialKeyword::ScreenSpaceShadows,
         VertexAttributeFlags::StandardMesh},
        {"depth", MaterialKeyword::Instanced, VertexAttributeFlags::StandardMesh}};

    auto opaque = table;
    ExpandSceneColorGrabVariants(opaque, false);
    EXPECT_EQ(opaque.size(), table.size()) << "an opaque material is never drawn by the transmissive pass";

    auto glass = table;
    ExpandSceneColorGrabVariants(glass, true);
    ASSERT_EQ(glass.size(), table.size() + 3u);
    EXPECT_EQ(glass[table.size() + 0u].Name, "forward-color-scene-grab");
    EXPECT_EQ(glass[table.size() + 0u].PassKeywords, colour | MaterialKeyword::SceneColorGrab);
    EXPECT_EQ(glass[table.size() + 1u].Name, "forward-color-ibl-scene-grab");
    EXPECT_EQ(glass[table.size() + 1u].PassKeywords, colour | MaterialKeyword::IBL | MaterialKeyword::SceneColorGrab);
    EXPECT_EQ(glass[table.size() + 1u].VertexFlags, VertexAttributeFlags::SkinnedMesh);
    // The transmissive pass of a view with screen-space reflections draws with their keyword.
    EXPECT_EQ(glass[table.size() + 2u].Name, "forward-color-sssr-scene-grab");
    EXPECT_EQ(glass[table.size() + 2u].PassKeywords,
              colour | MaterialKeyword::SSSRNormalRoughness | MaterialKeyword::SceneColorGrab);
}

// Every alpha mode an imported mesh material can carry has a standard-PBR target, so a cooked-only
// runtime finds a program for an opaque, a masked and an alpha-blended glTF material alike.
TEST(MaterialCookVariants, EveryImportedAlphaModeHasAStandardPbrTarget)
{
    for (const MaterialAlphaMode mode : {MaterialAlphaMode::Opaque, MaterialAlphaMode::Mask, MaterialAlphaMode::Blend})
        EXPECT_TRUE(std::any_of(std::begin(kImportedMeshMaterialTargets), std::end(kImportedMeshMaterialTargets),
                                [mode](const ImportedMeshMaterialTarget& target) { return target.AlphaMode == mode; }))
            << "no imported mesh material target for alpha mode " << MaterialAlphaModeToString(mode);
}

// Every imported-material target cooks the keyword-less base variant: material registration prewarms
// it, and a material without its base pipeline never draws.
TEST(MaterialCookVariants, EveryImportedMaterialTargetCooksTheBaseVariant)
{
    for (const ImportedMeshMaterialTarget& target : kImportedMeshMaterialTargets)
    {
        const std::span<const VariantRequest> rows = target.Rows.empty() ? std::span<const VariantRequest>(kMeshVariants) : target.Rows;
        EXPECT_TRUE(std::any_of(rows.begin(), rows.end(), [](const VariantRequest& row) { return row.PassKeywords == MaterialKeyword::None; }))
            << MaterialAlphaModeToString(target.AlphaMode) << " stand-in cooks no base variant";
    }
}

// Every pass-keyword set the table cooks for a mesh is cooked for all four vertex buckets: a skinned
// model drawn under a keyword its static twin has (a DDGI volume, a GTAO volume) finds its program.
TEST(MaterialCookVariants, EveryMeshKeywordSetIsCookedForStaticAndSkinnedMeshes)
{
    std::set<MaterialKeyword> keywordSets;
    for (const VariantRequest& row : kMeshVariants)
        if (row.PassKeywords != MaterialKeyword::None)
            keywordSets.insert(row.PassKeywords);
    const VertexAttributeFlags buckets[] = {VertexAttributeFlags::StandardMesh, VertexAttributeFlags::StandardMeshWithTangent,
                                            VertexAttributeFlags::SkinnedMesh, VertexAttributeFlags::SkinnedMeshWithTangent};
    for (const MaterialKeyword keywords : keywordSets)
    {
        for (const VertexAttributeFlags bucket : buckets)
        {
            const bool cooked = std::any_of(std::begin(kMeshVariants), std::end(kMeshVariants), [&](const VariantRequest& row)
                                            { return row.PassKeywords == keywords && row.VertexFlags == bucket; });
            EXPECT_TRUE(cooked) << "keywords 0x" << std::hex << static_cast<uint64_t>(keywords) << " lack vertex bucket 0x"
                                << static_cast<uint64_t>(bucket);
        }
    }
}

namespace
{
bool HoldsRow(const std::vector<VariantRequest>& rows, MaterialKeyword keywords, VertexAttributeFlags flags)
{
    return std::any_of(rows.begin(), rows.end(), [&](const VariantRequest& row)
                       { return row.PassKeywords == keywords && row.VertexFlags == flags; });
}
} // namespace

// A view with an AO volume, contact shadows and the height fog asks for the world pass that the renderer's own
// ComposeWorldPassViewKeywords forms, with and without the contact-shadow mask. Every mesh table cooks it for
// every vertex bucket.
TEST(MaterialCookVariants, AViewWithAmbientOcclusionContactShadowsAndHeightFogFindsItsWorldPassCooked)
{
    const MaterialKeyword worldPass =
        ComposeWorldPassViewKeywords(kForwardColorIbl, {.AmbientOcclusion = true, .HeightFog = true});
    const VertexAttributeFlags buckets[] = {VertexAttributeFlags::StandardMesh, VertexAttributeFlags::StandardMeshWithTangent,
                                            VertexAttributeFlags::SkinnedMesh, VertexAttributeFlags::SkinnedMeshWithTangent};
    for (const std::span<const VariantRequest> table : {std::span<const VariantRequest>(kMeshVariants),
                                                        std::span<const VariantRequest>(kBlendMeshVariants)})
    {
        std::vector<VariantRequest> rows(table.begin(), table.end());
        ExpandOptionalPassVariants(rows);
        for (const MaterialKeyword pass : {worldPass, worldPass | MaterialKeyword::ScreenSpaceShadows})
            for (const VertexAttributeFlags bucket : buckets)
                EXPECT_TRUE(HoldsRow(rows, pass, bucket))
                    << "table of " << table.size() << " rows lacks keywords 0x" << std::hex
                    << static_cast<uint64_t>(pass) << " for vertex bucket 0x" << static_cast<uint64_t>(bucket);
    }
}

namespace
{
// A view state on a world pass that the mesh table does not cook: a view in it builds its programs while it runs.
struct NotCookedViewState
{
    MaterialKeyword Pass;
    bool AmbientOcclusion;
    bool HeightFog;
    bool DDGI;
    bool Reflections;
    bool NormalRoughness = false;
};

// The view states that no row of the table serves. The cook adds one only when the export's world pass reach
// names it (AddReachedWorldPassVariants); otherwise a game that reaches one builds its programs at run time.
constexpr NotCookedViewState kNotCookedViewStates[] = {
    // A project graph without IBLGen, with an AO effect, the height fog (a HeightFogParamsUpload node) or both.
    {kForwardColor, true, false, false, false},
    {kForwardColor, false, true, false, false},
    {kForwardColor, true, true, false, false},
    // The same graph with an SSR effect too.
    {kForwardColor, true, false, false, true},
    {kForwardColor, false, true, false, true},
    {kForwardColor, true, true, false, true},
    // The same graph with the normal-only slice (DDGI shading-normal history requires an IBL pass).
    {kForwardColor, false, false, false, false, true},
    {kForwardColor, true, false, false, false, true},
    {kForwardColor, false, true, false, false, true},
    {kForwardColor, true, true, false, false, true},
    // Normal-only slice without DDGI on an IBL pass (no consumer requests location 1 alone without DDGI).
    {kForwardColorIbl, false, false, false, false, true},
    {kForwardColorIbl, true, false, false, false, true},
    {kForwardColorIbl, false, true, false, false, true},
    {kForwardColorIbl, true, true, false, false, true},
    // A DDGI volume added to a project from a template (the templates turn the height fog on), with or without AO.
    // The volume's shading-normal history adds NormalRoughness (without SSR or under MSAA) or Reflections (with SSR).
    {kForwardColorIbl, false, true, true, false},
    {kForwardColorIbl, true, true, true, false},
    {kForwardColorIbl, false, true, true, false, true},
    {kForwardColorIbl, true, true, true, false, true},
    {kForwardColorIbl, false, true, true, true},
    {kForwardColorIbl, true, true, true, true},
    // An SSR effect added to a project from a template, with or without AO.
    {kForwardColorIbl, false, true, false, true},
    {kForwardColorIbl, true, true, false, true},
};

bool IsDeclaredNotCooked(MaterialKeyword pass, const WorldPassViewState& state)
{
    return std::any_of(std::begin(kNotCookedViewStates), std::end(kNotCookedViewStates),
                       [&](const NotCookedViewState& gap)
                       {
                           // A pass without IBL takes no DDGI, so its gaps hold for either DDGI state.
                           return gap.Pass == pass && gap.Reflections == state.Reflections &&
                                  gap.NormalRoughness == state.NormalRoughness &&
                                  gap.AmbientOcclusion == state.AmbientOcclusion &&
                                  gap.HeightFog == state.HeightFog &&
                                  (gap.DDGI == state.DDGI || !HasKeyword(pass, MaterialKeyword::IBL));
                       });
}
} // namespace

// Every world pass the renderer forms (ComposeWorldPassViewKeywords) for each view state on the cooked graph passes
// is a cooked mesh row in every vertex bucket, with and without the contact-shadow mask, exactly when
// kNotCookedViewStates does not name the state. A keyword the renderer starts to add, or a cooked row that goes, fails.
TEST(MaterialCookVariants, EveryWorldPassTheRendererFormsIsCookedUnlessDeclaredNotCooked)
{
    // A new member of WorldPassViewState stops this from compiling: enumerate the new state below, then fix the count.
    [[maybe_unused]] const auto [reflections, normalRoughness, ambientOcclusion, heightFog, ddgi, skyLight,
                                 parallaxStepsView] = WorldPassViewState{};
    std::vector<VariantRequest> rows(std::begin(kMeshVariants), std::end(kMeshVariants));
    ExpandOptionalPassVariants(rows);
    ExpandSkyLightVariants(rows);
    const VertexAttributeFlags buckets[] = {VertexAttributeFlags::StandardMesh, VertexAttributeFlags::StandardMeshWithTangent,
                                            VertexAttributeFlags::SkinnedMesh, VertexAttributeFlags::SkinnedMeshWithTangent};
    const MaterialKeyword skyLights[] = {MaterialKeyword::None, MaterialKeyword::SkyLightSphere,
                                         MaterialKeyword::SkyLightFlatHeight};
    // The world pass adds RTShadowMask after the shared function when ShadowSettingsEffect::Mode is RayTraced (default
    // Cascades). No row holds it, so such a view builds its programs at run time.
    EXPECT_TRUE(std::none_of(rows.begin(), rows.end(), [](const VariantRequest& row)
                             { return HasKeyword(row.PassKeywords, MaterialKeyword::RTShadowMask); }))
        << "a cooked row holds the ray-traced shadow mask keyword: decide the mode's rows and declare them here";
    // Reflections (all three SSR slices) and NormalRoughness (location 1 alone) are mutually exclusive.
    struct SliceMode
    {
        bool Reflections;
        bool NormalRoughness;
    };
    constexpr SliceMode kSliceModes[] = {{false, false}, {true, false}, {false, true}};
    // The Parallax steps view is a debug view and is never cooked, so every state here has it off.
    for (const MaterialKeyword pass : {kForwardColor, kForwardColorIbl})
        for (const SliceMode sliceMode : kSliceModes)
            for (const bool ao : {false, true})
                for (const bool fog : {false, true})
                    for (const bool lit : {false, true})
                        for (const MaterialKeyword sky : skyLights)
                        {
                            const WorldPassViewState state{.Reflections = sliceMode.Reflections,
                                                           .NormalRoughness = sliceMode.NormalRoughness,
                                                           .AmbientOcclusion = ao,
                                                           .HeightFog = fog,
                                                           .DDGI = lit,
                                                           .SkyLight = sky};
                            const MaterialKeyword worldPass = ComposeWorldPassViewKeywords(pass, state);
                            const bool expectCooked = !IsDeclaredNotCooked(pass, state);
                            // A paused view composes on its declared pass, which can already hold the contact-shadow mask.
                            for (const MaterialKeyword key :
                                 {worldPass, worldPass | MaterialKeyword::ScreenSpaceShadows,
                                  ComposeWorldPassViewKeywords(pass | MaterialKeyword::ScreenSpaceShadows, state)})
                                for (const VertexAttributeFlags bucket : buckets)
                                    EXPECT_EQ(HoldsRow(rows, key, bucket), expectCooked)
                                        << "world pass 0x" << std::hex << static_cast<uint64_t>(key) << " for vertex bucket 0x"
                                        << static_cast<uint64_t>(bucket) << std::dec << " (reflections "
                                        << sliceMode.Reflections << ", normalOnly " << sliceMode.NormalRoughness
                                        << ", AO " << ao << ", fog " << fog << ", DDGI "
                                        << lit << ") expected " << (expectCooked ? "cooked" : "declared not cooked");
                        }
}

namespace
{
// The mesh table with the rows a project's reached world passes add, expanded as VariantsFor expands it.
std::vector<VariantRequest> MeshRowsFor(const std::vector<WorldPassViewReach>& reaches)
{
    std::vector<VariantRequest> rows(std::begin(kMeshVariants), std::end(kMeshVariants));
    AddReachedWorldPassVariants(rows, reaches);
    ExpandOptionalPassVariants(rows);
    ExpandSkyLightVariants(rows);
    return rows;
}

bool HoldsWorldPassInEveryBucket(const std::vector<VariantRequest>& rows, MaterialKeyword key)
{
    const VertexAttributeFlags buckets[] = {VertexAttributeFlags::StandardMesh, VertexAttributeFlags::StandardMeshWithTangent,
                                            VertexAttributeFlags::SkinnedMesh, VertexAttributeFlags::SkinnedMeshWithTangent};
    return std::all_of(std::begin(buckets), std::end(buckets),
                       [&rows, key](VertexAttributeFlags bucket) { return HoldsRow(rows, key, bucket); });
}
} // namespace

// A graph with an IBL world pass and a volume with the height fog, SSR and AO reaches the fog + reflections world pass
// that the table does not cook; the cook adds it with its contact-shadow and sky light rows. Without the fog
// (WebSmoke.scene) it adds nothing.
TEST(MaterialCookVariants, TheCookAddsEachWorldPassAProjectReachesAndNoOther)
{
    const WorldPassViewState fogAndReflections{.Reflections = true, .HeightFog = true};
    ASSERT_TRUE(IsDeclaredNotCooked(kForwardColorIbl, fogAndReflections));
    const MaterialKeyword gap = ComposeWorldPassViewKeywords(kForwardColorIbl, fogAndReflections);

    const std::vector<VariantRequest> reached = MeshRowsFor(
        {{.PassKeywords = kForwardColorIbl, .AmbientOcclusion = true, .HeightFog = true, .Reflections = true}});
    for (const MaterialKeyword key : {gap, gap | MaterialKeyword::ScreenSpaceShadows, gap | MaterialKeyword::SkyLightSphere,
                                      ComposeWorldPassViewKeywords(kForwardColorIbl, {.Reflections = true,
                                                                                      .AmbientOcclusion = true,
                                                                                      .HeightFog = true})})
        EXPECT_TRUE(HoldsWorldPassInEveryBucket(reached, key)) << "world pass 0x" << std::hex << static_cast<uint64_t>(key);

    const std::vector<VariantRequest> notReached =
        MeshRowsFor({{.PassKeywords = kForwardColorIbl, .AmbientOcclusion = true, .Reflections = true}});
    EXPECT_FALSE(HoldsWorldPassInEveryBucket(notReached, gap));
    EXPECT_EQ(notReached.size(), MeshRowsFor({}).size()) << "a reach the table already cooks adds no row";

    // A project with a DDGI volume and height fog reaches the fogged NormalRoughness variant automatically.
    const WorldPassViewState fogAndDdgiNormal{.NormalRoughness = true, .HeightFog = true, .DDGI = true};
    ASSERT_TRUE(IsDeclaredNotCooked(kForwardColorIbl, fogAndDdgiNormal));
    const MaterialKeyword ddgiNormalGap = ComposeWorldPassViewKeywords(kForwardColorIbl, fogAndDdgiNormal);
    const std::vector<VariantRequest> ddgiReached =
        MeshRowsFor({{.PassKeywords = kForwardColorIbl, .HeightFog = true, .DDGI = true}});
    EXPECT_TRUE(HoldsWorldPassInEveryBucket(ddgiReached, ddgiNormalGap));
}
