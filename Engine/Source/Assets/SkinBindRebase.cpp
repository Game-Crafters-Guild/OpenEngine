#include "SkinBindRebase.h"

#include "Assets/ModelAsset.h"

#include <glm/glm.hpp>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <cmath>
#include <limits>

namespace GameEngine
{
namespace
{

// Two inverse binds agree when no entry differs by more than this part of the larger matrix's largest entry (at
// least 1): exporters write the same bind with float noise.
constexpr float kBindTolerance = 1e-4f;

float LargestEntry(const glm::mat4& matrix)
{
    float largest = 1.0f;
    for (int column = 0; column < 4; ++column)
    {
        for (int row = 0; row < 4; ++row)
            largest = std::max(largest, std::abs(matrix[column][row]));
    }
    return largest;
}

bool Agree(const glm::mat4& a, const glm::mat4& b)
{
    const float tolerance = kBindTolerance * std::max(LargestEntry(a), LargestEntry(b));
    for (int column = 0; column < 4; ++column)
    {
        for (int row = 0; row < 4; ++row)
        {
            if (!(std::abs(a[column][row] - b[column][row]) <= tolerance))
                return false;
        }
    }
    return true;
}

// True when the bottom row of `move` is (0, 0, 0, 1): it keeps w.
bool KeepsW(const glm::mat4& move)
{
    return std::abs(move[0][3]) <= kBindTolerance && std::abs(move[1][3]) <= kBindTolerance &&
           std::abs(move[2][3]) <= kBindTolerance && std::abs(move[3][3] - 1.0f) <= kBindTolerance;
}

// True when `move` is finite, keeps w, and its upper 3x3 is a positive scale times a rotation (no mirror).
bool IsRigidOrUniformlyScaled(const glm::mat4& move)
{
    if (!KeepsW(move))
        return false;
    const glm::mat3 linear(move);
    const float determinant = glm::determinant(linear);
    if (!std::isfinite(determinant) || determinant <= std::numeric_limits<float>::min())
        return false;
    const float scale = std::cbrt(determinant);
    const glm::mat3 rotation = linear / scale;
    const glm::mat3 product = glm::transpose(rotation) * rotation;
    for (int column = 0; column < 3; ++column)
    {
        for (int row = 0; row < 3; ++row)
        {
            const float expected = column == row ? 1.0f : 0.0f;
            if (!(std::abs(product[column][row] - expected) <= kBindTolerance))
                return false;
        }
    }
    return true;
}

void MoveDirection(const glm::mat3& rotation, float* direction)
{
    const glm::vec3 moved = rotation * glm::vec3(direction[0], direction[1], direction[2]);
    direction[0] = moved.x;
    direction[1] = moved.y;
    direction[2] = moved.z;
}

// The factor that sets `direction` to unit length (1 for a zero direction).
float UnitLengthFactor(const glm::vec3& direction)
{
    const float length = glm::length(direction);
    return length > 0.0f ? 1.0f / length : 1.0f;
}

// Moves the delta at `offset` of `deltas` as its vertex's direction moved: by `move`, then by that direction's
// factor (`factors` per vertex; 1 past them).
void MoveDelta(const glm::mat3& move, const Vector<float>& factors, uint32 vertex, Vector<float>& deltas, size_t offset)
{
    const float factor = vertex < factors.size() ? factors[vertex] : 1.0f;
    const glm::vec3 moved = move * glm::vec3(deltas[offset], deltas[offset + 1], deltas[offset + 2]) * factor;
    deltas[offset] = moved.x;
    deltas[offset + 1] = moved.y;
    deltas[offset + 2] = moved.z;
}

void MovePosition(const glm::mat4& move, Vertex& vertex)
{
    const glm::vec4 position = move * glm::vec4(vertex.Position[0], vertex.Position[1], vertex.Position[2], 1.0f);
    vertex.Position[0] = position.x;
    vertex.Position[1] = position.y;
    vertex.Position[2] = position.z;
}

void MoveVertex(const glm::mat4& move, const glm::mat3& rotation, Vertex& vertex)
{
    MovePosition(move, vertex);
    MoveDirection(rotation, vertex.Normal);
    MoveDirection(rotation, vertex.Tangent);
}

void MovePositionDeltas(const glm::mat3& linear, MorphTarget& target)
{
    for (size_t offset = 0; offset + 2 < target.PositionDeltas.size(); offset += 3)
    {
        const glm::vec3 delta = linear * glm::vec3(target.PositionDeltas[offset], target.PositionDeltas[offset + 1],
                                                   target.PositionDeltas[offset + 2]);
        target.PositionDeltas[offset] = delta.x;
        target.PositionDeltas[offset + 1] = delta.y;
        target.PositionDeltas[offset + 2] = delta.z;
    }
}

// A rotation times a positive uniform scale: every direction and direction delta turns by the rotation.
void MoveBySimilarity(Mesh& mesh, const glm::mat4& move, const glm::mat3& linear)
{
    const glm::mat3 rotation = linear / std::cbrt(glm::determinant(linear));
    for (Vertex& vertex : mesh.Vertices)
        MoveVertex(move, rotation, vertex);
    for (auto& block : mesh.ExtraLODVertices)
    {
        for (Vertex& vertex : block)
            MoveVertex(move, rotation, vertex);
    }
    for (MorphTarget& target : mesh.MorphTargets)
    {
        MovePositionDeltas(linear, target);
        for (size_t offset = 0; offset + 2 < target.NormalDeltas.size(); offset += 3)
            MoveDirection(rotation, &target.NormalDeltas[offset]);
        for (size_t offset = 0; offset + 2 < target.TangentDeltas.size(); offset += 3)
            MoveDirection(rotation, &target.TangentDeltas[offset]);
    }
}

// Moves `vertex` as MoveByAffine says and returns the unit-length factors of its normal (x) and tangent (y).
glm::vec2 MoveFrameByAffine(const glm::mat4& move, const glm::mat3& linear, const glm::mat3& normalMove, bool mirror,
                            Vertex& vertex)
{
    MovePosition(move, vertex);
    const glm::vec3 normal = normalMove * glm::vec3(vertex.Normal[0], vertex.Normal[1], vertex.Normal[2]);
    const glm::vec3 tangent = linear * glm::vec3(vertex.Tangent[0], vertex.Tangent[1], vertex.Tangent[2]);
    const glm::vec2 factors(UnitLengthFactor(normal), UnitLengthFactor(tangent));
    for (int axis = 0; axis < 3; ++axis)
    {
        vertex.Normal[axis] = normal[axis] * factors.x;
        vertex.Tangent[axis] = tangent[axis] * factors.y;
    }
    if (mirror)
        vertex.Tangent[3] = -vertex.Tangent[3];
    return factors;
}

// Turns each triangle (a, b, c) of `indices` into (a, c, b).
void TurnWinding(Vector<uint32>& indices)
{
    for (size_t offset = 0; offset + 2 < indices.size(); offset += 3)
        std::swap(indices[offset + 1], indices[offset + 2]);
}

// Any other move: normals by the inverse transpose, tangents by the move, each back to unit length, and a direction
// delta by its vertex's move and factor. A mirror turns the winding and the handedness, so faces stay outward.
void MoveByAffine(Mesh& mesh, const glm::mat4& move, const glm::mat3& linear)
{
    const glm::mat3 normalMove = glm::transpose(glm::inverse(linear));
    const bool mirror = glm::determinant(linear) < 0.0f;
    Vector<float> normalFactors(mesh.Vertices.size(), 1.0f);
    Vector<float> tangentFactors(mesh.Vertices.size(), 1.0f);
    for (size_t index = 0; index < mesh.Vertices.size(); ++index)
    {
        const glm::vec2 factors = MoveFrameByAffine(move, linear, normalMove, mirror, mesh.Vertices[index]);
        normalFactors[index] = factors.x;
        tangentFactors[index] = factors.y;
    }
    for (auto& block : mesh.ExtraLODVertices)
    {
        for (Vertex& vertex : block)
            MoveFrameByAffine(move, linear, normalMove, mirror, vertex);
    }
    for (MorphTarget& target : mesh.MorphTargets)
    {
        MovePositionDeltas(linear, target);
        for (size_t listed = 0; listed < target.VertexIndices.size(); ++listed)
        {
            const uint32 vertex = target.VertexIndices[listed];
            if (listed * 3 + 2 < target.NormalDeltas.size())
                MoveDelta(normalMove, normalFactors, vertex, target.NormalDeltas, listed * 3);
            if (listed * 3 + 2 < target.TangentDeltas.size())
                MoveDelta(linear, tangentFactors, vertex, target.TangentDeltas, listed * 3);
        }
    }
    if (!mirror)
        return;
    TurnWinding(mesh.Indices);
    for (Vector<uint32>& level : mesh.ExtraLODs)
        TurnWinding(level);
}

// True when every joint of `restPalette` agrees with `placement`.
bool EveryJointAgrees(std::span<const float> restPalette, const glm::mat4& placement)
{
    for (size_t offset = 0; offset + 16u <= restPalette.size(); offset += 16u)
    {
        if (!Agree(glm::make_mat4(&restPalette[offset]), placement))
            return false;
    }
    return true;
}

} // namespace

SkinBindMatch MatchSkinBinds(std::span<const SkinBindPair> pairs)
{
    SkinBindMatch match;
    const auto agrees = [](const SkinBindPair& pair) { return Agree(pair.Skeleton.GetGLM(), pair.Mesh.GetGLM()); };
    if (std::all_of(pairs.begin(), pairs.end(), agrees))
        return match;

    const glm::mat4 move = glm::inverse(pairs.front().Skeleton.GetGLM()) * pairs.front().Mesh.GetGLM();
    const bool explains = IsRigidOrUniformlyScaled(move) &&
                          std::all_of(pairs.begin(), pairs.end(), [&](const SkinBindPair& pair)
                                      { return Agree(pair.Skeleton.GetGLM() * move, pair.Mesh.GetGLM()); });
    match.Fit = explains ? SkinBindFit::Rebased : SkinBindFit::Unexplained;
    if (explains)
        match.Rebase = Mathematics::Matrix4x4(move);
    return match;
}

SkinBindMatch MatchRestPlacement(std::span<const float> restPalette)
{
    SkinBindMatch match;
    if (restPalette.size() < 16u || EveryJointAgrees(restPalette, glm::mat4(1.0f)))
        return match;
    const glm::mat4 placement = glm::make_mat4(restPalette.data());
    const float determinant = glm::determinant(glm::mat3(placement));
    const bool invertible = KeepsW(placement) && std::isfinite(determinant) &&
                            std::abs(determinant) > std::numeric_limits<float>::min();
    const bool explains = invertible && EveryJointAgrees(restPalette, placement);
    match.Fit = explains ? SkinBindFit::Rebased : SkinBindFit::Unexplained;
    if (explains)
        match.Rebase = Mathematics::Matrix4x4(placement);
    return match;
}

void RebaseSkinnedMesh(Mesh& mesh, const Mathematics::Matrix4x4& rebase)
{
    const glm::mat4& move = rebase.GetGLM();
    const glm::mat3 linear(move);
    if (IsRigidOrUniformlyScaled(move))
        MoveBySimilarity(mesh, move, linear);
    else
        MoveByAffine(mesh, move, linear);

    for (int axis = 0; axis < 3; ++axis)
    {
        mesh.MinBounds[axis] = std::numeric_limits<float>::max();
        mesh.MaxBounds[axis] = std::numeric_limits<float>::lowest();
    }
    for (const Vertex& vertex : mesh.Vertices)
    {
        for (int axis = 0; axis < 3; ++axis)
        {
            mesh.MinBounds[axis] = std::min(mesh.MinBounds[axis], vertex.Position[axis]);
            mesh.MaxBounds[axis] = std::max(mesh.MaxBounds[axis], vertex.Position[axis]);
        }
    }
}

} // namespace GameEngine
