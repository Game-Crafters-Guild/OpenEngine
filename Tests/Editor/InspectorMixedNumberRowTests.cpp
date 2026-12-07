// The default inspector's number rows: Escape and commit behavior over a multi-selection, and
// double-clicking a row's label to reset the field to the component type's default value.

#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Inspectors/DefaultComponentInspector.h"
#include "Inspectors/InspectorDragHelpers.h"

#include "Components/ComponentRegistration.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Input/InputSystem.h"
#include "Input/KeyCodes.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Panels/ColorPicker.h"
#include "Rendering/Core/Device.h"
#include "SharedHeadlessDevice.h"
#include "Types/Color.h"
#include "Types/ColorUtils.h"
#include "UI/Controls/DoubleField.h"
#include "UI/Controls/FloatField.h"
#include "UI/Controls/IntField.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/Slider.h"
#include "UI/Controls/TextField.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/StyleProperties.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UIElementSearch.h"
#include "UIRgTestHarness.h"
#include "UndoRedo/UndoRedoService.h"

#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace InspectorMixedNumberRowTestTypes
{
// One field of each number row the default inspector draws: float, double, integer, a vector's axes and the
// slider rows of a ranged float array. Reflection reads an array field only as a C array.
struct MixedNumbers
{
    float Speed = 0.0f;
    double Time = 0.0;
    GameEngine::int32 Count = 0;
    GameEngine::Mathematics::Vector3 Offset{0.0f, 0.0f, 0.0f};
    float Weights[2] = {0.0f, 0.0f};
};

// One field of each reflected number row kind with non-zero defaults, so a label double-click reset
// is distinct from both zero and the entity's value when the row was built.
struct DefaultResetNumbers
{
    float Speed = 1.5f;
    float Ratio = 0.25f;
    float Reach = std::numeric_limits<float>::max();
    double Time = 2.5;
    GameEngine::int32 Count = 4;
    GameEngine::uint8 Steps = 12;
    GameEngine::Mathematics::Vector3 Offset{1.0f, 2.0f, 3.0f};
    float Weights[2] = {2.5f, 7.5f};
    GameEngine::Mathematics::Quaternion Rotation =
        GameEngine::Components::QuaternionFromEulerXYZDegrees(10.0f, 20.0f, 30.0f);
};

// One reflected Color field whose three RGB channels differ, for default inspector color-row checks.
struct ReflectedColor
{
    GameEngine::ColorLinear Tint{0.2f, 0.5f, 0.8f, 0.75f};
};
} // namespace InspectorMixedNumberRowTestTypes

GE_REGISTER_COMPONENT_NO_ADD(InspectorMixedNumberRowTestTypes::MixedNumbers, Speed, Time, Count, Offset, Weights);
GE_REFLECT_COMPONENT_DONOTSERIALIZE(InspectorMixedNumberRowTestTypes::MixedNumbers);
GE_REFLECT_FIELD_RANGE(InspectorMixedNumberRowTestTypes::MixedNumbers, Weights, 0.0f, 10.0f);

GE_REGISTER_COMPONENT_NO_ADD(InspectorMixedNumberRowTestTypes::DefaultResetNumbers,
                             Speed, Ratio, Reach, Time, Count, Steps, Offset, Weights, Rotation);
GE_REFLECT_COMPONENT_DONOTSERIALIZE(InspectorMixedNumberRowTestTypes::DefaultResetNumbers);
GE_REFLECT_FIELD_RANGE(InspectorMixedNumberRowTestTypes::DefaultResetNumbers, Ratio, 0.0f, 1.0f);
GE_REFLECT_FIELD_RANGE(InspectorMixedNumberRowTestTypes::DefaultResetNumbers, Reach, 0.0f, 100.0f);
GE_REFLECT_FIELD_RANGE(InspectorMixedNumberRowTestTypes::DefaultResetNumbers, Weights, 0.0f, 10.0f);

GE_REGISTER_COMPONENT_NO_ADD(InspectorMixedNumberRowTestTypes::ReflectedColor, Tint);
GE_REFLECT_COMPONENT_DONOTSERIALIZE(InspectorMixedNumberRowTestTypes::ReflectedColor);

using namespace GameEngine;
using InspectorMixedNumberRowTestTypes::DefaultResetNumbers;
using InspectorMixedNumberRowTestTypes::MixedNumbers;
using InspectorMixedNumberRowTestTypes::ReflectedColor;

namespace
{

constexpr char kMixedDash[] = "\xE2\x80\x94";  // U+2014 em dash
// Far enough past the label drag threshold to move the value.
constexpr float kDragDistancePx = 40.0f;

// A number row under test, by its label. A slider row shows the primary entity's value in place of the dash, and
// its value field previews nothing while the user types.
struct NumberRow
{
    const char* Label = "";
    bool IsSlider = false;
};

const NumberRow kSpeedRow{"Speed"};
const NumberRow kTimeRow{"Time"};
const NumberRow kCountRow{"Count"};
const NumberRow kOffsetXRow{"Offset.X"};
const NumberRow kWeightSliderRow{"Weights 1", true};

// The test name of a row: its label without the characters a test name cannot hold.
std::string RowTestName(const ::testing::TestParamInfo<NumberRow>& info)
{
    std::string name;
    for (const char letter : std::string_view(info.param.Label))
        if (std::isalnum(static_cast<unsigned char>(letter)))
            name += letter;
    return name;
}

using EditorTesting::FindFirst;

// The inspector row whose label reads `labelText`, or nullptr.
UIElement* FindRow(UIElement& element, const std::string& labelText)
{
    for (const auto& child : element.GetChildren())
    {
        if (child->HasClass("inspector-row"))
        {
            const Label* label = FindFirst<Label>(*child);
            if (label && label->GetText() == labelText)
                return child.get();
        }
        if (UIElement* found = FindRow(*child, labelText))
            return found;
    }
    return nullptr;
}

void Dispatch(UIElement& element, EventId id, float x = 0.0f)
{
    UIEvent event{};
    event.Id = id;
    event.Button = 0;
    event.X = x;
    element.DispatchEvent(event);
}

MixedNumbers FirstValues()
{
    MixedNumbers first{};
    first.Speed = 1.0f;
    first.Time = 10.0;
    first.Count = 3;
    first.Offset = {1.0f, 2.0f, 3.0f};
    first.Weights[0] = 1.0f;
    first.Weights[1] = 3.0f;
    return first;
}

// Two entities whose every number differs, so each row except the slider row shows the mixed dash.
std::vector<MixedNumbers> DifferingValues()
{
    MixedNumbers second{};
    second.Speed = 2.0f;
    second.Time = 20.0;
    second.Count = 7;
    second.Offset = {4.0f, 5.0f, 6.0f};
    second.Weights[0] = 2.0f;
    second.Weights[1] = 4.0f;
    return {FirstValues(), second};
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

class InspectorNumberRowTest : public ::testing::TestWithParam<NumberRow>
{
  protected:
    static void SetUpTestSuite() { InitializeEngine(); }

    void TearDown() override { InspectorDrag::ClearLabelDragState(); }

    // Renders the section over one entity per value; the first entity is the primary one.
    void Render(std::vector<MixedNumbers> values)
    {
        startValues = std::move(values);
        for (const MixedNumbers& value : startValues)
            entities.push_back(world.Create(value).GetHandle());
        InspectorContext context;
        context.Parent = &parent;
        context.World = &world;
        context.Entity = entities.front();
        context.Entities = entities;
        context.Undo = &undo;
        ASSERT_TRUE(RenderDefaultComponentInspector(context, ECS::GetComponentTypeId<MixedNumbers>()));
        UIElement* row = FindRow(parent, GetParam().Label);
        ASSERT_NE(row, nullptr) << "no row " << GetParam().Label;
        label = FindFirst<Label>(*row);
        editor = FindFirst<TextInput>(*row);
        ASSERT_NE(editor, nullptr);
        field = editor->GetParent();
        shownAtStart = editor->GetValue();
    }

    void RenderDifferingValues()
    {
        ASSERT_NO_FATAL_FAILURE(Render(DifferingValues()));
        if (!GetParam().IsSlider)
        {
            ASSERT_EQ(shownAtStart, kMixedDash) << "the row is not mixed";
        }
    }

    // Focus as the user gives it: the field selects its whole text, so a typed character replaces it.
    void Focus() { Dispatch(*field, kEventFocusIn); }
    void Blur() { Dispatch(*field, kEventFocusOut); }
    void Key(int key) { editor->OnKey(key, 0, nullptr); }
    void Type(const std::string& text)
    {
        for (const char letter : text)
            editor->OnChar(static_cast<unsigned int>(letter));
    }

    // The number of the row under test in `numbers`.
    double RowValueOf(const MixedNumbers& numbers) const
    {
        const std::string_view row = GetParam().Label;
        if (row == kSpeedRow.Label)
            return numbers.Speed;
        if (row == kTimeRow.Label)
            return numbers.Time;
        if (row == kCountRow.Label)
            return numbers.Count;
        if (row == kOffsetXRow.Label)
            return numbers.Offset.x;
        return numbers.Weights[0];
    }

    double StoredRowValue(std::size_t index)
    {
        return RowValueOf(*world.GetComponent<MixedNumbers>(entities[index]));
    }

    void ExpectEachValueKept()
    {
        for (std::size_t index = 0; index < entities.size(); ++index)
        {
            const MixedNumbers stored = *world.GetComponent<MixedNumbers>(entities[index]);
            const MixedNumbers& want = startValues[index];
            EXPECT_EQ(stored.Speed, want.Speed) << "entity " << index;
            EXPECT_EQ(stored.Time, want.Time) << "entity " << index;
            EXPECT_EQ(stored.Count, want.Count) << "entity " << index;
            EXPECT_EQ(stored.Offset.x, want.Offset.x) << "entity " << index;
            EXPECT_EQ(stored.Offset.y, want.Offset.y) << "entity " << index;
            EXPECT_EQ(stored.Offset.z, want.Offset.z) << "entity " << index;
            EXPECT_EQ(stored.Weights[0], want.Weights[0]) << "entity " << index;
            EXPECT_EQ(stored.Weights[1], want.Weights[1]) << "entity " << index;
        }
    }

    void ExpectEachRowValue(double value)
    {
        for (std::size_t index = 0; index < entities.size(); ++index)
            EXPECT_EQ(StoredRowValue(index), value) << "entity " << index;
    }

    // Typing previews the typed value into every entity; the slider row's value field previews nothing.
    void ExpectTypingPreviews(double typed)
    {
        for (std::size_t index = 0; index < entities.size(); ++index)
        {
            const double want = GetParam().IsSlider ? RowValueOf(startValues[index]) : typed;
            EXPECT_EQ(StoredRowValue(index), want) << "entity " << index;
        }
    }

    // Escape after typing: each entity keeps its value, the row shows what it showed before and no step is added.
    void ExpectEscapeAfterTypingKeepsEachValue()
    {
        Focus();
        Type("5");
        ASSERT_NO_FATAL_FAILURE(ExpectTypingPreviews(5.0));

        Key(Input::kKeyCode_Escape);
        Blur();

        ExpectEachValueKept();
        EXPECT_EQ(editor->GetValue(), shownAtStart);
        EXPECT_EQ(undo.GetUndoCount(), 0u);
    }

    ECS::World world{nullptr};
    Editor::UndoRedoService undo;
    UIElement parent{"div"};
    std::vector<MixedNumbers> startValues;
    std::vector<ECS::EntityHandle> entities;
    std::string shownAtStart;
    Label* label = nullptr;
    UIElement* field = nullptr;
    TextInput* editor = nullptr;
};

// The rows whose label starts a drag of the value.
class InspectorNumberRowLabelDragTest : public InspectorNumberRowTest
{
};

// The slider of the "Weights 1" row in a real UIManager, over two entities with different values, so a drag and
// Escape take the real pointer and key routing.
class InspectorSliderRowDragTest : public ::testing::Test
{
  protected:
    static void SetUpTestSuite() { InitializeEngine(); }

    void SetUp() override
    {
        m_Device = SharedHeadlessDevice();
        if (!m_Device)
            GTEST_SKIP() << "Device init failed";
        UIRegistration::RegisterBuiltInControls();

        m_StartValues = DifferingValues();
        for (const MixedNumbers& value : m_StartValues)
            m_Entities.push_back(m_World.Create(value).GetHandle());
        auto root = std::make_unique<UIElement>();
        root->SetId("root");
        InspectorContext context;
        context.Parent = root.get();
        context.World = &m_World;
        context.Entity = m_Entities.front();
        context.Entities = m_Entities;
        context.Undo = &m_Undo;
        ASSERT_TRUE(RenderDefaultComponentInspector(context, ECS::GetComponentTypeId<MixedNumbers>()));
        UIElement* row = FindRow(*root, kWeightSliderRow.Label);
        ASSERT_NE(row, nullptr);
        m_Slider = FindFirst<Slider>(*row);
        m_ValueField = FindFirst<FloatField>(*row);
        ASSERT_NE(m_Slider, nullptr);
        ASSERT_NE(m_ValueField, nullptr);

        m_Ui = std::make_unique<UIManager>(m_Device);
        m_Ui->SetRoot(std::move(root));
        m_CssPath = std::filesystem::temp_directory_path() /
                    ("inspector_slider_row_" + std::to_string(reinterpret_cast<uintptr_t>(this)) + ".css");
        {
            std::ofstream css(m_CssPath);
            css << "#root { display: flex; flex-direction: column; width: 600px; height: 2000px; }\n"
                   ".slider { width: 200px; height: 20px; flex-shrink: 0; }\n";
        }
        ASSERT_TRUE(m_Ui->AttachStyleFromFile(m_CssPath.string()));
        m_Rg = std::make_unique<UiRgHarness>(m_Device);
        for (int i = 0; i < 4; ++i)
            Pump();
        ASSERT_GT(m_Slider->GetLayoutWidth(), 0.0f);
        m_ShownAtStart = m_ValueField->GetValue();
    }

    void TearDown() override
    {
        m_Rg.reset();
        m_Ui.reset();
        std::error_code ignored;
        std::filesystem::remove(m_CssPath, ignored);
    }

    void Pump()
    {
        m_Ui->Update(0.016f, /*interactive=*/true);
        DriveUiRender(*m_Ui, *m_Rg);
    }

    void MoveTo(float fraction)
    {
        m_Ui->OnMouseMove(m_Slider->GetLayoutX() + m_Slider->GetLayoutWidth() * fraction,
                          m_Slider->GetLayoutY() + m_Slider->GetLayoutHeight() * 0.5f);
        Pump();
    }

    // Presses the thumb track at 30% and drags to 80%: both entities preview the dragged value.
    void Drag()
    {
        MoveTo(0.3f);
        m_Ui->OnMouseButton(0, true);
        Pump();
        MoveTo(0.8f);
        ASSERT_EQ(StoredWeight(0), StoredWeight(1)) << "the drag previews into every selected entity";
        ASSERT_NE(StoredWeight(0), m_StartValues[0].Weights[0]) << "the drag moved the value";
    }

    void Release()
    {
        m_Ui->OnMouseButton(0, false);
        Pump();
    }

    float StoredWeight(std::size_t index) { return m_World.GetComponent<MixedNumbers>(m_Entities[index])->Weights[0]; }

    // First member: destroyed last, after the UIManager released its buffers.
    SharedDeviceReleaseRetirement m_ReleaseRetirement;
    ECS::World m_World{nullptr};
    Editor::UndoRedoService m_Undo;
    std::vector<MixedNumbers> m_StartValues;
    std::vector<ECS::EntityHandle> m_Entities;
    Rendering::IDevice* m_Device = nullptr;
    std::unique_ptr<UIManager> m_Ui;
    std::unique_ptr<UiRgHarness> m_Rg;
    Slider* m_Slider = nullptr;
    FloatField* m_ValueField = nullptr;
    float m_ShownAtStart = 0.0f;
    std::filesystem::path m_CssPath;
};

} // namespace

TEST_P(InspectorNumberRowTest, EscapeAfterTypingKeepsEachValue)
{
    ASSERT_NO_FATAL_FAILURE(RenderDifferingValues());
    ExpectEscapeAfterTypingKeepsEachValue();
}

TEST_P(InspectorNumberRowTest, EscapeAfterTypingOverEqualValuesKeepsTheValue)
{
    ASSERT_NO_FATAL_FAILURE(Render({FirstValues(), FirstValues()}));
    ExpectEscapeAfterTypingKeepsEachValue();
}

TEST_P(InspectorNumberRowTest, EscapeAfterTypingOverOneEntityKeepsTheValue)
{
    ASSERT_NO_FATAL_FAILURE(Render({FirstValues()}));
    ExpectEscapeAfterTypingKeepsEachValue();
}

TEST_P(InspectorNumberRowTest, AnEditAfterAnEscapeIsOneStepThatUndoesToEachValue)
{
    ASSERT_NO_FATAL_FAILURE(RenderDifferingValues());
    Focus();
    Type("5");
    Key(Input::kKeyCode_Escape);
    Blur();

    Focus();
    Type("6");
    Key(Input::kKeyCode_Enter);
    Blur();

    ExpectEachRowValue(6.0);
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    undo.Undo();
    ExpectEachValueKept();
}

TEST_P(InspectorNumberRowTest, AFocusWithoutAnEditWritesNothing)
{
    ASSERT_NO_FATAL_FAILURE(RenderDifferingValues());
    Focus();
    Blur();
    Focus();
    Key(Input::kKeyCode_Enter);
    Blur();

    ExpectEachValueKept();
    EXPECT_EQ(editor->GetValue(), shownAtStart);
    EXPECT_EQ(undo.GetUndoCount(), 0u);
}

TEST_P(InspectorNumberRowTest, EnterAfterTypingWritesTheValueToEachEntityAsOneStep)
{
    ASSERT_NO_FATAL_FAILURE(RenderDifferingValues());
    Focus();
    Type("5");

    Key(Input::kKeyCode_Enter);
    Blur();

    ExpectEachRowValue(5.0);
    EXPECT_EQ(undo.GetUndoCount(), 1u);
}

// Tab and a click on another row both end the edit by focus loss.
TEST_P(InspectorNumberRowTest, FocusLossAfterTypingWritesTheValueToEachEntityAsOneStep)
{
    ASSERT_NO_FATAL_FAILURE(RenderDifferingValues());
    Focus();
    Type("5");

    Blur();

    ExpectEachRowValue(5.0);
    EXPECT_EQ(undo.GetUndoCount(), 1u);
}

TEST_P(InspectorNumberRowLabelDragTest, ALabelDragThenEscapeKeepsEachValue)
{
    ASSERT_NO_FATAL_FAILURE(RenderDifferingValues());
    Dispatch(*label, kEventMouseDown);
    Dispatch(*label, kEventMouseMove, kDragDistancePx);
    ASSERT_EQ(StoredRowValue(0), StoredRowValue(1)) << "the drag previews into every selected entity";

    Dispatch(*label, kEventMouseCancel);

    ExpectEachValueKept();
    EXPECT_EQ(editor->GetValue(), kMixedDash);
    EXPECT_EQ(undo.GetUndoCount(), 0u);
}

INSTANTIATE_TEST_SUITE_P(EachNumberRow, InspectorNumberRowTest,
                         ::testing::Values(kSpeedRow, kTimeRow, kCountRow, kOffsetXRow, kWeightSliderRow),
                         RowTestName);

INSTANTIATE_TEST_SUITE_P(EachDraggableRow, InspectorNumberRowLabelDragTest,
                         ::testing::Values(kSpeedRow, kTimeRow, kCountRow, kOffsetXRow), RowTestName);

TEST_F(InspectorSliderRowDragTest, EscapeDuringASliderDragKeepsEachValue)
{
    ASSERT_NO_FATAL_FAILURE(Drag());

    m_Ui->OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0);
    Pump();
    Release();

    EXPECT_EQ(StoredWeight(0), m_StartValues[0].Weights[0]);
    EXPECT_EQ(StoredWeight(1), m_StartValues[1].Weights[0]);
    EXPECT_EQ(m_Slider->GetValue(), m_StartValues[0].Weights[0]);
    EXPECT_EQ(m_ValueField->GetValue(), m_ShownAtStart);
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
}

TEST_F(InspectorSliderRowDragTest, AReleasedSliderDragWritesTheValueToEachEntityAsOneStep)
{
    ASSERT_NO_FATAL_FAILURE(Drag());
    const float dragged = m_Slider->GetValue();

    Release();

    EXPECT_EQ(StoredWeight(0), dragged);
    EXPECT_EQ(StoredWeight(1), dragged);
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);
}

namespace
{

constexpr float kEulerToleranceDeg = 1.0e-3f;

const NumberRow kResetSpeedRow{"Speed"};
const NumberRow kResetRatioRow{"Ratio"};
const NumberRow kResetTimeRow{"Time"};
const NumberRow kResetCountRow{"Count"};
const NumberRow kResetStepsRow{"Steps"};
const NumberRow kResetOffsetYRow{"Offset.Y"};
const NumberRow kResetWeightSliderRow{"Weights 1", true};
const NumberRow kResetRotationYRow{"Rotation.Y"};

void DoubleClickLabel(Label& targetLabel)
{
    for (int click = 0; click < 2; ++click)
    {
        Dispatch(targetLabel, kEventMouseDown);
        Dispatch(targetLabel, kEventMouseUp);
    }
}

Mathematics::Vector3 EulerDegreesOf(const Mathematics::Quaternion& rotation)
{
    Mathematics::Vector3 euler;
    Components::EulerXYZDegreesFromQuaternion(rotation, euler.x, euler.y, euler.z);
    return euler;
}

DefaultResetNumbers EditedValues()
{
    DefaultResetNumbers edited{};
    edited.Speed = 5.0f;
    edited.Ratio = 0.8f;
    edited.Reach = 40.0f;
    edited.Time = 15.0;
    edited.Count = 9;
    edited.Steps = 25;
    edited.Offset = {4.0f, 5.0f, 6.0f};
    edited.Weights[0] = 6.0f;
    edited.Weights[1] = 8.0f;
    edited.Rotation = Components::QuaternionFromEulerXYZDegrees(45.0f, 70.0f, 15.0f);
    return edited;
}

DefaultResetNumbers SecondEditedValues()
{
    DefaultResetNumbers edited{};
    edited.Speed = 9.0f;
    edited.Ratio = 0.6f;
    edited.Reach = 70.0f;
    edited.Time = 25.0;
    edited.Count = 14;
    edited.Steps = 40;
    edited.Offset = {7.0f, 8.0f, 9.0f};
    edited.Weights[0] = 8.0f;
    edited.Weights[1] = 9.0f;
    edited.Rotation = Components::QuaternionFromEulerXYZDegrees(25.0f, 55.0f, 5.0f);
    return edited;
}

double ResetRowValueOf(const DefaultResetNumbers& numbers, std::string_view rowLabel)
{
    if (rowLabel == kResetSpeedRow.Label)
        return numbers.Speed;
    if (rowLabel == kResetRatioRow.Label)
        return numbers.Ratio;
    if (rowLabel == kResetTimeRow.Label)
        return numbers.Time;
    if (rowLabel == kResetCountRow.Label)
        return numbers.Count;
    if (rowLabel == kResetStepsRow.Label)
        return numbers.Steps;
    if (rowLabel == kResetOffsetYRow.Label)
        return numbers.Offset.y;
    if (rowLabel == kResetWeightSliderRow.Label)
        return numbers.Weights[0];
    return EulerDegreesOf(numbers.Rotation).y;
}

void ExpectResetValueMatches(double actual, double expected, std::string_view rowLabel, std::size_t entityIndex)
{
    if (rowLabel == kResetRotationYRow.Label)
        EXPECT_NEAR(actual, expected, kEulerToleranceDeg) << "entity " << entityIndex;
    else
        EXPECT_EQ(actual, expected) << "entity " << entityIndex;
}

// Removes a component type's default bytes for the scope, then puts them back.
class ScopedWithoutDefaultBytes
{
  public:
    explicit ScopedWithoutDefaultBytes(ECS::ComponentTypeId typeId) : m_TypeId(typeId)
    {
        m_HadDefaults = ECS::ComponentFactory::GetDefaultBytes(typeId, m_SavedDefaults);
        ECS::ComponentFactory::UnregisterForTests(typeId);
    }

    ~ScopedWithoutDefaultBytes()
    {
        if (m_HadDefaults)
            ECS::ComponentFactory::RegisterDefaultBytes(m_TypeId, m_SavedDefaults.data(), m_SavedDefaults.size(),
                                                        /*addable=*/false);
    }

  private:
    ECS::ComponentTypeId m_TypeId = 0;
    bool m_HadDefaults = false;
    std::vector<std::uint8_t> m_SavedDefaults;
};

class InspectorNumberRowLabelResetTest : public ::testing::TestWithParam<NumberRow>
{
  protected:
    static void SetUpTestSuite() { InitializeEngine(); }

    void TearDown() override { InspectorDrag::ClearLabelDragState(); }

    void Render(std::vector<DefaultResetNumbers> values)
    {
        m_StartValues = std::move(values);
        for (const DefaultResetNumbers& value : m_StartValues)
            m_Entities.push_back(m_World.Create(value).GetHandle());
        RebuildFromWorld();
    }

    void RebuildFromWorld()
    {
        InspectorDrag::ClearLabelDragState();
        m_Parent = std::make_unique<UIElement>("div");
        InspectorContext context;
        context.Parent = m_Parent.get();
        context.World = &m_World;
        context.Entity = m_Entities.front();
        context.Entities = m_Entities;
        context.Undo = &m_Undo;
        ASSERT_TRUE(RenderDefaultComponentInspector(context, ECS::GetComponentTypeId<DefaultResetNumbers>()));
        UIElement* row = FindRow(*m_Parent, GetParam().Label);
        ASSERT_NE(row, nullptr) << "no row " << GetParam().Label;
        m_Label = FindFirst<Label>(*row);
        ASSERT_NE(m_Label, nullptr);
        ASSERT_TRUE(m_Label->HasClass("inspector-label-draggable"));
        // Mirror InspectorPanel's post-build sweep so the test exercises the same label wiring.
        InspectorDrag::AutoSetupDragForInspector(m_Parent.get());
        m_Editor = FindFirst<TextInput>(*row);
        m_Slider = FindFirst<Slider>(*row);
        m_ValueField = FindFirst<FloatField>(*row);
        ASSERT_NE(m_Editor, nullptr);
    }

    double StoredRowValue(std::size_t entityIndex) const
    {
        return ResetRowValueOf(*m_World.GetComponent<DefaultResetNumbers>(m_Entities[entityIndex]), GetParam().Label);
    }

    double DefaultRowValue() const { return ResetRowValueOf(DefaultResetNumbers{}, GetParam().Label); }

    ECS::World m_World{nullptr};
    Editor::UndoRedoService m_Undo;
    std::unique_ptr<UIElement> m_Parent;
    std::vector<DefaultResetNumbers> m_StartValues;
    std::vector<ECS::EntityHandle> m_Entities;
    Label* m_Label = nullptr;
    TextInput* m_Editor = nullptr;
    Slider* m_Slider = nullptr;
    FloatField* m_ValueField = nullptr;
};

class InspectorNumberRowLabelResetEdgeTest : public ::testing::Test
{
  protected:
    static void SetUpTestSuite() { InitializeEngine(); }

    void TearDown() override { InspectorDrag::ClearLabelDragState(); }

    void RenderEntities(std::vector<DefaultResetNumbers> values)
    {
        m_Entities.clear();
        for (const DefaultResetNumbers& value : values)
            m_Entities.push_back(m_World.Create(value).GetHandle());
        m_Parent = std::make_unique<UIElement>("div");
        InspectorContext context;
        context.Parent = m_Parent.get();
        context.World = &m_World;
        context.Entity = m_Entities.front();
        context.Entities = m_Entities;
        context.Undo = &m_Undo;
        ASSERT_TRUE(RenderDefaultComponentInspector(context, ECS::GetComponentTypeId<DefaultResetNumbers>()));
        InspectorDrag::AutoSetupDragForInspector(m_Parent.get());
    }

    ECS::World m_World{nullptr};
    Editor::UndoRedoService m_Undo;
    std::unique_ptr<UIElement> m_Parent;
    std::vector<ECS::EntityHandle> m_Entities;
};

} // namespace

TEST_P(InspectorNumberRowLabelResetTest, DoubleClickOnLabelResetsToComponentDefaultAndRecordsOneUndoStep)
{
    ASSERT_NO_FATAL_FAILURE(Render({EditedValues()}));

    DoubleClickLabel(*m_Label);

    ExpectResetValueMatches(StoredRowValue(0), DefaultRowValue(), GetParam().Label, 0);
    if (GetParam().IsSlider)
    {
        ASSERT_NE(m_Slider, nullptr);
        ASSERT_NE(m_ValueField, nullptr);
        EXPECT_EQ(m_Slider->GetValue(), static_cast<float>(DefaultRowValue()));
        EXPECT_EQ(m_ValueField->GetValue(), static_cast<float>(DefaultRowValue()));
    }
    if (std::string_view(GetParam().Label) == kResetRotationYRow.Label)
    {
        const Mathematics::Vector3 storedEuler =
            EulerDegreesOf(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Rotation);
        const Mathematics::Vector3 startEuler = EulerDegreesOf(EditedValues().Rotation);
        EXPECT_NEAR(storedEuler.x, startEuler.x, kEulerToleranceDeg);
        EXPECT_NEAR(storedEuler.z, startEuler.z, kEulerToleranceDeg);
    }
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);

    m_Undo.Undo();
    ExpectResetValueMatches(StoredRowValue(0), ResetRowValueOf(EditedValues(), GetParam().Label), GetParam().Label, 0);
}

TEST_P(InspectorNumberRowLabelResetTest, DoubleClickAfterRebuildFromEditedValueStillResetsToComponentDefault)
{
    ASSERT_NO_FATAL_FAILURE(Render({EditedValues()}));
    const DefaultResetNumbers rebuilt = SecondEditedValues();
    m_World.AddComponentImmediate(m_Entities[0], rebuilt);
    ASSERT_NO_FATAL_FAILURE(RebuildFromWorld());

    DoubleClickLabel(*m_Label);

    ExpectResetValueMatches(StoredRowValue(0), DefaultRowValue(), GetParam().Label, 0);
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);

    m_Undo.Undo();
    ExpectResetValueMatches(StoredRowValue(0), ResetRowValueOf(rebuilt, GetParam().Label), GetParam().Label, 0);
}

TEST_P(InspectorNumberRowLabelResetTest, DoubleClickOverMultipleEntitiesResetsEveryEntityInOneUndoStep)
{
    ASSERT_NO_FATAL_FAILURE(Render({EditedValues(), SecondEditedValues()}));
    if (!GetParam().IsSlider)
    {
        ASSERT_EQ(m_Editor->GetValue(), kMixedDash) << "the row is not mixed";
    }

    DoubleClickLabel(*m_Label);

    ExpectResetValueMatches(StoredRowValue(0), DefaultRowValue(), GetParam().Label, 0);
    ExpectResetValueMatches(StoredRowValue(1), DefaultRowValue(), GetParam().Label, 1);
    if (!GetParam().IsSlider)
    {
        EXPECT_NE(m_Editor->GetValue(), kMixedDash);
    }
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);

    m_Undo.Undo();
    ExpectResetValueMatches(StoredRowValue(0), ResetRowValueOf(EditedValues(), GetParam().Label), GetParam().Label, 0);
    ExpectResetValueMatches(StoredRowValue(1), ResetRowValueOf(SecondEditedValues(), GetParam().Label),
                            GetParam().Label, 1);
}

INSTANTIATE_TEST_SUITE_P(EachReflectedNumberRow, InspectorNumberRowLabelResetTest,
                         ::testing::Values(kResetSpeedRow, kResetRatioRow, kResetTimeRow, kResetCountRow,
                                           kResetStepsRow, kResetOffsetYRow, kResetWeightSliderRow,
                                           kResetRotationYRow),
                         RowTestName);

TEST_F(InspectorNumberRowLabelResetEdgeTest, DoubleClickWhenPrimaryAlreadyAtDefaultResetsOtherSelectedEntity)
{
    const DefaultResetNumbers defaults{};
    const DefaultResetNumbers other = SecondEditedValues();
    ASSERT_NO_FATAL_FAILURE(RenderEntities({defaults, other}));

    UIElement* speedRow = FindRow(*m_Parent, kResetSpeedRow.Label);
    ASSERT_NE(speedRow, nullptr);
    Label* speedLabel = FindFirst<Label>(*speedRow);
    TextInput* speedEditor = FindFirst<TextInput>(*speedRow);
    ASSERT_NE(speedLabel, nullptr);
    ASSERT_NE(speedEditor, nullptr);
    ASSERT_EQ(speedEditor->GetValue(), kMixedDash);

    DoubleClickLabel(*speedLabel);

    EXPECT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Speed, defaults.Speed);
    EXPECT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[1])->Speed, defaults.Speed);
    EXPECT_NE(speedEditor->GetValue(), kMixedDash);
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);

    UIElement* sliderRow = FindRow(*m_Parent, kResetWeightSliderRow.Label);
    ASSERT_NE(sliderRow, nullptr);
    Label* sliderLabel = FindFirst<Label>(*sliderRow);
    Slider* slider = FindFirst<Slider>(*sliderRow);
    FloatField* sliderField = FindFirst<FloatField>(*sliderRow);
    ASSERT_NE(sliderLabel, nullptr);
    ASSERT_NE(slider, nullptr);
    ASSERT_NE(sliderField, nullptr);

    DoubleClickLabel(*sliderLabel);

    EXPECT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Weights[0], defaults.Weights[0]);
    EXPECT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[1])->Weights[0], defaults.Weights[0]);
    EXPECT_EQ(slider->GetValue(), defaults.Weights[0]);
    EXPECT_EQ(sliderField->GetValue(), defaults.Weights[0]);
    EXPECT_EQ(m_Undo.GetUndoCount(), 2u);

    m_Undo.Undo();
    EXPECT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Weights[0], defaults.Weights[0]);
    EXPECT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[1])->Weights[0], other.Weights[0]);
    m_Undo.Undo();
    EXPECT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Speed, defaults.Speed);
    EXPECT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[1])->Speed, other.Speed);
}

TEST_F(InspectorNumberRowLabelResetEdgeTest, DoubleClickOnRangedFloatWithNoneDefaultResetsToNone)
{
    ASSERT_NO_FATAL_FAILURE(RenderEntities({EditedValues()}));
    UIElement* reachRow = FindRow(*m_Parent, "Reach");
    ASSERT_NE(reachRow, nullptr);
    Label* reachLabel = FindFirst<Label>(*reachRow);
    FloatField* reachField = FindFirst<FloatField>(*reachRow);
    ASSERT_NE(reachLabel, nullptr);
    ASSERT_NE(reachField, nullptr);

    DoubleClickLabel(*reachLabel);

    EXPECT_TRUE(reachField->IsNoneValue(reachField->GetValue()));
    EXPECT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Reach, std::numeric_limits<float>::max());
    EXPECT_EQ(m_Undo.GetUndoCount(), 1u);

    m_Undo.Undo();
    EXPECT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Reach, EditedValues().Reach);
}

TEST_F(InspectorNumberRowLabelResetEdgeTest, DoubleClickFallsBackToBuildValueWhenComponentHasNoDefaultBytes)
{
    const ScopedWithoutDefaultBytes withoutDefaults(ECS::GetComponentTypeId<DefaultResetNumbers>());
    const DefaultResetNumbers start = EditedValues();
    ASSERT_NO_FATAL_FAILURE(RenderEntities({start}));

    UIElement* speedRow = FindRow(*m_Parent, kResetSpeedRow.Label);
    ASSERT_NE(speedRow, nullptr);
    Label* speedLabel = FindFirst<Label>(*speedRow);
    FloatField* speedField = FindFirst<FloatField>(*speedRow);
    ASSERT_NE(speedLabel, nullptr);
    ASSERT_NE(speedField, nullptr);
    speedField->SetValue(8.0f);
    speedField->NotifyValueChanged();
    ASSERT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Speed, 8.0f);
    DoubleClickLabel(*speedLabel);
    EXPECT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Speed, start.Speed);

    UIElement* timeRow = FindRow(*m_Parent, kResetTimeRow.Label);
    ASSERT_NE(timeRow, nullptr);
    Label* timeLabel = FindFirst<Label>(*timeRow);
    DoubleField* timeField = FindFirst<DoubleField>(*timeRow);
    ASSERT_NE(timeLabel, nullptr);
    ASSERT_NE(timeField, nullptr);
    timeField->SetValue(22.0);
    timeField->NotifyValueChanged();
    ASSERT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Time, 22.0);
    DoubleClickLabel(*timeLabel);
    EXPECT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Time, start.Time);

    UIElement* countRow = FindRow(*m_Parent, kResetCountRow.Label);
    ASSERT_NE(countRow, nullptr);
    Label* countLabel = FindFirst<Label>(*countRow);
    IntField* countField = FindFirst<IntField>(*countRow);
    ASSERT_NE(countLabel, nullptr);
    ASSERT_NE(countField, nullptr);
    countField->SetValue(13);
    countField->NotifyValueChanged();
    ASSERT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Count, 13);
    DoubleClickLabel(*countLabel);
    EXPECT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Count, start.Count);

    UIElement* sliderRow = FindRow(*m_Parent, kResetWeightSliderRow.Label);
    ASSERT_NE(sliderRow, nullptr);
    Label* sliderLabel = FindFirst<Label>(*sliderRow);
    Slider* weightSlider = FindFirst<Slider>(*sliderRow);
    ASSERT_NE(sliderLabel, nullptr);
    ASSERT_NE(weightSlider, nullptr);
    weightSlider->SetValueWithoutNotify(9.0f);
    weightSlider->NotifyValueChanged();
    ASSERT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Weights[0], 9.0f);
    DoubleClickLabel(*sliderLabel);
    EXPECT_EQ(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Weights[0], start.Weights[0]);

    UIElement* rotationRow = FindRow(*m_Parent, kResetRotationYRow.Label);
    ASSERT_NE(rotationRow, nullptr);
    Label* rotationLabel = FindFirst<Label>(*rotationRow);
    FloatField* rotationField = FindFirst<FloatField>(*rotationRow);
    ASSERT_NE(rotationLabel, nullptr);
    ASSERT_NE(rotationField, nullptr);
    rotationField->SetValue(85.0f);
    rotationField->NotifyValueChanged();
    ASSERT_NEAR(EulerDegreesOf(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Rotation).y, 85.0f,
                kEulerToleranceDeg);
    DoubleClickLabel(*rotationLabel);
    EXPECT_NEAR(EulerDegreesOf(m_World.GetComponent<DefaultResetNumbers>(m_Entities[0])->Rotation).y,
                EulerDegreesOf(start.Rotation).y, kEulerToleranceDeg);
}

TEST(InspectorDefaultColorRowTest, SwatchReadoutAndPickerApplyWriteAllFourChannelsWithOneUndoStep)
{
    InitializeEngine();
    InspectorDrag::ClearLabelDragState();

    constexpr ColorLinear kInitial{0.2f, 0.5f, 0.8f, 0.75f};
    constexpr std::uint32_t kInitialSwatchArgb = 0xFF3380CCu;
    constexpr std::uint32_t kPreviewArgb = 0x40112233u;
    constexpr std::uint32_t kPickedArgb = 0x80CC6633u;
    constexpr std::uint32_t kPickedSwatchArgb = 0xFFCC6633u;

    ECS::World world{nullptr};
    Editor::UndoRedoService undo;
    const ECS::EntityHandle entity = world.Create(ReflectedColor{kInitial}).GetHandle();

    std::optional<ColorPickerCallbacks> pickerCallbacks;
    std::uint32_t openedArgb = 0;
    float openedIntensity = 0.0f;

    UIElement parent{"div"};
    InspectorContext context;
    context.Parent = &parent;
    context.World = &world;
    context.Entity = entity;
    context.Entities = {entity};
    context.Undo = &undo;
    context.OpenColorPickerWindow = [&](std::uint32_t argb, float intensity, ColorPickerCallbacks callbacks) {
        openedArgb = argb;
        openedIntensity = intensity;
        pickerCallbacks = std::move(callbacks);
    };

    ASSERT_TRUE(RenderDefaultComponentInspector(context, ECS::GetComponentTypeId<ReflectedColor>()));
    InspectorDrag::AutoSetupDragForInspector(&parent);

    UIElement* row = FindRow(parent, "Tint");
    ASSERT_NE(row, nullptr);

    Label* nameLabel = FindFirst<Label>(*row);
    ASSERT_NE(nameLabel, nullptr);
    EXPECT_TRUE(nameLabel->HasClass("inspector-label-no-drag"));
    EXPECT_FALSE(nameLabel->HasClass("inspector-label-draggable"));

    UIElement* field = nullptr;
    for (const auto& child : row->GetChildren())
    {
        if (child->HasClass("inspector-field"))
        {
            field = child.get();
            break;
        }
    }
    ASSERT_NE(field, nullptr);
    EXPECT_TRUE(field->HasClass("inspector-color-swatch-field"));
    ASSERT_EQ(field->GetChildren().size(), 2u);

    UIElement* swatch = field->GetChildren()[0].get();
    Label* readout = dynamic_cast<Label*>(field->GetChildren()[1].get());
    ASSERT_NE(swatch, nullptr);
    ASSERT_NE(readout, nullptr);

    EXPECT_EQ(swatch->Style().Get(Style::BackgroundColor), kInitialSwatchArgb);
    EXPECT_EQ(readout->GetText(), "(0.20, 0.50, 0.80)");

    Dispatch(*swatch, kEventMouseDown);
    ASSERT_TRUE(pickerCallbacks.has_value());
    EXPECT_EQ(openedArgb, kInitialSwatchArgb);
    EXPECT_FLOAT_EQ(openedIntensity, 1.0f);

    pickerCallbacks->onValueChanging(kPreviewArgb, 1.0f);
    pickerCallbacks->onApply(kPickedArgb, 1.0f);

    const ColorLinear expected = ColorUtils::UnpackArgb(kPickedArgb);
    const ColorLinear& applied = world.GetComponent<ReflectedColor>(entity)->Tint;
    EXPECT_FLOAT_EQ(applied.r, expected.r);
    EXPECT_FLOAT_EQ(applied.g, expected.g);
    EXPECT_FLOAT_EQ(applied.b, expected.b);
    EXPECT_FLOAT_EQ(applied.a, expected.a);
    EXPECT_EQ(swatch->Style().Get(Style::BackgroundColor), kPickedSwatchArgb);
    EXPECT_EQ(readout->GetText(), "(0.80, 0.40, 0.20)");
    EXPECT_EQ(undo.GetUndoCount(), 1u);

    undo.Undo();
    const ColorLinear& restored = world.GetComponent<ReflectedColor>(entity)->Tint;
    EXPECT_FLOAT_EQ(restored.r, kInitial.r);
    EXPECT_FLOAT_EQ(restored.g, kInitial.g);
    EXPECT_FLOAT_EQ(restored.b, kInitial.b);
    EXPECT_FLOAT_EQ(restored.a, kInitial.a);

    InspectorDrag::ClearLabelDragState();
}
