#include "SceneView/EditorSceneViewDropWiring.h"

#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityDecode.h"
#include "Panels/HierarchyPanel.h"
#include "SceneView/SceneViewPanel.h"

#include "ECS/Entity.h"

#include <utility>
#include <vector>

namespace GameEngine::Editor
{

void CompleteSceneViewAssetDrop(HierarchyPanel& hierarchyPanel,
                                SceneViewportEdits& edits,
                                const std::vector<ECS::EntityHandle>& droppedRoots,
                                const SceneViewportEdits::DropSelection& before)
{
    if (droppedRoots.empty())
        return;

    hierarchyPanel.Refresh();
    std::vector<UI::Interaction::ItemId> rootIds;
    rootIds.reserve(droppedRoots.size());
    for (const ECS::EntityHandle root : droppedRoots)
        rootIds.push_back(EncodeHierarchyTreeId(root));
    hierarchyPanel.ApplySelection(rootIds, rootIds.front());

    const SceneViewportEdits::DropSelection after{hierarchyPanel.GetSelectionItemIds(),
                                                  hierarchyPanel.GetSelectionAnchor()};
    edits.RecordDrop(droppedRoots,
                     before,
                     after,
                     [panel = &hierarchyPanel](const std::vector<UI::Interaction::ItemId>& ids,
                                               UI::Interaction::ItemId anchor) { panel->ApplySelection(ids, anchor); });
}

void WireSceneViewAssetDropUndo(SceneViewPanel* sceneViewPanel, HierarchyPanel* hierarchyPanel)
{
    if (!sceneViewPanel || !hierarchyPanel)
        return;

    sceneViewPanel->SetCaptureHierarchySelectionForDrop(
        [hierarchyPanel]()
        {
            return std::make_pair(hierarchyPanel->GetSelectionItemIds(), hierarchyPanel->GetSelectionAnchor());
        });

    sceneViewPanel->SetOnSceneAssetDropComplete(
        [hierarchyPanel](SceneViewportEdits& edits,
                         const std::vector<ECS::EntityHandle>& droppedRoots,
                         const std::vector<UI::Interaction::ItemId>& selBefore,
                         UI::Interaction::ItemId anchorBefore)
        { CompleteSceneViewAssetDrop(*hierarchyPanel, edits, droppedRoots, {selBefore, anchorBefore}); });
}

} // namespace GameEngine::Editor
