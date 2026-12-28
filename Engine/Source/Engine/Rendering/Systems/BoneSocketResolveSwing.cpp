#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"
#include "BoneSocketCharacters.h"
#include "BoneSocketResolutions.h"

#include "Animation/HumanBone.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Animation/SwingChain.h"
#include "Components/Animation/SwingShape.h"
#include "Components/Hierarchy.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Engine/Rendering/TimelinePlayback.h"
#include "Logger/Logger.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace GameEngine { namespace Engine::Renderer {

namespace
{

using Components::Animator;
using Components::BoneSocket;
using Components::BoneSocketState;
using Components::Parent;
using Components::SkeletonRef;
using Components::SwingBindState;
using Components::SwingChain;
using Components::SwingChainStatus;
using Components::SwingShape;
using Components::SwingShapeStatus;

using BoneSocketCharacters::FindPosedSkeleton;
using BoneSocketCharacters::kNoBone;
using BoneSocketCharacters::NamedModel;
using BoneSocketCharacters::NameOf;
using BoneSocketCharacters::PosedSkeleton;
using BoneSocketCharacters::ResolveNamedBone;
using BoneSocketCharacters::SlotModelGuid;
using BoneSocketCharacters::SpaceOfCharacter;

// The Animator whose character holds `entity`: the nearest one at or above it that PlaysGraph, else the highest one,
// as LeaveOutOtherCharacters leaves only such an Animator out of a subtree. A BoneSocket ends the walk, because a pose
// subtree leaves out each socket's subtree. None when no Animator poses `entity`.
ECS::EntityHandle CharacterAnimatorOf(ECS::World& world, ECS::EntityHandle entity)
{
    ECS::EntityHandle highest;
    ECS::EntityHandle current = entity;
    for (size_t depth = 0; depth < Components::kMaxHierarchyDepth && current.IsValid() && world.IsValid(current);
         ++depth)
    {
        if (const Animator* animator = world.GetComponent<Animator>(current))
        {
            if (PlaysGraph(animator))
                return current;
            highest = current;
        }
        if (world.GetComponent<BoneSocket>(current))
            break;
        const Parent* parent = world.GetComponent<Parent>(current);
        current = parent ? parent->Entity : ECS::EntityHandle{};
    }
    return highest;
}

// The last joint of the run down from `first` while a joint has exactly one child.
uint32 LastOfSingleChildRun(const SkeletonData& skeleton, uint32 first)
{
    uint32 last = first;
    for (uint32 depth = 0; depth < skeleton.BoneCount; ++depth)
    {
        uint32 child = kNoBone;
        uint32 children = 0;
        for (uint32 bone = 0; bone < skeleton.BoneCount; ++bone)
        {
            if (skeleton.Parent[bone] == static_cast<int32>(last))
            {
                child = bone;
                ++children;
            }
        }
        if (children != 1)
            return last;
        last = child;
    }
    return last;
}

// True when `bone` is `first` or a joint below it.
bool IsAtOrBelow(const SkeletonData& skeleton, uint32 bone, uint32 first)
{
    int32 current = static_cast<int32>(bone);
    for (uint32 depth = 0; depth <= skeleton.BoneCount && current >= 0; ++depth)
    {
        if (current == static_cast<int32>(first))
            return true;
        current = skeleton.Parent[static_cast<size_t>(current)];
    }
    return false;
}

// Appends the joints of the run from `last` up to `first`.
void AppendRunBones(const SkeletonData& skeleton, uint32 first, uint32 last, std::vector<uint32>& out)
{
    int32 current = static_cast<int32>(last);
    for (uint32 depth = 0; depth <= skeleton.BoneCount && current >= 0; ++depth)
    {
        out.push_back(static_cast<uint32>(current));
        if (current == static_cast<int32>(first))
            return;
        current = skeleton.Parent[static_cast<size_t>(current)];
    }
}

SwingBindState SwingStateOf(BoneSocketState missing)
{
    switch (missing)
    {
    case BoneSocketState::Pending:
        return SwingBindState::Pending;
    case BoneSocketState::NoCharacter:
        return SwingBindState::NoCharacter;
    case BoneSocketState::NoPose:
        return SwingBindState::NoPose;
    default:
        return SwingBindState::NoBone;
    }
}

// The joint where the runs of two chains on one skeleton meet, or kNoSwingBone when they share none. Two runs share a
// joint when the first joint of one is on the run of the other.
uint32 SharedJointOf(const SkeletonData& skeleton, const SwingResolution& left, const SwingResolution& right)
{
    if (IsAtOrBelow(skeleton, right.FirstBone, left.FirstBone) && IsAtOrBelow(skeleton, left.LastBone, right.FirstBone))
        return right.FirstBone;
    if (IsAtOrBelow(skeleton, left.FirstBone, right.FirstBone) && IsAtOrBelow(skeleton, right.LastBone, left.FirstBone))
        return left.FirstBone;
    return SwingResolution::kNoSwingBone;
}

// Records on each bound chain the first other bound chain of its runtime whose run shares a joint with its run. The
// chains are in binding order, so the bound chains of one runtime are next to each other.
void FindSharedJoints(std::vector<SwingResolution>& chains)
{
    const auto& store = SkeletonStore::Instance();
    for (size_t i = 0; i < chains.size() && chains[i].State == SwingBindState::Bound; ++i)
    {
        const SkeletonData* skeleton = store.Get(chains[i].SkeletonId);
        for (size_t j = i + 1; j < chains.size() && chains[j].State == SwingBindState::Bound &&
                               chains[j].RuntimeId == chains[i].RuntimeId;
             ++j)
        {
            const uint32 shared = skeleton ? SharedJointOf(*skeleton, chains[i], chains[j]) : SwingResolution::kNoSwingBone;
            if (shared == SwingResolution::kNoSwingBone)
                continue;
            for (SwingResolution* chain : {&chains[i], &chains[j]})
            {
                if (chain->SharedBone != SwingResolution::kNoSwingBone)
                    continue;
                chain->SharedBone = shared;
                chain->SharedWith = chain == &chains[i] ? chains[j].Entity : chains[i].Entity;
            }
        }
    }
}

// Pending, NoBone and NoPose retry each frame: a rig, a joint name or a pose can arrive in any frame.
bool SwingNeedsRetry(SwingBindState state)
{
    return state == SwingBindState::Pending || state == SwingBindState::NoBone || state == SwingBindState::NoPose;
}

// Binding order: bound first, then by runtime, side group, side position, first and last joint; never by entity.
bool SwingChainBindsFirst(const SwingResolution& left, const SwingResolution& right)
{
    const auto key = [](const SwingResolution& chain) {
        return std::tuple(chain.State != SwingBindState::Bound, chain.RuntimeId, chain.SideGroup, chain.SidePosition,
                          chain.FirstBone, chain.LastBone);
    };
    return key(left) < key(right);
}

bool SwingShapeBindsFirst(const SwingResolution& left, const SwingResolution& right)
{
    return std::tuple(left.State != SwingBindState::Bound, left.RuntimeId, left.FirstBone) <
           std::tuple(right.State != SwingBindState::Bound, right.RuntimeId, right.FirstBone);
}

// A request to watch `bone` of the runtime of a bound chain or shape, in the form of an attached socket.
BoneSocketResolution SwingWatchRequest(const SwingResolution& from, uint32 bone)
{
    BoneSocketResolution request;
    request.Socket = from.Entity;
    request.State = BoneSocketState::Attached;
    request.Skinned = from.Skinned;
    request.RuntimeId = from.RuntimeId;
    request.RuntimeGeneration = from.RuntimeGeneration;
    request.Holder = from.Holder;
    request.SkeletonId = from.SkeletonId;
    request.SkeletonWriteStamp = from.SkeletonWriteStamp;
    request.Bone = bone;
    request.Watched = true;
    return request;
}

// Writes the state of a chain or a shape when it changed. True when it changed.
template <typename Status>
bool WriteSwingState(ECS::World& world, const SwingResolution& resolution)
{
    const auto* status = world.IsValid(resolution.Entity) ? world.GetComponent<Status>(resolution.Entity) : nullptr;
    if (!status || status->State == resolution.State)
        return false;
    world.GetComponentForWrite<Status>(resolution.Entity)->State = resolution.State;
    return true;
}

// The joint that a slot and a key name, for a log line.
std::string NamedJoint(Animation::HumanBone slot, std::string_view key)
{
    if (!key.empty())
        return "no joint '" + std::string(key) + "'";
    if (slot != Animation::HumanBone::None)
        return "no joint for the humanoid slot " + IdentifierToWords(Animation::HumanBoneToString(slot));
    return "no joint, because none is named";
}

} // namespace

bool BoneSocketResolveSystem::ResolveSwing(ECS::World& world)
{
    // A world with no chain now and at the last update pays this one count: its shapes swing nothing.
    const size_t chainCount = world.Query<ECS::Read<SwingChain>>().Count();
    if (chainCount == 0 && m_ChainCount == 0)
        return false;
    if (!SwingNeedsResolve(world, chainCount))
        return false;
    ++m_SwingResolveCount;
    std::vector<SwingResolution>& chains = m_Resolutions->Chains;
    std::vector<SwingResolution>& shapes = m_Resolutions->Shapes;
    m_PreviousChains.swap(chains);
    m_PreviousShapes.swap(shapes);
    chains.clear();
    shapes.clear();
    world.Query<ECS::Read<SwingChain>>().Each([this, &world](ECS::EntityHandle chain, const SwingChain&) {
        m_Resolutions->Chains.push_back(ResolveChain(world, chain));
    });
    world.Query<ECS::Read<SwingShape>>().Each([this, &world](ECS::EntityHandle shape, const SwingShape&) {
        m_Resolutions->Shapes.push_back(ResolveShape(world, shape));
    });
    std::sort(chains.begin(), chains.end(), SwingChainBindsFirst);
    // Two bound chains of one runtime whose runs share a joint, or at one side place: neither binds. Both tests read the
    // states that the resolve found, so no order of the chains decides; a shared joint is the state that wins.
    FindSharedJoints(chains);
    for (size_t i = 1; i < chains.size(); ++i)
    {
        SwingResolution& before = chains[i - 1];
        SwingResolution& chain = chains[i];
        if (chain.SideGroup == 0 || chain.RuntimeId != before.RuntimeId || chain.SideGroup != before.SideGroup ||
            chain.SidePosition != before.SidePosition)
            continue;
        if ((before.State == SwingBindState::Bound || before.State == SwingBindState::SharedPlace) &&
            chain.State == SwingBindState::Bound)
        {
            before.State = SwingBindState::SharedPlace;
            chain.State = SwingBindState::SharedPlace;
        }
    }
    for (SwingResolution& chain : chains)
    {
        if (chain.SharedBone != SwingResolution::kNoSwingBone)
            chain.State = SwingBindState::SharedJoint;
    }
    std::sort(chains.begin(), chains.end(), SwingChainBindsFirst);
    std::sort(shapes.begin(), shapes.end(), SwingShapeBindsFirst);
    const bool changed = chains != m_PreviousChains || shapes != m_PreviousShapes;
    if (changed)
        ++m_Resolutions->SwingVersion;
    return changed;
}

bool BoneSocketResolveSystem::SwingNeedsResolve(ECS::World& world, size_t chainCount)
{
    const uint64 entryVersion = world.GetGlobalSystemVersion();
    const size_t shapeCount = world.Query<ECS::Read<SwingShape>>().Count();
    bool resolve = !m_SwingGatesValid || chainCount != m_ChainCount || shapeCount != m_ShapeCount;
    // A row that moves stamps each of its columns, so a chain or a shape that gains or loses a component shows here.
    resolve = resolve || world.Query<ECS::Read<SwingChain>>().ColumnChangedSince<SwingChain>(m_ChainGate) ||
              world.Query<ECS::Read<SwingShape>>().ColumnChangedSince<SwingShape>(m_ShapeGate) ||
              world.Query<ECS::Read<Parent>>().IncludeDisabled().ColumnChangedSince<Parent>(m_SwingParentGate) ||
              world.Query<ECS::Read<SkeletonRef>>().IncludeDisabled().ColumnChangedSince<SkeletonRef>(
                  m_SwingSkeletonRefGate) ||
              m_WindowsMovedAnEntity || AnySwingResolutionIsStale(world);
    m_ChainGate.LastRunVersion = entryVersion;
    m_ShapeGate.LastRunVersion = entryVersion;
    m_SwingParentGate.LastRunVersion = entryVersion;
    m_SwingSkeletonRefGate.LastRunVersion = entryVersion;
    m_SwingGatesValid = true;
    m_ChainCount = chainCount;
    m_ShapeCount = shapeCount;
    return resolve;
}

// A chain or a shape that waits retries. One that found a character resolves again when the character is gone, takes
// another runtime, or its skeleton is written again: a written skeleton can bind a chain that shared a joint.
bool BoneSocketResolveSystem::AnySwingResolutionIsStale(const ECS::World& world) const
{
    const auto& store = SkeletonStore::Instance();
    const auto isStale = [&world, &store](const SwingResolution& resolution) {
        if (SwingNeedsRetry(resolution.State))
            return true;
        if (!resolution.Holder.IsValid())
            return false;
        const auto* skeletonRef = world.IsValid(resolution.Holder) ? world.GetComponent<SkeletonRef>(resolution.Holder)
                                                                   : nullptr;
        // A mesh whose runtime slot holds another runtime would lose its watch, and a producer would pose it on the GPU.
        const bool otherIsStale = std::any_of(
            resolution.OtherRuntimes.begin(), resolution.OtherRuntimes.end(), [&store](const SwingOtherRuntime& other) {
                return store.GetRuntimeGeneration(other.RuntimeId) != other.RuntimeGeneration;
            });
        return !skeletonRef || skeletonRef->runtimeId != resolution.RuntimeId ||
               skeletonRef->skeletonId != resolution.SkeletonId ||
               store.GetRuntimeGeneration(resolution.RuntimeId) != resolution.RuntimeGeneration ||
               store.GetSkeletonWriteStamp(resolution.SkeletonId) != resolution.SkeletonWriteStamp || otherIsStale;
    };
    return std::any_of(m_Resolutions->Chains.begin(), m_Resolutions->Chains.end(), isStale) ||
           std::any_of(m_Resolutions->Shapes.begin(), m_Resolutions->Shapes.end(), isStale);
}

// Fills the character, the runtime and the skeleton of a chain or a shape. False, with the state set, when it has none
// that swings. A swing writes the palette of a Skin runtime: a still model (runtime 0) and a model that only moves rigid
// parts (a Pose runtime) are NoSkin.
bool BoneSocketResolveSystem::FindSwingCharacter(ECS::World& world, SwingResolution& resolution)
{
    const PosedSkeleton posed = FindPosedSkeleton(world, resolution.Entity, m_ParentIndex, m_Subtree);
    if (!posed.Character.Holder.IsValid())
    {
        resolution.State = SwingStateOf(posed.State);
        return false;
    }
    auto& store = SkeletonStore::Instance();
    resolution.Holder = posed.Character.Holder;
    resolution.SkeletonId = posed.Ref->skeletonId;
    resolution.SkeletonWriteStamp = store.GetSkeletonWriteStamp(posed.Ref->skeletonId);
    resolution.RuntimeId = posed.Ref->runtimeId;
    resolution.RuntimeGeneration = store.GetRuntimeGeneration(posed.Ref->runtimeId);
    if (!posed.Skeleton)
    {
        resolution.State = SwingBindState::NoPose;
        return false;
    }
    FindSwingMeshes(world, posed.Character.Holder, resolution.SkeletonId);
    if (m_SwingMeshes.empty())
    {
        resolution.State = SwingBindState::NoSkin;
        return false;
    }
    // The lowest runtime of an enabled mesh is the head, so every chain and shape of the character names the same one.
    const auto [headRuntime, headHolder] = m_SwingMeshes.front();
    resolution.Holder = headHolder;
    resolution.RuntimeId = headRuntime;
    resolution.RuntimeGeneration = store.GetRuntimeGeneration(headRuntime);
    resolution.Skinned = SpaceOfCharacter(world, headHolder, m_ParentIndex, m_Subtree);
    for (size_t mesh = 1; mesh < m_SwingMeshes.size(); ++mesh)
    {
        const auto [runtimeId, holder] = m_SwingMeshes[mesh];
        resolution.OtherRuntimes.push_back(SwingOtherRuntime{runtimeId, store.GetRuntimeGeneration(runtimeId), holder,
                                                             SpaceOfCharacter(world, holder, m_ParentIndex, m_Subtree)});
    }
    return true;
}

// The character of `holder` is the pose subtree of its CharacterAnimatorOf without the other characters below it, or
// `holder` alone when no Animator poses it. Fills m_SwingMeshes with each Skin runtime of `skeletonId` in the
// character once: those of enabled meshes by runtime, then the others by runtime.
void BoneSocketResolveSystem::FindSwingMeshes(ECS::World& world, ECS::EntityHandle holder, uint32 skeletonId)
{
    const auto& store = SkeletonStore::Instance();
    m_SwingMeshes.clear();
    const ECS::EntityHandle animator = CharacterAnimatorOf(world, holder);
    if (animator.IsValid())
    {
        CollectPoseSubtree(world, animator, m_ParentIndex, m_Subtree);
        LeaveOutOtherCharacters(world, m_Subtree, m_OtherCharacters);
    }
    else
        m_Subtree.assign(1, holder);
    // The runtimes of enabled meshes come first, as a producer of clips poses no disabled mesh. The runtimes that only
    // disabled meshes hold follow them.
    const auto byRuntime = [](const auto& left, const auto& right) { return left.first < right.first; };
    for (const bool enabled : {true, false})
    {
        const auto firstOfPass = static_cast<std::ptrdiff_t>(m_SwingMeshes.size());
        for (const ECS::EntityHandle entity : m_Subtree)
        {
            const SkeletonRef* ref = world.GetComponent<SkeletonRef>(entity);
            if (!ref || ref->skeletonId != skeletonId || ref->runtimeId == 0 || !store.GetRuntime(ref->runtimeId) ||
                store.GetRuntimeKind(ref->runtimeId) != SkeletonRuntimeKind::Skin ||
                ECS::Entity(&world, entity).IsEnabledInHierarchy() != enabled)
                continue;
            if (enabled || !std::binary_search(m_SwingMeshes.begin(), m_SwingMeshes.begin() + firstOfPass,
                                               std::pair(ref->runtimeId, entity), byRuntime))
                m_SwingMeshes.emplace_back(ref->runtimeId, entity);
        }
        std::stable_sort(m_SwingMeshes.begin() + firstOfPass, m_SwingMeshes.end(), byRuntime);
        m_SwingMeshes.erase(std::unique(m_SwingMeshes.begin() + firstOfPass, m_SwingMeshes.end(),
                                        [](const auto& left, const auto& right) { return left.first == right.first; }),
                            m_SwingMeshes.end());
    }
}

SwingResolution BoneSocketResolveSystem::ResolveChain(ECS::World& world, ECS::EntityHandle entity)
{
    SwingResolution resolution;
    resolution.Entity = entity;
    const SwingChain& chain = *world.GetComponent<SwingChain>(entity);
    resolution.SideGroup = chain.SideGroup;
    resolution.SidePosition = chain.SidePosition;
    if (!FindSwingCharacter(world, resolution))
        return resolution;
    const auto& store = SkeletonStore::Instance();
    const SkeletonData& skeleton = *store.Get(resolution.SkeletonId);
    const SkeletonRef& skeletonRef = *world.GetComponent<SkeletonRef>(resolution.Holder);
    BoneSocketState missing = BoneSocketState::NoBone;
    const uint32 first = ResolveNamedBone(chain.RootHumanBone, chain.RootBoneNameView(), skeletonRef,
                                          store.GetRuntime(resolution.RuntimeId), skeleton, missing);
    if (first == kNoBone)
    {
        resolution.State = SwingStateOf(missing);
        return resolution;
    }
    resolution.FirstBone = first;
    const std::string_view lastKey = chain.LastBoneNameView();
    const uint32 last = lastKey.empty() ? LastOfSingleChildRun(skeleton, first) : skeleton.FindBoneByKey(lastKey);
    if (last >= skeleton.BoneCount)
    {
        resolution.State = SwingBindState::NoBone;
        return resolution;
    }
    resolution.LastBone = last;
    resolution.State = IsAtOrBelow(skeleton, last, first) ? SwingBindState::Bound : SwingBindState::NotBelowRoot;
    return resolution;
}

SwingResolution BoneSocketResolveSystem::ResolveShape(ECS::World& world, ECS::EntityHandle entity)
{
    SwingResolution resolution;
    resolution.Entity = entity;
    const SwingShape& shape = *world.GetComponent<SwingShape>(entity);
    if (!FindSwingCharacter(world, resolution))
        return resolution;
    resolution.State = SwingBindState::Bound;
    if (shape.HumanBone == Animation::HumanBone::None && shape.BoneNameView().empty())
        return resolution;
    const auto& store = SkeletonStore::Instance();
    BoneSocketState missing = BoneSocketState::NoBone;
    const uint32 bone =
        ResolveNamedBone(shape.HumanBone, shape.BoneNameView(), *world.GetComponent<SkeletonRef>(resolution.Holder),
                         store.GetRuntime(resolution.RuntimeId), *store.Get(resolution.SkeletonId), missing);
    if (bone == kNoBone)
        resolution.State = SwingStateOf(missing);
    resolution.FirstBone = bone == kNoBone ? SwingResolution::kNoSwingBone : bone;
    return resolution;
}

// The joints of each bound chain, and of each bound shape on a runtime with a bound chain, as watch requests. The
// chain joints are watched on each other mesh of the character too: a producer then poses that mesh on the CPU, and
// the swing reaches its palette.
void BoneSocketResolveSystem::AppendSwingRequests(std::vector<BoneSocketResolution>& requests)
{
    const auto& store = SkeletonStore::Instance();
    for (const SwingResolution& chain : m_Resolutions->Chains)
    {
        const SkeletonData* skeleton = store.Get(chain.SkeletonId);
        if (chain.State != SwingBindState::Bound || !skeleton)
            continue;
        m_RunBones.clear();
        AppendRunBones(*skeleton, chain.FirstBone, chain.LastBone, m_RunBones);
        for (const uint32 bone : m_RunBones)
        {
            requests.push_back(SwingWatchRequest(chain, bone));
            for (const SwingOtherRuntime& other : chain.OtherRuntimes)
            {
                BoneSocketResolution request = SwingWatchRequest(chain, bone);
                request.RuntimeId = other.RuntimeId;
                request.RuntimeGeneration = other.RuntimeGeneration;
                request.Holder = other.Holder;
                request.Skinned = other.Skinned;
                requests.push_back(request);
            }
        }
    }
    for (const SwingResolution& shape : m_Resolutions->Shapes)
    {
        if (shape.State != SwingBindState::Bound || shape.FirstBone == SwingResolution::kNoSwingBone)
            continue;
        const bool hasChain = std::any_of(
            m_Resolutions->Chains.begin(), m_Resolutions->Chains.end(), [&shape](const SwingResolution& chain) {
                return chain.State == SwingBindState::Bound && chain.RuntimeId == shape.RuntimeId;
            });
        if (hasChain)
            requests.push_back(SwingWatchRequest(shape, shape.FirstBone));
    }
}

void BoneSocketResolveSystem::WriteSwingStatuses(ECS::World& world)
{
    m_LoggedSharedJoints.clear();
    for (const SwingResolution& resolution : m_Resolutions->Chains)
    {
        // Every chain holds its status (RequiredComponents), so the write takes no archetype move.
        if (!WriteSwingState<SwingChainStatus>(world, resolution))
            continue;
        const std::string chainText = "Swing chain '" + NameOf(world, resolution.Entity) + "'";
        const auto* chain = world.GetComponent<SwingChain>(resolution.Entity);
        const auto* skeletonRef =
            world.IsValid(resolution.Holder) ? world.GetComponent<SkeletonRef>(resolution.Holder) : nullptr;
        const SkeletonRuntimeState* runtime = SkeletonStore::Instance().GetRuntime(resolution.RuntimeId);
        const std::string model = skeletonRef ? NamedModel(EngineCore::GetInstance().TryGetAssetManager(),
                                                           SlotModelGuid(*skeletonRef, runtime)) +
                                                    " of '" + NameOf(world, resolution.Holder) + "'"
                                              : std::string("the model");
        // One line for a state that the user must fix. Pending, Bound and NoPose are silent: they end by themselves.
        if (resolution.State == SwingBindState::SharedJoint)
            LogSharedJoint(world, resolution);
        else if (resolution.State == SwingBindState::NoSkin)
            Logger::Log::Warning("{} swings nothing: {} draws no skinned mesh.", chainText, model);
        else if (resolution.State == SwingBindState::NoCharacter)
            Logger::Log::Warning("{} swings nothing: no parent has a skeleton.", chainText);
        else if (resolution.State == SwingBindState::NoBone && resolution.FirstBone == SwingResolution::kNoSwingBone)
            Logger::Log::Warning("{} swings nothing: {} has {}.", chainText, model,
                                 NamedJoint(chain->RootHumanBone, chain->RootBoneNameView()));
        else if (resolution.State == SwingBindState::NoBone)
            Logger::Log::Warning("{} swings nothing: {} has {}.", chainText, model,
                                 NamedJoint(Animation::HumanBone::None, chain->LastBoneNameView()));
        else if (resolution.State == SwingBindState::NotBelowRoot)
            Logger::Log::Warning("{} swings nothing: in {} the joint '{}' is not below the first joint of the chain.",
                                 chainText, model, chain->LastBoneNameView());
        else if (resolution.State == SwingBindState::SharedPlace)
            Logger::Log::Warning("{} swings nothing: another chain of '{}' has side group {} and position {}. Give each "
                                 "chain of a group its own position.",
                                 chainText, NameOf(world, resolution.Holder), resolution.SideGroup,
                                 resolution.SidePosition);
    }
    for (const SwingResolution& resolution : m_Resolutions->Shapes)
    {
        if (!WriteSwingState<SwingShapeStatus>(world, resolution) || resolution.State != SwingBindState::NoBone)
            continue;
        const auto* shape = world.GetComponent<SwingShape>(resolution.Entity);
        Logger::Log::Warning("Swing shape '{}' pushes nothing: '{}' has {}.", NameOf(world, resolution.Entity),
                             NameOf(world, resolution.Holder), NamedJoint(shape->HumanBone, shape->BoneNameView()));
    }
}

// One line for a pair of chains that share a joint, written for the first chain of the pair whose state changes.
void BoneSocketResolveSystem::LogSharedJoint(ECS::World& world, const SwingResolution& chain)
{
    const auto logged = std::pair(chain.SharedWith, chain.Entity);
    if (std::find(m_LoggedSharedJoints.begin(), m_LoggedSharedJoints.end(), logged) != m_LoggedSharedJoints.end())
        return;
    m_LoggedSharedJoints.emplace_back(chain.Entity, chain.SharedWith);
    const SkeletonData* skeleton = SkeletonStore::Instance().Get(chain.SkeletonId);
    const std::string_view joint = skeleton && chain.SharedBone < skeleton->BoneKeys.size()
                                       ? std::string_view(skeleton->BoneKeys[chain.SharedBone])
                                       : std::string_view();
    Logger::Log::Warning("Swing chains '{}' and '{}' of '{}' both swing the joint '{}': neither swings. Give each joint "
                         "one chain.",
                         NameOf(world, chain.Entity), NameOf(world, chain.SharedWith), NameOf(world, chain.Holder),
                         joint);
}

} } // namespace GameEngine::Engine::Renderer
