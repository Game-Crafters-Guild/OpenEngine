#pragma once

#include "Rendering/Core/Device.h"
#include "Types/Types.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace GameEngine::ECS
{
class World;
struct EntityHandle;
} // namespace GameEngine::ECS

namespace GameEngine::Rendering
{
struct PostProcessEffectDescriptor;
}

namespace GameEngine::Engine::Renderer
{
class RenderServices;
}

namespace GameEngine::Engine::Renderer::Pipeline
{
struct RenderPipelineBlueprint;

// The registered effects that no enabled pass of `blueprint` draws (PostProcessEffectDescriptor::DrawnBy).
std::vector<const Rendering::PostProcessEffectDescriptor*> EffectsWithoutPass(const RenderPipelineBlueprint& blueprint);

// What the active render pipeline cannot draw: a post-process effect that a scene switches on, or the picture of a pass.
// And depth of field whose lens blurs too little to see. Each says so once in the log for each pipeline that is
// applied, with what to do. Main thread.
class UndrawnEffects
{
  public:
    // Lists the effects that `blueprint` has no pass for, that `device` cannot draw, or whose package is not mounted.
    // `device` is null when there is no device.
    void List(const RenderPipelineBlueprint& blueprint, const Rendering::RenderingDeviceCapabilities* device,
              const RenderServices& services);
    // Forgets the effects and what was said. The next lines name the pipeline `pipelineName`.
    void Clear(std::string_view pipelineName = {});
    bool IsEmpty() const { return m_Effects.empty(); }

    // Logs each listed effect that is on in the volume `entity`, and takes it off the list.
    void Report(const ECS::World& world, const ECS::EntityHandle& entity, const RenderServices& services);
    // Logs that a view with `sampleCount` samples for each pixel has no screen-space reflections.
    void ReportMultisampledReflections(uint32_t sampleCount);
    // Logs that depth of field does not show when `largestBlur` (PostProcessSettings::LargestLensBlur) is too small.
    void ReportLensBlur(float32 largestBlur);
    // Logs that the pass `passId` runs without the asset `path`, which no asset source holds.
    void ReportMissingPicture(std::string_view passId, std::string_view path);

  private:
    enum class Cause : uint8_t
    {
        NoPass,
        DeviceLimit,
        MissingPackage,
    };
    struct Effect
    {
        const Rendering::PostProcessEffectDescriptor* Descriptor = nullptr;
        Cause Why = Cause::NoPass;
    };

    std::vector<Effect> m_Effects;
    // The paths that ReportMissingPicture has logged.
    std::vector<std::string> m_ReportedPictures;
    std::string m_PipelineName;
    bool m_ReportedMultisampledReflections = false;
    bool m_ReportedSharpLens = false;
};

} // namespace GameEngine::Engine::Renderer::Pipeline
