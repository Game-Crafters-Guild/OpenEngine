// The Transform inspector over a selection of two entities with different transforms: Escape after typing and a
// cancelled label drag give each entity its own transform back, the fields show what they showed before, and no undo
// step is added. Enter writes the typed value to each entity as one step.

#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/TransformInspector.h"
#include "RowContextMenuGesture.h"

#include "Components/Hierarchy.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Input/KeyCodes.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Types/StringId.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UI/UIManager.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{

// Far enough past the label drag thresholds of the row label and of the axis labels to move the value.
constexpr float kDragDistancePx = 40.0f;

// Transforms with no round numbers, as a gizmo drag leaves them: the restore must give back the stored bytes, not
// the text that the fields show.
Components::Transform PrimaryTransform()
{
    return Components::Transform::FromTRS(Mathematics::WorldPosition{1.23456789012, -2.5, 3.7500001},
                                          Quaternion::FromAxisAngle(Vector3(0.3f, 1.0f, 0.2f).Normalize(), 0.7123f),
                                          Vector3(1.25f, 0.8123457f, 2.0f));
}

Components::Transform PeerTransform()
{
    return Components::Transform::FromTRS(Mathematics::WorldPosition{-7.65432109876, 4.2, 0.125},
                                          Quaternion::FromAxisAngle(Vector3(1.0f, 0.0f, 0.0f), 1.1f),
                                          Vector3(0.5f, 1.5f, 3.2512345f));
}

// The parent of the peer: turned and scaled, so a World Position edit of the peer converts back to local space.
Components::Transform PeerParentTransform()
{
    return Components::Transform::FromTRS(Mathematics::WorldPosition{3.5, -1.25, 10.0},
                                          Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), 0.6f),
                                          Vector3(2.0f, 2.0f, 2.0f));
}

// The component fields of the four rows: "Transform.LocalPosition.X" and so on.
constexpr std::array<std::string_view, 4> kRowIds = {"Transform.LocalPosition", "Transform.LocalRotation",
                                                     "Transform.LocalScale", "Transform.WorldPosition"};
constexpr std::array<std::string_view, 3> kAxes = {"X", "Y", "Z"};
constexpr std::size_t kRowScale = 2;
constexpr std::size_t kFieldCount = kRowIds.size() * kAxes.size();

using EditorTesting::FindFirst;

void Dispatch(UIElement& element, EventId id, float x = 0.0f)
{
    UIEvent event{};
    event.Id = id;
    event.Button = 0;
    event.X = x;
    element.DispatchEvent(event);
}

// The label just before `element` among its siblings: the axis label of a component field, the row label of a row's
// three-axis field.
Label* LabelBefore(UIElement& element)
{
    UIElement* parent = element.GetParent();
    if (!parent)
        return nullptr;
    Label* label = nullptr;
    for (const auto& child : parent->GetChildren())
    {
        if (child.get() == &element)
            return label;
        label = dynamic_cast<Label*>(child.get());
    }
    return nullptr;
}

// One component field, by its row and axis.
struct AxisField
{
    std::size_t Row = 0;
    std::size_t Axis = 0;
    std::string Id() const { return std::string(kRowIds[Row]) + "." + std::string(kAxes[Axis]); }
};

std::string AxisTestName(const ::testing::TestParamInfo<AxisField>& info)
{
    constexpr std::array<std::string_view, 4> kRowNames = {"Position", "Rotation", "Scale", "WorldPosition"};
    return std::string(kRowNames[info.param.Row]) + std::string(kAxes[info.param.Axis]);
}

// What the inspector edits: the primary entity alone, or the primary and a peer under a parent.
enum class Selection
{
    PrimaryOnly,
    PrimaryAndPeer,
};

class TransformInspectorEscapeTest : public ::testing::TestWithParam<AxisField>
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
        RegisterTransformInspector();
    }

    void TearDown() override { InspectorDrag::ClearLabelDragState(); }

    // Builds the section under `root` and finds the field under test. A root that a UI manager owns gives the
    // section a focus to read.
    void Render(Selection selection, UIElement& root)
    {
        startTransforms.push_back(PrimaryTransform());
        entities.push_back(world.Create(startTransforms.back()).GetHandle());
        if (selection == Selection::PrimaryAndPeer)
        {
            const ECS::EntityHandle peerParent = world.Create(PeerParentTransform()).GetHandle();
            startTransforms.push_back(PeerTransform());
            entities.push_back(world.Create(startTransforms.back(), Components::Parent{peerParent}).GetHandle());
        }
        InspectorContext context;
        context.Parent = &root;
        context.World = &world;
        context.Entity = entities.front();
        context.Entities = entities;
        context.Undo = &undo;
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::Transform>();
        ASSERT_NE(inspector, nullptr);
        (*inspector)(context);
        field = root.FindById(HashStringId(GetParam().Id()));
        ASSERT_NE(field, nullptr) << GetParam().Id();
        editor = FindFirst<TextInput>(*field);
        ASSERT_NE(editor, nullptr);
        shownAtStart = ShownTexts(root);
    }

    void Render(Selection selection = Selection::PrimaryAndPeer) { Render(selection, parent); }

    // The editing form of every component field: the unfocused form needs a layout pass to choose its text.
    static std::array<std::string, kFieldCount> ShownTexts(UIElement& root)
    {
        std::array<std::string, kFieldCount> texts;
        for (std::size_t row = 0; row < kRowIds.size(); ++row)
        {
            for (std::size_t axis = 0; axis < kAxes.size(); ++axis)
            {
                UIElement* component = root.FindById(HashStringId(AxisField{row, axis}.Id()));
                TextInput* text = component ? FindFirst<TextInput>(*component) : nullptr;
                if (!text)
                    continue;
                Dispatch(*component, kEventFocusIn);
                texts[row * kAxes.size() + axis] = text->GetValue();
                Dispatch(*component, kEventFocusOut);
            }
        }
        return texts;
    }

    const Components::Transform& Stored(std::size_t index) { return *world.GetComponent<Components::Transform>(entities[index]); }

    // Each entity has the transform it had before, byte for byte: the cancel puts back the stored position and basis
    // and does no Euler-angle conversion, so the rotation needs no tolerance. The message gives the rotation error.
    void ExpectEachTransformKept()
    {
        for (std::size_t index = 0; index < entities.size(); ++index)
        {
            const Components::Transform& stored = Stored(index);
            const Components::Transform& want = startTransforms[index];
            EXPECT_EQ(stored.GetPosition(), want.GetPosition()) << "entity " << index;
            EXPECT_EQ(std::memcmp(&stored.Basis, &want.Basis, sizeof(stored.Basis)), 0)
                << "entity " << index << ": the rotation differs by " << RotationErrorDegrees(stored, want)
                << " degrees, the scale by (" << stored.GetScale().x - want.GetScale().x << ", "
                << stored.GetScale().y - want.GetScale().y << ", " << stored.GetScale().z - want.GetScale().z << ")";
        }
    }

    // The angle of the turn from the rotation of `a` to the rotation of `b`.
    static float RotationErrorDegrees(const Components::Transform& a, const Components::Transform& b)
    {
        const glm::quat qa = a.GetRotation().GetGLM();
        const glm::quat qb = b.GetRotation().GetGLM();
        const double dot = std::fabs(static_cast<double>(qa.w) * qb.w + static_cast<double>(qa.x) * qb.x +
                                     static_cast<double>(qa.y) * qb.y + static_cast<double>(qa.z) * qb.z);
        return Mathematics::ToDegrees(static_cast<float>(2.0 * std::acos(std::min(dot, 1.0))));
    }

    void ExpectNothingChanged(UIElement& root)
    {
        ExpectEachTransformKept();
        EXPECT_EQ(ShownTexts(root), shownAtStart);
        EXPECT_EQ(undo.GetUndoCount(), 0u);
    }

    void ExpectNothingChanged() { ExpectNothingChanged(parent); }

    // The last selected entity moved: the peer in a selection of two, else the primary.
    bool LastEntityMoved()
    {
        const Components::Transform& stored = Stored(entities.size() - 1);
        const Components::Transform& start = startTransforms.back();
        return stored.GetPosition() != start.GetPosition() || std::memcmp(&stored.Basis, &start.Basis, sizeof(stored.Basis)) != 0;
    }

    // Focus as the user gives it: the field selects its whole text, so a typed character replaces it.
    void TypeFive()
    {
        Dispatch(*field, kEventFocusIn);
        editor->OnChar(static_cast<unsigned int>('5'));
    }

    void PressEscape()
    {
        editor->OnKey(Input::kKeyCode_Escape, 0, nullptr);
        Dispatch(*field, kEventFocusOut);
    }

    void Drag(Label& label)
    {
        Dispatch(label, kEventMouseDown);
        Dispatch(label, kEventMouseMove, kDragDistancePx);
    }

    ECS::World world{nullptr};
    Editor::UndoRedoService undo;
    UIElement parent{"div"};
    std::vector<Components::Transform> startTransforms;
    std::vector<ECS::EntityHandle> entities;
    UIElement* field = nullptr;
    TextInput* editor = nullptr;
    std::array<std::string, kFieldCount> shownAtStart;
};

// The rows, each by its X field.
class TransformInspectorRowLabelEscapeTest : public TransformInspectorEscapeTest
{
};

// The Local Scale row with Linked Scale Values on, by its X field, on a tree that a UI manager owns, so the typed
// field holds the manager's focus while the Escape ends the edit.
class TransformInspectorFocusedLinkedScaleEscapeTest : public TransformInspectorEscapeTest
{
  protected:
    void SetUp() override
    {
        auto root = std::make_unique<UIElement>();
        managedRoot = root.get();
        manager.SetRoot(std::move(root));
        ASSERT_NO_FATAL_FAILURE(Render(Selection::PrimaryAndPeer, *managedRoot));
        ASSERT_NO_FATAL_FAILURE(TurnLinkedScaleOn());
    }

    // Turns Linked Scale Values on through the Local Scale row's menu, which a right-click on the row label opens.
    void TurnLinkedScaleOn()
    {
        UIElement* row = field->GetParent()->GetParent();
        ASSERT_NE(row, nullptr);
        Label* label = LabelBefore(*field->GetParent());
        ASSERT_NE(label, nullptr);
        const std::optional<InterceptableContextMenu::Capture> menu = EditorTesting::OpenRowContextMenu(*row, *label);
        ASSERT_TRUE(menu.has_value());
        const uint32_t command = EditorTesting::CapturedCommand(*menu, "Linked Scale Values");
        ASSERT_NE(command, 0u);
        ASSERT_TRUE(static_cast<bool>(menu->Invoke));
        menu->Invoke(command);
    }

    UIManager manager{nullptr};
    UIElement* managedRoot = nullptr;
};

std::vector<AxisField> EachAxisField()
{
    std::vector<AxisField> fields;
    for (std::size_t row = 0; row < kRowIds.size(); ++row)
        for (std::size_t axis = 0; axis < kAxes.size(); ++axis)
            fields.push_back({row, axis});
    return fields;
}

} // namespace

TEST_P(TransformInspectorEscapeTest, EscapeAfterTypingKeepsEachTransform)
{
    ASSERT_NO_FATAL_FAILURE(Render());
    TypeFive();
    ASSERT_TRUE(LastEntityMoved()) << "typing previews into every selected entity";

    PressEscape();

    ExpectNothingChanged();
}

TEST_P(TransformInspectorEscapeTest, EscapeAfterTypingOverOneEntityKeepsTheTransform)
{
    ASSERT_NO_FATAL_FAILURE(Render(Selection::PrimaryOnly));
    TypeFive();
    ASSERT_TRUE(LastEntityMoved()) << "typing previews into the entity";

    PressEscape();

    ExpectNothingChanged();
}

TEST_P(TransformInspectorEscapeTest, EscapeWithoutTypingWritesNothing)
{
    ASSERT_NO_FATAL_FAILURE(Render());
    Dispatch(*field, kEventFocusIn);

    PressEscape();

    ExpectNothingChanged();
}

TEST_P(TransformInspectorEscapeTest, AnAxisLabelDragThenEscapeKeepsEachTransform)
{
    ASSERT_NO_FATAL_FAILURE(Render());
    Label* axisLabel = LabelBefore(*field);
    ASSERT_NE(axisLabel, nullptr);
    Drag(*axisLabel);
    ASSERT_TRUE(LastEntityMoved()) << "the drag previews into every selected entity";

    Dispatch(*axisLabel, kEventMouseCancel);

    ExpectNothingChanged();
}

TEST_P(TransformInspectorEscapeTest, EnterAfterTypingMovesEachEntityAsOneStep)
{
    ASSERT_NO_FATAL_FAILURE(Render());
    TypeFive();
    editor->OnKey(Input::kKeyCode_Enter, 0, nullptr);
    Dispatch(*field, kEventFocusOut);

    EXPECT_TRUE(LastEntityMoved());
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    undo.Undo();
    ExpectEachTransformKept();
}

// The row label ("Local Position") drags the three axes of its row.
TEST_P(TransformInspectorRowLabelEscapeTest, ARowLabelDragThenEscapeKeepsEachTransform)
{
    ASSERT_NO_FATAL_FAILURE(Render());
    Label* rowLabel = LabelBefore(*field->GetParent());
    ASSERT_NE(rowLabel, nullptr);
    Drag(*rowLabel);
    ASSERT_TRUE(LastEntityMoved()) << "the drag previews into every selected entity";

    Dispatch(*rowLabel, kEventMouseCancel);

    ExpectNothingChanged();
}

// Typing in X writes the value into Y and Z of the focused row. Escape gives all three boxes and each entity the
// scale from before the edit.
TEST_P(TransformInspectorFocusedLinkedScaleEscapeTest, EscapeRestoresTheOtherAxesOfTheFocusedRow)
{
    manager.FocusElement(field);
    editor->SelectAll();
    editor->OnChar(static_cast<unsigned int>('5'));
    ASSERT_EQ(Stored(0).GetScale().z, 5.0f) << "the linked row writes the typed value into Z";

    editor->OnKey(Input::kKeyCode_Escape, 0, nullptr);
    ASSERT_EQ(manager.GetFocusedElementId(), GetParam().Id()) << "the field keeps the focus through the Escape";
    manager.ClearFocus();

    ExpectNothingChanged(*managedRoot);
}

INSTANTIATE_TEST_SUITE_P(EachAxisField, TransformInspectorEscapeTest, ::testing::ValuesIn(EachAxisField()), AxisTestName);

INSTANTIATE_TEST_SUITE_P(EachRow, TransformInspectorRowLabelEscapeTest,
                         ::testing::Values(AxisField{0, 0}, AxisField{1, 0}, AxisField{2, 0}, AxisField{3, 0}), AxisTestName);

INSTANTIATE_TEST_SUITE_P(LocalScale, TransformInspectorFocusedLinkedScaleEscapeTest,
                         ::testing::Values(AxisField{kRowScale, 0}), AxisTestName);
