#pragma once

#include "Mathematics/CubeFaces.h"
#include "Mathematics/Vector3.h"

#include <array>

namespace GameEngine::Engine::Renderer
{
/// The world basis of one environment cube face: sky_capture_cube.frag casts the ray Right * (2u - 1) + Up *
/// (1 - 2v) + Forward at viewport UV (u, v), and a probe's face camera looks along Forward with Up.
struct EnvironmentCubeFaceBasis
{
    Mathematics::Vector3 Right;
    Mathematics::Vector3 Up;
    Mathematics::Vector3 Forward;
};

/// The faces in layer order (+X, -X, +Y, -Y, +Z, -Z). Each texel's ray is the direction a cube map lookup
/// reads at that texel (IblShaderContract.TheEnvironmentCubeFacesWriteTheTexelsTheirDirectionsLookUp).
inline constexpr std::array<EnvironmentCubeFaceBasis, Mathematics::kCubeFaceCount> kEnvironmentCubeFaces{{
    {{0.0f, 0.0f, -1.0f}, {0.0f, 1.0f, 0.0f}, {1.0f, 0.0f, 0.0f}},   // +X
    {{0.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f}, {-1.0f, 0.0f, 0.0f}},   // -X
    {{1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, -1.0f}, {0.0f, 1.0f, 0.0f}},   // +Y
    {{1.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {0.0f, -1.0f, 0.0f}},   // -Y
    {{1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, 1.0f}},    // +Z
    {{-1.0f, 0.0f, 0.0f}, {0.0f, 1.0f, 0.0f}, {0.0f, 0.0f, -1.0f}},  // -Z
}};
} // namespace GameEngine::Engine::Renderer
