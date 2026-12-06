#pragma once

#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Types/Color.h"

#include <cstdint>

namespace GameEngine::Engine::Renderer
{

inline constexpr uint32_t kMaxVolumetricFogLocalVolumes = 64;

enum class VolumetricFogDensityMode : int32_t
{
    Additive = 0,
    Subtractive = 1,
    Override = 2,
};

enum class VolumetricFogGradientMode : int32_t
{
    None = 0,
    LocalX = 1,
    LocalY = 2,
    LocalZ = 3,
    ScreenY = 4,
    MainLight = 5,
};

struct VolumetricFogLocalVolume
{
    bool enabled = true;
    int32_t shape = 0;
    VolumetricFogDensityMode densityMode = VolumetricFogDensityMode::Additive;
    VolumetricFogGradientMode gradientMode = VolumetricFogGradientMode::None;
    float weight = 1.0f;
    float density = 0.02f;
    float blendDistance = 0.0f;
    // The exact world position: each view moves it to its own render origin (ViewRelativePoint).
    Mathematics::WorldPosition center;
    Mathematics::Vector3 axisX{1.0f, 0.0f, 0.0f};
    Mathematics::Vector3 axisY{0.0f, 1.0f, 0.0f};
    Mathematics::Vector3 axisZ{0.0f, 0.0f, 1.0f};
    Mathematics::Vector3 halfExtents{0.5f, 0.5f, 0.5f};
    ColorLinear albedo{0.82f, 0.78f, 0.72f};
    ColorLinear emission{0.0f, 0.0f, 0.0f};
    ColorLinear gradientLowTint{1.0f, 1.0f, 1.0f};
    ColorLinear gradientHighTint{1.0f, 1.0f, 1.0f};
    float gradientStrength = 0.0f;
    float densityThreshold = 0.0f;
    float densityThresholdSoftness = 0.15f;
};

} // namespace GameEngine::Engine::Renderer
