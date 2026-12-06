// The shared slider row cancel over two entities with different values: Escape during a slider drag of each shared
// builder, during a drag of the row's label, and after typing in a box that moves the slider, keeps each entity's
// value and adds no undo step.

#include <gtest/gtest.h>

#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"

#include "Components/ComponentRegistration.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Rendering/Core/Device.h"
#include "SharedHeadlessDevice.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"
#include "UI/Controls/TextField.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UIElementSearch.h"
#include "UIRgTestHarness.h"
#include "UndoRedo/UndoRedoService.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace InspectorComponentSliderRowCancelTestTypes
{
// One ranged length, drawn by each shared component slider row.
struct SliderRowLength
{
    float Width = 0.0f;
};
} // namespace InspectorComponentSliderRowCancelTestTypes

GE_REGISTER_COMPONENT_NO_ADD(InspectorComponentSliderRowCancelTestTypes::SliderRowLength, Width);
GE_REFLECT_COMPONENT_DONOTSERIALIZE(InspectorComponentSliderRowCancelTestTypes::SliderRowLength);
GE_REFLECT_FIELD_RANGE(InspectorComponentSliderRowCancelTestTypes::SliderRowLength, Width, 0.0f, 10.0f);

using namespace GameEngine;
using InspectorComponentSliderRowCancelTestTypes::SliderRowLength;

namespace
{

constexpr float kMinWidth = 0.0f;
constexpr float kMaxWidth = 10.0f;
constexpr float kPrimaryWidth = 1.0f;
constexpr float kSecondWidth = 2.0f;

enum class SliderRowBuilder
{
    ComponentFloat,
    ReflectedLength,
};

std::string BuilderTestName(const ::testing::TestParamInfo<SliderRowBuilder>& info)
{
    return info.param == SliderRowBuilder::ComponentFloat ? "ComponentFloatSliderRow" : "ReflectedLengthSliderRow";
}

void InitializeEngine()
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

using EditorTesting::FindFirst;

void SetWidth(SliderRowLength& length, float width)
{
    length.Width = width;
}

// One slider row over two entities with different values, in a real UIManager with the headless device. The primary
// entity is the first; the row mirrors its edits to the second.
class SliderRowUiTest : public ::testing::Test
{
  protected:
    static void SetUpTestSuite() { InitializeEngine(); }

    void SetUp() override
    {
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "Device init failed";
        UIRegistration::RegisterBuiltInControls();

        m_Entities.push_back(m_World.Create(SliderRowLength{kPrimaryWidth}).GetHandle());
        m_Entities.push_back(m_World.Create(SliderRowLength{kSecondWidth}).GetHandle());
        auto root = std::make_unique<UIElement>();
        root->SetId("root");
        ASSERT_NO_FATAL_FAILURE(BuildRow(*root));
        m_Slider = FindFirst<Slider>(*root);
        m_ValueField = FindFirst<FloatField>(*root);
        m_Label = FindFirst<Label>(*root);
        ASSERT_NE(m_Slider, nullptr);
        ASSERT_NE(m_ValueField, nullptr);
        ASSERT_NE(m_Label, nullptr);

        m_Ui = std::make_unique<UIManager>(m_Device);
        m_Ui->SetRoot(std::move(root));
        m_CssPath = std::filesystem::temp_directory_path() /
                    ("component_slider_row_" + std::to_string(reinterpret_cast<uintptr_t>(this)) + ".css");
        {
            std::ofstream css(m_CssPath);
            css << "#root { display: flex; flex-direction: column; width: 600px; height: 400px; }\n"
                   ".inspector-row { display: flex; flex-direction: row; width: 600px; height: 30px; }\n"
                   ".inspector-label { width: 100px; height: 26px; font-size: 14px; }\n"
                   ".slider { width: 200px; height: 20px; flex-shrink: 0; }\n";
        }
        ASSERT_TRUE(m_Ui->AttachStyleFromFile(m_CssPath.string()));
        m_Rg = std::make_unique<UiRgHarness>(m_Device);
        for (int i = 0; i < 4; ++i)
            Pump();
        ASSERT_GT(m_Slider->GetLayoutWidth(), 0.0f);
        ASSERT_GT(m_Label->GetLayoutWidth(), 0.0f);
    }

    void TearDown() override
    {
        InspectorDrag::ClearLabelDragState();
        m_Rg.reset();
        m_Ui.reset();
        std::error_code ignored;
        std::filesystem::remove(m_CssPath, ignored);
    }

    virtual void BuildRow(UIElement& root) = 0;

    void Pump()
    {
        m_Ui->Update(0.016f, /*interactive=*/true);
        DriveUiRender(*m_Ui, *m_Rg);
    }

    void Release()
    {
        m_Ui->OnMouseButton(0, false);
        Pump();
    }

    float StoredWidth(std::size_t index) { return m_World.GetComponent<SliderRowLength>(m_Entities[index])->Width; }

    // First member: destroyed last, after the UIManager released its buffers.
    SharedDeviceReleaseRetirement m_ReleaseRetirement;
    ECS::World m_World{nullptr};
    Editor::UndoRedoService m_Undo;
    std::vector<ECS::EntityHandle> m_Entities;
    Rendering::IDevice* m_Device = nullptr;
    std::unique_ptr<UIManager> m_Ui;
    std::unique_ptr<UiRgHarness> m_Rg;
    Slider* m_Slider = nullptr;
    FloatField* m_ValueField = nullptr;
    Label* m_Label = nullptr;
    std::filesystem::path m_CssPath;
};

class InspectorComponentSliderRowCancelTest : public SliderRowUiTest,
                                              public ::testing::WithParamInterface<SliderRowBuilder>
{
  protected:
    void BuildRow(UIElement& root) override
    {
        const std::vector<ECS::EntityHandle> extras{m_Entities[1]};
        if (GetParam() == SliderRowBuilder::ComponentFloat)
        {
            ASSERT_NE(InspectorDrag::AddComponentFloatSliderRow<SliderRowLength>(
                          &root, "Width", kPrimaryWidth, kMinWidth, kMaxWidth, &m_World, m_Entities[0], nullptr,
                          &m_Undo, "Change Width", SetWidth, nullptr, extras),
                      nullptr);
            return;
        }
        InspectorContext context;
        context.Parent = &root;
        context.World = &m_World;
        context.Entity = m_Entities[0];
        context.Entities = m_Entities;
        context.Undo = &m_Undo;
        const SliderRowLength shown{kPrimaryWidth};
        ASSERT_NE(InspectorDrag::AddReflectedLengthSliderRow(context, "Width", &SliderRowLength::Width, shown,
                                                             "Change "),
                  nullptr);
    }

    void MoveTo(float fraction)
    {
        m_Ui->OnMouseMove(m_Slider->GetLayoutX() + m_Slider->GetLayoutWidth() * fraction,
                          m_Slider->GetLayoutY() + m_Slider->GetLayoutHeight() * 0.5f);
        Pump();
    }

    // Presses the track at 30% and drags to 80%: both entities preview the dragged value.
    void Drag()
    {
        MoveTo(0.3f);
        m_Ui->OnMouseButton(0, true);
        Pump();
        MoveTo(0.8f);
        ASSERT_EQ(StoredWidth(0), StoredWidth(1)) << "the drag previews into every selected entity";
        ASSERT_NE(StoredWidth(0), kPrimaryWidth) << "the drag moved the value";
    }
};

// A slider row whose label scrubs the slider, as the Sky Environment and wave spectrum rows do.
class SliderLabelDragCancelTest : public SliderRowUiTest
{
  protected:
    void BuildRow(UIElement& root) override
    {
        auto handlers = InspectorDrag::MakeComponentInteractiveHandlers<SliderRowLength, float>(
            &m_World, m_Entities[0], nullptr, &m_Undo, "Change Width", SetWidth,
            std::vector<ECS::EntityHandle>{m_Entities[1]});
        const InspectorDrag::SliderWithFloatValueRow row = InspectorDrag::AddFloatSliderRow(
            &root, "Width", kPrimaryWidth, kMinWidth, kMaxWidth, handlers.Preview, handlers.Commit);
        InspectorDrag::SetSliderRowCancel(row.Slider, row.ValueField, handlers.Cancel);
        InspectorDrag::SetupLabelDragSlider(row.Label, row.Slider, nullptr, nullptr, kPrimaryWidth);
    }

    // Presses the label and drags it to the right: both entities preview the dragged value.
    void DragLabel()
    {
        const float x = m_Label->GetLayoutX() + m_Label->GetLayoutWidth() * 0.5f;
        const float y = m_Label->GetLayoutY() + m_Label->GetLayoutHeight() * 0.5f;
        m_Ui->OnMouseMove(x, y);
        Pump();
        m_Ui->OnMouseButton(0, true);
        Pump();
        m_Ui->OnMouseMove(x + kLabelDragDistancePx, y);
        Pump();
        ASSERT_EQ(StoredWidth(0), StoredWidth(1)) << "the drag previews into every selected entity";
        ASSERT_NE(StoredWidth(0), kPrimaryWidth) << "the drag moved the value";
    }

    // Far enough past kInspectorDragThresholdPx that the label drag moves the value.
    static constexpr float kLabelDragDistancePx = 40.0f;
};

// A slider row over two entities whose number box previews and moves the slider while the user types, as the Sky
// Environment and wave spectrum rows do.
class PreviewingBoxSliderRowCancelTest : public ::testing::Test
{
  protected:
    static void SetUpTestSuite() { InitializeEngine(); }

    void SetUp() override
    {
        m_Entities.push_back(m_World.Create(SliderRowLength{kPrimaryWidth}).GetHandle());
        m_Entities.push_back(m_World.Create(SliderRowLength{kSecondWidth}).GetHandle());
        auto handlers = InspectorDrag::MakeComponentInteractiveHandlers<SliderRowLength, float>(
            &m_World, m_Entities[0], nullptr, &m_Undo, "Change Width", SetWidth,
            std::vector<ECS::EntityHandle>{m_Entities[1]});
        const InspectorDrag::SliderWithFloatValueRow row = InspectorDrag::AddFloatSliderRow(
            &m_Parent, "Width", kPrimaryWidth, kMinWidth, kMaxWidth, handlers.Preview, handlers.Commit);
        m_Slider = row.Slider;
        Slider* slider = row.Slider;
        row.ValueField->SetOnValueChanging([slider, preview = handlers.Preview](const float& typed) {
            slider->SetValueWithoutNotify(typed);
            preview(typed);
        });
        InspectorDrag::SetSliderRowCancel(row.Slider, row.ValueField, handlers.Cancel);
        m_Editor = FindFirst<TextInput>(*row.ValueField);
        ASSERT_NE(m_Editor, nullptr);
    }

    // Focus as the user gives it: the field selects its whole text, so a typed character replaces it.
    void Type(const std::string& text)
    {
        UIEvent focus{};
        focus.Id = kEventFocusIn;
        m_Editor->GetParent()->DispatchEvent(focus);
        for (const char letter : text)
            m_Editor->OnChar(static_cast<unsigned int>(letter));
    }

    float StoredWidth(std::size_t index) { return m_World.GetComponent<SliderRowLength>(m_Entities[index])->Width; }

    ECS::World m_World{nullptr};
    Editor::UndoRedoService m_Undo;
    UIElement m_Parent{"div"};
    std::vector<ECS::EntityHandle> m_Entities;
    Slider* m_Slider = nullptr;
    TextInput* m_Editor = nullptr;
};

} // namespace

TEST_P(InspectorComponentSliderRowCancelTest, EscapeDuringASliderDragKeepsEachValue)
{
    ASSERT_NO_FATAL_FAILURE(Drag());

    m_Ui->OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0);
    Pump();
    Release();

    EXPECT_EQ(StoredWidth(0), kPrimaryWidth);
    EXPECT_EQ(StoredWidth(1), kSecondWidth);
    EXPECT_EQ(m_Slider->GetValue(), kPrimaryWidth);
    EXPECT_EQ(m_ValueField->GetValue(), kPrimaryWidth);
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
}

TEST_P(InspectorComponentSliderRowCancelTest, AReleasedSliderDragWritesTheValueToEachEntityAsOneStep)
{
    ASSERT_NO_FATAL_FAILURE(Drag());
    const float dragged = m_Slider->GetValue();

    Release();

    EXPECT_EQ(StoredWidth(0), dragged);
    EXPECT_EQ(StoredWidth(1), dragged);
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);
    m_Undo.Undo();
    EXPECT_EQ(StoredWidth(0), kPrimaryWidth);
    EXPECT_EQ(StoredWidth(1), kSecondWidth);
}

INSTANTIATE_TEST_SUITE_P(EachSharedBuilder, InspectorComponentSliderRowCancelTest,
                         ::testing::Values(SliderRowBuilder::ComponentFloat, SliderRowBuilder::ReflectedLength),
                         BuilderTestName);

TEST_F(SliderLabelDragCancelTest, EscapeDuringALabelDragKeepsEachValue)
{
    ASSERT_NO_FATAL_FAILURE(DragLabel());

    EXPECT_TRUE(m_Ui->OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0));
    Pump();
    Release();

    EXPECT_EQ(StoredWidth(0), kPrimaryWidth);
    EXPECT_EQ(StoredWidth(1), kSecondWidth);
    EXPECT_EQ(m_Slider->GetValue(), kPrimaryWidth);
    EXPECT_EQ(m_ValueField->GetValue(), kPrimaryWidth);
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
}

TEST_F(SliderLabelDragCancelTest, AReleasedLabelDragWritesTheValueToEachEntityAsOneStep)
{
    ASSERT_NO_FATAL_FAILURE(DragLabel());
    const float dragged = m_Slider->GetValue();

    Release();

    EXPECT_EQ(StoredWidth(0), dragged);
    EXPECT_EQ(StoredWidth(1), dragged);
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);
    m_Undo.Undo();
    EXPECT_EQ(StoredWidth(0), kPrimaryWidth);
    EXPECT_EQ(StoredWidth(1), kSecondWidth);
}

TEST_F(PreviewingBoxSliderRowCancelTest, EscapeAfterTypingPutsTheSliderBackAndKeepsEachValue)
{
    Type("5");
    ASSERT_EQ(m_Slider->GetValue(), 5.0f) << "the box moves the slider while the user types";
    ASSERT_EQ(StoredWidth(1), 5.0f) << "the box previews into every selected entity";

    m_Editor->OnKey(Input::kKeyCode_Escape, 0, nullptr);

    EXPECT_EQ(m_Slider->GetValue(), kPrimaryWidth);
    EXPECT_EQ(StoredWidth(0), kPrimaryWidth);
    EXPECT_EQ(StoredWidth(1), kSecondWidth);
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
}
