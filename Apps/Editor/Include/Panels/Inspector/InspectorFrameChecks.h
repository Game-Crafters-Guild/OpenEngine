#pragma once

#include <cstdint>
#include <functional>
#include <vector>

namespace GameEngine::Editor
{
/// The asset inspector's frame checks (InspectorContext::FrameRefreshCallbacks). A check can rebuild the
/// inspector, which clears and refills the list while it runs; a run keeps the running checks in a member
/// vector, so the running check outlives the clear and an unchanged frame asks the heap for nothing.
class InspectorFrameChecks
{
  public:
    /// The list the inspector's builders add their checks to.
    std::vector<std::function<void()>>& List() { return m_Checks; }

    /// Drops every check: the tree they point into is going away. A run in progress stops after the check
    /// that called it.
    void Clear();

    /// Runs each check once, in order, and stops after a check that cleared the list. When no check cleared
    /// it, the checks added during the run follow the ones that ran.
    void RunAll();

  private:
    std::vector<std::function<void()>> m_Checks;
    // The checks of the run in progress, empty between runs. A member, so a run constructs no vector.
    std::vector<std::function<void()>> m_Running;
    // Moves on each Clear, so a run stops at the checks of a gone tree.
    std::uint64_t m_Generation = 0;
};
} // namespace GameEngine::Editor
