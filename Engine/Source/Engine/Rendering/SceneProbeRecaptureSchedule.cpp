#include "Engine/Rendering/SceneProbeRecaptureSchedule.h"

#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/RenderServices.h"

namespace GameEngine
{
namespace Engine::Renderer
{

SceneProbeWorldEpochs SceneProbeWorldEpochs::Read(const RenderServices& services, uint64_t worldId)
{
    SceneProbeWorldEpochs epochs{};
    epochs.RenderContent = services.RenderContentVersion(worldId);
    epochs.ShadowCasters = services.ReadShadowCasterContentVersion(worldId);
    epochs.Lights = services.WorldLightListVersion(worldId);
    epochs.DynamicDepth = services.GetIdleElisionFrameState().DepthDynamicEpoch;
    epochs.Materials = Material::GetGlobalContentEpoch();
    epochs.Pipelines = services.Materials().PipelineReadinessEpoch();
    epochs.FeatureContent = services.FeatureContentVersion();
    return epochs;
}

void SceneProbeRecaptureSchedule::Tick(float deltaTimeSeconds, const SceneProbeWorldEpochs& epochs,
                                       bool pipelinesBuilding)
{
    m_SecondsSinceBake += deltaTimeSeconds;
    m_PipelinesRest.Observe(epochs.Pipelines, pipelinesBuilding);
    m_FeatureContentRest.Observe(epochs.FeatureContent, false);
}

bool SceneProbeRecaptureSchedule::Due(uint64_t inputDigest, const SceneProbeWorldEpochs& epochs,
                                      float realtimeInterval) const
{
    if (inputDigest == 0)
        return false;
    if (inputDigest != m_LastInputDigest)
        return true;
    if (realtimeInterval < 0.0f)
        return m_ConvergenceBakesRemaining > 0 ||
               (epochs.FeatureContent != m_LastEpochs.FeatureContent && m_FeatureContentRest.Rested()) ||
               (epochs.Pipelines != m_LastEpochs.Pipelines && m_PipelinesRest.Rested());
    if (realtimeInterval == 0.0f)
        return true;
    return m_SecondsSinceBake >= realtimeInterval &&
           (m_ConvergenceBakesRemaining > 0 || epochs != m_LastEpochs);
}

void SceneProbeRecaptureSchedule::ConsumeBake(uint64_t inputDigest, const SceneProbeWorldEpochs& epochs,
                                              bool realtime)
{
    // A Once probe takes a Pipelines or FeatureContent move at its first bake or once that epoch has
    // rested; until then it keeps the old value, so the move re-arms it after the burst.
    const bool takeAtOnce = realtime || m_LastInputDigest == 0;
    const bool pipelinesTaken = takeAtOnce || m_PipelinesRest.Rested();
    const bool pipelinesLanded = pipelinesTaken && epochs.Pipelines != m_LastEpochs.Pipelines;
    const bool featureContentTaken = takeAtOnce || m_FeatureContentRest.Rested();
    const bool featureContentLanded =
        featureContentTaken && epochs.FeatureContent != m_LastEpochs.FeatureContent;
    const bool changed = inputDigest != m_LastInputDigest || pipelinesLanded || featureContentLanded ||
                         (realtime && epochs != m_LastEpochs);
    if (changed)
        m_ConvergenceBakesRemaining = kConvergenceBakes;
    else if (m_ConvergenceBakesRemaining > 0)
        --m_ConvergenceBakesRemaining;
    const uint64_t keptPipelines = m_LastEpochs.Pipelines;
    const uint64_t keptFeatureContent = m_LastEpochs.FeatureContent;
    m_LastInputDigest = inputDigest;
    m_LastEpochs = epochs;
    if (!pipelinesTaken)
        m_LastEpochs.Pipelines = keptPipelines;
    if (!featureContentTaken)
        m_LastEpochs.FeatureContent = keptFeatureContent;
    m_SecondsSinceBake = 0.0f;
}

void SceneProbeRecaptureSchedule::EpochRest::Observe(uint64_t value, bool reset)
{
    if (reset || value != Observed)
    {
        Observed = value;
        FramesRested = 0;
    }
    else if (FramesRested < kPipelineRestFrames)
    {
        ++FramesRested;
    }
}

} // namespace Engine::Renderer
} // namespace GameEngine
