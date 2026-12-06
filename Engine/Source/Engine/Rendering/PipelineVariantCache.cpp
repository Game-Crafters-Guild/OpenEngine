// PipelineVariantCache implementation — see PipelineVariantCache.h for the
// service contract.
#include "Engine/Rendering/PipelineVariantCache.h"
#include "SceneLoadTracker/SceneLoadTracker.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Core/CpuProfiler.h"
#include "Engine/Rendering/IRenderFeature.h"

#include "Core/DebugMetrics.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialBinder.h"
#include "Engine/Rendering/MaterialCompiler.h"
#include "Engine/Rendering/MaterialShaderPackageBuilder.h"
#include "Engine/Rendering/ShaderGraphMaterial.h"
#include "Engine/Rendering/ParallaxReliefDepth.h"
#include "Engine/Rendering/DepthDrawRecorder.h"
#include "Rendering/Core/ReverseZ.h"
#include "Rendering/Geometry/VertexLayoutBuilder.h"
#include "Rendering/Materials/MaterialBuildService.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"
#include "Rendering/Materials/MaterialParamsLayout.h"
#include "Rendering/Materials/MaterialBuilder.h"
#include "Assets/AssetManager.h"
#include "Assets/BinaryAsset.h"
#include "Assets/MaterialAsset.h"
#include "Assets/ModelAsset.h"
#include "Assets/TextureAsset.h"
#include "Core/ApplicationPaths.h"
#include "Core/Engine.h"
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
#include "Engine/Rendering/Pipeline/ReflectionsProvider.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/Pipeline/RenderPipelineNodes.h"
#include "Logger/Logger.h"
#include "Rendering/Common/Utils.h"
#include "Rendering/Core/BindlessResourceManager.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/DeviceFormatting.h"
#include "Rendering/Core/Pipeline/PipelineCache.h"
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
#include "Rendering/Utils/CubeLut/CubeLutFileParser.h"
#include "Rendering/Utils/CubeLut/CubeLutGpuUpload.h"
#include "Rendering/Core/NamedPushConstantWriter.h"
#include "Types/FlatSet.h"
#include "Types/StringId.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Common/Frustum.h"
#include "Rendering/Common/MatrixUtils.h"

#include "Rendering/Core/ThreadingUtils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cassert>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <shared_mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>
#include "RenderServicesDetail.h"

namespace GameEngine
{
namespace Engine::Renderer
{
using namespace ::GameEngine::Rendering;

uint64_t PipelineVariantCache::NextCacheEpoch() noexcept
{
    static std::atomic<uint64_t> next{1};
    return next.fetch_add(1, std::memory_order_relaxed);
}

PipelineVariantCache::PipelineVariantCache(MaterialSystem& materials)
    : m_Materials(&materials)
    , m_CacheEpoch(NextCacheEpoch())
{
}

namespace
{
std::string FormatPipelineKey(const Rendering::PipelineFormatKey& fk)
{
    std::string colorFormats;
    for (uint8_t i = 0; i < fk.ColorCount && i < Rendering::PipelineFormatKey::kMaxColors; ++i)
    {
        if (!colorFormats.empty())
            colorFormats += ",";
        colorFormats += Rendering::ToString(fk.ColorFormats[i]);
    }
    if (colorFormats.empty())
        colorFormats = "none";

    return "colors=" + colorFormats +
           " depth=" + Rendering::ToString(fk.DepthFormat) +
           " stencil=" + Rendering::ToString(fk.StencilFormat) +
           " samples=" + std::to_string(static_cast<uint32_t>(fk.RasterizationSamples));
}

// Fibonacci-hash the cache-key hash down to a power-of-two L1 slot index,
// matching the device PipelineCache's L1IndexFor. kVariantL1Slots == 256, so
// 8 index bits.
inline size_t VariantL1Index(size_t keyHash) noexcept
{
    return static_cast<size_t>(
        (static_cast<uint64_t>(keyHash) * 0x9E3779B97F4A7C15ull) >> (64 - 8));
}

} // namespace

PipelineVariantCache::InstancedVariantKey PipelineVariantCache::MakeColorVariantKey(
    const Material& material, Rendering::VertexAttributeFlags vertexFlags, uint32_t sampleCount,
    Rendering::MaterialKeyword passKeywords, Rendering::PrimitiveTopology topology,
    Rendering::FrontFace frontFace, ColorDepthTest depthTest) const
{
    InstancedVariantKey key{&material,
            vertexFlags,
            sampleCount,
            Rendering::NarrowColorPassKeywords(material.GetVariantKey().materialKeywords, passKeywords),
            topology,
            material.IsDoubleSided() ? static_cast<Rendering::CullModeFlags>(Rendering::CullModeFlagBits::None)
                                     : m_Materials->DebugCullMode(),
            frontFace};
    key.DepthTest = depthTest;
    return key;
}

PipelineVariantCache::InstancedVariantKey PipelineVariantCache::MakeDepthVariantKey(
    const Material& material, Rendering::VertexAttributeFlags vertexFlags, uint32_t sampleCount,
    Rendering::MaterialKeyword passKeywords, Rendering::PrimitiveTopology topology, Rendering::FrontFace frontFace,
    bool depthBiasEnable, bool depthClampEnable) const
{
    const Rendering::CullModeFlags depthCullMode = material.IsDoubleSided()
        ? static_cast<Rendering::CullModeFlags>(Rendering::CullModeFlagBits::None)
        : m_Materials->DebugCullMode();
    return {&material,     vertexFlags, sampleCount,     passKeywords,    topology,
            depthCullMode, frontFace,   depthBiasEnable, depthClampEnable};
}

void PipelineVariantCache::WarmColorVariant(const Material& material, Rendering::VertexAttributeFlags vertexFlags,
                                            Rendering::PrimitiveTopology topology,
                                            Rendering::MaterialKeyword passKeywords, Rendering::FrontFace frontFace,
                                            ColorDepthTest depthTest, const Rendering::PipelineFormatKey& fk)
{
    const InstancedVariantKey key =
        MakeColorVariantKey(material, vertexFlags, fk.RasterizationSamples, passKeywords, topology, frontFace, depthTest);
    WarmColorVariantKey(key, fk);
    if (const std::optional<InstancedVariantKey> twin = MakeTwinKey(key))
        WarmColorVariantKey(*twin, fk);
}

void PipelineVariantCache::WarmPrepassVariant(const Material& material, Rendering::VertexAttributeFlags vertexFlags,
                                              Rendering::PrimitiveTopology topology,
                                              Rendering::MaterialKeyword passKeywords, Rendering::FrontFace frontFace,
                                              const Rendering::PipelineFormatKey& formatKey)
{
    if (formatKey.DepthFormat == Rendering::TextureFormat{})
        return;
    const InstancedVariantKey key =
        MakeDepthVariantKey(material, vertexFlags, 0u, passKeywords, topology, frontFace, false, false);
    const Rendering::GraphicsPipelineId published = FindPublishedPipeline(m_DepthInstancedVariantCache, key);
    if (published.IsValid())
    {
        RequestConcreteWarm(material, published, formatKey, nullptr);
        return;
    }
    {
        std::lock_guard lock(m_PendingVariantMutex);
        std::vector<Rendering::PipelineFormatKey>& formats = m_WarmDepthFormats[key];
        if (std::find(formats.begin(), formats.end(), formatKey) == formats.end())
            formats.push_back(formatKey);
    }
    EnqueueVariantCompile(key, /*isDepth=*/true);
}

std::optional<PipelineVariantCache::InstancedVariantKey>
PipelineVariantCache::MakeTwinKey(const InstancedVariantKey& key) const
{
    using Rendering::MaterialKeyword;
    const TwinRule& rule = m_AppliedTwinRule;
    if (rule.Toggled == MaterialKeyword::None || (key.PassKeywords & rule.Required) != rule.Required ||
        (key.PassKeywords & rule.Excluded) != MaterialKeyword::None)
        return std::nullopt;
    const MaterialKeyword toggled = (key.PassKeywords & rule.Toggled) != MaterialKeyword::None
                                        ? key.PassKeywords & ~rule.Toggled
                                        : key.PassKeywords | rule.Toggled;
    InstancedVariantKey twin = key;
    twin.PassKeywords = Rendering::NarrowColorPassKeywords(key.material->GetVariantKey().materialKeywords, toggled);
    if (twin.PassKeywords == key.PassKeywords)
        return std::nullopt;
    return twin;
}

void PipelineVariantCache::WarmTwinsOfLiveVariants()
{
    std::vector<InstancedVariantKey> live;
    {
        std::shared_lock lock(m_CacheMutex);
        live.reserve(m_InstancedVariantCache.size());
        for (const auto& [key, entry] : m_InstancedVariantCache)
            if (entry.Current.PipelineId.IsValid())
                live.push_back(key);
    }
    for (const InstancedVariantKey& key : live)
    {
        const std::optional<InstancedVariantKey> twin = MakeTwinKey(key);
        if (!twin)
            continue;
        if (!FindPublishedPipeline(m_InstancedVariantCache, *twin).IsValid())
            EnqueueVariantCompile(*twin, /*isDepth=*/false);
        if (const std::vector<Rendering::PipelineFormatKey>* formats = m_ColorKeyFormats.Find(key))
        {
            // A copy: WarmColorVariantKey records the twin's formats in the same map.
            const std::vector<Rendering::PipelineFormatKey> builtFor = *formats;
            for (const Rendering::PipelineFormatKey& fk : builtFor)
                WarmColorVariantKey(*twin, fk);
        }
    }
}

Rendering::GraphicsPipelineId PipelineVariantCache::FindPublishedPipeline(const VariantCacheMap& cache,
                                                                          const InstancedVariantKey& key) const
{
    // Serial frame-begin thread, the only writer of live cache nodes, so the node read here is stable.
    std::shared_lock lock(m_CacheMutex);
    if (auto it = cache.find(key); it != cache.end() &&
                                   it->second.Current.PipelineId.IsValid() &&
                                   it->second.Current.MaterialVersion == key.material->GetVersion())
        return it->second.Current.PipelineId;
    return {};
}

void PipelineVariantCache::WarmColorVariantKey(const InstancedVariantKey& key, const Rendering::PipelineFormatKey& fk)
{
    std::vector<Rendering::PipelineFormatKey>& builtFor = m_ColorKeyFormats.GetOrInsert(key);
    if (std::find(builtFor.begin(), builtFor.end(), fk) == builtFor.end())
        builtFor.push_back(fk);
    const Rendering::GraphicsPipelineId published = FindPublishedPipeline(m_InstancedVariantCache, key);
    if (published.IsValid())
    {
        RequestConcreteWarm(*key.material, published, fk, nullptr);
        return;
    }
    {
        std::lock_guard lock(m_PendingVariantMutex);
        std::vector<Rendering::PipelineFormatKey>& formats = m_WarmColorFormats[key];
        if (std::find(formats.begin(), formats.end(), fk) == formats.end())
            formats.push_back(fk);
    }
    EnqueueVariantCompile(key, /*isDepth=*/false);
}

void PipelineVariantCache::RequestConcreteWarm(const Material& material,
                                               Rendering::GraphicsPipelineId id,
                                               const Rendering::PipelineFormatKey& fk,
                                               const InstancedVariantKey* colorKey)
{
    if (!id.IsValid())
        return;
    const uint64_t warmKey = Rendering::PipelineCache::CombineGraphicsKey(id, fk);
    // Outside m_ConcreteWarmMutex: with no job system the device builds inline.
    const Rendering::PipelineBuildState state = m_Materials->GetDevice()->RequestGraphicsPipeline(id, fk);
    if (state == Rendering::PipelineBuildState::Warm)
        m_Materials->NotePipelineReady();
    std::lock_guard lock(m_ConcreteWarmMutex);
    if (state != Rendering::PipelineBuildState::Pending)
    {
        m_ConcreteWarmWaits.erase(warmKey);
        if (colorKey && state == Rendering::PipelineBuildState::Warm)
            m_ColorBuildsAsked.emplace_back(*colorKey, fk);
        return;
    }
    ConcreteWarmWait& wait = m_ConcreteWarmWaits[warmKey];
    wait.Id = id;
    wait.FormatKey = fk;
    ++wait.Generation;
    if (std::find(wait.Materials.begin(), wait.Materials.end(), &material) == wait.Materials.end())
        wait.Materials.push_back(&material);
    // A draw asks again each frame while the build runs: hand each colour key to the prune once per wait.
    if (colorKey && std::find(wait.ColorKeys.begin(), wait.ColorKeys.end(), *colorKey) == wait.ColorKeys.end())
    {
        wait.ColorKeys.push_back(*colorKey);
        m_ColorBuildsAsked.emplace_back(*colorKey, fk);
    }
}

void PipelineVariantCache::PruneSettledConcreteWarmWaits()
{
    // The colour keys draws asked builds for: their formats join m_ColorKeyFormats and their twins warm for them.
    std::vector<std::pair<InstancedVariantKey, Rendering::PipelineFormatKey>> colorBuilds;
    {
        std::lock_guard lock(m_ConcreteWarmMutex);
        colorBuilds.swap(m_ColorBuildsAsked);
    }
    for (const auto& [key, fk] : colorBuilds)
    {
        std::vector<Rendering::PipelineFormatKey>& builtFor = m_ColorKeyFormats.GetOrInsert(key);
        if (std::find(builtFor.begin(), builtFor.end(), fk) == builtFor.end())
            builtFor.push_back(fk);
        if (const std::optional<InstancedVariantKey> twin = MakeTwinKey(key))
            WarmColorVariantKey(*twin, fk);
    }

    struct AskedWait
    {
        uint64_t WarmKey = 0;
        uint64_t Generation = 0;
        Rendering::GraphicsPipelineId Id{};
        Rendering::PipelineFormatKey FormatKey{};
    };
    std::vector<AskedWait> asked;
    {
        std::lock_guard lock(m_ConcreteWarmMutex);
        if (m_ConcreteWarmWaits.empty())
            return;
        std::erase_if(m_ConcreteWarmWaits, [](const auto& entry) { return entry.second.Materials.empty(); });
        asked.reserve(m_ConcreteWarmWaits.size());
        for (const auto& [warmKey, wait] : m_ConcreteWarmWaits)
            asked.push_back({warmKey, wait.Generation, wait.Id, wait.FormatKey});
    }
    // Asked outside the lock, as HasPipelineBuildsInFlight asks: a build the
    // device dropped unrun is queued again, since its materials still wait.
    Rendering::IDevice* device = m_Materials->GetDevice();
    bool anyWarm = false;
    std::erase_if(asked,
                  [device, &anyWarm](const AskedWait& wait)
                  {
                      const Rendering::PipelineBuildState state =
                          device->RequestGraphicsPipeline(wait.Id, wait.FormatKey);
                      anyWarm |= state == Rendering::PipelineBuildState::Warm;
                      return state == Rendering::PipelineBuildState::Pending;
                  });
    if (anyWarm)
        m_Materials->NotePipelineReady();
    std::lock_guard lock(m_ConcreteWarmMutex);
    for (const AskedWait& settled : asked)
        if (auto it = m_ConcreteWarmWaits.find(settled.WarmKey);
            it != m_ConcreteWarmWaits.end() && it->second.Generation == settled.Generation)
            m_ConcreteWarmWaits.erase(it);
}

void PipelineVariantCache::LogColdServe(const Material& material,
                                        Rendering::GraphicsPipelineId pipelineId,
                                        const Rendering::PipelineFormatKey& fk)
{
    // Dual-cold window (current AND previous cold for this pass): the caller
    // skips the draw, so this fires per draw per frame. First occurrence, then
    // every power of two: a normal build window logs a handful of lines.
    const uint64_t occurrence = m_ColdServeLogCount.fetch_add(1, std::memory_order_relaxed) + 1;
    if ((occurrence & (occurrence - 1)) != 0)
        return;
    // RequestGraphicsPipeline does not queue a second build of a Pending or
    // Failed pair. The device or its backend logs why a build failed; this
    // line only names the material whose draws it skips.
    switch (m_Materials->GetDevice()->RequestGraphicsPipeline(pipelineId, fk))
    {
    case Rendering::PipelineBuildState::Pending:
        Logger::Log::Info("GetOrCompileColorVariant '{}': graphics pipeline id={} is still building for the "
                          "current pass ({}); its draws are skipped until it is ready [{}x]",
                          material.GetName(), pipelineId.Value, FormatPipelineKey(fk), occurrence);
        return;
    case Rendering::PipelineBuildState::Failed:
        Logger::Log::Info("GetOrCompileColorVariant '{}': graphics pipeline id={} did not build for the current "
                          "pass ({}); its draws are skipped; the device logged why [{}x]",
                          material.GetName(), pipelineId.Value, FormatPipelineKey(fk), occurrence);
        return;
    case Rendering::PipelineBuildState::Warm:
        return;
    }
}

template <class Ctx>
std::pair<Rendering::PipelineHandle, const PipelineVariantCache::VariantServeUnit*>
PipelineVariantCache::ResolveWarmPipeline(const Material& material, const InstancedVariantKey& key,
                                          const InstancedVariantEntry& entry,
                                          uint32_t materialIndex, ServedPassClass passClass,
                                          const Ctx& ctx)
{
    const Rendering::PipelineFormatKey fk = ctx.BuildCurrentFormatKey();
    Rendering::IDevice* device = m_Materials->GetDevice();
    if (auto h = device->TryGetWarmGraphicsPipeline(entry.Current.PipelineId, fk); h.IsValid())
    {
        m_ServedGenerations.Record(materialIndex, passClass, entry.Current.MaterialVersion);
        return {h, &entry.Current};
    }

    // Cold for this pass. Building here would run the backend's shader
    // compilation on the record thread — hundreds of ms, the whole frame — so
    // hand it to a worker and serve the entry's previous unit meanwhile:
    // pipeline, meta and set layouts as one snapshot, so the descriptor set the
    // binder builds matches the pipeline layout it binds.
    RequestConcreteWarm(material, entry.Current.PipelineId, fk, passClass == ServedPassClass::Color ? &key : nullptr);
    if (entry.Previous.PipelineId.IsValid())
    {
        auto h = device->TryGetWarmGraphicsPipeline(entry.Previous.PipelineId, fk);
        if (h.IsValid())
            m_ServedGenerations.Record(materialIndex, passClass, entry.Previous.MaterialVersion);
        return {h, &entry.Previous};
    }
    return {{}, nullptr};
}

template <class Ctx>
std::pair<Rendering::PipelineHandle, const PipelineVariantCache::VariantServeUnit*>
PipelineVariantCache::GetOrCompileColorVariantImpl(
    const Material& material,
    Rendering::VertexAttributeFlags vertexFlags,
    Rendering::PrimitiveTopology topology,
    Rendering::MaterialKeyword passKeywords,
    Rendering::FrontFace frontFace,
    ColorDepthTest depthTest,
    const Ctx& ctx,
    VariantCacheMap& cache)
{
    const InstancedVariantKey key =
        MakeColorVariantKey(material, vertexFlags, ctx.GetCurrentSampleCount(), passKeywords, topology, frontFace,
                            depthTest);

    const uint32_t materialVersion = material.GetVersion();
    const uint32_t materialIndex = material.GetGpuSceneMaterialIndex();
    const uint64_t epoch = m_CacheEpoch.load(std::memory_order_acquire);

    // Hit path: a per-thread L1 (no lock) fronts the map, then a shared_lock
    // find. A2.4-D6: up to N record workers share the map concurrently, so the
    // find is a pure `find` (operator[] would mutate on read) under a
    // shared_lock, and the L1 lets steady-state hits skip the lock entirely.
    // The concrete PipelineHandle still resolves per-draw via ctx (keyed on the
    // active pass format) so one variant used through two passes gets the right
    // handle each time.
    thread_local std::array<InstancedL1Slot, kVariantL1Slots> l1{};
    auto& slot = l1[VariantL1Index(InstancedVariantKeyHash{}(key))];
    if (slot.Epoch == epoch && slot.Entry != nullptr
        && slot.Key == key
        && slot.Entry->Current.PipelineId.IsValid()
        && slot.Entry->Current.MaterialVersion == materialVersion)
    {
        const auto serve =
            ResolveWarmPipeline(material, key, *slot.Entry, materialIndex, ServedPassClass::Color, ctx);
        // A cold Equal pipeline is not skipped: the world pass draws nearer-or-equal, whose lookup logs.
        if (!serve.first.IsValid() && depthTest == ColorDepthTest::Material)
            LogColdServe(material, slot.Entry->Current.PipelineId, ctx.BuildCurrentFormatKey());
        return serve;
    }
    // Stale-serve: an entry whose Current generation has moved on (a shader edit
    // recompiled the material) still holds a working pipeline. Keep drawing it
    // and rebuild in the background — evicting first would leave the object out
    // of the frame for the whole rebuild. `staleEntry` is set inside the lock and
    // dereferenced after it, which is safe because node writes (the serial
    // publish apply and the eviction drain) are phase-separated from the record
    // window; the enqueue below never nests the cache lock inside the pending one.
    const InstancedVariantEntry* staleEntry = nullptr;
    {
        std::shared_lock lock(m_CacheMutex);
        if (auto it = cache.find(key);
            it != cache.end() && it->second.Current.PipelineId.IsValid())
        {
            if (it->second.Current.MaterialVersion == materialVersion)
            {
                slot = {key, &it->second, epoch};
                const auto serve =
                    ResolveWarmPipeline(material, key, it->second, materialIndex, ServedPassClass::Color, ctx);
                if (!serve.first.IsValid() && depthTest == ColorDepthTest::Material)
                    LogColdServe(material, it->second.Current.PipelineId,
                                  ctx.BuildCurrentFormatKey());
                return serve;
            }
            staleEntry = &it->second;
        }
    }

    // Publish-gate (record worker): a cold miss must NOT compile here — a shaderc
    // variant compile is 10+s cold and would stall the record thread / scene-build
    // pump. Enqueue an async compile (deduped) that MaterialSystem::BeginFrame's
    // serial drain submits to the prewarm workers. A first-ever miss skips this
    // draw; the caller already handles {invalid, nullptr} and the mesh self-heals
    // to visible once the variant lands (a few frames later). The build context is
    // populated serially in BeginFrame; if it is not ready yet, skip WITHOUT enqueue
    // and let a later frame retry (the compile would fail anyway).
    if (!m_Materials->IsMaterialBuildContextReady())
    {
        if (staleEntry == nullptr)
            Logger::Log::Warning(
                "GetOrCompileColorVariant '{}': material build context unavailable ({})",
                material.GetName(),
                FormatPipelineKey(ctx.BuildCurrentFormatKey()));
        return staleEntry != nullptr
            ? ResolveWarmPipeline(material, key, *staleEntry, materialIndex, ServedPassClass::Color, ctx)
            : std::pair<PipelineHandle, const VariantServeUnit*>{{}, nullptr};
    }
    EnqueueVariantCompile(key, /*isDepth=*/false);
    if (staleEntry != nullptr)
        return ResolveWarmPipeline(material, key, *staleEntry, materialIndex, ServedPassClass::Color, ctx);
    return {{}, nullptr};
}

std::pair<Rendering::PipelineHandle, const PipelineVariantCache::VariantServeUnit*>
PipelineVariantCache::GetOrCompileColorVariant(
    const Material& material,
    Rendering::VertexAttributeFlags vertexFlags,
    Rendering::PrimitiveTopology topology,
    Rendering::MaterialKeyword passKeywords,
    Rendering::FrontFace frontFace,
    ColorDepthTest depthTest,
    const Rendering::RenderGraph::RGContext& ctx)
{
    return GetOrCompileColorVariantImpl(material, vertexFlags, topology, passKeywords, frontFace, depthTest,
                                        ctx, m_InstancedVariantCache);
}

template <class Ctx>
std::pair<Rendering::PipelineHandle, const PipelineVariantCache::VariantServeUnit*>
PipelineVariantCache::GetOrCompileDepthInstancedVariantImpl(
    const Material& material,
    Rendering::VertexAttributeFlags vertexFlags,
    Rendering::PrimitiveTopology topology,
    Rendering::MaterialKeyword passKeywords,
    uint32_t samples,
    bool depthBiasEnable,
    bool depthClampEnable,
    Rendering::FrontFace frontFace,
    const Ctx& ctx)
{
    auto& cache = m_DepthInstancedVariantCache;
    const InstancedVariantKey key = MakeDepthVariantKey(material, vertexFlags, samples, passKeywords, topology,
                                                        frontFace, depthBiasEnable, depthClampEnable);

    const uint32_t materialVersion = material.GetVersion();
    const uint32_t materialIndex = material.GetGpuSceneMaterialIndex();
    const uint64_t epoch = m_CacheEpoch.load(std::memory_order_acquire);

    // A2.4-D6: L1-first, then shared_lock find (see the color path).
    thread_local std::array<InstancedL1Slot, kVariantL1Slots> l1{};
    auto& slot = l1[VariantL1Index(InstancedVariantKeyHash{}(key))];
    if (slot.Epoch == epoch && slot.Entry != nullptr
        && slot.Key == key
        && slot.Entry->Current.PipelineId.IsValid()
        && slot.Entry->Current.MaterialVersion == materialVersion)
    {
        return ResolveWarmPipeline(material, key, *slot.Entry, materialIndex, ServedPassClass::Depth, ctx);
    }
    // Stale-serve, exactly as the color path: keep the previous depth pipeline
    // on screen while the edited material's replacement builds.
    const InstancedVariantEntry* staleEntry = nullptr;
    {
        std::shared_lock lock(m_CacheMutex);
        if (auto it = cache.find(key);
            it != cache.end() && it->second.Current.PipelineId.IsValid())
        {
            if (it->second.Current.MaterialVersion == materialVersion)
            {
                slot = {key, &it->second, epoch};
                return ResolveWarmPipeline(material, key, it->second, materialIndex, ServedPassClass::Depth, ctx);
            }
            staleEntry = &it->second;
        }
    }

    // Publish-gate (record worker): skip the cold compile, enqueue an async depth
    // variant compile (deduped), and skip the draw — the caller falls back to the
    // shared-depth pipeline or skips, and the per-material depth variant self-heals
    // once it lands. Read-only readiness check — populate runs serially in
    // MaterialSystem::BeginFrame (A2.4-P0-R); see the color path.
    if (!m_Materials->IsMaterialBuildContextReady())
        return staleEntry != nullptr
            ? ResolveWarmPipeline(material, key, *staleEntry, materialIndex, ServedPassClass::Depth, ctx)
            : std::pair<PipelineHandle, const VariantServeUnit*>{{}, nullptr};
    EnqueueVariantCompile(key, /*isDepth=*/true);
    if (staleEntry != nullptr)
        return ResolveWarmPipeline(material, key, *staleEntry, materialIndex, ServedPassClass::Depth, ctx);
    return {{}, nullptr};
}

std::pair<Rendering::PipelineHandle, const PipelineVariantCache::VariantServeUnit*>
PipelineVariantCache::GetOrCompileDepthInstancedVariant(
    const Material& material,
    Rendering::VertexAttributeFlags vertexFlags,
    Rendering::PrimitiveTopology topology,
    Rendering::MaterialKeyword passKeywords,
    uint32_t samples,
    bool depthBiasEnable,
    bool depthClampEnable,
    Rendering::FrontFace frontFace,
    const Rendering::RenderGraph::RGContext& ctx)
{
    assert(Rendering::HasKeyword(passKeywords, Rendering::MaterialKeyword::Instanced) &&
           "an entity depth head without Instanced reads the instanced push constants as a model matrix");
    return GetOrCompileDepthInstancedVariantImpl(material, vertexFlags, topology, passKeywords,
                                                 samples, depthBiasEnable, depthClampEnable,
                                                 frontFace, ctx);
}

const PipelineVariantCache::VariantServeUnit* PipelineVariantCache::FindOrRequestPrepassVariant(
    const Material& material,
    Rendering::VertexAttributeFlags vertexFlags,
    Rendering::PrimitiveTopology topology,
    Rendering::MaterialKeyword passKeywords,
    Rendering::FrontFace frontFace)
{
    // The key the camera prepass's own heads use: samples 0 (inherit the pass), no bias, no clamp.
    const InstancedVariantKey key =
        MakeDepthVariantKey(material, vertexFlags, 0u, passKeywords, topology, frontFace, false, false);
    {
        std::shared_lock lock(m_CacheMutex);
        if (auto it = m_DepthInstancedVariantCache.find(key);
            it != m_DepthInstancedVariantCache.end() && it->second.Current.PipelineId.IsValid() &&
            it->second.Current.MaterialVersion == material.GetVersion())
            return &it->second.Current;
    }
    if (m_Materials->IsMaterialBuildContextReady())
        EnqueueVariantCompile(key, /*isDepth=*/true);
    return nullptr;
}

ShaderCacheKey PipelineVariantCache::MakeShaderCacheKey(const Material& material,
                                                       const InstancedVariantKey& key) const
{
    // The SPIR-V cache key: the pass keywords (color: entity keywords; depth: GE_INSTANCED) ORed into the
    // material keywords, the mesh's vertex flags, and the custom-vertex-shader clamp, so every request for
    // one variant resolves to one global-cache entry.
    ShaderCacheKey cacheKey;
    cacheKey.VariantKey = material.GetVariantKey();
    cacheKey.VariantKey.materialKeywords |= key.PassKeywords;
    if (key.VertexFlags != Rendering::VertexAttributeFlags::None)
        cacheKey.VariantKey.vertexFlags = key.VertexFlags;
    const MaterialCompileSpec& spec = material.GetCompileSpec();
    if (spec.customVertexShader)
        Rendering::ApplyCustomVertexShaderClamp(cacheKey.VariantKey);
    cacheKey.Source = MakeShaderSourceKey(spec.surfaceShaderPath, spec.vertexModifierPath,
                                          material.GetMaterialAssetPath());
    return cacheKey;
}

bool PipelineVariantCache::ComputeCaptureProgramKey(const Material& material,
                                                    Rendering::VertexAttributeFlags vertexFlags,
                                                    std::string& outKey, std::vector<std::string>& errors) const
{
    // The device defines are process-wide compile-profile flags, not inputs of what the surface writes: left
    // out, so the editor and the build compute one key for one capture program.
    const InstancedVariantKey key =
        MakeColorVariantKey(material, vertexFlags, 1u, Rendering::MaterialKeyword::SurfaceCapture,
                            Rendering::PrimitiveTopology::TriangleList, Rendering::FrontFace::CounterClockwise,
                            ColorDepthTest::Material);
    const ShaderCacheKey cacheKey = MakeShaderCacheKey(material, key);
    Rendering::MaterialBuildContext context = m_Materials->m_MaterialBuildContext;
    MaterialShaderPackageBuilder builder(CompileSpecDocument(material.GetCompileSpec()),
                                         CompileBuildMaterialPath(context, cacheKey, material.GetMaterialAssetPath()),
                                         material.GetName(), context);
    return builder.ComputeProgramKey(cacheKey.VariantKey.materialKeywords, cacheKey.VariantKey.vertexFlags,
                                     Rendering::kDeviceDefines, outKey, errors);
}

const PipelineVariantCache::VariantServeUnit* PipelineVariantCache::FindOrRequestCaptureVariant(
    const Material& material,
    Rendering::VertexAttributeFlags vertexFlags,
    Rendering::PrimitiveTopology topology,
    Rendering::FrontFace frontFace)
{
    // GetOrCompileColorVariant's key for the bake's single-sample pass, so the record finds this entry.
    const InstancedVariantKey key =
        MakeColorVariantKey(material, vertexFlags, 1u, Rendering::MaterialKeyword::SurfaceCapture, topology,
                            frontFace, ColorDepthTest::Material);
    {
        std::shared_lock lock(m_CacheMutex);
        if (auto it = m_InstancedVariantCache.find(key);
            it != m_InstancedVariantCache.end() && it->second.Current.PipelineId.IsValid() &&
            it->second.Current.MaterialVersion == material.GetVersion())
            return &it->second.Current;
    }
    if (m_Materials->IsMaterialBuildContextReady())
        EnqueueVariantCompile(key, /*isDepth=*/false);
    return nullptr;
}

bool PipelineVariantCache::EnsureConcreteWarm(const Material& material,
                                              Rendering::GraphicsPipelineId id,
                                              const Rendering::PipelineFormatKey& fk)
{
    if (!id.IsValid() || fk.DepthFormat == Rendering::TextureFormat{})
        return false;
    const Rendering::IDevice* device = m_Materials->GetDevice();
    if (device->TryGetWarmGraphicsPipeline(id, fk).IsValid())
        return true;
    // Builds on a prewarm worker (inline with no job system), once: a build that produced nothing is
    // not requested again, so a pipeline the device cannot build stays cold.
    RequestConcreteWarm(material, id, fk, nullptr);
    return device->TryGetWarmGraphicsPipeline(id, fk).IsValid();
}

void PipelineVariantCache::EnqueueEviction(const Material* mat)
{
    std::lock_guard lock(m_PendingVariantCacheEvictionsMutex);
    m_PendingVariantCacheEvictions.push_back(mat);
}

size_t PipelineVariantCache::PendingEvictionCount() const
{
    std::lock_guard lock(m_PendingVariantCacheEvictionsMutex);
    return m_PendingVariantCacheEvictions.size();
}

void PipelineVariantCache::DrainPendingEvictions()
{
    // Render-thread-only. Move the pending list under the mutex into a local
    // so the four cache walks happen without holding the cross-thread lock.
    std::vector<const Material*> evictions;
    {
        std::lock_guard lock(m_PendingVariantCacheEvictionsMutex);
        evictions.swap(m_PendingVariantCacheEvictions);
    }
    if (evictions.empty())
        return;

    // Walk each cache once and drop every row whose key.material is in the
    // pending set. Cache sizes are bounded by the interactive scene's
    // material count, so the O(cache * pending) scan is cheap relative to
    // typical eviction frequency (asset reload / GC, not per-draw).
    const auto eraseInstancedKey = [&evictions](auto& cache) {
        for (auto it = cache.begin(); it != cache.end(); )
        {
            const bool drop = std::find(evictions.begin(), evictions.end(), it->first.material)
                              != evictions.end();
            it = drop ? cache.erase(it) : std::next(it);
        }
    };
    // Erase under the exclusive lock (the maps are shared with A2.4 record
    // workers) and move to a fresh epoch so per-thread L1 slots that cached
    // pointers into the erased nodes are retired on their next probe. Runs
    // serially at frame start, before the record window opens.
    {
        std::unique_lock lock(m_CacheMutex);
        eraseInstancedKey(m_InstancedVariantCache);
        eraseInstancedKey(m_DepthInstancedVariantCache);
        m_CacheEpoch.store(NextCacheEpoch(), std::memory_order_release);
    }
    m_ColorKeyFormats.EraseIf([&evictions](const InstancedVariantKey& key, const auto&)
                              { return std::find(evictions.begin(), evictions.end(), key.material) != evictions.end(); });
}

void PipelineVariantCache::EnqueueVariantCompile(const InstancedVariantKey& key, bool isDepth)
{
    // Record-worker cold-miss handoff. Dedupe against the in-flight set: a key
    // stays in its set from here until its compile completes, so a variant that is
    // still compiling (or already queued this frame) is requested exactly once.
    std::lock_guard lock(m_PendingVariantMutex);
    auto& inFlight = isDepth ? m_DepthCompilesInFlight : m_ColorCompilesInFlight;
    if (!inFlight.insert(key).second)
        return;
    m_PendingVariantCompiles.push_back({key, isDepth});
}

size_t PipelineVariantCache::PendingVariantCompileCount() const
{
    std::lock_guard lock(m_PendingVariantMutex);
    return m_PendingVariantCompiles.size();
}

bool PipelineVariantCache::HasPipelineBuildsInFlight(const Material& material) const
{
    // A key stays in its in-flight set from the miss until the serial apply
    // has inserted its cache entry (see EnqueueVariantCompile).
    const auto ofMaterial = [&material](const InstancedVariantKey& key)
    { return key.material == &material; };
    {
        std::lock_guard lock(m_PendingVariantMutex);
        if (std::any_of(m_ColorCompilesInFlight.begin(), m_ColorCompilesInFlight.end(), ofMaterial) ||
            std::any_of(m_DepthCompilesInFlight.begin(), m_DepthCompilesInFlight.end(), ofMaterial))
            return true;
    }
    std::vector<std::pair<Rendering::GraphicsPipelineId, Rendering::PipelineFormatKey>> awaited;
    {
        std::lock_guard lock(m_ConcreteWarmMutex);
        for (const auto& [warmKey, wait] : m_ConcreteWarmWaits)
            if (std::find(wait.Materials.begin(), wait.Materials.end(), &material) != wait.Materials.end())
                awaited.emplace_back(wait.Id, wait.FormatKey);
    }
    // Asked outside the lock, as a request: a build the device dropped unrun is
    // queued again, since the material still waits on it.
    Rendering::IDevice* device = m_Materials->GetDevice();
    return std::any_of(awaited.begin(), awaited.end(),
                       [device](const auto& pipeline)
                       {
                           return device->RequestGraphicsPipeline(pipeline.first, pipeline.second) ==
                                  Rendering::PipelineBuildState::Pending;
                       });
}

bool PipelineVariantCache::HasAnyPipelineBuildsInFlight() const
{
    {
        std::lock_guard lock(m_PendingVariantMutex);
        if (!m_ColorCompilesInFlight.empty() || !m_DepthCompilesInFlight.empty())
            return true;
    }
    std::lock_guard lock(m_ConcreteWarmMutex);
    return !m_ConcreteWarmWaits.empty();
}

struct PipelineVariantCache::LoadReport
{
    static SceneLoadTracker::GateReport Evaluate(const PipelineVariantCache& cache);

    SceneLoadTracker::Category Category;
    SceneLoadTracker::Gate Gate;
};

void PipelineVariantCache::ReportLoadingWork(SceneLoadTracker& tracker)
{
    auto report = std::make_shared<LoadReport>();
    report->Category = tracker.RegisterCategory(
        {.Id = "shader.variant", .Label = "Compiling shaders", .Unit = SceneLoadTracker::CostUnit::Variants});
    report->Gate = report->Category.RegisterGate([this] { return LoadReport::Evaluate(*this); });
    m_LoadReport = std::move(report);
}

void PipelineVariantCache::StopReportingLoadingWork()
{
    m_LoadReport.reset();
}

SceneLoadTracker::GateReport PipelineVariantCache::LoadReport::Evaluate(const PipelineVariantCache& cache)
{
    // A submitted compile is a ticket until its worker returns; the gate counts the stages
    // before and after it. The pipeline builds a published variant asks for are gpu.pipeline's.
    std::size_t waiting = 0;
    {
        std::lock_guard lock(cache.m_PendingVariantMutex);
        waiting = cache.m_PendingVariantCompiles.size() + cache.m_PendingVariantPublishes.size();
    }
    if (waiting == 0)
        return {};
    return {.State = SceneLoadTracker::GateState::Waiting,
            .Reason = "draw variants wait for their compile to be submitted or published",
            .Pending = waiting};
}

void PipelineVariantCache::ReleaseVariantCompile(const InstancedVariantKey& key, bool isDepth)
{
    {
        std::lock_guard lock(m_PendingVariantMutex);
        (isDepth ? m_DepthCompilesInFlight : m_ColorCompilesInFlight).erase(key);
    }
}

void PipelineVariantCache::PurgePendingVariantCompiles(const Material* mat)
{
    std::lock_guard lock(m_PendingVariantMutex);
    std::erase_if(m_PendingVariantCompiles,
                  [mat](const PendingVariantCompile& p) { return p.Key.material == mat; });
    std::erase_if(m_PendingVariantPublishes,
                  [mat](const PendingVariantPublish& p) { return p.Key.material == mat; });
    std::erase_if(m_ColorCompilesInFlight,
                  [mat](const InstancedVariantKey& k) { return k.material == mat; });
    std::erase_if(m_DepthCompilesInFlight,
                  [mat](const InstancedVariantKey& k) { return k.material == mat; });
    std::erase_if(m_WarmColorFormats, [mat](const auto& entry) { return entry.first.material == mat; });
    std::erase_if(m_WarmDepthFormats, [mat](const auto& entry) { return entry.first.material == mat; });
    // The backend build itself continues: it is keyed by pipeline, and other
    // materials may wait on it.
    std::lock_guard warmLock(m_ConcreteWarmMutex);
    for (auto& [warmKey, wait] : m_ConcreteWarmWaits)
    {
        std::erase(wait.Materials, mat);
        std::erase_if(wait.ColorKeys, [mat](const InstancedVariantKey& key) { return key.material == mat; });
    }
    std::erase_if(m_ColorBuildsAsked, [mat](const auto& entry) { return entry.first.material == mat; });
}

void PipelineVariantCache::SubmitPendingVariantCompiles()
{
    // A new twin rule warms the twins of the variants built before it: a key that became warm while no rule held.
    if (m_TwinRule != m_AppliedTwinRule)
    {
        m_AppliedTwinRule = m_TwinRule;
        WarmTwinsOfLiveVariants();
    }
    // The twin of each colour compile a draw queued joins the compiles submitted below.
    if (m_AppliedTwinRule.Toggled != Rendering::MaterialKeyword::None)
        EnqueueTwinsOfQueuedCompiles();

    std::vector<PendingVariantCompile> pending;
    {
        std::lock_guard lock(m_PendingVariantMutex);
        pending.swap(m_PendingVariantCompiles);
    }
    if (pending.empty())
        return;

    // Reconstruct compile inputs from the (process-lifetime) Material on this serial
    // thread. If the build context isn't ready the compile can't run: requeue (the
    // in-flight markers stay set, so a record re-miss won't duplicate) and retry
    // next frame once BeginFrame's EnsureMaterialBuildContextReady lands.
    if (!m_Materials->IsMaterialBuildContextReady())
    {
        std::lock_guard lock(m_PendingVariantMutex);
        m_PendingVariantCompiles.insert(m_PendingVariantCompiles.end(),
                                        pending.begin(), pending.end());
        return;
    }

    // The published build context, shared by the requests of this drain. It is immutable:
    // a later change of the live context does not reach a compile of this drain.
    const std::shared_ptr<const Rendering::MaterialBuildContext> buildContext =
        m_Materials->m_PublishedMaterialBuildContext;

    // Color-before-depth: the visible color variant warms first; the depth (shadow/
    // prepass) variant can trail a frame. stable_partition keeps intra-class order.
    std::stable_partition(pending.begin(), pending.end(),
                          [](const PendingVariantCompile& compile) { return !compile.IsDepth; });

    // With the job system up, this drain submits every request to the compile gate, and the
    // gate bounds how many run. Without it (headless, tests), each compile runs inline.
    const bool async = m_Materials->CanSubmitAsyncBaseCompile();

    size_t index = 0;
    try
    {
        for (; index < pending.size(); ++index)
        {
            const auto& request = pending[index];
            const Material* material = request.Key.material;
            // Process-lifetime dependency: production never frees a material mid-
            // session (Unregister is test-only + main-thread; the PreUnregisterCallback
            // purges this queue before any free via PurgePendingVariantCompiles). A
            // future off-main free would UAF this deref — the purge is the defense.
            assert(material != nullptr && "variant compile request for a null material");
            const Rendering::GraphicsPipelineId baseId = material->GetGraphicsPipelineId();
            // Color variants copy the base template; without a valid base (evicted /
            // recompiled since the miss) drop + clear the marker so a later miss
            // re-requests. Depth variants don't reference the base template.
            if (!request.IsDepth && !baseId.IsValid())
            {
                std::lock_guard lock(m_PendingVariantMutex);
                m_ColorCompilesInFlight.erase(request.Key);
                continue;
            }
            VariantCompileRequest job{};
            job.Key = request.Key;
            job.IsDepth = request.IsDepth;
            job.MaterialVersion = material->GetVersion();
            job.MaterialGuid = material->GetGuid();
            job.RegistrationGeneration =
                m_Materials->Registry().GetRegistrationGeneration(job.MaterialGuid);
            job.Name = material->GetName();
            job.MaterialAssetPath = material->GetMaterialAssetPath();
            job.Spec = material->GetCompileSpec();
            job.BaseGraphicsPipelineId = baseId;
            job.BuildContext = buildContext;
            job.CacheKey = MakeShaderCacheKey(*material, request.Key);

            if (async)
            {
                try
                {
                    std::function<void()> compile = [this, job]() mutable
                    {
                        if (job.IsDepth)
                            RunDepthVariantCompile(job);
                        else
                            RunColorVariantCompile(job);
                    };
                    if (m_LoadReport)
                        compile = m_LoadReport->Category.Track(job.Name, SceneLoadTracker::Need::Frame,
                                                               std::move(compile));
                    m_Materials->SubmitTrackedPrewarm(std::move(compile));
                }
                catch (...)
                {
                    // Submit failed: the worker never runs, so release here.
                    ReleaseVariantCompile(request.Key, request.IsDepth);
                    throw;
                }
            }
            else if (job.IsDepth)
            {
                RunDepthVariantCompile(job);
            }
            else
            {
                RunColorVariantCompile(job);
            }
        }
    }
    catch (...)
    {
        // An inline Run* (headless) threw: its own guard cleared its marker.
        // Requeue the UNPROCESSED remainder so their markers aren't wedged.
        RequeueRemainder(pending, index + 1);
        throw;
    }
}

void PipelineVariantCache::RequeueRemainder(const std::vector<PendingVariantCompile>& pending, size_t first)
{
    if (first >= pending.size())
        return;
    std::lock_guard lock(m_PendingVariantMutex);
    m_PendingVariantCompiles.insert(m_PendingVariantCompiles.end(),
                                    pending.begin() + static_cast<std::ptrdiff_t>(first), pending.end());
}

void PipelineVariantCache::EnqueueTwinsOfQueuedCompiles()
{
    std::vector<InstancedVariantKey> queued;
    {
        std::lock_guard lock(m_PendingVariantMutex);
        for (const PendingVariantCompile& compile : m_PendingVariantCompiles)
            if (!compile.IsDepth)
                queued.push_back(compile.Key);
    }
    for (const InstancedVariantKey& key : queued)
        if (const std::optional<InstancedVariantKey> twin = MakeTwinKey(key);
            twin && !FindPublishedPipeline(m_InstancedVariantCache, *twin).IsValid())
            EnqueueVariantCompile(*twin, /*isDepth=*/false);
}

void PipelineVariantCache::InsertVariantEntry(
    VariantCacheMap& cache, const InstancedVariantKey& key,
    Rendering::GraphicsPipelineId pipelineId, uint32_t materialVersion,
    std::vector<Rendering::DescriptorSetLayoutId> setLayouts,
    std::shared_ptr<Rendering::ShaderMeta> meta)
{
    std::unique_lock lock(m_CacheMutex);
#if GE_DEBUG_INSTRUMENTATION
    m_InsertLockHeldDebug = true;
#endif
    auto it = cache.find(key);
    if (it != cache.end()
        && it->second.Current.PipelineId.IsValid()
        && it->second.Current.MaterialVersion == materialVersion)
    {
        // Another publish already landed this key (device dedup gave both the
        // same id) — keep the existing node.
    }
    else
    {
        AssertInsertLockHeld();
        auto [it2, inserted] = cache.try_emplace(key);
        auto& cached = it2->second;
        // Republish (hot reload): keep the replaced unit whole. Its concrete
        // pipelines are already built for the passes that drew it, so the record
        // thread serves {pipeline, meta, layouts} from it — coherently — while a
        // worker builds the new pipeline's backend state.
        const bool republish = cached.Current.PipelineId.IsValid()
            && cached.Current.PipelineId.Value != pipelineId.Value;
        if (republish)
            cached.Previous = std::move(cached.Current);
        cached.Current.PipelineId  = pipelineId;
        cached.Current.SetLayouts  = std::move(setLayouts);
        cached.Current.VariantMeta = std::move(meta);
        cached.Current.MaterialVersion = materialVersion;
        // Retire L1 slots stamped against the previous publication so their next
        // probe re-finds the node under the lock. This runs in the serial window
        // (phase-separated from record), so the bump is slot hygiene, not a
        // data-race guard. A NEW key needs no bump — nothing can hold a slot for
        // it — which keeps the L1 intact through a cold scene load.
        if (republish)
            m_CacheEpoch.store(NextCacheEpoch(), std::memory_order_release);
    }
#if GE_DEBUG_INSTRUMENTATION
    m_InsertLockHeldDebug = false;
#endif
}

void PipelineVariantCache::QueueVariantPublish(PendingVariantPublish&& publish)
{
    std::lock_guard lock(m_PendingVariantMutex);
    m_PendingVariantPublishes.push_back(std::move(publish));
}

void PipelineVariantCache::ApplyPendingVariantPublishes()
{
    std::vector<PendingVariantPublish> pending;
    {
        std::lock_guard lock(m_PendingVariantMutex);
        if (m_PendingVariantPublishes.empty())
            return;
        pending.swap(m_PendingVariantPublishes);
    }
    for (auto& rec : pending)
    {
        // Drop the record unless its GUID is still bound under the generation the
        // compile was submitted for. Key.material can be a freed address that a
        // new Material reuses, so the apply never trusts it.
        const uint64_t currentGeneration =
            m_Materials->Registry().GetRegistrationGeneration(rec.MaterialGuid);
        if (currentGeneration == 0 || currentGeneration != rec.RegistrationGeneration)
            continue;
        InsertVariantEntry(rec.IsDepth ? m_DepthInstancedVariantCache : m_InstancedVariantCache,
                           rec.Key, rec.PipelineId, rec.MaterialVersion,
                           std::move(rec.SetLayouts), std::move(rec.VariantMeta));
        m_Materials->NotePipelineReady();
        // Marker erase strictly AFTER the insert: a record worker that misses the
        // cache must always find the marker set, or it would re-enqueue a variant
        // that is already compiled.
        std::vector<Rendering::PipelineFormatKey> warmFormats;
        {
            std::lock_guard lock(m_PendingVariantMutex);
            (rec.IsDepth ? m_DepthCompilesInFlight : m_ColorCompilesInFlight).erase(rec.Key);
            auto& pendingWarmFormats = rec.IsDepth ? m_WarmDepthFormats : m_WarmColorFormats;
            if (auto it = pendingWarmFormats.find(rec.Key); it != pendingWarmFormats.end())
            {
                warmFormats = std::move(it->second);
                pendingWarmFormats.erase(it);
            }
        }
        // A scene-warmed variant's pipeline builds for the passes it was warmed for.
        for (const Rendering::PipelineFormatKey& fk : warmFormats)
            RequestConcreteWarm(*rec.Key.material, rec.PipelineId, fk, nullptr);
        FireVariantPublished(rec.MaterialGuid);
    }
}

void PipelineVariantCache::RunColorVariantCompile(const VariantCompileRequest& req)
{
    // RAII: every failure exit (an early return or a throw) clears the in-flight marker, so a key
    // is never wedged dark. On success the serial apply erases the marker after it inserts the
    // entry, so a record worker never sees a miss without a marker.
    struct ReleaseScope
    {
        PipelineVariantCache* Self;
        const VariantCompileRequest* Req;
        bool PublishQueued = false;
        ~ReleaseScope()
        {
            if (!PublishQueued)
                Self->ReleaseVariantCompile(Req->Key, Req->IsDepth);
        }
    } releaseScope{this, &req};

    const auto tCompile0 = std::chrono::high_resolution_clock::now();
    auto variant = m_Materials->m_ShaderCompilationCache.GetOrCompile(
        req.CacheKey, req.Spec, *req.BuildContext, req.Name, req.MaterialAssetPath,
        m_Materials->GetDevice()->PreferredShaderSource());
    if (!variant || variant->vertexBytes.empty())
        return; // transient (context cold) or genuine failure — the scope re-opens the key

    Rendering::GraphicsPipelineDesc gd{};
    gd.Kind = Rendering::GraphicsPipelineKind::VertexFragment;
    gd.VertexShader = std::shared_ptr<const std::vector<uint8_t>>(variant, &variant->vertexBytes);
    gd.PixelShader  = std::shared_ptr<const std::vector<uint8_t>>(variant, &variant->fragmentBytes);

    Rendering::BuildVertexLayoutFromFlags(req.Key.VertexFlags, gd);

    // Copy the base template's raster/depth/blend by value off the device cache
    // (thread-safe). By value, NOT the Lookup pointer: a concurrent intern can
    // reallocate the device's entry vector and dangle it. The copied blend array
    // is sized to the BASE variant's outputs, which say nothing about this
    // variant's — ApplyShaderMetaToGraphicsDesc below grows it to match the
    // keyword-enabled MRT outputs this fragment shader actually writes.
    Rendering::GraphicsPipelineDesc base{};
    if (m_Materials->GetDevice()->CopyGraphicsPipeline(req.BaseGraphicsPipelineId, base))
    {
        gd.Rasterization = base.Rasterization;
        gd.DepthStencil  = base.DepthStencil;
        gd.ColorBlend    = base.ColorBlend;
    }
    gd.DepthStencil.depthWriteEnable =
        ColorVariantWritesDepth(gd.DepthStencil.depthWriteEnable, req.Key.PassKeywords);
    // A Mask head whose coverage the prepass wrote keeps only the samples the prepass wrote at its
    // own depth: the cut-away texels fail here, before the fragment shader runs.
    if (req.Key.DepthTest == ColorDepthTest::EqualToPrepass)
    {
        gd.DepthStencil.depthCompareOp = Rendering::CompareOp::Equal;
        gd.DepthStencil.depthWriteEnable = false;
    }
    // Front face is keyed per variant (mirrored instances draw flipped).
    gd.Rasterization.frontFace = req.Key.Winding;
    gd.Topology = req.Key.Topology;
    gd.DebugName = req.Name;

    // Set 1 is the material texture set, in whichever form this device's
    // indexing mode takes.
    auto patchLayout = [this](uint32_t setIndex, Rendering::DescriptorSetLayoutDesc& dsl) {
        if (setIndex == 1)
            dsl = CreateMaterialTextureSetLayout(m_Materials->GetDevice());
    };

    std::string applyErr;
    if (!Rendering::MaterialHelper::ApplyShaderMetaToGraphicsDesc(
            *m_Materials->GetDevice(), *variant->meta, gd,
            Rendering::MaterialBuilder::MergeMode::Auto,
            {true, 128}, patchLayout, &applyErr))
    {
        Logger::Log::Warning("RunColorVariantCompile '{}': failed to apply shader meta: {}",
                             req.Name, applyErr);
        return;
    }

    // Runtime-contract PC: V|F @ 128 bytes regardless of meta reflection.
    gd.PushConstants.Size      = 128;
    gd.PushConstants.StageMask = Rendering::kShaderStageVertex | Rendering::kShaderStageFragment;

    // SSSR's adapter writes four colour outputs: colour, normal-roughness,
    // specular weight and specular radiance. A cooked lookup that silently
    // resolved a 1-output row interns a legal pipeline whose extra pass targets
    // are write-masked off — classify then rejects every pixel.
    constexpr uint32_t kSssrColorAttachmentCount = 4;
    if (Rendering::HasKeyword(req.Key.PassKeywords, Rendering::MaterialKeyword::SSSRNormalRoughness)
        && gd.ColorBlend.attachments.size() < kSssrColorAttachmentCount)
    {
        Logger::Log::Warning(
            "RunColorVariantCompile '{}': SSSR variant interned with {} color attachments "
            "(kw={:#x}); expected {} (color, normal-roughness, specular weight, specular radiance)",
            req.Name, static_cast<uint32_t>(gd.ColorBlend.attachments.size()),
            static_cast<uint64_t>(req.Key.PassKeywords), kSssrColorAttachmentCount);
    }
    Pipeline::ReflectionsProvider::ApplyTransmissivePassWriteMasks(req.Key.PassKeywords, gd.ColorBlend);
    // The far representation's bake keeps the nearest surface's channels, whatever the material blends.
    if (Rendering::HasKeyword(req.Key.PassKeywords, Rendering::MaterialKeyword::SurfaceCapture))
    {
        gd.DepthStencil.depthTestEnable = true;
        gd.DepthStencil.depthWriteEnable = true;
        gd.DepthStencil.depthCompareOp = Rendering::ReverseZ::kNearerOrEqual;
        for (Rendering::ColorBlendAttachmentState& attachment : gd.ColorBlend.attachments)
            attachment = Rendering::ColorBlendAttachmentState{};
    }

    std::vector<Rendering::DescriptorSetLayoutId> setLayouts = gd.DescriptorSetLayouts;
    const auto pipelineId = m_Materials->GetDevice()->InternGraphicsPipeline(std::move(gd));
    if (!pipelineId.IsValid())
    {
        Logger::Log::Warning("RunColorVariantCompile '{}': failed to intern graphics pipeline",
                             req.Name);
        return;
    }

    // Hand the compiled unit to the serial frame-begin apply. The worker must
    // not write the live cache node: record threads read entry fields and hold
    // stale-serve pointers without the lock, which is safe only because every
    // node write happens in the serial window (ApplyPendingVariantPublishes),
    // phase-separated from record exactly like the eviction drain.
    QueueVariantPublish({req.Key, pipelineId, req.MaterialVersion,
                         std::move(setLayouts), variant->meta,
                         req.MaterialGuid, req.RegistrationGeneration, /*IsDepth=*/false});
    releaseScope.PublishQueued = true;

    m_AsyncVariantCompilesTotal.fetch_add(1, std::memory_order_relaxed);
    Logger::Log::Trace(
        "[VariantWarm] color '{}' vf={:#x} kw={:#x}: {:.1f}ms (background)",
        req.Name, static_cast<uint32_t>(req.Key.VertexFlags),
        static_cast<uint64_t>(req.Key.PassKeywords),
        std::chrono::duration<double, std::milli>(
            std::chrono::high_resolution_clock::now() - tCompile0).count());
}

void PipelineVariantCache::RunDepthVariantCompile(const VariantCompileRequest& req)
{
    // RAII marker release on failure exits only: see RunColorVariantCompile.
    struct ReleaseScope
    {
        PipelineVariantCache* Self;
        const VariantCompileRequest* Req;
        bool PublishQueued = false;
        ~ReleaseScope()
        {
            if (!PublishQueued)
                Self->ReleaseVariantCompile(Req->Key, Req->IsDepth);
        }
    } releaseScope{this, &req};

    const auto tCompile0 = std::chrono::high_resolution_clock::now();
    auto variant = m_Materials->m_ShaderCompilationCache.GetOrCompile(
        req.CacheKey, req.Spec, *req.BuildContext, req.Name, req.MaterialAssetPath,
        m_Materials->GetDevice()->PreferredShaderSource());
    if (!variant || variant->vertexBytes.empty())
        return; // transient or genuine failure — the scope re-opens the key

    const DepthFragmentMode fragmentMode =
        Rendering::HasKeyword(req.Key.PassKeywords, Rendering::MaterialKeyword::MotionVectors)
            ? DepthFragmentMode::MotionColor
        : Rendering::HasKeyword(req.Key.PassKeywords, Rendering::MaterialKeyword::DepthOnlyTransmissionColor)
            ? DepthFragmentMode::GlassTintColor
        : Rendering::HasKeyword(req.Key.PassKeywords, Rendering::MaterialKeyword::DepthOnlyFragment)
            ? DepthFragmentMode::CoverageDiscard
            : DepthFragmentMode::None;
    // Under the compatibility profile a fragment-less pipeline declares, and the binder walks, only
    // what its vertex stage reads (CompatVertexStageDepthMeta). Desktop keeps the variant's meta.
    std::shared_ptr<Rendering::ShaderMeta> compatMeta;
    if (fragmentMode == DepthFragmentMode::None && variant->meta && Rendering::IsCompatShaderProfile())
        compatMeta = std::make_shared<Rendering::ShaderMeta>(CompatVertexStageDepthMeta(*variant->meta));
    // Material params are always bindless (D1), so set 1 is always patched.
    const auto pipelineId = InternDepthPipelineId(
        variant, req.Key.VertexFlags, req.Key.Topology, req.Key.CullMode,
        req.Key.DepthBiasEnable, req.Key.DepthClampEnable, req.Key.Winding, fragmentMode,
        /*patchBindlessTextureSet=*/true, req.Name + ".Depth", compatMeta.get());
    if (!pipelineId.IsValid())
        return;

    // Snapshot set-layout ids off the device cache by value (a concurrent intern can
    // reallocate + dangle the Lookup pointer).
    std::vector<Rendering::DescriptorSetLayoutId> setLayouts;
    Rendering::GraphicsPipelineDesc dsDesc{};
    if (m_Materials->GetDevice()->CopyGraphicsPipeline(pipelineId, dsDesc))
        setLayouts = std::move(dsDesc.DescriptorSetLayouts);

    // Hand the compiled unit to the serial apply (see RunColorVariantCompile).
    QueueVariantPublish({req.Key, pipelineId, req.MaterialVersion,
                         std::move(setLayouts), compatMeta ? std::move(compatMeta) : variant->meta,
                         req.MaterialGuid, req.RegistrationGeneration, /*IsDepth=*/true});
    releaseScope.PublishQueued = true;

    m_AsyncVariantCompilesTotal.fetch_add(1, std::memory_order_relaxed);
    Logger::Log::Trace(
        "[VariantWarm] depth '{}' vf={:#x} kw={:#x}: {:.1f}ms (background)",
        req.Name, static_cast<uint32_t>(req.Key.VertexFlags),
        static_cast<uint64_t>(req.Key.PassKeywords),
        std::chrono::duration<double, std::milli>(
            std::chrono::high_resolution_clock::now() - tCompile0).count());
}

PipelineVariantCache::InstancedVariantKey
PipelineVariantCache::EnqueueColorVariantCompileForTesting(
    const Material& material, Rendering::VertexAttributeFlags vertexFlags,
    Rendering::PrimitiveTopology topology, Rendering::MaterialKeyword passKeywords,
    uint32_t sampleCount, Rendering::FrontFace frontFace, ColorDepthTest depthTest)
{
    InstancedVariantKey key{
        &material, vertexFlags, sampleCount, passKeywords, topology,
        material.IsDoubleSided()
            ? static_cast<Rendering::CullModeFlags>(Rendering::CullModeFlagBits::None)
            : m_Materials->DebugCullMode(),
        frontFace};
    key.DepthTest = depthTest;
    EnqueueVariantCompile(key, /*isDepth=*/false);
    return key;
}

bool PipelineVariantCache::HasColorVariantForTesting(const InstancedVariantKey& key) const
{
    std::shared_lock lock(m_CacheMutex);
    auto it = m_InstancedVariantCache.find(key);
    return it != m_InstancedVariantCache.end() && it->second.Current.PipelineId.IsValid();
}

void PipelineVariantCache::RequestColorBuildForTesting(const InstancedVariantKey& key,
                                                       const Rendering::PipelineFormatKey& fk)
{
    RequestConcreteWarm(*key.material, FindPublishedPipeline(m_InstancedVariantCache, key), fk, &key);
}

void PipelineVariantCache::EnqueueColorVariantPublishForTesting(
    const InstancedVariantKey& key, Rendering::GraphicsPipelineId pipelineId,
    uint32_t materialVersion, const GUID& materialGuid, uint64_t registrationGeneration)
{
    PendingVariantPublish publish{};
    publish.Key = key;
    publish.PipelineId = pipelineId;
    publish.MaterialVersion = materialVersion;
    publish.MaterialGuid = materialGuid;
    publish.RegistrationGeneration = registrationGeneration;
    publish.IsDepth = false;
    QueueVariantPublish(std::move(publish));
}

PipelineVariantCache::VariantEntrySnapshotForTesting
PipelineVariantCache::SnapshotColorVariantForTesting(const InstancedVariantKey& key) const
{
    std::shared_lock lock(m_CacheMutex);
    auto it = m_InstancedVariantCache.find(key);
    if (it == m_InstancedVariantCache.end())
        return {};
    return {it->second.Current.PipelineId, it->second.Previous.PipelineId,
            it->second.Current.MaterialVersion, it->second.Previous.MaterialVersion};
}

PipelineVariantCache::InstancedVariantKey
PipelineVariantCache::EnqueueDepthVariantCompileForTesting(
    const Material& material, Rendering::VertexAttributeFlags vertexFlags,
    Rendering::PrimitiveTopology topology, Rendering::MaterialKeyword passKeywords,
    uint32_t sampleCount, bool depthBiasEnable, bool depthClampEnable,
    Rendering::FrontFace frontFace)
{
    InstancedVariantKey key{
        &material, vertexFlags, sampleCount, passKeywords, topology,
        material.IsDoubleSided()
            ? static_cast<Rendering::CullModeFlags>(Rendering::CullModeFlagBits::None)
            : m_Materials->DebugCullMode(),
        frontFace, depthBiasEnable, depthClampEnable};
    EnqueueVariantCompile(key, /*isDepth=*/true);
    return key;
}

bool PipelineVariantCache::HasDepthVariantForTesting(const InstancedVariantKey& key) const
{
    std::shared_lock lock(m_CacheMutex);
    auto it = m_DepthInstancedVariantCache.find(key);
    return it != m_DepthInstancedVariantCache.end() && it->second.Current.PipelineId.IsValid();
}

void PipelineVariantCache::OnDeviceRebuilt()
{
    std::lock_guard lock(m_ConcreteWarmMutex);
    m_ConcreteWarmWaits.clear();
    m_ColorBuildsAsked.clear();
}

void PipelineVariantCache::AssertInsertLockHeld() const noexcept
{
#if GE_DEBUG_INSTRUMENTATION
    assert(m_InsertLockHeldDebug
           && "PipelineVariantCache cold insert without holding m_CacheMutex "
              "exclusively (A2.4-D6 requires inserts under the unique_lock).");
#endif
}

Rendering::GraphicsPipelineId PipelineVariantCache::InternDepthPipelineId(
    const std::shared_ptr<const SharedShaderVariant>& variant,
    Rendering::VertexAttributeFlags vertexFlags,
    Rendering::PrimitiveTopology topology,
    Rendering::CullModeFlags cullMode,
    bool depthBiasEnable,
    bool depthClampEnable,
    Rendering::FrontFace frontFace,
    DepthFragmentMode fragmentMode,
    bool patchBindlessTextureSet,
    std::string debugName,
    const Rendering::ShaderMeta* declaredMeta)
{
    // Every fragment mode needs the composed fragment SPIR-V; the two colour
    // modes add an attachment and turn depth-write off.
    const bool includeFragment = fragmentMode != DepthFragmentMode::None;
    const bool colorTint       = fragmentMode == DepthFragmentMode::GlassTintColor;
    const bool motionColor     = fragmentMode == DepthFragmentMode::MotionColor;

    Rendering::GraphicsPipelineDesc gd{};
    gd.Kind = Rendering::GraphicsPipelineKind::VertexFragment;
    gd.VertexShader = std::shared_ptr<const std::vector<uint8_t>>(variant, &variant->vertexBytes);
    if (includeFragment && variant && !variant->fragmentBytes.empty())
        gd.PixelShader = std::shared_ptr<const std::vector<uint8_t>>(variant, &variant->fragmentBytes);

    Rendering::BuildVertexLayoutFromFlags(vertexFlags, gd);

    // Depth/shadow shaders consume only a subset of the mesh's attributes
    // (position; +joints/weights when skinned; +uv0 for alpha-tested depth).
    // BuildVertexLayoutFromFlags declares the full mesh layout, so the unread
    // attributes trip "vertex attribute at location N not consumed by vertex
    // shader" validation warnings. Drop attributes the depth shader doesn't read,
    // keyed off its reflected vertex inputs. Bindings/strides are left intact so
    // the consumed (interleaved) attributes still read at the correct offsets;
    // this is rendering-neutral (the GPU already ignored the unread attributes).
    if (variant && variant->meta)
    {
        if (auto vsIt = variant->meta->Stages.find("vs"); vsIt != variant->meta->Stages.end())
        {
            FlatSet<uint32_t> consumed;
            for (const auto& in : vsIt->second.Inputs)
                consumed.Insert(in.Location);
            if (!consumed.Empty())
            {
                auto& attrs = gd.VertexAttributes;
                attrs.erase(std::remove_if(attrs.begin(), attrs.end(),
                                [&consumed](const Rendering::VertexInputAttribute& a)
                                { return !consumed.Contains(a.location); }),
                            attrs.end());
            }
        }
    }

    gd.Topology = topology;
    gd.DebugName = std::move(debugName);

    auto internDepthLayout = [this, patchBindlessTextureSet](
                                 uint32_t setIndex,
                                 const Rendering::DescriptorSetLayoutDesc& layout)
    {
        Rendering::DescriptorSetLayoutDesc patched = layout;
        if (patchBindlessTextureSet && setIndex == 1)
            patched = CreateMaterialTextureSetLayout(m_Materials->GetDevice());
        return m_Materials->GetDevice()->InternDescriptorSetLayout(patched);
    };

    // The layouts come from the meta the pipeline declares: the variant's own, or the narrower one the
    // caller publishes for the binder to walk (declaredMeta), so the sets the binder builds match them.
    const Rendering::ShaderMeta* meta = declaredMeta ? declaredMeta : variant->meta.get();
    std::vector<Rendering::DescriptorSetLayoutDesc> declaredLayouts;
    if (declaredMeta)
        declaredLayouts = Rendering::MaterialBuilder::BuildSetLayouts(*declaredMeta);
    const std::vector<Rendering::DescriptorSetLayoutDesc>& setLayouts =
        declaredMeta ? declaredLayouts : variant->setLayouts;

    // A fragment stage brings every reflected set; a vertex-only pipeline declares set 0, or the sets up to the
    // highest one its vertex stage reads.
    const uint32_t vertexSetCount = meta ? DepthOnlyPipelineSetCount(*meta) : 0u;
    if (!setLayouts.empty() && (includeFragment || vertexSetCount > 1u))
    {
        std::vector<uint32_t> setIndices;
        if (meta)
        {
            setIndices.reserve(meta->Sets.size());
            for (const auto& setMeta : meta->Sets)
                setIndices.push_back(setMeta.Set);
            std::sort(setIndices.begin(), setIndices.end());
        }

        for (size_t i = 0; i < setLayouts.size(); ++i)
        {
            const uint32_t setIndex = (i < setIndices.size())
                ? setIndices[i]
                : static_cast<uint32_t>(i);
            if (!includeFragment && setIndex >= vertexSetCount)
                break;
            gd.DescriptorSetLayouts.push_back(
                internDepthLayout(setIndex, setLayouts[i]));
        }
    }
    else if (!setLayouts.empty())
    {
        gd.DescriptorSetLayouts.push_back(
            m_Materials->GetDevice()->InternDescriptorSetLayout(setLayouts[0]));
    }

    gd.Rasterization.cullMode  = cullMode;
    // Keyed per pipeline (mirrored casters flip winding); no longer the global
    // DebugFrontFace() injection.
    gd.Rasterization.frontFace = frontFace;
    gd.Rasterization.depthBiasEnable = depthBiasEnable;
    if (depthBiasEnable)
    {
        gd.Rasterization.depthBiasConstantFactor = Rendering::ReverseZ::kShadowDepthBiasConstant;
        gd.Rasterization.depthBiasSlopeFactor    = Rendering::ReverseZ::kShadowDepthBiasSlope;
    }
    // Pancaking (directional cascades only). Casters nearer the light than the
    // shadow camera's near plane rasterize clamped to the near depth instead of
    // being clipped away, so the near plane stops deciding which occluders
    // exist. Needs the Vulkan `depthClamp` device feature, requested in
    // VulkanDevice's main and minimal paths.
    gd.Rasterization.depthClampEnable = depthClampEnable;
    gd.DepthStencil.depthTestEnable  = true;
    // Tint pass tests against the opaque cascade read-only; writing would let stacked
    // glass occlude itself in the depth array. The motion producer tests against the
    // camera depth the prepass already completed — writing there would move the
    // depth every other consumer of this frame reconstructs against.
    gd.DepthStencil.depthWriteEnable = !colorTint && !motionColor;
    gd.DepthStencil.depthCompareOp   = Rendering::ReverseZ::kNearerOrEqual;

    if (colorTint)
    {
        // RGB = the Beer-Lambert transmittance product (dst' = dst*src, each glass layer
        // compounds, order-independent; cleared to white so empty texels stay 1.0). A = the
        // glass presence/focus mask for the caustic pass: the fragment writes the C1.5 refraction
        // convergence normalized to [0.5,1.0] (0.5 = flat/diverging baseline, 1.0 = max convergence;
        // cleared a=0 = no glass, which gates the receiver caustic). MAX-blend keeps the
        // strongest-converging layer where glass stacks, order-independently.
        Rendering::ColorBlendAttachmentState blend{};
        blend.blendEnable        = true;
        blend.colorBlendOp       = Rendering::BlendOp::Add;
        blend.srcColorBlendFactor = Rendering::BlendFactor::Zero;     // 0*src
        blend.dstColorBlendFactor = Rendering::BlendFactor::SrcColor; // + dst*src = dst*src
        blend.alphaBlendOp       = Rendering::BlendOp::Max;
        blend.srcAlphaBlendFactor = Rendering::BlendFactor::One;      // max(srcA*1, dstA*1) = true running max
        blend.dstAlphaBlendFactor = Rendering::BlendFactor::One;
        blend.colorWriteMask     = 0xF; // RGB tint + A presence/focus
        gd.ColorBlend.attachments.push_back(blend);
    }
    else if (motionColor)
    {
        // One unblended attachment. The payload is a value describing one
        // surface — rg the viewport-UV delta, b the previous depth, a the
        // validity flag — and blending two surfaces' payloads would produce a
        // vector describing neither.
        Rendering::ColorBlendAttachmentState blend{};
        blend.blendEnable    = false;
        blend.colorWriteMask = 0xF;
        gd.ColorBlend.attachments.push_back(blend);
    }

    gd.PushConstants.Size      = 128;
    gd.PushConstants.StageMask = Rendering::kShaderStageVertex
        | (includeFragment ? Rendering::kShaderStageFragment : 0u);

    return m_Materials->GetDevice()->InternGraphicsPipeline(std::move(gd));
}

bool PipelineVariantCache::EnsureSharedDepthShaderLoaded(bool isSkinned)
{
    auto& entry = m_SharedDepthVariants[isSkinned ? 1 : 0];
    if (entry.Variant)
        return true;
    if (entry.LoadAttempted)
        return false;
    entry.LoadAttempted = true;

    const char* spvName = isSkinned
        ? "shadow_depth_shared_skinned.vert.spv"
        : "shadow_depth_shared.vert.spv";
    // ResolveShaderPath routes through the AssetManager's "editor" mount, which
    // is rooted at the install assets root. The shader lives under Shaders/.
    const std::string assetPath = std::string("Shaders/") + spvName;

    std::vector<uint8_t> spv;
    std::string resolved = Rendering::Utils::ResolveShaderPath(assetPath.c_str());
    if (!resolved.empty())
        spv = Rendering::Utils::ReadFile(resolved);
    if (spv.empty())
        spv = Rendering::Utils::ReadFile((ApplicationPaths::GetInstallAssetsRoot() / assetPath).string());
    if (spv.empty())
    {
        Logger::Log::Warning(
            "SharedDepth: {} not found — depth path falls back to per-material variants",
            assetPath);
        return false;
    }
    if ((spv.size() & 0x3u) != 0u)
    {
        Logger::Log::Warning("SharedDepth: {} not 4-byte aligned (size={})",
                             spvName, spv.size());
        return false;
    }

    // Reflect → meta + BuildSetLayouts: exactly mirrors what
    // ShaderCompilationCache::GetOrCompile does for per-material variants
    // (line 67-68 of ShaderCompilationCache.cpp). The resulting variant is
    // bit-compatible with what InternDepthPipelineId expects.
    Rendering::StageReflectionResult stage{};
    Rendering::ReflectionOptions opts{};
    std::string err;
    if (!Rendering::ReflectSpirv(Rendering::ShaderStageKind::Vertex,
                                 reinterpret_cast<const uint32_t*>(spv.data()),
                                 spv.size() / 4u, opts, stage, &err))
    {
        Logger::Log::Warning("SharedDepth: ReflectSpirv failed for {}: {}", spvName, err);
        return false;
    }

    auto variant = std::make_shared<SharedShaderVariant>();
    variant->vertexBytes = std::move(spv);
    // No fragmentBytes — depth-only.
    variant->meta = std::make_shared<Rendering::ShaderMeta>(
        Rendering::MergeStages({stage}));
    variant->setLayouts =
        Rendering::MaterialBuilder::BuildSetLayouts(*variant->meta);

    entry.Variant = std::move(variant);
    Logger::Log::Info(
        "SharedDepth: loaded {} ({} bytes vsSpv, {} reflected set(s))",
        spvName,
        entry.Variant->vertexBytes.size(),
        entry.Variant->meta ? entry.Variant->meta->Sets.size() : 0);
    return true;
}

Rendering::GraphicsPipelineId PipelineVariantCache::GetSharedDepthPipelineId(
    Rendering::VertexAttributeFlags vertexFlags,
    Rendering::PrimitiveTopology topology,
    Rendering::CullModeFlags cullMode,
    bool depthBiasEnable,
    bool depthClampEnable,
    Rendering::FrontFace frontFace)
{
    const SharedDepthPipelineKey key{vertexFlags,     topology,         cullMode,
                                     depthBiasEnable, depthClampEnable, frontFace};
    const uint64_t epoch = m_CacheEpoch.load(std::memory_order_acquire);

    // A2.4-D6: L1-first, then shared_lock find (see the color path). The value is
    // a small pipeline id cached by value.
    thread_local std::array<SharedDepthL1Slot, kVariantL1Slots> l1{};
    auto& slot = l1[VariantL1Index(SharedDepthPipelineKeyHash{}(key))];
    if (slot.Epoch == epoch && slot.Value.IsValid()
        && slot.Key == key)
        return slot.Value;
    {
        std::shared_lock lock(m_CacheMutex);
        if (auto it = m_SharedDepthPipelines.find(key); it != m_SharedDepthPipelines.end())
        {
            if (it->second.IsValid())
                slot = {key, it->second, epoch};
            return it->second;
        }
    }

    const bool isSkinned = Rendering::HasFlag(
        vertexFlags,
        Rendering::VertexAttributeFlags::HasJoints
        | Rendering::VertexAttributeFlags::HasWeights);

    // The shader load MUST be warm before the record window (PreloadSharedDepthShaders
    // — A2.4-D6). On the serial preload / editor-preview path it may still lazy-load
    // here; that path is single-threaded.
    if (!EnsureSharedDepthShaderLoaded(isSkinned))
        return {};
    auto& entry = m_SharedDepthVariants[isSkinned ? 1 : 0];

    // Use the same entry point per-material depth pipelines use. The synthetic
    // SharedShaderVariant carries pre-reflected meta + BuildSetLayouts-derived
    // setLayouts, so InternDepthPipelineId's layout interning is bit-identical
    // to what MaterialBuildService-produced variants get. Interning runs on the
    // thread-safe device cache WITHOUT m_CacheMutex.
    const auto pipelineId = InternDepthPipelineId(
        entry.Variant, vertexFlags, topology, cullMode, depthBiasEnable, depthClampEnable,
        frontFace, DepthFragmentMode::None, /*patchBindlessTextureSet=*/false,
        isSkinned ? "SharedDepth.Skinned" : "SharedDepth");

    // Snapshot set-layout ids off the device cache before locking. Copy by value
    // (NOT the Lookup pointer): a concurrent InternGraphicsPipeline can reallocate
    // the entry vector and dangle the pointer (cross-worker UAF).
    std::vector<Rendering::DescriptorSetLayoutId> setLayouts;
    Rendering::GraphicsPipelineDesc dsDesc{};
    if (m_Materials->GetDevice()->CopyGraphicsPipeline(pipelineId, dsDesc))
        setLayouts = std::move(dsDesc.DescriptorSetLayouts);

    Rendering::GraphicsPipelineId result{};
    {
        std::unique_lock lock(m_CacheMutex);
#if GE_DEBUG_INSTRUMENTATION
        m_InsertLockHeldDebug = true;
#endif
        AssertInsertLockHeld();
        // try_emplace: if another worker interned + inserted the same key while we
        // compiled without the lock, keep theirs (same id via device dedup).
        auto [it, inserted] = m_SharedDepthPipelines.try_emplace(key, pipelineId);
        result = it->second;
        // Set-layout ids are combo-independent for a given skinned-ness — warm
        // once. PreloadSharedDepthShaders populates this before the window, so
        // this branch is skipped during parallel record.
        if (entry.InternedSetLayoutIds.empty() && !setLayouts.empty())
            entry.InternedSetLayoutIds = std::move(setLayouts);
        if (result.IsValid())
            slot = {key, result, epoch};
#if GE_DEBUG_INSTRUMENTATION
        m_InsertLockHeldDebug = false;
#endif
    }

    Logger::Log::Info(
        "SharedDepth: interned vertexFlags={:#x} skinned={} cullMode={:#x} depthBias={} "
        "depthClamp={} valid={}",
        static_cast<uint32_t>(vertexFlags), isSkinned, static_cast<uint32_t>(cullMode),
        depthBiasEnable, depthClampEnable, result.IsValid());
    return result;
}

void PipelineVariantCache::PreloadSharedDepthShaders()
{
    // A2.4-D6 prerequisite: warm BOTH shared-depth variants — the shader load
    // (file I/O + reflection) AND entry.InternedSetLayoutIds — serially, before
    // any parallel record window opens, so no worker triggers a lazy load or
    // mutates m_SharedDepthVariants mid-record. Idempotent: after the first call
    // EnsureSharedDepthShaderLoaded early-returns and the canonical pipeline is
    // L1/lock-cached.
    for (const bool isSkinned : {false, true})
    {
        if (!EnsureSharedDepthShaderLoaded(isSkinned))
            continue; // .spv absent — depth falls back to per-material variants
        // Intern a canonical shared-depth pipeline to populate InternedSetLayoutIds.
        // The concrete rasterizer combo is irrelevant: set layouts come from the
        // shader reflection, not the raster state, so any valid combo warms them.
        const auto vertexFlags = isSkinned
            ? (Rendering::VertexAttributeFlags::HasPosition
               | Rendering::VertexAttributeFlags::HasJoints
               | Rendering::VertexAttributeFlags::HasWeights)
            : Rendering::VertexAttributeFlags::HasPosition;
        GetSharedDepthPipelineId(vertexFlags, Rendering::PrimitiveTopology::TriangleList,
                                 Rendering::CullModeFlagBits::Back, /*depthBiasEnable=*/false,
                                 /*depthClampEnable=*/false,
                                 Rendering::FrontFace::CounterClockwise);
    }
}

const Rendering::ShaderMeta* PipelineVariantCache::GetSharedDepthShaderMeta(bool isSkinned) const
{
    const auto& entry = m_SharedDepthVariants[isSkinned ? 1 : 0];
    return entry.Variant ? entry.Variant->meta.get() : nullptr;
}

std::span<const Rendering::DescriptorSetLayoutId>
PipelineVariantCache::GetSharedDepthSetLayouts(bool isSkinned) const
{
    const auto& v = m_SharedDepthVariants[isSkinned ? 1 : 0].InternedSetLayoutIds;
    return std::span<const Rendering::DescriptorSetLayoutId>(v.data(), v.size());
}

} // namespace Engine::Renderer
} // namespace GameEngine
