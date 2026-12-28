// Morph deep-path coverage: the stamp audit's morph entity early-returns on
// a null model GUID, so the six
// value-gated write sites (four meshGpuHandleId assignments + two bounds
// writes) and their first-write semantics need their own coverage. This
// harness drives MorphTargetSystem against an in-memory synthesized morph
// ModelAsset via the resolver seam and locks: first-frame writes happen,
// idle frames take no grants, weight edits re-register + re-stamp, and the
// runtime-mesh unregister fires the registry notification the extraction
// fast path escalates on (E6).

#include <gtest/gtest.h>

#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "ECSModules/Rendering/Systems/MorphTargetSystem.h"

#include "ECS/World.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"
#include "ECS/ChangeFilter.h"
#include "ECS/ECSTemplates.h"

#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"

#include "Assets/ModelAsset.h"
#include "AssetCore/GUID.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"

#include <filesystem>
#include <memory>
#include <string_view>
#include <vector>

using namespace GameEngine;
using GameEngine::Engine::Renderer::MorphTargetSystem;
using GameEngine::Engine::Renderer::RenderServices;

#include "SharedHeadlessDevice.h"

namespace
{

constexpr float32 kDt = 1.0f / 60.0f;

// Entities visited by a Changed<C>-gated scan since `gate` — the stamp-audit
// probe shape (visiting form; the const binding keeps the probe read-only).
template <typename C>
size_t VisitedSince(ECS::World& world, uint64 gate)
{
    ECS::ChangeGate g;
    g.LastRunVersion = gate;
    size_t visited = 0;
    auto q = world.Query<ECS::Read<C>>();
    q.template Changed<C>(g);
    q.BatchEach([&](const C*, std::size_t count) { visited += count; });
    return visited;
}

// A one-mesh model with a single morph target that pushes vertex 0 up.
Mesh MakeMorphSourceMesh()
{
    Mesh m{};
    m.Name = "MorphDeepPathTriangle";
    Vertex v0{}, v1{}, v2{};
    v0.Position[1] = 1.0f;
    v1.Position[0] = -1.0f;
    v1.Position[1] = -1.0f;
    v2.Position[0] = 1.0f;
    v2.Position[1] = -1.0f;
    v0.Normal[2] = v1.Normal[2] = v2.Normal[2] = 1.0f;
    m.Vertices = {v0, v1, v2};
    m.Indices = {0, 1, 2};
    m.MinBounds[0] = -1.0f;
    m.MinBounds[1] = -1.0f;
    m.MinBounds[2] = 0.0f;
    m.MaxBounds[0] = 1.0f;
    m.MaxBounds[1] = 1.0f;
    m.MaxBounds[2] = 0.0f;

    MorphTarget target{};
    target.Name = "raise";
    target.VertexIndices = {0u};
    target.PositionDeltas = {0.0f, 2.0f, 0.0f};  // vertex 0 up
    m.MorphTargets.push_back(std::move(target));
    return m;
}

// The face of a skinned character: the mesh above with two generated levels.
Mesh MakeSkinnedFaceWithLevels()
{
    Mesh face = MakeMorphSourceMesh();
    face.Skinned = true;
    face.Joints0.assign(face.Vertices.size() * 4u, 0u);
    face.Weights0 = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f};
    face.Indices = {0, 1, 2, 2, 1, 0, 1, 2, 0};
    face.ExtraLODs = {{0, 1, 2, 2, 1, 0}, {2, 0, 1}};
    face.ExtraLODErrors = {0.01f, 0.03f};
    face.ExtraLODSloppy = {0u, 0u};
    return face;
}

// The bytes the index pools handed out. No frame advances in these tests, so a freed range stays counted and each index
// upload adds its bytes.
uint64 IndexPoolBytes(const Rendering::MeshGPURegistry& registry)
{
    uint64 bytes = 0;
    for (const Rendering::MeshGPUPoolStats& pool : registry.GetPoolStats())
        if (std::string_view(pool.Stream).starts_with("IB"))
            bytes += pool.Allocator.UsedUnits;
    return bytes;
}

} // namespace

TEST(MorphTargetDeepPathTests, SynthesizedModelDrivesGatedWritesAndReRegisters)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    const GUID modelGuid = GUID::Generate();
    auto model = std::make_unique<ModelAsset>(modelGuid,
                                              std::filesystem::path("Synthetic://MorphDeepPath"));
    Vector<Mesh> meshes;
    meshes.push_back(MakeMorphSourceMesh());
    model->SetMeshesForTest(std::move(meshes));
    ASSERT_TRUE(model->IsLoaded());

    MorphTargetSystem morphSystem(&rs);
    morphSystem.SetModelResolverForTest(
        [&](const GUID& guid) { return guid == modelGuid ? model.get() : nullptr; });

    ECS::World world(nullptr);
    ECS::Entity e = world.Create();
    Components::MeshRenderer mr{};
    mr.modelAssetGuid.Set(modelGuid);
    mr.meshId = 0;
    e.Set(mr);
    e.Set(Components::MorphTargetWeights{});
    e.Set(Components::LocalBounds{});
    world.ProcessCommands();

    size_t unregisterNotifications = 0;
    auto token = rs.GetMeshGPURegistry().SubscribeReload(
        [&](const GUID&) { ++unregisterNotifications; });

    // First frame: zero weights -> the SOURCE mesh is registered and the
    // first gated writes fire (handle assignment + bounds from the entry).
    morphSystem.Update(world, kDt);
    const auto* mrRead = world.GetComponent<Components::MeshRenderer>(e.GetHandle());
    ASSERT_NE(mrRead, nullptr);
    ASSERT_NE(mrRead->meshGpuHandleId, 0u) << "first-frame source handle write missing";
    const uint64 sourceHandle = mrRead->meshGpuHandleId;
    const auto* lb = world.GetComponent<Components::LocalBounds>(e.GetHandle());
    ASSERT_NE(lb, nullptr);
    EXPECT_FLOAT_EQ(lb->Box.halfExtents.y, 1.0f)
        << "first-frame bounds write must reflect the source mesh bounds";
    const auto* weights = world.GetComponent<Components::MorphTargetWeights>(e.GetHandle());
    ASSERT_NE(weights, nullptr);
    EXPECT_EQ(weights->weightCount, 1u);

    // Idle frames: the value gates must suppress every grant on the probed
    // columns — this is the deep-path half the stamp audit could not reach.
    const uint64 gate = world.GetGlobalSystemVersion();
    for (int i = 0; i < 8; ++i)
        morphSystem.Update(world, kDt);
    EXPECT_EQ(VisitedSince<Components::MeshRenderer>(world, gate), 0u)
        << "an idle deep-path frame write-granted MeshRenderer";
    EXPECT_EQ(VisitedSince<Components::LocalBounds>(world, gate), 0u)
        << "an idle deep-path frame write-granted LocalBounds";

    // Weight edit: the runtime morphed mesh is registered and assigned.
    if (auto* w = world.GetComponentForWrite<Components::MorphTargetWeights>(e.GetHandle()))
        w->weights[0] = 1.0f;
    morphSystem.Update(world, kDt);
    mrRead = world.GetComponent<Components::MeshRenderer>(e.GetHandle());
    ASSERT_NE(mrRead, nullptr);
    EXPECT_NE(mrRead->meshGpuHandleId, 0u);
    EXPECT_NE(mrRead->meshGpuHandleId, sourceHandle)
        << "non-zero weights must swap to the runtime morphed mesh";
    const uint64 firstRuntimeHandle = mrRead->meshGpuHandleId;

    // Second weight edit: the runtime mesh keeps its handle and takes the new vertices. No row is freed, so the
    // registry announces nothing, and the write of MeshRenderer leads the extraction to the row.
    const size_t notificationsBefore = unregisterNotifications;
    const uint64 contentBefore = rs.GetMeshGPURegistry().Find(Rendering::MeshGPUHandle(firstRuntimeHandle))->contentHash;
    const uint64 editGate = world.GetGlobalSystemVersion();
    if (auto* w = world.GetComponentForWrite<Components::MorphTargetWeights>(e.GetHandle()))
        w->weights[0] = 0.5f;
    morphSystem.Update(world, kDt);
    EXPECT_EQ(unregisterNotifications, notificationsBefore);
    EXPECT_EQ(VisitedSince<Components::MeshRenderer>(world, editGate), 1u);
    mrRead = world.GetComponent<Components::MeshRenderer>(e.GetHandle());
    ASSERT_NE(mrRead, nullptr);
    EXPECT_EQ(mrRead->meshGpuHandleId, firstRuntimeHandle);
    EXPECT_NE(rs.GetMeshGPURegistry().Find(Rendering::MeshGPUHandle(firstRuntimeHandle))->contentHash, contentBefore)
        << "the new weight changed no vertex";

    // Weights back to zero: the runtime mesh is dropped and the source
    // handle is re-assigned.
    if (auto* w = world.GetComponentForWrite<Components::MorphTargetWeights>(e.GetHandle()))
        w->weights[0] = 0.0f;
    morphSystem.Update(world, kDt);
    mrRead = world.GetComponent<Components::MeshRenderer>(e.GetHandle());
    ASSERT_NE(mrRead, nullptr);
    EXPECT_EQ(mrRead->meshGpuHandleId, sourceHandle)
        << "zero weights must fall back to the source mesh handle";
    weights = world.GetComponent<Components::MorphTargetWeights>(e.GetHandle());
    ASSERT_NE(weights, nullptr);
    EXPECT_EQ(weights->runtimeMeshGpuHandleId, 0u);

    token.Reset();
    rs.Shutdown();
    device->Shutdown();
}

// A weight change moves vertices, not triangles: the copy of a skinned face draws the index range of its source mesh at
// every level, and no weight change sends an index to the GPU.
TEST(MorphTargetDeepPathTests, AWeightChangeSendsNoIndexToTheGpu)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    Rendering::MeshGPURegistry& registry = rs.GetMeshGPURegistry();

    const GUID modelGuid = GUID::Generate();
    ModelAsset model(modelGuid, std::filesystem::path("Synthetic://Face"));
    model.SetMeshesForTest({MakeSkinnedFaceWithLevels()});

    MorphTargetSystem morphSystem(&rs);
    morphSystem.SetModelResolverForTest([&](const GUID& guid) { return guid == modelGuid ? &model : nullptr; });

    ECS::World world(nullptr);
    ECS::Entity e = world.Create();
    Components::MeshRenderer mr{};
    mr.modelAssetGuid.Set(modelGuid);
    e.Set(mr);
    e.Set(Components::MorphTargetWeights{});
    world.ProcessCommands();
    morphSystem.Update(world, kDt);

    const auto drawnEntry = [&]
    {
        return registry.Find(Rendering::MeshGPUHandle(
            world.GetComponent<Components::MeshRenderer>(e.GetHandle())->meshGpuHandleId));
    };
    ASSERT_NE(drawnEntry(), nullptr);
    const Rendering::MeshGPUEntry source = *drawnEntry();
    ASSERT_EQ(source.lodCount, 3u);
    const uint64 sourceIndexBytes = IndexPoolBytes(registry);
    ASSERT_GT(sourceIndexBytes, 0u);

    for (int change = 1; change <= 8; ++change)
    {
        auto* weights = world.GetComponentForWrite<Components::MorphTargetWeights>(e.GetHandle());
        weights->weights[0] = 0.125f * static_cast<float>(change);
        morphSystem.Update(world, kDt);

        const Rendering::MeshGPUEntry* copy = drawnEntry();
        ASSERT_NE(copy, nullptr);
        ASSERT_NE(copy->vertexOffset, source.vertexOffset) << "the copy has vertices of its own";
        ASSERT_TRUE(registry.IsEntryDrawable(*copy));
        ASSERT_EQ(copy->lodCount, source.lodCount);
        for (uint32 level = 0; level < source.lodCount; ++level)
        {
            EXPECT_EQ(copy->lodFirstIndex[level], source.lodFirstIndex[level]) << "level " << level;
            EXPECT_EQ(copy->lodIndexCount[level], source.lodIndexCount[level]) << "level " << level;
        }
        EXPECT_EQ(IndexPoolBytes(registry), sourceIndexBytes) << "weight change " << change;
    }

    rs.Shutdown();
    device->Shutdown();
}

// A reload changes the levels of a model while a character holds a blend shape at a constant weight: the character
// draws the levels that the model has now, still with the shape applied, and a frame without a change makes no copy.
TEST(MorphTargetDeepPathTests, AHeldBlendShapeFollowsAReloadOfItsModel)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    Rendering::MeshGPURegistry& registry = rs.GetMeshGPURegistry();

    const Mesh withLevels = MakeSkinnedFaceWithLevels();
    Mesh withoutLevels = withLevels;
    withoutLevels.ExtraLODs.clear();
    withoutLevels.ExtraLODErrors.clear();
    withoutLevels.ExtraLODSloppy.clear();
    const GUID modelGuid = GUID::Generate();
    ModelAsset model(modelGuid, std::filesystem::path("Synthetic://Face"));
    model.SetMeshesForTest({withLevels});

    MorphTargetSystem morphSystem(&rs);
    morphSystem.SetModelResolverForTest([&](const GUID& guid) { return guid == modelGuid ? &model : nullptr; });

    ECS::World world(nullptr);
    ECS::Entity e = world.Create();
    Components::MeshRenderer mr{};
    mr.modelAssetGuid.Set(modelGuid);
    e.Set(mr);
    Components::MorphTargetWeights held{};
    held.weights[0] = 0.5f;
    e.Set(held);
    world.ProcessCommands();
    morphSystem.Update(world, kDt);

    const auto checkDrawnCopy = [&](uint32 levels, const char* when)
    {
        SCOPED_TRACE(when);
        const Rendering::MeshGPUEntry* source = registry.FindByKey({modelGuid, 0});
        const Rendering::MeshGPUEntry* copy = registry.Find(Rendering::MeshGPUHandle(
            world.GetComponent<Components::MeshRenderer>(e.GetHandle())->meshGpuHandleId));
        ASSERT_NE(source, nullptr);
        ASSERT_NE(copy, nullptr);
        ASSERT_NE(copy->vertexOffset, source->vertexOffset) << "the character draws the mesh without the shape";
        EXPECT_TRUE(registry.IsEntryDrawable(*copy));
        ASSERT_EQ(source->lodCount, levels);
        EXPECT_EQ(copy->lodCount, levels);
    };
    checkDrawnCopy(3u, "loaded with levels");

    model.SetMeshesForTest({withoutLevels});
    ASSERT_EQ(registry.ReloadModelMeshes(modelGuid, model).SubmeshesReuploaded, 1u);
    morphSystem.Update(world, kDt);
    checkDrawnCopy(1u, "reloaded without levels");

    model.SetMeshesForTest({withLevels});
    ASSERT_EQ(registry.ReloadModelMeshes(modelGuid, model).SubmeshesReuploaded, 1u);
    morphSystem.Update(world, kDt);
    checkDrawnCopy(3u, "reloaded with levels");

    const uint64 settledContent = registry.GetContentRevision();
    morphSystem.Update(world, kDt);
    EXPECT_EQ(registry.GetContentRevision(), settledContent) << "a frame without a change made the copy again";

    rs.Shutdown();
    device->Shutdown();
}
