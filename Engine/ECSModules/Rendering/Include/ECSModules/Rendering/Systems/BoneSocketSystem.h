#pragma once

#include "ECS/ChangeFilter.h"
#include "ECS/Entity.h"
#include "ECS/Systems.h"
#include "Mathematics/Matrix4x4.h"
#include "Types/Types.h"

#include <memory>
#include <vector>

namespace GameEngine { namespace Engine::Renderer {

struct BoneSocketResolutions;

/// Writes the local Transform of each attached BoneSocket that watches its bone, from this frame's drawn frame of the
/// bone and the socket's offsets, after the animation producers and before the transform hierarchy. It writes a
/// socket only when an input of the write changed, so a still model writes nothing.
class BoneSocketSystem : public ECS::ISystem
{
public:
    /// `resolutions` is the table that BoneSocketResolveSystem fills.
    explicit BoneSocketSystem(std::shared_ptr<const BoneSocketResolutions> resolutions);
    ~BoneSocketSystem() override;
    const char* GetName() const override { return "BoneSocket"; }
    void Update(ECS::World& world, float32 deltaTime) override;

private:
    // The last write of one watched attached socket. The placements are in ascending depth.
    struct Placement
    {
        ECS::EntityHandle Socket;
        ECS::EntityHandle Skinned;
        uint32 RuntimeId = 0;
        uint64 RuntimeGeneration = 0;
        uint32 Bone = 0;
        // The skeleton write stamp of the resolution: a reload in place gives the bone a new bind frame.
        uint64 SkeletonWriteStamp = 0;
        uint64 WatchedFrame = 0;
        Mathematics::Matrix4x4 BoneInMesh;
        // The resolution's rest frame: RuntimeId 0 writes it once.
        Mathematics::Matrix4x4 RestFrame;
        // The run of m_LocalsBetween that holds the entities between the skinned entity and the socket's parent.
        uint32 LocalsFirst = 0;
        uint32 LocalsCount = 0;
        // The Parent steps from the socket to its hierarchy root: the placements are written in ascending depth.
        uint32 Depth = 0;
        bool Written = false;
    };

    // Builds the placement of each attached resolution again only when its resolution changed or its chain of locals
    // moved; every other placement keeps its run and its last write. `parentVersion` is the version of the last pass: a
    // Parent write after it moves a chain. `everyChainMoved` treats every chain as moved.
    void RebuildPlacements(ECS::World& world, uint64 parentVersion, bool everyChainMoved);
    // True when the Parent column of the socket or of an entity of its run was written after `version`.
    bool ChainMovedSince(const ECS::World& world, const Placement& placement, uint64 version) const;
    // True when the Transform column of an entity of the placement's run was written after `version`.
    bool LocalsMovedSince(const ECS::World& world, const Placement& placement, uint64 version) const;
    void WritePlacement(ECS::World& world, Placement& placement, const Mathematics::Matrix4x4& boneInMesh);

    std::shared_ptr<const BoneSocketResolutions> m_Resolutions;
    uint64 m_SeenVersion = 0;
    bool m_GateValid = false;
    ECS::ChangeGate m_SocketGate;
    ECS::ChangeGate m_ParentGate;
    std::vector<Placement> m_Placements;
    std::vector<ECS::EntityHandle> m_LocalsBetween;
    // The placements and runs of the last rebuild, and the index of each socket's placement among them.
    std::vector<Placement> m_PreviousPlacements;
    std::vector<ECS::EntityHandle> m_PreviousLocals;
    FastHashMap<ECS::EntityHandle, uint32, ECS::EntityHandleHash> m_PreviousIndex;
    std::vector<ECS::EntityHandle> m_SkinnedAncestors;
};

} } // namespace GameEngine::Engine::Renderer
