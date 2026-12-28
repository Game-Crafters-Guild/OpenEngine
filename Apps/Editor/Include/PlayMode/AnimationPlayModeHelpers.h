#pragma once

#include "AssetCore/GUID.h"
#include "ECS/Entity.h"
#include "Types/Types.h"

#include <filesystem>
#include <vector>

namespace GameEngine { class Asset; class AssetManager; }
namespace GameEngine::ECS { class World; }

namespace GameEngine::Editor
{

// Set AnimatorRef to rest state (ClipIndex=0, Time=0, paused) on all animated
// entities in the subtree.
void ApplyAnimatorRestState(ECS::World& world,
                            const std::vector<ECS::EntityHandle>& subtree);

// Assign a clip index to all AnimatorRef entities in the subtree (looping, unpaused).
// If clipIndex is 0, delegates to ApplyAnimatorRestState.
void ApplyAnimatorPlayState(ECS::World& world,
                            const std::vector<ECS::EntityHandle>& subtree,
                            uint32_t clipIndex,
                            float32 timeSeconds = 0.0f,
                            float32 speedScale = 1.0f,
                            bool loop = true,
                            float32 blendSeconds = 0.0f,
                            bool section = false,
                            float32 sectionStartSeconds = 0.0f,
                            float32 sectionEndSeconds = 0.0f);

// Write a spawned model's clip, from time 0, into the producers of the pose subtree of `root`: the entities that hold
// both SkeletonRef and AnimatorRef. A part under a node carrier gets nothing; the carrier follows the root's pose.
void ApplySpawnedModelClip(ECS::World& world, ECS::EntityHandle root, uint32_t clipIndex, float32 speed, bool loop,
                           bool paused);

// Load a model asset by GUID with a bounded wait. Returns nullptr on failure.
SharedPtr<Asset> TryAcquireModelAsset(AssetManager& am, const GUID& modelGuid);

// Resolve a clip GUID to a ClipStore index. Embedded clips are eagerly
// registered by ModelAsset at load time; standalone .anim/.fbx clip assets
// are loaded on demand via the AssetManager. Returns 0 on failure.
uint32_t ResolveClipIndex(const GUID& clipGuid, AssetManager& am);

// First embedded clip of the model attached to this entity's subtree, after
// ensuring the model asset is loaded. Both GUIDs are null when unavailable.
struct DefaultEmbeddedClip
{
    GUID modelGuid;
    GUID clipGuid;
};
DefaultEmbeddedClip ResolveDefaultEmbeddedClip(ECS::World& world, ECS::EntityHandle rootEntity,
                                               AssetManager& am);

// Resolve clip GUID to ClipStore index, loading the entity's source model first
// so embedded derived GUIDs are registered into the ClipStore.
uint32_t ResolveClipIndexForEntity(ECS::World& world, ECS::EntityHandle rootEntity,
                                   const GUID& clipGuid, AssetManager& am);

} // namespace GameEngine::Editor
