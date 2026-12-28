#pragma once

#include "ECS/Systems.h"
#include "Engine/Rendering/WindFieldPublisher.h"

namespace GameEngine::ECS
{
class SystemScheduleBuilder;
}

namespace GameEngine::WindECS
{

/// Prepare the shared wind field before gameplay and extraction.
class SceneWindSystem : public ECS::ISystem
{
public:
    void Update(ECS::World& world, float32 deltaTime) override;
    const char* GetName() const override { return "SceneWind"; }
    bool RequiresExclusiveUpdate() const override { return true; }

private:
    Engine::Renderer::WindFieldPublisher m_Publisher;
};

void AddWindSystemsToSchedule(ECS::SystemScheduleBuilder& schedule);

} // namespace GameEngine::WindECS
