#include "PlayerTextureListSettle.h"

namespace GameEngine
{

bool PlayerTextureListSettle::Observe(size_t pendingTextures, size_t retiredTextures, uint64 textureBytes)
{
    ++m_Frames;
    const bool quiet = pendingTextures == 0 && retiredTextures == 0 && textureBytes == m_LastBytes;
    m_QuietFrames = quiet ? m_QuietFrames + 1 : 0;
    m_LastBytes = textureBytes;
    return Settled() || m_Frames >= kMaxFrames;
}

void PlayerTextureListSettle::Restart()
{
    m_QuietFrames = 0;
}

bool PlayerTextureListSettle::Settled() const
{
    return m_QuietFrames >= kQuietFrames;
}

uint32 PlayerTextureListSettle::Frames() const
{
    return m_Frames;
}

} // namespace GameEngine
