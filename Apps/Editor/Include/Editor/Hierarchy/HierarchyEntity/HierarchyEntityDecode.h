#pragma once

#include "ECS/ECS.h"
#include "Editor/DragDropPayloads.h"
#include "UI/Controls/TreeView.h"
#include "UI/Interaction/DropTarget.h"
#include "UI/Interaction/Payload.h"

#include <cassert>
#include <cstdint>
#include <vector>

namespace GameEngine::Editor
{

// The tree id of a Hierarchy row that shows an entity: the handle's Bits(), the index in the low 32 bits and
// the version in the high 32 bits. Every tree id of an entity is encoded and decoded here.
inline TreeId EncodeHierarchyTreeId(ECS::EntityHandle entity)
{
    return static_cast<TreeId>(entity.Bits());
}

// The entity of a row's tree id. A tree id with a zero version half is not an entity: 0 and a ghost row
// decode to a handle that is not valid. The root row decodes to the all-ones index, which no world issues.
inline ECS::EntityHandle DecodeHierarchyTreeId(TreeId treeId)
{
    return ECS::EntityHandle::FromBits(static_cast<std::uint64_t>(treeId));
}

// The tree id of the root row. Its index bits are all ones, which no world issues.
inline constexpr TreeId kHierarchyRootTreeId = ~TreeId{0};

// A ghost row stands in for an entity that is in the version control baseline
// but not in the working scene. The deletion then shows, and can be reverted,
// where it happened.
// A ghost row's tree id has a zero version half, so every decoder of a row id reads it as no entity, and
// its ghost index plus 1 in the low 32 bits, so it is never 0.
inline constexpr int kGhostTreeIdVersionShift = 32;

constexpr bool IsGhostTreeId(TreeId id)
{
    return id != 0 && (id >> kGhostTreeIdVersionShift) == 0;
}

// The largest ghost index is 0xFFFFFFFE: the index plus 1 must stay in the low 32 bits.
constexpr TreeId MakeGhostTreeId(std::uint32_t ghostIndex)
{
    assert(ghostIndex < 0xFFFF'FFFFu && "a ghost index plus 1 must fit the low 32 bits of the tree id");
    return static_cast<TreeId>(ghostIndex) + 1u;
}

constexpr std::uint32_t GhostTreeIdIndex(TreeId id)
{
    return static_cast<std::uint32_t>(id - 1u);
}

// Decode the first entity of a HierarchyEntityDragPayload.
inline ECS::EntityHandle DecodeFirstHierarchyEntity(const UI::Interaction::DropRequest& request)
{
    const auto* payload = request.payload.TryGet<HierarchyEntityDragPayload>();
    if (!payload || payload->treeIds.empty())
        return ECS::EntityHandle();
    return DecodeHierarchyTreeId(payload->treeIds[0]);
}

// Decode every entity of a HierarchyEntityDragPayload, in drag order; empty for another payload.
inline std::vector<ECS::EntityHandle> DecodeHierarchyEntities(const UI::Interaction::DropRequest& request)
{
    std::vector<ECS::EntityHandle> entities;
    if (const auto* payload = request.payload.TryGet<HierarchyEntityDragPayload>())
    {
        entities.reserve(payload->treeIds.size());
        for (const std::uint64_t treeId : payload->treeIds)
            entities.push_back(DecodeHierarchyTreeId(treeId));
    }
    return entities;
}

} // namespace GameEngine::Editor
