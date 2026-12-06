#include "BenchMesh.h"

#include "Mathematics/Transcendental.h"

#include <cmath>
#include <numbers>

namespace GameEngine::ForestBench
{
namespace
{

using Mathematics::Vector2;
using Mathematics::Vector3;

// A direction closer to the Y axis than this cosine takes Z, not Y, as the reference axis of its basis.
constexpr float kNearVerticalCosine = 0.9f;
// A texture repeats this many times along each tube.
constexpr float kTubeTextureRepeat = 4.0f;

struct Basis
{
    Vector3 First;
    Vector3 Second;
};

// Two unit vectors at right angles to each other and to `direction` (unit length).
Basis PerpendicularBasis(const Vector3& direction)
{
    const Vector3 reference = std::fabs(direction.y) > kNearVerticalCosine ? Vector3(0.0f, 0.0f, 1.0f)
                                                                            : Vector3(0.0f, 1.0f, 0.0f);
    const Vector3 first = Vector3::Cross(direction, reference).Normalize();
    const Vector3 second = Vector3::Cross(direction, first).Normalize();
    return {first, second};
}

} // namespace

std::uint32_t BenchMesh::AddVertex(const Vector3& position, const Vector3& normal, const Vector2& uv)
{
    m_Positions.push_back(position);
    m_Normals.push_back(normal);
    m_Uvs.push_back(uv);
    return static_cast<std::uint32_t>(m_Positions.size() - 1);
}

void BenchMesh::AddTube(const Vector3& start, const Vector3& end, float startRadius, float endRadius,
                       std::uint32_t sides, std::uint32_t rings)
{
    constexpr float kTwoPi = 2.0f * std::numbers::pi_v<float>;
    const Basis basis = PerpendicularBasis((end - start).Normalize());
    const std::uint32_t first = static_cast<std::uint32_t>(m_Positions.size());
    for (std::uint32_t ring = 0; ring <= rings; ++ring)
    {
        const float along = static_cast<float>(ring) / static_cast<float>(rings);
        const Vector3 center = start + (end - start) * along;
        const float radius = startRadius + (endRadius - startRadius) * along;
        for (std::uint32_t side = 0; side <= sides; ++side)
        {
            const float around = static_cast<float>(side) / static_cast<float>(sides);
            const float angle = kTwoPi * around;
            const Vector3 normal = basis.First * Math::Cos(angle) + basis.Second * Math::Sin(angle);
            AddVertex(center + normal * radius, normal, Vector2(around, along * kTubeTextureRepeat));
        }
    }
    for (std::uint32_t ring = 0; ring < rings; ++ring)
    {
        for (std::uint32_t side = 0; side < sides; ++side)
        {
            const std::uint32_t lower = first + ring * (sides + 1) + side;
            const std::uint32_t upper = lower + sides + 1;
            // Counter-clockwise seen from outside the tube, so the glTF front faces the outward normal.
            m_Indices.insert(m_Indices.end(), {lower, lower + 1, upper, lower + 1, upper + 1, upper});
        }
    }
}

void BenchMesh::AddBox(const Vector3& min, const Vector3& max)
{
    const Vector3 center = (min + max) * 0.5f;
    const Vector3 half = (max - min) * 0.5f;
    const Vector3 x(half.x, 0.0f, 0.0f);
    const Vector3 y(0.0f, half.y, 0.0f);
    const Vector3 z(0.0f, 0.0f, half.z);
    // Per face: the offset from the center to the face, then two edge half-axes whose cross product
    // points along that offset, so the card order of AddCard faces outward.
    const Vector3 faces[6][3] = {{x, y, z},          {x * -1.0f, z, y}, {y, z, x},
                                 {y * -1.0f, x, z}, {z, x, y},          {z * -1.0f, y, x}};
    for (const auto& face : faces)
    {
        const Vector3 normal = face[0].Normalize();
        const Vector3 faceCenter = center + face[0];
        const std::uint32_t first = AddVertex(faceCenter - face[1] - face[2], normal, Vector2(0.0f, 1.0f));
        AddVertex(faceCenter + face[1] - face[2], normal, Vector2(1.0f, 1.0f));
        AddVertex(faceCenter + face[1] + face[2], normal, Vector2(1.0f, 0.0f));
        AddVertex(faceCenter - face[1] + face[2], normal, Vector2(0.0f, 0.0f));
        m_Indices.insert(m_Indices.end(), {first, first + 1, first + 2, first, first + 2, first + 3});
    }
}

void BenchMesh::AddCard(const Vector3& center, const Vector3& normal, float size)
{
    const Basis basis = PerpendicularBasis(normal);
    const float half = size * 0.5f;
    const Vector3 across = basis.First * half;
    const Vector3 up = basis.Second * half;
    const std::uint32_t first = AddVertex(center - across - up, normal, Vector2(0.0f, 1.0f));
    AddVertex(center + across - up, normal, Vector2(1.0f, 1.0f));
    AddVertex(center + across + up, normal, Vector2(1.0f, 0.0f));
    AddVertex(center - across + up, normal, Vector2(0.0f, 0.0f));
    m_Indices.insert(m_Indices.end(), {first, first + 1, first + 2, first, first + 2, first + 3});
}

} // namespace GameEngine::ForestBench
