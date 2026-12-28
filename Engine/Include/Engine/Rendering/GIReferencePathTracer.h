#pragma once

#include "Engine/Rendering/ConfirmTokenPool.h"
#include "Engine/Rendering/DDGISceneService.h"
#include "Engine/Rendering/IRenderFeature.h"
#include "Engine/Rendering/MaterialRegistryStamp.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Engine/Rendering/TlasInstanceUploadRing.h"
#include "Mathematics/Vector3.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/Handle.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Core/RenderGraph/RGReadbackRing.h"
#include "Types/Color.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::Rendering
{
class GPUScene;
class IDevice;
class MeshGPURegistry;
struct ShaderMeta;
namespace RenderGraph
{
class RGFrame;
}
}  // namespace GameEngine::Rendering

namespace GameEngine::Engine::Renderer
{

class DDGIMaterialMapAtlas;
class DDGISkinnedGeometry;
class MaterialSystem;
class RenderServices;
struct ExtractedLight;

/// Evaluation mode for the reference path tracer compute kernel.
enum class GIReferenceMode : uint32_t
{
    /// Outgoing surface radiance L_out (direct analytic NEE, emissive, and multi-bounce indirect).
    Full = 0u,
    /// Incoming indirect diffuse irradiance E_indirect at the primary surface hit.
    IndirectDiffuse = 1u,
    /// Incoming irradiance at explicit world-space air probe points.
    AirPoints = 2u,
};

/// One world-space air point evaluated in AirPoints mode or alongside an image session.
struct GIReferenceAirPoint
{
    Mathematics::Vector3 Position{0.0f, 0.0f, 0.0f};
    Mathematics::Vector3 Normal{0.0f, 1.0f, 0.0f};
    /// When true, samples uniformly over the full sphere and returns spherical mean irradiance (PI * mean L).
    bool FullSphere = false;
};

/// Configuration snapshot for one progressive reference path-tracing session.
struct GIReferenceSessionConfig
{
    GIReferenceMode Mode = GIReferenceMode::Full;
    uint64_t WorldId = 0u;
    uint32_t Width = 512u;
    uint32_t Height = 512u;
    uint32_t TargetSamples = 256u;
    uint32_t SamplesPerFrame = 4u;
    uint32_t MaxBounces = 64u;
    uint32_t RussianRouletteStartBounce = 3u;
    uint32_t SeedSalt = 1u;
    /// Maximum Form 1 terrain clipmap march steps per ray (0 uses the clipmap default, 160).
    uint32_t TerrainMaxMarchSteps = 0u;
    float SkyIntensityScale = 1.0f;
    Rendering::CameraData Camera{};
    std::vector<GIReferenceAirPoint> AirPoints;
};

/// Current progress and configuration summary of a reference path-tracing session.
struct GIReferenceStatus
{
    bool Active = false;
    bool Complete = false;
    GIReferenceMode Mode = GIReferenceMode::Full;
    uint32_t Width = 0u;
    uint32_t Height = 0u;
    uint32_t SampleCount = 0u;
    uint32_t TargetSamples = 0u;
    uint32_t AirPointCount = 0u;
};

/// Linear GPU readback payload produced by TryConsumeReadback.
struct GIReferenceReadbackResult
{
    GIReferenceMode Mode = GIReferenceMode::Full;
    uint32_t Width = 0u;
    uint32_t Height = 0u;
    uint32_t SampleCount = 0u;
    /// Linear RGB radiance/irradiance per pixel; alpha mirrors PrimaryHitDistance.
    std::vector<ColorLinear> Pixels;
    /// Primary hit distance in meters at each un-jittered pixel center: > 0.0 for a surface hit,
    /// 0.0 for a sky miss or a distance that is not finite, and < 0.0 when a Form 1 terrain march
    /// used all TerrainMaxMarchSteps (the absolute value is the distance where the march stopped).
    std::vector<float> PrimaryHitDistance;
    std::vector<ColorLinear> AirPointIrradiance;
    double MeanLuminance = 0.0;
    /// Count of terrain marches that exhausted MaxMarchSteps during this capture (darkens radiance/shadows).
    uint32_t TerrainStepCapTerminations = 0u;
    /// Count of terrain hits whose bilinear normal faced away from the ray and terminated the path.
    uint32_t TerrainBackFacingTerminations = 0u;
};

/// Progressive hardware ray-query reference path tracer for indoor and outdoor GI validation.
/// Claims a TLAS channel while a session is active, pulls GITraceSceneFeature only when
/// terrain or water exist, and allocates the readback ring lazily on capture.
///
/// Modeled light transport (unbiased for this model, up to MaxBounces):
/// - Lambertian diffuse interreflection with cosine-weighted hemisphere sampling and
///   Russian roulette starting at RussianRouletteStartBounce.
/// - Form 1 planar terrain clipmap height-march (height, bilinear normal, baked base color)
///   and calm analytic water planes (Schlick Fresnel F0 = 0.02 specular + diffuse base color).
/// - Emissive surfaces in GE_EMISSION_PAPERWHITE_NITS units without GIEmitter suppression.
/// - Analytic Next-Event Estimation (directional, point, spot with raster ramp, and
///   rectangle/disk/sphere/cylinder area lights; DDGI sphere proxies and volume lights excluded).
/// - Sky radiance cube mip 0 (ImageBasedLightingFeature::GetPrefilterCube) on ray miss.
/// - Alpha-tested cutout traversal (MaterialAlphaMode::Mask) via DDGIMaterialMapAtlas.
/// - Single-sided back-face blocking vs kInstanceFlagDoubleSided.
///
/// Not modeled or approximated (also emitted in capture metadata JSON under "limits"):
/// - Transmission: glass and blend materials are treated as opaque diffuse walls.
/// - Metals: diffuse albedo is baseColor * (1 - metalness), so metals absorb all light.
/// - Mesh specular and clear coat lobes are omitted (water uses analytic Fresnel reflection).
/// - Normal maps are ignored (flat per-triangle geometric normals and terrain bilinear normals).
/// - Cutout/albedo/emissive/metallic maps sample DDGIMaterialMapAtlas at 64x64 mip 0 with a
///   tiered up-to-768-layer ceiling (excess materials fall back to a 4-byte mean diffuse color)
///   and obey the GE_DDGI_ALBEDO_MAPS, GE_DDGI_EMISSIVE_MAPS, and GE_DDGI_METALLIC_MAPS switches.
/// - Planar terrain uses the Form 1 1 m clipmap and water uses calm opaque analytic planes
///   (submerged beds are occluded); spherical planet curvature and wave displacement are not modeled.
/// - terrain_clipmap_extent: terrain exists only inside the outermost clipmap level around the camera; rays beyond it see sky
/// - water_mirror_sun: the water mirror branch sees the sun only through the sky radiance cube and NEE does not sample mirrors, so specular sun glints and reflected sun caustics depend on sky-cube sun content
/// - water_diffuse_fresnel: the water diffuse lobe applies view-side Fresnel only ((1 - F_in) * albedo, non-reciprocal)
/// - large_world_origin_limit: outdoor terrain and water captures are limited to within 128 km of the world origin (anchor-relative reference tracing is a follow-up)
/// - terrain_form1_vs_form2: the reference marches the Form 1 terrain height clipmap while hardware probes trace Form 2 terrain triangles, so terrain comparisons between the two also measure that geometric difference
/// - Local-light falloff mirrors engine GE_DDGILocalLightAttenuation (max(dist, 1.0) clamp
///   and smooth range window); sphere and cylinder area lights follow the engine convention
///   (no emitter cosine, two-sided).
/// - Path depth truncates at MaxBounces (default 64, losing ~3.7% energy at albedo 0.95).
class GIReferencePathTracer final : public IRenderFeature
{
  public:
    /// Maximum distance from the world origin for outdoor terrain and water captures before fp32
    /// coordinate spacing approaches the 2 cm terrain shadow offset (anchor-relative tracing is a follow-up).
    static constexpr double kMaxOutdoorOriginDistanceMeters = 128000.0;

    /// Validates that camera and air-point positions stay within kMaxOutdoorOriginDistanceMeters of
    /// the world origin when outdoor terrain or water is active. Returns false with an actionable
    /// message in `outError` when refused.
    static bool ValidateOutdoorOriginDistance(const RenderServices& services,
                                              const GIReferenceSessionConfig& config,
                                              std::string& outError);

    GIReferencePathTracer();
    ~GIReferencePathTracer() override;
    GIReferencePathTracer(const GIReferencePathTracer&) = delete;
    GIReferencePathTracer& operator=(const GIReferencePathTracer&) = delete;

    /// Binds device and scene services for session execution. Render thread only.
    bool Initialize(Rendering::IDevice* device, SceneAccelerationStructureService* sceneAS,
                    Rendering::GPUScene* gpuScene, Rendering::MeshGPURegistry* meshRegistry,
                    MaterialSystem* materials);
    bool IsInitialized() const { return m_Device != nullptr; }

    void OnDeviceRebuilt(Rendering::IDevice* device) override;
    void OnFrameSubmittedRG(Rendering::RenderGraph::RGFrame& frame,
                            const Rendering::IDevice::GpuSyncToken& token) override;
    void OnFrameStreamRetiredRG(Rendering::RenderGraph::RGFrame& frame) override;

    /// Starts a new session, claiming the GIReference TLAS channel and resetting accumulation.
    bool StartSession(const GIReferenceSessionConfig& config);
    /// Advances progressive accumulation and optional readback inside the render graph frame.
    void TickAccumulate(Rendering::RenderGraph::RGFrame& frame, RenderServices& services,
                        bool anyBlasBecameReady);
    bool IsActive() const { return m_Active; }
    GIReferenceStatus GetStatus() const;
    /// Non-empty when the active session was refused during TickAccumulate (for example, exceeding
    /// kMaxOutdoorOriginDistanceMeters while outdoor terrain or water is active).
    const std::string& GetLastError() const { return m_LastError; }

    /// Lazily allocates a single-slot readback buffer and arms a capture on the next tick.
    bool RequestReadback();
    /// Consumes the completed readback payload if available and releases the readback buffer.
    bool TryConsumeReadback(GIReferenceReadbackResult& outResult);
    /// Releases the TLAS channel and the readback ring now; the accumulation targets age out
    /// with the render graph's idle persistents.
    void StopSession();

  private:
    friend struct GIReferencePathTracerTestAccess;

    struct ReadbackPayload
    {
        GIReferenceMode Mode = GIReferenceMode::Full;
        uint32_t Width = 0u;
        uint32_t Height = 0u;
        uint32_t SampleCount = 0u;
        uint32_t AirPointCount = 0u;
        uint64_t AirPointByteOffset = 0u;
        uint64_t CountersByteOffset = 0u;
        bool HasImage = false;
    };

    bool EnsureKernelsLoaded();
    bool EnsureFallbackSampler();
    void ReleaseFallbackSampler();
    bool EnsureReadbackRing();
    void CreateSessionResources();
    void ReleaseSessionResources();
    void DeclareMapAtlasBlits(Rendering::RenderGraph::RGFrame& frame);
    bool TickTlas(Rendering::RenderGraph::RGFrame& frame, RenderServices& services,
                  bool anyBlasBecameReady, bool& outHasPendingBlasBuilds,
                  bool& outSceneChanged);
    struct TracePassInputs;
    bool ScheduleTracePass(Rendering::RenderGraph::RGFrame& frame, const TracePassInputs& inputs,
                           GIReferenceMode passMode, const char* passName);

    Rendering::IDevice* m_Device = nullptr;
    SceneAccelerationStructureService* m_SceneAS = nullptr;
    Rendering::GPUScene* m_GpuScene = nullptr;
    Rendering::MeshGPURegistry* m_MeshRegistry = nullptr;
    MaterialSystem* m_Materials = nullptr;

    DDGIComputeKernel m_PathTraceKernel{};

    std::unique_ptr<DDGIMaterialMapAtlas> m_MapAtlas;
    std::unique_ptr<DDGISkinnedGeometry> m_SkinnedGeometry;

    Rendering::TlasSlotHandle m_TlasSlot{};
    uint64_t m_BuiltInstanceHash = 0u;
    uint64_t m_PendingTlasHash = 0u;
    uint64_t m_BuiltSceneContentHash = 0u;
    uint64_t m_PendingSceneContentHash = 0u;
    uint64_t m_LastContentEpoch = 0u;
    bool m_HaveContentEpoch = false;
    uint64_t m_LastBlasAddressEpoch = 0u;
    uint64_t m_LastSkinPoseHash = 0u;
    bool m_HaveSkinPoseHash = false;
    uint64_t m_LastMapAtlasLayoutEpoch = 0u;
    bool m_HaveMapAtlasLayoutEpoch = false;
    uint64_t m_LastLightsHash = 0u;
    bool m_HaveLightsHash = false;
    MaterialRegistryStamp m_LastMaterialStamp{};
    bool m_HaveMaterialStamp = false;
    uint64_t m_LastSkyStateHash = 0u;
    bool m_HaveSkyStateHash = false;
    uint64_t m_LastTraceSceneHash = 0u;
    bool m_HaveTraceSceneHash = false;
    bool m_TlasContentValid = false;
    bool m_HaveBuiltSceneContentHash = false;
    std::shared_ptr<std::atomic<bool>> m_TlasBuildExecuted;
    ConfirmTokenPool m_TlasConfirmTokenPool;
    TlasInstanceUploadRing m_TlasInstanceRing;
    // Reused each tick; grows only when the traced instance count or pending BLAS count rises (scene growth, not steady state).
    std::vector<Rendering::TlasInstanceData> m_TlasInstanceScratch;
    std::vector<SceneAccelerationStructureService::PendingBlasBuild> m_PendingBlasBuildsScratch;

    Rendering::BufferHandle m_TickSkinnedRowMapBuffer{};
    uint64_t m_TickSkinnedRowMapOffset = 0u;
    uint64_t m_TickSkinnedRowMapBytes = 0u;
    Rendering::BufferHandle m_TickSkinnedGeomRowsBuffer{};
    uint64_t m_TickSkinnedGeomRowsOffset = 0u;
    uint64_t m_TickSkinnedGeomRowsBytes = 0u;

    std::vector<uint8_t> m_PackedAirPoints;
    std::vector<uint8_t> m_PackedLightsScratch;
    Rendering::RenderGraph::RGReadbackRing<ReadbackPayload> m_ReadbackRing;

    Rendering::SamplerHandle m_FallbackSampler{};
    Rendering::SamplerHandle m_PointSampler{};

    GIReferenceSessionConfig m_Config{};
    std::string m_LastError;
    bool m_Active = false;
    bool m_ReadbackRequested = false;
    bool m_ReadbackInFlight = false;
    uint32_t m_SampleCount = 0u;
};

}  // namespace GameEngine::Engine::Renderer
