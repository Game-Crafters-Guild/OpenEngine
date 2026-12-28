#include "Engine/Rendering/Playback/WorldPlayback.h"

#include "Assets/AnimationClip.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "ECS/ECSTemplates.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/MatrixOps.h"
#include "Types/FlatMap.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <mutex>

namespace GameEngine::Engine::Renderer
{

namespace
{

// The playback of the worlds by world id. A world id is never used again, so a key names one world. The lock covers
// only the map: the system that advances a world's playback finds it once per update.
struct WorldPlaybacks
{
    std::mutex Mutex;
    FlatMap<uint64, std::unique_ptr<WorldPlayback>> Worlds;
};

WorldPlaybacks& GetWorldPlaybacks()
{
    static WorldPlaybacks playbacks;
    return playbacks;
}

float32 SanitizedSpeed(float32 speed)
{
    return std::isfinite(speed) ? std::max(0.0f, speed) : 0.0f;
}

using Mathematics::SameBits;

// The fields that choose a part's clocks, but the speed. A change of any of them binds the part again from the times
// it has now; a change of the speed alone changes the rate of its clocks.
bool SameKeyButSpeed(const Components::AnimatorRef& a, const Components::AnimatorRef& b)
{
    return a.ClipIndex == b.ClipIndex && a.PrevClipIndex == b.PrevClipIndex && a.Flags == b.Flags &&
           SameBits(a.BlendDuration, b.BlendDuration) && SameBits(a.SectionStart, b.SectionStart) &&
           SameBits(a.SectionEnd, b.SectionEnd);
}

// The fields that a re-anchor writes. A change of any of them binds the part again from the component's anchors.
bool SameAnchors(const Components::AnimatorRef& a, const Components::AnimatorRef& b)
{
    return a.PlaybackSerial == b.PlaybackSerial && SameBits(a.AnchorTime, b.AnchorTime) &&
           SameBits(a.PrevAnchorTime, b.PrevAnchorTime) && SameBits(a.BlendAnchor, b.BlendAnchor);
}

// The lap of a clip of `duration` seconds as the part plays it: the section when one plays, else the whole clip.
// Matches the section rule of the clip time: a section with no length plays the whole clip.
PlaybackClockTable::Lap LapOf(float32 duration, bool section, float32 sectionStart, float32 sectionEnd)
{
    if (section && sectionEnd > sectionStart)
    {
        const float32 start = std::clamp(sectionStart, 0.0f, duration);
        const float32 end = std::clamp(sectionEnd, start, duration);
        return PlaybackClockTable::Lap{start, end - start, end};
    }
    return PlaybackClockTable::Lap{0.0f, duration, duration};
}

// Binds `track` to the clock of a clip lap at `time`: a Loop clock shared by the lap and speed with the track's phase
// as its offset, or a Clamp clock that starts at the track's place in the lap. With no lap the track holds `time`.
void BindClipTrack(PlaybackTrack& track, PlaybackClockTable& clocks, const PlaybackClockTable::Lap& lap, bool loop,
                   float32 speed, float32 time)
{
    track = PlaybackTrack{};
    track.Anchor = Math::FiniteOr(time, 0.0f);
    if (!(lap.Length > 0.0f) || !std::isfinite(lap.Length))
        return;
    // A time before the lap starts at the lap's start; a looping time past the lap's end wraps into it.
    double place = std::max(static_cast<double>(track.Anchor), static_cast<double>(lap.Start));
    if (loop)
    {
        place = WrapClipTime(place, lap.Start, lap.End);
        track.Anchor = static_cast<float32>(place);
        track.Clock = clocks.AcquireLoop(lap, speed);
        const PlaybackClock& clock = clocks.Get(track.Clock);
        float32 offset = static_cast<float32>(place - lap.Start) - clock.Base;
        if (offset < 0.0f)
            offset += lap.Length;
        track.Offset = offset < lap.Length ? offset : 0.0f;
    }
    else
    {
        place = std::min(place, static_cast<double>(lap.End));
        track.Anchor = static_cast<float32>(place);
        track.Clock = clocks.AcquireClamp(lap, speed, static_cast<float32>(place - lap.Start));
    }
    track.AnchorAdvance = clocks.Get(track.Clock).AdvanceCount;
}

} // namespace

WorldPlayback& WorldPlayback::Acquire(const ECS::World& world)
{
    WorldPlaybacks& playbacks = GetWorldPlaybacks();
    WorldPlayback* playback = nullptr;
    {
        std::lock_guard lock(playbacks.Mutex);
        std::unique_ptr<WorldPlayback>* found = playbacks.Worlds.Find(world.GetWorldId());
        if (found == nullptr)
        {
            found = &playbacks.Worlds.InsertOrAssign(world.GetWorldId(), std::make_unique<WorldPlayback>());
            (*found)->m_ResetGeneration = world.GetLifecycleResetGeneration();
        }
        playback = found->get();
    }
    if (playback->m_ResetGeneration != world.GetLifecycleResetGeneration())
    {
        playback->ClearAll();
        playback->m_ResetGeneration = world.GetLifecycleResetGeneration();
    }
    return *playback;
}

WorldPlayback* WorldPlayback::Find(const ECS::World& world)
{
    WorldPlaybacks& playbacks = GetWorldPlaybacks();
    std::lock_guard lock(playbacks.Mutex);
    std::unique_ptr<WorldPlayback>* found = playbacks.Worlds.Find(world.GetWorldId());
    if (found == nullptr || (*found)->m_ResetGeneration != world.GetLifecycleResetGeneration())
        return nullptr;
    return found->get();
}

void WorldPlayback::ReleasePartInWorld(uint64 worldId, ECS::EntityHandle entity)
{
    ReleaseInWorld(worldId, entity, false);
}

void WorldPlayback::ReleaseRetargeterPartInWorld(uint64 worldId, ECS::EntityHandle entity)
{
    ReleaseInWorld(worldId, entity, true);
}

void WorldPlayback::ReleaseInWorld(uint64 worldId, ECS::EntityHandle entity, bool retargeterClipOnly)
{
    WorldPlaybacks& playbacks = GetWorldPlaybacks();
    std::lock_guard lock(playbacks.Mutex);
    std::unique_ptr<WorldPlayback>* found = playbacks.Worlds.Find(worldId);
    if (found == nullptr)
        return;
    (*found)->ReleasePart(entity, retargeterClipOnly);
    if ((*found)->m_PartIndex.empty())
        playbacks.Worlds.Erase(worldId);
}

const PartPlayback* WorldPlayback::FindPart(ECS::EntityHandle entity) const
{
    const auto found = m_PartIndex.find(entity);
    return found != m_PartIndex.end() ? &m_Parts[found->second] : nullptr;
}

void WorldPlayback::BeginVisit(PlaybackRoute route)
{
    RouteVisit& visit = m_Visits[static_cast<size_t>(route)];
    ++visit.Number;
    visit.Remaining = visit.Bound;
}

void WorldPlayback::LeaveRoute(const PartPlayback& part)
{
    if (part.Frozen)
        return;
    RouteVisit& visit = m_Visits[static_cast<size_t>(part.Route)];
    --visit.Bound;
    if (part.Visit != visit.Number)
        --visit.Remaining;
}

void WorldPlayback::ReserveParts(PlaybackRoute route, uint32 rows)
{
    m_ReservedRows[static_cast<size_t>(route)] = rows;
    const size_t parts = static_cast<size_t>(m_ReservedRows[0]) + m_ReservedRows[1];
    m_Parts.reserve(parts);
    m_FreeParts.reserve(parts);
    m_PartIndex.reserve(parts);
    Clocks(route).Reserve(rows);
}

void WorldPlayback::ReleaseTracks(PartPlayback& part)
{
    PlaybackClockTable& clocks = Clocks(part.Route);
    for (PlaybackTrack* track : {&part.Clip, &part.PrevClip, &part.Fade})
    {
        clocks.Release(track->Clock);
        track->Clock = PlaybackClockTable::kNoClock;
    }
}

void WorldPlayback::ReleasePart(ECS::EntityHandle entity, bool retargeterClipOnly)
{
    const auto found = m_PartIndex.find(entity);
    if (found == m_PartIndex.end() || (retargeterClipOnly && !m_Parts[found->second].RetargeterClip))
        return;
    LeaveRoute(m_Parts[found->second]);
    ReleaseTracks(m_Parts[found->second]);
    m_FreeParts.push_back(found->second);
    m_PartIndex.erase(found);
}

void WorldPlayback::ClearAll()
{
    for (PlaybackClockTable& clocks : m_Clocks)
        clocks.Clear();
    m_Parts.clear();
    m_FreeParts.clear();
    m_PartIndex.clear();
    m_Visits = {};
}

void WorldPlayback::BindTracks(PartPlayback& part, const Components::AnimatorRef& state, PartTimes times,
                               PlaybackRoute route, ClipStore& clips)
{
    ReleaseTracks(part);
    part.Route = route;
    part.Frozen = false;
    part.Clip = PlaybackTrack{};
    part.Clip.Anchor = Math::FiniteOr(times.Clip, 0.0f);
    part.PrevClip = PlaybackTrack{};
    part.PrevClip.Anchor = Math::FiniteOr(times.PrevClip, 0.0f);
    part.Fade = PlaybackTrack{};
    part.Fade.Anchor = Math::FiniteOr(times.Fade, 0.0f);
    // A paused part holds every time, the fade too.
    if (state.IsPaused())
        return;

    PlaybackClockTable& clocks = Clocks(route);
    const float32 speed = SanitizedSpeed(state.Speed);
    if (const SharedPtr<AnimationClip> clip = clips.Get(state.ClipIndex))
    {
        const float32 duration = clip->GetDuration();
        if (std::isfinite(duration) && duration > 0.0f)
        {
            BindClipTrack(part.Clip, clocks,
                          LapOf(duration, state.IsSectionPlayback(), state.SectionStart, state.SectionEnd),
                          state.IsLooping(), speed, times.Clip);
        }
    }

    const bool blending = state.PrevClipIndex != 0 && state.BlendDuration > 0.0f && part.Fade.Anchor >= 0.0f &&
                          part.Fade.Anchor < state.BlendDuration;
    if (!blending)
        return;
    // The fade runs on gameplay seconds: a Clamp clock of the fade's length at speed 1.
    const PlaybackClockTable::Lap fadeLap{0.0f, state.BlendDuration, state.BlendDuration};
    BindClipTrack(part.Fade, clocks, fadeLap, false, 1.0f, part.Fade.Anchor);
    if (const SharedPtr<AnimationClip> previous = clips.Get(state.PrevClipIndex))
    {
        const float32 duration = previous->GetDuration();
        if (std::isfinite(duration) && duration > 0.0f)
        {
            // The outgoing clip plays its whole clip by its own loop flag: a clip played once holds its end pose.
            BindClipTrack(part.PrevClip, clocks, LapOf(duration, false, 0.0f, 0.0f), state.IsPrevLooping(), speed,
                          times.PrevClip);
        }
    }
}

uint32 WorldPlayback::Apply(ECS::EntityHandle entity, const Components::AnimatorRef& component, PlaybackRoute route,
                            float32 clipDuration, ClipStore& clips)
{
    RouteVisit& visit = m_Visits[static_cast<size_t>(route)];
    const PartTimes componentTimes{component.AnchorTime, component.PrevAnchorTime, component.BlendAnchor};
    uint32 index = 0;
    const auto found = m_PartIndex.find(entity);
    if (found == m_PartIndex.end())
    {
        if (!m_FreeParts.empty())
        {
            index = m_FreeParts.back();
            m_FreeParts.pop_back();
            m_Parts[index] = PartPlayback{};
        }
        else
        {
            index = static_cast<uint32>(m_Parts.size());
            m_Parts.emplace_back();
        }
        m_PartIndex.emplace(entity, index);
        ++visit.Bound;
        BindTracks(m_Parts[index], component, componentTimes, route, clips);
    }
    else
    {
        index = found->second;
        PartPlayback& part = m_Parts[index];
        const bool joins = part.Frozen || part.Route != route;
        if (joins)
        {
            LeaveRoute(part);
            ++visit.Bound;
        }
        else if (part.Visit != visit.Number)
            --visit.Remaining;

        if (!SameAnchors(part.Applied, component))
            BindTracks(part, component, componentTimes, route, clips);
        else if (joins || !SameKeyButSpeed(part.Applied, component) ||
                 !SameBits(part.ClipDuration, clipDuration))
            BindTracks(part, component, TimesOf(part), route, clips);
        else if (!SameBits(part.Applied.Speed, component.Speed))
            ChangeRate(part, component.Speed);
    }
    PartPlayback& part = m_Parts[index];
    part.Applied = component;
    part.ClipDuration = clipDuration;
    part.Visit = visit.Number;
    return index;
}

void WorldPlayback::ChangeRate(PartPlayback& part, float32 speed)
{
    PlaybackClockTable& clocks = Clocks(part.Route);
    const float32 sanitized = SanitizedSpeed(speed);
    // Two clips of one length share a clock: the part holds it twice.
    if (part.Clip.Clock != PlaybackClockTable::kNoClock && part.Clip.Clock == part.PrevClip.Clock)
    {
        part.Clip.Clock = clocks.ChangeRate(part.Clip.Clock, 2, sanitized);
        part.PrevClip.Clock = part.Clip.Clock;
        return;
    }
    for (PlaybackTrack* track : {&part.Clip, &part.PrevClip})
    {
        if (track->Clock != PlaybackClockTable::kNoClock)
            track->Clock = clocks.ChangeRate(track->Clock, 1, sanitized);
    }
}

void WorldPlayback::Hold(PartPlayback& part)
{
    const PartTimes times = TimesOf(part);
    ReleaseTracks(part);
    part.Clip.Anchor = times.Clip;
    part.PrevClip.Anchor = times.PrevClip;
    part.Fade.Anchor = times.Fade;
    part.Frozen = true;
}

void WorldPlayback::HoldUnvisited(PlaybackRoute route)
{
    const RouteVisit& visit = m_Visits[static_cast<size_t>(route)];
    if (visit.Remaining == 0)
        return;
    for (const auto& [entity, index] : m_PartIndex)
    {
        PartPlayback& part = m_Parts[index];
        if (part.Route == route && part.Visit != visit.Number && !part.Frozen)
        {
            LeaveRoute(part);
            Hold(part);
            if (visit.Remaining == 0)
                return;
        }
    }
}

void WorldPlayback::ReleaseEndedFade(PartPlayback& part)
{
    if (part.Fade.Clock == PlaybackClockTable::kNoClock || !Clocks(part.Route).Get(part.Fade.Clock).Settled)
        return;
    PlaybackClockTable& clocks = Clocks(part.Route);
    part.PrevClip.Anchor = TimeOf(part.PrevClip, part.Route);
    part.Fade.Anchor = TimeOf(part.Fade, part.Route);
    clocks.Release(part.PrevClip.Clock);
    clocks.Release(part.Fade.Clock);
    part.PrevClip.Clock = PlaybackClockTable::kNoClock;
    part.Fade.Clock = PlaybackClockTable::kNoClock;
}

bool WorldPlayback::TimesOfComponent(ECS::EntityHandle entity, const Components::AnimatorRef& component,
                                     PartTimes& times) const
{
    const PartPlayback* part = FindPart(entity);
    if (part == nullptr || !SameAnchors(part->Applied, component))
        return false;
    times = TimesOf(*part);
    return true;
}

float32 WorldPlayback::TimeOf(const PlaybackTrack& track, PlaybackRoute route) const
{
    if (track.Clock == PlaybackClockTable::kNoClock)
        return track.Anchor;
    const PlaybackClock& clock = Clocks(route).Get(track.Clock);
    if (clock.AdvanceCount == track.AnchorAdvance)
        return track.Anchor;
    return ClipTime(clock, clock.Base, track.Offset);
}

PartTimes WorldPlayback::TimesOf(const PartPlayback& part) const
{
    return PartTimes{TimeOf(part.Clip, part.Route), TimeOf(part.PrevClip, part.Route), TimeOf(part.Fade, part.Route)};
}

bool WorldPlayback::StepOf(const PlaybackTrack& track, PlaybackRoute route, Animation::PlaybackStep& step) const
{
    const PlaybackClockTable& clocks = Clocks(route);
    if (!clocks.MovedInLastAdvance(track.Clock))
        return false;
    const PlaybackClock& clock = clocks.Get(track.Clock);
    // The first move after a re-anchor starts at the anchor; a seek itself is not a step.
    const float32 from = clock.AdvanceCount == track.AnchorAdvance + 1u
        ? track.Anchor
        : ClipTime(clock, clock.BasePrev, track.Offset);
    step = CanonicalStep(clock, from, track.Offset);
    return true;
}

bool WorldPlayback::IsBlending(const PartPlayback& part, const PartTimes& times)
{
    const Components::AnimatorRef& state = part.Applied;
    return state.PrevClipIndex != 0 && state.BlendDuration > 0.0f && times.Fade < state.BlendDuration;
}

} // namespace GameEngine::Engine::Renderer
