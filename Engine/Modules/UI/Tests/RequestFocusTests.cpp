// RequestFocus gives the focus to the element itself. The focus goes by ID, and another element of the window can have
// the same one, such as a button of a hidden dialog.

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <utility>

using namespace GameEngine;

namespace
{

class RequestFocusTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_First.SetRoot(std::make_unique<UIElement>());
        m_Second.SetRoot(std::make_unique<UIElement>());
    }

    // An element that takes the focus and remembers the last key under `name`.
    UIElement& AddKeyTaker(UIManager& window, const std::string& name)
    {
        auto made = std::make_unique<UIElement>();
        UIElement& added = *made;
        added.SetFocusable(true);
        added.RegisterEventHandler(kEventKeyDown, [this, name](UIEvent& e) {
            e.Handled = true;
            m_LastKeyWentTo = name;
        });
        window.GetRootElement()->AddChild(std::move(made));
        return added;
    }

    std::string KeyAfterFocusRequest(UIManager& window, UIElement& element)
    {
        element.RequestFocus();
        window.DrainDeferredActionsOnce();
        m_LastKeyWentTo = "nobody";
        (void)window.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0);
        (void)window.OnKey(Input::kKeyCode_Enter, Input::kKeyActionRelease, 0);
        return m_LastKeyWentTo;
    }

    UIManager m_First{nullptr};
    UIManager m_Second{nullptr};
    std::string m_LastKeyWentTo;
};

// An element without an ID gets an automatic one with its first focus.
TEST_F(RequestFocusTests, AnAutomaticIdBelongsToOneElementOfAllWindows)
{
    UIElement& moved = AddKeyTaker(m_First, "moved");
    ASSERT_EQ(KeyAfterFocusRequest(m_First, moved), "moved");
    m_Second.GetRootElement()->AddChild(m_First.GetRootElement()->TakeChild(&moved));

    EXPECT_EQ(KeyAfterFocusRequest(m_Second, AddKeyTaker(m_Second, "dialog")), "dialog");
    EXPECT_EQ(KeyAfterFocusRequest(m_Second, moved), "moved");
}

TEST_F(RequestFocusTests, TheSecondElementWithAnIdGetsTheKeys)
{
    AddKeyTaker(m_First, "button of the hidden dialog").SetId("cancel");
    UIElement& shown = AddKeyTaker(m_First, "button of the shown dialog");
    shown.SetId("cancel");
    EXPECT_EQ(KeyAfterFocusRequest(m_First, shown), "button of the shown dialog");
}

TEST_F(RequestFocusTests, AnElementWithAnIdOfItsOwnKeepsIt)
{
    UIElement& field = AddKeyTaker(m_First, "field");
    field.SetId("name-field");
    EXPECT_EQ(KeyAfterFocusRequest(m_First, field), "field");
    EXPECT_EQ(field.GetId(), "name-field");
}

} // namespace
