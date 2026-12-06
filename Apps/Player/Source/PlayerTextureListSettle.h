#pragma once

#include "Types/Types.h"

#include <cstddef>

namespace GameEngine
{

/// When the Player's --texture-list dump reads the device: after kQuietFrames frames in a row with no
/// pending texture, no retired texture and the same device texture total. Only Vulkan reports
/// retired textures; on Metal and WebGPU the steady total is the check. The wait ends unsettled
/// after kMaxFrames, so a scene that never goes quiet still gets its dump.
class PlayerTextureListSettle
{
public:
    static constexpr uint32 kQuietFrames = 60;
    static constexpr uint32 kMaxFrames = 1800;

    /// Advances the wait by one frame. Returns true when the dump is to be taken now.
    bool Observe(size_t pendingTextures, size_t retiredTextures, uint64 textureBytes);
    /// Starts the quiet count again: the total moved while the dump read the list.
    void Restart();

    [[nodiscard]] bool Settled() const;
    [[nodiscard]] uint32 Frames() const;

private:
    uint32 m_Frames = 0;
    uint32 m_QuietFrames = 0;
    uint64 m_LastBytes = 0;
};

} // namespace GameEngine
