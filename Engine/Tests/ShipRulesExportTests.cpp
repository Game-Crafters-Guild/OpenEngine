// Ship rules on the export routes that run BuildPipeline::Execute: the Linux and Steam Deck
// runtime-template routes, which run on any host. An Always folder ships what nothing uses, a
// Never asset that a shipped asset uses fails the export before any copy, and so does a Never
// asset that a build step adds. A shipped model that does not load fails the export at its LOD cook.
// The material cook takes most of an export. A test that checks nothing of it uses ExportWithoutMaterialCook,
// and the tests that read only what the cook was given share the exports of FindSharedExport.

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AuthoredLodImport.h"
#include "Assets/MeshLODGenerator.h"
#include "Assets/MeshLODGeometry.h"
#include "Assets/ModelAsset.h"
#include "Assets/Packages/PackageMounts.h"
#include "Assets/Packages/PackageResolver.h"
#include "Assets/Parsers/SceneAssetParser.h"
#include "Assets/RecordedMeshBounds.h"
#include "Assets/RuntimeAssetMetadata.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "Engine/Build/AppIconGenerator.h"
#include "Engine/Build/AssetCollector.h"
#include "Engine/Build/BuildPipeline.h"
#include "Engine/Build/MaterialVariantCookTool.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "ExportWithoutCookedPrograms.h"
#include "ExportWithoutMaterialCook.h"
#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentSources.h"
#include "GltfTestFiles.h"
#include "PackedExportChecks.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Materials/MaterialAlphaMode.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"
#include "Rendering/ShaderCache/ShaderCacheArchive.h"
#include "Scene/SceneValue.h"
#include "ScopedGameModule.h"
#include "ShipRulesProject.h"
#include "ShippedMeshLayoutPairs.h"
#include "ShippedScriptSources.h"
#include "TestEnvVar.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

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

using TestUtils::ShipRulesProject;
using TestUtils::WriteFile;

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

// The graph of the shared exports, and the scene that reaches each of its effects.
constexpr const char* kProbeGraph = "Pipelines/Probe.rendergraph";
constexpr const char* kEffectsScene = "Scenes/Effects.scene";

void WriteProbeGraph(const fs::path& assets)
{
    WriteFile(assets / kProbeGraph, R"({"schemaVersion": 2, "passes": [
        {"id": "Fog", "type": "HeightFogParamsUpload"},
        {"id": "Ocean", "type": "OceanRender"},
        {"id": "World", "type": "WorldRender", "keywords": ["ForwardPlus", "IBL"]}]})");
}

// The files that hand the material cook the mesh layouts and the world passes of a project's export.
fs::path MeshLayoutsFile(const ShipRulesProject& project) { return project.Project / ".Build/mesh-layouts.txt"; }
fs::path WorldPassReachFile(const ShipRulesProject& project) { return project.Project / ".Build/world-pass-reach.txt"; }

// The shared export that writes both files. Its prefab draws a vertex-colored model with the model's own (imported)
// material and with a project material; a material in an Always folder can draw on any shipped mesh. Its scene reaches
// the effects of its graph.
void WriteTheProjectThatReachesTheEffects(ShipRulesProject& project)
{
    const fs::path& assets = project.Assets;
    WriteColoredModel(assets);
    WriteFile(assets / "materials/paint.material", kOpaqueMaterial);
    WriteFile(assets / "Data/any.material", kOpaqueMaterial);
    WriteFile(assets / "Data/painted.prefab", "[prefab name=\"Painted\" version=1]\n\n"
                                              "[entity id=\"e_1\"]\n"
                                              "MeshRenderer.meshAsset = [path=\"models/colored.gltf\"]\n"
                                              "MeshRenderer.material = [path=\"materials/paint.material\"]\n"
                                              "[entity id=\"e_2\"]\n"
                                              "MeshRenderer.meshAsset = [path=\"models/colored.gltf\"]\n"
                                              "[entity id=\"e_3\"]\n"
                                              "MeshRenderer.meshPrimitive = Cube\n"
                                              "MeshRenderer.material = [path=\"materials/primitive.material\"]\n");
    // A primitive draws a layout the cook warms, so its own material takes no pair.
    WriteFile(assets / "materials/primitive.material", kOpaqueMaterial);
    // An older export's imported material sets.
    WriteFile(project.Project / ".Build/imported-materials/engine-default-pbr-1.material", kOpaqueMaterial);
    WriteProbeGraph(assets);
    WriteFile(assets / kEffectsScene, "[scene name=\"Effects\" version=1]\n\n[entity id=\"e_1\"]\n"
                                      "HeightFogEffect.enabled = true\n"
                                      "ScreenSpaceReflectionsEffect.enabled = true\n"
                                      "OceanSurface.PlanarReflections = true\n");
}

// The shared export that cannot write its mesh layouts file, because a folder is in its place, and that ships a model
// that does not load. Its scene reaches no effect of its graph, and an older export left a file of world passes that
// reach them all.
void WriteTheProjectThatReachesNoEffect(ShipRulesProject& project)
{
    const fs::path& assets = project.Assets;
    WriteColoredModel(assets);
    WriteFile(assets / "materials/paint.material", kOpaqueMaterial);
    WriteFile(assets / "Data/painted.prefab", "[prefab name=\"Painted\" version=1]\n\n[entity id=\"e_1\"]\n"
                                              "MeshRenderer.meshAsset = [path=\"models/colored.gltf\"]\n"
                                              "MeshRenderer.material = [path=\"materials/paint.material\"]\n");
    WriteFile(assets / "Data/Broken.glb", "not a glTF binary");
    WriteFile(MeshLayoutsFile(project) / "blocker.txt", "a folder where the pairs file goes");
    WriteProbeGraph(assets);
    Rendering::WorldPassViewReach everyEffect;
    everyEffect.PassKeywords = Rendering::MaterialKeyword::ForwardPlus | Rendering::MaterialKeyword::IBL;
    everyEffect.HeightFog = everyEffect.Reflections = everyEffect.PlanarReflectionPass = true;
    std::string error;
    ASSERT_TRUE(WriteWorldPassViewReach(WorldPassReachFile(project), {everyEffect}, error)) << error;
}

// A finished export that several tests read. Its project's files stay, without the game and the cook's cache.
struct SharedExport
{
    explicit SharedExport(const char* platform) : Files(platform) {}
    // Writes one of the two projects above and exports it. Sets Failure when the export fails.
    void Run(bool reachesEffects)
    {
        if (reachesEffects)
            WriteTheProjectThatReachesTheEffects(Files);
        else
            WriteTheProjectThatReachesNoEffect(Files);
        Files.Start();
        if (testing::Test::HasFatalFailure())
        {
            Failure = "its project did not start";
            Files.Close();
            return;
        }
        BuildSettings settings = Files.Settings();
        settings.renderPipelinePath = kProbeGraph;
        if (reachesEffects)
            settings.scenes = {kEffectsScene};
        TestUtils::ExportWithoutCookedPrograms pipeline;
        if (!pipeline.Execute(settings, [this](const BuildProgress& current) { Progress = current; }))
            Failure = Progress.statusMessage + '\n' + testing::PrintToString(Progress.errors) + '\n' +
                      testing::PrintToString(Progress.warnings);
        Record = ReadMaterialCookRecord(Files.CookCache);
        if (Failure.empty() && !Record)
            Failure = "the material cook left no record\n" + testing::PrintToString(Progress.warnings);
        Files.Close();
        std::error_code ec;
        fs::remove_all(Files.Output, ec);
        fs::remove_all(Files.CookCache, ec);
    }

    ShipRulesProject Files;
    BuildProgress Progress;
    // The record of the export's cook. It has a value when Failure is empty.
    std::optional<MaterialCookRecord> Record;
    // Why the export failed. Empty when it succeeded.
    std::string Failure;
    // The test that made the export, and that fails when the export failed.
    std::string MadeBy;
};

// Turns LOD generation on for every model while it lives. The engine's own default leaves it off.
struct ScopedLodGeneration
{
    LODImportSettings Previous = GetLODImportSettings();
    ScopedLodGeneration()
    {
        LODImportSettings on = Previous;
        on.AutoGenerateOnImport = true;
        SetLODImportSettings(on);
    }
    ~ScopedLodGeneration() { SetLODImportSettings(Previous); }
};

// A binary glTF model with one mesh for each name. Every mesh is the same flat square of `quads` x `quads` cells.
void WriteGridModel(const fs::path& path, std::uint32_t quads, std::initializer_list<std::string_view> meshNames)
{
    std::string bytes;
    for (std::uint32_t z = 0; z <= quads; ++z)
        for (std::uint32_t x = 0; x <= quads; ++x)
            TestFiles::AppendVector3Bytes(bytes, {static_cast<float>(x), 0.0f, static_cast<float>(z)});
    const std::size_t positionBytes = bytes.size();
    for (std::uint32_t z = 0; z < quads; ++z)
        for (std::uint32_t x = 0; x < quads; ++x)
        {
            const std::uint32_t corner = z * (quads + 1) + x;
            const std::uint32_t next = corner + quads + 1;
            for (const std::uint32_t index : {corner, next, corner + 1, corner + 1, next, next + 1})
                TestFiles::AppendUint32(bytes, index);
        }

    std::string nodes, nodeIndices, meshes;
    for (std::size_t mesh = 0; mesh < meshNames.size(); ++mesh)
    {
        const std::string_view separator = mesh == 0 ? "" : ", ";
        nodeIndices += std::format("{}{}", separator, mesh);
        nodes += std::format(R"({}{{"mesh": {}}})", separator, mesh);
        meshes += std::format(R"({}{{"name": "{}", "primitives": [{{"attributes": {{"POSITION": 0}}, "indices": 1}}]}})",
                              separator, meshNames.begin()[mesh]);
    }
    WriteFile(path, TestFiles::BinaryGltf(std::format(R"({{"asset": {{"version": "2.0"}},
  "scene": 0, "scenes": [{{"nodes": [{}]}}], "nodes": [{}], "meshes": [{}],
  "accessors": [
    {{"bufferView": 0, "componentType": 5126, "count": {}, "type": "VEC3", "min": [0, 0, 0], "max": [{}, 0, {}]}},
    {{"bufferView": 1, "componentType": 5125, "count": {}, "type": "SCALAR"}}
  ],
  "bufferViews": [{{"buffer": 0, "byteOffset": 0, "byteLength": {}}}, {{"buffer": 0, "byteOffset": {}, "byteLength": {}}}],
  "buffers": [{{"byteLength": {}}}]
}})", nodeIndices, nodes, meshes, (quads + 1) * (quads + 1), quads, quads, quads * quads * 6, positionBytes,
        positionBytes, bytes.size() - positionBytes, bytes.size()), bytes));
}

// The target name is the parameter: both routes share step 6, and the test guards that.
class ShipRulesExport : public testing::TestWithParam<const char*>, protected ShipRulesProject
{
protected:
    ShipRulesExport() : ShipRulesProject(GetParam()) {}
    void TearDown() override { Close(); }
    static void TearDownTestSuite() { s_SharedExports.clear(); }

    // The finished export of WriteTheProjectThatReachesTheEffects or of WriteTheProjectThatReachesNoEffect for this
    // target. The first test that asks for it makes it. Null when the export failed: that first test then fails with
    // the reason, and each later one is skipped and names it, so one fault of the export is one failure.
    static const SharedExport* FindSharedExport(bool reachesEffects)
    {
        std::unique_ptr<SharedExport>& shared = s_SharedExports[{GetParam(), reachesEffects}];
        if (!shared)
        {
            shared = std::make_unique<SharedExport>(GetParam());
            shared->MadeBy = testing::UnitTest::GetInstance()->current_test_info()->name();
            shared->Run(reachesEffects);
            if (!shared->Failure.empty())
                ADD_FAILURE() << "the shared export failed: " << shared->Failure;
        }
        else if (!shared->Failure.empty())
            SkipForTheFailureOf(shared->MadeBy);
        return shared->Failure.empty() ? shared.get() : nullptr;
    }
    // An embedded package whose Hud component loads its UI/ folder, with `text` at UI/`file`; the main scene uses Hud.
    void WriteHudPackage(const std::string& file, std::string_view text)
    {
        WriteFile(Project / "Packages/hud-pack/package.json",
                  R"({ "name": "hud-pack", "version": "1.0.0", "runtimeAssets": { "Hud": ["UI/"] } })");
        WriteFile(Project / "Packages/hud-pack/Assets/UI" / file, text);
        WriteFile(Project / "Packages/manifest.json", R"({ "dependencies": { "hud-pack": "embedded" } })");
        WriteFile(Assets / "Scenes/Main.scene", "[scene name=\"Main\" version=1]\n\n[entity id=\"e1\"]\nHud.seed = 7\n");
    }
    // Mounts the project's packages as the editor does when it opens the project.
    void MountPackages()
    {
        const PackageResolution resolution = PackageResolver::Resolve(Project);
        ASSERT_TRUE(resolution.Errors.empty()) << resolution.Errors[0];
        ASSERT_EQ(MountResolvedPackages(Engine->GetAssetManager(), resolution, Project / ".Cache/AssetDatabase").size(),
                  1u);
        Engine->GetAssetManager().WaitForStartupScan("hud-pack");
    }
    // The export's Content.gepak; a failed open fails the test.
    std::optional<FileSystem::ContentArchive> OpenContentArchive() const
    {
        std::string error;
        std::optional<FileSystem::ContentArchive> archive =
            FileSystem::ContentArchive::Open(Output / FileSystem::kContentArchiveFileName, error);
        EXPECT_TRUE(archive.has_value()) << error;
        return archive;
    }
    static bool HasError(const BuildProgress& progress, const std::string& sentence)
    {
        return std::find(progress.errors.begin(), progress.errors.end(), sentence) != progress.errors.end();
    }
    // The export's warning of a failed cook: a program did not compile, or a cooked variant did not resolve without
    // the compiler. Empty when the cook passed.
    static std::string FailedCookWarning(const BuildProgress& progress)
    {
        const auto failed = std::ranges::find_if(progress.warnings, [](const std::string& warning) {
            return warning.starts_with("MaterialVariantCook failed");
        });
        return failed == progress.warnings.end() ? std::string() : *failed;
    }
    // True when the cook exited before it wrote its record, for example on an input folder that does not exist.
    static bool CookFailedBeforeItsRecord(const BuildProgress& progress)
    {
        return FailedCookWarning(progress).find("before it wrote its record") != std::string::npos;
    }

private:
    static void SkipForTheFailureOf(const std::string& test)
    {
        GTEST_SKIP() << "the shared export failed; " << test << " gives the reason";
    }
    // By target, then by whether the project reaches the effects.
    static inline std::map<std::pair<std::string, bool>, std::unique_ptr<SharedExport>> s_SharedExports;
};

} // namespace

// No other test of this file proves that an export packs its cooked programs.
TEST_P(ShipRulesExport, AnAlwaysFolderShipsWhatNothingUses)
{
    // A project with no mesh writes no mesh layouts, and an earlier export's file goes.
    WriteFile(Project / ".Build/mesh-layouts.txt", "10007\tproject/old.material\n");
    Start();
    BuildPipeline pipeline(nullptr);
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
    EXPECT_TRUE(TestUtils::ShipsPackedOnly(Output, "Assets/Data/units.json", "{}"));
    EXPECT_TRUE(TestUtils::ShipsNowhere(Output, "Assets/Loose/notes.json"));
    EXPECT_TRUE(TestUtils::ShipsNowhere(Output, "Assets/Old/units.json"));
    EXPECT_FALSE(fs::exists(Project / ".Build/mesh-layouts.txt"));
    // The cook gets the pairs only from a file this export wrote.
    const std::optional<MaterialCookRecord> record = ReadMaterialCookRecord(CookCache);
    ASSERT_TRUE(record.has_value()) << testing::PrintToString(progress.warnings);
    EXPECT_TRUE(record->MeshLayouts.empty()) << record->MeshLayouts;
    // The cook verifies its variants only when every program compiled, so this also covers that check.
    EXPECT_EQ(FailedCookWarning(progress), "");
    EXPECT_EQ(record->Failures.size(), 0u);
    EXPECT_TRUE(TestUtils::PacksTheCookedPrograms(Output, CookCache));
    // The export's record names all that it wrote, so the next export may replace the folder.
    EXPECT_EQ(BuildPipeline::DescribeOutputFolderRefusal(Settings()), "");
}

// An export with the material cook turned off holds no cooked program. Its caller reads that in the warnings and in the
// last status line, so nobody takes it for a game to play.
TEST_P(ShipRulesExport, AnExportWithTheMaterialCookOffHoldsNoCookedProgramAndSaysSo)
{
    Start();
    TestUtils::ExportWithoutMaterialCook pipeline;
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
    EXPECT_FALSE(fs::exists(CookCache)) << "the material cook ran";
    const std::optional<FileSystem::ContentArchive> archive = OpenContentArchive();
    ASSERT_TRUE(archive.has_value());
    EXPECT_FALSE(archive->HasPathsUnder(Rendering::kShaderCacheEntryPrefix));
    const std::string sentence = "this export holds no cooked material programs";
    EXPECT_EQ(std::ranges::count_if(progress.warnings,
                                    [&sentence](const std::string& warning) {
                                        return warning.find(sentence) != std::string::npos;
                                    }),
              1)
        << testing::PrintToString(progress.warnings);
    EXPECT_NE(progress.statusMessage.find(sentence), std::string::npos) << progress.statusMessage;
}

// The shipped game.config holds what the project's settings say, not the session's live LOD import settings.
TEST_P(ShipRulesExport, TheGameConfigShipsTheProjectsSettingsNotTheSessionsLiveLodImport)
{
    WriteFile(ProjectSettingsFilePath(Project), R"({ "import.autoGenerateLODs": false, "window.width": 1280 })");
    const ScopedLodGeneration liveLodGeneration;
    Start();
    BuildSettings settings = Settings();
    settings.playerConfig = LoadProjectGameConfig(Project);
    TestUtils::ExportWithoutMaterialCook pipeline;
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
    const SharedExport* shared = FindSharedExport(true);
    if (!shared)
        return;

    std::string error;
    const fs::path file = MeshLayoutsFile(shared->Files);
    const std::vector<MeshLayoutPair> pairs = ReadMeshLayoutPairsFile(file, error);
    ASSERT_TRUE(error.empty()) << error << '\n' << testing::PrintToString(shared->Progress.warnings);
    constexpr auto kColored = Rendering::VertexAttributeFlags::StandardMesh | Rendering::VertexAttributeFlags::HasColor;
    const std::vector<MeshLayoutPair> expected = {{ImportedMeshMaterialName(MaterialAlphaMode::Opaque), kColored},
                                                  {"project/data/any.material", kColored},
                                                  {"project/materials/paint.material", kColored}};
    EXPECT_EQ(pairs, expected);

    // The cook names the pairs file it was given, so a written file that never reaches the cook fails.
    std::error_code ec;
    EXPECT_TRUE(fs::equivalent(shared->Record->MeshLayouts, file, ec)) << shared->Record->MeshLayouts;
    // A model whose materials use no lobe draws with the stand-ins: no set reaches the cook, and the old sets go.
    EXPECT_FALSE(fs::exists(shared->Files.Project / ".Build/imported-materials"));
    EXPECT_TRUE(shared->Record->ImportedMaterials.empty()) << shared->Record->ImportedMaterials;
}

// A prefab saved before a rename names the model and its own material by their earlier GUIDs, and the model's slot
// table names the material of its slot by one. The cook still gets the pair of each.
TEST_P(ShipRulesExport, TheExportWritesThePairsOfAssetsRenamedAfterTheirPrefabWasSaved)
{
    WriteColoredModel(Assets);
    WriteFile(Assets / "materials/lime.material", kOpaqueMaterial);
    WriteFile(Assets / "materials/oak.material", kOpaqueMaterial);
    const auto guidOf = [](const char* path) {
        return AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, path).ToString();
    };
    struct RenamedFile
    {
        const char* From;
        const char* To;
        const char* Type;
    };
    // The rows and the redirects that the renames left in the project's database.
    for (const RenamedFile& file : {RenamedFile{"models/car.gltf", "models/colored.gltf", "Model"},
                                    RenamedFile{"materials/paint.material", "materials/lime.material", "Material"},
                                    RenamedFile{"materials/bark.material", "materials/oak.material", "Material"}})
        DatabaseRows += "{\"guid\":\"" + guidOf(file.To) + "\",\"path\":\"" + file.To + "\",\"type\":\"" +
                        file.Type + "\",\"missing\":false}\n{\"redirect_from\":\"" + guidOf(file.From) +
                        "\",\"redirect_to\":\"" + guidOf(file.To) + "\"}\n";
    WriteFile(Assets / "Data/painted.prefab",
              "[prefab name=\"Painted\" version=1]\n\n[entity id=\"e_1\"]\n"
              "MeshRenderer.meshAsset = [guid=\"" + guidOf("models/car.gltf") + "\"]\n"
              "MeshRenderer.material = [guid=\"" + guidOf("materials/paint.material") + "\"]\n");
    Start();
    ASSERT_TRUE(Engine->GetAssetManager().GetRegistry().SetMetaValue(
        Assets / "models/colored.gltf", kModelMaterialSlotsMetaKey,
        "[(\"Imported\", 0, [guid=\"" + guidOf("materials/bark.material") + "\"])]"));
    TestUtils::ExportWithoutCookedPrograms pipeline;
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
    EXPECT_TRUE(TestUtils::ShipsPackedOnly(Output, "Assets/materials/oak.material", kOpaqueMaterial));

    std::string error;
    const std::vector<MeshLayoutPair> pairs = ReadMeshLayoutPairsFile(MeshLayoutsFile(*this), error);
    ASSERT_TRUE(error.empty()) << error << '\n' << testing::PrintToString(progress.warnings);
    constexpr auto kColored = Rendering::VertexAttributeFlags::StandardMesh | Rendering::VertexAttributeFlags::HasColor;
    const std::vector<MeshLayoutPair> expected = {{"project/materials/lime.material", kColored},
                                                  {"project/materials/oak.material", kColored}};
    EXPECT_EQ(pairs, expected);
}

// The game knows the size of a model before it reads the file: the export writes the box of each mesh into the
// manifest, from the file that it ships and not from the editor's cache.
TEST_P(ShipRulesExport, TheManifestHoldsTheBoxOfEachMeshOfAShippedModel)
{
    WriteColoredModel(Assets);
    WriteFile(Assets / "Data/colored.prefab", "[prefab name=\"Colored\" version=1]\n\n"
                                              "[entity id=\"e_1\"]\n"
                                              "MeshRenderer.meshAsset = [path=\"models/colored.gltf\"]\n");
    Start();
    const GUID model = Engine->GetAssetManager().GetRegistry().GetAssetGUID(Assets / "models/colored.gltf");
    TestUtils::ExportWithoutMaterialCook pipeline;
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);

    AssetManager playerAssets;
    ASSERT_TRUE(playerAssets.Initialize(Output / "Assets", nullptr, Temporary.Path() / "UserData/AssetDatabase.assetdb",
                                        Temporary.Path() / "UserData/.Cache/AssetDatabase"));
    std::string text;
    ASSERT_TRUE(playerAssets.GetRegistry().TryGetDerivedValue(model, kMeshBoundsDerivedKey, text))
        << testing::PrintToString(progress.warnings);
    const std::vector<RecordedMeshBounds> meshes = DecodeMeshBounds(text);
    ASSERT_EQ(meshes.size(), 1u);
    const Mathematics::AABB box = meshes.front().Box.ToAABB();
    EXPECT_EQ(box, (Mathematics::AABB{{-1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}})) << "the import mirrors X";
}

// The export writes one document for each set of its imported materials that a stand-in does not cook: two
// materials with the same lobe give one, another lobe gives another, and a material without a lobe gives none.
TEST(ImportedMaterialTargets, EachSetThatNoStandInCooksIsWrittenOnce)
{
    TestUtils::ScopedTempDir folder{TestUtils::MakeUniqueTempDirectory("imported_material_sets")};
    std::vector<MaterialDocument> documents(4, MaterialDocument::CreateDefaultPBR("Imported"));
    documents[0].properties["enableSheen"] = true;
    documents[1].properties["enableSheen"] = true;
    documents[1].properties["sheenRoughness"] = 0.8f;
    documents[2].properties["enableClearCoat"] = true;
    documents[3].alphaMode = MaterialAlphaMode::Mask;
    std::string error;
    const fs::path written = WriteImportedMaterialTargets(folder.Path() / "sets", documents, error);
    ASSERT_EQ(written, folder.Path() / "sets") << error;

    std::vector<std::string> names;
    for (const fs::directory_entry& entry : fs::directory_iterator(written))
        names.push_back(PathToUtf8(entry.path().filename()));
    std::ranges::sort(names);
    std::vector<std::string> expected = {ImportedMeshMaterialName(documents[0]) + ".material",
                                         ImportedMeshMaterialName(documents[2]) + ".material"};
    std::ranges::sort(expected);
    EXPECT_EQ(names, expected);
    EXPECT_NE(ImportedMeshMaterialName(documents[0]), ImportedMeshMaterialName(documents[2]));
    EXPECT_EQ(ImportedMeshMaterialName(documents[3]), ImportedMeshMaterialName(MaterialAlphaMode::Mask));

    // Materials that the stand-ins cook write no folder, and remove the old one.
    EXPECT_TRUE(WriteImportedMaterialTargets(written, std::span(&documents[3], 1), error).empty()) << error;
    EXPECT_FALSE(fs::exists(written));
}

// A file that the collection shipped and that is gone at the copy stops the export by name.
TEST_P(ShipRulesExport, AShippedFileThatDoesNotCopyStopsTheExportByName)
{
    Start();
    BuildPipeline pipeline(nullptr);
    BuildStep removeUnits;
    removeUnits.name = "RemoveUnits";
    removeUnits.phase = BuildStep::Phase::PreAssetCopy;
    removeUnits.execute = [this](BuildContext&) { return fs::remove(Assets / "Data/units.json"); };
    pipeline.RegisterStep(std::move(removeUnits));
    BuildProgress progress;
    EXPECT_FALSE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }));

    EXPECT_EQ(std::ranges::count_if(progress.errors,
                                    [](const std::string& error) {
                                        return error.starts_with("The export ships ") &&
                                               error.find("units.json, but the file is gone. Restore it, or remove "
                                                          "what uses it, then export again.") != std::string::npos;
                                    }),
              1)
        << testing::PrintToString(progress.errors);
}

// A script reload runs on the main thread while an export runs on its job. The step stands for a reload that has taken
// the tables of the script module away: the export still leaves out the components that were editor-only at its start.
TEST_P(ShipRulesExport, AScriptReloadDuringTheExportKeepsEditorOnlyComponentsOutOfTheGame)
{
    WriteFile(Assets / "Scenes/Main.scene", "[scene name=\"Main\" version=1]\n\n[entity id=\"lamp\"]\n"
                                            "Name.value = \"Lamp\"\nExportNote.Value = 3\n");
    Start();
    std::optional<TestUtils::ScopedGameModule> scripts(std::in_place);
    ECS::ComponentFieldRegistry::SetComponentEditorOnly(scripts->AddComponent("ShipRules::ExportNote").Id());
    TestUtils::ExportWithoutMaterialCook pipeline;
    BuildStep reload;
    reload.name = "ReloadScripts";
    reload.phase = BuildStep::Phase::PostAssetCopy;
    reload.execute = [&scripts](BuildContext&)
    {
        scripts.reset();
        return true;
    };
    pipeline.RegisterStep(std::move(reload));
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
    EXPECT_TRUE(TestUtils::ShipsPackedOnly(
        Output, "Assets/Scenes/Main.scene",
        "[scene name=\"Main\" version=1]\n\n[entity id=\"lamp\"]\nName.value = \"Lamp\"\n"));
}

// A shipped file that a PreAssetCopy step puts a folder in place of is there and does not copy: the export
// stops by its name.
TEST_P(ShipRulesExport, AShippedFileThatDoesNotCopyStopsTheExportWithTheCopyError)
{
    Start();
    BuildPipeline pipeline(nullptr);
    BuildStep replaceUnits;
    replaceUnits.name = "ReplaceUnitsWithAFolder";
    replaceUnits.phase = BuildStep::Phase::PreAssetCopy;
    replaceUnits.execute = [this](BuildContext&) {
        return fs::remove(Assets / "Data/units.json") && fs::create_directory(Assets / "Data/units.json");
    };
    pipeline.RegisterStep(std::move(replaceUnits));
    BuildProgress progress;
    EXPECT_FALSE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }));

    EXPECT_EQ(std::ranges::count_if(progress.errors,
                                    [](const std::string& error) {
                                        return error.starts_with("The export could not copy ") &&
                                               error.find("units.json to ") != std::string::npos &&
                                               error.ends_with(". Close the program that locks either file, then "
                                                               "export again.");
                                    }),
              1)
        << testing::PrintToString(progress.errors);
}

// An export that cannot write its pairs file warns with the file's path and hands the cook no file, so the cook
// never reads an older export's pairs.
TEST_P(ShipRulesExport, AnExportThatCannotWriteItsMeshLayoutsWarnsAndHandsTheCookNoFile)
{
    const SharedExport* shared = FindSharedExport(false);
    if (!shared)
        return;

    const std::vector<std::string>& warnings = shared->Progress.warnings;
    const std::string path = PathToUtf8(MeshLayoutsFile(shared->Files));
    EXPECT_EQ(std::ranges::count_if(warnings,
                                    [&path](const std::string& warning) {
                                        return warning.find("Could not write the mesh layouts") != std::string::npos &&
                                               warning.find(path) != std::string::npos;
                                    }),
              1)
        << testing::PrintToString(warnings);
    EXPECT_TRUE(shared->Record->MeshLayouts.empty()) << shared->Record->MeshLayouts;
}

// With LOD generation off, a shipped model that does not load is one warning of the mesh layout walk, and the export
// goes on.
TEST_P(ShipRulesExport, AShippedModelThatDoesNotLoadIsOneWarningOfTheMeshLayoutWalk)
{
    const SharedExport* shared = FindSharedExport(false);
    if (!shared)
        return;

    const std::vector<std::string>& warnings = shared->Progress.warnings;
    EXPECT_EQ(std::ranges::count_if(warnings,
                                    [](const std::string& warning) {
                                        return warning.starts_with("Mesh layout walk: failed to load ") &&
                                               warning.find("/Data/Broken.glb;") != std::string::npos;
                                    }),
              1)
        << testing::PrintToString(warnings);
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
    for (const bool reached : {true, false})
    {
        SCOPED_TRACE(reached ? "a scene that reaches the effects" : "a scene that reaches no effect");
        const SharedExport* shared = FindSharedExport(reached);
        if (!shared)
            return;
        const fs::path reachFile = WorldPassReachFile(shared->Files);
        const std::vector<std::string>& warnings = shared->Progress.warnings;

        std::ifstream in(reachFile, std::ios::binary);
        ASSERT_TRUE(in.is_open()) << reachFile << '\n' << testing::PrintToString(warnings);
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
        EXPECT_FALSE(CookFailedBeforeItsRecord(shared->Progress)) << testing::PrintToString(warnings);
        std::error_code ec;
        EXPECT_TRUE(fs::equivalent(shared->Record->WorldPassReach, reachFile, ec)) << shared->Record->WorldPassReach;
    }
}

// The export reads the world passes of a render graph in a folder named "Café": the build settings name the graph in
// UTF-8 text. This test is red only on a machine whose code page is not UTF-8.
TEST_P(ShipRulesExport, TheMaterialCookGetsTheWorldPassesOfAGraphInAFolderTheCodePageSpells)
{
    const std::string pipeline = "Caf\xC3\xA9/Probe.rendergraph";
    WriteFile(Assets / PathFromUtf8(pipeline),
              R"({"schemaVersion": 2, "passes": [{"id": "World", "type": "WorldRender", "keywords": ["ForwardPlus", "IBL"]}]})");
    Start();
    BuildSettings settings = Settings();
    settings.renderPipelinePath = pipeline;
    TestUtils::ExportWithoutCookedPrograms exporter;
    BuildProgress progress;
    ASSERT_TRUE(exporter.Execute(settings, [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);

    std::string error;
    const auto reaches = ReadWorldPassViewReachFile(WorldPassReachFile(*this), error);
    ASSERT_EQ(reaches.size(), 1u) << error << '\n' << testing::PrintToString(progress.warnings);
    EXPECT_EQ(reaches[0].PassKeywords, Rendering::MaterialKeyword::ForwardPlus | Rendering::MaterialKeyword::IBL);
}

TEST_P(ShipRulesExport, AnAssetAlwaysShipsUnreferencedAndAnAssetNeverStaysOutOfItsAlwaysFolder)
{
    Start();
    AssetRegistry& registry = Engine->GetAssetManager().GetRegistry();
    const std::string key(ShipRules::kAssetMetaKey);
    ASSERT_TRUE(registry.SetMetaValue(Assets / "Loose/notes.json", key, "always"));
    ASSERT_TRUE(registry.SetMetaValue(Assets / "Data/units.json", key, "never"));
    TestUtils::ExportWithoutMaterialCook pipeline;
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
    EXPECT_TRUE(TestUtils::ShipsPackedOnly(Output, "Assets/Loose/notes.json", "{}"));
    EXPECT_TRUE(TestUtils::ShipsNowhere(Output, "Assets/Data/units.json"));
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
                                   "uses it: Scenes/Main.scene -> Old/Wall.png. Remove the reference, or change the "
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

// An export replaces its whole output folder, so it refuses a folder that holds files that it did not write, before
// it makes its staging folder, and the files stay. An unknown configuration stops an export that passes the check
// right after it makes its staging folder, so no build of this test starts a tool.
TEST_P(ShipRulesExport, AnOutputFolderWithOtherFilesIsRefusedBeforeTheStagingFolderAndKeepsThem)
{
    WriteFile(Output / "notes.txt", "mine");
    WriteFile(Output / "Saves/slot1.sav", "mine");
    Start();
    BuildSettings settings = Settings();
    settings.buildConfiguration = "NotAConfiguration";
    BuildPipeline pipeline(nullptr);
    BuildProgress progress;
    EXPECT_FALSE(pipeline.Execute(settings, [&progress](const BuildProgress& current) { progress = current; }));
    ASSERT_EQ(progress.errors.size(), 1u) << testing::PrintToString(progress.errors);
    EXPECT_NE(progress.errors[0].find("holds files that no export wrote (Saves and notes.txt)"),
              std::string::npos)
        << progress.errors[0];
    EXPECT_FALSE(fs::exists(fs::path(Output).concat(".staging")));
    EXPECT_TRUE(fs::exists(Output / "notes.txt"));
    EXPECT_TRUE(fs::exists(Output / "Saves/slot1.sav"));
}

// The export checks its output folder again right before it replaces it. A file that a program writes into the
// folder while the export runs stops the export: the file stays, and the finished build stays in the staging folder.
TEST_P(ShipRulesExport, AFileThatAppearsInTheOutputFolderDuringTheExportStopsItAndStays)
{
    Start();
    TestUtils::ExportWithoutMaterialCook pipeline;
    BuildStep writeLate;
    writeLate.name = "write-late-file";
    writeLate.phase = BuildStep::Phase::PrePackage;
    const fs::path lateFile = Output / "late.txt";
    writeLate.execute = [lateFile](BuildContext&) {
        WriteFile(lateFile, "mine");
        return true;
    };
    pipeline.RegisterStep(std::move(writeLate));
    BuildProgress progress;
    EXPECT_FALSE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }));
    EXPECT_TRUE(fs::exists(lateFile));
    ASSERT_FALSE(progress.errors.empty());
    EXPECT_NE(progress.errors[0].find("(late.txt)"), std::string::npos) << progress.errors[0];
    EXPECT_TRUE(fs::exists(fs::path(Output).concat(".staging") / "game.config"));
}

// A build path that ends in a separator names the same folder: the export stages beside it, and the next export
// replaces it.
TEST_P(ShipRulesExport, AnOutputPathThatEndsInASeparatorIsStagedBesideTheFolderAndReplaced)
{
    Start();
#if defined(_WIN32)
    constexpr std::array<char, 2> kSeparators = {'/', '\\'};
#else
    constexpr std::array<char, 1> kSeparators = {'/'};
#endif
    for (const char separator : kSeparators)
    {
        SCOPED_TRACE(std::string("separator ") + separator);
        const fs::path folder = Temporary.Path() / (separator == '/' ? "slash out" : "backslash out");
        BuildSettings settings = Settings();
        settings.outputDirectory = folder;
        settings.outputDirectory += separator;
        for (int exportIndex = 0; exportIndex < 2; ++exportIndex)
        {
            TestUtils::ExportWithoutMaterialCook pipeline;
            BuildProgress progress;
            ASSERT_TRUE(pipeline.Execute(settings, [&progress](const BuildProgress& current) { progress = current; }))
                << "export " << exportIndex << ": " << testing::PrintToString(progress.errors);
        }
        EXPECT_TRUE(fs::exists(folder / "game.config"));
        EXPECT_TRUE(fs::exists(folder / "export-record.json"));
        EXPECT_FALSE(fs::exists(folder / ".staging"));
        EXPECT_FALSE(fs::exists(fs::path(folder).concat(".staging")));
    }
}

// The package step checks the export's own ship rules: a face under a Never rule leaves the family that a package's
// runtime sheet names, the other face ships, and the export does not fail.
TEST_P(ShipRulesExport, APackageSheetsFamilyShipsWithoutItsNeverFace)
{
    WriteHudPackage("Hud.css", ".score { font-family: GameSans; }\n");
    WriteFile(Assets / "Fonts/GameSans-Regular.ttf", "TTFDATA");
    WriteFile(Assets / "Old/GameSans-Bold.ttf", "TTFDATA");
    Start();
    MountPackages();
    TestUtils::ExportWithoutMaterialCook pipeline;
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);
    // Style sheets and fonts ship in Content.gepak, so the Never face must be in neither the packed file nor the disk.
    const std::optional<FileSystem::ContentArchive> packed = OpenContentArchive();
    ASSERT_TRUE(packed.has_value());
    EXPECT_TRUE(packed->Contains("Packages/hud-pack/Assets/UI/Hud.css")) << "control: the package step ran";
    EXPECT_TRUE(packed->Contains("Assets/Fonts/GameSans-Regular.ttf"));
    EXPECT_FALSE(packed->Contains("Assets/Old/GameSans-Bold.ttf"));
    EXPECT_FALSE(fs::exists(Output / "Assets/Old/GameSans-Bold.ttf"));
}

// The export reads the scenes when each step added its files: a package's runtime scene that the game cannot load stops
// the export before any copy.
TEST_P(ShipRulesExport, APackageSceneThatTheGameCannotLoadStopsTheExport)
{
    WriteHudPackage("Intro.scene", "<<<<<<< HEAD\n[scene name=\"Intro\" version=1]\n");
    Start();
    MountPackages();
    BuildPipeline pipeline(nullptr);
    BuildProgress progress;
    EXPECT_FALSE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }));
    EXPECT_TRUE(std::any_of(progress.errors.begin(), progress.errors.end(), [](const std::string& error) {
        return error.starts_with("The exported game cannot load the scene ") &&
               error.ends_with("/Packages/hud-pack/Assets/UI/Intro.scene:1: Content before header at line 1");
    })) << testing::PrintToString(progress.errors);
    EXPECT_FALSE(fs::exists(Output / "Assets"));
}

// A scene places a prefab of a package that is disabled. The error names the package, not a prefab file that is gone.
TEST_P(ShipRulesExport, ASceneThatUsesADisabledPackageGivesTheErrorOfThePackage)
{
    const std::string prefab = "UI/Crate.prefab";
    WriteHudPackage("Crate.prefab", "[prefab name=\"Crate\" version=1]\n"
                                    "[entity id=\"root\"]\nName.value = \"Crate\"\n");
    WriteFile(Project / "Packages/manifest.json",
              R"({ "dependencies": { "hud-pack": "embedded" }, "disabled": ["hud-pack"] })");
    WriteFile(Assets / "Scenes/Main.scene",
              "[scene name=\"Main\" version=1]\n[resource id=\"crate\" path=\"" + prefab + "\" guid=\"" +
                  AssetRegistry::DeriveGuidForSourcePath("hud-pack", prefab).ToString() +
                  "\"]\n[prefab id=\"crate_1\" source=\"crate\"]\n");
    Start();
    BuildPipeline pipeline(nullptr);
    BuildProgress progress;
    EXPECT_FALSE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }));
    ASSERT_FALSE(progress.errors.empty());
    EXPECT_TRUE(progress.errors[0].starts_with("Build references asset of DISABLED package 'hud-pack'"))
        << progress.errors[0];
    EXPECT_TRUE(std::none_of(progress.errors.begin(), progress.errors.end(), [](const std::string& error) {
        return error.find("has prefab instances without parts") != std::string::npos;
    })) << testing::PrintToString(progress.errors);
}

// A package's runtime asset that uses a Never asset fails the export, and the error names the chain from that asset.
TEST_P(ShipRulesExport, APackageAssetThatUsesANeverAssetFailsTheExportAndNamesTheChain)
{
    WriteHudPackage("Wall.prefab", "[prefab name=\"Wall\" version=1]\n[entity id=\"root\"]\nName.value = \"Wall\"\n"
                                   "MeshRenderer.material = [path=\"Old/units.json\"]\n");
    Start();
    MountPackages();
    BuildPipeline pipeline(nullptr);
    BuildProgress progress;
    EXPECT_FALSE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }));
    const std::string head = "Old/units.json is set to Never ship (from its folder Old/), but a shipped asset uses it: ";
    const std::string tail = " Old/units.json. Remove the reference, or change the rule.";
    EXPECT_TRUE(std::any_of(progress.errors.begin(), progress.errors.end(), [&](const std::string& error) {
        return error.starts_with(head) && error.ends_with(tail) && error.find("hud-pack") != std::string::npos;
    })) << testing::PrintToString(progress.errors);
    EXPECT_FALSE(HasError(progress, "Old/units.json is set to Never ship (from its folder Old/), but a build step "
                                    "added it. Change the step or the rule."));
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
    // Without LOD generation the cook never opens the model.
    const ScopedLodGeneration lodGeneration;
    WriteFile(Assets / "Models/Broken.glb", "not a glTF binary");
    WriteFile(Assets / "Scenes/Main.scene", "[scene name=\"Main\" version=1]\n"
                                            "\n"
                                            "[entity id=\"e_1\"]\n"
                                            "MeshRenderer.meshAsset = [path=\"Models/Broken.glb\"]\n");
    Start();
    TestUtils::ExportWithoutMaterialCook pipeline;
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

// An explicit LOD slot gives one part of a model an authored level. The shipped LOD cache agrees with that, so a
// shipped run reads it and the model's other part draws its generated levels.
TEST_P(ShipRulesExport, AModelWithALodSlotShipsTheGeneratedLevelsOfItsOtherPart)
{
    const ScopedLodGeneration lodGeneration;
    WriteGridModel(Assets / "Models/Hero.glb", 24, {"Torso", "Plume"});
    WriteGridModel(Assets / "Models/HeroLow.glb", 2, {"Torso"});
    WriteFile(Assets / "Scenes/Main.scene", "[scene name=\"Main\" version=1]\n"
                                            "\n"
                                            "[entity id=\"e_1\"]\n"
                                            "MeshRenderer.meshAsset = [path=\"Models/Hero.glb\"]\n");
    Start();
    AssetRegistry& registry = Engine->GetAssetManager().GetRegistry();
    const GUID hero = registry.GetAssetGUID(Assets / "Models/Hero.glb");
    ASSERT_TRUE(SaveLodSlotRef(registry, Assets / "Models/Hero.glb", 1,
                               registry.GetAssetGUID(Assets / "Models/HeroLow.glb"), "Models/HeroLow.glb"));
    TestUtils::ExportWithoutMaterialCook pipeline;
    BuildProgress progress;
    ASSERT_TRUE(pipeline.Execute(Settings(), [&progress](const BuildProgress& current) { progress = current; }))
        << progress.statusMessage << '\n' << testing::PrintToString(progress.errors);

    FileSystem::ContentSources sources;
    std::string error;
    ASSERT_TRUE(sources.AddArchive(Output / FileSystem::kContentArchiveFileName, Output, error)) << error;
    FileSystem::MountContent(std::move(sources));
    AssetManager shipped;
    EXPECT_TRUE(shipped.Initialize(Output / "Assets", nullptr, Temporary.Path() / "UserData/AssetDatabase.assetdb",
                                   Temporary.Path() / "UserData/.Cache/AssetDatabase"));
    {
        AssetManager::ScopedThreadAssetManager context(&shipped);
        ModelAsset loaded(hero, Output / "Assets/Models/Hero.glb");
        EXPECT_TRUE(loaded.Load());
        loaded.PostLoad();
        EXPECT_EQ(loaded.GetMeshes().size(), 2u);
        for (const Mesh& mesh : loaded.GetMeshes())
        {
            EXPECT_EQ(mesh.HasAuthoredLODs(), mesh.Name == "Torso") << mesh.Name;
            EXPECT_FALSE(mesh.ExtraLODs.empty()) << mesh.Name;
        }
    }
    shipped.Shutdown();
    FileSystem::MountContent({});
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

// The name selects the mesh of the model, so the record has the text that a load reads.
TEST(SceneMeshRendererRecords, AMeshNameWithALineBreakIsTheTextThatALoadReads)
{
    const std::string body = "[entity id=\"e_1\"]\nMeshRenderer.meshAsset = models/a.gltf\n"
                             "MeshRenderer.meshName = " +
                             Scene::FormatQuoted("Hull \"A\"; port\nside") + "\n";
    const std::vector<SceneAssetParser::MeshRendererRecord> records = SceneAssetParser::ReadMeshRendererRecords(body);
    ASSERT_EQ(records.size(), 1u);
    EXPECT_EQ(records[0].MeshName, "Hull \"A\"; port\nside");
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

// A quoted [resource] path that is not valid UTF-8 is ignored while any valid GUID on the header stays.
TEST(SceneMeshRendererRecords, AQuotedNonUtf8ResourcePathIsIgnored)
{
    constexpr std::string_view kGuid = "11111111-2222-3333-4444-555555555555";
    const std::string body =
        "[resource id=\"bad\" type=\"Model\" path=\"models/\xff\xfe.gltf\"]\n"
        "[resource id=\"mixed\" type=\"Model\" guid=\"" +
        std::string(kGuid) +
        "\" path=\"models/\xff\xfe.gltf\"]\n"
        "[resource id=\"good\" type=\"Model\" path=\"models/a.gltf\"]\n"
        "[scene name=\"S\"]\n"
        "[entity id=\"e_1\"]\nMeshRenderer.meshAsset = #bad\n"
        "[entity id=\"e_2\"]\nMeshRenderer.meshAsset = #mixed\n"
        "[entity id=\"e_3\"]\nMeshRenderer.meshAsset = #good\n";
    const std::vector<SceneAssetParser::MeshRendererRecord> records = SceneAssetParser::ReadMeshRendererRecords(body);
    ASSERT_EQ(records.size(), 2u);
    EXPECT_EQ(records[0].Model.Guid, kGuid);
    EXPECT_TRUE(records[0].Model.Path.empty());
    EXPECT_EQ(records[1].Model.Path, "models/a.gltf");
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
        // The material cook is the tool that gets these paths, so it runs here.
        TestUtils::ExportWithoutCookedPrograms pipeline;
        BuildProgress progress;
        ASSERT_TRUE(pipeline.Execute(settings, [&progress](const BuildProgress& current) { progress = current; }))
            << progress.statusMessage << '\n' << testing::PrintToString(progress.errors) << '\n'
            << testing::PrintToString(progress.warnings);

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

// A script in a folder of four Hebrew letters and a CJK letter, which no single-byte Windows code page holds
// together, is an authored script, and the folder walk does not throw. This test is red only on a machine whose code
// page is not UTF-8.
TEST(ShippedScriptSources, AScriptInAFolderOutsideTheCodePageIsAuthored)
{
    const TestUtils::ScopedTempDir temporary{TestUtils::MakeUniqueTempDirectory("shipped_scripts_codepage")};
    const fs::path assets = temporary.Path() / "Assets";
    const fs::path folder = assets / PathFromUtf8("\xD7\x90\xD7\x91\xD7\x92\xD7\x93\xE4\xB8\xAD");
    fs::create_directories(folder);
    std::ofstream(folder / "Player.cs") << "class Player {}";

    ShippedScriptSources sources;
    EXPECT_NO_THROW(sources = CollectShippedScriptSources(assets, {}));
    EXPECT_EQ(sources.AuthoredRoot, assets);
}

// A project icon in a folder named "Café" is the icon source. The code page spells this name, but the
// icon setting is UTF-8 text. This test is red only on a machine whose code page is not UTF-8.
TEST(ApplicationIconSource, AProjectIconInAFolderTheCodePageSpellsIsTheSource)
{
    TestUtils::ScopedTempDir temporary{TestUtils::MakeUniqueTempDirectory("app_icon_cafe")};
    BuildSettings settings;
    settings.projectRoot = temporary.Path();
    settings.applicationIconPath = "Caf\xC3\xA9/icon.png";
    const fs::path icon = settings.projectRoot / PathFromUtf8(settings.applicationIconPath);
    fs::create_directories(icon.parent_path());
    std::ofstream(icon, std::ios::binary) << "png";
    EXPECT_EQ(ResolveApplicationIconSourcePath(settings), icon);
}
