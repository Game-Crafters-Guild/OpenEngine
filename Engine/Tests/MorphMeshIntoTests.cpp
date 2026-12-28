// MorphMeshInto: the morphed mesh has the bits of a whole-mesh copy, the morph targets are not copied, and kept
// buffers make a later change allocate nothing.

#include <gtest/gtest.h>

#include "Assets/ModelAsset.h"
#include "AssetCore/GUID.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/MorphTargetSystem.h"
#include "Engine/Rendering/RenderServices.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Memory/Testing/ScopedAllocationRecord.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <thread>
#include <vector>

using namespace GameEngine;

namespace
{

// A face-sized grid: 200 x 100 vertices, 60 targets.
constexpr uint32 kColumns = 200;
constexpr uint32 kRows = 100;
constexpr uint32 kVertexCount = kColumns * kRows;
constexpr size_t kFaceTargets = 60;
// Each target moves every tenth vertex, from its own start.
constexpr uint32 kTargetStride = 10;

// --- The whole-copy morph, kept as the reference for the bits ---

bool ReferenceMeshHasTangents(const Mesh& mesh)
{
    for (const Vertex& v : mesh.Vertices)
    {
        if ((v.Tangent[0] * v.Tangent[0] + v.Tangent[1] * v.Tangent[1] + v.Tangent[2] * v.Tangent[2]) > 1e-10f)
            return true;
    }
    return false;
}

glm::vec3 ReferenceSafeNormalize(const glm::vec3& v, const glm::vec3& fallback)
{
    const float len2 = glm::dot(v, v);
    if (len2 <= 1e-12f)
        return fallback;
    return v * (1.0f / std::sqrt(len2));
}

glm::vec3 ReferenceFallbackTangent(const glm::vec3& n)
{
    const glm::vec3 axis = std::abs(n.y) < 0.999f
        ? glm::vec3(0.0f, 1.0f, 0.0f)
        : glm::vec3(1.0f, 0.0f, 0.0f);
    return ReferenceSafeNormalize(glm::cross(axis, n), glm::vec3(1.0f, 0.0f, 0.0f));
}

void ReferenceGenerateTangents(Mesh& mesh)
{
    if (mesh.Vertices.empty() || mesh.Indices.size() < 3)
        return;

    std::vector<glm::vec3> tangent(mesh.Vertices.size(), glm::vec3(0.0f));
    std::vector<glm::vec3> bitangent(mesh.Vertices.size(), glm::vec3(0.0f));
    bool anyAccumulated = false;

    for (size_t i = 0; i + 2 < mesh.Indices.size(); i += 3)
    {
        const uint32 i0 = mesh.Indices[i + 0];
        const uint32 i1 = mesh.Indices[i + 1];
        const uint32 i2 = mesh.Indices[i + 2];
        if (i0 >= mesh.Vertices.size() || i1 >= mesh.Vertices.size() || i2 >= mesh.Vertices.size())
            continue;

        const Vertex& v0 = mesh.Vertices[i0];
        const Vertex& v1 = mesh.Vertices[i1];
        const Vertex& v2 = mesh.Vertices[i2];
        const glm::vec3 p0(v0.Position[0], v0.Position[1], v0.Position[2]);
        const glm::vec3 p1(v1.Position[0], v1.Position[1], v1.Position[2]);
        const glm::vec3 p2(v2.Position[0], v2.Position[1], v2.Position[2]);
        const glm::vec2 uv0(v0.TexCoords[0], v0.TexCoords[1]);
        const glm::vec2 uv1(v1.TexCoords[0], v1.TexCoords[1]);
        const glm::vec2 uv2(v2.TexCoords[0], v2.TexCoords[1]);

        const glm::vec3 e1 = p1 - p0;
        const glm::vec3 e2 = p2 - p0;
        const glm::vec2 d1 = uv1 - uv0;
        const glm::vec2 d2 = uv2 - uv0;
        const float det = d1.x * d2.y - d1.y * d2.x;
        if (std::abs(det) <= 1e-12f)
            continue;

        const float r = 1.0f / det;
        const glm::vec3 sdir = (e1 * d2.y - e2 * d1.y) * r;
        const glm::vec3 tdir = (e2 * d1.x - e1 * d2.x) * r;
        tangent[i0] += sdir; tangent[i1] += sdir; tangent[i2] += sdir;
        bitangent[i0] += tdir; bitangent[i1] += tdir; bitangent[i2] += tdir;
        anyAccumulated = true;
    }

    if (!anyAccumulated)
        return;

    for (size_t i = 0; i < mesh.Vertices.size(); ++i)
    {
        Vertex& v = mesh.Vertices[i];
        glm::vec3 n(v.Normal[0], v.Normal[1], v.Normal[2]);
        n = ReferenceSafeNormalize(n, glm::vec3(0.0f, 1.0f, 0.0f));

        glm::vec3 t = tangent[i] - n * glm::dot(n, tangent[i]);
        t = ReferenceSafeNormalize(t, ReferenceFallbackTangent(n));

        const float handedness = glm::dot(glm::cross(n, t), bitangent[i]) < 0.0f ? -1.0f : 1.0f;
        v.Tangent[0] = t.x;
        v.Tangent[1] = t.y;
        v.Tangent[2] = t.z;
        v.Tangent[3] = handedness;
    }
}

Mesh ReferenceMorph(const Mesh& sourceMesh, const float* weights, size_t weightCount)
{
    Mesh out = sourceMesh;
    out.MorphTargets.clear();

    if (!weights || weightCount == 0 || sourceMesh.MorphTargets.empty() || sourceMesh.Vertices.empty())
        return out;

    const size_t vertexCount = sourceMesh.Vertices.size();
    const bool hadTangents = ReferenceMeshHasTangents(sourceMesh);
    bool normalsChanged = false;
    std::vector<bool> positionMoved(vertexCount, false);
    std::vector<bool> normalMoved(vertexCount, false);
    const size_t targetCount = std::min(weightCount, sourceMesh.MorphTargets.size());

    for (size_t targetIndex = 0; targetIndex < targetCount; ++targetIndex)
    {
        const float weight = weights[targetIndex];
        if (std::abs(weight) <= 1e-6f)
            continue;

        const MorphTarget& target = sourceMesh.MorphTargets[targetIndex];
        const size_t listedCount = target.VertexIndices.size();
        if (target.PositionDeltas.size() == listedCount * 3u)
        {
            for (size_t entry = 0; entry < listedCount; ++entry)
            {
                const uint32 vertexIndex = target.VertexIndices[entry];
                if (vertexIndex >= vertexCount)
                    continue;
                Vertex& v = out.Vertices[vertexIndex];
                const float* delta = target.PositionDeltas.data() + entry * 3u;
                v.Position[0] += delta[0] * weight;
                v.Position[1] += delta[1] * weight;
                v.Position[2] += delta[2] * weight;
                if (delta[0] != 0.0f || delta[1] != 0.0f || delta[2] != 0.0f)
                    positionMoved[vertexIndex] = true;
            }
        }
        if (!target.NormalDeltas.empty() && target.NormalDeltas.size() == listedCount * 3u)
        {
            normalsChanged = true;
            for (size_t entry = 0; entry < listedCount; ++entry)
            {
                const uint32 vertexIndex = target.VertexIndices[entry];
                if (vertexIndex >= vertexCount)
                    continue;
                Vertex& v = out.Vertices[vertexIndex];
                const float* delta = target.NormalDeltas.data() + entry * 3u;
                v.Normal[0] += delta[0] * weight;
                v.Normal[1] += delta[1] * weight;
                v.Normal[2] += delta[2] * weight;
                if (delta[0] != 0.0f || delta[1] != 0.0f || delta[2] != 0.0f)
                    normalMoved[vertexIndex] = true;
            }
        }
    }

    if (normalsChanged)
    {
        for (size_t vertexIndex = 0; vertexIndex < vertexCount; ++vertexIndex)
        {
            if (!normalMoved[vertexIndex])
                continue;
            Vertex& v = out.Vertices[vertexIndex];
            const float len2 = v.Normal[0] * v.Normal[0] + v.Normal[1] * v.Normal[1] + v.Normal[2] * v.Normal[2];
            if (len2 > 1e-12f)
            {
                const float invLen = 1.0f / std::sqrt(len2);
                v.Normal[0] *= invLen;
                v.Normal[1] *= invLen;
                v.Normal[2] *= invLen;
            }
        }
    }

    // The whole pass makes every frame; a vertex that did not move and has no triangle with a moved position then
    // gets the source's frame back.
    if (hadTangents)
    {
        ReferenceGenerateTangents(out);
        std::vector<bool> remade(vertexCount, false);
        for (size_t vertexIndex = 0; vertexIndex < vertexCount; ++vertexIndex)
            remade[vertexIndex] = positionMoved[vertexIndex] || normalMoved[vertexIndex];
        for (size_t i = 0; i + 2 < out.Indices.size(); i += 3)
        {
            const uint32 corners[3] = {out.Indices[i], out.Indices[i + 1], out.Indices[i + 2]};
            if (corners[0] >= vertexCount || corners[1] >= vertexCount || corners[2] >= vertexCount)
                continue;
            if (positionMoved[corners[0]] || positionMoved[corners[1]] || positionMoved[corners[2]])
                remade[corners[0]] = remade[corners[1]] = remade[corners[2]] = true;
        }
        for (size_t vertexIndex = 0; vertexIndex < vertexCount; ++vertexIndex)
        {
            const Vertex& source = sourceMesh.Vertices[vertexIndex];
            Vertex& v = out.Vertices[vertexIndex];
            if (!remade[vertexIndex])
                std::copy(std::begin(source.Tangent), std::end(source.Tangent), std::begin(v.Tangent));
            else if (source.Tangent[3] != 0.0f)
                v.Tangent[3] = source.Tangent[3];
        }
    }

    out.MinBounds[0] = out.MinBounds[1] = out.MinBounds[2] = std::numeric_limits<float>::max();
    out.MaxBounds[0] = out.MaxBounds[1] = out.MaxBounds[2] = std::numeric_limits<float>::lowest();
    for (const Vertex& v : out.Vertices)
    {
        for (int c = 0; c < 3; ++c)
        {
            out.MinBounds[c] = std::min(out.MinBounds[c], v.Position[c]);
            out.MaxBounds[c] = std::max(out.MaxBounds[c], v.Position[c]);
        }
    }

    return out;
}

// --- The face ---

// A skinned, coloured grid with a tangent frame along V that the generator does not make (it makes one along U) and
// whose handedness flips by row, and one long normal on a vertex
// that no normal delta reaches. Target k moves every tenth vertex from k % 10, so targets k and k + 10 share vertices;
// even targets carry normal deltas, and target 40 lists one vertex past the mesh.
Mesh MakeFace(size_t targetCount)
{
    Mesh mesh{};
    mesh.Name = "MorphFace";
    mesh.Vertices.resize(kVertexCount);
    for (uint32 row = 0; row < kRows; ++row)
    {
        for (uint32 column = 0; column < kColumns; ++column)
        {
            Vertex& v = mesh.Vertices[row * kColumns + column];
            v.Position[0] = static_cast<float>(column) * 0.01f;
            v.Position[1] = static_cast<float>(row) * 0.01f;
            v.Position[2] = 0.05f * std::sin(static_cast<float>(column) * 0.1f + static_cast<float>(row) * 0.07f);
            v.Normal[2] = 1.0f;
            v.TexCoords[0] = static_cast<float>(column) / static_cast<float>(kColumns - 1);
            v.TexCoords[1] = static_cast<float>(row) / static_cast<float>(kRows - 1);
            v.Tangent[1] = 1.0f;
            v.Tangent[3] = (row % 2 == 0) ? 1.0f : -1.0f;
        }
    }
    // kVertexCount - 1 is 9 modulo 10: only odd targets move it, and they carry no normal deltas. A weighted normal
    // delta elsewhere leaves this normal as the source has it.
    mesh.Vertices[kVertexCount - 1].Normal[2] = 2.0f;

    for (uint32 row = 0; row + 1 < kRows; ++row)
    {
        for (uint32 column = 0; column + 1 < kColumns; ++column)
        {
            const uint32 a = row * kColumns + column;
            const uint32 b = a + 1;
            const uint32 c = a + kColumns;
            const uint32 d = c + 1;
            mesh.Indices.insert(mesh.Indices.end(), {a, c, b, b, c, d});
        }
    }

    mesh.Color0.assign(static_cast<size_t>(kVertexCount) * 4u, 0.5f);
    mesh.Skinned = true;
    mesh.Joints0.assign(static_cast<size_t>(kVertexCount) * 4u, uint16{0});
    mesh.Weights0.assign(static_cast<size_t>(kVertexCount) * 4u, 0.25f);

    for (size_t targetIndex = 0; targetIndex < targetCount; ++targetIndex)
    {
        MorphTarget target{};
        target.Name = "shape";
        const float scale = 0.002f * static_cast<float>(targetIndex + 1);
        for (uint32 vertexIndex = static_cast<uint32>(targetIndex % kTargetStride); vertexIndex < kVertexCount;
             vertexIndex += kTargetStride)
        {
            target.VertexIndices.push_back(vertexIndex);
            target.PositionDeltas.insert(target.PositionDeltas.end(),
                                         {scale, -0.5f * scale, scale * static_cast<float>(vertexIndex % 7u)});
            target.TangentDeltas.insert(target.TangentDeltas.end(), {0.0f, scale, 0.0f});
        }
        if (targetIndex % 2u == 0u)
        {
            for (size_t entry = 0; entry < target.VertexIndices.size(); ++entry)
                target.NormalDeltas.insert(target.NormalDeltas.end(), {0.3f, 0.0f, -0.1f});
        }
        if (targetIndex == 40u)
        {
            target.VertexIndices.push_back(kVertexCount + 5u);
            target.PositionDeltas.insert(target.PositionDeltas.end(), {1.0f, 1.0f, 1.0f});
            target.NormalDeltas.insert(target.NormalDeltas.end(), {1.0f, 1.0f, 1.0f});
            target.TangentDeltas.insert(target.TangentDeltas.end(), {1.0f, 1.0f, 1.0f});
        }
        mesh.MorphTargets.push_back(std::move(target));
    }
    return mesh;
}

using FaceWeights = std::array<float, kFaceTargets>;

// Four targets move (1 and 11 share vertices); target 3 is under the threshold.
FaceWeights FirstEntityWeights()
{
    FaceWeights weights{};
    weights[1] = 0.8f;
    weights[3] = 1e-7f;
    weights[11] = -0.35f;
    weights[25] = 0.5f;
    weights[40] = 1.0f;
    return weights;
}

FaceWeights SecondEntityWeights()
{
    FaceWeights weights{};
    weights[1] = 0.2f;
    weights[12] = 0.9f;
    weights[25] = -0.6f;
    weights[59] = 0.3f;
    return weights;
}

void ExpectSameBits(const Mesh& expected, const Mesh& actual)
{
    ASSERT_EQ(expected.Vertices.size(), actual.Vertices.size());
    EXPECT_EQ(std::memcmp(expected.Vertices.data(), actual.Vertices.data(), expected.Vertices.size() * sizeof(Vertex)), 0)
        << "a vertex differs from the whole-copy morph";
    EXPECT_EQ(std::memcmp(expected.MinBounds, actual.MinBounds, sizeof(expected.MinBounds)), 0);
    EXPECT_EQ(std::memcmp(expected.MaxBounds, actual.MaxBounds, sizeof(expected.MaxBounds)), 0);
    EXPECT_EQ(expected.Name, actual.Name);
    EXPECT_EQ(expected.Indices, actual.Indices);
    EXPECT_EQ(expected.Color0, actual.Color0);
    EXPECT_EQ(expected.Skinned, actual.Skinned);
    EXPECT_EQ(expected.Joints0, actual.Joints0);
    EXPECT_EQ(expected.Weights0, actual.Weights0);
    EXPECT_EQ(expected.MorphTargetDefaultWeights, actual.MorphTargetDefaultWeights);
    EXPECT_TRUE(actual.MorphTargets.empty());
}

// The allocations of one morph into empty buffers, by count, and their bytes. Bytes is the largest size_t
// when the record could not hold every allocation.
struct FirstChange
{
    std::uint64_t Count = 0;
    std::size_t Bytes = 0;
};

// --- Every field of Mesh, for the test that sends two meshes through one buffer set ---

template <typename T>
bool SameBytes(const Vector<T>& expected, const Vector<T>& actual)
{
    return expected.size() == actual.size() &&
           (expected.empty() || std::memcmp(expected.data(), actual.data(), expected.size() * sizeof(T)) == 0);
}

bool SameVertexBlocks(const Vector<Vector<Vertex>>& expected, const Vector<Vector<Vertex>>& actual)
{
    if (expected.size() != actual.size())
        return false;
    for (size_t i = 0; i < expected.size(); ++i)
    {
        if (!SameBytes(expected[i], actual[i]))
            return false;
    }
    return true;
}

bool SameLevelStreams(const Vector<MeshLevelStreams>& expected, const Vector<MeshLevelStreams>& actual)
{
    if (expected.size() != actual.size())
        return false;
    for (size_t i = 0; i < expected.size(); ++i)
    {
        const MeshLevelStreams& e = expected[i];
        const MeshLevelStreams& a = actual[i];
        if (e.Joints0 != a.Joints0 || e.Weights0 != a.Weights0 || e.Joints1 != a.Joints1 ||
            e.Weights1 != a.Weights1 || e.TexCoords1 != a.TexCoords1 || e.ExtraTexCoords != a.ExtraTexCoords)
            return false;
    }
    return true;
}

// Compares all 34 fields by name. A new field of Mesh stops this from compiling: copy it in
// CopyMeshWithoutMorphTargets, give it a value in MakeEveryFieldMesh, then compare it here.
void ExpectEveryFieldEqual(const Mesh& expected, const Mesh& actual)
{
    const auto& [eName, eVertices, eIndices, eExtraLods, eExtraLodErrors, eExtraLodSloppy, eContinuationLodCount,
                 eErrorOnlyLodCount, eExtraLodVertices, eExtraLodColor0, eExtraLodStreams, eAuthoredLods,
                 eExtraLodCoverage, eColor0, eTexCoords1, eExtraTexCoords, eMorphTargets, eMorphTargetDefaultWeights,
                 eMaterialIndex,
                 ePrimitiveTopology,
                 eSourceNodeIndex, eSourceNodeParentIndex, eSourceNodeName, eSourceNodeTransform,
                 eSourceNodeLocalTransform, eExtraPlacements, eCopyOfNodeIndex, eSkinned, eJoints0, eWeights0, eJoints1,
                 eWeights1, eMinBounds, eMaxBounds] = expected;
    const auto& [aName, aVertices, aIndices, aExtraLods, aExtraLodErrors, aExtraLodSloppy, aContinuationLodCount,
                 aErrorOnlyLodCount, aExtraLodVertices, aExtraLodColor0, aExtraLodStreams, aAuthoredLods,
                 aExtraLodCoverage, aColor0, aTexCoords1, aExtraTexCoords, aMorphTargets, aMorphTargetDefaultWeights,
                 aMaterialIndex,
                 aPrimitiveTopology,
                 aSourceNodeIndex, aSourceNodeParentIndex, aSourceNodeName, aSourceNodeTransform,
                 aSourceNodeLocalTransform, aExtraPlacements, aCopyOfNodeIndex, aSkinned, aJoints0, aWeights0, aJoints1,
                 aWeights1, aMinBounds, aMaxBounds] = actual;
    EXPECT_EQ(eName, aName);
    EXPECT_TRUE(SameBytes(eVertices, aVertices)) << "Vertices";
    EXPECT_EQ(eIndices, aIndices);
    EXPECT_EQ(eExtraLods, aExtraLods);
    EXPECT_EQ(eExtraLodErrors, aExtraLodErrors);
    EXPECT_EQ(eExtraLodSloppy, aExtraLodSloppy);
    EXPECT_EQ(eContinuationLodCount, aContinuationLodCount);
    EXPECT_EQ(eErrorOnlyLodCount, aErrorOnlyLodCount);
    EXPECT_TRUE(SameVertexBlocks(eExtraLodVertices, aExtraLodVertices)) << "ExtraLODVertices";
    EXPECT_EQ(eExtraLodColor0, aExtraLodColor0);
    EXPECT_TRUE(SameLevelStreams(eExtraLodStreams, aExtraLodStreams)) << "ExtraLODStreams";
    EXPECT_EQ(eAuthoredLods, aAuthoredLods);
    EXPECT_EQ(eExtraLodCoverage, aExtraLodCoverage);
    EXPECT_EQ(eColor0, aColor0);
    EXPECT_EQ(eTexCoords1, aTexCoords1);
    EXPECT_EQ(eExtraTexCoords, aExtraTexCoords);
    EXPECT_TRUE(eMorphTargets.empty());
    EXPECT_TRUE(aMorphTargets.empty()) << "MorphTargets";
    EXPECT_EQ(eMorphTargetDefaultWeights, aMorphTargetDefaultWeights);
    EXPECT_EQ(eMaterialIndex, aMaterialIndex);
    EXPECT_EQ(ePrimitiveTopology, aPrimitiveTopology);
    EXPECT_EQ(eSourceNodeIndex, aSourceNodeIndex);
    EXPECT_EQ(eSourceNodeParentIndex, aSourceNodeParentIndex);
    EXPECT_EQ(eSourceNodeName, aSourceNodeName);
    EXPECT_EQ(std::memcmp(eSourceNodeTransform, aSourceNodeTransform, sizeof(eSourceNodeTransform)), 0)
        << "SourceNodeTransform";
    EXPECT_EQ(std::memcmp(eSourceNodeLocalTransform, aSourceNodeLocalTransform, sizeof(eSourceNodeLocalTransform)), 0)
        << "SourceNodeLocalTransform";
    EXPECT_TRUE(SameBytes(eExtraPlacements, aExtraPlacements)) << "ExtraPlacements";
    EXPECT_EQ(eCopyOfNodeIndex, aCopyOfNodeIndex);
    EXPECT_EQ(eSkinned, aSkinned);
    EXPECT_EQ(eJoints0, aJoints0);
    EXPECT_EQ(eWeights0, aWeights0);
    EXPECT_EQ(eJoints1, aJoints1);
    EXPECT_EQ(eWeights1, aWeights1);
    EXPECT_EQ(std::memcmp(eMinBounds, aMinBounds, sizeof(eMinBounds)), 0) << "MinBounds";
    EXPECT_EQ(std::memcmp(eMaxBounds, aMaxBounds, sizeof(eMaxBounds)), 0) << "MaxBounds";
}

// Four vertices with a tangent frame and a value other than the default in every field, two targets.
Mesh MakeEveryFieldMesh()
{
    Mesh mesh{};
    mesh.Name = "EveryField";
    mesh.Vertices.resize(4);
    for (uint32 i = 0; i < 4; ++i)
    {
        Vertex& v = mesh.Vertices[i];
        v.Position[0] = static_cast<float>(i % 2u);
        v.Position[1] = static_cast<float>(i / 2u);
        v.Normal[2] = 1.0f;
        v.TexCoords[0] = v.Position[0];
        v.TexCoords[1] = v.Position[1];
        v.Tangent[0] = 1.0f;
    }
    mesh.Indices = {0, 2, 1, 1, 2, 3};
    mesh.ExtraLODs = {{0, 2, 1}};
    mesh.ExtraLODErrors = {0.25f};
    mesh.ExtraLODSloppy = {1};
    mesh.ContinuationLODCount = 1;
    mesh.ErrorOnlyLODCount = 1;
    mesh.ExtraLODVertices = {{mesh.Vertices[0], mesh.Vertices[1], mesh.Vertices[2]}};
    mesh.ExtraLODColor0 = {Vector<float>(12, 0.1f)};
    mesh.ExtraLODStreams = {MeshLevelStreams{{1, 2, 3, 4}, {0.4f}, {5}, {0.2f}, {0.7f, 0.8f}, {{0.9f}}}};
    mesh.AuthoredLODs = true;
    mesh.ExtraLODCoverage = {0.5f};
    mesh.Color0.assign(16, 0.75f);
    mesh.TexCoords1.assign(8, 0.3f);
    mesh.ExtraTexCoords = {Vector<float>(8, 0.6f)};
    mesh.MorphTargetDefaultWeights = {0.1f, 0.2f};
    mesh.MaterialIndex = 3;
    mesh.PrimitiveTopology = MeshPrimitiveTopology::Lines;
    mesh.SourceNodeIndex = 4;
    mesh.SourceNodeParentIndex = 2;
    mesh.SourceNodeName = "Head";
    mesh.SourceNodeTransform[12] = 5.0f;
    mesh.SourceNodeLocalTransform[13] = 6.0f;
    MeshPlacement placement{};
    placement.SourceNodeIndex = 7;
    mesh.ExtraPlacements = {placement};
    mesh.CopyOfNodeIndex = 8;
    mesh.Skinned = true;
    mesh.Joints0.assign(16, uint16{2});
    mesh.Weights0.assign(16, 0.25f);
    mesh.Joints1.assign(16, uint16{3});
    mesh.Weights1.assign(16, 0.125f);
    mesh.MinBounds[0] = -1.0f;
    mesh.MaxBounds[2] = 6.0f;

    MorphTarget lift{};
    lift.VertexIndices = {1, 3};
    lift.PositionDeltas = {0.0f, 0.0f, 0.5f, 0.0f, 0.0f, 0.25f};
    lift.NormalDeltas = {0.2f, 0.0f, 0.0f, 0.0f, 0.2f, 0.0f};
    MorphTarget push{};
    push.VertexIndices = {0};
    push.PositionDeltas = {0.1f, 0.0f, 0.0f};
    mesh.MorphTargets = {lift, push};
    return mesh;
}

// Three vertices without a tangent frame, one target; every other field keeps its default.
Mesh MakeBareMesh()
{
    Mesh mesh{};
    mesh.Name = "Bare";
    mesh.Vertices.resize(3);
    mesh.Vertices[1].Position[0] = 1.0f;
    mesh.Vertices[2].Position[1] = 1.0f;
    for (Vertex& v : mesh.Vertices)
        v.Normal[2] = 1.0f;
    mesh.Indices = {0, 2, 1};
    MorphTarget raise{};
    raise.VertexIndices = {2};
    raise.PositionDeltas = {0.0f, 0.0f, 1.0f};
    mesh.MorphTargets = {raise};
    return mesh;
}

FirstChange MorphIntoEmptyBuffers(const Mesh& source)
{
    FaceWeights weights{};
    weights[0] = 0.5f;
    MorphedMeshBuffers buffers;
    FirstChange change;
    Memory::Testing::ScopedAllocationRecord record;
    {
        Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
        MorphMeshInto(source, weights.data(), weights.size(), buffers);
        change.Count = allocations.Count();
    }
    if (change.Count > record.RecordedCount())
        return FirstChange{change.Count, std::numeric_limits<std::size_t>::max()};
    // The window counts every thread; the morph runs on this one, so another thread's allocation is left out.
    change.Count = 0;
    for (std::uint32_t i = 0; i < record.RecordedCount(); ++i)
    {
        if (record.At(i).Thread != std::this_thread::get_id())
            continue;
        ++change.Count;
        change.Bytes += record.At(i).Bytes;
    }
    return change;
}

// --- A flat strip with frames of its own ---

constexpr uint32 kStripColumns = 5;
constexpr uint32 kStripRows = 3;
// Target 0 lifts corner 0, whose only triangle is (0, 5, 1). Target 1 lists inner vertex 7 with a zero position
// delta and turns its normal.
constexpr uint32 kLiftedCorner = 0;
constexpr uint32 kTurnedVertex = 7;

// The frames point along V with handedness -1, as a file can bring them; the generator makes them along U.
Mesh MakeFramedStrip()
{
    Mesh mesh{};
    mesh.Vertices.resize(kStripColumns * kStripRows);
    for (uint32 row = 0; row < kStripRows; ++row)
    {
        for (uint32 column = 0; column < kStripColumns; ++column)
        {
            Vertex& v = mesh.Vertices[row * kStripColumns + column];
            v.Position[0] = static_cast<float>(column);
            v.Position[1] = static_cast<float>(row);
            v.Normal[2] = 1.0f;
            v.TexCoords[0] = static_cast<float>(column) / static_cast<float>(kStripColumns - 1);
            v.TexCoords[1] = static_cast<float>(row) / static_cast<float>(kStripRows - 1);
            v.Tangent[1] = 1.0f;
            v.Tangent[3] = -1.0f;
        }
    }
    for (uint32 row = 0; row + 1 < kStripRows; ++row)
    {
        for (uint32 column = 0; column + 1 < kStripColumns; ++column)
        {
            const uint32 a = row * kStripColumns + column;
            const uint32 b = a + 1;
            const uint32 c = a + kStripColumns;
            const uint32 d = c + 1;
            mesh.Indices.insert(mesh.Indices.end(), {a, c, b, b, c, d});
        }
    }

    MorphTarget lift{};
    lift.VertexIndices = {kLiftedCorner};
    lift.PositionDeltas = {0.0f, 0.0f, 0.5f};
    mesh.MorphTargets.push_back(std::move(lift));
    MorphTarget turn{};
    turn.VertexIndices = {kTurnedVertex};
    turn.PositionDeltas = {0.0f, 0.0f, 0.0f};
    turn.NormalDeltas = {0.5f, 0.0f, 0.0f};
    mesh.MorphTargets.push_back(std::move(turn));
    return mesh;
}

// The vertices in `reached` have the whole pass's frame of the morphed strip and differ from the source's; every
// other vertex has the source's frame.
void ExpectFramesRemadeOnlyAt(const Mesh& strip, const Mesh& morphed, std::initializer_list<uint32> reached)
{
    Mesh wholePass = morphed;
    ReferenceGenerateTangents(wholePass);
    for (uint32 vertexIndex = 0; vertexIndex < strip.Vertices.size(); ++vertexIndex)
    {
        const float* actual = morphed.Vertices[vertexIndex].Tangent;
        const float* source = strip.Vertices[vertexIndex].Tangent;
        if (std::find(reached.begin(), reached.end(), vertexIndex) == reached.end())
        {
            EXPECT_EQ(std::memcmp(source, actual, sizeof(float) * 4u), 0) << "vertex " << vertexIndex << " lost its frame";
            continue;
        }
        float expected[4];
        std::copy(wholePass.Vertices[vertexIndex].Tangent, wholePass.Vertices[vertexIndex].Tangent + 3, expected);
        expected[3] = source[3];
        EXPECT_EQ(std::memcmp(expected, actual, sizeof(expected)), 0) << "vertex " << vertexIndex << " is not the whole pass";
        EXPECT_NE(std::memcmp(source, actual, sizeof(float) * 4u), 0) << "vertex " << vertexIndex << " kept a stale frame";
    }
}

} // namespace

TEST(MorphMeshIntoTests, MatchesTheWholeCopyMorphToTheBit)
{
    const Mesh face = MakeFace(kFaceTargets);
    for (const FaceWeights& weights : {FirstEntityWeights(), SecondEntityWeights(), FaceWeights{}})
    {
        const Mesh expected = ReferenceMorph(face, weights.data(), weights.size());
        MorphedMeshBuffers buffers;
        MorphMeshInto(face, weights.data(), weights.size(), buffers);
        ExpectSameBits(expected, buffers.Output);
        ExpectSameBits(expected, CreateMorphedMesh(face, weights.data(), weights.size()));
    }
}

TEST(MorphMeshIntoTests, AppliesOnlyTheTargetsWithAWeight)
{
    const Mesh face = MakeFace(kFaceTargets);
    const FaceWeights weights = FirstEntityWeights();
    MorphedMeshBuffers buffers;
    EXPECT_EQ(MorphMeshInto(face, weights.data(), weights.size(), buffers), 4u)
        << "4 of the 60 targets have a weight over the threshold";
}

TEST(MorphMeshIntoTests, TwoEntitiesWithDifferentWeightsShareTheBuffers)
{
    const Mesh face = MakeFace(kFaceTargets);
    const FaceWeights first = FirstEntityWeights();
    const FaceWeights second = SecondEntityWeights();
    const Mesh expectedFirst = ReferenceMorph(face, first.data(), first.size());
    const Mesh expectedSecond = ReferenceMorph(face, second.data(), second.size());

    MorphedMeshBuffers buffers;
    MorphMeshInto(face, first.data(), first.size(), buffers);
    ExpectSameBits(expectedFirst, buffers.Output);
    MorphMeshInto(face, second.data(), second.size(), buffers);
    ExpectSameBits(expectedSecond, buffers.Output);
    MorphMeshInto(face, first.data(), first.size(), buffers);
    ExpectSameBits(expectedFirst, buffers.Output);
}

TEST(MorphMeshIntoTests, AWeightBackToZeroLeavesNoTraceOfItsTarget)
{
    const Mesh face = MakeFace(kFaceTargets);
    const FaceWeights moving = FirstEntityWeights();
    FaceWeights oneBack = moving;
    oneBack[25] = 0.0f;
    const FaceWeights allBack{};

    MorphedMeshBuffers buffers;
    MorphMeshInto(face, moving.data(), moving.size(), buffers);
    MorphMeshInto(face, oneBack.data(), oneBack.size(), buffers);
    ExpectSameBits(ReferenceMorph(face, oneBack.data(), oneBack.size()), buffers.Output);
    MorphMeshInto(face, allBack.data(), allBack.size(), buffers);
    ExpectSameBits(ReferenceMorph(face, allBack.data(), allBack.size()), buffers.Output);
}

// A moved position remakes the frames of its triangles' corners; a turned normal remakes the frame of its own vertex.
TEST(MorphMeshIntoTests, AShapeRemakesOnlyTheFramesItReaches)
{
    const Mesh strip = MakeFramedStrip();
    const float lift[] = {1.0f, 0.0f};
    const float turn[] = {0.0f, 1.0f};
    MorphedMeshBuffers buffers;
    MorphMeshInto(strip, lift, 2, buffers);
    ExpectFramesRemadeOnlyAt(strip, buffers.Output, {kLiftedCorner, kLiftedCorner + 1, kLiftedCorner + kStripColumns});
    MorphMeshInto(strip, turn, 2, buffers);
    ExpectFramesRemadeOnlyAt(strip, buffers.Output, {kTurnedVertex});
}

// With no UV area anywhere the whole pass writes no frame, so neither shape changes one.
TEST(MorphMeshIntoTests, AMeshWithoutUVAreaKeepsEveryFrame)
{
    Mesh strip = MakeFramedStrip();
    for (Vertex& v : strip.Vertices)
    {
        v.TexCoords[0] = 0.5f;
        v.TexCoords[1] = 0.5f;
    }
    const float both[] = {1.0f, 1.0f};
    MorphedMeshBuffers buffers;
    MorphMeshInto(strip, both, 2, buffers);
    ExpectFramesRemadeOnlyAt(strip, buffers.Output, {});
}

// The first quad's UVs collapse to one point, so every triangle at the lifted triangle's corners has no UV area while
// the rest of the strip has some: those corners get the whole pass's fallback frame, not the source's.
TEST(MorphMeshIntoTests, AShapeWhoseTrianglesHaveNoUVAreaGetsTheFallbackFrame)
{
    Mesh strip = MakeFramedStrip();
    for (const uint32 vertexIndex : {kLiftedCorner, kLiftedCorner + 1, kLiftedCorner + kStripColumns,
                                     kLiftedCorner + kStripColumns + 1})
    {
        strip.Vertices[vertexIndex].TexCoords[0] = 0.0f;
        strip.Vertices[vertexIndex].TexCoords[1] = 0.0f;
    }
    const float lift[] = {1.0f, 0.0f};
    MorphedMeshBuffers buffers;
    MorphMeshInto(strip, lift, 2, buffers);
    ExpectFramesRemadeOnlyAt(strip, buffers.Output, {kLiftedCorner, kLiftedCorner + 1, kLiftedCorner + kStripColumns});
}

TEST(MorphMeshIntoTests, ALaterChangeAllocatesNothing)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;

    const Mesh face = MakeFace(kFaceTargets);
    const FaceWeights first = FirstEntityWeights();
    const FaceWeights second = SecondEntityWeights();
    FaceWeights oneBack = first;
    oneBack[25] = 0.0f;

    MorphedMeshBuffers buffers;
    MorphMeshInto(face, first.data(), first.size(), buffers);

    Memory::AllocationCountScope allocations(Memory::CountWindow::ThisThread);
    MorphMeshInto(face, second.data(), second.size(), buffers);
    MorphMeshInto(face, oneBack.data(), oneBack.size(), buffers);
    MorphMeshInto(face, first.data(), first.size(), buffers);
    EXPECT_EQ(allocations.Count(), 0u) << "a change with standing buffers allocated";
}

// The first change copies the source into empty buffers, so what it asks of the allocator is what it copies.
TEST(MorphMeshIntoTests, TheFirstChangeCopiesTheSameBytesForSixtyTargetsAsForOne)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;

    const FirstChange oneTarget = MorphIntoEmptyBuffers(MakeFace(1));
    const FirstChange sixtyTargets = MorphIntoEmptyBuffers(MakeFace(kFaceTargets));
    ASSERT_LE(oneTarget.Count, Memory::Testing::ScopedAllocationRecord::kCapacity);
    EXPECT_EQ(sixtyTargets.Count, oneTarget.Count) << "the copy grows with the target count";
    EXPECT_EQ(sixtyTargets.Bytes, oneTarget.Bytes) << "the copy grows with the target count";
    EXPECT_GE(oneTarget.Bytes, static_cast<std::size_t>(kVertexCount) * sizeof(Vertex))
        << "the first change must copy the vertices";
}

// Each field of the first mesh differs from its default and from the second mesh's, so a field that is not copied
// fails at least one comparison. Buffers that already hold targets end with none.
TEST(MorphMeshIntoTests, TwoMeshesThroughOneBufferSetKeepEveryFieldOfEach)
{
    const Mesh full = MakeEveryFieldMesh();
    const Mesh bare = MakeBareMesh();
    const float fullWeights[] = {0.5f, -0.25f};
    const float fullAtRest[] = {0.0f, 0.0f};
    const float bareWeights[] = {0.7f};

    MorphedMeshBuffers buffers;
    buffers.Output.MorphTargets = full.MorphTargets;
    MorphMeshInto(full, fullWeights, 2, buffers);
    ExpectEveryFieldEqual(ReferenceMorph(full, fullWeights, 2), buffers.Output);
    MorphMeshInto(bare, bareWeights, 1, buffers);
    ExpectEveryFieldEqual(ReferenceMorph(bare, bareWeights, 1), buffers.Output);
    MorphMeshInto(full, fullAtRest, 2, buffers);
    ExpectEveryFieldEqual(ReferenceMorph(full, fullAtRest, 2), buffers.Output);
}

// A face at rest keeps the buffers; they go when no entity has a mesh with targets. The registry has no device.
TEST(MorphMeshIntoTests, TheSystemReleasesItsBuffersWhenNoMeshWithTargetsIsLeft)
{
    Engine::Renderer::RenderServices renderServices;
    const GUID modelGuid = GUID::Generate();
    auto model = std::make_unique<ModelAsset>(modelGuid, std::filesystem::path("Synthetic://MorphBuffersRelease"));
    Vector<Mesh> meshes;
    meshes.push_back(MakeBareMesh());
    model->SetMeshesForTest(std::move(meshes));
    ASSERT_TRUE(model->IsLoaded());

    Engine::Renderer::MorphTargetSystem morphSystem(&renderServices);
    morphSystem.SetModelResolverForTest([&](const GUID& guid) { return guid == modelGuid ? model.get() : nullptr; });

    ECS::World world(nullptr);
    ECS::Entity face = world.Create();
    Components::MeshRenderer renderer{};
    renderer.modelAssetGuid.Set(modelGuid);
    face.Set(renderer);
    Components::MorphTargetWeights weights{};
    weights.weights[0] = 1.0f;
    face.Set(weights);
    world.ProcessCommands();

    constexpr float32 kDt = 1.0f / 60.0f;
    morphSystem.Update(world, kDt);
    EXPECT_TRUE(morphSystem.HoldsMorphBuffersForTest()) << "a moving face makes the buffers";

    if (auto* atRest = world.GetComponentForWrite<Components::MorphTargetWeights>(face.GetHandle()))
        atRest->weights[0] = 0.0f;
    morphSystem.Update(world, kDt);
    EXPECT_TRUE(morphSystem.HoldsMorphBuffersForTest()) << "a face at rest released the buffers";

    face.Destroy();
    world.ProcessCommands();
    morphSystem.Update(world, kDt);
    EXPECT_FALSE(morphSystem.HoldsMorphBuffersForTest()) << "the buffers outlived the last mesh with targets";
}
