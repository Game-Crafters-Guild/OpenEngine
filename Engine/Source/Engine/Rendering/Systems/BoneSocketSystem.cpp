#include "ECSModules/Rendering/Systems/BoneSocketSystem.h"
#include "BoneSocketResolutions.h"

#include "Animation/PoseToSkinMatrices.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Mathematics/MatrixOps.h"

#include <algorithm>

#include <glm/gtc/quaternion.hpp>

namespace GameEngine { namespace Engine::Renderer {

namespace
{

using Components::BoneSocket;
using Components::Parent;
using Components::Transform;
using Mathematics::Matrix4x4;

constexpr size_t kNoWatch = ~size_t{0};

// The index of `bone` in the runtime's watched bones (ascending), or kNoWatch.
size_t WatchIndexOf(const SkeletonRuntimeState& runtime, uint32 bone)
{
    const auto it = std::lower_bound(runtime.WatchedBones.begin(), runtime.WatchedBones.end(), bone,
                                     [](const WatchedBone& watched, uint32 value) { return watched.Bone < value; });
    if (it == runtime.WatchedBones.end() || it->Bone != bone)
        return kNoWatch;
    const size_t index = static_cast<size_t>(it - runtime.WatchedBones.begin());
    return index < runtime.WatchedBoneInMesh.size() ? index : kNoWatch;
}

// The frame of the skinned entity in the space of the socket's parent: the identity when the skinned entity is the
// parent, else the two world poses that the locals compose to now (ComputeWorldPose), taken relative to each other.
Matrix4x4 SkinnedInParentSpace(ECS::World& world, ECS::EntityHandle socket, ECS::EntityHandle skinned)
{
    const Parent* parent = world.GetComponent<Parent>(socket);
    if (!parent || parent->Entity == skinned)
        return Matrix4x4::Identity();
    const Components::WorldTransform parentWorld = Components::ComputeWorldPose(world, parent->Entity);
    const Components::WorldTransform skinnedWorld = Components::ComputeWorldPose(world, skinned);
    // The offset subtracts in double and then rounds to float, as ReparentKeepingWorldPose does.
    const Mathematics::Vector3 offset = skinnedWorld.GetPosition() - parentWorld.GetPosition();
    return Mathematics::Inverse(parentWorld.ToMatrix4x4(Mathematics::Vector3{})) * skinnedWorld.ToMatrix4x4(offset);
}

// The entities whose locals give SkinnedInParentSpace: the paths from `parent` and from `skinned` up to their nearest
// common ancestor, that ancestor left out. Nothing when `parent` is `skinned`.
void AppendLocalsBetween(ECS::World& world,
                         ECS::EntityHandle parent,
                         ECS::EntityHandle skinned,
                         std::vector<ECS::EntityHandle>& skinnedAncestors,
                         std::vector<ECS::EntityHandle>& out)
{
    skinnedAncestors.clear();
    for (ECS::EntityHandle current = skinned;
         current.IsValid() && skinnedAncestors.size() < Components::kMaxHierarchyDepth;)
    {
        skinnedAncestors.push_back(current);
        const Parent* above = world.GetComponent<Parent>(current);
        current = above ? above->Entity : ECS::EntityHandle{};
    }
    ECS::EntityHandle current = parent;
    for (size_t depth = 0; current.IsValid() && depth < Components::kMaxHierarchyDepth; ++depth)
    {
        const auto common = std::find(skinnedAncestors.begin(), skinnedAncestors.end(), current);
        if (common != skinnedAncestors.end())
        {
            out.insert(out.end(), skinnedAncestors.begin(), common);
            return;
        }
        out.push_back(current);
        const Parent* above = world.GetComponent<Parent>(current);
        current = above ? above->Entity : ECS::EntityHandle{};
    }
    out.insert(out.end(), skinnedAncestors.begin(), skinnedAncestors.end());
}

// The number of Parent steps from `entity` up to its hierarchy root.
uint32 DepthOf(const ECS::World& world, ECS::EntityHandle entity)
{
    uint32 depth = 0;
    for (const Parent* parent = world.GetComponent<Parent>(entity);
         parent && parent->Entity.IsValid() && depth < Components::kMaxHierarchyDepth;
         parent = world.GetComponent<Parent>(parent->Entity))
        ++depth;
    return depth;
}

// The socket's offsets as a matrix: the translation and the rotation, with no scale.
Matrix4x4 OffsetMatrix(const BoneSocket& socket)
{
    const glm::mat3 rotation = glm::mat3_cast(socket.RotationOffset.GetGLM());
    return Matrix4x4::FromBasis(Mathematics::Matrix3x3(rotation), socket.PositionOffset);
}

} // namespace

BoneSocketSystem::BoneSocketSystem(std::shared_ptr<const BoneSocketResolutions> resolutions)
    : m_Resolutions(std::move(resolutions))
{
}

BoneSocketSystem::~BoneSocketSystem() = default;

void BoneSocketSystem::RebuildPlacements(ECS::World& world, uint64 parentVersion, bool everyChainMoved)
{
    m_PreviousPlacements.swap(m_Placements);
    m_PreviousLocals.swap(m_LocalsBetween);
    m_PreviousIndex.clear();
    for (size_t i = 0; i < m_PreviousPlacements.size(); ++i)
        m_PreviousIndex.emplace(m_PreviousPlacements[i].Socket, static_cast<uint32>(i));
    m_Placements.clear();
    m_LocalsBetween.clear();
    for (const BoneSocketResolution& resolution : m_Resolutions->Sockets)
    {
        // A socket that watches no bone keeps its last place.
        if (resolution.State != Components::BoneSocketState::Attached || !resolution.Watched)
            continue;
        const auto previous = m_PreviousIndex.find(resolution.Socket);
        if (previous != m_PreviousIndex.end())
        {
            const Placement& kept = m_PreviousPlacements[previous->second];
            const bool sameResolution = kept.Skinned == resolution.Skinned && kept.RuntimeId == resolution.RuntimeId &&
                                        kept.RuntimeGeneration == resolution.RuntimeGeneration &&
                                        kept.Bone == resolution.Bone &&
                                        kept.SkeletonWriteStamp == resolution.SkeletonWriteStamp &&
                                        Mathematics::SameBits(kept.RestFrame, resolution.RestFrame);
            if (sameResolution && !everyChainMoved && !ChainMovedSince(world, kept, parentVersion))
            {
                // The placement keeps its last write and copies its run from the last rebuild.
                Placement copied = kept;
                copied.LocalsFirst = static_cast<uint32>(m_LocalsBetween.size());
                m_LocalsBetween.insert(m_LocalsBetween.end(), m_PreviousLocals.begin() + kept.LocalsFirst,
                                       m_PreviousLocals.begin() + kept.LocalsFirst + kept.LocalsCount);
                m_Placements.push_back(copied);
                continue;
            }
        }
        // A new placement has no write yet, so the next pass writes it.
        Placement placement;
        placement.Socket = resolution.Socket;
        placement.Skinned = resolution.Skinned;
        placement.RuntimeId = resolution.RuntimeId;
        placement.RuntimeGeneration = resolution.RuntimeGeneration;
        placement.Bone = resolution.Bone;
        placement.SkeletonWriteStamp = resolution.SkeletonWriteStamp;
        placement.RestFrame = resolution.RestFrame;
        placement.LocalsFirst = static_cast<uint32>(m_LocalsBetween.size());
        if (const Parent* parent = world.GetComponent<Parent>(resolution.Socket))
            AppendLocalsBetween(world, parent->Entity, resolution.Skinned, m_SkinnedAncestors, m_LocalsBetween);
        placement.LocalsCount = static_cast<uint32>(m_LocalsBetween.size()) - placement.LocalsFirst;
        placement.Depth = DepthOf(world, resolution.Socket);
        m_Placements.push_back(placement);
    }
    // A socket under another socket composes its parent's local of this frame, so parents are written first.
    std::stable_sort(m_Placements.begin(), m_Placements.end(),
                     [](const Placement& left, const Placement& right) { return left.Depth < right.Depth; });
    m_SeenVersion = m_Resolutions->Version;
}

bool BoneSocketSystem::ChainMovedSince(const ECS::World& world, const Placement& placement, uint64 version) const
{
    constexpr ECS::ComponentTypeId kParentType = ECS::GetComponentTypeId<Parent>();
    if (world.GetEntityColumnVersion(placement.Socket, kParentType) > version)
        return true;
    for (uint32 i = 0; i < placement.LocalsCount; ++i)
    {
        if (world.GetEntityColumnVersion(m_PreviousLocals[placement.LocalsFirst + i], kParentType) > version)
            return true;
    }
    return false;
}

bool BoneSocketSystem::LocalsMovedSince(const ECS::World& world, const Placement& placement, uint64 version) const
{
    constexpr ECS::ComponentTypeId kTransformType = ECS::GetComponentTypeId<Transform>();
    for (uint32 i = 0; i < placement.LocalsCount; ++i)
    {
        if (world.GetEntityColumnVersion(m_LocalsBetween[placement.LocalsFirst + i], kTransformType) > version)
            return true;
    }
    return false;
}

void BoneSocketSystem::WritePlacement(ECS::World& world, Placement& placement, const Matrix4x4& boneInMesh)
{
    placement.BoneInMesh = boneInMesh;
    placement.Written = true;
    const auto* socket = world.GetComponent<BoneSocket>(placement.Socket);
    const auto* current = world.GetComponent<Transform>(placement.Socket);
    if (!socket || !current)
        return;
    const Matrix4x4 local = SkinnedInParentSpace(world, placement.Socket, placement.Skinned) *
                            Animation::SocketFrame(boneInMesh, socket->InheritBoneScale) * OffsetMatrix(*socket);
    const Transform next = Transform::FromMatrix4x4(local);
    // The same bits take no write access, so a full resolve stamps only the sockets that moved.
    if (Mathematics::SameBits(*current, next))
        return;
    *world.GetComponentForWrite<Transform>(placement.Socket) = next;
}

void BoneSocketSystem::Update(ECS::World& world, float32 /*deltaTime*/)
{
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    // A reparent between a skinned entity and a socket's parent leaves the resolution equal and moves the socket.
    const bool everyChainMoved = !m_GateValid;
    const bool parentsChanged =
        everyChainMoved ||
        (!m_Placements.empty() &&
         world.Query<ECS::Read<Parent>>().IncludeDisabled().ColumnChangedSince<Parent>(m_ParentGate));
    if (m_SeenVersion != m_Resolutions->Version || parentsChanged)
        RebuildPlacements(world, m_ParentGate.LastRunVersion, everyChainMoved);
    m_ParentGate.LastRunVersion = entryVersion;
    // An offset edit writes the BoneSocket column; the gate reads it once per frame, not once per socket.
    bool offsetsChanged = everyChainMoved;
    if (!offsetsChanged && !m_Placements.empty())
        offsetsChanged = world.Query<ECS::Read<BoneSocket>>().ColumnChangedSince<BoneSocket>(m_SocketGate);
    const uint64 localsGateVersion = m_SocketGate.LastRunVersion;
    m_SocketGate.LastRunVersion = entryVersion;
    m_GateValid = true;

    const bool writeAll = offsetsChanged;
    auto& store = SkeletonStore::Instance();
    for (Placement& placement : m_Placements)
    {
        // A socket on a model with no runtime sits at its rest frame: one write, and again when its chain moves.
        if (placement.RuntimeId == 0)
        {
            if (!placement.Written || writeAll || LocalsMovedSince(world, placement, localsGateVersion))
                WritePlacement(world, placement, placement.RestFrame);
            continue;
        }
        const SkeletonRuntimeState* runtime = store.GetRuntime(placement.RuntimeId);
        if (!runtime || store.GetRuntimeGeneration(placement.RuntimeId) != placement.RuntimeGeneration)
            continue;
        // A move of an entity between the skinned entity and the socket's parent moves the socket under a still bone.
        const bool writeThis = writeAll || LocalsMovedSince(world, placement, localsGateVersion);
        // No producer copied this runtime since the last write: nothing to read and nothing to write.
        if (!writeThis && placement.Written && runtime->WatchedFrame == placement.WatchedFrame)
            continue;
        placement.WatchedFrame = runtime->WatchedFrame;
        const size_t watch = WatchIndexOf(*runtime, placement.Bone);
        if (watch == kNoWatch)
            continue;
        const Matrix4x4& boneInMesh = runtime->WatchedBoneInMesh[watch];
        // A paused clip copies the same pose again: the same bits write nothing.
        if (!writeThis && placement.Written && Mathematics::SameBits(boneInMesh, placement.BoneInMesh))
            continue;
        WritePlacement(world, placement, boneInMesh);
    }
}

} } // namespace GameEngine::Engine::Renderer
