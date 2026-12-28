// Tests for PrimitiveGenerator: mesh generation correctness, well-known GUID
// stability, and MeshGPURegistry registration.

#include "Components/Name.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "Engine/Rendering/MeshReprovisionSource.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneResolveService.h"
#include "EngineLogCapture.h"
#include "HeldAssetImportFixture.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldRay.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Rendering/Core/Device.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneRaycast.h"
#include "Scripting/ECSABI.h"
#include "TemporaryWorkspaceEngineFixture.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <iterator>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <gtest/gtest.h>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;
using GameEngine::Mathematics::Vector3;

#include "SharedHeadlessDevice.h"

// --- GUID stability ---

TEST(PrimitiveGeneratorTest, GUIDs_AreDeterministic)
{
    GUID cube1 = PrimitiveGenerator::CubeGuid();
    GUID cube2 = PrimitiveGenerator::CubeGuid();
    EXPECT_EQ(cube1, cube2);
    EXPECT_FALSE(cube1.IsNull());
}

TEST(PrimitiveGeneratorTest, GUIDs_AreUnique)
{
    GUID cube = PrimitiveGenerator::CubeGuid();
    GUID sphere = PrimitiveGenerator::SphereGuid();
    GUID capsule = PrimitiveGenerator::CapsuleGuid();
    GUID plane = PrimitiveGenerator::PlaneGuid();
    GUID planeSprite = PrimitiveGenerator::PlaneSpriteUvGuid();
    GUID ground = PrimitiveGenerator::GroundGuid();

    EXPECT_NE(cube, sphere);
    EXPECT_NE(cube, capsule);
    EXPECT_NE(cube, plane);
    EXPECT_NE(cube, planeSprite);
    EXPECT_NE(sphere, capsule);
    EXPECT_NE(sphere, plane);
    EXPECT_NE(sphere, planeSprite);
    EXPECT_NE(capsule, plane);
    EXPECT_NE(capsule, planeSprite);
    EXPECT_NE(plane, planeSprite);
    for (const GUID& other : {cube, sphere, capsule, plane, planeSprite})
        EXPECT_NE(ground, other);
}

// --- Mesh generation ---

TEST(PrimitiveGeneratorTest, Cube_HasCorrectTopology)
{
    Mesh cube = PrimitiveGenerator::GenerateCube();
    EXPECT_EQ(cube.Vertices.size(), 24u); // 6 faces * 4 verts
    EXPECT_EQ(cube.Indices.size(), 36u);  // 6 faces * 2 tris * 3 indices
    EXPECT_EQ(cube.Name, "Cube");
}

namespace
{
// FNV-1a 64 over a packed vertex span. Vertex holds 12 floats with no padding bytes.
std::uint64_t HashVertices(std::span<const Vertex> vertices)
{
    static_assert(sizeof(Vertex) == 12 * sizeof(float));
    static_assert(std::is_trivially_copyable_v<Vertex>);
    return Hashing::Fnv1a64Values(Hashing::kFnv1a64OffsetBasis, vertices);
}

Vector3 PositionOf(const Vertex& vertex)
{
    return {vertex.Position[0], vertex.Position[1], vertex.Position[2]};
}

// The y component of (p1 - p0) x (p2 - p0) for the triangle whose first index is `first`.
float TriangleCrossY(const Mesh& mesh, size_t first)
{
    const Vector3 p0 = PositionOf(mesh.Vertices[mesh.Indices[first]]);
    const Vector3 p1 = PositionOf(mesh.Vertices[mesh.Indices[first + 1]]);
    const Vector3 p2 = PositionOf(mesh.Vertices[mesh.Indices[first + 2]]);
    return Vector3::Cross(p1 - p0, p2 - p0).y;
}

// The 1 m XZ square cut into segments x segments cells: the Plane's UV layout
// (u = 0.5 - x, v = z + 0.5), every triangle wound (-X-Z, +X+Z, +X-Z), no edge longer
// than a cell, and the triangles cover the square exactly once.
void ExpectSquareCutIntoCells(const Mesh& mesh, uint32_t segments)
{
    ASSERT_EQ(mesh.Vertices.size(), (segments + 1) * (segments + 1));
    ASSERT_EQ(mesh.Indices.size(), segments * segments * 6);

    for (const Vertex& v : mesh.Vertices)
    {
        EXPECT_FLOAT_EQ(v.Position[1], 0.0f);
        EXPECT_NEAR(v.TexCoords[0], 0.5f - v.Position[0], 1e-6f);
        EXPECT_NEAR(v.TexCoords[1], v.Position[2] + 0.5f, 1e-6f);
    }
    for (int axis : {0, 2})
    {
        EXPECT_FLOAT_EQ(mesh.MinBounds[axis], -0.5f);
        EXPECT_FLOAT_EQ(mesh.MaxBounds[axis], 0.5f);
    }

    // Coverage: the triangles' areas sum to the square's and every vertex is used, so no
    // cell is missing or doubled.
    const float cell = 1.0f / static_cast<float>(segments);
    double area = 0.0;
    std::vector<bool> used(mesh.Vertices.size(), false);
    for (size_t first = 0; first < mesh.Indices.size(); first += 3)
    {
        const float crossY = TriangleCrossY(mesh, first);
        EXPECT_GT(crossY, 0.0f) << "triangle " << first / 3;
        area += 0.5 * std::abs(static_cast<double>(crossY));
        for (size_t corner = 0; corner < 3; ++corner)
        {
            used[mesh.Indices[first + corner]] = true;
            const Vector3 edge = PositionOf(mesh.Vertices[mesh.Indices[first + (corner + 1) % 3]]) -
                                 PositionOf(mesh.Vertices[mesh.Indices[first + corner]]);
            EXPECT_LE(std::abs(edge.x), cell * 1.001f);
            EXPECT_LE(std::abs(edge.z), cell * 1.001f);
        }
    }
    EXPECT_NEAR(area, 1.0, 1e-5);
    EXPECT_EQ(std::count(used.begin(), used.end(), false), 0) << "unreferenced vertices";
}
} // namespace

// A Plane drawn as one quad jumps near the camera by tens of pixels for a frame while a
// far corner crosses the camera's eye plane: the GPU's interpolation across the triangle
// loses precision. The cells keep every triangle small.
TEST(PrimitiveGeneratorTest, Plane_IsTheSquareCutIntoCells)
{
    const Mesh plane = PrimitiveGenerator::GeneratePlane();
    EXPECT_EQ(plane.Name, "Plane");
    ExpectSquareCutIntoCells(plane, 32);
}

// Sprites stay one quad: particles draw it in the thousands.
TEST(PrimitiveGeneratorTest, PlaneSpriteUv_IsOneQuadWithSpriteUvOrientation)
{
    const Mesh sprite = PrimitiveGenerator::GeneratePlaneSpriteUv();
    EXPECT_EQ(sprite.Name, "PlaneSpriteUv");
    ASSERT_EQ(sprite.Vertices.size(), 4u);
    ASSERT_EQ(sprite.Indices.size(), 6u);
    for (const Vertex& v : sprite.Vertices)
    {
        EXPECT_FLOAT_EQ(std::abs(v.Position[0]), 0.5f);
        EXPECT_FLOAT_EQ(std::abs(v.Position[2]), 0.5f);
        // The Plane's UV flipped on both axes.
        EXPECT_NEAR(v.TexCoords[0], v.Position[0] + 0.5f, 1e-6f);
        EXPECT_NEAR(v.TexCoords[1], 0.5f - v.Position[2], 1e-6f);
    }
    EXPECT_GT(TriangleCrossY(sprite, 0), 0.0f);
    EXPECT_GT(TriangleCrossY(sprite, 3), 0.0f);
}

// The Ground is the Plane's square, UV layout and winding cut into 120 x 120 cells
// (GroundGuid's contract).
TEST(PrimitiveGeneratorTest, Ground_IsThePlaneCutIntoCells)
{
    const Mesh ground = PrimitiveGenerator::GenerateByGuid(PrimitiveGenerator::GroundGuid());
    EXPECT_EQ(ground.Name, "Ground");
    ExpectSquareCutIntoCells(ground, 120);
}

TEST(PrimitiveGeneratorTest, GuidFromName_AcceptsSerializedPlaneSpriteUv)
{
    EXPECT_EQ(PrimitiveGenerator::GuidFromName("PlaneSpriteUv"), PrimitiveGenerator::PlaneSpriteUvGuid());
    EXPECT_EQ(PrimitiveGenerator::GuidFromName("planespriteuv"), PrimitiveGenerator::PlaneSpriteUvGuid());
    EXPECT_EQ(PrimitiveGenerator::GuidFromName("plane_sprite_uv"), PrimitiveGenerator::PlaneSpriteUvGuid());
    EXPECT_EQ(PrimitiveGenerator::GuidFromName("plane_sprite"), PrimitiveGenerator::PlaneSpriteUvGuid());
}

// A scan of a scene asks IsPrimitive for every renderer, and particle extraction asks for the sprite plane in every
// frame. So a call after the first asks for no memory, and gives the same GUID.
TEST(PrimitiveGeneratorTest, ABuiltInGuid_ACallAfterTheFirstAsksForNoMemory)
{
    struct BuiltIn
    {
        const char* Key;
        GUID (*Guid)();
    };
    const BuiltIn builtIns[] = {
        {"engine/primitive/cube", &PrimitiveGenerator::CubeGuid},
        {"engine/primitive/sphere", &PrimitiveGenerator::SphereGuid},
        {"engine/primitive/capsule", &PrimitiveGenerator::CapsuleGuid},
        {"engine/primitive/plane", &PrimitiveGenerator::PlaneGuid},
        {"engine/primitive/plane_sprite_uv", &PrimitiveGenerator::PlaneSpriteUvGuid},
        {"engine/primitive/ground", &PrimitiveGenerator::GroundGuid},
        {"engine/material/default_unlit", &PrimitiveGenerator::DefaultMaterialGuid},
        {"engine/material/reflection_probe_test", &PrimitiveGenerator::ReflectionProbeTestMaterialGuid},
    };
    uint64_t requests[std::size(builtIns)] = {};
    for (size_t index = 0; index < std::size(builtIns); ++index)
    {
        SCOPED_TRACE(builtIns[index].Key);
        const GUID first = builtIns[index].Guid();
        GUID second;
        {
            const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
            second = builtIns[index].Guid();
            requests[index] = scope.Count();
        }
        EXPECT_EQ(second, first);
        EXPECT_EQ(first, GUID::Derive(GUID::Null(), builtIns[index].Key));
    }
    const GUID model = GUID::Derive(GUID::Null(), "a model of a project");
    const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    const bool isPrimitive = PrimitiveGenerator::IsPrimitive(model);
    const uint64_t requestsOfIsPrimitive = scope.Count();
    EXPECT_FALSE(isPrimitive);

    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    for (size_t index = 0; index < std::size(builtIns); ++index)
        EXPECT_EQ(requests[index], 0u) << builtIns[index].Key;
    EXPECT_EQ(requestsOfIsPrimitive, 0u);
}

TEST(PrimitiveGeneratorTest, SerializedPrimitiveNames_RoundTripThroughGuidLookup)
{
    const GUID primitives[] = {
        PrimitiveGenerator::CubeGuid(),
        PrimitiveGenerator::SphereGuid(),
        PrimitiveGenerator::CapsuleGuid(),
        PrimitiveGenerator::PlaneGuid(),
        PrimitiveGenerator::PlaneSpriteUvGuid(),
        PrimitiveGenerator::GroundGuid(),
    };

    for (const GUID& guid : primitives)
    {
        const std::string_view name = PrimitiveGenerator::NameFromGuid(guid);
        ASSERT_FALSE(name.empty());
        EXPECT_EQ(PrimitiveGenerator::GuidFromName(name), guid) << name;
    }
}

TEST(PrimitiveGeneratorTest, Sphere_HasCorrectVertexCount)
{
    Mesh sphere = PrimitiveGenerator::GenerateSphere(0.5f, 16, 8);
    // (rings+1) * (segments+1) = 9 * 17 = 153
    EXPECT_EQ(sphere.Vertices.size(), 153u);
    EXPECT_EQ(sphere.Name, "Sphere");
    EXPECT_GT(sphere.Indices.size(), 0u);
}

TEST(PrimitiveGeneratorTest, Primitives_HaveGeneratedTangents)
{
    auto hasNonZeroTangent = [](const Mesh& mesh) {
        for (const Vertex& v : mesh.Vertices)
        {
            const float len2 = v.Tangent[0] * v.Tangent[0] + v.Tangent[1] * v.Tangent[1] +
                               v.Tangent[2] * v.Tangent[2];
            if (len2 > 1e-10f)
                return true;
        }
        return false;
    };

    EXPECT_TRUE(hasNonZeroTangent(PrimitiveGenerator::GenerateSphere()));
    EXPECT_TRUE(hasNonZeroTangent(PrimitiveGenerator::GenerateCube()));
    EXPECT_TRUE(hasNonZeroTangent(PrimitiveGenerator::GeneratePlane()));
    EXPECT_TRUE(hasNonZeroTangent(PrimitiveGenerator::GenerateCapsule()));
}

TEST(PrimitiveGeneratorTest, Capsule_HasVertices)
{
    Mesh capsule = PrimitiveGenerator::GenerateCapsule(0.25f, 0.5f, 16, 4);
    EXPECT_GT(capsule.Vertices.size(), 0u);
    EXPECT_GT(capsule.Indices.size(), 0u);
    EXPECT_EQ(capsule.Name, "Capsule");
}

// Vertex bytes stay identical across platforms because GenerateSphere uses Math::SinCos.
TEST(PrimitiveGeneratorTest, Sphere_VerticesMatchCrossPlatformPin)
{
    constexpr std::uint64_t kExpectedSphereHash = 0x17a1d5791bb423beull;
    const Mesh sphere = PrimitiveGenerator::GenerateSphere();
    ASSERT_EQ(sphere.Vertices.size(), 2145u);
    ASSERT_EQ(sphere.Indices.size(), 12288u);

    const std::uint64_t vertexHash = HashVertices(sphere.Vertices);
    EXPECT_EQ(vertexHash, kExpectedSphereHash) << std::format("generated 0x{:016x}ull", vertexHash);
}

// The capsule's vertex bytes are the same on every platform, for both hemispheres and the cylinder body.
TEST(PrimitiveGeneratorTest, Capsule_VerticesMatchCrossPlatformPin)
{
    constexpr std::uint64_t kExpectedCapsuleHash = 0xeefea8e62a25033bull;
    constexpr std::uint64_t kExpectedCylinderBodyHash = 0xcc6782fb84eadfb7ull;
    constexpr size_t kStride = 33;
    constexpr size_t kCylinderOffset = 9 * kStride;
    constexpr size_t kCylinderVertexCount = 2 * kStride;

    const Mesh capsule = PrimitiveGenerator::GenerateCapsule();
    ASSERT_EQ(capsule.Vertices.size(), 660u);
    ASSERT_EQ(capsule.Indices.size(), 3648u);

    const std::uint64_t vertexHash = HashVertices(capsule.Vertices);
    EXPECT_EQ(vertexHash, kExpectedCapsuleHash) << std::format("generated 0x{:016x}ull", vertexHash);

    const std::span<const Vertex> cylinderVertices(capsule.Vertices.data() + kCylinderOffset, kCylinderVertexCount);
    const std::uint64_t cylinderHash = HashVertices(cylinderVertices);
    EXPECT_EQ(cylinderHash, kExpectedCylinderBodyHash) << std::format("generated 0x{:016x}ull", cylinderHash);
}

TEST(PrimitiveGeneratorTest, AllPrimitives_HaveNormals)
{
    Mesh cube = PrimitiveGenerator::GenerateCube();
    bool hasNonZeroNormal = false;
    for (const auto& v : cube.Vertices)
    {
        if (v.Normal[0] != 0.0f || v.Normal[1] != 0.0f || v.Normal[2] != 0.0f)
        {
            hasNonZeroNormal = true;
            break;
        }
    }
    EXPECT_TRUE(hasNonZeroNormal);
}

TEST(PrimitiveGeneratorTest, AllPrimitives_HaveBounds)
{
    Mesh cube = PrimitiveGenerator::GenerateCube();
    EXPECT_LT(cube.MinBounds[0], cube.MaxBounds[0]);
    EXPECT_LT(cube.MinBounds[1], cube.MaxBounds[1]);
}

// --- Registration ---

class PrimitiveRegistrationTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_device = MakeHeadlessDevice();
        if (!m_device)
            GTEST_SKIP() << "No Vulkan device available";
        m_rs = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_rs->Initialize(m_device.get()));
    }

    void TearDown() override
    {
        if (m_rs) m_rs->Shutdown();
        if (m_device) m_device->Shutdown();
    }

    std::unique_ptr<IDevice> m_device;
    std::unique_ptr<RenderServices> m_rs;
};

TEST_F(PrimitiveRegistrationTest, RegisterAll_CreatesGPUEntries)
{
    PrimitiveGenerator::RegisterAll(*m_rs);

    auto& reg = m_rs->GetMeshGPURegistry();

    // All five primitives should be registered.
    EXPECT_NE(reg.FindByKey({PrimitiveGenerator::CubeGuid(), 0}), nullptr);
    EXPECT_NE(reg.FindByKey({PrimitiveGenerator::SphereGuid(), 0}), nullptr);
    EXPECT_NE(reg.FindByKey({PrimitiveGenerator::CapsuleGuid(), 0}), nullptr);
    EXPECT_NE(reg.FindByKey({PrimitiveGenerator::PlaneGuid(), 0}), nullptr);
    EXPECT_NE(reg.FindByKey({PrimitiveGenerator::PlaneSpriteUvGuid(), 0}), nullptr);
}

// A device rebuild re-uploads every registry entry from a CPU source. Built-in
// primitives have no ModelAsset and no retained picking mirror, so a source lookup
// that consulted only the AssetManager tombstoned all five — and nothing
// re-registers them after a rebuild, so a scene built from primitives rendered
// nothing but sky for the life of the process.
TEST_F(PrimitiveRegistrationTest, ReprovisionRegeneratesPrimitivesInsteadOfTombstoningThem)
{
    PrimitiveGenerator::RegisterAll(*m_rs);

    auto& reg = m_rs->GetMeshGPURegistry();
    const MeshGPUEntry* cubeEntry = reg.FindByKey({PrimitiveGenerator::CubeGuid(), 0});
    ASSERT_NE(cubeEntry, nullptr) << "the fixture must have registered the primitives";
    const uint32_t gpuRowBefore = cubeEntry->gpuMeshIndex;

    MeshReprovisionSource sourceLookup;
    const MeshGPUReprovisionReport report =
        reg.ReprovisionAfterDeviceRebuild(std::ref(sourceLookup));

    EXPECT_EQ(report.Tombstoned, 0u)
        << "no built-in primitive may tombstone: nothing re-registers it after a rebuild";
    EXPECT_EQ(report.RestoredFromGenerated, report.EntriesTotal)
        << "every entry here is a built-in, so all must come back by regeneration";

    // The GPUScene row index is the identity that can actually be lost here (F9).
    // FindHandle is NOT a check: reprovision never touches the key->handle map, so it
    // returns the same handle even when every entry tombstoned.
    EXPECT_EQ(report.GpuRowsPreserved, report.EntriesTotal)
        << "GPUInstance.meshIndex references stay valid only if every row survives in place";
    EXPECT_EQ(gpuRowBefore, reg.FindByKey({PrimitiveGenerator::CubeGuid(), 0})->gpuMeshIndex);

    for (const GUID& guid : {PrimitiveGenerator::CubeGuid(), PrimitiveGenerator::SphereGuid(),
                             PrimitiveGenerator::CapsuleGuid(), PrimitiveGenerator::PlaneGuid(),
                             PrimitiveGenerator::PlaneSpriteUvGuid(), PrimitiveGenerator::GroundGuid()})
    {
        const MeshGPUEntry* entry = reg.FindByKey({guid, 0});
        ASSERT_NE(entry, nullptr);
        EXPECT_GT(entry->indexCount, 0u) << "a restored primitive must have drawable geometry";
    }
}

// Regeneration restores a primitive GUID's DEFAULT geometry, which is not necessarily
// what was registered — RegisterSubmesh supports re-uploading different content under
// an existing key. Carrying the pre-rebuild content hash onto that default geometry
// would leave the entry unhealable: re-registering the real geometry would hash to the
// retained value and take the dedup fast path instead of uploading.
TEST_F(PrimitiveRegistrationTest, RegeneratedEntryStaysHealableWhenItsContentWasNotTheDefault)
{
    auto& reg = m_rs->GetMeshGPURegistry();

    // Sphere geometry registered under the cube's GUID: a stand-in for any caller that
    // registers non-default content (bench LOD chains, a custom-sized capsule). The
    // index counts differ, so the geometry actually in the entry is observable.
    const Mesh custom = PrimitiveGenerator::GenerateSphere();
    const Mesh defaultCube = PrimitiveGenerator::GenerateCube();
    ASSERT_NE(custom.Indices.size(), defaultCube.Indices.size());

    const MeshGPUKey key{PrimitiveGenerator::CubeGuid(), 0};
    ASSERT_TRUE(reg.RegisterSubmesh(key, custom).IsValid());
    ASSERT_EQ(reg.FindByKey(key)->indexCount, static_cast<uint32_t>(custom.Indices.size()));

    MeshReprovisionSource sourceLookup;
    reg.ReprovisionAfterDeviceRebuild(std::ref(sourceLookup));

    // Recovery legitimately restores the default geometry — it has no way to know what
    // the caller had put there.
    EXPECT_EQ(reg.FindByKey(key)->indexCount, static_cast<uint32_t>(defaultCube.Indices.size()));

    // The owner re-registering its real geometry must take effect.
    ASSERT_TRUE(reg.RegisterSubmesh(key, custom).IsValid());
    EXPECT_EQ(reg.FindByKey(key)->indexCount, static_cast<uint32_t>(custom.Indices.size()))
        << "a stale content hash swallowed the re-registration: the entry is unhealable";
}

// GenerateByGuid is the table RegisterAll and rebuild recovery share. A primitive
// missing from it would register at startup and then silently fail to come back
// after a device loss.
TEST(PrimitiveGeneratorTest, GenerateByGuid_CoversEveryRegisteredPrimitive)
{
    for (const GUID& guid : {PrimitiveGenerator::CubeGuid(), PrimitiveGenerator::SphereGuid(),
                             PrimitiveGenerator::CapsuleGuid(), PrimitiveGenerator::PlaneGuid(),
                             PrimitiveGenerator::PlaneSpriteUvGuid(), PrimitiveGenerator::GroundGuid()})
    {
        const Mesh mesh = PrimitiveGenerator::GenerateByGuid(guid);
        EXPECT_FALSE(mesh.Vertices.empty()) << PrimitiveGenerator::NameFromGuid(guid);
        EXPECT_FALSE(mesh.Indices.empty()) << PrimitiveGenerator::NameFromGuid(guid);
    }
}

TEST(PrimitiveGeneratorTest, GenerateByGuid_ReturnsEmptyForANonPrimitive)
{
    const Mesh mesh = PrimitiveGenerator::GenerateByGuid(GUID::Generate());
    EXPECT_TRUE(mesh.Vertices.empty());
    EXPECT_TRUE(mesh.Indices.empty());
}

TEST_F(PrimitiveRegistrationTest, RegisterAll_Deduplicates)
{
    PrimitiveGenerator::RegisterAll(*m_rs);
    size_t countAfterFirst = m_rs->GetMeshGPURegistry().GetEntryCount();

    PrimitiveGenerator::RegisterAll(*m_rs);
    size_t countAfterSecond = m_rs->GetMeshGPURegistry().GetEntryCount();

    EXPECT_EQ(countAfterFirst, countAfterSecond) << "Second registration should not create new entries";
}

TEST_F(PrimitiveRegistrationTest, CubeGPUEntry_HasValidBuffers)
{
    PrimitiveGenerator::RegisterAll(*m_rs);

    auto& reg = m_rs->GetMeshGPURegistry();
    const auto* entry = reg.FindByKey({PrimitiveGenerator::CubeGuid(), 0});
    ASSERT_NE(entry, nullptr);
    MeshGPUEntryBindings bindings{};
    ASSERT_TRUE(reg.TryGetDrawableBindings(*entry, bindings));

    EXPECT_TRUE(bindings.coreVB.IsValid());
    EXPECT_TRUE(bindings.indexBuffer.IsValid());
    EXPECT_EQ(entry->indexCount, 36u);
    EXPECT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasPosition));
    EXPECT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasNormal));
    EXPECT_TRUE(HasFlag(entry->vertexFlags, VertexAttributeFlags::HasTangent));
}


// --- MakePrimitiveLocalBounds (Phase D follow-up) ---

TEST(PrimitiveGeneratorTest, LocalBounds_DefaultPathFallbackPerType)
{
    // Without a RenderServices the factory falls back to default-parameter
    // geometry bounds. Each primitive has a documented expected halfExtents.
    using LB = Components::LocalBounds;

    LB cube    = PrimitiveGenerator::MakePrimitiveLocalBounds(nullptr, PrimitiveGenerator::CubeGuid());
    LB sphere  = PrimitiveGenerator::MakePrimitiveLocalBounds(nullptr, PrimitiveGenerator::SphereGuid());
    LB capsule = PrimitiveGenerator::MakePrimitiveLocalBounds(nullptr, PrimitiveGenerator::CapsuleGuid());
    LB plane   = PrimitiveGenerator::MakePrimitiveLocalBounds(nullptr, PrimitiveGenerator::PlaneGuid());
    LB planeSp = PrimitiveGenerator::MakePrimitiveLocalBounds(nullptr, PrimitiveGenerator::PlaneSpriteUvGuid());
    LB ground  = PrimitiveGenerator::MakePrimitiveLocalBounds(nullptr, PrimitiveGenerator::GroundGuid());

    // Cube + Sphere: unit cube halfExtents (0.5, 0.5, 0.5).
    EXPECT_FLOAT_EQ(cube.Box.halfExtents.x, 0.5f);
    EXPECT_FLOAT_EQ(cube.Box.halfExtents.y, 0.5f);
    EXPECT_FLOAT_EQ(cube.Box.halfExtents.z, 0.5f);
    EXPECT_FLOAT_EQ(sphere.Box.halfExtents.x, 0.5f);
    EXPECT_FLOAT_EQ(sphere.Box.halfExtents.y, 0.5f);
    EXPECT_FLOAT_EQ(sphere.Box.halfExtents.z, 0.5f);

    // Capsule: 1 wide, 2 tall (radius 0.5 + cylinder length 1.0 = total height 2.0).
    EXPECT_FLOAT_EQ(capsule.Box.halfExtents.x, 0.5f);
    EXPECT_FLOAT_EQ(capsule.Box.halfExtents.y, 1.0f);
    EXPECT_FLOAT_EQ(capsule.Box.halfExtents.z, 0.5f);

    // Plane: flat in XZ, zero Y extent.
    EXPECT_FLOAT_EQ(plane.Box.halfExtents.x, 0.5f);
    EXPECT_FLOAT_EQ(plane.Box.halfExtents.y, 0.0f);
    EXPECT_FLOAT_EQ(plane.Box.halfExtents.z, 0.5f);
    EXPECT_FLOAT_EQ(planeSp.Box.halfExtents.x, plane.Box.halfExtents.x);
    EXPECT_FLOAT_EQ(planeSp.Box.halfExtents.y, plane.Box.halfExtents.y);
    EXPECT_FLOAT_EQ(planeSp.Box.halfExtents.z, plane.Box.halfExtents.z);
    EXPECT_FLOAT_EQ(ground.Box.halfExtents.x, plane.Box.halfExtents.x);
    EXPECT_FLOAT_EQ(ground.Box.halfExtents.y, plane.Box.halfExtents.y);
    EXPECT_FLOAT_EQ(ground.Box.halfExtents.z, plane.Box.halfExtents.z);
}

TEST(PrimitiveGeneratorTest, LocalBounds_UnknownGuidFallsBackToUnitCube)
{
    GUID arbitrary = GUID::Generate();
    Components::LocalBounds lb =
        PrimitiveGenerator::MakePrimitiveLocalBounds(nullptr, arbitrary);
    EXPECT_FLOAT_EQ(lb.Box.halfExtents.x, 0.5f);
    EXPECT_FLOAT_EQ(lb.Box.halfExtents.y, 0.5f);
    EXPECT_FLOAT_EQ(lb.Box.halfExtents.z, 0.5f);
}

TEST_F(PrimitiveRegistrationTest, LocalBounds_RegistryPathReadsActualMeshBounds)
{
    // After RegisterAll, the registry-aware factory path returns bounds
    // computed from the actual generated geometry (via MeshGPUEntry.bounds).
    // This decouples the factory from hard-coded parameter assumptions.
    PrimitiveGenerator::RegisterAll(*m_rs);

    Components::LocalBounds cube =
        PrimitiveGenerator::MakePrimitiveLocalBounds(m_rs.get(), PrimitiveGenerator::CubeGuid());
    // Unit cube: tight AABB matches the generator (-0.5..0.5 on each axis).
    EXPECT_NEAR(cube.Box.halfExtents.x, 0.5f, 1e-6f);
    EXPECT_NEAR(cube.Box.halfExtents.y, 0.5f, 1e-6f);
    EXPECT_NEAR(cube.Box.halfExtents.z, 0.5f, 1e-6f);
    EXPECT_NEAR(cube.Box.center.x, 0.0f, 1e-6f);
    EXPECT_NEAR(cube.Box.center.y, 0.0f, 1e-6f);
    EXPECT_NEAR(cube.Box.center.z, 0.0f, 1e-6f);

    Components::LocalBounds plane =
        PrimitiveGenerator::MakePrimitiveLocalBounds(m_rs.get(), PrimitiveGenerator::PlaneGuid());
    // Plane is flat in XZ.
    EXPECT_NEAR(plane.Box.halfExtents.x, 0.5f, 1e-6f);
    EXPECT_NEAR(plane.Box.halfExtents.y, 0.0f, 1e-6f);
    EXPECT_NEAR(plane.Box.halfExtents.z, 0.5f, 1e-6f);

    Components::LocalBounds planeSp =
        PrimitiveGenerator::MakePrimitiveLocalBounds(m_rs.get(), PrimitiveGenerator::PlaneSpriteUvGuid());
    EXPECT_NEAR(planeSp.Box.halfExtents.x, plane.Box.halfExtents.x, 1e-6f);
    EXPECT_NEAR(planeSp.Box.halfExtents.y, plane.Box.halfExtents.y, 1e-6f);
    EXPECT_NEAR(planeSp.Box.halfExtents.z, plane.Box.halfExtents.z, 1e-6f);

    // Sphere: radius 0.5 inscribes a unit cube — registry-derived
    // AABB should match the hard-coded fallback.
    Components::LocalBounds sphere =
        PrimitiveGenerator::MakePrimitiveLocalBounds(m_rs.get(), PrimitiveGenerator::SphereGuid());
    EXPECT_NEAR(sphere.Box.halfExtents.x, 0.5f, 1e-6f);
    EXPECT_NEAR(sphere.Box.halfExtents.y, 0.5f, 1e-6f);
    EXPECT_NEAR(sphere.Box.halfExtents.z, 0.5f, 1e-6f);

    // Capsule: total height 2 (cylinder length 1.0 + 2 hemispheres of
    // radius 0.5), width 1. Registry-derived bounds should agree with
    // the hard-coded fallback for the default-parameter capsule.
    Components::LocalBounds capsule =
        PrimitiveGenerator::MakePrimitiveLocalBounds(m_rs.get(), PrimitiveGenerator::CapsuleGuid());
    EXPECT_NEAR(capsule.Box.halfExtents.x, 0.5f, 1e-6f);
    EXPECT_NEAR(capsule.Box.halfExtents.y, 1.0f, 1e-6f);
    EXPECT_NEAR(capsule.Box.halfExtents.z, 0.5f, 1e-6f);
}

// ---- Built-in material names (inspector asset-field display) ----

// Built-in mesh and material GUIDs have no registry row. These names let an asset field show them.
TEST(PrimitiveGeneratorTest, BuiltInMaterialGuidsResolveToNames)
{
    EXPECT_EQ(PrimitiveGenerator::BuiltInAssetName(PrimitiveGenerator::DefaultMaterialGuid()),
              "Default Material");
    EXPECT_EQ(PrimitiveGenerator::BuiltInAssetName(
                  PrimitiveGenerator::ReflectionProbeTestMaterialGuid()),
              "Reflection Probe Test Material");
}

TEST(PrimitiveGeneratorTest, UnknownGuidHasNoBuiltInMaterialName)
{
    EXPECT_TRUE(PrimitiveGenerator::BuiltInAssetName(GUID::Generate()).empty());
    EXPECT_TRUE(PrimitiveGenerator::BuiltInAssetName(GUID::Null()).empty());
}

// One query names a built-in of either kind: a primitive mesh or a built-in material.
TEST(PrimitiveGeneratorTest, BuiltInAssetNameNamesMeshesAndMaterials)
{
    EXPECT_EQ(PrimitiveGenerator::BuiltInAssetName(PrimitiveGenerator::CubeGuid()), "Cube");
    EXPECT_EQ(PrimitiveGenerator::BuiltInAssetName(PrimitiveGenerator::DefaultMaterialGuid()), "Default Material");
    EXPECT_TRUE(PrimitiveGenerator::BuiltInAssetName(GUID::Generate()).empty());
    EXPECT_TRUE(PrimitiveGenerator::BuiltInAssetName(GUID::Null()).empty());
}

// Mutation guard: the material lookup must stay OUT of the primitive-mesh table.
// Folding it into NameFromGuid would make IsPrimitive() — which means "is this a
// primitive MESH" — answer true for a material GUID.
TEST(PrimitiveGeneratorTest, BuiltInMaterialsAreNotPrimitiveMeshes)
{
    EXPECT_FALSE(PrimitiveGenerator::IsPrimitive(PrimitiveGenerator::DefaultMaterialGuid()));
    EXPECT_FALSE(PrimitiveGenerator::IsPrimitive(
        PrimitiveGenerator::ReflectionProbeTestMaterialGuid()));
    EXPECT_TRUE(PrimitiveGenerator::NameFromGuid(PrimitiveGenerator::DefaultMaterialGuid()).empty());
    EXPECT_TRUE(PrimitiveGenerator::IsPrimitive(PrimitiveGenerator::SphereGuid()));
}

// ---- The shapes in a running engine ----

namespace
{

// Runs frames until the resolve holds no entity: by then a shape taken for a model file has missed its load.
void RunFramesUntilResolved()
{
    EngineCore& engine = EngineCore::GetInstance();
    const SceneResolveService& resolves = engine.GetRenderingLoop()->GetSceneResolveService();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    constexpr int kFewestFrames = 3;
    for (int frame = 0; frame < kFewestFrames || resolves.Counts().HeldEntities != 0; ++frame)
    {
        ASSERT_LT(std::chrono::steady_clock::now(), deadline) << "the resolve still holds an entity";
        engine.GetAssetManager().Update();
        engine.StepRenderingLoop(1.0f / 60.0f);
    }
}

// The call behind the C# World.CreatePrimitive. Returns the new shape, moved to `center`.
ECS::EntityHandle CreateFromScript(ECS::World& world, GE_ECS_PrimitiveType type, const Mathematics::WorldPosition& center)
{
    GE_ECS_Entity created = 0;
    const auto handle = static_cast<GE_Handle>(reinterpret_cast<uintptr_t>(&world));
    EXPECT_EQ(GE_ECSABI_CreatePrimitive(handle, type, nullptr, 0, 0, &created), GE_Result_Ok);
    const ECS::EntityHandle entity = ECS::EntityHandle::FromBits(created);
    if (auto* transform = world.GetComponentForWrite<Components::Transform>(entity))
        transform->Position = center;
    return entity;
}

Scene::PickResult CastDown(ECS::World& world, const Mathematics::WorldPosition& from)
{
    Scene::PickOptions options{};
    options.WaitForMeshBvh = true;
    return Scene::RaycastScene(Mathematics::WorldRay{from, Vector3(0.0f, -1.0f, 0.0f)}, world, options);
}

struct ScriptShape
{
    GE_ECS_PrimitiveType Type;
    GUID (*Mesh)();
};

constexpr ScriptShape kScriptShapes[] = {
    {GE_ECS_Primitive_Cube, &PrimitiveGenerator::CubeGuid},
    {GE_ECS_Primitive_Sphere, &PrimitiveGenerator::SphereGuid},
    {GE_ECS_Primitive_Capsule, &PrimitiveGenerator::CapsuleGuid},
    {GE_ECS_Primitive_Plane, &PrimitiveGenerator::PlaneGuid},
};

// A host with no render services, as a dedicated server runs.
class HeadlessPrimitiveTest : public Testing::TemporaryWorkspaceEngineFixture
{
  protected:
    void SetUp() override
    {
        TemporaryWorkspaceEngineFixture::SetUp();
        ASSERT_TRUE(m_Initialized);
        ASSERT_TRUE(EngineCore::GetInstance().EnableRenderingLoop(nullptr));
        m_World = EngineCore::GetInstance().GetPrimaryWorld();
        ASSERT_NE(m_World, nullptr);
        m_World->SetHeadless(true);
    }

    void TearDown() override
    {
        if (m_Initialized)
            EngineCore::GetInstance().DisableRenderingLoop();
        TemporaryWorkspaceEngineFixture::TearDown();
    }

    // The warnings that name a shape's GUID, one per line.
    static std::string WarningsAboutShapes(const std::vector<std::string>& warnings)
    {
        Logger::Log::Flush();
        std::string found;
        for (const std::string& line : warnings)
            for (const GUID& guid : {PrimitiveGenerator::CubeGuid(), PrimitiveGenerator::SphereGuid(),
                                     PrimitiveGenerator::CapsuleGuid(), PrimitiveGenerator::PlaneGuid(),
                                     PrimitiveGenerator::PlaneSpriteUvGuid(), PrimitiveGenerator::GroundGuid()})
                if (line.find(guid.ToString()) != std::string::npos)
                    found += line + "\n";
        return found;
    }

    ECS::World* m_World = nullptr;
};

// A host with render services, where the application registers the shapes.
class RenderedPrimitiveTest : public Testing::HeldAssetImportFixture
{
};

} // namespace

TEST_F(HeadlessPrimitiveTest, AScriptCreatesEachShapeWithItsBoundsAndARayFindsIt)
{
    std::vector<std::string> warnings;
    const TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
    std::vector<ECS::EntityHandle> shapes;
    for (const ScriptShape& shape : kScriptShapes)
        shapes.push_back(CreateFromScript(*m_World, shape.Type, {10.0 * static_cast<double>(shapes.size()), 0.0, 0.0}));
    ASSERT_NO_FATAL_FAILURE(RunFramesUntilResolved());

    for (std::size_t i = 0; i < std::size(kScriptShapes); ++i)
    {
        const GUID mesh = kScriptShapes[i].Mesh();
        SCOPED_TRACE(PrimitiveGenerator::NameFromGuid(mesh));
        ASSERT_TRUE(m_World->IsValid(shapes[i]));
        const auto* name = m_World->GetComponent<Components::Name>(shapes[i]);
        ASSERT_NE(name, nullptr);
        EXPECT_EQ(name->View(), PrimitiveGenerator::NameFromGuid(mesh));
        const auto* renderer = m_World->GetComponent<Components::MeshRenderer>(shapes[i]);
        ASSERT_NE(renderer, nullptr);
        EXPECT_EQ(renderer->modelAssetGuid.ToGuid(), mesh);

        const auto* bounds = m_World->GetComponent<Components::LocalBounds>(shapes[i]);
        ASSERT_NE(bounds, nullptr);
        Vector3 halfExtents{};
        for (const Vertex& vertex : PrimitiveGenerator::CachedMeshByGuid(mesh)->Vertices)
        {
            halfExtents.x = std::max(halfExtents.x, std::abs(vertex.Position[0]));
            halfExtents.y = std::max(halfExtents.y, std::abs(vertex.Position[1]));
            halfExtents.z = std::max(halfExtents.z, std::abs(vertex.Position[2]));
        }
        EXPECT_NEAR(bounds->Box.halfExtents.x, halfExtents.x, 1e-6f);
        EXPECT_NEAR(bounds->Box.halfExtents.y, halfExtents.y, 1e-6f);
        EXPECT_NEAR(bounds->Box.halfExtents.z, halfExtents.z, 1e-6f);

        // Near the shape's axis, where its round top is at most 2 cm below its highest point.
        constexpr double kFromHeight = 3.0;
        const Scene::PickResult pick = CastDown(*m_World, {10.0 * static_cast<double>(i) + 0.1, kFromHeight, 0.1});
        ASSERT_TRUE(pick.Hit);
        EXPECT_EQ(pick.Best.Entity, shapes[i]);
        EXPECT_NEAR(pick.Best.Distance, kFromHeight - halfExtents.y, 0.03);
    }
    EXPECT_EQ(WarningsAboutShapes(warnings), "");
}

TEST_F(HeadlessPrimitiveTest, TheShapesOfASceneAreNotLoadedAsModels)
{
    std::vector<std::string> warnings;
    const TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
    const std::filesystem::path path = m_Root / "Assets" / "shapes.scene";
    {
        std::ofstream scene(path, std::ios::binary);
        scene << "[scene version=1]\n";
        for (const char* shape : {"Cube", "Sphere", "Capsule", "Plane", "PlaneSpriteUv", "Ground"})
            scene << std::format("[entity id=\"{0}\"]\nMeshRenderer.meshPrimitive = {0}\n", shape);
    }
    const Scene::SceneInstantiateResult loaded = Scene::ReadSceneInto(*m_World, path);
    ASSERT_TRUE(loaded) << loaded.Error->message;
    SceneResolveService& resolves = EngineCore::GetInstance().GetRenderingLoop()->GetSceneResolveService();
    const SceneResolveBatch batch = resolves.EnqueueWorld(*m_World, nullptr);
    EXPECT_TRUE(resolves.IsBatchComplete(batch)) << "the scene waits for a model that no file holds";
    ASSERT_NO_FATAL_FAILURE(RunFramesUntilResolved());

    EXPECT_EQ(resolves.Counts().MissedEntities, 0u);
    EXPECT_EQ(WarningsAboutShapes(warnings), "");
}

// The picking BVH is kept by the mesh that the renderer names, so a shape that names none answers with the
// triangles of another.
TEST_F(RenderedPrimitiveTest, ARayHitsEachShapeOfAScriptByItsOwnTriangles)
{
    PrimitiveGenerator::RegisterAll(*m_Services);
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    const ECS::EntityHandle sphere = CreateFromScript(*world, GE_ECS_Primitive_Sphere, {0.0, 0.0, 0.0});
    const ECS::EntityHandle capsule = CreateFromScript(*world, GE_ECS_Primitive_Capsule, {10.0, 0.0, 0.0});
    ASSERT_NO_FATAL_FAILURE(RunFramesUntilResolved());

    const Scene::PickResult onSphere = CastDown(*world, {0.1, 3.0, 0.1});
    const Scene::PickResult onCapsule = CastDown(*world, {10.1, 3.0, 0.1});
    ASSERT_TRUE(onSphere.Hit && onCapsule.Hit);
    EXPECT_EQ(onSphere.Best.Entity, sphere);
    EXPECT_EQ(onCapsule.Best.Entity, capsule);
    EXPECT_NEAR(onSphere.Best.Distance, 2.5, 0.03);
    EXPECT_NEAR(onCapsule.Best.Distance, 2.0, 0.03);
    EXPECT_NE(world->GetComponent<Components::MeshRenderer>(sphere)->meshGpuHandleId, 0u);
}

// A scene file names the shape of a renderer. A shape that a script creates and a save writes is the same shape after
// the load.
TEST_F(RenderedPrimitiveTest, AShapeOfAScriptIsSavedAndLoaded)
{
    PrimitiveGenerator::RegisterAll(*m_Services);
    ECS::World* world = EnableRenderingLoop();
    ASSERT_NE(world, nullptr);
    for (const ScriptShape& shape : kScriptShapes)
        CreateFromScript(*world, shape.Type, {0.0, 0.0, 0.0});
    ASSERT_NO_FATAL_FAILURE(RunFramesUntilResolved());
    const std::filesystem::path path = m_Root / "Assets" / "saved.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(*world, path));

    const Scene::SceneInstantiateResult loaded = Scene::ReadSceneInto(*world, path);
    ASSERT_TRUE(loaded) << loaded.Error->message;
    ASSERT_NO_FATAL_FAILURE(RunFramesUntilResolved());
    std::vector<std::string> shapes;
    world->Query<ECS::Read<Components::Name>, ECS::Read<Components::MeshRenderer>, ECS::Read<Components::LocalBounds>>()
        .Each(
            [&shapes](ECS::EntityHandle, const Components::Name& name, const Components::MeshRenderer& renderer,
                      const Components::LocalBounds& bounds)
            {
                const GUID mesh = renderer.modelAssetGuid.ToGuid();
                EXPECT_EQ(PrimitiveGenerator::NameFromGuid(mesh), name.View());
                EXPECT_NE(renderer.meshGpuHandleId, 0u);
                const Vector3 expected = PrimitiveGenerator::MakePrimitiveLocalBounds(nullptr, mesh).Box.halfExtents;
                EXPECT_NEAR(bounds.Box.halfExtents.y, expected.y, 1e-6f);
                shapes.emplace_back(name.View());
            });
    std::sort(shapes.begin(), shapes.end());
    EXPECT_EQ(shapes, (std::vector<std::string>{"Capsule", "Cube", "Plane", "Sphere"}));
}
