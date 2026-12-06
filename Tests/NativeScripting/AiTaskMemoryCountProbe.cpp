// A task registered with GE_PROBE_MEMORY_CELLS memory cells. Its ctest cases build it with 0 and with 65 cells and
// expect the build to fail at the macro's checks; the build with 1 cell is the control that compiles.
#include "GameSDK/AiNames.h"

namespace
{
GameEngine::AIECS::AiTaskStatus TickProbe(GameEngine::AIECS::AiTaskContext&)
{
    return GameEngine::AIECS::AiTaskStatus::Running;
}
} // namespace

GE_REGISTER_AI_TASK_WITH_MEMORY(nullptr, TickProbe, nullptr, "ProbeCount", GE_PROBE_MEMORY_CELLS)
