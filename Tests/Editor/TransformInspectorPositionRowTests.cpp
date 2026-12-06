// The Transform inspector's Local Position and World Position rows: the exact double position on display, on a
// typed commit, in the entity's live physics body and through the clipboard text. Also Escape in the linked Local
// Scale row.
// Built in process over a live World, as in InspectorDoubleRowTests.

#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Inspectors/TransformInspector.h"
#include "RowContextMenuGesture.h"
#include "ScopedTestPhysics.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Input/KeyCodes.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <cstdint>
#include <optional>
#include <string>

using namespace GameEngine;

namespace
{

// A position 300 km out that a 32-bit float cannot hold: the float spacing there is 31 mm.
constexpr Mathematics::WorldPosition kFarPosition{300000.0001, 2.5, -299000.0003};

UIElement* FindById(UIElement& element, const std::string& id)
{
    if (element.GetId() == id)
        return &element;
    for (const auto& child : element.GetChildren())
        if (UIElement* found = FindById(*child, id))
            return found;
    return nullptr;
}

using EditorTesting::FindFirst;

// Sends the focus event that the UI manager sends, so the test does not name the field's type.
void SetFocus(UIElement& field, bool focused)
{
    UIEvent event{};
    event.Id = focused ? kEventFocusIn : kEventFocusOut;
    field.DispatchEvent(event);
}

class TransformInspectorPositionRowTest : public ::testing::Test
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

    static Components::Transform TransformAt(const Mathematics::WorldPosition& position)
    {
        return Components::Transform::FromTRS(position, Quaternion(), Vector3(1.0f, 1.0f, 1.0f));
    }

    ECS::EntityHandle CreateAt(const Mathematics::WorldPosition& position)
    {
        return world.Create(TransformAt(position)).GetHandle();
    }

    // With a peer position, the inspector edits a selection of two: the primary and the peer.
    void Render(const Mathematics::WorldPosition& position, const Mathematics::WorldPosition* peerPosition = nullptr)
    {
        entity = CreateAt(position);
        Inspect(peerPosition);
    }

    // The inspector edits a child at `localPosition` under a root entity at `parentPosition`.
    void RenderChild(const Mathematics::WorldPosition& parentPosition, const Mathematics::WorldPosition& localPosition)
    {
        const ECS::EntityHandle root = CreateAt(parentPosition);
        entity = world.Create(TransformAt(localPosition), Components::Parent{root}).GetHandle();
        Inspect(nullptr);
    }

    void Inspect(const Mathematics::WorldPosition* peerPosition)
    {
        InspectorContext context;
        context.Parent = &parent;
        context.World = &world;
        context.Entity = entity;
        context.Undo = &undo;
        if (peerPosition)
        {
            peer = CreateAt(*peerPosition);
            context.Entities = {entity, peer};
        }
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::Transform>();
        ASSERT_NE(inspector, nullptr);
        (*inspector)(context);
    }

    // The unfocused text needs a layout pass to choose its form, so the test reads the editing form.
    std::string ShownText(const char* axisId)
    {
        UIElement* field = FindById(parent, axisId);
        TextInput* editor = field ? FindFirst<TextInput>(*field) : nullptr;
        if (!editor)
            return {};
        SetFocus(*field, true);
        std::string text = editor->GetValue();
        SetFocus(*field, false);
        return text;
    }

    void TypeIntoField(const char* axisId, const std::string& text)
    {
        UIElement* field = FindById(parent, axisId);
        ASSERT_NE(field, nullptr);
        TextInput* editor = FindFirst<TextInput>(*field);
        ASSERT_NE(editor, nullptr);
        SetFocus(*field, true);
        editor->OnKey(Input::kKeyCode_End, 0, nullptr);
        while (!editor->GetValue().empty())
            editor->OnKey(Input::kKeyCode_Backspace, 0, nullptr);
        for (const char c : text)
            editor->OnChar(static_cast<unsigned int>(c));
        SetFocus(*field, false);
    }

    // Turns Linked Scale Values on through the Local Scale row's menu, which a right-click on the row label opens.
    void TurnLinkedScaleOn()
    {
        UIElement* scaleField = FindById(parent, "Transform.LocalScale");
        ASSERT_NE(scaleField, nullptr);
        UIElement* row = scaleField->GetParent();
        ASSERT_NE(row, nullptr);
        Label* label = nullptr;
        for (const auto& child : row->GetChildren())
        {
            label = dynamic_cast<Label*>(child.get());
            if (label)
                break;
        }
        ASSERT_NE(label, nullptr);
        const std::optional<InterceptableContextMenu::Capture> menu = EditorTesting::OpenRowContextMenu(*row, *label);
        ASSERT_TRUE(menu.has_value());
        const uint32_t command = EditorTesting::CapturedCommand(*menu, "Linked Scale Values");
        ASSERT_NE(command, 0u);
        ASSERT_TRUE(static_cast<bool>(menu->Invoke));
        menu->Invoke(command);
    }

    ECS::World world{nullptr};
    Editor::UndoRedoService undo;
    UIElement parent{"div"};
    ECS::EntityHandle entity{};
    ECS::EntityHandle peer{};
};

} // namespace

TEST_F(TransformInspectorPositionRowTest, TheRowShowsTheExactFarPosition)
{
    ASSERT_NO_FATAL_FAILURE(Render(kFarPosition));
    EXPECT_EQ(ShownText("Transform.LocalPosition.X"), "300000.0001");
    EXPECT_EQ(ShownText("Transform.LocalPosition.Y"), "2.5");
    EXPECT_EQ(ShownText("Transform.LocalPosition.Z"), "-299000.0003");
}

TEST_F(TransformInspectorPositionRowTest, ATypedPositionCommitsTheExactDouble)
{
    ASSERT_NO_FATAL_FAILURE(Render(Mathematics::WorldPosition{}));
    ASSERT_NO_FATAL_FAILURE(TypeIntoField("Transform.LocalPosition.X", "300000.0001"));
    EXPECT_EQ(world.GetComponent<Components::Transform>(entity)->GetPosition().X, 300000.0001);
    EXPECT_EQ(undo.GetUndoCount(), 1u);
}

// The typed position reaches the entity's live physics body in double. 300 km out, two adjacent 32-bit values are
// 31.25 mm apart, so a position that passes through 32 bits leaves the body 10 mm from its entity.
TEST_F(TransformInspectorPositionRowTest, ATypedFarPositionPutsThePhysicsBodyAtItsEntity)
{
    ScopedTestPhysics physics;
    entity = physics.CreateDynamicSphere(world, Mathematics::WorldPosition{});
    ASSERT_NO_FATAL_FAILURE(Inspect(nullptr));
    ASSERT_NO_FATAL_FAILURE(TypeIntoField("Transform.LocalPosition.X", "300000.01"));
    EXPECT_EQ(Components::ComputeWorldPose(world, entity).GetPosition().X, 300000.01);
    EXPECT_NEAR(ScopedTestPhysics::BodyPose(world, entity).position.X, 300000.01, 1.0e-4);
}

// A float holds 300000.0001 as 300000, so a float move leaves the peer 0.1 mm short.
TEST_F(TransformInspectorPositionRowTest, APeerMovesByTheExactDoubleDelta)
{
    const Mathematics::WorldPosition peerPosition{12.34567891, 0.0, 0.0};
    ASSERT_NO_FATAL_FAILURE(Render(Mathematics::WorldPosition{}, &peerPosition));
    ASSERT_NO_FATAL_FAILURE(TypeIntoField("Transform.LocalPosition.X", "300000.0001"));
    EXPECT_NEAR(world.GetComponent<Components::Transform>(peer)->GetPosition().X, 300012.34577891, 1e-9);
}

// The world row composes the parent chain in double: a float shows 300 000 for both entities.
TEST_F(TransformInspectorPositionRowTest, TheWorldRowShowsTheExactFarPosition)
{
    ASSERT_NO_FATAL_FAILURE(Render(kFarPosition));
    EXPECT_EQ(ShownText("Transform.WorldPosition.X"), "300000.0001");
    EXPECT_EQ(ShownText("Transform.WorldPosition.Z"), "-299000.0003");
}

TEST_F(TransformInspectorPositionRowTest, TheWorldRowOfAChildOfAFarParentIsExact)
{
    ASSERT_NO_FATAL_FAILURE(RenderChild(kFarPosition, Mathematics::WorldPosition{0.5, 0.0, 0.0}));
    EXPECT_EQ(ShownText("Transform.WorldPosition.X"), "300000.5001");
    EXPECT_EQ(ShownText("Transform.WorldPosition.Y"), "2.5");
    EXPECT_EQ(ShownText("Transform.WorldPosition.Z"), "-299000.0003");
}

TEST_F(TransformInspectorPositionRowTest, RotationAndScaleEditsUnderAFarParentKeepTheExactWorldPosition)
{
    const ECS::EntityHandle root = world.Create(Components::Transform::FromTRS(
        kFarPosition, Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), 0.7f), Vector3(2.0f, 1.5f, 0.5f))).GetHandle();
    entity = world.Create(TransformAt(Mathematics::WorldPosition{1.0, 0.25, -3.0}), Components::Parent{root}).GetHandle();
    Inspect(nullptr);
    const Mathematics::WorldPosition before = Components::ComputeWorldPose(world, entity).GetPosition();
    ASSERT_NO_FATAL_FAILURE(TypeIntoField("Transform.LocalRotation.Y", "30"));
    ASSERT_NO_FATAL_FAILURE(TypeIntoField("Transform.LocalScale.X", "3"));
    EXPECT_EQ(Components::ComputeWorldPose(world, entity).GetPosition(), before);
    EXPECT_NEAR(world.GetComponent<Components::Transform>(entity)->GetScale().x, 3.0f, 1e-6f);
}

// With Linked Scale Values on, the row writes the typed X into all three axes while the user types. Escape gives the
// entity and the three boxes the scale from before the edit.
TEST_F(TransformInspectorPositionRowTest, EscapeInALinkedScaleRowRestoresTheScale)
{
    ASSERT_NO_FATAL_FAILURE(Render(Mathematics::WorldPosition{}));
    ASSERT_NO_FATAL_FAILURE(TurnLinkedScaleOn());
    UIElement* scaleX = FindById(parent, "Transform.LocalScale.X");
    ASSERT_NE(scaleX, nullptr);
    TextInput* editor = FindFirst<TextInput>(*scaleX);
    ASSERT_NE(editor, nullptr);
    SetFocus(*scaleX, true);
    editor->SelectAll();
    editor->OnChar(static_cast<unsigned int>('2'));
    ASSERT_EQ(world.GetComponent<Components::Transform>(entity)->GetScale().z, 2.0f);
    editor->OnKey(Input::kKeyCode_Escape, 0, nullptr);
    SetFocus(*scaleX, false);
    const Vector3 scale = world.GetComponent<Components::Transform>(entity)->GetScale();
    EXPECT_EQ(scale.x, 1.0f);
    EXPECT_EQ(scale.y, 1.0f);
    EXPECT_EQ(scale.z, 1.0f);
    EXPECT_EQ(ShownText("Transform.LocalScale.X"), "1");
    EXPECT_EQ(ShownText("Transform.LocalScale.Y"), "1");
    EXPECT_EQ(ShownText("Transform.LocalScale.Z"), "1");
}

TEST_F(TransformInspectorPositionRowTest, ATypedWorldPositionLandsExactly)
{
    ASSERT_NO_FATAL_FAILURE(RenderChild(kFarPosition, Mathematics::WorldPosition{}));
    ASSERT_NO_FATAL_FAILURE(TypeIntoField("Transform.WorldPosition.X", "300001.2345"));
    EXPECT_EQ(world.GetComponent<Components::Transform>(entity)->GetPosition().X, 300001.2345 - kFarPosition.X);
    EXPECT_EQ(Components::ComputeWorldPose(world, entity).GetPosition().X, 300001.2345);
}

TEST_F(TransformInspectorPositionRowTest, AWorldRowPeerMovesByTheExactDoubleDelta)
{
    const Mathematics::WorldPosition peerPosition{12.34567891, 0.0, 0.0};
    ASSERT_NO_FATAL_FAILURE(Render(Mathematics::WorldPosition{}, &peerPosition));
    ASSERT_NO_FATAL_FAILURE(TypeIntoField("Transform.WorldPosition.X", "300000.0001"));
    EXPECT_NEAR(world.GetComponent<Components::Transform>(peer)->GetPosition().X, 300012.34577891, 1e-9);
}

TEST_F(TransformInspectorPositionRowTest, RowCopyTextPastesBackTheExactPosition)
{
    EXPECT_EQ(TransformRowClipboardText(kFarPosition), "300000.0001, 2.5, -299000.0003");
    Mathematics::WorldPosition pasted;
    ASSERT_TRUE(TryParseTransformRowClipboardText(TransformRowClipboardText(kFarPosition), pasted));
    EXPECT_EQ(pasted, kFarPosition);
}

TEST_F(TransformInspectorPositionRowTest, RowPasteTakesALeadingPlusOnlyBeforeANumber)
{
    Mathematics::WorldPosition pasted;
    ASSERT_TRUE(TryParseTransformRowClipboardText("+1, +.5, -2", pasted));
    EXPECT_EQ(pasted, (Mathematics::WorldPosition{1.0, 0.5, -2.0}));
    EXPECT_FALSE(TryParseTransformRowClipboardText("+-1, 0, 0", pasted));
}

TEST_F(TransformInspectorPositionRowTest, RowPasteReadsTheGroupedTextTheFieldsShow)
{
    Mathematics::WorldPosition pasted;
    ASSERT_TRUE(TryParseTransformRowClipboardText("300 000.0001, 2.5, -299 000.0003", pasted));
    EXPECT_EQ(pasted, kFarPosition);
    ASSERT_TRUE(TryParseTransformRowClipboardText("300 000.0001\t2.5\t-299 000.0003\n", pasted));
    EXPECT_EQ(pasted, kFarPosition);
}

TEST_F(TransformInspectorPositionRowTest, RowPasteRefusesTextItCannotReadExactly)
{
    const Mathematics::WorldPosition kept{7.0, 8.0, 9.0};
    Mathematics::WorldPosition pasted = kept;
    EXPECT_FALSE(TryParseTransformRowClipboardText("300,000.5\t2\t3", pasted));
    EXPECT_FALSE(TryParseTransformRowClipboardText("1,5; 2,5; 3,5", pasted));
    EXPECT_FALSE(TryParseTransformRowClipboardText("1, 2, 3, 4", pasted));
    EXPECT_FALSE(TryParseTransformRowClipboardText("1, 2", pasted));
    EXPECT_FALSE(TryParseTransformRowClipboardText("1, 2, x", pasted));
    EXPECT_FALSE(TryParseTransformRowClipboardText("30 00, 0, 0", pasted));
    EXPECT_FALSE(TryParseTransformRowClipboardText("1,\t2,\t3", pasted));
    EXPECT_EQ(pasted, kept);
}

TEST_F(TransformInspectorPositionRowTest, RotationOrScaleRowPasteRefusesAValueAFloatCannotHold)
{
    Vector3 pasted(7.0f, 8.0f, 9.0f);
    EXPECT_FALSE(TryParseTransformRowClipboardText("1e300, 0, 0", pasted));
    EXPECT_FALSE(TryParseTransformRowClipboardText("0, 0, -1e39", pasted));
    EXPECT_EQ(pasted.x, 7.0f);
    EXPECT_EQ(pasted.z, 9.0f);
    ASSERT_TRUE(TryParseTransformRowClipboardText("3.4e38, 0, 0", pasted));
    EXPECT_EQ(pasted.x, 3.4e38f);
    EXPECT_EQ(pasted.z, 0.0f);
}

TEST_F(TransformInspectorPositionRowTest, RowPasteRefusesANumberWithALeadingZeroBeforeADigit)
{
    const Mathematics::WorldPosition kept{7.0, 8.0, 9.0};
    Mathematics::WorldPosition pasted = kept;
    EXPECT_FALSE(TryParseTransformRowClipboardText("300 000 2", pasted));
    EXPECT_FALSE(TryParseTransformRowClipboardText("007 1 2", pasted));
    EXPECT_EQ(pasted, kept);
    ASSERT_TRUE(TryParseTransformRowClipboardText("300 500 2", pasted));
    EXPECT_EQ(pasted, (Mathematics::WorldPosition{300.0, 500.0, 2.0}));
    ASSERT_TRUE(TryParseTransformRowClipboardText("0.5 0 0", pasted));
    EXPECT_EQ(pasted, (Mathematics::WorldPosition{0.5, 0.0, 0.0}));
}

TEST_F(TransformInspectorPositionRowTest, PasteRefusesAValueThatIsNotFinite)
{
    Mathematics::WorldPosition pasted;
    for (const char* text : {"nan, 0, 0", "inf, 0, 0", "0, -inf, 0", "1e400, 0, 0"})
        EXPECT_FALSE(TryParseTransformRowClipboardText(text, pasted)) << text;
    Vector3 rotation;
    Vector3 scale;
    EXPECT_FALSE(TryParseTransformClipboardText("1 2 3 4 5 6 7 8 nan", pasted, rotation, scale));
    EXPECT_FALSE(TryParseTransformClipboardText("1e400 2 3 4 5 6 7 8 9", pasted, rotation, scale));
}

TEST_F(TransformInspectorPositionRowTest, PasteTransformRefusesARotationOrScaleAFloatCannotHold)
{
    Mathematics::WorldPosition position;
    Vector3 rotation;
    Vector3 scale;
    EXPECT_FALSE(TryParseTransformClipboardText("1 2 3 1e300 5 6 7 8 9", position, rotation, scale));
    EXPECT_FALSE(TryParseTransformClipboardText("1 2 3 4 5 6 7 8 -1e39", position, rotation, scale));
    ASSERT_TRUE(TryParseTransformClipboardText("1e300 2 3 4 5 6 7 8 3.4e38", position, rotation, scale));
    EXPECT_EQ(position.X, 1e300);
    EXPECT_EQ(scale.z, 3.4e38f);
}

TEST_F(TransformInspectorPositionRowTest, PasteTransformTakesExactlyNineNumbers)
{
    const Mathematics::WorldPosition kept{7.0, 8.0, 9.0};
    Mathematics::WorldPosition position = kept;
    Vector3 rotation;
    Vector3 scale;
    EXPECT_FALSE(TryParseTransformClipboardText("1 2 3 4 5 6 7 8 9 10", position, rotation, scale));
    EXPECT_FALSE(TryParseTransformClipboardText("Position: 1, 2, 3\nRotation: 4, 5, 6\nScale: 7, 8, 9, 10", position, rotation,
                                                scale));
    EXPECT_FALSE(TryParseTransformClipboardText("1 2 3 4 5 6 7 8 x", position, rotation, scale));
    EXPECT_EQ(position, kept);
    ASSERT_TRUE(TryParseTransformClipboardText("1\t2\t3\n4\t5\t6\n7\t8\t9", position, rotation, scale));
    EXPECT_EQ(position, (Mathematics::WorldPosition{1.0, 2.0, 3.0}));
    EXPECT_EQ(scale.z, 9.0f);
}

TEST_F(TransformInspectorPositionRowTest, CopyAllTextPastesBackTheExactPosition)
{
    const std::string text = TransformClipboardText(kFarPosition, Vector3(10.0f, 20.0f, 30.0f), Vector3(1.0f, 2.0f, 3.0f),
                                                    kFarPosition);
    Mathematics::WorldPosition position;
    Vector3 rotation;
    Vector3 scale;
    ASSERT_TRUE(TryParseTransformClipboardText(text, position, rotation, scale));
    EXPECT_EQ(position, kFarPosition);
    EXPECT_EQ(rotation.y, 20.0f);
    EXPECT_EQ(scale.z, 3.0f);
}
