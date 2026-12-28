#include "SplineECS/SplineService.h"

#include "Components/Spline/SplineComponent.h"
#include "ECS/Entity.h"

namespace GameEngine::SplineECS
{
namespace
{
// The hooks run under the lock of the world, so they read only its id and the component.
void ClaimPoints(const ECS::World& world, ECS::EntityHandle entity, Components::SplineComponent& spline)
{
    if (SplineService* service = SplineService::TryGet())
        service->Claim({spline.SplineDataIndex, spline.SplineDataGeneration}, {world.GetWorldId(), entity});
}

void ReleasePoints(const ECS::World& world, ECS::EntityHandle entity, Components::SplineComponent& spline)
{
    if (SplineService* service = SplineService::TryGet())
        service->Release({spline.SplineDataIndex, spline.SplineDataGeneration}, {world.GetWorldId(), entity});
}
} // namespace

void SplineService::RegisterWorldHooks(ECS::World& world)
{
    world.RegisterOnSet<Components::SplineComponent>(&ClaimPoints);
    world.RegisterOnRemove<Components::SplineComponent>(&ReleasePoints);
}

} // namespace GameEngine::SplineECS
