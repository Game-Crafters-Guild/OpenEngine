#include "CBTTerrainECS/GITraceSceneFeature.h"

#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrainECS/CBTRenderFeature.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/TextureService.h"
#include "Logger/Logger.h"
#include "Mathematics/Rect.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector4.h"
#include "Ocean/OceanAnchor.h"
#include "Ocean/OceanRenderFeature.h"
#include "Rendering/Core/BarrierMapping.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Terrain/TerrainMaterialRecord.h"
#include "Terrain/TerrainTypes.h"
#include "TerrainECS/TerrainPageFeature.h"
#include "TerrainECS/TerrainRenderFeature.h"
#include "Types/Fnv1a.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace GameEngine::CBTTerrainECS
{

namespace
{
namespace RG = Rendering::RenderGraph;

constexpr int32_t kWaterUploadPhase = Rendering::PassPhase::kEarlySetup;
// After CBT.Update (kEarlySetup + 1) and TerrainShadow.Bake (kEarlySetup + 2), ahead of DDGI and world passes.
constexpr int32_t kClipmapBakePhase = Rendering::PassPhase::kEarlySetup + 2;
constexpr int32_t kClipmapMinMaxPhase = Rendering::PassPhase::kEarlySetup + 3;
constexpr uint32_t kWorkgroupSide = 8u;
constexpr uint32_t kPageDirtyGridSide = 8u;

struct alignas(16) Uvec4Lane
{
    uint32_t X = 0u;
    uint32_t Y = 0u;
    uint32_t Z = 0u;
    uint32_t W = 0u;
};
static_assert(sizeof(Uvec4Lane) == 16u);

// GLSL mirror: GITerrainClipmapBakeParams in gi_terrain_clipmap_bake.comp (std140).
struct alignas(16) ClipmapBakeParamsUBO
{
    Uvec4Lane Rect{};
    Uvec4Lane Mode{};
    Mathematics::Vector4 LocalOriginTexel{};
    Mathematics::Vector4 TerrainBounds{};
    Mathematics::Vector4 HeightAndFallback{};
    Mathematics::Vector4 FallbackColor{};
    Uvec4Lane AtlasParams0{};
    Uvec4Lane AtlasParams1{};
    Uvec4Lane AtlasColorBindless{};
    Mathematics::Vector4 PlanetRelief{};
    Mathematics::Vector4 TangentRight{};
    Mathematics::Vector4 TangentUp{};
    Mathematics::Vector4 TangentForward{};
};
static_assert(sizeof(ClipmapBakeParamsUBO) == 208u);

// GLSL mirror: GITerrainClipmapMinMaxParams in gi_terrain_clipmap_minmax.comp (std140).
struct alignas(16) ClipmapMinMaxParamsUBO
{
    Uvec4Lane Params{}; // x = mipIndex, y = dirtyLevelMask, z = dstDim, w = 0
};
static_assert(sizeof(ClipmapMinMaxParamsUBO) == 16u);

struct ClipmapRectDispatch
{
    Rendering::BufferHandle Ubo{};
    uint64_t UboOffset = 0u;
    uint32_t GroupsX = 0u;
    uint32_t GroupsY = 0u;
};

struct WaterUploadPassData
{
    RG::RGBuffer WaterRG{};
    Rendering::BufferHandle StagingBuf{};
    uint64_t StagingOffset = 0u;
    uint64_t ContentKey = 0u;
};

// Default mid-tone earth diffuse linear albedo when splat/material tables are absent.
const ColorLinear kDefaultTerrainFallbackColor(0.18f, 0.20f, 0.14f, 1.0f);
// Default calm deep/shallow ocean colors matching OceanParamsGPU defaults when CBTWaterPlane fallback is used.
const ColorLinear kDefaultOceanDeepColor(0.05f, 0.07f, 0.20f, 1.0f);
const ColorLinear kDefaultOceanShallowColor(0.42f, 0.75f, 0.69f, 1.0f);

constexpr std::array<const char*, CBTTerrain::kGITerrainClipmapMinMaxMips> kMinMaxPassNames = {
    "GI.TerrainClipmap.MinMax",      "GI.TerrainClipmap.MinMax.Mip1", "GI.TerrainClipmap.MinMax.Mip2",
    "GI.TerrainClipmap.MinMax.Mip3", "GI.TerrainClipmap.MinMax.Mip4", "GI.TerrainClipmap.MinMax.Mip5",
    "GI.TerrainClipmap.MinMax.Mip6", "GI.TerrainClipmap.MinMax.Mip7",
};

void RecordWaterUploadPass(RG::RGContext& ctx, const WaterUploadPassData& data)
{
    if (!ctx.Cmd)
        return;
    const Rendering::BufferHandle dst = ctx.GetBuffer(data.WaterRG);
    if (!dst.IsValid())
        return;
    ctx.Cmd->CopyBuffer(data.StagingBuf, dst, sizeof(CBTTerrain::GIWaterPlaneBufferGPU), data.StagingOffset, 0u);
    ctx.CommitContentKey(data.WaterRG, data.ContentKey);
}

void DeclareTransientWaterUpload(RG::RGPassBuilder& p, RG::RGBuffer waterRG)
{
    p.Write(waterRG, RG::RGBufferWrite::CopyDst);
}

void RecordTransientWaterUploadPass(RG::RGContext& ctx, const WaterUploadPassData& data)
{
    if (!ctx.Cmd)
        return;
    const Rendering::BufferHandle dst = ctx.GetBuffer(data.WaterRG);
    if (!dst.IsValid())
        return;
    ctx.Cmd->CopyBuffer(data.StagingBuf, dst, sizeof(CBTTerrain::GIWaterPlaneBufferGPU), data.StagingOffset, 0u);
}

bool HasActivePlanarTerrain(const Engine::Renderer::RenderServices& rs)
{
    const auto* cbt = rs.GetFeature<CBTRenderFeature>();
    return cbt && cbt->IsActive() && cbt->GetDomainConfig().DomainMode == CBTTerrain::kDomainPlanar;
}

bool HasActiveSphericalTerrain(const Engine::Renderer::RenderServices& rs)
{
    const auto* cbt = rs.GetFeature<CBTRenderFeature>();
    return cbt && cbt->IsActive() && cbt->GetDomainConfig().DomainMode == CBTTerrain::kDomainSpherical;
}

void QueryFallbackWaterPlane(const Engine::Renderer::RenderServices& rs, bool& outPresent, float& outSurfaceY)
{
    outPresent = false;
    outSurfaceY = 0.0f;
    if (HasActivePlanarTerrain(rs))
    {
        const auto* cbt = rs.GetFeature<CBTRenderFeature>();
        const CBTWaterPlane& fallback = cbt->GetWaterPlane();
        if (fallback.Source == CBTWaterPlaneSource::TerrainSeaLevel)
        {
            outPresent = true;
            outSurfaceY = fallback.SurfaceY;
        }
    }
}
} // namespace

struct GITraceSceneFeature::WaterSnapshotCache
{
    const Ocean::OceanRenderFeature* LastOcean = nullptr;
    uint64_t LastOceanSerial = 0u;
    Ocean::OceanRenderFeature::WaterPlaneSnapshot Snapshot{};
};

struct GITraceSceneFeature::ClipmapTerrainInputs
{
    TerrainECS::TerrainInstanceInfo DrawnScratch{};
    TerrainShadowSource Source{};
    CBTTerrain::PlanarTerrainBounds Bounds{};
    CBTTerrain::GITerrainClipmapDirtyUV DirtyUV{};
    uint32_t TerrainIndex = 0u;
    bool HasTerrainIndex = false;
    bool AtlasBacked = false;
    Rendering::TextureHandle AtlasHeightTexture{};
    Rendering::TextureHandle AtlasCoarseTexture{};
    uint32_t AtlasDim = 0u;
    uint32_t AtlasSlotStride = 0u;
    uint32_t AtlasSlotsPerRow = 0u;
    uint32_t AtlasTileRes = 0u;
    uint32_t AtlasTilesPerAxisX = 0u;
    uint32_t AtlasTilesPerAxisZ = 0u;
    uint32_t AtlasCoarseDim = 0u;
    uint32_t AtlasSplatBindless = 0u;
    uint32_t AtlasSplatCoarseBindless = 0u;
    uint32_t AtlasColorBindless = 0u;
    uint32_t AtlasColorCoarseBindless = 0u;
    uint64_t AtlasTableVersion = 0u;
    std::vector<uint8_t> AtlasRowBytes;
    RG::RGPassId HeightUploadPass = RG::kInvalidId;
    bool IsSpherical = false;
    CBTTerrain::GITerrainClipmapTangentFrame TangentFrame{};
    float PlanetRadius = 0.0f;
    float ReliefAmplitude = 0.0f;
    float ReliefFrequency = 0.0f;
    uint32_t ReliefOctaves = 1u;
};

struct GITraceSceneFeature::ClipmapMaterialBindings
{
    Rendering::BufferHandle TerrainParamsSSBO{};
    Rendering::BufferHandle TerrainMaterialSSBO{};
    uint64_t TerrainParamsBytes = 0u;
    uint64_t TerrainMaterialBytes = 0u;
    uint32_t TerrainRow = 0u;
    bool CanUseBindlessMaterials = false;
    bool HasMaterialData = false;
};

struct GITraceSceneFeature::ClipmapPreparedUploads
{
    std::vector<ClipmapRectDispatch> Dispatches;
    std::array<RG::RGFrame::TypedUpload<ClipmapMinMaxParamsUBO>, CBTTerrain::kGITerrainClipmapMinMaxMips>
        MinMaxUploads{};
    RG::RGUploadRing::Alloc AtlasRowsAlloc{};
    uint64_t AtlasRowsBytes = sizeof(uint32_t) * 4u;
};

struct GITraceSceneFeature::ClipmapBakePassData
{
    const Kernel* BakeKernel = nullptr;
    RG::RGTexture HeightRG{};
    RG::RGTexture AtlasHeightRG{};
    RG::RGTexture BaseRG{};
    Rendering::BufferHandle AtlasRowsBuf{};
    uint64_t AtlasRowsOffset = 0u;
    uint64_t AtlasRowsBytes = 0u;
    Rendering::BufferHandle TerrainMaterialSSBO{};
    uint64_t TerrainMaterialBytes = 0u;
    Rendering::BufferHandle TerrainParamsSSBO{};
    uint64_t TerrainParamsBytes = 0u;
    Rendering::DescriptorSetHandle BindlessSet{};
    Rendering::BufferHandle PageBuf{};
    uint64_t PageOff = 0u;
    uint64_t PageBytes = 0u;
    std::vector<ClipmapRectDispatch> Dispatches;
    uint64_t Serial = 0u;
};

struct GITraceSceneFeature::ClipmapMinMaxPassData
{
    const Kernel* MinMaxKernel = nullptr;
    RG::RGTexture BaseRG{};
    RG::RGTexture MinMaxRG{};
    Rendering::BufferHandle Ubo{};
    uint64_t UboOffset = 0u;
    uint32_t Mip = 0u;
};

GITraceSceneFeature::GITraceSceneFeature()
    : m_ClipmapInputsScratch(std::make_unique<ClipmapTerrainInputs>()),
      m_WaterSnapshotCache(std::make_unique<WaterSnapshotCache>())
{
}

GITraceSceneFeature::~GITraceSceneFeature()
{
    DestroyOwnedDeviceObjects();
}

bool GITraceSceneFeature::HasTraceableTerrainOrWater(const Engine::Renderer::RenderServices& rs)
{
    if (HasActivePlanarTerrain(rs) || HasActiveSphericalTerrain(rs))
        return true;
    const auto* ocean = rs.GetFeature<Ocean::OceanRenderFeature>();
    return ocean && ocean->HasTraceableWaterPlanes();
}

void GITraceSceneFeature::ApplyRequestAnchor(const GITraceSceneRequest& request)
{
    m_TraceAnchorWorldX = static_cast<double>(request.AnchorSector.x) * Mathematics::kWorldSectorSize;
    m_TraceAnchorWorldY = static_cast<double>(request.AnchorSector.y) * Mathematics::kWorldSectorSize;
    m_TraceAnchorWorldZ = static_cast<double>(request.AnchorSector.z) * Mathematics::kWorldSectorSize;
}

void GITraceSceneFeature::RequestForFrame(RG::RGFrame& frame, const GITraceSceneRequest& request)
{
    // Preserve the active frame anchor once terrain or water has already been declared for this frame.
    if (HasTerrainClipmap(frame) || IsWaterDeclaredForFrame(frame))
        return;
    m_Request.Stamp.Stamp(frame);
    m_Request.Active = true;
    m_Request.Request = request;
    ApplyRequestAnchor(request);
}

GITraceSceneFrame GITraceSceneFeature::DeclareForConsumer(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame,
                                                          const GITraceSceneRequest& request)
{
    if (!IsRequestedForFrame(frame) && !HasTerrainClipmap(frame) && !IsWaterDeclaredForFrame(frame))
        RequestForFrame(frame, request);
    if (!HasTerrainClipmap(frame))
        TryDeclareActiveTerrainClipmap(rs, frame);
    DeclareWaterPlanes(rs, frame);

    GITraceSceneFrame out{};
    if (HasTerrainClipmap(frame))
    {
        out.TerrainBase = m_ClipmapFrame.Base;
        out.TerrainMinMax = m_ClipmapFrame.MinMax;
        const double reqAnchorX = static_cast<double>(request.AnchorSector.x) * Mathematics::kWorldSectorSize;
        const double reqAnchorY = static_cast<double>(request.AnchorSector.y) * Mathematics::kWorldSectorSize;
        const double reqAnchorZ = static_cast<double>(request.AnchorSector.z) * Mathematics::kWorldSectorSize;
        if (m_ClipmapIsSpherical)
        {
            if (reqAnchorX != m_TraceAnchorWorldX || reqAnchorY != m_TraceAnchorWorldY ||
                reqAnchorZ != m_TraceAnchorWorldZ)
            {
                out.ClipmapGPUParams = CBTTerrain::BuildGITerrainClipmapSphericalGPUParams(
                    m_LevelStates, m_SphericalFrame, Mathematics::WorldPosition{reqAnchorX, reqAnchorY, reqAnchorZ},
                    CBTTerrain::kGITerrainClipmapBaseTexelSize);
            }
            else
            {
                out.ClipmapGPUParams = m_ClipmapGPUParams;
            }
        }
        else if (reqAnchorX != m_TraceAnchorWorldX || reqAnchorZ != m_TraceAnchorWorldZ)
        {
            out.ClipmapGPUParams = CBTTerrain::BuildGITerrainClipmapGPUParams(
                m_LevelStates, reqAnchorX, reqAnchorZ, CBTTerrain::kGITerrainClipmapBaseTexelSize);
        }
        else
        {
            out.ClipmapGPUParams = m_ClipmapGPUParams;
        }
        out.ClipmapPointSampler = m_ClipmapPointSampler;
        out.TerrainBakeSerial = m_NextBakeSerial;
    }
    if (IsWaterDeclaredForFrame(frame) && m_WaterFrame.Buffer.IsValid())
    {
        if (m_LastWaterPlaneCount > 0u &&
            (request.AnchorSector.x != m_WaterFrame.AnchorSector.x ||
             request.AnchorSector.z != m_WaterFrame.AnchorSector.z))
        {
            DeclareReanchoredWaterPlanes(rs, frame, request.AnchorSector, out);
        }
        else
        {
            out.WaterPlanes = m_WaterFrame.Buffer;
            out.WaterAnchorSector = request.AnchorSector;
            out.WaterPlaneCount = m_LastWaterPlaneCount;
            out.WaterContentKey = m_WaterContentKey;
        }
    }
    return out;
}

void GITraceSceneFeature::ClearSphericalClipmapState(RG::RGFrame& frame)
{
    m_ClipmapFrame = ClipmapFrameState{};
    m_ClipmapFrame.Stamp.Stamp(frame);
    m_ClipmapGPUParams = {};
    m_ClipmapIsSpherical = false;
    m_SphericalFrame = {};
    m_BakedKey.reset();
    m_PendingBake.reset();
}

void GITraceSceneFeature::TryDeclareActiveTerrainClipmap(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame)
{
    if (m_ClipmapFrame.Stamp.IsFor(frame))
        return;
    const auto* cbt = rs.GetFeature<CBTRenderFeature>();
    if (!cbt || !cbt->IsActive() || !cbt->UpdateDeclaredInGraph(&frame, frame.FrameIndex()))
        return;

    const CBTRenderFeature::DomainConfig& domain = cbt->GetDomainConfig();
    if (domain.DomainMode == CBTTerrain::kDomainSpherical)
    {
        if (cbt->DrawnSphericalPlanetReadsEditedPages(rs))
        {
            ClearSphericalClipmapState(frame);
            const uint64_t planetBits = domain.PlanetEntity.Bits();
            if (!m_EditedPlanetRefusalWarned || m_LastEditedPlanetEntityBits != planetBits)
            {
                m_EditedPlanetRefusalWarned = true;
                m_LastEditedPlanetEntityBits = planetBits;
                Logger::Log::Warning(
                    "This spherical planet has height edits, which GI reference terrain tracing does not read: "
                    "reference rays see no ground on this planet; water still traces.");
            }
            return;
        }
        m_EditedPlanetRefusalWarned = false;
        m_LastEditedPlanetEntityBits = 0u;

        const double planetRadius = static_cast<double>(domain.PlanetRadius);
        const Mathematics::WorldPosition& centerWS = m_Request.Request.ClipmapCenterWS;
        const double altitude =
            CBTTerrain::ComputeGITerrainClipmapPlanetAltitude(domain.PlanetCenter, planetRadius, centerWS);
        if (!std::isfinite(altitude) ||
            altitude > static_cast<double>(CBTTerrain::kGITerrainClipmapOrbitalHandoffAltitude))
        {
            ClearSphericalClipmapState(frame);
            return;
        }

        bool needNewFrame = !m_SphericalFrame.IsValid() || m_SphericalFrame.PlanetCenterWS != domain.PlanetCenter ||
                            m_SphericalFrame.PlanetRadius != planetRadius;
        if (!needNewFrame)
        {
            const Mathematics::Vector3F64 delta = centerWS.ExactOffsetFrom(m_SphericalFrame.TangentPointWS);
            const double tx = Mathematics::Vector3F64::Dot(delta, m_SphericalFrame.Right);
            const double tz = Mathematics::Vector3F64::Dot(delta, m_SphericalFrame.Forward);
            const double maxDrift = std::min(CBTTerrain::kGITerrainClipmapSphereReanchorRadiusRatio * planetRadius,
                                             CBTTerrain::kGITerrainClipmapMaxSphereReanchorMeters);
            const double driftSq = tx * tx + tz * tz;
            const Mathematics::Vector3F64 centerOffset = centerWS.ExactOffsetFrom(domain.PlanetCenter);
            const double centerLen = centerOffset.Length();
            const double cosTilt =
                centerLen > 1.0e-6 ? Mathematics::Vector3F64::Dot(centerOffset / centerLen, m_SphericalFrame.Up) : 0.0;
            if (!std::isfinite(driftSq) || driftSq > maxDrift * maxDrift || cosTilt < 0.99)
                needNewFrame = true;
        }
        if (needNewFrame && !CBTTerrain::BuildGITerrainClipmapTangentFrame(domain.PlanetCenter, planetRadius, centerWS,
                                                                           m_SphericalFrame))
        {
            ClearSphericalClipmapState(frame);
            return;
        }

        ClipmapTerrainInputs& in = *m_ClipmapInputsScratch;
        in.Source = {};
        in.Bounds = {};
        in.DirtyUV = {};
        in.HasTerrainIndex = false;
        in.TerrainIndex = 0u;
        in.AtlasBacked = false;
        in.AtlasHeightTexture = {};
        in.AtlasCoarseTexture = {};
        in.AtlasDim = 0u;
        in.AtlasSlotStride = 0u;
        in.AtlasSlotsPerRow = 0u;
        in.AtlasTileRes = 0u;
        in.AtlasTilesPerAxisX = 0u;
        in.AtlasTilesPerAxisZ = 0u;
        in.AtlasCoarseDim = 0u;
        in.AtlasSplatBindless = 0u;
        in.AtlasSplatCoarseBindless = 0u;
        in.AtlasColorBindless = 0u;
        in.AtlasColorCoarseBindless = 0u;
        in.AtlasTableVersion = 0u;
        in.AtlasRowBytes.clear();
        in.HeightUploadPass = RG::kInvalidId;
        in.IsSpherical = true;
        in.TangentFrame = m_SphericalFrame;
        in.PlanetRadius = domain.PlanetRadius;
        in.ReliefAmplitude = domain.ReliefAmplitude;
        in.ReliefFrequency = domain.ReliefFrequency;
        in.ReliefOctaves = std::max(domain.ReliefOctaves, 1u);
        if (const auto* terrainFeature = rs.GetFeature<TerrainECS::TerrainRenderFeature>();
            terrainFeature && terrainFeature->CopyDrawnTerrain(in.DrawnScratch))
        {
            in.TerrainIndex = in.DrawnScratch.Handle.Index;
            in.HasTerrainIndex = true;
        }
        DeclareTerrainClipmap(rs, frame, in);
        return;
    }

    m_EditedPlanetRefusalWarned = false;
    m_LastEditedPlanetEntityBits = 0u;
    if (domain.DomainMode != CBTTerrain::kDomainPlanar)
        return;
    const auto* terrainFeature = rs.GetFeature<TerrainECS::TerrainRenderFeature>();
    if (!terrainFeature)
        return;
    if (!terrainFeature->CopyDrawnTerrain(m_ClipmapInputsScratch->DrawnScratch))
        return;
    const TerrainECS::TerrainInstanceInfo& drawn = m_ClipmapInputsScratch->DrawnScratch;

    const Mathematics::Vector4 surfaceExtent = CBTRenderFeature::SurfaceExtentOf(drawn, CBTTerrain::kDomainPlanar);
    CBTTerrain::PlanarTerrainBounds bounds{};
    bounds.TerrainX = drawn.Corner.ExactX();
    bounds.TerrainZ = drawn.Corner.ExactZ();
    bounds.BaseY = drawn.WorldOriginY;
    bounds.SizeX = drawn.SizeX;
    bounds.SizeZ = drawn.SizeZ;
    bounds.CasterSizeX = bounds.SizeX * std::min(surfaceExtent.x, 1.0f);
    bounds.CasterSizeZ = bounds.SizeZ * std::min(surfaceExtent.y, 1.0f);
    bounds.HeightScale = drawn.HeightScale;

    const TerrainShadowSource source = cbt->GetTerrainShadowSource();
    const CBTTerrain::HeightChangeCells changed = cbt->ChangedHeightCells(source);
    const CBTTerrain::GITerrainClipmapDirtyUV dirtyUV{changed.Bounds().X, changed.Bounds().Y,
                                                     changed.Bounds().Right(), changed.Bounds().Bottom()};
    PopulateClipmapTerrainInputs(*terrainFeature, frame, drawn, bounds, source, dirtyUV, *m_ClipmapInputsScratch);
    DeclareTerrainClipmap(rs, frame, *m_ClipmapInputsScratch);
}

bool GITraceSceneFeature::SyncOceanWaterSnapshot(Engine::Renderer::RenderServices& rs)
{
    const auto* ocean = rs.GetFeature<Ocean::OceanRenderFeature>();
    if (ocean)
    {
        const uint64_t serial = ocean->GetWaterPlaneChangeSerial();
        if (m_WaterSnapshotCache->LastOcean != ocean || m_WaterSnapshotCache->LastOceanSerial != serial)
        {
            ocean->CopyWaterPlaneSnapshot(m_WaterSnapshotCache->Snapshot);
            m_WaterSnapshotCache->LastOcean = ocean;
            m_WaterSnapshotCache->LastOceanSerial = serial;
            ++m_OceanSnapshotCopyCount;
            return true;
        }
        return false;
    }

    if (m_WaterSnapshotCache->LastOcean != nullptr)
    {
        m_WaterSnapshotCache->Snapshot = {};
        m_WaterSnapshotCache->LastOcean = nullptr;
        m_WaterSnapshotCache->LastOceanSerial = 0u;
        return true;
    }
    return false;
}

void GITraceSceneFeature::BuildWaterPlaneBufferForAnchor(Engine::Renderer::RenderServices& rs, double anchorWorldX,
                                                         double anchorWorldZ, bool logOverflowWarning,
                                                         CBTTerrain::GIWaterPlaneBufferGPU& outBuffer,
                                                         uint32_t& outPlaneCount, uint64_t& outContentKey)
{
    m_WaterInputScratch.HasOcean = false;
    m_WaterInputScratch.ConstrainSurface = false;
    m_WaterInputScratch.OceanSeaLevel = 0.0f;
    m_WaterInputScratch.HasFallbackPlane = false;
    m_WaterInputScratch.FallbackSeaLevel = 0.0f;
    m_WaterInputScratch.LogOverflowWarning = logOverflowWarning;
    m_WaterInputScratch.Boxes.clear();
    m_WaterInputScratch.Polygons.clear();
    m_WaterInputScratch.MaterialZones.clear();

    const auto& snap = m_WaterSnapshotCache->Snapshot;
    if (m_WaterSnapshotCache->LastOcean != nullptr && snap.HasOcean)
    {
        const Mathematics::WorldPosition oceanOrigin = Ocean::OceanAnchorOrigin(snap.Anchor);
        const float offsetX = static_cast<float>(oceanOrigin.X - anchorWorldX);
        const float offsetZ = static_cast<float>(oceanOrigin.Z - anchorWorldZ);

        m_WaterInputScratch.HasOcean = true;
        m_WaterInputScratch.ConstrainSurface = snap.ConstrainSurface;
        m_WaterInputScratch.OceanSeaLevel = snap.SeaLevel;
        m_WaterInputScratch.OceanBaseColor = CBTTerrain::ResolveGIWaterBaseColor(snap.DeepColor, snap.ShallowColor);

        m_WaterInputScratch.MaterialZones.reserve(snap.WaterMaterials.size());
        for (const Ocean::OceanWaterMaterialGPU& mat : snap.WaterMaterials)
        {
            CBTTerrain::GIWaterMaterialZoneInput zone{};
            zone.BoundsMinMaxXZ = Mathematics::Vector4(mat.Bounds.x + offsetX, mat.Bounds.y + offsetZ,
                                                       mat.Bounds.z + offsetX, mat.Bounds.w + offsetZ);
            const float clampedPoints =
                std::clamp(mat.PointCount, 0.0f, static_cast<float>(CBTTerrain::kGIMaxWaterPolygonVertices));
            const uint32_t ptCount = static_cast<uint32_t>(clampedPoints + 0.5f);
            zone.VertexCount = ptCount;
            for (uint32_t i = 0u; i < ptCount; ++i)
                zone.VerticesXZ[i] = Mathematics::Vector2(mat.Points[i].x + offsetX, mat.Points[i].y + offsetZ);
            zone.BaseColor = CBTTerrain::ResolveGIWaterBaseColor(mat.Deep, mat.Shallow);
            zone.Priority = mat.Priority;
            m_WaterInputScratch.MaterialZones.push_back(zone);
        }

        if (snap.ConstrainSurface)
        {
            m_WaterInputScratch.Boxes.reserve(snap.WaterBodies.size());
            for (const Ocean::OceanRenderFeature::WaterBodyBox& b : snap.WaterBodies)
            {
                if (!b.Drawn)
                    continue;
                CBTTerrain::GIWaterBoxInput box{};
                box.CenterXZ = Mathematics::Vector2(b.CenterXZ.x + offsetX, b.CenterXZ.y + offsetZ);
                box.HalfExtentXZ = b.HalfExtentXZ;
                box.SurfaceY = snap.SeaLevel;
                box.BaseColor = m_WaterInputScratch.OceanBaseColor;
                m_WaterInputScratch.Boxes.push_back(box);
            }

            m_WaterInputScratch.Polygons.reserve(snap.WaterBodyPolygons.size());
            for (const Ocean::OceanRenderFeature::WaterBodyPolygon& p : snap.WaterBodyPolygons)
            {
                if (!p.Drawn || p.PointCount < 3u)
                    continue;
                CBTTerrain::GIWaterPolygonInput poly{};
                poly.SurfaceY = snap.SeaLevel;
                poly.BaseColor = m_WaterInputScratch.OceanBaseColor;
                poly.VertexCount = std::min(p.PointCount, CBTTerrain::kGIMaxWaterPolygonVertices);
                for (uint32_t i = 0u; i < poly.VertexCount; ++i)
                    poly.VerticesXZ[i] = Mathematics::Vector2(p.PointsXZ[i].x + offsetX, p.PointsXZ[i].y + offsetZ);
                m_WaterInputScratch.Polygons.push_back(poly);
            }
        }
    }

    if (!m_WaterInputScratch.HasOcean)
    {
        bool fallbackPresent = false;
        float fallbackY = 0.0f;
        QueryFallbackWaterPlane(rs, fallbackPresent, fallbackY);
        if (fallbackPresent)
        {
            m_WaterInputScratch.HasFallbackPlane = true;
            m_WaterInputScratch.FallbackSeaLevel = fallbackY;
            m_WaterInputScratch.FallbackBaseColor =
                CBTTerrain::ResolveGIWaterBaseColor(kDefaultOceanDeepColor, kDefaultOceanShallowColor);
        }
    }

    CBTTerrain::BuildGIWaterPlaneBuffer(m_WaterInputScratch, outBuffer);
    outPlaneCount = outBuffer.Header.PlaneCount;
    outContentKey = Hashing::Fnv1a64(&outBuffer, sizeof(outBuffer));
    if (outContentKey == 0u)
        outContentKey = 1u;
}

void GITraceSceneFeature::RebuildWaterPlaneBuffer(Engine::Renderer::RenderServices& rs, bool logOverflowWarning)
{
    BuildWaterPlaneBufferForAnchor(rs, m_TraceAnchorWorldX, m_TraceAnchorWorldZ, logOverflowWarning,
                                   m_WaterBuildScratch, m_LastWaterPlaneCount, m_WaterContentKey);
    m_WaterBufferBuilt = true;
}

void GITraceSceneFeature::DeclareReanchoredWaterPlanes(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame,
                                                       const Mathematics::Vector3Int& anchorSector,
                                                       GITraceSceneFrame& out)
{
    Rendering::BufferDesc desc{};
    desc.size = sizeof(CBTTerrain::GIWaterPlaneBufferGPU);
    desc.usage = static_cast<uint32_t>(Rendering::BufferUsage::Storage | Rendering::BufferUsage::TransferDst);
    desc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;

    const bool thirdDistinctSectorThisFrame =
        m_ReanchoredWaterFrameStamp.IsFor(frame) &&
        (anchorSector.x != m_ReanchoredWaterFrameSector.x || anchorSector.z != m_ReanchoredWaterFrameSector.z);
    if (thirdDistinctSectorThisFrame)
    {
        desc.debugName = "GI.WaterPlanes.ReanchoredTransient";
        const RG::RGBuffer waterRG = frame.CreateBuffer("GI.WaterPlanes.ReanchoredTransient", desc);
        if (!waterRG.IsValid())
            return;
        auto upload = frame.AllocUpload<CBTTerrain::GIWaterPlaneBufferGPU>();
        if (!upload.Valid())
            return;
        const double anchorWorldX = static_cast<double>(anchorSector.x) * Mathematics::kWorldSectorSize;
        const double anchorWorldZ = static_cast<double>(anchorSector.z) * Mathematics::kWorldSectorSize;
        uint32_t planeCount = 0u;
        uint64_t contentKey = 0u;
        CBTTerrain::GIWaterPlaneBufferGPU transientBuf{};
        BuildWaterPlaneBufferForAnchor(rs, anchorWorldX, anchorWorldZ, /*logOverflowWarning=*/false,
                                       transientBuf, planeCount, contentKey);
        *upload.Ptr = transientBuf;
        const WaterUploadPassData passData{waterRG, upload.Buffer, upload.Offset, contentKey};
        frame.AddPass(
            "GI.WaterPlanes.ReanchoredTransientUpload", kWaterUploadPhase,
            [waterRG](RG::RGPassBuilder& p) { DeclareTransientWaterUpload(p, waterRG); },
            [passData](RG::RGContext& ctx) { RecordTransientWaterUploadPass(ctx, passData); });
        out.WaterPlanes = waterRG;
        out.WaterAnchorSector = anchorSector;
        out.WaterPlaneCount = planeCount;
        out.WaterContentKey = contentKey;
        return;
    }

    const bool cacheHit = m_ReanchoredWaterValid &&
                          m_LastReanchoredSector.x == anchorSector.x &&
                          m_LastReanchoredSector.z == anchorSector.z &&
                          m_LastReanchoredPrimaryKey == m_WaterContentKey;
    if (!cacheHit)
    {
        const double anchorWorldX = static_cast<double>(anchorSector.x) * Mathematics::kWorldSectorSize;
        const double anchorWorldZ = static_cast<double>(anchorSector.z) * Mathematics::kWorldSectorSize;
        BuildWaterPlaneBufferForAnchor(rs, anchorWorldX, anchorWorldZ, /*logOverflowWarning=*/false,
                                       m_WaterReanchorScratch, m_LastReanchoredPlaneCount,
                                       m_LastReanchoredContentKey);
        m_ReanchoredWaterValid = true;
        m_LastReanchoredSector = anchorSector;
        m_LastReanchoredPrimaryKey = m_WaterContentKey;
    }

    desc.debugName = "GI.WaterPlanes.Reanchored";
    const RG::RGBuffer waterRG = frame.ImportPersistentBuffer("GI.WaterPlanes.Reanchored", desc);
    if (!waterRG.IsValid())
        return;
    m_ReanchoredWaterFrameStamp.Stamp(frame);
    m_ReanchoredWaterFrameSector = anchorSector;

    if (frame.PersistentBufferContentKey(waterRG) != m_LastReanchoredContentKey)
    {
        auto upload = frame.AllocUpload<CBTTerrain::GIWaterPlaneBufferGPU>();
        if (!upload.Valid())
            return;
        *upload.Ptr = m_WaterReanchorScratch;
        const WaterUploadPassData passData{waterRG, upload.Buffer, upload.Offset, m_LastReanchoredContentKey};
        frame.AddPass(
            "GI.WaterPlanes.ReanchoredUpload", kWaterUploadPhase,
            [waterRG](RG::RGPassBuilder& p)
            {
                p.Write(waterRG, RG::RGBufferWrite::CopyDst);
                p.CommitsContentKey(waterRG);
            },
            [passData](RG::RGContext& ctx) { RecordWaterUploadPass(ctx, passData); });
    }

    out.WaterPlanes = waterRG;
    out.WaterAnchorSector = anchorSector;
    out.WaterPlaneCount = m_LastReanchoredPlaneCount;
    out.WaterContentKey = m_LastReanchoredContentKey;
}

void GITraceSceneFeature::DeclareWaterPlanes(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame)
{
    if (!IsRequestedForFrame(frame))
        return;
    if (IsWaterDeclaredForFrame(frame))
        return;

    m_WaterFrame = WaterFrameState{};
    m_WaterFrame.Stamp.Stamp(frame);
    m_WaterFrame.Declared = true;
    m_WaterFrame.AnchorSector = m_Request.Request.AnchorSector;

    Rendering::IDevice* device = rs.GetDevice();
    if (!device)
        return;
    m_Device = device;

    const bool oceanChanged = SyncOceanWaterSnapshot(rs);
    bool fallbackPresent = false;
    float fallbackY = 0.0f;
    QueryFallbackWaterPlane(rs, fallbackPresent, fallbackY);
    const bool fallbackChanged = fallbackPresent != m_LastFallbackPresent ||
                                 (fallbackPresent && fallbackY != m_LastFallbackSurfaceY);
    const bool anchorChanged =
        m_TraceAnchorWorldX != m_LastWaterAnchorWorldX || m_TraceAnchorWorldZ != m_LastWaterAnchorWorldZ;

    const bool contentChanged = !m_WaterBufferBuilt || oceanChanged || fallbackChanged;
    if (contentChanged || anchorChanged)
    {
        m_LastFallbackPresent = fallbackPresent;
        m_LastFallbackSurfaceY = fallbackY;
        m_LastWaterAnchorWorldX = m_TraceAnchorWorldX;
        m_LastWaterAnchorWorldZ = m_TraceAnchorWorldZ;
        RebuildWaterPlaneBuffer(rs, /*logOverflowWarning=*/contentChanged);
    }

    if (!m_WaterBufferAllocated && m_LastWaterPlaneCount == 0u && !HasTerrainClipmap(frame))
        return;

    Rendering::BufferDesc desc{};
    desc.size = sizeof(CBTTerrain::GIWaterPlaneBufferGPU);
    desc.usage = static_cast<uint32_t>(Rendering::BufferUsage::Storage | Rendering::BufferUsage::TransferDst);
    desc.memoryUsage = Rendering::BufferMemoryUsage::DeviceLocal;
    desc.debugName = "GI.WaterPlanes";

    const RG::RGBuffer waterRG = frame.ImportPersistentBuffer("GI.WaterPlanes", desc);
    if (!waterRG.IsValid())
        return;
    m_WaterBufferAllocated = true;
    m_WaterFrame.Buffer = waterRG;

    if (frame.PersistentBufferContentKey(waterRG) == m_WaterContentKey)
        return;

    auto upload = frame.AllocUpload<CBTTerrain::GIWaterPlaneBufferGPU>();
    if (!upload.Valid())
    {
        m_WaterFrame.Buffer = {};
        return;
    }
    *upload.Ptr = m_WaterBuildScratch;

    const WaterUploadPassData passData{waterRG, upload.Buffer, upload.Offset, m_WaterContentKey};
    frame.AddPass(
        "GI.WaterPlanes.Upload", kWaterUploadPhase,
        [waterRG](RG::RGPassBuilder& p)
        {
            p.Write(waterRG, RG::RGBufferWrite::CopyDst);
            p.CommitsContentKey(waterRG);
        },
        [passData](RG::RGContext& ctx) { RecordWaterUploadPass(ctx, passData); });
}

bool GITraceSceneFeature::ResolveClipmapKernelsAndMaterials(Engine::Renderer::RenderServices& rs,
                                                            Rendering::IDevice& device,
                                                            const ClipmapTerrainInputs& inputs,
                                                            ClipmapMaterialBindings& outBindings,
                                                            BakeVariant& outVariant, bool& outPaged,
                                                            Kernel*& outBakeKernel, Kernel*& outMinMaxKernel)
{
    outBindings = {};
    const auto* terrainFeature = rs.GetFeature<TerrainECS::TerrainRenderFeature>();
    uint32_t terrainParamsCount = 0u;
    uint32_t terrainMaterialCount = 0u;
    if (terrainFeature && rs.Textures().IsBindlessEnabled() && rs.Textures().BindlessTextureSet().IsValid())
    {
        const uint32_t paramsSlot = terrainFeature->GetLastTerrainParamsSlot();
        outBindings.TerrainParamsSSBO = terrainFeature->GetTerrainParamsSSBO(paramsSlot);
        outBindings.TerrainMaterialSSBO = terrainFeature->GetTerrainMaterialTableSSBO(paramsSlot);
        terrainParamsCount = terrainFeature->GetTerrainParamsCount(paramsSlot);
        terrainMaterialCount = terrainFeature->GetTerrainMaterialCount(paramsSlot);
    }
    outBindings.TerrainParamsBytes =
        static_cast<uint64_t>(std::max(1u, terrainParamsCount)) * sizeof(Terrain::TerrainGPUParams);
    outBindings.TerrainMaterialBytes =
        static_cast<uint64_t>(std::max(1u, terrainMaterialCount)) * sizeof(Terrain::TerrainMaterialRecord);
    outBindings.CanUseBindlessMaterials = rs.Textures().IsBindlessEnabled() &&
                                          rs.Textures().BindlessTextureSet().IsValid() &&
                                          outBindings.TerrainParamsSSBO.IsValid() &&
                                          outBindings.TerrainMaterialSSBO.IsValid();
    outBindings.HasMaterialData = outBindings.CanUseBindlessMaterials && inputs.HasTerrainIndex &&
                                  terrainParamsCount > 0u && terrainMaterialCount > 0u;

    outPaged = inputs.Source.IsPaged();
    outVariant = BakeVariant::NoBindless;
    if (outPaged && outBindings.CanUseBindlessMaterials)
        outVariant = BakeVariant::Paged;
    else if (!outPaged && outBindings.CanUseBindlessMaterials)
        outVariant = BakeVariant::Bindless;

    outBakeKernel = EnsureBakeKernel(device, outVariant);
    if (!outBakeKernel && outVariant == BakeVariant::Bindless)
    {
        outVariant = BakeVariant::NoBindless;
        outBakeKernel = EnsureBakeKernel(device, outVariant);
    }
    if (outPaged && (!outBakeKernel || outVariant != BakeVariant::Paged))
    {
        // Never bind a paged cache atlas to a non-paged kernel; fall back to unified heightmap if present.
        if (!inputs.Source.HeightTexture.IsValid())
            return false;
        outPaged = false;
        outVariant = outBindings.CanUseBindlessMaterials ? BakeVariant::Bindless : BakeVariant::NoBindless;
        outBakeKernel = EnsureBakeKernel(device, outVariant);
        if (!outBakeKernel && outVariant != BakeVariant::NoBindless)
        {
            outVariant = BakeVariant::NoBindless;
            outBakeKernel = EnsureBakeKernel(device, outVariant);
        }
    }
    outMinMaxKernel = EnsureMinMaxKernel(device);
    return outBakeKernel != nullptr && outMinMaxKernel != nullptr;
}

void GITraceSceneFeature::ResolveClipmapTerrainParamsRow(Engine::Renderer::RenderServices& rs,
                                                         const ClipmapTerrainInputs& inputs,
                                                         ClipmapMaterialBindings& bindings)
{
    if (!bindings.HasMaterialData || !inputs.HasTerrainIndex)
        return;
    const auto* terrainFeature = rs.GetFeature<TerrainECS::TerrainRenderFeature>();
    if (!terrainFeature || !terrainFeature->FindActiveTerrainRow(inputs.TerrainIndex, bindings.TerrainRow))
    {
        bindings.HasMaterialData = false;
        if (!m_MissingTerrainRowWarned || m_LastMissingTerrainIndex != inputs.TerrainIndex)
        {
            m_MissingTerrainRowWarned = true;
            m_LastMissingTerrainIndex = inputs.TerrainIndex;
            Logger::Log::Warning(
                "GITraceSceneFeature: drawn terrain index {} not found in active terrain params; "
                "using fallback diffuse albedo for clipmap bake.",
                inputs.TerrainIndex);
        }
    }
}

bool GITraceSceneFeature::ImportClipmapTextures(RG::RGFrame& frame, RG::RGTexture& outBaseRG,
                                                RG::RGTexture& outMinMaxRG, bool& outFreshBase, bool& outFreshMinMax)
{
    // Persistent 4.50 MiB base array (RG32_UINT, 9 layers x 256 x 256).
    Rendering::TextureDesc baseDesc{};
    baseDesc.width = CBTTerrain::kGITerrainClipmapRes;
    baseDesc.height = CBTTerrain::kGITerrainClipmapRes;
    baseDesc.depth = 1u;
    baseDesc.mipLevels = 1u;
    baseDesc.arrayLayers = CBTTerrain::kGITerrainClipmapLevels;
    baseDesc.sampleCount = 1u;
    baseDesc.format = static_cast<uint32_t>(Rendering::TextureFormat::R32G32_UINT);
    baseDesc.usage = static_cast<uint32_t>(Rendering::TextureUsage::UnorderedAccess |
                                           Rendering::TextureUsage::ShaderResource |
                                           Rendering::TextureUsage::TransferSrc |
                                           Rendering::TextureUsage::TransferDst);
    baseDesc.flags = Rendering::TextureCreateFlags::ForceArrayView;
    baseDesc.sampledInGeneralLayout = true;
    baseDesc.initialState = Rendering::ResourceState::UnorderedAccess;
    baseDesc.debugName = "GI.TerrainClipmap.Base";

    outFreshBase = false;
    outBaseRG = frame.ImportPersistentTexture("GI.TerrainClipmap.Base", baseDesc, &outFreshBase);
    if (!outBaseRG.IsValid())
        return false;

    // Persistent 1.50 MiB min/max pyramid (RG32_FLOAT, 9 layers x 128 x 128, 8 mips).
    Rendering::TextureDesc minMaxDesc{};
    minMaxDesc.width = CBTTerrain::kGITerrainClipmapMinMaxRes;
    minMaxDesc.height = CBTTerrain::kGITerrainClipmapMinMaxRes;
    minMaxDesc.depth = 1u;
    minMaxDesc.mipLevels = CBTTerrain::kGITerrainClipmapMinMaxMips;
    minMaxDesc.arrayLayers = CBTTerrain::kGITerrainClipmapLevels;
    minMaxDesc.sampleCount = 1u;
    minMaxDesc.format = static_cast<uint32_t>(Rendering::TextureFormat::R32G32_FLOAT);
    minMaxDesc.usage = static_cast<uint32_t>(Rendering::TextureUsage::UnorderedAccess |
                                             Rendering::TextureUsage::ShaderResource |
                                             Rendering::TextureUsage::TransferSrc |
                                             Rendering::TextureUsage::TransferDst);
    minMaxDesc.flags = Rendering::TextureCreateFlags::ForceArrayView;
    minMaxDesc.sampledInGeneralLayout = true;
    minMaxDesc.initialState = Rendering::ResourceState::UnorderedAccess;
    minMaxDesc.debugName = "GI.TerrainClipmap.MinMax";

    outFreshMinMax = false;
    outMinMaxRG = frame.ImportPersistentTexture("GI.TerrainClipmap.MinMax", minMaxDesc, &outFreshMinMax);
    if (!outMinMaxRG.IsValid())
        return false;

    const Rendering::TextureHandle physBase = frame.PhysicalTexture(outBaseRG);
    const Rendering::TextureHandle physMinMax = frame.PhysicalTexture(outMinMaxRG);
    if (!physBase.IsValid() || !physMinMax.IsValid())
        return false;

    if (physBase != m_BaseTexture)
    {
        m_BaseTexture = physBase;
        m_BaseAllocatedBytes = CBTTerrain::GITerrainClipmapBaseBytes();
        outFreshBase = true;
    }
    if (physMinMax != m_MinMaxTexture)
    {
        m_MinMaxTexture = physMinMax;
        m_MinMaxAllocatedBytes = CBTTerrain::GITerrainClipmapMinMaxBytes();
        outFreshMinMax = true;
    }
    return true;
}

CBTTerrain::GITerrainClipmapDirtyUV GITraceSceneFeature::CollectPagedDirtyUV(Engine::Renderer::RenderServices& rs,
                                                                             const ClipmapTerrainInputs& inputs,
                                                                             bool paged,
                                                                             uint64_t& outCurrentPageChangeSerial) const
{
    CBTTerrain::GITerrainClipmapDirtyUV dirtyUV = inputs.DirtyUV;
    outCurrentPageChangeSerial = m_LastPageChangeSerial;
    if (!paged || !inputs.HasTerrainIndex)
        return dirtyUV;

    const auto* pageFeature = rs.GetFeature<TerrainECS::TerrainPageFeature>();
    if (!pageFeature)
        return dirtyUV;

    const uint64_t wholeSerial =
        pageFeature->ChangeSerialOver(inputs.TerrainIndex, Mathematics::Rect(0.0f, 0.0f, 1.0f, 1.0f));
    if (wholeSerial <= m_LastPageChangeSerial)
        return dirtyUV;

    outCurrentPageChangeSerial = wholeSerial;
    const float step = 1.0f / static_cast<float>(kPageDirtyGridSide);
    for (uint32_t gz = 0u; gz < kPageDirtyGridSide; ++gz)
    {
        for (uint32_t gx = 0u; gx < kPageDirtyGridSide; ++gx)
        {
            const float u0 = static_cast<float>(gx) * step;
            const float v0 = static_cast<float>(gz) * step;
            if (pageFeature->ChangeSerialOver(inputs.TerrainIndex, Mathematics::Rect(u0, v0, step, step)) <=
                m_LastPageChangeSerial)
                continue;
            if (!dirtyUV.HasArea())
            {
                dirtyUV = {u0, v0, u0 + step, v0 + step};
            }
            else
            {
                dirtyUV.MinU = std::min(dirtyUV.MinU, u0);
                dirtyUV.MinV = std::min(dirtyUV.MinV, v0);
                dirtyUV.MaxU = std::max(dirtyUV.MaxU, u0 + step);
                dirtyUV.MaxV = std::max(dirtyUV.MaxV, v0 + step);
            }
        }
    }
    return dirtyUV;
}

void GITraceSceneFeature::RecordClipmapBakePass(RG::RGContext& ctx, const ClipmapBakePassData& data)
{
    Rendering::IDevice* dev = ctx.GetDevice();
    auto* cl = ctx.Cmd;
    const Rendering::TextureHandle heightTex = ctx.GetTexture(data.HeightRG);
    const Rendering::TextureHandle atlasTex = ctx.GetTexture(data.AtlasHeightRG);
    const Rendering::TextureHandle baseTex = ctx.GetTexture(data.BaseRG);
    if (!dev || !cl || !heightTex.IsValid() || !atlasTex.IsValid() || !baseTex.IsValid())
        return;
    const Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(data.BakeKernel->PipelineId);
    if (!pipe.IsValid())
        return;

    Rendering::DescriptorSetHandle set2{};
    if (data.BakeKernel->HasSet2TerrainParams)
    {
        if (!data.TerrainParamsSSBO.IsValid())
            return;
        Rendering::DescriptorSetDesc ds2Desc{};
        ds2Desc.layout = data.BakeKernel->Set2Layout;
        ds2Desc.transient = true;
        ds2Desc.debugName = "GI.TerrainClipmap.Bake.Set2";
        set2 = dev->CreateDescriptorSet(ds2Desc);
        Rendering::NamedDescriptorWriter wd2(dev, set2, *data.BakeKernel->Meta, 2);
        if (!wd2.TryAddStorageBuffer("TerrainParamsBuffer", data.TerrainParamsSSBO, 0u, data.TerrainParamsBytes))
        {
            Logger::Log::Error(
                "GITraceSceneFeature: missing set 2 binding 'TerrainParamsBuffer' in clipmap bake shader.");
            return;
        }
        wd2.Flush();
    }

    cl->SetMarker("GI.TerrainClipmap.Bake");
    cl->SetPipeline(pipe);
    if (data.BakeKernel->HasSet1Bindless)
    {
        if (!data.BindlessSet.IsValid())
        {
            Logger::Log::Error(
                "GITraceSceneFeature: missing bindless descriptor set 1 for clipmap bake pass.");
            return;
        }
        cl->BindDescriptorSet(1, data.BindlessSet, pipe);
    }
    if (set2.IsValid())
        cl->BindDescriptorSet(2, set2, pipe);

    for (const ClipmapRectDispatch& d : data.Dispatches)
    {
        Rendering::DescriptorSetDesc ds0Desc{};
        ds0Desc.layout = data.BakeKernel->Set0Layout;
        ds0Desc.transient = true;
        ds0Desc.debugName = "GI.TerrainClipmap.Bake.Set0";
        const Rendering::DescriptorSetHandle ds0 = dev->CreateDescriptorSet(ds0Desc);
        Rendering::NamedDescriptorWriter wd(dev, ds0, *data.BakeKernel->Meta, 0);
        bool bindingsOk =
            wd.TryAddUniformBuffer("GITerrainClipmapBakeParams", d.Ubo, d.UboOffset, sizeof(ClipmapBakeParamsUBO)) &&
            wd.TryAddCombinedImageSampler("uHeight", heightTex, m_HeightSampler) &&
            wd.TryAddCombinedImageSampler("uAtlasHeight", atlasTex, m_HeightSampler) &&
            wd.TryAddStorageBuffer("uAtlasRows", data.AtlasRowsBuf, data.AtlasRowsOffset, data.AtlasRowsBytes);
        if (data.BakeKernel->HasSet1Bindless)
        {
            bindingsOk = bindingsOk && data.TerrainMaterialSSBO.IsValid() &&
                         wd.TryAddStorageBuffer("TerrainMaterialTableBuffer", data.TerrainMaterialSSBO, 0u,
                                                data.TerrainMaterialBytes);
        }
        if (data.BakeKernel->IsPaged)
        {
            bindingsOk = bindingsOk && data.PageBuf.IsValid() && data.PageBytes > 0u &&
                         wd.TryAddStorageBuffer("GITerrainClipmapPageSlot", data.PageBuf, data.PageOff, data.PageBytes);
        }
        bindingsOk = bindingsOk && wd.TryAddStorageImage("uClipmapBase", baseTex);
        if (!bindingsOk)
        {
            Logger::Log::Error(
                "GITraceSceneFeature: failed to bind required set 0 descriptors for clipmap bake pass.");
            return;
        }
        wd.Flush();

        cl->BindDescriptorSet(0, ds0, pipe);
        cl->Dispatch(d.GroupsX, d.GroupsY, 1u);
    }
    m_RecordedBakeSerial.store(data.Serial, std::memory_order_release);
}

void GITraceSceneFeature::RecordClipmapMinMaxPass(RG::RGContext& ctx, const ClipmapMinMaxPassData& data)
{
    Rendering::IDevice* dev = ctx.GetDevice();
    auto* cl = ctx.Cmd;
    const Rendering::TextureHandle baseTex = ctx.GetTexture(data.BaseRG);
    if (!dev || !cl || !baseTex.IsValid())
        return;
    const Rendering::PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(data.MinMaxKernel->PipelineId);
    if (!pipe.IsValid())
        return;

    Rendering::DescriptorSetDesc dsDesc{};
    dsDesc.layout = data.MinMaxKernel->Set0Layout;
    dsDesc.transient = true;
    dsDesc.debugName = "GI.TerrainClipmap.MinMax.Set0";
    const Rendering::DescriptorSetHandle ds = dev->CreateDescriptorSet(dsDesc);
    Rendering::NamedDescriptorWriter wd(dev, ds, *data.MinMaxKernel->Meta, 0);
    if (!wd.TryAddUniformBuffer("GITerrainClipmapMinMaxParams", data.Ubo, data.UboOffset,
                                sizeof(ClipmapMinMaxParamsUBO)))
    {
        Logger::Log::Error(
            "GITraceSceneFeature: missing set 0 binding 'GITerrainClipmapMinMaxParams' in minmax shader.");
        return;
    }
    const Rendering::TextureViewHandle srcView =
        ctx.GetOrCreatePooledMipView(data.MinMaxRG, data.Mip == 0u ? 1u : data.Mip - 1u);
    const Rendering::TextureViewHandle dstView = ctx.GetOrCreatePooledMipView(data.MinMaxRG, data.Mip);
    if (!srcView.IsValid() || !dstView.IsValid() || !wd.TryAddStorageImage("uBaseClipmap", baseTex) ||
        !wd.TryAddStorageImage("uSrcMinMax", srcView) || !wd.TryAddStorageImage("uDstMinMax", dstView))
        return;
    wd.Flush();

    cl->SetPipeline(pipe);
    cl->BindDescriptorSet(0, ds, pipe);
    const uint32_t dstDim = std::max(CBTTerrain::kGITerrainClipmapMinMaxRes >> data.Mip, 1u);
    const uint32_t groups = (dstDim + kWorkgroupSide - 1u) / kWorkgroupSide;
    cl->Dispatch(groups, groups, CBTTerrain::kGITerrainClipmapLevels);
}

void GITraceSceneFeature::PopulateClipmapTerrainInputs(
    const TerrainECS::TerrainRenderFeature& terrainFeature, const RG::RGFrame& frame,
    const TerrainECS::TerrainInstanceInfo& drawn, const CBTTerrain::PlanarTerrainBounds& bounds,
    const TerrainShadowSource& source, const CBTTerrain::GITerrainClipmapDirtyUV& dirtyUV,
    ClipmapTerrainInputs& outInputs)
{
    outInputs.Bounds = bounds;
    outInputs.Source = source;
    outInputs.DirtyUV = dirtyUV;
    outInputs.HeightUploadPass = terrainFeature.GetHeightmapUploadPassRG(frame.FrameIndex(), &frame);
    outInputs.TerrainIndex = drawn.Handle.Index;
    outInputs.HasTerrainIndex = true;
    outInputs.AtlasBacked = drawn.AtlasBacked;
    outInputs.AtlasHeightTexture = drawn.AtlasHeightTexture;
    outInputs.AtlasCoarseTexture = drawn.AtlasCoarseTexture;
    outInputs.AtlasDim = drawn.AtlasDim;
    outInputs.AtlasSlotStride = drawn.AtlasSlotStride;
    outInputs.AtlasSlotsPerRow = drawn.AtlasSlotsPerRow;
    outInputs.AtlasTileRes = drawn.AtlasTileRes;
    outInputs.AtlasTilesPerAxisX = drawn.AtlasTilesPerAxisX;
    outInputs.AtlasTilesPerAxisZ = drawn.AtlasTilesPerAxisZ;
    outInputs.AtlasCoarseDim = drawn.AtlasCoarseDim;
    outInputs.AtlasSplatBindless = drawn.AtlasSplatBindlessIndex;
    outInputs.AtlasSplatCoarseBindless = drawn.AtlasSplatCoarseBindlessIndex;
    outInputs.AtlasColorBindless = drawn.AtlasColorBindlessIndex;
    outInputs.AtlasColorCoarseBindless = drawn.AtlasColorCoarseBindlessIndex;
    outInputs.AtlasTableVersion = drawn.AtlasTableVersion;
    outInputs.AtlasRowBytes.assign(drawn.AtlasRowBytes.begin(), drawn.AtlasRowBytes.end());
    outInputs.IsSpherical = false;
    outInputs.TangentFrame = {};
    outInputs.PlanetRadius = 0.0f;
    outInputs.ReliefAmplitude = 0.0f;
    outInputs.ReliefFrequency = 0.0f;
    outInputs.ReliefOctaves = 1u;
}

bool GITraceSceneFeature::PrepareClipmapUploads(Rendering::IDevice& device, RG::RGFrame& frame,
                                                const ClipmapTerrainInputs& inputs,
                                                const ClipmapMaterialBindings& matBindings,
                                                const CBTTerrain::GITerrainClipmapUpdatePlan& plan,
                                                Rendering::TextureHandle primaryHeight, bool paged, bool atlas,
                                                ClipmapPreparedUploads& outUploads) const
{
    const bool spherical = inputs.IsSpherical;
    uint32_t heightW = 1u;
    uint32_t heightH = 1u;
    if (!spherical)
        device.GetTextureSize(primaryHeight, heightW, heightH);
    const float baseLatticeMeters =
        (!spherical && heightW > 1u) ? (inputs.Bounds.SizeX / static_cast<float>(heightW - 1u)) : 1.0f;
    const float relCornerX = spherical ? 0.0f : static_cast<float>(inputs.Bounds.TerrainX - m_TraceAnchorWorldX);
    const float relCornerZ = spherical ? 0.0f : static_cast<float>(inputs.Bounds.TerrainZ - m_TraceAnchorWorldZ);

    outUploads.Dispatches.clear();
    outUploads.Dispatches.reserve(plan.Rects.size());
    for (const CBTTerrain::GITerrainClipmapBakeRect& rect : plan.Rects)
    {
        auto ub = frame.AllocUpload<ClipmapBakeParamsUBO>();
        if (!ub.Valid())
            return false;
        ClipmapBakeParamsUBO ubo{};
        ubo.Rect = {rect.StorageOriginX, rect.StorageOriginZ, rect.Width, rect.Height};
        ubo.Mode = {rect.Level, spherical ? 3u : (paged ? 2u : (atlas ? 1u : 0u)),
                    matBindings.HasMaterialData ? 1u : 0u, matBindings.TerrainRow};
        ubo.LocalOriginTexel = Mathematics::Vector4(rect.TerrainLocalOriginX, rect.TerrainLocalOriginZ, rect.TexelSize,
                                                    spherical ? 0.0f : static_cast<float>(inputs.Bounds.BaseY));
        ubo.TerrainBounds = Mathematics::Vector4(inputs.Bounds.SizeX, inputs.Bounds.SizeZ, inputs.Bounds.CasterSizeX,
                                                 inputs.Bounds.CasterSizeZ);
        ubo.HeightAndFallback = Mathematics::Vector4(inputs.Bounds.HeightScale,
                                                     static_cast<float>(inputs.AtlasCoarseDim), baseLatticeMeters,
                                                     relCornerX);
        ubo.FallbackColor = Mathematics::Vector4(kDefaultTerrainFallbackColor.r, kDefaultTerrainFallbackColor.g,
                                                 kDefaultTerrainFallbackColor.b, relCornerZ);
        ubo.AtlasParams0 = {inputs.AtlasDim, inputs.AtlasSlotStride, inputs.AtlasSlotsPerRow, inputs.AtlasTileRes};
        ubo.AtlasParams1 = {inputs.AtlasTilesPerAxisX, inputs.AtlasTilesPerAxisZ, inputs.AtlasSplatBindless,
                            inputs.AtlasSplatCoarseBindless};
        ubo.AtlasColorBindless = {inputs.AtlasColorBindless, inputs.AtlasColorCoarseBindless, 0u, 0u};
        if (spherical)
        {
            ubo.PlanetRelief = Mathematics::Vector4(inputs.PlanetRadius, inputs.ReliefAmplitude, inputs.ReliefFrequency,
                                                    static_cast<float>(std::max(inputs.ReliefOctaves, 1u)));
            ubo.TangentRight = Mathematics::Vector4(static_cast<float>(inputs.TangentFrame.Right.X),
                                                    static_cast<float>(inputs.TangentFrame.Right.Y),
                                                    static_cast<float>(inputs.TangentFrame.Right.Z), 0.0f);
            ubo.TangentUp = Mathematics::Vector4(static_cast<float>(inputs.TangentFrame.Up.X),
                                                 static_cast<float>(inputs.TangentFrame.Up.Y),
                                                 static_cast<float>(inputs.TangentFrame.Up.Z), 0.0f);
            ubo.TangentForward = Mathematics::Vector4(static_cast<float>(inputs.TangentFrame.Forward.X),
                                                      static_cast<float>(inputs.TangentFrame.Forward.Y),
                                                      static_cast<float>(inputs.TangentFrame.Forward.Z), 0.0f);
        }
        else
        {
            ubo.PlanetRelief = Mathematics::Vector4(0.0f, 0.0f, 0.0f, 1.0f);
            ubo.TangentRight = Mathematics::Vector4(1.0f, 0.0f, 0.0f, 0.0f);
            ubo.TangentUp = Mathematics::Vector4(0.0f, 1.0f, 0.0f, 0.0f);
            ubo.TangentForward = Mathematics::Vector4(0.0f, 0.0f, 1.0f, 0.0f);
        }
        *ub.Ptr = ubo;

        outUploads.Dispatches.push_back(ClipmapRectDispatch{ub.Buffer, ub.Offset,
                                                            (rect.Width + kWorkgroupSide - 1u) / kWorkgroupSide,
                                                            (rect.Height + kWorkgroupSide - 1u) / kWorkgroupSide});
    }

    for (uint32_t mip = 0u; mip < CBTTerrain::kGITerrainClipmapMinMaxMips; ++mip)
    {
        outUploads.MinMaxUploads[mip] = frame.AllocUpload<ClipmapMinMaxParamsUBO>();
        if (!outUploads.MinMaxUploads[mip].Valid())
            return false;
        const uint32_t dstDim = std::max(CBTTerrain::kGITerrainClipmapMinMaxRes >> mip, 1u);
        *outUploads.MinMaxUploads[mip].Ptr = ClipmapMinMaxParamsUBO{{mip, plan.DirtyLevelMask, dstDim, 0u}};
    }

    if (atlas && !inputs.AtlasRowBytes.empty())
    {
        outUploads.AtlasRowsBytes = static_cast<uint64_t>(inputs.AtlasRowBytes.size());
        outUploads.AtlasRowsAlloc = frame.AllocUpload(outUploads.AtlasRowsBytes, 16u);
        if (!outUploads.AtlasRowsAlloc.Valid())
            return false;
        std::memcpy(outUploads.AtlasRowsAlloc.Ptr, inputs.AtlasRowBytes.data(),
                    static_cast<size_t>(outUploads.AtlasRowsBytes));
    }
    else
    {
        outUploads.AtlasRowsBytes = sizeof(uint32_t) * 4u;
        outUploads.AtlasRowsAlloc = frame.AllocUpload(outUploads.AtlasRowsBytes, 16u);
        if (!outUploads.AtlasRowsAlloc.Valid())
            return false;
        const std::array<uint32_t, 4> sentinel = {0xFFFFFFFFu, 0u, 0u, 0u};
        std::memcpy(outUploads.AtlasRowsAlloc.Ptr, sentinel.data(), sizeof(sentinel));
    }
    return true;
}

uint64_t GITraceSceneFeature::DeclareClipmapPasses(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame,
                                                   const ClipmapTerrainInputs& inputs,
                                                   const ClipmapMaterialBindings& matBindings, const Kernel& bakeKernel,
                                                   const Kernel& minMaxKernel, Rendering::TextureHandle primaryHeight,
                                                   bool atlas, RG::RGTexture baseRG, RG::RGTexture minMaxRG,
                                                   ClipmapPreparedUploads&& uploads)
{
    const RG::RGTexture heightRG = frame.ImportExternalTexture(
        "GI.Clipmap.HeightSource", primaryHeight, Rendering::ResourceState::ShaderResource);
    const Rendering::TextureHandle atlasHeightPhys =
        (atlas && inputs.AtlasHeightTexture.IsValid()) ? inputs.AtlasHeightTexture : primaryHeight;
    const bool hasDistinctAtlasHeight = atlasHeightPhys != primaryHeight;
    const RG::RGTexture atlasHeightRG =
        hasDistinctAtlasHeight
            ? frame.ImportExternalTexture("GI.Clipmap.AtlasHeight", atlasHeightPhys,
                                          Rendering::ResourceState::ShaderResource)
            : heightRG;
    const uint64_t serial = ++m_NextBakeSerial;

    ClipmapBakePassData bakeData{};
    bakeData.BakeKernel = &bakeKernel;
    bakeData.HeightRG = heightRG;
    bakeData.AtlasHeightRG = atlasHeightRG;
    bakeData.BaseRG = baseRG;
    bakeData.AtlasRowsBuf = uploads.AtlasRowsAlloc.Buffer;
    bakeData.AtlasRowsOffset = uploads.AtlasRowsAlloc.Offset;
    bakeData.AtlasRowsBytes = uploads.AtlasRowsBytes;
    bakeData.TerrainMaterialSSBO = matBindings.TerrainMaterialSSBO;
    bakeData.TerrainMaterialBytes = matBindings.TerrainMaterialBytes;
    bakeData.TerrainParamsSSBO = matBindings.TerrainParamsSSBO;
    bakeData.TerrainParamsBytes = matBindings.TerrainParamsBytes;
    bakeData.BindlessSet =
        bakeKernel.HasSet1Bindless ? rs.Textures().BindlessTextureSet() : Rendering::DescriptorSetHandle{};
    bakeData.PageBuf = inputs.Source.PageSlotBuffer;
    bakeData.PageOff = inputs.Source.PageSlotOffset;
    bakeData.PageBytes = inputs.Source.PageSlotBytes;
    bakeData.Dispatches = std::move(uploads.Dispatches);
    bakeData.Serial = serial;

    const RG::RGPass bakePass = frame.AddPass(
        "GI.TerrainClipmap.Bake", kClipmapBakePhase,
        [heightRG, hasDistinctAtlasHeight, atlasHeightRG, baseRG](RG::RGPassBuilder& p)
        {
            p.Read(heightRG, RG::RGTextureRead::SampledCompute);
            if (hasDistinctAtlasHeight)
                p.Read(atlasHeightRG, RG::RGTextureRead::SampledCompute);
            p.Write(baseRG, RG::RGTextureWrite::Storage);
        },
        [this, data = std::move(bakeData)](RG::RGContext& ctx) { RecordClipmapBakePass(ctx, data); });

    if (inputs.HeightUploadPass != RG::kInvalidId && bakePass.IsValid())
        frame.AddOrderingEdge(RG::RGPass{inputs.HeightUploadPass}, bakePass);

    for (uint32_t mip = 0u; mip < CBTTerrain::kGITerrainClipmapMinMaxMips; ++mip)
    {
        const ClipmapMinMaxPassData minMaxData{&minMaxKernel, baseRG, minMaxRG, uploads.MinMaxUploads[mip].Buffer,
                                               uploads.MinMaxUploads[mip].Offset, mip};
        frame.AddPass(
            kMinMaxPassNames[mip], kClipmapMinMaxPhase,
            [mip, baseRG, minMaxRG](RG::RGPassBuilder& p)
            {
                if (mip == 0u)
                {
                    p.Read(baseRG, RG::RGTextureRead::Storage);
                    // Mip 1 is bound as uSrcMinMax (unread) so mip 1 transitions to GENERAL before dispatch.
                    p.Read(minMaxRG, RG::RGTextureRead::Storage, RG::RGRange{.BaseMip = 1u, .MipCount = 1u});
                }
                else
                {
                    p.Read(minMaxRG, RG::RGTextureRead::Storage, RG::RGRange{.BaseMip = mip - 1u, .MipCount = 1u});
                }
                p.Write(minMaxRG, RG::RGTextureWrite::Storage, RG::RGRange{.BaseMip = mip, .MipCount = 1u});
            },
            [minMaxData](RG::RGContext& ctx) { RecordClipmapMinMaxPass(ctx, minMaxData); });
    }
    return serial;
}

void GITraceSceneFeature::DeclareTerrainClipmap(Engine::Renderer::RenderServices& rs, RG::RGFrame& frame,
                                                const ClipmapTerrainInputs& inputs)
{
    if (!IsRequestedForFrame(frame))
        return;
    if (m_ClipmapFrame.Stamp.IsFor(frame))
        return;

    m_ClipmapFrame = ClipmapFrameState{};
    m_ClipmapFrame.Stamp.Stamp(frame);

    Rendering::IDevice* device = rs.GetDevice();
    const bool spherical = inputs.IsSpherical;
    if (!device || (!spherical && !inputs.Bounds.IsValid()) || (spherical && !inputs.TangentFrame.IsValid()))
        return;
    m_Device = device;

    if (!EnsureCommonResources(*device))
        return;

    ClipmapMaterialBindings matBindings{};
    BakeVariant variant = BakeVariant::NoBindless;
    bool paged = false;
    Kernel* bakeKernel = nullptr;
    Kernel* minMaxKernel = nullptr;
    if (!ResolveClipmapKernelsAndMaterials(rs, *device, inputs, matBindings, variant, paged, bakeKernel, minMaxKernel))
        return;

    const bool atlas = !spherical && !paged && inputs.AtlasBacked && inputs.AtlasCoarseTexture.IsValid() &&
                       !inputs.AtlasRowBytes.empty();
    const Rendering::TextureHandle primaryHeight =
        spherical ? rs.Textures().ResolveDefaultTexture("uHeight")
                  : (paged ? inputs.Source.PageCache
                           : (atlas ? inputs.AtlasCoarseTexture : inputs.Source.HeightTexture));
    if (!primaryHeight.IsValid())
        return;

    RG::RGTexture baseRG{};
    RG::RGTexture minMaxRG{};
    bool freshBase = false;
    bool freshMinMax = false;
    if (!ImportClipmapTextures(frame, baseRG, minMaxRG, freshBase, freshMinMax))
        return;

    SettlePendingBake();

    uint64_t currentPageChangeSerial = m_LastPageChangeSerial;
    const CBTTerrain::GITerrainClipmapDirtyUV combinedDirtyUV =
        spherical ? CBTTerrain::GITerrainClipmapDirtyUV{}
                  : CollectPagedDirtyUV(rs, inputs, paged, currentPageChangeSerial);

    const ClipmapBakeKey key{inputs.Bounds.TerrainX,
                             inputs.Bounds.TerrainZ,
                             inputs.Bounds.BaseY,
                             inputs.Bounds.SizeX,
                             inputs.Bounds.SizeZ,
                             inputs.Bounds.CasterSizeX,
                             inputs.Bounds.CasterSizeZ,
                             inputs.Bounds.HeightScale,
                             primaryHeight.id,
                             atlas ? inputs.AtlasHeightTexture.id : 0u,
                             m_BaseTexture.id,
                             m_MinMaxTexture.id,
                             atlas ? inputs.AtlasTableVersion : 0u,
                             variant,
                             spherical,
                             spherical ? inputs.TangentFrame.PlanetCenterWS.X : 0.0,
                             spherical ? inputs.TangentFrame.PlanetCenterWS.Y : 0.0,
                             spherical ? inputs.TangentFrame.PlanetCenterWS.Z : 0.0,
                             spherical ? inputs.TangentFrame.TangentPointWS.X : 0.0,
                             spherical ? inputs.TangentFrame.TangentPointWS.Y : 0.0,
                             spherical ? inputs.TangentFrame.TangentPointWS.Z : 0.0,
                             spherical ? inputs.PlanetRadius : 0.0f,
                             spherical ? inputs.ReliefAmplitude : 0.0f,
                             spherical ? inputs.ReliefFrequency : 0.0f,
                             spherical ? inputs.ReliefOctaves : 0u};

    const bool forceFull = freshBase || freshMinMax || !m_BakedKey || !(*m_BakedKey == key);
    if (forceFull)
        m_LevelStates.fill({});

    const Mathematics::WorldPosition& centerWS = m_Request.Request.ClipmapCenterWS;
    const CBTTerrain::GITerrainClipmapUpdatePlan plan =
        spherical
            ? CBTTerrain::PlanGITerrainClipmapSphericalUpdate(m_LevelStates, inputs.TangentFrame, centerWS, forceFull,
                                                              CBTTerrain::kGITerrainClipmapBaseTexelSize)
            : CBTTerrain::PlanGITerrainClipmapUpdate(m_LevelStates, centerWS.X, centerWS.Z, inputs.Bounds,
                                                     combinedDirtyUV, forceFull,
                                                     CBTTerrain::kGITerrainClipmapBaseTexelSize);

    m_ClipmapIsSpherical = spherical;
    if (spherical)
    {
        m_ClipmapGPUParams = CBTTerrain::BuildGITerrainClipmapSphericalGPUParams(
            m_LevelStates, inputs.TangentFrame,
            Mathematics::WorldPosition{m_TraceAnchorWorldX, m_TraceAnchorWorldY, m_TraceAnchorWorldZ},
            CBTTerrain::kGITerrainClipmapBaseTexelSize);
    }
    else
    {
        m_ClipmapGPUParams = CBTTerrain::BuildGITerrainClipmapGPUParams(
            m_LevelStates, m_TraceAnchorWorldX, m_TraceAnchorWorldZ, CBTTerrain::kGITerrainClipmapBaseTexelSize);
    }

    if (plan.HasWork())
    {
        ResolveClipmapTerrainParamsRow(rs, inputs, matBindings);
        ClipmapPreparedUploads uploads{};
        if (!PrepareClipmapUploads(*device, frame, inputs, matBindings, plan, primaryHeight, paged, atlas, uploads))
        {
            m_BakedKey.reset();
            return;
        }
        const uint64_t serial = DeclareClipmapPasses(rs, frame, inputs, matBindings, *bakeKernel, *minMaxKernel,
                                                     primaryHeight, atlas, baseRG, minMaxRG, std::move(uploads));
        if (freshBase)
            frame.MarkPersistentTextureInitialized(baseRG);
        if (freshMinMax)
            frame.MarkPersistentTextureInitialized(minMaxRG);

        m_PendingBake = PendingClipmapBake{serial, forceFull ? std::optional<ClipmapBakeKey>(key) : std::nullopt,
                                           currentPageChangeSerial};
        m_ClipmapFrame.BakeRectCount = static_cast<uint32_t>(plan.Rects.size());
        m_ClipmapFrame.DirtyLevelMask = plan.DirtyLevelMask;
    }
    else
    {
        m_LastPageChangeSerial = std::max(m_LastPageChangeSerial, currentPageChangeSerial);
    }

    m_ClipmapFrame.Base = baseRG;
    m_ClipmapFrame.MinMax = minMaxRG;
    m_ClipmapFrame.Present = true;
}

void GITraceSceneFeature::OnDeviceRebuilt(Rendering::IDevice* device)
{
    // Dead device resources were already destroyed by teardown; forget handles so the next requested frame recreates them.
    m_Device = device;
    m_BakeBindlessKernel = {};
    m_BakePagedKernel = {};
    m_BakeNoBindlessKernel = {};
    m_MinMaxKernel = {};
    m_HeightSampler = {};
    m_ClipmapPointSampler = {};
    m_BaseTexture = {};
    m_MinMaxTexture = {};
    m_BaseAllocatedBytes = 0u;
    m_MinMaxAllocatedBytes = 0u;
    m_LevelStates.fill({});
    m_ClipmapGPUParams = {};
    m_SphericalFrame = {};
    m_ClipmapIsSpherical = false;
    m_BakedKey.reset();
    m_PendingBake.reset();
    m_LastPageChangeSerial = 0u;
    m_Request = {};
    m_ClipmapFrame = {};
    m_MissingTerrainRowWarned = false;
    m_LastMissingTerrainIndex = 0u;
    m_EditedPlanetRefusalWarned = false;
    m_LastEditedPlanetEntityBits = 0u;
    m_WaterBufferAllocated = false;
    m_WaterBufferBuilt = false;
    m_LastWaterPlaneCount = 0u;
    m_WaterContentKey = 0u;
    m_LastFallbackPresent = false;
    m_LastFallbackSurfaceY = 0.0f;
    m_LastWaterAnchorWorldX = 0.0;
    m_LastWaterAnchorWorldZ = 0.0;
    m_TraceAnchorWorldX = 0.0;
    m_TraceAnchorWorldY = 0.0;
    m_TraceAnchorWorldZ = 0.0;
    m_ReanchoredWaterValid = false;
    m_LastReanchoredSector = {};
    m_LastReanchoredPrimaryKey = 0u;
    m_LastReanchoredPlaneCount = 0u;
    m_LastReanchoredContentKey = 0u;
    m_ReanchoredWaterFrameStamp = {};
    m_ReanchoredWaterFrameSector = {};
    m_WaterFrame = {};
    if (m_WaterSnapshotCache)
        *m_WaterSnapshotCache = {};
}

void GITraceSceneFeature::OnFrameStreamRetiredRG(RG::RGFrame& frame)
{
    if (m_Request.Stamp.Frame == &frame)
        m_Request = {};
    if (m_ClipmapFrame.Stamp.Frame == &frame)
        m_ClipmapFrame = {};
    if (m_WaterFrame.Stamp.Frame == &frame)
        m_WaterFrame = {};
    if (m_ReanchoredWaterFrameStamp.Frame == &frame)
    {
        m_ReanchoredWaterFrameStamp = {};
        m_ReanchoredWaterFrameSector = {};
    }
}

void GITraceSceneFeature::DestroyOwnedDeviceObjects()
{
    if (!m_Device)
        return;
    if (m_HeightSampler.IsValid())
    {
        m_Device->DestroySampler(m_HeightSampler);
        m_HeightSampler = {};
    }
    if (m_ClipmapPointSampler.IsValid())
    {
        m_Device->DestroySampler(m_ClipmapPointSampler);
        m_ClipmapPointSampler = {};
    }
}

void GITraceSceneFeature::SettlePendingBake()
{
    if (!m_PendingBake)
        return;
    if (m_RecordedBakeSerial.load(std::memory_order_acquire) != m_PendingBake->Serial)
    {
        m_BakedKey.reset();
    }
    else
    {
        if (m_PendingBake->FullKey)
            m_BakedKey = m_PendingBake->FullKey;
        m_LastPageChangeSerial = std::max(m_LastPageChangeSerial, m_PendingBake->PageChangeSerial);
    }
    m_PendingBake.reset();
}

bool GITraceSceneFeature::EnsureCommonResources(Rendering::IDevice& device)
{
    if (!m_HeightSampler.IsValid())
        m_HeightSampler = device.CreateSampler(Rendering::SamplerDesc::MaterialLinearClamp("GI.Clipmap.Height"));
    if (!m_ClipmapPointSampler.IsValid())
        m_ClipmapPointSampler = device.CreateSampler(Rendering::SamplerDesc::PointClamp("GI.Clipmap.Point"));
    return m_HeightSampler.IsValid() && m_ClipmapPointSampler.IsValid();
}

void GITraceSceneFeature::PatchBakeKernelLayout(Kernel& kernel, uint32_t maxBindless, uint32_t setIndex,
                                                Rendering::DescriptorSetLayoutDesc& layout)
{
    if (setIndex == 0u)
    {
        kernel.Set0Layout = layout;
    }
    else if (setIndex == 1u)
    {
        layout = Engine::Renderer::TextureService::GetBindlessTextureSetLayout(maxBindless);
        kernel.HasSet1Bindless = true;
    }
    else if (setIndex == 2u)
    {
        kernel.Set2Layout = layout;
        kernel.HasSet2TerrainParams = true;
    }
}

GITraceSceneFeature::Kernel* GITraceSceneFeature::EnsureBakeKernel(Rendering::IDevice& device, BakeVariant variant)
{
    Kernel& kernel = variant == BakeVariant::Paged
                         ? m_BakePagedKernel
                         : (variant == BakeVariant::Bindless ? m_BakeBindlessKernel : m_BakeNoBindlessKernel);
    if (kernel.LoadAttempted)
        return kernel.PipelineId.IsValid() ? &kernel : nullptr;
    kernel.LoadAttempted = true;
    kernel.IsPaged = (variant == BakeVariant::Paged);

    const char* packageName = "gi_terrain_clipmap_bake_nobindless";
    if (variant == BakeVariant::Bindless)
        packageName = "gi_terrain_clipmap_bake";
    else if (variant == BakeVariant::Paged)
        packageName = "gi_terrain_clipmap_bake_paged";

    Rendering::ShaderPackage pkg{};
    std::string loadErr;
    if (!Rendering::LoadShaderPkg(std::string("Shaders/") + packageName + ".shaderpkg", device.PreferredShaderSource(),
                                  pkg, &loadErr))
    {
        Logger::Log::Error("GITraceSceneFeature: failed to load {}.shaderpkg ({})", packageName, loadErr);
        return nullptr;
    }
    auto cs = pkg.stageBytes.find("cs");
    if (cs == pkg.stageBytes.end() || cs->second.empty())
    {
        Logger::Log::Error("GITraceSceneFeature: {}.shaderpkg has no compute stage", packageName);
        return nullptr;
    }
    kernel.Meta = std::make_unique<Rendering::ShaderMeta>(std::move(pkg.meta));

    const uint32_t maxBindless = std::max<uint32_t>(1u, device.GetCapabilities().maxBindlessTextures);
    Rendering::ComputePipelineDesc cd{};
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(cs->second));
    cd.DebugName = packageName;
    std::string err;
    if (!Rendering::MaterialHelper::ApplyShaderMetaToComputeDesc(
            device, *kernel.Meta, cd, Rendering::MaterialBuilder::MergeMode::Auto, {true, 128},
            [&kernel, maxBindless](uint32_t setIndex, Rendering::DescriptorSetLayoutDesc& layout)
            { PatchBakeKernelLayout(kernel, maxBindless, setIndex, layout); },
            &err))
    {
        Logger::Log::Error("GITraceSceneFeature: failed to build pipeline layout for {} ({})", packageName, err);
        return nullptr;
    }
    kernel.PipelineId = device.InternComputePipeline(std::move(cd));
    if (!kernel.PipelineId.IsValid() || !device.GetOrCreateComputePipeline(kernel.PipelineId).IsValid())
    {
        Logger::Log::Error("GITraceSceneFeature: failed to create compute pipeline for {}", packageName);
        kernel.PipelineId = {};
        return nullptr;
    }
    return &kernel;
}

GITraceSceneFeature::Kernel* GITraceSceneFeature::EnsureMinMaxKernel(Rendering::IDevice& device)
{
    if (m_MinMaxKernel.LoadAttempted)
        return m_MinMaxKernel.PipelineId.IsValid() ? &m_MinMaxKernel : nullptr;
    m_MinMaxKernel.LoadAttempted = true;

    Rendering::ShaderPackage pkg{};
    std::string loadErr;
    if (!Rendering::LoadShaderPkg("Shaders/gi_terrain_clipmap_minmax.shaderpkg", device.PreferredShaderSource(), pkg,
                                  &loadErr))
    {
        Logger::Log::Error("GITraceSceneFeature: failed to load gi_terrain_clipmap_minmax.shaderpkg ({})", loadErr);
        return nullptr;
    }
    auto cs = pkg.stageBytes.find("cs");
    if (cs == pkg.stageBytes.end() || cs->second.empty())
    {
        Logger::Log::Error("GITraceSceneFeature: gi_terrain_clipmap_minmax.shaderpkg has no compute stage");
        return nullptr;
    }
    m_MinMaxKernel.Meta = std::make_unique<Rendering::ShaderMeta>(std::move(pkg.meta));

    Rendering::ComputePipelineDesc cd{};
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(cs->second));
    cd.DebugName = "GI.TerrainClipmap.MinMax";
    std::string err;
    if (!Rendering::MaterialHelper::ApplyShaderMetaToComputeDesc(
            device, *m_MinMaxKernel.Meta, cd, Rendering::MaterialBuilder::MergeMode::Auto, {true, 128},
            [this](uint32_t setIndex, Rendering::DescriptorSetLayoutDesc& layout)
            {
                if (setIndex == 0u)
                    m_MinMaxKernel.Set0Layout = layout;
            },
            &err))
    {
        Logger::Log::Error("GITraceSceneFeature: failed to build pipeline layout for gi_terrain_clipmap_minmax ({})",
                           err);
        return nullptr;
    }
    m_MinMaxKernel.PipelineId = device.InternComputePipeline(std::move(cd));
    if (!m_MinMaxKernel.PipelineId.IsValid() || !device.GetOrCreateComputePipeline(m_MinMaxKernel.PipelineId).IsValid())
    {
        Logger::Log::Error("GITraceSceneFeature: failed to create compute pipeline for gi_terrain_clipmap_minmax");
        m_MinMaxKernel.PipelineId = {};
        return nullptr;
    }
    return &m_MinMaxKernel;
}

} // namespace GameEngine::CBTTerrainECS
