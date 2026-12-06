#include "ECS/Archetype/ArchetypeTable.h"

#include "ECS/Component/ComponentRegistry.h"
#include "Types/StringUtils.h"

#include <stdexcept>
#include <string>
#include <vector>

namespace GameEngine::ECS
{

void ArchetypeTable::ThrowChunkLimitReached() const
{
    std::vector<std::string> componentNames;
    componentNames.reserve(m_Layout.Columns.size());
    for (const ColumnDesc& column : m_Layout.Columns)
    {
        const ComponentRegistry::ComponentInfo* info = ComponentRegistry::GetComponentInfo(column.TypeId);
        componentNames.push_back(info ? info->Name : std::to_string(column.TypeId));
    }
    throw std::length_error("[ECS] The archetype {" + Join(componentNames, ", ") + "} reached its limit of "
                            + FormatGroupedInteger(m_ChunkLimit) + " chunks, which hold "
                            + FormatGroupedInteger(uint64_t{m_ChunkLimit} * m_Layout.Capacity)
                            + " entities, and takes no more entities. An entity stores its chunk index in 16 bits."
                              " Add a tag component to some of these entities to put them in another archetype.");
}

} // namespace GameEngine::ECS
