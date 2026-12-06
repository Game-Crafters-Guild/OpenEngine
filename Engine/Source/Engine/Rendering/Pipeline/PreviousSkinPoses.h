// The previous skin poses the deforming-motion producer uploads for the composed motion variant.
// Private to the producer: the producer collects them once per view and frame, and its tests read them.
#pragma once

#include "Engine/Rendering/RenderServices.h"

#include "Types/InlineVector.h"

#include <cstdint>
#include <span>

namespace GameEngine::Engine::Renderer
{
class MaterialSystem;
}

namespace GameEngine::Engine::Renderer::Pipeline
{

/// Last frame's skin pose of one instance: its global instance index and its bone-slot offset in
/// last frame's palette atlas. The std430 `uvec2` of Shaders/Includes/deformation_motion_skin.glsl.
struct PreviousSkinPose
{
    uint32_t InstanceIndex = 0;
    uint32_t PaletteOffset = 0;
};
static_assert(sizeof(PreviousSkinPose) == 8, "must match the uvec2 of deformation_motion_skin.glsl");

/// The poses of one view and frame. A view with more than 16 skinned deforming instances moves the
/// list to one heap block and keeps every entry.
using PreviousSkinPoseList = InlineVector<PreviousSkinPose, 16>;

/// Fills `poses` with the previous skin pose of each frame mover whose palette is live, that had a pose
/// last frame, and whose material is in the deformer lane, sorted by instance index, each index once.
void CollectPreviousSkinPoses(std::span<const RenderServices::FrameMoverRecord> movers,
                              std::span<const Rendering::GPUInstance> instances, const MaterialSystem& materials,
                              PreviousSkinPoseList& poses);

} // namespace GameEngine::Engine::Renderer::Pipeline
