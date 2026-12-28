#include "Engine/Rendering/ClipMorphWeights.h"

#include "Animation/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "Engine/Rendering/ClipMorphTargetsTable.h"

#include <cmath>

namespace GameEngine
{
namespace Engine::Renderer
{

using Animation::AnimChannel;

void ApplyClipMorphWeights(ECS::World& world, ECS::EntityHandle entity, ClipMorphTargetsTable& table, uint32 clipIndex,
                           const Animation::AnimationClip& clip, float time,
                           const Components::MeshRenderer* meshRenderer, Components::MorphTargetWeights* morph)
{
    if (!meshRenderer || !morph || morph->weightCount == 0 || !table.DrivesShapes(clipIndex, clip))
        return;

    const GUID modelGuid = meshRenderer->modelAssetGuid.ToGuid();
    if (modelGuid.IsNull())
        return;

    // The model comes from the engine's AssetManager; a host that never built
    // one has no model to resolve the morph targets from.
    AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager();
    if (!assetManager)
        return;

    auto asset = assetManager->GetAsset(modelGuid);
    if (!asset)
        asset = assetManager->LoadAssetAsync(modelGuid).get();
    const auto* model = asset ? dynamic_cast<ModelAsset*>(asset.get()) : nullptr;
    if (!model || !model->IsLoaded() || meshRenderer->meshId >= model->GetMeshCount())
        return;

    const Mesh& mesh = model->GetMesh(meshRenderer->meshId);
    if (!mesh.HasMorphTargets())
        return;

    bool changed = false;
    const std::vector<AnimChannel>& channels = clip.GetChannels();
    for (const ClipMorphTargets::Target& target : table.GetOrBind(*model, meshRenderer->meshId, clipIndex, clip).Targets)
    {
        if (target.Weight >= morph->weightCount)
            continue;
        const float value = SampleMorphWeight(channels[target.Channel], time);
        if (std::abs(morph->weights[target.Weight] - value) > 1e-6f)
        {
            morph->weights[target.Weight] = value;
            changed = true;
        }
    }

    if (changed)
        world.AddComponentImmediate(entity, *morph);
}

void ApplyClipMorphWeightsToParts(ECS::World& world, std::span<const ECS::EntityHandle> parts,
                                  ClipMorphTargetsTable& table, uint32 clipIndex, const Animation::AnimationClip& clip,
                                  float time)
{
    for (ECS::EntityHandle part : parts)
    {
        const auto* morph = world.GetComponent<Components::MorphTargetWeights>(part);
        if (!morph)
            continue;
        Components::MorphTargetWeights weights = *morph;
        ApplyClipMorphWeights(world, part, table, clipIndex, clip, time,
                              world.GetComponent<Components::MeshRenderer>(part), &weights);
    }
}

} // namespace Engine::Renderer
} // namespace GameEngine
