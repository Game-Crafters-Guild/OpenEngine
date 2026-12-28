#pragma once

#include "ECS/ECS.h"

#include <cstdint>
#include <vector>

namespace GameEngine::ECS
{

class Archetype;

/// Why World::CreateBatchFromWorld created nothing, or Created when it created every planned entity.
enum class CloneResult : std::uint8_t
{
    /// Every entity of the plan was created.
    Created,
    /// The plan does not describe the source as it is now (it was built from another world, a planned entity died
    /// or changed archetype, or a component's layout changed): build a new plan with World::PlanClone. Also
    /// returned when the source is this world: use Scene::CopyEntitySubtrees.
    StalePlan,
    /// The entities do not fit under the entity limit of this world (World::DescribeEntityLimit).
    NoRoom,
    /// The process has no memory for the entities.
    NoMemory,
};

/**
 * What World::CreateBatchFromWorld copies, worked out once for a list of
 * source entities by World::PlanClone: the entities grouped by archetype, and
 * every entity field of their rows with the list position of the entity it
 * names. A clone through a plan reads the source rows and does no lookup per
 * field.
 *
 * A source entity may appear more than once in the list: its k-th occurrence
 * belongs to copy k, and an entity field of a copy-k row names the copy-k
 * entry of the entity it names.
 *
 * A plan describes its entities as they were when it was built: their
 * archetypes, the byte layouts of their components and the entities their
 * fields name. Build a new plan after changing one of them; a clone through a
 * plan whose entity died or changed archetype, or that is older than a layout
 * migration of its world (World::MigrateComponentLayout), is refused.
 */
class ClonePlan
{
  public:
    /// The entities a clone through this plan creates.
    std::size_t GetEntityCount() const { return m_Sources.size(); }

  private:
    friend class World;

    static constexpr std::uint32_t kNoPosition = UINT32_MAX;

    // The list positions of one source archetype. The group's targets are
    // EntityRemap's grouped targets [FirstTarget, FirstTarget + Count).
    struct Group
    {
        const Archetype* Source = nullptr; // null for an entity with no components
        std::uint32_t FirstTarget = 0;
        std::uint32_t Count = 0;
    };
    // One EntityHandle in the row at Position: in component TypeId at byte
    // Offset, naming the entity at TargetPosition, or kNoPosition for an
    // entity outside the list (the copy gets the invalid handle).
    struct FieldTarget
    {
        ComponentTypeId TypeId = 0;
        std::uint32_t Position = 0;
        std::uint32_t Offset = 0;
        std::uint32_t TargetPosition = kNoPosition;
    };

    std::uint64_t m_SourceWorldId = 0; // 0 while the plan is not complete
    // The source world's layout migration count when the plan was built: the offsets are right while it is equal.
    std::uint64_t m_SourceLayoutMigrations = 0;
    std::vector<EntityHandle> m_Sources;
    // The sources in EntityRemap's grouped order: m_GroupedSources[i] is the source of grouped target i.
    std::vector<EntityHandle> m_GroupedSources;
    std::vector<std::uint32_t> m_GroupOfPosition;
    // Where each position's target lands in EntityRemap's grouped targets.
    std::vector<std::uint32_t> m_GroupedIndexOfPosition;
    std::vector<Group> m_Groups;
    std::vector<FieldTarget> m_FieldTargets; // in position order
};

} // namespace GameEngine::ECS
