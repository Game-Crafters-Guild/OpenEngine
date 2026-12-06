#pragma once

#include "ECS/ECS.h"
#include "Types/Types.h"

namespace GameEngine::SpatialGridECS
{

// A grid id puts the entity index in the high half and the version in the low half, so that ascending
// ids are ascending entity indices.
inline uint64 ToGridId(ECS::EntityHandle entity)
{
    return (static_cast<uint64>(entity.Index) << 32) | static_cast<uint64>(entity.Version);
}

inline ECS::EntityHandle ToEntity(uint64 gridId)
{
    return ECS::EntityHandle(static_cast<ECS::EntityIndex>(gridId >> 32), static_cast<ECS::EntityVersion>(gridId));
}

} // namespace GameEngine::SpatialGridECS
