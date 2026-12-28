#pragma once

#include "Engine/Rendering/MeshGPURegistry.h"

#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::Rendering
{

/// One reader's view of the mesh changes of a MeshGPURegistry. Every reader holds its own object, so no reader takes a
/// change away from another one.
class MeshGPUChangeReader
{
  public:
    enum class Result : uint8_t
    {
        Unchanged,
        Named, ///< Changes() lists every change since the last read.
        Lost   ///< More changes came than the registry keeps: any mesh can have changed.
    };

    /// Reads the changes since the last read. Takes no lock when there is none.
    Result Read(const MeshGPURegistry& registry);

    /// The changes of the last read, oldest first. Empty unless that read was Named.
    std::span<const MeshGPUChange> Changes() const { return m_Changes; }

    /// True when the last read named a mesh with the index of this handle. A handle that reuses the index of a changed
    /// mesh is named too: compare Changes() where that matters.
    bool NamesIndex(uint64_t meshIndex) const { return meshIndex < m_Named.size() && m_Named[meshIndex] != 0u; }

  private:
    uint64_t m_Cursor = 0;
    std::vector<MeshGPUChange> m_Changes;
    std::vector<uint8_t> m_Named; // by handle index
};

} // namespace GameEngine::Rendering
