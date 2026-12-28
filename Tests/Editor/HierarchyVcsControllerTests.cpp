// The Hierarchy's version control markers and menus: the panel's frame never waits for the provider, the markers and
// the ghost rows come with the answer, one frame reads a bounded number of entities for them, and a menu acts on the
// entity that it was opened for.

#include "Panels/HierarchyPanel.h"
#include "VersionControl/Ui/HierarchyVcsController.h"

#include "SceneVersionControlFake.h"
#include "SharedHeadlessDevice.h"
#include "UIElementSearch.h"

#include "../ComponentRelayoutFixture.h"
#include "../HangGuard.h"
#include "../TestTempDir.h"

#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Navigation/NavigationAgent.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneLostPrefab.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityDecode.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "EditorContext.h"
#include "EditorContextMenu/InterceptableContextMenu.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "TerrainECS/Planet/PlanetSculptDab.h"
#include "TerrainECS/TerrainService.h"
#include "UI/Controls/TreeView.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"
#include "UndoRedo/UndoRedoService.h"
#include "VersionControl/EditorVersionControlService.h"
#include "VersionControl/SceneDiff/SceneBaselineRevert.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{
using GameEngine::EngineCore;
using GameEngine::HierarchyPanel;
using GameEngine::InterceptableContextMenu;
using GameEngine::TreeView;
using GameEngine::UIElement;
using GameEngine::UIManager;
using GameEngine::Components::HierarchyOrder;
using GameEngine::Components::Name;
using GameEngine::Components::Parent;
using GameEngine::Components::SceneEntityTag;
using GameEngine::Components::SplineComponent;
using GameEngine::ECS::EntityHandle;
using GameEngine::Editor::EncodeHierarchyTreeId;
using GameEngine::Editor::HierarchyVcsController;
using GameEngine::Editor::MakeGhostTreeId;
using GameEngine::Editor::Testing::RegisterSceneVcsFake;
using GameEngine::Editor::Testing::SceneVcsFake;
using GameEngine::SplineECS::SplineService;

constexpr float kFrameSeconds = 1.0f / 60.0f;

constexpr std::string_view kBase = "[scene name=\"Room\" version=1]\n"
                                   "[entity id=\"room\"]\nName.value = \"Room\"\n"
                                   "[entity id=\"shelf\" parent=\"room\"]\nName.value = \"Shelf\"\n"
                                   "[entity id=\"lamp\" parent=\"shelf\"]\nName.value = \"Lamp\"\nLight.intensity = 5\n"
                                   "[entity id=\"chair\" parent=\"room\"]\nName.value = \"Chair\"\n";
// The lamp is brighter and the chair is gone.
constexpr std::string_view kSaved = "[scene name=\"Room\" version=1]\r\n"
                                    "[entity id=\"room\"]\r\nName.value = \"Room\"\r\n"
                                    "[entity id=\"shelf\" parent=\"room\"]\r\nName.value = \"Shelf\"\r\n"
                                    "[entity id=\"lamp\" parent=\"shelf\"]\r\nName.value = \"Lamp\"\r\nLight.intensity = 9\r\n";

// Takes each menu that the editor shows, in place of a popup.
class MenuCatcher
{
public:
    MenuCatcher()
    {
        InterceptableContextMenu::SetInterceptor([this](InterceptableContextMenu::Capture&& menu)
                                                 {
                                                     Menus.push_back(std::move(menu));
                                                     return true;
                                                 });
    }
    ~MenuCatcher() { InterceptableContextMenu::SetInterceptor({}); }

    // The command of `item` in the last menu; 0 without a menu or an item of this name.
    uint32_t CommandOf(std::string_view item) const
    {
        if (!Menus.empty())
            for (const InterceptableContextMenu::CapturedItem& candidate : Menus.back().Items)
                if (candidate.Path == item)
                    return candidate.CommandId;
        return 0;
    }

    std::vector<InterceptableContextMenu::Capture> Menus;
};

class HierarchyVcsControllerTests : public ::testing::Test
{
protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            GameEngine::ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }

    void SetUp() override
    {
        static SceneVcsFake& fake = RegisterSceneVcsFake("hierarchyVcsControllerTest", -20);
        Vcs = &fake;
        fake.Reset();
        fake.Repository = true;
        fake.BaseContent = std::string(kBase);
        WriteScene(std::string(kSaved));

        World.EnableLifecycleEvents<Parent>();
        Room = MakeSavedEntity("room");
        Shelf = MakeSavedEntity("shelf", Room);
        Lamp = MakeSavedEntity("lamp", Shelf);

        Manager.SetRoot(std::make_unique<UIElement>());
        auto panel = std::make_unique<HierarchyPanel>();
        Panel = panel.get();
        Manager.GetRootElement()->AddChild(std::move(panel));
        Panel->SetWorld(&World);
        Context.VcsService = &Service;
        // A menu needs a window. MenuCatcher takes the menu before anything reads this one.
        Context.MainWindow = reinterpret_cast<GameEngine::Platform::Window*>(std::uintptr_t{1});
        Panel->SetContext(&Context);
        Service.Scene().SetScenePathProvider([this]() { return &ScenePath; });
        Controller = std::make_unique<HierarchyVcsController>(*Panel);
    }

    void TearDown() override
    {
        Controller.reset();
        Panel->SetContext(nullptr);
        Service.Shutdown();
        Vcs->Repository = false;
        Manager.DrainDeferredActionsOnce();
    }

    void WriteScene(const std::string& content)
    {
        std::ofstream(ScenePath, std::ios::binary | std::ios::trunc) << content;
    }

    EntityHandle MakeSavedEntity(std::string_view sceneId, EntityHandle parent = {})
    {
        const EntityHandle entity = World.CreateEntity();
        World.AddComponentImmediate(entity, GameEngine::Components::MakeSceneEntityTag(sceneId));
        if (parent.IsValid())
            World.AddComponentImmediate(entity, Parent{parent});
        return entity;
    }

    // One editor tick, as EditorApplication runs it.
    void Tick()
    {
        Service.PumpDeferredWork();
        Manager.DrainDeferredActionsOnce();
        Panel->Update();
    }

    ::testing::AssertionResult TickUntil(const std::function<bool()>& holds)
    {
        return GameEngine::Tests::HoldsBeforeHangGuard([this, &holds]()
                                                       {
                                                           Tick();
                                                           return holds();
                                                       });
    }

    ::testing::AssertionResult TickUntilTheDiffIsLoaded()
    {
        return TickUntil([this]() { return Service.Scene().Changes() != nullptr; });
    }

    // Saves `content` and waits for its changes, which name `removed` removed entities, and for their ghost rows.
    ::testing::AssertionResult SaveAndShowGhosts(const std::string& content, size_t removed)
    {
        WriteScene(content);
        Service.Scene().ReloadChanges();
        const auto loaded = TickUntil([this, removed]()
                                      {
                                          const auto* changes = Service.Scene().Changes();
                                          return changes && changes->RemovedKeys.size() == removed;
                                      });
        Controller->Refresh();
        Controller->Update();
        return loaded;
    }

    // Gives the panel and its tree a size, so that a UI update binds rows.
    void LayOutThePanel()
    {
        constexpr uint32_t kSizePx = 400;
        Manager.SetLayoutSizeOverride(kSizePx, kSizePx);
        for (UIElement* element : {static_cast<UIElement*>(Panel),
                                   static_cast<UIElement*>(EditorTesting::FindFirst<TreeView>(*Panel))})
            element->Style()
                .Set(GameEngine::Style::Width, GameEngine::StyleLength::Px(kSizePx))
                .Set(GameEngine::Style::Height, GameEngine::StyleLength::Px(kSizePx));
    }

    EntityHandle FindAlive(std::string_view sceneId) const
    {
        std::vector<EntityHandle> alive;
        World.GetAliveEntitiesSnapshot(alive);
        const auto found = std::find_if(alive.begin(), alive.end(), [this, sceneId](EntityHandle entity)
                                        {
                                            const auto* tag = World.GetComponent<SceneEntityTag>(entity);
                                            return tag && tag->View() == sceneId;
                                        });
        return found == alive.end() ? EntityHandle{} : *found;
    }

    bool IsAlive(std::string_view sceneId) const { return FindAlive(sceneId).IsValid(); }

    void OpenTheLockMenuOfTheShelf(const std::function<void()>& meanwhile)
    {
        OpenTheLockMenuOf(Shelf, "shelf", meanwhile);
    }

    // Opens the lock menu of an entity that is the same in both files. A job reads its base values first, and this
    // ticks until they are there. `meanwhile` runs while the menu waits.
    void OpenTheLockMenuOf(EntityHandle entity, std::string_view sceneId, const std::function<void()>& meanwhile)
    {
        Controller->SetContext(&Context);
        ASSERT_TRUE(TickUntilTheDiffIsLoaded());
        Tick();
        Controller->ShowLockContextMenu(EncodeHierarchyTreeId(entity), 30.0f, 40.0f);
        meanwhile();
        ASSERT_TRUE(TickUntil([this, sceneId]() { return !Service.Scene().FindEntity(sceneId).IsReading; }));
        Tick();
        ASSERT_NE(Service.Scene().FindEntity(sceneId).Diff, nullptr);
    }

    // Restores the chair, which the last commit has with `committedPlace`. Its siblings in the room are the shelf and a
    // new bench, with `places`. Gives the rows of the room; an undo and a redo give the same ones.
    std::vector<EntityHandle> RestoreTheChair(std::string_view committedPlace, std::array<int32_t, 2> places)
    {
        const std::string bench = "[entity id=\"bench\" parent=\"room\"]\nName.value = \"Bench\"\n";
        Vcs->BaseContent = std::string(kBase) + "HierarchyOrder.order = " + std::string(committedPlace) + "\n" + bench;
        World.AddComponentImmediate(Shelf, HierarchyOrder{places[0]});
        World.AddComponentImmediate(MakeSavedEntity("bench", Room), HierarchyOrder{places[1]});
        EXPECT_TRUE(SaveAndShowGhosts(std::string(kSaved) + bench, 1));
        GameEngine::Editor::UndoRedoService undo;
        Panel->SetUndoRedoService(&undo);
        const MenuCatcher menus;
        EXPECT_TRUE(Controller->ShowContextMenu(MakeGhostTreeId(0), 0.0f, 0.0f));
        if (!menus.Menus.empty())
            menus.Menus.back().Invoke(menus.CommandOf("Restore Entity from Baseline"));
        EXPECT_TRUE(IsAlive("chair"));

        const std::vector<EntityHandle> rows = GameEngine::Editor::ChildrenInHierarchyOrder(World, Room);
        undo.Undo();
        EXPECT_FALSE(IsAlive("chair"));
        undo.Redo();
        Panel->SetUndoRedoService(nullptr);
        EXPECT_EQ(GameEngine::Editor::ChildrenInHierarchyOrder(World, Room), rows);
        return rows;
    }

    int32_t PlaceOf(EntityHandle entity) const
    {
        const auto* place = World.GetComponent<HierarchyOrder>(entity);
        return place ? place->order : -1;
    }

    static std::string DotTooltip(const UIElement& row)
    {
        for (const auto& child : row.GetChildren())
            if (child->HasClass("hierarchy-vcs-diff-dot"))
                return child->GetTooltip();
        return {};
    }

    // Empty for a row with no marker.
    std::string MarkerOf(EntityHandle entity)
    {
        UIElement row;
        Controller->DecorateRow(entity, row);
        return row.HasClass("has-vcs-diff") ? DotTooltip(row) : std::string{};
    }

    // Empty when there is no first ghost row.
    std::string FirstGhostTooltip()
    {
        UIElement row;
        Controller->DecorateGhostRow(MakeGhostTreeId(0), row);
        return DotTooltip(row);
    }

    // First member: destroyed last, after the UIManager releases its GPU buffers.
    SharedDeviceReleaseRetirement ReleaseRetirement;
    SceneVcsFake* Vcs = nullptr;
    GameEngine::TestUtils::ScopedTempDir Folder{GameEngine::TestUtils::MakeUniqueTempDirectory("ge_hierarchy_vcs")};
    std::filesystem::path ScenePath = Folder.Path() / "Room.scene";
    GameEngine::ECS::World World;
    EntityHandle Room;
    EntityHandle Shelf;
    EntityHandle Lamp;
    JobSystem::WorkStealingThreadPool Pool{2};
    GameEngine::EditorVersionControlService Service{Pool};
    GameEngine::EditorContext Context;
    UIManager Manager{SharedHeadlessDevice()};
    HierarchyPanel* Panel = nullptr;
    std::unique_ptr<HierarchyVcsController> Controller;
};
} // namespace

TEST_F(HierarchyVcsControllerTests, ThePanelUpdatesWhileTheProviderIsSlow)
{
    std::promise<void> release;
    std::shared_future<void> released = release.get_future().share();
    Vcs->OnBaseRead = [released](const std::filesystem::path&) { released.wait(); };
    Vcs->OnLockQuery = [released](const std::filesystem::path&) { released.wait(); };

    // The provider answers only after these ticks, so a tick that waits for it never ends.
    const bool asked = GameEngine::Tests::WaitUntil([this]()
                                                    {
                                                        Tick();
                                                        return Vcs->BaseReads == 1 && Vcs->LockQueries == 1;
                                                    },
                                                    GameEngine::Tests::kHangGuard);
    EXPECT_TRUE(asked);
    EXPECT_NE(Vcs->AskedOnThread.load(), std::this_thread::get_id()) << "the UI thread ran the provider";
    EXPECT_EQ(MarkerOf(Lamp), "") << "a marker without an answer";
    // A full refresh, as each structural edit makes it, waits for nothing either.
    Panel->Refresh(false);
    Tick();
    release.set_value();

    ASSERT_TRUE(TickUntilTheDiffIsLoaded());
    EXPECT_NE(MarkerOf(Lamp).find("Modified"), std::string::npos) << MarkerOf(Lamp);
    EXPECT_EQ(Vcs->BaseReads, 1) << "the panel's refresh asked the provider again";
}

TEST_F(HierarchyVcsControllerTests, ARowCountsTheChangedEntitiesBelowIt)
{
    ASSERT_TRUE(TickUntilTheDiffIsLoaded());
    Controller->Refresh();
    EXPECT_NE(MarkerOf(Lamp).find("Baseline: 5"), std::string::npos) << MarkerOf(Lamp);
    for (const EntityHandle above : {Shelf, Room})
        EXPECT_NE(MarkerOf(above).find("Descendants: 1 changed"), std::string::npos) << MarkerOf(above);

    // An entity that no save has seen has no scene id. It counts as added.
    const EntityHandle book = World.CreateEntity();
    World.AddComponentImmediate(book, Parent{Shelf});
    Controller->Refresh();
    EXPECT_NE(MarkerOf(book).find("Added"), std::string::npos) << MarkerOf(book);
    for (const EntityHandle above : {Shelf, Room})
        EXPECT_NE(MarkerOf(above).find("Added: 1 · Modified: 1"), std::string::npos) << MarkerOf(above);
}

TEST_F(HierarchyVcsControllerTests, TheAnswerMarksARowAlsoWhileAnotherRowChangesInEachFrame)
{
    if (!SharedHeadlessDevice())
        GTEST_SKIP() << "no Vulkan device, and a UI without one binds no row";
    // No removed entity: its ghost row would bind every row again.
    Vcs->BaseContent = std::string(kSaved);
    WriteScene(std::string(kSaved) + "Light.range = 3\n");
    const EntityHandle crate = MakeSavedEntity("crate");
    World.AddComponentImmediate(crate, Name{});
    int renames = 0;
    const auto frame = [this, crate, &renames]()
    {
        *World.GetComponentForWrite<Name>(crate) = GameEngine::Components::MakeName("Crate" + std::to_string(++renames));
        Service.PumpDeferredWork();
        Panel->Update();
        Manager.Update(kFrameSeconds, /*interactive=*/true);
    };
    LayOutThePanel();
    const TreeView* tree = EditorTesting::FindFirst<TreeView>(*Panel);
    ASSERT_NE(tree, nullptr);
    ASSERT_TRUE(GameEngine::Tests::HoldsBeforeHangGuard([this, &frame]()
                                                        {
                                                            frame();
                                                            return Service.Scene().Changes() != nullptr;
                                                        }));
    // The panel hears of the answer in a posted refresh, and the tree binds in the frame after it.
    for (int settle = 0; settle < 4; ++settle)
        frame();
    const UIElement* room = tree->FindBoundRow(EncodeHierarchyTreeId(Room));
    ASSERT_NE(room, nullptr);
    EXPECT_TRUE(room->HasClass("has-vcs-diff")) << "the marker of the lamp below the room never comes";
}

TEST_F(HierarchyVcsControllerTests, AGhostStandsForARemovedEntityUntilItIsAliveAgain)
{
    ASSERT_TRUE(TickUntilTheDiffIsLoaded());
    Controller->Refresh();
    Controller->Update();
    EXPECT_NE(FirstGhostTooltip().find("Entity: Chair"), std::string::npos) << FirstGhostTooltip();

    // An undo of the delete brings the entity back; the file still lacks it.
    MakeSavedEntity("chair", Room);
    Controller->Refresh();
    Controller->Update();
    EXPECT_EQ(FirstGhostTooltip(), "") << "the ghost would offer to restore a second copy";
}

TEST_F(HierarchyVcsControllerTests, ARestoreTakesTheGhostThatTheMenuWasOpenedOn)
{
    const std::string bench = "[entity id=\"bench\" parent=\"room\"]\nName.value = \"Bench\"\n";
    Vcs->BaseContent = std::string(kBase) + bench;
    ASSERT_TRUE(SaveAndShowGhosts(std::string(kSaved) + bench, 1));
    ASSERT_NE(FirstGhostTooltip().find("Entity: Chair"), std::string::npos) << FirstGhostTooltip();
    GameEngine::Editor::UndoRedoService undo;
    Panel->SetUndoRedoService(&undo);
    const MenuCatcher menus;
    EXPECT_TRUE(Controller->ShowContextMenu(MakeGhostTreeId(0), 0.0f, 0.0f));
    ASSERT_EQ(menus.Menus.size(), 1u);
    EXPECT_FALSE(IsAlive("chair"));

    // While the menu is open, the answer to a save arrives that removed the bench. Its ghost comes first.
    ASSERT_TRUE(SaveAndShowGhosts(std::string(kSaved), 2));
    ASSERT_NE(FirstGhostTooltip().find("Entity: Bench"), std::string::npos) << FirstGhostTooltip();
    menus.Menus.back().Invoke(menus.CommandOf("Restore Entity from Baseline"));
    EXPECT_TRUE(IsAlive("chair")) << "the ghost that the user clicked did not come back";
    EXPECT_FALSE(IsAlive("bench")) << "another entity came back";

    undo.Undo();
    EXPECT_FALSE(IsAlive("chair"));
    undo.Redo();
    Panel->SetUndoRedoService(nullptr);
    ASSERT_TRUE(IsAlive("chair"));
    EXPECT_TRUE(World.HasComponent<GameEngine::Components::HierarchyOrder>(FindAlive("chair")))
        << "the redo brings the entity back without its place";
}

// The committed place counts the rows of the file: the chair is the third one. The open scene has another count.
TEST_F(HierarchyVcsControllerTests, ARestoredEntityTakesTheRowOfItsCommittedPlace)
{
    const std::vector<EntityHandle> siblings = RestoreTheChair("20", {0, 30});
    EXPECT_EQ(siblings, (std::vector<EntityHandle>{Shelf, FindAlive("bench"), FindAlive("chair")}));
}

// Under an instance that lost its prefab the open scene keeps the places of the file. They count parts that are not
// there, so they stay as they are for the time when the prefab comes back.
TEST_F(HierarchyVcsControllerTests, ARestoredEntityUnderALostInstanceKeepsItsCommittedPlace)
{
    World.AddComponentImmediate(Room, GameEngine::Components::SceneLostPrefab{});
    const std::vector<EntityHandle> siblings = RestoreTheChair("20", {30, 50});
    EXPECT_EQ(siblings, (std::vector<EntityHandle>{FindAlive("chair"), Shelf, FindAlive("bench")}));
    EXPECT_EQ(PlaceOf(FindAlive("chair")), 20);
    EXPECT_EQ(PlaceOf(Shelf), 30);
}

// The objects behind the rows of another file have places from 1,000,000 on, in the file and in the open scene.
TEST_F(HierarchyVcsControllerTests, ARestoredEntityBehindAnotherFileKeepsItsCommittedPlace)
{
    const std::vector<EntityHandle> siblings = RestoreTheChair("1000010", {1000000, 1000020});
    EXPECT_EQ(siblings, (std::vector<EntityHandle>{Shelf, FindAlive("chair"), FindAlive("bench")}));
    EXPECT_EQ(PlaceOf(FindAlive("chair")), 1000010);
}

// With a part of the id, the entity would read as a new one and the ghost would stay.
TEST_F(HierarchyVcsControllerTests, ARestoredEntityHasTheWholeOfALongId)
{
    const std::string id(80, 'n');
    Vcs->BaseContent = std::string(kSaved) + "[entity id=\"" + id + "\" parent=\"room\"]\nName.value = \"Bench\"\n";
    ASSERT_TRUE(SaveAndShowGhosts(std::string(kSaved), 1));
    const MenuCatcher menus;
    EXPECT_TRUE(Controller->ShowContextMenu(MakeGhostTreeId(0), 0.0f, 0.0f));
    ASSERT_EQ(menus.Menus.size(), 1u);
    menus.Menus.back().Invoke(menus.CommandOf("Restore Entity from Baseline"));
    EXPECT_TRUE(IsAlive(id));
    Controller->Refresh();
    Controller->Update();
    EXPECT_EQ(FirstGhostTooltip(), "") << "the ghost of the restored entity is still there";
}

TEST_F(HierarchyVcsControllerTests, AnEntityThatIsNoLongerRemovedIsNotRestored)
{
    ASSERT_TRUE(TickUntilTheDiffIsLoaded());
    Controller->Refresh();
    Controller->Update();
    const MenuCatcher menus;
    EXPECT_TRUE(Controller->ShowContextMenu(MakeGhostTreeId(0), 0.0f, 0.0f));
    ASSERT_EQ(menus.Menus.size(), 1u);

    // Another base revision: the chair is new in the file, so the base has no values for it.
    Vcs->BaseContent = std::string(kSaved);
    ASSERT_TRUE(SaveAndShowGhosts(std::string(kSaved) + "[entity id=\"chair\" parent=\"room\"]\n", 0));
    menus.Menus.back().Invoke(menus.CommandOf("Restore Entity from Baseline"));
    EXPECT_FALSE(IsAlive("chair")) << "an entity without its values came back";
}

TEST_F(HierarchyVcsControllerTests, TheLockMenuOfAnUnchangedEntityOpensWithItsBaseValues)
{
    const MenuCatcher menus;
    // An unsaved edit, which the base values show.
    World.RemoveComponentImmediate<Parent>(Shelf);
    ASSERT_NO_FATAL_FAILURE(OpenTheLockMenuOfTheShelf([&menus]()
                                                      { EXPECT_TRUE(menus.Menus.empty()) << "a menu without the values"; }));
    ASSERT_EQ(menus.Menus.size(), 1u);
    EXPECT_NE(menus.CommandOf("Revert Entity to Baseline"), 0u);
    EXPECT_EQ(menus.Menus.back().X, 30);
    EXPECT_EQ(menus.Menus.back().Y, 40);
}

// The committed file names the component in full, because another component of the game had its short name then. A
// revert of another edit on the entity must not take it for a component that the user added.
TEST_F(HierarchyVcsControllerTests, ARevertKeepsAComponentWhoseNameInTheFileChanged)
{
    const auto health = GameEngine::ECS::Test::RelayoutComponent::OfAModule("VcsCombat::VcsHealth", {{"Value"}});
    const std::string committed = "[scene name=\"Room\" version=1]\n[entity id=\"lamp\"]\nName.value = \"Lamp\"\n"
                                  "VcsCombat::VcsHealth.Value = 80\n";
    Vcs->BaseContent = committed;
    WriteScene(committed);
    World.RemoveComponentImmediate<Parent>(Lamp);
    const auto setName = [this](std::string_view text)
    {
        Name name{};
        text.copy(name.value, sizeof(name.value) - 1);
        if (auto* present = World.GetComponentForWrite<Name>(Lamp))
            *present = name;
        else
            World.AddComponentImmediate(Lamp, name);
    };
    setName("Lamp");
    ASSERT_TRUE(health.Set(World, Lamp, {80.0f}));
    const MenuCatcher menus;
    ASSERT_NO_FATAL_FAILURE(OpenTheLockMenuOf(Lamp, "lamp", []() {}));
    ASSERT_EQ(menus.Menus.size(), 1u);
    EXPECT_EQ(menus.CommandOf("Revert Entity to Baseline"), 0u) << "a revert of an entity that nobody edited";

    setName("Edited");
    Controller->ShowLockContextMenu(EncodeHierarchyTreeId(Lamp), 0.0f, 0.0f);
    ASSERT_NE(menus.CommandOf("Revert Entity to Baseline"), 0u);
    menus.Menus.back().Invoke(menus.CommandOf("Revert Entity to Baseline"));
    ASSERT_NE(World.GetComponent<Name>(Lamp), nullptr);
    EXPECT_EQ(std::string_view(World.GetComponent<Name>(Lamp)->value), "Lamp");
    EXPECT_EQ(health.Get(World, Lamp), std::vector<float>{80.0f}) << "the revert removed the component";
}

// The file has no line for the place of the lamp, because the order of its sections tells it. A revert of another edit
// must not take the place for a component that the user added.
TEST_F(HierarchyVcsControllerTests, ARevertKeepsTheRowOfAnEntityWhosePlaceIsNotInTheFile)
{
    using GameEngine::Components::MakeName;
    const std::string committed = "[scene name=\"Room\" version=1]\n[entity id=\"lamp\"]\nName.value = \"Lamp\"\n";
    Vcs->BaseContent = committed;
    WriteScene(committed);
    World.RemoveComponentImmediate<Parent>(Lamp);
    World.AddComponentImmediate(Lamp, MakeName("Lamp"));
    World.AddComponentImmediate(Lamp, HierarchyOrder{10});
    const MenuCatcher menus;
    ASSERT_NO_FATAL_FAILURE(OpenTheLockMenuOf(Lamp, "lamp", []() {}));
    ASSERT_EQ(menus.Menus.size(), 1u);
    EXPECT_EQ(menus.CommandOf("Revert Entity to Baseline"), 0u) << "a revert of an entity that nobody edited";

    World.AddComponentImmediate(Lamp, MakeName("Edited"));
    Controller->ShowLockContextMenu(EncodeHierarchyTreeId(Lamp), 0.0f, 0.0f);
    ASSERT_NE(menus.CommandOf("Revert Entity to Baseline"), 0u);
    menus.Menus.back().Invoke(menus.CommandOf("Revert Entity to Baseline"));
    EXPECT_EQ(std::string_view(World.GetComponent<Name>(Lamp)->value), "Lamp");
    const auto* place = World.GetComponent<HierarchyOrder>(Lamp);
    ASSERT_NE(place, nullptr) << "the revert put the row last";
    EXPECT_EQ(place->order, 10);
}

TEST_F(HierarchyVcsControllerTests, AnotherMenuDropsALockMenuThatWaits)
{
    const MenuCatcher menus;
    ASSERT_NO_FATAL_FAILURE(OpenTheLockMenuOfTheShelf(
        [this]() { EXPECT_FALSE(Controller->ShowContextMenu(EncodeHierarchyTreeId(Lamp), 5.0f, 5.0f)); }));
    EXPECT_TRUE(menus.Menus.empty()) << "the lock menu opened over the Hierarchy's own menu";
}

TEST_F(HierarchyVcsControllerTests, AnotherSelectionDropsALockMenuThatWaits)
{
    const MenuCatcher menus;
    ASSERT_NO_FATAL_FAILURE(OpenTheLockMenuOfTheShelf([this]() { Panel->SelectEntity(Lamp); }));
    EXPECT_NE(Panel->GetSelectionAnchor(), 0u);
    EXPECT_TRUE(menus.Menus.empty()) << "the lock menu opened where the pointer was before";
}

TEST_F(HierarchyVcsControllerTests, OneFrameReadsABoundedNumberOfEntitiesForTheGhosts)
{
    // More than one frame reads, and fewer than two frames read.
    constexpr int kFillerEntities = 3000;
    for (int i = 0; i < kFillerEntities; ++i)
        MakeSavedEntity("filler_" + std::to_string(i));
    ASSERT_TRUE(TickUntilTheDiffIsLoaded());
    Controller->Refresh();
    EXPECT_EQ(FirstGhostTooltip(), "") << "the refresh read the whole scene";
    Controller->Update();
    EXPECT_EQ(FirstGhostTooltip(), "") << "one frame read the whole scene";
    Controller->Update();
    EXPECT_NE(FirstGhostTooltip(), "");
}

namespace
{
// "Revert Entity to Baseline" of the lamp, whose spline has its points in the spline service and not in its component.
class HierarchyVcsRevertTests : public HierarchyVcsControllerTests
{
protected:
    using Points = std::vector<float>;

    static constexpr std::string_view kTwoPoints = "Spline.pointCount = 2\nSpline.point0.position = (1, 0, 0)\n"
                                                   "Spline.point1.position = (2, 0, 0)\n";

    void SetUp() override
    {
        HierarchyVcsControllerTests::SetUp();
        m_StartsSplines = !SplineService::IsInitialized();
        if (m_StartsSplines)
            SplineService::Initialize();
        Panel->SetUndoRedoService(&Undo);
        Panel->SetChangeNotifications(&Notifications);
        SetName(Lamp);
        World.AddComponentImmediate(Lamp, Parent{Room});
    }

    void TearDown() override
    {
        Panel->SetUndoRedoService(nullptr);
        Panel->SetChangeNotifications(nullptr);
        HierarchyVcsControllerTests::TearDown();
        if (m_StartsSplines)
            SplineService::Shutdown();
    }

    static std::string SceneWithALamp(std::string_view parent, std::string_view lines)
    {
        return "[scene name=\"Room\" version=1]\n[entity id=\"room\"]\n[entity id=\"shelf\" parent=\"room\"]\n"
               "[entity id=\"lamp\" parent=\"" + std::string(parent) + "\"]\nName.value = \"Lamp\"\n" +
               std::string(lines);
    }

    void SetName(EntityHandle entity)
    {
        Name name{};
        std::string_view("Lamp").copy(name.value, sizeof(name.value) - 1);
        World.AddComponentImmediate(entity, name);
    }

    void GiveSpline(EntityHandle entity, const Points& points)
    {
        const auto spline = SplineService::Get().CreateSpline();
        for (const float x : points)
            SplineService::Get().GetSplineData(spline)->AddPoint({x, 0.0f, 0.0f});
        World.AddComponentImmediate(entity, SplineComponent{spline.Index(), spline.Generation(), 5.0f});
    }

    // The X of each point; none when the entity has no live spline.
    Points PointsOf(EntityHandle entity) const
    {
        Points points;
        const auto* spline = World.GetComponent<SplineComponent>(entity);
        if (!spline)
            return points;
        const GameEngine::SplineECS::SplineHandle handle{spline->SplineDataIndex, spline->SplineDataGeneration};
        if (const auto* data = SplineService::Get().GetSplineData(handle))
            for (const auto& point : data->Points)
                points.push_back(point.Position.x);
        return points;
    }

    // Commits `base`, saves `saved` and runs the menu entry on the lamp.
    void Revert(const std::string& base, const std::string& saved)
    {
        Vcs->BaseContent = base;
        WriteScene(saved);
        const MenuCatcher menus;
        ASSERT_NO_FATAL_FAILURE(OpenTheLockMenuOf(Lamp, "lamp", []() {}));
        ASSERT_NE(menus.CommandOf("Revert Entity to Baseline"), 0u);
        menus.Menus.back().Invoke(menus.CommandOf("Revert Entity to Baseline"));
    }

    GameEngine::Editor::EditorChangeNotifications Notifications;
    GameEngine::Editor::UndoRedoService Undo;
    bool m_StartsSplines = false;
};
} // namespace

TEST_F(HierarchyVcsRevertTests, AnUndoOfARevertGivesTheMovedPointBack)
{
    GiveSpline(Lamp, {1.0f, 9.0f});
    ASSERT_NO_FATAL_FAILURE(Revert(SceneWithALamp("room", kTwoPoints), SceneWithALamp("room", kTwoPoints)));
    ASSERT_EQ(PointsOf(Lamp), (Points{1.0f, 2.0f}));
    ASSERT_EQ(Undo.GetUndoCount(), 1u) << "the revert is no undo step";

    Undo.Undo();
    EXPECT_EQ(PointsOf(Lamp), (Points{1.0f, 9.0f}));
    Undo.Redo();
    EXPECT_EQ(PointsOf(Lamp), (Points{1.0f, 2.0f}));
}

TEST_F(HierarchyVcsRevertTests, AnUndoOfARevertGivesAnAddedSplineAndTheParentBack)
{
    GiveSpline(Lamp, {1.0f, 9.0f});
    World.AddComponentImmediate(Lamp, Parent{Shelf});
    ASSERT_NO_FATAL_FAILURE(Revert(SceneWithALamp("room", ""), SceneWithALamp("shelf", kTwoPoints)));
    ASSERT_FALSE(World.HasComponent<SplineComponent>(Lamp));
    ASSERT_EQ(World.GetComponent<Parent>(Lamp)->Entity, Room);

    int structureChanges = 0;
    const auto structure =
        Notifications.SubscribeWorldStructureChanged([&structureChanges](const auto&) { ++structureChanges; });
    Undo.Undo();
    Notifications.Unsubscribe(structure);
    EXPECT_EQ(structureChanges, 1) << "the Hierarchy does not hear that the parent changed";
    EXPECT_EQ(PointsOf(Lamp), (Points{1.0f, 9.0f}));
    EXPECT_EQ(World.GetComponent<Parent>(Lamp)->Entity, Shelf);
    EXPECT_EQ(Undo.GetUndoCount(), 0u) << "the revert is more than one step";
}

TEST_F(HierarchyVcsRevertTests, AnUndoOfTheRevertOfANewEntityBringsItsChildrenBack)
{
    const EntityHandle added = World.CreateEntity();
    SetName(added);
    const EntityHandle child = World.CreateEntity();
    World.AddComponentImmediate(child, Parent{added});
    GiveSpline(child, {4.0f, 5.0f});
    const std::string scene = SceneWithALamp("room", "");
    Vcs->BaseContent = scene;
    WriteScene(scene);
    const MenuCatcher menus;
    Controller->SetContext(&Context);
    ASSERT_TRUE(TickUntilTheDiffIsLoaded());
    Controller->ShowLockContextMenu(EncodeHierarchyTreeId(added), 0.0f, 0.0f);
    ASSERT_NE(menus.CommandOf("Revert Entity to Baseline"), 0u);
    menus.Menus.back().Invoke(menus.CommandOf("Revert Entity to Baseline"));
    ASSERT_FALSE(World.IsValid(added) || World.IsValid(child));

    Undo.Undo();
    ASSERT_TRUE(World.IsValid(added) && World.IsValid(child));
    EXPECT_EQ(World.GetComponent<Parent>(child)->Entity, added);
    EXPECT_EQ(PointsOf(child), (Points{4.0f, 5.0f}));
}

TEST_F(HierarchyVcsRevertTests, ARevertThatCannotBeWrittenChangesNothing)
{
    GiveSpline(Lamp, {1.0f, 9.0f});
    World.DestroyEntitiesImmediate(std::vector<EntityHandle>{Shelf});
    ASSERT_NO_FATAL_FAILURE(Revert(SceneWithALamp("shelf", kTwoPoints), SceneWithALamp("room", kTwoPoints)));
    EXPECT_EQ(PointsOf(Lamp), (Points{1.0f, 9.0f})) << "the parent is gone, and the points went to the baseline";
    EXPECT_EQ(World.GetComponent<Parent>(Lamp)->Entity, Room);
    EXPECT_EQ(Undo.GetUndoCount(), 0u);
}

// The shelf was moved below the lamp, and the committed version has the lamp below the shelf.
TEST_F(HierarchyVcsRevertTests, ARevertThatPutsTwoObjectsBelowEachOtherIsRefused)
{
    GiveSpline(Lamp, {1.0f, 9.0f});
    World.AddComponentImmediate(Shelf, Parent{Lamp});
    const std::string saved = "[scene name=\"Room\" version=1]\n[entity id=\"room\"]\n"
                              "[entity id=\"lamp\" parent=\"room\"]\nName.value = \"Lamp\"\n" +
                              std::string(kTwoPoints) + "[entity id=\"shelf\" parent=\"lamp\"]\n";
    ASSERT_NO_FATAL_FAILURE(Revert(SceneWithALamp("shelf", kTwoPoints), saved));
    EXPECT_EQ(World.GetComponent<Parent>(Lamp)->Entity, Room) << "the lamp and the shelf are below each other";
    EXPECT_EQ(World.GetComponent<Parent>(Shelf)->Entity, Lamp);
    EXPECT_EQ(PointsOf(Lamp), (Points{1.0f, 9.0f}));
    EXPECT_EQ(Undo.GetUndoCount(), 0u);
}

// The committed sculpt would take the place of the strokes in memory, and an undo reads only the saved ones.
TEST_F(HierarchyVcsRevertTests, ARevertOfTheSculptOfAPlanetWithUnsavedStrokesIsRefused)
{
    using GameEngine::TerrainECS::TerrainService;
    const bool startsTerrain = !TerrainService::IsInitialized();
    if (startsTerrain)
        TerrainService::Initialize();
    GameEngine::Components::Terrain planet{};
    planet.Domain = GameEngine::Components::TerrainDomain::Spherical;
    World.AddComponentImmediate(Lamp, planet);
    TerrainService::Get().ApplyPlanetSculptDab(
        Lamp, 256u, GameEngine::TerrainECS::PlanetSculptDab({0.2f, 1.0f, 0.1f}, 0.05f, 2.0f));

    const GameEngine::Editor::ScenePropertyDiff layer{"Terrain.heightLayer", "0", "\"Own.gepage\"",
                                                      GameEngine::Editor::SceneDiffState::Modified};
    std::string error;
    EXPECT_FALSE(GameEngine::Editor::RevertPropertyToBaseline(World, Lamp, layer, &Undo, nullptr, error));
    EXPECT_NE(error.find("strokes that are not saved"), std::string::npos) << error;
    GameEngine::Editor::SceneObjectDiff object;
    object.State = GameEngine::Editor::SceneDiffState::Modified;
    object.Properties = {layer};
    error.clear();
    EXPECT_FALSE(GameEngine::Editor::RevertEntityToBaseline(World, Lamp, object, &Undo, nullptr, error));
    EXPECT_NE(error.find("strokes that are not saved"), std::string::npos) << error;
    EXPECT_EQ(Undo.GetUndoCount(), 0u);

    // The last commit has no height layer: the revert leaves that line, and the strokes with it.
    object.Properties = {{"Terrain.domain", "1", "1", GameEngine::Editor::SceneDiffState::Unchanged},
                         {"Terrain.heightLayer", "", "\"Own.gepage\"", GameEngine::Editor::SceneDiffState::Added}};
    error.clear();
    EXPECT_TRUE(GameEngine::Editor::RevertEntityToBaseline(World, Lamp, object, &Undo, nullptr, error)) << error;
    EXPECT_TRUE(TerrainService::Get().PlanetHeightLayerNeedsSave(Lamp, GameEngine::GUID::Null()));
    if (startsTerrain)
        TerrainService::Shutdown();
}

// The committed version has a link. The revert of the user's edit gives the lamp the shelf that the id names, or keeps the
// id that names no object, as an open of the committed file does. The revert of the whole lamp is the same.
TEST_F(HierarchyVcsRevertTests, ARevertOfALinkFindsItsObjectOrKeepsItsText)
{
    using GameEngine::Components::NavigationAgent;
    using GameEngine::Editor::SceneDiffState;
    const auto agent = GameEngine::ECS::GetComponentTypeId<NavigationAgent>();
    const auto keptText = [this]
    {
        const auto* lines = World.GetUnresolvedComponents().FieldsFor(Lamp);
        return lines ? lines->front().Component + "." + lines->front().Field + " = " + lines->front().RawText : "";
    };
    const auto revertProperty = [this](const GameEngine::Editor::ScenePropertyDiff& link, std::string& error)
    { return GameEngine::Editor::RevertPropertyToBaseline(World, Lamp, link, &Undo, nullptr, error); };
    const auto revertEntity = [this](const GameEngine::Editor::ScenePropertyDiff& link, std::string& error)
    {
        GameEngine::Editor::SceneObjectDiff object;
        object.State = SceneDiffState::Modified;
        object.Properties = {link};
        return GameEngine::Editor::RevertEntityToBaseline(World, Lamp, object, &Undo, nullptr, error);
    };
    using Revert = std::function<bool(const GameEngine::Editor::ScenePropertyDiff&, std::string&)>;
    for (const Revert& revert : {Revert(revertProperty), Revert(revertEntity)})
    {
        World.AddComponentImmediate(Lamp, NavigationAgent{.Surface = Room});
        std::string error;
        ASSERT_TRUE(revert({"NavigationAgent.Surface", "\"shelf\"", "\"room\"", SceneDiffState::Modified}, error))
            << error;
        EXPECT_EQ(World.GetComponent<NavigationAgent>(Lamp)->Surface, Shelf);
        EXPECT_EQ(keptText(), "");

        ASSERT_TRUE(revert({"NavigationAgent.Surface", "\"gone\"", "\"shelf\"", SceneDiffState::Modified}, error))
            << error;
        EXPECT_FALSE(World.GetComponent<NavigationAgent>(Lamp)->Surface.IsValid());
        EXPECT_EQ(keptText(), "NavigationAgent.Surface = \"gone\"");
        Undo.Undo();
        EXPECT_EQ(World.GetComponent<NavigationAgent>(Lamp)->Surface, Shelf);
        EXPECT_EQ(keptText(), "");
        Undo.Undo();
        World.RemoveComponentByTypeIdImmediate(Lamp, agent);
    }
}

// The function behind "Revert Property to Baseline" of the Inspector.
TEST_F(HierarchyVcsRevertTests, AnUndoOfThePropertyRevertGivesTheValueOfTheSplineBack)
{
    GiveSpline(Lamp, {1.0f, 9.0f});
    const GameEngine::Editor::ScenePropertyDiff point{"Spline.point1.position", "(2, 0, 0)", "(9, 0, 0)",
                                                      GameEngine::Editor::SceneDiffState::Modified};
    std::string error;
    ASSERT_TRUE(GameEngine::Editor::RevertPropertyToBaseline(World, Lamp, point, &Undo, nullptr, error)) << error;
    ASSERT_EQ(PointsOf(Lamp), (Points{1.0f, 2.0f}));
    Undo.Undo();
    EXPECT_EQ(PointsOf(Lamp), (Points{1.0f, 9.0f}));

    const GameEngine::Editor::ScenePropertyDiff unknown{"Spline.noSuchField", "1", "2",
                                                        GameEngine::Editor::SceneDiffState::Modified};
    EXPECT_FALSE(GameEngine::Editor::RevertPropertyToBaseline(World, Lamp, unknown, &Undo, nullptr, error));
    EXPECT_FALSE(error.empty());
}
