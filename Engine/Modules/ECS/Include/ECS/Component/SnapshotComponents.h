#pragma once

// The components inside the bytes of a world snapshot (World::SerializeWorld).

#include "ECS/ECS.h" // ComponentTypeId, EntityHandle

#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::ECS
{
/// One component in the bytes of a world snapshot.
struct SnapshotComponent
{
    EntityHandle Entity;
    std::span<std::uint8_t> Bytes; // not owned
};

/// The components of the type `typeId` in `snapshot`, in the layout of its capture, for a caller that writes a value into
/// them before the restore. Empty when the bytes are not a whole snapshot of this format version. Any thread.
std::vector<SnapshotComponent> FindSnapshotComponents(std::span<std::uint8_t> snapshot, ComponentTypeId typeId);
} // namespace GameEngine::ECS
