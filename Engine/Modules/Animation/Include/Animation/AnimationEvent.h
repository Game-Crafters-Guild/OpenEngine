#pragma once

#include "Types/StringId.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace GameEngine
{
namespace Animation
{

// A single event marker on a clip timeline.
// Events fire when playback crosses their time during a frame.
struct AnimationEvent
{
    float Time = 0.0f;
    std::string Name;

    using Payload = std::variant<std::monostate, float, int32_t, bool, std::string>;
    Payload Data;
};

// An event that fired during a frame's animation wave: a fixed record that asks for no memory. It holds a copy of
// what it reads, so it outlives a reload that replaces the clip or montage whose track held the event.
struct FiredEvent
{
    static constexpr size_t kNameCapacity = 64;

    // The event's payload; a text payload is held by its StringId.
    using Payload = std::variant<std::monostate, float, int32_t, bool, StringId>;

    // The StringId of the whole name.
    StringId NameId = 0;
    float Time = 0.0f;
    // The length of the whole name in bytes.
    uint32_t NameLength = 0;
    // The first min(NameLength, kNameCapacity) bytes of the name, with no NUL terminator.
    std::array<char, kNameCapacity> NameBytes{};
    Payload Data;

    // The name, cut to its first kNameCapacity bytes.
    std::string_view GetName() const;
};

// The events one animator's playback fired during a frame's animation wave, in the order they fired. The wave
// clears it before any playback runs; engine systems read it after the wave, and scripts poll it through the
// scripting ABI, each event once.
class AnimationEventCollector
{
public:
    // Starts a wave with no events or polls. A disabled owner refuses clip claims from parts that still play.
    void Clear(bool allowClipPlayback = true);
    void Add(const AnimationEvent& event);
    const std::vector<FiredEvent>& GetEvents() const;
    bool HasEvents() const;

    // The events fired since the last Clear that no script has polled yet, in the order they fired.
    std::span<const FiredEvent> GetUnpolledEvents() const;
    // Marks the first `count` of GetUnpolledEvents() polled; a larger count marks them all.
    void MarkPolled(size_t count);

    // The first advancing part supplies events unless the previous source ticks the same clip at the same
    // speed later in the wave. That source replaces only the provisional clip events. The source handle
    // includes its version. Poll only after all the parts have ticked.
    bool TryClaimClipPlayback(uint64_t source, uint32_t clipIndex, float speed);

private:
    std::vector<FiredEvent> m_Events;
    size_t m_PolledCount = 0;
    size_t m_ClipEventsBegin = 0;
    uint64_t m_PreferredSource = 0;
    uint64_t m_ClipSource = 0;
    uint32_t m_ClipIndex = 0;
    float m_ClipSpeed = 0.0f;
    bool m_AllowClipPlayback = true;
};

// The events of a timeline, in seconds, in time order: a clip's (AnimationClip::GetEventTrack) or a montage's
// (AnimationMontage::GetEventTrack).
class AnimationEventTrack
{
public:
    // Inserts `event` after every event at or before its time, so events at one time keep the order they were added.
    void AddEvent(const AnimationEvent& event);
    const std::vector<AnimationEvent>& GetEvents() const;

private:
    std::vector<AnimationEvent> m_Events;
};

// How playback moved over a timeline in one frame.
enum class PlaybackStepKind : uint8_t
{
    Forward,  // From up to To within one lap.
    Wrapped,  // From up past LapEnd, then from LapStart up to To, less than a lap in all (a looping clip or section).
    WholeLap, // From up past LapEnd and round a whole lap or more, to To.
    Backward, // From down to To (a montage at a negative play rate); it never wraps.
};

// One frame of playback over a timeline whose lap runs from LapStart to LapEnd, in seconds. A seek is not a step: a
// step starts where the frame's playback started, after any seek.
struct PlaybackStep
{
    float From = 0.0f;
    float To = 0.0f;
    float LapStart = 0.0f;
    float LapEnd = 0.0f;
    PlaybackStepKind Kind = PlaybackStepKind::Forward;
};

// Adds to `collector` the events of `track` that `step` crosses, each once, in the order playback reaches them:
// - Forward: the events in [From, To), and, when the step reaches LapEnd from before it, the events in [From, LapEnd]
//   (a clip that does not loop stops at its end, and the events on its last frame fire on arrival);
// - Wrapped: the events in [From, LapEnd], then those in [LapStart, To);
// - WholeLap: the events in [From, LapEnd], then those in [LapStart, From): every event of the lap once, however many
//   laps the frame spanned;
// - Backward: the events in (To, From], latest first.
// Only events inside [LapStart, LapEnd] fire, a step that does not move fires nothing, and neither does a lap of no
// length.
void CollectCrossedEvents(const AnimationEventTrack& track, const PlaybackStep& step,
                          AnimationEventCollector& collector);

} // namespace Animation
} // namespace GameEngine
