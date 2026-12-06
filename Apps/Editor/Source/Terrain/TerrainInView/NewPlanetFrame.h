#pragma once

#include "ECS/ECS.h"
#include "SceneView/SceneViewController.h"

#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace GameEngine::Editor
{

/// The frame of a new planet in one Scene View. A camera at the origin is inside the planet, so the view
/// frames the planet when its selection becomes the planet. A camera that moves, or a selection that goes to
/// another entity, means that the user took the view: the frame is dropped. Main thread only.
class NewPlanetFrame
{
  public:
    enum class Step : std::uint8_t
    {
        Wait,  // the selection did not reach the planet yet
        Frame, // frame the planet now
        Drop   // the user took the view: never frame it
    };

    /// Starts the frame of the new `terrain` in a view whose camera has `pose` and whose selection is
    /// `selection` at the create. Empty unless `terrain` is a planet: a new planar terrain does not move the
    /// camera.
    static std::optional<NewPlanetFrame> Start(ECS::World& world, ECS::EntityHandle terrain,
                                               const SceneViewCameraPose& pose,
                                               std::span<const ECS::EntityHandle> selection);

    /// What the view does now that its camera has `pose` and its selection is `selection`.
    Step Advance(const SceneViewCameraPose& pose, std::span<const ECS::EntityHandle> selection) const;

    /// The planet the frame is for.
    ECS::EntityHandle Planet() const { return m_Planet; }

  private:
    NewPlanetFrame(ECS::EntityHandle planet, const SceneViewCameraPose& pose,
                   std::span<const ECS::EntityHandle> selection);

    ECS::EntityHandle m_Planet;
    SceneViewCameraPose m_Pose;
    std::vector<ECS::EntityHandle> m_Selection;
};

} // namespace GameEngine::Editor
