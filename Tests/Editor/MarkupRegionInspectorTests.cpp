// A region mark-up's authoring surfaces: the inspector's Region block (the height's commit rule,
// the member list), Convert to Region on a box, the panel row's kind and outline badge, and the
// Mark-up tool's lasso.

#include "Markups/MarkupEditorBridge.h"
#include "Markups/MarkupInspector.h"
#include "Markups/MarkupKind.h"
#include "Markups/MarkupPathPort.h"
#include "Markups/MarkupPresentation.h"
#include "Markups/MarkupRegion/MarkupRegionInspector.h"
#include "Markups/MarkupRegion/MarkupRegionPort.h"
#include "Markups/MarkupTool.h"
#include "Markups/MarkupsPanelRows.h"
#include "Markups/MarkupActionMenuItems.h"

#include "Components/Markup/Markup.h"
#include "Components/Name.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Editor/Registries/MarkupActionRegistry.h"
#include "EditorChangeNotifications.h"
#include "InspectorRegistry.h"
#include "MarkupECS/MarkupRegionOutline.h"
#include "MarkupECS/MarkupService.h"
#include "SceneView/TransformTool.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Quaternion.h"
#include "Panels/Inspector/InspectorFocusKeeper.h"
#include "ScopedEditorUserDataRoot.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "TestTempDir.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"
#include "UI/Controls/Toggle.h"
#include "UI/UIManager.h"
#include "UI/UiContext.h"
#include "UI/UiDispatcher.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using namespace GameEngine;
using Components::MarkupMemberMode;
using Components::MarkupRegion;
using Mathematics::Vector2;
using Mathematics::Vector3;

namespace
{

template <typename T>
void CollectAll(UIElement& root, std::vector<T*>& found)
{
    if (auto* element = dynamic_cast<T*>(&root))
        found.push_back(element);
    for (const auto& child : root.GetChildren())
        CollectAll(*child, found);
}

template <typename T>
std::vector<T*> FindAll(UIElement& root)
{
    std::vector<T*> found;
    CollectAll(root, found);
    return found;
}

// The member list's mode segment that shows `label`.
Button* FindSegment(UIElement& section, const char* label)
{
    for (Button* button : FindAll<Button>(section))
    {
        if (button->HasClass("entity-member-segment") && button->GetText() == label)
            return button;
    }
    return nullptr;
}

bool HasClassBelow(UIElement& root, const char* className)
{
    if (root.HasClass(className))
        return true;
    for (const auto& child : root.GetChildren())
    {
        if (HasClassBelow(*child, className))
            return true;
    }
    return false;
}

class MarkupRegionInspectorTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_OwnsMarkups = !MarkupECS::MarkupService::IsInitialized();
        if (m_OwnsMarkups)
            MarkupECS::MarkupService::Initialize();
        m_OwnsSplines = !SplineECS::SplineService::IsInitialized();
        if (m_OwnsSplines)
            SplineECS::SplineService::Initialize();
        m_Bridge = std::make_unique<Editor::MarkupEditorBridge>(
            Notifications, []() { return int64{1000}; }, []() { return std::optional<std::filesystem::path>(); });
        Editor::RegisterMarkupInspector(*m_Bridge);
    }

    void TearDown() override
    {
        m_Bridge.reset();
        if (m_OwnsSplines)
            SplineECS::SplineService::Shutdown();
        if (m_OwnsMarkups)
            MarkupECS::MarkupService::Shutdown();
    }

    ECS::EntityHandle BeginMarkup(const Components::Transform& transform)
    {
        const ECS::EntityHandle entity = World.CreateEntity();
        World.AddComponentImmediate(entity, transform);
        Components::WorldTransform placed{};
        placed.Position = transform.Position;
        placed.Basis = transform.Basis;
        World.AddComponentImmediate(entity, placed);
        World.AddComponentImmediate(entity, Components::Markup{});
        (void)MarkupECS::MarkupService::Get().BeginMarkup(World, entity, Components::MarkupAuthor::User, 1000);
        return entity;
    }

    // A path mark-up through `points`, placed as the requests place one.
    ECS::EntityHandle CreatePath(const std::vector<Mathematics::WorldPosition>& points)
    {
        const ECS::EntityHandle road = BeginMarkup(Editor::NewPathPlacement(points));
        Editor::AddPathParts(World, road, Editor::MarkupPose(World, road), points, Spline::SplineType::Linear);
        return road;
    }

    ECS::EntityHandle CreateRegion(const std::vector<Vector2>& knots)
    {
        const Editor::RegionOutline outline{{}, knots};
        const Editor::RegionPlacement placement = Editor::NewRegionPlacement(outline, nullptr, 0.0);
        const ECS::EntityHandle entity = BeginMarkup(placement.Local);
        Editor::AddRegionParts(World, entity, placement.World, outline, Spline::SplineType::Linear, 8.0f);
        return entity;
    }

    // The title of a region the Mark-up tool draws over `knots`, or the refusal it answers.
    std::string DrawRegion(const std::vector<Vector2>& knots)
    {
        const nlohmann::json result =
            Editor::PlaceRegion(*m_Bridge, World, nullptr, &Notifications, Editor::RegionOutline{{}, knots});
        return result.contains("markup") ? result["markup"].value("title", std::string()) : result.dump();
    }

    // A box `size` meters across standing at `center`.
    ECS::EntityHandle CreateBox(const Vector3& center, const Vector3& size)
    {
        const ECS::EntityHandle entity = BeginMarkup(Components::Transform::FromTRS(
            Mathematics::WorldPosition::FromVector3(center), Mathematics::Quaternion::Identity(), size));
        World.AddComponentImmediate(entity, Components::MarkupVolume{});
        return entity;
    }

    template <typename T>
    std::unique_ptr<UIElement> BuildSection(ECS::EntityHandle entity,
                                            std::vector<std::function<void()>>* frameCallbacks = nullptr,
                                            std::function<void()> requestRefresh = {})
    {
        auto section = std::make_unique<UIElement>();
        InspectorContext ctx;
        ctx.Parent = section.get();
        ctx.World = &World;
        ctx.Entity = entity;
        ctx.Undo = &Undo;
        ctx.ChangeNotifications = &Notifications;
        ctx.FrameRefreshCallbacks = frameCallbacks;
        ctx.RequestInspectorRefresh = std::move(requestRefresh);
        (*InspectorRegistry::Get().TryGetComponentInspector<T>())(ctx);
        return section;
    }

    const MarkupRegion& RegionOf(ECS::EntityHandle entity) { return *World.GetComponent<MarkupRegion>(entity); }

    Spline::SplineData& OutlineOf(ECS::EntityHandle entity)
    {
        const auto* spline = World.GetComponent<Components::SplineComponent>(entity);
        return *SplineECS::SplineService::Get().GetSplineData(
            SplineECS::SplineHandle(spline->SplineDataIndex, spline->SplineDataGeneration));
    }

    // What a scene load tells the editor: the world's entities changed.
    void NotifyLoaded()
    {
        Editor::EditorChangeNotifications::WorldStructureChangedEvent loaded{};
        loaded.world = &World;
        loaded.kind = Editor::EditorChangeNotifications::ChangeKind::Commit;
        Notifications.NotifyWorldStructureChanged(loaded);
    }

    TestUtils::ScopedTempDir m_Root{TestUtils::MakeUniqueTempDirectory("MarkupRegionInspector")};
    ScopedEditorUserDataRoot m_UserData{m_Root.Path() / "UserData"};
    Editor::EditorChangeNotifications Notifications;
    Editor::UndoRedoService Undo;
    ECS::World World;
    std::unique_ptr<Editor::MarkupEditorBridge> m_Bridge;
    bool m_OwnsMarkups = false;
    bool m_OwnsSplines = false;
};

const std::vector<Vector2> kForest{{0.0f, 0.0f}, {100.0f, 0.0f}, {100.0f, 100.0f}, {0.0f, 100.0f}};

} // namespace

// A height drag previews on the region every frame and its release is one undo step, which takes
// the height back to where the drag began.
TEST_F(MarkupRegionInspectorTest, TheHeightPreviewsWhileDraggedAndCommitsOneUndoStep)
{
    const ECS::EntityHandle forest = CreateRegion(kForest);
    const std::unique_ptr<UIElement> section = BuildSection<Components::Markup>(forest);
    Slider* height = nullptr;
    for (Slider* slider : FindAll<Slider>(*section))
    {
        if (slider->HasClass("markup-region-height"))
            height = slider;
    }
    ASSERT_NE(height, nullptr);

    for (const float value : {10.0f, 14.0f, 20.0f})
    {
        height->SetValueWithoutNotify(value);
        height->NotifyValueChanging();
        EXPECT_FLOAT_EQ(RegionOf(forest).ExtrudeHeight, value) << "the drag does not preview";
    }
    EXPECT_TRUE(Undo.GetHistoryNodes().empty()) << "a preview published a revision";
    EXPECT_TRUE(Undo.CanUndo()) << "the live preview must be reversible";
    height->SetValueWithoutNotify(24.0f);
    height->NotifyValueChanged();
    EXPECT_FLOAT_EQ(RegionOf(forest).ExtrudeHeight, 24.0f);

    Undo.Undo();
    EXPECT_FLOAT_EQ(RegionOf(forest).ExtrudeHeight, 8.0f) << "the drag took more than one undo step";
    EXPECT_FALSE(Undo.CanUndo());
}

// The Height row reads its value in meters beside the slider, follows a drag, and takes a typed
// height as one undo step, clamped to the region's range.
TEST_F(MarkupRegionInspectorTest, TheHeightRowShowsItsValueInMetersAndTakesATypedOne)
{
    const ECS::EntityHandle forest = CreateRegion(kForest);
    const std::unique_ptr<UIElement> section = BuildSection<Components::Markup>(forest);
    Slider* height = nullptr;
    for (Slider* slider : FindAll<Slider>(*section))
    {
        if (slider->HasClass("markup-region-height"))
            height = slider;
    }
    ASSERT_NE(height, nullptr);
    UIElement* row = height->GetParent();
    ASSERT_NE(row, nullptr);
    const std::vector<FloatField*> fields = FindAll<FloatField>(*row);
    ASSERT_EQ(fields.size(), 1u) << "the Height row has no value field";
    FloatField* value = fields[0];
    EXPECT_FLOAT_EQ(value->GetValue(), 8.0f);
    bool unit = false;
    for (Label* label : FindAll<Label>(*row))
        unit = unit || label->GetText() == "m";
    EXPECT_TRUE(unit) << "the Height row names no unit";

    height->SetValueWithoutNotify(14.0f);
    height->NotifyValueChanging();
    EXPECT_FLOAT_EQ(value->GetValue(), 14.0f) << "the value does not follow the drag";
    height->NotifyValueChanged();
    Undo.Undo();
    ASSERT_FLOAT_EQ(RegionOf(forest).ExtrudeHeight, 8.0f);

    value->SetValueWithoutNotify(250.0f); // typed, then committed (Enter or focus out)
    value->NotifyValueChanged();
    EXPECT_FLOAT_EQ(RegionOf(forest).ExtrudeHeight, 100.0f) << "a typed height is not clamped to the range";
    EXPECT_FLOAT_EQ(height->GetValue(), 100.0f);
    EXPECT_FLOAT_EQ(value->GetValue(), 100.0f);
    Undo.Undo();
    EXPECT_FLOAT_EQ(RegionOf(forest).ExtrudeHeight, 8.0f) << "a typed height took more than one undo step";
    EXPECT_FALSE(Undo.CanUndo());
}

// The block's rows follow the region: an outline rewritten under an open section (the agent's
// update, a knot edit, an undo), or a new mark-up the member list may offer, asks the inspector
// for one rebuild; a height change moves the slider without one.
TEST_F(MarkupRegionInspectorTest, AnOutlineChangedUnderTheOpenBlockRebuildsItOnce)
{
    const ECS::EntityHandle forest = CreateRegion(kForest);
    std::vector<std::function<void()>> frameCallbacks;
    int refreshes = 0;
    UI::UiDispatcher dispatcher;
    UI::UiContextScope scope{&dispatcher, nullptr};
    const std::unique_ptr<UIElement> section =
        BuildSection<Components::Markup>(forest, &frameCallbacks, [&refreshes]() { ++refreshes; });
    const auto runFrame = [&frameCallbacks, &dispatcher]() {
        for (const std::function<void()>& callback : frameCallbacks)
            callback();
        dispatcher.Drain();
    };
    runFrame();
    EXPECT_EQ(refreshes, 0);

    World.GetComponentForWrite<MarkupRegion>(forest)->ExtrudeHeight = 30.0f;
    runFrame();
    EXPECT_EQ(refreshes, 0) << "a height change rebuilt the block";
    for (Slider* slider : FindAll<Slider>(*section))
    {
        if (slider->HasClass("markup-region-height"))
        {
            EXPECT_FLOAT_EQ(slider->GetValue(), 30.0f) << "the slider did not follow the height";
        }
    }

    Editor::RewriteRegionOutline(World, forest, Editor::RegionOutline{{}, {{0, 0}, {80, 0}, {40, 60}}}, std::nullopt);
    runFrame();
    runFrame();
    EXPECT_EQ(refreshes, 1);

    const std::unique_ptr<UIElement> rebuilt =
        BuildSection<Components::Markup>(forest, &frameCallbacks, [&refreshes]() { ++refreshes; });
    frameCallbacks.erase(frameCallbacks.begin());
    CreateBox(Vector3(40.0f, 4.0f, 20.0f), Vector3(10.0f, 8.0f, 10.0f));
    runFrame();
    EXPECT_EQ(refreshes, 2) << "a new overlapping mark-up did not reach the member list";
}

// Checking an overlapping mark-up makes it an Include member, its Exclude segment makes it Exclude,
// and unchecking takes it out: each one undo step that writes the region's list. The filled segment
// shows the mode; a candidate that is not a member shows neither filled, its segments disabled.
TEST_F(MarkupRegionInspectorTest, TheMemberCheckboxesAndSwitchWriteTheListOneUndoStepEach)
{
    const ECS::EntityHandle forest = CreateRegion(kForest);
    const ECS::EntityHandle lake = CreateBox(Vector3(50.0f, 4.0f, 50.0f), Vector3(20.0f, 8.0f, 20.0f));
    CreateBox(Vector3(500.0f, 4.0f, 500.0f), Vector3(20.0f, 8.0f, 20.0f)); // far away: not offered

    {
        const std::unique_ptr<UIElement> section = BuildSection<Components::Markup>(forest);
        std::vector<Toggle*> toggles;
        for (Toggle* toggle : FindAll<Toggle>(*section))
        {
            if (toggle->HasClass("entity-member-toggle"))
                toggles.push_back(toggle);
        }
        ASSERT_EQ(toggles.size(), 1u) << "the list offers the overlapping box only";
        toggles[0]->SetValue(true);
    }
    ASSERT_EQ(RegionOf(forest).MemberCount, 1u);
    EXPECT_EQ(RegionOf(forest).Members[0].Entity, lake);
    EXPECT_EQ(RegionOf(forest).Members[0].Mode, MarkupMemberMode::Include);

    {
        const std::unique_ptr<UIElement> section = BuildSection<Components::Markup>(forest);
        Button* include = FindSegment(*section, "Include");
        Button* exclude = FindSegment(*section, "Exclude");
        ASSERT_NE(include, nullptr);
        ASSERT_NE(exclude, nullptr);
        EXPECT_TRUE(include->HasClass("segmented-button-selected"));
        EXPECT_FALSE(exclude->HasClass("segmented-button-selected"));
        include->TriggerClick();
        EXPECT_EQ(RegionOf(forest).Members[0].Mode, MarkupMemberMode::Include) << "the filled segment switched";
        exclude->TriggerClick();
    }
    EXPECT_EQ(RegionOf(forest).Members[0].Mode, MarkupMemberMode::Exclude);
    {
        const std::unique_ptr<UIElement> section = BuildSection<Components::Markup>(forest);
        Button* include = FindSegment(*section, "Include");
        Button* exclude = FindSegment(*section, "Exclude");
        ASSERT_NE(include, nullptr);
        ASSERT_NE(exclude, nullptr);
        EXPECT_TRUE(exclude->HasClass("segmented-button-selected"));
        EXPECT_FALSE(include->HasClass("segmented-button-selected"));
        EXPECT_TRUE(exclude->HasClass("entity-member-segment-warning")) << "a filled Exclude is not in the warning color";
    }

    {
        const std::unique_ptr<UIElement> section = BuildSection<Components::Markup>(forest);
        for (Toggle* toggle : FindAll<Toggle>(*section))
        {
            if (toggle->HasClass("entity-member-toggle"))
                toggle->SetValue(false);
        }
    }
    EXPECT_EQ(RegionOf(forest).MemberCount, 0u);
    {
        const std::unique_ptr<UIElement> section = BuildSection<Components::Markup>(forest);
        Button* include = FindSegment(*section, "Include");
        Button* exclude = FindSegment(*section, "Exclude");
        ASSERT_NE(include, nullptr);
        ASSERT_NE(exclude, nullptr);
        EXPECT_FALSE(include->HasClass("segmented-button-selected") || exclude->HasClass("segmented-button-selected"))
            << "a candidate shows a mode";
        EXPECT_FALSE(include->IsEnabled() || exclude->IsEnabled()) << "a candidate's mode can be set";
    }

    Undo.Undo();
    EXPECT_EQ(RegionOf(forest).MemberCount, 1u);
    EXPECT_EQ(RegionOf(forest).Members[0].Mode, MarkupMemberMode::Exclude);
    Undo.Undo();
    EXPECT_EQ(RegionOf(forest).Members[0].Mode, MarkupMemberMode::Include);
    Undo.Undo();
    EXPECT_EQ(RegionOf(forest).MemberCount, 0u);
    EXPECT_FALSE(Undo.CanUndo());
}

// A checked mark-up goes to the end of the members, so the rows change places with the rebuild. The next Space takes
// the same mark-up out again and touches no other.
TEST_F(MarkupRegionInspectorTest, ASecondSpaceInTheMemberListActsOnTheSameMarkup)
{
    const ECS::EntityHandle forest = CreateRegion(kForest);
    for (const char* const title : {"North", "East", "South"})
        World.AddComponentImmediate(CreateBox(Vector3(50.0f, 4.0f, 50.0f), Vector3(20.0f, 8.0f, 20.0f)),
                                    Components::MakeName(title));
    UIManager ui{nullptr};
    ui.SetRoot(std::make_unique<UIElement>());
    UIElement& inspector = *ui.GetRootElement();
    const auto rebuild = [&] {
        const Editor::InspectorFocusKeeper keepFocus(inspector);
        inspector.RemoveAllChildren();
        inspector.AddChild(BuildSection<Components::Markup>(forest));
    };
    const auto pressSpace = [&ui] {
        (void)ui.OnKey(Input::kKeyCode_Space, Input::kKeyActionPress, 0);
        (void)ui.OnKey(Input::kKeyCode_Space, Input::kKeyActionRelease, 0);
    };
    rebuild();
    std::vector<Toggle*> toggles;
    for (Toggle* const toggle : FindAll<Toggle>(inspector))
        if (toggle->HasClass("entity-member-toggle"))
            toggles.push_back(toggle);
    ASSERT_EQ(toggles.size(), 3u);
    ui.FocusElement(toggles.back());

    pressSpace();
    ASSERT_EQ(RegionOf(forest).MemberCount, 1u);
    rebuild();
    pressSpace();
    EXPECT_EQ(RegionOf(forest).MemberCount, 0u);
}

// Convert to Region on a box is one undo step: the box becomes a region over its footprint at its
// height, its thread says it was converted (not moved and resized), and undo gives the box back.
TEST_F(MarkupRegionInspectorTest, ConvertToRegionIsOneUndoStepAndUndoGivesTheBoxBack)
{
    const ECS::EntityHandle box = CreateBox(Vector3(10.0f, 6.0f, 20.0f), Vector3(40.0f, 12.0f, 30.0f));
    NotifyLoaded(); // the box as the scene held it: what the thread compares an edit against
    {
        const std::unique_ptr<UIElement> section = BuildSection<Components::MarkupVolume>(box);
        bool clicked = false;
        for (Button* button : FindAll<Button>(*section))
        {
            if (button->HasClass("markup-convert-to-region"))
            {
                EXPECT_EQ(button->GetText(), "Convert to Region");
                button->TriggerClick();
                clicked = true;
            }
        }
        ASSERT_TRUE(clicked) << "a box's volume section offers no Convert to Region";
    }
    const MarkupECS::MarkupNotes* notes = MarkupECS::MarkupService::Get().FindNotes(World, box);
    ASSERT_NE(notes, nullptr);
    ASSERT_FALSE(notes->Entries.empty());
    EXPECT_EQ(Editor::MarkupEntryText(notes->Entries.back()), "converted it to a region");
    ASSERT_NE(World.GetComponent<MarkupRegion>(box), nullptr);
    EXPECT_EQ(World.GetComponent<Components::MarkupVolume>(box), nullptr);
    EXPECT_FLOAT_EQ(RegionOf(box).ExtrudeHeight, 12.0f);
    const auto* spline = World.GetComponent<Components::SplineComponent>(box);
    ASSERT_NE(spline, nullptr);
    const Spline::SplineData* data = SplineECS::SplineService::Get().GetSplineData(
        SplineECS::SplineHandle(spline->SplineDataIndex, spline->SplineDataGeneration));
    ASSERT_NE(data, nullptr);
    EXPECT_EQ(data->Points.size(), 4u) << "the box's footprint is four knots";
    EXPECT_DOUBLE_EQ(World.GetComponent<Components::WorldTransform>(box)->Position.Y, 0.0)
        << "the region stands where the box's base stood";

    Undo.Undo();
    EXPECT_EQ(World.GetComponent<MarkupRegion>(box), nullptr);
    ASSERT_NE(World.GetComponent<Components::MarkupVolume>(box), nullptr);
    EXPECT_FALSE(Undo.CanUndo());

    // A sphere has no corners to keep: no button, and the conversion refuses.
    const ECS::EntityHandle sphere = CreateBox(Vector3(0.0f, 10.0f, 0.0f), Vector3(20.0f, 20.0f, 20.0f));
    World.GetComponentForWrite<Components::MarkupVolume>(sphere)->Shape = Components::MarkupVolumeShape::Sphere;
    const std::unique_ptr<UIElement> sphereSection = BuildSection<Components::MarkupVolume>(sphere);
    EXPECT_FALSE(HasClassBelow(*sphereSection, "markup-convert-to-region"));
    EXPECT_FALSE(Editor::ConvertBoxMarkupToRegion(World, sphere, &Undo, &Notifications));
}

// The panel row shows a region's kind, and a region down to two knots says its outline needs a
// third.
TEST_F(MarkupRegionInspectorTest, ARegionRowShowsItsKindAndAnOutlineThatNeedsAPoint)
{
    const ECS::EntityHandle forest = CreateRegion(kForest);
    const std::unique_ptr<UIElement> row = Editor::BuildMarkupRow(*m_Bridge, World, forest, 1000, false, {});
    EXPECT_TRUE(HasClassBelow(*row, "markup-kind-region"));
    EXPECT_FALSE(HasClassBelow(*row, "markups-outline-badge"));

    const auto* spline = World.GetComponent<Components::SplineComponent>(forest);
    Spline::SplineData* data = SplineECS::SplineService::Get().GetSplineData(
        SplineECS::SplineHandle(spline->SplineDataIndex, spline->SplineDataGeneration));
    data->Points.resize(2);
    const std::unique_ptr<UIElement> twoKnots = Editor::BuildMarkupRow(*m_Bridge, World, forest, 1000, false, {});
    bool badge = false;
    for (Label* label : FindAll<Label>(*twoKnots))
        badge = badge || (label->HasClass("markups-outline-badge") && label->GetText() == "outline needs three points");
    EXPECT_TRUE(badge);
}

// A path's Mark-up section carries its Path block (its points and Edit Path) and its panel row the
// path glyph; a region's carries neither.
TEST_F(MarkupRegionInspectorTest, APathShowsItsBlockAndItsKind)
{
    const std::vector<Mathematics::WorldPosition> points{{0.0, 0.0, 0.0}, {30.0, 0.0, 5.0}, {60.0, 0.0, -5.0}};
    const ECS::EntityHandle road = CreatePath(points);
    const std::unique_ptr<UIElement> section = BuildSection<Components::Markup>(road);
    EXPECT_TRUE(HasClassBelow(*section, "markup-path-edit"));
    bool points3 = false;
    for (Label* label : FindAll<Label>(*section))
        points3 = points3 || (label->HasClass("markup-region-value") && label->GetText() == "3");
    EXPECT_TRUE(points3) << "the Path block does not show the path's three points";
    EXPECT_TRUE(HasClassBelow(*Editor::BuildMarkupRow(*m_Bridge, World, road, 1000, false, {}), "markup-kind-path"));

    const ECS::EntityHandle forest = CreateRegion(kForest);
    EXPECT_FALSE(HasClassBelow(*BuildSection<Components::Markup>(forest), "markup-path-edit"));
}

// Edit Outline on a region and Edit Path on a path are buttons, so they read in title case.
TEST_F(MarkupRegionInspectorTest, TheEditKnotsButtonsReadInTitleCase)
{
    const std::vector<Mathematics::WorldPosition> points{{0.0, 0.0, 0.0}, {30.0, 0.0, 5.0}};
    const ECS::EntityHandle road = CreatePath(points);
    const ECS::EntityHandle forest = CreateRegion(kForest);
    std::vector<std::string> texts;
    for (const ECS::EntityHandle entity : {forest, road})
    {
        const std::unique_ptr<UIElement> section = BuildSection<Components::Markup>(entity);
        for (Button* button : FindAll<Button>(*section))
        {
            if (button->HasClass("markup-region-edit-outline") || button->HasClass("markup-path-edit"))
                texts.push_back(button->GetText());
        }
    }
    EXPECT_EQ(texts, (std::vector<std::string>{"Edit Outline", "Edit Path"}));
}

// The spline inspector's Closed row says why it cannot change in its owner's words: a region's
// outline is always closed, a path stays open.
TEST_F(MarkupRegionInspectorTest, TheClosedRowSaysWhyInTheOwnersWords)
{
    const ECS::EntityHandle forest = CreateRegion(kForest);
    const std::vector<Mathematics::WorldPosition> points{{0.0, 0.0, 0.0}, {30.0, 0.0, 5.0}};
    const ECS::EntityHandle road = CreatePath(points);
    const Editor::SplineOwnerClaim region = Editor::QueryMarkupSpline(World, forest);
    const Editor::SplineOwnerClaim path = Editor::QueryMarkupSpline(World, road);
    ASSERT_TRUE(region.Claimed && path.Claimed);
    EXPECT_EQ(region.ClosedRowTooltip, std::string_view("A region's outline is always closed"));
    EXPECT_EQ(path.ClosedRowTooltip, std::string_view("A path stays open"));
}

// The move gizmo on a region stands at the region's own origin, its label point, not at its first
// knot: the region moves about where its title stands.
TEST_F(MarkupRegionInspectorTest, TheMoveGizmoOnARegionStandsAtItsOrigin)
{
    const ECS::EntityHandle forest = CreateRegion(kForest);
    Editor::SceneTools::TransformTool tool(World);
    tool.SetTargetEntity(forest);
    tool.RefreshPivotFromTargetEntity();
    Editor::SceneTools::GizmoCollector collector;
    tool.GatherGizmos(collector);
    ASSERT_EQ(collector.GetGizmos().size(), 1u);
    const auto* translate = dynamic_cast<Editor::SceneTools::TransformTranslateGizmo*>(collector.GetGizmos()[0]);
    ASSERT_NE(translate, nullptr);
    const Mathematics::WorldPosition origin = World.GetComponent<Components::WorldTransform>(forest)->GetPosition();
    EXPECT_NEAR(translate->GetPivot().X, origin.X, 1.0e-3);
    EXPECT_NEAR(translate->GetPivot().Y, origin.Y, 1.0e-3);
    EXPECT_NEAR(translate->GetPivot().Z, origin.Z, 1.0e-3);
}

// A region is always closed: one whose outline arrives open, from a scene file or a component
// write, is closed again when the editor hears of it (a load, a committed change).
TEST_F(MarkupRegionInspectorTest, ARegionWhoseOutlineArrivesOpenIsClosedAgain)
{
    const ECS::EntityHandle forest = CreateRegion(kForest);
    OutlineOf(forest).Closed = false;
    NotifyLoaded();
    EXPECT_TRUE(OutlineOf(forest).Closed) << "a region loaded open stayed open";

    OutlineOf(forest).Closed = false;
    Editor::EditorChangeNotifications::ComponentChangedEvent written{};
    written.world = &World;
    written.entity = forest;
    written.componentType = ECS::GetComponentTypeId<Components::SplineComponent>();
    written.kind = Editor::EditorChangeNotifications::ChangeKind::Commit;
    Notifications.NotifyComponentChanged(written);
    EXPECT_TRUE(OutlineOf(forest).Closed) << "a region written open stayed open";
}

// Each region the Mark-up tool draws is titled "Region <n>" with the first number no mark-up's title
// has, so a deleted region's number is the next one drawn.
TEST_F(MarkupRegionInspectorTest, EachDrawnRegionTakesTheFirstFreeRegionNumber)
{
    EXPECT_EQ(DrawRegion(kForest), "Region 1");
    EXPECT_EQ(DrawRegion(kForest), "Region 2");
    EXPECT_EQ(DrawRegion(kForest), "Region 3");

    ECS::EntityHandle second{};
    World.Query<ECS::Read<Components::Markup>, ECS::Read<Components::Name>>().Each(
        [&second](ECS::EntityHandle entity, const Components::Markup&, const Components::Name& name) {
            if (name.View() == "Region 2")
                second = entity;
        });
    ASSERT_TRUE(second.IsValid()) << "no mark-up is titled Region 2";
    World.DestroyEntityImmediate(second);
    EXPECT_EQ(DrawRegion(kForest), "Region 2") << "the deleted region's number was not taken again";
    EXPECT_EQ(DrawRegion(kForest), "Region 4");
}

// A recorded lasso, a 200 m circle drawn at the spline brush's 1 m spacing with a hand's wobble,
// becomes tens of knots, every one on the stroke, the outline within the tolerance of it.
TEST(MarkupLasso, ARecordedStrokeKeepsTensOfKnotsWithinTheTolerance)
{
    constexpr float kRadius = 100.0f;
    constexpr float kTurn = 6.28318531f; // radians in a circle
    std::vector<Vector3> stroke;
    for (int i = 0; i < 620; ++i)
    {
        const float angle = kTurn * static_cast<float>(i) / 628.0f; // released short of the start
        const float wobble = 0.3f * std::sin(static_cast<float>(i) * 0.7f);
        stroke.emplace_back((kRadius + wobble) * std::cos(angle), 12.0f, (kRadius + wobble) * std::sin(angle));
    }
    const std::vector<Vector2> knots = Editor::SimplifyLassoStroke(stroke);
    EXPECT_GE(knots.size(), 10u);
    EXPECT_LE(knots.size(), 60u) << "a 200 m lasso keeps tens of knots, not hundreds";
    EXPECT_FALSE(MarkupECS::CheckRegionOutline(knots).has_value()) << "the lasso is not a valid outline";
    // The tolerance is 1 % of the 283 m diagonal, clamped to 2.83 m: no stroke sample is farther
    // from the outline than that.
    for (const Vector3& sample : stroke)
        EXPECT_LE(MarkupECS::RegionOutlineDistance(Vector2(sample.x, sample.z), knots), 2.9f);
    EXPECT_NEAR(MarkupECS::RegionOutlineArea(knots), 0.5f * kTurn * kRadius * kRadius, 0.015f * kTurn * kRadius * kRadius);
}

// A lasso drawn as a figure eight, simplified as the tool simplifies it, is an outline the region
// rule refuses: the tool shows the notice and makes no region.
TEST(MarkupLasso, AFigureEightLassoIsRefused)
{
    constexpr float kTurn = 6.28318531f; // radians in a circle
    std::vector<Vector3> stroke;
    for (int i = 0; i < 400; ++i)
    {
        const float angle = kTurn * static_cast<float>(i) / 400.0f;
        stroke.emplace_back(80.0f * std::sin(angle), 0.0f, 40.0f * std::sin(2.0f * angle));
    }
    const std::vector<Vector2> knots = Editor::SimplifyLassoStroke(stroke);
    ASSERT_GE(knots.size(), 4u);
    EXPECT_TRUE(MarkupECS::CheckRegionOutline(knots).has_value()) << "a crossing lasso made a region";
}

// With no action registered on mark-ups the Mark-up section has no actions row and the panel row no
// menu; an action a module registers is then a button in the section and a row of the menu, each
// running it on that mark-up, and one that says why it cannot run is shown disabled. This is the
// only EditorTests test that registers actions, and the registry has no unregister, so "test.ask",
// "test.off" and "test.follow" stay registered for the rest of the process: later sections show
// their buttons.
TEST_F(MarkupRegionInspectorTest, AnActionShowsInTheSectionAndTheRowMenuOnceRegistered)
{
    const ECS::EntityHandle forest = CreateRegion(kForest);
    ASSERT_TRUE(Editor::MarkupActionRegistry::Get().GetActions().empty());
    EXPECT_FALSE(HasClassBelow(*BuildSection<Components::Markup>(forest), "markup-actions"));
    EXPECT_TRUE(Editor::BuildMarkupActionMenuItems(World, forest).empty());

    static std::vector<ECS::EntityHandle> s_Asked;
    s_Asked.clear();
    Editor::MarkupActionRegistry::Get().Register(
        {"test.ask", "Ask about it", "", [](const ECS::World&, ECS::EntityHandle entity) { s_Asked.push_back(entity); }});

    const std::unique_ptr<UIElement> section = BuildSection<Components::Markup>(forest);
    Button* ask = nullptr;
    for (Button* button : FindAll<Button>(*section))
    {
        if (button->HasClass("markup-action") && button->GetText() == "Ask about it")
            ask = button;
    }
    ASSERT_NE(ask, nullptr);
    ask->TriggerClick();

    const std::vector<ContextMenuManipulator::Item> menu = Editor::BuildMarkupActionMenuItems(World, forest);
    const auto row = std::find_if(menu.begin(), menu.end(),
                                  [](const ContextMenuManipulator::Item& item) { return item.Path == "Ask about it"; });
    ASSERT_NE(row, menu.end());
    row->OnActivate();
    EXPECT_EQ(s_Asked, (std::vector<ECS::EntityHandle>{forest, forest}));

    // An action that says why it cannot run is a disabled button with the reason as its tooltip and a
    // disabled menu row. "test.off" stays registered too.
    Editor::MarkupActionRegistry::Get().Register(
        {"test.off", "Not now", "", [](const ECS::World&, ECS::EntityHandle) {},
         [](const ECS::World&, ECS::EntityHandle) { return std::string("Give it a title, then ask"); }});
    const std::unique_ptr<UIElement> offSection = BuildSection<Components::Markup>(forest);
    Button* off = nullptr;
    for (Button* button : FindAll<Button>(*offSection))
    {
        if (button->GetText() == "Not now")
            off = button;
    }
    ASSERT_NE(off, nullptr);
    EXPECT_FALSE(off->IsEnabled());
    EXPECT_EQ(off->GetTooltip(), "Give it a title, then ask");
    const std::vector<ContextMenuManipulator::Item> offMenu = Editor::BuildMarkupActionMenuItems(World, forest);
    const auto offRow = std::find_if(offMenu.begin(), offMenu.end(),
                                     [](const ContextMenuManipulator::Item& item) { return item.Path == "Not now"; });
    ASSERT_NE(offRow, offMenu.end());
    EXPECT_EQ(offRow->Flags & MenuItemFlag_Disabled, MenuItemFlag_Disabled);

    // The reason is checked again each frame, so an edit the section is not rebuilt for (a title
    // typed in the header) turns the button on. "test.follow" stays registered too.
    static bool s_Named = false;
    Editor::MarkupActionRegistry::Get().Register(
        {"test.follow", "Follow", "", [](const ECS::World&, ECS::EntityHandle) {},
         [](const ECS::World&, ECS::EntityHandle) { return s_Named ? std::string() : std::string("Name it first"); }});
    std::vector<std::function<void()>> frameCallbacks;
    const std::unique_ptr<UIElement> followSection = BuildSection<Components::Markup>(forest, &frameCallbacks);
    Button* follow = nullptr;
    for (Button* button : FindAll<Button>(*followSection))
    {
        if (button->GetText() == "Follow")
            follow = button;
    }
    ASSERT_NE(follow, nullptr);
    EXPECT_FALSE(follow->IsEnabled());
    s_Named = true;
    for (const std::function<void()>& callback : frameCallbacks)
        callback();
    EXPECT_TRUE(follow->IsEnabled());
    EXPECT_EQ(follow->GetTooltip(), "");
}
