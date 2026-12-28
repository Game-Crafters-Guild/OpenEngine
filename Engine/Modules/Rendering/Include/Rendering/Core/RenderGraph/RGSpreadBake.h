#pragma once

#include <cstdint>

namespace GameEngine::Rendering::RenderGraph
{

/// The step clock of a bake spread over frames, one step a frame. While it runs, the bake declares every pass of
/// every step with fixed ranges, and a pass whose step is not due calls RGPassBuilder::Idle, so all these frames
/// reuse one kept plan.
class RGSpreadBake
{
  public:
    /// Starts a bake of `stepCount` steps (1 or more); step 0 is due this frame.
    void Start(uint32_t stepCount)
    {
        m_StepCount = stepCount;
        m_Step = 0;
    }

    /// True while a step of the bake is due this frame.
    bool IsBaking() const { return m_Step < m_StepCount; }
    /// True when `step` is the step that runs this frame.
    bool IsDue(uint32_t step) const { return IsBaking() && step == m_Step; }

    /// Call once after the declaration of each frame: moves to the next step, and after the last step to rest.
    void EndFrame()
    {
        if (IsBaking())
            ++m_Step;
    }

  private:
    uint32_t m_StepCount = 0;
    uint32_t m_Step = 0;
};

} // namespace GameEngine::Rendering::RenderGraph
