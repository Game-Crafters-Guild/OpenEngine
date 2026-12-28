#pragma once

#include "ECS/Entity.h"
#include "Types/Types.h"

#include <span>

namespace GameEngine
{
namespace Animation
{
class AnimationClip;
}

namespace Components
{
struct MeshRenderer;
struct MorphTargetWeights;
} // namespace Components

namespace ECS
{
class World;
}

namespace Engine::Renderer
{

class ClipMorphTargetsTable;

/// Writes the weights that the morph weight channels of `clip` (ClipStore index `clipIndex`) give at `time` to the
/// targets that `table` binds for the mesh of `entity`. `morph` is a copy of the entity's weights; it is written back
/// only when a weight changes. A clip with no morph weight channel resolves no model and binds no mesh. AnimationSystem
/// and HumanoidRetargetSystem write the faces of the clips they play through it.
void ApplyClipMorphWeights(ECS::World& world, ECS::EntityHandle entity, ClipMorphTargetsTable& table, uint32 clipIndex,
                           const Animation::AnimationClip& clip, float time,
                           const Components::MeshRenderer* meshRenderer, Components::MorphTargetWeights* morph);

/// Applies ApplyClipMorphWeights to each entity of `parts` that has MorphTargetWeights, with a copy of its weights.
void ApplyClipMorphWeightsToParts(ECS::World& world, std::span<const ECS::EntityHandle> parts,
                                  ClipMorphTargetsTable& table, uint32 clipIndex, const Animation::AnimationClip& clip,
                                  float time);

} // namespace Engine::Renderer
} // namespace GameEngine
