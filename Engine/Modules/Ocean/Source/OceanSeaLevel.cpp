#include "Ocean/OceanSeaLevel.h"

#include "Components/OneOfMany.h"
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

ECS::EntityHandle FindSea(ECS::World& world)
{
    if (!HasOceanWater(world))
        return {};
    return Components::FindOneOfMany<Components::OceanSurface>(world).Entity();
}

} // namespace GameEngine::Ocean
