#pragma once

#include "CBTTerrain/TerrainShadowGrid.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

namespace GameEngine::Engine::Renderer
{
class RenderServices;
}

namespace GameEngine::CBTTerrainECS
{

// Each RG16F mip stores the sunlit fraction and the mean occluder octave. Level zero has half the map side.
// Both directional shadow modes sample the pixel footprint to avoid bands across the terrain.
class TerrainShadowFieldLit
{
  public:
    // The rebuild's pipeline, loaded on first use and shared by the fields of one bake.
    struct Kernel
    {
        bool LoadAttempted = false;
        Rendering::ComputePipelineId PipelineId{};
        std::unique_ptr<Rendering::ShaderMeta> Meta;
        // The transient set 0 that the rebuild creates for each level.
        Rendering::DescriptorSetDesc Set0{};
    };

    // `textureName` names the field's persistent texture: one per map that the bake keeps. `kernel` outlives the
    // field.
    TerrainShadowFieldLit(Kernel& kernel, const char* textureName);
    ~TerrainShadowFieldLit();
    TerrainShadowFieldLit(const TerrainShadowFieldLit&) = delete;
    TerrainShadowFieldLit& operator=(const TerrainShadowFieldLit&) = delete;

    // Rebuild after the map bake. A new field or a missed rebuild needs every texel.
    // Otherwise a full bake covers the old and new grids. A line bake covers only the dirty band.
    // Return false if the field cannot be published.
    bool Declare(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame,
                 Rendering::RenderGraph::RGTexture map, uint32_t mapSide, const CBTTerrain::TerrainShadowGrid& grid,
                 CBTTerrain::TerrainShadowLines bakedLines, bool fullRebuild);
    // Declares the field of a map that a spread writes and the rebuild of every texel that reads `part`'s lines, all
    // columns, from line 0 when the field is new or a rebuild did not run and to the last row when `lastPart`. After
    // the last part the field equals a full rebuild. False when the rebuild cannot be declared.
    bool DeclareSpreadPart(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame,
                           Rendering::RenderGraph::RGTexture map, uint32_t mapSide,
                           const CBTTerrain::TerrainShadowGrid& grid, CBTTerrain::TerrainShadowLines part, bool lastPart);
    // Imports the field of a `mapSide` square map into `frame` with no rebuild, so that the pool keeps it between
    // spreads. False when it cannot be imported.
    bool Keep(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame, uint32_t mapSide);

    // This frame's field, its bindless index and its levels (valid after a Declare that returned true).
    Rendering::RenderGraph::RGTexture Field() const { return m_Field; }
    uint32_t BindlessIndex() const { return m_BindlessIndex; }
    uint32_t Levels() const { return m_Levels; }

    // Drops the bindless registration and the level views (a frame without a map).
    void Release(Engine::Renderer::RenderServices& rs);
    // Forgets every handle of the dead device; the next Declare re-creates them and rebuilds.
    void OnDeviceRebuilt();

  private:
    friend struct TerrainShadowBakeTestAccess; // Engine/Tests/RenderPipelineDeclareTests.cpp

    struct BuiltKey
    {
        uint32_t MapSide = 0;
        uint32_t SamplesU = 0;
        uint32_t SamplesV = 0;
        float Texel = 0.0f;

        bool operator==(const BuiltKey&) const = default;
    };

    struct RebuildStats
    {
        uint64_t Workgroups = 0;
        uint32_t Dispatches = 0;
        bool Full = false;
    };

    enum class RebuildDeclare
    {
        Failed,
        Nothing,
        Declared
    };

    // The rectangle that a rebuild writes at each level: the texels that read `cols` x `rows` of the map.
    struct RebuildBand
    {
        CBTTerrain::TerrainShadowLines Cols{};
        CBTTerrain::TerrainShadowLines Rows{};
        bool Full = false;
    };

    bool EnsurePipeline(Rendering::IDevice& device);
    void SettlePendingRebuild();
    bool RefuseDeclare(bool mapChanged);
    // Imports the field into `frame` and keeps its registration and level views with its physical; sets `fresh`
    // when nothing that this field wrote survives in it. Invalid when the field cannot be imported or registered.
    Rendering::RenderGraph::RGTexture ImportField(Engine::Renderer::RenderServices& rs,
                                                  Rendering::RenderGraph::RGFrame& frame, uint32_t mapSide,
                                                  bool& fresh);
    RebuildDeclare DeclareRebuildPass(Rendering::RenderGraph::RGFrame& frame, Rendering::RenderGraph::RGTexture map,
                                      Rendering::RenderGraph::RGTexture field, uint32_t mapSide,
                                      const CBTTerrain::TerrainShadowGrid& grid, const RebuildBand& band,
                                      uint64_t serial);
    void DestroyViews(Rendering::IDevice& device);

    Kernel& m_Kernel;
    const char* m_TextureName = nullptr;
    // The field's physical texture, its bindless registration and one storage view per level
    // (re-created when the pool hands out another physical).
    Rendering::TextureHandle m_Texture{};
    std::vector<Rendering::TextureViewHandle> m_LevelViews;
    uint32_t m_BindlessIndex = 0;
    uint32_t m_Side = 0;
    uint32_t m_Levels = 0;
    Rendering::RenderGraph::RGTexture m_Field{};
    bool m_FullRebuildRequired = true;
    std::optional<BuiltKey> m_Built;
    uint64_t m_NextSerial = 0;
    uint64_t m_PendingSerial = 0;
    std::atomic<uint64_t> m_RecordedSerial{0};
    RebuildStats m_LastRecorded{};
};

} // namespace GameEngine::CBTTerrainECS
