// The Transform inspector changes only the part of the transform that the user edits: a typed position keeps a sheared
// or mirrored basis, and each scale or rotation preview starts from the transform at the start of the edit. Built in
// process over a live World, as in TransformInspectorPositionRowTests.

#include <gtest/gtest.h>

#include "InspectorRegistry.h"
#include "Inspectors/TransformInspector.h"

#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "Input/KeyCodes.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Matrix3x3.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/Controls/Vector3Field.h"
#include "UI/UIElement.h"
#include "UI/UIEvents.h"
#include "UIElementSearch.h"
#include "UndoRedo/UndoRedoService.h"

#include <cmath>
#include <cstring>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

constexpr int kBasisElementCount = 9;
constexpr int kAxisCount = 3;
constexpr Mathematics::WorldPosition kParentPosition{10.0, 0.0, 0.0};
constexpr Mathematics::WorldPosition kStartPosition{1.0, 2.0, 3.0};
constexpr float kTurnDegrees = 30.0f;
// The tolerance of a stored scale in TransformInspectorPositionRowTests.
constexpr float kTolerance = 1.0e-6f;
// The change threshold of the inspector's rotation row, in degrees.
constexpr float kDegreesTolerance = 1.0e-4f;
constexpr int kDragSteps = 1000;
constexpr float kDragMinimumOffsetPixels = 10.0f;
// The long drag visits 100 places 0.37 px apart in a mixed order: 37 and 100 have no common factor.
constexpr int kDragPlaceCount = 100;
constexpr int kDragPlaceStride = 37;
constexpr float kDragPlacePixels = 0.37f;

Quaternion TurnAboutY(float degrees)
{
    return Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), Mathematics::ToRadians(degrees));
}

// A turn of 30 degrees about Y with `scale`: a rotation times a scale.
Mathematics::Matrix3x3 TurnedBasis(const Vector3& scale = Vector3(1.0f, 1.0f, 1.0f))
{
    return Components::Transform::FromTRS(Mathematics::WorldPosition{}, TurnAboutY(kTurnDegrees), scale).Basis;
}

// The basis of a node turned 45 degrees about Z under a parent scaled (2, 1, 1): the columns are (1.41421, 0.70711, 0),
// (-1.41421, 0.70711, 0) and (0, 0, 1), which are not orthogonal.
Mathematics::Matrix3x3 ShearedBasis()
{
    const Mathematics::Matrix3x3 parentScale =
        Mathematics::Matrix3x3::FromRows(Vector3(2.0f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), Vector3(0.0f, 0.0f, 1.0f));
    const Mathematics::Matrix3x3 turn =
        Components::Transform::FromTRS(Mathematics::WorldPosition{},
                                       Quaternion::FromAxisAngle(Vector3(0.0f, 0.0f, 1.0f), Mathematics::ToRadians(45.0f)),
                                       Vector3(1.0f, 1.0f, 1.0f))
            .Basis;
    return parentScale * turn;
}

// The turned basis with scale (-1, 1, 1): its determinant is -1.
Mathematics::Matrix3x3 MirroredBasis()
{
    return TurnedBasis(Vector3(-1.0f, 1.0f, 1.0f));
}

Components::Transform TransformOf(const Mathematics::Matrix3x3& basis)
{
    Components::Transform transform;
    transform.Position = kStartPosition;
    transform.Basis = basis;
    return transform;
}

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

// The label just before `element` among its siblings: the axis label of a component field.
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

// Sends the focus event that the UI manager sends, so the test does not name the field's type.
void SetFocus(UIElement& field, bool focused)
{
    UIEvent event{};
    event.Id = focused ? kEventFocusIn : kEventFocusOut;
    field.DispatchEvent(event);
}

void Dispatch(UIElement& element, EventId id, float x)
{
    UIEvent event{};
    event.Id = id;
    event.Button = 0;
    event.X = x;
    element.DispatchEvent(event);
}

// The rotation that the Local Rotation row shows, in degrees.
Vector3 ShownRotation(const Components::Transform& transform)
{
    Vector3 degrees;
    Components::EulerXYZDegreesFromQuaternion(transform.GetRotation(), degrees.x, degrees.y, degrees.z);
    return degrees;
}

// The pointer offsets in pixels of a drag of 1,000 steps that stays 10 px or more right of the press.
std::vector<float> LongDragOffsets()
{
    std::vector<float> offsets;
    for (int step = 0; step < kDragSteps; ++step)
        offsets.push_back(kDragMinimumOffsetPixels +
                          static_cast<float>((step * kDragPlaceStride) % kDragPlaceCount) * kDragPlacePixels);
    return offsets;
}

class TransformInspectorBasisTest : public ::testing::Test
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

    // The inspector edits an entity with `basis` at kStartPosition, a child of a root at kParentPosition, so the world
    // row converts back to local space. With a peer basis, it edits a selection of two children of that root.
    void Inspect(const Mathematics::Matrix3x3& basis, const Mathematics::Matrix3x3* peerBasis = nullptr)
    {
        const ECS::EntityHandle root =
            world.Create(Components::Transform::FromTRS(kParentPosition, Quaternion(), Vector3(1.0f, 1.0f, 1.0f)))
                .GetHandle();
        start = TransformOf(basis);
        entity = world.Create(start, Components::Parent{root}).GetHandle();

        InspectorContext context;
        context.Parent = &parent;
        context.World = &world;
        context.Entity = entity;
        context.Entities = {entity};
        context.Undo = &undo;
        if (peerBasis)
        {
            Components::Transform peerStart = TransformOf(*peerBasis);
            peerStart.Position = Mathematics::WorldPosition{-5.0, 1.0, 0.5};
            peer = world.Create(peerStart, Components::Parent{root}).GetHandle();
            context.Entities.push_back(peer);
        }
        InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::Transform>();
        ASSERT_NE(inspector, nullptr);
        (*inspector)(context);
    }

    void FindField(const char* axisId, UIElement*& field, TextInput*& editor)
    {
        field = FindById(parent, axisId);
        ASSERT_NE(field, nullptr) << axisId;
        editor = FindFirst<TextInput>(*field);
        ASSERT_NE(editor, nullptr) << axisId;
    }

    // Clears the field with Backspace, types `text` and moves the focus away, which commits.
    void TypeIntoField(const char* axisId, const std::string& text)
    {
        UIElement* field = nullptr;
        TextInput* editor = nullptr;
        ASSERT_NO_FATAL_FAILURE(FindField(axisId, field, editor));
        SetFocus(*field, true);
        editor->OnKey(Input::kKeyCode_End, 0, nullptr);
        while (!editor->GetValue().empty())
            editor->OnKey(Input::kKeyCode_Backspace, 0, nullptr);
        for (const char c : text)
            editor->OnChar(static_cast<unsigned int>(c));
        SetFocus(*field, false);
    }

    // Types `text` over the selected text of the field, as a user who selects the whole value first, and commits.
    void TypeOverSelection(const char* axisId, const std::string& text)
    {
        UIElement* field = nullptr;
        TextInput* editor = nullptr;
        ASSERT_NO_FATAL_FAILURE(FindField(axisId, field, editor));
        SetFocus(*field, true);
        editor->SelectAll();
        for (const char c : text)
            editor->OnChar(static_cast<unsigned int>(c));
        SetFocus(*field, false);
    }

    // Presses the axis label of the field, moves the pointer to each offset in pixels and releases it. The label
    // drag writes the start value plus 0.1 per pixel.
    void DragAxisLabel(const char* axisId, std::span<const float> offsets)
    {
        UIElement* field = FindById(parent, axisId);
        ASSERT_NE(field, nullptr) << axisId;
        Label* label = LabelBefore(*field);
        ASSERT_NE(label, nullptr) << axisId;
        Dispatch(*label, kEventMouseDown, 0.0f);
        for (const float x : offsets)
            Dispatch(*label, kEventMouseMove, x);
        Dispatch(*label, kEventMouseUp, offsets.back());
    }

    const Components::Transform& Stored(ECS::EntityHandle handle) { return *world.GetComponent<Components::Transform>(handle); }

    static void ExpectBasisEq(const Mathematics::Matrix3x3& actual, const Mathematics::Matrix3x3& expected)
    {
        for (int element = 0; element < kBasisElementCount; ++element)
            EXPECT_EQ(actual.Data()[element], expected.Data()[element]) << "basis element " << element;
    }

    static void ExpectBasisNear(const Mathematics::Matrix3x3& actual, const Mathematics::Matrix3x3& expected)
    {
        for (int element = 0; element < kBasisElementCount; ++element)
            EXPECT_NEAR(actual.Data()[element], expected.Data()[element], kTolerance) << "basis element " << element;
    }

    static void ExpectColumnEq(const Mathematics::Matrix3x3& actual, const Mathematics::Matrix3x3& expected, int column)
    {
        for (int axis = 0; axis < kAxisCount; ++axis)
            EXPECT_EQ(actual[column][axis], expected[column][axis]) << "column " << column << " axis " << axis;
    }

    // The column points where the column of the start basis pointed.
    void ExpectDirectionKept(const Mathematics::Matrix3x3& actual, int column) const
    {
        const Vector3 direction = Vector3(actual[column]).Normalize();
        const Vector3 startDirection = Vector3(start.Basis[column]).Normalize();
        for (int axis = 0; axis < kAxisCount; ++axis)
            EXPECT_NEAR(direction[axis], startDirection[axis], kTolerance) << "column " << column << " axis " << axis;
    }

    static void ExpectRotationNear(const Components::Transform& transform, const Vector3& degrees)
    {
        const Vector3 shown = ShownRotation(transform);
        EXPECT_NEAR(shown.x, degrees.x, kDegreesTolerance);
        EXPECT_NEAR(shown.y, degrees.y, kDegreesTolerance);
        EXPECT_NEAR(shown.z, degrees.z, kDegreesTolerance);
    }

    ECS::World world{nullptr};
    Editor::UndoRedoService undo;
    UIElement parent{"div"};
    ECS::EntityHandle entity{};
    ECS::EntityHandle peer{};
    Components::Transform start;
};

} // namespace

TEST_F(TransformInspectorBasisTest, ATypedLocalPositionKeepsAShearedBasis)
{
    const Mathematics::Matrix3x3 sheared = ShearedBasis();
    ASSERT_GT(std::abs(Vector3::Dot(Vector3(sheared[0]), Vector3(sheared[1]))), 1.0f)
        << "positive control: the X and Y columns are not orthogonal";
    ASSERT_NO_FATAL_FAILURE(Inspect(sheared));
    ASSERT_NO_FATAL_FAILURE(TypeIntoField("Transform.LocalPosition.X", "4"));
    EXPECT_EQ(Stored(entity).GetPosition(), (Mathematics::WorldPosition{4.0, 2.0, 3.0}));
    ExpectBasisEq(Stored(entity).Basis, sheared);
}

TEST_F(TransformInspectorBasisTest, ATypedWorldPositionKeepsAShearedBasis)
{
    const Mathematics::Matrix3x3 sheared = ShearedBasis();
    ASSERT_NO_FATAL_FAILURE(Inspect(sheared));
    ASSERT_NO_FATAL_FAILURE(TypeIntoField("Transform.WorldPosition.X", "20"));
    EXPECT_EQ(Components::ComputeWorldPose(world, entity).GetPosition().X, 20.0);
    EXPECT_EQ(Stored(entity).GetPosition(), (Mathematics::WorldPosition{10.0, 2.0, 3.0}));
    ExpectBasisEq(Stored(entity).Basis, sheared);
}

TEST_F(TransformInspectorBasisTest, ATypedPositionKeepsAMirroredBasis)
{
    const Mathematics::Matrix3x3 mirrored = MirroredBasis();
    ASSERT_LT(glm::determinant(mirrored.GetGLM()), 0.0f) << "positive control: the basis is mirrored";
    ASSERT_NO_FATAL_FAILURE(Inspect(mirrored));
    ASSERT_NO_FATAL_FAILURE(TypeIntoField("Transform.LocalPosition.X", "4"));
    EXPECT_EQ(Stored(entity).GetPosition(), (Mathematics::WorldPosition{4.0, 2.0, 3.0}));
    ExpectBasisEq(Stored(entity).Basis, mirrored);
}

TEST_F(TransformInspectorBasisTest, UndoOfATypedPositionGivesBackTheBasisAndThePosition)
{
    ASSERT_NO_FATAL_FAILURE(Inspect(ShearedBasis()));
    ASSERT_NO_FATAL_FAILURE(TypeIntoField("Transform.LocalPosition.X", "4"));
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    undo.Undo();
    EXPECT_EQ(Stored(entity).GetPosition(), kStartPosition);
    ExpectBasisEq(Stored(entity).Basis, start.Basis);
}

// The peer moves by the primary's change of position and keeps its own basis.
TEST_F(TransformInspectorBasisTest, APositionTypedForTwoSelectedEntitiesKeepsEachBasis)
{
    const Mathematics::Matrix3x3 mirrored = MirroredBasis();
    ASSERT_NO_FATAL_FAILURE(Inspect(ShearedBasis(), &mirrored));
    ASSERT_NO_FATAL_FAILURE(TypeIntoField("Transform.LocalPosition.X", "4"));
    EXPECT_EQ(Stored(peer).GetPosition(), (Mathematics::WorldPosition{-2.0, 1.0, 0.5}));
    ExpectBasisEq(Stored(entity).Basis, start.Basis);
    ExpectBasisEq(Stored(peer).Basis, mirrored);
}

// After the character "0" the preview holds scale X 0. The next previews start from the transform before the edit, so
// the turn stays.
TEST_F(TransformInspectorBasisTest, ATypedScaleThatStartsWithZeroKeepsTheRotation)
{
    ASSERT_NO_FATAL_FAILURE(Inspect(TurnedBasis()));
    ASSERT_NO_FATAL_FAILURE(TypeOverSelection("Transform.LocalScale.X", "0.5"));
    ExpectRotationNear(Stored(entity), Vector3(0.0f, kTurnDegrees, 0.0f));
    EXPECT_NEAR(Stored(entity).GetScale().x, 0.5f, kTolerance);
}

// An empty field previews 0. Backspace, and Delete over the selected text, both empty it.
TEST_F(TransformInspectorBasisTest, AScaleTypedIntoAClearedFieldKeepsTheRotation)
{
    ASSERT_NO_FATAL_FAILURE(Inspect(TurnedBasis()));
    ASSERT_NO_FATAL_FAILURE(TypeIntoField("Transform.LocalScale.X", "2"));
    ExpectRotationNear(Stored(entity), Vector3(0.0f, kTurnDegrees, 0.0f));

    UIElement* field = nullptr;
    TextInput* editor = nullptr;
    ASSERT_NO_FATAL_FAILURE(FindField("Transform.LocalScale.Y", field, editor));
    SetFocus(*field, true);
    editor->SelectAll();
    editor->OnKey(Input::kKeyCode_Delete, 0, nullptr);
    editor->OnChar(static_cast<unsigned int>('3'));
    SetFocus(*field, false);
    ExpectRotationNear(Stored(entity), Vector3(0.0f, kTurnDegrees, 0.0f));
    EXPECT_NEAR(Stored(entity).GetScale().x, 2.0f, kTolerance);
    EXPECT_NEAR(Stored(entity).GetScale().y, 3.0f, kTolerance);
}

// The X label drag writes 0.5, 0, -0.5, 0.5, then 1.5 at the release.
TEST_F(TransformInspectorBasisTest, ADragOfTheScaleThroughZeroAndBackKeepsTheRotation)
{
    ASSERT_NO_FATAL_FAILURE(Inspect(TurnedBasis()));
    const float offsets[] = {-5.0f, -10.0f, -15.0f, -5.0f, 5.0f};
    ASSERT_NO_FATAL_FAILURE(DragAxisLabel("Transform.LocalScale.X", offsets));
    ExpectRotationNear(Stored(entity), Vector3(0.0f, kTurnDegrees, 0.0f));
    EXPECT_NEAR(Stored(entity).GetScale().x, 1.5f, kTolerance);
    EXPECT_GT(glm::determinant(Stored(entity).Basis.GetGLM()), 0.0f);
}

// A start basis that is a rotation times a scale.
struct ComposedStart
{
    Vector3 RotationDegrees;
    Vector3 Scale;
};

class TransformInspectorComposedScaleTest : public TransformInspectorBasisTest,
                                            public ::testing::WithParamInterface<ComposedStart>
{
};

// For such a basis, a typed scale gives the basis that FromTRS composes from the shown rotation and the new scale.
TEST_P(TransformInspectorComposedScaleTest, ATypedScaleGivesTheComposedBasis)
{
    const ComposedStart& composed = GetParam();
    const Quaternion rotation =
        Components::QuaternionFromEulerXYZDegrees(composed.RotationDegrees.x, composed.RotationDegrees.y, composed.RotationDegrees.z);
    ASSERT_NO_FATAL_FAILURE(
        Inspect(Components::Transform::FromTRS(Mathematics::WorldPosition{}, rotation, composed.Scale).Basis));
    ASSERT_NO_FATAL_FAILURE(TypeOverSelection("Transform.LocalScale.X", "3"));
    const Vector3 shownScale = start.GetScale();
    const Components::Transform expected =
        Components::Transform::FromTRS(kStartPosition, start.GetRotation(), Vector3(3.0f, shownScale.y, shownScale.z));
    ExpectBasisNear(Stored(entity).Basis, expected.Basis);
    EXPECT_EQ(Stored(entity).GetPosition(), kStartPosition);
}

INSTANTIATE_TEST_SUITE_P(Starts, TransformInspectorComposedScaleTest,
                         ::testing::Values(ComposedStart{Vector3(0.0f, 30.0f, 0.0f), Vector3(1.0f, 1.0f, 1.0f)},
                                           ComposedStart{Vector3(10.0f, 20.0f, 30.0f), Vector3(2.0f, 0.5f, 3.0f)},
                                           ComposedStart{Vector3(-45.0f, 120.0f, 5.0f), Vector3(0.25f, 4.0f, 1.5f)},
                                           ComposedStart{Vector3(80.0f, -60.0f, 170.0f), Vector3(5.0f, 5.0f, 0.2f)}));

// The columns keep their directions and the angles between them, and GetScale gives the typed value.
TEST_F(TransformInspectorBasisTest, ATypedScaleKeepsAShearedBasisShear)
{
    ASSERT_NO_FATAL_FAILURE(Inspect(ShearedBasis()));
    ASSERT_NO_FATAL_FAILURE(TypeOverSelection("Transform.LocalScale.X", "3"));
    const Mathematics::Matrix3x3& basis = Stored(entity).Basis;
    EXPECT_NEAR(Stored(entity).GetScale().x, 3.0f, kTolerance);
    ExpectDirectionKept(basis, 0);
    ExpectColumnEq(basis, start.Basis, 1);
    ExpectColumnEq(basis, start.Basis, 2);
}

// The peer scales by the primary's ratio from its own start basis, so the scale 0 that "0.5" previews on the way does not
// take the peer's turn or shear.
TEST_F(TransformInspectorBasisTest, AScaleTypedForTwoSelectedEntitiesKeepsEachTurnAndShear)
{
    const Mathematics::Matrix3x3 sheared = ShearedBasis();
    ASSERT_NO_FATAL_FAILURE(Inspect(TurnedBasis(), &sheared));
    ASSERT_NO_FATAL_FAILURE(TypeOverSelection("Transform.LocalScale.X", "0.5"));
    ExpectRotationNear(Stored(entity), Vector3(0.0f, kTurnDegrees, 0.0f));
    const Mathematics::Matrix3x3& peerBasis = Stored(peer).Basis;
    for (int axis = 0; axis < kAxisCount; ++axis)
        EXPECT_NEAR(peerBasis[0][axis], sheared[0][axis] * 0.5f, kTolerance) << "axis " << axis;
    ExpectColumnEq(peerBasis, sheared, 1);
    ExpectColumnEq(peerBasis, sheared, 2);
}

// A start column of length 0 has no direction, and GetRotation shows the identity. A typed scale composes with that
// shown rotation.
TEST_F(TransformInspectorBasisTest, ATypedScaleOverAZeroStartScaleComposesWithTheShownRotation)
{
    ASSERT_NO_FATAL_FAILURE(Inspect(TurnedBasis(Vector3(0.0f, 1.0f, 1.0f))));
    ExpectRotationNear(start, Vector3(0.0f, 0.0f, 0.0f));
    ASSERT_NO_FATAL_FAILURE(TypeOverSelection("Transform.LocalScale.X", "2"));
    ExpectBasisNear(Stored(entity).Basis,
                    Components::Transform::FromTRS(kStartPosition, Quaternion(), Vector3(2.0f, 1.0f, 1.0f)).Basis);
}

// A negative scale over the start scale turns the start column over: the basis is the turn times the typed scale,
// mirrored on X. GetScale gives the length of the column.
TEST_F(TransformInspectorBasisTest, ATypedNegativeScaleMirrorsTheStartBasis)
{
    ASSERT_NO_FATAL_FAILURE(Inspect(TurnedBasis()));
    ASSERT_NO_FATAL_FAILURE(TypeOverSelection("Transform.LocalScale.X", "-2"));
    ExpectBasisNear(Stored(entity).Basis, TurnedBasis(Vector3(-2.0f, 1.0f, 1.0f)));
    EXPECT_NEAR(Stored(entity).GetScale().x, 2.0f, kTolerance);
}

TEST_F(TransformInspectorBasisTest, EscapeAfterATypedScaleGivesBackTheStartTransform)
{
    ASSERT_NO_FATAL_FAILURE(Inspect(ShearedBasis()));
    UIElement* field = nullptr;
    TextInput* editor = nullptr;
    ASSERT_NO_FATAL_FAILURE(FindField("Transform.LocalScale.X", field, editor));
    SetFocus(*field, true);
    editor->SelectAll();
    for (const char c : std::string("0.3"))
        editor->OnChar(static_cast<unsigned int>(c));
    ASSERT_NE(std::memcmp(&Stored(entity).Basis, &start.Basis, sizeof(start.Basis)), 0) << "the preview changed the basis";
    editor->OnKey(Input::kKeyCode_Escape, 0, nullptr);
    SetFocus(*field, false);
    EXPECT_EQ(Stored(entity).GetPosition(), kStartPosition);
    EXPECT_EQ(std::memcmp(&Stored(entity).Basis, &start.Basis, sizeof(start.Basis)), 0);
    EXPECT_EQ(undo.GetUndoCount(), 0u);
}

// A drag of 1,000 steps between scale X 2.58 and 6.24 of the sheared basis: the columns keep their directions.
TEST_F(TransformInspectorBasisTest, ADragOfTheScaleOverAThousandStepsDoesNotDrift)
{
    ASSERT_NO_FATAL_FAILURE(Inspect(ShearedBasis()));
    const std::vector<float> offsets = LongDragOffsets();
    ASSERT_NO_FATAL_FAILURE(DragAxisLabel("Transform.LocalScale.X", offsets));
    const Mathematics::Matrix3x3& basis = Stored(entity).Basis;
    ExpectDirectionKept(basis, 0);
    ExpectColumnEq(basis, start.Basis, 1);
    ExpectColumnEq(basis, start.Basis, 2);
}

// A drag of 1,000 steps on Rotation Z: the stored basis is the last rotation composed with the start scale. The start
// scale is not exact in a float, as an import leaves it, so the scale read back from a composed basis can differ from it.
TEST_F(TransformInspectorBasisTest, ARotationEditDoesNotDependOnThePreviewBeforeIt)
{
    ASSERT_NO_FATAL_FAILURE(Inspect(Components::Transform::FromTRS(Mathematics::WorldPosition{},
                                                                   Components::QuaternionFromEulerXYZDegrees(-45.0f, 120.0f, 5.0f),
                                                                   Vector3(0.3333333f, 7.123457f, 0.0123457f))
                                        .Basis));
    const std::vector<float> offsets = LongDragOffsets();
    ASSERT_NO_FATAL_FAILURE(DragAxisLabel("Transform.LocalRotation.Z", offsets));
    auto* rotationRow = dynamic_cast<Vector3Field*>(FindById(parent, "Transform.LocalRotation"));
    ASSERT_NE(rotationRow, nullptr);
    const Rendering::Vector3 typed = rotationRow->GetValue();
    const Components::Transform expected = Components::Transform::FromTRS(
        kStartPosition, Components::QuaternionFromEulerXYZDegrees(typed.x, typed.y, typed.z), start.GetScale());
    ExpectBasisEq(Stored(entity).Basis, expected.Basis);
}

// A press on another row's label keeps the focus in the typed field: the UI manager moves the focus of a captured press
// at its release. The drag of that row starts a new edit, which starts from the typed scale.
TEST_F(TransformInspectorBasisTest, AScaleTypedBeforeADragOfTheRotationRowIsKept)
{
    ASSERT_NO_FATAL_FAILURE(Inspect(TurnedBasis()));
    UIElement* field = nullptr;
    TextInput* editor = nullptr;
    ASSERT_NO_FATAL_FAILURE(FindField("Transform.LocalScale.X", field, editor));
    SetFocus(*field, true);
    editor->SelectAll();
    editor->OnChar(static_cast<unsigned int>('2'));
    const float offsets[] = {50.0f};
    ASSERT_NO_FATAL_FAILURE(DragAxisLabel("Transform.LocalRotation.Y", offsets));
    EXPECT_NEAR(Stored(entity).GetScale().x, 2.0f, kTolerance);
    ExpectRotationNear(Stored(entity), Vector3(0.0f, kTurnDegrees + 5.0f, 0.0f));
    SetFocus(*field, false);
    EXPECT_NEAR(Stored(entity).GetScale().x, 2.0f, kTolerance);
}
