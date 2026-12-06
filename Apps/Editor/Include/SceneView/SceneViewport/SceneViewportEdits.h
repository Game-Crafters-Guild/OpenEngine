#pragma once

#include "SceneView/SceneViewport/SceneViewportBinding.h"

#include "ECS/Entity.h"
#include "Mathematics/WorldPosition.h"
#include "UI/Interaction/Types.h"

#include <cstdint>
#include <functional>
#include <vector>

namespace GameEngine::ECS
{
class World;
}

namespace GameEngine
{

/// The world edits of one Scene View viewport: each lands in the world it is given and records
/// its undo step, its change notice and its dirty mark through the viewport's binding.
class SceneViewportEdits
{
public:
    /// The hierarchy selection on one side of a drop: the selected items and the anchor.
    struct DropSelection
    {
        std::vector<UI::Interaction::ItemId> Items;
        UI::Interaction::ItemId Anchor = 0;
    };
    using ApplySelectionFn = std::function<void(const std::vector<UI::Interaction::ItemId>&, UI::Interaction::ItemId)>;

    SceneViewportEdits(ECS::World& world, const SceneViewportBinding& binding);

    /// Creates a measure root named "Measure" at the midpoint, with "Measure Start" and "Measure End" children
    /// at the two exact world points, and records it as one undo step. colorArgb is 0xAARRGGBB.
    /// Returns an invalid handle when the two points are the same.
    ECS::EntityHandle CreateMeasure(const Mathematics::WorldPosition& start,
                                    const Mathematics::WorldPosition& end,
                                    bool is2D,
                                    std::uint32_t colorArgb);

    /// Moves one end of `measureEntity` (endpoint 1 is the start, 2 the end) to the exact world `point`: the
    /// measure's Start or End, and the end entity's Transform under its parent and its WorldTransform.
    /// Records no undo step: the caller's interactive edit holds the snapshot.
    static void MoveMeasureEnd(ECS::World& world, ECS::EntityHandle measureEntity, std::uint8_t endpoint,
                               const Mathematics::WorldPosition& point);

    /// Records the roots of a drop as one undo step that also restores the selection before and after it.
    void RecordDrop(std::vector<ECS::EntityHandle> roots,
                    const DropSelection& before,
                    const DropSelection& after,
                    ApplySelectionFn applySelection);

    /// Sends the structure change notice for the world and marks the scene dirty.
    void MarkStructureChanged();

private:
    ECS::World& m_World;
    SceneViewportBinding m_Binding;
};

} // namespace GameEngine
