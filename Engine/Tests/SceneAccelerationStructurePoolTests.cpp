// GPU tests for the lifetime of SceneAccelerationStructureService's static BLAS pool: which BLASes a registry
// change drops, and which builds it starts.
#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/MorphTargetWeights.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/MorphTargetSystem.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Rendering/Core/Device.h"
#include "StaticBlasPoolTestHarness.h"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;
using namespace StaticBlasPoolTest;
namespace RG = GameEngine::Rendering::RenderGraph;

constexpr float32 kMorphDt = 1.0f / 60.0f;

// A static pool in RenderServices with a claimed channel, a render graph to record builds, and a world with one
// entity whose mesh has a morph target, driven by the MorphTargetSystem.
class SceneAsMorphPool : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateRayQueryDevice(/*enableVulkanValidation=*/true);
        if (!m_Device)
            GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
        if (m_Device->GetAPI() == GraphicsAPI::Vulkan && !m_Device->GetValidationStats().Enabled)
            GTEST_SKIP() << "Vulkan validation layer unavailable";
        m_Device->ResetValidationStats();
        m_Services = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device.get()));
        m_ServicesInitialized = true;
        m_SceneAS             = m_Services->EnsureSceneAccelerationStructureService();
        ASSERT_NE(m_SceneAS, nullptr);
        m_Channel = m_SceneAS->AcquireTlasChannel("Test.MorphPool");
        ASSERT_TRUE(m_Channel.IsValid());
        m_Persistent = std::make_unique<RG::RGResourcePool>(m_Device.get());
        m_Transient  = std::make_unique<RG::RGTransientPool>(m_Device.get());
        m_UploadRing = std::make_unique<RG::RGUploadRing>(m_Device.get(), 2u, 256u * 1024u);
        m_RgFrame    = std::make_unique<RG::RGFrame>(m_Device.get(), m_Persistent.get(), m_Transient.get(),
                                                  m_UploadRing.get());

        // The morph target lifts the grid's first vertex.
        Mesh morphSource = MakeStaticGridMesh(4u, 2.0f);
        MorphTarget lift{};
        lift.Name           = "lift";
        lift.VertexIndices  = {0u};
        lift.PositionDeltas = {0.0f, 0.0f, 1.0f};
        morphSource.MorphTargets.push_back(std::move(lift));
        m_ModelGuid = GUID::Generate();
        m_Model     = std::make_unique<ModelAsset>(m_ModelGuid, std::filesystem::path("Synthetic://SceneAsMorphPool"));
        Vector<Mesh> meshes;
        meshes.push_back(std::move(morphSource));
        m_Model->SetMeshesForTest(std::move(meshes));
        m_MorphSystem = std::make_unique<MorphTargetSystem>(m_Services.get());
        m_MorphSystem->SetModelResolverForTest([this](const GUID& guid)
                                               { return guid == m_ModelGuid ? m_Model.get() : nullptr; });
        m_World  = std::make_unique<ECS::World>(nullptr);
        ECS::Entity entity = m_World->Create();
        m_Entity           = entity.GetHandle();
        Components::MeshRenderer renderer{};
        renderer.modelAssetGuid.Set(m_ModelGuid);
        renderer.meshId = 0;
        entity.Set(renderer);
        entity.Set(Components::MorphTargetWeights{});
        entity.Set(Components::LocalBounds{});
        m_World->ProcessCommands();
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        m_MorphSystem.reset();
        m_World.reset();
        if (m_SceneAS && m_Channel.IsValid())
            m_SceneAS->ReleaseTlasChannel(m_Channel);
        m_RgFrame.reset();
        m_UploadRing.reset();
        m_Transient.reset();
        m_Persistent.reset();
        if (m_ServicesInitialized)
            m_Services->Shutdown();
        m_Services.reset();
        m_Device->WaitForIdle();
        m_Device->Shutdown();
    }

    void SetWeight(float32 weight)
    {
        auto* weights = m_World->GetComponentForWrite<Components::MorphTargetWeights>(m_Entity);
        ASSERT_NE(weights, nullptr);
        weights->weights[0] = weight;
    }

    // One frame: the morph system, the pool's sweep, and the builds that the sweep left pending.
    // Returns the number of builds.
    size_t RunFrame()
    {
        m_MorphSystem->Update(*m_World, kMorphDt);
        m_SceneAS->BeginFrame();
        return ExecutePendingStaticBuilds(*m_Device, *m_RgFrame, *m_SceneAS, m_FrameIndex);
    }

    // The GPU scene row of the mesh that the entity draws.
    uint32_t DrawnRow() const
    {
        const auto* renderer = m_World->GetComponent<Components::MeshRenderer>(m_Entity);
        const MeshGPUEntry* entry =
            renderer ? m_Services->GetMeshGPURegistry().Find(MeshGPUHandle(renderer->meshGpuHandleId)) : nullptr;
        return entry ? entry->gpuMeshIndex : ~0u;
    }

    std::unique_ptr<IDevice> m_Device;
    std::unique_ptr<RenderServices> m_Services;
    bool m_ServicesInitialized             = false;
    SceneAccelerationStructureService* m_SceneAS = nullptr;
    TlasSlotHandle m_Channel{};
    std::unique_ptr<RG::RGResourcePool> m_Persistent;
    std::unique_ptr<RG::RGTransientPool> m_Transient;
    std::unique_ptr<RG::RGUploadRing> m_UploadRing;
    std::unique_ptr<RG::RGFrame> m_RgFrame;
    GUID m_ModelGuid;
    std::unique_ptr<ModelAsset> m_Model;
    std::unique_ptr<MorphTargetSystem> m_MorphSystem;
    std::unique_ptr<ECS::World> m_World;
    ECS::EntityHandle m_Entity{};
    uint64_t m_FrameIndex = 0u;
};
}  // namespace

// A morph weight that changes every frame leaves every static BLAS Ready at its address and starts no build: the
// morphed mesh gets no static BLAS while its content changes, and the address epoch holds still, so no consumer
// rebuilds its TLAS. When the weight holds, the morphed mesh gets its BLAS again.
TEST_F(SceneAsMorphPool, AMorphWeightThatChangesEveryFrameKeepsEveryStaticBlasReadyAndBuildsNone)
{
    constexpr uint32_t kStaticCount    = 10u;
    constexpr int kAnimatedFrameCount  = 30;
    std::vector<uint32_t> staticRows;
    for (uint32_t i = 0u; i < kStaticCount; ++i)
    {
        const MeshGPUHandle mesh = m_Services->GetMeshGPURegistry().RegisterSubmesh(
            {GUID::Generate(), 0u}, MakeStaticGridMesh(3u + i, 2.0f), true);
        ASSERT_NE(m_Services->GetMeshGPURegistry().Find(mesh), nullptr);
        staticRows.push_back(m_Services->GetMeshGPURegistry().Find(mesh)->gpuMeshIndex);
    }

    // Warm-up with a held non-zero weight: the morph's source mesh and its morphed mesh both get a BLAS.
    SetWeight(0.5f);
    for (int frame = 0; frame < 4; ++frame)
        RunFrame();
    const auto* weights = m_World->GetComponent<Components::MorphTargetWeights>(m_Entity);
    ASSERT_NE(weights, nullptr);
    const MeshGPUEntry* source =
        m_Services->GetMeshGPURegistry().Find(MeshGPUHandle(weights->sourceMeshGpuHandleId));
    ASSERT_NE(source, nullptr);
    staticRows.push_back(source->gpuMeshIndex);
    const uint32_t morphedRow = DrawnRow();
    ASSERT_NE(morphedRow, ~0u);
    ASSERT_NE(morphedRow, source->gpuMeshIndex) << "a non-zero weight draws the morphed mesh";
    ASSERT_TRUE(m_SceneAS->IsBlasReady(morphedRow)) << "a held weight gets a BLAS for the morphed mesh";
    std::vector<uint64_t> addresses;
    for (uint32_t row : staticRows)
    {
        ASSERT_TRUE(m_SceneAS->IsBlasReady(row));
        addresses.push_back(m_SceneAS->GetBlasAddress(row));
    }

    // The first changed weight drops the morphed mesh's BLAS: one epoch bump. No later frame changes the epoch.
    SetWeight(0.51f);
    EXPECT_EQ(RunFrame(), 0u);
    EXPECT_FALSE(m_SceneAS->IsBlasReady(morphedRow));
    const uint64_t epochWhileAnimated = m_SceneAS->GetBlasAddressEpoch();
    for (int frame = 0; frame < kAnimatedFrameCount; ++frame)
    {
        SetWeight(0.52f + 0.01f * static_cast<float32>(frame));
        EXPECT_EQ(RunFrame(), 0u) << "animated frame " << frame << " started BLAS builds";
        uint32_t ready = 0u;
        for (size_t i = 0; i < staticRows.size(); ++i)
        {
            const bool same = m_SceneAS->IsBlasReady(staticRows[i])
                              && m_SceneAS->GetBlasAddress(staticRows[i]) == addresses[i];
            ready += same ? 1u : 0u;
        }
        EXPECT_EQ(ready, staticRows.size()) << "animated frame " << frame << ": static BLASes not Ready";
        EXPECT_EQ(m_SceneAS->GetBlasAddressEpoch(), epochWhileAnimated)
            << "animated frame " << frame << " moved the address epoch: every consumer TLAS rebuilds";
    }

    // The weight holds: one sweep later the morphed mesh builds, and the next frame confirms it.
    EXPECT_EQ(RunFrame(), 1u) << "a weight that holds builds the morphed mesh one sweep later";
    EXPECT_EQ(DrawnRow(), morphedRow);
    EXPECT_FALSE(m_SceneAS->IsBlasReady(morphedRow));
    EXPECT_EQ(RunFrame(), 0u);
    EXPECT_TRUE(m_SceneAS->IsBlasReady(morphedRow)) << "a weight that holds never got its BLAS back";

    if (m_Device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(m_Device->GetValidationStats().Enabled);
        EXPECT_EQ(m_Device->GetValidationStats().ErrorCount, 0u);
    }
}

// A row is freed and another mesh takes it while no consumer holds a channel. A consumer that claims a channel reads
// the pool in the claim frame, before any sweep: it must find no Ready BLAS for the old content, and the address
// epoch must have moved.
TEST(SceneAccelerationStructurePoolTests, AClaimAfterAnUnclaimedUnregisterFindsNoBlasOfTheOldContent)
{
    ScopedStaticPoolHarness h{};
    if (!h.Initialize("Test.UnclaimedUnregister"))
    {
        if (!h.Device)
            GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
        if (h.Device->GetAPI() == GraphicsAPI::Vulkan && !h.Device->GetValidationStats().Enabled)
            GTEST_SKIP() << "Vulkan validation layer unavailable";
        FAIL() << "ScopedStaticPoolHarness initialization failed";
    }

    const MeshGPUKey oldKey{GUID::Generate(), 0u};
    const MeshGPUHandle oldMesh = h.MeshRegistry.RegisterSubmesh(oldKey, MakeStaticGridMesh(4u, 2.0f), true);
    ASSERT_NE(h.MeshRegistry.Find(oldMesh), nullptr);
    const uint32_t row = h.MeshRegistry.Find(oldMesh)->gpuMeshIndex;
    uint64_t frameIndex = 0u;
    h.SceneAS->BeginFrame();
    ASSERT_EQ(ExecutePendingStaticBuilds(*h.Device, *h.RgFrame, *h.SceneAS, frameIndex), 1u);
    h.SceneAS->BeginFrame();
    ASSERT_TRUE(h.SceneAS->IsBlasReady(row));
    const uint64_t epochBefore = h.SceneAS->GetBlasAddressEpoch();

    h.SceneAS->ReleaseTlasChannel(h.Channel);
    h.Channel = {};
    h.SceneAS->BeginFrame();
    ASSERT_TRUE(h.MeshRegistry.UnregisterSubmesh(oldKey));
    const MeshGPUHandle newMesh =
        h.MeshRegistry.RegisterSubmesh({GUID::Generate(), 0u}, MakeStaticGridMesh(7u, 3.0f), true);
    ASSERT_NE(h.MeshRegistry.Find(newMesh), nullptr);
    ASSERT_EQ(h.MeshRegistry.Find(newMesh)->gpuMeshIndex, row) << "the GPU scene did not give the freed row away";

    // The claim frame: the pool's BeginFrame runs unclaimed, then a consumer claims and reads the pool.
    h.SceneAS->BeginFrame();
    h.Channel = h.SceneAS->AcquireTlasChannel("Test.UnclaimedUnregister.Claim");
    ASSERT_TRUE(h.Channel.IsValid());
    EXPECT_FALSE(h.SceneAS->IsBlasReady(row)) << "the claim frame names the BLAS of the row's old content";
    EXPECT_EQ(h.SceneAS->GetBlasAddress(row), 0u);
    EXPECT_NE(h.SceneAS->GetBlasAddressEpoch(), epochBefore)
        << "a consumer TLAS built before the release could name the destroyed BLAS: the epoch must move";

    // The next claimed sweep builds the new content.
    h.SceneAS->BeginFrame();
    EXPECT_EQ(ExecutePendingStaticBuilds(*h.Device, *h.RgFrame, *h.SceneAS, frameIndex), 1u);
    h.SceneAS->BeginFrame();
    EXPECT_TRUE(h.SceneAS->IsBlasReady(row));

    if (h.Device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(h.Device->GetValidationStats().Enabled);
        EXPECT_EQ(h.Device->GetValidationStats().ErrorCount, 0u);
    }
}

// A consumer claims builds, and its pass never runs (culled, or the frame failed). The pool lets go of the
// confirmation token once no pass holds it, and offers the builds again.
TEST(SceneAccelerationStructurePoolTests, AConfirmationTokenWhosePassNeverRanIsReleased)
{
    ScopedStaticPoolHarness h{};
    if (!h.Initialize("Test.LostToken"))
    {
        if (!h.Device)
            GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
        if (h.Device->GetAPI() == GraphicsAPI::Vulkan && !h.Device->GetValidationStats().Enabled)
            GTEST_SKIP() << "Vulkan validation layer unavailable";
        FAIL() << "ScopedStaticPoolHarness initialization failed";
    }
    ASSERT_TRUE(h.MeshRegistry.RegisterSubmesh({GUID::Generate(), 0u}, MakeStaticGridMesh(4u, 2.0f), true).IsValid());
    h.SceneAS->BeginFrame();

    std::weak_ptr<SceneAccelerationStructureService::BuildConfirmToken> lost;
    {
        std::vector<SceneAccelerationStructureService::PendingBlasBuild> pendingBuilds;
        std::shared_ptr<SceneAccelerationStructureService::BuildConfirmToken> token;
        h.SceneAS->CollectPendingBuilds(pendingBuilds, token);
        ASSERT_EQ(pendingBuilds.size(), 1u);
        ASSERT_NE(token, nullptr);
        lost = token;
    }
    h.SceneAS->BeginFrame();
    EXPECT_TRUE(lost.expired()) << "the pool keeps the token of a pass that never ran";

    uint64_t frameIndex = 0u;
    EXPECT_EQ(ExecutePendingStaticBuilds(*h.Device, *h.RgFrame, *h.SceneAS, frameIndex), 1u)
        << "the build of the lost pass was not offered again";
}

// The registry frees the row of one static mesh. The pool destroys that mesh's BLAS and keeps every other BLAS
// Ready at its address, with no build. The destroy of a Ready BLAS bumps the address epoch.
TEST(SceneAccelerationStructurePoolTests, AnUnregisterOfOneStaticMeshDropsOnlyItsBlas)
{
    constexpr uint32_t kMeshCount = 4u;
    ScopedStaticPoolHarness h{};
    if (!h.Initialize("Test.UnregisterOne"))
    {
        if (!h.Device)
            GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
        if (h.Device->GetAPI() == GraphicsAPI::Vulkan && !h.Device->GetValidationStats().Enabled)
            GTEST_SKIP() << "Vulkan validation layer unavailable";
        FAIL() << "ScopedStaticPoolHarness initialization failed";
    }

    std::array<MeshGPUKey, kMeshCount> keys{};
    std::array<uint32_t, kMeshCount> rows{};
    for (uint32_t i = 0u; i < kMeshCount; ++i)
    {
        keys[i]                  = {GUID::Generate(), 0u};
        const MeshGPUHandle mesh = h.MeshRegistry.RegisterSubmesh(keys[i], MakeStaticGridMesh(4u + i, 2.0f), true);
        ASSERT_NE(h.MeshRegistry.Find(mesh), nullptr);
        rows[i] = h.MeshRegistry.Find(mesh)->gpuMeshIndex;
        ASSERT_NE(rows[i], ~0u);
    }

    uint64_t frameIndex = 0u;
    h.SceneAS->BeginFrame();
    ASSERT_EQ(ExecutePendingStaticBuilds(*h.Device, *h.RgFrame, *h.SceneAS, frameIndex), kMeshCount);
    h.SceneAS->BeginFrame();
    std::array<uint64_t, kMeshCount> addresses{};
    for (uint32_t i = 0u; i < kMeshCount; ++i)
    {
        ASSERT_TRUE(h.SceneAS->IsBlasReady(rows[i]));
        addresses[i] = h.SceneAS->GetBlasAddress(rows[i]);
    }
    const uint64_t epochBefore = h.SceneAS->GetBlasAddressEpoch();

    constexpr uint32_t kGone = 1u;
    ASSERT_TRUE(h.MeshRegistry.UnregisterSubmesh(keys[kGone]));
    h.SceneAS->BeginFrame();
    EXPECT_FALSE(h.SceneAS->IsBlasReady(rows[kGone]));
    EXPECT_EQ(h.SceneAS->GetBlasCount(), kMeshCount - 1u);
    EXPECT_GT(h.SceneAS->GetBlasAddressEpoch(), epochBefore)
        << "a consumer TLAS can name the destroyed BLAS: the address epoch must change";
    for (uint32_t i = 0u; i < kMeshCount; ++i)
    {
        if (i == kGone)
            continue;
        EXPECT_TRUE(h.SceneAS->IsBlasReady(rows[i])) << "the unregister dropped the BLAS of static mesh " << i;
        EXPECT_EQ(h.SceneAS->GetBlasAddress(rows[i]), addresses[i]) << "static mesh " << i << " was rebuilt";
    }
    EXPECT_EQ(ExecutePendingStaticBuilds(*h.Device, *h.RgFrame, *h.SceneAS, frameIndex), 0u)
        << "the unregister of one mesh started builds of other meshes";

    // A new mesh takes the freed row and gets a BLAS of its own.
    const MeshGPUHandle next = h.MeshRegistry.RegisterSubmesh({GUID::Generate(), 0u}, MakeStaticGridMesh(9u, 2.0f), true);
    ASSERT_NE(h.MeshRegistry.Find(next), nullptr);
    ASSERT_EQ(h.MeshRegistry.Find(next)->gpuMeshIndex, rows[kGone]) << "the GPU scene did not reuse the freed row";
    h.SceneAS->BeginFrame();
    EXPECT_EQ(ExecutePendingStaticBuilds(*h.Device, *h.RgFrame, *h.SceneAS, frameIndex), 1u);
    h.SceneAS->BeginFrame();
    EXPECT_TRUE(h.SceneAS->IsBlasReady(rows[kGone]));

    if (h.Device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(h.Device->GetValidationStats().Enabled);
        EXPECT_EQ(h.Device->GetValidationStats().ErrorCount, 0u);
    }
}

// A mesh's content changes in place (same handle, same row). When its new BLAS is Ready, the published geometry row
// names the new vertex and index ranges: the probes' hit shading reads them by device address.
TEST(SceneAccelerationStructurePoolTests, AnInPlaceContentSwapPublishesTheNewGeometryRow)
{
    ScopedStaticPoolHarness h{};
    if (!h.Initialize("Test.InPlacePublish"))
    {
        if (!h.Device)
            GTEST_SKIP() << "No device with ray query and an acceleration-structure backend";
        if (h.Device->GetAPI() == GraphicsAPI::Vulkan && !h.Device->GetValidationStats().Enabled)
            GTEST_SKIP() << "Vulkan validation layer unavailable";
        FAIL() << "ScopedStaticPoolHarness initialization failed";
    }

    const MeshGPUKey key{GUID::Generate(), 0u};
    const MeshGPUHandle handle = h.MeshRegistry.RegisterSubmesh(key, MakeStaticGridMesh(4u, 2.0f), true);
    ASSERT_NE(h.MeshRegistry.Find(handle), nullptr);
    const uint32_t row = h.MeshRegistry.Find(handle)->gpuMeshIndex;
    ASSERT_NE(row, ~0u);
    uint64_t frameIndex = 0u;
    h.SceneAS->BeginFrame();
    ASSERT_EQ(ExecutePendingStaticBuilds(*h.Device, *h.RgFrame, *h.SceneAS, frameIndex), 1u);
    h.SceneAS->BeginFrame();
    ASSERT_TRUE(h.SceneAS->IsBlasReady(row));
    ASSERT_TRUE(h.SceneAS->PublishMeshGeometry().IsValid());
    const uint32_t oldFirstVertex = h.MeshRegistry.Find(handle)->vertexOffset;

    ASSERT_EQ(h.MeshRegistry.RegisterSubmesh(key, MakeStaticGridMesh(6u, 2.0f), true), handle);
    const MeshGPUEntry* swapped = h.MeshRegistry.Find(handle);
    ASSERT_NE(swapped, nullptr);
    ASSERT_EQ(swapped->gpuMeshIndex, row) << "an in-place content change keeps the mesh row";
    const uint32_t newFirstVertex = swapped->vertexOffset;
    const uint32_t newFirstIndex  = swapped->firstIndex;
    ASSERT_NE(newFirstVertex, oldFirstVertex) << "the new content reuses the old vertex range: the test sees no change";
    h.SceneAS->BeginFrame();
    ASSERT_FALSE(h.SceneAS->IsBlasReady(row)) << "the swap kept the old content's BLAS";
    for (int frame = 0; frame < 4 && !h.SceneAS->IsBlasReady(row); ++frame)
    {
        h.SceneAS->BeginFrame();
        ExecutePendingStaticBuilds(*h.Device, *h.RgFrame, *h.SceneAS, frameIndex);
    }
    ASSERT_TRUE(h.SceneAS->IsBlasReady(row)) << "the swapped content never got its BLAS";

    const BufferHandle geometry = h.SceneAS->PublishMeshGeometry();
    ASSERT_TRUE(geometry.IsValid());
    const auto* rows =
        static_cast<const SceneAccelerationStructureService::MeshGeometryDescGPU*>(h.Device->MapBuffer(geometry));
    ASSERT_NE(rows, nullptr);
    EXPECT_EQ(rows[row].FirstVertex, newFirstVertex) << "the published row names the old content's vertices";
    EXPECT_EQ(rows[row].FirstIndex, newFirstIndex) << "the published row names the old content's indices";

    if (h.Device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(h.Device->GetValidationStats().Enabled);
        EXPECT_EQ(h.Device->GetValidationStats().ErrorCount, 0u);
    }
}
