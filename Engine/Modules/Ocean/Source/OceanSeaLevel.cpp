#include "Ocean/OceanSeaLevel.h"

#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"

namespace GameEngine::Ocean
{

bool HasOceanWater(ECS::World& world)
{
    if (world.Query<ECS::Read<Components::OceanSurface>>().Count() == 0)
        return false;
    // The default query drops a switched-off renderer and one on an inactive entity; the unqualified
    // IncludeDisabled counts both.
    const bool anyRenderer = world.Query<ECS::Read<Components::OceanRenderer>>().IncludeDisabled().Count() != 0;
    return !anyRenderer || world.Query<ECS::Read<Components::OceanRenderer>>().Count() != 0;
}

} // namespace GameEngine::Ocean
