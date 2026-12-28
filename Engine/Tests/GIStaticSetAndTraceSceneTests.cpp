// Tests for anchor-relative GI trace scenes, 6-bit instance masks, GIStaticSetTracker,
// and ray-scene memory diagnostics.

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Engine/Rendering/DDGISceneService.h"
#include "Engine/Rendering/DDGITraceFrame.h"
#include "Engine/Rendering/GIStaticSetTracker.h"
#include "Engine/Rendering/GITraceSceneService.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialRegistry.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "EngineLogCapture.h"
#include "GITraceSceneTestAccess.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/WorldPosition.h"
#include "Memory/AllocationCountScope.h"
#include "RayQueryTestDevice.h"
#include "RayQueryTestHarness.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/AccelerationStructure.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Materials/MaterialAlphaMode.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Types/StringId.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace
{

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Rendering;
namespace RG = GameEngine::Rendering::RenderGraph;
using Mathematics::Matrix4x4;
using Mathematics::Vector3;
using Mathematics::Vector3Int;
using Mathematics::WorldPosition;
using TrackerAccess = GIStaticSetTrackerTestAccess;
using TraceSceneAccess = GITraceSceneServiceTestAccess;
using TraceFrameAccess = DDGITraceFrameTestAccess;
using SwSceneAccess = DDGISceneServiceTestAccess;
using DDGIProbeAccess = DDGIProbeFeatureTestAccess;

constexpr StringId kEmissiveColor = HashStringId("emissive");
constexpr StringId kEmissionLuminance = HashStringId("emissionLuminance");
constexpr StringId kRoughness = HashStringId("roughness");

void ExpectZeroVulkanValidationErrors(IDevice& device)
{
    if (device.GetAPI() == GraphicsAPI::Vulkan)
    {
        const ValidationStats stats = device.GetValidationStats();
        ASSERT_TRUE(stats.Enabled) << "Vulkan validation layer must be active";
        EXPECT_EQ(stats.ErrorCount, 0u) << "Vulkan validation reported errors";
    }
}

struct ScopedRenderTestContext
{
    std::unique_ptr<IDevice> Device;
    std::unique_ptr<RenderServices> Services;
    std::unique_ptr<RG::RGResourcePool> Persistent;
    std::unique_ptr<RG::RGTransientPool> Transient;
    std::unique_ptr<RG::RGUploadRing> UploadRing;
    std::unique_ptr<RG::RGFrame> RgFrame;

    bool Init(std::string& skipReason)
    {
        Device = CreateRayQueryDevice(/*enableVulkanValidation=*/true);
        if (!Device)
        {
            skipReason = "No ray-query device available";
            return false;
        }
        if (Device->GetAPI() == GraphicsAPI::Vulkan && !Device->GetValidationStats().Enabled)
        {
            skipReason = "Vulkan validation layer unavailable";
            Device->Shutdown();
            Device.reset();
            return false;
        }
        Device->ResetValidationStats();
        Services = std::make_unique<RenderServices>();
        if (!Services->Initialize(Device.get()))
        {
            skipReason = "RenderServices initialization failed";
            return false;
        }
        Persistent = std::make_unique<RG::RGResourcePool>(Device.get());
        Transient = std::make_unique<RG::RGTransientPool>(Device.get());
        UploadRing = std::make_unique<RG::RGUploadRing>(Device.get(), 2u, 256u * 1024u);
        RgFrame = std::make_unique<RG::RGFrame>(Device.get(), Persistent.get(), Transient.get(), UploadRing.get());
        return true;
    }

    ~ScopedRenderTestContext()
    {
        if (Device)
            Device->WaitForIdle();
        RgFrame.reset();
        UploadRing.reset();
        Transient.reset();
        Persistent.reset();
        if (Services)
        {
            Services->Shutdown();
            Services.reset();
        }
        if (Device)
        {
            Device->WaitForIdle();
            Device->Shutdown();
            Device.reset();
        }
    }
};

GPUInstance MakePositionedInstance(uint32_t meshIndex, uint32_t materialIndex, const Vector3& localPos,
                                   float boundingRadius, const Vector3Int& sector = Vector3Int{0, 0, 0},
                                   uint32_t flags = kInstanceFlagCastsShadows, uint32_t skinPaletteOffset = 0u)
{
    GPUInstance inst{};
    inst.transform = Matrix4x4::Identity();
    inst.transform[3][0] = localPos.x;
    inst.transform[3][1] = localPos.y;
    inst.transform[3][2] = localPos.z;
    inst.meshIndex = meshIndex;
    inst.materialIndex = materialIndex;
    inst.flags = flags;
    inst.boundingCenter = localPos;
    inst.boundingRadius = boundingRadius;
    inst.skinPaletteOffset = skinPaletteOffset;
    inst.runtimeId = skinPaletteOffset != 0u ? 1u : 0u;
    PackSector(sector.x, sector.y, sector.z, inst.sectorPacked[0], inst.sectorPacked[1]);
    return inst;
}

Mesh MakeLargeUnitQuadMesh(float halfExtent = 2.0f)
{
    Mesh mesh{};
    mesh.Name = "GITraceTestQuad";
    mesh.PrimitiveTopology = MeshPrimitiveTopology::Triangles;

    Vertex v0{};
    v0.Position[0] = -halfExtent;
    v0.Position[1] = -halfExtent;
    v0.Position[2] = 0.0f;
    v0.Normal[2] = -1.0f;

    Vertex v1{};
    v1.Position[0] = halfExtent;
    v1.Position[1] = -halfExtent;
    v1.Position[2] = 0.0f;
    v1.Normal[2] = -1.0f;

    Vertex v2{};
    v2.Position[0] = halfExtent;
    v2.Position[1] = halfExtent;
    v2.Position[2] = 0.0f;
    v2.Normal[2] = -1.0f;

    Vertex v3{};
    v3.Position[0] = -halfExtent;
    v3.Position[1] = halfExtent;
    v3.Position[2] = 0.0f;
    v3.Normal[2] = -1.0f;

    mesh.Vertices = {v0, v1, v2, v3};
    mesh.Indices = {0u, 1u, 2u, 0u, 2u, 3u};
    mesh.MinBounds[0] = -halfExtent;
    mesh.MinBounds[1] = -halfExtent;
    mesh.MinBounds[2] = 0.0f;
    mesh.MaxBounds[0] = halfExtent;
    mesh.MaxBounds[1] = halfExtent;
    mesh.MaxBounds[2] = 0.0f;
    return mesh;
}

MaterialDocument MakePbrMaterialDoc(const char* name, MaterialAlphaMode alphaMode = MaterialAlphaMode::Opaque)
{
    MaterialDocument doc{};
    doc.schemaVersion = 2;
    doc.materialName = name;
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "surfaces/standard_surface.glsl";
    doc.alphaMode = alphaMode;
    doc.properties["baseColor"] = std::vector<float>{0.8f, 0.8f, 0.8f, 1.0f};
    doc.properties["metallic"] = 0.0f;
    doc.properties["roughness"] = 0.5f;
    doc.properties["emissive"] = std::vector<float>{0.0f, 0.0f, 0.0f};
    doc.properties["emissionLuminance"] = 0.0f;
    return doc;
}

bool TraceSceneGraphHasPassNamed(const RG::RGFrame& frame, std::string_view passName)
{
    const auto& graph = frame.Graph();
    for (uint32_t passIndex = 0u; passIndex < graph.PassCount(); ++passIndex)
    {
        const char* rawName = graph.PassName(passIndex);
        if (rawName != nullptr && std::string_view(rawName) == passName)
            return true;
    }
    return false;
}

void AdvanceFrameWithPrimaryTick(ScopedRenderTestContext& ctx, SceneAccelerationStructureService& sceneAS,
                                 GITraceSceneService& traceScene, const GPUScene& scene,
                                 const Vector3Int& originSector, uint64_t& frameIndex)
{
    sceneAS.BeginFrame();
    traceScene.BeginFrame(1.0f);
    ctx.RgFrame->BeginFrame(frameIndex++);
    GITraceSceneService::ViewpointTickDesc vp0{};
    vp0.ViewpointIndex = 0u;
    vp0.AnchorSector = originSector;
    vp0.Instances = scene.GetInstances();
    traceScene.TickViewpoint(*ctx.RgFrame, vp0);
    ctx.RgFrame->Execute();
    ctx.Device->WaitForIdle();
}

constexpr float kBaseMaxSaneWorldUnits = 1.0e6f;
constexpr uint32_t kBaseDDGITraceMaskOpaque = 0x01u;
constexpr uint32_t kBaseDDGITraceMaskTransmissive = 0x02u;

bool BaseDDGITracesInstance(const GPUInstance& inst)
{
    return (inst.flags & (kInstanceFlagShadowsOnly | kInstanceFlagFarQuad)) == 0u;
}

uint32_t BaseDDGITlasInstanceMask(const GPUInstance& inst)
{
    return (inst.flags & kInstanceFlagTransmissive) != 0u ? kBaseDDGITraceMaskTransmissive
                                                          : kBaseDDGITraceMaskOpaque;
}

Matrix4x4 MakeNonSymmetricAffineMatrix(float sx, float sy, float sz, float shearXY, float shearXZ, float shearYZ,
                                       const Vector3& localPos)
{
    Matrix4x4 m = Matrix4x4::Identity();
    m[0][0] = sx;
    m[1][0] = shearXY;
    m[2][0] = shearXZ;
    m[0][1] = -0.35f * shearXY;
    m[1][1] = sy;
    m[2][1] = shearYZ;
    m[0][2] = 0.25f * shearXZ;
    m[1][2] = -0.5f * shearYZ;
    m[2][2] = sz;
    m[3][0] = localPos.x;
    m[3][1] = localPos.y;
    m[3][2] = localPos.z;
    m[3][3] = 1.0f;
    return m;
}

GPUInstance MakeAffineInstance(uint32_t meshIndex, uint32_t materialIndex, const Matrix4x4& transform,
                               float boundingRadius, const Vector3Int& sector = Vector3Int{0, 0, 0},
                               uint32_t flags = kInstanceFlagCastsShadows, uint32_t skinPaletteOffset = 0u)
{
    GPUInstance inst{};
    inst.transform = transform;
    inst.meshIndex = meshIndex;
    inst.materialIndex = materialIndex;
    inst.flags = flags;
    inst.boundingCenter = Vector3{transform[3][0], transform[3][1], transform[3][2]};
    inst.boundingRadius = boundingRadius;
    inst.skinPaletteOffset = skinPaletteOffset;
    inst.runtimeId = skinPaletteOffset != 0u ? 1u : 0u;
    PackSector(sector.x, sector.y, sector.z, inst.sectorPacked[0], inst.sectorPacked[1]);
    return inst;
}

// Standalone reference implementation of the world-space DDGI TLAS filter (ComposeWorldModelMatrix,
// kBaseMaxSaneWorldUnits, 2-bit opaque/transmissive mask) for row-by-row CPU parity checks.
// Guards out-of-range skinned row indices so shared test inputs with invalid indices stay safe.
void BuildBaseFilterTlasInstances(const SceneAccelerationStructureService& sceneAS,
                                  std::span<const GPUInstance> instances,
                                  std::span<const DDGISkinnedGeometry::SkinnedTlasRow> skinnedRows,
                                  std::vector<TlasInstanceData>& outRows, size_t& outStaticRowCount)
{
    outRows.clear();
    outRows.reserve(instances.size());
    for (uint32_t i = 0u; i < static_cast<uint32_t>(instances.size()); ++i)
    {
        const GPUInstance& inst = instances[i];
        if (inst.skinPaletteOffset != 0u)
            continue;
        if (!BaseDDGITracesInstance(inst))
            continue;
        if (!sceneAS.IsBlasReady(inst.meshIndex))
            continue;
        const Matrix4x4 worldMatrix =
            ComposeWorldModelMatrix(inst.transform, inst.sectorPacked[0], inst.sectorPacked[1]);
        const float* elements = worldMatrix.Data();
        bool sane = std::isfinite(inst.boundingRadius) && inst.boundingRadius < kBaseMaxSaneWorldUnits;
        for (int f = 0; f < 16 && sane; ++f)
            sane = std::isfinite(elements[f]) && std::fabs(elements[f]) < kBaseMaxSaneWorldUnits;
        if (!sane)
            continue;

        TlasInstanceData dst{};
        for (uint32_t r = 0u; r < 3u; ++r)
            for (uint32_t c = 0u; c < 4u; ++c)
                dst.Transform[r * 4u + c] = elements[c * 4u + r];
        dst.CustomIndexAndMask = (i & 0x00FFFFFFu) | (BaseDDGITlasInstanceMask(inst) << 24);
        dst.SbtOffsetAndFlags = kTlasInstanceFlagTriangleFacingCullDisable << 24;
        dst.BlasAddress = sceneAS.GetBlasAddress(inst.meshIndex);
        outRows.push_back(dst);
    }

    outStaticRowCount = outRows.size();

    for (const DDGISkinnedGeometry::SkinnedTlasRow& row : skinnedRows)
    {
        if (row.InstanceIndex >= instances.size())
            continue;
        const GPUInstance& inst = instances[row.InstanceIndex];
        if (!BaseDDGITracesInstance(inst))
            continue;
        const Matrix4x4 worldMatrix =
            ComposeWorldModelMatrix(inst.transform, inst.sectorPacked[0], inst.sectorPacked[1]);
        const float* elements = worldMatrix.Data();
        bool sane = std::isfinite(inst.boundingRadius) && inst.boundingRadius < kBaseMaxSaneWorldUnits;
        for (int f = 0; f < 16 && sane; ++f)
            sane = std::isfinite(elements[f]) && std::fabs(elements[f]) < kBaseMaxSaneWorldUnits;
        if (!sane)
            continue;

        TlasInstanceData dst{};
        for (uint32_t r = 0u; r < 3u; ++r)
            for (uint32_t c = 0u; c < 4u; ++c)
                dst.Transform[r * 4u + c] = elements[c * 4u + r];
        dst.CustomIndexAndMask = (row.InstanceIndex & 0x00FFFFFFu) | (BaseDDGITlasInstanceMask(inst) << 24);
        dst.SbtOffsetAndFlags = kTlasInstanceFlagTriangleFacingCullDisable << 24;
        dst.BlasAddress = row.BlasAddress;
        outRows.push_back(dst);
    }
}

void VerifyOriginTlasParity(const GITraceSceneService& traceScene, std::span<const GPUInstance> instances,
                            const std::vector<TlasInstanceData>& newRows,
                            const std::vector<TlasInstanceData>& baseRows, size_t staticRowCount)
{
    ASSERT_EQ(newRows.size(), baseRows.size());
    for (size_t k = 0u; k < newRows.size(); ++k)
    {
        const uint32_t newIdx = newRows[k].CustomIndexAndMask & 0x00FFFFFFu;
        const uint32_t baseIdx = baseRows[k].CustomIndexAndMask & 0x00FFFFFFu;
        ASSERT_EQ(newIdx, baseIdx) << "instance index mismatch at emitted row " << k;
        ASSERT_LT(newIdx, static_cast<uint32_t>(instances.size())) << "out-of-bounds instance index at row " << k;

        EXPECT_EQ(std::memcmp(newRows[k].Transform, baseRows[k].Transform, sizeof(newRows[k].Transform)), 0)
            << "row-major 3x4 transform mismatch at emitted row " << k << " (instance " << newIdx << ")";
        for (uint32_t elem = 0u; elem < 12u; ++elem)
        {
            EXPECT_TRUE(std::isfinite(newRows[k].Transform[elem]))
                << "non-finite transform element " << elem << " at emitted row " << k;
            EXPECT_LT(std::fabs(newRows[k].Transform[elem]), kBaseMaxSaneWorldUnits)
                << "out-of-range transform element " << elem << " at emitted row " << k;
        }

        EXPECT_EQ(newRows[k].SbtOffsetAndFlags, baseRows[k].SbtOffsetAndFlags)
            << "SbtOffsetAndFlags mismatch at emitted row " << k;
        EXPECT_EQ(newRows[k].SbtOffsetAndFlags, kTlasInstanceFlagTriangleFacingCullDisable << 24);
        EXPECT_EQ(newRows[k].BlasAddress, baseRows[k].BlasAddress) << "BlasAddress mismatch at emitted row " << k;
        EXPECT_NE(newRows[k].BlasAddress, 0u) << "zero BlasAddress at emitted row " << k;

        // Intentional mask refinement: base 2-bit opaque/transmissive -> 6-bit GI masks
        // (static/mover/skinned/glass/foliage/terrain), preserving opaque-shadow and 0xFF parity.
        const uint32_t newMask = newRows[k].CustomIndexAndMask >> 24;
        const uint32_t baseMask = baseRows[k].CustomIndexAndMask >> 24;
        EXPECT_NE(newMask, 0u) << "zero visibility mask at emitted row " << k;
        EXPECT_EQ(newMask & ~0x3Fu, 0u) << "mask sets bits outside 6-bit GI range at emitted row " << k;

        const bool fromSkinnedLoop = (k >= staticRowCount);
        const bool isMover = fromSkinnedLoop ? true : traceScene.StaticSet().IsMoverSlot(newIdx);
        const bool isFoliage = traceScene.StaticSet().IsFoliageMaterial(instances[newIdx].materialIndex);
        EXPECT_EQ(newMask, ClassifyGITraceMask(instances[newIdx], isMover, isFoliage))
            << "mask does not match ClassifyGITraceMask at emitted row " << k;
        EXPECT_EQ((newMask & kGIRayMaskOpaqueShadow) != 0u, (baseMask & kBaseDDGITraceMaskOpaque) != 0u)
            << "opaque-shadow visibility diverged at emitted row " << k;
        EXPECT_EQ((newMask & 0xFFu) != 0u, (baseMask & 0xFFu) != 0u);
    }
}

void VerifyAnchorShiftParity(std::span<const GPUInstance> instances, const Vector3Int& anchorSector,
                             const std::vector<TlasInstanceData>& originRows,
                             const std::vector<TlasInstanceData>& baseRows,
                             const std::vector<TlasInstanceData>& shiftedRows)
{
    ASSERT_EQ(shiftedRows.size(), originRows.size());
    ASSERT_EQ(shiftedRows.size(), baseRows.size());

    const double shiftX = static_cast<double>(anchorSector.x) * Mathematics::kWorldSectorSize;
    const double shiftY = static_cast<double>(anchorSector.y) * Mathematics::kWorldSectorSize;
    const double shiftZ = static_cast<double>(anchorSector.z) * Mathematics::kWorldSectorSize;

    for (size_t k = 0u; k < shiftedRows.size(); ++k)
    {
        EXPECT_EQ(shiftedRows[k].CustomIndexAndMask, originRows[k].CustomIndexAndMask)
            << "anchor shift changed CustomIndexAndMask at emitted row " << k;
        EXPECT_EQ(shiftedRows[k].SbtOffsetAndFlags, originRows[k].SbtOffsetAndFlags)
            << "anchor shift changed SbtOffsetAndFlags at emitted row " << k;
        EXPECT_EQ(shiftedRows[k].BlasAddress, originRows[k].BlasAddress)
            << "anchor shift changed BlasAddress at emitted row " << k;

        // Upper 3x3 basis rows stay bit-identical across anchor sector shifts.
        EXPECT_EQ(std::memcmp(&shiftedRows[k].Transform[0], &originRows[k].Transform[0], sizeof(float) * 3u), 0)
            << "upper 3x3 row 0 drifted at emitted row " << k;
        EXPECT_EQ(std::memcmp(&shiftedRows[k].Transform[4], &originRows[k].Transform[4], sizeof(float) * 3u), 0)
            << "upper 3x3 row 1 drifted at emitted row " << k;
        EXPECT_EQ(std::memcmp(&shiftedRows[k].Transform[8], &originRows[k].Transform[8], sizeof(float) * 3u), 0)
            << "upper 3x3 row 2 drifted at emitted row " << k;

        const uint32_t instIdx = shiftedRows[k].CustomIndexAndMask & 0x00FFFFFFu;
        ASSERT_LT(instIdx, static_cast<uint32_t>(instances.size()));
        const GPUInstance& inst = instances[instIdx];
        Vector3Int instSector{};
        UnpackSector(inst.sectorPacked[0], inst.sectorPacked[1], instSector.x, instSector.y, instSector.z);
        const double w = static_cast<double>(inst.transform[3][3]);
        const float expectedRelX = static_cast<float>(
            static_cast<double>(inst.transform[3][0]) +
            static_cast<double>(instSector.x - anchorSector.x) * Mathematics::kWorldSectorSize * w);
        const float expectedRelY = static_cast<float>(
            static_cast<double>(inst.transform[3][1]) +
            static_cast<double>(instSector.y - anchorSector.y) * Mathematics::kWorldSectorSize * w);
        const float expectedRelZ = static_cast<float>(
            static_cast<double>(inst.transform[3][2]) +
            static_cast<double>(instSector.z - anchorSector.z) * Mathematics::kWorldSectorSize * w);
        EXPECT_EQ(shiftedRows[k].Transform[3], expectedRelX) << "anchor-relative X mismatch at row " << k;
        EXPECT_EQ(shiftedRows[k].Transform[7], expectedRelY) << "anchor-relative Y mismatch at row " << k;
        EXPECT_EQ(shiftedRows[k].Transform[11], expectedRelZ) << "anchor-relative Z mismatch at row " << k;

        const float baseShiftedX = static_cast<float>(static_cast<double>(baseRows[k].Transform[3]) - shiftX);
        const float baseShiftedY = static_cast<float>(static_cast<double>(baseRows[k].Transform[7]) - shiftY);
        const float baseShiftedZ = static_cast<float>(static_cast<double>(baseRows[k].Transform[11]) - shiftZ);
        EXPECT_NEAR(shiftedRows[k].Transform[3], baseShiftedX, 1.0e-3f) << "base-minus-anchor X mismatch at row " << k;
        EXPECT_NEAR(shiftedRows[k].Transform[7], baseShiftedY, 1.0e-3f) << "base-minus-anchor Y mismatch at row " << k;
        EXPECT_NEAR(shiftedRows[k].Transform[11], baseShiftedZ, 1.0e-3f) << "base-minus-anchor Z mismatch at row " << k;
    }
}

struct ReadyMeshFixture
{
    uint32_t ReadyMeshA = 0u;
    uint32_t ReadyMeshB = 0u;
    uint32_t UnreadyMesh = 0u;
    uint32_t OpaqueMaterial = 0u;
    uint32_t FoliageMaterial = 0u;
};

void SetupReadyMeshesAndMaterials(ScopedRenderTestContext& ctx, SceneAccelerationStructureService& sceneAS,
                                  GITraceSceneService& traceScene, GPUScene& scene, ReadyMeshFixture& outFixture)
{
    const MeshGPUHandle handleA =
        ctx.Services->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, MakeLargeUnitQuadMesh(2.0f), true);
    const MeshGPUHandle handleB =
        ctx.Services->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, MakeLargeUnitQuadMesh(3.5f), true);
    const MeshGPUEntry* entryA = ctx.Services->GetMeshGPURegistry().Find(handleA);
    const MeshGPUEntry* entryB = ctx.Services->GetMeshGPURegistry().Find(handleB);
    ASSERT_NE(entryA, nullptr);
    ASSERT_NE(entryB, nullptr);
    outFixture.ReadyMeshA = entryA->gpuMeshIndex;
    outFixture.ReadyMeshB = entryB->gpuMeshIndex;
    ASSERT_NE(outFixture.ReadyMeshA, outFixture.ReadyMeshB);

    Material* opaqueMat =
        ctx.Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakePbrMaterialDoc("GIParityOpaque"));
    Material* foliageMat = ctx.Services->Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakePbrMaterialDoc("GIParityFoliage", MaterialAlphaMode::Mask));
    ASSERT_NE(opaqueMat, nullptr);
    ASSERT_NE(foliageMat, nullptr);
    outFixture.OpaqueMaterial = opaqueMat->GetGpuSceneMaterialIndex();
    outFixture.FoliageMaterial = foliageMat->GetGpuSceneMaterialIndex();

    ASSERT_TRUE(traceScene.Initialize(ctx.Device.get(), &sceneAS, &scene, &ctx.Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "GI.Parity.View0"));

    uint64_t frameIndex = 0u;
    for (uint32_t step = 0u; step < 3u; ++step)
        AdvanceFrameWithPrimaryTick(ctx, sceneAS, traceScene, scene, Vector3Int{0, 0, 0}, frameIndex);

    ASSERT_TRUE(sceneAS.IsBlasReady(outFixture.ReadyMeshA));
    ASSERT_TRUE(sceneAS.IsBlasReady(outFixture.ReadyMeshB));
    ASSERT_NE(sceneAS.GetBlasAddress(outFixture.ReadyMeshA), 0u);
    ASSERT_NE(sceneAS.GetBlasAddress(outFixture.ReadyMeshB), 0u);
    ASSERT_NE(sceneAS.GetBlasAddress(outFixture.ReadyMeshA), sceneAS.GetBlasAddress(outFixture.ReadyMeshB));

    // Register a third mesh after warmup so its BLAS stays unbuilt for !IsBlasReady filtering.
    const MeshGPUHandle unreadyHandle =
        ctx.Services->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, MakeLargeUnitQuadMesh(1.5f), true);
    const MeshGPUEntry* unreadyEntry = ctx.Services->GetMeshGPURegistry().Find(unreadyHandle);
    ASSERT_NE(unreadyEntry, nullptr);
    outFixture.UnreadyMesh = unreadyEntry->gpuMeshIndex;
    ASSERT_FALSE(sceneAS.IsBlasReady(outFixture.UnreadyMesh));
    ASSERT_EQ(sceneAS.GetBlasAddress(outFixture.UnreadyMesh), 0u);
}

}  // namespace

// Skinned and rigid walking characters moving every frame emit 0 change boxes and 0 stale probes across 600 frames.
TEST(GIStaticSetAndTraceScene, WalkingCharacter600FramesEmitsZeroChangeBoxesAndZeroStaleProbes)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    GPUScene& scene = *ctx.Services->GetGPUScene();
    scene.EnableChangedSlotLog();
    GIStaticSetTracker tracker;
    constexpr float kProbeSpacing = 1.0f;

    // 1. Skinned character (skinPaletteOffset != 0) + rigid character + static room wall.
    const uint32_t wallSlot = scene.AddInstance(MakePositionedInstance(0u, 0u, Vector3{0.0f, 0.0f, 5.0f}, 4.0f));
    const uint32_t skinnedSlot = scene.AddInstance(
        MakePositionedInstance(1u, 0u, Vector3{0.0f, 1.0f, 0.0f}, 1.0f, Vector3Int{0, 0, 0},
                               kInstanceFlagCastsShadows, /*skinPaletteOffset=*/4u));
    const uint32_t rigidSlot = scene.AddInstance(MakePositionedInstance(2u, 0u, Vector3{2.0f, 1.0f, 0.0f}, 1.0f));

    // Frame 0: baseline establishes initial Static / Skinned classes without bootstrap boxes.
    scene.BeginFrame();
    tracker.Update(0u, scene, kProbeSpacing);
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, wallSlot), GIStaticSetTracker::Class::Static);
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, skinnedSlot), GIStaticSetTracker::Class::Skinned);
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, rigidSlot), GIStaticSetTracker::Class::Static);
    EXPECT_EQ(TrackerAccess::TotalChangeBoxesEmitted(tracker), 0u);

    // Frame 1: skinned character walks (0 boxes) and rigid character makes its initial Static -> Mover transition.
    scene.UpdateInstance(skinnedSlot, MakePositionedInstance(1u, 0u, Vector3{0.05f, 1.0f, 0.0f}, 1.0f,
                                                             Vector3Int{0, 0, 0}, kInstanceFlagCastsShadows, 4u));
    scene.UpdateInstance(rigidSlot, MakePositionedInstance(2u, 0u, Vector3{2.05f, 1.0f, 0.0f}, 1.0f));
    scene.BeginFrame();
    tracker.Update(1u, scene, kProbeSpacing);
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, skinnedSlot), GIStaticSetTracker::Class::Skinned);
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, rigidSlot), GIStaticSetTracker::Class::Mover);
    const uint64_t boxesAfterTransition = TrackerAccess::TotalChangeBoxesEmitted(tracker);
    EXPECT_EQ(boxesAfterTransition, 1u) << "only the rigid character's initial Static->Mover transition emits 1 box";

    // Frames 2..601 (600 walking frames): both characters walk continuously -> 0 change boxes, 0 stale probes.
    for (uint64_t frame = 2u; frame <= 601u; ++frame)
    {
        const float walkX = static_cast<float>(frame) * 0.05f;
        scene.UpdateInstance(skinnedSlot, MakePositionedInstance(1u, 0u, Vector3{walkX, 1.0f, 0.0f}, 1.0f,
                                                                 Vector3Int{0, 0, 0}, kInstanceFlagCastsShadows, 4u));
        scene.UpdateInstance(rigidSlot, MakePositionedInstance(2u, 0u, Vector3{2.0f + walkX, 1.0f, 0.0f}, 1.0f));
        scene.BeginFrame();
        tracker.Update(frame, scene, kProbeSpacing);
        ASSERT_EQ(TrackerAccess::FrameChangeBoxCount(tracker), 0u)
            << "walking characters emitted a change box on frame " << frame;
    }

    EXPECT_EQ(TrackerAccess::TotalChangeBoxesEmitted(tracker), boxesAfterTransition)
        << "600 walking frames must emit 0 additional change boxes";
    EXPECT_TRUE(TrackerAccess::GetRecentChangeBoxes(tracker, 1u).empty());
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, skinnedSlot), GIStaticSetTracker::Class::Skinned);
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, rigidSlot), GIStaticSetTracker::Class::Mover);

    // Count stale probes across a 16x4x16 probe lattice covering the walking path (sinceFrame = 1).
    uint32_t staleProbes = 0u;
    for (int32_t ix = 0; ix < 16; ++ix)
    {
        for (int32_t iy = 0; iy < 4; ++iy)
        {
            for (int32_t iz = 0; iz < 16; ++iz)
            {
                const WorldPosition probePos{static_cast<double>(ix), static_cast<double>(iy),
                                             static_cast<double>(iz - 8)};
                if (TrackerAccess::PointInsideNewerBox(tracker, probePos, 1u))
                    ++staleProbes;
            }
        }
    }
    EXPECT_EQ(staleProbes, 0u);
    EXPECT_FALSE(TrackerAccess::SegmentCrossesNewerBox(tracker, WorldPosition{0.0, 1.0, -5.0},
                                                       WorldPosition{30.0, 1.0, 5.0}, 1u));
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// A 2 m x 2 m door moves 40 frames (0 extra boxes), rests 29 frames (still Mover, 0 boxes),
// then promotes Mover -> Static on rest frame 30 with 1 change box affecting <= 100 probes.
TEST(GIStaticSetAndTraceScene, MovingDoorRest30FramesPromotesToStaticAndAffectsAtMost100Probes)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    GPUScene& scene = *ctx.Services->GetGPUScene();
    scene.EnableChangedSlotLog();
    GIStaticSetTracker tracker;
    constexpr float kProbeSpacing = 1.0f;

    const uint32_t doorSlot = scene.AddInstance(MakePositionedInstance(0u, 0u, Vector3{0.0f, 1.0f, 0.0f}, 1.0f));
    scene.BeginFrame();
    tracker.Update(0u, scene, kProbeSpacing);
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, doorSlot), GIStaticSetTracker::Class::Static);

    // Frame 1: door starts moving -> Static -> Mover, 1 Union(old, new) box (overlapping spheres).
    scene.UpdateInstance(doorSlot, MakePositionedInstance(0u, 0u, Vector3{0.05f, 1.0f, 0.0f}, 1.0f));
    scene.BeginFrame();
    tracker.Update(1u, scene, kProbeSpacing);
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, doorSlot), GIStaticSetTracker::Class::Mover);
    EXPECT_EQ(TrackerAccess::FrameChangeBoxCount(tracker), 1u);
    EXPECT_EQ(TrackerAccess::TotalChangeBoxesEmitted(tracker), 1u);

    // Frames 2..40 (total 40 frames moving): stays Mover, 0 additional boxes.
    for (uint64_t frame = 2u; frame <= 40u; ++frame)
    {
        const float x = static_cast<float>(frame) * 0.05f;
        scene.UpdateInstance(doorSlot, MakePositionedInstance(0u, 0u, Vector3{x, 1.0f, 0.0f}, 1.0f));
        scene.BeginFrame();
        tracker.Update(frame, scene, kProbeSpacing);
        ASSERT_EQ(TrackerAccess::GetSlotClass(tracker, doorSlot), GIStaticSetTracker::Class::Mover);
        ASSERT_EQ(TrackerAccess::FrameChangeBoxCount(tracker), 0u);
    }
    EXPECT_EQ(TrackerAccess::TotalChangeBoxesEmitted(tracker), 1u);

    // Frames 41..69 (29 frames of rest): quiet fast path runs while door stays Mover.
    const uint64_t fastTicksBeforeRest = TrackerAccess::FastPathTickCount(tracker);
    const uint64_t maskEpochBeforeSettle = tracker.GetMaskEpoch();
    for (uint64_t frame = 41u; frame <= 69u; ++frame)
    {
        scene.BeginFrame();
        tracker.Update(frame, scene, kProbeSpacing);
        ASSERT_EQ(TrackerAccess::GetSlotClass(tracker, doorSlot), GIStaticSetTracker::Class::Mover)
            << "door must remain Mover at rest frame " << (frame - 40u);
        ASSERT_EQ(TrackerAccess::FrameChangeBoxCount(tracker), 0u);
    }
    EXPECT_GE(TrackerAccess::FastPathTickCount(tracker), fastTicksBeforeRest + 25u);
    EXPECT_EQ(TrackerAccess::ActiveRigidMoverCount(tracker), 1u);

    // Frame 70 (30th frame of rest): fast path promotes Mover -> Static and emits exactly 1 change box.
    const uint64_t fastTicksBeforePromote = TrackerAccess::FastPathTickCount(tracker);
    scene.BeginFrame();
    tracker.Update(70u, scene, kProbeSpacing);
    EXPECT_EQ(TrackerAccess::FastPathTickCount(tracker), fastTicksBeforePromote + 1u);
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, doorSlot), GIStaticSetTracker::Class::Static);
    EXPECT_EQ(TrackerAccess::ActiveRigidMoverCount(tracker), 0u);
    EXPECT_EQ(TrackerAccess::FrameChangeBoxCount(tracker), 1u);
    EXPECT_EQ(TrackerAccess::TotalChangeBoxesEmitted(tracker), 2u);
    EXPECT_GT(tracker.GetMaskEpoch(), maskEpochBeforeSettle);

    const std::vector<GIChangeBox> settleBoxes = TrackerAccess::GetRecentChangeBoxes(tracker, 69u);
    ASSERT_EQ(settleBoxes.size(), 1u);
    EXPECT_EQ(settleBoxes[0].FrameIndex, 70u);

    // Standard DDGI 12x12x12 grid over a 16 m room (spacing = 16 / 11 ~= 1.4545 m).
    const float standardSpacing = 16.0f / 11.0f;
    const uint32_t affectedStandard = TrackerAccess::CountAffectedProbes(
        settleBoxes[0], WorldPosition{-8.0, -4.0, -8.0},
        Vector3{standardSpacing, standardSpacing, standardSpacing}, Vector3Int{12, 12, 12});
    EXPECT_GT(affectedStandard, 0u);
    EXPECT_LE(affectedStandard, 100u);

    // Also verify exact 2 m x 2 m x 0.2 m door slab on a 1.0 m grid (~75 probes <= 100).
    const GIChangeBox thinDoorBox{WorldPosition{-1.0, 0.0, -0.1}, WorldPosition{1.0, 2.0, 0.1}, 70u};
    const uint32_t affectedThin = TrackerAccess::CountAffectedProbes(
        thinDoorBox, WorldPosition{-6.0, -4.0, -6.0}, Vector3{1.0f, 1.0f, 1.0f}, Vector3Int{13, 13, 13});
    EXPECT_EQ(affectedThin, 75u);
    EXPECT_LE(affectedThin, 100u);
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

TEST(GIStaticSetAndTraceScene, SubProbeBoundsEmissionEditAndReleaseLogDeparture)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    GPUScene& scene = *ctx.Services->GetGPUScene();
    scene.EnableChangedSlotLog();
    MaterialSystem& materials = ctx.Services->Materials();

    const GUID matGuid = GUID::Generate();
    Material* mat = materials.RegisterMaterialFromDocument(matGuid, MakePbrMaterialDoc("GIEmissionTest"));
    ASSERT_NE(mat, nullptr);
    const uint32_t matSlot = mat->GetGpuSceneMaterialIndex();
    ASSERT_NE(matSlot, Material::kInvalidSSBOIndex);

    GIStaticSetTracker tracker;
    constexpr float kProbeSpacing = 1.0f;

    // Sub-probe prop: radius 0.45 m < 0.5 * 1.0 m -> SubProbeMover (never emits change boxes).
    const uint32_t cupSlot = scene.AddInstance(MakePositionedInstance(0u, matSlot, Vector3{0.0f, 1.0f, 0.0f}, 0.45f));
    const uint32_t panelSlot = scene.AddInstance(MakePositionedInstance(1u, matSlot, Vector3{5.0f, 2.0f, 0.0f}, 1.5f));
    const uint32_t skinnedSlot = scene.AddInstance(
        MakePositionedInstance(2u, matSlot, Vector3{-4.0f, 1.0f, 0.0f}, 1.0f, Vector3Int{0, 0, 0},
                               kInstanceFlagCastsShadows, /*skinPaletteOffset=*/2u));

    tracker.Update(0u, scene, kProbeSpacing, &materials);
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, cupSlot), GIStaticSetTracker::Class::SubProbeMover);
    EXPECT_TRUE(tracker.IsMoverSlot(cupSlot));
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, panelSlot), GIStaticSetTracker::Class::Static);
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, skinnedSlot), GIStaticSetTracker::Class::Skinned);

    // Move and rest sub-probe prop across 40 frames -> 0 change boxes.
    scene.UpdateInstance(cupSlot, MakePositionedInstance(0u, matSlot, Vector3{1.0f, 1.0f, 0.0f}, 0.45f));
    tracker.Update(1u, scene, kProbeSpacing, &materials);
    for (uint64_t frame = 2u; frame <= 45u; ++frame)
        tracker.Update(frame, scene, kProbeSpacing, &materials);
    EXPECT_EQ(TrackerAccess::TotalChangeBoxesEmitted(tracker), 0u);
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, cupSlot), GIStaticSetTracker::Class::SubProbeMover);

    // Non-emissive material property edit -> 0 change boxes.
    mat->SetFloat(kRoughness, 0.25f);
    tracker.Update(46u, scene, kProbeSpacing, &materials);
    EXPECT_EQ(TrackerAccess::TotalChangeBoxesEmitted(tracker), 0u);

    // Scene-linear emission edit on the Static panel's material -> 1 change box at panel bounds.
    const Vector3 emissiveRgb{1.0f, 0.6f, 0.2f};
    mat->SetVector(kEmissiveColor, emissiveRgb.v, 3);
    mat->SetFloat(kEmissionLuminance, 406.0f);
    tracker.Update(47u, scene, kProbeSpacing, &materials);
    EXPECT_EQ(TrackerAccess::FrameChangeBoxCount(tracker), 1u);
    EXPECT_EQ(TrackerAccess::TotalChangeBoxesEmitted(tracker), 1u);
    EXPECT_TRUE(TrackerAccess::PointInsideNewerBox(tracker, WorldPosition{5.0, 2.0, 0.0}, 46u));
    EXPECT_TRUE(TrackerAccess::SegmentCrossesNewerBox(tracker, WorldPosition{2.0, 2.0, 0.0},
                                                      WorldPosition{8.0, 2.0, 0.0}, 46u));
    EXPECT_FALSE(TrackerAccess::SegmentCrossesNewerBox(tracker, WorldPosition{2.0, 10.0, 0.0},
                                                       WorldPosition{8.0, 10.0, 0.0}, 46u));

    // Removing a Skinned or SubProbeMover emits 0 change boxes; updating then removing a Static in
    // the same frame emits a box covering both its prior (Frame N-1) and final bounds.
    scene.RemoveInstance(skinnedSlot);
    scene.RemoveInstance(cupSlot);
    tracker.Update(48u, scene, kProbeSpacing, &materials);
    EXPECT_EQ(TrackerAccess::FrameChangeBoxCount(tracker), 0u);

    scene.UpdateInstance(panelSlot, MakePositionedInstance(1u, matSlot, Vector3{15.0f, 2.0f, 0.0f}, 1.5f));
    scene.RemoveInstance(panelSlot);
    tracker.Update(49u, scene, kProbeSpacing, &materials);
    EXPECT_EQ(TrackerAccess::FrameChangeBoxCount(tracker), 1u);
    EXPECT_TRUE(TrackerAccess::PointInsideNewerBox(tracker, WorldPosition{5.0, 2.0, 0.0}, 48u));
    EXPECT_TRUE(TrackerAccess::PointInsideNewerBox(tracker, WorldPosition{15.0, 2.0, 0.0}, 48u));

    // Single new Static arrival after baseline emits 1 change box.
    const uint32_t crateSlot = scene.AddInstance(MakePositionedInstance(3u, matSlot, Vector3{10.0f, 1.0f, 0.0f}, 1.2f));
    tracker.Update(50u, scene, kProbeSpacing, &materials);
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, crateSlot), GIStaticSetTracker::Class::Static);
    EXPECT_EQ(TrackerAccess::FrameChangeBoxCount(tracker), 1u);
    EXPECT_TRUE(TrackerAccess::PointInsideNewerBox(tracker, WorldPosition{10.0, 1.0, 0.0}, 49u));
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// Moving 1 instance in a 10,000-instance static scene must visit O(changed + movers), not all 10,000 slots.
TEST(GIStaticSetAndTraceScene, IncrementalUpdate10000InstancesVisitsOnlyChangedAndMovers)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    GPUScene& scene = *ctx.Services->GetGPUScene();
    EXPECT_FALSE(scene.IsChangedSlotLogEnabled());
    EXPECT_EQ(GPUSceneTestAccess::ChangedSlotLogCapacity(scene), 0u);
    scene.EnableChangedSlotLog();
    EXPECT_TRUE(scene.IsChangedSlotLogEnabled());
    EXPECT_GE(GPUSceneTestAccess::ChangedSlotLogCapacity(scene), GPUScene::kChangedSlotLogRetention);
    GIStaticSetTracker tracker;
    constexpr uint32_t kInstanceCount = 10000u;
    constexpr uint32_t kMovingSlot = 4242u;
    for (uint32_t i = 0u; i < kInstanceCount; ++i)
    {
        const float x = static_cast<float>(i % 100u) * 4.0f;
        const float z = static_cast<float>(i / 100u) * 4.0f;
        scene.AddInstance(MakePositionedInstance(0u, 0u, Vector3{x, 0.0f, z}, 1.0f));
    }
    scene.BeginFrame();
    tracker.Update(0u, scene, 1.0f);
    ASSERT_EQ(tracker.StaticInstanceCount(), kInstanceCount);

    // Move one instance across 10 consecutive frames: each tick must visit only changed + active movers (<= 16).
    for (uint64_t frame = 1u; frame <= 10u; ++frame)
    {
        const float x = static_cast<float>(kMovingSlot % 100u) * 4.0f + static_cast<float>(frame) * 0.1f;
        const float z = static_cast<float>(kMovingSlot / 100u) * 4.0f;
        scene.UpdateInstance(kMovingSlot, MakePositionedInstance(0u, 0u, Vector3{x, 0.0f, z}, 1.0f));
        scene.BeginFrame();
        tracker.Update(frame, scene, 1.0f);
        EXPECT_LE(TrackerAccess::LastTickVisitedSlotCount(tracker), 16u)
            << "moving 1 of 10,000 instances must visit O(changed + movers) on frame " << frame;
        EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, kMovingSlot), GIStaticSetTracker::Class::Mover);
    }

    // Batched UpdateInstances on 2 slots also stays O(changed + movers).
    const uint32_t batchSlotA = 100u;
    const uint32_t batchSlotB = 9000u;
    const GPUScene::InstanceWrite writes[2] = {
        {batchSlotA, MakePositionedInstance(0u, 0u, Vector3{0.25f, 0.0f, 4.0f}, 1.0f)},
        {batchSlotB, MakePositionedInstance(0u, 0u, Vector3{0.25f, 0.0f, 360.0f}, 1.0f)},
    };
    scene.UpdateInstances(writes,
                          [](size_t count, FunctionRef<void(size_t, size_t)> body) { body(0u, count); });
    scene.BeginFrame();
    tracker.Update(11u, scene, 1.0f);
    EXPECT_LE(TrackerAccess::LastTickVisitedSlotCount(tracker), 16u);
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, batchSlotA), GIStaticSetTracker::Class::Mover);
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, batchSlotB), GIStaticSetTracker::Class::Mover);

    // Mutating > kChangedSlotLogRetention slots overflows the changed-slot ring and falls back cleanly.
    const uint32_t overflowTarget = 9999u;
    for (uint64_t m = 0u; m < GPUScene::kChangedSlotLogRetention + 64u; ++m)
    {
        const float dx = static_cast<float>(m & 3u) * 0.25f;
        scene.UpdateInstance(batchSlotA, MakePositionedInstance(0u, 0u, Vector3{dx, 0.0f, 350.0f}, 1.0f));
    }
    scene.UpdateInstance(overflowTarget, MakePositionedInstance(0u, 0u, Vector3{2.0f, 0.0f, 9999.0f}, 1.0f));
    scene.BeginFrame();
    tracker.Update(12u, scene, 1.0f);
    EXPECT_EQ(TrackerAccess::LastTickVisitedSlotCount(tracker), 10000u);
    EXPECT_EQ(TrackerAccess::GetSlotClass(tracker, overflowTarget), GIStaticSetTracker::Class::Mover);

    GPUScene shutdownCheck(ctx.Device.get());
    ASSERT_TRUE(shutdownCheck.Initialize(64u, 16u));
    EXPECT_FALSE(shutdownCheck.IsChangedSlotLogEnabled());
    EXPECT_EQ(GPUSceneTestAccess::ChangedSlotLogCapacity(shutdownCheck), 0u);
    shutdownCheck.EnableChangedSlotLog();
    EXPECT_GE(GPUSceneTestAccess::ChangedSlotLogCapacity(shutdownCheck), GPUScene::kChangedSlotLogRetention);
    shutdownCheck.Shutdown();
    EXPECT_FALSE(shutdownCheck.IsChangedSlotLogEnabled());
    EXPECT_EQ(GPUSceneTestAccess::ChangedSlotLogCapacity(shutdownCheck), 0u);
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// Teleporting a static instance whose old and new spheres do not overlap emits two separate boxes
// rather than one giant union covering the empty space between them.
TEST(GIStaticSetAndTraceScene, TeleportEmitsTwoDisjointChangeBoxes)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    GPUScene& scene = *ctx.Services->GetGPUScene();
    scene.EnableChangedSlotLog();
    GIStaticSetTracker tracker;

    const uint32_t propSlot = scene.AddInstance(MakePositionedInstance(0u, 0u, Vector3{0.0f, 1.0f, 0.0f}, 1.0f));
    scene.BeginFrame();
    tracker.Update(0u, scene, 1.0f);
    ASSERT_EQ(TrackerAccess::GetSlotClass(tracker, propSlot), GIStaticSetTracker::Class::Static);

    // Teleport 1 km along +X (spheres at x=0 and x=1000 with r=1 do not overlap).
    scene.UpdateInstance(propSlot, MakePositionedInstance(0u, 0u, Vector3{1000.0f, 1.0f, 0.0f}, 1.0f));
    scene.BeginFrame();
    tracker.Update(1u, scene, 1.0f);

    EXPECT_EQ(TrackerAccess::FrameChangeBoxCount(tracker), 2u)
        << "disjoint teleport must emit separate old and new change boxes";
    EXPECT_TRUE(TrackerAccess::PointInsideNewerBox(tracker, WorldPosition{0.0, 1.0, 0.0}, 0u));
    EXPECT_TRUE(TrackerAccess::PointInsideNewerBox(tracker, WorldPosition{1000.0, 1.0, 0.0}, 0u));
    EXPECT_FALSE(TrackerAccess::PointInsideNewerBox(tracker, WorldPosition{500.0, 1.0, 0.0}, 0u))
        << "midpoint between disjoint teleport endpoints must not be staled";
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

TEST(GIStaticSetAndTraceScene, OverflowCapsAt64Bumps32mGridAndEvictsAfter256Frames)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    GPUScene& scene = *ctx.Services->GetGPUScene();
    scene.EnableChangedSlotLog();
    GIStaticSetTracker tracker;

    // Baseline frame 0 on empty scene.
    tracker.Update(0u, scene, 1.0f);
    EXPECT_EQ(TrackerAccess::TotalChangeBoxesEmitted(tracker), 0u);

    // Add 80 static instances simultaneously on frame 1 -> capped at 64 boxes, remaining 16 bump 32 m grid.
    constexpr uint32_t kBatchCount = 80u;
    for (uint32_t i = 0u; i < kBatchCount; ++i)
    {
        const float x = static_cast<float>(i) * 40.0f;  // each instance sits in its own 32 m cell
        scene.AddInstance(MakePositionedInstance(0u, 0u, Vector3{x, 0.0f, 0.0f}, 2.0f));
    }
    tracker.Update(1u, scene, 1.0f);
    EXPECT_EQ(TrackerAccess::FrameChangeBoxCount(tracker), GIStaticSetTracker::kMaxChangeBoxesPerFrame);
    EXPECT_EQ(tracker.RetainedChangeBoxCount(), GIStaticSetTracker::kMaxChangeBoxesPerFrame);
    EXPECT_EQ(TrackerAccess::StreamingGridBumps(tracker), kBatchCount - GIStaticSetTracker::kMaxChangeBoxesPerFrame);

    // Instance 70 overflowed into the 32 m generation grid.
    const WorldPosition overflowPos{70.0 * 40.0, 0.0, 0.0};
    const uint32_t genAfterOverflow = TrackerAccess::GetCellGeneration(tracker, overflowPos);
    EXPECT_GT(genAfterOverflow, 0u);
    EXPECT_TRUE(TrackerAccess::IsRegionStale(tracker, overflowPos, 0u));
    EXPECT_FALSE(TrackerAccess::IsRegionStale(tracker, overflowPos, genAfterOverflow));

    // Terrain height-page arrival hook bumps all 32 m cells spanned by the page.
    const WorldPosition pageCorner{200.0, 0.0, 200.0};
    const uint32_t genBeforePage = TrackerAccess::GetCellGeneration(tracker, pageCorner);
    TrackerAccess::OnHeightPageArrived(
        tracker, GIChangeBox{WorldPosition{192.0, -4.0, 192.0}, WorldPosition{255.0, 20.0, 255.0}, 1u});
    EXPECT_GT(TrackerAccess::GetCellGeneration(tracker, pageCorner), genBeforePage);
    EXPECT_TRUE(TrackerAccess::IsRegionStale(tracker, pageCorner, genBeforePage));

    // 256-frame retention ring: at frame 1 + 255 = 256, boxes are still retained; at 1 + 256 = 257, evicted.
    tracker.Update(256u, scene, 1.0f);
    EXPECT_EQ(tracker.RetainedChangeBoxCount(), GIStaticSetTracker::kMaxChangeBoxesPerFrame);

    tracker.Update(257u, scene, 1.0f);
    EXPECT_EQ(tracker.RetainedChangeBoxCount(), 0u);
    EXPECT_TRUE(TrackerAccess::GetRecentChangeBoxes(tracker, 0u).empty());
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// Anchor-relative matrix precision at 1,000 km, DDGITraceFrame lifecycle, and software lane parity.
TEST(GIStaticSetAndTraceScene, AnchorRelative1000KmPrecisionAndDDGITraceFrameAndSoftwareLane)
{
    // Sector (976, 0, 0) * 1024 m = 999,424 m; local x = 576.123456 m -> world x = 1,000,000.123456 m.
    const Vector3Int farSector{976, 0, 0};
    const Vector3 subMillimeterLocal{576.123456f, 1.25f, -0.375f};

    const GPUInstance originInst = MakePositionedInstance(0u, 0u, subMillimeterLocal, 2.0f, Vector3Int{0, 0, 0});
    const GPUInstance farInst = MakePositionedInstance(0u, 0u, subMillimeterLocal, 2.0f, farSector);

    // World-space composition pushes x past kMaxTracedInstanceUnits (1e6 m) and loses sub-mm precision.
    const Matrix4x4 worldFar =
        ComposeWorldModelMatrix(farInst.transform, farInst.sectorPacked[0], farInst.sectorPacked[1]);
    EXPECT_GE(std::fabs(worldFar[3][0]), kMaxTracedInstanceUnits);

    // Anchor-relative ComposeTracedInstanceMatrix with anchorSector == farSector is bit-identical to sector (0,0,0).
    Matrix4x4 originRelative{};
    Matrix4x4 farRelative{};
    ASSERT_TRUE(ComposeTracedInstanceMatrix(originInst, Vector3Int{0, 0, 0}, originRelative));
    ASSERT_TRUE(ComposeTracedInstanceMatrix(farInst, farSector, farRelative));
    EXPECT_EQ(std::memcmp(originRelative.Data(), farRelative.Data(), sizeof(float) * 16), 0)
        << "1,000 km anchor-relative matrix must be bit-identical to sector (0,0,0)";

    // Relative to world origin (0,0,0), the 1,000 km instance exceeds kMaxTracedInstanceUnits and is rejected.
    Matrix4x4 rejectedFar{};
    EXPECT_FALSE(ComposeTracedInstanceMatrix(farInst, Vector3Int{0, 0, 0}, rejectedFar));

    // Reject corrupt negative radius and NaN matrices.
    GPUInstance badRadius = originInst;
    badRadius.boundingRadius = -1.0f;
    EXPECT_FALSE(ComposeTracedInstanceMatrix(badRadius, Vector3Int{0, 0, 0}, rejectedFar));

    // DDGITraceFrame state machine: unconfirmed stage stays stale; Confirm locks sector; sector move invalidates.
    DDGITraceFrame traceFrame;
    EXPECT_TRUE(traceFrame.IsStale(Vector3Int{0, 0, 0}));
    traceFrame.Stage(farSector);
    EXPECT_TRUE(traceFrame.IsStale(farSector)) << "unconfirmed stage must remain stale";
    traceFrame.Confirm();
    EXPECT_FALSE(traceFrame.IsStale(farSector));
    EXPECT_EQ(TraceFrameAccess::ConfirmedSector(traceFrame), farSector);
    EXPECT_TRUE(traceFrame.IsStale(Vector3Int{977, 0, 0}));
    traceFrame.Reset();
    EXPECT_TRUE(traceFrame.IsStale(farSector));

    // Software lane (DDGISceneService) shares the exact anchor-relative contract + DDGITraceFrame.
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    const MeshGPUHandle meshHandle =
        ctx.Services->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, MakeLargeUnitQuadMesh(2.0f), true);
    const MeshGPUEntry* entry = ctx.Services->GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(entry, nullptr);

    ctx.Services->GetGPUScene()->AddInstance(
        MakePositionedInstance(entry->gpuMeshIndex, 0u, subMillimeterLocal, 2.0f, farSector));

    DDGISceneService swScene(ctx.Device.get(), &ctx.Services->GetMeshGPURegistry(), ctx.Services->GetGPUScene(),
                             &ctx.Services->Materials(), /*mapAtlas=*/nullptr);

    // At frameSector (0,0,0), the 1,000 km mesh is > 1e6 m away and dropped (0 participants).
    swScene.Tick(0.25f, Vector3Int{0, 0, 0});
    EXPECT_EQ(swScene.GetParticipatingInstanceCount(), 0u);
    EXPECT_FALSE(swScene.GetSceneBuffers().IsValid());
    EXPECT_EQ(swScene.GetSoftwareSceneMemoryBytes(), 0u);

    // Rebasing frameSector to farSector (976,0,0) admits the 1,000 km mesh immediately.
    swScene.Tick(0.25f, farSector);
    EXPECT_EQ(swScene.GetParticipatingInstanceCount(), 1u);
    EXPECT_TRUE(swScene.GetSceneBuffers().IsValid());
    EXPECT_GT(swScene.GetSoftwareSceneMemoryBytes(), 0u);
    EXPECT_FALSE(SwSceneAccess::GetTraceFrame(swScene).IsStale(farSector));

    // A 60 Hz sector jump with structural change must rebase immediately rather than trace a stale sector for 200 ms.
    const Vector3Int secondSector{980, 0, 0};
    ctx.Services->GetGPUScene()->AddInstance(
        MakePositionedInstance(entry->gpuMeshIndex, 0u, subMillimeterLocal, 2.0f, secondSector));
    EXPECT_TRUE(swScene.Tick(1.0f / 60.0f, secondSector));
    EXPECT_FALSE(SwSceneAccess::GetTraceFrame(swScene).IsStale(secondSector));
    EXPECT_EQ(swScene.GetParticipatingInstanceCount(), 2u);
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

TEST(GIStaticSetAndTraceScene, SixBitGITraceMasksAndCompositeRayMasks)
{
    EXPECT_EQ(kGITraceMaskStatic, 0x01u);
    EXPECT_EQ(kGITraceMaskMover, 0x02u);
    EXPECT_EQ(kGITraceMaskSkinned, 0x04u);
    EXPECT_EQ(kGITraceMaskGlass, 0x08u);
    EXPECT_EQ(kGITraceMaskFoliage, 0x10u);
    EXPECT_EQ(kGITraceMaskTerrain, 0x20u);

    EXPECT_EQ(kGIRayMaskProbe, 0x39u);
    EXPECT_EQ(kGIRayMaskGather, 0x3Fu);
    EXPECT_EQ(kGIRayMaskOpaqueShadow, 0x37u);

    GPUInstance staticInst = MakePositionedInstance(0u, 0u, Vector3{0.0f, 0.0f, 0.0f}, 1.0f);
    EXPECT_EQ(ClassifyGITraceMask(staticInst, /*isMover=*/false, /*isFoliage=*/false), kGITraceMaskStatic);
    EXPECT_EQ(ClassifyGITraceMask(staticInst, /*isMover=*/true, /*isFoliage=*/false), kGITraceMaskMover);
    EXPECT_EQ(ClassifyGITraceMask(staticInst, /*isMover=*/false, /*isFoliage=*/true), kGITraceMaskFoliage);
    EXPECT_EQ(ClassifyGITraceMask(staticInst, /*isMover=*/true, /*isFoliage=*/true), kGITraceMaskFoliage);

    GPUInstance skinnedInst = staticInst;
    skinnedInst.skinPaletteOffset = 8u;
    EXPECT_EQ(ClassifyGITraceMask(skinnedInst, /*isMover=*/true, /*isFoliage=*/true), kGITraceMaskSkinned);

    GPUInstance glassInst = staticInst;
    glassInst.flags |= kInstanceFlagTransmissive;
    EXPECT_EQ(ClassifyGITraceMask(glassInst, /*isMover=*/true, /*isFoliage=*/true), kGITraceMaskGlass);

    // Probe mask excludes Mover & Skinned, includes Static/Glass/Foliage/Terrain.
    EXPECT_EQ(kGIRayMaskProbe & kGITraceMaskMover, 0u);
    EXPECT_EQ(kGIRayMaskProbe & kGITraceMaskSkinned, 0u);
    EXPECT_NE(kGIRayMaskProbe & kGITraceMaskStatic, 0u);
    EXPECT_NE(kGIRayMaskProbe & kGITraceMaskGlass, 0u);
    EXPECT_NE(kGIRayMaskProbe & kGITraceMaskFoliage, 0u);
    EXPECT_NE(kGIRayMaskProbe & kGITraceMaskTerrain, 0u);

    // Opaque shadow mask skips Glass only.
    EXPECT_EQ(kGIRayMaskOpaqueShadow & kGITraceMaskGlass, 0u);
    EXPECT_NE(kGIRayMaskOpaqueShadow & kGITraceMaskStatic, 0u);
    EXPECT_NE(kGIRayMaskOpaqueShadow & kGITraceMaskMover, 0u);
    EXPECT_NE(kGIRayMaskOpaqueShadow & kGITraceMaskSkinned, 0u);
    EXPECT_NE(kGIRayMaskOpaqueShadow & kGITraceMaskFoliage, 0u);
    EXPECT_NE(kGIRayMaskOpaqueShadow & kGITraceMaskTerrain, 0u);
}

// Skinned transmissive meshes must retain glass mask semantics so emitter-proxy shadow rays pass through them.
TEST(GIStaticSetAndTraceScene, SkinnedGlassPassesOpaqueShadowRay)
{
    GPUInstance skinnedGlass = MakePositionedInstance(
        0u, 0u, Vector3{0.0f, 0.0f, 0.0f}, 1.0f, Vector3Int{0, 0, 0},
        kInstanceFlagCastsShadows | kInstanceFlagTransmissive, /*skinPaletteOffset=*/8u);
    const uint32_t mask = ClassifyGITraceMask(skinnedGlass, /*isMover=*/true, /*isFoliage=*/false);
    EXPECT_EQ(mask, kGITraceMaskGlass);
    EXPECT_EQ(mask & kGIRayMaskOpaqueShadow, 0u)
        << "skinned transmissive instance must not block emitter-proxy shadow rays (kGIRayMaskOpaqueShadow)";
}

// Production DDGIProbeFeature::DeclareProbePasses with a camera at 1,000 km must anchor both
// hardware viewpoint 0 and software DDGISceneService to CameraRenderOriginSector so the far mesh is traced.
TEST(GIStaticSetAndTraceScene, DeclareProbePassesAt1000KmAnchorsTlasToCameraSector)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    ASSERT_TRUE(ctx.Services->EnsureFeature<ImageBasedLightingFeature>().Initialize(ctx.Device.get()));
    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    // Camera and mesh at sector (977, 0, 0) = 1,000,448 m (> kMaxTracedInstanceUnits from world origin).
    const Vector3Int farSector{977, 0, 0};
    const double farOriginX = static_cast<double>(farSector.x) * Mathematics::kWorldSectorSize;
    const WorldPosition farCameraEye{farOriginX, 1.0, 0.0};

    const CameraId camId = ctx.Services->Views().AllocateCamera("GI1000KmCam");
    CameraData camData{};
    camData.view = Matrix4x4::Identity();
    camData.proj = Matrix4x4::Identity();
    camData.viewProj = Matrix4x4::Identity();
    SetCameraEye(camData, farCameraEye);
    ASSERT_EQ(CameraRenderOriginSector(camData), farSector);
    ctx.Services->Views().SetCameraData(camId, camData, CameraRanges{0.1f, 500.0f});

    const ViewId viewId = ctx.Services->Views().AllocateView("GI1000KmView", camId, ViewPurpose::Game);
    ctx.Services->Views().SetViewRenderLayerMask(viewId, RenderLayerMask::Default());

    const MeshGPUHandle meshHandle =
        ctx.Services->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, MakeLargeUnitQuadMesh(2.0f), true);
    const MeshGPUEntry* entry = ctx.Services->GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(entry, nullptr);

    GPUScene& scene = *ctx.Services->GetGPUScene();
    const uint32_t farSlot =
        scene.AddInstance(MakePositionedInstance(entry->gpuMeshIndex, 0u, Vector3{0.0f, 0.0f, 2.0f}, 2.0f, farSector));
    scene.BeginFrame();

    DDGIVolumeDesc volume{};
    volume.Enabled = true;
    volume.GridMinWS = Vector3{static_cast<float>(farOriginX) - 8.0f, -4.0f, -8.0f};
    volume.GridSizeWS = Vector3{16.0f, 8.0f, 16.0f};
    volume.ProbesLongAxis = 4;
    volume.RaysPerProbe = 32;
    volume.EnableFineCascade = false;

    uint64_t frameIndex = 0u;
    {
        DDGIProbeFeature hwFeature;
        ASSERT_TRUE(hwFeature.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->GetMeshGPURegistry(),
                                         &ctx.Services->Materials()));
        hwFeature.SetActiveVolume(volume);

        for (uint32_t step = 0u; step < 3u; ++step)
        {
            sceneAS->BeginFrame();
            if (auto* ts = ctx.Services->GetFeature<GITraceSceneService>(); ts && ts->IsViewpointClaimed(0u))
                ts->BeginFrame();
            ctx.RgFrame->BeginFrame(frameIndex++);
            hwFeature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 0.25f, sceneAS->BlasBecameReadyThisFrame());
            ctx.RgFrame->Execute();
            ctx.Device->WaitForIdle();
        }

        auto* traceScene = ctx.Services->GetFeature<GITraceSceneService>();
        ASSERT_NE(traceScene, nullptr);
        EXPECT_EQ(TraceSceneAccess::GetAnchorSector(*traceScene, 0u), farSector);
        EXPECT_EQ(TraceSceneAccess::GetBuiltInstanceCount(*traceScene, 0u), 1u)
            << "1,000 km mesh must be admitted into the production DDGI TLAS when anchored at camera sector";
        EXPECT_FALSE(TraceSceneAccess::GetTraceFrame(*traceScene, 0u).IsStale(farSector));

        // Trace a live ray in anchor-local coordinates against the production TLAS built by DeclareProbePasses.
        RayQueryTest::RayQueryHarness rq = RayQueryTest::CreateRayQueryHarness(
            *ctx.Device, 4u, "GI1000KmProd", "gi-1000km-prod.comp", "gi-1000km-spv");
        const std::vector<RayQueryTest::RayInputGPU> rays = {
            {Vector3{0.0f, 0.0f, 0.0f}, 0.01f, Vector3{0.0f, 0.0f, 1.0f}, 20.0f},
        };
        const std::vector<RayQueryTest::RayOutputGPU> hits =
            RayQueryTest::TraceRays(*ctx.Device, rq, traceScene->GetTlasSlot(0u), rays, "GI1000KmProd.Set");
        RayQueryTest::DestroyRayQueryHarness(*ctx.Device, rq);
        ASSERT_EQ(hits.size(), 1u);
        EXPECT_EQ(hits[0].Hit, 1u);
        EXPECT_EQ(hits[0].CustomIndex, farSlot);
        EXPECT_NEAR(hits[0].HitT, 2.0f, 1.0e-3f);
    }

    // Software lane (sceneAS = nullptr) must also anchor at farSector and admit the 1,000 km mesh.
    {
        DDGIProbeFeature swFeature;
        ASSERT_TRUE(swFeature.Initialize(ctx.Device.get(), /*sceneAS=*/nullptr, &scene,
                                         &ctx.Services->GetMeshGPURegistry(), &ctx.Services->Materials()));
        swFeature.SetActiveVolume(volume);
        ctx.RgFrame->BeginFrame(frameIndex++);
        swFeature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 0.25f, false);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
        EXPECT_GT(swFeature.GetSoftwareSceneMemoryBytes(), 0u)
            << "software lane must admit the 1,000 km mesh when anchored at camera sector";
    }

    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// GIStaticSetTracker change boxes inside a converged-throttled DDGI volume wake the solve immediately,
// while steady frames and changes outside the volume keep the throttle engaged.
TEST(GIStaticSetAndTraceScene, StaticChangeBoxInsideVolumeWakesConvergedDDGIThrottle)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    ASSERT_TRUE(ctx.Services->EnsureFeature<ImageBasedLightingFeature>().Initialize(ctx.Device.get()));
    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    const MeshGPUHandle meshHandle =
        ctx.Services->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, MakeLargeUnitQuadMesh(4.0f), true);
    const MeshGPUEntry* entry = ctx.Services->GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(entry, nullptr);

    // Volume spans 64 m across X (two 32 m generation-grid cells: [-32, 0) and [0, 32)) so a non-center
    // cell generation bump can be verified alongside box wakeups. Radius 10 m exceeds half the spacing.
    GPUScene& scene = *ctx.Services->GetGPUScene();
    const uint32_t insideSlot =
        scene.AddInstance(MakePositionedInstance(entry->gpuMeshIndex, 0u, Vector3{0.0f, 0.0f, 2.0f}, 10.0f));
    const uint32_t outsideSlot =
        scene.AddInstance(MakePositionedInstance(entry->gpuMeshIndex, 0u, Vector3{200.0f, 0.0f, 0.0f}, 10.0f));
    scene.BeginFrame();

    DDGIVolumeDesc volume{};
    volume.Enabled = true;
    volume.GridMinWS = Vector3{-32.0f, -4.0f, -16.0f};
    volume.GridSizeWS = Vector3{64.0f, 8.0f, 32.0f};
    volume.ProbesLongAxis = 4;
    volume.RaysPerProbe = 32;
    volume.EnableFineCascade = false;
    volume.ConvergedSolve = Components::DDGIConvergedSolve::Throttle;

    {
        DDGIProbeFeature feature;
        ASSERT_TRUE(feature.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->GetMeshGPURegistry(),
                                       &ctx.Services->Materials()));
        feature.SetActiveVolume(volume);

        uint64_t frameIndex = 0u;
        for (uint32_t step = 0u; step < 3u; ++step)
        {
            sceneAS->BeginFrame();
            if (auto* ts = ctx.Services->GetFeature<GITraceSceneService>(); ts && ts->IsViewpointClaimed(0u))
                ts->BeginFrame();
            ctx.RgFrame->BeginFrame(frameIndex++);
            feature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 1.0f / 60.0f, sceneAS->BlasBecameReadyThisFrame());
            ctx.RgFrame->Execute();
            ctx.Device->WaitForIdle();
        }

        auto* traceScene = ctx.Services->GetFeature<GITraceSceneService>();
        ASSERT_NE(traceScene, nullptr);
        ASSERT_TRUE(traceScene->IsViewpointClaimed(0u));
        ASSERT_EQ(TrackerAccess::GetSlotClass(traceScene->StaticSet(), insideSlot), GIStaticSetTracker::Class::Static);
        ASSERT_EQ(TrackerAccess::GetSlotClass(traceScene->StaticSet(), outsideSlot), GIStaticSetTracker::Class::Static);

        // Engage converged throttle; a steady frame with no changes keeps throttle engaged.
        DDGIProbeAccess::SetConvergedThrottle(feature, true);
        sceneAS->BeginFrame();
        traceScene->BeginFrame();
        ctx.RgFrame->BeginFrame(frameIndex++);
        feature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 1.0f / 60.0f, false);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
        EXPECT_TRUE(DDGIProbeAccess::IsConvergedThrottled(feature));

        // Static change outside the volume keeps throttle engaged.
        scene.UpdateInstance(outsideSlot,
                             MakePositionedInstance(entry->gpuMeshIndex, 0u, Vector3{201.0f, 0.0f, 0.0f}, 10.0f));
        scene.BeginFrame();
        sceneAS->BeginFrame();
        traceScene->BeginFrame();
        ctx.RgFrame->BeginFrame(frameIndex++);
        feature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 1.0f / 60.0f, false);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
        EXPECT_TRUE(DDGIProbeAccess::IsConvergedThrottled(feature));

        // Static change inside the volume wakes the converged throttle immediately.
        scene.UpdateInstance(insideSlot,
                             MakePositionedInstance(entry->gpuMeshIndex, 0u, Vector3{0.5f, 0.0f, 2.0f}, 10.0f));
        scene.BeginFrame();
        sceneAS->BeginFrame();
        traceScene->BeginFrame();
        ctx.RgFrame->BeginFrame(frameIndex++);
        feature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 1.0f / 60.0f, false);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
        EXPECT_FALSE(DDGIProbeAccess::IsConvergedThrottled(feature))
            << "a static change box intersecting the DDGI volume must wake converged throttle";

        // A 32 m generation-grid bump in a non-center cell inside the volume must also wake throttle.
        DDGIProbeAccess::SetConvergedThrottle(feature, true);
        TrackerAccess::BumpRegion(
            const_cast<GIStaticSetTracker&>(traceScene->StaticSet()),
            GIChangeBox{WorldPosition{-24.0, 0.0, 0.0}, WorldPosition{-20.0, 2.0, 2.0}, frameIndex});
        sceneAS->BeginFrame();
        traceScene->BeginFrame();
        ctx.RgFrame->BeginFrame(frameIndex++);
        feature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 1.0f / 60.0f, false);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
        EXPECT_FALSE(DDGIProbeAccess::IsConvergedThrottled(feature))
            << "a generation-grid bump in any 32 m cell overlapping the volume must wake converged throttle";
    }

    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// Live ray-query test for 2-viewpoint TLAS aliasing/splitting, 1,000 km precision at sector (977, 0, 0),
// 6-bit hardware GI instance masks exercised by a masked ray-query test shader, and Shutdown teardown.
TEST(GIStaticSetAndTraceScene, LiveGpuTwoViewpointAnchorRelativeTlasAndSixBitMasks)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    const MeshGPUHandle meshHandle =
        ctx.Services->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, MakeLargeUnitQuadMesh(2.0f), true);
    const MeshGPUEntry* entry = ctx.Services->GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(entry, nullptr);
    const uint32_t meshIdx = entry->gpuMeshIndex;

    Material* opaqueMat =
        ctx.Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakePbrMaterialDoc("GIOpaque"));
    Material* foliageMat = ctx.Services->Materials().RegisterMaterialFromDocument(
        GUID::Generate(), MakePbrMaterialDoc("GIFoliage", MaterialAlphaMode::Mask));
    ASSERT_NE(opaqueMat, nullptr);
    ASSERT_NE(foliageMat, nullptr);

    GPUScene& scene = *ctx.Services->GetGPUScene();
    const Vector3Int originSector{0, 0, 0};
    // Sector (977, 0, 0) * 1024 m = 1,000,448 m (> kMaxTracedInstanceUnits from origin).
    const Vector3Int farSector{977, 0, 0};

    // Place 5 instances along +Z at distinct depths: Static (z=2), Glass (z=4),
    // far Static at sector (977,0,0) (local z=2), Mover (z=1.2->1.0), and Foliage (z=3).
    const uint32_t staticSlot = scene.AddInstance(
        MakePositionedInstance(meshIdx, opaqueMat->GetGpuSceneMaterialIndex(), Vector3{0, 0, 2.0f}, 2.0f, originSector));
    const uint32_t glassSlot = scene.AddInstance(MakePositionedInstance(
        meshIdx, opaqueMat->GetGpuSceneMaterialIndex(), Vector3{0, 0, 4.0f}, 2.0f, originSector,
        kInstanceFlagCastsShadows | kInstanceFlagTransmissive));
    const uint32_t farStaticSlot = scene.AddInstance(
        MakePositionedInstance(meshIdx, opaqueMat->GetGpuSceneMaterialIndex(), Vector3{0, 0, 2.0f}, 2.0f, farSector));
    const uint32_t moverSlot = scene.AddInstance(
        MakePositionedInstance(meshIdx, opaqueMat->GetGpuSceneMaterialIndex(), Vector3{0, 0, 1.2f}, 2.0f, originSector));
    const uint32_t foliageSlot = scene.AddInstance(
        MakePositionedInstance(meshIdx, foliageMat->GetGpuSceneMaterialIndex(), Vector3{0, 0, 3.0f}, 2.0f, originSector));

    auto& traceScene = ctx.Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "GI.Test.View0"));

    // Baseline frame 0: establish static set, sweep & build static BLAS.
    uint64_t frameIndex = 0u;
    for (uint32_t step = 0u; step < 3u; ++step)
    {
        sceneAS->BeginFrame();
        traceScene.BeginFrame(1.0f);
        ctx.RgFrame->BeginFrame(frameIndex++);
        GITraceSceneService::ViewpointTickDesc vp0{};
        vp0.ViewpointIndex = 0u;
        vp0.AnchorSector = originSector;
        vp0.AnyBlasBecameReady = sceneAS->BlasBecameReadyThisFrame();
        vp0.Instances = scene.GetInstances();
        traceScene.TickViewpoint(*ctx.RgFrame, vp0);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
    }
    ASSERT_TRUE(sceneAS->IsBlasReady(meshIdx));

    // Move slot 3 so GIStaticSetTracker classifies it as Class::Mover (mask 0x02).
    scene.UpdateInstance(moverSlot, MakePositionedInstance(meshIdx, opaqueMat->GetGpuSceneMaterialIndex(),
                                                           Vector3{0, 0, 1.0f}, 2.0f, originSector));
    scene.BeginFrame();
    traceScene.BeginFrame(1.0f);
    ASSERT_EQ(TrackerAccess::GetSlotClass(traceScene.StaticSet(), moverSlot), GIStaticSetTracker::Class::Mover);
    ASSERT_TRUE(traceScene.StaticSet().IsFoliageMaterial(foliageMat->GetGpuSceneMaterialIndex()));

    // Verify Viewpoint 1 aliases Viewpoint 0 when both share originSector.
    sceneAS->BeginFrame();
    traceScene.BeginFrame(1.0f);
    ctx.RgFrame->BeginFrame(frameIndex++);
    {
        GITraceSceneService::ViewpointTickDesc vp0{};
        vp0.ViewpointIndex = 0u;
        vp0.AnchorSector = originSector;
        vp0.Instances = scene.GetInstances();
        ASSERT_TRUE(traceScene.TickViewpoint(*ctx.RgFrame, vp0));

        GITraceSceneService::ViewpointTickDesc vp1Alias{};
        vp1Alias.ViewpointIndex = 1u;
        vp1Alias.AnchorSector = originSector;
        vp1Alias.Instances = scene.GetInstances();
        ASSERT_TRUE(traceScene.TickViewpoint(*ctx.RgFrame, vp1Alias));
        EXPECT_TRUE(TraceSceneAccess::IsViewpointAliasingPrimary(traceScene, 1u));
        EXPECT_EQ(traceScene.GetTlasSlot(1u), traceScene.GetTlasSlot(0u));
    }
    ctx.RgFrame->Execute();
    ctx.Device->WaitForIdle();

    // Move Viewpoint 1 to farSector (977, 0, 0) -> splits off its own independent TLAS slot.
    sceneAS->BeginFrame();
    traceScene.BeginFrame(1.0f);
    ctx.RgFrame->BeginFrame(frameIndex++);
    {
        GITraceSceneService::ViewpointTickDesc vp0{};
        vp0.ViewpointIndex = 0u;
        vp0.AnchorSector = originSector;
        vp0.Instances = scene.GetInstances();
        ASSERT_TRUE(traceScene.TickViewpoint(*ctx.RgFrame, vp0));

        GITraceSceneService::ViewpointTickDesc vp1Far{};
        vp1Far.ViewpointIndex = 1u;
        vp1Far.AnchorSector = farSector;
        vp1Far.Instances = scene.GetInstances();
        ASSERT_TRUE(traceScene.TickViewpoint(*ctx.RgFrame, vp1Far));
        EXPECT_FALSE(TraceSceneAccess::IsViewpointAliasingPrimary(traceScene, 1u));
        EXPECT_NE(traceScene.GetTlasSlot(1u), traceScene.GetTlasSlot(0u));
    }
    ctx.RgFrame->Execute();
    ctx.Device->WaitForIdle();

    // Confirm both trace frames on the next quiet tick.
    sceneAS->BeginFrame();
    traceScene.BeginFrame(1.0f);
    ctx.RgFrame->BeginFrame(frameIndex++);
    {
        GITraceSceneService::ViewpointTickDesc vp0{};
        vp0.ViewpointIndex = 0u;
        vp0.AnchorSector = originSector;
        vp0.Instances = scene.GetInstances();
        ASSERT_TRUE(traceScene.TickViewpoint(*ctx.RgFrame, vp0));

        GITraceSceneService::ViewpointTickDesc vp1Far{};
        vp1Far.ViewpointIndex = 1u;
        vp1Far.AnchorSector = farSector;
        vp1Far.Instances = scene.GetInstances();
        ASSERT_TRUE(traceScene.TickViewpoint(*ctx.RgFrame, vp1Far));
    }
    ctx.RgFrame->Execute();
    ctx.Device->WaitForIdle();

    EXPECT_FALSE(TraceSceneAccess::GetTraceFrame(traceScene, 0u).IsStale(originSector));
    EXPECT_FALSE(TraceSceneAccess::GetTraceFrame(traceScene, 1u).IsStale(farSector));
    EXPECT_EQ(TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u), 4u)
        << "origin viewpoint admits the 4 origin-sector instances and excludes the 1,000 km instance";
    EXPECT_EQ(TraceSceneAccess::GetBuiltInstanceCount(traceScene, 1u), 1u)
        << "1,000 km viewpoint admits the far-sector instance and excludes the origin instances";

    // Trace test rays through RayQueryTestHarness with explicit per-ray cull masks verifying
    // the 6-bit instance mask bits written into the TLAS (production ddgi_hit_shade.glsl reads
    // GE_GI_RAY_MASK_OPAQUE_SHADOW today; ddgi_trace_hw.comp and ddgi_classify.comp still trace 0xFFu).
    {
        RayQueryTest::RayQueryHarness rq = RayQueryTest::CreateMaskedRayQueryHarness(
            *ctx.Device, 8u, "GITraceScene.MaskedRayQuery", "gi-trace-masked-rayquery.comp", "gi-trace-spv");
        struct ScopedHarnessCleanup
        {
            IDevice* Dev;
            RayQueryTest::RayQueryHarness* Harness;
            ~ScopedHarnessCleanup() { RayQueryTest::DestroyRayQueryHarness(*Dev, *Harness); }
        } rqCleanup{ctx.Device.get(), &rq};

        const std::vector<RayQueryTest::MaskedRayInputGPU> vp0Rays = {
            // Test ray 0: kGIRayMaskGather (0x3F) from z=0 hits Mover (0x02) at z=1.0.
            {Vector3{0.0f, 0.0f, 0.0f}, 0.01f, Vector3{0.0f, 0.0f, 1.0f}, 20.0f, kGIRayMaskGather},
            // Test ray 1: kGIRayMaskProbe (0x39) from z=0 skips Mover (0x02) and hits Static (0x01) at z=2.0.
            {Vector3{0.0f, 0.0f, 0.0f}, 0.01f, Vector3{0.0f, 0.0f, 1.0f}, 20.0f, kGIRayMaskProbe},
            // Test ray 2: kGIRayMaskProbe (0x39) from z=2.5 hits Foliage (0x10) at z=3.0.
            {Vector3{0.0f, 0.0f, 2.5f}, 0.01f, Vector3{0.0f, 0.0f, 1.0f}, 20.0f, kGIRayMaskProbe},
            // Test ray 3: kGIRayMaskOpaqueShadow (0x37) from z=3.5 passes through Glass (0x08) at z=4.0.
            {Vector3{0.0f, 0.0f, 3.5f}, 0.01f, Vector3{0.0f, 0.0f, 1.0f}, 20.0f, kGIRayMaskOpaqueShadow},
            // Test ray 4: kGIRayMaskProbe (0x39) from z=3.5 hits Glass (0x08) at z=4.0.
            {Vector3{0.0f, 0.0f, 3.5f}, 0.01f, Vector3{0.0f, 0.0f, 1.0f}, 20.0f, kGIRayMaskProbe},
        };
        const std::vector<RayQueryTest::RayOutputGPU> vp0Out =
            RayQueryTest::TraceMaskedRays(*ctx.Device, rq, traceScene.GetTlasSlot(0u), vp0Rays, "GITraceScene.VP0.Set");
        ASSERT_EQ(vp0Out.size(), 5u);

        EXPECT_EQ(vp0Out[0].Hit, 1u);
        EXPECT_EQ(vp0Out[0].CustomIndex, moverSlot);
        EXPECT_NEAR(vp0Out[0].HitT, 1.0f, 1.0e-3f);

        EXPECT_EQ(vp0Out[1].Hit, 1u);
        EXPECT_EQ(vp0Out[1].CustomIndex, staticSlot);
        EXPECT_NEAR(vp0Out[1].HitT, 2.0f, 1.0e-3f);

        EXPECT_EQ(vp0Out[2].Hit, 1u);
        EXPECT_EQ(vp0Out[2].CustomIndex, foliageSlot);
        EXPECT_NEAR(vp0Out[2].HitT, 0.5f, 1.0e-3f);

        EXPECT_EQ(vp0Out[3].Hit, 0u) << "opaque shadow mask (0x37) must pass through glass (0x08)";

        EXPECT_EQ(vp0Out[4].Hit, 1u);
        EXPECT_EQ(vp0Out[4].CustomIndex, glassSlot);
        EXPECT_NEAR(vp0Out[4].HitT, 0.5f, 1.0e-3f);

        // Trace Viewpoint 1 (1,000 km anchor): hits farStaticSlot at exact anchor-local t = 2.0.
        const std::vector<RayQueryTest::MaskedRayInputGPU> vp1Rays = {
            {Vector3{0.0f, 0.0f, 0.0f}, 0.01f, Vector3{0.0f, 0.0f, 1.0f}, 20.0f, kGIRayMaskProbe},
        };
        const std::vector<RayQueryTest::RayOutputGPU> vp1Out =
            RayQueryTest::TraceMaskedRays(*ctx.Device, rq, traceScene.GetTlasSlot(1u), vp1Rays, "GITraceScene.VP1.Set");
        ASSERT_EQ(vp1Out.size(), 1u);
        EXPECT_EQ(vp1Out[0].Hit, 1u);
        EXPECT_EQ(vp1Out[0].CustomIndex, farStaticSlot);
        EXPECT_NEAR(vp1Out[0].HitT, 2.0f, 1.0e-4f);
    }

    // Clean teardown releases both TLAS channels cleanly (0 TLAS bytes remaining).
    traceScene.Shutdown();
    EXPECT_FALSE(traceScene.IsViewpointClaimed(0u));
    EXPECT_FALSE(traceScene.IsViewpointClaimed(1u));
    EXPECT_EQ(sceneAS->GetBackend()->GetTotalTlasMemoryBytes(), 0u);
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

TEST(GIStaticSetAndTraceScene, RaySceneMemoryDiagnosticsReportsBytesAndDropsToZeroOnPurge)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    IAccelerationStructureBackend* backend = sceneAS->GetBackend();
    ASSERT_NE(backend, nullptr);

    const MeshGPUHandle meshHandle =
        ctx.Services->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, MakeLargeUnitQuadMesh(2.0f), true);
    const MeshGPUEntry* entry = ctx.Services->GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(entry, nullptr);

    GPUScene& scene = *ctx.Services->GetGPUScene();
    const uint32_t instSlot =
        scene.AddInstance(MakePositionedInstance(entry->gpuMeshIndex, 0u, Vector3{0, 0, 2.0f}, 2.0f));

    auto& traceScene = ctx.Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "GI.MemDiag"));

    uint64_t frameIndex = 0u;
    for (uint32_t step = 0u; step < 3u; ++step)
    {
        sceneAS->BeginFrame();
        traceScene.BeginFrame(1.0f);
        ctx.RgFrame->BeginFrame(frameIndex++);
        GITraceSceneService::ViewpointTickDesc vp0{};
        vp0.ViewpointIndex = 0u;
        vp0.AnchorSector = Vector3Int{0, 0, 0};
        vp0.AnyBlasBecameReady = sceneAS->BlasBecameReadyThisFrame();
        vp0.Instances = scene.GetInstances();
        traceScene.TickViewpoint(*ctx.RgFrame, vp0);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
    }
    ASSERT_TRUE(sceneAS->IsBlasReady(entry->gpuMeshIndex));
    ASSERT_TRUE(sceneAS->PublishMeshGeometry().IsValid());

    const SceneAccelerationStructureService::RaySceneMemoryStats activeStats = sceneAS->GetMemoryStats();
    EXPECT_GT(activeStats.BlasPoolBytes, 0u);
    EXPECT_EQ(activeStats.LiveBlasCount, 1u);
    EXPECT_GT(activeStats.TlasBytes, 0u);
    EXPECT_GT(activeStats.BuildScratchBytes, 0u);
    EXPECT_GT(activeStats.MeshGeometryTableBytes, 0u);
    EXPECT_EQ(activeStats.TlasBytes, backend->GetTotalTlasMemoryBytes());
    EXPECT_EQ(activeStats.BuildScratchBytes, backend->GetBuildScratchMemoryBytes());

    // Software scene memory diagnostics: non-zero when built, drops to 0 when emptied.
    DDGISceneService swScene(ctx.Device.get(), &ctx.Services->GetMeshGPURegistry(), &scene,
                             &ctx.Services->Materials(), /*mapAtlas=*/nullptr);
    swScene.Tick(0.25f, Vector3Int{0, 0, 0});
    ASSERT_TRUE(swScene.GetSceneBuffers().IsValid());
    EXPECT_GT(swScene.GetSoftwareSceneMemoryBytes(), 0u);

    scene.RemoveInstance(instSlot);
    scene.BeginFrame();
    swScene.Tick(0.25f, Vector3Int{0, 0, 0});
    EXPECT_EQ(swScene.GetSoftwareSceneMemoryBytes(), 0u);

    // Release TLAS channel -> TlasBytes drops to 0 immediately.
    traceScene.ReleaseViewpoint(0u);
    EXPECT_EQ(backend->GetTotalTlasMemoryBytes(), 0u);
    EXPECT_EQ(sceneAS->GetMemoryStats().TlasBytes, 0u);

    // Advance unclaimed frames past the purge threshold (900 frames) -> BLAS, scratch, and mesh table drop to 0.
    for (uint32_t f = 0u; f < 905u; ++f)
        sceneAS->BeginFrame();

    const SceneAccelerationStructureService::RaySceneMemoryStats purgedStats = sceneAS->GetMemoryStats();
    EXPECT_EQ(purgedStats.BlasPoolBytes, 0u);
    EXPECT_EQ(purgedStats.LiveBlasCount, 0u);
    EXPECT_EQ(purgedStats.TlasBytes, 0u);
    EXPECT_EQ(purgedStats.BuildScratchBytes, 0u);
    EXPECT_EQ(purgedStats.MeshGeometryTableBytes, 0u);
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

TEST(GIStaticSetAndTraceScene, OnDeviceRebuiltResetsStateAndPreservesChannelOwnership)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    const MeshGPUHandle meshHandle =
        ctx.Services->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, MakeLargeUnitQuadMesh(2.0f), true);
    const MeshGPUEntry* entry = ctx.Services->GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(entry, nullptr);

    GPUScene& scene = *ctx.Services->GetGPUScene();
    const Vector3Int originSector{0, 0, 0};
    const Vector3Int farSector{977, 0, 0};
    scene.AddInstance(MakePositionedInstance(entry->gpuMeshIndex, 0u, Vector3{0, 0, 2.0f}, 2.0f, originSector));
    scene.AddInstance(MakePositionedInstance(entry->gpuMeshIndex, 0u, Vector3{0, 0, 2.0f}, 2.0f, farSector));

    auto& traceScene = ctx.Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "GI.Rebuild.View0"));

    uint64_t frameIndex = 0u;
    for (uint32_t step = 0u; step < 3u; ++step)
    {
        sceneAS->BeginFrame();
        traceScene.BeginFrame(1.0f);
        ctx.RgFrame->BeginFrame(frameIndex++);
        GITraceSceneService::ViewpointTickDesc vp0{};
        vp0.ViewpointIndex = 0u;
        vp0.AnchorSector = originSector;
        vp0.Instances = scene.GetInstances();
        traceScene.TickViewpoint(*ctx.RgFrame, vp0);

        GITraceSceneService::ViewpointTickDesc vp1{};
        vp1.ViewpointIndex = 1u;
        vp1.AnchorSector = originSector;
        vp1.Instances = scene.GetInstances();
        traceScene.TickViewpoint(*ctx.RgFrame, vp1);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
    }
    ASSERT_TRUE(TraceSceneAccess::IsViewpointAliasingPrimary(traceScene, 1u));
    ASSERT_FALSE(TraceSceneAccess::GetTraceFrame(traceScene, 0u).IsStale(originSector));

    // OnDeviceRebuilt clears confirmation, alias flags, and HasAnchorSector without leaking TLAS slots.
    traceScene.OnDeviceRebuilt(ctx.Device.get());
    EXPECT_TRUE(TraceSceneAccess::GetTraceFrame(traceScene, 0u).IsStale(originSector));
    EXPECT_FALSE(TraceSceneAccess::IsViewpointAliasingPrimary(traceScene, 1u));
    EXPECT_EQ(TraceSceneAccess::GetRetiredStagingBufferCount(traceScene, 0u), 0u);
    EXPECT_EQ(TraceSceneAccess::GetRetiredStagingBufferCount(traceScene, 1u), 0u);

    // Viewpoint 1 ticking before Viewpoint 0 after rebuild must not alias an unanchored Viewpoint 0.
    traceScene.BeginFrame(1.0f);
    ctx.RgFrame->BeginFrame(frameIndex++);
    {
        GITraceSceneService::ViewpointTickDesc vp1{};
        vp1.ViewpointIndex = 1u;
        vp1.AnchorSector = originSector;
        vp1.Instances = scene.GetInstances();
        ASSERT_TRUE(traceScene.TickViewpoint(*ctx.RgFrame, vp1));
        EXPECT_FALSE(TraceSceneAccess::IsViewpointAliasingPrimary(traceScene, 1u));
    }
    ctx.RgFrame->Execute();
    ctx.Device->WaitForIdle();

    traceScene.Shutdown();
    EXPECT_EQ(sceneAS->GetBackend()->GetTotalTlasMemoryBytes(), 0u);
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

TEST(GIStaticSetAndTraceScene, ViewpointReAliasAndReleaseRetireStagingBuffersSafely)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    const MeshGPUHandle meshHandle =
        ctx.Services->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, MakeLargeUnitQuadMesh(2.0f), true);
    const MeshGPUEntry* entry = ctx.Services->GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(entry, nullptr);

    GPUScene& scene = *ctx.Services->GetGPUScene();
    const Vector3Int originSector{0, 0, 0};
    const Vector3Int farSector{977, 0, 0};
    scene.AddInstance(MakePositionedInstance(entry->gpuMeshIndex, 0u, Vector3{0, 0, 2.0f}, 2.0f, originSector));
    scene.AddInstance(MakePositionedInstance(entry->gpuMeshIndex, 0u, Vector3{0, 0, 2.0f}, 2.0f, farSector));

    auto& traceScene = ctx.Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "GI.Retire.View0"));

    uint64_t frameIndex = 0u;
    for (uint32_t step = 0u; step < 3u; ++step)
    {
        sceneAS->BeginFrame();
        traceScene.BeginFrame(1.0f);
        ctx.RgFrame->BeginFrame(frameIndex++);
        GITraceSceneService::ViewpointTickDesc vp0{};
        vp0.ViewpointIndex = 0u;
        vp0.AnchorSector = originSector;
        vp0.Instances = scene.GetInstances();
        traceScene.TickViewpoint(*ctx.RgFrame, vp0);

        GITraceSceneService::ViewpointTickDesc vp1{};
        vp1.ViewpointIndex = 1u;
        vp1.AnchorSector = farSector;
        vp1.Instances = scene.GetInstances();
        traceScene.TickViewpoint(*ctx.RgFrame, vp1);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
    }
    ASSERT_FALSE(TraceSceneAccess::IsViewpointAliasingPrimary(traceScene, 1u));
    const TlasSlotHandle vp1OwnedSlot = traceScene.GetTlasSlot(1u);
    ASSERT_TRUE(vp1OwnedSlot.IsValid());
    ASSERT_NE(vp1OwnedSlot, traceScene.GetTlasSlot(0u));

    // Drain any staging buffer retired during initial BLAS warmup so the re-alias retirement is isolated.
    for (uint32_t f = 0u; f < IDevice::kMaxSupportedFramesInFlight + 2u; ++f)
        traceScene.BeginFrame(1.0f);
    ASSERT_EQ(TraceSceneAccess::GetRetiredStagingBufferCount(traceScene, 1u), 0u);

    // Re-aliasing Viewpoint 1 back to originSector retires its staging buffer rather than destroying it immediately.
    sceneAS->BeginFrame();
    traceScene.BeginFrame(1.0f);
    ctx.RgFrame->BeginFrame(frameIndex++);
    {
        GITraceSceneService::ViewpointTickDesc vp1Alias{};
        vp1Alias.ViewpointIndex = 1u;
        vp1Alias.AnchorSector = originSector;
        vp1Alias.Instances = scene.GetInstances();
        ASSERT_TRUE(traceScene.TickViewpoint(*ctx.RgFrame, vp1Alias));
        EXPECT_TRUE(TraceSceneAccess::IsViewpointAliasingPrimary(traceScene, 1u));
        EXPECT_EQ(TraceSceneAccess::GetRetiredStagingBufferCount(traceScene, 1u), 1u);
    }
    ctx.RgFrame->Execute();
    ctx.Device->WaitForIdle();

    // Driving BeginFrame + TickViewpoint together must advance the retirement clock once per frame,
    // retaining Viewpoint 1's retired staging buffer across the full in-flight window.
    for (uint32_t f = 0u; f < IDevice::kMaxSupportedFramesInFlight; ++f)
        AdvanceFrameWithPrimaryTick(ctx, *sceneAS, traceScene, scene, originSector, frameIndex);
    EXPECT_EQ(TraceSceneAccess::GetRetiredStagingBufferCount(traceScene, 1u), 1u);

    // Advancing 2 more frames crosses the kMaxSupportedFramesInFlight + 1 margin and drains the buffer.
    AdvanceFrameWithPrimaryTick(ctx, *sceneAS, traceScene, scene, originSector, frameIndex);
    AdvanceFrameWithPrimaryTick(ctx, *sceneAS, traceScene, scene, originSector, frameIndex);
    EXPECT_EQ(TraceSceneAccess::GetRetiredStagingBufferCount(traceScene, 1u), 0u);

    // Splitting Viewpoint 1 back to farSector must reuse its kept TLAS slot instead of burning a new slot index.
    sceneAS->BeginFrame();
    traceScene.BeginFrame(1.0f);
    ctx.RgFrame->BeginFrame(frameIndex++);
    {
        GITraceSceneService::ViewpointTickDesc vp1SplitAgain{};
        vp1SplitAgain.ViewpointIndex = 1u;
        vp1SplitAgain.AnchorSector = farSector;
        vp1SplitAgain.Instances = scene.GetInstances();
        ASSERT_TRUE(traceScene.TickViewpoint(*ctx.RgFrame, vp1SplitAgain));
        EXPECT_FALSE(TraceSceneAccess::IsViewpointAliasingPrimary(traceScene, 1u));
        EXPECT_EQ(traceScene.GetTlasSlot(1u), vp1OwnedSlot)
            << "re-splitting Viewpoint 1 must reuse its kept TLAS slot instead of burning a new one";
    }
    ctx.RgFrame->Execute();
    ctx.Device->WaitForIdle();

    // ReleaseViewpoint(0) likewise retires Viewpoint 0's staging buffer until BeginFrame drains it.
    ASSERT_EQ(TraceSceneAccess::GetRetiredStagingBufferCount(traceScene, 0u), 0u);
    traceScene.ReleaseViewpoint(0u);
    EXPECT_EQ(TraceSceneAccess::GetRetiredStagingBufferCount(traceScene, 0u), 1u);
    for (uint32_t f = 0u; f < IDevice::kMaxSupportedFramesInFlight + 2u; ++f)
        traceScene.BeginFrame(1.0f);
    EXPECT_EQ(TraceSceneAccess::GetRetiredStagingBufferCount(traceScene, 0u), 0u);

    traceScene.Shutdown();
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

TEST(GIStaticSetAndTraceScene, ChangeBoxIntersectsSegmentEdgeCases)
{
    const GIChangeBox unitBox{WorldPosition{-1.0, -1.0, -1.0}, WorldPosition{1.0, 1.0, 1.0}, 1u};

    // Zero-length segments (inside and outside).
    EXPECT_TRUE(TrackerAccess::IntersectsSegment(unitBox, WorldPosition{0.0, 0.0, 0.0}, WorldPosition{0.0, 0.0, 0.0}));
    EXPECT_FALSE(TrackerAccess::IntersectsSegment(unitBox, WorldPosition{2.0, 0.0, 0.0}, WorldPosition{2.0, 0.0, 0.0}));

    // Axis-parallel segments inside and outside the slab.
    EXPECT_TRUE(TrackerAccess::IntersectsSegment(unitBox, WorldPosition{-5.0, 0.5, -0.5}, WorldPosition{5.0, 0.5, -0.5}));
    EXPECT_FALSE(TrackerAccess::IntersectsSegment(unitBox, WorldPosition{-5.0, 1.5, 0.0}, WorldPosition{5.0, 1.5, 0.0}));
    EXPECT_TRUE(TrackerAccess::IntersectsSegment(unitBox, WorldPosition{0.0, -4.0, 0.0}, WorldPosition{0.0, 4.0, 0.0}));
    EXPECT_FALSE(TrackerAccess::IntersectsSegment(unitBox, WorldPosition{0.0, 0.0, -5.0}, WorldPosition{0.0, 0.0, -2.0}));

    // Cross-sector segment at 1,000 km preserves exact double-precision intersection.
    const GIChangeBox farBox{WorldPosition{1000511.0, -1.0, -1.0}, WorldPosition{1000513.0, 1.0, 1.0}, 1u};
    EXPECT_TRUE(TrackerAccess::IntersectsSegment(farBox, WorldPosition{1000000.0, 0.0, 0.0}, WorldPosition{1001024.0, 0.0, 0.0}));
    EXPECT_FALSE(TrackerAccess::IntersectsSegment(farBox, WorldPosition{1000000.0, 5.0, 0.0}, WorldPosition{1001024.0, 5.0, 0.0}));

    // NaN / infinite endpoints and inverted boxes are rejected cleanly.
    const double nanVal = std::numeric_limits<double>::quiet_NaN();
    const double infVal = std::numeric_limits<double>::infinity();
    EXPECT_FALSE(TrackerAccess::IntersectsSegment(unitBox, WorldPosition{nanVal, 0.0, 0.0}, WorldPosition{0.0, 0.0, 0.0}));
    EXPECT_FALSE(TrackerAccess::IntersectsSegment(unitBox, WorldPosition{0.0, 0.0, 0.0}, WorldPosition{infVal, 0.0, 0.0}));

    const GIChangeBox nanBox{WorldPosition{nanVal, -1.0, -1.0}, WorldPosition{1.0, 1.0, 1.0}, 1u};
    EXPECT_FALSE(TrackerAccess::IntersectsSegment(nanBox, WorldPosition{-2.0, 0.0, 0.0}, WorldPosition{2.0, 0.0, 0.0}));

    const GIChangeBox invertedBox{WorldPosition{2.0, -1.0, -1.0}, WorldPosition{-2.0, 1.0, 1.0}, 1u};
    EXPECT_FALSE(TrackerAccess::IntersectsSegment(invertedBox, WorldPosition{-5.0, 0.0, 0.0}, WorldPosition{5.0, 0.0, 0.0}));
}

TEST(GIStaticSetAndTraceScene, BumpRegionCapsOversizedBumpsAndBoundsGridMemoryWithGlobalGeneration)
{
    GIStaticSetTracker tracker;

    // Single cell bump records per-cell generation with GlobalGeneration == 0.
    const WorldPosition probeCell{10.0, 0.0, 0.0};
    TrackerAccess::BumpRegion(tracker, GIChangeBox{WorldPosition{8.0, 0.0, 0.0}, WorldPosition{12.0, 2.0, 2.0}, 1u});
    EXPECT_EQ(TrackerAccess::GenerationGridCellCount(tracker), 1u);
    EXPECT_EQ(TrackerAccess::GlobalGeneration(tracker), 0u);
    const uint32_t genAfterCellBump = TrackerAccess::GetCellGeneration(tracker, probeCell);
    EXPECT_NE(genAfterCellBump, 0u);
    EXPECT_FALSE(TrackerAccess::IsRegionStale(tracker, probeCell, genAfterCellBump));

    // Oversized box (> kMaxGenerationCellsPerBump) escalates to GlobalGeneration without growing per-cell map.
    const GIChangeBox hugeBox{WorldPosition{-10000.0, -10000.0, -10000.0},
                              WorldPosition{10000.0, 10000.0, 10000.0}, 2u};
    TrackerAccess::BumpRegion(tracker, hugeBox);
    EXPECT_EQ(TrackerAccess::GenerationGridCellCount(tracker), 1u);
    EXPECT_EQ(TrackerAccess::GlobalGeneration(tracker), 1u);
    EXPECT_TRUE(TrackerAccess::IsRegionStale(tracker, probeCell, genAfterCellBump));
    EXPECT_TRUE(TrackerAccess::IsRegionStale(tracker, WorldPosition{500000.0, 0.0, 0.0}, 0u));

    // Extreme coordinate spans near int32_t limits escalate safely without signed overflow.
    const GIChangeBox extremeBox{WorldPosition{-1.0e12, -1.0e12, -1.0e12},
                                 WorldPosition{1.0e12, 1.0e12, 1.0e12}, 3u};
    TrackerAccess::BumpRegion(tracker, extremeBox);
    EXPECT_EQ(TrackerAccess::GlobalGeneration(tracker), 2u);
    EXPECT_EQ(TrackerAccess::GenerationGridCellCount(tracker), 1u);

    // Exceeding kMaxGenerationGridCells clears per-cell entries, bumps GlobalGeneration, and stays stale.
    const uint32_t genBeforeFill = TrackerAccess::GetCellGeneration(tracker, probeCell);
    const uint32_t globalBeforeFill = TrackerAccess::GlobalGeneration(tracker);
    for (uint32_t i = 0u; i < GIStaticSetTracker::kMaxGenerationGridCells + 8u; ++i)
    {
        const double x = static_cast<double>(i + 1u) * 32.0 + 1.0;
        TrackerAccess::BumpRegion(tracker, GIChangeBox{WorldPosition{x, 0.0, 0.0}, WorldPosition{x + 1.0, 1.0, 1.0}, 4u});
    }
    EXPECT_LE(TrackerAccess::GenerationGridCellCount(tracker), GIStaticSetTracker::kMaxGenerationGridCells);
    EXPECT_GT(TrackerAccess::GlobalGeneration(tracker), globalBeforeFill);
    EXPECT_TRUE(TrackerAccess::IsRegionStale(tracker, probeCell, genBeforeFill));
}

// When m_GenerationGrid holds more 32 m cells than a small DDGI volume spans, ComputeRegionGenerationSignature
// takes its per-cell lookup path. Bumping the same cell inside the volume twice must wake throttle after each bump.
TEST(GIStaticSetAndTraceScene, GenerationGridCellLookupPathWakesConvergedDDGIThrottleOnRepeatedCellBump)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    ASSERT_TRUE(ctx.Services->EnsureFeature<ImageBasedLightingFeature>().Initialize(ctx.Device.get()));
    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    const MeshGPUHandle meshHandle =
        ctx.Services->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, MakeLargeUnitQuadMesh(4.0f), true);
    const MeshGPUEntry* entry = ctx.Services->GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(entry, nullptr);

    GPUScene& scene = *ctx.Services->GetGPUScene();
    scene.AddInstance(MakePositionedInstance(entry->gpuMeshIndex, 0u, Vector3{8.0f, 4.0f, 8.0f}, 4.0f));
    scene.BeginFrame();

    // Small volume covering [1, 49] x [1, 9] x [1, 17]: exactly 2 generation-grid cells, (0,0,0) and (1,0,0).
    DDGIVolumeDesc volume{};
    volume.Enabled = true;
    volume.GridMinWS = Vector3{1.0f, 1.0f, 1.0f};
    volume.GridSizeWS = Vector3{48.0f, 8.0f, 16.0f};
    volume.ProbesLongAxis = 4;
    volume.RaysPerProbe = 32;
    volume.EnableFineCascade = false;
    volume.ConvergedSolve = Components::DDGIConvergedSolve::Throttle;

    {
        DDGIProbeFeature feature;
        ASSERT_TRUE(feature.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->GetMeshGPURegistry(),
                                       &ctx.Services->Materials()));
        feature.SetActiveVolume(volume);

        uint64_t frameIndex = 0u;
        for (uint32_t step = 0u; step < 3u; ++step)
        {
            sceneAS->BeginFrame();
            if (auto* ts = ctx.Services->GetFeature<GITraceSceneService>(); ts && ts->IsViewpointClaimed(0u))
                ts->BeginFrame();
            ctx.RgFrame->BeginFrame(frameIndex++);
            feature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 1.0f / 60.0f, sceneAS->BlasBecameReadyThisFrame());
            ctx.RgFrame->Execute();
            ctx.Device->WaitForIdle();
        }

        auto* traceScene = ctx.Services->GetFeature<GITraceSceneService>();
        ASSERT_NE(traceScene, nullptr);
        ASSERT_TRUE(traceScene->IsViewpointClaimed(0u));
        auto& tracker = const_cast<GIStaticSetTracker&>(traceScene->StaticSet());

        // Bump 16 distinct 32 m grid cells outside the volume (> 2 volume cells) so cell-lookup runs.
        constexpr uint32_t kOutsideCells = 16u;
        for (uint32_t i = 0u; i < kOutsideCells; ++i)
        {
            const double x = 320.0 + static_cast<double>(i) * 32.0 + 1.0;
            TrackerAccess::BumpRegion(
                tracker, GIChangeBox{WorldPosition{x, 1.0, 1.0}, WorldPosition{x + 2.0, 2.0, 2.0}, frameIndex});
        }
        ASSERT_EQ(TrackerAccess::GenerationGridCellCount(tracker), kOutsideCells);
        ASSERT_EQ(TrackerAccess::GlobalGeneration(tracker), 0u);

        // Engage throttle; outside bumps must not wake the volume via the cell-lookup path.
        DDGIProbeAccess::SetConvergedThrottle(feature, true);
        sceneAS->BeginFrame();
        traceScene->BeginFrame();
        ctx.RgFrame->BeginFrame(frameIndex++);
        feature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 1.0f / 60.0f, false);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
        EXPECT_TRUE(DDGIProbeAccess::IsConvergedThrottled(feature));

        // First bump of cell (1, 0, 0) inside the volume wakes the converged throttle.
        const GIChangeBox insideCellBox{WorldPosition{36.0, 2.0, 4.0}, WorldPosition{40.0, 4.0, 6.0}, frameIndex};
        TrackerAccess::BumpRegion(tracker, insideCellBox);
        ASSERT_EQ(TrackerAccess::GenerationGridCellCount(tracker), kOutsideCells + 1u);
        sceneAS->BeginFrame();
        traceScene->BeginFrame();
        ctx.RgFrame->BeginFrame(frameIndex++);
        feature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 1.0f / 60.0f, false);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
        EXPECT_FALSE(DDGIProbeAccess::IsConvergedThrottled(feature))
            << "first cell-lookup generation bump inside volume must wake converged throttle";

        // Re-engage throttle and confirm steady frame stays throttled before the second bump.
        DDGIProbeAccess::SetConvergedThrottle(feature, true);
        sceneAS->BeginFrame();
        traceScene->BeginFrame();
        ctx.RgFrame->BeginFrame(frameIndex++);
        feature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 1.0f / 60.0f, false);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
        EXPECT_TRUE(DDGIProbeAccess::IsConvergedThrottled(feature));

        // Second bump of the SAME already-present cell (1, 0, 0) must hash its incremented generation and wake again.
        TrackerAccess::BumpRegion(tracker, insideCellBox);
        ASSERT_EQ(TrackerAccess::GenerationGridCellCount(tracker), kOutsideCells + 1u);
        ASSERT_EQ(TrackerAccess::GlobalGeneration(tracker), 0u);
        sceneAS->BeginFrame();
        traceScene->BeginFrame();
        ctx.RgFrame->BeginFrame(frameIndex++);
        feature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 1.0f / 60.0f, false);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
        EXPECT_FALSE(DDGIProbeAccess::IsConvergedThrottled(feature))
            << "second bump of the same cell must change the cell-lookup signature and wake converged throttle";
    }

    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// Re-enabling DDGI on a frame where FrameOrchestrator already called GITraceSceneService::BeginFrame
// to drain retired staging buffers must not advance the staging retire clock a second time.
TEST(GIStaticSetAndTraceScene, ReclaimingHardwareLaneDoesNotDoubleAdvanceRetireClock)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    ASSERT_TRUE(ctx.Services->EnsureFeature<ImageBasedLightingFeature>().Initialize(ctx.Device.get()));
    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    const MeshGPUHandle meshHandle =
        ctx.Services->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, MakeLargeUnitQuadMesh(2.0f), true);
    const MeshGPUEntry* entry = ctx.Services->GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(entry, nullptr);

    GPUScene& scene = *ctx.Services->GetGPUScene();
    scene.AddInstance(MakePositionedInstance(entry->gpuMeshIndex, 0u, Vector3{0.0f, 0.0f, 2.0f}, 2.0f));
    scene.BeginFrame();

    DDGIVolumeDesc volume{};
    volume.Enabled = true;
    volume.GridMinWS = Vector3{-8.0f, -4.0f, -8.0f};
    volume.GridSizeWS = Vector3{16.0f, 8.0f, 16.0f};
    volume.ProbesLongAxis = 4;
    volume.RaysPerProbe = 32;
    volume.EnableFineCascade = false;

    {
        DDGIProbeFeature feature;
        ASSERT_TRUE(feature.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->GetMeshGPURegistry(),
                                       &ctx.Services->Materials()));
        feature.SetActiveVolume(volume);

        // Warm up TLAS and drain any warmup retired staging buffers so release retirement is isolated.
        uint64_t frameIndex = 0u;
        constexpr uint32_t kWarmupFrames = IDevice::kMaxSupportedFramesInFlight + 5u;
        for (uint32_t step = 0u; step < kWarmupFrames; ++step)
        {
            sceneAS->BeginFrame();
            if (auto* ts = ctx.Services->GetFeature<GITraceSceneService>();
                ts && (ts->HasAnyClaimedViewpoint() || ts->HasPendingRetiredBuffers()))
            {
                ts->BeginFrame();
            }
            ctx.RgFrame->BeginFrame(frameIndex++);
            feature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 1.0f / 60.0f, sceneAS->BlasBecameReadyThisFrame());
            ctx.RgFrame->Execute();
            ctx.Device->WaitForIdle();
        }

        auto* traceScene = ctx.Services->GetFeature<GITraceSceneService>();
        ASSERT_NE(traceScene, nullptr);
        ASSERT_TRUE(traceScene->IsViewpointClaimed(0u));
        ASSERT_EQ(TraceSceneAccess::GetRetiredStagingBufferCount(*traceScene, 0u), 0u);

        // Disable volume -> ReleaseHardwareLane retires viewpoint 0's staging buffer at retire clock R.
        volume.Enabled = false;
        feature.SetActiveVolume(volume);
        sceneAS->BeginFrame();
        traceScene->BeginFrame();
        ctx.RgFrame->BeginFrame(frameIndex++);
        feature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 1.0f / 60.0f, false);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
        ASSERT_FALSE(traceScene->IsViewpointClaimed(0u));
        ASSERT_TRUE(traceScene->HasPendingRetiredBuffers());
        ASSERT_FALSE(traceScene->StaticSet().HasUpdated());
        ASSERT_EQ(TraceSceneAccess::GetRetiredStagingBufferCount(*traceScene, 0u), 1u);

        // Re-claim frame: FrameOrchestrator calls BeginFrame once (R+1), then ClaimHardwareLane syncs
        // the static-set baseline without advancing the retire clock a second time.
        volume.Enabled = true;
        feature.SetActiveVolume(volume);
        sceneAS->BeginFrame();
        if (traceScene->HasAnyClaimedViewpoint() || traceScene->HasPendingRetiredBuffers())
            traceScene->BeginFrame();
        ctx.RgFrame->BeginFrame(frameIndex++);
        feature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 1.0f / 60.0f, false);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
        EXPECT_TRUE(traceScene->IsViewpointClaimed(0u));
        EXPECT_TRUE(traceScene->StaticSet().HasUpdated());
        EXPECT_EQ(TraceSceneAccess::GetRetiredStagingBufferCount(*traceScene, 0u), 1u);

        // After kMaxSupportedFramesInFlight more frames (total R + 1 + kMaxSupportedFramesInFlight == margin),
        // the retired staging buffer must still be retained; double-advancing on claim would have drained it early.
        for (uint32_t f = 0u; f < IDevice::kMaxSupportedFramesInFlight; ++f)
        {
            sceneAS->BeginFrame();
            traceScene->BeginFrame();
            ctx.RgFrame->BeginFrame(frameIndex++);
            feature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 1.0f / 60.0f, false);
            ctx.RgFrame->Execute();
            ctx.Device->WaitForIdle();
        }
        EXPECT_EQ(TraceSceneAccess::GetRetiredStagingBufferCount(*traceScene, 0u), 1u)
            << "claim frame must not double-advance the staging retire clock";

        // One more frame crosses kMaxSupportedFramesInFlight + 1 and drains the retired buffer on schedule.
        sceneAS->BeginFrame();
        traceScene->BeginFrame();
        ctx.RgFrame->BeginFrame(frameIndex++);
        feature.DeclareProbePasses(*ctx.RgFrame, *ctx.Services, 1.0f / 60.0f, false);
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
        EXPECT_EQ(TraceSceneAccess::GetRetiredStagingBufferCount(*traceScene, 0u), 0u);
    }

    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// CPU parity: feeding one shared instance + skinned-row array with every filtering edge case
// into GITraceSceneService::BuildTlasInstances and the standalone world-space baseline filter
// yields identical emitted instances, bit-identical 3x4 transforms, flags, and BLAS addresses.
TEST(GIStaticSetAndTraceScene, BuildTlasInstancesMatchesBaseFilterOnEdgeCaseMixAndAnchorShift)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    GPUScene& scene = *ctx.Services->GetGPUScene();
    auto& traceScene = ctx.Services->EnsureFeature<GITraceSceneService>();
    ReadyMeshFixture fixture{};
    SetupReadyMeshesAndMaterials(ctx, *sceneAS, traceScene, scene, fixture);

    // Populate clean baseline slots in GPUScene so GIStaticSetTracker classifies Static, Mover,
    // SubProbeMover, Skinned, and Foliage material slots directly through production tracking.
    const uint32_t staticASlot = scene.AddInstance(MakeAffineInstance(
        fixture.ReadyMeshA, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.25f, 0.75f, 1.5f, 0.25f, -0.5f, 0.125f, Vector3{1.5f, 2.25f, -3.75f}), 2.0f));
    const uint32_t staticBSlot = scene.AddInstance(MakeAffineInstance(
        fixture.ReadyMeshB, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(0.5f, 2.0f, 0.75f, -0.125f, 0.375f, -0.25f, Vector3{-4.25f, 0.5f, 6.125f}),
        2.5f));
    const uint32_t moverSlot = scene.AddInstance(MakeAffineInstance(
        fixture.ReadyMeshA, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.0f, 1.0f, 1.0f, 0.5f, 0.25f, -0.125f, Vector3{3.0f, 1.0f, 2.0f}), 1.5f));
    const uint32_t subProbeSlot = scene.AddInstance(MakeAffineInstance(
        fixture.ReadyMeshB, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(0.5f, 0.5f, 0.5f, 0.125f, -0.25f, 0.25f, Vector3{0.25f, 0.5f, 0.75f}), 0.25f));
    const uint32_t foliageSlot = scene.AddInstance(MakeAffineInstance(
        fixture.ReadyMeshA, fixture.FoliageMaterial,
        MakeNonSymmetricAffineMatrix(1.5f, 1.25f, 0.875f, -0.25f, 0.125f, 0.5f, Vector3{8.5f, 1.25f, -2.5f}), 2.0f));
    const uint32_t foliageMoverSlot = scene.AddInstance(MakeAffineInstance(
        fixture.ReadyMeshB, fixture.FoliageMaterial,
        MakeNonSymmetricAffineMatrix(1.0f, 1.5f, 1.25f, 0.375f, -0.125f, 0.25f, Vector3{-6.0f, 2.0f, 4.0f}), 2.0f));
    const uint32_t glassSlot = scene.AddInstance(MakeAffineInstance(
        fixture.ReadyMeshA, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.125f, 0.875f, 1.25f, 0.25f, 0.5f, -0.375f, Vector3{2.5f, 3.5f, 1.5f}), 2.0f,
        Vector3Int{0, 0, 0}, kInstanceFlagCastsShadows | kInstanceFlagTransmissive));
    const uint32_t glassMoverFoliageSlot = scene.AddInstance(MakeAffineInstance(
        fixture.ReadyMeshB, fixture.FoliageMaterial,
        MakeNonSymmetricAffineMatrix(0.75f, 1.25f, 1.0f, -0.5f, 0.25f, 0.125f, Vector3{-2.0f, 1.5f, -5.0f}), 2.0f,
        Vector3Int{0, 0, 0}, kInstanceFlagCastsShadows | kInstanceFlagTransmissive));

    scene.BeginFrame();
    traceScene.BeginFrame(1.0f);

    // Move the three rigid mover slots on the next frame so GIStaticSetTracker marks them Mover.
    scene.UpdateInstance(moverSlot, MakeAffineInstance(
        fixture.ReadyMeshA, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.0f, 1.0f, 1.0f, 0.5f, 0.25f, -0.125f, Vector3{3.5f, 1.25f, 2.5f}), 1.5f));
    scene.UpdateInstance(foliageMoverSlot, MakeAffineInstance(
        fixture.ReadyMeshB, fixture.FoliageMaterial,
        MakeNonSymmetricAffineMatrix(1.0f, 1.5f, 1.25f, 0.375f, -0.125f, 0.25f, Vector3{-5.5f, 2.25f, 4.5f}), 2.0f));
    scene.UpdateInstance(glassMoverFoliageSlot, MakeAffineInstance(
        fixture.ReadyMeshB, fixture.FoliageMaterial,
        MakeNonSymmetricAffineMatrix(0.75f, 1.25f, 1.0f, -0.5f, 0.25f, 0.125f, Vector3{-1.5f, 1.75f, -4.5f}), 2.0f,
        Vector3Int{0, 0, 0}, kInstanceFlagCastsShadows | kInstanceFlagTransmissive));
    scene.BeginFrame();
    traceScene.BeginFrame(1.0f);

    ASSERT_EQ(TrackerAccess::GetSlotClass(traceScene.StaticSet(), staticASlot), GIStaticSetTracker::Class::Static);
    ASSERT_EQ(TrackerAccess::GetSlotClass(traceScene.StaticSet(), staticBSlot), GIStaticSetTracker::Class::Static);
    ASSERT_EQ(TrackerAccess::GetSlotClass(traceScene.StaticSet(), moverSlot), GIStaticSetTracker::Class::Mover);
    ASSERT_EQ(TrackerAccess::GetSlotClass(traceScene.StaticSet(), subProbeSlot),
              GIStaticSetTracker::Class::SubProbeMover);
    ASSERT_EQ(TrackerAccess::GetSlotClass(traceScene.StaticSet(), foliageSlot), GIStaticSetTracker::Class::Static);
    ASSERT_EQ(TrackerAccess::GetSlotClass(traceScene.StaticSet(), foliageMoverSlot), GIStaticSetTracker::Class::Mover);
    ASSERT_EQ(TrackerAccess::GetSlotClass(traceScene.StaticSet(), glassSlot), GIStaticSetTracker::Class::Static);
    ASSERT_EQ(TrackerAccess::GetSlotClass(traceScene.StaticSet(), glassMoverFoliageSlot),
              GIStaticSetTracker::Class::Mover);
    ASSERT_TRUE(traceScene.StaticSet().IsFoliageMaterial(fixture.FoliageMaterial));

    // Build ONE shared instance + skinned-row array starting from the tracked slots and appending
    // every remaining edge case: flags, unready/tombstone meshes, skinned rows, non-finite/overflow
    // bounds and matrices, non-zero sectors, and a 1,000+ km far-sector instance.
    std::vector<GPUInstance> instances(scene.GetInstances().begin(), scene.GetInstances().end());
    std::vector<DDGISkinnedGeometry::SkinnedTlasRow> skinnedRows;

    const auto appendInstance = [&instances](const GPUInstance& inst) -> uint32_t
    {
        const uint32_t idx = static_cast<uint32_t>(instances.size());
        instances.push_back(inst);
        return idx;
    };

    // Non-casting, editor-hidden, double-sided, mirrored, GI emitter, and world-tag flags are all traced.
    appendInstance(MakeAffineInstance(
        fixture.ReadyMeshA, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.0f, 1.0f, 1.0f, 0.25f, 0.125f, 0.5f, Vector3{10.25f, -1.5f, 3.75f}), 1.0f,
        Vector3Int{0, 0, 0}, /*flags=*/0u));
    appendInstance(MakeAffineInstance(
        fixture.ReadyMeshB, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.25f, 0.75f, 1.0f, -0.25f, 0.5f, -0.125f, Vector3{-9.5f, 2.5f, 1.25f}), 1.0f,
        Vector3Int{0, 0, 0}, kInstanceFlagEditorHidden | kInstanceFlagReceivesShadows));
    appendInstance(MakeAffineInstance(
        fixture.ReadyMeshA, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(-1.0f, 1.25f, 0.75f, 0.125f, -0.375f, 0.25f, Vector3{4.75f, 0.25f, -8.5f}), 1.0f,
        Vector3Int{0, 0, 0},
        kInstanceFlagCastsShadows | kInstanceFlagReceivesShadows | kInstanceFlagMirrored | kInstanceFlagDoubleSided |
            kInstanceFlagGIEmitter | kInstanceFlagShadowDynamic | kInstanceFlagSortedTransparent | 0x00070000u));

    // Zero radius and just-below-limit radius are valid and admitted.
    appendInstance(MakeAffineInstance(
        fixture.ReadyMeshA, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.0f, 1.0f, 1.0f, 0.125f, 0.25f, 0.375f, Vector3{0.5f, 0.5f, 0.5f}), 0.0f));
    appendInstance(MakeAffineInstance(
        fixture.ReadyMeshB, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.0f, 1.0f, 1.0f, -0.125f, 0.25f, -0.375f, Vector3{1.5f, 1.5f, 1.5f}), 999999.0f));

    // Non-zero sectors within world sanity bounds (exact dyadic local offsets for anchor-shift parity).
    appendInstance(MakeAffineInstance(
        fixture.ReadyMeshA, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.5f, 1.0f, 0.5f, 0.25f, -0.25f, 0.5f, Vector3{12.5f, -3.25f, 44.75f}), 3.0f,
        Vector3Int{1, 0, -2}));
    appendInstance(MakeAffineInstance(
        fixture.ReadyMeshB, fixture.FoliageMaterial,
        MakeNonSymmetricAffineMatrix(0.75f, 1.5f, 1.25f, -0.5f, 0.125f, 0.25f, Vector3{-18.75f, 6.5f, -22.25f}), 4.0f,
        Vector3Int{-2, 1, 3}));

    // Far-sector instance at (990, 0, 0) = 1,013,760 m: rejected at origin and (1,0,-2), admitted at (990,0,0).
    const uint32_t farSectorSlot = appendInstance(MakeAffineInstance(
        fixture.ReadyMeshA, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.25f, 1.0f, 0.75f, 0.125f, 0.25f, -0.125f, Vector3{14.25f, 2.5f, -7.75f}), 2.0f,
        Vector3Int{990, 0, 0}));

    // Excluded by !DDGITracesInstance: ShadowsOnly, FarQuad, and both combined.
    appendInstance(MakeAffineInstance(
        fixture.ReadyMeshA, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.0f, 1.0f, 1.0f, 0.25f, 0.0f, 0.0f, Vector3{1.0f, 1.0f, 1.0f}), 1.0f,
        Vector3Int{0, 0, 0}, kInstanceFlagCastsShadows | kInstanceFlagShadowsOnly));
    appendInstance(MakeAffineInstance(
        fixture.ReadyMeshA, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.0f, 1.0f, 1.0f, 0.25f, 0.0f, 0.0f, Vector3{2.0f, 1.0f, 1.0f}), 1.0f,
        Vector3Int{0, 0, 0}, kInstanceFlagCastsShadows | kInstanceFlagFarQuad));
    appendInstance(MakeAffineInstance(
        fixture.ReadyMeshB, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.0f, 1.0f, 1.0f, 0.25f, 0.0f, 0.0f, Vector3{3.0f, 1.0f, 1.0f}), 1.0f,
        Vector3Int{0, 0, 0}, kInstanceFlagShadowsOnly | kInstanceFlagFarQuad));

    // Excluded by !IsBlasReady: registered unbuilt mesh, unmapped mesh index, and tombstone row.
    appendInstance(MakeAffineInstance(
        fixture.UnreadyMesh, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.0f, 1.0f, 1.0f, 0.25f, 0.0f, 0.0f, Vector3{4.0f, 1.0f, 1.0f}), 1.0f));
    appendInstance(MakeAffineInstance(
        99999u, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.0f, 1.0f, 1.0f, 0.25f, 0.0f, 0.0f, Vector3{5.0f, 1.0f, 1.0f}), 1.0f));
    appendInstance(MakeAffineInstance(
        GPUScene::kTombstoneMeshIndex, 0xFFFFFFFFu, Matrix4x4::Identity(), 0.0f));

    // Excluded by non-finite or >= kBaseMaxSaneWorldUnits boundingRadius and matrix elements.
    const float kNan = std::numeric_limits<float>::quiet_NaN();
    const float kInf = std::numeric_limits<float>::infinity();
    appendInstance(MakeAffineInstance(fixture.ReadyMeshA, fixture.OpaqueMaterial, Matrix4x4::Identity(), kNan));
    appendInstance(MakeAffineInstance(fixture.ReadyMeshA, fixture.OpaqueMaterial, Matrix4x4::Identity(), kInf));
    appendInstance(MakeAffineInstance(fixture.ReadyMeshA, fixture.OpaqueMaterial, Matrix4x4::Identity(), -kInf));
    appendInstance(MakeAffineInstance(
        fixture.ReadyMeshA, fixture.OpaqueMaterial, Matrix4x4::Identity(), kBaseMaxSaneWorldUnits));
    appendInstance(MakeAffineInstance(
        fixture.ReadyMeshA, fixture.OpaqueMaterial, Matrix4x4::Identity(), kBaseMaxSaneWorldUnits * 1.5f));

    auto appendBadMatrix = [&](int col, int row, float badVal)
    {
        Matrix4x4 m = MakeNonSymmetricAffineMatrix(1.0f, 1.0f, 1.0f, 0.125f, 0.25f, 0.125f, Vector3{1.0f, 2.0f, 3.0f});
        m[col][row] = badVal;
        appendInstance(MakeAffineInstance(fixture.ReadyMeshA, fixture.OpaqueMaterial, m, 1.0f));
    };
    appendBadMatrix(0, 0, kNan);
    appendBadMatrix(1, 2, kInf);
    appendBadMatrix(2, 1, -kInf);
    appendBadMatrix(3, 0, -kBaseMaxSaneWorldUnits);
    appendBadMatrix(3, 1, kBaseMaxSaneWorldUnits);
    appendBadMatrix(3, 2, kBaseMaxSaneWorldUnits);
    appendBadMatrix(0, 3, kBaseMaxSaneWorldUnits);
    appendBadMatrix(3, 3, kNan);

    // Skinned instances: with matching skinnedRows (opaque, glass, foliage, untraced, corrupt) and without.
    const uint32_t skinnedValidSlot = appendInstance(MakeAffineInstance(
        fixture.UnreadyMesh, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.0f, 1.25f, 0.875f, 0.25f, -0.125f, 0.375f, Vector3{6.25f, 1.5f, -2.75f}), 1.5f,
        Vector3Int{1, 0, -2}, kInstanceFlagCastsShadows, /*skinPaletteOffset=*/4u));
    const uint32_t skinnedGlassSlot = appendInstance(MakeAffineInstance(
        fixture.UnreadyMesh, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(0.875f, 1.0f, 1.125f, -0.25f, 0.375f, -0.125f, Vector3{-3.5f, 2.0f, 5.25f}), 1.5f,
        Vector3Int{0, 0, 0}, kInstanceFlagCastsShadows | kInstanceFlagTransmissive, /*skinPaletteOffset=*/8u));
    const uint32_t skinnedFoliageSlot = appendInstance(MakeAffineInstance(
        fixture.UnreadyMesh, fixture.FoliageMaterial,
        MakeNonSymmetricAffineMatrix(1.125f, 0.75f, 1.0f, 0.125f, 0.25f, -0.5f, Vector3{7.5f, -1.25f, 3.5f}), 1.5f,
        Vector3Int{0, 0, 0}, kInstanceFlagCastsShadows, /*skinPaletteOffset=*/12u));
    const uint32_t skinnedShadowsOnlySlot = appendInstance(MakeAffineInstance(
        fixture.UnreadyMesh, fixture.OpaqueMaterial, Matrix4x4::Identity(), 1.5f, Vector3Int{0, 0, 0},
        kInstanceFlagCastsShadows | kInstanceFlagShadowsOnly, /*skinPaletteOffset=*/16u));
    const uint32_t skinnedFarQuadSlot = appendInstance(MakeAffineInstance(
        fixture.UnreadyMesh, fixture.OpaqueMaterial, Matrix4x4::Identity(), 1.5f, Vector3Int{0, 0, 0},
        kInstanceFlagCastsShadows | kInstanceFlagFarQuad, /*skinPaletteOffset=*/20u));
    Matrix4x4 skinnedNanMat = Matrix4x4::Identity();
    skinnedNanMat[1][1] = kNan;
    const uint32_t skinnedBadMatSlot = appendInstance(MakeAffineInstance(
        fixture.UnreadyMesh, fixture.OpaqueMaterial, skinnedNanMat, 1.5f, Vector3Int{0, 0, 0},
        kInstanceFlagCastsShadows, /*skinPaletteOffset=*/24u));
    const uint32_t skinnedBadRadiusSlot = appendInstance(MakeAffineInstance(
        fixture.UnreadyMesh, fixture.OpaqueMaterial, Matrix4x4::Identity(), kBaseMaxSaneWorldUnits,
        Vector3Int{0, 0, 0}, kInstanceFlagCastsShadows, /*skinPaletteOffset=*/28u));
    // Skinned instance with ready meshIndex but NO matching skinnedRow must still be skipped by static pass.
    appendInstance(MakeAffineInstance(
        fixture.ReadyMeshA, fixture.OpaqueMaterial,
        MakeNonSymmetricAffineMatrix(1.0f, 1.0f, 1.0f, 0.25f, 0.125f, 0.25f, Vector3{9.0f, 1.0f, 9.0f}), 1.5f,
        Vector3Int{0, 0, 0}, kInstanceFlagCastsShadows, /*skinPaletteOffset=*/32u));

    skinnedRows.push_back({skinnedValidSlot, 0xA0001001ull});
    skinnedRows.push_back({skinnedGlassSlot, 0xA0001002ull});
    skinnedRows.push_back({skinnedFoliageSlot, 0xA0001003ull});
    skinnedRows.push_back({skinnedShadowsOnlySlot, 0xA0001004ull});
    skinnedRows.push_back({skinnedFarQuadSlot, 0xA0001005ull});
    skinnedRows.push_back({skinnedBadMatSlot, 0xA0001006ull});
    skinnedRows.push_back({skinnedBadRadiusSlot, 0xA0001007ull});
    // Out-of-range skinned row indices must be ignored safely without emitting out-of-bounds CustomIndex.
    skinnedRows.push_back({static_cast<uint32_t>(instances.size()), 0xA0001008ull});
    skinnedRows.push_back({static_cast<uint32_t>(instances.size()) + 77u, 0xA0001009ull});
    skinnedRows.push_back({0xFFFFFFFFu, 0xA000100Aull});

    // Pre-seed newRows with a stale entry to verify BuildTlasInstances clears outRows before writing.
    std::vector<TlasInstanceData> newRows(1u);
    newRows[0].CustomIndexAndMask = 0xDEADBEEFu;
    std::vector<TlasInstanceData> baseRows;
    size_t staticRowCount = 0u;

    TraceSceneAccess::BuildTlasInstances(traceScene, instances, skinnedRows, Vector3Int{0, 0, 0}, newRows);
    BuildBaseFilterTlasInstances(*sceneAS, instances, skinnedRows, baseRows, staticRowCount);

    // 15 valid unskinned rows + 3 valid skinned rows = 18 emitted rows out of the full edge-case mix.
    ASSERT_EQ(staticRowCount, 15u);
    ASSERT_EQ(baseRows.size(), 18u);
    VerifyOriginTlasParity(traceScene, instances, newRows, baseRows, staticRowCount);

    // Non-vacuous check: all five ClassifyGITraceMask classes actually appeared in the emitted rows.
    uint32_t observedMaskUnion = 0u;
    for (const TlasInstanceData& row : newRows)
        observedMaskUnion |= (row.CustomIndexAndMask >> 24);
    EXPECT_EQ(observedMaskUnion,
              kGITraceMaskStatic | kGITraceMaskMover | kGITraceMaskSkinned | kGITraceMaskGlass | kGITraceMaskFoliage);

    // Anchor-relative shift at non-zero anchorSector (1, 0, -2): identical row set, indices, masks,
    // flags, BLAS addresses, and upper 3x3, with translations shifted by -anchorSector * kWorldSectorSize.
    const Vector3Int shiftedAnchor{1, 0, -2};
    std::vector<TlasInstanceData> shiftedRows;
    TraceSceneAccess::BuildTlasInstances(traceScene, instances, skinnedRows, shiftedAnchor, shiftedRows);
    VerifyAnchorShiftParity(instances, shiftedAnchor, newRows, baseRows, shiftedRows);

    // Anchoring at far sector (990, 0, 0) admits the far-sector instance with exact local translation.
    std::vector<TlasInstanceData> farAnchorRows;
    TraceSceneAccess::BuildTlasInstances(traceScene, instances, skinnedRows, Vector3Int{990, 0, 0}, farAnchorRows);
    ASSERT_EQ(farAnchorRows.size(), 1u);
    EXPECT_EQ(farAnchorRows[0].CustomIndexAndMask & 0x00FFFFFFu, farSectorSlot);
    EXPECT_EQ(farAnchorRows[0].CustomIndexAndMask >> 24, kGITraceMaskStatic);
    EXPECT_EQ(farAnchorRows[0].SbtOffsetAndFlags, kTlasInstanceFlagTriangleFacingCullDisable << 24);
    EXPECT_EQ(farAnchorRows[0].BlasAddress, sceneAS->GetBlasAddress(fixture.ReadyMeshA));
    EXPECT_EQ(farAnchorRows[0].Transform[3], 14.25f);
    EXPECT_EQ(farAnchorRows[0].Transform[7], 2.5f);
    EXPECT_EQ(farAnchorRows[0].Transform[11], -7.75f);

    // Intentional corruption hardening: ComposeTracedInstanceMatrix rejects negative finite boundingRadius.
    std::vector<GPUInstance> negativeRadiusOnly = {
        MakeAffineInstance(fixture.ReadyMeshA, fixture.OpaqueMaterial, Matrix4x4::Identity(), -1.0f),
    };
    std::vector<TlasInstanceData> negativeRadiusRows;
    TraceSceneAccess::BuildTlasInstances(traceScene, negativeRadiusOnly, {}, Vector3Int{0, 0, 0}, negativeRadiusRows);
    EXPECT_TRUE(negativeRadiusRows.empty());

    traceScene.Shutdown();
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// CPU parity at 10,241-instance stress scale: feeds one shared 10,241-instance + skinned-row array
// into GITraceSceneService::BuildTlasInstances and the standalone world-space baseline filter.
TEST(GIStaticSetAndTraceScene, BuildTlasInstancesMatchesBaseFilterOn10241InstanceStressArray)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    GPUScene& scene = *ctx.Services->GetGPUScene();
    auto& traceScene = ctx.Services->EnsureFeature<GITraceSceneService>();
    ReadyMeshFixture fixture{};
    SetupReadyMeshesAndMaterials(ctx, *sceneAS, traceScene, scene, fixture);

    constexpr uint32_t kStressInstanceCount = 10241u;
    const Vector3Int kNearSectors[4] = {
        Vector3Int{0, 0, 0},
        Vector3Int{1, 0, -2},
        Vector3Int{-2, 1, 3},
        Vector3Int{0, -1, 1},
    };

    // Populate 10,241 clean baseline instances in GPUScene so GIStaticSetTracker tracks real mover
    // and sub-probe mover classifications across the full 10,241-slot range.
    std::vector<uint32_t> rigidMoverSlots;
    rigidMoverSlots.reserve(512u);
    for (uint32_t i = 0u; i < kStressInstanceCount; ++i)
    {
        const uint32_t meshIdx = (i & 1u) == 0u ? fixture.ReadyMeshA : fixture.ReadyMeshB;
        const uint32_t matIdx = (i % 7u == 0u) ? fixture.FoliageMaterial : fixture.OpaqueMaterial;
        const Vector3Int sector = kNearSectors[i & 3u];
        const Vector3 pos{
            static_cast<float>((i % 64u) * 2u) + 0.125f,
            static_cast<float>((i / 64u) % 16u) - 4.25f,
            static_cast<float>((i / 1024u) * 4u) + 0.5f,
        };
        const float sx = 0.75f + static_cast<float>(i % 5u) * 0.25f;
        const float sy = 0.5f + static_cast<float>((i / 3u) % 4u) * 0.375f;
        const float sz = 1.0f + static_cast<float>((i / 7u) % 3u) * 0.25f;
        const float shearXY = (i % 2u == 0u ? 0.125f : -0.25f);
        const float shearXZ = (i % 3u == 0u ? -0.125f : 0.375f);
        const float shearYZ = (i % 5u == 0u ? 0.25f : -0.125f);
        const float radius = (i % 29u == 0u) ? 0.25f : 2.0f;
        uint32_t flags = kInstanceFlagCastsShadows | kInstanceFlagReceivesShadows;
        if (i % 11u == 0u)
            flags |= kInstanceFlagTransmissive;
        else if (i % 13u == 0u)
            flags = 0u;
        else if (i % 17u == 0u)
            flags |= kInstanceFlagEditorHidden | kInstanceFlagDoubleSided;

        const uint32_t slot = scene.AddInstance(MakeAffineInstance(
            meshIdx, matIdx, MakeNonSymmetricAffineMatrix(sx, sy, sz, shearXY, shearXZ, shearYZ, pos), radius, sector,
            flags));
        if (i % 20u == 1u && radius >= 1.0f)
            rigidMoverSlots.push_back(slot);
    }
    ASSERT_EQ(scene.GetInstances().size(), kStressInstanceCount);

    scene.BeginFrame();
    traceScene.BeginFrame(1.0f);

    // Move the selected rigid mover slots on the next frame so GIStaticSetTracker classifies them Mover.
    for (const uint32_t slot : rigidMoverSlots)
    {
        GPUInstance moved = scene.GetInstances()[slot];
        moved.transform[3][0] += 0.5f;
        moved.boundingCenter.x += 0.5f;
        scene.UpdateInstance(slot, moved);
    }
    scene.BeginFrame();
    traceScene.BeginFrame(1.0f);
    ASSERT_FALSE(rigidMoverSlots.empty());
    ASSERT_EQ(TrackerAccess::GetSlotClass(traceScene.StaticSet(), rigidMoverSlots[0]),
              GIStaticSetTracker::Class::Mover);

    // Take one mutable copy of the 10,241-instance array and inject deterministic excluded/corrupt/skinned
    // slots across the array, then feed that exact shared array to both builders.
    std::vector<GPUInstance> sharedInstances(scene.GetInstances().begin(), scene.GetInstances().end());
    std::vector<DDGISkinnedGeometry::SkinnedTlasRow> skinnedRows;
    skinnedRows.reserve(160u);

    const float kNan = std::numeric_limits<float>::quiet_NaN();
    const float kInf = std::numeric_limits<float>::infinity();
    uint64_t nextSkinnedBlas = 0xB0000001ull;
    for (uint32_t i = 0u; i < kStressInstanceCount; ++i)
    {
        GPUInstance& inst = sharedInstances[i];
        switch (i % 41u)
        {
        case 2u:
            inst.flags |= kInstanceFlagShadowsOnly;
            break;
        case 3u:
            inst.flags |= kInstanceFlagFarQuad;
            break;
        case 4u:
            inst.meshIndex = fixture.UnreadyMesh;
            break;
        case 5u:
            inst.meshIndex = GPUScene::kTombstoneMeshIndex;
            break;
        case 6u:
            inst.boundingRadius = kNan;
            break;
        case 7u:
            inst.boundingRadius = kBaseMaxSaneWorldUnits;
            break;
        case 8u:
            inst.transform[2][0] = kInf;
            break;
        case 9u:
            inst.transform[3][2] = -kBaseMaxSaneWorldUnits * 2.0f;
            break;
        case 10u:
            PackSector(990, 0, 0, inst.sectorPacked[0], inst.sectorPacked[1]);
            break;
        case 11u:
            inst.skinPaletteOffset = 4u + (i & 31u);
            inst.runtimeId = i + 1u;
            if ((i & 1u) == 0u)
                skinnedRows.push_back({i, nextSkinnedBlas++});
            break;
        case 12u:
            // Skinned row whose instance fails !DDGITracesInstance.
            inst.skinPaletteOffset = 8u;
            inst.runtimeId = i + 1u;
            inst.flags |= kInstanceFlagShadowsOnly;
            skinnedRows.push_back({i, nextSkinnedBlas++});
            break;
        default:
            break;
        }
    }
    // Include out-of-range skinned row indices in the stress array too.
    skinnedRows.push_back({kStressInstanceCount, nextSkinnedBlas++});
    skinnedRows.push_back({kStressInstanceCount + 123u, nextSkinnedBlas++});

    std::vector<TlasInstanceData> newRows;
    std::vector<TlasInstanceData> baseRows;
    size_t staticRowCount = 0u;

    TraceSceneAccess::BuildTlasInstances(traceScene, sharedInstances, skinnedRows, Vector3Int{0, 0, 0}, newRows);
    BuildBaseFilterTlasInstances(*sceneAS, sharedInstances, skinnedRows, baseRows, staticRowCount);

    // Non-trivial filtering and scale check: thousands emitted and thousands filtered out of 10,241.
    ASSERT_GT(newRows.size(), 7000u);
    ASSERT_LT(newRows.size(), kStressInstanceCount);
    ASSERT_GT(newRows.size(), staticRowCount);
    VerifyOriginTlasParity(traceScene, sharedInstances, newRows, baseRows, staticRowCount);

    // Non-zero anchorSector (1, 0, -2) across the full 10,241-instance stress array.
    const Vector3Int shiftedAnchor{1, 0, -2};
    std::vector<TlasInstanceData> shiftedRows;
    TraceSceneAccess::BuildTlasInstances(traceScene, sharedInstances, skinnedRows, shiftedAnchor, shiftedRows);
    VerifyAnchorShiftParity(sharedInstances, shiftedAnchor, newRows, baseRows, shiftedRows);

    traceScene.Shutdown();
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

// Steady-state play with animated transforms rebuilds the TLAS every frame without logging per frame
// or walking instances for debug logs; only initial build, topology changes, and anchor-sector changes log.
TEST(GIStaticSetAndTraceScene, SteadyStateAnimatedTlasRebuildsDoNotFloodLog)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    const MeshGPUHandle meshHandle =
        ctx.Services->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0}, MakeLargeUnitQuadMesh(2.0f), true);
    const MeshGPUEntry* entry = ctx.Services->GetMeshGPURegistry().Find(meshHandle);
    ASSERT_NE(entry, nullptr);
    const uint32_t meshIdx = entry->gpuMeshIndex;

    GPUScene& scene = *ctx.Services->GetGPUScene();
    const Vector3Int sectorA{0, 0, 0};
    const Vector3Int sectorB{1, 0, 0};
    scene.AddInstance(MakePositionedInstance(meshIdx, 0u, Vector3{0.0f, 0.0f, 2.0f}, 2.0f, sectorA));
    scene.AddInstance(MakePositionedInstance(meshIdx, 0u, Vector3{3.0f, 0.0f, 2.0f}, 2.0f, sectorA));
    const uint32_t movingSlot =
        scene.AddInstance(MakePositionedInstance(meshIdx, 0u, Vector3{1.0f, 0.0f, 4.0f}, 2.0f, sectorA));

    auto& traceScene = ctx.Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "GI.LogFlood.View0"));

    // Build and confirm the static mesh BLAS directly before opening log capture so Frame 1 is the
    // viewpoint's first TLAS build with all 3 instances already ready.
    sceneAS->BeginFrame();
    std::vector<SceneAccelerationStructureService::PendingBlasBuild> pendingBuilds;
    std::shared_ptr<SceneAccelerationStructureService::BuildConfirmToken> confirmToken;
    sceneAS->CollectPendingBuilds(pendingBuilds, confirmToken);
    ASSERT_EQ(pendingBuilds.size(), 1u);
    ASSERT_NE(confirmToken, nullptr);
    IAccelerationStructureBackend* backend = sceneAS->GetBackend();
    ASSERT_NE(backend, nullptr);
    {
        auto cmd = ctx.Device->CreateCommandList(IDevice::QueueType::Graphics);
        ASSERT_NE(cmd, nullptr);
        cmd->Begin();
        backend->RecordPreBuildBarrier(*cmd);
        for (const auto& build : pendingBuilds)
            backend->RecordBlasBuild(*cmd, build.Handle, build.Geometry);
        cmd->End();
        ctx.Device->ExecuteCommandLists({cmd.get()});
        ctx.Device->WaitForIdle();
        confirmToken->MarkExecuted();
    }
    sceneAS->BeginFrame();
    ASSERT_TRUE(sceneAS->IsBlasReady(meshIdx));

    uint64_t frameIndex = 0u;
    std::vector<std::string> capturedLines;
    {
        const TestLog::ScopedEngineLogCapture capture(&capturedLines, Logger::LogLevel::Debug);

        // Frame 1: initial TLAS build with 3 of 3 instances at sector (0, 0, 0) -> exactly 1 rebuild log line.
        scene.BeginFrame();
        AdvanceFrameWithPrimaryTick(ctx, *sceneAS, traceScene, scene, sectorA, frameIndex);
        ASSERT_TRUE(traceScene.GetTlasSlot(0u).IsValid());
        ASSERT_EQ(TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u), 3u);
        Logger::Log::Flush();
        EXPECT_EQ(TestLog::CountLinesContaining(capturedLines, "trace scene rebuilt"), 1u);
        EXPECT_EQ(TestLog::CountLinesContaining(capturedLines, "GITraceScene"), 1u);
        EXPECT_EQ(TestLog::CountLinesContaining(capturedLines, "DDGI:   instance "), 0u);

        // Frames 2..10: moving instance changes transform every frame so contentEpoch and refreshHash
        // change and the TLAS rebuilds on every single frame while instance count, total instances,
        // and anchor sector stay unchanged.
        uint64_t prevEpoch = scene.GetContentEpoch();
        for (uint32_t frame = 2u; frame <= 10u; ++frame)
        {
            const float x = 1.0f + 0.25f * static_cast<float>(frame);
            scene.UpdateInstance(movingSlot,
                                 MakePositionedInstance(meshIdx, 0u, Vector3{x, 0.0f, 4.0f}, 2.0f, sectorA));
            scene.BeginFrame();
            ASSERT_GT(scene.GetContentEpoch(), prevEpoch)
                << "animated transform update must advance GPUScene content epoch on frame " << frame;
            prevEpoch = scene.GetContentEpoch();
            AdvanceFrameWithPrimaryTick(ctx, *sceneAS, traceScene, scene, sectorA, frameIndex);
            ASSERT_EQ(TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u), 3u);
            EXPECT_GT(TraceSceneAccess::GetRetiredStagingBufferCount(traceScene, 0u), 0u)
                << "moving transform must actually trigger a TLAS rebuild on frame " << frame;
        }
        Logger::Log::Flush();
        EXPECT_EQ(TestLog::CountLinesContaining(capturedLines, "trace scene rebuilt"), 1u)
            << "steady-state animated TLAS rebuilds must not log every frame";
        EXPECT_EQ(TestLog::CountLinesContaining(capturedLines, "GITraceScene"), 1u)
            << "steady-state animated TLAS rebuilds must emit no per-frame GITraceScene Info/Debug log lines";
        EXPECT_EQ(TestLog::CountLinesContaining(capturedLines, "DDGI:   instance "), 0u);

        // Frame 11: topology change (instance count 3 -> 4) -> 1 new rebuild log line.
        scene.AddInstance(MakePositionedInstance(meshIdx, 0u, Vector3{-2.0f, 0.0f, 2.0f}, 2.0f, sectorA));
        scene.BeginFrame();
        AdvanceFrameWithPrimaryTick(ctx, *sceneAS, traceScene, scene, sectorA, frameIndex);
        ASSERT_EQ(TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u), 4u);
        Logger::Log::Flush();
        EXPECT_EQ(TestLog::CountLinesContaining(capturedLines, "trace scene rebuilt"), 2u);
        EXPECT_EQ(TestLog::CountLinesContaining(capturedLines, "GITraceScene"), 2u);

        // Frame 12: anchor sector change (0, 0, 0) -> (1, 0, 0) -> 1 new rebuild log line.
        scene.BeginFrame();
        AdvanceFrameWithPrimaryTick(ctx, *sceneAS, traceScene, scene, sectorB, frameIndex);
        ASSERT_EQ(TraceSceneAccess::GetAnchorSector(traceScene, 0u), sectorB);
        Logger::Log::Flush();
        EXPECT_EQ(TestLog::CountLinesContaining(capturedLines, "trace scene rebuilt"), 3u);
        EXPECT_EQ(TestLog::CountLinesContaining(capturedLines, "GITraceScene"), 3u);

        // Frame 13: releasing and re-claiming the viewpoint resets logging state so the next initial build logs.
        traceScene.ReleaseViewpoint(0u);
        ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "GI.LogFlood.View0"));
        scene.BeginFrame();
        AdvanceFrameWithPrimaryTick(ctx, *sceneAS, traceScene, scene, sectorB, frameIndex);
        Logger::Log::Flush();
        EXPECT_EQ(TestLog::CountLinesContaining(capturedLines, "trace scene rebuilt"), 4u);
        EXPECT_EQ(TestLog::CountLinesContaining(capturedLines, "GITraceScene"), 4u);
    }

    traceScene.Shutdown();
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}

namespace
{

struct SkinnedTriangleBlasFixture
{
    BufferHandle Vb{};
    BufferHandle Ib{};
    AccelerationStructureHandle Blas{};
    BlasTriangleGeometry Geom{};
    uint64_t BlasAddress = 0u;

    void Destroy(IDevice& device, IAccelerationStructureBackend& backend)
    {
        if (Blas.IsValid())
        {
            backend.DestroyBlas(Blas);
            backend.CollectGarbage();
            Blas = {};
        }
        if (Ib.IsValid())
        {
            device.DestroyBuffer(Ib);
            Ib = {};
        }
        if (Vb.IsValid())
        {
            device.DestroyBuffer(Vb);
            Vb = {};
        }
        BlasAddress = 0u;
    }
};

SkinnedTriangleBlasFixture CreateSkinnedTriangleBlas(IDevice& device, IAccelerationStructureBackend& backend)
{
    SkinnedTriangleBlasFixture fixture{};
    static_assert(sizeof(Vector3) == 12u, "Vector3 stride must stay 12 bytes for BlasTriangleGeometry");
    const std::array<Vector3, 3> skinnedVerts = {
        Vector3{0.0f, 1.0f, 0.0f},
        Vector3{-1.0f, -1.0f, 0.0f},
        Vector3{1.0f, -1.0f, 0.0f},
    };
    const std::array<uint16_t, 3> skinnedIndices = {0u, 1u, 2u};

    BufferDesc vbDesc{};
    vbDesc.size = sizeof(skinnedVerts);
    vbDesc.usage = static_cast<uint32_t>(BufferUsage::Vertex | BufferUsage::AccelerationStructureBuildInput |
                                         BufferUsage::ShaderDeviceAddress | BufferUsage::TransferDst);
    vbDesc.memoryUsage = BufferMemoryUsage::Upload;
    vbDesc.debugName = "GITraceScene.AllocTest.SkinnedVB";
    fixture.Vb = device.CreateBuffer(vbDesc);
    EXPECT_TRUE(fixture.Vb.IsValid());
    if (!fixture.Vb.IsValid())
        return fixture;
    device.UpdateBuffer(fixture.Vb, 0u, sizeof(skinnedVerts), skinnedVerts.data());

    BufferDesc ibDesc{};
    ibDesc.size = sizeof(skinnedIndices);
    ibDesc.usage = static_cast<uint32_t>(BufferUsage::Index | BufferUsage::AccelerationStructureBuildInput |
                                         BufferUsage::ShaderDeviceAddress | BufferUsage::TransferDst);
    ibDesc.memoryUsage = BufferMemoryUsage::Upload;
    ibDesc.debugName = "GITraceScene.AllocTest.SkinnedIB";
    fixture.Ib = device.CreateBuffer(ibDesc);
    EXPECT_TRUE(fixture.Ib.IsValid());
    if (!fixture.Ib.IsValid())
        return fixture;
    device.UpdateBuffer(fixture.Ib, 0u, sizeof(skinnedIndices), skinnedIndices.data());

    fixture.Geom.VertexAddress = device.GetBufferDeviceAddress(fixture.Vb);
    fixture.Geom.VertexStrideBytes = static_cast<uint32_t>(sizeof(Vector3));
    fixture.Geom.FirstVertex = 0u;
    fixture.Geom.MaxVertex = 2u;
    fixture.Geom.IndexAddress = device.GetBufferDeviceAddress(fixture.Ib);
    fixture.Geom.FirstIndex = 0u;
    fixture.Geom.IndexCount = 3u;
    fixture.Geom.IndexKind = IndexType::Uint16;
    EXPECT_NE(fixture.Geom.VertexAddress, 0u);
    EXPECT_NE(fixture.Geom.IndexAddress, 0u);

    fixture.Blas =
        backend.CreateBlas(BlasDesc{fixture.Geom, BlasBuildFlags::PreferFastBuild, "GITraceScene.AllocTest.SkinnedBlas"});
    EXPECT_TRUE(fixture.Blas.IsValid());
    if (fixture.Blas.IsValid())
        fixture.BlasAddress = backend.GetBlasDeviceAddress(fixture.Blas);
    EXPECT_NE(fixture.BlasAddress, 0u);
    return fixture;
}

struct PrimaryTraceTickResult
{
    bool Ready = false;
    bool DeclaredAsBuild = false;
    uint64_t Allocs = 0u;
};

PrimaryTraceTickResult RunPrimaryTraceTick(
    ScopedRenderTestContext& ctx, SceneAccelerationStructureService& sceneAS, GITraceSceneService& traceScene,
    GPUScene& scene, uint64_t& frameIndex, const Vector3Int& anchorSector,
    std::span<const DDGISkinnedGeometry::SkinnedTlasRow> skinnedRows,
    std::span<const DDGISkinnedGeometry::PendingSkinnedBuild> pendingSkinned,
    const std::shared_ptr<std::atomic<bool>>& skinnedConfirm, bool execute, bool measureAllocs)
{
    scene.BeginFrame();
    sceneAS.BeginFrame();
    traceScene.BeginFrame(1.0f);
    ctx.RgFrame->BeginFrame(frameIndex++);
    if (!pendingSkinned.empty())
    {
        EXPECT_TRUE(sceneAS.GetBackend()->ReserveBlasScratch(pendingSkinned[0].Handle, BlasBuildMode::Build));
        if (skinnedConfirm)
            skinnedConfirm->store(false, std::memory_order_relaxed);
    }

    GITraceSceneService::ViewpointTickDesc vp0{};
    vp0.ViewpointIndex = 0u;
    vp0.AnchorSector = anchorSector;
    vp0.Instances = scene.GetInstances();
    vp0.SkinnedRows = skinnedRows;
    vp0.PendingSkinnedBuilds = pendingSkinned;
    vp0.SkinnedConfirmToken = skinnedConfirm;

    PrimaryTraceTickResult result{};
    if (measureAllocs)
    {
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        result.Ready = traceScene.TickViewpoint(*ctx.RgFrame, vp0);
        result.Allocs = scope.Count();
    }
    else
    {
        result.Ready = traceScene.TickViewpoint(*ctx.RgFrame, vp0);
    }
    result.DeclaredAsBuild = TraceSceneGraphHasPassNamed(*ctx.RgFrame, "DDGI.ASBuild");
    if (execute)
    {
        ctx.RgFrame->Execute();
        ctx.Device->WaitForIdle();
    }
    return result;
}

}  // namespace

// Verifies warmed GITraceSceneService::TickViewpoint animated-skinned same-hash TLAS rebuild ticks
// make zero heap allocations while preserving execution confirmation, unexecuted-pass retry,
// settled no-pass ticks, and OnDeviceRebuilt recovery.
TEST(GIStaticSetAndTraceScene, WarmedTlasRebuildMakesNoHeapAllocationAndPreservesConfirmation)
{
    ScopedRenderTestContext ctx;
    std::string skipReason;
    if (!ctx.Init(skipReason))
        GTEST_SKIP() << skipReason;

    SceneAccelerationStructureService* sceneAS = ctx.Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    IAccelerationStructureBackend* backend = sceneAS->GetBackend();
    ASSERT_NE(backend, nullptr);

    const MeshGPUHandle staticMeshHandle =
        ctx.Services->GetMeshGPURegistry().RegisterSubmesh({GUID::Generate(), 0u}, MakeLargeUnitQuadMesh(2.0f), true);
    const MeshGPUEntry* staticMeshEntry = ctx.Services->GetMeshGPURegistry().Find(staticMeshHandle);
    ASSERT_NE(staticMeshEntry, nullptr);
    const uint32_t staticMeshIdx = staticMeshEntry->gpuMeshIndex;

    GPUScene& scene = *ctx.Services->GetGPUScene();
    const Vector3Int originSector{0, 0, 0};
    scene.AddInstance(MakePositionedInstance(staticMeshIdx, 0u, Vector3{0.0f, 0.0f, 2.0f}, 2.0f, originSector));
    const uint32_t skinnedInstIdx = scene.AddInstance(MakePositionedInstance(
        staticMeshIdx, 0u, Vector3{3.0f, 0.0f, 2.0f}, 2.0f, originSector, kInstanceFlagCastsShadows,
        /*skinPaletteOffset=*/1u));

    SkinnedTriangleBlasFixture skinned = CreateSkinnedTriangleBlas(*ctx.Device, *backend);
    ASSERT_TRUE(skinned.Blas.IsValid());
    ASSERT_NE(skinned.BlasAddress, 0u);

    auto& traceScene = ctx.Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(ctx.Device.get(), sceneAS, &scene, &ctx.Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "GI.AllocTest.View0"));

    const std::array<DDGISkinnedGeometry::SkinnedTlasRow, 1> skinnedRows = {
        DDGISkinnedGeometry::SkinnedTlasRow{skinnedInstIdx, skinned.BlasAddress},
    };
    const std::array<DDGISkinnedGeometry::PendingSkinnedBuild, 1> pendingSkinned = {
        DDGISkinnedGeometry::PendingSkinnedBuild{skinned.Blas, skinned.Geom, {}},
    };
    const auto skinnedConfirm = std::make_shared<std::atomic<bool>>(false);
    uint64_t frameIndex = 0u;

    // Frame 0 builds the static BLAS; warmup ticks settle TLAS staging cache, ConfirmTokenPool, and RGFrame arena.
    constexpr uint32_t kWarmupTicks = IDevice::kMaxSupportedFramesInFlight + 3u;
    for (uint32_t tickIdx = 0u; tickIdx < kWarmupTicks; ++tickIdx)
    {
        const auto tick = RunPrimaryTraceTick(ctx, *sceneAS, traceScene, scene, frameIndex, originSector,
                                              skinnedRows, pendingSkinned, skinnedConfirm, /*execute=*/true,
                                              /*measureAllocs=*/false);
        ASSERT_TRUE(tick.Ready);
        ASSERT_TRUE(tick.DeclaredAsBuild);
        ASSERT_TRUE(skinnedConfirm->load(std::memory_order_acquire));
        if (tickIdx == 1u)
            ASSERT_TRUE(sceneAS->IsBlasReady(staticMeshIdx));
    }
    ASSERT_EQ(TraceSceneAccess::GetBuiltInstanceCount(traceScene, 0u), 2u);

    // Measure repeated warmed animated-skinned same-hash TLAS rebuild ticks.
    constexpr uint32_t kMeasuredTicks = IDevice::kMaxSupportedFramesInFlight + 2u;
    uint64_t totalMeasuredAllocs = 0u;
    uint64_t maxTickAllocs = 0u;
    for (uint32_t step = 0u; step < kMeasuredTicks; ++step)
    {
        const auto tick = RunPrimaryTraceTick(ctx, *sceneAS, traceScene, scene, frameIndex, originSector,
                                              skinnedRows, pendingSkinned, skinnedConfirm, /*execute=*/true,
                                              /*measureAllocs=*/true);
        totalMeasuredAllocs += tick.Allocs;
        maxTickAllocs = std::max(maxTickAllocs, tick.Allocs);
        EXPECT_TRUE(tick.Ready);
        EXPECT_TRUE(tick.DeclaredAsBuild);
        EXPECT_EQ(tick.Allocs, 0u) << "warmed TickViewpoint animated-skinned tick " << step << " allocated on the heap";
        EXPECT_TRUE(skinnedConfirm->load(std::memory_order_acquire));
    }
    ::testing::Test::RecordProperty("WarmTickMaxAllocs", std::to_string(maxTickAllocs));
    ::testing::Test::RecordProperty("WarmTickTotalAllocs", std::to_string(totalMeasuredAllocs));

    // Unexecuted-pass retry and settled tick: skip Execute(), verify retry and post-confirmation settle allocate 0.
    const auto unexecuted = RunPrimaryTraceTick(ctx, *sceneAS, traceScene, scene, frameIndex, originSector,
                                                skinnedRows, pendingSkinned, skinnedConfirm, /*execute=*/false,
                                                /*measureAllocs=*/true);
    EXPECT_TRUE(unexecuted.Ready);
    EXPECT_TRUE(unexecuted.DeclaredAsBuild);
    EXPECT_EQ(unexecuted.Allocs, 0u);

    const auto retry = RunPrimaryTraceTick(ctx, *sceneAS, traceScene, scene, frameIndex, originSector,
                                           skinnedRows, {}, nullptr, /*execute=*/true, /*measureAllocs=*/true);
    EXPECT_TRUE(retry.Ready);
    EXPECT_TRUE(retry.DeclaredAsBuild) << "unexecuted prior TLAS build must not confirm validity";
    EXPECT_EQ(retry.Allocs, 0u);

    const auto settled = RunPrimaryTraceTick(ctx, *sceneAS, traceScene, scene, frameIndex, originSector,
                                             skinnedRows, {}, nullptr, /*execute=*/false, /*measureAllocs=*/true);
    EXPECT_TRUE(settled.Ready);
    EXPECT_FALSE(settled.DeclaredAsBuild) << "confirmed TLAS build with unchanged scene must skip ASBuild";
    EXPECT_EQ(settled.Allocs, 0u);
    ctx.RgFrame->DiscardRecordedPasses();

    // OnDeviceRebuilt clears pooled confirmation tokens and staging state, then rebuilds and confirms cleanly.
    traceScene.OnDeviceRebuilt(ctx.Device.get());
    EXPECT_TRUE(TraceSceneAccess::GetTraceFrame(traceScene, 0u).IsStale(originSector));
    const auto rebuilt = RunPrimaryTraceTick(ctx, *sceneAS, traceScene, scene, frameIndex, originSector,
                                             skinnedRows, {}, nullptr, /*execute=*/true, /*measureAllocs=*/false);
    EXPECT_TRUE(rebuilt.Ready);
    EXPECT_TRUE(rebuilt.DeclaredAsBuild);
    const auto postRebuildSettled = RunPrimaryTraceTick(ctx, *sceneAS, traceScene, scene, frameIndex, originSector,
                                                        skinnedRows, {}, nullptr, /*execute=*/false,
                                                        /*measureAllocs=*/false);
    EXPECT_TRUE(postRebuildSettled.Ready);
    EXPECT_FALSE(postRebuildSettled.DeclaredAsBuild);
    ctx.RgFrame->DiscardRecordedPasses();

    traceScene.Shutdown();
    ctx.Device->WaitForIdle();
    skinned.Destroy(*ctx.Device, *backend);
    ExpectZeroVulkanValidationErrors(*ctx.Device);
}
