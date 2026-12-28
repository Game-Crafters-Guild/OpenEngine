#pragma once

// Shared pieces for tests of SceneAccelerationStructureService's static BLAS pool: a grid mesh, a pool on a
// ray-query device, and one frame that records every pending BLAS build.

#include "Assets/ModelAsset.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Mathematics/Vector3.h"
#include "RayQueryTestDevice.h"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"

#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

namespace StaticBlasPoolTest
{

// A grid of 2 * cellsPerSide^2 triangles in the XY plane with a gentle Z wave, so its BVH is not degenerate.
inline GameEngine::Mesh MakeStaticGridMesh(uint32_t cellsPerSide, float halfExtent)
{
    using GameEngine::Mathematics::Vector3;
    GameEngine::Mesh mesh{};
    mesh.Name = "StaticCompactionGrid";
    const uint32_t vertsPerSide = cellsPerSide + 1u;
    mesh.Vertices.reserve(static_cast<size_t>(vertsPerSide) * vertsPerSide);
    for (uint32_t row = 0u; row < vertsPerSide; ++row)
    {
        const float v = static_cast<float>(row) / static_cast<float>(cellsPerSide);
        const float y = (v * 2.0f - 1.0f) * halfExtent;
        for (uint32_t col = 0u; col < vertsPerSide; ++col)
        {
            const float u = static_cast<float>(col) / static_cast<float>(cellsPerSide);
            const float x = (u * 2.0f - 1.0f) * halfExtent;
            const Vector3 pos(x, y, 0.15f * std::sin(x * 1.3f) * std::cos(y * 1.1f));
            GameEngine::Vertex vertex{};
            vertex.Position[0]  = pos.x;
            vertex.Position[1]  = pos.y;
            vertex.Position[2]  = pos.z;
            vertex.Normal[2]    = 1.0f;
            vertex.TexCoords[0] = u;
            vertex.TexCoords[1] = v;
            mesh.Vertices.push_back(vertex);
        }
    }
    mesh.Indices.reserve(static_cast<size_t>(cellsPerSide) * cellsPerSide * 6u);
    for (uint32_t row = 0u; row < cellsPerSide; ++row)
    {
        for (uint32_t col = 0u; col < cellsPerSide; ++col)
        {
            const uint32_t i0 = row * vertsPerSide + col;
            const uint32_t i1 = i0 + 1u;
            const uint32_t i2 = i0 + vertsPerSide;
            const uint32_t i3 = i2 + 1u;
            mesh.Indices.push_back(i0);
            mesh.Indices.push_back(i1);
            mesh.Indices.push_back(i2);
            mesh.Indices.push_back(i1);
            mesh.Indices.push_back(i3);
            mesh.Indices.push_back(i2);
        }
    }
    return mesh;
}

// RAII owner for SceneAccelerationStructureService tests so teardown runs in
// reverse dependency order even after an early ASSERT_* failure.
struct ScopedStaticPoolHarness
{
    ScopedStaticPoolHarness() = default;
    std::unique_ptr<GameEngine::Rendering::IDevice> Device;
    GameEngine::Rendering::MeshGPURegistry MeshRegistry;
    std::unique_ptr<GameEngine::Rendering::GPUScene> GpuScenePtr;
    std::unique_ptr<GameEngine::Rendering::RenderGraph::RGResourcePool> Persistent;
    std::unique_ptr<GameEngine::Rendering::RenderGraph::RGTransientPool> Transient;
    std::unique_ptr<GameEngine::Rendering::RenderGraph::RGUploadRing> UploadRing;
    std::unique_ptr<GameEngine::Rendering::RenderGraph::RGFrame> RgFrame;
    std::unique_ptr<GameEngine::Engine::Renderer::SceneAccelerationStructureService> SceneAS;
    GameEngine::Rendering::TlasSlotHandle Channel{};
    bool MeshRegistryInitialized = false;
    bool GpuSceneInitialized     = false;

    bool Initialize(const char* channelName, uint32_t maxMeshes = 64u)
    {
        namespace RG = GameEngine::Rendering::RenderGraph;
        Device = CreateRayQueryDevice(/*enableVulkanValidation=*/true);
        if (!Device)
        {
            return false;
        }
        if (Device->GetAPI() == GameEngine::Rendering::GraphicsAPI::Vulkan && !Device->GetValidationStats().Enabled)
        {
            return false;
        }
        Device->ResetValidationStats();
        MeshRegistry.Initialize(Device.get());
        MeshRegistryInitialized = true;
        GpuScenePtr             = std::make_unique<GameEngine::Rendering::GPUScene>(Device.get());
        if (!GpuScenePtr->Initialize(maxMeshes, maxMeshes))
        {
            return false;
        }
        GpuSceneInitialized = true;
        MeshRegistry.SetGPUScene(GpuScenePtr.get());
        Persistent = std::make_unique<RG::RGResourcePool>(Device.get());
        Transient  = std::make_unique<RG::RGTransientPool>(Device.get());
        UploadRing = std::make_unique<RG::RGUploadRing>(Device.get(), 2u, 256u * 1024u);
        RgFrame    = std::make_unique<RG::RGFrame>(Device.get(), Persistent.get(), Transient.get(), UploadRing.get());
        SceneAS    = std::make_unique<GameEngine::Engine::Renderer::SceneAccelerationStructureService>(
            Device.get(), &MeshRegistry, GpuScenePtr.get());
        if (channelName != nullptr)
        {
            Channel = SceneAS->AcquireTlasChannel(channelName);
        }
        return true;
    }

    ~ScopedStaticPoolHarness()
    {
        if (!Device)
        {
            return;
        }
        Device->WaitForIdle();
        if (SceneAS)
        {
            if (Channel.IsValid())
            {
                SceneAS->ReleaseTlasChannel(Channel);
                Channel = {};
            }
            for (uint32_t tick = 0u; tick <= GameEngine::Rendering::IDevice::kMaxSupportedFramesInFlight + 2u; ++tick)
            {
                SceneAS->BeginFrame();
            }
        }
        SceneAS.reset();
        RgFrame.reset();
        UploadRing.reset();
        Transient.reset();
        Persistent.reset();
        if (GpuSceneInitialized && GpuScenePtr)
        {
            GpuScenePtr->Shutdown();
        }
        GpuScenePtr.reset();
        if (MeshRegistryInitialized)
        {
            MeshRegistry.Shutdown();
        }
        Device->WaitForIdle();
        Device->Shutdown();
    }
};

// Claims every pending BLAS build of `sceneAS`, records them in one render-graph frame, and waits for the device.
// Returns the number of builds; the next BeginFrame confirms them Ready.
inline size_t ExecutePendingStaticBuilds(GameEngine::Rendering::IDevice& device,
                                         GameEngine::Rendering::RenderGraph::RGFrame& rgFrame,
                                         GameEngine::Engine::Renderer::SceneAccelerationStructureService& sceneAS,
                                         uint64_t& frameIndex)
{
    namespace RG = GameEngine::Rendering::RenderGraph;
    using GameEngine::Engine::Renderer::SceneAccelerationStructureService;
    GameEngine::Rendering::IAccelerationStructureBackend* backend = sceneAS.GetBackend();
    std::shared_ptr<SceneAccelerationStructureService::BuildConfirmToken> confirmToken;
    std::vector<SceneAccelerationStructureService::PendingBlasBuild> pendingBuilds;
    sceneAS.CollectPendingBuilds(pendingBuilds, confirmToken);
    if (pendingBuilds.empty() || !confirmToken)
    {
        return 0u;
    }
    const size_t buildCount = pendingBuilds.size();
    auto buildsShared = std::make_shared<std::vector<SceneAccelerationStructureService::PendingBlasBuild>>(
        std::move(pendingBuilds));
    rgFrame.BeginFrame(frameIndex++);
    rgFrame.AddPass(
        "Test.StaticASBuild", GameEngine::Rendering::PassPhase::kEarlySetup,
        [](RG::RGPassBuilder& builder)
        {
            builder.PreventCulling();
        },
        [backend, buildsShared, confirmToken](RG::RGContext& ctx)
        {
            if (ctx.Cmd == nullptr)
            {
                return;
            }
            backend->RecordPreBuildBarrier(*ctx.Cmd);
            for (const auto& build : *buildsShared)
            {
                backend->RecordBlasBuild(*ctx.Cmd, build.Handle, build.Geometry);
            }
            confirmToken->MarkExecuted();
        });
    rgFrame.Execute();
    device.WaitForIdle();
    return buildCount;
}

}  // namespace StaticBlasPoolTest
