#pragma once

#include "SceneView/SceneViewport/SceneViewportEdits.h"

#include "ECS/Entity.h"

#include <vector>

namespace GameEngine
{
class HierarchyPanel;
class SceneViewPanel;

namespace Editor
{

/// Selects the roots of a Scene View asset drop as a click in the Hierarchy does, so the Scene View and the
/// Inspector follow, and records the drop as one undo step whose undo and redo restore the selection the same way.
void CompleteSceneViewAssetDrop(HierarchyPanel& hierarchyPanel,
                                SceneViewportEdits& edits,
                                const std::vector<ECS::EntityHandle>& droppedRoots,
                                const SceneViewportEdits::DropSelection& before);

/// Connects Scene View asset drops to the hierarchy selection; the drop's undo step (one step named for what
/// was placed) goes to the undo service of the viewport's binding.
void WireSceneViewAssetDropUndo(SceneViewPanel* sceneViewPanel, HierarchyPanel* hierarchyPanel);

} // namespace Editor
} // namespace GameEngine
