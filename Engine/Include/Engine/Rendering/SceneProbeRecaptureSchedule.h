#pragma once

#include <cstdint>

namespace GameEngine
{
namespace Engine::Renderer
{

class RenderServices;

/// The epochs a scene reflection probe capture can see move between bakes
/// that its own input digest leaves out: moved or edited renderables, shadow
/// casters, lights, dynamic depth (terrain, ocean, grass, playing characters),
/// material properties, draws that were skipped while their pipelines built,
/// and the content of features such as the terrain. Shader-time animation,
/// playing video textures and blend-only forward producers such as particles
/// move none of them.
struct SceneProbeWorldEpochs
{
    uint64_t RenderContent = 0;
    uint64_t ShadowCasters = 0;
    uint64_t Lights = 0;
    /// Global, not per world: it advances every frame while any depth-writing
    /// producer or dynamic-depth feature is active anywhere.
    uint64_t DynamicDepth = 0;
    /// Global: Material::GetGlobalContentEpoch, moved by any material property
    /// edit or reload. A playing video texture uploads into the texture it is
    /// bound to and does not move it.
    uint64_t Materials = 0;
    /// Global: MaterialSystem::PipelineReadinessEpoch, moved when a draw the
    /// publish gate skipped (its pipeline variant compiling, or its pipeline
    /// cold for the capture's pass format) can draw. A capture taken while a
    /// pipeline built is missing that draw, and nothing else here moves when it
    /// lands; how long the build took (shader bytes, cache state, machine) then
    /// decided what the probe keeps.
    uint64_t Pipelines = 0;
    /// Global: RenderServices::FeatureContentVersion, moved when content a
    /// feature draws outside the instance path changes (a terrain sculpt, a
    /// load, streamed tiles or pages), never by the tessellation for the camera.
    uint64_t FeatureContent = 0;

    bool operator==(const SceneProbeWorldEpochs&) const = default;

    static SceneProbeWorldEpochs Read(const RenderServices& services, uint64_t worldId);
};

/// When a scene reflection probe recaptures. A capture photographs a scene lit
/// by the previous bake, so every change is followed by convergence bakes.
/// Once probes recapture when their inputs change, or when the FeatureContent
/// or Pipelines epoch moved and then rested (kPipelineRestFrames; for Pipelines
/// also with no build in flight): a burst costs one recapture after it ends.
/// A probe's first bake takes both epochs as they are.
/// Realtime probes also recapture while any of the world's epochs move, at most
/// once per interval, and a world at rest is not recaptured once its
/// convergence bakes are done.
class SceneProbeRecaptureSchedule
{
  public:
    static constexpr uint32_t kConvergenceBakes = 2;
    /// Frames the Pipelines epoch (with no pipeline build in flight) and the
    /// FeatureContent epoch must stay unchanged before a Once probe recaptures
    /// for them: the IBL rebake throttle window
    /// (ImageBasedLightingFeature::kIblRebakeIntervalFrames).
    static constexpr uint32_t kPipelineRestFrames = 8;

    /// Called once per frame with that frame's epochs and whether any pipeline
    /// build is in flight (PipelineVariantCache::HasAnyPipelineBuildsInFlight).
    void Tick(float deltaTimeSeconds, const SceneProbeWorldEpochs& epochs, bool pipelinesBuilding);

    /// `inputDigest` is the probe's own inputs (0 = no content: never due).
    /// `realtimeInterval` < 0 marks a Once probe; 0 recaptures every frame.
    bool Due(uint64_t inputDigest, const SceneProbeWorldEpochs& epochs, float realtimeInterval) const;

    /// Records the bake that consumes this frame's state.
    void ConsumeBake(uint64_t inputDigest, const SceneProbeWorldEpochs& epochs, bool realtime);

  private:
    // The rest of one epoch: the value last observed, and the ticks it has held since it moved or a reset.
    struct EpochRest
    {
        uint64_t Observed = 0;
        uint32_t FramesRested = 0;

        void Observe(uint64_t value, bool reset);
        bool Rested() const { return FramesRested >= kPipelineRestFrames; }
    };

    uint64_t m_LastInputDigest = 0;
    SceneProbeWorldEpochs m_LastEpochs{};
    uint32_t m_ConvergenceBakesRemaining = 0;
    float m_SecondsSinceBake = 0.0f;
    EpochRest m_PipelinesRest;
    EpochRest m_FeatureContentRest;
};

} // namespace Engine::Renderer
} // namespace GameEngine
