// A label drag on a toggle row turns the switch and calls the row's callback once, with all that the callback holds:
// a row of InspectorDrag::AddToggleRow, and a hand-built row that InspectorDrag::AutoSetupDragForInspector sets up.

#include <gtest/gtest.h>

#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Toggle.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UIElementSearch.h"

#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

// Farther than the label drag's threshold (InspectorDrag::SetupLabelDragToggle).
constexpr float kDragDistancePx = 40.0f;

void Dispatch(UIElement& element, EventId id, float x = 0.0f)
{
    UIEvent event{};
    event.Id = id;
    event.Button = 0;
    event.X = x;
    element.DispatchEvent(event);
}

// A drag to the right on `label`.
void DragRight(Label& label)
{
    Dispatch(label, kEventMouseDown);
    Dispatch(label, kEventMouseMove, kDragDistancePx);
    Dispatch(label, kEventMouseUp);
}

} // namespace

TEST(InspectorToggleRowLabelDrag, ALabelDragCallsTheRowCallbackOnceWithAllThatItHolds)
{
    UIElement parent;
    std::vector<std::string> calls;
    // Longer than a short string: a moved-from copy of the callback holds an empty name.
    const std::string name = "a name longer than the short string buffer";
    Toggle* toggle = InspectorDrag::AddToggleRow(&parent, "Casts Shadows", false,
                                                 [&calls, name](bool) { calls.push_back(name); });
    Label* label = EditorTesting::FindFirst<Label>(parent);
    ASSERT_NE(label, nullptr);

    DragRight(*label);

    EXPECT_TRUE(toggle->GetValue()) << "the drag to the right did not turn the switch on";
    ASSERT_EQ(calls.size(), 1u) << "one drag called the row's callback " << calls.size() << " times";
    EXPECT_EQ(calls.front(), name) << "the callback ran without what it holds";
}

TEST(InspectorToggleRowLabelDrag, ALabelDragOnAHandBuiltRowCallsItsCallbackOnce)
{
    UIElement parent;
    UIElement* row = InspectorUI::AddRow(&parent);
    Label* label = InspectorUI::AddLabel(row, "Global");
    Toggle* toggle = InspectorUI::AddToggle(InspectorUI::AddFieldContainer(row), false);
    int calls = 0;
    toggle->SetOnValueChanged([&calls](bool) { ++calls; });
    InspectorDrag::AutoSetupDragForInspector(&parent);

    DragRight(*label);

    EXPECT_TRUE(toggle->GetValue()) << "the drag to the right did not turn the switch on";
    EXPECT_EQ(calls, 1) << "one drag called the row's callback " << calls << " times";
}
