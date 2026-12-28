#include "Engine/Rendering/Playback/PlaybackClockTable.h"

#include "Engine/Rendering/AnimationSampling.h"

#include <algorithm>
#include <bit>
#include <cassert>
#include <cmath>

namespace GameEngine::Engine::Renderer
{

namespace
{

// A released clock stays readable through this many advances after the one that follows its release.
constexpr uint32 kTicksBeforeFree = 2;

Animation::PlaybackStepKind LoopStepKind(const PlaybackClock& clock, float32 from, float32 to)
{
    if (clock.Step >= static_cast<float64>(clock.LapLength))
        return Animation::PlaybackStepKind::WholeLap;
    return to < from ? Animation::PlaybackStepKind::Wrapped : Animation::PlaybackStepKind::Forward;
}

} // namespace

Animation::PlaybackStep CanonicalStep(const PlaybackClock& clock, float32 from, float32 offset)
{
    Animation::PlaybackStep step;
    step.From = from;
    step.To = ClipTime(clock, clock.Base, offset);
    step.LapStart = clock.LapStart;
    step.LapEnd = clock.LapEnd;
    if (clock.Mode == PlaybackClockMode::Loop)
        step.Kind = LoopStepKind(clock, step.From, step.To);
    else if (clock.Settled)
        step.To = clock.LapEnd; // The arrival step ends on the lap's end, so the events on its last frame fire.
    return step;
}

PlaybackClockTable::Key PlaybackClockTable::KeyOf(const Lap& lap, float32 speed, PlaybackClockMode mode, float32 start)
{
    return Key{std::bit_cast<uint32>(lap.Start), std::bit_cast<uint32>(lap.End), std::bit_cast<uint32>(speed),
               static_cast<uint32>(mode), std::bit_cast<uint32>(start)};
}

uint32 PlaybackClockTable::Make(const Lap& lap, float32 speed, PlaybackClockMode mode, float32 base)
{
    uint32 index = kNoClock;
    if (!m_FreeClocks.empty())
    {
        index = m_FreeClocks.back();
        m_FreeClocks.pop_back();
    }
    else
    {
        index = static_cast<uint32>(m_Clocks.size());
        m_Clocks.emplace_back();
        m_Keys.emplace_back();
        m_Releases.emplace_back();
    }
    PlaybackClock& clock = m_Clocks[index];
    clock = PlaybackClock{};
    clock.LapStart = lap.Start;
    clock.LapLength = lap.Length;
    clock.LapEnd = lap.End;
    clock.Speed = speed;
    clock.Mode = mode;
    clock.Base = base;
    clock.BasePrev = base;
    clock.Settled = mode == PlaybackClockMode::Clamp && base >= lap.Length;
    clock.LiveSlot = static_cast<uint32>(m_Live.size());
    m_Live.push_back(index);
    ++m_MadeCount;
    return index;
}

uint32 PlaybackClockTable::AcquireShared(const Key& key, const Lap& lap, float32 speed, PlaybackClockMode mode,
                                         float32 base)
{
    if (const uint32* found = m_Intern.Find(key))
    {
        ++m_Clocks[*found].HolderCount;
        return *found;
    }
    const uint32 index = Make(lap, speed, mode, base);
    m_Clocks[index].Shared = true;
    m_Clocks[index].HolderCount = 1;
    m_Keys[index] = key;
    m_Intern.InsertOrAssign(key, index);
    return index;
}

uint32 PlaybackClockTable::AcquireLoop(const Lap& lap, float32 speed)
{
    return AcquireShared(KeyOf(lap, speed, PlaybackClockMode::Loop, 0.0f), lap, speed, PlaybackClockMode::Loop, 0.0f);
}

uint32 PlaybackClockTable::AcquireClamp(const Lap& lap, float32 speed, float32 base)
{
    return AcquireShared(KeyOf(lap, speed, PlaybackClockMode::Clamp, base), lap, speed, PlaybackClockMode::Clamp,
                         base);
}

void PlaybackClockTable::Unshare(uint32 clock)
{
    PlaybackClock& entry = m_Clocks[clock];
    if (!entry.Shared)
        return;
    m_Intern.Erase(m_Keys[clock]);
    entry.Shared = false;
}

uint32 PlaybackClockTable::ChangeRate(uint32 clock, uint32 holders, float32 speed)
{
    PlaybackClock& entry = m_Clocks[clock];
    if (entry.Speed == speed)
        return clock;
    if (holders >= entry.HolderCount)
    {
        Unshare(clock);
        entry.Speed = speed;
        return clock;
    }
    // The moved holders keep their offsets: the new clock starts at the same place as the old one.
    const PlaybackClock source = entry;
    const uint32 moved = Make(Lap{source.LapStart, source.LapLength, source.LapEnd}, speed, source.Mode, source.Base);
    PlaybackClock& made = m_Clocks[moved];
    made.BasePrev = source.BasePrev;
    made.Step = source.Step;
    made.AdvanceCount = source.AdvanceCount;
    made.AdvancedTick = source.AdvancedTick;
    made.Settled = source.Settled;
    made.HolderCount = holders;
    m_Clocks[clock].HolderCount -= holders;
    return moved;
}

void PlaybackClockTable::Release(uint32 clock)
{
    if (clock == kNoClock)
        return;
    PlaybackClock& entry = m_Clocks[clock];
    assert(entry.HolderCount > 0);
    if (--entry.HolderCount != 0)
        return;
    ReleaseState& release = m_Releases[clock];
    release.ReleasedTick = m_Tick;
    if (!release.Pending)
    {
        release.Pending = true;
        m_Pending.push_back(clock);
    }
}

void PlaybackClockTable::FreeNow(uint32 clock)
{
    Unshare(clock);
    const uint32 slot = m_Clocks[clock].LiveSlot;
    const uint32 last = m_Live.back();
    m_Live[slot] = last;
    m_Clocks[last].LiveSlot = slot;
    m_Live.pop_back();
    m_FreeClocks.push_back(clock);
    ++m_FreedCount;
}

void PlaybackClockTable::Advance(float64 gameplaySeconds)
{
    ++m_Tick;
    // A released clock that found no new holder is freed once a full frame has passed since its release.
    std::erase_if(m_Pending, [this](uint32 clock) {
        ReleaseState& release = m_Releases[clock];
        if (m_Clocks[clock].HolderCount == 0 && m_Tick - release.ReleasedTick < kTicksBeforeFree)
            return false;
        release.Pending = false;
        if (m_Clocks[clock].HolderCount == 0)
            FreeNow(clock);
        return true;
    });

    const float64 frameSeconds = std::isfinite(gameplaySeconds) ? std::max(0.0, gameplaySeconds) : 0.0;
    for (const uint32 index : m_Live)
    {
        PlaybackClock& clock = m_Clocks[index];
        clock.BasePrev = clock.Base;
        clock.Step = frameSeconds * static_cast<float64>(clock.Speed);
        if (clock.Step <= 0.0 || clock.Settled)
        {
            clock.Step = 0.0;
            continue;
        }
        // The sum stays in double, so a step of many laps keeps the fraction the clock started with.
        float64 advanced = static_cast<float64>(clock.Base) + clock.Step;
        float32 base = 0.0f;
        if (clock.Mode == PlaybackClockMode::Loop)
        {
            base = static_cast<float32>(WrapClipTime(advanced, 0.0f, clock.LapLength));
            if (base >= clock.LapLength)
                base = 0.0f; // The wrapped sum rounded up to the lap's length: that place is the lap's start.
        }
        else
        {
            advanced = std::min(advanced, static_cast<float64>(clock.LapLength));
            base = static_cast<float32>(advanced);
            if (base >= clock.LapLength)
            {
                base = clock.LapLength;
                clock.Settled = true;
            }
            // A Clamp clock that moved has holders that started with it: a new holder gets a clock of its own.
            Unshare(index);
        }
        clock.Base = base;
        ++clock.AdvanceCount;
        clock.AdvancedTick = m_Tick;
    }
}

bool PlaybackClockTable::MovedInLastAdvance(uint32 clock) const
{
    return clock != kNoClock && m_Clocks[clock].AdvancedTick == m_Tick && m_Clocks[clock].AdvanceCount != 0;
}

void PlaybackClockTable::Reserve(uint32 clocks)
{
    m_Clocks.reserve(clocks);
    m_Keys.reserve(clocks);
    m_Releases.reserve(clocks);
    m_FreeClocks.reserve(clocks);
    m_Live.reserve(clocks);
    m_Pending.reserve(clocks);
    m_Intern.Reserve(clocks);
}

void PlaybackClockTable::Clear()
{
    m_Clocks.clear();
    m_Keys.clear();
    m_Releases.clear();
    m_FreeClocks.clear();
    m_Live.clear();
    m_Pending.clear();
    m_Intern.Clear();
}

} // namespace GameEngine::Engine::Renderer
