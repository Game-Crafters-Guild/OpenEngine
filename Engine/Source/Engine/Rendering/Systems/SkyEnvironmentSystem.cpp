#include "ECSModules/Rendering/Systems/SkyEnvironmentSystem.h"

#include "AssetCore/GUID.h"
#include "Components/Hierarchy.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/LightPhotometry.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/Rendering/SkySunDrive.h"
#include "Components/Rendering/SkySunIlluminance.h"
#include "Components/Rendering/SkySunPath.h"
#include "Components/Rendering/Skybox.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainPlanetRelief.h"
#include "Components/Transform.h"
#include "ECS/Components.h"
#include "ECS/ECSTemplates.h"
#include "Engine/Rendering/IEnvironmentSource.h" // complete type for the feature's unique_ptr
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Engine/Rendering/Systems/SkySunDrivenFields.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Logger/Logger.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3F64.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Sky/AtmosphereTransmittance.h"
#include "Rendering/Sky/SkyPlanet.h"
#include "Rendering/Sky/SkySettings.h"
#include "Rendering/Sky/SkySunState.h"
#include "Rendering/Sky/SkySystem.h"
#include "Rendering/Sky/SkyViewLutAltitude.h"
#include "Rendering/Sky/SolarPath.h"
#include "TerrainECS/SurfaceHeightQuery.h"
#include "Types/ColorUtils.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <optional>

namespace GameEngine { namespace Engine::Renderer {
using namespace ::GameEngine::Rendering;

namespace
{
constexpr float kMinSkyTimeOfDayCycleSeconds = 0.25f;
constexpr float kDefaultMoonAngularRadiusRad = 0.026f;
// A sky direction of zero length gives the zenith.
constexpr Mathematics::Vector3 kZenith(0.0f, 1.0f, 0.0f);

// Physically anchor the sky's solar irradiance to the scene's directional sun. A light's
// unitless intensity already equals its illuminance / kReferenceWhiteNits (the 203-nit anchor), so
// the sky's top-of-atmosphere solar irradiance is that same number scaled by
// SkySourceIlluminanceScale (the scattering source term is attenuated by the transmittance LUT
// before it reaches the ground). The sky then TRACKS the sun on the SAME scene-linear scale as
// sun-lit surfaces: brighten the directional light and the dome + baked IBL brighten coherently
// with it. The directional light's illuminance is the GROUND value of an overhead sun; the
// atmosphere's source term wants the top-of-atmosphere irradiance, the ground value over the zenith
// transmittance of the atmosphere the LUTs bake (about 1.15 for the shipped Earth atmosphere), so
// the sky's sun delivers the light's own illuminance through an overhead sky.
float SkyIrradianceScale()
{
    static const float scale = Rendering::SkySourceIlluminanceScale(ScatteringAtmosphere());
    return scale;
}
// Returned when nothing in the scene is a sun: no usable link and no emitting directional light.
constexpr float kNoSceneSunSentinel = -1.0f;
// A colour whose luminance is at or below this carries no hue (a black night key, a sun far below
// the horizon): the hue comes from the other body instead.
constexpr float kMinimumHueLuminance = 1e-12f;

// The illuminance the sky's atmosphere is driven by, on the 203 scale (unitless).
//
// The sky's sun is the SCENE's sun. `SkyEnvironment::SunLight` is an optional two-way-sync link,
// not the source of this number: a scene that never sets it still has a sun, and a sky that reads
// only the link puts the dome, the sun disc and the baked IBL on a different scale from the surfaces
// underneath — six stops apart under a 100000 lx sun, which reads as a black sky.
//
// Reading the scene's sun is safe; WRITING it is not, so the drive path (WriteLinkedSunDirection) still
// touches nothing but an explicitly linked light. An unlinked scene gets a sky that matches its sun,
// never a light rotated out from under its author.
//
// Read only while the illuminance comes from the light: the sky then never writes the light's
// Intensity (a driven light's night lives in its colour), so the value read here is the author's
// noon illuminance at every hour. Under a curve the sky reads the curve at the hour instead
// (SkySunDrive::SkySourceLux).
//
// In order:
//   1. the explicitly linked light, which stays authoritative even when another directional is
//      brighter. Intensity is transform-independent, so a parented sun anchors the sky identically
//      to an unparented one.
//   2. the scene's brightest emitting directional light.
//   3. the sentinel: nothing in the scene is a sun.
// Steps 1 and 2 are SkySunIlluminance::ResolvedSunLight, which the sky inspector reads too. With no
// linked directional light it equals `followedSun` (FollowedSunLight), so the frame scans the lights once.
float ResolveSkySunUnitlessIntensity(ECS::World& world, const Components::SkyEnvironment& comp,
                                     ECS::EntityHandle followedSun)
{
    const ECS::EntityHandle sun =
        Components::SkySunIlluminance::EditableSunLight(world, comp).IsValid() ? comp.SunLight : followedSun;
    const Components::Light* light =
        sun.IsValid() ? world.GetComponent<Components::Light>(sun) : nullptr;
    if (!light)
        return kNoSceneSunSentinel;
    return Components::LightIntensityToUnitless(light->Intensity, light->IntensityUnit);
}

void TickAnimatedTimeOfDay(Components::SkyEnvironment& env, float32 deltaSeconds)
{
    float cycle = std::max(kMinSkyTimeOfDayCycleSeconds, env.TimeOfDayCycleSeconds);
    env.TimeOfDayHours += (24.0f / cycle) * deltaSeconds;
    env.TimeOfDayHours = std::fmod(env.TimeOfDayHours, 24.0f);
    if (env.TimeOfDayHours < 0.0f)
        env.TimeOfDayHours += 24.0f;

    if (env.AutoMoonArc && env.AutoSunMoon)
    {
        const float cycleHours = std::max(0.001f, env.MoonCycleDays) * 24.0f;
        env.MoonArcPosition += deltaSeconds / cycleHours;
        env.MoonArcPosition = std::fmod(env.MoonArcPosition, 1.0f);
        if (env.MoonArcPosition < 0.0f)
            env.MoonArcPosition += 1.0f;
    }
}

// The sky's planet of the spherical `terrain` centered at `center`. `relief` is its component, or null.
Rendering::SkyPlanet SkyPlanetOfTerrain(const Components::Terrain& terrain, const Mathematics::WorldPosition& center,
                                        const Components::TerrainPlanetRelief* relief)
{
    Rendering::SkyPlanet planet{};
    planet.Center = center;
    planet.Radius = terrain.PlanetRadius;
    planet.AtmosphereHeight = TerrainECS::AtmosphereHeightMeters(terrain, relief);
    planet.Spherical = true;
    return planet;
}

// The planet the sky wraps with no camera: the first spherical terrain's, else the flat planet.
Rendering::SkyPlanet FirstSpherePlanet(ECS::World& world)
{
    Rendering::SkyPlanet planet{};
    world.Query<ECS::Read<Components::Terrain>>().Each(
        [&planet, &world](ECS::EntityHandle entity, const Components::Terrain& terrain)
        {
            if (planet.Spherical || terrain.Domain != Components::TerrainDomain::Spherical)
                return;
            const auto* transform = world.GetComponent<Components::WorldTransform>(entity);
            planet = SkyPlanetOfTerrain(terrain, transform ? transform->GetPosition() : Mathematics::WorldPosition{},
                                        world.GetComponent<Components::TerrainPlanetRelief>(entity));
        });
    return planet;
}

// The planet the sky wraps for `eye`, whose nearest surface (TerrainECS::SurfaceTerrainsAt::Nearest) is `surface`:
// that terrain when it is a planet and the eye is outside its relief shell's inner sphere (PlanetReliefShellOf, with
// the default relief when the planet has none). Any other eye gets the flat planet.
Rendering::SkyPlanet PlanetUnderEye(const TerrainECS::SurfaceHeightTerrain& surface, const Mathematics::WorldPosition& eye)
{
    if (!surface.Terrain || surface.Terrain->Domain != Components::TerrainDomain::Spherical)
        return Rendering::SkyPlanet{};
    const Mathematics::WorldPosition center = surface.Transform->GetPosition();
    const Components::TerrainPlanetRelief relief = surface.Relief ? *surface.Relief : Components::TerrainPlanetRelief{};
    const double deepestGround = TerrainECS::PlanetReliefShellOf(surface.Terrain->PlanetRadius, relief).Inner;
    if (eye.ExactOffsetFrom(center).Length() < deepestGround)
        return Rendering::SkyPlanet{};
    return SkyPlanetOfTerrain(*surface.Terrain, center, surface.Relief);
}

// The main camera's eye (CameraEye) and the terrains of that eye from one walk; with no main camera, both empty.
struct MainEyeTerrains
{
    Mathematics::WorldPosition Eye;
    TerrainECS::SurfaceTerrainsAt Terrains;
};

MainEyeTerrains FindMainEyeTerrains(ECS::World& world, const Rendering::CameraData* mainCamera)
{
    if (!mainCamera)
        return {};
    const Mathematics::WorldPosition eye = CameraEye(*mainCamera);
    return {eye, TerrainECS::FindSurfaceTerrainsAt(world, eye)};
}

// The planet the sky and the views' light meters wrap: the planet whose surface is nearest the main camera's eye
// `eye` (`terrains`, PlanetUnderEye), or with no main camera the first spherical terrain's. One planet serves every view.
Rendering::SkyPlanet FindSkyPlanet(ECS::World& world, const Rendering::CameraData* mainCamera,
                                   const TerrainECS::SurfaceTerrainsAt& terrains, const Mathematics::WorldPosition& eye)
{
    if (!mainCamera)
        return FirstSpherePlanet(world);
    return PlanetUnderEye(terrains.Nearest, eye);
}

// The point the sky reads its up at: the main camera's exact eye (CameraEye), else the top of the planet,
// where the sky-view LUT's eye stands without a camera (SkyRenderNode).
Mathematics::WorldPosition SkyEyePosition(const Rendering::CameraData* camera, const Rendering::SkyPlanet& planet)
{
    if (camera)
        return CameraEye(*camera);
    return Mathematics::WorldPosition{planet.Center.X, planet.Center.Y + planet.Radius, planet.Center.Z};
}

// The hours the sky's keys read. On the flat planet both are the component's hour.
struct SkyKeyHours
{
    // The dome's keys: on a sphere, the sun's hour over the ground under the eye.
    float Dome = 12.0f;
    // The Sun Tint keys: on a sphere, the sun's hour over the horizon the eye sees (RaiseByHorizonDip),
    // so a camera in orbit over ground at dusk keeps the day's sun color; near Dome on the ground.
    float SunTint = 12.0f;
};

// The hours on the sky's planet (FindSkyPlanet); on the flat planet both are the component's hour.
SkyKeyHours ReadSkyKeyHours(const Components::SkyEnvironment& comp, const Rendering::SkyPlanet& planet,
                            const Rendering::SolarFrame& solarFrame, const Mathematics::Vector3& up,
                            Mathematics::Radians horizonDip)
{
    if (!planet.Spherical)
        return SkyKeyHours{comp.TimeOfDayHours, comp.TimeOfDayHours};
    const Mathematics::Vector3 sunDir =
        comp.AutoSunMoon
            ? Rendering::SolarDirectionAtHour(solarFrame, comp.TimeOfDayHours)
            : Mathematics::Vector3(comp.SunDirOverride[0], comp.SunDirOverride[1], comp.SunDirOverride[2]).NormalizeOr(kZenith);
    const Mathematics::Vector3 overGround = Rendering::SkyHorizonDirection(sunDir, up);
    return SkyKeyHours{Rendering::SolarHourFromDirection(solarFrame, overGround),
                       Rendering::SolarHourFromDirection(solarFrame, Rendering::RaiseByHorizonDip(overGround, horizonDip))};
}

// Meters: the height over the planet's surface of `surface`, the surface terrain under `point`
// (TerrainECS::FindSurfaceHeightTerrain); 0 where no terrain answers there.
float GroundAltitudeOnSurface(const TerrainECS::SurfaceHeightTerrain& surface, const Mathematics::WorldPosition& point,
                              const Rendering::SkyPlanet& planet)
{
    const TerrainECS::SurfaceHeightQuery query = TerrainECS::SurfaceHeightQueryOf(surface);
    if (!query.IsValid() && !query.IsSpherical())
        return 0.0f;
    TerrainECS::SurfaceHeightSample sample;
    if (!query.SampleHeight(point, TerrainECS::SurfaceHeightPolicy::AcceptCoarse, sample))
        return 0.0f;
    if (query.IsSpherical())
        return static_cast<float>(query.Sphere().ReferenceRadius + sample.Height - planet.Radius);
    return static_cast<float>(static_cast<double>(sample.Height) - planet.Center.Y - planet.Radius);
}

// Meters: the height over the sky's `planet` of the ground under the main camera's eye `eye`: the covering terrain's
// height, or 0 when no terrain covers the eye or the covering terrain is a planet that the sky does not wrap (the
// eye beside a planar terrain, or under the planet's relief shell).
float MainCameraGroundAltitude(const TerrainECS::SurfaceTerrainsAt& terrains, const Mathematics::WorldPosition& eye,
                               const Rendering::SkyPlanet& planet)
{
    const TerrainECS::SurfaceHeightTerrain& covering = terrains.Covering;
    if (covering.Terrain && covering.Terrain->Domain == Components::TerrainDomain::Spherical && !planet.Spherical)
        return 0.0f;
    return GroundAltitudeOnSurface(covering, eye, planet);
}

// Meters: the height over the planet's surface of the terrain under the eye of `camera` (CameraEye).
float GroundAltitudeUnderCamera(ECS::World& world, const Rendering::CameraData& camera, const Rendering::SkyPlanet& planet)
{
    const Mathematics::WorldPosition eye = CameraEye(camera);
    return GroundAltitudeOnSurface(TerrainECS::FindSurfaceHeightTerrain(world, eye), eye, planet);
}

// Hands each view of `world` the ground under its camera, for the sky light rule of a spherical planet
// (ImageBasedLightingFeature::DecideSkyLightViewShare). The main camera's ground is the one the bake already queried.
// The caller runs it after it sets the sky's settings: the sky light world reads them.
void PublishSkyLightViewGrounds(ECS::World& world, RenderServices& rs, const Rendering::SkyPlanet& planet,
                                const Rendering::CameraData* mainCamera, float mainCameraGround)
{
    // While the block holds no sphere's sky light (before its table lands, or with no sun) no view gets a ground.
    auto* ibl = rs.GetFeature<ImageBasedLightingFeature>();
    if (!ibl || ibl->GetSkyLightWorld() != Rendering::SkyLightWorld::Sphere)
        return;
    ViewRegistry& views = rs.Views();
    const uint64 worldId = world.GetWorldId();
    for (const Rendering::ViewDesc& view : views.GetViews())
    {
        if (worldId != 0 && view.worldId != 0 && view.worldId != worldId)
            continue;
        const Rendering::CameraData* camera = views.FindCameraData(view.cameraId);
        if (!camera)
            continue;
        if (camera == mainCamera)
        {
            ibl->SetSkyLightViewGround(view.id, mainCameraGround);
            continue;
        }
        ibl->SetSkyLightViewGround(view.id, GroundAltitudeUnderCamera(world, *camera, planet));
    }
}

// A directional light's `directionWS` (the way it SHINES) = +Z column = +col2.
// The sun sits the opposite way, so the sky's toward-sun direction =
// -directionWS = -col2 of the WORLD matrix.
void ReadLightSunDir(const Components::WorldTransform& xf, Mathematics::Vector3& out)
{
    out = (Mathematics::Vector3(xf.Basis[2]) * -1.0f).NormalizeOr(kZenith);
}

// `color` at unit luminance. Empty when it is too dark to carry a hue.
std::optional<ColorLinear> HueOf(const ColorLinear& color)
{
    const float luminance = ColorUtils::LinearRec709Luminance(color);
    if (!(luminance > kMinimumHueLuminance))
        return std::nullopt;
    return ColorLinear(color.r / luminance, color.g / luminance, color.b / luminance);
}

// The hue a curve-driven light takes: the hue of the energy blend of the two bodies,
// (1 - w) x curveLux x sunHue + w x moonLux x moonHue, which is the sun's hue exactly by day. Where
// the blend is dark it is the hue of the body the blend favours, then the other body's, then white.
ColorLinear CurveDrivenHue(const std::optional<ColorLinear>& sunHue, const std::optional<ColorLinear>& moonHue,
                           float moonBlend, float curveLux, float moonLux)
{
    const ColorLinear white(1.0f, 1.0f, 1.0f);
    const ColorLinear favoured = (moonBlend < 0.5f) ? sunHue.value_or(moonHue.value_or(white))
                                                    : moonHue.value_or(sunHue.value_or(white));
    if (moonBlend == 0.0f || !moonHue || !sunHue)
        return favoured;
    const float sunWeight = (1.0f - moonBlend) * curveLux;
    const float moonWeight = moonBlend * moonLux;
    const ColorLinear blend(sunWeight * sunHue->r + moonWeight * moonHue->r,
                            sunWeight * sunHue->g + moonWeight * moonHue->g,
                            sunWeight * sunHue->b + moonWeight * moonHue->b);
    return HueOf(blend).value_or(favoured);
}

}

void SkyEnvironmentSystem::Update(ECS::World& world, float32 deltaTime)
{
    // The light this frame's drive writes and its fields, by the definitions every editor reader
    // shares (SkySunIlluminance::DrivenSunLight, FieldsSkyDrives). Taken before anything below returns
    // early, so a drive that ends is handed back on every path.
    const ECS::EntityHandle renderedSky = Components::SkySunIlluminance::RenderedSky(world);
    const auto* renderedComp =
        renderedSky.IsValid() ? world.GetComponent<Components::SkyEnvironment>(renderedSky) : nullptr;
    const ECS::EntityHandle drivenLight =
        renderedComp ? Components::SkySunIlluminance::LightSkyWouldDrive(world, *renderedComp) : ECS::EntityHandle{};
    const uint8 drivenFields =
        drivenLight.IsValid() ? Components::SkySunIlluminance::FieldsSkyDrives(*renderedComp) : uint8{0};
    const ECS::EntityHandle candidate =
        (renderedComp && Components::SkySunIlluminance::IsDrivableSunLight(world, renderedComp->SunLight))
            ? renderedComp->SunLight
            : ECS::EntityHandle{};
    const uint8 startedFields = TrackDrive(world, candidate, drivenLight, drivenFields);

    // Both null in a run with no render services (a headless Player). The sky then has no camera and
    // no feature to draw with, and it still advances its hour and drives its sun light.
    RenderServices* rs = m_RenderServices;
    SkyRenderFeature* sky = rs ? &rs->EnsureFeature<SkyRenderFeature>() : nullptr;
    // Snapshot last frame's settings so a failed HDRI upload does not leave the sky pass
    // inactive for a frame (that toggles world color load/clear and reads as flicker).
    const Rendering::SkySettings* fallbackSkySettings =
        (sky && sky->HasActiveSettings()) ? &sky->GetSettings() : nullptr;

    Components::Skybox skyboxComp{};
    bool foundSkybox = false;
    int skyboxCount = 0;

    {
        world.Query<ECS::Read<Components::Skybox>>()
            .Each([&skyboxCount, &foundSkybox, &skyboxComp](ECS::EntityHandle /*e*/, const Components::Skybox& box) {
                if (box.HDRIAssetGuid[0] == '\0')
                    return;
                ++skyboxCount;
                if (foundSkybox)
                    return;
                skyboxComp = box;
                foundSkybox = true;
            });
    }

    if (skyboxCount > 1)
    {
        static bool warnedMultipleSkyboxes = false;
        if (!warnedMultipleSkyboxes)
        {
            LOG_WARNING("Multiple Skybox components found ({}). Only the first will be used.", skyboxCount);
            warnedMultipleSkyboxes = true;
        }
    }

    if (!foundSkybox)
        m_BoundSkyboxHdriGuid = GUID{};

    if (foundSkybox)
    {
        // An HDRI skybox drives no light, so with no render services it has nothing to do.
        if (!rs)
            return;
        Rendering::SkySettings settings{};
        const Rendering::CameraData* mainCamera = rs->Views().FindMainCameraData(world.GetWorldId());
        const MainEyeTerrains mainEyeTerrains = FindMainEyeTerrains(world, mainCamera);
        settings.planet = FindSkyPlanet(world, mainCamera, mainEyeTerrains.Terrains, mainEyeTerrains.Eye);
        settings.scatteringSunDir[0] = settings.primarySunDir[0];
        settings.scatteringSunDir[1] = settings.primarySunDir[1];
        settings.scatteringSunDir[2] = settings.primarySunDir[2];
        settings.exposureEV = 0.0f;
        settings.hdriIntensity = std::max(0.0f, skyboxComp.HDRIIntensity);
        settings.skyboxRotationRadians = Mathematics::ToRadians(skyboxComp.RotationDegrees);
        settings.iblIntensity = std::max(0.0f, skyboxComp.IblIntensity);
        settings.iblLowerHemisphereDarkness =
            Math::Clamp01(skyboxComp.IblLowerHemisphereDarkness);

        GUID guid(std::string(skyboxComp.GetHDRIAssetGuid()));

        // A switched-to HDRI is not on the GPU until its load (a cook on a miss) lands: until
        // then the sky keeps last frame's settings, whose texture stays resident, and the
        // previous HDRI is evicted only once the new one is bound. A file replaced on disk
        // (a Polyhaven resolution swap) reloads through the asset reload, which evicts it.
        Rendering::TextureHandle envTex{};
        // Render services with no device have no texture service: the HDRI stays not loaded.
        if (!guid.IsNull() && rs->GetDevice())
            envTex = rs->Textures().GetOrUpload(guid);
        const bool switchedHdri = envTex.IsValid() && guid != m_BoundSkyboxHdriGuid;
        const GUID replacedHdri = switchedHdri ? m_BoundSkyboxHdriGuid : GUID{};
        if (switchedHdri)
            m_BoundSkyboxHdriGuid = guid;

        if (!envTex.IsValid() && fallbackSkySettings &&
            fallbackSkySettings->environmentTexture.IsValid())
            envTex = fallbackSkySettings->environmentTexture;

        if (!envTex.IsValid())
        {
            if (fallbackSkySettings)
            {
                sky->SetSettings(*fallbackSkySettings, sky->GetSunState());
            }
            return;
        }

        settings.environmentTexture = envTex;

        sky->SetSettings(settings, Rendering::SkySunState{});
        if (!replacedHdri.IsNull())
            rs->Textures().Evict(replacedHdri);
        return;
    }

    if (sky)
        sky->ClearActiveSettings();

    Components::SkyEnvironment comp{};
    bool foundEnvironment = false;
    int environmentCount = 0;
    // The editor's preview hour stands in for the component's hour in this frame's copy only, and
    // holds an animated clock where it is while it is set.
    const std::optional<float32> previewHour = GetPreviewHour(world.GetWorldId());

    {
        world.Query<ECS::Write<Components::SkyEnvironment>>()
            .Each([&environmentCount, &foundEnvironment, &previewHour, deltaTime, &comp](Components::SkyEnvironment& env) {
                ++environmentCount;
                if (foundEnvironment)
                    return;
                if (env.AnimateTimeOfDay && !previewHour)
                    TickAnimatedTimeOfDay(env, deltaTime);
                comp = env;
                foundEnvironment = true;
            });
    }
    if (previewHour)
        comp.TimeOfDayHours = *previewHour;

    if (environmentCount > 1)
    {
        static bool warnedMultiple = false;
        if (!warnedMultiple)
        {
            LOG_WARNING("Multiple SkyEnvironment components found ({}). Only the first will be used.", environmentCount);
            warnedMultiple = true;
        }
    }

    if (!foundEnvironment)
    {
        if (sky && sky->HasActiveSettings())
            sky->ClearActiveSettings();
        return;
    }

    const Rendering::SolarFrame solarFrame =
        Rendering::MakeSolarFrame(Components::SkySunPath::PathAngles(comp));

    // When the sky follows (not drives) a directional light, adopt the light's world direction as the sun
    // before building the settings (sets the local comp.AutoSunMoon / SunDirOverride / TimeOfDayHours).
    const ECS::EntityHandle followedSun = Components::SkySunIlluminance::FollowedSunLight(world, comp);
    SyncSunLight(world, comp, followedSun, solarFrame);

    Rendering::SkySettings settings{};
    settings.sunFollowsLight = followedSun.IsValid();
    // The sky reads its planet, up, horizon and time of day at the world's main camera, or with no main camera (as with
    // no render services) at the top of its planet (FindSkyPlanet, SkyEyePosition). The Scene view writes the camera
    // before this system runs; the Game view and the Player write it after, so this reads their previous frame's position.
    const Rendering::CameraData* mainCamera = rs ? rs->Views().FindMainCameraData(world.GetWorldId()) : nullptr;
    // The terrains of the main camera's eye, in one walk: the planet reads the nearest, the ground the covering one.
    const MainEyeTerrains mainEyeTerrains = FindMainEyeTerrains(world, mainCamera);
    settings.planet = FindSkyPlanet(world, mainCamera, mainEyeTerrains.Terrains, mainEyeTerrains.Eye);
    settings.scatteringSunDir[0] = settings.primarySunDir[0];
    settings.scatteringSunDir[1] = settings.primarySunDir[1];
    settings.scatteringSunDir[2] = settings.primarySunDir[2];

    const Rendering::SkyPlanetEye skyEye =
        Rendering::ResolveSkyPlanetEye(SkyEyePosition(mainCamera, settings.planet), settings.planet);
    const Mathematics::Vector3 skyUp = skyEye.Up;
    const float planetRadius = settings.planet.Radius;
    const float cameraAltitude = mainCamera ? skyEye.Altitude : 0.0f;
    const SkyKeyHours keyHours = ReadSkyKeyHours(comp, settings.planet, solarFrame, skyUp,
                                                 Rendering::HorizonDipRadians(cameraAltitude, planetRadius));
    const float tod = keyHours.Dome;
    // The auto sun is placed by the component's hour; a sun the hour does not place shows the hour its
    // keys read. dayKeyHours always carries the hour the dome's day keys read.
    settings.timeOfDayHours = comp.AutoSunMoon ? comp.TimeOfDayHours : tod;
    settings.dayKeyHours = tod;
    // A flat trim of the sky against the objects and the ambient light. The atmosphere model and the camera's auto
    // exposure own the day and night arc, because the sky is anchored to the directional sun.
    settings.exposureEV = std::clamp(comp.SkyExposureTrim,
                                     -Components::kSkyExposureTrimLimitEv,
                                     Components::kSkyExposureTrimLimitEv);

    settings.groundAlbedo =
        Components::SampleSkyColorKeyframeCurve(tod, comp.DayKeyTimesHours, comp.GroundAlbedoKeys);
    settings.groundNightColor =
        Components::SampleSkyColorKeyframeCurve(tod, comp.DayKeyTimesHours, comp.GroundNightColorKeys);
    settings.groundBrightness = std::max(
        0.0f,
        Components::EvaluateSkyScalarDayCurve(
            comp.GroundBrightnessKeys, comp.GroundBrightnessShapeMode, comp.GroundBrightnessBezier, tod));
    settings.belowHorizonBlendSharpness = std::max(
        0.001f,
        Components::EvaluateSkyScalarDayCurve(
            comp.BelowHorizonBlendSharpnessKeys,
            comp.BelowHorizonBlendSharpnessShapeMode,
            comp.BelowHorizonBlendSharpnessBezier,
            tod));
    settings.belowHorizonDarkness = Math::Clamp01(Components::EvaluateSkyScalarDayCurve(
            comp.BelowHorizonDarknessKeys,
            comp.BelowHorizonDarknessShapeMode,
            comp.BelowHorizonDarknessBezier,
            tod));
    settings.belowHorizonMode = static_cast<uint32_t>(comp.BelowHorizonMode);
    settings.groundHazeStrength = comp.GroundHazeStrength;
    settings.belowHorizonDarkColor =
        Components::SampleSkyColorKeyframeCurve(tod, comp.DayKeyTimesHours, comp.BelowHorizonDarkColorKeys);
    settings.groundHorizonColor =
        Components::SampleSkyColorKeyframeCurve(tod, comp.DayKeyTimesHours, comp.GroundHorizonColorKeys);
    settings.groundHorizonNightColor =
        Components::SampleSkyColorKeyframeCurve(tod, comp.DayKeyTimesHours, comp.GroundHorizonNightColorKeys);
    settings.nightSkyHorizonColor =
        Components::SampleSkyColorKeyframeCurve(tod, comp.DayKeyTimesHours, comp.NightSkyHorizonColorKeys);
    settings.groundHorizonCosWidth = std::clamp(
        Components::EvaluateSkyScalarDayCurve(
            comp.GroundHorizonCosWidthKeys,
            comp.GroundHorizonCosWidthShapeMode,
            comp.GroundHorizonCosWidthBezier,
            tod),
        0.001f,
        0.2f);
    settings.groundHorizonNightCosWidth = std::clamp(
        Components::EvaluateSkyScalarDayCurve(
            comp.GroundHorizonNightCosWidthKeys,
            comp.GroundHorizonNightCosWidthShapeMode,
            comp.GroundHorizonNightCosWidthBezier,
            tod),
        0.001f,
        0.2f);
    settings.starLimitingMagnitude = std::clamp(comp.StarLimitingMagnitude, 0.0f, 8.0f);
    settings.starGlow = std::clamp(comp.StarGlow, 0.0f, 4.0f);
    settings.starHighlightCompression = std::clamp(comp.StarHighlightCompression, 0.1f, 1.0f);
    settings.starTwinkleAmount = Math::Clamp01(comp.StarTwinkleAmount);
    settings.starTwinkleRate = std::clamp(comp.StarTwinkleRate, 0.0f, Components::kStarTwinkleRateMax);
    settings.starObserver = static_cast<uint32_t>(comp.StarObserver);
    settings.starCoreScale = std::clamp(comp.StarCoreScale, 0.5f, 3.0f);
    settings.starSpikes = Math::Clamp01(comp.StarSpikes);
    settings.starSpikeLength = std::clamp(comp.StarSpikeLength, 0.5f, 4.0f);
    settings.starShape = static_cast<uint32_t>(comp.StarShape);
    settings.showSunDisk = comp.ShowSun;
    settings.showMoonDisk = comp.ShowMoon;
    // This one multiplies the radius the sun disc is DRAWN at, which sun_disc.glsl divides the
    // sun's irradiance by. std::clamp passes a NaN straight through, and a NaN radius there
    // reaches SceneColor as a NaN the whole frame carries — so a non-finite authored size falls
    // back to the physical sun rather than propagating.
    settings.sunSize = std::isfinite(comp.SunSize)
                           ? std::clamp(comp.SunSize, Components::kSunSizeMin, Components::kSunSizeMax)
                           : 1.0f;
    settings.sunSize2D = std::clamp(comp.SunSize2D, 0.1f, 6.0f);
    settings.moonSize2D = std::clamp(comp.MoonSize2D, 0.1f, 6.0f);
    settings.skyPan2D = std::clamp(comp.SkyPan2D, -1.0f, 1.0f);
    settings.moonExposureEV = std::clamp(comp.MoonExposureEV, -8.0f, 8.0f);
    settings.fallingStarsEnabled = comp.FallingStarsEnabled;
    settings.fallingStarIntervalSeconds = std::clamp(comp.FallingStarIntervalSeconds,
                                                     Components::kFallingStarIntervalMinSeconds,
                                                     Components::kFallingStarIntervalMaxSeconds);
    Rendering::SkySystemConfig config{};
    Rendering::SkySystemState state{};
    Rendering::SkySunState sunState{};
    // The ground under the world's main camera, which the lighting bakes near. It is read at the main
    // camera's eye in double (CameraEye), the point the sky reads its up at (SkyEyePosition).
    settings.groundWorldId = world.GetWorldId();
    settings.groundAltitudeUnderCamera =
        mainCamera ? MainCameraGroundAltitude(mainEyeTerrains.Terrains, mainEyeTerrains.Eye, settings.planet) : 0.0f;

    // Physically anchor the sky's solar irradiance to the scene's directional sun. Set BEFORE the
    // sun/moon blend, which reads primarySunIntensity as its daytime input
    // (ApplySimpleLightingToSkySettings). The manual-override branch keeps this value, so an
    // override sky also renders on the 203 scale.
    //
    // When the sky's sun has no intensity — an explicitly linked light authored at zero, or no
    // emitting directional in the scene at all — there is nothing to anchor to, so the dome keeps
    // the SkySettings default, which sits far below any physically authored sun. Say what is wrong
    // and how to fix it rather than quietly rendering a dark sky. Only the physical sky reads this
    // number, so a stylized gradient sky with no sun in the scene is a valid setup and says nothing.
    // Cleared once a sun exists, so a scene that breaks again is reported again.
    //
    // While the curve writes the light's Intensity the sky's own sun follows the curve at this hour
    // (SkySunDrive::SkySourceLux), never the light: the light then holds the dusk the sky wrote, and
    // reading it back would feed the dusk into the dome a second time. The noon reference is kept for
    // the hand-back when the drive ends.
    const bool curveDrives = (drivenFields & Components::SkySunIlluminance::kDrivesIntensity) != 0;
    const float sunUnitless =
        curveDrives ? Components::LightIntensityToUnitless(
                          Components::SkySunDrive::SkySourceLux(comp, comp.TimeOfDayHours), Components::LightUnit::Lux)
                    : ResolveSkySunUnitlessIntensity(world, comp, followedSun);
    if (curveDrives)
        m_DrivenNoonReferenceLux = Components::SkySunDrive::NoonReferenceLux(comp);
    if (sunUnitless > 0.0f)
    {
        settings.primarySunIntensity = sunUnitless * SkyIrradianceScale();
        m_WarnedNoSceneSun = false;
    }
    else if (comp.Mode == Components::SkyMode::Physical && !m_WarnedNoSceneSun)
    {
        m_WarnedNoSceneSun = true;
        LOG_WARNING(
            "SkyEnvironment: the sky's sun — the light linked in Sun Light if there is one, "
            "otherwise the scene's brightest directional — has no intensity, so the physical sky "
            "has nothing to take its brightness from and renders far darker than the surfaces it "
            "lights. Add or enable a directional light, give the linked one an intensity, or set "
            "the sky's Mode to Gradient to author its brightness directly.");
    }

    // The one stylistic lever on the sun's colour, sampled before anything consumes the source.
    // White at every key by default, so the shipped look is the physical one and this is the
    // identity until someone authors it.
    //
    // It scales the SUN only. The moon's light keeps config.moonColor. So an evening key colours the
    // evening and lets go of the night, which is what "sun tint" should mean.
    const ColorLinear sunTint =
        Components::SampleSkyColorKeyframeCurve(keyHours.SunTint, comp.DayKeyTimesHours, comp.SunTintKeys);

    if (comp.AutoSunMoon)
    {
        settings.moonArcPosition = Math::Clamp01(comp.MoonArcPosition);
        settings.moonAngularRadius =
            kDefaultMoonAngularRadiusRad * std::clamp(comp.MoonSize, 0.1f, 6.0f);
        Rendering::ComputeSimpleSunMoon(settings, config, solarFrame, state);
        sunState = Rendering::ComputeSkySunState(solarFrame, Rendering::SkyHorizonDirection(state.sunDirWS, skyUp),
                                                 Rendering::SkyHorizonDirection(state.moonDirWS, skyUp),
                                                 settings.moonArcPosition, cameraAltitude, planetRadius);
        // The moon's own source on the day's scale: its full-moon illuminance (Moonlight) times the
        // phase, lifted to the top of the atmosphere as the sun's is. It lights the sky-view LUT
        // beside the sun and sets the disc, and it follows Moonlight rather than the sun, so the
        // night is left where it is when the sun is dimmed.
        const float moonSourceUnitless =
            comp.ShowMoon
                ? Components::LightIntensityToUnitless(
                      Components::SkySunDrive::SanitisedMoonlightLux(comp.MoonlightIlluminance) *
                          sunState.MoonPhaseFraction,
                      Components::LightUnit::Lux) *
                      SkyIrradianceScale()
                : 0.0f;
        Rendering::ApplySimpleLightingToSkySettings(state, config, sunTint, moonSourceUnitless, settings);
        settings.scatteringSunDir[0] = state.sunDirWS[0];
        settings.scatteringSunDir[1] = state.sunDirWS[1];
        settings.scatteringSunDir[2] = state.sunDirWS[2];

        settings.moonDirWS[0] = state.moonDirWS[0];
        settings.moonDirWS[1] = state.moonDirWS[1];
        settings.moonDirWS[2] = state.moonDirWS[2];
    }
    else
    {
        settings.moonAngularRadius =
            kDefaultMoonAngularRadiusRad * std::clamp(comp.MoonSize, 0.1f, 6.0f);

        const Mathematics::Vector3 dir =
            Mathematics::Vector3(comp.SunDirOverride[0], comp.SunDirOverride[1], comp.SunDirOverride[2])
                .NormalizeOr(kZenith);

        settings.primarySunDir = dir;
        settings.scatteringSunDir = dir;

        state.sunDirWS = dir;

        // No automated moon when the sun direction is manually overridden:
        // place it antipodal to the override and disable the disk so it
        // never appears in unexpected places.
        settings.moonDirWS[0] = -dir[0];
        settings.moonDirWS[1] = -dir[1];
        settings.moonDirWS[2] = -dir[2];
        settings.moonIntensity = 0.0f;
        sunState = Rendering::ComputeSkySunState(solarFrame, Rendering::SkyHorizonDirection(state.sunDirWS, skyUp),
                                                 Rendering::SkyHorizonDirection(settings.moonDirWS, skyUp),
                                                 Math::Clamp01(comp.MoonArcPosition), cameraAltitude, planetRadius);

        // This branch never runs the sun/moon blend, so the source is the sun's alone and the tint
        // is the whole of it.
        settings.primarySunColor = sunTint;
        settings.sunSourceColor = sunTint;
        settings.sunSourceIntensity = settings.primarySunIntensity;
    }

    // What the ground is lit by: each celestial body's source colour minus the extra air mass its
    // own light travels through, the two crossfaded on the same blend the intensity uses. The
    // sky's passes attenuate separately (per march step in the sky-view LUT, along the view ray
    // for the disc), so this is derived here rather than folded into primarySunColor — a warm low
    // sun and a blue-to-warm sky are the same optical depth applied once each.
    //
    // It takes `sunTint`, not the already-mixed primarySunColor: the tint belongs to the light going
    // IN, so it is handed to the extinction as a source and comes out the far side attenuated
    // exactly once, and the moon's share stays untinted on this path exactly as it does on the sky's.
    // Deriving it from primarySunColor instead would carry the moon blend across the handoff a second
    // time. Deliberately NOT evaluated at primarySunDir either: that is the blended direction, which
    // flips to the moon's side of the sky mid-handoff.
    const Rendering::SkyBodyGroundColors bodies =
        Rendering::EvaluateBodyGroundColors(ScatteringAtmosphere(), config, state, sunTint);
    settings.primarySunGroundColor = Rendering::MixPrimaryGroundColor(bodies);

    if (drivenLight.IsValid())
    {
        // Output mode: the sky writes the resolved time-of-day source to the linked light, the
        // fields FieldsSkyDrives names, through the rows that the sky's driven field lister reads
        // (SkySunDrivenFieldRows). Nothing reads those fields back.
        SkySunDriveWrite write;
        write.TowardSun = settings.primarySunDir;
        write.HoldDirection = (startedFields & Components::SkySunIlluminance::kDrivesDirection) == 0;
        const auto* light = world.GetComponent<Components::Light>(drivenLight);
        if (curveDrives)
        {
            // The curve owns the illuminance: Intensity = the energy blend (1 - w) C(t) + w M(t) in
            // lux, written in the light's own unit, so by day it is the curve's value exactly. The
            // colour, when the sky writes it, is a hue at unit luminance.
            const float moonBlend = bodies.MoonBlend;
            const float curveLux =
                Components::SkySunDrive::CurveIlluminanceLux(comp.SunIlluminanceCurve, comp.TimeOfDayHours);
            const float moonLux = Components::SkySunDrive::MoonlightLuxFromGround(comp, sunState.MoonPhaseFraction, bodies.Moon);
            const float deliveredLux = (1.0f - moonBlend) * curveLux + moonBlend * moonLux;
            write.Intensity = Components::SkySunIlluminance::LightIntensityFromLux(deliveredLux, light->IntensityUnit);
            if (drivenFields & Components::SkySunIlluminance::kDrivesColor)
            {
                // The sun's hue with its elevation held at the horizon once it sets, so a set sun keeps
                // the deepest horizon red rather than a near-zero colour over a near-zero luminance.
                const ColorLinear sunHueSource = (sunState.SunElevation < 0.0f)
                                                     ? Rendering::EvaluateGroundLevelSunColor(ScatteringAtmosphere(), sunTint, 0.0f)
                                                     : bodies.Sun;
                write.Color = CurveDrivenHue(HueOf(sunHueSource), HueOf(bodies.Moon), moonBlend, curveLux, moonLux);
            }
        }
        else
        {
            // The light owns the illuminance, its Intensity the author's clear-noon value, so the
            // colour carries the rest. Across the handover it is the energy blend of the two bodies,
            // each at what it delivers: the sun's ground colour, and the moon's scaled so that at full
            // night the light delivers Moonlight for the phase, whatever the light's own value (a
            // full moon's fraction of a clear sun, which SkySystemConfig owns, times Moonlight over its
            // default, times the phase law, times a clear sun over this light's). By day the blend is exactly zero, so the colour is the
            // sun's ground colour to the bit; at the defaults the moon's scale is that fraction
            // exactly.
            const float lightUnitless = Components::LightIntensityToUnitless(light->Intensity, light->IntensityUnit);
            const float clearSunOverLight =
                lightUnitless > 0.0f
                    ? Components::LightIntensityToUnitless(Components::kClearNoonSunIlluminanceLux,
                                                           Components::LightUnit::Lux) /
                          lightUnitless
                    : 0.0f;
            const float moonScale = Rendering::LinkedLightMoonScale(config, comp.ShowMoon) *
                                    Components::SkySunDrive::MoonlightRatio(comp) *
                                    sunState.MoonPhaseFraction * clearSunOverLight;
            if (drivenFields & Components::SkySunIlluminance::kDrivesColor)
                write.Color = Rendering::MixLinkedLightGroundColor(bodies, moonScale);
        }
        for (const SkySunDrivenFieldRow& row : SkySunDrivenFieldRows())
        {
            if (drivenFields & row.Field)
                row.Write(world, drivenLight, write);
        }
        if (drivenFields & Components::SkySunIlluminance::kDrivesColor)
            m_DrivenLightColor = write.WrittenColor;
        if (curveDrives)
            m_DrivenLightIntensity = write.WrittenIntensity;
    }

    // The rest only feeds the sky feature and the views.
    if (!sky)
        return;

    settings.iblIntensity = std::max(0.0f, comp.IblIntensity);
    settings.iblLowerHemisphereDarkness = Math::Clamp01(comp.IblLowerHemisphereDarkness);
    settings.iblHeightCorrection = comp.IblHeightCorrection;
    settings.ambientTintSky = ColorLinear(comp.AmbientTintSky.r, comp.AmbientTintSky.g, comp.AmbientTintSky.b);
    settings.ambientTintEquator = ColorLinear(comp.AmbientTintEquator.r, comp.AmbientTintEquator.g, comp.AmbientTintEquator.b);
    settings.ambientTintGround = ColorLinear(comp.AmbientTintGround.r, comp.AmbientTintGround.g, comp.AmbientTintGround.b);

    // Gradient sky: premultiply the authored 0..1 colors by the luminance (nits) on the shared
    // 203-nit reference-white anchor, so the gradient dome + its baked IBL sit on the SAME
    // scene-linear scale as the physical sky and the camera auto-exposure.
    settings.skyMode = static_cast<uint32_t>(comp.Mode);
    const float gradientScale = std::max(0.0f, comp.GradientSkyIntensity) / Components::kReferenceWhiteNits;
    settings.gradientSkyTopColor = ColorLinear(comp.GradientSkyTopColor.r * gradientScale, comp.GradientSkyTopColor.g * gradientScale,
                                               comp.GradientSkyTopColor.b * gradientScale);
    settings.gradientSkyHorizonColor = ColorLinear(comp.GradientSkyHorizonColor.r * gradientScale,
                                                   comp.GradientSkyHorizonColor.g * gradientScale,
                                                   comp.GradientSkyHorizonColor.b * gradientScale);
    settings.gradientSkyBottomColor = ColorLinear(comp.GradientSkyBottomColor.r * gradientScale,
                                                  comp.GradientSkyBottomColor.g * gradientScale,
                                                  comp.GradientSkyBottomColor.b * gradientScale);

    // nightSkyBlend is driven by the real sun's height above the ground under the camera, not by
    // primarySunDir (which can blend toward the moon near sunset).
    const float sunDotUp = Mathematics::Vector3::Dot(state.sunDirWS, skyUp);
    settings.nightSkyBlend = 1.0f - Math::Clamp01((sunDotUp + 0.15f) / 0.15f);

    // Accumulate sky time for star animation
    m_AccumulatedSkyTime += deltaTime;
    settings.skyTimeSeconds = m_AccumulatedSkyTime;

    sky->SetSettings(settings, sunState);
    // The update cleared the sky's settings at its start: the sky light world reads them only from here on.
    if (settings.planet.Spherical)
        PublishSkyLightViewGrounds(world, *rs, settings.planet, mainCamera, settings.groundAltitudeUnderCamera);
}

uint8 SkyEnvironmentSystem::TrackDrive(ECS::World& world, ECS::EntityHandle candidate,
                                       ECS::EntityHandle drivenThisFrame, uint8 fieldsThisFrame)
{
    using Components::SkySunIlluminance::kDrivesIntensity;
    if (m_TrackedWorld != world.GetWorldId() || m_TrackedReset != world.GetLifecycleResetGeneration())
    {
        m_TrackedWorld = world.GetWorldId();
        m_TrackedReset = world.GetLifecycleResetGeneration();
        m_DrivenLight = {};
        m_DrivenFields = 0;
        m_PreviousCandidate = {};
        m_HasPreviousUpdate = false;
        m_AuthoredIntensityLight = {};
    }
    const bool sameLight = m_DrivenLight.IsValid() && m_DrivenLight == drivenThisFrame;
    if (m_DrivenLight.IsValid())
        ReleaseEndedFields(world, m_DrivenLight, sameLight ? uint8(m_DrivenFields & ~fieldsThisFrame) : m_DrivenFields);

    const bool intensityStarts =
        (fieldsThisFrame & kDrivesIntensity) && !(sameLight && (m_DrivenFields & kDrivesIntensity));
    if (intensityStarts)
    {
        m_AuthoredIntensityLight = {};
        const auto* light = world.GetComponent<Components::Light>(drivenThisFrame);
        if (m_HasPreviousUpdate && m_PreviousCandidate == drivenThisFrame && light)
        {
            m_AuthoredIntensityLight = drivenThisFrame;
            m_AuthoredIntensityLux =
                Components::SkySunIlluminance::LuxFromLightIntensity(light->Intensity, light->IntensityUnit);
        }
    }

    const uint8 startedFields = sameLight ? uint8(fieldsThisFrame & ~m_DrivenFields) : fieldsThisFrame;
    m_DrivenLight = drivenThisFrame;
    m_DrivenFields = fieldsThisFrame;
    m_PreviousCandidate = candidate;
    m_HasPreviousUpdate = true;
    return startedFields;
}

void SkyEnvironmentSystem::ReleaseEndedFields(ECS::World& world, ECS::EntityHandle light, uint8 endedFields)
{
    using Components::SkySunIlluminance::kDrivesColor;
    using Components::SkySunIlluminance::kDrivesIntensity;
    const auto* current = world.IsValid(light) ? world.GetComponent<Components::Light>(light) : nullptr;
    const bool releasesIntensity = (endedFields & kDrivesIntensity) != 0;
    if (current && (endedFields & kDrivesColor) && current->Color[0] == m_DrivenLightColor.r &&
        current->Color[1] == m_DrivenLightColor.g && current->Color[2] == m_DrivenLightColor.b)
        Components::SkySunIlluminance::ReleaseSunLightColor(world, light);
    if (current && releasesIntensity && current->Intensity == m_DrivenLightIntensity)
    {
        const float lux = m_AuthoredIntensityLight == light ? m_AuthoredIntensityLux : m_DrivenNoonReferenceLux;
        Components::SkySunIlluminance::ReleaseSunLightIntensity(world, light, lux);
    }
    if (releasesIntensity && m_AuthoredIntensityLight == light)
        m_AuthoredIntensityLight = {};
}

void SkyEnvironmentSystem::SetPreviewHour(uint64 worldId, float32 hours)
{
    std::lock_guard lock(m_PreviewMutex);
    for (PreviewHour& preview : m_PreviewHours)
    {
        if (preview.WorldId == worldId)
        {
            preview.Hours = hours;
            return;
        }
    }
    m_PreviewHours.push_back({worldId, hours});
    m_PreviewCount.store(static_cast<uint32>(m_PreviewHours.size()), std::memory_order_release);
}

void SkyEnvironmentSystem::ClearPreviewHour(uint64 worldId)
{
    std::lock_guard lock(m_PreviewMutex);
    std::erase_if(m_PreviewHours, [worldId](const PreviewHour& preview) { return preview.WorldId == worldId; });
    m_PreviewCount.store(static_cast<uint32>(m_PreviewHours.size()), std::memory_order_release);
}

std::optional<float32> SkyEnvironmentSystem::GetPreviewHour(uint64 worldId) const
{
    if (m_PreviewCount.load(std::memory_order_acquire) == 0)
        return std::nullopt;
    std::lock_guard lock(m_PreviewMutex);
    for (const PreviewHour& preview : m_PreviewHours)
    {
        if (preview.WorldId == worldId)
            return preview.Hours;
    }
    return std::nullopt;
}

float32 SkyEnvironmentSystem::KeyHoursNow(ECS::World& world, const Components::SkyEnvironment& sky,
                                          const RenderServices* renderServices)
{
    const auto* rendered = renderServices ? renderServices->GetFeature<SkyRenderFeature>() : nullptr;
    if (!rendered || !rendered->HasActiveSettings())
        return sky.TimeOfDayHours;
    // The feature holds the settings of the last world it drew: only this world's published hour counts.
    const Rendering::SkySettings& published = rendered->GetSettings();
    if (published.groundWorldId != world.GetWorldId() || !published.sunFollowsLight)
        return sky.TimeOfDayHours;
    return published.dayKeyHours;
}

void SkyEnvironmentSystem::SyncSunLight(ECS::World& world, Components::SkyEnvironment& comp,
                                        ECS::EntityHandle followedLight, const Rendering::SolarFrame& solarFrame)
{
    const Components::Light* linked =
        world.IsValid(comp.SunLight) ? world.GetComponent<Components::Light>(comp.SunLight) : nullptr;
    if (world.IsValid(comp.SunLight) && (!linked || linked->Type != Components::LightType::Directional))
    {
        static bool warnedUnsupportedSunLink = false;
        if (!warnedUnsupportedSunLink)
        {
            LOG_WARNING("SkyEnvironment.SunLight must reference a Directional light; the sky follows the scene's "
                        "brightest directional light instead. Link a directional light, or clear Sun Light.");
            warnedUnsupportedSunLink = true;
        }
    }

    // The sky reads the followed light's WORLD direction, so a parented light is supported, and never
    // writes it. No light: the sky's own sun.
    if (!followedLight.IsValid())
        return;

    const Components::WorldTransform* worldXf =
        world.GetComponent<Components::WorldTransform>(followedLight);
    // TransformHierarchySystem runs after the sky: a light whose WorldTransform
    // holds no pose yet is skipped here and read on the next frame.
    if (!worldXf || !worldXf->HoldsPose(world.HasComponent<Components::Transform>(followedLight)))
        return;

    Mathematics::Vector3 lightSunDir;
    ReadLightSunDir(*worldXf, lightSunDir);

    // The light's world direction is this frame's sun override, on the local `comp` only, so the light
    // stays the one source and the component is never stamped. The flat planet's day keys read the
    // implied hour; a spherical planet's read the ground under the camera (ReadSkyKeyHours).
    comp.AutoSunMoon = false;
    comp.SunDirOverride[0] = lightSunDir[0];
    comp.SunDirOverride[1] = lightSunDir[1];
    comp.SunDirOverride[2] = lightSunDir[2];
    comp.TimeOfDayHours = Rendering::SolarHourFromDirection(solarFrame, lightSunDir);
}

} } // namespace GameEngine::Engine::Renderer
