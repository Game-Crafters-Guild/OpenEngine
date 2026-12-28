#include "Assets/ModelAsset.h"
#include "Assets/ImportedMaterialCache.h"
#include "Assets/MeshLODGeometry.h"
#include "FileSystem/Content/ContentSources.h"
#include "FileSystem/FileReadQueue.h"
#include "FileSystem/SharedFileRead.h"
#include "Types/ByteBuffer.h"
#include "AssetCore/SubassetDeriveKeys.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetDecodeCancellation.h"
#include "Assets/AssetDecodeInputFiles.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Core/Engine.h"
#include "Assets/AuthoredLodImport.h"
#include "Assets/LodAssetSettings.h"
#include "Assets/ModelAssetSettings.h"
#include "ModelImageReference.h"
#include "UndrivenMorphDefaults.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "Assets/MeshLODCache.h"
#include "Assets/MeshLODGenerator.h"
#include "Logger/Logger.h"
#include "Types/Fnv1a.h"
#include "Types/FormatNumber.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "Types/Types.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"

#include "Animation/Humanoid/HumanoidImport.h"
#include "Animation/Humanoid/HumanoidRig.h"
#include "Animation/Skeleton/SkeletonProfile.h"
#include "Assets/RuntimeHumanoidProfile.h"

#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/quaternion.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <sstream>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <cmath>
#include <mutex>
#include <optional>
#include <string_view>
#include <system_error>

namespace GameEngine {

static bool MeshHasTangents(const Mesh& mesh)
{
    for (const Vertex& v : mesh.Vertices)
    {
        if ((v.Tangent[0] * v.Tangent[0] + v.Tangent[1] * v.Tangent[1] + v.Tangent[2] * v.Tangent[2]) > 1e-10f)
            return true;
    }
    return false;
}

static glm::vec3 SafeNormalize(const glm::vec3& v, const glm::vec3& fallback)
{
    const float len2 = glm::dot(v, v);
    if (len2 <= 1e-12f)
        return fallback;
    return v * (1.0f / std::sqrt(len2));
}

static glm::vec3 BuildFallbackTangent(const glm::vec3& n)
{
    const glm::vec3 axis = std::abs(n.y) < 0.999f
        ? glm::vec3(0.0f, 1.0f, 0.0f)
        : glm::vec3(1.0f, 0.0f, 0.0f);
    return SafeNormalize(glm::cross(axis, n), glm::vec3(1.0f, 0.0f, 0.0f));
}

// The tangent and bitangent directions of the triangle that starts at `first` in the index list. False when an
// index is past the vertices or the triangle has no area in UV space.
static bool TriangleFrameDirections(const Mesh& mesh, size_t first, glm::vec3& sdir, glm::vec3& tdir)
{
    const uint32 i0 = mesh.Indices[first + 0];
    const uint32 i1 = mesh.Indices[first + 1];
    const uint32 i2 = mesh.Indices[first + 2];
    if (i0 >= mesh.Vertices.size() || i1 >= mesh.Vertices.size() || i2 >= mesh.Vertices.size())
        return false;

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
        return false;

    const float r = 1.0f / det;
    sdir = (e1 * d2.y - e2 * d1.y) * r;
    tdir = (e2 * d1.x - e1 * d2.x) * r;
    return true;
}

// Writes the frame of `v` from its summed directions, made orthogonal to its normal.
static void WriteVertexFrame(Vertex& v, const glm::vec3& tangentSum, const glm::vec3& bitangentSum)
{
    glm::vec3 n(v.Normal[0], v.Normal[1], v.Normal[2]);
    n = SafeNormalize(n, glm::vec3(0.0f, 1.0f, 0.0f));

    glm::vec3 t = tangentSum - n * glm::dot(n, tangentSum);
    t = SafeNormalize(t, BuildFallbackTangent(n));

    const float handedness = glm::dot(glm::cross(n, t), bitangentSum) < 0.0f ? -1.0f : 1.0f;
    v.Tangent[0] = t.x;
    v.Tangent[1] = t.y;
    v.Tangent[2] = t.z;
    v.Tangent[3] = handedness;
}

// Makes the tangent frame of every vertex from the triangles. `tangent` and `bitangent` are sum arrays that
// keep their capacity between calls. The mesh has vertices and at least one triangle.
static void WriteMeshTangents(Mesh& mesh, Vector<glm::vec3>& tangent, Vector<glm::vec3>& bitangent)
{
    tangent.assign(mesh.Vertices.size(), glm::vec3(0.0f));
    bitangent.assign(mesh.Vertices.size(), glm::vec3(0.0f));
    bool anyAccumulated = false;

    for (size_t i = 0; i + 2 < mesh.Indices.size(); i += 3)
    {
        glm::vec3 sdir;
        glm::vec3 tdir;
        if (!TriangleFrameDirections(mesh, i, sdir, tdir))
            continue;
        const uint32 i0 = mesh.Indices[i + 0];
        const uint32 i1 = mesh.Indices[i + 1];
        const uint32 i2 = mesh.Indices[i + 2];
        tangent[i0] += sdir; tangent[i1] += sdir; tangent[i2] += sdir;
        bitangent[i0] += tdir; bitangent[i1] += tdir; bitangent[i2] += tdir;
        anyAccumulated = true;
    }

    if (!anyAccumulated)
        return;

    for (size_t i = 0; i < mesh.Vertices.size(); ++i)
        WriteVertexFrame(mesh.Vertices[i], tangent[i], bitangent[i]);
}

static bool AnyTriangleHasUVArea(const Mesh& mesh)
{
    glm::vec3 sdir;
    glm::vec3 tdir;
    for (size_t i = 0; i + 2 < mesh.Indices.size(); i += 3)
    {
        if (TriangleFrameDirections(mesh, i, sdir, tdir))
            return true;
    }
    return false;
}

// What a morph did to a vertex, one byte per vertex in MorphedMeshBuffers::VertexMarks.
constexpr uint8 kPositionMoved = 1u;
constexpr uint8 kNormalMoved = 2u;
constexpr uint8 kFrameRemade = 4u;

// Remakes the frame of each moved vertex and of each vertex that shares a triangle with a moved position, with the
// bits WriteMeshTangents gives it: its sums run over all its triangles in index order. Every other vertex keeps its
// frame. On return every vertex with a remade frame has a nonzero mark.
static void WriteMovedTangents(Mesh& mesh, Vector<uint8>& marks, Vector<glm::vec3>& tangent,
                               Vector<glm::vec3>& bitangent)
{
    const size_t vertexCount = mesh.Vertices.size();
    const Vector<uint32>& indices = mesh.Indices;
    for (size_t i = 0; i + 2 < indices.size(); i += 3)
    {
        const uint32 i0 = indices[i + 0];
        const uint32 i1 = indices[i + 1];
        const uint32 i2 = indices[i + 2];
        if (i0 >= vertexCount || i1 >= vertexCount || i2 >= vertexCount)
            continue;
        if (((marks[i0] | marks[i1] | marks[i2]) & kPositionMoved) != 0)
        {
            marks[i0] |= kFrameRemade;
            marks[i1] |= kFrameRemade;
            marks[i2] |= kFrameRemade;
        }
    }

    tangent.resize(vertexCount);
    bitangent.resize(vertexCount);
    for (size_t v = 0; v < vertexCount; ++v)
    {
        if (marks[v] == 0)
            continue;
        tangent[v] = glm::vec3(0.0f);
        bitangent[v] = glm::vec3(0.0f);
    }

    bool anyAccumulated = false;
    for (size_t i = 0; i + 2 < indices.size(); i += 3)
    {
        const uint32 i0 = indices[i + 0];
        const uint32 i1 = indices[i + 1];
        const uint32 i2 = indices[i + 2];
        if (i0 >= vertexCount || i1 >= vertexCount || i2 >= vertexCount || (marks[i0] | marks[i1] | marks[i2]) == 0)
            continue;
        glm::vec3 sdir;
        glm::vec3 tdir;
        if (!TriangleFrameDirections(mesh, i, sdir, tdir))
            continue;
        for (const uint32 corner : {i0, i1, i2})
        {
            if (marks[corner] == 0)
                continue;
            tangent[corner] += sdir;
            bitangent[corner] += tdir;
        }
        anyAccumulated = true;
    }

    // The whole pass leaves every frame as it is when no triangle of the mesh has UV area.
    if (!anyAccumulated && !AnyTriangleHasUVArea(mesh))
        return;

    for (size_t v = 0; v < vertexCount; ++v)
    {
        if (marks[v] != 0)
            WriteVertexFrame(mesh.Vertices[v], tangent[v], bitangent[v]);
    }
}

void GenerateMeshTangents(Mesh& mesh, bool forceRegenerate)
{
    if (mesh.Vertices.empty() || mesh.Indices.size() < 3)
        return;
    if (!forceRegenerate && MeshHasTangents(mesh))
        return;

    Vector<glm::vec3> tangent;
    Vector<glm::vec3> bitangent;
    WriteMeshTangents(mesh, tangent, bitangent);
}

// Copies every field of `source` but its morph targets, and leaves `out` with none. A copy into a mesh whose
// streams have the same sizes reuses their storage.
static void CopyMeshWithoutMorphTargets(const Mesh& source, Mesh& out)
{
    out.Name = source.Name;
    out.Vertices = source.Vertices;
    out.Indices = source.Indices;
    out.ExtraLODs = source.ExtraLODs;
    out.ExtraLODErrors = source.ExtraLODErrors;
    out.ExtraLODSloppy = source.ExtraLODSloppy;
    out.ContinuationLODCount = source.ContinuationLODCount;
    out.ErrorOnlyLODCount = source.ErrorOnlyLODCount;
    out.ExtraLODVertices = source.ExtraLODVertices;
    out.ExtraLODColor0 = source.ExtraLODColor0;
    out.ExtraLODStreams = source.ExtraLODStreams;
    out.AuthoredLODs = source.AuthoredLODs;
    out.ExtraLODCoverage = source.ExtraLODCoverage;
    out.Color0 = source.Color0;
    out.TexCoords1 = source.TexCoords1;
    out.ExtraTexCoords = source.ExtraTexCoords;
    out.MorphTargets.clear();
    out.MorphTargetDefaultWeights = source.MorphTargetDefaultWeights;
    out.MaterialIndex = source.MaterialIndex;
    out.PrimitiveTopology = source.PrimitiveTopology;
    out.SourceNodeIndex = source.SourceNodeIndex;
    out.SourceNodeParentIndex = source.SourceNodeParentIndex;
    out.SourceNodeName = source.SourceNodeName;
    std::copy(std::begin(source.SourceNodeTransform), std::end(source.SourceNodeTransform),
              std::begin(out.SourceNodeTransform));
    std::copy(std::begin(source.SourceNodeLocalTransform), std::end(source.SourceNodeLocalTransform),
              std::begin(out.SourceNodeLocalTransform));
    out.ExtraPlacements = source.ExtraPlacements;
    out.CopyOfNodeIndex = source.CopyOfNodeIndex;
    out.Skinned = source.Skinned;
    out.Joints0 = source.Joints0;
    out.Weights0 = source.Weights0;
    out.Joints1 = source.Joints1;
    out.Weights1 = source.Weights1;
    std::copy(std::begin(source.MinBounds), std::end(source.MinBounds), std::begin(out.MinBounds));
    std::copy(std::begin(source.MaxBounds), std::end(source.MaxBounds), std::begin(out.MaxBounds));
}

Mesh CreateMorphedMesh(const Mesh& sourceMesh, const float* weights, size_t weightCount)
{
    MorphedMeshBuffers buffers;
    MorphMeshInto(sourceMesh, weights, weightCount, buffers);
    return std::move(buffers.Output);
}

size_t MorphMeshInto(const Mesh& sourceMesh, const float* weights, size_t weightCount, MorphedMeshBuffers& buffers)
{
    Mesh& out = buffers.Output;
    CopyMeshWithoutMorphTargets(sourceMesh, out);

    if (!weights || weightCount == 0 || sourceMesh.MorphTargets.empty() || sourceMesh.Vertices.empty())
        return 0;

    const size_t vertexCount = sourceMesh.Vertices.size();
    const bool hadTangents = MeshHasTangents(sourceMesh);
    Vector<uint8>& marks = buffers.VertexMarks;
    marks.assign(vertexCount, uint8{0});
    bool normalsChanged = false;
    size_t appliedTargets = 0;
    const size_t targetCount = std::min(weightCount, sourceMesh.MorphTargets.size());

    for (size_t targetIndex = 0; targetIndex < targetCount; ++targetIndex)
    {
        const float weight = weights[targetIndex];
        if (std::abs(weight) <= 1e-6f)
            continue;
        ++appliedTargets;

        // A delta array applies only when it holds three floats per listed vertex; a listed vertex
        // past the mesh is skipped.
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
                    marks[vertexIndex] |= kPositionMoved;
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
                    marks[vertexIndex] |= kNormalMoved;
            }
        }
    }

    if (normalsChanged)
    {
        for (size_t vertexIndex = 0; vertexIndex < vertexCount; ++vertexIndex)
        {
            if ((marks[vertexIndex] & kNormalMoved) == 0)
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

    // Only the frames that a moved position or normal reaches are made again, in the generator's handedness; every
    // other vertex keeps the source's frame. A remade frame keeps the handedness of its source frame (a glTF frame
    // has the generator's negated), so that a weight does not turn the normal map's green channel over.
    if (hadTangents && out.Indices.size() >= 3)
    {
        WriteMovedTangents(out, marks, buffers.TangentSums, buffers.BitangentSums);
        for (size_t vertexIndex = 0; vertexIndex < vertexCount; ++vertexIndex)
        {
            const float sourceHandedness = sourceMesh.Vertices[vertexIndex].Tangent[3];
            if (marks[vertexIndex] != 0 && sourceHandedness != 0.0f)
                out.Vertices[vertexIndex].Tangent[3] = sourceHandedness;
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

    return appliedTargets;
}

bool BakeUndrivenMorphDefaults(Mesh& mesh, size_t drivenTargetCount)
{
    const size_t targetCount = std::min(mesh.MorphTargets.size(), mesh.MorphTargetDefaultWeights.size());
    if (targetCount <= drivenTargetCount)
        return false;

    // CreateMorphedMesh skips a weight at or under this magnitude.
    constexpr float kNoWeight = 1e-6f;
    Vector<float> undrivenWeights(targetCount, 0.0f);
    bool anyWeight = false;
    for (size_t targetIndex = drivenTargetCount; targetIndex < targetCount; ++targetIndex)
    {
        const float weight = mesh.MorphTargetDefaultWeights[targetIndex];
        if (std::abs(weight) <= kNoWeight)
            continue;
        undrivenWeights[targetIndex] = weight;
        anyWeight = true;
    }
    if (!anyWeight)
        return false;

    Mesh baked = CreateMorphedMesh(mesh, undrivenWeights.data(), undrivenWeights.size());
    mesh.Vertices = std::move(baked.Vertices);
    std::copy(std::begin(baked.MinBounds), std::end(baked.MinBounds), std::begin(mesh.MinBounds));
    std::copy(std::begin(baked.MaxBounds), std::end(baked.MaxBounds), std::begin(mesh.MaxBounds));
    std::fill(mesh.MorphTargetDefaultWeights.begin() + static_cast<std::ptrdiff_t>(drivenTargetCount),
              mesh.MorphTargetDefaultWeights.end(), 0.0f);
    return true;
}

void BakeAndNoteUndrivenMorphTargets(Mesh& mesh, size_t sourceMeshIndex, UndrivenMorphTargets& undriven)
{
    constexpr size_t kDriven = Components::MorphTargetWeights::kMaxWeights;
    if (mesh.MorphTargets.size() <= kDriven)
        return;
    undriven.BaseShapeChanged = BakeUndrivenMorphDefaults(mesh, kDriven) || undriven.BaseShapeChanged;
    if (undriven.LastCountedSourceMesh == sourceMeshIndex)
        return;
    undriven.LastCountedSourceMesh = sourceMeshIndex;
    ++undriven.MeshCount;
    undriven.MostTargets = std::max(undriven.MostTargets, mesh.MorphTargets.size());
    for (size_t targetIndex = kDriven;
         targetIndex < mesh.MorphTargets.size() && undriven.NamesListed < UndrivenMorphTargets::kNamesShown;
         ++targetIndex, ++undriven.NamesListed)
        undriven.FirstNames += (undriven.NamesListed == 0 ? "'" : ", '") + mesh.MorphTargets[targetIndex].Name + "'";
}

void ReportUndrivenMorphTargets(std::string_view format, const std::filesystem::path& path,
                                const UndrivenMorphTargets& undriven)
{
    if (undriven.MeshCount == 0)
        return;
    const size_t driven = Components::MorphTargetWeights::kMaxWeights;
    Logger::Log::Warning("{} '{}': {} {} more morph targets than the {} an entity drives (up to {}); the targets "
                         "after the first {} cannot be driven, and their default weights are in the base shape. "
                         "The first of them: {}.",
                         format, PathToUtf8(path), undriven.MeshCount,
                         undriven.MeshCount == 1 ? "mesh holds" : "meshes hold", driven, undriven.MostTargets, driven,
                         undriven.FirstNames);
}

uint64 ComputeMeshContentHash(const Mesh& mesh)
{
    using Hashing::Fnv1a64;
    using Hashing::Fnv1a64Value;
    using Hashing::Fnv1a64Values;
    uint64 h = Hashing::kFnv1a64OffsetBasis;
    h = Fnv1a64Value(h, static_cast<uint32>(mesh.PrimitiveTopology));
    h = Fnv1a64Value(h, mesh.MinBounds);
    h = Fnv1a64Value(h, mesh.MaxBounds);
    h = Fnv1a64Value(h, static_cast<uint64>(mesh.Vertices.size()));
    if (!mesh.Vertices.empty())
        h = Fnv1a64(mesh.Vertices.data(), mesh.Vertices.size() * sizeof(Vertex), h);
    h = Fnv1a64Values(h, mesh.Indices);
    h = Fnv1a64Value(h, static_cast<uint64>(mesh.ExtraLODs.size()));
    for (const auto& lod : mesh.ExtraLODs)
        h = Fnv1a64Values(h, lod);
    // The LOD errors, sloppy flags and coverages select the LOD thresholds, so a change to them alone
    // must re-upload.
    h = Fnv1a64Values(h, mesh.ExtraLODErrors);
    if (!mesh.ExtraLODSloppy.empty())
        h = Fnv1a64(mesh.ExtraLODSloppy.data(), mesh.ExtraLODSloppy.size() * sizeof(uint8), h);
    // The error-only count sets which levels the density need reaches.
    h = Fnv1a64Value(h, mesh.ContinuationLODCount);
    h = Fnv1a64Value(h, mesh.ErrorOnlyLODCount);
    // AuthoredLODs selects the threshold table, so equal bytes with a different provenance do not match.
    h = Fnv1a64Value(h, mesh.AuthoredLODs);
    h = Fnv1a64Value(h, static_cast<uint64>(mesh.ExtraLODVertices.size()));
    for (const auto& block : mesh.ExtraLODVertices)
    {
        h = Fnv1a64Value(h, static_cast<uint64>(block.size()));
        if (!block.empty())
            h = Fnv1a64(block.data(), block.size() * sizeof(Vertex), h);
    }
    h = Fnv1a64Values(h, mesh.ExtraLODCoverage);
    h = Fnv1a64Values(h, mesh.Color0);
    if (!mesh.ExtraLODColor0.empty())
    {
        h = Fnv1a64Value(h, static_cast<uint64>(mesh.ExtraLODColor0.size()));
        for (const auto& colors : mesh.ExtraLODColor0)
            h = Fnv1a64Values(h, colors);
    }
    h = Fnv1a64Values(h, mesh.TexCoords1);
    h = Fnv1a64Value(h, static_cast<uint64>(mesh.ExtraTexCoords.size()));
    for (const auto& uv : mesh.ExtraTexCoords)
        h = Fnv1a64Values(h, uv);
    h = Fnv1a64Values(h, mesh.Joints0);
    h = Fnv1a64Values(h, mesh.Weights0);
    h = Fnv1a64Values(h, mesh.Joints1);
    h = Fnv1a64Values(h, mesh.Weights1);
    // A mesh with no level streams adds nothing here, as with ExtraLODColor0.
    if (!mesh.ExtraLODStreams.empty())
        h = Fnv1a64Value(h, static_cast<uint64>(mesh.ExtraLODStreams.size()));
    for (const MeshLevelStreams& level : mesh.ExtraLODStreams)
    {
        h = Fnv1a64Values(h, level.Joints0);
        h = Fnv1a64Values(h, level.Weights0);
        h = Fnv1a64Values(h, level.Joints1);
        h = Fnv1a64Values(h, level.Weights1);
        h = Fnv1a64Values(h, level.TexCoords1);
        h = Fnv1a64Value(h, static_cast<uint64>(level.ExtraTexCoords.size()));
        for (const auto& uv : level.ExtraTexCoords)
            h = Fnv1a64Values(h, uv);
    }
    h = Fnv1a64Value(h, mesh.Skinned);
    h = Fnv1a64Value(h, static_cast<uint64>(mesh.MorphTargets.size()));
    // A held blend shape is a copy that MorphMeshInto makes from these arrays, so a change to them alone makes it again.
    for (const MorphTarget& target : mesh.MorphTargets)
    {
        h = Fnv1a64Values(h, target.VertexIndices);
        h = Fnv1a64Values(h, target.PositionDeltas);
        h = Fnv1a64Values(h, target.NormalDeltas);
    }
    return h;
}

// Optional importer libraries
#if defined(GE_HAVE_TINYOBJ)
  #include <tiny_obj_loader.h>
#endif


ModelAsset::ModelAsset(const GUID& guid, const std::filesystem::path& path)
    : Asset(guid, AssetType::Model, path)
    , m_Format(ModelFormat::Unknown)
    , m_TotalVertexCount(0)
    , m_TotalIndexCount(0)
    , m_SkeletonId(0)
    , m_HasAnimations(false)
{
    // Initialize bounding box to invalid values
    m_MinBounds[0] = m_MinBounds[1] = m_MinBounds[2] = std::numeric_limits<float>::max();
    m_MaxBounds[0] = m_MaxBounds[1] = m_MaxBounds[2] = std::numeric_limits<float>::lowest();
}

GUID ModelAsset::DeriveEmbeddedClipGuid(const GUID& modelGuid, uint32 animationIndex)
{
    // Stable derivation rule shared by every consumer (ModelAsset loader,
    // inspector resolution, scene serialization). The key layout lives in
    // AssetCore/SubassetDeriveKeys.h: its "embedded:" prefix disambiguates
    // from any other derived-GUID namespace this model owns (e.g. derived
    // material/texture GUIDs), and the journal persists the keys so container
    // renames can cascade redirects for these GUIDs.
    return GUID::Derive(modelGuid, EmbeddedClipDeriveKey(animationIndex));
}

GUID ModelAsset::DeriveHumanoidRigGuid(const GUID& modelGuid)
{
    return GUID::Derive(modelGuid, HumanoidRigDeriveKey());
}

Vector<GUID> ModelAsset::GetPublishedAssetGuids() const
{
    if (!m_HumanoidRig)
        return {};
    return {DeriveHumanoidRigGuid(GetGUID())};
}

std::shared_ptr<const Animation::HumanoidRig> ModelAsset::FindPublishedHumanoidRig(AssetManager& assetManager,
                                                                                   const GUID& modelGuid)
{
    if (modelGuid.IsNull())
        return nullptr;
    // A loaded model publishes its rig under the GUID that holds the model's record. After a rename that is the
    // old GUID until the session ends, so a reference by the old or the new GUID finds the same rig.
    const GUID loadedModelGuid = assetManager.GetRegistry().ResolveRecordGuid(modelGuid);
    return std::dynamic_pointer_cast<const Animation::HumanoidRig>(
        assetManager.GetAsset(DeriveHumanoidRigGuid(loadedModelGuid)));
}

GUID ModelAsset::MintEmbeddedClipGuid(uint32 animationIndex)
{
    const GUID clipGuid = DeriveEmbeddedClipGuid(GetGUID(), animationIndex);
    m_EmbeddedClipGuids.push_back(clipGuid);
    m_SubassetDeriveKeys.push_back(EmbeddedClipDeriveKey(animationIndex));
    return clipGuid;
}

void ModelAsset::PersistSubassetDeriveKeys()
{
    // Minted clip keys, plus the bridge-material scheme — index-dense over the
    // material array by construction (ModelMaterialBridge::ConvertAll), so the
    // keys are derivable here without running the bridge.
    Vector<String> keys = m_SubassetDeriveKeys;
    keys.reserve(keys.size() + m_Materials.size());
    for (uint32 i = 0; i < static_cast<uint32>(m_Materials.size()); ++i)
        keys.push_back(ModelMaterialDeriveKey(i));

    // A bare loader harness has no asset manager, hence no registry/journal.
    AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager();
    if (!assetManager)
        return;
    assetManager->GetRegistry().RegisterSubassetDeriveKeys(GetPath(), keys);
}

ModelAsset::~ModelAsset() {
    Unload();
    if (m_SkeletonId != 0)
        Engine::Renderer::SkeletonStore::Instance().ReleaseModelSkeleton(GetGUID(), m_SkeletonId);
}

Animation::SkeletonData* ModelAsset::RetainOrCreateSkeleton(uint32 boneCount)
{
    auto& store = Engine::Renderer::SkeletonStore::Instance();
    const uint32 count = boneCount > 0 ? boneCount : 1u;
    if (m_SkeletonId != 0)
    {
        if (Animation::SkeletonData* existing = store.Get(m_SkeletonId))
        {
            store.EnsureSizes(m_SkeletonId, count);
            return existing;
        }
    }
    m_SkeletonId = store.CreateSkeleton(count);
    return store.Get(m_SkeletonId);
}

void ModelAsset::StageOrPublishRuntimeClip(const GUID& guid, std::shared_ptr<Animation::AnimationClip> clip)
{
    if (guid.IsNull() || !clip)
        return;
    auto& store = Engine::Renderer::ClipStore::Instance();
    if (store.TryInsertRuntimeClip(guid, clip, GetGUID()) != 0)
        return;
    m_PendingRuntimeClips.emplace_back(guid, std::move(clip));
}

void ModelAsset::PublishPendingRuntimeClips()
{
    auto& store = Engine::Renderer::ClipStore::Instance();
    for (auto& entry : m_PendingRuntimeClips)
        store.RegisterRuntimeClip(entry.first, std::move(entry.second), GetGUID());
    m_PendingRuntimeClips.clear();
}

void ModelAsset::MeshesReplaced()
{
    static std::atomic<uint64> s_LastStamp{0};
    m_MeshesStamp.store(s_LastStamp.fetch_add(1, std::memory_order_relaxed) + 1, std::memory_order_release);
}

bool ModelAsset::Load() {
    if (GetState() == AssetState::Loaded) {
        return true;
    }

    SetState(AssetState::Loading);
    MeshesReplaced();
    Logger::Log::Debug("Loading model: {}", PathToUtf8(GetPath()));
    // A synchronous load reads its own inputs; one nested in a decode must not take the
    // decode's (ScopedAssetDecodeInputFiles).
    const ScopedAssetDecodeInputFiles readsTheDisk(nullptr);

    if (!Exists()) {
        m_LoadFailure = "the file does not exist";
        Logger::Log::Error("Model file does not exist: {}", PathToUtf8(GetPath()));
        SetState(AssetState::Failed);
        return false;
    }

    // Read file data
    ByteBuffer fileData;
    if (!ReadFileBytesShared(GetPath(), fileData)) {
        m_LoadFailure = "the file does not read";
        Logger::Log::Error("Failed to read model file: {}", PathToUtf8(GetPath()));
        SetState(AssetState::Failed);
        return false;
    }

    return LoadFromData(fileData);
}

bool ModelAsset::LoadFromData(std::span<const uint8> data) {
    if (GetState() == AssetState::Loaded) {
        return true;
    }

    // Staging async clones construct with m_SkeletonId == 0; in-place
    // Unload+Load keeps the live slot. Only the live slot publishes
    // ClipStore replacements and syncs live skeleton runtimes.
    const bool reloadingLiveSlot = m_SkeletonId != 0;

    SetState(AssetState::Loading);
    MeshesReplaced();
    Logger::Log::Info("Loading model from memory data: {}", GetName());
    m_LoadFailure.clear();

    if (data.empty()) {
        m_LoadFailure = "the file is empty";
        Logger::Log::Error("Empty model data provided");
        SetState(AssetState::Failed);
        return false;
    }

    // Portable source key for the cooked-LOD cache: the raw bytes are already in
    // hand here, so hashing them avoids a second read at cache-lookup time.
    m_SourceContentHash = ComputeLodSourceHash(data.data(), data.size());
    // Reset before parse; FBX / glTF / Blend loaders set it from the resolved
    // parse options. Formats without geometry-affecting options leave it 0.
    m_ParseOptionsHash = 0;

    // Exact per load: the format loaders only ever append these, and only
    // when the parsed content has animations, so the reset belongs here —
    // a re-load of clipless content must not report the previous parse's
    // clips. The failed-parse-then-retry path is what makes this reachable:
    // a loader can record clips and still return false.
    m_SubassetDeriveKeys.clear();
    m_HasAnimations = false;
    m_AnimationNames.clear();
    m_EmbeddedClipGuids.clear();

    const String extension = LowerCaseExtension(GetPath());

    m_Format = DetermineFormat(extension);

    // Fall back to magic-number sniff when extension didn't classify. The
    // .blend format uniquely starts with "BLENDER" (uncompressed) or with
    // gzip / zstd magic bytes when compressed. We don't try to second-guess
    // the other formats here — wrong extensions on FBX / glTF / OBJ are far
    // less common in practice than headerless .blend autosaves.
    if (m_Format == ModelFormat::Unknown && data.size() >= 7) {
        const auto* d = data.data();
        if (std::memcmp(d, "BLENDER", 7) == 0) {
            m_Format = ModelFormat::BLEND;
        }
        else if (data.size() >= 4 && d[0] == 0x1F && d[1] == 0x8B) {
            // gzip magic — could be a Blender < 3.0 compressed .blend.
            m_Format = ModelFormat::BLEND;
        }
        else if (data.size() >= 4
                 && d[0] == 0x28 && d[1] == 0xB5 && d[2] == 0x2F && d[3] == 0xFD) {
            // zstd magic — Blender >= 3.0 compressed .blend.
            m_Format = ModelFormat::BLEND;
        }
    }

    bool success = false;
    switch (m_Format) {
        case ModelFormat::OBJ:
            success = LoadOBJ(data);
            break;
        case ModelFormat::FBX:
            success = LoadFBX(data, GetPath(), ResolveFbxLoaderOptions(GetPath()));
            break;
        case ModelFormat::GLTF:
        case ModelFormat::GLB:
            success = LoadGLTF(data, ResolveFbxLoaderOptions(GetPath()));
            break;
        case ModelFormat::BLEND:
            success = LoadFromBlendData(data, GetPath(), ResolveFbxLoaderOptions(GetPath()));
            break;
        default:
            m_LoadFailure = "the format '" + extension + "' is not a model format this engine reads";
            Logger::Log::Error("Unsupported model format: {}", extension);
            SetState(AssetState::Failed);
            return false;
    }
    // An in-place reload refills the skeleton that live runtimes and animation systems use.
    if (reloadingLiveSlot && m_SkeletonId != 0)
        Engine::Renderer::SkeletonStore::Instance().SkeletonWritten(m_SkeletonId);

    if (success) {
        // A model that is read again takes a skeleton id that an ended object of it had, when the bones are equal.
        if (!reloadingLiveSlot && m_SkeletonId != 0)
            m_SkeletonId = Engine::Renderer::SkeletonStore::Instance().KeepModelSkeleton(GetGUID(), m_SkeletonId);
        // Fold `_LOD<N>` submesh families into authored LOD chains before bounds /
        // counts so both reflect the consumed submesh array (format-agnostic — it
        // operates on the assembled submesh names every loader produced).
        ConsumeLodSuffixFamilies(m_Meshes);
        for (EmbeddedImage& image : m_EmbeddedImages)
            image.ContentHash = Hashing::Fnv1a64(image.Data.Data(), image.Data.Size());
        CalculateBoundingBox();
        CalculateCounts();
        SetState(AssetState::Loaded);
        PersistSubassetDeriveKeys();
        if (reloadingLiveSlot)
            PublishPendingRuntimeClips();
        Logger::Log::Info("Model loaded successfully: {} ({} meshes, {} vertices, {} indices)",
                    GetName(), m_Meshes.size(), m_TotalVertexCount, m_TotalIndexCount);
    } else {
        SetState(AssetState::Failed);
    }

    return success;
}

struct ModelAssetFbxTestAccess
{
    static bool Load(ModelAsset& asset, const Vector<uint8>& data, const FbxLoaderOptions& options);
    static bool LoadGltf(ModelAsset& asset, const Vector<uint8>& data, const FbxLoaderOptions& options);
    static bool LoadBlend(ModelAsset& asset, const Vector<uint8>& data, const FbxLoaderOptions& options);
    static uint64 ParseOptionsHash(const ModelAsset& asset);
    static void DemoteMasks(ModelAsset& asset, Vector<Mesh> meshes,
                            Vector<ImportedMaterialData> materials, Vector<EmbeddedImage> images);
};

void ModelAssetFbxTestAccess::DemoteMasks(ModelAsset& asset, Vector<Mesh> meshes,
                                       Vector<ImportedMaterialData> materials, Vector<EmbeddedImage> images)
{
    asset.m_Meshes = std::move(meshes);
    asset.m_Materials = std::move(materials);
    asset.m_EmbeddedImages = std::move(images);
    asset.DemoteInferredMaskMaterials();
}

bool ModelAssetFbxTestAccess::Load(ModelAsset& asset, const Vector<uint8>& data, const FbxLoaderOptions& options)
{
    const bool reloadingLiveSlot = asset.m_SkeletonId != 0;
    asset.m_Format = ModelFormat::FBX;
    asset.m_SourceContentHash = ComputeLodSourceHash(data.data(), data.size());
    asset.m_SubassetDeriveKeys.clear();
    asset.m_HasAnimations = false;
    asset.m_AnimationNames.clear();
    asset.m_EmbeddedClipGuids.clear();
    const bool loaded = asset.LoadFBX(data, asset.GetPath(), options);
    if (reloadingLiveSlot && asset.m_SkeletonId != 0)
        Engine::Renderer::SkeletonStore::Instance().SkeletonWritten(asset.m_SkeletonId);
    if (!loaded)
    {
        asset.SetState(AssetState::Failed);
        return false;
    }
    ConsumeLodSuffixFamilies(asset.m_Meshes);
    asset.CalculateBoundingBox();
    asset.CalculateCounts();
    asset.SetState(AssetState::Loaded);
    asset.PersistSubassetDeriveKeys();
    if (reloadingLiveSlot)
        asset.PublishPendingRuntimeClips();
    return true;
}

bool ModelAssetFbxTestAccess::LoadGltf(ModelAsset& asset, const Vector<uint8>& data, const FbxLoaderOptions& options)
{
    const bool reloadingLiveSlot = asset.m_SkeletonId != 0;
    asset.m_Format = ModelFormat::GLTF;
    if (data.size() >= 4 && std::memcmp(data.data(), "glTF", 4) == 0)
        asset.m_Format = ModelFormat::GLB;
    asset.m_SourceContentHash = ComputeLodSourceHash(data.data(), data.size());
    asset.m_SubassetDeriveKeys.clear();
    asset.m_HasAnimations = false;
    asset.m_AnimationNames.clear();
    asset.m_EmbeddedClipGuids.clear();
    const bool loaded = asset.LoadGLTF(data, options);
    if (reloadingLiveSlot && asset.m_SkeletonId != 0)
        Engine::Renderer::SkeletonStore::Instance().SkeletonWritten(asset.m_SkeletonId);
    if (!loaded)
    {
        asset.SetState(AssetState::Failed);
        return false;
    }
    ConsumeLodSuffixFamilies(asset.m_Meshes);
    asset.CalculateBoundingBox();
    asset.CalculateCounts();
    asset.SetState(AssetState::Loaded);
    asset.PersistSubassetDeriveKeys();
    if (reloadingLiveSlot)
        asset.PublishPendingRuntimeClips();
    return true;
}

uint64 ModelAssetFbxTestAccess::ParseOptionsHash(const ModelAsset& asset)
{
    return asset.m_ParseOptionsHash;
}

bool ModelAssetFbxTestAccess::LoadBlend(ModelAsset& asset, const Vector<uint8>& data, const FbxLoaderOptions& options)
{
    const bool reloadingLiveSlot = asset.m_SkeletonId != 0;
    asset.m_Format = ModelFormat::BLEND;
    asset.m_SourceContentHash = ComputeLodSourceHash(data.data(), data.size());
    asset.m_SubassetDeriveKeys.clear();
    asset.m_HasAnimations = false;
    asset.m_AnimationNames.clear();
    asset.m_EmbeddedClipGuids.clear();
    const bool loaded = asset.LoadFromBlendData(data, asset.GetPath(), options);
    if (reloadingLiveSlot && asset.m_SkeletonId != 0)
        Engine::Renderer::SkeletonStore::Instance().SkeletonWritten(asset.m_SkeletonId);
    if (!loaded)
    {
        asset.SetState(AssetState::Failed);
        return false;
    }
    ConsumeLodSuffixFamilies(asset.m_Meshes);
    asset.CalculateBoundingBox();
    asset.CalculateCounts();
    asset.SetState(AssetState::Loaded);
    asset.PersistSubassetDeriveKeys();
    if (reloadingLiveSlot)
        asset.PublishPendingRuntimeClips();
    return true;
}

namespace {

// The hex digits of each half of a LOD cache key in a cache file's name: a 64-bit value, padded with zeros.
constexpr int kLodCacheKeyHexDigits = 16;

// Fold the explicit-slot source identity into the LOD config hash. Folded only
// when non-zero (no slots), so the key is byte-identical to pre-C2a for every
// model without slots — the same fold-when-present discipline ComputeLodConfigHash
// uses for the parse-options hash, keeping the config-hash half of the key the
// single carrier of external authored-source identity.
uint64 FoldSlotSourceIntoConfigHash(uint64 configHash, uint64 slotSourceHash)
{
    if (slotSourceHash == 0)
        return configHash;
    constexpr uint64 kFnvPrime = 1099511628211ull;
    const auto* bytes = reinterpret_cast<const uint8*>(&slotSourceHash);
    for (int i = 0; i < 8; ++i) { configHash ^= bytes[i]; configHash *= kFnvPrime; }
    return configHash;
}

// Editor iteration cache file for a model's cooked LODs. Loose files under the
// owning source's derived-artifact cache root, name-encoded with the full key
// so a source edit, config change, or meshopt/generator bump lands on a fresh
// name (= miss, and the stale file is swept by the cache-GC / user-deletable by
// contract). Sources that permit derived-artifact cooking use their host-owned
// cache, including immutable development packages. Shipped Player mounts
// consume their baked .lod files instead. The policy and the cache root are
// both resolved from the GUID, so they always name the same owning source.
std::optional<std::filesystem::path> EditorLodCacheFile(
    AssetManager* assetManager, const GUID& guid, const LodCacheKey& key)
{
    if (!assetManager || !assetManager->GetRegistry().GetDerivedArtifactPolicy(guid).CooksOnMiss)
        return std::nullopt;
    std::optional<std::filesystem::path> cacheRoot =
        assetManager->GetRegistry().TryGetCacheRoot(guid);
    if (!cacheRoot)
        return std::nullopt;
    const std::string name = guid.ToString() + "-" + FormatHex(key.SourceHash, kLodCacheKeyHexDigits) + "-" +
                             FormatHex(key.ConfigHash, kLodCacheKeyHexDigits) + ".gelod";
    return *cacheRoot / "Lod" / name;
}

// Packaged-Player cooked-LOD file: <mount root>/.lod/<guid>.gelod, i.e. a sibling
// tree of the .assetmanifest, addressed by GUID (the build bakes the key into the
// header; the Player never recomputes a fingerprint). Empty when no AssetManager
// / mount root is available.
std::filesystem::path PlayerLodCacheFile(AssetManager* assetManager, const GUID& guid)
{
    if (!assetManager)
        return {};
    const std::filesystem::path root = assetManager->GetAssetRoot();
    if (root.empty())
        return {};
    return root / ".lod" / (guid.ToString() + ".gelod");
}

// The cooked LOD file of a model as the run reads it: from the mounted content, or from the disk when the
// file is outside it. `error` keeps the content's reason for a file it cannot read, and its text for a file outside
// it (the sign that the asset root and the mount root differ); a read or a missing file leaves `error` empty.
LodCacheStatus ReadPlayerLodCache(const FileSystem::ContentSources& content, const std::filesystem::path& file,
                                  Vector<Mesh>& meshes, std::string& error)
{
    ByteBuffer bytes;
    FileSystem::FileFacts facts;
    switch (content.ReadRange(file, 0, FileSystem::FileRead::kToEnd, bytes, facts, error))
    {
    case FileSystem::ContentSources::Read::Done:
        return ReadLodCacheBytesInto({bytes.Data(), bytes.Size()}, nullptr, meshes);
    case FileSystem::ContentSources::Read::Outside:
    {
        const LodCacheStatus status = ReadLodCacheInto(file, nullptr, meshes);
        if (status != LodCacheStatus::Hit)
            error = content.MessageFor(FileSystem::ContentSources::Read::Outside, file);
        return status;
    }
    case FileSystem::ContentSources::Read::Missing:
        return LodCacheStatus::Missing;
    case FileSystem::ContentSources::Read::Failed:
        break;
    }
    return LodCacheStatus::Corrupt;
}

// Why a cooked LOD file was not used, for a message.
std::string_view DescribeLodCacheMiss(LodCacheStatus status)
{
    switch (status)
    {
    case LodCacheStatus::Hit:
        return "read";
    case LodCacheStatus::Missing:
        return "missing";
    case LodCacheStatus::FormatMismatch:
        return "of another format version";
    case LodCacheStatus::KeyMismatch:
        return "cooked for other settings";
    case LodCacheStatus::StructureMismatch:
        return "cooked for other geometry";
    case LodCacheStatus::Corrupt:
        return "damaged";
    }
    return "damaged";
}

// One error per model for the process: a model can load again in a session.
void ReportEditedRigMissingOnce(const GUID& model, const std::filesystem::path& modelPath,
                                const ModelAssetSettings& settings)
{
    static std::mutex s_ReportedMutex;
    static FastHashSet<GUID> s_Reported;
    {
        std::lock_guard<std::mutex> lock(s_ReportedMutex);
        if (!s_Reported.insert(model).second)
            return;
    }
    Logger::Log::Error("ModelAsset '{}' has no humanoid rig: its {} names the edited rig '{}' (guid {}), which "
                       "cannot load. Restore the rig file, or click Use automatic rig on the model's Rig tab.",
                       PathToUtf8(modelPath), ModelAssetSettings::kHumanoidRigKey, settings.EditedHumanoidRigPath,
                       settings.EditedHumanoidRig.ToString());
}

// One error per LOD cache file for the process: a model can load again in a run. The fix names what a player
// does and what the game's developer does.
void ReportShippedLodCacheUnreadOnce(const std::filesystem::path& modelPath, const std::filesystem::path& cacheFile,
                                     LodCacheStatus status, const std::string& readError)
{
    static std::mutex s_ReportedMutex;
    static FastHashSet<std::string> s_Reported;
    const std::string cacheText = PathToUtf8(cacheFile);
    {
        std::lock_guard<std::mutex> lock(s_ReportedMutex);
        if (!s_Reported.insert(cacheText).second)
            return;
    }
    Logger::Log::Error("ModelAsset '{}': its LOD cache '{}' in the game's content is {}{}, so the model draws without "
                       "LODs. Verify or reinstall the game's files, or export the game again (developer).",
                       PathToUtf8(modelPath), cacheText, DescribeLodCacheMiss(status),
                       readError.empty() ? std::string() : " (" + readError + ")");
}

} // namespace

uint32 ModelAsset::GenerateLODs(const MeshLODConfig& config) {
    m_MeshContentHashes.clear(); // the meshes change, so a registration hashes them itself
    const auto lodStart = std::chrono::steady_clock::now();
    uint32 maxLods = 1;
    size_t sourceTris = 0;
    MeshLODGenStats stats;
    for (Mesh& mesh : m_Meshes) {
        // Per-submesh granularity for a cancelled load; GenerateMeshLODs polls
        // again per level. Callers that persist the result must re-read the flag
        // before adopting it — the chain left here is short, not complete.
        if (IsAssetDecodeCancelled())
            break;
        sourceTris += mesh.Indices.size() / 3;
        if (mesh.HasAuthoredLODs()) {
            // Authored-wins (amendment #2a): an artist-supplied chain owns this
            // submesh. Skip generation and leave its parse-supplied ExtraLODs /
            // ExtraLODVertices / ExtraLODCoverage intact — clearing them would
            // destroy the authored geometry.
            maxLods = std::max(maxLods, mesh.LODCount());
            continue;
        }
        maxLods = std::max(maxLods, GenerateMeshLODsInto(mesh, config, &stats));
    }
    // The cook, Reimport LODs and the inspector call this without a PostLoad after it.
    OrderShippedLevelsForVertexCache(m_Meshes, m_Materials);
    CalculateBoundingBox(); // also covers the Editor's direct regeneration path
    const double lodMs = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - lodStart)
                             .count();
    Logger::Log::Info(
        "LOD gen: {} meshes -> {} LODs in {:.2f} ms ({} tris, {} shells refused, "
        "{} stream-skipped, {} lock-skipped) ({})",
        m_Meshes.size(), maxLods, lodMs, sourceTris, stats.ShellsRejected,
        stats.ShellsSkippedForStreams, stats.LevelsSkippedWithLocks, PathToUtf8(GetPath()));
    return maxLods;
}

void ModelAsset::AppendExplicitLodSlots(AssetManager* assetManager) {
    m_AuthoredSlotSourceHash =
        ResolveExplicitLodSlots(m_Meshes, assetManager, GetPath(), GetGUID(),
                                Engine::Renderer::SkeletonStore::Instance().Get(m_SkeletonId))
            .SourceHash;
}

uint64 ModelAsset::CookLODCache(AssetManager* assetManager, const MeshLODConfig& config,
                                const std::filesystem::path& outFile) {
    // The run-time load resolves the slots before it reads the cache, and refuses a cache
    // whose authored submeshes are not the ones it has.
    AppendExplicitLodSlots(assetManager);
    GenerateLODs(config);

    const LodCacheKey key{m_SourceContentHash,
                          FoldSlotSourceIntoConfigHash(
                              ComputeLodConfigHash(config, m_ParseOptionsHash),
                              m_AuthoredSlotSourceHash)};
    if (!WriteLodCache(outFile, key, ComputeGeneratedLodHash(m_Meshes), m_Meshes))
        return 0;

    std::error_code ec;
    const std::uintmax_t bytes = std::filesystem::file_size(outFile, ec);
    return ec ? 0u : static_cast<uint64>(bytes);
}

void ModelAsset::LoadOrGenerateLODs(AssetManager* assetManager, const MeshLODConfig& config) {
    // configHash folds the LOD config, the meshopt/generator versions,
    // AND the resolved parse-options hash (F1): FBX geometry depends on
    // loader options, so a cook keyed only on {source, LOD config} could be
    // consumed against differently-parsed geometry. Baking the options into the
    // key makes a parse-option change a clean miss.
    const LodCacheKey key{m_SourceContentHash,
                          FoldSlotSourceIntoConfigHash(
                              ComputeLodConfigHash(config, m_ParseOptionsHash),
                              m_AuthoredSlotSourceHash)};

    // A cooked file whose bytes fail validation (truncated, or parsed geometry
    // disagrees with the cook) is a cache DEFEAT worth surfacing — as opposed to
    // a benign miss (file absent, or a name/format that predates a key change).
    const auto logRejection = [this](LodCacheStatus status, const std::filesystem::path& file) {
        if (status == LodCacheStatus::Corrupt || status == LodCacheStatus::StructureMismatch)
            Logger::Log::Warning("ModelAsset[{}]: cooked LODs rejected ({}) — regenerating: {}",
                                 GetName(),
                                 status == LodCacheStatus::Corrupt ? "corrupt" : "geometry mismatch",
                                 PathToUtf8(file));
    };

    // Editor iteration cache: name-encoded key means a source/config/version/
    // parse-option change is a fresh filename (= miss). On-read bounds validation
    // guards the apply; a hit skips meshopt entirely.
    if (std::optional<std::filesystem::path> editorFile =
            EditorLodCacheFile(assetManager, GetGUID(), key)) {
        const LodCacheStatus status = ReadLodCacheInto(*editorFile, &key, m_Meshes);
        if (status == LodCacheStatus::Hit) {
            CalculateBoundingBox();
            return;
        }
        logRejection(status, *editorFile);
        GenerateLODs(config);
        // A cancelled generation stops partway, so the chain is short by design.
        // Caching it would key a TRUNCATED chain to the full config and serve it
        // as a hit on every later load — a permanent silent LOD loss.
        if (IsAssetDecodeCancelled())
            return;
        WriteLodCache(*editorFile, key, ComputeGeneratedLodHash(m_Meshes), m_Meshes);
        return;
    }

    // Packaged Player: the build bakes a .gelod beside the manifest, keyed in the
    // header and validated by format + geometry + index bounds (null key — the
    // Player cannot recompute a fingerprint). A hit ships LODs with meshopt
    // compiled out.
    const std::filesystem::path playerFile = PlayerLodCacheFile(assetManager, GetGUID());
    if (!playerFile.empty()) {
        const FileSystem::ContentSources& content = FileSystem::MountedContent();
        std::string readError;
        const LodCacheStatus status = ReadPlayerLodCache(content, playerFile, m_Meshes, readError);
        if (status == LodCacheStatus::Hit) {
            CalculateBoundingBox();
            return;
        }
        // The export cooks a cache for every LOD-enabled model, so in a shipped run a cache that does not
        // read is a damaged install, never a reason to generate.
        if (content.ReadsArchivesOnly()) {
            ReportShippedLodCacheUnreadOnce(GetPath(), playerFile, status, readError);
            CalculateBoundingBox();
            return;
        }
        logRejection(status, playerFile);
        if (status == LodCacheStatus::Missing)
            Logger::Log::Info("ModelAsset[{}]: cooked LODs unavailable — generating at runtime",
                              GetName());
    }

    // A run that is not shipped generates the LODs a cooked file does not give.
    GenerateLODs(config);
}

void ModelAsset::PostLoad() {
    // Resolve this asset's LOD policy: per-asset kv (assets.lod.*) layered over
    // the process-global default tier. GetThreadCurrent() is worker-safe (this
    // runs on a Background job on both initial load and hot-reload); a null
    // manager (raw test harness) resolves the global tier alone.
    AssetManager* assetMgr = AssetManager::GetThreadCurrent();

    // Explicit per-asset LOD slots resolve BEFORE generation so authored-wins
    // skips the slot-authored submeshes, and BEFORE the cache key is built so the
    // slot identity is folded in. Independent of the generate policy — an artist
    // assembling a chain by hand does not need auto-generation on.
    AppendExplicitLodSlots(assetMgr);

    const ResolvedLodSettings lod = ResolveLodSettings(assetMgr, GetPath());
    if (lod.Generate)
        LoadOrGenerateLODs(assetMgr, lod.Config);
    else
        CalculateBoundingBox(); // explicit slots also apply with generation disabled

    // The LOD chain is final here, whether parsed, authored, cooked or generated. No cache holds
    // LOD0 or an authored level, so this runs on every load.
    OrderShippedLevelsForVertexCache(m_Meshes, m_Materials);

    // Footprint demotion of merge-inferred Mask must see the FINAL LOD set:
    // authored-slot and generated/cooked levels appended above draw triangles
    // the load-time mesh set never covered. Runs on both initial load and
    // hot-reload (idempotent — a demoted material is no longer Mask).
    DemoteInferredMaskMaterials();

    // The meshes are final here. Hash them in the load, so their GPU registration on the main thread does not.
    m_MeshContentHashes.clear();
    m_MeshContentHashes.reserve(m_Meshes.size());
    for (const Mesh& mesh : m_Meshes)
        m_MeshContentHashes.push_back(ComputeMeshContentHash(mesh));

    // Record the final materials (after the demotion above, so the record matches
    // what registration converts) in the derived cache, where consumers that need
    // them without importing the model read them. Unchanged materials write nothing.
    if (assetMgr)
    {
        if (const auto file = ImportedMaterialCacheFile(assetMgr->GetRegistry(), GetPath(), GetGUID()))
            WriteImportedMaterialCache(*file, m_Materials);
    }

    // A raw test harness loads a model without an AssetManager: no rig.
    m_HumanoidRig.reset();
    if (assetMgr)
        PublishHumanoidRig(*assetMgr);
}

// Nothing is written. A model with no rig retires the rig of an earlier load.
void ModelAsset::PublishHumanoidRig(AssetManager& assetManager)
{
    const GUID rigGuid = DeriveHumanoidRigGuid(GetGUID());
    std::shared_ptr<Animation::HumanoidRig> rig = WorkOutHumanoidRig(assetManager, rigGuid);
    m_HumanoidRig = rig;
    if (!rig)
    {
        assetManager.RetireLoadedAsset(rigGuid);
        return;
    }
    rig->HashContent();
    assetManager.RegisterLoadedAsset(rigGuid, std::move(rig));
}

// Only a model with skin joints, a skinned mesh or an animation is a candidate: the loaders give a static
// model a node skeleton too. assets.model.rigKind=none opts the model out.
std::shared_ptr<Animation::HumanoidRig> ModelAsset::WorkOutHumanoidRig(AssetManager& assetManager,
                                                                       const GUID& rigGuid) const
{
    if (m_SkeletonId == 0)
        return nullptr;
    const auto* skel = ::GameEngine::Engine::Renderer::SkeletonStore::Instance().Get(m_SkeletonId);
    if (!skel || skel->BoneCount == 0)
        return nullptr;
    const bool hasSkinnedMesh = std::any_of(m_Meshes.begin(), m_Meshes.end(),
                                            [](const Mesh& mesh) { return mesh.IsSkinned(); });
    if (skel->SkinJointCount == 0 && !hasSkinnedMesh && !m_HasAnimations)
        return nullptr;

    const ModelAssetSettings modelSettings = LoadModelAssetSettings(&assetManager, GetPath());
    if (modelSettings.RigKind == ModelRigKind::NotHumanoid)
        return nullptr;
    if (!modelSettings.UnreadableHumanoidRigValue.empty())
        Logger::Log::Warning("ModelAsset '{}': {} = '{}' is not an asset reference with a GUID "
                             "([path=\"<rig file>\" guid=\"<rig file guid>\"]); the model uses its automatic rig",
                             PathToUtf8(GetPath()), ModelAssetSettings::kHumanoidRigKey,
                             modelSettings.UnreadableHumanoidRigValue);

    if (!modelSettings.EditedHumanoidRig.IsNull())
    {
        // An edited rig file replaces the automatic rig. The key finds the file by its GUID. Its values are
        // published under the derived GUID; the file keeps its own record. A miss leaves the model with no rig.
        AssetMetadata editedRecord;
        std::filesystem::path edited;
        if (assetManager.GetRegistry().TryGetAssetMetadata(modelSettings.EditedHumanoidRig, editedRecord))
            edited = assetManager.ResolveAssetPath(editedRecord.Path);
        auto loaded = std::make_shared<Animation::HumanoidRig>(rigGuid, edited);
        if (edited.empty() || !loaded->Load() || loaded->GetState() != AssetState::Loaded)
        {
            ReportEditedRigMissingOnce(GetGUID(), GetPath(), modelSettings);
            return nullptr;
        }
        return loaded;
    }

    const auto profile = LoadRuntimeHumanoidProfile(assetManager);
    if (!profile)
    {
        Logger::Log::Warning("ModelAsset[{}]: cannot load '{}' - no humanoid rig",
                             GetName(), kRuntimeHumanoidProfilePath);
        return nullptr;
    }
    auto automatic = std::make_shared<Animation::HumanoidRig>(rigGuid, std::filesystem::path{});
    if (!Animation::AutoImportHumanoidRig(*skel, *profile, *automatic))
    {
        Logger::Log::Debug("ModelAsset[{}]: humanoid auto-import skipped", GetName());
        return nullptr;
    }
    automatic->SetAutoGenerated(true);
    automatic->SetProfileRef(profile->GetGUID());
    return automatic;
}

bool ModelAsset::AdoptReloadedPayload(Asset& staged) {
    auto* other = dynamic_cast<ModelAsset*>(&staged);
    if (!other || !other->IsLoaded()) {
        return false;
    }

    // Swap exactly the members Unload() resets plus the loader/PostLoad
    // outputs (format, counts, hashes, bounds). The staged instance already
    // ran the full worker-side pipeline — parse, LOD resolve, skeleton/clip
    // registration — so adoption is member swaps plus a skeleton copy:
    // staged Load() mints a new SkeletonStore id, and live SkeletonRefs
    // still name this instance's id, so rest/IBM must land in that slot.
    const uint32 liveSkeletonId = m_SkeletonId;
    const uint32 stagedSkeletonId = other->m_SkeletonId;
    std::swap(m_Format, other->m_Format);
    std::swap(m_Meshes, other->m_Meshes);
    std::swap(m_MeshContentHashes, other->m_MeshContentHashes);
    MeshesReplaced();
    std::swap(m_Materials, other->m_Materials);
    std::swap(m_EmbeddedImages, other->m_EmbeddedImages);
    std::swap(m_Cameras, other->m_Cameras);
    std::swap(m_Lights, other->m_Lights);
    std::swap(m_SceneNodes, other->m_SceneNodes);
    {
        std::scoped_lock lock(m_ExtrasMutex, other->m_ExtrasMutex);
        std::swap(m_Extras, other->m_Extras);
    }
    std::swap(m_TotalVertexCount, other->m_TotalVertexCount);
    std::swap(m_TotalIndexCount, other->m_TotalIndexCount);
    std::swap(m_SourceContentHash, other->m_SourceContentHash);
    std::swap(m_ParseOptionsHash, other->m_ParseOptionsHash);
    std::swap(m_AuthoredSlotSourceHash, other->m_AuthoredSlotSourceHash);
    std::swap(m_HasAnimations, other->m_HasAnimations);
    std::swap(m_AnimationNames, other->m_AnimationNames);
    std::swap(m_EmbeddedClipGuids, other->m_EmbeddedClipGuids);
    std::swap(m_PendingRuntimeClips, other->m_PendingRuntimeClips);
    std::swap(m_SubassetDeriveKeys, other->m_SubassetDeriveKeys);
    std::swap(m_HumanoidRig, other->m_HumanoidRig);
    for (int i = 0; i < 3; ++i) {
        std::swap(m_MinBounds[i], other->m_MinBounds[i]);
        std::swap(m_MaxBounds[i], other->m_MaxBounds[i]);
    }
    if (liveSkeletonId != 0)
    {
        m_SkeletonId = liveSkeletonId;
        auto& store = Engine::Renderer::SkeletonStore::Instance();
        store.ReplaceSkeleton(liveSkeletonId, stagedSkeletonId);
        // Nothing read a staged id that the store does not keep for the staged model: only that object knew it.
        if (stagedSkeletonId != liveSkeletonId && store.ReturnUnseenSkeleton(other->GetGUID(), stagedSkeletonId))
            other->m_SkeletonId = 0;
    }
    else
    {
        m_SkeletonId = stagedSkeletonId;
        other->m_SkeletonId = 0;
    }
    PublishPendingRuntimeClips();
    return true;
}

std::shared_ptr<const ModelExtras> ModelAsset::GetExtras() const {
    std::lock_guard<std::mutex> lock(m_ExtrasMutex);
    return m_Extras;
}

void ModelAsset::SetExtras(std::shared_ptr<const ModelExtras> extras) {
    std::lock_guard<std::mutex> lock(m_ExtrasMutex);
    m_Extras = std::move(extras);
}

namespace
{
// The allocated bytes of one array: its capacity, not its size.
template <typename T>
size_t ArrayBytes(const Vector<T>& array)
{
    return array.capacity() * sizeof(T);
}

template <typename T>
size_t NestedArrayBytes(const Vector<Vector<T>>& arrays)
{
    size_t bytes = ArrayBytes(arrays);
    for (const Vector<T>& array : arrays)
        bytes += ArrayBytes(array);
    return bytes;
}

size_t MeshArrayBytes(const Mesh& mesh)
{
    size_t bytes = ArrayBytes(mesh.Vertices) + ArrayBytes(mesh.Indices) + NestedArrayBytes(mesh.ExtraLODs) +
                   ArrayBytes(mesh.ExtraLODErrors) + ArrayBytes(mesh.ExtraLODSloppy) +
                   NestedArrayBytes(mesh.ExtraLODVertices) + NestedArrayBytes(mesh.ExtraLODColor0) +
                   ArrayBytes(mesh.ExtraLODCoverage) + ArrayBytes(mesh.Color0) + ArrayBytes(mesh.TexCoords1) +
                   NestedArrayBytes(mesh.ExtraTexCoords) + ArrayBytes(mesh.MorphTargets) +
                   ArrayBytes(mesh.MorphTargetDefaultWeights) + ArrayBytes(mesh.ExtraPlacements) +
                   ArrayBytes(mesh.Joints0) + ArrayBytes(mesh.Weights0) + ArrayBytes(mesh.Joints1) +
                   ArrayBytes(mesh.Weights1) + ArrayBytes(mesh.ExtraLODStreams);
    for (const MorphTarget& target : mesh.MorphTargets)
        bytes += ArrayBytes(target.VertexIndices) + ArrayBytes(target.PositionDeltas) +
                 ArrayBytes(target.NormalDeltas) + ArrayBytes(target.TangentDeltas);
    for (const MeshLevelStreams& level : mesh.ExtraLODStreams)
        bytes += ArrayBytes(level.Joints0) + ArrayBytes(level.Weights0) + ArrayBytes(level.Joints1) +
                 ArrayBytes(level.Weights1) + ArrayBytes(level.TexCoords1) + NestedArrayBytes(level.ExtraTexCoords);
    return bytes;
}
} // namespace

size_t ModelAsset::GetMemoryUsage() const {
    // A clip waiting in m_PendingRuntimeClips is only in a staged reload copy, which is not resident.
    size_t bytes = ArrayBytes(m_Meshes);
    for (const Mesh& mesh : m_Meshes)
        bytes += MeshArrayBytes(mesh);
    for (const EmbeddedImage& image : m_EmbeddedImages)
        bytes += image.Data.Size();
    return bytes;
}

void ModelAsset::Unload() {
    m_Meshes.clear();
    MeshesReplaced();
    m_MeshContentHashes.clear();
    m_Materials.clear();
    m_EmbeddedImages.clear();
    m_Cameras.clear();
    m_Lights.clear();
    m_SceneNodes.clear();
    SetExtras(std::make_shared<const ModelExtras>());
    m_TotalVertexCount = 0;
    m_TotalIndexCount = 0;
    m_HasAnimations = false;
    m_AnimationNames.clear();
    m_EmbeddedClipGuids.clear();
    m_PendingRuntimeClips.clear();
    m_SubassetDeriveKeys.clear();
    m_HumanoidRig.reset();
    // Keep m_SkeletonId. Reload() unloads and reloads this same instance;
    // RetainOrCreateSkeleton refills the same store slot so live SkeletonRefs
    // still skin the re-parsed rest/IBM. The store entry is not removed
    // (same as before this keep).

    // Reset bounding box
    m_MinBounds[0] = m_MinBounds[1] = m_MinBounds[2] = std::numeric_limits<float>::max();
    m_MaxBounds[0] = m_MaxBounds[1] = m_MaxBounds[2] = std::numeric_limits<float>::lowest();

    SetState(AssetState::Unloaded);
    Logger::Log::Debug("Model unloaded: {}", GetName());
}

bool ModelAsset::LoadOBJ(std::span<const uint8> data) {
#if defined(GE_HAVE_TINYOBJ)
    // Use tinyobjloader when available for robustness and speed
    tinyobj::attrib_t attrib;
    std::vector<tinyobj::shape_t> shapes;
    std::vector<tinyobj::material_t> materials;
    std::string warn, err;

    std::string content(reinterpret_cast<const char*>(data.data()), data.size());
    std::istringstream iss(content);
    bool ret = tinyobj::LoadObj(&attrib, &shapes, &materials, &warn, &err, &iss, /*mtl_basepath*/nullptr, /*triangulate*/true);

    if (!warn.empty()) Logger::Log::Warning("tinyobj warn: {}", warn);
    if (!ret) {
        m_LoadFailure = TrimWhitespace(err);
        Logger::Log::Error("tinyobj error: {}", err);
        return false;
    }

    // Build one mesh per shape
    for (const auto& shape : shapes) {
        Mesh mesh;
        mesh.Name = shape.name.empty() ? GetName() : shape.name;
        mesh.MaterialIndex = 0; // Simple: single default material for now
        mesh.MinBounds[0] = mesh.MinBounds[1] = mesh.MinBounds[2] = std::numeric_limits<float>::max();
        mesh.MaxBounds[0] = mesh.MaxBounds[1] = mesh.MaxBounds[2] = std::numeric_limits<float>::lowest();

        // Iterate indices
        for (const auto& idx : shape.mesh.Indices) {
            Vertex v{};
            if (idx.vertex_index >= 0) {
                v.Position[0] = attrib.vertices[3 * size_t(idx.vertex_index) + 0];
                v.Position[1] = attrib.vertices[3 * size_t(idx.vertex_index) + 1];
                v.Position[2] = attrib.vertices[3 * size_t(idx.vertex_index) + 2];
                for (int i = 0; i < 3; ++i) {
                    mesh.MinBounds[i] = std::min(mesh.MinBounds[i], v.Position[i]);
                    mesh.MaxBounds[i] = std::max(mesh.MaxBounds[i], v.Position[i]);
                }
            }
            if (idx.normal_index >= 0) {
                v.Normal[0] = attrib.normals[3 * size_t(idx.normal_index) + 0];
                v.Normal[1] = attrib.normals[3 * size_t(idx.normal_index) + 1];
                v.Normal[2] = attrib.normals[3 * size_t(idx.normal_index) + 2];
            }
            if (idx.texcoord_index >= 0) {
                v.TexCoords[0] = attrib.texcoords[2 * size_t(idx.texcoord_index) + 0];
                v.TexCoords[1] = attrib.texcoords[2 * size_t(idx.texcoord_index) + 1];
            }
            mesh.Indices.push_back(static_cast<uint32>(mesh.Vertices.size()));
            mesh.Vertices.push_back(v);
        }

        if (!mesh.Vertices.empty() && !mesh.Indices.empty()) {
            m_Meshes.push_back(std::move(mesh));
        }
    }

    // Simple default material
    ImportedMaterialData defaultMaterial{}; defaultMaterial.Name = "DefaultMaterial";
    defaultMaterial.DiffuseColor[0] = defaultMaterial.DiffuseColor[1] = defaultMaterial.DiffuseColor[2] = 0.8f;
    defaultMaterial.DiffuseColor[3] = 1.0f;
    defaultMaterial.SpecularColor[0] = defaultMaterial.SpecularColor[1] = defaultMaterial.SpecularColor[2] = 0.2f;
    defaultMaterial.Shininess = 32.0f; defaultMaterial.Metallic = 0.0f; defaultMaterial.Roughness = 0.5f;
    m_Materials.push_back(defaultMaterial);

    Logger::Log::Info("OBJ loaded via tinyobj: meshes={} totalVerts={}", m_Meshes.size(),
                      m_Meshes.empty()?0: m_Meshes[0].Vertices.size());
    return !m_Meshes.empty();
#else
    // Fallback to simple parser
    String content(data.begin(), data.end());
    std::istringstream stream(content);
    String line;

    Vector<float> positions;
    Vector<float> normals;
    Vector<float> texCoords;

    Mesh mesh;
    mesh.Name = GetName();
    mesh.MaterialIndex = 0;
    mesh.MinBounds[0] = mesh.MinBounds[1] = mesh.MinBounds[2] = std::numeric_limits<float>::max();
    mesh.MaxBounds[0] = mesh.MaxBounds[1] = mesh.MaxBounds[2] = std::numeric_limits<float>::lowest();

    while (std::getline(stream, line)) {
        std::istringstream lineStream(line);
        String prefix; lineStream >> prefix;
        if (prefix == "v") {
            float x,y,z; lineStream >> x >> y >> z; positions.insert(positions.end(), {x,y,z});
        } else if (prefix == "vn") {
            float nx,ny,nz; lineStream >> nx >> ny >> nz; normals.insert(normals.end(), {nx,ny,nz});
        } else if (prefix == "vt") {
            float u,v; lineStream >> u >> v; texCoords.insert(texCoords.end(), {u,v});
        } else if (prefix == "f") {
            String a,b,c; lineStream >> a >> b >> c;
            auto parse = [&](const String& s)->uint32 {
                std::istringstream vs(s); String pi,ti,ni; std::getline(vs,pi,'/'); std::getline(vs,ti,'/'); std::getline(vs,ni,'/');
                int p = pi.empty()? -1 : std::stoi(pi)-1; if (p<0 || (p*3+2)>= (int)positions.size()) return UINT32_MAX;
                Vertex v{}; v.Position[0]=positions[p*3+0]; v.Position[1]=positions[p*3+1]; v.Position[2]=positions[p*3+2];
                for(int i=0;i<3;++i){ mesh.MinBounds[i]=std::min(mesh.MinBounds[i], v.Position[i]); mesh.MaxBounds[i]=std::max(mesh.MaxBounds[i], v.Position[i]); }
                if(!ti.empty()){ int t=std::stoi(ti)-1; if(t>=0 && (t*2+1)<(int)texCoords.size()){ v.TexCoords[0]=texCoords[t*2+0]; v.TexCoords[1]=texCoords[t*2+1]; }}
                if(!ni.empty()){ int n=std::stoi(ni)-1; if(n>=0 && (n*3+2)<(int)normals.size()){ v.Normal[0]=normals[n*3+0]; v.Normal[1]=normals[n*3+1]; v.Normal[2]=normals[n*3+2]; }}
                mesh.Vertices.push_back(v); return (uint32)mesh.Vertices.size()-1; };
            uint32 i0=parse(a), i1=parse(b), i2=parse(c);
            if(i0!=UINT32_MAX && i1!=UINT32_MAX && i2!=UINT32_MAX){ mesh.Indices.push_back(i0); mesh.Indices.push_back(i1); mesh.Indices.push_back(i2);}        }
    }

    if (!mesh.Vertices.empty() && !mesh.Indices.empty()) {
        m_Meshes.push_back(std::move(mesh));
        ImportedMaterialData defaultMaterial{}; defaultMaterial.Name = "DefaultMaterial";
        defaultMaterial.DiffuseColor[0]=defaultMaterial.DiffuseColor[1]=defaultMaterial.DiffuseColor[2]=0.8f; defaultMaterial.DiffuseColor[3]=1.0f;
        defaultMaterial.SpecularColor[0]=defaultMaterial.SpecularColor[1]=defaultMaterial.SpecularColor[2]=0.2f; defaultMaterial.Shininess=32.0f; defaultMaterial.Metallic=0.0f; defaultMaterial.Roughness=0.5f;
        m_Materials.push_back(defaultMaterial);
        Logger::Log::Debug("OBJ loaded (fallback): {} verts, {} idx", m_Meshes[0].Vertices.size(), m_Meshes[0].Indices.size());
        return true;
    }
    Logger::Log::Error("Failed to parse OBJ file: no valid geometry found");
    return false;
#endif
}

ModelFormat ModelAsset::DetermineFormat(const String& extension) {
    if (extension == ".obj") return ModelFormat::OBJ;
    if (extension == ".fbx") return ModelFormat::FBX;
    if (extension == ".gltf") return ModelFormat::GLTF;
    if (extension == ".glb") return ModelFormat::GLB;
    if (extension == ".blend") return ModelFormat::BLEND;
    return ModelFormat::Unknown;
}

ModelFormat ModelAsset::FormatFromPath(const std::filesystem::path& path)
{
    return DetermineFormat(LowerCaseExtension(path));
}

bool ModelAsset::UsesAxisImportOptions(ModelFormat format)
{
    switch (format)
    {
    case ModelFormat::FBX:
    case ModelFormat::GLTF:
    case ModelFormat::GLB:
    case ModelFormat::BLEND:
        return true;
    default:
        return false;
    }
}

// Grows [boundsMin, boundsMax] by the 8 corners of the box [minimum, maximum]
// transformed by the column-major matrix m.
static void ExpandByTransformedBox(const float minimum[3], const float maximum[3], const float* m,
                                   float boundsMin[3], float boundsMax[3])
{
    for (int cz = 0; cz < 2; ++cz)
        for (int cy = 0; cy < 2; ++cy)
            for (int cx = 0; cx < 2; ++cx)
            {
                const float px = cx ? maximum[0] : minimum[0];
                const float py = cy ? maximum[1] : minimum[1];
                const float pz = cz ? maximum[2] : minimum[2];
                const float tx = m[0]*px + m[4]*py + m[8]*pz  + m[12];
                const float ty = m[1]*px + m[5]*py + m[9]*pz  + m[13];
                const float tz = m[2]*px + m[6]*py + m[10]*pz + m[14];
                boundsMin[0] = std::min(boundsMin[0], tx);
                boundsMin[1] = std::min(boundsMin[1], ty);
                boundsMin[2] = std::min(boundsMin[2], tz);
                boundsMax[0] = std::max(boundsMax[0], tx);
                boundsMax[1] = std::max(boundsMax[1], ty);
                boundsMax[2] = std::max(boundsMax[2], tz);
            }
}

void ModelAsset::CalculateBoundingBox() {
    m_MinBounds[0] = m_MinBounds[1] = m_MinBounds[2] = std::numeric_limits<float>::max();
    m_MaxBounds[0] = m_MaxBounds[1] = m_MaxBounds[2] = std::numeric_limits<float>::lowest();

    bool hasBounds = false;
    for (const auto& mesh : m_Meshes) {
        const MeshLODGeometry geometry = ResolveMeshLODGeometry(mesh);
        if (geometry.LevelCount == 0) continue;
        hasBounds = true;
        const auto bounds = geometry.Bounds.ToAABB();
        const float minimum[3] = {bounds.min.x, bounds.min.y, bounds.min.z};
        const float maximum[3] = {bounds.max.x, bounds.max.y, bounds.max.z};
        // Only FBX writes scene nodes; their helpers carry a skinned mesh's node. glTF draws a skinned mesh where its
        // joints put it, and its import moves the bind vertices there when one placement explains every joint.
        const bool placedByItsNode = !mesh.IsSkinned() || !m_SceneNodes.empty();
        if (mesh.SourceNodeIndex >= 0 && placedByItsNode)
        {
            // The mesh's box at each node that draws it, so the aggregate
            // bounding box accounts for submesh placement within the model.
            ExpandByTransformedBox(minimum, maximum, mesh.SourceNodeTransform, m_MinBounds, m_MaxBounds);
            for (const MeshPlacement& placement : mesh.ExtraPlacements)
                ExpandByTransformedBox(minimum, maximum, placement.SourceNodeTransform, m_MinBounds, m_MaxBounds);
        }
        else
        {
            for (int i = 0; i < 3; ++i) {
                m_MinBounds[i] = std::min(m_MinBounds[i], minimum[i]);
                m_MaxBounds[i] = std::max(m_MaxBounds[i], maximum[i]);
            }
        }
    }
    if (!hasBounds) {
        std::fill_n(m_MinBounds, 3, 0.0f);
        std::fill_n(m_MaxBounds, 3, 0.0f);
    }
}

void ModelAsset::CalculateCounts() {
    m_TotalVertexCount = 0;
    m_TotalIndexCount = 0;

    for (const auto& mesh : m_Meshes) {
        m_TotalVertexCount += static_cast<uint32>(mesh.Vertices.size());
        m_TotalIndexCount += static_cast<uint32>(mesh.Indices.size());
    }
}

void ModelAsset::GetBoundingBox(float minBounds[3], float maxBounds[3]) const {
    for (int i = 0; i < 3; ++i) {
        minBounds[i] = m_MinBounds[i];
        maxBounds[i] = m_MaxBounds[i];
    }
}

// A tracked image is referenced as its asset, not copied into the model: its import settings then
// apply, and one GPU texture serves every model that shares it.
GUID ModelImport::FindTrackedImage(const std::filesystem::path& imagePath)
{
    AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager();
    return assetManager ? assetManager->ResolveAssetGuid(imagePath) : GUID::Null();
}

bool ModelImport::IsTrackedImage(const std::filesystem::path& imagePath)
{
    const AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager();
    return assetManager && imagePath.is_absolute() && assetManager->GetRegistry().IsAssetRegistered(imagePath);
}

std::string ModelImport::ImageTextureRef(const Vector<EmbeddedImage>& images, int index)
{
    if (index < 0)
        return {};
    if (static_cast<size_t>(index) < images.size() && !images[static_cast<size_t>(index)].AssetGuid.IsNull())
        return images[static_cast<size_t>(index)].AssetGuid.ToString();
    return kEmbeddedTexturePrefix + std::to_string(index);
}

} // namespace GameEngine
