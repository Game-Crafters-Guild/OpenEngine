#pragma once

#include "EditorChangeNotifications.h"
#include "SceneView/SceneViewController.h"

#include <optional>

namespace GameEngine::ECS
{
class World;
} // namespace GameEngine::ECS

namespace GameEngine::Editor
{

/// Keeps one Scene View camera above the planar ground under it while an action changes that ground. Start
/// reads the ground before the live terrain takes the change; Settle waits for the new ground and gives the
/// pose that lifts the camera when the new ground reaches it. Main thread only.
class TerrainGroundWatch
{
  public:
    /// The least height above the new ground that a lift leaves, in meters: about a standing person's eye
    /// height, so a lifted camera sees the ground ahead of it and not only the ground under it.
    static constexpr float kMinimumClearance = 2.0f;

    /// True for a commit, an undo or a redo of a Terrain, a modifier volume, an effect of its stack, or a spline: a
    /// strip or a paving can grade the ground. A preview is not, so a drag does not move the camera. The event comes
    /// before the live terrain takes the change, so a watch started then reads the old ground.
    static bool IsGroundChange(const EditorChangeNotifications::ComponentChangedEvent& event);

    /// True for a committed change of the world's structure: it can add, remove or switch a volume.
    static bool IsGroundChange(const EditorChangeNotifications::WorldStructureChangedEvent& event);

    /// Watches the ground under the camera of `pose`. Empty when no planar terrain with height data is
    /// under the camera, or when the camera is not above that ground.
    static std::optional<TerrainGroundWatch> Start(ECS::World& world, const SceneViewCameraPose& pose);

    /// The camera's height after the ground under it moves from `groundBefore` to `groundAfter` (world meters):
    /// under the new ground, its old height above the ground and at least kMinimumClearance; above it but closer
    /// than kMinimumClearance and closer than before, kMinimumClearance. Empty when the camera stays. Never lower.
    static std::optional<float> LiftedHeight(float cameraY, float groundBefore, float groundAfter);

    /// True when the watch is over. `outLift` is then the pose to move the camera to, or empty when the
    /// camera stays: the new ground does not reach it, or `current` differs from the watched pose (the user
    /// or another move took the camera). False while the live terrain does not yet hold the new ground.
    bool Settle(ECS::World& world, const SceneViewCameraPose& current, std::optional<SceneViewCameraPose>& outLift) const;

  private:
    TerrainGroundWatch(const SceneViewCameraPose& pose, float groundBefore);

    SceneViewCameraPose m_Pose;
    float m_GroundBefore = 0.0f;
};

} // namespace GameEngine::Editor
