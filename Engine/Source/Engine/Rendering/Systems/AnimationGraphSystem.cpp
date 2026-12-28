#include "ECSModules/Rendering/Systems/AnimationGraphSystem.h"
#include "ECSModules/Rendering/Systems/AnimationGraphCompileFromModel.h"

#include "Animation/AnimationEventCollectorStore.h"
#include "Animation/AnimationGraph/AnimationGraphPlayer.h"
#include "Animation/AnimationGraph/AnimationGraphSerializer.h"
#include "Animation/AnimationGraph/AnimationGraphStore.h"
#include "Animation/EvaluationContext.h"
#include "Animation/Nodes/AdditiveBlendNode.h"
#include "Animation/Nodes/Blend2Node.h"
#include "Animation/Nodes/BlendSpace1DNode.h"
#include "Animation/Nodes/BlendSpace2DNode.h"
#include "Animation/Nodes/ClipPlayerNode.h"
#include "Animation/Nodes/FABRIKNode.h"
#include "Animation/Nodes/LayeredBlendNode.h"
#include "Animation/Nodes/LookAtNode.h"
#include "Animation/Nodes/MontageSlotNode.h"
#include "Animation/Nodes/StateMachineNode.h"
#include "Animation/Nodes/TwoBoneIKNode.h"
#include "AssetCore/Asset.h"
#include "AssetCore/GUID.h"
#include "Assets/AnimationGraphAsset.h"
#include "Assets/AssetManager.h"
#include "Animation/RootMotion.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/TimelinePlayback.h"
#include "Logger/Logger.h"
#include "Mathematics/MatrixOps.h"
#include "Types/StringId.h"

#include <algorithm>
#include <cmath>
#include <memory>

namespace GameEngine { namespace Engine::Renderer {

namespace
{

using Components::Animator;
using Components::AnimatorGraphParamKind;
using Components::AnimatorGraphParamWrite;
using Components::AnimatorPlaybackCommand;
using Components::AnimatorPlaybackSource;
using Components::AnimatorRef;
using Components::CharacterController;
using Components::SkeletonRef;
using Components::Transform;
using Animation::AdditiveBlendNode;
using Animation::AnimGraphNode;
using Animation::AnimationGraphPlayer;
using Animation::AnimationGraphSerializer;
using Animation::AnimationGraphStore;
using Animation::Blend2Node;
using Animation::BlendSpace1DNode;
using Animation::BlendSpace2DNode;
using Animation::ClipPlayerNode;
using Animation::EvaluationContext;
using Animation::FABRIKNode;
using Animation::LayeredBlendNode;
using Animation::LookAtNode;
using Animation::MontageSlotNode;
using Animation::RootMotionDelta;
using Animation::StateMachineNode;
using Animation::TwoBoneIKNode;

// Turns the entity by `turn` on its right side and keeps its place and scale.
void TurnEntity(Transform& transform, const Mathematics::Quaternion& turn)
{
    transform = Transform::FromTRS(transform.Position, (transform.GetRotation() * turn).Normalized(),
                                   transform.GetScale());
}

// Moves the entity by the root motion of a frame of `gameplaySeconds`: the travel at the entity's scale in the facing
// before the turn, then the turn. With an enabled CharacterController, the travel, its time and the turn wait for the
// next physics step, and the controller's writeback draws the character's pose on the Transform.
void ApplyRootMotion(ECS::World& world, ECS::EntityHandle rootEntity, const RootMotionDelta& delta,
                     float32 gameplaySeconds)
{
    auto* transform = world.GetComponentForWrite<Transform>(rootEntity);
    if (!transform)
        return;

    const bool turns = delta.Rotation.GetGLM() != Mathematics::Quaternion::Identity().GetGLM();
    if (auto* character = world.GetComponentForWrite<CharacterController>(rootEntity);
        character && ECS::Entity(&world, rootEntity).IsEnabled<CharacterController>())
    {
        // A pose that changes in no time, as in a paused game, has no velocity to give.
        if (gameplaySeconds <= 0.0f)
            return;
        // The drawn Transform of a character trails its physics pose, so the character travels in the facing of its
        // physics character with the turn that waits for the next step.
        const Physics::PhysicsWorld* physics = PhysicsECS::PhysicsWorldService::TryGet();
        const bool hasCharacter = physics && character->initialized && physics->IsCharacterValid(character->character);
        Mathematics::Quaternion facing = transform->GetRotation();
        if (hasCharacter)
        {
            facing = physics->GetCharacterTransform(character->character).rotation;
            if (character->animationTurn != 0.0f)
                facing = facing * Animation::TurnAboutUp(character->animationTurn);
        }
        // The travel is in world meters, so the scale of the entity and its parents scales it on each axis of the
        // character, as it scales the drawn mesh.
        Transform drawn;
        drawn.Basis = Components::ComputeWorldPose(world, rootEntity).Basis;
        const Mathematics::Vector3 scale = drawn.GetScale();
        const Mathematics::Vector3 disp = facing.Rotate(Mathematics::Vector3(
            delta.Translation.x * scale.x, delta.Translation.y * scale.y, delta.Translation.z * scale.z));
        character->animationDisplacementX += disp.x;
        character->animationDisplacementY += disp.y;
        character->animationDisplacementZ += disp.z;
        character->animationDisplacementSeconds += gameplaySeconds;
        character->hasAnimationDisplacement = true;
        // Only a frame that turns adds to the turn's seconds, so the turn's last piece arrives at the next step.
        if (turns && hasCharacter)
        {
            character->animationTurn += 2.0f * std::atan2(delta.Rotation.GetGLM().y, delta.Rotation.GetGLM().w);
            character->animationTurnSeconds += gameplaySeconds;
        }
        else if (turns)
            TurnEntity(*transform, delta.Rotation);
        return;
    }
    // The basis that draws the mesh, the entity's turn times its own scale, carries the travel. The parents apply their
    // scale to the Transform's place.
    const Mathematics::Vector3 disp = transform->Basis.Transform(delta.Translation);
    transform->Translate(disp.x, disp.y, disp.z);
    if (turns)
        TurnEntity(*transform, delta.Rotation);
}

void BindClipPlayers(AnimGraphNode* node, AssetManager& assetManager)
{
    if (!node)
        return;

    if (auto* clip = dynamic_cast<ClipPlayerNode*>(node))
    {
        if (clip->GetClip() || clip->GetClipGuid().IsNull())
            return;
        const uint32 index =
            ClipStore::Instance().GetOrLoadClipIndex(clip->GetClipGuid(), assetManager);
        if (index == 0)
            return;
        auto resolved = ClipStore::Instance().Get(index);
        if (resolved)
            clip->SetClip(resolved);
        return;
    }

    if (auto* blend = dynamic_cast<Blend2Node*>(node))
    {
        BindClipPlayers(const_cast<AnimGraphNode*>(blend->GetInputA()), assetManager);
        BindClipPlayers(const_cast<AnimGraphNode*>(blend->GetInputB()), assetManager);
        return;
    }

    if (auto* sm = dynamic_cast<StateMachineNode*>(node))
    {
        for (const auto& state : sm->GetStates())
            BindClipPlayers(state.Node.get(), assetManager);
        return;
    }

    if (auto* bs = dynamic_cast<BlendSpace1DNode*>(node))
    {
        for (const auto& sample : bs->GetSamples())
            BindClipPlayers(sample.Node.get(), assetManager);
        return;
    }

    if (auto* bs2 = dynamic_cast<BlendSpace2DNode*>(node))
    {
        for (const auto& sample : bs2->GetSamples())
            BindClipPlayers(sample.Node.get(), assetManager);
        return;
    }

    if (auto* layered = dynamic_cast<LayeredBlendNode*>(node))
    {
        BindClipPlayers(const_cast<AnimGraphNode*>(layered->GetBase()), assetManager);
        BindClipPlayers(const_cast<AnimGraphNode*>(layered->GetOverlay()), assetManager);
        return;
    }

    if (auto* additive = dynamic_cast<AdditiveBlendNode*>(node))
    {
        BindClipPlayers(const_cast<AnimGraphNode*>(additive->GetBase()), assetManager);
        BindClipPlayers(const_cast<AnimGraphNode*>(additive->GetAdditive()), assetManager);
        return;
    }

    if (auto* ik = dynamic_cast<TwoBoneIKNode*>(node))
    {
        BindClipPlayers(const_cast<AnimGraphNode*>(ik->GetSource()), assetManager);
        return;
    }

    if (auto* fabrik = dynamic_cast<FABRIKNode*>(node))
    {
        BindClipPlayers(const_cast<AnimGraphNode*>(fabrik->GetSource()), assetManager);
        return;
    }

    if (auto* lookAt = dynamic_cast<LookAtNode*>(node))
    {
        BindClipPlayers(const_cast<AnimGraphNode*>(lookAt->GetSource()), assetManager);
        return;
    }

    if (auto* slot = dynamic_cast<MontageSlotNode*>(node))
        BindClipPlayers(const_cast<AnimGraphNode*>(slot->GetSource()), assetManager);
}

uint64 InstantiateGraph(const GUID& graphGuid, AssetManager& assetManager)
{
    SharedPtr<Asset> base = assetManager.GetAsset(graphGuid);
    if (!base)
    {
        AssetFuture future = assetManager.LoadAssetAsync(graphGuid, AssetLoadPriority::High);
        if (!future.Valid())
            return 0;
        base = future.get();
    }
    auto* graphAsset = dynamic_cast<::GameEngine::AnimationGraphAsset*>(base.get());
    if (!graphAsset)
    {
        Logger::Log::Error("AnimationGraphSystem: GUID {} is not an AnimationGraph",
                           graphGuid.ToCompactString());
        return 0;
    }
    if (!graphAsset->IsLoaded() && !graphAsset->Load())
        return 0;

    auto player = AnimationGraphSerializer::Deserialize(graphAsset->GetDocument());
    if ((!player || !player->RootNode) && LooksLikeAuthoringModel(graphAsset->GetDocument()))
        player = CompileAuthoringModel(graphAsset->GetDocument());
    if (!player || !player->RootNode)
        return 0;
    BindClipPlayers(player->RootNode.get(), assetManager);
    return AnimationGraphStore::Instance().Create(std::move(player));
}

void ReleaseGraph(Animator& animator)
{
    if (animator.graphRuntimeId != 0)
        AnimationGraphStore::Instance().Destroy(animator.graphRuntimeId);
    animator.graphRuntimeId = 0;
    animator.graphInstanceGuid = GUID{};
    animator.graphPaused = false;
    animator.pendingGraphParamCount = 0;
}

uint32 ApplyPendingParams(Animator& animator, AnimationGraphPlayer& player, StringId* outTriggers)
{
    uint32 triggerCount = 0;
    for (uint32 i = 0; i < animator.pendingGraphParamCount; ++i)
    {
        const AnimatorGraphParamWrite& stamp = animator.pendingGraphParams[i];
        if (stamp.id == 0)
            continue;
        switch (stamp.kind)
        {
        case AnimatorGraphParamKind::Float:
            player.SetFloat(stamp.id, stamp.floatValue);
            break;
        case AnimatorGraphParamKind::Bool:
            player.SetBool(stamp.id, stamp.boolValue != 0);
            break;
        case AnimatorGraphParamKind::Trigger:
            player.SetTrigger(stamp.id);
            if (outTriggers && triggerCount < Animator::kPendingGraphParamCapacity)
                outTriggers[triggerCount++] = stamp.id;
            break;
        }
    }
    animator.pendingGraphParamCount = 0;
    return triggerCount;
}

void ConsumeGraphCommand(Animator& animator)
{
    switch (animator.pendingCommand)
    {
    case AnimatorPlaybackCommand::Pause:
        animator.graphPaused = true;
        break;
    case AnimatorPlaybackCommand::Play:
    case AnimatorPlaybackCommand::PlayWithBlend:
    case AnimatorPlaybackCommand::PlaySection:
        animator.graphPaused = false;
        if (animator.graphRuntimeId == 0)
            animator.graphInstanceGuid = GUID{};
        break;
    case AnimatorPlaybackCommand::Stop:
        ReleaseGraph(animator);
        animator.graphInstanceGuid = animator.graphGuid.ToGuid();
        animator.graphPaused = true;
        break;
    case AnimatorPlaybackCommand::Seek:
    case AnimatorPlaybackCommand::None:
    default:
        break;
    }
    animator.pendingCommand = AnimatorPlaybackCommand::None;
}

// Bit-exact: a paused graph re-evaluates the identical pose, and no epsilon
// may hide a real palette change.
bool SamePoseBits(const Animation::AnimationPose& first, const Animation::AnimationPose& second)
{
    using Mathematics::Quaternion;
    using Mathematics::SameBits;
    using Mathematics::Vector3;
    static_assert(sizeof(Vector3) == 3 * sizeof(float32), "pose comparison assumes unpadded vectors");
    static_assert(sizeof(Quaternion) == 4 * sizeof(float32), "pose comparison assumes unpadded quaternions");
    return first.BoneCount == second.BoneCount &&
           std::ranges::equal(first.Positions, second.Positions, SameBits<Vector3>) &&
           std::ranges::equal(first.Rotations, second.Rotations, SameBits<Quaternion>) &&
           std::ranges::equal(first.Scales, second.Scales, SameBits<Vector3>);
}

// Gives `context` the skeleton with the most bones of `parts`, the subtree of the Animator. The pose has the rows of
// that skeleton, so a small part of a character, such as its hair, does not take the rows of the body.
void TargetLargestSkeleton(const ECS::World& world, const std::vector<ECS::EntityHandle>& parts,
                           const SkeletonStore& skeletons, EvaluationContext& context)
{
    for (const ECS::EntityHandle part : parts)
    {
        const auto* skeletonRef = world.GetComponent<SkeletonRef>(part);
        if (!skeletonRef || skeletonRef->skeletonId == 0 || skeletonRef->skeletonId == context.TargetSkeletonId)
            continue;
        // The stamp comes first: a write between the two leaves an old stamp, and the clips find their bones again.
        const uint64 stamp = skeletons.GetSkeletonWriteStamp(skeletonRef->skeletonId);
        const Animation::SkeletonData* skeleton = skeletons.Get(skeletonRef->skeletonId);
        if (!skeleton || (context.TargetSkeleton && skeleton->BoneCount <= context.TargetSkeleton->BoneCount))
            continue;
        context.TargetSkeleton = skeleton;
        context.TargetSkeletonId = skeletonRef->skeletonId;
        context.TargetSkeletonStamp = stamp;
    }
}

} // namespace

bool AnimationGraphSystem::PaletteInputsChanged() const
{
    if (m_FramePaletteInputs != m_LastPaletteInputs || m_FramePoseCount != m_LastPoseCount)
        return true;
    for (uint32 slot = 0; slot < m_FramePoseCount; ++slot)
    {
        if (!SamePoseBits(m_FramePoses[slot], m_LastPoses[slot]))
            return true;
    }
    return false;
}

std::optional<Animation::ParentRest> AnimationGraphSystem::RootRestOf(uint32 skeletonId,
                                                                      const Animation::SkeletonData& skeleton)
{
    const uint64 writeStamp = SkeletonStore::Instance().GetSkeletonWriteStamp(skeletonId);
    RootRest& cached = m_RootRests[skeletonId];
    if (cached.WriteStamp != writeStamp)
    {
        cached.WriteStamp = writeStamp;
        cached.Rest = Animation::RestAboveBone(skeleton, 0);
    }
    return cached.Rest;
}

bool AnimationGraphSystem::UpdateAnimator(ECS::World& world, ECS::EntityHandle rootEntity, const Animator& animator,
                                          float32 deltaTime)
{
    auto& store = AnimationGraphStore::Instance();
    auto& skStore = SkeletonStore::Instance();
    // The row is bound const. Each change goes through `written`, which reports it to the batch stamp after the query.
    bool wrote = false;
    const auto written = [&animator, &wrote]() -> Animator& {
        wrote = true;
        return const_cast<Animator&>(animator);
    };

    if (!PlaysGraph(&animator))
    {
        if (animator.graphRuntimeId != 0)
            ReleaseGraph(written());
        return wrote;
    }

    if (animator.pendingCommand != AnimatorPlaybackCommand::None)
        ConsumeGraphCommand(written());

    if (animator.source != AnimatorPlaybackSource::Graph)
        return wrote;

    const GUID requested = animator.graphGuid.ToGuid();
    if (!requested.IsNull() && requested != animator.graphInstanceGuid)
    {
        if (animator.graphRuntimeId != 0)
            store.Destroy(animator.graphRuntimeId);
        AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager();
        written().graphRuntimeId = assets ? InstantiateGraph(requested, *assets) : 0;
        written().graphInstanceGuid = assets ? requested : GUID::Null();
    }

    CollectPoseSubtree(world, rootEntity, m_ParentIndex, m_Subtree);
    LeaveOutOtherCharacters(world, m_Subtree, m_OtherCharacters);
    for (ECS::EntityHandle entity : m_Subtree)
    {
        auto* animRef = world.GetComponent<AnimatorRef>(entity);
        if (!animRef || animRef->ClipIndex == 0)
            continue;
        AnimatorRef updated = *animRef;
        updated.ClipIndex = 0;
        updated.ClearBlend();
        world.AddComponentImmediate(entity, updated);
    }

    AnimationGraphPlayer* player = store.Get(animator.graphRuntimeId);
    if (!player && animator.graphRuntimeId != 0 && !requested.IsNull())
    {
        // Stale handle (duplicate teardown, generation mismatch). Re-bind.
        if (AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager())
        {
            written().graphRuntimeId = InstantiateGraph(requested, *assets);
            written().graphInstanceGuid = requested;
            player = store.Get(animator.graphRuntimeId);
        }
    }
    if (!player)
        return wrote;

    EvaluationContext ctx;
    ctx.DeltaTime = animator.graphPaused
        ? 0.0f
        : std::max(0.0f, deltaTime) * std::max(0.0f, animator.speedScale);
    ctx.Events = Animation::AnimationEventCollectorStore::Instance().Get(animator.eventCollectorId);
    if (animator.rootMotionLocal)
        ctx.RootBone = 0;
    TargetLargestSkeleton(world, m_Subtree, skStore, ctx);
    const std::optional<Animation::ParentRest> rootRest = animator.rootMotionLocal && ctx.TargetSkeleton
                                                              ? RootRestOf(ctx.TargetSkeletonId, *ctx.TargetSkeleton)
                                                              : std::nullopt;
    ctx.RootParentRest = rootRest ? &*rootRest : nullptr;

    StringId triggers[Animator::kPendingGraphParamCapacity] = {};
    const uint32 triggerCount =
        animator.pendingGraphParamCount != 0 ? ApplyPendingParams(written(), *player, triggers) : 0;
    player->Evaluate(ctx, m_Pose);
    for (uint32 i = 0; i < triggerCount; ++i)
        player->ResetTrigger(triggers[i]);

    if (animator.rootMotionLocal)
    {
        const bool hadPrevious = player->RootMotion.HasPrevious();
        const RootMotionDelta delta = player->RootMotion.Extract(m_Pose, ctx.TargetSkeleton, ctx.RootParentRest);
        // A clip key that is not a finite number moves nothing, so the entity keeps a valid place and turn.
        if (!animator.graphPaused && hadPrevious && std::isfinite(delta.Translation.Length()) &&
            std::isfinite(delta.Rotation.GetGLM().w) && std::isfinite(delta.Rotation.GetGLM().y))
            ApplyRootMotion(world, rootEntity, delta, deltaTime);
    }

    const size_t recordsBefore = m_FramePaletteInputs.size();
    for (ECS::EntityHandle entity : m_Subtree)
    {
        auto* animRef = world.GetComponent<AnimatorRef>(entity);
        auto* sref = world.GetComponent<SkeletonRef>(entity);
        if (!animRef || !sref || sref->skeletonId == 0 || sref->runtimeId == 0)
            continue;

        // The meshes of a model share a runtime. The first one writes its palette, and each of them draws with it.
        if (!m_WrittenRuntimes.contains(sref->runtimeId))
        {
            const auto* skel = skStore.Get(sref->skeletonId);
            auto* runtime = skStore.GetRuntime(sref->runtimeId);
            if (!skel || !runtime || skel->BoneCount == 0)
                continue;

            Animation::EmitSkinMatricesFromAnimationPose(*skel, m_Pose, skStore.WriteRuntimePalette(sref->runtimeId),
                                                         m_Workspace);
            CopyWatchedBones(*skel, m_Workspace, *runtime);
            m_FramePaletteInputs.push_back(PaletteInputs{sref->runtimeId, sref->skeletonId, m_FramePoseCount});
            m_WrittenRuntimes.insert(sref->runtimeId);
        }
        world.WriteAndMarkIfDifferent(entity, &AnimatorRef::PosedByGraph, true);
        m_FramePosedParts.push_back(entity);
    }
    if (m_FramePaletteInputs.size() != recordsBefore)
    {
        if (m_FramePoses.size() == m_FramePoseCount)
            m_FramePoses.emplace_back();
        m_FramePoses[m_FramePoseCount++].CopyFrom(m_Pose);
    }
    return wrote;
}

void AnimationGraphSystem::ReleaseLostParts(ECS::World& world)
{
    // A part goes off or comes on by a structural change.
    const std::size_t structuralVersion = world.GetStructuralChangeVersion();
    const bool posesTheSameParts = m_FramePosedParts == m_LastPosedParts;
    if (posesTheSameParts && (m_SwitchedOffParts.empty() || structuralVersion == m_StructuralVersion))
        return;
    m_StructuralVersion = structuralVersion;

    m_SortedPosedParts.clear();
    if (posesTheSameParts)
    {
        // Each part of the last update is posed again, and no part that was off is.
        m_LastPosedParts.clear();
    }
    else
    {
        m_SortedPosedParts = m_FramePosedParts;
        std::ranges::sort(m_SortedPosedParts);
    }
    m_LastPosedParts.insert(m_LastPosedParts.end(), m_SwitchedOffParts.begin(), m_SwitchedOffParts.end());
    m_SwitchedOffParts.clear();
    for (const ECS::EntityHandle part : m_LastPosedParts)
    {
        if (!world.IsValid(part) || std::ranges::binary_search(m_SortedPosedParts, part))
            continue;
        if (!ECS::Entity(&world, part).IsEnabledInHierarchy())
        {
            m_SwitchedOffParts.push_back(part);
            continue;
        }
        if (!world.WriteAndMarkIfDifferent(part, &AnimatorRef::PosedByGraph, false))
            continue;
        const auto* skeletonRef = world.GetComponent<SkeletonRef>(part);
        if (skeletonRef && !m_WrittenRuntimes.contains(skeletonRef->runtimeId))
            SkeletonStore::Instance().ShowBindPose(skeletonRef->runtimeId);
    }
    m_LastPosedParts.swap(m_FramePosedParts);
}

void AnimationGraphSystem::Update(ECS::World& world, float32 deltaTime)
{
    m_WrittenRuntimes.clear();
    m_FramePaletteInputs.clear();
    m_FramePoseCount = 0;
    m_WrittenChunks.clear();
    m_FramePosedParts.clear();

    world.Query<ECS::Read<Animator>>().BatchEach(
        [&](const ECS::EntityHandle* entities, const Animator* animators, size_t count) {
            bool wrote = false;
            for (size_t row = 0; row < count; ++row)
                wrote |= UpdateAnimator(world, entities[row], animators[row], deltaTime);
            // The stamp marks the whole chunk column, so one entity stands for its chunk.
            if (wrote)
                m_WrittenChunks.push_back(entities[0]);
        });
    world.StampComponentWriteBatch(m_WrittenChunks.data(), m_WrittenChunks.size(),
                                   ECS::GetComponentTypeId<Animator>());
    ReleaseLostParts(world);

    // Report palette content only when it can differ from the last update's
    // (m_LastPaletteInputs contract in the header).
    const bool paletteChanged = PaletteInputsChanged();
    m_LastPaletteInputs.swap(m_FramePaletteInputs);
    m_LastPoses.swap(m_FramePoses);
    m_LastPoseCount = m_FramePoseCount;
    if (paletteChanged && m_RenderServices)
        m_RenderServices->NotifySkinPaletteContentChanged(world.GetWorldId());
}

} } // namespace GameEngine::Engine::Renderer
