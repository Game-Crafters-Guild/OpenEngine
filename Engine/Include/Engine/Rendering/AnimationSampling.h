#pragma once

#include "Animation/ClipSampling.h"
#include "Animation/PoseToSkinMatrices.h"
#include "Assets/AnimationClip.h"
#include "ECSModules/Rendering/SkeletonStore.h"

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <span>
#include <vector>

namespace GameEngine
{
namespace Engine::Renderer
{

// Retained scratch buffers for SampleAnimationPose; the struct lives in the Animation module.
using PoseSampleWorkspace = ::GameEngine::Animation::PoseSampleWorkspace;

/// Sample local transforms and change flags for blending or retargeting. Leaves matrix scratch untouched.
/// channelBones[i] maps channel i to a bone of this skeleton.
void SampleLocalAnimationPose(const SkeletonData& skeleton,
                              const AnimationClip* clip,
                              std::span<const uint32> channelBones,
                              float time,
                              PoseSampleWorkspace& workspace);

/// Sample this rig's clip and write node world matrices and the skin palette when requested.
/// channelBones[i] maps channel i to a bone of this skeleton.
/// Watched bones read workspace.World even when both optional outputs are null.
void SampleAnimationPose(const SkeletonData& skeleton,
                         const AnimationClip* clip,
                         std::span<const uint32> channelBones,
                         float time,
                         std::vector<float>* outNodeWorldMatrices,
                         std::vector<float>* outCompactSkinMatrices,
                         PoseSampleWorkspace& workspace);

/// Wrap a time at or beyond lapEnd into the lap in bounded work. Finite times
/// before lapEnd stay unchanged; non-finite times or invalid laps return lapStart.
/// The double input preserves the fraction when a finite step crosses many laps.
double WrapClipTime(double time, float32 lapStart, float32 lapEnd);

// The clip samplers live in the Animation module, which every reader of a clip can reach (ClipSampling.h).
using ::GameEngine::Animation::SampleMorphWeight;
using ::GameEngine::Animation::SampleBoneChannel;

// Lerp locals in `current` toward `previous` at alpha 0 (previous) .. 1 (current).
// Marks every bone dirty so the skin walk rebuilds. Capacities unchanged.
void BlendLocalPoses(PoseSampleWorkspace& current,
                     const PoseSampleWorkspace& previous,
                     float32 alpha);

// These entry points do not retarget across rigs: they sample a clip onto its
// own skeleton. Cross-rig humanoid retargeting is the GPU-resident pipeline in
// HumanoidRetargetSystem.

} // namespace Engine::Renderer
} // namespace GameEngine
