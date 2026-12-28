// UIEvent::ClickCount: a click of a button says whether it is the second one of a double click.

#include <gtest/gtest.h>

#include "IsolatedUIFixture.h"

#include "Mathematics/Rect.h"
#include "UI/Controls/Button.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

#include <vector>

using GameEngine::UITesting::IsolatedUIFixture;
using namespace GameEngine;

namespace
{

// The presses come faster than the double click time of any system. A press farther away on the button begins a new row,
// and so does a press of another button.
TEST(ClickCountTests, QuickPressesAtOnePointCountUpAndAnotherPointBeginsAgain)
{
    IsolatedUIFixture fixture;
    const bool isBuilt = fixture.Build(1.0f, R"(<uielement id="root"><button id="save"/></uielement>)",
                                       "#root { width: 800px; height: 600px; } #save { width: 200px; height: 40px; }");
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(isBuilt) << fixture.Diagnostic();
    UIManager& ui = fixture.Manager();
    UIElement* const save = fixture.Element("save");
    ASSERT_NE(save, nullptr);
    std::vector<int> counts;
    save->RegisterEventHandler(kEventButtonClick, [&counts](UIEvent& e) { counts.push_back(e.ClickCount); });
    const auto click = [&ui, rect = save->GetWindowRect()](float x)
    {
        ui.OnMouseMove(rect.X + x, rect.Y + rect.Height * 0.5f);
        ui.OnMouseButton(0, true);
        ui.OnMouseButton(0, false);
    };
    click(40.0f);
    click(43.0f);
    click(120.0f);
    ui.OnMouseButton(1, true);
    ui.OnMouseButton(1, false);
    click(120.0f);
    dynamic_cast<Button&>(*save).TriggerClick();
    EXPECT_EQ(counts, (std::vector<int>{1, 2, 1, 1, 0}));
}

} // namespace
