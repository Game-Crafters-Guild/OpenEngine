#pragma once

#include "Inspectors/BoneSocket/BoneSocketPosePreview.h"
#include "UI/UIElement.h"

#include <functional>
#include <memory>
#include <vector>

namespace GameEngine
{
class Dropdown;
class Label;
class Slider;
} // namespace GameEngine

namespace GameEngine::Editor
{

/// The Preview Pose rows of a socket's inspector: a dropdown with the bind pose and the clips of the character, and
/// the time of a held clip. A pick drives BoneSocketPosePreview, which the scene does not save, so a pick is not an
/// undo step. The layout is UI/inspectors/BoneSocketAuthoringPose/BoneSocketAuthoringPose.uxml, whose root is this
/// control.
class BoneSocketAuthoringPose final : public UIElement
{
  public:
    /// The world of the inspected socket when a pick runs, or null when the scene closed.
    using WorldFn = std::function<ECS::World*()>;

    /// Rows with no parts: the layout's factory makes the control this way. Use Create.
    BoneSocketAuthoringPose() = default;

    /// The rows of `preview`, built from the layout, with the bind pose and `clips` to pick from; null when the
    /// layout does not load, which is logged.
    static std::unique_ptr<BoneSocketAuthoringPose> Create(BoneSocketPosePreview preview,
                                                           std::vector<BoneSocketPosePreview::Clip> clips,
                                                           WorldFn world);

    /// Shows the pose that the character shows now: a preview that another inspector started or stopped, and the time
    /// of a clip that plays.
    void Refresh();

    /// Makes both rows inactive, with `reason` as their tooltip.
    void Disable(const char* reason);

  private:
    // Finds the parts of the layout and fills the dropdown; false when a part is missing.
    bool BindParts();
    void Pick(const std::string& value);
    void MoveTime(float seconds);
    void ShowPose(ECS::World& world);
    void ShowTime(float seconds);

    BoneSocketPosePreview m_Preview;
    std::vector<BoneSocketPosePreview::Clip> m_Clips;
    WorldFn m_World;
    // Parts of the layout, found by Create.
    Dropdown* m_Dropdown = nullptr;
    UIElement* m_TimeRow = nullptr;
    Slider* m_Time = nullptr;
    Label* m_TimeValue = nullptr;
    // True from the first value of a drag of the time to its release, so a refresh does not move the handle.
    bool m_Dragging = false;
};

} // namespace GameEngine::Editor
