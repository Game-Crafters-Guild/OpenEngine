#pragma once

// Test-only seam onto private internals of DDGIProbeFeature. Friended by DDGIProbeFeature.

#include "Engine/Rendering/DDGIProbeFeature.h"

#include <cstdint>
#include <span>
#include <vector>

namespace GameEngine::Engine::Renderer
{

struct DDGIProbeFeatureTestAccess
{
    using PackedLight = DDGIProbeFeature::PackedLight;

    static void GatherProbeLights(RenderServices& services, uint64_t worldId,
                                  std::span<const Rendering::GPUInstance> instances, bool useHardware,
                                  DDGIEmitterAreas& emitterAreas, DDGIEmitterMaterials& emitterMaterials,
                                  std::vector<PackedLight>& outPackedLights,
                                  std::vector<GIWorldLightGrid::LightInput>& outGridInputs,
                                  size_t* outAnalyticCount = nullptr, size_t* outEmitterCount = nullptr)
    {
        DDGIProbeFeature::GatherProbeLights(services, worldId, instances, useHardware, emitterAreas,
                                            emitterMaterials, outPackedLights, outGridInputs,
                                            outAnalyticCount, outEmitterCount);
    }

    static Rendering::BufferHandle GetC0RayBuffer(const DDGIProbeFeature& feature)
    {
        return feature.m_C0.RayBuffer;
    }

    static uint64_t GetC0RayBufferBytes(const DDGIProbeFeature& feature)
    {
        return static_cast<uint64_t>(feature.m_C0.ProbeTotal) *
               static_cast<uint64_t>(feature.m_C0.AllocatedRaysPerProbe) * sizeof(float) * 4u;
    }

    static uint32_t GetC0ProbeTotal(const DDGIProbeFeature& feature)
    {
        return static_cast<uint32_t>(feature.m_C0.ProbeTotal);
    }

    static uint32_t GetC0RaysPerProbe(const DDGIProbeFeature& feature)
    {
        return static_cast<uint32_t>(feature.m_C0.AllocatedRaysPerProbe);
    }

    static void SetConvergedThrottle(DDGIProbeFeature& feature, bool throttled)
    {
        feature.m_SolveBudget.SetConvergedThrottle(throttled);
    }

    static bool IsConvergedThrottled(const DDGIProbeFeature& feature)
    {
        return feature.m_SolveBudget.IsConvergedThrottled();
    }

    static uint32_t SelectPrimarySun(std::span<const PackedLight> packedLights,
                                     Mathematics::Vector3& outDirectionWS, ColorLinear& outRadiance)
    {
        return DDGIProbeFeature::SelectPrimarySun(packedLights, outDirectionWS, outRadiance);
    }
};

}  // namespace GameEngine::Engine::Renderer
