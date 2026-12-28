#include "Scene/WorldSnapshot.h"

#include "ECS/Component/StoredComponentBytes.h"
#include "ECS/Entity.h"
#include "ECS/UnresolvedComponentStore.h"
#include "Scene/ComponentLayoutMigration.h"
#include "Scene/KeptComponentResolver.h"
#include "Scene/PrefabOverrideRecords.h"

#include <utility>
#include <vector>

namespace GameEngine::Scene
{
WorldSnapshot CaptureWorldSnapshot(ECS::World& world)
{
    return {.Bytes = world.SerializeWorld(), .OverrideRecords = PrefabOverrideRecords::Get().All(world)};
}

void RestoreWorldSnapshot(ECS::World& world, const WorldSnapshot& snapshot)
{
    // A restore by itself keeps the scene data that the world got since the capture.
    ECS::UnresolvedComponentStore live = std::exchange(world.GetUnresolvedComponents(), {});
    std::vector<ECS::StoredComponent> changed;
    if (!world.DeserializeWorld(snapshot.Bytes, &changed))
    {
        world.GetUnresolvedComponents() = std::move(live);
        return;
    }
    world.ProcessCommands();
    PrefabOverrideRecords::Get().ReplaceAll(world, snapshot.OverrideRecords);
    (void)KeepStoredValues(world, changed); // it needs the records
    (void)ResolveKeptComponents(world);
}
} // namespace GameEngine::Scene
