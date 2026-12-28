#include <gtest/gtest.h>

#include "DebugServer/SceneDegradedReport.h"
#include "ECS/WorldTestAccess.h"
#include "EditorChangeNotifications.h"
#include "LogCapture.h"
#include "SaveSceneAsDialog.h"
#include "SceneBackupTestFolders.h"
#include "Scene/SceneAutoSaveSettings.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"
#include "Types/PathUtils.h"
#include "UndoRedo/IEditorCommand.h"
#include "UndoRedo/UndoRedoService.h"

#include "Assets/AssetManager.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

// A scene open can fail on either side of World::Clear. A failure before the clear leaves the open document as it is.
// Only the end of the memory for entities stops a load after the clear: the open scene is gone then, so the document
// becomes an empty untitled one, and the record of the failure says why.

namespace
{
using namespace GameEngine;
using GameEngine::ECS::World;
namespace fs = std::filesystem;

// Loads, but one assignment cannot be applied: SplineFence.SpanGrade is a reflected enum whose
// enumerator names this build knows (Racked/Stepped/Sheared), and "Cantilevered" is what a scene
// written by a NEWER build looks like. The document is real and keeps its identity, and a save writes the text back.
constexpr const char* kLoadsDegraded =
    "[scene name=\"Degraded\" version=1]\n"
    "\n"
    "[entity id=\"fence\"]\n"
    "Transform.position = (1, 2, 3)\n"
    "SplineFence.SpanGrade = Cantilevered\n"
    "\n"
    "[entity id=\"bystander\"]\n"
    "Transform.position = (9, 9, 9)\n";

// Loads, but a save loses one line: Transform does not have the field, and an engine component cannot get one.
constexpr const char* kDropsOneField = "[scene name=\"Dropper\" version=1]\n"
                                       "\n"
                                       "[entity id=\"a\"]\n"
                                       "Transform.position = (1, 2, 3)\n"
                                       "Transform.noSuchProperty = 7\n";

// Duplicate ids fail ValidateDocument, which runs before the clear.
constexpr const char* kFailsBeforeClear =
    "[scene name=\"Dupes\" version=1]\n"
    "\n"
    "[entity id=\"same\"]\n"
    "Transform.position = (0, 0, 0)\n"
    "\n"
    "[entity id=\"same\"]\n"
    "Transform.position = (1, 1, 1)\n";

// Loads without complaint, and brings an entity with it.
constexpr const char* kLoadsCleanly =
    "[scene name=\"Fine\" version=1]\n"
    "\n"
    "[entity id=\"fine_one\"]\n"
    "Transform.position = (4, 5, 6)\n";

// A scratch root that belongs to THIS PROCESS. A fixed name is shared by every
// EditorTests process on the machine, and SetUp's remove_all then deletes a
// concurrent run's scene out from under it: the loser fails once and passes on
// every retry. Mirrors SceneBackupRecoveryTests, where that race was caught.
//
// The process id still repeats — it is recycled, and a crashed run leaves a
// directory no TearDown removed — so SetUp keeps clearing the root before use.
fs::path ProcessScratchRoot()
{
#if defined(_WIN32)
    const auto pid = static_cast<unsigned long>(_getpid());
#else
    const auto pid = static_cast<unsigned long>(getpid());
#endif
    return fs::temp_directory_path() / ("GameEngine_SceneLoadFailureTests_" + std::to_string(pid));
}

// Recent-scene bookkeeping writes Preferences.json on a successful open; keep it
// out of the developer's real profile. Mirrors OpenSceneResolutionTests.
class ScopedUserDataRedirect
{
  public:
    explicit ScopedUserDataRedirect(const fs::path& dir)
    {
#if defined(_WIN32)
        Capture("APPDATA");
        Capture("LOCALAPPDATA");
        _putenv_s("APPDATA", dir.string().c_str());
        _putenv_s("LOCALAPPDATA", dir.string().c_str());
#elif defined(__APPLE__)
        Capture("HOME");
        setenv("HOME", dir.string().c_str(), 1);
#else
        Capture("XDG_DATA_HOME");
        setenv("XDG_DATA_HOME", dir.string().c_str(), 1);
#endif
    }

    ~ScopedUserDataRedirect()
    {
        for (const auto& [name, value] : m_Saved)
        {
#if defined(_WIN32)
            _putenv_s(name.c_str(), value.c_str());
#else
            if (value.empty())
                unsetenv(name.c_str());
            else
                setenv(name.c_str(), value.c_str(), 1);
#endif
        }
    }

  private:
    void Capture(const char* name)
    {
        const char* v = std::getenv(name);
        m_Saved.emplace_back(name, v ? v : "");
    }

    std::vector<std::pair<std::string, std::string>> m_Saved;
};

class SceneLoadFailureTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }

    void SetUp() override
    {
        m_Dir = ProcessScratchRoot();
        std::error_code ec;
        fs::remove_all(m_Dir, ec);
        fs::create_directories(m_Dir, ec);
        ASSERT_TRUE(fs::is_directory(m_Dir));
    }

    // Removes the scratch folder and the backups that autosave keeps for its scenes in the editor folder.
    void TearDown() override
    {
        std::error_code ec;
        for (auto it = fs::recursive_directory_iterator(m_Dir, ec); !ec && it != fs::recursive_directory_iterator();
             it.increment(ec))
        {
            if (it->path().extension() == ".scene")
                fs::remove_all(Editor::SceneBackupFolderFor(it->path()), ec);
        }
        ec.clear();
        SceneBackupTests::RemoveBackupFoldersOfScratch(m_Dir);
        fs::remove_all(m_Dir, ec);
    }

    fs::path WriteScene(const char* name, const char* text) const
    {
        const fs::path p = m_Dir / name;
        std::ofstream f(p, std::ios::binary | std::ios::trunc);
        f << text;
        f.close();
        EXPECT_TRUE(fs::exists(p));
        return p;
    }

    // A scene with two entities, for OpenWithoutMemory.
    fs::path WriteTwoEntities(const char* name) const
    {
        return WriteScene(name, "[scene name=\"Two\" version=1]\n\n; a comment of the scene\n[entity id=\"first\"]\n"
                                "[entity id=\"second\"]\n");
    }

    // A real, loadable scene minted through the save path.
    fs::path MintGoodScene(const char* name) const
    {
        const fs::path p = m_Dir / name;
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        EXPECT_TRUE(doc.SaveAs(p));
        return p;
    }

    static std::vector<char> ReadAllBytes(const fs::path& p)
    {
        std::ifstream in(p, std::ios::binary);
        return std::vector<char>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    }

    fs::path m_Dir;
};

// Calls `open`, which opens a scene with two entities through `owner`. The memory for entities ends at the second one:
// the release of the scene-scoped state runs after the entity count and before the clear.
template <typename Owner>
void OpenWithoutMemory(Owner& owner, World& world, const std::function<void()>& open)
{
    owner.SetSceneScopedGeneratorRelease([&world] { ECS::WorldTestAccess::SetEntityLimit(world, 1u); });
    open();
    owner.SetSceneScopedGeneratorRelease({});
    ECS::WorldTestAccess::SetEntityLimit(world, ECS::kMaxEntities);
}

// A replace open of `scene` that stops after the clear.
void FailAfterTheClear(Editor::SceneDocumentManager& doc, World& world, const fs::path& scene)
{
    OpenWithoutMemory(doc, world, [&doc, &scene] { EXPECT_FALSE(doc.OpenSceneReplace(scene)); });
    ASSERT_TRUE(doc.GetLastLoadFailure().has_value());
    ASSERT_TRUE(doc.GetLastLoadFailure()->WorldCleared);
}

// Opens `scene` as a tool does, with no question about the open one.
void Open(Editor::SceneEditorController& controller, const fs::path& scene)
{
    controller.RequestOpenScene(scene, /*additive*/ false, Editor::SceneEditorController::OpenRestorePolicy::Discard);
    controller.Update(nullptr);
}

void FailAfterTheClear(Editor::SceneEditorController& controller, World& world, const fs::path& scene)
{
    OpenWithoutMemory(controller, world, [&controller, &scene] { Open(controller, scene); });
    ASSERT_TRUE(controller.GetLastSceneLoadFailure().has_value());
    ASSERT_TRUE(controller.GetLastSceneLoadFailure()->WorldCleared);
}

// A scene that fails its read leaves the open scene as it is: the read runs before the
// scene-scoped state is released, so the release does not run.
TEST_F(SceneLoadFailureTests, AReadFailureKeepsTheSceneScopedState)
{
    const fs::path good = MintGoodScene("outgoing.scene");
    const fs::path unreadable = WriteScene("unreadable.scene", "this is not a scene file\n[[[\n");

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(good));
    int releases = 0;
    doc.SetSceneScopedGeneratorRelease([&releases] { ++releases; });

    EXPECT_FALSE(doc.OpenSceneReplace(unreadable));
    EXPECT_EQ(releases, 0);
    ASSERT_TRUE(doc.GetLastLoadFailure().has_value());
    EXPECT_FALSE(doc.GetLastLoadFailure()->WorldCleared);
    EXPECT_EQ(doc.GetScenePath(), good);
}

// After the clear the open scene is gone, so no path, name or record may go on naming it, and nothing of the scene that
// did not load stays in the world. The record says why, and the log says what is left.
TEST_F(SceneLoadFailureTests, AStopAfterTheClearLeavesAnEmptyUntitledDocumentAndRecordsWhy)
{
    const fs::path good = MintGoodScene("outgoing.scene");
    const fs::path bad = WriteTwoEntities("two.scene");

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(good));
    (void)world.CreateEntity();
    doc.MarkDirty();

    std::vector<std::string> errors;
    {
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        ASSERT_NO_FATAL_FAILURE(FailAfterTheClear(doc, world, bad));
    }

    EXPECT_EQ(world.GetEntityCount(), 0u);
    EXPECT_FALSE(doc.GetScenePath().has_value());
    EXPECT_FALSE(doc.GetDisplaySceneName().has_value());
    EXPECT_FALSE(doc.IsDirty()) << "an empty world is no change to save";
    const Editor::SceneLoadFailure& failure = *doc.GetLastLoadFailure();
    EXPECT_EQ(failure.DocumentPath, bad);
    EXPECT_NE(failure.Message.find("The entity \"second\" is not created: "), std::string::npos) << failure.Message;
    EXPECT_EQ(failure.EntitiesInWorld, 0u);
    const std::string line = TestLog::FirstLineContaining(errors, "SceneDocument:");
    EXPECT_NE(line.find("The scene before it is closed, and the world is empty."), std::string::npos) << line;
}

// A replace open of a scene with more entities than the world holds keeps the open scene and its scene-scoped state.
// The logged error says so and omits a :0 line number.
TEST_F(SceneLoadFailureTests, EntityLimitRefusalKeepsTheOpenSceneAndLogsNoZeroLine)
{
    const fs::path tooBig = WriteScene("too_big.scene",
                                       "[scene name=\"TooBig\" version=1]\n"
                                       "[entity id=\"a\"]\n"
                                       "[entity id=\"b\"]\n"
                                       "[entity id=\"c\"]\n");

    const fs::path good = MintGoodScene("outgoing.scene");

    World world;
    ECS::WorldTestAccess::SetEntityLimit(world, 2u);
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(good));
    int releases = 0;
    doc.SetSceneScopedGeneratorRelease([&releases] { ++releases; });
    world.CreateEntity();

    std::vector<std::string> errors;
    {
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        ASSERT_FALSE(doc.OpenSceneReplace(tooBig));
    }

    ASSERT_TRUE(doc.GetLastLoadFailure().has_value());
    EXPECT_FALSE(doc.GetLastLoadFailure()->WorldCleared);
    EXPECT_EQ(doc.GetLastLoadFailure()->EntitiesInWorld, 1u);
    EXPECT_EQ(doc.GetLastLoadFailure()->ErrorLine, 0);
    EXPECT_EQ(world.GetEntityCount(), 1u);

    const std::string line = TestLog::FirstLineContaining(errors, "SceneDocument:");
    ASSERT_FALSE(line.empty()) << "RecordLoadFailure must log an error line";
    EXPECT_NE(line.find("'outgoing.scene' stays open, and the world holds 1 entity."), std::string::npos) << line;
    EXPECT_EQ(line.find(PathToUtf8(tooBig) + ":0"), std::string::npos) << line;
    EXPECT_EQ(line.find(":0:"), std::string::npos) << line;
    EXPECT_NE(line.find("failed to load at " + PathToUtf8(tooBig) + ": "), std::string::npos) << line;
    EXPECT_NE(line.find("3 entities"), std::string::npos) << line;
}

// ---------------------------------------------------------------------------
// Degraded documents: the scene loaded, but not all of it.
//
// The failure tests above are about a world that is NOT the scene. These are
// about one that IS — which is exactly why they are dangerous. Nothing looks
// wrong: the entity count is right, and the document has its path. A save writes
// the text of a value that it cannot read back. The damage is a line that a save
// has no place for: a reflex Ctrl+S would write the file without it.
// ---------------------------------------------------------------------------

// The document survives intact. Losing part of a scene must not cost its identity.
TEST_F(SceneLoadFailureTests, DegradedLoadKeepsTheDocumentAndRecordsWhatWasSkipped)
{
    const fs::path scene = WriteScene("degraded.scene", kLoadsDegraded);

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);

    ASSERT_TRUE(doc.OpenSceneReplace(scene)) << "a scene with one unreadable value must still open";

    EXPECT_TRUE(doc.HasScenePath()) << "a degraded scene is still a document — keep its identity";
    ASSERT_TRUE(doc.GetScenePath().has_value());
    EXPECT_EQ(doc.GetScenePath()->lexically_normal(), scene.lexically_normal());
    EXPECT_FALSE(doc.GetLastLoadFailure().has_value()) << "this is not a failure; it loaded";

    const auto& degraded = doc.GetLastLoadDegraded();
    ASSERT_TRUE(degraded.has_value()) << "and it must not be silent about what it dropped";
    EXPECT_EQ(degraded->DocumentPath.lexically_normal(), scene.lexically_normal());
    EXPECT_EQ(degraded->SkippedCount(), 1u);
    ASSERT_EQ(degraded->Census.skips.size(), 1u);
    EXPECT_EQ(degraded->Census.skips[0].component, "SplineFence");
    EXPECT_EQ(degraded->Census.skips[0].field, "SpanGrade");

    // Components skip; entities do not. Both entities in the file are in the world.
    EXPECT_GE(world.GetEntityCount(), 2u);

    // And the one thing the user cannot miss says so, because a scene quietly missing part of
    // itself is otherwise indistinguishable from a healthy one.
    const auto shown = doc.GetDisplaySceneName();
    ASSERT_TRUE(shown.has_value());
    EXPECT_NE(shown->find("(PARTIAL LOAD)"), std::string::npos) << *shown;
}

// The load-bearing one. A document that a save would write without one of its lines must not write itself over its own
// source, by whatever name the save goes: that file is the only copy of the line. Autosave writes no backup of it.
TEST_F(SceneLoadFailureTests, DegradedDocumentRefusesToSaveOverItsOwnSource)
{
    const fs::path crane = WriteScene("armless_crane.prefab", "[prefab version=1]\n[entity id=\"root\"]\n");
    struct LostLine
    {
        const char* Kind;
        std::string Sections;
    };
    const std::string instance = "[resource id=\"crane\" path=\"" + PathToUtf8(crane) +
                                 "\"]\n[prefab id=\"crane\" source=\"crane\"]\n";
    const LostLine lostLines[] = {
        {"a field that its component does not have", "[entity id=\"a\"]\nTransform.noSuchProperty = 7\n"},
        {"a file that is cut off in its last line", "[entity id=\"a\"]\nLight.intensity = 2\nLight.ran"},
        {"a parent that is a part that the prefab does not have", instance + "[entity id=\"a\" parent=\"crane.hook\"]\n"},
        {"an override of a part that the prefab does not have", instance + "hook/Light.intensity = 2\n"},
    };
    for (const LostLine& lost : lostLines)
    {
        SCOPED_TRACE(lost.Kind);
        const std::string text = "[scene name=\"Guard\" version=1]\n" + lost.Sections;
        const fs::path scene = WriteScene("degraded_guard.scene", text.c_str());
        const std::vector<char> before = ReadAllBytes(scene);
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        ASSERT_TRUE(doc.OpenSceneReplace(scene));
        ASSERT_EQ(doc.CountLinesThatASaveLoses(), 1u);

        EXPECT_FALSE(doc.Save()) << "the guard, not the untitled check: this document HAS a path";
        EXPECT_FALSE(doc.SaveAs(scene));
        EXPECT_EQ(ReadAllBytes(scene), before) << "the source file must be untouched, byte for byte";
        doc.MarkDirty();
        EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::RefusedLosesLines);
    }
}

// Consent is what lifts the guard, and once the file has been rewritten it agrees with the world
// again, so the warning must stop.
TEST_F(SceneLoadFailureTests, DegradedDocumentSavesWhenTheUserSaysSoAndStopsWarning)
{
    const fs::path scene = WriteScene("degraded_anyway.scene", kDropsOneField);

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(scene));
    ASSERT_TRUE(doc.GetLastLoadDegraded().has_value());

    EXPECT_TRUE(doc.Save(Editor::DegradedSavePolicy::SaveAnyway));
    EXPECT_FALSE(doc.GetLastLoadDegraded().has_value())
        << "after an accepted overwrite the file and the world agree; nothing left to guard";
    EXPECT_TRUE(doc.Save()) << "and a later plain Save is no longer refused";
}

// A value that nobody can read, also one of a part of an instance, a link to no object, a component of an unknown type,
// and a section of an unknown type. A save writes each of these lines back, so an autosave, a plain Save and a Save As
// onto the file ask nothing. The lines are in each file that the document writes. The load says once what it could not
// apply.
TEST_F(SceneLoadFailureTests, ASceneWhoseLinesASaveKeepsSavesWithoutAQuestion)
{
    const fs::path crane = WriteScene("crane.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                      "[entity id=\"arm\" parent=\"root\"]\nLight.intensity = 2\n");
    const std::string sceneText = "[scene name=\"Kept\" version=1]\n"
                                  "[resource id=\"crane\" path=\"" + PathToUtf8(crane) + "\"]\n"
                                  "[tile_map id=\"ground\" width=2]\n"
                                  "row0 = \"gd\"\n"
                                  "\n"
                                  "[entity id=\"lamp\"]\n"
                                  "Light.type = NotANumber\n"
                                  "NavigationAgent.Surface = \"gone\"\n"
                                  "NoModuleHasThis.Height = 2\n"
                                  "\n"
                                  "[prefab id=\"crane\" source=\"crane\"]\n"
                                  "arm/Light.type = NotANumber\n";
    const fs::path scene = WriteScene("kept_lines.scene", sceneText.c_str());
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    std::vector<std::string> errors;
    {
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        ASSERT_TRUE(doc.OpenSceneReplace(scene));
    }
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "loaded with 3 line(s) that did not apply. Saving writes 3 of them "
                                                    "back unchanged. The scene is open and usable."),
              1u);
    EXPECT_NE(doc.GetDisplaySceneName().value_or("").find("(PARTIAL LOAD)"), std::string::npos);
    ASSERT_TRUE(doc.GetOutstandingLoadDegraded().has_value());
    EXPECT_EQ(doc.GetOutstandingLoadDegraded()->SkippedCount(), 3u);
    EXPECT_EQ(doc.CountLinesThatASaveLoses(), 0u);
    EXPECT_FALSE(doc.WouldRefuseDegradedOverwrite(scene, Editor::DegradedSavePolicy::Refuse));
    const auto expectTheLinesIn = [](const fs::path& file)
    {
        const std::vector<char> bytes = ReadAllBytes(file);
        const std::string text(bytes.begin(), bytes.end());
        for (const char* line : {"\nLight.type = NotANumber\n", "\nNavigationAgent.Surface = \"gone\"\n",
                                 "\nNoModuleHasThis.Height = 2\n", "\narm/Light.type = NotANumber\n",
                                 "\n[tile_map id=\"ground\" width=2]\nrow0 = \"gd\"\n"})
            EXPECT_NE(text.find(line), std::string::npos) << line << text;
    };
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written) << doc.GetLastSaveFailure().value_or("");
    expectTheLinesIn(Editor::SceneBackupPathFor(scene));
    ASSERT_TRUE(doc.Save()) << doc.GetLastSaveFailure().value_or("");
    expectTheLinesIn(scene);
    for (const fs::path& target : {scene, m_Dir / "kept_lines_copy.scene"})
    {
        ASSERT_TRUE(doc.SaveAs(target)) << doc.GetLastSaveFailure().value_or("");
        expectTheLinesIn(target);
    }
}

// Discarding is the OTHER way the disagreement gets resolved, and each report of the document has to
// see it. The census is the load's record and cannot change; asking it alone leaves the document
// reporting an override that is gone.
TEST_F(SceneLoadFailureTests, DiscardingEveryOverrideEmptiesTheOutstandingCensus)
{
    const fs::path scene = WriteScene("degraded_discarded.scene",
                                      "[scene name=\"Discarded\" version=1]\n"
                                      "\n"
                                      "[entity id=\"lamp\"]\n"
                                      "Light.enabled = true\n"
                                      "Light.type = NotANumber\n"
                                      "Light.intensity = 7\n");

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(scene));
    ASSERT_TRUE(doc.GetLastLoadDegraded().has_value());

    const auto skips = doc.GetLastLoadDegraded()->Census.skips;
    ASSERT_EQ(skips.size(), 1u);
    ASSERT_TRUE(skips[0].preserved)
        << "precondition: only a PRESERVED skip can retire, and this one must be preserved here";
    ASSERT_TRUE(doc.GetOutstandingLoadDegraded().has_value());

    // The TypeId comes from the store's own entry rather than a second registry lookup: the entry
    // is what the discard has to find, so this asserts the census and the store agree on the row.
    const auto* fields = world.GetUnresolvedComponents().FieldsFor(skips[0].entityHandle);
    ASSERT_NE(fields, nullptr) << "the handle the census recorded must be the one the store keys by";
    ASSERT_EQ(fields->size(), 1u);
    ASSERT_TRUE(world.GetUnresolvedComponents().DiscardField(
        skips[0].entityHandle, fields->front().TypeId, skips[0].field));

    EXPECT_FALSE(doc.GetOutstandingLoadDegraded().has_value())
        << "the outstanding VIEW is empty — nothing is left for a save to answer for";
    EXPECT_TRUE(doc.GetLastLoadDegraded().has_value())
        << "while the load-time record is a record and stays put";
    EXPECT_TRUE(doc.Save());
}

// The two facts a reader gets must never contradict each other. The window title says PARTIAL LOAD
// for as long as the load-time record stands, so anything that reports degradation has to stay
// present on that same condition — reporting only the outstanding view had an agent seeing a healthy
// scene while a human saw a partial one, which is how two readers of one editor end up in an
// argument neither can win.
TEST_F(SceneLoadFailureTests, TheDegradedFactsAndTheTitleNeverDisagree)
{
    const fs::path scene = WriteScene("degraded_reconcile.scene",
                                      "[scene name=\"Reconcile\" version=1]\n"
                                      "\n"
                                      "[entity id=\"lamp\"]\n"
                                      "Light.enabled = true\n"
                                      "Light.type = NotANumber\n"
                                      "Light.intensity = 7\n");

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(scene));

    const auto titleSaysPartial = [&doc]()
    {
        const auto shown = doc.GetDisplaySceneName();
        return shown.has_value() && shown->find("(PARTIAL LOAD)") != std::string::npos;
    };

    ASSERT_TRUE(titleSaysPartial()) << "precondition: the human-facing surface marks the scene";
    ASSERT_TRUE(doc.GetLastLoadDegraded().has_value());
    ASSERT_TRUE(doc.GetOutstandingLoadDegraded().has_value());

    const auto skips = doc.GetLastLoadDegraded()->Census.skips;
    ASSERT_EQ(skips.size(), 1u);
    const auto* fields = world.GetUnresolvedComponents().FieldsFor(skips[0].entityHandle);
    ASSERT_NE(fields, nullptr);
    ASSERT_TRUE(world.GetUnresolvedComponents().DiscardField(
        skips[0].entityHandle, fields->front().TypeId, skips[0].field));

    // The reconciliation: outstanding drops to zero, and the record the title reads is STILL there,
    // so a reporting surface keyed on it stays present and can say "0 of 1 outstanding" instead of
    // going silent and calling the scene healthy.
    EXPECT_FALSE(doc.GetOutstandingLoadDegraded().has_value());
    EXPECT_TRUE(titleSaysPartial()) << "the title is unchanged — the load really was partial";
    EXPECT_TRUE(doc.GetLastLoadDegraded().has_value())
        << "so the fact the title is derived from must remain readable, or the two surfaces "
           "contradict each other";
    EXPECT_EQ(doc.GetLastLoadDegraded()->SkippedCount(), 1u)
        << "and the load-time count stays 1 — it is what that load did, not what is left";
}

// The guard must never be dropped by a question it cannot answer. With no world there is no store to
// ask what retired, and returning "nothing outstanding" would silently lift a guard protecting the
// user's file. Unreachable in the shipped editor — a degraded record only exists after a load, which
// needs a world — but it was a real defect on the way in, so it gets a pin.
TEST_F(SceneLoadFailureTests, WithNoWorldBothOutstandingPathsFallBackToTheLoadTimeAnswer)
{
    const fs::path scene = WriteScene("degraded_noworld.scene",
                                      "[scene name=\"NoWorld\" version=1]\n"
                                      "\n"
                                      "[entity id=\"lamp\"]\n"
                                      "Transform.noSuchProperty = 7\n");

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(scene));
    ASSERT_EQ(doc.CountLinesThatASaveLoses(), 1u);

    doc.SetWorld(nullptr);

    EXPECT_EQ(doc.CountLinesThatASaveLoses(), 1u)
        << "no world means no way to know what retired; keep the load's answer, never zero";
    const auto fallback = doc.GetOutstandingLoadDegraded();
    ASSERT_TRUE(fallback.has_value())
        << "and the reported view must not go empty either — that would call a degraded scene clean";
    EXPECT_EQ(fallback->SkippedCount(), 1u);
    EXPECT_FALSE(doc.Save()) << "the guard still holds";
}

// Save As to ANOTHER path is the escape hatch: the source is not the target, so nothing is at risk.
TEST_F(SceneLoadFailureTests, DegradedDocumentCanAlwaysSaveAsToADifferentFile)
{
    const fs::path scene = WriteScene("degraded_saveas.scene", kDropsOneField);
    const std::vector<char> before = ReadAllBytes(scene);

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(scene));

    const fs::path copy = m_Dir / "degraded_copy.scene";
    EXPECT_TRUE(doc.SaveAs(copy)) << "saving elsewhere risks nothing and must not be blocked";
    EXPECT_EQ(ReadAllBytes(scene), before) << "the original is not the target and must not change";
    EXPECT_TRUE(fs::exists(copy));
    EXPECT_FALSE(doc.GetLastLoadDegraded().has_value());
}

// ...but Save As aimed at the document's OWN path is a Save wearing a different name. The debug
// server can ask for exactly that, so the guard has to recognise it.
TEST_F(SceneLoadFailureTests, DegradedDocumentRefusesSaveAsOntoItsOwnPath)
{
    const fs::path scene = WriteScene("degraded_saveas_self.scene", kDropsOneField);
    const std::vector<char> before = ReadAllBytes(scene);

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(scene));

    EXPECT_FALSE(doc.SaveAs(scene)) << "same path = overwriting the source, whatever it is called";
    EXPECT_EQ(ReadAllBytes(scene), before);
}

// One file can have two paths: in other letters where the disk ignores the letter case, and through a link. A volume
// that keeps the letter case has only the link, and Windows can refuse to make one.
TEST_F(SceneLoadFailureTests, DegradedDocumentRefusesSaveAsOntoItsOwnFileByAnotherPath)
{
    const fs::path scene = WriteScene("Degraded_By_Another_Path.scene", kDropsOneField);
    const std::vector<char> before = ReadAllBytes(scene);
    std::error_code noLink;
    fs::create_directory_symlink(m_Dir, m_Dir / "Again", noLink);

    int paths = 0;
    for (const fs::path& opened : {FoldPathCase(scene, PathLetterCase::Ignored), m_Dir / "Again" / scene.filename()})
    {
        SCOPED_TRACE(PathToUtf8(opened));
        if (!fs::exists(opened))
            continue;
        ++paths;
        World world;
        Editor::SceneDocumentManager doc;
        doc.SetWorld(&world);
        ASSERT_TRUE(doc.OpenSceneReplace(opened));
        ASSERT_TRUE(doc.GetLastLoadDegraded().has_value());

        EXPECT_FALSE(doc.SaveAs(scene)) << "the target is the file that the document was read from";
        EXPECT_EQ(ReadAllBytes(scene), before);
    }
    EXPECT_GT(paths, 0);
}

// Autosave is unattended, so it cannot ask. It must not leave a stripped backup behind for crash
// recovery to restore as though it were the user's work.
TEST_F(SceneLoadFailureTests, AutosaveDoesNotBackUpADocumentThatWouldLoseData)
{
    // A component type this build does not know is preserved verbatim; a Transform property it does
    // not know has no line to survive in, so it is a genuine DROP.
    const fs::path scene = WriteScene("degraded_drop.scene",
                                      "[scene name=\"Dropper\" version=1]\n"
                                      "\n"
                                      "[entity id=\"a\"]\n"
                                      "Transform.position = (1, 2, 3)\n"
                                      "Transform.noSuchProperty = 7\n");

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(scene));

    const auto& degraded = doc.GetLastLoadDegraded();
    ASSERT_TRUE(degraded.has_value());
    ASSERT_GT(degraded->DroppedCount(), 0u) << "this corpus must model real loss, not preservation";

    EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Skipped) << "nothing unsaved, so nothing to say";
    doc.MarkDirty();
    EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::RefusedLosesLines)
        << "an unattended backup must not write a stripped scene";
    EXPECT_FALSE(fs::exists(Editor::SceneBackupPathFor(scene)));
}

namespace
{

// Opens kDropsOneField and returns its one row, which must be never preserved and outstanding.
Scene::SceneDegradation::Skip OpenTheDroppedRow(Editor::SceneDocumentManager& doc, const fs::path& scene)
{
    EXPECT_TRUE(doc.OpenSceneReplace(scene));
    EXPECT_TRUE(doc.GetLastLoadDegraded().has_value());
    if (!doc.GetLastLoadDegraded().has_value() || doc.GetLastLoadDegraded()->Census.skips.size() != 1u)
    {
        ADD_FAILURE() << "the corpus must load with exactly one row";
        return {};
    }
    const Scene::SceneDegradation::Skip skip = doc.GetLastLoadDegraded()->Census.skips[0];
    EXPECT_FALSE(skip.preserved) << "precondition: the row must be one a save drops";
    EXPECT_EQ(doc.CountLinesThatASaveLoses(), 1u) << "precondition: the row stands while its entity lives";
    return skip;
}

} // namespace

// A never-preserved row describes text on an entity. When the user deletes the entity, the row
// leaves get_editor_state, the save guard and the dropped count on the next call.
TEST_F(SceneLoadFailureTests, ANeverPreservedRowLeavesWithTheEntityItDescribes)
{
    const fs::path scene = WriteScene("drop_entity.scene", kDropsOneField);
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const Scene::SceneDegradation::Skip skip = OpenTheDroppedRow(doc, scene);
    ASSERT_TRUE(world.IsValid(skip.entityHandle)) << "the row must name the entity it describes";
    ASSERT_FALSE(doc.Save()) << "precondition: the guard refuses while the row stands";

    world.DestroyEntityImmediatePreserveHandle(skip.entityHandle);

    const nlohmann::json report =
        Editor::BuildSceneDegradedReport(doc.GetLastLoadDegraded(), doc.GetOutstandingLoadDegraded(), 0);
    EXPECT_TRUE(report["skips"].empty()) << "a row about a deleted entity is not a row";
    EXPECT_EQ(report["outstandingCount"], 0u);
    EXPECT_EQ(report["droppedCount"], 0u) << "a save drops nothing now";
    EXPECT_EQ(report["loadTimeCount"], 1u) << "the load-time record does not change";
    EXPECT_EQ(doc.CountLinesThatASaveLoses(), 0u);
    EXPECT_TRUE(doc.Save()) << "the guard lifts: the text it protected went with the entity";
}

// A field row stands only while its component does: removing the component removes the row.
TEST_F(SceneLoadFailureTests, ANeverPreservedFieldRowLeavesWithItsComponent)
{
    const fs::path scene = WriteScene("drop_component.scene", kDropsOneField);
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const Scene::SceneDegradation::Skip skip = OpenTheDroppedRow(doc, scene);

    const ECS::ComponentTypeId transformType = ECS::GetComponentTypeId<Components::Transform>();
    ASSERT_TRUE(world.RemoveComponentByTypeIdImmediate(skip.entityHandle, transformType));

    ASSERT_TRUE(world.IsValid(skip.entityHandle)) << "the entity stays; only its component left";
    EXPECT_EQ(doc.CountLinesThatASaveLoses(), 0u);
    EXPECT_FALSE(doc.GetOutstandingLoadDegraded().has_value());
}

// Autosave refuses a scene that drops data, and the refusal follows the live rows: once the entity
// with the dropped text is gone, the backup is written.
TEST_F(SceneLoadFailureTests, AutosaveBacksUpOnceTheDroppedRowsEntityIsGone)
{
    const fs::path scene = WriteScene("drop_backup.scene", kDropsOneField);
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const Scene::SceneDegradation::Skip skip = OpenTheDroppedRow(doc, scene);
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::RefusedLosesLines)
        << "precondition: a backup would drop the row's text";

    world.DestroyEntityImmediatePreserveHandle(skip.entityHandle);

    EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
}

// The person restored a backup, and autosave refuses the scene from then on. The next offer of that backup says that it
// is older: the record needs no new backup by the document that restored it.
TEST_F(SceneLoadFailureTests, ARestoredBackupIsMarkedOlderWhenAutosaveRefusesTheFirstChange)
{
    const fs::path scene =
        WriteScene("restored.scene", "[scene name=\"Restored\" version=1]\n\n[entity id=\"a\"]\n");
    fs::last_write_time(scene, fs::file_time_type::clock::now() - std::chrono::minutes(1));
    const fs::path backup = Editor::SceneBackupPathFor(scene);
    {
        World world;
        Editor::SceneDocumentManager crashed;
        crashed.SetWorld(&world);
        ASSERT_TRUE(crashed.OpenSceneReplace(scene));
        crashed.MarkDirty();
        ASSERT_EQ(crashed.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    }
    // A build that no longer has a field reads a backup of the build that had it.
    std::ofstream(backup, std::ios::binary | std::ios::app) << "\n[entity id=\"b\"]\nTransform.noSuchProperty = 7\n";
    const auto isOlder = [&scene] { return Editor::ScanForSceneRecovery(scene).OlderThanLastChanges; };

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneRecovered(backup, scene));
    EXPECT_FALSE(isOlder());
    doc.MarkDirty();
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::RefusedLosesLines);

    EXPECT_TRUE(isOlder());
}

// Autosave refuses the last changes of the scene, so the backup on disk is older than they are. The offer of the backup
// after a crash says so. The next backup that autosave writes takes the sentence away.
TEST_F(SceneLoadFailureTests, ABackupOlderThanAChangeThatAutosaveRefusedSaysSoWhenItIsOffered)
{
    const fs::path scene = WriteScene("drop_old_backup.scene", kDropsOneField);
    fs::last_write_time(scene, fs::file_time_type::clock::now() - std::chrono::minutes(1));
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    const Scene::SceneDegradation::Skip skip = OpenTheDroppedRow(doc, scene);
    const auto offer = [&scene]
    {
        const Editor::SceneRecoveryScan scan = Editor::ScanForSceneRecovery(scene);
        EXPECT_TRUE(scan.BackupSceneUsable);
        return Editor::SceneRecoveryPromptText(scan, {});
    };
    constexpr std::string_view older = "older than your last changes";
    doc.MarkDirty();
    world.DestroyEntityImmediatePreserveHandle(skip.entityHandle);
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EXPECT_EQ(offer().find(older), std::string::npos) << offer();

    // The undo of the delete brings the line back, so autosave writes nothing, and the backup does not have the object:
    // with other unsaved changes, and also when the undo ends at the saved scene.
    for (const bool dirty : {true, false})
    {
        SCOPED_TRACE(dirty ? "with other unsaved changes" : "at the saved scene");
        ASSERT_TRUE(world.ReviveEntityImmediatePreserveHandle(skip.entityHandle));
        world.AddComponentImmediate(skip.entityHandle, Components::Transform{});
        if (!dirty)
            doc.MarkClean();
        ASSERT_EQ(doc.SaveBackupCopy(),
                  dirty ? Editor::SceneBackupWrite::RefusedLosesLines : Editor::SceneBackupWrite::Skipped);
        EXPECT_NE(offer().find(older), std::string::npos) << offer();

        world.DestroyEntityImmediatePreserveHandle(skip.entityHandle);
        doc.MarkDirty();
        ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
        EXPECT_EQ(offer().find(older), std::string::npos) << offer();
    }
}

namespace
{
// Lets the longest interval of the settings page pass, so the autosave runs once.
void RunAutosaveOnce(Editor::SceneEditorController& controller)
{
    controller.TickAutoSave(Editor::ClampSceneAutoSaveIntervalSeconds(std::numeric_limits<double>::max()),
                            /*inhibitWhileNotEditing*/ false);
}
} // namespace

// A scene with a line that a save loses gets no autosave backup. The editor says so once, when there is unsaved work,
// and after a save the backups start again.
TEST_F(SceneLoadFailureTests, AutosaveSaysOnceThatASceneWithALineThatASaveLosesHasNoBackup)
{
    const fs::path scene = WriteScene("drop_notice.scene", kDropsOneField);
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    controller.SetAutoSaveEnabled(true);
    Editor::SceneDocumentManager& doc = *controller.GetDocument();
    ASSERT_TRUE(doc.OpenSceneReplace(scene));
    constexpr std::string_view cause = "has lines that did not apply and that a save does not keep";

    std::vector<std::string> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        RunAutosaveOnce(controller);
        EXPECT_EQ(controller.GetActiveModalKind(), "") << "a scene without unsaved work needs no backup";

        doc.MarkDirty();
        RunAutosaveOnce(controller);
        ASSERT_EQ(controller.GetActiveModalKind(), "notice");
        const auto* message = dynamic_cast<const Label*>(root.FindById("confirm-action-message"_sid));
        ASSERT_NE(message, nullptr);
        EXPECT_NE(message->GetText().find(cause), std::string::npos) << message->GetText();
        ASSERT_TRUE(controller.RespondToActiveModal("ok", nullptr));
        RunAutosaveOnce(controller);
        RunAutosaveOnce(controller);
    }
    EXPECT_EQ(controller.GetActiveModalKind(), "");
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, cause), 1u);
    EXPECT_FALSE(fs::exists(Editor::SceneBackupPathFor(scene)));

    ASSERT_TRUE(doc.Save(Editor::DegradedSavePolicy::SaveAnyway));
    doc.MarkDirty();
    RunAutosaveOnce(controller);
    EXPECT_TRUE(fs::exists(Editor::SceneBackupPathFor(scene)));
}

// The file of a prefab or a subscene has a line for an unknown field and one with a value that cannot be read, whose
// text the load keeps. The scene file has neither, so a backup and a save lose nothing: autosave writes the backup, a
// restore opens the same work with the same rows, and a save asks nothing and leaves both lines in their file.
struct OtherFileCase
{
    const char* Name;
    const char* File;
    const char* Header;
    const char* Section;
};

class SceneLoadFailureOfAnotherFileTests : public SceneLoadFailureTests,
                                           public ::testing::WithParamInterface<OtherFileCase>
{
};

TEST_P(SceneLoadFailureOfAnotherFileTests, ItsLineThatDidNotApplyDoesNotStopTheAutosave)
{
    const std::string lampText = std::string(GetParam().Header) +
                                 "[entity id=\"root\"]\nTransform.noSuchProperty = 7\n"
                                 "Light.intensity = 2\nLight.type = Bogus\n";
    const fs::path lamp = WriteScene(GetParam().File, lampText.c_str());
    const std::string text = "[scene name=\"Yard\" version=1]\n[resource id=\"lamp\" path=\"" + PathToUtf8(lamp) +
                             "\"]\n[entity id=\"mine\"]\nTransform.position = (1, 2, 3)\n" + GetParam().Section;
    const fs::path scene = WriteScene("row_of_another_file.scene", text.c_str());
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    controller.SetAutoSaveEnabled(true);
    Editor::SceneDocumentManager& doc = *controller.GetDocument();
    ASSERT_TRUE(doc.OpenSceneReplace(scene));
    ASSERT_TRUE(doc.GetLastLoadDegraded().has_value());
    const Scene::SceneDegradation& census = doc.GetLastLoadDegraded()->Census;
    ASSERT_EQ(census.skips.size(), 2u);
    EXPECT_NE(census.skips[0].preserved, census.skips[1].preserved) << "the load keeps the text of one line only";
    EXPECT_EQ(census.CountOf(Scene::SceneDegradation::SaveEffect::LeavesInItsFile), 2u);

    world.AddComponentImmediate(world.CreateEntity(), Components::MakeName("Unsaved"));
    doc.MarkDirty();
    RunAutosaveOnce(controller);
    EXPECT_EQ(controller.GetActiveModalKind(), "");
    const fs::path backup = Editor::SceneBackupPathFor(scene);
    ASSERT_TRUE(fs::exists(backup));

    World restored;
    Editor::SceneDocumentManager restoredDocument;
    restoredDocument.SetWorld(&restored);
    ASSERT_TRUE(restoredDocument.OpenSceneRecovered(backup, scene));
    EXPECT_EQ(restored.GetEntityCount(), world.GetEntityCount());
    ASSERT_TRUE(restoredDocument.GetLastLoadDegraded().has_value());
    EXPECT_EQ(restoredDocument.GetLastLoadDegraded()->SkippedCount(), 2u);

    EXPECT_EQ(doc.GetOutstandingLoadDegraded().value_or(Editor::SceneLoadDegraded{}).Census.DescribeSave(),
              "Saving leaves 2 of them unchanged in the file of a prefab or a subscene.");
    controller.RequestSaveScene();
    EXPECT_EQ(controller.GetActiveModalKind(), "");
    EXPECT_FALSE(doc.IsDirty());
    const std::vector<char> savedLamp = ReadAllBytes(lamp);
    EXPECT_EQ(std::string(savedLamp.begin(), savedLamp.end()), lampText);
}

constexpr const char* kSceneHeader = "[scene name=\"Lamp\" version=1]\n";
INSTANTIATE_TEST_SUITE_P(
    Files, SceneLoadFailureOfAnotherFileTests,
    ::testing::Values(OtherFileCase{"Prefab", "lamp.prefab", "[prefab version=1]\n",
                                    "[prefab id=\"lamp\" source=\"lamp\"]\n"},
                      OtherFileCase{"Subscene", "lamp.scene", kSceneHeader, "[subscene id=\"lamp\" source=\"lamp\"]\n"},
                      OtherFileCase{"SubsceneThatIsOff", "lamp.scene", kSceneHeader,
                                    "[subscene id=\"lamp\" source=\"lamp\"]\nenabled = false\n"}),
    [](const auto& test) { return test.param.Name; });

// A missing asset is the commonest partial load, and it opens without a degraded record: the
// reference loads, holding only its GUID. A plain Save must still write the path the scene authored,
// or the one thing that would heal the reference once the file returns is gone from the user's file.
TEST_F(SceneLoadFailureTests, SaveKeepsTheAuthoredPathOfAMissingAsset)
{
    const std::string referenceLine =
        "MeshRenderer.material = [path=\"Materials/NoSuchMaterial.material\" "
        "guid=\"5e1f0a6c-3b2d-4c8e-9f71-2a6d8b0c4e13\"]";
    const std::string text = "[scene name=\"MissingAsset\" version=1]\n"
                             "\n"
                             "[entity id=\"a\"]\n" +
                             referenceLine + "\n";
    const fs::path scene = WriteScene("missing_asset.scene", text.c_str());

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(scene));
    ASSERT_FALSE(doc.GetLastLoadDegraded().has_value()) << "a missing asset is not a skipped value";

    ASSERT_TRUE(doc.Save());
    const std::vector<char> bytes = ReadAllBytes(scene);
    const std::string saved(bytes.begin(), bytes.end());
    EXPECT_NE(saved.find(referenceLine + "\n"), std::string::npos) << saved;
}

// The mirror of the failure record's rule, and the reason the degraded record cannot simply be
// dropped by the next successful load: additive entities join the WORLD, so they join the next
// Save. A clean additive recovers nothing.
TEST_F(SceneLoadFailureTests, CleanAdditiveLoadLeavesTheDegradedRecordStanding)
{
    const fs::path degradedScene = WriteScene("degraded_base.scene", kDropsOneField);
    const fs::path cleanScene = WriteScene("clean_add.scene", kLoadsCleanly);

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(degradedScene));
    ASSERT_TRUE(doc.GetLastLoadDegraded().has_value());
    const std::size_t before = doc.GetLastLoadDegraded()->SkippedCount();

    ASSERT_TRUE(doc.LoadSceneAdditive(cleanScene));

    ASSERT_TRUE(doc.GetLastLoadDegraded().has_value())
        << "the scene file still has the line; adding entities did not recover it";
    EXPECT_EQ(doc.GetLastLoadDegraded()->SkippedCount(), before);
    EXPECT_FALSE(doc.Save()) << "and Save is still guarded";
}

// A new scene is not the degraded one.
TEST_F(SceneLoadFailureTests, NewSceneClearsTheDegradedRecord)
{
    const fs::path scene = WriteScene("degraded_then_new.scene", kLoadsDegraded);

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(scene));
    ASSERT_TRUE(doc.GetLastLoadDegraded().has_value());

    doc.NewSceneUntitled(nullptr);
    EXPECT_FALSE(doc.GetLastLoadDegraded().has_value());
}

// Opening a clean scene afterwards must not leave the previous scene's warning standing.
TEST_F(SceneLoadFailureTests, ACleanOpenClearsTheDegradedRecord)
{
    const fs::path degradedScene = WriteScene("degraded_first.scene", kLoadsDegraded);
    const fs::path cleanScene = WriteScene("clean_second.scene", kLoadsCleanly);

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(degradedScene));
    ASSERT_TRUE(doc.GetLastLoadDegraded().has_value());

    ASSERT_TRUE(doc.OpenSceneReplace(cleanScene));
    EXPECT_FALSE(doc.GetLastLoadDegraded().has_value());
    EXPECT_TRUE(doc.Save()) << "a clean document saves without a prompt";
}

// A load that fails after the clear destroys the document the degraded record described, so the record goes with it.
TEST_F(SceneLoadFailureTests, PostClearFailureClearsTheDegradedRecordOfTheSceneItDestroyed)
{
    const fs::path degradedScene = WriteScene("degraded_before_fail.scene", kLoadsDegraded);

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(degradedScene));
    ASSERT_TRUE(doc.GetLastLoadDegraded().has_value());

    ASSERT_NO_FATAL_FAILURE(FailAfterTheClear(doc, world, WriteTwoEntities("two.scene")));

    EXPECT_FALSE(doc.GetLastLoadDegraded().has_value());
}

// The other half of the rule, and the reason the reset is not unconditional: a failure BEFORE the
// clear leaves the degraded document open and still degraded, so its record — and the save guard
// that depends on it — must survive.
TEST_F(SceneLoadFailureTests, PreClearFailureKeepsTheDegradedRecordOfTheSceneStillOpen)
{
    const fs::path degradedScene = WriteScene("degraded_kept.scene", kDropsOneField);
    const fs::path failingScene = WriteScene("fails_before_clear.scene", kFailsBeforeClear);

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(degradedScene));
    ASSERT_TRUE(doc.GetLastLoadDegraded().has_value());

    EXPECT_FALSE(doc.OpenSceneReplace(failingScene));

    const auto& failure = doc.GetLastLoadFailure();
    ASSERT_TRUE(failure.has_value());
    ASSERT_FALSE(failure->WorldCleared) << "this test needs the world left untouched";

    const auto& degraded = doc.GetLastLoadDegraded();
    ASSERT_TRUE(degraded.has_value())
        << "the degraded scene is still the open document — its warning still applies";
    EXPECT_EQ(degraded->DocumentPath.lexically_normal(), degradedScene.lexically_normal());
    EXPECT_FALSE(doc.Save()) << "and the guard it feeds must still refuse";
}

// The whole point of preserving the authored text, end to end through the editor's own save path:
// open a scene this build cannot fully read, accept the overwrite, and the value is still in the
// file. Without preservation this is where the user's data would quietly become a default.
TEST_F(SceneLoadFailureTests, AnAcceptedSaveWritesThePreservedTextBackNotTheDefault)
{
    const fs::path scene = WriteScene("degraded_preserve.scene",
                                      "[scene name=\"Preserve\" version=1]\n"
                                      "\n"
                                      "[entity id=\"lamp\"]\n"
                                      "Light.enabled = true\n"
                                      "Light.type = NotANumber\n"
                                      "Light.intensity = 7\n");

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(scene));
    ASSERT_TRUE(doc.GetLastLoadDegraded().has_value());
    std::string census;
    for (const auto& sk : doc.GetLastLoadDegraded()->Census.skips)
        census += " [" + sk.component + "." + sk.field + " preserved=" +
                  (sk.preserved ? "1" : "0") + " msg=" + sk.message + "]";
    ASSERT_EQ(doc.GetLastLoadDegraded()->DroppedCount(), 0u)
        << "a known field's text is preserved, so this save loses nothing:" << census;

    ASSERT_TRUE(doc.Save(Editor::DegradedSavePolicy::SaveAnyway));

    const std::vector<char> after = ReadAllBytes(scene);
    const std::string text(after.begin(), after.end());
    EXPECT_NE(text.find("Light.type = NotANumber"), std::string::npos)
        << "the authored value must survive the round trip:\n"
        << text;
}

// A save after the stop has no file to write over, and a Save As writes nothing of either scene.
TEST_F(SceneLoadFailureTests, ASaveAfterAStopAfterTheClearWritesNothingOfEitherScene)
{
    const fs::path good = WriteScene("precious.scene", "[scene name=\"Good\" version=1]\n\n; an outgoing line\n"
                                                       "[entity id=\"fine_one\"]\nTransform.position = (4, 5, 6)\n");
    const fs::path bad = WriteTwoEntities("two.scene");
    const std::vector<char> before = ReadAllBytes(good);

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(good));
    ASSERT_NO_FATAL_FAILURE(FailAfterTheClear(doc, world, bad));

    EXPECT_FALSE(doc.Save()) << "an untitled document asks for a name";
    EXPECT_EQ(ReadAllBytes(good), before);
    const fs::path empty = m_Dir / "empty.scene";
    ASSERT_TRUE(doc.SaveAs(empty)) << doc.GetLastSaveFailure().value_or("");
    const std::vector<char> bytes = ReadAllBytes(empty);
    const std::string_view text(bytes.data(), bytes.size());
    for (const std::string_view part : {"; an outgoing line", "; a comment of the scene", "[entity"})
        EXPECT_EQ(text.find(part), std::string_view::npos) << part << " is in\n" << text;
}

// A failure before the clear costs the user nothing and keeps the document. The stop after the clear comes first: its
// WorldCleared must not carry over to the next failure.
TEST_F(SceneLoadFailureTests, FailureBeforeClearKeepsTheOpenDocument)
{
    const fs::path good = MintGoodScene("kept.scene");
    const fs::path bad = WriteScene("dupes.scene", kFailsBeforeClear);

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_NO_FATAL_FAILURE(FailAfterTheClear(doc, world, WriteTwoEntities("two.scene")));
    ASSERT_TRUE(doc.OpenSceneReplace(good));

    EXPECT_FALSE(doc.OpenSceneReplace(bad));

    ASSERT_TRUE(doc.GetLastLoadFailure().has_value());
    EXPECT_FALSE(doc.GetLastLoadFailure()->WorldCleared);
    ASSERT_TRUE(doc.GetScenePath().has_value());
    EXPECT_EQ(*doc.GetScenePath(), good);
}

// A recorded failure that outlives its world is a false alarm — worse than
// silence, because the next reader stops believing the field.
TEST_F(SceneLoadFailureTests, TheNextSuccessfulOpenClearsTheRecord)
{
    const fs::path good = MintGoodScene("recover.scene");

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_NO_FATAL_FAILURE(FailAfterTheClear(doc, world, WriteTwoEntities("two.scene")));

    ASSERT_TRUE(doc.OpenSceneReplace(good));
    EXPECT_FALSE(doc.GetLastLoadFailure().has_value());
    ASSERT_TRUE(doc.GetScenePath().has_value());
    EXPECT_EQ(*doc.GetScenePath(), good);
}

TEST_F(SceneLoadFailureTests, NewSceneClearsTheRecord)
{
    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_NO_FATAL_FAILURE(FailAfterTheClear(doc, world, WriteTwoEntities("two.scene")));

    doc.NewSceneUntitled(nullptr);
    EXPECT_FALSE(doc.GetLastLoadFailure().has_value());
}

// A failed additive load leaves the open document as it was: no entity of the file, no unsaved
// change and nothing to undo.
TEST_F(SceneLoadFailureTests, AdditiveFailureRecordsWithoutTakingTheDocument)
{
    const fs::path good = MintGoodScene("host.scene");
    const fs::path bad = WriteTwoEntities("two.scene");

    World world;
    Editor::UndoRedoService undo;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    doc.SetUndoRedoService(&undo);
    ASSERT_TRUE(doc.OpenSceneReplace(good));
    const auto entitiesBefore = world.GetEntityCount();
    ASSERT_FALSE(undo.CanUndo());

    // The memory for entities ends at the second one of the file.
    ECS::WorldTestAccess::SetEntityLimit(world, entitiesBefore + 1);
    EXPECT_FALSE(doc.LoadSceneAdditive(bad));

    EXPECT_EQ(world.GetEntityCount(), entitiesBefore);
    EXPECT_FALSE(undo.CanUndo());
    EXPECT_FALSE(doc.IsDirty());

    ASSERT_TRUE(doc.GetLastLoadFailure().has_value());
    EXPECT_FALSE(doc.GetLastLoadFailure()->WorldCleared);
    EXPECT_EQ(doc.GetLastLoadFailure()->DocumentPath, bad);
    ASSERT_TRUE(doc.GetScenePath().has_value());
    EXPECT_EQ(*doc.GetScenePath(), good);
}

// The next load that succeeds supersedes the record of a failure, also one that adds its entities to the open scene.
TEST_F(SceneLoadFailureTests, AnAdditiveLoadThatSucceedsClearsTheFailureBeforeIt)
{
    const fs::path host = MintGoodScene("host.scene");
    const fs::path bad = WriteScene("dupes.scene", kFailsBeforeClear);
    const fs::path added = WriteScene("added.scene", kLoadsCleanly);

    World world;
    Editor::SceneDocumentManager doc;
    doc.SetWorld(&world);
    ASSERT_TRUE(doc.OpenSceneReplace(host));
    ASSERT_FALSE(doc.LoadSceneAdditive(bad));
    ASSERT_TRUE(doc.GetLastLoadFailure().has_value());
    ASSERT_FALSE(doc.GetLastLoadFailure()->WorldCleared);

    ASSERT_TRUE(doc.LoadSceneAdditive(added));

    EXPECT_FALSE(doc.GetLastLoadFailure().has_value());
    ASSERT_TRUE(doc.GetScenePath().has_value());
    EXPECT_EQ(*doc.GetScenePath(), host);
}

// The debug server and the window title read the failure from the controller. The open that succeeds comes first, so
// that the controller has a path to drop.
TEST_F(SceneLoadFailureTests, ControllerSurfacesTheFailureThroughTheOpenFunnel)
{
    const fs::path good = MintGoodScene("outgoing.scene");
    const fs::path bad = WriteTwoEntities("two.scene");

    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);

    ScopedUserDataRedirect prefsGuard(m_Dir);
    EXPECT_FALSE(controller.GetLastSceneLoadFailure().has_value());
    Open(controller, good);
    ASSERT_FALSE(controller.GetLastSceneLoadFailure().has_value());
    ASSERT_EQ(controller.GetActiveScenePath(), std::optional<fs::path>(good));

    ASSERT_NO_FATAL_FAILURE(FailAfterTheClear(controller, world, bad));

    EXPECT_EQ(controller.GetLastSceneLoadFailure()->DocumentPath, bad);
    EXPECT_FALSE(controller.GetActiveScenePath().has_value());
}

namespace
{
// Does nothing to the world; the undo STACK is the state under test. What a
// real command would carry is EntityHandles into the world the failed open
// destroyed — SceneSwapOrdering.RetireAfterClearDestroysAnEntityOfTheIncomingScene
// is the live-world proof that such a handle silently aliases an entity of
// whatever loads next, which is why the stack cannot be allowed to survive.
class NoopCommand final : public Editor::IEditorCommand
{
  public:
    const char* GetName() const override { return "Noop"; }
    void Do() override {}
    void Undo() override {}
};
} // namespace

// A post-clear failure destroys the world the undo history was recorded against, so the stack goes with it, as in a
// swap that succeeds.
TEST_F(SceneLoadFailureTests, FailureAfterClearClearsTheUndoStack)
{
    const fs::path good = MintGoodScene("outgoing.scene");

    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::UndoRedoService undo;
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, &undo);

    ScopedUserDataRedirect prefsGuard(m_Dir);
    controller.RequestOpenScene(good, /*additive*/ false,
                                Editor::SceneEditorController::OpenRestorePolicy::Discard);
    controller.Update(nullptr);
    ASSERT_TRUE(controller.GetActiveScenePath().has_value());

    undo.Execute(std::make_unique<NoopCommand>());
    ASSERT_EQ(undo.GetUndoCount(), 1u);

    ASSERT_NO_FATAL_FAILURE(FailAfterTheClear(controller, world, WriteTwoEntities("two.scene")));

    EXPECT_EQ(undo.GetUndoCount(), 0u);
}

// The control: a failure that never reached the clear left the world — and so
// the history — exactly as it was. Dropping undo for it would be its own data
// loss, and would make the fix above indistinguishable from "clear on any
// failed open".
TEST_F(SceneLoadFailureTests, FailureBeforeClearKeepsTheUndoStack)
{
    const fs::path good = MintGoodScene("kept.scene");
    const fs::path bad = WriteScene("dupes.scene", kFailsBeforeClear);

    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::UndoRedoService undo;
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, &undo);

    ScopedUserDataRedirect prefsGuard(m_Dir);
    controller.RequestOpenScene(good, /*additive*/ false,
                                Editor::SceneEditorController::OpenRestorePolicy::Discard);
    controller.Update(nullptr);

    undo.Execute(std::make_unique<NoopCommand>());
    ASSERT_EQ(undo.GetUndoCount(), 1u);

    controller.RequestOpenScene(bad, /*additive*/ false,
                                Editor::SceneEditorController::OpenRestorePolicy::Discard);
    controller.Update(nullptr);
    ASSERT_TRUE(controller.GetLastSceneLoadFailure().has_value());
    ASSERT_FALSE(controller.GetLastSceneLoadFailure()->WorldCleared);

    EXPECT_EQ(undo.GetUndoCount(), 1u) << "the document survived; its history still applies to it";
}

// ---------------------------------------------------------------------------
// What the user sees. The record above is read by the debug server and the
// window title; a person at the editor reads neither, so a failed open has to
// put the loader's own words in front of them and say which world they are
// looking at.
// ---------------------------------------------------------------------------

namespace
{
// The text of the modal on screen, top to bottom: every Label carrying
// "modal-message" inside the overlay carrying "visible", one per line, skipping
// blocks taken out of layout with the editor's "hidden" class. Empty when no
// modal is showing.
void AppendVisibleModalText(const UIElement& element, bool insideVisibleModal, std::string& out)
{
    if (element.HasClass("hidden"))
        return;
    const bool visible =
        insideVisibleModal || (element.HasClass("modal-overlay") && element.HasClass("visible"));
    if (visible && element.HasClass("modal-message"))
    {
        if (const auto* label = dynamic_cast<const Label*>(&element))
            out += label->GetText() + "\n";
    }
    for (const auto& child : element.GetChildren())
        AppendVisibleModalText(*child, visible, out);
}

std::string VisibleModalMessage(const UIElement& root)
{
    std::string text;
    AppendVisibleModalText(root, false, text);
    return text;
}

// The labels of the buttons the visible modal shows, skipping any its owner took
// out of layout with the editor's "hidden" class.
void AppendVisibleModalButtons(const UIElement& element, bool insideVisibleModal, std::vector<std::string>& out)
{
    if (element.HasClass("hidden"))
        return;
    const bool visible =
        insideVisibleModal || (element.HasClass("modal-overlay") && element.HasClass("visible"));
    if (visible)
    {
        if (const auto* button = dynamic_cast<const Button*>(&element))
        {
            out.push_back(button->GetText());
            return;
        }
    }
    for (const auto& child : element.GetChildren())
        AppendVisibleModalButtons(*child, visible, out);
}
} // namespace

// The common failure: the file is rejected before World::Clear, and the scene
// that was open is still the one on screen. Without the notice the user sees
// that scene and believes the open did nothing, or that their file is gone.
TEST_F(SceneLoadFailureTests, FailedOpenShowsTheLoaderErrorAndSaysThePreviousSceneStaysOpen)
{
    const fs::path good = MintGoodScene("kept.scene");
    const fs::path bad = WriteScene("dupes.scene", kFailsBeforeClear);

    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);

    ScopedUserDataRedirect prefsGuard(m_Dir);
    controller.RequestOpenScene(good, /*additive*/ false,
                                Editor::SceneEditorController::OpenRestorePolicy::Discard);
    controller.Update(nullptr);
    ASSERT_TRUE(controller.GetActiveModalKind().empty()) << "a clean open raises nothing";

    controller.RequestOpenScene(bad, /*additive*/ false,
                                Editor::SceneEditorController::OpenRestorePolicy::Discard);
    controller.Update(nullptr);
    const auto& failure = controller.GetLastSceneLoadFailure();
    ASSERT_TRUE(failure.has_value());
    ASSERT_FALSE(failure->WorldCleared);
    ASSERT_FALSE(failure->Message.empty()) << "the loader must have said why for the notice to carry it";

    EXPECT_EQ(controller.GetActiveModalKind(), "loadFailed");
    const std::string shown = VisibleModalMessage(root);
    // The cause first, where it is second, what is on screen last.
    const std::size_t cause = shown.find(failure->Message);
    ASSERT_GT(failure->ErrorLine, 0);
    const std::string where = PathToUtf8(failure->ErrorFile.filename()) + ":" + std::to_string(failure->ErrorLine);
    const std::size_t location = shown.find(where);
    const std::string state = "dupes.scene did not load. kept.scene stays open.";
    const std::size_t stateAt = shown.find(state);
    EXPECT_NE(cause, std::string::npos) << "the loader's own words, not a paraphrase: " << shown;
    EXPECT_NE(location, std::string::npos) << "expected '" << where << "' in: " << shown;
    EXPECT_NE(stateAt, std::string::npos) << "the scene still open is named: " << shown;
    EXPECT_LT(cause, location) << shown;
    EXPECT_LT(location, stateAt) << shown;
    std::vector<std::string> buttons;
    AppendVisibleModalButtons(root, false, buttons);
    EXPECT_EQ(buttons, std::vector<std::string>{"OK"})
        << "a notice offers one acknowledgement; Cancel is taken out of layout";
    ASSERT_TRUE(controller.GetActiveScenePath().has_value());
    EXPECT_EQ(*controller.GetActiveScenePath(), good) << "and that is the scene the document still names";

    std::string error;
    ASSERT_TRUE(controller.RespondToActiveModal("ok", &error)) << error;
    EXPECT_TRUE(controller.GetActiveModalKind().empty());
    EXPECT_TRUE(VisibleModalMessage(root).empty());
}

// After the clear the previous scene is gone, and the world is empty. The notice says both, and that no file changed.
// The next open that fails before the clear finds an untitled scene.
TEST_F(SceneLoadFailureTests, FailedOpenAfterClearSaysThatTheWorldIsEmpty)
{
    const fs::path good = MintGoodScene("outgoing.scene");
    const fs::path bad = WriteTwoEntities("two.scene");
    const fs::path dupes = WriteScene("dupes.scene", kFailsBeforeClear);

    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);

    ScopedUserDataRedirect prefsGuard(m_Dir);
    Open(controller, good);
    ASSERT_NO_FATAL_FAILURE(FailAfterTheClear(controller, world, bad));

    EXPECT_EQ(controller.GetActiveModalKind(), "loadFailed");
    std::string shown = VisibleModalMessage(root);
    EXPECT_NE(shown.find(controller.GetLastSceneLoadFailure()->Message), std::string::npos) << shown;
    EXPECT_NE(shown.find("two.scene did not load. outgoing.scene closed before the error, and the world is empty. The "
                         "files on disk are unchanged."),
              std::string::npos)
        << shown;
    EXPECT_FALSE(controller.IsSceneDirty());
    std::string error;
    ASSERT_TRUE(controller.RespondToActiveModal("ok", &error)) << error;

    Open(controller, dupes);
    shown = VisibleModalMessage(root);
    EXPECT_NE(shown.find("dupes.scene did not load. The untitled scene stays open."), std::string::npos) << shown;
}

// The person sees why a save did not write the file: in the Save As dialog, and after "Save" in the question that comes
// before another scene opens.
TEST_F(SceneLoadFailureTests, ARefusedSaveSaysWhyInANotice)
{
    const fs::path degraded = WriteScene("degraded.scene", kDropsOneField);
    const std::vector<char> before = ReadAllBytes(degraded);
    const fs::path other = MintGoodScene("other.scene");
    ScopedUserDataRedirect prefsGuard(m_Dir);
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    std::string error;
    const auto expectRefusal = [&]
    {
        const std::string shown = VisibleModalMessage(root);
        EXPECT_NE(shown.find("degraded.scene' was not saved: "), std::string::npos) << shown;
        EXPECT_NE(shown.find("under another name"), std::string::npos) << shown;
        EXPECT_EQ(ReadAllBytes(degraded), before);
        EXPECT_TRUE(controller.RespondToActiveModal("ok", &error)) << error;
    };

    Open(controller, degraded);
    ASSERT_NO_FATAL_FAILURE(EditorTesting::SaveInTheDialog(root, degraded));
    expectRefusal();

    controller.GetDocument()->MarkDirty();
    // A person opens this scene: the policy of a tool answers the question.
    controller.RequestOpenScene(other, /*additive*/ false);
    controller.Update(nullptr);
    ASSERT_EQ(controller.GetActiveModalKind(), "saveChanges");
    ASSERT_TRUE(controller.RespondToActiveModal("save", &error)) << error;
    expectRefusal();
}

// The world holds an instance of a prefab that the project does not have, so the first save is refused.
TEST_F(SceneLoadFailureTests, ARefusedSaveAsEndsTheQuitThatWaitedForIt)
{
    const fs::path other = MintGoodScene("other.scene");
    ScopedUserDataRedirect prefsGuard(m_Dir);
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    const ECS::EntityHandle crate = world.CreateEntity();
    world.AddComponentImmediate(crate, Components::PrefabInstance{GUID::Generate()});
    std::string error;
    controller.GetDocument()->MarkDirty();
    int quits = 0;
    int stays = 0;
    controller.PromptSaveBefore("quitting", [&quits](bool) { ++quits; }, [&stays]() { ++stays; });
    ASSERT_TRUE(controller.RespondToActiveModal("save", &error)) << error;

    ASSERT_NO_FATAL_FAILURE(EditorTesting::SaveInTheDialog(root, other));
    EXPECT_EQ(stays, 1);
    ASSERT_TRUE(controller.RespondToActiveModal("ok", &error)) << "the notice of the save: " << error;
    world.DestroyEntityImmediate(crate);
    controller.RequestSaveScene();
    ASSERT_NO_FATAL_FAILURE(EditorTesting::SaveInTheDialog(root, other));
    EXPECT_FALSE(controller.IsSceneDirty()) << controller.GetDocument()->GetLastSaveFailure().value_or("");
    EXPECT_EQ(quits, 0) << "the later save started the quit";
}

// A notice describes the open that raised it. A later open that succeeds makes
// it false, so it goes with that open rather than waiting to be dismissed.
TEST_F(SceneLoadFailureTests, ALaterOpenTakesTheFailureNoticeDown)
{
    const fs::path good = MintGoodScene("later.scene");
    const fs::path bad = WriteScene("dupes.scene", kFailsBeforeClear);

    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);

    ScopedUserDataRedirect prefsGuard(m_Dir);
    controller.RequestOpenScene(bad, /*additive*/ false,
                                Editor::SceneEditorController::OpenRestorePolicy::Discard);
    controller.Update(nullptr);
    ASSERT_EQ(controller.GetActiveModalKind(), "loadFailed")
        << "the take-down below is only meaningful if the notice went up";

    controller.RequestOpenScene(good, /*additive*/ false,
                                Editor::SceneEditorController::OpenRestorePolicy::Discard);
    controller.Update(nullptr);
    EXPECT_FALSE(controller.GetLastSceneLoadFailure().has_value());
    EXPECT_TRUE(controller.GetActiveModalKind().empty());
    EXPECT_TRUE(VisibleModalMessage(root).empty());
}
} // namespace

TEST_F(SceneLoadFailureTests, AdditiveLoadOwnsItsSceneRevisionAcrossSave)
{
    const auto file = WriteScene("added.scene", kLoadsCleanly);
    World world;
    Editor::EditorChangeNotifications notifications;
    Editor::UndoRedoService undo;
    Editor::SceneDocumentManager document;
    document.SetWorld(&world);
    document.SetUndoRedoService(&undo);
    document.SetChangeNotifications(&notifications);
    document.MarkClean();
    ASSERT_TRUE(document.LoadSceneAdditive(file));
    EXPECT_TRUE(document.IsDirty());
    ASSERT_TRUE(undo.CanUndo());
    const auto addedCount = world.GetEntityCount();
    undo.Undo();
    EXPECT_FALSE(document.IsDirty());
    EXPECT_LT(world.GetEntityCount(), addedCount);
    undo.Redo();
    document.MarkClean();
    undo.Undo();
    EXPECT_TRUE(document.IsDirty());
    undo.Redo();
    EXPECT_FALSE(document.IsDirty());
}
