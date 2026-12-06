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

} // namespace Engine::Renderer
} // namespace GameEngine
