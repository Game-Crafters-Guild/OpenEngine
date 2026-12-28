#pragma once

#include "ECS/ChangeFilter.h"
#include "ECS/ECS.h"
#include "Types/FunctionRef.h"
#include "Types/Types.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace GameEngine::Components
{
struct HierarchyOrder;
struct Name;
struct Parent;
} // namespace GameEngine::Components

namespace GameEngine::ECS
{
class Archetype;
class World;
} // namespace GameEngine::ECS

namespace GameEngine::Editor
{

/// Whether the Hierarchy lists the entities with these components. Physics world settings live in Project
/// Settings > Physics. A generated entity (RuntimeOnlyEntity) is rebuilt from its owner, and the owner's row
/// stands for it.
bool HierarchyLists(const ECS::ComponentSignature& components);

/// Reports the entities whose Hierarchy row can differ from the last read, from the chunk stamps of the ECS
/// (ECS/ChangeFilter.h). Each row of a stamped chunk is tested against 16 bytes kept for it.
class HierarchyRowReader
{
  public:
    /// What an entity's row is built from. A null pointer is a component that the entity lacks; the pointers hold
    /// only for the call that gets the row.
    struct Row
    {
        ECS::EntityHandle Entity{};
        const Components::Name* Name = nullptr;
        const Components::Parent* Parent = nullptr;
        const Components::HierarchyOrder* Order = nullptr;
        /// A sum over the entity's components without the enable-state and Scene View eye tags, which
        /// HierarchyRowActivity repaints: it changes with what the row's icon is chosen from.
        std::uint64_t Components = 0;
        bool Listed = true;
    };

    /// True when the last read was of `world` and no World::Clear came after it. When false, the next Read
    /// reports every entity, and the caller drops the rows it holds first.
    bool Follows(const ECS::World& world) const;

    /// Calls `onRow` for each entity that is new, or whose row can differ from the last read, and `onDead` for
    /// each entity that died since. Each entity is reported once. Main thread.
    void Read(const ECS::World& world, FunctionRef<void(const Row&)> onRow, FunctionRef<void(ECS::EntityHandle)> onDead);

    /// Makes the next Read report every entity.
    void Forget();

    /// The rows that the last Read tested in stamped chunks.
    std::size_t GetRowsTested() const { return m_RowsTested; }

  private:
    struct KnownRow
    {
        ECS::EntityHandle Entity{};
        std::uint64_t Values = 0;
    };

    // One archetype's rows as the last read found them, in table order: row i is in chunk i / capacity.
    struct KnownArchetype
    {
        ECS::ComponentSignature Signature;
        std::array<int, 3> RowColumns{-1, -1, -1}; // Name, Parent, HierarchyOrder; -1 for none
        std::uint64_t Components = 0;
        bool Listed = true;
        bool Found = false; // the archetype is in the world's list of the current read
        std::vector<KnownRow> Rows;

        bool HasRowColumn() const;
    };

    // Reads the world's list of archetypes again. The rows of an archetype that is gone are left.
    void CollectArchetypes(const ECS::World& world);
    void ListAsLeft(const KnownArchetype& known);
    void ReadArchetype(const ECS::Archetype& archetype, KnownArchetype& known, ECS::ChangeGate gate,
                       FunctionRef<void(const Row&)> onRow);
    // Reports the entities that are in no table: the dead ones, and the live ones that have no component.
    void ReportOutsideTables(const ECS::World& world, FunctionRef<void(const Row&)> onRow,
                             FunctionRef<void(ECS::EntityHandle)> onDead);
    // Adds to m_Bare each live entity in no table that m_Bare does not hold. Walks every live entity.
    void FindBareEntities(const ECS::World& world);

    FastHashMap<const ECS::Archetype*, KnownArchetype> m_Known;
    std::vector<ECS::Archetype*> m_Archetypes; // the world's archetypes that have a table, at m_StructuralVersion
    std::vector<ECS::EntityHandle> m_Left;     // reused: the entities no longer at the place of the last read
    std::vector<ECS::EntityHandle> m_Bare;     // the live entities that have no component
    ECS::ChangeGate m_Gate;
    std::size_t m_StructuralVersion = 0;
    std::size_t m_EntityCount = 0;
    std::size_t m_RowsTested = 0;
    // The world of the last read, 0 for none: world ids start at 1.
    std::uint64_t m_WorldId = 0;
    std::uint64_t m_ResetGeneration = 0;
};

} // namespace GameEngine::Editor
