#include "WindECS/WindScriptApi.h"

#include "WindECS/Systems/SceneWindSystem.h"

namespace GameEngine::WindECS::Script
{

Mathematics::Vector3 SampleNow(ECS::World& world, Mathematics::WorldPosition point)
{
    return SceneWindQuery(world).SampleNow(point);
}

WindSample SampleMean(ECS::World& world, Mathematics::WorldPosition point)
{
    const Wind::WindSample mean = SceneWindQuery(world).SampleMean(point);
    return WindSample{mean.Velocity, mean.Gustiness};
}

} // namespace GameEngine::WindECS::Script
