// The repaint queue and joined shapes: an element that feeds no joined shape queues only itself, so a
// document with no joined shape repaints as before; a part, and an element between a part and its
// group, also queue the group.

#include <gtest/gtest.h>

#include "IsolatedUIFixture.h"
#include "UIManagerShapeAccess.h"

#include "UI/UIElement.h"

using GameEngine::UITesting::IsolatedUIFixture;
using namespace GameEngine;

namespace
{

constexpr char kXml[] = R"(<uielement id="root"><uielement id="panel"><uielement id="row">)"
                        R"(<uielement id="label"/></uielement></uielement>)"
                        R"(<uielement id="bubble"><uielement id="holder"><uielement id="tail"/></uielement></uielement></uielement>)";
constexpr char kCss[] = "#root { width: 400px; height: 300px; }\n"
                        "#panel { width: 200px; height: 100px; background-color: #203040; }\n"
                        "#row { width: 100px; height: 20px; background-color: #405060; }\n"
                        "#label { width: 50px; height: 10px; background-color: #607080; }\n"
                        "#bubble { width: 200px; height: 100px; background-color: #203040; shape-group: box; }\n"
                        "#holder { width: 60px; height: 40px; }\n"
                        "#tail { width: 20px; height: 20px; shape-join: add; }\n";

} // namespace

TEST(ShapeRepaintQueue, AnElementThatFeedsNoJoinedShapeQueuesOnlyItself)
{
    IsolatedUIFixture fixture;
    const bool built = fixture.Build(1.0f, kXml, kCss);
    if (!fixture.DeviceAvailable())
        GTEST_SKIP() << "No Vulkan device available";
    ASSERT_TRUE(built) << fixture.Diagnostic();
    for (const char* id : {"panel", "row", "label", "bubble"})
    {
        SCOPED_TRACE(id);
        EXPECT_EQ(UIManagerShapeAccess::QueueRepaint(fixture.Manager(), *fixture.Element(id)), 1u);
    }
    fixture.StepFrame();
}

TEST(ShapeRepaintQueue, APartAndAnElementBetweenItAndItsGroupAlsoQueueTheGroup)
{
    for (const char* id : {"tail", "holder"})
    {
        SCOPED_TRACE(id);
        IsolatedUIFixture fixture;
        const bool built = fixture.Build(1.0f, kXml, kCss);
        if (!fixture.DeviceAvailable())
            GTEST_SKIP() << "No Vulkan device available";
        ASSERT_TRUE(built) << fixture.Diagnostic();
        EXPECT_EQ(UIManagerShapeAccess::QueueRepaint(fixture.Manager(), *fixture.Element(id)), 2u);
        fixture.StepFrame();
    }
}
