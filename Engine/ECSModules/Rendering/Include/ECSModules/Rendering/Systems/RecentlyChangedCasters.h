#pragma once

#include "Types/FunctionRef.h"
#include "Types/Types.h"

#include <span>
#include <vector>

namespace GameEngine::Rendering
{
struct GPUInstance;
}

namespace GameEngine::Engine::Renderer
{

/// The shadow casters of one world that draw with the dynamic class because their rows changed recently.
/// Casters that are still again join the static class together once an interval, with one static change each.
/// It keeps 5 bytes for each GPUScene slot that the world wrote. Every call is serial.
class RecentlyChangedCasters
{
  public:
    /// A caster that is not dynamic by itself draws as dynamic until it is still for this many runs (one a frame).
    /// So a caster that changes more often stays out of the static layers, and does not drop them at each change.
    static constexpr uint32 kRecentlyChangedFrames = 128u;
    /// Casters still for their recent frames join the static class on each run that is a multiple of this, so
    /// the static layers are drawn again once an interval and not once for each caster.
    static constexpr uint32 kJoinIntervalFrames = 4u * kRecentlyChangedFrames;
    /// A caster that leaves the static class within kJoinIntervalFrames of its join doubles its recent frames,
    /// up to this, so a caster that moves every few hundred runs stays dynamic.
    static constexpr uint32 kMaxRecentlyChangedFrames = 8u * kRecentlyChangedFrames;

    /// Sets kInstanceFlagShadowDynamic on a written caster row that is not dynamic by itself and returns true. The
    /// flag is not in the computed flags, so it breaks no continuity. A static caster that keeps every caster input
    /// of `previous` (SameCasterRow; null: a new row or a change outside it) stays static, and the call returns false.
    static bool MarkChanged(Rendering::GPUInstance& row, const Rendering::GPUInstance* previous);

    /// Counts one run. Call once a frame, before the row writes of the frame.
    void NextRun() { ++m_Run; }

    /// How a write reaches its slot: Update writes over the row in the slot, Add writes a row that is new in its slot.
    enum class RowWrite : uint8
    {
        Update,
        Add
    };

    /// Starts the recent frames of the caster in `slot` when `changed` (MarkChanged returned true), else forgets it.
    /// An update over `previous` with `keepsCasterInputs` true keeps the waiting or static state. Call before the write.
    void TrackWrite(uint32 slot, bool changed, const Rendering::GPUInstance& previous, bool keepsCasterInputs,
                    RowWrite write);

    /// On a run that is a multiple of kJoinIntervalFrames, calls `join` for each caster still for its recent
    /// frames whose row in `rows` is a live caster of the world `worldKey16`, with the row and the row without
    /// the flag. The caller writes that row and posts it as a static change. Returns the number of joins.
    uint32 JoinStillCasters(std::span<const Rendering::GPUInstance> rows, uint32 worldKey16,
                            FunctionRef<void(uint32 slot, const Rendering::GPUInstance& row,
                                             const Rendering::GPUInstance& still)>
                                join);

  private:
    // State bits: the caster waits to join, the caster joined at its change run, and the backoff in bits 2-3.
    // The recent frames of a caster are kRecentlyChangedFrames << backoff.
    static constexpr uint8 kWaitsToJoin = 1u;
    static constexpr uint8 kJoined = 2u;
    static constexpr uint32 kBackoffShift = 2u;

    uint32 m_Run = 0;
    std::vector<uint32> m_ChangeRun; // per slot: the run of the last change or join of the caster
    std::vector<uint8> m_State;      // per slot: the state bits
    std::vector<uint32> m_Waiting;   // slots drawn as dynamic only because they changed
};

} // namespace GameEngine::Engine::Renderer
