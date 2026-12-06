#pragma once

#include "ECS/ECS.h"
#include "Types/Types.h"

#include <array>
#include <type_traits>

namespace GameEngine::Components
{

/// The scene entity that an agent gives each entity parameter of its state-tree program (the file's "parameters"),
/// as pairs of the parameter's id and the entity. A scene save keeps every pair; the engine writes nothing here.
struct AiEntityParameters
{
    /// The most entity parameters that a program has.
    static constexpr uint32 kCapacity = 8;

    /// Pair i is (Ids[i], Entities[i]), for i below Count, in any order.
    std::array<uint32, kCapacity> Ids{};
    std::array<ECS::EntityHandle, kCapacity> Entities{};
    uint8 Count = 0;

    /// The number of pairs: Count, at most kCapacity also after a raw write of the bytes.
    uint8 GetPairCount() const { return Count < kCapacity ? Count : static_cast<uint8>(kCapacity); }

    /// Gives the parameter `id` the entity `entity`. False when the agent holds kCapacity other parameters.
    bool Set(uint32 id, ECS::EntityHandle entity)
    {
        for (uint8 index = 0; index < GetPairCount(); ++index)
        {
            if (Ids[index] == id)
            {
                Entities[index] = entity;
                return true;
            }
        }
        if (Count >= kCapacity)
            return false;
        Ids[Count] = id;
        Entities[Count] = entity;
        ++Count;
        return true;
    }

    /// The entity of the parameter `id`, or null when the agent gives none. The entity can be destroyed.
    const ECS::EntityHandle* Find(uint32 id) const
    {
        for (uint8 index = 0; index < GetPairCount(); ++index)
        {
            if (Ids[index] == id)
                return &Entities[index];
        }
        return nullptr;
    }
};

static_assert(std::is_trivially_copyable_v<AiEntityParameters>);

} // namespace GameEngine::Components
