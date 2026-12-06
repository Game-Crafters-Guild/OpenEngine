// The desktop export's material cook step (BuildPipeline::CookMaterialVariants): the cook's command
// line, the record it writes, the copy of its packages into the bundle's read-only shader cache, and the
// pack of the staged shader and LOD caches into the packed game file.

#include "Engine/Build/MaterialVariantCookTool.h"
#include "Components/Rendering/PostProcessEffects/AmbientOcclusionEffect.h"
#include "Components/Rendering/PostProcessEffects/HeightFogEffect.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Build/StagedAssetCook.h"
#include "Engine/Rendering/Pipeline/Nodes/WorldRenderNode.h"
#include "Engine/Rendering/PostProcessEffectRegistry.h"
#include "Engine/Rendering/PostProcessVolumeExtract.h"
#include "Engine/Rendering/RenderServices.h"
#include "FileSystem/Content/ContentArchive.h"
#include "FileSystem/Content/ContentSources.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"
#include "Rendering/ShaderCache/MetalLibraryBake.h"
#include "Rendering/ShaderCache/ShaderCacheArchive.h"
#include "../../Engine/Modules/Rendering/Source/ShaderCache/ShaderCacheArchivePrivate.h"
#include "Rendering/ShaderCache/ShaderPackageContainer.h"
#include "Rendering/ShaderCache/ShaderStageRecord.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <atomic>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;
namespace fs = std::filesystem;

namespace
{
// The record's file name and first line (MaterialCookRecord).
constexpr const char* kRecordFileName = "cook-record.txt";
constexpr std::string_view kRecordHeader = "material-cook-record";

struct TempTree
{
    fs::path Root;
    TempTree()
    {
        static std::atomic<uint32_t> counter{0};
        Root = fs::temp_directory_path() / ("ge_material_cook_tool_" +
                                            std::to_string(::testing::UnitTest::GetInstance()->random_seed()) + "_" +
                                            std::to_string(counter.fetch_add(1)));
        fs::create_directories(Root);
    }
    ~TempTree()
    {
        std::error_code ec;
        fs::remove_all(Root, ec);
    }
};

void WriteFile(const fs::path& path, const std::string& text)
{
    fs::create_directories(path.parent_path());
    std::ofstream(path, std::ios::binary) << text;
}
} // namespace

TEST(MaterialVariantCookTool, DesktopArgumentsNameEveryRootAndVerify)
{
    DesktopMaterialCookInputs inputs;
    inputs.ProjectAssets = "Game/Assets";
    inputs.EngineShaders = "Staging/Assets/Shaders";
    inputs.PackageShaderDirs = {"Packages/trees/Assets/Shaders", "Staging/Assets/Shaders/GPUFogParticles"};
    inputs.ScanRoots = {{"Packages/trees/Assets", "trees"}};
    inputs.Cache = "Game/.Build/MaterialVariantCook";
    inputs.ReuseCache = "Game/.Cache/Shaders";
    const std::vector<std::string> expected = {
        "--project", fs::path("Game/Assets").string(),
        "--engine-shaders", fs::path("Staging/Assets/Shaders").string(),
        "--cache", fs::path("Game/.Build/MaterialVariantCook").string(),
        "--verify",
        "--package-shaders", fs::path("Packages/trees/Assets/Shaders").string(),
        "--package-shaders", fs::path("Staging/Assets/Shaders/GPUFogParticles").string(),
        "--scan", fs::path("Packages/trees/Assets").string(), "--scan-alias", "trees",
        "--reuse-cache", fs::path("Game/.Cache/Shaders").string()};
    EXPECT_EQ(DesktopMaterialCookArguments(inputs), expected);
    for (const std::string& argument : DesktopMaterialCookArguments(inputs))
        EXPECT_NE(argument, "--web") << "a desktop export cooks the desktop profile";
}

TEST(MaterialVariantCookTool, TheCookGetsTheWorldPassReachOnlyWhenTheExportWroteOne)
{
    DesktopMaterialCookInputs inputs;
    inputs.ProjectAssets = "Game/Assets";
    inputs.EngineShaders = "Staging/Assets/Shaders";
    inputs.Cache = "Game/.Build/MaterialVariantCook";
    const std::vector<std::string> withoutReach = DesktopMaterialCookArguments(inputs);
    EXPECT_EQ(std::count(withoutReach.begin(), withoutReach.end(), "--world-pass-reach"), 0);

    // A project folder outside ASCII (a-umlaut). The export reads the cook's command as UTF-8, and on Windows
    // path::string() gives the code page form of the name, or throws.
    constexpr std::string_view kReachFile = "Gr\xC3\xA4ser/.Build/world-pass-reach.txt";
    inputs.WorldPassReach = PathFromUtf8(kReachFile);
    std::vector<std::string> expected = withoutReach;
    expected.push_back("--world-pass-reach");
    expected.emplace_back(kReachFile);
    EXPECT_EQ(DesktopMaterialCookArguments(inputs), expected);
}

TEST(MaterialVariantCookTool, TheCookGetsTheMeshLayoutPairsOnlyWhenTheExportWroteThem)
{
    DesktopMaterialCookInputs inputs;
    inputs.ProjectAssets = "Game/Assets";
    inputs.EngineShaders = "Staging/Assets/Shaders";
    inputs.Cache = "Game/.Build/MaterialVariantCook";
    const std::vector<std::string> withoutPairs = DesktopMaterialCookArguments(inputs);
    EXPECT_EQ(std::count(withoutPairs.begin(), withoutPairs.end(), "--mesh-layouts"), 0);

    constexpr std::string_view kPairsFile = "Gr\xC3\xA4ser/.Build/mesh-layouts.txt";
    inputs.MeshLayouts = PathFromUtf8(kPairsFile);
    std::vector<std::string> expected = withoutPairs;
    expected.push_back("--mesh-layouts");
    expected.emplace_back(kPairsFile);
    EXPECT_EQ(DesktopMaterialCookArguments(inputs), expected);
}

// Each view-state input follows its run-time predicate (Nodes::ReadWorldPassViewState), and the planar mirror needs
// the ocean and its node: a component turns an input on, and fog, DDGI and the mirror also need their graph node.
TEST(MaterialVariantCookTool, TheWorldPassReachFollowsTheGraphAndTheStagedComponents)
{
    using Rendering::MaterialKeyword;
    const std::string graph = R"({"passes": [
        {"id": "Fog", "type": "HeightFogParamsUpload"},
        {"id": "Probes", "type": "DDGIGen"},
        {"id": "World", "type": "WorldRender", "keywords": ["ForwardPlus", "Shadows", "IBL"]},
        {"id": "Again", "type": "WorldRender", "keywords": ["IBL", "ForwardPlus", "Shadows"]},
        {"id": "Flat", "type": "WorldRender", "keywords": ["ForwardPlus"]}]})";
    const MaterialKeyword ibl = MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows | MaterialKeyword::IBL;

    const auto reaches = ReadWorldPassViewReach(graph, {"HeightFogEffect", "ScreenSpaceReflectionsEffect", "Transform"});
    ASSERT_EQ(reaches.size(), 2u) << "a world pass listed twice is read once";
    EXPECT_EQ(reaches[0].PassKeywords, ibl);
    EXPECT_EQ(reaches[1].PassKeywords, MaterialKeyword::ForwardPlus);
    for (const Rendering::WorldPassViewReach& reach : reaches)
    {
        EXPECT_TRUE(reach.HeightFog);
        EXPECT_TRUE(reach.Reflections);
        EXPECT_FALSE(reach.AmbientOcclusion);
        EXPECT_FALSE(reach.DDGI);
    }

    for (const Rendering::WorldPassViewReach& reach : ReadWorldPassViewReach(graph, {"Transform"}))
        EXPECT_FALSE(reach.HeightFog || reach.Reflections || reach.AmbientOcclusion || reach.DDGI ||
                     reach.PlanarReflectionPass);

    // The ocean's graph node captures the planar mirror, so the mirror needs the ocean and the node.
    const std::string oceanGraph = R"({"passes": [{"id": "Ocean", "type": "OceanRender"},
        {"id": "World", "type": "WorldRender", "keywords": ["ForwardPlus", "IBL"]}]})";
    const auto ocean = ReadWorldPassViewReach(oceanGraph, {"OceanSurface"});
    ASSERT_EQ(ocean.size(), 1u);
    EXPECT_TRUE(ocean[0].PlanarReflectionPass);
    EXPECT_FALSE(ocean[0].HeightFog || ocean[0].Reflections || ocean[0].AmbientOcclusion || ocean[0].DDGI);
    EXPECT_FALSE(ReadWorldPassViewReach(oceanGraph, {"Transform"})[0].PlanarReflectionPass);
    EXPECT_FALSE(ReadWorldPassViewReach(graph, {"OceanSurface"})[0].PlanarReflectionPass);

    // A DDGI volume writes the reflection slices, and only an IBL pass takes DDGI.
    const auto ddgi = ReadWorldPassViewReach(graph, {"DDGIVolume", "AmbientOcclusionEffect"});
    ASSERT_EQ(ddgi.size(), 2u);
    EXPECT_TRUE(ddgi[0].DDGI && ddgi[0].Reflections && ddgi[0].AmbientOcclusion);
    EXPECT_TRUE(ddgi[1].Reflections && ddgi[1].AmbientOcclusion);
    EXPECT_FALSE(ddgi[1].DDGI);

    // Without the node that publishes the fog's parameters or the probes, the keyword stays off.
    const auto bare = ReadWorldPassViewReach(
        R"({"passes": [{"id": "World", "type": "WorldRender", "keywords": ["ForwardPlus", "IBL"]}]})",
        {"HeightFogEffect", "DDGIVolume"});
    ASSERT_EQ(bare.size(), 1u);
    EXPECT_FALSE(bare[0].HeightFog);
    EXPECT_FALSE(bare[0].DDGI);
    EXPECT_TRUE(bare[0].Reflections);

    // The runtime does not run a node whose "enabled" is false, so such a node reaches nothing.
    const auto disabled = ReadWorldPassViewReach(R"({"passes": [
        {"id": "Fog", "type": "HeightFogParamsUpload", "enabled": false},
        {"id": "Probes", "type": "DDGIGen", "enabled": false},
        {"id": "World", "type": "WorldRender", "enabled": true, "keywords": ["ForwardPlus", "IBL"]},
        {"id": "Flat", "type": "WorldRender", "enabled": false, "keywords": ["ForwardPlus"]}]})",
        {"HeightFogEffect", "DDGIVolume"});
    ASSERT_EQ(disabled.size(), 1u);
    EXPECT_FALSE(disabled[0].HeightFog);
    EXPECT_FALSE(disabled[0].DDGI);

    EXPECT_TRUE(ReadWorldPassViewReach("not json", {"HeightFogEffect"}).empty());
    EXPECT_TRUE(ReadWorldPassViewReach(R"({"passes": [{"type": "HeightFogParamsUpload"}]})", {}).empty());
}

namespace
{
// A graph that uploads the height fog parameters before its one IBL world pass.
constexpr std::string_view kFogAndIblGraph = R"({"passes": [{"id": "Fog", "type": "HeightFogParamsUpload"},
    {"id": "World", "type": "WorldRender", "keywords": ["ForwardPlus", "IBL"]}]})";

// Success when the runtime turns an input on in a view of a world whose one volume holds `effect`
// (Nodes::ReadWorldPassViewState), and the export's reach of a scene with that component holds the state.
template <typename Effect>
testing::AssertionResult ReachHoldsTheRuntimeStateOf(const Effect& effect)
{
    using namespace GameEngine::Rendering;
    using namespace GameEngine::Engine::Renderer;
    const PostProcessEffectDescriptor* descriptor = PostProcessEffectRegistry::Find(ECS::GetComponentTypeId<Effect>());
    if (!descriptor || !descriptor->Extract)
        return testing::AssertionFailure() << "the effect has no registered descriptor";
    ECS::World world;
    auto entity = world.Create();
    entity.Set(effect);
    world.ProcessCommands();
    PostProcessExtractedVolume volume{};
    descriptor->Extract(world, entity.GetHandle(), {}, volume);

    RenderServices services;
    const auto view = services.Views().AllocateView("reach", services.Views().AllocateCamera("reach"));
    const ViewDesc& desc = *services.Views().FindViewDesc(view);
    services.SetWorldPostProcessSettings(desc.worldId, volume.Settings);
    const MaterialKeyword pass = MaterialKeyword::ForwardPlus | MaterialKeyword::IBL;
    const WorldPassViewState state =
        GameEngine::Engine::Renderer::Pipeline::Nodes::ReadWorldPassViewState(services, desc, pass, true);
    if (!state.AmbientOcclusion && !state.HeightFog)
        return testing::AssertionFailure() << descriptor->ComponentName << " turns no input on at run time";

    const std::vector<WorldPassViewReach> reaches =
        ReadWorldPassViewReach(kFogAndIblGraph, {std::string(descriptor->ComponentName)});
    if (reaches.size() != 1)
        return testing::AssertionFailure() << "the graph gives " << reaches.size() << " world passes";
    for (const WorldPassViewState& reached : ReachedWorldPassViewStates(reaches[0]))
        if (reached.AmbientOcclusion == state.AmbientOcclusion && reached.HeightFog == state.HeightFog &&
            reached.Reflections == state.Reflections && reached.DDGI == state.DDGI)
            return testing::AssertionSuccess();
    return testing::AssertionFailure() << "the reach of " << descriptor->ComponentName
                                       << " does not hold the runtime state: ambient occlusion "
                                       << reaches[0].AmbientOcclusion << ", height fog " << reaches[0].HeightFog;
}
} // namespace

// The export reads each effect by its component name; the runtime by the settings that component writes. This pins
// the two for ambient occlusion and the height fog. Reflections and DDGI take their state in the frame, not here.
TEST(MaterialVariantCookTool, TheWorldPassReachHoldsTheStateTheRuntimeTakesForEachEffect)
{
    EXPECT_TRUE(ReachHoldsTheRuntimeStateOf(Components::AmbientOcclusionEffect{}));
    EXPECT_TRUE(ReachHoldsTheRuntimeStateOf(Components::HeightFogEffect{}));
}

// The export writes the reaches and the cook reads them back unchanged, also into an `error` that holds an
// earlier error; a file that is missing or holds a line that does not parse is refused with the fix.
TEST(MaterialVariantCookTool, AWorldPassViewReachReadsBackAsWritten)
{
    using Rendering::MaterialKeyword;
    using Rendering::WorldPassViewReach;
    TempTree tree;
    const fs::path file = tree.Root / "world-pass-reach.txt";
    const MaterialKeyword forwardColor = MaterialKeyword::ForwardPlus | MaterialKeyword::Shadows;
    // Each input has its own pattern down the lines, so a swap of two columns fails.
    const std::vector<WorldPassViewReach> written = {
        {.PassKeywords = forwardColor | MaterialKeyword::IBL, .AmbientOcclusion = true, .HeightFog = true},
        {.PassKeywords = forwardColor, .AmbientOcclusion = true, .Reflections = true, .PlanarReflectionPass = true},
        {.PassKeywords = forwardColor | MaterialKeyword::IBL, .DDGI = true, .PlanarReflectionPass = true}};
    std::string error;
    ASSERT_TRUE(WriteWorldPassViewReach(file, written, error)) << error;
    const std::vector<WorldPassViewReach> read = ReadWorldPassViewReachFile(file, error);
    ASSERT_EQ(read.size(), written.size()) << error;
    for (size_t line = 0; line < read.size(); ++line)
    {
        EXPECT_EQ(read[line].PassKeywords, written[line].PassKeywords) << "line " << line;
        EXPECT_EQ(read[line].AmbientOcclusion, written[line].AmbientOcclusion) << "line " << line;
        EXPECT_EQ(read[line].HeightFog, written[line].HeightFog) << "line " << line;
        EXPECT_EQ(read[line].Reflections, written[line].Reflections) << "line " << line;
        EXPECT_EQ(read[line].DDGI, written[line].DDGI) << "line " << line;
        EXPECT_EQ(read[line].PlanarReflectionPass, written[line].PlanarReflectionPass) << "line " << line;
    }
    error = "an error of an earlier call";
    EXPECT_EQ(ReadWorldPassViewReachFile(file, error).size(), written.size()) << error;
    EXPECT_TRUE(error.empty()) << error;

    for (const char* line : {"ff 1 0 1\n", "ff 1 0 1 0\n", "ff 1 0 1 0 1 1\n"})
    {
        WriteFile(file, line);
        EXPECT_TRUE(ReadWorldPassViewReachFile(file, error).empty()) << line;
        EXPECT_NE(error.find("Export again"), std::string::npos) << error;
    }
    EXPECT_TRUE(ReadWorldPassViewReachFile(tree.Root / "missing.txt", error).empty());
    EXPECT_NE(error.find("missing.txt"), std::string::npos) << error;
}

// A reach line whose pass keywords hold a view state keyword is refused: no world pass declares one, so the
// file is not one the export wrote, and its rows would hold that keyword in every state.
TEST(MaterialVariantCookTool, AWorldPassViewReachWithAViewStateKeywordIsRefused)
{
    using Rendering::MaterialKeyword;
    TempTree tree;
    const fs::path file = tree.Root / "world-pass-reach.txt";
    std::string error;
    ASSERT_TRUE(WriteWorldPassViewReach(
        file, {{.PassKeywords = MaterialKeyword::ForwardPlus | MaterialKeyword::IBL | MaterialKeyword::HeightFog}},
        error))
        << error;
    EXPECT_TRUE(ReadWorldPassViewReachFile(file, error).empty());
    EXPECT_NE(error.find("view state keyword"), std::string::npos) << error;
}

TEST(MaterialVariantCookTool, TheCookRecordHoldsEachPackageOnceAndTheFailedVariants)
{
    TempTree tree;
    const fs::path cache = tree.Root / "Cook";
    MaterialCookRecord written;
    written.Packages = {cache / "bb" / "program.shaderpkg", cache / "aa" / "program.shaderpkg",
                        cache / "bb" / "program.shaderpkg",
                        cache / PathFromUtf8("Gr\xC3\xA4ser Feld") / "program.shaderpkg"};
    written.Failures = {{"Broken", "base", "surface 'Missing'\nnot found"}, {"Glass", "forward-color", ""}};
    written.MeshLayouts = tree.Root / PathFromUtf8("Gr\xC3\xA4ser/.Build/mesh-layouts.txt");
    std::string error;
    ASSERT_TRUE(WriteMaterialCookRecord(cache, written, error)) << error;

    const std::optional<MaterialCookRecord> read = ReadMaterialCookRecord(cache);
    ASSERT_TRUE(read);
    EXPECT_EQ(read->MeshLayouts, written.MeshLayouts);
    const std::vector<fs::path> expected = {written.Packages[0], written.Packages[1], written.Packages[3]};
    EXPECT_EQ(read->Packages, expected);
    ASSERT_EQ(read->Failures.size(), 2u);
    EXPECT_EQ(read->Failures[0].Material, "Broken");
    EXPECT_EQ(read->Failures[0].Variant, "base");
    EXPECT_EQ(read->Failures[0].Reason, "surface 'Missing' not found") << "a row is one line";
    EXPECT_EQ(read->Failures[1].Variant, "forward-color");

    // The writer ends each row with LF; a copy saved with CRLF reads the same.
    std::ifstream in(cache / kRecordFileName, std::ios::binary);
    const std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    in.close();
    EXPECT_EQ(text.find('\r'), std::string::npos);
    std::string crlf;
    for (const char c : text)
        crlf += c == '\n' ? std::string("\r\n") : std::string(1, c);
    WriteFile(cache / kRecordFileName, crlf);
    const std::optional<MaterialCookRecord> readCrlf = ReadMaterialCookRecord(cache);
    ASSERT_TRUE(readCrlf);
    EXPECT_EQ(readCrlf->Packages, expected);
    EXPECT_EQ(readCrlf->Failures.size(), 2u);
}

TEST(MaterialVariantCookTool, AMissingCookRecordIsNotAnEmptyOne)
{
    TempTree tree;
    const fs::path cache = tree.Root / "Cook";
    EXPECT_FALSE(ReadMaterialCookRecord(cache)) << "a cook that wrote no record";

    // A write cut short leaves only its temporary sibling, which is not the record.
    WriteFile(cache / (std::string(kRecordFileName) + ".4242-0.tmp"),
              std::string(kRecordHeader) + "\npackage\t" + PathToUtf8(cache / "aa" / "program.shaderpkg") +
                  "\n");
    EXPECT_FALSE(ReadMaterialCookRecord(cache));
    const MaterialCookOutcome missing = ReadMaterialCookOutcome(cache, 0, "");
    EXPECT_FALSE(missing.Record);
    EXPECT_NE(missing.Error.find("MaterialVariantCook exited 0 and wrote no readable record"), std::string::npos)
        << missing.Error;
    EXPECT_NE(missing.Error.find("build the Editor target again"), std::string::npos) << missing.Error;

    std::string error;
    ASSERT_TRUE(WriteMaterialCookRecord(cache, {}, error)) << error;
    const MaterialCookOutcome empty = ReadMaterialCookOutcome(cache, 0, "");
    ASSERT_TRUE(empty.Record) << "a cook of no material";
    EXPECT_TRUE(empty.Record->Packages.empty());
    EXPECT_TRUE(empty.Error.empty()) << empty.Error;
    EXPECT_TRUE(empty.Warning.empty()) << empty.Warning;
}

// The writer replaces the record by a rename, so a file linked to the old record keeps its text.
TEST(MaterialVariantCookTool, TheCookRecordWriteReplacesTheFileAndDoesNotWriteIntoIt)
{
    TempTree tree;
    const fs::path cache = tree.Root / "Cook";
    WriteFile(cache / "earlier.txt", "earlier");
    fs::create_hard_link(cache / "earlier.txt", cache / kRecordFileName);
    std::string error;
    ASSERT_TRUE(WriteMaterialCookRecord(cache, {}, error)) << error;
    std::ifstream in(cache / "earlier.txt", std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()), "earlier");
}

TEST(MaterialVariantCookTool, ARecordThatIsNotUtf8IsNoRecord)
{
    TempTree tree;
    const fs::path cache = tree.Root / "Cook";
    WriteFile(cache / kRecordFileName,
              std::string(kRecordHeader) + "\npackage\t" + PathToUtf8(cache) + "/Gr\xE4ser/program.shaderpkg\n");
    EXPECT_FALSE(ReadMaterialCookRecord(cache));
}

// A failure text in a code page is written with U+FFFD for each byte that is not UTF-8, so the
// record keeps its packages.
TEST(MaterialVariantCookTool, AFailureThatIsNotUtf8KeepsTheRecordReadable)
{
    TempTree tree;
    const fs::path cache = tree.Root / "Cook";
    MaterialCookRecord record;
    record.Packages = {cache / "aa" / "program.shaderpkg"};
    record.Failures = {{"Gr\xE4ser", "base", "Zugriff verweigert: Gr\xE4ser"}};
    std::string error;
    ASSERT_TRUE(WriteMaterialCookRecord(cache, record, error)) << error;
    const std::optional<MaterialCookRecord> read = ReadMaterialCookRecord(cache);
    ASSERT_TRUE(read);
    EXPECT_EQ(read->Packages, record.Packages);
    ASSERT_EQ(read->Failures.size(), 1u);
    EXPECT_EQ(read->Failures[0].Material, "Gr\xEF\xBF\xBDser");
    EXPECT_EQ(read->Failures[0].Reason, "Zugriff verweigert: Gr\xEF\xBF\xBDser");
}

TEST(MaterialVariantCookTool, TheWarningNamesTheFailedMaterialsOfTheRecord)
{
    TempTree tree;
    const fs::path cache = tree.Root / "Cook";
    MaterialCookRecord record;
    record.Packages = {cache / "aa" / "program.shaderpkg"};
    record.Failures = {{"Broken", "base", "surface 'Missing' not found"},
                       {"Glass", "forward-color", "WGSL: naga refused it"},
                       {"Broken", "forward-color-scene-grab", ""},
                       {"Broken", "base", ""}};
    std::string error;
    ASSERT_TRUE(WriteMaterialCookRecord(cache, record, error)) << error;

    // The console row of Glass is behind log text, so a reader of the console would not see it.
    const MaterialCookOutcome outcome =
        ReadMaterialCookOutcome(cache, 1, "[info] Shader cache: probe  FAIL Glass [forward-color]\n");
    EXPECT_TRUE(outcome.Error.empty()) << outcome.Error;
    EXPECT_NE(outcome.Warning.find("these materials compile when the game first draws them:\n"
                                   "  Broken: base, forward-color-scene-grab\n"
                                   "  Glass: forward-color"),
              std::string::npos)
        << outcome.Warning;
}

// A material that did not load is not compiled on first use: the warning names its path and error and
// states the fix, also beside failed variants.
TEST(MaterialVariantCookTool, TheWarningNamesAMaterialThatDidNotLoadAndItsFix)
{
    TempTree tree;
    const fs::path cache = tree.Root / "Cook";
    MaterialCookRecord record;
    record.Packages = {cache / "aa" / "program.shaderpkg"};
    record.Failures = {{"C:/Game/Assets/Broken.material", "", "JSON parse error at line 1"}};
    std::string error;
    ASSERT_TRUE(WriteMaterialCookRecord(cache, record, error)) << error;
    const MaterialCookOutcome unloaded = ReadMaterialCookOutcome(cache, 1, "");
    EXPECT_EQ(unloaded.Warning, "MaterialVariantCook failed (exit 1); the cook could not load or prepare these "
                                "materials. Fix each material, then export again:\n  C:/Game/Assets/Broken.material: "
                                "JSON parse error at line 1");

    record.Failures.push_back({"Glass", "forward-color", "WGSL: naga refused it"});
    ASSERT_TRUE(WriteMaterialCookRecord(cache, record, error)) << error;
    const MaterialCookOutcome both = ReadMaterialCookOutcome(cache, 1, "");
    EXPECT_EQ(both.Warning, unloaded.Warning + "\nThese materials compile when the game first draws them:\n"
                                               "  Glass: forward-color");
}

TEST(MaterialVariantCookTool, ACookThatStopsEarlyLeavesNothingToStage)
{
    TempTree tree;
    const fs::path cache = tree.Root / "Cook";
    std::string error;
    ASSERT_TRUE(WriteMaterialCookRecord(cache, {{cache / "aa" / "program.shaderpkg"}, {}}, error)) << error;
    WriteFile(cache / "program-index.bin", "index of an earlier cook");
    // The temporary sibling of a write whose process is gone (no process has this id).
    const fs::path orphan = cache / (std::string(kRecordFileName) + ".2147483600-77-0.tmp");
    WriteFile(orphan, "cut");

    RemoveMaterialCookOutputs(cache);
    EXPECT_FALSE(fs::exists(cache / kRecordFileName));
    EXPECT_FALSE(fs::exists(cache / "program-index.bin"));
    EXPECT_FALSE(fs::exists(orphan));
    // The cook then stops on its arguments (exit 2) and writes no record.
    const MaterialCookOutcome outcome = ReadMaterialCookOutcome(cache, 2, "MaterialVariantCook: unknown option\n");
    EXPECT_FALSE(outcome.Record);
    EXPECT_TRUE(outcome.Error.empty()) << outcome.Error;
    EXPECT_NE(outcome.Warning.find("the export ships no cooked shader package"), std::string::npos)
        << outcome.Warning;
}

TEST(MaterialVariantCookTool, StagingCopiesEachPackageUnderItsKeyAndNothingElse)
{
    TempTree tree;
    const fs::path cache = tree.Root / "Cook";
    WriteFile(cache / "aa" / "program.shaderpkg", "first");
    WriteFile(cache / "bb" / "program.shaderpkg", "second");
    WriteFile(cache / "cc" / "program.shaderpkg", "stale, not named by this cook");
    WriteFile(cache / "Generated" / "Materials" / "surface.glsl", "derived source");
    const fs::path bundle = tree.Root / "Game.app" / "Contents" / "Resources" / ".Cache" / "Shaders";

    std::string error;
    ASSERT_TRUE(StageCookedShaderPackages({cache / "aa" / "program.shaderpkg", cache / "bb" / "program.shaderpkg"},
                                          cache, bundle, error))
        << error;
    EXPECT_TRUE(fs::is_regular_file(bundle / "aa" / "program.shaderpkg"));
    EXPECT_TRUE(fs::is_regular_file(bundle / "bb" / "program.shaderpkg"));
    EXPECT_FALSE(fs::exists(bundle / "cc"));
    EXPECT_FALSE(fs::exists(bundle / "Generated"));

    EXPECT_FALSE(StageCookedShaderPackages({tree.Root / "Elsewhere" / "program.shaderpkg"}, cache, bundle, error));
    EXPECT_NE(error.find("outside its cache"), std::string::npos) << error;
    EXPECT_FALSE(StageCookedShaderPackages({cache / "missing" / "program.shaderpkg"}, cache, bundle, error));
    EXPECT_NE(error.find(PathToUtf8(cache / "missing" / "program.shaderpkg") + "', which is not on disk"),
              std::string::npos)
        << error;
}

TEST(MaterialVariantCookTool, StagingShipsTheProgramIndexBesideThePackages)
{
    TempTree tree;
    const fs::path cache = tree.Root / "Cook";
    WriteFile(cache / "aa" / "program.shaderpkg", "first");
    WriteFile(cache / "program-index.bin", "index");
    const fs::path bundle = tree.Root / "Game" / ".Cache" / "Shaders";

    std::string error;
    ASSERT_TRUE(StageCookedShaderPackages({cache / "aa" / "program.shaderpkg"}, cache, bundle, error)) << error;
    EXPECT_TRUE(fs::is_regular_file(bundle / "aa" / "program.shaderpkg"));
    EXPECT_TRUE(fs::is_regular_file(bundle / "program-index.bin"))
        << "the runtime finds its cooked variants through the index, so it ships with them";
}

// The export packs every staged shader file into the packed game file and leaves no loose program;
// each entry reads back as the staged file's bytes.
TEST(MaterialVariantCookTool, AnExportShipsNoLooseShaderProgram)
{
    TempTree tree;
    const fs::path cache = tree.Root / "Cook";
    const std::vector<uint8_t> vertex(64, 3);
    for (const std::string key : {"aa", "bb"})
    {
        const std::vector<uint8_t> meta(32, static_cast<uint8_t>(key[0]));
        const std::vector<uint8_t> pixel(48, static_cast<uint8_t>(key[0] + 1));
        const std::vector<Rendering::ShaderPackageChunkSource> chunks = {
            {std::string(Rendering::kShaderPackageMetaChunk), meta}, {"fs-spv", pixel}, {"vs-spv", vertex}};
        std::vector<uint8_t> package;
        ASSERT_TRUE(Rendering::WriteShaderPackageContainer(chunks, package));
        WriteFile(cache / key / "program.shaderpkg", std::string(package.begin(), package.end()));
    }
    WriteFile(cache / "program-index.bin", "index");
    const fs::path content = tree.Root / "Game";
    const fs::path bundle = content / ".Cache" / "Shaders";
    std::string error;
    ASSERT_TRUE(StageCookedShaderPackages({cache / "aa" / "program.shaderpkg", cache / "bb" / "program.shaderpkg"},
                                          cache, bundle, error))
        << error;
    WriteFile(bundle / "MetalLibraries.bin", "metal");
    std::map<std::string, std::string> staged;
    for (const fs::directory_entry& file : fs::recursive_directory_iterator(bundle))
    {
        if (!file.is_regular_file())
            continue;
        std::ifstream in(file.path(), std::ios::binary);
        staged[PathToUtf8(file.path().lexically_relative(content))] =
            std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    ASSERT_EQ(staged.size(), 4u);

    ASSERT_TRUE(PackStagedContent(content, {}, error)) << error;
    std::size_t loosePrograms = 0;
    for (const fs::directory_entry& file : fs::recursive_directory_iterator(content))
        loosePrograms += file.path().filename() == "program.shaderpkg" ? 1 : 0;
    EXPECT_EQ(loosePrograms, 0u);
    const std::optional<FileSystem::ContentArchive> archive =
        FileSystem::ContentArchive::Open(content / FileSystem::kContentArchiveFileName, error);
    ASSERT_TRUE(archive) << error;
    for (const auto& [path, bytes] : staged)
    {
        std::vector<uint8_t> read;
        ASSERT_TRUE(archive->ReadFile(path, read, error)) << path << ": " << error;
        EXPECT_EQ(std::string(read.begin(), read.end()), bytes) << path;
    }

    // A shipped run's probe finds every program the export packed.
    std::size_t packedPrograms = 0;
    std::size_t foundPrograms = 0;
    FileSystem::ContentSources sources;
    EXPECT_TRUE(sources.AddArchive(content / FileSystem::kContentArchiveFileName, content, error)) << error;
    FileSystem::MountContent(std::move(sources));
    const std::vector<fs::path> roots = Rendering::ShaderCacheProbeRoots({bundle}, tree.Root / "UserCache");
    for (const auto& [path, bytes] : staged)
    {
        const fs::path program = fs::path(path).lexically_relative(fs::path(".Cache") / "Shaders");
        if (program.filename() != "program.shaderpkg")
            continue;
        ++packedPrograms;
        std::vector<uint8_t> read;
        for (const fs::path& root : roots)
        {
            if (Rendering::ReadShaderCacheFile(root / program, read))
            {
                ++foundPrograms;
                break;
            }
        }
    }
    FileSystem::MountContent({});
    EXPECT_EQ(packedPrograms, 2u);
    EXPECT_EQ(foundPrograms, packedPrograms);
}

// The export packs the LOD caches it cooked into the packed game file beside the shader cache and leaves no
// loose LOD cache; each entry reads back as the cooked file's bytes.
TEST(StagedContentPack, AnExportShipsNoLooseLodCache)
{
    TempTree tree;
    const fs::path content = tree.Root / "Game";
    WriteFile(content / ".Cache" / "Shaders" / "program-index.bin", "index");
    const std::map<std::string, std::string> cooked = {{"Assets/.lod/a1.gelod", std::string(96, 'a')},
                                                       {"Assets/.lod/b2.gelod", std::string(32, 'b')}};
    std::vector<fs::path> lodCaches;
    for (const auto& [path, bytes] : cooked)
    {
        WriteFile(content / path, bytes);
        lodCaches.push_back(content / path);
    }

    std::string error;
    ASSERT_TRUE(PackStagedContent(content, lodCaches, error)) << error;
    std::size_t looseLodCaches = 0;
    for (const fs::directory_entry& file : fs::recursive_directory_iterator(content))
        looseLodCaches += file.path().extension() == ".gelod" ? 1 : 0;
    EXPECT_EQ(looseLodCaches, 0u);
    EXPECT_FALSE(fs::exists(content / "Assets" / ".lod"));
    const std::optional<FileSystem::ContentArchive> archive =
        FileSystem::ContentArchive::Open(content / FileSystem::kContentArchiveFileName, error);
    ASSERT_TRUE(archive) << error;
    for (const auto& [path, bytes] : cooked)
    {
        std::vector<uint8_t> read;
        ASSERT_TRUE(archive->ReadFile(path, read, error)) << path << ": " << error;
        EXPECT_EQ(std::string(read.begin(), read.end()), bytes) << path;
    }
    EXPECT_TRUE(archive->Contains(".Cache/Shaders/program-index.bin"));
}

#if defined(__APPLE__)
// A Mac export compiles a stage that a development run recorded from an engine shader package: the
// export stages those packages under Assets/Shaders, and the bake finds them through the cook's folders.
TEST(MaterialVariantCookTool, RecordedEngineStageBakesFromTheExportsShaderRoots)
{
    // An empty compute kernel (local size 8x1x1) as SPIR-V words.
    constexpr uint32_t kKernel[] = {0x07230203, 0x00010000, 0, 5,  0,          0x00020011, 1,          0x0003000E,
                                    0,          1,          0x0005000F, 5, 1, 0x6E69616D, 0,          0x00060010,
                                    1,          17,         8,          1, 1, 0x00020013, 2,          0x00030021,
                                    3,          2,          0x00050036, 2, 1, 0,          3,          0x000200F8,
                                    4,          0x000100FD, 0x00010038};
    const auto* first = reinterpret_cast<const uint8_t*>(kKernel);
    const std::vector<uint8_t> spirv(first, first + sizeof(kKernel));
    TempTree tree;
    std::vector<uint8_t> package;
    const Rendering::ShaderPackageChunkSource chunk{"cs-spv", spirv};
    ASSERT_TRUE(Rendering::WriteShaderPackageContainer(std::span(&chunk, 1), package));
    WriteFile(tree.Root / "Staging/Assets/Shaders/frustum_culling.shaderpkg", std::string(package.begin(), package.end()));
    WriteFile(tree.Root / "ShaderStages.txt",
              Rendering::FormatShaderStageRecord(Rendering::MakeShaderStageRecord(spirv, "comp", {}, nullptr)) + "\n");

    DesktopMaterialCookInputs inputs;
    inputs.EngineShaders = tree.Root / "Staging/Assets/Shaders";
    inputs.PackageShaderDirs = {inputs.EngineShaders / "GPUFogParticles"};
    inputs.Cache = tree.Root / "Game/.Build/MaterialVariantCook";
    const std::vector<fs::path> roots = DesktopShaderPackageRoots(inputs);
    EXPECT_EQ(roots, (std::vector<fs::path>{inputs.EngineShaders, inputs.Cache}));
    const Rendering::MetalLibraryBake bake = Rendering::BakeMetalLibraries(
        tree.Root / "ShaderStages.txt", roots, tree.Root / "Work",
        [](std::span<const Rendering::MetalLibraryCompileJob> jobs, std::span<const std::string>) {
            for (const Rendering::MetalLibraryCompileJob& job : jobs)
                std::ofstream(job.Library, std::ios::binary) << "stand-in";
        });
    EXPECT_EQ(bake.ResolvedStages, 1u);
    EXPECT_EQ(bake.CompiledStages, 1u);
}
#endif
