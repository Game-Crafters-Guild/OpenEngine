#include "Engine/Rendering/IncidentLightMeter.h"

#include "Components/Rendering/Light.h"
#include "Components/Rendering/LightPhotometry.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Engine/Rendering/Exposure.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/IrradianceReadbackFeature.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Sky/SkyViewLutAltitude.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace GameEngine::Engine::Renderer
{

namespace
{
// The incident meter's calibration for a flat receiver: EV100 = log2(E x S / C) with S = 100 and
// C = 250 (ISO 2720), so E / 2.5 with E in lux.
constexpr float kIncidentMeterLuxPerEv0 = 2.5f;

// The EV100 a scene with nothing to light it reads: a sunlit exterior.
constexpr float kNoDaylightEv100 = Components::kDefaultManualExposureEv;

// The least light the meter tells apart from none, in lux (a starless overcast night, EV100 -14.6,
// under the Scene View's lowest floor of -14): a darker reading with a source reads this.
constexpr float kDarkestReadingLux = 1.0e-4f;

// The lux one shaded light delivers to `ground`: its delivered lux (SkySunIlluminance::DeliveredLux at
// extraction) times the sine of its height over the horizon the camera sees; 0 under that horizon.
float GroundLux(const ExtractedLight& light, const IncidentGround& ground)
{
    const Mathematics::Vector3 towardLight(-light.directionWS[0], -light.directionWS[1], -light.directionWS[2]);
    const float elevationSine =
        Rendering::RaiseByHorizonDip(Rendering::SkyHorizonDirection(towardLight, ground.Up), ground.HorizonDip)[1];
    const float deliveredLux =
        Components::UnitlessToLightIntensity(DeliveredLuminance(light), Components::LightUnit::Lux);
    return deliveredLux * std::max(0.0f, elevationSine);
}

// Adds the directionals the renderer shades (SelectShadedDirectionals) to `light`: their GroundLux,
// and a source for each one that casts light and delivers some.
void AddDirectionalLight(std::span<const ExtractedLight> sortedLights, const IncidentGround& ground,
                         IncidentLight& light)
{
    std::array<const ExtractedLight*, kMaxDirectionalLights> shaded{};
    const uint32_t count = SelectShadedDirectionals(sortedLights, shaded);
    for (uint32_t i = 0; i < count; ++i)
    {
        if (shaded[i]->castsLight == 0u || !(DeliveredLuminance(*shaded[i]) > 0.0f))
            continue;
        light.DirectLux += GroundLux(*shaded[i], ground);
        light.HasSource = true;
    }
}
} // namespace

IncidentEnvironment ReadIncidentEnvironment(RenderServices& services)
{
    IncidentEnvironment out;
    const auto* ibl = services.GetFeature<ImageBasedLightingFeature>();
    const IEnvironmentSource* source = ibl ? ibl->GetEnvironmentSource() : nullptr;
    if (!source || !source->HasActiveContent())
        return out;
    out.Lit = true;
    out.IblIntensity = source->IblIntensity();
    float lux = 0.0f;
    if (services.EnsureFeature<IrradianceReadbackFeature>().TryGetUpIrradianceLux(lux))
        out.Lux = lux;
    return out;
}

IncidentGround ReadIncidentGround(const RenderServices& services, const Mathematics::WorldPosition& cameraEye)
{
    IncidentGround ground;
    const auto* sky = services.GetFeature<SkyRenderFeature>();
    if (!sky || !sky->HasActiveSettings() || !sky->GetSettings().planet.Spherical)
        return ground;
    const Rendering::SkyPlanet& planet = sky->GetSettings().planet;
    const Rendering::SkyPlanetEye eye = Rendering::ResolveSkyPlanetEye(cameraEye, planet);
    ground.Up = eye.Up;
    ground.HorizonDip = Rendering::HorizonDipRadians(eye.Altitude, planet.Radius);
    return ground;
}

std::optional<IncidentLight> MeasureIncidentLight(std::span<const ExtractedLight> sortedLights,
                                                  const IncidentEnvironment& environment,
                                                  const IncidentGround& ground)
{
    IncidentLight light{};
    AddDirectionalLight(sortedLights, ground, light);
    // The image-based term counts only while an environment lights the scene. Until its first
    // reading lands there is no measurement, so the meter never flashes a value without the sky.
    if (environment.Lit)
    {
        if (!environment.Lux)
            return std::nullopt;
        light.SkyLux = *environment.Lux * std::max(0.0f, environment.IblIntensity);
        light.HasSource = true;
    }
    return light;
}

std::optional<IncidentLight> MeasureViewIncidentLight(RenderServices& services, const Rendering::ViewDesc& view)
{
    const Rendering::CameraData* camera = services.Views().FindCameraData(view.cameraId);
    const Mathematics::WorldPosition cameraEye = camera ? CameraEye(*camera) : Mathematics::WorldPosition{};
    return MeasureIncidentLight(services.GetWorldLights(view.worldId), ReadIncidentEnvironment(services),
                                ReadIncidentGround(services, cameraEye));
}

float IncidentLightEv100(const IncidentLight& light)
{
    const float groundLux = std::max(0.0f, light.DirectLux) + std::max(0.0f, light.SkyLux);
    if (!std::isfinite(groundLux) || (!(groundLux > 0.0f) && !light.HasSource))
        return kNoDaylightEv100;
    return std::log2(std::max(groundLux, kDarkestReadingLux) / kIncidentMeterLuxPerEv0);
}

} // namespace GameEngine::Engine::Renderer
