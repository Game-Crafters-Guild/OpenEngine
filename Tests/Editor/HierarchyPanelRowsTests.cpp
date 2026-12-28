// The rows the Hierarchy panel shows follow silent edits (scripts, gameplay, the debug server), notified editor edits
// and undo, with no full build of the rows, and equal the rows of a panel opened after the edits.

#include "Panels/HierarchyPanel.h"

#include "SharedHeadlessDevice.h"
#include "UIElementSearch.h"

#include "Editor/Entities/EditorComponentTraits.h"
#include "Editor/Hierarchy/EntityNameEdit.h"
#include "Editor/Hierarchy/HierarchyDataProvider.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityCommands.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityDecode.h"
#include "EditorChangeNotifications.h"
#include "EditorContext.h"
#include "UndoRedo/UndoRedoService.h"

#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/SceneViewHidden.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/CpuProfiler.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/TreeView.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIManager.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <ostream>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

namespace HierarchyPanelRowsTesting
{
using GameEngine::EngineCore;
using GameEngine::HierarchyPanel;
using GameEngine::TextField;
using GameEngine::TreeId;
using GameEngine::TreeView;
using GameEngine::UIElement;
using GameEngine::UIManager;
using GameEngine::Components::HierarchyOrder;
using GameEngine::Components::Light;
using GameEngine::Components::MakeName;
using GameEngine::Components::MeshRenderer;
using GameEngine::Components::Name;
using GameEngine::Components::Parent;
using GameEngine::Components::SceneViewHidden;
using GameEngine::Components::SceneViewHiddenInHierarchy;
using GameEngine::Components::Transform;
using GameEngine::ECS::Entity;
using GameEngine::ECS::EntityHandle;
using GameEngine::ECS::World;
using GameEngine::Editor::EditorChangeNotifications;
using GameEngine::Editor::EncodeHierarchyTreeId;
using GameEngine::Editor::UndoRedoService;

constexpr float kFrameSeconds = 1.0f / 60.0f;
constexpr std::uint32_t kPanelWidthPx = 400;
// High enough to hold every open row of the tests, so a scroll position hides none.
constexpr std::uint32_t kPanelHeightPx = 4000;
constexpr int kMostRows = 1000;
// The entry that shows the layer field, in the menu of the panel's header.
constexpr std::uint32_t kShowRenderLayerCommand = 0x4175;
// The frames after an edit in which a posted refresh runs and the tree binds its rows.
constexpr int kSettleFrames = 4;

struct ShownRow
{
    TreeId Id = 0;
    int Depth = 0;
    std::string Label;
    // The row's and its children's classes, which give it its icon, its foldout and its enable state.
    std::vector<std::string> Classes;

    bool operator==(const ShownRow&) const = default;
    friend std::ostream& operator<<(std::ostream& out, const ShownRow& row)
    {
        out << row.Label << " at depth " << row.Depth << " {";
        for (const std::string& name : row.Classes)
            out << ' ' << name;
        return out << " }";
    }
};

// A Hierarchy panel over `world`, laid out in a UI of its own on the shared headless device.
struct ShownPanel
{
    // First member: destroyed last, after the UIManager releases its GPU buffers.
    SharedDeviceReleaseRetirement ReleaseRetirement;
    UIManager Ui{SharedHeadlessDevice()};
    HierarchyPanel* Panel = nullptr;
    TreeView* Tree = nullptr;

    explicit ShownPanel(World& world)
    {
        Ui.SetLayoutSizeOverride(kPanelWidthPx, kPanelHeightPx);
        Ui.SetRoot(std::make_unique<UIElement>());
        auto panel = std::make_unique<HierarchyPanel>();
        Panel = panel.get();
        Panel->SetWorld(&world);
        Tree = EditorTesting::FindFirst<TreeView>(*Panel);
        for (UIElement* element : {static_cast<UIElement*>(Panel), static_cast<UIElement*>(Tree)})
            element->Style()
                .Set(GameEngine::Style::Width, GameEngine::StyleLength::Px(kPanelWidthPx))
                .Set(GameEngine::Style::Height, GameEngine::StyleLength::Px(kPanelHeightPx));
        Ui.GetRootElement()->AddChild(std::move(panel));
        Settle();
    }

    // The editor's frame: the panels' update, then the UI's, which runs the posted refreshes.
    void Settle()
    {
        for (int frame = 0; frame < kSettleFrames; ++frame)
        {
            Panel->Update();
            Ui.Update(kFrameSeconds, /*interactive=*/true);
        }
    }

    std::vector<ShownRow> Rows() const
    {
        std::vector<ShownRow> rows;
        for (const TreeView::DebugBoundRowInfo& bound : Tree->DebugGetBoundRows(kMostRows))
        {
            ShownRow row{bound.boundId, bound.depth, bound.label, {}};
            if (const UIElement* element = Tree->FindBoundRow(bound.boundId))
            {
                AddClasses(*element, row.Classes);
                for (const auto& child : element->GetChildren())
                    AddClasses(*child, row.Classes);
            }
            std::sort(row.Classes.begin(), row.Classes.end());
            rows.push_back(std::move(row));
        }
        return rows;
    }

  private:
    // A row keeps its selection, which another panel does not have.
    static void AddClasses(const UIElement& element, std::vector<std::string>& classes)
    {
        for (const std::string& name : element.GetClasses())
            if (name != "selected")
                classes.push_back(name);
    }
};

class HierarchyPanelRowsTests : public ::testing::Test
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
        if (!SharedHeadlessDevice())
            GTEST_SKIP() << "no Vulkan device";
    }

    EntityHandle MakeRow(const std::string& name, EntityHandle parent = {})
    {
        const EntityHandle entity = Scene.CreateHandle(Transform{}, MakeName(name), HierarchyOrder{m_NextOrder++});
        if (parent.IsValid())
            Scene.AddComponentImmediate(entity, Parent{parent});
        return entity;
    }

    // Whether `entity` is `ancestor` or below it.
    bool IsUnder(EntityHandle entity, EntityHandle ancestor) const
    {
        while (entity.IsValid() && entity != ancestor)
        {
            const Parent* parent = Scene.GetComponent<Parent>(entity);
            entity = parent ? parent->Entity : EntityHandle{};
        }
        return entity.IsValid();
    }

    void Wire(ShownPanel& shown)
    {
        shown.Panel->SetUndoRedoService(&Undo);
        shown.Panel->SetChangeNotifications(&Notifications);
    }

    World Scene;
    EditorChangeNotifications Notifications;
    UndoRedoService Undo;

  private:
    std::int32_t m_NextOrder = 1;
};

// The row that the panel shows for `entity`, or none.
std::optional<ShownRow> RowOf(const ShownPanel& shown, EntityHandle entity)
{
    for (ShownRow& row : shown.Rows())
        if (row.Id == EncodeHierarchyTreeId(entity))
            return std::move(row);
    return std::nullopt;
}

std::string LabelOf(const ShownPanel& shown, EntityHandle entity)
{
    const std::optional<ShownRow> row = RowOf(shown, entity);
    return row ? row->Label : "no row";
}

// Whether the row of `entity` shows the icon class `icon`.
bool ShowsIcon(const ShownPanel& shown, EntityHandle entity, const std::string& icon)
{
    const std::optional<ShownRow> row = RowOf(shown, entity);
    if (!row)
    {
        ADD_FAILURE() << "the panel shows no row for the entity";
        return false;
    }
    return std::find(row->Classes.begin(), row->Classes.end(), icon) != row->Classes.end();
}

#if GE_ENABLE_CPU_PROFILING
constexpr std::string_view kBindScope = "HierarchyPanel.BindRow";
constexpr std::string_view kModelWalkScope = "HierarchyEntityIcon.FindModelBelow";

// How often the profiler scope `scope` ran between a call of `edit` and the end of the panel's next frames.
std::uint32_t CountScope(ShownPanel& shown, std::string_view scope, const std::function<void()>& edit)
{
    auto& profiler = GameEngine::Profiling::CpuProfiler::Get();
    const bool wasEnabled = profiler.IsEnabled();
    profiler.SetEnabled(true);
    profiler.BeginFrame();
    edit();
    shown.Settle();
    profiler.BeginFrame();
    profiler.SetEnabled(wasEnabled);

    std::vector<std::pair<std::string_view, GameEngine::Profiling::CpuProfiler::Sample>> samples;
    profiler.CopyFrameSamples(samples);
    for (const auto& [name, sample] : samples)
    {
        if (name == scope)
            return sample.count;
    }
    return 0;
}

// The full builds of the rows between a call of `edit` and the panel's next frames.
std::uint32_t CountRebuilds(ShownPanel& shown, const std::function<void()>& edit)
{
    return CountScope(shown, "HierarchyDataProvider.Rebuild", edit);
}
#endif
} // namespace HierarchyPanelRowsTesting

using namespace HierarchyPanelRowsTesting;

TEST_F(HierarchyPanelRowsTests, NoEditOfTheSceneBuildsEveryRow)
{
#if !GE_ENABLE_CPU_PROFILING || (!defined(NDEBUG) && !defined(GE_DEBUGFAST))
    GTEST_SKIP() << "the CPU profiler is compiled out, or the parity check of a Debug build builds every row too";
#else
    const EntityHandle group = MakeRow("Group");
    const EntityHandle part = MakeRow("Part", group);
    ShownPanel shown(Scene);
    Wire(shown);

    EXPECT_EQ(CountRebuilds(shown, [&] { Scene.AddComponentImmediate(part, Light{}); }), 0u) << "a component";
    EXPECT_EQ(CountRebuilds(shown, [&] { Scene.CreateHandle(Transform{}); }), 0u) << "a gameplay spawn";
    EXPECT_EQ(CountRebuilds(shown, [&] { Scene.GetComponentForWrite<HierarchyOrder>(group)->order = 9; }), 0u) << "an order";
    EXPECT_EQ(CountRebuilds(shown, [&]
                            {
        shown.Panel->SelectEntities({group});
        ASSERT_TRUE(shown.Panel->HandleCommand(GameEngine::Editor::kHierarchyCmdDelete)); }), 0u) << "a delete";
    ASSERT_FALSE(Scene.IsValid(group));
    EXPECT_EQ(CountRebuilds(shown, [&] { Undo.Undo(); }), 0u) << "its undo";
    ASSERT_TRUE(Scene.IsValid(group));
    EXPECT_EQ(CountRebuilds(shown, [&]
                            { Notifications.NotifyWorldStructureChanged({&Scene, EditorChangeNotifications::ChangeKind::Commit,
                                                                         EditorChangeNotifications::StructureChange::PlayBegan}); }),
              0u)
        << "the start of Play";
#endif
}

// A game that spawns and destroys in each frame of Play binds the rows that show another entity, not every row in view.
TEST_F(HierarchyPanelRowsTests, AStructureChangeBindsOnlyTheRowsThatShowAnotherEntity)
{
#if !GE_ENABLE_CPU_PROFILING
    GTEST_SKIP() << "the CPU profiler is compiled out";
#else
    constexpr int kRoots = 100;
    for (int root = 0; root < kRoots; ++root)
        MakeRow("Root" + std::to_string(root));
    const EntityHandle group = MakeRow("Group");
    const EntityHandle part = MakeRow("Part", group);
    ShownPanel shown(Scene);
    Wire(shown);
    ASSERT_GT(shown.Rows().size(), static_cast<std::size_t>(kRoots));

    // The places of MakeRow start at 1, so an entity at place 0 comes first and every other row moves down a line. An
    // entity with no HierarchyOrder would come last.
    EntityHandle shot;
    EXPECT_EQ(CountScope(shown, kBindScope, [&]
                         { shot = Scene.CreateHandle(Transform{}, MakeName("Shot"), HierarchyOrder{0}); }),
              1u);
    EXPECT_EQ(shown.Rows().front().Id, EncodeHierarchyTreeId(shot));
    EXPECT_EQ(shown.Rows(), ShownPanel(Scene).Rows());
    EXPECT_EQ(CountScope(shown, kBindScope, [&] { Scene.DestroyEntityImmediate(shot); }), 0u);
    EXPECT_EQ(shown.Rows(), ShownPanel(Scene).Rows());

    // A group's icon comes from its subtree, so a change below it binds its row, with one walk of the subtree.
    EXPECT_EQ(CountScope(shown, kBindScope, [&] { Scene.AddComponentImmediate(part, Light{}); }), 1u);
    EXPECT_EQ(CountScope(shown, kModelWalkScope, [&] { Scene.RemoveComponentImmediate<Light>(part); }), 1u);
    MeshRenderer renderer{};
    renderer.modelAssetGuid.Set(GameEngine::GUID::Generate());
    EXPECT_EQ(CountScope(shown, kModelWalkScope, [&] { Scene.AddComponentImmediate(part, renderer); }), 1u);
    EXPECT_TRUE(ShowsIcon(shown, group, "hierarchy-entity-model"));
#endif
}

// A game spawns in each frame while the user renames an entity: the field, its focus and the rows in view stay.
TEST_F(HierarchyPanelRowsTests, ARenameItsFocusAndTheRowsInViewStayWhenRowsComeAboveThem)
{
    constexpr int kRoots = 400;
    std::vector<EntityHandle> roots;
    for (int root = 0; root < kRoots; ++root)
        roots.push_back(MakeRow("Root" + std::to_string(root)));
    ShownPanel shown(Scene);
    Wire(shown);
    const EntityHandle renamed = roots[kRoots / 2];
    shown.Panel->SelectEntities({renamed});
    shown.Settle();
    ASSERT_TRUE(shown.Panel->HandleCommand(GameEngine::Editor::kHierarchyCmdRename));
    shown.Settle();
    ASSERT_GT(shown.Tree->GetScrollOffsetY(), 0.0f) << "the panel holds every row, so this test is vacuous";
    UIElement* row = shown.Tree->FindBoundRow(EncodeHierarchyTreeId(renamed));
    ASSERT_NE(row, nullptr);
    const TextField* field = EditorTesting::FindFirst<TextField>(*row);
    ASSERT_NE(field, nullptr);
    const float rowY = row->GetLayoutY();

    for (int spawn = 0; spawn < 3; ++spawn)
    {
        Scene.CreateHandle(Transform{});
        shown.Settle();
    }
    ASSERT_EQ(shown.Tree->FindBoundRow(EncodeHierarchyTreeId(renamed)), row) << "the entity went to another row";
    ASSERT_EQ(EditorTesting::FindFirst<TextField>(*shown.Tree->FindBoundRow(EncodeHierarchyTreeId(renamed))), field)
        << "the rename ended";
    EXPECT_TRUE(field->IsFocusTargetForId(shown.Ui.GetFocusedElementId()));
    EXPECT_FLOAT_EQ(row->GetLayoutY(), rowY) << "the rows in view moved";
}

// A held row is bound again when its own components change, and when those of a row below it do, open or closed: a
// group shows the model icon for a model below it. A notified edit binds it again for a new value alone.
TEST_F(HierarchyPanelRowsTests, AHeldRowFollowsTheComponentsItsIconComesFrom)
{
    const EntityHandle lamp = MakeRow("Lamp");
    const EntityHandle group = MakeRow("Group");
    const EntityHandle part = MakeRow("Part", MakeRow("Pivot", group));
    const EntityHandle shape = MakeRow("Shape");
    MeshRenderer renderer{};
    renderer.modelAssetGuid.Set(GameEngine::Engine::Renderer::PrimitiveGenerator::CubeGuid());
    Scene.AddComponentImmediate(shape, renderer);
    ShownPanel shown(Scene);
    Wire(shown);
    EXPECT_TRUE(ShowsIcon(shown, lamp, "hierarchy-entity-empty"));
    EXPECT_TRUE(ShowsIcon(shown, group, "hierarchy-entity-empty"));
    EXPECT_TRUE(ShowsIcon(shown, shape, "hierarchy-entity-shape-cube"));

    Light light{};
    light.Type = GameEngine::Components::LightType::Spot;
    Scene.AddComponentImmediate(lamp, light);
    renderer.modelAssetGuid.Set(GameEngine::GUID::Generate());
    Scene.AddComponentImmediate(part, renderer);
    shown.Settle();
    EXPECT_TRUE(ShowsIcon(shown, lamp, "hierarchy-entity-light-spot"));
    EXPECT_TRUE(ShowsIcon(shown, group, "hierarchy-entity-model"));

    Scene.GetComponentForWrite<MeshRenderer>(shape)->modelAssetGuid.Set(
        GameEngine::Engine::Renderer::PrimitiveGenerator::SphereGuid());
    Notifications.NotifyComponentCommit<MeshRenderer>(&Scene, shape);
    shown.Settle();
    EXPECT_TRUE(ShowsIcon(shown, shape, "hierarchy-entity-shape-sphere"));
}

// A script in Play writes a component's values with no notification: the rows show them when the world's structure
// changes next, as they show the enable state.
TEST_F(HierarchyPanelRowsTests, AHeldRowShowsTheValuesThatAScriptWroteAtTheNextStructureChange)
{
    const EntityHandle lamp = MakeRow("Lamp");
    Light light{};
    light.Type = GameEngine::Components::LightType::Spot;
    Scene.AddComponentImmediate(lamp, light);
    const EntityHandle shape = MakeRow("Shape");
    MeshRenderer renderer{};
    renderer.modelAssetGuid.Set(GameEngine::Engine::Renderer::PrimitiveGenerator::CubeGuid());
    Scene.AddComponentImmediate(shape, renderer);
    ShownPanel shown(Scene);
    ASSERT_TRUE(ShowsIcon(shown, lamp, "hierarchy-entity-light-spot"));
    ASSERT_TRUE(ShowsIcon(shown, shape, "hierarchy-entity-shape-cube"));

    Scene.GetComponentForWrite<Light>(lamp)->Type = GameEngine::Components::LightType::Point;
    Scene.GetComponentForWrite<MeshRenderer>(shape)->modelAssetGuid.Set(
        GameEngine::Engine::Renderer::PrimitiveGenerator::SphereGuid());
    Scene.CreateHandle(Transform{});
    shown.Settle();
    EXPECT_TRUE(ShowsIcon(shown, lamp, "hierarchy-entity-light-point"));
    EXPECT_TRUE(ShowsIcon(shown, shape, "hierarchy-entity-shape-sphere"));
}

// The eye of a row closes with its own state, and with that of an ancestor, which reaches the row a pass later.
TEST_F(HierarchyPanelRowsTests, AHeldRowFollowsTheSceneViewEye)
{
    const EntityHandle group = MakeRow("Group");
    const EntityHandle part = MakeRow("Part", group);
    ShownPanel shown(Scene);
    shown.Tree->SetExpanded(EncodeHierarchyTreeId(group), true);
    shown.Tree->RefreshFromProvider();
    shown.Settle();
    ASSERT_FALSE(ShowsIcon(shown, group, "eye-closed"));
    ASSERT_FALSE(ShowsIcon(shown, part, "eye-closed-by-parent"));

    Scene.AddComponentImmediate(group, SceneViewHidden{});
    shown.Settle();
    EXPECT_TRUE(ShowsIcon(shown, group, "eye-closed"));
    Scene.AddComponentImmediate(part, SceneViewHiddenInHierarchy{});
    shown.Settle();
    EXPECT_TRUE(ShowsIcon(shown, part, "eye-closed-by-parent"));

    Scene.RemoveComponentImmediate<SceneViewHidden>(group);
    Scene.RemoveComponentImmediate<SceneViewHiddenInHierarchy>(part);
    shown.Settle();
    EXPECT_FALSE(ShowsIcon(shown, group, "eye-closed"));
    EXPECT_FALSE(ShowsIcon(shown, part, "eye-closed-by-parent"));
}

// A script can write Parent into a loop. The rows that the tree holds until its next pass then have no way to the root.
TEST_F(HierarchyPanelRowsTests, ASyncEndsForHeldRowsWhoseParentsFormALoop)
{
    const EntityHandle first = MakeRow("First");
    const EntityHandle second = MakeRow("Second");
    const EntityHandle lamp = MakeRow("Lamp");
    const ShownPanel shown(Scene);
    GameEngine::HierarchyDataProvider rows{&Scene};
    rows.Rebuild();

    Scene.AddComponentImmediate(first, Parent{second});
    Scene.AddComponentImmediate(second, Parent{first});
    rows.Sync(*shown.Tree);
    Scene.AddComponentImmediate(lamp, Light{});
    EXPECT_EQ(rows.Sync(*shown.Tree).RowsChanged, 1u);
}

// A registered decoration can show what an entity's ancestors are, as the prefab that the entity is a part of. So a
// held row is bound again when an ancestor changes, moves or goes.
TEST_F(HierarchyPanelRowsTests, AHeldRowFollowsItsAncestors)
{
    constexpr const char* kUnderALight = "test-under-a-light";
    GameEngine::Editor::EditorComponentTraits traits{};
    traits.DecorateHierarchyRow = [](World& world, EntityHandle entity, GameEngine::Editor::HierarchyRowParts& parts)
    {
        bool underALight = false;
        for (const Parent* parent = world.GetComponent<Parent>(entity); parent && world.IsValid(parent->Entity);
             parent = world.GetComponent<Parent>(parent->Entity))
            underALight = underALight || world.HasComponent<Light>(parent->Entity);
        if (underALight)
            parts.Row.AddClass(kUnderALight);
        else
            parts.Row.RemoveClass(kUnderALight);
    };
    GameEngine::Editor::EditorComponentTraitsRegistry::Get().Register(
        GameEngine::ECS::GetComponentTypeId<HierarchyOrder>(), std::move(traits));

    const EntityHandle lamp = MakeRow("Lamp");
    Scene.AddComponentImmediate(lamp, Light{});
    const EntityHandle group = MakeRow("Group");
    const EntityHandle pivot = MakeRow("Pivot", group);
    const EntityHandle part = MakeRow("Part", pivot);
    ShownPanel shown(Scene);
    for (const EntityHandle open : {lamp, group, pivot})
        shown.Tree->SetExpanded(EncodeHierarchyTreeId(open), true);
    shown.Tree->RefreshFromProvider();
    shown.Settle();
    const auto isUnderALight = [&] { return ShowsIcon(shown, part, kUnderALight); };
    ASSERT_FALSE(isUnderALight());

    Scene.GetComponentForWrite<Parent>(pivot)->Entity = lamp;
    shown.Settle();
    EXPECT_TRUE(isUnderALight()) << "its parent moved";
    Scene.RemoveComponentImmediate<Light>(lamp);
    shown.Settle();
    EXPECT_FALSE(isUnderALight()) << "an ancestor lost a component";
    Scene.AddComponentImmediate(lamp, Light{});
    shown.Settle();
    ASSERT_TRUE(isUnderALight());
    Scene.DestroyEntityImmediate(lamp);
    shown.Settle();
    EXPECT_FALSE(isUnderALight()) << "an ancestor died";
}

// A row's layer field is shorter in a narrow panel, so a row is bound again when the panel changes its width.
TEST_F(HierarchyPanelRowsTests, TheLayerFieldFollowsTheWidthOfThePanel)
{
    const EntityHandle shape = MakeRow("Shape");
    Scene.AddComponentImmediate(shape, MeshRenderer{});
    ShownPanel shown(Scene);
    ASSERT_TRUE(shown.Panel->HandleCommand(kShowRenderLayerCommand));
    shown.Settle();
    ASSERT_TRUE(ShowsIcon(shown, shape, "has-render-layer"));
    ASSERT_FALSE(ShowsIcon(shown, shape, "render-layer-narrow"));

    for (UIElement* element : {static_cast<UIElement*>(shown.Panel), static_cast<UIElement*>(shown.Tree)})
        element->Style().Set(GameEngine::Style::Width, GameEngine::StyleLength::Px(kPanelWidthPx / 2));
    shown.Settle();
    EXPECT_TRUE(ShowsIcon(shown, shape, "render-layer-narrow"));
}

// The rows wait for the end of a scene's build, but a rename that the user makes meanwhile shows, and so does its undo.
TEST_F(HierarchyPanelRowsTests, ARenameShowsWhileTheSceneBuilds)
{
    const EntityHandle lamp = MakeRow("Lamp");
    GameEngine::EditorContext context;
    context.SceneBuildProgress = [](std::uint64_t& processed, std::uint64_t& total)
    {
        processed = 1;
        total = 2;
        return true;
    };
    ShownPanel shown(Scene);
    Wire(shown);
    shown.Panel->SetContext(&context);

    ASSERT_TRUE(GameEngine::Editor::CommitEntityRename(Scene, lamp, "Key Light", &Undo, &Notifications));
    shown.Settle();
    EXPECT_EQ(LabelOf(shown, lamp), "Key Light");
    Undo.Undo();
    shown.Settle();
    EXPECT_EQ(LabelOf(shown, lamp), "Lamp");
}

// The horizontal bar comes for a name that is too long, and goes when the user makes the name short.
TEST_F(HierarchyPanelRowsTests, ARenameToAShortNameTakesTheHorizontalBarAway)
{
    const EntityHandle lamp = MakeRow(std::string(60, 'W'));
    MakeRow("Group");
    ShownPanel shown(Scene);
    Wire(shown);
    // The tree measures a title from where it starts in its row, so the row lays its parts out side by side.
    GameEngine::Stylesheet rowLayout;
    ASSERT_TRUE(GameEngine::UIParsing::CSSParser::ParseStylesFromString(
        ".tree-item { display: flex; flex-direction: row; } .tree-foldout { width: 16px; }", rowLayout));
    shown.Ui.AddStylesheet(std::make_shared<const GameEngine::Stylesheet>(rowLayout));
    shown.Settle();
    ASSERT_TRUE(shown.Tree->HasClass("has-horizontal-scroll")) << "the long name has no bar";

    ASSERT_TRUE(GameEngine::Editor::CommitEntityRename(Scene, lamp, "Lamp", &Undo, &Notifications));
    shown.Settle();
    EXPECT_EQ(LabelOf(shown, lamp), "Lamp");
    EXPECT_FALSE(shown.Tree->HasClass("has-horizontal-scroll"));
    Undo.Undo();
    shown.Settle();
    EXPECT_TRUE(shown.Tree->HasClass("has-horizontal-scroll")) << "the undo gave the long name back";
}

// A component search lists by the enable state and the Scene View eye too, which change no row.
TEST_F(HierarchyPanelRowsTests, AComponentSearchFollowsASwitchAndAnEye)
{
    const EntityHandle lamp = MakeRow("Lamp");
    ShownPanel shown(Scene);
    Entity entity(&Scene, lamp);

    // The first switch registers the name of the component that the search looks for.
    entity.SetEnabled(false);
    shown.Panel->ApplySearchFilter("t:disabled");
    shown.Settle();
    EXPECT_TRUE(RowOf(shown, lamp)) << "switched off before the search";
    entity.SetEnabled(true);
    shown.Settle();
    EXPECT_FALSE(RowOf(shown, lamp)) << "switched on";
    entity.SetEnabled(false);
    shown.Settle();
    EXPECT_TRUE(RowOf(shown, lamp)) << "switched off";

    shown.Panel->ApplySearchFilter("t:sceneviewhidden");
    shown.Settle();
    EXPECT_FALSE(RowOf(shown, lamp)) << "visible";
    Scene.AddComponentImmediate(lamp, SceneViewHidden{});
    shown.Settle();
    EXPECT_TRUE(RowOf(shown, lamp)) << "hidden by its eye";
}

// An entity that dies takes its row out of the selection; the death of another one leaves the selection alone.
TEST_F(HierarchyPanelRowsTests, OnlyADeadEntityLeavesTheSelection)
{
    const EntityHandle kept = MakeRow("Kept");
    const EntityHandle dead = MakeRow("Dead");
    const EntityHandle other = MakeRow("Other");
    ShownPanel shown(Scene);
    shown.Panel->SelectEntities({kept, dead});

    Scene.DestroyEntityImmediate(other);
    shown.Settle();
    EXPECT_EQ(shown.Panel->GetSelectionItemIds().size(), 2u);

    Scene.DestroyEntityImmediate(dead);
    shown.Settle();
    EXPECT_EQ(shown.Panel->GetSelectionItemIds(),
              (std::vector<GameEngine::UI::Interaction::ItemId>{EncodeHierarchyTreeId(kept)}));
}

// After each of many random batches of edits, commands, undo and redo, the panel shows the rows that a panel opened
// then shows: the same entities in the same order, with the same name, depth, icon and foldout.
TEST_F(HierarchyPanelRowsTests, RandomEditsShowTheRowsOfANewPanel)
{
    constexpr int kBatches = 40;
    std::mt19937 random(7);
    const auto draw = [&random](std::size_t count) { return std::uniform_int_distribution<std::size_t>(0, count - 1)(random); };
    const auto pick = [&]
    {
        const std::vector<EntityHandle> alive = Scene.GetAliveEntitiesSnapshot();
        return alive[draw(alive.size())];
    };
    for (int group = 0; group < 6; ++group)
    {
        const EntityHandle root = MakeRow("Group" + std::to_string(group));
        MakeRow("Part", root);
    }
    ShownPanel shown(Scene);
    Wire(shown);
    ASSERT_FALSE(shown.Rows().empty()) << "the panel shows no row, so this test is vacuous";

    for (int batch = 0; batch < kBatches; ++batch)
    {
        SCOPED_TRACE("batch " + std::to_string(batch));
        // Opened or closed before the edits, as a click does it, so that only the edits' own marks refresh the rows.
        shown.Tree->SetExpanded(EncodeHierarchyTreeId(pick()), draw(4) != 0);
        shown.Tree->RefreshFromProvider();
        shown.Settle();
        for (std::size_t edit = draw(4) + 1; edit > 0; --edit)
        {
            const EntityHandle entity = pick();
            switch (draw(12))
            {
            case 0: case 1: MakeRow("Made" + std::to_string(batch), draw(2) ? pick() : EntityHandle{}); break;
            case 2: Scene.CreateHandle(Transform{}); break;
            case 3:
                if (Scene.GetEntityCount() > 6)
                    Scene.DestroyEntityImmediate(entity);
                break;
            case 4:
                if (Name* name = Scene.GetComponentForWrite<Name>(entity))
                    *name = MakeName("Renamed" + std::to_string(batch));
                break;
            case 5:
                if (const EntityHandle parent = pick(); !IsUnder(parent, entity))
                    Scene.AddComponentImmediate(entity, Parent{parent});
                break;
            case 6:
                if (Scene.HasComponent<Parent>(entity))
                    Scene.RemoveComponentImmediate<Parent>(entity);
                break;
            case 7:
                if (Scene.HasComponent<Light>(entity))
                    Scene.RemoveComponentImmediate<Light>(entity);
                else
                    Scene.AddComponentImmediate(entity, Light{});
                break;
            case 8:
                if (Scene.GetEntityCount() > 6)
                {
                    shown.Panel->SelectEntities({entity});
                    shown.Panel->HandleCommand(GameEngine::Editor::kHierarchyCmdDelete);
                }
                break;
            case 9: case 10: Undo.Undo(); break;
            case 11: Undo.Redo(); break;
            }
        }
        shown.Settle();

        ShownPanel opened(Scene);
        shown.Tree->ForEachExpanded([&opened](TreeId id) { opened.Tree->SetExpanded(id, true); });
        opened.Tree->RefreshFromProvider();
        opened.Settle();
        ASSERT_EQ(shown.Rows(), opened.Rows());
        ASSERT_LT(shown.Tree->GetContentHeight(), static_cast<float>(kPanelHeightPx)) << "the panel does not hold every row";
    }
}
