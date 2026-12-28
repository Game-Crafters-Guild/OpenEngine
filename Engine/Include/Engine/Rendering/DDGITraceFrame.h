#pragma once

#include "Mathematics/Vector3Int.h"

namespace GameEngine::Engine::Renderer
{

/// Tracks the anchor sector in which a traced acceleration structure was built.
/// A build stages a sector and confirms it only after execution, so culled passes stay stale.
class DDGITraceFrame
{
  public:
    /// True when no sector has been confirmed or `sector` differs from the confirmed sector.
    bool IsStale(const Mathematics::Vector3Int& sector) const
    {
        return !m_HasConfirmed || m_ConfirmedSector != sector;
    }

    /// Records the sector of an in-flight build until Confirm() runs.
    void Stage(const Mathematics::Vector3Int& sector)
    {
        m_PendingSector = sector;
        m_HasPending = true;
    }

    /// Promotes the staged sector to confirmed after the build executes.
    void Confirm()
    {
        if (!m_HasPending)
            return;
        m_ConfirmedSector = m_PendingSector;
        m_HasConfirmed = true;
        m_HasPending = false;
    }

    /// Clears both confirmed and staged sectors (used on release or device rebuild).
    void Reset()
    {
        m_ConfirmedSector = Mathematics::Vector3Int{};
        m_PendingSector = Mathematics::Vector3Int{};
        m_HasConfirmed = false;
        m_HasPending = false;
    }

  private:
    friend struct DDGITraceFrameTestAccess;
    Mathematics::Vector3Int m_ConfirmedSector{};
    Mathematics::Vector3Int m_PendingSector{};
    bool m_HasConfirmed = false;
    bool m_HasPending = false;
};

}  // namespace GameEngine::Engine::Renderer
