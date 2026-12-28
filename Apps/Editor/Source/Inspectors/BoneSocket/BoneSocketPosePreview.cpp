#include "Inspectors/BoneSocket/BoneSocketPosePreview.h"

#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Hierarchy.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/TimelinePlayback.h"
#include "Inspectors/AnimationPreviewManager.h"
#include "PlayMode/AnimationPlayModeHelpers.h"

#include <algorithm>

namespace GameEngine::Editor
{

namespace
{

// The entity with an Animator nearest to `skinned`, from `skinned` up to `named`; `named` when none has one.
ECS::EntityHandle NearestAnimatorUpTo(const ECS::World& world, ECS::EntityHandle skinned, ECS::EntityHandle named)
{
    ECS::EntityHandle current = skinned;
    for (size_t depth = 0; current.IsValid() && depth < Components::kMaxHierarchyDepth; ++depth)
    {
        if (world.GetComponent<Components::Animator>(current))
            return current;
        if (current == named)
            break;
        const auto* parent = world.GetComponent<Components::Parent>(current);
        current = parent ? parent->Entity : ECS::EntityHandle{};
    }
    return named;
}

// The model of the character's pose subtree; null while it loads and when the subtree draws no model. A miss starts
// the load.
const ModelAsset* LoadedModelOf(ECS::World& world, ECS::EntityHandle root)
{
    std::vector<ECS::EntityHandle> subtree;
    Components::ParentRelationIndex parentIndex;
    Engine::Renderer::CollectPoseSubtree(world, root, parentIndex, subtree);
    const GUID modelGuid = Engine::Renderer::FindInstanceModel(world, subtree);
    if (modelGuid.IsNull())
        return nullptr;
    SharedPtr<Asset> asset = TryAcquireModelAsset(EngineCore::GetInstance().GetAssetManager(), modelGuid);
    const auto* model = dynamic_cast<const ModelAsset*>(asset.get());
    return model && model->IsLoaded() ? model : nullptr;
}

} // namespace

BoneSocketPosePreview BoneSocketPosePreview::ForSocket(ECS::World& world, ECS::EntityHandle socket)
{
    const auto character = Engine::Renderer::BoneSocketResolveSystem::FindCharacter(world, socket);
    if (!character.Skinned.IsValid())
        return BoneSocketPosePreview();
    return BoneSocketPosePreview(NearestAnimatorUpTo(world, character.Skinned, character.Root));
}

std::vector<BoneSocketPosePreview::Clip> BoneSocketPosePreview::Clips(ECS::World& world) const
{
    std::vector<Clip> clips;
    if (!m_Root.IsValid() || !world.IsValid(m_Root))
        return clips;
    const ModelAsset* model = LoadedModelOf(world, m_Root);
    const auto* animator = world.GetComponent<Components::Animator>(m_Root);
    const GUID animatorClip = animator ? animator->clipGuid.ToGuid() : GUID{};
    if (model)
    {
        const auto& names = model->GetAnimationNames();
        const auto& guids = model->GetEmbeddedClipGuids();
        for (size_t i = 0; i < names.size() && i < guids.size(); ++i)
            clips.push_back({guids[i], names[i]});
    }
    // The Animator's clip comes first; a clip of another asset takes that asset's name.
    const auto animatorEntry =
        std::find_if(clips.begin(), clips.end(), [&animatorClip](const Clip& clip) { return clip.Guid == animatorClip; });
    if (animatorEntry != clips.end())
        std::rotate(clips.begin(), animatorEntry, animatorEntry + 1);
    else if (!animatorClip.IsNull())
    {
        const SharedPtr<Asset> asset = EngineCore::GetInstance().GetAssetManager().GetAsset(animatorClip);
        clips.insert(clips.begin(), Clip{animatorClip, asset ? asset->GetName() : std::string("Clip of the Animator")});
    }
    return clips;
}

GUID BoneSocketPosePreview::ShownClip() const
{
    const AnimationPreviewManager::PreviewState* state = AnimationPreviewManager::GetState(m_Root);
    return state ? state->clipGuid : GUID{};
}

float32 BoneSocketPosePreview::ShownTime(ECS::World& world) const
{
    const AnimationPreviewManager::PreviewState* state = AnimationPreviewManager::GetState(m_Root);
    if (!state)
        return 0.0f;
    for (ECS::EntityHandle entity : state->subtree)
    {
        const auto* animatorRef = world.GetComponent<Components::AnimatorRef>(entity);
        if (animatorRef && animatorRef->ClipIndex != 0)
            return Engine::Renderer::Playback::ClipTimeOf(world, entity);
    }
    return 0.0f;
}

float32 BoneSocketPosePreview::ShownDuration() const
{
    const AnimationPreviewManager::PreviewState* state = AnimationPreviewManager::GetState(m_Root);
    return state ? state->duration : 0.0f;
}

void BoneSocketPosePreview::ShowBindPose(ECS::World& world) const
{
    AnimationPreviewManager::DisablePreview(world, m_Root);
}

bool BoneSocketPosePreview::ShowClipAt(ECS::World& world, const GUID& clip, float32 seconds) const
{
    if (!m_Root.IsValid() || clip.IsNull() || !AnimationPreviewManager::EnablePreview(world, m_Root, clip))
        return false;
    AnimationPreviewManager::SetPaused(world, m_Root, true);
    AnimationPreviewManager::SetTime(world, m_Root, seconds);
    return true;
}

void BoneSocketPosePreview::SetTime(ECS::World& world, float32 seconds) const
{
    AnimationPreviewManager::SetPaused(world, m_Root, true);
    AnimationPreviewManager::SetTime(world, m_Root, seconds);
}

} // namespace GameEngine::Editor
