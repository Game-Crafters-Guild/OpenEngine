#pragma once
// The rows that a Changed<T> reader visits: the test check that a system marks only the rows it writes.

#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Types/Types.h"

#include <vector>

namespace GameEngine::TestUtils
{

/// The entities of the T rows that a Changed<T> reader visits with the gate `version`, in query order.
template <typename T>
std::vector<ECS::EntityHandle> RowsChangedSince(ECS::World& world, uint64 version)
{
    std::vector<ECS::EntityHandle> changed;
    auto rows = world.Query<ECS::Read<T>>();
    rows.template Changed<T>(ECS::ChangeGate{version});
    rows.Each([&changed](ECS::EntityHandle entity, const T&) { changed.push_back(entity); });
    return changed;
}

} // namespace GameEngine::TestUtils
