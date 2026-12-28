#include "Assets/HlodCache.h"

#include "Assets/ModelAsset.h"
#include "EngineLogCapture.h"
#include "FileSystem/FileSystem.h"
#include "Memory/AllocationCountScope.h"
#include "Platform/Process.h"
#include "PublishTemporaryNameCapture.h"
#include "Scene/SceneValue.h"
#include "TestTempDir.h"

#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Hlod;
namespace fs = std::filesystem;

namespace {

GUID Guid(const char* s) { return GUID::Derive(GUID::Null(), s); }

// The anchor of a cluster within 16,384 m of the origin on every axis.
constexpr Mathematics::Vector3Int kNoAnchor{};

BakedMemberRef MakeMember(const char* id, uint64 contentHash, const char* material) {
    BakedMemberRef m;
    m.StableId = Guid(id);
    m.MeshContentHash = contentHash;
    m.MaterialGuid = Guid(material);
    m.MeshHandleKey = 0x1234;
    m.Transform[3][0] = 3.0f; m.Transform[3][1] = 4.0f; m.Transform[3][2] = 5.0f;
    m.ChosenLod = 2u;
    m.CastsShadow = 1u;
    return m;
}

BakedSubmesh MakeSubmesh(const char* material, uint32 verts, bool withColor, bool withUv1) {
    BakedSubmesh sm;
    sm.MaterialGuid = Guid(material);
    for (uint32 i = 0; i < verts; ++i) {
        Vertex v;
        v.Position[0] = static_cast<float>(i);
        v.Normal[2] = 1.0f;
        v.Tangent[0] = 1.0f; v.Tangent[3] = 1.0f;
        sm.Vertices.push_back(v);
    }
    // A valid triangle list over the vertices.
    for (uint32 i = 0; i + 2 < verts; ++i)
        sm.Indices.insert(sm.Indices.end(), {i, i + 1, i + 2});
    if (withColor)
        sm.Color0.assign(static_cast<size_t>(verts) * 4u, 0.5f);
    if (withUv1)
        sm.TexCoords1.assign(static_cast<size_t>(verts) * 2u, 0.25f);
    return sm;
}

HlodBakedScene MakeScene() {
    HlodBakedScene scene;
    scene.CellSize = 64.0f;
    scene.GridOrigin = Mathematics::WorldPosition{1.0, 2.0, 3.0};

    BakedCluster c0;
    c0.Cell = {1, -2, 3};
    c0.AnchorSector = Mathematics::Vector3Int(293, 0, -7);
    c0.SphereCenter.x = 10.0f; c0.SphereRadius = 5.5f;
    c0.BoundsMin.x = 0.0f; c0.BoundsMax.x = 20.0f;
    c0.Members = {MakeMember("e/0", 0xAA, "m/a"), MakeMember("e/1", 0xBB, "m/b")};
    c0.ClusterSourceHash = ComputeClusterSourceHash(c0.AnchorSector, c0.Members);
    c0.Submeshes = {MakeSubmesh("m/a", 6, /*color*/ true, /*uv1*/ false),
                    MakeSubmesh("m/b", 5, /*color*/ false, /*uv1*/ true)};

    BakedCluster c1;
    c1.Cell = {4, 0, 0};
    c1.SphereCenter.x = 60.0f; c1.SphereRadius = 2.0f;
    c1.Members = {MakeMember("e/2", 0xCC, "m/c")};
    c1.Members[0].RenderLayers = Rendering::RenderLayerMask::FromLayer(5);
    c1.RenderLayers = Rendering::RenderLayerMask::FromLayer(5);
    c1.ClusterSourceHash = ComputeClusterSourceHash(c1.AnchorSector, c1.Members);
    c1.Submeshes = {MakeSubmesh("m/c", 4, false, false)};

    scene.Clusters = {c0, c1};
    scene.Key.ConfigHash = 0xDEADBEEF;
    scene.Key.SourceHash = 0xC0FFEE;
    return scene;
}

bool SubmeshEqual(const BakedSubmesh& a, const BakedSubmesh& b) {
    if (a.MaterialGuid != b.MaterialGuid) return false;
    if (a.Vertices.size() != b.Vertices.size()) return false;
    if (std::memcmp(a.Vertices.data(), b.Vertices.data(), a.Vertices.size() * sizeof(Vertex)) != 0)
        return false;
    return a.Indices == b.Indices && a.Color0 == b.Color0 && a.TexCoords1 == b.TexCoords1;
}

class HlodCacheTest : public ::testing::Test {
protected:
    void SetUp() override {
        const uint64 tok = static_cast<uint64>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        m_Dir = fs::temp_directory_path() / ("hlodcache_" + std::to_string(tok));
        fs::create_directories(m_Dir);
    }
    void TearDown() override {
        std::error_code ec;
        fs::remove_all(FileSystem::ExtendedLengthPath(m_Dir), ec);
    }
    fs::path File() const { return m_Dir / "scene.gehlod"; }
    fs::path m_Dir;
};

std::string ReadAllBytes(const fs::path& p) {
    std::ifstream is(p, std::ios::binary);
    std::ostringstream ss;
    ss << is.rdbuf();
    return ss.str();
}

struct CutRead {
    HlodCacheStatus Status = HlodCacheStatus::Missing;
    uint64 Allocations = 0;
};

// Writes the first `size` bytes of `bytes` to `file`, then reads it and counts the allocations of the read.
CutRead ReadCutFile(const fs::path& file, const std::string& bytes, size_t size) {
    {
        std::ofstream os(file, std::ios::binary | std::ios::trunc);
        os.write(bytes.data(), static_cast<std::streamsize>(size));
    }
    CutRead result;
    HlodBakedScene loaded;
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    result.Status = ReadHlodCache(file, nullptr, loaded);
    result.Allocations = scope.Count();
    return result;
}

} // namespace

TEST_F(HlodCacheTest, RoundTripEqualsInMemory) {
    HlodBakedScene scene = MakeScene();
    ASSERT_TRUE(WriteHlodCache(File(), scene));

    HlodBakedScene loaded;
    EXPECT_EQ(ReadHlodCache(File(), nullptr, loaded), HlodCacheStatus::Hit);

    EXPECT_FLOAT_EQ(loaded.CellSize, scene.CellSize);
    EXPECT_EQ(loaded.Key.SourceHash, scene.Key.SourceHash);
    EXPECT_EQ(loaded.Key.ConfigHash, scene.Key.ConfigHash);
    ASSERT_EQ(loaded.Clusters.size(), scene.Clusters.size());
    for (size_t c = 0; c < scene.Clusters.size(); ++c) {
        const BakedCluster& a = scene.Clusters[c];
        const BakedCluster& b = loaded.Clusters[c];
        EXPECT_EQ(a.Cell, b.Cell);
        EXPECT_FLOAT_EQ(a.SphereRadius, b.SphereRadius);
        EXPECT_EQ(a.ClusterSourceHash, b.ClusterSourceHash);
        EXPECT_EQ(a.RenderLayers, b.RenderLayers);
        ASSERT_EQ(a.Members.size(), b.Members.size());
        for (size_t m = 0; m < a.Members.size(); ++m) {
            EXPECT_EQ(a.Members[m].StableId, b.Members[m].StableId);
            EXPECT_EQ(a.Members[m].MaterialGuid, b.Members[m].MaterialGuid);
            EXPECT_EQ(a.Members[m].ChosenLod, b.Members[m].ChosenLod);
            EXPECT_EQ(a.Members[m].RenderLayers, b.Members[m].RenderLayers);
        }
        ASSERT_EQ(a.Submeshes.size(), b.Submeshes.size());
        for (size_t s = 0; s < a.Submeshes.size(); ++s)
            EXPECT_TRUE(SubmeshEqual(a.Submeshes[s], b.Submeshes[s]));
    }
}

// A cache in a folder whose path passes the 260 characters of a plain Windows path is written and reads back.
TEST_F(HlodCacheTest, ACacheUnderALongPathIsWrittenAndReadsBack) {
    const HlodBakedScene scene = MakeScene();
    const fs::path file = m_Dir / TestUtils::LongRelativeFolder(300) / "scene.gehlod";
    ASSERT_TRUE(WriteHlodCache(file, scene));

    HlodBakedScene loaded;
    ASSERT_EQ(ReadHlodCache(file, nullptr, loaded), HlodCacheStatus::Hit);
    ASSERT_EQ(loaded.Clusters.size(), scene.Clusters.size());
    ASSERT_EQ(loaded.Clusters[0].Submeshes.size(), scene.Clusters[0].Submeshes.size());
    EXPECT_TRUE(SubmeshEqual(loaded.Clusters[0].Submeshes[0], scene.Clusters[0].Submeshes[0]));
}

TEST_F(HlodCacheTest, ConfigHashMismatchRejected) {
    HlodBakedScene scene = MakeScene();
    ASSERT_TRUE(WriteHlodCache(File(), scene));

    const uint64 wrong = 0x2222;
    HlodBakedScene loaded;
    EXPECT_EQ(ReadHlodCache(File(), &wrong, loaded), HlodCacheStatus::KeyMismatch);
    EXPECT_TRUE(loaded.Clusters.empty());

    const uint64 right = scene.Key.ConfigHash;
    EXPECT_EQ(ReadHlodCache(File(), &right, loaded), HlodCacheStatus::Hit);
    EXPECT_EQ(loaded.Key.SourceHash, scene.Key.SourceHash);
}

// The S1 stale-proxy pin: a .gehlod whose ConfigHash was folded with a
// DIFFERENT kLodGeneratorVersion (a bake from before a cook-semantics bump)
// must be rejected by a reader expecting the current version's hash — this is
// the exact check that keeps v(N-1) proxy geometry from silently drawing
// beside v(N) members after a generator upgrade.
TEST_F(HlodCacheTest, WrongLodGeneratorVersionBakeIsRejected) {
    GridConfig config;
    config.CellSize = 64.0f;

    HlodBakedScene scene = MakeScene();
    scene.Key.ConfigHash =
        ComputeHlodConfigHash(config, kFbxImportGeometryVersion, kLodGeneratorVersion - 1u);
    ASSERT_TRUE(WriteHlodCache(File(), scene));

    const uint64 current = ComputeHlodConfigHash(config);
    HlodBakedScene loaded;
    EXPECT_EQ(ReadHlodCache(File(), &current, loaded), HlodCacheStatus::KeyMismatch)
        << "a bake from the previous LOD generator version was accepted";
    EXPECT_TRUE(loaded.Clusters.empty());

    // Same bake re-keyed with the current version: accepted.
    scene.Key.ConfigHash = current;
    ASSERT_TRUE(WriteHlodCache(File(), scene));
    EXPECT_EQ(ReadHlodCache(File(), &current, loaded), HlodCacheStatus::Hit);
}

TEST_F(HlodCacheTest, TruncatedBlobRejected) {
    HlodBakedScene scene = MakeScene();
    ASSERT_TRUE(WriteHlodCache(File(), scene));
    const std::string bytes = ReadAllBytes(File());

    // Truncate to half; must not Hit and must leave `loaded` empty.
    for (size_t cut : {bytes.size() / 2, bytes.size() - 4, size_t{8}}) {
        std::ofstream os(File(), std::ios::binary | std::ios::trunc);
        os.write(bytes.data(), static_cast<std::streamsize>(cut));
        os.close();
        HlodBakedScene loaded;
        const HlodCacheStatus s = ReadHlodCache(File(), nullptr, loaded);
        EXPECT_NE(s, HlodCacheStatus::Hit) << "cut=" << cut;
        EXPECT_TRUE(loaded.Clusters.empty());
    }
}

TEST_F(HlodCacheTest, WrongMagicIsNotAHlodFile) {
    std::ofstream os(File(), std::ios::binary | std::ios::trunc);
    const uint32 garbage[4] = {0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u};
    os.write(reinterpret_cast<const char*>(garbage), sizeof(garbage));
    os.close();
    HlodBakedScene loaded;
    EXPECT_EQ(ReadHlodCache(File(), nullptr, loaded), HlodCacheStatus::NotHlodFile);
}

// A whole file of format version 2 (32-bit grid origin, no cluster anchors) with no cluster.
TEST_F(HlodCacheTest, VersionTwoFileIsFormatMismatch) {
    std::ofstream os(File(), std::ios::binary | std::ios::trunc);
    const uint32 magic = 0x4745484Cu;
    const uint32 version = 2u;
    const uint64 sourceHash = 0x1u;
    const uint64 configHash = 0x2u;
    const float cellSize = 64.0f;
    const float gridOrigin[3] = {0.0f, 0.0f, 0.0f};
    const uint32 clusterCount = 0u;
    os.write(reinterpret_cast<const char*>(&magic), sizeof(magic));
    os.write(reinterpret_cast<const char*>(&version), sizeof(version));
    os.write(reinterpret_cast<const char*>(&sourceHash), sizeof(sourceHash));
    os.write(reinterpret_cast<const char*>(&configHash), sizeof(configHash));
    os.write(reinterpret_cast<const char*>(&cellSize), sizeof(cellSize));
    os.write(reinterpret_cast<const char*>(gridOrigin), sizeof(gridOrigin));
    os.write(reinterpret_cast<const char*>(&clusterCount), sizeof(clusterCount));
    os.close();
    HlodBakedScene loaded;
    EXPECT_EQ(ReadHlodCache(File(), nullptr, loaded), HlodCacheStatus::FormatMismatch);
}

// A cluster 300 km out: its anchor sector, frame center and the grid origin come back bit for bit.
TEST_F(HlodCacheTest, RoundTripKeepsAnchorsAndCentersBitForBit) {
    HlodBakedScene scene = MakeScene();
    scene.GridOrigin = Mathematics::WorldPosition{300000.0625, -1.5, 299999.987};
    scene.Clusters[0].AnchorSector = Mathematics::Vector3Int(293, 0, 293);
    scene.Clusters[0].SphereCenter = Mathematics::Vector3{-31.988f, 2.0f, -32.013f};
    ASSERT_TRUE(WriteHlodCache(File(), scene));

    HlodBakedScene loaded;
    ASSERT_EQ(ReadHlodCache(File(), nullptr, loaded), HlodCacheStatus::Hit);
    EXPECT_EQ(loaded.GridOrigin, scene.GridOrigin);
    ASSERT_EQ(loaded.Clusters.size(), scene.Clusters.size());
    for (size_t c = 0; c < scene.Clusters.size(); ++c) {
        const BakedCluster& a = scene.Clusters[c];
        const BakedCluster& b = loaded.Clusters[c];
        EXPECT_EQ(a.AnchorSector, b.AnchorSector) << "cluster " << c;
        EXPECT_EQ(std::bit_cast<uint32>(a.SphereCenter.x), std::bit_cast<uint32>(b.SphereCenter.x));
        EXPECT_EQ(std::bit_cast<uint32>(a.SphereCenter.y), std::bit_cast<uint32>(b.SphereCenter.y));
        EXPECT_EQ(std::bit_cast<uint32>(a.SphereCenter.z), std::bit_cast<uint32>(b.SphereCenter.z));
        for (size_t member = 0; member < a.Members.size(); ++member)
            EXPECT_EQ(a.Members[member].Transform, b.Members[member].Transform);
    }
}

// The reader checks a spatial value before use: a cluster center that is not a number is Corrupt.
TEST_F(HlodCacheTest, NonFiniteClusterCenterIsCorrupt) {
    HlodBakedScene scene = MakeScene();
    scene.Clusters[1].SphereCenter.y = std::numeric_limits<float>::quiet_NaN();
    ASSERT_TRUE(WriteHlodCache(File(), scene));
    HlodBakedScene loaded;
    EXPECT_EQ(ReadHlodCache(File(), nullptr, loaded), HlodCacheStatus::Corrupt);
    EXPECT_TRUE(loaded.Clusters.empty());
}

// A member transform that is not finite is Corrupt.
TEST_F(HlodCacheTest, NonFiniteMemberTransformIsCorrupt) {
    HlodBakedScene scene = MakeScene();
    scene.Clusters[0].Members[1].Transform[3][2] = std::numeric_limits<float>::infinity();
    ASSERT_TRUE(WriteHlodCache(File(), scene));
    HlodBakedScene loaded;
    EXPECT_EQ(ReadHlodCache(File(), nullptr, loaded), HlodCacheStatus::Corrupt);
    EXPECT_TRUE(loaded.Clusters.empty());
}

// A proxy vertex position that is not finite is Corrupt.
TEST_F(HlodCacheTest, NonFiniteProxyVertexIsCorrupt) {
    HlodBakedScene scene = MakeScene();
    scene.Clusters[1].Submeshes[0].Vertices[2].Position[1] = std::numeric_limits<float>::quiet_NaN();
    ASSERT_TRUE(WriteHlodCache(File(), scene));
    HlodBakedScene loaded;
    EXPECT_EQ(ReadHlodCache(File(), nullptr, loaded), HlodCacheStatus::Corrupt);
    EXPECT_TRUE(loaded.Clusters.empty());
}

TEST_F(HlodCacheTest, OutOfBoundsIndexRejected) {
    HlodBakedScene scene = MakeScene();
    // Corrupt an index to reference a non-existent vertex.
    scene.Clusters[1].Submeshes[0].Indices[0] = 9999u;
    ASSERT_TRUE(WriteHlodCache(File(), scene));
    HlodBakedScene loaded;
    EXPECT_EQ(ReadHlodCache(File(), nullptr, loaded), HlodCacheStatus::Corrupt);
    EXPECT_TRUE(loaded.Clusters.empty());
}

// A count larger than the bytes after it is Corrupt before the reader allocates for it. A file cut just after
// a count reads with the allocations of the same file cut inside that count.
TEST_F(HlodCacheTest, CountPastTheFileEndIsCorruptBeforeAllocation) {
    HlodBakedScene noCluster = MakeScene();
    noCluster.Clusters.clear();
    ASSERT_TRUE(WriteHlodCache(File(), noCluster));
    const size_t clusterCountEnd = ReadAllBytes(File()).size();

    HlodBakedScene emptyCluster = MakeScene();
    emptyCluster.Clusters.resize(1);
    emptyCluster.Clusters[0].Members.clear();
    emptyCluster.Clusters[0].Submeshes.clear();
    ASSERT_TRUE(WriteHlodCache(File(), emptyCluster));
    const size_t submeshCountEnd = ReadAllBytes(File()).size();
    const size_t memberCountEnd = submeshCountEnd - sizeof(uint32);

    HlodBakedScene noMember = MakeScene();
    noMember.Clusters[0].Members.clear();
    ASSERT_TRUE(WriteHlodCache(File(), noMember));
    const std::string noMemberBytes = ReadAllBytes(File());
    ASSERT_TRUE(WriteHlodCache(File(), MakeScene()));
    const std::string sceneBytes = ReadAllBytes(File());

    struct Case {
        const char* Count;
        const std::string& Bytes;
        size_t CountEnd;
    };
    const Case cases[] = {{"clusters", sceneBytes, clusterCountEnd},
                          {"members", sceneBytes, memberCountEnd},
                          {"submeshes", noMemberBytes, submeshCountEnd}};
    for (const Case& c : cases) {
        SCOPED_TRACE(c.Count);
        const CutRead insideCount = ReadCutFile(File(), c.Bytes, c.CountEnd - 1);
        const CutRead afterCount = ReadCutFile(File(), c.Bytes, c.CountEnd);
        EXPECT_EQ(insideCount.Status, HlodCacheStatus::Corrupt);
        EXPECT_EQ(afterCount.Status, HlodCacheStatus::Corrupt);
        EXPECT_EQ(afterCount.Allocations, insideCount.Allocations);
    }
}

TEST_F(HlodCacheTest, MissingFileReported) {
    HlodBakedScene loaded;
    EXPECT_EQ(ReadHlodCache(m_Dir / "nope.gehlod", nullptr, loaded), HlodCacheStatus::Missing);
}

// --- Bake-key sensitivity (C3) ---

TEST(HlodClusterSourceHash, PerturbingAnyMemberFieldChangesHash) {
    std::vector<BakedMemberRef> base = {MakeMember("e/0", 0xAA, "m/a"),
                                        MakeMember("e/1", 0xBB, "m/b")};
    const uint64 h0 = ComputeClusterSourceHash(kNoAnchor, base);

    auto perturbed = base;
    perturbed[0].Transform[3][0] += 1.0f; // moved member
    EXPECT_NE(ComputeClusterSourceHash(kNoAnchor, perturbed), h0);

    perturbed = base;
    perturbed[0].MeshContentHash ^= 0x1; // content changed
    EXPECT_NE(ComputeClusterSourceHash(kNoAnchor, perturbed), h0);

    perturbed = base;
    perturbed[0].MaterialGuid = Guid("m/reassigned"); // material reassignment (C3)
    EXPECT_NE(ComputeClusterSourceHash(kNoAnchor, perturbed), h0);

    perturbed = base;
    perturbed[0].MeshHandleKey ^= 0x1; // mesh handle / submesh selector
    EXPECT_NE(ComputeClusterSourceHash(kNoAnchor, perturbed), h0);

    perturbed = base;
    perturbed[0].ChosenLod += 1; // chosen LOD
    EXPECT_NE(ComputeClusterSourceHash(kNoAnchor, perturbed), h0);

    perturbed = base;
    perturbed[0].RenderLayers = Rendering::RenderLayerMask::FromLayer(3); // layer edit
    EXPECT_NE(ComputeClusterSourceHash(kNoAnchor, perturbed), h0);

    // The cluster's anchor is part of the key.
    EXPECT_NE(ComputeClusterSourceHash(Mathematics::Vector3Int(0, 0, 1), base), h0);

    // Unrelated: re-hashing the untouched set is stable.
    EXPECT_EQ(ComputeClusterSourceHash(kNoAnchor, base), h0);
}

TEST(HlodClusterSourceHash, SubGridTransformNoiseDoesNotStale) {
    std::vector<BakedMemberRef> base = {MakeMember("e/0", 0xAA, "m/a")};
    const uint64 h0 = ComputeClusterSourceHash(kNoAnchor, base);
    auto jittered = base;
    jittered[0].Transform[3][0] += 1e-6f; // below the 1/4096 quantization grid
    EXPECT_EQ(ComputeClusterSourceHash(kNoAnchor, jittered), h0);
}

// A reload hashes the world-absolute translations read back from the scene file. FormatFloat3 writes the shortest
// exact text, and ParseFloat3 reads each part as a double, then rounds it to a float. The round trip must keep every
// bit at large coordinates, or an unmodified scene always reloads members-only.
TEST(HlodClusterSourceHash, StableAcrossSceneFloatRoundTripAtLargeCoordinates) {
    const float coords[] = {1500.0f,
                            1234.5678f,
                            -8191.03125f,
                            std::nextafterf(1500.0f, 2000.0f),
                            99999.984375f,
                            0.1f};
    for (float x : coords) {
        const std::string text = Scene::FormatFloat3(x, x * 0.5f, -x);
        Scene::Float3 back{};
        ASSERT_TRUE(Scene::ParseFloat3(text, back)) << text;
        EXPECT_EQ(std::bit_cast<uint32>(back.X), std::bit_cast<uint32>(x)) << text;
        EXPECT_EQ(std::bit_cast<uint32>(back.Y), std::bit_cast<uint32>(x * 0.5f)) << text;
        EXPECT_EQ(std::bit_cast<uint32>(back.Z), std::bit_cast<uint32>(-x)) << text;
    }

    // Hash level: a member translated ~1.5 km from the origin keeps an identical
    // cluster source hash after its translation makes the save→load round trip.
    std::vector<BakedMemberRef> base = {MakeMember("e/far", 0xAA, "m/a")};
    base[0].Transform[3][0] = 1500.03125f;
    base[0].Transform[3][1] = 12.7f;
    base[0].Transform[3][2] = -1499.4f;
    const uint64 h0 = ComputeClusterSourceHash(kNoAnchor, base);

    auto reloaded = base;
    const std::string text = Scene::FormatFloat3(
        base[0].Transform[3][0], base[0].Transform[3][1], base[0].Transform[3][2]);
    Scene::Float3 parsed{};
    ASSERT_TRUE(Scene::ParseFloat3(text, parsed));
    reloaded[0].Transform[3][0] = parsed.X;
    reloaded[0].Transform[3][1] = parsed.Y;
    reloaded[0].Transform[3][2] = parsed.Z;
    EXPECT_EQ(ComputeClusterSourceHash(kNoAnchor, reloaded), h0);
}

TEST(HlodConfigHash, PerturbingConfigChangesHash) {
    GridConfig base;
    const uint64 h0 = ComputeHlodConfigHash(base);

    GridConfig c = base; c.CellSize += 1.0f;
    EXPECT_NE(ComputeHlodConfigHash(c), h0);
    c = base; c.MaxInstancingRatio += 1.0f;
    EXPECT_NE(ComputeHlodConfigHash(c), h0);
    c = base; c.MinMembers += 1;
    EXPECT_NE(ComputeHlodConfigHash(c), h0);
    c = base; c.VbBudgetBytes += 1;
    EXPECT_NE(ComputeHlodConfigHash(c), h0);
    c = base; c.GridOrigin.Y += 1.0;
    EXPECT_NE(ComputeHlodConfigHash(c), h0);

    EXPECT_EQ(ComputeHlodConfigHash(base), h0);
}

TEST(HlodConfigHash, FoldsFbxGeometryVersion) {
    // The proxy is merged from FBX-imported member meshes, so a loader-geometry
    // bump must invalidate stale .gehlod proxies. The default binds the current
    // salt; a different version must produce a different key.
    GridConfig base;
    const uint64 current = ComputeHlodConfigHash(base);
    EXPECT_EQ(ComputeHlodConfigHash(base, kFbxImportGeometryVersion), current);
    EXPECT_NE(ComputeHlodConfigHash(base, kFbxImportGeometryVersion + 1u), current);
}

TEST(HlodConfigHash, FoldsLodGeneratorVersion) {
    // The proxy bakes each member's coarsest COOKED LOD, so a .gelod cook-
    // semantics bump (kLodGeneratorVersion) must invalidate .gehlod bakes built
    // from the old cooks — otherwise a bake keyed only on model source + config
    // revalidates as Hit and keeps stale proxy geometry at far field.
    GridConfig base;
    const uint64 current = ComputeHlodConfigHash(base);
    EXPECT_EQ(ComputeHlodConfigHash(base, kFbxImportGeometryVersion, kLodGeneratorVersion),
              current);
    EXPECT_NE(ComputeHlodConfigHash(base, kFbxImportGeometryVersion, kLodGeneratorVersion + 1u),
              current);
}

TEST(HlodConfigHash, FoldsBakerVersion) {
    // kHlodBakerVersion marks a change in the proxy geometry the baker produces
    // for unchanged inputs. Without the fold, every proxy cooked by the previous
    // baker revalidates as Hit and the old geometry stays at far field.
    GridConfig base;
    const uint64 current = ComputeHlodConfigHash(base);
    EXPECT_EQ(ComputeHlodConfigHash(base, kFbxImportGeometryVersion, kLodGeneratorVersion,
                                    kHlodBakerVersion),
              current);
    EXPECT_NE(ComputeHlodConfigHash(base, kFbxImportGeometryVersion, kLodGeneratorVersion,
                                    kHlodBakerVersion + 1u),
              current);
}

// A bake from baker version 2 has no own level of a mesh with UV1 and took no UV1 from an own level: a reader of
// the current version rejects it, so the far mesh is baked again.
TEST_F(HlodCacheTest, ABakeFromBakerVersionTwoIsRejected) {
    GridConfig config;
    config.CellSize = 64.0f;
    HlodBakedScene scene = MakeScene();
    scene.Key.ConfigHash = ComputeHlodConfigHash(config, kFbxImportGeometryVersion, kLodGeneratorVersion, 2u);
    ASSERT_TRUE(WriteHlodCache(File(), scene));

    const uint64 current = ComputeHlodConfigHash(config);
    HlodBakedScene loaded;
    EXPECT_EQ(ReadHlodCache(File(), &current, loaded), HlodCacheStatus::KeyMismatch)
        << "a bake from baker version 2 was taken";
    EXPECT_TRUE(loaded.Clusters.empty());
}

// A failed publish onto a directory reports the temporary sibling name, pinning
// MakeTemporarySiblingPath and the sweep shape. On Windows, rename onto a
// directory retries access errors in PublishFile (~1.6 s for two calls).
TEST_F(HlodCacheTest, StagedTemporaryMatchesOrphanedTemporarySweepShape) {
    const HlodBakedScene scene = MakeScene();
    const fs::path blockedTarget = m_Dir / "blocked.gehlod";
    ASSERT_TRUE(fs::create_directories(blockedTarget));

    std::vector<std::string> warnings;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        EXPECT_FALSE(WriteHlodCache(blockedTarget, scene));
        EXPECT_FALSE(WriteHlodCache(blockedTarget, scene));
        Logger::Log::Flush();
    }

    const std::vector<std::string> stagedNames = TestLog::ExtractFailedPublishTemporaryNames(warnings);
    ASSERT_EQ(stagedNames.size(), 2u);
    EXPECT_NE(stagedNames[0], stagedNames[1]);

    const std::string expectedPrefix =
        "blocked.gehlod.ge-" + std::to_string(Platform::GetCurrentProcessId()) + "-";
    for (const std::string& stagedName : stagedNames) {
        EXPECT_FALSE(fs::exists(m_Dir / stagedName)) << "failed publish left temporary behind: " << stagedName;
        ASSERT_TRUE(FileSystem::IsTemporarySiblingName(stagedName)) << "staged=" << stagedName;
        EXPECT_EQ(FileSystem::TemporarySiblingTarget(stagedName), "blocked.gehlod");
        ASSERT_TRUE(stagedName.starts_with(expectedPrefix)) << "staged=" << stagedName;
    }

    // Recreate a live-process temporary and a dead-process temporary using the
    // exact name shape emitted by WriteHlodCache; the sweep removes only the orphan.
    const std::string liveName = stagedNames[0];
    const std::string deadName = "blocked.gehlod.ge-2147483600-" + liveName.substr(expectedPrefix.size());
    const fs::path liveFile = m_Dir / liveName;
    const fs::path deadFile = m_Dir / deadName;
    { std::ofstream(liveFile, std::ios::binary) << "live"; }
    { std::ofstream(deadFile, std::ios::binary) << "dead"; }

    EXPECT_EQ(FileSystem::RemoveOrphanedTemporaryFiles(m_Dir, ".gehlod"), 1u);
    EXPECT_FALSE(fs::exists(deadFile));
    EXPECT_TRUE(fs::exists(liveFile));
}
