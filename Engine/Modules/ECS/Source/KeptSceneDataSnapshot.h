#pragma once

// The section of a world snapshot that holds the world's UnresolvedComponentStore: the scene data that is not in the
// bytes of the components.

#include "ECS/Component/StoredComponentBytes.h"

#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::ECS
{
class UnresolvedComponentStore;
class World;

// The section for `world`: a save writes the same after a restore. It has the lines that a write replaced too
// (PreservedField::WasReplaced), because an undo of the write can come after the restore.
std::vector<std::uint8_t> StoreKeptSceneData(const World& world);

// Reads `section` into `stored`. False when it is damaged.
bool ReadKeptSceneData(std::span<const std::uint8_t> section, UnresolvedComponentStore& stored);

// Gives `world` what `stored`, read from a section of the revision `revision`, has, in the place of its own data of the
// same component, field or asset. Call it after the components are restored. Data that only the world has stays: a
// reload since the capture can have kept a value in it.
void RestoreKeptSceneData(World& world, ComponentLayoutRevision revision, const UnresolvedComponentStore& stored);
} // namespace GameEngine::ECS
