#pragma once

#include "CBTTerrain/TerrainShadowGrid.h"
#include "CBTTerrainECS/TerrainShadowFieldLit.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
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

// The terrain the CBT path renders this frame, as the shadow reads it (CBTRenderFeature sets it
// with the frame's height source).
struct TerrainShadowSource
{
    // The height texture (one texel per lattice sample); invalid when the terrain has no unified
    // height texture (an atlas-backed terrain), which casts no map. Its size is the lattice.
    Rendering::TextureHandle HeightTexture{};
    // When the terrain's height is paged, the height page cache and this frame's slot of the
    // page-table ring, which the CBT draw binds: the bake then reads the ground the draw resolves.
    // Invalid when the draw reads the height texture.
    Rendering::TextureHandle PageCache{};
    Rendering::BufferHandle PageSlotBuffer{};
    uint64_t PageSlotOffset = 0;
    uint64_t PageSlotBytes = 0;
    // Terrain.CastShadows.
    bool CastShadows = true;

    bool IsPaged() const { return PageCache.IsValid() && PageSlotBuffer.IsValid() && PageSlotBytes > 0u; }
};

// What the bake reads of the frame's terrain: the CBT path's bound height source, transform and
// the edit rect it resolved for the frame.
struct TerrainShadowBakeInputs
{
    TerrainShadowSource Source{};
    // The terrain's corner (world X, Z), the world height of normalized 0, the extent in meters the
    // height texture spans (a tiled terrain's whole tiles) and meters per normalized height.
    double TerrainX = 0.0;
    double TerrainZ = 0.0;
    double BaseY = 0.0;
    float SizeX = 0.0f;
    float SizeZ = 0.0f;
    // The authored extent in meters, inside SizeX x SizeZ: what casts, and what a receiver counts as
    // on the terrain (TerrainShadowMap::ExtentX).
    float CasterSizeX = 0.0f;
    float CasterSizeZ = 0.0f;
    float HeightScale = 0.0f;
    // The draw's level scale for this view (TerrainShadowMap::DrawLevelScale); 0 without a height chain.
    float DrawLevelScale = 0.0f;
    // This frame's height changes in terrain UV [0, 1] (empty when MaxU <= MinU): the lines crossing
    // it are re-baked. For a paged source it holds the page changes too (assign, release, fade step).
    float DirtyMinU = 0.0f;
    float DirtyMinV = 0.0f;
    float DirtyMaxU = 0.0f;
    float DirtyMaxV = 0.0f;
    // The pass that uploads the height texture this frame, which the bake orders after
    // (kInvalidId when none was declared in this graph).
    Rendering::RenderGraph::RGPassId HeightUploadPass = Rendering::RenderGraph::kInvalidId;
};

// The terrain's sun-space clearance map and the ground map beside it (terrain_shadow.glsl), baked from
// the ground the CBT draw reads and published to every receiver of the sun. A bake is declared only on a
// change of the sun, the terrain or its height source, or of the heights (then for the lines that cross it).
class TerrainShadowBake
{
  public:
    TerrainShadowBake();
    ~TerrainShadowBake();
    TerrainShadowBake(const TerrainShadowBake&) = delete;
    TerrainShadowBake& operator=(const TerrainShadowBake&) = delete;

    // The bake's terrain geometry from the frame's CBT params: the corner, base height, height span,
    // the authored extent (TerrainSize scaled by SurfaceExtent, at most the span), the height scale
    // and the draw's level scale. The source, the edit rect and the upload pass stay unset.
    static TerrainShadowBakeInputs GeometryOf(const CBTTerrain::CBTFrameParams& params);

    // Declares this frame's bake into `frame` (once per graph and frame, however many views call)
    // when its inputs changed, and publishes the map for `viewId`, whose world's primary
    // shadow-casting directional light is the sun. Publishes nothing when the terrain casts no
    // shadow, no sun casts one (none, below the horizon, near the zenith) or bindless textures are
    // off: the receivers then shade without the term.
    void DeclareForView(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame,
                        Rendering::ViewId viewId, uint64_t worldId, const TerrainShadowBakeInputs& inputs);

    // Drops every handle of the dead device; the next declaration re-creates them and bakes in full.
    void OnDeviceRebuilt();
    // Drops the maps' bindless registrations and the lit field's registration and level views: on a
    // frame without a map, and from the owner's teardown while the device and `rs` are alive.
    void Release(Engine::Renderer::RenderServices& rs);

  private:
    friend struct TerrainShadowBakeTestAccess; // Engine/Tests/RenderPipelineDeclareTests.cpp

    // What a full bake depends on; a change re-bakes every line.
    struct BakeKey
    {
        CBTTerrain::TerrainShadowGrid Grid{};
        CBTTerrain::TerrainShadowExtent Extent{};
        float HeightScale = 0.0f;
        uint64_t HeightSource = 0;
        bool IsPaged = false;
        uint64_t Map = 0;
        uint64_t Ground = 0;

        bool operator==(const BakeKey&) const = default;
    };

    // This frame's declared maps, shared by the views that follow the first.
    struct FrameMap
    {
        const void* Graph = nullptr;
        uint64_t FrameIndex = 0;
        bool Present = false;
        Rendering::RenderGraph::RGTexture Map{};
        Rendering::RenderGraph::RGTexture Ground{};
        CBTTerrain::TerrainShadowGrid Grid{};
        bool FieldLit = false;
    };

    // One package of the bake: the height texture's (terrain_shadow_bake) or the height pages'
    // (terrain_shadow_bake_paged).
    struct Kernel
    {
        bool LoadAttempted = false;
        Rendering::ComputePipelineId PipelineId{};
        std::unique_ptr<Rendering::ShaderMeta> Meta;
        Rendering::DescriptorSetLayoutDesc Set0Layout{};
    };

    // A persistent map of the bake and its bindless registration, re-registered when the pool hands out
    // another physical.
    struct BindlessMap
    {
        Rendering::TextureHandle Texture{};
        uint32_t BindlessIndex = 0;
    };

    // What the bake's pass records: its kernel, its resources and its parameters.
    struct BakeRecord
    {
        const Kernel* BakeKernel = nullptr;
        Rendering::RenderGraph::RGTexture Height{};
        Rendering::RenderGraph::RGTexture Map{};
        Rendering::RenderGraph::RGTexture Ground{};
        Rendering::BufferHandle Params{};
        uint64_t ParamsOffset = 0;
        Rendering::BufferHandle PageSlot{}; // invalid for the height texture's kernel
        uint64_t PageSlotOffset = 0;
        uint64_t PageSlotBytes = 0;
        uint32_t Lines = 0;
        uint64_t Serial = 0;
    };

    // A declared bake whose pass has not reported yet: its serial, and the key of a full bake.
    struct PendingBake
    {
        uint64_t Serial = 0;
        std::optional<BakeKey> FullKey;
    };

    // The kernel for the source, loaded and checked on first use; null until a device rebuild when its package cannot
    // load, lacks a binding of the bake or gives no pipeline (logged once).
    Kernel* EnsureKernel(Rendering::IDevice& device, bool paged);
    // Imports the persistent map `name` into `frame` and keeps `slot` registered with its physical.
    static Rendering::RenderGraph::RGTexture ImportMap(Engine::Renderer::RenderServices& rs,
                                                       Rendering::RenderGraph::RGFrame& frame, const char* name,
                                                       Rendering::TextureFormat format, uint32_t side,
                                                       BindlessMap& slot, bool& fresh);
    // Declares the maps and the frame's bake into `frame`; false when no map can be published.
    bool DeclareFrameMap(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame,
                         uint64_t worldId, const TerrainShadowBakeInputs& inputs);
    // Fills a new image of both maps with the value that means no terrain shadow, ahead of its first bake.
    static void DeclareNewMapsClear(Rendering::RenderGraph::RGFrame& frame, Rendering::RenderGraph::RGTexture map,
                                    Rendering::RenderGraph::RGTexture ground);
    // False when the upload ring has no room for the bake's parameters: no pass is declared.
    bool DeclareBakePass(Rendering::RenderGraph::RGFrame& frame, const Kernel& kernel,
                         Rendering::RenderGraph::RGTexture map, Rendering::RenderGraph::RGTexture ground,
                         const CBTTerrain::TerrainShadowGrid& grid, const TerrainShadowBakeInputs& inputs,
                         CBTTerrain::TerrainShadowLines lines, uint64_t serial);
    // Records the bake's dispatch; false when the pass cannot bind its resources or its pipeline.
    bool RecordBake(Rendering::RenderGraph::RGContext& ctx, const BakeRecord& record) const;
    // Takes the report of the last declared bake: a bake that ran makes its key the baked one; one that did
    // not run (skipped at record, or in a frame that never executed) leaves the maps to bake again in full.
    void SettlePendingBake();
    void Publish(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame,
                 Rendering::ViewId viewId, const TerrainShadowBakeInputs& inputs);

    Kernel m_TextureKernel;
    Kernel m_PagedKernel;
    Rendering::SamplerHandle m_HeightSampler{};

    // The clearance map and the ground map, and their side.
    BindlessMap m_Map;
    BindlessMap m_Ground;
    uint32_t m_MapSide = 0;
    // The inputs of the last full bake that ran.
    std::optional<BakeKey> m_Baked;
    std::optional<PendingBake> m_Pending;
    uint64_t m_NextBakeSerial = 0;
    // The serial of the last bake whose pass recorded its dispatch, written by the record step.
    std::atomic<uint64_t> m_RecordedBakeSerial{0};
    std::atomic<bool> m_RecordSkipLogged{false};
    // The map's lit field, rebuilt with every bake; published beside the map when it could be.
    TerrainShadowFieldLit m_FieldLit;
    FrameMap m_Frame{};
};

} // namespace GameEngine::CBTTerrainECS
