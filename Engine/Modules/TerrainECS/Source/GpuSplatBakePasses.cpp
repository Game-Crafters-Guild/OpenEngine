#include "GpuSplatBakePasses.h"

#include "TerrainECS/TerrainSurface/TerrainSurfaceRuleEval.h"

#include "Rendering/Core/BarrierMapping.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"

#include <algorithm>
#include <memory>
#include <utility>
#include <vector>

namespace GameEngine::TerrainECS
{

namespace
{
// Compiles variant `kernel` of terrain_height_bake.comp into a pipeline on the splat layout. Invalid
// when the compile or the pipeline fails, with the reason in `error`.
Rendering::PipelineHandle CreateSplatBakePipeline(Rendering::IDevice& device,
                                                  const Rendering::ShaderProgramCompileRequest& base,
                                                  const char* kernel, const char* debugName, std::string& error)
{
    Rendering::ShaderProgramCompileRequest request = base;
    request.debugName = debugName;
    request.stages = {{"cs", "terrain_height_bake.comp", "main", {kernel}}};
    Rendering::ShaderProgramCompileResult result{};
    if (!Rendering::ShaderCompileService::CompileProgramToCache(request, device.PreferredShaderSource(), result, &error))
        return {};
    auto stage = result.stageBytes.find("cs");
    if (stage == result.stageBytes.end())
    {
        error = std::string("no ") + kernel + " SPIR-V produced";
        return {};
    }
    Rendering::ComputePipelineDesc desc{};
    desc.ComputeShader = std::make_shared<const std::vector<uint8>>(std::move(stage->second));
    desc.DescriptorSetLayouts.push_back(device.InternDescriptorSetLayout(GpuSplatBakePasses::LayoutDesc()));
    desc.PushConstants.Size = sizeof(TerrainHeightBakePush);
    desc.PushConstants.StageMask = Rendering::kShaderStageCompute;
    desc.DebugName = debugName;
    const Rendering::PipelineHandle pipeline = device.GetOrCreateComputePipeline(device.InternComputePipeline(desc));
    if (!pipeline.IsValid())
        error = std::string(kernel) + " compute pipeline creation failed";
    return pipeline;
}

constexpr uint32 kSplatBakeGroupSize = 64u;

uint32 GroupsFor(uint32 invocations)
{
    return (invocations + kSplatBakeGroupSize - 1u) / kSplatBakeGroupSize;
}
} // namespace

GpuSplatBakePasses::Window GpuSplatBakePasses::WindowOf(const TerrainHeightBakePush& push)
{
    Window window;
    if (push.TileRes < 2u || push.RectW == 0u || push.RectH == 0u)
        return window;
    const int64 interior = static_cast<int64>(push.TileRes) - 1;
    const int64 radius = SurfaceRuleBorderRadius(push.TileSize / static_cast<float32>(interior));
    const int64 minX = std::max<int64>(int64{push.RectMinX} - radius, -int64{push.TileX} * interior);
    const int64 minZ = std::max<int64>(int64{push.RectMinZ} - radius, -int64{push.TileZ} * interior);
    const int64 maxX = std::min<int64>(int64{push.RectMinX} + push.RectW - 1 + radius,
                                       (int64{push.TilesX} - push.TileX) * interior);
    const int64 maxZ = std::min<int64>(int64{push.RectMinZ} + push.RectH - 1 + radius,
                                       (int64{push.TilesZ} - push.TileZ) * interior);
    window.MinX = static_cast<int32>(minX);
    window.MinZ = static_cast<int32>(minZ);
    window.Width = static_cast<uint32>(maxX - minX + 1);
    window.Height = static_cast<uint32>(maxZ - minZ + 1);
    return window;
}

GpuSplatBakePasses::ScratchBytes GpuSplatBakePasses::ScratchBytesOf(std::span<const GpuHeightBakeDispatch> dispatches,
                                                                    uint32 ruleCount)
{
    ScratchBytes bytes;
    const size_t rules = std::max<size_t>(ruleCount, 1u);
    for (const GpuHeightBakeDispatch& dispatch : dispatches)
    {
        const Window window = WindowOf(dispatch.Push);
        const size_t samples = static_cast<size_t>(window.Width) * window.Height;
        bytes.Weights = std::max(bytes.Weights, std::max<size_t>(samples, 1u) * rules * sizeof(float32));
        const size_t rowSums = static_cast<size_t>(dispatch.Push.RectW) * window.Height;
        bytes.RowSums = std::max(bytes.RowSums, std::max<size_t>(rowSums, 1u) * rules * 2u * sizeof(uint32));
    }
    return bytes;
}

Rendering::DescriptorSetLayoutDesc GpuSplatBakePasses::LayoutDesc()
{
    Rendering::DescriptorSetLayoutDesc layout;
    layout.debugName = "TerrainSplatBake_DSLayout";
    layout.bindings = {
        {0, Rendering::DescriptorType::StorageImage, 1, Rendering::kShaderStageCompute, "AtlasHeightRead"},
        {1, Rendering::DescriptorType::StorageImage, 1, Rendering::kShaderStageCompute, "AtlasSplatStorage"},
        {2, Rendering::DescriptorType::StorageBuffer, 1, Rendering::kShaderStageCompute, "SurfaceRuleBuffer"},
        {3, Rendering::DescriptorType::StorageBuffer, 1, Rendering::kShaderStageCompute, "SurfaceRuleConditionBuffer"},
        {4, Rendering::DescriptorType::StorageBuffer, 1, Rendering::kShaderStageCompute, "ModifierBuffer"},
        {5, Rendering::DescriptorType::StorageBuffer, 1, Rendering::kShaderStageCompute, "SplatWeightBuffer"},
        {6, Rendering::DescriptorType::StorageBuffer, 1, Rendering::kShaderStageCompute, "SplatRowSumBuffer"},
    };
    return layout;
}

void GpuSplatBakePasses::OrderComputePasses(Rendering::CommandList* cl)
{
    const uint64 readWrite = static_cast<uint64>(Rendering::ResourceAccessMask::ShaderWrite) |
                             static_cast<uint64>(Rendering::ResourceAccessMask::ShaderRead);
    cl->Barrier(Rendering::ResourceBarrier::CreateMemoryBarrier(
        static_cast<uint64>(Rendering::PipelineStageMask::ComputeShader),
        static_cast<uint64>(Rendering::PipelineStageMask::ComputeShader), readWrite, readWrite));
}

Rendering::ShaderProgramCompileRequest GpuSplatBakePasses::BakeCompileRequest(const std::filesystem::path& shaderDir)
{
    Rendering::ShaderProgramCompileRequest request{};
    request.debugName = "terrain_height_bake";
    request.baseDirectory = shaderDir;
    request.cacheRoot = std::filesystem::path(".Cache") / "Shaders";
    // The kernel includes its CBT siblings and the shared Includes/ of the Shaders root.
    request.includeDirs = {shaderDir, shaderDir.parent_path()};
    return request;
}

bool GpuSplatBakePasses::Create(Rendering::IDevice& device, const Rendering::ShaderProgramCompileRequest& base,
                                std::string& error)
{
    m_WeightsPipeline = CreateSplatBakePipeline(device, base, "KERNEL_SPLAT_WEIGHTS", "TerrainSplatBakeWeights_Pipeline",
                                                error);
    if (m_WeightsPipeline.IsValid())
        m_RowsPipeline = CreateSplatBakePipeline(device, base, "KERNEL_SPLAT_ROWS", "TerrainSplatBakeRows_Pipeline", error);
    if (m_RowsPipeline.IsValid())
        m_CompositePipeline = CreateSplatBakePipeline(device, base, "KERNEL_SPLAT", "TerrainSplatBake_Pipeline", error);
    return IsValid();
}

bool GpuSplatBakePasses::IsValid() const
{
    return m_WeightsPipeline.IsValid() && m_RowsPipeline.IsValid() && m_CompositePipeline.IsValid();
}

uint32 GpuSplatBakePasses::Record(Rendering::IDevice& device, Rendering::CommandList* cl, const Bindings& bindings,
                                  std::span<const GpuHeightBakeDispatch> dispatches, uint32 ruleCount) const
{
    const ScratchBytes needed = ScratchBytesOf(dispatches, ruleCount);
    if (!IsValid() || !bindings.Weights.IsValid() || !bindings.RowSums.IsValid() ||
        needed.Weights > bindings.WeightBytes || needed.RowSums > bindings.RowSumBytes)
        return 0u;

    Rendering::DescriptorSetDesc setDesc{};
    setDesc.layout = LayoutDesc();
    setDesc.transient = true;
    setDesc.debugName = "TerrainSplatBake_DS";
    const Rendering::DescriptorSetHandle set = device.CreateDescriptorSet(setDesc);
    device.UpdateStorageImageBinding(set, 0, bindings.Height);
    device.UpdateStorageImageBinding(set, 1, bindings.Splat);
    device.UpdateStorageBufferBinding(set, 2, bindings.Rules, 0, bindings.RuleBytes);
    device.UpdateStorageBufferBinding(set, 3, bindings.Conditions, 0, bindings.ConditionBytes);
    device.UpdateStorageBufferBinding(set, 4, bindings.Modifiers, 0, bindings.ModifierBytes);
    device.UpdateStorageBufferBinding(set, 5, bindings.Weights, 0, bindings.WeightBytes);
    device.UpdateStorageBufferBinding(set, 6, bindings.RowSums, 0, bindings.RowSumBytes);

    // Each pass reads what the one before it wrote; the next tile's weights pass writes what this
    // tile's composite read.
    uint32 tiles = 0u;
    for (const GpuHeightBakeDispatch& dispatch : dispatches)
    {
        // The authored count, never the padded element count (SurfaceRuleBindingSizes). The rest of
        // the push is the height pass's.
        TerrainHeightBakePush push = dispatch.Push;
        push.SurfaceRuleCount = ruleCount;
        const uint32 texels = push.RectW * push.RectH;
        if (texels == 0u)
            continue;
        const Window window = WindowOf(push);
        if (tiles > 0u)
            OrderComputePasses(cl);
        ++tiles;
        if (ruleCount > 0u)
        {
            cl->SetPipeline(m_WeightsPipeline);
            cl->BindDescriptorSet(0, set, m_WeightsPipeline);
            cl->SetPushConstants(push);
            cl->Dispatch(GroupsFor(window.Width * window.Height), 1u, 1u);
            OrderComputePasses(cl);
            cl->SetPipeline(m_RowsPipeline);
            cl->BindDescriptorSet(0, set, m_RowsPipeline);
            cl->SetPushConstants(push);
            cl->Dispatch(GroupsFor(push.RectW * window.Height), 1u, 1u);
            OrderComputePasses(cl);
        }
        cl->SetPipeline(m_CompositePipeline);
        cl->BindDescriptorSet(0, set, m_CompositePipeline);
        cl->SetPushConstants(push);
        cl->Dispatch(GroupsFor(texels), 1u, 1u);
    }
    return tiles;
}

} // namespace GameEngine::TerrainECS
