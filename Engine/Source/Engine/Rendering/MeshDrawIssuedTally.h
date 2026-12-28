// MeshDrawIssuedTally.h
// The issued draws of one recorded pass. Private to Engine/Source/Engine/Rendering.
#pragma once

#include "Rendering/Camera/CameraTypes.h"

#include <array>
#include <cstddef>
#include <cstdint>

namespace GameEngine
{
namespace Engine::Renderer
{

// The number of entries that the recent-diagnostics ring holds.
inline constexpr size_t kRecentMeshDrawDiagnosticsCapacity = 256;

// One issued draw of a pass, as the tally keeps it.
struct IssuedMeshDraw
{
    uint32_t MaterialIndex;
    uint32_t MeshIndex;
    uint32_t MaxDrawCount;
    size_t SlotCount;
};

// The issued draws of one recorded pass, for the recent diagnostics and the MeshDrawIssued monitors. Add
// takes no lock and writes no string: the tally keeps the pass's newest draws on the recording thread. The
// destructor appends them to the ring under one lock and pushes the monitor samples of the last draw once.
class MeshDrawIssuedTally
{
  public:
    // `pass` is static text: a pass name, never a temporary string.
    MeshDrawIssuedTally(const char* pass, ::GameEngine::Rendering::ViewId viewId)
        : m_Pass(pass), m_ViewId(viewId)
    {
    }
    ~MeshDrawIssuedTally();
    MeshDrawIssuedTally(const MeshDrawIssuedTally&) = delete;
    MeshDrawIssuedTally& operator=(const MeshDrawIssuedTally&) = delete;

    void Add(uint32_t materialIndex, uint32_t meshIndex, uint32_t maxDrawCount, size_t slotCount)
    {
        m_Draws[m_Count % kRecentMeshDrawDiagnosticsCapacity] = {materialIndex, meshIndex, maxDrawCount, slotCount};
        ++m_Count;
    }

  private:
    const char* m_Pass;
    ::GameEngine::Rendering::ViewId m_ViewId;
    // Every draw of the pass. The draw `i` is at `m_Draws[i % capacity]`: older draws would leave the ring anyway.
    uint64_t m_Count = 0;
    std::array<IssuedMeshDraw, kRecentMeshDrawDiagnosticsCapacity> m_Draws;
};

} // namespace Engine::Renderer
} // namespace GameEngine
