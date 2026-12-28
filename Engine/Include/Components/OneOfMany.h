#pragma once

#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "Types/Types.h"

#include <format>
#include <string>
#include <string_view>

namespace GameEngine::Components
{

/// Chooses the entity that speaks for the whole world when several can: the camera that draws, the sky that gives the
/// light, the sea. It is the candidate that the Hierarchy lists first. So an author sees which one it is, a save keeps
/// it, and a component that somebody adds to a candidate does not change it. What a script or a spawn makes goes after
/// its siblings, so it takes over only under a parent that the Hierarchy lists before the one so far.
class OneOfMany
{
public:
    explicit OneOfMany(const ECS::World& world) : m_World(&world) {}

    /// Offers one candidate; the order of the offers does not matter. True when it is the one so far.
    bool Offer(ECS::EntityHandle candidate)
    {
        ++m_Count;
        if (m_Entity.IsValid() && !PrecedesInHierarchy(*m_World, candidate, m_Entity))
            return false;
        m_Entity = candidate;
        return true;
    }

    /// The chosen entity; invalid when there was no candidate.
    [[nodiscard]] ECS::EntityHandle Entity() const { return m_Entity; }
    /// The number of candidates.
    [[nodiscard]] uint32 Count() const { return m_Count; }

private:
    const ECS::World* m_World;
    ECS::EntityHandle m_Entity{};
    uint32 m_Count = 0;
};

/// The one of the entities that hold an enabled T and are active. A kind with a rule of its own has its own function:
/// Engine::Renderer::FindActiveCamera, SkySunIlluminance::RenderedSky, Ocean::FindSea.
template <ECS::Component T>
[[nodiscard]] OneOfMany FindOneOfMany(ECS::World& world)
{
    OneOfMany one(world);
    world.Query<ECS::Read<T>>().Each([&one](ECS::EntityHandle entity, const T&) { one.Offer(entity); });
    return one;
}

/// How a log line names an entity: its Name in quotes, or "entity " and its handle when it has none.
[[nodiscard]] inline std::string EntityLogName(const ECS::World& world, ECS::EntityHandle entity)
{
    const Name* const name = world.GetComponent<Name>(entity);
    if (name && !name->View().empty())
        return std::format("'{}'", name->View());
    return "entity " + entity.ToString();
}

/// The text of a warning when several candidates are on: which one is used, and how to choose another. `several` names
/// the candidates with their verb, such as "Sky Environment components are on".
[[nodiscard]] inline std::string OneOfManyWarning(const ECS::World& world, const OneOfMany& chosen,
                                                  std::string_view several)
{
    return std::format("{} {}. {} is used, because it stands first in the scene (Hierarchy, Sort By: Custom). Switch "
                       "the others off, or drag the one that you want above it.",
                       chosen.Count(), several, EntityLogName(world, chosen.Entity()));
}

} // namespace GameEngine::Components
