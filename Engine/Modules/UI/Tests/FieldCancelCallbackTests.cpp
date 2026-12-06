// The cancel callback runs in place of ValueChanged when Escape, or a refused text in an edit that started mixed,
// ends an edit: the field returns to its start value and mixed state, and the host puts back what the previews wrote.
// Enter commits, and a field without the callback announces the start value.

#include <gtest/gtest.h>

#include "Input/KeyCodes.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Vector3Field.h"
#include "UI/UIEvents.h"

#include <cstddef>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr char kMixedDash[] = "\xE2\x80\x94";  // U+2014 em dash

// The text that the field's editor shows.
std::string EditorText(const UIElement& field)
{
    for (const auto& child : field.GetChildren())
        if (const auto* editor = dynamic_cast<const TextInput*>(child.get()))
            return editor->GetValue();
    return {};
}

// Whether the field starts mixed, and whether it has a cancel callback.
enum class FieldSetup
{
    MixedWithCancel,
    SingleWithCancel,
    SingleWithoutCancel,
};

// A focused field that holds `start` and records what it announces.
template <class Field>
struct RecordingField
{
    Field Control;
    std::vector<typename Field::ValueType> Previews;
    std::vector<typename Field::ValueType> Changes;
    int Cancels = 0;

    RecordingField(typename Field::ValueType start, FieldSetup setup)
    {
        Control.SetValue(start);
        if (setup == FieldSetup::MixedWithCancel)
            Control.SetMixed();
        Control.SetOnValueChanging([this](const auto& value) { Previews.push_back(value); });
        Control.SetOnValueChanged([this](const auto& value) { Changes.push_back(value); });
        if (setup != FieldSetup::SingleWithoutCancel)
            Control.SetOnCancel([this] { ++Cancels; });
        Control.OnFocusChanged(true);
    }
};

} // namespace

TEST(FieldCancelCallbackTests, EscapeAfterTypingInAMixedFloatFieldRunsOnlyTheCancelCallback)
{
    RecordingField<FloatField> recording(1.0f, FieldSetup::MixedWithCancel);
    recording.Control.OnChar(static_cast<unsigned int>('5'));
    ASSERT_EQ(recording.Previews, std::vector<float>{5.0f}) << "typing previews the typed value";

    recording.Control.OnKey(Input::kKeyCode_Escape, 0, nullptr);
    recording.Control.OnFocusChanged(false);

    EXPECT_EQ(recording.Cancels, 1);
    EXPECT_TRUE(recording.Changes.empty()) << "Escape announced " << recording.Changes.front();
    EXPECT_EQ(recording.Control.GetValue(), 1.0f);
    EXPECT_TRUE(recording.Control.IsMixed());
    EXPECT_EQ(EditorText(recording.Control), kMixedDash);
}

TEST(FieldCancelCallbackTests, EscapeAfterTypingInAnIntFieldRestoresTheStartValue)
{
    RecordingField<IntField> recording(3, FieldSetup::SingleWithCancel);
    recording.Control.OnChar(static_cast<unsigned int>('9'));
    ASSERT_EQ(recording.Control.GetValue(), 9);

    recording.Control.OnKey(Input::kKeyCode_Escape, 0, nullptr);
    recording.Control.OnFocusChanged(false);

    EXPECT_EQ(recording.Cancels, 1);
    EXPECT_TRUE(recording.Changes.empty());
    EXPECT_EQ(recording.Control.GetValue(), 3);
    EXPECT_FALSE(recording.Control.IsMixed());
    EXPECT_EQ(EditorText(recording.Control), "3");
}

TEST(FieldCancelCallbackTests, EnterAfterTypingCommitsAndRunsNoCancelCallback)
{
    RecordingField<FloatField> recording(1.0f, FieldSetup::MixedWithCancel);
    recording.Control.OnChar(static_cast<unsigned int>('5'));

    recording.Control.OnKey(Input::kKeyCode_Enter, 0, nullptr);
    recording.Control.OnFocusChanged(false);

    EXPECT_EQ(recording.Cancels, 0);
    EXPECT_EQ(recording.Changes, std::vector<float>{5.0f});
    EXPECT_FALSE(recording.Control.IsMixed());
}

namespace
{

// Types a text that no number field parses, then ends the edit with Enter and a blur.
template <class Field>
void EndOnARefusedText(Field& control)
{
    for (const char c : std::string("abc"))
        control.OnChar(static_cast<unsigned int>(c));
    control.OnKey(Input::kKeyCode_Enter, 0, nullptr);
    control.OnFocusChanged(false);
}

// A refused text ends an edit that started mixed at its start, as Escape does: no value is committed.
template <class Field>
void ExpectARefusedTextKeepsTheFieldMixed(typename Field::ValueType start)
{
    RecordingField<Field> recording(start, FieldSetup::MixedWithCancel);
    EndOnARefusedText(recording.Control);

    EXPECT_EQ(recording.Cancels, 1);
    EXPECT_TRUE(recording.Changes.empty()) << "the refused text announced " << recording.Changes.front();
    EXPECT_EQ(recording.Control.GetValue(), start);
    EXPECT_TRUE(recording.Control.IsMixed());
    EXPECT_EQ(EditorText(recording.Control), kMixedDash);
}

} // namespace

TEST(FieldCancelCallbackTests, ARefusedTextInAMixedFieldKeepsItMixedAndCommitsNothing)
{
    ExpectARefusedTextKeepsTheFieldMixed<FloatField>(5.0f);
    ExpectARefusedTextKeepsTheFieldMixed<IntField>(5);
}

// A host value write during an edit that started mixed sets one value: a refused text after it commits that value.
TEST(FieldCancelCallbackTests, AHostValueWriteDuringAMixedEditEndsTheMixedStateThatARefusedTextKeeps)
{
    for (const bool notify : {true, false})
    {
        RecordingField<FloatField> recording(5.0f, FieldSetup::MixedWithCancel);
        if (notify)
            recording.Control.SetValue(7.0f);
        else
            recording.Control.SetValueWithoutNotify(7.0f);
        EndOnARefusedText(recording.Control);

        const char* write = notify ? "SetValue" : "SetValueWithoutNotify";
        EXPECT_EQ(recording.Cancels, 0) << write;
        EXPECT_EQ(recording.Changes, std::vector<float>{7.0f}) << write;
        EXPECT_EQ(recording.Control.GetValue(), 7.0f) << write;
        EXPECT_FALSE(recording.Control.IsMixed()) << write;
        EXPECT_EQ(EditorText(recording.Control), "7") << write;
    }
}

// A host SetMixed during an edit makes the field mixed: a refused text after it ends the edit mixed, as Escape does.
TEST(FieldCancelCallbackTests, AHostSetMixedDuringAnEditIsTheMixedStateThatARefusedTextKeeps)
{
    RecordingField<FloatField> recording(5.0f, FieldSetup::SingleWithCancel);
    recording.Control.SetMixed();
    EndOnARefusedText(recording.Control);

    EXPECT_EQ(recording.Cancels, 1);
    EXPECT_TRUE(recording.Changes.empty()) << "the refused text announced " << recording.Changes.front();
    EXPECT_EQ(recording.Control.GetValue(), 5.0f);
    EXPECT_TRUE(recording.Control.IsMixed());
    EXPECT_EQ(EditorText(recording.Control), kMixedDash);
}

// The latest host write during an edit decides: a value write after SetMixed ends the mixed state again.
TEST(FieldCancelCallbackTests, AHostValueWriteAfterAHostSetMixedDuringAnEditEndsTheMixedState)
{
    RecordingField<FloatField> recording(5.0f, FieldSetup::SingleWithCancel);
    recording.Control.SetMixed();
    recording.Control.SetValueWithoutNotify(7.0f);
    EndOnARefusedText(recording.Control);

    EXPECT_EQ(recording.Cancels, 0);
    EXPECT_EQ(recording.Control.GetValue(), 7.0f);
    EXPECT_FALSE(recording.Control.IsMixed());
    EXPECT_EQ(EditorText(recording.Control), "7");
}

// A write-back from the field's own ValueChanging follows the edit: an edit that started mixed still ends mixed.
TEST(FieldCancelCallbackTests, AWriteBackDuringAMixedEditKeepsTheMixedStateThatARefusedTextKeeps)
{
    RecordingField<FloatField> recording(5.0f, FieldSetup::MixedWithCancel);
    FloatField& control = recording.Control;
    control.SetOnValueChanging([&control](float value) { control.SetValueWithoutNotify(value); });
    control.OnChar(static_cast<unsigned int>('1'));
    control.OnChar(static_cast<unsigned int>('2'));
    ASSERT_EQ(control.GetValue(), 12.0f) << "typing previews the typed value";
    EndOnARefusedText(control);

    EXPECT_EQ(recording.Cancels, 1);
    EXPECT_TRUE(recording.Changes.empty()) << "the refused text announced " << recording.Changes.front();
    EXPECT_EQ(control.GetValue(), 5.0f);
    EXPECT_TRUE(control.IsMixed());
    EXPECT_EQ(EditorText(control), kMixedDash);
}

TEST(FieldCancelCallbackTests, AFieldWithoutACancelCallbackAnnouncesTheStartValueOnEscape)
{
    RecordingField<FloatField> recording(1.0f, FieldSetup::SingleWithoutCancel);
    recording.Control.OnChar(static_cast<unsigned int>('5'));

    recording.Control.OnKey(Input::kKeyCode_Escape, 0, nullptr);

    EXPECT_EQ(recording.Changes, std::vector<float>{1.0f});
    EXPECT_FALSE(recording.Control.NotifyCancelled()) << "no callback takes the cancel";
}

namespace
{

// A three-axis field at (1, 2, 3) with a cancel callback, recording what it announces and the value that the cancel
// callback reads.
struct RecordingVector3Field
{
    Vector3Field Control;
    std::vector<Rendering::Vector3> Changes;
    std::vector<Rendering::Vector3> ValuesInCancel;

    RecordingVector3Field()
    {
        Control.SetValue(Rendering::Vector3(1.0f, 2.0f, 3.0f));
        Control.SetOnValueChanged([this](const Rendering::Vector3& value) { Changes.push_back(value); });
        Control.SetOnCancel([this] { ValuesInCancel.push_back(Control.GetValue()); });
    }

    // The child of type T at `index` among the children of that type: the axis labels and fields go X, Y, Z.
    template <class T>
    T* AxisChild(std::size_t index)
    {
        std::size_t seen = 0;
        for (const auto& child : Control.GetChildren())
            if (auto* found = dynamic_cast<T*>(child.get()); found && seen++ == index)
                return found;
        return nullptr;
    }
};

void DispatchMouse(UIElement& element, EventId id, float x)
{
    UIEvent event{};
    event.Id = id;
    event.Button = 0;
    event.X = x;
    element.DispatchEvent(event);
}

} // namespace

TEST(FieldCancelCallbackTests, EscapeAfterTypingInAVector3AxisRunsOnlyTheFieldsCancelCallback)
{
    RecordingVector3Field recording;
    FloatField* y = recording.AxisChild<FloatField>(1);
    ASSERT_NE(y, nullptr);
    y->OnFocusChanged(true);
    y->OnChar(static_cast<unsigned int>('5'));
    ASSERT_EQ(recording.Control.GetValue().y, 5.0f) << "typing previews the typed value";

    y->OnKey(Input::kKeyCode_Escape, 0, nullptr);
    y->OnFocusChanged(false);

    ASSERT_EQ(recording.ValuesInCancel.size(), 1u);
    EXPECT_EQ(recording.ValuesInCancel.front().y, 2.0f) << "the cancel callback reads the start value";
    EXPECT_TRUE(recording.Changes.empty());
    EXPECT_EQ(recording.Control.GetValue().y, 2.0f);
}

TEST(FieldCancelCallbackTests, ACancelledVector3AxisLabelDragRunsOnlyTheFieldsCancelCallback)
{
    RecordingVector3Field recording;
    Label* xLabel = recording.AxisChild<Label>(0);
    ASSERT_NE(xLabel, nullptr);
    constexpr float kPastTheDragThresholdPx = 40.0f;
    DispatchMouse(*xLabel, kEventMouseDown, 0.0f);
    DispatchMouse(*xLabel, kEventMouseMove, kPastTheDragThresholdPx);
    ASSERT_NE(recording.Control.GetValue().x, 1.0f) << "the drag moves the value";

    DispatchMouse(*xLabel, kEventMouseCancel, kPastTheDragThresholdPx);

    ASSERT_EQ(recording.ValuesInCancel.size(), 1u);
    EXPECT_EQ(recording.ValuesInCancel.front().x, 1.0f) << "the cancel callback reads the start value";
    EXPECT_TRUE(recording.Changes.empty());
    EXPECT_EQ(recording.Control.GetValue().x, 1.0f);
}
