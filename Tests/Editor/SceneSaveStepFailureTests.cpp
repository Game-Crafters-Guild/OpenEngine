// A step of a scene save that throws must not end the Editor or lose the save. Every step before the
// scene's bytes are written (the captures, the terrain payloads, the material-library mint, the
// navigation data) feeds the file, so a throw there stops the save: the call returns false, the old
// file stays whole, the scene stays unsaved, and the error names the step. The captures are the seam:
// they are steps of the same kind and the save calls them through a callback a test can set.
#include <gtest/gtest.h>

#include "EditorChangeNotifications.h"
#include "SceneBackupTestFolders.h"
#include "Scene/SceneBackupRecovery.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"

#include "AssetCore/GUID.h"
#include "Components/PrefabInstance.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/World.h"
#include "FileSystem/FileSystem.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "UI/Controls/Label.h"
#include "UI/UIElement.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#if defined(_WIN32)
#include <process.h>
#else
#include <unistd.h>
#endif

namespace
{
using namespace GameEngine;
using GameEngine::ECS::World;

std::vector<char> ReadAllBytes(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    return std::vector<char>((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

// Keeps the log lines written while it lives.
class LogLines
{
  public:
    LogLines()
    {
        Logger::Log::Initialize({Logger::LogLevel::Info, false});
        auto sink = std::make_unique<Logger::CallbackSink>();
        m_Sink = sink.get();
        Logger::Log::AddSink(std::move(sink));
        m_CallbackId = m_Sink->RegisterCallback(
            [this](const Logger::LogMessage& message)
            {
                std::lock_guard<std::mutex> lock(m_Mutex);
                m_Lines.push_back(std::string(message.Message));
            });
    }
    ~LogLines() { m_Sink->UnregisterCallback(m_CallbackId); }
    LogLines(const LogLines&) = delete;
    LogLines& operator=(const LogLines&) = delete;

    bool AnyContainsBoth(const std::string& a, const std::string& b)
    {
        Logger::Log::Flush();
        std::lock_guard<std::mutex> lock(m_Mutex);
        return std::any_of(m_Lines.begin(), m_Lines.end(), [&](const std::string& line)
                           { return line.find(a) != std::string::npos && line.find(b) != std::string::npos; });
    }

  private:
    Logger::CallbackSink* m_Sink = nullptr;
    uint64 m_CallbackId = 0;
    std::mutex m_Mutex;
    std::vector<std::string> m_Lines;
};

// One folder per process: EditorTests processes can run side by side.
std::filesystem::path ProcessScratchRoot()
{
#if defined(_WIN32)
    const auto pid = static_cast<unsigned long>(_getpid());
#else
    const auto pid = static_cast<unsigned long>(getpid());
#endif
    return std::filesystem::temp_directory_path() / ("ge-save-step-failure-" + std::to_string(pid));
}

class SceneSaveStepFailureTests : public ::testing::Test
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
        std::filesystem::remove_all(m_Dir, ec);
        std::filesystem::create_directories(m_Dir, ec);
    }

    // Removes the scratch folder and the backups that autosave keeps for its scenes in the editor folder.
    void TearDown() override
    {
        std::error_code ec;
        for (auto it = std::filesystem::directory_iterator(m_Dir, ec);
             !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
        {
            if (it->path().extension() == ".scene")
                std::filesystem::remove_all(Editor::SceneBackupFolderFor(it->path()), ec);
        }
        ec.clear();
        SceneBackupTests::RemoveBackupFoldersOfScratch(m_Dir);
        std::filesystem::remove_all(m_Dir, ec);
    }

    // A Transform makes the entity reach the file, so the byte comparisons can see a change.
    static void AddPlacedEntity(World& world, float x)
    {
        ECS::EntityHandle e = world.CreateEntity();
        Components::Transform xf{};
        xf.Position.X = x;
        world.AddComponentImmediate(e, xf);
        world.ProcessCommands();
    }

    // A document saved to `<name>.scene`, then changed and marked unsaved, so that a save that went
    // through would change the file.
    void MakeChangedDocument(World& world, Editor::SceneDocumentManager& doc, std::filesystem::path& outPath,
                             const std::string& name)
    {
        doc.SetWorld(&world);
        AddPlacedEntity(world, 1.0f);
        outPath = m_Dir / (name + ".scene");
        ASSERT_TRUE(doc.SaveAs(outPath));
        AddPlacedEntity(world, 2.0f);
        doc.MarkDirty();
        ASSERT_TRUE(doc.IsDirty());
    }

    bool AnyTemporaryFileLeft() const
    {
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(m_Dir, ec))
            if (entry.path().extension() == ".tmp")
                return true;
        return false;
    }

    std::filesystem::path m_Dir;
};

TEST_F(SceneSaveStepFailureTests, AThrowingStepStopsTheSaveAndKeepsTheOldFile)
{
    World world;
    Editor::SceneDocumentManager doc;
    std::filesystem::path scene;
    MakeChangedDocument(world, doc, scene, "step-throws");
    const std::vector<char> before = ReadAllBytes(scene);
    doc.SetHierarchyUiCaptureForSave([]() -> Scene::SceneHierarchyUi { throw std::runtime_error("capture broke"); });
    LogLines log;

    bool saved = true;
    EXPECT_NO_THROW(saved = doc.Save());

    EXPECT_FALSE(saved);
    EXPECT_EQ(ReadAllBytes(scene), before) << "a stopped save must leave the old file whole";
    EXPECT_TRUE(doc.IsDirty()) << "the work is still only in the Editor";
    EXPECT_FALSE(AnyTemporaryFileLeft());
    EXPECT_TRUE(log.AnyContainsBoth("hierarchy", "capture broke")) << "the error names the step and why";
    EXPECT_NE(doc.GetLastSaveFailure().value_or("").find("capture broke. The scene file is as it was"),
              std::string::npos)
        << doc.GetLastSaveFailure().value_or("");

    // The failure leaves nothing behind that stops the next save.
    doc.SetHierarchyUiCaptureForSave(nullptr);
    EXPECT_TRUE(doc.Save());
    EXPECT_NE(ReadAllBytes(scene), before);
    EXPECT_FALSE(doc.IsDirty());
}

// The user's Save command shows a notice that names the step that stopped the save and its reason.
TEST_F(SceneSaveStepFailureTests, AStoppedSaveCommandShowsTheStepAndTheReason)
{
    World world;
    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->SaveAs(m_Dir / "notice.scene"));
    doc->MarkDirty();
    controller.SetHierarchyUiCaptureForSave([]() -> Scene::SceneHierarchyUi { throw std::runtime_error("capture broke"); });

    controller.RequestSaveScene();

    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const auto* message = dynamic_cast<const Label*>(root.FindById("confirm-action-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_NE(message->GetText().find("'hierarchy state capture' failed: capture broke"), std::string::npos)
        << message->GetText();
    EXPECT_TRUE(controller.IsSceneDirty());
}

TEST_F(SceneSaveStepFailureTests, AThrowingStepStopsSaveAsAndKeepsTheTargetWhole)
{
    World world;
    Editor::SceneDocumentManager doc;
    std::filesystem::path source;
    MakeChangedDocument(world, doc, source, "save-as-source");
    const std::filesystem::path target = m_Dir / "save-as-target.scene";
    {
        std::ofstream out(target, std::ios::binary);
        out << "# the target's own bytes\n";
    }
    const std::vector<char> targetBefore = ReadAllBytes(target);
    doc.SetEditorCameraCapture([]() -> Scene::SceneEditorCamera { throw std::runtime_error("camera broke"); });
    LogLines log;

    bool saved = true;
    EXPECT_NO_THROW(saved = doc.SaveAs(target));

    EXPECT_FALSE(saved);
    EXPECT_EQ(ReadAllBytes(target), targetBefore) << "a stopped Save As must not write over its target";
    ASSERT_TRUE(doc.GetScenePath().has_value());
    EXPECT_EQ(*doc.GetScenePath(), source) << "the document keeps its path";
    EXPECT_TRUE(doc.IsDirty());
    EXPECT_FALSE(AnyTemporaryFileLeft());
    EXPECT_TRUE(log.AnyContainsBoth("camera", "camera broke"));
}

TEST_F(SceneSaveStepFailureTests, AThrowingStepFailsTheAutosaveBackup)
{
    World world;
    Editor::SceneDocumentManager doc;
    std::filesystem::path scene;
    MakeChangedDocument(world, doc, scene, "backup-step-throws");
    const std::vector<char> before = ReadAllBytes(scene);
    doc.SetHierarchyUiCaptureForSave([]() -> Scene::SceneHierarchyUi { throw std::runtime_error("capture broke"); });
    LogLines log;

    Editor::SceneBackupWrite result = Editor::SceneBackupWrite::Written;
    EXPECT_NO_THROW(result = doc.SaveBackupCopy());

    EXPECT_EQ(result, Editor::SceneBackupWrite::Failed);
    EXPECT_EQ(ReadAllBytes(scene), before) << "the backup never touches the scene";
    EXPECT_TRUE(doc.IsDirty());
    EXPECT_FALSE(AnyTemporaryFileLeft());
    EXPECT_TRUE(log.AnyContainsBoth("hierarchy", "capture broke"));

    // The failure leaves no file at the backup name that refuses the next backup.
    doc.SetHierarchyUiCaptureForSave(nullptr);
    EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
}

// A backup that an autosave could not replace is older than the last changes, until an autosave writes it again.
TEST_F(SceneSaveStepFailureTests, AFailedAutosaveLeavesABackupThatIsMarkedOlder)
{
    World world;
    Editor::SceneDocumentManager doc;
    std::filesystem::path scene;
    MakeChangedDocument(world, doc, scene, "older-backup");
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EXPECT_FALSE(Editor::ScanForSceneRecovery(scene).OlderThanLastChanges);

    doc.SetHierarchyUiCaptureForSave([]() -> Scene::SceneHierarchyUi { throw std::runtime_error("capture broke"); });
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Failed);
    EXPECT_TRUE(Editor::ScanForSceneRecovery(scene).OlderThanLastChanges);

    doc.SetHierarchyUiCaptureForSave(nullptr);
    ASSERT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EXPECT_FALSE(Editor::ScanForSceneRecovery(scene).OlderThanLastChanges);
}

// A refused load of a game module took the type of a placed component away: the save and the autosave backup stop, and
// the reason names the module. When the module is loaded again, both write.
TEST_F(SceneSaveStepFailureTests, AComponentWhoseModuleIsNotLoadedStopsTheSaveAndTheBackup)
{
    constexpr std::string_view kModule = "SaveStepGame";
    const std::string component = "SaveStepArmor";
    const auto registerComponent = [&]
    {
        const ECS::ActiveRegistrationModuleScope stamp(kModule, 1);
        return ECS::ComponentRegistry::RegisterBlobComponent(component, sizeof(int));
    };
    World world;
    Editor::SceneDocumentManager doc;
    std::filesystem::path scene;
    MakeChangedDocument(world, doc, scene, "module-not-loaded");
    const ECS::ComponentTypeId type = registerComponent();
    const int armor = 22;
    ASSERT_TRUE(world.SetComponentBytesImmediate(world.CreateEntity(), type, &armor, sizeof(armor)));
    const std::vector<char> before = ReadAllBytes(scene);
    ASSERT_EQ(ECS::ComponentRegistry::PurgeModuleComponents(kModule, 1), 1u);
    LogLines log;

    EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Failed);
    EXPECT_TRUE(log.AnyContainsBoth("failed to save", "of the native module 'SaveStepGame'"));
    EXPECT_FALSE(doc.Save());
    ASSERT_TRUE(doc.GetLastSaveFailure().has_value());
    EXPECT_NE(doc.GetLastSaveFailure()->find("of the native module 'SaveStepGame'"), std::string::npos)
        << *doc.GetLastSaveFailure();
    EXPECT_EQ(ReadAllBytes(scene), before);
    EXPECT_TRUE(doc.IsDirty());

    ASSERT_EQ(registerComponent(), type);
    EXPECT_EQ(doc.SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    EXPECT_TRUE(doc.Save());
    ECS::ComponentRegistry::UnregisterComponentForTests(type);
}

// The message about an unknown prefab ends with a period, and the notice goes on after it.
TEST_F(SceneSaveStepFailureTests, ACauseThatEndsWithAPeriodGetsNoSecondOne)
{
    World world;
    Editor::SceneDocumentManager doc;
    std::filesystem::path scene;
    MakeChangedDocument(world, doc, scene, "unknown-prefab");
    world.AddComponentImmediate(world.CreateEntity(), Components::PrefabInstance{GUID::Generate()});

    EXPECT_FALSE(doc.Save());

    ASSERT_TRUE(doc.GetLastSaveFailure().has_value());
    EXPECT_NE(doc.GetLastSaveFailure()->find(". The scene keeps its unsaved changes"), std::string::npos)
        << *doc.GetLastSaveFailure();
    EXPECT_EQ(doc.GetLastSaveFailure()->find(".. The scene"), std::string::npos) << *doc.GetLastSaveFailure();
}

// A read-only target makes the save fail at its rename, and the target keeps its bytes. What the file holds then is said
// by the write, which knows it, and by nobody else: a browser can lose the file at this step.
TEST_F(SceneSaveStepFailureTests, AFailedSaveAsWriteKeepsTheTargetWhole)
{
    World world;
    Editor::SceneDocumentManager doc;
    std::filesystem::path source;
    MakeChangedDocument(world, doc, source, "write-fails-source");
    const std::filesystem::path target = m_Dir / "write-fails-target.scene";
    {
        std::ofstream out(target, std::ios::binary);
        out << "# the target's own bytes\n";
    }
    const std::vector<char> targetBefore = ReadAllBytes(target);
    constexpr std::filesystem::perms kAllWrite =
        std::filesystem::perms::owner_write | std::filesystem::perms::group_write | std::filesystem::perms::others_write;
    std::filesystem::permissions(target, kAllWrite, std::filesystem::perm_options::remove);

    EXPECT_FALSE(doc.SaveAs(target));

    std::filesystem::permissions(target, std::filesystem::perms::owner_write, std::filesystem::perm_options::add);
    EXPECT_EQ(ReadAllBytes(target), targetBefore) << "a failed write must leave the target as it was";
    const std::string failure = doc.GetLastSaveFailure().value_or("");
    EXPECT_NE(failure.find("the file is read-only; the file is as it was."), std::string::npos) << failure;
    EXPECT_NE(failure.find("The scene keeps its unsaved changes; fix the cause and save again before you close the editor."),
              std::string::npos)
        << failure;
    ASSERT_TRUE(doc.GetScenePath().has_value());
    EXPECT_EQ(*doc.GetScenePath(), source);
    EXPECT_TRUE(doc.IsDirty());
}

} // namespace
