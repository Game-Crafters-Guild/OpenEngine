#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <random>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "ECSModules/Rendering/Systems/KeyedWorldSubmissions.h"
#include "Engine/Rendering/CpuDrawStreamBuilder.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Engine/Rendering/ForwardDrainOrder.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialDeformationClassify.h"
#include "Engine/Rendering/MaterialDepthClassify.h"
#include "Engine/Rendering/WorldDrawTypes.h"
#include "Assets/ModelAsset.h"
#include "AssetCore/GUID.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"
#include "JobSystem/JobCounter.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"
#include "TestCameraEye.h"

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;

#include "SharedHeadlessDevice.h"

namespace
{

Mesh TestTriangle()
{
    Mesh m{};
    m.Name = "TestTriangle";
    Vertex v0{}, v1{}, v2{};
    v0.Position[0] = 0.0f; v0.Position[1] = 1.0f; v0.Position[2] = 0.0f;
    v1.Position[0] = -1.0f; v1.Position[1] = -1.0f; v1.Position[2] = 0.0f;
    v2.Position[0] = 1.0f; v2.Position[1] = -1.0f; v2.Position[2] = 0.0f;
    v0.Normal[2] = 1.0f; v1.Normal[2] = 1.0f; v2.Normal[2] = 1.0f;
    m.Vertices = {v0, v1, v2};
    m.Indices = {0, 1, 2};
    return m;
}

// Build a minimal mesh and register it in the RenderServices' MeshGPURegistry
// so the WorldDrawBuilder's resident-mesh guard accepts submissions for it.
Rendering::MeshGPUHandle RegisterTestMesh(RenderServices& rs)
{
    return rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, TestTriangle());
}

constexpr Rendering::ViewId kSubmitBufferTestViewId = 21u;

// The drawn state generation every test build passes (MaterialSystem::DrawnStateGeneration).
constexpr uint64 kTestMaterialGeneration = 1u;

// GetCurrentWorkerId off the pool's workers.
constexpr size_t kOffPoolCaller = SIZE_MAX;

// Submit one record carrying `instanceIndex` from the calling thread.
void SubmitOne(WorldDrawBuilder& builder, uint32 instanceIndex)
{
    WorldSubmissionRecord rec{};
    rec.viewId = kSubmitBufferTestViewId;
    rec.instanceIndex = instanceIndex;
    builder.Submit(std::span<const WorldSubmissionRecord>(&rec, 1u));
}

// A pool task that holds one worker for its whole life and runs the submits the
// test hands it one at a time, so the test decides which worker submits what,
// and in which order.
class WorkerSubmitter
{
  public:
    WorkerSubmitter(JobSystem::WorkStealingThreadPool& pool, JobSystem::JobCounter& counter)
    {
        pool.Run([this, &pool] { Serve(pool); }, counter);
        std::unique_lock lock(m_Mutex);
        m_Cv.wait(lock, [this] { return m_Started; });
    }

    size_t WorkerId() const { return m_WorkerId; }

    void Submit(WorldDrawBuilder& builder, uint32 instanceIndex)
    {
        std::unique_lock lock(m_Mutex);
        m_Builder = &builder;
        m_InstanceIndex = instanceIndex;
        m_HasWork = true;
        m_Cv.notify_all();
        m_Cv.wait(lock, [this] { return !m_HasWork; });
    }

    void Stop()
    {
        {
            std::lock_guard lock(m_Mutex);
            m_Stop = true;
        }
        m_Cv.notify_all();
    }

  private:
    void Serve(const JobSystem::WorkStealingThreadPool& pool)
    {
        std::unique_lock lock(m_Mutex);
        m_WorkerId = pool.GetCurrentWorkerId();
        m_Started = true;
        m_Cv.notify_all();
        while (true)
        {
            m_Cv.wait(lock, [this] { return m_HasWork || m_Stop; });
            if (m_Stop)
                return;
            SubmitOne(*m_Builder, m_InstanceIndex);
            m_HasWork = false;
            m_Cv.notify_all();
        }
    }

    std::mutex m_Mutex;
    std::condition_variable m_Cv;
    size_t m_WorkerId = kOffPoolCaller;
    WorldDrawBuilder* m_Builder = nullptr;
    uint32 m_InstanceIndex = 0;
    bool m_Started = false;
    bool m_HasWork = false;
    bool m_Stop = false;
};

// A two-worker pool whose workers are each held by one submitter.
struct TwoWorkerSubmitters
{
    JobSystem::WorkStealingThreadPool Pool{2};
    JobSystem::JobCounter Counter;
    WorkerSubmitter A{Pool, Counter};
    WorkerSubmitter B{Pool, Counter};

    ~TwoWorkerSubmitters()
    {
        A.Stop();
        B.Stop();
        Pool.Wait(Counter);
    }
};

struct SubmitEvent
{
    size_t WorkerId;
    uint32 InstanceIndex;
};

// The order MergeSubmissions drains `submits` in: by worker id with the
// off-pool caller last, and in submission order within one submitter.
std::vector<uint32> DrainOrder(std::vector<SubmitEvent> submits)
{
    std::stable_sort(submits.begin(), submits.end(),
                     [](const SubmitEvent& a, const SubmitEvent& b) { return a.WorkerId < b.WorkerId; });
    std::vector<uint32> order;
    for (const SubmitEvent& submit : submits)
        order.push_back(submit.InstanceIndex);
    return order;
}

std::vector<uint32> MergedInstanceOrder(WorldDrawBuilder& builder)
{
    builder.MergeSubmissions();
    std::vector<uint32> order;
    for (const WorldSubmissionRecord& rec : builder.GetSubmissions(kSubmitBufferTestViewId))
        order.push_back(rec.instanceIndex);
    return order;
}

} // namespace

// Basic harness: a single WorldSubmissionRecord should produce a single
// batch key carrying the same Material* and mesh handle.
TEST(RenderServicesWorldDrawBuilderTests, SingleSubmission_ProducesExpectedBatchKey)
{
    auto device = MakeHeadlessDevice();
    if (!device)
    {
        GTEST_SKIP() << "No Vulkan device available";
    }

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material testMaterial = Material::TestFactory::Create(GUID::Generate(), "TestMaterial", 32u);
    Material::TestFactory::SetGraphicsPipelineId(testMaterial, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(testMaterial, 1u);
    Rendering::MeshGPUHandle testMeshHandle = RegisterTestMesh(rs);

    rs.BeginWorldDrawFrame();

    WorldSubmissionRecord rec{};
    rec.viewId         = 42u;
    rec.meshHandle     = testMeshHandle;
    rec.material       = &testMaterial;
    rec.instanceIndex  = 7u;
    rec.renderLayerMask = GameEngine::Rendering::RenderLayerMask::None();
    rec.flags           = 0u;

    std::span<const WorldSubmissionRecord> batch(&rec, 1u);
    rs.SubmitWorldSubmissions(batch);
    rs.BuildWorldBatchKeys();

    auto keys = rs.GetEntityBatchKeys(rec.viewId);
    ASSERT_EQ(keys.size(), 1u);
    EXPECT_EQ(keys[0].material, &testMaterial);
    EXPECT_EQ(keys[0].mesh, testMeshHandle);
    EXPECT_EQ(keys[0].materialIndex, testMaterial.GetGpuSceneMaterialIndex());
    const auto* entry = rs.GetMeshGPURegistry().Find(testMeshHandle);
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(keys[0].meshIndex, entry->gpuMeshIndex);

    rs.Shutdown();
    device->Shutdown();
}

// Per-view isolation: submissions targeting different view IDs should end up
// in disjoint batch-key sets, and BeginWorldDrawFrame should clear previous
// state.
TEST(RenderServicesWorldDrawBuilderTests, MultipleViews_ProduceIsolatedBatchKeys)
{
    auto device = MakeHeadlessDevice();
    if (!device)
    {
        GTEST_SKIP() << "No Vulkan device available";
    }

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material testMaterial = Material::TestFactory::Create(GUID::Generate(), "TestMaterial", 32u);
    Material::TestFactory::SetGraphicsPipelineId(testMaterial, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(testMaterial, 1u);
    Rendering::MeshGPUHandle testMeshHandle = RegisterTestMesh(rs);

    rs.BeginWorldDrawFrame();

    WorldSubmissionRecord recA{};
    recA.viewId        = 11u;
    recA.meshHandle    = testMeshHandle;
    recA.material      = &testMaterial;
    recA.instanceIndex = 1u;

    WorldSubmissionRecord recB{};
    recB.viewId        = 22u;
    recB.meshHandle    = testMeshHandle;
    recB.material      = &testMaterial;
    recB.instanceIndex = 2u;

    WorldSubmissionRecord records[2] = { recA, recB };
    rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(records, 2u));
    rs.BuildWorldBatchKeys();

    auto keysA = rs.GetEntityBatchKeys(recA.viewId);
    auto keysB = rs.GetEntityBatchKeys(recB.viewId);
    ASSERT_EQ(keysA.size(), 1u);
    ASSERT_EQ(keysB.size(), 1u);

    EXPECT_EQ(keysA[0].material, &testMaterial);
    EXPECT_EQ(keysB[0].material, &testMaterial);

    // Unused view should yield an empty span.
    auto keysNone = rs.GetEntityBatchKeys(9999u);
    EXPECT_TRUE(keysNone.empty());

    // A new frame should clear previous state.
    rs.BeginWorldDrawFrame();
    rs.BuildWorldBatchKeys();
    EXPECT_TRUE(rs.GetEntityBatchKeys(recA.viewId).empty());
    EXPECT_TRUE(rs.GetEntityBatchKeys(recB.viewId).empty());

    rs.Shutdown();
    device->Shutdown();
}

// Dedup behaviour: multiple submissions with the same (Material*, mesh) pair
// for a single view collapse into one BatchKey, while distinct materials each
// produce their own entry. An empty color-class map is the merge-OFF signal:
// driven through WorldDrawBuilder with one, every key keeps
// colorClassId == materialIndex.
TEST(RenderServicesWorldDrawBuilderTests, DedupAndDistinctMaterials_ProduceUniqueBatchKeys)
{
    auto device = MakeHeadlessDevice();
    if (!device)
    {
        GTEST_SKIP() << "No Vulkan device available";
    }

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material matA = Material::TestFactory::Create(GUID::Generate(), "MaterialA", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matA, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matA, 1u);
    Material matB = Material::TestFactory::Create(GUID::Generate(), "MaterialB", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matB, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matB, 2u);

    const uint32 viewId = 77u;
    Rendering::MeshGPUHandle testMeshHandle = RegisterTestMesh(rs);

    // Three submissions: two using matA (should dedup), one using matB.
    WorldSubmissionRecord records[3]{};
    records[0].viewId        = viewId;
    records[0].meshHandle    = testMeshHandle;
    records[0].material      = &matA;
    records[0].instanceIndex = 0u;

    records[1].viewId        = viewId;
    records[1].meshHandle    = testMeshHandle;
    records[1].material      = &matA;
    records[1].instanceIndex = 1u;

    records[2].viewId        = viewId;
    records[2].meshHandle    = testMeshHandle;
    records[2].material      = &matB;
    records[2].instanceIndex = 2u;

    rs.BeginWorldDrawFrame();
    rs.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(records, 3u));
    rs.BuildWorldBatchKeys();

    auto keys = rs.GetEntityBatchKeys(viewId);
    ASSERT_EQ(keys.size(), 2u);
    // The set must contain one entry per distinct material.
    bool sawA = false;
    bool sawB = false;
    for (const auto& key : keys)
    {
        if (key.material == &matA) sawA = true;
        if (key.material == &matB) sawB = true;
    }
    EXPECT_TRUE(sawA);
    EXPECT_TRUE(sawB);

    WorldDrawBuilder wdb(nullptr);
    wdb.BeginFrame();
    wdb.Submit(std::span<const WorldSubmissionRecord>(records, 3u));
    wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, kTestMaterialGeneration);
    const auto identityKeys = wdb.GetBatchKeys(viewId);
    ASSERT_EQ(identityKeys.size(), 2u);
    for (const auto& k : identityKeys)
        EXPECT_EQ(k.colorClassId, k.materialIndex) << "empty map = identity classId";

    rs.Shutdown();
    device->Shutdown();
}

// P2 color-class merge (driven directly through WorldDrawBuilder with an
// explicit map, independent of RenderServices' own map build): same-class
// materials on a mesh collapse to ONE key whose representative is
// the lowest materialIndex of the class, deterministically regardless of
// submission order; a different-class material keeps its own key.
TEST(RenderServicesWorldDrawBuilderTests, ColorClassMerge_DedupsByClassLowestMaterialRepresentative)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);

    Material matA = Material::TestFactory::Create(GUID::Generate(), "MatA", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matA, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matA, 5u);
    Material matB = Material::TestFactory::Create(GUID::Generate(), "MatB", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matB, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matB, 2u);
    Material matC = Material::TestFactory::Create(GUID::Generate(), "MatC", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matC, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matC, 9u);

    // Map: matA(5) + matB(2) share color class C0; matC(9) keeps identity.
    const uint32_t C0 = Rendering::GPUDrawStreamBuilder::kColorClassBase;
    std::vector<uint32_t> map(10u);
    for (uint32_t i = 0; i < map.size(); ++i)
        map[i] = i;
    map[5] = C0;
    map[2] = C0;

    const uint32 viewId = 3u;
    // Submit out of materialIndex order to prove the representative is chosen by
    // the sort, not by submission order.
    WorldSubmissionRecord recs[3]{};
    recs[0].viewId = viewId; recs[0].meshHandle = mesh; recs[0].material = &matA;
    recs[1].viewId = viewId; recs[1].meshHandle = mesh; recs[1].material = &matC;
    recs[2].viewId = viewId; recs[2].meshHandle = mesh; recs[2].material = &matB;

    WorldDrawBuilder wdb(nullptr);
    wdb.BeginFrame();
    wdb.Submit(std::span<const WorldSubmissionRecord>(recs, 3u));
    wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), map, kTestMaterialGeneration);

    auto keys = wdb.GetBatchKeys(viewId);
    ASSERT_EQ(keys.size(), 2u);

    const WorldDrawBuilder::BatchKey* mergedKey = nullptr;
    const WorldDrawBuilder::BatchKey* identityKey = nullptr;
    for (const auto& k : keys)
        (k.colorClassId == C0 ? mergedKey : identityKey) = &k;
    ASSERT_NE(mergedKey, nullptr);
    ASSERT_NE(identityKey, nullptr);

    // Merged class C0: representative is the LOWEST materialIndex (matB = 2).
    EXPECT_EQ(mergedKey->colorClassId, C0);
    EXPECT_EQ(mergedKey->materialIndex, 2u);
    EXPECT_EQ(mergedKey->material, &matB);
    // matC keeps identity (colorClassId == materialIndex).
    EXPECT_EQ(identityKey->colorClassId, 9u);
    EXPECT_EQ(identityKey->materialIndex, 9u);
    EXPECT_EQ(identityKey->material, &matC);

    rs.Shutdown();
    device->Shutdown();
}

// --- Compatibility profile: CpuDrawStreamBuilder ---
//
// A device without buffer_device_address cannot reach the GPU scatter's
// indirection buffer, so the visible set, the batch keying and the run splits
// are all resolved on the CPU. These pin the three things the recorders depend
// on: run coalescing (consecutive GPUScene indices become ONE instanced draw),
// the frustum cull, and the caster/camera set split.
namespace
{

// Identity view-proj: the frustum is the box x,y in [-1,1], z in [0,1] (the
// engine's reverse-Z clip volume), so a test instance's visibility is decided
// by its world-space bounding centre alone.
Rendering::CameraData MakeIdentityFrustumCamera()
{
    Rendering::CameraData cam{};
    cam.view = Mathematics::Matrix4x4::Identity();
    cam.proj = Mathematics::Matrix4x4::Identity();
    cam.viewProj = Mathematics::Matrix4x4::Identity();
    cam.viewRel = Mathematics::Matrix4x4::Identity();
    cam.viewProjRel = Mathematics::Matrix4x4::Identity();
    cam.cameraPos.w = 0.0f;
    return cam;
}

// A zero-radius instance at `center`. Zero radius keeps TestSphereFrustum's
// 1.5x edge inflation out of the expectations.
uint32_t AddPointInstance(Rendering::GPUScene& scene, float x, float y, float z)
{
    Rendering::GPUInstance inst{};
    inst.boundingCenter = Rendering::Vector3(x, y, z);
    inst.boundingRadius = 0.0f;
    return scene.AddInstance(inst);
}

WorldSubmissionRecord MakeRecord(uint32 viewId, Rendering::MeshGPUHandle mesh,
                                 const Material& material, uint32_t instanceIndex, uint32 flags)
{
    WorldSubmissionRecord rec{};
    rec.viewId = viewId;
    rec.meshHandle = mesh;
    rec.material = &material;
    rec.instanceIndex = instanceIndex;
    rec.flags = flags;
    return rec;
}

} // namespace

// One batch is one instanced draw however its GPUScene indices are spread: a
// gap in the indices, or an out-of-order submission, must not split it. The
// visible instances land contiguously in the view's index list, in GPUScene
// order, each once — a duplicate submission would otherwise draw twice.
TEST(RenderServicesWorldDrawBuilderTests, CpuDrawStream_ListsOneBatchAsOneDrawWhateverTheGaps)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    Rendering::GPUScene* scene = rs.GetGPUScene();
    ASSERT_NE(scene, nullptr);

    Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const auto* entry = rs.GetMeshGPURegistry().Find(mesh);
    ASSERT_NE(entry, nullptr);

    Material mat = Material::TestFactory::Create(GUID::Generate(), "Mat", 32u);
    Material::TestFactory::SetGraphicsPipelineId(mat, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(mat, 5u);

    // Five in-frustum instances. The scene may already hold instances from
    // RenderServices' own initialization, so capture the indices it hands back
    // rather than assuming they start at zero.
    std::vector<uint32_t> idx;
    for (int i = 0; i < 5; ++i)
        idx.push_back(AddPointInstance(*scene, 0.0f, 0.0f, 0.5f));
    ASSERT_EQ(idx[4], idx[0] + 4u) << "GPUScene handed out non-consecutive indices";

    const CameraId camId = rs.Views().AllocateCamera("cam");
    rs.Views().SetCameraData(camId, ::GameEngine::Tests::TestCameraWithEye(MakeIdentityFrustumCamera()), {0.1f, 1000.0f});
    const ViewId viewId = rs.Views().AllocateView("view", camId);

    // Submitted deliberately out of order, with a hole at idx[2] and idx[0]
    // submitted twice.
    const WorldSubmissionRecord recs[] = {
        MakeRecord(viewId, mesh, mat, idx[3], 0u),
        MakeRecord(viewId, mesh, mat, idx[0], 0u),
        MakeRecord(viewId, mesh, mat, idx[4], 0u),
        MakeRecord(viewId, mesh, mat, idx[1], 0u),
        MakeRecord(viewId, mesh, mat, idx[0], 0u),
    };

    WorldDrawBuilder wdb(nullptr);
    wdb.BeginFrame();
    wdb.Submit(std::span<const WorldSubmissionRecord>(recs, 5u));
    wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, kTestMaterialGeneration);

    CpuDrawStreamBuilder cds;
    cds.Build(wdb, rs.GetMeshGPURegistry(), *scene, rs.Views(), nullptr);

    const CpuDrawStreamBuilder::InstanceList batch = cds.GetInstances(
        viewId, 5u, entry->gpuMeshIndex, CpuDrawStreamBuilder::InstanceSet::Camera);
    ASSERT_EQ(batch.Count, 4u) << "one draw over idx0, idx1, idx3, idx4";
    EXPECT_EQ(cds.GetStats().CameraBatches, 1u);
    const std::span<const uint32_t> list = cds.GetIndexList(viewId);
    ASSERT_GE(list.size(), batch.First + batch.Count);
    const std::vector<uint32_t> drawn(list.begin() + batch.First,
                                      list.begin() + batch.First + batch.Count);
    EXPECT_EQ(drawn, (std::vector<uint32_t>{idx[0], idx[1], idx[3], idx[4]}));

    // A batch key that was never submitted draws nothing.
    EXPECT_EQ(cds.GetInstances(viewId, 9u, entry->gpuMeshIndex,
                               CpuDrawStreamBuilder::InstanceSet::Camera).Count, 0u);

    rs.Shutdown();
    device->Shutdown();
}

// The frustum cull removes instances from the CAMERA set only. A caster
// outside the camera frustum still casts into it, so the shadow set keeps it —
// and a non-caster never reaches the shadow set at all. A shadows-only caster
// is in the shadow set and never in the camera set.
TEST(RenderServicesWorldDrawBuilderTests, CpuDrawStream_CullsCameraSetButKeepsOffscreenCasters)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    Rendering::GPUScene* scene = rs.GetGPUScene();
    ASSERT_NE(scene, nullptr);

    Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const auto* entry = rs.GetMeshGPURegistry().Find(mesh);
    ASSERT_NE(entry, nullptr);

    Material mat = Material::TestFactory::Create(GUID::Generate(), "Mat", 32u);
    Material::TestFactory::SetGraphicsPipelineId(mat, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(mat, 7u);

    const uint32_t inFrustumCaster = AddPointInstance(*scene, 0.0f, 0.0f, 0.5f);
    const uint32_t offscreenCaster = AddPointInstance(*scene, 100.0f, 0.0f, 0.5f);
    const uint32_t inFrustumNonCaster = AddPointInstance(*scene, 0.5f, 0.5f, 0.5f);
    const uint32_t inFrustumShadowsOnly = AddPointInstance(*scene, -0.5f, 0.0f, 0.5f);

    const CameraId camId = rs.Views().AllocateCamera("cam");
    rs.Views().SetCameraData(camId, ::GameEngine::Tests::TestCameraWithEye(MakeIdentityFrustumCamera()), {0.1f, 1000.0f});
    const ViewId viewId = rs.Views().AllocateView("view", camId);

    const WorldSubmissionRecord recs[] = {
        MakeRecord(viewId, mesh, mat, inFrustumCaster, kSubmissionFlagCastShadows),
        MakeRecord(viewId, mesh, mat, offscreenCaster, kSubmissionFlagCastShadows),
        MakeRecord(viewId, mesh, mat, inFrustumNonCaster, 0u),
        MakeRecord(viewId, mesh, mat, inFrustumShadowsOnly,
                   kSubmissionFlagCastShadows | kSubmissionFlagShadowsOnly),
    };

    WorldDrawBuilder wdb(nullptr);
    wdb.BeginFrame();
    wdb.Submit(std::span<const WorldSubmissionRecord>(recs, 4u));
    wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, kTestMaterialGeneration);

    CpuDrawStreamBuilder cds;
    cds.Build(wdb, rs.GetMeshGPURegistry(), *scene, rs.Views(), nullptr);

    // Camera set: the in-frustum caster and non-caster; the offscreen caster is
    // culled and the shadows-only caster draws in no color pass.
    const CpuDrawStreamBuilder::InstanceList camera = cds.GetInstances(
        viewId, 7u, entry->gpuMeshIndex, CpuDrawStreamBuilder::InstanceSet::Camera);
    ASSERT_EQ(camera.Count, 2u) << "the offscreen and the shadows-only instances must be culled";
    EXPECT_EQ(cds.GetStats().CameraVisible, 2u);
    const std::span<const uint32_t> list = cds.GetIndexList(viewId);
    ASSERT_GE(list.size(), camera.First + camera.Count);
    EXPECT_EQ(list[camera.First], inFrustumCaster);
    EXPECT_EQ(list[camera.First + 1u], inFrustumNonCaster);

    // Shadow set: the three casters, including the offscreen one; the
    // non-caster is absent.
    const CpuDrawStreamBuilder::InstanceList shadow = cds.GetInstances(
        viewId, 7u, entry->gpuMeshIndex, CpuDrawStreamBuilder::InstanceSet::ShadowCasters);
    ASSERT_EQ(shadow.Count, 3u) << "every caster draws, camera-culled or not";
    ASSERT_GE(list.size(), shadow.First + shadow.Count);
    EXPECT_EQ(list[shadow.First], inFrustumCaster);
    EXPECT_EQ(list[shadow.First + 1u], offscreenCaster);
    EXPECT_EQ(list[shadow.First + 2u], inFrustumShadowsOnly);
    EXPECT_EQ(cds.GetStats().ShadowCasters, 3u);

    rs.Shutdown();
    device->Shutdown();
}

// The compatibility draw stream of the editor Scene View leaves out what its eye hides, from the
// camera set and the shadow set alike; a Game view over the same camera keeps the hidden caster in
// both.
TEST(RenderServicesWorldDrawBuilderTests, CpuDrawStream_TheSceneViewLeavesOutWhatItsEyeHides)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    Rendering::GPUScene* scene = rs.GetGPUScene();
    ASSERT_NE(scene, nullptr);

    Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const auto* entry = rs.GetMeshGPURegistry().Find(mesh);
    ASSERT_NE(entry, nullptr);

    Material mat = Material::TestFactory::Create(GUID::Generate(), "Mat", 32u);
    Material::TestFactory::SetGraphicsPipelineId(mat, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(mat, 7u);

    const uint32_t shown = AddPointInstance(*scene, 0.0f, 0.0f, 0.5f);
    const uint32_t hidden = AddPointInstance(*scene, 0.5f, 0.0f, 0.5f);

    const CameraId camId = rs.Views().AllocateCamera("cam");
    rs.Views().SetCameraData(camId, ::GameEngine::Tests::TestCameraWithEye(MakeIdentityFrustumCamera()), {0.1f, 1000.0f});
    const ViewId sceneView = rs.Views().AllocateView("scene", camId, Rendering::ViewPurpose::EditorScene);
    const ViewId gameView = rs.Views().AllocateView("game", camId, Rendering::ViewPurpose::Game);

    constexpr uint32_t kHiddenCaster = kSubmissionFlagCastShadows | Rendering::kInstanceFlagEditorHidden;
    const WorldSubmissionRecord recs[] = {
        MakeRecord(sceneView, mesh, mat, shown, kSubmissionFlagCastShadows),
        MakeRecord(sceneView, mesh, mat, hidden, kHiddenCaster),
        MakeRecord(gameView, mesh, mat, shown, kSubmissionFlagCastShadows),
        MakeRecord(gameView, mesh, mat, hidden, kHiddenCaster),
    };

    WorldDrawBuilder wdb(nullptr);
    wdb.BeginFrame();
    wdb.Submit(std::span<const WorldSubmissionRecord>(recs, 4u));
    wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, kTestMaterialGeneration);

    CpuDrawStreamBuilder cds;
    cds.Build(wdb, rs.GetMeshGPURegistry(), *scene, rs.Views(), nullptr);

    using Set = CpuDrawStreamBuilder::InstanceSet;
    for (const Set set : {Set::Camera, Set::ShadowCasters})
    {
        SCOPED_TRACE(set == Set::Camera ? "camera set" : "shadow set");
        const auto sceneList = cds.GetInstances(sceneView, 7u, entry->gpuMeshIndex, set);
        ASSERT_EQ(sceneList.Count, 1u) << "the Scene View leaves the hidden instance out";
        EXPECT_EQ(cds.GetIndexList(sceneView)[sceneList.First], shown);
        EXPECT_EQ(cds.GetInstances(gameView, 7u, entry->gpuMeshIndex, set).Count, 2u)
            << "the Game View keeps it";
    }

    rs.Shutdown();
    device->Shutdown();
}

// Different materials over one mesh stay separate batches (the compat profile
// turns the colour-class merge off, so colorClassId == materialIndex), and a
// frame with no submissions clears the lists rather than replaying the last.
TEST(RenderServicesWorldDrawBuilderTests, CpuDrawStream_KeysPerMaterialAndClearsBetweenFrames)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    Rendering::GPUScene* scene = rs.GetGPUScene();
    ASSERT_NE(scene, nullptr);

    Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const auto* entry = rs.GetMeshGPURegistry().Find(mesh);
    ASSERT_NE(entry, nullptr);

    Material matA = Material::TestFactory::Create(GUID::Generate(), "MatA", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matA, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matA, 5u);
    Material matB = Material::TestFactory::Create(GUID::Generate(), "MatB", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matB, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matB, 2u);

    // Adjacent indices under DIFFERENT materials must not merge into one draw.
    const uint32_t instA = AddPointInstance(*scene, 0.0f, 0.0f, 0.5f);
    const uint32_t instB = AddPointInstance(*scene, 0.0f, 0.0f, 0.5f);
    ASSERT_EQ(instB, instA + 1u);

    const CameraId camId = rs.Views().AllocateCamera("cam");
    rs.Views().SetCameraData(camId, ::GameEngine::Tests::TestCameraWithEye(MakeIdentityFrustumCamera()), {0.1f, 1000.0f});
    const ViewId viewId = rs.Views().AllocateView("view", camId);

    const WorldSubmissionRecord recs[] = {
        MakeRecord(viewId, mesh, matA, instA, 0u),
        MakeRecord(viewId, mesh, matB, instB, 0u),
    };

    WorldDrawBuilder wdb(nullptr);
    wdb.BeginFrame();
    wdb.Submit(std::span<const WorldSubmissionRecord>(recs, 2u));
    wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, kTestMaterialGeneration);

    CpuDrawStreamBuilder cds;
    cds.Build(wdb, rs.GetMeshGPURegistry(), *scene, rs.Views(), nullptr);

    const std::span<const uint32_t> list = cds.GetIndexList(viewId);
    const CpuDrawStreamBuilder::InstanceList a = cds.GetInstances(
        viewId, 5u, entry->gpuMeshIndex, CpuDrawStreamBuilder::InstanceSet::Camera);
    ASSERT_EQ(a.Count, 1u);
    ASSERT_LT(a.First, list.size());
    EXPECT_EQ(list[a.First], instA);

    const CpuDrawStreamBuilder::InstanceList b = cds.GetInstances(
        viewId, 2u, entry->gpuMeshIndex, CpuDrawStreamBuilder::InstanceSet::Camera);
    ASSERT_EQ(b.Count, 1u);
    ASSERT_LT(b.First, list.size());
    EXPECT_EQ(list[b.First], instB);
    EXPECT_EQ(cds.GetStats().CameraBatches, 2u);

    wdb.BeginFrame();
    wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, kTestMaterialGeneration);
    cds.Build(wdb, rs.GetMeshGPURegistry(), *scene, rs.Views(), nullptr);
    EXPECT_EQ(cds.GetInstances(viewId, 5u, entry->gpuMeshIndex,
                               CpuDrawStreamBuilder::InstanceSet::Camera).Count, 0u);
    EXPECT_TRUE(cds.GetIndexList(viewId).empty());
    EXPECT_EQ(cds.GetStats().CameraBatches, 0u);
    rs.Shutdown();
    device->Shutdown();
}

// The compat tier builds the lists every frame. A warm build of the same scene
// reuses the storage of the last one: it asks for no memory, however many
// batches the view has.
TEST(RenderServicesWorldDrawBuilderTests, CpuDrawStream_AWarmBuildAsksForNoMemory)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    Rendering::GPUScene* scene = rs.GetGPUScene();
    ASSERT_NE(scene, nullptr);

    Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const auto* entry = rs.GetMeshGPURegistry().Find(mesh);
    ASSERT_NE(entry, nullptr);

    Material matA = Material::TestFactory::Create(GUID::Generate(), "MatA", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matA, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matA, 5u);
    Material matB = Material::TestFactory::Create(GUID::Generate(), "MatB", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matB, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matB, 2u);

    const uint32_t instA = AddPointInstance(*scene, 0.0f, 0.0f, 0.5f);
    const uint32_t instB = AddPointInstance(*scene, 0.0f, 0.0f, 0.5f);

    const CameraId camId = rs.Views().AllocateCamera("cam");
    rs.Views().SetCameraData(camId, ::GameEngine::Tests::TestCameraWithEye(MakeIdentityFrustumCamera()), {0.1f, 1000.0f});
    const ViewId viewId = rs.Views().AllocateView("view", camId);

    const WorldSubmissionRecord recs[] = {
        MakeRecord(viewId, mesh, matA, instA, 0u),
        MakeRecord(viewId, mesh, matB, instB, 0u),
    };

    WorldDrawBuilder wdb(nullptr);
    wdb.BeginFrame();
    wdb.Submit(std::span<const WorldSubmissionRecord>(recs, 2u));
    wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, kTestMaterialGeneration);

    CpuDrawStreamBuilder cds;
    cds.Build(wdb, rs.GetMeshGPURegistry(), *scene, rs.Views(), nullptr);
    ASSERT_EQ(cds.GetStats().CameraBatches, 2u);

    uint64_t allocations = 0;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        cds.Build(wdb, rs.GetMeshGPURegistry(), *scene, rs.Views(), nullptr);
        allocations = scope.Count();
    }
    EXPECT_EQ(allocations, 0u);
    EXPECT_EQ(cds.GetStats().CameraBatches, 2u);
    EXPECT_EQ(cds.GetInstances(viewId, 2u, entry->gpuMeshIndex,
                               CpuDrawStreamBuilder::InstanceSet::Camera).Count, 1u);
    EXPECT_EQ(cds.GetInstances(viewId, 5u, entry->gpuMeshIndex,
                               CpuDrawStreamBuilder::InstanceSet::Camera).Count, 1u);
    EXPECT_EQ(cds.GetInstances(viewId, 3u, entry->gpuMeshIndex,
                               CpuDrawStreamBuilder::InstanceSet::Camera).Count, 0u);
    rs.Shutdown();
    device->Shutdown();
}

// The cull fans out over a thread pool above 512 submissions, one range per
// chunk. Every chunk must write exactly its own candidate slots, so a pooled
// build lists the same instances, in the same order, as a serial one: a range
// that indexed from its own start, or offset its slots twice, would leave or
// clobber another chunk's candidates and only show with a pool.
TEST(RenderServicesWorldDrawBuilderTests, CpuDrawStream_PooledCullMatchesSerial)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    Rendering::GPUScene* scene = rs.GetGPUScene();
    ASSERT_NE(scene, nullptr);

    Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const auto* entry = rs.GetMeshGPURegistry().Find(mesh);
    ASSERT_NE(entry, nullptr);

    constexpr uint32_t kMaterialIndexA = 3u;
    constexpr uint32_t kMaterialIndexB = 4u;
    Material matA = Material::TestFactory::Create(GUID::Generate(), "MatA", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matA, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matA, kMaterialIndexA);
    Material matB = Material::TestFactory::Create(GUID::Generate(), "MatB", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matB, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matB, kMaterialIndexB);
    // No pipeline: every submission under it resolves to nothing.
    Material unready = Material::TestFactory::Create(GUID::Generate(), "Unready", 32u);

    const CameraId camId = rs.Views().AllocateCamera("cam");
    rs.Views().SetCameraData(camId, ::GameEngine::Tests::TestCameraWithEye(MakeIdentityFrustumCamera()), {0.1f, 1000.0f});
    const ViewId viewId = rs.Views().AllocateView("view", camId);

    // Points spread across x in [-2, 2): about half inside the identity
    // frustum, so every chunk holds both visible and culled instances.
    constexpr uint32_t kSubmissions = 2000u;
    std::vector<WorldSubmissionRecord> recs;
    recs.reserve(kSubmissions);
    for (uint32_t i = 0; i < kSubmissions; ++i)
    {
        const float x = -2.0f + 4.0f * static_cast<float>((i * 37u) % kSubmissions) / kSubmissions;
        const uint32_t inst = AddPointInstance(*scene, x, 0.0f, 0.5f);
        const Material& mat = (i % 11u == 0u) ? unready : ((i % 3u == 0u) ? matB : matA);
        const uint32 flags = (i % 2u == 0u) ? kSubmissionFlagCastShadows : 0u;
        recs.push_back(MakeRecord(viewId, mesh, mat, inst, flags));
    }

    WorldDrawBuilder wdb(nullptr);
    wdb.BeginFrame();
    wdb.Submit(std::span<const WorldSubmissionRecord>(recs));
    wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, kTestMaterialGeneration);

    CpuDrawStreamBuilder serial;
    serial.Build(wdb, rs.GetMeshGPURegistry(), *scene, rs.Views(), nullptr);
    JobSystem::WorkStealingThreadPool pool(3);
    CpuDrawStreamBuilder pooled;
    pooled.Build(wdb, rs.GetMeshGPURegistry(), *scene, rs.Views(), &pool);

    const std::span<const uint32_t> serialList = serial.GetIndexList(viewId);
    const std::span<const uint32_t> pooledList = pooled.GetIndexList(viewId);
    ASSERT_FALSE(serialList.empty());
    EXPECT_TRUE(std::equal(serialList.begin(), serialList.end(), pooledList.begin(), pooledList.end()))
        << "serial lists " << serialList.size() << " instances, pooled " << pooledList.size();

    for (const uint32_t materialIndex : {kMaterialIndexA, kMaterialIndexB})
    {
        for (const auto set : {CpuDrawStreamBuilder::InstanceSet::Camera,
                               CpuDrawStreamBuilder::InstanceSet::ShadowCasters})
        {
            const auto s = serial.GetInstances(viewId, materialIndex, entry->gpuMeshIndex, set);
            const auto p = pooled.GetInstances(viewId, materialIndex, entry->gpuMeshIndex, set);
            EXPECT_GT(s.Count, 0u) << "material " << materialIndex;
            EXPECT_EQ(s.First, p.First) << "material " << materialIndex;
            EXPECT_EQ(s.Count, p.Count) << "material " << materialIndex;
        }
    }
    EXPECT_EQ(serial.GetStats().Candidates, pooled.GetStats().Candidates);
    EXPECT_EQ(serial.GetStats().CameraVisible, pooled.GetStats().CameraVisible);
    EXPECT_EQ(serial.GetStats().ShadowCasters, pooled.GetStats().ShadowCasters);
    EXPECT_LT(serial.GetStats().CameraVisible, serial.GetStats().Candidates)
        << "the cull must reject some instances for the comparison to cover it";

    rs.Shutdown();
    device->Shutdown();
}

// The glass tint cascade keys on a transmissive caster: the builder reads the tint caster span, so the answer
// has the staleness of the batch keys. Each case submits one record of one mesh with its material and its
// cast-shadows bit (WorldSubmissionRecord::flags bit 0).
TEST(RenderServicesWorldDrawBuilderTests, TransmissiveCasterPredicateFollowsTheCastShadowsBit)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);

    Material glass = Material::TestFactory::Create(GUID::Generate(), "Glass", 32u);
    Material::TestFactory::SetGraphicsPipelineId(glass, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(glass, 1u);
    Rendering::ShaderVariantKey glassKey{};
    glassKey.materialKeywords = Rendering::MaterialKeyword::Transmission;
    Material::TestFactory::SetVariantKey(glass, glassKey);

    Material opaque = Material::TestFactory::Create(GUID::Generate(), "Opaque", 32u);
    Material::TestFactory::SetGraphicsPipelineId(opaque, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(opaque, 2u);

    const uint32 viewId = 11u;

    auto submitOne = [&](WorldDrawBuilder& wdb, const Material& mat, uint32 flags)
    {
        WorldSubmissionRecord rec{};
        rec.viewId = viewId;
        rec.meshHandle = mesh;
        rec.material = &mat;
        rec.flags = flags;
        wdb.BeginFrame();
        wdb.Submit(std::span<const WorldSubmissionRecord>(&rec, 1u));
        wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, kTestMaterialGeneration);
    };

    // Transmissive but NOT a caster: the batch key still exists (the colour pass
    // needs it), the tint predicate is false.
    {
        WorldDrawBuilder wdb(nullptr);
        submitOne(wdb, glass, 0u);
        EXPECT_EQ(wdb.GetBatchKeys(viewId).size(), 1u);
        EXPECT_FALSE(wdb.HasTransmissiveCasterSubmissions(viewId));
        EXPECT_FALSE(wdb.HasShadowCastingSubmissions(viewId));
    }

    // Transmissive AND a caster: the only combination the tint cascade can draw.
    {
        WorldDrawBuilder wdb(nullptr);
        submitOne(wdb, glass, 1u);
        EXPECT_EQ(wdb.GetBatchKeys(viewId).size(), 1u);
        EXPECT_TRUE(wdb.HasTransmissiveCasterSubmissions(viewId));
    }

    // Opaque caster: a shadow caster, but nothing the tint pass would ever draw.
    {
        WorldDrawBuilder wdb(nullptr);
        submitOne(wdb, opaque, 1u);
        EXPECT_TRUE(wdb.HasShadowCastingSubmissions(viewId));
        EXPECT_FALSE(wdb.HasTransmissiveCasterSubmissions(viewId));
    }

    // Blend glass caster: the tint pass skips Blend (FilterDepthPassMaterial), so it declares no tint pass.
    {
        Material blendGlass = Material::TestFactory::Create(GUID::Generate(), "BlendGlass", 32u);
        Material::TestFactory::SetGraphicsPipelineId(blendGlass, Rendering::GraphicsPipelineId{1u});
        Material::TestFactory::SetGpuSceneMaterialIndex(blendGlass, 3u);
        Material::TestFactory::SetVariantKey(blendGlass, glassKey);
        Material::TestFactory::SetAlphaMode(blendGlass, MaterialAlphaMode::Blend);
        WorldDrawBuilder wdb(nullptr);
        submitOne(wdb, blendGlass, 1u);
        EXPECT_EQ(wdb.GetBatchKeys(viewId).size(), 1u);
        EXPECT_FALSE(wdb.HasTransmissiveCasterSubmissions(viewId));
    }

    // Glass without a shadow must not fill the bounded list. Duplicate caster
    // slots survive for patch removals. Overflow still falls back to drawing.
    {
        WorldDrawBuilder wdb(nullptr);
        std::array<WorldSubmissionRecord, WorldDrawBuilder::kMaxTintCandidates + 1> records{};
        for (auto& record : records)
        {
            record.viewId = viewId;
            record.meshHandle = mesh;
            record.material = &glass;
            record.instanceIndex = 7u;
            record.flags = 0u;
        }
        records[1].instanceIndex = 5u;
        for (size_t i = 0; i < 3; ++i)
            records[i].flags = kSubmissionFlagCastShadows;
        wdb.BeginFrame();
        wdb.Submit(records);
        wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), {}, kTestMaterialGeneration);
        const std::array<uint32_t, 3> expected{5u, 7u, 7u};
        EXPECT_TRUE(std::ranges::equal(wdb.GetTintCandidates(viewId), expected));
        EXPECT_TRUE(wdb.GetTintCandidates(viewId + 1u).empty());
        for (auto& record : records)
            record.flags = kSubmissionFlagCastShadows;
        wdb.BeginFrame();
        wdb.Submit(records);
        wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), {}, kTestMaterialGeneration);
        EXPECT_TRUE(wdb.GetTintCandidates(viewId).empty());
        EXPECT_TRUE(wdb.HasTransmissiveCasterSubmissions(viewId));
        submitOne(wdb, glass, 1u);
        EXPECT_EQ(wdb.GetTintCandidates(viewId).size(), 1u);
    }

    // A view nobody submitted to answers false rather than inheriting another's.
    {
        WorldDrawBuilder wdb(nullptr);
        submitOne(wdb, glass, 1u);
        EXPECT_TRUE(wdb.HasTransmissiveCasterSubmissions(viewId));
        EXPECT_FALSE(wdb.HasTransmissiveCasterSubmissions(viewId + 1u));
    }

    // BeginFrame drops last frame's answer: a view that stops submitting must not
    // keep a stale true and keep a 64 MiB tint array alive forever.
    {
        WorldDrawBuilder wdb(nullptr);
        submitOne(wdb, glass, 1u);
        ASSERT_TRUE(wdb.HasTransmissiveCasterSubmissions(viewId));
        wdb.BeginFrame();
        EXPECT_FALSE(wdb.HasTransmissiveCasterSubmissions(viewId))
            << "the flag must reset with the batch keys it was derived alongside";
    }

    // ClearView drops it too (the editor one-shot/thumbnail path).
    {
        WorldDrawBuilder wdb(nullptr);
        submitOne(wdb, glass, 1u);
        ASSERT_TRUE(wdb.HasTransmissiveCasterSubmissions(viewId));
        wdb.ClearView(viewId);
        EXPECT_FALSE(wdb.HasTransmissiveCasterSubmissions(viewId));
    }

    // The shadow-caster flag is per view and resets with the keys it was derived
    // alongside, like the transmissive one.
    {
        WorldDrawBuilder wdb(nullptr);
        submitOne(wdb, opaque, 1u);
        ASSERT_TRUE(wdb.HasShadowCastingSubmissions(viewId));
        EXPECT_FALSE(wdb.HasShadowCastingSubmissions(viewId + 1u));
        wdb.BeginFrame();
        EXPECT_FALSE(wdb.HasShadowCastingSubmissions(viewId));
        submitOne(wdb, opaque, 1u);
        ASSERT_TRUE(wdb.HasShadowCastingSubmissions(viewId));
        wdb.ClearView(viewId);
        EXPECT_FALSE(wdb.HasShadowCastingSubmissions(viewId));
    }
    rs.Shutdown();
    device->Shutdown();
}

// A modifier whose declared envelope resolved to 0 m at the frame's snapshot
// draws like rigid geometry: shared depth, no census entry, no deformer lane.
TEST(RenderServicesWorldDrawBuilderTests, AZeroEnvelopeCasterIsNotADeformingCaster)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);

    Material still = Material::TestFactory::Create(GUID::Generate(), "StillWind", 32u);
    Material::TestFactory::SetGraphicsPipelineId(still, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(still, 4u);
    Rendering::ShaderVariantKey key{};
    key.materialKeywords = Rendering::MaterialKeyword::HasVertexMod;
    Material::TestFactory::SetVariantKey(still, key);
    Material::TestFactory::SetHasZeroDeformationEnvelope(still, true);
    EXPECT_EQ(ClassifyMaterialDepthClass(still), Rendering::MaterialDepthClass::EligibleSingleSided);
    EXPECT_FALSE(SupportsDeformationMotion(still));

    const uint32 viewId = 11u;
    WorldSubmissionRecord rec{};
    rec.viewId = viewId;
    rec.meshHandle = mesh;
    rec.material = &still;
    rec.flags = kSubmissionFlagCastShadows;
    WorldDrawBuilder wdb(nullptr);
    wdb.BeginFrame();
    wdb.Submit(std::span<const WorldSubmissionRecord>(&rec, 1u));
    wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, kTestMaterialGeneration);
    EXPECT_EQ(wdb.GetBatchKeys(viewId).size(), 1u);
    EXPECT_FALSE(wdb.HasAnimatedVertexModifierCasterSubmissions(viewId));
    EXPECT_FALSE(wdb.HasAnimatedVertexModifierSubmissions(viewId));
    EXPECT_TRUE(wdb.GetBatchKeys(viewId, WorldDrawBuilder::KeySpan::Deforming).empty());

    // The same material without the snapshot is today's deforming caster.
    Material::TestFactory::SetHasZeroDeformationEnvelope(still, false);
    EXPECT_EQ(ClassifyMaterialDepthClass(still), Rendering::MaterialDepthClass::MaterialDependent);
    wdb.BeginFrame();
    wdb.Submit(std::span<const WorldSubmissionRecord>(&rec, 1u));
    wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, kTestMaterialGeneration);
    EXPECT_TRUE(wdb.HasAnimatedVertexModifierCasterSubmissions(viewId));
    EXPECT_EQ(wdb.GetBatchKeys(viewId, WorldDrawBuilder::KeySpan::Deforming).size(), 1u);
    rs.Shutdown();
    device->Shutdown();
}

// The deforming subset is derived from the same submissions, in the same pass,
// as the batch keys — so the producer records exactly the keys the view has and
// a view with no deforming material costs one predicate per key and no work.
TEST(RenderServicesWorldDrawBuilderTests, DeformingSubsetNamesOnlyTheLaneMembers)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);

    auto makeMaterial = [](uint32_t index, Rendering::MaterialKeyword keywords)
    {
        Material mat = Material::TestFactory::Create(GUID::Generate(), "Mat", 32u);
        Material::TestFactory::SetGraphicsPipelineId(mat, Rendering::GraphicsPipelineId{1u});
        Material::TestFactory::SetGpuSceneMaterialIndex(mat, index);
        Rendering::ShaderVariantKey key{};
        key.materialKeywords = keywords;
        Material::TestFactory::SetVariantKey(mat, key);
        return mat;
    };

    Material wind = makeMaterial(4u, Rendering::MaterialKeyword::HasVertexMod);
    Material rigid = makeMaterial(6u, Rendering::MaterialKeyword::None);
    Material terrain = makeMaterial(8u, Rendering::MaterialKeyword::HasVertexOutputMod |
                                            Rendering::MaterialKeyword::CustomVertexShader);

    const uint32 viewId = 11u;
    WorldSubmissionRecord recs[3]{};
    recs[0].viewId = viewId; recs[0].meshHandle = mesh; recs[0].material = &wind;
    recs[1].viewId = viewId; recs[1].meshHandle = mesh; recs[1].material = &rigid;
    recs[2].viewId = viewId; recs[2].meshHandle = mesh; recs[2].material = &terrain;

    WorldDrawBuilder wdb(nullptr);
    wdb.BeginFrame();
    wdb.Submit(std::span<const WorldSubmissionRecord>(recs, 3u));
    wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, kTestMaterialGeneration);

    EXPECT_EQ(wdb.GetBatchKeys(viewId).size(), 3u);
    const auto deforming = wdb.GetBatchKeys(viewId, WorldDrawBuilder::KeySpan::Deforming);
    ASSERT_EQ(deforming.size(), 1u) << "only the simple-modifier material is in the lane";
    EXPECT_EQ(deforming[0].material, &wind);
    EXPECT_EQ(deforming[0].materialIndex, 4u);

    // It resets with the keys it was derived alongside, and with the view.
    wdb.BeginFrame();
    EXPECT_TRUE(wdb.GetBatchKeys(viewId, WorldDrawBuilder::KeySpan::Deforming).empty());
    wdb.Submit(std::span<const WorldSubmissionRecord>(recs, 3u));
    wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, kTestMaterialGeneration);
    ASSERT_EQ(wdb.GetBatchKeys(viewId, WorldDrawBuilder::KeySpan::Deforming).size(), 1u);
    wdb.ClearView(viewId);
    EXPECT_TRUE(wdb.GetBatchKeys(viewId, WorldDrawBuilder::KeySpan::Deforming).empty());

    rs.Shutdown();
    device->Shutdown();
}

// Each worker keeps its own buffer from frame to frame. Next frame worker B
// submits first; if it took over a buffer A had used, A would write into B's and
// the merge would return the frame's records in plain submission order.
TEST(RenderServicesWorldDrawBuilderTests, SubmitBufferIsPerWorkerAcrossFrames)
{
    TwoWorkerSubmitters workers;
    const size_t a = workers.A.WorkerId();
    const size_t b = workers.B.WorkerId();
    ASSERT_NE(a, b) << "the submitters must hold different workers, or nothing is tested";
    ASSERT_LT(std::max(a, b), 2u);
    WorldDrawBuilder wdb(&workers.Pool);

    wdb.BeginFrame();
    workers.A.Submit(wdb, 1u);
    workers.B.Submit(wdb, 2u);
    EXPECT_EQ(MergedInstanceOrder(wdb), DrainOrder({{a, 1u}, {b, 2u}}));

    wdb.BeginFrame();
    workers.B.Submit(wdb, 10u);
    workers.A.Submit(wdb, 11u);
    workers.B.Submit(wdb, 12u);
    EXPECT_EQ(MergedInstanceOrder(wdb), DrainOrder({{b, 10u}, {a, 11u}, {b, 12u}}));
}

// The same holds across builder instances: what a worker submitted to one
// builder says nothing about which buffer it writes in another.
TEST(RenderServicesWorldDrawBuilderTests, SubmitBufferIsPerWorkerAcrossBuilders)
{
    TwoWorkerSubmitters workers;
    const size_t a = workers.A.WorkerId();
    const size_t b = workers.B.WorkerId();
    ASSERT_NE(a, b) << "the submitters must hold different workers, or nothing is tested";
    WorldDrawBuilder first(&workers.Pool);
    WorldDrawBuilder second(&workers.Pool);

    first.BeginFrame();
    workers.A.Submit(first, 1u);
    workers.B.Submit(first, 2u);

    second.BeginFrame();
    workers.B.Submit(second, 10u);
    workers.A.Submit(second, 11u);
    workers.B.Submit(second, 12u);
    EXPECT_EQ(MergedInstanceOrder(second), DrainOrder({{b, 10u}, {a, 11u}, {b, 12u}}));
}

// A caller off the pool (the render thread) has a buffer of its own, drained
// after every worker's, so a worker submitting in the same frame never writes
// into it, whichever of the two submitted first.
TEST(RenderServicesWorldDrawBuilderTests, OffPoolCallerHasItsOwnSubmitBuffer)
{
    TwoWorkerSubmitters workers;
    const size_t a = workers.A.WorkerId();
    ASSERT_EQ(workers.Pool.GetCurrentWorkerId(), kOffPoolCaller)
        << "the test thread must be off the pool, or nothing is tested";
    WorldDrawBuilder wdb(&workers.Pool);

    wdb.BeginFrame();
    SubmitOne(wdb, 1u);
    workers.A.Submit(wdb, 2u);
    EXPECT_EQ(MergedInstanceOrder(wdb), DrainOrder({{kOffPoolCaller, 1u}, {a, 2u}}));

    wdb.BeginFrame();
    workers.A.Submit(wdb, 10u);
    SubmitOne(wdb, 11u);
    workers.A.Submit(wdb, 12u);
    EXPECT_EQ(MergedInstanceOrder(wdb), DrainOrder({{a, 10u}, {kOffPoolCaller, 11u}, {a, 12u}}));
}

namespace
{
// Builds a builder on this thread, then submits from a second thread off the pool.
// The test uses a plain std::thread only to reach the assertion.
void SubmitFromSecondOffPoolThread()
{
    JobSystem::WorkStealingThreadPool pool{1};
    WorldDrawBuilder wdb(&pool);
    wdb.BeginFrame();
    std::thread second([&wdb] { SubmitOne(wdb, 1u); });
    second.join();
}
} // namespace

// Off the pool, only the constructing thread may submit: two such threads would
// share the off-pool buffer, so a submit from a second one dies in Debug builds.
TEST(RenderServicesWorldDrawBuilderDeathTest, SubmitFromSecondOffPoolThreadDies)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    EXPECT_DEBUG_DEATH(SubmitFromSecondOffPoolThread(), "constructed the builder");
}

// Many workers submit into one builder at the same time, frame after frame. Each
// record must arrive once: two threads that share a buffer lose or duplicate
// records when their appends overlap.
TEST(RenderServicesWorldDrawBuilderTests, ConcurrentSubmitsAcrossFramesKeepEveryRecord)
{
    constexpr size_t kWorkerCount = 4;
    constexpr uint32 kFrameCount = 32;
    constexpr uint32 kRecordsPerFrame = 4096;
    JobSystem::WorkStealingThreadPool pool{kWorkerCount};
    WorldDrawBuilder wdb(&pool);

    for (uint32 frame = 0; frame < kFrameCount; ++frame)
    {
        wdb.BeginFrame();
        JobSystem::ParallelFor(&pool, kRecordsPerFrame,
                               [&wdb](size_t unit) { SubmitOne(wdb, static_cast<uint32>(unit)); });
        std::vector<uint32> merged = MergedInstanceOrder(wdb);
        std::sort(merged.begin(), merged.end());
        ASSERT_EQ(merged.size(), kRecordsPerFrame) << "frame " << frame;
        for (uint32 i = 0; i < kRecordsPerFrame; ++i)
            ASSERT_EQ(merged[i], i) << "frame " << frame;
    }
}

namespace
{
constexpr Rendering::ViewId kKeptBuildViewId = 91u;
constexpr Rendering::ViewId kKeptBuildLateViewId = 92u;

// Clears `set` and appends `records`.
void FillSet(KeyedWorldSubmissions& set, std::span<const WorldSubmissionRecord> records)
{
    set.Clear();
    for (const WorldSubmissionRecord& record : records)
        set.Append(record);
}

// One frame of the builder: each set submitted in order, then the build.
// Returns the views the build derived whole (0: the views were patched or kept).
uint32 BuildFrame(WorldDrawBuilder& builder, const Rendering::MeshGPURegistry& meshRegistry,
                  std::initializer_list<KeyedWorldSubmissions*> sets,
                  uint64 materialGeneration = kTestMaterialGeneration,
                  std::span<const uint32> materialColorClass = {})
{
    builder.BeginFrame();
    for (KeyedWorldSubmissions* set : sets)
        builder.Submit(*set);
    return builder.BuildBatchKeys(meshRegistry, materialColorClass, materialGeneration);
}

WorldSubmissionRecord KeptBuildRecord(const Material& material, Rendering::MeshGPUHandle mesh, uint32 instance)
{
    WorldSubmissionRecord record{};
    record.viewId = kKeptBuildViewId;
    record.meshHandle = mesh;
    record.material = &material;
    record.instanceIndex = instance;
    return record;
}

Material MakeKeptBuildMaterial(const char* name, uint32 materialIndex)
{
    Material material = Material::TestFactory::Create(GUID::Generate(), name, 32u);
    Material::TestFactory::SetGraphicsPipelineId(material, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(material, materialIndex);
    return material;
}
} // namespace

// A frame that submits the same record sets as the frame of the last build keeps that
// build: no view is derived and the keys and records stay as they were. A new set, or a
// submit that names no set, derives again. The submit order of the sets has no effect.
TEST(RenderServicesWorldDrawBuilderTests, KeptBuildFollowsTheSubmittedSets)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material matA = MakeKeptBuildMaterial("KeptA", 1u);
    Material matB = MakeKeptBuildMaterial("KeptB", 2u);
    const Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const WorldSubmissionRecord both[] = {KeptBuildRecord(matA, mesh, 0u), KeptBuildRecord(matB, mesh, 1u)};
    const std::span<const WorldSubmissionRecord> onlyA(both, 1u);
    const std::span<const WorldSubmissionRecord> onlyB(both + 1, 1u);
    KeyedWorldSubmissions bothSet;
    FillSet(bothSet, both);

    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = rs.GetMeshGPURegistry();
    EXPECT_EQ(BuildFrame(wdb, meshes, {&bothSet}), 1u) << "the first frame derives";
    EXPECT_EQ(BuildFrame(wdb, meshes, {&bothSet}), 0u) << "the same set keeps the build";
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 2u);
    EXPECT_EQ(wdb.GetSubmissions(kKeptBuildViewId).size(), 2u) << "the kept build holds one copy of each record";
    EXPECT_EQ(BuildFrame(wdb, meshes, {&bothSet}), 0u);
    EXPECT_EQ(wdb.GetSubmissions(kKeptBuildViewId).size(), 2u);

    KeyedWorldSubmissions setA;
    FillSet(setA, onlyA);
    EXPECT_EQ(BuildFrame(wdb, meshes, {&setA}), 1u) << "a new set derives";
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 1u);
    for (int frame = 0; frame < 2; ++frame)
    {
        wdb.BeginFrame();
        wdb.Submit(onlyA);
        EXPECT_EQ(wdb.BuildBatchKeys(meshes, /*materialColorClass=*/{}, kTestMaterialGeneration), 1u)
            << "a submit that names no set derives";
    }

    KeyedWorldSubmissions setB;
    FillSet(setB, onlyB);
    EXPECT_EQ(BuildFrame(wdb, meshes, {&setA, &setB}), 1u);
    EXPECT_EQ(BuildFrame(wdb, meshes, {&setB, &setA}), 0u) << "two sets keep the build in either submit order";
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 2u);

    rs.Shutdown();
    device->Shutdown();
}

// The kept build re-checks every input the derivation reads beside the records: a
// material whose pipeline goes invalid, a new material index generation, a mesh registry
// edit and a color class that moves each derive again, and the keys follow the change.
// A material with no index never lets the build be kept.
TEST(RenderServicesWorldDrawBuilderTests, KeptBuildDerivesWhenAMaterialOrMeshInputMoves)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material matA = MakeKeptBuildMaterial("KeptA", 1u);
    Material matB = MakeKeptBuildMaterial("KeptB", 2u);
    const Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const WorldSubmissionRecord both[] = {KeptBuildRecord(matA, mesh, 0u), KeptBuildRecord(matB, mesh, 1u)};
    KeyedWorldSubmissions set;
    FillSet(set, both);

    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = rs.GetMeshGPURegistry();
    ASSERT_EQ(BuildFrame(wdb, meshes, {&set}), 1u);
    ASSERT_EQ(BuildFrame(wdb, meshes, {&set}), 0u);

    Material::TestFactory::SetGraphicsPipelineId(matB, Rendering::GraphicsPipelineId{});
    EXPECT_EQ(BuildFrame(wdb, meshes, {&set}), 1u) << "a pipeline that goes invalid derives";
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 1u);
    EXPECT_EQ(BuildFrame(wdb, meshes, {&set}), 0u);
    Material::TestFactory::SetGraphicsPipelineId(matB, Rendering::GraphicsPipelineId{1u});
    EXPECT_EQ(BuildFrame(wdb, meshes, {&set}), 1u) << "a pipeline that turns valid derives";
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 2u);

    EXPECT_EQ(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration + 1u), 1u)
        << "a new material index generation derives";
    EXPECT_EQ(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration + 1u), 0u);

    const GUID otherModel = GUID::Generate();
    ASSERT_TRUE(rs.GetMeshGPURegistry().RegisterSubmesh({otherModel, 0}, TestTriangle()).IsValid());
    EXPECT_EQ(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration + 1u), 0u) << "no record names a new mesh";
    ASSERT_TRUE(rs.GetMeshGPURegistry().UnregisterSubmesh({otherModel, 0}));
    EXPECT_EQ(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration + 1u), 1u) << "a mesh that went derives";

    std::vector<uint32> colorClasses = {0u, 1u, 2u}; // identity: the classes of an empty map
    EXPECT_EQ(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration + 1u, colorClasses), 0u);
    colorClasses[2] = 1u; // B joins the class of A
    EXPECT_EQ(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration + 1u, colorClasses), 1u)
        << "a color class that moves derives";
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 1u) << "A and B share one key";

    Material matNoIndex = Material::TestFactory::Create(GUID::Generate(), "KeptNoIndex", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matNoIndex, Rendering::GraphicsPipelineId{1u});
    const WorldSubmissionRecord withNoIndex[] = {KeptBuildRecord(matA, mesh, 0u),
                                                 KeptBuildRecord(matNoIndex, mesh, 1u)};
    KeyedWorldSubmissions noIndexSet;
    FillSet(noIndexSet, withNoIndex);
    EXPECT_EQ(BuildFrame(wdb, meshes, {&noIndexSet}, kTestMaterialGeneration + 1u), 1u);
    EXPECT_EQ(BuildFrame(wdb, meshes, {&noIndexSet}, kTestMaterialGeneration + 1u), 1u)
        << "a material with no index never keeps the build";

    rs.Shutdown();
    device->Shutdown();
}

// A record merged after the build (a late thumbnail submit) is not part of the
// kept build: the next frame derives, and the late view starts empty.
TEST(RenderServicesWorldDrawBuilderTests, LateMergeEndsTheKeptBuild)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material matA = MakeKeptBuildMaterial("KeptA", 1u);
    const Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const WorldSubmissionRecord scene[] = {KeptBuildRecord(matA, mesh, 0u)};
    KeyedWorldSubmissions set;
    FillSet(set, scene);
    WorldSubmissionRecord late = KeptBuildRecord(matA, mesh, 1u);
    late.viewId = kKeptBuildLateViewId;

    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = rs.GetMeshGPURegistry();
    ASSERT_EQ(BuildFrame(wdb, meshes, {&set}), 1u);
    ASSERT_EQ(BuildFrame(wdb, meshes, {&set}), 0u);
    wdb.Submit(std::span<const WorldSubmissionRecord>(&late, 1u));
    wdb.BuildBatchKeysForView(kKeptBuildLateViewId, meshes);
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildLateViewId).size(), 1u);

    EXPECT_EQ(BuildFrame(wdb, meshes, {&set}), 1u) << "the frame after a late merge derives";
    EXPECT_TRUE(wdb.GetSubmissions(kKeptBuildLateViewId).empty());
    EXPECT_EQ(wdb.GetSubmissions(kKeptBuildViewId).size(), 1u);
    EXPECT_EQ(BuildFrame(wdb, meshes, {&set}), 0u);
    EXPECT_TRUE(wdb.GetSubmissions(kKeptBuildLateViewId).empty()) << "the kept build holds no late record";

    rs.Shutdown();
    device->Shutdown();
}

// A frame that runs BeginFrame and no build shows no views, and the next frame
// derives again even when it submits the same set, and the view draws all its records.
TEST(RenderServicesWorldDrawBuilderTests, FrameWithoutABuildEndsTheKeptBuild)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material matA = MakeKeptBuildMaterial("KeptA", 1u);
    Material matB = MakeKeptBuildMaterial("KeptB", 2u);
    const Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const WorldSubmissionRecord both[] = {KeptBuildRecord(matA, mesh, 0u), KeptBuildRecord(matB, mesh, 1u)};
    KeyedWorldSubmissions set;
    FillSet(set, both);

    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = rs.GetMeshGPURegistry();
    ASSERT_EQ(BuildFrame(wdb, meshes, {&set}), 1u);
    wdb.BeginFrame();
    EXPECT_TRUE(wdb.GetBatchKeys(kKeptBuildViewId).empty()) << "a frame with no build shows no keys";
    EXPECT_EQ(BuildFrame(wdb, meshes, {&set}), 1u) << "the frame after a frame with no build derives";
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 2u);
    EXPECT_EQ(wdb.GetSubmissions(kKeptBuildViewId).size(), 2u);

    rs.Shutdown();
    device->Shutdown();
}

// A second build in one frame with no new submit returns 0 and leaves the views of
// the first build in place, after a full build and after a kept build alike.
TEST(RenderServicesWorldDrawBuilderTests, RepeatBuildInOneFrameKeepsTheFrameViews)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material matA = MakeKeptBuildMaterial("KeptA", 1u);
    Material matB = MakeKeptBuildMaterial("KeptB", 2u);
    const Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const WorldSubmissionRecord both[] = {KeptBuildRecord(matA, mesh, 0u), KeptBuildRecord(matB, mesh, 1u)};
    KeyedWorldSubmissions set;
    FillSet(set, both);

    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = rs.GetMeshGPURegistry();
    ASSERT_EQ(BuildFrame(wdb, meshes, {&set}), 1u);
    EXPECT_EQ(wdb.BuildBatchKeys(meshes, /*materialColorClass=*/{}, kTestMaterialGeneration), 0u);
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 2u) << "a repeat after a full build";
    EXPECT_EQ(wdb.GetSubmissions(kKeptBuildViewId).size(), 2u);

    ASSERT_EQ(BuildFrame(wdb, meshes, {&set}), 0u);
    EXPECT_EQ(wdb.BuildBatchKeys(meshes, /*materialColorClass=*/{}, kTestMaterialGeneration), 0u);
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 2u) << "a repeat after a kept build";
    EXPECT_EQ(wdb.GetSubmissions(kKeptBuildViewId).size(), 2u);

    rs.Shutdown();
    device->Shutdown();
}

// ClearView ends the kept build: the next frame with the same set derives the view again.
TEST(RenderServicesWorldDrawBuilderTests, ClearViewEndsTheKeptBuild)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material matA = MakeKeptBuildMaterial("KeptA", 1u);
    const Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const WorldSubmissionRecord scene[] = {KeptBuildRecord(matA, mesh, 0u)};
    KeyedWorldSubmissions set;
    FillSet(set, scene);

    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = rs.GetMeshGPURegistry();
    ASSERT_EQ(BuildFrame(wdb, meshes, {&set}), 1u);
    ASSERT_EQ(BuildFrame(wdb, meshes, {&set}), 0u);
    wdb.ClearView(kKeptBuildViewId);
    EXPECT_EQ(BuildFrame(wdb, meshes, {&set}), 1u) << "the frame after ClearView derives";
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 1u);

    rs.Shutdown();
    device->Shutdown();
}

// A released view drops its submissions and batch keys in the world draw builder of RenderServices.
TEST(RenderServicesWorldDrawBuilderTests, AReleasedViewDropsItsWorldDraws)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material material = MakeKeptBuildMaterial("Released", 1u);
    const Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const CameraId camera = rs.Views().AllocateCamera("camera");
    const ViewId view = rs.Views().AllocateView("view", camera);
    WorldSubmissionRecord record = KeptBuildRecord(material, mesh, 0u);
    record.viewId = view;
    KeyedWorldSubmissions set;
    FillSet(set, std::span<const WorldSubmissionRecord>(&record, 1u));

    WorldDrawBuilder& builder = rs.GetWorldDrawBuilder();
    BuildFrame(builder, rs.GetMeshGPURegistry(), {&set});
    ASSERT_EQ(builder.GetSubmissions(view).size(), 1u);
    ASSERT_EQ(builder.GetBatchKeys(view).size(), 1u);

    ASSERT_TRUE(rs.Views().ReleaseView(view));
    EXPECT_TRUE(builder.GetSubmissions(view).empty()) << "the release clears the view's submissions";
    EXPECT_TRUE(builder.GetBatchKeys(view).empty()) << "the release clears the view's batch keys";

    rs.Shutdown();
    device->Shutdown();
}

// A view that no submit of a frame names leaves the build: the build counts only the
// views of its records, and the view answers with no keys and no records.
TEST(RenderServicesWorldDrawBuilderTests, AViewWithNoRecordsLeavesTheBuild)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material material = MakeKeptBuildMaterial("Left", 1u);
    const Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    WorldSubmissionRecord records[] = {KeptBuildRecord(material, mesh, 0u), KeptBuildRecord(material, mesh, 1u)};
    records[1].viewId = kKeptBuildLateViewId;

    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = rs.GetMeshGPURegistry();
    wdb.BeginFrame();
    wdb.Submit(records);
    ASSERT_EQ(wdb.BuildBatchKeys(meshes, /*materialColorClass=*/{}, kTestMaterialGeneration), 2u);

    wdb.BeginFrame();
    wdb.Submit(std::span<const WorldSubmissionRecord>(records, 1u));
    EXPECT_EQ(wdb.BuildBatchKeys(meshes, /*materialColorClass=*/{}, kTestMaterialGeneration), 1u)
        << "the view with no records this frame is not built";
    EXPECT_TRUE(wdb.GetBatchKeys(kKeptBuildLateViewId).empty());
    EXPECT_TRUE(wdb.GetSubmissions(kKeptBuildLateViewId).empty());

    rs.Shutdown();
    device->Shutdown();
}

namespace
{
constexpr Rendering::ViewId kPatchViewA = 51u;
constexpr Rendering::ViewId kPatchViewB = 52u;

// The materials and meshes a patch test draws with, and the color classes that merge some of them.
struct PatchFixture
{
    RenderServices Services;
    std::vector<std::unique_ptr<Material>> Materials;
    std::vector<Rendering::MeshGPUHandle> Meshes;
    std::vector<uint32> ColorClasses;

    bool Initialize()
    {
        IDevice* device = SharedHeadlessDevice();
        if (!device || !Services.Initialize(device))
            return false;
        m_Initialized = true;
        // Index 0 stays empty. 2 and 3 share class 2; 8 joins class 1. A deforming or
        // transmissive material keeps a class of its own.
        AddMaterial(1u, Rendering::MaterialKeyword::None);
        AddMaterial(2u, Rendering::MaterialKeyword::None);
        AddMaterial(3u, Rendering::MaterialKeyword::None);
        AddMaterial(4u, Rendering::MaterialKeyword::Transmission);
        AddMaterial(5u, Rendering::MaterialKeyword::HasVertexMod);
        AddMaterial(6u, Rendering::MaterialKeyword::None);
        Material::TestFactory::SetGraphicsPipelineId(*Materials.back(), Rendering::GraphicsPipelineId{});
        AddMaterial(7u, Rendering::MaterialKeyword::HasVertexMod);
        AddMaterial(8u, Rendering::MaterialKeyword::None);
        // 10 is a Mask cutout, 11 an order-dependent blend and 12 an additive blend, each in a class of its own.
        AddMaterial(10u, Rendering::MaterialKeyword::None);
        Material::TestFactory::SetAlphaMode(*Materials.back(), MaterialAlphaMode::Mask);
        AddMaterial(11u, Rendering::MaterialKeyword::None);
        Material::TestFactory::SetAlphaMode(*Materials.back(), MaterialAlphaMode::Blend);
        AddMaterial(12u, Rendering::MaterialKeyword::None);
        Material::TestFactory::SetAlphaMode(*Materials.back(), MaterialAlphaMode::Blend);
        MaterialBlendState additive{};
        additive.SrcColorFactor = MaterialBlendFactor::One;
        additive.DstColorFactor = MaterialBlendFactor::One;
        Material::TestFactory::SetBlendState(*Materials.back(), additive);
        ColorClasses = {0u, 1u, 2u, 2u, 4u, 5u, 6u, 7u, 1u, 9u, 10u, 11u, 12u};
        for (int i = 0; i < 3; ++i)
            Meshes.push_back(RegisterTestMesh(Services));
        Meshes.push_back(Rendering::MeshGPUHandle{}); // never resident
        return true;
    }

    void AddMaterial(uint32 index, Rendering::MaterialKeyword keywords)
    {
        auto material = std::make_unique<Material>(Material::TestFactory::Create(GUID::Generate(), "Patch", 32u));
        Material::TestFactory::SetGraphicsPipelineId(*material, Rendering::GraphicsPipelineId{1u});
        Material::TestFactory::SetGpuSceneMaterialIndex(*material, index);
        Rendering::ShaderVariantKey key{};
        key.materialKeywords = keywords;
        Material::TestFactory::SetVariantKey(*material, key);
        Materials.push_back(std::move(material));
    }

    const Rendering::MeshGPURegistry& MeshRegistry() { return Services.GetMeshGPURegistry(); }

    ~PatchFixture()
    {
        if (m_Initialized)
            Services.Shutdown();
    }

  private:
    bool m_Initialized = false;
};

std::vector<WorldSubmissionRecord> LiveRecords(std::span<const WorldSubmissionRecord> records)
{
    std::vector<WorldSubmissionRecord> live;
    for (const WorldSubmissionRecord& record : records)
    {
        if (record.material || record.flags != 0u)
            live.push_back(record);
    }
    return live;
}

bool SameRecords(std::span<const WorldSubmissionRecord> a, std::span<const WorldSubmissionRecord> b)
{
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [](const WorldSubmissionRecord& x, const WorldSubmissionRecord& y)
                      {
                          return x.viewId == y.viewId && x.meshHandle == y.meshHandle && x.material == y.material &&
                                 x.instanceIndex == y.instanceIndex && x.flags == y.flags &&
                                 x.renderLayerMask.Bits == y.renderLayerMask.Bits;
                      });
}

bool SameKeys(std::span<const WorldDrawBuilder::BatchKey> a, std::span<const WorldDrawBuilder::BatchKey> b)
{
    return std::equal(a.begin(), a.end(), b.begin(), b.end(),
                      [](const WorldDrawBuilder::BatchKey& x, const WorldDrawBuilder::BatchKey& y)
                      {
                          return x.material == y.material && x.mesh == y.mesh && x.materialIndex == y.materialIndex &&
                                 x.meshIndex == y.meshIndex && x.colorClassId == y.colorClassId;
                      });
}

std::vector<uint32> Sorted(std::span<const uint32_t> values)
{
    std::vector<uint32> sorted(values.begin(), values.end());
    std::sort(sorted.begin(), sorted.end());
    return sorted;
}

// The records in the order of instance, material and flags: two lists in no set order compare in it.
std::vector<WorldSubmissionRecord> SortedRecords(std::span<const WorldSubmissionRecord> records)
{
    std::vector<WorldSubmissionRecord> sorted(records.begin(), records.end());
    std::sort(sorted.begin(), sorted.end(),
              [](const WorldSubmissionRecord& a, const WorldSubmissionRecord& b)
              {
                  if (a.instanceIndex != b.instanceIndex)
                      return a.instanceIndex < b.instanceIndex;
                  if (a.material != b.material)
                      return std::less<const Material*>{}(a.material, b.material);
                  return a.flags < b.flags;
              });
    return sorted;
}

// The instances of the second record set of a test, which draws into the view of the first set.
constexpr uint32 kSecondSetInstanceBase = 1000u;

// The records of one of the two sets of a test, in their order in `records`.
std::vector<WorldSubmissionRecord> RecordsOfSet(std::span<const WorldSubmissionRecord> records, bool secondSet)
{
    std::vector<WorldSubmissionRecord> ofSet;
    for (const WorldSubmissionRecord& record : LiveRecords(records))
    {
        if ((record.instanceIndex >= kSecondSetInstanceBase) == secondSet)
            ofSet.push_back(record);
    }
    return ofSet;
}

// The first difference between a patched view and the same view derived whole, or empty.
// The records of each set compare in order; the order between two sets is not defined.
std::string ViewDifference(const WorldDrawBuilder& patched, const WorldDrawBuilder& derived, ViewId view)
{
    if (!SameKeys(patched.GetBatchKeys(view), derived.GetBatchKeys(view)))
        return "keys";
    for (size_t span = 0; span < static_cast<size_t>(WorldDrawBuilder::KeySpan::Count); ++span)
    {
        const auto keySpan = static_cast<WorldDrawBuilder::KeySpan>(span);
        if (!SameKeys(patched.GetBatchKeys(view, keySpan), derived.GetBatchKeys(view, keySpan)))
            return "keys of span " + std::to_string(span);
    }
    if (!SameRecords(SortedRecords(patched.GetOrderDependentBlendSubmissions(view)),
                     SortedRecords(derived.GetOrderDependentBlendSubmissions(view))))
        return "order-dependent blend records";
    if (LiveRecords(patched.GetSubmissions(view)).size() != derived.GetSubmissions(view).size())
        return "record count";
    for (const bool secondSet : {false, true})
    {
        if (!SameRecords(RecordsOfSet(patched.GetSubmissions(view), secondSet),
                         RecordsOfSet(derived.GetSubmissions(view), secondSet)))
            return secondSet ? "records of the second set" : "records of the first set";
    }
    if (patched.HasShadowCastingSubmissions(view) != derived.HasShadowCastingSubmissions(view))
        return "shadow casters";
    if (patched.HasTransmissiveCasterSubmissions(view) != derived.HasTransmissiveCasterSubmissions(view))
        return "transmissive casters";
    if (patched.HasAnimatedVertexModifierSubmissions(view) != derived.HasAnimatedVertexModifierSubmissions(view))
        return "vertex modifiers";
    if (patched.GetDeformingCasterSetHash(view) != derived.GetDeformingCasterSetHash(view) ||
        Sorted(patched.GetDeformingCasterInstances(view)) != Sorted(derived.GetDeformingCasterInstances(view)))
        return "deforming casters";
    return {};
}

// Random records of one instance: one or two views, a material, a mesh and the cast-shadows bit.
class PatchRecordSource
{
  public:
    PatchRecordSource(const PatchFixture& fixture, uint32 seed) : m_Fixture(fixture), m_Rng(seed) {}

    void AppendInstance(KeyedWorldSubmissions& set, uint32 instance)
    {
        const Material* material = m_Fixture.Materials[Pick(m_Fixture.Materials.size())].get();
        const Rendering::MeshGPUHandle mesh = m_Fixture.Meshes[Pick(m_Fixture.Meshes.size())];
        const uint32 flags = Pick(2) == 0 ? kSubmissionFlagCastShadows : 0u;
        const bool bothViews = Pick(3) != 0;
        for (const ViewId view : {kPatchViewA, kPatchViewB})
        {
            if (view == kPatchViewB && !bothViews)
                continue;
            WorldSubmissionRecord record{};
            record.viewId = view;
            record.meshHandle = mesh;
            record.material = material;
            record.instanceIndex = instance;
            record.flags = flags;
            set.Append(record);
        }
    }

    uint32 Pick(size_t count) { return std::uniform_int_distribution<uint32>(0u, static_cast<uint32>(count) - 1u)(m_Rng); }

  private:
    const PatchFixture& m_Fixture;
    std::mt19937 m_Rng;
};

// The shadow-casting record of `instance` in view A, with a mesh and a material chosen by the instance.
WorldSubmissionRecord PreparedRow(const PatchFixture& fixture, uint32 instance)
{
    WorldSubmissionRecord record{};
    record.viewId = kPatchViewA;
    record.meshHandle = fixture.Meshes[instance % 3u];
    record.material = fixture.Materials[instance % fixture.Materials.size()].get();
    record.instanceIndex = instance;
    record.flags = kSubmissionFlagCastShadows;
    return record;
}

// Erases the records of `instances` and appends one record for each again, as the delta lane re-prepares rows.
void RePrepareRows(KeyedWorldSubmissions& set, const PatchFixture& fixture, std::span<const uint32> instances)
{
    set.Erase(instances);
    for (const uint32 instance : instances)
        set.Append(PreparedRow(fixture, instance));
}
} // namespace

// Random edits of instances, with a second set of far rows in view A: after every round the patched views hold
// what a full derivation gives (keys, key spans, blend records, records, counts, deforming casters), most rounds
// patch, and the last rounds patch more builds in a row than the Debug cross-check interval.
TEST(RenderServicesWorldDrawBuilderTests, PatchedViewsEqualAFullDerivationAfterRandomEdits)
{
    PatchFixture fixture;
    if (!fixture.Initialize())
        GTEST_SKIP() << "No Vulkan device available";
    constexpr uint32 kInstances = 160;
    constexpr uint32 kFarRows = 5;
    constexpr int kRounds = 600;
    // Patched builds between two cross-checks (kPatchCheckInterval in WorldDrawBuilder.cpp).
    constexpr int kCrossCheckInterval = 256;
    PatchRecordSource source(fixture, 2024u);
    KeyedWorldSubmissions set;
    std::vector<bool> held(kInstances, false);
    for (uint32 instance = 0; instance < kInstances; instance += 2)
    {
        source.AppendInstance(set, instance);
        held[instance] = true;
    }
    KeyedWorldSubmissions farRows;
    for (uint32 row = 0; row < kFarRows; ++row)
        farRows.Append(PreparedRow(fixture, kSecondSetInstanceBase + row));

    WorldDrawBuilder patched(nullptr);
    const auto& meshes = fixture.MeshRegistry();
    int patchedRounds = 0;
    int patchedInARow = 0;
    int longestPatchedRun = 0;
    for (int round = 0; round < kRounds; ++round)
    {
        const uint32 action = source.Pick(40);
        if (action == 0 && round < kRounds / 2)
        {
            // A Clear leaves no journal: the next build derives.
            set.Clear();
            std::fill(held.begin(), held.end(), false);
            for (uint32 instance = 0; instance < kInstances; instance += 3)
            {
                source.AppendInstance(set, instance);
                held[instance] = true;
            }
        }
        else if (action != 1) // action 1: a still round
        {
            // Erases first, then appends: the delta lane's order.
            std::vector<uint32> erased;
            std::vector<uint32> appended;
            for (uint32 edits = 1 + source.Pick(6); edits > 0; --edits)
            {
                const uint32 instance = source.Pick(kInstances);
                if (held[instance])
                    erased.push_back(instance);
                if (!held[instance] || source.Pick(3) != 0) // removed, or re-prepared or swapped
                    appended.push_back(instance);
            }
            std::sort(appended.begin(), appended.end());
            appended.erase(std::unique(appended.begin(), appended.end()), appended.end());
            set.Erase(erased);
            for (const uint32 instance : erased)
                held[instance] = false;
            for (const uint32 instance : appended)
            {
                if (held[instance])
                    continue;
                source.AppendInstance(set, instance);
                held[instance] = true;
            }
        }

        const uint64 fullBuildsBefore = patched.GetWorkCounts().FullBuilds;
        BuildFrame(patched, meshes, {&set, &farRows}, kTestMaterialGeneration, fixture.ColorClasses);
        const bool patchedThisRound = patched.GetWorkCounts().FullBuilds == fullBuildsBefore;
        patchedRounds += patchedThisRound ? 1 : 0;
        patchedInARow = patchedThisRound ? patchedInARow + 1 : 0;
        longestPatchedRun = std::max(longestPatchedRun, patchedInARow);

        WorldDrawBuilder derived(nullptr);
        derived.BeginFrame();
        derived.Submit(set.Records());
        derived.Submit(farRows.Records());
        derived.BuildBatchKeys(meshes, fixture.ColorClasses, kTestMaterialGeneration);
        for (const ViewId view : {kPatchViewA, kPatchViewB})
            ASSERT_EQ(ViewDifference(patched, derived, view), "") << "view " << view << ", round " << round;
    }
    EXPECT_GT(patchedRounds, kRounds * 3 / 4) << "most rounds patch the views";
    EXPECT_GE(longestPatchedRun, kCrossCheckInterval) << "the cross-check runs on the two sets";
}

namespace
{
// The keys of `view` that a pass of class `span` draws, taken from all keys by the pass's own rules: the
// material of the key, and for the caster classes a drawable record of the key's group with the cast-shadows bit.
std::vector<WorldDrawBuilder::BatchKey> KeysOfClass(const WorldDrawBuilder& builder, const PatchFixture& fixture,
                                                    ViewId view, WorldDrawBuilder::KeySpan span)
{
    using KeySpan = WorldDrawBuilder::KeySpan;
    std::vector<WorldDrawBuilder::BatchKey> keys;
    for (const WorldDrawBuilder::BatchKey& key : builder.GetBatchKeys(view))
    {
        const Material& material = *key.material;
        const bool blend = material.GetAlphaMode() == MaterialAlphaMode::Blend;
        const bool orderDependent = IsOrderDependentBlendMaterial(material);
        const bool glass = IsTransmissiveMaterial(material);
        bool groupCasts = false;
        for (const WorldSubmissionRecord& record : builder.GetSubmissions(view))
        {
            if (!record.material || (record.flags & kSubmissionFlagCastShadows) == 0u ||
                !record.material->GetGraphicsPipelineId().IsValid() || !(record.meshHandle == key.mesh))
                continue;
            groupCasts = groupCasts ||
                         fixture.ColorClasses[record.material->GetGpuSceneMaterialIndex()] == key.colorClassId;
        }
        bool inClass = false;
        switch (span)
        {
        case KeySpan::OpaqueColor: inClass = !orderDependent && !glass; break;
        case KeySpan::Transmissive: inClass = !orderDependent && glass; break;
        case KeySpan::OrderDependentBlend: inClass = orderDependent; break;
        case KeySpan::OccluderDepth:
            inClass = !blend && !glass && material.GetAlphaMode() != MaterialAlphaMode::Mask;
            break;
        case KeySpan::FragmentDepth:
            inClass = !blend && !glass && material.GetAlphaMode() == MaterialAlphaMode::Mask;
            break;
        case KeySpan::CasterDepth:
            inClass = !blend && !glass && groupCasts && material.GetAlphaMode() != MaterialAlphaMode::Mask;
            break;
        case KeySpan::CasterFragmentDepth:
            inClass = !blend && !glass && groupCasts && material.GetAlphaMode() == MaterialAlphaMode::Mask;
            break;
        case KeySpan::TintCaster: inClass = !blend && glass && groupCasts; break;
        case KeySpan::Deforming: inClass = SupportsDeformationMotion(material); break;
        case KeySpan::Count: break;
        }
        if (inClass)
            keys.push_back(key);
    }
    return keys;
}
} // namespace

// Each pass class holds the keys that its pass draws and no other, and the blend list holds the
// order-dependent blend records, through rounds of patched edits that move rows between classes and
// give a group its first caster or take its last one away.
TEST(RenderServicesWorldDrawBuilderTests, EachKeySpanHoldsTheKeysOfItsPassClass)
{
    PatchFixture fixture;
    if (!fixture.Initialize())
        GTEST_SKIP() << "No Vulkan device available";
    constexpr uint32 kInstances = 48;
    PatchRecordSource source(fixture, 99u);
    KeyedWorldSubmissions set;
    for (uint32 instance = 0; instance < kInstances; ++instance)
        source.AppendInstance(set, instance);
    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = fixture.MeshRegistry();
    std::vector<uint32> changed(3);
    for (uint32 round = 0; round < 60; ++round)
    {
        const uint32 derivedViews = BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses);
        ASSERT_TRUE(round == 0 || derivedViews == 0u) << "round " << round << " patches";
        for (size_t span = 0; span < static_cast<size_t>(WorldDrawBuilder::KeySpan::Count); ++span)
        {
            const auto keySpan = static_cast<WorldDrawBuilder::KeySpan>(span);
            ASSERT_TRUE(SameKeys(wdb.GetBatchKeys(kPatchViewA, keySpan),
                                 KeysOfClass(wdb, fixture, kPatchViewA, keySpan)))
                << "span " << span << ", round " << round;
        }
        std::vector<WorldSubmissionRecord> blends;
        for (const WorldSubmissionRecord& record : LiveRecords(wdb.GetSubmissions(kPatchViewA)))
        {
            if (IsOrderDependentBlendMaterial(*record.material))
                blends.push_back(record);
        }
        ASSERT_TRUE(SameRecords(SortedRecords(wdb.GetOrderDependentBlendSubmissions(kPatchViewA)),
                                SortedRecords(blends)))
            << "round " << round;

        for (uint32 i = 0; i < changed.size(); ++i)
            changed[i] = source.Pick(kInstances);
        std::sort(changed.begin(), changed.end());
        changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
        set.Erase(changed);
        for (const uint32 instance : changed)
            source.AppendInstance(set, instance);
        changed.resize(3);
    }
}

namespace
{
using SpanKeys = std::array<std::vector<WorldDrawBuilder::BatchKey>, static_cast<size_t>(WorldDrawBuilder::KeySpan::Count)>;
using SpanRevisions = std::array<uint64_t, static_cast<size_t>(WorldDrawBuilder::KeySpan::Count)>;

void ReadSpans(const WorldDrawBuilder& builder, ViewId view, SpanKeys& keys, SpanRevisions& revisions)
{
    for (size_t span = 0; span < keys.size(); ++span)
    {
        const auto keySpan = static_cast<WorldDrawBuilder::KeySpan>(span);
        const auto spanKeys = builder.GetBatchKeys(view, keySpan);
        keys[span].assign(spanKeys.begin(), spanKeys.end());
        revisions[span] = builder.GetSpanRevision(view, keySpan);
    }
}

// The first span of `view` whose revision does not follow its keys: it must move when the keys change and stay when
// they are equal. Empty when every span follows its keys.
std::string RevisionMismatch(const WorldDrawBuilder& builder, ViewId view, SpanKeys& keys, SpanRevisions& revisions)
{
    SpanKeys nowKeys;
    SpanRevisions nowRevisions{};
    ReadSpans(builder, view, nowKeys, nowRevisions);
    std::string mismatch;
    for (size_t span = 0; span < keys.size() && mismatch.empty(); ++span)
    {
        const bool keysChanged = !SameKeys(keys[span], nowKeys[span]);
        if (keysChanged != (revisions[span] != nowRevisions[span]))
            mismatch = "span " + std::to_string(span) + (keysChanged ? " kept its revision" : " moved its revision");
    }
    keys = std::move(nowKeys);
    revisions = nowRevisions;
    return mismatch;
}

// The record of `instance` in view A with the fixture's material `material` and mesh `mesh`.
WorldSubmissionRecord ViewARecord(const PatchFixture& fixture, uint32 instance, size_t material, size_t mesh,
                                  uint32 flags)
{
    WorldSubmissionRecord record{};
    record.viewId = kPatchViewA;
    record.meshHandle = fixture.Meshes[mesh];
    record.material = fixture.Materials[material].get();
    record.instanceIndex = instance;
    record.flags = flags;
    return record;
}
} // namespace

// One patch takes a group out of its spans and puts it back: the erase of its only record comes before the append
// of the same instance. A span whose final keys are equal keeps its revision; a span whose keys change moves it.
TEST(RenderServicesWorldDrawBuilderTests, AGroupThatAPatchTakesOutAndPutsBackMovesOnlyTheSpansItChanges)
{
    using KeySpan = WorldDrawBuilder::KeySpan;
    PatchFixture fixture;
    if (!fixture.Initialize())
        GTEST_SKIP() << "No Vulkan device available";
    // Fixture slot 1 is material 2 (class 2), slot 7 is material 8 (class 1): instance 8 alone holds its group.
    constexpr size_t kMaterialTwo = 1;
    constexpr size_t kMaterialEight = 7;
    constexpr uint32 kInstance = 8;
    KeyedWorldSubmissions set;
    set.Append(ViewARecord(fixture, 0u, kMaterialTwo, 0u, kSubmissionFlagCastShadows));
    set.Append(ViewARecord(fixture, kInstance, kMaterialEight, 1u, kSubmissionFlagCastShadows));
    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = fixture.MeshRegistry();
    ASSERT_GT(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses), 0u);
    SpanKeys keys;
    SpanRevisions revisions{};
    ReadSpans(wdb, kPatchViewA, keys, revisions);
    const auto opaque = static_cast<size_t>(KeySpan::OpaqueColor);
    const auto caster = static_cast<size_t>(KeySpan::CasterDepth);
    ASSERT_EQ(keys[opaque].size(), 2u);
    ASSERT_EQ(keys[caster].size(), 2u);
    const std::array<uint32, 1> instance{kInstance};

    // The same record again: no key changes, so no revision moves and no key counts as edited.
    const uint64 keysEdited = wdb.GetWorkCounts().KeysEdited;
    set.Erase(instance);
    set.Append(ViewARecord(fixture, kInstance, kMaterialEight, 1u, kSubmissionFlagCastShadows));
    ASSERT_EQ(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses), 0u) << "patches";
    SpanRevisions before = revisions;
    EXPECT_EQ(RevisionMismatch(wdb, kPatchViewA, keys, revisions), "");
    EXPECT_EQ(revisions, before) << "an equal record moves no revision";
    EXPECT_EQ(wdb.GetWorkCounts().KeysEdited, keysEdited) << "an equal record edits no key";

    // Without the cast-shadows bit: the group leaves the caster span and stays in the color span.
    set.Erase(instance);
    set.Append(ViewARecord(fixture, kInstance, kMaterialEight, 1u, 0u));
    ASSERT_EQ(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses), 0u) << "patches";
    before = revisions;
    EXPECT_EQ(RevisionMismatch(wdb, kPatchViewA, keys, revisions), "");
    EXPECT_EQ(revisions[opaque], before[opaque]) << "the color span keeps its keys";
    EXPECT_NE(revisions[caster], before[caster]) << "the caster span loses the group";
    EXPECT_EQ(keys[caster].size(), 1u);
    EXPECT_EQ(wdb.GetWorkCounts().KeysEdited, keysEdited + 1u) << "one group changes its place";
}

// A span's revision moves when a patch or a derivation changes its keys and stays when they stay equal, in each view
// apart. A view derived whole from equal records keeps the revision of each span; a view derived whole from records
// that change the keys of a span that keeps keys moves that span's revision.
TEST(RenderServicesWorldDrawBuilderTests, ASpanRevisionMovesOnlyWhenTheKeysOfItsSpanChange)
{
    PatchFixture fixture;
    if (!fixture.Initialize())
        GTEST_SKIP() << "No Vulkan device available";
    constexpr uint32 kInstances = 48;
    PatchRecordSource source(fixture, 7u);
    KeyedWorldSubmissions set;
    for (uint32 instance = 0; instance < kInstances; ++instance)
        source.AppendInstance(set, instance);
    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = fixture.MeshRegistry();
    ASSERT_EQ(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses), 2u);
    std::array<SpanKeys, 2> keys;
    std::array<SpanRevisions, 2> revisions{};
    const std::array<ViewId, 2> views{kPatchViewA, kPatchViewB};
    uint32 heldSpans = 0;
    for (size_t v = 0; v < views.size(); ++v)
    {
        ReadSpans(wdb, views[v], keys[v], revisions[v]);
        for (size_t span = 0; span < revisions[v].size(); ++span)
        {
            EXPECT_EQ(revisions[v][span] != 0u, !keys[v][span].empty())
                << "only an empty span has revision 0: view " << v << ", span " << span;
            heldSpans += keys[v][span].empty() ? 0u : 1u;
        }
    }
    EXPECT_GT(heldSpans, 0u) << "the records fill some span";
    EXPECT_EQ(wdb.GetSpanRevision(Rendering::ViewId{77u}, WorldDrawBuilder::KeySpan::CasterDepth), 0u)
        << "a view that the build does not hold";

    uint32 movedSpans = 0;
    std::vector<uint32> changed(3);
    for (uint32 round = 0; round < 40; ++round)
    {
        for (uint32 i = 0; i < changed.size(); ++i)
            changed[i] = source.Pick(kInstances);
        std::sort(changed.begin(), changed.end());
        changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
        set.Erase(changed);
        for (const uint32 instance : changed)
            source.AppendInstance(set, instance);
        changed.resize(3);
        ASSERT_EQ(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses), 0u)
            << "round " << round << " patches";
        for (size_t v = 0; v < views.size(); ++v)
        {
            const SpanRevisions before = revisions[v];
            const std::string mismatch = RevisionMismatch(wdb, views[v], keys[v], revisions[v]);
            ASSERT_TRUE(mismatch.empty()) << mismatch << " in view " << v << ", round " << round;
            for (size_t span = 0; span < before.size(); ++span)
                movedSpans += before[span] != revisions[v][span] ? 1u : 0u;
        }
    }
    EXPECT_GT(movedSpans, 0u) << "the edits changed the keys of some span";

    // The same records in a new set: the build derives both views whole, and their keys stay equal.
    KeyedWorldSubmissions copy;
    FillSet(copy, LiveRecords(set.Records()));
    ASSERT_EQ(BuildFrame(wdb, meshes, {&copy}, kTestMaterialGeneration, fixture.ColorClasses), 2u);
    for (size_t v = 0; v < views.size(); ++v)
    {
        const SpanRevisions before = revisions[v];
        const std::string mismatch = RevisionMismatch(wdb, views[v], keys[v], revisions[v]);
        EXPECT_TRUE(mismatch.empty()) << mismatch << " in view " << v << " after a whole derivation";
        EXPECT_EQ(before, revisions[v]) << "view " << v;
    }

    // The material of the first key of view A's caster span casts no shadow in a new set: the build derives both views
    // whole, and the caster span of view A loses that material's keys and keeps the keys of the other casters.
    const size_t caster = static_cast<size_t>(WorldDrawBuilder::KeySpan::CasterDepth);
    ASSERT_FALSE(keys[0][caster].empty());
    const Material* droppedCaster = keys[0][caster].front().material;
    std::vector<WorldSubmissionRecord> records = LiveRecords(copy.Records());
    for (WorldSubmissionRecord& record : records)
    {
        if (record.material == droppedCaster)
            record.flags &= ~kSubmissionFlagCastShadows;
    }
    KeyedWorldSubmissions casterChange;
    FillSet(casterChange, records);
    ASSERT_EQ(BuildFrame(wdb, meshes, {&casterChange}, kTestMaterialGeneration, fixture.ColorClasses), 2u);
    const SpanRevisions beforeCasterChange = revisions[0];
    for (size_t v = 0; v < views.size(); ++v)
    {
        const std::string mismatch = RevisionMismatch(wdb, views[v], keys[v], revisions[v]);
        EXPECT_TRUE(mismatch.empty()) << mismatch << " in view " << v << " after a derivation that drops a caster";
    }
    ASSERT_FALSE(keys[0][caster].empty()) << "the caster span keeps the keys of other casters";
    EXPECT_NE(revisions[0][caster], beforeCasterChange[caster]) << "the derivation changed the caster span's keys";
}

// Each pass walks the span of its class (DepthPassKeysOf, WorldForwardPassKeys). A color pass walks every key
// while it draws glass inline or the order-dependent blends that the sorted pass does not own.
TEST(RenderServicesWorldDrawBuilderTests, EachPassWalksTheSpanOfItsClass)
{
    using KeySpan = WorldDrawBuilder::KeySpan;
    PatchFixture fixture;
    if (!fixture.Initialize())
        GTEST_SKIP() << "No Vulkan device available";
    PatchRecordSource source(fixture, 5u);
    KeyedWorldSubmissions set;
    for (uint32 instance = 0; instance < 64; ++instance)
        source.AppendInstance(set, instance);
    WorldDrawBuilder wdb(nullptr);
    BuildFrame(wdb, fixture.MeshRegistry(), {&set}, kTestMaterialGeneration, fixture.ColorClasses);
    const ViewId view = kPatchViewA;
    for (const KeySpan span : {KeySpan::OpaqueColor, KeySpan::Transmissive, KeySpan::OrderDependentBlend,
                               KeySpan::OccluderDepth, KeySpan::FragmentDepth, KeySpan::CasterDepth,
                               KeySpan::CasterFragmentDepth, KeySpan::TintCaster, KeySpan::Deforming})
        ASSERT_FALSE(wdb.GetBatchKeys(view, span).empty()) << "the set has a key of span " << static_cast<int>(span);
    const auto isSpan = [&](std::span<const WorldDrawBuilder::BatchKey> walked, std::span<const WorldDrawBuilder::BatchKey> keys)
    { return walked.data() == keys.data() && walked.size() == keys.size(); };

    const DepthPassKeys prepass = DepthPassKeysOf(wdb, view, DepthPassType::Prepass, false);
    EXPECT_TRUE(isSpan(prepass.First, wdb.GetBatchKeys(view, KeySpan::OccluderDepth)));
    EXPECT_TRUE(isSpan(prepass.AfterContributors, wdb.GetBatchKeys(view, KeySpan::FragmentDepth)));
    for (const DepthPassType pass : {DepthPassType::ShadowCascade, DepthPassType::AreaShadow,
                                     DepthPassType::SpotShadow, DepthPassType::PointShadow})
    {
        EXPECT_TRUE(isSpan(DepthPassKeysOf(wdb, view, pass, false).First, wdb.GetBatchKeys(view, KeySpan::CasterDepth)));
        EXPECT_TRUE(isSpan(DepthPassKeysOf(wdb, view, pass, false).AfterContributors,
                           wdb.GetBatchKeys(view, KeySpan::CasterFragmentDepth)));
    }
    EXPECT_TRUE(isSpan(DepthPassKeysOf(wdb, view, DepthPassType::TransmittanceCascade, false).First,
                       wdb.GetBatchKeys(view, KeySpan::TintCaster)));
    EXPECT_TRUE(isSpan(DepthPassKeysOf(wdb, view, DepthPassType::TransmittanceCascade, true).First,
                       wdb.GetBatchKeys(view)));
    EXPECT_TRUE(isSpan(DepthPassKeysOf(wdb, view, DepthPassType::DeformationMotion, false).First,
                       wdb.GetBatchKeys(view, KeySpan::Deforming)));

    // drawsOpaque, drawsTransmissive, sortedTransparentActive: OpaqueOnly, TransmissiveOnly, All.
    EXPECT_TRUE(isSpan(WorldForwardPassKeys(wdb, view, true, false, true), wdb.GetBatchKeys(view, KeySpan::OpaqueColor)));
    EXPECT_TRUE(isSpan(WorldForwardPassKeys(wdb, view, false, true, true), wdb.GetBatchKeys(view, KeySpan::Transmissive)));
    EXPECT_TRUE(isSpan(WorldForwardPassKeys(wdb, view, true, false, false), wdb.GetBatchKeys(view)));
    EXPECT_TRUE(isSpan(WorldForwardPassKeys(wdb, view, true, true, true), wdb.GetBatchKeys(view)));
}

TEST(RenderServicesWorldDrawBuilderTests, OpaqueDrawsKeepTheFirstMeshOfEachGroupAcrossFrames)
{
    PatchFixture fixture;
    if (!fixture.Initialize())
        GTEST_SKIP() << "No Vulkan device available";
    WorldDrawBuilder builder(nullptr);
    KeyedWorldSubmissions set;
    // Another material in the same color class, a separate class, an additive draw and a glass draw.
    for (uint32 i = 0; i < 3; ++i)
        set.Append(KeptBuildRecord(*fixture.Materials[i == 0u ? 0u : 7u], fixture.Meshes[i], i));
    set.Append(KeptBuildRecord(*fixture.Materials[1], fixture.Meshes[0], 3u));
    set.Append(KeptBuildRecord(*fixture.Materials.back(), fixture.Meshes[1], 4u));
    set.Append(KeptBuildRecord(*fixture.Materials[3], fixture.Meshes[0], 5u));
    const auto& meshes = fixture.MeshRegistry();
    const auto build = [&] { return BuildFrame(builder, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses); };
    constexpr ViewId view = kKeptBuildViewId;
    ASSERT_EQ(build(), 1u);
    MeshPoolGroupPlan groups;
    const auto keys = [&] { return WorldForwardPassKeys(builder, view, true, false, true); };
    ASSERT_EQ(keys().size(), 5u);
    const uint32 count = static_cast<uint32>(fixture.Services.GetGPUScene()->GetMeshes().size());
    groups.Refresh(meshes, count);
    const auto prepare = [&] { ForwardDrawGroups::Prepare(builder, view, groups, keys()); };
    const auto draws = [&] { return ForwardDrawGroups::Find(builder, view, groups, keys()); };
    const auto mixed = WorldForwardPassKeys(builder, view, true, true, true);
    ForwardDrawGroups::Prepare(builder, view, groups, mixed);
    EXPECT_FALSE(draws()) << "A mixed pass should not build an opaque list it cannot use";
    prepare();
    auto kept = draws();
    ASSERT_TRUE(kept);
    ASSERT_EQ(kept->size(), 3u);
    EXPECT_EQ((*kept)[0].mesh, keys()[0].mesh);
    EXPECT_EQ((*kept)[1].material, fixture.Materials[1].get());
    EXPECT_TRUE(IsBlendedMaterial((*kept)[2].material));
    EXPECT_FALSE(ForwardDrawGroups::Find(builder, view, groups, mixed));
    ASSERT_EQ(build(), 0u);
    groups.Refresh(meshes, count);
    ASSERT_TRUE(draws());
    uint64_t allocations;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        prepare();
        allocations = scope.Count();
    }
    EXPECT_EQ(allocations, 0u);
    ASSERT_TRUE(draws());
    EXPECT_EQ(draws()->data(), kept->data());

    // An edit between declaration and recording cannot reuse the earlier blend order.
    fixture.Materials[0]->As<float>() = 1.0f;
    EXPECT_FALSE(draws());
    prepare();
    ASSERT_TRUE(draws());

    // A late refresh can remove a mesh or restore it between declaration and recording.
    groups.Refresh(meshes, keys()[0].meshIndex + 1u);
    EXPECT_FALSE(draws());
    prepare();
    ASSERT_TRUE(draws());
    EXPECT_EQ(draws()->size(), 2u);
    groups.Refresh(meshes, 0u);
    EXPECT_FALSE(draws());
    groups.Refresh(meshes, count);
    EXPECT_FALSE(draws());
    prepare();
    ASSERT_TRUE(draws());
    const std::array<uint32, 1> erased{0u};
    set.Erase(erased);
    ASSERT_EQ(build(), 0u);
    EXPECT_FALSE(draws());
    prepare();
    kept = draws();
    ASSERT_TRUE(kept);
    ASSERT_EQ(kept->size(), 3u);
    EXPECT_EQ((*kept)[0].mesh, keys()[0].mesh);
    EXPECT_EQ((*kept)[0].material, fixture.Materials[7].get());
    builder.ClearView(view);
    EXPECT_FALSE(draws());
}

// A set that no one edits costs nothing after its first build: 300 frames visit no record,
// edit no key and derive no view.
TEST(RenderServicesWorldDrawBuilderTests, AStillSetVisitsNoRecordFrameAfterFrame)
{
    PatchFixture fixture;
    if (!fixture.Initialize())
        GTEST_SKIP() << "No Vulkan device available";
    PatchRecordSource source(fixture, 7u);
    KeyedWorldSubmissions set;
    for (uint32 instance = 0; instance < 500; ++instance)
        source.AppendInstance(set, instance);

    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = fixture.MeshRegistry();
    ASSERT_GT(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses), 0u);
    const WorldDrawBuilder::WorkCounts first = wdb.GetWorkCounts();
    const size_t keys = wdb.GetBatchKeys(kPatchViewA).size();
    for (int frame = 0; frame < 300; ++frame)
        ASSERT_EQ(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses), 0u);
    EXPECT_EQ(wdb.GetWorkCounts().RecordsVisited, first.RecordsVisited);
    EXPECT_EQ(wdb.GetWorkCounts().KeysEdited, first.KeysEdited);
    EXPECT_EQ(wdb.GetWorkCounts().FullBuilds, 1u);
    EXPECT_EQ(wdb.GetBatchKeys(kPatchViewA).size(), keys);
}

// k instances re-prepared in a frame visit their erased and appended records alone,
// whatever the size of the set.
TEST(RenderServicesWorldDrawBuilderTests, KChangedRowsVisitTheirRecordsAlone)
{
    PatchFixture fixture;
    if (!fixture.Initialize())
        GTEST_SKIP() << "No Vulkan device available";
    constexpr uint32 kChanged = 4;
    for (const uint32 setSize : {64u, 4096u})
    {
        PatchRecordSource source(fixture, setSize);
        KeyedWorldSubmissions set;
        for (uint32 instance = 0; instance < setSize; ++instance)
            source.AppendInstance(set, instance);
        WorldDrawBuilder wdb(nullptr);
        const auto& meshes = fixture.MeshRegistry();
        BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses);

        for (uint32 frame = 0; frame < 20; ++frame)
        {
            std::vector<uint32> changed;
            for (uint32 i = 0; i < kChanged; ++i)
                changed.push_back((frame * 37u + i * 11u) % setSize);
            set.Erase(changed);
            const size_t heldBefore = set.Size();
            for (const uint32 instance : changed)
                source.AppendInstance(set, instance);
            const size_t appended = set.Size() - heldBefore;

            const uint64 visitedBefore = wdb.GetWorkCounts().RecordsVisited;
            ASSERT_EQ(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses), 0u);
            const KeyedWorldSubmissions::Delta delta = set.Published();
            EXPECT_EQ(wdb.GetWorkCounts().RecordsVisited - visitedBefore, delta.Erased.size() + appended)
                << "set size " << setSize << ", frame " << frame;
            EXPECT_LE(delta.Erased.size() + appended, 4u * kChanged);
        }
        EXPECT_EQ(wdb.GetWorkCounts().FullBuilds, 1u) << "set size " << setSize;
    }
}

// A warm frame that patches the views allocates nothing: the publish, the submit and the build,
// also a frame that compacts the view. After a full derivation of 2,048 records and three
// patched frames, every patched frame through two compactions asks the heap for nothing.
TEST(RenderServicesWorldDrawBuilderTests, AWarmPatchedFrameAllocatesNothing)
{
    PatchFixture fixture;
    if (!fixture.Initialize())
        GTEST_SKIP() << "No Vulkan device available";
    constexpr uint32 kInstances = 2048;
    constexpr uint32 kChanged = 32;
    constexpr uint32 kWarmFrames = 3;
    // Fewer patched builds than the interval of the Debug cross-check, which allocates at its first run.
    constexpr uint32 kMaxFrames = 250;
    KeyedWorldSubmissions set;
    for (uint32 instance = 0; instance < kInstances; ++instance)
        set.Append(PreparedRow(fixture, instance));
    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = fixture.MeshRegistry();
    ASSERT_GT(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses), 0u);

    std::vector<uint32> changed(kChanged);
    size_t lastSize = wdb.GetSubmissions(kPatchViewA).size();
    uint32 compactions = 0;
    std::string allocatingFrames;
    for (uint32 frame = 0; frame < kMaxFrames && compactions < 2; ++frame)
    {
        // Other rows each frame, so the view collects erased slots.
        for (uint32 i = 0; i < kChanged; ++i)
            changed[i] = (frame * kChanged + i) % kInstances;
        uint64_t allocations = 0;
        uint32 derived = 0;
        {
            Memory::AllocationCountScope count(Memory::CountWindow::ThisThread);
            RePrepareRows(set, fixture, changed);
            derived = BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses);
            allocations = count.Count();
        }
        ASSERT_EQ(derived, 0u) << "frame " << frame << " patches";
        const size_t size = wdb.GetSubmissions(kPatchViewA).size();
        if (frame >= kWarmFrames)
        {
            compactions += size < lastSize ? 1u : 0u;
            if (allocations != 0)
                allocatingFrames += "frame " + std::to_string(frame) + ": " + std::to_string(allocations) + "; ";
        }
        lastSize = size;
    }
    EXPECT_EQ(compactions, 2u) << "the frames reach two compactions";
    EXPECT_EQ(allocatingFrames, "");
}

// A view keeps an eighth of its slots free after a compaction, so two compactions are at least
// liveRecords / (8 * appendsPerFrame) frames apart. 2,048 rows, then 3,000 frames that each
// re-prepare 8 rows and add one row.
TEST(RenderServicesWorldDrawBuilderTests, TwoCompactionsOfAGrowingViewAreAnEighthOfItsRecordsApart)
{
    PatchFixture fixture;
    if (!fixture.Initialize())
        GTEST_SKIP() << "No Vulkan device available";
    constexpr uint32 kFirstRows = 2048;
    constexpr uint32 kChanged = 8;
    constexpr uint32 kFrames = 3000;
    constexpr size_t kAppendsPerFrame = kChanged + 1;
    // The free share of a view's slots (kFreeSlotDivisor in WorldDrawBuilder.cpp).
    constexpr size_t kFreeSlotDivisor = 8;
    KeyedWorldSubmissions set;
    uint32 rows = 0;
    for (; rows < kFirstRows; ++rows)
        set.Append(PreparedRow(fixture, rows));
    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = fixture.MeshRegistry();
    ASSERT_GT(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses), 0u);

    std::vector<uint32> changed(kChanged);
    size_t lastSize = wdb.GetSubmissions(kPatchViewA).size();
    uint32 compactions = 0;
    uint32 lastCompactionFrame = 0;
    size_t liveAtLastCompaction = 0;
    for (uint32 frame = 1; frame <= kFrames; ++frame)
    {
        for (uint32 i = 0; i < kChanged; ++i)
            changed[i] = (frame * kChanged + i) % rows;
        RePrepareRows(set, fixture, changed);
        set.Append(PreparedRow(fixture, rows++));
        ASSERT_EQ(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses), 0u)
            << "frame " << frame << " patches";
        const size_t size = wdb.GetSubmissions(kPatchViewA).size();
        if (size < lastSize)
        {
            if (compactions > 0)
                ASSERT_GE(size_t{frame - lastCompactionFrame}, liveAtLastCompaction / (kFreeSlotDivisor * kAppendsPerFrame))
                    << "compaction " << compactions + 1 << " at frame " << frame;
            ++compactions;
            lastCompactionFrame = frame;
            liveAtLastCompaction = rows;
        }
        lastSize = size;
    }
    EXPECT_GE(compactions, 3u) << "the view compacts more than once";
}

// A material that first enters a view by a patch is checked by the next build: when its
// pipeline turns valid, its record draws without a full derivation of the view first.
TEST(RenderServicesWorldDrawBuilderTests, AMaterialThatEntersByAPatchIsCheckedByTheNextBuild)
{
    PatchFixture fixture;
    if (!fixture.Initialize())
        GTEST_SKIP() << "No Vulkan device available";
    Material late = Material::TestFactory::Create(GUID::Generate(), "LatePipeline", 32u);
    Material::TestFactory::SetGpuSceneMaterialIndex(late, 9u);
    Material::TestFactory::SetGraphicsPipelineId(late, Rendering::GraphicsPipelineId{});
    KeyedWorldSubmissions set;
    for (uint32 instance = 0; instance < 6; ++instance)
        set.Append(PreparedRow(fixture, instance));
    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = fixture.MeshRegistry();
    BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses);
    const size_t keysBefore = wdb.GetBatchKeys(kPatchViewA).size();

    WorldSubmissionRecord record = PreparedRow(fixture, 40u);
    record.material = &late;
    set.Append(record);
    ASSERT_EQ(BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses), 0u)
        << "the new record enters by a patch";
    EXPECT_EQ(wdb.GetBatchKeys(kPatchViewA).size(), keysBefore) << "no pipeline: it does not draw yet";

    Material::TestFactory::SetGraphicsPipelineId(late, Rendering::GraphicsPipelineId{1u});
    BuildFrame(wdb, meshes, {&set}, kTestMaterialGeneration, fixture.ColorClasses);
    EXPECT_EQ(wdb.GetBatchKeys(kPatchViewA).size(), keysBefore + 1u) << "the pipeline turned valid: it draws";
}

// A skinned part whose bind sphere is outside the frustum but whose pose reach brings it in stays in the CPU stream:
// the frustum test takes the cull radius (DeformedCullRadius), as the GPU kernels do. A rigid row there stays out.
TEST(RenderServicesWorldDrawBuilderTests, CpuDrawStream_KeepsAPartThatItsPoseReachBringsIn)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";

    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));
    Rendering::GPUScene* scene = rs.GetGPUScene();
    ASSERT_NE(scene, nullptr);
    Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const auto* entry = rs.GetMeshGPURegistry().Find(mesh);
    ASSERT_NE(entry, nullptr);
    Material mat = Material::TestFactory::Create(GUID::Generate(), "Mat", 32u);
    Material::TestFactory::SetGraphicsPipelineId(mat, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(mat, 5u);

    // 0.5 m above the frustum's top. TestSphereFrustum takes 1.5 times the cull radius: 1.5 x 0.1 does not reach it,
    // 1.5 x (0.1 + 0.6) does.
    const auto addRow = [&](float poseReach) {
        Rendering::GPUInstance inst{};
        inst.transform = Mathematics::Matrix4x4::Identity();
        inst.boundingCenter = Rendering::Vector3(0.0f, 1.5f, 0.5f);
        inst.boundingRadius = 0.1f;
        inst.normalMatrixCol1.w = poseReach;
        return scene->AddInstance(inst);
    };
    const uint32_t posed = addRow(0.6f);
    const uint32_t rigid = addRow(0.0f);

    const CameraId camId = rs.Views().AllocateCamera("cam");
    rs.Views().SetCameraData(camId, ::GameEngine::Tests::TestCameraWithEye(MakeIdentityFrustumCamera()), {0.1f, 1000.0f});
    const ViewId viewId = rs.Views().AllocateView("view", camId);
    const WorldSubmissionRecord recs[] = {MakeRecord(viewId, mesh, mat, posed, 0u),
                                          MakeRecord(viewId, mesh, mat, rigid, 0u)};
    WorldDrawBuilder wdb(nullptr);
    wdb.BeginFrame();
    wdb.Submit(std::span<const WorldSubmissionRecord>(recs, 2u));
    wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, kTestMaterialGeneration);
    CpuDrawStreamBuilder cds;
    cds.Build(wdb, rs.GetMeshGPURegistry(), *scene, rs.Views(), nullptr);

    const CpuDrawStreamBuilder::InstanceList batch = cds.GetInstances(
        viewId, 5u, entry->gpuMeshIndex, CpuDrawStreamBuilder::InstanceSet::Camera);
    ASSERT_EQ(batch.Count, 1u);
    const std::span<const uint32_t> list = cds.GetIndexList(viewId);
    ASSERT_GE(list.size(), batch.First + 1u);
    EXPECT_EQ(list[batch.First], posed);

    rs.Shutdown();
    device->Shutdown();
}
