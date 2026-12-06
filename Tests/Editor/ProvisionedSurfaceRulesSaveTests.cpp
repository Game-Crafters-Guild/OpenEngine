// A scene whose surface rules are the provisioned defaults: the terrain extraction system places the rows again
// from the terrain's height range in each edit-mode frame, so a save writes the mark and no rule row. The scene is
// a copy of the tiled-stream fixture.

#include <gtest/gtest.h>

#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "EditorChangeNotifications.h"
#include "Engine/Rendering/RenderServices.h"
#include "FileSystem/SharedFileRead.h"
#include "PlayMode/PlayModeManager.h"
#include "Scene/SceneDocumentManager.h"
#include "Scripting/ScriptsConfig.h"
#include "SplineECS/Systems/SplineExtractionSystem.h"
#include "StagedTestPaths.h"
#include "Terrain/TerrainRule/TerrainRuleEdit.h"
#include "TerrainECS/Systems/TerrainExtractionSystem.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainModifierSystem.h"
#include "../TerrainModifierSystemTestAccess.h"
#include "TerrainECS/TerrainEntityProvisioning.h"
#include "TerrainECS/TerrainService.h"
#include "TestTempDir.h"
#include "Types/StringUtils.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace GameEngine::Editor
{
namespace
{

constexpr std::string_view kFixtureAssets = "Engine/Tests/Fixtures/TerrainTiledStream/Assets";
constexpr std::string_view kSceneInAssets = "Scenes/TiledStream.scene";
constexpr float32 kFrameSeconds = 1.0f / 60.0f;
constexpr int kEditModeFrames = 4;

constexpr std::string_view kRulesEntity = "terrain_surface_rules";
constexpr std::string_view kRuleKeyPrefix = "TerrainSurfaceRulesEffect.rule";
constexpr std::string_view kMarkSet = "TerrainSurfaceRulesEffect.provisionedDefaults = true";
constexpr std::string_view kMarkClear = "TerrainSurfaceRulesEffect.provisionedDefaults = false";
// The default rows are grass, dirt, rock and snow; condition 0 of the snow row is its height band.
constexpr uint32 kSnowRow = 3;

// The fixture's rules block in the form without rows, and in the form with rows that the reader also accepts: the
// count, the mark, and the rows placed for the nominal band 0 to 60 m.
constexpr std::string_view kFormWithoutRows = "TerrainSurfaceRulesEffect.respectClaims = false\n"
                                              "TerrainSurfaceRulesEffect.provisionedDefaults = true\n";
constexpr std::string_view kFormWithRows = "TerrainSurfaceRulesEffect.ruleCount = 4\n"
                                           "TerrainSurfaceRulesEffect.respectClaims = false\n"
                                           "TerrainSurfaceRulesEffect.provisionedDefaults = true\n"
                                           "TerrainSurfaceRulesEffect.rule0.material = 0\n"
                                           "TerrainSurfaceRulesEffect.rule0.conditionCount = 1\n"
                                           "TerrainSurfaceRulesEffect.rule0.condition0.kind = 0\n"
                                           "TerrainSurfaceRulesEffect.rule0.condition0.min = 0\n"
                                           "TerrainSurfaceRulesEffect.rule0.condition0.max = 16\n"
                                           "TerrainSurfaceRulesEffect.rule0.condition0.feather = 10\n"
                                           "TerrainSurfaceRulesEffect.rule1.material = 2\n"
                                           "TerrainSurfaceRulesEffect.rule1.conditionCount = 1\n"
                                           "TerrainSurfaceRulesEffect.rule1.condition0.kind = 0\n"
                                           "TerrainSurfaceRulesEffect.rule1.condition0.min = 18\n"
                                           "TerrainSurfaceRulesEffect.rule1.condition0.max = 27\n"
                                           "TerrainSurfaceRulesEffect.rule1.condition0.feather = 6\n"
                                           "TerrainSurfaceRulesEffect.rule2.material = 1\n"
                                           "TerrainSurfaceRulesEffect.rule2.conditionCount = 1\n"
                                           "TerrainSurfaceRulesEffect.rule2.condition0.kind = 0\n"
                                           "TerrainSurfaceRulesEffect.rule2.condition0.min = 30\n"
                                           "TerrainSurfaceRulesEffect.rule2.condition0.max = 90\n"
                                           "TerrainSurfaceRulesEffect.rule2.condition0.feather = 9\n"
                                           "TerrainSurfaceRulesEffect.rule3.material = 3\n"
                                           "TerrainSurfaceRulesEffect.rule3.conditionCount = 2\n"
                                           "TerrainSurfaceRulesEffect.rule3.condition0.kind = 2\n"
                                           "TerrainSurfaceRulesEffect.rule3.condition0.min = 51\n"
                                           "TerrainSurfaceRulesEffect.rule3.condition0.max = 100000\n"
                                           "TerrainSurfaceRulesEffect.rule3.condition0.feather = 9\n"
                                           "TerrainSurfaceRulesEffect.rule3.condition1.kind = 0\n"
                                           "TerrainSurfaceRulesEffect.rule3.condition1.min = 0\n"
                                           "TerrainSurfaceRulesEffect.rule3.condition1.max = 25\n"
                                           "TerrainSurfaceRulesEffect.rule3.condition1.feather = 8\n";
constexpr uint32 kRowCountWithRows = 4;
constexpr float32 kSnowMinWithRows = 51.0f;

std::string ReadText(const std::filesystem::path& path)
{
    std::string text;
    EXPECT_TRUE(ReadFileTextShared(path, text)) << path;
    return text;
}

// The lines of the block of the entity `entityId` in a scene file, without its header.
std::vector<std::string> EntityBlock(const std::filesystem::path& scenePath, std::string_view entityId)
{
    const std::string header = "[entity id=\"" + std::string(entityId) + "\"";
    const std::string text = ReadText(scenePath);
    std::vector<std::string> block;
    bool inBlock = false;
    for (const std::string_view line : Split(text, '\n'))
    {
        if (!line.empty() && line.front() == '[')
            inBlock = line.starts_with(header);
        else if (inBlock && !line.empty())
            block.emplace_back(line);
    }
    return block;
}

bool HasLine(const std::vector<std::string>& block, std::string_view line)
{
    return std::ranges::find(block, line) != block.end();
}

bool HasRuleLine(const std::vector<std::string>& block)
{
    return std::ranges::any_of(block, [](std::string_view line) { return line.starts_with(kRuleKeyPrefix); });
}

bool SameRows(const Components::TerrainSurfaceRulesEffect& a, const Components::TerrainSurfaceRulesEffect& b)
{
    return a.RuleCount == b.RuleCount && std::memcmp(a.Rules, b.Rules, sizeof(a.Rules)) == 0;
}

// The rules volume that terrain creation gives a new terrain of the default configuration, in a world of its own.
Components::TerrainSurfaceRulesEffect RulesOfANewTerrain()
{
    ECS::World world;
    const ECS::EntityHandle terrain = world.CreateEntity();
    const TerrainECS::TerrainProvisioningResult result =
        TerrainECS::ProvisionTerrainEntity(world, terrain, Components::Terrain{}, Components::TerrainPlanetRelief{});
    EXPECT_TRUE(result.Error.empty()) << result.Error;
    const auto* rules = result.SurfaceRulesVolume.IsValid()
                            ? world.GetComponent<Components::TerrainSurfaceRulesEffect>(result.SurfaceRulesVolume)
                            : nullptr;
    EXPECT_NE(rules, nullptr) << "terrain creation spawned no surface rules volume";
    return rules ? *rules : Components::TerrainSurfaceRulesEffect{};
}

// A copy of the fixture's scene, open for editing in the editing world of a play-mode manager in Edit, with the
// editor's engine and a rendering loop over render services that have no device.
class ProvisionedSurfaceRulesSaveTest : public ::testing::Test
{
  protected:
    // The suite's engine reads a copy of the fixture's Assets folder: the scene names its timeline by a path in it.
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (engine.IsInitialized())
            engine.Shutdown();
        s_Workspace = TestUtils::MakeUniqueTempDirectory("ge_provisioned_surface_rules_save");
        std::filesystem::copy(TestPaths::StagedRoot() / kFixtureAssets, s_Workspace / "Assets",
                              std::filesystem::copy_options::recursive);

        ScriptsConfig scripts{};
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config{};
        config.Name = "ProvisionedSurfaceRulesSaveTests";
        config.WorkspaceDirectory = s_Workspace.string();
        config.AssetDirectory = "Assets";
        config.EnableEditor = true;
        ASSERT_TRUE(engine.Initialize(config));
    }

    // The engine keeps its scripts configuration across a shutdown. The tests that follow get a default engine
    // again: the default workspace and the default scripts configuration, with asset hot reload.
    static void TearDownTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        engine.Shutdown();
        std::error_code error;
        std::filesystem::remove_all(s_Workspace, error);
        engine.SetScriptsConfig(ScriptsConfig{});
        ApplicationConfig config{};
        config.AssetDirectory = ".";
        config.WorkspaceDirectory = ".";
        config.EnableEditor = true;
        ASSERT_TRUE(engine.Initialize(config));
    }

    void SetUp() override
    {
        EngineCore& engine = EngineCore::GetInstance();
        ASSERT_TRUE(engine.IsInitialized());
        m_Scene = s_Workspace / "Assets" / kSceneInAssets;
        std::filesystem::copy_file(TestPaths::StagedRoot() / kFixtureAssets / kSceneInAssets, m_Scene,
                                   std::filesystem::copy_options::overwrite_existing);
        ASSERT_TRUE(engine.EnableRenderingLoop(&m_Render));
        ASSERT_NE(TerrainECS::TerrainService::TryGet(), nullptr) << "the engine runs no terrain service";
        m_TerrainExtraction =
            engine.GetRenderingLoop()->GetSystemManager()->GetSystem<TerrainECS::TerrainExtractionSystem>();
        ASSERT_NE(m_TerrainExtraction, nullptr);

        m_Document.SetWorld(&m_World);
        ASSERT_TRUE(m_Document.OpenSceneReplace(m_Scene));
        m_PlayMode.SetUndoRedo(&m_History);
        m_PlayMode.SetChangeNotifications(&m_Notifications);
        m_PlayMode.SetWorld(&m_World);
        m_PlayMode.ApplyEditModeSystemGating();
        ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
        ASSERT_TRUE(m_TerrainExtraction->IsEnabled()) << "the editor runs the terrain extraction system in edit mode";
    }

    void TearDown() override { EngineCore::GetInstance().DisableRenderingLoop(); }

    void RunFrames(int count)
    {
        for (int frame = 0; frame < count; ++frame)
            m_TerrainExtraction->Update(m_World, kFrameSeconds);
    }

    // Saves the document and returns the bytes of the saved file.
    std::string SaveAndRead()
    {
        EXPECT_TRUE(m_Document.Save());
        return ReadText(m_Scene);
    }

    ECS::EntityHandle RulesEntity()
    {
        ECS::EntityHandle found{};
        m_World.Query<ECS::Read<Components::TerrainSurfaceRulesEffect>>().Each(
            [&found](ECS::EntityHandle entity, const Components::TerrainSurfaceRulesEffect&) { found = entity; });
        return found;
    }

    Components::TerrainSurfaceRulesEffect Rules()
    {
        const auto* rules = m_World.GetComponent<Components::TerrainSurfaceRulesEffect>(RulesEntity());
        EXPECT_NE(rules, nullptr) << "the scene has no surface rules";
        return rules ? *rules : Components::TerrainSurfaceRulesEffect{};
    }

    // Writes the fixture's rules block in the form with rows. A checkout can hold the fixture with CRLF line ends, so
    // the search reads the text with LF line ends, as the scene writer writes them.
    void WriteTheFormWithRows()
    {
        std::string text = ReplaceAll(ReadText(m_Scene), "\r\n", "\n");
        const size_t at = text.find(kFormWithoutRows);
        ASSERT_NE(at, std::string::npos) << "the fixture's rules block is not the mark with no rows";
        text.replace(at, kFormWithoutRows.size(), kFormWithRows);
        std::ofstream(m_Scene, std::ios::binary) << text;
    }

    static std::filesystem::path s_Workspace;
    std::filesystem::path m_Scene;
    Engine::Renderer::RenderServices m_Render;
    ECS::World m_World;
    SceneDocumentManager m_Document;
    EditorChangeNotifications m_Notifications;
    UndoRedoService m_History;
    PlayModeManager m_PlayMode;
    ECS::ISystem* m_TerrainExtraction = nullptr;
};

std::filesystem::path ProvisionedSurfaceRulesSaveTest::s_Workspace;

} // namespace

TEST_F(ProvisionedSurfaceRulesSaveTest, ASaveAfterEditModeFramesWritesTheMarkAndNoRuleRow)
{
    RunFrames(kEditModeFrames);
    SaveAndRead();

    const std::vector<std::string> saved = EntityBlock(m_Scene, kRulesEntity);
    ASSERT_FALSE(saved.empty()) << "the saved scene has no rules block";
    EXPECT_TRUE(HasLine(saved, kMarkSet));
    EXPECT_FALSE(HasRuleLine(saved)) << "a save wrote rows that the terrain's height range places";
}

TEST_F(ProvisionedSurfaceRulesSaveTest, SavesWithNoEditWriteTheSameBytesAfterAnyNumberOfFrames)
{
    const float32 snowMinAtOpen = Rules().Rules[kSnowRow].Conditions[0].Min;
    const std::string atOpen = SaveAndRead();
    RunFrames(kEditModeFrames);
    ASSERT_NE(Rules().Rules[kSnowRow].Conditions[0].Min, snowMinAtOpen) << "the frames did not place the rows again";
    const std::string afterFrames = SaveAndRead();
    RunFrames(2 * kEditModeFrames);
    const std::string afterMoreFrames = SaveAndRead();

    EXPECT_TRUE(afterFrames == atOpen) << "the frames changed the saved file";
    EXPECT_TRUE(afterMoreFrames == afterFrames) << "more frames changed the saved file";
}

TEST_F(ProvisionedSurfaceRulesSaveTest, TheMarkWithNoRowsLoadsTheRowsOfANewTerrainAndPlacesTheRowsOfTheFormWithRows)
{
    ASSERT_FALSE(m_Document.GetLastLoadDegraded().has_value());
    const Components::TerrainSurfaceRulesEffect atOpen = Rules();
    EXPECT_TRUE(atOpen.ProvisionedDefaults);
    EXPECT_TRUE(SameRows(atOpen, RulesOfANewTerrain())) << "before the first frame the rows are not a new terrain's";

    RunFrames(1);
    const Components::TerrainSurfaceRulesEffect placed = Rules();
    WriteTheFormWithRows();
    ASSERT_TRUE(m_Document.OpenSceneReplace(m_Scene));
    RunFrames(1);
    const Components::TerrainSurfaceRulesEffect placedFromRows = Rules();

    EXPECT_TRUE(placed.ProvisionedDefaults);
    EXPECT_TRUE(SameRows(placed, placedFromRows)) << "the two forms of the file place other rows";
}

TEST_F(ProvisionedSurfaceRulesSaveTest, AnEditedRuleClearsTheMarkAndItsRowsAreSavedAndReadBack)
{
    RunFrames(kEditModeFrames);
    constexpr float32 kEditedSnowMin = 120.5f;
    const RuleEditTarget target{.World = &m_World,
                                .Entity = RulesEntity(),
                                .Notifications = &m_Notifications,
                                .Undo = &m_History};
    EditRules(target, "Edit Snow Min", [](Components::TerrainSurfaceRulesEffect& effect) {
        effect.Rules[kSnowRow].Conditions[0].Min = kEditedSnowMin;
    });
    const Components::TerrainSurfaceRulesEffect edited = Rules();
    ASSERT_FALSE(edited.ProvisionedDefaults);
    SaveAndRead();

    const std::vector<std::string> saved = EntityBlock(m_Scene, kRulesEntity);
    EXPECT_TRUE(HasLine(saved, kMarkClear));
    EXPECT_TRUE(HasLine(saved, "TerrainSurfaceRulesEffect.rule3.condition0.min = 120.5"));

    ASSERT_TRUE(m_Document.OpenSceneReplace(m_Scene));
    const Components::TerrainSurfaceRulesEffect reopened = Rules();
    EXPECT_FALSE(reopened.ProvisionedDefaults);
    EXPECT_TRUE(SameRows(reopened, edited)) << "the saved rows read back as other rows";
}

TEST_F(ProvisionedSurfaceRulesSaveTest, AFileSavedWithTheMarkAndRowsLoadsWithNoSkipAndNoError)
{
    WriteTheFormWithRows();
    ASSERT_TRUE(m_Document.OpenSceneReplace(m_Scene));

    EXPECT_FALSE(m_Document.GetLastLoadFailure().has_value());
    EXPECT_FALSE(m_Document.GetLastLoadDegraded().has_value()) << "the load skipped a line of the rules block";
    const Components::TerrainSurfaceRulesEffect loaded = Rules();
    EXPECT_TRUE(loaded.ProvisionedDefaults);
    EXPECT_EQ(loaded.RuleCount, kRowCountWithRows);
    EXPECT_EQ(loaded.Rules[kSnowRow].Conditions[0].Min, kSnowMinWithRows) << "the file's rows did not load";
}

// The fixture's composed range on its 16 m grid lies within the same composition on a 4 m grid (-5.198 m to
// 208.852 m) and misses its top and bottom by at most 8 m: half the 16 m step at a slope of 45 degrees.
TEST_F(ProvisionedSurfaceRulesSaveTest, TheFixturesComposedRangeLiesWithinItsKnownGround)
{
    constexpr float32 kKnownLowestMeters = -5.198f;
    constexpr float32 kKnownHighestMeters = 208.852f;
    constexpr float32 kPrintedDigits = 0.001f;
    constexpr float32 kHalfStepRiseMeters = 8.0f;
    auto* systems = EngineCore::GetInstance().GetRenderingLoop()->GetSystemManager();
    auto* hierarchy = systems->GetSystem<Engine::Renderer::TransformHierarchySystem>();
    auto* splines = systems->GetSystem<SplineECS::SplineExtractionSystem>();
    auto* modifiers = systems->GetSystem<TerrainECS::TerrainModifierSystem>();
    ASSERT_NE(hierarchy, nullptr);
    ASSERT_NE(splines, nullptr);
    ASSERT_NE(modifiers, nullptr);

    // The rendering loop of this suite has no device, so the extraction system makes no tile set: the test makes it
    // from the terrain as the extraction system does.
    auto& service = *TerrainECS::TerrainService::TryGet();
    ECS::EntityHandle terrainEntity{};
    m_World.Query<ECS::Read<Components::Terrain>>().Each(
        [&terrainEntity](ECS::EntityHandle entity, const Components::Terrain&) { terrainEntity = entity; });
    ASSERT_TRUE(terrainEntity.IsValid());
    const Components::Terrain terrain = *m_World.GetComponent<Components::Terrain>(terrainEntity);
    const TerrainECS::TiledTerrainHandle handle = service.CreateTiledTerrain(service.BuildTiledTerrainConfig(
        terrain, "Tiled Stream Terrain", TerrainECS::ResolveGeneratedNoiseRelief(m_World)));
    auto* written = m_World.GetComponentForWrite<Components::Terrain>(terrainEntity);
    written->TiledTerrainHandle = handle.Index;
    written->TiledTerrainGeneration = handle.Generation;
    for (int frame = 0; frame < 2; ++frame)
    {
        hierarchy->Update(m_World, kFrameSeconds);
        splines->Update(m_World, kFrameSeconds);
        modifiers->Update(m_World, kFrameSeconds);
    }
    const TerrainECS::TiledTerrainData* tiled = service.GetTiledTerrainData(handle);
    ASSERT_NE(tiled, nullptr);
    ASSERT_NE(tiled->ComposedGroundKey, 0u) << "the modifier updates did not evaluate the composed range";
    EXPECT_EQ(TerrainECS::TerrainModifierSystemTestAccess::ComposedRangeStride(tiled->Config), 16u)
        << "the 8 m bound is half of a 16 m step";

    const float32 lowest = tiled->ComposedGroundNormalizedRange.Min * terrain.HeightScale;
    const float32 highest = tiled->ComposedGroundNormalizedRange.Max * terrain.HeightScale;
    EXPECT_GE(lowest, kKnownLowestMeters - kPrintedDigits) << "the grid found ground below the known ground";
    EXPECT_LE(highest, kKnownHighestMeters + kPrintedDigits) << "the grid found ground above the known ground";
    EXPECT_LE(lowest, kKnownLowestMeters + kHalfStepRiseMeters) << "the grid misses the bottom by more than its bound";
    EXPECT_GE(highest, kKnownHighestMeters - kHalfStepRiseMeters) << "the grid misses the top by more than its bound";
}

} // namespace GameEngine::Editor
