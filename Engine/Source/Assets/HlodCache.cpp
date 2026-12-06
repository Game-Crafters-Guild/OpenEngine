#include "Assets/HlodCache.h"

#include "FileSystem/FileSystem.h"
#include "FileSystem/SharedFileRead.h"
#include "SubmeshElementLimits.h"
#include "Types/Fnv1a.h"

#include <cmath>
#include <cstring>
#include <fstream>
#include <system_error>
#include <type_traits>

// meshopt version pinned by the vcpkg manifest (member LODs the proxy bakes were
// meshopt-generated), injected by CMake so a bump invalidates stale cooks — the
// .gelod F7 discipline. Falls back to a sentinel if the build did not wire it.
#ifndef GE_MESHOPT_VERSION
#define GE_MESHOPT_VERSION "unpinned"
#endif

namespace GameEngine {
namespace Hlod {

namespace {

// "GEHL" — GameEngine HLOD. Reads G-E-H-L in a hex dump.
constexpr uint32 kHlodCacheMagic = 0x4745484Cu;

// Sanity caps: a blob claiming more than these is treated as Corrupt before any
// allocation, so a truncated/hostile file can never drive a huge reserve. A submesh's
// vertex and index caps are kMaxVerticesPerSubmesh and kMaxIndicesPerSubmesh.
constexpr uint32 kMaxClusters = 1u << 20;
constexpr uint32 kMaxMembersPerCluster = 1u << 22;
constexpr uint32 kMaxSubmeshesPerCluster = 4096u;

// Transform quantization for the per-cluster source hash: ~1/4096 world-unit
// resolution, so float noise below the grid doesn't spuriously stale a cluster
// while a real move does.
constexpr float kTransformQuant = 4096.0f;

uint64 FnvAppendGuid(uint64 h, const GUID& guid) {
    uint8 bytes[GUID::kSize];
    guid.WriteBytes(bytes);
    return Hashing::Fnv1a64(bytes, GUID::kSize, h);
}

template <typename T>
void WriteScalar(std::ostream& os, const T& value) {
    static_assert(std::is_trivially_copyable_v<T>, "WriteScalar requires trivially-copyable");
    os.write(reinterpret_cast<const char*>(&value), sizeof(T));
}

void WriteGuid(std::ostream& os, const GUID& guid) {
    uint8 bytes[GUID::kSize];
    guid.WriteBytes(bytes);
    os.write(reinterpret_cast<const char*>(bytes), GUID::kSize);
}

template <typename T>
bool ReadScalar(const char* data, std::size_t size, std::size_t& cursor, T& out) {
    static_assert(std::is_trivially_copyable_v<T>, "ReadScalar requires trivially-copyable");
    if (cursor + sizeof(T) > size)
        return false;
    std::memcpy(&out, data + cursor, sizeof(T));
    cursor += sizeof(T);
    return true;
}

bool ReadGuid(const char* data, std::size_t size, std::size_t& cursor, GUID& out) {
    if (cursor + GUID::kSize > size)
        return false;
    uint8 bytes[GUID::kSize];
    std::memcpy(bytes, data + cursor, GUID::kSize);
    cursor += GUID::kSize;
    out = GUID::FromBytes(bytes);
    return true;
}

void WriteVector3(std::ostream& os, const Mathematics::Vector3& v) {
    WriteScalar(os, v.x);
    WriteScalar(os, v.y);
    WriteScalar(os, v.z);
}

void WriteVector3Int(std::ostream& os, const Mathematics::Vector3Int& v) {
    WriteScalar(os, v.x);
    WriteScalar(os, v.y);
    WriteScalar(os, v.z);
}

void WriteWorldPosition(std::ostream& os, const Mathematics::WorldPosition& p) {
    WriteScalar(os, p.X);
    WriteScalar(os, p.Y);
    WriteScalar(os, p.Z);
}

void WriteMatrix(std::ostream& os, const Mathematics::Matrix4x4& matrix) {
    for (int i = 0; i < 16; ++i)
        WriteScalar(os, matrix.Data()[i]);
}

// A spatial value read from a file: false when it is truncated or not finite.
template <typename T>
bool ReadFinite(const char* data, std::size_t size, std::size_t& cursor, T& out) {
    return ReadScalar(data, size, cursor, out) && std::isfinite(out);
}

bool ReadVector3(const char* data, std::size_t size, std::size_t& cursor, Mathematics::Vector3& out) {
    return ReadFinite(data, size, cursor, out.x) && ReadFinite(data, size, cursor, out.y) &&
           ReadFinite(data, size, cursor, out.z);
}

bool ReadVector3Int(const char* data, std::size_t size, std::size_t& cursor, Mathematics::Vector3Int& out) {
    return ReadScalar(data, size, cursor, out.x) && ReadScalar(data, size, cursor, out.y) &&
           ReadScalar(data, size, cursor, out.z);
}

bool ReadWorldPosition(const char* data, std::size_t size, std::size_t& cursor, Mathematics::WorldPosition& out) {
    return ReadFinite(data, size, cursor, out.X) && ReadFinite(data, size, cursor, out.Y) &&
           ReadFinite(data, size, cursor, out.Z);
}

bool ReadMatrix(const char* data, std::size_t size, std::size_t& cursor, Mathematics::Matrix4x4& out) {
    for (int i = 0; i < 16; ++i)
        if (!ReadFinite(data, size, cursor, out.Data()[i]))
            return false;
    return true;
}

// The smallest record of each list entry in the file. A count above the remaining
// bytes divided by this cannot be real, so it is Corrupt before any allocation.
using LayerBits = decltype(Rendering::RenderLayerMask{}.Bits);
constexpr std::size_t kMinSubmeshBytes = GUID::kSize + 2 * sizeof(uint32) + 2 * sizeof(uint8);
constexpr std::size_t kMinMemberBytes =
    2 * GUID::kSize + 2 * sizeof(uint64) + 16 * sizeof(float) + sizeof(uint32) + sizeof(uint8) + sizeof(LayerBits);
constexpr std::size_t kMinClusterBytes = 6 * sizeof(int32) + 10 * sizeof(float) + sizeof(uint64) +
                                         sizeof(LayerBits) + 2 * sizeof(uint32);

// Bytes remaining / element size, overflow-safe (divide, never multiply).
std::size_t RemainingElements(std::size_t size, std::size_t cursor, std::size_t elemSize) {
    if (cursor >= size)
        return 0;
    return (size - cursor) / elemSize;
}

} // namespace

uint64 ComputeClusterSourceHash(const Mathematics::Vector3Int& anchorSector,
                                std::span<const BakedMemberRef> members) {
    uint64 h = Hashing::kFnv1a64OffsetBasis;
    h = Hashing::Fnv1a64Value(h, anchorSector.x);
    h = Hashing::Fnv1a64Value(h, anchorSector.y);
    h = Hashing::Fnv1a64Value(h, anchorSector.z);
    for (const BakedMemberRef& m : members) {
        h = FnvAppendGuid(h, m.StableId);
        h = Hashing::Fnv1a64Value(h, m.MeshContentHash);
        h = FnvAppendGuid(h, m.MaterialGuid);
        h = Hashing::Fnv1a64Value(h, m.MeshHandleKey);
        for (int i = 0; i < 16; ++i) {
            const int64 q = static_cast<int64>(std::llround(m.Transform.Data()[i] * kTransformQuant));
            h = Hashing::Fnv1a64Value(h, q);
        }
        h = Hashing::Fnv1a64Value(h, m.ChosenLod);
        h = Hashing::Fnv1a64Value(h, m.RenderLayers.Bits);
    }
    return h;
}

BakedMemberRef MakeBakedMemberRef(const MemberInput& member, const Mathematics::Vector3Int& anchorSector,
                                  const Mathematics::Vector3& frameCenter) {
    BakedMemberRef ref;
    ref.StableId = member.StableId;
    ref.MeshContentHash = member.MeshContentHash;
    ref.MaterialGuid = member.MaterialGuid;
    ref.MeshHandleKey = member.MeshHandleKey;
    // Only the translation column moves, so the rotation and scale stay and the
    // baked vertices stay small around the proxy origin.
    ref.Transform =
        MemberFrameMatrix(member, Mathematics::WorldPosition::FromSector(anchorSector, Mathematics::Vector3{}));
    ref.Transform[3][0] -= frameCenter.x;
    ref.Transform[3][1] -= frameCenter.y;
    ref.Transform[3][2] -= frameCenter.z;
    ref.ChosenLod = member.ChosenLod;
    ref.CastsShadow = member.CastsShadow ? 1u : 0u;
    ref.RenderLayers = member.RenderLayers;
    return ref;
}

uint64 ComputeHlodConfigHash(const GridConfig& config, uint8 fbxGeometryVersion,
                             uint32 lodGeneratorVersion, uint32 bakerVersion) {
    uint64 h = Hashing::kFnv1a64OffsetBasis;
    h = Hashing::Fnv1a64Value(h, config.CellSize);
    h = Hashing::Fnv1a64Value(h, config.GridOrigin.X);
    h = Hashing::Fnv1a64Value(h, config.GridOrigin.Y);
    h = Hashing::Fnv1a64Value(h, config.GridOrigin.Z);
    h = Hashing::Fnv1a64Value(h, config.MaxInstancingRatio);
    h = Hashing::Fnv1a64Value(h, config.MinMembers);
    h = Hashing::Fnv1a64Value(h, config.VbBudgetBytes);
    h = Hashing::Fnv1a64Value(h, bakerVersion);
    h = Hashing::Fnv1a64Value(h, fbxGeometryVersion);
    // The proxy merges each member's coarsest COOKED LOD, so a .gelod cook-
    // semantics bump must invalidate .gehlod bakes built from the old cooks.
    h = Hashing::Fnv1a64Value(h, lodGeneratorVersion);
    const char* meshoptVersion = GE_MESHOPT_VERSION;
    h = Hashing::Fnv1a64(meshoptVersion, std::strlen(meshoptVersion), h);
    return h;
}

namespace {

void WriteSubmesh(std::ostream& os, const BakedSubmesh& sm) {
    WriteGuid(os, sm.MaterialGuid);
    const uint32 vertexCount = static_cast<uint32>(sm.Vertices.size());
    const uint32 indexCount = static_cast<uint32>(sm.Indices.size());
    const uint8 hasColor = (sm.Color0.size() == static_cast<size_t>(vertexCount) * 4u) ? 1u : 0u;
    const uint8 hasUv1 = (sm.TexCoords1.size() == static_cast<size_t>(vertexCount) * 2u) ? 1u : 0u;
    WriteScalar(os, vertexCount);
    WriteScalar(os, indexCount);
    WriteScalar(os, hasColor);
    WriteScalar(os, hasUv1);
    if (vertexCount > 0)
        os.write(reinterpret_cast<const char*>(sm.Vertices.data()),
                 static_cast<std::streamsize>(vertexCount * sizeof(Vertex)));
    if (indexCount > 0)
        os.write(reinterpret_cast<const char*>(sm.Indices.data()),
                 static_cast<std::streamsize>(indexCount * sizeof(uint32)));
    if (hasColor)
        os.write(reinterpret_cast<const char*>(sm.Color0.data()),
                 static_cast<std::streamsize>(sm.Color0.size() * sizeof(float)));
    if (hasUv1)
        os.write(reinterpret_cast<const char*>(sm.TexCoords1.data()),
                 static_cast<std::streamsize>(sm.TexCoords1.size() * sizeof(float)));
}

void WriteMember(std::ostream& os, const BakedMemberRef& m) {
    WriteGuid(os, m.StableId);
    WriteScalar(os, m.MeshContentHash);
    WriteGuid(os, m.MaterialGuid);
    WriteScalar(os, m.MeshHandleKey);
    WriteMatrix(os, m.Transform);
    WriteScalar(os, m.ChosenLod);
    WriteScalar(os, m.CastsShadow);
    WriteScalar(os, m.RenderLayers.Bits);
}

// Read a single submesh, fully bounds-validated. Returns false → Corrupt.
bool ReadSubmesh(const char* data, std::size_t size, std::size_t& cursor, BakedSubmesh& out) {
    uint32 vertexCount = 0, indexCount = 0;
    uint8 hasColor = 0, hasUv1 = 0;
    if (!ReadGuid(data, size, cursor, out.MaterialGuid) ||
        !ReadScalar(data, size, cursor, vertexCount) ||
        !ReadScalar(data, size, cursor, indexCount) ||
        !ReadScalar(data, size, cursor, hasColor) ||
        !ReadScalar(data, size, cursor, hasUv1))
        return false;
    if (vertexCount > kMaxVerticesPerSubmesh || indexCount > kMaxIndicesPerSubmesh)
        return false;
    if ((indexCount % 3u) != 0u)
        return false;

    if (vertexCount > RemainingElements(size, cursor, sizeof(Vertex)))
        return false;
    out.Vertices.resize(vertexCount);
    if (vertexCount > 0)
        std::memcpy(out.Vertices.data(), data + cursor, vertexCount * sizeof(Vertex));
    cursor += vertexCount * sizeof(Vertex);

    if (indexCount > RemainingElements(size, cursor, sizeof(uint32)))
        return false;
    out.Indices.resize(indexCount);
    if (indexCount > 0)
        std::memcpy(out.Indices.data(), data + cursor, indexCount * sizeof(uint32));
    cursor += indexCount * sizeof(uint32);
    // Every index must address a real vertex of this submesh (A4).
    for (uint32 idx : out.Indices)
        if (idx >= vertexCount)
            return false;
    // Every vertex position must be finite.
    for (const Vertex& vertex : out.Vertices)
        if (!std::isfinite(vertex.Position[0]) || !std::isfinite(vertex.Position[1]) ||
            !std::isfinite(vertex.Position[2]))
            return false;

    if (hasColor) {
        const std::size_t floats = static_cast<std::size_t>(vertexCount) * 4u;
        if (floats > RemainingElements(size, cursor, sizeof(float)))
            return false;
        out.Color0.resize(floats);
        if (floats > 0)
            std::memcpy(out.Color0.data(), data + cursor, floats * sizeof(float));
        cursor += floats * sizeof(float);
    }
    if (hasUv1) {
        const std::size_t floats = static_cast<std::size_t>(vertexCount) * 2u;
        if (floats > RemainingElements(size, cursor, sizeof(float)))
            return false;
        out.TexCoords1.resize(floats);
        if (floats > 0)
            std::memcpy(out.TexCoords1.data(), data + cursor, floats * sizeof(float));
        cursor += floats * sizeof(float);
    }
    return true;
}

bool ReadMember(const char* data, std::size_t size, std::size_t& cursor, BakedMemberRef& out) {
    if (!ReadGuid(data, size, cursor, out.StableId) ||
        !ReadScalar(data, size, cursor, out.MeshContentHash) ||
        !ReadGuid(data, size, cursor, out.MaterialGuid) ||
        !ReadScalar(data, size, cursor, out.MeshHandleKey) ||
        !ReadMatrix(data, size, cursor, out.Transform))
        return false;
    return ReadScalar(data, size, cursor, out.ChosenLod) &&
           ReadScalar(data, size, cursor, out.CastsShadow) &&
           ReadScalar(data, size, cursor, out.RenderLayers.Bits);
}

} // namespace

bool WriteHlodCache(const std::filesystem::path& file, const HlodBakedScene& scene) {
    if (file.empty())
        return false;

    std::error_code fileError;
    const std::filesystem::path parent = file.parent_path();
    if (!parent.empty())
        std::filesystem::create_directories(parent, fileError);

    const std::filesystem::path temporary = FileSystem::MakeTemporarySiblingPath(file);
    {
        std::ofstream stream(temporary, std::ios::binary | std::ios::trunc);
        if (!stream)
            return false;

        WriteScalar(stream, kHlodCacheMagic);
        WriteScalar(stream, kHlodCacheFormatVersion);
        WriteScalar(stream, scene.Key.SourceHash);
        WriteScalar(stream, scene.Key.ConfigHash);
        WriteScalar(stream, scene.CellSize);
        WriteWorldPosition(stream, scene.GridOrigin);
        WriteScalar(stream, static_cast<uint32>(scene.Clusters.size()));

        for (const BakedCluster& cluster : scene.Clusters) {
            WriteScalar(stream, cluster.Cell.X);
            WriteScalar(stream, cluster.Cell.Y);
            WriteScalar(stream, cluster.Cell.Z);
            WriteVector3Int(stream, cluster.AnchorSector);
            WriteVector3(stream, cluster.SphereCenter);
            WriteScalar(stream, cluster.SphereRadius);
            WriteVector3(stream, cluster.BoundsMin);
            WriteVector3(stream, cluster.BoundsMax);
            WriteScalar(stream, cluster.ClusterSourceHash);
            WriteScalar(stream, cluster.RenderLayers.Bits);
            WriteScalar(stream, static_cast<uint32>(cluster.Members.size()));
            for (const BakedMemberRef& member : cluster.Members)
                WriteMember(stream, member);
            WriteScalar(stream, static_cast<uint32>(cluster.Submeshes.size()));
            for (const BakedSubmesh& submesh : cluster.Submeshes)
                WriteSubmesh(stream, submesh);
        }

        stream.flush();
        if (!stream.good()) {
            stream.close();
            std::filesystem::remove(temporary, fileError);
            return false;
        }
    }

    return FileSystem::PublishFile(temporary, file);
}

HlodCacheStatus ReadHlodCache(const std::filesystem::path& file,
                              const uint64* expectConfigHash,
                              HlodBakedScene& out) {
    out = HlodBakedScene{};

    ByteBuffer buffer;
    if (!ReadFileBytesShared(file, buffer))
        return HlodCacheStatus::Missing;

    const char* data = reinterpret_cast<const char*>(buffer.Data());
    const std::size_t size = buffer.Size();
    std::size_t cursor = 0;

    uint32 magic = 0, version = 0;
    if (!ReadScalar(data, size, cursor, magic) || magic != kHlodCacheMagic)
        return HlodCacheStatus::NotHlodFile;
    if (!ReadScalar(data, size, cursor, version) || version != kHlodCacheFormatVersion)
        return HlodCacheStatus::FormatMismatch;

    HlodBakedScene parsed;
    uint32 clusterCount = 0;
    if (!ReadScalar(data, size, cursor, parsed.Key.SourceHash) ||
        !ReadScalar(data, size, cursor, parsed.Key.ConfigHash) ||
        !ReadFinite(data, size, cursor, parsed.CellSize) || parsed.CellSize <= 0.0f ||
        !ReadWorldPosition(data, size, cursor, parsed.GridOrigin) ||
        !ReadScalar(data, size, cursor, clusterCount))
        return HlodCacheStatus::Corrupt;

    if (expectConfigHash && parsed.Key.ConfigHash != *expectConfigHash)
        return HlodCacheStatus::KeyMismatch;

    if (clusterCount > kMaxClusters || clusterCount > RemainingElements(size, cursor, kMinClusterBytes))
        return HlodCacheStatus::Corrupt;

    parsed.Clusters.resize(clusterCount);
    for (uint32 c = 0; c < clusterCount; ++c) {
        BakedCluster& cluster = parsed.Clusters[c];
        uint32 memberCount = 0, submeshCount = 0;
        if (!ReadScalar(data, size, cursor, cluster.Cell.X) ||
            !ReadScalar(data, size, cursor, cluster.Cell.Y) ||
            !ReadScalar(data, size, cursor, cluster.Cell.Z) ||
            !ReadVector3Int(data, size, cursor, cluster.AnchorSector) ||
            !ReadVector3(data, size, cursor, cluster.SphereCenter) ||
            !ReadFinite(data, size, cursor, cluster.SphereRadius) || cluster.SphereRadius < 0.0f ||
            !ReadVector3(data, size, cursor, cluster.BoundsMin) ||
            !ReadVector3(data, size, cursor, cluster.BoundsMax) ||
            !ReadScalar(data, size, cursor, cluster.ClusterSourceHash) ||
            !ReadScalar(data, size, cursor, cluster.RenderLayers.Bits) ||
            !ReadScalar(data, size, cursor, memberCount))
            return HlodCacheStatus::Corrupt;
        if (memberCount > kMaxMembersPerCluster ||
            memberCount > RemainingElements(size, cursor, kMinMemberBytes))
            return HlodCacheStatus::Corrupt;
        cluster.Members.resize(memberCount);
        for (uint32 m = 0; m < memberCount; ++m)
            if (!ReadMember(data, size, cursor, cluster.Members[m]))
                return HlodCacheStatus::Corrupt;

        if (!ReadScalar(data, size, cursor, submeshCount))
            return HlodCacheStatus::Corrupt;
        if (submeshCount > kMaxSubmeshesPerCluster ||
            submeshCount > RemainingElements(size, cursor, kMinSubmeshBytes))
            return HlodCacheStatus::Corrupt;
        cluster.Submeshes.resize(submeshCount);
        for (uint32 s = 0; s < submeshCount; ++s)
            if (!ReadSubmesh(data, size, cursor, cluster.Submeshes[s]))
                return HlodCacheStatus::Corrupt;
    }

    out = std::move(parsed);
    return HlodCacheStatus::Hit;
}

} // namespace Hlod
} // namespace GameEngine
