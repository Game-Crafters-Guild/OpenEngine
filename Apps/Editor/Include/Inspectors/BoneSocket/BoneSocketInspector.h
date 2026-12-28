#pragma once

#include "Components/Animation/BoneSocket.h"
#include "InspectorRegistry.h"
#include "UI/UIElement.h"

namespace GameEngine
{
class Toggle;
}

namespace GameEngine::EditorUI
{
class InspectorNotice;
}

namespace GameEngine::Editor
{

class BoneSocketAuthoringPose;
class BoneSocketBoneField;

/// The BoneSocket inspector: the Bone field, the socket's state with its fix, the offset rows and the Preview Pose of
/// the character. The rows come from the socket's character, so they are built for each socket; the Bone field and
/// the Preview Pose are controls with layouts of their own.
class BoneSocketInspector final : public UIElement
{
  public:
    /// Registers the inspector and the Add Component title, category and tooltip of BoneSocket. The socket's status
    /// has no section of its own: the inspector shows it.
    static void Register();

    /// The rows of the socket of `context`. While the inspector shows, a change of the socket's state rebuilds it, and the
    /// Preview Pose follows the character.
    explicit BoneSocketInspector(const InspectorContext& context);

  private:
    void AddBoneRow(const Components::BoneSocket& socket);
    void AddStatusNotice();
    // Position Offset and Rotation Offset, each as one three-axis row; the rotation in degrees, as the Transform's.
    void AddOffsetRows(const Components::BoneSocket& socket);
    void AddInheritScaleRow(const Components::BoneSocket& socket);
    void AddAuthoringPose();
    void AddRefresh();
    // Shows a committed pick. A pick from NoBone keeps the notice in its place, inactive and titled as checking, until
    // the resolve pass has seen the new bone; a pick from any other state rebuilds the rows at once.
    void ShowPick();
    // Asks for a rebuild and returns true when the socket's state or the play state differs from the one that the
    // rows show, or when the model that the notice waits for stopped loading.
    bool RefreshFromWorld();

    // The inspector's context, with this control as the parent of the rows.
    InspectorContext m_Context;
    Components::BoneSocketState m_BuiltState = Components::BoneSocketState::Pending;
    // Whether the editor played or paused the game when the rows were built.
    bool m_BuiltInPlayMode = false;
    // Whether the notice said that the model of the character is still loading.
    bool m_BuiltWaiting = false;
    BoneSocketAuthoringPose* m_Pose = nullptr;
    BoneSocketBoneField* m_Field = nullptr;
    EditorUI::InspectorNotice* m_Notice = nullptr;
    // Null for a selection of more than one socket.
    Toggle* m_InheritScale = nullptr;
    // A pick from NoBone waits for the resolve pass to see the new bone.
    bool m_PickPending = false;
    bool m_RebuildRequested = false;
};

} // namespace GameEngine::Editor
