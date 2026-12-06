// A text field's commit callback runs when an edit ends, after the field commits: the value its owner
// reads is the committed text, and after Escape it is the text the edit started from. A mixed field
// whose edit ends on its dash stays mixed and runs no callback.

#include <gtest/gtest.h>

#include "Input/KeyCodes.h"
#include "UI/Controls/TextField.h"

#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr char kStartText[] = "Idle";
constexpr char kTypedText[] = "Idle run";
constexpr char kMixedDash[] = "\xE2\x80\x94";  // U+2014 em dash

// Puts the caret after the text, then types the characters of text that the field does not hold yet.
void TypeTo(TextField& field, const std::string& text)
{
    field.OnKey(Input::kKeyCode_End, 0, nullptr);
    for (size_t i = field.GetValue().size(); i < text.size(); ++i)
        field.OnChar(static_cast<unsigned int>(text[i]));
}

// A focused field that holds kStartText and records the value it holds each time its commit callback runs.
struct RecordingField
{
    TextField Field;
    std::vector<std::string> Commits;

    RecordingField()
    {
        Field.SetValue(kStartText);
        Field.SetOnCommit([this] { Commits.push_back(Field.GetValue()); });
        Field.OnFocusChanged(true);
    }
};

// The text that the field's editor shows.
std::string EditorText(const TextField& field)
{
    for (const auto& child : field.GetChildren())
        if (const auto* editor = dynamic_cast<const TextInput*>(child.get()))
            return editor->GetValue();
    return {};
}

} // namespace

TEST(TextFieldCommitCallbackTests, EscapeRestoresTheValueTheCallbackReads)
{
    RecordingField recording;
    TypeTo(recording.Field, kTypedText);
    ASSERT_EQ(recording.Field.GetValue(), kTypedText) << "typing previews the typed text";

    recording.Field.OnKey(Input::kKeyCode_Escape, 0, nullptr);

    EXPECT_EQ(recording.Field.GetValue(), kStartText);
    EXPECT_EQ(recording.Commits, std::vector<std::string>{kStartText}) << "the callback read the cancelled text";
}

TEST(TextFieldCommitCallbackTests, EnterAnnouncesTheTypedTextOnceThenRunsTheCallback)
{
    TextField field;
    field.SetValue(kStartText);
    std::vector<std::string> events;
    field.SetOnValueChanged([&events](const std::string& value) { events.push_back("changed:" + value); });
    field.SetOnCommit([&field, &events] { events.push_back("commit:" + field.GetValue()); });
    field.OnFocusChanged(true);
    TypeTo(field, kTypedText);

    field.OnKey(Input::kKeyCode_Enter, 0, nullptr);
    field.OnFocusChanged(false);

    EXPECT_EQ(events, (std::vector<std::string>{"changed:Idle run", "commit:Idle run"}));
}

// The dash of a multi-selection whose values differ is not a value: an edit that ends on it again leaves the
// field mixed with the value it started from, and runs no callback.
TEST(TextFieldCommitCallbackTests, EscapeAfterTypingInAMixedFieldLeavesItMixed)
{
    TextField field;
    field.SetValue(kStartText);
    field.SetMixed();
    std::vector<std::string> commits;
    field.SetOnCommit([&field, &commits] { commits.push_back(field.GetValue()); });
    field.OnFocusChanged(true);
    field.OnChar(static_cast<unsigned int>('Z'));
    ASSERT_FALSE(field.IsMixed()) << "typing ends the mixed state";

    field.OnKey(Input::kKeyCode_Escape, 0, nullptr);
    field.OnFocusChanged(false);

    EXPECT_TRUE(field.IsMixed());
    EXPECT_EQ(field.GetValue(), kStartText);
    EXPECT_EQ(EditorText(field), kMixedDash);
    EXPECT_TRUE(commits.empty()) << "the callback read " << (commits.empty() ? "" : commits.front());
}

TEST(TextFieldCommitCallbackTests, FocusLossCommitsTheTypedText)
{
    RecordingField recording;
    TypeTo(recording.Field, kTypedText);

    recording.Field.OnFocusChanged(false);

    EXPECT_EQ(recording.Commits, std::vector<std::string>{kTypedText});
    EXPECT_EQ(recording.Field.GetValue(), kTypedText);
}

TEST(TextFieldCommitCallbackTests, AFieldWithoutACallbackAnnouncesTheRestoredValueOnEscape)
{
    TextField field;
    field.SetValue(kStartText);
    std::vector<std::string> announced;
    field.SetOnValueChanged([&announced](const std::string& value) { announced.push_back(value); });
    field.OnFocusChanged(true);
    TypeTo(field, kTypedText);

    field.OnKey(Input::kKeyCode_Escape, 0, nullptr);

    EXPECT_EQ(field.GetValue(), kStartText);
    EXPECT_EQ(announced, std::vector<std::string>{kStartText});
}
