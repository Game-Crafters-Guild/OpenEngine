#include "Engine/Rendering/Pipeline/UndrawnEffects.h"

#include "ECS/Entity.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/PostProcessEffectRegistry.h"
#include "Engine/Rendering/RenderServices.h"

#include "Logger/Logger.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <string_view>
#include <utility>

namespace GameEngine::Engine::Renderer::Pipeline
{
namespace
{
void AddKeys(const nlohmann::json& pass, const char* table, std::vector<std::string>& names)
{
    if (const auto entries = pass.find(table); entries != pass.end() && entries->is_object())
        for (const auto& entry : entries->items())
            names.push_back(entry.key());
}

// Adds the names by which the pass can draw an effect: its type, skipWhen names, push constants and service textures.
void AddNames(const RenderPipelineBlueprint::Pass& pass, std::vector<std::string>& names)
{
    names.push_back(pass.type);
    const nlohmann::json json = nlohmann::json::parse(pass.passJson, nullptr, /*allow_exceptions=*/false);
    AddKeys(json, "skipWhen", names);
    // Without ppOverrides a push constant keeps the value of the pipeline file, whatever a volume says.
    if (const auto overrides = json.find("ppOverrides"); overrides != json.end() && *overrides == true)
        AddKeys(json, "pushConstants", names);
    if (const auto textures = json.find("serviceTextures"); textures != json.end() && textures->is_array())
        for (const auto& texture : *textures)
            if (texture.is_string())
                names.push_back(texture.get<std::string>());
}
} // namespace

std::vector<const Rendering::PostProcessEffectDescriptor*> EffectsWithoutPass(const RenderPipelineBlueprint& blueprint)
{
    std::vector<std::string> names;
    for (const auto& pass : blueprint.passes)
        if (pass.enabled)
            AddNames(pass, names);
    std::vector<const Rendering::PostProcessEffectDescriptor*> effects;
    for (const auto* effect : Rendering::PostProcessEffectRegistry::AllDescriptors())
        if (std::ranges::find_first_of(names, effect->DrawnBy) == names.end())
            effects.push_back(effect);
    return effects;
}

void UndrawnEffects::List(const RenderPipelineBlueprint& blueprint, const Rendering::RenderingDeviceCapabilities* device,
                          const RenderServices& services)
{
    Clear(blueprint.pipelineName);
    const std::vector<const Rendering::PostProcessEffectDescriptor*> withoutPass = EffectsWithoutPass(blueprint);
    for (const auto* effect : Rendering::PostProcessEffectRegistry::AllDescriptors())
    {
        if (std::ranges::find(withoutPass, effect) != withoutPass.end())
            m_Effects.push_back({effect, Cause::NoPass});
        else if (effect->NeedsFilterableFloat32 && device && !device->supportsFilterableFloat32)
            m_Effects.push_back({effect, Cause::DeviceLimit});
        else if (!effect->RequiredPackage.empty() && !services.IsPackageAvailable(effect->RequiredPackage))
            m_Effects.push_back({effect, Cause::MissingPackage});
    }
}

void UndrawnEffects::Clear(std::string_view pipelineName)
{
    m_Effects.clear();
    m_ReportedPictures.clear();
    m_PipelineName = pipelineName;
    m_ReportedMultisampledReflections = false;
    m_ReportedSharpLens = false;
}

void UndrawnEffects::Report(const ECS::World& world, const ECS::EntityHandle& entity, const RenderServices& services)
{
    for (auto it = m_Effects.begin(); it != m_Effects.end();)
    {
        const Rendering::PostProcessEffectDescriptor& effect = *it->Descriptor;
        if (!effect.IsOn(world, entity))
        {
            ++it;
            continue;
        }
        switch (it->Why)
        {
        case Cause::NoPass:
            LOG_WARNING("{} is on, but the render pipeline '{}' has no pass that draws it. Use "
                        "'RenderPipelines/ForwardPlus.rendergraph', or add the pass.",
                        effect.DisplayName, m_PipelineName);
            break;
        case Cause::DeviceLimit:
            LOG_WARNING("{} is on, but this graphics device cannot filter 32-bit float textures. Update the graphics "
                        "driver, and the browser of a web page, or use another device.",
                        effect.DisplayName);
            break;
        case Cause::MissingPackage:
            // The package can be mounted after the pipeline is applied.
            if (!services.IsPackageAvailable(effect.RequiredPackage))
                LOG_WARNING("{} is on, but the package '{}' is not in this project. Add the package, and export an "
                            "exported game again.",
                            effect.DisplayName, effect.RequiredPackage);
            break;
        }
        it = m_Effects.erase(it);
    }
}

void UndrawnEffects::ReportMultisampledReflections(uint32_t sampleCount)
{
    if (std::exchange(m_ReportedMultisampledReflections, true))
        return;
    LOG_WARNING("Screen Space Reflections is on, but a view draws with {}x MSAA, and the reflections need one sample for "
                "each pixel. Set the anti-aliasing of the camera to TAA, or switch the effect off.",
                sampleCount);
}

void UndrawnEffects::ReportLensBlur(float32 largestBlur)
{
    // About one line of a picture with 1080 lines.
    constexpr float32 kSmallestBlurToSee = 0.001f;
    if (largestBlur >= kSmallestBlurToSee || std::exchange(m_ReportedSharpLens, true))
        return;
    LOG_WARNING("Depth of Field is on, but the lens of the camera blurs too little to see. Lower the aperture number or the "
                "field of view of the camera, or set its focus nearer.");
}

void UndrawnEffects::ReportMissingPicture(std::string_view passId, std::string_view path)
{
    if (std::ranges::find(m_ReportedPictures, path) != m_ReportedPictures.end())
        return;
    m_ReportedPictures.emplace_back(path);
    LOG_WARNING("The pass '{}' draws without its picture, because '{}' is not in this project. Add the file, or correct "
                "its path in the render pipeline '{}', and export an exported game again.",
                passId, path, m_PipelineName);
}

} // namespace GameEngine::Engine::Renderer::Pipeline
