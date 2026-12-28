#include "PlayerStartupReadiness.h"

#include "ECS/Entity.h"
#include "ECS/SimulationClock.h"
#include "Engine/Loading/SceneLoadInstantiated.h"
#include "Engine/Loading/SceneLoadRequest.h"

#include <utility>

namespace GameEngine
{

SceneLoadRequest MakeStartupSceneLoadRequest(std::filesystem::path scene,
                                             std::function<void(SceneLoadInstantiated&)> onInstantiated)
{
    // The instantiate runs at a frame boundary. There, Reset keeps only the part of the last frame
    // that is less than a step, so a fixed frame rate gives the same steps from here in every run.
    auto startClockThenNotify = [onInstantiated = std::move(onInstantiated)](SceneLoadInstantiated& instantiated)
    {
        instantiated.World().GetSimulationClock().Reset();
        if (onInstantiated)
            onInstantiated(instantiated);
    };
    return {.Scene = std::move(scene), .OnInstantiated = std::move(startClockThenNotify), .PauseWorldDrawing = true};
}

void PlayerStartupReadiness::Begin()
{
    m_Pending = true;
    m_Frames = 0;
    m_Seconds = 0.0;
}

bool PlayerStartupReadiness::Update(bool sceneLoadsEnded, bool recipesSettled, float64 deltaSeconds)
{
    if (!m_Pending)
        return false;
    ++m_Frames;
    m_Seconds += deltaSeconds;
    if (!sceneLoadsEnded || !recipesSettled)
        return false;
    m_Pending = false;
    return true;
}

bool PlayerStartupReadiness::IsPending() const
{
    return m_Pending;
}

uint32 PlayerStartupReadiness::Frames() const
{
    return m_Frames;
}

float64 PlayerStartupReadiness::Seconds() const
{
    return m_Seconds;
}

} // namespace GameEngine
