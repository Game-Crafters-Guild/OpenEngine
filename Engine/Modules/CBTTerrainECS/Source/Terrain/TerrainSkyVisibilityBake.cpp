#include "CBTTerrainECS/Terrain/TerrainSkyVisibilityBake.h"

#include "CBTTerrain/CBTLayout.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "Mathematics/Vector4.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/PassPhase.h"
#include "Types/Color.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace GameEngine::CBTTerrainECS
{

namespace
{
namespace RG = Rendering::RenderGraph;

// Runs beside TerrainShadowBake after CBT.Update and ahead of shading passes.
constexpr int32_t kBakePhase = Rendering::PassPhase::kEarlySetup + 2;

constexpr std::array<std::string_view, 3> kTextureBakeBindings = {"TerrainSkyVisibilityBakeParams", "uHeight",
                                                                  "uHorizonPacked"};
constexpr std::array<std::string_view, 4> kPagedBakeBindings = {
    "TerrainSkyVisibilityBakeParams", "uHeight", "uHorizonPacked", "TerrainSkyVisPageSlot"};
constexpr std::string_view kPageSlotBinding = "TerrainSkyVisPageSlot";

// GLSL mirror: TerrainSkyVisibilityBakeParams in terrain_sky_visibility_bake.comp (std140).
struct BakeParamsUBO
{
    Mathematics::Vector4 OriginAndTexel{};
    Mathematics::Vector4 TerrainExtent{};
    int32_t StorageOriginX = 0;
    int32_t StorageOriginZ = 0;
    int32_t Level = 0;
    int32_t DirIndex = 0;
    int32_t StepX = 0;
    int32_t StepZ = 0;
    int32_t LineCount = 0;
    int32_t Pad0 = 0;
};
static_assert(sizeof(BakeParamsUBO) == 64u, "four 16-byte std140 slots");
static_assert(offsetof(BakeParamsUBO, TerrainExtent) == 16u, "TerrainExtent at offset 16");
static_assert(offsetof(BakeParamsUBO, StorageOriginX) == 32u, "uGridMeta at offset 32");
static_assert(offsetof(BakeParamsUBO, StepX) == 48u, "uScanMeta at offset 48");

// Canonical world clipmap anchor: primary active Game view, else EditorScene view, else caller fallback.
Mathematics::WorldPosition ResolveWorldAnchor(const Engine::Renderer::RenderServices& rs, uint64_t worldId,
                                              const Mathematics::WorldPosition& fallbackAnchorWS)
{
    if (const Rendering::CameraData* mainCam = rs.Views().FindMainCameraData(worldId))
        return Engine::Renderer::CameraEye(*mainCam);
    return fallbackAnchorWS;
}
} // namespace

struct TerrainSkyVisibilityBake::BakeRecord
{
    struct DispatchUpload
    {
        Rendering::BufferHandle Params{};
        uint64_t ParamsOffset = 0u;
        uint32_t LineCount = 0u;
    };

    const TerrainBakeKernel* BakeKernel = nullptr;
    RG::RGTexture Height{};
    RG::RGTexture HorizonMap{};
    Rendering::BufferHandle PageSlot{};
    uint64_t PageSlotOffset = 0u;
    uint64_t PageSlotBytes = 0u;
    std::array<DispatchUpload, CBTTerrain::kTerrainHorizonLevels> Dispatches{};
    uint32_t DispatchCount = 0u;
    uint64_t Serial = 0u;
};

TerrainSkyVisibilityBake::TerrainSkyVisibilityBake() = default;
TerrainSkyVisibilityBake::~TerrainSkyVisibilityBake() = default;

CBTTerrain::PlanarTerrainBounds TerrainSkyVisibilityBake::GeometryOf(const CBTTerrain::CBTFrameParams& params)
{
    CBTTerrain::PlanarTerrainBounds bounds{};
    const Mathematics::WorldPosition corner = CBTTerrain::PlanarTerrainCorner(params);
    bounds.TerrainX = corner.X;
    bounds.TerrainZ = corner.Z;
    bounds.BaseY = params.TerrainSize[3];
    bounds.SizeX = params.TerrainSize[0];
    bounds.SizeZ = params.TerrainSize[1];
    bounds.CasterSizeX = bounds.SizeX * std::min(params.SurfaceExtent.x, 1.0f);
    bounds.CasterSizeZ = bounds.SizeZ * std::min(params.SurfaceExtent.y, 1.0f);
    bounds.HeightScale = params.TerrainSize[2];
    return bounds;
}

TerrainSkyVisibilityBake::WorldState& TerrainSkyVisibilityBake::GetOrCreateWorld(uint64_t worldId)
{
    auto it = m_Worlds.find(worldId);
    if (it != m_Worlds.end())
        return *it->second;
    auto state = std::make_unique<WorldState>();
    state->PoolTextureName = "TerrainSkyVisibility.HorizonMap." + std::to_string(worldId);
    WorldState& ref = *state;
    m_Worlds.emplace(worldId, std::move(state));
    return ref;
}

void TerrainSkyVisibilityBake::ResetWorldFrame(WorldState& world, const void* graph, uint64_t frameIndex)
{
    world.Frame = WorldState::FrameState{};
    world.Frame.Graph = graph;
    world.Frame.FrameIndex = frameIndex;
    world.HorizonTexture = {};
}

TerrainSkyVisibilityFrame TerrainSkyVisibilityBake::DeclareForConsumer(Engine::Renderer::RenderServices& rs,
                                                                       RG::RGFrame& frame,
                                                                       const TerrainSkyVisibilityBakeInputs& inputs)
{
    WorldState& world = GetOrCreateWorld(inputs.WorldId);
    if (world.Frame.Graph != &frame || world.Frame.FrameIndex != frame.FrameIndex())
    {
        world.Frame = WorldState::FrameState{};
        world.Frame.Graph = &frame;
        world.Frame.FrameIndex = frame.FrameIndex();
        world.Frame.Present = DeclareFrameMap(rs, frame, world, inputs);
        if (!world.Frame.Present)
            ResetWorldFrame(world, &frame, frame.FrameIndex());
    }
    if (!world.Frame.Present)
        return {};

    TerrainSkyVisibilityFrame out{};
    out.HorizonMap = world.Frame.HorizonMap;
    out.HorizonTexture = world.HorizonTexture;
    out.GPUParams = CBTTerrain::BuildTerrainHorizonGPUParams(world.Frame.EffectiveLevels, inputs.RenderOriginWS,
                                                             world.Frame.BaseY, world.Frame.BaseTexelSize);
    return out;
}

void TerrainSkyVisibilityBake::OnDeviceRebuilt()
{
    // Rebuild already freed device pipelines, sampler, and pooled textures.
    m_TextureKernel = {};
    m_PagedKernel = {};
    m_HeightSampler = {};
    m_Worlds.clear();
    m_RecordSkipLogged.store(false, std::memory_order_relaxed);
    m_WebGpuUnsupportedLogged.store(false, std::memory_order_relaxed);
}

void TerrainSkyVisibilityBake::Shutdown(Rendering::IDevice* device)
{
    if (device && m_HeightSampler.IsValid())
        device->DestroySampler(m_HeightSampler);
    m_HeightSampler = {};
    m_TextureKernel = {};
    m_PagedKernel = {};
    m_Worlds.clear();
}

TerrainBakeKernel* TerrainSkyVisibilityBake::EnsureKernel(Rendering::IDevice& device, bool paged)
{
    TerrainBakeKernel& kernel = paged ? m_PagedKernel : m_TextureKernel;
    const std::span<const std::string_view> bindings =
        paged ? std::span<const std::string_view>(kPagedBakeBindings)
              : std::span<const std::string_view>(kTextureBakeBindings);
    return EnsureTerrainBakeKernel(
        device, kernel, m_HeightSampler, "TerrainSkyVisibilityBake",
        paged ? "terrain_sky_visibility_bake_paged" : "terrain_sky_visibility_bake",
        paged ? "TerrainSkyVisibility.BakePaged" : "TerrainSkyVisibility.Bake", "TerrainSkyVis.Height",
        "terrain sky visibility is unavailable", bindings);
}

bool TerrainSkyVisibilityBake::DeclareFrameMap(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame,
                                               WorldState& world, const TerrainSkyVisibilityBakeInputs& inputs)
{
    Rendering::IDevice* device = rs.GetDevice();
    if (!device)
        return false;
    if (device->GetAPI() == Rendering::GraphicsAPI::WebGPU)
    {
        if (!m_WebGpuUnsupportedLogged.exchange(true, std::memory_order_relaxed))
            Logger::Log::Info("TerrainSkyVisibilityBake: WebGPU backend lacks read-write storage texture arrays; "
                              "terrain sky visibility disabled");
        return false;
    }

    const TerrainShadowSource& source = inputs.Source;
    const bool paged = source.IsPaged();
    if (!inputs.Bounds.IsValid() || (!paged && !source.HeightTexture.IsValid()))
        return false;

    const TerrainBakeKernel* kernel = EnsureKernel(*device, paged);
    if (!kernel)
        return false;

    Rendering::TextureDesc desc{};
    desc.width = CBTTerrain::kTerrainHorizonResolution;
    desc.height = CBTTerrain::kTerrainHorizonResolution;
    desc.depth = 1u;
    desc.mipLevels = 1u;
    desc.arrayLayers = CBTTerrain::kTerrainHorizonArrayLayers;
    desc.sampleCount = 1u;
    desc.format = static_cast<uint32_t>(Rendering::TextureFormat::R32_UINT);
    desc.usage = static_cast<uint32_t>(Rendering::TextureUsage::UnorderedAccess |
                                       Rendering::TextureUsage::ShaderResource | Rendering::TextureUsage::TransferSrc |
                                       Rendering::TextureUsage::TransferDst);
    desc.flags = Rendering::TextureCreateFlags::ForceArrayView;
    desc.debugName = world.PoolTextureName.c_str();

    bool fresh = false;
    const RG::RGTexture horizonMap = frame.ImportPersistentTexture(world.PoolTextureName.c_str(), desc, &fresh);
    if (!horizonMap.IsValid())
        return false;

    const Rendering::TextureHandle physical = frame.PhysicalTexture(horizonMap);
    if (!physical.IsValid())
        return false;
    world.HorizonTexture = physical;

    if (fresh)
    {
        DeclareNewMapClear(frame, horizonMap);
        frame.MarkPersistentTextureInitialized(horizonMap);
    }

    SettlePendingBake(world);
    if (fresh)
    {
        world.LevelStates = {};
        world.Baked.reset();
    }
    if (!inputs.DirtyUV.IsEmpty())
    {
        constexpr uint32_t kAllDirsMask = (1u << CBTTerrain::kTerrainHorizonDefaultDirs) - 1u;
        for (auto& levelState : world.LevelStates)
            levelState.DirtyDirMask = kAllDirsMask;
    }
    const uint64_t heightSource = paged ? source.PageCache.id : source.HeightTexture.id;
    const WorldState::BakeKey key{inputs.Bounds.TerrainX,     inputs.Bounds.TerrainZ,  inputs.Bounds.SizeX,
                                  inputs.Bounds.SizeZ,        inputs.Bounds.CasterSizeX, inputs.Bounds.CasterSizeZ,
                                  inputs.Bounds.HeightScale,  inputs.BaseTexelSize,    heightSource,
                                  paged,                      physical.id};
    const bool forceFull = fresh || !world.Baked || !(*world.Baked == key);

    const Mathematics::WorldPosition anchorWS = ResolveWorldAnchor(rs, inputs.WorldId, inputs.FallbackAnchorWS);
    std::array<CBTTerrain::TerrainHorizonLevelState, CBTTerrain::kTerrainHorizonLevels> plannedLevels =
        world.LevelStates;
    const CBTTerrain::TerrainHorizonUpdatePlan plan = CBTTerrain::PlanTerrainHorizonUpdate(
        plannedLevels, anchorWS.X, anchorWS.Z, inputs.Bounds, inputs.DirtyUV, forceFull, inputs.BaseTexelSize);

    if (plan.TaskCount > 0u)
    {
        const uint64_t serial = ++world.NextBakeSerial;
        if (DeclareBakePasses(frame, *kernel, world, horizonMap, plan, inputs, fresh, serial))
        {
            world.Pending = WorldState::PendingBake{serial, plan, plannedLevels, key};
            world.Frame.EffectiveLevels = plannedLevels;
            CBTTerrain::CommitTerrainHorizonPlan(world.Frame.EffectiveLevels, plan);
        }
        else
        {
            if (forceFull)
                return false;
            world.Frame.EffectiveLevels = world.LevelStates;
        }
    }
    else
    {
        if (forceFull)
            return false;
        world.Frame.EffectiveLevels = world.LevelStates;
    }

    world.Frame.HorizonMap = horizonMap;
    world.Frame.BaseY = inputs.Bounds.BaseY;
    world.Frame.BaseTexelSize = inputs.BaseTexelSize;
    return true;
}

void TerrainSkyVisibilityBake::DeclareNewMapClear(RG::RGFrame& frame, RG::RGTexture horizonMap)
{
    frame.AddPass(
        "TerrainSkyVisibility.ClearNewMap", kBakePhase,
        [horizonMap](RG::RGPassBuilder& p) { p.Write(horizonMap, RG::RGTextureWrite::CopyDst); },
        [horizonMap](RG::RGContext& ctx)
        {
            if (!ctx.Cmd)
                return;
            const Rendering::TextureHandle tex = ctx.GetTexture(horizonMap);
            if (!tex.IsValid())
                return;
            for (uint32_t layer = 0u; layer < CBTTerrain::kTerrainHorizonArrayLayers; ++layer)
                ctx.Cmd->ClearColorImageSubresource(tex, 0u, layer, ColorLinear(0.0f, 0.0f, 0.0f, 0.0f));
        });
}

void TerrainSkyVisibilityBake::DeclareInvalidatedLevelsClear(RG::RGFrame& frame, RG::RGTexture horizonMap,
                                                             uint32_t clearLevelMask)
{
    frame.AddPass(
        "TerrainSkyVisibility.ClearInvalidatedLevels", kBakePhase,
        [horizonMap](RG::RGPassBuilder& p) { p.Write(horizonMap, RG::RGTextureWrite::CopyDst); },
        [horizonMap, clearLevelMask](RG::RGContext& ctx)
        {
            if (!ctx.Cmd)
                return;
            const Rendering::TextureHandle tex = ctx.GetTexture(horizonMap);
            if (!tex.IsValid())
                return;
            for (uint32_t level = 0u; level < CBTTerrain::kTerrainHorizonLevels; ++level)
            {
                if ((clearLevelMask & (1u << level)) == 0u)
                    continue;
                const uint32_t baseLayer = level * CBTTerrain::kTerrainHorizonLayersPerLevel;
                for (uint32_t p = 0u; p < CBTTerrain::kTerrainHorizonLayersPerLevel; ++p)
                    ctx.Cmd->ClearColorImageSubresource(tex, 0u, baseLayer + p, ColorLinear(0.0f, 0.0f, 0.0f, 0.0f));
            }
        });
}

bool TerrainSkyVisibilityBake::DeclareBakePasses(RG::RGFrame& frame, const TerrainBakeKernel& kernel, WorldState& world,
                                                 RG::RGTexture horizonMap,
                                                 const CBTTerrain::TerrainHorizonUpdatePlan& plan,
                                                 const TerrainSkyVisibilityBakeInputs& inputs, bool fresh,
                                                 uint64_t serial)
{
    static_assert(std::is_trivially_copyable_v<BakeRecord>,
                  "BakeRecord stays trivially copyable so RGFrame arena placement needs no heap or destructor");
    static_assert(std::is_trivially_destructible_v<BakeRecord>, "BakeRecord stays trivially destructible");

    const TerrainShadowSource& source = inputs.Source;
    const bool paged = source.IsPaged();

    BakeRecord record{};
    record.BakeKernel = &kernel;
    record.Height = frame.ImportExternalTexture("CBT.HeightSource", paged ? source.PageCache : source.HeightTexture,
                                                Rendering::ResourceState::ShaderResource);
    record.HorizonMap = horizonMap;
    record.Serial = serial;
    if (paged)
    {
        record.PageSlot = source.PageSlotBuffer;
        record.PageSlotOffset = source.PageSlotOffset;
        record.PageSlotBytes = source.PageSlotBytes;
    }

    const uint32_t taskCount = std::min(plan.TaskCount, CBTTerrain::kTerrainHorizonLevels);
    for (uint32_t i = 0u; i < taskCount; ++i)
    {
        const CBTTerrain::TerrainHorizonBakeTask& task = plan.Tasks[i];
        const CBTTerrain::TerrainHorizonDirection dirInfo = CBTTerrain::TerrainHorizonDirectionInfo(task.DirIndex);
        auto ub = frame.AllocUpload<BakeParamsUBO>();
        if (!ub.Valid())
            return false;
        BakeParamsUBO params{};
        params.OriginAndTexel = Mathematics::Vector4(task.TerrainLocalOriginX, task.TerrainLocalOriginZ,
                                                     task.TexelSize, inputs.Bounds.HeightScale);
        params.TerrainExtent = Mathematics::Vector4(inputs.Bounds.SizeX, inputs.Bounds.SizeZ,
                                                    inputs.Bounds.CasterSizeX, inputs.Bounds.CasterSizeZ);
        params.StorageOriginX = static_cast<int32_t>(task.StorageOriginX);
        params.StorageOriginZ = static_cast<int32_t>(task.StorageOriginZ);
        params.Level = static_cast<int32_t>(task.Level);
        params.DirIndex = static_cast<int32_t>(task.DirIndex);
        params.StepX = dirInfo.StepX;
        params.StepZ = dirInfo.StepZ;
        params.LineCount = static_cast<int32_t>(task.LineCount);
        *ub.Ptr = params;
        record.Dispatches[record.DispatchCount++] = BakeRecord::DispatchUpload{ub.Buffer, ub.Offset, task.LineCount};
    }

    if (!fresh && plan.ClearLevelMask != 0u)
        DeclareInvalidatedLevelsClear(frame, horizonMap, plan.ClearLevelMask);

    const RG::RGTexture heightRG = record.Height;
    std::atomic<uint64_t>* recordedSerial = &world.RecordedBakeSerial;
    const RG::RGPass bake = frame.AddPass(
        "TerrainSkyVisibility.Bake", kBakePhase,
        [heightRG, horizonMap](RG::RGPassBuilder& p)
        {
            p.Read(heightRG, RG::RGTextureRead::SampledCompute);
            p.Read(horizonMap, RG::RGTextureRead::Storage);
            p.Write(horizonMap, RG::RGTextureWrite::Storage);
        },
        [this, recordedSerial, record](RG::RGContext& ctx)
        {
            if (RecordBake(ctx, record))
                recordedSerial->store(record.Serial, std::memory_order_release);
            else if (!m_RecordSkipLogged.exchange(true, std::memory_order_relaxed))
                Logger::Log::Error("TerrainSkyVisibilityBake: could not bind resources or pipeline; retrying");
        });

    if (inputs.HeightUploadPass != RG::kInvalidId && bake.IsValid())
        frame.AddOrderingEdge(RG::RGPass{inputs.HeightUploadPass}, bake);
    return true;
}

bool TerrainSkyVisibilityBake::RecordBake(RG::RGContext& ctx, const BakeRecord& record) const
{
    Rendering::IDevice* dev = ctx.GetDevice();
    auto* cl = ctx.Cmd;
    const Rendering::TextureHandle heightTex = ctx.GetTexture(record.Height);
    const Rendering::TextureHandle horizonTex = ctx.GetTexture(record.HorizonMap);
    if (!dev || !cl || !heightTex.IsValid() || !horizonTex.IsValid() || !record.BakeKernel)
        return false;

    const TerrainBakeKernel& bakeKernel = *record.BakeKernel;
    const Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(bakeKernel.PipelineId);
    if (!pipe.IsValid())
        return false;

    cl->SetMarker("TerrainSkyVisibility.Bake");
    cl->SetPipeline(pipe);
    for (uint32_t i = 0u; i < record.DispatchCount; ++i)
    {
        const BakeRecord::DispatchUpload& dispatch = record.Dispatches[i];
        Rendering::DescriptorSetDesc dsDesc{};
        dsDesc.layout = bakeKernel.Set0Layout;
        dsDesc.transient = true;
        dsDesc.debugName = "TerrainSkyVisibility.Bake.Set0";
        const Rendering::DescriptorSetHandle ds = dev->CreateDescriptorSet(dsDesc);
        Rendering::NamedDescriptorWriter wd(dev, ds, *bakeKernel.Meta, 0u);
        wd.AddUniformBuffer("TerrainSkyVisibilityBakeParams", dispatch.Params, dispatch.ParamsOffset,
                            sizeof(BakeParamsUBO));
        wd.AddCombinedImageSampler("uHeight", heightTex, m_HeightSampler);
        if (record.PageSlot.IsValid() &&
            !wd.TryAddStorageBuffer(kPageSlotBinding, record.PageSlot, record.PageSlotOffset, record.PageSlotBytes))
            return false;
        if (!wd.TryAddStorageImage("uHorizonPacked", horizonTex))
            return false;
        wd.Flush();
        cl->BindDescriptorSet(0u, ds, pipe);
        cl->Dispatch(dispatch.LineCount, 1u, 1u);
    }
    return true;
}

void TerrainSkyVisibilityBake::SettlePendingBake(WorldState& world)
{
    if (!world.Pending)
        return;
    if (world.RecordedBakeSerial.load(std::memory_order_acquire) == world.Pending->Serial)
    {
        world.LevelStates = world.Pending->PlannedLevels;
        CBTTerrain::CommitTerrainHorizonPlan(world.LevelStates, world.Pending->Plan);
        world.Baked = world.Pending->Key;
    }
    // Unrecorded (dropped/abandoned) frames leave prior committed LevelStates, Baked key, and dirty bits
    // intact so the next declared frame replans the same direction without forcing a full-map clear.
    world.Pending.reset();
}

} // namespace GameEngine::CBTTerrainECS
