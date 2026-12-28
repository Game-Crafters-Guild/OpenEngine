// Another program, such as a pull, changes a terrain data file of the open scene while the editor has unsaved strokes
// on that terrain. The strokes stay, and a save replaces the file only after an answer of the user.
#include <gtest/gtest.h>

#include "../TerrainZoneTexelTestAccess.h"
#include "EditorChangeNotifications.h"
#include "SaveSceneAsDialog.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"
#include "ScopedEditorUserDataRoot.h"
#include "ScopedProjectSource.h"
#include "ScopedReadOnlyFile.h"
#include "ScopedUnreadableFile.h"
#include "SharedEditorEngineTest.h"
#include "TestTempDir.h"
#include "ZoneFileReport.h"

#include "AssetCore/GUID.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Name.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "TerrainECS/Planet/PlanetSculptDab.h"
#include "TerrainECS/TerrainService.h"
#include "TerrainECS/TerrainZonePayload.h"
#include "Types/PathUtils.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace
{
using namespace GameEngine;
namespace fs = std::filesystem;
using TerrainECS::TerrainService;
using TerrainECS::TerrainZonePayload;

constexpr uint32 kFaceSamples = 1025;

std::string ReadText(const fs::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

TerrainZonePayload Ground(float32 height, uint32 texels = 8)
{
    TerrainZonePayload payload;
    payload.Allocate(TerrainECS::ZonePayloadFormat::SculptOffsetR32F, texels, texels);
    TestZoneTexels::Fill<float32>(payload, height);
    return payload;
}

// The first height in the zone file `file`; empty when it does not read as terrain data.
std::optional<float32> HeightIn(const fs::path& file)
{
    const std::string bytes = ReadText(file);
    TerrainZonePayload payload;
    if (!TerrainECS::DecodeZonePayload(reinterpret_cast<const uint8*>(bytes.data()), bytes.size(), payload))
        return std::nullopt;
    return TestZoneTexels::Offset(std::as_const(payload), 0);
}

// Another program writes `file`. The write time of the file is new also on a disk with a coarse clock.
void WriteByAnotherProgram(const fs::path& file, const std::string& bytes)
{
    const fs::file_time_type before = fs::last_write_time(file);
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
    fs::last_write_time(file, before + std::chrono::seconds(2));
}

void WriteGroundByAnotherProgram(const fs::path& file, float32 height)
{
    const std::vector<uint8> bytes = TerrainECS::EncodeZonePayload(Ground(height));
    WriteByAnotherProgram(file, {bytes.begin(), bytes.end()});
}

// The project has the saved scene Levels/House.scene with the Hand Sculpt "Hill", whose ground has the height 1. The
// scene is open in the editor.
class SceneSaveChangedTerrainTests : public EditorTesting::SharedEditorEngineTest
{
protected:
    void SetUp() override
    {
        if (TerrainService::IsInitialized())
            TerrainService::Shutdown();
        TerrainService::Initialize();
        fs::create_directories(m_House.parent_path());
        ASSERT_NO_FATAL_FAILURE(m_Source.Open(m_Project));
        m_Controller.AttachToRoot(m_Root, m_World, m_Notifications, nullptr);
        m_Hill = MakeZone(m_World, "Hill", 1.0f);
        ASSERT_TRUE(Document().SaveAs(m_House)) << Document().GetLastSaveFailure().value_or("");
        m_HillFile = FileOf(ZoneOf(m_World, m_Hill).PayloadRef.ToGuid());
        ASSERT_EQ(HeightIn(m_HillFile), std::optional(1.0f));
    }

    void TearDown() override
    {
        // The service outlives a test. Strokes that stay there are unsaved work for the next test class.
        TerrainService::Shutdown();
        TerrainService::Initialize();
    }

    Editor::SceneDocumentManager& Document() { return *m_Controller.GetDocument(); }

    static fs::path FileOf(const GUID& guid)
    {
        AssetMetadata meta{};
        EngineCore::GetInstance().GetAssetManager().GetRegistry().TryGetAssetMetadata(guid, meta);
        return meta.Path;
    }

    static const Components::TerrainSculptZone& ZoneOf(ECS::World& world, ECS::EntityHandle entity)
    {
        return *world.GetComponent<Components::TerrainSculptZone>(entity);
    }

    static ECS::EntityHandle MakeZone(ECS::World& world, const char* name, float32 height)
    {
        const GUID payload = GUID::Generate();
        Components::TerrainSculptZone zone{};
        zone.ExtentX = 16.0f;
        zone.ExtentZ = 16.0f;
        zone.PayloadRef.Set(payload);
        const ECS::EntityHandle entity = world.CreateEntity();
        world.AddComponentImmediate(entity, Components::MakeName(name));
        world.AddComponentImmediate(entity, Components::Transform{});
        world.AddComponentImmediate(entity, zone);
        TerrainService::Get().SetZonePayload(payload, Ground(height));
        return entity;
    }

    // Unsaved strokes give the whole ground of `zone` the height `height`. They begin from the file, as the brush does.
    static void Stroke(ECS::World& world, ECS::EntityHandle zone, float32 height)
    {
        const GUID payload = ZoneOf(world, zone).PayloadRef.ToGuid();
        ASSERT_NE(TerrainService::Get().ResolveZonePayload(payload), nullptr);
        TerrainService::Get().SetZonePayload(payload, Ground(height));
    }
    void StrokeHill(float32 height) { Stroke(m_World, m_Hill, height); }

    void FindHill()
    {
        m_Hill = {};
        m_World.Query<ECS::Read<Components::TerrainSculptZone>>().Each(
            [this](ECS::EntityHandle zone, const Components::TerrainSculptZone&) { m_Hill = zone; });
    }

    // The world has the hill of another scene now.
    void StrokeTheHillThatAnotherProgramChanges()
    {
        FindHill();
        ASSERT_TRUE(m_Hill.IsValid());
        ASSERT_NO_FATAL_FAILURE(StrokeHill(3.0f));
        WriteGroundByAnotherProgram(m_HillFile, 7.0f);
    }

    // Writes the scene Levels/Village.scene, which has House.scene as a subscene.
    fs::path WriteVillage() const
    {
        const fs::path village = m_House.parent_path() / "Village.scene";
        std::ofstream(village, std::ios::binary)
            << "[scene name=\"Village\" version=1]\n[resource id=\"house\" path=\"" << PathToUtf8(m_House)
            << "\"]\n[subscene id=\"first\" source=\"house\"]\nenabled = true\n";
        return village;
    }

    // Saves as `name` beside the scene.
    void SaveInTheDialog(const std::string& name)
    {
        EditorTesting::SaveInTheDialog(m_Root, m_House.parent_path() / (name + ".scene"));
    }

    // Strokes on the hill, while its file does not read, and an autosave of them.
    void BackUpStrokesWithoutTheFile()
    {
        const GUID payload = ZoneOf(m_World, m_Hill).PayloadRef.ToGuid();
        ASSERT_EQ(TerrainService::Get().ResolveZonePayload(payload), nullptr);
        TerrainService::Get().SetZonePayload(payload, Ground(3.0f));
        ASSERT_EQ(Document().SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    }

    // Strokes on flat ground while the project has no file for the hill. The same file then comes back with the identity
    // and the time that the editor noted at the save, as from the recycle bin.
    void StrokeFlatGroundWhileTheHillFileIsAway()
    {
        const GUID payload = ZoneOf(m_World, m_Hill).PayloadRef.ToGuid();
        AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
        AssetMetadata listed{};
        ASSERT_TRUE(registry.TryGetAssetMetadata(payload, listed));
        const fs::path away = m_Project / "Hill.away";
        fs::rename(m_HillFile, away);
        registry.UnregisterAsset(payload);

        TerrainService& service = TerrainService::Get();
        service.ClearZonePayloads();
        ASSERT_EQ(service.ResolveZonePayload(payload), nullptr);
        ASSERT_NE(service.FindZonePayloadFile(payload), nullptr) << "control: the note of the save stays";
        service.EnsureZonePayload(payload, TerrainECS::ZonePayloadFormat::SculptOffsetR32F, 8, 8);
        service.SetZonePayload(payload, Ground(3.0f));

        fs::rename(away, m_HillFile);
        registry.RegisterAssetMetadata(listed);
    }

    // The scene opens after a crash, and the person restores the backup.
    void ExpectARestoreKeepsTheHillFile(const std::string& bytes)
    {
        const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_House);
        ASSERT_EQ(scan.LivePayloads.size(), 1u);
        const Editor::SceneRecoveryResolution restore =
            Editor::ResolveRecoveryDecision(scan, Editor::SceneBackupChoice::Restore);
        EXPECT_EQ(ReadText(m_HillFile), bytes) << "the restore wrote the strokes over the ground in the file";

        // The strokes are in the scene that the restore made beside this one.
        ASSERT_NE(restore.DocumentPath, m_House);
        ASSERT_TRUE(Document().OpenSceneReplace(restore.DocumentPath));
        FindHill();
        ASSERT_TRUE(m_Hill.IsValid());
        EXPECT_FLOAT_EQ(ShownHeight(m_Hill), 3.0f);
    }

    void ReportHill() { TestUtils::ReportZoneFile(m_World, ZoneOf(m_World, m_Hill).PayloadRef.ToGuid()); }

    // The height that the editor shows for `zone`.
    float32 ShownHeight(ECS::EntityHandle zone)
    {
        const TerrainZonePayload* payload =
            TerrainService::Get().ResolveZonePayload(ZoneOf(m_World, zone).PayloadRef.ToGuid());
        return payload ? TestZoneTexels::Offset(*payload, 0) : -1.0f;
    }

    std::string QuestionText()
    {
        const auto* message = dynamic_cast<const Label*>(m_Root.FindById("scene-save-changes-message"_sid));
        return message ? message->GetText() : std::string();
    }

    // The planet "Home" with one unsaved dab.
    ECS::EntityHandle MakePlanet()
    {
        Components::Terrain terrain{};
        terrain.Domain = Components::TerrainDomain::Spherical;
        terrain.PlanetRadius = 2000.0f;
        terrain.TerrainDataGeneration = 1; // the saver finds a provisioned terrain only
        const ECS::EntityHandle planet = m_World.CreateEntity();
        m_World.AddComponentImmediate(planet, Components::MakeName("Home"));
        m_World.AddComponentImmediate(planet, Components::Transform{});
        m_World.AddComponentImmediate(planet, terrain);
        Dab(planet, 0.2f);
        return planet;
    }

    static void Dab(ECS::EntityHandle planet, float32 x)
    {
        TerrainService::Get().ApplyPlanetSculptDab(planet, kFaceSamples,
                                                   TerrainECS::PlanetSculptDab({x, 1.0f, 0.1f}, 0.05f, 2.0f));
    }

    // Saves a planet, and another program writes its file. Returns the file.
    fs::path SavePlanetThatAnotherProgramChanges(ECS::EntityHandle& planet)
    {
        planet = MakePlanet();
        EXPECT_TRUE(Document().Save());
        const fs::path file = FileOf(m_World.GetComponent<Components::Terrain>(planet)->HeightLayerGuid.ToGuid());
        WriteByAnotherProgram(file, "the sculpt of another program");
        return file;
    }

    const TestUtils::ScopedTempDir m_Folder{TestUtils::MakeUniqueTempDirectory("ge_changed_terrain")};
    const fs::path m_Project = m_Folder.Path() / "Project";
    const fs::path m_House = m_Project / "Assets" / "Levels" / "House.scene";
    const ScopedEditorUserDataRoot m_UserData{m_Folder.Path() / "UserData"}; // the recent scenes
    EditorTesting::ScopedProjectSource m_Source;
    ECS::World m_World;
    Editor::EditorChangeNotifications m_Notifications;
    UIElement m_Root{"TestRoot"};
    Editor::SceneEditorController m_Controller;
    ECS::EntityHandle m_Hill;
    fs::path m_HillFile;
};

TEST_F(SceneSaveChangedTerrainTests, AReportOfAChangedFileKeepsTheUnsavedStrokes)
{
    ASSERT_NO_FATAL_FAILURE(StrokeHill(3.0f));
    WriteGroundByAnotherProgram(m_HillFile, 7.0f);
    ReportHill();
    EXPECT_FLOAT_EQ(ShownHeight(m_Hill), 3.0f);
    EXPECT_TRUE(TerrainService::Get().AnyZonePayloadNeedsSave());
}

TEST_F(SceneSaveChangedTerrainTests, ASaveReplacesAChangedZoneFileOnlyWhenTheCallerSaysSo)
{
    ASSERT_NO_FATAL_FAILURE(StrokeHill(3.0f));
    WriteGroundByAnotherProgram(m_HillFile, 7.0f);
    const std::string scene = ReadText(m_House);

    EXPECT_FALSE(Document().Save());
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(7.0f)) << "the save replaced the change of the other program";
    EXPECT_EQ(ReadText(m_House), scene);
    EXPECT_NE(Document().GetLastSaveFailure().value_or("").find("\"Hill\""), std::string::npos)
        << Document().GetLastSaveFailure().value_or("no text");

    EXPECT_TRUE(Document().Save(Editor::DegradedSavePolicy::SaveAnyway));
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(3.0f));
    ASSERT_NO_FATAL_FAILURE(StrokeHill(4.0f));
    EXPECT_TRUE(Document().Save()) << "the file is now the one that the editor wrote";
}

// The file has the marks of a merge that is not done. The brush paints nothing there, so this is for a payload that
// other code makes.
TEST_F(SceneSaveChangedTerrainTests, ASaveDoesNotReplaceAZoneFileThatDidNotRead)
{
    WriteByAnotherProgram(m_HillFile, "<<<<<<< HEAD");
    ReportHill();
    const GUID payload = ZoneOf(m_World, m_Hill).PayloadRef.ToGuid();
    ASSERT_EQ(TerrainService::Get().ResolveZonePayload(payload), nullptr);
    ASSERT_EQ(TerrainService::Get().FindZonePayloadFile(payload), nullptr) << "control: the editor read no such file";
    TerrainService::Get().EnsureZonePayload(payload, TerrainECS::ZonePayloadFormat::SculptOffsetR32F, 8, 8);

    EXPECT_FALSE(Document().Save());
    EXPECT_EQ(ReadText(m_HillFile), "<<<<<<< HEAD");
}

// The size and the time of the file are the ones that an earlier read noted.
TEST_F(SceneSaveChangedTerrainTests, ASaveDoesNotReplaceAZoneFileWhoseLastReadFailed)
{
    const fs::file_time_type noted = fs::last_write_time(m_HillFile);
    const std::string unreadable(static_cast<size_t>(fs::file_size(m_HillFile)), '<');
    std::ofstream(m_HillFile, std::ios::binary) << unreadable;
    fs::last_write_time(m_HillFile, noted);
    TerrainService::Get().ClearZonePayloads();
    const GUID payload = ZoneOf(m_World, m_Hill).PayloadRef.ToGuid();
    ASSERT_NE(TerrainService::Get().FindZonePayloadFile(payload), nullptr) << "control: the note stays";
    ASSERT_EQ(TerrainService::Get().ResolveZonePayload(payload), nullptr);
    TerrainService::Get().EnsureZonePayload(payload, TerrainECS::ZonePayloadFormat::SculptOffsetR32F, 8, 8);

    EXPECT_FALSE(Document().Save());
    EXPECT_EQ(ReadText(m_HillFile), unreadable);
}

TEST_F(SceneSaveChangedTerrainTests, ASaveDoesNotReplaceAZoneFileThatCameBackAfterTheStrokesBegan)
{
    ASSERT_NO_FATAL_FAILURE(StrokeFlatGroundWhileTheHillFileIsAway());
    EXPECT_FALSE(Document().Save());
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(1.0f));
}

TEST_F(SceneSaveChangedTerrainTests, ASaveDoesNotReplaceAChangedSculptFile)
{
    ECS::EntityHandle planet;
    const fs::path file = SavePlanetThatAnotherProgramChanges(planet);
    Dab(planet, 0.4f);
    EXPECT_FALSE(Document().Save());
    EXPECT_EQ(ReadText(file), "the sculpt of another program");
    EXPECT_NE(Document().GetLastSaveFailure().value_or("").find("\"Home\""), std::string::npos)
        << Document().GetLastSaveFailure().value_or("no text");
}

TEST_F(SceneSaveChangedTerrainTests, ASaveOfAnEmptiedSculptDoesNotDeleteAChangedSculptFile)
{
    ECS::EntityHandle planet;
    const fs::path file = SavePlanetThatAnotherProgramChanges(planet);
    TerrainService::Get().ClearPlanetPageLayer(planet);
    EXPECT_FALSE(Document().Save());
    EXPECT_EQ(ReadText(file), "the sculpt of another program");
}

TEST_F(SceneSaveChangedTerrainTests, ASaveAsKeepsTheStrokesAndTheChangedFile)
{
    ASSERT_NO_FATAL_FAILURE(StrokeHill(3.0f));
    WriteGroundByAnotherProgram(m_HillFile, 7.0f);
    ASSERT_TRUE(Document().SaveAs(m_House.parent_path() / "Mine.scene"));
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(7.0f));
    EXPECT_EQ(HeightIn(FileOf(ZoneOf(m_World, m_Hill).PayloadRef.ToGuid())), std::optional(3.0f));
}

// A component that was copied before a Save As names the file of the first scene. A save writes the file of the new
// scene.
TEST_F(SceneSaveChangedTerrainTests, ASaveAfterThePasteOfAnOlderComponentDoesNotReplaceTheChangedFileOfTheNewScene)
{
    const Components::TerrainSculptZone copied = ZoneOf(m_World, m_Hill);
    ASSERT_TRUE(Document().SaveAs(m_House.parent_path() / "Mine.scene"));
    const fs::path mine = FileOf(ZoneOf(m_World, m_Hill).PayloadRef.ToGuid());
    ASSERT_NE(mine, m_HillFile);
    m_World.AddComponentImmediate(m_Hill, copied);
    ASSERT_NO_FATAL_FAILURE(StrokeHill(3.0f));
    WriteGroundByAnotherProgram(mine, 7.0f);

    EXPECT_FALSE(Document().Save());
    EXPECT_EQ(HeightIn(mine), std::optional(7.0f));
}

// A Save As writes the strokes on a subscene into the file that the subscene names.
TEST_F(SceneSaveChangedTerrainTests, ASaveAsDoesNotReplaceTheChangedFileOfASubscene)
{
    ASSERT_TRUE(Document().OpenSceneReplace(WriteVillage()));
    ASSERT_NO_FATAL_FAILURE(StrokeTheHillThatAnotherProgramChanges());

    const fs::path mine = m_House.parent_path() / "Mine.scene";
    EXPECT_FALSE(Document().SaveAs(mine));
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(7.0f));
    EXPECT_FALSE(fs::exists(mine));
    EXPECT_NE(Document().GetLastSaveFailure().value_or("").find("\"Hill\""), std::string::npos)
        << Document().GetLastSaveFailure().value_or("no text");
}

// Nobody can answer a question. The file of a subscene has no other place for the strokes, so the save writes the scene
// without them and says so. A second save makes no second scene file.
TEST_F(SceneSaveChangedTerrainTests, WithoutAScreenTheSceneIsSavedWithoutTheStrokesForAChangedFileOfASubscene)
{
    const fs::path village = WriteVillage();
    ASSERT_TRUE(Document().OpenSceneReplace(village));
    ASSERT_NO_FATAL_FAILURE(StrokeTheHillThatAnotherProgramChanges());
    const auto addToTheScene = [this](const char* name)
    {
        m_World.AddComponentImmediate(m_World.CreateEntity(), Components::MakeName(name));
        m_Controller.MarkSceneDirty();
    };
    const auto save = [this]
    {
        const std::string text = m_Controller.SaveAllWithoutAScreen({});
        EXPECT_NE(text.find("the strokes on \"Hill\" were not saved: another program changed"), std::string::npos)
            << text;
        EXPECT_NE(text.find(PathToUtf8(m_HillFile.filename())), std::string::npos) << text;
        EXPECT_EQ(HeightIn(m_HillFile), std::optional(7.0f)) << "the save replaced the change of the other program";
        EXPECT_TRUE(m_Controller.IsSceneDirty()) << "the strokes are in no file";
        return text;
    };

    addToTheScene("Lamp");
    save();
    EXPECT_NE(ReadText(village).find("Lamp"), std::string::npos) << "the scene is not saved";
    save();
    const fs::path recovered = village.parent_path() / "Village (Recovered).scene";
    EXPECT_FALSE(fs::exists(recovered)) << "a new scene file does not help";

    // Another program changes the scene file too, so the scene goes beside it.
    std::ofstream(village, std::ios::binary | std::ios::app) << "\n";
    const std::string changedScene = ReadText(village);
    addToTheScene("Bench");
    EXPECT_NE(save().find("Village (Recovered).scene"), std::string::npos);
    EXPECT_EQ(ReadText(village), changedScene);
    EXPECT_NE(ReadText(recovered).find("Bench"), std::string::npos) << "the scene is not saved";
    save();
    EXPECT_FALSE(fs::exists(village.parent_path() / "Village (Recovered) (Recovered).scene"));
    EXPECT_FALSE(fs::exists(village.parent_path() / "Village (Recovered 2).scene"));
}

// The strokes for a changed file of the scene itself go with the scene into a new one.
TEST_F(SceneSaveChangedTerrainTests, WithoutAScreenTheStrokesForAChangedFileOfTheSceneGoIntoANewScene)
{
    ASSERT_NO_FATAL_FAILURE(StrokeHill(3.0f));
    WriteGroundByAnotherProgram(m_HillFile, 7.0f);

    const std::string text = m_Controller.SaveAllWithoutAScreen({});
    EXPECT_NE(text.find("House (Recovered).scene', because a save of 'House.scene' must ask first"), std::string::npos)
        << text;
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(7.0f)) << "the save replaced the change of the other program";
    EXPECT_EQ(HeightIn(FileOf(ZoneOf(m_World, m_Hill).PayloadRef.ToGuid())), std::optional(3.0f));
    EXPECT_FALSE(m_Controller.ClosingProjectLosesWork());
}

// Without a path, Save Scene opens Save As. The added scene keeps its terrain files, so no other name helps.
TEST_F(SceneSaveChangedTerrainTests, ASaveAsOfASceneWithoutANameAsksBeforeItReplacesChangedTerrain)
{
    Document().NewSceneUntitled(nullptr);
    ASSERT_TRUE(Document().LoadSceneAdditive(m_House));
    ASSERT_NO_FATAL_FAILURE(StrokeTheHillThatAnotherProgramChanges());
    int quits = 0;
    int stays = 0;
    m_Controller.PromptSaveBefore("quitting", [&quits](bool) { ++quits; }, [&stays]() { ++stays; });
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));

    ASSERT_NO_FATAL_FAILURE(SaveInTheDialog("Mine"));
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_NE(QuestionText().find("\"Hill\""), std::string::npos) << QuestionText();
    EXPECT_EQ(QuestionText().find("Revert"), std::string::npos) << "this scene has no file: " << QuestionText();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveAs");
    ASSERT_NO_FATAL_FAILURE(SaveInTheDialog("Mine"));
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(7.0f));
    EXPECT_EQ(quits + stays, 0);

    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", nullptr));
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(3.0f)) << "Replace wrote nothing";
    EXPECT_TRUE(fs::exists(m_House.parent_path() / "Mine.scene"));
    EXPECT_FALSE(m_Controller.IsSceneDirty());
    EXPECT_EQ(quits, 1) << "the quit waits for the save";
    EXPECT_EQ(stays, 0);
}

TEST_F(SceneSaveChangedTerrainTests, CancelOfTheQuestionInSaveAsEndsTheQuitThatWaitsForTheSave)
{
    Document().NewSceneUntitled(nullptr);
    ASSERT_TRUE(Document().LoadSceneAdditive(m_House));
    ASSERT_NO_FATAL_FAILURE(StrokeTheHillThatAnotherProgramChanges());
    int quits = 0;
    int stays = 0;
    m_Controller.PromptSaveBefore("quitting", [&quits](bool) { ++quits; }, [&stays]() { ++stays; });
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    ASSERT_NO_FATAL_FAILURE(SaveInTheDialog("Mine"));

    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", nullptr));
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty());
    EXPECT_EQ(stays, 1);
    EXPECT_EQ(quits, 0);
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(7.0f));
}

// No file can hold a scene that was added with its subscene, so the save stops. The strokes are safe in their file.
TEST_F(SceneSaveChangedTerrainTests, AReplaceWritesTheStrokesOfASceneThatNoFileCanHold)
{
    const fs::path village = WriteVillage();
    Document().NewSceneUntitled(nullptr);
    ASSERT_TRUE(Document().LoadSceneAdditive(village));
    ASSERT_NO_FATAL_FAILURE(StrokeTheHillThatAnotherProgramChanges());

    m_Controller.RequestSaveScene();
    ASSERT_NO_FATAL_FAILURE(SaveInTheDialog("Mine"));
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", nullptr));
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "notice");
    EXPECT_FALSE(fs::exists(m_House.parent_path() / "Mine.scene"));
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(3.0f));
}

// The save writes the terrain files before the scene file, and no file can hold a scene that was added with its
// subscene.
TEST_F(SceneSaveChangedTerrainTests, AStoppedSaveSaysThatTheTerrainFilesHaveTheStrokes)
{
    const fs::path village = WriteVillage();
    const fs::path mine = m_House.parent_path() / "Mine.scene";
    Document().NewSceneUntitled(nullptr);
    ASSERT_TRUE(Document().LoadSceneAdditive(village));
    constexpr std::string_view terrain = "The terrain files that this save wrote already have your strokes.";
    ASSERT_FALSE(Document().SaveAs(mine));
    EXPECT_EQ(Document().GetLastSaveFailure()->find(terrain), std::string::npos) << *Document().GetLastSaveFailure();

    FindHill();
    ASSERT_NO_FATAL_FAILURE(StrokeHill(3.0f));
    ASSERT_FALSE(Document().SaveAs(mine));
    EXPECT_NE(Document().GetLastSaveFailure()->find(terrain), std::string::npos) << *Document().GetLastSaveFailure();
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(3.0f));
}

// The save stops at the first terrain file that it cannot write. Which of two files comes first is not fixed, so each
// one is read-only once.
TEST_F(SceneSaveChangedTerrainTests, ASaveThatStopsBetweenTwoTerrainFilesDoesNotSayThatTheyHaveTheStrokes)
{
    const ECS::EntityHandle rise = MakeZone(m_World, "Rise", 1.0f);
    ASSERT_TRUE(Document().Save()) << Document().GetLastSaveFailure().value_or("");
    const fs::path riseFile = FileOf(ZoneOf(m_World, rise).PayloadRef.ToGuid());

    int oneFileWritten = 0;
    for (const fs::path& readOnlyFile : {m_HillFile, riseFile})
    {
        ASSERT_NO_FATAL_FAILURE(StrokeHill(3.0f));
        ASSERT_NO_FATAL_FAILURE(Stroke(m_World, rise, 3.0f));
        {
            const TestUtils::ScopedReadOnlyFile readOnly(readOnlyFile);
            ASSERT_FALSE(Document().Save());
        }
        const std::string text = Document().GetLastSaveFailure().value_or("");
        EXPECT_EQ(text.find("already have your strokes"), std::string::npos) << text;
        oneFileWritten += HeightIn(m_HillFile) != HeightIn(riseFile);
        ASSERT_NO_FATAL_FAILURE(StrokeHill(1.0f));
        ASSERT_NO_FATAL_FAILURE(Stroke(m_World, rise, 1.0f));
        ASSERT_TRUE(Document().Save()) << Document().GetLastSaveFailure().value_or("");
    }
    EXPECT_EQ(oneFileWritten, 1);
}

TEST_F(SceneSaveChangedTerrainTests, ASaveAsksBeforeItReplacesChangedTerrain)
{
    ASSERT_NO_FATAL_FAILURE(StrokeHill(3.0f));
    WriteGroundByAnotherProgram(m_HillFile, 7.0f);

    m_Controller.RequestSaveScene();
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_NE(QuestionText().find("\"Hill\""), std::string::npos) << QuestionText();
    EXPECT_NE(QuestionText().find("Assets/Levels/House_Zones/"), std::string::npos) << "other letters: " << QuestionText();
    EXPECT_NE(QuestionText().find("Save As... keeps both"), std::string::npos) << QuestionText();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", nullptr));
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(7.0f)) << "Cancel wrote the file";

    // Enter chooses the same button as "save".
    m_Controller.RequestSaveScene();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("save", nullptr));
    EXPECT_EQ(m_Controller.GetActiveModalKind(), "saveAs");
    ASSERT_TRUE(m_Controller.RespondToActiveModal("cancel", nullptr));

    m_Controller.RequestSaveScene();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", nullptr));
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty());
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(3.0f)) << "Replace wrote nothing";
    EXPECT_FALSE(m_Controller.IsSceneDirty());
}

TEST_F(SceneSaveChangedTerrainTests, OneQuestionNamesTheChangedSceneAndTheChangedTerrain)
{
    ASSERT_NO_FATAL_FAILURE(StrokeHill(3.0f));
    WriteGroundByAnotherProgram(m_HillFile, 7.0f);
    const std::string pulled = ReadText(m_House) + "\n[entity id=\"stove\"]\nName.value = \"Stove\"\n";
    WriteByAnotherProgram(m_House, pulled);

    m_Controller.RequestSaveScene();
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    EXPECT_NE(QuestionText().find("House.scene"), std::string::npos) << QuestionText();
    EXPECT_NE(QuestionText().find("\"Hill\""), std::string::npos) << QuestionText();
    const std::size_t keepsBoth = QuestionText().find("Save As... keeps both");
    EXPECT_NE(keepsBoth, std::string::npos) << QuestionText();
    EXPECT_EQ(QuestionText().rfind("Save As... keeps both"), keepsBoth) << "twice: " << QuestionText();
    EXPECT_EQ(ReadText(m_House), pulled);
    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", nullptr));
    EXPECT_TRUE(m_Controller.GetActiveModalKind().empty()) << "a second question came";
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(3.0f));
}

TEST_F(SceneSaveChangedTerrainTests, AReplaceAsksAgainForAFileThatChangedDuringTheQuestion)
{
    ASSERT_NO_FATAL_FAILURE(StrokeHill(3.0f));
    WriteGroundByAnotherProgram(m_HillFile, 7.0f);
    m_Controller.RequestSaveScene();
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    WriteGroundByAnotherProgram(m_HillFile, 8.0f);

    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", nullptr));
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(8.0f)) << "the answer was for the earlier file";
    ASSERT_EQ(m_Controller.GetActiveModalKind(), "saveChanges");
    ASSERT_TRUE(m_Controller.RespondToActiveModal("dontSave", nullptr));
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(3.0f));
}

TEST_F(SceneSaveChangedTerrainTests, ASaveOfAToolReplacesChangedTerrainOnlyWithForce)
{
    ASSERT_NO_FATAL_FAILURE(StrokeHill(3.0f));
    WriteGroundByAnotherProgram(m_HillFile, 7.0f);
    std::string error;
    EXPECT_FALSE(m_Controller.SaveActiveScene(&error));
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(7.0f));
    EXPECT_NE(error.find("\"Hill\""), std::string::npos) << error;
    EXPECT_NE(error.find("force=true"), std::string::npos) << error;
    EXPECT_TRUE(m_Controller.SaveActiveScene(&error, Editor::DegradedSavePolicy::SaveAnyway)) << error;
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(3.0f));
}

// Stop puts the ground from before Play back.
TEST_F(SceneSaveChangedTerrainTests, AfterPlayTheGroundIsTheOneOfAFileThatChangedInPlayExceptUnderUnsavedStrokes)
{
    const ECS::EntityHandle shore = MakeZone(m_World, "Shore", 1.0f);
    ASSERT_TRUE(Document().Save());
    const fs::path shoreFile = FileOf(ZoneOf(m_World, shore).PayloadRef.ToGuid());
    ASSERT_NO_FATAL_FAILURE(Stroke(m_World, shore, 3.0f));

    TerrainService::Get().SnapshotZonePayloadsForPlay();
    WriteGroundByAnotherProgram(m_HillFile, 7.0f);
    WriteGroundByAnotherProgram(shoreFile, 7.0f);
    TerrainService::Get().RestoreZonePayloadsFromPlaySnapshot();

    EXPECT_FLOAT_EQ(ShownHeight(m_Hill), 7.0f);
    EXPECT_FLOAT_EQ(ShownHeight(shore), 3.0f);
    EXPECT_FALSE(Document().Save());
    EXPECT_EQ(HeightIn(shoreFile), std::optional(7.0f));
}

// A file that is gone has no other ground.
TEST_F(SceneSaveChangedTerrainTests, AfterPlayAZoneWhoseFileIsGoneKeepsItsGround)
{
    TerrainService::Get().SnapshotZonePayloadsForPlay();
    ASSERT_TRUE(fs::remove(m_HillFile));
    TerrainService::Get().RestoreZonePayloadsFromPlaySnapshot();
    EXPECT_FLOAT_EQ(ShownHeight(m_Hill), 1.0f);
}

// The strokes made the zone larger. The file of the other program has the size and the place that the saved scene has.
TEST_F(SceneSaveChangedTerrainTests, ARevertTakesTheChangedFileWithTheSizeOfTheSavedZone)
{
    Components::TerrainSculptZone grown = ZoneOf(m_World, m_Hill);
    grown.ExtentX = 32.0f;
    m_World.AddComponentImmediate(m_Hill, grown);
    TerrainService::Get().SetZonePayload(grown.PayloadRef.ToGuid(), Ground(3.0f, 16));
    WriteGroundByAnotherProgram(m_HillFile, 7.0f);
    ReportHill();

    m_Controller.RequestRevertScene();
    ASSERT_TRUE(m_Controller.RespondToActiveModal("confirm", nullptr));
    m_Controller.Update(nullptr);
    FindHill();
    EXPECT_FLOAT_EQ(ZoneOf(m_World, m_Hill).ExtentX, 16.0f);
    EXPECT_FLOAT_EQ(ShownHeight(m_Hill), 7.0f);
    EXPECT_FALSE(m_Controller.IsSceneDirty());
}

// After a crash, the prompt names the file, because a restore replaces the change of the other program.
TEST_F(SceneSaveChangedTerrainTests, ABackupKnowsThatItsStrokesBeganFromAnOlderFile)
{
    ASSERT_NO_FATAL_FAILURE(StrokeHill(3.0f));
    WriteGroundByAnotherProgram(m_HillFile, 7.0f);
    ReportHill();
    ASSERT_EQ(Document().SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(m_House);
    EXPECT_EQ(scan.LivePayloads.size(), 1u);
    EXPECT_EQ(scan.ChangedLivePayloads.size(), 1u);
}

// Strokes on ground that the editor did not read hold none of the ground in the file. After a crash, a restore gives
// them files of their own.
TEST_F(SceneSaveChangedTerrainTests, ARestoreDoesNotReplaceAZoneFileThatDidNotRead)
{
    WriteByAnotherProgram(m_HillFile, "<<<<<<< HEAD");
    TerrainService::Get().ClearZonePayloads();
    ASSERT_NO_FATAL_FAILURE(BackUpStrokesWithoutTheFile());
    ExpectARestoreKeepsTheHillFile("<<<<<<< HEAD");
}

TEST_F(SceneSaveChangedTerrainTests, ARestoreDoesNotReplaceAZoneFileThatAnotherProgramHeld)
{
    const std::string ground = ReadText(m_HillFile);
    TerrainService::Get().ClearZonePayloads();
    {
        const TestUtils::ScopedUnreadableFile held(m_HillFile);
        ASSERT_TRUE(held.Holds());
        ASSERT_NO_FATAL_FAILURE(BackUpStrokesWithoutTheFile());
    }
    ExpectARestoreKeepsTheHillFile(ground);
}

TEST_F(SceneSaveChangedTerrainTests, ARestoreDoesNotReplaceAZoneFileThatWasGoneWhenTheStrokesBegan)
{
    const std::string ground = ReadText(m_HillFile);
    const fs::file_time_type saved = fs::last_write_time(m_HillFile);
    fs::remove(m_HillFile);
    TerrainService::Get().ClearZonePayloads();
    ASSERT_NO_FATAL_FAILURE(BackUpStrokesWithoutTheFile());
    std::ofstream(m_HillFile, std::ios::binary) << ground;
    fs::last_write_time(m_HillFile, saved);
    ExpectARestoreKeepsTheHillFile(ground);
}

TEST_F(SceneSaveChangedTerrainTests, ARestoreDoesNotReplaceAZoneFileThatCameBackAfterTheStrokesBegan)
{
    const std::string ground = ReadText(m_HillFile);
    ASSERT_NO_FATAL_FAILURE(StrokeFlatGroundWhileTheHillFileIsAway());
    ASSERT_EQ(Document().SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ExpectARestoreKeepsTheHillFile(ground);
}

// No file is lost there, so the strokes go into the file that the scene names.
TEST_F(SceneSaveChangedTerrainTests, ARestoreMakesAZoneFileThatIsStillGone)
{
    fs::remove(m_HillFile);
    TerrainService::Get().ClearZonePayloads();
    ASSERT_NO_FATAL_FAILURE(BackUpStrokesWithoutTheFile());
    Editor::ResolveRecoveryDecision(Editor::ScanForSceneRecovery(m_House), Editor::SceneBackupChoice::Restore);
    EXPECT_EQ(HeightIn(m_HillFile), std::optional(3.0f));
}
} // namespace
