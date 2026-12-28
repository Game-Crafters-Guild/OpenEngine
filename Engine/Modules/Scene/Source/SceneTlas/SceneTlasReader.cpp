#include "Scene/SceneTlasReader.h"

#include "ECS/World.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TlasInternal.h"

#include <utility>

namespace GameEngine::Scene
{

SceneTlas* SceneTlasReader::Ready(ECS::World& world)
{
    SceneTlas& tlas = GetSceneTlas(world);
    Internal::SceneTlasImpl& impl = *tlas.m_Impl;
    const bool isKept = m_World == world.GetWorldId();
    Follow(world);
    // With no workers the request does its work in this call.
    const JobSystem::WorkStealingThreadPool* pool = world.GetJobSystem();
    const bool worksHere = !pool || pool->IsInlineMode();
    if (!isKept || worksHere)
        tlas.RequestCurrent(world);
    const SceneTlas::Readiness readiness = tlas.CheckRequest(world);
    const bool missedRound = m_MissedRound == impl.ReadRound;
    if (readiness == SceneTlas::Readiness::Ready)
    {
        if (missedRound && impl.ReadersWaiting > 0u)
            --impl.ReadersWaiting;
        m_MissedRound = 0;
        return &tlas;
    }
    if (!missedRound)
    {
        m_MissedRound = impl.ReadRound;
        ++impl.ReadersWaiting;
    }
    return nullptr;
}

void SceneTlasReader::RequestNext(ECS::World& world)
{
    SceneTlas& tlas = GetSceneTlas(world);
    Internal::SceneTlasImpl& impl = *tlas.m_Impl;
    Follow(world);
    if (impl.IsWorkInFlight())
        return;
    // A reader that missed this tree and does not come within a frame is gone.
    if (impl.ReadersWaiting > 0u && std::exchange(m_YieldedRound, impl.ReadRound) != impl.ReadRound)
        return;
    ++impl.ReadRound;
    impl.ReadersWaiting = 0;
    tlas.RequestCurrent(world);
}

void SceneTlasReader::Follow(ECS::World& world)
{
    if (m_World == world.GetWorldId())
        return;
    Stop();
    m_World = world.GetWorldId();
}

} // namespace GameEngine::Scene
