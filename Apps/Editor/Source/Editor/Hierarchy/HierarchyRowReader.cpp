#include "Editor/Hierarchy/HierarchyRowReader.h"

#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneViewHidden.h"
#include "ECS/Archetype/ArchetypeTable.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "PhysicsECS/Components/PhysicsWorldSettingsComponent.h"
#include "Types/Fnv1a.h"

#include <algorithm>

namespace GameEngine::Editor
{
namespace
{
std::uint64_t RowComponentsOf(const ECS::ComponentSignature& components)
{
    const ECS::ComponentTypeId eyeHidden = ECS::GetComponentTypeId<Components::SceneViewHidden>();
    const ECS::ComponentTypeId eyeHiddenByParent = ECS::GetComponentTypeId<Components::SceneViewHiddenInHierarchy>();
    std::uint64_t sum = 0;
    for (const ECS::ComponentTypeId typeId : components.GetComponents())
    {
        if (typeId == eyeHidden || typeId == eyeHiddenByParent || ECS::ComponentRegistry::IsEnableStateTag(typeId))
            continue;
        sum += Hashing::SplitMix64(typeId);
    }
    return sum;
}

// A hash of the values a row is built from. Which of the three components the entity has is its archetype's to say.
std::uint64_t RowValuesOf(const HierarchyRowReader::Row& row)
{
    std::uint64_t hash = row.Name ? Hashing::Fnv1a64(row.Name->View()) : Hashing::kFnv1a64OffsetBasis;
    if (row.Parent)
        hash = Hashing::Fnv1a64Value(hash, row.Parent->Entity.Bits());
    if (row.Order)
        hash = Hashing::Fnv1a64Value(hash, row.Order->order);
    return hash;
}

template <typename T>
const T* ColumnOf(const ECS::ArchetypeChunk& chunk, int column)
{
    return column >= 0 ? chunk.GetColumn<T>(column) : nullptr;
}

// True when every column of the chunk was stamped after `gate`, as a row that enters or leaves the chunk does.
bool AllColumnsChangedSince(const ECS::ArchetypeTable& table, std::size_t chunk, std::uint64_t gate)
{
    for (std::size_t column = 0; column < table.GetColumnCount(); ++column)
    {
        if (table.GetColumnVersion(chunk, column) <= gate)
            return false;
    }
    return true;
}

bool IsInATable(const ECS::World& world, ECS::EntityHandle entity)
{
    const ECS::Archetype* archetype = world.GetEntityArchetype(entity);
    return archetype && archetype->HasTable();
}
} // namespace

bool HierarchyLists(const ECS::ComponentSignature& components)
{
    return !components.Contains(ECS::GetComponentTypeId<Components::PhysicsWorldSettingsComponent>()) &&
           !components.Contains(ECS::GetComponentTypeId<Components::RuntimeOnlyEntity>());
}

bool HierarchyRowReader::KnownArchetype::HasRowColumn() const
{
    return std::any_of(RowColumns.begin(), RowColumns.end(), [](int column) { return column >= 0; });
}

bool HierarchyRowReader::Follows(const ECS::World& world) const
{
    return m_WorldId == world.GetWorldId() && m_ResetGeneration == world.GetLifecycleResetGeneration();
}

void HierarchyRowReader::Forget()
{
    m_Known.clear();
    m_Archetypes.clear();
    m_Bare.clear();
    m_Gate = {};
    m_WorldId = 0;
}

void HierarchyRowReader::Read(const ECS::World& world, FunctionRef<void(const Row&)> onRow,
                              FunctionRef<void(ECS::EntityHandle)> onDead)
{
    m_RowsTested = 0;
    if (!Follows(world))
        Forget();

    const std::uint64_t entryVersion = world.GetGlobalSystemVersion();
    const std::size_t structuralVersion = world.GetStructuralChangeVersion();
    const std::size_t entityCount = world.GetEntityCount();
    // A create with no component moves the entity count only.
    const bool structureMoved =
        m_WorldId == 0 || structuralVersion != m_StructuralVersion || entityCount != m_EntityCount;
    if (!structureMoved && entryVersion == m_Gate.LastRunVersion)
        return;

    m_Left.clear();
    if (structureMoved)
        CollectArchetypes(world);
    for (const ECS::Archetype* archetype : m_Archetypes)
    {
        KnownArchetype& known = m_Known.find(archetype)->second;
        // With no structural change no row moved, so only a write to a row's own values can matter.
        if (structureMoved || known.HasRowColumn())
            ReadArchetype(*archetype, known, m_Gate, onRow);
    }

    if (structureMoved)
        ReportOutsideTables(world, onRow, onDead);

    m_Gate.LastRunVersion = entryVersion;
    m_StructuralVersion = structuralVersion;
    m_EntityCount = entityCount;
    m_WorldId = world.GetWorldId();
    m_ResetGeneration = world.GetLifecycleResetGeneration();
}

void HierarchyRowReader::CollectArchetypes(const ECS::World& world)
{
    world.CollectMatchingArchetypes(ECS::ArchetypeFilter{}, m_Archetypes);
    std::erase_if(m_Archetypes, [](const ECS::Archetype* archetype) { return !archetype->HasTable(); });

    for (auto& [archetype, known] : m_Known)
        known.Found = false;
    for (const ECS::Archetype* archetype : m_Archetypes)
    {
        const ECS::ComponentSignature& signature = archetype->GetSignature();
        const auto [entry, added] = m_Known.try_emplace(archetype);
        KnownArchetype& known = entry->second;
        // A pruned archetype's address can come back with other components.
        if (added || known.Signature.GetComponents() != signature.GetComponents())
        {
            ListAsLeft(known);
            known = {};
            known.Signature = signature;
            known.Components = RowComponentsOf(signature);
            known.Listed = HierarchyLists(signature);
            const ECS::ArchetypeTable& table = archetype->GetTable();
            known.RowColumns = {table.FindColumnIndex(ECS::GetComponentTypeId<Components::Name>()),
                                table.FindColumnIndex(ECS::GetComponentTypeId<Components::Parent>()),
                                table.FindColumnIndex(ECS::GetComponentTypeId<Components::HierarchyOrder>())};
        }
        known.Found = true;
    }
    if (m_Known.size() == m_Archetypes.size())
        return;
    for (auto entry = m_Known.begin(); entry != m_Known.end();)
    {
        if (entry->second.Found)
        {
            ++entry;
            continue;
        }
        ListAsLeft(entry->second);
        entry = m_Known.erase(entry);
    }
}

void HierarchyRowReader::ListAsLeft(const KnownArchetype& known)
{
    for (const KnownRow& row : known.Rows)
        m_Left.push_back(row.Entity);
}

void HierarchyRowReader::ReadArchetype(const ECS::Archetype& archetype, KnownArchetype& known, ECS::ChangeGate gate,
                                       FunctionRef<void(const Row&)> onRow)
{
    const ECS::ArchetypeTable& table = archetype.GetTable();
    const std::span<const ECS::ArchetypeChunk> chunks = table.GetChunks();
    const std::size_t capacity = table.GetLayout().Capacity;
    const bool hasRowColumn = known.HasRowColumn();
    std::vector<KnownRow>& rows = known.Rows;

    // Only the last chunk is not full, so a row's place in the table is chunk * capacity + its index there.
    const std::size_t rowCount = table.GetEntityCount();
    const std::size_t knownCount = rows.size();
    if (rowCount > knownCount)
        rows.resize(rowCount);
    for (std::size_t chunkIndex = 0; chunkIndex < chunks.size(); ++chunkIndex)
    {
        const bool stamped = hasRowColumn ? table.AnyColumnChangedSince(chunkIndex, known.RowColumns, gate.LastRunVersion)
                                          : AllColumnsChangedSince(table, chunkIndex, gate.LastRunVersion);
        if (!stamped)
            continue;

        const ECS::ArchetypeChunk& chunk = chunks[chunkIndex];
        const ECS::EntityHandle* entities = chunk.GetEntityHandles();
        const auto* names = ColumnOf<Components::Name>(chunk, known.RowColumns[0]);
        const auto* parents = ColumnOf<Components::Parent>(chunk, known.RowColumns[1]);
        const auto* orders = ColumnOf<Components::HierarchyOrder>(chunk, known.RowColumns[2]);
        KnownRow* place = rows.data() + chunkIndex * capacity;
        m_RowsTested += chunk.GetCount();
        for (std::uint32_t index = 0; index < chunk.GetCount(); ++index, ++place)
        {
            const Row row{entities[index], names ? names + index : nullptr, parents ? parents + index : nullptr,
                          orders ? orders + index : nullptr, known.Components, known.Listed};
            const std::uint64_t values = RowValuesOf(row);
            if (place->Entity == row.Entity && place->Values == values)
                continue;
            if (place->Entity != row.Entity && place->Entity.IsValid())
                m_Left.push_back(place->Entity);
            *place = {row.Entity, values};
            onRow(row);
        }
    }
    for (std::size_t place = rowCount; place < knownCount; ++place)
        m_Left.push_back(rows[place].Entity);
    rows.resize(rowCount);
}

void HierarchyRowReader::ReportOutsideTables(const ECS::World& world, FunctionRef<void(const Row&)> onRow,
                                             FunctionRef<void(ECS::EntityHandle)> onDead)
{
    std::erase_if(m_Bare, [&world, onDead](ECS::EntityHandle entity)
                  {
        if (world.IsValid(entity))
            return IsInATable(world, entity);
        onDead(entity);
        return true; });
    const std::size_t knownBare = m_Bare.size();
    // An entity that left its place for another one was reported at the new place.
    for (const ECS::EntityHandle entity : m_Left)
    {
        if (!world.IsValid(entity))
            onDead(entity);
        else if (!IsInATable(world, entity))
            m_Bare.push_back(entity);
    }

    // A create with no component stamps no chunk: only the count of the live entities shows it.
    std::size_t inTables = 0;
    for (const ECS::Archetype* archetype : m_Archetypes)
        inTables += archetype->GetEntityCount();
    if (inTables + m_Bare.size() != world.GetEntityCount())
        FindBareEntities(world);
    for (std::size_t bare = knownBare; bare < m_Bare.size(); ++bare)
        onRow(Row{.Entity = m_Bare[bare]});
}

void HierarchyRowReader::FindBareEntities(const ECS::World& world)
{
    std::vector<ECS::EntityHandle> held = m_Bare;
    std::sort(held.begin(), held.end());
    std::vector<ECS::EntityHandle> alive;
    world.GetAliveEntitiesSnapshot(alive);
    for (const ECS::EntityHandle entity : alive)
    {
        if (!IsInATable(world, entity) && !std::binary_search(held.begin(), held.end(), entity))
            m_Bare.push_back(entity);
    }
}

} // namespace GameEngine::Editor
