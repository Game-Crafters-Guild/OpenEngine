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
#include "Ocean/OceanWaterMaterial.h"

#include "Assets/AssetManager.h"
#include "Assets/TextureAsset.h"
#include "Assets/TextureCook.h"
#include "Components/Name.h"
#include "Components/Rendering/Ocean.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/LightPhotometry.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "Engine/Rendering/RenderServices.h"
#include "AssetCore/GUID.h"
#include "Mathematics/HalfFloat.h"
#include "Spline/SplineData.h"
#include "Spline/SplineEvaluator.h"
#include "Spline/SplineTypes.h"
#include "SplineECS/SplineService.h"

#include "ECS/ECS.h"
#include "ECS/Components.h"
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

float SrgbChannelToLinear(float value)
{
    value = Math::Clamp01(value);
    if (value <= 0.04045f)
        return value / 12.92f;
    return std::pow((value + 0.055f) / 1.055f, 2.4f);
}

// Ocean seconds per world second of this frame; zero while the engine clock stands still.
float32 OceanTimeRate(const OceanTimeSample& clock, float32 engineDeltaTime)
{
    return engineDeltaTime > 0.0f ? ClampNonNegativeFinite(clock.DeltaTime / engineDeltaTime)
                                  : 0.0f;
}

float ReadTextureChannel01(const TextureAsset& texture, size_t pixelIndex, uint32 channel,
                           uint32 bytesPerChannel, bool decodeSrgb)
{
    const uint32 channels = texture.GetChannels();
    if (channels == 0u || channel >= channels)
        return 1.0f;

    const uint8* pixels = texture.GetPixelData();
    if (!pixels)
        return 1.0f;

    const size_t channelIndex = pixelIndex * channels + channel;
    float value = 1.0f;
    if (bytesPerChannel == 1u)
    {
        value = static_cast<float>(pixels[channelIndex]) / 255.0f;
    }
    else if (bytesPerChannel == 2u)
    {
        const auto* halfs = reinterpret_cast<const uint16*>(pixels);
        value = Mathematics::HalfToFloat(halfs[channelIndex]);
    }
    else if (bytesPerChannel == 4u)
    {
        const auto* floats = reinterpret_cast<const float*>(pixels);
        value = floats[channelIndex];
    }

    if (decodeSrgb && channel < 3u)
        value = SrgbChannelToLinear(value);
    return value;
}

OceanCpuTextureRG MakeOceanCpuTextureRG(const TextureAsset& texture)
{
    OceanCpuTextureRG out{};
    const uint32 width = texture.GetWidth();
    const uint32 height = texture.GetHeight();
    const uint32 channels = texture.GetChannels();
    const uint8* pixels = texture.GetPixelData();
    if (!pixels || width == 0u || height == 0u || channels == 0u)
        return out;

    const uint64 texelCount = static_cast<uint64>(width) * height;
    const uint64 minBytes = texelCount * channels;
    if (texture.GetDataSize() < minBytes)
        return out;
    const uint32 bytesPerChannel =
        static_cast<uint32>(std::max<uint64>(1u, texture.GetDataSize() / minBytes));
    if (bytesPerChannel != 1u && bytesPerChannel != 2u && bytesPerChannel != 4u)
        return out;

    out.Width = width;
    out.Height = height;
    out.RG.resize(static_cast<size_t>(texelCount) * 2u);

    const bool decodeSrgb = texture.GetColorSpace() == TextureColorSpace::SRGB &&
                            bytesPerChannel == 1u;
    for (uint64 i = 0u; i < texelCount; ++i)
    {
        out.RG[static_cast<size_t>(i) * 2u + 0u] =
            ReadTextureChannel01(texture, static_cast<size_t>(i), 0u, bytesPerChannel,
                                 decodeSrgb);
        out.RG[static_cast<size_t>(i) * 2u + 1u] =
            ReadTextureChannel01(texture, static_cast<size_t>(i), 1u, bytesPerChannel,
                                 decodeSrgb);
    }
    return out;
}

// Empty while the texture loads and after a failed load.
OceanCpuTextureRG LoadOceanCpuTextureRG(OceanAssetCache<TextureAsset>& textures, const GUID& guid)
{
    const std::shared_ptr<const TextureAsset> texture = textures.Find(guid);
    return texture ? MakeOceanCpuTextureRG(*texture) : OceanCpuTextureRG{};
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
    return outside.x * outside.x + outside.y * outside.y;
}

// The squared distance on the ground from `point` to the rectangle at `center` with half extents `half`.
// Each vector holds X in .x and Z in .y.
float DistanceSquaredToCenteredRectXZ(const Mathematics::Vector2& point, const Mathematics::Vector2& center,
                                      const Mathematics::Vector2& half)
{
    const Mathematics::Vector2 outside(std::max(std::abs(point.x - center.x) - std::max(half.x, 0.0f), 0.0f),
                                       std::max(std::abs(point.y - center.y) - std::max(half.y, 0.0f), 0.0f));
    return outside.x * outside.x + outside.y * outside.y;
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

// Build the analytic Gerstner wave set from the resolved wind spectrum. This is
// intentionally kept alongside the FFT path: it is the deterministic CPU/query
// fallback when FFT data is not ready and the runtime surface fallback when the
// device cannot initialize the FFT chain. Wavelengths are distributed
// geometrically and total steepness is normalized to avoid self-intersection.
void BuildGerstnerWaves(const Components::OceanWaveSpectrum& spec, OceanParamsGPU& out)
{
    constexpr uint32 numWaves = 12; // <= kMaxGerstnerWaves
    const float maxWL = (spec.MaxWavelength > 1.0f) ? spec.MaxWavelength : 250.0f;
    const float minWL = maxWL / 64.0f;
    const float windRad = Mathematics::ToRadians(spec.WindDirectionDegrees);
    const float windSpeed = ClampNonNegativeFinite(spec.WindSpeed);
    const float windScale = windSpeed * windSpeed * 0.022f * spec.AmplitudeScale;
    const float spread = std::max(spec.DirectionalSpread, 0.0f);

    for (uint32 i = 0; i < numWaves; ++i)
    {
        const float t = (numWaves > 1)
                            ? static_cast<float>(i) / static_cast<float>(numWaves - 1)
                            : 0.0f;
        const float wl = minWL * std::pow(maxWL / minWL, t);
        const float amp = windScale * std::pow(wl / maxWL, 0.9f);
        const float angOffset = (Hash01(i * 7u + 3u) - 0.5f) * spread * 2.0f;
        const float a = windRad + angOffset;
        const float k = 2.0f * std::numbers::pi_v<float> / wl;
        float steep = 0.75f /
                      (k * std::max(amp, 1e-3f) * static_cast<float>(numWaves));
        steep = std::min(steep, 1.0f);

        GerstnerWave& w = out.Waves[i];
        w.DirectionX = std::cos(a);
        w.DirectionZ = std::sin(a);
        w.Amplitude = std::max(amp, 0.0f);
        w.Wavelength = std::max(wl, 0.1f);
        w.Steepness = steep;
        w.Speed = 1.0f;
    }
    out.GerstnerWaveCount = numWaves;
}

uint32 BuildWaterBodySpectrumWavePacket(const Components::OceanWaveSpectrum& spec,
                                        Mathematics::Vector4 outWaves[kMaxOceanWaveMaskLocalWaves])
{
    for (uint32 i = 0u; i < kMaxOceanWaveMaskLocalWaves; ++i)
        WriteLocalWaveSlot(outWaves[i], 0.0f, 12.0f, 0.0f);

    struct GeneratedWave
    {
        float32 Amplitude = 0.0f;
        float32 Wavelength = 12.0f;
        // The unit direction of travel on the ground: X in .x, Z in .y.
        Mathematics::Vector2 Direction = Mathematics::Vector2(1.0f, 0.0f);
    };

    constexpr uint32 kGeneratedCount = 12u;
    GeneratedWave generated[kGeneratedCount]{};
    const float32 maxWavelength = (spec.MaxWavelength > 1.0f) ? spec.MaxWavelength : 250.0f;
    const float32 minWavelength = maxWavelength / 64.0f;
    const float32 windRadians = Mathematics::ToRadians(spec.WindDirectionDegrees);
    const float32 windSpeed = ClampNonNegativeFinite(spec.WindSpeed);
    const float32 windScale = windSpeed * windSpeed * 0.022f * spec.AmplitudeScale;
    const float32 spread = (spec.DirectionalSpread < 0.0f) ? 0.0f : spec.DirectionalSpread;

    for (uint32 i = 0u; i < kGeneratedCount; ++i)
    {
        const float32 t = static_cast<float32>(i) / static_cast<float32>(kGeneratedCount - 1u);
        const float32 wavelength = minWavelength * std::pow(maxWavelength / minWavelength, t);
        const float32 amplitude = windScale * std::pow(wavelength / maxWavelength, 0.9f);
        const float32 angleOffset = (Hash01(i * 7u + 3u) - 0.5f) * spread * 2.0f;
        const float32 angle = windRadians + angleOffset;
        generated[i].Amplitude = std::max(amplitude, 0.0f);
        generated[i].Wavelength = std::max(wavelength, 0.1f);
        generated[i].Direction = Mathematics::Vector2(std::cos(angle), std::sin(angle));
    }

    // The local packet is intentionally small, so take the dominant long-wave end
    // of the generated spectrum. These are the bands a bounded water body can most
    // visibly differentiate without a full independent FFT cascade.
    const uint32 count = std::min(kGeneratedCount, kMaxOceanWaveMaskLocalWaves);
    const uint32 first = kGeneratedCount - count;
    for (uint32 i = 0u; i < count; ++i)
    {
        const GeneratedWave& wave = generated[first + i];
        outWaves[i][0] = wave.Amplitude;
        outWaves[i][1] = wave.Wavelength;
        outWaves[i][2] = wave.Direction.x;
        outWaves[i][3] = wave.Direction.y;
    }
    return count;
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

bool OceanWaveSpectrumEquivalent(const Components::OceanWaveSpectrum& a,
                                 const Components::OceanWaveSpectrum& b)
{
    return a.WindSpeed == b.WindSpeed &&
           a.WindDirectionDegrees == b.WindDirectionDegrees &&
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
    bool useLocalSpectrum, const Components::OceanWaveSpectrum* localSpectrum,
    float32& weight, float32& chop, uint32& localWaveCount,
    Mathematics::Vector4 outWaves[kMaxOceanWaveMaskLocalWaves])
{
    if (!useLocalSpectrum || !localSpectrum)
        return false;

    weight = std::max(localSpectrum->Weight, 0.0f);
    chop = std::max(localSpectrum->Chop, 0.0f);
    localWaveCount = BuildWaterBodySpectrumWavePacket(*localSpectrum, outWaves);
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

} // anonymous namespace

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

OceanExtractionSystem::OceanExtractionSystem(Engine::Renderer::RenderServices* renderServices)
    : m_RenderServices(renderServices)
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
    auto material = BuildOceanWaterMaterial(surface);
    material.EntityIndex = entity.Index;
    material.Priority = priority;
    const GUID textures[] = {surface.FoamTexture.ToGuid(), surface.NormalTexture.ToGuid()};
    // Render services with no device have no texture service: the material keeps its no-texture slots.
    for (uint32 i = 0; i < 2; ++i)
        if (!textures[i].IsNull() && m_RenderServices->GetDevice())
        {
            m_RenderServices->Textures().DeclareTextureClassification(
                textures[i], TextureColorSpace::Linear,
                i == 0 ? TextureCookUsage::Mask : TextureCookUsage::Normal);
            const auto texture = m_RenderServices->Textures().GetOrUpload(textures[i]);
            if (texture.IsValid())
                (i == 0 ? material.FoamTexture : material.NormalTexture) =
                    m_RenderServices->Textures().GetBindlessIndex(texture);
        }
    materials.push_back(material);
    m_WaterMaterialOwners.push_back(entity);
    return &materials.back();
}

void OceanExtractionSystem::Update(ECS::World& world, float32 deltaTime)
{
    if (!m_RenderServices)
        return;

    // The clock runs with no water, so the ocean time is correct on the frame water appears.
    m_Time += deltaTime;
    // Without water (HasOceanWater) the frame does no ocean work. The frame the water goes runs the
    // body once with found == false: it clears HasOcean, the parameters and the depth claim.
    const bool hasWater = HasOceanWater(world);
    if (!hasWater && !m_HoldsWater)
        return;
    m_HoldsWater = hasWater;

    auto& feature = m_RenderServices->EnsureFeature<OceanRenderFeature>();
    m_PresetOverrideValidator.Validate(world);
    // Every record below holds X and Z relative to the anchor origin and a world Y.
    const OceanAnchor anchor = ResolveOceanAnchor(m_RenderServices->Views());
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

    // Renderer-level config (quality tier, global wind, gravity multiplier, LOD
    // budget). Optional — when absent the tier defaults to High and the spectrum's
    // own wind is used. One per scene; the first switched-on one wins.
    Components::OceanRenderer renderer{};
    ECS::EntityHandle rendererPresetEntity{};
    GUID presetGuid = GUID::Null();
    bool haveRenderer = false;
    bool haveRendererPresetBinding = false;
    world.Query<ECS::Read<Components::OceanRenderer>,
                ECS::Optional<Components::OceanPresetBinding>>()
        .Each(
            [&](ECS::EntityHandle entity, const Components::OceanRenderer& r,
                const Components::OceanPresetBinding* presetBinding)
            {
                if (haveRenderer)
                    return;
                haveRenderer = true;
                renderer = r;
                if (presetBinding)
                {
                    rendererPresetEntity = entity;
                    presetGuid = presetBinding->Preset.ToGuid();
                    haveRendererPresetBinding = true;
                }
            });
    m_Presets.TakeChanges(deltaTime);
    m_Settings.TakeChanges(deltaTime);
    m_DepthCaches.TakeChanges(deltaTime);
    m_Collisions.TakeChanges(deltaTime);
    m_Textures.TakeChanges(deltaTime);
    m_Spectra.TakeChanges(deltaTime);
    m_LastPresetAssetGuid = presetGuid;
    m_PresetAsset = m_Presets.Find(presetGuid);
    if (m_PresetAsset && haveRendererPresetBinding)
    {
        m_PresetAsset->Apply("Renderer", ECS::GetComponentTypeId<Components::OceanRenderer>(),
                             &renderer, sizeof(renderer),
                             PresetOverridesOf(world, rendererPresetEntity));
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
    const DepthCacheStreamCamera depthCacheStreamCamera =
        ResolveDepthCacheStreamCamera(m_RenderServices, anchor);
    const uint32 maxActiveDepthCaches = haveRenderer ? renderer.MaxActiveDepthCaches : 0u;
    inputStats.SavedDepthCacheBudget = maxActiveDepthCaches;
    OceanTimeSample oceanClock{};
    if (!haveRenderer || renderer.TimeProvider == Components::OceanTimeProviderMode::Default)
    {
        oceanClock = m_DefaultTimeProvider.Sample(m_Time, deltaTime);
    }
    else if (renderer.TimeProvider == Components::OceanTimeProviderMode::NetworkOffset)
    {
        m_NetworkTimeProvider.SetNetworkOffset(renderer.NetworkTimeOffset);
        m_NetworkTimeProvider.SetRate(renderer.NetworkTimeRate);
        oceanClock = m_NetworkTimeProvider.Sample(m_Time, deltaTime);
    }
    else if (renderer.TimeProvider == Components::OceanTimeProviderMode::Timeline)
    {
        m_TimelineTimeProvider.SetTimelineTime(renderer.TimelineTime,
                                               renderer.TimelinePlaying,
                                               renderer.TimelinePlaybackRate);
        oceanClock = m_TimelineTimeProvider.Sample(m_Time, deltaTime);
    }
    else
    {
        m_CustomTimeProvider.SetScale(renderer.TimeScale);
        m_CustomTimeProvider.SetOffset(renderer.TimeOffset);
        const bool paused = renderer.TimeProvider == Components::OceanTimeProviderMode::Paused;
        m_CustomTimeProvider.SetFixedTime(paused || renderer.UseFixedTime,
                                          paused ? renderer.PausedTime : renderer.FixedTime);
        oceanClock = m_CustomTimeProvider.Sample(m_Time, deltaTime);
    }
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
    collisionProvider.SetTimeRate(OceanTimeRate(oceanClock, deltaTime));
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
    std::vector<Components::OceanWaveSpectrum>& localFftSpectra = m_LocalFftSpectra;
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
        Components::OceanWaveSpectrum LocalSpectrum{};
        bool ConfineSurface = false;
        bool Drawn = true;
        bool UnderwaterVolume = false;
        bool Flow = false;
        bool WaveOverride = false;
    };
    std::vector<WaterBodyEmit> waterBodies;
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
        Components::OceanWaveSpectrum LocalSpectrum{};
        bool ConfineSurface = false;
        bool UnderwaterVolume = false;
        bool Flow = false;
        bool WaveOverride = false;
    };
    std::vector<PolygonBodyEmit> polygonWaterBodies;
    auto& savedDepthCacheSources = inputs.SavedDepthCaches;
    struct DepthCacheCandidate
    {
        GUID Asset{};
        float DistanceSq = 0.0f;
        uint32 Priority = 0u;
        uint32 Order = 0u;
    };
    std::vector<DepthCacheCandidate> savedDepthCacheCandidates;
    world.Query<ECS::Read<Components::OceanSurface>,
                ECS::Optional<Components::OceanPresetBinding>,
                ECS::Optional<Components::Transform>,
                ECS::Optional<Components::WorldTransform>>()
        .Each(
        [&](ECS::EntityHandle, const Components::OceanSurface& authoredOcean,
            const Components::OceanPresetBinding* presetBinding,
            const Components::Transform* transform,
            const Components::WorldTransform* worldTransform)
        {
            Components::OceanSurface ocean = authoredOcean;
            if (m_PresetAsset && presetBinding &&
                presetBinding->Preset.ToGuid() == m_LastPresetAssetGuid)
            {
                m_PresetAsset->Apply(
                    "Surface", ECS::GetComponentTypeId<Components::OceanSurface>(),
                    &ocean, sizeof(ocean), presetBinding->Overrides);
            }
            // While HasOceanWater is false (the renderers are off), a surface is not water.
            if (found || !hasWater)
                return;
            found = true;
            materialBaseSurface = ocean;
            params.SeaLevel = ResolveOceanSeaLevel(ocean, transform, worldTransform);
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
                Components::OceanWaterBody wb = authoredWaterBody;
                if (m_PresetAsset && presetBinding &&
                    presetBinding->Preset.ToGuid() == m_LastPresetAssetGuid)
                {
                    m_PresetAsset->Apply(
                        "WaterBody", ECS::GetComponentTypeId<Components::OceanWaterBody>(),
                        &wb, sizeof(wb), presetBinding->Overrides);
                }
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
                const bool localSpectrumApplied = TryApplyLocalSpectrumWaveOverride(
                    wb.UseLocalSpectrum || haveSpectrumAsset, resolvedSpectrum, e.WaveWeight, e.WaveChop,
                    e.LocalWaveCount, e.LocalWaves);
                if (localSpectrumApplied && resolvedSpectrum)
                {
                    e.LocalSpectrumApplied = true;
                    e.LocalSpectrum = *resolvedSpectrum;
                }
                e.ConfineSurface = wb.ConfineSurface;
                e.UnderwaterVolume = wb.UnderwaterVolume && e.UnderwaterDepth > 0.0f;
                e.Flow = wb.Flow;
                e.WaveOverride = wb.WaveOverride || localSpectrumApplied;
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
                Components::OceanPolygonWaterBody wb = authoredWaterBody;
                if (m_PresetAsset && presetBinding &&
                    presetBinding->Preset.ToGuid() == m_LastPresetAssetGuid)
                {
                    m_PresetAsset->Apply(
                        "WaterBody",
                        ECS::GetComponentTypeId<Components::OceanPolygonWaterBody>(),
                        &wb, sizeof(wb), presetBinding->Overrides);
                }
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
                const bool localSpectrumApplied = TryApplyLocalSpectrumWaveOverride(
                    wb.UseLocalSpectrum || haveSpectrumAsset, resolvedSpectrum, localWeight, localChop,
                    localWaveCount, e.WavePolygon.LocalWaves);
                e.WavePolygon.WaveChop[0] = localWeight;
                e.WavePolygon.WaveChop[1] = localChop;
                if (localSpectrumApplied && resolvedSpectrum)
                {
                    e.LocalSpectrumApplied = true;
                    e.LocalSpectrum = *resolvedSpectrum;
                }
                e.WavePolygon.Meta[2] = static_cast<float32>(localWaveCount);
                e.ConfineSurface = wb.ConfineSurface;
                e.UnderwaterVolume = wb.UnderwaterVolume && e.UnderwaterDepth > 0.0f;
                e.Flow = wb.Flow;
                e.WaveOverride = wb.WaveOverride || localSpectrumApplied;
                polygonWaterBodies.push_back(e);
                if (e.ConfineSurface)
                {
                    oceanClipEnabled = true;
                    params.DefaultClippingState = 1.0f;
                }
                if (e.Flow)
                    oceanFlowEnabled = true;
            });

    struct LocalFftCandidate
    {
        Components::OceanWaveSpectrum Spectrum{};
        float DistanceSq = 0.0f;
        uint32 Order = 0u;
        uint32 Stream = kMaxOceanLocalFFTStreams;
    };
    std::vector<LocalFftCandidate> localFftCandidates;
    localFftCandidates.reserve(waterBodies.size() + polygonWaterBodies.size());
    auto submitLocalFftCandidate =
        [&](const Components::OceanWaveSpectrum& spectrum, float distanceSq, uint32 order)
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
    std::stable_sort(
        localFftCandidates.begin(), localFftCandidates.end(),
        [](const LocalFftCandidate& a, const LocalFftCandidate& b)
        {
            if (a.DistanceSq < b.DistanceSq)
                return true;
            if (a.DistanceSq > b.DistanceSq)
                return false;
            return a.Order < b.Order;
        });

    localFftSpectra.clear();
    const uint32 selectedLocalFftCount =
        std::min<uint32>(static_cast<uint32>(localFftCandidates.size()),
                         kMaxOceanLocalFFTStreams);
    for (uint32 stream = 0u; stream < selectedLocalFftCount; ++stream)
    {
        localFftCandidates[stream].Stream = stream;
        localFftSpectra.push_back(localFftCandidates[stream].Spectrum);
    }

    auto resolveLocalFftStream = [&](const Components::OceanWaveSpectrum& spectrum) -> uint32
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

    std::vector<OceanRenderFeature::WaterBodyBox> waterBodyBounds;
    std::vector<OceanRenderFeature::WaterBodyPolygon> waterBodyPolygons;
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

    // Main directional light → sun direction (toward the sun) + colour, so the
    // surface shader can do sun-driven subsurface scattering.
    {
        bool foundSun = false;
        world.Query<ECS::Read<Components::Light>, ECS::Read<Components::WorldTransform>>()
            .Each(
                [&](ECS::EntityHandle, const Components::Light& light,
                    const Components::WorldTransform& wt)
                {
                    if (foundSun || !light.CastsLight ||
                        light.Type != Components::LightType::Directional)
                        return;
                    foundSun = true;
                    // Shine is +Z (col2). OceanParams wants surface-to-sun,
                    // the opposite of travel direction.
                    const Mathematics::Vector3 toSun = Mathematics::Vector3(wt.Basis[2]) * -1.0f;
                    float32 len = std::sqrt(toSun.x * toSun.x + toSun.y * toSun.y + toSun.z * toSun.z);
                    if (len < 1e-6f)
                        len = 1.0f;
                    params.SunDirection[0] = toSun.x / len;
                    params.SunDirection[1] = toSun.y / len;
                    params.SunDirection[2] = toSun.z / len;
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
        std::stable_sort(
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
    feature.SetTypedInputPackets(typedInputPackets);
    inputStats.TypedInputs = static_cast<uint32>(typedInputPackets.size());
    for (const OceanInputDrawPacket& packet : typedInputPackets)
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
                        const float length =
                            std::sqrt(s.TangentXZ.x * s.TangentXZ.x + s.TangentXZ.y * s.TangentXZ.y);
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


    if (feature.IsSeabedDepthReady())
    {
        if (!savedDepthCacheSources.empty())
        {
            feature.GetSeabedDepth().SetSavedDepthCacheSet(savedDepthCacheSources);
        }
        else
            feature.GetSeabedDepth().ClearSavedDepthCache();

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
    std::vector<GUID> flowMapTextureGuids;
    std::vector<OceanCpuTextureRG> flowMapCpuTextures;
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
                        flowMapCpuTextures.push_back(LoadOceanCpuTextureRG(m_Textures, flowMapGuid));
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
    if (feature.IsFlowReady())
    {
        feature.GetFlow().SetSources(flowSources.empty() ? nullptr : flowSources.data(),
                                     static_cast<uint32>(flowSources.size()));
        feature.GetFlow().SetPolygonSources(flowPolygons.empty() ? nullptr : flowPolygons.data(),
                                            static_cast<uint32>(flowPolygons.size()));
        std::vector<Rendering::TextureHandle> flowMapTextures;
        flowMapTextures.reserve(flowMapTextureGuids.size());
        for (const GUID& guid : flowMapTextureGuids)
            flowMapTextures.push_back(m_RenderServices->Textures().GetOrUpload(guid));
        feature.GetFlow().SetFlowMapSources(
            flowMapSources.empty() ? nullptr : flowMapSources.data(),
            flowMapTextures.empty() ? nullptr : flowMapTextures.data(),
            static_cast<uint32>(std::min(flowMapSources.size(), flowMapTextures.size())),
            flowMapCpuTextures.empty() ? nullptr : flowMapCpuTextures.data());
    }

    auto& waveMaskSources = inputs.WaveMaskSources;
    auto& waveMaskPolygons = inputs.WaveMaskPolygons;
    auto& waveMaskTextureSources = inputs.WaveMaskTextureSources;
    std::vector<GUID> waveMaskTextureGuids;
    std::vector<OceanRenderFeature::WaterBodyWaveBox> waveWeightBoxes;
    std::vector<OceanRenderFeature::WaterBodyWavePolygon> waveWeightPolygons;
    std::vector<OceanRenderFeature::WaterBodyWaveTextureBox> waveWeightTextureBoxes;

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
                box.Texture = LoadOceanCpuTextureRG(m_Textures, maskGuid);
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
    if (feature.IsWaveMaskReady())
    {
        feature.GetWaveMask().SetTime(oceanTime);
        feature.GetWaveMask().SetSources(waveMaskSources.empty() ? nullptr : waveMaskSources.data(),
                                         static_cast<uint32>(waveMaskSources.size()));
        feature.GetWaveMask().SetPolygonSources(waveMaskPolygons.empty() ? nullptr : waveMaskPolygons.data(),
                                                static_cast<uint32>(waveMaskPolygons.size()));
        std::vector<Rendering::TextureHandle> waveMaskTextures;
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
    std::vector<OceanRenderFeature::UnderwaterVolumeBox> underwaterVolumes;
    std::vector<OceanRenderFeature::UnderwaterVolumePolygon> underwaterVolumePolygons;
    std::vector<OceanRenderFeature::UnderwaterVolumeBox> underwaterExclusionVolumes;
    std::vector<OceanRenderFeature::UnderwaterVolumeBox> underwaterPortalOccluders;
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

    // Tagged wave impulses → per-frame impulse list for the dynamic-wave sim.
    // The entity origin XZ supplies the impact center. Capped at
    // kMaxOceanWaveImpulses. Gathered only when the DynamicWaves toggle is on.
    auto& impulses = inputs.DynamicWaveImpulses;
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
                        const float32 travelDistance =
                            std::sqrt(travel.x * travel.x + travel.y * travel.y + travel.z * travel.z);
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
                        const float32 speed =
                            std::sqrt(velocity.x * velocity.x + velocity.y * velocity.y +
                                      velocity.z * velocity.z);
                        const float32 speedClamp = std::max(inter.SpeedClamp, 0.0f);
                        if (speedClamp > 0.0f && speed > speedClamp)
                        {
                            const float32 scale = speedClamp / std::max(speed, 1e-5f);
                            velocity = velocity * scale;
                        }
                        const float32 horizontalSpeed =
                            std::sqrt(velocity.x * velocity.x + velocity.z * velocity.z);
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
        }
    }

    // Store the authored toggles on the feature so the contributor can gate
    // binding + the per-draw availability flags.
    feature.SetFlowEnabled(oceanFlowEnabled);
    feature.SetDynWavesEnabled(oceanDynWavesEnabled);
    feature.SetClipEnabled(oceanClipEnabled);
    feature.SetAlbedoEnabled(oceanAlbedoEnabled);

    // Resolve optional texture overrides (GUID -> GPU, cached by RenderServices), classified before upload.
    // Empty slots clear the handles so the shader can use its procedural fallbacks. With no device, the render
    // services have no texture service, and the feature's handles stay empty.
    if (m_RenderServices->GetDevice())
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
        bool haveSpec = haveRenderer &&
                        TryLoadOceanWaveSpectrumAsset(m_Spectra, renderer.SpectrumAsset, assetSpec);
        if (haveSpec)
        {
            spec = assetSpec;
            if (m_PresetAsset && haveRendererPresetBinding)
                m_PresetAsset->Apply(
                    "Spectrum", ECS::GetComponentTypeId<Components::OceanWaveSpectrum>(),
                    &spec, sizeof(spec), PresetOverridesOf(world, rendererPresetEntity));
        }
        world.Query<ECS::Read<Components::OceanWaveSpectrum>,
                    ECS::Optional<Components::OceanPresetBinding>>()
            .Each(
            [&](ECS::EntityHandle, const Components::OceanWaveSpectrum& authoredSpectrum,
                const Components::OceanPresetBinding* presetBinding)
            {
                if (haveSpec)
                    return;
                haveSpec = true;
                spec = authoredSpectrum;
                if (m_PresetAsset && presetBinding &&
                    presetBinding->Preset.ToGuid() == m_LastPresetAssetGuid)
                {
                    m_PresetAsset->Apply(
                        "Spectrum", ECS::GetComponentTypeId<Components::OceanWaveSpectrum>(),
                        &spec, sizeof(spec), presetBinding->Overrides);
                }
            });

        // Global wind: when an OceanRenderer is present it owns wind, including
        // GlobalWindSpeed == 0 for a flat calm sea. Build both representations from
        // the same resolved spectrum so fallback rendering and CPU queries retain
        // the authored phase/amplitude contract.
        if (haveRenderer)
        {
            spec.WindSpeed = ClampNonNegativeFinite(renderer.GlobalWindSpeed);
            spec.WindDirectionDegrees = renderer.GlobalWindDirection;
            spec.Turbulence = renderer.GlobalWindTurbulence;
        }
        else
        {
            spec.WindSpeed = ClampNonNegativeFinite(spec.WindSpeed);
        }
        const float windSpeed = ClampNonNegativeFinite(spec.WindSpeed);
        const float windDirectionDegrees = spec.WindDirectionDegrees;
        feature.GetSprayGPU().SetSettings(materialBaseSurface, windSpeed, windDirectionDegrees);
        const float turbulence = spec.Turbulence;
        const float gravityMultiplier =
            (haveRenderer && renderer.GravityMultiplier > 0.0f) ? renderer.GravityMultiplier : 1.0f;

        BuildGerstnerWaves(spec, params);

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
        const float windRadians = Mathematics::ToRadians(windDirectionDegrees);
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
                           windDirectionDegrees != m_LastWindDirectionDegrees ||
                           turbulence != m_LastTurbulence ||
                           spec.Multiplier != m_LastMultiplier ||
                           spec.LoopPeriod != m_LastPeriod ||
                           gravityMultiplier != m_LastGravityMultiplier ||
                           octaveDirty;
        m_HaveLastSpectrum = true;
        m_LastWindSpeed = windSpeed;
        m_LastWindDirectionDegrees = windDirectionDegrees;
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

        const uint32 localStreamCount = fftActive
            ? std::min<uint32>(static_cast<uint32>(localFftSpectra.size()),
                               kMaxOceanLocalFFTStreams)
            : 0u;
        for (uint32 stream = 0u; stream < localStreamCount; ++stream)
        {
            const Components::OceanWaveSpectrum& localFftSpectrum = localFftSpectra[stream];
            OceanFFTParamsGPU localFft{};
            localFft.Resolution = kOceanFFTResolution;
            localFft.CascadeCount = kOceanFFTCascades;
            const float localGravityScale = localFftSpectrum.GravityScale;
            localFft.Gravity = 9.81f * localGravityScale;
            localFft.Time = oceanTime * localGravityScale;
            const float localWindSpeed = ClampNonNegativeFinite(localFftSpectrum.WindSpeed);
            const float localWindDirectionDegrees = localFftSpectrum.WindDirectionDegrees;
            const float localTurbulence = localFftSpectrum.Turbulence;
            localFft.WindSpeed = localWindSpeed;
            const float localWindRadians = Mathematics::ToRadians(localWindDirectionDegrees);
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
                                    localWindDirectionDegrees != m_LastLocalWindDirectionDegrees[stream] ||
                                    localTurbulence != m_LastLocalTurbulence[stream] ||
                                    localFftSpectrum.Multiplier != m_LastLocalMultiplier[stream] ||
                                    localFftSpectrum.LoopPeriod != m_LastLocalPeriod[stream] ||
                                    localGravityScale != m_LastLocalGravityScale[stream] ||
                                    localOctaveDirty;
            m_HaveLastLocalSpectrum[stream] = true;
            m_LastLocalWindSpeed[stream] = localWindSpeed;
            m_LastLocalWindDirectionDegrees[stream] = localWindDirectionDegrees;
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
                std::cos(windRadians) * foamWindSpeed,
                std::sin(windRadians) * foamWindSpeed);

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
                kDynWaveSpeed, kDynDamping, oceanDeltaTime);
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
    }
    feature.SetHasOcean(found);
    feature.PublishDepthClaim();
    feature.ProcessQueuedSurfaceQueries();
}

} // namespace GameEngine::Ocean
