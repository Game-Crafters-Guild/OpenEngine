// The Terrain panel: its rows, the switch as one undo step, a press that selects, the empty text and the picker.
// The list binds rows only for the lines in view, so each test lays the panel out over a headless device.
#include <gtest/gtest.h>

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/Name.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainModifierEffects.h"
#include "Components/Terrain/TerrainModifierVolume.h"
#include "Components/Terrain/TerrainModifiers.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "../TerrainModifierSystemTestAccess.h"
#include "EditorChangeNotifications.h"
#include "SharedHeadlessDevice.h"
#include "StagedTestPaths.h"
#include "TerrainECS/FlattenWall/FlattenWall.h"
#include "TerrainECS/ModifierStack/TerrainModifierStack.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TerrainECS/TerrainService.h"
#include "Terrain/TerrainPanel/TerrainModifierRow.h"
#include "Terrain/TerrainPanel/TerrainPanel.h"
#include "TestTempDir.h"
#include "UI/Controls/Dropdown.h"
#include "UI/Controls/EnableDot.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ListView.h"
#include "UI/Parsers/CSSParser.h"
#include "UI/StyleProperties.h"
#include "UI/UIEvents.h"
#include "UI/UiDispatcher.h"
#include "UI/UIManager.h"
#include "UI/UIStyle.h"
#include "UndoRedo/UndoRedoService.h"

#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

namespace GameEngine::Editor
{
namespace
{
const std::filesystem::path kPanelFolder = std::filesystem::path("UI") / "panels" / "TerrainPanel";
constexpr const char* kTokensSheet = "Assets/UI/theme/tokens.css";
constexpr const char* kEnableDotSheet = "Assets/UI/controls/EnableDot/EnableDot.css";
constexpr const char* kOptionIconSheet = "Assets/UI/theme/dropdown-option-icons.css";

bool WaitUntil(const std::function<bool()>& condition)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!condition())
    {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return true;
}

UIElement* FindByClass(UIElement& element, const char* className)
{
    if (element.HasClass(className))
        return &element;
    for (const std::unique_ptr<UIElement>& child : element.GetChildren())
        if (UIElement* found = FindByClass(*child, className))
            return found;
    return nullptr;
}

std::string LabelText(UIElement& root, const char* className)
{
    const auto* label = dynamic_cast<const Label*>(FindByClass(root, className));
    return label ? label->GetText() : std::string();
}

constexpr const char* kPartOffClass = "terrain-modifier-row-part-off";

// True when the row shows that its modifier has no effect now: its name, its shape's word and its effects fade.
bool IsDim(UIElement& row)
{
    for (const char* part : {"terrain-modifier-row-name", "terrain-modifier-row-shape", "terrain-modifier-row-effects"})
    {
        const UIElement* element = FindByClass(row, part);
        if (!element || !element->HasClass(kPartOffClass))
            return false;
    }
    return true;
}

// True when no part of the row fades: the name, the shape's icon and word, and the effects.
bool NoPartFades(UIElement& row)
{
    for (const char* part : {"terrain-modifier-row-name", "terrain-modifier-row-shape-icon", "terrain-modifier-row-shape",
                             "terrain-modifier-row-effects"})
    {
        const UIElement* element = FindByClass(row, part);
        if (!element || element->HasClass(kPartOffClass))
            return false;
    }
    return true;
}

std::string EffectTitle(ECS::ComponentTypeId type)
{
    return std::string(TerrainECS::FindTerrainEffectType(type)->Title);
}

// A file read whole; empty when it does not read.
std::string ReadFile(const std::filesystem::path& path)
{
    std::ifstream in(path, std::ios::binary);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

// A stack entry of a volume with `shape`, on an entity the test does not need.
TerrainECS::TerrainModifierStackEntry VolumeEntry(Components::TerrainVolumeShape shape)
{
    TerrainECS::TerrainModifierStackEntry entry;
    entry.Component = ECS::GetComponentTypeId<Components::TerrainModifierVolume>();
    entry.Shape = shape;
    return entry;
}

// Every volume shape: the values up to Global, and an appended value once the Inspector has a name for it
// (TerrainVolumeShapeTitle names an unknown value Global).
std::vector<Components::TerrainVolumeShape> EveryVolumeShape()
{
    constexpr int kLastKnown = static_cast<int>(Components::TerrainVolumeShape::Global);
    constexpr int kLastValue = std::numeric_limits<std::underlying_type_t<Components::TerrainVolumeShape>>::max();
    static_assert(sizeof(std::underlying_type_t<Components::TerrainVolumeShape>) <= 2,
                  "the loop visits every value of the shape's type in an int");
    std::vector<Components::TerrainVolumeShape> shapes;
    for (int value = 0; value <= kLastValue; ++value)
    {
        const auto shape = static_cast<Components::TerrainVolumeShape>(value);
        if (value <= kLastKnown || TerrainECS::TerrainVolumeShapeTitle(shape) != "Global")
            shapes.push_back(shape);
    }
    return shapes;
}

class TerrainPanelTests : public ::testing::Test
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
        s_Root = TestUtils::MakeUniqueTempDirectory("TerrainPanelTests");
        std::filesystem::create_directories(s_Root / kPanelFolder);
        for (const char* file : {"TerrainPanel.uxml", "TerrainPanel.css", "TerrainModifierRow.uxml", "TerrainModifierRow.css"})
            std::filesystem::copy_file(TestPaths::ExecutableDirectory() / "Assets" / kPanelFolder / file,
                                       s_Root / kPanelFolder / file);

        AssetSourceDesc source{};
        source.Alias = std::string(kAssetSourceAliasEditor);
        source.Root = s_Root;
        source.RegisterFileWatcher = false;
        ASSERT_TRUE(Assets().RegisterSource(source)) << "the editor source alias was already mounted";
        Assets().WaitForStartupScan(kAssetSourceAliasEditor);
    }

    static void TearDownTestSuite()
    {
        bool removed = false;
        if (Assets().BeginUnregisterSource(kAssetSourceAliasEditor, [&removed](bool) { removed = true; }))
        {
            EXPECT_TRUE(WaitUntil(
                [&removed]
                {
                    Assets().Update();
                    return removed;
                }));
        }
        std::error_code ignored;
        std::filesystem::remove_all(s_Root, ignored);
    }

    static AssetManager& Assets() { return EngineCore::GetInstance().GetAssetManager(); }

    // A planar terrain of 256 m named `name`, centered at (x, 0).
    ECS::EntityHandle CreateTerrain(const char* name, float32 x)
    {
        const ECS::EntityHandle entity = World.CreateEntity();
        Components::Terrain terrain{};
        terrain.SizeX = 256.0f;
        terrain.SizeZ = 256.0f;
        terrain.BaseSource = Components::TerrainBaseSource::HeightmapAsset;
        World.AddComponentImmediate<Components::Terrain>(entity, terrain);
        World.AddComponentImmediate<Components::WorldTransform>(entity, At(x));
        World.AddComponentImmediate<Components::Name>(entity, Components::MakeName(name));
        return entity;
    }

    ECS::EntityHandle CreateVolume(const char* name, Components::TerrainVolumeShape shape, float32 priority, float32 x)
    {
        const ECS::EntityHandle entity = World.CreateEntity();
        Components::TerrainModifierVolume volume{};
        volume.Shape = shape;
        volume.Priority = priority;
        World.AddComponentImmediate<Components::TerrainModifierVolume>(entity, volume);
        World.AddComponentImmediate<Components::WorldTransform>(entity, At(x));
        World.AddComponentImmediate<Components::Name>(entity, Components::MakeName(name));
        return entity;
    }

    static Components::WorldTransform At(float32 x)
    {
        Components::WorldTransform xf{};
        xf.Position.X = x;
        return xf;
    }

    // Five modifiers of one terrain: a world-wide noise below, two areas, a hand sculpt on top.
    void AuthorIsland()
    {
        Island = CreateTerrain("Island", 0.0f);
        Ground = CreateVolume("Ground", Components::TerrainVolumeShape::Global, -5.0f, 0.0f);
        World.AddComponentImmediate<Components::TerrainNoiseEffect>(Ground, Components::TerrainNoiseEffect{});
        Green = CreateVolume("Village Green", Components::TerrainVolumeShape::Circle, 0.0f, 0.0f);
        Components::TerrainFlattenEffect flatten{};
        flatten.StackOrder = 0;
        World.AddComponentImmediate<Components::TerrainFlattenEffect>(Green, flatten);
        Components::TerrainPaintLayerEffect paint{};
        paint.StackOrder = 1;
        World.AddComponentImmediate<Components::TerrainPaintLayerEffect>(Green, paint);
        Hills = CreateVolume("Hills", Components::TerrainVolumeShape::Rectangle, 2.0f, 20.0f);
        World.AddComponentImmediate<Components::TerrainHeightOffsetEffect>(Hills, Components::TerrainHeightOffsetEffect{});
        Sculpt = World.CreateEntity();
        World.AddComponentImmediate<Components::TerrainSculptZone>(Sculpt, Components::TerrainSculptZone{});
        World.AddComponentImmediate<Components::WorldTransform>(Sculpt, At(-20.0f));
        World.AddComponentImmediate<Components::Name>(Sculpt, Components::MakeName("Hand Sculpt"));
    }

    // The Terrain panel over this fixture's world, laid out at `width` by 400 pixels and bound to its layout. Null
    // when there is no device to lay it out on.
    TerrainPanel* Show(float width = 360.0f)
    {
        Rendering::IDevice* device = SharedHeadlessDevice();
        if (!device)
            return nullptr;
        TerrainPanelServices services;
        services.Undo = &Undo;
        services.Notifications = &Notifications;
        services.World = [this]() { return &World; };
        services.SelectedEntity = [this]() { return Selected; };
        services.Select = [this](ECS::EntityHandle entity, bool frame) {
            Selected = entity;
            if (frame)
                Framed = entity;
        };
        services.BakeRevision = [this]() { return BakeRevision; };
        services.WallRevision = [this]() { return WallRevision; };
        auto owned = std::make_unique<TerrainPanel>(std::move(services));
        TerrainPanel* panel = owned.get();
        panel->Style().Set(Style::Width, StyleLength::Px(width)).Set(Style::Height, StyleLength::Px(400.0f));
        Manager = std::make_unique<UIManager>(device, &Assets());
        Manager->SetLayoutSizeOverride(static_cast<uint32>(width), 400u);
        // The theme's colors, which the panel's sheets read, and the switch's own size, so a row is laid out as in
        // the editor.
        for (const std::filesystem::path& path :
             {std::filesystem::path(GE_EDITOR_SOURCE_DIR) / kTokensSheet,
              std::filesystem::path(GE_UI_MODULE_SOURCE_DIR) / kEnableDotSheet})
        {
            Stylesheet sheet{};
            EXPECT_TRUE(UIParsing::CSSParser::ParseStylesFromString(ReadFile(path), sheet)) << path;
            sheet.SourceName = path.string();
            Manager->AddStylesheet(std::make_shared<const Stylesheet>(std::move(sheet)));
        }
        Manager->SetRoot(std::move(owned));
        EXPECT_TRUE(WaitUntil(
            [this, panel]
            {
                Pump();
                return !LabelText(*panel, "terrain-panel-title").empty();
            }))
            << "the panel did not bind its layout";
        return panel;
    }

    // Runs the posted refreshes and lays out, so the list binds the rows in view.
    void Pump()
    {
        for (int frame = 0; frame < 4; ++frame)
        {
            Manager->GetDispatcher()->Drain();
            Manager->Update(0.0f, /*interactive=*/false);
        }
    }

    static ListView& List(TerrainPanel& panel)
    {
        return *dynamic_cast<ListView*>(FindByClass(panel, "terrain-panel-list"));
    }

    // The bound rows, top to bottom: one for each line of the list.
    std::vector<TerrainModifierRow*> Rows(TerrainPanel& panel)
    {
        Pump();
        std::vector<TerrainModifierRow*> rows;
        ListView& list = List(panel);
        for (int index = 0; index < list.GetItemCount(); ++index)
        {
            UIElement* cell = list.GetCellForIndex(index);
            rows.push_back(cell && !cell->GetChildren().empty()
                               ? dynamic_cast<TerrainModifierRow*>(cell->GetChildren().front().get())
                               : nullptr);
        }
        return rows;
    }

    // A press of the primary button on line `index`, as the list's own row takes it.
    static void Press(TerrainPanel& panel, int index)
    {
        UIElement* cell = List(panel).GetCellForIndex(index);
        ASSERT_NE(cell, nullptr) << "line " << index << " has no bound row";
        UIEvent press{};
        press.Id = kEventMouseDown;
        press.Button = 0;
        press.X = cell->GetLayoutX() + 4.0f;
        press.Y = cell->GetLayoutY() + cell->GetLayoutHeight() * 0.5f;
        press.Target = cell;
        press.CurrentTarget = cell;
        cell->DispatchEvent(press);
    }

    static inline std::filesystem::path s_Root;

    ECS::World World;
    UndoRedoService Undo;
    EditorChangeNotifications Notifications;
    ECS::EntityHandle Selected{};
    ECS::EntityHandle Framed{};
    uint64 BakeRevision = 1;
    uint64 WallRevision = 1;
    ECS::EntityHandle Island{};
    ECS::EntityHandle Ground{};
    ECS::EntityHandle Green{};
    ECS::EntityHandle Hills{};
    ECS::EntityHandle Sculpt{};
    // Last, so it goes first: the panel it holds unsubscribes from Notifications.
    std::unique_ptr<UIManager> Manager;
};

} // namespace

TEST_F(TerrainPanelTests, TheRowsAreTheStackWithTheLastAppliedOnTop)
{
    AuthorIsland();
    TerrainPanel* panel = Show();
    if (!panel)
        GTEST_SKIP() << "no Vulkan device";

    EXPECT_EQ(LabelText(*panel, "terrain-panel-title"), "Modifiers of Island");
    EXPECT_EQ(LabelText(*panel, "terrain-panel-order-hint"), "Applied bottom to top");
    EXPECT_FALSE(FindByClass(*panel, "terrain-panel-order-hint")->HasClass("hidden"));

    const std::vector<TerrainModifierRow*> rows = Rows(*panel);
    ASSERT_EQ(rows.size(), 4u);
    const std::vector<std::string> names{"Hand Sculpt", "Hills", "Village Green", "Ground"};
    const std::vector<std::string> shapes{"Painted", "Rectangle", "Circle", "Global"};
    const std::vector<std::string> effects{"Sculpt",
                                           EffectTitle(ECS::GetComponentTypeId<Components::TerrainHeightOffsetEffect>()),
                                           "2 Effects",
                                           EffectTitle(ECS::GetComponentTypeId<Components::TerrainNoiseEffect>())};
    for (size_t index = 0; index < rows.size(); ++index)
    {
        EXPECT_EQ(LabelText(*rows[index], "terrain-modifier-row-name"), names[index]) << "row " << index;
        EXPECT_EQ(LabelText(*rows[index], "terrain-modifier-row-shape"), shapes[index]) << "row " << index;
        EXPECT_EQ(LabelText(*rows[index], "terrain-modifier-row-effects"), effects[index]) << "row " << index;
    }
    EXPECT_EQ(FindByClass(*rows[2], "terrain-modifier-row-effects")->GetTooltip(),
              EffectTitle(ECS::GetComponentTypeId<Components::TerrainFlattenEffect>()) + "\n" +
                  EffectTitle(ECS::GetComponentTypeId<Components::TerrainPaintLayerEffect>()))
        << "the tooltip names every effect in stack order";
}

TEST_F(TerrainPanelTests, TheSwitchTurnsTheModifierOffAsOneUndoStep)
{
    AuthorIsland();
    TerrainPanel* panel = Show();
    if (!panel)
        GTEST_SKIP() << "no Vulkan device";
    const ECS::ComponentTypeId volume = ECS::GetComponentTypeId<Components::TerrainModifierVolume>();

    std::vector<TerrainModifierRow*> rows = Rows(*panel);
    ASSERT_EQ(rows.size(), 4u);
    auto* dot = dynamic_cast<EnableDot*>(FindByClass(*rows[1], "terrain-modifier-row-switch"));
    ASSERT_NE(dot, nullptr);
    dot->SetChecked(false);
    EXPECT_FALSE(World.IsComponentEnabled(Hills, volume));
    rows = Rows(*panel);
    ASSERT_EQ(rows.size(), 4u) << "a switched-off modifier keeps its row";
    EXPECT_EQ(LabelText(*rows[1], "terrain-modifier-row-name"), "Hills");
    EXPECT_TRUE(IsDim(*rows[1]));

    Undo.Undo();
    EXPECT_TRUE(World.IsComponentEnabled(Hills, volume));
    rows = Rows(*panel);
    ASSERT_EQ(rows.size(), 4u);
    EXPECT_TRUE(NoPartFades(*rows[1])) << "undo builds the list again";

    Undo.Redo();
    EXPECT_FALSE(World.IsComponentEnabled(Hills, volume));
    rows = Rows(*panel);
    ASSERT_EQ(rows.size(), 4u);
    EXPECT_TRUE(IsDim(*rows[1]));
}

TEST_F(TerrainPanelTests, APressOnARowSelectsItsEntity)
{
    AuthorIsland();
    TerrainPanel* panel = Show();
    if (!panel)
        GTEST_SKIP() << "no Vulkan device";

    ASSERT_EQ(Rows(*panel).size(), 4u);
    Press(*panel, 2);
    EXPECT_EQ(Selected, Green);

    const std::vector<TerrainModifierRow*> rows = Rows(*panel);
    ASSERT_EQ(rows.size(), 4u);
    for (size_t index = 0; index < rows.size(); ++index)
        EXPECT_EQ(rows[index]->HasClass("selected"), index == 2) << "row " << index;
    EXPECT_EQ(LabelText(*panel, "terrain-panel-title"), "Modifiers of Island")
        << "selecting a modifier keeps the terrain shown";
}

// A double-click on a row selects the modifier and frames it, as a double-click on a Hierarchy row does.
TEST_F(TerrainPanelTests, ADoubleClickOnARowSelectsAndFramesItsEntity)
{
    AuthorIsland();
    TerrainPanel* panel = Show();
    if (!panel)
        GTEST_SKIP() << "no Vulkan device";

    ASSERT_EQ(Rows(*panel).size(), 4u);
    Press(*panel, 1);
    EXPECT_FALSE(Framed.IsValid()) << "one press selects and does not frame";
    Press(*panel, 1);
    EXPECT_EQ(Framed, Hills);
    EXPECT_EQ(Selected, Hills);
}

// The list binds its rows again in place: a switch and a new order keep every row and show the new state.
TEST_F(TerrainPanelTests, AnEditBindsTheRowsAgainInPlace)
{
    AuthorIsland();
    TerrainPanel* panel = Show();
    if (!panel)
        GTEST_SKIP() << "no Vulkan device";
    const std::vector<TerrainModifierRow*> before = Rows(*panel);
    ASSERT_EQ(before.size(), 4u);

    auto* dot = dynamic_cast<EnableDot*>(FindByClass(*before[1], "terrain-modifier-row-switch"));
    ASSERT_NE(dot, nullptr);
    dot->SetChecked(false);
    const std::vector<TerrainModifierRow*> switched = Rows(*panel);
    EXPECT_EQ(switched, before) << "a switch keeps every row";
    EXPECT_TRUE(IsDim(*switched[1]));

    World.GetComponentForWrite<Components::TerrainModifierVolume>(Ground)->Priority = 50.0f;
    Notifications.NotifyComponentCommit<Components::TerrainModifierVolume>(&World, Ground);
    const std::vector<TerrainModifierRow*> moved = Rows(*panel);
    EXPECT_EQ(moved, before) << "a new order keeps every row";
    EXPECT_EQ(LabelText(*moved[1], "terrain-modifier-row-name"), "Ground") << "the ground now applies after the hills";
    EXPECT_TRUE(IsDim(*moved[2])) << "the switched-off hills moved down with their state";
}

// A scene load and a script move a modifier with no editor notification; the bake gathers again and the list
// follows its new revision.
TEST_F(TerrainPanelTests, TheListFollowsANewBakeRevisionWithoutANotification)
{
    AuthorIsland();
    TerrainPanel* panel = Show();
    if (!panel)
        GTEST_SKIP() << "no Vulkan device";
    ASSERT_EQ(Rows(*panel).size(), 4u);

    World.GetComponentForWrite<Components::WorldTransform>(Hills)->Position.X = 5000.0f;
    panel->Refresh();
    EXPECT_EQ(Rows(*panel).size(), 4u) << "no notification and no new revision: the list stays";

    ++BakeRevision;
    panel->Refresh();
    const std::vector<TerrainModifierRow*> rows = Rows(*panel);
    ASSERT_EQ(rows.size(), 3u) << "the moved area no longer reaches the island";
    for (TerrainModifierRow* row : rows)
        EXPECT_NE(LabelText(*row, "terrain-modifier-row-name"), "Hills");
}

// As the panel gets narrow, a row hides whole parts: the effects first, then the shape's word. The shape's icon and
// a long name stay, and no part overlaps another or reaches past the row.
TEST_F(TerrainPanelTests, ANarrowPanelHidesTheEffectsFirstThenTheShapesWord)
{
    AuthorIsland();
    *World.GetComponentForWrite<Components::Name>(Green) =
        Components::MakeName("Village Green and the Old Mill Pond Embankment");
    struct Width
    {
        float Panel;
        bool Effects;
        bool ShapeWord;
    };
    for (const Width width : {Width{384.0f, true, true}, Width{300.0f, false, true}, Width{238.0f, false, false}})
    {
        TerrainPanel* panel = Show(width.Panel);
        if (!panel)
            GTEST_SKIP() << "no Vulkan device";
        const std::vector<TerrainModifierRow*> rows = Rows(*panel);
        ASSERT_EQ(rows.size(), 4u);
        const float listWidth = List(*panel).GetViewportWidth();
        ASSERT_GT(listWidth, 0.0f);
        for (size_t index = 0; index < rows.size(); ++index)
        {
            SCOPED_TRACE("panel " + std::to_string(width.Panel) + " px, row " + std::to_string(index));
            TerrainModifierRow& row = *rows[index];
            UIElement* name = FindByClass(row, "terrain-modifier-row-name");
            UIElement* column = FindByClass(row, "terrain-modifier-row-shape-column");
            UIElement* icon = FindByClass(row, "terrain-modifier-row-shape-icon");
            UIElement* word = FindByClass(row, "terrain-modifier-row-shape");
            UIElement* effects = FindByClass(row, "terrain-modifier-row-effects");
            EXPECT_LE(row.GetLayoutWidth(), listWidth + 0.5f) << "the row is wider than the list";
            EXPECT_EQ(effects->HasClass("hidden"), !width.Effects);
            EXPECT_EQ(word->HasClass("hidden"), !width.ShapeWord);
            EXPECT_FALSE(icon->HasClass("hidden"));
            EXPECT_NEAR(icon->GetLayoutWidth(), 16.0f, 0.5f);
            EXPECT_GE(name->GetLayoutWidth(), 80.0f - 0.5f);
            EXPECT_LE(name->GetLayoutX() + name->GetLayoutWidth(), column->GetLayoutX() + 0.5f);
            float right = column->GetLayoutX() + column->GetLayoutWidth();
            if (width.Effects)
            {
                EXPECT_LE(right, effects->GetLayoutX() + 0.5f);
                right = effects->GetLayoutX() + effects->GetLayoutWidth();
            }
            // Layout x is in the panel's space, so the row's own x is its left edge.
            EXPECT_LE(right, row.GetLayoutX() + row.GetLayoutWidth() + 0.5f) << "a part reaches past the row";
        }
    }
}

// A part shows only while the name keeps 96 px beside it, by the widths the row's sheet gives the parts. The test
// finds each threshold from a wide layout and lays the panel out 1 px each side of it, so a width in the sheet that
// the row does not follow fails here.
TEST_F(TerrainPanelTests, APartShowsOnlyWhileTheNameKeepsItsWidth)
{
    constexpr float kNameWidthBesideParts = 96.0f;
    constexpr float kWidePanel = 480.0f;
    AuthorIsland();
    TerrainPanel* wide = Show(kWidePanel);
    if (!wide)
        GTEST_SKIP() << "no Vulkan device";
    std::vector<TerrainModifierRow*> rows = Rows(*wide);
    ASSERT_EQ(rows.size(), 4u);
    TerrainModifierRow& wideRow = *rows.front();
    UIElement* wideColumn = FindByClass(wideRow, "terrain-modifier-row-shape-column");
    UIElement* wideEffects = FindByClass(wideRow, "terrain-modifier-row-effects");
    ASSERT_FALSE(wideEffects->HasClass("hidden")) << "a wide panel shows every part";
    // The list's own parts (its scroll bar) make the panel wider than a row.
    const float panelOverRow = kWidePanel - wideRow.GetLayoutWidth();
    const float effectsRowWidth =
        wideRow.GetLayoutWidth() - FindByClass(wideRow, "terrain-modifier-row-name")->GetLayoutWidth() +
        kNameWidthBesideParts;
    const float effectsShare = wideEffects->GetLayoutX() + wideEffects->GetLayoutWidth() -
                               (wideColumn->GetLayoutX() + wideColumn->GetLayoutWidth());
    const float shapeWordRowWidth = effectsRowWidth - effectsShare;

    struct Width
    {
        float Row;
        bool Effects;
        bool ShapeWord;
    };
    for (const Width width : {Width{effectsRowWidth + 1.0f, true, true}, Width{effectsRowWidth - 1.0f, false, true},
                              Width{shapeWordRowWidth + 1.0f, false, true},
                              Width{shapeWordRowWidth - 1.0f, false, false}})
    {
        const float panelWidth = std::round(width.Row + panelOverRow);
        SCOPED_TRACE("panel " + std::to_string(panelWidth) + " px");
        TerrainPanel* panel = Show(panelWidth);
        rows = Rows(*panel);
        ASSERT_EQ(rows.size(), 4u);
        TerrainModifierRow& row = *rows.front();
        EXPECT_EQ(FindByClass(row, "terrain-modifier-row-effects")->HasClass("hidden"), !width.Effects);
        EXPECT_EQ(FindByClass(row, "terrain-modifier-row-shape")->HasClass("hidden"), !width.ShapeWord);
        EXPECT_GE(FindByClass(row, "terrain-modifier-row-name")->GetLayoutWidth(), kNameWidthBesideParts - 1.5f);
    }
}

// A modifier the bake skips while its switch is on is dim, shows the skip mark and the word Skipped where its shape
// is, and its tooltip keeps the shape and says why.
TEST_F(TerrainPanelTests, ARowTheBakeSkipsIsDimAndSaysWhy)
{
    TerrainECS::TerrainModifierStackEntry entry;
    entry.Entity = CreateVolume("Road", Components::TerrainVolumeShape::SplinePath, 0.0f, 0.0f);
    entry.Component = ECS::GetComponentTypeId<Components::TerrainModifierVolume>();
    entry.Shape = Components::TerrainVolumeShape::SplinePath;
    entry.Skip = TerrainECS::TerrainModifierSkip::SplineOff;
    TerrainModifierRow row([](const TerrainModifierRow&, bool) {});
    row.Show(TerrainModifierRow::Describe(World, entry));
    UIElement* icon = FindByClass(row, "terrain-modifier-row-shape-icon");
    EXPECT_TRUE(IsDim(row));
    EXPECT_EQ(row.GetTooltip(), "Spline Path\nSkipped: its spline is off.") << "the tooltip does not repeat the name";
    EXPECT_EQ(LabelText(row, "terrain-modifier-row-shape"), "Skipped");
    EXPECT_TRUE(icon->HasClass("terrain-modifier-row-skipped-icon"));
    EXPECT_FALSE(icon->HasClass(kPartOffClass)) << "the skip mark does not fade";
    EXPECT_FALSE(icon->HasClass("dropdown-icon--terrain-shape-spline-path")) << "no shape's icon beside Skipped";

    entry.Skip = TerrainECS::TerrainModifierSkip::None;
    row.Show(TerrainModifierRow::Describe(World, entry));
    EXPECT_TRUE(NoPartFades(row));
    EXPECT_EQ(row.GetTooltip(), "Spline Path") << "the shape is always in the tooltip";
    EXPECT_EQ(LabelText(row, "terrain-modifier-row-shape"), "Spline Path");
    EXPECT_TRUE(icon->HasClass("dropdown-icon--terrain-shape-spline-path"));
    EXPECT_FALSE(icon->HasClass("terrain-modifier-row-skipped-icon"));
}

// A skipped row shows the skip mark in place of the shape's icon at every width, with the word Skipped while the
// row has room for the word. The name and the word fade; the mark keeps full opacity and a tint of its own.
TEST_F(TerrainPanelTests, ASkippedRowShowsItsMarkAtEveryWidth)
{
    AuthorIsland();
    CreateVolume("Lake Shore", Components::TerrainVolumeShape::Circle, 1.0f, 0.0f);
    struct Width
    {
        float Panel;
        bool ShapeWord;
    };
    for (const Width width : {Width{384.0f, true}, Width{300.0f, true}, Width{238.0f, false}})
    {
        SCOPED_TRACE("panel " + std::to_string(width.Panel) + " px");
        TerrainPanel* panel = Show(width.Panel);
        if (!panel)
            GTEST_SKIP() << "no Vulkan device";
        const std::vector<TerrainModifierRow*> rows = Rows(*panel);
        ASSERT_EQ(rows.size(), 5u);
        TerrainModifierRow& skipped = *rows[2];
        ASSERT_EQ(LabelText(skipped, "terrain-modifier-row-name"), "Lake Shore");
        EXPECT_TRUE(IsDim(skipped));
        UIElement* icon = FindByClass(skipped, "terrain-modifier-row-shape-icon");
        EXPECT_TRUE(icon->HasClass("terrain-modifier-row-skipped-icon"));
        EXPECT_FALSE(icon->HasClass("dropdown-icon--terrain-shape-circle"));
        EXPECT_FALSE(icon->HasClass("hidden"));
        EXPECT_LT(FindByClass(skipped, "terrain-modifier-row-name")->GetResolvedStyle().Visual.LocalOpacity, 1.0f);
        EXPECT_FLOAT_EQ(icon->GetResolvedStyle().Visual.LocalOpacity, 1.0f) << "the skip mark does not fade";
        const BackgroundImageStyle& mark = icon->GetResolvedStyle().Visual.BackgroundImage;
        const BackgroundImageStyle& shape =
            FindByClass(*rows[0], "terrain-modifier-row-shape-icon")->GetResolvedStyle().Visual.BackgroundImage;
        ASSERT_TRUE(mark.HasTint && shape.HasTint);
        EXPECT_NE(mark.Tint, shape.Tint) << "the skip mark has the shape icons' tint";
        EXPECT_EQ(LabelText(skipped, "terrain-modifier-row-shape"), "Skipped");
        EXPECT_EQ(FindByClass(skipped, "terrain-modifier-row-shape")->HasClass("hidden"), !width.ShapeWord);
        EXPECT_NE(skipped.GetTooltip().find("Circle\nSkipped: "), std::string::npos) << skipped.GetTooltip();
    }
}

// The word Skipped has no tooltip of its own, so the pointer on it shows why the bake skips the row.
TEST_F(TerrainPanelTests, ThePointerOnSkippedShowsTheReason)
{
    TerrainECS::TerrainModifierStackEntry entry;
    entry.Entity = CreateVolume("Crater", Components::TerrainVolumeShape::Global, 0.0f, 0.0f);
    entry.Component = ECS::GetComponentTypeId<Components::TerrainModifierVolume>();
    entry.Shape = Components::TerrainVolumeShape::Global;
    entry.Skip = TerrainECS::TerrainModifierSkip::StampOnWholeTerrain;
    entry.Effects = {ECS::GetComponentTypeId<Components::TerrainStampEffect>()};
    TerrainModifierRow row([](const TerrainModifierRow&, bool) {});
    row.Show(TerrainModifierRow::Describe(World, entry));
    EXPECT_EQ(row.GetTooltip(), "Global: covers the whole terrain.\nSkipped: a Stamp needs a Circle or Rectangle shape.");
    EXPECT_EQ(LabelText(row, "terrain-modifier-row-shape"), "Skipped");
    EXPECT_TRUE(FindByClass(row, "terrain-modifier-row-shape")->GetTooltip().empty());
}

// The Effects column names the effects that are switched on and leaves out an effect that is off.
TEST_F(TerrainPanelTests, TheEffectsColumnNamesTheEffectsThatAreSwitchedOn)
{
    AuthorIsland();
    World.GetComponentForWrite<Components::TerrainPaintLayerEffect>(Green)->Enabled = false;
    TerrainPanel* panel = Show(384.0f);
    if (!panel)
        GTEST_SKIP() << "no Vulkan device";
    const std::vector<TerrainModifierRow*> rows = Rows(*panel);
    ASSERT_EQ(rows.size(), 4u);
    TerrainModifierRow& green = *rows[2];
    ASSERT_EQ(LabelText(green, "terrain-modifier-row-name"), "Village Green");
    const std::string flatten = EffectTitle(ECS::GetComponentTypeId<Components::TerrainFlattenEffect>());
    EXPECT_TRUE(NoPartFades(green));
    EXPECT_EQ(LabelText(green, "terrain-modifier-row-effects"), flatten);
    EXPECT_EQ(FindByClass(green, "terrain-modifier-row-effects")->GetTooltip(), flatten);
}

// A modifier whose effects are all switched off is skipped, and its Effects column says Effects Off, as its tooltip
// does.
TEST_F(TerrainPanelTests, ARowWhoseEffectsAreAllOffSaysEffectsOff)
{
    AuthorIsland();
    const ECS::EntityHandle shore = CreateVolume("Lake Shore", Components::TerrainVolumeShape::Circle, 1.0f, 0.0f);
    Components::TerrainFlattenEffect flatten{};
    flatten.Enabled = false;
    World.AddComponentImmediate<Components::TerrainFlattenEffect>(shore, flatten);
    TerrainPanel* panel = Show(384.0f);
    if (!panel)
        GTEST_SKIP() << "no Vulkan device";
    const std::vector<TerrainModifierRow*> rows = Rows(*panel);
    ASSERT_EQ(rows.size(), 5u);
    TerrainModifierRow& row = *rows[2];
    ASSERT_EQ(LabelText(row, "terrain-modifier-row-name"), "Lake Shore");
    EXPECT_EQ(LabelText(row, "terrain-modifier-row-effects"), "Effects Off");
    EXPECT_EQ(FindByClass(row, "terrain-modifier-row-effects")->GetTooltip(),
              "Every effect of this modifier is switched off. Switch one on in the Inspector.");
    EXPECT_EQ(row.GetTooltip(), "Circle\nSkipped: it has no effect that is switched on.");
}

// Only a modifier with no effect at all says No Effect, and its tooltip says how to add one.
TEST_F(TerrainPanelTests, ARowWithNoEffectSaysNoEffect)
{
    AuthorIsland();
    CreateVolume("Lake Shore", Components::TerrainVolumeShape::Circle, 1.0f, 0.0f);
    TerrainPanel* panel = Show(384.0f);
    if (!panel)
        GTEST_SKIP() << "no Vulkan device";
    const std::vector<TerrainModifierRow*> rows = Rows(*panel);
    ASSERT_EQ(rows.size(), 5u);
    TerrainModifierRow& row = *rows[2];
    ASSERT_EQ(LabelText(row, "terrain-modifier-row-name"), "Lake Shore");
    EXPECT_EQ(LabelText(row, "terrain-modifier-row-effects"), "No Effect");
    EXPECT_EQ(FindByClass(row, "terrain-modifier-row-effects")->GetTooltip(),
              "This modifier has no effects yet. Add one with Add Effect in the Inspector.");
}

// A switched-off row says that it is off.
TEST_F(TerrainPanelTests, ASwitchedOffRowSaysItIsOff)
{
    TerrainECS::TerrainModifierStackEntry entry;
    entry.Entity = CreateVolume("Pond", Components::TerrainVolumeShape::Rectangle, 0.0f, 0.0f);
    entry.Component = ECS::GetComponentTypeId<Components::TerrainModifierVolume>();
    entry.Shape = Components::TerrainVolumeShape::Rectangle;
    entry.Enabled = false;
    TerrainModifierRow row([](const TerrainModifierRow&, bool) {});
    row.Show(TerrainModifierRow::Describe(World, entry));
    EXPECT_TRUE(IsDim(row));
    EXPECT_EQ(row.GetTooltip(), "Rectangle\nOff: the terrain is made without it.");
}

// A switched-off row reads as off whether it is selected or not: each part but the switch takes one opacity, and
// the switch keeps its own look. The texts keep the colors of a row that is on, so the step between them stays.
TEST_F(TerrainPanelTests, ASwitchedOffRowIsDimWhetherItIsSelectedOrNot)
{
    AuthorIsland();
    TerrainPanel* panel = Show();
    if (!panel)
        GTEST_SKIP() << "no Vulkan device";
    std::vector<TerrainModifierRow*> rows = Rows(*panel);
    ASSERT_EQ(rows.size(), 4u);
    dynamic_cast<EnableDot*>(FindByClass(*rows[1], "terrain-modifier-row-switch"))->SetChecked(false);

    for (const bool selected : {false, true})
    {
        SCOPED_TRACE(selected ? "selected" : "not selected");
        if (selected)
            Press(*panel, 1);
        rows = Rows(*panel);
        TerrainModifierRow& on = *rows[0];
        TerrainModifierRow& off = *rows[1];
        ASSERT_EQ(off.HasClass("selected"), selected);
        EXPECT_TRUE(IsDim(off));
        for (const char* part : {"terrain-modifier-row-name", "terrain-modifier-row-shape-icon",
                                 "terrain-modifier-row-shape", "terrain-modifier-row-effects"})
        {
            const float offOpacity = FindByClass(off, part)->GetResolvedStyle().Visual.LocalOpacity;
            EXPECT_GT(offOpacity, 0.0f) << part;
            EXPECT_LT(offOpacity, 1.0f) << part;
            EXPECT_FLOAT_EQ(FindByClass(on, part)->GetResolvedStyle().Visual.LocalOpacity, 1.0f) << part;
        }
        UIElement* dot = FindByClass(off, "terrain-modifier-row-switch");
        EXPECT_EQ(dot->GetParent(), &off) << "the switch is outside the faded content";
        EXPECT_FLOAT_EQ(dot->GetResolvedStyle().Visual.LocalOpacity, 1.0f);
        EXPECT_FLOAT_EQ(off.GetResolvedStyle().Visual.LocalOpacity, 1.0f) << "a faded row fades its switch too";
        for (const char* part : {"terrain-modifier-row-name", "terrain-modifier-row-shape", "terrain-modifier-row-effects"})
        {
            EXPECT_EQ(FindByClass(off, part)->GetResolvedStyle().Visual.Color,
                      FindByClass(on, part)->GetResolvedStyle().Visual.Color)
                << part << " has a color of its own on the dim row";
        }
    }
}

// Every shape the row can show has an icon: the class Describe gives it has a rule in the editor's sheet of option
// icons, and the rule names a file that exists. A new shape without an icon fails here.
TEST_F(TerrainPanelTests, EveryShapeHasAnIcon)
{
    const std::string sheet = ReadFile(std::filesystem::path(GE_EDITOR_SOURCE_DIR) / kOptionIconSheet);
    ASSERT_FALSE(sheet.empty()) << kOptionIconSheet << " did not read";
    std::vector<TerrainECS::TerrainModifierStackEntry> entries;
    for (const Components::TerrainVolumeShape shape : EveryVolumeShape())
        entries.push_back(VolumeEntry(shape));
    for (const TerrainECS::TerrainModifierStackKind kind :
         {TerrainECS::TerrainModifierStackKind::HandSculpt, TerrainECS::TerrainModifierStackKind::HandPaint,
          TerrainECS::TerrainModifierStackKind::HandColor})
    {
        entries.push_back(VolumeEntry(Components::TerrainVolumeShape::Circle));
        entries.back().Kind = kind;
    }
    entries.push_back(VolumeEntry(Components::TerrainVolumeShape::Global));
    entries.back().BaseRelief = true;

    std::set<std::string> words;
    std::set<std::string> icons;
    std::set<std::string> pairs;
    for (const TerrainECS::TerrainModifierStackEntry& entry : entries)
    {
        const TerrainModifierRowText text = TerrainModifierRow::Describe(World, entry);
        SCOPED_TRACE(text.Shape);
        ASSERT_FALSE(text.ShapeIconClass.empty()) << "the shape has no icon";
        words.insert(text.Shape);
        icons.insert(text.ShapeIconClass);
        pairs.insert(text.Shape + " " + text.ShapeIconClass);
        const std::regex rule("\\." + text.ShapeIconClass + R"RX( \{\s*background-image: url\("editor:([^"]+)"\);)RX");
        std::smatch match;
        ASSERT_TRUE(std::regex_search(sheet, match, rule))
            << text.ShapeIconClass << " has no image in " << kOptionIconSheet;
        EXPECT_TRUE(std::filesystem::exists(std::filesystem::path(GE_EDITOR_SOURCE_DIR) / "Assets" / match[1].str()))
            << match[1].str() << " does not exist";
    }
    EXPECT_EQ(icons.size(), words.size()) << "two shapes share an icon";
    EXPECT_EQ(pairs.size(), words.size()) << "a shape has two icons";
}

// An area painted with the Terrain Brush is named Painted, with the brush's icon, and its tooltip says what it is.
TEST_F(TerrainPanelTests, ABrushedShapeIsNamedPainted)
{
    for (const TerrainECS::TerrainModifierStackKind kind :
         {TerrainECS::TerrainModifierStackKind::HandSculpt, TerrainECS::TerrainModifierStackKind::HandPaint,
          TerrainECS::TerrainModifierStackKind::HandColor})
    {
        TerrainECS::TerrainModifierStackEntry entry = VolumeEntry(Components::TerrainVolumeShape::Circle);
        entry.Kind = kind;
        const TerrainModifierRowText text = TerrainModifierRow::Describe(World, entry);
        EXPECT_EQ(text.Shape, "Painted");
        EXPECT_EQ(text.ShapeIconClass, "dropdown-icon--terrain-shape-painted");
        EXPECT_EQ(text.ShapeTooltip, "Painted: the area that the strokes of your Terrain Brush cover.");
    }
}

// A Generated noise that another one replaces names the base, the entity a user changes.
TEST_F(TerrainPanelTests, ASkippedNoiseNamesTheBase)
{
    const ECS::EntityHandle base = CreateVolume("Hills: Rolling", Components::TerrainVolumeShape::Global, 10.0f, 0.0f);
    Components::TerrainNoiseEffect noise{};
    noise.Mode = Components::TerrainNoiseMode::Generated;
    World.AddComponentImmediate<Components::TerrainNoiseEffect>(base, noise);
    TerrainECS::TerrainModifierStackEntry entry;
    entry.Entity = CreateVolume("Hills: Ridged", Components::TerrainVolumeShape::Global, 0.0f, 0.0f);
    entry.Component = ECS::GetComponentTypeId<Components::TerrainModifierVolume>();
    entry.Shape = Components::TerrainVolumeShape::Global;
    entry.Skip = TerrainECS::TerrainModifierSkip::BaseElsewhere;
    EXPECT_EQ(TerrainModifierRow::Describe(World, entry).SkipReason,
              "Skipped: \"Hills: Rolling\" is the base. Only one Global Noise is used.");
}

// The base is not a modifier of the stack: its row says Base where a modifier names its shape.
TEST_F(TerrainPanelTests, TheBaseRowIsMarkedBase)
{
    TerrainECS::TerrainModifierStackEntry entry;
    entry.Entity = CreateVolume("Hills", Components::TerrainVolumeShape::Global, 0.0f, 0.0f);
    entry.Component = ECS::GetComponentTypeId<Components::TerrainModifierVolume>();
    entry.Shape = Components::TerrainVolumeShape::Global;
    entry.BaseRelief = true;
    entry.Effects.push_back(ECS::GetComponentTypeId<Components::TerrainNoiseEffect>());
    const TerrainModifierRowText text = TerrainModifierRow::Describe(World, entry);
    EXPECT_EQ(text.Shape, "Base");
    EXPECT_EQ(text.ShapeTooltip, "Base: the ground of this terrain, applied before every other modifier.");
    EXPECT_EQ(text.Effects, EffectTitle(ECS::GetComponentTypeId<Components::TerrainNoiseEffect>()));
}

// A Global modifier reaches every terrain except a planet, so its switch acts on each of them, and its tooltip says so.
TEST_F(TerrainPanelTests, TheSwitchOfAGlobalRowSaysItActsOnEveryTerrain)
{
    TerrainECS::TerrainModifierStackEntry entry;
    entry.Entity = CreateVolume("Ground", Components::TerrainVolumeShape::Global, 0.0f, 0.0f);
    entry.Component = ECS::GetComponentTypeId<Components::TerrainModifierVolume>();
    entry.Shape = Components::TerrainVolumeShape::Global;
    EXPECT_NE(TerrainModifierRow::Describe(World, entry).SwitchTooltip.find("for every terrain it reaches"), std::string::npos);

    entry.Shape = Components::TerrainVolumeShape::Circle;
    EXPECT_EQ(TerrainModifierRow::Describe(World, entry).SwitchTooltip.find("for every terrain it reaches"), std::string::npos);
}

TEST_F(TerrainPanelTests, TheEmptyTextNamesTheNextStep)
{
    TerrainPanel* panel = Show();
    if (!panel)
        GTEST_SKIP() << "no Vulkan device";
    EXPECT_EQ(LabelText(*panel, "terrain-panel-title"), "No terrain");
    EXPECT_EQ(LabelText(*panel, "terrain-panel-empty").rfind("This scene has no terrain.", 0), 0u);
    EXPECT_TRUE(FindByClass(*panel, "terrain-panel-order-hint")->HasClass("hidden"));

    CreateTerrain("Island", 0.0f);
    NotifyWorldStructure(&Notifications, &World);
    Pump();
    EXPECT_EQ(LabelText(*panel, "terrain-panel-title"), "Modifiers of Island");
    EXPECT_EQ(LabelText(*panel, "terrain-panel-empty").rfind("No modifier reaches this terrain.", 0), 0u);
    EXPECT_TRUE(Rows(*panel).empty());
}

TEST_F(TerrainPanelTests, SeveralTerrainsGiveAPickerAndThePanelFollowsTheSelectedTerrain)
{
    AuthorIsland();
    const ECS::EntityHandle coast = CreateTerrain("Coast", 1000.0f);
    CreateVolume("Shore", Components::TerrainVolumeShape::Circle, 0.0f, 1000.0f);
    TerrainPanel* panel = Show();
    if (!panel)
        GTEST_SKIP() << "no Vulkan device";

    auto* picker = dynamic_cast<Dropdown*>(FindByClass(*panel, "terrain-panel-picker"));
    ASSERT_NE(picker, nullptr);
    EXPECT_FALSE(picker->HasClass("hidden"));
    EXPECT_EQ(picker->GetSelectedLabel(), "Island");
    EXPECT_EQ(Rows(*panel).size(), 4u);

    Selected = coast;
    panel->Refresh();
    EXPECT_EQ(picker->GetSelectedLabel(), "Coast");
    std::vector<TerrainModifierRow*> rows = Rows(*panel);
    ASSERT_EQ(rows.size(), 2u) << "the coast takes its own circle and the world-wide ground";
    EXPECT_EQ(LabelText(*rows[0], "terrain-modifier-row-name"), "Shore");
    EXPECT_EQ(LabelText(*rows[1], "terrain-modifier-row-name"), "Ground");

    picker->SetSelectedIndex(0);
    rows = Rows(*panel);
    EXPECT_EQ(picker->GetSelectedLabel(), "Island");
    EXPECT_EQ(rows.size(), 4u) << "the picker shows the picked terrain";
}

// A volume whose flatten makes a wall too steep for the terrain shows the warning mark after its name, and the mark's
// tooltip and the row's give the fix. The row does not fade: the volume still applies. With no wall, no mark.
TEST_F(TerrainPanelTests, AVolumeThatMakesASteepWallShowsTheWarningMark)
{
    const bool ownsService = !TerrainECS::TerrainService::IsInitialized();
    if (ownsService)
        TerrainECS::TerrainService::Initialize();
    TerrainECS::TiledTerrainConfig config{};
    config.WorldSizeX = 1024.0f;
    config.WorldSizeZ = 1024.0f;
    const TerrainECS::TiledTerrainHandle handle = TerrainECS::TerrainService::Get().CreateTiledTerrain(config);
    Components::Terrain terrain{};
    terrain.TiledTerrainHandle = handle.Index;
    terrain.TiledTerrainGeneration = handle.Generation;
    World.AddComponentImmediate<Components::Terrain>(World.CreateEntity(), terrain);

    TerrainECS::TerrainModifierStackEntry entry = VolumeEntry(Components::TerrainVolumeShape::SplinePath);
    entry.Entity = CreateVolume("Longwater Bed", Components::TerrainVolumeShape::SplinePath, 0.0f, 0.0f);
    TerrainECS::FlattenWall wall;
    wall.Volume = entry.Entity;
    wall.SplineShape = true;
    wall.DropMeters = 346.0f;
    wall.RampMeters = 9.0f;
    wall.SlopeDegrees = 89.0f;
    wall.FalloffNeededMeters = 140.0f;
    TerrainECS::TiledTerrainData& tiled = *TerrainECS::TerrainService::Get().GetTiledTerrainData(handle);
    TerrainECS::TerrainModifierSystemTestAccess::StoreFlattenWalls(tiled, {wall});

    TerrainModifierRow row([](const TerrainModifierRow&, bool) {});
    TerrainModifierRowText text = TerrainModifierRow::Describe(World, entry);
    EXPECT_EQ(text.WallWarning, TerrainECS::DescribeFlattenWall(wall));
    row.Show(text);
    UIElement* mark = FindByClass(row, "terrain-modifier-row-wall-mark");
    ASSERT_NE(mark, nullptr);
    EXPECT_FALSE(mark->HasClass("hidden"));
    EXPECT_EQ(mark->GetTooltip(), text.WallWarning);
    EXPECT_EQ(row.GetTooltip(), "Spline Path\n" + text.WallWarning);
    EXPECT_TRUE(NoPartFades(row));

    TerrainECS::TerrainModifierSystemTestAccess::StoreFlattenWalls(tiled, {});
    text = TerrainModifierRow::Describe(World, entry);
    EXPECT_TRUE(text.WallWarning.empty());
    row.Show(text);
    EXPECT_TRUE(mark->HasClass("hidden"));
    EXPECT_EQ(row.GetTooltip(), "Spline Path");

    TerrainECS::TerrainService::Get().DestroyTiledTerrain(handle);
    if (ownsService)
        TerrainECS::TerrainService::Shutdown();
}

namespace
{
// A tiled set that holds the walls of the test's volumes, on the terrain service; made, and shut down, by the scope
// when no other test made the service.
class ScopedWallSet
{
  public:
    ScopedWallSet()
        : m_OwnsService(!TerrainECS::TerrainService::IsInitialized())
    {
        if (m_OwnsService)
            TerrainECS::TerrainService::Initialize();
        TerrainECS::TiledTerrainConfig config{};
        config.WorldSizeX = 1024.0f;
        config.WorldSizeZ = 1024.0f;
        Handle = TerrainECS::TerrainService::Get().CreateTiledTerrain(config);
    }
    ~ScopedWallSet()
    {
        TerrainECS::TerrainService::Get().DestroyTiledTerrain(Handle);
        if (m_OwnsService)
            TerrainECS::TerrainService::Shutdown();
    }
    ScopedWallSet(const ScopedWallSet&) = delete;
    ScopedWallSet& operator=(const ScopedWallSet&) = delete;

    TerrainECS::TiledTerrainHandle Handle{};

  private:
    bool m_OwnsService = false;
};
} // namespace

// A row with the wall mark keeps its columns in line with the rows that have none, at the default width and at narrow
// ones: its name gives up the mark's width first, and a long name is cut before the mark.
TEST_F(TerrainPanelTests, ARowWithTheWallMarkKeepsItsColumnsInLineWithTheOtherRows)
{
    AuthorIsland();
    *World.GetComponentForWrite<Components::Name>(Green) =
        Components::MakeName("Village Green and the Old Mill Pond Embankment");
    ScopedWallSet set;
    Components::Terrain* island = World.GetComponentForWrite<Components::Terrain>(Island);
    island->TiledTerrainHandle = set.Handle.Index;
    island->TiledTerrainGeneration = set.Handle.Generation;
    TerrainECS::FlattenWall wall;
    wall.Volume = Green;
    wall.DropMeters = 346.0f;
    wall.RampMeters = 9.0f;
    wall.SlopeDegrees = 89.0f;
    wall.FalloffNeededMeters = 140.0f;
    TerrainECS::TerrainModifierSystemTestAccess::StoreFlattenWalls(*TerrainECS::TerrainService::Get().GetTiledTerrainData(set.Handle), {wall});

    for (const float width : {360.0f, 300.0f, 238.0f})
    {
        SCOPED_TRACE("panel " + std::to_string(width) + " px");
        TerrainPanel* panel = Show(width);
        if (!panel)
            GTEST_SKIP() << "no Vulkan device";
        const std::vector<TerrainModifierRow*> rows = Rows(*panel);
        ASSERT_EQ(rows.size(), 4u);
        UIElement* firstColumn = FindByClass(*rows.front(), "terrain-modifier-row-shape-column");
        UIElement* firstEffects = FindByClass(*rows.front(), "terrain-modifier-row-effects");
        std::size_t marked = 0;
        for (TerrainModifierRow* row : rows)
        {
            const std::string name = LabelText(*row, "terrain-modifier-row-name");
            SCOPED_TRACE(name);
            UIElement* column = FindByClass(*row, "terrain-modifier-row-shape-column");
            UIElement* effects = FindByClass(*row, "terrain-modifier-row-effects");
            EXPECT_NEAR(column->GetLayoutX(), firstColumn->GetLayoutX(), 0.5f) << "the shape column is out of line";
            EXPECT_EQ(effects->HasClass("hidden"), firstEffects->HasClass("hidden"));
            if (!effects->HasClass("hidden"))
                EXPECT_NEAR(effects->GetLayoutX(), firstEffects->GetLayoutX(), 0.5f) << "the effects are out of line";
            UIElement* mark = FindByClass(*row, "terrain-modifier-row-wall-mark");
            if (mark->HasClass("hidden"))
                continue;
            ++marked;
            UIElement* label = FindByClass(*row, "terrain-modifier-row-name");
            EXPECT_NEAR(mark->GetLayoutWidth(), 16.0f, 0.5f);
            EXPECT_LE(label->GetLayoutX() + label->GetLayoutWidth(), mark->GetLayoutX() + 0.5f)
                << "the name runs under the mark";
            EXPECT_LE(mark->GetLayoutX() + mark->GetLayoutWidth(), column->GetLayoutX() + 0.5f)
                << "the mark runs into the shape column";
            EXPECT_LT(label->GetLayoutWidth(), 240.0f) << "the long name is not cut";
        }
        EXPECT_EQ(marked, 1u);
    }
}

// A new measure of the walls binds the rows in view again for their marks and does not read the list again: a moved
// area that no notification and no bake revision reported keeps its row, the selection stays, and the measured
// volume's row shows the mark.
TEST_F(TerrainPanelTests, ANewMeasureOfTheWallsBindsTheMarksWithoutReadingTheListAgain)
{
    AuthorIsland();
    ScopedWallSet set;
    Components::Terrain* island = World.GetComponentForWrite<Components::Terrain>(Island);
    island->TiledTerrainHandle = set.Handle.Index;
    island->TiledTerrainGeneration = set.Handle.Generation;
    Selected = Green;
    TerrainPanel* panel = Show();
    if (!panel)
        GTEST_SKIP() << "no Vulkan device";
    std::vector<TerrainModifierRow*> rows = Rows(*panel);
    ASSERT_EQ(rows.size(), 4u);
    ASSERT_TRUE(FindByClass(*rows[2], "terrain-modifier-row-wall-mark")->HasClass("hidden"));

    World.GetComponentForWrite<Components::WorldTransform>(Hills)->Position.X = 5000.0f;
    TerrainECS::FlattenWall wall;
    wall.Volume = Green;
    wall.DropMeters = 346.0f;
    wall.RampMeters = 9.0f;
    wall.SlopeDegrees = 89.0f;
    wall.FalloffNeededMeters = 140.0f;
    TerrainECS::TerrainModifierSystemTestAccess::StoreFlattenWalls(*TerrainECS::TerrainService::Get().GetTiledTerrainData(set.Handle), {wall});
    ++WallRevision;
    panel->Refresh();
    rows = Rows(*panel);
    ASSERT_EQ(rows.size(), 4u) << "the new measure read the list again";
    EXPECT_EQ(LabelText(*rows[2], "terrain-modifier-row-name"), "Village Green");
    EXPECT_FALSE(FindByClass(*rows[2], "terrain-modifier-row-wall-mark")->HasClass("hidden"));
    EXPECT_TRUE(rows[2]->HasClass("selected")) << "the new measure dropped the selection";
}

} // namespace GameEngine::Editor
