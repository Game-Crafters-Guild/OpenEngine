#pragma once

#include "Types/Types.h"

#include <array>
#include <filesystem>
#include <optional>

#include <nlohmann/json_fwd.hpp>

namespace GameEngine::Engine::Renderer
{
class RenderServices;
}

namespace GameEngine::Rendering
{

/// Where the size of the sun's shadow map comes from.
enum class DirectionalShadowSizeSource : uint8
{
    Default,          ///< The settings name no size.
    ProjectSetting,   ///< The settings name a size.
    UnreadableValue,  ///< The settings hold a size value that cannot be read; the default applies.
};

/// The project's settings for the sun's cascaded shadow map, and the sole owner of their serialized shape. The
/// Editor and a built game read the same keys, so both draw the sun's shadow at the same size:
///
///   authored  <ProjectRoot>/.Editor/ProjectSettings.json -> "rendering": { ... }
///   shipped   <exe dir>/game.config                      -> "rendering": { ... }
///
///   { "rendering": { "directionalShadowResolution": 4096, "directionalShadowProjection": "stable" } }
///
/// The size is the width and height of each cascade, in texels. The ShadowMap pipeline node sets the cascade count
/// and the size of the spot, point and area light maps ("punctualResolution"), not this size.
struct DirectionalShadowProjectSettings
{
    static constexpr const char* kResolutionKey = "directionalShadowResolution";
    static constexpr const char* kProjectionKey = "directionalShadowProjection";
    static constexpr const char* kCloseProjectionToken = "close";
    static constexpr const char* kStableProjectionToken = "stable";
    /// The size of a project that names none, and of a renderer that no project settings reached.
    static constexpr uint32 kDefaultResolution = 4096;
    /// The sizes a project can choose, the one list of them. A whole number between two steps reads as the nearer.
    static constexpr std::array<uint32, 4> kResolutionSteps = {1024, 2048, 4096, 8192};
    /// Where a user changes both settings; warnings and the size line name it.
    static constexpr const char* kSettingsPath = "Project Settings > Rendering > Directional Shadows";

    /// The width and height of each cascade, in texels: one of kResolutionSteps. Empty when the settings name no
    /// size that ReadFrom could read; EffectiveResolution then gives kDefaultResolution.
    std::optional<uint32> Resolution;
    /// True when the settings hold a size value that ReadFrom could not read. Resolution is then empty.
    bool ResolutionUnreadable = false;
    /// True selects the Stable projection, false the Close projection.
    bool StableProjection = false;

    uint32 EffectiveResolution() const { return Resolution.value_or(kDefaultResolution); }
    DirectionalShadowSizeSource SizeSource() const;

    /// The step of kResolutionSteps nearest to `requested`; the smaller step on a tie.
    static uint32 NearestResolutionStep(uint32 requested);

    /// Reads the two keys of a "rendering" object. An absent key keeps its default. A size that is a whole number but
    /// not a step reads as the nearest step; any other size value, and a projection other than "close" or "stable",
    /// keeps the default. Each of these values logs one warning that names `sourceFile`, unless `sourceFile` is empty.
    static DirectionalShadowProjectSettings ReadFrom(const nlohmann::json& rendering,
                                                     const std::filesystem::path& sourceFile);

    /// Writes the projection key, and the resolution key when Resolution holds a size, into a "rendering" object.
    /// An empty Resolution removes the resolution key, so a built game reads the default as the Editor does. Every
    /// other key stays as it is.
    void WriteTo(nlohmann::json& rendering) const;

    /// Sets the size and the projection of the sun's shadow map of `renderServices`
    /// (ShadowMapRenderFeature::ApplyProjectSettings).
    void ApplyTo(Engine::Renderer::RenderServices& renderServices) const;
};

} // namespace GameEngine::Rendering
