#pragma once

// The need of each far form whose bake waits (designs/rendering/far-representation.md, slice C4): how near one of its
// placements comes to the far form's switch size in a Scene or Game view. The nearest to its switch bakes first.

#include "FarRepresentation/FarRepresentationBakeService.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/LodProjection.h"
#include "Types/Types.h"

#include <chrono>

namespace GameEngine
{
namespace ECS
{
class World;
}
namespace Engine::Renderer
{
class FarPlacementResults;
class ViewRegistry;
} // namespace Engine::Renderer

namespace Editor
{

class FarNeedSweep
{
  public:
    using Clock = std::chrono::steady_clock;

    /// A placement asks for its far form's bake when its projected sphere is less than this many switch sizes across.
    static constexpr float kNearSwitchFactor = 2.0f;

    /// The time from one sweep to the next: a sweep walks the admitted placements, so it never runs more often.
    static constexpr Clock::duration kPeriod = std::chrono::milliseconds(250);

    /// The need of a placement whose sphere is `diameterPx` across in a view, for a far form of switch size
    /// `switchSizePx`: min(p / S, S / p) while p < kNearSwitchFactor * S, 1 at the switch; else 0.
    static float NeedAt(float diameterPx, float switchSizePx);

    /// On the frame thread, after the tracker asked, with `now` the steady clock at this frame. Once per kPeriod gives
    /// `bake` the need of each far form whose bake waits, from the admitted placements of `results` in the Scene and
    /// Game views of `views` that draw `world`. It walks no placement while nothing waits or no view draws `world`.
    void Update(const ECS::World& world, const Engine::Renderer::FarPlacementResults& results,
                const Engine::Renderer::ViewRegistry& views, FarRepresentationBakeService& bake, Clock::time_point now);

  private:
    // A view as the sweep measures it: its eye, its ViewLodPolicy::Projection and its height in pixels.
    struct View
    {
        Mathematics::WorldPosition Eye;
        Rendering::LodProjection Projection;
        float HeightPx = 0.0f;
    };

    // Fills m_Views with the Game and Scene views that the pipeline renders and that draw `worldId`, with no 2D view.
    void CollectViews(const Engine::Renderer::ViewRegistry& views, uint64 worldId);
    // Fills m_Needs from the placements of `results`, in the order of m_Waiting.
    void MeasureNeeds(const ECS::World& world, const Engine::Renderer::FarPlacementResults& results);

    Clock::time_point m_NextSweep{};
    // The scratch of one sweep. Each keeps its capacity, so a sweep allocates only when more far forms or views come.
    Vector<WaitingFarForm> m_Waiting;
    Vector<View> m_Views;
    Vector<float> m_Needs;
};

} // namespace Editor
} // namespace GameEngine
