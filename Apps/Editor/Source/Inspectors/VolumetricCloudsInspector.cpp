#include "Inspectors/VolumetricCloudsInspector.h"
#include "Inspectors/VolumetricCloudsShadowRows.h"

#include "InspectorRegistry.h"

#include "Components/Rendering/PostProcessEffects/VolumetricClouds.h"
#include "Components/Rendering/PostProcessEffects/VolumetricCloudsPresets.h"
#include "Core/Engine.h"
#include "Editor/Entities/EditorECSHelpers.h"
#include "EditorChangeNotifications.h"
#include "Engine/Rendering/RenderServices.h"

#include "Inspectors/InspectorComponent/InspectorComponentRowHelpers.h"
#include "Inspectors/InspectorDragHelpers.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Mathematics/Interpolation.h"
#include "UI/Controls/InspectorNotice.h"
#include "UndoRedo/UndoRedoService.h"

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>

namespace GameEngine
{

using Components::VolumetricCloudsPreset;

static constexpr EnumEntry<VolumetricCloudsPreset> kCloudPresets[] = {
    {VolumetricCloudsPreset::Custom, "Custom"},
    {VolumetricCloudsPreset::FairWeatherCumulus, "Fair Weather Cumulus"},
    {VolumetricCloudsPreset::Altocumulus, "Altocumulus (Mackerel)"},
    {VolumetricCloudsPreset::StratusOvercast, "Stratus Overcast"},
    {VolumetricCloudsPreset::Thunderhead, "Thunderhead"},
    {VolumetricCloudsPreset::CirrusVeil, "Cirrus Veil"},
    {VolumetricCloudsPreset::BrokenCeiling, "Broken Ceiling"},
    {VolumetricCloudsPreset::CumulusField, "Cumulus Field"},
};

namespace
{
// A light that is off is not among the world's lights: the first text covers it. Only an imported model turns a
// light's Casts Light off.
constexpr std::string_view kNoSunNotice = "The world has no Directional Light that is on, so the clouds cast no "
                                          "shadows. Add a Directional Light or turn one on.";
constexpr std::string_view kSunCastsNoLightNotice = "The main Directional Light casts no light because its imported "
                                                    "model turns its light off, so the clouds cast no shadows.";
constexpr std::string_view kSunCastsNoShadowsNotice =
    "The main Directional Light casts no shadows, so the clouds cast none. Turn on Casts Shadows on it.";
constexpr const char* kCloudShadowsOffReason = "Turn on Cast Shadows to use this";

// Shows `text` in `notice`, hidden while the text is empty; `shown` is the text that the notice holds.
void ShowCloudShadowNotice(EditorUI::InspectorNotice& notice, std::string_view text, std::string& shown)
{
    if (text == shown)
        return;
    shown.assign(text);
    notice.SetText(shown);
    if (text.empty())
        notice.AddClass("hidden");
    else
        notice.RemoveClass("hidden");
}

// The lights of `world` as the renderer ordered them for its last frame; none without a renderer.
std::span<const Engine::Renderer::ExtractedLight> RenderedLightsOf(const ECS::World* world)
{
    auto* services = EngineCore::GetInstance().GetRenderServices();
    if (!services || !world)
        return {};
    return services->GetWorldLights(world->GetWorldId());
}
} // namespace

std::string_view DescribeCloudShadowSun(std::span<const Engine::Renderer::ExtractedLight> sortedLights)
{
    const Engine::Renderer::ExtractedLight* sun = Engine::Renderer::SelectPrimaryDirectional(sortedLights);
    if (!sun)
        return kNoSunNotice;
    if (sun->castsLight == 0u)
        return kSunCastsNoLightNotice;
    if (sun->castsShadows == 0u)
        return kSunCastsNoShadowsNotice;
    return {};
}

void AddCloudShadowRows(const InspectorContext& ctx, CloudShadowLights lights)
{
    using namespace InspectorDrag;
    using Clouds = Components::VolumetricClouds;
    const auto* clouds = ctx.World ? ctx.World->GetComponent<Clouds>(ctx.Entity) : nullptr;
    if (!ctx.Parent || !clouds)
        return;
    ECS::World* w = ctx.World;
    ECS::EntityHandle e = ctx.Entity;
    Editor::EditorChangeNotifications* n = ctx.ChangeNotifications;
    Editor::UndoRedoService* undo = ctx.Undo;

    // The rows under the toggle are built for its value, so a change of it rebuilds them.
    AddToggleRow(ctx.Parent, "Cast Shadows", clouds->CastShadows,
        [w, e, n, undo](bool v) {
            CommitComponentWithUndo<Clouds>(w, e, n, undo, "Change Clouds Cast Shadows",
                [v](Clouds& u) { u.CastShadows = v; });
            if (n)
                n->NotifyComponentChange<Clouds>(w, e, Editor::EditorChangeNotifications::ChangeKind::InspectorRebuild);
        },
        "The clouds shade the world from the main directional light, where that light casts shadows");

    if (lights)
    {
        EditorUI::InspectorNotice* notice =
            InspectorUI::AddNotice(ctx.Parent, std::string{}, EditorUI::InspectorNotice::Kind::Warning);
        if (notice)
        {
            notice->SetId("cloud-shadow-sun-notice");
            notice->AddClass("hidden");
            auto show = [notice, lights = std::move(lights), getWorld = ctx.GetWorld, w, e,
                         shown = std::string{}]() mutable {
                ECS::World* world = getWorld ? getWorld() : w;
                const auto* current = world && world->IsValid(e) ? world->GetComponent<Clouds>(e) : nullptr;
                const bool asked = current && current->CastShadows;
                ShowCloudShadowNotice(*notice, asked ? DescribeCloudShadowSun(lights()) : std::string_view{}, shown);
            };
            show();
            if (ctx.SimulationRefreshCallbacks)
                ctx.SimulationRefreshCallbacks->push_back(std::move(show));
        }
    }

    FloatField* shadowStrength = AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Shadow Strength",
        clouds->ShadowStrength, w, e, n, undo, "Change Clouds Shadow Strength",
        [](Clouds& u, float v) { u.ShadowStrength = Math::Clamp01(v); },
        1.0f, "How much of the sunlight that the clouds hold back the world loses", {}, 0.0f, 1.0f);

    FloatField* shadowDistance = AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Shadow Distance (m)",
        clouds->ShadowDistance, w, e, n, undo, "Change Clouds Shadow Distance",
        [](Clouds& u, float v) { u.ShadowDistance = std::max(1.0f, v); },
        4000.0f, "How far from the viewer the clouds' shadows reach; a shorter distance gives finer shadows", {},
        100.0f, 20000.0f);
    // The two rows do nothing while the clouds cast no shadow.
    if (!clouds->CastShadows)
    {
        InspectorUI::DisableRowOfControl(shadowStrength, kCloudShadowsOffReason);
        InspectorUI::DisableRowOfControl(shadowDistance, kCloudShadowsOffReason);
    }
}

void RegisterVolumetricCloudsInspector()
{
    using namespace InspectorDrag;
    using Clouds = Components::VolumetricClouds;

    InspectorFn fn = [](const InspectorContext& ctx)
    {
        if (!ctx.Parent || !ctx.World || !ctx.Entity.IsValid())
            return;

        auto* clouds = ctx.World->GetComponent<Clouds>(ctx.Entity);
        if (!clouds)
        {
            InspectorUI::AddLine(ctx.Parent, "(VolumetricClouds missing)");
            return;
        }

        ECS::World* w = ctx.World;
        ECS::EntityHandle e = ctx.Entity;
        Editor::EditorChangeNotifications* n = ctx.ChangeNotifications;
        Editor::UndoRedoService* undo = ctx.Undo;

        auto* presetField = InspectorUI::AddEnumRow(ctx.Parent, "Preset", kCloudPresets, clouds->Preset,
            "Start from a named sky, then tune.");
        if (presetField)
        {
            presetField->SetOnValueChanged([w, e, n, undo](VolumetricCloudsPreset preset) {
                CommitComponentWithUndo<Clouds>(w, e, n, undo, "Change Clouds Preset",
                    [preset](Clouds& u) {
                        if (preset == VolumetricCloudsPreset::Custom)
                        {
                            u.Preset = VolumetricCloudsPreset::Custom;
                            return;
                        }
                        Components::ApplyVolumetricCloudsPreset(u, preset);
                    });
            });
        }

        // Volume (viewer-centered disc)
        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Radius (m)", clouds->Radius, w, e, n,
            undo, "Change Clouds Radius",
            [](Clouds& u, float v) { u.Radius = std::max(1.0f, v); },
            9000.0f, "How far the cloud disc extends around the viewer", {}, 100.0f, 50000.0f);

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Altitude (m)", clouds->Altitude, w, e, n,
            undo, "Change Clouds Altitude",
            [](Clouds& u, float v) { u.Altitude = v; },
            900.0f, "World height of the underside of the layer", {}, -1000.0f, 20000.0f);

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Thickness (m)", clouds->Thickness, w, e, n,
            undo, "Change Clouds Thickness",
            [](Clouds& u, float v) { u.Thickness = std::max(1.0f, v); },
            1400.0f, "Vertical depth of the layer", {}, 1.0f, 20000.0f);

        // March
        AddComponentIntRowWithDrag<Clouds>(ctx.Parent, "Light Steps", clouds->NumStepsLight, w, e, n,
            undo, "Change Clouds Light Steps",
            [](Clouds& u, int v) { u.NumStepsLight = std::clamp(v, 1, 64); },
            8, "Samples along the sun ray per march step");

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Step Size (m)", clouds->StepSize, w, e, n,
            undo, "Change Clouds Step Size",
            [](Clouds& u, float v) { u.StepSize = std::clamp(v, 0.5f, 1000.0f); },
            11.0f, "World-space march step length", {}, 0.5f, 200.0f);

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Ray Offset Strength", clouds->RayOffsetStrength, w, e, n,
            undo, "Change Clouds Ray Offset",
            [](Clouds& u, float v) { u.RayOffsetStrength = std::max(0.0f, v); },
            10.0f, "Jitter on the march start; hidden by the temporal blend", {}, 0.0f, 50.0f);

        // Base shape
        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Cloud Scale", clouds->CloudScale, w, e, n,
            undo, "Change Cloud Scale",
            [](Clouds& u, float v) { u.CloudScale = std::max(0.01f, v); },
            0.18f, "Cloud size: lower = larger, fewer cloud forms", {}, 0.01f, 5.0f);

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Density Multiplier", clouds->DensityMultiplier, w, e, n,
            undo, "Change Clouds Density Multiplier",
            [](Clouds& u, float v) { u.DensityMultiplier = std::max(0.0f, v); },
            1.0f, "Overall density scale; 0 disables the effect", {}, 0.0f, 10.0f);

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Density Offset", clouds->DensityOffset, w, e, n,
            undo, "Change Clouds Density Offset",
            [](Clouds& u, float v) { u.DensityOffset = v; },
            -5.2f, "Coverage: more negative = fewer, more separated clouds", {}, -10.0f, 10.0f);

        const char* axisNames[3] = {"X", "Y", "Z"};
        for (int i = 0; i < 3; ++i)
        {
            AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, std::string("Shape Offset ") + axisNames[i],
                clouds->ShapeOffset[i], w, e, n,
                undo, "Change Clouds Shape Offset",
                [i](Clouds& u, float v) { u.ShapeOffset[i] = v; },
                0.0f, "Manual scroll offset of the shape noise");
        }

        const char* channelNames[4] = {"R", "G", "B", "A"};
        for (int i = 0; i < 4; ++i)
        {
            AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, std::string("Shape Weight ") + channelNames[i],
                clouds->ShapeNoiseWeights[i], w, e, n,
                undo, std::string("Change Clouds Shape Weight ") + channelNames[i],
                [i](Clouds& u, float v) { u.ShapeNoiseWeights[i] = std::max(0.0f, v); },
                i == 0 ? 1.0f : 0.0f, "Blend weight of this shape noise octave channel", {}, 0.0f, 4.0f);
        }

        // Detail
        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Detail Noise Scale", clouds->DetailNoiseScale, w, e, n,
            undo, "Change Clouds Detail Scale",
            [](Clouds& u, float v) { u.DetailNoiseScale = std::max(0.01f, v); },
            10.0f, "Detail noise tiling relative to the shape noise", {}, 0.01f, 100.0f);

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Detail Noise Weight", clouds->DetailNoiseWeight, w, e, n,
            undo, "Change Clouds Detail Weight",
            [](Clouds& u, float v) { u.DetailNoiseWeight = std::max(0.0f, v); },
            0.1f, "Strength of edge erosion by the detail noise", {}, 0.0f, 5.0f);

        for (int i = 0; i < 3; ++i)
        {
            AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, std::string("Detail Weight ") + channelNames[i],
                clouds->DetailNoiseWeights[i], w, e, n,
                undo, std::string("Change Clouds Detail Weight ") + channelNames[i],
                [i](Clouds& u, float v) { u.DetailNoiseWeights[i] = std::max(0.0f, v); },
                i == 0 ? 1.0f : 0.5f, "Blend weight of this detail noise channel", {}, 0.0f, 4.0f);
        }

        for (int i = 0; i < 3; ++i)
        {
            AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, std::string("Detail Offset ") + axisNames[i],
                clouds->DetailOffset[i], w, e, n,
                undo, "Change Clouds Detail Offset",
                [i](Clouds& u, float v) { u.DetailOffset[i] = v; },
                0.0f, "Manual scroll offset of the detail noise");
        }

        // Lighting
        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "View Absorption", clouds->LightAbsorptionThroughCloud, w, e, n,
            undo, "Change Clouds View Absorption",
            [](Clouds& u, float v) { u.LightAbsorptionThroughCloud = std::max(0.0f, v); },
            1.0f, "Extinction along the view ray (Beer's law)", {}, 0.0f, 5.0f);

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Sun Absorption", clouds->LightAbsorptionTowardSun, w, e, n,
            undo, "Change Clouds Sun Absorption",
            [](Clouds& u, float v) { u.LightAbsorptionTowardSun = std::max(0.0f, v); },
            1.0f, "Extinction along the light march toward the sun", {}, 0.0f, 5.0f);

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Darkness Threshold", clouds->DarknessThreshold, w, e, n,
            undo, "Change Clouds Darkness Threshold",
            [](Clouds& u, float v) { u.DarknessThreshold = Math::Clamp01(v); },
            0.2f, "Floor on shadowed cloud brightness; Multiple Scattering replaces it", {}, 0.0f, 1.0f);

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Forward Scattering", clouds->ForwardScattering, w, e, n,
            undo, "Change Clouds Forward Scattering",
            [](Clouds& u, float v) { u.ForwardScattering = Math::Clamp01(v); },
            0.83f, "Henyey-Greenstein forward lobe (silver lining toward the sun)", {}, 0.0f, 1.0f);

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Back Scattering", clouds->BackScattering, w, e, n,
            undo, "Change Clouds Back Scattering",
            [](Clouds& u, float v) { u.BackScattering = Math::Clamp01(v); },
            0.3f, "Henyey-Greenstein backward lobe", {}, 0.0f, 1.0f);

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Base Brightness", clouds->BaseBrightness, w, e, n,
            undo, "Change Clouds Base Brightness",
            [](Clouds& u, float v) { u.BaseBrightness = Math::Clamp01(v); },
            0.4f, "Brightness of the sunlit side; 0.3 is about white paper in the same sun", {}, 0.0f, 1.0f);

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Phase Factor", clouds->PhaseFactor, w, e, n,
            undo, "Change Clouds Phase Factor",
            [](Clouds& u, float v) { u.PhaseFactor = Math::Clamp01(v); },
            0.15f, "How strongly the phase function modulates brightness", {}, 0.0f, 1.0f);

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Multiple Scattering", clouds->MultipleScattering, w, e, n,
            undo, "Change Clouds Multiple Scattering",
            [](Clouds& u, float v) { u.MultipleScattering = Math::Clamp01(v); },
            1.0f, "Sunlight that scatters more than once: keeps thick clouds bright and soft", {}, 0.0f, 1.0f);

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Sky Lighting", clouds->SkyLighting, w, e, n,
            undo, "Change Clouds Sky Lighting",
            [](Clouds& u, float v) { u.SkyLighting = std::max(0.0f, v); },
            1.0f, "Light of the sky and the ground on the clouds; 0 = the sun alone", {}, 0.0f, 4.0f);

        // Shadows on the world
        const bool rendered = EngineCore::GetInstance().GetRenderServices() != nullptr;
        AddCloudShadowRows(ctx, rendered ? CloudShadowLights{[getWorld = ctx.GetWorld, w] {
                                    return RenderedLightsOf(getWorld ? getWorld() : w);
                                }}
                                         : CloudShadowLights{});

        // Animation
        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Time Scale", clouds->TimeScale, w, e, n,
            undo, "Change Clouds Time Scale",
            [](Clouds& u, float v) { u.TimeScale = v; },
            1.0f, "Global animation speed (0 freezes the clouds)");

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Base Speed", clouds->BaseSpeed, w, e, n,
            undo, "Change Clouds Base Speed",
            [](Clouds& u, float v) { u.BaseSpeed = v; },
            1.0f, "Shape noise scroll speed");

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "Detail Speed", clouds->DetailSpeed, w, e, n,
            undo, "Change Clouds Detail Speed",
            [](Clouds& u, float v) { u.DetailSpeed = v; },
            2.0f, "Detail noise scroll speed");

        AddComponentFloatRowWithDrag<Clouds>(ctx.Parent, "History Weight", clouds->HistoryWeight, w, e, n,
            undo, "Change Clouds History Weight",
            [](Clouds& u, float v) { u.HistoryWeight = std::clamp(v, 0.0f, 0.98f); },
            0.85f, "Temporal accumulation strength (0 = no history reuse)", {}, 0.0f, 0.98f);
    };

    InspectorRegistry::Get().RegisterComponentInspector<Clouds>(std::move(fn));
}

} // namespace GameEngine
