#include "Inspectors/BoneSocket/BoneSocketInspector.h"

#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"
#include "Editor/Entities/EditorComponentTraits.h"
#include "Inspectors/BoneSocket/BoneSocketAuthoringPose.h"
#include "Inspectors/BoneSocket/BoneSocketBoneChoices.h"
#include "Inspectors/BoneSocket/BoneSocketBoneField.h"
#include "Inspectors/BoneSocket/BoneSocketPosePreview.h"
#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "UI/Controls/InspectorNotice.h"

#include <memory>
#include <string>
#include <string_view>

namespace GameEngine::Editor
{
namespace
{

using Components::BoneSocket;
using Components::BoneSocketState;
using Components::BoneSocketStatus;
using Engine::Renderer::BoneSocketResolveSystem;
using InspectorDrag::LiveInspectedWorld;

constexpr const char* kInheritScaleTooltip =
    "On: the socket takes the bone's scale, so the held item grows and shrinks with the bone. Off: the socket takes "
    "the bone's place and rotation, and not its scale.";

constexpr const char* kPositionOffsetTooltip =
    "The place of the socket from its bone, in the character's units (meters at scale 1). The held item's grip point.";
constexpr const char* kRotationOffsetTooltip =
    "The turn of the socket from its bone, in Euler angles (degrees, XYZ order), as the Transform's Local Rotation.";

constexpr const char* kBoneTooltip =
    "The bone this socket follows. A humanoid slot, such as Right Hand, finds the bone through the character's "
    "humanoid rig, so one prefab works on every humanoid character. A bone is a bone of this character's skeleton.";
constexpr const char* kPlayModeReason = "The game poses the character in play mode.";

// Writes one of the socket's offsets from the three axes of its row.
using OffsetSetter = void (*)(BoneSocket& socket, const Rendering::Vector3& axes);

void SetPositionOffset(BoneSocket& socket, const Rendering::Vector3& axes)
{
    socket.PositionOffset = Mathematics::Vector3(axes.x, axes.y, axes.z);
}

void SetRotationOffset(BoneSocket& socket, const Rendering::Vector3& degrees)
{
    socket.RotationOffset = Components::QuaternionFromEulerXYZDegrees(degrees.x, degrees.y, degrees.z);
}

Rendering::Vector3 EulerDegreesOf(const Mathematics::Quaternion& rotation)
{
    Rendering::Vector3 degrees;
    Components::EulerXYZDegreesFromQuaternion(rotation, degrees.x, degrees.y, degrees.z);
    return degrees;
}

// One offset as one row of the Editor's three-axis field, like the Transform's rows. A drag or a typed axis previews
// on every selected socket and commits as one undo step; Escape keeps each socket's value.
void AddOffsetRow(const InspectorContext& context, const char* label, const char* id, const char* tooltip,
                  const Rendering::Vector3& value, OffsetSetter set)
{
    const InspectorUI::Vector3RowParts<Vector3Field> parts =
        InspectorUI::AddVector3FieldRow(context.Parent, label, tooltip, id, value);
    if (!parts.Field)
        return;
    auto handlers = InspectorDrag::MakeComponentInteractiveHandlers<BoneSocket, Rendering::Vector3>(
        context.World, context.Entity, context.ChangeNotifications, context.Undo,
        std::string("Change Bone Socket ") + label,
        [set](BoneSocket& socket, const Rendering::Vector3& v) { set(socket, v); },
        InspectorDrag::GetAdditionalEntities(context), [context]() { return LiveInspectedWorld(context); });
    parts.Field->SetOnValueChanging([preview = std::move(handlers.Preview)](const Rendering::Vector3& v) { preview(v); });
    parts.Field->SetOnValueChanged([commit = std::move(handlers.Commit)](const Rendering::Vector3& v) { commit(v); });
    if (handlers.Cancel)
        parts.Field->SetOnCancel(std::move(handlers.Cancel));
}

BoneSocketState StateOf(const ECS::World& world, ECS::EntityHandle socket)
{
    const auto* status = world.GetComponent<BoneSocketStatus>(socket);
    return status ? status->State : BoneSocketState::Pending;
}

// Sets the bone of every selected socket to `choice`, as one undo step. False when the inspected world is gone.
bool PickBone(const InspectorContext& context, const BoneSocketBoneChoices::Choice& choice)
{
    ECS::World* world = LiveInspectedWorld(context);
    if (!world)
        return false;
    InspectorDrag::CommitComponentsWithUndo<BoneSocket>(
        world, context.Entity, InspectorDrag::GetAdditionalEntities(context), context.ChangeNotifications, context.Undo,
        "Change Bone Socket Bone", [&choice](BoneSocket& socket) { BoneSocketBoneChoices::Apply(choice, socket); });
    return true;
}

// Sets InheritBoneScale of every selected socket, as one undo step.
void SetInheritScale(const InspectorContext& context, bool inherit)
{
    ECS::World* world = LiveInspectedWorld(context);
    if (!world)
        return;
    InspectorDrag::CommitComponentsWithUndo<BoneSocket>(
        world, context.Entity, InspectorDrag::GetAdditionalEntities(context), context.ChangeNotifications, context.Undo,
        "Change Bone Socket Inherit Scale", [inherit](BoneSocket& socket) { socket.InheritBoneScale = inherit; });
}

// True when a selected socket's InheritBoneScale is not `inherit`.
bool SelectionDiffersFrom(const InspectorContext& context, bool inherit)
{
    for (ECS::EntityHandle entity : context.Entities)
    {
        const auto* socket = context.World->GetComponent<BoneSocket>(entity);
        if (socket && socket->InheritBoneScale != inherit)
            return true;
    }
    return false;
}

EditorUI::InspectorNotice::Kind NoticeKindOf(BoneSocketState state, const BoneSocketResolveSystem::StateText& text)
{
    if (state == BoneSocketState::Attached || text.IsWaiting)
        return EditorUI::InspectorNotice::Kind::Information;
    if (state == BoneSocketState::NoPose)
        return EditorUI::InspectorNotice::Kind::Error;
    return EditorUI::InspectorNotice::Kind::Warning;
}

// True for a socket that names a humanoid slot, and no bone, under a character whose skeleton has bones but no humanoid
// rig (a prop's node skeleton): its NoBone state then has the heading of its own cause.
bool AsksASlotOfNoRig(ECS::World& world, ECS::EntityHandle entity, BoneSocketState state)
{
    const auto* socket = world.GetComponent<BoneSocket>(entity);
    if (state != BoneSocketState::NoBone || !socket || socket->HumanBone == Animation::HumanBone::None ||
        !socket->BoneNameView().empty())
        return false;
    const BoneSocketBoneChoices choices = BoneSocketBoneChoices::Read(world, entity);
    return choices.Slots.empty() && !choices.Bones.empty();
}

// The heading of the socket's notice. The notice shows its glyph only in its heading, so every state has a title.
const char* NoticeTitleOf(BoneSocketState state, const BoneSocketResolveSystem::StateText& text)
{
    using ModelProblem = BoneSocketResolveSystem::ModelProblem;
    if (text.IsWaiting)
        return "Loading";
    if (text.Problem == ModelProblem::FailedToLoad)
        return "Model failed to load";
    if (text.Problem == ModelProblem::NotInProject)
        return "Model not in project";
    switch (state)
    {
    case BoneSocketState::Attached:
        return "Attached";
    case BoneSocketState::NoCharacter:
        return "No character";
    case BoneSocketState::NoBone:
        return "No bone";
    case BoneSocketState::NoPose:
        return "No pose";
    case BoneSocketState::Pending:
        break;
    }
    return "";
}

// A socket that follows its bone writes the Transform of its entity; the Transform section shows this over read-only
// rows.
std::string SocketTransformNotice(ECS::World& world, ECS::EntityHandle entity)
{
    if (StateOf(world, entity) != BoneSocketState::Attached)
        return {};
    return "The bone socket places this entity on its bone each frame. To move the socket, edit Position Offset and "
           "Rotation Offset in the Bone Socket section. To move a held item, edit the Transform of the item.";
}

void BuildBoneSocketInspector(const InspectorContext& context)
{
    if (context.Parent && context.World && context.Entity.IsValid() && context.World->GetComponent<BoneSocket>(context.Entity))
        InspectorUI::AddControl(context.Parent, std::make_unique<BoneSocketInspector>(context));
}

} // namespace

void BoneSocketInspector::Register()
{
    InspectorRegistry::Get().RegisterComponentInspector<BoneSocket>(&BuildBoneSocketInspector);

    EditorComponentTraits traits;
    traits.DisplayName = "Bone Socket";
    traits.InspectorCategory = "Animation";
    traits.InspectorTooltip = "Makes this entity follow a bone of the animated character above it. Put a held item, "
                              "such as a sword, under this entity.";
    traits.TransformDrivenNotice = &SocketTransformNotice;
    EditorComponentTraitsRegistry::Get().Register(ECS::GetComponentTypeId<BoneSocket>(), std::move(traits));

    // The socket's state shows as the socket's notice, not as a section of its own.
    EditorComponentTraits status;
    status.HideInInspector = true;
    EditorComponentTraitsRegistry::Get().Register(ECS::GetComponentTypeId<BoneSocketStatus>(), std::move(status));
}

BoneSocketInspector::BoneSocketInspector(const InspectorContext& context)
    : m_Context(context)
{
    AddClass("bone-socket-inspector");
    m_Context.Parent = this;
    m_BuiltState = StateOf(*context.World, context.Entity);
    m_BuiltInPlayMode = IsInPlayMode(context);
    AddBoneRow(*context.World->GetComponent<BoneSocket>(context.Entity));
    AddStatusNotice();
    AddOffsetRows(*context.World->GetComponent<BoneSocket>(context.Entity));
    AddInheritScaleRow(*context.World->GetComponent<BoneSocket>(context.Entity));
    AddAuthoringPose();
    AddRefresh();
}

void BoneSocketInspector::AddBoneRow(const BoneSocket& socket)
{
    auto field = std::make_unique<BoneSocketBoneField>(
        *m_Context.World, m_Context.Entity, [this](const BoneSocketBoneChoices::Choice& choice) {
            if (PickBone(m_Context, choice))
                ShowPick();
        });
    field->SetValue(socket);
    field->SetId("bone-socket-bone");
    m_Field = field.get();
    InspectorUI::AddFieldRow(this, "Bone", std::move(field), kBoneTooltip);
}

void BoneSocketInspector::AddOffsetRows(const BoneSocket& socket)
{
    const Mathematics::Vector3& position = socket.PositionOffset;
    AddOffsetRow(m_Context, "Position Offset", "bone-socket-position-offset", kPositionOffsetTooltip,
                 Rendering::Vector3(position.x, position.y, position.z), &SetPositionOffset);
    AddOffsetRow(m_Context, "Rotation Offset", "bone-socket-rotation-offset", kRotationOffsetTooltip,
                 EulerDegreesOf(socket.RotationOffset), &SetRotationOffset);
}

// The label is "Inherit Scale": the field's own name, "Inherit Bone Scale", is wider than the label column at the
// Inspector's default width.
void BoneSocketInspector::AddInheritScaleRow(const BoneSocket& socket)
{
    Toggle* toggle = InspectorDrag::AddToggleRow(
        this, "Inherit Scale", socket.InheritBoneScale,
        [context = m_Context](bool inherit) { SetInheritScale(context, inherit); }, kInheritScaleTooltip);
    toggle->SetId("bone-socket-inherit-scale");
    if (SelectionDiffersFrom(m_Context, socket.InheritBoneScale))
        toggle->SetMixed();
    // For one selected socket, the row follows a change from outside the Inspector (RefreshFromWorld).
    if (InspectorDrag::GetAdditionalEntities(m_Context).empty())
        m_InheritScale = toggle;
    BindFieldRow(m_Context, ECS::GetComponentTypeId<BoneSocket>(), InspectorUI::RowOfControl(toggle),
                 "InheritBoneScale");
}

// The socket's state and, for a state that needs a fix, the fix. A NoBone socket with a close bone name offers that
// name as a one-click fix.
void BoneSocketInspector::AddStatusNotice()
{
    const BoneSocketResolveSystem::StateText text =
        BoneSocketResolveSystem::DescribeState(*m_Context.World, m_Context.Entity, m_BuiltState);
    if (text.Notice.empty())
        return;
    EditorUI::InspectorNotice* notice = InspectorUI::AddNotice(this, text.Notice, NoticeKindOf(m_BuiltState, text));
    if (!notice)
        return;
    notice->SetId("bone-socket-status");
    m_Notice = notice;
    notice->SetTitle(NoticeTitleOf(m_BuiltState, text));
    if (AsksASlotOfNoRig(*m_Context.World, m_Context.Entity, m_BuiltState))
        notice->SetTitle("No humanoid rig");
    m_BuiltWaiting = text.IsWaiting;
    if (m_BuiltState == BoneSocketState::Attached)
        notice->SetGlyph(EditorUI::InspectorNotice::Glyph::Check);
    else if (text.IsWaiting)
        notice->SetGlyph(EditorUI::InspectorNotice::Glyph::Clock);
    if (m_BuiltState != BoneSocketState::NoBone || text.ClosestBoneKey.empty())
        return;
    const BoneSocketBoneChoices::Choice closest{Animation::HumanBone::None, text.ClosestBoneKey};
    notice->SetAction("Use '" + closest.BoneName + "'", "Make the socket follow the bone '" + closest.BoneName + "'.",
                      [this, closest]() {
                          if (PickBone(m_Context, closest))
                              ShowPick();
                      });
}

void BoneSocketInspector::ShowPick()
{
    ECS::World* world = LiveInspectedWorld(m_Context);
    const auto* socket = world ? world->GetComponent<BoneSocket>(m_Context.Entity) : nullptr;
    if (m_BuiltState != BoneSocketState::NoBone || !m_Notice || !m_Field || !socket)
    {
        if (m_Context.RequestInspectorRefresh)
            m_Context.RequestInspectorRefresh();
        return;
    }
    // The resolve pass has not seen the new bone yet. The notice keeps its place and its text, so no row moves under
    // the pointer; it reads as a wait, and its button takes no second click.
    m_Field->SetValue(*socket);
    m_Notice->SetKindName("information");
    m_Notice->SetTitle("Checking");
    m_Notice->SetGlyph(EditorUI::InspectorNotice::Glyph::Clock);
    m_Notice->SetActionEnabled(false);
    m_PickPending = true;
}

// The Preview Pose rows, for a socket that has a character.
void BoneSocketInspector::AddAuthoringPose()
{
    const BoneSocketPosePreview preview = BoneSocketPosePreview::ForSocket(*m_Context.World, m_Context.Entity);
    if (!preview.Root().IsValid())
        return;
    std::unique_ptr<BoneSocketAuthoringPose> pose = BoneSocketAuthoringPose::Create(
        preview, preview.Clips(*m_Context.World), [context = m_Context]() { return LiveInspectedWorld(context); });
    if (!pose)
        return;
    pose->SetId("bone-socket-pose");
    m_Pose = InspectorUI::AddControl(this, std::move(pose));
    if (m_Pose && IsInPlayMode(m_Context))
        m_Pose->Disable(kPlayModeReason);
}

void BoneSocketInspector::AddRefresh()
{
    if (m_Context.SimulationRefreshCallbacks)
        m_Context.SimulationRefreshCallbacks->push_back(
            [this]() { m_RebuildRequested = m_RebuildRequested || RefreshFromWorld(); });
}

bool BoneSocketInspector::RefreshFromWorld()
{
    ECS::World* world = LiveInspectedWorld(m_Context);
    if (!world)
        return false;
    // The start of play can leave the rows as they were built, so a change of the play state also rebuilds them.
    const bool stateChanged = StateOf(*world, m_Context.Entity) != m_BuiltState;
    // A model that stops loading can leave the state as it was: a failed load keeps NoPose.
    const bool waitEnded =
        m_BuiltWaiting && !BoneSocketResolveSystem::DescribeState(*world, m_Context.Entity, m_BuiltState).IsWaiting;
    // A pick from NoBone ends its wait when the pass changes the state, or keeps NoBone for a bone it does not find,
    // which then has a text again.
    const bool pickSeen =
        m_PickPending && !BoneSocketResolveSystem::DescribeState(*world, m_Context.Entity, m_BuiltState).Notice.empty();
    if ((stateChanged || waitEnded || pickSeen || IsInPlayMode(m_Context) != m_BuiltInPlayMode) &&
        m_Context.RequestInspectorRefresh)
    {
        m_Context.RequestInspectorRefresh();
        return true;
    }
    const auto* socket = world->GetComponent<BoneSocket>(m_Context.Entity);
    if (m_InheritScale && socket && InspectorDrag::GetDragState().draggingToggle != m_InheritScale)
        m_InheritScale->SetValueWithoutNotify(socket->InheritBoneScale);
    if (m_Pose)
        m_Pose->Refresh();
    return false;
}

} // namespace GameEngine::Editor
