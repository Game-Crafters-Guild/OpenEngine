#pragma once

#include "EditorChangeNotifications.h"
#include "UI/ViewOverlay/ViewOverlay.h"

namespace GameEngine
{
struct EditorContext;
namespace ECS
{
class World;
struct EntityHandle;
} // namespace ECS
} // namespace GameEngine

namespace GameEngine::Editor
{

/// After a create of `terrain`: when it is a planet, each Scene View frames it whole as Frame Selected does,
/// when the view's selection becomes the planet and its camera did not move (NewPlanetFrame). A new planar
/// terrain does not move the camera. It replaces the frame of an earlier create. Main thread only.
void FrameNewTerrainInView(ECS::World& world, ECS::EntityHandle terrain);

/// Runs the frame above, and the lift: after an edit that can change a planar terrain's ground, a Scene View
/// camera that the new ground puts nearer to it goes up to its old height above it (TerrainGroundWatch). It
/// draws nothing. In Play nothing moves. A camera move is a tween, as in Frame Selected, not an undo step.
class TerrainInViewOverlay final : public ViewOverlay
{
  public:
    explicit TerrainInViewOverlay(const EditorContext& context);
    ~TerrainInViewOverlay() override;

    void Present(ViewOverlayView view, UIElement& layer, const ViewOverlayCamera& camera) override;
    void Update() override;

  private:
    const EditorContext& m_Context;
    EditorChangeNotifications::SubscriptionToken m_ComponentChanged;
    EditorChangeNotifications::SubscriptionToken m_WorldStructureChanged;
};

} // namespace GameEngine::Editor
