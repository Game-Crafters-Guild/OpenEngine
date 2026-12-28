// Bounded Inspector rows preserve partial input. The default Inspector's float64 row
// also shows, commits and drags the exact double.
// Built in process over a live World, as in InspectorLabelRowTests.

#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Inspectors/DefaultComponentInspector.h"
#include "Inspectors/InspectorDragHelpers.h"

#include "Components/Rendering/Particles.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Input/KeyCodes.h"
#include "UI/Controls/DoubleField.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <limits>
#include <string>

using namespace GameEngine;

namespace
{

// A time 300 000 s out that a 32-bit float cannot hold: the float spacing there is 31 ms.
constexpr double kFarSeekTime = 300000.1234;
// Far enough past the label drag threshold to move the value.
constexpr float kDragDistancePx = 40.0f;

using EditorTesting::FindFirst;

std::string ShownText(UIElement& field)
{
    TextInput* editor = FindFirst<TextInput>(field);
    return editor ? editor->GetValue() : std::string();
}

void DispatchMouse(Label& label, EventId id, float x)
{
    UIEvent event{};
    event.Id = id;
    event.Button = 0;
    event.X = x;
    label.DispatchEvent(event);
}

class InspectorDoubleRowTest : public ::testing::Test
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

    void TearDown() override { InspectorDrag::ClearLabelDragState(); }

    // Renders a ParticlePlayback with `seekTime` and returns the Seek Time row's field and label.
    void Render(double seekTime)
    {
        Components::ParticlePlayback playback{};
        playback.SeekTime = seekTime;
        entity = world.Create(playback).GetHandle();
        InspectorContext context;
        context.Parent = &parent;
        context.World = &world;
        context.Entity = entity;
        context.Undo = &undo;
        ASSERT_TRUE(RenderDefaultComponentInspector(context, ECS::GetComponentTypeId<Components::ParticlePlayback>()));
        field = FindFirst<DoubleField>(parent);
        ASSERT_NE(field, nullptr);
        label = FindFirst<Label>(*field->GetParent()->GetParent());
        ASSERT_NE(label, nullptr);
        ASSERT_EQ(label->GetText(), "Seek Time");
    }

    double StoredSeekTime() { return world.GetComponent<Components::ParticlePlayback>(entity)->SeekTime; }

    ECS::World world{nullptr};
    Editor::UndoRedoService undo;
    UIElement parent{"div"};
    ECS::EntityHandle entity{};
    DoubleField* field = nullptr;
    Label* label = nullptr;
};

template <typename Field>
void ExpectDecimalInBoundedRow(typename Field::ValueType maximum)
{
    using Value = typename Field::ValueType;
    UIElement parent{"div"};
    Value preview = 0;
    Value committed = 0;
    Field* field = InspectorDrag::AddFloatRowWithDrag<Field>(
        &parent, "Scale", Value{1}, [&preview](Value v) { preview = v; },
        [&committed](Value v) { committed = v; }, Value{1}, nullptr, Value{0.25}, maximum);
    field->OnFocusChanged(true);
    TextInput* input = FindFirst<TextInput>(*field);
    ASSERT_NE(input, nullptr);
    input->SetValue("");
    input->OnChar('0');
    EXPECT_EQ(input->GetValue(), "0");
    EXPECT_EQ(preview, Value{0.25});
    input->OnChar('.');
    input->OnChar('5');
    EXPECT_EQ(input->GetValue(), "0.5");
    EXPECT_EQ(preview, Value{0.5});
    EXPECT_EQ(committed, Value{0});
    input->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    EXPECT_EQ(committed, Value{0.5});
    EXPECT_EQ(field->GetValue(), Value{0.5});
}

} // namespace

TEST(InspectorBoundedRowTest, AFloatKeepsTheLeadingZeroWhileThePreviewStaysInRange)
{
    ExpectDecimalInBoundedRow<FloatField>(2.0f);
}

TEST(InspectorBoundedRowTest, ADoubleKeepsTheLeadingZeroWhileThePreviewStaysInRange)
{
    ExpectDecimalInBoundedRow<DoubleField>(2.0);
}

TEST(InspectorBoundedRowTest, AMinimumAloneKeepsTheLeadingZero)
{
    ExpectDecimalInBoundedRow<FloatField>(std::numeric_limits<float>::infinity());
}

// The unfocused text needs a layout pass to choose its form, so the test reads the editing form.
TEST_F(InspectorDoubleRowTest, TheRowShowsTheExactDouble)
{
    ASSERT_NO_FATAL_FAILURE(Render(kFarSeekTime));
    EXPECT_EQ(field->GetValue(), kFarSeekTime);
    field->OnFocusChanged(true);
    EXPECT_EQ(ShownText(*field), "300000.1234");
}

TEST_F(InspectorDoubleRowTest, ATypedValueCommitsTheExactDouble)
{
    ASSERT_NO_FATAL_FAILURE(Render(0.0));
    field->OnFocusChanged(true);
    TextInput* editor = FindFirst<TextInput>(*field);
    ASSERT_NE(editor, nullptr);
    editor->OnKey(Input::kKeyCode_End, 0, nullptr);
    while (!editor->GetValue().empty())
        editor->OnKey(Input::kKeyCode_Backspace, 0, nullptr);
    for (const char c : std::string("300000.1234"))
        editor->OnChar(static_cast<unsigned int>(c));
    field->OnFocusChanged(false);
    EXPECT_EQ(StoredSeekTime(), kFarSeekTime);
    EXPECT_EQ(undo.GetUndoCount(), 1u);
}

// A drag that a rebuild interrupts commits through the field's own value-changed call.
TEST_F(InspectorDoubleRowTest, AnInterruptedLabelDragCommitsTheDraggedDouble)
{
    ASSERT_NO_FATAL_FAILURE(Render(kFarSeekTime));
    DispatchMouse(*label, kEventMouseDown, 0.0f);
    DispatchMouse(*label, kEventMouseMove, kDragDistancePx);
    const double dragged = field->GetValue();
    ASSERT_NE(dragged, kFarSeekTime);
    EXPECT_EQ(undo.GetUndoCount(), 0u);

    InspectorDrag::FinalizeAndClearLabelDragState();
    EXPECT_EQ(StoredSeekTime(), dragged);
    EXPECT_EQ(undo.GetUndoCount(), 1u);
}

// A label drag adds the pointer movement to the exact double that the drag starts from.
TEST_F(InspectorDoubleRowTest, ALabelDragMovesTheExactDoubleByThePointerMovement)
{
    ASSERT_NO_FATAL_FAILURE(Render(kFarSeekTime));
    DispatchMouse(*label, kEventMouseDown, 0.0f);
    DispatchMouse(*label, kEventMouseMove, kDragDistancePx);
    constexpr double kExpectedSeekTime =
        kFarSeekTime + static_cast<double>(kDragDistancePx * InspectorDrag::kInspectorDragFloatSensitivity);
    EXPECT_EQ(field->GetValue(), kExpectedSeekTime);

    InspectorDrag::FinalizeAndClearLabelDragState();
    EXPECT_EQ(StoredSeekTime(), kExpectedSeekTime);
}
