#pragma once

#include <functional>

namespace GameEngine
{
class SceneViewController;

namespace Editor
{

/// Installs the Scene View's entity-link actions (pick, frame, highlight) and its selection as the editor's
/// (EditorUI::SetEditorEntityLinkActions, EditorUI::SetEditorSelectedEntities), for surfaces with no selection of
/// their own. `sceneView` returns the main Scene View, or null when there is none.
void InstallSceneViewEntityLinks(std::function<SceneViewController*()> sceneView);

/// Removes them (the editor is going away).
void UninstallSceneViewEntityLinks();

} // namespace Editor
} // namespace GameEngine
