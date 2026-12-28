// A held Enter or Space arrives as one press and then as repeats. It acts once, with its press, so it does not answer a
// question that the press opened. Only an element that writes text with the key takes the repeats.

#include <gtest/gtest.h>

#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/TextArea.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Toggle.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"

#include <memory>
#include <string>
#include <utility>

using namespace GameEngine;

namespace
{

// A window with the elements that a test adds. The window counts the keys that no element in it takes.
class HeldActivationKeyTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        auto window = std::make_unique<UIElement>();
        m_Window = window.get();
        m_Window->RegisterEventHandler(kEventKeyDown, [this](UIEvent&) { ++m_KeysOfTheWindow; });
        m_Ui.SetRoot(std::move(window));
    }

    template <typename T>
    T& Add(const char* id)
    {
        auto element = std::make_unique<T>();
        T& added = *element;
        added.SetId(id);
        m_Window->AddChild(std::move(element));
        return added;
    }

    // One press, three repeats and the release. The system sends `character` after the press and after each repeat, when
    // it is not 0. True when the UI took the press and each repeat.
    bool Hold(int key, char character = 0)
    {
        const auto type = [this, character]
        {
            if (character != 0)
                m_Ui.OnChar(static_cast<unsigned int>(character));
        };
        const bool isPressTaken = m_Ui.OnKey(key, Input::kKeyActionPress, 0);
        type();
        for (int repeat = 0; repeat < 3; ++repeat)
        {
            EXPECT_EQ(m_Ui.OnKey(key, Input::kKeyActionRepeat, 0), isPressTaken) << "repeat " << repeat;
            type();
        }
        m_Ui.OnKey(key, Input::kKeyActionRelease, 0);
        return isPressTaken;
    }

    UIManager m_Ui{nullptr};
    UIElement* m_Window = nullptr;
    int m_KeysOfTheWindow = 0;
};

TEST_F(HeldActivationKeyTests, AButtonClicksOnceForEachPress)
{
    auto& button = Add<Button>("save");
    int clicks = 0;
    button.RegisterEventHandler(kEventButtonClick, [&clicks](UIEvent&) { ++clicks; });
    m_Ui.FocusElement(&button);
    EXPECT_TRUE(Hold(Input::kKeyCode_Enter));
    EXPECT_EQ(clicks, 1);
    EXPECT_TRUE(Hold(Input::kKeyCode_Space));
    EXPECT_EQ(clicks, 2);
    EXPECT_TRUE(Hold(Input::kKeyCode_NumPadEnter));
    EXPECT_EQ(clicks, 3);
    EXPECT_EQ(m_KeysOfTheWindow, 0) << "a key went past the button";
}

TEST_F(HeldActivationKeyTests, AToggleChangesOnceForEachPress)
{
    auto& toggle = Add<Toggle>("mute");
    m_Ui.FocusElement(&toggle);
    bool isOn = false;
    for (const int key : {Input::kKeyCode_Enter, Input::kKeyCode_NumPadEnter, Input::kKeyCode_Space})
    {
        EXPECT_TRUE(Hold(key));
        isOn = !isOn;
        EXPECT_EQ(toggle.IsChecked(), isOn);
    }
    EXPECT_EQ(m_KeysOfTheWindow, 0) << "a key went past the toggle";
}

// The press asks a question, and the question takes the focus.
TEST_F(HeldActivationKeyTests, AQuestionThatThePressOpensGetsNoAnswerFromTheRepeats)
{
    auto& remove = Add<Button>("remove");
    auto& confirm = Add<Button>("confirm");
    int removed = 0;
    remove.RegisterEventHandler(kEventButtonClick, [this, &confirm](UIEvent&) { m_Ui.FocusElement(&confirm); });
    confirm.RegisterEventHandler(kEventButtonClick, [&removed](UIEvent&) { ++removed; });
    m_Ui.FocusElement(&remove);
    Hold(Input::kKeyCode_Enter);
    EXPECT_EQ(removed, 0);
    Hold(Input::kKeyCode_Enter);
    EXPECT_EQ(removed, 1);
}

TEST_F(HeldActivationKeyTests, TheEnterActionOfAFieldRunsOnceForEachPress)
{
    auto& name = Add<TextField>("name");
    int saves = 0;
    name.SetOnEnter([&saves] { ++saves; });
    m_Ui.FocusElement(&name);
    Hold(Input::kKeyCode_Enter);
    Hold(Input::kKeyCode_NumPadEnter);
    EXPECT_EQ(saves, 2);
}

// A system can send Enter as a character too. It adds no line to the ones of the key.
TEST_F(HeldActivationKeyTests, ATextAreaBreaksALineForEachRepeatAndAMessageIsSentOnce)
{
    auto& text = Add<TextArea>("text");
    m_Ui.FocusElement(&text);
    for (const char character : {'\0', '\n'})
    {
        SCOPED_TRACE(character == 0 ? "the key alone" : "the key and its character");
        text.SetValue("");
        text.SetOnSubmit({});
        EXPECT_TRUE(Hold(Input::kKeyCode_Enter, character));
        EXPECT_EQ(text.GetValue(), "\n\n\n\n");

        text.SetValue("Hello");
        int sent = 0;
        text.SetOnSubmit([&sent, &text]
                         {
                             ++sent;
                             text.SetValue("");
                         });
        Hold(Input::kKeyCode_Enter, character);
        EXPECT_EQ(sent, 1);
        EXPECT_EQ(text.GetValue(), "") << "the next message starts with empty lines";
    }
}

// The spaces come as text and not as a key, so a held Space writes on.
TEST_F(HeldActivationKeyTests, AHeldSpaceWritesASpaceForEachRepeat)
{
    auto& name = Add<TextField>("name");
    m_Ui.FocusElement(&name);
    EXPECT_TRUE(Hold(Input::kKeyCode_Space, ' '));
    EXPECT_EQ(name.GetValue(), "    ");

    auto& text = Add<TextArea>("text");
    m_Ui.FocusElement(&text);
    EXPECT_TRUE(Hold(Input::kKeyCode_Space, ' '));
    EXPECT_EQ(text.GetValue(), "    ");
}

// The press opens a text area, such as "Add a comment". Enter that is still down breaks no line there.
TEST_F(HeldActivationKeyTests, ATextAreaThatThePressOpensGetsNoRepeat)
{
    auto& add = Add<Button>("add");
    auto& comment = Add<TextArea>("comment");
    add.RegisterEventHandler(kEventButtonClick, [this, &comment](UIEvent&) { m_Ui.FocusElement(&comment); });
    m_Ui.FocusElement(&add);
    Hold(Input::kKeyCode_Enter);
    EXPECT_EQ(comment.GetValue(), "");
}

// The game and the shortcuts behind the UI get a held key as before when no element takes its press. Another key, such
// as an arrow, repeats for every element.
TEST_F(HeldActivationKeyTests, AKeyThatNoElementTakesGoesOnAndAnotherKeyRepeats)
{
    m_Ui.FocusElement(&Add<UIElement>("panel"));
    EXPECT_FALSE(Hold(Input::kKeyCode_Space));
    m_KeysOfTheWindow = 0;
    EXPECT_FALSE(Hold(Input::kKeyCode_Down));
    EXPECT_EQ(m_KeysOfTheWindow, 4);
}

} // namespace
