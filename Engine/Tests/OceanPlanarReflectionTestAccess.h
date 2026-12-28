#pragma once

// Test-only seam onto the mirror camera of OceanPlanarReflection. Friended by OceanPlanarReflection.

#include "Ocean/OceanPlanarReflection.h"
#include "Rendering/Camera/CameraTypes.h"

namespace GameEngine::Ocean
{
struct OceanPlanarReflectionTestAccess
{
    static Mathematics::Vector3 DrawPlane(const Rendering::CameraData& main, const OceanParamsGPU& params,
                                          const OceanClipSim& clip, const OceanAnchor& anchor,
                                          uint32 width, uint32 height, bool letterboxed)
    {
        return OceanPlanarReflection::DrawPlane(main, params, clip, anchor, width, height, letterboxed);
    }

    // The camera that draws the reflection of `main` about the plane y = seaLevel.
    static Rendering::CameraData MirroredCamera(const Rendering::CameraData& main, float seaLevel)
    {
        return OceanPlanarReflection::MakeMirroredCamera(main, seaLevel);
    }
};
} // namespace GameEngine::Ocean
