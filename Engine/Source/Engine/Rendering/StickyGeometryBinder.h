#pragma once

#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Geometry/VertexLayoutBuilder.h"

#include <array>
#include <cstdint>

namespace GameEngine::Rendering
{
struct MeshGPUEntryBindings;
} // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer
{

// Tracks vertex and index buffer bindings inside one pass so consecutive draws
// sharing pool buffers skip redundant command-list binds across every vertex binding slot.
class StickyGeometryBinder
{
  public:
    explicit StickyGeometryBinder(Rendering::CommandList& commandList);
    StickyGeometryBinder(const StickyGeometryBinder&) = delete;
    StickyGeometryBinder& operator=(const StickyGeometryBinder&) = delete;

    void BindVertexBuffer(Rendering::BufferHandle buffer, uint32_t slot);
    void BindIndexBuffer(Rendering::BufferHandle buffer, Rendering::IndexType indexType);

    // Binds Core, optional streams via CollectOptionalStreamBinds, and skinning
    // streams declared by `drawVertexFlags`, then the entry's index buffer.
    void BindMesh(Rendering::VertexAttributeFlags drawVertexFlags,
                  const Rendering::MeshGPUEntryBindings& bindings);

  private:
    Rendering::CommandList& m_CommandList;
    std::array<Rendering::BufferHandle, Rendering::VertexBinding::Count> m_BoundVertexBuffers{};
    Rendering::BufferHandle m_BoundIndexBuffer{};
    Rendering::IndexType m_BoundIndexType = Rendering::IndexType::Uint16;
    bool m_IndexBufferBound = false;
};

} // namespace GameEngine::Engine::Renderer
