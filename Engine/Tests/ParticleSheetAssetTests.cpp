// The Particle Sheet: the document it reads and refuses, the asset that keeps the last valid document,
// the textures it resolves and names as dependencies, and the packing detection the Editor runs on
// imported textures, and a scene line that names a sheet by path.

#include "AssetCore/DepEdge.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Rendering/ParticleRenderer.h"
#include "Core/EngineVersion.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAsset.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetAuthoring.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetDetection.h"
#include "Particles/Assets/ParticleSheet/ParticleSheetParser.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/SceneIO.h"

#include <gtest/gtest.h>

#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Particles;

namespace
{
constexpr std::string_view kSheet = R"({"source":"Imported","engineVersion":"2026.12.0","contrast":1.5,
    "imported":{"color":"Smoke/Color.png","lightMapA":"Smoke/Smoke_RTBA.png","lightMapB":"Smoke/Smoke_LBFE.png",
    "packing":"RightTopBackRgba","columns":8,"rows":4,"frameCount":30}})";

std::span<const uint8> Bytes(std::string_view text)
{
    return {reinterpret_cast<const uint8*>(text.data()), text.size()};
}

std::string Refusal(std::string_view text)
{
    ParticleSheetDocument document;
    std::string error;
    EXPECT_FALSE(ParseParticleSheet(text, document, error)) << text;
    return error;
}

void WriteText(const std::filesystem::path& file, std::string_view text)
{
    std::filesystem::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << text;
}

// The sheets these tests scan belong to no asset source.
class EdgeList final : public DepEdgeSink
{
  public:
    EdgeList() : DepEdgeSink(std::filesystem::path{}) {}
    void Emit(DepEdge edge) override { Edges.push_back(std::move(edge)); }
    std::vector<DepEdge> Edges;
};

ParticleSheetTextureEvidence Texture(std::string fileName, bool usesAlpha)
{
    return {std::move(fileName), usesAlpha};
}
} // namespace

// Every field the Imported source has reads back as written, and the file names the engine that wrote it.
TEST(ParticleSheet, AnImportedSheetRoundTrips)
{
    ParticleSheetDocument document;
    std::string error;
    ASSERT_TRUE(ParseParticleSheet(kSheet, document, error)) << error;
    EXPECT_EQ(document.Imported.Color, "Smoke/Color.png");
    EXPECT_EQ(document.Imported.Packing, ParticleSheetPacking::RightTopBackRgba);
    EXPECT_EQ(document.Imported.Columns, 8u);
    EXPECT_EQ(document.Imported.FrameCount, 30u);
    EXPECT_FLOAT_EQ(document.Contrast, 1.5f);

    const std::string written = SerializeParticleSheet(document);
    EXPECT_NE(written.find(std::string("\"engineVersion\": \"") + kEngineVersion + "\""), std::string::npos) << written;
    ParticleSheetDocument read;
    ASSERT_TRUE(ParseParticleSheet(written, read, error)) << error;
    read.EngineVersion = document.EngineVersion;
    EXPECT_EQ(read, document);
}

// A source this engine does not know is refused, not read as another one, and the refusal names the engine
// version the file needs.
TEST(ParticleSheet, AnUnknownSourceIsRefusedWithTheEngineVersionItNeeds)
{
    const std::string error =
        Refusal(R"({"source":"Generated","engineVersion":"2027.3.0","contrast":1,"generated":{"density":0.5}})");
    EXPECT_NE(error.find("\"Generated\""), std::string::npos) << error;
    EXPECT_NE(error.find(std::string("engine ") + kEngineVersion), std::string::npos) << error;
    EXPECT_NE(error.find("engine 2027.3.0 or newer"), std::string::npos) << error;
}

// An unknown key, a missing light map and an unknown packing are refused, each with what to write.
TEST(ParticleSheet, ADocumentWithAnUnknownKeyOrAMissingLightMapIsRefused)
{
    EXPECT_NE(Refusal(R"({"source":"Imported","imported":{"lightMapA":"a.png","lightMapB":"b.png",)"
                      R"("packing":"SignedAxes"},"tint":1})")
                  .find("\"tint\""),
              std::string::npos);
    EXPECT_NE(Refusal(R"({"source":"Imported","imported":{"lightMapA":"a.png","packing":"SignedAxes"}})")
                  .find("\"imported.lightMapB\" is missing"),
              std::string::npos);
    EXPECT_NE(Refusal(R"({"source":"Imported","imported":{"lightMapA":"a.png","lightMapB":"b.png",)"
                      R"("packing":"SixWay"}})")
                  .find("SignedAxes, RightTopBackRgba or TopLeftRightBottomBackFront"),
              std::string::npos);
    EXPECT_NE(Refusal(R"({"source":"Imported","imported":{"lightMapA":"a.png","lightMapB":"b.png",)"
                      R"("packing":"SignedAxes","columns":0}})")
                  .find("from 1 to 256"),
              std::string::npos);
}

// A reload that is refused keeps the last valid document, and the revision steps only when a document is taken.
TEST(ParticleSheet, ARefusedReloadKeepsTheLastValidDocument)
{
    const auto file = std::filesystem::temp_directory_path() / ("sheet-" + GUID::Generate().ToString()) / "a.particlesheet";
    WriteText(file, kSheet);
    ParticleSheetAsset asset(GUID::Generate(), file);
    ASSERT_TRUE(asset.Load());
    ASSERT_NE(asset.Document(), nullptr);
    const uint64 revision = asset.Revision();

    WriteText(file, R"({"source":"Imported"})");
    EXPECT_EQ(asset.Reload(), ReloadOutcome::Failed);
    ASSERT_NE(asset.Document(), nullptr);
    EXPECT_EQ(asset.Document()->Imported.Columns, 8u);
    EXPECT_EQ(asset.Revision(), revision);
    EXPECT_FALSE(asset.Error().empty());

    WriteText(file, std::string(kSheet).replace(std::string(kSheet).find("\"columns\":8"), 11, "\"columns\":2"));
    EXPECT_EQ(asset.Reload(), ReloadOutcome::Reloaded);
    EXPECT_EQ(asset.Document()->Imported.Columns, 2u);
    EXPECT_GT(asset.Revision(), revision);
    EXPECT_TRUE(asset.Error().empty());
    std::error_code ec;
    std::filesystem::remove_all(file.parent_path(), ec);
}

// The sheet's textures resolve to GUIDs by path or by GUID, and the parser names each one as a dependency.
TEST(ParticleSheet, TheTexturesResolveByPathOrGuidAndAreDependencies)
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("sheet-project-" + GUID::Generate().ToString());
    WriteText(root / "Smoke" / "Smoke_RTBA.png", "png");
    WriteText(root / "Smoke" / "Smoke_LBFE.png", "png");
    const GUID color = GUID::Generate();
    const std::string text = std::string(kSheet).replace(std::string(kSheet).find("Smoke/Color.png"), 15, color.ToString());
    WriteText(root / "Smoke" / "Smoke.particlesheet", text);

    AssetManager assets;
    ASSERT_TRUE(assets.Initialize());
    AssetSourceDesc project;
    project.Alias = std::string(kAssetSourceAliasProject);
    project.Root = root;
    project.RequiresScan = false;
    project.RegisterFileWatcher = false;
    ASSERT_TRUE(assets.RegisterSource(project));

    ParticleSheetAsset asset(GUID::Generate(), root / "Smoke" / "Smoke.particlesheet");
    ASSERT_TRUE(asset.Load()) << asset.Error();
    const ParticleSheet sheet = asset.Resolve(assets);
    EXPECT_EQ(sheet.Color, color);
    EXPECT_EQ(sheet.LightMapA, assets.ResolveAssetGuid("Smoke/Smoke_RTBA.png"));
    EXPECT_FALSE(sheet.LightMapA.IsNull());
    EXPECT_FALSE(sheet.LightMapB.IsNull());
    EXPECT_TRUE(sheet.HasLightMaps());
    EXPECT_EQ(sheet.Packing, ParticleSheetPacking::RightTopBackRgba);
    EXPECT_EQ(sheet.Columns, 8u);
    EXPECT_FLOAT_EQ(sheet.Contrast, 1.5f);

    AssetMetadata metadata;
    metadata.Guid = asset.GetGUID();
    metadata.Path = root / "Smoke" / "Smoke.particlesheet";
    EdgeList edges;
    ASSERT_TRUE(ParticleSheetParser{}.ExtractDependencies(metadata.Guid, metadata, edges));
    ASSERT_EQ(edges.Edges.size(), 3u);
    EXPECT_EQ(edges.Edges[0].Target, color);
    EXPECT_EQ(edges.Edges[1].TargetPath, "Smoke/Smoke_RTBA.png");
    EXPECT_EQ(edges.Edges[2].FieldLocator, "imported.lightMapB");
    std::error_code ec;
    fs::remove_all(root, ec);
}

namespace
{
// The packing detection of two picked textures, in light map order.
ParticleSheetPackingDetection PackingOf(const ParticleSheetTextureEvidence& lightMapA,
                                        const ParticleSheetTextureEvidence& lightMapB)
{
    const std::array<ParticleSheetTextureEvidence, 2> picked = {lightMapA, lightMapB};
    return DetectParticleSheetTextures(picked).Packing;
}
} // namespace

// The names tell each of the three packings.
TEST(ParticleSheetDetection, TheNamesTellEachPacking)
{
    EXPECT_EQ(PackingOf(Texture("Smoke_pos.png", false), Texture("Smoke_neg.png", false)).Packing,
              ParticleSheetPacking::SignedAxes);
    EXPECT_EQ(PackingOf(Texture("Smoke_RTBA.png", true), Texture("Smoke_LBFE.png", true)).Packing,
              ParticleSheetPacking::RightTopBackRgba);
    EXPECT_EQ(PackingOf(Texture("Smoke-TLR.tga", false), Texture("Smoke-BBF.tga", false)).Packing,
              ParticleSheetPacking::TopLeftRightBottomBackFront);
}

// Without names the alpha tells the packing: opacity in map A's alpha is Right Top Back RGBA, maps without
// alpha are Signed Axes. Only its names tell Top Left Right / Bottom Back Front, and the reason says so.
TEST(ParticleSheetDetection, TheAlphaTellsThePackingWithoutNames)
{
    const auto rgba = PackingOf(Texture("Puff_A.png", true), Texture("Puff_B.png", false));
    EXPECT_EQ(rgba.Packing, ParticleSheetPacking::RightTopBackRgba);
    const auto signedAxes = PackingOf(Texture("Puff_A.png", false), Texture("Puff_B.png", false));
    EXPECT_EQ(signedAxes.Packing, ParticleSheetPacking::SignedAxes);
    EXPECT_NE(signedAxes.Explanation.find("Top Left Right / Bottom Back Front"), std::string::npos)
        << signedAxes.Explanation;
    const auto named = PackingOf(Texture("Puff_TLR.png", false), Texture("Puff_B.png", false));
    EXPECT_EQ(named.Packing, ParticleSheetPacking::TopLeftRightBottomBackFront);
}

// A pair that fits no packing gets none, with the fix: names that disagree, names against the alpha, and two names
// for one light map.
TEST(ParticleSheetDetection, APairThatFitsNoPackingIsReportedWithTheFix)
{
    const auto disagree = PackingOf(Texture("Smoke_RTBA.png", true), Texture("Smoke_neg.png", false));
    EXPECT_FALSE(disagree.Packing);
    EXPECT_NE(disagree.Explanation.find("rename one of them"), std::string::npos) << disagree.Explanation;
    const auto noOpacity = PackingOf(Texture("Smoke_RTBA.png", false), Texture("Smoke_LBFE.png", false));
    EXPECT_FALSE(noOpacity.Packing);
    EXPECT_NE(noOpacity.Explanation.find("export light map A with its alpha"), std::string::npos)
        << noOpacity.Explanation;
    const auto oneSide = PackingOf(Texture("Smoke_pos.png", false), Texture("Fire_pos.png", false));
    EXPECT_FALSE(oneSide.Packing);
    EXPECT_NE(oneSide.Explanation.find("rename one of them for light map B"), std::string::npos)
        << oneSide.Explanation;
}

// Of picked textures, the names place the light maps and the color texture; without names the one with alpha is
// map A.
TEST(ParticleSheetDetection, ThePickedTexturesGetTheirRoles)
{
    const std::array<ParticleSheetTextureEvidence, 3> three = {
        Texture("Smoke_LBFE.png", false), Texture("Smoke_Color.png", true), Texture("Smoke_RTBA.png", true)};
    const auto roles = DetectParticleSheetTextures(three);
    EXPECT_EQ(roles.LightMapA, 2);
    EXPECT_EQ(roles.LightMapB, 0);
    EXPECT_EQ(roles.Color, 1);
    EXPECT_EQ(roles.Packing.Packing, ParticleSheetPacking::RightTopBackRgba);

    const std::array<ParticleSheetTextureEvidence, 2> two = {Texture("Puff_1.png", false), Texture("Puff_2.png", true)};
    const auto byAlpha = DetectParticleSheetTextures(two);
    EXPECT_EQ(byAlpha.LightMapA, 1);
    EXPECT_EQ(byAlpha.LightMapB, 0);
    EXPECT_EQ(byAlpha.Color, -1);

    const std::array<ParticleSheetTextureEvidence, 3> unnamed = {
        Texture("a.png", false), Texture("b.png", false), Texture("c.png", true)};
    const auto none = DetectParticleSheetTextures(unnamed);
    EXPECT_FALSE(none.Packing.Packing);
    EXPECT_NE(none.Packing.Explanation.find("name the light maps"), std::string::npos) << none.Packing.Explanation;
}

// A scene line that names its sheet by path only, as a script writes it before the sheet has a GUID, binds the
// GUID the project's registry gives that file, and that GUID makes a Particle Sheet that loads.
TEST(ParticleSheet, APathOnlySheetReferenceInASceneResolvesAtLoad)
{
    namespace fs = std::filesystem;
    const fs::path root = fs::temp_directory_path() / ("sheet-scene-" + GUID::Generate().ToString());
    WriteText(root / "Smoke" / "Smoke_RTBA.png", "png");
    WriteText(root / "Smoke" / "Smoke_LBFE.png", "png");
    WriteText(root / "Smoke" / "Smoke.particlesheet", kSheet);
    WriteText(root / "Scenes" / "Smoke.scene", "[scene name=\"Smoke\" version=1]\n\n"
                                               "[entity id=\"fx\"]\n"
                                               "ParticleRenderer.Lighting = Lit\n"
                                               "ParticleRenderer.Sheet = [path=\"Smoke/Smoke.particlesheet\"]\n");

    AssetManager assets;
    ASSERT_TRUE(assets.Initialize());
    AssetSourceDesc project;
    project.Alias = std::string(kAssetSourceAliasProject);
    project.Root = root;
    project.RequiresScan = false;
    project.RegisterFileWatcher = false;
    ASSERT_TRUE(assets.RegisterSource(project));
    Scene::AssetManagerSceneResolver resolver(assets, root, Scene::AssetManagerSceneResolver::UnknownFile::Register);
    const Scene::SceneReadOptions options{.AssetResolver = &resolver, .AssetRootOverride = root};
    ECS::World world;
    const Scene::SceneInstantiateResult read = Scene::ReadSceneInto(world, root / "Scenes" / "Smoke.scene", options);
    ASSERT_TRUE(read) << read.Error->message;
    EXPECT_TRUE(read.Degradation.skips.empty());

    const Components::ParticleRenderer* renderer = nullptr;
    for (auto* archetype : world.GetAllArchetypes())
    {
        if (!archetype)
            continue;
        for (const auto& entity : archetype->CollectEntities())
            if (const auto* found = world.GetComponent<Components::ParticleRenderer>(entity))
                renderer = found;
    }
    ASSERT_NE(renderer, nullptr);
    const GUID sheet = renderer->Sheet.ToGuid();
    ASSERT_FALSE(sheet.IsNull()) << "the path-only reference bound no GUID";
    EXPECT_EQ(sheet, assets.ResolveAssetGuid("Smoke/Smoke.particlesheet"));
    AssetMetadata metadata;
    ASSERT_TRUE(assets.GetRegistry().TryGetAssetMetadata(sheet, metadata));
    EXPECT_EQ(metadata.Type, AssetType::ParticleSheet);
    const auto asset = std::dynamic_pointer_cast<ParticleSheetAsset>(assets.CreateAsset(metadata));
    ASSERT_NE(asset, nullptr);
    ASSERT_TRUE(asset->Load()) << asset->Error();
    EXPECT_TRUE(asset->Resolve(assets).HasLightMaps());
    std::error_code ec;
    fs::remove_all(root, ec);
}
