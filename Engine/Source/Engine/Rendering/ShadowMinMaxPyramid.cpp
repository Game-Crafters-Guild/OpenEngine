#include "Engine/Rendering/ShadowMinMaxPyramid.h"

#include "Engine/Rendering/CascadeShadowCache.h"
#include "Engine/Rendering/Pipeline/Nodes/PipelineNodeUtils.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Logger/Logger.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGRealize.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace GameEngine::Engine::Renderer
{
namespace
{
static_assert(sizeof(ShadowMinMaxPyramid::PushConstants) == 24,
              "PushConstants must match shadow_minmax_reduce.comp's push-constant block");

// pc.mode: which reduction the dispatch runs.
constexpr int32_t kModeDepthToLevel0 = 0; // 4x4 of the D32 cascade depth
constexpr int32_t kModeLevelToLevel = 1;  // 2x2 of the previous (min,max) level

// shadow_minmax_reduce.comp's workgroup tile.
constexpr uint32_t kWorkgroupSize = 8u;

// The base level's full mip chain: floor(log2(baseExtent)) + 1.
uint32_t MipChainLength(uint32_t baseExtent)
{
    uint32_t levels = 1u;
    for (uint32_t extent = baseExtent; extent > 1u; extent >>= 1u)
        ++levels;
    return levels;
}
} // namespace

uint32_t ShadowMinMaxPyramid::LevelsForQuery(uint32_t baseExtent, float queryTexels)
{
    if (baseExtent == 0u)
        return 0u;
    const uint32_t chain = MipChainLength(baseExtent);
    uint32_t levels = 1u;
    float footprint = static_cast<float>(1u << kBaseDownshift);
    // NaN fails the comparison and leaves one level: the shader answers "no
    // bound" for a query no level covers, so this never under-covers silently.
    while (footprint < queryTexels && levels < chain)
    {
        footprint *= 2.0f;
        ++levels;
    }
    return levels;
}

namespace
{
constexpr uint32_t kCompletedLevelBits = 16u;
constexpr uint64_t kCompletedLevelMask = (1ull << kCompletedLevelBits) - 1ull;
constexpr uint64_t kRebuildGenerationMask = (1ull << (64u - kCompletedLevelBits)) - 1ull;
} // namespace

uint32_t ShadowMinMaxPyramid::ReductionMask(CascadeUpdates updates, bool needsFreshInit,
                                            const CacheKey& previous, const CacheKey& current,
                                            uint32_t completedLevels)
{
    const uint32_t all = (1u << current.Layers) - 1u;
    if (needsFreshInit || !previous.SourcePhysical.IsValid() || !previous.PyramidPhysical.IsValid() ||
        previous.SourcePhysical != current.SourcePhysical || previous.PyramidPhysical != current.PyramidPhysical ||
        previous.BaseExtent != current.BaseExtent || previous.Levels != current.Levels ||
        previous.Layers != current.Layers || current.Levels == 0u || completedLevels != current.Levels)
        return all;
    return updates.Mask & all;
}

Rendering::RenderGraph::RGTexture ShadowMinMaxPyramid::Declare(
    Rendering::RenderGraph::RGFrame& frame, RenderServices& rs, Rendering::ViewId viewId,
    Rendering::RenderGraph::RGTexture cascadeDepth, uint32_t shadowResolution,
    uint32_t cascadeCount, float widestKernelTexels, bool enabled, CascadeUpdates updates)
{
    namespace RG = Rendering::RenderGraph;

    // Reset this view's state first, so every decline below reads as no pyramid and invalidates
    // cached content if the pyramid is turned off while cascades keep updating.
    CacheKey previousKey{};
    if (ViewPyramid* kept = m_PyramidByView.Find(viewId))
    {
        previousKey = kept->CachedKey;
        kept->Stamp = {};
        kept->State = {};
        kept->CachedKey = {};
    }

    // Structural gate: nothing declared, no resource, no dispatch. The A/B this
    // pyramid exists to win is only meaningful if its "off" arm is free.
    if (!enabled || !cascadeDepth.IsValid() || cascadeCount == 0u)
        return {};

    const uint32_t baseExtent = shadowResolution >> static_cast<uint32_t>(kBaseDownshift);
    const uint32_t levels = LevelsForQuery(baseExtent, widestKernelTexels + kQueryMarginTexels);
    if (levels == 0u)
        return {};

    // The depth array bounds the layer count: a dispatch past its last layer
    // would reduce texels that do not exist.
    const auto& depthDesc = frame.Graph().ResourceDesc(cascadeDepth.Id);
    static_assert(CascadeShadowCache::kMaxCascadesPerView <= sizeof(PushConstants::LayerIndices));
    const uint32_t arrayLayers = std::min(depthDesc.ArrayLayers, CascadeShadowCache::kMaxCascadesPerView);
    const uint32_t layers = std::min(cascadeCount, arrayLayers);
    if (layers == 0u)
        return {};

    LoadShader(rs.GetDevice());
    if (!m_PipelineId.IsValid() || !m_Meta || !m_Sampler.IsValid())
        return {};

    // Persistent pool import: the passes bind single-mip views the POOL owns
    // (a pass-side view cache cannot see the realloc that kills the image
    // underneath it), and the import marks the texture an external sink so the
    // chain survives cull in the frames before a consumer samples it.
    // The size follows neither the drawn count nor the kernel, so a change of either keeps the texture.
    Rendering::TextureDesc td{};
    td.width = baseExtent;
    td.height = baseExtent;
    td.depth = 1;
    td.mipLevels = MipChainLength(baseExtent);
    td.arrayLayers = arrayLayers;
    td.sampleCount = 1;
    td.format = static_cast<uint32_t>(Rendering::TextureFormat::R32G32_FLOAT);
    td.usage = static_cast<uint32_t>(Rendering::TextureUsage::UnorderedAccess |
                                     Rendering::TextureUsage::ShaderResource |
                                     Rendering::TextureUsage::TransferSrc);
    // GENERAL for its whole lifetime, both halves of the same fact: each level
    // is storage-written and then sampled by the next level's dispatch (and by
    // the PCSS filter), so the sampled descriptors claim GENERAL rather than
    // ping-ponging the layout mid-chain. initialState makes that true from
    // creation, before the graph's first per-subresource transition, so a
    // whole-level descriptor never spans an untransitioned layer.
    td.sampledInGeneralLayout = true;
    td.initialState = Rendering::ResourceState::UnorderedAccess;
    // The shader binds every level as image2DArray / sampler2DArray, so the
    // views must stay array-shaped even for a single-cascade config — without
    // this a 1-layer pyramid would get 2D views bound to array declarations,
    // which is invalid rather than merely wrong-looking. Same reason
    // ImportShadowMapArrayRG sets it on the cascade depth array.
    td.flags = Rendering::TextureCreateFlags::ForceArrayView;
    ViewPyramid& entry = m_PyramidByView.GetOrInsert(viewId);
    if (entry.PoolName.empty())
        entry.PoolName = "ShadowMinMaxPyramid.View" + std::to_string(static_cast<uint32_t>(viewId));
    for (uint32_t level = static_cast<uint32_t>(entry.LevelPassNames.size()); level < td.mipLevels; ++level)
        entry.LevelPassNames.push_back("ShadowMinMaxPyramid.Level" + std::to_string(level) + "[View#" +
                                       std::to_string(static_cast<uint32_t>(viewId)) + "]");
    td.debugName = entry.PoolName.c_str();
    bool needsFreshInit = false;
    const RG::RGTexture pyramid = frame.ImportPersistentTexture(entry.PoolName.c_str(), td, &needsFreshInit);
    if (!pyramid.IsValid())
        return {};
    // A pool that the device refused holds no physical: the filter gets no pyramid and searches without it.
    if (!frame.PhysicalTexture(pyramid).IsValid())
    {
        if (auto* feature = rs.GetFeature<ShadowMapRenderFeature>())
            feature->ReportSunShadowTextureNotAllocated(viewId, ShadowMapRenderFeature::SunShadowTexture::MinMaxPyramid,
                                                        shadowResolution, RG::EstimateBytes(td));
        return {};
    }

    // Transient cascade depth has no pre-Execute physical and cannot retain prior-frame content.
    const Rendering::TextureHandle sourcePhysical =
        frame.Graph().IsImported(cascadeDepth.Id) ? frame.PhysicalTexture(cascadeDepth)
                                                  : Rendering::TextureHandle{};
    const CacheKey currentKey{
        sourcePhysical,
        frame.PhysicalTexture(pyramid),
        baseExtent,
        levels,
        layers,
    };
    const uint64_t packedCompletion =
        entry.Completion ? entry.Completion->load(std::memory_order_acquire) : 0ull;
    const uint32_t completedLevels =
        (entry.RebuildGeneration != 0ull &&
         (packedCompletion >> kCompletedLevelBits) == entry.RebuildGeneration)
            ? static_cast<uint32_t>(packedCompletion & kCompletedLevelMask)
            : 0u;
    const uint32_t mask = ReductionMask(updates, needsFreshInit, previousKey, currentKey, completedLevels);
    if (mask == 0u)
    {
        for (uint32_t level = 0u; level < levels; ++level)
            frame.NoteSkippedPass(entry.LevelPassNames[level].c_str(),
                                  RG::RGFrame::RGSkippedPassState::Cached);
        entry.Stamp.Stamp(frame);
        entry.State.Physical = currentKey.PyramidPhysical;
        entry.State.Levels = static_cast<int>(levels);
        entry.State.Layers = layers;
        entry.State.ArrayLayers = arrayLayers;
        entry.CachedKey = currentKey;
        return pyramid;
    }

    // Reuse one atomic per view and bump its generation so late passes cannot credit a newer frame.
    if (!entry.Completion)
        entry.Completion = std::make_shared<std::atomic<uint64_t>>(0ull);
    entry.RebuildGeneration = (entry.RebuildGeneration + 1ull) & kRebuildGenerationMask;
    if (entry.RebuildGeneration == 0ull)
        entry.RebuildGeneration = 1ull;
    entry.Completion->store(entry.RebuildGeneration << kCompletedLevelBits, std::memory_order_release);

    // Deferred and cached layers may be interleaved with fresh ones. Keep their
    // texels intact at every mip while still dispatching only once per level.
    PushConstants pc{};
    for (uint32_t layer = 0u; layer < layers; ++layer)
    {
        if ((mask & (1u << layer)) == 0u)
            continue;
        pc.LayerIndices |= layer << (8 * pc.LayerCount);
        ++pc.LayerCount;
    }
    for (uint32_t level = 0u; level < levels; ++level)
    {
        const uint32_t dstExtent = std::max(1u, baseExtent >> level);
        DeclareLevelPass(frame, cascadeDepth, pyramid, entry.LevelPassNames[level].c_str(), pc,
                         level, dstExtent, dstExtent, entry.Completion, entry.RebuildGeneration);
    }
    frame.MarkPersistentTextureInitialized(pyramid);

    entry.Stamp.Stamp(frame);
    entry.State.Physical = currentKey.PyramidPhysical;
    entry.State.Levels = static_cast<int>(levels);
    entry.State.Layers = layers;
    entry.State.ArrayLayers = arrayLayers;
    entry.CachedKey = currentKey;
    return pyramid;
}

ShadowMinMaxPyramid::FrameState ShadowMinMaxPyramid::StateFor(
    Rendering::ViewId viewId, const Rendering::RenderGraph::RGFrame& frame) const
{
    const ViewPyramid* entry = m_PyramidByView.Find(viewId);
    if (!entry || !entry->Stamp.IsFor(frame))
        return {};
    return entry->State;
}

Rendering::ComputePipelineId ShadowMinMaxPyramid::EnsurePipelineId(Rendering::IDevice& device)
{
    LoadShader(&device);
    return m_PipelineId;
}

void ShadowMinMaxPyramid::OnDeviceRebuilt()
{
    m_PyramidByView.Clear();
    // The load is one-shot, so clearing the attempt flag is what lets the next
    // Declare rebuild the pipeline, the reflected layout and the sampler against
    // the new device. Nothing is destroyed here: the rebuild already freed them
    // and these handles only look valid.
    m_LoadAttempted = false;
    m_PipelineId = {};
    m_Meta.reset();
    m_Set0Layout = {};
    m_DstBinding = 0;
    m_Sampler = {};
}

void ShadowMinMaxPyramid::ReleaseView(Rendering::ViewId viewId)
{
    m_PyramidByView.Erase(viewId);
}

void ShadowMinMaxPyramid::DeclareLevelPass(Rendering::RenderGraph::RGFrame& frame,
                                           Rendering::RenderGraph::RGTexture cascadeDepth,
                                           Rendering::RenderGraph::RGTexture pyramid,
                                           const char* passName, PushConstants pc,
                                           uint32_t level, uint32_t dstWidth, uint32_t dstHeight,
                                           std::shared_ptr<std::atomic<uint64_t>> completion,
                                           uint64_t rebuildGeneration)
{
    namespace RG = Rendering::RenderGraph;

    const bool fromDepth = level == 0u;
    const uint32_t srcLevel = fromDepth ? 0u : level - 1u;

    pc.DstSize[0] = static_cast<int32_t>(dstWidth);
    pc.DstSize[1] = static_cast<int32_t>(dstHeight);
    pc.SrcLevel = static_cast<int32_t>(srcLevel);
    pc.Mode = fromDepth ? kModeDepthToLevel0 : kModeLevelToLevel;

    const uint32_t gx = (dstWidth + kWorkgroupSize - 1u) / kWorkgroupSize;
    const uint32_t gy = (dstHeight + kWorkgroupSize - 1u) / kWorkgroupSize;

    frame.AddComputePass(
        passName, Rendering::PassPhase::kDefault,
        [&](RG::RGPassBuilder& p)
        {
            p.RequestAsyncCompute();
            // Declared ranges match what the pass's DESCRIPTORS reach, not just
            // the texels one dispatch stores: uSrcDepth binds the whole cascade
            // array and uDst a whole mip level. Z workgroups reduce the selected
            // layers together, so the array-wide barriers order only the real
            // level-to-level dependency.
            if (fromDepth)
                p.Read(cascadeDepth, RG::RGTextureRead::Sampled);
            else
                p.Read(pyramid, RG::RGTextureRead::Sampled,
                       RG::RGRange{.BaseMip = srcLevel, .MipCount = 1u});
            p.Write(pyramid, RG::RGTextureWrite::Storage,
                    RG::RGRange{.BaseMip = level, .MipCount = 1u});
        },
        [this, cascadeDepth, pyramid, level, fromDepth, pc, gx, gy,
         completion = std::move(completion), rebuildGeneration](RG::RGContext& ctx)
        {
            auto* dev = ctx.GetDevice();
            auto* cl = ctx.Cmd;
            if (!dev || !cl)
                return;

            // uDst addresses ONE level as an image2DArray, so it needs the
            // pool's per-mip view; the sampled sources bind whole textures
            // (the shader selects its level through pc.srcLevel).
            const Rendering::TextureViewHandle dstView = ctx.GetOrCreatePooledMipView(pyramid, level);
            const Rendering::TextureHandle srcTex =
                fromDepth ? ctx.GetTexture(cascadeDepth) : ctx.GetTexture(pyramid);
            if (!dstView.IsValid() || !srcTex.IsValid())
                return;

            // Bind the source to both slots because an unwritten descriptor can be invalid.
            // Depth gathers use point-clamp sampling. Higher levels fetch by integer coordinates.
            // Skip the dispatch if either reflected binding is missing.
            uint32_t srcDepthBinding = 0;
            uint32_t srcLevelBinding = 0;
            Rendering::DescriptorType reflectedType{};
            if (!Rendering::TryGetSet0BindingByName(*m_Meta, "uSrcDepth", srcDepthBinding, reflectedType) ||
                !Rendering::TryGetSet0BindingByName(*m_Meta, "uSrcLevel", srcLevelBinding, reflectedType))
                return;
            const Rendering::DescriptorWrite writes[] = {
                {.Binding = srcDepthBinding,
                 .Type = Rendering::DescriptorType::CombinedImageSampler,
                 .Texture = srcTex,
                 .Sampler = m_Sampler},
                {.Binding = srcLevelBinding,
                 .Type = Rendering::DescriptorType::CombinedImageSampler,
                 .Texture = srcTex,
                 .Sampler = m_Sampler},
                {.Binding = m_DstBinding, .Type = Rendering::DescriptorType::StorageImage, .View = dstView}};
            const auto ds = dev->GetOrCreateDescriptorSet(m_Set0Layout, writes, "ShadowMinMaxPyramid.Set0");
            if (!ds.IsValid())
                return;

            const Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(m_PipelineId);
            if (!pipe.IsValid())
                return;
            cl->SetPipeline(pipe);
            cl->BindDescriptorSet(0, ds, pipe);
            cl->SetPushConstants(pc);
            cl->Dispatch(gx, gy, static_cast<uint32_t>(pc.LayerCount));
            if (completion)
            {
                uint64_t expected = completion->load(std::memory_order_acquire);
                while ((expected >> kCompletedLevelBits) == rebuildGeneration &&
                       !completion->compare_exchange_weak(expected, expected + 1ull,
                                                          std::memory_order_acq_rel,
                                                          std::memory_order_acquire))
                {
                }
            }
        });
}

void ShadowMinMaxPyramid::LoadShader(IDevice* device)
{
    if (m_LoadAttempted || !device)
        return;
    m_LoadAttempted = true;

    Rendering::ShaderPackage pkg{};
    std::string loadErr;
    if (!Rendering::LoadShaderPkg("Shaders/shadow_minmax_reduce.shaderpkg",
                                 device->PreferredShaderSource(), pkg, &loadErr))
    {
        Logger::Log::Warning(
            "ShadowMinMaxPyramid: failed to load shadow_minmax_reduce.shaderpkg: {}", loadErr);
        return;
    }
    auto itCs = pkg.stageBytes.find("cs");
    if (itCs == pkg.stageBytes.end() || itCs->second.empty())
    {
        Logger::Log::Warning("ShadowMinMaxPyramid: shadow_minmax_reduce.shaderpkg missing cs stage");
        return;
    }

    m_Meta = std::make_unique<ShaderMeta>(std::move(pkg.meta));

    // Every binding the dispatch writes must resolve, and it must resolve NOW:
    // a name that goes missing here is a shader-side layout change, and the
    // per-dispatch alternative is either an arbitrary index corrupting a live
    // descriptor (uDst, which is bound by view) or an unwritten descriptor
    // sampled as UB on a device without nullDescriptor (the two sampled sources).
    Rendering::DescriptorType reflectedType{};
    uint32_t sourceBinding = 0;
    const bool bindingsResolved =
        Rendering::TryGetSet0BindingByName(*m_Meta, "uDst", m_DstBinding,
                                                         reflectedType) &&
        Rendering::TryGetSet0BindingByName(*m_Meta, "uSrcDepth", sourceBinding,
                                                         reflectedType) &&
        Rendering::TryGetSet0BindingByName(*m_Meta, "uSrcLevel", sourceBinding,
                                                         reflectedType);
    if (!bindingsResolved)
    {
        Logger::Log::Warning(
            "ShadowMinMaxPyramid: shadow_minmax_reduce.comp does not declare all of set-0 "
            "'uSrcDepth' / 'uSrcLevel' / 'uDst' — the pyramid cannot be built");
        m_Meta.reset();
        return;
    }

    // Set-0 layout and the push-constant range come straight from reflection, so
    // the descriptor layout is the shader's own.
    Rendering::ComputePipelineDesc cd{};
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(itCs->second));
    cd.DebugName = "ShadowMinMaxPyramid";

    m_Set0Layout = Rendering::DescriptorSetLayoutDesc{};
    auto patchLayout = [&](uint32_t setIndex, Rendering::DescriptorSetLayoutDesc& dsl)
    {
        if (setIndex == 0)
            m_Set0Layout = dsl;
    };
    std::string err;
    if (!Rendering::MaterialHelper::ApplyShaderMetaToComputeDesc(
            *device, *m_Meta, cd, Rendering::MaterialBuilder::MergeMode::Auto, {true, 128},
            patchLayout, &err))
    {
        // The set-0 layout and the push-constant range both come from this call.
        // Interning the pipeline anyway would build it against an empty layout —
        // every descriptor the dispatch writes would land on a set that does not
        // describe them.
        Logger::Log::Warning("ShadowMinMaxPyramid: could not apply shadow_minmax_reduce "
                             "reflection to the compute pipeline desc: {}",
                             err);
        m_Meta.reset();
        return;
    }

    m_PipelineId = device->InternComputePipeline(std::move(cd));
    if (!m_Sampler.IsValid())
        m_Sampler = device->CreateSampler(
            Rendering::SamplerDesc::PointClamp("ShadowMinMaxPyramid.Sampler"));
}

} // namespace GameEngine::Engine::Renderer
