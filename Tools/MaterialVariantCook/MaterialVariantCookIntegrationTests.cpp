#include <gtest/gtest.h>

#include "AssetCore/PathNormalization.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MaterialAsset.h"
#include "Assets/MeshLODGeometry.h"
#include "Assets/MaskDemotion.h"
#include "Assets/ModelAsset.h"
#include "Assets/TextureAlphaFacts.h"
#include "Assets/Packages/PackageMounts.h"
#include "Assets/Packages/PackageResolver.h"
#include "CBTTerrainECS/CBTRenderFeature.h"
#include "CBTTerrainECS/CBTTerrainMaterial.h"
#include "Engine/Build/CancellableShellProcess.h"
#include "Engine/Build/MaterialVariantCookTool.h"
#include "Engine/Rendering/MaterialPrewarmVariants.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/MaterialShaderPackageBuilder.h"
#include "Engine/Rendering/PackageShaderDirs.h"
#include "Engine/Rendering/ShaderGraphMaterial.h"
#include "Engine/Rendering/TextureService.h"
#include "Particles/Rendering/ParticleMaterials.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RendererProfile.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "Rendering/Materials/Shader/ShaderComposer.h"
#include "Rendering/Materials/Shader/ShaderProfileDefines.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/ShaderCache/ShaderProgramIndex.h"
#include "ShippedMeshLayoutPairs.h"
#include "Source/Materials/Shader/SpirvInstructions.h"
#include "StagedTestPaths.h"
#include "TerrainGrass/GrassComputePrograms.h"
#include "TestTempDir.h"
#include "Types/FlatMap.h"
#include "Types/PathUtils.h"
#include "MeshVariantTable.h"
#include "Ocean/OceanPlanarReflection.h"
#include "Ocean/OceanSurfaceMaterial.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <memory>
#include <regex>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

namespace
{
namespace fs = std::filesystem;

void CopyGraphSamples(const fs::path& project)
{
    const fs::path source = GameEngine::TestPaths::StagedRoot() / "Assets/Materials/Graph";
    ASSERT_TRUE(fs::is_regular_file(source / "GraphSamplePBR.material"));
    ASSERT_TRUE(fs::is_regular_file(source / "PreviewSphereTest.material"));
    const fs::path graphs = project / "Assets/Materials/Graph";
    fs::create_directories(graphs);
    fs::copy(source, graphs, fs::copy_options::recursive);
}

// The repository's script, as the web editor's cook uses: setup.py provisions naga
// and tint in the toolchain directory beside it, where the script looks first.
fs::path ShaderCookScript()
{
    return fs::path(GE_RENDERER_REPO_ROOT) / "Tools/ShaderCook/shadercook.py";
}

GameEngine::ShellProcessResult Cook(const fs::path& project, bool web = false,
                                    const std::vector<std::string>& extraArguments = {})
{
    const fs::path fixtures = GameEngine::TestPaths::StagedRoot();
    const fs::path executableDirectory = GameEngine::TestPaths::ExecutableDirectory();
    const fs::path tool = executableDirectory.parent_path() / "Tools" /
                          GE_MATERIAL_VARIANT_COOK_FILENAME;
    std::vector<std::string> arguments{
        "--project", GameEngine::PathToUtf8(project / "Assets"),
        "--engine-shaders", GameEngine::PathToUtf8(fixtures / "Engine/Modules/Rendering/Shaders"),
        "--package-shaders", GameEngine::PathToUtf8(fixtures / "Engine/Modules/GPUFogParticles/Shaders"),
        "--package-shaders", GameEngine::PathToUtf8(executableDirectory /
            "Fixtures/MaterialVariantCook/PackageShaders"),
        "--cache", GameEngine::PathToUtf8(project / ".Cache/Shaders"), "--verify"};
    arguments.insert(arguments.end(), extraArguments.begin(), extraArguments.end());
    if (web)
    {
        arguments.emplace_back("--web");
        arguments.emplace_back("--shadercook");
        arguments.push_back(ShaderCookScript().string());
    }
    // The web cook translates every built-in target; on a loaded host it takes 25 minutes.
    return GameEngine::RunProcessCaptured(tool.string(), arguments, std::chrono::minutes(45));
}

std::size_t CookedVariantCount(const std::string& output, const std::string& material)
{
    const std::string prefix = "  ok   " + material + " [";
    std::size_t count = 0;
    std::size_t position = 0;
    while ((position = output.find(prefix, position)) != std::string::npos)
    {
        ++count;
        position += prefix.size();
    }
    return count;
}

// The rows `material` cooked whose row name carries the vertex-colour stream ("+color").
std::size_t CookedVertexColorVariantCount(const std::string& output, const std::string& material)
{
    const std::string prefix = "  ok   " + material + " [";
    std::size_t count = 0;
    std::size_t position = 0;
    while ((position = output.find(prefix, position)) != std::string::npos)
    {
        position += prefix.size();
        const std::string row = output.substr(position, output.find(']', position) - position);
        count += row.find("+color") != std::string::npos ? 1u : 0u;
    }
    return count;
}

// A cook that verified, and the table it cooked: the imported mesh materials (the built-in default PBR)
// with their vertex-colour rows, a project's materials with the same table less those rows, and no
// particle shape with any.
void CheckCook(const GameEngine::ShellProcessResult& result)
{
    ASSERT_FALSE(result.cancelled) << result.output;
    ASSERT_EQ(result.exitCode, 0) << result.output;
    EXPECT_NE(result.output.find("verify: every cooked variant resolves with no compiler"),
              std::string::npos) << result.output;
    const auto controlCount = CookedVariantCount(result.output, "engine-default-pbr");
    const auto controlColorCount = CookedVertexColorVariantCount(result.output, "engine-default-pbr");
    ASSERT_GT(controlCount, 0u) << result.output;
    EXPECT_GT(controlColorCount, 0u) << "the default material cooks the vertex-colour rows\n" << result.output;
    for (const char* sample : {"GraphSamplePBR", "PreviewSphereTest"})
        EXPECT_EQ(CookedVariantCount(result.output, sample), controlCount - controlColorCount)
            << sample << '\n' << result.output;
    const std::size_t shapes = GameEngine::Particles::ParticleRenderMaterialShapes().size();
    for (std::size_t shape = 0; shape < shapes; ++shape)
        EXPECT_EQ(CookedVertexColorVariantCount(result.output, "particles-" + std::to_string(shape)), 0u)
            << "particles-" << shape << " cooks no vertex-colour row\n" << result.output;
}

std::set<std::string> FileNames(const fs::path& directory)
{
    std::set<std::string> names;
    for (const auto& entry : fs::directory_iterator(directory))
        names.insert(entry.path().filename().string());
    return names;
}

// A project whose one material binds a height map on the standard surface, which is the whole opt-in
// to the relief march; the map's GUID need not resolve for the program to compose.
void WriteReliefMaterial(const fs::path& project)
{
    const fs::path materials = project / "Assets/Materials";
    fs::create_directories(materials);
    std::ofstream(materials / "Relief.material") << R"({
  "schemaVersion": 3,
  "materialName": "Relief",
  "lightingModel": "StandardPBR",
  "alphaMode": "Opaque",
  "surfaceShader": "Surfaces/standard_pbr.glsl",
  "textures": {
    "heightMap": {"guid": "69a5e97a-f000-40f6-924c-c14f53956ed3", "path": "Textures/height.png"}
  }
})";
}

// A material under `assets` whose surface is a file of its own: Materials/<name>.material on
// Materials/Surfaces/<name>.glsl, the engine's unlit surface under another name.
void WriteProjectSurfaceMaterial(const fs::path& assets, const std::string& name)
{
    fs::create_directories(assets / "Materials/Surfaces");
    std::ofstream(assets / "Materials" / (name + ".material")) << R"({
  "schemaVersion": 3,
  "materialName": ")" << name << R"(",
  "lightingModel": "Unlit",
  "alphaMode": "Opaque",
  "surfaceShader": "Materials/Surfaces/)" << name << R"(.glsl"
})";
    std::ifstream unlit(GameEngine::TestPaths::StagedRoot() / "Engine/Modules/Rendering/Shaders/Surfaces/unlit_solid.glsl");
    ASSERT_TRUE(unlit.is_open());
    std::ofstream(assets / "Materials/Surfaces" / (name + ".glsl")) << "// " << name << '\n' << unlit.rdbuf();
}

// Each cooked variant of `material` with its package, from the cook's "  ok   <material> [<variant>]
// -> <package>" lines. The package is UTF-8 text.
std::vector<std::pair<std::string, fs::path>> CookedPackages(const std::string& output, const std::string& material)
{
    std::vector<std::pair<std::string, fs::path>> packages;
    const std::string prefix = "  ok   " + material + " [";
    const std::string arrow = "] -> ";
    std::size_t position = 0;
    while ((position = output.find(prefix, position)) != std::string::npos)
    {
        const std::size_t variantStart = position + prefix.size();
        const std::size_t arrowAt = output.find(arrow, variantStart);
        const std::size_t lineEnd = output.find_first_of("\r\n", variantStart);
        if (arrowAt == std::string::npos || arrowAt > lineEnd)
            break;
        packages.emplace_back(output.substr(variantStart, arrowAt - variantStart),
                              GameEngine::PathFromUtf8(std::string_view(output).substr(
                                  arrowAt + arrow.size(), lineEnd - arrowAt - arrow.size())));
        position = lineEnd;
    }
    return packages;
}

// The pass keywords in the name of a cooked row that the cook named by its key: the hex of a prewarm row
// ("prewarm-0x...") and the decimal of a reached world pass row ("world-pass-..."). Empty for a table row.
std::optional<GameEngine::Rendering::MaterialKeyword> KeyNamedRowKeywords(std::string_view variant)
{
    constexpr std::pair<std::string_view, int> kPrefixes[] = {{"prewarm-0x", 16}, {"world-pass-", 10}};
    for (const auto& [prefix, base] : kPrefixes)
    {
        uint64_t value = 0;
        const char* end = variant.data() + variant.size();
        if (variant.starts_with(prefix) &&
            std::from_chars(variant.data() + prefix.size(), end, value, base).ec == std::errc())
            return static_cast<GameEngine::Rendering::MaterialKeyword>(value);
    }
    return std::nullopt;
}

// The capability interpolateAtOffset needs (gated on sampleRateShading).
constexpr uint32_t kCapabilityInterpolationFunction = 52;

// Whether a SPIR-V module declares `capability`.
bool DeclaresCapability(const std::vector<uint8_t>& bytes, uint32_t capability)
{
    const std::optional<std::vector<uint32_t>> words = GameEngine::Rendering::ReadSpirvWords(bytes);
    return words.has_value() && GameEngine::Rendering::SpirvDeclaresCapability(*words, capability);
}

// Two materials whose lobes the runtime compiles into every program it asks for: a clear coat, and a
// transmissive glass, which the transmissive pass also draws with the scene-colour grab bound.
void WriteLobeMaterials(const fs::path& project)
{
    const fs::path materials = project / "Assets/Materials";
    fs::create_directories(materials);
    std::ofstream(materials / "ClearCoat.material") << R"({
  "schemaVersion": 3,
  "materialName": "ClearCoat",
  "lightingModel": "StandardPBR",
  "alphaMode": "Opaque",
  "surfaceShader": "Surfaces/standard_pbr.glsl",
  "properties": {"enableClearCoat": true, "clearCoat": 1.0, "clearCoatRoughness": 0.1}
})";
    std::ofstream(materials / "Glass.material") << R"({
  "schemaVersion": 3,
  "materialName": "Glass",
  "lightingModel": "StandardPBR",
  "alphaMode": "Opaque",
  "surfaceShader": "Surfaces/standard_pbr.glsl",
  "properties": {"enableTransmission": true, "transmissionWeight": 1.0}
})";
}

// A material on an authoring shader graph whose Vertex Output node is wired: the runtime registers it from the
// graph's nodes, the cook from the surface it materializes.
void WriteGraphSwayMaterial(const fs::path& project)
{
    const fs::path materials = project / "Assets/Materials";
    fs::create_directories(materials);
    std::ofstream(materials / "GraphSway.glsl") << "// @sg-graph     GraphSway\n"
                                                   "// @sg-version   1\n"
                                                   "// @sg-stage     both\n"
                                                   "// @sg-lighting  StandardPBR\n"
                                                   "// @sg-node      in type=EngineInput pos=(0,0)\n"
                                                   "// @sg-node      out type=SurfaceOutput pos=(300,0)\n"
                                                   "// @sg-node      vout type=VertexOutput pos=(300,200)\n"
                                                   "// @sg-edge      in.Normal -> vout.PositionOffset\n";
    std::ofstream(materials / "GraphSway.material") << R"({
  "schemaVersion": 3,
  "materialName": "GraphSway",
  "lightingModel": "StandardPBR",
  "alphaMode": "Opaque",
  "surfaceShader": "GraphSway.glsl"
})";
}

// The world passes the shipped render graphs draw a material with: ForwardPlus.rendergraph's, and the one
// without IBL that Web.rendergraph draws and prewarm asks for before a graph is applied.
constexpr GameEngine::Rendering::MaterialKeyword kWebWorldPass =
    GameEngine::Rendering::MaterialKeyword::Instanced | GameEngine::Rendering::MaterialKeyword::ForwardPlus |
    GameEngine::Rendering::MaterialKeyword::Shadows;
constexpr GameEngine::Rendering::MaterialKeyword kForwardPlusWorldPass =
    kWebWorldPass | GameEngine::Rendering::MaterialKeyword::IBL;

// The world passes a material's colour pass is drawn with: the shipped graphs' (kForwardPlusWorldPass,
// kWebWorldPass), and each world pass the mesh table declares for a view's per-view keywords (GTAO,
// SSSR, DDGI), with and without contact shadows. The colour pass draws a crossfading tail under every
// one of them. The world pass of a view with an AO volume and the height fog comes from the renderer's own
// ComposeWorldPassViewKeywords, not from the table, so a table that lacks it fails here.
std::vector<GameEngine::Rendering::MaterialKeyword> ColourWorldPasses()
{
    using GameEngine::Rendering::MaterialKeyword;
    const MaterialKeyword fogAndAmbientOcclusion = GameEngine::Rendering::ComposeWorldPassViewKeywords(
        kForwardPlusWorldPass, {.AmbientOcclusion = true, .HeightFog = true});
    std::vector<MaterialKeyword> passes = {kForwardPlusWorldPass, kWebWorldPass, fogAndAmbientOcclusion,
                                           fogAndAmbientOcclusion | MaterialKeyword::ScreenSpaceShadows};
    for (const auto& row : GameEngine::Tools::MaterialCook::kMeshVariants)
        if (GameEngine::Rendering::HasKeyword(row.PassKeywords, MaterialKeyword::ForwardPlus))
            for (const MaterialKeyword pass : {row.PassKeywords, row.PassKeywords | MaterialKeyword::ScreenSpaceShadows})
                if (std::find(passes.begin(), passes.end(), pass) == passes.end())
                    passes.push_back(pass);
    return passes;
}

// Every key the runtime's prewarm asks for when it registers the material at `materialPath`, under each world
// pass the colour pass draws with. The base key is derived as registration derives it: the layout from the
// asset and its surface, the modifier form through ApplyVertexModifierKeyword.
std::vector<GameEngine::Rendering::ShaderVariantKey> RuntimePrewarmKeys(const GameEngine::MaterialDocument& document,
                                                                        const fs::path& materialPath,
                                                                        const GameEngine::Rendering::MaterialBuildContext& context)
{
    using GameEngine::Rendering::MaterialKeyword;
    GameEngine::Rendering::ShaderVariantKey base = GameEngine::Engine::Renderer::DeriveBaseVariantKey(document);
    base.vertexFlags = GameEngine::Engine::Renderer::InferVertexAttributeFlagsFromDocument(
        document, materialPath,
        GameEngine::Rendering::ShaderComposer::ResolveSurfaceShaderPath(document.surfaceShader, materialPath.parent_path(), context));
    GameEngine::Rendering::ApplyVertexModifierKeyword(base, document, materialPath.parent_path(), context);
    std::vector<GameEngine::Rendering::ShaderVariantKey> keys;
    for (const MaterialKeyword worldPass : ColourWorldPasses())
    {
        const bool graphPass = worldPass == kForwardPlusWorldPass || worldPass == kWebWorldPass;
        for (const auto& key : GameEngine::Engine::Renderer::MaterialPrewarmVariantKeys(
                 base, worldPass, document.customVertexShader,
                 GameEngine::Engine::Renderer::DeriveRenderedAlphaMode(document), document.ignoreVertexColor))
            if ((graphPass || !GameEngine::Rendering::HasKeyword(key.materialKeywords, MaterialKeyword::SceneColorGrab)) &&
                std::find(keys.begin(), keys.end(), key) == keys.end())
                keys.push_back(key);
    }
    return keys;
}

// The keys the entity depth recorder asks for when it draws `document` in the camera prepass and the cascades:
// each pass's head and crossfade tail on the four colour layouts, and on their vertex-colour twins where the
// coverage reads the stream. Built with the recorder's own choice functions and pass keywords.
std::vector<GameEngine::Rendering::ShaderVariantKey> EntityDepthHeadKeys(const GameEngine::MaterialDocument& document)
{
    using namespace GameEngine::Engine::Renderer;
    using GameEngine::Rendering::MaterialKeyword;
    using GameEngine::Rendering::VertexAttributeFlags;
    GameEngine::Rendering::ShaderVariantKey base = DeriveBaseVariantKey(document);
    const GameEngine::MaterialAlphaMode alphaMode = DeriveRenderedAlphaMode(document);
    const bool transmissive = GameEngine::Rendering::HasKeyword(base.materialKeywords, MaterialKeyword::Transmission);
    std::vector<GameEngine::Rendering::ShaderVariantKey> keys;
    const auto add = [&base, &keys](VertexAttributeFlags flags, MaterialKeyword keywords)
    {
        GameEngine::Rendering::ShaderVariantKey key = base;
        key.vertexFlags = flags;
        key.materialKeywords |= keywords;
        if (std::find(keys.begin(), keys.end(), key) == keys.end())
            keys.push_back(key);
    };
    for (const DepthPassType pass : {DepthPassType::Prepass, DepthPassType::ShadowCascade, DepthPassType::TransmittanceCascade})
    {
        if (FilterDepthPassMaterial(pass, alphaMode, transmissive) != DepthPassMaterialFilter::Draws)
            continue;
        const bool readsVertexColor = DepthPassReadsVertexColor(pass, alphaMode) && !document.ignoreVertexColor;
        for (const VertexAttributeFlags layout : kPrewarmMeshLayouts)
            for (const VertexAttributeFlags colorLayout : {layout, layout | VertexAttributeFlags::HasColor})
            {
                if (colorLayout != layout && !readsVertexColor)
                    continue;
                const VertexAttributeFlags depthLayout = StrippedDepthVertexFlags(colorLayout);
                const DepthSegmentPipelineChoice head = ChooseDepthHeadPipeline(
                    kEntityDepthPassKeywords, pass, alphaMode == GameEngine::MaterialAlphaMode::Mask,
                    /*vertexModified=*/false, DepthPassOffersSharedDepth(pass, false),
                    WritesReliefDepth(base.materialKeywords),
                    GameEngine::Rendering::HasKeyword(base.materialKeywords, MaterialKeyword::SurfaceShadesAlongRay));
                const VertexAttributeFlags drawn =
                    DepthHeadVertexFlags(depthLayout, colorLayout, false, readsVertexColor, head.Keywords);
                if (!head.UseSharedDepth)
                    add(drawn, head.Keywords);
                if (DepthPassDrawsCrossfadeTails(pass))
                    add(drawn, ChooseDepthSegmentPipeline(head.Keywords, head.UseSharedDepth, head.ComposesFragment, true)
                                   .Keywords);
            }
    }
    return keys;
}

// Every key a draw of `document` on a mesh of layout `meshLayout` asks for: the colour pass and its crossfade tail under each
// world pass that `reaches` reach and the two the Player's prewarm asks for before a graph is applied (every
// ColourWorldPasses entry when `reaches` is empty), and the material's own depth heads of the camera prepass and the shadow
// cascade (a head on the shared depth pipeline asks for none).
std::vector<GameEngine::Rendering::ShaderVariantKey> MeshDrawKeys(
    const GameEngine::MaterialDocument& document, GameEngine::Rendering::VertexAttributeFlags meshLayout,
    std::span<const GameEngine::Rendering::WorldPassViewReach> reaches)
{
    using namespace GameEngine::Engine::Renderer;
    using GameEngine::Rendering::MaterialKeyword;
    using GameEngine::Rendering::VertexAttributeFlags;
    std::vector<MaterialKeyword> worldPasses =
        reaches.empty() ? ColourWorldPasses() : std::vector<MaterialKeyword>{kWebWorldPass, kForwardPlusWorldPass};
    for (const GameEngine::Rendering::WorldPassViewReach& reach : reaches)
        for (const GameEngine::Rendering::WorldPassViewState& state : GameEngine::Rendering::ReachedWorldPassViewStates(reach))
        {
            const MaterialKeyword worldPass = GameEngine::Rendering::ComposeWorldPassViewKeywords(reach.PassKeywords, state);
            if (std::find(worldPasses.begin(), worldPasses.end(), worldPass) == worldPasses.end())
                worldPasses.push_back(worldPass);
        }
    const GameEngine::Rendering::ShaderVariantKey base = DeriveBaseVariantKey(document);
    const GameEngine::MaterialAlphaMode alphaMode = DeriveRenderedAlphaMode(document);
    const VertexAttributeFlags colourLayout =
        GameEngine::Rendering::MaterialVertexFlags(meshLayout, document.ignoreVertexColor);
    std::vector<GameEngine::Rendering::ShaderVariantKey> keys;
    const auto add = [&](MaterialKeyword passKeywords, VertexAttributeFlags layout) {
        GameEngine::Rendering::ShaderVariantKey key = base;
        key.materialKeywords |= passKeywords;
        key.vertexFlags = layout;
        if (std::find(keys.begin(), keys.end(), key) == keys.end())
            keys.push_back(key);
    };
    for (const MaterialKeyword worldPass : worldPasses)
    {
        const MaterialKeyword colour = WorldEntityColorKeywords(worldPass, base.materialKeywords, alphaMode,
                                                                ReliefDepthSource::PrepassReadableMultisample);
        add(colour, colourLayout);
        add(colour | MaterialKeyword::LodCrossfade, colourLayout);
    }
    // Every entity depth head takes kEntityDepthPassKeywords, whatever the view's world pass.
    for (const DepthPassType pass : {DepthPassType::Prepass, DepthPassType::ShadowCascade})
    {
        if (FilterDepthPassMaterial(pass, alphaMode, false) != DepthPassMaterialFilter::Draws)
            continue;
        const DepthSegmentPipelineChoice head =
            ChooseDepthHeadPipeline(kEntityDepthPassKeywords, pass, alphaMode == GameEngine::MaterialAlphaMode::Mask, false,
                                    DepthPassOffersSharedDepth(pass, false),
                                    WritesReliefDepth(base.materialKeywords),
                                    GameEngine::Rendering::HasKeyword(base.materialKeywords,
                                                                      MaterialKeyword::SurfaceShadesAlongRay));
        const VertexAttributeFlags depthLayout = DepthHeadVertexFlags(
            StrippedDepthVertexFlags(colourLayout), colourLayout, false, DepthPassReadsVertexColor(pass, alphaMode), head.Keywords);
        if (!head.UseSharedDepth)
            add(head.Keywords, depthLayout);
        if (DepthPassDrawsCrossfadeTails(pass))
            add(ChooseDepthSegmentPipeline(head.Keywords, head.UseSharedDepth, head.ComposesFragment, true).Keywords,
                depthLayout);
    }
    return keys;
}

// The compile inputs the desktop cook keys its rows at, as a desktop device sets them: the full
// profile and SPIR-V 1.6. Restores the target on every exit.
struct ScopedDesktopCompileInputs
{
    using Target = GameEngine::Rendering::ShaderCompileService::SpirvTarget;
    ScopedDesktopCompileInputs() : Previous(GameEngine::Rendering::ShaderCompileService::MaxSupportedSpirv())
    {
        GameEngine::Rendering::ApplyShaderCompileProfile(GameEngine::Rendering::RendererProfile{});
        GameEngine::Rendering::ShaderCompileService::SetMaxSupportedSpirv(Target::Spirv_1_6);
    }
    ~ScopedDesktopCompileInputs() { GameEngine::Rendering::ShaderCompileService::SetMaxSupportedSpirv(Previous); }
    Target Previous;
};

// Restores the compile inputs a device and its profile set (the SPIR-V target, the compat profile,
// the interpolation functions) on every exit, including a failed assertion.
struct ScopedRestoredCompileInputs
{
    using Target = GameEngine::Rendering::ShaderCompileService::SpirvTarget;
    ScopedRestoredCompileInputs()
        : PreviousTarget(GameEngine::Rendering::ShaderCompileService::MaxSupportedSpirv()),
          PreviousCompat(GameEngine::Rendering::IsCompatShaderProfile()),
          PreviousInterpolationFunctions(GameEngine::Rendering::AreInterpolationFunctionsAvailable())
    {
    }
    ~ScopedRestoredCompileInputs()
    {
        GameEngine::Rendering::ShaderCompileService::SetMaxSupportedSpirv(PreviousTarget);
        GameEngine::Rendering::SetCompatShaderProfile(PreviousCompat);
        GameEngine::Rendering::SetInterpolationFunctionsAvailable(PreviousInterpolationFunctions);
    }
    Target PreviousTarget;
    bool PreviousCompat;
    bool PreviousInterpolationFunctions;
};

// Restores the compiler on every exit, including a failed assertion.
struct ScopedCookOnlyRuntime
{
    ScopedCookOnlyRuntime() { GameEngine::Rendering::ShaderCompileService::SetCompilerAvailable(false); }
    ~ScopedCookOnlyRuntime() { GameEngine::Rendering::ShaderCompileService::SetCompilerAvailable(true); }
};

// Builds `key` of the material at `materialPath` as the runtime's ShaderCompilationCache builds it: the
// compile spec's document, the key's keywords and layout.
GameEngine::Rendering::MaterialBuildResult BuildAsTheRuntime(const GameEngine::MaterialDocument& document,
                                                             const fs::path& materialPath, const std::string& name,
                                                             const GameEngine::Rendering::ShaderVariantKey& key,
                                                             GameEngine::Rendering::MaterialBuildContext& context)
{
    using namespace GameEngine;
    const Engine::Renderer::MaterialCompileSpec spec = Engine::Renderer::DeriveCompileSpec(document);
    MaterialDocument runtimeDocument{};
    runtimeDocument.surfaceShader = spec.surfaceShaderPath;
    runtimeDocument.lightingModel = spec.lightingModel;
    runtimeDocument.vertexModifier = spec.vertexModifierPath;
    runtimeDocument.customVertexShader = spec.customVertexShader;
    runtimeDocument.keywords = spec.userKeywords;
    if (spec.alphaTest)
        runtimeDocument.alphaMode = MaterialAlphaMode::Mask;
    const Engine::Renderer::MaterialShaderPackageBuilder builder(runtimeDocument, materialPath, name, context);
    return builder.Build(Rendering::ShaderSourceKind::SpirV, key.materialKeywords, key.vertexFlags);
}

// Expects every key in `keys` of the material at `materialPath` to build from `bundle`, without a
// compiler, as the runtime builds it (BuildAsTheRuntime).
void ExpectServedFromBundle(const GameEngine::MaterialDocument& document, const fs::path& materialPath,
                            const std::string& name, const std::vector<GameEngine::Rendering::ShaderVariantKey>& keys,
                            GameEngine::Rendering::MaterialBuildContext& context, const fs::path& bundle)
{
    using namespace GameEngine;
    for (const auto& key : keys)
    {
        const Rendering::MaterialBuildResult served = BuildAsTheRuntime(document, materialPath, name, key, context);
        EXPECT_TRUE(served.success)
            << name << " keywords 0x" << std::hex << static_cast<uint64_t>(key.materialKeywords) << " layout 0x"
            << static_cast<uint32_t>(key.vertexFlags) << std::dec
            << " was not cooked: " << (served.errors.empty() ? std::string{} : served.errors.front());
        EXPECT_EQ(served.generatedShaderPkgPath.parent_path().parent_path(), bundle)
            << name << " was served from " << PathToUtf8(served.generatedShaderPkgPath) << ", not from the bundle";
    }
}

// The rows of the record of the cook into `cache`, each package relative to `cache`, in record order.
// Empty when the cook wrote no record.
std::vector<std::string> RecordRows(const fs::path& cache)
{
    const std::optional<GameEngine::MaterialCookRecord> record = GameEngine::ReadMaterialCookRecord(cache);
    if (!record)
        return {};
    std::vector<std::string> rows;
    for (const fs::path& package : record->Packages)
        rows.push_back("package " + GameEngine::PathToUtf8(package.lexically_relative(cache)));
    for (const GameEngine::MaterialCookFailure& failure : record->Failures)
        rows.push_back("failed " + failure.Material + " [" + failure.Variant + "]");
    return rows;
}

// The count in the cook's summary line "MaterialVariantCook: <count> variant(s) <verb> ...", or -1.
long long SummaryCount(const std::string& output, const std::string& verb)
{
    std::smatch match;
    if (!std::regex_search(output, match, std::regex("MaterialVariantCook: ([0-9]+) variant\\(s\\) " + verb + " ")))
        return -1;
    return std::stoll(match[1].str());
}

GameEngine::FlatMap<std::string, fs::file_time_type> PackageWriteTimes(const fs::path& cache)
{
    GameEngine::FlatMap<std::string, fs::file_time_type> result;
    for (const auto& entry : fs::recursive_directory_iterator(cache))
        if (entry.path().extension() == ".shaderpkg")
            result.InsertOrAssign(entry.path().lexically_relative(cache).generic_string(), entry.last_write_time());
    return result;
}
} // namespace

TEST(MaterialVariantCookIntegration, CommittedGraphSamplesCookAndVerifyWithoutACompiler)
{
    GameEngine::TestUtils::ScopedTempDir project{
        GameEngine::TestUtils::MakeUniqueTempDirectory("material_graph_sample_cook")};
    ASSERT_NO_FATAL_FAILURE(CopyGraphSamples(project.Path()));
    const auto result = Cook(project.Path());
    ASSERT_NO_FATAL_FAILURE(CheckCook(result));
    // Every particle shape cooks exactly the particle renderer's request set and its sky light twins, not
    // the mesh-material table.
    std::vector<GameEngine::Tools::MaterialCook::VariantRequest> rows;
    for (const auto& variant : GameEngine::Particles::ParticleRenderVariants())
        rows.push_back({variant.Name, variant.PassKeywords, variant.VertexFlags});
    GameEngine::Tools::MaterialCook::ExpandSkyLightVariants(rows);
    std::set<std::string> requested;
    for (const auto& row : rows)
        requested.insert(row.Name);
    const std::size_t shapes = GameEngine::Particles::ParticleRenderMaterialShapes().size();
    for (std::size_t shape = 0; shape < shapes; ++shape)
    {
        std::set<std::string> cooked;
        for (const auto& [variant, package] : CookedPackages(result.output, "particles-" + std::to_string(shape)))
            cooked.insert(variant);
        EXPECT_EQ(cooked, requested) << "particles-" << shape;
    }
    const fs::path generated = project.Path() / ".Cache/Shaders/Generated";
    ASSERT_TRUE(fs::is_directory(generated)) << generated;
    std::size_t materializedSamples = 0;
    for (const auto& entry : fs::recursive_directory_iterator(generated))
        if (entry.path().extension() == ".glsl")
            ++materializedSamples;
    EXPECT_EQ(materializedSamples, 2u);
}

// A cook with eight workers records its packages and failures in the order of a cook with one, whatever order the
// builds finish in. The cook with one worker gives that order only, so it reuses the programs of the other cook.
TEST(MaterialVariantCookIntegration, ConcurrentCookReportsEveryVariantInTheSerialOrder)
{
    GameEngine::TestUtils::ScopedTempDir serial{
        GameEngine::TestUtils::MakeUniqueTempDirectory("material_cook_serial")};
    GameEngine::TestUtils::ScopedTempDir concurrent{
        GameEngine::TestUtils::MakeUniqueTempDirectory("material_cook_concurrent")};
    ASSERT_NO_FATAL_FAILURE(CopyGraphSamples(serial.Path()));
    ASSERT_NO_FATAL_FAILURE(WriteLobeMaterials(serial.Path()));
    fs::copy(serial.Path(), concurrent.Path(), fs::copy_options::recursive);

    const fs::path concurrentCache = concurrent.Path() / ".Cache" / "Shaders";
    const auto concurrentCook = Cook(concurrent.Path(), false, {"--particle-row", "base", "--jobs", "8"});
    ASSERT_NO_FATAL_FAILURE(CheckCook(concurrentCook));
    const auto serialCook = Cook(serial.Path(), false,
                                 {"--particle-row", "base", "--jobs", "1", "--reuse-cache", concurrentCache.string()});
    ASSERT_NO_FATAL_FAILURE(CheckCook(serialCook));
    EXPECT_EQ(SummaryCount(serialCook.output, "reused from"), SummaryCount(serialCook.output, "cooked from"))
        << "the concurrent cook compiled every variant, so the serial cook may compile none\n" << serialCook.output;

    // Each cook records packages under its own cache; the key directories must match.
    const std::vector<std::string> expected = RecordRows(serial.Path() / ".Cache" / "Shaders");
    ASSERT_GT(expected.size(), 1u) << serialCook.output;
    EXPECT_EQ(RecordRows(concurrentCache), expected);
}

// A program the editor already compiled is the same program under the same key: a cook given the
// editor's cache copies every program it holds into its own cache and compiles none of them.
TEST(MaterialVariantCookIntegration, ACookReusesWhatTheEditorCacheHolds)
{
    GameEngine::TestUtils::ScopedTempDir project{
        GameEngine::TestUtils::MakeUniqueTempDirectory("material_cook_reuse")};
    ASSERT_NO_FATAL_FAILURE(WriteLobeMaterials(project.Path()));
    const fs::path editorCache = project.Path() / ".Cache/Shaders";
    const auto seeded = Cook(project.Path(), false, {"--particle-row", "base"});
    ASSERT_FALSE(seeded.cancelled) << seeded.output;
    ASSERT_EQ(seeded.exitCode, 0) << seeded.output;
    const auto before = PackageWriteTimes(editorCache);
    ASSERT_FALSE(before.Empty());

    const fs::path exportCache = project.Path() / ".Build/MaterialVariantCook";
    const auto result = Cook(project.Path(), false,
                             {"--particle-row", "base", "--cache", exportCache.string(),
                              "--reuse-cache", editorCache.string()});
    ASSERT_FALSE(result.cancelled) << result.output;
    ASSERT_EQ(result.exitCode, 0) << result.output;
    const std::optional<GameEngine::MaterialCookRecord> record = GameEngine::ReadMaterialCookRecord(exportCache);
    ASSERT_TRUE(record) << result.output;
    ASSERT_FALSE(record->Packages.empty()) << result.output;
    for (const fs::path& package : record->Packages)
        EXPECT_TRUE(fs::is_regular_file(package) && !package.lexically_relative(exportCache).empty() &&
                    *package.lexically_relative(exportCache).begin() != "..")
            << package << " is not a program in the export's cache";
    // The record holds each package once, and variants can share one, so the counts come from the summary.
    EXPECT_GT(SummaryCount(result.output, "cooked from"), 0) << result.output;
    EXPECT_EQ(SummaryCount(result.output, "reused from"), SummaryCount(result.output, "cooked from"))
        << "every variant was in the editor's cache, so none may compile\n" << result.output;
    EXPECT_TRUE(std::ranges::equal(PackageWriteTimes(editorCache), before)) << "the cook wrote to the editor's cache";
}

// The tool prints each verification stage. The desktop cook without
// --reuse-cache ends with its summary, after the progress and the last logger message.
TEST(MaterialVariantCookIntegration, NoLogLineFollowsTheCookSummary)
{
    GameEngine::TestUtils::ScopedTempDir project{
        GameEngine::TestUtils::MakeUniqueTempDirectory("material_cook_summary")};
    ASSERT_NO_FATAL_FAILURE(WriteLobeMaterials(project.Path()));
    const auto result = Cook(project.Path(), false, {"--particle-row", "base"});
    ASSERT_FALSE(result.cancelled) << result.output;
    ASSERT_EQ(result.exitCode, 0) << result.output;
    const std::string& output = result.output;
    const auto variants = output.find("verify: material variants 0/");
    const auto compute = output.find("verify: compute programs ");
    const auto index = output.find("verify: program index ");
    const auto complete = output.find("verify: every cooked variant resolves with no compiler");
    ASSERT_NE(complete, std::string::npos);
    EXPECT_LT(variants, compute);
    EXPECT_LT(compute, index);
    EXPECT_LT(index, complete);
    const std::string tail = output.substr(output.size() - std::min<std::size_t>(output.size(), 4096));
    ASSERT_TRUE(output.ends_with('\n')) << "the output ends mid-line:\n" << tail;
    const std::size_t lastLineEnd = output.find_last_not_of("\r\n") + 1;
    const std::size_t lastLineStart = output.find_last_of("\r\n", lastLineEnd - 1) + 1;
    const std::string lastLine = output.substr(lastLineStart, lastLineEnd - lastLineStart);
    EXPECT_TRUE(lastLine.starts_with("MaterialVariantCook: ") &&
                lastLine.find(" variant(s) cooked from ") != std::string::npos)
        << "the last line is not the summary:\n" << tail;
}

// The export reads the world passes the shipped graph and scenes reach (ReadWorldPassViewReach), and the cook
// cooks a lit material's rows for a state the declared table lacks only when the scenes reach it. Of the table it
// keeps the base and depth rows and the world passes the Player's prewarm asks for before a graph is applied
// (kForwardColor, kForwardColorIbl): no row of a state that no scene reaches.
TEST(MaterialVariantCookIntegration, TheCookCooksTheWorldPassStatesTheExportReachesAndNoOther)
{
    using GameEngine::Rendering::MaterialKeyword;
    const std::string graph = R"({"passes": [{"id": "Fog", "type": "HeightFogParamsUpload"},
        {"id": "World", "type": "WorldRender", "keywords": ["ForwardPlus", "Instanced", "Shadows", "IBL"]}]})";
    const MaterialKeyword fogAndReflections = GameEngine::Rendering::ComposeWorldPassViewKeywords(
        kForwardPlusWorldPass, {.Reflections = true, .HeightFog = true});
    const std::string reachedRow = "world-pass-" + std::to_string(static_cast<uint64_t>(fogAndReflections));
    for (const bool reached : {true, false})
    {
        GameEngine::TestUtils::ScopedTempDir project{
            GameEngine::TestUtils::MakeUniqueTempDirectory("material_cook_world_pass_reach")};
        ASSERT_NO_FATAL_FAILURE(WriteLobeMaterials(project.Path()));
        const std::unordered_set<std::string> components =
            reached ? std::unordered_set<std::string>{"HeightFogEffect", "ScreenSpaceReflectionsEffect"}
                    : std::unordered_set<std::string>{"Transform"};
        const auto reaches = GameEngine::ReadWorldPassViewReach(graph, components);
        ASSERT_EQ(reaches.size(), 1u);
        ASSERT_EQ(reaches[0].PassKeywords, kForwardPlusWorldPass);
        // A folder name that no Windows ANSI code page of a Latin script can spell reaches the tool intact.
        const fs::path reachFile =
            project.Path() / GameEngine::PathFromUtf8("\xE6\x97\xA5\xE6\x9C\xAC") / "world-pass-reach.txt";
        std::string error;
        ASSERT_TRUE(GameEngine::WriteWorldPassViewReach(reachFile, reaches, error)) << error;

        const auto result = Cook(project.Path(), false,
                                 {"--particle-row", "base", "--world-pass-reach", GameEngine::PathToUtf8(reachFile)});
        ASSERT_FALSE(result.cancelled) << result.output;
        ASSERT_EQ(result.exitCode, 0) << result.output;
        RecordProperty(reached ? "CookedWithReach" : "CookedWithoutReach",
                       static_cast<int>(SummaryCount(result.output, "cooked")));
        const MaterialKeyword unreached =
            MaterialKeyword::DDGI | MaterialKeyword::GTAO |
            (reached ? MaterialKeyword::None : MaterialKeyword::SSSRNormalRoughness | MaterialKeyword::HeightFog);
        std::size_t keptTableRows = 0;
        for (const auto& [variant, package] : CookedPackages(result.output, "ClearCoat"))
        {
            if (const auto keywords = KeyNamedRowKeywords(variant))
                EXPECT_TRUE((*keywords & unreached) == MaterialKeyword::None) << variant << ": no scene reaches it";
            for (const auto& row : GameEngine::Tools::MaterialCook::kMeshVariants)
            {
                const bool colour = GameEngine::Rendering::HasKeyword(row.PassKeywords, MaterialKeyword::ForwardPlus);
                const bool prewarmed = row.PassKeywords == kWebWorldPass || row.PassKeywords == kForwardPlusWorldPass;
                if (colour && !prewarmed && variant.starts_with(row.Name))
                    ADD_FAILURE() << variant << " comes from the table's row " << row.Name << ": no scene reaches it";
                keptTableRows += colour && prewarmed && variant == row.Name;
            }
        }
        EXPECT_EQ(keptTableRows, 8u) << "the cook dropped a world pass the Player's prewarm asks for";
        std::size_t reachedRows = 0;
        std::uintmax_t reachedBytes = 0;
        for (const auto& [variant, package] : CookedPackages(result.output, "ClearCoat"))
            if (variant.starts_with(reachedRow))
            {
                ++reachedRows;
                std::error_code ec;
                const std::uintmax_t size = fs::file_size(package, ec);
                reachedBytes += ec ? 0 : size;
            }
        if (!reached)
        {
            EXPECT_EQ(reachedRows, 0u) << "a state no scene reaches was cooked";
            continue;
        }
        EXPECT_GT(reachedRows, 0u) << "the cook did not cook the reached state " << reachedRow;
        RecordProperty("ReachedRows", static_cast<int>(reachedRows));
        RecordProperty("ReachedRowBytes", std::to_string(reachedBytes));
    }
}

// The material build hands paths on as path::string() text. The tool has UTF-8 as its code page
// (cmake/Utf8CodePage.cmake), so a project in a folder with letters outside the code page of the system cooks.
TEST(MaterialVariantCookIntegration, AProjectUnderAFolderOutsideTheCodePageCooks)
{
    GameEngine::TestUtils::ScopedTempDir root{GameEngine::TestUtils::MakeUniqueTempDirectory("material_cook_code_page")};
    const fs::path project = root.Path() / GameEngine::PathFromUtf8("\xE6\x97\xA5\xE6\x9C\xAC");
    ASSERT_NO_FATAL_FAILURE(WriteLobeMaterials(project));

    const auto result = Cook(project, false, {"--particle-row", "base"});
    ASSERT_FALSE(result.cancelled) << result.output;
    EXPECT_EQ(result.exitCode, 0) << result.output;
    EXPECT_GT(SummaryCount(result.output, "cooked"), 0) << result.output;
}

// A material that does not load is a failure of the record, so the export's warning names it.
TEST(MaterialVariantCookIntegration, AMaterialThatDoesNotLoadIsAFailureOfTheRecord)
{
    GameEngine::TestUtils::ScopedTempDir project{
        GameEngine::TestUtils::MakeUniqueTempDirectory("material_cook_unloaded")};
    const fs::path broken = project.Path() / "Assets/Materials/Broken.material";
    fs::create_directories(broken.parent_path());
    std::ofstream(broken, std::ios::binary) << "{ not a material";
    const auto result = Cook(project.Path(), false, {"--particle-row", "base"});
    ASSERT_FALSE(result.cancelled) << result.output;
    EXPECT_EQ(result.exitCode, 1) << result.output;

    const fs::path cache = project.Path() / ".Cache/Shaders";
    const std::optional<GameEngine::MaterialCookRecord> record = GameEngine::ReadMaterialCookRecord(cache);
    ASSERT_TRUE(record) << result.output;
    EXPECT_FALSE(record->Packages.empty()) << "the other materials cook";
    ASSERT_EQ(record->Failures.size(), 1u) << result.output;
    const GameEngine::MaterialCookFailure& failure = record->Failures.front();
    EXPECT_EQ(GameEngine::PathFromUtf8(failure.Material).filename(), "Broken.material") << failure.Material;
    EXPECT_TRUE(failure.Variant.empty()) << failure.Variant;
    EXPECT_FALSE(failure.Reason.empty());

    const GameEngine::MaterialCookOutcome outcome =
        GameEngine::ReadMaterialCookOutcome(cache, result.exitCode, result.output);
    EXPECT_NE(outcome.Warning.find("load or prepare these materials. Fix each material, then export again:\n  " +
                                   failure.Material + ": " + failure.Reason),
              std::string::npos)
        << outcome.Warning;
}

// A failed variant of a material with a non-ASCII file name is a UTF-8 row, so the record keeps the
// packages of the other materials. The row names the material's path, and the export's warning gives the
// compiler's message with the file and line.
TEST(MaterialVariantCookIntegration, AFailedVariantOfANonAsciiMaterialKeepsTheRecordReadable)
{
    GameEngine::TestUtils::ScopedTempDir project{
        GameEngine::TestUtils::MakeUniqueTempDirectory("material_cook_non_ascii")};
    const std::string name = "Gr\xC3\xA4ser";
    const fs::path assets = project.Path() / "Assets";
    fs::create_directories(assets / "Materials/Surfaces");
    std::ofstream(assets / "Materials" / GameEngine::PathFromUtf8(name + ".material")) << R"({
  "schemaVersion": 3,
  "materialName": "Grass",
  "lightingModel": "Unlit",
  "alphaMode": "Opaque",
  "surfaceShader": "Materials/Surfaces/broken.glsl"
})";
    std::ofstream(assets / "Materials/Surfaces/broken.glsl") << "this is not GLSL\n";
    const auto result = Cook(project.Path(), false, {"--particle-row", "base"});
    ASSERT_FALSE(result.cancelled) << result.output;
    EXPECT_EQ(result.exitCode, 1) << result.output;

    const fs::path cache = project.Path() / ".Cache/Shaders";
    const std::optional<GameEngine::MaterialCookRecord> record = GameEngine::ReadMaterialCookRecord(cache);
    ASSERT_TRUE(record) << result.output;
    EXPECT_FALSE(record->Packages.empty()) << "the other materials cook";
    ASSERT_FALSE(record->Failures.empty()) << result.output;
    for (const GameEngine::MaterialCookFailure& failure : record->Failures)
    {
        EXPECT_EQ(GameEngine::PathFromUtf8(failure.Material).filename(), GameEngine::PathFromUtf8(name + ".material"))
            << failure.Material;
        EXPECT_FALSE(failure.Variant.empty()) << failure.Reason;
    }

    EXPECT_NE(record->Failures.front().Reason.find("Defines:"), std::string::npos) << "the head the warning cuts off";
    const GameEngine::MaterialCookOutcome outcome =
        GameEngine::ReadMaterialCookOutcome(cache, result.exitCode, result.output);
    const std::string line = "\n  " + record->Failures.front().Material + " [";
    const std::size_t at = outcome.Warning.find(line);
    ASSERT_NE(at, std::string::npos) << outcome.Warning;
    const std::size_t start = at + line.size();
    const std::string listed = outcome.Warning.substr(start, outcome.Warning.find('\n', start) - start);
    EXPECT_NE(listed.find("broken.glsl:1: error"), std::string::npos) << outcome.Warning;
    EXPECT_EQ(listed.find("Defines:"), std::string::npos) << outcome.Warning;
}

// A cook into a shader cache in a folder with letters outside the code page records each package under that
// folder, and its program index serves every key that the runtime prewarms for the cooked material.
TEST(MaterialVariantCookIntegration, ACookIntoACacheFolderOutsideTheCodePageRecordsAndIndexesItsPrograms)
{
    using namespace GameEngine;
    TestUtils::ScopedTempDir project{TestUtils::MakeUniqueTempDirectory("material_cook_cache_text")};
    const fs::path assets = project.Path() / "Assets";
    ASSERT_NO_FATAL_FAILURE(WriteProjectSurfaceMaterial(assets, "Shipped"));
    // Greek and Hebrew letters: no code page holds both.
    const fs::path cache = project.Path() / PathFromUtf8("Cache-\xCE\xB1\xCE\xB2\xD7\x91\xD7\x92") / "Shaders";
    const ShellProcessResult result = Cook(project.Path(), false, {"--particle-row", "base", "--cache", PathToUtf8(cache)});
    ASSERT_FALSE(result.cancelled) << result.output;
    ASSERT_EQ(result.exitCode, 0) << result.output;

    const std::optional<MaterialCookRecord> record = ReadMaterialCookRecord(cache);
    ASSERT_TRUE(record) << result.output;
    ASSERT_FALSE(record->Packages.empty()) << result.output;
    for (const fs::path& package : record->Packages)
        EXPECT_TRUE(fs::is_regular_file(package) && !RelativePathUnderRoot(package, cache).empty())
            << PathToUtf8(package) << " is not a program in the cache";

    const ScopedRestoredCompileInputs restoredInputs;
    const ScopedDesktopCompileInputs desktopInputs;
    const fs::path fixtures = TestPaths::StagedRoot();
    Rendering::MaterialBuildContext context;
    context.AdapterShaderDir = fixtures / "Engine/Modules/Rendering/Shaders";
    context.PackageShaderDirs = {fixtures / "Engine/Modules/GPUFogParticles/Shaders",
                                 TestPaths::ExecutableDirectory() / "Fixtures/MaterialVariantCook/PackageShaders"};
    context.ProjectRoots = {assets};
    context.AssetSourceRoots.push_back({"project", assets});
    context.ReadOnlyCacheRoots = {cache};
    context.CacheRoot = project.Path() / "UserData/.Cache/Shaders";
    std::string reason;
    const auto index = Rendering::ShaderProgramIndex::Load(cache / Rendering::kShaderProgramIndexFileName, context, &reason);
    ASSERT_NE(index, nullptr) << reason;
    context.ProgramIndex = index;

    const fs::path materialPath = assets / "Materials/Shipped.material";
    MaterialAsset asset(GUID::Generate(), materialPath);
    ASSERT_TRUE(asset.Load()) << PathToUtf8(materialPath);
    const auto keys = RuntimePrewarmKeys(asset.GetDocument(), materialPath, context);
    ASSERT_FALSE(keys.empty());
    {
        ScopedCookOnlyRuntime cookOnly;
        ExpectServedFromBundle(asset.GetDocument(), materialPath, "Shipped", keys, context, cache);
    }
    EXPECT_EQ(index->GetCounts().Hits, keys.size()) << "the program index does not serve every key";

    // That cache is also a cache to reuse, for a cook into a second such folder.
    const fs::path exportCache = project.Path() / PathFromUtf8("Export-\xCE\xB3\xCE\xB4\xD7\x93\xD7\x94") / "Shaders";
    const ShellProcessResult reuse = Cook(project.Path(), false,
                                          {"--particle-row", "base", "--cache", PathToUtf8(exportCache),
                                           "--reuse-cache", PathToUtf8(cache)});
    ASSERT_FALSE(reuse.cancelled) << reuse.output;
    ASSERT_EQ(reuse.exitCode, 0) << reuse.output;
    EXPECT_GT(SummaryCount(reuse.output, "reused from"), 0) << reuse.output;
}

// A graph material names its generated surface in the cache as UTF-8 text. So the graph materials cook into a
// cache folder with Greek and Hebrew letters on every host, also where the code page cannot spell the folder.
TEST(MaterialVariantCookIntegration, GraphMaterialsCookIntoACacheFolderOutsideTheCodePage)
{
    using namespace GameEngine;
    TestUtils::ScopedTempDir project{TestUtils::MakeUniqueTempDirectory("material_cook_graph_cache_text")};
    ASSERT_NO_FATAL_FAILURE(CopyGraphSamples(project.Path()));
    const fs::path cache = project.Path() / PathFromUtf8("Cache-\xCE\xB1\xCE\xB2\xD7\x91\xD7\x92") / "Shaders";
    const ShellProcessResult result = Cook(project.Path(), false, {"--particle-row", "base", "--cache", PathToUtf8(cache)});
    CheckCook(result);
}

TEST(MaterialVariantCookIntegration, RelocatedGraphSamplesReuseEveryCookedPackage)
{
    GameEngine::TestUtils::ScopedTempDir original{
        GameEngine::TestUtils::MakeUniqueTempDirectory("material_graph_original")};
    GameEngine::TestUtils::ScopedTempDir relocated{
        GameEngine::TestUtils::MakeUniqueTempDirectory("material_graph_relocated")};
    ASSERT_NO_FATAL_FAILURE(CopyGraphSamples(original.Path()));
    ASSERT_NO_FATAL_FAILURE(CheckCook(Cook(original.Path())));
    fs::copy(original.Path(), relocated.Path(), fs::copy_options::recursive);
    const fs::path cache = relocated.Path() / ".Cache/Shaders";
    const auto before = PackageWriteTimes(cache);
    ASSERT_FALSE(before.Empty());
    ASSERT_NO_FATAL_FAILURE(CheckCook(Cook(relocated.Path())));
    EXPECT_TRUE(std::ranges::equal(PackageWriteTimes(cache), before))
        << "Relocating a cooked project must neither add nor rewrite shader packages";
}

// A cooked graph variant is found at runtime only if the cook and the runtime
// name its generated surface alike: the cook from its --project and --scan
// roots, the runtime from its mount table. The samples sit at one relative path
// in the project, in an embedded package whose alias the cook derives from its
// manifest, and in a root named by a mixed-case --scan-alias that the runtime
// lower-cases; no two of them may share a surface.
TEST(MaterialVariantCookIntegration, CookNamesGraphSurfacesLikeTheRuntimeMountTable)
{
    using namespace GameEngine;
    TestUtils::ScopedTempDir project{TestUtils::MakeUniqueTempDirectory("material_graph_mounts")};
    TestUtils::ScopedTempDir extra{TestUtils::MakeUniqueTempDirectory("material_graph_extra")};
    TestUtils::ScopedTempDir runtime{TestUtils::MakeUniqueTempDirectory("material_graph_runtime")};
    const fs::path package = project.Path() / "Packages/graph.samples_kit";
    ASSERT_NO_FATAL_FAILURE(CopyGraphSamples(project.Path()));
    ASSERT_NO_FATAL_FAILURE(CopyGraphSamples(package));
    ASSERT_NO_FATAL_FAILURE(CopyGraphSamples(extra.Path()));
    std::ofstream(package / "package.json") << R"({"name": "graph.samples_kit", "version": "1.0.0"})";
    std::ofstream(project.Path() / "Packages/manifest.json")
        << R"({"dependencies": {"graph.samples_kit": "embedded"}})";

    const ShellProcessResult cooked =
        Cook(project.Path(), false,
             {"--scan", (package / "Assets").string(), "--scan", (extra.Path() / "Assets").string(),
              "--scan-alias", "Graph-Samples"});
    ASSERT_FALSE(cooked.cancelled) << cooked.output;
    ASSERT_EQ(cooked.exitCode, 0) << cooked.output;

    AssetManager assets;
    ASSERT_TRUE(assets.Initialize(project.Path() / "Assets", nullptr,
                                  runtime.Path() / "registry.assetdb", runtime.Path() / "Cache"));
    const PackageResolution packages =
        PackageResolver::Resolve(project.Path(), runtime.Path() / "NoEnginePackages");
    ASSERT_TRUE(packages.Errors.empty()) << packages.Errors.front();
    ASSERT_EQ(MountResolvedPackages(assets, packages, runtime.Path() / "AssetDatabase").size(), 1u);
    AssetSourceDesc extraSource{};
    extraSource.Alias = "Graph-Samples";
    extraSource.Root = extra.Path() / "Assets";
    ASSERT_TRUE(assets.RegisterSource(extraSource));
    Rendering::MaterialBuildContext context;
    context.ProjectRoots = CollectProjectRoots(assets);
    context.AssetSourceRoots = CollectAssetSourceRoots(assets);
    context.CacheRoot = runtime.Path() / "Shaders";
    assets.Shutdown();

    const std::set<std::string> cookedNames = FileNames(project.Path() / ".Cache/Shaders/Generated");
    std::set<std::string> runtimeNames;
    for (const fs::path& root : {project.Path(), package, extra.Path()})
    {
        for (const std::string sample : {"GraphSamplePBR", "PreviewSphereTest"})
        {
            const fs::path material = root / "Assets/Materials/Graph" / (sample + ".material");
            MaterialAsset asset(GUID::Generate(), material);
            ASSERT_TRUE(asset.Load()) << material;
            const Engine::Renderer::MaterialShaderPackageBuilder builder(
                asset.GetDocument(), material, sample, context);
            ASSERT_TRUE(builder.IsPrepared())
                << material << ": "
                << (builder.GetErrors().empty() ? std::string{} : builder.GetErrors().front());
            const std::string name =
                fs::path(builder.GetDocument().surfaceShader).filename().string();
            EXPECT_TRUE(cookedNames.contains(name))
                << material << ": the runtime asks for " << name << ", which the cook did not write";
            runtimeNames.insert(name);
        }
    }
    EXPECT_EQ(runtimeNames.size(), 6u);
    EXPECT_EQ(cookedNames, runtimeNames);
}

// An argument error names a path whose folder the system code page cannot spell, as UTF-8.
TEST(MaterialVariantCookIntegration, AnArgumentErrorNamesAPathOutsideTheCodePage)
{
    GameEngine::TestUtils::ScopedTempDir project{
        GameEngine::TestUtils::MakeUniqueTempDirectory("material_cook_argument_errors")};
    fs::create_directories(project.Path() / "Assets");
    const std::string missing =
        GameEngine::PathToUtf8(project.Path() / GameEngine::PathFromUtf8("\xE6\x97\xA5\xE6\x9C\xAC") / "Missing");
    for (const char* option : {"--project", "--engine-shaders", "--scan", "--reuse-cache"})
    {
        const GameEngine::ShellProcessResult result = Cook(project.Path(), false, {option, missing});
        EXPECT_EQ(result.exitCode, 2) << option << '\n' << result.output;
        EXPECT_NE(result.output.find("not a directory: " + missing), std::string::npos) << option << '\n'
                                                                                         << result.output;
    }
}

// The cook refuses a scan alias the runtime would refuse to mount, and a scan
// root whose alias it cannot derive, before cooking anything.
TEST(MaterialVariantCookIntegration, CookRefusesScanAliasesTheRuntimeCannotMount)
{
    GameEngine::TestUtils::ScopedTempDir project{
        GameEngine::TestUtils::MakeUniqueTempDirectory("material_scan_alias_refusals")};
    const fs::path scan = project.Path() / "Loose/Assets";
    fs::create_directories(project.Path() / "Assets");
    fs::create_directories(scan);
    const struct
    {
        std::vector<std::string> Arguments;
        const char* Expected;
    } cases[] = {
        {{"--scan", scan.string(), "--scan-alias", ""}, "is not a valid source alias"},
        {{"--scan", scan.string(), "--scan-alias", "@scope/My Pkg"}, "is not a valid source alias"},
        {{"--scan", scan.string()}, "pass --scan-alias"},
        {{"--particle-row", "nope"}, "--particle-row nope: not a row of the particle request set"},
        // strtoul would take these: "-1" wrapping to unbounded workers, the sign, the space.
        {{"--jobs", "-1"}, "--jobs needs a positive whole number"},
        {{"--jobs", "+4"}, "--jobs needs a positive whole number"},
        {{"--jobs", " 3"}, "--jobs needs a positive whole number"},
        {{"--jobs", "0"}, "--jobs needs a positive whole number"},
    };
    for (const auto& refusal : cases)
    {
        const GameEngine::ShellProcessResult result = Cook(project.Path(), false, refusal.Arguments);
        EXPECT_EQ(result.exitCode, 2) << result.output;
        EXPECT_NE(result.output.find(refusal.Expected), std::string::npos) << result.output;
    }
}

// The desktop cook composes for a desktop device with every feature, as that device's runtime does:
// every variant it writes for an opaque relief material shades, marches and takes the march's
// footprint at the pixel centre, so each declares the interpolation functions. A cook composing
// without them writes programs under keys that runtime never asks for, and the runtime then compiles
// every parallax program at first draw.
TEST(MaterialVariantCookIntegration, TheDesktopCookComposesTheReliefForADeviceWithInterpolationFunctions)
{
    GameEngine::TestUtils::ScopedTempDir project{
        GameEngine::TestUtils::MakeUniqueTempDirectory("material_relief_cook")};
    ASSERT_NO_FATAL_FAILURE(WriteReliefMaterial(project.Path()));
    const GameEngine::ShellProcessResult result = Cook(project.Path());
    ASSERT_FALSE(result.cancelled) << result.output;
    ASSERT_EQ(result.exitCode, 0) << result.output;

    const auto packages = CookedPackages(result.output, "Relief");
    ASSERT_FALSE(packages.empty()) << "the relief material was not cooked\n" << result.output;
    for (const auto& [variant, path] : packages)
    {
        GameEngine::Rendering::ShaderPackage package{};
        std::string error;
        ASSERT_TRUE(GameEngine::Rendering::LoadShaderPkg(path.string(), GameEngine::Rendering::ShaderSourceKind::SpirV,
                                                         package, &error))
            << variant << ": " << error;
        const auto fragment = package.stageBytes.find("fs");
        ASSERT_NE(fragment, package.stageBytes.end()) << variant << " has no fragment stage";
        EXPECT_TRUE(DeclaresCapability(fragment->second, kCapabilityInterpolationFunction))
            << variant << " marches without the interpolation functions a desktop device composes it with";
    }
}

// A desktop export ships the cook's program index. The Player creates the device DeviceFactory picks
// on this platform and resolves its compile inputs as RenderServices does; it uses the index only
// when the cook keyed it at those inputs. An index cooked for other inputs is still refused.
TEST(MaterialVariantCookIntegration, ThePlayerDeviceUsesTheProgramIndexTheDesktopCookWrites)
{
    using namespace GameEngine;
    TestUtils::ScopedTempDir project{TestUtils::MakeUniqueTempDirectory("material_index_inputs")};
    ASSERT_NO_FATAL_FAILURE(WriteReliefMaterial(project.Path()));
    const ShellProcessResult result = Cook(project.Path());
    ASSERT_FALSE(result.cancelled) << result.output;
    ASSERT_EQ(result.exitCode, 0) << result.output;

    const ScopedRestoredCompileInputs restoredInputs;
    Rendering::DeviceDesc desc{};
    desc.enableSwapchain = false;
    std::unique_ptr<Rendering::IDevice> device = Rendering::DeviceFactory::CreateDevice(desc);
    if (!device || !device->Initialize(desc))
        GTEST_SKIP() << "No GPU device available";
    Rendering::ApplyShaderCompileProfile(Rendering::RendererProfile::FromCapabilities(device->GetCapabilities()));

    const fs::path fixtures = TestPaths::StagedRoot();
    Rendering::MaterialBuildContext context;
    context.AdapterShaderDir = fixtures / "Engine/Modules/Rendering/Shaders";
    context.PackageShaderDirs = {fixtures / "Engine/Modules/GPUFogParticles/Shaders",
                                 TestPaths::ExecutableDirectory() / "Fixtures/MaterialVariantCook/PackageShaders"};
    context.ProjectRoots = {project.Path() / "Assets"};
    context.AssetSourceRoots.push_back({"project", project.Path() / "Assets"});
    context.CacheRoot = project.Path() / ".Cache/Shaders";
    const fs::path index = context.CacheRoot / Rendering::kShaderProgramIndexFileName;
    std::string reason;
    const std::shared_ptr<const Rendering::ShaderProgramIndex> cookedIndex =
        Rendering::ShaderProgramIndex::Load(index, context, &reason);
    EXPECT_NE(cookedIndex, nullptr) << reason;
    if (cookedIndex)
    {
        EXPECT_EQ(cookedIndex->ServedOnThisDevice(), cookedIndex->Size()) << cookedIndex->DeviceInputsDifference();
    }
    EXPECT_NE(result.output.find("MaterialVariantCook: the program index serves devices that compile for"),
              std::string::npos)
        << result.output;

    // A device with the other interpolation input keeps the index: only the relief material's marching variants read
    // it, so only those compose and compile at first use.
    Rendering::SetInterpolationFunctionsAvailable(!Rendering::AreInterpolationFunctionsAvailable());
    const std::shared_ptr<const Rendering::ShaderProgramIndex> otherDevice =
        Rendering::ShaderProgramIndex::Load(index, context, &reason);
    EXPECT_NE(otherDevice, nullptr) << reason;
    if (otherDevice)
    {
        EXPECT_LT(otherDevice->ServedOnThisDevice(), otherDevice->Size()) << "the relief material marches";
        EXPECT_GT(otherDevice->ServedOnThisDevice(), 0u) << "its variants that do not march stay served";
    }
    device->Shutdown();
}

// A desktop export cooks the project it staged (ExportMaterialCookInputs). The Player finds every source
// the program index names in that staged tree, so it uses the index. A project material that the export
// does not ship adds no source to the index.
TEST(MaterialVariantCookIntegration, AnExportedProgramIndexNamesOnlyTheSourcesTheExportShips)
{
    using namespace GameEngine;
    TestUtils::ScopedTempDir project{TestUtils::MakeUniqueTempDirectory("material_index_staged")};
    ASSERT_NO_FATAL_FAILURE(WriteProjectSurfaceMaterial(project.Path() / "Assets", "Shipped"));
    ASSERT_NO_FATAL_FAILURE(WriteProjectSurfaceMaterial(project.Path() / "Assets", "Unshipped"));
    const fs::path fixtures = TestPaths::StagedRoot();
    const fs::path stagedAssets = project.Path() / "Game.app/Contents/Resources/Assets";
    ASSERT_NO_FATAL_FAILURE(WriteProjectSurfaceMaterial(stagedAssets, "Shipped"));
    fs::copy(fixtures / "Engine/Modules/Rendering/Shaders", stagedAssets / "Shaders", fs::copy_options::recursive);

    DesktopMaterialCookInputs inputs = ExportMaterialCookInputs(stagedAssets.parent_path(), project.Path(), {});
    inputs.PackageShaderDirs.push_back(fixtures / "Engine/Modules/GPUFogParticles/Shaders");
    inputs.PackageShaderDirs.push_back(TestPaths::ExecutableDirectory() / "Fixtures/MaterialVariantCook/PackageShaders");
    const fs::path tool = TestPaths::ExecutableDirectory().parent_path() / "Tools" / GE_MATERIAL_VARIANT_COOK_FILENAME;
    const ShellProcessResult result =
        RunProcessCaptured(tool.string(), DesktopMaterialCookArguments(inputs), std::chrono::minutes(45));
    ASSERT_FALSE(result.cancelled) << result.output;
    ASSERT_EQ(result.exitCode, 0) << result.output;
    ASSERT_GT(CookedVariantCount(result.output, "Shipped"), 0u) << result.output;
    EXPECT_EQ(CookedVariantCount(result.output, "Unshipped"), 0u) << result.output;
    const fs::path bundle = stagedAssets.parent_path() / ".Cache/Shaders";
    std::string stageError;
    const std::optional<MaterialCookRecord> record = ReadMaterialCookRecord(inputs.Cache);
    ASSERT_TRUE(record) << result.output;
    ASSERT_TRUE(StageCookedShaderPackages(record->Packages, inputs.Cache, bundle, stageError)) << stageError;

    // The Player's inputs on a desktop device, which the desktop cook serves.
    const ScopedRestoredCompileInputs restoredInputs;
    Rendering::ShaderCompileService::SetMaxSupportedSpirv(Rendering::ShaderCompileService::SpirvTarget::Spirv_1_6);
    Rendering::RenderingDeviceCapabilities desktop{};
    desktop.supportsBindlessResources = true;
    desktop.supportsInterpolationFunctions = true;
    desktop.supportsShaderClipDistance = true;
    desktop.supportsFragmentQuadOperations = true;
    Rendering::ApplyShaderCompileProfile(Rendering::RendererProfile::FromCapabilities(desktop));
    Rendering::MaterialBuildContext context;
    context.AdapterShaderDir = stagedAssets / "Shaders";
    context.ProjectRoots = {stagedAssets};
    context.AssetSourceRoots.push_back({"project", stagedAssets});
    std::string reason;
    EXPECT_NE(Rendering::ShaderProgramIndex::Load(bundle / Rendering::kShaderProgramIndexFileName, context, &reason),
              nullptr)
        << reason;
}

// The Player takes a material's path from the asset registry, which case-folds it on a case-insensitive file
// system; the export cook takes it from the staged tree. The program index serves every key the runtime
// prewarms for a cooked material under the registry's spelling. A key the cook did not cook still misses.
TEST(MaterialVariantCookIntegration, TheProgramIndexServesACookedMaterialUnderTheRegistrysSpellingOfItsPath)
{
    using namespace GameEngine;
    TestUtils::ScopedTempDir project{TestUtils::MakeUniqueTempDirectory("material_index_spelling")};
    const fs::path fixtures = TestPaths::StagedRoot();
    const fs::path stagedAssets = project.Path() / "Game.app/Contents/Resources/Assets";
    ASSERT_NO_FATAL_FAILURE(WriteProjectSurfaceMaterial(stagedAssets, "Shipped"));
    fs::copy(fixtures / "Engine/Modules/Rendering/Shaders", stagedAssets / "Shaders", fs::copy_options::recursive);
    DesktopMaterialCookInputs inputs = ExportMaterialCookInputs(stagedAssets.parent_path(), project.Path(), {});
    inputs.PackageShaderDirs.push_back(fixtures / "Engine/Modules/GPUFogParticles/Shaders");
    inputs.PackageShaderDirs.push_back(TestPaths::ExecutableDirectory() / "Fixtures/MaterialVariantCook/PackageShaders");
    const fs::path tool = TestPaths::ExecutableDirectory().parent_path() / "Tools" / GE_MATERIAL_VARIANT_COOK_FILENAME;
    const ShellProcessResult result =
        RunProcessCaptured(tool.string(), DesktopMaterialCookArguments(inputs), std::chrono::minutes(45));
    ASSERT_FALSE(result.cancelled) << result.output;
    ASSERT_EQ(result.exitCode, 0) << result.output;
    const fs::path bundle = stagedAssets.parent_path() / ".Cache/Shaders";
    std::string stageError;
    const std::optional<MaterialCookRecord> record = ReadMaterialCookRecord(inputs.Cache);
    ASSERT_TRUE(record) << result.output;
    ASSERT_TRUE(StageCookedShaderPackages(record->Packages, inputs.Cache, bundle, stageError)) << stageError;

    const ScopedRestoredCompileInputs restoredInputs;
    const ScopedDesktopCompileInputs desktopInputs;
    Rendering::MaterialBuildContext context;
    context.AdapterShaderDir = stagedAssets / "Shaders";
    context.PackageShaderDirs = inputs.PackageShaderDirs;
    context.ProjectRoots = {stagedAssets};
    context.AssetSourceRoots.push_back({"project", stagedAssets});
    context.ReadOnlyCacheRoots = {bundle};
    context.CacheRoot = project.Path() / "UserData/.Cache/Shaders";
    std::string reason;
    const auto index =
        Rendering::ShaderProgramIndex::Load(bundle / Rendering::kShaderProgramIndexFileName, context, &reason);
    ASSERT_NE(index, nullptr) << reason;
    context.ProgramIndex = index;

    const fs::path materialPath = stagedAssets / "Materials/Shipped.material";
    MaterialAsset asset(GUID::Generate(), materialPath);
    ASSERT_TRUE(asset.Load()) << materialPath;
    const fs::path registryPath = PathFromUtf8(AssetPaths::NormalizeForRegistryKey(materialPath));
    ASSERT_NE(registryPath, materialPath);
    const auto keys = RuntimePrewarmKeys(asset.GetDocument(), registryPath, context);
    ASSERT_FALSE(keys.empty());
    {
        ScopedCookOnlyRuntime cookOnly;
        ExpectServedFromBundle(asset.GetDocument(), registryPath, "Shipped", keys, context, bundle);
    }
    EXPECT_EQ(index->GetCounts().Hits, keys.size());
    EXPECT_EQ(index->GetCounts().Misses, 0u);

    // A cook without the export's mesh layout pairs gives a project material no vertex-colour layout, so this key
    // is not in the index (TheBundleServesEveryDrawOfTheMeshLayoutsTheExportPairs cooks with them).
    const Engine::Renderer::MaterialShaderPackageBuilder builder(asset.GetDocument(), registryPath, "Shipped", context);
    builder.Build(Rendering::ShaderSourceKind::SpirV, keys.front().materialKeywords,
                  keys.front().vertexFlags | Rendering::VertexAttributeFlags::HasColor);
    EXPECT_EQ(index->GetCounts().Misses, 1u);
}

// An 8 by 8 TGA: 24 bits a pixel with no alpha channel, or 32 bits with one texel of alpha 0, under any cutoff.
std::string MaskTestTga(bool withAlpha)
{
    constexpr char kSide = 8;
    std::string bytes(18, '\0');
    bytes[2] = 2;
    bytes[12] = kSide;
    bytes[14] = kSide;
    bytes[16] = static_cast<char>(withAlpha ? 32 : 24);
    bytes[17] = static_cast<char>(withAlpha ? 0x28 : 0x20);
    for (int texel = 0; texel != kSide * kSide; ++texel)
    {
        bytes += {static_cast<char>(180), static_cast<char>(120), static_cast<char>(80)};
        if (withAlpha)
            bytes += static_cast<char>(texel == 9 ? 0 : 255);
    }
    return bytes;
}

// A Mask material that the Player may draw as Opaque, its albedo named by GUID and path as the editor saves it.
void WriteMaskMaterial(const fs::path& assets, const std::string& name, const GameEngine::MaterialCookTexture& albedo)
{
    std::ofstream(assets / "Materials" / (name + ".material")) << R"({
  "schemaVersion": 3,
  "materialName": ")" << name << R"(",
  "lightingModel": "StandardPBR",
  "surfaceShader": "Surfaces/standard_pbr.glsl",
  "ignoreVertexColor": true,
  "alphaMode": "Mask",
  "properties": {"baseColor": [1.0, 1.0, 1.0, 1.0], "alphaCutoff": 0.5},
  "textures": {"albedoMap": {"guid": ")" << albedo.Guid << R"(", "path": ")"
                                                         << GameEngine::PathToUtf8(albedo.Path.lexically_relative(assets))
                                                         << R"("}}
})";
}

// An export cooks a Mask material in the alpha mode the Player draws it in. The cook reads the staged sources before
// the texture cook; the Player reads the record that the texture cook writes, with the source gone. A Mask material on
// a picture with no alpha channel draws as Opaque, one on a picture with a cutout keeps Mask, and the bundle serves both.
TEST(MaterialVariantCookIntegration, TheBundleServesAMaskMaterialInTheAlphaModeThePlayerDrawsItIn)
{
    using namespace GameEngine;
    TestUtils::ScopedTempDir project{TestUtils::MakeUniqueTempDirectory("material_mask_demotion")};
    const fs::path fixtures = TestPaths::StagedRoot();
    const fs::path stagedAssets = project.Path() / "Game.app/Contents/Resources/Assets";
    fs::create_directories(stagedAssets / "Textures");
    fs::create_directories(stagedAssets / "Materials");
    const std::vector<MaterialCookTexture> textures = {
        {"6f1c2d3e-5a4b-4c3d-8e2f-1a0b9c8d7e01", stagedAssets / "Textures/Opaque.tga"},
        {"6f1c2d3e-5a4b-4c3d-8e2f-1a0b9c8d7e02", stagedAssets / "Textures/Cutout.tga"},
        {"6f1c2d3e-5a4b-4c3d-8e2f-1a0b9c8d7e03", stagedAssets / "Textures/Unlisted.tga"}};
    std::ofstream(textures[0].Path, std::ios::binary) << MaskTestTga(false);
    std::ofstream(textures[1].Path, std::ios::binary) << MaskTestTga(true);
    std::ofstream(textures[2].Path, std::ios::binary) << MaskTestTga(false);
    WriteMaskMaterial(stagedAssets, "OnOpaque", textures[0]);
    WriteMaskMaterial(stagedAssets, "OnCutout", textures[1]);
    // The cook's texture list leaves this albedo out: the cook has no facts, and the Player reads a record that demotes.
    WriteMaskMaterial(stagedAssets, "OnUnlisted", textures[2]);
    fs::copy(fixtures / "Engine/Modules/Rendering/Shaders", stagedAssets / "Shaders", fs::copy_options::recursive);
    DesktopMaterialCookInputs inputs = ExportMaterialCookInputs(stagedAssets.parent_path(), project.Path(), {});
    inputs.PackageShaderDirs.push_back(fixtures / "Engine/Modules/GPUFogParticles/Shaders");
    inputs.PackageShaderDirs.push_back(TestPaths::ExecutableDirectory() / "Fixtures/MaterialVariantCook/PackageShaders");
    inputs.Textures = project.Path() / ".Build/material-cook-textures.txt";
    std::string error;
    ASSERT_TRUE(WriteMaterialCookTextures(inputs.Textures, std::span(textures).first(2), error)) << error;
    const fs::path tool = TestPaths::ExecutableDirectory().parent_path() / "Tools" / GE_MATERIAL_VARIANT_COOK_FILENAME;
    const ShellProcessResult result =
        RunProcessCaptured(tool.string(), DesktopMaterialCookArguments(inputs), std::chrono::minutes(45));
    ASSERT_FALSE(result.cancelled) << result.output;
    ASSERT_EQ(result.exitCode, 0) << result.output;
    const fs::path bundle = stagedAssets.parent_path() / ".Cache/Shaders";
    const std::optional<MaterialCookRecord> record = ReadMaterialCookRecord(inputs.Cache);
    ASSERT_TRUE(record) << result.output;
    ASSERT_TRUE(StageCookedShaderPackages(record->Packages, inputs.Cache, bundle, error)) << error;

    // The texture cook's record as a session value (this registry has no store to write), then no source: the
    // Player reads the record alone.
    AssetRegistry player;
    ASSERT_TRUE(player.Initialize());
    for (const MaterialCookTexture& texture : textures)
    {
        AssetMetadata metadata;
        metadata.Guid = GUID(texture.Guid);
        metadata.Type = AssetType::Texture;
        metadata.Path = texture.Path;
        metadata.Name = PathToUtf8(texture.Path.stem());
        ASSERT_TRUE(player.RegisterAssetMetadata(metadata));
        std::ifstream file(texture.Path, std::ios::binary);
        const std::string bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        file.close();
        if (const auto alpha = TextureAlphaMetaValue(reinterpret_cast<const uint8*>(bytes.data()), bytes.size(), ".tga"))
            player.SetSessionMetaValue(metadata.Guid, kTexturePackagedAlphaMetaKey, *alpha);
        ASSERT_TRUE(fs::remove(texture.Path));
    }

    const ScopedRestoredCompileInputs restoredInputs;
    const ScopedDesktopCompileInputs desktopInputs;
    Rendering::MaterialBuildContext context;
    context.AdapterShaderDir = stagedAssets / "Shaders";
    context.PackageShaderDirs = inputs.PackageShaderDirs;
    context.ProjectRoots = {stagedAssets};
    context.AssetSourceRoots.push_back({"project", stagedAssets});
    context.ReadOnlyCacheRoots = {bundle};
    context.CacheRoot = project.Path() / "UserData/.Cache/Shaders";
    std::string reason;
    const auto index =
        Rendering::ShaderProgramIndex::Load(bundle / Rendering::kShaderProgramIndexFileName, context, &reason);
    ASSERT_NE(index, nullptr) << reason;
    context.ProgramIndex = index;

    std::size_t servedKeys = 0;
    {
        ScopedCookOnlyRuntime cookOnly;
        for (const auto& [name, drawsOpaque] :
             {std::pair{"OnOpaque", true}, std::pair{"OnCutout", false}, std::pair{"OnUnlisted", true}})
        {
            const fs::path materialPath = stagedAssets / "Materials" / (std::string(name) + ".material");
            MaterialAsset asset(GUID::Generate(), materialPath);
            ASSERT_TRUE(asset.Load()) << materialPath;
            MaterialDocument document = asset.GetDocument();
            const MaskDemotion demotion = MaskDemotionOf(document, [&]() -> std::optional<TextureAlphaFacts> {
                const GUID guid = Engine::Renderer::TextureService::ResolveTextureRefGuid(
                    player, document.textures.at("albedoMap"), std::string());
                AssetMetadata metadata;
                if (guid.IsNull() || !player.TryGetAssetMetadata(guid, metadata))
                    return std::nullopt;
                return ReadTextureAlphaFacts(player, metadata.Path);
            });
            ASSERT_EQ(demotion != MaskDemotion::Kept, drawsOpaque) << name;
            if (drawsOpaque)
                document.alphaMode = MaterialAlphaMode::Opaque;
            const auto keys = RuntimePrewarmKeys(document, materialPath, context);
            ASSERT_FALSE(keys.empty()) << name;
            EXPECT_EQ(std::any_of(keys.begin(), keys.end(),
                                  [](const Rendering::ShaderVariantKey& key) {
                                      return Rendering::HasKeyword(key.materialKeywords,
                                                                   Rendering::MaterialKeyword::AlphaTest);
                                  }),
                      !drawsOpaque)
                << name;
            ExpectServedFromBundle(document, materialPath, name, keys, context, bundle);
            servedKeys += keys.size();
        }
    }
    EXPECT_EQ(index->GetCounts().Misses, 0u);
    EXPECT_EQ(index->GetCounts().Hits, servedKeys);
    player.Shutdown();
}

// A desktop export cooks with DesktopMaterialCookArguments into its own cache and ships the packages
// the cook names in the bundle's read-only shader cache (StageCookedShaderPackages). A packaged game then
// serves every program it asks for from that bundle, without a compiler and without writing to its own
// cache. The keys are every one the runtime's prewarm asks for (LOD-crossfade tails and depth heads
// included), under the shipped graphs' world passes and every per-view one (ColourWorldPasses); each
// carries the material's lobes (clear coat, transmission and the rest DeriveBaseVariantKey reads from
// the document), and a transmissive material's include its scene-colour-grab variants for the
// transmissive pass. The imported mesh materials' keys are checked too, each colour-pass key also on
// its vertex-colour layout, as a mesh with a COLOR_0 stream draws it. The lobe materials' entity depth heads
// are checked as the recorder asks for them in a frame whose view recorded no world-pass keywords
// (EntityDepthHeadKeys). Each key is resolved here as the
// runtime's ShaderCompilationCache builds it (ExpectServedFromBundle).
TEST(MaterialVariantCookIntegration, AnExportedBundleServesEveryKeyTheRuntimePrewarms)
{
    using namespace GameEngine;
    TestUtils::ScopedTempDir project{TestUtils::MakeUniqueTempDirectory("material_lobe_cook")};
    ASSERT_NO_FATAL_FAILURE(WriteLobeMaterials(project.Path()));
    ASSERT_NO_FATAL_FAILURE(WriteGraphSwayMaterial(project.Path()));
    const fs::path fixtures = TestPaths::StagedRoot();
    DesktopMaterialCookInputs inputs;
    inputs.ProjectAssets = project.Path() / "Assets";
    inputs.EngineShaders = fixtures / "Engine/Modules/Rendering/Shaders";
    inputs.PackageShaderDirs = {fixtures / "Engine/Modules/GPUFogParticles/Shaders",
                                TestPaths::ExecutableDirectory() / "Fixtures/MaterialVariantCook/PackageShaders"};
    inputs.Cache = project.Path() / ".Build/MaterialVariantCook";
    // An imported material with a lobe, as the export writes its set (WriteImportedMaterialTargets).
    MaterialDocument sheen = MaterialDocument::CreateDefaultPBR("ImportedSheen");
    sheen.properties["enableSheen"] = true;
    std::string importedError;
    inputs.ImportedMaterials =
        WriteImportedMaterialTargets(project.Path() / ".Build/imported-materials", std::span(&sheen, 1), importedError);
    ASSERT_FALSE(inputs.ImportedMaterials.empty()) << importedError;
    const fs::path tool = TestPaths::ExecutableDirectory().parent_path() / "Tools" / GE_MATERIAL_VARIANT_COOK_FILENAME;
    const ShellProcessResult result =
        RunProcessCaptured(tool.string(), DesktopMaterialCookArguments(inputs), std::chrono::minutes(45));
    ASSERT_FALSE(result.cancelled) << result.output;
    ASSERT_EQ(result.exitCode, 0) << result.output;

    const std::optional<MaterialCookRecord> record = ReadMaterialCookRecord(inputs.Cache);
    ASSERT_TRUE(record) << result.output;
    const std::vector<fs::path>& packages = record->Packages;
    ASSERT_FALSE(packages.empty()) << result.output;
    const fs::path bundle = project.Path() / "Game.app/Contents/Resources/.Cache/Shaders";
    std::string stageError;
    ASSERT_TRUE(StageCookedShaderPackages(packages, inputs.Cache, bundle, stageError)) << stageError;
    for (const fs::path& package : packages)
        EXPECT_TRUE(fs::is_regular_file(bundle / package.lexically_relative(inputs.Cache))) << package;

    Rendering::MaterialBuildContext context;
    context.AdapterShaderDir = inputs.EngineShaders;
    context.PackageShaderDirs = inputs.PackageShaderDirs;
    context.ProjectRoots = {inputs.ProjectAssets};
    context.AssetSourceRoots.push_back({"project", inputs.ProjectAssets});
    context.ReadOnlyCacheRoots = {bundle};
    const fs::path userCache = project.Path() / "UserData/.Cache/Shaders";
    context.CacheRoot = userCache;
    ScopedDesktopCompileInputs desktopInputs;

    std::size_t grabKeys = 0;
    std::size_t vertexColourKeys = 0;
    {
        ScopedCookOnlyRuntime cookOnly;
        for (const char* name : {"ClearCoat", "Glass"})
        {
            const fs::path materialPath = project.Path() / "Assets/Materials" / (std::string(name) + ".material");
            MaterialAsset asset(GUID::Generate(), materialPath);
            ASSERT_TRUE(asset.Load()) << materialPath;
            const auto keys = RuntimePrewarmKeys(asset.GetDocument(), materialPath, context);
            ASSERT_FALSE(keys.empty()) << name;
            for (const auto& key : keys)
                grabKeys += Rendering::HasKeyword(key.materialKeywords, Rendering::MaterialKeyword::SceneColorGrab);
            ExpectServedFromBundle(asset.GetDocument(), materialPath, name, keys, context, bundle);
            const auto depthKeys = EntityDepthHeadKeys(asset.GetDocument());
            ASSERT_FALSE(depthKeys.empty()) << name;
            ExpectServedFromBundle(asset.GetDocument(), materialPath, name, depthKeys, context, bundle);
        }
        // The runtime reads the graph's wired Vertex Output node and the cook reads the surface it materializes:
        // both give the key the simple vertex-modifier form, so the bundle holds the moving material's programs.
        {
            const fs::path materialPath = project.Path() / "Assets/Materials/GraphSway.material";
            MaterialAsset asset(GUID::Generate(), materialPath);
            ASSERT_TRUE(asset.Load()) << materialPath;
            const auto keys = RuntimePrewarmKeys(asset.GetDocument(), materialPath, context);
            ASSERT_FALSE(keys.empty());
            EXPECT_TRUE(std::any_of(keys.begin(), keys.end(), [](const Rendering::ShaderVariantKey& key) {
                return Rendering::HasKeyword(key.materialKeywords, Rendering::MaterialKeyword::HasVertexMod);
            })) << "the runtime registers the graph as rigid";
            ExpectServedFromBundle(asset.GetDocument(), materialPath, "GraphSway", keys, context, bundle);
        }
        // An imported model's materials compose as the default PBR family, or as the set of their lobes, and a
        // mesh with a COLOR_0 stream draws every color-pass key of theirs, crossfade tails included, with the
        // stream bound (BoundStreamVertexFlags). The blended stand-in cooks only the rows its own table declares.
        std::vector<std::pair<MaterialDocument, std::string>> importedMaterials;
        for (const auto& imported : Tools::MaterialCook::kImportedMeshMaterialTargets)
        {
            if (!imported.Rows.empty())
                continue;
            MaterialDocument document = MaterialDocument::CreateDefaultPBR(imported.DocumentName);
            document.alphaMode = imported.AlphaMode;
            importedMaterials.emplace_back(std::move(document), imported.File);
        }
        importedMaterials.emplace_back(sheen, "imported_sheen.material");
        for (const auto& [document, file] : importedMaterials)
        {
            const fs::path materialPath = project.Path() / "Assets/Models" / file;
            auto keys = RuntimePrewarmKeys(document, materialPath, context);
            for (std::size_t i = 0, count = keys.size(); i < count; ++i)
            {
                if (!Rendering::HasKeyword(keys[i].materialKeywords, Rendering::MaterialKeyword::ForwardPlus))
                    continue;
                auto coloured = keys[i];
                coloured.vertexFlags |= Rendering::VertexAttributeFlags::HasColor;
                if (std::find(keys.begin(), keys.end(), coloured) != keys.end())
                    continue;
                keys.push_back(coloured);
                ++vertexColourKeys;
            }
            ExpectServedFromBundle(document, materialPath, ImportedMeshMaterialName(document), keys, context, bundle);
        }
    }
    EXPECT_GT(grabKeys, 0u) << "the glass asks for no scene-colour grab variant, so the test checks none";
    EXPECT_GT(vertexColourKeys, 0u) << "no imported material asks for a vertex-colour key, so the test checks none";
    std::size_t userPackages = 0;
    if (fs::is_directory(userCache))
        for (const auto& entry : fs::recursive_directory_iterator(userCache))
            userPackages += entry.path().extension() == ".shaderpkg";
    EXPECT_EQ(userPackages, 0u) << "a program served from the bundle was written to the user cache";
}

// A blended imported material with transmission draws opaque (DeriveRenderedAlphaMode), so its set cooks the rows of
// an opaque one. A web cook keeps only these declared rows; the desktop prewarm adds the rest as "prewarm-" rows.
TEST(MaterialVariantCookIntegration, ABlendedImportedSetWithTransmissionCooksTheRowsOfAnOpaqueOne)
{
    using namespace GameEngine;
    TestUtils::ScopedTempDir project{TestUtils::MakeUniqueTempDirectory("imported_glass_rows")};
    fs::create_directories(project.Path() / "Assets");
    std::vector<MaterialDocument> glass(2, MaterialDocument::CreateDefaultPBR("ImportedGlass"));
    for (MaterialDocument& document : glass)
        document.properties["enableTransmission"] = true;
    glass[1].alphaMode = MaterialAlphaMode::Blend;
    std::string error;
    const fs::path sets = WriteImportedMaterialTargets(project.Path() / "sets", glass, error);
    ASSERT_FALSE(sets.empty()) << error;
    const ShellProcessResult result = Cook(project.Path(), false, {"--imported-materials", PathToUtf8(sets)});
    ASSERT_FALSE(result.cancelled) << result.output;
    ASSERT_EQ(result.exitCode, 0) << result.output;

    std::vector<std::set<std::string>> declared(glass.size());
    for (std::size_t i = 0; i < glass.size(); ++i)
    {
        ASSERT_NE(ImportedMeshMaterialName(glass[i]), ImportedMeshMaterialName(glass[0].alphaMode));
        for (const auto& [variant, path] : CookedPackages(result.output, ImportedMeshMaterialName(glass[i])))
            if (!variant.starts_with("prewarm-"))
                declared[i].insert(variant);
    }
    ASSERT_TRUE(declared[0].contains("forward-color")) << result.output;
    EXPECT_EQ(declared[1], declared[0]);
}

namespace
{
// Every key the ocean's planar mirror asks for when it draws `document` on each of `layouts` in a view of each state
// that `reaches` give: its world pass (Ocean::PlanarReflectionWorldPassKeywords of the declaring world pass under
// each sky light, with the fog on and off) drawn with no camera prepass, head and crossfade tail.
std::vector<GameEngine::Rendering::ShaderVariantKey> PlanarReflectionDrawKeys(
    const GameEngine::MaterialDocument& document, std::span<const GameEngine::Rendering::WorldPassViewReach> reaches,
    std::span<const GameEngine::Rendering::VertexAttributeFlags> layouts)
{
    using namespace GameEngine::Engine::Renderer;
    using GameEngine::Rendering::MaterialKeyword;
    const GameEngine::Rendering::ShaderVariantKey base = DeriveBaseVariantKey(document);
    const GameEngine::MaterialAlphaMode alphaMode = DeriveRenderedAlphaMode(document);
    std::vector<GameEngine::Rendering::ShaderVariantKey> keys;
    const auto add = [&](MaterialKeyword passKeywords, GameEngine::Rendering::VertexAttributeFlags layout) {
        GameEngine::Rendering::ShaderVariantKey key = base;
        key.materialKeywords |= passKeywords;
        key.vertexFlags = layout;
        if (std::find(keys.begin(), keys.end(), key) == keys.end())
            keys.push_back(key);
    };
    for (const GameEngine::Rendering::WorldPassViewReach& reach : reaches)
        for (const GameEngine::Rendering::WorldPassViewState& state : GameEngine::Rendering::ReachedWorldPassViewStates(reach))
            for (const MaterialKeyword skyLight :
                 {MaterialKeyword::None, MaterialKeyword::SkyLightSphere, MaterialKeyword::SkyLightFlatHeight})
                for (const MaterialKeyword fog : {MaterialKeyword::None, MaterialKeyword::HeightFog})
                {
                    const MaterialKeyword declaring =
                        GameEngine::Rendering::ComposeWorldPassViewKeywords(reach.PassKeywords, state) | skyLight;
                    const MaterialKeyword color = WorldEntityColorKeywords(
                        GameEngine::Ocean::PlanarReflectionWorldPassKeywords(declaring, fog), base.materialKeywords,
                        alphaMode, ReliefDepthSource::NoPrepass);
                    for (const GameEngine::Rendering::VertexAttributeFlags layout : layouts)
                    {
                        add(color, layout);
                        if (!document.customVertexShader)
                            add(color | MaterialKeyword::LodCrossfade, layout);
                    }
                }
    return keys;
}

// A layout beyond the cook's four that only the export's pairs give: a static mesh with tangents and a color stream.
const GameEngine::Rendering::VertexAttributeFlags kVertexColorLayout =
    GameEngine::Rendering::VertexAttributeFlags::StandardMeshWithTangent |
    GameEngine::Rendering::VertexAttributeFlags::HasColor;

struct PlanarReflectionKeyCounts
{
    std::size_t Asked = 0;
    std::size_t Unserved = 0;

    PlanarReflectionKeyCounts& operator+=(const PlanarReflectionKeyCounts& other)
    {
        Asked += other.Asked;
        Unserved += other.Unserved;
        return *this;
    }
};

// Asks each key of PlanarReflectionDrawKeys as the runtime does. With an ocean each key must be served from
// `bundle`; without one, `Unserved` counts the keys that the runtime cannot build from it.
PlanarReflectionKeyCounts AskPlanarReflectionKeys(const GameEngine::MaterialDocument& document,
                                                  const fs::path& materialPath, const std::string& name,
                                                  std::span<const GameEngine::Rendering::WorldPassViewReach> reaches,
                                                  std::span<const GameEngine::Rendering::VertexAttributeFlags> layouts,
                                                  bool ocean, GameEngine::Rendering::MaterialBuildContext& context,
                                                  const fs::path& bundle)
{
    const auto keys = PlanarReflectionDrawKeys(document, reaches, layouts);
    PlanarReflectionKeyCounts counts{.Asked = keys.size()};
    if (ocean)
        ExpectServedFromBundle(document, materialPath, name, keys, context, bundle);
    else
        for (const auto& key : keys)
            counts.Unserved += !BuildAsTheRuntime(document, materialPath, name, key, context).success;
    return counts;
}
} // namespace

// The ocean's planar mirror draws a world pass of its own, without ForwardPlus, Shadows or a prepass. An export whose
// scenes hold an ocean says so in its reach, and its bundle serves every key the mirror asks for, crossfade tails and
// a vertex-colored layout of the export's pairs included. Without an ocean the cook makes none of them. The bundle
// also serves the sea's surface: the open program and the one that a hole needs, for every set of pass keywords.
TEST(MaterialVariantCookIntegration, AnExportedBundleWithAnOceanServesEveryKeyOfThePlanarMirror)
{
    using namespace GameEngine;
    const std::string graph = R"({"passes": [{"id": "Fog", "type": "HeightFogParamsUpload"},
        {"id": "Ocean", "type": "OceanRender"},
        {"id": "World", "type": "WorldRender", "keywords": ["ForwardPlus", "Instanced", "Shadows", "IBL"]}]})";
    const fs::path fixtures = TestPaths::StagedRoot();
    const fs::path tool = TestPaths::ExecutableDirectory().parent_path() / "Tools" / GE_MATERIAL_VARIANT_COOK_FILENAME;
    const ScopedDesktopCompileInputs desktopInputs;
    for (const bool ocean : {true, false})
    {
        const std::string arm = ocean ? "WithOcean" : "WithoutOcean";
        TestUtils::ScopedTempDir project{TestUtils::MakeUniqueTempDirectory("material_cook_planar_mirror")};
        ASSERT_NO_FATAL_FAILURE(WriteLobeMaterials(project.Path()));
        std::unordered_set<std::string> components = {"HeightFogEffect", "AmbientOcclusionEffect"};
        if (ocean)
            components.insert("OceanSurface");
        const auto reaches = ReadWorldPassViewReach(graph, components);
        ASSERT_EQ(reaches.size(), 1u);
        ASSERT_EQ(reaches[0].PassKeywords, kForwardPlusWorldPass);
        DesktopMaterialCookInputs inputs;
        inputs.ProjectAssets = project.Path() / "Assets";
        inputs.EngineShaders = fixtures / "Engine/Modules/Rendering/Shaders";
        inputs.PackageShaderDirs = {fixtures / "Engine/Modules/GPUFogParticles/Shaders",
                                    TestPaths::ExecutableDirectory() / "Fixtures/MaterialVariantCook/PackageShaders"};
        inputs.Cache = project.Path() / ".Build/MaterialVariantCook";
        inputs.WorldPassReach = project.Path() / ".Build/world-pass-reach.txt";
        std::string error;
        ASSERT_TRUE(WriteWorldPassViewReach(inputs.WorldPassReach, reaches, error)) << error;
        // An imported mesh with a color stream: the export pairs the opaque stand-in with its layout.
        inputs.MeshLayouts = project.Path() / ".Build/mesh-layouts.txt";
        const std::vector<ShippedMeshDraw> shipped = {
            {{ImportedMeshMaterialName(MaterialAlphaMode::Opaque)}, kVertexColorLayout}};
        ASSERT_TRUE(WriteMeshLayoutPairs(inputs.MeshLayouts, ShippedMeshLayoutPairs(shipped, {}), error)) << error;
        const auto cookStart = std::chrono::steady_clock::now();
        const ShellProcessResult result =
            RunProcessCaptured(tool.string(), DesktopMaterialCookArguments(inputs), std::chrono::minutes(45));
        RecordProperty("cookSeconds" + arm,
                       std::to_string(std::chrono::duration<double>(std::chrono::steady_clock::now() - cookStart).count()));
        ASSERT_FALSE(result.cancelled) << result.output;
        ASSERT_EQ(result.exitCode, 0) << result.output;
        RecordProperty("variantsCooked" + arm, std::to_string(SummaryCount(result.output, "cooked")));
        const std::optional<MaterialCookRecord> record = ReadMaterialCookRecord(inputs.Cache);
        ASSERT_TRUE(record) << result.output;
        const fs::path bundle = project.Path() / "Game.app/Contents/Resources/.Cache/Shaders";
        std::string stageError;
        ASSERT_TRUE(StageCookedShaderPackages(record->Packages, inputs.Cache, bundle, stageError)) << stageError;

        Rendering::MaterialBuildContext context;
        context.AdapterShaderDir = inputs.EngineShaders;
        context.PackageShaderDirs = inputs.PackageShaderDirs;
        context.ProjectRoots = {inputs.ProjectAssets};
        context.AssetSourceRoots.push_back({"project", inputs.ProjectAssets});
        context.ReadOnlyCacheRoots = {bundle};
        context.CacheRoot = project.Path() / "UserData/.Cache/Shaders";
        PlanarReflectionKeyCounts mirror;
        PlanarReflectionKeyCounts pairLayoutMirror;
        ScopedCookOnlyRuntime cookOnly;
        for (const char* name : {"ClearCoat", "Glass"})
        {
            const fs::path materialPath = project.Path() / "Assets/Materials" / (std::string(name) + ".material");
            MaterialAsset asset(GUID::Generate(), materialPath);
            ASSERT_TRUE(asset.Load()) << materialPath;
            mirror += AskPlanarReflectionKeys(asset.GetDocument(), materialPath, name, reaches,
                                              Engine::Renderer::kPrewarmMeshLayouts, ocean, context, bundle);
        }
        // An imported model's materials compose as the default PBR family. The mirror draws the blended one too:
        // its world pass draws Blend materials in the batched order.
        for (const auto& imported : Tools::MaterialCook::kImportedMeshMaterialTargets)
        {
            MaterialDocument document = MaterialDocument::CreateDefaultPBR(imported.DocumentName);
            document.alphaMode = imported.AlphaMode;
            const fs::path modelPath = project.Path() / "Assets/Models" / imported.File;
            const std::string name = ImportedMeshMaterialName(imported.AlphaMode);
            mirror += AskPlanarReflectionKeys(document, modelPath, name, reaches, Engine::Renderer::kPrewarmMeshLayouts,
                                              ocean, context, bundle);
            if (imported.AlphaMode == MaterialAlphaMode::Opaque)
                pairLayoutMirror += AskPlanarReflectionKeys(document, modelPath, name, reaches,
                                                            std::span(&kVertexColorLayout, 1), ocean, context, bundle);
        }
        if (ocean)
        {
            std::vector<Rendering::ShaderVariantKey> surfaceKeys;
            for (std::size_t set = 0; set < Ocean::kOceanSurfacePassKeywordSetCount; ++set)
            {
                const Rendering::MaterialKeyword passKeywords = Ocean::OceanSurfacePassKeywordSet(set);
                // A pass takes at most one sky light keyword.
                if (Rendering::HasKeyword(passKeywords, Rendering::MaterialKeyword::SkyLightSphere) &&
                    Rendering::HasKeyword(passKeywords, Rendering::MaterialKeyword::SkyLightFlatHeight))
                    continue;
                surfaceKeys.push_back({.materialKeywords = Ocean::OceanSurfaceMaterialKeywords(false) | passKeywords});
            }
            for (const Ocean::OceanSurfaceProgram program :
                 {Ocean::OceanSurfaceProgram::Open, Ocean::OceanSurfaceProgram::Clipped})
            {
                const MaterialDocument surface = Ocean::BuildOceanSurfaceMaterialDocument(program);
                ExpectServedFromBundle(surface, context.CacheRoot / "Synthetic/ocean.material", surface.materialName,
                                       surfaceKeys, context, bundle);
            }
        }
        ASSERT_GT(mirror.Asked, 0u) << "the mirror asks for no key, so the test checks none";
        ASSERT_GT(pairLayoutMirror.Asked, 0u) << "the mirror asks for no key on the paired layout";
        RecordProperty("planarMirrorKeys" + arm, std::to_string(mirror.Asked));
        RecordProperty("planarMirrorPairLayoutKeys" + arm, std::to_string(pairLayoutMirror.Asked));
        EXPECT_EQ(mirror.Unserved, ocean ? 0u : mirror.Asked) << arm << ": a cook without an ocean cooks a mirror key";
        EXPECT_EQ(pairLayoutMirror.Unserved, ocean ? 0u : pairLayoutMirror.Asked)
            << arm << ": a cook without an ocean cooks a mirror key on the paired layout";
    }
}

// Draws on layouts beyond the cook's four: a cook without the export's pairs file misses each of their keys off
// the four layouts; a cook with it serves every key (MeshDrawKeys), and only the paired materials cook more. The
// clear coat keeps the opaque material's programs apart from the imported stand-ins' shared programs.
TEST(MaterialVariantCookIntegration, TheBundleServesEveryDrawOfTheMeshLayoutsTheExportPairs)
{
    using namespace GameEngine;
    using Rendering::VertexAttributeFlags;
    TestUtils::ScopedTempDir project{TestUtils::MakeUniqueTempDirectory("material_mesh_layouts")};
    const fs::path materials = project.Path() / "Assets/Materials";
    fs::create_directories(materials);
    std::ofstream(materials / "Painted.material") << R"({
  "schemaVersion": 3,
  "materialName": "Painted",
  "lightingModel": "StandardPBR",
  "alphaMode": "Opaque",
  "surfaceShader": "Surfaces/standard_pbr.glsl",
  "properties": {"enableClearCoat": true, "clearCoat": 1.0, "clearCoatRoughness": 0.1}
})";
    std::ofstream(materials / "Leaves.material") << R"({
  "schemaVersion": 3,
  "materialName": "Leaves",
  "lightingModel": "StandardPBR",
  "alphaMode": "Mask",
  "surfaceShader": "Surfaces/standard_pbr.glsl"
})";

    Mesh painted{};
    painted.Vertices.resize(3);
    painted.Indices = {0, 1, 2};
    Mesh leaves = painted;
    painted.Color0.assign(3 * 4, 0.5f);
    painted.Vertices[0].Tangent[0] = 1.0f;
    leaves.Skinned = true;
    leaves.Joints0.assign(3 * 4, 1);
    leaves.Weights0.assign(3 * 4, 0.125f);
    leaves.Joints1.assign(3 * 4, 2);
    leaves.Weights1.assign(3 * 4, 0.125f);
    leaves.TexCoords1.assign(3 * 2, 0.25f);
    const std::pair<fs::path, VertexAttributeFlags> draws[] = {
        {materials / "Painted.material", Rendering::MeshVertexFlags(painted, ResolveMeshLODGeometry(painted))},
        {materials / "Leaves.material", Rendering::MeshVertexFlags(leaves, ResolveMeshLODGeometry(leaves))},
        {materials / "Painted.material", Rendering::MeshVertexFlags(leaves, ResolveMeshLODGeometry(leaves))}};
    ASSERT_EQ(draws[0].second, VertexAttributeFlags::StandardMeshWithTangent | VertexAttributeFlags::HasColor);
    ASSERT_EQ(draws[1].second, VertexAttributeFlags::StandardMesh | VertexAttributeFlags::Skinned8 |
                                   VertexAttributeFlags::HasUV1);

    const fs::path fixtures = TestPaths::StagedRoot();
    DesktopMaterialCookInputs without;
    without.ProjectAssets = project.Path() / "Assets";
    without.EngineShaders = fixtures / "Engine/Modules/Rendering/Shaders";
    without.PackageShaderDirs = {fixtures / "Engine/Modules/GPUFogParticles/Shaders",
                                 TestPaths::ExecutableDirectory() / "Fixtures/MaterialVariantCook/PackageShaders"};
    without.Cache = project.Path() / ".Build/CookWithoutPairs";
    // The scenes reach a world pass state the table lacks (height fog with reflections), so a pair's layout
    // also takes the keys of that world pass.
    const auto reaches = ReadWorldPassViewReach(
        R"({"passes": [{"id": "Fog", "type": "HeightFogParamsUpload"},
            {"id": "World", "type": "WorldRender", "keywords": ["ForwardPlus", "Instanced", "Shadows", "IBL"]}]})",
        std::unordered_set<std::string>{"HeightFogEffect", "ScreenSpaceReflectionsEffect"});
    const Rendering::MaterialKeyword reachedWorldPass =
        Rendering::ComposeWorldPassViewKeywords(kForwardPlusWorldPass, {.Reflections = true, .HeightFog = true});
    const std::vector<Rendering::MaterialKeyword> declaredWorldPasses = ColourWorldPasses();
    ASSERT_EQ(std::count(declaredWorldPasses.begin(), declaredWorldPasses.end(), reachedWorldPass), 0)
        << "the table declares the reached world pass, so the reach adds no key";
    std::string error;
    without.WorldPassReach = project.Path() / ".Build/world-pass-reach.txt";
    ASSERT_TRUE(WriteWorldPassViewReach(without.WorldPassReach, reaches, error)) << error;
    DesktopMaterialCookInputs with = without;
    with.Cache = project.Path() / ".Build/CookWithPairs";
    with.MeshLayouts = project.Path() / ".Build/mesh-layouts.txt";
    Rendering::MaterialBuildContext cookRoots;
    cookRoots.AssetSourceRoots = MaterialCookAssetSourceRoots(without.ProjectAssets, {});
    std::vector<ShippedMeshDraw> shipped;
    for (const auto& [materialPath, layout] : draws)
        shipped.push_back({{Rendering::MaterialSourceIdentityKey(materialPath, cookRoots)}, layout});
    // A material the cook does not have: the cook warns once and cooks nothing for it.
    constexpr std::string_view kUnknownMaterial = "project/materials/missing.material";
    shipped.push_back({{std::string(kUnknownMaterial)}, draws[1].second});
    ASSERT_TRUE(WriteMeshLayoutPairs(with.MeshLayouts, ShippedMeshLayoutPairs(shipped, {}), error)) << error;

    const fs::path tool = TestPaths::ExecutableDirectory().parent_path() / "Tools" / GE_MATERIAL_VARIANT_COOK_FILENAME;
    const ScopedRestoredCompileInputs restoredInputs;
    const ScopedDesktopCompileInputs desktopInputs;
    FlatMap<std::string, std::size_t> cookedWithout;
    long long cookedTotalWithout = 0;
    for (const bool withPairs : {false, true})
    {
        const DesktopMaterialCookInputs& inputs = withPairs ? with : without;
        const std::string arm = withPairs ? "WithPairs" : "WithoutPairs";
        const auto cookStart = std::chrono::steady_clock::now();
        const ShellProcessResult result =
            RunProcessCaptured(tool.string(), DesktopMaterialCookArguments(inputs), std::chrono::minutes(45));
        RecordProperty("cookSeconds" + arm,
                       std::to_string(std::chrono::duration<double>(std::chrono::steady_clock::now() - cookStart).count()));
        ASSERT_FALSE(result.cancelled) << result.output;
        ASSERT_EQ(result.exitCode, 0) << result.output;
        const std::optional<MaterialCookRecord> record = ReadMaterialCookRecord(inputs.Cache);
        ASSERT_TRUE(record) << result.output;
        const std::size_t unknownWarnings =
            result.output.find("1 material(s) of the mesh layout pairs match no material of this cook") ==
                    std::string::npos
                ? 0
                : 1;
        EXPECT_EQ(unknownWarnings, withPairs ? 1u : 0u) << result.output;
        EXPECT_EQ(result.output.find(kUnknownMaterial) != std::string::npos, withPairs) << result.output;
        const fs::path bundle = project.Path() / arm / ".Cache/Shaders";
        std::string stageError;
        ASSERT_TRUE(StageCookedShaderPackages(record->Packages, inputs.Cache, bundle, stageError)) << stageError;
        RecordProperty("variantsCooked" + arm, std::to_string(SummaryCount(result.output, "cooked")));
        RecordProperty("packages" + arm, std::to_string(record->Packages.size()));
        const long long cookedTotal = SummaryCount(result.output, "cooked");
        ASSERT_GE(cookedTotal, 0) << result.output;
        long long pairedAdded = 0;
        for (const char* material : {"Painted", "Leaves"})
        {
            const std::size_t cooked = CookedVariantCount(result.output, material);
            if (!withPairs)
            {
                cookedWithout.GetOrInsert(material) = cooked;
                continue;
            }
            EXPECT_GT(cooked, cookedWithout.GetOrInsert(material)) << material << " cooks no variant for its pairs";
            pairedAdded += static_cast<long long>(cooked) - static_cast<long long>(cookedWithout.GetOrInsert(material));
        }
        if (!withPairs)
            cookedTotalWithout = cookedTotal;
        else
        {
            EXPECT_EQ(cookedTotal - cookedTotalWithout, pairedAdded) << "an unpaired material cooks other variants with the pairs";
            // The cook's own count of the variants the pairs add.
            EXPECT_EQ(SummaryCount(result.output, "added by"), cookedTotal - cookedTotalWithout)
                << result.output;
        }

        Rendering::MaterialBuildContext context;
        context.AdapterShaderDir = inputs.EngineShaders;
        context.PackageShaderDirs = inputs.PackageShaderDirs;
        context.ProjectRoots = {inputs.ProjectAssets};
        context.AssetSourceRoots = cookRoots.AssetSourceRoots;
        context.ReadOnlyCacheRoots = {bundle};
        context.CacheRoot = project.Path() / "UserData" / arm;
        std::string reason;
        const auto index =
            Rendering::ShaderProgramIndex::Load(bundle / Rendering::kShaderProgramIndexFileName, context, &reason);
        ASSERT_NE(index, nullptr) << reason;
        context.ProgramIndex = index;
        std::size_t extraLayoutKeys = 0;
        std::size_t unservedKeys = 0;
        ScopedCookOnlyRuntime cookOnly;
        for (const auto& [materialPath, layout] : draws)
        {
            MaterialAsset asset(GUID::Generate(), materialPath);
            ASSERT_TRUE(asset.Load()) << materialPath;
            const std::string name = PathToUtf8(materialPath.stem());
            const auto keys = MeshDrawKeys(asset.GetDocument(), layout, reaches);
            for (const auto& key : keys)
                extraLayoutKeys += std::find(std::begin(Engine::Renderer::kPrewarmMeshLayouts),
                                             std::end(Engine::Renderer::kPrewarmMeshLayouts),
                                             key.vertexFlags) == std::end(Engine::Renderer::kPrewarmMeshLayouts);
            if (withPairs)
                ExpectServedFromBundle(asset.GetDocument(), materialPath, name, keys, context, bundle);
            else
                for (const auto& key : keys)
                    unservedKeys += !BuildAsTheRuntime(asset.GetDocument(), materialPath, name, key, context).success;
        }
        ASSERT_GT(extraLayoutKeys, 0u) << "no draw asks for a key outside the four layouts, so the test checks none";
        RecordProperty("keysOffTheFourLayouts" + arm, std::to_string(extraLayoutKeys));
        EXPECT_EQ(index->GetCounts().Misses, withPairs ? 0u : extraLayoutKeys) << arm;
        EXPECT_EQ(unservedKeys, withPairs ? 0u : extraLayoutKeys) << arm;
    }
}

// A desktop runtime compiles the terrain grass placement's compute programs from the engine shader tree,
// and registers the grass draw-mode materials when it first draws grass. An export's cook compiles both
// into the bundle, so the packaged game serves the compute programs, built as the runtime builds them
// (MakeGrassComputeCompileRequest), from the bundle without a compiler.
TEST(MaterialVariantCookIntegration, AnExportedBundleServesTheTerrainGrassPrograms)
{
    using namespace GameEngine;
    TestUtils::ScopedTempDir project{TestUtils::MakeUniqueTempDirectory("material_grass_cook")};
    // The engine shader tree an export ships: the engine's shaders with the modules' staged beside them.
    const fs::path fixtures = TestPaths::StagedRoot();
    const fs::path packageShaders = TestPaths::ExecutableDirectory() / "Fixtures/MaterialVariantCook/PackageShaders";
    const fs::path engineShaders = project.Path() / "Content/Assets/Shaders";
    fs::create_directories(engineShaders);
    fs::copy(fixtures / "Engine/Modules/Rendering/Shaders", engineShaders, fs::copy_options::recursive);
    fs::copy(packageShaders, engineShaders, fs::copy_options::recursive | fs::copy_options::skip_existing);
    fs::create_directories(project.Path() / "Assets");

    DesktopMaterialCookInputs inputs;
    inputs.ProjectAssets = project.Path() / "Assets";
    inputs.EngineShaders = engineShaders;
    inputs.PackageShaderDirs = {fixtures / "Engine/Modules/GPUFogParticles/Shaders", packageShaders};
    inputs.Cache = project.Path() / ".Build/MaterialVariantCook";
    std::vector<std::string> arguments = DesktopMaterialCookArguments(inputs);
    arguments.insert(arguments.end(), {"--particle-row", "base"});
    const fs::path tool = TestPaths::ExecutableDirectory().parent_path() / "Tools" / GE_MATERIAL_VARIANT_COOK_FILENAME;
    const ShellProcessResult result = RunProcessCaptured(tool.string(), arguments, std::chrono::minutes(45));
    ASSERT_FALSE(result.cancelled) << result.output;
    ASSERT_EQ(result.exitCode, 0) << result.output;
    EXPECT_GT(CookedVariantCount(result.output, "terrain-grass-opaque"), 0u) << result.output;
    EXPECT_EQ(CookedVariantCount(result.output, "terrain-grass-compute"), std::size(TerrainGrass::kGrassComputePrograms))
        << result.output;

    const fs::path bundle = project.Path() / "Game.app/Contents/Resources/.Cache/Shaders";
    std::string stageError;
    const std::optional<MaterialCookRecord> record = ReadMaterialCookRecord(inputs.Cache);
    ASSERT_TRUE(record) << result.output;
    ASSERT_TRUE(StageCookedShaderPackages(record->Packages, inputs.Cache, bundle, stageError)) << stageError;

    ScopedDesktopCompileInputs desktopInputs;
    ScopedCookOnlyRuntime cookOnly;
    const fs::path userCache = project.Path() / "UserData/.Cache/Shaders";
    for (const TerrainGrass::GrassComputeProgram& program : TerrainGrass::kGrassComputePrograms)
    {
        Rendering::ShaderProgramCompileRequest request =
            TerrainGrass::MakeGrassComputeCompileRequest(engineShaders, program, false);
        request.readOnlyCacheRoots = {bundle};
        request.cacheRoot = userCache;
        Rendering::ShaderProgramCompileResult served{};
        std::string error;
        EXPECT_TRUE(Rendering::ShaderCompileService::CompileProgramToCache(request, Rendering::ShaderSourceKind::SpirV,
                                                                         served, &error))
            << program.ShaderFile << " was not cooked: " << error;
        EXPECT_EQ(served.shaderPkgPath.parent_path().parent_path(), bundle)
            << program.ShaderFile << " was served from " << served.shaderPkgPath << ", not from the bundle";
    }
}

namespace
{
// Every key the CBT terrain's draws ask for, built from the feature's own keyword functions over the registered key
// (the document's keywords, the procedural clamp and CBTTerrainMaterialKeywords): the colour draw under each shipped
// world pass, in each view state of its reach (CBTTerrainReaches) and under each sky light; the camera prepass head under
// each world pass and with none recorded; and the probe face draw, which adds no pass keyword.
// Each shipped world pass with every effect a project can turn on in its views. Only an IBL pass takes a DDGI volume.
std::vector<GameEngine::Rendering::WorldPassViewReach> CBTTerrainReaches()
{
    std::vector<GameEngine::Rendering::WorldPassViewReach> reaches;
    for (const GameEngine::Rendering::MaterialKeyword worldPass : {kForwardPlusWorldPass, kWebWorldPass})
        reaches.push_back({.PassKeywords = worldPass, .AmbientOcclusion = true, .HeightFog = true,
                           .Reflections = true,
                           .DDGI = GameEngine::Rendering::HasKeyword(worldPass, GameEngine::Rendering::MaterialKeyword::IBL)});
    return reaches;
}

std::vector<GameEngine::Rendering::ShaderVariantKey> CBTTerrainDrawKeys(const GameEngine::MaterialDocument& document)
{
    using namespace GameEngine;
    using Rendering::MaterialKeyword;
    const Rendering::ShaderVariantKey registered = Engine::Renderer::DeriveBaseVariantKey(document);
    std::vector<Rendering::ShaderVariantKey> keys;
    const auto add = [&](MaterialKeyword materialKeywords, MaterialKeyword passKeywords) {
        Rendering::ShaderVariantKey key = registered;
        key.materialKeywords |= materialKeywords | passKeywords;
        Rendering::ApplyCustomVertexShaderClamp(key);
        if (std::find(keys.begin(), keys.end(), key) == keys.end())
            keys.push_back(key);
    };
    const MaterialKeyword terrain = CBTTerrainECS::CBTTerrainMaterialKeywords();
    for (const Rendering::WorldPassViewReach& reach : CBTTerrainReaches())
    {
        for (Rendering::WorldPassViewState state : Rendering::ReachedWorldPassViewStates(reach))
            for (const MaterialKeyword skyLight :
                 {MaterialKeyword::None, MaterialKeyword::SkyLightSphere, MaterialKeyword::SkyLightFlatHeight})
            {
                state.SkyLight = skyLight;
                const MaterialKeyword color = CBTTerrainECS::CBTRenderFeature::ComposeColorKeywords(
                    Rendering::ComposeWorldPassViewKeywords(reach.PassKeywords, state), MaterialKeyword::None,
                    std::nullopt);
                add(terrain, Rendering::NarrowColorPassKeywords(registered.materialKeywords | terrain, color));
            }
        add(terrain, CBTTerrainECS::CBTTerrainPrepassHeadKeywords(reach.PassKeywords));
    }
    add(terrain, CBTTerrainECS::CBTTerrainPrepassHeadKeywords(std::nullopt));
    add(CBTTerrainECS::CBTTerrainProbeFaceMaterialKeywords(), MaterialKeyword::None);
    return keys;
}
} // namespace

// The CBT terrain registers its material at run time, so only the cook's own terrain rows ship its programs. A desktop
// bundle serves every key its draws ask for without a compiler: the colour draw, the camera prepass head and the probe
// face.
TEST(MaterialVariantCookIntegration, AnExportedBundleServesEveryKeyOfTheTerrainDraws)
{
    using namespace GameEngine;
    TestUtils::ScopedTempDir project{TestUtils::MakeUniqueTempDirectory("material_terrain_cook")};
    fs::create_directories(project.Path() / "Assets");
    const fs::path fixtures = TestPaths::StagedRoot();
    DesktopMaterialCookInputs inputs;
    inputs.ProjectAssets = project.Path() / "Assets";
    inputs.EngineShaders = fixtures / "Engine/Modules/Rendering/Shaders";
    inputs.PackageShaderDirs = {fixtures / "Engine/Modules/GPUFogParticles/Shaders",
                                TestPaths::ExecutableDirectory() / "Fixtures/MaterialVariantCook/PackageShaders"};
    inputs.Cache = project.Path() / ".Build/MaterialVariantCook";
    inputs.WorldPassReach = project.Path() / ".Build/world-pass-reach.txt";
    std::string reachError;
    ASSERT_TRUE(WriteWorldPassViewReach(inputs.WorldPassReach, CBTTerrainReaches(), reachError)) << reachError;
    std::vector<std::string> arguments = DesktopMaterialCookArguments(inputs);
    arguments.insert(arguments.end(), {"--particle-row", "base"});
    const fs::path tool = TestPaths::ExecutableDirectory().parent_path() / "Tools" / GE_MATERIAL_VARIANT_COOK_FILENAME;
    const ShellProcessResult result = RunProcessCaptured(tool.string(), arguments, std::chrono::minutes(45));
    ASSERT_FALSE(result.cancelled) << result.output;
    ASSERT_EQ(result.exitCode, 0) << result.output;

    const std::optional<MaterialCookRecord> record = ReadMaterialCookRecord(inputs.Cache);
    ASSERT_TRUE(record) << result.output;
    const fs::path bundle = project.Path() / "Game.app/Contents/Resources/.Cache/Shaders";
    std::string stageError;
    ASSERT_TRUE(StageCookedShaderPackages(record->Packages, inputs.Cache, bundle, stageError)) << stageError;

    Rendering::MaterialBuildContext context;
    context.AdapterShaderDir = inputs.EngineShaders;
    context.PackageShaderDirs = inputs.PackageShaderDirs;
    context.ReadOnlyCacheRoots = {bundle};
    context.CacheRoot = project.Path() / "UserData/.Cache/Shaders";
    const fs::path materialPath = context.CacheRoot / "Synthetic" / "cbt_terrain.material";
    fs::create_directories(materialPath.parent_path());
    ScopedDesktopCompileInputs desktopInputs;
    ScopedCookOnlyRuntime cookOnly;

    const MaterialDocument document = CBTTerrainECS::BuildCBTTerrainMaterialDocument();
    const std::vector<Rendering::ShaderVariantKey> keys = CBTTerrainDrawKeys(document);
    EXPECT_TRUE(std::any_of(keys.begin(), keys.end(), [](const Rendering::ShaderVariantKey& key) {
        return Rendering::HasKeyword(key.materialKeywords, Rendering::MaterialKeyword::Instanced);
    })) << "no terrain draw asks for an instanced head, so the test checks none";
    ExpectServedFromBundle(document, materialPath, "CBTTerrain/Default", keys, context, bundle);
}

TEST(MaterialVariantCookIntegration, CommittedGraphSamplesCookValidatedWebPackages)
{
    const char* configuredPython = std::getenv("GE_PYTHON");
    const auto preflight = GameEngine::RunProcessCaptured(
        configuredPython ? configuredPython : "python3",
        {ShaderCookScript().string(), "--self-test"});
    if (preflight.exitCode != 0)
        GTEST_SKIP() << "WGSL toolchain unavailable (glslc/naga/tint): " << preflight.output;
    GameEngine::TestUtils::ScopedTempDir project{
        GameEngine::TestUtils::MakeUniqueTempDirectory("material_graph_web_cook")};
    ASSERT_NO_FATAL_FAILURE(CopyGraphSamples(project.Path()));
    // Each particle shape cooks one row, the keyword-less base program; it composes both
    // stages' particle varyings, which WGSL must accept as stage interfaces. The export
    // cooks the whole request set (Particles::ParticleRenderVariants).
    const auto result = Cook(project.Path(), true, {"--particle-row", "base"});
    ASSERT_NO_FATAL_FAILURE(CheckCook(result));
    const std::size_t shapes = GameEngine::Particles::ParticleRenderMaterialShapes().size();
    ASSERT_GT(shapes, 0u);
    for (std::size_t shape = 0; shape <= shapes; ++shape)
        EXPECT_EQ(CookedVariantCount(result.output, "particles-" + std::to_string(shape)),
                  shape < shapes ? 1u : 0u)
            << "particles-" << shape << " of " << shapes << " shapes\n" << result.output;
}
