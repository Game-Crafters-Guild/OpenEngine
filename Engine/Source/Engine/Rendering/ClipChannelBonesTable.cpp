#include "Engine/Rendering/ClipChannelBonesTable.h"

#include "Animation/AnimationClip.h"
#include "ECSModules/Rendering/SkeletonStore.h"

namespace GameEngine
{
namespace Engine::Renderer
{

const Animation::ClipChannelBones& ClipChannelBonesTable::GetOrBind(uint32 skeletonId, uint32 clipIndex,
                                                                    const Animation::SkeletonData& skeleton,
                                                                    const Animation::AnimationClip& clip)
{
    // Read before the names: a write during the build leaves an old stamp, so the next ask binds again.
    const uint64 skeletonStamp = SkeletonStore::Instance().GetSkeletonWriteStamp(skeletonId);
    const uint64 key = (static_cast<uint64>(skeletonId) << 32) | static_cast<uint64>(clipIndex);
    Animation::ClipChannelBones& entry = m_Entries[key];
    if (entry.SkeletonStamp != skeletonStamp || entry.ClipStamp != clip.GetChannelsStamp())
    {
        entry = Animation::BindClipChannels(skeleton, clip);
        entry.SkeletonStamp = skeletonStamp;
        Animation::LogClipChannelBinding(skeletonId, clipIndex, skeleton, clip, entry);
    }
    return entry;
}

bool ClipChannelBonesTable::PlaysDirectly(uint32 targetId, uint32 clipIndex, const Animation::SkeletonData& target,
                                          const Animation::AnimationClip& clip, uint32 sourceId,
                                          const Animation::SkeletonData* source, uint32 hipsBone)
{
    // The stamps are read before the channels and rests: a write during the test leaves an old stamp, so the next ask
    // tests again. One entry per target and clip holds the source it was judged with: a clip that names no model and
    // plays on two characters that hold two sources is judged again on each ask.
    const SkeletonStore& store = SkeletonStore::Instance();
    const uint32 judgedSourceId = source ? sourceId : 0;
    const uint32 judgedHipsBone = source ? hipsBone : UINT32_MAX;
    const uint64 targetStamp = store.GetSkeletonWriteStamp(targetId);
    const uint64 sourceStamp = source ? store.GetSkeletonWriteStamp(sourceId) : 0;
    const uint64 clipStamp = clip.GetChannelsStamp();
    const uint64 key = (static_cast<uint64>(targetId) << 32) | static_cast<uint64>(clipIndex);
    DirectAnswer& answer = m_DirectAnswers[key];
    if (answer.TargetStamp != targetStamp || answer.ClipStamp != clipStamp || answer.SourceId != judgedSourceId ||
        answer.SourceStamp != sourceStamp || answer.HipsBone != judgedHipsBone)
    {
        answer.PlaysDirectly = Animation::FitClipChannels(target, clip).FitsBoneOrder() &&
                               (!source || Animation::HaveSameBonePlaces(target, *source, clip, judgedHipsBone));
        answer.TargetStamp = targetStamp;
        answer.ClipStamp = clipStamp;
        answer.SourceId = judgedSourceId;
        answer.HipsBone = judgedHipsBone;
        answer.SourceStamp = sourceStamp;
    }
    return answer.PlaysDirectly;
}

} // namespace Engine::Renderer
} // namespace GameEngine
