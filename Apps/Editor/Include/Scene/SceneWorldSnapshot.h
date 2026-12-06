#pragma once

#include <cstdint>
#include <vector>

namespace GameEngine::Editor
{
/** The world that Play takes at entry and puts back at Stop, with the scene document's mark of changes
 *  outside the history at that time. An empty World is a failed capture. */
struct SceneWorldSnapshot
{
    std::vector<std::uint8_t> World;
    bool UntrackedDirty = false;
};
} // namespace GameEngine::Editor
