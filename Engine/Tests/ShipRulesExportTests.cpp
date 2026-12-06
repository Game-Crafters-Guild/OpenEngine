// Ship rules on the export routes that run BuildPipeline::Execute: the Linux and Steam Deck
// runtime-template routes, which run on any host. An Always folder ships what nothing uses, a
// Never asset that a shipped asset uses fails the export before any copy, and so does a Never
// asset that a build step adds. A shipped model that does not load fails the export at its LOD cook.

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/MeshLODGenerator.h"
#include "Assets/MeshLODGeometry.h"
#include "Assets/ModelAsset.h"
#include "Assets/Parsers/SceneAssetParser.h"
#include "Assets/RuntimeHumanoidProfile.h"
#include "Core/Engine.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/BuildPipeline.h"
#include "Engine/Build/MaterialVariantCookTool.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"
#include "ShippedMeshLayoutPairs.h"
#include "ShippedScriptSources.h"
#include "TestEnvVar.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace GameEngine
{
// A pair as the pairs file spells it: the layout in hexadecimal, a tab, the material.
static void PrintTo(const MeshLayoutPair& pair, std::ostream* out)
{
    *out << std::hex << static_cast<uint32_t>(pair.Layout) << std::dec << '\t' << pair.Material;
}
} // namespace GameEngine

namespace
{

void WriteFile(const fs::path& path, std::string_view bytes)
{
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
}

constexpr std::string_view kOpaqueMaterial = R"({"schemaVersion": 3, "materialName": "Paint",
    "lightingModel": "StandardPBR", "alphaMode": "Opaque", "surfaceShader": "Surfaces/standard_pbr.glsl"})";

// `models/colored.gltf` under `assets`: one triangle with a float COLOR_0 under the file's one material.
void WriteColoredModel(const fs::path& assets)
{
    WriteFile(assets / "models/colored.gltf", R"({
  "asset": {"version": "2.0"},
  "scene": 0, "scenes": [{"nodes": [0]}], "nodes": [{"mesh": 0}],
  "materials": [{"name": "Imported"}],
  "meshes": [{"primitives": [{"attributes": {"POSITION": 0, "COLOR_0": 1}, "material": 0}]}],
  "accessors": [
    {"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]},
    {"bufferView": 1, "componentType": 5126, "count": 3, "type": "VEC3"}
  ],
  "bufferViews": [{"buffer": 0, "byteOffset": 0, "byteLength": 36},
                  {"buffer": 0, "byteOffset": 36, "byteLength": 36}],
  "buffers": [{"byteLength": 72, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAAAACAPwAAAAAAAAAAAAAAAAAAAD8AAAAAAAAAAAAAAAAAAIA+"}]
})");
}

// The target name is the parameter: both routes share step 6, and the test guards that.
class ShipRulesExport : public testing::TestWithParam<const char*>
{
protected:
    void SetUp() override
    {
        WriteFile(Assets / "Scenes/Main.scene", "[scene name=\"Main\" version=1]\n");
        WriteFile(Assets / "Data/units.json", "{}");
        WriteFile(Assets / "Loose/notes.json", "{}");
        WriteFile(Assets / "Old/units.json", "{}");
        // Opaque mandatory dependencies; this fixture does not render text or retarget a rig.
        WriteFile(Assets / "Fonts/Roboto-Regular.ttf", "TTFDATA");
        WriteFile(Assets / kRuntimeHumanoidProfilePath, "{}");
        // The public prebuilt-runtime route stages this header without launching it.
        std::array<char, 20> elf{};
        elf[0] = 0x7f; elf[1] = 'E'; elf[2] = 'L'; elf[3] = 'F';
        elf[4] = 2; elf[5] = 1; elf[18] = 62;
        WriteFile(Runtime / "Player", {elf.data(), elf.size()});
    }
    void TearDown() override
    {
        Engine.Shutdown();
        fs::current_path(PreviousDirectory);
    }
    // Writes FolderRules as the records of the project's asset database, then starts the engine.
    void Start()
    {
        std::string database = "{\"format\":\"assetdb\",\"version\":2}\n";
        for (const auto& [folder, ship] : FolderRules)
            database += "{\"folder_rule\":\"" + folder + "\",\"ship\":\"" + ship + "\"}\n";
        WriteFile(Project / "AssetDatabase.assetdb", database);
        Config.WorkspaceDirectory = Project.string();
        Config.AssetDirectory = Assets.string();
        Config.AssetDatabaseFile = (Project / "AssetDatabase.assetdb").string();
        Config.AssetDatabaseCacheDirectory = (Project / ".Cache/AssetDatabase").string();
        ASSERT_TRUE(Engine.Initialize(Config));
        Engine.GetAssetManager().WaitForStartupScan();
    }
    BuildSettings Settings() const
    {
        BuildSettings build;
        build.platformName = GetParam();
        build.projectRoot = Project;
        build.prebuiltPlayerDirectory = Runtime;
        build.outputDirectory = Output;
        build.compileScripts = false;
        build.buildConfiguration = "Release";
        build.scenes = {"Scenes/Main.scene"};
        build.playerConfig.gameName = "ShipRulesProbe";
        return build;
    }
    static bool HasError(const BuildProgress& progress, const std::string& sentence)
    {
        return std::find(progress.errors.begin(), progress.errors.end(), sentence) != progress.errors.end();
    }
    // True when the cook exited before it wrote its record, for example on an input folder that does not exist.
    static bool CookFailedBeforeItsRecord(const BuildProgress& progress)
    {
        return std::any_of(progress.warnings.begin(), progress.warnings.end(), [](const std::string& warning) {
            return warning.starts_with("MaterialVariantCook failed") &&
                warning.find("before it wrote its record") != std::string::npos;
        });
    }
    // The project and output folders hold text that a shell changes (cmd expands %OS%; sh expands $5 and
    // runs the backticks), so every export of the suite proves that its tools get these paths as written.
#if defined(_WIN32)
    static constexpr std::string_view kShellFolder = "Orange %OS% & ^ $5 'a'";
#else
    static constexpr std::string_view kShellFolder = "Tower $5 `echo x`";
#endif
    TestUtils::ScopedTempDir Temporary{TestUtils::MakeUniqueTempDirectory("ship_rules_export")};
    const fs::path PreviousDirectory = fs::current_path();
    const fs::path Project = Temporary.Path() / kShellFolder;
    const fs::path Assets = Project / "Assets";
    const fs::path Runtime = Temporary.Path() / "Runtime";
    const fs::path Output = Temporary.Path() / (std::string(kShellFolder) + " out");
    ApplicationConfig Config;
    EngineCore Engine;
    // Folder ship rules: {folder, rule}.
    std::vector<std::pair<std::string, std::string>> FolderRules = {{"Data", "always"}, {"Old", "never"}};
};

} // namespace

TEST_P(ShipRulesExport, AnAlwaysFolderShipsWhatNothingUses)
{
    // A project with no mesh writes no mesh layouts, and an earlier export's file goes.
    WriteFile(Project / ".Build/mesh-layouts.txt", "10007\tproject/old.material\n");
    Start();
    BuildPipeline pipeline(nullptr);
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
    EXPECT_TRUE(fs::exists(Output / "Assets/Data/units.json"));
    EXPECT_FALSE(fs::exists(Output / "Assets/Loose/notes.json"));
    EXPECT_FALSE(fs::exists(Output / "Assets/Old/units.json"));
    EXPECT_FALSE(fs::exists(Project / ".Build/mesh-layouts.txt"));
    // The cook gets the pairs only from a file this export wrote.
    const std::optional<MaterialCookRecord> record = ReadMaterialCookRecord(Project / ".Build/MaterialVariantCook");
    ASSERT_TRUE(record.has_value()) << testing::PrintToString(progress.warnings);
    EXPECT_TRUE(record->MeshLayouts.empty()) << record->MeshLayouts;
}

// The shipped game.config holds what the project's settings say, not the session's live LOD import settings.
TEST_P(ShipRulesExport, TheGameConfigShipsTheProjectsSettingsNotTheSessionsLiveLodImport)
{
    WriteFile(ProjectSettingsFilePath(Project), R"({ "import.autoGenerateLODs": false, "window.width": 1280 })");
    struct LiveLodGenerationOn
    {
        LODImportSettings Previous = GetLODImportSettings();
        LiveLodGenerationOn()
        {
            LODImportSettings on = Previous;
            on.AutoGenerateOnImport = true;
            SetLODImportSettings(on);
        }
        ~LiveLodGenerationOn() { SetLODImportSettings(Previous); }
    } liveLodGenerationOn;
    Start();
    BuildSettings settings = Settings();
    settings.playerConfig = LoadProjectGameConfig(Project);
    BuildPipeline pipeline(nullptr);
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(settings, [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
    ASSERT_TRUE(fs::exists(Output / "game.config"));
    const GameConfig shipped = LoadGameConfig(Output / "game.config");
    EXPECT_FALSE(shipped.lod.autoGenerate);
    EXPECT_EQ(shipped.windowWidth, 1280u);
}

// A shipped prefab draws a vertex-coloured model with the model's own (imported) material and with a project
// material of its own; a material in an Always folder can draw on any shipped mesh. The export names each pair for
// the material cook, under the name the cook gives the material.
TEST_P(ShipRulesExport, TheExportWritesTheMaterialAndVertexLayoutPairsItsPrefabsDraw)
{
    WriteColoredModel(Assets);
    WriteFile(Assets / "materials/paint.material", kOpaqueMaterial);
    WriteFile(Assets / "Data/any.material", kOpaqueMaterial);
    WriteFile(Assets / "Data/painted.prefab", "[prefab name=\"Painted\" version=1]\n\n"
                                              "[entity id=\"e_1\"]\n"
                                              "MeshRenderer.meshAsset = [path=\"models/colored.gltf\"]\n"
                                              "MeshRenderer.material = [path=\"materials/paint.material\"]\n"
                                              "[entity id=\"e_2\"]\n"
                                              "MeshRenderer.meshAsset = [path=\"models/colored.gltf\"]\n"
                                              "[entity id=\"e_3\"]\n"
                                              "MeshRenderer.meshPrimitive = Cube\n"
                                              "MeshRenderer.material = [path=\"materials/primitive.material\"]\n");
    // A primitive draws a layout the cook warms, so its own material takes no pair.
    WriteFile(Assets / "materials/primitive.material", kOpaqueMaterial);
    Start();
    BuildPipeline pipeline(nullptr);
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);

    std::string error;
    const std::vector<MeshLayoutPair> pairs = ReadMeshLayoutPairsFile(Project / ".Build/mesh-layouts.txt", error);
    ASSERT_TRUE(error.empty()) << error << '\n' << testing::PrintToString(progress.warnings);
    constexpr auto kColored = Rendering::VertexAttributeFlags::StandardMesh | Rendering::VertexAttributeFlags::HasColor;
    const std::vector<MeshLayoutPair> expected = {{ImportedMeshMaterialName(MaterialAlphaMode::Opaque), kColored},
                                                  {"project/data/any.material", kColored},
                                                  {"project/materials/paint.material", kColored}};
    EXPECT_EQ(pairs, expected);

    // The cook names the pairs file it was given, so a written file that never reaches the cook fails.
    const std::optional<MaterialCookRecord> record = ReadMaterialCookRecord(Project / ".Build/MaterialVariantCook");
    ASSERT_TRUE(record.has_value()) << testing::PrintToString(progress.warnings);
    std::error_code ec;
    EXPECT_TRUE(fs::equivalent(record->MeshLayouts, Project / ".Build/mesh-layouts.txt", ec)) << record->MeshLayouts;
}

// An export that cannot write its pairs file warns with the file's path and hands the cook no file, so the cook
// never reads an older export's pairs.
TEST_P(ShipRulesExport, AnExportThatCannotWriteItsMeshLayoutsWarnsAndHandsTheCookNoFile)
{
    WriteColoredModel(Assets);
    WriteFile(Assets / "materials/paint.material", kOpaqueMaterial);
    WriteFile(Assets / "Data/painted.prefab", "[prefab name=\"Painted\" version=1]\n\n[entity id=\"e_1\"]\n"
                                              "MeshRenderer.meshAsset = [path=\"models/colored.gltf\"]\n"
                                              "MeshRenderer.material = [path=\"materials/paint.material\"]\n");
    const fs::path file = Project / ".Build/mesh-layouts.txt";
    WriteFile(file / "blocker.txt", "a folder where the pairs file goes");
    Start();
    BuildPipeline pipeline(nullptr);
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);

    const std::string path = PathToUtf8(file);
    EXPECT_EQ(std::ranges::count_if(progress.warnings,
                                    [&path](const std::string& warning) {
                                        return warning.find("Could not write the mesh layouts") != std::string::npos &&
                                               warning.find(path) != std::string::npos;
                                    }),
              1)
        << testing::PrintToString(progress.warnings);
    const std::optional<MaterialCookRecord> record = ReadMaterialCookRecord(Project / ".Build/MaterialVariantCook");
    ASSERT_TRUE(record.has_value()) << testing::PrintToString(progress.warnings);
    EXPECT_TRUE(record->MeshLayouts.empty()) << record->MeshLayouts;
}

namespace
{
// Three vertices and three indices, with zero tangents and no optional stream.
Mesh MakeShippedTriangle()
{
    Mesh mesh{};
    mesh.Vertices.resize(3);
    mesh.Indices = {0, 1, 2};
    return mesh;
}

Mesh MakeColoredTriangle()
{
    Mesh mesh = MakeShippedTriangle();
    mesh.Color0.assign(3 * 4, 0.5f);
    return mesh;
}

// Eight bone influences a vertex: both skin sets.
Mesh MakeEightInfluenceTriangle()
{
    Mesh mesh = MakeShippedTriangle();
    mesh.Skinned = true;
    mesh.Joints0.assign(3 * 4, 1);
    mesh.Weights0.assign(3 * 4, 0.125f);
    mesh.Joints1.assign(3 * 4, 2);
    mesh.Weights1.assign(3 * 4, 0.125f);
    return mesh;
}

// The draw of `mesh` with `material` as the export's walk records it.
ShippedMeshDraw DrawOf(const Mesh& mesh, std::string material, bool ignoresVertexColor = false)
{
    return {{std::move(material), ignoresVertexColor}, Rendering::MeshVertexFlags(mesh, ResolveMeshLODGeometry(mesh))};
}

constexpr auto kColoredLayout = Rendering::VertexAttributeFlags::StandardMesh | Rendering::VertexAttributeFlags::HasColor;
constexpr auto kEightInfluenceLayout =
    Rendering::VertexAttributeFlags::StandardMesh | Rendering::VertexAttributeFlags::Skinned8;

std::vector<ShippedMeshDraw> PrefabDraws()
{
    Mesh refused = MakeColoredTriangle();
    refused.Indices.clear();
    return {DrawOf(MakeColoredTriangle(), "project/paint.material"),
            DrawOf(MakeColoredTriangle(), "project/flat.material", true),
            DrawOf(MakeEightInfluenceTriangle(), "project/skin.material"),
            DrawOf(MakeShippedTriangle(), "project/plain.material"),
            DrawOf(refused, "project/refused.material")};
}
} // namespace

// Only a layout outside the cook's fixed four makes a pair: no pair for a mesh the registry refuses, and no colour
// for a material that ignores vertex colour.
TEST(ShippedMeshLayoutPairs, AShippedPrefabGivesExactlyItsExtraPairs)
{
    const std::vector<MeshLayoutPair> expected = {{"project/paint.material", kColoredLayout},
                                                  {"project/skin.material", kEightInfluenceLayout}};
    EXPECT_EQ(ShippedMeshLayoutPairs(PrefabDraws(), {}), expected);
}

// A material marked to ship always can draw on any shipped mesh: it takes every extra layout of the shipped meshes,
// as it draws them.
TEST(ShippedMeshLayoutPairs, AMaterialThatShipsAlwaysTakesEveryExtraLayoutOfTheShippedMeshes)
{
    const std::vector<MeshLayoutPair> expected = {{"project/always.material", kColoredLayout},
                                                  {"project/always.material", kEightInfluenceLayout},
                                                  {"project/always_flat.material", kEightInfluenceLayout},
                                                  {"project/paint.material", kColoredLayout},
                                                  {"project/skin.material", kEightInfluenceLayout}};
    EXPECT_EQ(ShippedMeshLayoutPairs(PrefabDraws(),
                                     {{"project/always.material", false}, {"project/always_flat.material", true}}),
              expected);
}

TEST(ShippedMeshLayoutPairs, TheFileReadsBackAsWrittenAndRefusesALineWithoutAMaterialOrADrawableLayout)
{
    TestUtils::ScopedTempDir temporary{TestUtils::MakeUniqueTempDirectory("mesh_layout_pairs")};
    const fs::path file = temporary.Path() / "mesh-layouts.txt";
    const std::vector<MeshLayoutPair> pairs = {{ImportedMeshMaterialName(MaterialAlphaMode::Mask), kColoredLayout},
                                               {"project/a folder/b.material", kEightInfluenceLayout}};
    std::string error;
    ASSERT_TRUE(WriteMeshLayoutPairs(file, pairs, error)) << error;
    EXPECT_EQ(ReadMeshLayoutPairsFile(file, error), pairs);
    EXPECT_TRUE(error.empty()) << error;
    WriteFile(file, "27\tproject/a folder/b.material\r\n\r\n");
    EXPECT_EQ(ReadMeshLayoutPairsFile(file, error),
              (std::vector<MeshLayoutPair>{{"project/a folder/b.material", kColoredLayout}}))
        << "a CRLF line and a line of only a carriage return";
    EXPECT_TRUE(error.empty()) << error;

    WriteFile(file, "10007\t\n");
    EXPECT_TRUE(ReadMeshLayoutPairsFile(file, error).empty());
    EXPECT_NE(error.find("is not '<layout>\\t<material>'"), std::string::npos) << error;
    WriteFile(file, "10007\tproject/a.material\n");
    EXPECT_TRUE(ReadMeshLayoutPairsFile(file, error).empty()) << "a flag past HasUV7";
    EXPECT_NE(error.find("with a flag no vertex stream has"), std::string::npos) << error;
    WriteFile(file, "26\tproject/a.material\n");
    EXPECT_TRUE(ReadMeshLayoutPairsFile(file, error).empty()) << "a layout without a position";
    EXPECT_NE(error.find("without a position"), std::string::npos) << error;
}

// The export reads the world passes of its render graph and the effects its staged scenes hold, and
// hands them to the material cook, which cooks the rows of each state they reach.
TEST_P(ShipRulesExport, TheMaterialCookGetsTheWorldPassStatesTheShippedScenesReach)
{
    WriteFile(Assets / "Pipelines/Probe.rendergraph", R"({"passes": [
        {"id": "Fog", "type": "HeightFogParamsUpload"},
        {"id": "Ocean", "type": "OceanRender"},
        {"id": "World", "type": "WorldRender", "keywords": ["ForwardPlus", "IBL"]}]})");
    WriteFile(Assets / "Scenes/Effects.scene", "[scene name=\"Effects\" version=1]\n\n[entity id=\"e_1\"]\n"
                                              "HeightFogEffect.enabled = true\n"
                                              "ScreenSpaceReflectionsEffect.enabled = true\n"
                                              "OceanSurface.PlanarReflections = true\n");
    Start();
    const fs::path reachFile = Project / ".Build/world-pass-reach.txt";
    for (const bool reached : {true, false})
    {
        BuildSettings settings = Settings();
        settings.renderPipelinePath = "Pipelines/Probe.rendergraph";
        if (reached)
            settings.scenes = {"Scenes/Effects.scene"};
        BuildPipeline pipeline(nullptr);
        BuildProgress progress;
        ASSERT_TRUE(pipeline.Execute(settings, [&progress](const BuildProgress& current) { progress = current; }))
            << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);

        std::ifstream in(reachFile, std::ios::binary);
        ASSERT_TRUE(in.is_open()) << reachFile << '\n' << testing::PrintToString(progress.warnings);
        const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        std::string error;
        const auto reaches = ReadWorldPassViewReachFile(reachFile, error);
        ASSERT_EQ(reaches.size(), 1u) << text << error;
        EXPECT_EQ(reaches[0].PassKeywords, Rendering::MaterialKeyword::ForwardPlus | Rendering::MaterialKeyword::IBL);
        EXPECT_EQ(reaches[0].HeightFog, reached) << text;
        EXPECT_EQ(reaches[0].Reflections, reached) << text;
        EXPECT_EQ(reaches[0].PlanarReflectionPass, reached) << text;
        EXPECT_FALSE(reaches[0].AmbientOcclusion || reaches[0].DDGI) << text;

        // The cook names the reach file it was given, so a written file that never reaches the cook fails.
        EXPECT_FALSE(CookFailedBeforeItsRecord(progress))
            << testing::PrintToString(progress.warnings);
        const std::optional<MaterialCookRecord> record = ReadMaterialCookRecord(Project / ".Build/MaterialVariantCook");
        ASSERT_TRUE(record.has_value()) << testing::PrintToString(progress.warnings);
        std::error_code ec;
        EXPECT_TRUE(fs::equivalent(record->WorldPassReach, reachFile, ec)) << record->WorldPassReach;
    }
}

TEST_P(ShipRulesExport, AnAssetAlwaysShipsUnreferencedAndAnAssetNeverStaysOutOfItsAlwaysFolder)
{
    Start();
    AssetRegistry& registry = Engine.GetAssetManager().GetRegistry();
    const std::string key(ShipRules::kAssetMetaKey);
    ASSERT_TRUE(registry.SetMetaValue(Assets / "Loose/notes.json", key, "always"));
    ASSERT_TRUE(registry.SetMetaValue(Assets / "Data/units.json", key, "never"));
    BuildPipeline pipeline(nullptr);
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
    EXPECT_TRUE(fs::exists(Output / "Assets/Loose/notes.json"));
    EXPECT_FALSE(fs::exists(Output / "Assets/Data/units.json"));
    const std::string keptOut =
        "Data/units.json is set to Never ship (from its own rule), so it does not ship, although its folder Data/ is "
        "Always.";
    EXPECT_NE(std::find(progress.warnings.begin(), progress.warnings.end(), keptOut), progress.warnings.end())
        << testing::PrintToString(progress.warnings);
}

TEST_P(ShipRulesExport, ANeverAssetAShippedSceneUsesFailsBeforeAnyCopy)
{
    WriteFile(Assets / "Old/Wall.png", "PNGDATA");
    WriteFile(Assets / "Scenes/Main.scene", "[scene name=\"Main\" version=1]\n"
                                            "[resource id=\"wall\" path=\"Old/Wall.png\"]\n"
                                            "\n"
                                            "[entity id=\"e_1\"]\n"
                                            "MeshRenderer.material = #wall\n");
    Start();
    BuildPipeline pipeline(nullptr);
    BuildProgress progress;
    EXPECT_FALSE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }));
    EXPECT_TRUE(HasError(progress, "Old/Wall.png is set to Never ship (from its folder Old/), but a shipped asset "
                                   "uses it: Scenes/Main.scene → Old/Wall.png. Remove the reference, or change the "
                                   "rule."))
        << testing::PrintToString(progress.errors);
    EXPECT_FALSE(fs::exists(Output / "Assets"));
}

TEST_P(ShipRulesExport, ABuildStepThatAddsANeverAssetFailsTheExport)
{
    Start();
    BuildPipeline pipeline(nullptr);
    BuildStep addOld;
    addOld.name = "add-old-data";
    addOld.phase = BuildStep::Phase::PreAssetCopy;
    const fs::path oldData = Assets / "Old/units.json";
    addOld.execute = [oldData](BuildContext& context) {
        AssetManifestEntry entry;
        entry.sourcePath = oldData;
        entry.outputPath = "Assets/Old/units.json";
        context.manifest.entries.push_back(entry);
        return true;
    };
    pipeline.RegisterStep(std::move(addOld));
    BuildProgress progress;
    EXPECT_FALSE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }));
    EXPECT_TRUE(HasError(progress, "Old/units.json is set to Never ship (from its folder Old/), but a build step "
                                   "added it. Change the step or the rule."))
        << testing::PrintToString(progress.errors);
    EXPECT_FALSE(fs::exists(Output / "Assets"));
}

TEST_P(ShipRulesExport, ANeverEngineDefaultFailsTheExport)
{
    // The default UI font is a project asset in this fixture. With no editor mount, the export
    // takes the UI control assets from the project too.
    FolderRules.emplace_back("Fonts", "never");
    WriteFile(Assets / "UI/controls/Button.css", ".button { width: 1px; }\n");
    FolderRules.emplace_back("UI/controls", "never");
    Start();
    BuildPipeline pipeline(nullptr);
    BuildProgress progress;
    EXPECT_FALSE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }));
    EXPECT_TRUE(HasError(progress, "Fonts/Roboto-Regular.ttf is set to Never ship (from its folder Fonts/), but every "
                                   "game ships it as an engine default (the render pipeline, the runtime humanoid "
                                   "profile, the default UI font or the UI control assets). Change the rule."))
        << testing::PrintToString(progress.errors);
    EXPECT_TRUE(HasError(progress, "UI/controls/Button.css is set to Never ship (from its folder UI/controls/), but every "
                                   "game ships it as an engine default (the render pipeline, the runtime humanoid "
                                   "profile, the default UI font or the UI control assets). Change the rule."))
        << testing::PrintToString(progress.errors);
    EXPECT_FALSE(fs::exists(Output / "Assets"));
}

TEST_P(ShipRulesExport, AShippedModelThatDoesNotLoadFailsTheExport)
{
    // The engine's own default leaves LOD generation off, so without this the cook never opens the model.
    struct LodGenerationOn
    {
        LODImportSettings Previous = GetLODImportSettings();
        LodGenerationOn()
        {
            LODImportSettings on = Previous;
            on.AutoGenerateOnImport = true;
            SetLODImportSettings(on);
        }
        ~LodGenerationOn() { SetLODImportSettings(Previous); }
    } lodGenerationOn;
    WriteFile(Assets / "Models/Broken.glb", "not a glTF binary");
    WriteFile(Assets / "Scenes/Main.scene", "[scene name=\"Main\" version=1]\n"
                                            "\n"
                                            "[entity id=\"e_1\"]\n"
                                            "MeshRenderer.meshAsset = [path=\"Models/Broken.glb\"]\n");
    Start();
    BuildPipeline pipeline(nullptr);
    BuildProgress progress;
    EXPECT_FALSE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }))
        << testing::PrintToString(progress.warnings);
    // The loader's reason sits between the two parts; its cgltf result name is the parser's.
    const std::string head = "Models/Broken.glb does not load, so the export cannot cook its LODs: it does not parse "
                             "(cgltf_parse: ";
    const std::string tail = "); re-export it as glTF 2.0. Scenes/Main.scene uses it. Fix or replace the file, or remove "
                             "the reference.";
    EXPECT_TRUE(std::ranges::any_of(progress.errors, [&](const std::string& error) {
        return error.starts_with(head) && error.ends_with(tail);
    })) << testing::PrintToString(progress.errors) << '\n' << testing::PrintToString(progress.warnings);
}

// The record reader keeps one record for each entity and for each override address of a prefab instance,
// whatever the order of their lines, reads each reference form and each submesh selector, and drops a record
// that names neither a model nor a material.
TEST(SceneMeshRendererRecords, EachEntityAndOverrideAddressIsOneRecordWithItsReferencesAndSelector)
{
    constexpr std::string_view kGuid = "11111111-2222-3333-4444-555555555555";
    constexpr std::string_view kMaterialGuid = "66666666-7777-8888-9999-aaaaaaaaaaaa";
    const std::string body = "[resource id=\"m_1\" type=\"Model\" path=\"models/a.gltf\" guid=\"" +
                             std::string(kGuid) + "\"]\n"
                             "[RESOURCE type=Model ID=m_2 path=models/c.gltf]\n"
                             "[scene name=\"S\"]\n"
                             "[entity id=\"e_1\"]\n"
                             "MeshRenderer.meshAsset = #m_1\n"
                             "MeshRenderer.meshId = 2\n"
                             "MeshRenderer.material = [path=\"materials/a.material\" guid=\"" +
                             std::string(kMaterialGuid) + "\"]\n[entity id=\"e_2\"]\n"
                             "MeshRenderer.meshId = 1\n"
                             "[entity id=\"e_3\"]\n"
                             "MeshRenderer.meshPrimitive = Cube\n"
                             "MeshRenderer.material = " + std::string(kMaterialGuid) +
                             "\n[prefab id=\"p_1\" source=\"b.prefab\"]\n"
                             "child_a/MeshRenderer.material = materials\\b.material\n"
                             "child_b/MeshRenderer.meshAsset = models/b.gltf\n"
                             "child_b/MeshRenderer.meshName = \"Hull\"\n"
                             "child_a/MeshRenderer.meshNameHash = 1234\n"
                             "[entity id=\"e_4\"]\nMeshRenderer.meshAsset = #m_2\n";
    const std::vector<SceneAssetParser::MeshRendererRecord> records = SceneAssetParser::ReadMeshRendererRecords(body);
    ASSERT_EQ(records.size(), 5u);
    EXPECT_EQ(records[0].Model.Guid, kGuid);
    EXPECT_EQ(records[0].Model.Path, "models/a.gltf");
    EXPECT_EQ(records[0].MeshId, 2u);
    EXPECT_EQ(records[0].Material.Guid, kMaterialGuid);
    EXPECT_EQ(records[0].Material.Path, "materials/a.material");
    EXPECT_EQ(records[1].Primitive, "Cube");
    EXPECT_EQ(records[1].Material.Guid, kMaterialGuid);
    EXPECT_TRUE(records[1].Material.Path.empty());
    EXPECT_EQ(records[2].Material.Path, "materials/b.material");
    EXPECT_EQ(records[2].MeshNameHash, 1234u);
    EXPECT_TRUE(records[2].Model.Path.empty());
    EXPECT_EQ(records[3].Model.Path, "models/b.gltf");
    EXPECT_EQ(records[3].MeshName, "Hull");
    EXPECT_TRUE(records[3].Material.Path.empty());
    EXPECT_EQ(records[4].Model.Path, "models/c.gltf");
    EXPECT_TRUE(records[4].Model.Guid.empty());
}

// A scene that repeats a [resource] id is malformed: a `#id` then names the first header with that id.
TEST(SceneMeshRendererRecords, ARepeatedResourceIdNamesItsFirstHeader)
{
    const std::string body = "[resource id=\"m_1\" type=\"Model\" path=\"models/a.gltf\"]\n"
                             "[resource id=\"m_1\" type=\"Model\" path=\"models/b.gltf\"]\n"
                             "[scene name=\"S\"]\n[entity id=\"e_1\"]\nMeshRenderer.meshAsset = #m_1\n";
    const std::vector<SceneAssetParser::MeshRendererRecord> records = SceneAssetParser::ReadMeshRendererRecords(body);
    ASSERT_EQ(records.size(), 1u);
    EXPECT_EQ(records[0].Model.Path, "models/a.gltf");
}

INSTANTIATE_TEST_SUITE_P(TemplateRoutes, ShipRulesExport, testing::Values("Linux", "Steam"));

#if !defined(_WIN32)
namespace
{

// A game name or an output folder holds a command that writes the user and the working folder of the shell
// that runs it to a mark file; the command comes from the environment because no '/' or '>' passes the game
// name's folder sanitizer.
class UserChosenNames : public ShipRulesExport
{
protected:
    void SetUp() override
    {
        ShipRulesExport::SetUp();
        // The SDK's Player.app template that a Mac bundle export copies.
        const fs::path contents = Sdk / "templates/Player.app/Contents";
        WriteFile(contents / "Info.plist",
                  "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
                  "<key>CFBundleExecutable</key><string>Player</string>"
                  "<key>CFBundleIdentifier</key><string>com.gameengine.player</string>"
                  "<key>CFBundlePackageType</key><string>APPL</string></dict></plist>\n");
        fs::create_directories(contents / "MacOS");
        fs::copy_file("/usr/bin/true", contents / "MacOS/Player");
    }
    // Exports with these names and expects that no shell ran the command and that the assets shipped.
    void ExportAndExpectNoCommandRan(const std::string& gameName, const fs::path& outputDirectory)
    {
        Start();
        BuildSettings settings = Settings();
        settings.playerConfig.gameName = gameName;
        settings.outputDirectory = outputDirectory;
        const bool macBundle = settings.platformName == "Mac";
        if (macBundle)
        {
            settings.prebuiltPlayerDirectory.clear();
            settings.editorSDKPath = Sdk;
        }
        BuildPipeline pipeline(nullptr);
        BuildProgress progress;
        ASSERT_TRUE(pipeline.Execute(settings, [&progress](const BuildProgress& current) { progress = current; }))
            << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);

        std::ifstream mark(Mark);
        EXPECT_FALSE(mark.is_open()) << "a shell ran " << kCommand << " as the user and in the folder: "
                                     << std::string(std::istreambuf_iterator<char>(mark), {});
        const fs::path shipped = macBundle ? outputDirectory / (gameName + ".app") / "Contents/Resources/Assets"
                                           : outputDirectory / "Assets";
        EXPECT_TRUE(fs::is_directory(shipped)) << shipped;
        EXPECT_FALSE(CookFailedBeforeItsRecord(progress))
            << testing::PrintToString(progress.warnings);
    }
    static constexpr std::string_view kCommand = "$(eval ${GE_EXPORT_COMMAND})";
    const fs::path Mark = Temporary.Path() / "a-shell-ran-the-command";
    const Testing::ScopedEnvVar CommandVariable{"GE_EXPORT_COMMAND", "id -un >> '" + PathToUtf8(Mark) + "'; pwd >> '" +
                                                                         PathToUtf8(Mark) + "'"};
    const fs::path Sdk = Temporary.Path() / "SDK";
};

} // namespace

// The Mac target puts the game name in its bundle folder and so in the cook's paths; the Linux target does not.
TEST_P(UserChosenNames, NoShellRunsTheCommandThatAGameNameHolds)
{
    ExportAndExpectNoCommandRan("Probe" + std::string(kCommand), Temporary.Path() / "Export");
}

// Every target puts the output folder in the cook's paths.
TEST_P(UserChosenNames, NoShellRunsTheCommandThatAnOutputFolderHolds)
{
    ExportAndExpectNoCommandRan("Probe", Temporary.Path() / ("Export " + std::string(kCommand)));
}

#if defined(__APPLE__)
INSTANTIATE_TEST_SUITE_P(Targets, UserChosenNames, testing::Values("Linux", "Mac"));
#else
INSTANTIATE_TEST_SUITE_P(Targets, UserChosenNames, testing::Values("Linux"));
#endif
#endif

namespace
{
// The placeholders in the forms the Player's template uses them, then each value as CMake reads it back: a list as
// the template expands it, unquoted, so a path that splits prints as two items.
constexpr std::string_view kListsReadBack = R"cmake(cmake_minimum_required(VERSION 3.25)
set(PROJECT_NAME_FOR_FILES "@GE_FILE_SAFE_GAME_NAME@")
set(GAME_NAME "@GE_GAME_NAME@")
set(BUNDLE_ID "com.gameengine.@GE_GAME_NAME@")
set(SDK_DIR "@GE_SDK_CMAKE_DIR@")
set(PLAYER_SOURCES
@GE_DISCOVERED_SOURCES@
)
set(PLAYER_INCLUDE_DIRS
@GE_USER_INCLUDE_DIRS@
)
function(PrintItems tag)
    math(EXPR last "${ARGC} - 1")
    foreach(index RANGE 1 ${last})
        message("${tag}=<${ARGV${index}}>")
    endforeach()
endfunction()
message("project=<${PROJECT_NAME_FOR_FILES}>")
message("name=<${GAME_NAME}>")
message("bundle=<${BUNDLE_ID}>")
message("sdk=<${SDK_DIR}>")
PrintItems(source ${PLAYER_SOURCES})
PrintItems(include ${PLAYER_INCLUDE_DIRS})
)cmake";

// Runs `text` as a CMake script in a temporary folder; the output has no carriage returns.
ShellProcessResult RunCMakeScript(const fs::path& cmake, const std::string& text)
{
    const fs::path folder = TestUtils::MakeUniqueTempDirectory("generated_player_lists");
    TestUtils::ScopedTempDir temporary{folder};
    const fs::path script = folder / "ReadBack.cmake";
    std::ofstream(script, std::ios::binary) << text;
    ShellProcessResult result = RunProcessCaptured(cmake.string(), {"-P", script.string()});
    std::erase(result.output, '\r');
    return result;
}
} // namespace

// Each path and the game name reach the Player's lists as one argument that CMake reads back as written: a quote,
// a backslash in the name, the variable forms, brackets that pair by count and the text of a placeholder stay text.
TEST(GeneratedPlayerLists, CMakeReadsEachPathAndTheGameNameBackAsWritten)
{
    const fs::path cmake = GE_TEST_CMAKE_COMMAND;
    if (!fs::is_regular_file(cmake))
        GTEST_SKIP() << "no cmake at '" << cmake.string() << "' to read the lists back";

    std::string gameName = "Tower ${HOME} @GE_SDK_CMAKE_DIR@";
    std::string projectName = gameName;
    std::vector<std::string> sources = {"/project/${HOME}/Header.h", "/project/$ENV{HOME}/Unit.cpp",
                                        "/project/$CACHE{HOME}/Unit.cpp", "/project/@GE_GAME_NAME@/Named.h",
                                        "/project/k[x]/Bracketed.h", "/project/x]y[z/Reversed.h"};
#if !defined(_WIN32)
    gameName += " \"q\" back\\slash";
    projectName += " _q_ back_slash";
    sources.push_back("/project/Tower \"q\" x/a b.cpp");
#endif
    const std::string sdkCMakeDir = "/sdk/$ENV{HOME}/cmake";

    const PlayerCMakeListsGenerationResult lists = GeneratePlayerCMakeLists(
        kListsReadBack, gameName, sdkCMakeDir, std::vector<fs::path>(sources.begin(), sources.end()), "");
    ASSERT_EQ(lists.Error, "");
    const std::string& text = lists.Text;
    const ShellProcessResult result = RunCMakeScript(cmake, text);
    ASSERT_EQ(result.exitCode, 0) << result.output;

    std::string expected = "project=<" + projectName + ">\nname=<" + gameName + ">\nbundle=<com.gameengine." + gameName + ">\nsdk=<" + sdkCMakeDir +
                           ">\n";
    std::vector<std::string> folders;
    for (const std::string& source : sources)
    {
        expected += "source=<" + source + ">\n";
        if (source.ends_with(".h"))
            folders.push_back(source.substr(0, source.rfind('/')));
    }
    for (const std::string& header : folders)
        expected += "include=<" + header + ">\n";
    EXPECT_EQ(result.output, expected) << text;
}

// The Visual Studio generator names the solution file after project(), so project() takes the game name without the
// characters a file name cannot hold; the bundle name and the bundle identifier keep the game name as typed.
TEST(GeneratedPlayerLists, ProjectTakesAFileSafeNameAndTheBundleTheNameAsTyped)
{
    const fs::path cmake = GE_TEST_CMAKE_COMMAND;
    if (!fs::is_regular_file(cmake))
        GTEST_SKIP() << "no cmake at '" << cmake.string() << "' to read the lists back";

    const std::string gameName = "Tower \"q\" back\\slash a/b ${HOME}";
    const PlayerCMakeListsGenerationResult lists =
        GeneratePlayerCMakeLists(kListsReadBack, gameName, "/sdk", {fs::path("/project/Unit.h")}, "");
    ASSERT_EQ(lists.Error, "");
    const ShellProcessResult result = RunCMakeScript(cmake, lists.Text);
    ASSERT_EQ(result.exitCode, 0) << result.output;

    EXPECT_EQ(result.output, "project=<Tower _q_ back_slash a_b ${HOME}>\nname=<" + gameName +
                                 ">\nbundle=<com.gameengine." + gameName +
                                 ">\nsdk=</sdk>\nsource=</project/Unit.h>\ninclude=</project>\n")
        << lists.Text;
}

// The Player's own template: project() takes the file-safe name, the bundle name and identifier the name as typed.
TEST(GeneratedPlayerLists, ThePlayerTemplateGivesProjectTheFileSafeName)
{
    std::ifstream file(fs::path(GE_REPO_SOURCE_DIR) / "Apps/Player/GeneratedCMakeLists.txt.in", std::ios::binary);
    ASSERT_TRUE(file.is_open());
    const std::string templateText{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    const std::string text = GeneratePlayerCMakeLists(templateText, "Tower \"q\" back\\slash a/b", "/sdk", {}, "").Text;
    EXPECT_NE(text.find(R"(project("Tower _q_ back_slash a_b" LANGUAGES CXX))"), std::string::npos) << text;
    EXPECT_NE(text.find(R"(IDENTIFIER "com.gameengine.Tower \"q\" back\\slash a/b")"), std::string::npos) << text;
    EXPECT_NE(text.find(R"(BUNDLE_NAME "Tower \"q\" back\\slash a/b")"), std::string::npos) << text;
}

namespace
{
struct RefusedSource
{
    const char* Name;
    const char* Path;
    const char* Character;
};

class GeneratedPlayerListsRefusal : public testing::TestWithParam<RefusedSource>
{
};
} // namespace

// A path that an item of a target's list cannot carry as written is refused: the line names the path, the
// character and the fix.
TEST_P(GeneratedPlayerListsRefusal, NamesThePathTheCharacterAndTheFix)
{
    const RefusedSource& refused = GetParam();
    const PlayerCMakeListsGenerationResult lists =
        GeneratePlayerCMakeLists("@GE_DISCOVERED_SOURCES@", "Game", "/sdk/cmake", {fs::path(refused.Path)}, "");
    EXPECT_EQ(lists.Text, "");
    EXPECT_NE(lists.Error.find(std::string("source '") + refused.Path + "'"), std::string::npos) << lists.Error;
    EXPECT_NE(lists.Error.find(std::string("'") + refused.Character + "' in a path"), std::string::npos)
        << lists.Error;
    EXPECT_NE(lists.Error.find("Rename the file or folder"), std::string::npos) << lists.Error;
}

const RefusedSource kRefusedSources[] = {
#if !defined(_WIN32)
    {"Backslash", "/project/a\\b/Unit.cpp", "\\"},
#endif
    {"Semicolon", "/project/a;b/Unit.cpp", ";"},
    {"GeneratorExpression", "/project/a$<1:b>/Unit.cpp", "$<"},
    {"OpenBracket", "/project/a[b/Unit.cpp", "["},
    {"CloseBracket", "/project/a]b/Unit.cpp", "]"},
    {"OpenBracketInAHeaderFolder", "/project/a[b/c]d.h", "["},
};

INSTANTIATE_TEST_SUITE_P(Characters, GeneratedPlayerListsRefusal, testing::ValuesIn(kRefusedSources),
                         [](const testing::TestParamInfo<RefusedSource>& info) { return std::string(info.param.Name); });

#if defined(_WIN32)
// A Windows name can hold half of a UTF-16 surrogate pair, which has no UTF-8 form: the export refuses the path by
// name instead of writing another path into the lists.
TEST(GeneratedPlayerLists, RefusesAPathWithNoExactUtf8Form)
{
    constexpr wchar_t kFirstHighSurrogate = 0xD800;
    std::wstring name = L"C:/project/a";
    name += kFirstHighSurrogate;
    name += L"/Unit.cpp";
    const fs::path source(name);
    const PlayerCMakeListsGenerationResult lists =
        GeneratePlayerCMakeLists("@GE_DISCOVERED_SOURCES@", "Game", "C:/sdk/cmake", {source}, "");
    EXPECT_EQ(lists.Text, "");
    EXPECT_NE(lists.Error.find("source '" + PathToUtf8(source) + "'"), std::string::npos) << lists.Error;
    EXPECT_NE(lists.Error.find("which has no UTF-8 form. Rename the file or folder."), std::string::npos)
        << lists.Error;
}
#endif
