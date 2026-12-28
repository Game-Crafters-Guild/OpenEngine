#pragma once

#include "Ocean/OceanAnchor.h"
#include "Ocean/OceanTypes.h"
#include "Ocean/OceanAssetCache.h"
#include "Ocean/OceanInputRegistry.h"
#include "Ocean/OceanPreset/OceanPresetOverrideValidator.h"
#include "Ocean/OceanTime.h"

#include "AssetCore/GUID.h"
#include "ECS/Systems.h"
#include "Types/FlatMap.h"
#include "Types/Types.h"

#include <memory>
#include <vector>

namespace GameEngine::Components
{
struct OceanWaveSpectrum;
} // namespace GameEngine::Components

namespace GameEngine::Engine::Renderer
{
class RenderServices;
} // namespace GameEngine::Engine::Renderer

namespace GameEngine::Components
{
struct OceanPresetBinding;
struct OceanRenderer;
struct OceanSurface;
} // namespace GameEngine::Components

namespace GameEngine::Ocean
{

class OceanDepthCacheAsset;
class OceanFFTCollisionAsset;
class OceanPresetAsset;
class OceanRenderFeature;
class OceanSettingsAsset;
struct OceanCpuTextureRG;
struct OceanWaterMaterialGPU;

// Writes the surface's shallow clarity window into the per-frame params, clamped
// to what the shader can evaluate (a zero distance would leave its smoothstep
// undefined; a floor outside [0, 1] would brighten or invert the fog). A non-finite
// value falls back to the field's default (8 m, 0.22).
void PackShallowClarityWindow(const Components::OceanSurface& surface, OceanParamsGPU& params);

// Each frame with water (HasOceanWater), builds the OceanParamsGPU of the surface and the wave spectrum that the
// Hierarchy lists first (FindSea, Components::OneOfMany) and sends it to the OceanRenderFeature. A frame with no water
// runs only the clock, the asset caches' release hold and KeepNamedAssets. OceanRenderer can scale, offset or fix the
// ocean time.
class OceanExtractionSystem : public ECS::ISystem
{
public:
    explicit OceanExtractionSystem(Engine::Renderer::RenderServices* renderServices,
                                   OceanRenderFeature* headlessFeature = nullptr);
    // Defined in the source file: it destroys the asset caches, whose members the engine library defines and, on
    // Windows, does not export (a template's members are not exported).
    ~OceanExtractionSystem() override;

    const char* GetName() const override { return "OceanExtraction"; }
    void Update(ECS::World& world, float32 deltaTime) override;

private:
    friend struct OceanExtractionSystemTestAccess;

    // Logs an error for a depth cache source with no asset, once while it has none.
    void ReportDepthCacheSourceWithoutAsset(const ECS::World& world, ECS::EntityHandle entity);
    // Adds the water material of one water body to `materials` and its entity to m_WaterMaterialOwners: `baseSurface`
    // with the body's preset applied. Returns the added material, or null when the preset is not loaded.
    OceanWaterMaterialGPU* AddWaterMaterial(const GUID& presetGuid, int32 priority, ECS::EntityHandle entity,
                                            const Components::OceanSurface& baseSurface,
                                            std::vector<OceanWaterMaterialGPU>& materials);
    // Runs TakeChanges of each asset cache: the release hold, the reported changes and the loads that ended.
    void TakeAssetChanges(float32 deltaTime);
    // True while an asset cache holds an entry that its release hold can release.
    bool HoldsReleasableAssets() const;
    // Keeps for the release hold the assets that ocean components name, switched on or off, with no request and no
    // load. `rendererPresetEntity` is the renderer whose preset this update applies, or null. With no OceanSurface,
    // switched on or off, the ocean was removed, and nothing is kept.
    void KeepNamedAssets(ECS::World& world, bool hasWater, ECS::EntityHandle rendererPresetEntity);
    // Keeps the preset that `presetBinding` names and the asset references of `renderer` after that preset applies,
    // which are the references that the update asks for when it draws this renderer.
    void KeepRendererAssets(const ECS::World& world, ECS::EntityHandle entity, const Components::OceanRenderer& renderer,
                            const Components::OceanPresetBinding* presetBinding);

    Engine::Renderer::RenderServices* m_RenderServices = nullptr;
    OceanRenderFeature* m_HeadlessFeature = nullptr;
    uint64 m_TrackedWorldId = 0u;
    uint64 m_TrackedResetGeneration = 0u;
    float32 m_Time = 0.0f;
    // True while the feature holds the values of a frame with water; the frame the
    // water goes resets them and clears this.
    bool m_HoldsWater = false;
    // True from the frame the water goes until the asset caches hold no entry that their hold can release. While it
    // is true, a frame with no water runs the caches' hold clock and KeepNamedAssets, and no other ocean work.
    bool m_HoldsAssets = false;

    // Last spectrum-affecting inputs, to detect when the FFT H0 must be re-built.
    // Includes sustained horizontal wind, gravity and the per-octave shaping and disable mask.
    static constexpr uint32 kSpectrumOctaves = 14;
    bool m_HaveLastSpectrum = false;
    float32 m_LastWindSpeed = 0.0f;
    float32 m_LastWindRadians = 0.0f;
    float32 m_LastTurbulence = 0.0f;
    float32 m_LastMultiplier = 0.0f;
    float32 m_LastPeriod = 0.0f;
    float32 m_LastGravityMultiplier = 0.0f;
    float32 m_LastSpectrumPower[kSpectrumOctaves] = {};
    float32 m_LastChopScales[kSpectrumOctaves] = {};
    float32 m_LastGravityScales[kSpectrumOctaves] = {};
    uint32 m_LastOctaveDisableMask = 0u;

    bool m_HaveLastLocalSpectrum[kMaxOceanLocalFFTStreams] = {};
    float32 m_LastLocalWindSpeed[kMaxOceanLocalFFTStreams] = {};
    float32 m_LastLocalWindRadians[kMaxOceanLocalFFTStreams] = {};
    float32 m_LastLocalTurbulence[kMaxOceanLocalFFTStreams] = {};
    float32 m_LastLocalMultiplier[kMaxOceanLocalFFTStreams] = {};
    float32 m_LastLocalPeriod[kMaxOceanLocalFFTStreams] = {};
    float32 m_LastLocalGravityScale[kMaxOceanLocalFFTStreams] = {};
    float32 m_LastLocalSpectrumPower[kMaxOceanLocalFFTStreams][kSpectrumOctaves] = {};
    float32 m_LastLocalChopScales[kMaxOceanLocalFFTStreams][kSpectrumOctaves] = {};
    float32 m_LastLocalGravityScales[kMaxOceanLocalFFTStreams][kSpectrumOctaves] = {};
    uint32 m_LastLocalOctaveDisableMask[kMaxOceanLocalFFTStreams] = {};

    // Previous-frame position per OceanWaterInteraction entity, so wake/splash
    // injection can derive horizontal and vertical speed from the position delta
    // (no physics dependency — works for kinematic and simulated bodies alike).
    // X and Z are relative to the origin of the anchor stored with them; Y is world.
    struct InteractionPosition
    {
        Mathematics::Vector3 Position;
        OceanAnchor Anchor;
    };
    FlatMap<ECS::EntityHandle, InteractionPosition> m_PrevInteractionPositions;
    // The entity of each water material in collection order, and the sort's scratch; kept between
    // frames so the per-frame material sort allocates nothing.
    std::vector<ECS::EntityHandle> m_WaterMaterialOwners;
    std::vector<uint32> m_WaterMaterialOrder;
    // The input lists and the selected local FFT spectra of the last update that ran the body. Each such update empties
    // and fills them again, and the update in which the water goes empties the input lists at its end. Kept between
    // updates, so a steady update asks for no memory for them.
    OceanInputRegistryFrame m_Inputs;
    struct WaterBodyScratch;
    std::unique_ptr<WaterBodyScratch> m_WaterBodyScratch;

    // The renderer's FFT collision data, as the collision provider holds it.
    OceanAssetCache<OceanFFTCollisionAsset> m_Collisions;
    std::shared_ptr<const OceanFFTCollisionAsset> m_CollisionAsset;
    // Renderer and water-body material presets.
    OceanAssetCache<OceanPresetAsset> m_Presets;
    GUID m_LastPresetAssetGuid{};
    std::shared_ptr<const OceanPresetAsset> m_PresetAsset;
    OceanPresetOverrideValidator m_PresetOverrideValidator;
    // The renderer's settings assets (collision, dynamic waves, foam and shadows).
    OceanAssetCache<OceanSettingsAsset> m_Settings;
    // The saved depth caches, the CPU copies of the flow-map and wave-mask textures, and the wave spectra.
    OceanAssetCache<OceanDepthCacheAsset> m_DepthCaches;
    OceanAssetCache<OceanCpuTextureRG> m_Textures;
    OceanAssetCache<Components::OceanWaveSpectrum> m_Spectra;
    // The depth cache sources with no asset in the last update and in this one. A source is reported when it
    // joins the list, so each one is reported once while it has no asset.
    std::vector<ECS::EntityHandle> m_DepthCacheSourcesWithoutAsset;
    std::vector<ECS::EntityHandle> m_DepthCacheSourcesWithoutAssetNow;
    // True while the world has more boxes of air than the light under water counts: the log names it once.
    bool m_ReportedExtraDryBoxes = false;
    OceanDefaultTimeProvider m_DefaultTimeProvider;
    OceanCustomTimeProvider m_CustomTimeProvider;
    OceanNetworkOffsetTimeProvider m_NetworkTimeProvider;
    OceanTimelineTimeProvider m_TimelineTimeProvider;
};

} // namespace GameEngine::Ocean
