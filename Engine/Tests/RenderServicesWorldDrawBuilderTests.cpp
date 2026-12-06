#include <gtest/gtest.h>

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <thread>
#include <vector>

#include "Engine/Rendering/CpuDrawStreamBuilder.h"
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
#include "TestCameraEye.h"

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;

#include "TestDeviceHelper.h"

namespace
{

// Build a minimal mesh and register it in the RenderServices' MeshGPURegistry
// so the WorldDrawBuilder's resident-mesh guard accepts submissions for it.
Rendering::MeshGPUHandle RegisterTestMesh(RenderServices& rs)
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
    return rs.GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, m);
}

constexpr Rendering::ViewId kSubmitBufferTestViewId = 21u;

// The material index generation every test build passes (MaterialSystem::MaterialSSBOGeneration).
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
    auto device = CreateVulkanDeviceFast();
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
    auto device = CreateVulkanDeviceFast();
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
    auto device = CreateVulkanDeviceFast();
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
    auto device = CreateVulkanDeviceFast();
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
    auto device = CreateVulkanDeviceFast();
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
    auto device = CreateVulkanDeviceFast();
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
    auto device = CreateVulkanDeviceFast();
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
    auto device = CreateVulkanDeviceFast();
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

// The cull fans out over a thread pool above 512 submissions, one range per
// chunk. Every chunk must write exactly its own candidate slots, so a pooled
// build lists the same instances, in the same order, as a serial one: a range
// that indexed from its own start, or offset its slots twice, would leave or
// clobber another chunk's candidates and only show with a pool.
TEST(RenderServicesWorldDrawBuilderTests, CpuDrawStream_PooledCullMatchesSerial)
{
    auto device = CreateVulkanDeviceFast();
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

// #1014 — the glass-tint shadow cascade must key on transmissive CASTER presence.
// The builder derives that flag in the same pass as the batch keys, so it carries
// identical staleness and costs one branch in a loop the frame already walks.
// Every case below submits the SAME transmissive material and mesh; only the
// instance's castsShadows bit (WorldSubmissionRecord::flags bit 0) moves.
TEST(RenderServicesWorldDrawBuilderTests, TransmissiveCasterPredicateFollowsTheCastShadowsBit)
{
    auto device = CreateVulkanDeviceFast();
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
    auto device = CreateVulkanDeviceFast();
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
    EXPECT_TRUE(wdb.GetDeformingBatchKeys(viewId).empty());

    // The same material without the snapshot is today's deforming caster.
    Material::TestFactory::SetHasZeroDeformationEnvelope(still, false);
    EXPECT_EQ(ClassifyMaterialDepthClass(still), Rendering::MaterialDepthClass::MaterialDependent);
    wdb.BeginFrame();
    wdb.Submit(std::span<const WorldSubmissionRecord>(&rec, 1u));
    wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, kTestMaterialGeneration);
    EXPECT_TRUE(wdb.HasAnimatedVertexModifierCasterSubmissions(viewId));
    EXPECT_EQ(wdb.GetDeformingBatchKeys(viewId).size(), 1u);
    rs.Shutdown();
    device->Shutdown();
}

// The deforming subset is derived from the same submissions, in the same pass,
// as the batch keys — so the producer records exactly the keys the view has and
// a view with no deforming material costs one predicate per key and no work.
TEST(RenderServicesWorldDrawBuilderTests, DeformingSubsetNamesOnlyTheLaneMembers)
{
    auto device = CreateVulkanDeviceFast();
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
    const auto deforming = wdb.GetDeformingBatchKeys(viewId);
    ASSERT_EQ(deforming.size(), 1u) << "only the simple-modifier material is in the lane";
    EXPECT_EQ(deforming[0].material, &wind);
    EXPECT_EQ(deforming[0].materialIndex, 4u);

    // It resets with the keys it was derived alongside, and with the view.
    wdb.BeginFrame();
    EXPECT_TRUE(wdb.GetDeformingBatchKeys(viewId).empty());
    wdb.Submit(std::span<const WorldSubmissionRecord>(recs, 3u));
    wdb.BuildBatchKeys(rs.GetMeshGPURegistry(), /*materialColorClass=*/{}, kTestMaterialGeneration);
    ASSERT_EQ(wdb.GetDeformingBatchKeys(viewId).size(), 1u);
    wdb.ClearView(viewId);
    EXPECT_TRUE(wdb.GetDeformingBatchKeys(viewId).empty());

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

// One frame of the builder: the records as one submit naming `setRevision`, then the build.
// Returns the views the build derived (0: the last build was kept).
uint32 BuildFrame(WorldDrawBuilder& builder, const Rendering::MeshGPURegistry& meshRegistry,
                  std::span<const WorldSubmissionRecord> records, uint64 setRevision,
                  uint64 materialGeneration = kTestMaterialGeneration,
                  std::span<const uint32> materialColorClass = {})
{
    builder.BeginFrame();
    builder.Submit(records, setRevision);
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
} // namespace

// A frame that submits the same named record sets as the frame of the last build
// keeps that build: no view is derived and the keys and records stay as they were.
// A new set, or a submit that names no set, derives again. The submit order of the sets has no effect.
TEST(RenderServicesWorldDrawBuilderTests, KeptBuildFollowsTheSubmittedSets)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material matA = Material::TestFactory::Create(GUID::Generate(), "KeptA", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matA, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matA, 1u);
    Material matB = Material::TestFactory::Create(GUID::Generate(), "KeptB", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matB, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matB, 2u);
    const Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const WorldSubmissionRecord both[] = {KeptBuildRecord(matA, mesh, 0u), KeptBuildRecord(matB, mesh, 1u)};
    const std::span<const WorldSubmissionRecord> onlyA(both, 1u);

    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = rs.GetMeshGPURegistry();
    EXPECT_EQ(BuildFrame(wdb, meshes, both, 7u), 1u) << "the first frame derives";
    EXPECT_EQ(BuildFrame(wdb, meshes, both, 7u), 0u) << "the same set keeps the build";
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 2u);
    EXPECT_EQ(wdb.GetSubmissions(kKeptBuildViewId).size(), 2u) << "the kept build holds one copy of each record";
    EXPECT_EQ(BuildFrame(wdb, meshes, both, 7u), 0u);
    EXPECT_EQ(wdb.GetSubmissions(kKeptBuildViewId).size(), 2u);

    EXPECT_EQ(BuildFrame(wdb, meshes, onlyA, 8u), 1u) << "a new set derives";
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 1u);
    EXPECT_EQ(BuildFrame(wdb, meshes, onlyA, 0u), 1u) << "a submit that names no set derives";
    EXPECT_EQ(BuildFrame(wdb, meshes, onlyA, 0u), 1u);

    const std::span<const WorldSubmissionRecord> onlyB(both + 1, 1u);
    wdb.BeginFrame();
    wdb.Submit(onlyA, 7u);
    wdb.Submit(onlyB, 9u);
    EXPECT_EQ(wdb.BuildBatchKeys(meshes, /*materialColorClass=*/{}, kTestMaterialGeneration), 1u);
    wdb.BeginFrame();
    wdb.Submit(onlyB, 9u);
    wdb.Submit(onlyA, 7u);
    EXPECT_EQ(wdb.BuildBatchKeys(meshes, /*materialColorClass=*/{}, kTestMaterialGeneration), 0u)
        << "two sets keep the build in either submit order";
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
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material matA = Material::TestFactory::Create(GUID::Generate(), "KeptA", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matA, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matA, 1u);
    Material matB = Material::TestFactory::Create(GUID::Generate(), "KeptB", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matB, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matB, 2u);
    const Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const WorldSubmissionRecord both[] = {KeptBuildRecord(matA, mesh, 0u), KeptBuildRecord(matB, mesh, 1u)};

    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = rs.GetMeshGPURegistry();
    ASSERT_EQ(BuildFrame(wdb, meshes, both, 7u), 1u);
    ASSERT_EQ(BuildFrame(wdb, meshes, both, 7u), 0u);

    Material::TestFactory::SetGraphicsPipelineId(matB, Rendering::GraphicsPipelineId{});
    EXPECT_EQ(BuildFrame(wdb, meshes, both, 7u), 1u) << "a pipeline that goes invalid derives";
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 1u);
    EXPECT_EQ(BuildFrame(wdb, meshes, both, 7u), 0u);
    Material::TestFactory::SetGraphicsPipelineId(matB, Rendering::GraphicsPipelineId{1u});
    EXPECT_EQ(BuildFrame(wdb, meshes, both, 7u), 1u) << "a pipeline that turns valid derives";
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 2u);

    EXPECT_EQ(BuildFrame(wdb, meshes, both, 7u, kTestMaterialGeneration + 1u), 1u)
        << "a new material index generation derives";
    EXPECT_EQ(BuildFrame(wdb, meshes, both, 7u, kTestMaterialGeneration + 1u), 0u);

    RegisterTestMesh(rs);
    EXPECT_EQ(BuildFrame(wdb, meshes, both, 7u, kTestMaterialGeneration + 1u), 1u)
        << "a mesh registry edit derives";

    std::vector<uint32> colorClasses = {0u, 1u, 2u}; // identity: the classes of an empty map
    EXPECT_EQ(BuildFrame(wdb, meshes, both, 7u, kTestMaterialGeneration + 1u, colorClasses), 0u);
    colorClasses[2] = 1u; // B joins the class of A
    EXPECT_EQ(BuildFrame(wdb, meshes, both, 7u, kTestMaterialGeneration + 1u, colorClasses), 1u)
        << "a color class that moves derives";
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 1u) << "A and B share one key";

    Material matNoIndex = Material::TestFactory::Create(GUID::Generate(), "KeptNoIndex", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matNoIndex, Rendering::GraphicsPipelineId{1u});
    const WorldSubmissionRecord withNoIndex[] = {KeptBuildRecord(matA, mesh, 0u),
                                                 KeptBuildRecord(matNoIndex, mesh, 1u)};
    EXPECT_EQ(BuildFrame(wdb, meshes, withNoIndex, 8u, kTestMaterialGeneration + 1u), 1u);
    EXPECT_EQ(BuildFrame(wdb, meshes, withNoIndex, 8u, kTestMaterialGeneration + 1u), 1u)
        << "a material with no index never keeps the build";

    rs.Shutdown();
    device->Shutdown();
}

// A record merged after the build (a late thumbnail submit) is not part of the
// kept build: the next frame derives, and the late view starts empty.
TEST(RenderServicesWorldDrawBuilderTests, LateMergeEndsTheKeptBuild)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material matA = Material::TestFactory::Create(GUID::Generate(), "KeptA", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matA, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matA, 1u);
    const Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const WorldSubmissionRecord scene[] = {KeptBuildRecord(matA, mesh, 0u)};
    WorldSubmissionRecord late = KeptBuildRecord(matA, mesh, 1u);
    late.viewId = kKeptBuildLateViewId;

    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = rs.GetMeshGPURegistry();
    ASSERT_EQ(BuildFrame(wdb, meshes, scene, 7u), 1u);
    ASSERT_EQ(BuildFrame(wdb, meshes, scene, 7u), 0u);
    wdb.Submit(std::span<const WorldSubmissionRecord>(&late, 1u));
    wdb.BuildBatchKeysForView(kKeptBuildLateViewId, meshes);
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildLateViewId).size(), 1u);

    EXPECT_EQ(BuildFrame(wdb, meshes, scene, 7u), 1u) << "the frame after a late merge derives";
    EXPECT_TRUE(wdb.GetSubmissions(kKeptBuildLateViewId).empty());
    EXPECT_EQ(wdb.GetSubmissions(kKeptBuildViewId).size(), 1u);
    EXPECT_EQ(BuildFrame(wdb, meshes, scene, 7u), 0u);
    EXPECT_TRUE(wdb.GetSubmissions(kKeptBuildLateViewId).empty()) << "the kept build holds no late record";

    rs.Shutdown();
    device->Shutdown();
}

// A frame that runs BeginFrame and no build leaves no views to keep: the next frame
// derives again even when it submits the same set, and the view draws all its records.
TEST(RenderServicesWorldDrawBuilderTests, FrameWithoutABuildEndsTheKeptBuild)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material matA = Material::TestFactory::Create(GUID::Generate(), "KeptA", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matA, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matA, 1u);
    Material matB = Material::TestFactory::Create(GUID::Generate(), "KeptB", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matB, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matB, 2u);
    const Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const WorldSubmissionRecord both[] = {KeptBuildRecord(matA, mesh, 0u), KeptBuildRecord(matB, mesh, 1u)};

    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = rs.GetMeshGPURegistry();
    ASSERT_EQ(BuildFrame(wdb, meshes, both, 7u), 1u);
    wdb.BeginFrame();
    EXPECT_EQ(BuildFrame(wdb, meshes, both, 7u), 1u) << "the frame after a frame with no build derives";
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 2u);
    EXPECT_EQ(wdb.GetSubmissions(kKeptBuildViewId).size(), 2u);

    rs.Shutdown();
    device->Shutdown();
}

// A second build in one frame with no new submit returns 0 and leaves the views of
// the first build in place, after a full build and after a kept build alike.
TEST(RenderServicesWorldDrawBuilderTests, RepeatBuildInOneFrameKeepsTheFrameViews)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material matA = Material::TestFactory::Create(GUID::Generate(), "KeptA", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matA, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matA, 1u);
    Material matB = Material::TestFactory::Create(GUID::Generate(), "KeptB", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matB, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matB, 2u);
    const Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const WorldSubmissionRecord both[] = {KeptBuildRecord(matA, mesh, 0u), KeptBuildRecord(matB, mesh, 1u)};

    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = rs.GetMeshGPURegistry();
    ASSERT_EQ(BuildFrame(wdb, meshes, both, 7u), 1u);
    EXPECT_EQ(wdb.BuildBatchKeys(meshes, /*materialColorClass=*/{}, kTestMaterialGeneration), 0u);
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 2u) << "a repeat after a full build";
    EXPECT_EQ(wdb.GetSubmissions(kKeptBuildViewId).size(), 2u);

    ASSERT_EQ(BuildFrame(wdb, meshes, both, 7u), 0u);
    EXPECT_EQ(wdb.BuildBatchKeys(meshes, /*materialColorClass=*/{}, kTestMaterialGeneration), 0u);
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 2u) << "a repeat after a kept build";
    EXPECT_EQ(wdb.GetSubmissions(kKeptBuildViewId).size(), 2u);

    rs.Shutdown();
    device->Shutdown();
}

// ClearView ends the kept build: the next frame with the same set derives the view again.
TEST(RenderServicesWorldDrawBuilderTests, ClearViewEndsTheKeptBuild)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material matA = Material::TestFactory::Create(GUID::Generate(), "KeptA", 32u);
    Material::TestFactory::SetGraphicsPipelineId(matA, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(matA, 1u);
    const Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const WorldSubmissionRecord scene[] = {KeptBuildRecord(matA, mesh, 0u)};

    WorldDrawBuilder wdb(nullptr);
    const auto& meshes = rs.GetMeshGPURegistry();
    ASSERT_EQ(BuildFrame(wdb, meshes, scene, 7u), 1u);
    ASSERT_EQ(BuildFrame(wdb, meshes, scene, 7u), 0u);
    wdb.ClearView(kKeptBuildViewId);
    EXPECT_EQ(BuildFrame(wdb, meshes, scene, 7u), 1u) << "the frame after ClearView derives";
    EXPECT_EQ(wdb.GetBatchKeys(kKeptBuildViewId).size(), 1u);

    rs.Shutdown();
    device->Shutdown();
}

// A released view drops its submissions and batch keys in the world draw builder of RenderServices.
TEST(RenderServicesWorldDrawBuilderTests, AReleasedViewDropsItsWorldDraws)
{
    auto device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    RenderServices rs;
    ASSERT_TRUE(rs.Initialize(device.get()));

    Material material = Material::TestFactory::Create(GUID::Generate(), "Released", 32u);
    Material::TestFactory::SetGraphicsPipelineId(material, Rendering::GraphicsPipelineId{1u});
    Material::TestFactory::SetGpuSceneMaterialIndex(material, 1u);
    const Rendering::MeshGPUHandle mesh = RegisterTestMesh(rs);
    const CameraId camera = rs.Views().AllocateCamera("camera");
    const ViewId view = rs.Views().AllocateView("view", camera);
    WorldSubmissionRecord record = KeptBuildRecord(material, mesh, 0u);
    record.viewId = view;

    WorldDrawBuilder& builder = rs.GetWorldDrawBuilder();
    BuildFrame(builder, rs.GetMeshGPURegistry(), std::span<const WorldSubmissionRecord>(&record, 1u), 7u);
    ASSERT_EQ(builder.GetSubmissions(view).size(), 1u);
    ASSERT_EQ(builder.GetBatchKeys(view).size(), 1u);

    ASSERT_TRUE(rs.Views().ReleaseView(view));
    EXPECT_TRUE(builder.GetSubmissions(view).empty()) << "the release clears the view's submissions";
    EXPECT_TRUE(builder.GetBatchKeys(view).empty()) << "the release clears the view's batch keys";

    rs.Shutdown();
    device->Shutdown();
}
