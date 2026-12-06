#pragma once

#include <string_view>
#include <vector>

namespace GameEngine::Engine::Renderer
{
struct PostProcessSettings;
struct VolumetricFogLocalVolume;
}

namespace GameEngine::Editor
{

// The Scene View toolbar's post-processing switches: the master post-processing
// button and the per-effect entries of its menu. An effect whose entry is off,
// or every listed effect while post processing is off, runs no pass in the view.
struct SceneViewPostProcessSwitches
{
    bool PostProcessing = true;
    bool Bloom = true;
    bool Tonemap = true;
    bool ColorFilter = true;
    bool ContrastAdaptiveSharpening = true;
    bool Crt = true;
    // Height fog and volumetric fog, of global and of local volumes.
    bool Fog = true;
};

/// Applies the switches to the view's blended settings and to its local volumetric fog
/// volumes: with fog off, the list is empty. "Tonemapping off" depends on the display:
/// with `hdrOutputActive` the view shows no look (the exposed linear image rolled into
/// the headroom); on SDR, where no look would hard-clip highlights, the Neutral look.
void ApplySceneViewPostProcessSwitches(const SceneViewPostProcessSwitches& switches,
                                       bool hdrOutputActive,
                                       Engine::Renderer::PostProcessSettings& settings,
                                       std::vector<Engine::Renderer::VolumetricFogLocalVolume>& localFogVolumes);

/// True for the display name of a post effect that the Fog switch turns off. The menu shows
/// the Fog row while an enabled volume of the scene has one of these effects.
bool IsSceneViewFogEffect(std::string_view effectDisplayName);

} // namespace GameEngine::Editor
