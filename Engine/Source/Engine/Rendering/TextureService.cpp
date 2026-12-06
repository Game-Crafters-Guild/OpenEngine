// TextureService implementation. Extracted from RenderServices — see
// TextureService.h for the service contract.

#include "Engine/Rendering/TextureService.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "CpuTextureSources.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/PostProcessSettings.h"
#include "Core/CpuProfiler.h"
#include "Engine/Rendering/IRenderFeature.h"

#include "Core/DebugMetrics.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialBinder.h"
#include "Engine/Rendering/MaterialCompiler.h"
#include "Engine/Rendering/ShaderGraphMaterial.h"
#include "Mathematics/Interpolation.h"
#include "Rendering/Geometry/VertexLayoutBuilder.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/MaterialParamsLayout.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Assets/AssetManager.h"
#include "Assets/BinaryAsset.h"
#include "Assets/CubeLutColorSettings.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAsset.h"
#include "Assets/TextureAlphaDecodeProbe.h"
#include "Assets/TextureAlphaProbe.h"
#include "Assets/TextureAsset.h"

#include "Assets/TextureCook.h"
#include "Assets/TextureCookActivity.h"
#include "Image/Decode.h"
#include "Types/PathUtils.h"
#include "Engine/Rendering/TextureMipUpload.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Engine/Rendering/RetargetRenderFeature.h"
#include "Engine/Rendering/Pipeline/Nodes/ShadowMapNode.h"
#include "Engine/Rendering/Pipeline/Nodes/IBLGenNode.h"
#include "Engine/Rendering/Pipeline/Nodes/ComputeShaderNode.h"
#include "Engine/Rendering/Pipeline/Nodes/DepthPrepassNode.h"
#include "Engine/Rendering/Pipeline/Nodes/DepthResolveNode.h"
#include "Engine/Rendering/Pipeline/Nodes/AONode.h"
#include "Engine/Rendering/Pipeline/Nodes/AutoExposureNode.h"
#include "Engine/Rendering/Pipeline/Nodes/LightUploadNode.h"
#include "Engine/Rendering/Pipeline/Nodes/ViewParamsUploadNode.h"
#include "Engine/Rendering/Pipeline/Nodes/HeightFogParamsUploadNode.h"
#include "Engine/Rendering/Pipeline/Nodes/FullscreenShaderNode.h"
#include "Engine/Rendering/Pipeline/Nodes/SkyRenderNode.h"
#include "Engine/Rendering/Pipeline/Nodes/LensFlareRenderNode.h"
#include "Engine/Rendering/Pipeline/Nodes/VolumetricFogNode.h"
#include "Engine/Rendering/Pipeline/Nodes/TransmissivePassNode.h"
#include "Engine/Rendering/Pipeline/Nodes/WorldRenderNode.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Logger/Logger.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/BindlessResourceManager.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/DeviceFormatting.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Camera/CameraDerivation.h"
#include "Rendering/Core/CullingStrategy.h"
#include "Rendering/Core/FrustumCullingStrategy.h"
#include "Rendering/Core/GPUCulling.h"
#include "Rendering/Core/GPUDrawStreamBuilder.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Rendering/Materials/Shader/ShaderReflection.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Passes/SRGBEncodePass.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Rendering/Utils/BufferHelpers.h"
#include "Rendering/Utils/TextureUploadHelpers.h"
#include "Rendering/Utils/CubeLut/CubeLutColorDomain.h"
#include "Rendering/Utils/CubeLut/CubeLutFileParser.h"
#include "Rendering/Utils/CubeLut/CubeLutGpuUpload.h"
#include "Rendering/Core/NamedPushConstantWriter.h"
#include "Types/StringId.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Common/Frustum.h"
#include "Rendering/Common/MatrixUtils.h"

#include "Rendering/Core/ThreadingUtils.h"

#include <algorithm>
#include <array>
#include "FileSystem/SharedFileRead.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cassert>
#include <cstring>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <vector>
#include "RenderServicesDetail.h"

namespace GameEngine
{
namespace Engine::Renderer
{
using namespace ::GameEngine::Rendering;

// True when the device can take new GPU uploads. While Hung, a new submit can block the render thread
// in the driver, and then the device never polls its fence to recover or to escalate to device-lost.
static bool DeviceTakesNewUploads(const Rendering::IDevice& device)
{
    return device.GetDeviceHealth() == Rendering::DeviceHealth::Healthy;
}

TextureService::TextureService() : m_CpuTextureSources(std::make_unique<CpuTextureSources>()) {}

TextureService::~TextureService()
{
    // Backstop for a host that skipped Shutdown: a running job must not outlive the members.
    DrainUploadJobs();
}

CpuTextureSource TextureService::CreateCpuTextureSource(const CpuTextureSourceDesc& desc)
{
    return m_CpuTextureSources->Create(desc);
}

void TextureService::ObserveCpuTextureWorld(CpuTextureScope scope)
{
    m_CpuTextureSources->ObserveWorld(scope);
}

void TextureService::FlushCpuTextureUploads()
{
    if (!m_Device || !DeviceTakesNewUploads(*m_Device))
        return;
    assert(std::this_thread::get_id() == m_RenderThreadId &&
           "CPU texture drain reached from a non-render thread");
    m_CpuTextureSources->Flush(*m_Device);
}

CpuTextureBinding TextureService::GetCpuTextureForView(uint64_t worldId, StringId name) const
{
    if (!m_Device)
        return {};
    const auto health = m_Device->GetDeviceHealth();
    if (health != Rendering::DeviceHealth::Healthy && health != Rendering::DeviceHealth::Hung)
        return {};
    return m_CpuTextureSources->Lookup(worldId, name);
}

TextureService::MaterialIndexingMode
TextureService::SelectMaterialIndexingMode(const Rendering::RenderingDeviceCapabilities& caps)
{
    return caps.supportsBindlessResources ? MaterialIndexingMode::Bindless
                                          : MaterialIndexingMode::Classic;
}

bool TextureService::Initialize(IDevice* device, MaterialRegistry& materials,
                                const Rendering::RendererProfile& profile)
{
    m_Device = device;
    m_Materials = &materials;
    m_Profile = profile;
    m_RenderThreadId = std::this_thread::get_id();
    if (!m_Device)
        return false;
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        m_UploadJobsStopped = false;
    }

    m_CpuTextureSources->Open();

    // Material indexing mode is selected from device capabilities: Bindless
    // reaches textures through one global unbounded array indexed per-instance,
    // Classic through a per-material bind group (MaterialBindingCache) whose
    // layout the compat shader profile declares. Material params ride the
    // shared SSBO in both modes.
    const auto caps = m_Device->GetCapabilities();
    m_IndexingMode = SelectMaterialIndexingMode(caps);
    // Classic is a supported path, not a failure, but it is a different renderer from the
    // one a full-profile device runs — and nothing else in the boot log names it. Say which
    // mode this device took and what put it there, so a materials question asked about a
    // machine can be answered without reproducing on it.
    if (m_IndexingMode == MaterialIndexingMode::Classic)
        Logger::Log::Warning(
            "TextureService: this device reports no bindless descriptor indexing — materials "
            "bind through classic per-material descriptor sets instead of the global bindless "
            "texture array.");

    // Publish the device's block-compression support to the asset layer:
    // KTX2/BasisU decode (worker threads) picks its libktx transcode target
    // from this — BC7 when supported, RGBA32 otherwise (unchanged pipeline).
    TextureAsset::SetGpuTranscodeTarget(caps.supportsTextureCompressionBC
                                            ? TextureGpuTranscodeTarget::BC7
                                            : TextureGpuTranscodeTarget::RGBA32);

    return CreateDeviceScopedResources();
}

// Creates (or, after a device-lost rebuild, recreates) every device-scoped GPU
// resource this service owns: the material indexing state for the active mode
// (Bindless: manager + descriptor set + default indices pushed into the
// MaterialRegistry; Classic: the per-material bind-group cache), the shared
// sampler cache, and the default fallback textures + identity LUTs — which both
// modes need. Split out of Initialize so ReprovisionAfterDeviceRebuild can
// re-run exactly this on the rebuilt device without disturbing the retained
// CPU-side ref graph. Assumes m_Device and m_Materials are set.
bool TextureService::CreateDeviceScopedResources()
{
    Rendering::IDevice* const dev = m_Device;

    if (m_IndexingMode == MaterialIndexingMode::Bindless)
        CreateBindlessResources();

    CreateDefaultTexturesAndLuts(dev);

    if (m_IndexingMode == MaterialIndexingMode::Bindless)
        PublishBindlessDefaults();
    else
        InitializeMaterialBindingCache();

    return true;
}

// Bindless-only provisioning: the descriptor-indexing manager and the single
// global texture/sampler set every material samples through on the full profile.
void TextureService::CreateBindlessResources()
{
    const auto caps = m_Device->GetCapabilities();

    m_Bindless = std::make_unique<Rendering::BindlessResourceManager>(m_Device);
    {
        const uint32_t maxTextures = caps.maxBindlessTextures;
        // Update the file-local bindless texture limit so pipeline layouts and
        // descriptor set layouts all use the device capability-clamped value.
        kMaxBindlessTextures = maxTextures;
        // Publish LAST: the manager is fully constructed above, so a reader that
        // observes enabled=true here (during a reprovision re-enable) finds a valid
        // m_Bindless. release/acquire is unnecessary — relaxed suffices because the
        // only cross-thread reader re-checks under m_BindlessMutex before use.
        m_BindlessEnabled.store(m_Bindless->Initialize(maxTextures, 4096),
                                std::memory_order_relaxed);
    }

    // Create the global bindless texture descriptor set (persistent, not per-frame).
    // On the DB path, transient=false routes through VulkanDescriptorBufferPool::
    // AllocatePersistent so the set's backing memory is never rewound by
    // BeginFrameReset. On the pool path, the persistent pool set keeps its
    // UpdateAfterBind flag so cross-frame writes stay legal — the Vulkan backend
    // strips UAB from the layout creation when it's routing through DB, so both
    // paths coexist cleanly.
    if (m_BindlessEnabled.load(std::memory_order_relaxed))
    {
        auto bindlessLayout = GetBindlessTextureSetLayout(std::max<uint32_t>(1u, caps.maxBindlessTextures));

        Rendering::DescriptorSetDesc bindlessDesc{};
        bindlessDesc.layout = bindlessLayout;
        bindlessDesc.debugName = "BindlessTextureSet";
        bindlessDesc.transient = false;
        bindlessDesc.poolFlags = Rendering::DescriptorPoolFlags::UpdateAfterBind;
        m_BindlessTextureSet = m_Device->CreateDescriptorSet(bindlessDesc);

        // Populate binding 1 (the shared sampler array) once — one entry per
        // SamplerPreset, selected per texture-slot via the material's packed
        // SamplerIndices. This binding is NOT update-after-bind, so it must be
        // fully written here, before the set is ever bound during recording.
        if (m_BindlessTextureSet.IsValid())
        {
            for (uint32_t i = 0; i < static_cast<uint32_t>(Rendering::SamplerPreset::kCount); ++i)
            {
                auto sampler = GetSampler(static_cast<Rendering::SamplerPreset>(i));
                if (sampler.IsValid())
                    m_Device->UpdateSamplerBinding(m_BindlessTextureSet, 1, sampler, i);
            }
        }
    }
}

// A 1x1 RGBA8 cube, every face opaque black, in ShaderResource. Its default view is a cube
// (CubeCompatible, six layers), the shape a textureCube slot declares.
static Rendering::TextureHandle CreateBlackCube1x1(Rendering::IDevice* dev)
{
    constexpr uint32_t kFaceCount = 6;
    Rendering::TextureDesc td{};
    td.width = 1;
    td.height = 1;
    td.mipLevels = 1;
    td.arrayLayers = kFaceCount;
    td.format = static_cast<uint32_t>(Rendering::TextureFormat::RGBA8_UNORM);
    td.usage = static_cast<uint32_t>(Rendering::TextureUsage::ShaderResource) |
               static_cast<uint32_t>(Rendering::TextureUsage::TransferDst);
    td.flags = Rendering::TextureCreateFlags::CubeCompatible;
    td.persistent = true;
    td.debugName = "DefaultBlackCube1x1";
    const Rendering::TextureHandle cube = dev->CreateTexture(td);
    if (!cube.IsValid())
    {
        Logger::Log::Error("TextureService: the DefaultBlackCube1x1 slot default could not be created");
        return cube;
    }

    // One staging row serves all six faces; its pitch is padded to the device's copy alignment
    // (256 on WebGPU), and the padding is never read.
    const size_t rowPitch =
        std::max<size_t>(4u, dev->GetCapabilities().textureCopyRowPitchAlignment);
    std::vector<uint8_t> row(rowPitch, 0u);
    row[3] = 0xFFu; // opaque black
    const Rendering::BufferHandle staging = dev->CreateUploadBuffer(rowPitch, "DefaultBlackCubeStaging");
    auto cl = dev->CreateCommandList(Rendering::IDevice::QueueType::Graphics);
    if (!staging.IsValid() || !cl)
    {
        Logger::Log::Error("TextureService: the DefaultBlackCube1x1 slot default could not be seeded");
        if (staging.IsValid())
            dev->DestroyBuffer(staging);
        dev->DestroyTexture(cube);
        return {};
    }
    dev->UpdateBuffer(staging, 0, rowPitch, row.data());
    cl->Begin();
    cl->Barrier(Rendering::ResourceBarrier::CreateTextureBarrier(
        cube, Rendering::ResourceState::Undefined, Rendering::ResourceState::CopyDest, 0, 1, 0, kFaceCount));
    for (uint32_t face = 0; face < kFaceCount; ++face)
        cl->CopyBufferToTextureSubresource(staging, cube, 0, face, 1, 1, 0, rowPitch);
    cl->Barrier(Rendering::ResourceBarrier::CreateTextureBarrier(
        cube, Rendering::ResourceState::CopyDest, Rendering::ResourceState::ShaderResource, 0, 1, 0, kFaceCount));
    cl->End();
    dev->ExecuteCommandLists(std::vector<Rendering::CommandList*>{cl.get()});
    dev->DestroyBuffer(staging);
    return cube;
}

// Default fallback textures and identity LUTs.
// Both indexing modes need these: Bindless registers them for stable indices,
// Classic writes them into every unassigned bind-group slot.
void TextureService::CreateDefaultTexturesAndLuts(Rendering::IDevice* dev)
{
    {
        auto createDefaultTexture = [&](const char* name, uint32_t width, uint32_t height,
                                        Rendering::TextureCreateFlags flags = {}) -> Rendering::TextureHandle
        {
            Rendering::TextureDesc td{};
            td.width = width;
            td.height = height;
            td.mipLevels = 1;
            td.arrayLayers = 1;
            td.format = static_cast<uint32_t>(Rendering::TextureFormat::RGBA8_UNORM);
            td.usage = static_cast<uint32_t>(Rendering::TextureUsage::ShaderResource)
                     | static_cast<uint32_t>(Rendering::TextureUsage::TransferDst);
            td.flags = flags;
            td.persistent = true;
            td.debugName = name;
            return dev->CreateTexture(td);
        };

        m_DefaultWhiteTexture = createDefaultTexture("DefaultWhite1x1", 1, 1);
        m_DefaultBlackTexture = createDefaultTexture("DefaultBlack1x1", 1, 1);
        m_DefaultFlatNormalTexture = createDefaultTexture("DefaultFlatNormal1x1", 1, 1);
        m_DefaultLensFlareTexture = createDefaultTexture("DefaultLensFlare64", 64, 64);
        // ForceArrayView: the one layer is sampled through a 2D-array view.
        m_DefaultWhiteArrayTexture =
            createDefaultTexture("DefaultWhite1x1Array", 1, 1, Rendering::TextureCreateFlags::ForceArrayView);
        m_DefaultBlackCubeTexture = CreateBlackCube1x1(dev);

        // Batch-upload the default textures on the graphics queue: queue order makes them
        // visible to every later frame submit, which cannot wait on a transfer-queue token.
        uint32_t whitePixel = 0xFFFFFFFFu;
        uint32_t blackPixel = 0xFF000000u;
        uint32_t normalPixel = 0xFFFF8080u;
        std::vector<uint32_t> lensFlarePixels(64u * 64u);
        for (uint32_t y = 0; y < 64u; ++y)
        {
            for (uint32_t x = 0; x < 64u; ++x)
            {
                const float nx = (static_cast<float>(x) + 0.5f) / 64.0f * 2.0f - 1.0f;
                const float ny = (static_cast<float>(y) + 0.5f) / 64.0f * 2.0f - 1.0f;
                const float r = std::sqrt(nx * nx + ny * ny);
                const float core = Math::Clamp01(1.0f - r * 2.9f);
                const float halo = Math::Clamp01(1.0f - r);
                const float alpha = Math::Clamp01(core * core + halo * halo * halo * 0.45f);
                const uint32_t a = static_cast<uint32_t>(alpha * 255.0f + 0.5f);
                lensFlarePixels[y * 64u + x] =
                    (a << 24u) | (255u << 16u) | (255u << 8u) | 255u;
            }
        }
        Rendering::TextureUploadEntry defaultUploads[] = {
            {m_DefaultWhiteTexture, &whitePixel, 1, 1, 1, 4, 0},
            {m_DefaultBlackTexture, &blackPixel, 1, 1, 1, 4, 0},
            {m_DefaultFlatNormalTexture, &normalPixel, 1, 1, 1, 4, 0},
            {m_DefaultLensFlareTexture, lensFlarePixels.data(), 64, 64, 1, 64u * 4u, 0},
            {m_DefaultWhiteArrayTexture, &whitePixel, 1, 1, 1, 4, 0},
        };
        Rendering::UploadTexturesBatched(dev, defaultUploads, std::size(defaultUploads), "DefaultTexStaging");

        // Identity tables for always-valid LUT bindings.
        {
            const Rendering::CubeLutGpuTextures identity = Rendering::CreateIdentityCubeLutTextures(dev);
            m_IdentityLut3D = identity.Lut3D;
            m_IdentityLut1DStrip = identity.Lut1DStrip;
        }
    }
}

// Register the default textures in the bindless array so they have stable
// indices, and hand those indices to the registry as every material's
// cold-start slot values.
void TextureService::PublishBindlessDefaults()
{
    m_DefaultWhiteBindlessIndex = GetBindlessIndex(m_DefaultWhiteTexture);
    m_DefaultBlackBindlessIndex = GetBindlessIndex(m_DefaultBlackTexture);
    m_DefaultFlatNormalBindlessIndex = GetBindlessIndex(m_DefaultFlatNormalTexture);
    assert(m_DefaultWhiteBindlessIndex != 0u && m_DefaultBlackBindlessIndex != 0u
           && m_DefaultFlatNormalBindlessIndex != 0u
           && "Default bindless texture registration produced the sentinel "
              "index 0 — every Material::InitBindlessDefaults call will "
              "silently re-introduce the slot-0-aliasing bug.");
    m_Materials->SeedTextureSlotDefaults(
        m_DefaultWhiteBindlessIndex,
        m_DefaultFlatNormalBindlessIndex,
        m_DefaultBlackBindlessIndex);
}

// Classic mode: hand the bind-group cache the fallbacks it substitutes for
// unassigned slots.
void TextureService::InitializeMaterialBindingCache()
{
    // Registration still has to be seeded before any material exists, but the
    // index lane it seeds is unread on this profile — the bind group carries
    // the default textures instead.
    m_Materials->SeedTextureSlotDefaults(0u, 0u, 0u);

    MaterialBindingCache::SlotDefaults defaults{};
    defaults.White = m_DefaultWhiteTexture;
    defaults.Black = m_DefaultBlackTexture;
    defaults.FlatNormal = m_DefaultFlatNormalTexture;
    m_MaterialBindings.Initialize(m_Device, defaults,
                                  GetSampler(Rendering::SamplerPreset::LinearRepeat));
}

void TextureService::ReprovisionAfterDeviceRebuild()
{
    if (!m_Device || !m_Materials)
        return;

    m_CpuTextureSources->Reprovision();

    // Snapshot the retained material<->texture ref graph, then drop the stale
    // in-flight load state. The rebuild teardown already freed every VkImage /
    // view / sampler / descriptor set this service created, so the cached handles
    // are dead — forget them WITHOUT Destroy* below (a Destroy would double-free a
    // recycled slot). The ref graph is PRESERVED: it drives the re-upload replay.
    struct RefEntry
    {
        GUID Mat;
        StringId Slot;
        GUID Tex;
    };
    std::vector<RefEntry> refSnapshot;
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        for (const auto& [matGuid, slots] : m_MaterialTextureRefs)
            for (const auto& [slotName, texGuid] : slots)
                refSnapshot.push_back({matGuid, slotName, texGuid});

        // In-flight loads referenced the dead device's staging; withdraw them so
        // the replay re-kicks cleanly. Clear the ref maps here — BindMaterialTextureRef
        // repopulates them during replay (no double-tracking).
        WithdrawTextureLoadsLocked();
        m_PendingGpuUploads.clear();
        m_PendingTextureBinds.clear();
        m_PendingTextureReupload.clear();
        m_TextureLoadsKicked.clear();
        m_MaterialTextureRefs.clear();
        m_TextureToMaterialBindings.clear();
    }

    // Forget the stale GPU caches (dead handles — no Destroy*). These are not
    // bindless-mutex-protected (GetBindlessIndex never touches them); the GPU
    // texture cache carries its own lock, so clear them outside m_BindlessMutex.
    m_TextureGPUCache.Clear();
    m_CubeLutGpuCache.clear();
    m_CubeLutWarnedFailureGuids.clear();

    // Bindless teardown hardening (3a rider). Disable bindless FIRST so a concurrent
    // off-render-thread GetBindlessIndex (terrain streaming) bails at its lockless
    // gate rather than dereferencing the manager mid-reset. Then take m_BindlessMutex
    // across the whole teardown so a reader inside a mutex-guarded section (cache
    // lookup/insert, GetSampler) observes an all-or-nothing swap — never a
    // half-cleared cache next to a live manager. The lock CANNOT extend across
    // CreateBindlessAndDefaults below: that path (and the material re-bake + ref-graph
    // replay) call GetBindlessIndex, which re-acquires m_BindlessMutex — holding it
    // here would self-deadlock. See the precondition note after the replay.
    m_BindlessEnabled.store(false, std::memory_order_relaxed);
    {
        std::lock_guard lock(m_BindlessMutex);
        // F6: keyed on the handle .id, so a stale entry would COLLIDE with a
        // reissued id (serving the wrong texture) — a miss is not enough.
        m_BindlessTextureIndexCache.clear();
        m_DefaultWhiteTexture = {};
        m_DefaultBlackTexture = {};
        m_DefaultFlatNormalTexture = {};
        m_DefaultLensFlareTexture = {};
        m_DefaultWhiteArrayTexture = {};
        m_DefaultBlackCubeTexture = {};
        m_IdentityLut3D = {};
        m_IdentityLut1DStrip = {};
        m_DefaultWhiteBindlessIndex = 0u;
        m_DefaultBlackBindlessIndex = 0u;
        m_DefaultFlatNormalBindlessIndex = 0u;
        for (auto& s : m_SamplerCache)
            s = {};
        // Race losers still parked for retirement belong to the manager and the
        // device being torn down here — drop them rather than destroying handles
        // that no longer resolve.
        m_PendingGpuDiscards.clear();
        m_BindlessTextureSet = {};
        m_Bindless.reset();
    }

    // Recreate the active mode's material plumbing, samplers, defaults + LUTs,
    // and (Bindless) push the fresh default indices into the registry (F6:
    // defaults FIRST). Re-enables m_BindlessEnabled at the end of its bindless
    // init; readers see enabled=false from the teardown above until then.
    if (!CreateDeviceScopedResources())
    {
        Logger::Log::Error(
            "TextureService: material-indexing/default re-provision FAILED after device rebuild");
        return;
    }

    // Re-bake every registered material's default slots to the fresh default
    // indices — their previously-baked indices are dead. MUST run AFTER the
    // defaults exist (F6 ordering).
    m_Materials->ForEachMutable(
        [&](const GUID&, Material& mat)
        {
            mat.InitBindlessDefaults(m_DefaultWhiteBindlessIndex,
                                     m_DefaultFlatNormalBindlessIndex,
                                     m_DefaultBlackBindlessIndex);
        });

    // Replay the ref graph: re-upload each referenced texture and re-bind it onto
    // its material slot. Assigned slots overwrite the just-baked defaults;
    // unassigned slots keep them. BindMaterialTextureRef re-tracks into the
    // cleared maps, so the ref graph is rebuilt exactly.
    for (const auto& ref : refSnapshot)
    {
        if (Material* mat = m_Materials->Find(ref.Mat))
            BindMaterialTextureRef(mat, ref.Mat, ref.Slot, ref.Tex, std::nullopt);
    }

    Logger::Log::Info(
        "TextureService: re-provisioned bindless + default textures; replayed {} material texture bindings",
        refSnapshot.size());

    // Precondition + residual (3a rider). The atomic enabled flag + the
    // mutex-guarded teardown above close the two concrete hazards the rider named
    // (a data race on m_BindlessEnabled, and mutating bindless state outside
    // m_BindlessMutex). One window remains open by construction: a reader that
    // read enabled=true just before the teardown store, then dereferences m_Bindless
    // in GetBindlessIndex's post-cache RegisterTextureBindless path — which runs
    // OUTSIDE m_BindlessMutex by design (nested-lock avoidance on the render hot
    // path). Fully closing it would require holding m_BindlessMutex across
    // RegisterTextureBindless, serializing the hot registration path — deferred.
    // Until then the precondition is: this runs on the render thread during the
    // AwaitingReprovision suppression window, and an off-render-thread bindless
    // consumer (terrain streaming) must not call GetBindlessIndex concurrently with
    // a rebuild — it either quiesces or synchronizes via the shared device-rebuild
    // lock. Nothing does so today (rendering is suppressed here).
}

void TextureService::WithdrawTextureLoadsLocked()
{
    for (auto& [guid, handle] : m_TextureLoadHandles)
        handle.Cancel();
    m_TextureLoadHandles.clear();
    for (auto& [guid, cancel] : m_UploadJobCancels)
        cancel->store(true, std::memory_order_relaxed);
    m_UploadJobCancels.clear();
}

void TextureService::CancelPendingLoads()
{
    // Withdrawing each request is what stops its completion callback from
    // running into now-tearing-down state; dropping the handles alone does not.
    // Worker callbacks that already started take the mutex briefly here; they
    // exit before set/Find run because we hold the lock until we erase the queues.
    std::lock_guard lock(m_PendingTexturesMutex);
    WithdrawTextureLoadsLocked();
    m_PendingGpuUploads.clear();
    m_PendingTextureBinds.clear();
    m_TextureLoadsKicked.clear();
    m_MaterialTextureRefs.clear();
    m_TextureToMaterialBindings.clear();
}

void TextureService::Shutdown()
{
    // Before anything the jobs could touch goes: no upload job outlives the service.
    DrainUploadJobs();
    CancelPendingLoads();
    m_CpuTextureSources->Shutdown(m_Device);

    if (m_Device)
    {
        if (m_DefaultWhiteTexture.IsValid())
            m_Device->DestroyTexture(m_DefaultWhiteTexture);
        if (m_DefaultBlackTexture.IsValid())
            m_Device->DestroyTexture(m_DefaultBlackTexture);
        if (m_DefaultFlatNormalTexture.IsValid())
            m_Device->DestroyTexture(m_DefaultFlatNormalTexture);
        if (m_DefaultLensFlareTexture.IsValid())
            m_Device->DestroyTexture(m_DefaultLensFlareTexture);
        if (m_DefaultWhiteArrayTexture.IsValid())
            m_Device->DestroyTexture(m_DefaultWhiteArrayTexture);
        if (m_DefaultBlackCubeTexture.IsValid())
            m_Device->DestroyTexture(m_DefaultBlackCubeTexture);
        for (auto& entry : m_CubeLutGpuCache)
        {
            CubeLutGpuBindingState& lut = entry.second;
            if (lut.Lut3D.IsValid() && lut.Lut3D != m_IdentityLut3D)
                m_Device->DestroyTexture(lut.Lut3D);
            if (lut.Lut1DStrip.IsValid() && lut.Lut1DStrip != m_IdentityLut1DStrip)
                m_Device->DestroyTexture(lut.Lut1DStrip);
        }
        m_CubeLutGpuCache.clear();
        m_CubeLutWarnedFailureGuids.clear();
        if (m_IdentityLut3D.IsValid())
            m_Device->DestroyTexture(m_IdentityLut3D);
        if (m_IdentityLut1DStrip.IsValid())
            m_Device->DestroyTexture(m_IdentityLut1DStrip);
        // Destroy cached preset samplers.
        for (auto& s : m_SamplerCache)
        {
            if (s.IsValid())
                m_Device->DestroySampler(s);
            s = {};
        }
        m_DefaultWhiteTexture = {};
        m_DefaultBlackTexture = {};
        m_DefaultFlatNormalTexture = {};
        m_DefaultLensFlareTexture = {};
        m_DefaultWhiteArrayTexture = {};
        m_DefaultBlackCubeTexture = {};
        m_IdentityLut3D = {};
        m_IdentityLut1DStrip = {};

        for (const auto& [guid, entry] : m_TextureGPUCache.Take())
        {
            for (const Rendering::TextureHandle texture : {entry.Texture, entry.NormalVarianceCompanion})
            {
                if (texture.IsValid())
                    m_Device->DestroyTexture(texture);
            }
        }

        if (m_BindlessTextureSet.IsValid())
        {
            m_Device->DestroyDescriptorSet(m_BindlessTextureSet);
            m_BindlessTextureSet = {};
        }
        // Classic bind groups. Inside the device-live scope: the cache calls
        // back into the device to release its sets.
        m_MaterialBindings.Shutdown();
        // Race losers parked by GetBindlessIndex/GetSampler/GetOrUpload that no
        // frame drained. Same reason as the cache sweep below: their views would
        // otherwise trip the device's stray-view warning, and a parked duplicate
        // texture is by definition absent from the cache swept above.
        for (const auto& d : m_PendingGpuDiscards)
        {
            if (d.View.IsValid())
                m_Device->DestroyTextureView(d.View);
            if (d.Sampler.IsValid())
                m_Device->DestroySampler(d.Sampler);
            if (d.Texture.IsValid())
                m_Device->DestroyTexture(d.Texture);
        }
        m_PendingGpuDiscards.clear();

        // Free any custom TextureViews held by cache entries before dropping the
        // map. Without this the device's stray-view sweep at shutdown logs a
        // "view escaped tracking" warning for each PCSS cascade (and any other
        // custom-aspect/slice/mip registrations).
        for (auto& [key, entry] : m_BindlessTextureIndexCache)
        {
            if (entry.bindlessView.IsValid())
                m_Device->DestroyTextureView(entry.bindlessView);
        }
    }
    m_DerivedTextureGuidsByParent.clear();
    m_EmbeddedContentRefs.clear();
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        m_EmbeddedSlotsByMaterial.clear();
    }
    m_BindlessTextureIndexCache.clear();
    m_BindlessEnabled.store(false, std::memory_order_relaxed);
    m_Bindless.reset();
    m_Materials = nullptr;
    m_Device = nullptr;
}

namespace
{
// Record a texture tag for the session (a bind) or in the store (a declaration).
// Returns false when the store refuses the write.
bool RecordTextureTag(GameEngine::AssetRegistry& registry, const GUID& texGuid, const std::filesystem::path& path,
                      const char* key, const std::string& value, TextureTagTarget target)
{
    if (target == TextureTagTarget::Session)
    {
        registry.SetSessionMetaValue(texGuid, key, value);
        return true;
    }
    return registry.SetMetaValue(path, key, value);
}

// Record a texture's color space unless an explicit one exists, so the extension's sRGB guess
// cannot corrupt non-color data. Returns true only for a NEW value (the caller refreshes the upload).
// TextureColorSpace::Unknown writes nothing: the extension's guess is right for a color texture.
bool EnsureTextureColorSpaceTagged(const GUID& texGuid, TextureColorSpace colorSpace, TextureTagTarget target)
{
    if (texGuid.IsNull() || colorSpace == TextureColorSpace::Unknown)
        return false;
    auto& registry = GameEngine::EngineCore::GetInstance().GetAssetManager().GetRegistry();
    // A packaged source's import inputs must stay identical to the build's
    // cooked artifact key, including when no explicit color-space tag exists.
    if (!registry.GetDerivedArtifactPolicy(texGuid).InfersTextureImportSettings)
        return false;
    AssetMetadata texMeta{};
    if (!registry.TryGetAssetMetadata(texGuid, texMeta) || texMeta.Path.empty())
        return false;
    std::string existing;
    TextureColorSpace parsed;
    // A bind never records over a stored value, so a declaration that finds one stops after one lookup.
    if (target == TextureTagTarget::Store &&
        registry.TryGetMetaValue(texMeta.Path, kTextureColorSpaceMetaKey, existing) &&
        ParseTextureColorSpaceMeta(existing, parsed))
    {
        return false;
    }
    if (registry.TryGetSessionOrStoredMetaValue(texMeta.Path, kTextureColorSpaceMetaKey, existing) &&
        ParseTextureColorSpaceMeta(existing, parsed))
    {
        // An explicit value wins. A declaration stores a bind's value, because the export reads only stored values.
        if (target == TextureTagTarget::Store)
            RecordTextureTag(registry, texGuid, texMeta.Path, kTextureColorSpaceMetaKey, existing, target);
        return false;
    }
    // Report the write, not the intent: a mount that refuses kv (immutable
    // package) never grows the tag, and a caller told otherwise would evict
    // the upload on every bind waiting for a row that can never appear.
    return RecordTextureTag(registry, texGuid, texMeta.Path, kTextureColorSpaceMetaKey,
                            TextureColorSpaceMetaValue(colorSpace), target);
}

// Auto-classify a data-slot texture (normal / metallic-roughness / AO / ...) as
// linear the first time a material binds it. Skips embedded textures (whose color space is
// already handled by the embedded upload path).
bool EnsureDataTextureColorSpaceTagged(const GUID& texGuid, StringId slotName)
{
    return EnsureTextureColorSpaceTagged(texGuid,
                                         IsLinearTextureSlot(slotName) ? TextureColorSpace::Linear
                                                                       : TextureColorSpace::Unknown,
                                         TextureTagTarget::Session);
}

// Who needs a usage the stored one cannot serve, for the conflict warning: the material slot
// binding the texture, or a declaration made without a material (DeclareTextureClassification).
std::string DescribeUsageBinding(const GUID& materialGuid, StringId slotName)
{
    if (materialGuid.IsNull())
        return "a declaration without a material";
    AssetMetadata materialMeta{};
    auto& registry = GameEngine::EngineCore::GetInstance().GetAssetManager().GetRegistry();
    const std::string material = registry.TryGetAssetMetadata(materialGuid, materialMeta) && !materialMeta.Path.empty()
                                     ? materialMeta.Path.string()
                                     : materialGuid.ToString();
    return "slot '" + std::string(TextureCookUsageSlotName(slotName)) + "' of material '" + material + "'";
}
} // namespace

// Widen a texture's cook usage to serve one more binding (WidenTextureCookUsage); never narrow it.
// A binding that no cook serves together with the current tag keeps the tag and warns once.
// Returns true only for a NEW tag: the caller then re-cooks. TextureCookUsage::Auto writes nothing.
bool TextureService::EnsureTextureCookUsageTagged(const GUID& texGuid, TextureCookUsage usage,
                                                  const GUID& materialGuid, StringId slotName,
                                                  TextureTagTarget target)
{
    if (texGuid.IsNull() || usage == TextureCookUsage::Auto)
        return false;
    auto& registry = GameEngine::EngineCore::GetInstance().GetAssetManager().GetRegistry();
    if (!registry.GetDerivedArtifactPolicy(texGuid).InfersTextureImportSettings)
        return false;
    AssetMetadata texMeta{};
    if (!registry.TryGetAssetMetadata(texGuid, texMeta) || texMeta.Path.empty())
        return false;
    std::string existing;
    TextureCookUsage current = TextureCookUsage::Auto;
    // A declaration reads the stored usage first and stops when it serves: a repeat costs one lookup.
    const bool fromStore = target == TextureTagTarget::Store &&
                           registry.TryGetMetaValue(texMeta.Path, kTextureUsageMetaKey, existing) &&
                           ParseTextureCookUsageMeta(existing, current);
    std::optional<TextureCookUsage> widened = WidenTextureCookUsage(current, usage);
    if (fromStore && widened && *widened == current)
        return false;
    // A store write drops the session value, so the usage that applies is read before a write.
    const bool sessionRead = !fromStore || widened.has_value();
    if (sessionRead)
    {
        current = TextureCookUsage::Auto;
        if (registry.TryGetSessionOrStoredMetaValue(texMeta.Path, kTextureUsageMetaKey, existing))
            ParseTextureCookUsageMeta(existing, current);
        widened = WidenTextureCookUsage(current, usage);
    }
    if (!widened || *widened == current)
    {
        // The stored usage does not serve the declaration and a bind's session value does: store that value, as a write drops it.
        if (target == TextureTagTarget::Store && sessionRead && current != TextureCookUsage::Auto)
            RecordTextureTag(registry, texGuid, texMeta.Path, kTextureUsageMetaKey, TextureCookUsageMetaValue(current),
                             target);
        if (widened)
            return false;
        {
            std::lock_guard lock(m_ReportedUsageConflictsMutex);
            if (!m_ReportedUsageConflicts.insert(texGuid).second)
                return false;
        }
        Logger::Log::Warning("Texture '{}' has cook usage '{}', and {} needs '{}': one cooked texture cannot serve "
                             "both, so it keeps '{}'. Use a separate texture there, or pick the usage it keeps in "
                             "the texture inspector.",
                             texMeta.Path.string(), TextureCookUsageMetaValue(current),
                             DescribeUsageBinding(materialGuid, slotName), TextureCookUsageMetaValue(usage),
                             TextureCookUsageMetaValue(current));
        return false;
    }
    // Same rule as the colour-space tag: a refused write must not be reported
    // as a new tag, or the caller re-cooks on every bind.
    if (!RecordTextureTag(registry, texGuid, texMeta.Path, kTextureUsageMetaKey, TextureCookUsageMetaValue(*widened),
                          target))
        return false;
    if (current != TextureCookUsage::Auto)
        Logger::Log::Info("Texture '{}' cook usage widened from '{}' to '{}' for a slot that needs '{}'",
                          texMeta.Path.string(), TextureCookUsageMetaValue(current),
                          TextureCookUsageMetaValue(*widened), TextureCookUsageMetaValue(usage));
    return true;
}

// A Mask material that reads a texture as opacity records the default for this session, or lowers
// its cutoff to its own; a person's "1" or "0" from the texture inspector stays.
bool TextureService::EnsureMaskedTextureCoverageTagged(const GUID& texGuid, StringId slotName,
                                                       std::optional<float> maskCutoff, const GUID& materialGuid)
{
    if (!maskCutoff || texGuid.IsNull() || !IsOpacityTextureSlot(slotName))
        return false;
    auto& registry = GameEngine::EngineCore::GetInstance().GetAssetManager().GetRegistry();
    if (!registry.GetDerivedArtifactPolicy(texGuid).InfersTextureImportSettings)
        return false;
    AssetMetadata texMeta{};
    if (!registry.TryGetAssetMetadata(texGuid, texMeta) || texMeta.Path.empty())
        return false;
    const std::optional<float> cutoff = MaskedTextureCoverageCutoff(
        LowerCaseExtension(texMeta.Path),
        [&registry, &texMeta](const char* key, std::string& value) {
            return registry.TryGetSessionOrStoredMetaValue(texMeta.Path, key, value);
        },
        *maskCutoff);
    if (!cutoff)
        return false;
    // The cutoff goes first: a reader between the two writes sees the policy still off.
    registry.SetSessionMetaValue(texGuid, kTextureAlphaCutoffMetaKey, TextureAlphaCutoffMetaValue(*cutoff));
    registry.SetSessionMetaValue(texGuid, kTextureAlphaCoverageMetaKey, kTextureAlphaCoverageDefault);
    Logger::Log::Info("Texture '{}' keeps its alpha coverage at cutoff {} in its mips by default: {} reads it as "
                      "Mask opacity",
                      texMeta.Path.string(), *cutoff, DescribeUsageBinding(materialGuid, slotName));
    return true;
}

void TextureService::DeclareTextureClassification(const GUID& texGuid,
                                                  TextureColorSpace colorSpace,
                                                  TextureCookUsage usage)
{
    const bool newColorTag = EnsureTextureColorSpaceTagged(texGuid, colorSpace, TextureTagTarget::Store);
    const bool newUsageTag =
        EnsureTextureCookUsageTagged(texGuid, usage, GUID::Null(), StringId{}, TextureTagTarget::Store);
    if (!newColorTag && !newUsageTag)
        return;

    // Already-resident textures were uploaded under the OLD classification, so they have to come
    // back under the new one. RequestReupload, not Evict: this runs on ECS extraction workers,
    // where Evict's material-registry walk and immediate DestroyTexture are out of bounds. The
    // parked swap also keeps the old upload sampled until the new one is ready — no default-
    // texture frame.
    if (m_TextureGPUCache.Contains(texGuid))
        RequestReupload(texGuid);
    // A usage change moves the cooked artifact's format (BC5/BC7), which only a re-cook produces.
    if (newUsageTag)
        RequestRecook(texGuid, AssetLoadPriority::Low);
}

// The texture asset's own filter choice (kTextureFilterMetaKey), applied to the
// slot it binds to; Inherit (or no metadata) hands the slot back to the
// material's TextureFilter. Both bind entry points call this so a texture set
// to Point in its inspector samples that way from every material, including
// after a recook re-upload.
static void ApplyTextureFilterMeta(Material* mat, StringId slotName, const GUID& texGuid)
{
    if (!mat || texGuid.IsNull())
        return;
    std::optional<Rendering::SamplerPreset> preset;
    AssetMetadata meta{};
    std::string value;
    auto& registry = GameEngine::EngineCore::GetInstance().GetAssetManager().GetRegistry();
    if (registry.TryGetAssetMetadata(texGuid, meta) && !meta.Path.empty() &&
        registry.TryGetMetaValue(meta.Path, kTextureFilterMetaKey, value))
    {
        TextureFilterMode mode = TextureFilterMode::Inherit;
        if (ParseTextureFilterMeta(value, mode))
        {
            switch (mode)
            {
            case TextureFilterMode::Point:     preset = Rendering::SamplerPreset::PointRepeat; break;
            case TextureFilterMode::Bilinear:  preset = Rendering::SamplerPreset::BilinearRepeat; break;
            case TextureFilterMode::Trilinear: preset = Rendering::SamplerPreset::LinearRepeat; break;
            default: break;
            }
        }
    }
    mat->SetSlotSamplerOverride(slotName, preset);
}

void TextureService::BindMaterialTextureRef(Material* mat, const GUID& matGuid,
                                            StringId slotName, const GUID& texGuid,
                                            std::optional<float> maskCutoff)
{
    BindMaterialTextureSlot(mat, matGuid, slotName, texGuid, maskCutoff, TextureLoadRoute::AssetManagerLoad);
}

void TextureService::BindMaterialTextureSlot(Material* mat, const GUID& matGuid, StringId slotName,
                                             const GUID& texGuid, std::optional<float> maskCutoff,
                                             TextureLoadRoute route)
{
    // This bind supersedes any earlier one for the slot that is still waiting on its load:
    // left queued, that load would land later and overwrite the slot with the old texture.
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        m_PendingTextureBinds.erase(
            std::remove_if(m_PendingTextureBinds.begin(), m_PendingTextureBinds.end(),
                [&](const PendingTextureBind& b) { return b.MaterialGuid == matGuid && b.SlotName == slotName; }),
            m_PendingTextureBinds.end());
    }
    ApplyTextureFilterMeta(mat, slotName, texGuid);
    // Tag before the upload reads the metadata: color space, cook usage, then the Mask coverage
    // policy, whose check reads the usage. A new tag evicts a stale upload; a new usage or
    // coverage policy also re-cooks the payload (the cook key folds both).
    const bool newColorTag = EnsureDataTextureColorSpaceTagged(texGuid, slotName);
    const bool newUsageTag =
        EnsureTextureCookUsageTagged(texGuid, TextureCookUsageForMaterialSlot(slotName), matGuid, slotName,
                                     TextureTagTarget::Session);
    const bool newCoverageTag = EnsureMaskedTextureCoverageTagged(texGuid, slotName, maskCutoff, matGuid);
    const bool newCookTag = newUsageTag || newCoverageTag;
    if ((newColorTag || newCookTag) && m_TextureGPUCache.Contains(texGuid))
    {
        Evict(texGuid);
    }
    // The re-key cooks behind the open scene's loads: the slot already shows the texture's
    // current cook, and this one only changes its format or its mips.
    if (newCookTag)
    {
        RequestRecook(texGuid, AssetLoadPriority::Low);
    }

    // Fast path: already in GPU cache — bind immediately.
    if (TextureGPUCache::Entry cached; m_TextureGPUCache.TryGet(texGuid, cached))
    {
        BindCachedMaterialTexture(mat, slotName, cached);
        std::lock_guard lock(m_PendingTexturesMutex);
        TrackMaterialTextureRefLocked(matGuid, slotName, texGuid);
        return;
    }

    // Slow path: kick an async AssetManager-driven load. The slot samples its
    // awaited default until the load completes and FlushPendingUploads binds the
    // texture next frame; a load that fails leaves it there. The ref is
    // pre-registered so a hot-reload of texGuid before the load completes still
    // finds this material and rebinds.
    if (GameEngine::EngineCore::GetInstance().IsInitialized())
    {
        BindAwaitedTexture(mat, slotName);
        if (route == TextureLoadRoute::UploadJob)
            ScheduleTextureUploadJob(texGuid, matGuid, slotName);
        else
            ScheduleMaterialTextureLoad(texGuid, matGuid, slotName);
    }
    else
    {
        BindCachedMaterialTexture(mat, slotName, GetOrUploadEntry(texGuid));
    }
    std::lock_guard lock(m_PendingTexturesMutex);
    TrackMaterialTextureRefLocked(matGuid, slotName, texGuid);
}

void TextureService::UntrackMaterialTextureRef(const GUID& matGuid, StringId slotName)
{
    std::lock_guard lock(m_PendingTexturesMutex);
    UntrackMaterialTextureRefLocked(matGuid, slotName);
}

void TextureService::OnMaterialUnregistered(const GUID& matGuid)
{
    // Drop tracking entries so a future texture eviction doesn't try to
    // rebind a freed Material* (Find() would return nullptr but the
    // reverse-map walk would still cost cycles per evict).
    std::lock_guard lock(m_PendingTexturesMutex);
    m_EmbeddedSlotsByMaterial.erase(matGuid);
    UntrackAllMaterialTextureRefsLocked(matGuid);
}

void TextureService::ReloadEmbeddedForModel(const GUID& modelGuid, std::span<const EmbeddedImage> images)
{
    // Embedded images are cached under derived GUIDs (EmbeddedTextureGuid);
    // the parent model GUID itself is never a texture cache key. Take the
    // previous payload's list out first: the rebinds below re-track this model
    // from `images` alone, so content both payloads share gains a reference
    // before the loop at the end drops the old one, and survives.
    std::vector<GUID> previous;
    if (auto derivedIt = m_DerivedTextureGuidsByParent.find(modelGuid);
        derivedIt != m_DerivedTextureGuidsByParent.end())
    {
        previous = std::move(derivedIt->second);
        m_DerivedTextureGuidsByParent.erase(derivedIt);
    }
    std::vector<Rendering::TextureHandle> previousTextures;
    for (const GUID& childGuid : previous)
    {
        if (TextureGPUCache::Entry entry{}; m_TextureGPUCache.TryGet(childGuid, entry))
            previousTextures.push_back(entry.Texture);
    }

    // Rebind before release, outside the lock (a bind takes it). A slot binding
    // one of the previous payload's textures takes the reloaded image; so does a
    // slot still awaiting one (its image was missing or empty) unless an asset
    // texture bind has claimed it since. A slot that a later bind moved off this
    // model's textures is no longer this model's to rebind, and is not tracked
    // again.
    std::vector<std::pair<GUID, std::vector<EmbeddedSlot>>> boundMaterials;
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        for (auto it = m_EmbeddedSlotsByMaterial.begin(); it != m_EmbeddedSlotsByMaterial.end();)
        {
            if (it->second.ModelGuid != modelGuid)
            {
                ++it;
                continue;
            }
            boundMaterials.emplace_back(it->first, std::move(it->second.Slots));
            it = m_EmbeddedSlotsByMaterial.erase(it);
        }
    }
    for (const auto& [matGuid, slots] : boundMaterials)
    {
        Material* mat = (*m_Materials).Find(matGuid);
        if (!mat)
            continue;
        for (const EmbeddedSlot& slot : slots)
        {
            const bool bindsPrevious = std::find(previousTextures.begin(), previousTextures.end(),
                                                 mat->GetTexture(slot.SlotName)) != previousTextures.end();
            if (!bindsPrevious && !AwaitsEmbeddedImage(*mat, matGuid, slot.SlotName))
                continue;
            TrackEmbeddedSlot(matGuid, modelGuid, slot.SlotName, slot.ImageIndex);
            if (!BindEmbeddedImage(mat, slot.SlotName, modelGuid, slot.ImageIndex, images))
            {
                Logger::Log::Warning(
                    "ReloadEmbeddedForModel: reloaded model {} has no image {} (or it has no bytes or no "
                    "content hash); material {} slot {:#x} awaits",
                    modelGuid.ToString(), slot.ImageIndex, matGuid.ToString(), slot.SlotName);
            }
        }
    }

    for (const GUID& childGuid : previous)
    {
        // Content-keyed entries are shared across models: only destroy with the
        // last referencing parent, otherwise a hot-reload of one model would
        // yank a texture other loaded models still sample.
        auto refIt = m_EmbeddedContentRefs.find(childGuid);
        if (refIt != m_EmbeddedContentRefs.end())
        {
            if (--refIt->second > 0)
                continue;
            m_EmbeddedContentRefs.erase(refIt);
        }
        Evict(childGuid);
    }
}

Rendering::DescriptorSetLayoutDesc TextureService::GetBindlessTextureSetLayout()
{
    return GetBindlessTextureSetLayout(kMaxBindlessTextures);
}

Rendering::DescriptorSetLayoutDesc TextureService::GetBindlessTextureSetLayout(uint32_t maxTextures)
{
    Rendering::DescriptorSetLayoutDesc layout{};

    // Binding 0: the large bindless SAMPLED_IMAGE array (textures only — the
    // sampler is selected per-draw from binding 1). Split from the former
    // CombinedImageSampler array so the texture count is no longer bounded by
    // Metal's sampler limit (MoltenVK), and so a texture occupies one slot
    // regardless of filter.
    Rendering::DescriptorBinding texArrayBinding{};
    texArrayBinding.binding = 0;
    texArrayBinding.type = Rendering::DescriptorType::Texture;
    texArrayBinding.count = std::max<uint32_t>(1u, maxTextures);
    texArrayBinding.shaderStages = Rendering::kShaderStageVertex |
                                   Rendering::kShaderStageFragment |
                                   Rendering::kShaderStageCompute;
    texArrayBinding.debugName = "ge_BindlessTextures";
    // Keep bindless on the pool/UAB path. This descriptor array is intentionally
    // large and visible to terrain vertex shaders as well as fragment shaders;
    // descriptor-buffer layouts cannot carry UPDATE_AFTER_BIND here.
    // CreateVulkanDescriptorSetLayout detects the UAB flag and routes this layout
    // through the pool path even when the device is otherwise DB-enabled.
    texArrayBinding.flags = Rendering::kDescriptorBindingUpdateAfterBind
                          | Rendering::kDescriptorBindingPartiallyBound;
    layout.bindings.push_back(texArrayBinding);

    // Binding 1: the small shared sampler array — one entry per SamplerPreset,
    // written once at init and indexed per texture-slot via the material's packed
    // SamplerIndices. Not UPDATE_AFTER_BIND (fully written before first bind).
    // Must share binding 0's stage visibility: terrain constructs sampler2D in VS
    // and grass compaction samples terrain masks in CS.
    Rendering::DescriptorBinding samplerArrayBinding{};
    samplerArrayBinding.binding = 1;
    samplerArrayBinding.type = Rendering::DescriptorType::Sampler;
    samplerArrayBinding.count = static_cast<uint32_t>(Rendering::SamplerPreset::kCount);
    samplerArrayBinding.shaderStages = Rendering::kShaderStageVertex |
                                       Rendering::kShaderStageFragment |
                                       Rendering::kShaderStageCompute;
    samplerArrayBinding.debugName = "ge_BindlessSamplers";
    layout.bindings.push_back(samplerArrayBinding);

    layout.debugName = "BindlessTextureSetLayout";
    return layout;
}

namespace
{
// Decrements an upload job's counter when the job's scope ends.
struct CounterRelease
{
    JobSystem::JobCounter& Counter;
    ~CounterRelease() { Counter.Decrement(); }
};

// The GPU cache key of an embedded image: its content (asset packs embed one atlas into hundreds
// of models, which then share one texture) and its linearity (the format differs).
GUID EmbeddedTextureGuid(const EmbeddedImage& image, bool linear)
{
    const GUID contentBase = GUID::Derive(
        GUID{}, "embedded/" + std::to_string(image.ContentHash) + "/" + std::to_string(image.Data.Size()));
    return GUID::Derive(contentBase, linear ? "linear" : "srgb");
}

} // namespace

bool TextureService::TryGetCubeLutGpuBinding(const PostProcessSettings& pp, CubeLutGpuBindingState& out) const
{
    out = Rendering::IdentityCubeLutBinding({m_IdentityLut3D, m_IdentityLut1DStrip});
    if (!m_Device)
        return false;

    if (!pp.IsLutActive())
        return true;

    GUID::Data raw{};
    static_assert(sizeof(raw) == sizeof(pp.LutAssetGuidWords));
    std::memcpy(raw.data(), pp.LutAssetGuidWords, sizeof(pp.LutAssetGuidWords));
    const GUID assetGuid(raw);
    if (assetGuid.IsNull())
        return true;

    // The LUT is sampled with a filtering sampler, so float32 tables need the device to filter
    // float32 (WebGPU: the float32-filterable feature); where it cannot, the tables are float16
    // rather than a bind group the device rejects.
    const auto gpuTextureFormat = m_Device->GetCapabilities().supportsFilterableFloat32
        ? Rendering::TextureFormat::R32G32B32A32_FLOAT
        : Rendering::TextureFormat::R16G16B16A16_FLOAT;
    const CubeLutGpuCacheKey cacheKey{assetGuid, gpuTextureFormat};

    if (const auto it = m_CubeLutGpuCache.find(cacheKey); it != m_CubeLutGpuCache.end())
    {
        out = it->second;
        return true;
    }

    CubeLutGpuBindingState uploaded = Rendering::IdentityCubeLutBinding({m_IdentityLut3D, m_IdentityLut1DStrip});

    AssetMetadata meta{};
    if (!GameEngine::EngineCore::GetInstance().GetAssetManager().GetRegistry().TryGetAssetMetadata(assetGuid, meta)
        || meta.Path.empty())
    {
        if (m_CubeLutWarnedFailureGuids.insert(assetGuid).second)
            Logger::Log::Warning("Cube LUT: no asset metadata for GUID {}", assetGuid.ToString());
        out = uploaded;
        return true;
    }

    std::string text;
    if (!ReadFileTextShared(meta.Path, text))
    {
        if (m_CubeLutWarnedFailureGuids.insert(assetGuid).second)
            Logger::Log::Warning("Cube LUT: failed to open '{}'", meta.Path.string());
        out = uploaded;
        return true;
    }

    Rendering::CubeLutParseResult parsed{};
    if (!Rendering::ParseCubeLutFromText(text, parsed) || !parsed.Ok)
    {
        if (m_CubeLutWarnedFailureGuids.insert(assetGuid).second)
            Logger::Log::Warning("Cube LUT: parse failed for '{}': {}", meta.Path.string(), parsed.Error);
        out = uploaded;
        return true;
    }

    Rendering::CubeLutGpuTextures gpu{};
    std::string gpuErr;
    if (!Rendering::CreateCubeLutGpuTextures(m_Device, parsed, gpuTextureFormat, gpu, &gpuErr))
    {
        if (m_CubeLutWarnedFailureGuids.insert(assetGuid).second)
            Logger::Log::Warning("Cube LUT: GPU create failed for '{}': {}", meta.Path.string(), gpuErr);
        out = uploaded;
        return true;
    }

    constexpr int32 kHas3DLut = 1;
    constexpr int32 kHas1DLut = 2;
    uploaded.Lut3D = gpu.Lut3D.IsValid() ? gpu.Lut3D : m_IdentityLut3D;
    uploaded.Lut1DStrip = gpu.Lut1DStrip.IsValid() ? gpu.Lut1DStrip : m_IdentityLut1DStrip;
    uploaded.Size3D = (parsed.Has3D && uploaded.Lut3D.IsValid()) ? static_cast<int32>(parsed.Size3D) : 0;
    uploaded.Size1D = (parsed.Has1D && uploaded.Lut1DStrip.IsValid()) ? static_cast<int32>(parsed.Size1D) : 0;
    uploaded.Flags = (uploaded.Size3D > 0 ? kHas3DLut : 0) | (uploaded.Size1D > 0 ? kHas1DLut : 0);
    uploaded.In1DMin = parsed.In1DMin;
    uploaded.In1DMax = parsed.In1DMax;
    uploaded.In3DMin = parsed.In3DMin;
    uploaded.In3DMax = parsed.In3DMax;
    // The encoding the asset says the LUT's input is authored in. A change of it reloads the asset,
    // which evicts this entry (RenderServices::DrainPendingAssetInvalidations).
    uploaded.InputEncoding = static_cast<int32>(
        ResolveCubeLutColorSettings(GameEngine::EngineCore::GetInstance().GetAssetManager().GetRegistry(), meta.Path,
                                    Rendering::ProposeCubeLutColor(parsed))
            .InputEncoding);

    m_CubeLutGpuCache[cacheKey] = uploaded;
    m_CubeLutWarnedFailureGuids.erase(assetGuid);
    out = uploaded;
    return true;
}

bool TextureService::TryWriteCubeLutPushMember(const std::string& name,
                                               const CubeLutGpuBindingState& lut,
                                               Rendering::NamedPushConstantWriter& pcw)
{
    if (name == "lutInputEncoding") return pcw.Add(name, lut.InputEncoding);
    if (name == "lutSize3d") return pcw.Add(name, lut.Size3D);
    if (name == "lutSize1d") return pcw.Add(name, lut.Size1D);
    if (name == "lutFlags") return pcw.Add(name, lut.Flags);
    if (name == "lut1dInMin") return pcw.Add(name, lut.In1DMin);
    if (name == "lut1dInMax") return pcw.Add(name, lut.In1DMax);
    if (name == "lut3dInMin") return pcw.Add(name, lut.In3DMin);
    if (name == "lut3dInMax") return pcw.Add(name, lut.In3DMax);
    return false;
}

Rendering::DescriptorSetHandle TextureService::MaterialTextureSet(const Material& material)
{
    if (m_IndexingMode != MaterialIndexingMode::Classic)
        return {};
    return m_MaterialBindings.GetOrBuild(material, GetSampler(material.GetSamplerPreset()));
}

Rendering::DescriptorSetHandle TextureService::DefaultMaterialTextureSet()
{
    if (m_IndexingMode != MaterialIndexingMode::Classic)
        return {};
    return m_MaterialBindings.DefaultSet();
}

uint32_t TextureService::DefaultBindlessIndex(SlotDefaultTexture texture) const
{
    switch (texture)
    {
    case SlotDefaultTexture::FlatNormal: return m_DefaultFlatNormalBindlessIndex;
    case SlotDefaultTexture::Black:      return m_DefaultBlackBindlessIndex;
    case SlotDefaultTexture::White:      break;
    }
    return m_DefaultWhiteBindlessIndex;
}

Rendering::TextureHandle TextureService::DefaultTexture(SlotDefaultTexture texture) const
{
    switch (texture)
    {
    case SlotDefaultTexture::FlatNormal: return m_DefaultFlatNormalTexture;
    case SlotDefaultTexture::Black:      return m_DefaultBlackTexture;
    case SlotDefaultTexture::White:      break;
    }
    return m_DefaultWhiteTexture;
}

uint32_t TextureService::UnassignedSlotBindlessIndex(uint32_t ordinal) const
{
    return DefaultBindlessIndex(UnassignedSlotDefault(static_cast<TextureSlot>(ordinal)));
}

uint32_t TextureService::ResolveDefaultBindlessIndex(StringId slotName) const
{
    // The rule Material::InitBindlessDefaults bakes, so cold start and a slot
    // cleared later (an edited document, an ended override) leave the material
    // in the same visual state. A name that is no well-known slot reads kCount:
    // white.
    return DefaultBindlessIndex(UnassignedSlotDefault(TextureSlotFromName(slotName)));
}

void TextureService::BindAwaitedTexture(Material* mat, StringId slotName)
{
    if (!mat)
        return;
    // Not ApplyMaterialSlotBinding: its SetTexture would end the wait this
    // starts, and a clear followed by a wait moves the material content epoch
    // on every replay of a still-pending load.
    mat->MarkTextureAwaited(slotName);
    mat->SetBindlessTextureIndex(slotName,
                                 DefaultBindlessIndex(AwaitedSlotDefault(TextureSlotFromName(slotName))));
    if (m_IndexingMode == MaterialIndexingMode::Classic)
        m_MaterialBindings.Invalidate(mat->GetGuid());
}

Rendering::TextureHandle TextureService::ResolveDefaultTexture(std::string_view bindingName) const
{
    using Engine::Renderer::TextureSlot;
    using Engine::Renderer::TextureSlotFromName;
    // The rule ResolveDefaultBindlessIndex reads: a slot must fall back to the
    // same pixel whichever indexing mode is active.
    const TextureSlot slot = TextureSlotFromName(HashStringId(bindingName));
    if (slot != TextureSlot::kCount)
        return DefaultTexture(UnassignedSlotDefault(slot));
    // The caller passes a raw shader binding name, which is often not one of the
    // well-known slots (a terrain kernel's 'cbt_Layer0Normal' resolves to kCount).
    // White decodes to a badly skewed normal, so name-match the one case where the
    // wrong default is visibly wrong rather than merely flat.
    if (bindingName.find("ormal") != std::string_view::npos)
        return m_DefaultFlatNormalTexture;
    return m_DefaultWhiteTexture;
}

// A texture's color space: its colorSpace tag (stored, or recorded for this session by a bind),
// else the extension's guess. It belongs to the texture, not to a slot, so the GUID-keyed GPU
// cache holds one upload per file.
static TextureColorSpace ResolveTextureColorSpace(const std::filesystem::path& path, TextureColorSpace guessed)
{
    if (path.empty())
        return guessed;
    auto& registry = GameEngine::EngineCore::GetInstance().GetAssetManager().GetRegistry();
    std::string value;
    TextureColorSpace overridden = guessed;
    if (registry.TryGetSessionOrStoredMetaValue(path, kTextureColorSpaceMetaKey, value) &&
        ParseTextureColorSpaceMeta(value, overridden))
    {
        return overridden;
    }
    return guessed;
}

// Read the per-asset swizzle override (AssetDatabase metadata) for `path`; returns
// true and fills src[4] (source channel per output R,G,B,A) for a valid non-identity swizzle.
static bool ResolveTextureSwizzle(const std::filesystem::path& path, char src[4])
{
    if (path.empty())
        return false;
    auto& registry = GameEngine::EngineCore::GetInstance().GetAssetManager().GetRegistry();
    std::string value;
    if (!registry.TryGetMetaValue(path, kTextureSwizzleMetaKey, value))
        return false;
    return ParseTextureSwizzleMeta(value, src);
}

// Read the per-asset cook settings that shape a mip chain (AssetDatabase metadata):
// "Generate Mips", "Mip Limit", and the usage category (normal maps renormalize after
// each downsample). The raw-decode upload path builds its chain through the cook's
// builder under these settings, so a first bind matches the cooked artifact that later
// replaces it. Requested compression is also read for coverage admission: an
// alpha-discarding format must not become accidentally valid only on raw upload.
static void ExpandRawLdrToRgba(const uint8_t* pixels, size_t count, uint32_t channels,
                               bool coverage, std::vector<uint8_t>& expanded)
{
    expanded.resize(count * 4);
    for (size_t i = 0; i < count; ++i)
    {
        if (coverage && (channels == 1 || channels == 2))
        {
            // stb's one/two-channel layouts are gray / gray+alpha. Match the
            // cook's forced RGBA decode while leaving disabled legacy bytes alone.
            expanded[i*4] = expanded[i*4+1] = expanded[i*4+2] = pixels[i*channels];
            expanded[i*4+3] = channels == 2 ? pixels[i*channels+1] : 255u;
        }
        else
        {
            expanded[i*4] = channels > 0 ? pixels[i*channels] : 255u;
            expanded[i*4+1] = channels > 1 ? pixels[i*channels+1] : 255u;
            expanded[i*4+2] = channels > 2 ? pixels[i*channels+2] : 255u;
            expanded[i*4+3] = 255u;
        }
    }
}

// The import settings of `path`. False, with `failure` set, when its alpha coverage policy is invalid
// or does not apply to its format.
static bool ResolveTextureCookSettings(const std::filesystem::path& path, TextureCookSettings& settings,
                                       std::string& failure)
{
    if (path.empty())
        return true;
    auto& registry = GameEngine::EngineCore::GetInstance().GetAssetManager().GetRegistry();
    std::string value;
    if (registry.TryGetSessionOrStoredMetaValue(path, kTextureUsageMetaKey, value))
        ParseTextureCookUsageMeta(value, settings.Usage);
    value.clear();
    if (registry.TryGetSessionOrStoredMetaValue(path, kTextureMipsMetaKey, value))
        settings.MipsEnabled = value != "0";
    value.clear();
    if (registry.TryGetSessionOrStoredMetaValue(path, kTextureMipLimitMetaKey, value) && !value.empty())
        settings.MipLimit = static_cast<uint32_t>(std::strtoul(value.c_str(), nullptr, 10));
    value.clear();
    if (registry.TryGetSessionOrStoredMetaValue(path, kTextureCompressionMetaKey, value))
        ParseTextureCookCompressionMeta(value, settings.Compression);
    std::string enabled, cutoff, error;
    registry.TryGetSessionOrStoredMetaValue(path, kTextureAlphaCoverageMetaKey, enabled);
    registry.TryGetSessionOrStoredMetaValue(path, kTextureAlphaCutoffMetaKey, cutoff);
    const std::string extension = LowerCaseExtension(path);
    if (!ResolveTextureAlphaCoverage(enabled, cutoff, extension == ".hdr", settings, error))
    {
        failure = "invalid alpha coverage policy: " + error;
        return false;
    }
    if (settings.PreserveAlphaCoverage &&
        (extension == ".ktx" || extension == ".ktx2" || extension == ".dds" || extension == ".svg"))
    {
        if (enabled == kTextureAlphaCoverageDefault)
        {
            settings.PreserveAlphaCoverage = false;
            return true;
        }
        failure = "alpha coverage applies to decoded LDR source images, not authored containers or SVG";
        return false;
    }
    return true;
}

// Remap an RGBA8 buffer in place per the swizzle sources (see kTextureSwizzleMetaKey).
static void ApplyTextureSwizzleRGBA8(uint8_t* data, size_t pixelCount, const char src[4])
{
    for (size_t i = 0; i < pixelCount; ++i)
    {
        uint8_t* px = data + i * 4;
        const uint8_t r = px[0], g = px[1], b = px[2], a = px[3];
        for (int c = 0; c < 4; ++c)
        {
            switch (src[c])
            {
            case 'r': px[c] = r; break;
            case 'g': px[c] = g; break;
            case 'b': px[c] = b; break;
            case 'a': px[c] = a; break;
            case '0': px[c] = 0; break;
            case '1': px[c] = 255; break;
            default: break;
            }
        }
    }
}

// A source the import cook reads (PNG, JPG, TGA, HDR, ...). With an engine running it loads
// only through the AssetManager, which adopts its cooked artifact or cooks it on a worker
// under the decode gate; nothing decodes it on the thread that asks for it. DDS, KTX2 and
// SVG keep their own loaders.
static bool LoadsThroughTextureCook(const std::filesystem::path& path)
{
    return IsTextureCookSourceExtension(LowerCaseExtension(path)) &&
           GameEngine::EngineCore::GetInstance().IsInitialized();
}

// Container-driven upload: textures whose asset carries a mip chain (authored
// KTX2 or the import cook's cached artifact). Uploads the full chain —
// block-compressed (BCn) or pre-mipped RGBA8/RGBA32F — and picks the GPU
// format from the resolved color space. Returns true when the asset was
// handled here (out may still be invalid on device failure); false routes the
// caller to the legacy single-mip RGBA8 path. Block-compressed payloads are
// ALWAYS handled: their bytes are not per-pixel addressable, so the legacy
// expansion/swizzle path must never see them.
// True when the asset's own mip chain can be uploaded as it is (StageContainerMipChain): a
// block-compressed payload, or a tightly packed RGBA8/RGBA32F one with no unbaked swizzle.
// Reads the asset only, so the CPU half of an upload can decide it on any thread.
static bool UsesContainerUpload(const TextureAsset& texAsset, const std::filesystem::path& path)
{
    if (texAsset.GetMipChain().empty())
        return false;
    if (texAsset.IsBlockCompressed())
        return true;
    const bool isFloat = texAsset.GetFormat() == GameEngine::TextureFormat::RGBA32F;
    // Only tightly-packed RGBA8/RGBA32F payloads can skip the expansion path.
    if ((texAsset.GetFormat() != GameEngine::TextureFormat::RGBA8 && !isFloat) || texAsset.GetChannels() != 4)
        return false;
    // An explicit per-asset swizzle can't be applied per-mip here (the cook bakes it instead);
    // honor an unbaked one via the expansion path rather than dropping it.
    char swz[4];
    return texAsset.IsSwizzleBaked() || isFloat || !ResolveTextureSwizzle(path, swz);
}

// The GPU format a container payload uploads as. Nullopt when the device cannot take it: a BC
// payload on a device without BC support. The decode-time transcode target and the cook output
// make that unreachable; the guard keeps the slot's default instead of an undefined format.
static std::optional<Rendering::TextureFormat> ResolveContainerGpuFormat(const Rendering::IDevice& device,
                                                                        const TextureAsset& texAsset,
                                                                        const std::filesystem::path& path,
                                                                        TextureColorSpace colorSpace)
{
    const bool srgb = colorSpace == TextureColorSpace::SRGB;
    if (!texAsset.IsBlockCompressed())
    {
        if (texAsset.GetFormat() == GameEngine::TextureFormat::RGBA32F)
            return Rendering::TextureFormat::R32G32B32A32_FLOAT;
        return srgb ? Rendering::TextureFormat::RGBA8_SRGB : Rendering::TextureFormat::RGBA8_UNORM;
    }
    if (!device.GetCapabilities().supportsTextureCompressionBC)
        return std::nullopt;
    char swz[4];
    if (!texAsset.IsSwizzleBaked() && ResolveTextureSwizzle(path, swz))
    {
        Logger::Log::Warning("TextureService: swizzle meta on block-compressed texture '{}' cannot be applied; ignoring",
                             path.string());
    }
    switch (texAsset.GetFormat())
    {
    case GameEngine::TextureFormat::BC1:
        return srgb ? Rendering::TextureFormat::BC1_SRGB : Rendering::TextureFormat::BC1_UNORM;
    case GameEngine::TextureFormat::BC4:
        return Rendering::TextureFormat::BC4_UNORM;
    case GameEngine::TextureFormat::BC5:
        return Rendering::TextureFormat::BC5_UNORM;
    case GameEngine::TextureFormat::BC6H:
        return Rendering::TextureFormat::BC6H_UF16;
    case GameEngine::TextureFormat::BC7:
    default:
        return srgb ? Rendering::TextureFormat::BC7_SRGB : Rendering::TextureFormat::BC7_UNORM;
    }
}

// A new 2D texture and a staging buffer that holds every level of `levels`, ready to submit.
// Nullopt, with nothing left on the device and `refusal` set, when the device refuses the format,
// the buffer or the texture.
static std::optional<Rendering::StagedTextureUpload> StageMipChain(Rendering::IDevice& device,
                                                                  Rendering::TextureFormat format,
                                                                  std::span<const Rendering::TextureMipUploadEntry> levels,
                                                                  const char* debugName,
                                                                  const char*& refusal)
{
    std::optional<Rendering::StagedTextureUpload> upload =
        Rendering::StageTextureMips(device, format, levels, "MaterialTexStaging");
    if (!upload)
    {
        refusal = "no staging buffer for its format and size";
        return std::nullopt;
    }

    Rendering::TextureDesc td{};
    td.width = levels.front().Width;
    td.height = levels.front().Height;
    td.mipLevels = static_cast<uint32_t>(levels.size());
    td.arrayLayers = 1;
    td.format = static_cast<uint32_t>(format);
    td.usage = static_cast<uint32_t>(Rendering::TextureUsage::ShaderResource)
             | static_cast<uint32_t>(Rendering::TextureUsage::TransferDst);
    td.persistent = true;
    td.debugName = debugName;
    upload->Texture = device.CreateTexture(td);
    if (!upload->Texture.IsValid())
    {
        device.DestroyBuffer(upload->Staging);
        refusal = "the device refused the texture";
        return std::nullopt;
    }
    return upload;
}

// A container payload's own mip chain, staged as it is stored (see UsesContainerUpload). Nullopt,
// with `refusal` set, when the device refuses it.
static std::optional<Rendering::StagedTextureUpload> StageContainerMipChain(Rendering::IDevice& device,
                                                                           const TextureAsset& texAsset,
                                                                           const std::filesystem::path& path,
                                                                           TextureColorSpace colorSpace,
                                                                           const char* debugName,
                                                                           const char*& refusal)
{
    if (!UsesContainerUpload(texAsset, path))
    {
        refusal = "its payload does not upload as stored";
        return std::nullopt;
    }
    const std::optional<Rendering::TextureFormat> gpuFormat =
        ResolveContainerGpuFormat(device, texAsset, path, colorSpace);
    if (!gpuFormat)
    {
        refusal = "a BC payload, and the device lacks BC support";
        return std::nullopt;
    }
    const auto& chain = texAsset.GetMipChain();
    const uint8_t* pixels = texAsset.GetPixelData();
    std::vector<Rendering::TextureMipUploadEntry> levels(chain.size());
    for (size_t i = 0; i < chain.size(); ++i)
        levels[i] = {pixels + chain[i].Offset, static_cast<size_t>(chain[i].Size), chain[i].Width, chain[i].Height};
    return StageMipChain(device, *gpuFormat, levels, debugName, refusal);
}

// Submits the staged uploads with one command list. False when the device gives no command list:
// the textures are destroyed, and the caller reports each one as refused.
static bool SubmitOrDiscardStagedUploads(Rendering::IDevice& device,
                                         std::span<const Rendering::StagedTextureUpload> uploads)
{
    if (Rendering::SubmitStagedTextureUploads(device, uploads))
        return true;
    for (const Rendering::StagedTextureUpload& upload : uploads)
        device.DestroyTexture(upload.Texture);
    return false;
}

// Why the device refused a texture, when no staging step names a cause.
constexpr const char* kDeviceRefusal = "the device refused it";
constexpr const char* kNoCommandListRefusal = "the device gave no command list";
// Why a prepared texture has nothing to upload, when its prepare names no other cause.
constexpr const char* kNoPixelsFailure = "it has no pixels";

TextureHandle TextureService::CreateTextureFromMips(Rendering::TextureFormat format,
                                                    std::span<const Rendering::TextureMipUploadEntry> levels,
                                                    const char* debugName, std::string& refusal)
{
    if (Rendering::MipChainRefusal invalid = Rendering::RefuseMipChain(format, levels); !invalid.Cause.empty())
    {
        refusal = std::move(invalid.Cause) + "; " + invalid.Fix;
        return {};
    }
    const char* cause = kDeviceRefusal;
    std::optional<Rendering::StagedTextureUpload> upload;
    if (m_Device)
        upload = StageMipChain(*m_Device, format, levels, debugName, cause);
    if (!upload)
    {
        refusal = m_Device ? cause : "the texture service has no device";
        return {};
    }
    if (!SubmitOrDiscardStagedUploads(*m_Device, std::span(&*upload, 1)))
    {
        refusal = kNoCommandListRefusal;
        return {};
    }
    return upload->Texture;
}

GUID TextureService::ResolveTextureRefGuid(const std::string& guidStr,
                                           const std::string& pathStr) const
{
    // A non-GUID sentinel ("__embedded:N") or empty string yields Null — there is
    // no real GUID to redirect-chase or re-derive, so route it to the caller's
    // embedded/default handling unchanged. Gating Path 2 on a real parsed GUID
    // also stops a stray "path" companion on an embedded slot from binding a
    // wrong texture.
    const GUID parsed = guidStr.empty() ? GUID::Null() : GUID(guidStr);
    if (parsed.IsNull() || !GameEngine::EngineCore::GetInstance().IsInitialized())
        return parsed; // null sentinel, or headless/unit test with no registry

    auto& registry = GameEngine::EngineCore::GetInstance().GetAssetManager().GetRegistry();

    // Path 1 — redirect-chase the authored GUID; accept it if it still resolves to
    // a known asset (covers the no-flip case and renames via the redirect table).
    const GUID canonical = registry.ResolveGuid(parsed);
    {
        AssetMetadata meta{};
        if (registry.TryGetAssetMetadata(canonical, meta) && !meta.Path.empty())
            return canonical;
    }

    // Path 2 — the GUID is unknown (e.g. re-keyed by the derived-identity flip):
    // re-derive it from the authored source-relative path. Accept the result ONLY
    // if it resolves to a real asset: GetOrCreateAssetGUID returns a throwaway
    // GUID::Generate() for a path it can't place under a source (and a non-derived
    // source with no store entry), which must NOT replace the authored GUID.
    if (!pathStr.empty())
    {
        const GUID derived = registry.GetOrCreateAssetGUID(std::filesystem::path(pathStr));
        AssetMetadata meta{};
        if (!derived.IsNull() && registry.TryGetAssetMetadata(derived, meta) && !meta.Path.empty())
            return derived;
    }

    // Path 3 — degraded: keep the redirect-resolved authored GUID. Downstream
    // GetOrUpload caches a null handle and the slot keeps its bindless
    // default — identical to the pre-fix stale-GUID behaviour (no crash, no
    // scene-load failure).
    return canonical;
}

bool TextureService::AlphaIsUniformlyOpaque(const GUID& textureGuid)
{
    if (textureGuid.IsNull())
        return false;

    uint32_t epoch = 0;
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        epoch = m_TextureEpochByGuid[textureGuid];
    }
    {
        std::lock_guard lock(m_AlphaOpacityMutex);
        if (auto it = m_AlphaOpacityCache.find(textureGuid);
            it != m_AlphaOpacityCache.end() && it->second.Epoch == epoch)
            return it->second.UniformlyOpaque;
    }

    auto& am = GameEngine::EngineCore::GetInstance().GetAssetManager();
    AssetMetadata meta{};
    if (!am.GetRegistry().TryGetAssetMetadata(textureGuid, meta) || meta.Path.empty())
        return false;
    std::filesystem::path path = meta.Path;
    if (path.is_relative())
        path = am.ResolveAssetPath(path);
    if (path.empty())
        return false;

    bool uniformlyOpaque = false;
    // Header tier first: a container with no alpha channel at all samples alpha 1 by construction,
    // which answers the question without paying a decode.
    if (ProbeTextureFileAlpha(path) == TextureAlphaContent::NoAlphaSource)
    {
        uniformlyOpaque = true;
    }
    else
    {
        const TextureAlphaProbeResult probe = ProbeTextureMinAlphaFromFile(path);
        // Deferred is a property of the MOMENT, not of the file — the decode cap was full at this
        // instant. Caching it would freeze one moment of contention into a permanent "has alpha"
        // for a texture that will probe fine, so this call keeps the alpha path and leaves the
        // cache alone; the next frame's extraction re-probes.
        if (probe.Status == TextureAlphaProbeStatus::Deferred)
            return false;
        uniformlyOpaque =
            probe.Status == TextureAlphaProbeStatus::Answered && probe.MinAlpha == 255u;
    }

    // Once per texture per load epoch (this is the cache-miss path), so the verdict behind a
    // consumer skipping its alpha path is auditable from the log alone — the decision leaves no
    // other artifact to inspect.
    Logger::Log::Info("Texture alpha probe '{}': {}", path.string(),
                      uniformlyOpaque ? "uniformly opaque — alpha path can be skipped"
                                      : "carries alpha — alpha path kept");

    std::lock_guard lock(m_AlphaOpacityMutex);
    m_AlphaOpacityCache[textureGuid] = AlphaOpacityEntry{epoch, uniformlyOpaque};
    return uniformlyOpaque;
}

// The CPU half of a texture upload. Exactly one of Container and MipChain carries the texels.
struct TextureService::PreparedTextureUpload
{
    enum class Outcome
    {
        Ready,  // upload it
        Failed, // not uploaded: Failure says why, in the one error line of PublishFailedUpload
    };
    Outcome Result = Outcome::Failed;
    std::string Failure = kNoPixelsFailure;
    std::filesystem::path Path;
    SharedPtr<TextureAsset> Container;          // uploads its own mip chain (StageContainerMipChain)
    std::vector<TextureCookMipLevel> MipChain;  // raw levels, RGBA8 or RGBA32F
    Rendering::TextureFormat Format = Rendering::TextureFormat::RGBA8_UNORM;
    // The asset's color space with the per-asset override applied. Carried here rather than
    // written back to the asset, which may be the AssetManager's shared instance.
    TextureColorSpace ColorSpace = TextureColorSpace::Unknown;
    uint32_t Width = 0;
    uint32_t Height = 0;
    double LoadMs = 0.0;
    double MipMs = 0.0;
    std::thread::id PreparedOn; // reported in the upload log: which thread did the decode
    // Log the upload's timing (GetOrUpload, the texture assign); a scene's textures stay quiet.
    bool LogTiming = false;
};

Rendering::TextureHandle TextureService::GetOrUpload(const GUID& textureGuid)
{
    return GetOrUploadEntry(textureGuid).Texture;
}

bool TextureService::IsUploadPending(const GUID& textureGuid) const
{
    // GetOrUploadEntry caches every result, a failure too, except a scheduled upload.
    return !textureGuid.IsNull() && m_Device && !m_TextureGPUCache.Contains(textureGuid);
}

TextureGPUCache::Entry TextureService::GetOrUploadEntry(const GUID& textureGuid)
{
    if (textureGuid.IsNull() || !m_Device)
        return {};

    if (TextureGPUCache::Entry cached; m_TextureGPUCache.TryGet(textureGuid, cached))
        return cached;

    // Resolve GUID to an asset path and load.
    auto& am = GameEngine::EngineCore::GetInstance().GetAssetManager();
    AssetMetadata meta{};
    if (!am.GetRegistry().TryGetAssetMetadata(textureGuid, meta) || meta.Path.empty())
    {
        static std::mutex s_FailedTextureLogMutex;
        static FastHashSet<GUID> s_LoggedFailedTextureGuids;
        bool shouldLog = false;
        {
            std::lock_guard lock(s_FailedTextureLogMutex);
            shouldLog = s_LoggedFailedTextureGuids.insert(textureGuid).second;
        }
        if (shouldLog)
        {
            Logger::Log::Warning("GetOrUpload: no metadata for GUID {}", textureGuid.ToString());
        }
        // Negative entry: stop this GUID re-resolving every frame.
        return m_TextureGPUCache.PublishOrAdopt(textureGuid, TextureGPUCache::Entry{});
    }

    // A cook source is loaded by the AssetManager (adopt or cook, on a worker) and uploaded by
    // FlushPendingUploads; until then the caller gets no texture and samples its default, as a
    // material slot does, and asks again next frame.
    if (LoadsThroughTextureCook(meta.Path))
    {
        ScheduleMaterialTextureLoad(textureGuid, GUID::Null(), StringId{});
        return {};
    }

    // Synchronous: the CPU half runs on this thread. The asynchronous paths run the same
    // PrepareUpload on a worker and leave only SubmitPreparedUpload to the render thread.
    const std::shared_ptr<const PreparedTextureUpload> prepared =
        PrepareUpload(textureGuid, nullptr, nullptr, /*logTiming=*/true);
    return SubmitPreparedUpload(textureGuid, *prepared);
}

std::shared_ptr<const TextureService::PreparedTextureUpload> TextureService::PrepareUpload(
    const GUID& textureGuid, SharedPtr<TextureAsset> resident, const std::atomic<bool>* cancel, bool logTiming)
{
    using Clock = std::chrono::high_resolution_clock;
    const auto cancelled = [cancel] { return cancel && cancel->load(std::memory_order_relaxed); };
    auto prepared = std::make_shared<PreparedTextureUpload>();
    prepared->PreparedOn = std::this_thread::get_id();
    prepared->LogTiming = logTiming;
    using Outcome = PreparedTextureUpload::Outcome;

    AssetMetadata meta{};
    const bool haveMeta = GameEngine::EngineCore::GetInstance().GetAssetManager().GetRegistry()
                              .TryGetAssetMetadata(textureGuid, meta) &&
                          !meta.Path.empty();
    if (haveMeta)
        prepared->Path = meta.Path;
    TextureCookSettings cookSettings;
    if (haveMeta && !ResolveTextureCookSettings(meta.Path, cookSettings, prepared->Failure))
        return prepared; // Failed

    const auto tLoad = Clock::now();
    SharedPtr<TextureAsset> texAsset = std::move(resident);
    if (!texAsset)
    {
        if (!haveMeta)
        {
            prepared->Failure = "it has no asset record";
            return prepared; // Failed
        }
        // Only a texture the import cook does not read (DDS, KTX2, SVG), or any texture when no
        // engine runs, loads an instance of its own here: a cook source goes through the
        // AssetManager (LoadsThroughTextureCook).
        texAsset = MakeShared<TextureAsset>(textureGuid, meta.Path);
        if (!texAsset->Load())
        {
            prepared->Failure = "its file does not load";
            return prepared; // Failed
        }
    }
    if (cancelled())
        return nullptr;
    // The per-asset color-space override (AssetDatabase metadata) over the extension guess.
    const TextureColorSpace colorSpace =
        haveMeta ? ResolveTextureColorSpace(meta.Path, texAsset->GetColorSpace()) : texAsset->GetColorSpace();
    prepared->ColorSpace = colorSpace;
    prepared->LoadMs = std::chrono::duration<double, std::milli>(Clock::now() - tLoad).count();

    const uint32_t w = texAsset->GetWidth();
    const uint32_t h = texAsset->GetHeight();
    const uint32_t channels = texAsset->GetChannels();
    const uint8_t* pixels = texAsset->GetPixelData();
    if (!pixels || w == 0 || h == 0)
        return prepared; // Failed
    prepared->Width = w;
    prepared->Height = h;

    // Container-driven textures (KTX2: BC7 or pre-mipped RGBA8) upload their authored mip chain
    // directly; everything else is expanded and mipped below.
    if (UsesContainerUpload(*texAsset, prepared->Path))
    {
        prepared->Container = std::move(texAsset);
        prepared->Result = Outcome::Ready;
        return prepared;
    }

    const bool isFloatTexture =
        texAsset->GetFormat() == GameEngine::TextureFormat::R32F ||
        texAsset->GetFormat() == GameEngine::TextureFormat::RG32F ||
        texAsset->GetFormat() == GameEngine::TextureFormat::RGB32F ||
        texAsset->GetFormat() == GameEngine::TextureFormat::RGBA32F;
    prepared->Format = isFloatTexture
        ? Rendering::TextureFormat::R32G32B32A32_FLOAT
        : ((colorSpace == TextureColorSpace::SRGB) ? Rendering::TextureFormat::RGBA8_SRGB
                                                                    : Rendering::TextureFormat::RGBA8_UNORM);

    // Level 0 in RGBA: a source with fewer than 4 channels is expanded.
    TextureCookMipLevel level0;
    level0.Width = w;
    level0.Height = h;
    const size_t texels = static_cast<size_t>(w) * h;
    if (isFloatTexture)
    {
        const auto* src = reinterpret_cast<const float*>(pixels);
        std::vector<float> expandedFloat(texels * 4);
        for (size_t i = 0; i < texels; ++i)
        {
            expandedFloat[i * 4 + 0] = (channels > 0) ? src[i * channels + 0] : 1.0f;
            expandedFloat[i * 4 + 1] = (channels > 1) ? src[i * channels + 1] : 1.0f;
            expandedFloat[i * 4 + 2] = (channels > 2) ? src[i * channels + 2] : 1.0f;
            expandedFloat[i * 4 + 3] = (channels > 3) ? src[i * channels + 3] : 1.0f;
        }
        const auto* bytes = reinterpret_cast<const uint8_t*>(expandedFloat.data());
        level0.Bytes.assign(bytes, bytes + texels * 4 * sizeof(float));
    }
    else if (channels < 4)
    {
        std::vector<uint8_t> expanded;
        ExpandRawLdrToRgba(pixels, texels, channels, cookSettings.PreserveAlphaCoverage, expanded);
        level0.Bytes = std::move(expanded);
    }
    else
    {
        level0.Bytes.assign(pixels, pixels + texels * 4);
    }

    // Apply the per-asset channel swizzle (AssetDatabase metadata) to the RGBA8 levels (not float).
    char swz[4];
    if (!isFloatTexture && haveMeta && ResolveTextureSwizzle(meta.Path, swz))
        ApplyTextureSwizzleRGBA8(level0.Bytes.data(), texels, swz);
    if (cancelled())
        return nullptr;

    // Mip chain for the raw-decode path (texture-tiling S1): a raw upload must still minify
    // through trilinear levels, or its surface aliases at distance. Built by the COOK's builder
    // under the SAME per-asset settings, so this upload is byte-comparable with the cooked
    // artifact that later replaces it (level count, filters, normal renormalization).
    const auto tMip = Clock::now();
    prepared->MipChain.push_back(std::move(level0));
    const bool srgbChain = !isFloatTexture && colorSpace == TextureColorSpace::SRGB;
    std::string mipError;
    if (!BuildTextureCookMipChain(prepared->MipChain, ComputeTextureCookMipCount(w, h, cookSettings),
                                  isFloatTexture, srgbChain, cookSettings, &mipError))
    {
        if (cookSettings.PreserveAlphaCoverage)
        {
            prepared->MipChain.clear();
            prepared->Failure = "alpha coverage mip build failed: " + mipError;
            return prepared; // Failed
        }
        // No resampler compiled in, or a downsample failed: single-mip upload.
        prepared->MipChain.resize(1);
    }
    prepared->MipMs = std::chrono::duration<double, std::milli>(Clock::now() - tMip).count();
    prepared->Result = Outcome::Ready;
    return prepared;
}

TextureGPUCache::Entry TextureService::SubmitPreparedUpload(const GUID& textureGuid,
                                                            const PreparedTextureUpload& prepared)
{
    using Clock = std::chrono::high_resolution_clock;
    using Outcome = PreparedTextureUpload::Outcome;
    if (prepared.Result == Outcome::Failed)
        return PublishFailedUpload(textureGuid, prepared.Path, prepared.Failure.c_str());
    if (!m_Device)
        return {};

    const auto tUpload = Clock::now();
    std::vector<Rendering::StagedTextureUpload> batch;
    const char* refusal = kDeviceRefusal;
    const TextureGPUCache::Entry uploaded = StagePreparedUpload(prepared, batch, refusal);
    if (!uploaded.Texture.IsValid())
        return PublishFailedUpload(textureGuid, prepared.Path, refusal);
    if (!SubmitOrDiscardStagedUploads(*m_Device, batch))
        return PublishFailedUpload(textureGuid, prepared.Path, kNoCommandListRefusal);
    LogUploadTiming(prepared, "upload", std::chrono::duration<double, std::milli>(Clock::now() - tUpload).count());
    return PublishUploadedEntry(textureGuid, uploaded);
}

TextureGPUCache::Entry TextureService::StagePreparedUpload(const PreparedTextureUpload& prepared,
                                                           std::vector<Rendering::StagedTextureUpload>& batch,
                                                           const char*& refusal)
{
    std::optional<Rendering::StagedTextureUpload> texture;
    std::optional<Rendering::StagedTextureUpload> companion;
    if (prepared.Container)
    {
        texture = StageContainerMipChain(*m_Device, *prepared.Container, prepared.Path, prepared.ColorSpace,
                                         "MaterialTexture", refusal);
        // A refused companion is not a refused texture: the texture uploads without it.
        const TextureAsset* variance = prepared.Container->GetNormalVarianceCompanion();
        const char* companionRefusal = nullptr;
        if (texture && variance)
            companion = StageContainerMipChain(*m_Device, *variance, prepared.Path, TextureColorSpace::Linear,
                                               "NormalVarianceCompanion", companionRefusal);
    }
    else
    {
        std::vector<Rendering::TextureMipUploadEntry> levels(prepared.MipChain.size());
        for (size_t i = 0; i < prepared.MipChain.size(); ++i)
            levels[i] = {prepared.MipChain[i].Bytes.data(), prepared.MipChain[i].Bytes.size(),
                         prepared.MipChain[i].Width, prepared.MipChain[i].Height};
        texture = StageMipChain(*m_Device, prepared.Format, levels, "MaterialTexture", refusal);
    }
    if (!texture)
        return {};
    batch.push_back(*texture);
    if (companion)
        batch.push_back(*companion);
    return {texture->Texture, companion ? companion->Texture : Rendering::TextureHandle{}};
}

void TextureService::LogUploadTiming(const PreparedTextureUpload& prepared, const char* step, double stepMs) const
{
    if (!prepared.LogTiming)
        return;
    const char* preparedWhere = prepared.PreparedOn == m_RenderThreadId ? "render thread" : "worker";
    if (prepared.Container)
        Logger::Log::Info("[ModelLoad]     Texture '{}' {}x{} ({} mips{}): load {:.1f}ms on the {}, {} {:.1f}ms",
                          prepared.Path.filename().string(), prepared.Width, prepared.Height,
                          prepared.Container->GetMipmapLevels(), prepared.Container->IsBlockCompressed() ? ", BC" : "",
                          prepared.LoadMs, preparedWhere, step, stepMs);
    else
        Logger::Log::Info(
            "[ModelLoad]     Texture '{}' {}x{} ({} mips, raw): load {:.1f}ms and mip {:.1f}ms on the {}, {} {:.1f}ms",
            prepared.Path.filename().string(), prepared.Width, prepared.Height, prepared.MipChain.size(),
            prepared.LoadMs, prepared.MipMs, preparedWhere, step, stepMs);
}

TextureGPUCache::Entry TextureService::PublishFailedUpload(const GUID& textureGuid, const std::filesystem::path& path,
                                                           const char* reason)
{
    Logger::Log::Error("TextureService: texture {} '{}' not uploaded: {}", textureGuid.ToString(), path.string(),
                       reason);
    return m_TextureGPUCache.PublishOrAdopt(textureGuid, TextureGPUCache::Entry{});
}

TextureGPUCache::Entry TextureService::PublishUploadedEntry(const GUID& textureGuid,
                                                            const TextureGPUCache::Entry& uploaded)
{
    // Another extraction worker may have published this GUID while this thread was preparing and
    // uploading outside the lock; adopt its entry and retire the duplicate rather than orphaning
    // a texture callers already hold.
    const TextureGPUCache::Entry published = m_TextureGPUCache.PublishOrAdopt(textureGuid, uploaded);
    if (published != uploaded)
    {
        ParkDuplicateTexture(uploaded.Texture);
        ParkDuplicateTexture(uploaded.NormalVarianceCompanion);
    }
    return published;
}

void TextureService::ParkDuplicateTexture(Rendering::TextureHandle texture)
{
    if (!texture.IsValid())
        return;
    std::lock_guard lock(m_BindlessMutex);
    m_PendingGpuDiscards.push_back({Rendering::kInvalidBindlessTexture, {}, {}, texture});
}

void TextureService::RetireCacheEntry(const TextureGPUCache::Entry& entry)
{
    for (const Rendering::TextureHandle texture : {entry.Texture, entry.NormalVarianceCompanion})
    {
        if (!texture.IsValid())
            continue;
        InvalidateBindless(texture);
        if (m_Device)
            m_Device->DestroyTexture(texture);
    }
}

void TextureService::ScheduleMaterialTextureLoad(const GUID& texGuid, const GUID& matGuid, StringId slotName)
{
    if (texGuid.IsNull())
        return;

    auto& engine = GameEngine::EngineCore::GetInstance();
    if (!engine.IsInitialized())
        return;
    auto& am = engine.GetAssetManager();

    // matGuid.IsNull() is the "just re-trigger the load" path used by
    // Evict after it's already pushed real bind entries
    // onto m_PendingTextureBinds. We skip the bind push to avoid leaving a
    // phantom (null, {}, texGuid) entry in the queue.
    const bool reTriggerOnly = matGuid.IsNull();
    uint32_t capturedEpoch = 0;
    bool needsLoad = false;
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        if (!reTriggerOnly)
            m_PendingTextureBinds.push_back({matGuid, slotName, texGuid});
        capturedEpoch = m_TextureEpochByGuid[texGuid];

        // Dedupe: many materials referencing the same texture share one load.
        if (m_TextureLoadsKicked.insert(texGuid).second)
            needsLoad = true;
    }

    if (!needsLoad)
        return;

    // Pass `this` raw — RenderServices outlives async loads (the engine owns
    // it, and Shutdown unsubscribes/joins before destruction). The captured
    // epoch protects against hot-reload races; the cache check inside the
    // callback's mutex protects against any duplicate uploads.
    AssetLoadHandle handle = am.LoadAsset(texGuid,
        [this, texGuid, capturedEpoch](Result<SharedPtr<Asset>, AssetError> r)
        {
            const bool ok = r.IsOk() && r.Value() != nullptr;
            if (!ok)
            {
                Logger::Log::Warning("[TexLoad] callback FAILED tex={} err={}",
                                     texGuid.ToCompactString(),
                                     r.IsOk() ? "asset null" : ToString(r.Error()));
            }
            // Worker thread: defer the upload to FlushPendingUploads, which prepares it on the
            // render thread. The asset is the AssetManager's shared instance, whose payload a reload
            // swaps in place on the main thread, so it is read only there.
            std::lock_guard lock(m_PendingTexturesMutex);
            m_TextureLoadsKicked.erase(texGuid);
            // A texture that cannot load is cached as no texture, as a failed synchronous upload
            // is, so GetOrUpload stops re-requesting it every frame; an edit of the file evicts
            // the entry. A withdrawn load (Evict, shutdown) is not a verdict on the texture, and
            // neither is one an Evict has superseded since it was scheduled.
            if (!ok && !(r.IsErr() && r.Error() == AssetError::Cancelled) &&
                m_TextureEpochByGuid[texGuid] == capturedEpoch)
                m_TextureGPUCache.PublishOrAdopt(texGuid, TextureGPUCache::Entry{});
            if (!ok)
            {
                // Drop the corresponding load handle and pending bind entries
                // so we don't keep stillPending growing forever. Without this
                // a missing/broken texture file leaves IsMaterialTextureBindingComplete
                // permanently false for every material referencing it. Also
                // drop the tracking maps so future eviction sweeps don't keep
                // re-triggering known-broken loads.
                m_TextureLoadHandles.erase(texGuid);
                m_PendingTextureBinds.erase(
                    std::remove_if(m_PendingTextureBinds.begin(), m_PendingTextureBinds.end(),
                        [&](const PendingTextureBind& b) { return b.TextureGuid == texGuid; }),
                    m_PendingTextureBinds.end());
                UntrackTextureFromAllMaterialsLocked(texGuid);
                return;
            }
            m_PendingGpuUploads.push_back({texGuid, std::move(r.Value()), capturedEpoch});
        });

    // The handle is retained so teardown and eviction can withdraw the request
    // (Cancel) before our callback runs into state they are clearing.
    //
    // Race: the worker callback can fire and erase texGuid from
    // m_TextureLoadsKicked between LoadAsset returning and us reaching this
    // store. The kicked-flag presence indicates an outstanding load for this
    // GUID (ours, or a later overlapping schedule). If our specific callback
    // already fired, storing this handle would orphan it until the next
    // eviction — gate the insert on the flag still being present.
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        if (m_TextureLoadsKicked.find(texGuid) != m_TextureLoadsKicked.end())
            m_TextureLoadHandles[texGuid] = std::move(handle);
    }
}

void TextureService::ScheduleTextureUploadJob(const GUID& texGuid, const GUID& matGuid, StringId slotName)
{
    if (texGuid.IsNull())
        return;
    auto& engine = GameEngine::EngineCore::GetInstance();
    if (!engine.IsInitialized())
        return;
    // A cook source takes the AssetManager load, which cooks on a miss, so an assigned texture
    // converges on its cooked artifact like a registered one.
    if (AssetMetadata meta{}; engine.GetAssetManager().GetRegistry().TryGetAssetMetadata(texGuid, meta) &&
                              LoadsThroughTextureCook(meta.Path))
    {
        ScheduleMaterialTextureLoad(texGuid, matGuid, slotName);
        return;
    }

    // A texture the AssetManager holds is queued for the drain, which prepares it on the render
    // thread as an AssetManager load's is: that instance is shared, and a reload swaps its payload
    // in place on the main thread. It is normally a cooked container, so that costs milliseconds.
    SharedPtr<Asset> resident = engine.GetAssetManager().GetAsset(texGuid);
    if (!std::dynamic_pointer_cast<TextureAsset>(resident))
        resident.reset();

    uint32_t epoch = 0;
    std::shared_ptr<std::atomic<bool>> cancel;
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        if (m_UploadJobsStopped)
            return;
        if (!matGuid.IsNull())
            m_PendingTextureBinds.push_back({matGuid, slotName, texGuid});
        epoch = m_TextureEpochByGuid[texGuid];
        if (resident)
        {
            m_PendingGpuUploads.push_back({texGuid, std::move(resident), epoch, nullptr, /*LogTiming=*/true});
            return;
        }
        // One load per texture: a job or an AssetManager load already in flight lands the
        // upload that this bind waits on.
        if (!m_TextureLoadsKicked.insert(texGuid).second)
            return;
        cancel = std::make_shared<std::atomic<bool>>(false);
        m_UploadJobCancels[texGuid] = cancel;
        m_UploadJobCounter.Add(1);
        m_UploadJobsEverSubmitted = true;
    }

    // The job loads its own instance, adopting a cooked artifact or decoding. `this` is safe in
    // it: DrainUploadJobs (Shutdown, destructor) waits for the counter.
    engine.GetJobSystem().EnqueueWork([this, texGuid, epoch, cancel]()
                                      { RunTextureUploadJob(texGuid, epoch, cancel); });
}

void TextureService::RunTextureUploadJob(const GUID& texGuid, uint32_t epoch,
                                         const std::shared_ptr<std::atomic<bool>>& cancel)
{
    // Releases the counter on every exit, an exception included, after the last use of `this`.
    const CounterRelease release{m_UploadJobCounter};

    std::shared_ptr<const PreparedTextureUpload> prepared;
    if (!cancel->load(std::memory_order_relaxed))
    {
        try
        {
            prepared = PrepareUpload(texGuid, nullptr, cancel.get(), /*logTiming=*/true);
        }
        catch (const std::exception& error)
        {
            // An allocation the size of an 8K float texture can fail. The texture then fails as one
            // with no pixels does, rather than loading forever.
            auto failed = std::make_shared<PreparedTextureUpload>();
            failed->Result = PreparedTextureUpload::Outcome::Failed;
            failed->Failure = std::string("preparing it failed: ") + error.what();
            prepared = std::move(failed);
        }
    }

    CompleteUploadJob(texGuid, epoch, cancel, std::move(prepared));
}

void TextureService::CompleteUploadJob(const GUID& texGuid, uint32_t epoch,
                                       const std::shared_ptr<std::atomic<bool>>& cancel,
                                       std::shared_ptr<const PreparedTextureUpload> prepared)
{
    std::lock_guard lock(m_PendingTexturesMutex);
    if (auto it = m_UploadJobCancels.find(texGuid); it != m_UploadJobCancels.end() && it->second == cancel)
    {
        m_UploadJobCancels.erase(it);
        m_TextureLoadsKicked.erase(texGuid);
    }
    // Cancelled (Evict, CancelPendingLoads, Shutdown): whoever cancelled owns what follows.
    if (cancel->load(std::memory_order_relaxed) || !prepared)
        return;
    // Ready or failed, the drain publishes it, under the epoch it was scheduled under: an Evict
    // since then makes the drain discard it.
    m_PendingGpuUploads.push_back({texGuid, nullptr, epoch, std::move(prepared)});
}

void TextureService::DrainUploadJobs()
{
    bool everSubmitted = false;
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        m_UploadJobsStopped = true;
        for (auto& [guid, cancel] : m_UploadJobCancels)
            cancel->store(true, std::memory_order_relaxed);
        everSubmitted = m_UploadJobsEverSubmitted;
    }
    // Never touch the engine when no job ever ran (bare render-services hosts and tests). Once
    // one did, the pool exists and outlives this service (engine teardown destroys it last).
    if (!everSubmitted)
        return;
    // The pool's Wait is the join point: a bare IsZero() read does not wait for the last job's
    // Decrement to leave the counter's lock, and the counter is destroyed right after this.
    GameEngine::EngineCore::GetInstance().GetJobSystem().Wait(m_UploadJobCounter);
    // Drained, and no job can start once m_UploadJobsStopped is set: a later drain (the
    // destructor's, after Shutdown's) returns above without touching the engine, whose job system
    // may already be gone.
    std::lock_guard lock(m_PendingTexturesMutex);
    m_UploadJobsEverSubmitted = false;
}

void TextureService::FlushPendingUploads()
{
    if (!m_Device)
        return;

    // The uploads below wait while the device is not Healthy. Their queues keep the work,
    // and the first flush on a Healthy device submits it.
    const bool takesUploads = DeviceTakesNewUploads(*m_Device);

    // Drain re-upload requests (e.g. texture import-setting edits from the
    // inspector) here, on the render thread — a safe point for GPU texture work.
    // HotSwapTexture uploads the new texture and repoints material bindings before
    // destroying the old, so the change applies with no default-texture flicker.
    // Copy under the lock, then swap without holding it. Done before the early-out
    // below so a reupload-only frame still runs.
    if (takesUploads)
    {
        std::vector<GUID> reupload;
        {
            std::lock_guard lock(m_PendingTexturesMutex);
            reupload.swap(m_PendingTextureReupload);
        }
        for (const GUID& g : reupload)
            HotSwapTexture(g);
    }

    // Retire duplicates left by concurrent registrations (GetBindlessIndex /
    // GetSampler / GetOrUpload). Those entry points run on ECS extraction workers
    // and — under GE_PARALLEL_RECORD — render-graph record workers; the losers
    // are retired here, on the render thread, because bindless slot parking
    // (DestroyBindlessTexture) reasons in frame boundaries and must stay ordered
    // with this frame's binding updates. The paired IDevice destroys ride along:
    // they defer through mutex-protected queues either way, but retiring the
    // whole discard on one thread keeps slot, view, sampler and texture in one
    // ordered batch. Ahead of the early-out below so a bind-idle frame still
    // drains.
    assert(std::this_thread::get_id() == m_RenderThreadId &&
           "TextureService discard drain reached from a non-render thread");
    {
        std::vector<PendingGpuDiscard> discards;
        {
            std::lock_guard lock(m_BindlessMutex);
            discards.swap(m_PendingGpuDiscards);
        }
        for (const auto& d : discards)
        {
            if (d.Bindless != Rendering::kInvalidBindlessTexture && m_Bindless)
                m_Bindless->DestroyBindlessTexture(d.Bindless);
            if (d.View.IsValid())
                m_Device->DestroyTextureView(d.View);
            if (d.Sampler.IsValid())
                m_Device->DestroySampler(d.Sampler);
            if (d.Texture.IsValid())
                m_Device->DestroyTexture(d.Texture);
        }
    }

    if (!takesUploads)
        return;

    m_CpuTextureSources->Flush(*m_Device);

    // Snapshot worker-touched state under the mutex once. Drop completed
    // upload handles in a small batch instead of re-locking per-iteration.
    std::vector<PendingGpuUpload> uploads;
    std::vector<std::pair<GUID, uint32_t>> uploadEpochs;
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        if (m_PendingGpuUploads.empty() && m_PendingTextureBinds.empty())
            return;
        uploads = std::move(m_PendingGpuUploads);
        uploadEpochs.reserve(uploads.size());
        for (const auto& u : uploads)
            uploadEpochs.emplace_back(u.TextureGuid, m_TextureEpochByGuid[u.TextureGuid]);
    }

    // The flush's uploads, staged for one command list, and what each publishes after the submit.
    struct StagedFlushUpload
    {
        GUID TextureGuid;
        TextureGPUCache::Entry Uploaded;
        std::shared_ptr<const PreparedTextureUpload> Prepared;
        double StageMs = 0.0;
    };
    using Clock = std::chrono::high_resolution_clock;
    std::vector<Rendering::StagedTextureUpload> batch;
    std::vector<StagedFlushUpload> staged;

    for (size_t i = 0; i < uploads.size(); ++i)
    {
        auto& upload = uploads[i];

        // Stale-load guard: an Evict between schedule and
        // flush bumped m_TextureEpochByGuid[guid]. If our captured epoch no
        // longer matches the snapshot taken above, the loaded bytes belong
        // to a superseded version and must not be installed into the cache.
        const uint32_t currentEpoch = uploadEpochs[i].second;
        if (upload.Epoch != currentEpoch)
        {
            Logger::Log::Debug("Discarded stale texture load for {} (epoch {} != current {})",
                               upload.TextureGuid.ToString(), upload.Epoch, currentEpoch);
            continue;
        }

        // Idempotency: a hot-reload re-upload path may have already populated
        // the cache for this GUID since we drained the queue, or this flush
        // already stages it.
        if (m_TextureGPUCache.Contains(upload.TextureGuid) ||
            std::any_of(staged.begin(), staged.end(),
                        [&](const StagedFlushUpload& source) { return source.TextureGuid == upload.TextureGuid; }))
            continue;

        // The CPU half ran on the loading worker (or an upload job); a queued load without it
        // runs it here. Either way this thread only stages the upload.
        std::shared_ptr<const PreparedTextureUpload> prepared = upload.Prepared;
        if (!prepared)
        {
            SharedPtr<TextureAsset> texAsset = std::dynamic_pointer_cast<TextureAsset>(upload.TextureAsset);
            if (!texAsset)
            {
                PublishFailedUpload(upload.TextureGuid,
                                    upload.TextureAsset ? upload.TextureAsset->GetPath() : std::filesystem::path{},
                                    "its asset is not a texture");
                continue;
            }
            prepared = PrepareUpload(upload.TextureGuid, std::move(texAsset), nullptr, upload.LogTiming);
        }
        else if (AssetMetadata texMeta{};
                 GameEngine::EngineCore::GetInstance().GetAssetManager().GetRegistry()
                     .TryGetAssetMetadata(upload.TextureGuid, texMeta) &&
                 !texMeta.Path.empty())
        {
            // The import settings may have turned invalid after the worker prepared: the texture
            // then fails, even with its bytes ready.
            std::string failure;
            if (TextureCookSettings settings; !ResolveTextureCookSettings(texMeta.Path, settings, failure))
            {
                PublishFailedUpload(upload.TextureGuid, texMeta.Path, failure.c_str());
                continue;
            }
        }
        // Null only when cancelled, and this flush gives no cancel flag.
        if (!prepared || prepared->Result != PreparedTextureUpload::Outcome::Ready)
        {
            PublishFailedUpload(upload.TextureGuid, prepared ? prepared->Path : std::filesystem::path{},
                                prepared ? prepared->Failure.c_str() : kNoPixelsFailure);
            continue;
        }
        const auto tStage = Clock::now();
        const char* refusal = kDeviceRefusal;
        const TextureGPUCache::Entry uploaded = StagePreparedUpload(*prepared, batch, refusal);
        if (!uploaded.Texture.IsValid())
        {
            PublishFailedUpload(upload.TextureGuid, prepared->Path, refusal);
            continue;
        }
        staged.push_back({upload.TextureGuid, uploaded, std::move(prepared),
                          std::chrono::duration<double, std::milli>(Clock::now() - tStage).count()});
    }

    // One command list copies every texture of this flush, submitted once. Each texture is
    // published after the submit, before the bind pass below picks it up.
    if (SubmitOrDiscardStagedUploads(*m_Device, batch))
    {
        for (const StagedFlushUpload& upload : staged)
        {
            LogUploadTiming(*upload.Prepared, "stage", upload.StageMs);
            PublishUploadedEntry(upload.TextureGuid, upload.Uploaded);
        }
    }
    else
    {
        for (const StagedFlushUpload& upload : staged)
            PublishFailedUpload(upload.TextureGuid, upload.Prepared->Path, kNoCommandListRefusal);
    }

    // Drop the load handles whose uploads landed in the cache, and pull out
    // the (material, slot, textureHandle) tuples that are now bindable —
    // under the lock so worker callbacks pushing into m_PendingTextureBinds
    // see a consistent view.
    //
    // Bind work itself happens AFTER we release the lock: BindMaterialTexture
    // calls into GetBindlessIndex / m_BindlessCache and the descriptor
    // backend, which is render-thread state. Holding the queue mutex over
    // descriptor work would let a flurry of binds stall worker callbacks
    // even though they touch unrelated state.
    struct ResolvedBind
    {
        Material* Mat;
        StringId SlotName;
        TextureGPUCache::Entry Entry;
        GUID TexGuid;
        bool Embedded;
    };
    std::vector<ResolvedBind> resolved;
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        for (const auto& [guid, _epoch] : uploadEpochs)
        {
            if (m_TextureGPUCache.Contains(guid))
                m_TextureLoadHandles.erase(guid);
        }

        std::vector<PendingTextureBind> stillPending;
        stillPending.reserve(m_PendingTextureBinds.size());
        resolved.reserve(m_PendingTextureBinds.size());
        for (auto& bind : m_PendingTextureBinds)
        {
            TextureGPUCache::Entry bound{};
            if (!m_TextureGPUCache.TryGet(bind.TextureGuid, bound))
            {
                stillPending.push_back(bind);
                continue;
            }
            Material* mat = (*m_Materials).Find(bind.MaterialGuid);
            if (mat)
            {
                resolved.push_back({mat, bind.SlotName, bound, bind.TextureGuid, bind.Embedded});
                // Re-track in case eviction cleared this slot's ref while
                // we were waiting on the load. Idempotent on the steady-state
                // path (RegisterMaterialFromDocument already tracked).
                if (!bind.Embedded)
                    TrackMaterialTextureRefLocked(bind.MaterialGuid, bind.SlotName, bind.TextureGuid);
            }
        }
        m_PendingTextureBinds = std::move(stillPending);
    }

    for (const auto& r : resolved)
    {
        if (!r.Embedded)
            ApplyTextureFilterMeta(r.Mat, r.SlotName, r.TexGuid);
        BindCachedMaterialTexture(r.Mat, r.SlotName, r.Entry);
    }
}

void TextureService::Evict(const GUID& textureGuid)
{
    // An evicted texture loads anew: a load that failed before (an import setting since fixed)
    // is tried again rather than refused from the AssetManager's failure record.
    if (auto* assets = GameEngine::EngineCore::GetInstance().TryGetAssetManager())
        assets->ClearLoadSuppressed(textureGuid);

    // Bump the per-GUID load epoch FIRST. An AssetManager load whose result
    // hasn't been processed by FlushPendingUploads yet will be
    // discarded at flush time when the captured epoch no longer matches.
    // This is the key guard against the texture-load hot-reload race.
    //
    // Also collect the materials currently bound to this texture so we can
    // (a) reset their slot bindings to the bindless defaults before the GPU
    // handle is destroyed (otherwise samples from the parked bindless slot
    // read stale/garbage memory until the slot retires) and (b) re-queue
    // them onto m_PendingTextureBinds so FlushPendingUploads rebinds
    // once the new texture is uploaded.
    std::vector<std::pair<GUID, StringId>> affectedRefs;
    bool needsReload = false;
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        ++m_TextureEpochByGuid[textureGuid];
        // Drop any not-yet-uploaded entry for this GUID — bytes there are
        // pre-reload and would clobber the next live upload.
        m_PendingGpuUploads.erase(
            std::remove_if(m_PendingGpuUploads.begin(), m_PendingGpuUploads.end(),
                [&](const PendingGpuUpload& u) { return u.TextureGuid == textureGuid; }),
            m_PendingGpuUploads.end());
        m_TextureLoadsKicked.erase(textureGuid);
        // Nothing reloads an embedded image by its derived GUID: a bind waiting on it would wait forever.
        std::erase_if(m_PendingTextureBinds, [&](const PendingTextureBind& b)
                      { return b.Embedded && b.TextureGuid == textureGuid; });
        if (auto itJob = m_UploadJobCancels.find(textureGuid); itJob != m_UploadJobCancels.end())
        {
            itJob->second->store(true, std::memory_order_relaxed); // its result is pre-reload too
            m_UploadJobCancels.erase(itJob);
        }
        if (auto itLoad = m_TextureLoadHandles.find(textureGuid); itLoad != m_TextureLoadHandles.end())
        {
            itLoad->second.Cancel(); // pre-reload bytes must not land in the queues
            m_TextureLoadHandles.erase(itLoad);
        }

        auto reverseIt = m_TextureToMaterialBindings.find(textureGuid);
        if (reverseIt != m_TextureToMaterialBindings.end())
        {
            affectedRefs = reverseIt->second;
            // Re-queue the bind requests so the next FlushPendingUploads
            // picks them up. Dedup: only push if there isn't already a pending
            // bind for this (material, slot, texGuid).
            for (const auto& [matGuid, slotName] : affectedRefs)
            {
                auto existing = std::find_if(m_PendingTextureBinds.begin(), m_PendingTextureBinds.end(),
                    [&](const PendingTextureBind& b) {
                        return b.MaterialGuid == matGuid && b.SlotName == slotName && b.TextureGuid == textureGuid;
                    });
                if (existing == m_PendingTextureBinds.end())
                    m_PendingTextureBinds.push_back({matGuid, slotName, textureGuid});
            }
            needsReload = !affectedRefs.empty();
        }
    }

    // Clear stale per-material bindings outside the lock — touches the
    // material registry (render-thread only) and bindless cache via
    // SetBindlessTextureIndex (no lock needed). The slots stay assigned and
    // their rebinds are queued above, so they await the reload.
    for (const auto& [matGuid, slotName] : affectedRefs)
    {
        Material* mat = (*m_Materials).Find(matGuid);
        if (!mat) continue;
        BindAwaitedTexture(mat, slotName);
    }

    // RetireCacheEntry drops the bindless slots before the GPU resources go; otherwise the
    // slots dangle and the next bind through GetBindlessIndex returns stale descriptor data.
    if (TextureGPUCache::Entry entry{}; m_TextureGPUCache.Remove(textureGuid, entry))
        RetireCacheEntry(entry);

    // Re-trigger the async load so AssetManager re-reads the (now-updated)
    // texture file. The bind queue already holds entries from the loop above;
    // the load's completion lands a fresh PendingGpuUpload, and the next
    // FlushPendingUploads binds the new GPU texture into all the
    // affected materials.
    if (needsReload)
        ScheduleMaterialTextureLoad(textureGuid, GUID::Null(), StringId{});
}

void TextureService::RequestReupload(const GUID& textureGuid)
{
    if (textureGuid.IsNull())
        return;
    std::lock_guard lock(m_PendingTexturesMutex);
    if (std::find(m_PendingTextureReupload.begin(), m_PendingTextureReupload.end(), textureGuid)
        == m_PendingTextureReupload.end())
    {
        m_PendingTextureReupload.push_back(textureGuid);
    }
}

void TextureService::RequestRecook(const GUID& textureGuid, AssetLoadPriority priority)
{
    if (textureGuid.IsNull())
        return;
    // Kill switch: with GE_TEXTURE_COOK_DISABLE=1 the reload would run a full
    // async decode + evict + re-upload only for TryLoadViaCook to refuse the
    // cook anyway — skip the churn. Usage tagging stays (harmless meta,
    // forward-compatible when the switch is lifted).
    if (IsTextureCookDisabled())
        return;
    GameEngine::EngineCore::GetInstance().GetAssetManager().RequestAsyncReload(textureGuid, priority);
}

TextureGPUCache::Entry TextureService::UploadForHotSwap(const GUID& textureGuid)
{
    AssetMetadata meta{};
    auto& assets = GameEngine::EngineCore::GetInstance().GetAssetManager();
    if (!assets.GetRegistry().TryGetAssetMetadata(textureGuid, meta) || !LoadsThroughTextureCook(meta.Path))
        return GetOrUploadEntry(textureGuid);
    // A cook source is never decoded here: it re-uploads the AssetManager's resident instance
    // (its cooked container: no decode, no mip build) under the current color space. One that
    // is not resident (its load failed, or never ran) loads anew under the new settings and
    // lands through the drain.
    auto resident = std::dynamic_pointer_cast<TextureAsset>(assets.GetAsset(textureGuid));
    if (!resident || !resident->IsLoaded())
    {
        assets.ClearLoadSuppressed(textureGuid);
        ScheduleMaterialTextureLoad(textureGuid, GUID::Null(), StringId{});
        return {};
    }
    const std::shared_ptr<const PreparedTextureUpload> prepared =
        PrepareUpload(textureGuid, std::move(resident), nullptr, /*logTiming=*/false);
    return prepared ? SubmitPreparedUpload(textureGuid, *prepared) : TextureGPUCache::Entry{};
}

void TextureService::HotSwapTexture(const GUID& textureGuid)
{
    if (textureGuid.IsNull() || !m_Device)
        return;

    // Capture the currently-bound GPU texture WITHOUT destroying it, and drop the
    // cache entry so the re-upload below produces a fresh texture for this GUID.
    TextureGPUCache::Entry oldEntry{};
    m_TextureGPUCache.Remove(textureGuid, oldEntry);

    // Re-upload with the current metadata (color space + swizzle) into a new GPU
    // texture, re-cached under the same GUID.
    const TextureGPUCache::Entry newEntry = UploadForHotSwap(textureGuid);
    if (!newEntry.Texture.IsValid())
    {
        // Upload failed (missing/broken file) — keep the old binding intact.
        // Set, not PublishOrAdopt: the failed GetOrUpload cached a negative entry
        // that has to be overwritten.
        if (oldEntry.Texture.IsValid())
            m_TextureGPUCache.Set(textureGuid, oldEntry);
        return;
    }
    if (newEntry == oldEntry)
        return; // nothing changed

    const uint32_t newIdx = GetBindlessIndex(newEntry.Texture);

    // Snapshot the materials bound to this texture (the reverse map is guarded by
    // the pending mutex), then atomically repoint each slot to the new handle/index.
    // Until this point every material still samples the OLD texture, so there is no
    // default-texture gap.
    std::vector<std::pair<GUID, StringId>> refs;
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        if (auto rev = m_TextureToMaterialBindings.find(textureGuid); rev != m_TextureToMaterialBindings.end())
            refs = rev->second;
    }
    for (const auto& [matGuid, slotName] : refs)
    {
        if (Material* mat = (*m_Materials).Find(matGuid))
        {
            ApplyTextureFilterMeta(mat, slotName, textureGuid);
            ApplyMaterialSlotBinding(mat, slotName, newEntry, newIdx);
        }
    }

    // No material references the old textures now: free their bindless slots and
    // destroy them (the device defers the VkImage teardown past frames-in-flight,
    // same as Evict).
    RetireCacheEntry(oldEntry);
}

void TextureService::EvictCubeLut(const GUID& lutGuid)
{
    m_CubeLutWarnedFailureGuids.erase(lutGuid);
    for (auto it = m_CubeLutGpuCache.begin(); it != m_CubeLutGpuCache.end();)
    {
        if (it->first.AssetGuid != lutGuid)
        {
            ++it;
            continue;
        }

        CubeLutGpuBindingState lut = it->second;
        it = m_CubeLutGpuCache.erase(it);

        if (!m_Device)
            continue;
        if (lut.Lut3D.IsValid() && lut.Lut3D != m_IdentityLut3D)
            m_Device->DestroyTexture(lut.Lut3D);
        if (lut.Lut1DStrip.IsValid() && lut.Lut1DStrip != m_IdentityLut1DStrip)
            m_Device->DestroyTexture(lut.Lut1DStrip);
    }
}



void TextureService::ScheduleEmbeddedUploadJob(const GUID& derivedGuid, const GUID& matGuid, StringId slotName,
                                               std::span<const uint8> bytes, bool linear)
{
    auto& engine = GameEngine::EngineCore::GetInstance();
    if (!engine.IsInitialized())
        return;
    uint32_t epoch = 0;
    std::shared_ptr<std::atomic<bool>> cancel;
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        if (m_UploadJobsStopped)
            return;
        // This bind supersedes any earlier one for the slot that still waits on its load.
        std::erase_if(m_PendingTextureBinds, [&](const PendingTextureBind& b)
                      { return b.MaterialGuid == matGuid && b.SlotName == slotName; });
        m_PendingTextureBinds.push_back({matGuid, slotName, derivedGuid, /*Embedded=*/true});
        epoch = m_TextureEpochByGuid[derivedGuid];
        // One job per content key: every model that embeds the same bytes waits on it.
        if (!m_TextureLoadsKicked.insert(derivedGuid).second)
            return;
        cancel = std::make_shared<std::atomic<bool>>(false);
        m_UploadJobCancels[derivedGuid] = cancel;
        m_UploadJobCounter.Add(1);
        m_UploadJobsEverSubmitted = true;
    }
    // The job owns a copy of the bytes: the model can unload or reload while it runs. `this` is
    // safe in it: DrainUploadJobs (Shutdown, destructor) waits for the counter.
    engine.GetJobSystem().EnqueueWork(
        [this, derivedGuid, epoch, cancel, owned = Vector<uint8>(bytes.begin(), bytes.end()), linear]()
        { RunEmbeddedUploadJob(derivedGuid, epoch, cancel, owned, linear); });
}

void TextureService::RunEmbeddedUploadJob(const GUID& derivedGuid, uint32_t epoch,
                                          const std::shared_ptr<std::atomic<bool>>& cancel,
                                          const Vector<uint8>& bytes, bool linear)
{
    // Releases the counter on every exit, an exception included, after the last use of `this`.
    const CounterRelease release{m_UploadJobCounter};

    auto prepared = std::make_shared<PreparedTextureUpload>();
    if (!cancel->load(std::memory_order_relaxed))
    {
        try
        {
            PrepareEmbeddedUpload(bytes, linear, derivedGuid, *prepared);
        }
        catch (const std::exception& error)
        {
            prepared->MipChain.clear();
            prepared->Result = PreparedTextureUpload::Outcome::Failed;
            prepared->Failure = std::string("preparing its embedded image failed: ") + error.what();
        }
    }
    CompleteUploadJob(derivedGuid, epoch, cancel, std::move(prepared));
}

void TextureService::PrepareEmbeddedUpload(const Vector<uint8>& bytes, bool linear, const GUID& derivedGuid,
                                           PreparedTextureUpload& prepared)
{
    using Outcome = PreparedTextureUpload::Outcome;
    prepared.PreparedOn = std::this_thread::get_id();
    Image::Image8 decoded =
        Image::Decode8(bytes, "embedded image " + derivedGuid.ToString(), Image::DecodeChannels::Rgba);
    if (!decoded.Valid)
    {
        prepared.Result = Outcome::Failed;
        prepared.Failure = "its embedded image does not decode";
        return;
    }
    prepared.Width = decoded.Width;
    prepared.Height = decoded.Height;
    TextureCookMipLevel level0;
    level0.Width = decoded.Width;
    level0.Height = decoded.Height;
    level0.Bytes = std::move(decoded.Pixels);
    prepared.MipChain.push_back(std::move(level0));
    // An embedded image has no import settings: the cook defaults (full chain, no normal
    // renormalization, since `linear` also covers packed metallic-roughness data).
    const TextureCookSettings cookDefaults{};
    if (!BuildTextureCookMipChain(prepared.MipChain,
                                  ComputeTextureCookMipCount(prepared.Width, prepared.Height, cookDefaults),
                                  /*isFloat*/ false, /*srgb*/ !linear, cookDefaults, nullptr))
        prepared.MipChain.resize(1);
    prepared.Format = linear ? Rendering::TextureFormat::RGBA8_UNORM : Rendering::TextureFormat::RGBA8_SRGB;
    prepared.Result = Outcome::Ready;
}

void TextureService::TrackEmbeddedDerived(const GUID& modelGuid, const GUID& derivedGuid)
{
    // Render-thread only (like every embedded resolve/evict path): content
    // keying makes unrelated models read-modify-write the same refcount
    // bucket, so off-thread model resolution would need a mutex here first.
    auto& derivedList = m_DerivedTextureGuidsByParent[modelGuid];
    if (std::find(derivedList.begin(), derivedList.end(), derivedGuid) != derivedList.end())
        return;
    derivedList.push_back(derivedGuid);
    // Content-keyed entries are shared across models; count distinct parents so
    // ReloadEmbeddedForModel only destroys an entry with its last referencing model.
    ++m_EmbeddedContentRefs[derivedGuid];
}

void TextureService::ResolveEmbeddedTextures(
    Material* mat, const MaterialDocument& doc,
    const GUID& modelGuid, const Vector<EmbeddedImage>& embeddedImages)
{
    if (!mat)
        return;

    if (embeddedImages.empty())
    {
        const bool wantsEmbedded = std::any_of(doc.textures.begin(), doc.textures.end(),
                                               [](const auto& e) { return IsEmbeddedTextureRef(e.second); });
        if (wantsEmbedded)
        {
            Logger::Log::Warning(
                "ResolveEmbeddedTextures: material '{}' references embedded images but model has none",
                mat->GetName());
            for (const auto& [texName, texRef] : doc.textures)
            {
                if (IsEmbeddedTextureRef(texRef) && mat->ValidateDocumentTextureKey(texName))
                    BindAwaitedTexture(mat, HashStringId(texName));
            }
        }
        return;
    }

    for (const auto& [texName, texRef] : doc.textures)
    {
        if (!IsEmbeddedTextureRef(texRef))
            continue;

        // Same gate as the registration bind loop (which already warned for
        // this key — the report dedupes per material+key).
        if (!mat->ValidateDocumentTextureKey(texName))
            continue;
        // A reference this model cannot satisfy leaves the slot at its awaited
        // default, as a failed load does.
        const StringId slotId = HashStringId(texName);

        const auto indexStr = texRef.substr(kEmbeddedTexturePrefixLen);
        uint32_t imgIdx = 0;
        try
        {
            imgIdx = static_cast<uint32_t>(std::stoul(indexStr));
        }
        catch (const std::exception&)
        {
            Logger::Log::Warning("ResolveEmbeddedTextures: malformed index '{}' in slot '{}'",
                                 indexStr, texName);
            BindAwaitedTexture(mat, slotId);
            continue;
        }
        // Recorded whether or not the image binds, so the model's next reload
        // knows which image this slot takes.
        TrackEmbeddedSlot(mat->GetGuid(), modelGuid, slotId, imgIdx);
        if (!BindEmbeddedImage(mat, slotId, modelGuid, imgIdx, embeddedImages))
        {
            Logger::Log::Warning(
                "ResolveEmbeddedTextures: embedded image {} is out of range (have {} images), has no "
                "bytes or has no content hash; slot '{}' awaits",
                imgIdx, embeddedImages.size(), texName);
        }
    }
}

void TextureService::TrackEmbeddedSlot(const GUID& matGuid, const GUID& modelGuid, StringId slotName,
                                       uint32_t imageIndex)
{
    std::lock_guard lock(m_PendingTexturesMutex);
    EmbeddedMaterialSlots& tracked = m_EmbeddedSlotsByMaterial[matGuid];
    if (tracked.ModelGuid != modelGuid)
        tracked = EmbeddedMaterialSlots{modelGuid, {}};
    auto slotIt = std::find_if(tracked.Slots.begin(), tracked.Slots.end(),
                               [&](const EmbeddedSlot& s) { return s.SlotName == slotName; });
    if (slotIt == tracked.Slots.end())
        tracked.Slots.push_back({slotName, imageIndex});
    else
        slotIt->ImageIndex = imageIndex;
}

bool TextureService::AwaitsEmbeddedImage(const Material& mat, const GUID& matGuid, StringId slotName) const
{
    if (!mat.IsTextureAwaited(slotName))
        return false;
    std::lock_guard lock(m_PendingTexturesMutex);
    const auto matIt = m_MaterialTextureRefs.find(matGuid);
    return matIt == m_MaterialTextureRefs.end() || !matIt->second.Contains(slotName);
}

bool TextureService::BindEmbeddedImage(Material* mat, StringId slotName, const GUID& modelGuid,
                                       uint32_t imageIndex, std::span<const EmbeddedImage> images)
{
    if (imageIndex >= images.size() || images[imageIndex].Data.Size() == 0)
    {
        BindAwaitedTexture(mat, slotName);
        return false;
    }
    const EmbeddedImage& image = images[imageIndex];
    // The content hash keys the shared texture: with a hash of 0, all images of one size share it.
    if (image.ContentHash == 0)
    {
        Logger::Log::Error("Embedded image {} of model {} has no content hash; load the model through "
                           "ModelAsset::LoadFromData, which sets it",
                           imageIndex, modelGuid.ToString());
        BindAwaitedTexture(mat, slotName);
        return false;
    }
    const bool linear = IsLinearTextureSlot(slotName);
    const GUID derivedGuid = EmbeddedTextureGuid(image, linear);
    // Tracked now, so a reload of this model while the job runs releases the content too.
    TrackEmbeddedDerived(modelGuid, derivedGuid);
    const GUID matGuid = mat->GetGuid();
    if (TextureGPUCache::Entry shared{}; m_TextureGPUCache.TryGet(derivedGuid, shared))
    {
        // A slot's pending bind is queued only with BindAwaitedTexture on the render thread, and the
        // bind that ends the wait drops it: a slot that is not awaited has no pending bind, so the hit
        // takes no lock. A slot with no ordinal has no awaited flag and always locks.
        if (mat->IsTextureAwaited(slotName) || !mat->HasTextureSlot(slotName))
        {
            std::lock_guard lock(m_PendingTexturesMutex);
            std::erase_if(m_PendingTextureBinds, [&](const PendingTextureBind& b)
                          { return b.MaterialGuid == matGuid && b.SlotName == slotName; });
        }
        BindCachedMaterialTexture(mat, slotName, shared);
        return true;
    }
    // The decode and the mips run on a job; the slot shows its default until the drain binds it.
    BindAwaitedTexture(mat, slotName);
    ScheduleEmbeddedUploadJob(derivedGuid, matGuid, slotName, image.Data, linear);
    return true;
}

TextureService::BindlessCacheEntry TextureService::RegisterTextureBindless(
    const Rendering::BindlessTextureDesc& desc)
{
    // Returns {0, INVALID, {}} on failure. BindlessResourceManager assigns descriptor
    // indices starting at 1; descriptor[0] in the bindless array is never written,
    // so index 0 is reserved as a "not set" sentinel. The adapter shader does NOT
    // guard against it — sampling ge_BindlessTextures[0] returns undefined data. Every
    // texture slot a material declares MUST be initialised to a valid bindless
    // index (Material::InitBindlessDefaults) and re-defaulted on hot-reload
    // (ResolveDefaultBindlessIndex) before draws can sample it. The bindless set is a
    // SAMPLED_IMAGE array (binding 0); the sampler is chosen per-draw shader-side from
    // the shared sampler array, so no SamplerHandle is needed here.
    if (!m_BindlessEnabled.load(std::memory_order_relaxed) || !desc.textureHandle.IsValid())
        return {};

    auto handle = m_Bindless->CreateBindlessTexture(desc);
    if (handle == Rendering::kInvalidBindlessTexture)
        return {};

    uint32_t idx = m_Bindless->GetTextureDescriptorIndex(handle);

    Rendering::TextureViewHandle view{};
    if (idx != 0u && m_BindlessTextureSet.IsValid() && m_Device)
    {
        // Auto-create a custom TextureView when arraySlice / mipLevel / mipCount /
        // non-Color aspect diverge from the whole-texture default (e.g. a single
        // cascade slice of a depth array texture for PCSS), or when a BC5 payload
        // needs the B->ONE safety swizzle. The view is owned by the cache entry and
        // is destroyed with the slot (InvalidateBindless / slot recycle), so a
        // registration can never leave a descriptor pointing at a view whose
        // owner released it independently.
        const bool needsSubresourceView = desc.arraySlice != 0
            || desc.mipLevel != 0
            || desc.mipCount != 1
            || desc.aspect != Rendering::TextureAspect::Color;

        // BC5 payloads are two-channel; Vulkan and Metal sample .b as 0, which
        // an un-migrated legacy `.rgb * 2 - 1` normal decode turns into z = -1
        // (inverted normal, catastrophic lighting). Swizzling B->ONE on the
        // sampled view makes such a site read z = +1 — a flattened but visually
        // plausible normal. GE_DecodeTangentNormal reads .rg only, so the
        // swizzle is inert for migrated surfaces. BC5 exists in this engine
        // solely as the texture cook's tangent-normal output.
        const bool bc5BlueOne =
            m_Device->GetTextureFormat(desc.textureHandle) == Rendering::TextureFormat::BC5_UNORM;

        if (needsSubresourceView || bc5BlueOne)
        {
            Rendering::TextureViewDesc viewDesc{};
            viewDesc.viewType = Rendering::TextureViewType::View2D;
            viewDesc.aspect = desc.aspect;
            if (needsSubresourceView)
            {
                viewDesc.baseMip = desc.mipLevel;
                // Both sides spell "all remaining levels" 0, so the request passes
                // straight through (TextureViewDesc::levelCount).
                viewDesc.levelCount = desc.mipCount;
                viewDesc.baseLayer = desc.arraySlice;
                viewDesc.layerCount = 1;
            }
            // else: whole-texture view (levelCount/layerCount 0 = all remaining)
            if (bc5BlueOne)
                viewDesc.b = Rendering::TextureSwizzle::One;
            viewDesc.debugName = desc.debugName;
            view = m_Device->CreateTextureView(desc.textureHandle, viewDesc);
        }

        // Concurrent-safe from workers: the device serializes the view
        // bookkeeping this reads, and descriptor writes to distinct array
        // elements are disjoint (see WriteDescriptorBufferUpdate). What is
        // NOT synchronized is the GPU still reading a slot, which the
        // generational park in BindlessResourceManager covers — idx here is
        // either virgin or has outlived framesInFlight frame boundaries.
        if (view.IsValid())
        {
            m_Device->UpdateImageBinding(
                m_BindlessTextureSet, 0, view, idx);
        }
        else
        {
            m_Device->UpdateImageBinding(
                m_BindlessTextureSet, 0, desc.textureHandle, idx);
        }
    }

    return {idx, handle, view};
}

// Thread contract: callable concurrently. ECS extraction systems call this, and
// SystemManager can fork a run of two or more systems of one wave (one level of
// the dependency graph) that are not exclusive onto JobSystem workers.
// Registration therefore races by design; the cache insert below picks one
// winner and the loser is retired on the render thread's pending-discard drain,
// which keeps bindless slot parking frame-ordered (see the drain in Update).
uint32_t TextureService::GetBindlessIndex(
    const Rendering::BindlessTextureDesc& desc)
{
    if (!m_BindlessEnabled.load(std::memory_order_relaxed) || !desc.textureHandle.IsValid())
        return 0u;

    BindlessCacheKey key{desc.textureHandle.id, desc.arraySlice, desc.mipLevel, desc.mipCount,
                         desc.aspect};

    {
        std::lock_guard<std::mutex> lock(m_BindlessMutex);
        auto it = m_BindlessTextureIndexCache.find(key);
        if (it != m_BindlessTextureIndexCache.end())
            return it->second.bindlessIndex;
    }

    // Registration calls into BindlessResourceManager (which has its own mutex)
    // and the device — do this outside our lock to avoid nested locking.
    auto entry = RegisterTextureBindless(desc);
    if (entry.bindlessIndex == 0u)
        return 0u;

    uint32_t resultIdx = 0u;
    {
        std::lock_guard<std::mutex> lock(m_BindlessMutex);
        auto [it, inserted] = m_BindlessTextureIndexCache.try_emplace(key, entry);
        if (!inserted)
        {
            // Lost the concurrent-register race: both threads wrote a descriptor
            // into different bindless slots. The loser's index was never returned
            // to any caller, so no draw can sample it, and its slot is parked by
            // DestroyBindlessTexture for delayed reuse — but the retirement itself
            // touches IDevice, which this thread may not do (see the contract note
            // above). Hand it to the render thread instead.
            m_PendingGpuDiscards.push_back({entry.bindlessHandle, entry.bindlessView, {}});
            resultIdx = it->second.bindlessIndex;
        }
        else
        {
            resultIdx = entry.bindlessIndex;
        }
    }
    return resultIdx;
}

uint32_t TextureService::GetBindlessIndex(Rendering::TextureHandle tex)
{
    Rendering::BindlessTextureDesc desc{};
    desc.textureHandle = tex;
    desc.type = Rendering::BindlessResourceType::Texture2D;
    return GetBindlessIndex(desc);
}

// Thread contract: callable concurrently from render-graph record workers.
// MaterialBinder::BuildSetInternal (MaterialBinder.cpp:472) reaches this from a
// pass execute lambda, and RGRecord.cpp:367 invokes those lambdas on
// WorkStealingThreadPool workers for the seven RecordInSecondary() pass families
// when GE_PARALLEL_RECORD is set (default OFF since 3f6b81fc7). MaterialBinder's
// neighbouring scratch state is thread_local for the same reason.
Rendering::SamplerHandle TextureService::GetSampler(Rendering::SamplerPreset preset)
{
    if (preset >= Rendering::SamplerPreset::kCount)
    {
        assert(false && "Invalid SamplerPreset");
        return {};
    }
    int idx = static_cast<int>(preset);

    {
        std::lock_guard<std::mutex> lock(m_BindlessMutex);
        if (m_SamplerCache[idx].IsValid())
            return m_SamplerCache[idx];
    }

    // Create outside the lock (CreateSampler may be expensive).
    auto handle = m_Device->CreateSampler(Rendering::ResolveSamplerPreset(preset, m_Profile));
    if (!handle.IsValid())
        return {};

    {
        std::lock_guard<std::mutex> lock(m_BindlessMutex);
        if (!m_SamplerCache[idx].IsValid())
        {
            m_SamplerCache[idx] = handle;
        }
        else
        {
            // Another thread created it first — park our duplicate for the render
            // thread rather than calling DestroySampler from a record worker.
            m_PendingGpuDiscards.push_back({Rendering::kInvalidBindlessTexture, {}, handle});
        }
        return m_SamplerCache[idx];
    }
}

void TextureService::InvalidateBindless(Rendering::TextureHandle tex)
{
    if (!tex.IsValid())
        return;

    // Collect handles to free under the lock, then destroy outside it to avoid
    // holding m_BindlessMutex while calling into BindlessResourceManager.
    std::vector<Rendering::BindlessTextureHandle> toDestroy;
    std::vector<Rendering::TextureViewHandle> viewsToDestroy;
    {
        std::lock_guard<std::mutex> lock(m_BindlessMutex);
        for (auto it = m_BindlessTextureIndexCache.begin(); it != m_BindlessTextureIndexCache.end(); )
        {
            if (it->first.textureId == tex.id)
            {
                toDestroy.push_back(it->second.bindlessHandle);
                if (it->second.bindlessView.IsValid())
                    viewsToDestroy.push_back(it->second.bindlessView);
                it = m_BindlessTextureIndexCache.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }
    if (m_Bindless)
    {
        for (auto h : toDestroy)
            m_Bindless->DestroyBindlessTexture(h);
    }
    if (m_Device)
    {
        for (auto v : viewsToDestroy)
            m_Device->DestroyTextureView(v);
    }
}

void TextureService::ApplyMaterialSlotBinding(Material* mat, StringId slotName,
                                              const TextureGPUCache::Entry& entry,
                                              uint32_t bindlessIndex)
{
    if (!mat)
        return;
    mat->SetTexture(slotName, entry.Texture);
    mat->SetBindlessTextureIndex(slotName, bindlessIndex);
    // The variance companion rides on the normal slot's bind; no companion reads black (sigma 0).
    // Classic mode has no index lane.
    if (m_IndexingMode == MaterialIndexingMode::Bindless && mat->IsNormalSlot(slotName))
    {
        const Rendering::TextureHandle companion = entry.NormalVarianceCompanion;
        const uint32_t varianceIndex = companion.IsValid() ? GetBindlessIndex(companion) : 0u;
        mat->SetNormalVarianceIndex(varianceIndex != 0u ? varianceIndex : m_DefaultBlackBindlessIndex);
    }
    // Classic mode reads the slot's TextureHandle when it builds the material's
    // bind group, so the cached set is now stale. Bindless mode needs nothing:
    // the index it just took is live in the global set.
    if (m_IndexingMode == MaterialIndexingMode::Classic)
        m_MaterialBindings.Invalidate(mat->GetGuid());
}

void TextureService::DiscardTextureDeferred(Rendering::TextureHandle tex)
{
    if (!tex.IsValid())
        return;

    // Everything lands on m_PendingGpuDiscards for FlushPendingUploads to
    // retire on the render thread — no destroy calls from here, so any wave
    // worker may park a texture it owns.
    std::lock_guard<std::mutex> lock(m_BindlessMutex);
    for (auto it = m_BindlessTextureIndexCache.begin(); it != m_BindlessTextureIndexCache.end();)
    {
        if (it->first.textureId == tex.id)
        {
            m_PendingGpuDiscards.push_back({it->second.bindlessHandle, it->second.bindlessView, {}, {}});
            it = m_BindlessTextureIndexCache.erase(it);
        }
        else
        {
            ++it;
        }
    }
    m_PendingGpuDiscards.push_back({Rendering::kInvalidBindlessTexture, {}, {}, tex});
}

void TextureService::RestoreMaterialTextureBinding(Material* mat, const GUID& matGuid, StringId slotName)
{
    if (!mat)
        return;

    GUID authoredTexGuid{};
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        if (auto matIt = m_MaterialTextureRefs.find(matGuid); matIt != m_MaterialTextureRefs.end())
        {
            if (const GUID* authored = matIt->second.Find(slotName))
                authoredTexGuid = *authored;
        }
    }

    // The override ends. With no authored texture the slot clears the same way the document
    // hot-reload sweep does. Otherwise the authored texture binds at once when it is resident (the
    // common case: it was uploaded at material registration), or the slot awaits it until its load
    // lands, never waiting for it here.
    if (authoredTexGuid.IsNull())
    {
        ApplyMaterialSlotBinding(mat, slotName, TextureGPUCache::Entry{},
                                 ResolveDefaultBindlessIndex(slotName));
        return;
    }
    if (TextureGPUCache::Entry authored; m_TextureGPUCache.TryGet(authoredTexGuid, authored))
    {
        BindCachedMaterialTexture(mat, slotName, authored);
        return;
    }
    if (!GameEngine::EngineCore::GetInstance().IsInitialized())
    {
        // No asset manager to load on (a bare render-services host): upload in place. A failed
        // upload leaves the slot at its awaited default.
        BindCachedMaterialTexture(mat, slotName, GetOrUploadEntry(authoredTexGuid));
        return;
    }
    BindAwaitedTexture(mat, slotName);
    ScheduleTextureUploadJob(authoredTexGuid, matGuid, slotName);
}

void TextureService::BindMaterialTexture(Material* mat, StringId slotName, Rendering::TextureHandle tex)
{
    BindCachedMaterialTexture(mat, slotName, TextureGPUCache::Entry{tex, {}});
}

void TextureService::BindCachedMaterialTexture(Material* mat, StringId slotName, const TextureGPUCache::Entry& entry)
{
    if (!mat)
        return;
    const Rendering::TextureHandle tex = entry.Texture;
    // Every caller hands the texture a document assigned: an invalid handle is
    // one that failed to upload.
    if (!tex.IsValid())
    {
        BindAwaitedTexture(mat, slotName);
        return;
    }
    // Sampler is selected shader-side from the material's packed SamplerIndices
    // (Bindless) or pre-selected per slot in the bind group (Classic); the
    // bindless index is texture-only. Classic registers nothing — GetBindlessIndex
    // returns the 0 sentinel there and the index lane goes unread.
    if (m_IndexingMode == MaterialIndexingMode::Classic)
    {
        ApplyMaterialSlotBinding(mat, slotName, entry, 0u);
        return;
    }

    const uint32_t bindlessIdx = GetBindlessIndex(tex);
    if (bindlessIdx == 0u)
    {
        // CPU side now claims a binding (m_Textures[slot] = tex) but bindless
        // registration failed — falling through to the previous index would
        // leave the material sampling whatever was there before, or the "not
        // set" sentinel. Repaint with the per-slot default so the GPU side
        // matches the CPU side's "no usable texture" state.
        Logger::Log::Warning(
            "BindMaterialTexture: bindless registration failed for material "
            "{} slotId={:#x} (texture handle {}); falling back to default index.",
            mat->GetGuid().ToString(), slotName, tex.id);
        ApplyMaterialSlotBinding(mat, slotName, TextureGPUCache::Entry{tex, {}},
                                 DefaultBindlessIndex(AwaitedSlotDefault(TextureSlotFromName(slotName))));
        return;
    }
    ApplyMaterialSlotBinding(mat, slotName, entry, bindlessIdx);
}

void TextureService::TrackMaterialTextureRefLocked(const GUID& matGuid, StringId slotName, const GUID& texGuid)
{
    if (matGuid.IsNull() || texGuid.IsNull())
        return;

    // Drop the previous (matGuid, slotName) → oldTexGuid edge if any. Without
    // this a rebind from texA to texB leaves a stale reverse entry, and a
    // future eviction of texA would try to "rebind" a slot that's already
    // moved on.
    auto& slotMap = m_MaterialTextureRefs[matGuid];
    const GUID* previousTexGuid = slotMap.Find(slotName);
    if (previousTexGuid && *previousTexGuid != texGuid)
    {
        auto reverseIt = m_TextureToMaterialBindings.find(*previousTexGuid);
        if (reverseIt != m_TextureToMaterialBindings.end())
        {
            auto& refs = reverseIt->second;
            refs.erase(std::remove_if(refs.begin(), refs.end(),
                                      [&](const std::pair<GUID, StringId>& p) {
                                          return p.first == matGuid && p.second == slotName;
                                      }),
                       refs.end());
            if (refs.empty())
                m_TextureToMaterialBindings.erase(reverseIt);
        }
    }

    slotMap.InsertOrAssign(slotName, texGuid);
    auto& refs = m_TextureToMaterialBindings[texGuid];
    // Linear-scan dedup — refs per texture is small in practice.
    auto refIt = std::find_if(refs.begin(), refs.end(),
                              [&](const std::pair<GUID, StringId>& p) {
                                  return p.first == matGuid && p.second == slotName;
                              });
    if (refIt == refs.end())
        refs.emplace_back(matGuid, slotName);
}

void TextureService::UntrackMaterialTextureRefLocked(const GUID& matGuid, StringId slotName)
{
    if (matGuid.IsNull())
        return;
    auto matIt = m_MaterialTextureRefs.find(matGuid);
    if (matIt == m_MaterialTextureRefs.end())
        return;
    const GUID* trackedTexGuid = matIt->second.Find(slotName);
    if (!trackedTexGuid)
        return;
    const GUID texGuid = *trackedTexGuid;
    matIt->second.Erase(slotName);
    if (matIt->second.Empty())
        m_MaterialTextureRefs.erase(matIt);

    auto reverseIt = m_TextureToMaterialBindings.find(texGuid);
    if (reverseIt == m_TextureToMaterialBindings.end())
        return;
    auto& refs = reverseIt->second;
    refs.erase(std::remove_if(refs.begin(), refs.end(),
                              [&](const std::pair<GUID, StringId>& p) {
                                  return p.first == matGuid && p.second == slotName;
                              }),
               refs.end());
    if (refs.empty())
        m_TextureToMaterialBindings.erase(reverseIt);
}

void TextureService::UntrackAllMaterialTextureRefsLocked(const GUID& matGuid)
{
    auto matIt = m_MaterialTextureRefs.find(matGuid);
    if (matIt == m_MaterialTextureRefs.end())
        return;
    for (const auto& [slotName, texGuid] : matIt->second)
    {
        auto reverseIt = m_TextureToMaterialBindings.find(texGuid);
        if (reverseIt == m_TextureToMaterialBindings.end())
            continue;
        auto& refs = reverseIt->second;
        refs.erase(std::remove_if(refs.begin(), refs.end(),
                                  [&](const std::pair<GUID, StringId>& p) {
                                      return p.first == matGuid && p.second == slotName;
                                  }),
                   refs.end());
        if (refs.empty())
            m_TextureToMaterialBindings.erase(reverseIt);
    }
    m_MaterialTextureRefs.erase(matIt);
}

void TextureService::UntrackTextureFromAllMaterialsLocked(const GUID& texGuid)
{
    auto reverseIt = m_TextureToMaterialBindings.find(texGuid);
    if (reverseIt == m_TextureToMaterialBindings.end())
        return;
    for (const auto& [matGuid, slotName] : reverseIt->second)
    {
        auto matIt = m_MaterialTextureRefs.find(matGuid);
        if (matIt == m_MaterialTextureRefs.end())
            continue;
        matIt->second.Erase(slotName);
        if (matIt->second.Empty())
            m_MaterialTextureRefs.erase(matIt);
    }
    m_TextureToMaterialBindings.erase(reverseIt);
}

void TextureService::TrackMaterialTextureRefForTesting(const GUID& matGuid, StringId slotName, const GUID& texGuid)
{
    std::lock_guard lock(m_PendingTexturesMutex);
    TrackMaterialTextureRefLocked(matGuid, slotName, texGuid);
}

size_t TextureService::CountMaterialsReferencingTextureForTesting(const GUID& texGuid) const
{
    std::lock_guard lock(m_PendingTexturesMutex);
    auto it = m_TextureToMaterialBindings.find(texGuid);
    return it == m_TextureToMaterialBindings.end() ? 0u : it->second.size();
}

bool TextureService::MaterialTextureRefForTesting(const GUID& matGuid, StringId slotName, GUID& outTexGuid) const
{
    std::lock_guard lock(m_PendingTexturesMutex);
    auto matIt = m_MaterialTextureRefs.find(matGuid);
    if (matIt == m_MaterialTextureRefs.end())
        return false;
    const GUID* trackedTexGuid = matIt->second.Find(slotName);
    if (!trackedTexGuid)
        return false;
    outTexGuid = *trackedTexGuid;
    return true;
}

void TextureService::UpdateMaterialTextures(const GUID& materialGuid, const MaterialDocument& doc)
{
    Material* mat = (*m_Materials).Find(materialGuid);
    if (!mat)
        return;

    // Update sampler preset before rebinding so new bindless entries pick the
    // intended filter. Existing bindless entries keyed on the previous (tex,
    // sampler) pair remain valid cache hits but won't be used after this
    // function because BindMaterialTexture below re-resolves the slot indices.
    // Same-value guarded MarkDirty: the sampler nibble is packed into the
    // MaterialParams SSBO, so a change must invalidate the pack skip stamp.
    if (const auto samplerPreset = SamplerPresetFromMaterialFilter(doc.textureFilter);
        mat->m_SamplerPreset != samplerPreset)
    {
        mat->m_SamplerPreset = samplerPreset;
        mat->MarkDirty();
    }

    // Full-document apply, same as registration: prune warned entries for
    // keys the edited document no longer contains, so a repaired-then-relapsed
    // key reports again.
    mat->PruneTextureKeyWarnings(doc.textures);
    const std::optional<float> maskCutoff = doc.MaskCutoff();
    for (const auto& [texName, texGuidStr] : doc.textures)
    {
        // A key that names no slot is skipped whole — clearing it would plant
        // a phantom m_Textures entry under a name nothing can ever bind.
        if (!mat->ValidateDocumentTextureKey(texName))
            continue;
        StringId nameId = HashStringId(texName);
        if (texGuidStr.empty())
        {
            mat->SetTexture(nameId, Rendering::TextureHandle{});
            mat->SetBindlessTextureIndex(nameId, ResolveDefaultBindlessIndex(nameId));
            std::lock_guard lock(m_PendingTexturesMutex);
            UntrackMaterialTextureRefLocked(materialGuid, nameId);
            continue;
        }
        auto texPathIt = doc.texturePaths.find(texName);
        GUID texGuid = ResolveTextureRefGuid(
            texGuidStr, texPathIt != doc.texturePaths.end() ? texPathIt->second : std::string());
        if (texGuid.IsNull())
        {
            BindAwaitedTexture(mat, nameId);
            std::lock_guard lock(m_PendingTexturesMutex);
            UntrackMaterialTextureRefLocked(materialGuid, nameId);
            continue;
        }
        // The same bind as registration (tag, bind a resident upload at once); a texture not on
        // the GPU loads on a worker (ScheduleTextureUploadJob: the AssetManager load for a cook
        // source, which cooks on a miss, an upload job for the rest) and FlushPendingUploads
        // submits it. The editor's texture assign comes through here, so it never decodes on
        // the calling thread.
        BindMaterialTextureSlot(mat, materialGuid, nameId, texGuid, maskCutoff, TextureLoadRoute::UploadJob);
    }
}

std::string TextureService::FindMissingTextureSlot(const MaterialDocument& doc) const
{
    if (!GameEngine::EngineCore::GetInstance().IsInitialized())
        return {};
    const auto& registry = GameEngine::EngineCore::GetInstance().GetAssetManager().GetRegistry();
    for (const auto& [slot, reference] : doc.textures)
    {
        const GUID authored = reference.empty() ? GUID::Null() : GUID(reference);
        if (authored.IsNull())
            continue; // empty, or an embedded reference the model resolves
        const auto pathIt = doc.texturePaths.find(slot);
        const GUID resolved =
            ResolveTextureRefGuid(reference, pathIt != doc.texturePaths.end() ? pathIt->second : std::string());
        AssetMetadata metadata{};
        if (!registry.TryGetAssetMetadata(resolved, metadata) || metadata.Path.empty())
            return slot;
    }
    return {};
}

bool TextureService::IsMaterialTextureBindingComplete(const GUID& matGuid) const
{
    if (matGuid.IsNull())
        return true;
    // Worker callbacks mutate m_PendingTextureBinds under the same mutex
    // (see ScheduleMaterialTextureLoad). Reading without the lock would
    // race with vector mutations from those callbacks.
    std::lock_guard lock(m_PendingTexturesMutex);
    for (const auto& bind : m_PendingTextureBinds)
    {
        if (bind.MaterialGuid == matGuid)
            return false;
    }
    return true;
}

size_t TextureService::PendingMaterialTextureBindCount() const
{
    std::lock_guard lock(m_PendingTexturesMutex);
    return m_PendingTextureBinds.size();
}

struct TextureService::LoadReport
{
    static SceneLoadTracker::GateReport Evaluate(const TextureService& textures);

    SceneLoadTracker::Category Category;
    SceneLoadTracker::Gate Gate;
};

void TextureService::ReportLoadingWork(SceneLoadTracker& tracker)
{
    auto report = std::make_shared<LoadReport>();
    report->Category = tracker.RegisterCategory({.Id = "render.texture-upload", .Label = "Loading textures"});
    report->Gate = report->Category.RegisterGate([this] { return LoadReport::Evaluate(*this); });
    m_LoadReport = std::move(report);
}

SceneLoadTracker::GateReport TextureService::LoadReport::Evaluate(const TextureService& textures)
{
    // One lock scope: the pending and the running count come from the same binds.
    std::lock_guard lock(textures.m_PendingTexturesMutex);
    const std::vector<PendingTextureBind>& binds = textures.m_PendingTextureBinds;
    if (binds.empty())
        return {};
    std::size_t running = 0;
    if (AssetManager* assets = EngineCore::GetInstance().TryGetAssetManager())
    {
        const TextureCookActivity& cooks = assets->GetTextureCookActivity();
        running = static_cast<std::size_t>(std::count_if(binds.begin(), binds.end(), [&cooks](const PendingTextureBind& bind)
                                                         { return cooks.IsCooking(bind.TextureGuid); }));
    }
    return {.State = SceneLoadTracker::GateState::Waiting,
            .Reason = "material texture binds pending",
            .Pending = binds.size(),
            .Running = running};
}

size_t TextureService::PendingMaterialTextureCount() const
{
    std::vector<GUID> textures;
    {
        std::lock_guard lock(m_PendingTexturesMutex);
        textures.reserve(m_PendingTextureBinds.size());
        for (const PendingTextureBind& bind : m_PendingTextureBinds)
            textures.push_back(bind.TextureGuid);
    }
    std::sort(textures.begin(), textures.end());
    return static_cast<size_t>(std::unique(textures.begin(), textures.end()) - textures.begin());
}

void TextureService::DebugEnumerateResidentTextures(const std::function<void(const ResidentTextureInfo&)>& fn) const
{
    if (!fn || m_Device == nullptr)
        return;
    for (const auto& [guid, entry] : m_TextureGPUCache.Snapshot())
    {
        ResidentTextureInfo row;
        row.Guid = guid;
        if (!m_Device->DebugDescribeTexture(entry.Texture, row.Texture))
            continue;
        if (entry.NormalVarianceCompanion.IsValid())
            m_Device->DebugDescribeTexture(entry.NormalVarianceCompanion, row.Companion);
        fn(row);
    }
}

} // namespace Engine::Renderer
} // namespace GameEngine
