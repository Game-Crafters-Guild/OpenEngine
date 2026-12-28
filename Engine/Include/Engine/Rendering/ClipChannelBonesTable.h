#pragma once

#include "Animation/Skeleton/ClipChannelBones.h"
#include "Types/Types.h"

namespace GameEngine
{
namespace Animation
{
struct SkeletonData;
}

namespace Engine::Renderer
{

/// The channel bones of each (skeleton id, clip index) pair that one system samples, and whether the clip plays on the
/// skeleton as it is. A system owns its table and reads it only inside its own update, so the table takes no lock. An
/// entry is made again when the skeleton's write stamp or the clip's channels stamp differs from the ones it was made
/// from: a reload of the model or of the clip file. A skeleton id is never given to another skeleton.
class ClipChannelBonesTable
{
public:
    /// The bones of `clip`'s channels on `skeleton`, bound and logged on the first ask and again after a write of
    /// either. The reference is valid until the next call.
    const Animation::ClipChannelBones& GetOrBind(uint32 skeletonId, uint32 clipIndex,
                                                 const Animation::SkeletonData& skeleton,
                                                 const Animation::AnimationClip& clip);

    /// True when `clip` plays on `target` as it is: Animation::ClipChannelFit::FitsBoneOrder and, with `source` (the
    /// skeleton to compare with), Animation::HaveSameBonePlaces. Judged on the first ask, and again after a write of
    /// the target, the clip or the source, or with another source or hips bone. It binds and logs nothing.
    bool PlaysDirectly(uint32 targetId, uint32 clipIndex, const Animation::SkeletonData& target,
                       const Animation::AnimationClip& clip, uint32 sourceId, const Animation::SkeletonData* source,
                       uint32 hipsBone);

private:
    struct DirectAnswer
    {
        uint64 TargetStamp = 0;
        uint64 ClipStamp = 0;
        uint32 SourceId = 0;
        uint32 HipsBone = UINT32_MAX;
        uint64 SourceStamp = 0;
        bool PlaysDirectly = false;
    };

    FastHashMap<uint64, Animation::ClipChannelBones> m_Entries;
    FastHashMap<uint64, DirectAnswer> m_DirectAnswers;
};

} // namespace Engine::Renderer
} // namespace GameEngine
