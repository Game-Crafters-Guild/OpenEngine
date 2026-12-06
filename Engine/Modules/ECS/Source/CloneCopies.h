#pragma once

#include "ECS/ECS.h"
#include "Types/Types.h"

#include <cstddef>
#include <optional>
#include <span>
#include <vector>

namespace GameEngine::ECS
{

// The copies of a clone list: the k-th occurrence of an entity is copy k. An entity that the row at a
// position names becomes the same copy's entry of that entity.
class CloneCopies
{
  public:
    explicit CloneCopies(std::span<const EntityHandle> entities) : m_CopyOfPosition(entities.size())
    {
        for (std::size_t position = 0; position < entities.size(); ++position)
        {
            std::vector<uint32>& positions = m_PositionsOfEntity[entities[position]];
            m_CopyOfPosition[position] = static_cast<uint32>(positions.size());
            positions.push_back(static_cast<uint32>(position));
        }
    }

    // The list position of the entry that `named` becomes in the copy of `position`, or none when that
    // copy holds no entry of `named`.
    std::optional<uint32> TargetOf(EntityHandle named, std::size_t position) const
    {
        const auto it = m_PositionsOfEntity.find(named);
        if (it == m_PositionsOfEntity.end() || m_CopyOfPosition[position] >= it->second.size())
            return std::nullopt;
        return it->second[m_CopyOfPosition[position]];
    }

  private:
    FastHashMap<EntityHandle, std::vector<uint32>, EntityHandleHash> m_PositionsOfEntity;
    std::vector<uint32> m_CopyOfPosition;
};

} // namespace GameEngine::ECS
