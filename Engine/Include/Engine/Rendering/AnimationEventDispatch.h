#pragma once

#include "Animation/AnimationEvent.h"

#include <cstdint>
#include <span>

namespace GameEngine::Components
{
struct Animator;
struct AnimatorRef;
struct Parent;
}

namespace GameEngine::ECS
{
class World;
struct EntityHandle;
}

namespace GameEngine::Engine::Renderer
{

/// The events `animator`'s playback fired in the last animation wave, in the order they fired: a graph's in the
/// order it evaluates its clip players and montage slots, the clip path's outgoing clip before its incoming clip.
/// They stay until the next animation wave begins; empty for an animator no wave has reached. Scripts read the same
/// events through AnimatorApi.PollEvents. A system that calls this declares a dependency on "HumanoidRetarget", the last
/// system in the wave that fires events: it then runs after all of them, and never beside a system that creates or
/// fills a collector (AnimationEventCollectorStore takes no lock).
std::span<const Animation::FiredEvent> GetFiredEvents(const Components::Animator& animator);

/// Returns the nearest Animator's collector if the playing part should supply events for this clip.
/// A returning sibling yields if the previous source ticks the same clip at the same speed later in the wave.
Animation::AnimationEventCollector* ClaimClipPlaybackEvents(const ECS::World& world, ECS::EntityHandle entity,
                                                           const Components::AnimatorRef& part);

/// One per runtime during a single AnimationSystem collection. The query already has the part's
/// Animator and Parent. Siblings can share the parent walk, but each clock still makes its own claim.
class ClipEventOwnerCache
{
public:
    /// Pass the optional Animator and Parent from this part's row. Returns null if the part cannot claim the event stream.
    Animation::AnimationEventCollector* Claim(const ECS::World& world, ECS::EntityHandle entity,
                                              const Components::AnimatorRef& part, const Components::Animator* animator,
                                              const Components::Parent* parent);

private:
    uint64_t m_Parent = 0;
    uint64_t m_Collector = 0;
};

} // namespace GameEngine::Engine::Renderer
