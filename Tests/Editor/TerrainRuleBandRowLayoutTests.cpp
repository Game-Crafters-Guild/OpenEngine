// A condition's band in an Inspector 384 and 360 px wide over the editor stylesheets: the High field
// is inside its row and the weight strip has the slider track's width. The panel chrome is not built,
// so the rows are wider than in the editor.
#include <gtest/gtest.h>

#include "InspectorLayoutFixture.h"
#include "Inspectors/InspectorComponent/InspectorComponentSection.h"
#include "InspectorRegistry.h"
#include "Terrain/TerrainRule/TerrainRuleRows.h"

#include "Components/Terrain/TerrainModifierEffects.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "TerrainECS/TerrainDefaultSurfaceRules.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ReorderableSectionList.h"
#include "UI/Controls/Slider.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <memory>
#include <string>
#include <utility>

using namespace GameEngine;
using InspectorLayoutTesting::FindByClass;
using InspectorLayoutTesting::InspectorLayoutFixture;

namespace
{

// The band's high edge, a value no other field of the rule shows.
constexpr float kBandHighMeters = 75.0f;
// Layout rounds edges to whole pixels.
constexpr float kEdgeTolerancePx = 1.0f;

using EditorTesting::FindFirst;

FloatField* FindFieldShowing(UIElement& element, float value)
{
    if (auto* field = dynamic_cast<FloatField*>(&element); field && field->GetValue() == value)
        return field;
    for (const auto& child : element.GetChildren())
        if (FloatField* found = FindFieldShowing(*child, value))
            return found;
    return nullptr;
}

// The inspector row that holds `element`.
UIElement* RowOf(UIElement* element)
{
    while (element && !element->HasClass("inspector-row"))
        element = element->GetParent();
    return element;
}

// The inspector row whose label reads `text`.
UIElement* RowLabeled(UIElement& element, const std::string& text)
{
    if (auto* label = dynamic_cast<Label*>(&element); label && label->GetText() == text)
        return RowOf(label);
    for (const auto& child : element.GetChildren())
        if (UIElement* found = RowLabeled(*child, text))
            return found;
    return nullptr;
}

class TerrainRuleBandRowLayoutTest : public ::testing::TestWithParam<uint32_t>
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

    // Lays out one rule with one height condition, the rule open, in an Inspector `width` px wide.
    // Returns the panel, or null with the fixture's diagnostic.
    UIElement* LayOut(uint32_t width)
    {
        Components::TerrainSurfaceRulesEffect effect{};
        effect.RuleCount = 1;
        effect.Rules[0].ConditionCount = 1;
        effect.Rules[0].Conditions[0] = TerrainECS::HeightBandMeters(20.0f, kBandHighMeters, 10.0f);
        const ECS::EntityHandle entity = world.Create(effect).GetHandle();

        auto panel = std::make_unique<UIElement>();
        panel->AddClass("inspector-panel");
        Foldout* section = InspectorUI::AddComponentSection(panel.get(), "TerrainRuleBandRowLayout", "Surface Rules");
        InspectorContext context;
        context.Parent = section->GetContentContainer();
        context.World = &world;
        context.Entity = entity;
        context.ChangeNotifications = &notifications;
        context.Undo = &undo;
        context.RequestInspectorRefresh = [] {};
        AddTerrainSurfaceRuleRows(context, effect, ECS::EntityHandle{}, nullptr);
        auto* list = FindFirst<EditorUI::ReorderableSectionList>(*panel);
        if (auto* rule = list ? FindFirst<Foldout>(*list) : nullptr)
            rule->SetExpanded(true);

        UIElement* raw = panel.get();
        fixture.ViewportW = width;
        fixture.ExtraSheets = {"Assets/UI/theme/widgets.css", "Assets/UI/theme/slider.css",
                               "Assets/UI/inspectors/TerrainSurfaceRules/TerrainSurfaceRules.css",
                               GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Foldout.css",
                               GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/FloatField.css",
                               GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/FieldSuffix/FieldSuffix.css"};
        return fixture.Build(std::move(panel)) ? raw : nullptr;
    }

    InspectorLayoutFixture fixture;
    ECS::World world{nullptr};
    Editor::EditorChangeNotifications notifications;
    Editor::UndoRedoService undo;
};

} // namespace

TEST_P(TerrainRuleBandRowLayoutTest, TheHighEdgeFieldIsInsideItsRowAndTheStripHasTheTrackWidth)
{
    UIElement* panel = LayOut(GetParam());
    if (!panel)
        GTEST_SKIP() << fixture.Diagnostic;

    FloatField* high = FindFieldShowing(*panel, kBandHighMeters);
    ASSERT_NE(high, nullptr) << "no field shows the band's high edge";
    UIElement* highRow = RowOf(high);
    ASSERT_NE(highRow, nullptr);
    const float highRight = high->GetLayoutX() + high->GetLayoutWidth();
    const float rowRight = highRow->GetLayoutX() + highRow->GetLayoutWidth();
    EXPECT_GT(high->GetLayoutWidth(), 0.0f) << "the high edge's field has no width";
    EXPECT_LE(highRight, rowRight + kEdgeTolerancePx)
        << "the high edge's field ends at " << highRight << " px, past its row's edge at " << rowRight << " px";

    UIElement* bandRow = RowLabeled(*panel, "Band");
    ASSERT_NE(bandRow, nullptr) << "no row is labeled Band";
    Slider* band = FindFirst<Slider>(*bandRow);
    ASSERT_NE(band, nullptr) << "the Band row has no slider";
    UIElement* strip = FindByClass(panel, "terrain-rule-weight-profile");
    ASSERT_NE(strip, nullptr) << "the condition shows no weight profile strip";
    const float trackLeft = band->GetLayoutX() + band->GetTrackPaddingPx();
    const float trackWidth = band->GetLayoutWidth() - 2.0f * band->GetTrackPaddingPx();
    EXPECT_GT(strip->GetLayoutWidth(), 0.0f) << "the weight profile strip is 0 px wide";
    EXPECT_NEAR(strip->GetLayoutX(), trackLeft, kEdgeTolerancePx) << "the strip does not start under the track";
    EXPECT_NEAR(strip->GetLayoutWidth(), trackWidth, kEdgeTolerancePx) << "the strip is not as wide as the track";
}

INSTANTIATE_TEST_SUITE_P(InspectorWidths, TerrainRuleBandRowLayoutTest, ::testing::Values(384u, 360u));

namespace
{

// A height band's "No limit" and the top of the height domain with no terrain.
constexpr float kNoLimitMeters = TerrainECS::kDefaultHeightDomainMaxMeters;
constexpr float kFallbackDomainTopMeters = 256.0f;

// The band's edges edited through the Low and High rows: a typed value and a drag on the label.
class TerrainRuleBandEdgeEditTest : public ::testing::Test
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

    // Builds the rows of one rule with one height condition from `low` to `high`.
    void Build(float low, float high)
    {
        Components::TerrainSurfaceRulesEffect effect{};
        effect.RuleCount = 1;
        effect.Rules[0].ConditionCount = 1;
        effect.Rules[0].Conditions[0] = TerrainECS::HeightBandMeters(low, high, 10.0f);
        entity = world.Create(effect).GetHandle();
        InspectorContext context;
        context.Parent = &parent;
        context.World = &world;
        context.Entity = entity;
        context.ChangeNotifications = &notifications;
        context.Undo = &undo;
        context.RequestInspectorRefresh = [] {};
        AddTerrainSurfaceRuleRows(context, effect, ECS::EntityHandle{}, nullptr);
    }

    const Components::TerrainRuleCondition& Condition()
    {
        return world.GetComponent<Components::TerrainSurfaceRulesEffect>(entity)->Rules[0].Conditions[0];
    }

    Label* LabelOf(const std::string& text)
    {
        UIElement* row = RowLabeled(parent, text);
        return row ? FindFirst<Label>(*row) : nullptr;
    }

    FloatField* FieldOf(const std::string& text)
    {
        UIElement* row = RowLabeled(parent, text);
        return row ? FindFirst<FloatField>(*row) : nullptr;
    }

    // A press on `label`, a move of `deltaX` px in two steps, and the release.
    static void DragLabel(Label& label, float deltaX)
    {
        for (const auto& [id, x] : {std::pair{kEventMouseDown, 0.0f}, std::pair{kEventMouseMove, deltaX * 0.5f},
                                    std::pair{kEventMouseMove, deltaX}, std::pair{kEventMouseUp, deltaX}})
        {
            UIEvent e;
            e.Id = id;
            e.X = x;
            e.Button = 0;
            label.DispatchEvent(e);
        }
    }

    ECS::World world{nullptr};
    ECS::EntityHandle entity;
    UIElement parent{"div"};
    Editor::EditorChangeNotifications notifications;
    Editor::UndoRedoService undo;
};

} // namespace

TEST_F(TerrainRuleBandEdgeEditTest, ATypedLowEdgeIsStoredAsOneUndoStep)
{
    Build(20.0f, 75.0f);
    FloatField* low = FieldOf("Low");
    ASSERT_NE(low, nullptr);
    low->SetValue(30.0f);
    low->NotifyValueChanged();
    EXPECT_FLOAT_EQ(Condition().Min, 30.0f);
    EXPECT_FLOAT_EQ(Condition().Max, 75.0f);
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    undo.Undo();
    EXPECT_FLOAT_EQ(Condition().Min, 20.0f);
}

TEST_F(TerrainRuleBandEdgeEditTest, ATypedHighEdgeIsStoredAsOneUndoStep)
{
    Build(20.0f, 75.0f);
    FloatField* high = FieldOf("High");
    ASSERT_NE(high, nullptr);
    high->SetValue(60.0f);
    high->NotifyValueChanged();
    EXPECT_FLOAT_EQ(Condition().Min, 20.0f);
    EXPECT_FLOAT_EQ(Condition().Max, 60.0f);
    ASSERT_EQ(undo.GetUndoCount(), 1u);
}

TEST_F(TerrainRuleBandEdgeEditTest, ADragOnTheLowLabelMovesTheLowEdgeAsOneUndoStep)
{
    Build(20.0f, 75.0f);
    Label* low = LabelOf("Low");
    ASSERT_NE(low, nullptr);
    DragLabel(*low, 100.0f);
    EXPECT_GT(Condition().Min, 20.0f);
    EXPECT_FLOAT_EQ(Condition().Max, 75.0f);
    EXPECT_EQ(undo.GetUndoCount(), 1u);
}

TEST_F(TerrainRuleBandEdgeEditTest, ATypedLowAboveTheHighIsStoredAsTyped)
{
    Build(20.0f, 75.0f);
    FloatField* low = FieldOf("Low");
    ASSERT_NE(low, nullptr);
    low->SetValue(80.0f);
    low->NotifyValueChanged();
    EXPECT_FLOAT_EQ(Condition().Min, 80.0f);
    EXPECT_FLOAT_EQ(Condition().Max, 75.0f);
}

TEST_F(TerrainRuleBandEdgeEditTest, ADragOnTheHighLabelUpKeepsNoLimit)
{
    Build(20.0f, kNoLimitMeters);
    Label* high = LabelOf("High");
    ASSERT_NE(high, nullptr);
    DragLabel(*high, 100.0f);
    EXPECT_FLOAT_EQ(Condition().Max, kNoLimitMeters);
    EXPECT_EQ(undo.GetUndoCount(), 0u) << "the drag changed nothing, so it records no undo step";
}

TEST_F(TerrainRuleBandEdgeEditTest, ADragOnTheHighLabelDownFromNoLimitStartsAtTheTop)
{
    Build(20.0f, kNoLimitMeters);
    Label* high = LabelOf("High");
    ASSERT_NE(high, nullptr);
    DragLabel(*high, -100.0f);
    EXPECT_LT(Condition().Max, kFallbackDomainTopMeters);
    EXPECT_GT(Condition().Max, kFallbackDomainTopMeters - 10.0f);
}

TEST_F(TerrainRuleBandEdgeEditTest, ATypedNoLimitOnHighIsStoredAsNoLimit)
{
    Build(20.0f, 75.0f);
    FloatField* high = FieldOf("High");
    ASSERT_NE(high, nullptr);
    high->SetValue(kNoLimitMeters);
    high->NotifyValueChanged();
    EXPECT_FLOAT_EQ(Condition().Max, kNoLimitMeters);
}
