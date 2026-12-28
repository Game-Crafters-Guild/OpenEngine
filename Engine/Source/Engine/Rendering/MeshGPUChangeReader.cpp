#include "Engine/Rendering/MeshGPUChangeReader.h"

#include <algorithm>

namespace GameEngine::Rendering
{

MeshGPUChangeReader::Result MeshGPUChangeReader::Read(const MeshGPURegistry& registry)
{
    for (const MeshGPUChange& change : m_Changes)
        m_Named[change.Mesh.Index()] = 0u;
    m_Changes.clear();
    if (registry.GetChangeCount() == m_Cursor)
        return Result::Unchanged;
    if (!registry.ReadChangesSince(m_Cursor, m_Changes))
        return Result::Lost;
    for (const MeshGPUChange& change : m_Changes)
    {
        const uint64_t index = change.Mesh.Index();
        m_Named.resize(std::max<std::size_t>(m_Named.size(), index + 1u), 0u);
        m_Named[index] = 1u;
    }
    return Result::Named;
}

} // namespace GameEngine::Rendering
