#pragma once

#include "Mathematics/Angle.h"
#include "Mathematics/Vector3.h"

#include <optional>
#include <span>

namespace GameEngine::Mathematics
{
struct WorldPosition;
}

namespace GameEngine::Rendering
{
struct ViewDesc;
}

namespace GameEngine::Engine::Renderer
{
class RenderServices;
struct ExtractedLight;

// The light Auto exposure's lights meter (Components::ExposureMeter::Lights) reads, as an incident
// light meter does: each light on its own most directly lit ground the camera sees (IncidentGround).
// Never the pixels.
struct IncidentLight
{
    // The lux the shaded directional lights (SelectShadedDirectionals) deliver to that ground: each
    // light's lux times the sine of its height over the horizon the camera sees, 0 when under it.
    float DirectLux = 0.0f;
    // The image-based light on an up-facing surface, in lux, as ibl.glsl lights the scene with it:
    // the sky's, or a reflection probe's while one replaces the sky, times its IblIntensity.
    float SkyLux = 0.0f;
    // True when a shaded directional light that delivers light, or a lit environment, can light the
    // ground: a reading of no light is then a dark night, not a scene without daylight.
    bool HasSource = false;
};

// The image-based half of the reading, as the renderer holds it now.
struct IncidentEnvironment
{
    // An environment source with content lights the scene: the sky, or a reflection probe that
    // replaces it.
    bool Lit = false;
    // Its newest irradiance reading on an up-facing surface, in lux; absent until the first lands.
    std::optional<float> Lux;
    // The source's IblIntensity, which ibl.glsl multiplies into what it samples.
    float IblIntensity = 1.0f;
};

// Where a camera meters: the up of the ground under it and how far the horizon it sees lies below
// that ground's level. Each light reads at its height plus that dip, on its own most directly lit
// ground in view: on the surface the level ground under the camera (RaiseByHorizonDip).
struct IncidentGround
{
    Mathematics::Vector3 Up{0.0f, 1.0f, 0.0f};
    Mathematics::Radians HorizonDip = 0.0f;
};

// Reads the environment term from the IBL feature's active source and the irradiance readback,
// creating the readback on first use. Render thread only (IrradianceReadbackFeature's contract).
IncidentEnvironment ReadIncidentEnvironment(RenderServices& services);

// The ground a camera meters with its exact eye at world `cameraEye` on the active sky's spherical planet
// (ResolveSkyPlanetEye, HorizonDipRadians). On the flat planet and without a sky: world +Y and no dip.
IncidentGround ReadIncidentGround(const RenderServices& services, const Mathematics::WorldPosition& cameraEye);

// The incident light on `ground` from a world's finalized light list (RenderServices::GetWorldLights)
// and the environment. Empty while an environment lights the scene and has no reading yet (the
// readback keeps its last reading between bakes).
std::optional<IncidentLight> MeasureIncidentLight(std::span<const ExtractedLight> sortedLights,
                                                  const IncidentEnvironment& environment,
                                                  const IncidentGround& ground);

// The incident light `view` meters: its world's lights and the environment, on the active sky's planet
// under the view's own camera. Render thread only (ReadIncidentEnvironment).
std::optional<IncidentLight> MeasureViewIncidentLight(RenderServices& services, const Rendering::ViewDesc& view);

// The EV100 an incident meter reads for `light`: log2(E / 2.5), E = DirectLux + SkyLux in lux, unclamped
// (ISO 2720; 100 000 lx reads 15.3). While HasSource is true, E reads at least 0.0001 lx (EV100 -14.6);
// with no source and no light it reads Components::kDefaultManualExposureEv.
float IncidentLightEv100(const IncidentLight& light);

} // namespace GameEngine::Engine::Renderer
