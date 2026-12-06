#include "StickyGeometryBinder.h"

#include "Engine/Rendering/MeshGPURegistry.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"
#include "Rendering/Geometry/VertexLayoutBuilder.h"

namespace GameEngine::Engine::Renderer
{

StickyGeometryBinder::StickyGeometryBinder(Rendering::CommandList& commandList)
    : m_CommandList(commandList)
{
}

void StickyGeometryBinder::BindVertexBuffer(Rendering::BufferHandle buffer, uint32_t slot)
{
    if (!buffer.IsValid())
        return;
    if (slot < m_BoundVertexBuffers.size())
    {
        if (m_BoundVertexBuffers[slot] == buffer)
            return;
        m_BoundVertexBuffers[slot] = buffer;
    }
    m_CommandList.SetVertexBuffer(buffer, slot);
}

void StickyGeometryBinder::BindIndexBuffer(Rendering::BufferHandle buffer, Rendering::IndexType indexType)
{
    if (!buffer.IsValid())
        return;
    if (m_IndexBufferBound && m_BoundIndexBuffer == buffer && m_BoundIndexType == indexType)
        return;
    m_CommandList.SetIndexBuffer(buffer, indexType);
    m_BoundIndexBuffer = buffer;
    m_BoundIndexType = indexType;
    m_IndexBufferBound = true;
}

void StickyGeometryBinder::BindMesh(Rendering::VertexAttributeFlags drawVertexFlags,
                                    const Rendering::MeshGPUEntryBindings& bindings)
{
    if (Rendering::HasFlag(drawVertexFlags, Rendering::VertexAttributeFlags::HasPosition))
        BindVertexBuffer(bindings.coreVB, Rendering::VertexBinding::Core);
    const Rendering::OptionalStreamBinds optionalStreams =
        Rendering::CollectOptionalStreamBinds(drawVertexFlags, bindings);
    for (const Rendering::OptionalStreamBind& stream : optionalStreams.View())
        BindVertexBuffer(stream.Buffer, stream.Slot);
    if (Rendering::HasFlag(drawVertexFlags, Rendering::VertexAttributeFlags::HasJoints))
        BindVertexBuffer(bindings.jointsVB, Rendering::VertexBinding::Joints);
    if (Rendering::HasFlag(drawVertexFlags, Rendering::VertexAttributeFlags::HasWeights))
        BindVertexBuffer(bindings.weightsVB, Rendering::VertexBinding::Weights);
    if (Rendering::HasFlag(drawVertexFlags, Rendering::VertexAttributeFlags::HasJoints1))
        BindVertexBuffer(bindings.joints1VB, Rendering::VertexBinding::Joints1);
    if (Rendering::HasFlag(drawVertexFlags, Rendering::VertexAttributeFlags::HasWeights1))
        BindVertexBuffer(bindings.weights1VB, Rendering::VertexBinding::Weights1);
    BindIndexBuffer(bindings.indexBuffer, static_cast<Rendering::IndexType>(bindings.indexType));
}

} // namespace GameEngine::Engine::Renderer
