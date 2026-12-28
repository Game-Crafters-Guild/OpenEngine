#include "CBTTerrainECS/Terrain/TerrainBakeKernel.h"

#include "Logger/Logger.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include <string>
#include <vector>

namespace GameEngine::CBTTerrainECS
{

namespace
{
std::string_view FindMissingSet0Binding(const Rendering::ShaderMeta& meta,
                                        std::span<const std::string_view> requiredBindings)
{
    uint32_t binding = 0u;
    Rendering::DescriptorType type{};
    for (std::string_view name : requiredBindings)
        if (!Rendering::TryGetSet0BindingByName(meta, name, binding, type))
            return name;
    return {};
}
} // namespace

TerrainBakeKernel* EnsureTerrainBakeKernel(Rendering::IDevice& device, TerrainBakeKernel& kernel,
                                           Rendering::SamplerHandle& heightSampler, const char* ownerName,
                                           const char* packageName, const char* pipelineDebugName,
                                           const char* samplerDebugName, std::string_view unavailableEffect,
                                           std::span<const std::string_view> requiredBindings)
{
    if (kernel.LoadAttempted)
        return kernel.PipelineId.IsValid() && heightSampler.IsValid() ? &kernel : nullptr;
    kernel.LoadAttempted = true;

    Rendering::ShaderPackage pkg{};
    std::string loadErr;
    if (!Rendering::LoadShaderPkg(std::string("Shaders/") + packageName + ".shaderpkg", device.PreferredShaderSource(),
                                  pkg, &loadErr))
    {
        Logger::Log::Error(
            "{}: failed to load {}.shaderpkg ({}), so {}; build the CompileShaderPkgs target, then restart", ownerName,
            packageName, loadErr, unavailableEffect);
        return nullptr;
    }

    auto cs = pkg.stageBytes.find("cs");
    if (cs == pkg.stageBytes.end() || cs->second.empty())
    {
        Logger::Log::Error(
            "{}: {}.shaderpkg has no compute stage, so {}; build the CompileShaderPkgs target, then restart", ownerName,
            packageName, unavailableEffect);
        return nullptr;
    }
    kernel.Meta = std::make_unique<Rendering::ShaderMeta>(std::move(pkg.meta));

    Rendering::ComputePipelineDesc cd{};
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(cs->second));
    cd.DebugName = pipelineDebugName;
    auto captureSet0 = [&kernel](uint32_t setIndex, Rendering::DescriptorSetLayoutDesc& layout)
    {
        if (setIndex == 0u)
            kernel.Set0Layout = layout;
    };
    std::string err;
    if (!Rendering::MaterialHelper::ApplyShaderMetaToComputeDesc(
            device, *kernel.Meta, cd, Rendering::MaterialBuilder::MergeMode::Auto, {true, 128}, captureSet0, &err) ||
        !err.empty())
    {
        Logger::Log::Error("{}: {}.shaderpkg could not build its pipeline layout ({}), so {}; the device's error line "
                           "above names the cause, or build the CompileShaderPkgs target and restart",
                           ownerName, packageName,
                           err.empty() ? std::string_view("unspecified error") : std::string_view(err),
                           unavailableEffect);
        return nullptr;
    }
    kernel.PipelineId = device.InternComputePipeline(std::move(cd));

    const std::string_view missing = FindMissingSet0Binding(*kernel.Meta, requiredBindings);
    if (!missing.empty())
    {
        Logger::Log::Error(
            "{}: {}.shaderpkg reflects no '{}', so {}; build the CompileShaderPkgs target, then restart", ownerName,
            packageName, missing, unavailableEffect);
        kernel.PipelineId = {};
        return nullptr;
    }
    if (!kernel.PipelineId.IsValid() || !device.GetOrCreateComputePipeline(kernel.PipelineId).IsValid())
    {
        Logger::Log::Error(
            "{}: {}.shaderpkg gives no compute pipeline, so {}; the device's error line above names the cause",
            ownerName, packageName, unavailableEffect);
        kernel.PipelineId = {};
        return nullptr;
    }
    if (!heightSampler.IsValid())
        heightSampler = device.CreateSampler(Rendering::SamplerDesc::MaterialLinearClamp(samplerDebugName));
    if (!heightSampler.IsValid())
    {
        Logger::Log::Error(
            "{}: failed to create sampler '{}', so {}; the device's error line above names the cause", ownerName,
            samplerDebugName, unavailableEffect);
        return nullptr;
    }
    return &kernel;
}

} // namespace GameEngine::CBTTerrainECS
