#pragma once

#include "Physics/PhysicsWorld.h"

#include <cstdint>
#include <memory>

namespace GameEngine::PhysicsECS
{
/// The bodies and colliders the physics systems read in their most recent update, each named by its reader. Each
/// follows the bodies that move or change, so a scene at rest reads 0 in each but WritebackBodiesChecked.
struct PhysicsReadCounts
{
    /// Bodies awake in the physics world at the last writeback.
    uint32 AwakeBodies = 0;
    /// Bodies whose backend pose the last step read to keep their pose before the step.
    uint32 StepPosesRead = 0;
    /// Bodies whose backend pose the last writeback read.
    uint32 WritebackBodiesRead = 0;
    /// Bodies that the last writeback visited to compare them with the pose that it wrote before. At rest these are
    /// the bodies with a body or a character among their ancestors, or with a parent that is not in the world yet.
    uint32 WritebackBodiesChecked = 0;
    /// Bodies checked for one to build in the last frame: by PhysicsInitSystem's update and by each step after it.
    uint32 InitBodiesChecked = 0;
    /// Colliders copied to build a body in the last frame: by PhysicsInitSystem's update and by each step after it.
    uint32 InitCollidersGathered = 0;
};

// Simple singleton service for the physics world.
// This keeps PhysicsECS modular while still providing a globally accessible world instance.
class PhysicsWorldService
{
public:
    // `pool` runs the world's step jobs and must outlive the world. With a null pool, a step runs on
    // the stepping thread only; see Physics::PhysicsWorld.
    static void Initialize(const Physics::PhysicsWorldSettings& settings,
                           JobSystem::WorkStealingThreadPool* pool);
    // Ends every entity event subscription (PhysicsEntityEventCallbacks::ClearAll), then destroys
    // the world.
    static void Shutdown();

    static Physics::PhysicsWorld& Get();
    static Physics::PhysicsWorld* TryGet();
    static bool IsInitialized();

    // The settings used to initialize the current world (or defaults if not initialized).
    static const Physics::PhysicsWorldSettings& GetSettings();

    // Monotonic generation counter for the physics world instance.
    // Increments on Initialize() and Shutdown(). Systems use it to reset the
    // state they cache per physics world, such as body handles.
    static std::uint64_t GetWorldGeneration();

    // Wall-clock cost of the physics steps since the last take, in milliseconds; 0 when no step ran.
    // PhysicsStepSystem adds each step; the editor's Monitors take it once per frame ("Time/Physics").
    static float32 TakeStepMs();
    static void AddStepMs(float32 ms);

    // Entities the most recent writeback updates composed a pose for (WritePhysicsPose); the rest
    // were skipped as unchanged, so a scene at rest reads 0. Bodies are written by
    // PhysicsWritebackSystem, characters by CharacterControllerWritebackSystem; two values, because
    // the two systems may run in the same wave. Read by editor diagnostics (Monitors
    // "Physics/BodiesComposed", "Physics/CharactersComposed"); reset to 0 across world lifetimes.
    static uint32 GetLastBodiesComposed();
    static void SetLastBodiesComposed(uint32 count);
    static uint32 GetLastCharactersComposed();
    static void SetLastCharactersComposed(uint32 count);

    // Kinematic bodies the most recent frame that ran a step gave a velocity toward their Transform;
    // a scene whose kinematic bodies rest reads 0. Read by editor diagnostics (Monitors
    // "Physics/KinematicBodiesMoving"); reset to 0 across world lifetimes.
    static uint32 GetLastKinematicBodiesMoving();
    static void SetLastKinematicBodiesMoving(uint32 count);

    // The bodies and colliders the physics systems read in their most recent update; each system sets its own
    // fields. Read by editor diagnostics (Monitors "Physics/AwakeBodies", "Physics/StepPosesRead",
    // "Physics/WritebackBodiesRead", "Physics/WritebackBodiesChecked", "Physics/InitBodiesChecked",
    // "Physics/InitCollidersGathered"); reset to 0 across world lifetimes.
    static PhysicsReadCounts GetLastReadCounts();
    static void SetLastStepPosesRead(uint32 count);
    static void SetLastWritebackReads(uint32 awakeBodies, uint32 bodiesRead, uint32 bodiesChecked);
    static void SetLastInitReads(uint32 bodiesChecked, uint32 collidersGathered);

private:
    static std::unique_ptr<Physics::PhysicsWorld> s_World;
    static Physics::PhysicsWorldSettings s_Settings;
    static std::uint64_t s_WorldGeneration;
    static float32 s_StepMs;
    static uint32 s_LastBodiesComposed;
    static uint32 s_LastCharactersComposed;
    static uint32 s_LastKinematicBodiesMoving;
    static PhysicsReadCounts s_LastReadCounts;
};

} // namespace GameEngine::PhysicsECS

