#include "CBTTerrainECS/TerrainShadowBake.h"

#include "CBTTerrain/CBTLayout.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/TerrainShadowMap.h"
#include "Logger/Logger.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Core/BarrierMapping.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/PassPhase.h"
#include "Types/Color.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <limits>
#include <span>
#include <string>
#include <string_view>

namespace GameEngine::CBTTerrainECS
{

namespace
{
namespace RG = Rendering::RenderGraph;

// After CBT.Update (kEarlySetup + 1), ahead of every shading pass that reads the map.
constexpr int32_t kBakePhase = Rendering::PassPhase::kEarlySetup + 2;

// The margin that means no terrain shadow: terrain_shadow.glsl kGE_TerrainShadowClearanceLimit, lit.
constexpr float kNoShadowClearance = -60000.0f;

// The bindings that each step of the bake binds by name. The page slot is last: the paged kernels alone have it.
constexpr std::string_view kCarriesBinding = "TerrainShadowCarries";
constexpr std::string_view kPageSlotBinding = "TerrainShadowPageSlot";
constexpr std::array<std::string_view, 4> kScanBindings = {"TerrainShadowBakeParams", "uHeight", kCarriesBinding,
                                                           kPageSlotBinding};
constexpr std::array<std::string_view, 6> kStoreBindings = {
    "TerrainShadowBakeParams", "uHeight", "uClearance", "uGround", kCarriesBinding, kPageSlotBinding};

// GLSL mirror: TerrainShadowBakeParams in terrain_shadow_bake_steps.glsl (std140).
struct BakeParamsUBO
{
    float CenterTerrain[4]; // grid centre X, Z in the terrain's local frame; terrain extent X, Z
    float SunTexel[4];      // sun horizontal direction X, Z; tan(elevation); texel (m)
    float Range[4];         // u of sample 0; v of line 0; samples per line; lines
    float Bake[4];          // first line of this dispatch; metres per normalized height; tan of the
                            // sun disc's lower edge's elevation; the line past its last
    Mathematics::Vector4 Casters; // the extent X, Z that casts (the authored size); zw = 0
};
static_assert(sizeof(BakeParamsUBO) == 80 && offsetof(BakeParamsUBO, Casters) == 64, "five vec4 (std140)");

// GLSL mirror: kTileSamples (terrain_shadow_bake_steps.glsl) and kGE_TerrainShadowBlockLines (terrain_shadow.glsl).
// A workgroup of the second step stores one tile, and rows of tiles count from the map's first line.
constexpr uint32_t kTileSamples = 64u;
constexpr uint32_t kTileLines = 4u;
// One vec4 for each tile of a line (kTilesPerLine).
constexpr uint64_t kCarryBytesPerLine =
    CBTTerrain::kTerrainShadowLineCapacity / kTileSamples * sizeof(Mathematics::Vector4);

uint32_t TileRowsOf(const CBTTerrain::TerrainShadowLines& lines)
{
    const uint32_t end = lines.First + lines.Count;
    return (end + kTileLines - 1u) / kTileLines - lines.First / kTileLines;
}

// The carry buffer of a map of `side` lines. Every frame with a map imports it, so that the pool keeps it between
// bakes. Allocation: once for a side. Bound: 1 KiB a line, 4 MiB at a side of 4096. Each bake writes what it reads, so
// its contents need no clear.
RG::RGBuffer ImportCarries(RG::RGFrame& frame, uint32_t side)
{
    constexpr const char* kName = "TerrainShadow.Carries";
    Rendering::BufferDesc desc{};
    desc.size = kCarryBytesPerLine * side;
    desc.usage = static_cast<uint32_t>(Rendering::BufferUsage::Storage);
    desc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    desc.debugName = kName;
    return frame.ImportPersistentBuffer(kName, desc);
}

CBTTerrain::TerrainShadowExtent ExtentOf(const TerrainShadowBakeInputs& inputs, uint32_t heightWidth,
                                         uint32_t heightHeight)
{
    CBTTerrain::TerrainShadowExtent extent;
    extent.SizeX = inputs.SizeX;
    extent.SizeZ = inputs.SizeZ;
    extent.CellsX = heightWidth > 1u ? heightWidth - 1u : 0u;
    extent.CellsZ = heightHeight > 1u ? heightHeight - 1u : 0u;
    extent.HeightRange = inputs.HeightScale;
    return extent;
}

// The primary shadow-casting directional light's direction toward the light and tan of its angular
// radius, as the cascades and the ray-traced mask take them; false when the world has none.
bool SunTowardLight(Engine::Renderer::RenderServices& rs, uint64_t worldId, Mathematics::Vector3& out,
                    float& tanHalfAngle)
{
    const Engine::Renderer::ExtractedLight* primary =
        Engine::Renderer::SelectPrimaryDirectional(rs.GetWorldLights(worldId));
    if (!primary || primary->castsShadows == 0)
        return false;
    out = Mathematics::Vector3(-primary->directionWS[0], -primary->directionWS[1], -primary->directionWS[2]);
    tanHalfAngle = Engine::Renderer::ResolveShadowTanHalfAngle(primary->shadowAngularDiameter);
    return true;
}
} // namespace

TerrainShadowBake::MapSet::MapSet(TerrainShadowFieldLit::Kernel& fieldKernel, const char* mapName,
                                  const char* groundName, const char* fieldName)
    : MapName(mapName), GroundName(groundName), FieldLit(fieldKernel, fieldName)
{
}

TerrainShadowBake::TerrainShadowBake()
    : m_Sets{{{m_FieldLitKernel, "TerrainShadow.ClearanceMap.0", "TerrainShadow.GroundMap.0",
               "TerrainShadow.FieldLit.0"},
              {m_FieldLitKernel, "TerrainShadow.ClearanceMap.1", "TerrainShadow.GroundMap.1",
               "TerrainShadow.FieldLit.1"}}}
{
}

TerrainShadowBake::~TerrainShadowBake() = default;

TerrainShadowBakeInputs TerrainShadowBake::GeometryOf(const CBTTerrain::CBTFrameParams& params)
{
    TerrainShadowBakeInputs inputs;
    // The world corner in double: the shadow grid subtracts the render origin from it itself.
    const Mathematics::WorldPosition corner = CBTTerrain::PlanarTerrainCorner(params);
    inputs.TerrainX = corner.X;
    inputs.TerrainZ = corner.Z;
    inputs.BaseY = params.TerrainSize[3];
    inputs.SizeX = params.TerrainSize[0];
    inputs.SizeZ = params.TerrainSize[1];
    inputs.CasterSizeX = inputs.SizeX * std::min(params.SurfaceExtent.x, 1.0f);
    inputs.CasterSizeZ = inputs.SizeZ * std::min(params.SurfaceExtent.y, 1.0f);
    inputs.HeightScale = params.TerrainSize[2];
    return inputs;
}

void TerrainShadowBake::DeclareForView(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame,
                                       Rendering::ViewId viewId, uint64_t worldId,
                                       const TerrainShadowBakeInputs& inputs)
{
    if (m_Frame.Graph != &frame || m_Frame.FrameIndex != frame.FrameIndex())
    {
        m_Frame = FrameMap{};
        m_Frame.Graph = &frame;
        m_Frame.FrameIndex = frame.FrameIndex();
        m_Frame.Present = DeclareFrameMap(rs, frame, worldId, inputs);
        if (!m_Frame.Present)
            Release(rs);
    }
    if (m_Frame.Present)
        Publish(rs, frame, viewId, inputs);
}

void TerrainShadowBake::OnDeviceRebuilt()
{
    // Nothing is destroyed here: the rebuild already freed the pipelines, the sampler and the pool's
    // maps, and these handles only look valid.
    m_TextureSteps = {};
    m_PagedSteps = {};
    m_HeightSampler = {};
    m_MapSide = 0;
    // A map and height texture re-created on the rebuilt device may come back with the handle ids the
    // record holds, which would make the next frame's inputs compare equal and skip the bake.
    for (MapSet& set : m_Sets)
    {
        set.Map = {};
        set.Ground = {};
        set.FieldLit.OnDeviceRebuilt();
    }
    m_Published = 0;
    m_SpreadSetMade = false;
    m_Baked.reset();
    m_Spread.reset();
    m_SunHistoryCount = 0u;
    m_PendingPublished.reset();
    m_PendingPart.reset();
    m_RecordSkipLogged.store(false, std::memory_order_relaxed);
    m_Frame = FrameMap{};
}

void TerrainShadowBake::Release(Engine::Renderer::RenderServices& rs)
{
    // On a frame with no map the pool may age the textures out: their slots are dropped first, so they
    // never describe a freed image, and the next maps register afresh.
    for (MapSet& set : m_Sets)
    {
        for (BindlessMap* slot : {&set.Map, &set.Ground})
        {
            if (slot->Texture.IsValid())
                rs.Textures().InvalidateBindless(slot->Texture);
            *slot = {};
        }
        set.FieldLit.Release(rs);
    }
    // The second set is not imported again until the next spread, so the pool can age it out.
    m_SpreadSetMade = false;
    m_Spread.reset();
    m_SunHistoryCount = 0u;
}

const TerrainShadowBake::BakeSteps* TerrainShadowBake::EnsureSteps(Rendering::IDevice& device, bool paged)
{
    BakeSteps& steps = paged ? m_PagedSteps : m_TextureSteps;
    const size_t unusedBindings = paged ? 0u : 1u; // the page slot
    const bool scan = EnsureStep(device, steps.Scan, paged ? "terrain_shadow_scan_paged" : "terrain_shadow_scan",
                                 paged ? "TerrainShadow.ScanPaged" : "TerrainShadow.Scan",
                                 std::span(kScanBindings).first(kScanBindings.size() - unusedBindings));
    const bool store = EnsureStep(device, steps.Store, paged ? "terrain_shadow_bake_paged" : "terrain_shadow_bake",
                                  paged ? "TerrainShadow.BakePaged" : "TerrainShadow.Bake",
                                  std::span(kStoreBindings).first(kStoreBindings.size() - unusedBindings));
    return scan && store ? &steps : nullptr;
}

bool TerrainShadowBake::EnsureStep(Rendering::IDevice& device, BakeStep& step, const char* package,
                                   const char* debugName, std::span<const std::string_view> bindings)
{
    const TerrainBakeKernel* loaded =
        EnsureTerrainBakeKernel(device, step.Kernel, m_HeightSampler, "TerrainShadowBake", package, debugName,
                                "TerrainShadow.Height", "the terrain casts no shadow", bindings);
    // The record step passes this desc as it is: a copy of the layout's bindings would request memory every bake.
    if (loaded && step.Set0.layout.bindings.empty())
    {
        step.Set0.layout = loaded->Set0Layout;
        step.Set0.transient = true;
        step.Set0.debugName = debugName;
    }
    return loaded != nullptr;
}

RG::RGTexture TerrainShadowBake::ImportMap(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame, const char* name,
                                           Rendering::TextureFormat format, uint32_t side, BindlessMap& slot,
                                           bool& fresh)
{
    Rendering::TextureDesc desc{};
    desc.width = side;
    desc.height = side;
    desc.depth = 1;
    desc.mipLevels = 1;
    desc.arrayLayers = 1;
    desc.sampleCount = 1;
    desc.format = static_cast<uint32_t>(format);
    desc.usage = static_cast<uint32_t>(Rendering::TextureUsage::UnorderedAccess |
                                       Rendering::TextureUsage::ShaderResource |
                                       Rendering::TextureUsage::TransferSrc | Rendering::TextureUsage::TransferDst);
    // GENERAL for its whole lifetime: the bake stores to it and every receiver samples it through
    // the bindless array, so the sampled descriptor claims GENERAL rather than ping-ponging layouts.
    desc.sampledInGeneralLayout = true;
    desc.initialState = Rendering::ResourceState::UnorderedAccess;
    desc.debugName = name;
    const RG::RGTexture map = frame.ImportPersistentTexture(name, desc, &fresh);
    if (!map.IsValid())
        return {};

    // A new physical (first use, a resize, a device rebuild, an age-out) drops the old bindless slot
    // before registering the new one, so the slot never outlives the image it describes.
    const Rendering::TextureHandle physical = frame.PhysicalTexture(map);
    if (physical != slot.Texture)
    {
        if (slot.Texture.IsValid())
            rs.Textures().InvalidateBindless(slot.Texture);
        slot.Texture = physical;
        slot.BindlessIndex = physical.IsValid() ? rs.Textures().GetBindlessIndex(physical) : 0u;
    }
    return map;
}

bool TerrainShadowBake::DeclareFrameMap(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame,
                                        uint64_t worldId, const TerrainShadowBakeInputs& inputs)
{
    Rendering::IDevice* device = rs.GetDevice();
    const TerrainShadowSource& source = inputs.Source;
    if (!device || !source.CastShadows || !source.HeightTexture.IsValid() || !rs.Textures().IsBindlessEnabled())
        return false;
    Mathematics::Vector3 towardSun;
    float tanHalfAngle = 0.0f;
    if (!SunTowardLight(rs, worldId, towardSun, tanHalfAngle))
        return false;

    // The height texture's size is the lattice, paged or not (the pages share it).
    uint32_t heightWidth = 0;
    uint32_t heightHeight = 0;
    device->GetTextureSize(source.HeightTexture, heightWidth, heightHeight);
    const CBTTerrain::TerrainShadowExtent extent = ExtentOf(inputs, heightWidth, heightHeight);
    const std::optional<CBTTerrain::TerrainShadowGrid> grid = CBTTerrain::ComputeTerrainShadowGrid(extent, towardSun, tanHalfAngle);
    const uint32_t side = CBTTerrain::TerrainShadowMapSide(extent);
    if (!grid || side == 0u)
        return false;
    RecordSun(towardSun, frame.FrameIndex(), *grid, extent, tanHalfAngle);
    const bool paged = source.IsPaged();
    const BakeSteps* steps = EnsureSteps(*device, paged);
    if (!steps)
        return false;

    MapSet& published = m_Sets[m_Published];
    RG::RGTexture map{};
    RG::RGTexture ground{};
    bool freshPublished = false;
    if (!ImportSet(rs, frame, published, side, map, ground, freshPublished))
        return false;
    m_MapSide = side;
    const RG::RGBuffer carries = ImportCarries(frame, side);
    // The second set stays imported once made, so that the pool keeps it between spreads.
    MapSet& spreadSet = m_Sets[1u - m_Published];
    RG::RGTexture spreadMap{};
    RG::RGTexture spreadGround{};
    bool freshSpreadSet = false;
    if (m_SpreadSetMade && !ImportSet(rs, frame, spreadSet, side, spreadMap, spreadGround, freshSpreadSet))
        return false;
    SettlePendingBakes();
    if (freshPublished)
        m_Baked.reset();
    if (freshSpreadSet && m_Spread)
        m_Spread->NextLine = 0u;

    const uint64_t heightSource = paged ? source.PageCache.id : source.HeightTexture.id;
    const BakeKey current{*grid, extent, heightSource, paged, published.Map.Texture.id, published.Ground.Texture.id};
    // The published set holds this terrain while its bake differs from the current key in the sun alone.
    BakeKey held = current;
    if (m_Baked)
        held.Grid = m_Baked->Grid;
    const bool holdsTerrain = m_Baked && *m_Baked == held;
    const float move = holdsTerrain ? CBTTerrain::TerrainShadowTipMoveTexels(held.Grid, current.Grid, extent)
                                    : std::numeric_limits<float>::infinity();
    if (m_Spread)
        RewindSpreadForEdit(inputs);
    const bool bakeAllLines = ScheduleBake(current, move, extent, tanHalfAngle);

    if (m_Spread && !m_SpreadSetMade)
    {
        // Allocation: the second set is made here, at the first bake of more than one part, once until Release. Bound:
        // one set of the published set's size, side^2 x 9.3 bytes (8 of maps, 1.3 of lit field and its levels): 37 MiB
        // at a side of 2048, 149 MiB at 4096. This frame clears the set and bakes the spread's first part into it.
        if (!ImportSet(rs, frame, spreadSet, side, spreadMap, spreadGround, freshSpreadSet))
            return false;
        m_SpreadSetMade = true;
    }
    if (m_Spread && DeclareSpreadPart(rs, frame, *steps, spreadMap, spreadGround, carries, side, inputs))
    {
        // The sets swapped: the receivers read the spread's set from this frame, and the other set waits for the
        // next spread.
        m_Sets[1u - m_Published].FieldLit.Keep(rs, frame, side);
        m_Frame.Map = spreadMap;
        m_Frame.Ground = spreadGround;
        m_Frame.Grid = m_Baked->Grid;
        m_Frame.FieldLit = m_Sets[m_Published].FieldLit.Field().IsValid();
        return true;
    }
    if (!m_Spread && m_SpreadSetMade)
        spreadSet.FieldLit.Keep(rs, frame, side);

    // Every line, the lit field and the receivers use the published set's grid: a held grid is the one the map holds.
    m_Frame.Map = map;
    m_Frame.Ground = ground;
    m_Frame.Grid = bakeAllLines ? current.Grid : held.Grid;
    const CBTTerrain::TerrainShadowLines lines =
        bakeAllLines ? CBTTerrain::TerrainShadowLines{0u, current.Grid.SamplesV}
                     : CBTTerrain::TerrainShadowDirtyLines(m_Frame.Grid, extent, inputs.DirtyMinU, inputs.DirtyMinV,
                                                           inputs.DirtyMaxU, inputs.DirtyMaxV);
    CBTTerrain::TerrainShadowLines bakedLines{};
    if (lines.Count > 0u)
    {
        // The published set counts as baked only while its bakes report that they recorded (SettlePendingBakes).
        const uint64_t serial = ++m_NextBakeSerial;
        if (DeclareBakePass(frame, *steps, map, ground, carries, m_Frame.Grid, inputs, lines, serial,
                            m_RecordedPublishedSerial))
        {
            m_PendingPublished = PendingBake{serial, lines, bakeAllLines, false};
            bakedLines = lines;
            if (bakeAllLines)
                m_Baked = current;
        }
        else
        {
            m_Baked.reset();
        }
    }
    m_Frame.FieldLit = published.FieldLit.Declare(rs, frame, map, side, m_Frame.Grid, bakedLines, bakeAllLines);
    return true;
}

bool TerrainShadowBake::ImportSet(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame, MapSet& set, uint32_t side,
                                  RG::RGTexture& map, RG::RGTexture& ground, bool& fresh)
{
    bool freshMap = false;
    bool freshGround = false;
    map = ImportMap(rs, frame, set.MapName, Rendering::TextureFormat::R16G16_FLOAT, side, set.Map, freshMap);
    ground = ImportMap(rs, frame, set.GroundName, Rendering::TextureFormat::R32_FLOAT, side, set.Ground, freshGround);
    if (!map.IsValid() || !ground.IsValid() || set.Map.BindlessIndex == 0u || set.Ground.BindlessIndex == 0u)
        return false;
    // A receiver never reads a map that nothing wrote: a new image holds no terrain shadow until a bake runs.
    fresh = freshMap || freshGround;
    if (fresh)
    {
        DeclareNewMapsClear(frame, map, ground);
        frame.MarkPersistentTextureInitialized(map);
        frame.MarkPersistentTextureInitialized(ground);
    }
    return true;
}

void TerrainShadowBake::RecordSun(const Mathematics::Vector3& towardSun, uint64_t frameIndex,
                                  const CBTTerrain::TerrainShadowGrid& grid,
                                  const CBTTerrain::TerrainShadowExtent& extent, float tanHalfAngle)
{
    if (m_SunHistoryCount > 0u)
    {
        const std::optional<CBTTerrain::TerrainShadowGrid> last = CBTTerrain::ComputeTerrainShadowGrid(
            extent, m_SunHistory[m_SunHistoryCount - 1u].TowardSun, tanHalfAngle);
        if (!last || CBTTerrain::TerrainShadowTipMoveTexels(*last, grid, extent) >= CBTTerrain::kTerrainShadowJumpTexels)
            m_SunHistoryCount = 0u;
    }
    if (m_SunHistoryCount == m_SunHistory.size())
    {
        std::move(m_SunHistory.begin() + 1, m_SunHistory.end(), m_SunHistory.begin());
        --m_SunHistoryCount;
    }
    m_SunHistory[m_SunHistoryCount++] = CBTTerrain::TerrainShadowSunSample{towardSun, frameIndex};
}

void TerrainShadowBake::RewindSpreadForEdit(const TerrainShadowBakeInputs& inputs)
{
    SpreadBake& spread = *m_Spread;
    const CBTTerrain::TerrainShadowLines dirty = CBTTerrain::TerrainShadowDirtyLines(
        spread.Key.Grid, spread.Key.Extent, inputs.DirtyMinU, inputs.DirtyMinV, inputs.DirtyMaxU, inputs.DirtyMaxV);
    if (dirty.Count > 0u && dirty.First < spread.NextLine)
        spread.NextLine = dirty.First;
}

bool TerrainShadowBake::ScheduleBake(const BakeKey& current, float move, const CBTTerrain::TerrainShadowExtent& extent,
                                     float tanHalfAngle)
{
    // A first bake, or a new terrain or height source: every line in this frame.
    if (!std::isfinite(move))
    {
        m_Spread.reset();
        return true;
    }
    if (m_Spread)
    {
        // The receivers read the published map until the spread's last part, and the spread's map from then. A sun
        // that turned or stopped can leave the spread's map a jump away: the spread then starts again from the plan.
        const CBTTerrain::TerrainShadowGrid& grid = m_Spread->Key.Grid;
        const CBTTerrain::TerrainShadowLines part =
            CBTTerrain::TerrainShadowSpreadPart(grid.SamplesV, m_Spread->Parts, m_Spread->NextLine);
        const bool lastPart = part.First + part.Count >= grid.SamplesV;
        const float shown = lastPart ? CBTTerrain::TerrainShadowTipMoveTexels(grid, current.Grid, extent) : move;
        if (shown < CBTTerrain::kTerrainShadowJumpTexels)
            return false;
        m_Spread.reset();
    }
    // The published map is a jump away: every line in this frame.
    if (move >= CBTTerrain::kTerrainShadowJumpTexels)
        return true;
    const CBTTerrain::TerrainShadowBakePlan plan = CBTTerrain::PlanTerrainShadowBake(
        std::span<const CBTTerrain::TerrainShadowSunSample>(m_SunHistory.data(), m_SunHistoryCount), m_Baked->Grid,
        extent, tanHalfAngle);
    if (plan.Action != CBTTerrain::TerrainShadowBakeAction::Spread)
        return plan.Action == CBTTerrain::TerrainShadowBakeAction::AllLines;
    const std::optional<CBTTerrain::TerrainShadowGrid> spreadGrid =
        CBTTerrain::ComputeTerrainShadowGrid(extent, plan.TowardSun, tanHalfAngle);
    if (!spreadGrid)
        return true;
    BakeKey key = current;
    key.Grid = *spreadGrid;
    key.Map = 0u;
    key.Ground = 0u;
    m_Spread = SpreadBake{key, plan.Parts, 0u};
    return false;
}

bool TerrainShadowBake::DeclareSpreadPart(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame,
                                          const BakeSteps& steps, RG::RGTexture map, RG::RGTexture ground,
                                          RG::RGBuffer carries, uint32_t side, const TerrainShadowBakeInputs& inputs)
{
    SpreadBake& spread = *m_Spread;
    MapSet& target = m_Sets[1u - m_Published];
    const CBTTerrain::TerrainShadowGrid& grid = spread.Key.Grid;
    const CBTTerrain::TerrainShadowLines part =
        CBTTerrain::TerrainShadowSpreadPart(grid.SamplesV, spread.Parts, spread.NextLine);
    const uint64_t serial = ++m_NextBakeSerial;
    if (part.Count == 0u ||
        !DeclareBakePass(frame, steps, map, ground, carries, grid, inputs, part, serial, m_RecordedPartSerial))
    {
        target.FieldLit.Keep(rs, frame, side);
        return false;
    }
    spread.NextLine = part.First + part.Count;
    const bool complete = spread.NextLine >= grid.SamplesV;
    m_PendingPart = PendingBake{serial, part, false, complete};
    target.FieldLit.DeclareSpreadPart(rs, frame, map, side, grid, part, complete);
    if (!complete)
        return false;
    BakeKey baked = spread.Key;
    baked.Map = target.Map.Texture.id;
    baked.Ground = target.Ground.Texture.id;
    m_Baked = baked;
    m_Published = 1u - m_Published;
    m_Spread.reset();
    return true;
}

void TerrainShadowBake::DeclareNewMapsClear(RG::RGFrame& frame, RG::RGTexture map, RG::RGTexture ground)
{
    frame.AddPass(
        "TerrainShadow.ClearNewMaps", kBakePhase,
        [&](RG::RGPassBuilder& p)
        {
            p.Write(map, RG::RGTextureWrite::CopyDst);
            p.Write(ground, RG::RGTextureWrite::CopyDst);
        },
        [map, ground](RG::RGContext& ctx)
        {
            if (!ctx.Cmd)
                return;
            ctx.Cmd->ClearColorImageSubresource(ctx.GetTexture(map), 0, 0, ColorLinear(kNoShadowClearance, 0.0f, 0.0f, 0.0f));
            ctx.Cmd->ClearColorImageSubresource(ctx.GetTexture(ground), 0, 0, ColorLinear(0.0f, 0.0f, 0.0f, 0.0f));
        });
}

bool TerrainShadowBake::DeclareBakePass(RG::RGFrame& frame, const BakeSteps& steps, RG::RGTexture map,
                                        RG::RGTexture ground, RG::RGBuffer carries,
                                        const CBTTerrain::TerrainShadowGrid& grid,
                                        const TerrainShadowBakeInputs& inputs, CBTTerrain::TerrainShadowLines lines,
                                        uint64_t serial, std::atomic<uint64_t>& recorded)
{
    auto ub = frame.AllocUpload<BakeParamsUBO>();
    if (!ub.Valid())
        return false;
    BakeParamsUBO params{};
    params.CenterTerrain[0] = 0.5f * inputs.SizeX;
    params.CenterTerrain[1] = 0.5f * inputs.SizeZ;
    params.CenterTerrain[2] = inputs.SizeX;
    params.CenterTerrain[3] = inputs.SizeZ;
    params.SunTexel[0] = grid.SunX;
    params.SunTexel[1] = grid.SunZ;
    params.SunTexel[2] = grid.TanElevation;
    params.SunTexel[3] = grid.Texel;
    params.Range[0] = grid.UMin;
    params.Range[1] = grid.VMin;
    params.Range[2] = static_cast<float>(grid.SamplesU);
    params.Range[3] = static_cast<float>(grid.SamplesV);
    params.Bake[0] = static_cast<float>(lines.First);
    params.Bake[1] = inputs.HeightScale;
    params.Bake[2] = grid.TanLowerEdge;
    params.Bake[3] = static_cast<float>(lines.First + lines.Count);
    params.Casters = Mathematics::Vector4(inputs.CasterSizeX, inputs.CasterSizeZ, 0.0f, 0.0f);
    *ub.Ptr = params;

    // The height source the CBT draw reads this frame: the height page cache when paged, else the height texture.
    const TerrainShadowSource& source = inputs.Source;
    const bool paged = source.IsPaged();
    BakeRecord record{};
    record.Steps = &steps;
    record.Height = frame.ImportExternalTexture("CBT.HeightSource", paged ? source.PageCache : source.HeightTexture,
                                                Rendering::ResourceState::ShaderResource);
    record.Map = map;
    record.Ground = ground;
    record.Carries = carries;
    record.CarryBytes = kCarryBytesPerLine * m_MapSide;
    record.Params = ub.Buffer;
    record.ParamsOffset = ub.Offset;
    if (paged)
    {
        record.PageSlot = source.PageSlotBuffer;
        record.PageSlotOffset = source.PageSlotOffset;
        record.PageSlotBytes = source.PageSlotBytes;
    }
    record.Lines = lines.Count;
    record.TilesPerLine = (grid.SamplesU + kTileSamples - 1u) / kTileSamples;
    record.TileRows = TileRowsOf(lines);
    record.Serial = serial;
    record.Recorded = &recorded;
    const RG::RGPass bake = frame.AddPass(
        "TerrainShadow.Bake", kBakePhase,
        [&](RG::RGPassBuilder& p)
        {
            p.Read(record.Height, RG::RGTextureRead::SampledCompute);
            p.Write(map, RG::RGTextureWrite::Storage);
            p.Write(ground, RG::RGTextureWrite::Storage);
            p.Write(carries, RG::RGBufferWrite::Storage);
        },
        [this, record](RG::RGContext& ctx)
        {
            if (RecordBake(ctx, record))
                record.Recorded->store(record.Serial, std::memory_order_release);
            else if (!m_RecordSkipLogged.exchange(true, std::memory_order_relaxed))
                Logger::Log::Error("TerrainShadowBake: the bake could not bind its resources or its pipeline when "
                                   "it recorded; it is declared again in the next frame");
        });
    if (inputs.HeightUploadPass != RG::kInvalidId && bake.IsValid())
        frame.AddOrderingEdge(RG::RGPass{inputs.HeightUploadPass}, bake);
    return true;
}

bool TerrainShadowBake::RecordBake(RG::RGContext& ctx, const BakeRecord& record) const
{
    Rendering::IDevice* dev = ctx.GetDevice();
    auto* cl = ctx.Cmd;
    if (!dev || !cl || !ctx.GetTexture(record.Height).IsValid() || !ctx.GetTexture(record.Map).IsValid() ||
        !ctx.GetTexture(record.Ground).IsValid() || !ctx.GetBuffer(record.Carries).IsValid())
        return false;
    const BoundStep scan = BindStep(ctx, record, record.Steps->Scan, false);
    const BoundStep store = BindStep(ctx, record, record.Steps->Store, true);
    if (!scan.Pipeline.IsValid() || !store.Pipeline.IsValid())
        return false;
    cl->SetMarker("TerrainShadow.Bake");
    cl->SetPipeline(scan.Pipeline);
    cl->BindDescriptorSet(0, scan.Set0, scan.Pipeline);
    cl->Dispatch(record.Lines, 1, 1);
    // The second step reads the carries that the first one wrote.
    cl->Barrier(Rendering::ResourceBarrier::CreateMemoryBarrier(
        static_cast<uint64_t>(Rendering::PipelineStageMask::ComputeShader),
        static_cast<uint64_t>(Rendering::PipelineStageMask::ComputeShader),
        static_cast<uint64_t>(Rendering::ResourceAccessMask::ShaderWrite),
        static_cast<uint64_t>(Rendering::ResourceAccessMask::ShaderRead)));
    cl->SetPipeline(store.Pipeline);
    cl->BindDescriptorSet(0, store.Set0, store.Pipeline);
    cl->Dispatch(record.TilesPerLine, record.TileRows, 1);
    return true;
}

TerrainShadowBake::BoundStep TerrainShadowBake::BindStep(RG::RGContext& ctx, const BakeRecord& record,
                                                         const BakeStep& step, bool storesMaps) const
{
    Rendering::IDevice* dev = ctx.GetDevice();
    const Rendering::DescriptorSetHandle ds = dev->CreateDescriptorSet(step.Set0);
    Rendering::NamedDescriptorWriter wd(dev, ds, *step.Kernel.Meta, 0);
    wd.AddUniformBuffer("TerrainShadowBakeParams", record.Params, record.ParamsOffset, sizeof(BakeParamsUBO));
    wd.AddCombinedImageSampler("uHeight", ctx.GetTexture(record.Height), m_HeightSampler);
    if (!wd.TryAddStorageBuffer(kCarriesBinding, ctx.GetBuffer(record.Carries), 0u, record.CarryBytes))
        return {};
    if (record.PageSlot.IsValid() &&
        !wd.TryAddStorageBuffer(kPageSlotBinding, record.PageSlot, record.PageSlotOffset, record.PageSlotBytes))
        return {};
    if (storesMaps && (!wd.TryAddStorageImage("uClearance", ctx.GetTexture(record.Map)) ||
                       !wd.TryAddStorageImage("uGround", ctx.GetTexture(record.Ground))))
        return {};
    wd.Flush();
    return {ctx.GetOrCreatePipelineVariant(step.Kernel.PipelineId), ds};
}

void TerrainShadowBake::SettlePendingBakes()
{
    if (m_PendingPublished)
    {
        if (m_RecordedPublishedSerial.load(std::memory_order_acquire) != m_PendingPublished->Serial)
            m_Baked.reset();
        m_PendingPublished.reset();
    }
    if (m_PendingPart)
    {
        if (m_RecordedPartSerial.load(std::memory_order_acquire) != m_PendingPart->Serial)
        {
            // A last part publishes its set when it is declared: that set bakes again in full.
            if (m_PendingPart->LastPart)
                m_Baked.reset();
            else if (m_Spread)
                m_Spread->NextLine = std::min(m_Spread->NextLine, m_PendingPart->Lines.First);
        }
        m_PendingPart.reset();
    }
}

void TerrainShadowBake::Publish(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame, Rendering::ViewId viewId,
                                const TerrainShadowBakeInputs& inputs)
{
    auto* shadows = rs.GetFeature<Engine::Renderer::ShadowMapRenderFeature>();
    if (!shadows)
        return;
    // The view's shading passes sample the maps through the bindless array; the world pass declares
    // the reads so the graph orders them after this frame's bake.
    const MapSet& set = m_Sets[m_Published];
    rs.EmitForwardSampledRead(frame, viewId, m_Frame.Map);
    rs.EmitForwardSampledRead(frame, viewId, m_Frame.Ground);
    if (m_Frame.FieldLit)
        rs.EmitForwardSampledRead(frame, viewId, set.FieldLit.Field());

    Engine::Renderer::TerrainShadowMap published{};
    published.Map = m_Frame.Map;
    published.MapTexture = set.Map.Texture;
    published.MapBindlessIndex = set.Map.BindlessIndex;
    published.MapSide = m_MapSide;
    published.Ground = m_Frame.Ground;
    published.GroundBindlessIndex = set.Ground.BindlessIndex;
    published.TerrainX = inputs.TerrainX;
    published.TerrainZ = inputs.TerrainZ;
    published.BaseY = inputs.BaseY;
    published.ExtentX = inputs.CasterSizeX;
    published.ExtentZ = inputs.CasterSizeZ;
    published.HeightSpanX = inputs.SizeX;
    published.HeightSpanZ = inputs.SizeZ;
    published.SunX = m_Frame.Grid.SunX;
    published.SunZ = m_Frame.Grid.SunZ;
    published.TanElevation = m_Frame.Grid.TanElevation;
    published.Texel = m_Frame.Grid.Texel;
    published.UMin = m_Frame.Grid.UMin;
    published.VMin = m_Frame.Grid.VMin;
    published.SamplesU = static_cast<float>(m_Frame.Grid.SamplesU);
    published.SamplesV = static_cast<float>(m_Frame.Grid.SamplesV);
    published.DrawLevelScale = inputs.DrawLevelScale;
    if (m_Frame.FieldLit)
    {
        published.FieldLit = set.FieldLit.Field();
        published.FieldLitBindlessIndex = set.FieldLit.BindlessIndex();
        published.FieldLitLevels = set.FieldLit.Levels();
    }
    shadows->PublishTerrainShadowMap(viewId, frame.FrameIndex(), published, rs);
}

} // namespace GameEngine::CBTTerrainECS
