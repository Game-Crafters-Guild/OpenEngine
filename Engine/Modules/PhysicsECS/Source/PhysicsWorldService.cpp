#include "PhysicsECS/PhysicsWorldService.h"

#include "PhysicsECS/PhysicsEntityEventCallbacks.h"

#include "Logger/Logger.h"

#include <utility>

namespace GameEngine::PhysicsECS
{
std::unique_ptr<Physics::PhysicsWorld> PhysicsWorldService::s_World;
Physics::PhysicsWorldSettings PhysicsWorldService::s_Settings{};
std::uint64_t PhysicsWorldService::s_WorldGeneration = 0;
float32 PhysicsWorldService::s_StepMs = 0.0f;
uint32 PhysicsWorldService::s_LastBodiesComposed = 0;
uint32 PhysicsWorldService::s_LastCharactersComposed = 0;
uint32 PhysicsWorldService::s_LastKinematicBodiesMoving = 0;
PhysicsReadCounts PhysicsWorldService::s_LastReadCounts{};

void PhysicsWorldService::Initialize(const Physics::PhysicsWorldSettings& settings,
                                     JobSystem::WorkStealingThreadPool* pool)
{
    if (s_World)
        return;
    s_Settings = settings;
    s_StepMs = 0.0f;
    s_LastBodiesComposed = 0;
    s_LastCharactersComposed = 0;
    s_LastKinematicBodiesMoving = 0;
    s_LastReadCounts = {};
    ++s_WorldGeneration;
    s_World = std::make_unique<Physics::PhysicsWorld>(settings, pool);
    Logger::Log::Info("[PhysicsECS] PhysicsWorld initialized");
}

void PhysicsWorldService::Shutdown()
{
    PhysicsEntityEventCallbacks::ClearAll();
    s_World.reset();
    s_StepMs = 0.0f;
    s_LastBodiesComposed = 0;
    s_LastCharactersComposed = 0;
    s_LastKinematicBodiesMoving = 0;
    s_LastReadCounts = {};
    ++s_WorldGeneration;
    Logger::Log::Info("[PhysicsECS] PhysicsWorld shutdown");
}

Physics::PhysicsWorld& PhysicsWorldService::Get()
{
    return *s_World;
}

Physics::PhysicsWorld* PhysicsWorldService::TryGet()
{
    return s_World.get();
}

bool PhysicsWorldService::IsInitialized()
{
    return s_World != nullptr;
}

const Physics::PhysicsWorldSettings& PhysicsWorldService::GetSettings()
{
    return s_Settings;
}

std::uint64_t PhysicsWorldService::GetWorldGeneration()
{
    return s_WorldGeneration;
}

float32 PhysicsWorldService::TakeStepMs()
{
    return std::exchange(s_StepMs, 0.0f);
}

void PhysicsWorldService::AddStepMs(float32 ms)
{
    s_StepMs += ms;
}

uint32 PhysicsWorldService::GetLastBodiesComposed()
{
    return s_LastBodiesComposed;
}

void PhysicsWorldService::SetLastBodiesComposed(uint32 count)
{
    s_LastBodiesComposed = count;
}

uint32 PhysicsWorldService::GetLastCharactersComposed()
{
    return s_LastCharactersComposed;
}

void PhysicsWorldService::SetLastCharactersComposed(uint32 count)
{
    s_LastCharactersComposed = count;
}

uint32 PhysicsWorldService::GetLastKinematicBodiesMoving()
{
    return s_LastKinematicBodiesMoving;
}

void PhysicsWorldService::SetLastKinematicBodiesMoving(uint32 count)
{
    s_LastKinematicBodiesMoving = count;
}

PhysicsReadCounts PhysicsWorldService::GetLastReadCounts()
{
    return s_LastReadCounts;
}

void PhysicsWorldService::SetLastStepPosesRead(uint32 count)
{
    s_LastReadCounts.StepPosesRead = count;
}

void PhysicsWorldService::SetLastWritebackReads(uint32 awakeBodies, uint32 bodiesRead, uint32 bodiesChecked)
{
    s_LastReadCounts.AwakeBodies = awakeBodies;
    s_LastReadCounts.WritebackBodiesRead = bodiesRead;
    s_LastReadCounts.WritebackBodiesChecked = bodiesChecked;
}

void PhysicsWorldService::SetLastInitReads(uint32 bodiesChecked, uint32 collidersGathered)
{
    s_LastReadCounts.InitBodiesChecked = bodiesChecked;
    s_LastReadCounts.InitCollidersGathered = collidersGathered;
}
} // namespace GameEngine::PhysicsECS
