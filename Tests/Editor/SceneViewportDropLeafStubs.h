#pragma once

#include <vector>

namespace GameEngine
{
class DownloadPillOverlay;
class SceneViewController;
} // namespace GameEngine

namespace GameEngine::Editor::TestStubs
{

/// One call of SceneViewController::MakePointerRay in SceneViewportTests: the controller and its view arguments.
struct PointerRayCall
{
    const SceneViewController* Controller = nullptr;
    float X = 0.0f;
    float Y = 0.0f;
    float Width = 0.0f;
    float Height = 0.0f;
};

/// The MakePointerRay calls since the last clear. A test that reads them clears them first.
std::vector<PointerRayCall>& PointerRayCalls();
/// The pill overlays whose HideDragPill ran since the last clear. A test that reads them clears them first.
std::vector<const DownloadPillOverlay*>& HiddenPillOverlays();

/// One call of DownloadPillOverlay::ShowDragPill in SceneViewportTests: the overlay and the point in its host's pixels.
struct DragPillCall
{
    const DownloadPillOverlay* Overlay = nullptr;
    float X = 0.0f;
    float Y = 0.0f;
};

/// The ShowDragPill calls since the last clear. A test that reads them clears them first.
std::vector<DragPillCall>& DragPillCalls();

} // namespace GameEngine::Editor::TestStubs
