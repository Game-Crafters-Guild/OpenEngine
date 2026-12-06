#include "SceneView/SceneViewEntityLinks.h"

#include "SceneView/SceneViewController.h"
#include "UI/Controls/EntityLink.h"

#include <utility>

namespace GameEngine::Editor
{

namespace
{

void SelectFromLink(const std::function<SceneViewController*()>& sceneView, ECS::EntityHandle entity, bool frame)
{
    SceneViewController* view = sceneView();
    if (!view)
        return;
    view->OnEntityPicked(entity, false, false, true);
    if (frame)
        view->FrameOrigin();
}

void HoverFromLink(const std::function<SceneViewController*()>& sceneView, ECS::EntityHandle entity)
{
    if (SceneViewController* view = sceneView())
        view->SetHoverEntity(entity, false, SceneViewController::HoverEntitySource::Panel);
}

std::vector<ECS::EntityHandle> SceneViewSelection(const std::function<SceneViewController*()>& sceneView)
{
    const SceneViewController* view = sceneView();
    return view ? view->GetSelectedEntities() : std::vector<ECS::EntityHandle>{};
}

} // namespace

void InstallSceneViewEntityLinks(std::function<SceneViewController*()> sceneView)
{
    EditorUI::EntityLinkActions actions;
    actions.Select = [sceneView](ECS::EntityHandle entity, bool frame) { SelectFromLink(sceneView, entity, frame); };
    actions.Hover = [sceneView](ECS::EntityHandle entity) { HoverFromLink(sceneView, entity); };
    EditorUI::SetEditorEntityLinkActions(std::move(actions));
    EditorUI::SetEditorSelectedEntities([sceneView]() { return SceneViewSelection(sceneView); });
}

void UninstallSceneViewEntityLinks()
{
    EditorUI::SetEditorEntityLinkActions({});
    EditorUI::SetEditorSelectedEntities({});
}

} // namespace GameEngine::Editor
