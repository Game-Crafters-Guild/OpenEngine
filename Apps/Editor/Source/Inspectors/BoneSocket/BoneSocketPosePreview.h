#pragma once

#include "AssetCore/GUID.h"
#include "ECS/Entity.h"
#include "Types/Types.h"

#include <string>
#include <vector>

namespace GameEngine::Editor
{

/// The authoring pose of a socket's character: the pose that the character shows while its scene is edited, so that a
/// socket is placed against a known pose. It is the bind pose, or a clip of the character held at a time. It drives
/// the character's AnimationPreviewManager preview, which the scene does not save.
class BoneSocketPosePreview
{
  public:
    /// A clip that the character can show.
    struct Clip
    {
        GUID Guid;
        std::string Name;
    };

    /// An authoring pose of no character: every call does nothing.
    BoneSocketPosePreview() = default;

    /// The authoring pose of the character of the socket on `socket`. Its root is the nearest entity with an Animator
    /// from the character's skinned entity up to the character's root, else that root; it is invalid when the socket
    /// has no character.
    static BoneSocketPosePreview ForSocket(ECS::World& world, ECS::EntityHandle socket);

    /// The entity whose preview poses the character; invalid when the socket has no character.
    ECS::EntityHandle Root() const { return m_Root; }

    /// The clips that the character can show: its Animator's clip, then the other clips of its model. Empty while
    /// the model loads.
    std::vector<Clip> Clips(ECS::World& world) const;

    /// The clip that the character shows now, or a null GUID for the bind pose.
    GUID ShownClip() const;
    /// The time of the shown clip in seconds, and the clip's length in seconds; 0 for the bind pose.
    float32 ShownTime(ECS::World& world) const;
    float32 ShownDuration() const;

    /// Shows the bind pose: the preview of the character stops.
    void ShowBindPose(ECS::World& world) const;
    /// Holds the character in `clip` at `seconds`. False when the clip does not resolve for the character.
    bool ShowClipAt(ECS::World& world, const GUID& clip, float32 seconds) const;
    /// Moves the held clip to `seconds`.
    void SetTime(ECS::World& world, float32 seconds) const;

  private:
    explicit BoneSocketPosePreview(ECS::EntityHandle root) : m_Root(root) {}

    ECS::EntityHandle m_Root;
};

} // namespace GameEngine::Editor
