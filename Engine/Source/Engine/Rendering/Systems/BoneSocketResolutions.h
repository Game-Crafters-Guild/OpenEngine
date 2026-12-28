#pragma once

#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SwingChain.h"
#include "ECS/Entity.h"
#include "Mathematics/Matrix4x4.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine { namespace Engine::Renderer {

// What the resolve pass found for one BoneSocket. Skinned, runtime and bone are set only in the Attached state; runtime
// 0 means the socket sits at RestFrame. The holder, the skeleton and its write stamp are set in every state that finds
// the character's SkeletonRef.
struct BoneSocketResolution
{
    ECS::EntityHandle Socket;
    Components::BoneSocketState State = Components::BoneSocketState::Pending;
    // The entity in whose space the runtime's bone frames are: the skinned mesh on the runtime, else the instance root.
    ECS::EntityHandle Skinned;
    uint32 RuntimeId = 0;
    uint64 RuntimeGeneration = 0;
    // The entity whose SkeletonRef names the runtime. A holder destroyed on its own can leave the socket's chain and its
    // skinned entity alive, so the pass checks the holder itself.
    ECS::EntityHandle Holder;
    uint32 SkeletonId = 0;
    // SkeletonStore::GetSkeletonWriteStamp of SkeletonId at the resolve.
    uint64 SkeletonWriteStamp = 0;
    uint32 Bone = 0;
    // Attached with RuntimeId 0: the character's model has a skeleton and no runtime (a still model that draws no
    // skinned mesh), so the socket sits at this rest frame of its bone in mesh space, written once.
    Mathematics::Matrix4x4 RestFrame;
    // NoPose with no holder of the skeleton while the character's model loads: the pass resolves the socket again each
    // frame until the load ends, because a model that fails or loads with no skeleton writes no SkeletonRef.
    bool WaitsForModel = false;
    // Attached and adding its bone to the runtime's watch. False for a socket that the model factory made on a skinned
    // model while it carries nothing: it resolves, adds no bone, and keeps its last place.
    bool Watched = false;

    bool operator==(const BoneSocketResolution&) const = default;
};

// A mesh of a swing character other than its head: its runtime, an entity that holds it, and the space of its frames.
struct SwingOtherRuntime
{
    uint32 RuntimeId = 0;
    uint64 RuntimeGeneration = 0;
    ECS::EntityHandle Holder;
    ECS::EntityHandle Skinned;

    bool operator==(const SwingOtherRuntime&) const = default;
};

// What the resolve pass found for a SwingChain or a SwingShape. A bound chain runs from FirstBone down to LastBone; a
// bound shape sits on FirstBone, or in the space of the character when FirstBone is kNoSwingBone. A SharedJoint chain
// names in SharedBone the joint where its run meets the run of the chain SharedWith.
struct SwingResolution
{
    static constexpr uint32 kNoSwingBone = UINT32_MAX;

    ECS::EntityHandle Entity;
    Components::SwingBindState State = Components::SwingBindState::Pending;
    ECS::EntityHandle Skinned;
    uint32 RuntimeId = 0;
    uint64 RuntimeGeneration = 0;
    ECS::EntityHandle Holder;
    uint32 SkeletonId = 0;
    uint64 SkeletonWriteStamp = 0;
    uint32 FirstBone = kNoSwingBone;
    uint32 LastBone = kNoSwingBone;
    uint32 SideGroup = 0;
    uint32 SidePosition = 0;
    uint32 SharedBone = kNoSwingBone;
    ECS::EntityHandle SharedWith;
    // The other Skin runtimes of the same skeleton under the character's Animator, by runtime: the meshes that share
    // its pose.
    std::vector<SwingOtherRuntime> OtherRuntimes;

    bool operator==(const SwingResolution&) const = default;
};

// The resolutions of every enabled BoneSocket of one world. BoneSocketResolveSystem writes them before the animation
// producers; BoneSocketSystem reads them after the producers. The schedule orders the two, so no lock guards them.
// Internal to the engine's rendering systems: scripts and scenes read the state through BoneSocketStatus.
struct BoneSocketResolutions
{
    std::vector<BoneSocketResolution> Sockets;
    // Rises each time an entry of Sockets changes, and only then. A resolve that finds the same result raises nothing;
    // a reader that keeps the entities between a skinned entity and a socket's parent reads the Parent column itself.
    uint64 Version = 0;
    // The chains, bound ones first, in binding order: by runtime, side group, side position, first and last joint.
    std::vector<SwingResolution> Chains;
    // The shapes, bound ones first, by runtime and joint.
    std::vector<SwingResolution> Shapes;
    // Rises each time an entry of Chains or Shapes changes, and only then.
    uint64 SwingVersion = 0;
};

} } // namespace GameEngine::Engine::Renderer
