#pragma once

#include <optional>

namespace GameEngine::Time
{

// The engine's canonical per-frame delta time, in seconds. Stamped once per
// frame by the application loop, so any subsystem or user script can query the
// current frame's delta without threading it through call chains. Non-negative.
//
// Reports the deterministic step instead of the measured delta whenever one is
// set (see SetDeterministicStep) — e.g. a fixed 1/60 during editor UI replay so
// golden screenshots are reproducible.
//
// No pause and no time scale changes it, and a long frame counts whole, with no
// maximum. The running time that goes with it is GetCumulativeRealSeconds.
//
// Thread-safety: readable from any thread; refreshed once per frame on the main
// thread before subsystem updates run.
float GetDeltaTime();

// The seconds that the shown world has advanced: the clock of all that is part of the world (wind, clouds, water, fog
// noise, film grain). RenderingLoop::Update advances it by the frame's step times the rate of that world's
// SimulationClock, so code that runs before that update reads the last frame's value, as with the simulation clock.
// Not for game state, which uses the tick: this sum counts from the start of the process, and no load or save sets it.
double GetCumulativeSeconds();

// The same sum at a rate of 1, for what goes on in a paused world: a menu, the UI, and a change that follows the camera
// (the LOD crossfade, the sky light's share and bake height). On the clock of the world, a fade that starts in a pause
// does not end before the pause does. The pair is ECS::SystemTime's Gameplay and Real.
double GetCumulativeRealSeconds();

// The frame's step in both sums is the pinned deterministic step exactly, else the measured delta up to
// SimulationClock::kMaxFrameDeltaSeconds, so a long hitch does not jump an animation. The sums outlive every renderer.
// Readable from any thread; the main thread writes them.

// Force GetDeltaTime() to report a fixed step regardless of real frame timing.
// Pass a value (e.g. 1.0f/60.0f) to pin the cadence for deterministic runs
// (editor UI replay, golden screenshots); pass std::nullopt to resume reporting
// the measured per-frame delta. Tooling/editor use, not gameplay.
void SetDeterministicStep(std::optional<float> stepSeconds);

namespace Detail
{
// Engine-internal: the application loop stamps the measured per-frame delta once
// per frame (negative inputs are clamped to zero) and advances the real clock. Gameplay/user
// code should read GetDeltaTime() instead of calling this.
void SetFrameDeltaTime(float deltaSeconds);

// Engine-internal: advances the animation clock by the stamped frame's step times `worldRate`. The step is used up: a
// second call in the same frame adds nothing. The step of a frame that never calls this is dropped.
void AdvanceAnimationClock(double worldRate);
} // namespace Detail

} // namespace GameEngine::Time
