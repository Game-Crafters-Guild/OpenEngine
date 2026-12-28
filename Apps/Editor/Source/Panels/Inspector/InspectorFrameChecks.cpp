#include "Panels/Inspector/InspectorFrameChecks.h"

#include <cassert>
#include <utility>

namespace GameEngine::Editor
{
void InspectorFrameChecks::Clear()
{
    m_Checks.clear();
    ++m_Generation;
}

void InspectorFrameChecks::RunAll()
{
    assert(m_Running.empty() && "a frame check runs the frame checks again");
    // The checks run from m_Running, which Clear does not touch: a check that rebuilds the inspector clears
    // m_Checks and fills it again, and its own closure stays alive until it returns.
    const std::uint64_t generation = m_Generation;
    m_Running.swap(m_Checks);
    for (const std::function<void()>& check : m_Running)
    {
        if (m_Generation != generation)
            break;
        check();
    }
    if (m_Generation == generation)
    {
        for (std::function<void()>& added : m_Checks)
            m_Running.push_back(std::move(added));
        m_Checks.swap(m_Running);
    }
    // The checks of a cleared tree, or the moved-from ones added during the run.
    m_Running.clear();
}
} // namespace GameEngine::Editor
