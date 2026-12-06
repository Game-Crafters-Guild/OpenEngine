#pragma once

#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"

#include <cstdint>
#include <vector>

namespace GameEngine::ForestBench
{

/// One part of a bench model (a tree's bark or leaf cards, or a prop) as indexed triangles, in glTF axes
/// (right-handed, +Y up), meters.
class BenchMesh
{
  public:
    /// A closed axis-aligned box from `min` to `max`: six faces, two triangles each, fronts outward.
    void AddBox(const Mathematics::Vector3& min, const Mathematics::Vector3& max);

    /// A tapered tube from `start` to `end`: `sides` quads round, `rings` quads long, open at both ends.
    void AddTube(const Mathematics::Vector3& start, const Mathematics::Vector3& end, float startRadius,
                 float endRadius, std::uint32_t sides, std::uint32_t rings);

    /// A square card of edge `size` centered on `center` and facing `normal` (unit length): two triangles.
    void AddCard(const Mathematics::Vector3& center, const Mathematics::Vector3& normal, float size);

    std::uint32_t TriangleCount() const { return static_cast<std::uint32_t>(m_Indices.size() / 3); }
    const std::vector<Mathematics::Vector3>& Positions() const { return m_Positions; }
    const std::vector<Mathematics::Vector3>& Normals() const { return m_Normals; }
    const std::vector<Mathematics::Vector2>& Uvs() const { return m_Uvs; }
    const std::vector<std::uint32_t>& Indices() const { return m_Indices; }

  private:
    std::uint32_t AddVertex(const Mathematics::Vector3& position, const Mathematics::Vector3& normal,
                            const Mathematics::Vector2& uv);

    std::vector<Mathematics::Vector3> m_Positions;
    std::vector<Mathematics::Vector3> m_Normals;
    std::vector<Mathematics::Vector2> m_Uvs;
    std::vector<std::uint32_t> m_Indices;
};

} // namespace GameEngine::ForestBench
