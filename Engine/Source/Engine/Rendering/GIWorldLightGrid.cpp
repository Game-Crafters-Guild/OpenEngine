#include "Engine/Rendering/GIWorldLightGrid.h"

#include "Engine/Rendering/RenderServices.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/VectorOps.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace GameEngine::Engine::Renderer
{

namespace
{

constexpr float kZeroIntensityEpsilon = 1.0e-6f;
constexpr float kMovePositionEpsilonSq = 1.0e-6f;
constexpr uint64_t kEmitterKeyBit = 1ull << 63u;
constexpr uint32_t kBuildGroupSize = 32u;
constexpr uint32_t kTier1MinArrayLayers = 192u;
constexpr uint32_t kTier2MinArrayLayers = 384u;
constexpr uint32_t kTier3MinArrayLayers = 768u;
constexpr uint64_t kGiB = 1024ull * 1024ull * 1024ull;

}  // namespace

GIWorldLightGrid::GIWorldLightGrid() = default;

GIWorldLightGrid::~GIWorldLightGrid()
{
    Shutdown();
}

GIWorldLightGrid::TierConfig GIWorldLightGrid::ConfigForTier(Tier tier)
{
    switch (tier)
    {
    case Tier::T3: return TierConfig{8u, 64u, kDefaultBaseCellSize};
    case Tier::T2: return TierConfig{6u, 64u, kDefaultBaseCellSize};
    case Tier::T1: return TierConfig{4u, 32u, kDefaultBaseCellSize};
    case Tier::T0: return TierConfig{4u, 16u, kDefaultBaseCellSize};
    }
    return TierConfig{8u, 64u, kDefaultBaseCellSize};
}

GIWorldLightGrid::Tier GIWorldLightGrid::SelectTierForCapabilities(
    const Rendering::RenderingDeviceCapabilities& caps)
{
    const uint64_t vramBytes =
        (caps.memoryTopology && caps.memoryTopology->deviceLocalHeapBytesTotal > 0u)
            ? caps.memoryTopology->deviceLocalHeapBytesTotal
            : static_cast<uint64_t>(caps.dedicatedVideoMemory);

    if (!caps.supportsBindlessResources || caps.maxTextureArrayLayers < kTier1MinArrayLayers)
        return Tier::T0;
    if (vramBytes > 0u && vramBytes < 4ull * kGiB)
        return Tier::T0;
    if (!caps.supportsRayQuery || caps.maxTextureArrayLayers < kTier2MinArrayLayers)
        return Tier::T1;
    if (vramBytes > 0u && vramBytes < 6ull * kGiB)
        return Tier::T1;
    if (caps.maxTextureArrayLayers < kTier3MinArrayLayers)
        return Tier::T2;
    if (vramBytes > 0u && vramBytes < 10ull * kGiB)
        return Tier::T2;
    return Tier::T3;
}

bool GIWorldLightGrid::Initialize(Rendering::IDevice* device)
{
    if (!device)
        return false;
    m_Device = device;
    SetTier(SelectTierForCapabilities(device->GetCapabilities()));
    return true;
}

void GIWorldLightGrid::Shutdown()
{
    m_Device = nullptr;
    m_BuildKernel = {};
    m_GlobalTick = 0u;
    m_Worlds.clear();
}

void GIWorldLightGrid::OnDeviceRebuilt(Rendering::IDevice* device)
{
    m_Device = device;
    m_BuildKernel = {};
    for (auto& entry : m_Worlds)
    {
        if (!entry.second)
            continue;
        entry.second->CascadeValid.fill(false);
        entry.second->PrevOriginCell.fill(Mathematics::Vector3Int{});
    }
}

void GIWorldLightGrid::RemoveWorld(uint64_t worldId)
{
    m_Worlds.erase(worldId);
}

void GIWorldLightGrid::SetTier(Tier tier)
{
    m_Tier = tier;
    m_Config = ConfigForTier(tier);
    for (auto& entry : m_Worlds)
    {
        if (entry.second)
            entry.second->CascadeValid.fill(false);
    }
}

uint64_t GIWorldLightGrid::GetCellIndicesBytes() const
{
    return static_cast<uint64_t>(m_Config.CascadeCount) * kCellsPerCascade *
           m_Config.MaxLightsPerCell * sizeof(uint32_t);
}

uint64_t GIWorldLightGrid::GetCellMetaBytes() const
{
    return static_cast<uint64_t>(m_Config.CascadeCount) * kCellsPerCascade * sizeof(uint32_t) * 2u;
}

uint64_t GIWorldLightGrid::GetPerWorldGpuBytes() const
{
    return GetCellIndicesBytes() + GetCellMetaBytes();
}

uint64_t GIWorldLightGrid::GetTotalGpuBytes() const
{
    return static_cast<uint64_t>(m_Worlds.size()) * GetPerWorldGpuBytes();
}

Mathematics::Vector3Int GIWorldLightGrid::ComputeCascadeOriginCell(const Mathematics::Vector3& anchorWS,
                                                                   float cellSize)
{
    const float safeSize = std::max(cellSize, 1.0e-3f);
    const int32_t halfDim = static_cast<int32_t>(kGridDim / 2u);
    return Mathematics::Vector3Int(static_cast<int32_t>(std::floor(anchorWS.x / safeSize)) - halfDim,
                                   static_cast<int32_t>(std::floor(anchorWS.y / safeSize)) - halfDim,
                                   static_cast<int32_t>(std::floor(anchorWS.z / safeSize)) - halfDim);
}

uint32_t GIWorldLightGrid::ComputeToroidalCellIndex(uint32_t cascade,
                                                    const Mathematics::Vector3Int& worldCell)
{
    const uint32_t wx = static_cast<uint32_t>(worldCell.x) & (kGridDim - 1u);
    const uint32_t wy = static_cast<uint32_t>(worldCell.y) & (kGridDim - 1u);
    const uint32_t wz = static_cast<uint32_t>(worldCell.z) & (kGridDim - 1u);
    return cascade * kCellsPerCascade + (wz * kGridDim * kGridDim + wy * kGridDim + wx);
}

uint64_t GIWorldLightGrid::MakeEmitterStableKey(size_t instanceIndex, uint32_t meshIndex,
                                                uint32_t materialIndex)
{
    uint64_t hash = Hashing::kFnv1a64OffsetBasis;
    hash = Hashing::Fnv1a64Value(hash, static_cast<uint64_t>(instanceIndex));
    hash = Hashing::Fnv1a64Value(hash, meshIndex);
    hash = Hashing::Fnv1a64Value(hash, materialIndex);
    return kEmitterKeyBit | (hash & ~kEmitterKeyBit);
}

bool GIWorldLightGrid::TryMapAnalyticLightType(Components::LightType type, uint32_t& outDdgiType)
{
    switch (type)
    {
    case Components::LightType::Directional: outDdgiType = 0u; return true;
    case Components::LightType::Point:
    case Components::LightType::Volume: outDdgiType = 1u; return true;
    case Components::LightType::Spot: outDdgiType = 2u; return true;
    case Components::LightType::Area: outDdgiType = 4u; return true;
    case Components::LightType::Ambient:
    default:
        outDdgiType = kInvalidLightType;
        return false;
    }
}

GIWorldLightGrid::LightInput GIWorldLightGrid::MakeAnalyticLightInput(const ExtractedLight& in,
                                                                      uint32_t lightIndex)
{
    const float inner = std::clamp(in.innerAngle, 0.0f, Mathematics::Pi);
    const float outer = std::clamp(in.outerAngle, 0.0f, Mathematics::Pi);
    const Mathematics::Vector3 pos = in.positionWS - Mathematics::WorldPosition{};

    uint32_t ddgiType = kInvalidLightType;
    const bool supported = TryMapAnalyticLightType(in.type, ddgiType);

    LightInput item{};
    item.StableKey = (in.SortId != 0u) ? (in.SortId & ~kEmitterKeyBit)
                                       : ((1ull << 62u) | static_cast<uint64_t>(lightIndex));
    item.LightIndex = lightIndex;
    item.Type = ddgiType;
    item.PositionWS = pos;
    item.Range = supported ? in.range : 0.0f;
    item.DirectionWS = Mathematics::Vector3(in.directionWS[0], in.directionWS[1], in.directionWS[2]);
    item.SpotCosOuter = std::cos(std::max(inner, outer));
    item.Color = ColorLinear(in.color[0], in.color[1], in.color[2], 1.0f);
    item.Intensity = supported ? in.intensity : 0.0f;
    item.Radius = std::max(in.areaRadius, 0.001f);
    item.CastsLight = supported && (in.castsLight != 0u);
    return item;
}

GIWorldLightGrid::LightInput GIWorldLightGrid::MakeEmitterLightInput(uint64_t stableKey, uint32_t lightIndex,
                                                                     const Mathematics::Vector3& centerWS,
                                                                     float radius, float range,
                                                                     const ColorLinear& radiance)
{
    LightInput proxy{};
    proxy.StableKey = stableKey;
    proxy.LightIndex = lightIndex;
    proxy.Type = 3u;
    proxy.PositionWS = centerWS;
    proxy.Range = range;
    proxy.Color = radiance;
    proxy.Intensity = std::max({radiance.r, radiance.g, radiance.b, 0.0f});
    proxy.Radius = radius;
    proxy.CastsLight = true;
    return proxy;
}

GIWorldLightGrid::WorldState& GIWorldLightGrid::GetOrCreateWorld(uint64_t worldId)
{
    auto it = m_Worlds.find(worldId);
    if (it != m_Worlds.end())
        return *it->second;

    auto state = std::make_unique<WorldState>();
    const std::string suffix = std::to_string(worldId);
    state->CellMetaName = "GI.LightGrid.CellMeta." + suffix;
    state->CellIndicesName = "GI.LightGrid.CellIndices." + suffix;
    state->ZeroMetaPassName = "GI.LightGrid.ZeroMeta." + suffix;
    state->ZeroIndicesPassName = "GI.LightGrid.ZeroIndices." + suffix;
    WorldState& ref = *state;
    m_Worlds.emplace(worldId, std::move(state));
    return ref;
}

const GIWorldLightGrid::WorldState* GIWorldLightGrid::FindWorld(uint64_t worldId) const
{
    const auto it = m_Worlds.find(worldId);
    return (it != m_Worlds.end()) ? it->second.get() : nullptr;
}

const GIWorldLightGrid::LightHistoryState* GIWorldLightGrid::FindLightHistory(uint64_t stableKey,
                                                                              uint64_t worldId) const
{
    const WorldState* world = FindWorld(worldId);
    if (!world)
        return nullptr;
    const auto it = world->History.find(stableKey);
    return (it != world->History.end()) ? &it->second : nullptr;
}

size_t GIWorldLightGrid::GetTrackedLightCount(uint64_t worldId) const
{
    const WorldState* world = FindWorld(worldId);
    return world ? world->History.size() : 0u;
}

uint32_t GIWorldLightGrid::GetFrameIndex(uint64_t worldId) const
{
    const WorldState* world = FindWorld(worldId);
    return world ? world->FrameIndex : 0u;
}

std::span<const GIWorldLightGrid::LightTemporalGPU> GIWorldLightGrid::GetLastFrameTemporal(
    uint64_t worldId) const
{
    const WorldState* world = FindWorld(worldId);
    return world ? std::span<const LightTemporalGPU>(world->FrameTemporal)
                 : std::span<const LightTemporalGPU>{};
}

std::span<const GIWorldLightGrid::LightCullRecordGPU> GIWorldLightGrid::GetLastFrameCullRecords(
    uint64_t worldId) const
{
    const WorldState* world = FindWorld(worldId);
    return world ? std::span<const LightCullRecordGPU>(world->FrameCullRecords)
                 : std::span<const LightCullRecordGPU>{};
}

std::span<const uint32_t> GIWorldLightGrid::GetLastFrameDirectionalIndices(uint64_t worldId) const
{
    const WorldState* world = FindWorld(worldId);
    return world ? std::span<const uint32_t>(world->FrameDirectionalIndices.data(),
                                             world->FrameDirectionalCount)
                 : std::span<const uint32_t>{};
}

uint32_t GIWorldLightGrid::GetLastFrameDirectionalCount(uint64_t worldId) const
{
    const WorldState* world = FindWorld(worldId);
    return world ? world->FrameDirectionalCount : 0u;
}

void GIWorldLightGrid::UpdateLightHistory(std::span<const LightInput> lights, uint64_t worldId)
{
    ++m_GlobalTick;
    WorldState& world = GetOrCreateWorld(worldId);
    world.LastDeclaredTick = m_GlobalTick;
    if (++world.FrameIndex == 0u)
        ++world.FrameIndex;
    const uint32_t frame = world.FrameIndex;
    constexpr float kEmaAlpha = 1.0f / static_cast<float>(kMeanWindowFrames);

    world.FrameTemporal.clear();
    world.FrameCullRecords.clear();
    world.FrameDirectionalCount = 0u;
    world.FrameDirectionalIndices.fill(0xFFFFFFFFu);

    uint32_t maxIndex = 0u;
    for (const LightInput& light : lights)
    {
        if (light.LightIndex >= kMaxGridLights || light.Type > 4u)
            continue;
        maxIndex = std::max(maxIndex, light.LightIndex + 1u);
    }
    world.FrameTemporal.resize(std::max<uint32_t>(maxIndex, 1u));

    for (const LightInput& light : lights)
    {
        if (light.LightIndex >= kMaxGridLights || light.Type > 4u)
            continue;

        const float peakColor = std::max({light.Color.r, light.Color.g, light.Color.b, 0.0f});
        const float currentIntensity =
            (light.CastsLight && peakColor > kZeroIntensityEpsilon && std::isfinite(light.Intensity))
                ? std::max(light.Intensity, 0.0f)
                : 0.0f;
        const Mathematics::Vector3 dirNorm =
            light.DirectionWS.NormalizeOr(Mathematics::Vector3(0.0f, -1.0f, 0.0f));

        if (light.Type == 0u && currentIntensity > kZeroIntensityEpsilon)
        {
            if (world.FrameDirectionalCount < kMaxDirectionalIndices)
                world.FrameDirectionalIndices[world.FrameDirectionalCount++] = light.LightIndex;
        }

        LightHistoryState* existing = nullptr;
        const auto histIt = world.History.find(light.StableKey);
        if (histIt == world.History.end())
        {
            LightHistoryState fresh{};
            fresh.MeanIntensity = currentIntensity;
            fresh.CurrentIntensity = currentIntensity;
            fresh.LastPositionWS = light.PositionWS;
            fresh.LastRange = light.Range;
            fresh.LastDirectionWS = dirNorm;
            fresh.LastSpotCosOuter = light.SpotCosOuter;
            fresh.LastType = light.Type;
            fresh.LastSeenFrame = frame;
            existing = &world.History.emplace(light.StableKey, fresh).first->second;
        }
        else
        {
            existing = &histIt->second;
            const float prevMean = existing->MeanIntensity;
            bool stepped = false;
            float nextMean = prevMean;

            if (prevMean <= kZeroIntensityEpsilon && currentIntensity > kZeroIntensityEpsilon)
            {
                stepped = true;
                nextMean = currentIntensity;
            }
            else if (prevMean > kZeroIntensityEpsilon && currentIntensity <= kZeroIntensityEpsilon)
            {
                stepped = true;
                nextMean = 0.0f;
            }
            else if (prevMean > kZeroIntensityEpsilon && currentIntensity > kZeroIntensityEpsilon)
            {
                const float ratio = (currentIntensity >= prevMean) ? (currentIntensity / prevMean)
                                                                   : (prevMean / currentIntensity);
                if (ratio > kStepFactor)
                {
                    stepped = true;
                    nextMean = currentIntensity;
                }
                else
                {
                    nextMean = Math::Lerp(prevMean, currentIntensity, kEmaAlpha);
                }
            }
            else
            {
                nextMean = 0.0f;
            }

            const Mathematics::Vector3 deltaPos = light.PositionWS - existing->LastPositionWS;
            const float moveSq =
                deltaPos.x * deltaPos.x + deltaPos.y * deltaPos.y + deltaPos.z * deltaPos.z;
            if (moveSq > kMovePositionEpsilonSq)
                existing->LastMovedFrame = frame;

            existing->MeanIntensity = nextMean;
            existing->CurrentIntensity = currentIntensity;
            existing->SteppedThisFrame = stepped;
            if (stepped)
                existing->LastStepFrame = frame;
            existing->IsMovingLight =
                (existing->LastMovedFrame != 0u) &&
                ((frame - existing->LastMovedFrame) <= kMovingLightHoldFrames);
            existing->TombstoneEmitted = false;
            existing->LastSeenFrame = frame;

            // Keep last valid bounds when switched off so a switch-off tombstone resets old cells.
            if (currentIntensity > kZeroIntensityEpsilon)
            {
                existing->LastPositionWS = light.PositionWS;
                existing->LastRange = light.Range;
                existing->LastDirectionWS = dirNorm;
                existing->LastSpotCosOuter = light.SpotCosOuter;
                existing->LastType = light.Type;
            }
        }

        uint32_t flags = 0u;
        if (existing->SteppedThisFrame)
            flags |= kLightFlagStepped;
        if (existing->IsMovingLight)
            flags |= kLightFlagMoving;
        if (light.Type == 3u)
            flags |= kLightFlagEmitterProxy;

        const bool switchedOffNow =
            existing->SteppedThisFrame && currentIntensity <= kZeroIntensityEpsilon;
        if (switchedOffNow)
            flags |= kLightFlagTombstone;

        world.FrameTemporal[light.LightIndex] =
            LightTemporalGPU{existing->MeanIntensity, currentIntensity, existing->LastStepFrame, flags};

        if (light.Type == 0u)
            continue;

        if (switchedOffNow && existing->LastRange > 0.0f)
        {
            LightCullRecordGPU tomb{};
            tomb.PosRange = Mathematics::Vector4(existing->LastPositionWS.x, existing->LastPositionWS.y,
                                                 existing->LastPositionWS.z, existing->LastRange);
            tomb.DirSpotCosOuter = Mathematics::Vector4(
                existing->LastDirectionWS.x, existing->LastDirectionWS.y, existing->LastDirectionWS.z,
                existing->LastSpotCosOuter);
            tomb.ColorMean = Mathematics::Vector4(0.0f, 0.0f, 0.0f, 0.0f);
            tomb.LightIndex = light.LightIndex;
            tomb.LightType = existing->LastType;
            tomb.Flags = flags;
            world.FrameCullRecords.push_back(tomb);
            continue;
        }

        if (currentIntensity <= kZeroIntensityEpsilon || light.Range <= 0.0f)
            continue;

        const float meanWeight = (light.Type == 3u)
                                     ? (currentIntensity > kZeroIntensityEpsilon
                                            ? (existing->MeanIntensity / currentIntensity)
                                            : 0.0f)
                                     : existing->MeanIntensity;
        LightCullRecordGPU rec{};
        rec.PosRange =
            Mathematics::Vector4(light.PositionWS.x, light.PositionWS.y, light.PositionWS.z, light.Range);
        rec.DirSpotCosOuter = Mathematics::Vector4(dirNorm.x, dirNorm.y, dirNorm.z, light.SpotCosOuter);
        rec.ColorMean = Mathematics::Vector4(light.Color.r, light.Color.g, light.Color.b, meanWeight);
        rec.LightIndex = light.LightIndex;
        rec.LightType = light.Type;
        rec.Flags = flags;
        rec.RadiusOrDecay = light.Radius;
        world.FrameCullRecords.push_back(rec);
    }

    // Emit a 1-frame reset tombstone for lights removed this frame, and prune prior tombstones in place.
    for (auto it = world.History.begin(); it != world.History.end();)
    {
        LightHistoryState& state = it->second;
        if (state.LastSeenFrame == frame)
        {
            ++it;
            continue;
        }
        if (state.TombstoneEmitted || state.MeanIntensity <= kZeroIntensityEpsilon)
        {
            it = world.History.erase(it);
            continue;
        }
        state.MeanIntensity = 0.0f;
        state.CurrentIntensity = 0.0f;
        state.SteppedThisFrame = true;
        state.LastStepFrame = frame;
        state.IsMovingLight = false;
        state.TombstoneEmitted = true;

        if (state.LastType != 0u && state.LastRange > 0.0f)
        {
            LightCullRecordGPU tomb{};
            tomb.PosRange = Mathematics::Vector4(state.LastPositionWS.x, state.LastPositionWS.y,
                                                 state.LastPositionWS.z, state.LastRange);
            tomb.DirSpotCosOuter = Mathematics::Vector4(
                state.LastDirectionWS.x, state.LastDirectionWS.y, state.LastDirectionWS.z,
                state.LastSpotCosOuter);
            tomb.ColorMean = Mathematics::Vector4(0.0f, 0.0f, 0.0f, 0.0f);
            tomb.LightIndex = 0u;
            tomb.LightType = state.LastType;
            tomb.Flags = kLightFlagStepped | kLightFlagTombstone;
            world.FrameCullRecords.push_back(tomb);
        }
        ++it;
    }

    // Drop the CPU state of a world that no build declared during the last kWorldMaxIdleFrames builds of any world.
    for (auto it = m_Worlds.begin(); it != m_Worlds.end();)
    {
        if (it->first != worldId && it->second &&
            (m_GlobalTick - it->second->LastDeclaredTick) > kWorldMaxIdleFrames)
        {
            it = m_Worlds.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

bool GIWorldLightGrid::LoadBuildKernelIfNeeded()
{
    if (m_BuildKernel.LoadAttempted)
        return m_BuildKernel.PipelineId.IsValid();
    m_BuildKernel.LoadAttempted = true;
    if (!m_Device)
        return false;

    Rendering::ShaderPackage pkg{};
    std::string loadErr;
    if (!Rendering::LoadShaderPkg("Shaders/gi_light_grid_build.shaderpkg",
                                  m_Device->PreferredShaderSource(), pkg, &loadErr))
    {
        Logger::Log::Warning("GIWorldLightGrid: failed to load gi_light_grid_build.shaderpkg: {}", loadErr);
        return false;
    }
    auto itCs = pkg.stageBytes.find("cs");
    if (itCs == pkg.stageBytes.end() || itCs->second.empty())
    {
        Logger::Log::Warning("GIWorldLightGrid: gi_light_grid_build.shaderpkg missing cs stage");
        return false;
    }

    m_BuildKernel.Meta = std::make_unique<Rendering::ShaderMeta>(std::move(pkg.meta));
    Rendering::ComputePipelineDesc cd{};
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(itCs->second));
    cd.DebugName = "GI.LightGridBuild";

    m_BuildKernel.Set0Layout = Rendering::DescriptorSetLayoutDesc{};
    auto captureSet0 = [this](uint32_t setIndex, Rendering::DescriptorSetLayoutDesc& dsl)
    {
        if (setIndex == 0u)
            m_BuildKernel.Set0Layout = dsl;
    };
    std::string err;
    Rendering::MaterialHelper::ApplyShaderMetaToComputeDesc(
        *m_Device, *m_BuildKernel.Meta, cd, Rendering::MaterialBuilder::MergeMode::Auto, {true, 128},
        captureSet0, &err);
    m_BuildKernel.PipelineId = m_Device->InternComputePipeline(std::move(cd));
    return m_BuildKernel.PipelineId.IsValid();
}

GIWorldLightGrid::FrameBindings GIWorldLightGrid::DeclareBuildPassWithLights(
    Rendering::RenderGraph::RGFrame& frame, std::span<const LightInput> lights,
    const Mathematics::Vector3& anchorWS, uint64_t worldId)
{
    namespace RG = Rendering::RenderGraph;
    FrameBindings out{};
    if (!m_Device)
        return out;

    UpdateLightHistory(lights, worldId);
    if (!LoadBuildKernelIfNeeded())
        return out;

    WorldState& world = GetOrCreateWorld(worldId);
    const uint64_t cellMetaBytes = GetCellMetaBytes();
    const uint64_t cellIndicesBytes = GetCellIndicesBytes();

    Rendering::BufferDesc metaDesc{};
    metaDesc.size = cellMetaBytes;
    metaDesc.usage = static_cast<uint32_t>(Rendering::BufferUsage::Storage) |
                     static_cast<uint32_t>(Rendering::BufferUsage::TransferDst) |
                     static_cast<uint32_t>(Rendering::BufferUsage::TransferSrc);
    metaDesc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    metaDesc.debugName = world.CellMetaName.c_str();

    Rendering::BufferDesc indicesDesc{};
    indicesDesc.size = cellIndicesBytes;
    indicesDesc.usage = static_cast<uint32_t>(Rendering::BufferUsage::Storage) |
                        static_cast<uint32_t>(Rendering::BufferUsage::TransferDst) |
                        static_cast<uint32_t>(Rendering::BufferUsage::TransferSrc);
    indicesDesc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    indicesDesc.debugName = world.CellIndicesName.c_str();

    bool metaFresh = false;
    bool indicesFresh = false;
    const RG::RGBuffer cellMetaRG =
        frame.ImportPersistentBuffer(world.CellMetaName.c_str(), metaDesc, &metaFresh);
    const RG::RGBuffer cellIndicesRG =
        frame.ImportPersistentBuffer(world.CellIndicesName.c_str(), indicesDesc, &indicesFresh);
    if (!cellMetaRG.IsValid() || !cellIndicesRG.IsValid())
        return out;

    if (metaFresh)
    {
        frame.AddBufferZeroInit(cellMetaRG, world.ZeroMetaPassName.c_str());
        world.CascadeValid.fill(false);
    }
    if (indicesFresh)
        frame.AddBufferZeroInit(cellIndicesRG, world.ZeroIndicesPassName.c_str());

    auto paramsUpload = frame.AllocUpload<GridParamsGPU>();
    if (!paramsUpload.Valid())
        return out;

    GridParamsGPU params{};
    params.GridConfig[0] = m_Config.CascadeCount;
    params.GridConfig[1] = m_Config.MaxLightsPerCell;
    params.GridConfig[2] = world.FrameIndex;
    params.GridConfig[3] = 1u;
    params.LightCounts[0] = static_cast<uint32_t>(world.FrameCullRecords.size());
    params.LightCounts[1] = static_cast<uint32_t>(world.FrameTemporal.size());
    params.LightCounts[2] = kCellResetCooldownFrames;
    params.LightCounts[3] = world.FrameDirectionalCount;
    params.BaseParams = Mathematics::Vector4(m_Config.BaseCellSize, 0.0f, 0.0f, 0.0f);
    for (uint32_t d = 0u; d < kMaxDirectionalIndices; ++d)
        params.DirectionalIndices[d] = world.FrameDirectionalIndices[d];

    std::array<Mathematics::Vector3Int, kMaxCascades> nextOrigins{};
    for (uint32_t c = 0u; c < m_Config.CascadeCount; ++c)
    {
        const float cellSize = m_Config.BaseCellSize * static_cast<float>(1u << c);
        const Mathematics::Vector3Int origin = ComputeCascadeOriginCell(anchorWS, cellSize);
        nextOrigins[c] = origin;
        params.CascadeOrigin[c][0] = origin.x;
        params.CascadeOrigin[c][1] = origin.y;
        params.CascadeOrigin[c][2] = origin.z;
        params.CascadeOrigin[c][3] = 0;
        params.PrevCascadeOrigin[c][0] = world.PrevOriginCell[c].x;
        params.PrevCascadeOrigin[c][1] = world.PrevOriginCell[c].y;
        params.PrevCascadeOrigin[c][2] = world.PrevOriginCell[c].z;
        params.PrevCascadeOrigin[c][3] = world.CascadeValid[c] ? 1 : 0;
    }
    *paramsUpload.Ptr = params;

    const uint64_t temporalBytes = world.FrameTemporal.size() * sizeof(LightTemporalGPU);
    auto temporalUpload = frame.AllocUpload(temporalBytes, 256u);
    if (!temporalUpload.Ptr)
        return out;
    std::memcpy(temporalUpload.Ptr, world.FrameTemporal.data(), temporalBytes);

    const uint64_t cullBytes =
        std::max<size_t>(world.FrameCullRecords.size(), 1u) * sizeof(LightCullRecordGPU);
    auto cullUpload = frame.AllocUpload(cullBytes, 256u);
    if (!cullUpload.Ptr)
        return out;
    if (!world.FrameCullRecords.empty())
        std::memcpy(cullUpload.Ptr, world.FrameCullRecords.data(),
                    world.FrameCullRecords.size() * sizeof(LightCullRecordGPU));
    else
        std::memset(cullUpload.Ptr, 0, sizeof(LightCullRecordGPU));

    const Rendering::ComputePipelineId buildPipe = m_BuildKernel.PipelineId;
    const Rendering::DescriptorSetLayoutDesc buildLayout = m_BuildKernel.Set0Layout;
    const Rendering::ShaderMeta* buildMeta = m_BuildKernel.Meta.get();
    const uint32_t totalCells = m_Config.CascadeCount * kCellsPerCascade;
    const uint32_t groups = (totalCells + kBuildGroupSize - 1u) / kBuildGroupSize;

    frame.AddComputePass(
        "GI.LightGridBuild", Rendering::PassPhase::kEarlySetup,
        [cellMetaRG, cellIndicesRG](RG::RGPassBuilder& p)
        {
            p.RequestAsyncCompute();
            p.PreventCulling();
            p.Read(cellMetaRG, RG::RGBufferRead::Storage);
            p.Write(cellMetaRG, RG::RGBufferWrite::Storage);
            p.Write(cellIndicesRG, RG::RGBufferWrite::Storage);
        },
        [buildPipe, buildLayout, buildMeta, paramsUpload, cellMetaRG, cellMetaBytes, cellIndicesRG,
         cellIndicesBytes, cullUpload, cullBytes, groups](RG::RGContext& ctx)
        {
            auto* dev = ctx.GetDevice();
            auto* cl = ctx.Cmd;
            if (!dev || !cl || !buildMeta)
                return;
            const Rendering::BufferHandle metaBuf = ctx.GetBuffer(cellMetaRG);
            const Rendering::BufferHandle indicesBuf = ctx.GetBuffer(cellIndicesRG);
            if (!metaBuf.IsValid() || !indicesBuf.IsValid())
                return;

            Rendering::DescriptorSetDesc dsDesc{};
            dsDesc.layout = buildLayout;
            dsDesc.transient = true;
            dsDesc.debugName = "GI.LightGridBuild.Set0";
            auto ds = dev->CreateDescriptorSet(dsDesc);
            Rendering::NamedDescriptorWriter wd(dev, ds, *buildMeta, 0u);
            wd.AddUniformBuffer("GILightGridParams", paramsUpload.Buffer, paramsUpload.Offset,
                                sizeof(GridParamsGPU));
            wd.AddStorageBuffer("GILightGridCellMeta", metaBuf, 0u, cellMetaBytes);
            wd.AddStorageBuffer("GILightGridCellIndices", indicesBuf, 0u, cellIndicesBytes);
            wd.AddStorageBuffer("GILightCullRecords", cullUpload.Buffer, cullUpload.Offset, cullBytes);
            wd.Flush();

            Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(buildPipe);
            if (!pipe.IsValid())
                return;
            cl->SetPipeline(pipe);
            cl->BindDescriptorSet(0u, ds, pipe);
            cl->Dispatch(groups, 1u, 1u);
        });

    for (uint32_t c = 0u; c < m_Config.CascadeCount; ++c)
    {
        world.PrevOriginCell[c] = nextOrigins[c];
        world.CascadeValid[c] = true;
    }

    out.ParamsBuffer = paramsUpload.Buffer;
    out.ParamsOffset = paramsUpload.Offset;
    out.ParamsBytes = sizeof(GridParamsGPU);
    out.CellMetaRG = cellMetaRG;
    out.CellMetaBytes = cellMetaBytes;
    out.CellIndicesRG = cellIndicesRG;
    out.CellIndicesBytes = cellIndicesBytes;
    out.TemporalBuffer = temporalUpload.Buffer;
    out.TemporalOffset = temporalUpload.Offset;
    out.TemporalBytes = temporalBytes;
    out.Valid = true;
    return out;
}

}  // namespace GameEngine::Engine::Renderer
