#include "CBTTerrainECS/TerrainShadowFieldLit.h"

#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Core/BarrierMapping.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <string>

namespace GameEngine::CBTTerrainECS
{

namespace
{
namespace RG = Rendering::RenderGraph;

// After the clearance bake (TerrainShadowBake, kEarlySetup + 2), ahead of every shading pass.
constexpr int32_t kRebuildPhase = Rendering::PassPhase::kEarlySetup + 3;
constexpr uint32_t kGroupSide = 8u; // terrain_shadow_field_lit.comp local size
constexpr uint32_t kMaxFieldLevels = 16u;
static_assert(static_cast<uint32_t>(std::bit_width(CBTTerrain::kTerrainShadowMaxSide / 2u)) <= kMaxFieldLevels);

// GLSL mirror: TerrainShadowFieldLitParams in terrain_shadow_field_lit.comp (std140).
struct LevelParamsUBO
{
    uint32_t Level[4];        // the level written; the map's samples per line and lines in use; unused
    Mathematics::Vector4 Map; // the map's texel (meters between samples); unused
    uint32_t Band[4];         // first col, end col, first row, end row (exclusive) at this level
};
static_assert(sizeof(LevelParamsUBO) == 48 && offsetof(LevelParamsUBO, Map) == 16 &&
                  offsetof(LevelParamsUBO, Band) == 32,
              "must match terrain_shadow_field_lit.comp's TerrainShadowFieldLitParams");

struct LevelDispatch
{
    Rendering::BufferHandle Params{};
    uint64_t ParamsOffset = 0;
    uint32_t GroupsX = 0;
    uint32_t GroupsY = 0;
};

struct RebuildRecord
{
    RG::RGTexture Map{};
    std::array<LevelDispatch, kMaxFieldLevels> Levels{};
    uint32_t DispatchCount = 0;
    uint64_t Serial = 0;
    bool Full = false;
};
} // namespace

TerrainShadowFieldLit::TerrainShadowFieldLit(Kernel& kernel, const char* textureName)
    : m_Kernel(kernel), m_TextureName(textureName)
{
}

TerrainShadowFieldLit::~TerrainShadowFieldLit() = default;

bool TerrainShadowFieldLit::Declare(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame, RG::RGTexture map,
                                    uint32_t mapSide, const CBTTerrain::TerrainShadowGrid& grid,
                                    CBTTerrain::TerrainShadowLines bakedLines, bool fullRebuild)
{
    m_Field = {};
    m_LastRecorded = {};
    SettlePendingRebuild();
    const bool mapChanged = fullRebuild || bakedLines.Count > 0u;
    bool fresh = false;
    const RG::RGTexture field = ImportField(rs, frame, mapSide, fresh);
    if (!field.IsValid())
        return RefuseDeclare(mapChanged);

    const BuiltKey currentKey{mapSide, grid.SamplesU, grid.SamplesV, grid.Texel};
    if (fresh)
        m_Built.reset();
    const bool needFull = fullRebuild || m_FullRebuildRequired || !m_Built || !(*m_Built == currentKey);
    const bool needPartial = !needFull && bakedLines.Count > 0u;
    if (needFull || needPartial)
    {
        const uint64_t serial = ++m_NextSerial;
        RebuildBand band{{0u, grid.SamplesU}, bakedLines, needFull};
        if (needFull && m_Built && m_Built->MapSide == mapSide)
        {
            // Outside both grids MapSample returns (1, 0), which stays constant through every mip.
            // Cover the old grid as well so that a smaller grid clears the shadows it leaves behind.
            band.Cols.Count = std::max(m_Built->SamplesU, grid.SamplesU);
            band.Rows = {0u, std::max(m_Built->SamplesV, grid.SamplesV)};
            band.Full = band.Cols.Count == mapSide && band.Rows.Count == mapSide;
        }
        const RebuildDeclare result = DeclareRebuildPass(frame, map, field, mapSide, grid, band, serial);
        if (result == RebuildDeclare::Failed)
        {
            m_FullRebuildRequired = true;
            m_Built.reset();
            if (fresh)
                return false;
        }
        else if (result == RebuildDeclare::Declared)
        {
            m_PendingSerial = serial;
            m_FullRebuildRequired = false;
            m_Built = currentKey;
            if (needFull)
                frame.MarkPersistentTextureInitialized(field);
        }
    }
    m_Field = field;
    return true;
}

bool TerrainShadowFieldLit::DeclareSpreadPart(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame,
                                              RG::RGTexture map, uint32_t mapSide,
                                              const CBTTerrain::TerrainShadowGrid& grid,
                                              CBTTerrain::TerrainShadowLines part, bool lastPart)
{
    m_Field = {};
    m_LastRecorded = {};
    SettlePendingRebuild();
    bool fresh = false;
    const RG::RGTexture field = ImportField(rs, frame, mapSide, fresh);
    if (!field.IsValid())
        return RefuseDeclare(true);

    // A texel that reads lines of two parts is written again by the later part, after all its lines are baked. Every
    // column, and with the last part every row to the end, so that no texel keeps what an earlier grid left.
    const bool fromStart = fresh || m_FullRebuildRequired;
    const uint32_t firstRow = fromStart ? 0u : part.First;
    const uint32_t endRow = lastPart ? mapSide : part.First + part.Count;
    const RebuildBand band{{0u, mapSide}, {firstRow, endRow > firstRow ? endRow - firstRow : 0u}, fromStart && lastPart};
    const uint64_t serial = ++m_NextSerial;
    if (DeclareRebuildPass(frame, map, field, mapSide, grid, band, serial) == RebuildDeclare::Failed)
        return RefuseDeclare(true);
    m_PendingSerial = serial;
    m_FullRebuildRequired = false;
    m_Built = BuiltKey{mapSide, grid.SamplesU, grid.SamplesV, grid.Texel};
    // The spread writes every texel before the field is published; later parts need not rebuild from the start.
    frame.MarkPersistentTextureInitialized(field);
    m_Field = field;
    return true;
}

bool TerrainShadowFieldLit::Keep(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame, uint32_t mapSide)
{
    m_Field = {};
    m_LastRecorded = {};
    SettlePendingRebuild();
    bool fresh = false;
    m_Field = ImportField(rs, frame, mapSide, fresh);
    if (fresh)
    {
        m_FullRebuildRequired = true;
        m_Built.reset();
    }
    return m_Field.IsValid();
}

RG::RGTexture TerrainShadowFieldLit::ImportField(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame,
                                                 uint32_t mapSide, bool& fresh)
{
    Rendering::IDevice* device = rs.GetDevice();
    const uint32_t side = CBTTerrain::TerrainShadowFieldSide(mapSide);
    const uint32_t levels = CBTTerrain::TerrainShadowFieldLevels(mapSide);
    if (!device || side == 0u || levels == 0u || !EnsurePipeline(*device))
        return {};

    Rendering::TextureDesc desc{};
    desc.width = side;
    desc.height = side;
    desc.depth = 1;
    desc.mipLevels = levels;
    desc.arrayLayers = 1;
    desc.sampleCount = 1;
    desc.format = static_cast<uint32_t>(Rendering::TextureFormat::R16G16_FLOAT);
    desc.usage = static_cast<uint32_t>(Rendering::TextureUsage::UnorderedAccess |
                                       Rendering::TextureUsage::ShaderResource |
                                       Rendering::TextureUsage::TransferSrc);
    // GENERAL for its whole lifetime, as the clearance map: the rebuild stores to it and every
    // receiver samples it through the bindless array.
    desc.sampledInGeneralLayout = true;
    desc.initialState = Rendering::ResourceState::UnorderedAccess;
    desc.debugName = m_TextureName;
    const RG::RGTexture field = frame.ImportPersistentTexture(m_TextureName, desc, &fresh);
    if (!field.IsValid())
        return {};

    const Rendering::TextureHandle physical = frame.PhysicalTexture(field);
    if (physical != m_Texture)
    {
        Release(rs);
        m_Texture = physical;
        m_BindlessIndex = physical.IsValid() ? rs.Textures().GetBindlessIndex(physical) : 0u;
        for (uint32_t level = 0; physical.IsValid() && level < levels; ++level)
        {
            Rendering::TextureViewDesc view{};
            view.baseMip = level;
            view.levelCount = 1;
            view.debugName = "TerrainShadow.FieldLit.Level";
            m_LevelViews.push_back(device->CreateTextureView(physical, view));
        }
        fresh = true;
    }
    m_Side = side;
    m_Levels = levels;
    if (m_BindlessIndex == 0u || m_LevelViews.size() != m_Levels)
        return {};
    return field;
}

void TerrainShadowFieldLit::SettlePendingRebuild()
{
    if (m_PendingSerial == 0u)
        return;
    if (m_RecordedSerial.load(std::memory_order_acquire) != m_PendingSerial)
    {
        m_FullRebuildRequired = true;
        m_Built.reset();
    }
    m_PendingSerial = 0u;
}

bool TerrainShadowFieldLit::RefuseDeclare(bool mapChanged)
{
    if (mapChanged)
    {
        m_FullRebuildRequired = true;
        m_Built.reset();
    }
    return false;
}

TerrainShadowFieldLit::RebuildDeclare TerrainShadowFieldLit::DeclareRebuildPass(
    RG::RGFrame& frame, RG::RGTexture map, RG::RGTexture field, uint32_t mapSide,
    const CBTTerrain::TerrainShadowGrid& grid, const RebuildBand& band, uint64_t serial)
{
    RebuildRecord record{};
    record.Map = map;
    record.Serial = serial;
    record.Full = band.Full;

    for (uint32_t level = 0; level < m_Levels; ++level)
    {
        const uint32_t levelSide = std::max(m_Side >> level, 1u);
        const CBTTerrain::TerrainShadowFieldRange xRange =
            band.Full ? CBTTerrain::TerrainShadowFieldRange{0u, levelSide}
                      : CBTTerrain::TerrainShadowFieldDirtyRange(mapSide, band.Cols, level);
        const CBTTerrain::TerrainShadowFieldRange yRange =
            band.Full ? CBTTerrain::TerrainShadowFieldRange{0u, levelSide}
                      : CBTTerrain::TerrainShadowFieldDirtyRange(mapSide, band.Rows, level);
        if (xRange.Empty() || yRange.Empty())
            break;

        auto ub = frame.AllocUpload<LevelParamsUBO>();
        if (!ub.Valid())
            return RebuildDeclare::Failed;
        *ub.Ptr = LevelParamsUBO{{level, grid.SamplesU, grid.SamplesV, 0u},
                                 {grid.Texel, 0.0f, 0.0f, 0.0f},
                                 {xRange.First, xRange.End, yRange.First, yRange.End}};
        LevelDispatch& d = record.Levels[level];
        d.Params = ub.Buffer;
        d.ParamsOffset = ub.Offset;
        d.GroupsX = (xRange.Count() + kGroupSide - 1u) / kGroupSide;
        d.GroupsY = (yRange.Count() + kGroupSide - 1u) / kGroupSide;
        record.DispatchCount = level + 1u;
    }

    if (record.DispatchCount == 0u)
        return RebuildDeclare::Nothing;

    frame.AddPass(
        "TerrainShadow.FieldLit", kRebuildPhase,
        [&](RG::RGPassBuilder& p)
        {
            p.Read(map, RG::RGTextureRead::Storage);
            p.Write(field, RG::RGTextureWrite::Storage);
        },
        [this, record](RG::RGContext& ctx)
        {
            Rendering::IDevice* dev = ctx.GetDevice();
            auto* cl = ctx.Cmd;
            const Rendering::TextureHandle mapTex = ctx.GetTexture(record.Map);
            if (!dev || !cl || !mapTex.IsValid())
                return;
            const Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(m_Kernel.PipelineId);
            if (!pipe.IsValid())
                return;
            cl->SetMarker("TerrainShadow.FieldLit");
            cl->SetPipeline(pipe);
            uint64_t workgroups = 0;
            for (uint32_t level = 0; level < record.DispatchCount; ++level)
            {
                const LevelDispatch& d = record.Levels[level];
                const Rendering::DescriptorSetHandle ds = dev->CreateDescriptorSet(m_Kernel.Set0);
                Rendering::NamedDescriptorWriter wd(dev, ds, *m_Kernel.Meta, 0);
                wd.AddUniformBuffer("TerrainShadowFieldLitParams", d.Params, d.ParamsOffset, sizeof(LevelParamsUBO));
                const Rendering::TextureViewHandle source = m_LevelViews[level == 0u ? 0u : level - 1u];
                const Rendering::TextureViewHandle target = m_LevelViews[level];
                if (!source.IsValid() || !target.IsValid() || !wd.TryAddStorageImage("uClearance", mapTex) ||
                    !wd.TryAddStorageImage("uSource", source) || !wd.TryAddStorageImage("uTarget", target))
                {
                    Logger::Log::Error("TerrainShadowFieldLit: terrain_shadow_field_lit.comp does not reflect "
                                       "uClearance, uSource and uTarget; the lit field is not rebuilt");
                    return;
                }
                wd.Flush();
                cl->BindDescriptorSet(0, ds, pipe);
                cl->Dispatch(d.GroupsX, d.GroupsY, 1);
                workgroups += static_cast<uint64_t>(d.GroupsX) * d.GroupsY;
                // The next level reads this one.
                if (level + 1u < record.DispatchCount)
                    cl->Barrier(Rendering::ResourceBarrier::CreateMemoryBarrier(
                        static_cast<uint64_t>(Rendering::PipelineStageMask::ComputeShader),
                        static_cast<uint64_t>(Rendering::PipelineStageMask::ComputeShader),
                        static_cast<uint64_t>(Rendering::ResourceAccessMask::ShaderWrite),
                        static_cast<uint64_t>(Rendering::ResourceAccessMask::ShaderRead)));
            }
            m_LastRecorded = RebuildStats{workgroups, record.DispatchCount, record.Full};
            m_RecordedSerial.store(record.Serial, std::memory_order_release);
        });
    return RebuildDeclare::Declared;
}

void TerrainShadowFieldLit::Release(Engine::Renderer::RenderServices& rs)
{
    // The slot is dropped before the pool may age the texture out, so it never describes a freed
    // image; the views go with it.
    if (m_Texture.IsValid())
        rs.Textures().InvalidateBindless(m_Texture);
    if (Rendering::IDevice* device = rs.GetDevice())
        DestroyViews(*device);
    m_LevelViews.clear();
    m_Texture = {};
    m_BindlessIndex = 0;
    m_Field = {};
    m_FullRebuildRequired = true;
    m_Built.reset();
    m_PendingSerial = 0;
    m_LastRecorded = {};
}

void TerrainShadowFieldLit::DestroyViews(Rendering::IDevice& device)
{
    for (Rendering::TextureViewHandle view : m_LevelViews)
        if (view.IsValid())
            device.DestroyTextureView(view);
}

void TerrainShadowFieldLit::OnDeviceRebuilt()
{
    // The rebuild already freed the pipeline, the texture and its views; these handles only look valid.
    m_Kernel.LoadAttempted = false;
    m_Kernel.PipelineId = {};
    m_Kernel.Meta.reset();
    m_Kernel.Set0 = {};
    m_Texture = {};
    m_LevelViews.clear();
    m_BindlessIndex = 0;
    m_Side = 0;
    m_Levels = 0;
    m_Field = {};
    m_FullRebuildRequired = true;
    m_Built.reset();
    m_PendingSerial = 0;
    m_LastRecorded = {};
}

bool TerrainShadowFieldLit::EnsurePipeline(Rendering::IDevice& device)
{
    if (m_Kernel.LoadAttempted)
        return m_Kernel.PipelineId.IsValid();
    m_Kernel.LoadAttempted = true;

    Rendering::ShaderPackage pkg{};
    std::string loadErr;
    if (!Rendering::LoadShaderPkg("Shaders/terrain_shadow_field_lit.shaderpkg", device.PreferredShaderSource(), pkg,
                                  &loadErr))
    {
        Logger::Log::Error("TerrainShadowFieldLit: failed to load terrain_shadow_field_lit.shaderpkg ({}); far "
                           "terrain reads its shadow unfiltered until the shader package is staged",
                           loadErr);
        return false;
    }
    auto cs = pkg.stageBytes.find("cs");
    if (cs == pkg.stageBytes.end() || cs->second.empty())
    {
        Logger::Log::Error("TerrainShadowFieldLit: terrain_shadow_field_lit.shaderpkg has no compute stage");
        return false;
    }
    m_Kernel.Meta = std::make_unique<Rendering::ShaderMeta>(std::move(pkg.meta));

    Rendering::ComputePipelineDesc cd{};
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(cs->second));
    cd.DebugName = "TerrainShadow.FieldLit";
    auto captureSet0 = [this](uint32_t setIndex, Rendering::DescriptorSetLayoutDesc& layout)
    {
        if (setIndex == 0)
            m_Kernel.Set0.layout = layout;
    };
    std::string err;
    Rendering::MaterialHelper::ApplyShaderMetaToComputeDesc(device, *m_Kernel.Meta, cd,
                                                            Rendering::MaterialBuilder::MergeMode::Auto,
                                                            {true, 128}, captureSet0, &err);
    // The record step passes this desc as it is: a copy of the layout's bindings would request memory every level.
    m_Kernel.Set0.transient = true;
    m_Kernel.Set0.debugName = "TerrainShadow.FieldLit.Set0";
    m_Kernel.PipelineId = device.InternComputePipeline(std::move(cd));
    return m_Kernel.PipelineId.IsValid();
}

} // namespace GameEngine::CBTTerrainECS
