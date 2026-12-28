#pragma once

#include "Rendering/Core/Device.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"

#include <memory>
#include <span>
#include <string_view>

namespace GameEngine::CBTTerrainECS
{

/// Loaded compute shader package, reflected set-0 descriptor layout, and interned pipeline for a
/// planar terrain bake (shadow clearance or sky visibility).
struct TerrainBakeKernel
{
    bool LoadAttempted = false;
    Rendering::ComputePipelineId PipelineId{};
    std::unique_ptr<Rendering::ShaderMeta> Meta;
    Rendering::DescriptorSetLayoutDesc Set0Layout{};
};

/// Loads `Shaders/<packageName>.shaderpkg` on first call, reflects and validates every binding name
/// in `requiredBindings` in set 0, interns the compute pipeline, and creates `heightSampler` on first
/// success. Logs once on failure (stating `unavailableEffect`) and returns nullptr until reset
/// (for example on device rebuild).
TerrainBakeKernel* EnsureTerrainBakeKernel(Rendering::IDevice& device, TerrainBakeKernel& kernel,
                                           Rendering::SamplerHandle& heightSampler, const char* ownerName,
                                           const char* packageName, const char* pipelineDebugName,
                                           const char* samplerDebugName, std::string_view unavailableEffect,
                                           std::span<const std::string_view> requiredBindings);

} // namespace GameEngine::CBTTerrainECS
