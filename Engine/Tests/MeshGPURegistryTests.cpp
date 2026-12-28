// Tests for MeshGPURegistry: GUID-keyed deduplication, shared GPU resources,
// multi-entity same model, unregistration, handle stability, and the mutual
// exclusion that lets several ECS-wave systems register at once.

#include <gtest/gtest.h>

#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/MeshPoolGrowth.h"
#include "Engine/Rendering/RenderServices.h"
#include "Assets/MeshLODGeometry.h"
#include "Assets/ModelAsset.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Geometry/VertexAttributeFlags.h"

#include <algorithm>
#include <atomic>
#include <barrier>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;

#include "SharedHeadlessDevice.h"

// --- Unit tests using RegisterSubmesh directly (no file I/O needed) ---

class MeshGPURegistryTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_device = SharedHeadlessDevice();
        if (!m_device)
        {
            GTEST_SKIP() << "No Vulkan device available";
        }
        m_registry.Initialize(m_device);
    }

    void TearDown() override
    {
        m_registry.Shutdown();
    }

    // Build a minimal test mesh with a single triangle.
    Mesh MakeTriangleMesh(bool withNormals = true, bool withUV = true, bool skinned = false)
    {
        Mesh m{};
        m.Name = "TestTriangle";

        Vertex v0{}, v1{}, v2{};
        v0.Position[0] = 0.0f; v0.Position[1] = 1.0f; v0.Position[2] = 0.0f;
        v1.Position[0] = -1.0f; v1.Position[1] = -1.0f; v1.Position[2] = 0.0f;
        v2.Position[0] = 1.0f; v2.Position[1] = -1.0f; v2.Position[2] = 0.0f;

        if (withNormals)
        {
            v0.Normal[2] = 1.0f;
            v1.Normal[2] = 1.0f;
            v2.Normal[2] = 1.0f;
        }

        if (withUV)
        {
            v0.TexCoords[0] = 0.5f; v0.TexCoords[1] = 0.0f;
            v1.TexCoords[0] = 0.0f; v1.TexCoords[1] = 1.0f;
            v2.TexCoords[0] = 1.0f; v2.TexCoords[1] = 1.0f;
        }

        m.Vertices = {v0, v1, v2};
        m.Indices = {0, 1, 2};
        m.MaterialIndex = 0;

        m.MinBounds[0] = -1.0f; m.MinBounds[1] = -1.0f; m.MinBounds[2] = 0.0f;
        m.MaxBounds[0] = 1.0f;  m.MaxBounds[1] = 1.0f;  m.MaxBounds[2] = 0.0f;

        if (skinned)
        {
            m.Skinned = true;
            m.Joints0 = {0, 0, 0, 0,  1, 0, 0, 0,  1, 0, 0, 0};
            m.Weights0 = {1.0f, 0.0f, 0.0f, 0.0f,
                          0.5f, 0.5f, 0.0f, 0.0f,
                          0.5f, 0.5f, 0.0f, 0.0f};
        }

        return m;
    }

    Mesh MakeUint32IndexMesh(uint32_t vertexCount, uint32_t indexCount)
    {
        Mesh m{};
        m.Name = "TestUint32Mesh";
        m.MaterialIndex = 0;

        m.Vertices.resize(vertexCount);
        for (uint32_t i = 0; i < vertexCount; ++i)
        {
            Vertex& v = m.Vertices[i];
            v.Position[0] = static_cast<float>(i % 256u) * 0.01f;
            v.Position[1] = static_cast<float>((i / 256u) % 256u) * 0.01f;
            v.Position[2] = 0.0f;
            v.Normal[2] = 1.0f;
            v.TexCoords[0] = 0.0f;
            v.TexCoords[1] = 0.0f;
        }

        m.Indices.resize(indexCount);
        for (uint32_t i = 0; i < indexCount; ++i)
            m.Indices[i] = i % 3u;

        m.MinBounds[0] = 0.0f; m.MinBounds[1] = 0.0f; m.MinBounds[2] = 0.0f;
        m.MaxBounds[0] = 2.55f; m.MaxBounds[1] = 2.55f; m.MaxBounds[2] = 0.0f;
        return m;
    }

    IDevice* m_device = nullptr;
    MeshGPURegistry m_registry;
};

// Basic registration produces a valid handle with correct vertex flags.
TEST_F(MeshGPURegistryTest, RegisterSubmesh_ProducesValidHandle)
{
    GUID guid = GUID::Generate();
    Mesh mesh = MakeTriangleMesh();
    MeshGPUKey key{guid, 0};

    MeshGPUHandle handle = m_registry.RegisterSubmesh(key, mesh);
    ASSERT_TRUE(handle.IsValid());

    const MeshGPUEntry* entry = m_registry.Find(handle);
    ASSERT_NE(entry, nullptr);
    MeshGPUEntryBindings bindings{};
    ASSERT_TRUE(m_registry.TryGetDrawableBindings(*entry, bindings));
    EXPECT_TRUE(bindings.coreVB.IsValid());
    EXPECT_TRUE(bindings.indexBuffer.IsValid());
    EXPECT_EQ(entry->indexCount, 3u);
    EXPECT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasPosition));
    EXPECT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasNormal));
    EXPECT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasUV0));
}

// Registering the same key twice returns the same handle (deduplication).
TEST_F(MeshGPURegistryTest, RegisterSubmesh_Deduplicates)
{
    GUID guid = GUID::Generate();
    Mesh mesh = MakeTriangleMesh();
    MeshGPUKey key{guid, 0};

    MeshGPUHandle h1 = m_registry.RegisterSubmesh(key, mesh);
    MeshGPUHandle h2 = m_registry.RegisterSubmesh(key, mesh);

    EXPECT_EQ(h1, h2) << "Same key must return the same handle";
    EXPECT_EQ(m_registry.GetEntryCount(), 1u) << "Should not create a second entry";
}

// Different GUIDs produce different handles (no false sharing).
TEST_F(MeshGPURegistryTest, DifferentGUIDs_ProduceDifferentHandles)
{
    GUID guid1 = GUID::Generate();
    GUID guid2 = GUID::Generate();
    Mesh mesh = MakeTriangleMesh();

    MeshGPUHandle h1 = m_registry.RegisterSubmesh({guid1, 0}, mesh);
    MeshGPUHandle h2 = m_registry.RegisterSubmesh({guid2, 0}, mesh);

    EXPECT_NE(h1, h2) << "Different GUIDs must produce different handles";
    EXPECT_EQ(m_registry.GetEntryCount(), 2u);
}

// Same GUID, different submesh indices produce different handles.
TEST_F(MeshGPURegistryTest, DifferentSubmeshIndices_ProduceDifferentHandles)
{
    GUID guid = GUID::Generate();
    Mesh mesh = MakeTriangleMesh();

    MeshGPUHandle h0 = m_registry.RegisterSubmesh({guid, 0}, mesh);
    MeshGPUHandle h1 = m_registry.RegisterSubmesh({guid, 1}, mesh);

    EXPECT_NE(h0, h1);
    EXPECT_EQ(m_registry.GetEntryCount(), 2u);
}

// FindByKey returns the correct entry.
TEST_F(MeshGPURegistryTest, FindByKey_ReturnsCorrectEntry)
{
    GUID guid = GUID::Generate();
    Mesh mesh = MakeTriangleMesh();
    MeshGPUKey key{guid, 0};

    MeshGPUHandle handle = m_registry.RegisterSubmesh(key, mesh);
    const MeshGPUEntry* entry = m_registry.FindByKey(key);

    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry, m_registry.Find(handle)) << "FindByKey and Find(handle) must return same pointer";
}

// FindByKey for unregistered key returns nullptr.
TEST_F(MeshGPURegistryTest, FindByKey_UnregisteredReturnsNull)
{
    GUID guid = GUID::Generate();
    MeshGPUKey key{guid, 0};

    EXPECT_EQ(m_registry.FindByKey(key), nullptr);
    EXPECT_FALSE(m_registry.FindHandle(key).IsValid());
}

// Multiple submeshes registered under the same GUID are all individually findable.
TEST_F(MeshGPURegistryTest, RegisterMultipleSubmeshes_AllFindable)
{
    GUID guid = GUID::Generate();
    Mesh mesh = MakeTriangleMesh();

    std::vector<MeshGPUHandle> handles;
    for (uint32_t i = 0; i < 3; ++i)
    {
        handles.push_back(m_registry.RegisterSubmesh({guid, i}, mesh));
    }
    EXPECT_EQ(m_registry.GetEntryCount(), 3u);

    for (uint32_t i = 0; i < 3; ++i)
    {
        EXPECT_NE(m_registry.FindByKey({guid, i}), nullptr);
    }
}

// A triangle's three 16-bit indices are 6 bytes. The registry pads them to an even
// count and the pool rounds every range up to 4 bytes, so the next mesh's indices
// start on a 4-byte offset; either rule alone keeps it there.
TEST_F(MeshGPURegistryTest, IndexRangesAfterAnOddIndexCountStayFourByteAligned)
{
    GUID guid = GUID::Generate();
    Mesh mesh = MakeTriangleMesh();

    m_registry.RegisterSubmesh({guid, 0}, mesh);
    const MeshGPUEntry* second = m_registry.Find(m_registry.RegisterSubmesh({guid, 1}, mesh));

    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->indexSubAlloc.Offset % 4, 0u);
    EXPECT_EQ(uint64_t{second->firstIndex} * 2, second->indexSubAlloc.Offset);
}

TEST_F(MeshGPURegistryTest, Uint32IndexOverflowCreatesSiblingPool)
{
    constexpr uint32_t kVertexCount = 70000u; // Forces uint32 index buffers.
    constexpr uint32_t kLargeIndexCount = 1050000u; // Just over the initial 4 MiB uint32 pool.

    GUID guid = GUID::Generate();

    Mesh smallUint32Mesh = MakeUint32IndexMesh(kVertexCount, 3u);
    MeshGPUHandle h0 = m_registry.RegisterSubmesh({guid, 0}, smallUint32Mesh);
    ASSERT_TRUE(h0.IsValid());
    const MeshGPUEntry* entry0 = m_registry.Find(h0);
    ASSERT_NE(entry0, nullptr);
    ASSERT_EQ(entry0->indexCount, 3u);

    ASSERT_EQ(m_registry.GetBucketIndexPoolCount(entry0->bucketKey, entry0->indexType), 1u);
    MeshGPUEntryBindings firstBindings{};
    ASSERT_TRUE(m_registry.TryGetDrawableBindings(*entry0, firstBindings));
    ASSERT_TRUE(firstBindings.indexBuffer.IsValid());

    Mesh largeUint32Mesh = MakeUint32IndexMesh(kVertexCount, kLargeIndexCount);
    MeshGPUHandle h1 = m_registry.RegisterSubmesh({guid, 1}, largeUint32Mesh);
    ASSERT_TRUE(h1.IsValid());
    const MeshGPUEntry* entry1 = m_registry.Find(h1);
    ASSERT_NE(entry1, nullptr);
    EXPECT_EQ(entry1->indexCount, kLargeIndexCount);

    EXPECT_GE(m_registry.GetBucketIndexPoolCount(entry1->bucketKey, entry1->indexType), 2u);
    EXPECT_EQ(entry1->indexPoolIndex, 1u);

    MeshGPUEntryBindings largeBindings{};
    ASSERT_TRUE(m_registry.TryGetDrawableBindings(*entry1, largeBindings));
    EXPECT_TRUE(largeBindings.indexBuffer.IsValid());
    EXPECT_NE(firstBindings.indexBuffer, largeBindings.indexBuffer);
}

// Mesh with only position (no normals, no UV) sets correct flags.
// The Vertex struct always includes position, normal, and UV0 fields, so the
// registry unconditionally sets those flags regardless of whether the data is
// meaningful. Verify that a mesh with zeroed normals/UVs still gets all core flags.
TEST_F(MeshGPURegistryTest, ZeroedNormalsUV_StillHasCoreFlags)
{
    GUID guid = GUID::Generate();
    Mesh mesh = MakeTriangleMesh(/*withNormals=*/false, /*withUV=*/false);
    MeshGPUKey key{guid, 0};

    MeshGPUHandle handle = m_registry.RegisterSubmesh(key, mesh);
    const MeshGPUEntry* entry = m_registry.Find(handle);

    ASSERT_NE(entry, nullptr);
    EXPECT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasPosition));
    EXPECT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasNormal));
    EXPECT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasUV0));
}

// Draws address geometry in elements (vertexOffset, firstIndex), so every
// stream suballocation must start on a whole element of its stride. Several
// registrations per pool put later ranges at nonzero offsets.
TEST_F(MeshGPURegistryTest, StreamOffsetsAreWholeElementsOfTheirStride)
{
    constexpr uint32_t kUint32VertexCount = 70000u; // Forces uint32 index buffers.

    std::vector<Mesh> meshes;
    meshes.push_back(MakeTriangleMesh());
    meshes.push_back(MakeTriangleMesh(/*withNormals=*/false, /*withUV=*/false));
    meshes.push_back(MakeTriangleMesh());
    meshes.push_back(MakeTriangleMesh(/*withNormals=*/true, /*withUV=*/true, /*skinned=*/true));
    meshes.push_back(MakeTriangleMesh(/*withNormals=*/true, /*withUV=*/true, /*skinned=*/true));
    meshes.push_back(MakeUint32IndexMesh(kUint32VertexCount, 3u));
    meshes.push_back(MakeUint32IndexMesh(kUint32VertexCount, 5u));

    const GUID guid = GUID::Generate();
    for (uint32_t i = 0; i < meshes.size(); ++i)
    {
        const MeshGPUEntry* entry = m_registry.Find(m_registry.RegisterSubmesh({guid, i}, meshes[i]));
        ASSERT_NE(entry, nullptr) << "submesh " << i;

        const uint64_t coreStride = CoreVertexStride(entry->vertexFlags);
        const uint64_t indexStride = entry->indexType == static_cast<uint32_t>(IndexType::Uint16) ? 2u : 4u;
        EXPECT_EQ(entry->vertexOffset * coreStride, entry->coreSubAlloc.Offset) << "submesh " << i;
        EXPECT_EQ(entry->firstIndex * indexStride, entry->indexSubAlloc.Offset) << "submesh " << i;
    }
}

// Skinned mesh sets the Skinned flags and creates joints/weights VBs.
TEST_F(MeshGPURegistryTest, SkinnedMesh_HasSkinnedFlags)
{
    GUID guid = GUID::Generate();
    Mesh mesh = MakeTriangleMesh(/*withNormals=*/true, /*withUV=*/true, /*skinned=*/true);
    MeshGPUKey key{guid, 0};

    MeshGPUHandle handle = m_registry.RegisterSubmesh(key, mesh);
    const MeshGPUEntry* entry = m_registry.Find(handle);

    ASSERT_NE(entry, nullptr);
    EXPECT_TRUE(IsSkinned(entry->vertexFlags));
    MeshGPUEntryBindings bindings{};
    ASSERT_TRUE(m_registry.TryGetDrawableBindings(*entry, bindings));
    EXPECT_TRUE(bindings.jointsVB.IsValid());
    EXPECT_TRUE(bindings.weightsVB.IsValid());
}

// Optional color/UV1 streams set their flags and create matching VBs.
TEST_F(MeshGPURegistryTest, ColorAndUV1Streams_HaveFlagsAndBindings)
{
    GUID guid = GUID::Generate();
    Mesh mesh = MakeTriangleMesh();
    mesh.Color0 = {
        1.0f, 0.0f, 0.0f, 1.0f,
        0.0f, 1.0f, 0.0f, 1.0f,
        0.0f, 0.0f, 1.0f, 1.0f,
    };
    mesh.TexCoords1 = {
        0.5f, 0.0f,
        0.0f, 1.0f,
        1.0f, 1.0f,
    };
    MeshGPUKey key{guid, 0};

    MeshGPUHandle handle = m_registry.RegisterSubmesh(key, mesh);
    const MeshGPUEntry* entry = m_registry.Find(handle);

    ASSERT_NE(entry, nullptr);
    EXPECT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasColor));
    EXPECT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasUV1));
    MeshGPUEntryBindings bindings{};
    ASSERT_TRUE(m_registry.TryGetDrawableBindings(*entry, bindings));
    EXPECT_TRUE(bindings.colorVB.IsValid());
    EXPECT_TRUE(bindings.uv1VB.IsValid());
}

// A colour stream with a non-finite value uploads without colour, and the registration says so once.
TEST_F(MeshGPURegistryTest, ANonFiniteColorStreamUploadsWithoutColorAndWarnsOnce)
{
    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    auto* sinkPtr = sink.get();
    auto colorWarnings = std::make_shared<std::atomic<int>>(0);
    const std::uint64_t callbackId = sinkPtr->RegisterCallback(
        [colorWarnings](const Logger::LogMessage& message)
        {
            if (message.Message.find("non-finite vertex color stream") != std::string::npos)
                colorWarnings->fetch_add(1);
        });
    Logger::Log::AddSink(std::move(sink));

    Mesh mesh = MakeTriangleMesh();
    mesh.Color0.assign(3 * 4, 1.0f);
    mesh.Color0[6] = std::numeric_limits<float>::infinity();
    const MeshGPUEntry* entry = m_registry.Find(m_registry.RegisterSubmesh({GUID::Generate(), 0}, mesh));
    Logger::Log::Flush();
    sinkPtr->UnregisterCallback(callbackId);

    ASSERT_NE(entry, nullptr);
    EXPECT_FALSE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasColor));
    EXPECT_EQ(colorWarnings->load(), 1);
}

// Meshes with more than four skin influences upload JOINTS_1/WEIGHTS_1 too.
TEST_F(MeshGPURegistryTest, EightWeightSkinning_HasSecondSkinningBindings)
{
    GUID guid = GUID::Generate();
    Mesh mesh = MakeTriangleMesh(/*withNormals=*/true, /*withUV=*/true, /*skinned=*/true);
    mesh.Joints1 = {2, 3, 0, 0,  2, 3, 0, 0,  2, 3, 0, 0};
    mesh.Weights1 = {0.0f, 0.0f, 0.0f, 0.0f,
                     0.25f, 0.25f, 0.0f, 0.0f,
                     0.25f, 0.25f, 0.0f, 0.0f};
    MeshGPUKey key{guid, 0};

    MeshGPUHandle handle = m_registry.RegisterSubmesh(key, mesh);
    const MeshGPUEntry* entry = m_registry.Find(handle);

    ASSERT_NE(entry, nullptr);
    EXPECT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasJoints1));
    EXPECT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasWeights1));
    MeshGPUEntryBindings bindings{};
    ASSERT_TRUE(m_registry.TryGetDrawableBindings(*entry, bindings));
    EXPECT_TRUE(bindings.joints1VB.IsValid());
    EXPECT_TRUE(bindings.weights1VB.IsValid());
}

// --- MeshVertexFlags: the layout rule of a mesh's streams, with no device ---

namespace
{
// Three vertices with zero tangents and no optional stream.
Mesh MakeBareTriangle()
{
    Mesh mesh{};
    mesh.Vertices.resize(3);
    mesh.Indices = {0, 1, 2};
    return mesh;
}
} // namespace

TEST(MeshVertexFlags, AMeshWithNoAdmittedLevelHasNoLayout)
{
    Mesh mesh = MakeBareTriangle();
    mesh.Color0.assign(3 * 4, 0.5f);
    mesh.Indices.clear();
    EXPECT_EQ(MeshVertexFlags(mesh, ResolveMeshLODGeometry(mesh)), VertexAttributeFlags::None);
}

TEST(MeshVertexFlags, AFiniteColorStreamAddsColor)
{
    Mesh mesh = MakeBareTriangle();
    mesh.Color0.assign(3 * 4, 0.5f);
    EXPECT_EQ(MeshVertexFlags(mesh, ResolveMeshLODGeometry(mesh)), VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasColor);
}

TEST(MeshVertexFlags, AColorStreamWithANonFiniteValueAddsNoColor)
{
    Mesh mesh = MakeBareTriangle();
    mesh.Color0.assign(3 * 4, 0.5f);
    mesh.Color0[5] = std::numeric_limits<float>::quiet_NaN();
    EXPECT_EQ(MeshVertexFlags(mesh, ResolveMeshLODGeometry(mesh)), VertexAttributeFlags::StandardMesh);
}

TEST(MeshVertexFlags, ASecondUvStreamAddsUV1)
{
    Mesh mesh = MakeBareTriangle();
    mesh.TexCoords1.assign(3 * 2, 0.25f);
    EXPECT_EQ(MeshVertexFlags(mesh, ResolveMeshLODGeometry(mesh)), VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasUV1);
}

TEST(MeshVertexFlags, AnExtraUvStreamAddsOnlyItsOwnFlag)
{
    Mesh mesh = MakeBareTriangle();
    mesh.ExtraTexCoords.resize(3);
    mesh.ExtraTexCoords[2].assign(3 * 2, 0.25f);
    EXPECT_EQ(MeshVertexFlags(mesh, ResolveMeshLODGeometry(mesh)), VertexAttributeFlags::StandardMesh | VertexAttributeFlags::HasUV4);
}

TEST(MeshVertexFlags, OnlyANonZeroTangentAddsTangent)
{
    Mesh mesh = MakeBareTriangle();
    EXPECT_EQ(MeshVertexFlags(mesh, ResolveMeshLODGeometry(mesh)), VertexAttributeFlags::StandardMesh);
    mesh.Vertices[2].Tangent[1] = 1.0f;
    EXPECT_EQ(MeshVertexFlags(mesh, ResolveMeshLODGeometry(mesh)), VertexAttributeFlags::StandardMeshWithTangent);
}

TEST(MeshVertexFlags, OneSkinSetAddsSkinned)
{
    Mesh mesh = MakeBareTriangle();
    mesh.Skinned = true;
    mesh.Joints0.assign(3 * 4, 1);
    mesh.Weights0.assign(3 * 4, 0.25f);
    EXPECT_EQ(MeshVertexFlags(mesh, ResolveMeshLODGeometry(mesh)), VertexAttributeFlags::SkinnedMesh);
}

TEST(MeshVertexFlags, TwoSkinSetsAddTheSecondJointsAndWeights)
{
    Mesh mesh = MakeBareTriangle();
    mesh.Skinned = true;
    mesh.Joints0.assign(3 * 4, 1);
    mesh.Weights0.assign(3 * 4, 0.125f);
    mesh.Joints1.assign(3 * 4, 2);
    mesh.Weights1.assign(3 * 4, 0.125f);
    EXPECT_EQ(MeshVertexFlags(mesh, ResolveMeshLODGeometry(mesh)), VertexAttributeFlags::StandardMesh | VertexAttributeFlags::Skinned8);
}

TEST_F(MeshGPURegistryTest, UnregisterSubmesh_RemovesRuntimeKey)
{
    GUID guid = GUID::Generate();
    Mesh mesh = MakeTriangleMesh();
    MeshGPUKey key{guid, 0};

    MeshGPUHandle handle = m_registry.RegisterSubmesh(key, mesh);
    ASSERT_TRUE(handle.IsValid());
    EXPECT_EQ(m_registry.GetEntryCount(), 1u);

    EXPECT_TRUE(m_registry.UnregisterSubmesh(key));
    EXPECT_FALSE(m_registry.FindHandle(key).IsValid());
    EXPECT_EQ(m_registry.Find(handle), nullptr);
}

TEST_F(MeshGPURegistryTest, CreateMorphedMesh_AppliesDeltasAndBounds)
{
    Mesh mesh = MakeTriangleMesh();
    MorphTarget target{};
    target.Name = "raise_tip";
    target.VertexIndices = {0u, 2u};
    target.PositionDeltas = {
        0.0f, 2.0f, 0.0f,
        0.0f, 0.0f, 1.0f,
    };
    target.NormalDeltas = {
        0.0f, 1.0f, 0.0f,
        0.0f, 0.0f, 0.0f,
    };
    mesh.MorphTargets.push_back(std::move(target));

    const float weights[] = {0.5f};
    Mesh morphed = CreateMorphedMesh(mesh, weights, 1);

    EXPECT_TRUE(morphed.MorphTargets.empty());
    EXPECT_NEAR(morphed.Vertices[0].Position[1], 2.0f, 1e-5f);
    EXPECT_NEAR(morphed.Vertices[0].Normal[1], 0.4472136f, 1e-5f);
    EXPECT_NEAR(morphed.Vertices[0].Normal[2], 0.8944272f, 1e-5f);
    EXPECT_NEAR(morphed.Vertices[2].Position[2], mesh.Vertices[2].Position[2] + 0.5f, 1e-5f);
    for (int axis = 0; axis < 3; ++axis)
        EXPECT_EQ(morphed.Vertices[1].Position[axis], mesh.Vertices[1].Position[axis]);
    EXPECT_NEAR(morphed.MaxBounds[1], 2.0f, 1e-5f);
}

// Multiple entities referencing the same model share the same GPU entry.
// This simulates the ECS scenario where many entities have the same ModelAsset GUID.
TEST_F(MeshGPURegistryTest, MultipleEntitiesSameModel_ShareGPUResources)
{
    GUID modelGuid = GUID::Generate();
    Mesh mesh = MakeTriangleMesh();
    MeshGPUKey key{modelGuid, 0};

    // First entity registers.
    MeshGPUHandle h1 = m_registry.RegisterSubmesh(key, mesh);
    const MeshGPUEntry* entry1 = m_registry.Find(h1);

    // Second entity registers the same model (different entity, same asset GUID).
    MeshGPUHandle h2 = m_registry.RegisterSubmesh(key, mesh);
    const MeshGPUEntry* entry2 = m_registry.Find(h2);

    // They must be the exact same handle and entry.
    EXPECT_EQ(h1, h2);
    EXPECT_EQ(entry1, entry2);
    MeshGPUEntryBindings b1{};
    MeshGPUEntryBindings b2{};
    ASSERT_TRUE(m_registry.TryGetDrawableBindings(*entry1, b1));
    ASSERT_TRUE(m_registry.TryGetDrawableBindings(*entry2, b2));
    EXPECT_EQ(b1.coreVB, b2.coreVB) << "GPU buffers must be shared";
    EXPECT_EQ(b1.indexBuffer, b2.indexBuffer);
}

// Bounds are computed correctly from mesh min/max.
TEST_F(MeshGPURegistryTest, BoundsComputedCorrectly)
{
    GUID guid = GUID::Generate();
    Mesh mesh = MakeTriangleMesh();
    MeshGPUKey key{guid, 0};

    MeshGPUHandle handle = m_registry.RegisterSubmesh(key, mesh);
    const MeshGPUEntry* entry = m_registry.Find(handle);

    ASSERT_NE(entry, nullptr);
    // Center should be (0, 0, 0) for our test mesh bounds [-1,-1,0] to [1,1,0].
    EXPECT_NEAR(entry->bounds.center.x, 0.0f, 1e-5f);
    EXPECT_NEAR(entry->bounds.center.y, 0.0f, 1e-5f);
    EXPECT_NEAR(entry->bounds.center.z, 0.0f, 1e-5f);
    // Half-extents should be (1, 1, 0) for bounds [-1,-1,0] to [1,1,0].
    EXPECT_NEAR(entry->bounds.halfExtents.x, 1.0f, 1e-5f);
    EXPECT_NEAR(entry->bounds.halfExtents.y, 1.0f, 1e-5f);
    EXPECT_NEAR(entry->bounds.halfExtents.z, 0.0f, 1e-5f);
    // Radius should be sqrt(1+1+0) = sqrt(2) ~= 1.414
    EXPECT_NEAR(entry->bounds.Radius(), std::sqrt(2.0f), 1e-4f);
}

// RenderServices exposes MeshGPURegistry and it initializes correctly.
TEST_F(MeshGPURegistryTest, RenderServicesOwnsRegistry)
{
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(m_device));

    auto& reg = rs.GetMeshGPURegistry();
    EXPECT_EQ(reg.GetEntryCount(), 0u);

    // Register something through the RenderServices-owned registry.
    GUID guid = GUID::Generate();
    Mesh mesh = MakeTriangleMesh();
    MeshGPUHandle h = reg.RegisterSubmesh({guid, 0}, mesh);
    EXPECT_TRUE(h.IsValid());
    EXPECT_EQ(reg.GetEntryCount(), 1u);

    rs.Shutdown();
}

// The content hash (drives the same-key re-upload path) must react to an
// authored-vertex-block edit, or an authored geometry change would re-upload
// stale vertices under the same handle. Verified via the entry's contentHash,
// which RegisterSubmesh recomputes and stores.
TEST_F(MeshGPURegistryTest, ContentHash_ChangesWhenAuthoredVerticesChange)
{
    GUID guid = GUID::Generate();
    MeshGPUKey key{guid, 0};

    Mesh mesh = MakeTriangleMesh();
    const uint64_t baseHash = m_registry.Find(m_registry.RegisterSubmesh(key, mesh))->contentHash;

    // Attach an authored LOD1 block (own vertices + LOD-local indices).
    Mesh authored = mesh;
    authored.ExtraLODVertices.push_back(mesh.Vertices);
    authored.ExtraLODs.push_back({0u, 1u, 2u});
    auto handle = m_registry.RegisterSubmesh(key, authored);
    const uint64_t authoredHash = m_registry.Find(handle)->contentHash;
    EXPECT_NE(authoredHash, baseHash)
        << "attaching an authored vertex block must change the content hash";

    // Editing a vertex inside the authored block must change it again.
    Mesh edited = authored;
    edited.ExtraLODVertices[0][1].Position[0] += 5.0f;
    m_registry.RegisterSubmesh(key, edited);
    EXPECT_NE(m_registry.Find(handle)->contentHash, authoredHash)
        << "editing an authored vertex must change the content hash";
}

// ExtraLODCoverage feeds lodThreshold from C2; a coverage-only edit must move
// the content hash or thresholds would go stale under the same handle.
TEST_F(MeshGPURegistryTest, ContentHash_ChangesWhenAuthoredCoverageChanges)
{
    GUID guid = GUID::Generate();
    MeshGPUKey key{guid, 0};

    Mesh mesh = MakeTriangleMesh();
    mesh.ExtraLODVertices.push_back(mesh.Vertices);
    mesh.ExtraLODs.push_back({0u, 1u, 2u});
    mesh.ExtraLODCoverage = {0.5f};
    auto handle = m_registry.RegisterSubmesh(key, mesh);
    const uint64_t withCoverage = m_registry.Find(handle)->contentHash;

    Mesh changed = mesh;
    changed.ExtraLODCoverage = {0.25f};
    m_registry.RegisterSubmesh(key, changed);
    EXPECT_NE(m_registry.Find(handle)->contentHash, withCoverage)
        << "an authored-coverage-only edit must change the content hash";
}

// Two identical non-authored meshes hash identically (empty authored fields are
// a constant term — the non-authored dedup path is unperturbed by Phase C1).
TEST_F(MeshGPURegistryTest, ContentHash_NonAuthoredMeshesHashIdentically)
{
    GUID guid = GUID::Generate();
    Mesh mesh = MakeTriangleMesh();
    auto h0 = m_registry.RegisterSubmesh({guid, 0}, mesh);
    auto h1 = m_registry.RegisterSubmesh({guid, 1}, mesh);
    EXPECT_EQ(m_registry.Find(h0)->contentHash, m_registry.Find(h1)->contentHash);
}

// Index width keys on the MAX PER-LEVEL vertex count, not the concatenated
// total: a 40k base + 30k authored LOD (70k concatenated, each level < 65535)
// stays u16, while a single 70k block is u32.
TEST_F(MeshGPURegistryTest, AuthoredIndexWidthKeysOnMaxPerLevelVertexCount)
{
    Mesh authored = MakeTriangleMesh();
    authored.Vertices.resize(40000);          // base level: 40k verts (u16-eligible)
    authored.Indices = {0u, 1u, 2u};          // tiny; width keys on vertex count
    authored.ExtraLODVertices.push_back(Vector<Vertex>(30000)); // own 30k verts
    authored.ExtraLODs.push_back({0u, 1u, 2u});                 // LOD-local

    auto ha = m_registry.RegisterSubmesh({GUID::Generate(), 0}, authored);
    const auto* ea = m_registry.Find(ha);
    ASSERT_NE(ea, nullptr);
    EXPECT_EQ(ea->indexType, static_cast<uint32_t>(IndexType::Uint16))
        << "each level's local indices are < 65535, so u16 despite 70k total";
    EXPECT_EQ(ea->lodVertexOffset[0], 0u);
    EXPECT_EQ(ea->lodVertexOffset[1], 40000u)
        << "authored LOD1 sits right after LOD0's 40k-vertex block";

    Mesh control = MakeTriangleMesh();
    control.Vertices.resize(70000);           // single 70k block => u32
    control.Indices = {0u, 1u, 2u};
    auto hc = m_registry.RegisterSubmesh({GUID::Generate(), 0}, control);
    EXPECT_EQ(m_registry.Find(hc)->indexType, static_cast<uint32_t>(IndexType::Uint32));
}

// One depth worker reads the plan stamp while another checks a mesh. A nonempty key
// makes the second worker look in the bucket table even with no device or meshes.
TEST(MeshGPURegistryReaders, ReadingTheContentRevisionBesideADrawLookupNeedsNoTableScope)
{
    MeshGPURegistry registry;
    MeshGPUEntry entry{};
    entry.bucketKey = VertexAttributeFlags::HasPosition;
    const uint64_t revision = registry.GetContentRevision();
    constexpr uint32_t kReads = 16384;
    std::barrier start(2);
    uint32_t unchanged = 0;
    JobSystem::WorkStealingThreadPool pool(1);
    JobSystem::TaskHandle worker = pool.Submit([&]
    {
        start.arrive_and_wait();
        for (uint32_t i = 0; i < kReads; ++i)
            unchanged += registry.GetContentRevision() == revision;
    });
    ASSERT_TRUE(worker.IsValid());

    start.arrive_and_wait();
    uint32_t drawable = 0;
    for (uint32_t i = 0; i < kReads; ++i)
        drawable += registry.IsEntryDrawable(entry);
    worker.Wait();

    EXPECT_EQ(unchanged, kReads);
    EXPECT_EQ(drawable, 0u);
}

// --- Concurrent registration ---
//
// An ECS wave dispatches its systems onto job workers and runs them at once;
// more than one of them registers meshes (MorphTarget, EZTreeExtraction). These
// drive that shape directly: disjoint keys, no shared entry, nothing but the
// registry's own tables in common.

namespace
{
constexpr uint32_t kConcurrentThreads    = 8;
constexpr uint32_t kRegistrationsPerThread = 96;
constexpr uint32_t kUnregisterEvery      = 4; // every 4th key is unregistered again
} // namespace

// N threads x M registrations on disjoint keys. Without mutual exclusion the
// concurrent GenerationalVector::Create resizes, unordered_map rehashes and
// bucket-allocator mutations corrupt the tables (or crash outright); with it,
// every key lands exactly once and every surviving handle stays resolvable.
TEST_F(MeshGPURegistryTest, ConcurrentRegistration_DisjointKeys_KeepsTablesConsistent)
{
    const Mesh mesh = MakeTriangleMesh();

    // GUIDs are minted up front on this thread: the subject under test is the
    // registry's tables, not GUID::Generate's own thread safety.
    std::vector<std::vector<MeshGPUKey>> keys(kConcurrentThreads);
    for (uint32_t t = 0; t < kConcurrentThreads; ++t)
    {
        keys[t].reserve(kRegistrationsPerThread);
        for (uint32_t i = 0; i < kRegistrationsPerThread; ++i)
            keys[t].push_back(MeshGPUKey{GUID::Generate(), 0});
    }

    std::vector<std::vector<MeshGPUHandle>> handles(kConcurrentThreads);
    std::atomic<uint32_t> readyCount{0};
    std::atomic<bool>     start{false};

    std::vector<std::thread> workers;
    workers.reserve(kConcurrentThreads);
    for (uint32_t t = 0; t < kConcurrentThreads; ++t)
    {
        workers.emplace_back([&, t]() {
            handles[t].resize(kRegistrationsPerThread);
            readyCount.fetch_add(1u, std::memory_order_release);
            while (!start.load(std::memory_order_acquire))
                std::this_thread::yield();

            for (uint32_t i = 0; i < kRegistrationsPerThread; ++i)
            {
                handles[t][i] = m_registry.RegisterSubmesh(keys[t][i], mesh);
                if ((i % kUnregisterEvery) == (kUnregisterEvery - 1u))
                    m_registry.UnregisterSubmesh(keys[t][i]);
            }
        });
    }

    while (readyCount.load(std::memory_order_acquire) < kConcurrentThreads)
        std::this_thread::yield();
    start.store(true, std::memory_order_release);
    for (std::thread& worker : workers)
        worker.join();

    // Post-conditions, evaluated on this thread with the workers joined.
    std::unordered_set<uint64_t> distinctHandles;
    uint32_t survivors = 0;
    for (uint32_t t = 0; t < kConcurrentThreads; ++t)
    {
        for (uint32_t i = 0; i < kRegistrationsPerThread; ++i)
        {
            const bool unregistered = (i % kUnregisterEvery) == (kUnregisterEvery - 1u);
            const MeshGPUHandle handle = handles[t][i];
            ASSERT_TRUE(handle.IsValid()) << "thread " << t << " registration " << i;

            if (unregistered)
            {
                EXPECT_FALSE(m_registry.FindHandle(keys[t][i]).IsValid())
                    << "unregistered key still resolves (thread " << t << ", " << i << ")";
                continue;
            }

            ++survivors;
            EXPECT_TRUE(distinctHandles.insert(static_cast<uint64_t>(handle)).second)
                << "two live registrations share one handle (thread " << t << ", " << i << ")";

            const MeshGPUEntry* entry = m_registry.Find(handle);
            ASSERT_NE(entry, nullptr) << "live handle stopped resolving (thread " << t << ", " << i << ")";
            EXPECT_EQ(entry->indexCount, 3u) << "entry content torn (thread " << t << ", " << i << ")";
            EXPECT_EQ(m_registry.FindHandle(keys[t][i]), handle)
                << "dedup map lost a key (thread " << t << ", " << i << ")";
        }
    }

    EXPECT_EQ(m_registry.GetEntryCount(), survivors)
        << "live entry count disagrees with the registrations that were not unregistered";
    EXPECT_EQ(m_registry.GetRegisteredModelCount(), survivors)
        << "per-asset index disagrees with the surviving registrations";
}

// The wave-side shape: one system registering while another reads. The reader
// holds a TableScope, which is what makes its lookups and the entries they hand
// back safe against the registrar's table resizes.
TEST_F(MeshGPURegistryTest, ScopedLookupsAreConsistentBesideConcurrentRegistration)
{
    const Mesh mesh = MakeTriangleMesh();

    // Pre-registered keys the reader walks; the registrar only ever touches its
    // own disjoint keys, so any inconsistency the reader sees is a table race.
    std::vector<MeshGPUKey>    readerKeys;
    std::vector<MeshGPUHandle> readerHandles;
    for (uint32_t i = 0; i < 32u; ++i)
    {
        const MeshGPUKey key{GUID::Generate(), 0};
        readerKeys.push_back(key);
        readerHandles.push_back(m_registry.RegisterSubmesh(key, mesh));
    }

    std::vector<MeshGPUKey> registrarKeys;
    for (uint32_t i = 0; i < kRegistrationsPerThread; ++i)
        registrarKeys.push_back(MeshGPUKey{GUID::Generate(), 0});

    std::atomic<bool>     start{false};
    std::atomic<uint32_t> mismatches{0};
    std::atomic<uint32_t> lookups{0};

    std::thread registrar([&]() {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();
        for (const MeshGPUKey& key : registrarKeys)
            m_registry.RegisterSubmesh(key, mesh);
    });

    std::thread reader([&]() {
        while (!start.load(std::memory_order_acquire))
            std::this_thread::yield();
        for (uint32_t pass = 0; pass < 64u; ++pass)
        {
            MeshGPURegistry::TableScope scope(m_registry);
            for (size_t i = 0; i < readerKeys.size(); ++i)
            {
                const MeshGPUHandle handle = m_registry.FindHandle(readerKeys[i]);
                const MeshGPUEntry* entry  = m_registry.Find(handle);
                lookups.fetch_add(1u, std::memory_order_relaxed);
                if (handle != readerHandles[i] || !entry || entry->indexCount != 3u)
                    mismatches.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    });

    start.store(true, std::memory_order_release);
    registrar.join();
    reader.join();

    EXPECT_EQ(mismatches.load(), 0u) << "a scoped reader observed a table mid-mutation";
    EXPECT_EQ(lookups.load(), 64u * readerKeys.size()) << "the reader did not run its passes";
    EXPECT_EQ(m_registry.GetEntryCount(), readerKeys.size() + registrarKeys.size());
}

// GetPoolStats is the only witness to pool fragmentation, which converts into
// GPU memory growth and extra pool groups: a failed allocation does not fail the
// upload, it appends a sibling pool. The editor reads it over IPC
// (renderServices.meshPools), so the shape it reports is a contract.
TEST_F(MeshGPURegistryTest, PoolStatsReportOneEntryPerLivePoolWithItsOccupancy)
{
    EXPECT_TRUE(m_registry.GetPoolStats().empty()) << "no pools exist before the first upload";

    GUID guid = GUID::Generate();
    Mesh mesh = MakeTriangleMesh();
    MeshGPUHandle handle = m_registry.RegisterSubmesh({guid, 0}, mesh);
    ASSERT_TRUE(handle.IsValid());
    const MeshGPUEntry* entry = m_registry.Find(handle);
    ASSERT_NE(entry, nullptr);

    const std::vector<MeshGPUPoolStats> stats = m_registry.GetPoolStats();
    ASSERT_FALSE(stats.empty());

    // A core stream and an index stream at minimum, both in this mesh's bucket.
    const auto findStream = [&stats](const char* stream) -> const MeshGPUPoolStats*
    {
        for (const MeshGPUPoolStats& s : stats)
        {
            if (std::strcmp(s.Stream, stream) == 0)
                return &s;
        }
        return nullptr;
    };

    const MeshGPUPoolStats* core = findStream("Core");
    ASSERT_NE(core, nullptr) << "every registered mesh occupies a core pool";
    EXPECT_EQ(core->BucketKey, entry->bucketKey);
    EXPECT_EQ(core->PoolIndex, 0u);
    EXPECT_GT(core->Allocator.CapacityUnits, 0u);
    EXPECT_GT(core->Allocator.UsedUnits, 0u);
    EXPECT_LE(core->Allocator.UsedUnits, core->Allocator.CapacityUnits);
    EXPECT_GE(core->Allocator.PeakUnits, core->Allocator.UsedUnits);
    EXPECT_LE(core->Allocator.LargestFreeUnits, core->Allocator.CapacityUnits);

    ASSERT_NE(findStream("IB16"), nullptr) << "a 3-index triangle uses the 16-bit index pool";

    // One entry per live pool buffer, so every reported stream is one this
    // bucket actually created — never a placeholder row for an empty stream.
    for (const MeshGPUPoolStats& s : stats)
    {
        EXPECT_EQ(s.BucketKey, entry->bucketKey);
        EXPECT_GT(s.Allocator.CapacityUnits, 0u) << "stream " << s.Stream;
    }
}

// The residency log latches on the first pool of a session and stays quiet
// while later pools match it — so a device rebuild, which frees every pool that
// set the latch, must clear it. Otherwise the rebuilt device's pools land
// silently and the header's claim that any later statement about mesh-pool
// residency rests on this observation is false on exactly the path that
// re-decides residency.
TEST_F(MeshGPURegistryTest, PoolResidencyIsLoggedAgainAfterADeviceRebuild)
{
    Logger::Log::Initialize({});
    auto sink = std::make_unique<Logger::CallbackSink>();
    auto* sinkPtr = sink.get();
    auto residencyLines = std::make_shared<std::atomic<int>>(0);
    const std::uint64_t callbackId = sinkPtr->RegisterCallback(
        [residencyLines](const Logger::LogMessage& msg)
        {
            if (msg.Message.find("MeshGPURegistry pool") != std::string::npos)
                residencyLines->fetch_add(1);
        });
    Logger::Log::AddSink(std::move(sink));

    ASSERT_TRUE(m_registry.RegisterSubmesh({GUID::Generate(), 0}, MakeTriangleMesh()).IsValid());
    Logger::Log::Flush();
    const int afterFirstUpload = residencyLines->load();
    EXPECT_GT(afterFirstUpload, 0) << "the first pool of the session must report where it landed";

    // No source lookup: every entry tombstones, which is fine — what matters is
    // that the pools (and the latch they set) are gone.
    m_registry.ReprovisionAfterDeviceRebuild([](const MeshGPUKey&) -> MeshGPUCpuSource { return {}; });

    ASSERT_TRUE(m_registry.RegisterSubmesh({GUID::Generate(), 0}, MakeTriangleMesh()).IsValid());
    Logger::Log::Flush();
    EXPECT_GT(residencyLines->load(), afterFirstUpload)
        << "post-rebuild pools were created but logged nothing: the first-pool latch survived the "
           "rebuild, so where the rebuilt device's mesh pools landed is unobservable";

    sinkPtr->UnregisterCallback(callbackId);
}

// A cache keyed on the content revision can be filled in a source lookup, while the rebuild
// has not yet re-uploaded or tombstoned the entries. The revision must move after the last
// entry, so that the cache is filled again.
TEST_F(MeshGPURegistryTest, ADeviceRebuildMovesTheContentRevisionAfterItsLastEntry)
{
    const Mesh mesh = MakeTriangleMesh();
    ASSERT_TRUE(m_registry.RegisterSubmesh({GUID::Generate(), 0}, mesh).IsValid());

    uint64_t revisionInLookup = 0;
    m_registry.ReprovisionAfterDeviceRebuild(
        [&](const MeshGPUKey&) -> MeshGPUCpuSource
        {
            revisionInLookup = m_registry.GetContentRevision();
            return {&mesh, MeshGPUSourceOrigin::Asset};
        });

    ASSERT_NE(revisionInLookup, 0u) << "the rebuild never looked up a source";
    EXPECT_NE(m_registry.GetContentRevision(), revisionInLookup)
        << "the entry was re-uploaded after the lookup, but the revision says nothing changed";
}

// A tombstone changes an entry whose stamp is cleared already, so no residency change marks it.
// The content revision must move for it before the next source lookup.
TEST_F(MeshGPURegistryTest, ADeviceRebuildMovesTheContentRevisionForEachEntryItTombstones)
{
    const GUID guid = GUID::Generate();
    ASSERT_TRUE(m_registry.RegisterSubmesh({guid, 0}, MakeTriangleMesh()).IsValid());
    ASSERT_TRUE(m_registry.RegisterSubmesh({guid, 1}, MakeTriangleMesh(true, false)).IsValid());

    std::vector<uint64_t> revisionInLookup;
    m_registry.ReprovisionAfterDeviceRebuild(
        [&](const MeshGPUKey&) -> MeshGPUCpuSource
        {
            revisionInLookup.push_back(m_registry.GetContentRevision());
            return {};
        });

    ASSERT_EQ(revisionInLookup.size(), 2u) << "control: the rebuild looked up both entries";
    EXPECT_NE(revisionInLookup[1], revisionInLookup[0])
        << "the first entry was tombstoned between the lookups, but the revision says nothing changed";
}

// The draw builder keeps its batch keys while the row revision holds, so the revision moves for each mesh that comes,
// goes or becomes empty, and not for new vertices under the same key.
TEST_F(MeshGPURegistryTest, TheMeshRowRevisionMovesWithRowsAndNotWithVertices)
{
    const MeshGPUKey key{GUID::Generate(), 0};
    Mesh mesh = MakeTriangleMesh();
    uint64_t last = m_registry.GetMeshRowRevision();
    const auto moved = [&]
    {
        const uint64_t before = last;
        last = m_registry.GetMeshRowRevision();
        return last != before;
    };

    const uint64_t contentAtStart = m_registry.GetContentRevision();
    const MeshGPUHandle handle = m_registry.RegisterSubmesh(key, mesh);
    EXPECT_FALSE(moved()) << "a new mesh";
    EXPECT_NE(m_registry.GetContentRevision(), contentAtStart) << "a reader of the whole table sees the new mesh";

    const uint64_t contentBefore = m_registry.GetContentRevision();
    mesh.Vertices[0].Position[0] += 1.0f;
    ASSERT_EQ(m_registry.RegisterSubmesh(key, mesh), handle);
    EXPECT_FALSE(moved()) << "new vertices";
    EXPECT_NE(m_registry.GetContentRevision(), contentBefore) << "readers of the vertices still see the change";

    ASSERT_EQ(m_registry.RegisterSubmesh(key, Mesh{}), handle);
    EXPECT_TRUE(moved()) << "a mesh that became empty";
    ASSERT_EQ(m_registry.RegisterSubmesh(key, mesh), handle);
    EXPECT_TRUE(moved()) << "an empty mesh that became drawable";
    ASSERT_TRUE(m_registry.UnregisterSubmesh(key));
    EXPECT_TRUE(moved()) << "a mesh that went";
}

// --- Uploaded bytes ---
//
// The bytes an upload writes to each pool stream, read back through the mapped
// pool and compared with the layout this file builds from the Mesh.

namespace
{
using StreamBytes = std::vector<uint8_t>;

template <class T>
void AppendBytes(StreamBytes& out, const T* values, size_t count)
{
    const auto* bytes = reinterpret_cast<const uint8_t*>(values);
    out.insert(out.end(), bytes, bytes + count * sizeof(T));
}

template <class T>
StreamBytes BytesOf(const Vector<T>& values)
{
    StreamBytes out;
    AppendBytes(out, values.data(), values.size());
    return out;
}

// LOD0's vertices, then the vertices of each level that carries its own block.
std::vector<const Vector<Vertex>*> UploadedVertexBlocks(const Mesh& mesh)
{
    std::vector<const Vector<Vertex>*> blocks{&mesh.Vertices};
    for (const Vector<Vertex>& block : mesh.ExtraLODVertices)
        if (!block.empty())
            blocks.push_back(&block);
    return blocks;
}

// Position, normal and UV0 per vertex: 32 bytes.
StreamBytes ExpectedCoreBytes(const Mesh& mesh)
{
    StreamBytes out;
    for (const Vector<Vertex>* block : UploadedVertexBlocks(mesh))
        for (const Vertex& v : *block)
        {
            AppendBytes(out, v.Position, 3);
            AppendBytes(out, v.Normal, 3);
            AppendBytes(out, v.TexCoords, 2);
        }
    return out;
}

// Four floats per vertex, when a LOD0 vertex has a non-zero tangent direction.
StreamBytes ExpectedTangentBytes(const Mesh& mesh)
{
    const bool hasTangent = std::any_of(mesh.Vertices.begin(), mesh.Vertices.end(), [](const Vertex& v)
                                        { return v.Tangent[0] != 0.0f || v.Tangent[1] != 0.0f || v.Tangent[2] != 0.0f; });
    StreamBytes out;
    if (!hasTangent)
        return out;
    for (const Vector<Vertex>* block : UploadedVertexBlocks(mesh))
        for (const Vertex& v : *block)
            AppendBytes(out, v.Tangent, 4);
    return out;
}

// LOD0's RGBA, then the RGBA of each level that carries its own block.
StreamBytes ExpectedColourBytes(const Mesh& mesh)
{
    StreamBytes out = BytesOf(mesh.Color0);
    for (size_t k = 0; k < mesh.ExtraLODColor0.size(); ++k)
        if (!mesh.ExtraLODVertices[k].empty())
            AppendBytes(out, mesh.ExtraLODColor0[k].data(), mesh.ExtraLODColor0[k].size());
    return out;
}

// Every level's indices in order: 16-bit when no level has more than 65535
// vertices, padded with one zero to an even count; else 32-bit.
StreamBytes ExpectedIndexBytes(const Mesh& mesh)
{
    size_t maxLevelVertices = mesh.Vertices.size();
    for (const Vector<Vertex>& block : mesh.ExtraLODVertices)
        maxLevelVertices = std::max(maxLevelVertices, block.size());
    std::vector<uint32_t> indices;
    for (uint32_t k = 0; k < mesh.LODCount(); ++k)
        indices.insert(indices.end(), mesh.LODIndices(k).begin(), mesh.LODIndices(k).end());

    StreamBytes out;
    if (maxLevelVertices > 65535u)
    {
        AppendBytes(out, indices.data(), indices.size());
        return out;
    }
    std::vector<uint16_t> narrow(indices.begin(), indices.end());
    if (narrow.size() % 2u != 0u)
        narrow.push_back(0u);
    AppendBytes(out, narrow.data(), narrow.size());
    return out;
}

// Compares the bytes at the stream's sub-allocation with `expected`. An empty
// `expected` means the mesh uploads no such stream.
void ExpectStreamBytes(IDevice& device, const char* stream, BufferHandle buffer,
                       const Memory::RangeAllocator::Allocation& alloc, const StreamBytes& expected)
{
    if (expected.empty())
    {
        EXPECT_FALSE(buffer.IsValid()) << stream << ": the mesh uploads no such stream";
        return;
    }
    ASSERT_TRUE(buffer.IsValid()) << stream;
    ASSERT_GE(alloc.Size, expected.size()) << stream;
    const auto* mapped = static_cast<const uint8_t*>(device.MapBuffer(buffer));
    ASSERT_NE(mapped, nullptr) << stream;
    const StreamBytes actual(mapped + alloc.Offset, mapped + alloc.Offset + expected.size());
    device.UnmapBuffer(buffer);
    const size_t firstDifference = static_cast<size_t>(
        std::mismatch(actual.begin(), actual.end(), expected.begin()).first - actual.begin());
    EXPECT_EQ(firstDifference, expected.size())
        << stream << " differs first at byte " << firstDifference << " of " << expected.size();
}

void SetTangents(Mesh& mesh, float handedness)
{
    for (size_t vertexIndex = 0; vertexIndex < mesh.Vertices.size(); ++vertexIndex)
    {
        Vertex& vertex = mesh.Vertices[vertexIndex];
        vertex.Tangent[0] = 1.0f;
        vertex.Tangent[1] = 0.25f * static_cast<float>(vertexIndex);
        vertex.Tangent[2] = -0.5f;
        vertex.Tangent[3] = handedness;
    }
}

// A copy of `base` scaled by `scale`, with its own normals, UVs and tangents.
Vector<Vertex> ScaledVertexBlock(const Vector<Vertex>& base, float scale)
{
    Vector<Vertex> block = base;
    for (size_t vertexIndex = 0; vertexIndex < block.size(); ++vertexIndex)
    {
        Vertex& vertex = block[vertexIndex];
        for (float& coordinate : vertex.Position)
            coordinate *= scale;
        vertex.Normal[1] = 0.5f + 0.1f * static_cast<float>(vertexIndex);
        vertex.TexCoords[0] = 0.75f - 0.2f * static_cast<float>(vertexIndex);
        vertex.Tangent[3] = -vertex.Tangent[3];
    }
    return block;
}
} // namespace

// Every stream an upload writes holds the mesh's bytes in the layout the draw reads:
// core vertices, tangents, chain colours, 16-bit indices with their pad, 32-bit
// indices over several levels, and the streams copied as they are (UV1, UV2, skinning).
TEST_F(MeshGPURegistryTest, UploadedStreamBytesMatchTheMeshLayout)
{
    struct UploadCase
    {
        const char* Name;
        Mesh SourceMesh;
    };
    std::vector<UploadCase> cases;

    cases.push_back({"16-bit odd index count, no tangents", MakeTriangleMesh()});

    Mesh streams = MakeTriangleMesh();
    SetTangents(streams, 1.0f);
    streams.Color0 = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.5f, 0.0f, 0.0f, 1.0f, 0.25f};
    streams.TexCoords1 = {0.5f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f};
    streams.ExtraTexCoords = {{0.1f, 0.2f, 0.3f, 0.4f, 0.5f, 0.6f}};
    cases.push_back({"tangents, colour, UV1 and UV2", streams});
    streams.ExtraTexCoords.resize(3u, streams.TexCoords1);
    cases.push_back({"tangents, color and UV1 through UV4", streams});

    Mesh indexOnlyChain = MakeTriangleMesh();
    SetTangents(indexOnlyChain, -1.0f);
    indexOnlyChain.Indices = {0u, 1u, 2u, 2u, 1u, 0u};
    indexOnlyChain.ExtraLODs = {{0u, 1u, 2u}, {2u, 0u, 1u}};
    cases.push_back({"16-bit index-only LOD chain", indexOnlyChain});

    Mesh ownChain = MakeTriangleMesh();
    SetTangents(ownChain, 1.0f);
    ownChain.Color0 = {1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f};
    ownChain.ExtraLODVertices = {ScaledVertexBlock(ownChain.Vertices, 0.5f), {}, ScaledVertexBlock(ownChain.Vertices, 0.25f)};
    ownChain.ExtraLODs = {{2u, 1u, 0u}, {0u, 1u, 2u}, {1u, 2u, 0u}};
    ownChain.ExtraLODColor0 = {{0.5f, 0.5f, 0.5f, 1.0f, 0.25f, 0.5f, 0.75f, 1.0f, 0.0f, 0.1f, 0.2f, 0.3f},
                               {},
                               {0.9f, 0.8f, 0.7f, 0.6f, 0.5f, 0.4f, 0.3f, 0.2f, 0.1f, 0.0f, 0.1f, 0.2f}};
    cases.push_back({"own-vertex chain with colours", ownChain});

    Mesh wide = MakeUint32IndexMesh(70000u, 9u);
    wide.Indices[4] = 69999u;
    wide.ExtraLODs = {{69999u, 1u, 2u}};
    cases.push_back({"32-bit indices over two levels", wide});

    Mesh skinned = MakeTriangleMesh(true, true, true);
    SetTangents(skinned, 1.0f);
    // 88 bytes per vertex. Adding the second set of influences instead of color takes 96.
    skinned.Color0.resize(12u, 1.0f);
    cases.push_back({"skinned, four weights and color", skinned});
    skinned.Color0.clear();
    skinned.Joints1 = {2, 0, 0, 0, 3, 0, 0, 0, 3, 1, 0, 0};
    skinned.Weights1 = {0.0f, 0.0f, 0.0f, 0.0f, 0.1f, 0.0f, 0.0f, 0.0f, 0.2f, 0.3f, 0.0f, 0.0f};
    cases.push_back({"skinned, eight weights", skinned});

    for (const UploadCase& uploadCase : cases)
    {
        SCOPED_TRACE(uploadCase.Name);
        const Mesh& mesh = uploadCase.SourceMesh;
        const MeshGPUEntry* entry = m_registry.Find(m_registry.RegisterSubmesh({GUID::Generate(), 0}, mesh));
        ASSERT_NE(entry, nullptr);
        ASSERT_EQ(entry->lodCount, mesh.LODCount()) << "every level must be admitted";
        MeshGPUEntryBindings bindings{};
        ASSERT_TRUE(m_registry.TryGetDrawableBindings(*entry, bindings));

        ExpectStreamBytes(*m_device, "core", bindings.coreVB, entry->coreSubAlloc, ExpectedCoreBytes(mesh));
        ExpectStreamBytes(*m_device, "index", bindings.indexBuffer, entry->indexSubAlloc, ExpectedIndexBytes(mesh));
        ExpectStreamBytes(*m_device, "tangent", bindings.tangentVB, entry->tangentSubAlloc, ExpectedTangentBytes(mesh));
        ExpectStreamBytes(*m_device, "colour", bindings.colorVB, entry->colorSubAlloc, ExpectedColourBytes(mesh));
        ExpectStreamBytes(*m_device, "uv1", bindings.uv1VB, entry->uv1SubAlloc, BytesOf(mesh.TexCoords1));
        ExpectStreamBytes(*m_device, "uv2", bindings.extraUvVB[0], entry->extraUvSubAlloc[0],
                          mesh.ExtraTexCoords.empty() ? StreamBytes{} : BytesOf(mesh.ExtraTexCoords[0]));
        ExpectStreamBytes(*m_device, "joints", bindings.jointsVB, entry->jointsSubAlloc, BytesOf(mesh.Joints0));
        ExpectStreamBytes(*m_device, "weights", bindings.weightsVB, entry->weightsSubAlloc, BytesOf(mesh.Weights0));
        ExpectStreamBytes(*m_device, "joints1", bindings.joints1VB, entry->joints1SubAlloc, BytesOf(mesh.Joints1));
        ExpectStreamBytes(*m_device, "weights1", bindings.weights1VB, entry->weights1SubAlloc, BytesOf(mesh.Weights1));
    }

    // All the layouts above fit in their initial pools, including the eight-weight and UV2 streams.
    for (const MeshGPUPoolStats& pool : m_registry.GetPoolStats())
    {
        const std::string_view stream = pool.Stream;
        ASSERT_EQ(pool.PoolIndex, 0u) << stream;
        if (stream == "IB16" || stream == "IB32")
        {
            EXPECT_EQ(pool.Allocator.CapacityUnits, 4ull << 20) << stream;
            continue;
        }
        const bool fourFloats =
            stream == "Tangent" || stream == "Color" || stream == "Weights" || stream == "Weights1";
        const uint64_t stride = stream == "Core" ? 32u : (fourFloats ? 16u : 8u);
        // The eight-weight mesh and the static mesh with UV1 through UV4 each use 96 bytes per vertex.
        const bool wideLayout = HasFlag(pool.BucketKey, VertexAttributeFlags::HasJoints1) ||
                                HasFlag(pool.BucketKey, VertexAttributeFlags::HasUV4);
        const uint32_t vertices = wideLayout ? 262'144u : 524'288u;
        EXPECT_EQ(pool.Allocator.CapacityUnits, vertices * stride) << stream;
    }
}

namespace
{
// A copy of `source` with vertex 0 moved, as a blend shape moves it.
Mesh MovedCopy(const Mesh& source)
{
    Mesh copy = source;
    copy.Vertices[0].Position[1] += 2.0f;
    copy.MaxBounds[1] += 2.0f;
    return copy;
}

uint64_t UsedIndexBytes(const MeshGPURegistry& registry)
{
    uint64_t bytes = 0;
    for (const MeshGPUPoolStats& pool : registry.GetPoolStats())
        if (std::string_view(pool.Stream).starts_with("IB"))
            bytes += pool.Allocator.UsedUnits;
    return bytes;
}
} // namespace

// The index range that a morphed copy shares outlives its source, holds the source's levels while the copy moves and until
// it leaves, and is then freed once.
TEST_F(MeshGPURegistryTest, AMorphedCopyKeepsTheSharedIndexRangeUntilItLeaves)
{
    Mesh source = MakeTriangleMesh(true, true, true);
    source.Indices = {0u, 1u, 2u, 2u, 1u, 0u};
    source.ExtraLODs = {{1u, 2u, 0u}};
    const MeshGPUKey sourceKey{GUID::Generate(), 0};
    const MeshGPUKey copyKey{GUID::Generate(), 0};
    const MeshGPUHandle sourceHandle = m_registry.RegisterSubmesh(sourceKey, source);
    const uint64_t indexBytes = UsedIndexBytes(m_registry);
    ASSERT_TRUE(m_registry.RegisterMorphedSubmesh(copyKey, MovedCopy(source), sourceHandle,
                                                  ComputeMeshContentHash(source)).IsValid());
    const Mesh movedAgain = MovedCopy(MovedCopy(source));
    const MeshGPUHandle copyHandle = m_registry.RegisterMorphedSubmesh(copyKey, movedAgain, sourceHandle,
                                                                       ComputeMeshContentHash(source));
    EXPECT_EQ(UsedIndexBytes(m_registry), indexBytes);

    constexpr uint64_t kPastRetirement = 100u;
    ASSERT_TRUE(m_registry.UnregisterSubmesh(sourceKey));
    m_registry.BeginFrame(kPastRetirement);
    Mesh other = MakeTriangleMesh(true, true, true);
    other.Indices = {2u, 2u, 2u, 2u, 2u, 2u};
    other.ExtraLODs = {{2u, 2u, 2u}};
    const MeshGPUKey otherKey{GUID::Generate(), 0};
    ASSERT_TRUE(m_registry.RegisterSubmesh(otherKey, other).IsValid());

    const MeshGPUEntry* copy = m_registry.Find(copyHandle);
    ASSERT_NE(copy, nullptr);
    ASSERT_EQ(copy->lodCount, 2u);
    MeshGPUEntryBindings bindings{};
    ASSERT_TRUE(m_registry.TryGetDrawableBindings(*copy, bindings));
    ExpectStreamBytes(*m_device, "index", bindings.indexBuffer, copy->indexSubAlloc, ExpectedIndexBytes(source));
    ExpectStreamBytes(*m_device, "core", bindings.coreVB, copy->coreSubAlloc, ExpectedCoreBytes(movedAgain));

    ASSERT_TRUE(m_registry.UnregisterSubmesh(copyKey));
    ASSERT_TRUE(m_registry.UnregisterSubmesh(otherKey));
    m_registry.BeginFrame(2u * kPastRetirement);
    EXPECT_EQ(UsedIndexBytes(m_registry), 0u);
}

// A model can reload between its GPU upload and a weight change. A copy of the new mesh then uploads its own indices: the
// entry of the source holds the old ones.
TEST_F(MeshGPURegistryTest, AMorphedCopyOfOtherContentUploadsItsOwnIndices)
{
    const Mesh uploaded = MakeTriangleMesh(true, true, true);
    Mesh reloaded = uploaded;
    reloaded.Indices = {2u, 1u, 0u};
    const MeshGPUHandle sourceHandle = m_registry.RegisterSubmesh({GUID::Generate(), 0}, uploaded);
    const MeshGPUHandle copyHandle = m_registry.RegisterMorphedSubmesh({GUID::Generate(), 0}, MovedCopy(reloaded),
                                                                       sourceHandle, ComputeMeshContentHash(reloaded));
    const MeshGPUEntry* copy = m_registry.Find(copyHandle);
    ASSERT_NE(copy, nullptr);
    MeshGPUEntryBindings bindings{};
    ASSERT_TRUE(m_registry.TryGetDrawableBindings(*copy, bindings));
    ExpectStreamBytes(*m_device, "index", bindings.indexBuffer, copy->indexSubAlloc, ExpectedIndexBytes(reloaded));
}

// The upload draws LOD0 only of a mesh with blend shapes and authored levels of other vertices. Its copy has no blend
// shapes, so it draws the levels too and needs their indices.
TEST_F(MeshGPURegistryTest, AMorphedCopyThatDrawsMoreLevelsUploadsItsOwnIndices)
{
    Mesh source = MakeTriangleMesh();
    source.ExtraLODs = {{1u, 2u, 0u}};
    source.ExtraLODVertices = {source.Vertices};
    Mesh copyMesh = MovedCopy(source);
    MorphTarget target;
    target.VertexIndices = {0u};
    target.PositionDeltas = {0.0f, 2.0f, 0.0f};
    source.MorphTargets = {target};

    const MeshGPUHandle sourceHandle = m_registry.RegisterSubmesh({GUID::Generate(), 0}, source);
    ASSERT_EQ(m_registry.Find(sourceHandle)->lodCount, 1u);
    const MeshGPUHandle copyHandle = m_registry.RegisterMorphedSubmesh({GUID::Generate(), 0}, copyMesh, sourceHandle,
                                                                       ComputeMeshContentHash(source));
    const MeshGPUEntry* copy = m_registry.Find(copyHandle);
    ASSERT_NE(copy, nullptr);
    ASSERT_EQ(copy->lodCount, 2u);
    MeshGPUEntryBindings bindings{};
    ASSERT_TRUE(m_registry.TryGetDrawableBindings(*copy, bindings));
    ExpectStreamBytes(*m_device, "index", bindings.indexBuffer, copy->indexSubAlloc, ExpectedIndexBytes(copyMesh));
}

// A device rebuild uploads each source again into a range of its own, and no count of the old device's ranges holds it.
TEST_F(MeshGPURegistryTest, ADeviceRebuildForgetsTheSharedIndexRanges)
{
    const Mesh source = MakeTriangleMesh(true, true, true);
    const MeshGPUKey sourceKey{GUID::Generate(), 0};
    const MeshGPUKey copyKey{GUID::Generate(), 0};
    const MeshGPUHandle sourceHandle = m_registry.RegisterSubmesh(sourceKey, source);
    ASSERT_TRUE(m_registry.RegisterMorphedSubmesh(copyKey, MovedCopy(source), sourceHandle,
                                                  ComputeMeshContentHash(source)).IsValid());

    m_registry.ReprovisionAfterDeviceRebuild(
        [&](const MeshGPUKey& key) -> MeshGPUCpuSource
        { return key == sourceKey ? MeshGPUCpuSource{&source, MeshGPUSourceOrigin::Asset} : MeshGPUCpuSource{}; });
    ASSERT_GT(UsedIndexBytes(m_registry), 0u);

    ASSERT_TRUE(m_registry.UnregisterSubmesh(copyKey));
    ASSERT_TRUE(m_registry.UnregisterSubmesh(sourceKey));
    m_registry.BeginFrame(100u);
    EXPECT_EQ(UsedIndexBytes(m_registry), 0u);
}

TEST_F(MeshGPURegistryTest, TwoLargeWideMeshesStillShareTheFirstVertexGroup)
{
    // Each uses just over half of the smaller group. Core, tangent, color and
    // four UV streams beyond UV0 total 96 bytes per vertex.
    constexpr uint32_t kVertices = 131'073;
    Mesh mesh = MakeUint32IndexMesh(kVertices, 3u);
    mesh.Indices.back() = kVertices - 1u;
    SetTangents(mesh, 1.0f);
    mesh.Color0.resize(kVertices * 4u, 1.0f);
    mesh.TexCoords1.resize(kVertices * 2u, 0.5f);
    mesh.ExtraTexCoords.assign(3u, mesh.TexCoords1);

    const GUID guid = GUID::Generate();
    const MeshGPUEntry* first = m_registry.Find(m_registry.RegisterSubmesh({guid, 0}, mesh));
    ASSERT_NE(first, nullptr);
    ASSERT_EQ(first->extraUvSubAlloc[2].Size, kVertices * 8u);
    const MeshGPUEntry* next = m_registry.Find(m_registry.RegisterSubmesh({guid, 1}, mesh));
    ASSERT_NE(next, nullptr);
    EXPECT_EQ(next->corePoolIndex, 0u);
    EXPECT_EQ(next->vertexOffset, kVertices);
    EXPECT_EQ(next->extraUvSubAlloc[2].Offset, kVertices * 8u);
}

TEST_F(MeshGPURegistryTest, AFullVertexGroupGrowsAndReusesAllStreamsTogether)
{
    const GUID guid = GUID::Generate();
    // One more vertex than the initial capacity. Both streams must fit this request exactly.
    constexpr uint32_t kVertices = 524'289;
    {
        Mesh full = MakeUint32IndexMesh(kVertices, 3u);
        full.Indices[2] = kVertices - 1u;
        full.TexCoords1.resize(kVertices * 2u);
        full.TexCoords1.back() = 0.75f;
        const MeshGPUEntry* entry = m_registry.Find(m_registry.RegisterSubmesh({guid, 0}, full));
        ASSERT_NE(entry, nullptr);
        ASSERT_EQ(entry->coreSubAlloc.Size, kVertices * 32u);
        ASSERT_EQ(entry->uv1SubAlloc.Size, kVertices * 8u);
        MeshGPUEntryBindings bindings{};
        ASSERT_TRUE(m_registry.TryGetDrawableBindings(*entry, bindings));
        ExpectStreamBytes(*m_device, "UV1", bindings.uv1VB, entry->uv1SubAlloc, BytesOf(full.TexCoords1));
    }

    Mesh triangle = MakeTriangleMesh();
    triangle.TexCoords1.resize(6u);
    auto expectTriangle = [&](uint32_t id, uint32_t pool, uint32_t offset)
    {
        const MeshGPUEntry* entry = m_registry.Find(m_registry.RegisterSubmesh({guid, id}, triangle));
        ASSERT_NE(entry, nullptr);
        EXPECT_EQ(entry->corePoolIndex, pool);
        EXPECT_EQ(entry->uv1PoolIndex, pool);
        EXPECT_EQ(entry->vertexOffset, offset);
        EXPECT_EQ(entry->coreSubAlloc.Offset, offset * 32u);
        EXPECT_EQ(entry->uv1SubAlloc.Offset, offset * 8u);
    };
    expectTriangle(1, 1, 0);
    ASSERT_TRUE(m_registry.UnregisterSubmesh({guid, 0}));
    expectTriangle(2, 1, 3); // The first group is still in flight.
    m_registry.BeginFrame(IDevice::kMaxSupportedFramesInFlight);
    expectTriangle(3, 0, 0);

    for (const MeshGPUPoolStats& pool : m_registry.GetPoolStats())
    {
        const std::string_view stream = pool.Stream;
        if (stream != "Core" && stream != "UV1")
            continue;
        const uint64_t stride = stream == "Core" ? 32u : 8u;
        const uint64_t vertices = pool.PoolIndex == 0 ? kVertices : 2u * kVertices;
        EXPECT_EQ(pool.Allocator.CapacityUnits, vertices * stride) << stream << " pool " << pool.PoolIndex;
    }
}

// The last gap of an almost full pool stays free (IsMeshPoolFull), in the vertex and in the index streams.
TEST_F(MeshGPURegistryTest, AnAlmostFullPoolTakesNoMoreMeshes)
{
    const GUID guid = GUID::Generate();
    // Less than 1/256 of the first vertex group stays free, but more than a triangle needs.
    constexpr auto kVertices = static_cast<uint32_t>(kVertexPoolSizes.First - 1'000u);
    Mesh vertices = MakeUint32IndexMesh(kVertices, 3u);
    ASSERT_NE(m_registry.Find(m_registry.RegisterSubmesh({guid, 0}, vertices)), nullptr);
    const MeshGPUEntry* triangle = m_registry.Find(m_registry.RegisterSubmesh({guid, 1}, MakeTriangleMesh()));
    ASSERT_NE(triangle, nullptr);
    EXPECT_EQ(triangle->corePoolIndex, 1u);

    // The same for the first 32-bit index pool, which holds the 3 indices of the mesh above.
    constexpr auto kIndices = static_cast<uint32_t>(kIndexPoolSizes.First / sizeof(uint32_t) - 1'000u);
    Mesh indices = MakeUint32IndexMesh(70'000u, kIndices);
    ASSERT_NE(m_registry.Find(m_registry.RegisterSubmesh({guid, 2}, indices)), nullptr);
    const MeshGPUEntry* next =
        m_registry.Find(m_registry.RegisterSubmesh({guid, 3}, MakeUint32IndexMesh(70'000u, 3u)));
    ASSERT_NE(next, nullptr);
    EXPECT_EQ(next->indexPoolIndex, 1u);
}

// Vertex and index streams each stop their growth at their own largest pool (MeshPoolGrowth.h). The large mesh has more
// index bytes than the largest index pool, and more vertices than half of the largest vertex pool.
TEST_F(MeshGPURegistryTest, ThePoolsAfterALargeMeshStopAtTheLargestSize)
{
    constexpr auto kVertices = static_cast<uint32_t>(kVertexPoolSizes.Largest / 2u + 1u);
    constexpr auto kIndices = static_cast<uint32_t>(kIndexPoolSizes.Largest / sizeof(uint32_t) + 3u);
    const GUID guid = GUID::Generate();
    {
        const MeshGPUEntry* large =
            m_registry.Find(m_registry.RegisterSubmesh({guid, 0}, MakeUint32IndexMesh(kVertices, kIndices)));
        ASSERT_NE(large, nullptr);
        EXPECT_EQ(large->indexCount, kIndices);
        MeshGPUEntryBindings bindings{};
        EXPECT_TRUE(m_registry.TryGetDrawableBindings(*large, bindings));
    }
    // More vertices than a 16-bit index reaches, so this mesh shares the index stream of the large one. It has more index
    // bytes than the room in the pool of the large one.
    constexpr auto kNextIndices = static_cast<uint32_t>(kIndexPoolSizes.Largest / 4u / sizeof(uint32_t));
    const MeshGPUEntry* next =
        m_registry.Find(m_registry.RegisterSubmesh({guid, 1}, MakeUint32IndexMesh(70'000u, kNextIndices)));
    ASSERT_NE(next, nullptr);
    EXPECT_EQ(next->corePoolIndex, 1u);
    EXPECT_EQ(next->indexPoolIndex, 1u);

    uint32_t checkedPools = 0;
    for (const MeshGPUPoolStats& pool : m_registry.GetPoolStats())
    {
        const bool core = std::string_view(pool.Stream) == "Core";
        if (!core && std::string_view(pool.Stream) != "IB32")
            continue;
        const uint64_t largest = core ? kVertexPoolSizes.Largest * 32u : kIndexPoolSizes.Largest;
        const uint64_t large = core ? uint64_t{kVertices} * 32u : kIndexPoolSizes.Largest / 4u * 5u;
        EXPECT_EQ(pool.Allocator.CapacityUnits, pool.PoolIndex == 0u ? large : largest) << pool.Stream;
        ++checkedPools;
    }
    EXPECT_EQ(checkedPools, 4u);
}

// A mesh above the largest pool size that comes back a little larger fits into the pool that its version before last
// left (NextMeshPoolSize), so the versions do not add a pool each.
TEST_F(MeshGPURegistryTest, ALargeMeshThatGrowsAtEachUploadKeepsTwoPools)
{
    const MeshGPUKey key{GUID::Generate(), 0};
    constexpr auto kIndices = static_cast<uint32_t>(kIndexPoolSizes.Largest / sizeof(uint32_t) + 3u);
    for (uint32_t version = 0; version < 3u; ++version)
    {
        // The range of the version before last is free again in this frame.
        m_registry.BeginFrame(uint64_t{version} * IDevice::kMaxSupportedFramesInFlight);
        const MeshGPUEntry* entry =
            m_registry.Find(m_registry.RegisterSubmesh(key, MakeUint32IndexMesh(70'000u, kIndices + 3u * version)));
        ASSERT_NE(entry, nullptr);
        EXPECT_EQ(entry->indexPoolIndex, version % 2u);
    }
}

// The model's material state writes each submesh entry's FollowMaterial: the material a part with no
// material of its own draws.
TEST_F(MeshGPURegistryTest, KeepModelMaterialsWritesEachEntrysFollowMaterial)
{
    const GUID model = GUID::Generate();
    const MeshGPUHandle first = m_registry.RegisterSubmesh({model, 0}, MakeTriangleMesh());
    const MeshGPUHandle second = m_registry.RegisterSubmesh({model, 1}, MakeTriangleMesh());
    const GUID bark = GUID::Generate();

    auto state = std::make_shared<ModelMaterialState>();
    state->FollowMaterials = {bark, GUID::Null()};
    m_registry.KeepModelMaterials(model, state);

    EXPECT_EQ(m_registry.Find(first)->FollowMaterial, bark);
    EXPECT_TRUE(m_registry.Find(second)->FollowMaterial.IsNull()) << "a submesh with no file material follows nothing";
    EXPECT_EQ(m_registry.FindModelMaterials(model), state);
}

// A re-upload of changed geometry into the same handle keeps the entry's follow material.
TEST_F(MeshGPURegistryTest, AReuploadKeepsTheFollowMaterial)
{
    const GUID model = GUID::Generate();
    const MeshGPUHandle handle = m_registry.RegisterSubmesh({model, 0}, MakeTriangleMesh());
    const GUID bark = GUID::Generate();
    auto state = std::make_shared<ModelMaterialState>();
    state->FollowMaterials = {bark};
    m_registry.KeepModelMaterials(model, state);

    Mesh changed = MakeTriangleMesh();
    changed.Vertices[0].Position[1] = 2.0f;
    ASSERT_EQ(m_registry.RegisterSubmesh({model, 0}, changed), handle);
    EXPECT_EQ(m_registry.Find(handle)->FollowMaterial, bark);
}

// A changed follow material raises the reload event.
// The first write onto fresh entries raises nothing: no part has drawn them yet.
TEST_F(MeshGPURegistryTest, AChangedFollowMaterialRaisesTheReloadEvent)
{
    const GUID model = GUID::Generate();
    (void)m_registry.RegisterSubmesh({model, 0}, MakeTriangleMesh());
    int notifications = 0;
    auto token = m_registry.SubscribeReload([&](const GUID&) { ++notifications; });

    auto bark = std::make_shared<ModelMaterialState>();
    bark->FollowMaterials = {GUID::Generate()};
    m_registry.KeepModelMaterials(model, bark);
    EXPECT_EQ(notifications, 0);

    m_registry.KeepModelMaterials(model, bark);
    EXPECT_EQ(notifications, 0) << "the same follow material is no change";

    auto stone = std::make_shared<ModelMaterialState>();
    stone->FollowMaterials = {GUID::Generate()};
    m_registry.KeepModelMaterials(model, stone);
    EXPECT_EQ(notifications, 1);
}

// An entry that had no follow material and gains one (a reload of a file that adds the material) raises the
// reload event.
TEST_F(MeshGPURegistryTest, AFollowMaterialGainedAfterTheFirstWriteRaisesTheReloadEvent)
{
    const GUID model = GUID::Generate();
    (void)m_registry.RegisterSubmesh({model, 0}, MakeTriangleMesh());
    int notifications = 0;
    auto token = m_registry.SubscribeReload([&](const GUID&) { ++notifications; });

    auto none = std::make_shared<ModelMaterialState>();
    none->FollowMaterials = {GUID::Null()};
    m_registry.KeepModelMaterials(model, none);
    EXPECT_EQ(notifications, 0);

    auto gained = std::make_shared<ModelMaterialState>();
    gained->FollowMaterials = {GUID::Generate()};
    m_registry.KeepModelMaterials(model, gained);
    EXPECT_EQ(notifications, 1);
}
