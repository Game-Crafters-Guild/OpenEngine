#pragma once

#include "CBTTerrain/TerrainHorizonGrid.h"
#include "CBTTerrainECS/Terrain/TerrainBakeKernel.h"
#include "CBTTerrainECS/TerrainShadowBake.h"
#include "Mathematics/Rect.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Types/Types.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>

namespace GameEngine::Engine::Renderer
{
class RenderServices;
}

namespace GameEngine::CBTTerrain
{
struct CBTFrameParams;
}

namespace GameEngine::CBTTerrainECS
{

struct TerrainSkyVisibilityBakeTestAccess;

/// Inputs for one consumer pull of the planar terrain sky-visibility horizon clipmap.
struct TerrainSkyVisibilityBakeInputs
{
    uint64_t WorldId = 0u;
    TerrainShadowSource Source{};
    CBTTerrain::PlanarTerrainBounds Bounds{};
    /// Fallback clipmap anchor used only when no active Game or EditorScene camera is registered for `WorldId`;
    /// otherwise `rs.Views().FindMainCameraData(WorldId)` anchors the clipmap deterministically regardless of
    /// consumer declaration order.
    Mathematics::WorldPosition FallbackAnchorWS{};
    /// Per-view render-origin world position for rebasing the returned `TerrainHorizonGPUParams`.
    Mathematics::WorldPosition RenderOriginWS{};
    Mathematics::Rect DirtyUV{};
    Rendering::RenderGraph::RGPassId HeightUploadPass = Rendering::RenderGraph::kInvalidId;
    float BaseTexelSize = CBTTerrain::kTerrainHorizonBaseTexelSize;
};

/// Per-frame horizon map handles and view-rebased GPU parameters returned to a requesting consumer.
struct TerrainSkyVisibilityFrame
{
    Rendering::RenderGraph::RGTexture HorizonMap{};
    Rendering::TextureHandle HorizonTexture{};
    CBTTerrain::TerrainHorizonGPUParams GPUParams{};

    bool IsValid() const { return HorizonMap.IsValid() && HorizonTexture.IsValid(); }
};

/// Owns per-world persistent 12.0 MiB R32_UINT horizon clipmap arrays and bakes one dirty compass
/// direction per dirty level per frame via round-robin cursor, clearing invalidated levels on switches
/// or scrolls that exceed the border margin. Declares work only when a consumer pulls via DeclareForConsumer.
class TerrainSkyVisibilityBake
{
  public:
    TerrainSkyVisibilityBake();
    ~TerrainSkyVisibilityBake();
    TerrainSkyVisibilityBake(const TerrainSkyVisibilityBake&) = delete;
    TerrainSkyVisibilityBake& operator=(const TerrainSkyVisibilityBake&) = delete;

    /// Extracts planar terrain corner, extent, and height scale from `params`.
    static CBTTerrain::PlanarTerrainBounds GeometryOf(const CBTTerrain::CBTFrameParams& params);

    /// Consumer pull entry point: imports/clears/bakes this world's horizon map once per (world, graph, frame)
    /// using the canonical world anchor, and returns handles plus GPU params rebased to `inputs.RenderOriginWS`.
    /// The caller declares its own render-graph read on `TerrainSkyVisibilityFrame::HorizonMap`.
    TerrainSkyVisibilityFrame DeclareForConsumer(Engine::Renderer::RenderServices& rs,
                                                 Rendering::RenderGraph::RGFrame& frame,
                                                 const TerrainSkyVisibilityBakeInputs& inputs);

    /// Drops dead device handles after an in-place rebuild so the next declare recreates pipelines and bakes fresh.
    void OnDeviceRebuilt();

    /// Releases owned GPU resources while the device is still alive, ahead of Device::Shutdown.
    void Shutdown(Rendering::IDevice* device);

  private:
    friend struct TerrainSkyVisibilityBakeTestAccess;

    struct WorldState
    {
        struct BakeKey
        {
            double TerrainX = 0.0;
            double TerrainZ = 0.0;
            float SizeX = 0.0f;
            float SizeZ = 0.0f;
            float CasterSizeX = 0.0f;
            float CasterSizeZ = 0.0f;
            float HeightScale = 0.0f;
            float BaseTexelSize = 0.0f;
            uint64_t HeightSource = 0u;
            bool IsPaged = false;
            uint64_t Map = 0u;

            bool operator==(const BakeKey&) const = default;
        };

        struct FrameState
        {
            const void* Graph = nullptr;
            uint64_t FrameIndex = 0u;
            bool Present = false;
            Rendering::RenderGraph::RGTexture HorizonMap{};
            std::array<CBTTerrain::TerrainHorizonLevelState, CBTTerrain::kTerrainHorizonLevels> EffectiveLevels{};
            double BaseY = 0.0;
            float BaseTexelSize = CBTTerrain::kTerrainHorizonBaseTexelSize;
        };

        struct PendingBake
        {
            uint64_t Serial = 0u;
            CBTTerrain::TerrainHorizonUpdatePlan Plan{};
            std::array<CBTTerrain::TerrainHorizonLevelState, CBTTerrain::kTerrainHorizonLevels> PlannedLevels{};
            BakeKey Key{};
        };

        std::string PoolTextureName;
        Rendering::TextureHandle HorizonTexture{};
        std::array<CBTTerrain::TerrainHorizonLevelState, CBTTerrain::kTerrainHorizonLevels> LevelStates{};
        std::optional<BakeKey> Baked;
        std::optional<PendingBake> Pending;
        uint64_t NextBakeSerial = 0u;
        std::atomic<uint64_t> RecordedBakeSerial{0u};
        FrameState Frame{};
    };

    struct BakeRecord;

    WorldState& GetOrCreateWorld(uint64_t worldId);
    static void ResetWorldFrame(WorldState& world, const void* graph, uint64_t frameIndex);

    TerrainBakeKernel* EnsureKernel(Rendering::IDevice& device, bool paged);
    bool DeclareFrameMap(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame,
                         WorldState& world, const TerrainSkyVisibilityBakeInputs& inputs);
    static void DeclareNewMapClear(Rendering::RenderGraph::RGFrame& frame,
                                   Rendering::RenderGraph::RGTexture horizonMap);
    static void DeclareInvalidatedLevelsClear(Rendering::RenderGraph::RGFrame& frame,
                                              Rendering::RenderGraph::RGTexture horizonMap, uint32_t clearLevelMask);
    bool DeclareBakePasses(Rendering::RenderGraph::RGFrame& frame, const TerrainBakeKernel& kernel, WorldState& world,
                           Rendering::RenderGraph::RGTexture horizonMap,
                           const CBTTerrain::TerrainHorizonUpdatePlan& plan,
                           const TerrainSkyVisibilityBakeInputs& inputs, bool fresh, uint64_t serial);
    bool RecordBake(Rendering::RenderGraph::RGContext& ctx, const BakeRecord& record) const;
    static void SettlePendingBake(WorldState& world);

    TerrainBakeKernel m_TextureKernel;
    TerrainBakeKernel m_PagedKernel;
    Rendering::SamplerHandle m_HeightSampler{};
    FastHashMap<uint64_t, std::unique_ptr<WorldState>> m_Worlds;
    std::atomic<bool> m_RecordSkipLogged{false};
    std::atomic<bool> m_WebGpuUnsupportedLogged{false};
};

} // namespace GameEngine::CBTTerrainECS
