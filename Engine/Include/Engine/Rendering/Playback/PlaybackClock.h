#pragma once

#include "Animation/AnimationEvent.h"
#include "Types/Types.h"

namespace GameEngine::Engine::Renderer
{

/// How a playback clock moves over its lap.
enum class PlaybackClockMode : uint32
{
    Loop,  ///< Wraps at the end of the lap.
    Clamp, ///< Stops at the end of the lap and settles there: a clip played once, or a fade.
};

/// One clock of a world's playback. The parts that play the same lap at the same speed in the same mode read their
/// time from one clock and a phase offset of their own (ClipTime), so a frame advances each clock once and writes no
/// part. Base is the place of the clock in its lap, in clip seconds from LapStart.
struct PlaybackClock
{
    float32 LapStart = 0.0f;  ///< Clip seconds where the lap starts.
    float32 LapLength = 0.0f; ///< Clip seconds; above 0.
    float32 LapEnd = 0.0f;    ///< Clip seconds where the lap ends, as the clip or section gives it.
    float32 Speed = 0.0f;     ///< Clip seconds per gameplay second; 0 or above.
    PlaybackClockMode Mode = PlaybackClockMode::Loop;
    float32 Base = 0.0f;      ///< Loop: [0, LapLength). Clamp: [0, LapLength].
    float32 BasePrev = 0.0f;  ///< Base before the last advance: the start of the canonical step.
    float64 Step = 0.0;       ///< The unwrapped step of the last advance, in clip seconds.
    uint32 AdvanceCount = 0;  ///< The advances that moved Base since the clock was made.
    uint32 AdvancedTick = 0;  ///< The table tick of the last advance that moved Base.
    uint32 HolderCount = 0;   ///< The part tracks that read the clock.
    uint32 LiveSlot = 0;      ///< The index of the clock in the table's list of live clocks.
    bool Shared = false;      ///< In the table's intern map: a new holder of the same key reads it.
    bool Settled = false;     ///< A Clamp clock at the end of its lap: it does not advance again.
};

/// The canonical clip time of a holder at `offset` on `clock` when the clock is at `base`: one float add, a wrap that
/// is exact (the sum is below twice the lap), and one float add. Every route reads the time through this expression.
inline float32 ClipTime(const PlaybackClock& clock, float32 base, float32 offset)
{
    float32 t = base + offset;
    if (clock.Mode == PlaybackClockMode::Loop)
    {
        if (t >= clock.LapLength)
            t -= clock.LapLength;
    }
    else if (t > clock.LapLength)
    {
        t = clock.LapLength;
    }
    return clock.LapStart + t;
}

/// The step of a holder at `offset` on `clock` in its last advance, as Animation::CollectCrossedEvents takes it.
/// `from` is where the step starts: the holder's anchor when the holder re-anchored before that advance, otherwise
/// ClipTime at BasePrev. The kind follows the unwrapped step: WholeLap for a step of a lap or more on a Loop clock.
Animation::PlaybackStep CanonicalStep(const PlaybackClock& clock, float32 from, float32 offset);

} // namespace GameEngine::Engine::Renderer
