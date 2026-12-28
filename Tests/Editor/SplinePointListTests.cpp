// The control points in the Spline inspector: a closed list builds no rows, an open one builds a row only for each
// point in view and the value rows of the selected point, and an edit updates them in place.

#include "Components/Spline/SplineComponent.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EditorChangeNotifications.h"
#include "Input/KeyCodes.h"
#include "InspectorLayoutFixture.h"
#include "InspectorRegistry.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/Spline/SplineInspector.h"
#include "Mathematics/Vector3.h"
#include "Panels/Inspector/InspectorSearchFilter.h"
#include "SceneView/SplineTool/SplineTool.h"
#include "SharedHeadlessDevice.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Foldout.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/ListView.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Vector3Field.h"
#include "UI/StyleProperties.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UI/UiDispatcher.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine
{
namespace
{

using Editor::EditorChangeNotifications;
namespace SceneTools = Editor::SceneTools;
using EditorTesting::FindFirst;
using EditorTesting::FindLabel;
using EditorTesting::FindLabelRow;

void CollectElements(UIElement& element, std::vector<UIElement*>& elements)
{
    elements.push_back(&element);
    for (const auto& child : element.GetChildren())
        CollectElements(*child, elements);
}

void ExpectVector(const Mathematics::Vector3& actual, const Mathematics::Vector3& expected)
{
    EXPECT_FLOAT_EQ(actual.x, expected.x);
    EXPECT_FLOAT_EQ(actual.y, expected.y);
    EXPECT_FLOAT_EQ(actual.z, expected.z);
}

class SplinePointListTests : public ::testing::Test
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
        m_OwnsSplines = !SplineECS::SplineService::IsInitialized();
        if (m_OwnsSplines)
            SplineECS::SplineService::Initialize();
        m_Selection = SceneTools::AcquireSplineInteractionState(m_World);
        RegisterSplineInspectors();
        Rendering::IDevice* device = SharedHeadlessDevice();
        if (!device)
            GTEST_SKIP() << "no Vulkan device to lay out on";
        m_Ui = std::make_unique<UIManager>(device, &EngineCore::GetInstance().GetAssetManager());
        m_Ui->SetLayoutSizeOverride(400u, 900u);
    }

    void TearDown() override
    {
        m_Ui.reset();
        if (m_Spline.IsValid())
            SplineECS::SplineService::Get().DestroySpline(m_Spline);
        if (m_OwnsSplines)
            SplineECS::SplineService::Shutdown();
    }

    // Selects an entity with a Bezier spline of `points` points: point i lies at x = i.
    void CreateSpline(uint32 points)
    {
        SplineECS::SplineService& splines = SplineECS::SplineService::Get();
        m_Spline = splines.CreateSpline(Spline::SplineType::CubicBezier, false);
        for (uint32 point = 0; point < points; ++point)
            Data()->AddPoint(Mathematics::Vector3(static_cast<float32>(point), 0.0f, 0.0f), 1.0f);
        splines.RebuildCache(m_Spline);
        m_Entity = m_World.CreateEntity();
        Components::SplineComponent spline{};
        spline.SplineDataIndex = m_Spline.Index();
        spline.SplineDataGeneration = m_Spline.Generation();
        m_World.AddComponentImmediate(m_Entity, spline);
    }

    Spline::SplineData* Data() { return SplineECS::SplineService::Get().GetSplineData(m_Spline); }

    // Builds the Spline section over an empty panel, as the Inspector does.
    void ShowSection()
    {
        auto owned = std::make_unique<UIElement>();
        m_Section = owned.get();
        m_Section->Style()
            .Set(Style::FlexDir, FlexDirection::Column)
            .Set(Style::Width, StyleLength::Px(400.0f))
            .Set(Style::Height, StyleLength::Px(900.0f));
        m_Ui->SetRoot(std::move(owned));
        InspectorContext context;
        context.Parent = m_Section;
        context.World = &m_World;
        context.Entity = m_Entity;
        context.Undo = &m_Undo;
        context.ChangeNotifications = &m_Notifications;
        context.OnRowsChanged = [this]
        {
            ++m_RowRefreshes;
            m_Search.Refresh(*m_Section);
        };
        (*InspectorRegistry::Get().TryGetComponentInspector<Components::SplineComponent>())(context);
        LayOut();
    }

    void LayOut()
    {
        for (int frame = 0; frame < 4; ++frame)
        {
            m_Ui->GetDispatcher()->Drain();
            m_Ui->Update(0.0f, /*interactive=*/false);
        }
    }

    // A press and a release of the left button at the middle of `element`, as the window sends them.
    void Click(UIElement& element)
    {
        const float x = element.GetLayoutX() + element.GetLayoutWidth() * 0.5f;
        const float y = element.GetLayoutY() + element.GetLayoutHeight() * 0.5f;
        m_Ui->OnMouseMove(x, y);
        m_Ui->Update(0.0f, /*interactive=*/true);
        m_Ui->OnMouseButton(Input::kMouseButton_Left, true);
        m_Ui->OnMouseButton(Input::kMouseButton_Left, false);
        LayOut();
    }

    // Replaces the text of `field`, which keeps the focus.
    void Type(UIElement& field, const std::string& text)
    {
        constexpr int kPress = 1;
        m_Ui->FocusElement(&field);
        LayOut();
        m_Ui->OnKey(Input::kKeyCode_End, kPress, 0);
        for (size_t at = FindFirst<TextInput>(field)->GetValue().size(); at > 0u; --at)
            m_Ui->OnKey(Input::kKeyCode_Backspace, kPress, 0);
        for (const char letter : text)
            m_Ui->OnChar(static_cast<unsigned int>(letter));
    }

    bool IsHiddenBySearch(const char* label)
    {
        return FindLabelRow(*m_Section, label)->HasClass("search-filtered-out");
    }

    bool IsMarkedBySearch(const char* label) { return FindLabel(*m_Section, label)->HasClass("search-match"); }

    Foldout& Points() { return *FindFirst<Foldout>(*m_Section); }
    ListView& List() { return *FindFirst<ListView>(*m_Section); }

    std::vector<UIElement*> Elements()
    {
        std::vector<UIElement*> elements;
        CollectElements(*m_Section, elements);
        return elements;
    }

    // The elements of the section of a spline with `points` points.
    size_t CountElements(uint32 points, bool open)
    {
        CreateSpline(points);
        ShowSection();
        if (open)
            Points().SetExpanded(true);
        LayOut();
        return Elements().size();
    }

    // A click on a point in the Scene View; -1 is a click beside every point.
    void SelectInTheSceneView(int32 point)
    {
        SceneTools::SplineSelection& selection = m_Selection->Selection();
        selection = {};
        if (point >= 0)
        {
            selection.Entity = m_Entity;
            selection.PointIndex = point;
            selection.Kind = 1;
            selection.Controls = {{m_Entity, point, 1}};
        }
        m_Selection->SelectionChanged().Invoke();
    }

    int32 SelectedPoint() { return m_Selection->Selection().PointIndex; }

    IntField& NumberBox() { return *FindFirst<IntField>(*FindLabelRow(*m_Section, "Selected Point")); }

    // Types `text` in the number box of the selected point and ends the edit with `key`.
    void TypeNumber(const std::string& text, int key = Input::kKeyCode_Enter)
    {
        Type(NumberBox(), text);
        m_Ui->OnKey(key, /*action=*/1, 0);
        LayOut();
    }

    template <typename Field>
    Field& ValueField(const char* label)
    {
        return *FindFirst<Field>(*FindLabelRow(*m_Section, label));
    }

    ECS::World m_World;
    std::shared_ptr<SceneTools::SplineInteractionState> m_Selection;
    Editor::UndoRedoService m_Undo;
    EditorChangeNotifications m_Notifications;
    Editor::InspectorSearchFilter m_Search;
    int m_RowRefreshes = 0;
    std::unique_ptr<UIManager> m_Ui;
    UIElement* m_Section = nullptr;
    ECS::EntityHandle m_Entity{};
    SplineECS::SplineHandle m_Spline{};
    bool m_OwnsSplines = false;
};

} // namespace

TEST_F(SplinePointListTests, AClosedPointListBuildsNoRows)
{
    const size_t few = CountElements(3u, /*open=*/false);
    EXPECT_EQ(CountElements(300u, /*open=*/false), few) << "a closed list built elements for its points";
    EXPECT_TRUE(Points().GetContentContainer()->GetChildren().empty());
}

TEST_F(SplinePointListTests, AnOpenPointListBuildsARowOnlyForEachPointInView)
{
    const size_t tens = CountElements(40u, /*open=*/true);
    EXPECT_EQ(CountElements(400u, /*open=*/true), tens) << "an open list built elements for points out of view";
    EXPECT_NE(FindLabel(List(), "Point 0"), nullptr);
    EXPECT_EQ(FindLabel(List(), "Point 399"), nullptr);
}

// A selected knot opens the list at its point, with the point's values under it.
TEST_F(SplinePointListTests, ASectionWithASelectedKnotShowsItsRowAndItsValues)
{
    CreateSpline(300u);
    SelectInTheSceneView(250);
    ShowSection();

    EXPECT_TRUE(Points().IsExpanded());
    EXPECT_NE(FindLabel(List(), "Point 250"), nullptr) << "the list did not scroll to the selected point";
    EXPECT_EQ(List().GetSelectedIndex(), 250);
    EXPECT_FLOAT_EQ(ValueField<Vector3Field>("Location").GetValue().x, 250.0f);
}

TEST_F(SplinePointListTests, APointSelectedInTheSceneViewIsShownInPlace)
{
    CreateSpline(300u);
    SelectInTheSceneView(5);
    ShowSection();
    const ListView* list = &List();
    size_t rebuilds = 0;
    const auto subscription = m_Notifications.SubscribeComponentChanged(
        [&rebuilds](const EditorChangeNotifications::ComponentChangedEvent&) { ++rebuilds; });

    SelectInTheSceneView(250);
    LayOut();
    EXPECT_EQ(&List(), list) << "the selection built the list again";
    EXPECT_EQ(NumberBox().GetValue(), 250);
    EXPECT_NE(FindLabel(*m_Section, "/ 299"), nullptr);
    EXPECT_NE(FindLabel(List(), "Point 250"), nullptr) << "the list did not scroll to the selected point";
    EXPECT_EQ(List().GetSelectedIndex(), 250);
    EXPECT_FLOAT_EQ(ValueField<Vector3Field>("Location").GetValue().x, 250.0f);

    SelectInTheSceneView(-1);
    LayOut();
    EXPECT_FALSE(Points().IsExpanded());
    EXPECT_TRUE(NumberBox().IsMixed()) << "the box shows the number of a point that is not selected";
    EXPECT_EQ(List().GetSelectedId(), 0u) << "a list that is opened again shows a selected row";
    EXPECT_EQ(FindFirst<Vector3Field>(*m_Section), nullptr) << "the values of a point that is not selected";

    // The same point again: its row is selected and its values are shown.
    SelectInTheSceneView(250);
    LayOut();
    EXPECT_TRUE(Points().IsExpanded());
    EXPECT_NE(List().GetSelectedId(), 0u);
    EXPECT_FLOAT_EQ(ValueField<Vector3Field>("Location").GetValue().x, 250.0f);
    EXPECT_EQ(rebuilds, 0u) << "a selection asked for another section";
    m_Notifications.Unsubscribe(subscription);
}

// The Inspector then goes over all its rows: its search, and a version-control marker in each row.
TEST_F(SplinePointListTests, OnlyASelectionOfAnotherPointRefreshesTheRowsOfTheInspector)
{
    CreateSpline(10u);
    ShowSection();

    SelectInTheSceneView(3);
    EXPECT_EQ(m_RowRefreshes, 1) << "the selection that opens the list";
    SelectInTheSceneView(3);
    EXPECT_EQ(m_RowRefreshes, 1) << "a press on the knot that is selected";
    SelectInTheSceneView(4);
    EXPECT_EQ(m_RowRefreshes, 2);
    SelectInTheSceneView(-1);
    EXPECT_EQ(m_RowRefreshes, 3) << "the value rows go";
    SelectInTheSceneView(-1);
    EXPECT_EQ(m_RowRefreshes, 3) << "a click beside every point";
}

TEST_F(SplinePointListTests, AClickBesideEveryPointKeepsTheListOpenThatASearchOpened)
{
    CreateSpline(10u);
    ShowSection();
    m_Search.Apply(*m_Section, "control points");
    ASSERT_TRUE(Points().IsExpanded());

    SelectInTheSceneView(-1);
    EXPECT_TRUE(Points().IsExpanded());
}

TEST_F(SplinePointListTests, AnEditOfOnePointUpdatesItsRowAndItsValuesInPlace)
{
    CreateSpline(300u);
    SelectInTheSceneView(5);
    ShowSection();
    const std::vector<UIElement*> before = Elements();
    ASSERT_NE(FindLabel(List(), "5.00, 0.00, 0.00"), nullptr);

    Data()->Points[5].Position = Mathematics::Vector3(5.0f, 2.5f, 0.0f);
    m_Notifications.NotifyComponentChange<Components::SplineComponent>(&m_World, m_Entity,
                                                                       EditorChangeNotifications::ChangeKind::Commit);
    LayOut();

    EXPECT_NE(FindLabel(List(), "5.00, 2.50, 0.00"), nullptr) << "the point's row shows its old location";
    EXPECT_FLOAT_EQ(ValueField<Vector3Field>("Location").GetValue().y, 2.5f);
    EXPECT_EQ(Elements(), before) << "the edit built elements again";
    EXPECT_EQ(List().GetSelectedIndex(), 5) << "the edit dropped the selection of the list";
}

TEST_F(SplinePointListTests, ARowStatesALargeAndATinyLocationWithTwoDecimalsAndItsTooltipNamesTheAxes)
{
    CreateSpline(3u);
    Data()->Points[1].Position = Mathematics::Vector3(123456.0f, -4.3711e-8f, -2.25f);
    ShowSection();
    Points().SetExpanded(true);
    LayOut();

    UIElement* row = FindLabelRow(List(), "123456.00, 0.00, -2.25");
    ASSERT_NE(row, nullptr);
    EXPECT_EQ(row->GetTooltip(), "Location X, Y, Z (m): 123456.00, 0.00, -2.25");
}

TEST_F(SplinePointListTests, TheStepButtonsAndTheNumberBoxSayWhatTheyDo)
{
    CreateSpline(3u);
    ShowSection();
    std::vector<Button*> steps;
    EditorTesting::CollectAll<Button>(*FindLabelRow(*m_Section, "Selected Point"), steps);
    ASSERT_EQ(steps.size(), 2u);
    EXPECT_EQ(steps[0]->GetTooltip(), "Select previous spline point");
    EXPECT_EQ(steps[1]->GetTooltip(), "Select next spline point");
    EXPECT_EQ(NumberBox().GetTooltip(), "Type the number of a point to select it");
}

TEST_F(SplinePointListTests, TheNumberBoxEndsBeforeTheNumberOfTheLastPoint)
{
    std::string diagnostic;
    const std::vector<std::string> theme = InspectorLayoutTesting::EditorThemeSheets(diagnostic);
    ASSERT_FALSE(theme.empty()) << diagnostic;
    std::vector<std::string_view> sheets(theme.begin(), theme.end());
    sheets.push_back("Assets/UI/inspectors/SplinePointList/SplinePointList.css");
    ASSERT_TRUE(InspectorLayoutTesting::AddEditorSheets(*m_Ui, sheets, diagnostic)) << diagnostic;
    CreateSpline(98u);
    ShowSection();
    const TextInput& number = *FindFirst<TextInput>(NumberBox());
    ASSERT_GT(number.GetLayoutWidth(), 0.0f);
    EXPECT_LE(number.GetLayoutX() + number.GetLayoutWidth(), FindLabel(*m_Section, "/ 97")->GetLayoutX());
}

TEST_F(SplinePointListTests, ANumberThatIsTypedSelectsItsPoint)
{
    CreateSpline(300u);
    ShowSection();
    TypeNumber("250");
    EXPECT_EQ(SelectedPoint(), 250);
    EXPECT_NE(FindLabel(List(), "Point 250"), nullptr) << "the list did not scroll to the point";
    EXPECT_FLOAT_EQ(ValueField<Vector3Field>("Location").GetValue().x, 250.0f);

    TypeNumber("9999");
    EXPECT_EQ(SelectedPoint(), 299) << "a number past the last point selects the last one";
    EXPECT_EQ(NumberBox().GetValue(), 299);
}

TEST_F(SplinePointListTests, EscapeInTheNumberBoxKeepsTheSelection)
{
    CreateSpline(300u);
    ShowSection();
    TypeNumber("7", Input::kKeyCode_Escape);
    EXPECT_EQ(SelectedPoint(), -1);
    EXPECT_TRUE(NumberBox().IsMixed());

    SelectInTheSceneView(5);
    LayOut();
    TypeNumber("7", Input::kKeyCode_Escape);
    EXPECT_EQ(SelectedPoint(), 5);
    EXPECT_EQ(NumberBox().GetValue(), 5);
}

// The Inspector gives the label of each number row a drag, which writes the number without a commit.
TEST_F(SplinePointListTests, TheLabelOfTheNumberBoxHasNoDrag)
{
    CreateSpline(3u);
    SelectInTheSceneView(1);
    ShowSection();
    InspectorDrag::AutoSetupDragForInspector(m_Section);
    EXPECT_FALSE(FindLabel(*m_Section, "Selected Point")->HasClass("inspector-label-draggable"));
    EXPECT_TRUE(FindLabel(*m_Section, "Radius")->HasClass("inspector-label-draggable"));
}

TEST_F(SplinePointListTests, ANumberThatIsStillTypedWhenTheSectionGoesSelectsNothing)
{
    CreateSpline(300u);
    SelectInTheSceneView(5);
    ShowSection();
    Type(NumberBox(), "7");
    m_Section->RemoveAllChildren();
    LayOut();
    EXPECT_EQ(SelectedPoint(), 5);
}

// The press that ends the edit lands on a value field of the point that the edit deselects.
TEST_F(SplinePointListTests, ANumberThatIsTypedSelectsItsPointWhenAValueFieldIsClicked)
{
    CreateSpline(300u);
    SelectInTheSceneView(5);
    ShowSection();
    Type(NumberBox(), "7");
    Click(ValueField<FloatField>("Radius"));
    EXPECT_EQ(SelectedPoint(), 7);
    EXPECT_FLOAT_EQ(ValueField<Vector3Field>("Location").GetValue().x, 7.0f);
    EXPECT_FLOAT_EQ(Data()->Points[5].Radius, Data()->Points[7].Radius);
}

TEST_F(SplinePointListTests, ARowSelectsItsKnotAndTheStepButtonsMoveTheRow)
{
    CreateSpline(300u);
    ShowSection();
    Points().SetExpanded(true);
    LayOut();
    EXPECT_EQ(FindFirst<Vector3Field>(*m_Section), nullptr) << "the list shows values with no point selected";

    List().SetSelectedIndex(7);
    EXPECT_EQ(SelectedPoint(), 7);
    EXPECT_EQ(NumberBox().GetValue(), 7);
    EXPECT_FLOAT_EQ(ValueField<Vector3Field>("Location").GetValue().x, 7.0f);

    Button* previous = FindFirst<Button>(*FindLabelRow(*m_Section, "Selected Point"));
    UIEvent click{};
    click.Id = kEventButtonClick;
    click.Target = previous;
    click.CurrentTarget = previous;
    previous->DispatchEvent(click);
    EXPECT_EQ(SelectedPoint(), 6);
    EXPECT_EQ(List().GetSelectedIndex(), 6);
    EXPECT_FLOAT_EQ(ValueField<Vector3Field>("Location").GetValue().x, 6.0f);
}

TEST_F(SplinePointListTests, TheDownKeyInTheListSelectsTheNextPoint)
{
    CreateSpline(300u);
    SelectInTheSceneView(5);
    ShowSection();
    m_Ui->FocusElement(&List());
    LayOut();

    m_Ui->OnKey(Input::kKeyCode_Down, /*action=*/1, 0);
    LayOut();
    EXPECT_EQ(SelectedPoint(), 6);
    EXPECT_FLOAT_EQ(ValueField<Vector3Field>("Location").GetValue().x, 6.0f);
}

// The world can drop the knot selection with no event, as a scene that is loaded again does.
TEST_F(SplinePointListTests, TheRowOfTheShownPointSelectsItsKnotAgain)
{
    CreateSpline(300u);
    SelectInTheSceneView(5);
    ShowSection();
    m_Selection->Selection() = {};

    List().SetSelectedIndex(5);
    EXPECT_EQ(SelectedPoint(), 5);
}

// The next point's value rows are other elements: the search marks them, and holds nothing of the old ones.
TEST_F(SplinePointListTests, ASearchStaysOnTheValuesOfThePointThatIsSelectedNext)
{
    CreateSpline(300u);
    SelectInTheSceneView(5);
    ShowSection();
    m_Search.Apply(*m_Section, "location");
    ASSERT_TRUE(IsMarkedBySearch("Location"));
    ASSERT_TRUE(IsHiddenBySearch("Radius"));

    SelectInTheSceneView(7);
    LayOut();
    EXPECT_TRUE(IsMarkedBySearch("Location"));
    EXPECT_FALSE(IsHiddenBySearch("Location"));
    EXPECT_TRUE(IsHiddenBySearch("Radius")) << "the search ended on the values of the next point";

    m_Search.Apply(*m_Section, "radius");
    EXPECT_TRUE(IsHiddenBySearch("Location"));
    EXPECT_FALSE(IsHiddenBySearch("Radius"));

    m_Search.Apply(*m_Section, "point 7");
    EXPECT_FALSE(FindLabel(List(), "Point 7")->HasClass("search-match"))
        << "a list row shows another point after a scroll and keeps the mark";
    m_Search.Apply(*m_Section, "");
    for (const UIElement* element : Elements())
        EXPECT_FALSE(element->HasClass("search-match") || element->HasClass("search-filtered-out"));
}

// The values of a point have no row until the point is selected, so the search cannot find them.
TEST_F(SplinePointListTests, ASearchWithNoSelectedPointKeepsTheListAndSaysToSelectAPoint)
{
    CreateSpline(300u);
    ShowSection();
    for (const char* text : {"location", "point 57"})
    {
        SCOPED_TRACE(text);
        m_Search.Apply(*m_Section, text);
        LayOut();
        EXPECT_TRUE(Points().IsExpanded());
        EXPECT_FALSE(Points().HasClass("search-filtered-out"));
        EXPECT_NE(FindLabel(*m_Section, "Select a point to edit or search its values."), nullptr);
        EXPECT_TRUE(IsHiddenBySearch("Selected Point"));
    }

    List().SetSelectedIndex(57);
    LayOut();
    EXPECT_EQ(FindLabel(*m_Section, "Select a point to edit or search its values."), nullptr);
    UIElement& column = *List().GetParent();
    const Label* heading = FindFirst<Label>(*column.GetChildren()[1]);
    ASSERT_NE(heading, nullptr);
    EXPECT_EQ(heading->GetText(), "Point 57");
    EXPECT_TRUE(heading->HasClass("search-match")) << "the values under the list are of a point that nothing names";
}

TEST_F(SplinePointListTests, AValueThatIsTypedGoesToItsPointWhenAnotherRowIsClicked)
{
    CreateSpline(300u);
    SelectInTheSceneView(5);
    ShowSection();
    Type(*FindFirst<FloatField>(ValueField<Vector3Field>("Location")), "42");
    ASSERT_NE(FindLabel(*m_Section, "Point 6"), nullptr);

    Click(*FindLabel(*m_Section, "Point 6"));
    EXPECT_EQ(SelectedPoint(), 6);
    EXPECT_FLOAT_EQ(Data()->Points[5].Position.x, 42.0f) << "the typed value is lost";
    EXPECT_FLOAT_EQ(Data()->Points[6].Position.x, 6.0f) << "the typed value went to the point that is selected next";
    EXPECT_FLOAT_EQ(ValueField<Vector3Field>("Location").GetValue().x, 6.0f);
}

TEST_F(SplinePointListTests, DeletePointIsOneUndoStepAndSelectsThePointThatIsLeft)
{
    CreateSpline(3u);
    SelectInTheSceneView(2);
    ShowSection();
    int rebuilds = 0;
    const auto subscription = m_Notifications.SubscribeComponentChanged(
        [&rebuilds](const EditorChangeNotifications::ComponentChangedEvent& event)
        { rebuilds += event.kind == EditorChangeNotifications::ChangeKind::InspectorRebuild ? 1 : 0; });

    Click(*FindFirst<Button>(*FindLabelRow(*m_Section, "Remove")));
    EXPECT_EQ(Data()->Points.size(), 2u);
    EXPECT_EQ(SelectedPoint(), 1) << "the new last point takes the selection";
    EXPECT_EQ(rebuilds, 1) << "the section states the number of points";
    m_Notifications.Unsubscribe(subscription);

    ShowSection();
    auto& remove = *FindFirst<Button>(*FindLabelRow(*m_Section, "Remove"));
    EXPECT_FALSE(remove.IsEnabled()) << "a spline keeps two points";
    Click(remove);
    EXPECT_EQ(Data()->Points.size(), 2u);

    m_Undo.Undo();
    ASSERT_EQ(Data()->Points.size(), 3u);
    EXPECT_FLOAT_EQ(Data()->Points[2].Position.x, 2.0f);
    EXPECT_FALSE(m_Undo.CanUndo());
}

// Each value row writes its own value of the selected point and no other, as one undo step.
TEST_F(SplinePointListTests, EachValueRowEditsItsValueOfTheSelectedPoint)
{
    CreateSpline(4u);
    SelectInTheSceneView(2);
    ShowSection();
    const Spline::SplineControlPoint before = Data()->Points[2];
    const auto setVector = [this](const char* label, const Mathematics::Vector3& value)
    {
        auto& field = ValueField<Vector3Field>(label);
        field.SetValueWithoutNotify(Rendering::Vector3(value.x, value.y, value.z));
        field.NotifyValueChanged();
    };
    const auto setNumber = [this](const char* label, float32 value)
    {
        auto& field = ValueField<FloatField>(label);
        field.SetValueWithoutNotify(value);
        field.NotifyValueChanged();
    };
    setVector("Location", {1.0f, 2.0f, 3.0f});
    setVector("Rotation", {4.0f, 5.0f, 6.0f});
    setVector("Scale", {7.0f, 8.0f, 9.0f});
    setVector("Arrive Tangent", {10.0f, 11.0f, 12.0f});
    setVector("Leave Tangent", {13.0f, 14.0f, 15.0f});
    setNumber("Radius", 0.0f);
    setNumber("Roll", 0.5f);

    const Spline::SplineControlPoint& edited = Data()->Points[2];
    ExpectVector(edited.Position, Mathematics::Vector3(1.0f, 2.0f, 3.0f));
    ExpectVector(edited.Rotation, Mathematics::Vector3(4.0f, 5.0f, 6.0f));
    ExpectVector(edited.Scale, Mathematics::Vector3(7.0f, 8.0f, 9.0f));
    ExpectVector(edited.TangentIn, Mathematics::Vector3(10.0f, 11.0f, 12.0f));
    ExpectVector(edited.TangentOut, Mathematics::Vector3(13.0f, 14.0f, 15.0f));
    EXPECT_FLOAT_EQ(edited.Radius, 0.1f) << "a radius has a minimum";
    EXPECT_FLOAT_EQ(edited.Roll, 0.5f);

    for (int step = 0; step < 7; ++step)
        m_Undo.Undo();
    const Spline::SplineControlPoint& undone = Data()->Points[2];
    ExpectVector(undone.Position, before.Position);
    ExpectVector(undone.TangentOut, before.TangentOut);
    EXPECT_FLOAT_EQ(undone.Radius, before.Radius);
    EXPECT_FALSE(m_Undo.CanUndo()) << "a value made more than one undo step";
}

} // namespace GameEngine
