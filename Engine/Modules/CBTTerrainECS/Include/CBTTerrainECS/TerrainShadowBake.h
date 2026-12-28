#pragma once

#include "CBTTerrain/TerrainShadowGrid.h"
#include "CBTTerrainECS/Terrain/TerrainBakeKernel.h"
#include "CBTTerrainECS/TerrainShadowFieldLit.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/Pipeline/PipelineIdentifiers.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/Shader/ShaderMeta.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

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
    // The draw's level scale for this view (TerrainShadowMap::DrawLevelScale); 0 when the draw has no level rule.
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

// The terrain's sun-space clearance and ground maps (terrain_shadow.glsl). A first bake, a new terrain or a sun jump
// bakes every line into the published set; else PlanTerrainShadowBake spreads a bake into the second set, which swaps
// in at its last part unless it is a jump from the sun. A height edit bakes its lines at once and rewinds a spread.
class TerrainShadowBake
{
  public:
    TerrainShadowBake();
    ~TerrainShadowBake();
    TerrainShadowBake(const TerrainShadowBake&) = delete;
    TerrainShadowBake& operator=(const TerrainShadowBake&) = delete;

    // The bake's terrain geometry from the frame's CBT params: the corner, base height, height span,
    // the authored extent (TerrainSize scaled by SurfaceExtent, at most the span) and the height scale.
    // The level scale, the source, the edit rect and the upload pass stay unset.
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
    // Drops the maps' bindless registrations and the lit fields' registrations and level views, and gives up the
    // second set until the next spread: on a frame without a map, and from the owner's teardown while the device and
    // `rs` are alive.
    void Release(Engine::Renderer::RenderServices& rs);

  private:
    friend struct TerrainShadowBakeTestAccess; // Engine/Tests/RenderPipelineDeclareTests.cpp

    // What a full bake depends on; a change re-bakes every line. Map and Ground are the physicals of the published
    // set (0 in a spread's key, which bakes into the other set).
    struct BakeKey
    {
        CBTTerrain::TerrainShadowGrid Grid{};
        CBTTerrain::TerrainShadowExtent Extent{};
        uint64_t HeightSource = 0;
        bool IsPaged = false;
        uint64_t Map = 0;
        uint64_t Ground = 0;

        bool operator==(const BakeKey&) const = default;
    };

    // This frame's published maps, shared by the views that follow the first.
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

    // One step of the bake: its kernel and its transient set 0 as the record step creates it.
    struct BakeStep
    {
        TerrainBakeKernel Kernel;
        Rendering::DescriptorSetDesc Set0{};
    };
    // The two steps of a bake: Scan writes each tile's carry (terrain_shadow_scan.comp), and Store reads them and
    // stores the maps (terrain_shadow_bake.comp).
    struct BakeSteps
    {
        BakeStep Scan;
        BakeStep Store;
    };
    // One step as a bake's pass binds it.
    struct BoundStep
    {
        Rendering::PipelineHandle Pipeline{};
        Rendering::DescriptorSetHandle Set0{};
    };

    // What the bake's pass records: its steps, its resources and its parameters, and where it reports its serial.
    struct BakeRecord
    {
        const BakeSteps* Steps = nullptr;
        Rendering::RenderGraph::RGTexture Height{};
        Rendering::RenderGraph::RGTexture Map{};
        Rendering::RenderGraph::RGTexture Ground{};
        Rendering::RenderGraph::RGBuffer Carries{};
        uint64_t CarryBytes = 0;
        Rendering::BufferHandle Params{};
        uint64_t ParamsOffset = 0;
        Rendering::BufferHandle PageSlot{}; // invalid for the height texture's kernel
        uint64_t PageSlotOffset = 0;
        uint64_t PageSlotBytes = 0;
        uint32_t Lines = 0;
        uint32_t TilesPerLine = 0;
        uint32_t TileRows = 0;
        uint64_t Serial = 0;
        std::atomic<uint64_t>* Recorded = nullptr;
    };

    // A declared bake pass that has not reported yet: its serial and its lines, whether it bakes every line of its
    // grid in one frame, and whether it is the spread's last part (the sets swapped when it was declared).
    struct PendingBake
    {
        uint64_t Serial = 0;
        CBTTerrain::TerrainShadowLines Lines{};
        bool AllLines = false;
        bool LastPart = false;
    };

    // A persistent map of the bake and its bindless registration, re-registered when the pool hands out
    // another physical.
    struct BindlessMap
    {
        Rendering::TextureHandle Texture{};
        uint32_t BindlessIndex = 0;
    };

    // One set of maps: the clearance map, the ground map and their lit field.
    struct MapSet
    {
        MapSet(TerrainShadowFieldLit::Kernel& fieldKernel, const char* mapName, const char* groundName,
               const char* fieldName);

        const char* MapName = nullptr;
        const char* GroundName = nullptr;
        BindlessMap Map;
        BindlessMap Ground;
        TerrainShadowFieldLit FieldLit;
    };

    // A bake of every line into the set that the receivers do not read, one part a frame from line 0.
    struct SpreadBake
    {
        BakeKey Key{};
        uint32_t Parts = 1;
        uint32_t NextLine = 0;
    };

    // The steps for the source, loaded and checked on first use; null until a device rebuild when a package cannot
    // load, lacks a binding of its step or gives no pipeline (logged once).
    const BakeSteps* EnsureSteps(Rendering::IDevice& device, bool paged);
    // Loads and checks one step; false when it is not usable.
    bool EnsureStep(Rendering::IDevice& device, BakeStep& step, const char* package, const char* debugName,
                    std::span<const std::string_view> bindings);
    // Imports the persistent map `name` into `frame` and keeps `slot` registered with its physical.
    static Rendering::RenderGraph::RGTexture ImportMap(Engine::Renderer::RenderServices& rs,
                                                       Rendering::RenderGraph::RGFrame& frame, const char* name,
                                                       Rendering::TextureFormat format, uint32_t side,
                                                       BindlessMap& slot, bool& fresh);
    // Imports both maps of `set`; a new image is cleared and holds no bake (`fresh`). False when either cannot be
    // published.
    static bool ImportSet(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame, MapSet& set,
                          uint32_t side, Rendering::RenderGraph::RGTexture& map,
                          Rendering::RenderGraph::RGTexture& ground, bool& fresh);
    // Declares the maps and the frame's bake into `frame`; false when no map can be published.
    bool DeclareFrameMap(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame,
                         uint64_t worldId, const TerrainShadowBakeInputs& inputs);
    // Adds this frame's sun to m_SunHistory. A move of kTerrainShadowJumpTexels since the last frame clears the history
    // first: a jump is not motion.
    void RecordSun(const Mathematics::Vector3& towardSun, uint64_t frameIndex, const CBTTerrain::TerrainShadowGrid& grid,
                   const CBTTerrain::TerrainShadowExtent& extent, float tanHalfAngle);
    // A change of the heights makes m_Spread bake again the lines that it crosses and that the spread has baked.
    void RewindSpreadForEdit(const TerrainShadowBakeInputs& inputs);
    // Decides this frame's bake for `current`, `move` texels from the published map (infinite without one): true bakes
    // every line into the published set; else it starts or keeps m_Spread, or holds. A spread whose last part is a jump
    // from this frame's sun is planned again, and the published map stays.
    bool ScheduleBake(const BakeKey& current, float move, const CBTTerrain::TerrainShadowExtent& extent,
                      float tanHalfAngle);
    // Declares this frame's part of m_Spread into the second set; true when the part completes the spread and the
    // sets swapped.
    bool DeclareSpreadPart(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame,
                           const BakeSteps& steps, Rendering::RenderGraph::RGTexture map,
                           Rendering::RenderGraph::RGTexture ground, Rendering::RenderGraph::RGBuffer carries,
                           uint32_t side, const TerrainShadowBakeInputs& inputs);
    // Fills a new image of both maps with the value that means no terrain shadow, ahead of its first bake.
    static void DeclareNewMapsClear(Rendering::RenderGraph::RGFrame& frame, Rendering::RenderGraph::RGTexture map,
                                    Rendering::RenderGraph::RGTexture ground);
    // False when the upload ring has no room for the bake's parameters: no pass is declared.
    bool DeclareBakePass(Rendering::RenderGraph::RGFrame& frame, const BakeSteps& steps,
                         Rendering::RenderGraph::RGTexture map, Rendering::RenderGraph::RGTexture ground,
                         Rendering::RenderGraph::RGBuffer carries, const CBTTerrain::TerrainShadowGrid& grid,
                         const TerrainShadowBakeInputs& inputs, CBTTerrain::TerrainShadowLines lines, uint64_t serial,
                         std::atomic<uint64_t>& recorded);
    // Records the bake's two dispatches; false when the pass cannot bind its resources or its pipeline.
    bool RecordBake(Rendering::RenderGraph::RGContext& ctx, const BakeRecord& record) const;
    // Binds the inputs and the carries of one step, and the maps when it stores them. The pipeline is invalid when the
    // step lacks a binding or its pipeline.
    BoundStep BindStep(Rendering::RenderGraph::RGContext& ctx, const BakeRecord& record, const BakeStep& step,
                       bool storesMaps) const;
    // Takes the reports of the last declared bakes. A bake into the published set that did not run (skipped at
    // record, or in a frame that never executed) leaves the maps to bake again in full; a spread part that did not run
    // is baked again.
    void SettlePendingBakes();
    void Publish(Engine::Renderer::RenderServices& rs, Rendering::RenderGraph::RGFrame& frame,
                 Rendering::ViewId viewId, const TerrainShadowBakeInputs& inputs);

    BakeSteps m_TextureSteps;
    BakeSteps m_PagedSteps;
    Rendering::SamplerHandle m_HeightSampler{};
    // The lit fields' pipeline; ahead of m_Sets, whose fields refer to it.
    TerrainShadowFieldLit::Kernel m_FieldLitKernel;

    // The two sets of maps, their side, and the set that the receivers read. The second set exists from the first
    // bake of more than one part until Release (m_SpreadSetMade).
    std::array<MapSet, 2> m_Sets;
    uint32_t m_MapSide = 0;
    uint32_t m_Published = 0;
    bool m_SpreadSetMade = false;
    // The inputs of the published set's last full bake.
    std::optional<BakeKey> m_Baked;
    std::optional<SpreadBake> m_Spread;
    // The suns of the last frames with a map, oldest first: what PlanTerrainShadowBake reads.
    std::array<CBTTerrain::TerrainShadowSunSample, CBTTerrain::kTerrainShadowSunHistory> m_SunHistory{};
    uint32_t m_SunHistoryCount = 0;
    // The bake into the published set and the spread's part declared last, until their passes report.
    std::optional<PendingBake> m_PendingPublished;
    std::optional<PendingBake> m_PendingPart;
    uint64_t m_NextBakeSerial = 0;
    // The serials of the last bake into the published set and the last spread part whose passes recorded their
    // dispatch, written by the record step.
    std::atomic<uint64_t> m_RecordedPublishedSerial{0};
    std::atomic<uint64_t> m_RecordedPartSerial{0};
    std::atomic<bool> m_RecordSkipLogged{false};
    FrameMap m_Frame{};
};

} // namespace GameEngine::CBTTerrainECS
