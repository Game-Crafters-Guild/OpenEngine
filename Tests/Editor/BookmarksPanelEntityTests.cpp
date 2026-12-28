// The bookmarks of entities in the Bookmarks panel: a bookmark names the entity by the id that the scene file gives it,
// so a click finds that entity after a save, a close and an open, and says when the entity is gone. Also the bookmarks
// of files that the startup scan of the project has not read yet: the panel keeps them until the scan ends.

#include "Panels/BookmarksPanel.h"

#include "EngineLogCapture.h"
#include "ImportGate.h"
#include "SceneViewNoticeRecorder.h"
#include "EarlierProjectSession.h"
#include "TestTempDir.h"
#include "UIElementSearch.h"

#include "Editor/DragDropPayloads.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityDecode.h"
#include "EditorChangeNotifications.h"
#include "EditorContext.h"
#include "Panels/ConfirmActionModal.h"
#include "Panels/HierarchyPanel.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Name.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Scene/SceneIO.h"
#include "UI/Interaction/DropTarget.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

namespace GameEngine
{
namespace
{

class BookmarksPanelEntityTests : public ::testing::Test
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
        EngineCore& engine = EngineCore::GetInstance();
        m_WorkspaceBefore = engine.GetWorkspaceRoot();
        engine.SetWorkspaceRoot(m_Project.Path());
        m_World = engine.EnsurePrimaryWorld();
        ASSERT_NE(m_World, nullptr);
        m_World->Clear();
        m_Context.ChangeNotifications = &m_Notifications;
        Editor::TestStubs::LastSceneViewNotice().clear();
        Editor::TestStubs::SceneViewNoticeCount() = 0;
        OpenPanels();
    }

    void TearDown() override
    {
        m_Manager.reset();
        m_World->Clear();
        EngineCore::GetInstance().SetWorkspaceRoot(m_WorkspaceBefore);
    }

    // The panels of an editor that starts: the Bookmarks panel reads the bookmarks of the project.
    void OpenPanels()
    {
        m_Manager.reset();
        m_Manager = std::make_unique<UIManager>(nullptr);
        m_Manager->SetRoot(std::make_unique<UIElement>());
        auto hierarchy = std::make_unique<HierarchyPanel>();
        m_Hierarchy = hierarchy.get();
        m_Manager->GetRootElement()->AddChild(std::move(hierarchy));
        m_Hierarchy->SetWorld(m_World);
        auto bookmarks = std::make_unique<BookmarksPanel>();
        m_Bookmarks = bookmarks.get();
        m_Manager->GetRootElement()->AddChild(std::move(bookmarks));
        m_Bookmarks->SetHierarchyPanel(m_Hierarchy);
        m_Bookmarks->SetGetCurrentScenePath([this] { return m_OpenScene; });
        m_Bookmarks->SetOnOpenScene([this](const std::filesystem::path& scene) { m_AskedToOpen = scene; });
        m_Bookmarks->SetEditorContext(&m_Context);
        Drain();
    }

    // Each frame reads the changes of the world into the rows of the Hierarchy and drains once. Four frames are more
    // than an open without a question takes.
    void Drain()
    {
        for (int frame = 0; frame < 4; ++frame)
        {
            m_Hierarchy->Update();
            m_Manager->DrainDeferredActionsOnce();
        }
    }

    ECS::EntityHandle Create(const char* name)
    {
        const ECS::EntityHandle entity = m_World->CreateEntity();
        m_World->AddComponentImmediate(entity, Components::Transform{});
        m_World->AddComponentImmediate(entity, Components::MakeName(name));
        return entity;
    }

    ECS::EntityHandle Find(std::string_view name)
    {
        std::vector<ECS::EntityHandle> alive;
        m_World->GetAliveEntitiesSnapshot(alive);
        for (const ECS::EntityHandle entity : alive)
        {
            const auto* entityName = m_World->GetComponent<Components::Name>(entity);
            if (entityName && entityName->View() == name)
                return entity;
        }
        return {};
    }

    std::filesystem::path Save(const char* file)
    {
        const std::filesystem::path scene = m_Project.Path() / file;
        const Scene::SceneIOResult written = Scene::WriteSceneFile(*m_World, scene);
        EXPECT_TRUE(written) << written.Error->message;
        m_OpenScene = scene;
        return scene;
    }

    // As the editor opens a scene: the world is cleared and filled, then the structure event follows.
    void Open(const std::filesystem::path& scene)
    {
        const Scene::SceneInstantiateResult read = Scene::ReadSceneInto(*m_World, scene);
        ASSERT_TRUE(read) << read.Error->message;
        m_OpenScene = scene;
        Editor::EditorChangeNotifications::WorldStructureChangedEvent opened{};
        opened.world = m_World;
        m_Notifications.NotifyWorldStructureChanged(opened);
        Drain();
    }

    // Drags the rows of `entities` from the Hierarchy to the Bookmarks panel.
    void DropOnBookmarks(const std::vector<ECS::EntityHandle>& entities)
    {
        Editor::HierarchyEntityDragPayload payload;
        for (const ECS::EntityHandle entity : entities)
            payload.treeIds.push_back(Editor::EncodeHierarchyTreeId(entity));
        UI::Interaction::DropRequest request{};
        request.payload = UI::Interaction::DragPayload::Create(std::move(payload));
        m_Bookmarks->PerformDrop(request);
        Drain();
    }

    // The name of the selected entity, "" when nothing is selected, or "<n> entities".
    std::string Selected()
    {
        const auto ids = m_Hierarchy->GetSelectionItemIds();
        if (ids.size() > 1)
            return std::to_string(ids.size()) + " entities";
        const ECS::EntityHandle entity = ids.empty() ? ECS::EntityHandle{} : Editor::DecodeHierarchyTreeId(ids.front());
        const auto* name = m_World->IsValid(entity) ? m_World->GetComponent<Components::Name>(entity) : nullptr;
        return name ? std::string(name->View()) : std::string();
    }

    void Click(size_t bookmark)
    {
        m_Bookmarks->NavigateToBookmark(bookmark);
        Drain();
    }

    std::filesystem::path BookmarksFile() const { return m_Project.Path() / ".Editor" / BookmarksKeys::kFileName; }

    const TestUtils::ScopedTempDir m_Project{TestUtils::MakeUniqueTempDirectory("ge_entity_bookmarks")};
    std::filesystem::path m_WorkspaceBefore;
    ECS::World* m_World = nullptr;
    std::optional<std::filesystem::path> m_OpenScene;
    std::filesystem::path m_AskedToOpen;
    Editor::EditorChangeNotifications m_Notifications;
    EditorContext m_Context;
    std::unique_ptr<UIManager> m_Manager;
    HierarchyPanel* m_Hierarchy = nullptr;
    BookmarksPanel* m_Bookmarks = nullptr;
};

// The first entity of the session is deleted before the save, so each entity gets another handle from the open.
TEST_F(BookmarksPanelEntityTests, AClickFindsTheEntityAfterTheSceneIsSavedAndOpenedAgain)
{
    const ECS::EntityHandle removed = Create("Removed");
    Create("Lamp");
    const ECS::EntityHandle door = Create("Door");
    m_World->DestroyEntityImmediate(removed);
    const std::filesystem::path scene = Save("House.scene");
    DropOnBookmarks({door});
    ASSERT_EQ(m_Bookmarks->GetBookmarkCount(), 1u);

    OpenPanels();
    Open(scene);
    ASSERT_NE(Find("Door"), door) << "the open gave the same handle, so the test shows nothing";
    Click(0);

    EXPECT_EQ(Selected(), "Door");
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 0u);
}

TEST_F(BookmarksPanelEntityTests, ADeletedEntityBeforeTheBookmarkedOneDoesNotMoveTheBookmark)
{
    Create("Lamp");
    const ECS::EntityHandle door = Create("Door");
    Create("Window");
    const std::filesystem::path scene = Save("House.scene");
    DropOnBookmarks({door});

    m_World->DestroyEntityImmediate(Find("Lamp"));
    Save("House.scene");
    OpenPanels();
    Open(scene);
    Click(0);

    EXPECT_EQ(Selected(), "Door");
}

TEST_F(BookmarksPanelEntityTests, AClickOnTheBookmarkOfADeletedEntitySaysThatItIsGone)
{
    Create("Lamp");
    const ECS::EntityHandle door = Create("Door");
    const std::filesystem::path scene = Save("House.scene");
    DropOnBookmarks({door});
    m_World->DestroyEntityImmediate(door);
    Save("House.scene");
    Open(scene);
    Click(0);

    EXPECT_EQ(Selected(), "");
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 1u);
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "\"Door\" is not in \"House.scene\" anymore: remove its bookmark, or bookmark the entity that replaced "
              "it.");
}

TEST_F(BookmarksPanelEntityTests, AClickOnTheBookmarkOfADeletedSceneSaysThatTheSceneIsGone)
{
    const ECS::EntityHandle door = Create("Door");
    const std::filesystem::path house = Save("House.scene");
    DropOnBookmarks({door});
    m_World->Clear();
    Create("Boat");
    Open(Save("Harbor.scene"));
    EngineCore::GetInstance().GetAssetManager().UnregisterAssetPath(house);
    std::filesystem::remove(house);
    Click(0);

    EXPECT_EQ(EditorTesting::FindFirst<ConfirmActionModal>(*m_Bookmarks), nullptr) << "it asks to open no scene";
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "The scene of \"Door\" is not in the project anymore: remove its bookmark, or put the scene file back.");
}

TEST_F(BookmarksPanelEntityTests, AClickFindsTheEntityAfterTheSceneFileIsRenamed)
{
    const ECS::EntityHandle door = Create("Door");
    const std::filesystem::path house = Save("House.scene");
    DropOnBookmarks({door});
    const std::filesystem::path cottage = m_Project.Path() / "Cottage.scene";
    std::filesystem::rename(house, cottage);
    (void)EngineCore::GetInstance().GetAssetManager().RenameAssetPath(house, cottage);
    Open(cottage);
    Click(0);

    EXPECT_EQ(Selected(), "Door");
}

// An entity has no id until a save gives it one, and an untitled scene has no file.
TEST_F(BookmarksPanelEntityTests, AnEntityThatNoSavedSceneHoldsGetsANoticeAndNoBookmark)
{
    const ECS::EntityHandle lamp = Create("Lamp");
    DropOnBookmarks({lamp});
    EXPECT_EQ(m_Bookmarks->GetBookmarkCount(), 0u);
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "\"Lamp\" is not in a saved scene yet: save the scene, then add the bookmark again.");

    Save("House.scene");
    const ECS::EntityHandle door = Create("Door");
    const ECS::EntityHandle window = Create("Window");
    DropOnBookmarks({door, lamp, window});
    EXPECT_EQ(m_Bookmarks->GetBookmarkCount(), 1u);
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "\"Door\" and 1 other entity are not in a saved scene yet: save the scene, then add their bookmarks "
              "again.");
    Click(0);
    EXPECT_EQ(Selected(), "Lamp");
}

// Both scenes have an entity with the id "door", so the bookmark must not take the one of the scene that is open now.
TEST_F(BookmarksPanelEntityTests, ABookmarkOfAnotherSceneWaitsUntilThatSceneOpens)
{
    Create("Door");
    const std::filesystem::path house = Save("House.scene");
    DropOnBookmarks({Find("Door")});
    m_World->Clear();
    Create("Door");
    Create("Boat");
    const std::filesystem::path harbor = Save("Harbor.scene");
    OpenPanels();

    Click(0);
    auto* question = EditorTesting::FindFirst<ConfirmActionModal>(*m_Bookmarks);
    ASSERT_NE(question, nullptr);
    ASSERT_TRUE(question->IsVisible());
    question->ChooseConfirm();
    Drain();
    ASSERT_TRUE(std::filesystem::equivalent(m_AskedToOpen, house));
    EXPECT_EQ(m_AskedToOpen.filename(), house.filename()) << "the registry's key of the path has no letter case";
    // The editor asks here about the changes of the open scene, so the open comes some frames later.
    EXPECT_EQ(Selected(), "");
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 0u);
    Open(house);
    EXPECT_EQ(Selected(), "Door");

    // The user cancels the open, and another scene opens: the wait is over.
    Open(harbor);
    m_Hierarchy->SelectEntity(Find("Boat"));
    Click(0);
    question->ChooseConfirm();
    Open(harbor);
    EXPECT_NE(Selected(), "Door") << "the door of the other scene";
    Open(house);
    EXPECT_NE(Selected(), "Door");
    EXPECT_EQ(Editor::TestStubs::SceneViewNoticeCount(), 0u);
}

// Three of the rows name no entity of a scene asset: "Door" holds a path and an entity handle, "Boat" has no scene, and
// "Buoy" is empty. The asset "Rope" without a reference stays.
TEST_F(BookmarksPanelEntityTests, ABookmarkThatNamesAnEntityHandleIsDroppedWithOneLogLine)
{
    std::filesystem::create_directories(BookmarksFile().parent_path());
    std::ofstream(BookmarksFile())
        << R"({"rowHeight": 40.0, "bookmarks": [)"
           R"({"type": 2, "reference": "/House.scene|1:1", "name": "Door", "iconPath": "", "order": 0},)"
           R"({"type": 0, "reference": "polyhaven:chair", "name": "Chair", "iconPath": "", "order": 1},)"
           R"({"type": 2, "reference": "|12:3", "name": "Boat", "iconPath": "", "order": 2},)"
           R"({"type": 2, "reference": "", "name": "Buoy", "iconPath": "", "order": 4},)"
           R"({"type": 0, "name": "Rope", "order": 5},)"
           R"({"type": 2, "reference": "6c1f0a52-3b7e-4d19-9a40-5e2d8c7b1f36|lamp", "name": "Lamp",)"
           R"( "iconPath": "", "order": 3}]})";

    std::vector<std::string> log;
    {
        TestLog::ScopedEngineLogCapture capture(&log);
        OpenPanels();
        OpenPanels();
    }
    EXPECT_EQ(m_Bookmarks->GetBookmarkCount(), 3u);

    std::vector<std::string> drops;
    for (const std::string& line : log)
        if (line.find("Dropped these entity bookmarks") != std::string::npos)
            drops.push_back(line);
    ASSERT_EQ(drops.size(), 1u);
    EXPECT_NE(drops.front().find("\"Door\", \"Boat\", \"Buoy\""), std::string::npos) << drops.front();

    std::ifstream file(BookmarksFile());
    const std::string text{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    EXPECT_EQ(text.find("Door"), std::string::npos) << text;
    EXPECT_NE(text.find("Chair"), std::string::npos) << text;
    EXPECT_NE(text.find("Lamp"), std::string::npos) << text;
    EXPECT_NE(text.find("Rope"), std::string::npos) << text;
    EXPECT_NE(text.find("rowHeight"), std::string::npos) << text;
}

// The project of these tests has files and no asset database, as after the loss of the database: only the startup scan
// makes its files known, and the scan waits for FinishScan.
class BookmarksPanelScanTests : public BookmarksPanelEntityTests
{
  protected:
    void SetUp() override
    {
        EngineCore& engine = EngineCore::GetInstance();
        m_EngineSource = {engine.GetAssetManager().GetAssetRoot(), engine.GetAuthoritativeAssetDbFile(),
                          engine.GetAssetDbCacheRoot()};
        BookmarksPanelEntityTests::SetUp();
        std::filesystem::create_directories(m_Project.Path() / "Empty");
        std::filesystem::create_directories(m_Project.Path() / "Assets");
        TestUtils::LeaveDatabaseOfEarlierSession(SourceIn("Assets").AuthoritativeDbFile);
        std::ofstream(m_Project.Path() / "Assets" / "Crate.prefab") << "[prefab version=1]\n[entity id=\"root\"]\n";
        Save("Assets/House.scene");
    }

    void TearDown() override
    {
        m_Gate->Release();
        Rebind(m_EngineSource);
        BookmarksPanelEntityTests::TearDown();
    }

    static Bookmark MakeBookmark(BookmarkType type, const char* file, const char* name)
    {
        const GUID guid = AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, file);
        return {type, guid.ToString() + (type == BookmarkType::Entity ? "|door" : ""), name, ""};
    }

    // Every job worker is held before the project becomes the source, so its scan is queued and reads nothing. The
    // empty folder comes first: a save of the store of the engine's own source would also wait for a worker.
    void StartWithHeldScan()
    {
        ASSERT_NO_FATAL_FAILURE(Rebind(SourceIn("Empty")));
        AssetRegistry& registry = EngineCore::GetInstance().GetAssetManager().GetRegistry();
        registry.WaitForStartupScan(kAssetSourceAliasProject);
        ASSERT_TRUE(registry.SaveToFile({}));
        JobSystem::WorkStealingThreadPool& pool = EngineCore::GetInstance().GetJobSystem();
        const int workers = static_cast<int>(pool.GetWorkerCount());
        for (int worker = 0; worker < workers; ++worker)
            pool.EnqueueWork([gate = m_Gate] { gate->Hold(); });
        ASSERT_TRUE(m_Gate->WaitForEntered(workers));
        ASSERT_NO_FATAL_FAILURE(Rebind(SourceIn("Assets")));
        ASSERT_TRUE(registry.IsStartupScanRunning(kAssetSourceAliasProject));
        OpenPanels();
    }

    // Ends the scan, then runs the timers of the panel.
    void FinishScan()
    {
        m_Gate->Release();
        EngineCore::GetInstance().GetAssetManager().GetRegistry().WaitForStartupScan(kAssetSourceAliasProject);
        m_Manager->GetScheduler()->ProcessDue(std::chrono::steady_clock::now() + std::chrono::seconds(1));
        Drain();
    }

    // The names in the file of the bookmarks, from the top.
    std::string SavedNames() const
    {
        std::ifstream file(BookmarksFile());
        const nlohmann::json saved = nlohmann::json::parse(file, nullptr, /*allow_exceptions=*/false);
        std::string names;
        for (const nlohmann::json& bookmark : saved.value(BookmarksKeys::kBookmarksKey, nlohmann::json::array()))
            names += (names.empty() ? "" : ", ") + bookmark.value("name", std::string("?"));
        return names;
    }

    const Bookmark m_Crate = MakeBookmark(BookmarkType::Asset, "Crate.prefab", "Crate");
    const Bookmark m_House = MakeBookmark(BookmarkType::Scene, "House.scene", "House");
    const Bookmark m_Gone = MakeBookmark(BookmarkType::Asset, "Gone.prefab", "Gone");
    const Bookmark m_Door = MakeBookmark(BookmarkType::Entity, "House.scene", "Door");

  private:
    AssetManager::SourceRebindDesc SourceIn(const char* folder) const
    {
        const std::string name = folder;
        return {m_Project.Path() / name, m_Project.Path() / (name + ".assetdb"), m_Project.Path() / (name + "Cache")};
    }

    static void Rebind(const AssetManager::SourceRebindDesc& source)
    {
        AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
        const auto done = std::make_shared<bool>(false); // the completion can run after a wait that timed out
        ASSERT_TRUE(assets.BeginRebindSource(kAssetSourceAliasProject, source,
                                             [done](bool rebound) { *done = rebound; }));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
        while (!*done && std::chrono::steady_clock::now() < deadline)
            assets.Update();
        ASSERT_TRUE(*done) << "the project source did not move";
    }

    const std::shared_ptr<Testing::ImportGate> m_Gate = std::make_shared<Testing::ImportGate>();
    AssetManager::SourceRebindDesc m_EngineSource;
};

TEST_F(BookmarksPanelScanTests, ABookmarkAddedDuringTheScanKeepsThoseOfFilesThatTheScanHasNotReadYet)
{
    for (const Bookmark& bookmark : {m_Crate, m_House, m_Gone})
        m_Bookmarks->AddBookmark(bookmark);
    ASSERT_NO_FATAL_FAILURE(StartWithHeldScan());

    m_Bookmarks->AddBookmark(m_Door);
    EXPECT_EQ(SavedNames(), "Door, Gone, House, Crate");

    FinishScan();
    EXPECT_LT(m_Bookmarks->FindBookmarkIndex(m_Crate), m_Bookmarks->GetBookmarkCount());
    EXPECT_LT(m_Bookmarks->FindBookmarkIndex(m_House), m_Bookmarks->GetBookmarkCount());
    EXPECT_EQ(m_Bookmarks->FindBookmarkIndex(m_Gone), m_Bookmarks->GetBookmarkCount())
        << "the scan found no such file, so the panel no longer shows its bookmark";
}

TEST_F(BookmarksPanelScanTests, AClickDuringTheScanAsksToClickAgain)
{
    m_Bookmarks->AddBookmark(m_Crate);
    m_Bookmarks->AddBookmark(m_Door);
    ASSERT_NO_FATAL_FAILURE(StartWithHeldScan());
    ASSERT_EQ(m_Bookmarks->GetBookmarkCount(), 2u);

    Click(0);
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "The editor still reads the files of the project: click \"Door\" again in a moment.");
    Click(1);
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "The editor still reads the files of the project: click \"Crate\" again in a moment.");
}

} // namespace
} // namespace GameEngine
