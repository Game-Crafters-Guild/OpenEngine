// Cross-backend tests for DDGISkinnedGeometry BLAS refit mode selection, per-tick
// refit budget + fair rotation, skipped-entry skinning elision, and software-lane parity.
#include <gtest/gtest.h>

#include "../Source/Engine/Rendering/DDGISkinnedGeometryDetail.h"
#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/BonePaletteLayout.h"
#include "Engine/Rendering/DDGISkinnedGeometry.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Memory/AllocationCountScope.h"
#include "RayQueryTestDevice.h"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#if defined(__APPLE__)
#include "MetalDevice.h"
#endif
#if defined(RENDERING_HAS_VULKAN) && RENDERING_HAS_VULKAN
#include "VulkanDevice/VulkanDevice.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;
namespace RG = GameEngine::Rendering::RenderGraph;
using GameEngine::Mathematics::Matrix4x4;
using GameEngine::Mathematics::Vector3;

struct CreateBlasRecord
{
    AccelerationStructureHandle Handle{};
    BlasBuildFlags Flags = BlasBuildFlags::None;
    std::string DebugName;
};

struct ReserveBlasRecord
{
    AccelerationStructureHandle Handle{};
    BlasBuildMode Mode = BlasBuildMode::Build;
};

// Transparent forwarding spy over the real GPU acceleration-structure backend so tests
// assert exact BlasDesc flags and BlasBuildMode choices while executing real GPU work.
class SpyAccelerationStructureBackend final : public IAccelerationStructureBackend
{
  public:
    void SetInner(IAccelerationStructureBackend* inner) { m_Inner = inner; }

    void ClearTickRecords()
    {
        m_Creates.clear();
        m_Reserves.clear();
    }

    const std::vector<CreateBlasRecord>& Creates() const { return m_Creates; }
    const std::vector<ReserveBlasRecord>& Reserves() const { return m_Reserves; }

    AccelerationStructureHandle CreateBlas(const BlasDesc& desc) override
    {
        const AccelerationStructureHandle handle = m_Inner->CreateBlas(desc);
        m_Creates.push_back(CreateBlasRecord{
            handle,
            desc.Flags,
            desc.DebugName != nullptr ? std::string(desc.DebugName) : std::string{},
        });
        return handle;
    }

    bool ReserveBlasScratch(AccelerationStructureHandle blas, BlasBuildMode mode) override
    {
        m_Reserves.push_back(ReserveBlasRecord{blas, mode});
        return m_Inner->ReserveBlasScratch(blas, mode);
    }

    void RecordPreBuildBarrier(CommandList& cmd) override { m_Inner->RecordPreBuildBarrier(cmd); }

    void RecordBlasBuild(CommandList& cmd,
                         AccelerationStructureHandle blas,
                         const BlasTriangleGeometry& geometry) override
    {
        m_Inner->RecordBlasBuild(cmd, blas, geometry);
    }

    BlasCompactionResult TryCompactBlas(AccelerationStructureHandle blas) override
    {
        return m_Inner->TryCompactBlas(blas);
    }

    bool HasPendingCompactionWork() const override { return m_Inner->HasPendingCompactionWork(); }

    void RecordBlasCompactionWork(CommandList& cmd) override { m_Inner->RecordBlasCompactionWork(cmd); }

    uint64_t GetBlasDeviceAddress(AccelerationStructureHandle blas) const override
    {
        return m_Inner->GetBlasDeviceAddress(blas);
    }

    void DestroyBlas(AccelerationStructureHandle blas) override { m_Inner->DestroyBlas(blas); }
    uint64_t ReleaseAllStructures() override { return m_Inner->ReleaseAllStructures(); }
    TlasSlotHandle AcquireTlasSlot(const char* debugName) override { return m_Inner->AcquireTlasSlot(debugName); }
    void ReleaseTlasSlot(TlasSlotHandle slot) override { m_Inner->ReleaseTlasSlot(slot); }
    bool PrepareTlas(TlasSlotHandle slot, uint32_t instanceCount) override
    {
        return m_Inner->PrepareTlas(slot, instanceCount);
    }
    void RecordTlasBuild(CommandList& cmd,
                         TlasSlotHandle slot,
                         BufferHandle instanceBuffer,
                         uint64_t instanceBufferOffset,
                         uint32_t instanceCount) override
    {
        m_Inner->RecordTlasBuild(cmd, slot, instanceBuffer, instanceBufferOffset, instanceCount);
    }
    bool IsTlasBuilt(TlasSlotHandle slot) const override { return m_Inner->IsTlasBuilt(slot); }
    uint64_t GetTlasDeviceAddress(TlasSlotHandle slot) const override { return m_Inner->GetTlasDeviceAddress(slot); }
    void CollectGarbage() override { m_Inner->CollectGarbage(); }
    uint64_t GetTotalBlasMemoryBytes() const override { return m_Inner->GetTotalBlasMemoryBytes(); }
    uint32_t GetLiveBlasCount() const override { return m_Inner->GetLiveBlasCount(); }

  private:
    IAccelerationStructureBackend* m_Inner = nullptr;
    std::vector<CreateBlasRecord> m_Creates;
    std::vector<ReserveBlasRecord> m_Reserves;
};

struct BufferCreateRecord
{
    BufferHandle Handle{};
    uint32_t Usage = 0u;
    BufferMemoryUsage MemoryUsage = BufferMemoryUsage::Auto;
    std::string DebugName;
};

struct DescriptorSetNameRecord
{
    DescriptorSetHandle Handle{};
    std::string DebugName;
};

struct BufferBindRecord
{
    std::string DescriptorSetDebugName;
    uint32_t Binding = 0u;
    DescriptorType Type = DescriptorType::StorageBuffer;
    BufferHandle Buffer{};
};

class SpyDeviceTracker
{
  public:
    void SetForceNoRayQuery(bool forceNoRayQuery) { m_ForceNoRayQuery = forceNoRayQuery; }
    bool ForceNoRayQuery() const { return m_ForceNoRayQuery; }

    void SetForceNoBufferDeviceAddress(bool forceNoBda) { m_ForceNoBufferDeviceAddress = forceNoBda; }
    bool ForceNoBufferDeviceAddress() const { return m_ForceNoBufferDeviceAddress; }

    void ClearBufferDeviceAddressCalls() { m_BufferDeviceAddressCalls = 0u; }
    void RecordBufferDeviceAddressCall() { ++m_BufferDeviceAddressCalls; }
    uint32_t BufferDeviceAddressCalls() const { return m_BufferDeviceAddressCalls; }

    void ClearBufferBinds() { m_BufferBinds.clear(); }

    void RecordBufferCreate(BufferHandle handle, const BufferDesc& desc)
    {
        if (!handle.IsValid())
        {
            return;
        }
        m_BufferCreates.push_back(BufferCreateRecord{
            handle,
            desc.usage,
            desc.memoryUsage,
            desc.debugName != nullptr ? std::string(desc.debugName) : std::string{},
        });
    }

    void RecordDescriptorSetCreate(DescriptorSetHandle handle, const DescriptorSetDesc& desc)
    {
        if (!handle.IsValid())
        {
            return;
        }
        m_DescriptorSetNames.push_back(DescriptorSetNameRecord{
            handle,
            desc.debugName != nullptr ? std::string(desc.debugName) : std::string{},
        });
    }

    void RecordDescriptorUpdate(DescriptorSetHandle set, const DescriptorSetUpdate& update)
    {
        if (update.type != DescriptorType::StorageBuffer &&
            update.type != DescriptorType::UniformBuffer)
        {
            return;
        }
        std::string setName;
        for (size_t i = m_DescriptorSetNames.size(); i-- > 0u;)
        {
            if (m_DescriptorSetNames[i].Handle == set)
            {
                setName = m_DescriptorSetNames[i].DebugName;
                break;
            }
        }
        for (BufferHandle buf : update.buffers)
        {
            m_BufferBinds.push_back(BufferBindRecord{setName, update.binding, update.type, buf});
        }
    }

    const BufferCreateRecord* FindBufferCreate(BufferHandle handle) const
    {
        for (size_t i = m_BufferCreates.size(); i-- > 0u;)
        {
            if (m_BufferCreates[i].Handle == handle)
            {
                return &m_BufferCreates[i];
            }
        }
        return nullptr;
    }

    const std::vector<BufferBindRecord>& BufferBinds() const { return m_BufferBinds; }

  private:
    bool m_ForceNoRayQuery = false;
    bool m_ForceNoBufferDeviceAddress = false;
    uint32_t m_BufferDeviceAddressCalls = 0u;
    std::vector<BufferCreateRecord> m_BufferCreates;
    std::vector<DescriptorSetNameRecord> m_DescriptorSetNames;
    std::vector<BufferBindRecord> m_BufferBinds;
};

#if defined(__APPLE__)
class SpyMetalAsDevice final : public MetalDevice
{
  public:
    const RenderingDeviceCapabilities& GetCapabilities() const override
    {
        const RenderingDeviceCapabilities& baseCaps = MetalDevice::GetCapabilities();
        if (!m_Tracker.ForceNoRayQuery())
        {
            return baseCaps;
        }
        m_NoRayQueryCaps = baseCaps;
        m_NoRayQueryCaps.supportsRayQuery = false;
        return m_NoRayQueryCaps;
    }

    BufferHandle CreateBuffer(const BufferDesc& desc) override
    {
        const BufferHandle handle = MetalDevice::CreateBuffer(desc);
        m_Tracker.RecordBufferCreate(handle, desc);
        return handle;
    }

    uint64_t GetBufferDeviceAddress(BufferHandle handle) override
    {
        m_Tracker.RecordBufferDeviceAddressCall();
        if (m_Tracker.ForceNoBufferDeviceAddress())
        {
            return 0u;
        }
        return MetalDevice::GetBufferDeviceAddress(handle);
    }

    DescriptorSetHandle CreateDescriptorSet(const DescriptorSetDesc& desc) override
    {
        const DescriptorSetHandle handle = MetalDevice::CreateDescriptorSet(desc);
        m_Tracker.RecordDescriptorSetCreate(handle, desc);
        return handle;
    }

    void UpdateDescriptorSet(DescriptorSetHandle descriptorSet, const DescriptorSetUpdate& update) override
    {
        if (!m_InDescriptorBatch)
        {
            m_Tracker.RecordDescriptorUpdate(descriptorSet, update);
        }
        MetalDevice::UpdateDescriptorSet(descriptorSet, update);
    }

    void UpdateDescriptorSetBatch(DescriptorSetHandle descriptorSet,
                                  std::span<const DescriptorSetUpdate> updates) override
    {
        for (const DescriptorSetUpdate& update : updates)
        {
            m_Tracker.RecordDescriptorUpdate(descriptorSet, update);
        }
        m_InDescriptorBatch = true;
        MetalDevice::UpdateDescriptorSetBatch(descriptorSet, updates);
        m_InDescriptorBatch = false;
    }

    IAccelerationStructureBackend* GetAccelerationStructureBackend() override
    {
        IAccelerationStructureBackend* inner = MetalDevice::GetAccelerationStructureBackend();
        if (inner == nullptr)
        {
            return nullptr;
        }
        m_Spy.SetInner(inner);
        return &m_Spy;
    }

    SpyAccelerationStructureBackend& Spy() { return m_Spy; }
    SpyDeviceTracker& Tracker() { return m_Tracker; }

  private:
    SpyAccelerationStructureBackend m_Spy;
    SpyDeviceTracker m_Tracker;
    mutable RenderingDeviceCapabilities m_NoRayQueryCaps{};
    bool m_InDescriptorBatch = false;
};
#endif

#if defined(RENDERING_HAS_VULKAN) && RENDERING_HAS_VULKAN
class SpyVulkanAsDevice final : public VulkanDevice
{
  public:
    const RenderingDeviceCapabilities& GetCapabilities() const override
    {
        const RenderingDeviceCapabilities& baseCaps = VulkanDevice::GetCapabilities();
        if (!m_Tracker.ForceNoRayQuery())
        {
            return baseCaps;
        }
        m_NoRayQueryCaps = baseCaps;
        m_NoRayQueryCaps.supportsRayQuery = false;
        return m_NoRayQueryCaps;
    }

    BufferHandle CreateBuffer(const BufferDesc& desc) override
    {
        const BufferHandle handle = VulkanDevice::CreateBuffer(desc);
        m_Tracker.RecordBufferCreate(handle, desc);
        return handle;
    }

    uint64_t GetBufferDeviceAddress(BufferHandle handle) override
    {
        m_Tracker.RecordBufferDeviceAddressCall();
        if (m_Tracker.ForceNoBufferDeviceAddress())
        {
            return 0u;
        }
        return VulkanDevice::GetBufferDeviceAddress(handle);
    }

    DescriptorSetHandle CreateDescriptorSet(const DescriptorSetDesc& desc) override
    {
        const DescriptorSetHandle handle = VulkanDevice::CreateDescriptorSet(desc);
        m_Tracker.RecordDescriptorSetCreate(handle, desc);
        return handle;
    }

    void UpdateDescriptorSet(DescriptorSetHandle descriptorSet, const DescriptorSetUpdate& update) override
    {
        if (!m_InDescriptorBatch)
        {
            m_Tracker.RecordDescriptorUpdate(descriptorSet, update);
        }
        VulkanDevice::UpdateDescriptorSet(descriptorSet, update);
    }

    void UpdateDescriptorSetBatch(DescriptorSetHandle descriptorSet,
                                  std::span<const DescriptorSetUpdate> updates) override
    {
        for (const DescriptorSetUpdate& update : updates)
        {
            m_Tracker.RecordDescriptorUpdate(descriptorSet, update);
        }
        m_InDescriptorBatch = true;
        VulkanDevice::UpdateDescriptorSetBatch(descriptorSet, updates);
        m_InDescriptorBatch = false;
    }

    IAccelerationStructureBackend* GetAccelerationStructureBackend() override
    {
        IAccelerationStructureBackend* inner = VulkanDevice::GetAccelerationStructureBackend();
        if (inner == nullptr)
        {
            return nullptr;
        }
        m_Spy.SetInner(inner);
        return &m_Spy;
    }

    SpyAccelerationStructureBackend& Spy() { return m_Spy; }
    SpyDeviceTracker& Tracker() { return m_Tracker; }

  private:
    SpyAccelerationStructureBackend m_Spy;
    SpyDeviceTracker m_Tracker;
    mutable RenderingDeviceCapabilities m_NoRayQueryCaps{};
    bool m_InDescriptorBatch = false;
};
#endif

struct SpyDeviceBundle
{
    std::unique_ptr<IDevice> Device;
    SpyAccelerationStructureBackend* Spy = nullptr;
    SpyDeviceTracker* Tracker = nullptr;
};

SpyDeviceBundle CreateSpyRayQueryDevice()
{
    SpyDeviceBundle out{};
    out.Device = CreateRayQueryDeviceWithFactories(
        [](const DeviceDesc& /*desc*/) -> std::unique_ptr<IDevice>
        {
#if defined(RENDERING_HAS_VULKAN) && RENDERING_HAS_VULKAN
            return std::make_unique<SpyVulkanAsDevice>();
#else
            return nullptr;
#endif
        },
        [](const DeviceDesc& /*desc*/) -> std::unique_ptr<IDevice>
        {
#if defined(__APPLE__)
            return std::make_unique<SpyMetalAsDevice>();
#else
            return nullptr;
#endif
        },
        /*enableVulkanValidation=*/true);
    if (out.Device)
    {
        out.Spy = static_cast<SpyAccelerationStructureBackend*>(
            out.Device->GetAccelerationStructureBackend());
#if defined(__APPLE__)
        if (out.Device->GetAPI() == GraphicsAPI::Metal)
        {
            out.Tracker = &static_cast<SpyMetalAsDevice*>(out.Device.get())->Tracker();
        }
#endif
#if defined(RENDERING_HAS_VULKAN) && RENDERING_HAS_VULKAN
        if (out.Device->GetAPI() == GraphicsAPI::Vulkan)
        {
            out.Tracker = &static_cast<SpyVulkanAsDevice*>(out.Device.get())->Tracker();
        }
#endif
    }
    return out;
}

Mesh MakeSkinnedTriangleMesh()
{
    Mesh mesh{};
    mesh.Name = "DDGISkinnedRefitTriangle";
    const std::array<Vector3, 3> positions{
        Vector3(-0.5f, -0.5f, 0.0f),
        Vector3(0.5f, -0.5f, 0.0f),
        Vector3(0.0f, 0.5f, 0.0f),
    };
    for (uint32_t i = 0u; i < 3u; ++i)
    {
        Vertex v{};
        v.Position[0] = positions[i].x;
        v.Position[1] = positions[i].y;
        v.Position[2] = positions[i].z;
        v.Normal[2] = 1.0f;
        v.TexCoords[0] = 0.5f * static_cast<float>(i);
        v.TexCoords[1] = i == 2u ? 1.0f : 0.0f;
        mesh.Vertices.push_back(v);
        mesh.Joints0.insert(mesh.Joints0.end(), {0u, 0u, 0u, 0u});
        mesh.Weights0.insert(mesh.Weights0.end(), {1.0f, 0.0f, 0.0f, 0.0f});
    }
    mesh.Skinned = true;
    mesh.Indices = {0u, 1u, 2u};
    return mesh;
}

Mesh MakeFullStreamSkinnedTriangleMesh()
{
    Mesh mesh = MakeSkinnedTriangleMesh();
    mesh.Name = "DDGISkinnedAllStreamsTriangle";
    for (Vertex& vertex : mesh.Vertices)
    {
        vertex.Tangent[0] = 1.0f;
        vertex.Tangent[1] = 0.0f;
        vertex.Tangent[2] = 0.0f;
        vertex.Tangent[3] = 1.0f;
    }
    mesh.Color0 = {
        1.0f, 1.0f, 1.0f, 1.0f,
        1.0f, 1.0f, 1.0f, 1.0f,
        1.0f, 1.0f, 1.0f, 1.0f,
    };
    mesh.TexCoords1 = {0.0f, 0.0f, 1.0f, 0.0f, 0.5f, 1.0f};
    mesh.ExtraTexCoords.push_back({0.0f, 0.0f, 1.0f, 0.0f, 0.5f, 1.0f});
    mesh.Joints1 = {
        0u, 0u, 0u, 0u,
        0u, 0u, 0u, 0u,
        0u, 0u, 0u, 0u,
    };
    mesh.Weights1 = {
        0.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 0.0f, 0.0f, 0.0f,
    };
    return mesh;
}

BufferHandle CreateIdentityPaletteBuffer(IDevice& device, uint32_t matrixCount, uint64_t& outBytes)
{
    std::vector<Matrix4x4> matrices(matrixCount, Matrix4x4::Identity());
    outBytes = static_cast<uint64_t>(matrices.size()) * sizeof(Matrix4x4);
    BufferDesc desc{};
    desc.size = outBytes;
    desc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferDst);
    desc.memoryUsage = BufferMemoryUsage::Upload;
    desc.debugName = "DDGISkinnedRefit.Palette";
    const BufferHandle handle = device.CreateBuffer(desc);
    if (handle.IsValid())
    {
        device.UpdateBuffer(handle, 0u, static_cast<size_t>(outBytes), matrices.data());
    }
    return handle;
}

GPUInstance MakeSkinnedInstance(uint32_t meshIndex, uint32_t runtimeId)
{
    GPUInstance inst{};
    inst.transform = Matrix4x4::Identity();
    inst.boundingRadius = 1.0f;
    inst.meshIndex = meshIndex;
    inst.runtimeId = runtimeId;
    inst.skinPaletteOffset = 1u;  // non-zero so each runtimeId gets its own Entry key
    return inst;
}

// Collects every RG resource ID written by the "DDGI.SkinPositions" pass in `frame`.
std::vector<uint32_t> CollectSkinPassWrittenResourceIds(const RG::RGFrame& frame)
{
    std::vector<uint32_t> written;
    const auto& graph = frame.Graph();
    for (uint32_t p = 0u; p < graph.PassCount(); ++p)
    {
        const std::string_view name = graph.PassName(p) ? graph.PassName(p) : "";
        if (name != "DDGI.SkinPositions")
        {
            continue;
        }
        for (uint32_t r = 0u; r < graph.ResourceCount(); ++r)
        {
            if (graph.HasWriteAccess(p, r))
            {
                written.push_back(r);
            }
        }
    }
    return written;
}

RG::RGPassId FindPassByName(const RG::RGGraph& graph, std::string_view name)
{
    const auto passCount = static_cast<RG::RGPassId>(graph.PassCount());
    for (RG::RGPassId passId = 0u; passId < passCount; ++passId)
    {
        const std::string_view passName = graph.PassName(passId) ? graph.PassName(passId) : "";
        if (passName == name)
        {
            return passId;
        }
    }
    return RG::kInvalidId;
}

uint32_t FindScheduledIndex(const RG::RGGraph& graph, RG::RGPassId passId)
{
    const auto& order = graph.ScheduledOrder();
    const auto count = static_cast<uint32_t>(order.size());
    for (uint32_t idx = 0u; idx < count; ++idx)
    {
        if (order[idx] == passId)
        {
            return idx;
        }
    }
    return RG::kInvalidId;
}

bool HasSuccessor(const RG::RGGraph& graph, RG::RGPassId from, RG::RGPassId to)
{
    for (RG::RGPassId succ : graph.PassSuccessors(from))
    {
        if (succ == to)
        {
            return true;
        }
    }
    return false;
}

const RG::RGBarrier* FindBarrierInPassBatch(const RG::RGGraph& graph,
                                            RG::RGPassId passId,
                                            RG::RGResourceId resourceId)
{
    const auto& barriers = graph.Barriers();
    for (const RG::RGBarrierBatch& batch : graph.BarrierBatches())
    {
        if (batch.Pass != passId)
        {
            continue;
        }
        for (uint32_t idx = batch.First; idx < batch.First + batch.Count; ++idx)
        {
            if (barriers[idx].Resource == resourceId)
            {
                return &barriers[idx];
            }
        }
    }
    return nullptr;
}

bool HasDeclaredAccess(const RG::RGGraph& graph,
                       RG::RGPassId passId,
                       RG::RGResourceId resourceId,
                       RG::RGAccess access)
{
    for (const RG::RGAccessRecord& rec : graph.Accesses())
    {
        if (rec.Pass == passId && rec.Resource == resourceId && rec.Access == access)
        {
            return true;
        }
    }
    return false;
}

bool SubmissionWaitsOn(const RG::RGGraph& graph, uint32_t consumerSub, uint32_t producerSub)
{
    const RG::RGSubmission& sub = graph.Submissions()[consumerSub];
    for (uint32_t waitIdx = 0u; waitIdx < sub.WaitCount; ++waitIdx)
    {
        if (graph.WaitedSubmission(sub.Waits[waitIdx]) == producerSub)
        {
            return true;
        }
    }
    return false;
}

void AddSkinnedAsBuildPass(RG::RGFrame& frame,
                           IAccelerationStructureBackend* backend,
                           const DDGISkinnedGeometry::TickResult& tickResult)
{
    if (tickResult.Builds.empty())
    {
        return;
    }
    const std::span<const DDGISkinnedGeometry::PendingSkinnedBuild> builds = tickResult.Builds;
    auto confirm = tickResult.ConfirmToken;
    frame.AddPass(
        "Test.SkinnedASBuild", 0,
        [builds](RG::RGPassBuilder& builder)
        {
            builder.PreventCulling();
            for (const auto& build : builds)
            {
                if (build.SkinnedRG.IsValid())
                {
                    builder.Read(build.SkinnedRG, RG::RGBufferRead::Storage);
                }
            }
        },
        [backend, builds, confirm](RG::RGContext& ctx)
        {
            if (!ctx.Cmd)
            {
                return;
            }
            backend->RecordPreBuildBarrier(*ctx.Cmd);
            for (const auto& build : builds)
            {
                backend->RecordBlasBuild(*ctx.Cmd, build.Handle, build.Geometry);
            }
            if (confirm)
            {
                confirm->store(true, std::memory_order_release);
            }
        });
}

// RAII harness ensuring device, render services, RG pools, palette buffer, and
// skinned geometry shut down cleanly even on an early ASSERT_* failure.
struct DDGISkinnedRefitHarness
{
    DDGISkinnedRefitHarness() = default;
    SpyDeviceBundle Bundle;
    MeshGPURegistry MeshRegistry;
    std::unique_ptr<GPUScene> Scene;
    std::unique_ptr<SceneAccelerationStructureService> SceneAS;
    std::unique_ptr<RG::RGResourcePool> Persistent;
    std::unique_ptr<RG::RGTransientPool> Transient;
    std::unique_ptr<RG::RGUploadRing> Ring;
    std::unique_ptr<RG::RGFrame> Frame;
    std::unique_ptr<DDGISkinnedGeometry> Skinned;
    TlasSlotHandle Channel{};
    BufferHandle PaletteBuffer{};
    uint64_t PaletteBytes = 0u;
    uint32_t SkinnedMeshIndex = 0u;
    bool MeshRegistryInitialized = false;
    bool SceneInitialized = false;
    std::string SkipReason;

    bool Initialize(const char* channelName, uint64_t uploadRingBytes)
    {
        Bundle = CreateSpyRayQueryDevice();
        if (!Bundle.Device)
        {
            SkipReason = "No ray-query GPU device available";
            return false;
        }
        if (Bundle.Device->GetAPI() == GraphicsAPI::Vulkan &&
            !Bundle.Device->GetValidationStats().Enabled)
        {
            SkipReason = "Vulkan validation layer unavailable";
            return false;
        }
        IDevice* device = Bundle.Device.get();
        MeshRegistry.Initialize(device);
        MeshRegistryInitialized = true;
        Scene = std::make_unique<GPUScene>(device);
        if (!Scene->Initialize(64u, 16u))
        {
            return false;
        }
        SceneInitialized = true;
        SceneAS = std::make_unique<SceneAccelerationStructureService>(device, &MeshRegistry, Scene.get());
        if (channelName != nullptr)
        {
            Channel = SceneAS->AcquireTlasChannel(channelName);
        }
        const MeshGPUHandle meshHandle =
            MeshRegistry.RegisterSubmesh({GUID::Generate(), 0}, MakeSkinnedTriangleMesh(), /*retainCpuMesh=*/true);
        const MeshGPUEntry* meshEntry = MeshRegistry.Find(meshHandle);
        if (meshEntry == nullptr)
        {
            return false;
        }
        SkinnedMeshIndex = meshEntry->gpuMeshIndex;
        PaletteBuffer = CreateIdentityPaletteBuffer(*device, 16u, PaletteBytes);
        if (!PaletteBuffer.IsValid())
        {
            return false;
        }
        Persistent = std::make_unique<RG::RGResourcePool>(device);
        Transient = std::make_unique<RG::RGTransientPool>(device);
        Ring = std::make_unique<RG::RGUploadRing>(device, 2u, uploadRingBytes);
        Frame = std::make_unique<RG::RGFrame>(device, Persistent.get(), Transient.get(), Ring.get());
        Skinned = std::make_unique<DDGISkinnedGeometry>(device, &MeshRegistry, SceneAS.get());
        device->ResetValidationStats();
        return true;
    }

    ~DDGISkinnedRefitHarness()
    {
        if (!Bundle.Device)
        {
            return;
        }
        IDevice* device = Bundle.Device.get();
        device->WaitForIdle();
        if (Skinned)
        {
            Skinned->RetireAll();
        }
        if (SceneAS)
        {
            if (Channel.IsValid())
            {
                SceneAS->ReleaseTlasChannel(Channel);
                Channel = {};
            }
            for (uint32_t i = 0u; i <= IDevice::kMaxSupportedFramesInFlight + 2u; ++i)
            {
                SceneAS->BeginFrame();
            }
        }
        Skinned.reset();
        Frame.reset();
        Ring.reset();
        Transient.reset();
        Persistent.reset();
        if (PaletteBuffer.IsValid())
        {
            device->DestroyBuffer(PaletteBuffer);
            PaletteBuffer = {};
        }
        SceneAS.reset();
        if (SceneInitialized && Scene)
        {
            Scene->Shutdown();
        }
        Scene.reset();
        if (MeshRegistryInitialized)
        {
            MeshRegistry.Shutdown();
        }
        device->WaitForIdle();
        device->Shutdown();
    }
};

struct ScopedUnmap
{
    IDevice* Dev = nullptr;
    BufferHandle Handle{};
    const void* Mapped = nullptr;

    ScopedUnmap(IDevice* dev, BufferHandle handle, const void* mapped)
        : Dev(dev), Handle(handle), Mapped(mapped)
    {
    }
    ScopedUnmap(const ScopedUnmap&) = delete;
    ScopedUnmap& operator=(const ScopedUnmap&) = delete;
    ScopedUnmap(ScopedUnmap&&) = delete;
    ScopedUnmap& operator=(ScopedUnmap&&) = delete;

    ~ScopedUnmap()
    {
        if (Dev != nullptr && Handle.IsValid() && Mapped != nullptr)
        {
            Dev->UnmapBuffer(Handle);
        }
    }
};

}  // namespace

TEST(DDGISkinnedGeometryRefitTests, InitialBuildUsesAllowUpdateAndUnconfirmedStaysBuildUntilReadyThenRefits)
{
    DDGISkinnedRefitHarness h{};
    if (!h.Initialize("Test.SkinnedRefit", 256u * 1024u))
    {
        if (!h.SkipReason.empty())
        {
            GTEST_SKIP() << h.SkipReason;
        }
        FAIL() << "DDGISkinnedRefitHarness initialization failed";
    }
    ASSERT_TRUE(h.Channel.IsValid());

    IDevice* device = h.Bundle.Device.get();
    SpyAccelerationStructureBackend* spy = h.Bundle.Spy;
    const std::vector<GPUInstance> instances{MakeSkinnedInstance(h.SkinnedMeshIndex, 101u)};

    // Tick 1: unready entry creates an AllowUpdate BLAS and reserves Build (not Refit).
    // Do NOT execute the AS pass so ConfirmToken stays false.
    h.SceneAS->BeginFrame();
    spy->ClearTickRecords();
    h.Frame->BeginFrame(0u);
    const DDGISkinnedGeometry::TickResult tick1 =
        h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);
    ASSERT_EQ(spy->Creates().size(), 1u);
    EXPECT_EQ(spy->Creates()[0].Flags, BlasBuildFlags::AllowUpdate);
    EXPECT_EQ(spy->Creates()[0].DebugName, "DDGI.SkinnedBlas");
    ASSERT_EQ(spy->Reserves().size(), 1u);
    EXPECT_EQ(spy->Reserves()[0].Mode, BlasBuildMode::Build);
    EXPECT_EQ(tick1.Builds.size(), 1u);
    EXPECT_TRUE(tick1.TlasRows.empty()) << "unconfirmed BLAS must not enter TLAS";
    ASSERT_NE(tick1.ConfirmToken, nullptr);
    const AccelerationStructureHandle blasHandle = tick1.Builds[0].Handle;

    // Tick 2: prior Build was NOT confirmed, so entry must stay in Build mode (never Refit).
    h.SceneAS->BeginFrame();
    spy->ClearTickRecords();
    h.Frame->BeginFrame(1u);
    const DDGISkinnedGeometry::TickResult tick2 =
        h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);
    EXPECT_TRUE(spy->Creates().empty()) << "existing entry must reuse its BLAS";
    ASSERT_EQ(spy->Reserves().size(), 1u);
    EXPECT_EQ(spy->Reserves()[0].Handle, blasHandle);
    EXPECT_EQ(spy->Reserves()[0].Mode, BlasBuildMode::Build)
        << "unconfirmed entry must stay on Build mode until initial build executes";
    EXPECT_TRUE(tick2.TlasRows.empty());

    // Execute tick 2 on the GPU so initial Build records and ConfirmToken becomes true.
    AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), tick2);
    h.Frame->Execute();
    device->WaitForIdle();

    // Tick 3: entry latches Ready, switches to Refit mode, and publishes TlasRows + GeomRowsBuffer.
    h.SceneAS->BeginFrame();
    spy->ClearTickRecords();
    h.Frame->BeginFrame(2u);
    const DDGISkinnedGeometry::TickResult tick3 =
        h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);
    EXPECT_TRUE(spy->Creates().empty());
    ASSERT_EQ(spy->Reserves().size(), 1u);
    EXPECT_EQ(spy->Reserves()[0].Handle, blasHandle);
    EXPECT_EQ(spy->Reserves()[0].Mode, BlasBuildMode::Refit)
        << "confirmed ready entry must switch to BlasBuildMode::Refit";
    EXPECT_EQ(tick3.Builds.size(), 1u);
    ASSERT_EQ(tick3.TlasRows.size(), 1u);
    EXPECT_EQ(tick3.TlasRows[0].InstanceIndex, 0u);
    EXPECT_NE(tick3.TlasRows[0].BlasAddress, 0u);
    EXPECT_TRUE(tick3.RowMapBuffer.IsValid());
    EXPECT_TRUE(tick3.GeomRowsBuffer.IsValid());
    EXPECT_EQ(tick3.GeomRowsBytes, sizeof(DDGISkinnedGeometry::SkinnedGeomRowGPU));

    AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), tick3);
    h.Frame->Execute();
    device->WaitForIdle();

    if (device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(device->GetValidationStats().Enabled);
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    }
}

TEST(DDGISkinnedGeometryRefitTests,
     HardwareRefitBudgetCapsAtMaxPerTickRotatesFairlySkipsUnrefittedSkinningAndPublishesAllReadyEntries)
{
    DDGISkinnedRefitHarness h{};
    if (!h.Initialize("Test.SkinnedBudget", 1024u * 1024u))
    {
        if (!h.SkipReason.empty())
        {
            GTEST_SKIP() << h.SkipReason;
        }
        FAIL() << "DDGISkinnedRefitHarness initialization failed";
    }
    ASSERT_TRUE(h.Channel.IsValid());

    IDevice* device = h.Bundle.Device.get();
    SpyAccelerationStructureBackend* spy = h.Bundle.Spy;

    constexpr uint32_t kBudget = DDGISkinnedGeometry::kMaxHardwareRefitsPerTick;
    static_assert(kBudget == 16u);
    constexpr uint32_t kTotalEntries = 35u;  // ceil(35 / 16) == 3 ticks for full rotation
    constexpr uint32_t kRotationTicks = (kTotalEntries + kBudget - 1u) / kBudget;
    static_assert(kRotationTicks == 3u);

    std::vector<GPUInstance> instances;
    instances.reserve(kTotalEntries);
    for (uint32_t i = 0u; i < kTotalEntries; ++i)
    {
        instances.push_back(MakeSkinnedInstance(h.SkinnedMeshIndex, 1000u + i));
    }

    // Tick 0 (cold spawn): ALL 35 unready entries get their initial Build immediately.
    h.SceneAS->BeginFrame();
    spy->ClearTickRecords();
    h.Frame->BeginFrame(0u);
    const DDGISkinnedGeometry::TickResult spawnTick =
        h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);
    ASSERT_EQ(spy->Creates().size(), kTotalEntries);
    ASSERT_EQ(spy->Reserves().size(), kTotalEntries);
    for (const CreateBlasRecord& rec : spy->Creates())
    {
        EXPECT_EQ(rec.Flags, BlasBuildFlags::AllowUpdate);
    }
    for (const ReserveBlasRecord& rec : spy->Reserves())
    {
        EXPECT_EQ(rec.Mode, BlasBuildMode::Build);
    }
    EXPECT_EQ(spawnTick.Builds.size(), kTotalEntries);
    EXPECT_EQ(CollectSkinPassWrittenResourceIds(*h.Frame).size(), kTotalEntries);
    EXPECT_TRUE(spawnTick.TlasRows.empty());

    AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), spawnTick);
    h.Frame->Execute();
    device->WaitForIdle();

    // Ticks 1..3 (full fair-rotation cycle): each tick refits at most kBudget entries,
    // skips skinning for unrefitted ready entries, and still publishes ALL 35 ready entries
    // in TlasRows + RowMapBuffer + GeomRowsBuffer.
    std::set<uint64_t> refittedAcrossCycle;
    std::set<uint64_t> tick1Handles;
    std::set<uint64_t> tick2Handles;

    for (uint32_t cycleTick = 0u; cycleTick < kRotationTicks; ++cycleTick)
    {
        h.SceneAS->BeginFrame();
        spy->ClearTickRecords();
        h.Frame->BeginFrame(1u + cycleTick);
        const DDGISkinnedGeometry::TickResult tick =
            h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);

        ASSERT_EQ(spy->Reserves().size(), kBudget)
            << "ready hardware refits must cap at kMaxHardwareRefitsPerTick on tick " << cycleTick;
        ASSERT_EQ(tick.Builds.size(), kBudget);

        std::set<uint32_t> buildRgIds;
        for (size_t i = 0u; i < spy->Reserves().size(); ++i)
        {
            EXPECT_EQ(spy->Reserves()[i].Mode, BlasBuildMode::Refit);
            const uint64_t handleId = spy->Reserves()[i].Handle.id;
            refittedAcrossCycle.insert(handleId);
            if (cycleTick == 0u)
            {
                tick1Handles.insert(handleId);
            }
            else if (cycleTick == 1u)
            {
                tick2Handles.insert(handleId);
            }
            buildRgIds.insert(tick.Builds[i].SkinnedRG.Id);
        }

        // Skinning pass must write ONLY the refitted entries' posed buffers.
        const std::vector<uint32_t> skinWrites = CollectSkinPassWrittenResourceIds(*h.Frame);
        ASSERT_EQ(skinWrites.size(), kBudget)
            << "skipped ready entries must also skip skinning compute dispatch";
        const std::set<uint32_t> skinWriteSet(skinWrites.begin(), skinWrites.end());
        EXPECT_EQ(skinWriteSet, buildRgIds)
            << "skin pass writes must match the exact set of refitted BLAS builds";

        // All 35 ready entries must still be published in TlasRows, RowMapBuffer, and GeomRowsBuffer.
        ASSERT_EQ(tick.TlasRows.size(), kTotalEntries);
        ASSERT_TRUE(tick.RowMapBuffer.IsValid());
        ASSERT_TRUE(tick.GeomRowsBuffer.IsValid());
        ASSERT_EQ(tick.RowMapBytes, kTotalEntries * sizeof(uint32_t));
        ASSERT_EQ(tick.GeomRowsBytes, kTotalEntries * sizeof(DDGISkinnedGeometry::SkinnedGeomRowGPU));

        std::array<uint32_t, kTotalEntries> rowMap{};
        {
            const auto* mapBase = static_cast<const uint8_t*>(device->MapBuffer(tick.RowMapBuffer));
            const ScopedUnmap unmap{device, tick.RowMapBuffer, mapBase};
            ASSERT_NE(mapBase, nullptr);
            std::memcpy(rowMap.data(), mapBase + tick.RowMapOffset, sizeof(rowMap));
        }
        std::array<DDGISkinnedGeometry::SkinnedGeomRowGPU, kTotalEntries> geomRows{};
        {
            const auto* rowsBase = static_cast<const uint8_t*>(device->MapBuffer(tick.GeomRowsBuffer));
            const ScopedUnmap unmap{device, tick.GeomRowsBuffer, rowsBase};
            ASSERT_NE(rowsBase, nullptr);
            std::memcpy(geomRows.data(), rowsBase + tick.GeomRowsOffset, sizeof(geomRows));
        }
        for (uint32_t i = 0u; i < kTotalEntries; ++i)
        {
            EXPECT_EQ(tick.TlasRows[i].InstanceIndex, i);
            EXPECT_NE(tick.TlasRows[i].BlasAddress, 0u);
            const uint32_t mappedRow = rowMap[i];
            ASSERT_LT(mappedRow, kTotalEntries);
            EXPECT_NE(geomRows[mappedRow].VertexAddress, 0u);
            EXPECT_NE(geomRows[mappedRow].IndexAddress, 0u);
        }

        AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), tick);
        h.Frame->Execute();
        device->WaitForIdle();
    }

    // Fair rotation invariants: tick 1 and tick 2 are disjoint, and all 35 rotate within ceil(35 / 16) ticks.
    for (uint64_t id : tick1Handles)
    {
        EXPECT_FALSE(tick2Handles.contains(id)) << "fair rotation must not refit an entry twice before older entries";
    }
    EXPECT_EQ(refittedAcrossCycle.size(), kTotalEntries)
        << "all N ready entries must rotate through refit within ceil(N / 16) ticks";

    // Spawning a new unready character while 35 are ready: newcomer gets Build alongside 16 Refits.
    instances.push_back(MakeSkinnedInstance(h.SkinnedMeshIndex, 9999u));
    h.SceneAS->BeginFrame();
    spy->ClearTickRecords();
    h.Frame->BeginFrame(10u);
    const DDGISkinnedGeometry::TickResult newcomerTick =
        h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);
    ASSERT_EQ(spy->Creates().size(), 1u);
    ASSERT_EQ(spy->Reserves().size(), 1u + kBudget);
    EXPECT_EQ(spy->Reserves()[0].Mode, BlasBuildMode::Build) << "new unready entry builds first";
    for (size_t i = 1u; i < spy->Reserves().size(); ++i)
    {
        EXPECT_EQ(spy->Reserves()[i].Mode, BlasBuildMode::Refit);
    }
    EXPECT_EQ(newcomerTick.Builds.size(), 1u + kBudget);
    EXPECT_EQ(CollectSkinPassWrittenResourceIds(*h.Frame).size(), 1u + kBudget);
    EXPECT_EQ(newcomerTick.TlasRows.size(), kTotalEntries) << "unready newcomer is excluded from TlasRows";

    AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), newcomerTick);
    h.Frame->Execute();
    device->WaitForIdle();

    if (device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(device->GetValidationStats().Enabled);
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    }
}

TEST(DDGISkinnedGeometryRefitTests, SoftwareLaneSkinsEveryEntryEveryTickWithoutRefitBudgetCap)
{
    DDGISkinnedRefitHarness h{};
    if (!h.Initialize(nullptr, 256u * 1024u))
    {
        if (!h.SkipReason.empty())
        {
            GTEST_SKIP() << h.SkipReason;
        }
        FAIL() << "DDGISkinnedRefitHarness initialization failed";
    }

    IDevice* device = h.Bundle.Device.get();
    SpyAccelerationStructureBackend* spy = h.Bundle.Spy;

    constexpr uint32_t kSwEntries = DDGISkinnedGeometry::kMaxHardwareRefitsPerTick + 6u;
    std::vector<GPUInstance> instances;
    instances.reserve(kSwEntries);
    for (uint32_t i = 0u; i < kSwEntries; ++i)
    {
        instances.push_back(MakeSkinnedInstance(h.SkinnedMeshIndex, 500u + i));
    }

    for (uint32_t tickIndex = 0u; tickIndex < 2u; ++tickIndex)
    {
        spy->ClearTickRecords();
        h.Frame->BeginFrame(tickIndex);
        const DDGISkinnedGeometry::TickResult tick =
            h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/false);
        EXPECT_TRUE(spy->Creates().empty());
        EXPECT_TRUE(spy->Reserves().empty());
        EXPECT_TRUE(tick.Builds.empty());
        EXPECT_TRUE(tick.TlasRows.empty());
        EXPECT_EQ(CollectSkinPassWrittenResourceIds(*h.Frame).size(), kSwEntries)
            << "software lane must skin every entry every tick without refit budget cap";
        for (uint32_t i = 0u; i < kSwEntries; ++i)
        {
            DDGISkinnedGeometry::PosedBuffer posed{};
            EXPECT_TRUE(h.Skinned->TryGetPosedBuffer(500u + i, h.SkinnedMeshIndex, 3u, posed))
                << "TryGetPosedBuffer must succeed for every entry on software lane tick " << tickIndex;
        }
        h.Frame->Execute();
        device->WaitForIdle();
    }

    if (device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(device->GetValidationStats().Enabled);
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    }
}

TEST(DDGISkinnedGeometryRefitTests,
     SkinPositionsReadsPreImportedSkinPaletteAtlasAndOrdersAfterStorageProducerAcrossQueues)
{
    DDGISkinnedRefitHarness h{};
    if (!h.Initialize("Test.SkinnedPaletteStorageSync", 256u * 1024u))
    {
        if (!h.SkipReason.empty())
        {
            GTEST_SKIP() << h.SkipReason;
        }
        FAIL() << "DDGISkinnedRefitHarness initialization failed";
    }
    ASSERT_TRUE(h.Channel.IsValid());

    IDevice* device = h.Bundle.Device.get();
    const std::vector<GPUInstance> instances{MakeSkinnedInstance(h.SkinnedMeshIndex, 701u)};

    h.SceneAS->BeginFrame();
    h.Frame->SetPhysicalQueueMap(RG::RGFrame::kIdentityQueueMap);
    h.Frame->BeginFrame(0u);

    // Pre-import SkinPaletteAtlas identically to FrameOrchestrator / RenderServices.
    const RG::RGBuffer preImportedAtlas =
        h.Frame->ImportExternalBuffer("SkinPaletteAtlas", h.PaletteBuffer);
    ASSERT_TRUE(preImportedAtlas.IsValid());

    // External import keeps producerPass live; declaring it at kPostProcess ensures
    // only a real RAW edge from DDGI.SkinPositions schedules it ahead of kEarlySetup.
    const RG::RGPass producerPass = h.Frame->AddPass(
        "Test.SkinPaletteStorageProducer", PassPhase::kPostProcess,
        [preImportedAtlas](RG::RGPassBuilder& builder)
        {
            builder.Write(preImportedAtlas, RG::RGBufferWrite::Storage);
        },
        [](RG::RGContext&) {});

    const DDGISkinnedGeometry::TickResult tick =
        h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);
    ASSERT_EQ(tick.Builds.size(), 1u);

    // An independent graphics pass at kEarlySetup schedules right after
    // DDGI.SkinPositions so PlaceQueues keeps DDGI.SkinPositions on the compute
    // queue, while leaving producerPass's component ranked after DDGI.SkinPositions
    // if the RAW edge were absent.
    const RG::RGPass besidePass = h.Frame->AddPass(
        "Test.BesideGraphics", PassPhase::kEarlySetup,
        [](RG::RGPassBuilder& builder) { builder.PreventCulling(); },
        [](RG::RGContext&) {});
    h.Frame->AddOrderingEdge(producerPass, besidePass);

    AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), tick);
    h.Frame->Execute();
    device->WaitForIdle();

    const RG::RGGraph& graph = h.Frame->Graph();
    const RG::RGPassId skinPassId = FindPassByName(graph, "DDGI.SkinPositions");
    ASSERT_NE(skinPassId, RG::kInvalidId);

    // Deduplicated 1:1 with the pre-imported SkinPaletteAtlas resource.
    EXPECT_EQ(h.Frame->FindBuffer("SkinPaletteAtlas").Id, preImportedAtlas.Id);
    EXPECT_TRUE(graph.HasReadAccess(skinPassId, preImportedAtlas.Id))
        << "DDGI.SkinPositions must declare a Read on the deduplicated SkinPaletteAtlas resource";
    EXPECT_TRUE(HasDeclaredAccess(graph, skinPassId, preImportedAtlas.Id, RG::RGAccess::StorageRead));

    // Producer stays live and strictly precedes DDGI.SkinPositions despite its higher phase.
    ASSERT_FALSE(graph.IsCulled(producerPass.Id))
        << "SkinPaletteAtlas producer must stay live when consumed by DDGI.SkinPositions";
    EXPECT_TRUE(HasSuccessor(graph, producerPass.Id, skinPassId));
    EXPECT_GT(graph.Level(skinPassId), graph.Level(producerPass.Id));
    const uint32_t producerSched = FindScheduledIndex(graph, producerPass.Id);
    const uint32_t skinSched = FindScheduledIndex(graph, skinPassId);
    ASSERT_NE(producerSched, RG::kInvalidId);
    ASSERT_NE(skinSched, RG::kInvalidId);
    EXPECT_LT(producerSched, skinSched);

    // Compiled barrier transitions StorageWrite -> ComputeShader ShaderRead.
    const RG::RGBarrier* barrier = FindBarrierInPassBatch(graph, skinPassId, preImportedAtlas.Id);
    ASSERT_NE(barrier, nullptr) << "DDGI.SkinPositions must emit a RAW barrier on SkinPaletteAtlas";
    EXPECT_EQ(barrier->SrcStage, RG::RGStage::ComputeShader);
    EXPECT_EQ(barrier->SrcAccess, RG::RGAccessMask::ShaderWrite);
    EXPECT_EQ(barrier->DstStage, RG::RGStage::ComputeShader);
    EXPECT_EQ(barrier->DstAccess, RG::RGAccessMask::ShaderRead);
    EXPECT_FALSE(barrier->FirstTouch);

    // Cross-queue async compute submission waits on the graphics producer submission.
    EXPECT_EQ(graph.PassQueue(skinPassId), RG::RGQueue::Compute);
    EXPECT_EQ(graph.PassExecutionQueue(skinPassId), RG::RGQueue::Compute);
    const uint32_t producerSub = graph.PassSubmission(producerPass.Id);
    const uint32_t skinSub = graph.PassSubmission(skinPassId);
    ASSERT_NE(producerSub, RG::kInvalidId);
    ASSERT_NE(skinSub, RG::kInvalidId);
    EXPECT_NE(producerSub, skinSub);
    EXPECT_TRUE(SubmissionWaitsOn(graph, skinSub, producerSub))
        << "compute submission running DDGI.SkinPositions must wait on graphics SkinPaletteAtlas producer";

    if (device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(device->GetValidationStats().Enabled);
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    }
}

TEST(DDGISkinnedGeometryRefitTests,
     SkinPositionsSoftwareLaneOrdersBetweenTransferProducerAndLaterWriter)
{
    DDGISkinnedRefitHarness h{};
    if (!h.Initialize(nullptr, 256u * 1024u))
    {
        if (!h.SkipReason.empty())
        {
            GTEST_SKIP() << h.SkipReason;
        }
        FAIL() << "DDGISkinnedRefitHarness initialization failed";
    }

    IDevice* device = h.Bundle.Device.get();
    const std::vector<GPUInstance> instances{MakeSkinnedInstance(h.SkinnedMeshIndex, 702u)};

    h.Frame->BeginFrame(0u);
    const RG::RGBuffer preImportedAtlas =
        h.Frame->ImportExternalBuffer("SkinPaletteAtlas", h.PaletteBuffer);
    ASSERT_TRUE(preImportedAtlas.IsValid());

    const RG::RGPass transferProducer = h.Frame->AddPass(
        "Test.SkinPaletteTransferProducer", PassPhase::kPostProcess,
        [preImportedAtlas](RG::RGPassBuilder& builder)
        {
            builder.Write(preImportedAtlas, RG::RGBufferWrite::CopyDst);
        },
        [](RG::RGContext&) {});

    const DDGISkinnedGeometry::TickResult tick =
        h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/false);
    EXPECT_TRUE(tick.Builds.empty());

    // A later writer at an early phase tests the WAR edge out of DDGI.SkinPositions.
    const RG::RGPass laterWriter = h.Frame->AddPass(
        "Test.SkinPaletteLaterWriter", PassPhase::kEarlySetup,
        [preImportedAtlas](RG::RGPassBuilder& builder)
        {
            builder.PreventCulling();
            builder.Write(preImportedAtlas, RG::RGBufferWrite::Storage);
        },
        [](RG::RGContext&) {});

    h.Frame->Execute();
    device->WaitForIdle();

    const RG::RGGraph& graph = h.Frame->Graph();
    const RG::RGPassId skinPassId = FindPassByName(graph, "DDGI.SkinPositions");
    ASSERT_NE(skinPassId, RG::kInvalidId);

    EXPECT_EQ(h.Frame->FindBuffer("SkinPaletteAtlas").Id, preImportedAtlas.Id);
    EXPECT_TRUE(graph.HasReadAccess(skinPassId, preImportedAtlas.Id));
    EXPECT_TRUE(HasDeclaredAccess(graph, skinPassId, preImportedAtlas.Id, RG::RGAccess::StorageRead));

    // RAW ordering and TransferWrite -> ComputeShader ShaderRead barrier.
    ASSERT_FALSE(graph.IsCulled(transferProducer.Id));
    EXPECT_TRUE(HasSuccessor(graph, transferProducer.Id, skinPassId));
    const uint32_t producerSched = FindScheduledIndex(graph, transferProducer.Id);
    const uint32_t skinSched = FindScheduledIndex(graph, skinPassId);
    const uint32_t laterWriterSched = FindScheduledIndex(graph, laterWriter.Id);
    ASSERT_NE(producerSched, RG::kInvalidId);
    ASSERT_NE(skinSched, RG::kInvalidId);
    ASSERT_NE(laterWriterSched, RG::kInvalidId);
    EXPECT_LT(producerSched, skinSched);

    const RG::RGBarrier* rawBarrier = FindBarrierInPassBatch(graph, skinPassId, preImportedAtlas.Id);
    ASSERT_NE(rawBarrier, nullptr);
    EXPECT_EQ(rawBarrier->SrcStage, RG::RGStage::Transfer);
    EXPECT_EQ(rawBarrier->SrcAccess, RG::RGAccessMask::TransferWrite);
    EXPECT_EQ(rawBarrier->DstStage, RG::RGStage::ComputeShader);
    EXPECT_EQ(rawBarrier->DstAccess, RG::RGAccessMask::ShaderRead);
    EXPECT_FALSE(rawBarrier->FirstTouch);

    // WAR ordering and ComputeShader -> StorageWrite barrier on the subsequent writer.
    EXPECT_TRUE(HasSuccessor(graph, skinPassId, laterWriter.Id));
    EXPECT_LT(skinSched, laterWriterSched);
    const RG::RGBarrier* warBarrier =
        FindBarrierInPassBatch(graph, laterWriter.Id, preImportedAtlas.Id);
    ASSERT_NE(warBarrier, nullptr);
    EXPECT_NE(warBarrier->SrcStage & RG::RGStage::ComputeShader, 0u);
    EXPECT_EQ(warBarrier->DstStage, RG::RGStage::ComputeShader);
    EXPECT_EQ(warBarrier->DstAccess, RG::RGAccessMask::ShaderWrite);

    if (device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(device->GetValidationStats().Enabled);
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    }
}

TEST(DDGISkinnedGeometryRefitTests,
     SkinPositionsStandaloneImportsAndReadsPaletteBufferWithoutPriorImport)
{
    DDGISkinnedRefitHarness h{};
    if (!h.Initialize("Test.SkinnedPaletteStandalone", 256u * 1024u))
    {
        if (!h.SkipReason.empty())
        {
            GTEST_SKIP() << h.SkipReason;
        }
        FAIL() << "DDGISkinnedRefitHarness initialization failed";
    }
    ASSERT_TRUE(h.Channel.IsValid());

    IDevice* device = h.Bundle.Device.get();
    const std::vector<GPUInstance> instances{MakeSkinnedInstance(h.SkinnedMeshIndex, 703u)};

    h.SceneAS->BeginFrame();
    h.Frame->BeginFrame(0u);
    ASSERT_FALSE(h.Frame->FindBuffer("SkinPaletteAtlas").IsValid());

    // Standalone call (no FrameOrchestrator pre-import): Tick imports and reads paletteBuffer.
    const DDGISkinnedGeometry::TickResult tick =
        h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);
    ASSERT_EQ(tick.Builds.size(), 1u);

    const RG::RGBuffer importedAtlas = h.Frame->FindBuffer("SkinPaletteAtlas");
    ASSERT_TRUE(importedAtlas.IsValid());
    EXPECT_EQ(h.Frame->Graph().ResourceDesc(importedAtlas.Id).SizeBytes, h.PaletteBytes);
    EXPECT_FALSE(h.Frame->Graph().ResourceDesc(importedAtlas.Id).OrderingProxy);

    // Subsequent import of the same handle deduplicates to the resource created by Tick.
    const RG::RGBuffer reimportedAtlas =
        h.Frame->ImportExternalBuffer("SkinPaletteAtlas", h.PaletteBuffer);
    EXPECT_EQ(reimportedAtlas.Id, importedAtlas.Id);

    AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), tick);
    h.Frame->Execute();
    device->WaitForIdle();

    const RG::RGGraph& graph = h.Frame->Graph();
    const RG::RGPassId skinPassId = FindPassByName(graph, "DDGI.SkinPositions");
    ASSERT_NE(skinPassId, RG::kInvalidId);
    EXPECT_TRUE(graph.HasReadAccess(skinPassId, importedAtlas.Id));
    EXPECT_TRUE(HasDeclaredAccess(graph, skinPassId, importedAtlas.Id, RG::RGAccess::StorageRead));

    const RG::RGBarrier* firstTouchBarrier =
        FindBarrierInPassBatch(graph, skinPassId, importedAtlas.Id);
    ASSERT_NE(firstTouchBarrier, nullptr);
    EXPECT_EQ(firstTouchBarrier->SrcStage, RG::RGStage::BottomOfPipe);
    EXPECT_EQ(firstTouchBarrier->SrcAccess, RG::RGAccessMask::None);
    EXPECT_EQ(firstTouchBarrier->DstStage, RG::RGStage::ComputeShader);
    EXPECT_EQ(firstTouchBarrier->DstAccess, RG::RGAccessMask::ShaderRead);
    EXPECT_TRUE(firstTouchBarrier->FirstTouch);

    if (device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(device->GetValidationStats().Enabled);
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    }
}

TEST(DDGISkinnedGeometryRefitTests,
     MeshGPURegistryGrantsStorageUsageToSkinPositionsStreamsAndBindsValidStorageBuffers)
{
    DDGISkinnedRefitHarness h{};
    if (!h.Initialize("Test.SkinnedStreamStorageUsage", 256u * 1024u))
    {
        if (!h.SkipReason.empty())
        {
            GTEST_SKIP() << h.SkipReason;
        }
        FAIL() << "DDGISkinnedRefitHarness initialization failed";
    }
    ASSERT_TRUE(h.Channel.IsValid());
    ASSERT_NE(h.Bundle.Tracker, nullptr);

    IDevice* device = h.Bundle.Device.get();
    SpyDeviceTracker& tracker = *h.Bundle.Tracker;

    constexpr uint32_t kVertexBit = static_cast<uint32_t>(BufferUsage::Vertex);
    constexpr uint32_t kIndexBit = static_cast<uint32_t>(BufferUsage::Index);
    constexpr uint32_t kStorageBit = static_cast<uint32_t>(BufferUsage::Storage);
    constexpr uint32_t kRayQueryBits =
        static_cast<uint32_t>(BufferUsage::ShaderDeviceAddress) |
        static_cast<uint32_t>(BufferUsage::AccelerationStructureBuildInput);

    auto checkPoolUsage = [&](BufferHandle handle,
                              const char* expectedName,
                              uint32_t requiredBits,
                              uint32_t forbiddenBits)
    {
        ASSERT_TRUE(handle.IsValid()) << expectedName << " handle must be valid";
        const BufferCreateRecord* rec = tracker.FindBufferCreate(handle);
        ASSERT_NE(rec, nullptr) << "missing CreateBuffer record for " << expectedName;
        EXPECT_EQ(rec->DebugName, expectedName);
        EXPECT_EQ(rec->MemoryUsage, BufferMemoryUsage::UploadDeviceLocalPreferred) << expectedName;
        EXPECT_EQ(rec->Usage & requiredBits, requiredBits)
            << expectedName << " usage 0x" << std::hex << rec->Usage << " missing required bits 0x" << requiredBits;
        EXPECT_EQ(rec->Usage & forbiddenBits, 0u)
            << expectedName << " usage 0x" << std::hex << rec->Usage << " carries forbidden bits 0x" << forbiddenBits;
    };

    // Register an 8-influence skinned mesh carrying every vertex stream and index buffer.
    // Wire GPUScene briefly so fullEntry receives a distinct gpuMeshIndex (0u, not ~0u).
    const Mesh fullMesh = MakeFullStreamSkinnedTriangleMesh();
    h.MeshRegistry.SetGPUScene(h.Scene.get());
    const MeshGPUHandle fullHandle =
        h.MeshRegistry.RegisterSubmesh({GUID::Generate(), 0}, fullMesh, /*retainCpuMesh=*/true);
    h.MeshRegistry.SetGPUScene(nullptr);
    const MeshGPUEntry* fullEntry = h.MeshRegistry.Find(fullHandle);
    ASSERT_NE(fullEntry, nullptr);
    ASSERT_NE(fullEntry->gpuMeshIndex, ~0u);
    MeshGPUEntryBindings bindings{};
    ASSERT_TRUE(h.MeshRegistry.TryGetDrawableBindings(*fullEntry, bindings));

    // All 5 streams DDGI.SkinPositions binds as storage buffers must carry BufferUsage::Storage.
    checkPoolUsage(bindings.coreVB, "MeshGPU.Bucket.CoreVB", kVertexBit | kStorageBit, 0u);
    checkPoolUsage(bindings.jointsVB, "MeshGPU.Bucket.JointsVB", kVertexBit | kStorageBit, 0u);
    checkPoolUsage(bindings.weightsVB, "MeshGPU.Bucket.WeightsVB", kVertexBit | kStorageBit, 0u);
    checkPoolUsage(bindings.joints1VB, "MeshGPU.Bucket.Joints1VB", kVertexBit | kStorageBit, 0u);
    checkPoolUsage(bindings.weights1VB, "MeshGPU.Bucket.Weights1VB", kVertexBit | kStorageBit, 0u);

    // Streams not bound as storage buffers must not gain BufferUsage::Storage.
    checkPoolUsage(bindings.indexBuffer, "MeshGPU.Bucket.IB16", kIndexBit, kStorageBit);
    checkPoolUsage(bindings.tangentVB, "MeshGPU.Bucket.TangentVB", kVertexBit, kStorageBit);
    checkPoolUsage(bindings.colorVB, "MeshGPU.Bucket.ColorVB", kVertexBit, kStorageBit);
    checkPoolUsage(bindings.uv1VB, "MeshGPU.Bucket.UV1VB", kVertexBit, kStorageBit);
    checkPoolUsage(bindings.extraUvVB[0], "MeshGPU.Bucket.UV2VB", kVertexBit, kStorageBit);

    // Execute DDGI.SkinPositions on both the hardware and software lanes and assert every
    // buffer passed to StorageBuffer descriptor bindings was created with BufferUsage::Storage.
    const std::vector<GPUInstance> instances{MakeSkinnedInstance(fullEntry->gpuMeshIndex, 801u)};
    for (const bool hardwareLane : {true, false})
    {
        if (!hardwareLane)
        {
            h.Skinned->RetireAll();
        }
        tracker.ClearBufferBinds();
        h.SceneAS->BeginFrame();
        h.Frame->BeginFrame(hardwareLane ? 0u : 1u);
        const DDGISkinnedGeometry::TickResult tick =
            h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, hardwareLane);
        if (hardwareLane)
        {
            ASSERT_EQ(tick.Builds.size(), 1u);
            AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), tick);
        }
        h.Frame->Execute();
        device->WaitForIdle();

        std::set<uint32_t> writtenBindings;
        std::set<uint64_t> boundStorageBuffers;
        BufferHandle boundPaletteBuffer{};
        for (const BufferBindRecord& bind : tracker.BufferBinds())
        {
            if (bind.DescriptorSetDebugName != "DDGI.SkinPositions.Set0")
            {
                continue;
            }
            writtenBindings.insert(bind.Binding);
            if (bind.Type == DescriptorType::UniformBuffer)
            {
                EXPECT_EQ(bind.Binding, 0u);
                continue;
            }
            const BufferCreateRecord* rec = tracker.FindBufferCreate(bind.Buffer);
            ASSERT_NE(rec, nullptr) << "unbound or untracked buffer at binding " << bind.Binding;
            EXPECT_NE(rec->Usage & kStorageBit, 0u)
                << "DDGI.SkinPositions binding " << bind.Binding << " ('" << rec->DebugName
                << "') lacks BufferUsage::Storage (hardwareLane=" << hardwareLane << ")";
            boundStorageBuffers.insert(static_cast<uint64_t>(bind.Buffer));
            if (bind.Binding == 6u)
            {
                boundPaletteBuffer = bind.Buffer;
            }
        }

        EXPECT_EQ(writtenBindings.size(), 8u)
            << "all 8 bindings (0..7) of DDGI.SkinPositions.Set0 must be written";
        for (uint32_t binding = 0u; binding < 8u; ++binding)
        {
            EXPECT_TRUE(writtenBindings.contains(binding))
                << "missing binding " << binding << " in DDGI.SkinPositions.Set0";
        }
        EXPECT_EQ(boundPaletteBuffer, h.PaletteBuffer)
            << "binding 6 (BonePaletteAtlas) must bind the frame's palette buffer";
        EXPECT_TRUE(boundStorageBuffers.contains(static_cast<uint64_t>(bindings.coreVB)));
        EXPECT_TRUE(boundStorageBuffers.contains(static_cast<uint64_t>(bindings.jointsVB)));
        EXPECT_TRUE(boundStorageBuffers.contains(static_cast<uint64_t>(bindings.weightsVB)));
        EXPECT_TRUE(boundStorageBuffers.contains(static_cast<uint64_t>(bindings.joints1VB)));
        EXPECT_TRUE(boundStorageBuffers.contains(static_cast<uint64_t>(bindings.weights1VB)));
        EXPECT_TRUE(boundStorageBuffers.contains(static_cast<uint64_t>(h.PaletteBuffer)));
        EXPECT_EQ(boundStorageBuffers.size(), 7u)
            << "expected all 5 mesh streams, BonePaletteAtlas, and SkinnedPositions output";
    }

    // Software-lane capability profile (supportsRayQuery == false): the 5 vertex streams
    // still receive BufferUsage::Storage without acquiring ray-query-only usage bits.
    {
        struct ScopedSwRegistry
        {
            SpyDeviceTracker& Tracker;
            MeshGPURegistry Registry;

            ScopedSwRegistry(SpyDeviceTracker& trackerRef, IDevice* dev)
                : Tracker(trackerRef)
            {
                Tracker.SetForceNoRayQuery(true);
                Registry.Initialize(dev);
            }

            ~ScopedSwRegistry()
            {
                Registry.Shutdown();
                Tracker.SetForceNoRayQuery(false);
            }
        };

        ScopedSwRegistry swScope(tracker, device);
        const MeshGPUHandle swHandle =
            swScope.Registry.RegisterSubmesh({GUID::Generate(), 0}, fullMesh, /*retainCpuMesh=*/true);
        const MeshGPUEntry* swEntry = swScope.Registry.Find(swHandle);
        ASSERT_NE(swEntry, nullptr);
        MeshGPUEntryBindings swBindings{};
        ASSERT_TRUE(swScope.Registry.TryGetDrawableBindings(*swEntry, swBindings));

        checkPoolUsage(swBindings.coreVB, "MeshGPU.Bucket.CoreVB", kVertexBit | kStorageBit, kRayQueryBits);
        checkPoolUsage(swBindings.jointsVB, "MeshGPU.Bucket.JointsVB", kVertexBit | kStorageBit, kRayQueryBits);
        checkPoolUsage(swBindings.weightsVB, "MeshGPU.Bucket.WeightsVB", kVertexBit | kStorageBit, kRayQueryBits);
        checkPoolUsage(swBindings.joints1VB, "MeshGPU.Bucket.Joints1VB", kVertexBit | kStorageBit, kRayQueryBits);
        checkPoolUsage(swBindings.weights1VB, "MeshGPU.Bucket.Weights1VB", kVertexBit | kStorageBit, kRayQueryBits);
        checkPoolUsage(swBindings.indexBuffer, "MeshGPU.Bucket.IB16", kIndexBit, kStorageBit | kRayQueryBits);
        checkPoolUsage(swBindings.tangentVB, "MeshGPU.Bucket.TangentVB", kVertexBit, kStorageBit | kRayQueryBits);
        checkPoolUsage(swBindings.colorVB, "MeshGPU.Bucket.ColorVB", kVertexBit, kStorageBit | kRayQueryBits);
        checkPoolUsage(swBindings.uv1VB, "MeshGPU.Bucket.UV1VB", kVertexBit, kStorageBit | kRayQueryBits);
        checkPoolUsage(swBindings.extraUvVB[0], "MeshGPU.Bucket.UV2VB", kVertexBit, kStorageBit | kRayQueryBits);
    }

    if (device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(device->GetValidationStats().Enabled);
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    }
}

TEST(DDGISkinnedGeometryRefitTests,
     SkinPositionsBindsBonePaletteAtlasAndTransformsPosedVerticesOnGpu)
{
    DDGISkinnedRefitHarness h{};
    if (!h.Initialize(nullptr, 256u * 1024u))
    {
        if (!h.SkipReason.empty())
        {
            GTEST_SKIP() << h.SkipReason;
        }
        FAIL() << "DDGISkinnedRefitHarness initialization failed";
    }
    ASSERT_NE(h.Bundle.Tracker, nullptr);

    IDevice* device = h.Bundle.Device.get();
    SpyDeviceTracker& tracker = *h.Bundle.Tracker;

    // Pack bone slot 0 as identity and slot 1 as a non-identity translation (+5, +2, -3).
    constexpr uint32_t kBoneSlots = 4u;
    const Vector3 kTranslation(5.0f, 2.0f, -3.0f);
    std::vector<float> paletteFloats(static_cast<size_t>(kBoneSlots) * BonePaletteLayout::kFloatsPerBone, 0.0f);
    const Matrix4x4 identity = Matrix4x4::Identity();
    const Matrix4x4 translated = Matrix4x4::Translation(kTranslation);
    for (uint32_t slot = 0u; slot < kBoneSlots; ++slot)
    {
        const Matrix4x4& mat = (slot == 1u) ? translated : identity;
        BonePaletteLayout::PackMat4ToRows(
            mat.Data(),
            paletteFloats.data() + static_cast<size_t>(slot) * BonePaletteLayout::kFloatsPerBone);
    }

    struct ScopedBuffer
    {
        IDevice* Dev = nullptr;
        BufferHandle Handle{};
        ~ScopedBuffer()
        {
            if (Dev != nullptr && Handle.IsValid())
            {
                Dev->DestroyBuffer(Handle);
            }
        }
    };

    const uint64_t paletteBytes = static_cast<uint64_t>(paletteFloats.size()) * sizeof(float);
    BufferDesc paletteDesc{};
    paletteDesc.size = paletteBytes;
    paletteDesc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferDst);
    paletteDesc.memoryUsage = BufferMemoryUsage::Upload;
    paletteDesc.debugName = "Test.TranslatedBonePalette";
    const ScopedBuffer translatedPalette{device, device->CreateBuffer(paletteDesc)};
    ASSERT_TRUE(translatedPalette.Handle.IsValid());
    device->UpdateBuffer(translatedPalette.Handle, 0u, static_cast<size_t>(paletteBytes), paletteFloats.data());

    // Instance uses skinPaletteOffset = 1u so joint 0 samples bone slot 1 (+5, +2, -3).
    const std::vector<GPUInstance> instances{MakeSkinnedInstance(h.SkinnedMeshIndex, 850u)};
    tracker.ClearBufferBinds();
    h.Frame->BeginFrame(0u);
    (void)h.Skinned->Tick(*h.Frame, instances, translatedPalette.Handle, paletteBytes, /*hardwareLane=*/false);

    DDGISkinnedGeometry::PosedBuffer posed{};
    ASSERT_TRUE(h.Skinned->TryGetPosedBuffer(850u, h.SkinnedMeshIndex, 3u, posed));
    ASSERT_EQ(posed.Bytes, 3u * 32u);

    BufferDesc readbackDesc{};
    readbackDesc.size = posed.Bytes;
    readbackDesc.usage = static_cast<uint32_t>(BufferUsage::TransferDst);
    readbackDesc.memoryUsage = BufferMemoryUsage::Readback;
    readbackDesc.debugName = "Test.PosedVertexReadback";
    const ScopedBuffer readbackBuf{device, device->CreateBuffer(readbackDesc)};
    ASSERT_TRUE(readbackBuf.Handle.IsValid());

    const RG::RGBuffer readbackRG =
        h.Frame->ImportExternalBuffer("Test.PosedVertexReadback", readbackBuf.Handle, posed.Bytes);
    const BufferHandle readbackHandle = readbackBuf.Handle;
    h.Frame->AddPass(
        "Test.ReadbackPosedPositions", PassPhase::kPostProcess,
        [posed, readbackRG](RG::RGPassBuilder& builder)
        {
            builder.PreventCulling();
            builder.Read(posed.RG, RG::RGBufferRead::CopySrc);
            builder.Write(readbackRG, RG::RGBufferWrite::CopyDst);
        },
        [posed, readbackHandle](RG::RGContext& ctx)
        {
            if (ctx.Cmd != nullptr)
            {
                ctx.Cmd->CopyBuffer(posed.Buffer, readbackHandle, posed.Bytes, 0u, 0u);
            }
        });

    h.Frame->Execute();
    device->WaitForIdle();

    // Verify all 8 descriptor bindings (including binding 6 = translatedPalette) were written.
    std::set<uint32_t> writtenBindings;
    BufferHandle binding6Buffer{};
    for (const BufferBindRecord& bind : tracker.BufferBinds())
    {
        if (bind.DescriptorSetDebugName != "DDGI.SkinPositions.Set0")
        {
            continue;
        }
        writtenBindings.insert(bind.Binding);
        if (bind.Binding == 6u)
        {
            EXPECT_EQ(bind.Type, DescriptorType::StorageBuffer);
            binding6Buffer = bind.Buffer;
        }
    }
    EXPECT_EQ(writtenBindings.size(), 8u);
    EXPECT_EQ(binding6Buffer, translatedPalette.Handle)
        << "DDGI.SkinPositions binding 6 (BonePaletteAtlas) must bind the bone palette buffer";

    // Verify the live GPU dispatch transformed all 3 bind-pose vertices by (+5, +2, -3).
    struct PosedVertexRecord
    {
        Vector3 Position;
        Vector3 Normal;
        float Uv0U = 0.0f;
        float Uv0V = 0.0f;
    };
    static_assert(sizeof(PosedVertexRecord) == 32u);

    std::array<PosedVertexRecord, 3> posedVerts{};
    {
        const void* mapped = device->MapBuffer(readbackBuf.Handle);
        const ScopedUnmap unmap{device, readbackBuf.Handle, mapped};
        ASSERT_NE(mapped, nullptr);
        std::memcpy(posedVerts.data(), mapped, sizeof(posedVerts));
    }
    const std::array<Vector3, 3> bindPositions{
        Vector3(-0.5f, -0.5f, 0.0f),
        Vector3(0.5f, -0.5f, 0.0f),
        Vector3(0.0f, 0.5f, 0.0f),
    };
    for (uint32_t i = 0u; i < 3u; ++i)
    {
        const Vector3 expectedPos = bindPositions[i] + kTranslation;
        EXPECT_NEAR(posedVerts[i].Position.x, expectedPos.x, 1e-4f) << "vertex " << i;
        EXPECT_NEAR(posedVerts[i].Position.y, expectedPos.y, 1e-4f) << "vertex " << i;
        EXPECT_NEAR(posedVerts[i].Position.z, expectedPos.z, 1e-4f) << "vertex " << i;
        EXPECT_NEAR(posedVerts[i].Normal.x, 0.0f, 1e-4f) << "vertex " << i;
        EXPECT_NEAR(posedVerts[i].Normal.y, 0.0f, 1e-4f) << "vertex " << i;
        EXPECT_NEAR(posedVerts[i].Normal.z, 1.0f, 1e-4f) << "vertex " << i;
        EXPECT_NEAR(posedVerts[i].Uv0U, 0.5f * static_cast<float>(i), 1e-4f) << "vertex " << i;
        EXPECT_NEAR(posedVerts[i].Uv0V, i == 2u ? 1.0f : 0.0f, 1e-4f) << "vertex " << i;
    }

    if (device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(device->GetValidationStats().Enabled);
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    }
}

TEST(DDGISkinnedGeometryRefitTests, FindMissingSkinBindingValidatesSet0ContractAndRealShaderPackage)
{
    auto makeCompleteMeta = []()
    {
        ShaderMeta meta{};
        DescriptorSetMeta set0{};
        set0.Set = 0u;
        set0.Bindings = {
            DescriptorBindingMeta{.Binding = 0u, .Name = "SkinParams", .Type = ShaderMetaBindingType::kUniformBuffer},
            DescriptorBindingMeta{.Binding = 1u, .Name = "CoreVertices", .Type = ShaderMetaBindingType::kStorageBuffer},
            DescriptorBindingMeta{.Binding = 2u, .Name = "JointsStream", .Type = ShaderMetaBindingType::kStorageBuffer},
            DescriptorBindingMeta{.Binding = 3u, .Name = "WeightsStream", .Type = ShaderMetaBindingType::kStorageBuffer},
            DescriptorBindingMeta{.Binding = 4u, .Name = "Joints1Stream", .Type = ShaderMetaBindingType::kStorageBuffer},
            DescriptorBindingMeta{.Binding = 5u, .Name = "Weights1Stream", .Type = ShaderMetaBindingType::kStorageBuffer},
            DescriptorBindingMeta{.Binding = 6u, .Name = "BonePaletteAtlas", .Type = ShaderMetaBindingType::kStorageBuffer},
            DescriptorBindingMeta{.Binding = 7u, .Name = "SkinnedPositions", .Type = ShaderMetaBindingType::kStorageBuffer},
        };
        meta.Sets.push_back(std::move(set0));
        return meta;
    };

    // All 8 required set-0 bindings with expected types satisfy the contract.
    EXPECT_EQ(FindMissingSkinBinding(makeCompleteMeta()), std::nullopt);

    // Empty meta (no set 0) reports the first required binding.
    EXPECT_EQ(FindMissingSkinBinding(ShaderMeta{}), std::optional<std::string_view>{"SkinParams"});

    // Removing BonePaletteAtlas reports "BonePaletteAtlas".
    {
        ShaderMeta missingPalette = makeCompleteMeta();
        std::erase_if(missingPalette.Sets[0].Bindings,
                      [](const DescriptorBindingMeta& b) { return b.Name == "BonePaletteAtlas"; });
        EXPECT_EQ(FindMissingSkinBinding(missingPalette), std::optional<std::string_view>{"BonePaletteAtlas"});
    }

    // Renaming BonePaletteAtlas to the block type name ("BonePaletteAtlasSSBO") reports "BonePaletteAtlas".
    {
        ShaderMeta wrongPaletteName = makeCompleteMeta();
        for (DescriptorBindingMeta& b : wrongPaletteName.Sets[0].Bindings)
        {
            if (b.Name == "BonePaletteAtlas")
            {
                b.Name = "BonePaletteAtlasSSBO";
            }
        }
        EXPECT_EQ(FindMissingSkinBinding(wrongPaletteName), std::optional<std::string_view>{"BonePaletteAtlas"});
    }

    // Removing another required binding ("CoreVertices") reports it.
    {
        ShaderMeta missingCore = makeCompleteMeta();
        std::erase_if(missingCore.Sets[0].Bindings,
                      [](const DescriptorBindingMeta& b) { return b.Name == "CoreVertices"; });
        EXPECT_EQ(FindMissingSkinBinding(missingCore), std::optional<std::string_view>{"CoreVertices"});
    }

    // Wrong descriptor type on a required binding reports that binding.
    {
        ShaderMeta wrongPaletteType = makeCompleteMeta();
        for (DescriptorBindingMeta& b : wrongPaletteType.Sets[0].Bindings)
        {
            if (b.Name == "BonePaletteAtlas")
            {
                b.Type = ShaderMetaBindingType::kUniformBuffer;
            }
        }
        EXPECT_EQ(FindMissingSkinBinding(wrongPaletteType), std::optional<std::string_view>{"BonePaletteAtlas"});
    }
    {
        ShaderMeta wrongParamsType = makeCompleteMeta();
        for (DescriptorBindingMeta& b : wrongParamsType.Sets[0].Bindings)
        {
            if (b.Name == "SkinParams")
            {
                b.Type = ShaderMetaBindingType::kStorageBuffer;
            }
        }
        EXPECT_EQ(FindMissingSkinBinding(wrongParamsType), std::optional<std::string_view>{"SkinParams"});
    }

    // Real cooked Shaders/ddgi_skin_positions.shaderpkg reflection satisfies the contract.
    ShaderPackage pkg{};
    std::string loadError;
    ASSERT_TRUE(LoadShaderPkg("Shaders/ddgi_skin_positions.shaderpkg", ShaderSourceKind::SpirV, pkg, &loadError))
        << loadError;
    EXPECT_EQ(FindMissingSkinBinding(pkg.meta), std::nullopt);
}

TEST(DDGISkinnedGeometryRefitTests,
     SoftwareLanePosesVerticesOnDeviceWithoutRayQueryOrBufferDeviceAddress)
{
    DDGISkinnedRefitHarness h{};
    if (!h.Initialize(nullptr, 256u * 1024u))
    {
        if (!h.SkipReason.empty())
        {
            GTEST_SKIP() << h.SkipReason;
        }
        FAIL() << "DDGISkinnedRefitHarness initialization failed";
    }
    ASSERT_NE(h.Bundle.Tracker, nullptr);

    IDevice* device = h.Bundle.Device.get();
    SpyDeviceTracker& tracker = *h.Bundle.Tracker;

    struct ScopedNoRayQueryNoBda
    {
        SpyDeviceTracker& Tracker;
        IDevice* Dev = nullptr;
        MeshGPURegistry Registry;
        std::unique_ptr<DDGISkinnedGeometry> Skinned;

        ScopedNoRayQueryNoBda(SpyDeviceTracker& trackerRef, IDevice* dev)
            : Tracker(trackerRef), Dev(dev)
        {
            Tracker.SetForceNoRayQuery(true);
            Tracker.SetForceNoBufferDeviceAddress(true);
            Registry.Initialize(dev);
            Skinned = std::make_unique<DDGISkinnedGeometry>(dev, &Registry, /*sceneAS=*/nullptr);
        }

        ~ScopedNoRayQueryNoBda()
        {
            if (Dev != nullptr)
            {
                Dev->WaitForIdle();
            }
            if (Skinned)
            {
                Skinned->RetireAll();
                Skinned.reset();
            }
            Registry.Shutdown();
            Tracker.SetForceNoBufferDeviceAddress(false);
            Tracker.SetForceNoRayQuery(false);
        }
    };

    ScopedNoRayQueryNoBda swScope(tracker, device);
    ASSERT_FALSE(device->GetCapabilities().supportsRayQuery);

    const MeshGPUHandle swMeshHandle =
        swScope.Registry.RegisterSubmesh({GUID::Generate(), 0}, MakeSkinnedTriangleMesh(), /*retainCpuMesh=*/true);
    const MeshGPUEntry* swMeshEntry = swScope.Registry.Find(swMeshHandle);
    ASSERT_NE(swMeshEntry, nullptr);

    constexpr uint32_t kBoneSlots = 4u;
    const Vector3 kTranslation(3.0f, -4.0f, 7.0f);
    std::vector<float> paletteFloats(static_cast<size_t>(kBoneSlots) * BonePaletteLayout::kFloatsPerBone, 0.0f);
    const Matrix4x4 identity = Matrix4x4::Identity();
    const Matrix4x4 translated = Matrix4x4::Translation(kTranslation);
    for (uint32_t slot = 0u; slot < kBoneSlots; ++slot)
    {
        const Matrix4x4& mat = (slot == 1u) ? translated : identity;
        BonePaletteLayout::PackMat4ToRows(
            mat.Data(),
            paletteFloats.data() + static_cast<size_t>(slot) * BonePaletteLayout::kFloatsPerBone);
    }

    struct ScopedBuffer
    {
        IDevice* Dev = nullptr;
        BufferHandle Handle{};
        ~ScopedBuffer()
        {
            if (Dev != nullptr && Handle.IsValid())
            {
                Dev->DestroyBuffer(Handle);
            }
        }
    };

    const uint64_t paletteBytes = static_cast<uint64_t>(paletteFloats.size()) * sizeof(float);
    BufferDesc paletteDesc{};
    paletteDesc.size = paletteBytes;
    paletteDesc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferDst);
    paletteDesc.memoryUsage = BufferMemoryUsage::Upload;
    paletteDesc.debugName = "Test.SwNoBdaPalette";
    const ScopedBuffer paletteBuf{device, device->CreateBuffer(paletteDesc)};
    ASSERT_TRUE(paletteBuf.Handle.IsValid());
    device->UpdateBuffer(paletteBuf.Handle, 0u, static_cast<size_t>(paletteBytes), paletteFloats.data());

    const std::vector<GPUInstance> instances{MakeSkinnedInstance(swMeshEntry->gpuMeshIndex, 910u)};
    tracker.ClearBufferDeviceAddressCalls();
    h.Frame->BeginFrame(0u);
    const DDGISkinnedGeometry::TickResult tick =
        swScope.Skinned->Tick(*h.Frame, instances, paletteBuf.Handle, paletteBytes, /*hardwareLane=*/false);
    EXPECT_TRUE(tick.Builds.empty());
    EXPECT_TRUE(tick.TlasRows.empty());
    EXPECT_EQ(tick.ConfirmToken, nullptr);
    EXPECT_EQ(tracker.BufferDeviceAddressCalls(), 0u)
        << "software lane must not query buffer device addresses";

    DDGISkinnedGeometry::PosedBuffer posed{};
    ASSERT_TRUE(swScope.Skinned->TryGetPosedBuffer(910u, swMeshEntry->gpuMeshIndex, 3u, posed))
        << "software lane must keep skinned entries when GetBufferDeviceAddress returns 0";
    EXPECT_TRUE(posed.Buffer.IsValid());
    EXPECT_TRUE(posed.RG.IsValid());
    ASSERT_EQ(posed.Bytes, 3u * 32u);

    const BufferCreateRecord* posedRec = tracker.FindBufferCreate(posed.Buffer);
    ASSERT_NE(posedRec, nullptr);
    EXPECT_EQ(posedRec->DebugName, "DDGI.SkinnedPositions");
    constexpr uint32_t kStorageBit = static_cast<uint32_t>(BufferUsage::Storage);
    constexpr uint32_t kHwOnlyBits =
        static_cast<uint32_t>(BufferUsage::AccelerationStructureBuildInput) |
        static_cast<uint32_t>(BufferUsage::ShaderDeviceAddress);
    EXPECT_EQ(posedRec->Usage, kStorageBit)
        << "software-lane DDGI.SkinnedPositions must request Storage usage only";
    EXPECT_EQ(posedRec->Usage & kHwOnlyBits, 0u);

    BufferDesc readbackDesc{};
    readbackDesc.size = posed.Bytes;
    readbackDesc.usage = static_cast<uint32_t>(BufferUsage::TransferDst);
    readbackDesc.memoryUsage = BufferMemoryUsage::Readback;
    readbackDesc.debugName = "Test.SwNoBdaReadback";
    const ScopedBuffer readbackBuf{device, device->CreateBuffer(readbackDesc)};
    ASSERT_TRUE(readbackBuf.Handle.IsValid());

    const RG::RGBuffer readbackRG =
        h.Frame->ImportExternalBuffer("Test.SwNoBdaReadback", readbackBuf.Handle, posed.Bytes);
    const BufferHandle readbackHandle = readbackBuf.Handle;
    h.Frame->AddPass(
        "Test.ReadbackSwNoBdaPosed", PassPhase::kPostProcess,
        [posed, readbackRG](RG::RGPassBuilder& builder)
        {
            builder.PreventCulling();
            builder.Read(posed.RG, RG::RGBufferRead::CopySrc);
            builder.Write(readbackRG, RG::RGBufferWrite::CopyDst);
        },
        [posed, readbackHandle](RG::RGContext& ctx)
        {
            if (ctx.Cmd != nullptr)
            {
                ctx.Cmd->CopyBuffer(posed.Buffer, readbackHandle, posed.Bytes, 0u, 0u);
            }
        });

    h.Frame->Execute();
    device->WaitForIdle();

    struct PosedVertexRecord
    {
        Vector3 Position;
        Vector3 Normal;
        float Uv0U = 0.0f;
        float Uv0V = 0.0f;
    };
    static_assert(sizeof(PosedVertexRecord) == 32u);

    std::array<PosedVertexRecord, 3> posedVerts{};
    {
        const void* mapped = device->MapBuffer(readbackBuf.Handle);
        const ScopedUnmap unmap{device, readbackBuf.Handle, mapped};
        ASSERT_NE(mapped, nullptr);
        std::memcpy(posedVerts.data(), mapped, sizeof(posedVerts));
    }

    const std::array<Vector3, 3> bindPositions{
        Vector3(-0.5f, -0.5f, 0.0f),
        Vector3(0.5f, -0.5f, 0.0f),
        Vector3(0.0f, 0.5f, 0.0f),
    };
    for (uint32_t i = 0u; i < 3u; ++i)
    {
        const Vector3 expectedPos = bindPositions[i] + kTranslation;
        EXPECT_NEAR(posedVerts[i].Position.x, expectedPos.x, 1e-4f) << "vertex " << i;
        EXPECT_NEAR(posedVerts[i].Position.y, expectedPos.y, 1e-4f) << "vertex " << i;
        EXPECT_NEAR(posedVerts[i].Position.z, expectedPos.z, 1e-4f) << "vertex " << i;
        EXPECT_NEAR(posedVerts[i].Normal.x, 0.0f, 1e-4f) << "vertex " << i;
        EXPECT_NEAR(posedVerts[i].Normal.y, 0.0f, 1e-4f) << "vertex " << i;
        EXPECT_NEAR(posedVerts[i].Normal.z, 1.0f, 1e-4f) << "vertex " << i;
    }

    if (device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(device->GetValidationStats().Enabled);
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    }
}

TEST(DDGISkinnedGeometryRefitTests,
     LaneSwitchThroughRetireAllRecreatesEntryWithMatchingBufferUsageAndBlas)
{
    DDGISkinnedRefitHarness h{};
    if (!h.Initialize("Test.SkinnedLaneSwitch", 256u * 1024u))
    {
        if (!h.SkipReason.empty())
        {
            GTEST_SKIP() << h.SkipReason;
        }
        FAIL() << "DDGISkinnedRefitHarness initialization failed";
    }
    ASSERT_TRUE(h.Channel.IsValid());
    ASSERT_NE(h.Bundle.Tracker, nullptr);

    IDevice* device = h.Bundle.Device.get();
    SpyAccelerationStructureBackend* spy = h.Bundle.Spy;
    SpyDeviceTracker& tracker = *h.Bundle.Tracker;
    const std::vector<GPUInstance> instances{MakeSkinnedInstance(h.SkinnedMeshIndex, 920u)};

    constexpr uint32_t kStorageBit = static_cast<uint32_t>(BufferUsage::Storage);
    constexpr uint32_t kHwBits =
        static_cast<uint32_t>(BufferUsage::Storage) |
        static_cast<uint32_t>(BufferUsage::AccelerationStructureBuildInput) |
        static_cast<uint32_t>(BufferUsage::ShaderDeviceAddress);

    // Tick 0: software lane creates a Storage-only entry with no BLAS.
    h.SceneAS->BeginFrame();
    spy->ClearTickRecords();
    h.Frame->BeginFrame(0u);
    const DDGISkinnedGeometry::TickResult swTick =
        h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/false);
    EXPECT_TRUE(spy->Creates().empty());
    EXPECT_TRUE(swTick.Builds.empty());
    DDGISkinnedGeometry::PosedBuffer swPosed{};
    ASSERT_TRUE(h.Skinned->TryGetPosedBuffer(920u, h.SkinnedMeshIndex, 3u, swPosed));
    const BufferCreateRecord* swRec = tracker.FindBufferCreate(swPosed.Buffer);
    ASSERT_NE(swRec, nullptr);
    EXPECT_EQ(swRec->Usage, kStorageBit);
    h.Frame->Execute();
    device->WaitForIdle();

    // Tick 1: switch to hardware lane through RetireAll() (as ClaimHardwareLane does);
    // entry recreates with AS/BDA usage and a fresh AllowUpdate BLAS.
    h.Skinned->RetireAll();
    EXPECT_FALSE(h.Skinned->HasLiveEntries());
    h.SceneAS->BeginFrame();
    spy->ClearTickRecords();
    h.Frame->BeginFrame(1u);
    const DDGISkinnedGeometry::TickResult hwUpgradeTick =
        h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);
    ASSERT_EQ(spy->Creates().size(), 1u);
    EXPECT_EQ(spy->Creates()[0].Flags, BlasBuildFlags::AllowUpdate);
    ASSERT_EQ(spy->Reserves().size(), 1u);
    EXPECT_EQ(spy->Reserves()[0].Mode, BlasBuildMode::Build);
    ASSERT_EQ(hwUpgradeTick.Builds.size(), 1u);
    EXPECT_TRUE(hwUpgradeTick.TlasRows.empty());

    DDGISkinnedGeometry::PosedBuffer hwPosed{};
    ASSERT_TRUE(h.Skinned->TryGetPosedBuffer(920u, h.SkinnedMeshIndex, 3u, hwPosed));
    EXPECT_NE(hwPosed.Buffer, swPosed.Buffer);
    const BufferCreateRecord* hwRec = tracker.FindBufferCreate(hwPosed.Buffer);
    ASSERT_NE(hwRec, nullptr);
    EXPECT_EQ(hwRec->Usage, kHwBits);

    AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), hwUpgradeTick);
    h.Frame->Execute();
    device->WaitForIdle();

    // Tick 2: confirmed HW entry publishes TlasRows and switches to Refit.
    h.SceneAS->BeginFrame();
    spy->ClearTickRecords();
    h.Frame->BeginFrame(2u);
    const DDGISkinnedGeometry::TickResult hwReadyTick =
        h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);
    EXPECT_TRUE(spy->Creates().empty());
    ASSERT_EQ(spy->Reserves().size(), 1u);
    EXPECT_EQ(spy->Reserves()[0].Mode, BlasBuildMode::Refit);
    ASSERT_EQ(hwReadyTick.TlasRows.size(), 1u);
    AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), hwReadyTick);
    h.Frame->Execute();
    device->WaitForIdle();

    // Tick 3: switch back to software lane through RetireAll() (as ReleaseHardwareLane does);
    // entry retires the HW BLAS and recreates a Storage-only buffer.
    h.Skinned->RetireAll();
    EXPECT_FALSE(h.Skinned->HasLiveEntries());
    h.SceneAS->BeginFrame();
    spy->ClearTickRecords();
    h.Frame->BeginFrame(3u);
    const DDGISkinnedGeometry::TickResult swDowngradeTick =
        h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/false);
    EXPECT_TRUE(spy->Creates().empty());
    EXPECT_TRUE(swDowngradeTick.Builds.empty());
    EXPECT_TRUE(swDowngradeTick.TlasRows.empty());
    DDGISkinnedGeometry::PosedBuffer swPosed2{};
    ASSERT_TRUE(h.Skinned->TryGetPosedBuffer(920u, h.SkinnedMeshIndex, 3u, swPosed2));
    EXPECT_NE(swPosed2.Buffer, hwPosed.Buffer);
    const BufferCreateRecord* swRec2 = tracker.FindBufferCreate(swPosed2.Buffer);
    ASSERT_NE(swRec2, nullptr);
    EXPECT_EQ(swRec2->Usage, kStorageBit);
    h.Frame->Execute();
    device->WaitForIdle();

    // Tick 4: returning to HW lane through RetireAll() must rebuild BLAS before publishing TlasRows.
    h.Skinned->RetireAll();
    EXPECT_FALSE(h.Skinned->HasLiveEntries());
    h.SceneAS->BeginFrame();
    spy->ClearTickRecords();
    h.Frame->BeginFrame(4u);
    const DDGISkinnedGeometry::TickResult hwReupgradeTick =
        h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);
    ASSERT_EQ(spy->Creates().size(), 1u);
    ASSERT_EQ(spy->Reserves().size(), 1u);
    EXPECT_EQ(spy->Reserves()[0].Mode, BlasBuildMode::Build);
    EXPECT_TRUE(hwReupgradeTick.TlasRows.empty())
        << "returning from SW lane must rebuild BLAS before publishing TlasRows";
    AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), hwReupgradeTick);
    h.Frame->Execute();
    device->WaitForIdle();

    if (device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(device->GetValidationStats().Enabled);
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    }
}

TEST(DDGISkinnedGeometryRefitTests, RowMapAndGeomRowsUploadsAlignToStorageBufferOffsetAlignment)
{
    DDGISkinnedRefitHarness h{};
    if (!h.Initialize("Test.SkinnedUploadAlignment", 256u * 1024u))
    {
        if (!h.SkipReason.empty())
        {
            GTEST_SKIP() << h.SkipReason;
        }
        FAIL() << "DDGISkinnedRefitHarness initialization failed";
    }
    ASSERT_TRUE(h.Channel.IsValid());

    IDevice* device = h.Bundle.Device.get();
    const std::vector<GPUInstance> instances{MakeSkinnedInstance(h.SkinnedMeshIndex, 930u)};

    // Tick 0: build and confirm the entry so Tick 1 publishes RowMap and GeomRows uploads.
    h.SceneAS->BeginFrame();
    h.Frame->BeginFrame(0u);
    const DDGISkinnedGeometry::TickResult tick0 =
        h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);
    ASSERT_EQ(tick0.Builds.size(), 1u);
    AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), tick0);
    h.Frame->Execute();
    device->WaitForIdle();

    // Tick 1: pre-bump the upload ring by 4 bytes so the ring cursor starts unaligned.
    h.SceneAS->BeginFrame();
    h.Frame->BeginFrame(1u);
    const RG::RGUploadRing::Alloc preBump = h.Frame->AllocUpload(4u, 4u);
    ASSERT_TRUE(preBump.Valid());
    ASSERT_EQ(preBump.Offset, 0u);
    ASSERT_EQ(h.Ring->BytesUsedThisFrame(), 4u);

    const DDGISkinnedGeometry::TickResult tick1 =
        h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);
    ASSERT_EQ(tick1.TlasRows.size(), 1u);
    ASSERT_TRUE(tick1.RowMapBuffer.IsValid());
    ASSERT_TRUE(tick1.GeomRowsBuffer.IsValid());

    const uint64_t deviceLimit =
        static_cast<uint64_t>(device->GetCapabilities().minStorageBufferOffsetAlignment);
    const uint64_t minAlign = std::max<uint64_t>(
        256u, deviceLimit > 1u ? std::bit_ceil(deviceLimit) : 1u);
    EXPECT_EQ(tick1.RowMapOffset % minAlign, 0u)
        << "RowMapOffset " << tick1.RowMapOffset << " must meet upload alignment " << minAlign;
    EXPECT_EQ(tick1.GeomRowsOffset % minAlign, 0u)
        << "GeomRowsOffset " << tick1.GeomRowsOffset << " must meet upload alignment " << minAlign;
    EXPECT_GE(tick1.RowMapOffset, minAlign);
    EXPECT_GE(tick1.GeomRowsOffset, tick1.RowMapOffset + minAlign);

    uint32_t mappedRow = 0xFFFFFFFFu;
    {
        const auto* mapBase = static_cast<const uint8_t*>(device->MapBuffer(tick1.RowMapBuffer));
        const ScopedUnmap unmap{device, tick1.RowMapBuffer, mapBase};
        ASSERT_NE(mapBase, nullptr);
        std::memcpy(&mappedRow, mapBase + tick1.RowMapOffset, sizeof(mappedRow));
    }
    EXPECT_EQ(mappedRow, 0u);
    DDGISkinnedGeometry::SkinnedGeomRowGPU geomRow{};
    {
        const auto* rowsBase = static_cast<const uint8_t*>(device->MapBuffer(tick1.GeomRowsBuffer));
        const ScopedUnmap unmap{device, tick1.GeomRowsBuffer, rowsBase};
        ASSERT_NE(rowsBase, nullptr);
        std::memcpy(&geomRow, rowsBase + tick1.GeomRowsOffset, sizeof(geomRow));
    }
    EXPECT_NE(geomRow.VertexAddress, 0u);
    EXPECT_NE(geomRow.IndexAddress, 0u);

    AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), tick1);
    h.Frame->Execute();
    device->WaitForIdle();

    if (device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(device->GetValidationStats().Enabled);
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    }
}

TEST(DDGISkinnedGeometryRefitTests, SteadyStateSoftwareLaneTickPerformsZeroHeapAllocations)
{
    DDGISkinnedRefitHarness h{};
    if (!h.Initialize(nullptr, 256u * 1024u))
    {
        if (!h.SkipReason.empty())
        {
            GTEST_SKIP() << h.SkipReason;
        }
        FAIL() << "DDGISkinnedRefitHarness initialization failed";
    }

    IDevice* device = h.Bundle.Device.get();
    constexpr uint32_t kInstanceCount = 4u;
    std::vector<GPUInstance> instances;
    instances.reserve(kInstanceCount);
    for (uint32_t i = 0u; i < kInstanceCount; ++i)
    {
        instances.push_back(MakeSkinnedInstance(h.SkinnedMeshIndex, 940u + i));
    }

    // Warm up two full frames so both upload-ring slots, RGFrame arena, entries, and
    // per-tick scratch containers reach steady-state capacity.
    for (uint64_t frameIndex = 0u; frameIndex < 2u; ++frameIndex)
    {
        h.Frame->BeginFrame(frameIndex);
        const DDGISkinnedGeometry::TickResult warmTick =
            h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/false);
        EXPECT_TRUE(warmTick.Builds.empty());
        EXPECT_TRUE(warmTick.TlasRows.empty());
        h.Frame->Execute();
        device->WaitForIdle();
    }

    for (uint64_t frameIndex = 2u; frameIndex < 4u; ++frameIndex)
    {
        h.Frame->BeginFrame(frameIndex);
        uint64_t tickAllocs = 0u;
        {
            const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
            const DDGISkinnedGeometry::TickResult tick =
                h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/false);
            tickAllocs = scope.Count();
            EXPECT_TRUE(tick.Builds.empty());
            EXPECT_TRUE(tick.TlasRows.empty());
            EXPECT_EQ(tick.ConfirmToken, nullptr);
        }
        EXPECT_EQ(tickAllocs, 0u)
            << "warm steady-state software-lane Tick must perform zero heap allocations on frame "
            << frameIndex;

        for (uint32_t i = 0u; i < kInstanceCount; ++i)
        {
            DDGISkinnedGeometry::PosedBuffer posed{};
            EXPECT_TRUE(h.Skinned->TryGetPosedBuffer(940u + i, h.SkinnedMeshIndex, 3u, posed));
        }
        h.Frame->Execute();
        device->WaitForIdle();
    }

    if (device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(device->GetValidationStats().Enabled);
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    }
}

TEST(DDGISkinnedGeometryRefitTests,
     SteadyStateHardwareLaneTickReusesConfirmTokenAndAvoidsInternalAllocations)
{
    DDGISkinnedRefitHarness h{};
    if (!h.Initialize("Test.SkinnedHwAllocs", 1024u * 1024u))
    {
        if (!h.SkipReason.empty())
        {
            GTEST_SKIP() << h.SkipReason;
        }
        FAIL() << "DDGISkinnedRefitHarness initialization failed";
    }
    ASSERT_TRUE(h.Channel.IsValid());

    IDevice* device = h.Bundle.Device.get();
    SpyAccelerationStructureBackend* spy = h.Bundle.Spy;

    constexpr uint32_t kInstanceCount = DDGISkinnedGeometry::kMaxHardwareRefitsPerTick + 4u;
    std::vector<GPUInstance> instances;
    instances.reserve(kInstanceCount);
    for (uint32_t i = 0u; i < kInstanceCount; ++i)
    {
        instances.push_back(MakeSkinnedInstance(h.SkinnedMeshIndex, 960u + i));
    }

    // Warm up cold spawn (frame 0) plus two steady refit frames (frames 1 and 2) so both
    // upload-ring slots, the RGFrame arena, spy buffers, and the ConfirmToken pool stabilize.
    const std::atomic<bool>* pooledTokenAddress = nullptr;
    for (uint64_t frameIndex = 0u; frameIndex < 3u; ++frameIndex)
    {
        h.SceneAS->BeginFrame();
        spy->ClearTickRecords();
        h.Frame->BeginFrame(frameIndex);
        {
            const DDGISkinnedGeometry::TickResult warmTick =
                h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);
            ASSERT_NE(warmTick.ConfirmToken, nullptr);
            pooledTokenAddress = warmTick.ConfirmToken.get();
            AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), warmTick);
        }
        h.Frame->Execute();
        device->WaitForIdle();
    }
    ASSERT_NE(pooledTokenAddress, nullptr);

    // Steady-state HW ticks must recycle the pooled ConfirmToken and perform zero heap
    // allocations: Builds live in the RGFrame arena, TlasRows view the reusable member buffer,
    // and ConfirmToken / SkinDispatch / scratch are reused.
    for (uint64_t frameIndex = 3u; frameIndex < 5u; ++frameIndex)
    {
        h.SceneAS->BeginFrame();
        spy->ClearTickRecords();
        h.Frame->BeginFrame(frameIndex);
        uint64_t tickAllocs = 0u;
        {
            const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
            const DDGISkinnedGeometry::TickResult tick =
                h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);
            tickAllocs = scope.Count();
            ASSERT_EQ(tick.Builds.size(), DDGISkinnedGeometry::kMaxHardwareRefitsPerTick);
            ASSERT_EQ(tick.TlasRows.size(), kInstanceCount);
            ASSERT_NE(tick.ConfirmToken, nullptr);
            EXPECT_FALSE(tick.ConfirmToken->load(std::memory_order_acquire));
            EXPECT_EQ(tick.ConfirmToken.get(), pooledTokenAddress)
                << "steady-state hardware-lane Tick must recycle its pooled ConfirmToken";
            AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), tick);
        }
        EXPECT_EQ(tickAllocs, 0u)
            << "steady-state hardware-lane Tick must perform zero heap allocations (got "
            << tickAllocs << " allocations on frame " << frameIndex << ")";
        h.Frame->Execute();
        device->WaitForIdle();
    }

    // Holding an external ConfirmToken reference across the next tick must not clobber it:
    // the pool must hand out a distinct token when the pooled token has use_count() > 1.
    std::shared_ptr<std::atomic<bool>> heldToken;
    h.SceneAS->BeginFrame();
    spy->ClearTickRecords();
    h.Frame->BeginFrame(5u);
    {
        const DDGISkinnedGeometry::TickResult tick5 =
            h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);
        ASSERT_NE(tick5.ConfirmToken, nullptr);
        heldToken = tick5.ConfirmToken;
        AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), tick5);
    }
    h.Frame->Execute();
    device->WaitForIdle();
    ASSERT_TRUE(heldToken->load(std::memory_order_acquire));

    h.SceneAS->BeginFrame();
    spy->ClearTickRecords();
    h.Frame->BeginFrame(6u);
    {
        const DDGISkinnedGeometry::TickResult tick6 =
            h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/true);
        ASSERT_NE(tick6.ConfirmToken, nullptr);
        EXPECT_NE(tick6.ConfirmToken.get(), heldToken.get())
            << "in-use ConfirmToken must not be recycled while an external owner still holds it";
        EXPECT_TRUE(heldToken->load(std::memory_order_acquire))
            << "next Tick must not reset a ConfirmToken that is still held externally";
        EXPECT_FALSE(tick6.ConfirmToken->load(std::memory_order_acquire));
        AddSkinnedAsBuildPass(*h.Frame, h.SceneAS->GetBackend(), tick6);
    }
    h.Frame->Execute();
    device->WaitForIdle();
    heldToken.reset();

    if (device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(device->GetValidationStats().Enabled);
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    }
}

// A skinned mesh whose level 1 owns its vertices: the ray-tracing pose skins the vertices of LOD0 only, because it
// draws the indices of LOD0. The posed buffer has LOD0's vertex count, not the count of the whole vertex block.
TEST(DDGISkinnedGeometryRefitTests, SoftwareLanePosesTheVerticesOfLevelZeroOnly)
{
    DDGISkinnedRefitHarness h{};
    if (!h.Initialize(nullptr, 256u * 1024u))
    {
        if (!h.SkipReason.empty())
        {
            GTEST_SKIP() << h.SkipReason;
        }
        FAIL() << "DDGISkinnedRefitHarness initialization failed";
    }
    IDevice* device = h.Bundle.Device.get();

    // LOD0 has 3 vertices; level 1 has 4 vertices of its own, each with its own joints and weights.
    Mesh chain = MakeSkinnedTriangleMesh();
    chain.Name = "DDGISkinnedTwoLevelChain";
    Vector<Vertex> levelVertices = chain.Vertices;
    levelVertices.push_back(chain.Vertices[2]);
    levelVertices.back().Position[0] = 0.5f;
    MeshLevelStreams levelStreams;
    for (size_t vertex = 0; vertex < levelVertices.size(); ++vertex)
    {
        levelStreams.Joints0.insert(levelStreams.Joints0.end(), {0u, 0u, 0u, 0u});
        levelStreams.Weights0.insert(levelStreams.Weights0.end(), {1.0f, 0.0f, 0.0f, 0.0f});
    }
    chain.ExtraLODVertices.push_back(std::move(levelVertices));
    chain.ExtraLODs.push_back({0u, 1u, 2u, 1u, 3u, 2u});
    chain.ExtraLODStreams.push_back(std::move(levelStreams));
    chain.ExtraLODErrors = {0.0f};
    chain.ExtraLODSloppy = {uint8_t{1}};
    chain.AuthoredLODs = true;
    // Wire GPUScene briefly so the chain receives a gpuMeshIndex of its own: the harness mesh has ~0u.
    h.MeshRegistry.SetGPUScene(h.Scene.get());
    const MeshGPUHandle chainHandle = h.MeshRegistry.RegisterSubmesh({GUID::Generate(), 0}, chain, /*retainCpuMesh=*/true);
    h.MeshRegistry.SetGPUScene(nullptr);
    const MeshGPUEntry* entry = h.MeshRegistry.Find(chainHandle);
    ASSERT_NE(entry, nullptr);
    ASSERT_NE(entry->gpuMeshIndex, h.SkinnedMeshIndex);
    // The level is uploaded with its own vertices: the core block holds both levels.
    ASSERT_EQ(entry->lodCount, 2u);
    ASSERT_EQ(entry->lodVertexOffset[1], 3u);
    const uint32_t coreStride = h.MeshRegistry.GetEntryCoreStrideBytes(*entry);
    ASSERT_GT(coreStride, 0u);
    ASSERT_EQ(entry->coreSubAlloc.Size / coreStride, 7u);

    const std::vector<GPUInstance> instances{MakeSkinnedInstance(entry->gpuMeshIndex, 960u)};
    h.Frame->BeginFrame(0u);
    h.Skinned->Tick(*h.Frame, instances, h.PaletteBuffer, h.PaletteBytes, /*hardwareLane=*/false);
    DDGISkinnedGeometry::PosedBuffer posed{};
    EXPECT_TRUE(h.Skinned->TryGetPosedBuffer(960u, entry->gpuMeshIndex, 3u, posed))
        << "the pose must hold the 3 vertices of LOD0";
    EXPECT_FALSE(h.Skinned->TryGetPosedBuffer(960u, entry->gpuMeshIndex, 7u, posed))
        << "the pose must not skin the vertices of level 1";
    h.Frame->Execute();
    device->WaitForIdle();

    if (device->GetAPI() == GraphicsAPI::Vulkan)
    {
        ASSERT_TRUE(device->GetValidationStats().Enabled);
        EXPECT_EQ(device->GetValidationStats().ErrorCount, 0u);
    }
}
