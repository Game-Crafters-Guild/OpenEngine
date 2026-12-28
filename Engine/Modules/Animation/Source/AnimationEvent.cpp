#include "Animation/AnimationEvent.h"

#include <algorithm>
#include <cmath>
#include <type_traits>
#include <utility>

namespace GameEngine
{
namespace Animation
{

namespace
{

// A track event's payload as a fired event holds it: a text payload becomes its StringId.
FiredEvent::Payload ToFiredPayload(const AnimationEvent::Payload& payload)
{
    return std::visit(
        [](const auto& value) -> FiredEvent::Payload {
            using Value = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<Value, std::string>)
                return FiredEvent::Payload(std::in_place_type<StringId>, HashStringId(value));
            else
                return FiredEvent::Payload(std::in_place_type<Value>, value);
        },
        payload);
}

// Adds the events of `events`, which are in time order, at a time from `low` up to `high`, `high` included when
// `includeHigh`, earliest first.
void AddForward(const std::vector<AnimationEvent>& events, float low, float high, bool includeHigh,
                AnimationEventCollector& collector)
{
    const auto first = std::lower_bound(events.begin(), events.end(), low,
                                        [](const AnimationEvent& event, float time) { return event.Time < time; });
    for (auto it = first; it != events.end(); ++it)
    {
        if (it->Time > high || (it->Time == high && !includeHigh))
            break;
        collector.Add(*it);
    }
}

// Adds the events of `events`, which are in time order, at a time above `low` and at or above `floor`, up to `high`
// included, latest first.
void AddBackward(const std::vector<AnimationEvent>& events, float low, float floor, float high,
                 AnimationEventCollector& collector)
{
    auto it = std::upper_bound(events.begin(), events.end(), high,
                               [](float time, const AnimationEvent& event) { return time < event.Time; });
    while (it != events.begin())
    {
        --it;
        if (it->Time <= low || it->Time < floor)
            break;
        collector.Add(*it);
    }
}

} // namespace

void AnimationEventCollector::Clear(bool allowClipPlayback)
{
    m_AllowClipPlayback = allowClipPlayback;
    m_Events.clear();
    m_PolledCount = 0;
    if (m_ClipSource != 0)
        m_PreferredSource = m_ClipSource;
    m_ClipSource = 0;
}

std::string_view FiredEvent::GetName() const
{
    return std::string_view(NameBytes.data(), std::min<size_t>(NameLength, kNameCapacity));
}

void AnimationEventCollector::Add(const AnimationEvent& event)
{
    FiredEvent& fired = m_Events.emplace_back();
    fired.NameId = HashStringId(event.Name);
    fired.Time = event.Time;
    fired.NameLength = static_cast<uint32_t>(event.Name.size());
    std::copy_n(event.Name.data(), std::min(event.Name.size(), FiredEvent::kNameCapacity), fired.NameBytes.data());
    fired.Data = ToFiredPayload(event.Data);
}

const std::vector<FiredEvent>& AnimationEventCollector::GetEvents() const
{
    return m_Events;
}

bool AnimationEventCollector::HasEvents() const
{
    return !m_Events.empty();
}

std::span<const FiredEvent> AnimationEventCollector::GetUnpolledEvents() const
{
    return std::span<const FiredEvent>(m_Events).subspan(m_PolledCount);
}

void AnimationEventCollector::MarkPolled(size_t count)
{
    m_PolledCount = std::min(m_Events.size(), m_PolledCount + count);
}

bool AnimationEventCollector::TryClaimClipPlayback(uint64_t source, uint32_t clipIndex, float speed)
{
    if (!m_AllowClipPlayback || source == 0 || clipIndex == 0 || !std::isfinite(speed) || speed <= 0.0f)
        return false;
    if (m_ClipSource == 0)
    {
        if (m_ClipIndex != clipIndex)
            m_PreferredSource = 0;
        m_ClipIndex = clipIndex;
        m_ClipSpeed = speed;
        m_ClipEventsBegin = m_Events.size();
    }
    else
    {
        if (source != m_PreferredSource || source == m_ClipSource || clipIndex != m_ClipIndex ||
            speed != m_ClipSpeed || m_PolledCount > m_ClipEventsBegin)
            return false;
        // The graph runs before the clip parts. Keep its events when the continuing clock takes over.
        m_Events.resize(m_ClipEventsBegin);
    }
    m_ClipSource = source;
    return true;
}

void AnimationEventTrack::AddEvent(const AnimationEvent& event)
{
    const auto position = std::upper_bound(m_Events.begin(), m_Events.end(), event.Time,
                                           [](float time, const AnimationEvent& other) { return time < other.Time; });
    m_Events.insert(position, event);
}

const std::vector<AnimationEvent>& AnimationEventTrack::GetEvents() const
{
    return m_Events;
}

void CollectCrossedEvents(const AnimationEventTrack& track, const PlaybackStep& step,
                          AnimationEventCollector& collector)
{
    const std::vector<AnimationEvent>& events = track.GetEvents();
    if (events.empty() || !(step.LapEnd > step.LapStart))
        return;

    switch (step.Kind)
    {
    case PlaybackStepKind::Forward:
        if (!(step.To > step.From))
            return;
        if (step.To >= step.LapEnd)
        {
            if (step.From < step.LapEnd)
                AddForward(events, std::max(step.From, step.LapStart), step.LapEnd, true, collector);
            return;
        }
        AddForward(events, std::max(step.From, step.LapStart), step.To, false, collector);
        return;
    case PlaybackStepKind::Wrapped:
    {
        // Less than a lap lands before it started; the head stops there too, so a frame that rounds to a whole lap
        // in float cannot fire an event twice.
        const float from = std::max(step.From, step.LapStart);
        AddForward(events, from, step.LapEnd, true, collector);
        AddForward(events, step.LapStart, std::min({step.To, from, step.LapEnd}), false, collector);
        return;
    }
    case PlaybackStepKind::WholeLap:
    {
        const float from = std::clamp(step.From, step.LapStart, step.LapEnd);
        AddForward(events, from, step.LapEnd, true, collector);
        AddForward(events, step.LapStart, from, false, collector);
        return;
    }
    case PlaybackStepKind::Backward:
        if (!(step.To < step.From))
            return;
        AddBackward(events, step.To, step.LapStart, std::min(step.From, step.LapEnd), collector);
        return;
    }
}

} // namespace Animation
} // namespace GameEngine
