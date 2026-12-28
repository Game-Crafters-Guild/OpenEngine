#pragma once

// The bytes of World::SerializeWorld. ECSW v6: magic, format version, slot count, free count, world id, entity handle
// epoch, component layout revision, then for each slot its 4-byte version, the length of its entity data and the data
// (length 0: no living entity), then the free indices in allocation order, then the kept scene data
// (KeptSceneDataSnapshot.h). The data of an entity: its version, the component count, then for each component its type
// id, its byte count and its bytes.

#include "ECS/ECS.h"

#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::ECS
{
inline constexpr std::uint32_t kWorldSnapshotMagic = 0x57435345; // ECSW
inline constexpr std::uint32_t kWorldSnapshotVersion = 6;

struct WorldSnapshotEnvelope
{
    struct Slot
    {
        EntityVersion Version = 0;
        std::span<const std::uint8_t> Data; // not owned; empty for a slot without a living entity
    };

    std::uint64_t WorldId = 0;
    std::uint64_t HandleEpoch = 0;
    std::uint64_t LayoutRevision = 0;
    std::vector<Slot> Slots;
    std::uint32_t AliveCount = 0;
    std::vector<EntityIndex> FreeIndices; // in allocation order
    std::vector<bool> IsFree;             // for each slot
    std::span<const std::uint8_t> KeptSceneData; // not owned
};

// Reads `snapshot`. False when it is not a snapshot of this format version or a length in it does not fit, also the
// length of a component; the kept scene data is not checked.
bool ReadWorldSnapshotEnvelope(std::span<const std::uint8_t> snapshot, WorldSnapshotEnvelope& envelope);
} // namespace GameEngine::ECS
