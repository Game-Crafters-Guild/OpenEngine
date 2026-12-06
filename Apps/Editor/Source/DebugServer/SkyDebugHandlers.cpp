#include "DebugServer/SkyDebugHandlers.h"

#include "Core/Engine.h"
#include "DebugServer/DebugServerReply.h"
#include "DebugServer/EditorDebugServer.h"
#include "ECS/Entity.h" // ECS::World
#include "Engine/Rendering/IEnvironmentSource.h" // complete type for the feature's unique_ptr
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Rendering/Sky/SkyViewLutAltitude.h"
#include "Rendering/Sky/SkySettings.h"
#include "Serialization/JsonMath.h"
#include "Types/Color.h"

#include <array>
#include <memory>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace GameEngine
{

using json = nlohmann::json;

namespace
{

json Rgb(const ColorLinear& c)
{
    return json::array({c.r, c.g, c.b});
}

// Every float is reported as a double converted from the float, which is exact, so equal JSON means
// equal bits (apart from the sign of zero, which JSON keeps as -0).
json DescribeSkySettings(const Rendering::SkySettings& s)
{
    return json{
        {"timeOfDayHours", s.timeOfDayHours},
        {"exposureEV", s.exposureEV},
        {"scatteringSunDir", Serialization::ToJson(s.scatteringSunDir)},
        {"primarySunDir", Serialization::ToJson(s.primarySunDir)},
        {"primarySunColor", Rgb(s.primarySunColor)},
        {"primarySunGroundColor", Rgb(s.primarySunGroundColor)},
        {"primarySunIntensity", s.primarySunIntensity},
        {"showSunDisk", s.showSunDisk},
        {"sunSize", s.sunSize},
        {"moonDirWS", Serialization::ToJson(s.moonDirWS)},
        {"moonIntensity", s.moonIntensity},
        {"moonAngularRadius", s.moonAngularRadius},
        {"showMoonDisk", s.showMoonDisk},
        {"moonExposureEV", s.moonExposureEV},
        {"moonArcPosition", s.moonArcPosition},
        {"fallingStarsEnabled", s.fallingStarsEnabled},
        {"nightSkyBlend", s.nightSkyBlend},
        {"skyTimeSeconds", s.skyTimeSeconds},
        {"starLimitingMagnitude", s.starLimitingMagnitude},
        {"starHighlightCompression", s.starHighlightCompression},
        {"starTwinkleAmount", s.starTwinkleAmount},
        {"starGlow", s.starGlow},
        {"starTwinkleRate", s.starTwinkleRate},
        {"starCoreScale", s.starCoreScale},
        {"starSpikes", s.starSpikes},
        {"starSpikeLength", s.starSpikeLength},
        {"starShape", s.starShape},
        {"starObserver", s.starObserver == 0 ? "Eye" : "Camera"},
        {"iblIntensity", s.iblIntensity},
        {"iblLowerHemisphereDarkness", s.iblLowerHemisphereDarkness},
        {"skyMode", s.skyMode},
        {"groundAlbedo", Rgb(s.groundAlbedo)},
        {"groundNightColor", Rgb(s.groundNightColor)},
        {"groundBrightness", s.groundBrightness},
        {"belowHorizonMode", s.belowHorizonMode},
        {"belowHorizonBlendSharpness", s.belowHorizonBlendSharpness},
        {"belowHorizonDarkness", s.belowHorizonDarkness},
        {"belowHorizonDarkColor", Rgb(s.belowHorizonDarkColor)},
        {"groundHazeStrength", s.groundHazeStrength},
        {"groundHorizonColor", Rgb(s.groundHorizonColor)},
        {"groundHorizonNightColor", Rgb(s.groundHorizonNightColor)},
        {"nightSkyHorizonColor", Rgb(s.nightSkyHorizonColor)},
        {"groundHorizonCosWidth", s.groundHorizonCosWidth},
        {"groundHorizonNightCosWidth", s.groundHorizonNightCosWidth}};
}

// The names of SkyLightVariantOverride, in its order, as set_sky_light_variant takes them.
constexpr std::array<std::string_view, 3> kSkyLightVariantModes = {"automatic", "planet", "plain"};

const char* DescribeVariant(Rendering::SkyLightViewVariant variant)
{
    return variant == Rendering::SkyLightViewVariant::Planet ? "planet" : "plain";
}

const char* DescribeWorld(Rendering::SkyLightWorld world)
{
    switch (world)
    {
    case Rendering::SkyLightWorld::Sphere:
        return "sphere";
    case Rendering::SkyLightWorld::Flat:
        return "flat";
    case Rendering::SkyLightWorld::None:
        break;
    }
    return "none";
}

Engine::Renderer::ImageBasedLightingFeature* FindImageBasedLighting()
{
    auto* renderServices = EngineCore::GetInstance().GetRenderServices();
    return renderServices ? renderServices->GetFeature<Engine::Renderer::ImageBasedLightingFeature>() : nullptr;
}

// The world of the open scene: a forced variant holds for its views, and a scene load makes a new one.
uint64_t FindSceneWorldId()
{
    const ECS::World* world = EngineCore::GetInstance().GetPrimaryWorld();
    return world ? world->GetWorldId() : 0u;
}

// The share of the planet light `view` of world `worldId` draws: the override's, else the share of its last
// decision; 0 off a sphere.
float ResolveDrawnShare(const Engine::Renderer::ImageBasedLightingFeature& ibl,
                        const Engine::Renderer::SkyLightViewState* view, uint64_t worldId)
{
    if (ibl.GetSkyLightWorld() != Rendering::SkyLightWorld::Sphere)
        return 0.0f;
    switch (ibl.GetSkyLightVariantOverride(worldId))
    {
    case Engine::Renderer::SkyLightVariantOverride::Planet:
        return 1.0f;
    case Engine::Renderer::SkyLightVariantOverride::Plain:
        return 0.0f;
    case Engine::Renderer::SkyLightVariantOverride::Automatic:
        break;
    }
    return view && view->RuleShare ? view->DrawnShare : 0.0f;
}

// Each view's sky light: the variant and the share of the planet light it draws, the rule's own, the camera's height
// over the ground under it, that ground's height over the planet's radius and the frame of the decision; and the
// height the cubes baked at, so a recording can pair each frame with its share and its bake height.
json DescribeSkyLightVariants(const Engine::Renderer::ImageBasedLightingFeature& ibl)
{
    json views = json::array();
    for (const Rendering::ViewDesc& view : EngineCore::GetInstance().GetRenderServices()->Views().GetViews())
    {
        const Engine::Renderer::SkyLightViewState* state = ibl.FindSkyLightView(view.id);
        const float share = ResolveDrawnShare(ibl, state, view.worldId);
        json entry = {{"viewId", static_cast<uint32_t>(view.id)},
                      {"viewName", view.debugName ? view.debugName : ""},
                      {"variant", DescribeVariant(Rendering::SkyLightViewVariantOf(share))},
                      {"share", share},
                      {"ruleVariant", nullptr},
                      {"ruleShare", nullptr},
                      {"heightOverGroundMeters", nullptr},
                      {"groundAltitudeMeters", nullptr},
                      {"frame", nullptr}};
        if (state && state->RuleShare)
        {
            entry["ruleVariant"] = DescribeVariant(Rendering::SkyLightViewVariantOf(*state->RuleShare));
            entry["ruleShare"] = *state->RuleShare;
            entry["heightOverGroundMeters"] = state->HeightOverGroundMeters;
            entry["frame"] = state->Frame;
        }
        if (state && state->GroundAltitudeMeters)
            entry["groundAltitudeMeters"] = *state->GroundAltitudeMeters;
        views.push_back(std::move(entry));
    }
    const auto mode = ibl.GetSkyLightVariantOverride(FindSceneWorldId());
    return json{{"mode", kSkyLightVariantModes[static_cast<size_t>(mode)]},
                {"world", DescribeWorld(ibl.GetSkyLightWorld())},
                {"shareFromMeters", Rendering::kSkyLightPlanetShareFromMeters},
                {"shareToMeters", Rendering::kSkyLightPlanetShareToMeters},
                {"cubesBakeAltitudeMeters", ibl.GetSkyBakeEyeAltitude()},
                {"views", std::move(views)}};
}

json GetSkyLightVariants(const EditorDebugServer::RequestContext&)
{
    const auto* ibl = FindImageBasedLighting();
    if (!ibl)
        return Editor::RefuseRequest("No image-based lighting feature: the renderer has not created one");
    return DescribeSkyLightVariants(*ibl);
}

json SetSkyLightVariant(const EditorDebugServer::RequestContext& ctx)
{
    auto* ibl = FindImageBasedLighting();
    if (!ibl)
        return Editor::RefuseRequest("No image-based lighting feature: the renderer has not created one");
    const bool hasMode = ctx.params.is_object() && ctx.params.contains("mode") && ctx.params["mode"].is_string();
    const std::string mode = hasMode ? ctx.params["mode"].get<std::string>() : std::string{};
    for (size_t modeIndex = 0; modeIndex < kSkyLightVariantModes.size(); ++modeIndex)
    {
        if (mode != kSkyLightVariantModes[modeIndex])
            continue;
        ibl->SetSkyLightVariantOverride(static_cast<Engine::Renderer::SkyLightVariantOverride>(modeIndex),
                                        FindSceneWorldId());
        return DescribeSkyLightVariants(*ibl);
    }
    return Editor::RefuseRequest("mode must be \"automatic\", \"planet\" or \"plain\"");
}

// A record of each view's drawn sky light, one sample per rendered frame while it runs (record_sky_light), so a frame
// recording can pair every frame with the share and the bake height it was drawn with. While it records and is not
// full, its queued render callback makes each frame build the capture composite. A full record queues nothing.
struct SkyLightRecording
{
    // Samples: ten minutes at 60 frames a second.
    static constexpr size_t kMaxSamples = 36000;
    EditorDebugServer* Server = nullptr;
    bool On = false;
    bool Queued = false;
    json Samples = json::array();
};

void QueueSkyLightSample(const std::shared_ptr<SkyLightRecording>& recording);

// Records this frame's sky light of every view that has decided one, then queues itself for the next frame until
// the record is full.
void SampleSkyLight(const std::shared_ptr<SkyLightRecording>& recording)
{
    recording->Queued = false;
    if (!recording->On)
        return;
    const auto* ibl = FindImageBasedLighting();
    if (ibl && recording->Samples.size() < SkyLightRecording::kMaxSamples)
    {
        json views = json::array();
        for (const Rendering::ViewDesc& view : EngineCore::GetInstance().GetRenderServices()->Views().GetViews())
        {
            const Engine::Renderer::SkyLightViewState* state = ibl->FindSkyLightView(view.id);
            if (!state || !state->RuleShare)
                continue;
            views.push_back({{"viewName", view.debugName ? view.debugName : ""},
                             {"frame", state->Frame},
                             {"share", ResolveDrawnShare(*ibl, state, view.worldId)},
                             {"ruleShare", *state->RuleShare},
                             {"heightOverGroundMeters", state->HeightOverGroundMeters},
                             {"groundAltitudeMeters", state->GroundAltitudeMeters.value_or(0.0f)}});
        }
        recording->Samples.push_back(
            {{"cubesBakeAltitudeMeters", ibl->GetSkyBakeEyeAltitude()}, {"views", std::move(views)}});
    }
    if (recording->Samples.size() < SkyLightRecording::kMaxSamples)
        QueueSkyLightSample(recording);
}

void QueueSkyLightSample(const std::shared_ptr<SkyLightRecording>& recording)
{
    if (recording->Queued)
        return;
    recording->Queued = true;
    recording->Server->EnqueueRenderCallback([recording] { SampleSkyLight(recording); });
}

json RecordSkyLight(const std::shared_ptr<SkyLightRecording>& recording, const EditorDebugServer::RequestContext& ctx)
{
    const std::string action = ctx.params.is_object() ? ctx.params.value("action", std::string{}) : std::string{};
    if (action == "start")
    {
        recording->Samples = json::array();
        recording->On = true;
        QueueSkyLightSample(recording);
        return json{{"recording", true}};
    }
    if (action == "stop")
    {
        recording->On = false;
        json samples = std::move(recording->Samples);
        recording->Samples = json::array();
        const bool truncated = samples.size() >= SkyLightRecording::kMaxSamples;
        return json{{"recording", false}, {"truncated", truncated}, {"samples", std::move(samples)}};
    }
    return Editor::RefuseRequest("action must be \"start\" or \"stop\"");
}

} // namespace

void RegisterSkyDebugHandlers(EditorDebugServer& server)
{
    // set_sky_light_variant — on a spherical planet, every view of the open scene draws the sky light by its own rule
    // ("automatic", the default) or with one variant ("planet", "plain"). Opening a scene returns to automatic; not
    // saved. Replies as get_sky_light_variants.
    server.RegisterHandler("set_sky_light_variant", SetSkyLightVariant);
    // get_sky_light_variants — the mode, the world's kind, the switch heights and, for each view, the variant
    // it draws, the rule's choice, its camera's height over the ground and the ground's height.
    server.RegisterHandler("get_sky_light_variants", GetSkyLightVariants);
    // record_sky_light — "start" records each view's share, rule share, height, ground and decision frame and the
    // cubes' bake height each rendered frame (while it records and is not full, every frame builds the capture
    // composite); "stop" returns the samples and "truncated", true when the record reached kMaxSamples and stopped.
    auto recording = std::make_shared<SkyLightRecording>();
    recording->Server = &server;
    server.RegisterHandler("record_sky_light", [recording](const EditorDebugServer::RequestContext& ctx)
                           { return RecordSkyLight(recording, ctx); });

    // get_sky_settings — the SkySettings the sky feature holds for this frame. "active" is false
    // when no sky is drawn (no enabled Sky Environment, or an HDRI skybox without one).
    server.RegisterHandler("get_sky_settings", [](const EditorDebugServer::RequestContext&) -> json
    {
        auto* renderServices = EngineCore::GetInstance().GetRenderServices();
        const auto* sky = renderServices ? renderServices->GetFeature<Engine::Renderer::SkyRenderFeature>() : nullptr;
        if (!sky)
            return Editor::RefuseRequest("No sky feature: the renderer has not created one");
        if (!sky->HasActiveSettings())
            return json{{"active", false}};
        return json{{"active", true}, {"settings", DescribeSkySettings(sky->GetSettings())}};
    });
}

} // namespace GameEngine
