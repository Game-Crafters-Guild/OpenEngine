#include "WindECS/WindScriptApi.h"

#include "Engine/Rendering/WindField.h"

namespace GameEngine::WindECS::Script
{

Mathematics::Vector3 SampleNow(ECS::World& world, Mathematics::WorldPosition point)
{
    return Engine::Renderer::WindField::Read(world).SampleNow(point);
}

WindSample SampleMean(ECS::World& world, Mathematics::WorldPosition point)
{
    const Wind::WindSample mean = Engine::Renderer::WindField::Read(world).SampleMean(point);
    return WindSample{mean.Velocity, mean.Gustiness};
}

} // namespace GameEngine::WindECS::Script
