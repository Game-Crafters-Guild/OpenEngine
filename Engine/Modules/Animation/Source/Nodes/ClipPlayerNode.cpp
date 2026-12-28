#include "Animation/Nodes/ClipPlayerNode.h"

#include "Animation/AnimationEvent.h"
#include "Animation/AnimationPose.h"
#include "Animation/ClipSampling.h"
#include "Animation/EvaluationContext.h"
#include "Animation/RootMotion.h"
#include "Assets/AnimationClip.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <optional>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

namespace GameEngine
{
namespace Animation
{

namespace
{

// The bone that each channel of a clip writes: the bones found on a skeleton, or the stored bones without a skeleton.
struct ChannelTargets
{
    const std::vector<AnimChannel>& Channels;
    const ClipChannelBones* Bones;

    uint32 BoneOf(size_t channel) const { return Bones ? Bones->Bones[channel] : Channels[channel].boneIndex; }
};

// Writes the value of `channel` at `time` to `boneIndex`. A bone past the pose, as UINT32_MAX is, writes nothing.
void SampleChannel(const AnimChannel& channel, uint32_t boneIndex, float time, AnimationPose& pose)
{
    if (channel.path == AnimPath::MorphWeight || boneIndex >= pose.BoneCount || channel.keys.empty())
        return;

    PoseSampleWorkspace::TRS local;
    SampleBoneChannel(channel, time, local);
    if (channel.path == AnimPath::Translation)
        pose.Positions[boneIndex] = Mathematics::Vector3(local.t.x, local.t.y, local.t.z);
    else if (channel.path == AnimPath::Scale)
        pose.Scales[boneIndex] = Mathematics::Vector3(local.s.x, local.s.y, local.s.z);
    else
        pose.Rotations[boneIndex] = Mathematics::Quaternion(local.r);
}

// The place of `time` in a lap of a looping clip.
float WrapToLap(float time, float duration)
{
    const float wrapped = std::fmod(time, duration);
    return wrapped < 0.0f ? wrapped + duration : wrapped;
}

constexpr float kFullTurn = 2.0f * std::numbers::pi_v<float>;

// The way and the turn about up of a root bone in one evaluation.
struct RootStep
{
    // In the root's facing at the start of the evaluation.
    Mathematics::Vector3 Travel;
    // In radians.
    float Turn = 0.0f;
};

// The last channel that writes `bone` on `path` and has keys, as the last one sampled wins; null when there is none.
const AnimChannel* FindChannel(const ChannelTargets& targets, uint32_t bone, AnimPath path)
{
    const AnimChannel* found = nullptr;
    for (size_t i = 0; i < targets.Channels.size(); ++i)
    {
        const AnimChannel& channel = targets.Channels[i];
        if (targets.BoneOf(i) == bone && channel.path == path && !channel.keys.empty())
            found = &channel;
    }
    return found;
}

// The channels of a root bone, read in the model space: the rest of the bones above the root takes its places and turns
// there, so the root turns about the character's up whatever its parents' rests are.
struct RootChannels
{
    uint32_t Bone = 0;
    // Null when the clip has no such channel, or its file turns that part of the root motion off.
    const AnimChannel* Places = nullptr;
    const AnimChannel* Turns = nullptr;
    // The rest turn of the root in the model space.
    Mathematics::Quaternion Rest;
    // Null when the root's parent space is the model space.
    const ParentRest* Above = nullptr;
};

// A turn of the root's own space in the model space.
Mathematics::Quaternion InModel(const RootChannels& root, const Mathematics::Quaternion& turn)
{
    return root.Above ? root.Above->Turn * turn : turn;
}

// The place of the root at `time` in the model space, sampled through `scratch`; the origin with no channel.
Mathematics::Vector3 PlaceAt(const RootChannels& root, float time, AnimationPose& scratch)
{
    if (!root.Places)
        return Mathematics::Vector3();
    SampleChannel(*root.Places, root.Bone, time, scratch);
    const Mathematics::Vector3& place = scratch.Positions[root.Bone];
    return root.Above ? root.Above->Linear.Transform(place) : place;
}

Mathematics::Quaternion TurnOfKey(const AnimKeyframe& key)
{
    return Mathematics::Quaternion(key.rotation[3], key.rotation[0], key.rotation[1], key.rotation[2]);
}

// The turn about up of the root over its rest at `time`, sampled through `scratch`; 0 with no channel.
float FacingAt(const RootChannels& root, float time, AnimationPose& scratch)
{
    if (!root.Turns)
        return 0.0f;
    SampleChannel(*root.Turns, root.Bone, time, scratch);
    return TurnAboutUpOverRest(InModel(root, scratch.Rotations[root.Bone]), root.Rest);
}

// The turn from facing `from` to facing `to`, the short way round.
float TurnBetween(float from, float to)
{
    return std::remainder(to - from, kFullTurn);
}

// The turn about up of the root from `from`, where it faces `facingFrom`, to `to`, where it faces `facingTo`, inside one
// lap. It goes from key to key the short way round, so a span that turns more than half a circle keeps all of it.
float TurnOverKeys(const RootChannels& root, float from, float to, float facingFrom, float facingTo)
{
    float turn = 0.0f;
    float previous = facingFrom;
    if (root.Turns)
    {
        for (const AnimKeyframe& key : root.Turns->keys)
        {
            if (key.time <= from || key.time >= to)
                continue;
            const float facing = TurnAboutUpOverRest(InModel(root, TurnOfKey(key)), root.Rest);
            turn += TurnBetween(previous, facing);
            previous = facing;
        }
    }
    return turn + TurnBetween(previous, facingTo);
}

// `travel` turned by `angle` about up.
Mathematics::Vector3 TurnedTravel(float angle, const Mathematics::Vector3& travel)
{
    if (angle == 0.0f)
        return travel;
    return TurnAboutUp(angle).Rotate(travel);
}

// The sum of `count` laps of `lapTravel`, each lap turned by `lapTurn` more than the lap before it and the first by
// none. The flat part of the sum of turned copies is one copy, turned by half the spread and scaled by a ratio of sines.
Mathematics::Vector3 TravelOfLaps(const Mathematics::Vector3& lapTravel, float lapTurn, float count)
{
    const float halfTurn = 0.5f * lapTurn;
    const float sineOfHalfTurn = std::sin(halfTurn);
    if (std::abs(sineOfHalfTurn) < 1.0e-6f)
        return lapTravel * count;
    const Mathematics::Vector3 flat(lapTravel.x, 0.0f, lapTravel.z);
    const float scale = std::sin(count * halfTurn) / sineOfHalfTurn;
    return TurnedTravel((count - 1.0f) * halfTurn, flat) * scale + Mathematics::Vector3(0.0f, lapTravel.y * count, 0.0f);
}

// The way and the turn of the root from `before` to `now` in the clip, over `laps` lap ends between them. Each part of
// the way is turned into the facing at `before` by the turn up to its own start. It samples through `scratch`, which has
// a row for each bone that a channel writes.
RootStep StepOfRoot(const AnimationClip& clip, const RootChannels& root, float before, float now, float laps,
                    AnimationPose& scratch)
{
    RootStep step;
    const float facingBefore = FacingAt(root, before, scratch);
    const float facingNow = FacingAt(root, now, scratch);
    const Mathematics::Vector3 placeBefore = PlaceAt(root, before, scratch);
    const Mathematics::Vector3 placeNow = PlaceAt(root, now, scratch);
    if (laps == 0.0f)
    {
        step.Travel = TurnedTravel(-facingBefore, placeNow - placeBefore);
        step.Turn = TurnOverKeys(root, before, now, facingBefore, facingNow);
        return step;
    }

    const float duration = clip.GetDuration();
    const float facingAtStart = FacingAt(root, 0.0f, scratch);
    const float facingAtEnd = FacingAt(root, duration, scratch);
    const float lapTurn = TurnOverKeys(root, 0.0f, duration, facingAtStart, facingAtEnd);
    const Mathematics::Vector3 start = PlaceAt(root, 0.0f, scratch);
    const Mathematics::Vector3 end = PlaceAt(root, duration, scratch);
    if (facingBefore == 0.0f && facingNow == 0.0f && facingAtStart == 0.0f && lapTurn == 0.0f)
    {
        step.Travel = (placeNow - placeBefore) + (end - start) * laps;
        return step;
    }

    // To the end of the lap, then the whole laps, then into the last lap; `turned` is the turn since `before`.
    float turned = TurnOverKeys(root, before, duration, facingBefore, facingAtEnd);
    step.Travel = TurnedTravel(-facingBefore, end - placeBefore);
    step.Travel = step.Travel + TurnedTravel(turned - facingAtStart, TravelOfLaps(end - start, lapTurn, laps - 1.0f));
    turned += (laps - 1.0f) * lapTurn;
    step.Travel = step.Travel + TurnedTravel(turned - facingAtStart, placeNow - start);
    step.Turn = turned + TurnOverKeys(root, 0.0f, now, facingAtStart, facingNow);
    return step;
}

// The number of bones that the stored bones of `channels` need.
uint32 StoredBoneCount(const std::vector<AnimChannel>& channels)
{
    uint32 count = 0;
    for (const AnimChannel& channel : channels)
        count = std::max(count, channel.boneIndex + 1u);
    return count;
}

} // anonymous namespace

void ClipPlayerNode::SetClip(std::shared_ptr<AnimationClip> clip)
{
    m_Clip = std::move(clip);
    m_Time = 0.0f;
    if (m_Clip)
        m_ClipGuid = m_Clip->GetGUID();
}

void ClipPlayerNode::SetClipGuid(const GUID& guid)
{
    m_ClipGuid = guid;
}

const GUID& ClipPlayerNode::GetClipGuid() const
{
    return m_ClipGuid;
}

void ClipPlayerNode::SetSpeed(float speed)
{
    m_Speed = std::isfinite(speed) ? speed : 1.0f;
}

void ClipPlayerNode::SetLooping(bool loop)
{
    m_Loop = loop;
}

void ClipPlayerNode::SetTime(float time)
{
    m_Time = time;
}

float ClipPlayerNode::GetTime() const
{
    return m_Time;
}

float ClipPlayerNode::GetDuration() const
{
    if (!m_Clip)
        return 0.0f;
    return m_Clip->GetDuration();
}

float ClipPlayerNode::GetNormalizedTime() const
{
    float duration = GetDuration();
    if (duration <= 0.0f)
        return 0.0f;
    return m_Time / duration;
}

float ClipPlayerNode::GetSpeed() const { return m_Speed; }
bool ClipPlayerNode::GetLooping() const { return m_Loop; }
const std::shared_ptr<AnimationClip>& ClipPlayerNode::GetClip() const { return m_Clip; }

void ClipPlayerNode::BindChannels(const EvaluationContext& ctx)
{
    if (ctx.TargetSkeletonStamp != 0 && m_BoundSkeletonId == ctx.TargetSkeletonId &&
        m_ChannelBones.SkeletonStamp == ctx.TargetSkeletonStamp && m_ChannelBones.ClipStamp == m_Clip->GetChannelsStamp())
        return;
    m_ChannelBones = BindClipChannels(*ctx.TargetSkeleton, *m_Clip);
    m_ChannelBones.SkeletonStamp = ctx.TargetSkeletonStamp;
    m_BoundSkeletonId = ctx.TargetSkeletonId;
}

void ClipPlayerNode::Evaluate(EvaluationContext& ctx, AnimationPose& outPose)
{
    if (!m_Clip)
    {
        outPose.Resize(0);
        return;
    }

    // Advance playback time. Non-finite speed/dt would livelock a
    // subtract-while wrap; fmod is O(1) for huge finite values too.
    const float previousTime = m_Time;
    float dt = std::max(0.0f, ctx.DeltaTime) * std::max(0.0f, m_Speed);
    if (!std::isfinite(dt))
        dt = 0.0f;
    m_Time += dt;
    if (!std::isfinite(m_Time))
        m_Time = 0.0f;

    const float unwrappedTime = m_Time;
    float duration = m_Clip->GetDuration();
    PlaybackStepKind stepKind = PlaybackStepKind::Forward;
    if (duration > 0.0f)
    {
        if (m_Loop)
        {
            // A step that did not move crosses nothing, even sitting on the lap's end.
            if (m_Time >= duration && m_Time != previousTime)
                stepKind = m_Time - std::max(previousTime, 0.0f) >= duration ? PlaybackStepKind::WholeLap
                                                                             : PlaybackStepKind::Wrapped;
            m_Time = WrapToLap(unwrappedTime, duration);
        }
        else if (m_Time > duration)
        {
            m_Time = duration;
        }
    }

    if (ctx.Events && ctx.Weight > 0.0f)
    {
        const PlaybackStep step{previousTime, m_Time, 0.0f, duration, stepKind};
        CollectCrossedEvents(m_Clip->GetEventTrack(), step, *ctx.Events);
    }

    const SkeletonData* skeleton = ctx.TargetSkeleton;
    if (skeleton)
        BindChannels(ctx);
    const ChannelTargets targets{m_Clip->GetChannels(), skeleton ? &m_ChannelBones : nullptr};

    // Every bone starts at the rest of the skeleton that the clip is played on, so a bone that the clip does not key
    // stands at rest, not where another clip or character left it. With no skeleton it starts at the identity. A blend
    // then gets poses of one length.
    outPose.Resize(skeleton ? skeleton->BoneCount : StoredBoneCount(targets.Channels));
    outPose.SetToRest(ctx.StartAtRest ? skeleton : nullptr);
    outPose.RootTravel = Mathematics::Vector3();
    outPose.RootTurn = 0.0f;
    if (ctx.RootBone != EvaluationContext::kNoRootBone && ctx.RootBone < outPose.BoneCount)
    {
        const bool wraps = m_Loop && duration > 0.0f;
        const float travelStart = wraps ? WrapToLap(previousTime, duration) : previousTime;
        const float lapsEnded =
            wraps ? std::round(((unwrappedTime - m_Time) - (previousTime - travelStart)) / duration) : 0.0f;
        // A file that turns a part of the root motion off gives none of that part to the entity. The extractor still
        // takes the root's place and its turn about up out of the pose.
        const std::optional<ClipRootMotion>& declared = m_Clip->GetSettings().RootMotion;
        RootChannels root;
        root.Bone = ctx.RootBone;
        root.Above = ctx.RootParentRest;
        if (!declared || declared->Translation)
            root.Places = FindChannel(targets, root.Bone, AnimPath::Translation);
        if (!declared || declared->Rotation)
            root.Turns = FindChannel(targets, root.Bone, AnimPath::Rotation);
        root.Rest = InModel(root, outPose.Rotations[root.Bone]);
        const RootStep step = StepOfRoot(*m_Clip, root, travelStart, m_Time, lapsEnded, outPose);
        outPose.RootTravel = step.Travel;
        outPose.RootTurn = step.Turn;
    }

    for (size_t i = 0; i < targets.Channels.size(); ++i)
        SampleChannel(targets.Channels[i], targets.BoneOf(i), m_Time, outPose);
}

} // namespace Animation
} // namespace GameEngine
