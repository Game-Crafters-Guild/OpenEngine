#pragma once

#include "Rendering/Materials/MaterialAlphaMode.h"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ForestBench
{

/// The bytes of `text`.
std::vector<std::uint8_t> ToBytes(std::string_view text);

/// The GUID the project's asset database derives for the project asset at `path`.
std::string ProjectGuid(std::string_view path);

/// A scene or prefab reference to the project asset at `path`, with its derived GUID.
std::string AssetRef(std::string_view path);

/// The light a material emits: a linear color and a luminance in nits. The color is three doubles, not a
/// ColorLinear, so the material file holds the decimals as written here.
struct MaterialEmission
{
    double Red = 1.0;
    double Green = 1.0;
    double Blue = 1.0;
    float LuminanceNits = 0.0f;
};

/// A StandardPBR material file of the bench. Doubles keep the decimals the pinned files hold.
struct MaterialDescription
{
    std::string_view Name;
    /// An engine surface shader, or the path of a shader graph file relative to the material's folder.
    std::string_view SurfaceShader = "Surfaces/standard_pbr.glsl";
    MaterialAlphaMode AlphaMode = MaterialAlphaMode::Opaque;
    bool DoubleSided = false;
    /// The grey of the base color, linear, 0 to 1.
    double Grey = 1.0;
    double Roughness = 1.0;
    /// The alpha cutoff of a Mask material.
    float AlphaCutoff = 0.5f;
    /// The project path of the albedo texture; none draws the base color alone.
    std::optional<std::string_view> AlbedoTexture;
    std::optional<MaterialEmission> Emission;
};

/// The bytes of the material file that `material` describes.
std::vector<std::uint8_t> MaterialFile(const MaterialDescription& material);

/// Appends the sun of the Blank project template (100,000 lux, four shadow cascades), a sky, and a ground
/// plane that reaches 200 m past `halfExtent` on every side.
void AppendLightingAndGround(std::string& text, float halfExtent);

} // namespace GameEngine::ForestBench
