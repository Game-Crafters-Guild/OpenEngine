// The scene save's navigation step: each baked mesh surface writes its own .navsurface beside the
// scene, a copied surface and a scene saved under a new name included.

#include "Navigation/NavigationBakedDataSave.h"

#include "EditorChangeNotifications.h"
#include "LogCapture.h"
#include "Panels/ConfirmActionModal.h"
#include "Panels/SaveSceneAsModal.h"
#include "Scene/SceneDocumentManager.h"
#include "Scene/SceneEditorController.h"
#include "SceneViewNoticeRecorder.h"
#include "TestTempDir.h"
#include "WatchedFileEvents.h"

#include "AssetCore/AssetEvents.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/FileWatchingService.h"
#include "Components/Name.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneSubsceneInstance.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "PathfindingECS/Navigation.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/NavigationSurfaceSystem.h"
#include "PathfindingECS/Systems/NavigationWorldHooks.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/Components/PlaneColliderShape.h"
#include "Types/Fnv1a.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/MarkdownText.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;

namespace
{

using Components::NavigationSurface;

class NavigationBakedDataSaveTest : public ::testing::Test
{
protected:
    void SetUp() override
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
        sceneDirectory = engine.GetAssetManager().GetAssetRoot() /
                         ("NavigationBakedDataSave_" +
                          std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(sceneDirectory);
        PathfindingECS::NavigationService::Initialize();
        world = std::make_unique<ECS::World>();
        PathfindingECS::RegisterNavigationWorldHooks(*world);

        auto ground = world->Create();
        Components::PhysicsBody body{};
        body.motionType = Physics::MotionType::Static;
        ground.Set(body);
        ground.Set(Components::PhysicsCollider{});
        Components::PlaneColliderShape plane{};
        plane.halfExtent = 100.0f;
        ground.Set(plane);
        ground.Set(Components::Transform{});
        ground.Set(Components::WorldTransform{});
        first = CreateSurface();
        second = CreateSurface();
        BakeSurfaces({first, second});
    }

    void TearDown() override
    {
        world.reset();
        PathfindingECS::NavigationService::Shutdown();
        std::error_code ec;
        std::filesystem::remove_all(sceneDirectory, ec);
    }

    void BakeSurfaces(const std::vector<ECS::EntityHandle>& entities)
    {
        PathfindingECS::NavigationSurfaceSystem system;
        // Tiles build on the engine's workers: update until every requested surface is baked.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        auto allBaked = [this, &entities]()
        {
            return std::all_of(entities.begin(), entities.end(),
                               [this](ECS::EntityHandle entity)
                               { return Surface(entity).BakePhase == Components::NavigationBakePhase::Baked; });
        };
        while (std::chrono::steady_clock::now() < deadline && !allBaked())
        {
            system.Update(*world, 1.0f / 60.0f);
            world->ProcessCommands();
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        for (const ECS::EntityHandle entity : entities)
            ASSERT_EQ(Surface(entity).BakePhase, Components::NavigationBakePhase::Baked);
    }

    ECS::EntityHandle CreateSurface()
    {
        NavigationSurface surface{};
        surface.FitBounds = false;
        surface.Extent = {16.0f, 10.0f, 16.0f};
        const ECS::EntityHandle entity = world->Create(surface).GetHandle();
        world->ProcessCommands();
        return entity;
    }

    const NavigationSurface& Surface(ECS::EntityHandle entity) { return *world->GetComponent<NavigationSurface>(entity); }

    std::filesystem::path FileOf(ECS::EntityHandle entity)
    {
        AssetMetadata metadata{};
        EngineCore::GetInstance().GetAssetManager().GetRegistry().TryGetAssetMetadata(
            Surface(entity).BakedData.ToGuid(), metadata);
        return metadata.Path;
    }

    std::filesystem::path sceneDirectory;
    std::unique_ptr<ECS::World> world;
    ECS::EntityHandle first;
    ECS::EntityHandle second;
};

class ScopedReadOnlyFile
{
public:
    explicit ScopedReadOnlyFile(std::filesystem::path path) : m_FilePath(std::move(path))
    {
        constexpr auto kAllWrite = std::filesystem::perms::owner_write | std::filesystem::perms::group_write |
                                   std::filesystem::perms::others_write;
        std::filesystem::permissions(m_FilePath, kAllWrite, std::filesystem::perm_options::remove);
    }

    ~ScopedReadOnlyFile() { Restore(); }

    void Restore()
    {
        if (m_Restored)
            return;
        std::error_code errorCode;
        std::filesystem::permissions(m_FilePath, std::filesystem::perms::owner_write,
                                     std::filesystem::perm_options::add, errorCode);
        m_Restored = true;
    }

private:
    std::filesystem::path m_FilePath;
    bool m_Restored = false;
};

void AppendRenderedWords(const UIElement& element, std::string& out)
{
    if (const auto* label = dynamic_cast<const Label*>(&element))
    {
        if (label->HasClass("markdown-word"))
            out += label->GetText();
        return;
    }
    for (const auto& child : element.GetChildren())
    {
        if (child)
            AppendRenderedWords(*child, out);
    }
}

std::string RenderedNoticeText(UIElement& root)
{
    const auto* markdown = dynamic_cast<const MarkdownText*>(root.FindById("confirm-action-markdown"_sid));
    if (!markdown || markdown->HasClass("hidden"))
        return {};
    std::string text;
    for (size_t index = 0; index < markdown->GetChildren().size(); ++index)
    {
        const UIElement* block = markdown->GetChildren()[index].get();
        if (!block)
            continue;
        if (index > 0)
            text += block->HasClass("markdown-list-continued") ? "\n" : "\n\n";
        if (block->HasClass("markdown-list-item"))
            text += "- ";
        AppendRenderedWords(*block, text);
    }
    return text;
}

size_t CountNoticeListItems(UIElement& root)
{
    const auto* markdown = dynamic_cast<const MarkdownText*>(root.FindById("confirm-action-markdown"_sid));
    if (!markdown)
        return 0;
    size_t count = 0;
    for (const auto& child : markdown->GetChildren())
    {
        if (child && child->HasClass("markdown-list-item"))
            ++count;
    }
    return count;
}

ConfirmActionModal* VisibleConfirmActionModal(UIElement& root)
{
    for (const auto& child : root.GetChildren())
    {
        if (auto* modal = dynamic_cast<ConfirmActionModal*>(child.get()); modal && modal->IsVisible())
            return modal;
    }
    return nullptr;
}

SaveSceneAsModal* FindSaveSceneAsModal(UIElement& root)
{
    for (const auto& child : root.GetChildren())
    {
        if (auto* modal = dynamic_cast<SaveSceneAsModal*>(child.get()))
            return modal;
    }
    return nullptr;
}

// Saves the open scene as "<scene>.scene" in `folder` through the Save As dialog that is on the screen.
void CommitSaveAs(UIElement& root, const std::filesystem::path& folder, const std::string& scene)
{
    SaveSceneAsModal* saveAs = FindSaveSceneAsModal(root);
    ASSERT_NE(saveAs, nullptr);
    saveAs->Show(folder);
    auto* name = dynamic_cast<TextField*>(saveAs->FindById("save-scene-as-name"_sid));
    auto* save = dynamic_cast<Button*>(saveAs->FindById("save-scene-as-save"_sid));
    ASSERT_TRUE(name && save);
    name->SetValue(scene);
    save->TriggerClick();
}

std::string NoBreakCount(std::string_view text)
{
    return ReplaceAll(std::string(text), " ", kNoBreakSpace);
}

void ResetRecordedSceneViewNotices()
{
    Editor::TestStubs::LastSceneViewNotice().clear();
    Editor::TestStubs::LastSceneViewNoticeAction() = {};
    Editor::TestStubs::SceneViewNoticeCount() = 0;
}

std::string TwoDigitIndex(size_t index)
{
    return index < 10u ? ("0" + std::to_string(index)) : std::to_string(index);
}

bool WaitForWitness(const ::TestUtils::FileEventWitness& witness,
                    std::chrono::milliseconds timeout = std::chrono::milliseconds(8000),
                    std::chrono::milliseconds step = std::chrono::milliseconds(20))
{
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < timeout)
    {
        if (witness.Count() > 0)
            return true;
        std::this_thread::sleep_for(step);
    }
    return witness.Count() > 0;
}

class ScopedFileWatching
{
public:
    ScopedFileWatching() : m_StartedHere(!FileWatchingService::GetInstance().IsWatching())
    {
        if (m_StartedHere)
            FileWatchingService::GetInstance().StartWatching();
    }

    ~ScopedFileWatching()
    {
        if (m_StartedHere)
            FileWatchingService::GetInstance().StopWatching();
    }

private:
    bool m_StartedHere = false;
};

// Counts every asset event dispatched for .navsurface files on `assets`, regardless of whether the
// event path uses a resolved or symlinked root spelling.
class NavSurfaceDriveCounter
{
public:
    explicit NavSurfaceDriveCounter(AssetManager& assets) : m_Assets(assets)
    {
        m_Handle = m_Assets.GetEventDispatcher().AddCallback(
            [this](const AssetEvent& event)
            {
                if (LowerCaseExtension(event.AssetPath) != ".navsurface")
                    return;
                std::lock_guard<std::mutex> lock(m_Mutex);
                m_Paths.push_back(PathToUtf8(event.AssetPath));
                m_Types.push_back(event.EventType);
            });
    }

    ~NavSurfaceDriveCounter() { m_Assets.GetEventDispatcher().RemoveCallback(m_Handle); }

    int Count() const
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        return static_cast<int>(m_Types.size());
    }

    std::string Describe() const
    {
        std::lock_guard<std::mutex> lock(m_Mutex);
        std::string out;
        for (size_t index = 0; index < m_Types.size(); ++index)
        {
            if (index > 0)
                out += "; ";
            out += std::to_string(static_cast<int>(m_Types[index])) + ":" + m_Paths[index];
        }
        return out.empty() ? std::string("<none>") : out;
    }

private:
    AssetManager& m_Assets;
    uint32 m_Handle = 0;
    mutable std::mutex m_Mutex;
    std::vector<std::string> m_Paths;
    std::vector<AssetEventType> m_Types;
};

} // namespace

// A surface whose BakedData names another surface's file, as a copied surface's does, saves to a
// file of its own; the original keeps its file.
TEST_F(NavigationBakedDataSaveTest, ACopiedSurfaceSavesToItsOwnFile)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const std::filesystem::path scene = sceneDirectory / "Level.scene";
    EXPECT_EQ(Editor::WriteNavigationBakedDataForSave(*world, scene, assets).WrittenCount, 2u);
    const std::filesystem::path firstFile = FileOf(first);
    ASSERT_FALSE(firstFile.empty());

    world->GetComponentForWrite<NavigationSurface>(second)->BakedData = Surface(first).BakedData;
    (void)Editor::WriteNavigationBakedDataForSave(*world, scene, assets);

    EXPECT_EQ(FileOf(first), firstFile);
    EXPECT_NE(FileOf(second), firstFile);
    EXPECT_TRUE(std::filesystem::exists(FileOf(second)));
}

// The registry's key folds the letter case in any alphabet. A save of a scene with a capital letter outside ASCII in
// its name still finds the files of the save before, and leaves no old ones beside the scene. No Windows code page
// spells the two letters of the second name.
TEST_F(NavigationBakedDataSaveTest, ASecondSaveKeepsTheFilesOfASceneWithAnyLettersInItsName)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    for (const std::string name : {"\xC3\x9C" "bung", "\xCE\xA9\xD7\x90"})
    {
        SCOPED_TRACE(name);
        const std::filesystem::path folder = sceneDirectory / PathFromUtf8(name);
        std::filesystem::create_directories(folder);
        const std::filesystem::path scene = folder / PathFromUtf8(name + ".scene");
        EXPECT_EQ(Editor::WriteNavigationBakedDataForSave(*world, scene, assets).WrittenCount, 2u);
        const std::filesystem::path firstFile = FileOf(first);
        const std::filesystem::path secondFile = FileOf(second);

        (void)Editor::WriteNavigationBakedDataForSave(*world, scene, assets);

        EXPECT_EQ(FileOf(first), firstFile);
        EXPECT_EQ(FileOf(second), secondFile);
        const std::filesystem::directory_iterator files(folder);
        EXPECT_EQ(std::distance(begin(files), end(files)), 2) << "a save left an old file beside the scene";
    }
}

// Saving the scene under a new name gives its surfaces files named after the new scene; the old
// scene's files stay as they are.
TEST_F(NavigationBakedDataSaveTest, SaveAsWritesFilesOfTheNewScene)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    (void)Editor::WriteNavigationBakedDataForSave(*world, sceneDirectory / "Level.scene", assets);
    const std::filesystem::path original = FileOf(first);

    (void)Editor::WriteNavigationBakedDataForSave(*world, sceneDirectory / "Copy.scene", assets);

    EXPECT_NE(FileOf(first), original);
    const std::string name = FileOf(first).filename().string();
    EXPECT_TRUE(name.starts_with("Copy-")) << name;
    EXPECT_TRUE(std::filesystem::exists(original));
}

// The name of one scene can be the start of the name of another. After "Level-", the file of the longer name has 36
// characters here, as many as a GUID.
TEST_F(NavigationBakedDataSaveTest, SaveAsUnderTheStartOfTheNameLeavesTheFileOfTheOtherScene)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    world->AddComponentImmediate(first, Components::MakeSceneEntityTag("plaza"));
    (void)Editor::WriteNavigationBakedDataForSave(*world, sceneDirectory / "Level-with-more-furniture.scene", assets);
    const std::filesystem::path original = FileOf(first);

    (void)Editor::WriteNavigationBakedDataForSave(*world, sceneDirectory / "Level.scene", assets);
    const std::filesystem::path ofLevel = FileOf(first);
    EXPECT_NE(ofLevel, original) << "the next save of Level writes over the file of the other scene";

    (void)Editor::WriteNavigationBakedDataForSave(*world, sceneDirectory / "Level.scene", assets);
    EXPECT_EQ(FileOf(first), ofLevel);
    EXPECT_TRUE(std::filesystem::exists(original));
}

// A save writes no reference into a subscene, so no scene would name a new file of its surface. The surface keeps the
// file of its own scene, and a save does not ask the user to wait for its bake.
TEST_F(NavigationBakedDataSaveTest, ASurfaceOfASubsceneKeepsTheFileOfItsOwnScene)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    world->AddComponentImmediate(first, Components::MakeSceneEntityTag("yard.plaza"));
    (void)Editor::WriteNavigationBakedDataForSave(*world, sceneDirectory / "Yard.scene", assets);
    const std::filesystem::path ofYard = FileOf(first);
    ASSERT_FALSE(ofYard.empty());

    const ECS::EntityHandle yard = world->CreateEntity();
    world->AddComponentImmediate(yard, Components::SceneSubsceneInstance{});
    world->AddComponentImmediate(yard, Components::MakeSceneEntityTag("yard"));
    const std::filesystem::path outer = sceneDirectory / "Outer.scene";
    EXPECT_EQ(Editor::WriteNavigationBakedDataForSave(*world, outer, assets).WrittenCount, 1u);
    EXPECT_EQ(FileOf(first), ofYard);
    EXPECT_NE(FileOf(second), ofYard);

    world->GetComponentForWrite<NavigationSurface>(first)->BakePhase = Components::NavigationBakePhase::Baking;
    EXPECT_EQ(Editor::FormatBakingNavigationPromptMarkdown(*world, "Save the scene?"), "");
    EXPECT_EQ(Editor::WriteNavigationBakedDataForSave(*world, outer, assets).PassiveNotice, "");
}

// Saving the scene while a mesh surface is still baking skips writing its baked data, logs a
// warning naming the surface by its display name and progress, and returns a passive notice with
// no blocking write-failure warning; a non-mesh surface does not trigger that warning.
TEST_F(NavigationBakedDataSaveTest, SaveDuringActiveBakeLogsWarning)
{
    world->AddComponentImmediate(first, Components::Name("Plaza Nav"));
    auto* bakingSurface = world->GetComponentForWrite<NavigationSurface>(first);
    ASSERT_NE(bakingSurface, nullptr);
    bakingSurface->BakePhase = Components::NavigationBakePhase::Baking;
    bakingSurface->BakeDone = 1;
    bakingSurface->BakeTotal = 4;

    NavigationSurface bakingGrid{};
    bakingGrid.Mode = Components::NavigationSurfaceMode::Grid;
    bakingGrid.BakePhase = Components::NavigationBakePhase::Baking;
    bakingGrid.BakeTotal = 64;
    const ECS::EntityHandle gridEntity = world->Create(bakingGrid).GetHandle();
    world->AddComponentImmediate(gridEntity, Components::Name("Grid Nav"));
    world->ProcessCommands();

    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    const std::filesystem::path scene = sceneDirectory / "Level.scene";

    std::vector<std::string> warnings;
    Editor::NavigationBakedDataSaveReport report{};
    {
        TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("capture live");
        report = Editor::WriteNavigationBakedDataForSave(*world, scene, assets);
        Logger::Log::Flush();
    }

    EXPECT_EQ(report.WrittenCount, 1u);
    ASSERT_EQ(TestLog::CountLinesContaining(warnings, "capture live"), 1u);
    const std::string line = TestLog::FirstLineContaining(warnings, "Baked navigation data of navigation surface \"Plaza Nav\"");
    EXPECT_FALSE(line.empty()) << "expected a warning when saving while a mesh bake is in progress";
    EXPECT_NE(line.find("still in progress"), std::string::npos) << line;
    EXPECT_NE(line.find("(1 of 4 tiles)"), std::string::npos) << line;
    EXPECT_NE(line.find("the next time it opens."), std::string::npos) << line;
    EXPECT_NE(line.find("to save the baked navigation data for this surface."), std::string::npos) << line;
    EXPECT_EQ(line.find("Baking:"), std::string::npos) << line;
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "Grid Nav"), 0u);
    EXPECT_TRUE(report.FailureNoticeMarkdown.empty());
    EXPECT_EQ(report.PassiveNotice, "Scene saved. 1 navigation surface is still baking; save again when it finishes.");
}

// Plain Save and standalone Save As while a navigation bake runs emit a non-blocking Scene View
// notice without opening a blocking dialog; once the bake finishes, saving emits neither.
TEST_F(NavigationBakedDataSaveTest, SaveCommandShowsPassiveNoticeWhenNavigationBakeIsInProgress)
{
    world->AddComponentImmediate(first, Components::Name("Plaza Nav"));
    world->ProcessCommands();

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->SaveAs(sceneDirectory / "Notice.scene"));

    auto* bakingSurface = world->GetComponentForWrite<NavigationSurface>(first);
    ASSERT_NE(bakingSurface, nullptr);
    bakingSurface->BakePhase = Components::NavigationBakePhase::Baking;
    bakingSurface->BakeDone = 1;
    bakingSurface->BakeTotal = 4;
    doc->MarkDirty();

    ResetRecordedSceneViewNotices();
    controller.RequestSaveScene();

    EXPECT_FALSE(controller.IsSceneDirty());
    EXPECT_TRUE(controller.GetActiveModalKind().empty()) << "plain Save during a bake must not open a blocking modal";
    EXPECT_TRUE(doc->GetLastSaveWarnings().empty());
    ASSERT_TRUE(doc->GetLastSaveNotice().has_value());
    const std::string expectedPassive =
        "Scene saved. 1 navigation surface is still baking; save again when it finishes.";
    EXPECT_EQ(*doc->GetLastSaveNotice(), expectedPassive);
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), expectedPassive);

    // Standalone Save As also shows the passive notice without opening a blocking modal.
    controller.RequestSaveSceneAs();
    ASSERT_EQ(controller.GetActiveModalKind(), "saveAs");
    SaveSceneAsModal* saveAs = nullptr;
    for (const auto& child : root.GetChildren())
    {
        if (auto* modal = dynamic_cast<SaveSceneAsModal*>(child.get()))
            saveAs = modal;
    }
    ASSERT_NE(saveAs, nullptr);
    saveAs->Show(sceneDirectory);
    auto* nameField = dynamic_cast<TextField*>(saveAs->FindById("save-scene-as-name"_sid));
    ASSERT_NE(nameField, nullptr);
    nameField->SetValue("NoticeCopy");
    auto* commitButton = dynamic_cast<Button*>(saveAs->FindById("save-scene-as-save"_sid));
    ASSERT_NE(commitButton, nullptr);
    commitButton->TriggerClick();
    EXPECT_TRUE(controller.GetActiveModalKind().empty());
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 2u);
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), expectedPassive);

    bakingSurface->BakePhase = Components::NavigationBakePhase::Baked;
    bakingSurface->BakeDone = 4;
    doc->MarkDirty();
    ResetRecordedSceneViewNotices();
    controller.RequestSaveScene();
    EXPECT_TRUE(doc->GetLastSaveWarnings().empty());
    EXPECT_FALSE(doc->GetLastSaveNotice().has_value());
    EXPECT_TRUE(controller.GetActiveModalKind().empty());
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 0u);
}

// An autosave backup writes no navigation data and preserves both passive notices and blocking
// warnings recorded by the last explicit Save.
TEST_F(NavigationBakedDataSaveTest, AutosaveBackupKeepsLastSaveWarnings)
{
    world->AddComponentImmediate(first, Components::Name("Plaza Nav"));
    world->ProcessCommands();

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->SaveAs(sceneDirectory / "BackupKeepsWarnings.scene"));

    struct ScopedBackupCleanup
    {
        Editor::SceneEditorController& Controller;
        ~ScopedBackupCleanup() { Controller.CleanupBackupsForCleanClose(); }
    };
    const ScopedBackupCleanup cleanup{controller};

    auto* bakingSurface = world->GetComponentForWrite<NavigationSurface>(first);
    ASSERT_NE(bakingSurface, nullptr);
    bakingSurface->BakePhase = Components::NavigationBakePhase::Baking;
    bakingSurface->BakeDone = 1;
    bakingSurface->BakeTotal = 4;
    doc->MarkDirty();

    ASSERT_TRUE(doc->Save());
    ASSERT_TRUE(doc->GetLastSaveNotice().has_value());
    const std::string savedNotice = *doc->GetLastSaveNotice();

    doc->MarkDirty();
    EXPECT_EQ(doc->SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_TRUE(doc->GetLastSaveNotice().has_value());
    EXPECT_EQ(*doc->GetLastSaveNotice(), savedNotice);

    // Also verify blocking write-failure warnings survive a background autosave backup.
    bakingSurface->BakePhase = Components::NavigationBakePhase::Baked;
    bakingSurface->BakeDone = 4;
    const std::filesystem::path target = FileOf(first);
    ASSERT_FALSE(target.empty());
    {
        std::ofstream stale(target, std::ios::binary | std::ios::trunc);
        stale << "stale-navsurface-bytes";
    }
    const ScopedReadOnlyFile readOnlyTarget(target);
    doc->MarkDirty();
    ASSERT_TRUE(doc->Save());
    ASSERT_EQ(doc->GetLastSaveWarnings().size(), 1u);
    const std::string savedWarning = doc->GetLastSaveWarnings()[0].Markdown;

    doc->MarkDirty();
    EXPECT_EQ(doc->SaveBackupCopy(), Editor::SceneBackupWrite::Written);
    ASSERT_EQ(doc->GetLastSaveWarnings().size(), 1u);
    EXPECT_EQ(doc->GetLastSaveWarnings()[0].Markdown, savedWarning);
}

// When writing a surface's .navsurface file fails, Save logs a warning with the full on-disk path
// and opens the blocking notice modal with a clear failure title, the fix on its own paragraph,
// and the project-relative path in on-disk letter case; only the scene notice modal uses 560 px.
TEST_F(NavigationBakedDataSaveTest, WriteFailureLogsWarningAndShowsSaveNotice)
{
    world->AddComponentImmediate(first, Components::Name("Harbor Nav"));
    world->ProcessCommands();

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->SaveAs(sceneDirectory / "WriteFailure.scene"));

    const std::filesystem::path target = FileOf(first);
    ASSERT_FALSE(target.empty());
    ASSERT_TRUE(std::filesystem::exists(target));
    {
        std::ofstream stale(target, std::ios::binary | std::ios::trunc);
        stale << "stale-navsurface-bytes";
    }

    const ScopedReadOnlyFile readOnlyTarget(target);
    doc->MarkDirty();
    ResetRecordedSceneViewNotices();

    std::vector<std::string> loggedWarnings;
    {
        TestLog::ScopedLogCapture capture(&loggedWarnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("capture live");
        controller.RequestSaveScene();
        Logger::Log::Flush();
    }

    ASSERT_EQ(TestLog::CountLinesContaining(loggedWarnings, "capture live"), 1u);
    const std::string absolutePath = PathToUtf8(target);
    const std::string onDiskFileName = PathToUtf8(target.filename());
    ASSERT_TRUE(onDiskFileName.starts_with("WriteFailure-")) << onDiskFileName;
    const std::string expectedRelativePath = PathToUtf8(sceneDirectory.filename()) + "/" + onDiskFileName;
    ASSERT_TRUE(expectedRelativePath.starts_with("NavigationBakedDataSave_")) << expectedRelativePath;

    const std::string loggedLine =
        TestLog::FirstLineContaining(loggedWarnings, "Baked navigation data of navigation surface \"Harbor Nav\"");
    EXPECT_FALSE(loggedLine.empty()) << "expected a warning when writing a .navsurface fails";
    EXPECT_NE(loggedLine.find("could not be written to \"" + absolutePath + "\"."), std::string::npos) << loggedLine;
    EXPECT_NE(loggedLine.find("WriteFailure-"), std::string::npos) << loggedLine;
    EXPECT_NE(loggedLine.find("the next time it opens."), std::string::npos) << loggedLine;

    ASSERT_EQ(doc->GetLastSaveWarnings().size(), 1u);
    EXPECT_FALSE(doc->GetLastSaveNotice().has_value());
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 0u);
    const std::string expectedNotice =
        "The scene is saved. Baked navigation data of navigation surface \"Harbor Nav\" could not be written to \"" +
        expectedRelativePath +
        "\".\n\n"
        "Check that the file is not read-only or open in another program, then save again.\n\n"
        "The scene will bake any missing or outdated tiles the next time it opens.";
    EXPECT_NE(doc->GetLastSaveWarnings()[0].Markdown.find("WriteFailure-"), std::string::npos) << doc->GetLastSaveWarnings()[0].Markdown;
    EXPECT_EQ(doc->GetLastSaveWarnings()[0].Markdown.find(absolutePath), std::string::npos) << doc->GetLastSaveWarnings()[0].Markdown;
    EXPECT_EQ(doc->GetLastSaveWarnings()[0].Markdown.find("Save again after the bake"), std::string::npos)
        << doc->GetLastSaveWarnings()[0].Markdown;

    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const auto* title = dynamic_cast<const Label*>(root.FindById("confirm-action-title"_sid));
    ASSERT_NE(title, nullptr);
    EXPECT_EQ(title->GetText(), "Baked navigation data could not be written");
    EXPECT_EQ(RenderedNoticeText(root), expectedNotice);

    // Only the scene notice modal takes modal-window-560; other ConfirmActionModal instances keep 480 px.
    ConfirmActionModal* noticeModal = nullptr;
    ConfirmActionModal* revertModal = nullptr;
    for (const auto& child : root.GetChildren())
    {
        auto* modal = dynamic_cast<ConfirmActionModal*>(child.get());
        if (!modal)
            continue;
        if (modal->IsVisible())
            noticeModal = modal;
        else
            revertModal = modal;
    }
    ASSERT_NE(noticeModal, nullptr);
    ASSERT_NE(revertModal, nullptr);
    const UIElement* noticeWindow = noticeModal->FindById("confirm-action-window"_sid);
    const UIElement* revertWindow = revertModal->FindById("confirm-action-window"_sid);
    ASSERT_NE(noticeWindow, nullptr);
    ASSERT_NE(revertWindow, nullptr);
    EXPECT_TRUE(noticeWindow->HasClass("modal-window-560"));
    EXPECT_FALSE(noticeWindow->HasClass("modal-window-480"));
    EXPECT_TRUE(revertWindow->HasClass("modal-window-480"));
    EXPECT_FALSE(revertWindow->HasClass("modal-window-560"));
}

// Saving again on a clean scene after fixing a .navsurface write failure rewrites the baked file
// and clears save warnings without needing a new scene edit.
TEST_F(NavigationBakedDataSaveTest, SecondSaveOnCleanSceneAfterWriteFailureWritesBakedData)
{
    world->AddComponentImmediate(first, Components::Name("Harbor Nav"));
    world->ProcessCommands();

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->SaveAs(sceneDirectory / "RetrySaveOnClean.scene"));

    const std::filesystem::path target = FileOf(first);
    ASSERT_FALSE(target.empty());
    ASSERT_TRUE(std::filesystem::exists(target));
    std::vector<uint8> expectedBytes;
    ASSERT_TRUE(Navigation::WriteBakedSurface(*world, first, expectedBytes));
    ASSERT_FALSE(expectedBytes.empty());

    constexpr std::string_view kStaleBytes = "stale-navsurface-bytes";
    {
        std::ofstream stale(target, std::ios::binary | std::ios::trunc);
        stale << kStaleBytes;
    }

    ScopedReadOnlyFile readOnlyTarget(target);
    doc->MarkDirty();
    controller.RequestSaveScene();

    EXPECT_FALSE(controller.IsSceneDirty());
    ASSERT_EQ(doc->GetLastSaveWarnings().size(), 1u);
    EXPECT_NE(doc->GetLastSaveWarnings()[0].Markdown.find("RetrySaveOnClean-"), std::string::npos)
        << doc->GetLastSaveWarnings()[0].Markdown;
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    ByteBuffer failedBytes;
    ASSERT_TRUE(ReadFileBytesShared(target, failedBytes));
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(failedBytes.Data()), failedBytes.Size()), kStaleBytes);

    ASSERT_TRUE(controller.RespondToActiveModal("ok", nullptr));
    ASSERT_TRUE(controller.GetActiveModalKind().empty());

    // Restore write permission without marking the scene dirty and trigger Save again.
    readOnlyTarget.Restore();
    ASSERT_FALSE(controller.IsSceneDirty());
    controller.RequestSaveScene();

    EXPECT_TRUE(doc->GetLastSaveWarnings().empty());
    EXPECT_TRUE(controller.GetActiveModalKind().empty());
    ByteBuffer writtenBytes;
    ASSERT_TRUE(ReadFileBytesShared(target, writtenBytes));
    EXPECT_TRUE(std::ranges::equal(writtenBytes, expectedBytes));
}

// Plain Save with many baking mesh surfaces emits one non-blocking passive notice and logs the
// complete untruncated surface list to the editor log without opening a blocking dialog.
TEST_F(NavigationBakedDataSaveTest, MultipleBakingSurfacesEmitPassiveNoticeAndLogFullList)
{
    world->AddComponentImmediate(first, Components::Name("Surface 01 Nav"));
    world->AddComponentImmediate(second, Components::Name("Surface 02 Nav"));
    std::vector<ECS::EntityHandle> surfaces = {first, second};
    for (size_t index = 3; index <= 22; ++index)
    {
        const ECS::EntityHandle entity = CreateSurface();
        world->AddComponentImmediate(entity, Components::MakeName("Surface " + TwoDigitIndex(index) + " Nav"));
        surfaces.push_back(entity);
    }
    world->ProcessCommands();

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->SaveAs(sceneDirectory / "GroupedBakingWarnings.scene"));

    for (size_t index = 0; index < surfaces.size(); ++index)
    {
        auto* surface = world->GetComponentForWrite<NavigationSurface>(surfaces[index]);
        ASSERT_NE(surface, nullptr);
        surface->BakePhase = Components::NavigationBakePhase::Baking;
        surface->BakeDone = static_cast<uint32_t>(index + 1);
        surface->BakeTotal = 64u;
    }
    doc->MarkDirty();
    ResetRecordedSceneViewNotices();

    std::vector<std::string> loggedWarnings;
    {
        TestLog::ScopedLogCapture capture(&loggedWarnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("capture live");
        controller.RequestSaveScene();
        Logger::Log::Flush();
    }

    ASSERT_EQ(TestLog::CountLinesContaining(loggedWarnings, "capture live"), 1u);
    EXPECT_TRUE(controller.GetActiveModalKind().empty());
    EXPECT_TRUE(doc->GetLastSaveWarnings().empty());
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "Scene saved. 22 navigation surfaces are still baking; save again when they finish.");

    const std::string loggedLine =
        TestLog::FirstLineContaining(loggedWarnings, "Baked navigation data of these navigation surfaces was not saved");
    ASSERT_FALSE(loggedLine.empty());
    for (size_t index = 1; index <= 22; ++index)
    {
        EXPECT_NE(loggedLine.find("\"Surface " + TwoDigitIndex(index) + " Nav\""), std::string::npos)
            << "editor log must list all 22 surfaces (missing " << index << ")";
    }
    EXPECT_NE(loggedLine.find("the next time it opens."), std::string::npos) << loggedLine;
    EXPECT_NE(loggedLine.find("to save the baked navigation data for these surfaces."), std::string::npos)
        << loggedLine;
}

// A write failure and a grouped baking-surfaces warning open with "The scene is saved.", mention
// "save again" only once, share one unified next-open sentence, and preserve on-disk path case.
TEST_F(NavigationBakedDataSaveTest, MultipleSaveWarningsAreSeparatedByBlankLineInNotice)
{
    world->AddComponentImmediate(first, Components::Name("Harbor Nav"));
    world->AddComponentImmediate(second, Components::Name("North Plaza Nav"));
    const ECS::EntityHandle third = CreateSurface();
    world->AddComponentImmediate(third, Components::Name("South Shipyard Nav"));
    world->ProcessCommands();

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->SaveAs(sceneDirectory / "MultiWarnings.scene"));

    const std::filesystem::path target = FileOf(first);
    ASSERT_FALSE(target.empty());
    ASSERT_TRUE(std::filesystem::exists(target));
    {
        std::ofstream stale(target, std::ios::binary | std::ios::trunc);
        stale << "stale-navsurface-bytes";
    }
    const ScopedReadOnlyFile readOnlyTarget(target);

    auto* secondSurface = world->GetComponentForWrite<NavigationSurface>(second);
    auto* thirdSurface = world->GetComponentForWrite<NavigationSurface>(third);
    ASSERT_NE(secondSurface, nullptr);
    ASSERT_NE(thirdSurface, nullptr);
    secondSurface->BakePhase = Components::NavigationBakePhase::Baking;
    secondSurface->BakeDone = 1;
    secondSurface->BakeTotal = 4;
    thirdSurface->BakePhase = Components::NavigationBakePhase::Baking;
    thirdSurface->BakeDone = 2;
    thirdSurface->BakeTotal = 8;
    doc->MarkDirty();
    ResetRecordedSceneViewNotices();

    controller.RequestSaveScene();

    ASSERT_EQ(doc->GetLastSaveWarnings().size(), 1u);
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 0u);
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const auto* title = dynamic_cast<const Label*>(root.FindById("confirm-action-title"_sid));
    ASSERT_NE(title, nullptr);
    EXPECT_EQ(title->GetText(), "Baked navigation data could not be written");
    const std::string expectedRelativePath =
        PathToUtf8(sceneDirectory.filename()) + "/" + PathToUtf8(target.filename());
    ASSERT_NE(expectedRelativePath.find("MultiWarnings-"), std::string::npos) << expectedRelativePath;
    const std::string rendered = RenderedNoticeText(root);
    EXPECT_EQ(rendered,
              "The scene is saved. Baked navigation data of navigation surface \"Harbor Nav\" could not be written to \"" +
                  expectedRelativePath +
                  "\".\n\n"
                  "Baked navigation data of these navigation surfaces was not saved because their bakes are still in "
                  "progress:\n\n"
                  "- \"North Plaza Nav\" (" +
                  NoBreakCount("1 of 4 tiles") + ")\n- \"South Shipyard Nav\" (" + NoBreakCount("2 of 8 tiles") +
                  ")\n\n"
                  "Check that the file is not read-only or open in another program, wait for the bakes to finish, then "
                  "save again.\n\n"
                  "The scene will bake any missing or outdated tiles the next time it opens.");
    EXPECT_EQ(CountOccurrences(ToLowerAscii(rendered), "save again"), 1u) << rendered;
    EXPECT_EQ(CountOccurrences(rendered, "The scene will bake any missing or outdated tiles the next time it opens."), 1u)
        << rendered;
}

// Two or more write failures in one save are grouped into one bulleted list with "The scene is saved."
// first, one recovery sentence, and one closing next-open sentence, preserving on-disk path case.
TEST_F(NavigationBakedDataSaveTest, MultipleWriteFailuresAreGroupedIntoOneNoticeList)
{
    world->AddComponentImmediate(first, Components::Name("Harbor Nav"));
    world->AddComponentImmediate(second, Components::Name("Shipyard Nav"));
    world->ProcessCommands();

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->SaveAs(sceneDirectory / "TwoWriteFailures.scene"));

    const std::filesystem::path firstTarget = FileOf(first);
    const std::filesystem::path secondTarget = FileOf(second);
    ASSERT_FALSE(firstTarget.empty());
    ASSERT_FALSE(secondTarget.empty());
    for (const std::filesystem::path& targetPath : {firstTarget, secondTarget})
    {
        std::ofstream stale(targetPath, std::ios::binary | std::ios::trunc);
        stale << "stale-navsurface-bytes";
    }
    const ScopedReadOnlyFile readOnlyFirst(firstTarget);
    const ScopedReadOnlyFile readOnlySecond(secondTarget);
    doc->MarkDirty();
    ResetRecordedSceneViewNotices();

    controller.RequestSaveScene();

    ASSERT_EQ(doc->GetLastSaveWarnings().size(), 1u);
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 0u);
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const auto* title = dynamic_cast<const Label*>(root.FindById("confirm-action-title"_sid));
    ASSERT_NE(title, nullptr);
    EXPECT_EQ(title->GetText(), "Baked navigation data could not be written");
    EXPECT_EQ(CountNoticeListItems(root), 2u);
    const std::string firstRelative =
        PathToUtf8(sceneDirectory.filename()) + "/" + PathToUtf8(firstTarget.filename());
    const std::string secondRelative =
        PathToUtf8(sceneDirectory.filename()) + "/" + PathToUtf8(secondTarget.filename());
    ASSERT_NE(firstRelative.find("TwoWriteFailures-"), std::string::npos) << firstRelative;
    ASSERT_NE(secondRelative.find("TwoWriteFailures-"), std::string::npos) << secondRelative;
    const std::string rendered = RenderedNoticeText(root);
    EXPECT_EQ(rendered,
              "The scene is saved. Baked navigation data of these navigation surfaces could not be written:\n\n"
              "- \"Harbor Nav\" (\"" +
                  firstRelative + "\")\n- \"Shipyard Nav\" (\"" + secondRelative +
                  "\")\n\n"
                  "Check that the files are not read-only or open in another program, then save again.\n\n"
                  "The scene will bake any missing or outdated tiles the next time it opens.");
    EXPECT_EQ(CountOccurrences(rendered, "The scene will bake any missing or outdated tiles the next time it opens."), 1u)
        << rendered;
    EXPECT_EQ(rendered.find("Save again after the bake"), std::string::npos) << rendered;
}

// Multi-surface lists in the blocking notice modal show six or seven surfaces whole; a longer list
// shows six followed by "and N more surfaces." (22 -> 6 + "and 16 more surfaces.").
TEST_F(NavigationBakedDataSaveTest, MixedNoticeCapsDisplayedBakingSurfacesAtSix)
{
    world->AddComponentImmediate(first, Components::Name("Harbor Nav"));
    world->AddComponentImmediate(second, Components::Name("Bake 01 Nav"));
    std::vector<ECS::EntityHandle> bakingEntities = {second};
    for (size_t index = 2; index <= 6; ++index)
    {
        const ECS::EntityHandle entity = CreateSurface();
        world->AddComponentImmediate(entity, Components::MakeName("Bake " + TwoDigitIndex(index) + " Nav"));
        bakingEntities.push_back(entity);
    }
    world->ProcessCommands();

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->SaveAs(sceneDirectory / "CappedMixedNotice.scene"));

    const std::filesystem::path target = FileOf(first);
    ASSERT_FALSE(target.empty());
    {
        std::ofstream stale(target, std::ios::binary | std::ios::trunc);
        stale << "stale-navsurface-bytes";
    }
    const ScopedReadOnlyFile readOnlyTarget(target);

    auto markBaking = [this](ECS::EntityHandle entity, uint32_t done)
    {
        auto* surface = world->GetComponentForWrite<NavigationSurface>(entity);
        ASSERT_NE(surface, nullptr);
        surface->BakePhase = Components::NavigationBakePhase::Baking;
        surface->BakeDone = done;
        surface->BakeTotal = 64u;
    };
    for (size_t index = 0; index < bakingEntities.size(); ++index)
        markBaking(bakingEntities[index], static_cast<uint32_t>(index + 1));

    // Exactly 6 baking surfaces: all 6 appear with no overflow line.
    doc->MarkDirty();
    controller.RequestSaveScene();
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    EXPECT_EQ(CountNoticeListItems(root), 6u);
    const std::string renderedSix = RenderedNoticeText(root);
    EXPECT_TRUE(renderedSix.starts_with("The scene is saved.")) << renderedSix;
    EXPECT_NE(renderedSix.find("\"Bake 06 Nav\""), std::string::npos) << renderedSix;
    EXPECT_EQ(renderedSix.find(" more "), std::string::npos) << renderedSix;
    EXPECT_EQ(CountOccurrences(ToLowerAscii(renderedSix), "save again"), 1u) << renderedSix;
    ASSERT_TRUE(controller.RespondToActiveModal("ok", nullptr));

    // 7 baking surfaces: a cut would hide one entry, so all 7 show.
    const ECS::EntityHandle seventh = CreateSurface();
    world->AddComponentImmediate(seventh, Components::Name("Bake 07 Nav"));
    world->ProcessCommands();
    markBaking(seventh, 7u);
    doc->MarkDirty();
    controller.RequestSaveScene();
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    EXPECT_EQ(CountNoticeListItems(root), 7u);
    const std::string renderedSeven = RenderedNoticeText(root);
    EXPECT_NE(renderedSeven.find("\"Bake 07 Nav\""), std::string::npos) << renderedSeven;
    EXPECT_EQ(renderedSeven.find(" more "), std::string::npos) << renderedSeven;
    EXPECT_EQ(CountOccurrences(ToLowerAscii(renderedSeven), "save again"), 1u) << renderedSeven;
    ASSERT_TRUE(controller.RespondToActiveModal("ok", nullptr));

    // 22 baking surfaces: 6 bullets plus "and 16 more surfaces.".
    for (size_t index = 8; index <= 22; ++index)
    {
        const ECS::EntityHandle entity = CreateSurface();
        world->AddComponentImmediate(entity, Components::MakeName("Bake " + TwoDigitIndex(index) + " Nav"));
        world->ProcessCommands();
        markBaking(entity, static_cast<uint32_t>(index));
    }
    doc->MarkDirty();
    controller.RequestSaveScene();
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    EXPECT_EQ(CountNoticeListItems(root), 6u);
    const std::string renderedTwentyTwo = RenderedNoticeText(root);
    EXPECT_NE(renderedTwentyTwo.find("\"Bake 06 Nav\""), std::string::npos) << renderedTwentyTwo;
    EXPECT_EQ(renderedTwentyTwo.find("\"Bake 22 Nav\""), std::string::npos) << renderedTwentyTwo;
    EXPECT_NE(renderedTwentyTwo.find("\n\nand 16 more surfaces.\n\n"), std::string::npos) << renderedTwentyTwo;
    EXPECT_EQ(CountOccurrences(ToLowerAscii(renderedTwentyTwo), "save again"), 1u) << renderedTwentyTwo;
}

// A surface name containing an apostrophe and Markdown punctuation is logged verbatim on a
// baking-only save (while the passive banner stays concise) and renders verbatim inside the
// Markdown blocking modal without accidental emphasis.
TEST_F(NavigationBakedDataSaveTest, SurfaceNameWithApostropheAndMarkdownCharsRendersVerbatimInNotice)
{
    world->AddComponentImmediate(first, Components::Name("Harbor Nav"));
    world->AddComponentImmediate(second, Components::Name("Harbor's North_Plaza *East*"));
    world->ProcessCommands();

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->SaveAs(sceneDirectory / "ApostropheNotice.scene"));

    auto* bakingSurface = world->GetComponentForWrite<NavigationSurface>(second);
    ASSERT_NE(bakingSurface, nullptr);
    bakingSurface->BakePhase = Components::NavigationBakePhase::Baking;
    bakingSurface->BakeDone = 1269;
    bakingSurface->BakeTotal = 3969;

    // Baking-only save keeps the passive notice concise while logging the raw surface name and progress.
    ResetRecordedSceneViewNotices();
    doc->MarkDirty();
    std::vector<std::string> loggedWarnings;
    {
        TestLog::ScopedLogCapture capture(&loggedWarnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("capture live");
        controller.RequestSaveScene();
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(loggedWarnings, "capture live"), 1u);
    EXPECT_TRUE(controller.GetActiveModalKind().empty());
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "Scene saved. 1 navigation surface is still baking; save again when it finishes.");
    const std::string loggedLine =
        TestLog::FirstLineContaining(loggedWarnings, "\"Harbor's North_Plaza *East*\"");
    EXPECT_FALSE(loggedLine.empty()) << "expected raw surface name in the editor log";
    EXPECT_NE(loggedLine.find("(1,269 of 3,969 tiles)"), std::string::npos) << loggedLine;

    // Mixed write-failure + baking save renders the name verbatim through MarkdownText.
    const std::filesystem::path target = FileOf(first);
    ASSERT_FALSE(target.empty());
    {
        std::ofstream stale(target, std::ios::binary | std::ios::trunc);
        stale << "stale-navsurface-bytes";
    }
    const ScopedReadOnlyFile readOnlyTarget(target);
    doc->MarkDirty();
    controller.RequestSaveScene();

    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const std::string rendered = RenderedNoticeText(root);
    EXPECT_TRUE(rendered.starts_with("The scene is saved.")) << rendered;
    EXPECT_NE(rendered.find("\"Harbor's North_Plaza *East*\""), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("(" + NoBreakCount("1,269 of 3,969 tiles") + ")"), std::string::npos) << rendered;
    EXPECT_EQ(CountOccurrences(ToLowerAscii(rendered), "save again"), 1u) << rendered;
}

// Under a project root reached through a symbolic link, writing baked navigation data announces
// and registers the file under the linked source spelling with on-disk letter case so the file
// watcher recognizes the save as our own write and the asset keeps its registration.
TEST_F(NavigationBakedDataSaveTest, SaveUnderSymlinkedProjectRootDoesNotReTriggerWatcherAndKeepsRegistration)
{
    namespace fs = std::filesystem;
    const GameEngine::TestUtils::ScopedTempDir tempRoot(
        GameEngine::TestUtils::MakeUniqueTempDirectory("NavBakeSymlinkRoot_"));
    const fs::path realProject = tempRoot.Path() / "RealProject";
    const fs::path realScenes = realProject / "Assets" / "Scenes";
    fs::create_directories(realScenes);

    const fs::path linkedProject = tempRoot.Path() / "LinkedProject";
    std::error_code linkError;
    fs::create_directory_symlink(realProject, linkedProject, linkError);
    if (linkError)
        GTEST_SKIP() << "directory symlink not supported: " << linkError.message();

    const fs::path linkedAssets = linkedProject / "Assets";
    const fs::path linkedScenes = linkedAssets / "Scenes";

    JobSystem::WorkStealingThreadPool pool(2);
    FileSystem::FileReadQueue readQueue(pool);
    AssetManager linkedAssetsManager;
    ASSERT_TRUE(linkedAssetsManager.Initialize(&readQueue));

    AssetSourceDesc source{};
    source.Alias = "project";
    source.Root = linkedAssets;
    source.DerivedIdentity = true;
    source.RequiresScan = true;
    source.RegisterFileWatcher = true;
    ASSERT_TRUE(linkedAssetsManager.RegisterSource(source));
    linkedAssetsManager.WaitForStartupScan("project");

    ScopedFileWatching watching;
    ASSERT_TRUE(::TestUtils::WaitUntilWatchingIsArmed(linkedScenes))
        << "file watcher never delivered events for symlinked scenes directory";

    const fs::path linkedScene = linkedScenes / "LinkedLevel.scene";

    {
        NavSurfaceDriveCounter drives(linkedAssetsManager);
        ::TestUtils::FileEventWitness witness(linkedScenes, linkedScenes);

        const Editor::NavigationBakedDataSaveReport report =
            Editor::WriteNavigationBakedDataForSave(*world, linkedScene, linkedAssetsManager);
        ASSERT_EQ(report.WrittenCount, 2u);
        EXPECT_TRUE(report.FailureNoticeMarkdown.empty());
        EXPECT_TRUE(report.PassiveNotice.empty());

        const GUID firstGuid = Surface(first).BakedData.ToGuid();
        const GUID secondGuid = Surface(second).BakedData.ToGuid();
        ASSERT_FALSE(firstGuid.IsNull());
        ASSERT_FALSE(secondGuid.IsNull());

        AssetMetadata firstMeta{};
        ASSERT_TRUE(linkedAssetsManager.GetRegistry().TryGetAssetMetadata(firstGuid, firstMeta));
        EXPECT_EQ(linkedAssetsManager.GetRegistry().GetAssetGUID(firstMeta.Path), firstGuid);
        EXPECT_NE(ToLowerAscii(PathToUtf8(firstMeta.Path)).find("linkedproject"), std::string::npos)
            << PathToUtf8(firstMeta.Path);
        const std::string firstName = PathToUtf8(firstMeta.Path.OnDisk().filename());
        EXPECT_TRUE(firstName.starts_with("LinkedLevel-")) << firstName;

        ASSERT_TRUE(WaitForWitness(witness))
            << "watcher never observed the written .navsurface under the linked root";
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        EXPECT_EQ(drives.Count(), 2)
            << "watcher treated symlinked .navsurface save as an external change: " << drives.Describe();

        // Modify the registered file via an expected write, then rewrite via a second save so
        // the existing-metadata path in BakedDataTarget also preserves link spelling and GUID.
        const fs::path linkedFirstFile = linkedScenes / PathFromUtf8(firstName);
        {
            ::TestUtils::FileEventWitness prepWitness(linkedScenes, linkedFirstFile);
            auto prepWrite = linkedAssetsManager.ExpectWrite(linkedFirstFile);
            ASSERT_TRUE(FileSystem::ReplaceFileContents(linkedFirstFile, "stale-bytes"));
            prepWrite.Report(linkedFirstFile);
            ASSERT_TRUE(WaitForWitness(prepWitness));
            std::this_thread::sleep_for(std::chrono::milliseconds(350));
        }

        NavSurfaceDriveCounter rewriteDrives(linkedAssetsManager);
        ::TestUtils::FileEventWitness rewriteWitness(linkedScenes, linkedFirstFile);
        const Editor::NavigationBakedDataSaveReport rewriteReport =
            Editor::WriteNavigationBakedDataForSave(*world, linkedScene, linkedAssetsManager);
        ASSERT_EQ(rewriteReport.WrittenCount, 1u);
        EXPECT_EQ(Surface(first).BakedData.ToGuid(), firstGuid) << "rewrite changed the registered asset GUID";
        EXPECT_EQ(linkedAssetsManager.GetRegistry().GetAssetGUID(linkedFirstFile), firstGuid);

        ASSERT_TRUE(WaitForWitness(rewriteWitness));
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
        EXPECT_EQ(rewriteDrives.Count(), 1)
            << "watcher treated symlinked .navsurface rewrite as an external change: " << rewriteDrives.Describe();
    }

    linkedAssetsManager.Shutdown();
}

// Plain Save during an active bake falls back to the one-button notice dialog with its title and
// concise passive message when no Scene View is on screen.
TEST_F(NavigationBakedDataSaveTest, SaveDuringActiveBakeOpensDialogFallbackWhenNoSceneViewIsOnScreen)
{
    world->AddComponentImmediate(first, Components::Name("Plaza Nav"));
    world->ProcessCommands();

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->SaveAs(sceneDirectory / "NoSceneViewFallback.scene"));

    auto* bakingSurface = world->GetComponentForWrite<NavigationSurface>(first);
    ASSERT_NE(bakingSurface, nullptr);
    bakingSurface->BakePhase = Components::NavigationBakePhase::Baking;
    bakingSurface->BakeDone = 1;
    bakingSurface->BakeTotal = 4;
    doc->MarkDirty();

    const Editor::TestStubs::ScopedSceneViewOnScreen noSceneView(false);
    ResetRecordedSceneViewNotices();
    controller.RequestSaveScene();

    EXPECT_FALSE(controller.IsSceneDirty());
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 0u);
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const auto* title = dynamic_cast<const Label*>(root.FindById("confirm-action-title"_sid));
    ASSERT_NE(title, nullptr);
    EXPECT_EQ(title->GetText(), "Navigation surfaces are still baking");
    const auto* message = dynamic_cast<const Label*>(root.FindById("confirm-action-message"_sid));
    ASSERT_NE(message, nullptr);
    EXPECT_FALSE(message->HasClass("hidden"));
    EXPECT_EQ(message->GetText(),
              "Scene saved. 1 navigation surface is still baking; save again when it finishes.");
    const UIElement* markdown = root.FindById("confirm-action-markdown"_sid);
    ASSERT_NE(markdown, nullptr);
    EXPECT_TRUE(markdown->HasClass("hidden"));
}

// Eight failed .navsurface writes cap the blocking notice list at six bullets plus
// "and 2 more files. The Log panel lists every file.", while the editor log records all eight.
TEST_F(NavigationBakedDataSaveTest, EightWriteFailuresCapNoticeListAtSixAndLogEveryFile)
{
    world->AddComponentImmediate(first, Components::Name("Surface 01 Nav"));
    world->AddComponentImmediate(second, Components::Name("Surface 02 Nav"));
    std::vector<ECS::EntityHandle> surfaces = {first, second};
    std::vector<ECS::EntityHandle> extraSurfaces;
    for (size_t index = 3; index <= 8; ++index)
    {
        const ECS::EntityHandle entity = CreateSurface();
        world->AddComponentImmediate(entity, Components::MakeName("Surface " + TwoDigitIndex(index) + " Nav"));
        surfaces.push_back(entity);
        extraSurfaces.push_back(entity);
    }
    world->ProcessCommands();
    BakeSurfaces(extraSurfaces);

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->SaveAs(sceneDirectory / "EightWriteFailures.scene"));

    std::vector<std::filesystem::path> targets;
    std::vector<std::unique_ptr<ScopedReadOnlyFile>> readOnlyGuards;
    targets.reserve(surfaces.size());
    readOnlyGuards.reserve(surfaces.size());
    for (const ECS::EntityHandle entity : surfaces)
    {
        const std::filesystem::path target = FileOf(entity);
        ASSERT_FALSE(target.empty());
        ASSERT_TRUE(std::filesystem::exists(target));
        {
            std::ofstream stale(target, std::ios::binary | std::ios::trunc);
            stale << "stale-navsurface-bytes";
        }
        targets.push_back(target);
        readOnlyGuards.push_back(std::make_unique<ScopedReadOnlyFile>(target));
    }

    doc->MarkDirty();
    ResetRecordedSceneViewNotices();
    std::vector<std::string> loggedWarnings;
    {
        TestLog::ScopedLogCapture capture(&loggedWarnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("capture live");
        controller.RequestSaveScene();
        Logger::Log::Flush();
    }

    ASSERT_EQ(TestLog::CountLinesContaining(loggedWarnings, "capture live"), 1u);
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const auto* title = dynamic_cast<const Label*>(root.FindById("confirm-action-title"_sid));
    ASSERT_NE(title, nullptr);
    EXPECT_EQ(title->GetText(), "Baked navigation data could not be written");
    EXPECT_EQ(CountNoticeListItems(root), 6u);

    const std::string rendered = RenderedNoticeText(root);
    EXPECT_TRUE(rendered.starts_with("The scene is saved.")) << rendered;
    for (size_t index = 1; index <= 6; ++index)
        EXPECT_NE(rendered.find("\"Surface " + TwoDigitIndex(index) + " Nav\""), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("\"Surface 07 Nav\""), std::string::npos) << rendered;
    EXPECT_EQ(rendered.find("\"Surface 08 Nav\""), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("\n\nand 2 more files. The Log panel lists every file.\n\n"), std::string::npos)
        << rendered;
    EXPECT_NE(rendered.find("Check that the files are not read-only or open in another program, then save again."),
              std::string::npos)
        << rendered;
    EXPECT_NE(rendered.find("The scene will bake any missing or outdated tiles the next time it opens."),
              std::string::npos)
        << rendered;
    EXPECT_EQ(CountOccurrences(ToLowerAscii(rendered), "save again"), 1u) << rendered;

    for (size_t index = 0; index < surfaces.size(); ++index)
    {
        const std::string expectedName = "Surface " + TwoDigitIndex(index + 1u) + " Nav";
        const std::string line = TestLog::FirstLineContaining(loggedWarnings, "\"" + expectedName + "\"");
        EXPECT_FALSE(line.empty()) << "editor log must record failed write for " << expectedName;
        EXPECT_NE(line.find(PathToUtf8(targets[index])), std::string::npos) << line;
    }
}

// Save-before-quit opens the blocking failure notice before running the quit callback when a
// .navsurface write fails, and runs the quit callback once the user closes the notice.
TEST_F(NavigationBakedDataSaveTest, SaveBeforeQuitShowsFailureNoticeBeforeRunningQuitAction)
{
    world->AddComponentImmediate(first, Components::Name("Harbor Nav"));
    world->ProcessCommands();

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->SaveAs(sceneDirectory / "QuitWriteFailure.scene"));

    const std::filesystem::path target = FileOf(first);
    ASSERT_FALSE(target.empty());
    {
        std::ofstream stale(target, std::ios::binary | std::ios::trunc);
        stale << "stale-navsurface-bytes";
    }
    const ScopedReadOnlyFile readOnlyTarget(target);
    doc->MarkDirty();

    int proceeded = 0;
    bool discarded = true;
    controller.PromptSaveBefore(
        "quitting",
        [&proceeded, &discarded](bool changesDiscarded)
        {
            ++proceeded;
            discarded = changesDiscarded;
        },
        {});
    ASSERT_EQ(controller.GetActiveModalKind(), "saveChanges");

    std::string error;
    ASSERT_TRUE(controller.RespondToActiveModal("save", &error)) << error;
    EXPECT_FALSE(controller.IsSceneDirty());
    EXPECT_EQ(proceeded, 0) << "quit must wait until the user acknowledges the failed .navsurface write";
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const auto* title = dynamic_cast<const Label*>(root.FindById("confirm-action-title"_sid));
    ASSERT_NE(title, nullptr);
    EXPECT_EQ(title->GetText(), "Baked navigation data could not be written");
    EXPECT_TRUE(RenderedNoticeText(root).starts_with("The scene is saved.")) << RenderedNoticeText(root);
    // The quit goes on after the notice, so the notice says so and how to write the data later.
    const std::string rendered = RenderedNoticeText(root);
    EXPECT_NE(rendered.find("Check that the file is not read-only or open in another program. When you close this "
                            "window, the editor goes on with the action you chose. To write the baked navigation "
                            "data, open this scene again, wait for its bakes to finish, and save it."),
              std::string::npos)
        << rendered;
    EXPECT_EQ(ToLowerAscii(rendered).find("save again"), std::string::npos) << rendered;

    ASSERT_TRUE(controller.RespondToActiveModal("ok", &error)) << error;
    EXPECT_EQ(proceeded, 1);
    EXPECT_FALSE(discarded);
    EXPECT_TRUE(controller.GetActiveModalKind().empty());
}

// Save-before-project-switch opens the blocking failure notice before switching projects when a
// .navsurface write fails, and runs the switch callback once the user closes the notice.
TEST_F(NavigationBakedDataSaveTest, SaveBeforeProjectSwitchShowsFailureNoticeBeforeRunningSwitchAction)
{
    world->AddComponentImmediate(first, Components::Name("Harbor Nav"));
    world->ProcessCommands();

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->SaveAs(sceneDirectory / "ProjectSwitchWriteFailure.scene"));

    const std::filesystem::path target = FileOf(first);
    ASSERT_FALSE(target.empty());
    {
        std::ofstream stale(target, std::ios::binary | std::ios::trunc);
        stale << "stale-navsurface-bytes";
    }
    const ScopedReadOnlyFile readOnlyTarget(target);
    doc->MarkDirty();

    int switched = 0;
    bool discarded = true;
    controller.PromptSaveBefore(
        "opening another project",
        [&switched, &discarded](bool changesDiscarded)
        {
            ++switched;
            discarded = changesDiscarded;
        },
        {});
    ASSERT_EQ(controller.GetActiveModalKind(), "saveChanges");

    std::string error;
    ASSERT_TRUE(controller.RespondToActiveModal("save", &error)) << error;
    EXPECT_FALSE(controller.IsSceneDirty());
    EXPECT_EQ(switched, 0) << "project switch must wait until the user acknowledges the failed .navsurface write";
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const auto* title = dynamic_cast<const Label*>(root.FindById("confirm-action-title"_sid));
    ASSERT_NE(title, nullptr);
    EXPECT_EQ(title->GetText(), "Baked navigation data could not be written");
    EXPECT_TRUE(RenderedNoticeText(root).starts_with("The scene is saved.")) << RenderedNoticeText(root);

    ASSERT_TRUE(controller.RespondToActiveModal("ok", &error)) << error;
    EXPECT_EQ(switched, 1);
    EXPECT_FALSE(discarded);
    EXPECT_TRUE(controller.GetActiveModalKind().empty());
}

// Save-before-scene-change opens the blocking failure notice before switching away when a
// .navsurface write fails, and executes the pending scene change once the user closes the notice.
TEST_F(NavigationBakedDataSaveTest, SaveBeforeSceneChangeShowsFailureNoticeBeforeSwitchingScenes)
{
    world->AddComponentImmediate(first, Components::Name("Harbor Nav"));
    world->ProcessCommands();

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    const std::filesystem::path originalScene = sceneDirectory / "SceneChangeWriteFailure.scene";
    ASSERT_TRUE(doc->SaveAs(originalScene));

    const std::filesystem::path target = FileOf(first);
    ASSERT_FALSE(target.empty());
    {
        std::ofstream stale(target, std::ios::binary | std::ios::trunc);
        stale << "stale-navsurface-bytes";
    }
    const ScopedReadOnlyFile readOnlyTarget(target);
    doc->MarkDirty();

    controller.RequestNewScene();
    controller.Update(nullptr);
    ASSERT_EQ(controller.GetActiveModalKind(), "saveChanges");

    std::string error;
    ASSERT_TRUE(controller.RespondToActiveModal("save", &error)) << error;
    EXPECT_FALSE(controller.IsSceneDirty());
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const auto* title = dynamic_cast<const Label*>(root.FindById("confirm-action-title"_sid));
    ASSERT_NE(title, nullptr);
    EXPECT_EQ(title->GetText(), "Baked navigation data could not be written");
    EXPECT_TRUE(RenderedNoticeText(root).starts_with("The scene is saved.")) << RenderedNoticeText(root);

    // Ticking while the failure notice is open must keep the current scene until OK closes it.
    controller.Update(nullptr);
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    EXPECT_TRUE(controller.IsSceneChangeAwaitingAnswer()) << "Play Mode starts, and OK replaces the world of the game";
    ASSERT_TRUE(controller.GetActiveScenePath().has_value());
    EXPECT_EQ(controller.GetActiveScenePath()->filename(), originalScene.filename());

    ConfirmActionModal* notice = VisibleConfirmActionModal(root);
    ASSERT_NE(notice, nullptr);
    ASSERT_TRUE(controller.RespondToActiveModal("ok", &error)) << error;
    EXPECT_TRUE(controller.GetActiveModalKind().empty());
    controller.Update(nullptr);
    EXPECT_FALSE(controller.GetActiveScenePath().has_value());
    EXPECT_TRUE(controller.GetActiveModalKind().empty());

    // A second confirm of the closed notice queues no second scene change: the new scene keeps an
    // entity added after the change.
    const ECS::EntityHandle probe = world->Create().GetHandle();
    world->AddComponentImmediate(probe, Components::Name("Held Action Probe"));
    world->ProcessCommands();
    notice->ChooseConfirm();
    controller.Update(nullptr);
    const auto* probeName = world->GetComponent<Components::Name>(probe);
    ASSERT_NE(probeName, nullptr) << "a second scene change cleared the world";
    EXPECT_EQ(probeName->View(), "Held Action Probe");
}

// Escape closes the failure notice through its cancel path; the held quit runs once, and a later
// confirm of the closed notice does not run it again.
TEST_F(NavigationBakedDataSaveTest, EscapeOnFailureNoticeRunsTheHeldQuitOnce)
{
    world->AddComponentImmediate(first, Components::Name("Harbor Nav"));
    world->ProcessCommands();

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_TRUE(doc->SaveAs(sceneDirectory / "QuitEscape.scene"));

    const std::filesystem::path target = FileOf(first);
    ASSERT_FALSE(target.empty());
    {
        std::ofstream stale(target, std::ios::binary | std::ios::trunc);
        stale << "stale-navsurface-bytes";
    }
    const ScopedReadOnlyFile readOnlyTarget(target);
    doc->MarkDirty();

    int proceeded = 0;
    controller.PromptSaveBefore("quitting", [&proceeded](bool) { ++proceeded; }, {});
    std::string error;
    ASSERT_TRUE(controller.RespondToActiveModal("save", &error)) << error;
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    ConfirmActionModal* notice = VisibleConfirmActionModal(root);
    ASSERT_NE(notice, nullptr);
    EXPECT_EQ(proceeded, 0);

    notice->ChooseCancel();
    EXPECT_EQ(proceeded, 1) << "Escape must run the held quit";
    EXPECT_TRUE(controller.GetActiveModalKind().empty());
    notice->ChooseConfirm();
    EXPECT_EQ(proceeded, 1) << "the held quit runs once";
}

// An untitled scene saved through Save As inside a save-before-quit flow opens the failure notice
// when a .navsurface write fails, and the quit waits until the notice closes.
TEST_F(NavigationBakedDataSaveTest, SaveAsInSaveBeforeQuitShowsFailureNoticeBeforeRunningQuitAction)
{
    constexpr std::string_view kTag = "harbor-nav";
    world->AddComponentImmediate(first, Components::MakeSceneEntityTag(kTag));
    world->AddComponentImmediate(first, Components::Name("Harbor Nav"));
    world->ProcessCommands();

    // The file a Save As to "UntitledQuit.scene" writes for the tagged surface, made read-only first.
    const std::filesystem::path target =
        sceneDirectory / ("UntitledQuit-" + std::format("{:016x}", Hashing::Fnv1a64(kTag)) + ".navsurface");
    {
        std::ofstream stale(target, std::ios::binary | std::ios::trunc);
        stale << "stale-navsurface-bytes";
    }
    const ScopedReadOnlyFile readOnlyTarget(target);

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    Editor::SceneDocumentManager* doc = controller.GetDocument();
    ASSERT_NE(doc, nullptr);
    ASSERT_FALSE(doc->HasScenePath());
    doc->MarkDirty();

    int proceeded = 0;
    controller.PromptSaveBefore("quitting", [&proceeded](bool) { ++proceeded; }, {});
    std::string error;
    ASSERT_TRUE(controller.RespondToActiveModal("save", &error)) << error;
    ASSERT_EQ(controller.GetActiveModalKind(), "saveAs");
    ASSERT_NO_FATAL_FAILURE(CommitSaveAs(root, sceneDirectory, "UntitledQuit"));

    ASSERT_TRUE(doc->HasScenePath());
    EXPECT_EQ(proceeded, 0) << "quit must wait until the user acknowledges the failed .navsurface write";
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    const auto* title = dynamic_cast<const Label*>(root.FindById("confirm-action-title"_sid));
    ASSERT_NE(title, nullptr);
    EXPECT_EQ(title->GetText(), "Baked navigation data could not be written");

    ASSERT_TRUE(controller.RespondToActiveModal("ok", &error)) << error;
    EXPECT_EQ(proceeded, 1);
    EXPECT_TRUE(controller.GetActiveModalKind().empty());
}

// The same way for a scene change: it waits in the Save As and in the notice, and Play Mode does not start.
TEST_F(NavigationBakedDataSaveTest, SaveAsBeforeASceneChangeHoldsTheChangeUntilTheNoticeCloses)
{
    constexpr std::string_view kTag = "harbor-nav";
    world->AddComponentImmediate(first, Components::MakeSceneEntityTag(kTag));
    world->AddComponentImmediate(first, Components::Name("Harbor Nav"));
    world->ProcessCommands();

    // The file that a Save As to "UntitledChange.scene" writes for the tagged surface, read-only.
    const std::filesystem::path target =
        sceneDirectory / ("UntitledChange-" + std::format("{:016x}", Hashing::Fnv1a64(kTag)) + ".navsurface");
    std::ofstream(target, std::ios::binary | std::ios::trunc) << "stale-navsurface-bytes";
    const ScopedReadOnlyFile readOnlyTarget(target);

    Editor::EditorChangeNotifications notifications;
    UIElement root("TestRoot");
    Editor::SceneEditorController controller;
    controller.AttachToRoot(root, *world, notifications, nullptr);
    controller.MarkSceneDirty();
    controller.RequestNewScene();
    controller.Update(nullptr);
    std::string error;
    ASSERT_TRUE(controller.RespondToActiveModal("save", &error)) << error;
    ASSERT_EQ(controller.GetActiveModalKind(), "saveAs");
    EXPECT_TRUE(controller.IsSceneChangeAwaitingAnswer()) << "in the Save As";

    ASSERT_NO_FATAL_FAILURE(CommitSaveAs(root, sceneDirectory, "UntitledChange"));
    ASSERT_EQ(controller.GetActiveModalKind(), "notice");
    EXPECT_TRUE(controller.IsSceneChangeAwaitingAnswer()) << "in the notice";
    ASSERT_TRUE(controller.RespondToActiveModal("ok", &error)) << error;
    controller.Update(nullptr);
    EXPECT_FALSE(controller.IsSceneChangeAwaitingAnswer());
    EXPECT_FALSE(controller.GetActiveScenePath().has_value()) << "the new scene did not open";
}
