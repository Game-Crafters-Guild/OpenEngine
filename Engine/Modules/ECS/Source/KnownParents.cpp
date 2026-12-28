#include "KnownParents.h"

#include "ECS/Archetype/ArchetypeTable.h"
#include "ECS/Entity.h"
#include "ECS/World.h"

#include <algorithm>
#include <cstring>

namespace GameEngine::ECS
{

namespace
{
// The least number of new parents between two reads of all links.
constexpr std::size_t kLeastNewParents = 1024;
} // namespace

KnownParents::KnownParents(ComponentTypeId link, uint32 handleOffset) : m_Link(link), m_HandleOffset(handleOffset)
{
    m_LinkSignature.Add(link);
}

bool KnownParents::Contains(World& world, EntityHandle entity)
{
    std::lock_guard lock(m_Mutex);
    ReadNewLinks(world);
    return m_Entities.contains(entity);
}

void KnownParents::ReadNewLinks(World& world)
{
    const uint64 lastRowVersion = world.m_LastRowVersion.load(std::memory_order_relaxed);
    ArchetypeFilter filter;
    filter.Required = &m_LinkSignature;
    const std::span<Archetype* const> archetypes = world.MatchArchetypes(filter).Archetypes;
    uint64 stampSum = 0;
    for (const Archetype* archetype : archetypes)
        stampSum += archetype->HasTable() ? archetype->GetTable().GetStampCount() : 0;

    if (m_Entities.size() >= m_FullReadSize)
    {
        m_Entities.clear();
        ReadLinksAfter(archetypes, 0);
        // The room grows by half at a time, so a world whose number of parents goes up and down asks no memory.
        const std::size_t room = m_Entities.size() + std::max(m_Entities.size() / 2, kLeastNewParents);
        if (room > m_FullReadSize)
        {
            m_FullReadSize = room + room / 2;
            m_Entities.reserve(m_FullReadSize);
        }
    }
    else if (world.m_WorldGeneration != m_Generation || stampSum != m_StampSum || m_NewestStamp > m_Gate)
    {
        ReadLinksAfter(archetypes, m_Gate);
    }
    m_Gate = lastRowVersion;
    m_Generation = world.m_WorldGeneration;
    m_StampSum = stampSum;
}

void KnownParents::ReadLinksAfter(std::span<Archetype* const> archetypes, uint64 version)
{
    m_NewestStamp = 0;
    EntityHandle last;
    for (const Archetype* archetype : archetypes)
    {
        const int column = archetype->HasTable() ? archetype->GetTable().FindColumnIndex(m_Link) : -1;
        if (column < 0)
            continue;
        const ArchetypeTable& table = archetype->GetTable();
        const std::size_t stride = table.GetLayout().Columns[column].Size;
        const auto chunks = table.GetChunks();
        for (std::size_t chunk = 0; chunk < chunks.size(); ++chunk)
        {
            const uint64 stamp = table.GetColumnVersion(chunk, column);
            m_NewestStamp = std::max(m_NewestStamp, stamp);
            if (stamp <= version)
                continue;
            const std::byte* handle = static_cast<const std::byte*>(chunks[chunk].GetColumnRaw(column)) + m_HandleOffset;
            for (uint32 row = 0; row < chunks[chunk].GetCount(); ++row, handle += stride)
            {
                EntityHandle parent;
                std::memcpy(&parent, handle, sizeof(parent));
                // Children stand together often, and the compare costs less than the insert.
                if (parent != last && parent.IsValid())
                    m_Entities.insert(parent);
                last = parent;
            }
        }
    }
}

} // namespace GameEngine::ECS
