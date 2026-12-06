// The Scene View notice for test targets that compile Assets/AssetCreation.cpp but not the Scene View overlay. No
// test of these targets reads the notice.

#include "SceneView/SceneViewNoticeOverlay.h"

namespace GameEngine::Editor
{
void ShowSceneViewNoticeOrDialog(std::string /*title*/, std::string /*text*/) {}
} // namespace GameEngine::Editor
