#pragma once

#include "Engine/Rendering/Playback/PlaybackClock.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <compare>
#include <vector>

namespace GameEngine::Engine::Renderer
{

/// The clocks of one route of one world's playback (PlaybackClock). A clock is shared by every holder of the same
/// lap, speed and mode, so a frame advances K clocks for P parts. The storage is reserved: a frame that makes and
/// frees no clock asks for no memory. Not thread safe: the system that advances the table owns it during its update.
class PlaybackClockTable
{
public:
    static constexpr uint32 kNoClock = UINT32_MAX;

    /// The lap of a clock, in clip seconds. Length is above 0.
    struct Lap
    {
        float32 Start = 0.0f;
        float32 Length = 0.0f;
        float32 End = 0.0f;
    };

    /// The shared Loop clock of `lap` at `speed`, made when no clock has that key. Adds one holder.
    uint32 AcquireLoop(const Lap& lap, float32 speed);
    /// A Clamp clock of `lap` at `speed` that starts at `base`. The holders that ask for the same start before the
    /// clock first advances share it; a later holder gets a clock of its own. Adds one holder.
    uint32 AcquireClamp(const Lap& lap, float32 speed, float32 base);
    /// Sets the speed of `holders` holders of `clock` to `speed` and returns the clock they read after it. When they
    /// are all the holders of the clock, the clock changes its rate in place; otherwise they move to one new clock at
    /// the same place, and the caller moves those holders to it. A clock that changes its rate leaves the intern map.
    uint32 ChangeRate(uint32 clock, uint32 holders, float32 speed);
    /// Removes one holder. A clock with no holder is freed after the next advance, so a reader of the frame in which
    /// it was released can still read it.
    void Release(uint32 clock);

    /// Advances every live clock by `gameplaySeconds` times its speed. A clock whose Base does not move (a speed of 0,
    /// a step of 0, a settled Clamp clock) keeps its AdvanceCount.
    void Advance(float64 gameplaySeconds);

    const PlaybackClock& Get(uint32 clock) const { return m_Clocks[clock]; }
    /// True when `clock` moved Base in the last advance.
    bool MovedInLastAdvance(uint32 clock) const;

    /// Reserves room for `clocks` clocks, so the table asks for no memory until it holds more.
    void Reserve(uint32 clocks);
    /// Frees every clock at once (a world reset).
    void Clear();

    /// The clocks that have a holder, or wait to be freed.
    uint32 GetLiveCount() const { return static_cast<uint32>(m_Live.size()); }
    /// The clocks made and freed since the table was made: a frame that changes no key changes neither.
    uint64 GetMadeCount() const { return m_MadeCount; }
    uint64 GetFreedCount() const { return m_FreedCount; }

private:
    struct Key
    {
        uint32 LapStartBits = 0;
        uint32 LapEndBits = 0;
        uint32 SpeedBits = 0;
        uint32 Mode = 0;
        uint32 StartBits = 0; // Clamp: the start of a clock that has not advanced yet; Loop: 0.
        auto operator<=>(const Key&) const = default;
    };

    // By clock: whether it waits in m_Pending, and the tick of its last release.
    struct ReleaseState
    {
        uint32 ReleasedTick = 0;
        bool Pending = false;
    };

    static Key KeyOf(const Lap& lap, float32 speed, PlaybackClockMode mode, float32 start);
    uint32 Make(const Lap& lap, float32 speed, PlaybackClockMode mode, float32 base);
    uint32 AcquireShared(const Key& key, const Lap& lap, float32 speed, PlaybackClockMode mode, float32 base);
    void Unshare(uint32 clock);
    void FreeNow(uint32 clock);

    std::vector<PlaybackClock> m_Clocks;
    std::vector<Key> m_Keys;               // by clock: the key the clock has in the intern map while it is shared
    std::vector<ReleaseState> m_Releases;  // by clock
    std::vector<uint32> m_FreeClocks;
    std::vector<uint32> m_Live;            // the clocks that Advance visits
    std::vector<uint32> m_Pending;         // released clocks that wait to be freed
    FlatMap<Key, uint32> m_Intern;
    uint32 m_Tick = 0;
    uint64 m_MadeCount = 0;
    uint64 m_FreedCount = 0;
};

} // namespace GameEngine::Engine::Renderer
