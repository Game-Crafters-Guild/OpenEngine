#pragma once

// The SimulationClock script API: what a game's scripts read and set of the world's fixed-step clock.
// Every marked declaration is generated into the C# class SimulationClock; a native script calls the same
// functions.

#include <cstdint>

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::ECS::Script
{

/// The steps the clock began since it started. During a step, the number of that step.
// @ge-script @ge-context @ge-engine-thread
std::uint64_t GetTick(ECS::World& world);

/// The steps this frame runs.
// @ge-script @ge-context @ge-engine-thread
std::uint32_t GetStepsThisFrame(ECS::World& world);

/// The number of the current step in this frame, from 1; 0 before the first step.
// @ge-script @ge-context @ge-engine-thread
std::uint32_t GetStepInFrame(ECS::World& world);

/// The part of a step that the clock holds and this frame does not run, from 0 to 1. Draw a moving
/// object between its pose of the previous step and of the current step by this value.
// @ge-script @ge-context @ge-engine-thread
float GetAlpha(ECS::World& world);

/// The length of one step, in seconds.
// @ge-script @ge-context @ge-engine-thread
double GetFixedDeltaSeconds(ECS::World& world);

/// The most steps one frame runs. A longer frame drops the steps over this cap.
// @ge-script @ge-context @ge-engine-thread
std::uint32_t GetMaxStepsPerFrame(ECS::World& world);

/// The speed of simulated time against the frame time: 1 is real time.
// @ge-script @ge-context @ge-engine-thread
double GetTimeScale(ECS::World& world);

/// True while the game or the editor's Pause button pauses the clock: no step runs and gameplay time
/// stops.
// @ge-script @ge-context @ge-engine-thread
bool IsPaused(ECS::World& world);

/// Sets the length of one step, in seconds. The clock uses it when it next advances, at the start of the
/// system pass: the next frame from a C# system, the same frame from code before the pass.
/// Returns false and keeps the step for a value of 0 or less, or infinite.
// @ge-script @ge-context
bool SetFixedDeltaSeconds(ECS::World& world, double seconds);

/// Sets the most steps one frame runs. A longer frame drops the steps over the cap. The clock uses it when
/// it next advances, at the start of the system pass: the next frame from a C# system, the same frame from
/// code before the pass. Returns false and keeps the cap for 0.
// @ge-script @ge-context
bool SetMaxStepsPerFrame(ECS::World& world, std::uint32_t steps);

/// Sets the speed of simulated time: 1 is real time, 0.5 is slow motion, 0 stops it. The clock uses it when
/// it next advances, at the start of the system pass: the next frame from a C# system, the same frame from
/// code before the pass. Returns false and keeps the scale for a negative or infinite value.
// @ge-script @ge-context
bool SetTimeScale(ECS::World& world, double scale);

/// Pauses the clock for the game: no step runs and gameplay time stops. The time scale stays. The pause
/// starts when the clock next advances, at the start of the system pass: the next frame from a C# system,
/// the same frame from code before the pass. One Resume ends any number of Pause calls.
// @ge-script @ge-context
void Pause(ECS::World& world);

/// Removes the game's pause, however many times Pause was called. The clock runs again when it next
/// advances, at the start of the system pass: the next frame from a C# system, the same frame from code
/// before the pass. The clock stays paused while the editor's Pause button pauses it.
// @ge-script @ge-context
void Resume(ECS::World& world);

} // namespace GameEngine::ECS::Script
