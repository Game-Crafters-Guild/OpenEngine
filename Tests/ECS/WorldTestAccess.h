#pragma once

#include "ECS/Entity.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "Types/StringUtils.h"

#include <cstddef>
#include <memory>
#include <new>
#include <shared_mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace GameEngine::ECS
{
// Reads the parts of a World that the tests check and the public API does not show, and lowers its limits.
struct WorldTestAccess
{
    static const EntityMetadata* GetSlotRecord(const World& world, EntityIndex index)
    {
        return world.entityMetadata.At(index);
    }

    static std::vector<EntityIndex> GetFreeIndices(const World& world) { return world.freeIndices; }

    static std::size_t CommandBufferCount(const World& world)
    {
        std::shared_lock lock(world.worldMutex);
        return world.commandBuffers.size();
    }

    // The byte size of the block that holds the singleton of `typeId`; 0 when the world has none.
    static std::size_t SingletonBlockSize(const World& world, ComponentTypeId typeId)
    {
        std::shared_lock lock(world.worldMutex);
        const World::SingletonEntry* entry = world.m_Singletons.Find(typeId);
        return entry ? entry->Size : 0;
    }

    // Lowers the world's entity limit, so a test reaches it without kMaxEntities entities. Call it on an empty world.
    static void SetEntityLimit(World& world, std::size_t limit) { world.m_EntityLimit = limit; }

    // Sets the version of the dead slot `index`, so the next create in the slot issues version + 1. A test then
    // reaches kMaxEntityVersion without 2,147,483,647 creates.
    static void SetDeadSlotVersion(World& world, EntityIndex index, EntityVersion version)
    {
        world.entityMetadata.At(index)->SetVersion(version, false);
    }

    // The bytes that the slot table asks operator new for when it allocates a block of `slots` records. A standard
    // library can add room for alignment to a large allocation, so the size is found by denying one candidate size at
    // a time. Throws std::logic_error when no size within 256 bytes of the block matches.
    static std::size_t SlotBlockRequestBytes(std::size_t slots)
    {
        constexpr std::size_t kMaxPadding = 256;
        const std::size_t blockBytes = slots * sizeof(EntityMetadata);
        std::allocator<EntityMetadata> allocator;
        for (std::size_t padding = 0; padding <= kMaxPadding; ++padding)
        {
            const Memory::Testing::ScopedAllocationFault fault(blockBytes + padding, 1u,
                                                               Memory::Testing::FaultRepeat::Once);
            try
            {
                EntityMetadata* const block = allocator.allocate(slots);
                Memory::Testing::ObserveAllocation(block);
                allocator.deallocate(block, slots);
            }
            catch (const std::bad_alloc&)
            {
                return blockBytes + padding;
            }
        }
        throw std::logic_error("the slot-block probe found no request of " + FormatGroupedInteger(blockBytes) +
                               " to " + FormatGroupedInteger(blockBytes + kMaxPadding) +
                               " bytes. The probe must pass its block to Memory::Testing::ObserveAllocation, and the "
                               "slot table must ask std::allocator for its blocks.");
    }
};
} // namespace GameEngine::ECS
