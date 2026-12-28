#pragma once

#include "Animation/AnimGraphNode.h"
#include "Animation/AnimParam.h"
#include "Animation/AnimationPose.h"
#include "Animation/Skeleton/SkeletonData.h"
#include "Types/StringId.h"

#include <cstdint>
#include <limits>
#include <unordered_map>

namespace GameEngine
{
namespace Animation
{

class AnimationEventCollector;
class SkeletonProfile;
class PoseStack;
struct ParentRest;

// Per-Evaluate context passed through the animation graph. Replaces the v1
// `Evaluate(deltaTime, outPose)` signature with one that carries the source
// pose, source/target skeleton metadata, and a thread-local scratch stack.
//
// All pointers are non-owning. Lifetimes are guaranteed by the caller for the
// duration of the Evaluate call tree (typically the ECS animation system).
//
// Source* members are null for graphs that don't retarget. TargetSkeleton is
// set when the host found a SkeletonRef in the Animator subtree; Evaluate
// still runs when it is null (clip/SM nodes do not require it).
struct EvaluationContext
{
    static constexpr uint32_t kNoRootBone = std::numeric_limits<uint32_t>::max();

    const SkeletonProfile*  TargetProfile  = nullptr;
    const SkeletonProfile*  SourceProfile  = nullptr;
    const SkeletonData*     TargetSkeleton = nullptr;
    const SkeletonData*     SourceSkeleton = nullptr;
    // The id and the write stamp of TargetSkeleton in the SkeletonStore. A clip player keeps the bones that it found
    // while both stay the same. With stamp 0 it finds them in each evaluation, which asks for memory each time.
    uint32_t                TargetSkeletonId    = 0;
    uint64_t                TargetSkeletonStamp = 0;
    // False in a layer that adds onto a pose: a bone that a clip does not key is the identity there, which moves
    // nothing, and not the rest of TargetSkeleton.
    bool                    StartAtRest    = true;
    PoseStack*              ScratchStack   = nullptr;
    float                   DeltaTime      = 0.0f;
    const std::unordered_map<::GameEngine::StringId, GraphParam>* Parameters = nullptr;
    // Where the clip players and montage slots under the node being evaluated add the events they cross; null when
    // nothing collects them (an editor preview).
    AnimationEventCollector* Events = nullptr;
    // The share of the graph's output pose that the node being evaluated supplies: 1 at the root, scaled by each
    // blend above it (EvaluateAtWeight). A clip player fires its events only while this is above 0.
    float                   Weight         = 1.0f;
    // The bone whose way and turn the clip players write to AnimationPose::RootTravel and RootTurn, in the skeleton of
    // the node being evaluated; kNoRootBone when nothing reads them.
    uint32_t                RootBone       = kNoRootBone;
    // The rest of the bones above RootBone, which takes its way and turn to the model space; null when its parent
    // space is the model space. Whoever sets RootBone sets it, from a value made once for the skeleton.
    const ParentRest*       RootParentRest = nullptr;
};

// Evaluates `child` into `outPose` for a node whose output takes `weight` of the child's pose, so the child's Weight
// is its parent's times `weight`; restores ctx.Weight after. A child that evaluates nothing gives no root travel or turn.
inline void EvaluateAtWeight(AnimGraphNode& child, EvaluationContext& ctx, float weight, AnimationPose& outPose)
{
    const float parentWeight = ctx.Weight;
    ctx.Weight = parentWeight * weight;
    outPose.RootTravel = Mathematics::Vector3();
    outPose.RootTurn = 0.0f;
    child.Evaluate(ctx, outPose);
    ctx.Weight = parentWeight;
}

} // namespace Animation
} // namespace GameEngine
