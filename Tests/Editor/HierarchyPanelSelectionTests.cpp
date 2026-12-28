#include "Panels/HierarchyPanel.h"

#include "UIElementSearch.h"

#include "Editor/DragDropPayloads.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityCommands.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityDecode.h"
#include "Editor/Hierarchy/HierarchyOrdering.h"
#include "Editor/Registries/EditorPluginRegistry.h"
#include "EditorContext.h"
#include "Inspectors/EditWindows/EditWindowScope.h"
#include "Scene/SceneDocumentManager.h"
#include "SceneView/EditorSceneViewDropWiring.h"
#include "SceneView/SceneViewport/SceneViewportBinding.h"
#include "SceneView/SceneViewport/SceneViewportEdits.h"
#include "UndoRedo/UndoRedoService.h"

#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/SceneEntityTag.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Input/KeyCodes.h"
#include "UI/Controls/TreeView.h"
#include "UI/Interaction/DropTarget.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace
{
using GameEngine::ApplicationConfig;
using GameEngine::EngineCore;
using GameEngine::HierarchyPanel;
using GameEngine::TreeView;
using GameEngine::UIElement;
using GameEngine::UIEvent;
using GameEngine::UIManager;
using GameEngine::Components::Parent;
using GameEngine::Components::SceneEntityTag;
using GameEngine::Components::Transform;
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;
using GameEngine::Editor::EditWindowScope;
using GameEngine::Editor::EncodeHierarchyTreeId;
using GameEngine::Editor::HierarchyCommandContext;
using GameEngine::Editor::SceneHierarchyUiFromFile;
using GameEngine::Editor::UndoRedoService;
using GameEngine::Scene::SceneHierarchyUi;
using GameEngine::UI::Interaction::ItemId;

EntityHandle MakeTaggedEntity(World& world, const char* nameText, const char* tagText, EntityHandle parent = {})
{
    const EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Transform{});

    world.AddComponentImmediate(entity, GameEngine::Components::MakeName(nameText));

    world.AddComponentImmediate(entity, GameEngine::Components::MakeSceneEntityTag(tagText));

    if (parent.IsValid())
        world.AddComponentImmediate(entity, Parent{parent});
    return entity;
}

void ArmPendingHierarchyUi(HierarchyPanel& panel, std::optional<SceneHierarchyUiFromFile>& pending,
                           int* consumeCount = nullptr)
{
    panel.SetPendingHierarchyUiProvider([&pending, consumeCount]() -> std::optional<SceneHierarchyUiFromFile>
                                        {
                                            if (consumeCount)
                                                ++(*consumeCount);
                                            auto result = std::move(pending);
                                            pending.reset();
                                            return result;
                                        });
}

class HierarchyPanelSelectionTests : public ::testing::Test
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
        Manager.SetRoot(std::make_unique<UIElement>());
        auto panel = std::make_unique<HierarchyPanel>();
        Panel = panel.get();
        Manager.GetRootElement()->AddChild(std::move(panel));
        Panel->SetWorld(&WorldInstance);
        Panel->SetUndoRedoService(&Undo);
        Undo.SetBeforeMutation([this]() { ++BeforeMutationCalls; });
        Panel->SetOnSelectEntity([this](EntityHandle entity) { OnSelectEntityCalls.push_back(entity); });
        Manager.DrainDeferredActionsOnce();
        Tree = EditorTesting::FindFirst<TreeView>(*Panel);
        ASSERT_NE(Tree, nullptr);
        OnSelectEntityCalls.clear();
        BeforeMutationCalls = 0;
    }

    void TearDown() override
    {
        Manager.DrainDeferredActionsOnce();
    }

    World WorldInstance;
    UndoRedoService Undo;
    UIManager Manager{nullptr};
    HierarchyPanel* Panel = nullptr;
    TreeView* Tree = nullptr;
    int BeforeMutationCalls = 0;
    std::vector<EntityHandle> OnSelectEntityCalls;
};

// Picking an entity while a newly opened scene still resolves keeps that selection and its
// expanded ancestors when the deferred scene commit restores hierarchy UI with an empty selection.
TEST_F(HierarchyPanelSelectionTests, SceneViewPickSurvivesDeferredSceneCommitWithEmptySavedSelection)
{
    const EntityHandle outgoing = MakeTaggedEntity(WorldInstance, "Outgoing", "outgoing-tag");
    Panel->Refresh(false);
    Panel->SyncSelectionWithSceneViewPick(outgoing);
    OnSelectEntityCalls.clear();
    BeforeMutationCalls = 0;

    // Simulate OpenSceneFromFile: World::Clear bumps reset generation and arms pending UI.
    WorldInstance.Clear();
    const EntityHandle pickedParent = MakeTaggedEntity(WorldInstance, "PickedParent", "picked-parent-tag");
    const EntityHandle pickedChild =
        MakeTaggedEntity(WorldInstance, "PickedChild", "picked-child-tag", pickedParent);
    const EntityHandle savedExpanded = MakeTaggedEntity(WorldInstance, "SavedExpanded", "saved-expanded-tag");
    (void)MakeTaggedEntity(WorldInstance, "SavedExpandedChild", "saved-expanded-child-tag", savedExpanded);

    std::optional<SceneHierarchyUiFromFile> pending{SceneHierarchyUiFromFile{SceneHierarchyUi{
        {"saved-expanded-tag"},
        {},
    }}};
    ArmPendingHierarchyUi(*Panel, pending);

    // User picks an entity in the newly opened scene before the deferred commit runs.
    Panel->SyncSelectionWithSceneViewPick(pickedChild);
    EXPECT_EQ(BeforeMutationCalls, 0);
    OnSelectEntityCalls.clear();

    // Deferred scene commit restores hierarchy UI.
    Panel->Refresh(true);

    const auto expectedId = static_cast<ItemId>(EncodeHierarchyTreeId(pickedChild));
    EXPECT_EQ(Panel->GetSelectionItemIds(), (std::vector<ItemId>{expectedId}));
    EXPECT_EQ(Panel->GetSelectionAnchor(), expectedId);
    EXPECT_TRUE(OnSelectEntityCalls.empty());
    EXPECT_TRUE(Tree->IsExpanded(EncodeHierarchyTreeId(savedExpanded)));
    EXPECT_TRUE(Tree->IsExpanded(EncodeHierarchyTreeId(pickedParent)));
}

// Picking an entity after a world reset is not overwritten by a different saved selection from the scene file.
TEST_F(HierarchyPanelSelectionTests, SceneViewPickSurvivesDeferredSceneCommitWithDifferentSavedSelection)
{
    WorldInstance.Clear();
    const EntityHandle picked = MakeTaggedEntity(WorldInstance, "Picked", "picked-tag");
    (void)MakeTaggedEntity(WorldInstance, "Saved", "saved-tag");

    std::optional<SceneHierarchyUiFromFile> pending{SceneHierarchyUiFromFile{SceneHierarchyUi{
        {},
        {"saved-tag"},
    }}};
    ArmPendingHierarchyUi(*Panel, pending);

    Panel->SyncSelectionWithSceneViewPick(picked);
    EXPECT_EQ(BeforeMutationCalls, 0);
    OnSelectEntityCalls.clear();

    Panel->Refresh(true);

    const auto expectedId = static_cast<ItemId>(EncodeHierarchyTreeId(picked));
    EXPECT_EQ(Panel->GetSelectionItemIds(), (std::vector<ItemId>{expectedId}));
    EXPECT_TRUE(OnSelectEntityCalls.empty());
}

// A Scene View drop after a world reset is not overwritten by a different saved selection from the scene file.
TEST_F(HierarchyPanelSelectionTests, SceneViewDropSurvivesDeferredSceneCommitWithDifferentSavedSelection)
{
    WorldInstance.Clear();
    (void)MakeTaggedEntity(WorldInstance, "Saved", "saved-tag");

    std::optional<SceneHierarchyUiFromFile> pending{SceneHierarchyUiFromFile{SceneHierarchyUi{
        {},
        {"saved-tag"},
    }}};
    ArmPendingHierarchyUi(*Panel, pending);

    const EntityHandle dropped = MakeTaggedEntity(WorldInstance, "Crate", "crate-tag");
    GameEngine::SceneViewportEdits edits(WorldInstance, GameEngine::SceneViewportBinding{nullptr, &Undo, nullptr, {}});
    GameEngine::Editor::CompleteSceneViewAssetDrop(*Panel, edits, {dropped}, {});

    Panel->Refresh(true);

    const auto expectedId = static_cast<ItemId>(EncodeHierarchyTreeId(dropped));
    EXPECT_EQ(Panel->GetSelectionItemIds(), (std::vector<ItemId>{expectedId}));
}

// Direct keyboard selection in the Hierarchy tree after a world reset survives the deferred scene commit.
TEST_F(HierarchyPanelSelectionTests, DirectTreeSelectionSurvivesDeferredSceneCommit)
{
    WorldInstance.Clear();
    const EntityHandle first = MakeTaggedEntity(WorldInstance, "First", "first-tag");
    (void)MakeTaggedEntity(WorldInstance, "Second", "second-tag");

    std::optional<SceneHierarchyUiFromFile> pending{SceneHierarchyUiFromFile{SceneHierarchyUi{
        {},
        {"second-tag"},
    }}};
    ArmPendingHierarchyUi(*Panel, pending);

    // Rebuild rows without consuming pending UI, then select the first row via direct tree input.
    Panel->Refresh(false);
    Tree->ScrollToItem(EncodeHierarchyTreeId(first));
    Manager.FocusElement(Tree);
    OnSelectEntityCalls.clear();
    BeforeMutationCalls = 0;

    UIEvent keyDown{};
    keyDown.Id = GameEngine::kEventKeyDown;
    keyDown.Key = GameEngine::Input::kKeyCode_Home;
    keyDown.Target = Tree;
    keyDown.CurrentTarget = Tree;
    Tree->DispatchEvent(keyDown);

    const auto expectedId = static_cast<ItemId>(EncodeHierarchyTreeId(first));
    ASSERT_EQ(Panel->GetSelectionItemIds(), (std::vector<ItemId>{expectedId}));
    EXPECT_EQ(BeforeMutationCalls, 0);
    OnSelectEntityCalls.clear();

    Panel->Refresh(true);

    EXPECT_EQ(Panel->GetSelectionItemIds(), (std::vector<ItemId>{expectedId}));
    EXPECT_TRUE(OnSelectEntityCalls.empty());
}

// A plugin command, as Create Prefab is one, that keeps the scope for its windows.
class WindowCommandPlugin final : public GameEngine::Editor::IEditorPlugin
{
public:
    const GameEngine::Plugins::PluginDescriptor& GetDescriptor() const override { return m_Descriptor; }
    std::uint32_t HierarchyCommandForKey(int key, int) const override
    {
        return key == GameEngine::Input::kKeyCode_P ? kCommand : 0;
    }
    bool HandleHierarchyCommand(std::uint32_t command, const HierarchyCommandContext& context) override
    {
        if (command == kCommand)
            EditWindows = context.EditWindows;
        return command == kCommand;
    }

    std::function<EditWindowScope*()> EditWindows;

private:
    static constexpr std::uint32_t kCommand = 0x5101u;
    GameEngine::Plugins::PluginDescriptor m_Descriptor{"tests.window-command", "Window Command", "1.0.0", true};
};

TEST_F(HierarchyPanelSelectionTests, AWindowOfAPluginCommandClosesWhenAnotherSceneOpens)
{
    static WindowCommandPlugin plugin; // the registry keeps it until the program ends
    GameEngine::Editor::EditorPluginRegistry::Get().RegisterPlugin(plugin);
    const EntityHandle crate = MakeTaggedEntity(WorldInstance, "Crate", "crate-tag");
    Panel->Refresh(false);
    Panel->SyncSelectionWithSceneViewPick(crate);
    UIEvent keyDown{};
    keyDown.Id = GameEngine::kEventKeyDown;
    keyDown.Key = GameEngine::Input::kKeyCode_P;
    keyDown.Target = Tree;
    keyDown.CurrentTarget = Tree;
    Tree->DispatchEvent(keyDown);
    const auto editWindows = std::exchange(plugin.EditWindows, nullptr);
    ASSERT_TRUE(editWindows) << "the panel gives no scope";
    EditWindowScope* scope = editWindows();
    ASSERT_NE(scope, nullptr);
    bool isWindowOpen = true;
    scope->AddCloseAction([&isWindowOpen] { isWindowOpen = false; });

    Panel->Update();
    EXPECT_TRUE(isWindowOpen) << "control: the window stays over its own scene";
    WorldInstance.Clear();
    Panel->Update();
    EXPECT_FALSE(isWindowOpen);
}

// Without an explicit selection after a world clear, the scene commit clears an outgoing selection
// or applies the selection saved in the scene file.
TEST_F(HierarchyPanelSelectionTests, WithoutExplicitSelectionRefreshClearsOutgoingOrRestoresSavedSelection)
{
    const EntityHandle outgoing = MakeTaggedEntity(WorldInstance, "Outgoing", "outgoing-tag");
    Panel->Refresh(false);
    Panel->SyncSelectionWithSceneViewPick(outgoing);
    OnSelectEntityCalls.clear();

    // Case 1: scene file has no saved selection — outgoing selection is cleared and notified.
    WorldInstance.Clear();
    (void)MakeTaggedEntity(WorldInstance, "Incoming", "incoming-tag");
    std::optional<SceneHierarchyUiFromFile> emptyPending{SceneHierarchyUiFromFile{SceneHierarchyUi{{}, {}}}};
    ArmPendingHierarchyUi(*Panel, emptyPending);

    Panel->Refresh(true);

    EXPECT_TRUE(Panel->GetSelectionItemIds().empty());
    ASSERT_FALSE(OnSelectEntityCalls.empty());
    EXPECT_FALSE(OnSelectEntityCalls.back().IsValid());

    // Case 2: scene file saves a selection — restored when nothing was explicitly picked yet.
    const EntityHandle incomingA = MakeTaggedEntity(WorldInstance, "IncomingA", "incoming-a-tag");
    Panel->Refresh(false);
    Panel->SyncSelectionWithSceneViewPick(incomingA);

    WorldInstance.Clear();
    (void)MakeTaggedEntity(WorldInstance, "Other", "other-tag");
    const EntityHandle savedTarget = MakeTaggedEntity(WorldInstance, "SavedTarget", "saved-target-tag");
    std::optional<SceneHierarchyUiFromFile> savedPending{SceneHierarchyUiFromFile{SceneHierarchyUi{
        {},
        {"saved-target-tag"},
    }}};
    ArmPendingHierarchyUi(*Panel, savedPending);

    Panel->Refresh(true);

    const auto savedId = static_cast<ItemId>(EncodeHierarchyTreeId(savedTarget));
    EXPECT_EQ(Panel->GetSelectionItemIds(), (std::vector<ItemId>{savedId}));
}

// Swapping worlds while an entity is selected clears the old selection without claiming the new world.
TEST_F(HierarchyPanelSelectionTests, SetWorldClearingSelectionDoesNotSuppressSavedSelectionRestore)
{
    const EntityHandle outgoing = MakeTaggedEntity(WorldInstance, "Outgoing", "outgoing-tag");
    Panel->Refresh(false);
    Panel->SyncSelectionWithSceneViewPick(outgoing);

    World nextWorld;
    const EntityHandle savedTarget = MakeTaggedEntity(nextWorld, "SavedTarget", "saved-target-tag");
    Panel->SetWorld(&nextWorld);
    Manager.DrainDeferredActionsOnce();

    std::optional<SceneHierarchyUiFromFile> savedPending{SceneHierarchyUiFromFile{SceneHierarchyUi{
        {},
        {"saved-target-tag"},
    }}};
    ArmPendingHierarchyUi(*Panel, savedPending);

    Panel->Refresh(true);

    const auto savedId = static_cast<ItemId>(EncodeHierarchyTreeId(savedTarget));
    EXPECT_EQ(Panel->GetSelectionItemIds(), (std::vector<ItemId>{savedId}));

    Panel->SetWorld(&WorldInstance);
    Manager.DrainDeferredActionsOnce();
}

// Update() after a world reset consumes pending hierarchy UI on the first frame even before a
// deferred scene build fires WorldStructureChanged(Commit).
TEST_F(HierarchyPanelSelectionTests, UpdateAfterWorldResetConsumesPendingHierarchyUiOnFirstFrame)
{
    WorldInstance.Clear();
    const EntityHandle group = MakeTaggedEntity(WorldInstance, "Group", "group-tag");
    const EntityHandle member = MakeTaggedEntity(WorldInstance, "Member", "member-tag", group);

    int consumeCount = 0;
    std::optional<SceneHierarchyUiFromFile> pending{SceneHierarchyUiFromFile{SceneHierarchyUi{
        {"group-tag"},
        {"member-tag"},
    }}};
    ArmPendingHierarchyUi(*Panel, pending, &consumeCount);

    Panel->Update();

    EXPECT_EQ(consumeCount, 1);
    EXPECT_TRUE(Tree->IsExpanded(EncodeHierarchyTreeId(group)));
    const auto memberId = static_cast<ItemId>(EncodeHierarchyTreeId(member));
    EXPECT_EQ(Panel->GetSelectionItemIds(), (std::vector<ItemId>{memberId}));
}

// SelectEntity immediately after a world clear finds the entity in the new world and keeps it
// selected when the next Update() consumes pending hierarchy UI.
TEST_F(HierarchyPanelSelectionTests, SelectEntityImmediatelyAfterWorldResetFindsRowAndSurvivesUpdate)
{
    WorldInstance.Clear();
    const EntityHandle target = MakeTaggedEntity(WorldInstance, "Target", "target-tag");
    (void)MakeTaggedEntity(WorldInstance, "Other", "other-tag");

    std::optional<SceneHierarchyUiFromFile> pending{SceneHierarchyUiFromFile{SceneHierarchyUi{
        {},
        {"other-tag"},
    }}};
    ArmPendingHierarchyUi(*Panel, pending);

    Panel->SelectEntity(target);
    const auto targetId = static_cast<ItemId>(EncodeHierarchyTreeId(target));
    ASSERT_EQ(Panel->GetSelectionItemIds(), (std::vector<ItemId>{targetId}));
    EXPECT_EQ(BeforeMutationCalls, 0);
    OnSelectEntityCalls.clear();

    Panel->Update();

    EXPECT_EQ(Panel->GetSelectionItemIds(), (std::vector<ItemId>{targetId}));
    EXPECT_TRUE(OnSelectEntityCalls.empty());
}

// Walks the commands of the Create menu, so an item that comes later is in the walk. "Create Empty Parent" is not: it
// puts its entity in the place of the selected ones.
TEST_F(HierarchyPanelSelectionTests, EachItemOfTheCreateMenuMakesTheLastRow)
{
    using GameEngine::Components::HierarchyOrder;
    using GameEngine::Editor::ChildrenInHierarchyOrder;
    constexpr std::uint32_t kFirstCreateCommand = 0x4101;
    constexpr std::uint32_t kCreateEmptyParentCommand = 0x4102;
    constexpr std::uint32_t kNewSceneCommand = 0x4150; // the first one after the Create commands
    const EntityHandle placed = MakeTaggedEntity(WorldInstance, "Placed", "placed-tag");
    WorldInstance.AddComponentImmediate(placed, HierarchyOrder{30});

    std::size_t made = 0;
    for (std::uint32_t command = kFirstCreateCommand; command < kNewSceneCommand; ++command)
    {
        if (command == kCreateEmptyParentCommand)
            continue;
        const EntityHandle older = WorldInstance.CreateEntity(); // no component, as an object of a script can be
        GameEngine::Editor::GivePlacesToNewRows(WorldInstance);  // as the editor does in each frame
        std::vector<EntityHandle> rows = ChildrenInHierarchyOrder(WorldInstance, {});
        ASSERT_EQ(rows.back(), older);
        (void)Panel->HandleCommand(command);
        const std::vector<EntityHandle> after = ChildrenInHierarchyOrder(WorldInstance, {});
        if (after.size() == rows.size())
        {
            WorldInstance.DestroyEntityImmediate(older);
            continue; // no command, or one whose maker is a stub in this suite
        }
        ++made;
        rows.push_back(after.back());
        EXPECT_EQ(after, rows) << "command " << command;
        EXPECT_TRUE(WorldInstance.HasComponent<HierarchyOrder>(after.back())) << "command " << command;
    }
    EXPECT_GE(made, 17u) << "the walk did not reach the menu";
}

// The editor wires both selection listeners to the Scene View and the Inspector.
class HierarchyPanelDropSelectionTests : public HierarchyPanelSelectionTests
{
protected:
    void SetUp() override
    {
        HierarchyPanelSelectionTests::SetUp();
        Panel->SetOnSelectEntities([this](const std::vector<EntityHandle>& entities)
                                   { OnSelectEntitiesCalls.push_back(entities); });
        Duck = MakeTaggedEntity(WorldInstance, "Duck", "duck-tag");
        Panel->Refresh(false);
        Panel->SyncSelectionWithSceneViewPick(Duck);
        OnSelectEntityCalls.clear();
    }

    void TearDown() override
    {
        if (Context.Assets)
            Panel->SetContext(nullptr);
        HierarchyPanelSelectionTests::TearDown();
    }

    // Drops one new root on the Scene View with Duck selected.
    EntityHandle DropOneRoot()
    {
        const GameEngine::SceneViewportEdits::DropSelection before{Panel->GetSelectionItemIds(),
                                                                   Panel->GetSelectionAnchor()};
        const EntityHandle dropped = MakeTaggedEntity(WorldInstance, "Crate", "crate-tag");
        GameEngine::SceneViewportEdits edits(WorldInstance, GameEngine::SceneViewportBinding{nullptr, &Undo, nullptr, {}});
        GameEngine::Editor::CompleteSceneViewAssetDrop(*Panel, edits, {dropped}, before);
        return dropped;
    }

    // Drops one prefab on the Hierarchy with Duck selected; the leaf stub places an empty root.
    EntityHandle DropOnePrefabOnTheHierarchy()
    {
        Context.Assets = EngineCore::GetInstance().TryGetAssetManager();
        if (!Context.Assets)
            return {};
        Panel->SetContext(&Context);
        GameEngine::UI::Interaction::DropRequest request{};
        request.payload = GameEngine::UI::Interaction::DragPayload::Create(
            GameEngine::Editor::AssetPathsDragPayload{{"Crate.prefab"}, {}, false});
        Panel->PerformDrop(request);
        return OnSelectEntityCalls.empty() ? EntityHandle{} : OnSelectEntityCalls.back();
    }

    EntityHandle Duck;
    std::vector<std::vector<EntityHandle>> OnSelectEntitiesCalls;
    GameEngine::EditorContext Context;
};

TEST_F(HierarchyPanelDropSelectionTests, ADropSelectsItsRootForTheSceneViewAndTheInspectorOnce)
{
    const EntityHandle dropped = DropOneRoot();

    EXPECT_EQ(Panel->GetSelectionItemIds(), (std::vector<ItemId>{static_cast<ItemId>(EncodeHierarchyTreeId(dropped))}));
    EXPECT_EQ(OnSelectEntityCalls, (std::vector<EntityHandle>{dropped}));
    EXPECT_EQ(OnSelectEntitiesCalls, (std::vector<std::vector<EntityHandle>>{{dropped}}));
}

TEST_F(HierarchyPanelDropSelectionTests, UndoAndRedoOfADropGiveTheSelectionToTheSceneViewAndTheInspector)
{
    const EntityHandle dropped = DropOneRoot();
    OnSelectEntityCalls.clear();
    OnSelectEntitiesCalls.clear();

    Undo.Undo();
    EXPECT_FALSE(WorldInstance.IsValid(dropped));
    EXPECT_EQ(OnSelectEntityCalls, (std::vector<EntityHandle>{Duck}));
    EXPECT_EQ(OnSelectEntitiesCalls, (std::vector<std::vector<EntityHandle>>{{Duck}}));

    OnSelectEntityCalls.clear();
    OnSelectEntitiesCalls.clear();
    Undo.Redo();
    EXPECT_EQ(OnSelectEntityCalls, (std::vector<EntityHandle>{dropped}));
    EXPECT_EQ(OnSelectEntitiesCalls, (std::vector<std::vector<EntityHandle>>{{dropped}}));
}

TEST_F(HierarchyPanelDropSelectionTests, UndoAndRedoOfAHierarchyDropGiveTheSelectionToTheSceneViewAndTheInspector)
{
    const EntityHandle dropped = DropOnePrefabOnTheHierarchy();
    ASSERT_TRUE(WorldInstance.IsValid(dropped));
    OnSelectEntityCalls.clear();
    OnSelectEntitiesCalls.clear();

    Undo.Undo();
    EXPECT_FALSE(WorldInstance.IsValid(dropped));
    EXPECT_EQ(OnSelectEntityCalls, (std::vector<EntityHandle>{Duck}));
    EXPECT_EQ(OnSelectEntitiesCalls, (std::vector<std::vector<EntityHandle>>{{Duck}}));

    OnSelectEntityCalls.clear();
    OnSelectEntitiesCalls.clear();
    Undo.Redo();
    EXPECT_EQ(OnSelectEntityCalls, (std::vector<EntityHandle>{dropped}));
    EXPECT_EQ(OnSelectEntitiesCalls, (std::vector<std::vector<EntityHandle>>{{dropped}}));
}

// A listener that gets only the anchor would shrink the restored multi-selection to one entity.
TEST_F(HierarchyPanelDropSelectionTests, UndoOfADeleteGivesTheWholeRestoredSelectionToTheSceneViewAndTheInspector)
{
    const EntityHandle crate = MakeTaggedEntity(WorldInstance, "Crate", "crate-tag");
    Panel->Refresh(false);
    Panel->SelectEntities({Duck, crate});
    ASSERT_TRUE(Panel->HandleCommand(GameEngine::Editor::kHierarchyCmdDelete));
    ASSERT_FALSE(WorldInstance.IsValid(Duck));
    EXPECT_EQ(OnSelectEntityCalls, (std::vector<EntityHandle>{EntityHandle{}}));
    EXPECT_TRUE(OnSelectEntitiesCalls.empty());
    const std::size_t undoCount = Undo.GetUndoCount();
    OnSelectEntityCalls.clear();
    OnSelectEntitiesCalls.clear();

    Undo.Undo();

    ASSERT_TRUE(WorldInstance.IsValid(Duck));
    EXPECT_TRUE(OnSelectEntityCalls.empty());
    EXPECT_EQ(OnSelectEntitiesCalls, (std::vector<std::vector<EntityHandle>>{{Duck, crate}}));
    EXPECT_EQ(Undo.GetUndoCount(), undoCount - 1);
    EXPECT_EQ(Undo.GetRedoCount(), 1u);

    OnSelectEntityCalls.clear();
    OnSelectEntitiesCalls.clear();
    Undo.Redo();
    EXPECT_EQ(OnSelectEntityCalls, (std::vector<EntityHandle>{EntityHandle{}}));
    EXPECT_TRUE(OnSelectEntitiesCalls.empty());
    EXPECT_EQ(Undo.GetUndoCount(), undoCount);
    EXPECT_EQ(Undo.GetRedoCount(), 0u);
}

TEST_F(HierarchyPanelDropSelectionTests, UndoOfADuplicateGivesTheWholeRestoredSelectionToTheSceneViewAndTheInspector)
{
    const EntityHandle crate = MakeTaggedEntity(WorldInstance, "Crate", "crate-tag");
    Panel->Refresh(false);
    Panel->SelectEntities({Duck, crate});
    ASSERT_TRUE(Panel->HandleCommand(GameEngine::Editor::kHierarchyCmdDuplicate));
    Manager.DrainDeferredActionsOnce();
    OnSelectEntityCalls.clear();
    OnSelectEntitiesCalls.clear();

    Undo.Undo();

    EXPECT_TRUE(OnSelectEntityCalls.empty());
    EXPECT_EQ(OnSelectEntitiesCalls, (std::vector<std::vector<EntityHandle>>{{Duck, crate}}));
}

// The Scene View is the source of this selection: a listener call would send it back to the Scene View.
TEST_F(HierarchyPanelDropSelectionTests, ASceneViewSelectionShownInTheRowsTellsNoSelectionListener)
{
    const EntityHandle crate = MakeTaggedEntity(WorldInstance, "Crate", "crate-tag");
    Panel->Refresh(false);

    Panel->SelectEntities({Duck, crate});

    EXPECT_EQ(Panel->GetSelectionItemIds().size(), 2u);
    EXPECT_TRUE(OnSelectEntityCalls.empty());
    EXPECT_TRUE(OnSelectEntitiesCalls.empty());
}
} // namespace
