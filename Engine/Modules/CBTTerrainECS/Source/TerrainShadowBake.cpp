#include "CBTTerrainECS/TerrainShadowBake.h"

#include "CBTTerrain/CBTLayout.h"
#include "Engine/Rendering/Pipeline/Nodes/PipelineNodeUtils.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Engine/Rendering/TerrainShadowMap.h"
#include "Logger/Logger.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Types/Color.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <initializer_list>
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

// The bindings every bake kernel binds by name, and the paged kernel's page slot.
constexpr std::array<std::string_view, 4> kBakeBindings = {"TerrainShadowBakeParams", "uHeight", "uClearance",
                                                           "uGround"};
constexpr std::string_view kPageSlotBinding = "TerrainShadowPageSlot";

// GLSL mirror: TerrainShadowBakeParams in terrain_shadow_bake.comp (std140).
struct BakeParamsUBO
{
    float CenterTerrain[4]; // grid centre X, Z in the terrain's local frame; terrain extent X, Z
    float SunTexel[4];      // sun horizontal direction X, Z; tan(elevation); texel (m)
    float Range[4];         // u of sample 0; v of line 0; samples per line; lines
    float Bake[4];          // first line of this dispatch; metres per normalized height; tan of the
                            // sun disc's lower edge's elevation
    Mathematics::Vector4 Casters; // the extent X, Z that casts (the authored size); zw = 0
};
static_assert(sizeof(BakeParamsUBO) == 80 && offsetof(BakeParamsUBO, Casters) == 64, "five vec4 (std140)");

CBTTerrain::TerrainShadowExtent ExtentOf(const TerrainShadowBakeInputs& inputs, uint32_t heightWidth,
                                         uint32_t heightHeight)
{
    CBTTerrain::TerrainShadowExtent extent;
    extent.SizeX = inputs.SizeX;
    extent.SizeZ = inputs.SizeZ;
    extent.CellsX = heightWidth > 1u ? heightWidth - 1u : 0u;
    extent.CellsZ = heightHeight > 1u ? heightHeight - 1u : 0u;
    return extent;
}

// The first binding the bake binds by name that `meta`'s set 0 lacks; empty when it has them all.
std::string_view MissingBakeBinding(const Rendering::ShaderMeta& meta, bool paged)
{
    uint32_t binding = 0;
    Rendering::DescriptorType type{};
    for (std::string_view name : kBakeBindings)
        if (!Rendering::TryGetSet0BindingByName(meta, name, binding, type))
            return name;
    if (paged && !Rendering::TryGetSet0BindingByName(meta, kPageSlotBinding, binding, type))
        return kPageSlotBinding;
    return {};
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

TerrainShadowBake::TerrainShadowBake() = default;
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
    inputs.DrawLevelScale = params.HeightChain[0];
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
    m_TextureKernel = {};
    m_PagedKernel = {};
    m_HeightSampler = {};
    m_Map = {};
    m_Ground = {};
    m_MapSide = 0;
    // A map and height texture re-created on the rebuilt device may come back with the handle ids the
    // record holds, which would make the next frame's inputs compare equal and skip the bake.
    m_Baked.reset();
    m_Pending.reset();
    m_RecordSkipLogged.store(false, std::memory_order_relaxed);
    m_FieldLit.OnDeviceRebuilt();
    m_Frame = FrameMap{};
}

void TerrainShadowBake::Release(Engine::Renderer::RenderServices& rs)
{
    // On a frame with no map the pool may age the textures out: their slots are dropped first, so they
    // never describe a freed image, and the next maps register afresh.
    for (BindlessMap* slot : {&m_Map, &m_Ground})
    {
        if (slot->Texture.IsValid())
            rs.Textures().InvalidateBindless(slot->Texture);
        *slot = {};
    }
    m_FieldLit.Release(rs);
}

TerrainShadowBake::Kernel* TerrainShadowBake::EnsureKernel(Rendering::IDevice& device, bool paged)
{
    Kernel& kernel = paged ? m_PagedKernel : m_TextureKernel;
    if (kernel.LoadAttempted)
        return kernel.PipelineId.IsValid() && m_HeightSampler.IsValid() ? &kernel : nullptr;
    kernel.LoadAttempted = true;

    const char* const package = paged ? "terrain_shadow_bake_paged" : "terrain_shadow_bake";
    Rendering::ShaderPackage pkg{};
    std::string loadErr;
    if (!Rendering::LoadShaderPkg(std::string("Shaders/") + package + ".shaderpkg", device.PreferredShaderSource(),
                                  pkg, &loadErr))
    {
        Logger::Log::Error("TerrainShadowBake: failed to load {}.shaderpkg ({}); the terrain casts no shadow until "
                           "the shader package is staged",
                           package, loadErr);
        return nullptr;
    }
    auto cs = pkg.stageBytes.find("cs");
    if (cs == pkg.stageBytes.end() || cs->second.empty())
    {
        Logger::Log::Error("TerrainShadowBake: {}.shaderpkg has no compute stage", package);
        return nullptr;
    }
    kernel.Meta = std::make_unique<Rendering::ShaderMeta>(std::move(pkg.meta));

    Rendering::ComputePipelineDesc cd{};
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(cs->second));
    cd.DebugName = paged ? "TerrainShadow.BakePaged" : "TerrainShadow.Bake";
    auto captureSet0 = [&kernel](uint32_t setIndex, Rendering::DescriptorSetLayoutDesc& layout)
    {
        if (setIndex == 0)
            kernel.Set0Layout = layout;
    };
    std::string err;
    Rendering::MaterialHelper::ApplyShaderMetaToComputeDesc(device, *kernel.Meta, cd,
                                                            Rendering::MaterialBuilder::MergeMode::Auto,
                                                            {true, 128}, captureSet0, &err);
    kernel.PipelineId = device.InternComputePipeline(std::move(cd));
    // A package of another build can lack a binding the bake binds; it stays so until a device rebuild.
    const std::string_view missing = MissingBakeBinding(*kernel.Meta, paged);
    if (!missing.empty())
    {
        Logger::Log::Error("TerrainShadowBake: {}.shaderpkg reflects no '{}', so the terrain casts no shadow; compile "
                           "and stage the shader packages again (CompileShaderPkgs), then restart the program",
                           package, missing);
        kernel.PipelineId = {};
        return nullptr;
    }
    if (!kernel.PipelineId.IsValid() || !device.GetOrCreateComputePipeline(kernel.PipelineId).IsValid())
    {
        Logger::Log::Error("TerrainShadowBake: {}.shaderpkg gives no compute pipeline, so the terrain casts no "
                           "shadow; the device's error line above names the cause",
                           package);
        kernel.PipelineId = {};
        return nullptr;
    }
    if (!m_HeightSampler.IsValid())
        m_HeightSampler = device.CreateSampler(Rendering::SamplerDesc::MaterialLinearClamp("TerrainShadow.Height"));
    return m_HeightSampler.IsValid() ? &kernel : nullptr;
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
    const bool paged = source.IsPaged();
    const Kernel* kernel = EnsureKernel(*device, paged);
    if (!kernel)
        return false;

    bool freshMap = false;
    bool freshGround = false;
    const RG::RGTexture map = ImportMap(rs, frame, "TerrainShadow.ClearanceMap", Rendering::TextureFormat::R16G16_FLOAT,
                                        side, m_Map, freshMap);
    const RG::RGTexture ground =
        ImportMap(rs, frame, "TerrainShadow.GroundMap", Rendering::TextureFormat::R32_FLOAT, side, m_Ground, freshGround);
    m_MapSide = side;
    if (!map.IsValid() || !ground.IsValid() || m_Map.BindlessIndex == 0u || m_Ground.BindlessIndex == 0u)
        return false;

    // A receiver never reads a map that nothing wrote: a new image holds no terrain shadow until a bake runs.
    if (freshMap || freshGround)
    {
        DeclareNewMapsClear(frame, map, ground);
        frame.MarkPersistentTextureInitialized(map);
        frame.MarkPersistentTextureInitialized(ground);
    }
    SettlePendingBake();
    const uint64_t heightSource = paged ? source.PageCache.id : source.HeightTexture.id;
    const BakeKey key{*grid, extent, inputs.HeightScale, heightSource, paged, m_Map.Texture.id, m_Ground.Texture.id};
    CBTTerrain::TerrainShadowLines lines{};
    const bool full = freshMap || freshGround || !m_Baked || !(*m_Baked == key);
    if (full)
        lines = {0u, grid->SamplesV};
    else
        lines = CBTTerrain::TerrainShadowDirtyLines(*grid, extent, inputs.DirtyMinU, inputs.DirtyMinV,
                                                    inputs.DirtyMaxU, inputs.DirtyMaxV);
    if (lines.Count > 0u)
    {
        // The key counts as baked only once the pass reports that it recorded (SettlePendingBake).
        const uint64_t serial = ++m_NextBakeSerial;
        if (DeclareBakePass(frame, *kernel, map, ground, *grid, inputs, lines, serial))
            m_Pending = PendingBake{serial, full ? std::optional<BakeKey>(key) : std::nullopt};
        else
            m_Baked.reset();
    }

    m_Frame.Map = map;
    m_Frame.Ground = ground;
    m_Frame.Grid = *grid;
    m_Frame.FieldLit = m_FieldLit.Declare(rs, frame, map, side, *grid, lines.Count > 0u);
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

bool TerrainShadowBake::DeclareBakePass(RG::RGFrame& frame, const Kernel& kernel, RG::RGTexture map,
                                        RG::RGTexture ground, const CBTTerrain::TerrainShadowGrid& grid,
                                        const TerrainShadowBakeInputs& inputs, CBTTerrain::TerrainShadowLines lines,
                                        uint64_t serial)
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
    params.Casters = Mathematics::Vector4(inputs.CasterSizeX, inputs.CasterSizeZ, 0.0f, 0.0f);
    *ub.Ptr = params;

    // The height source the CBT draw reads this frame: the height page cache when paged, else the height texture.
    const TerrainShadowSource& source = inputs.Source;
    const bool paged = source.IsPaged();
    BakeRecord record{};
    record.BakeKernel = &kernel;
    record.Height = frame.ImportExternalTexture("CBT.HeightSource", paged ? source.PageCache : source.HeightTexture,
                                                Rendering::ResourceState::ShaderResource);
    record.Map = map;
    record.Ground = ground;
    record.Params = ub.Buffer;
    record.ParamsOffset = ub.Offset;
    if (paged)
    {
        record.PageSlot = source.PageSlotBuffer;
        record.PageSlotOffset = source.PageSlotOffset;
        record.PageSlotBytes = source.PageSlotBytes;
    }
    // One workgroup per line (terrain_shadow_bake.comp).
    record.Lines = lines.Count;
    record.Serial = serial;
    const RG::RGPass bake = frame.AddPass(
        "TerrainShadow.Bake", kBakePhase,
        [&](RG::RGPassBuilder& p)
        {
            p.Read(record.Height, RG::RGTextureRead::SampledCompute);
            p.Write(map, RG::RGTextureWrite::Storage);
            p.Write(ground, RG::RGTextureWrite::Storage);
        },
        [this, record](RG::RGContext& ctx)
        {
            if (RecordBake(ctx, record))
                m_RecordedBakeSerial.store(record.Serial, std::memory_order_release);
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
    const Rendering::TextureHandle heightTex = ctx.GetTexture(record.Height);
    const Rendering::TextureHandle mapTex = ctx.GetTexture(record.Map);
    const Rendering::TextureHandle groundTex = ctx.GetTexture(record.Ground);
    if (!dev || !cl || !heightTex.IsValid() || !mapTex.IsValid() || !groundTex.IsValid())
        return false;
    const Kernel& bakeKernel = *record.BakeKernel;
    Rendering::DescriptorSetDesc dsDesc{};
    dsDesc.layout = bakeKernel.Set0Layout;
    dsDesc.transient = true;
    dsDesc.debugName = "TerrainShadow.Bake.Set0";
    const Rendering::DescriptorSetHandle ds = dev->CreateDescriptorSet(dsDesc);
    Rendering::NamedDescriptorWriter wd(dev, ds, *bakeKernel.Meta, 0);
    wd.AddUniformBuffer("TerrainShadowBakeParams", record.Params, record.ParamsOffset, sizeof(BakeParamsUBO));
    wd.AddCombinedImageSampler("uHeight", heightTex, m_HeightSampler);
    if (record.PageSlot.IsValid() &&
        !wd.TryAddStorageBuffer(kPageSlotBinding, record.PageSlot, record.PageSlotOffset, record.PageSlotBytes))
        return false;
    wd.Flush();
    namespace Nodes = Engine::Renderer::Pipeline::Nodes::Detail;
    if (!Nodes::BindStorageImageByName(dev, ds, *bakeKernel.Meta, "uClearance", mapTex) ||
        !Nodes::BindStorageImageByName(dev, ds, *bakeKernel.Meta, "uGround", groundTex))
        return false;
    const Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(bakeKernel.PipelineId);
    if (!pipe.IsValid())
        return false;
    cl->SetMarker("TerrainShadow.Bake");
    cl->SetPipeline(pipe);
    cl->BindDescriptorSet(0, ds, pipe);
    cl->Dispatch(record.Lines, 1, 1);
    return true;
}

void TerrainShadowBake::SettlePendingBake()
{
    if (!m_Pending)
        return;
    if (m_RecordedBakeSerial.load(std::memory_order_acquire) != m_Pending->Serial)
        m_Baked.reset();
    else if (m_Pending->FullKey)
        m_Baked = m_Pending->FullKey;
    m_Pending.reset();
}

void TerrainShadowBake::Publish(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame, Rendering::ViewId viewId,
                                const TerrainShadowBakeInputs& inputs)
{
    auto* shadows = rs.GetFeature<Engine::Renderer::ShadowMapRenderFeature>();
    if (!shadows)
        return;
    // The view's shading passes sample the maps through the bindless array; the world pass declares
    // the reads so the graph orders them after this frame's bake.
    rs.EmitForwardSampledRead(frame, viewId, m_Frame.Map);
    rs.EmitForwardSampledRead(frame, viewId, m_Frame.Ground);
    if (m_Frame.FieldLit)
        rs.EmitForwardSampledRead(frame, viewId, m_FieldLit.Field());

    Engine::Renderer::TerrainShadowMap published{};
    published.Map = m_Frame.Map;
    published.MapTexture = m_Map.Texture;
    published.MapBindlessIndex = m_Map.BindlessIndex;
    published.MapSide = m_MapSide;
    published.Ground = m_Frame.Ground;
    published.GroundBindlessIndex = m_Ground.BindlessIndex;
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
        published.FieldLit = m_FieldLit.Field();
        published.FieldLitBindlessIndex = m_FieldLit.BindlessIndex();
        published.FieldLitLevels = m_FieldLit.Levels();
    }
    shadows->PublishTerrainShadowMap(viewId, frame.FrameIndex(), published, rs);
}

} // namespace GameEngine::CBTTerrainECS
