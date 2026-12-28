#pragma once

#include "ECS/Systems.h"
#include "Types/Types.h"

namespace GameEngine { namespace Engine::Renderer {

// Clears existing collectors and supplies missing ones to active Animators before AnimationGraph runs.
// Inactive Animators retain their storage without accepting events from playing parts.
class AnimationEventCollectorSystem : public ECS::ISystem
{
public:
    const char* GetName() const override { return "AnimationEventCollector"; }
    void Update(ECS::World& world, float32 deltaTime) override;
};

} } // namespace GameEngine::Engine::Renderer
