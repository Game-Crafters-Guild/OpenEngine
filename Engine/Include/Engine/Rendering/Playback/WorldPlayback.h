#pragma once

#include "Components/Animation/AnimatorRef.h"
#include "ECS/ECS.h"
#include "Engine/Rendering/Playback/PlaybackClockTable.h"
#include "Types/Types.h"

#include <array>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine::Engine::Renderer
{

class ClipStore;

/// The system that advances a part's clocks: AnimationSystem for a clip part, HumanoidRetargetSystem for a part with a
/// HumanoidRetargeterComponent. Each route has its own clock table, so no clock advances twice in a frame.
enum class PlaybackRoute : uint8
{
    Clip,
    Retarget,
};

/// One timeline of a part: the incoming clip, the outgoing clip of a fade, or the fade itself. With no clock the
/// track holds its anchor (a paused part, a clip with no length). On a clock its time is ClipTime at its offset.
struct PlaybackTrack
{
    uint32 Clock = PlaybackClockTable::kNoClock;
    float32 Offset = 0.0f;
    float32 Anchor = 0.0f;     ///< The time at the last re-anchor, in seconds.
    uint32 AnchorAdvance = 0;  ///< The clock's AdvanceCount at the re-anchor: until the clock moves, the time is Anchor.
};

/// The playback that the world's tables hold for one part, and the part's AnimatorRef as they last applied it.
struct PartPlayback
{
    PlaybackRoute Route = PlaybackRoute::Clip;
    bool Frozen = false;           ///< A part that its system did not visit holds its times and reads no clock.
    bool RetargeterClip = false;   ///< The part plays a retargeter's own clip: no AnimatorRef drives it.
    uint32 Visit = 0;              ///< The visit of its route's system that last applied the part.
    float32 ClipDuration = 0.0f;   ///< The length of the incoming clip when the part was bound, in seconds.
    Components::AnimatorRef Applied;
    PlaybackTrack Clip;
    PlaybackTrack PrevClip;
    PlaybackTrack Fade;
};

/// The clip times of a part now, in seconds: the incoming clip, the outgoing clip of a fade and the fade.
struct PartTimes
{
    float32 Clip = 0.0f;
    float32 PrevClip = 0.0f;
    float32 Fade = 0.0f;
};

/// The playback of one world: a clock table per route and the parts that read them. A part's clip time is computed
/// from its clock and its offset, so a steady frame advances the clocks and writes no AnimatorRef. The tables of a
/// world are reached through the world; each is made at the first part and dropped when the world is reset.
class WorldPlayback
{
public:
    /// The playback of `world`, made when missing. A world reset (World::GetLifecycleResetGeneration) clears it.
    static WorldPlayback& Acquire(const ECS::World& world);
    /// The playback of `world`, or null when no part of it was bound yet.
    static WorldPlayback* Find(const ECS::World& world);
    /// Frees the playback that `entity` holds in the world with `worldId`. The remove hook of AnimatorRef calls it.
    static void ReleasePartInWorld(uint64 worldId, ECS::EntityHandle entity);
    /// Frees the part of `entity` in the world with `worldId` when it plays a retargeter's own clip
    /// (PartPlayback::RetargeterClip). The remove hook of HumanoidRetargeterComponent calls it.
    static void ReleaseRetargeterPartInWorld(uint64 worldId, ECS::EntityHandle entity);

    PlaybackClockTable& Clocks(PlaybackRoute route) { return m_Clocks[static_cast<size_t>(route)]; }
    const PlaybackClockTable& Clocks(PlaybackRoute route) const { return m_Clocks[static_cast<size_t>(route)]; }

    /// Starts a visit of the parts of `route`: its system applies each part it plays (Apply), then holds the others
    /// (HoldUnvisited).
    void BeginVisit(PlaybackRoute route);
    /// Holds room for `rows` parts on `route`, the rows that its system visits, and for a clock of each. A part that
    /// gains a clip in a warm world then asks for no memory. The parts of both routes share one store.
    void ReserveParts(PlaybackRoute route, uint32 rows);
    /// Brings the part of `entity` up to `component` on `route` and returns its index: a new part, a new serial or new
    /// anchors bind the clocks from the component's anchors; a new key (clip, flags, section, fade length, clip length
    /// or route) binds them from the times the part has now; a new speed alone changes the rate of the part's clocks
    /// (ChangeRate); an unchanged part is left as it is. `clipDuration` is the length of the incoming clip in seconds.
    uint32 Apply(ECS::EntityHandle entity, const Components::AnimatorRef& component, PlaybackRoute route,
                 float32 clipDuration, ClipStore& clips);
    /// Holds the times of each part of `route` that the visit did not apply (a disabled part, a part with no clip),
    /// so its time does not move until its system plays it again.
    void HoldUnvisited(PlaybackRoute route);
    /// Ends the fade of `part` when its fade clock reached its end: the part reads one clock from then on.
    void ReleaseEndedFade(PartPlayback& part);

    PartPlayback& Part(uint32 index) { return m_Parts[index]; }
    /// The times of the part of `entity` now, when the part applied `component`'s anchors; false otherwise, and then
    /// the component's anchors are the times.
    bool TimesOfComponent(ECS::EntityHandle entity, const Components::AnimatorRef& component, PartTimes& times) const;

    /// The times of `part` now.
    PartTimes TimesOf(const PartPlayback& part) const;
    /// The time of `track` on `route` now.
    float32 TimeOf(const PlaybackTrack& track, PlaybackRoute route) const;
    /// The canonical step of `track` in the last advance of its route's clocks; false when it made none.
    bool StepOf(const PlaybackTrack& track, PlaybackRoute route, Animation::PlaybackStep& step) const;
    /// True while `part` fades from its outgoing clip, with `times` from TimesOf.
    static bool IsBlending(const PartPlayback& part, const PartTimes& times);

private:
    const PartPlayback* FindPart(ECS::EntityHandle entity) const;
    // Frees the part of `entity`; with `retargeterClipOnly`, only when it plays a retargeter's own clip.
    static void ReleaseInWorld(uint64 worldId, ECS::EntityHandle entity, bool retargeterClipOnly);
    void ReleasePart(ECS::EntityHandle entity, bool retargeterClipOnly);
    void LeaveRoute(const PartPlayback& part);
    void ReleaseTracks(PartPlayback& part);
    void BindTracks(PartPlayback& part, const Components::AnimatorRef& state, PartTimes times, PlaybackRoute route,
                    ClipStore& clips);
    // Sets the speed of the clip tracks of `part`: in place on a clock that only the part holds, else on a clock of the
    // part's own, so a later change is in place. The time stays continuous. The fade runs on gameplay seconds.
    void ChangeRate(PartPlayback& part, float32 speed);
    void Hold(PartPlayback& part);
    void ClearAll();

    // A paused part still belongs to its route. A part held by HoldUnvisited rejoins on its next Apply.
    struct RouteVisit
    {
        uint32 Number = 0;
        uint32 Bound = 0;
        uint32 Remaining = 0;
    };

    std::array<PlaybackClockTable, 2> m_Clocks;
    std::array<RouteVisit, 2> m_Visits = {};
    std::array<uint32, 2> m_ReservedRows = {};
    std::vector<PartPlayback> m_Parts;
    std::vector<uint32> m_FreeParts;
    FastHashMap<ECS::EntityHandle, uint32, ECS::EntityHandleHash> m_PartIndex;
    uint64 m_ResetGeneration = 0;
};

} // namespace GameEngine::Engine::Renderer
