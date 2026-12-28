#include "Ocean/Systems/OceanExtractionSystem.h"

#include "FileSystem/SharedFileRead.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector2.h"
#include "Ocean/OceanAnchor.h"
#include "Ocean/OceanCollisionProvider.h"
#include "Ocean/OceanFFTCollisionAsset.h"
#include "Ocean/OceanInputDrawSource.h"
#include "Ocean/OceanPreset/OceanPresetAsset.h"
#include "Ocean/OceanRenderFeature.h"
#include "Ocean/OceanSeaLevel.h"
#include "Ocean/OceanSettingsAsset.h"
#include "Ocean/OceanTypes.h"
#include "Ocean/OceanUnderwater.h"
#include "Ocean/OceanWaterMaterial.h"

#include "Assets/AssetManager.h"
#include "Assets/TextureCook.h"
#include "Components/Name.h"
#include "Components/OneOfMany.h"
#include "Components/Rendering/Ocean.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/LightPhotometry.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/SkySunIlluminance.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/WindField.h"
#include "AssetCore/GUID.h"
#include "Spline/SplineData.h"
#include "Spline/SplineEvaluator.h"
#include "Spline/SplineTypes.h"
#include "SplineECS/SplineService.h"

#include "ECS/ECS.h"
#include "ECS/Components.h"
#include "ECS/Entity.h"
#include "ECS/Query.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <filesystem>
#include <iterator>
#include <limits>
#include <numbers>
#include <string>
#include <vector>

namespace GameEngine::Ocean
{

namespace
{

// Depth beyond which the shallow tint, shallow wave attenuation and shoreline
// foam no longer change; depth bands ramp from it at their feathered edge.
float OceanDepthBandSaturation(const OceanParamsGPU& params)
{
    return std::max(params.SubSurfaceDepthMax, params.ShorelineFoamMaxDepth);
}

// Ocean seconds per world second of this frame; zero while the engine clock stands still.
float32 OceanTimeRate(const OceanTimeSample& clock, float32 engineDeltaTime)
{
    return engineDeltaTime > 0.0f ? ClampNonNegativeFinite(clock.DeltaTime / engineDeltaTime)
                                  : 0.0f;
}

// Computes fixed-step frame-end ocean time and frame delta from the world's simulation clock.
void ComputeFixedFrameTime(const ECS::SimulationClock& simulationClock, float32& outTime, float32& outDelta)
{
    const uint64 frameEndTick =
        simulationClock.GetTick() - simulationClock.GetStepInFrame() + simulationClock.GetStepsThisFrame();
    outTime = static_cast<float32>(
        static_cast<float64>(frameEndTick) * simulationClock.GetFixedDeltaSeconds());
    outDelta = simulationClock.GetStepsThisFrame() > 0u
                   ? static_cast<float32>(static_cast<float64>(simulationClock.GetStepsThisFrame()) *
                                          simulationClock.GetFixedDeltaSeconds())
                   : 0.0f;
}

float Hash01(uint32 i)
{
    float s = std::sin(static_cast<float>(i) * 12.9898f) * 43758.5453f;
    return s - std::floor(s);
}

struct DepthCacheStreamCamera
{
    bool Valid = false;
    // X in .x and Z in .y.
    Mathematics::Vector2 EyeXZ;
};

// Sets `out` to the eye of `cameraId` in the anchor frame. False when the camera has no data.
bool TryUseStreamCamera(Engine::Renderer::RenderServices& renderServices, ::GameEngine::Rendering::CameraId cameraId,
                        const OceanAnchor& anchor, DepthCacheStreamCamera& out)
{
    if (cameraId == 0)
        return false;
    const auto* cameraData = renderServices.Views().FindCameraData(cameraId);
    if (!cameraData)
        return false;
    const OceanSnapEye eye = OceanEyeInAnchor(*cameraData, anchor);
    out.Valid = true;
    out.EyeXZ = Mathematics::Vector2(eye.X, eye.Z);
    return true;
}

// The camera that orders the saved depth caches and the local FFT streams, its eye in the anchor frame.
DepthCacheStreamCamera ResolveDepthCacheStreamCamera(Engine::Renderer::RenderServices* renderServices,
                                                     const OceanAnchor& anchor)
{
    DepthCacheStreamCamera out{};
    if (!renderServices)
        return out;

    if (TryUseStreamCamera(*renderServices, renderServices->Views().GetViewpointCamera(), anchor, out))
        return out;

    for (const auto& view : renderServices->Views().GetViews())
    {
        if (!view.RenderedByPipeline())
            continue;
        if (TryUseStreamCamera(*renderServices, view.cameraId, anchor, out))
            return out;
    }
    return out;
}

// The squared distance on the ground from `point` to the rectangle at `origin` (its low corner) with `size`.
// Each vector holds X in .x and Z in .y.
float DistanceSquaredToRectXZ(const Mathematics::Vector2& point, const Mathematics::Vector2& origin,
                              const Mathematics::Vector2& size)
{
    const Mathematics::Vector2 half(std::max(size.x * 0.5f, 0.0f), std::max(size.y * 0.5f, 0.0f));
    const Mathematics::Vector2 center = origin + half;
    const Mathematics::Vector2 outside(std::max(std::abs(point.x - center.x) - half.x, 0.0f),
                                       std::max(std::abs(point.y - center.y) - half.y, 0.0f));
    return Mathematics::Vector2::Dot(outside, outside);
}

// The squared distance on the ground from `point` to the rectangle at `center` with half extents `half`.
// Each vector holds X in .x and Z in .y.
float DistanceSquaredToCenteredRectXZ(const Mathematics::Vector2& point, const Mathematics::Vector2& center,
                                      const Mathematics::Vector2& half)
{
    const Mathematics::Vector2 outside(std::max(std::abs(point.x - center.x) - std::max(half.x, 0.0f), 0.0f),
                                       std::max(std::abs(point.y - center.y) - std::max(half.y, 0.0f), 0.0f));
    return Mathematics::Vector2::Dot(outside, outside);
}

// The draw packet of one typed input: its center in the anchor frame, its extents and its feather at 0 or more.
OceanInputDrawPacket MakeTypedInputPacket(ECS::EntityHandle entity, const Components::WorldTransform& transform,
                                          const Mathematics::WorldPosition& anchorOrigin, OceanInputFamily family,
                                          int32 priority, Components::OceanInputBlend blend,
                                          Components::OceanInputGeometryType geometry,
                                          const Mathematics::Vector2& extentXZ, float32 feather)
{
    OceanInputDrawPacket packet{};
    packet.Family = family;
    packet.Blend = static_cast<OceanInputBlendMode>(blend);
    packet.Geometry = static_cast<OceanInputGeometry>(geometry);
    packet.Priority = priority;
    packet.Entity = entity;
    const Mathematics::Vector3 center = transform.GetPosition() - anchorOrigin;
    packet.CenterX = center.x;
    packet.CenterZ = center.z;
    packet.ExtentX = std::max(extentXZ.x, 0.0f);
    packet.ExtentZ = std::max(extentXZ.y, 0.0f);
    packet.Feather = std::max(feather, 0.0f);
    return packet;
}

static_assert(Components::OceanWaterBodyLocalWaveCapacity == kMaxOceanWaveMaskLocalWaves,
              "Water-body local wave authoring and wave-mask GPU packet sizes must match");

void WriteLocalWaveSlot(Mathematics::Vector4& outWave, float32 amplitude, float32 wavelength,
                        float32 directionDegrees)
{
    const float32 localWaveRad = Mathematics::ToRadians(directionDegrees);
    outWave[0] = std::max(amplitude, 0.0f);
    outWave[1] = std::max(wavelength, 0.1f);
    outWave[2] = std::cos(localWaveRad);
    outWave[3] = std::sin(localWaveRad);
}

uint32 BuildWaterBodyLocalWavePacket(
    float32 amplitude, float32 wavelength, float32 directionDegrees, uint32 requestedCount,
    const float32 extraAmplitude[Components::OceanWaterBodyExtraLocalWaveCapacity],
    const float32 extraWavelength[Components::OceanWaterBodyExtraLocalWaveCapacity],
    const float32 extraDirectionDegrees[Components::OceanWaterBodyExtraLocalWaveCapacity],
    Mathematics::Vector4 outWaves[kMaxOceanWaveMaskLocalWaves])
{
    for (uint32 i = 0u; i < kMaxOceanWaveMaskLocalWaves; ++i)
        WriteLocalWaveSlot(outWaves[i], 0.0f, 12.0f, 0.0f);

    const uint32 count = std::min(requestedCount, kMaxOceanWaveMaskLocalWaves);
    if (count == 0u)
        return 0u;

    WriteLocalWaveSlot(outWaves[0], amplitude, wavelength, directionDegrees);
    for (uint32 i = 1u; i < count; ++i)
    {
        const uint32 extra = i - 1u;
        WriteLocalWaveSlot(outWaves[i], extraAmplitude[extra], extraWavelength[extra],
                           extraDirectionDegrees[extra]);
    }
    return count;
}

struct WaveWind
{
    float32 Speed = 0.0f;
    float32 Radians = 0.0f;
};

WaveWind HorizontalWind(const Wind::WindSample& sample)
{
    const auto velocity = Mathematics::GroundPoint(sample.Velocity);
    const float32 speed = velocity.Length();
    if (speed == 0.0f)
        return {};
    return {speed, std::atan2(velocity.y, velocity.x)};
}

struct LocalWaveSpectrum
{
    Components::OceanWaveSpectrum Profile{};
    WaveWind Wind{};
};

constexpr uint32 kGeneratedWaveCount = 12u;
static_assert(kGeneratedWaveCount <= kMaxGerstnerWaves);

// A compact packet uses the longest bands of the same set as the full analytic surface.
GerstnerWave GenerateWave(const Components::OceanWaveSpectrum& spec, WaveWind wind, uint32 index)
{
    const float32 maxWavelength = spec.MaxWavelength > 1.0f ? spec.MaxWavelength : 250.0f;
    const float32 band = static_cast<float32>(index) / static_cast<float32>(kGeneratedWaveCount - 1u);
    const float32 wavelength = maxWavelength / 64.0f * std::pow(64.0f, band);
    const float32 scale = wind.Speed * wind.Speed * 0.022f * spec.AmplitudeScale;
    const float32 amplitude = std::max(scale * std::pow(wavelength / maxWavelength, 0.9f), 0.0f);
    const float32 spread = std::max(spec.DirectionalSpread, 0.0f);
    const float32 angle = wind.Radians + (Hash01(index * 7u + 3u) - 0.5f) * spread * 2.0f;

    // Both samplers use k dot(direction, position) + frequency * time.
    // Their phase gradient points opposite the direction of travel.
    GerstnerWave wave{};
    wave.DirectionX = -std::cos(angle);
    wave.DirectionZ = -std::sin(angle);
    wave.Amplitude = amplitude;
    wave.Wavelength = std::max(wavelength, 0.1f);
    const float32 waveNumber = 2.0f * std::numbers::pi_v<float32> / wave.Wavelength;
    wave.Steepness = std::min(0.75f / (waveNumber * std::max(amplitude, 1e-3f) * kGeneratedWaveCount), 1.0f);
    wave.Speed = 1.0f;
    return wave;
}

void BuildGerstnerWaves(const Components::OceanWaveSpectrum& spec, WaveWind wind, OceanParamsGPU& out)
{
    out.GerstnerWaveCount = wind.Speed > 0.0f ? kGeneratedWaveCount : 0u;
    for (uint32 i = 0; i < out.GerstnerWaveCount; ++i)
        out.Waves[i] = GenerateWave(spec, wind, i);
}

// False while the spectrum loads and after a failed load.
bool TryLoadOceanWaveSpectrumAsset(OceanAssetCache<Components::OceanWaveSpectrum>& spectra,
                                   const Components::OceanWaveSpectrumRef& ref, Components::OceanWaveSpectrum& out)
{
    const std::shared_ptr<const Components::OceanWaveSpectrum> spectrum = spectra.Find(ref.ToGuid());
    if (!spectrum)
        return false;
    out = *spectrum;
    return true;
}

bool OceanWaveSpectrumEquivalent(const LocalWaveSpectrum& left, const LocalWaveSpectrum& right)
{
    const auto& a = left.Profile;
    const auto& b = right.Profile;
    return left.Wind.Speed == right.Wind.Speed &&
           left.Wind.Radians == right.Wind.Radians &&
           a.Turbulence == b.Turbulence &&
           a.Multiplier == b.Multiplier &&
           a.Chop == b.Chop &&
           a.GravityScale == b.GravityScale &&
           a.LoopPeriod == b.LoopPeriod &&
           a.DirectionalSpread == b.DirectionalSpread &&
           a.AmplitudeScale == b.AmplitudeScale &&
           a.MaxWavelength == b.MaxWavelength &&
           a.Weight == b.Weight &&
           a.MaxHorizontalDisplacement == b.MaxHorizontalDisplacement &&
           a.MaxVerticalDisplacement == b.MaxVerticalDisplacement &&
           a.RespectShallowWaterAttenuation == b.RespectShallowWaterAttenuation &&
           std::memcmp(a.SpectrumPower, b.SpectrumPower, sizeof(a.SpectrumPower)) == 0 &&
           std::memcmp(a.ChopScales, b.ChopScales, sizeof(a.ChopScales)) == 0 &&
           std::memcmp(a.GravityScales, b.GravityScales, sizeof(a.GravityScales)) == 0 &&
           std::memcmp(a.OctaveDisabled, b.OctaveDisabled, sizeof(a.OctaveDisabled)) == 0;
}

bool TryApplyLocalSpectrumWaveOverride(
    bool useLocalSpectrum, const Components::OceanWaveSpectrum* profile,
    const Engine::Renderer::WindField& field, const Mathematics::WorldPosition& center, LocalWaveSpectrum& local,
    float32& weight, float32& chop, uint32& localWaveCount,
    Mathematics::Vector4 outWaves[kMaxOceanWaveMaskLocalWaves])
{
    if (!useLocalSpectrum || !profile)
        return false;

    local.Profile = *profile;
    local.Wind = HorizontalWind(field.SampleMean(center));
    // A calm body must also suppress the underlying shared waves on the analytic path.
    weight = local.Wind.Speed > 0.0f ? std::max(profile->Weight, 0.0f) : 0.0f;
    chop = std::max(profile->Chop, 0.0f);
    localWaveCount = std::min(kGeneratedWaveCount, kMaxOceanWaveMaskLocalWaves);
    const uint32 first = kGeneratedWaveCount - localWaveCount;
    for (uint32 i = 0; i < localWaveCount; ++i)
    {
        const GerstnerWave wave = GenerateWave(*profile, local.Wind, first + i);
        outWaves[i] = Mathematics::Vector4(wave.Amplitude, wave.Wavelength, wave.DirectionX, wave.DirectionZ);
    }
    return true;
}

// Fill the per-octave power LUT (the reference parity). Base values are the
// reference's default OceanWaveSpectrum._powerLog with the v0->v1 upgrade applied
// (power /= 25), converted to linear power and scaled by multiplier^2. Each octave
// is then multiplied by the authored per-octave SpectrumPower control (1 = the
// default curve). 14 octaves used, the rest zero-padded.
void FillSpectrumLUT(float multiplier, const float32 perOctavePower[kOceanSpectrumOctaves],
                     float32 out[16])
{
    static constexpr float kPowerLog[kOceanSpectrumOctaves] = {
        -5.71f, -5.03f, -4.54f, -3.88f, -3.28f, -2.32f, -1.78f,
        -1.21f, -0.54f, 0.28f, 0.54f, 1.03f, 1.44f, -8.0f};
    constexpr float kUpgradeOffset = 1.39794f; // log10(25): the reference v0->v1 (power /= 25)
    const float mult2 = multiplier * multiplier;
    for (uint32 i = 0; i < 16; ++i)
    {
        if (i >= kOceanSpectrumOctaves)
        {
            out[i] = 0.0f;
            continue;
        }
        const float scale = perOctavePower ? perOctavePower[i] : 1.0f;
        out[i] = std::pow(10.0f, kPowerLog[i] - kUpgradeOffset) * mult2 * scale;
    }
}

// Copy a per-octave control array (14 used) into the std140 vec4[4] = 16-float
// slot, identity-padding the trailing entries so unused lanes stay neutral.
void FillOctaveArray(const float32 src[kOceanSpectrumOctaves], float32 out[16], float pad)
{
    for (uint32 i = 0; i < 16; ++i)
        out[i] = (i < kOceanSpectrumOctaves) ? src[i] : pad;
}

struct SelectedOceanRenderer
{
    Components::OceanRenderer Renderer{};
    ECS::EntityHandle Entity{};
    GUID PresetGuid = GUID::Null();
    bool HasPresetBinding = false;
};

// Returns the switched-on OceanRenderer that the Hierarchy lists first and its preset binding.
SelectedOceanRenderer SelectOceanRenderer(ECS::World& world)
{
    SelectedOceanRenderer selected{};
    Components::OneOfMany first(world);
    world.Query<ECS::Read<Components::OceanRenderer>,
                ECS::Optional<Components::OceanPresetBinding>>()
        .Each(
            [&selected, &first](ECS::EntityHandle entity, const Components::OceanRenderer& candidate,
                                const Components::OceanPresetBinding* presetBinding)
            {
                if (!first.Offer(entity))
                    return;
                selected.Entity = entity;
                selected.Renderer = candidate;
                selected.PresetGuid = presetBinding ? presetBinding->Preset.ToGuid() : GUID::Null();
                selected.HasPresetBinding = presetBinding != nullptr;
            });
    return selected;
}

struct WaterBodyEmit
{
    Mathematics::Vector3 Position;
    // HalfExtentXZ and FlowXZ hold X in .x and Z in .y.
    Mathematics::Vector2 HalfExtentXZ;
    float UnderwaterDepth = 0.0f;
    Mathematics::Vector2 FlowXZ;
    float ClipFeather = 0.0f;
    float WaveWeight = 1.0f;
    float WaveChop = 1.0f;
    float WaveFeather = 0.0f;
    float LocalFFTBlend = 0.0f;
    uint32 LocalFFTStream = 0u;
    uint32 LocalWaveCount = 0u;
    Mathematics::Vector4 LocalWaves[kMaxOceanWaveMaskLocalWaves] = {};
    bool LocalSpectrumApplied = false;
    LocalWaveSpectrum LocalSpectrum{};
    bool ConfineSurface = false;
    bool Drawn = true;
    bool UnderwaterVolume = false;
    bool Flow = false;
    bool WaveOverride = false;
};

struct PolygonBodyEmit
{
    OceanRenderFeature::WaterBodyPolygon Query{};
    OceanClipPolygonGPU Clip{};
    OceanFlowPolygonGPU FlowPolygon{};
    OceanWaveMaskPolygonGPU WavePolygon{};
    // The center of the XZ bounds at the height of the body origin, and the half extents of the bounds
    // (X in .x, Z in .y).
    Mathematics::Vector3 Center;
    Mathematics::Vector2 HalfExtentXZ;
    float UnderwaterDepth = 0.0f;
    bool LocalSpectrumApplied = false;
    LocalWaveSpectrum LocalSpectrum{};
    bool ConfineSurface = false;
    bool UnderwaterVolume = false;
    bool Flow = false;
    bool WaveOverride = false;
};

struct LocalFftCandidate
{
    LocalWaveSpectrum Spectrum{};
    float DistanceSq = 0.0f;
    uint32 Order = 0u;
    uint32 Stream = kMaxOceanLocalFFTStreams;
};

struct DepthCacheCandidate
{
    GUID Asset{};
    float DistanceSq = 0.0f;
    uint32 Priority = 0u;
    uint32 Order = 0u;
};

} // anonymous namespace

// Each world owns its extraction lists. The feature copies their contents before the next update.
struct OceanExtractionSystem::WaterBodyScratch
{
    std::vector<WaterBodyEmit> WaterBodies;
    std::vector<PolygonBodyEmit> PolygonWaterBodies;
    std::vector<LocalFftCandidate> LocalFftCandidates;
    std::vector<DepthCacheCandidate> SavedDepthCacheCandidates;
    std::vector<OceanRenderFeature::WaterBodyBox> WaterBodyBounds;
    std::vector<OceanRenderFeature::WaterBodyPolygon> WaterBodyPolygons;
    std::vector<OceanRenderFeature::WaterBodyWaveBox> WaveWeightBoxes;
    std::vector<OceanRenderFeature::WaterBodyWavePolygon> WaveWeightPolygons;
    std::vector<OceanRenderFeature::WaterBodyWaveTextureBox> WaveWeightTextureBoxes;
    std::vector<GUID> WaveMaskTextureGuids;
    std::vector<Rendering::TextureHandle> WaveMaskTextures;
    std::vector<GUID> FlowMapTextureGuids;
    std::vector<std::shared_ptr<const OceanCpuTextureRG>> FlowMapCpuTextures;
    std::vector<Rendering::TextureHandle> FlowMapTextures;
    std::vector<OceanRenderFeature::UnderwaterVolumeBox> UnderwaterVolumes;
    std::vector<OceanRenderFeature::UnderwaterVolumePolygon> UnderwaterVolumePolygons;
    std::vector<OceanRenderFeature::UnderwaterVolumeBox> UnderwaterExclusionVolumes;
    std::vector<OceanRenderFeature::UnderwaterVolumeBox> UnderwaterPortalOccluders;
};

void PackShallowClarityWindow(const Components::OceanSurface& surface, OceanParamsGPU& params)
{
    // The inspector's lower bound (the field's @ge-range): the shortest window the
    // shader's smoothstep evaluates.
    constexpr float32 kMinShallowClarityDistance = 0.01f;
    // A non-finite value (a hand-edited scene or preset) falls back to the field's
    // default, the former shader constant: NaN passes std::max and std::clamp.
    constexpr float32 kDefaultShallowClarityDistance = 8.0f;
    constexpr float32 kDefaultShallowClarityFloor = 0.22f;
    const float32 distance = std::isfinite(surface.ShallowClarityDistance)
                                 ? surface.ShallowClarityDistance
                                 : kDefaultShallowClarityDistance;
    const float32 fogAtSurface = std::isfinite(surface.ShallowClarityFloor)
                                     ? surface.ShallowClarityFloor
                                     : kDefaultShallowClarityFloor;
    params.ShallowClarityDistance = std::max(distance, kMinShallowClarityDistance);
    params.ShallowClarityFloor = Math::Clamp01(fogAtSurface);
}

namespace
{
// Tells the renderer what the sea takes of the light that comes down through it; a sea that takes none tells nothing.
// `dryBoxes` hold X and Z relative to `anchorOrigin` and a world Y.
void SubmitWaterLight(Engine::Renderer::RenderServices& renderServices, uint64 worldId,
                      const Components::OceanSurface& sea, float seaLevel,
                      const std::vector<OceanRenderFeature::UnderwaterVolumeBox>& dryBoxes,
                      const Mathematics::WorldPosition& anchorOrigin)
{
    Engine::Renderer::WaterLight water{};
    water.AttenuationPerMeter = Mathematics::Vector3(std::max(sea.UnderwaterLightAttenuation.r, 0.0f),
                                                     std::max(sea.UnderwaterLightAttenuation.g, 0.0f),
                                                     std::max(sea.UnderwaterLightAttenuation.b, 0.0f));
    const Mathematics::Vector3& taken = water.AttenuationPerMeter;
    if (std::max({taken.x, taken.y, taken.z}) <= 0.0f)
        return;
    water.SurfaceY = seaLevel;
    const Mathematics::Vector3 anchor = anchorOrigin - Mathematics::WorldPosition{};
    static_assert(Engine::Renderer::kMaxWaterLightDryBoxes == kMaxOceanUnderwaterPortalExclusions,
                  "the light and the underwater pass count the same boxes of a world");
    const size_t count = std::min(dryBoxes.size(), water.DryBoxes.size());
    for (size_t i = 0; i < count; ++i)
    {
        const Mathematics::Vector3 center(anchor.x + dryBoxes[i].Center.x, dryBoxes[i].Center.y,
                                          anchor.z + dryBoxes[i].Center.z);
        water.DryBoxes[i] = {center - dryBoxes[i].HalfExtent, center + dryBoxes[i].HalfExtent};
    }
    renderServices.SetWorldWaterLight(worldId, water);
}
} // namespace

OceanExtractionSystem::OceanExtractionSystem(Engine::Renderer::RenderServices* renderServices,
                                             OceanRenderFeature* headlessFeature)
    : m_RenderServices(renderServices),
      m_HeadlessFeature(headlessFeature)
{
    auto& engine = EngineCore::GetInstance();
    if (!engine.IsInitialized())
        return;
    // Each cache hears the asset system's reports of a change of its kind of asset.
    AssetEventDispatcher& dispatcher = engine.GetAssetManager().GetEventDispatcher();
    m_Presets.Subscribe(dispatcher);
    m_Settings.Subscribe(dispatcher);
    m_DepthCaches.Subscribe(dispatcher);
    m_Collisions.Subscribe(dispatcher);
    m_Textures.Subscribe(dispatcher);
    m_Spectra.Subscribe(dispatcher);
}

OceanExtractionSystem::~OceanExtractionSystem() = default;

void OceanExtractionSystem::ReportDepthCacheSourceWithoutAsset(const ECS::World& world, ECS::EntityHandle entity)
{
    m_DepthCacheSourcesWithoutAssetNow.push_back(entity);
    if (std::find(m_DepthCacheSourcesWithoutAsset.begin(), m_DepthCacheSourcesWithoutAsset.end(), entity) !=
        m_DepthCacheSourcesWithoutAsset.end())
        return;
    // A user finds an entity by its name in the hierarchy. An entity with no name is given by its text index:version.
    const Components::Name* name = world.GetComponent<Components::Name>(entity);
    const std::string label =
        name && !name->View().empty() ? "'" + std::string(name->View()) + "'" : entity.ToString();
    Logger::Log::Error("Ocean depth cache source on entity {} names no depth cache asset; bake it again in its "
                       "inspector, or choose a .oceandepth file in its Cache Asset field",
                       label);
}

OceanWaterMaterialGPU* OceanExtractionSystem::AddWaterMaterial(const GUID& presetGuid, int32 priority,
                                                               ECS::EntityHandle entity,
                                                               const Components::OceanSurface& baseSurface,
                                                               std::vector<OceanWaterMaterialGPU>& materials)
{
    const auto preset = m_Presets.Find(presetGuid);
    if (!preset)
        return nullptr;
    auto surface = baseSurface;
    preset->Apply("Surface", ECS::GetComponentTypeId<Components::OceanSurface>(), &surface,
                         sizeof(surface), {});
    const GUID textures[] = {surface.FoamTexture.ToGuid(), surface.NormalTexture.ToGuid()};
    uint32 indices[2]{};
    // Render services with no device have no texture service: the material keeps its no-texture slots.
    for (uint32 i = 0; i < 2; ++i)
        if (!textures[i].IsNull() && m_RenderServices && m_RenderServices->GetDevice())
        {
            m_RenderServices->Textures().DeclareTextureClassification(
                textures[i], TextureColorSpace::Linear,
                i == 0 ? TextureCookUsage::Mask : TextureCookUsage::Normal);
            const auto texture = m_RenderServices->Textures().GetOrUpload(textures[i]);
            if (texture.IsValid())
                indices[i] = m_RenderServices->Textures().GetBindlessIndex(texture);
        }
    auto material = BuildOceanWaterMaterial(surface, indices[0], indices[1]);
    material.EntityIndex = entity.Index;
    material.Priority = priority;
    materials.push_back(material);
    m_WaterMaterialOwners.push_back(entity);
    return &materials.back();
}

void OceanExtractionSystem::TakeAssetChanges(float32 deltaTime)
{
    m_Presets.TakeChanges(deltaTime);
    m_Settings.TakeChanges(deltaTime);
    m_DepthCaches.TakeChanges(deltaTime);
    m_Collisions.TakeChanges(deltaTime);
    m_Textures.TakeChanges(deltaTime);
    m_Spectra.TakeChanges(deltaTime);
}

bool OceanExtractionSystem::HoldsReleasableAssets() const
{
    return m_Presets.HoldsReleasableEntries() || m_Settings.HoldsReleasableEntries() ||
           m_DepthCaches.HoldsReleasableEntries() || m_Collisions.HoldsReleasableEntries() ||
           m_Textures.HoldsReleasableEntries() || m_Spectra.HoldsReleasableEntries();
}

void OceanExtractionSystem::KeepRendererAssets(const ECS::World& world, ECS::EntityHandle entity,
                                               const Components::OceanRenderer& renderer,
                                               const Components::OceanPresetBinding* presetBinding)
{
    Components::OceanRenderer named = renderer;
    const std::shared_ptr<const OceanPresetAsset> preset =
        presetBinding ? m_Presets.Keep(presetBinding->Preset.ToGuid()) : nullptr;
    if (preset)
    {
        preset->Apply("Renderer", ECS::GetComponentTypeId<Components::OceanRenderer>(), &named, sizeof(named),
                      PresetOverridesOf(world, entity));
    }
    m_Settings.Keep(named.AnimatedWavesCollisionSettings.ToGuid());
    m_Settings.Keep(named.DynamicWaveSettings.ToGuid());
    m_Settings.Keep(named.FoamSettings.ToGuid());
    m_Settings.Keep(named.ShadowSettings.ToGuid());
    m_Collisions.Keep(named.FFTCollisionAsset.ToGuid());
}

void OceanExtractionSystem::KeepNamedAssets(ECS::World& world, bool hasWater, ECS::EntityHandle rendererPresetEntity)
{
    if (!hasWater && world.Query<ECS::Read<Components::OceanSurface>>().IncludeDisabled().Count() == 0)
        return;
    // The update applies the preset of one renderer and asks for its assets, so this pass does not apply it again.
    world.Query<ECS::Read<Components::OceanRenderer>, ECS::Optional<Components::OceanPresetBinding>>()
        .IncludeDisabled()
        .Each(
            [this, &world, rendererPresetEntity](ECS::EntityHandle entity, const Components::OceanRenderer& renderer,
                                                 const Components::OceanPresetBinding* presetBinding)
            {
                if (entity != rendererPresetEntity)
                    KeepRendererAssets(world, entity, renderer, presetBinding);
            });
    world.Query<ECS::Read<Components::OceanWaterBody>>().IncludeDisabled().Each(
        [this](ECS::EntityHandle, const Components::OceanWaterBody& body)
        { m_Presets.Keep(body.MaterialOverride.ToGuid()); });
    world.Query<ECS::Read<Components::OceanPolygonWaterBody>>().IncludeDisabled().Each(
        [this](ECS::EntityHandle, const Components::OceanPolygonWaterBody& body)
        { m_Presets.Keep(body.MaterialOverride.ToGuid()); });
    world.Query<ECS::Read<Components::OceanDepthCacheSource>>().IncludeDisabled().Each(
        [this, &world, hasWater](ECS::EntityHandle entity, const Components::OceanDepthCacheSource& source)
        {
            constexpr ECS::ComponentTypeId sourceType = ECS::GetComponentTypeId<Components::OceanDepthCacheSource>();
            // With water, the active set asks for the cache of a switched-on source on an active entity, and a cache
            // that leaves the set goes after the hold.
            if (hasWater && world.IsComponentEnabled(entity, sourceType) &&
                ECS::Entity(&world, entity).IsEnabledInHierarchy())
                return;
            m_DepthCaches.Keep(source.CacheAsset.ToGuid());
        });
}

void OceanExtractionSystem::Update(ECS::World& world, float32 deltaTime)
{
    if (m_RenderServices == nullptr && m_HeadlessFeature == nullptr)
        return;

    if (m_TrackedWorldId != world.GetWorldId() || m_TrackedResetGeneration != world.GetLifecycleResetGeneration())
    {
        m_TrackedWorldId = world.GetWorldId();
        m_TrackedResetGeneration = world.GetLifecycleResetGeneration();
        // The end of Play puts each body back at its place under the same handle. That jump makes no wake.
        m_PrevInteractionPositions.Clear();
        if (m_RenderServices == nullptr)
        {
            m_Time = 0.0f;
            m_Inputs.Clear();
            m_HaveLastSpectrum = false;
            for (bool& local : m_HaveLastLocalSpectrum)
                local = false;
        }
    }

    const ECS::SimulationClock& simulationClock = world.GetSimulationClock();
    const bool clockDriven =
        simulationClock.GetTick() > 0u || simulationClock.GetStepsThisFrame() > 0u || simulationClock.GetAlpha() > 0.0f;

    const bool useFixedSimTime = (m_RenderServices == nullptr) && clockDriven;
    float32 clockDelta = deltaTime;
    if (useFixedSimTime)
    {
        ComputeFixedFrameTime(simulationClock, m_Time, clockDelta);
    }
    else
    {
        // The clock runs with no water, so the ocean time is correct on the frame water appears.
        m_Time += deltaTime;
    }
    // A frame with no water (HasOceanWater) skips the body, except the frame the water goes: it runs the body once with
    // found == false and clears HasOcean, the parameters, the depth claim and each asset held outside the caches.
    // The frames after it run only the release hold and KeepNamedAssets, until the caches hold nothing it releases.
    const bool hasWater = HasOceanWater(world);
    if (!hasWater && !m_HoldsWater)
    {
        if (m_HoldsAssets)
        {
            TakeAssetChanges(deltaTime);
            KeepNamedAssets(world, hasWater, {});
            m_HoldsAssets = HoldsReleasableAssets();
        }
        return;
    }
    m_HoldsWater = hasWater;

    OceanRenderFeature& feature = m_RenderServices != nullptr
                                      ? m_RenderServices->EnsureFeature<OceanRenderFeature>()
                                      : *m_HeadlessFeature;
    const bool deterministicCpuOnly = feature.IsDeterministicCpuOnly();
    if (deterministicCpuOnly && !useFixedSimTime && clockDriven)
        ComputeFixedFrameTime(simulationClock, m_Time, clockDelta);
    m_PresetOverrideValidator.Validate(world);
    // Deterministic CPU-only mode uses origin sector (0,0) so anchor-frame sampling does not depend
    // on camera sector within the same build.
    const OceanAnchor anchor =
        (m_RenderServices && !deterministicCpuOnly) ? ResolveOceanAnchor(m_RenderServices->Views()) : OceanAnchor{};
    feature.SetAnchor(anchor);
    const Mathematics::WorldPosition anchorOrigin = OceanAnchorOrigin(anchor);

    bool found = false;
    bool oceanFlowEnabled = false;
    bool oceanDynWavesEnabled = false;
    bool oceanClipEnabled = false;
    bool oceanAlbedoEnabled = false;
    GUID oceanFoamTextureGuid{};
    GUID oceanNormalTextureGuid{};
    GUID oceanCausticsTextureGuid{};
    OceanParamsGPU params{};
    params.PatchExtent = kDefaultPatchExtent;
    OceanInputRegistryFrame& inputs = m_Inputs;
    inputs.Clear();
    OceanInputFrameStats& inputStats = inputs.Stats;

    const auto windField = Engine::Renderer::WindField::Read(world);
    Mathematics::WorldPosition seaOrigin{};

    SelectedOceanRenderer selected = SelectOceanRenderer(world);
    Components::OceanRenderer& renderer = selected.Renderer;
    const bool haveRenderer = selected.Entity.IsValid();
    TakeAssetChanges(deltaTime);
    KeepNamedAssets(world, hasWater, selected.HasPresetBinding ? selected.Entity : ECS::EntityHandle{});
    m_LastPresetAssetGuid = selected.PresetGuid;
    m_PresetAsset = m_Presets.Find(selected.PresetGuid);
    if (m_PresetAsset && selected.HasPresetBinding)
    {
        m_PresetAsset->Apply("Renderer", ECS::GetComponentTypeId<Components::OceanRenderer>(),
                             &renderer, sizeof(renderer),
                             PresetOverridesOf(world, selected.Entity));
    }

    // Resolve the four reusable settings sections. Inline component fields stay authoritative when no asset
    // is assigned or while it loads; an assigned asset of the slot's kind replaces only the matching section.
    // The update holds each section: a later Find of the same asset can replace the cache's copy.
    auto resolveSettings = [&](const Components::OceanSettingsRef& reference,
                               OceanSettingsKind expectedKind) -> std::shared_ptr<const OceanSettingsAsset>
    {
        auto settings = m_Settings.Find(reference.ToGuid());
        return settings && settings->Kind == expectedKind ? settings : nullptr;
    };

    std::shared_ptr<const OceanSettingsAsset> collisionSettings;
    std::shared_ptr<const OceanSettingsAsset> dynamicSettings;
    std::shared_ptr<const OceanSettingsAsset> foamSettings;
    std::shared_ptr<const OceanSettingsAsset> shadowSettings;
    if (haveRenderer)
    {
        collisionSettings = resolveSettings(renderer.AnimatedWavesCollisionSettings,
                                            OceanSettingsKind::AnimatedWavesCollision);
        dynamicSettings = resolveSettings(renderer.DynamicWaveSettings, OceanSettingsKind::DynamicWaves);
        foamSettings = resolveSettings(renderer.FoamSettings, OceanSettingsKind::Foam);
        shadowSettings = resolveSettings(renderer.ShadowSettings, OceanSettingsKind::Shadows);
    }
    // Shadow settings are resolved here with the other live assets; the temporal
    // shadow cascade consumes this pointer once its render-graph stage is active.
    feature.GetShadows().SetSettings(shadowSettings ? shadowSettings->Shadows : OceanShadowSettings{});
    const OceanQuality tier = haveRenderer
                                  ? static_cast<OceanQuality>(renderer.QualityOverride > 2u
                                                                  ? 2u
                                                                  : renderer.QualityOverride)
                                  : OceanQuality::High;
    // In deterministic CPU-only mode, ignore the local camera when culling/sorting saved depth
    // caches so depth selection does not depend on viewpoint within the same build.
    const DepthCacheStreamCamera depthCacheStreamCamera =
        ResolveDepthCacheStreamCamera(deterministicCpuOnly ? nullptr : m_RenderServices, anchor);
    const uint32 maxActiveDepthCaches = haveRenderer ? renderer.MaxActiveDepthCaches : 0u;
    inputStats.SavedDepthCacheBudget = maxActiveDepthCaches;
    OceanTimeSample oceanClock{};
    OceanRenderFeature::OceanDeterministicTimeConfig deterministicTime{};
    if (!haveRenderer || renderer.TimeProvider == Components::OceanTimeProviderMode::Default)
    {
        oceanClock = m_DefaultTimeProvider.Sample(m_Time, clockDelta);
    }
    else if (renderer.TimeProvider == Components::OceanTimeProviderMode::NetworkOffset)
    {
        m_NetworkTimeProvider.SetNetworkOffset(renderer.NetworkTimeOffset);
        m_NetworkTimeProvider.SetRate(renderer.NetworkTimeRate);
        oceanClock = m_NetworkTimeProvider.Sample(m_Time, clockDelta);
        deterministicTime.Scale = std::max(renderer.NetworkTimeRate, 0.0f);
        deterministicTime.Offset = renderer.NetworkTimeOffset;
    }
    else if (renderer.TimeProvider == Components::OceanTimeProviderMode::Timeline)
    {
        m_TimelineTimeProvider.SetTimelineTime(renderer.TimelineTime,
                                               renderer.TimelinePlaying,
                                               renderer.TimelinePlaybackRate);
        oceanClock = m_TimelineTimeProvider.Sample(m_Time, clockDelta);
        if (renderer.TimelinePlaying)
        {
            const float32 rate = ClampNonNegativeFinite(renderer.TimelinePlaybackRate);
            const float32 timelineTime = std::isfinite(renderer.TimelineTime) ? renderer.TimelineTime : 0.0f;
            const uint64 frameStartTick = simulationClock.GetTick() - simulationClock.GetStepInFrame();
            const float32 startSeconds = static_cast<float32>(
                static_cast<float64>(frameStartTick) * simulationClock.GetFixedDeltaSeconds());
            deterministicTime.Scale = rate;
            deterministicTime.Offset = timelineTime - startSeconds * rate;
            deterministicTime.UseFixedTime = false;
        }
        else
        {
            deterministicTime.UseFixedTime = true;
            deterministicTime.FixedTime = oceanClock.Time;
        }
    }
    else
    {
        m_CustomTimeProvider.SetScale(renderer.TimeScale);
        m_CustomTimeProvider.SetOffset(renderer.TimeOffset);
        const bool paused = renderer.TimeProvider == Components::OceanTimeProviderMode::Paused;
        m_CustomTimeProvider.SetFixedTime(paused || renderer.UseFixedTime,
                                          paused ? renderer.PausedTime : renderer.FixedTime);
        oceanClock = m_CustomTimeProvider.Sample(m_Time, clockDelta);
        deterministicTime.Scale = std::max(renderer.TimeScale, 0.0f);
        deterministicTime.Offset = renderer.TimeOffset;
        deterministicTime.UseFixedTime = paused || renderer.UseFixedTime;
        deterministicTime.FixedTime = paused ? renderer.PausedTime : renderer.FixedTime;
    }
    if (deterministicCpuOnly)
        feature.SetDeterministicTimeConfig(deterministicTime);
    const float32 oceanTime = oceanClock.Time;
    const float32 oceanDeltaTime = oceanClock.DeltaTime;
    params.Time = oceanTime;

    auto& collisionProvider = static_cast<OceanFeatureCollisionProvider&>(
        feature.GetCollisionProvider());
    const uint32 collisionMode = collisionSettings
                                     ? std::min(static_cast<uint32>(
                                                    collisionSettings->AnimatedWavesCollision.Provider),
                                                4u)
                                     : (haveRenderer ? std::min(renderer.CollisionProvider, 4u)
                                                     : 0u);
    collisionProvider.SetMode(static_cast<OceanCollisionProviderMode>(collisionMode));
    const float32 timeRate = deterministicCpuOnly
                                 ? (deterministicTime.UseFixedTime ? 0.0f : deterministicTime.Scale)
                                 : OceanTimeRate(oceanClock, clockDelta);
    collisionProvider.SetTimeRate(timeRate);
    collisionProvider.SetMaxQueryPoints(
        collisionSettings
            ? std::max(collisionSettings->AnimatedWavesCollision.MaximumQueryPoints, 1u)
            : (haveRenderer ? std::max(renderer.MaxCollisionQueryCount, 1u) : 8192u));
    if (collisionSettings)
    {
        const auto& settings = collisionSettings->AnimatedWavesCollision;
        collisionProvider.SetFallbackPolicy(settings.AllowGPUQueries, settings.AllowBakedFFT,
                                            settings.AllowGerstnerFallback,
                                            settings.DefaultMinimumSpatialLength);
    }
    else
    {
        collisionProvider.SetFallbackPolicy(true, true, true, 0.0f);
    }

    const GUID collisionAssetGuid = haveRenderer
                                        ? renderer.FFTCollisionAsset.ToGuid()
                                        : GUID::Null();
    // A reload publishes new data, so the provider takes the reloaded collision data too.
    std::shared_ptr<const OceanFFTCollisionAsset> collisionAsset = m_Collisions.Find(collisionAssetGuid);
    if (collisionAsset != m_CollisionAsset)
    {
        m_CollisionAsset = std::move(collisionAsset);
        collisionProvider.SetBakedFFTAsset(m_CollisionAsset);
    }

    Components::OceanSurface materialBaseSurface{};
    OceanUnderwaterSettings uwSettings{};
    if (!m_WaterBodyScratch)
        m_WaterBodyScratch = std::make_unique<WaterBodyScratch>();
    auto& waterBodies = m_WaterBodyScratch->WaterBodies;
    waterBodies.clear();
    auto& polygonWaterBodies = m_WaterBodyScratch->PolygonWaterBodies;
    polygonWaterBodies.clear();
    auto& savedDepthCacheSources = inputs.SavedDepthCaches;
    auto& savedDepthCacheCandidates = m_WaterBodyScratch->SavedDepthCacheCandidates;
    savedDepthCacheCandidates.clear();
    const ECS::EntityHandle sea = FindSea(world);
    world.Query<ECS::Read<Components::OceanSurface>,
                ECS::Optional<Components::OceanPresetBinding>,
                ECS::Optional<Components::Transform>,
                ECS::Optional<Components::WorldTransform>>()
        .Each(
        [&](ECS::EntityHandle entity, const Components::OceanSurface& authoredOcean,
            const Components::OceanPresetBinding* presetBinding,
            const Components::Transform* transform,
            const Components::WorldTransform* worldTransform)
        {
            if (entity != sea)
                return;
            Components::OceanSurface ocean = authoredOcean;
            if (m_PresetAsset && presetBinding &&
                presetBinding->Preset.ToGuid() == m_LastPresetAssetGuid)
            {
                m_PresetAsset->Apply(
                    "Surface", ECS::GetComponentTypeId<Components::OceanSurface>(),
                    &ocean, sizeof(ocean), presetBinding->Overrides);
            }
            found = true;
            materialBaseSurface = ocean;
            seaOrigin = ResolveOceanOrigin(ocean, transform, worldTransform);
            params.SeaLevel = (seaOrigin - Mathematics::WorldPosition{}).y;
            // Keep the serialized mode meaningful for old scenes. New oceans default
            // to FFT; Gerstner remains a supported authored/fallback surface.
            params.WaveMode = static_cast<uint32>(ocean.WaveMode);
            params.ChoppyScale = ocean.ChoppyScale;
            params.FresnelPower = ocean.FresnelPower;
            params.DeepColor = ocean.DeepColor;
            params.FoamColor = ocean.FoamColor;
            params.ReflectionStrength = ocean.ReflectionStrength;
            params.SubsurfaceStrength = ocean.SubsurfaceStrength;
            params.FoamAmount = ocean.FoamAmount;
            params.FoamFadeRate = ocean.FoamFadeRate;
            params.WaveFoamStrength = ocean.WaveFoamStrength;
            params.WaveFoamCoverage = ocean.WaveFoamCoverage;
            params.FoamScale = ocean.FoamScale;
            params.FoamFeather = ocean.FoamFeather;
            params.FoamDebugMode = ocean.FoamDebugMode;
            params.IntersectionFoamDepth = ocean.IntersectionFoamDepth;
            params.IntersectionFoamStrength = ocean.IntersectionFoamStrength;
            params.ShorelineFoamMaxDepth = ocean.ShorelineFoamMaxDepth;
            params.ShorelineFoamStrength = ocean.ShorelineFoamStrength;

            // Material / shading parity block.
            params.Diffuse = ocean.Diffuse;
            params.DiffuseGrazing = ocean.DiffuseGrazing;
            params.DiffuseShadow = ocean.DiffuseShadow;
            params.SubSurfaceShallowCol = ocean.SubSurfaceShallowCol;
            params.SubSurfaceColour = ocean.SubSurfaceColour;
            params.SkyBase = ocean.SkyBase;
            params.SkyTowardsSun = ocean.SkyTowardsSun;
            params.SkyAwayFromSun = ocean.SkyAwayFromSun;
            params.NormalsStrength = ocean.NormalsStrength;
            params.NormalsScale = std::max(ocean.NormalsScale, 0.001f);
            params.FoamNormalStrength = std::clamp(ocean.FoamNormalStrength, 0.0f, 2.0f);
            params.FoamBubbleCoverage = Math::Clamp01(ocean.FoamBubbleCoverage);
            params.FoamBubbleParallax = std::clamp(ocean.FoamBubbleParallax, 0.0f, 0.5f);
            params.FoamRoughness = std::clamp(ocean.FoamRoughness, 0.04f, 1.0f);
            params.SubSurfaceDepthMax = ocean.SubSurfaceDepthMax;
            params.SubSurfaceDepthPower = ocean.SubSurfaceDepthPower;
            params.SubSurfaceBase = ocean.SubSurfaceBase;
            params.SubSurfaceSun = ocean.SubSurfaceSun;
            params.SubSurfaceSunFallOff = ocean.SubSurfaceSunFallOff;
            params.Specular = ocean.Specular;
            params.Roughness = ocean.Roughness;
            params.IorAir = ocean.IorAir;
            params.IorWater = ocean.IorWater;
            params.PlanarReflections = ocean.PlanarReflections ? 1u : 0u;
            params.PlanarReflectionStrength = std::clamp(ocean.PlanarReflectionStrength, 0.0f, 3.0f);
            feature.SetPlanarReflectionScale(ocean.PlanarReflectionScale);
            params.SkyDirectionality = ocean.SkyDirectionality;

            // Refraction / depth-fog transparency. The density swatch carries the
            // three per-channel extinctions; alpha is unused.
            params.DepthFogDensity = Mathematics::Vector3(ocean.DepthFogDensity.r, ocean.DepthFogDensity.g, ocean.DepthFogDensity.b);
            params.DepthFogStartDistance = std::max(ocean.DepthFogStartDistance, 0.0f);
            params.DepthFogEndDistance = std::max(ocean.DepthFogEndDistance, 0.0f);
            params.DepthFogFalloffPower = std::max(ocean.DepthFogFalloffPower, 0.01f);
            params.DepthFogFalloffMode =
                static_cast<float32>(static_cast<uint32>(ocean.DepthFogFalloff));
            params.RefractionStrength = ocean.RefractionStrength;
            params.ShallowRefractionReflectionSuppression =
                Math::Clamp01(ocean.ShallowReflectionSuppression);
            PackShallowClarityWindow(ocean, params);

            // Underwater caustics. CausticsAvailable is stamped by the contributor
            // at emit (it knows texture readiness + whether refraction is bound),
            // not here, so leave it at its default 0.
            params.CausticsScale = ocean.CausticsScale;
            params.CausticsAverage = ocean.CausticsAverage;
            params.CausticsStrength = ocean.CausticsStrength;
            params.CausticsFocalDepth = ocean.CausticsFocalDepth;
            params.CausticsDepthOfField = ocean.CausticsDepthOfField;
            params.CausticsDistortionStrength = ocean.CausticsDistortionStrength;
            params.CausticsDistortionScale = ocean.CausticsDistortionScale;

            // Underwater. Stamp the authored toggle into Underwater (1 = enabled);
            // the render node ANDs the per-frame submersion test onto it via
            // SetUnderwaterActive before the surface draw / overlay read.
            params.Underwater = ocean.Underwater ? 1u : 0u;
            params.MeniscusWidth = ocean.MeniscusWidth;

            // Underwater + reflected-caustic effect knobs -> feature settings
            // (kept off the surface SSBO). Applied by OceanRenderNode to the passes.
            uwSettings.Inscatter = ocean.UnderwaterInscattering;
            uwSettings.Inscatter_Strength = ocean.InscatterStrength;
            uwSettings.Inscatter_PhaseG = ocean.InscatterPhaseG;
            uwSettings.Distortion = ocean.UnderwaterDistortion;
            uwSettings.Distortion_Strength = ocean.DistortionStrength;
            uwSettings.GodRays = ocean.UnderwaterGodRays;
            uwSettings.GodRay_Strength = ocean.GodRayStrength;
            uwSettings.GodRay_Density = ocean.GodRayDensity;
            uwSettings.CausticsOnGeometry = ocean.CausticsOnGeometry;
            uwSettings.OwnColors = ocean.UnderwaterColors;
            const float uwIntensity = std::max(ocean.UnderwaterColorIntensity, 0.0f);
            uwSettings.DeepColor = {ocean.UnderwaterDeepColor.r * uwIntensity, ocean.UnderwaterDeepColor.g * uwIntensity,
                                    ocean.UnderwaterDeepColor.b * uwIntensity, ocean.UnderwaterDeepColor.a};
            uwSettings.ShallowColor = {ocean.UnderwaterShallowColor.r * uwIntensity,
                                       ocean.UnderwaterShallowColor.g * uwIntensity,
                                       ocean.UnderwaterShallowColor.b * uwIntensity, ocean.UnderwaterShallowColor.a};
            uwSettings.FogDensity = Mathematics::Vector3(ocean.UnderwaterFogDensity.r, ocean.UnderwaterFogDensity.g,
                                                         ocean.UnderwaterFogDensity.b);
            uwSettings.FogStartDistance = std::max(ocean.UnderwaterFogStartDistance, 0.0f);
            uwSettings.WaterlineFadeDistance = ocean.WaterlineFadeDistance;
            uwSettings.ReflectedCaustics_Strength = ocean.ReflectedCausticsStrength;
            uwSettings.ReflectedCaustics_Height = ocean.ReflectedCausticsHeight;
            uwSettings.ReflectedCaustics_Falloff = ocean.ReflectedCausticsFalloff;

            // Flow + dynamic waves. The availability flags are stamped by the
            // contributor at emit (it knows the bake/sim readiness + whether a
            // source/impulse is present), not here; leave them at their default 0.
            // The authored toggles are stored on the feature below so the
            // contributor can gate. DynWavesAmplitude / FlowDetailScale are
            // surface-side scales fed straight through.
            params.DynWavesAmplitude = 1.0f;
            params.FlowDetailScale = 1.0f;
            oceanFlowEnabled = ocean.Flow;
            oceanDynWavesEnabled = ocean.DynamicWaves;

            // Optional user texture overrides (normal detail, foam bubbles, caustics).
            // resolved to GPU textures + stored on the feature after the loop.
            oceanFoamTextureGuid = ocean.FoamTexture.ToGuid();
            oceanNormalTextureGuid = ocean.NormalTexture.ToGuid();
            oceanCausticsTextureGuid = ocean.CausticsTexture.ToGuid();

            // Clip surface + albedo. The availability flags are stamped by the
            // contributor at emit (it knows the bake readiness + whether a source
            // is present), not here; leave them at their default 0. The authored
            // toggles are stored on the feature below so the contributor can gate.
            // DefaultClippingState is the surface-side clip default fed straight
            // through (and into the clip bake below so the gate matches).
            params.DefaultClippingState = ocean.DefaultClippingState;
            oceanClipEnabled = ocean.ClipSurface;
            oceanAlbedoEnabled = ocean.Albedo;
            });

    auto resolveWaterBody = [this]<typename Body>(Body body, const Components::OceanPresetBinding* binding)
    {
        if (m_PresetAsset && binding && binding->Preset.ToGuid() == m_LastPresetAssetGuid)
        {
            m_PresetAsset->Apply("WaterBody", ECS::GetComponentTypeId<Body>(), &body, sizeof(body),
                                 binding->Overrides);
        }
        return body;
    };

    // Bounded water bodies: authoring-level lake/pool/river rectangles that drive
    // the existing clip, flow, and underwater-volume systems.
    world.Query<ECS::Read<Components::OceanWaterBody>, ECS::Read<Components::WorldTransform>,
                ECS::Optional<Components::OceanWaveSpectrum>,
                ECS::Optional<Components::OceanPresetBinding>>()
        .Each(
            [&](ECS::EntityHandle, const Components::OceanWaterBody& authoredWaterBody,
                const Components::WorldTransform& wt,
                const Components::OceanWaveSpectrum* localSpectrum,
                const Components::OceanPresetBinding* presetBinding)
            {
                const auto wb = resolveWaterBody(authoredWaterBody, presetBinding);
                if (wb.ExtentX <= 0.0f || wb.ExtentZ <= 0.0f)
                    return;
                WaterBodyEmit e{};
                e.Position = wt.GetPosition() - anchorOrigin;
                e.HalfExtentXZ = Mathematics::Vector2(wb.ExtentX, wb.ExtentZ);
                e.UnderwaterDepth = std::max(wb.UnderwaterDepth, 0.0f);
                e.FlowXZ = Mathematics::Vector2(wb.FlowX, wb.FlowZ);
                e.ClipFeather = std::max(wb.ClipFeather, 0.0f);
                e.WaveWeight = std::max(wb.WaveWeight, 0.0f);
                e.WaveChop = std::max(wb.WaveChop, 0.0f);
                e.WaveFeather = std::max(wb.WaveFeather, 0.0f);
                e.LocalWaveCount = BuildWaterBodyLocalWavePacket(
                    wb.LocalWaveAmplitude, wb.LocalWaveWavelength, wb.LocalWaveDirectionDegrees,
                    wb.LocalWaveCount, wb.LocalWaveExtraAmplitude,
                    wb.LocalWaveExtraWavelength, wb.LocalWaveExtraDirectionDegrees,
                    e.LocalWaves);
                Components::OceanWaveSpectrum assetSpectrum{};
                const Components::OceanWaveSpectrum* resolvedSpectrum = localSpectrum;
                const bool haveSpectrumAsset =
                    TryLoadOceanWaveSpectrumAsset(m_Spectra, wb.LocalSpectrumAsset, assetSpectrum);
                if (haveSpectrumAsset)
                    resolvedSpectrum = &assetSpectrum;
                e.LocalSpectrumApplied = TryApplyLocalSpectrumWaveOverride(
                    wb.UseLocalSpectrum || haveSpectrumAsset, resolvedSpectrum, windField,
                    wt.GetPosition(), e.LocalSpectrum, e.WaveWeight, e.WaveChop, e.LocalWaveCount, e.LocalWaves);
                e.ConfineSurface = wb.ConfineSurface;
                e.UnderwaterVolume = wb.UnderwaterVolume && e.UnderwaterDepth > 0.0f;
                e.Flow = wb.Flow;
                e.WaveOverride = wb.WaveOverride || e.LocalSpectrumApplied;
                e.Drawn = wb.Drawn;
                waterBodies.push_back(e);
                if (e.ConfineSurface)
                {
                    oceanClipEnabled = true;
                    params.DefaultClippingState = 1.0f;
                }
                if (e.Flow)
                    oceanFlowEnabled = true;
            });

    // Polygon water bodies: exact filled footprints for the clip cascade and CPU
    // surface queries. Flow/underwater volume use the polygon's AABB as a cheap
    // conservative runtime approximation.
    world.Query<ECS::Read<Components::OceanPolygonWaterBody>, ECS::Read<Components::WorldTransform>,
                ECS::Optional<Components::OceanWaveSpectrum>,
                ECS::Optional<Components::OceanPresetBinding>>()
        .Each(
            [&](ECS::EntityHandle, const Components::OceanPolygonWaterBody& authoredWaterBody,
                const Components::WorldTransform& wt,
                const Components::OceanWaveSpectrum* localSpectrum,
                const Components::OceanPresetBinding* presetBinding)
            {
                const auto wb = resolveWaterBody(authoredWaterBody, presetBinding);
                const uint32 count = std::min(
                    std::min(wb.PointCount, Components::OceanPolygonWaterBodyPointCapacity),
                    kMaxOceanClipPolygonPoints);
                if (count < 3u)
                    return;

                const Mathematics::Vector3 bodyPosition = wt.GetPosition() - anchorOrigin;
                const Mathematics::Matrix4x4 worldMatrix = wt.ToMatrix4x4(bodyPosition);
                PolygonBodyEmit e{};
                e.Query.PointCount = count;
                e.Query.Drawn = wb.Drawn;
                e.Clip.Meta[0] = static_cast<float32>(count);
                e.Clip.Meta[1] = 0.0f; // restore water inside the polygon
                e.Clip.Meta[2] = std::max(wb.ClipFeather, 0.0f);
                e.FlowPolygon.Meta[0] = static_cast<float32>(count);
                e.FlowPolygon.Meta[1] = std::max(wb.ClipFeather, 0.0f);
                e.WavePolygon.Meta[0] = static_cast<float32>(count);
                e.WavePolygon.Meta[1] = std::max(wb.WaveFeather, 0.0f);

                // The corners of the XZ bounds and each point hold X in .x and Z in .y.
                Mathematics::Vector2 minXZ;
                Mathematics::Vector2 maxXZ;
                for (uint32 i = 0; i < count; ++i)
                {
                    const Mathematics::Vector3 worldPoint =
                        worldMatrix.TransformPoint(Mathematics::Vector3(wb.PointX[i], 0.0f, wb.PointZ[i]));
                    const Mathematics::Vector2 pointXZ = Mathematics::GroundPoint(worldPoint);
                    e.Query.PointsXZ[i] = pointXZ;
                    e.Clip.Points[i][0] = pointXZ.x;
                    e.Clip.Points[i][1] = pointXZ.y;
                    e.FlowPolygon.Points[i][0] = pointXZ.x;
                    e.FlowPolygon.Points[i][1] = pointXZ.y;
                    e.WavePolygon.Points[i][0] = pointXZ.x;
                    e.WavePolygon.Points[i][1] = pointXZ.y;
                    if (i == 0u)
                    {
                        minXZ = pointXZ;
                        maxXZ = pointXZ;
                    }
                    else
                    {
                        minXZ.x = std::min(minXZ.x, pointXZ.x);
                        minXZ.y = std::min(minXZ.y, pointXZ.y);
                        maxXZ.x = std::max(maxXZ.x, pointXZ.x);
                        maxXZ.y = std::max(maxXZ.y, pointXZ.y);
                    }
                }
                const Mathematics::Vector2 sizeXZ = maxXZ - minXZ;
                // A polygon with a side of its XZ bounds at or below this size gives no record.
                constexpr float32 kMinPolygonSizeMeters = 1e-4f;
                if (sizeXZ.x <= kMinPolygonSizeMeters || sizeXZ.y <= kMinPolygonSizeMeters)
                    return;

                e.Clip.Bounds[0] = minXZ.x;
                e.Clip.Bounds[1] = minXZ.y;
                e.Clip.Bounds[2] = maxXZ.x;
                e.Clip.Bounds[3] = maxXZ.y;
                e.FlowPolygon.Bounds[0] = minXZ.x;
                e.FlowPolygon.Bounds[1] = minXZ.y;
                e.FlowPolygon.Bounds[2] = maxXZ.x;
                e.FlowPolygon.Bounds[3] = maxXZ.y;
                e.WavePolygon.Bounds[0] = minXZ.x;
                e.WavePolygon.Bounds[1] = minXZ.y;
                e.WavePolygon.Bounds[2] = maxXZ.x;
                e.WavePolygon.Bounds[3] = maxXZ.y;
                const Mathematics::Vector2 centerXZ = (minXZ + maxXZ) * 0.5f;
                e.Center = Mathematics::Vector3(centerXZ.x, bodyPosition.y, centerXZ.y);
                e.HalfExtentXZ = sizeXZ * 0.5f;
                e.UnderwaterDepth = std::max(wb.UnderwaterDepth, 0.0f);
                e.FlowPolygon.FlowVelocity[0] = wb.FlowX;
                e.FlowPolygon.FlowVelocity[1] = wb.FlowZ;
                e.WavePolygon.WaveChop[0] = std::max(wb.WaveWeight, 0.0f);
                e.WavePolygon.WaveChop[1] = std::max(wb.WaveChop, 0.0f);
                e.WavePolygon.Meta[2] = static_cast<float32>(BuildWaterBodyLocalWavePacket(
                    wb.LocalWaveAmplitude, wb.LocalWaveWavelength, wb.LocalWaveDirectionDegrees,
                    wb.LocalWaveCount, wb.LocalWaveExtraAmplitude,
                    wb.LocalWaveExtraWavelength, wb.LocalWaveExtraDirectionDegrees,
                    e.WavePolygon.LocalWaves));
                uint32 localWaveCount = static_cast<uint32>(e.WavePolygon.Meta[2]);
                float32 localWeight = e.WavePolygon.WaveChop[0];
                float32 localChop = e.WavePolygon.WaveChop[1];
                Components::OceanWaveSpectrum assetSpectrum{};
                const Components::OceanWaveSpectrum* resolvedSpectrum = localSpectrum;
                const bool haveSpectrumAsset =
                    TryLoadOceanWaveSpectrumAsset(m_Spectra, wb.LocalSpectrumAsset, assetSpectrum);
                if (haveSpectrumAsset)
                    resolvedSpectrum = &assetSpectrum;
                e.LocalSpectrumApplied = TryApplyLocalSpectrumWaveOverride(
                    wb.UseLocalSpectrum || haveSpectrumAsset, resolvedSpectrum, windField,
                    anchorOrigin + e.Center, e.LocalSpectrum, localWeight, localChop, localWaveCount, e.WavePolygon.LocalWaves);
                e.WavePolygon.WaveChop[0] = localWeight;
                e.WavePolygon.WaveChop[1] = localChop;
                e.WavePolygon.Meta[2] = static_cast<float32>(localWaveCount);
                e.ConfineSurface = wb.ConfineSurface;
                e.UnderwaterVolume = wb.UnderwaterVolume && e.UnderwaterDepth > 0.0f;
                e.Flow = wb.Flow;
                e.WaveOverride = wb.WaveOverride || e.LocalSpectrumApplied;
                polygonWaterBodies.push_back(e);
                if (e.ConfineSurface)
                {
                    oceanClipEnabled = true;
                    params.DefaultClippingState = 1.0f;
                }
                if (e.Flow)
                    oceanFlowEnabled = true;
            });

    auto& localFftCandidates = m_WaterBodyScratch->LocalFftCandidates;
    localFftCandidates.clear();
    auto submitLocalFftCandidate =
        [&](const LocalWaveSpectrum& spectrum, float distanceSq, uint32 order)
    {
        for (LocalFftCandidate& existing : localFftCandidates)
        {
            if (!OceanWaveSpectrumEquivalent(existing.Spectrum, spectrum))
                continue;
            existing.DistanceSq = std::min(existing.DistanceSq, distanceSq);
            existing.Order = std::min(existing.Order, order);
            return;
        }

        LocalFftCandidate candidate{};
        candidate.Spectrum = spectrum;
        candidate.DistanceSq = distanceSq;
        candidate.Order = order;
        localFftCandidates.push_back(candidate);
    };

    uint32 localFftOrder = 0u;
    for (const WaterBodyEmit& wb : waterBodies)
    {
        if (wb.LocalSpectrumApplied)
        {
            const float distanceSq = depthCacheStreamCamera.Valid
                ? DistanceSquaredToCenteredRectXZ(depthCacheStreamCamera.EyeXZ, Mathematics::GroundPoint(wb.Position),
                                                  wb.HalfExtentXZ)
                : 0.0f;
            submitLocalFftCandidate(wb.LocalSpectrum, distanceSq, localFftOrder);
        }
        ++localFftOrder;
    }
    for (const PolygonBodyEmit& wb : polygonWaterBodies)
    {
        if (wb.LocalSpectrumApplied)
        {
            const float distanceSq = depthCacheStreamCamera.Valid
                ? DistanceSquaredToCenteredRectXZ(depthCacheStreamCamera.EyeXZ, Mathematics::GroundPoint(wb.Center),
                                                  wb.HalfExtentXZ)
                : 0.0f;
            submitLocalFftCandidate(wb.LocalSpectrum, distanceSq, localFftOrder);
        }
        ++localFftOrder;
    }
    // The first body to request each spectrum has a unique order, so ties need no stable sort buffer.
    std::sort(
        localFftCandidates.begin(), localFftCandidates.end(),
        [](const LocalFftCandidate& a, const LocalFftCandidate& b)
        {
            if (a.DistanceSq < b.DistanceSq)
                return true;
            if (a.DistanceSq > b.DistanceSq)
                return false;
            return a.Order < b.Order;
        });

    const uint32 selectedLocalFftCount =
        std::min<uint32>(static_cast<uint32>(localFftCandidates.size()), kMaxOceanLocalFFTStreams);
    for (uint32 stream = 0u; stream < selectedLocalFftCount; ++stream)
        localFftCandidates[stream].Stream = stream;

    auto resolveLocalFftStream = [&](const LocalWaveSpectrum& spectrum) -> uint32
    {
        for (const LocalFftCandidate& candidate : localFftCandidates)
        {
            if (candidate.Stream < kMaxOceanLocalFFTStreams &&
                OceanWaveSpectrumEquivalent(candidate.Spectrum, spectrum))
            {
                return candidate.Stream;
            }
        }
        return kMaxOceanLocalFFTStreams;
    };

    // The render path exposes eight local FFT streams via two RGBA mask pages.
    // Pick them by viewpoint relevance; overflow bodies keep their spectrum-
    // derived compact local wave packets layered over the shared global spectrum.
    for (WaterBodyEmit& wb : waterBodies)
    {
        wb.LocalFFTBlend = 0.0f;
        wb.LocalFFTStream = 0u;
        if (!wb.LocalSpectrumApplied)
            continue;
        const uint32 stream = resolveLocalFftStream(wb.LocalSpectrum);
        if (stream >= kMaxOceanLocalFFTStreams)
            continue;
        wb.LocalFFTBlend = 1.0f;
        wb.LocalFFTStream = stream;
    }
    for (PolygonBodyEmit& wb : polygonWaterBodies)
    {
        wb.WavePolygon.WaveChop[2] = 0.0f;
        wb.WavePolygon.WaveChop[3] = 0.0f;
        if (!wb.LocalSpectrumApplied)
            continue;
        const uint32 stream = resolveLocalFftStream(wb.LocalSpectrum);
        if (stream >= kMaxOceanLocalFFTStreams)
            continue;
        wb.WavePolygon.WaveChop[2] = 1.0f;
        wb.WavePolygon.WaveChop[3] = static_cast<float32>(stream);
    }

    auto& waterBodyBounds = m_WaterBodyScratch->WaterBodyBounds;
    waterBodyBounds.clear();
    auto& waterBodyPolygons = m_WaterBodyScratch->WaterBodyPolygons;
    waterBodyPolygons.clear();
    bool waterBodiesConstrainSurface = false;
    for (const WaterBodyEmit& wb : waterBodies)
    {
        if (!wb.ConfineSurface)
            continue;
        OceanRenderFeature::WaterBodyBox box{};
        box.CenterXZ = Mathematics::GroundPoint(wb.Position);
        box.HalfExtentXZ = wb.HalfExtentXZ;
        box.Drawn = wb.Drawn;
        waterBodyBounds.push_back(box);
        waterBodiesConstrainSurface = true;
    }
    for (const PolygonBodyEmit& wb : polygonWaterBodies)
    {
        if (!wb.ConfineSurface)
            continue;
        waterBodyPolygons.push_back(wb.Query);
        waterBodiesConstrainSurface = true;
    }

    // Apply the quality tier (ANDed onto the authored toggles): Medium drops flow and dynamic waves,
    // High keeps all. The surface uses analytic waves only without the FFT resources. The tier does
    // not change clip, albedo or seabed depth: the content sets them.
    if (found)
    {
        oceanFlowEnabled = oceanFlowEnabled && OceanTierAllowsFlow(tier);
        oceanDynWavesEnabled = oceanDynWavesEnabled && OceanTierAllowsDynWaves(tier);
    }

    // The sea's sun is the directional light that delivers the most, as SelectPrimaryDirectional picks the one that the
    // shadows belong to. A world with no light that casts has a black sun.
    params.SunColor = {0.0f, 0.0f, 0.0f, 1.0f};
    {
        float32 strongest = -1.0f;
        uint64 strongestId = 0;
        world.Query<ECS::Read<Components::Light>, ECS::Read<Components::WorldTransform>>()
            .Each(
                [&](ECS::EntityHandle entity, const Components::Light& light,
                    const Components::WorldTransform& wt)
                {
                    if (!light.CastsLight || light.Type != Components::LightType::Directional)
                        return;
                    const float32 delivered = Components::SkySunIlluminance::DeliveredLux(light);
                    if (delivered < strongest || (delivered == strongest && entity.Bits() > strongestId))
                        return;
                    strongest = delivered;
                    strongestId = entity.Bits();
                    // Shine is +Z (col2). OceanParams wants surface-to-sun,
                    // the opposite of travel direction.
                    const Mathematics::Vector3 toSun = Mathematics::Vector3(wt.Basis[2]) * -1.0f;
                    const Mathematics::Vector3 sunDirection = toSun.NormalizeOr(toSun);
                    params.SunDirection[0] = sunDirection.x;
                    params.SunDirection[1] = sunDirection.y;
                    params.SunDirection[2] = sunDirection.z;
                    // Resolve color temperature + intensity unit so ocean matches world meshes.
                    float sunColor[3];
                    float sunIntensity;
                    Components::ResolveLightColorIntensity(light, sunColor, sunIntensity);
                    params.SunColor.r = sunColor[0] * sunIntensity;
                    params.SunColor.g = sunColor[1] * sunIntensity;
                    params.SunColor.b = sunColor[2] * sunIntensity;
                });
    }

    // Optional saved depth caches. These supply broad baked terrain/geometry
    // depth before analytic seabeds and dynamic contributors refine it.
    m_DepthCacheSourcesWithoutAssetNow.clear();
    world.Query<ECS::Read<Components::OceanDepthCacheSource>>()
        .Each(
            [&](ECS::EntityHandle entity, const Components::OceanDepthCacheSource& cache)
            {
                const GUID cacheGuid = cache.CacheAsset.ToGuid();
                if (cacheGuid.IsNull())
                {
                    ReportDepthCacheSourceWithoutAsset(world, entity);
                    return;
                }
                if (!cache.UseWhenStale && cache.SourceRevision != cache.BakedRevision)
                    return;

                float distanceSq = 0.0f;
                const float streamRadius = std::max(cache.StreamRadius, 0.0f);
                if (depthCacheStreamCamera.Valid)
                {
                    const Mathematics::Vector2 bakeOrigin(static_cast<float>(cache.BakeOriginX - anchorOrigin.X),
                                                          static_cast<float>(cache.BakeOriginZ - anchorOrigin.Z));
                    const Mathematics::Vector2 bakeSize(std::max(cache.BakeSizeX, 0.0f),
                                                        std::max(cache.BakeSizeZ, 0.0f));
                    distanceSq = DistanceSquaredToRectXZ(depthCacheStreamCamera.EyeXZ, bakeOrigin, bakeSize);
                    if (streamRadius > 0.0f && distanceSq > streamRadius * streamRadius)
                    {
                        ++inputStats.DroppedSavedDepthCaches;
                        return;
                    }
                }

                DepthCacheCandidate candidate{};
                candidate.Asset = cacheGuid;
                candidate.DistanceSq = distanceSq;
                candidate.Priority = cache.StreamPriority;
                candidate.Order = static_cast<uint32>(savedDepthCacheCandidates.size());
                savedDepthCacheCandidates.push_back(std::move(candidate));
            });
    m_DepthCacheSourcesWithoutAsset.swap(m_DepthCacheSourcesWithoutAssetNow);

    if (!savedDepthCacheCandidates.empty())
    {
        // Order is the unique insertion index, including for equal priorities and distances.
        std::sort(
            savedDepthCacheCandidates.begin(), savedDepthCacheCandidates.end(),
            [](const DepthCacheCandidate& a, const DepthCacheCandidate& b) {
                if (a.Priority != b.Priority)
                    return a.Priority > b.Priority;
                if (a.DistanceSq != b.DistanceSq)
                    return a.DistanceSq < b.DistanceSq;
                return a.Order < b.Order;
            });

        const uint32 candidateCount = static_cast<uint32>(savedDepthCacheCandidates.size());
        uint32 activeCount = candidateCount;
        if (maxActiveDepthCaches != 0u)
            activeCount = std::min(activeCount, maxActiveDepthCaches);

        // Only the active caches are asked for. One that still loads is left out of this update's set.
        savedDepthCacheSources.reserve(activeCount);
        for (uint32 i = 0; i < activeCount; ++i)
        {
            if (std::shared_ptr<const OceanDepthCacheAsset> cache = m_DepthCaches.Find(savedDepthCacheCandidates[i].Asset))
                inputs.AddSavedDepthCache(std::move(cache));
        }

        if (activeCount < candidateCount)
            inputStats.DroppedSavedDepthCaches += candidateCount - activeCount;
    }
    inputStats.SavedDepthCacheCandidates =
        static_cast<uint32>(savedDepthCacheCandidates.size());

    // Tagged seabeds → analytic seabed planes for the depth bake. Read each
    // seabed entity's world transform (origin XZ supplies the footprint center).
    // Capped at kMaxOceanSeabeds; extra seabeds are ignored.
    auto& seabeds = inputs.Seabeds;
    world.Query<ECS::Read<Components::OceanSeabed>, ECS::Read<Components::WorldTransform>>()
        .Each(
            [&](ECS::EntityHandle, const Components::OceanSeabed& sb,
                const Components::WorldTransform& wt)
            {
                if (sb.ExtentX <= 0.0f || sb.ExtentZ <= 0.0f)
                    return;
                const Mathematics::Vector3 origin = wt.GetPosition() - anchorOrigin;
                OceanSeabedGPU g{};
                g.OriginExtent[0] = origin.x;
                g.OriginExtent[1] = origin.z;
                g.OriginExtent[2] = sb.ExtentX;
                g.OriginExtent[3] = sb.ExtentZ;
                g.HeightSlope[0] = sb.BaseHeight;
                g.HeightSlope[1] = sb.SlopeX;
                g.HeightSlope[2] = sb.SlopeZ;
                g.HeightSlope[3] = 0.0f;
                inputs.AddSeabed(g);
            });

    // Dynamic depth contributors → temporary analytic footprints in the same depth
    // cascade. These are separate from intersection foam: they alter the cached
    // depth sampled by shallow colour, shoreline foam, and shallow-wave attenuation.
    auto& depthContributors = inputs.DepthContributors;
    world.Query<ECS::Read<Components::OceanDepthContributor>, ECS::Read<Components::WorldTransform>>()
        .Each(
            [&](ECS::EntityHandle, const Components::OceanDepthContributor& dc,
                const Components::WorldTransform& wt)
            {
                if (dc.ExtentX <= 0.0f || dc.ExtentZ <= 0.0f || dc.Depth < 0.0f)
                    return;
                const Mathematics::Vector3 origin = wt.GetPosition() - anchorOrigin;
                OceanDepthContributorGPU g{};
                g.OriginExtent[0] = origin.x;
                g.OriginExtent[1] = origin.z;
                g.OriginExtent[2] = dc.ExtentX;
                g.OriginExtent[3] = dc.ExtentZ;
                g.DepthShape[0] = dc.Depth;
                g.DepthShape[1] = std::max(dc.Feather, 0.0f);
                g.DepthShape[2] = Math::Clamp01(dc.Roundness);
                inputs.AddDepthContributor(g);
            });

    world.Query<ECS::Read<Components::OceanMeshDepthContributor>,
                ECS::Read<Components::WorldTransform>,
                ECS::Read<Components::LocalBounds>,
                ECS::Optional<Components::MeshRenderer>,
                ECS::Optional<ECS::ComponentDisabled<Components::MeshRenderer>>>()
        .Each(
            [&](ECS::EntityHandle,
                const Components::OceanMeshDepthContributor& mc,
                const Components::WorldTransform& wt,
                const Components::LocalBounds& bounds,
                const Components::MeshRenderer* renderer,
                const ECS::ComponentDisabled<Components::MeshRenderer>* rendererOff)
            {
                if (rendererOff)
                    return;
                if (renderer && !renderer->RenderLayers.Intersects(mc.ContributorLayers))
                    return;

                const Mathematics::Matrix4x4 worldMatrix = wt.ToMatrix4x4(wt.GetPosition() - anchorOrigin);
                const Mathematics::AABB aabb = bounds.Box.TransformToAABB(worldMatrix.Data());
                if (aabb.max.y < aabb.min.y || aabb.max.x < aabb.min.x || aabb.max.z < aabb.min.z)
                    return;
                if (aabb.min.y > params.SeaLevel)
                    return; // entirely above the calm water plane

                // The box on the ground: X in .x and Z in .y.
                const Mathematics::Vector2 minXZ = Mathematics::GroundPoint(aabb.min);
                const Mathematics::Vector2 maxXZ = Mathematics::GroundPoint(aabb.max);
                const Mathematics::Vector2 centerXZ = (minXZ + maxXZ) * 0.5f;
                const Mathematics::Vector2 halfExtentXZ = (maxXZ - minXZ) * 0.5f;
                const float32 padding = std::max(mc.ExtentPadding, 0.0f);
                const Mathematics::Vector2 extentXZ(halfExtentXZ.x + padding, halfExtentXZ.y + padding);
                if (extentXZ.x <= 0.0f || extentXZ.y <= 0.0f)
                    return;
                const float32 minDepth = std::max(mc.MinDepth, 0.0f);
                const float32 maxDepth = std::max(mc.MaxDepth, minDepth);
                const float32 depth = std::clamp(params.SeaLevel - aabb.max.y + mc.DepthBias,
                                                 minDepth, maxDepth);

                OceanDepthContributorGPU g{};
                g.OriginExtent[0] = centerXZ.x;
                g.OriginExtent[1] = centerXZ.y;
                g.OriginExtent[2] = extentXZ.x;
                g.OriginExtent[3] = extentXZ.y;
                g.DepthShape[0] = depth;
                g.DepthShape[1] = std::max(mc.Feather, 0.0f);
                g.DepthShape[2] = Math::Clamp01(mc.Roundness);
                inputs.AddDepthContributor(g);
            });

    // Typed input components share one draw-packet contract. Collection is sorted
    // by priority then entity handle before any family is routed into its
    // cascade representation, so overlap behavior is deterministic.
    std::vector<OceanWaterMaterialGPU> waterMaterials;
    // m_WaterMaterialOwners[i] is the entity of waterMaterials[i]: a priority tie sorts by the handle,
    // and the GPU record keeps only the index.
    m_WaterMaterialOwners.clear();
    world.Query<ECS::Read<Components::OceanWaterBody>, ECS::Read<Components::WorldTransform>>()
        .Without<ECS::Disabled>()
        .Each([&](ECS::EntityHandle entity, const Components::OceanWaterBody &body,
                  const Components::WorldTransform &wt) {
            if (body.ExtentX <= 0 || body.ExtentZ <= 0)
                return;
            auto *m = AddWaterMaterial(body.MaterialOverride.ToGuid(), body.MaterialPriority, entity,
                                       materialBaseSurface, waterMaterials);
            if (!m)
                return;
            const Mathematics::Vector3 position = wt.GetPosition() - anchorOrigin;
            m->Bounds[0] = position.x - body.ExtentX;
            m->Bounds[1] = position.z - body.ExtentZ;
            m->Bounds[2] = position.x + body.ExtentX;
            m->Bounds[3] = position.z + body.ExtentZ;
            m->PointCount = 4;
            for (uint32 i = 0; i < 4; ++i)
            {
                m->Points[i][0] = (i == 0 || i == 3) ? m->Bounds[0] : m->Bounds[2];
                m->Points[i][1] = i < 2 ? m->Bounds[1] : m->Bounds[3];
            }
        });
    world.Query<ECS::Read<Components::OceanPolygonWaterBody>, ECS::Read<Components::WorldTransform>>()
        .Without<ECS::Disabled>()
        .Each([&](ECS::EntityHandle entity, const Components::OceanPolygonWaterBody &body,
                  const Components::WorldTransform &wt) {
            if (body.PointCount < 3)
                return;
            auto *m = AddWaterMaterial(body.MaterialOverride.ToGuid(), body.MaterialPriority, entity,
                                       materialBaseSurface, waterMaterials);
            if (!m)
                return;
            const uint32 count = std::min(body.PointCount, 8u);
            m->PointCount = static_cast<float>(count);
            m->Bounds[0] = m->Bounds[1] = std::numeric_limits<float>::max();
            m->Bounds[2] = m->Bounds[3] = -std::numeric_limits<float>::max();
            const Mathematics::Matrix4x4 worldMatrix = wt.ToMatrix4x4(wt.GetPosition() - anchorOrigin);
            for (uint32 i = 0; i < count; ++i)
            {
                const Mathematics::Vector3 worldPoint =
                    worldMatrix.TransformPoint(Mathematics::Vector3(body.PointX[i], 0.0f, body.PointZ[i]));
                m->Points[i][0] = worldPoint.x;
                m->Points[i][1] = worldPoint.z;
                m->Bounds[0] = std::min(m->Bounds[0], worldPoint.x);
                m->Bounds[1] = std::min(m->Bounds[1], worldPoint.z);
                m->Bounds[2] = std::max(m->Bounds[2], worldPoint.x);
                m->Bounds[3] = std::max(m->Bounds[3], worldPoint.z);
            }
        });
    SortOceanWaterMaterials(waterMaterials, m_WaterMaterialOwners, m_WaterMaterialOrder);
    feature.SetWaterMaterials(std::move(waterMaterials));

    std::vector<OceanInputDrawPacket> typedInputPackets;
    world.Query<ECS::Read<Components::OceanAnimatedWaveInput>,
                ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity, const Components::OceanAnimatedWaveInput& input,
                  const Components::WorldTransform& wt) {
            if (input.ExtentX <= 0.0f || input.ExtentZ <= 0.0f)
                return;
            OceanInputDrawPacket packet = MakeTypedInputPacket(
                entity, wt, anchorOrigin, OceanInputFamily::AnimatedWaves, input.Priority, input.Blend,
                input.Geometry, Mathematics::Vector2(input.ExtentX, input.ExtentZ), input.Feather);
            const float32 radians = Mathematics::ToRadians(input.DirectionDegrees);
            packet.Value[0] = input.Amplitude;
            packet.Value[1] = std::max(input.Wavelength, 0.1f);
            packet.Value[2] = std::cos(radians);
            packet.Value[3] = std::sin(radians);
            typedInputPackets.push_back(packet);
        });
    world.Query<ECS::Read<Components::OceanGerstnerShape>,
                ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity, const Components::OceanGerstnerShape& input,
                  const Components::WorldTransform& wt) {
            if (input.ExtentX <= 0.0f || input.ExtentZ <= 0.0f)
                return;
            const uint32 count = std::min(input.WaveCount,
                                          Components::OceanGerstnerShapeWaveCapacity);
            for (uint32 wave = 0u; wave < count; ++wave)
            {
                OceanInputDrawPacket packet = MakeTypedInputPacket(
                    entity, wt, anchorOrigin, OceanInputFamily::AnimatedWaves, input.Priority,
                    Components::OceanInputBlend::Additive,
                    Components::OceanInputGeometryType::Rectangle,
                    Mathematics::Vector2(input.ExtentX, input.ExtentZ), input.Feather);
                const float32 radians = Mathematics::ToRadians(input.DirectionDegrees[wave]);
                packet.Value[0] = input.Amplitude[wave];
                packet.Value[1] = std::max(input.Wavelength[wave], 0.1f);
                packet.Value[2] = std::cos(radians);
                packet.Value[3] = std::sin(radians);
                typedInputPackets.push_back(packet);
            }
        });
    world.Query<ECS::Read<Components::OceanHeightInput>, ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity, const Components::OceanHeightInput& input,
                  const Components::WorldTransform& wt) {
            if (input.ExtentX <= 0.0f || input.ExtentZ <= 0.0f)
                return;
            OceanInputDrawPacket packet = MakeTypedInputPacket(
                entity, wt, anchorOrigin, OceanInputFamily::Height, input.Priority, input.Blend,
                input.Geometry, Mathematics::Vector2(input.ExtentX, input.ExtentZ), input.Feather);
            packet.Value[0] = input.Height;
            packet.Value[1] = input.AbsoluteHeight ? 1.0f : 0.0f;
            typedInputPackets.push_back(packet);
        });
    world.Query<ECS::Read<Components::OceanFoamInput>, ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity, const Components::OceanFoamInput& input,
                  const Components::WorldTransform& wt) {
            if (input.ExtentX <= 0.0f || input.ExtentZ <= 0.0f)
                return;
            OceanInputDrawPacket packet = MakeTypedInputPacket(
                entity, wt, anchorOrigin, OceanInputFamily::Foam, input.Priority, input.Blend,
                input.Geometry, Mathematics::Vector2(input.ExtentX, input.ExtentZ), input.Feather);
            packet.Value[0] = input.Amount;
            packet.Value[1] = input.UseVertexColor ? 1.0f : 0.0f;
            typedInputPackets.push_back(packet);
        });
    world.Query<ECS::Read<Components::OceanDynamicWaveInput>,
                ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity, const Components::OceanDynamicWaveInput& input,
                  const Components::WorldTransform& wt) {
            if (input.ExtentX <= 0.0f || input.ExtentZ <= 0.0f)
                return;
            OceanInputDrawPacket packet = MakeTypedInputPacket(
                entity, wt, anchorOrigin, OceanInputFamily::DynamicWaves, input.Priority, input.Blend,
                input.Geometry, Mathematics::Vector2(input.ExtentX, input.ExtentZ), input.Feather);
            packet.Value[0] = input.Amplitude;
            typedInputPackets.push_back(packet);
        });
    world.Query<ECS::Read<Components::OceanFlowInput>, ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity, const Components::OceanFlowInput& input,
                  const Components::WorldTransform& wt) {
            if (input.ExtentX <= 0.0f || input.ExtentZ <= 0.0f)
                return;
            OceanInputDrawPacket packet = MakeTypedInputPacket(
                entity, wt, anchorOrigin, OceanInputFamily::Flow, input.Priority, input.Blend,
                input.Geometry, Mathematics::Vector2(input.ExtentX, input.ExtentZ), input.Feather);
            packet.Value[0] = input.FlowX;
            packet.Value[1] = input.FlowZ;
            typedInputPackets.push_back(packet);
        });
    world.Query<ECS::Read<Components::OceanClipInput>, ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity, const Components::OceanClipInput& input,
                  const Components::WorldTransform& wt) {
            if (input.ExtentX <= 0.0f || input.ExtentZ <= 0.0f)
                return;
            OceanInputDrawPacket packet = MakeTypedInputPacket(
                entity, wt, anchorOrigin, OceanInputFamily::Clip, input.Priority, input.Blend,
                input.Geometry, Mathematics::Vector2(input.ExtentX, input.ExtentZ), input.Feather);
            packet.Value[0] = input.ClipState;
            typedInputPackets.push_back(packet);
        });
    world.Query<ECS::Read<Components::OceanAlbedoInput>, ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity, const Components::OceanAlbedoInput& input,
                  const Components::WorldTransform& wt) {
            if (input.ExtentX <= 0.0f || input.ExtentZ <= 0.0f)
                return;
            OceanInputDrawPacket packet = MakeTypedInputPacket(
                entity, wt, anchorOrigin, OceanInputFamily::Albedo, input.Priority, input.Blend,
                input.Geometry, Mathematics::Vector2(input.ExtentX, input.ExtentZ), input.Feather);
            packet.Value[0] = input.Color.r;
            packet.Value[1] = input.Color.g;
            packet.Value[2] = input.Color.b;
            packet.Value[3] = input.Coverage;
            typedInputPackets.push_back(packet);
        });
    world.Query<ECS::Read<Components::OceanDepthInput>, ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity, const Components::OceanDepthInput& input,
                  const Components::WorldTransform& wt) {
            if (input.ExtentX <= 0.0f || input.ExtentZ <= 0.0f)
                return;
            OceanInputDrawPacket packet = MakeTypedInputPacket(
                entity, wt, anchorOrigin, OceanInputFamily::Depth, input.Priority, input.Blend,
                input.Geometry, Mathematics::Vector2(input.ExtentX, input.ExtentZ), input.Feather);
            packet.Value[0] = input.Depth;
            packet.Value[1] = input.Roundness;
            typedInputPackets.push_back(packet);
        });
    world.Query<ECS::Read<Components::OceanShadowInput>, ECS::Read<Components::WorldTransform>>()
        .Each([&](ECS::EntityHandle entity, const Components::OceanShadowInput& input,
                  const Components::WorldTransform& wt) {
            if (input.ExtentX <= 0.0f || input.ExtentZ <= 0.0f)
                return;
            OceanInputDrawPacket packet = MakeTypedInputPacket(
                entity, wt, anchorOrigin, OceanInputFamily::Shadow, input.Priority, input.Blend,
                input.Geometry, Mathematics::Vector2(input.ExtentX, input.ExtentZ), input.Feather);
            packet.Value[0] = input.HardShadow;
            packet.Value[1] = input.SoftShadow;
            typedInputPackets.push_back(packet);
        });

    OceanInputDrawRegistry::Sort(typedInputPackets);
    feature.GetShadows().SetInputs(typedInputPackets);
    feature.SetTypedInputPackets(std::move(typedInputPackets));
    const std::shared_ptr<const std::vector<OceanInputDrawPacket>> publishedInputs = feature.GetTypedInputPackets();
    inputStats.TypedInputs = static_cast<uint32>(publishedInputs->size());
    for (const OceanInputDrawPacket& packet : *publishedInputs)
    {
        switch (packet.Family)
        {
        case OceanInputFamily::AnimatedWaves:
        case OceanInputFamily::Height:
        {
            OceanWaveMaskSourceGPU source{};
            source.OriginExtent[0] = packet.CenterX;
            source.OriginExtent[1] = packet.CenterZ;
            source.OriginExtent[2] = packet.ExtentX;
            source.OriginExtent[3] = packet.ExtentZ;
            source.WaveChopFeather[2] = packet.Feather;
            source.LocalFFTBlend[3] = static_cast<float32>(packet.Blend);
            if (packet.Family == OceanInputFamily::AnimatedWaves)
            {
                source.WaveChopFeather[0] =
                    packet.Blend == OceanInputBlendMode::Additive ? 0.0f : 1.0f;
                source.WaveChopFeather[1] =
                    packet.Blend == OceanInputBlendMode::Additive ? 0.0f : 1.0f;
                source.WaveChopFeather[3] = 1.0f;
                source.LocalWaves[0][0] = packet.Value[0];
                source.LocalWaves[0][1] = packet.Value[1];
                source.LocalWaves[0][2] = packet.Value[2];
                source.LocalWaves[0][3] = packet.Value[3];
            }
            else
            {
                const bool absolute = packet.Value[1] > 0.5f;
                source.WaveChopFeather[0] = absolute ? 0.0f :
                    (packet.Blend == OceanInputBlendMode::Additive ? 0.0f : 1.0f);
                source.WaveChopFeather[1] = absolute ? 0.0f :
                    (packet.Blend == OceanInputBlendMode::Additive ? 0.0f : 1.0f);
                source.LocalFFTBlend[2] = absolute
                                              ? packet.Value[0] - params.SeaLevel
                                              : packet.Value[0];
                if (absolute)
                    source.LocalFFTBlend[3] = static_cast<float32>(OceanInputBlendMode::Replace);
            }
            inputs.AddWaveMaskSource(source);
            break;
        }
        case OceanInputFamily::Depth:
        {
            OceanDepthContributorGPU source{};
            source.OriginExtent[0] = packet.CenterX;
            source.OriginExtent[1] = packet.CenterZ;
            source.OriginExtent[2] = packet.ExtentX;
            source.OriginExtent[3] = packet.ExtentZ;
            source.DepthShape[0] = std::max(packet.Value[0], 0.0f);
            source.DepthShape[1] = packet.Feather;
            source.DepthShape[2] = Math::Clamp01(packet.Value[1]);
            inputs.AddDepthContributor(source);
            break;
        }
        case OceanInputFamily::Flow:
        {
            oceanFlowEnabled = true;
            OceanFlowSourceGPU source{};
            source.OriginExtent[0] = packet.CenterX;
            source.OriginExtent[1] = packet.CenterZ;
            source.OriginExtent[2] = packet.ExtentX;
            source.OriginExtent[3] = packet.ExtentZ;
            source.FlowVelocity[0] = packet.Value[0];
            source.FlowVelocity[1] = packet.Value[1];
            source.FlowVelocity[2] = packet.Feather;
            source.FlowVelocity[3] = static_cast<float32>(packet.Blend) + 1.0f;
            inputs.AddFlowSource(source);
            break;
        }
        case OceanInputFamily::Clip:
        {
            oceanClipEnabled = true;
            OceanClipSourceGPU source{};
            source.OriginExtent[0] = packet.CenterX;
            source.OriginExtent[1] = packet.CenterZ;
            source.OriginExtent[2] = packet.ExtentX;
            source.OriginExtent[3] = packet.ExtentZ;
            source.ClipState[0] = packet.Value[0];
            source.ClipState[1] = packet.Feather;
            source.ClipState[2] = static_cast<float32>(packet.Blend) + 1.0f;
            inputs.AddClipSource(source);
            break;
        }
        case OceanInputFamily::Albedo:
        {
            oceanAlbedoEnabled = true;
            OceanAlbedoSourceGPU source{};
            source.OriginExtent[0] = packet.CenterX;
            source.OriginExtent[1] = packet.CenterZ;
            source.OriginExtent[2] = packet.ExtentX;
            source.OriginExtent[3] = packet.ExtentZ;
            source.Color = ColorLinear(packet.Value[0], packet.Value[1], packet.Value[2], packet.Value[3]);
            inputs.AddAlbedoSource(source);
            break;
        }
        case OceanInputFamily::DynamicWaves:
        {
            oceanDynWavesEnabled = true;
            OceanWaveImpulseGPU impulse{};
            impulse.CenterRadiusAmp[0] = packet.CenterX;
            impulse.CenterRadiusAmp[1] = packet.CenterZ;
            impulse.CenterRadiusAmp[2] = std::max(packet.ExtentX, packet.ExtentZ);
            impulse.CenterRadiusAmp[3] = packet.Value[0];
            inputs.AddDynamicWaveImpulse(impulse);
            break;
        }
        case OceanInputFamily::Foam:
        {
            OceanFoamInputGPU source{};
            source.OriginExtent[0] = packet.CenterX;
            source.OriginExtent[1] = packet.CenterZ;
            source.OriginExtent[2] = packet.ExtentX;
            source.OriginExtent[3] = packet.ExtentZ;
            source.AmountFeatherBlend[0] = packet.Value[0];
            source.AmountFeatherBlend[1] = packet.Feather;
            source.AmountFeatherBlend[2] = static_cast<float32>(packet.Blend);
            inputs.AddFoamInput(source);
            break;
        }
        default: break;
        }
    }

    // Tessellate continuous world-space ribbons for the field rasterizer.
    // These triangles do not consume the analytic point-source budgets.
    struct SplineSample
    {
        Mathematics::Vector3 Position; // the sample: X and Z in the anchor frame, world Y
        Mathematics::Vector2 TangentXZ; // the normalized tangent on the ground for the flow: X in .x, Z in .y
    };
    struct SplineEmit
    {
        std::vector<SplineSample> Samples;
        float Width = 20.0f;
        float UnderwaterDepth = 20.0f;
        float FlowSpeed = 3.0f;
        float AlbedoCoverage = 0.8f;
        float ClipFeather = 0.0f;
        float DepthMeters = 1.5f;
        float DepthFeather = 1.0f;
        ColorLinear Color{0.0f, 0.0f, 0.0f, 1.0f};
        bool ConfineSurface = false;
        bool UnderwaterVolume = false;
        bool Flow = false;
        bool Clip = false;
        bool Albedo = false;
        bool Depth = false;
        bool ReverseFlow = false;
    };
    std::vector<SplineEmit> splineInputs;
    if (auto* splineService = SplineECS::SplineService::TryGet())
    {
        std::vector<Spline::SplineFrame> frames;
        world.Query<ECS::Read<Components::OceanSplineInput>,
                    ECS::Read<Components::SplineComponent>,
                    ECS::Read<Components::WorldTransform>>()
            .Each(
                [&](ECS::EntityHandle, const Components::OceanSplineInput& si,
                    const Components::SplineComponent& sc, const Components::WorldTransform& wt)
                {
                    if (!(si.ConfineSurface || si.Flow || si.Clip || si.Albedo || si.Depth))
                        return;
                    if (si.Width <= 0.0f)
                        return;
                    const Spline::SplineData* data = splineService->GetSplineData(
                        SplineECS::SplineHandle(sc.SplineDataIndex, sc.SplineDataGeneration));
                    if (!data || data->Points.size() < 2 || data->TotalArcLength <= 0.0f)
                        return;
                    const float sampleSpacing = std::max(si.MaxSegmentLength, 0.1f);
                    const uint32 n = std::clamp<uint32>(
                        static_cast<uint32>(
                            std::min(std::ceil(data->TotalArcLength / sampleSpacing) + 1.0f, 4096.0f)),
                        2u, 4096u);
                    frames.clear();
                    Spline::SampleUniform(*data, n, frames);
                    if (frames.empty())
                        return;
                    SplineEmit e{};
                    e.Width = si.Width;
                    e.UnderwaterDepth = si.UnderwaterDepth;
                    e.FlowSpeed = si.FlowSpeed;
                    e.AlbedoCoverage = si.AlbedoCoverage;
                    e.ClipFeather = std::max(si.ClipFeather, 0.0f);
                    e.DepthMeters = si.DepthMeters;
                    e.DepthFeather = si.DepthFeather;
                    e.Color = si.Color;
                    e.ConfineSurface = si.ConfineSurface;
                    e.UnderwaterVolume = si.UnderwaterVolume;
                    e.Flow = si.Flow;
                    e.Clip = si.Clip;
                    e.Albedo = si.Albedo;
                    e.Depth = si.Depth;
                    e.ReverseFlow = si.ReverseFlow;
                    const Mathematics::Matrix4x4 worldMatrix = wt.ToMatrix4x4(wt.GetPosition() - anchorOrigin);
                    e.Samples.reserve(frames.size());
                    for (const Spline::SplineFrame& fr : frames)
                    {
                        SplineSample s{};
                        s.Position = worldMatrix.TransformPoint(fr.Position);
                        const Mathematics::Vector4 worldForward =
                            worldMatrix.Transform(Mathematics::Vector4(fr.Forward, 0.0f));
                        s.TangentXZ = Mathematics::Vector2(worldForward.x, worldForward.z);
                        // A ground tangent at or below this length (a vertical segment) is not normalized.
                        constexpr float32 kMinGroundTangentLength = 1e-4f;
                        const float32 length = s.TangentXZ.Length();
                        if (length > kMinGroundTangentLength)
                            s.TangentXZ = s.TangentXZ / length;
                        e.Samples.push_back(s);
                    }
                    splineInputs.push_back(std::move(e));
        });
    }

    std::vector<OceanRibbonTriangleGPU> ribbonTriangles;
    uint32 ribbonId = 0;
    for (const SplineEmit& e : splineInputs)
    {
        if (e.ConfineSurface)
        {
            oceanClipEnabled = true;
            params.DefaultClippingState = 1.0f;
            waterBodiesConstrainSurface = true;
        }
        OceanRibbonStyle style{};
        style.Width = e.Width;
        style.FlowSpeed = e.FlowSpeed * (e.ReverseFlow ? -1.0f : 1.0f);
        style.Depth = e.DepthMeters;
        style.DepthFeather = e.DepthFeather;
        style.Feather = e.ClipFeather > 0 ? e.ClipFeather : e.Width * 0.1f;
        style.UnderwaterDepth = e.UnderwaterDepth;
        style.DepthSaturation = OceanDepthBandSaturation(params);
        style.Color = ColorLinear(e.Color.r, e.Color.g, e.Color.b, e.AlbedoCoverage);
        style.Flags = (e.Depth ? 1u : 0u) | (e.Flow && oceanFlowEnabled ? 2u : 0u) |
                      ((e.Clip || e.ConfineSurface) && oceanClipEnabled ? 4u : 0u) |
                      (e.Albedo && oceanAlbedoEnabled ? 8u : 0u) | (e.ConfineSurface ? 16u : 0u) |
                      (e.ConfineSurface && e.UnderwaterVolume ? 32u : 0u);
        style.Id = ribbonId++;
        std::vector<OceanRibbonPoint> points;
        for (const auto &v : e.Samples)
            points.push_back({v.Position.x, v.Position.y, v.Position.z, v.TangentXZ.x, v.TangentXZ.y});
        auto triangles = BuildOceanRibbon(points, style);
        ribbonTriangles.insert(ribbonTriangles.end(), triangles.begin(), triangles.end());
    }
    const bool ribbonsChanged = feature.GetSplineRaster().SetTriangles(std::move(ribbonTriangles));
    feature.GetSeabedDepth().SetSplineActive(feature.GetSplineRaster().HasField(0), ribbonsChanged);
    feature.GetFlow().SetSplineActive(feature.GetSplineRaster().HasField(1), ribbonsChanged);
    feature.GetClip().SetSplineActive(feature.GetSplineRaster().HasField(2), ribbonsChanged);
    {
        Mathematics::Vector4 clipBounds;
        const bool hasClipBounds = feature.GetSplineRaster().ClipBoundsXZ(clipBounds[0], clipBounds[1],
                                                                          clipBounds[2], clipBounds[3]);
        feature.GetClip().SetSplineBounds(hasClipBounds, clipBounds[0], clipBounds[1], clipBounds[2],
                                          clipBounds[3]);
    }
    feature.GetAlbedo().SetSplineActive(feature.GetSplineRaster().HasField(3), ribbonsChanged);
    std::vector<OceanRenderFeature::WaterBodyStamp> waterBodyStamps;

    feature.SetWaterBodies(waterBodyBounds, waterBodiesConstrainSurface);
    feature.SetWaterBodyStamps(waterBodyStamps);
    feature.SetWaterBodyPolygons(waterBodyPolygons);

    if (feature.IsSeabedDepthReady() || deterministicCpuOnly)
    {
        if (!savedDepthCacheSources.empty())
        {
            feature.GetSeabedDepth().SetSavedDepthCacheSet(savedDepthCacheSources);
        }
        else
        {
            feature.GetSeabedDepth().ClearSavedDepthCache();
        }

        feature.GetSeabedDepth().SetSeabeds(
            seabeds.empty() ? nullptr : seabeds.data(), static_cast<uint32>(seabeds.size()),
            depthContributors.empty() ? nullptr : depthContributors.data(),
            static_cast<uint32>(depthContributors.size()),
            params.SeaLevel, OceanDepthBandSaturation(params));
    }

    // Tagged flow sources → analytic flow-source rectangles for the flow bake.
    // The entity origin XZ supplies the footprint center. Capped at
    // kMaxOceanFlowSources. Flow-map sources add sampled vector textures in
    // rectangular footprints. Gathered only when the ocean's Flow toggle is on.
    auto& flowSources = inputs.FlowSources;
    auto& flowPolygons = inputs.FlowPolygons;
    auto& flowMapSources = inputs.FlowMapSources;
    auto& flowMapTextureGuids = m_WaterBodyScratch->FlowMapTextureGuids;
    flowMapTextureGuids.clear();
    auto& flowMapCpuTextures = m_WaterBodyScratch->FlowMapCpuTextures;
    flowMapCpuTextures.clear();
    if (oceanFlowEnabled)
    {
        world.Query<ECS::Read<Components::OceanFlowSource>, ECS::Read<Components::WorldTransform>>()
            .Each(
                [&](ECS::EntityHandle, const Components::OceanFlowSource& fs,
                    const Components::WorldTransform& wt)
                {
                    if (fs.ExtentX <= 0.0f || fs.ExtentZ <= 0.0f)
                        return;
                    const Mathematics::Vector3 origin = wt.GetPosition() - anchorOrigin;
                    OceanFlowSourceGPU g{};
                    g.OriginExtent[0] = origin.x;
                    g.OriginExtent[1] = origin.z;
                    g.OriginExtent[2] = fs.ExtentX;
                    g.OriginExtent[3] = fs.ExtentZ;
                    g.FlowVelocity[0] = fs.FlowX;
                    g.FlowVelocity[1] = fs.FlowZ;
                    inputs.AddFlowSource(g);
                });

        world.Query<ECS::Read<Components::OceanFlowMapSource>, ECS::Read<Components::WorldTransform>>()
            .Each(
                [&](ECS::EntityHandle, const Components::OceanFlowMapSource& fs,
                    const Components::WorldTransform& wt)
                {
                    if (fs.ExtentX <= 0.0f || fs.ExtentZ <= 0.0f)
                        return;
                    const GUID flowMapGuid = fs.FlowMap.ToGuid();
                    if (flowMapGuid.IsNull())
                        return;

                    const Mathematics::Vector3 origin = wt.GetPosition() - anchorOrigin;
                    OceanFlowMapSourceGPU g{};
                    g.OriginExtent[0] = origin.x;
                    g.OriginExtent[1] = origin.z;
                    g.OriginExtent[2] = fs.ExtentX;
                    g.OriginExtent[3] = fs.ExtentZ;
                    g.StrengthFeather[0] = fs.Strength;
                    g.StrengthFeather[1] = std::max(fs.Feather, 0.0f);
                    g.StrengthFeather[2] = fs.BiasX;
                    g.StrengthFeather[3] = fs.BiasZ;
                    if (inputs.AddFlowMapSource(g))
                    {
                        flowMapTextureGuids.push_back(flowMapGuid);
                        flowMapCpuTextures.push_back(m_Textures.Find(flowMapGuid));
                    }
                });

        // Water bodies: optional body-wide current.
        for (const WaterBodyEmit& wb : waterBodies)
        {
            if (!wb.Flow)
                continue;
            OceanFlowSourceGPU g{};
            g.OriginExtent[0] = wb.Position.x;
            g.OriginExtent[1] = wb.Position.z;
            g.OriginExtent[2] = wb.HalfExtentXZ.x;
            g.OriginExtent[3] = wb.HalfExtentXZ.y;
            g.FlowVelocity[0] = wb.FlowXZ.x;
            g.FlowVelocity[1] = wb.FlowXZ.y;
            inputs.AddFlowSource(g);
        }

        for (const PolygonBodyEmit& wb : polygonWaterBodies)
        {
            if (!wb.Flow)
                continue;
            inputs.AddFlowPolygon(wb.FlowPolygon);
        }

    }
    if (feature.IsFlowReady() || deterministicCpuOnly)
    {
        feature.GetFlow().SetSources(flowSources.empty() ? nullptr : flowSources.data(),
                                     static_cast<uint32>(flowSources.size()));
        feature.GetFlow().SetPolygonSources(flowPolygons.empty() ? nullptr : flowPolygons.data(),
                                            static_cast<uint32>(flowPolygons.size()));
        auto& flowMapTextures = m_WaterBodyScratch->FlowMapTextures;
        flowMapTextures.clear();
        if (m_RenderServices && m_RenderServices->GetDevice() && feature.IsFlowReady())
        {
            flowMapTextures.reserve(flowMapTextureGuids.size());
            for (const GUID& guid : flowMapTextureGuids)
                flowMapTextures.push_back(m_RenderServices->Textures().GetOrUpload(guid));
        }
        const uint32 flowMapCount = !flowMapTextures.empty()
            ? static_cast<uint32>(std::min(flowMapSources.size(), flowMapTextures.size()))
            : static_cast<uint32>(std::min(flowMapSources.size(), flowMapCpuTextures.size()));
        feature.GetFlow().SetFlowMapSources(
            flowMapSources.empty() ? nullptr : flowMapSources.data(),
            flowMapTextures.empty() ? nullptr : flowMapTextures.data(),
            flowMapCount,
            flowMapCpuTextures.empty() ? nullptr : flowMapCpuTextures.data());
    }

    auto& waveMaskSources = inputs.WaveMaskSources;
    auto& waveMaskPolygons = inputs.WaveMaskPolygons;
    auto& waveMaskTextureSources = inputs.WaveMaskTextureSources;
    auto& waveMaskTextureGuids = m_WaterBodyScratch->WaveMaskTextureGuids;
    waveMaskTextureGuids.clear();
    auto& waveWeightBoxes = m_WaterBodyScratch->WaveWeightBoxes;
    waveWeightBoxes.clear();
    auto& waveWeightPolygons = m_WaterBodyScratch->WaveWeightPolygons;
    waveWeightPolygons.clear();
    auto& waveWeightTextureBoxes = m_WaterBodyScratch->WaveWeightTextureBoxes;
    waveWeightTextureBoxes.clear();

    world.Query<ECS::Read<Components::OceanWaveMaskTextureSource>,
                ECS::Read<Components::WorldTransform>>()
        .Each(
            [&](ECS::EntityHandle, const Components::OceanWaveMaskTextureSource& ms,
                const Components::WorldTransform& wt)
            {
                if (ms.ExtentX <= 0.0f || ms.ExtentZ <= 0.0f)
                    return;
                const GUID maskGuid = ms.WaveMaskMap.ToGuid();
                if (maskGuid.IsNull())
                    return;

                const Mathematics::Vector3 origin = wt.GetPosition() - anchorOrigin;
                OceanWaveMaskTextureSourceGPU g{};
                g.OriginExtent[0] = origin.x;
                g.OriginExtent[1] = origin.z;
                g.OriginExtent[2] = ms.ExtentX;
                g.OriginExtent[3] = ms.ExtentZ;
                g.ScaleBias[0] = ms.WeightScale;
                g.ScaleBias[1] = ms.ChopScale;
                g.ScaleBias[2] = ms.WeightBias;
                g.ScaleBias[3] = ms.ChopBias;
                g.FeatherCoverage[0] = std::max(ms.Feather, 0.0f);
                g.FeatherCoverage[1] = Math::Clamp01(ms.Coverage);
                if (!inputs.AddWaveMaskTextureSource(g))
                    return;

                waveMaskTextureGuids.push_back(maskGuid);
                OceanRenderFeature::WaterBodyWaveTextureBox box{};
                box.CenterX = g.OriginExtent[0];
                box.CenterZ = g.OriginExtent[1];
                box.HalfX = g.OriginExtent[2];
                box.HalfZ = g.OriginExtent[3];
                box.WeightScale = g.ScaleBias[0];
                box.ChopScale = g.ScaleBias[1];
                box.WeightBias = g.ScaleBias[2];
                box.ChopBias = g.ScaleBias[3];
                box.Coverage = g.FeatherCoverage[1];
                box.Feather = g.FeatherCoverage[0];
                box.Texture = m_Textures.Find(maskGuid);
                waveWeightTextureBoxes.push_back(box);
            });

    for (const WaterBodyEmit& wb : waterBodies)
    {
        if (!wb.WaveOverride)
            continue;
        OceanWaveMaskSourceGPU g{};
        g.OriginExtent[0] = wb.Position.x;
        g.OriginExtent[1] = wb.Position.z;
        g.OriginExtent[2] = wb.HalfExtentXZ.x;
        g.OriginExtent[3] = wb.HalfExtentXZ.y;
        g.WaveChopFeather[0] = wb.WaveWeight;
        g.WaveChopFeather[1] = wb.WaveChop;
        g.WaveChopFeather[2] = wb.WaveFeather;
        g.WaveChopFeather[3] = static_cast<float32>(wb.LocalWaveCount);
        std::memcpy(g.LocalWaves, wb.LocalWaves, sizeof(g.LocalWaves));
        g.LocalFFTBlend[0] = wb.LocalFFTBlend;
        g.LocalFFTBlend[1] = static_cast<float32>(wb.LocalFFTStream);
        if (!inputs.AddWaveMaskSource(g))
            continue;

        OceanRenderFeature::WaterBodyWaveBox box{};
        box.CenterX = wb.Position.x;
        box.CenterZ = wb.Position.z;
        box.HalfX = wb.HalfExtentXZ.x;
        box.HalfZ = wb.HalfExtentXZ.y;
        box.Weight = wb.WaveWeight;
        box.Chop = wb.WaveChop;
        box.Feather = wb.WaveFeather;
        box.LocalWaveCount = wb.LocalWaveCount;
        box.LocalAmplitude = wb.LocalWaves[0][0];
        box.LocalWavelength = wb.LocalWaves[0][1];
        box.LocalDirX = wb.LocalWaves[0][2];
        box.LocalDirZ = wb.LocalWaves[0][3];
        box.LocalFFTBlend = wb.LocalFFTBlend;
        box.LocalFFTStream = wb.LocalFFTStream;
        for (uint32 i = 1u; i < std::min(wb.LocalWaveCount, kMaxOceanWaveMaskLocalWaves); ++i)
            box.LocalWaveExtra[i - 1u] = wb.LocalWaves[i];
        waveWeightBoxes.push_back(box);
    }
    for (const PolygonBodyEmit& wb : polygonWaterBodies)
    {
        if (!wb.WaveOverride)
            continue;
        if (!inputs.AddWaveMaskPolygon(wb.WavePolygon))
            continue;

        OceanRenderFeature::WaterBodyWavePolygon poly{};
        poly.PointCount = wb.Query.PointCount;
        poly.Weight = wb.WavePolygon.WaveChop[0];
        poly.Chop = wb.WavePolygon.WaveChop[1];
        poly.Feather = wb.WavePolygon.Meta[1];
        poly.LocalWaveCount = static_cast<uint32>(
            std::clamp(wb.WavePolygon.Meta[2], 0.0f,
                       static_cast<float32>(kMaxOceanWaveMaskLocalWaves)));
        poly.LocalAmplitude = wb.WavePolygon.LocalWaves[0][0];
        poly.LocalWavelength = wb.WavePolygon.LocalWaves[0][1];
        poly.LocalDirX = wb.WavePolygon.LocalWaves[0][2];
        poly.LocalDirZ = wb.WavePolygon.LocalWaves[0][3];
        poly.LocalFFTBlend = wb.WavePolygon.WaveChop[2];
        poly.LocalFFTStream = static_cast<uint32>(
            std::clamp(wb.WavePolygon.WaveChop[3], 0.0f,
                       static_cast<float32>(kMaxOceanLocalFFTStreams - 1u)));
        for (uint32 i = 1u; i < std::min(poly.LocalWaveCount, kMaxOceanWaveMaskLocalWaves); ++i)
            poly.LocalWaveExtra[i - 1u] = wb.WavePolygon.LocalWaves[i];
        const uint32 count = std::min(poly.PointCount, kMaxOceanClipPolygonPoints);
        for (uint32 i = 0; i < count; ++i)
        {
            poly.X[i] = wb.Query.PointsXZ[i].x;
            poly.Z[i] = wb.Query.PointsXZ[i].y;
        }
        waveWeightPolygons.push_back(poly);
    }
    feature.SetWaterBodyWaveOverrides(waveWeightBoxes, waveWeightPolygons,
                                      waveWeightTextureBoxes);
    if (feature.IsWaveMaskReady() && m_RenderServices && m_RenderServices->GetDevice())
    {
        feature.GetWaveMask().SetTime(oceanTime);
        feature.GetWaveMask().SetSources(waveMaskSources.empty() ? nullptr : waveMaskSources.data(),
                                         static_cast<uint32>(waveMaskSources.size()));
        feature.GetWaveMask().SetPolygonSources(waveMaskPolygons.empty() ? nullptr : waveMaskPolygons.data(),
                                                static_cast<uint32>(waveMaskPolygons.size()));
        auto& waveMaskTextures = m_WaterBodyScratch->WaveMaskTextures;
        waveMaskTextures.clear();
        waveMaskTextures.reserve(waveMaskTextureGuids.size());
        for (const GUID& guid : waveMaskTextureGuids)
            waveMaskTextures.push_back(m_RenderServices->Textures().GetOrUpload(guid));
        feature.GetWaveMask().SetTextureSources(
            waveMaskTextureSources.empty() ? nullptr : waveMaskTextureSources.data(),
            waveMaskTextures.empty() ? nullptr : waveMaskTextures.data(),
            static_cast<uint32>(std::min(waveMaskTextureSources.size(), waveMaskTextures.size())));
    }

    // Tagged clip sources → analytic clip rectangles for the clip bake. The entity
    // origin XZ supplies the footprint center. Capped at kMaxOceanClipSources.
    // Gathered only when the ocean's ClipSurface toggle is on.
    auto& clipSources = inputs.ClipSources;
    auto& clipPolygons = inputs.ClipPolygons;
    if (oceanClipEnabled)
    {
        for (const PolygonBodyEmit& wb : polygonWaterBodies)
        {
            if (!wb.ConfineSurface || !wb.Query.Drawn)
                continue;
            inputs.AddClipPolygon(wb.Clip);
        }

        // Water bodies: with DefaultClippingState = 1, these restore water inside
        // each bounded body footprint. A hidden body restores none, so no view draws it.
        for (const WaterBodyEmit& wb : waterBodies)
        {
            if (!wb.ConfineSurface || !wb.Drawn)
                continue;
            OceanClipSourceGPU g{};
            g.OriginExtent[0] = wb.Position.x;
            g.OriginExtent[1] = wb.Position.z;
            g.OriginExtent[2] = wb.HalfExtentXZ.x;
            g.OriginExtent[3] = wb.HalfExtentXZ.y;
            g.ClipState[0] = 0.0f;
            g.ClipState[1] = wb.ClipFeather;
            inputs.AddClipSource(g);
        }

        world.Query<ECS::Read<Components::OceanClipSource>, ECS::Read<Components::WorldTransform>>()
            .Each(
                [&](ECS::EntityHandle, const Components::OceanClipSource& cs,
                    const Components::WorldTransform& wt)
                {
                    if (cs.ExtentX <= 0.0f || cs.ExtentZ <= 0.0f)
                        return;
                    const Mathematics::Vector3 origin = wt.GetPosition() - anchorOrigin;
                    OceanClipSourceGPU g{};
                    g.OriginExtent[0] = origin.x;
                    g.OriginExtent[1] = origin.z;
                    g.OriginExtent[2] = cs.ExtentX;
                    g.OriginExtent[3] = cs.ExtentZ;
                    g.ClipState[0] = cs.ClipState;
                    g.ClipState[1] = std::max(cs.Feather, 0.0f);
                    inputs.AddClipSource(g);
                });

    }
    if (feature.IsClipReady())
    {
        feature.GetClip().SetDefaultClippingState(params.DefaultClippingState);
        feature.GetClip().SetSources(clipSources.empty() ? nullptr : clipSources.data(),
                                     static_cast<uint32>(clipSources.size()));
        feature.GetClip().SetPolygonSources(clipPolygons.empty() ? nullptr : clipPolygons.data(),
                                            static_cast<uint32>(clipPolygons.size()));
    }

    // Tagged albedo sources → analytic albedo rectangles for the albedo bake. The
    // entity origin XZ supplies the footprint center. Capped at
    // kMaxOceanAlbedoSources. Gathered only when the ocean's Albedo toggle is on.
    auto& albedoSources = inputs.AlbedoSources;
    if (oceanAlbedoEnabled)
    {
        world.Query<ECS::Read<Components::OceanAlbedoSource>, ECS::Read<Components::WorldTransform>>()
            .Each(
                [&](ECS::EntityHandle, const Components::OceanAlbedoSource& as,
                    const Components::WorldTransform& wt)
                {
                    if (as.ExtentX <= 0.0f || as.ExtentZ <= 0.0f)
                        return;
                    const Mathematics::Vector3 origin = wt.GetPosition() - anchorOrigin;
                    OceanAlbedoSourceGPU g{};
                    g.OriginExtent[0] = origin.x;
                    g.OriginExtent[1] = origin.z;
                    g.OriginExtent[2] = as.ExtentX;
                    g.OriginExtent[3] = as.ExtentZ;
                    g.Color = ColorLinear(as.Color.r, as.Color.g, as.Color.b, as.Coverage); // alpha = coverage (the colour's own alpha is ignored)
                    inputs.AddAlbedoSource(g);
                });

    }
    if (feature.IsAlbedoReady())
        feature.GetAlbedo().SetSources(albedoSources.empty() ? nullptr : albedoSources.data(),
                                       static_cast<uint32>(albedoSources.size()));

    // Tagged underwater volumes (OceanUnderwaterVolume): axis-aligned boxes that
    // confine the underwater overlay to a bounded water body (Crest volume / fly-
    // through mode). With any volume present the render node's submersion gate
    // switches from the infinite SeaLevel plane to "camera inside a volume". Empty
    // when none are tagged, so the node falls back to the global sea-level test.
    auto& underwaterVolumes = m_WaterBodyScratch->UnderwaterVolumes;
    underwaterVolumes.clear();
    auto& underwaterVolumePolygons = m_WaterBodyScratch->UnderwaterVolumePolygons;
    underwaterVolumePolygons.clear();
    auto& underwaterExclusionVolumes = m_WaterBodyScratch->UnderwaterExclusionVolumes;
    underwaterExclusionVolumes.clear();
    auto& underwaterPortalOccluders = m_WaterBodyScratch->UnderwaterPortalOccluders;
    underwaterPortalOccluders.clear();
    for (const WaterBodyEmit& wb : waterBodies)
    {
        if (!wb.UnderwaterVolume)
            continue;
        OceanRenderFeature::UnderwaterVolumeBox b{};
        const float32 halfDepth = wb.UnderwaterDepth * 0.5f;
        b.Center = Mathematics::Vector3(wb.Position.x, wb.Position.y - halfDepth, wb.Position.z);
        b.HalfExtent = Mathematics::Vector3(wb.HalfExtentXZ.x, halfDepth, wb.HalfExtentXZ.y);
        b.Drawn = wb.Drawn;
        underwaterVolumes.push_back(b);
    }
    for (const PolygonBodyEmit& wb : polygonWaterBodies)
    {
        if (!wb.UnderwaterVolume)
            continue;
        OceanRenderFeature::UnderwaterVolumePolygon p{};
        p.SurfaceY = wb.Center.y;
        p.Depth = wb.UnderwaterDepth;
        p.PointCount = wb.Query.PointCount;
        p.Drawn = wb.Query.Drawn;
        const uint32 count = std::min(p.PointCount, kMaxOceanClipPolygonPoints);
        for (uint32 i = 0; i < count; ++i)
        {
            p.PointsXZ[i].x = wb.Query.PointsXZ[i].x;
            p.PointsXZ[i].y = wb.Query.PointsXZ[i].y;
        }
        underwaterVolumePolygons.push_back(p);
    }

    world.Query<ECS::Read<Components::OceanUnderwaterVolume>, ECS::Read<Components::WorldTransform>>()
        .Each(
            [&](ECS::EntityHandle, const Components::OceanUnderwaterVolume& uv,
                const Components::WorldTransform& wt)
            {
                if (uv.ExtentX <= 0.0f || uv.ExtentY <= 0.0f || uv.ExtentZ <= 0.0f)
                    return;
                OceanRenderFeature::UnderwaterVolumeBox b{};
                b.Center = wt.GetPosition() - anchorOrigin;
                b.HalfExtent.x = uv.ExtentX;
                b.HalfExtent.y = uv.ExtentY;
                b.HalfExtent.z = uv.ExtentZ;
                underwaterVolumes.push_back(b);
            });
    world.Query<ECS::Read<Components::OceanUnderwaterExclusionVolume>,
                ECS::Read<Components::WorldTransform>>()
        .Each(
            [&](ECS::EntityHandle, const Components::OceanUnderwaterExclusionVolume& uv,
                const Components::WorldTransform& wt)
            {
                if (uv.ExtentX <= 0.0f || uv.ExtentY <= 0.0f || uv.ExtentZ <= 0.0f)
                    return;
                OceanRenderFeature::UnderwaterVolumeBox b{};
                b.Center = wt.GetPosition() - anchorOrigin;
                b.HalfExtent.x = uv.ExtentX;
                b.HalfExtent.y = uv.ExtentY;
                b.HalfExtent.z = uv.ExtentZ;
                underwaterExclusionVolumes.push_back(b);
            });
    world.Query<ECS::Read<Components::OceanUnderwaterPortalOccluder>,
                ECS::Read<Components::WorldTransform>>()
        .Each(
            [&](ECS::EntityHandle, const Components::OceanUnderwaterPortalOccluder& uv,
                const Components::WorldTransform& wt)
            {
                if (uv.ExtentX <= 0.0f || uv.ExtentY <= 0.0f || uv.ExtentZ <= 0.0f)
                    return;
                OceanRenderFeature::UnderwaterVolumeBox b{};
                b.Center = wt.GetPosition() - anchorOrigin;
                b.HalfExtent.x = uv.ExtentX;
                b.HalfExtent.y = uv.ExtentY;
                b.HalfExtent.z = uv.ExtentZ;
                underwaterPortalOccluders.push_back(b);
            });
    feature.SetUnderwaterVolumes(underwaterVolumes);
    feature.SetUnderwaterVolumePolygons(underwaterVolumePolygons);
    feature.SetUnderwaterExclusionVolumes(underwaterExclusionVolumes);
    feature.SetUnderwaterPortalOccluders(underwaterPortalOccluders);
    // With a confined surface or bounded volumes the water is not everywhere under its level (the underwater pass tests
    // the volumes then, SampleViewSubmersion), and the light buffer holds one level for the world: no filter.
    // A headless world draws nothing, so its sea filters no light.
    const bool filtersLight = m_RenderServices != nullptr && found && !waterBodiesConstrainSurface &&
                              !feature.HasUnderwaterVolumes();
    if (filtersLight)
        SubmitWaterLight(*m_RenderServices, world.GetWorldId(), materialBaseSurface, params.SeaLevel,
                         underwaterExclusionVolumes, anchorOrigin);
    const ColorLinear& taken = materialBaseSurface.UnderwaterLightAttenuation;
    const bool extraDryBoxes = filtersLight && std::max({taken.r, taken.g, taken.b}) > 0.0f &&
                               underwaterExclusionVolumes.size() > Engine::Renderer::kMaxWaterLightDryBoxes;
    if (extraDryBoxes && !m_ReportedExtraDryBoxes)
        Logger::Log::Warning("Ocean: the world has {} underwater exclusion volumes and the light under water counts the "
                             "first {}; the rooms of the others are lit as if water filled them. Put one volume around "
                             "rooms that touch, or remove volumes until {} are left",
                             underwaterExclusionVolumes.size(), Engine::Renderer::kMaxWaterLightDryBoxes,
                             Engine::Renderer::kMaxWaterLightDryBoxes);
    m_ReportedExtraDryBoxes = extraDryBoxes;

    // Tagged wave impulses → per-frame impulse list for the dynamic-wave sim.
    // The entity origin XZ supplies the impact center. Capped at
    // kMaxOceanWaveImpulses. Gathered only when the DynamicWaves toggle is on.
    auto& impulses = inputs.DynamicWaveImpulses;
    uint32 bodyPushes = 0u;
    if (oceanDynWavesEnabled && oceanDeltaTime > 1e-6f)
    {
        world.Query<ECS::Read<Components::OceanWaveImpulse>, ECS::Read<Components::WorldTransform>>()
            .Each(
                [&](ECS::EntityHandle, const Components::OceanWaveImpulse& imp,
                    const Components::WorldTransform& wt)
                {
                    if (imp.Radius <= 0.0f)
                        return;
                    const Mathematics::Vector3 origin = wt.GetPosition() - anchorOrigin;
                    OceanWaveImpulseGPU g{};
                    g.CenterRadiusAmp[0] = origin.x;
                    g.CenterRadiusAmp[1] = origin.z;
                    g.CenterRadiusAmp[2] = imp.Radius;
                    g.CenterRadiusAmp[3] = imp.Amplitude;
                    inputs.AddDynamicWaveImpulse(g);
                });

        // Interaction wakes/splashes: bodies tagged OceanWaterInteraction inject a
        // velocity-scaled impulse as they move (the reference's
        // SphereWaterInteraction), so boats/objects leave wakes automatically and
        // vertical entry/exit can splash. Speed is derived from the world-position
        // delta vs last frame (no physics dependency — works for kinematic and
        // simulated bodies). A still body injects nothing.
        if (deltaTime > 1e-4f)
        {
            const size_t otherImpulses = impulses.size();
            world.Query<ECS::Read<Components::OceanWaterInteraction>,
                        ECS::Read<Components::WorldTransform>>()
                .Each(
                    [&](ECS::EntityHandle entity, const Components::OceanWaterInteraction& inter,
                        const Components::WorldTransform& wt)
                    {
                        const Mathematics::Vector3 position = wt.GetPosition() - anchorOrigin;
                        // Read the previous position BEFORE the update: an insert can
                        // move the entries and make the pointer invalid.
                        const InteractionPosition* prev = m_PrevInteractionPositions.Find(entity);
                        const bool havePrev = prev != nullptr;
                        const Mathematics::Vector3 prevPosition =
                            havePrev ? OceanPointInAnchor(prev->Position, prev->Anchor, anchor) : position;
                        m_PrevInteractionPositions.InsertOrAssign(entity, InteractionPosition{position, anchor});

                        if (inter.Radius <= 0.0f || !havePrev)
                            return;
                        const Mathematics::Vector3 travel = position - prevPosition;
                        const float32 travelDistance = travel.Length();
                        if (inter.TeleportDistance > 0.0f &&
                            travelDistance > inter.TeleportDistance)
                            return;

                        Mathematics::Vector3 velocity = travel / deltaTime;
                        const Mathematics::WorldPosition interactionPoint = OceanAnchorPointToWorld(anchor, position);
                        const OceanSurfaceSample surfaceSample = feature.SampleSurfaceForRendering(interactionPoint);
                        if (inter.FlowRelativeVelocity)
                        {
                            const OceanCurrentSample current = feature.SampleFlow(interactionPoint);
                            if (current.Valid)
                            {
                                velocity.x -= current.FlowX;
                                velocity.z -= current.FlowZ;
                            }
                        }
                        if (surfaceSample.Valid && inter.WaveMotionCompensation > 0.0f)
                        {
                            const float32 compensation =
                                Math::Clamp01(inter.WaveMotionCompensation);
                            velocity = velocity - surfaceSample.VelocityWS * compensation;
                        }
                        const float32 speed = velocity.Length();
                        const float32 speedClamp = std::max(inter.SpeedClamp, 0.0f);
                        if (speedClamp > 0.0f && speed > speedClamp)
                        {
                            const float32 scale = speedClamp / std::max(speed, 1e-5f);
                            velocity = velocity * scale;
                        }
                        const float32 horizontalSpeed = Mathematics::GroundPoint(velocity).Length();
                        const float32 verticalSpeed = velocity.y;
                        float32 amplitude = 0.0f;
                        if (horizontalSpeed >= inter.MinSpeed)
                            amplitude -= horizontalSpeed * inter.Strength;
                        if (std::abs(verticalSpeed) >= inter.MinVerticalSpeed)
                            amplitude += verticalSpeed * inter.VerticalStrength;
                        if (surfaceSample.Valid && inter.LargeWaveBoost > 0.0f)
                        {
                            const float32 ambientWave = std::abs(surfaceSample.DisplacementWS[1]);
                            amplitude *= 1.0f + inter.LargeWaveBoost *
                                std::min(ambientWave / std::max(inter.Radius, 0.1f), 2.0f);
                        }
                        const float32 maxAmplitude = std::max(inter.MaxAmplitude, 0.0f);
                        amplitude = std::clamp(amplitude, -maxAmplitude, maxAmplitude);
                        if (std::abs(amplitude) <= 1e-5f)
                            return;
                        // The push belongs to one pass over the footprint, so a frame gives the part of it that the
                        // body crosses in that frame. The sum then does not depend on the frame rate.
                        amplitude *= std::min(1.0f, velocity.Length() * deltaTime / (2.0f * inter.Radius));
                        const uint32 pathSteps = std::clamp(inter.DebugSubsteps, 1u, 4u);
                        const uint32 spheres = std::clamp(inter.NestedSphereCount, 1u, 3u);
                        const float32 radiusScale = std::clamp(inter.NestedRadiusScale, 0.1f, 1.0f);
                        const float32 weightScale = Math::Clamp01(inter.NestedWeight);
                        for (uint32 pathStep = 0u; pathStep < pathSteps; ++pathStep)
                        {
                            const float32 t = static_cast<float32>(pathStep + 1u) /
                                              static_cast<float32>(pathSteps);
                            // The impulse center on the ground: X in .x and Z in .y.
                            const Mathematics::Vector2 centerXZ = Mathematics::GroundPoint(prevPosition) +
                                                                  Mathematics::GroundPoint(travel) * t +
                                                                  Mathematics::GroundPoint(velocity) * inter.VelocityLead;
                            float32 radius = inter.Radius;
                            float32 weight = 1.0f;
                            for (uint32 sphere = 0u; sphere < spheres; ++sphere)
                            {
                                OceanWaveImpulseGPU g{};
                                g.CenterRadiusAmp[0] = centerXZ.x;
                                g.CenterRadiusAmp[1] = centerXZ.y;
                                g.CenterRadiusAmp[2] = radius;
                                g.CenterRadiusAmp[3] = amplitude * weight /
                                                       static_cast<float32>(pathSteps);
                                if (!inputs.AddDynamicWaveImpulse(g))
                                    return;
                                radius *= radiusScale;
                                weight *= weightScale;
                            }
                        }
                    });
            bodyPushes = static_cast<uint32>(impulses.size() - otherImpulses);
        }
    }

    // Store the authored toggles on the feature so the contributor can gate
    // binding + the per-draw availability flags.
    feature.SetFlowEnabled(oceanFlowEnabled);
    feature.SetDynWavesEnabled(oceanDynWavesEnabled);
    feature.SetClipEnabled(oceanClipEnabled);
    feature.SetAlbedoEnabled(oceanAlbedoEnabled);

    // Resolve optional texture overrides (GUID -> GPU, cached by RenderServices), classified before upload.
    // Empty slots clear the handles so the shader can use its procedural fallbacks. On headless hosts or
    // render services with no device, there is no texture service, and the feature's handles stay empty.
    if (m_RenderServices && m_RenderServices->GetDevice())
    {
        m_RenderServices->Textures().DeclareTextureClassification(
            oceanNormalTextureGuid, TextureColorSpace::Linear, TextureCookUsage::Normal);
        m_RenderServices->Textures().DeclareTextureClassification(
            oceanFoamTextureGuid, TextureColorSpace::Linear, TextureCookUsage::Mask);
        feature.SetUserNormalTexture(oceanNormalTextureGuid.IsNull()
                                         ? Rendering::TextureHandle{}
                                         : m_RenderServices->Textures().GetOrUpload(oceanNormalTextureGuid));
        feature.SetUserFoamTexture(oceanFoamTextureGuid.IsNull()
                                       ? Rendering::TextureHandle{}
                                       : m_RenderServices->Textures().GetOrUpload(oceanFoamTextureGuid));
        feature.SetUserCausticsTexture(oceanCausticsTextureGuid.IsNull()
                                           ? Rendering::TextureHandle{}
                                           : m_RenderServices->Textures().GetOrUpload(oceanCausticsTextureGuid));
    }

    // Cascade LOD-count limit from the renderer (clamps the surface's snapped-
    // cascade sampling down, trimming fill). Clamped to the engine ceiling; 0 =
    // no limit (use each sim's full layer count). Only set when a renderer exists.
    if (haveRenderer)
    {
        uint32 lodLimit = renderer.LodCount;
        if (lodLimit > kMaxOceanLodCascades)
            lodLimit = kMaxOceanLodCascades;
        // MaxScale caps the coarsest cascade: with LOD 0 = MinScale, layer L spans
        // MinScale*2^L, so trim the layer count to keep the coarsest <= MaxScale.
        const float minScale = (renderer.MinScale > 0.0f) ? renderer.MinScale : 64.0f;
        if (renderer.MaxScale > minScale)
        {
            uint32 lodFromMax = 1;
            while (lodFromMax < kMaxOceanLodCascades &&
                   minScale * static_cast<float>(1u << lodFromMax) <= renderer.MaxScale)
                ++lodFromMax;
            if (lodFromMax < lodLimit)
                lodLimit = lodFromMax;
        }
        feature.SetLodCountLimit(lodLimit);
        // Cascade scale (MinScale -> finest cascade extent) + texel resolution
        // (LodDataResolution) + grid density. Applied once per frame by
        // OceanRenderFeature::ApplyCascadeConfig.
        const uint32 ringCellsPerTile = ResolveOceanRingCellsPerTile(
            renderer.GeometryUpSampleFactor, renderer.GeometryDownSampleFactor);
        params.RingCellsPerTile = static_cast<float32>(ringCellsPerTile);
        feature.SetCascadeBaseScale(renderer.MinScale);
        feature.SetCascadeResolution(renderer.LodDataResolution);
        feature.SetRingCellsPerTile(ringCellsPerTile);
        feature.SetCombineEnabled(renderer.CombineCascade);
        OceanRasterDepthCaptureSettings rasterSettings{};
        rasterSettings.Enabled = renderer.RasterDepthCapture;
        rasterSettings.Resolution = renderer.RasterDepthResolution;
        rasterSettings.CaptureLayers = renderer.RasterDepthCaptureLayers;
        rasterSettings.SizeX = renderer.RasterDepthCaptureSizeX;
        rasterSettings.SizeZ = renderer.RasterDepthCaptureSizeZ;
        rasterSettings.TopPadding = renderer.RasterDepthCaptureTopPadding;
        rasterSettings.DeepWaterDepth = renderer.RasterDepthCaptureDeepWaterDepth;
        feature.SetRasterDepthCaptureSettings(rasterSettings);
    }
    else
    {
        feature.SetLodCountLimit(0);
        feature.SetCascadeBaseScale(0.0f);
        feature.SetCascadeResolution(0u);
        params.RingCellsPerTile = static_cast<float32>(kDefaultOceanRingCellsPerTile);
        feature.SetRingCellsPerTile(0u);
        feature.SetCombineEnabled(false);
        feature.SetRasterDepthCaptureSettings({});
    }

    if (found)
    {
        Components::OceanWaveSpectrum spec{};
        Components::OceanWaveSpectrum assetSpec{};
        const bool haveSpec = haveRenderer &&
                              TryLoadOceanWaveSpectrumAsset(m_Spectra, renderer.SpectrumAsset, assetSpec);
        if (haveSpec)
        {
            spec = assetSpec;
            if (m_PresetAsset && selected.HasPresetBinding)
                m_PresetAsset->Apply(
                    "Spectrum", ECS::GetComponentTypeId<Components::OceanWaveSpectrum>(),
                    &spec, sizeof(spec), PresetOverridesOf(world, selected.Entity));
        }
        // Of two seas that are on, the first one gives the surface (FindSea) and the waves. While only its surface is
        // off, the waves are still its own.
        Components::OneOfMany waves(world);
        world.Query<ECS::Read<Components::OceanWaveSpectrum>,
                    ECS::Optional<Components::OceanPresetBinding>,
                    ECS::Optional<Components::OceanWaterBody>,
                    ECS::Optional<Components::OceanPolygonWaterBody>>()
            .Each(
            [&](ECS::EntityHandle entity, const Components::OceanWaveSpectrum& authoredSpectrum,
                const Components::OceanPresetBinding* presetBinding,
                const Components::OceanWaterBody* body, const Components::OceanPolygonWaterBody* polygon)
            {
                if (haveSpec || (body && resolveWaterBody(*body, presetBinding).UseLocalSpectrum) ||
                    (polygon && resolveWaterBody(*polygon, presetBinding).UseLocalSpectrum))
                    return;
                if (!waves.Offer(entity))
                    return;
                spec = authoredSpectrum;
                if (m_PresetAsset && presetBinding &&
                    presetBinding->Preset.ToGuid() == m_LastPresetAssetGuid)
                {
                    m_PresetAsset->Apply(
                        "Spectrum", ECS::GetComponentTypeId<Components::OceanWaveSpectrum>(),
                        &spec, sizeof(spec), presetBinding->Overrides);
                }
            });

        // The shared spectrum takes the global wind at the sea surface. The view and local Wind Volumes do not change it.
        const WaveWind wind = HorizontalWind(windField.SampleGlobalMean(seaOrigin));
        const float windSpeed = wind.Speed;
        const float windRadians = wind.Radians;
        feature.GetSprayGPU().SetSettings(materialBaseSurface, windSpeed, Mathematics::ToDegrees(windRadians));
        const float turbulence = spec.Turbulence;
        const float gravityMultiplier =
            (haveRenderer && renderer.GravityMultiplier > 0.0f) ? renderer.GravityMultiplier : 1.0f;

        BuildGerstnerWaves(spec, wind, params);

        // FFT cascade count gates surface sampling. A 0 count means the FFT failed
        // to initialize (or an old scene explicitly selected Gerstner), so the
        // surface and queries use the analytic set above.
        const bool fftRequested =
            params.WaveMode == static_cast<uint32>(Components::OceanWaveMode::FFT);
        const bool fftActive = fftRequested && feature.IsFFTReady();
        params.FFTCascadeCount = fftActive ? kOceanFFTCascades : 0u;

        // Shape FFT wave-shape controls (surface-side; applied to the sampled FFT
        // displacement by OceanShapeDisplacement in the vertex + macro-normal paths).
        params.Weight = spec.Weight;
        params.MaxHorizontalDisplacement = spec.MaxHorizontalDisplacement;
        params.MaxVerticalDisplacement = spec.MaxVerticalDisplacement;
        params.RespectShallowAttenuation = spec.RespectShallowWaterAttenuation;
        feature.SetParams(params);
        feature.SetUnderwaterSettings(uwSettings);

        // FFT spectrum params (the reference parity). Gravity-scale is folded into time.
        OceanFFTParamsGPU fft{};
        fft.Resolution = kOceanFFTResolution;
        fft.CascadeCount = kOceanFFTCascades;
        fft.Gravity = 9.81f * gravityMultiplier;
        fft.Time = oceanTime * spec.GravityScale; // the reference scales sim time by gravityScale
        fft.WindSpeed = windSpeed;
        fft.WindDirX = std::cos(windRadians);
        fft.WindDirZ = std::sin(windRadians);
        fft.Turbulence = turbulence;
        fft.Chop = spec.Chop;
        fft.Multiplier = spec.Multiplier;
        fft.Period = spec.LoopPeriod;
        FillSpectrumLUT(spec.Multiplier, spec.SpectrumPower, fft.SpectrumPower);
        FillOctaveArray(spec.ChopScales, fft.ChopScales, 1.0f);
        FillOctaveArray(spec.GravityScales, fft.GravityScales, 1.0f);
        uint32 disableMask = 0u;
        for (uint32 i = 0; i < kOceanSpectrumOctaves; ++i)
            if (spec.OctaveDisabled[i])
                disableMask |= (1u << i);
        fft.OctaveDisableMask = disableMask;

        // Re-init the H0 spectrum only when a spectrum-affecting input changes.
        // The per-octave arrays + disable mask + the gravity multiplier feed the
        // init pass, so a change to any of them must re-bake H0.
        const bool octaveDirty =
            std::memcmp(spec.SpectrumPower, m_LastSpectrumPower, sizeof(m_LastSpectrumPower)) != 0 ||
            std::memcmp(spec.ChopScales, m_LastChopScales, sizeof(m_LastChopScales)) != 0 ||
            std::memcmp(spec.GravityScales, m_LastGravityScales, sizeof(m_LastGravityScales)) != 0 ||
            disableMask != m_LastOctaveDisableMask;
        const bool dirty = !m_HaveLastSpectrum ||
                           windSpeed != m_LastWindSpeed ||
                           windRadians != m_LastWindRadians ||
                           turbulence != m_LastTurbulence ||
                           spec.Multiplier != m_LastMultiplier ||
                           spec.LoopPeriod != m_LastPeriod ||
                           gravityMultiplier != m_LastGravityMultiplier ||
                           octaveDirty;
        m_HaveLastSpectrum = true;
        m_LastWindSpeed = windSpeed;
        m_LastWindRadians = windRadians;
        m_LastTurbulence = turbulence;
        m_LastMultiplier = spec.Multiplier;
        m_LastPeriod = spec.LoopPeriod;
        m_LastGravityMultiplier = gravityMultiplier;
        std::memcpy(m_LastSpectrumPower, spec.SpectrumPower, sizeof(m_LastSpectrumPower));
        std::memcpy(m_LastChopScales, spec.ChopScales, sizeof(m_LastChopScales));
        std::memcpy(m_LastGravityScales, spec.GravityScales, sizeof(m_LastGravityScales));
        m_LastOctaveDisableMask = disableMask;

        feature.SetFFTParams(fft, dirty);
        if (feature.IsCombineReady())
            feature.GetCombineSim().SetFrameInputs(feature.GetDisplacementTexture(),
                                                    feature.GetDisplacementSampler(),
                                                    params.FFTCascadeCount);
        collisionProvider.SetExpectedSpectrumHash(
            OceanFFTCollisionAsset::ComputeSpectrumHash(fft));

        const uint32 localStreamCount = fftActive ? selectedLocalFftCount : 0u;
        for (uint32 stream = 0u; stream < localStreamCount; ++stream)
        {
            const auto& local = localFftCandidates[stream].Spectrum;
            const auto& localFftSpectrum = local.Profile;
            OceanFFTParamsGPU localFft{};
            localFft.Resolution = kOceanFFTResolution;
            localFft.CascadeCount = kOceanFFTCascades;
            const float localGravityScale = localFftSpectrum.GravityScale;
            localFft.Gravity = 9.81f * localGravityScale;
            localFft.Time = oceanTime * localGravityScale;
            const float localWindSpeed = local.Wind.Speed;
            const float localWindRadians = local.Wind.Radians;
            const float localTurbulence = localFftSpectrum.Turbulence;
            localFft.WindSpeed = localWindSpeed;
            localFft.WindDirX = std::cos(localWindRadians);
            localFft.WindDirZ = std::sin(localWindRadians);
            localFft.Turbulence = localTurbulence;
            localFft.Chop = localFftSpectrum.Chop;
            localFft.Multiplier = localFftSpectrum.Multiplier;
            localFft.Period = localFftSpectrum.LoopPeriod;
            FillSpectrumLUT(localFftSpectrum.Multiplier, localFftSpectrum.SpectrumPower,
                            localFft.SpectrumPower);
            FillOctaveArray(localFftSpectrum.ChopScales, localFft.ChopScales, 1.0f);
            FillOctaveArray(localFftSpectrum.GravityScales, localFft.GravityScales, 1.0f);
            uint32 localDisableMask = 0u;
            for (uint32 i = 0; i < kOceanSpectrumOctaves; ++i)
                if (localFftSpectrum.OctaveDisabled[i])
                    localDisableMask |= (1u << i);
            localFft.OctaveDisableMask = localDisableMask;

            const bool localOctaveDirty =
                std::memcmp(localFftSpectrum.SpectrumPower, m_LastLocalSpectrumPower[stream],
                            sizeof(m_LastLocalSpectrumPower[stream])) != 0 ||
                std::memcmp(localFftSpectrum.ChopScales, m_LastLocalChopScales[stream],
                            sizeof(m_LastLocalChopScales[stream])) != 0 ||
                std::memcmp(localFftSpectrum.GravityScales, m_LastLocalGravityScales[stream],
                            sizeof(m_LastLocalGravityScales[stream])) != 0 ||
                localDisableMask != m_LastLocalOctaveDisableMask[stream];
            const bool localDirty = !m_HaveLastLocalSpectrum[stream] ||
                                    localWindSpeed != m_LastLocalWindSpeed[stream] ||
                                    localWindRadians != m_LastLocalWindRadians[stream] ||
                                    localTurbulence != m_LastLocalTurbulence[stream] ||
                                    localFftSpectrum.Multiplier != m_LastLocalMultiplier[stream] ||
                                    localFftSpectrum.LoopPeriod != m_LastLocalPeriod[stream] ||
                                    localGravityScale != m_LastLocalGravityScale[stream] ||
                                    localOctaveDirty;
            m_HaveLastLocalSpectrum[stream] = true;
            m_LastLocalWindSpeed[stream] = localWindSpeed;
            m_LastLocalWindRadians[stream] = localWindRadians;
            m_LastLocalTurbulence[stream] = localTurbulence;
            m_LastLocalMultiplier[stream] = localFftSpectrum.Multiplier;
            m_LastLocalPeriod[stream] = localFftSpectrum.LoopPeriod;
            m_LastLocalGravityScale[stream] = localGravityScale;
            std::memcpy(m_LastLocalSpectrumPower[stream], localFftSpectrum.SpectrumPower,
                        sizeof(m_LastLocalSpectrumPower[stream]));
            std::memcpy(m_LastLocalChopScales[stream], localFftSpectrum.ChopScales,
                        sizeof(m_LastLocalChopScales[stream]));
            std::memcpy(m_LastLocalGravityScales[stream], localFftSpectrum.GravityScales,
                        sizeof(m_LastLocalGravityScales[stream]));
            m_LastLocalOctaveDisableMask[stream] = localDisableMask;

            feature.SetLocalFFTParams(stream, localFft, localDirty, true);
        }
        for (uint32 stream = localStreamCount; stream < kMaxOceanLocalFFTStreams; ++stream)
            feature.SetLocalFFTParams(stream, OceanFFTParamsGPU{}, false, false);

        // Foam sim inputs: the FFT displacement (Jacobian source) + foam controls
        // + this tick's dt. The node flips the ping-pong + snaps to the camera at
        // schedule time; this only supplies the per-frame scalars.
        if (feature.IsFoamReady())
        {
            if (foamSettings)
                feature.GetFoamSim().ConfigureSimulation(
                    foamSettings->Foam.SimulationFrequency,
                    foamSettings->Foam.MaximumSubsteps);
            else
                feature.GetFoamSim().ClearSimulationConfiguration();
            feature.GetFoamSim().SetAuthoredSources(
                inputs.FoamInputs.empty() ? nullptr : inputs.FoamInputs.data(),
                static_cast<uint32>(inputs.FoamInputs.size()));
            const float foamWindSpeed = windSpeed * 0.08f;
            const float32 foamFadeRate = foamSettings
                                             ? foamSettings->Foam.FadeRate
                                             : params.FoamFadeRate;
            const float32 foamCoverage = foamSettings
                                             ? foamSettings->Foam.WaveCoverage
                                             : params.WaveFoamCoverage;
            const float32 foamStrength = foamSettings
                                             ? foamSettings->Foam.WaveStrength
                                             : params.WaveFoamStrength;
            feature.GetFoamSim().SetFrameInputs(
                feature.GetDisplacementTexture(), feature.GetDisplacementSampler(),
                params.FFTCascadeCount, foamFadeRate, foamCoverage,
                foamStrength, oceanDeltaTime,
                params.Weight, params.MaxHorizontalDisplacement,
                params.MaxVerticalDisplacement, params.RespectShallowAttenuation,
                params.SubSurfaceDepthMax,
                fft.WindDirX * foamWindSpeed,
                fft.WindDirZ * foamWindSpeed);

            // Shoreline foam: feed the seabed depth cascade (the foam cascade's
            // resolution, LOD count and base scale; the foam sim reads it with its
            // own write layout on the frames it steps). Any active depth content
            // may drive it: saved caches, analytic seabeds, spline bands, or
            // dynamic contributors.
            const bool haveSeabed =
                feature.IsSeabedDepthReady() && feature.GetSeabedDepth().HasSeabeds();
            feature.GetFoamSim().SetShorelineInputs(
                feature.GetSeabedDepthTexture(), feature.GetSeabedDepthSampler(),
                params.ShorelineFoamMaxDepth,
                foamSettings ? foamSettings->Foam.ShorelineStrength
                             : params.ShorelineFoamStrength,
                haveSeabed);

            // Flow advection: feed the flow cascade (the foam cascade's resolution,
            // LOD count and base scale; read with the foam write layout). Gated
            // on the Flow toggle + a flow source being present this frame, so the
            // foam advects only where the user placed a current.
            const bool haveFlow =
                feature.IsFlowReady() && oceanFlowEnabled && feature.GetFlow().HasSources();
            feature.GetFoamSim().SetFlowInputs(feature.GetFlowTexture(),
                                               feature.GetFlowSampler(),
                                               foamSettings
                                                   ? foamSettings->Foam.FlowAdvection
                                                   : 1.0f,
                                               haveFlow);
        }

        // Dynamic-wave sim inputs: this frame's impulse list + the sim scalars +
        // dt. The node flips the ping-pong + snaps to the camera at schedule time;
        // this only supplies the per-frame data. Fed whenever the sim is ready and
        // the toggle is on (existing ripples keep propagating + decaying even on a
        // frame with no new impulse).
        if (feature.IsDynWavesReady() && oceanDynWavesEnabled)
        {
            constexpr float kDynWaveSpeed = 4.0f; // authored speed knob (CFL-clamped per LOD)
            constexpr float kDynDamping = 0.2f;   // per-second velocity damping
            const bool haveSeabed =
                feature.IsSeabedDepthReady() && feature.GetSeabedDepth().HasSeabeds();
            feature.GetDynWaves().SetShallowWaterInputs(
                feature.GetSeabedDepthTexture(), feature.GetSeabedDepthSampler(), haveSeabed);
            if (dynamicSettings)
            {
                const auto& settings = dynamicSettings->DynamicWaves;
                feature.GetDynWaves().ConfigureSimulation(
                    settings.SimulationFrequency, settings.MaximumSubsteps,
                    settings.Damping, settings.CourantNumber,
                    settings.Gravity * (haveRenderer ? renderer.GravityMultiplier : 1.0f),
                    settings.ShallowAttenuation, settings.HorizontalDisplacement,
                    settings.DisplacementClamp, settings.MinimumCascade,
                    settings.MaximumCascade);
                params.DynWavesHorizontalDisplacement = settings.HorizontalDisplacement;
                params.DynWavesDisplacementClamp = settings.DisplacementClamp;
            }
            else
            {
                feature.GetDynWaves().ClearSimulationConfiguration();
                params.DynWavesHorizontalDisplacement = 0.0f;
                params.DynWavesDisplacementClamp = 4.0f;
            }
            feature.GetDynWaves().SetFrameInputs(
                impulses.empty() ? nullptr : impulses.data(), static_cast<uint32>(impulses.size()),
                kDynWaveSpeed, kDynDamping, oceanDeltaTime, bodyPushes, anchor);
        }

        // Advanced settings above can affect visible dynamic displacement after
        // the initial spectrum upload. Publish the final parameter block once
        // more so rendering and CPU collision consume identical values.
        feature.SetParams(params);
    }

    inputs.FinalizeCounts();
    inputStats.UnderwaterVolumes = static_cast<uint32>(underwaterVolumes.size());
    inputStats.UnderwaterVolumePolygons = static_cast<uint32>(underwaterVolumePolygons.size());
    inputStats.UnderwaterExclusionVolumes = static_cast<uint32>(underwaterExclusionVolumes.size());
    inputStats.WaterBodyBoxes = static_cast<uint32>(waterBodyBounds.size());
    inputStats.WaterBodyPolygons = static_cast<uint32>(waterBodyPolygons.size());
    inputStats.WaterBodyStamps = static_cast<uint32>(waterBodyStamps.size());
    inputStats.SplineInputs = static_cast<uint32>(splineInputs.size());
    inputStats.RibbonTriangles = static_cast<uint32>(feature.GetSplineRaster().GetTriangleCount());
    inputStats.AssetRequests = m_Presets.TakeRequestCount() + m_Settings.TakeRequestCount() +
                               m_DepthCaches.TakeRequestCount() + m_Collisions.TakeRequestCount() +
                               m_Textures.TakeRequestCount() + m_Spectra.TakeRequestCount();
    inputStats.AssetLoadsInFlight = m_Presets.GetLoadsInFlight() + m_Settings.GetLoadsInFlight() +
                                    m_DepthCaches.GetLoadsInFlight() + m_Collisions.GetLoadsInFlight() +
                                    m_Textures.GetLoadsInFlight() + m_Spectra.GetLoadsInFlight();
    inputStats.AssetChangeLocks = m_Presets.TakeChangeLockCount() + m_Settings.TakeChangeLockCount() +
                                  m_DepthCaches.TakeChangeLockCount() + m_Collisions.TakeChangeLockCount() +
                                  m_Textures.TakeChangeLockCount() + m_Spectra.TakeChangeLockCount();
    feature.SetInputStats(inputStats);
    if (!found)
    {
        for (uint32 stream = 0u; stream < kMaxOceanLocalFFTStreams; ++stream)
            feature.SetLocalFFTParams(stream, OceanFFTParamsGPU{}, false, false);
        feature.SetPlanarReflectionScale(0.5f);
        feature.SetParams(OceanParamsGPU{});
        m_PrevInteractionPositions.Clear();
        // The asset caches keep the assets of the last water, for their release hold or while the ocean is only
        // switched off; nothing else holds them. The update after a switch-on takes them again from the caches.
        m_Inputs.Clear();
        m_PresetAsset.reset();
        m_CollisionAsset.reset();
        collisionProvider.SetBakedFFTAsset(nullptr);
        feature.GetSeabedDepth().ClearSavedDepthCache();
        m_HoldsAssets = true;
    }
    // The water shadow field keeps what it reads around the eye, so each view that can run it declares that square to
    // the sun cascades' caster cull before the views fit. A headless host has no views and no shadow maps.
    if (m_RenderServices)
    {
        feature.GetShadows().DeclareReaderSquares(
            m_RenderServices->GetFeature<Engine::Renderer::ShadowMapRenderFeature>(),
            m_RenderServices->Views().GetViews(), params.SeaLevel, found);
    }
    feature.SetHasOcean(found);
    feature.PublishDepthClaim();
    feature.ProcessQueuedSurfaceQueries();
}

} // namespace GameEngine::Ocean
