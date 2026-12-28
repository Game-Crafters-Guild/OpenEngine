// CPU unit tests and real GPU compute + ray-query tests for GIWorldRadianceCache (L2 56 B/cell SoA).
#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "DDGIProbeFeatureTestAccess.h"
#include "DDGIShippedKernel.h"
#include "Engine/Rendering/DDGIMaterialMapAtlas.h"
#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Engine/Rendering/DDGISceneService.h"
#include "Engine/Rendering/GIStaticSetTracker.h"
#include "Engine/Rendering/GITraceSceneService.h"
#include "Engine/Rendering/GIWorldLightGrid.h"
#include "Engine/Rendering/GIWorldRadianceCache.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/PerFrameWritePool.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/MaterialSystem.h"
#include "Engine/Rendering/MeshGPURegistry.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "GITraceSceneTestAccess.h"
#include "GIWorldLightGridTestAccess.h"
#include "GIWorldRadianceCacheTestAccess.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Matrix4x4.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector3Int.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/VectorOps.h"
#include "Mathematics/WorldPosition.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "RayQueryTestDevice.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/PassPhase.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Materials/MaterialAlphaMode.h"
#include "Rendering/Materials/MaterialDocument.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "TestTempDir.h"
#include "Types/Color.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <span>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using namespace GameEngine::Mathematics;
using namespace GameEngine::Rendering;
namespace RG = GameEngine::Rendering::RenderGraph;

namespace
{

BufferHandle CreateStorageReadbackBuffer(IDevice& device, size_t size, const char* name)
{
    BufferDesc desc{};
    desc.size = size;
    desc.usage = static_cast<uint32_t>(BufferUsage::Storage) | static_cast<uint32_t>(BufferUsage::TransferDst);
    desc.memoryUsage = BufferMemoryUsage::Readback;
    desc.flags = BufferCreateFlags::PersistentlyMapped;
    desc.debugName = name;
    return device.CreateBuffer(desc);
}

constexpr uint32_t kEmptySlot = 0u;
constexpr uint32_t kTombstoneSlot = 0xFFFFFFFFu;
constexpr uint32_t kTestFlagDoubleSided = 4096u;

// Packed 144-byte light record matching Includes/light_packed_fields.glsl (std430).
struct TestPackedLightGPU
{
    uint32_t Type = 0u;
    uint32_t CastsShadows = 1u;
    uint32_t AreaShape = 0u;
    uint32_t CastsLight = 1u;
    Vector4 PosRange{};
    Vector4 DirIntensity = Vector4(0.0f, -1.0f, 0.0f, 0.0f);
    Vector4 ColorAreaWidth = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
    Vector4 AreaParams = Vector4(1.0f, 0.5f, 2.0f, 1.0f);  // x=height, y=radius, z=decay, w=spotCosInner
    Vector4 SpotParams = Vector4(1.0f, 1.0f, 0.0f, 0.2f);  // x=spotCosOuter
    Vector4 AreaRight = Vector4(1.0f, 0.0f, 0.0f, 0.25f);
    Vector4 AreaUp = Vector4(0.0f, 1.0f, 0.0f, 0.0f);      // w=falloffMode (0=physical)
    int32_t ShadowSlots[4] = {-1, -1, -1, -1};
};
static_assert(sizeof(TestPackedLightGPU) == 144u);

// Packed 112-byte DDGIParams matching gi_cache_shade.comp / ddgi_trace_hw.comp.
struct TestDdgiParamsGPU
{
    Vector4 GridMinWS = Vector4(0.0f, 0.0f, 0.0f, 6.0f);
    Vector4 GridSizeWS = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
    int32_t ProbeCount[4] = {0, 0, 0, 0};
    Vector4 Params0 = Vector4(1.0f, 1.0f, 0.97f, 1.0f);
    uint32_t Dispatch0[4] = {0u, 64u, 0u, 0u};
    Vector4 Params1 = Vector4(100.0f, 1.0f, 1.0f, 0.0f);
    int32_t GridMinCell[4] = {0, 0, 0, 0};
};
static_assert(sizeof(TestDdgiParamsGPU) == 112u);

float UintToFloatBits(uint32_t bits)
{
    float v = 0.0f;
    std::memcpy(&v, &bits, sizeof(v));
    return v;
}

uint32_t FloatToUintBits(float v)
{
    uint32_t bits = 0u;
    std::memcpy(&bits, &v, sizeof(bits));
    return bits;
}

// CPU mirror of Includes/octahedral_normal.glsl for packing prebaked requests & inspecting payload.
Vector3 OctDecodeCpu(float u, float v)
{
    const float ex = u * 2.0f - 1.0f;
    const float ey = v * 2.0f - 1.0f;
    float nx = ex;
    float ny = ey;
    const float nz = 1.0f - std::fabs(ex) - std::fabs(ey);
    const float t = std::max(-nz, 0.0f);
    nx += (nx >= 0.0f) ? -t : t;
    ny += (ny >= 0.0f) ? -t : t;
    const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
    return len > 1.0e-8f ? Vector3(nx / len, ny / len, nz / len) : Vector3(0.0f, 1.0f, 0.0f);
}

uint32_t PackNormalBodyCpu(const Vector3& nIn, uint32_t bodyId)
{
    const float len = std::sqrt(nIn.x * nIn.x + nIn.y * nIn.y + nIn.z * nIn.z);
    const Vector3 n = len > 1.0e-8f ? Vector3(nIn.x / len, nIn.y / len, nIn.z / len) : Vector3(0.0f, 1.0f, 0.0f);
    const float invL1 = 1.0f / (std::fabs(n.x) + std::fabs(n.y) + std::fabs(n.z));
    const float x = n.x * invL1;
    const float y = n.y * invL1;
    const float z = n.z * invL1;
    const float ex = (z >= 0.0f) ? x : (1.0f - std::fabs(y)) * (x >= 0.0f ? 1.0f : -1.0f);
    const float ey = (z >= 0.0f) ? y : (1.0f - std::fabs(x)) * (y >= 0.0f ? 1.0f : -1.0f);
    const uint32_t ox = static_cast<uint32_t>(std::clamp(std::round((ex * 0.5f + 0.5f) * 4095.0f), 0.0f, 4095.0f));
    const uint32_t oy = static_cast<uint32_t>(std::clamp(std::round((ey * 0.5f + 0.5f) * 4095.0f), 0.0f, 4095.0f));
    return ox | (oy << 12u) | ((bodyId & 0xFFu) << 24u);
}

uint32_t PackRgb9e5Cpu(const ColorLinear& rgb)
{
    const float r = std::clamp(rgb.r, 0.0f, 65408.0f);
    const float g = std::clamp(rgb.g, 0.0f, 65408.0f);
    const float b = std::clamp(rgb.b, 0.0f, 65408.0f);
    const float maxC = std::max({r, g, b});
    if (maxC <= 0.0f)
        return 0u;
    int32_t expShared = std::clamp(std::max(-16, static_cast<int32_t>(std::floor(std::log2(maxC)))) + 16, 0, 31);
    float denom = std::exp2(static_cast<float>(expShared - 24));
    const int32_t maxM = static_cast<int32_t>(std::floor(maxC / denom + 0.5f));
    if (maxM == 512)
    {
        expShared = std::min(expShared + 1, 31);
        denom = std::exp2(static_cast<float>(expShared - 24));
    }
    const uint32_t rm = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(std::floor(r / denom + 0.5f)), 0, 511));
    const uint32_t gm = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(std::floor(g / denom + 0.5f)), 0, 511));
    const uint32_t bm = static_cast<uint32_t>(std::clamp(static_cast<int32_t>(std::floor(b / denom + 0.5f)), 0, 511));
    return rm | (gm << 9u) | (bm << 18u) | (static_cast<uint32_t>(expShared) << 27u);
}

ColorLinear UnpackRgb9e5Cpu(uint32_t p)
{
    const int32_t expShared = static_cast<int32_t>(p >> 27u) - 24;
    const float scale = std::exp2(static_cast<float>(expShared));
    return ColorLinear(static_cast<float>(p & 0x1FFu) * scale,
                       static_cast<float>((p >> 9u) & 0x1FFu) * scale,
                       static_cast<float>((p >> 18u) & 0x1FFu) * scale, 1.0f);
}

float HalfToFloatCpu(uint16_t h)
{
    const uint32_t sign = static_cast<uint32_t>(h >> 15u) << 31u;
    const uint32_t exp = (h >> 10u) & 0x1Fu;
    const uint32_t mant = h & 0x3FFu;
    uint32_t bits = 0u;
    if (exp == 0u)
    {
        if (mant == 0u)
            bits = sign;
        else
        {
            uint32_t m = mant;
            int32_t e = -14;
            while ((m & 0x400u) == 0u)
            {
                m <<= 1u;
                --e;
            }
            m &= 0x3FFu;
            bits = sign | (static_cast<uint32_t>(e + 127) << 23u) | (m << 13u);
        }
    }
    else if (exp == 31u)
    {
        bits = sign | 0x7F800000u | (mant << 13u);
    }
    else
    {
        bits = sign | ((exp + 112u) << 23u) | (mant << 13u);
    }
    return UintToFloatBits(bits);
}

uint16_t FloatToHalfCpu(float f)
{
    const uint32_t bits = FloatToUintBits(f);
    const uint32_t sign = (bits >> 16u) & 0x8000u;
    int32_t exp = static_cast<int32_t>((bits >> 23u) & 0xFFu) - 127 + 15;
    uint32_t mant = bits & 0x7FFFFFu;
    if (exp <= 0)
        return static_cast<uint16_t>(sign);
    if (exp >= 31)
        return static_cast<uint16_t>(sign | 0x7BFFu);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10u) | (mant >> 13u));
}

GIWorldRadianceCache::CacheRequestGPU MakePrebakedRequest(const Vector3& posRelAnchor, const Vector3& normalWS,
                                                          const ColorLinear& diffuse,
                                                          const ColorLinear& emission, uint32_t level = 0u,
                                                          uint32_t subBit = 0u, uint32_t bodyId = 0u)
{
    GIWorldRadianceCache::CacheRequestGPU req{};
    req.PosAndNormalBody =
        Vector4(posRelAnchor.x, posRelAnchor.y, posRelAnchor.z, UintToFloatBits(PackNormalBodyCpu(normalWS, bodyId)));
    req.Meta[0] = 0xFFFFFFFFu;
    const uint32_t r = static_cast<uint32_t>(std::clamp(std::round(diffuse.r * 255.0f), 0.0f, 255.0f));
    const uint32_t g = static_cast<uint32_t>(std::clamp(std::round(diffuse.g * 255.0f), 0.0f, 255.0f));
    const uint32_t b = static_cast<uint32_t>(std::clamp(std::round(diffuse.b * 255.0f), 0.0f, 255.0f));
    const uint32_t rgb24 = r | (g << 8u) | (b << 16u);
    req.Meta[1] = (level & 0xFu) | ((subBit & 1u) << 4u) | 0x20u | (rgb24 << 8u);
    req.Meta[2] = 0u;
    req.Meta[3] = PackRgb9e5Cpu(emission);
    return req;
}

struct DecodedCell
{
    uint32_t Slot = 0u;
    uint32_t CheckHash = 0u;
    Vector3Int SectorOffset{};
    Vector3 LocalInSector{};
    Vector3 NormalWS{};
    uint32_t BodyId = 0u;
    ColorLinear Diffuse{};
    uint32_t Level = 0u;
    uint32_t Flags4 = 0u;
    ColorLinear Emission{};
    float SunVis = 0.0f;
    uint32_t BounceN = 0u;
    uint32_t Gen8 = 0u;
    uint32_t LightN = 0u;
    uint32_t CtrlFlags = 0u;
    ColorLinear LightMean{};
    Vector3 BounceResidual{};
    uint32_t LastResetStamp = 0u;
    ColorLinear ProbeTermP{};
    uint32_t ChangeStamp = 0u;
    uint32_t LastReadStamp = 0u;
    uint32_t SplitPlaneWord = 0u;

    ColorLinear EvaluateIrradianceOverPi(const Vector3& sunDirWS, const ColorLinear& sunRadiance,
                                         float bounceIntensity = 1.0f, float radianceClamp = 100.0f) const
    {
        const float len = std::sqrt(sunDirWS.x * sunDirWS.x + sunDirWS.y * sunDirWS.y + sunDirWS.z * sunDirWS.z);
        const Vector3 toSun = len > 1.0e-8f ? Vector3(-sunDirWS.x / len, -sunDirWS.y / len, -sunDirWS.z / len)
                                            : Vector3(0.0f, 1.0f, 0.0f);
        const float ndotl = std::max(NormalWS.x * toSun.x + NormalWS.y * toSun.y + NormalWS.z * toSun.z, 0.0f);
        const float sunScale = SunVis * ndotl / Mathematics::Pi;
        const float inR = (BounceN == 0u) ? ProbeTermP.r : std::max(0.0f, BounceResidual.x + ProbeTermP.r);
        const float inG = (BounceN == 0u) ? ProbeTermP.g : std::max(0.0f, BounceResidual.y + ProbeTermP.g);
        const float inB = (BounceN == 0u) ? ProbeTermP.b : std::max(0.0f, BounceResidual.z + ProbeTermP.b);
        const float bounceScale = std::max(bounceIntensity, 0.0f);
        const float ar = std::max(Diffuse.r, 0.0f);
        const float ag = std::max(Diffuse.g, 0.0f);
        const float ab = std::max(Diffuse.b, 0.0f);
        const float peak = std::max({ar * bounceScale, ag * bounceScale, ab * bounceScale});
        const float gainScale = (peak > 0.9f) ? (0.9f / peak) : 1.0f;
        float br = inR * (bounceScale * gainScale);
        float bg = inG * (bounceScale * gainScale);
        float bb = inB * (bounceScale * gainScale);
        const float radClamp = std::max(radianceClamp, 0.0f);
        const float luma = 0.2126f * (ar * br) + 0.7152f * (ag * bg) + 0.0722f * (ab * bb);
        const float clampScale = radClamp / std::max(std::max(radClamp, luma), 1.0e-6f);
        br *= clampScale;
        bg *= clampScale;
        bb *= clampScale;
        return ColorLinear(sunRadiance.r * sunScale + LightMean.r + br,
                           sunRadiance.g * sunScale + LightMean.g + bg,
                           sunRadiance.b * sunScale + LightMean.b + bb, 1.0f);
    }

    ColorLinear EvaluateRadiance(const Vector3& sunDirWS, const ColorLinear& sunRadiance,
                                 float bounceIntensity = 1.0f, float radianceClamp = 100.0f) const
    {
        const ColorLinear irr = EvaluateIrradianceOverPi(sunDirWS, sunRadiance, bounceIntensity, radianceClamp);
        return ColorLinear(Emission.r + Diffuse.r * irr.r,
                           Emission.g + Diffuse.g * irr.g,
                           Emission.b + Diffuse.b * irr.b, 1.0f);
    }
};

DecodedCell DecodeCellFromBuffers(uint32_t slot, uint32_t capacity, std::span<const uint32_t> check,
                                  std::span<const uint32_t> payload)
{
    DecodedCell c{};
    c.Slot = slot;
    c.CheckHash = check[slot];
    const uint32_t w0 = payload[0u * capacity + slot];
    const uint32_t w1 = payload[1u * capacity + slot];
    const uint32_t w2 = payload[2u * capacity + slot];
    c.SectorOffset = Vector3Int(static_cast<int32_t>(w0 >> 22u) - 512,
                                static_cast<int32_t>(w1 >> 22u) - 512,
                                static_cast<int32_t>(w2 >> 22u) - 512);
    constexpr float kLocScale = 1024.0f / 4194304.0f;
    c.LocalInSector = Vector3((static_cast<float>(w0 & 0x3FFFFFu) + 0.5f) * kLocScale,
                              (static_cast<float>(w1 & 0x3FFFFFu) + 0.5f) * kLocScale,
                              (static_cast<float>(w2 & 0x3FFFFFu) + 0.5f) * kLocScale);
    const uint32_t p3 = payload[3u * capacity + slot];
    c.NormalWS = OctDecodeCpu(static_cast<float>(p3 & 0xFFFu) / 4095.0f,
                              static_cast<float>((p3 >> 12u) & 0xFFFu) / 4095.0f);
    c.BodyId = (p3 >> 24u) & 0xFFu;
    const uint32_t p4 = payload[4u * capacity + slot];
    c.Diffuse = ColorLinear(static_cast<float>(p4 & 0xFFu) / 255.0f,
                            static_cast<float>((p4 >> 8u) & 0xFFu) / 255.0f,
                            static_cast<float>((p4 >> 16u) & 0xFFu) / 255.0f, 1.0f);
    c.Level = (p4 >> 24u) & 0xFu;
    c.Flags4 = (p4 >> 28u) & 0xFu;
    c.Emission = UnpackRgb9e5Cpu(payload[5u * capacity + slot]);
    const uint32_t p6 = payload[6u * capacity + slot];
    c.SunVis = static_cast<float>(p6 & 0xFFu) / 255.0f;
    c.BounceN = (p6 >> 8u) & 0xFFu;
    c.Gen8 = (p6 >> 16u) & 0xFFu;
    c.LightN = (p6 >> 24u) & 0xFu;
    c.CtrlFlags = p6 & 0xF0000000u;
    c.LightMean = UnpackRgb9e5Cpu(payload[7u * capacity + slot]);
    const uint32_t p8 = payload[8u * capacity + slot];
    const uint32_t p9 = payload[9u * capacity + slot];
    c.BounceResidual = Vector3(HalfToFloatCpu(static_cast<uint16_t>(p8 & 0xFFFFu)),
                               HalfToFloatCpu(static_cast<uint16_t>(p8 >> 16u)),
                               HalfToFloatCpu(static_cast<uint16_t>(p9 & 0xFFFFu)));
    c.LastResetStamp = (p9 >> 16u) & 0xFFFFu;
    c.ProbeTermP = UnpackRgb9e5Cpu(payload[10u * capacity + slot]);
    const uint32_t p11 = payload[11u * capacity + slot];
    c.ChangeStamp = p11 & 0xFFFFu;
    c.LastReadStamp = (p11 >> 16u) & 0xFFFFu;
    c.SplitPlaneWord = payload[12u * capacity + slot];
    return c;
}

Mesh MakeBoxMesh(const Vector3& halfExtents)
{
    Mesh mesh{};
    mesh.Name = "GICacheTestBox";
    mesh.PrimitiveTopology = MeshPrimitiveTopology::Triangles;

    const Vector3 corners[8] = {
        Vector3(-halfExtents.x, -halfExtents.y, -halfExtents.z),
        Vector3(+halfExtents.x, -halfExtents.y, -halfExtents.z),
        Vector3(+halfExtents.x, +halfExtents.y, -halfExtents.z),
        Vector3(-halfExtents.x, +halfExtents.y, -halfExtents.z),
        Vector3(-halfExtents.x, -halfExtents.y, +halfExtents.z),
        Vector3(+halfExtents.x, -halfExtents.y, +halfExtents.z),
        Vector3(+halfExtents.x, +halfExtents.y, +halfExtents.z),
        Vector3(-halfExtents.x, +halfExtents.y, +halfExtents.z),
    };

    const uint32_t faces[6][4] = {
        {0, 1, 2, 3},  // -Z
        {5, 4, 7, 6},  // +Z
        {4, 0, 3, 7},  // -X
        {1, 5, 6, 2},  // +X
        {4, 5, 1, 0},  // -Y
        {3, 2, 6, 7},  // +Y
    };
    const Vector3 normals[6] = {
        Vector3(0.0f, 0.0f, -1.0f),
        Vector3(0.0f, 0.0f, 1.0f),
        Vector3(-1.0f, 0.0f, 0.0f),
        Vector3(1.0f, 0.0f, 0.0f),
        Vector3(0.0f, -1.0f, 0.0f),
        Vector3(0.0f, 1.0f, 0.0f),
    };

    for (uint32_t f = 0u; f < 6u; ++f)
    {
        const uint32_t base = static_cast<uint32_t>(mesh.Vertices.size());
        for (uint32_t v = 0u; v < 4u; ++v)
        {
            Vertex vert{};
            vert.Position[0] = corners[faces[f][v]].x;
            vert.Position[1] = corners[faces[f][v]].y;
            vert.Position[2] = corners[faces[f][v]].z;
            vert.Normal[0] = normals[f].x;
            vert.Normal[1] = normals[f].y;
            vert.Normal[2] = normals[f].z;
            mesh.Vertices.push_back(vert);
        }
        mesh.Indices.push_back(base + 0u);
        mesh.Indices.push_back(base + 1u);
        mesh.Indices.push_back(base + 2u);
        mesh.Indices.push_back(base + 0u);
        mesh.Indices.push_back(base + 2u);
        mesh.Indices.push_back(base + 3u);
    }

    mesh.MinBounds[0] = -halfExtents.x;
    mesh.MinBounds[1] = -halfExtents.y;
    mesh.MinBounds[2] = -halfExtents.z;
    mesh.MaxBounds[0] = halfExtents.x;
    mesh.MaxBounds[1] = halfExtents.y;
    mesh.MaxBounds[2] = halfExtents.z;
    return mesh;
}

Mesh MakeHorizontalQuadMesh(float halfX, float halfZ)
{
    Mesh mesh{};
    mesh.Name = "GICacheTestHorizQuad";
    mesh.PrimitiveTopology = MeshPrimitiveTopology::Triangles;

    const Vector3 pts[4] = {
        Vector3(-halfX, 0.0f, -halfZ),
        Vector3(+halfX, 0.0f, -halfZ),
        Vector3(+halfX, 0.0f, +halfZ),
        Vector3(-halfX, 0.0f, +halfZ),
    };
    for (uint32_t i = 0u; i < 4u; ++i)
    {
        Vertex v{};
        v.Position[0] = pts[i].x;
        v.Position[1] = pts[i].y;
        v.Position[2] = pts[i].z;
        v.Normal[1] = 1.0f;
        mesh.Vertices.push_back(v);
    }
    mesh.Indices = {0u, 2u, 1u, 0u, 3u, 2u};
    mesh.MinBounds[0] = -halfX;
    mesh.MinBounds[1] = 0.0f;
    mesh.MinBounds[2] = -halfZ;
    mesh.MaxBounds[0] = halfX;
    mesh.MaxBounds[1] = 0.0f;
    mesh.MaxBounds[2] = halfZ;
    return mesh;
}

Mesh MakeVerticalWallXMesh(float halfY, float halfZ)
{
    Mesh mesh{};
    mesh.Name = "GICacheTestWallX";
    mesh.PrimitiveTopology = MeshPrimitiveTopology::Triangles;
    const Vector3 pts[4] = {
        Vector3(0.0f, -halfY, -halfZ),
        Vector3(0.0f, +halfY, -halfZ),
        Vector3(0.0f, +halfY, +halfZ),
        Vector3(0.0f, -halfY, +halfZ),
    };
    for (uint32_t i = 0u; i < 4u; ++i)
    {
        Vertex v{};
        v.Position[0] = pts[i].x;
        v.Position[1] = pts[i].y;
        v.Position[2] = pts[i].z;
        v.Normal[0] = 1.0f;
        mesh.Vertices.push_back(v);
    }
    mesh.Indices = {0u, 1u, 2u, 0u, 2u, 3u};
    mesh.MinBounds[0] = 0.0f;
    mesh.MinBounds[1] = -halfY;
    mesh.MinBounds[2] = -halfZ;
    mesh.MaxBounds[0] = 0.0f;
    mesh.MaxBounds[1] = halfY;
    mesh.MaxBounds[2] = halfZ;
    return mesh;
}

GPUInstance MakeSceneInstance(uint32_t meshIdx, uint32_t matIdx, const Vector3& pos, float radius,
                              uint32_t flags = kInstanceFlagCastsShadows,
                              const Vector4& custom0 = Vector4(0.0f, 0.0f, 0.0f, 0.0f))
{
    GPUInstance inst{};
    inst.transform = Matrix4x4::Identity();
    inst.transform[3][0] = pos.x;
    inst.transform[3][1] = pos.y;
    inst.transform[3][2] = pos.z;
    inst.prevTransform = inst.transform;
    inst.normalMatrixCol0 = Vector3(1.0f, 0.0f, 0.0f);
    inst.normalMatrixCol1 = Vector4(0.0f, 1.0f, 0.0f, 0.0f);
    inst.normalMatrixCol2 = Vector4(0.0f, 0.0f, 1.0f, 0.0f);
    inst.meshIndex = meshIdx;
    inst.materialIndex = matIdx;
    inst.flags = flags;
    inst.boundingCenter = pos;
    inst.boundingRadius = radius;
    inst.custom0 = custom0;
    PackSector(0, 0, 0, inst.sectorPacked[0], inst.sectorPacked[1]);
    return inst;
}

MaterialDocument MakeMaterialDoc(const char* name, MaterialAlphaMode alphaMode = MaterialAlphaMode::Opaque)
{
    MaterialDocument doc{};
    doc.schemaVersion = 2;
    doc.materialName = name;
    doc.lightingModel = "StandardPBR";
    doc.surfaceShader = "surfaces/standard_surface.glsl";
    doc.alphaMode = alphaMode;
    doc.properties["baseColor"] = std::vector<float>{0.5f, 0.5f, 0.5f, 1.0f};
    doc.properties["metallic"] = 0.0f;
    doc.properties["roughness"] = 0.8f;
    doc.properties["emissive"] = std::vector<float>{0.0f, 0.0f, 0.0f};
    doc.properties["emissionLuminance"] = 0.0f;
    return doc;
}

class GIWorldRadianceCacheGpuTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Device = CreateRayQueryDevice(/*enableVulkanValidation=*/true);
        if (!m_Device)
            GTEST_SKIP() << "No ray-query GPU device available";
        if (m_Device->GetAPI() == GraphicsAPI::Vulkan && !m_Device->GetValidationStats().Enabled)
            GTEST_SKIP() << "Vulkan validation layer unavailable";
        m_Device->ResetValidationStats();

        m_Services = std::make_unique<RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device.get()));

        m_Persistent = std::make_unique<RG::RGResourcePool>(m_Device.get());
        m_Transient = std::make_unique<RG::RGTransientPool>(m_Device.get());
        m_Upload = std::make_unique<RG::RGUploadRing>(m_Device.get(), 3u, 8u * 1024u * 1024u);
        m_Frame = std::make_unique<RG::RGFrame>(m_Device.get(), m_Persistent.get(), m_Transient.get(), m_Upload.get());

        ASSERT_TRUE(m_Cache.Initialize(m_Device.get()));
        GIWorldRadianceCacheTestAccess::SetTier(m_Cache, GIWorldRadianceCache::Tier::T3);
        ASSERT_TRUE(m_LightGrid.Initialize(m_Device.get()));
        GIWorldLightGridTestAccess::SetTier(m_LightGrid, GIWorldLightGrid::Tier::T3);
    }

    void TearDown() override
    {
        if (!m_Device)
            return;
        m_Device->WaitForIdle();
        m_Cache.Shutdown();
        m_LightGrid.Shutdown();
        m_Frame.reset();
        m_Upload.reset();
        m_Transient.reset();
        m_Persistent.reset();
        for (PipelineHandle p : m_OwnedPipelines)
            if (p.IsValid())
                m_Device->DestroyPipeline(p);
        m_OwnedPipelines.clear();
        for (TextureHandle t : m_OwnedTextures)
            if (t.IsValid())
                m_Device->DestroyTexture(t);
        m_OwnedTextures.clear();
        for (SamplerHandle s : m_OwnedSamplers)
            if (s.IsValid())
                m_Device->DestroySampler(s);
        m_OwnedSamplers.clear();
        for (BufferHandle b : m_OwnedBuffers)
            if (b.IsValid())
                m_Device->DestroyBuffer(b);
        m_OwnedBuffers.clear();
        if (m_Services)
        {
            m_Services->Shutdown();
            m_Services.reset();
        }
        m_Device->WaitForIdle();
        if (m_Device->GetAPI() == GraphicsAPI::Vulkan)
        {
            const ValidationStats stats = m_Device->GetValidationStats();
            EXPECT_TRUE(stats.Enabled);
            EXPECT_EQ(stats.ErrorCount, 0u);
        }
        m_Device->Shutdown();
        m_Device.reset();
    }

    struct CacheReadback
    {
        std::vector<uint32_t> Check;
        std::vector<uint32_t> Payload;
        std::vector<uint32_t> Worklists;
    };

    void ConfigureCompactCache(uint32_t capacity = 4096u, uint32_t maxReqs = 1024u, uint32_t stillBudget = 512u,
                               uint32_t sunModeBudget = 1024u, uint32_t splitBudget = 256u)
    {
        GIWorldRadianceCache::TierConfig cfg{};
        cfg.Capacity = capacity;
        cfg.MaxRequests = maxReqs;
        cfg.StillUpdateBudget = stillBudget;
        cfg.SunModeUpdateBudget = sunModeBudget;
        cfg.SplitBudget = splitBudget;
        cfg.BaseCellSize = 0.25f;
        GIWorldRadianceCacheTestAccess::SetCustomConfig(m_Cache, cfg);
    }

    // Uploads prebaked requests into the current write slot of GICacheRequests, then ingests them
    // on the next frame via DeclarePreTracePasses.
    void InjectRequestsAndIngest(std::span<const GIWorldRadianceCache::CacheRequestGPU> reqs,
                                 const GIWorldRadianceCache::PreTraceInputs& preInputs,
                                 const GIWorldRadianceCache::PostTraceInputs* postInputs = nullptr)
    {
        // Step A: prime persistent buffers and write requests into current frame's write slot.
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const GIWorldRadianceCache::FrameBindings b0 = m_Cache.DeclarePreTracePasses(*m_Frame, preInputs);
        ASSERT_TRUE(b0.Valid);

        const uint32_t writeSlot = b0.CounterSlotCur & 1u;
        const size_t totalBytes = (reqs.size() + 1u) * sizeof(GIWorldRadianceCache::CacheRequestGPU);
        auto reqUpload = m_Frame->AllocUpload(totalBytes, 256u);
        ASSERT_NE(reqUpload.Ptr, nullptr);
        std::memset(reqUpload.Ptr, 0, totalBytes);
        auto* header = static_cast<uint32_t*>(reqUpload.Ptr);
        header[writeSlot] = static_cast<uint32_t>(reqs.size());
        if (!reqs.empty())
        {
            std::memcpy(static_cast<uint8_t*>(reqUpload.Ptr) + sizeof(GIWorldRadianceCache::CacheRequestGPU),
                        reqs.data(), reqs.size() * sizeof(GIWorldRadianceCache::CacheRequestGPU));
        }

        m_Frame->AddPass(
            "Test.UploadCacheRequests", PassPhase::kDefault,
            [b0](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Write(b0.RequestsRG, RG::RGBufferWrite::CopyDst);
            },
            [b0, reqUpload, totalBytes](RG::RGContext& ctx)
            {
                ctx.Cmd->CopyBuffer(reqUpload.Buffer, ctx.GetBuffer(b0.RequestsRG), totalBytes, reqUpload.Offset, 0u);
            });

        m_Frame->Execute();
        m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();

        // Step B: next frame ingests those requests via GI.CacheIngestRequests (+ optional post-trace).
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const GIWorldRadianceCache::FrameBindings b1 = m_Cache.DeclarePreTracePasses(*m_Frame, preInputs);
        ASSERT_TRUE(b1.Valid);
        if (postInputs)
            m_Cache.DeclarePostTracePasses(*m_Frame, b1, *postInputs);
        m_Frame->Execute();
        m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();
    }

    CacheReadback ReadbackCache(const GIWorldRadianceCache::FrameBindings& bindings)
    {
        CacheReadback out{};
        BufferHandle checkRb = m_Device->CreateReadbackBuffer(bindings.CheckBytes, "Test.CacheCheckRb");
        BufferHandle payloadRb = m_Device->CreateReadbackBuffer(bindings.PayloadBytes, "Test.CachePayloadRb");
        BufferHandle wlRb = m_Device->CreateReadbackBuffer(bindings.WorklistsBytes, "Test.CacheWorklistsRb");
        m_OwnedBuffers.push_back(checkRb);
        m_OwnedBuffers.push_back(payloadRb);
        m_OwnedBuffers.push_back(wlRb);

        m_Frame->BeginFrame(++m_RgFrameSeq);
        // Re-import the exact persistent buffers by name via Readback pass.
        const std::string suffix = std::to_string(bindings.WorldId);
        const std::string checkName = "GI.Cache.Check." + suffix;
        const std::string payloadName = "GI.Cache.Payload." + suffix;
        const std::string wlName = "GI.Cache.Worklists." + suffix;
        const uint32_t rwUsage = static_cast<uint32_t>(BufferUsage::Storage) |
                                 static_cast<uint32_t>(BufferUsage::TransferDst) |
                                 static_cast<uint32_t>(BufferUsage::TransferSrc);
        BufferDesc checkDesc{};
        checkDesc.size = bindings.CheckBytes;
        checkDesc.usage = rwUsage;
        checkDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
        checkDesc.debugName = checkName.c_str();
        BufferDesc payloadDesc{};
        payloadDesc.size = bindings.PayloadBytes;
        payloadDesc.usage = rwUsage;
        payloadDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
        payloadDesc.debugName = payloadName.c_str();
        BufferDesc wlDesc{};
        wlDesc.size = bindings.WorklistsBytes;
        wlDesc.usage = rwUsage;
        wlDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
        wlDesc.debugName = wlName.c_str();

        const RG::RGBuffer cRG = m_Frame->ImportPersistentBuffer(checkName.c_str(), checkDesc);
        const RG::RGBuffer pRG = m_Frame->ImportPersistentBuffer(payloadName.c_str(), payloadDesc);
        const RG::RGBuffer wRG = m_Frame->ImportPersistentBuffer(wlName.c_str(), wlDesc);
        const RG::RGBuffer cDst = m_Frame->ImportExternalBuffer("Test.CacheCheckRb", checkRb, bindings.CheckBytes);
        const RG::RGBuffer pDst = m_Frame->ImportExternalBuffer("Test.CachePayloadRb", payloadRb, bindings.PayloadBytes);
        const RG::RGBuffer wDst = m_Frame->ImportExternalBuffer("Test.CacheWorklistsRb", wlRb, bindings.WorklistsBytes);

        m_Frame->AddPass(
            "Test.ReadbackRadianceCache", PassPhase::kDefault,
            [cRG, pRG, wRG, cDst, pDst, wDst](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Read(cRG, RG::RGBufferRead::CopySrc);
                p.Write(cDst, RG::RGBufferWrite::CopyDst);
                p.Read(pRG, RG::RGBufferRead::CopySrc);
                p.Write(pDst, RG::RGBufferWrite::CopyDst);
                p.Read(wRG, RG::RGBufferRead::CopySrc);
                p.Write(wDst, RG::RGBufferWrite::CopyDst);
            },
            [cRG, pRG, wRG, checkRb, payloadRb, wlRb, bindings](RG::RGContext& ctx)
            {
                ctx.Cmd->CopyBuffer(ctx.GetBuffer(cRG), checkRb, bindings.CheckBytes);
                ctx.Cmd->CopyBuffer(ctx.GetBuffer(pRG), payloadRb, bindings.PayloadBytes);
                ctx.Cmd->CopyBuffer(ctx.GetBuffer(wRG), wlRb, bindings.WorklistsBytes);
            });

        m_Frame->Execute();
        m_Device->WaitForIdle();

        out.Check.resize(bindings.CheckBytes / sizeof(uint32_t));
        if (void* mapped = m_Device->MapBuffer(checkRb))
        {
            std::memcpy(out.Check.data(), mapped, bindings.CheckBytes);
            m_Device->UnmapBuffer(checkRb);
        }
        out.Payload.resize(bindings.PayloadBytes / sizeof(uint32_t));
        if (void* mapped = m_Device->MapBuffer(payloadRb))
        {
            std::memcpy(out.Payload.data(), mapped, bindings.PayloadBytes);
            m_Device->UnmapBuffer(payloadRb);
        }
        out.Worklists.resize(bindings.WorklistsBytes / sizeof(uint32_t));
        if (void* mapped = m_Device->MapBuffer(wlRb))
        {
            std::memcpy(out.Worklists.data(), mapped, bindings.WorklistsBytes);
            m_Device->UnmapBuffer(wlRb);
        }
        return out;
    }

    // Builds BLASes & TLAS via SceneAccelerationStructureService + GITraceSceneService.
    void BuildTraceScene(GITraceSceneService& traceScene, SceneAccelerationStructureService* sceneAS,
                         const Vector3Int& anchorSector = Vector3Int{0, 0, 0})
    {
        GPUScene& scene = *m_Services->GetGPUScene();
        scene.BeginFrame();
        traceScene.BeginFrame(1.0f);
        for (uint32_t step = 0u; step < 3u; ++step)
        {
            sceneAS->BeginFrame();
            m_Frame->BeginFrame(++m_RgFrameSeq);
            GITraceSceneService::ViewpointTickDesc vp{};
            vp.ViewpointIndex = 0u;
            vp.AnchorSector = anchorSector;
            vp.AnyBlasBecameReady = sceneAS->BlasBecameReadyThisFrame();
            vp.Instances = scene.GetInstances();
            traceScene.TickViewpoint(*m_Frame, vp);
            m_Frame->Execute();
            m_Device->WaitForIdle();
        }
    }

    GIWorldRadianceCache::PostTraceInputs MakeScenePostInputs(GITraceSceneService& traceScene,
                                                              SceneAccelerationStructureService* sceneAS)
    {
        GPUScene& scene = *m_Services->GetGPUScene();
        GIWorldRadianceCache::PostTraceInputs post{};
        post.TlasSlot = traceScene.GetTlasSlot(0u);
        post.TlasRG = m_Frame->ImportAccelerationStructure("Test.GI.TLAS", post.TlasSlot);
        post.GpuInstanceBuffer = scene.GetInstanceBuffer();
        post.GpuInstanceBytes =
            std::max<size_t>(scene.GetInstances().size(), 1u) * sizeof(GPUInstance);
        post.GpuInstancesRG = scene.ImportFrameResources(*m_Frame).Instances;
        post.MeshGeomBuffer = sceneAS->PublishMeshGeometry();
        post.MeshGeomBytes = sceneAS->GetMeshGeometryCapacityBytes();
        return post;
    }

    uint32_t RunSlotLookupQuery(ComputePipelineId lookupPipe, const DescriptorSetLayoutDesc& lookupLayout,
                                const ShaderMeta* metaPtr, uint32_t qHash1, uint32_t qCheck)
    {
        BufferHandle outRb = CreateStorageReadbackBuffer(*m_Device, 16u, "Test.LookupOutRb");
        m_OwnedBuffers.push_back(outRb);
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const std::string checkName = "GI.Cache.Check.7";
        const std::string payloadName = "GI.Cache.Payload.7";
        const uint32_t rwUsage = static_cast<uint32_t>(BufferUsage::Storage) |
                                 static_cast<uint32_t>(BufferUsage::TransferDst) |
                                 static_cast<uint32_t>(BufferUsage::TransferSrc);
        BufferDesc cDesc{};
        cDesc.size = 1024u * 4u;
        cDesc.usage = rwUsage;
        cDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
        cDesc.debugName = checkName.c_str();
        BufferDesc pDesc{};
        pDesc.size = 1024u * 52u;
        pDesc.usage = rwUsage;
        pDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
        pDesc.debugName = payloadName.c_str();
        const RG::RGBuffer cRG = m_Frame->ImportPersistentBuffer(checkName.c_str(), cDesc);
        const RG::RGBuffer pRG = m_Frame->ImportPersistentBuffer(payloadName.c_str(), pDesc);
        const RG::RGBuffer outRG = m_Frame->ImportExternalBuffer("Test.LookupOutRb", outRb, 16u);

        auto paramsUp = m_Frame->AllocUpload<GIWorldRadianceCache::ParamsGPU>();
        *paramsUp.Ptr = GIWorldRadianceCache::ParamsGPU{};
        paramsUp.Ptr->Config[0] = 1024u;
        paramsUp.Ptr->Misc[2] = 1u;

        auto qUp = m_Frame->AllocUpload(16u, 256u);
        auto* qp = static_cast<uint32_t*>(qUp.Ptr);
        qp[0] = qHash1;
        qp[1] = qCheck;

        m_Frame->AddComputePass(
            "Test.LookupProbe", PassPhase::kDefault,
            [cRG, pRG, outRG](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Read(cRG, RG::RGBufferRead::Storage);
                p.Read(pRG, RG::RGBufferRead::Storage);
                p.Write(outRG, RG::RGBufferWrite::Storage);
            },
            [lookupPipe, lookupLayout, metaPtr, paramsUp, cRG, pRG, qUp, outRb](RG::RGContext& ctx)
            {
                auto* dev = ctx.GetDevice();
                DescriptorSetDesc dsd{};
                dsd.layout = lookupLayout;
                dsd.transient = true;
                dsd.debugName = "Test.Lookup.Set0";
                auto ds = dev->CreateDescriptorSet(dsd);
                NamedDescriptorWriter wd(dev, ds, *metaPtr, 0u);
                wd.AddUniformBuffer("GICacheParams", paramsUp.Buffer, paramsUp.Offset,
                                    sizeof(GIWorldRadianceCache::ParamsGPU));
                wd.AddStorageBuffer("GICacheCheck", ctx.GetBuffer(cRG), 0u, 1024u * 4u);
                wd.AddStorageBuffer("GICachePayload", ctx.GetBuffer(pRG), 0u, 1024u * 52u);
                wd.AddStorageBuffer("QueryKeys", qUp.Buffer, qUp.Offset, 16u);
                wd.AddStorageBuffer("QueryOut", outRb, 0u, 16u);
                wd.Flush();
                PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(lookupPipe);
                ctx.Cmd->SetPipeline(pipe);
                ctx.Cmd->BindDescriptorSet(0u, ds, pipe);
                ctx.Cmd->Dispatch(1u, 1u, 1u);
            });
        m_Frame->Execute();
        m_Device->WaitForIdle();

        uint32_t foundSlot = 0xFFFFFFFFu;
        if (void* mapped = m_Device->MapBuffer(outRb))
        {
            std::memcpy(&foundSlot, mapped, sizeof(uint32_t));
            m_Device->UnmapBuffer(outRb);
        }
        return foundSlot;
    }

    void UploadTestProbeAtlases(TextureHandle irrTex, TextureHandle depthTex, float litRoomIrr)
    {
        constexpr uint32_t kRowPitch = 256u;
        constexpr uint32_t kTotalBytes = kRowPitch * 8u;
        auto irrUp = m_Frame->AllocUpload(kTotalBytes, 256u);
        auto depUp = m_Frame->AllocUpload(kTotalBytes, 256u);
        std::memset(irrUp.Ptr, 0, kTotalBytes);
        std::memset(depUp.Ptr, 0, kTotalBytes);
        const uint16_t hZero = FloatToHalfCpu(0.0f);
        const uint16_t hOne = FloatToHalfCpu(1.0f);
        const uint16_t hLit = FloatToHalfCpu(litRoomIrr);
        const uint16_t hVisDist = FloatToHalfCpu(4.0f);
        const uint16_t hVisDistSq = FloatToHalfCpu(16.0f);
        const uint16_t hWallDist = FloatToHalfCpu(0.05f);
        const uint16_t hWallDistSq = FloatToHalfCpu(0.0025f);
        for (uint32_t y = 0u; y < 8u; ++y)
        {
            auto* irrRow = reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(irrUp.Ptr) + y * kRowPitch);
            auto* depRow = reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(depUp.Ptr) + y * kRowPitch);
            for (uint32_t x = 0u; x < 16u; ++x)
            {
                const bool isLitProbe = x >= 8u;
                const uint16_t iv = isLitProbe ? hLit : hZero;
                irrRow[x * 4u + 0u] = iv;
                irrRow[x * 4u + 1u] = iv;
                irrRow[x * 4u + 2u] = iv;
                irrRow[x * 4u + 3u] = hOne;
                depRow[x * 4u + 0u] = isLitProbe ? hWallDist : hVisDist;
                depRow[x * 4u + 1u] = isLitProbe ? hWallDistSq : hVisDistSq;
                depRow[x * 4u + 2u] = hZero;
                depRow[x * 4u + 3u] = hOne;
            }
        }
        const RG::RGTexture irrRG =
            m_Frame->ImportExternalTexture("Test.ProbeIrr", irrTex, ResourceState::Undefined,
                                           TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);
        const RG::RGTexture depRG =
            m_Frame->ImportExternalTexture("Test.ProbeDep", depthTex, ResourceState::Undefined,
                                           TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);
        m_Frame->AddPass(
            "Test.UploadProbeAtlases", PassPhase::kEarlySetup,
            [irrRG, depRG](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Write(irrRG, RG::RGTextureWrite::CopyDst);
                p.Write(depRG, RG::RGTextureWrite::CopyDst);
            },
            [irrUp, depUp, irrTex, depthTex](RG::RGContext& ctx)
            {
                ctx.Cmd->CopyBufferToTextureSubresource(irrUp.Buffer, irrTex, 0u, 0u, 16u, 8u, irrUp.Offset, 256u);
                ctx.Cmd->CopyBufferToTextureSubresource(depUp.Buffer, depthTex, 0u, 0u, 16u, 8u, depUp.Offset, 256u);
            });
    }

    GIWorldRadianceCache::FrameBindings RunProbeTermShadeFrame(
        const GIWorldRadianceCache::PreTraceInputs& pre, GITraceSceneService& traceScene,
        SceneAccelerationStructureService* sceneAS, TextureHandle irrTex, TextureHandle depthTex,
        SamplerHandle sampler, float litRoomIrr)
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        UploadTestProbeAtlases(irrTex, depthTex, litRoomIrr);
        const GIWorldRadianceCache::FrameBindings b = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
        GIWorldRadianceCache::PostTraceInputs post = MakeScenePostInputs(traceScene, sceneAS);

        auto ddgiUp = m_Frame->AllocUpload<TestDdgiParamsGPU>();
        TestDdgiParamsGPU dp{};
        dp.GridMinWS = Vector4(0.0f, 0.0f, -1.0f, 6.0f);
        dp.GridSizeWS = Vector4(2.0f, 2.0f, 2.0f, 1.0f);
        dp.ProbeCount[0] = 2;
        dp.ProbeCount[1] = 1;
        dp.ProbeCount[2] = 1;
        dp.ProbeCount[3] = 2;
        dp.Params0 = Vector4(2.0f, 1.0f, 0.97f, 1.0f);
        dp.Params1 = Vector4(100.0f, 1.0f, 0.0f, 1.0f);
        *ddgiUp.Ptr = dp;

        auto probeStateUp = m_Frame->AllocUpload(sizeof(Vector4) * 2u, 256u);
        auto* ps = static_cast<Vector4*>(probeStateUp.Ptr);
        ps[0] = Vector4(0.0f, 0.0f, 0.0f, 1.0f);
        ps[1] = Vector4(0.0f, 0.0f, 0.0f, 1.0f);

        post.DdgiParamsBuffer = ddgiUp.Buffer;
        post.DdgiParamsOffset = ddgiUp.Offset;
        post.DdgiParamsBytes = sizeof(TestDdgiParamsGPU);
        post.ProbeStateBuffer = probeStateUp.Buffer;
        post.ProbeStateOffset = probeStateUp.Offset;
        post.ProbeStateBytes = sizeof(Vector4) * 2u;
        post.PrevIrradianceAtlas = irrTex;
        post.PrevDepthAtlas = depthTex;
        post.AtlasSampler = sampler;
        post.PrevIrradianceRG = m_Frame->ImportExternalTexture("Test.ProbeIrr", irrTex, ResourceState::CopyDest,
                                                               TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);
        post.PrevDepthRG = m_Frame->ImportExternalTexture("Test.ProbeDep", depthTex, ResourceState::CopyDest,
                                                          TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);

        m_Cache.DeclarePostTracePasses(*m_Frame, b, post);
        m_Frame->Execute();
        m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();
        return b;
    }

    GIWorldRadianceCache::FrameBindings RunSinglePointLightFrame(
        const GIWorldRadianceCache::PreTraceInputs& pre, GITraceSceneService& traceScene,
        SceneAccelerationStructureService* sceneAS, const Vector3& lightPos, float intensity)
    {
        GIWorldLightGrid::LightInput lIn{};
        lIn.StableKey = 777u;
        lIn.LightIndex = 0u;
        lIn.Type = 1u;  // Point light
        lIn.PositionWS = lightPos;
        lIn.Range = 12.0f;
        lIn.Color = ColorLinear(1.0f, 1.0f, 1.0f, 1.0f);
        lIn.Intensity = intensity;
        lIn.CastsLight = true;

        m_Frame->BeginFrame(++m_RgFrameSeq);
        const std::array<GIWorldLightGrid::LightInput, 1> lights = {lIn};
        const GIWorldLightGrid::FrameBindings lgBindings =
            m_LightGrid.DeclareBuildPassWithLights(*m_Frame, lights, Vector3(0.0f, 0.0f, 0.0f), 71u);
        const GIWorldRadianceCache::FrameBindings cBindings = m_Cache.DeclarePreTracePasses(*m_Frame, pre);

        const size_t lightBytes = 16u + sizeof(TestPackedLightGPU);
        auto lightUp = m_Frame->AllocUpload(lightBytes, 256u);
        std::memset(lightUp.Ptr, 0, lightBytes);
        *static_cast<uint32_t*>(lightUp.Ptr) = 1u;
        TestPackedLightGPU pl{};
        pl.Type = 1u;
        pl.CastsShadows = 1u;
        pl.CastsLight = 1u;
        pl.PosRange = Vector4(lightPos.x, lightPos.y, lightPos.z, 12.0f);
        pl.DirIntensity = Vector4(0.0f, -1.0f, 0.0f, intensity);
        pl.ColorAreaWidth = Vector4(1.0f, 1.0f, 1.0f, 1.0f);
        pl.AreaParams = Vector4(1.0f, 0.5f, 2.0f, 1.0f);
        std::memcpy(static_cast<uint8_t*>(lightUp.Ptr) + 16u, &pl, sizeof(pl));

        GIWorldRadianceCache::PostTraceInputs post = MakeScenePostInputs(traceScene, sceneAS);
        post.LightGrid = lgBindings;
        post.LightBuffer = lightUp.Buffer;
        post.LightOffset = lightUp.Offset;
        post.LightBytes = lightBytes;
        m_Cache.DeclarePostTracePasses(*m_Frame, cBindings, post);

        m_Frame->Execute();
        m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();
        return cBindings;
    }

    std::unique_ptr<IDevice> m_Device;
    std::unique_ptr<RenderServices> m_Services;
    std::unique_ptr<RG::RGResourcePool> m_Persistent;
    std::unique_ptr<RG::RGTransientPool> m_Transient;
    std::unique_ptr<RG::RGUploadRing> m_Upload;
    std::unique_ptr<RG::RGFrame> m_Frame;
    GIWorldRadianceCache m_Cache;
    GIWorldLightGrid m_LightGrid;
    std::vector<BufferHandle> m_OwnedBuffers;
    std::vector<TextureHandle> m_OwnedTextures;
    std::vector<SamplerHandle> m_OwnedSamplers;
    std::vector<PipelineHandle> m_OwnedPipelines;
    uint64_t m_RgFrameSeq = 0u;
};

}  // namespace

// ============================================================================
// CPU Unit Tests (Memory Gate, Tier Configs, Sun Mode Curve, Per-World State)
// ============================================================================

TEST(GIWorldRadianceCacheUnitTests, TierConfigsAndExactTier3MemoryUnder81MiB)
{
    constexpr uint64_t kMiB = 1024ull * 1024ull;
    GIWorldRadianceCache cache;
    GIWorldLightGrid lightGrid;

    GIWorldRadianceCacheTestAccess::SetTier(cache, GIWorldRadianceCache::Tier::T3);
    GIWorldLightGridTestAccess::SetTier(lightGrid, GIWorldLightGrid::Tier::T3);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetConfig(cache).Capacity, 1u << 20u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetConfig(cache).MaxRequests, 4096u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetConfig(cache).StillUpdateBudget, 20000u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetConfig(cache).SunModeUpdateBudget, 40000u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetConfig(cache).SplitBudget, 2000u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetCheckBytes(cache), 4ull * kMiB);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetPayloadBytes(cache), 52ull * kMiB);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetCheckBytes(cache) +
                  GIWorldRadianceCacheTestAccess::GetPayloadBytes(cache),
              56ull * kMiB);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetRequestBufferBytes(cache), 4097ull * 32ull);

    // Exact combined Tier 3 byte count: Atlas (768 layers + 1024-mat table) + LightGrid + RadianceCache.
    EXPECT_EQ(lightGrid.GetTotalGpuBytes(), 0u) << "Inactive GIWorldLightGrid must report 0 live bytes";
    EXPECT_EQ(cache.GetTotalGpuBytes(), 0u) << "Inactive GIWorldRadianceCache must report 0 live bytes";
    const uint64_t atlasMaxT3Bytes =
        static_cast<uint64_t>(DDGIMaterialMapAtlas::kTier3MaxLayers) * DDGIMaterialMapAtlas::kBytesPerLayer +
        1024ull * 32ull + 1024ull * 4ull;
    const uint64_t lightGridT3Bytes = GIWorldLightGridTestAccess::GetPerWorldGpuBytes(lightGrid);
    const uint64_t radianceCacheT3Bytes = GIWorldRadianceCacheTestAccess::GetPerWorldGpuBytes(cache);
    const uint64_t totalTier3Bytes = atlasMaxT3Bytes + lightGridT3Bytes + radianceCacheT3Bytes;

    EXPECT_LE(totalTier3Bytes, GIWorldRadianceCache::kTier3MemoryBudgetBytes)
        << "Tier 3 total = " << totalTier3Bytes << " B ("
        << (static_cast<double>(totalTier3Bytes) / static_cast<double>(kMiB)) << " MiB) exceeds 81.00 MiB";

    GIWorldRadianceCacheTestAccess::SetTier(cache, GIWorldRadianceCache::Tier::T2);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetConfig(cache).Capacity, 1u << 19u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetCheckBytes(cache) +
                  GIWorldRadianceCacheTestAccess::GetPayloadBytes(cache),
              28ull * kMiB);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetConfig(cache).StillUpdateBudget, 10000u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetConfig(cache).SunModeUpdateBudget, 20000u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetConfig(cache).SplitBudget, 1000u);

    GIWorldRadianceCacheTestAccess::SetTier(cache, GIWorldRadianceCache::Tier::T1);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetConfig(cache).Capacity, 1u << 18u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetCheckBytes(cache) +
                  GIWorldRadianceCacheTestAccess::GetPayloadBytes(cache),
              14ull * kMiB);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetConfig(cache).StillUpdateBudget, 4000u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetConfig(cache).SunModeUpdateBudget, 8000u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetConfig(cache).SplitBudget, 400u);

    GIWorldRadianceCacheTestAccess::SetTier(cache, GIWorldRadianceCache::Tier::T0);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetConfig(cache).Capacity, 0u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetPerWorldGpuBytes(cache), 0u);
    EXPECT_EQ(cache.GetTotalGpuBytes(), 0u);
}

TEST(GIWorldRadianceCacheUnitTests, SelectTierForCapabilitiesCoversAllDeviceClasses)
{
    constexpr uint64_t kGiB = 1024ull * 1024ull * 1024ull;
    RenderingDeviceCapabilities caps{};
    caps.supportsBindlessResources = false;
    caps.supportsRayQuery = false;
    caps.maxTextureArrayLayers = 2048u;
    caps.dedicatedVideoMemory = 16ull * kGiB;
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::SelectTierForCapabilities(caps), GIWorldRadianceCache::Tier::T0);

    caps.supportsBindlessResources = true;
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::SelectTierForCapabilities(caps), GIWorldRadianceCache::Tier::T1);

    caps.supportsRayQuery = true;
    caps.dedicatedVideoMemory = 8ull * kGiB;
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::SelectTierForCapabilities(caps), GIWorldRadianceCache::Tier::T2);

    caps.dedicatedVideoMemory = 16ull * kGiB;
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::SelectTierForCapabilities(caps), GIWorldRadianceCache::Tier::T3);
}

TEST(GIWorldRadianceCacheUnitTests, BounceCapFollowsSunAngularSpeed)
{
    EXPECT_FLOAT_EQ(GIWorldRadianceCacheTestAccess::ComputeBounceCap(0.0f), 32.0f);
    EXPECT_FLOAT_EQ(GIWorldRadianceCacheTestAccess::ComputeBounceCap(0.02f), 32.0f);
    EXPECT_FLOAT_EQ(GIWorldRadianceCacheTestAccess::ComputeBounceCap(0.25f), 32.0f);
    EXPECT_NEAR(GIWorldRadianceCacheTestAccess::ComputeBounceCap(0.68f), 1.0f + 21.0f / 0.68f, 1.0e-4f);
    EXPECT_FLOAT_EQ(GIWorldRadianceCacheTestAccess::ComputeBounceCap(1.0f), 22.0f);
    EXPECT_FLOAT_EQ(GIWorldRadianceCacheTestAccess::ComputeBounceCap(3.0f), 8.0f);
    EXPECT_FLOAT_EQ(GIWorldRadianceCacheTestAccess::ComputeBounceCap(12.0f), 8.0f);
}

TEST(GIWorldRadianceCacheUnitTests, PerWorldStateIsolationRemovalAndIdlePruneAfter300Frames)
{
    GIWorldRadianceCache cache;
    GIWorldRadianceCacheTestAccess::SetFrameIndex(cache, 101u, 17u);
    GIWorldRadianceCacheTestAccess::SetFrameIndex(cache, 202u, 42u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetWorldCount(cache), 2u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetFrameIndex(cache, 101u), 17u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetFrameIndex(cache, 202u), 42u);

    cache.RemoveWorld(101u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetWorldCount(cache), 1u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetFrameIndex(cache, 101u), 0u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetFrameIndex(cache, 202u), 42u);

    GIWorldRadianceCacheTestAccess::AdvanceGlobalTickAndPrune(cache, GIWorldRadianceCache::kWorldMaxIdleFrames);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetWorldCount(cache), 1u);
    GIWorldRadianceCacheTestAccess::AdvanceGlobalTickAndPrune(cache, 1u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetWorldCount(cache), 0u);
}

// ============================================================================
// GPU Test 1: 100,000-Thread 32-bit atomicCompSwap Concurrent Insert Race
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, Concurrent100kThread32BitCasInsertRaceZeroLostZeroDuplicates)
{
#ifndef GE_RENDERER_REPO_ROOT
    GTEST_SKIP() << "GE_RENDERER_REPO_ROOT not defined";
#else
    static constexpr const char* kRaceShader = R"(
#version 460
#define GE_GI_CACHE_PARAMS_BINDING 0
#define GE_GI_CACHE_CHECK_BINDING 1
#define GE_GI_CACHE_PAYLOAD_BINDING 2
#include "Includes/gi_cache_common.glsl"

layout(std430, set = 0, binding = 3) buffer RaceResults
{
    uvec2 ge_results[];  // x = returned slot, y = inserted (1 or 0)
};

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;

void main()
{
    uint tid = gl_GlobalInvocationID.x;
    if (tid >= GICacheParams.uMisc.z)
        return;

    // 100,000 threads race on 50,000 unique keys (2 threads per key).
    uint keyId = tid >> 1u;
    uint gx = keyId & 0x3Fu;
    uint gy = (keyId >> 6u) & 0x3Fu;
    uint gz = (keyId >> 12u) & 0x3Fu;
    uvec4 kw = GE_GICachePackKeyWords(0u, 0u, 2u, 0u, ivec3(0, 0, 0), uvec3(gx, gy, gz));
    uint h1, chk;
    GE_GICacheHashKey(kw, h1, chk);

    bool inserted = false;
    uint slot = GE_GICacheFindOrInsertSlot(h1, chk, GICacheParams.uConfig.x, inserted);
    ge_results[tid] = uvec2(slot, inserted ? 1u : 0u);
}
)";

    ShaderProgramCompileResult compiled{};
    std::string err;
    ASSERT_TRUE(CompileInlineComputeWithEngineIncludes(*m_Device, kRaceShader, "gi_cache_cas_race.comp",
                                                       compiled, err))
        << err;

    ComputePipelineDesc cpd{};
    cpd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(compiled.stageBytes.at("cs"));
    cpd.DebugName = "Test.GICacheCasRace";
    DescriptorSetLayoutDesc set0Layout{};
    MaterialHelper::ApplyShaderMetaToComputeDesc(
        *m_Device, compiled.meta, cpd, MaterialBuilder::MergeMode::Auto, {true, 128},
        [&set0Layout](uint32_t setIdx, DescriptorSetLayoutDesc& dsl)
        {
            if (setIdx == 0u)
                set0Layout = dsl;
        },
        &err);
    const ComputePipelineId pipeId = m_Device->InternComputePipeline(std::move(cpd));
    ASSERT_TRUE(pipeId.IsValid());

    constexpr uint32_t kCapacity = 1u << 20u;  // Exact T3 table capacity (1,048,576 slots)
    constexpr uint32_t kThreads = 100000u;
    constexpr uint32_t kUniqueKeys = kThreads / 2u;
    const uint64_t checkBytes = static_cast<uint64_t>(kCapacity) * sizeof(uint32_t);
    const uint64_t resultsBytes = static_cast<uint64_t>(kThreads) * sizeof(uint32_t) * 2u;

    BufferDesc rwDesc{};
    rwDesc.usage = static_cast<uint32_t>(BufferUsage::Storage) |
                   static_cast<uint32_t>(BufferUsage::TransferDst) |
                   static_cast<uint32_t>(BufferUsage::TransferSrc);
    rwDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;

    rwDesc.size = checkBytes;
    rwDesc.debugName = "Test.Race.Check";
    BufferHandle checkRb = m_Device->CreateReadbackBuffer(checkBytes, "Test.Race.CheckRb");
    BufferHandle resultsRb = m_Device->CreateReadbackBuffer(resultsBytes, "Test.Race.ResultsRb");
    m_OwnedBuffers.push_back(checkRb);
    m_OwnedBuffers.push_back(resultsRb);

    m_Frame->BeginFrame(++m_RgFrameSeq);
    const RG::RGBuffer checkRG = m_Frame->ImportPersistentBuffer("Test.Race.Check", rwDesc);
    m_Frame->AddBufferZeroInit(checkRG, "Test.Race.ZeroCheck");

    BufferDesc payloadDesc = rwDesc;
    payloadDesc.size = 64u;
    payloadDesc.debugName = "Test.Race.Payload";
    const RG::RGBuffer payloadRG = m_Frame->ImportPersistentBuffer("Test.Race.Payload", payloadDesc);

    BufferDesc resDesc = rwDesc;
    resDesc.size = resultsBytes;
    resDesc.debugName = "Test.Race.Results";
    const RG::RGBuffer resRG = m_Frame->ImportPersistentBuffer("Test.Race.Results", resDesc);
    m_Frame->AddBufferZeroInit(resRG, "Test.Race.ZeroResults");

    auto paramsUp = m_Frame->AllocUpload<GIWorldRadianceCache::ParamsGPU>();
    ASSERT_TRUE(paramsUp.Valid());
    *paramsUp.Ptr = GIWorldRadianceCache::ParamsGPU{};
    paramsUp.Ptr->Config[0] = kCapacity;
    paramsUp.Ptr->Misc[2] = kThreads;

    const ShaderMeta* metaPtr = &compiled.meta;
    m_Frame->AddComputePass(
        "Test.RaceDispatch", PassPhase::kDefault,
        [checkRG, payloadRG, resRG](RG::RGPassBuilder& p)
        {
            p.PreventCulling();
            p.Read(checkRG, RG::RGBufferRead::Storage);
            p.Write(checkRG, RG::RGBufferWrite::Storage);
            p.Write(payloadRG, RG::RGBufferWrite::Storage);
            p.Write(resRG, RG::RGBufferWrite::Storage);
        },
        [pipeId, set0Layout, metaPtr, paramsUp, checkRG, payloadRG, resRG](RG::RGContext& ctx)
        {
            auto* dev = ctx.GetDevice();
            DescriptorSetDesc dsd{};
            dsd.layout = set0Layout;
            dsd.transient = true;
            dsd.debugName = "Test.Race.Set0";
            auto ds = dev->CreateDescriptorSet(dsd);
            NamedDescriptorWriter wd(dev, ds, *metaPtr, 0u);
            wd.AddUniformBuffer("GICacheParams", paramsUp.Buffer, paramsUp.Offset,
                                sizeof(GIWorldRadianceCache::ParamsGPU));
            wd.AddStorageBuffer("GICacheCheck", ctx.GetBuffer(checkRG), 0u, checkBytes);
            wd.AddStorageBuffer("GICachePayload", ctx.GetBuffer(payloadRG), 0u, 64u);
            wd.AddStorageBuffer("RaceResults", ctx.GetBuffer(resRG), 0u, resultsBytes);
            wd.Flush();
            PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(pipeId);
            ASSERT_TRUE(pipe.IsValid());
            ctx.Cmd->SetPipeline(pipe);
            ctx.Cmd->BindDescriptorSet(0u, ds, pipe);
            ctx.Cmd->Dispatch((kThreads + 63u) / 64u, 1u, 1u);
        });

    const RG::RGBuffer checkRbRG = m_Frame->ImportExternalBuffer("Test.Race.CheckRb", checkRb, checkBytes);
    const RG::RGBuffer resRbRG = m_Frame->ImportExternalBuffer("Test.Race.ResultsRb", resultsRb, resultsBytes);
    m_Frame->AddPass(
        "Test.RaceReadback", PassPhase::kDefault,
        [checkRG, resRG, checkRbRG, resRbRG](RG::RGPassBuilder& p)
        {
            p.PreventCulling();
            p.Read(checkRG, RG::RGBufferRead::CopySrc);
            p.Write(checkRbRG, RG::RGBufferWrite::CopyDst);
            p.Read(resRG, RG::RGBufferRead::CopySrc);
            p.Write(resRbRG, RG::RGBufferWrite::CopyDst);
        },
        [checkRG, resRG, checkRb, resultsRb](RG::RGContext& ctx)
        {
            ctx.Cmd->CopyBuffer(ctx.GetBuffer(checkRG), checkRb, checkBytes);
            ctx.Cmd->CopyBuffer(ctx.GetBuffer(resRG), resultsRb, resultsBytes);
        });

    m_Frame->Execute();
    m_Device->WaitForIdle();

    std::vector<uint32_t> checkData(kCapacity, 0u);
    std::vector<uint32_t> resData(kThreads * 2u, 0u);
    if (void* mapped = m_Device->MapBuffer(checkRb))
    {
        std::memcpy(checkData.data(), mapped, checkBytes);
        m_Device->UnmapBuffer(checkRb);
    }
    if (void* mapped = m_Device->MapBuffer(resultsRb))
    {
        std::memcpy(resData.data(), mapped, resultsBytes);
        m_Device->UnmapBuffer(resultsRb);
    }

    uint32_t occupied = 0u;
    for (uint32_t c : checkData)
    {
        if (c != kEmptySlot)
        {
            EXPECT_NE(c, kTombstoneSlot);
            ++occupied;
        }
    }

    uint32_t lost = 0u;
    uint32_t duplicateWinners = 0u;
    uint32_t slotMismatch = 0u;
    for (uint32_t k = 0u; k < kUniqueKeys; ++k)
    {
        const uint32_t s0 = resData[(2u * k) * 2u + 0u];
        const uint32_t i0 = resData[(2u * k) * 2u + 1u];
        const uint32_t s1 = resData[(2u * k + 1u) * 2u + 0u];
        const uint32_t i1 = resData[(2u * k + 1u) * 2u + 1u];
        if (s0 >= kCapacity || s1 >= kCapacity)
            ++lost;
        if (s0 != s1)
            ++slotMismatch;
        if (i0 + i1 != 1u)
            ++duplicateWinners;
    }

    EXPECT_EQ(lost, 0u) << "lost entries in 100k-thread CAS insert race";
    EXPECT_EQ(slotMismatch, 0u) << "racing threads for same key landed in different slots";
    EXPECT_EQ(duplicateWinners, 0u) << "more or fewer than 1 CAS winner per key pair";
    EXPECT_EQ(occupied, kUniqueKeys) << "table occupied count must equal exact unique key count (0 duplicates)";
#endif
}

// ============================================================================
// GPU Test 2: 2-Frame Tombstone Eviction, Concurrent Reader & Unread 32,768
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, TwoFrameTombstoneEvictionConcurrentReaderAndUnread32768)
{
#ifndef GE_RENDERER_REPO_ROOT
    GTEST_SKIP() << "GE_RENDERER_REPO_ROOT not defined";
#else
    ConfigureCompactCache(1024u, 256u, 128u, 256u, 64u);

    // Compile a tiny GPU lookup probe calling production GE_GICacheFindSlot.
    static constexpr const char* kLookupShader = R"(
#version 460
#define GE_GI_CACHE_PARAMS_BINDING 0
#define GE_GI_CACHE_CHECK_BINDING 1
#define GE_GI_CACHE_CHECK_READONLY
#define GE_GI_CACHE_PAYLOAD_BINDING 2
#define GE_GI_CACHE_PAYLOAD_READONLY
#include "Includes/gi_cache_common.glsl"

layout(std430, set = 0, binding = 3) readonly buffer QueryKeys { uvec2 ge_queries[]; };  // x=hash1, y=checkHash
layout(std430, set = 0, binding = 4) buffer QueryOut { uint ge_outSlots[]; };

layout(local_size_x = 64, local_size_y = 1, local_size_z = 1) in;
void main()
{
    uint idx = gl_GlobalInvocationID.x;
    if (idx >= GICacheParams.uMisc.z)
        return;
    ge_outSlots[idx] = GE_GICacheFindSlot(ge_queries[idx].x, ge_queries[idx].y, GICacheParams.uConfig.x);
}
)";
    ShaderProgramCompileResult compiled{};
    std::string err;
    ASSERT_TRUE(CompileInlineComputeWithEngineIncludes(*m_Device, kLookupShader, "gi_cache_lookup_probe.comp",
                                                       compiled, err))
        << err;
    ComputePipelineDesc cpd{};
    cpd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(compiled.stageBytes.at("cs"));
    cpd.DebugName = "Test.GICacheLookupProbe";
    DescriptorSetLayoutDesc lookupLayout{};
    MaterialHelper::ApplyShaderMetaToComputeDesc(
        *m_Device, compiled.meta, cpd, MaterialBuilder::MergeMode::Auto, {true, 128},
        [&lookupLayout](uint32_t setIdx, DescriptorSetLayoutDesc& dsl)
        {
            if (setIdx == 0u)
                lookupLayout = dsl;
        },
        &err);
    const ComputePipelineId lookupPipe = m_Device->InternComputePipeline(std::move(cpd));
    ASSERT_TRUE(lookupPipe.IsValid());

    // Build two cells A (at x=1) and B (at x=5), then force B directly after A in the same 8-slot probe window
    // by inserting two cells and verifying tombstone -> free across frames N and N+1, PLUS unread age 32,768!
    const GIWorldRadianceCache::CacheRequestGPU reqA =
        MakePrebakedRequest(Vector3(1.1f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f));
    const GIWorldRadianceCache::CacheRequestGPU reqB =
        MakePrebakedRequest(Vector3(5.1f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f));
    const GIWorldRadianceCache::CacheRequestGPU reqC =
        MakePrebakedRequest(Vector3(40.1f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f));

    GIWorldRadianceCache::PreTraceInputs pre{};
    pre.WorldId = 7u;
    pre.EnableSplitTest = false;
    pre.UseProbeTerm = false;

    const std::array<GIWorldRadianceCache::CacheRequestGPU, 3> reqs = {reqA, reqB, reqC};
    InjectRequestsAndIngest(reqs, pre);

    // Run one no-change eviction pass to grab bindings and read back where A, B, C landed.
    m_Frame->BeginFrame(++m_RgFrameSeq);
    GIWorldRadianceCache::FrameBindings bInit = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    ASSERT_TRUE(bInit.Valid);
    GIWorldRadianceCache::PostTraceInputs emptyPost{};
    m_Cache.DeclarePostTracePasses(*m_Frame, bInit, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    CacheReadback rb0 = ReadbackCache(bInit);
    uint32_t slotA = 0xFFFFFFFFu;
    uint32_t slotB = 0xFFFFFFFFu;
    uint32_t slotC = 0xFFFFFFFFu;
    for (uint32_t s = 0u; s < 1024u; ++s)
    {
        if (rb0.Check[s] == kEmptySlot || rb0.Check[s] == kTombstoneSlot)
            continue;
        const DecodedCell dc = DecodeCellFromBuffers(s, 1024u, rb0.Check, rb0.Payload);
        if (std::fabs(dc.LocalInSector.x - 1.1f) < 0.05f)
            slotA = s;
        else if (std::fabs(dc.LocalInSector.x - 5.1f) < 0.05f)
            slotB = s;
        else if (std::fabs(dc.LocalInSector.x - 40.1f) < 0.05f)
            slotC = s;
    }
    ASSERT_NE(slotA, 0xFFFFFFFFu);
    ASSERT_NE(slotB, 0xFFFFFFFFu);
    ASSERT_NE(slotC, 0xFFFFFFFFu);

    // Also place a synthetic live entry directly at (slotA + 1) & 1023 with hash1 = slotA so slotA sits
    // strictly AHEAD of it in the 8-slot linear probe window! That directly verifies no early-exit on 0u
    // after slotA is tombstoned on frame N and freed to 0u on frame N+1.
    const uint32_t probeAfterA = (slotA + 1u) & 1023u;
    const uint32_t synthCheckHash = 0x12345678u;
    ASSERT_EQ(rb0.Check[probeAfterA], kEmptySlot);
    rb0.Check[probeAfterA] = synthCheckHash;
    // Copy cell B's payload into probeAfterA so it stays alive (outside A's change box).
    for (uint32_t pl = 0u; pl < 13u; ++pl)
        rb0.Payload[pl * 1024u + probeAfterA] = rb0.Payload[pl * 1024u + slotB];

    // Upload modified check & payload back into persistent buffers.
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const GIWorldRadianceCache::FrameBindings bTmp = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
        auto cUp = m_Frame->AllocUpload(bTmp.CheckBytes, 256u);
        auto pUp = m_Frame->AllocUpload(bTmp.PayloadBytes, 256u);
        ASSERT_NE(cUp.Ptr, nullptr);
        ASSERT_NE(pUp.Ptr, nullptr);
        std::memcpy(cUp.Ptr, rb0.Check.data(), bTmp.CheckBytes);
        std::memcpy(pUp.Ptr, rb0.Payload.data(), bTmp.PayloadBytes);
        m_Frame->AddPass(
            "Test.WriteSynthProbeSlot", PassPhase::kDefault,
            [bTmp](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Write(bTmp.CheckRG, RG::RGBufferWrite::CopyDst);
                p.Write(bTmp.PayloadRG, RG::RGBufferWrite::CopyDst);
            },
            [bTmp, cUp, pUp](RG::RGContext& ctx)
            {
                ctx.Cmd->CopyBuffer(cUp.Buffer, ctx.GetBuffer(bTmp.CheckRG), bTmp.CheckBytes, cUp.Offset, 0u);
                ctx.Cmd->CopyBuffer(pUp.Buffer, ctx.GetBuffer(bTmp.PayloadRG), bTmp.PayloadBytes, pUp.Offset, 0u);
            });
        m_Frame->Execute();
        m_Device->WaitForIdle();
    }

    // Frame N: emit > 64 retained change boxes at an offset tracker clock (frame 100 != world FrameIndex),
    // with the newest box covering cell A (x=1.1), plus a 32 m generation bump over cell C (x=40.1).
    GIStaticSetTracker tracker;
    {
        GPUScene& scene = *m_Services->GetGPUScene();
        std::vector<uint32_t> decoySlots;
        decoySlots.reserve(70u);
        for (uint32_t d = 0u; d < 70u; ++d)
        {
            decoySlots.push_back(scene.AddInstance(
                MakeSceneInstance(0u, 0u, Vector3(200.0f + static_cast<float>(d) * 3.0f, 0.0f, 0.1f), 0.5f)));
        }
        const uint32_t boxSlot = scene.AddInstance(MakeSceneInstance(0u, 0u, Vector3(1.1f, 0.0f, 0.1f), 0.5f));
        scene.BeginFrame();
        tracker.Update(1u, scene, 1.0f);

        // Remove 68 decoys across two frames (> 64 retained boxes total), then remove boxSlot last.
        for (uint32_t d = 0u; d < 40u; ++d)
            scene.RemoveInstance(decoySlots[d]);
        scene.BeginFrame();
        tracker.Update(98u, scene, 1.0f);
        for (uint32_t d = 40u; d < 68u; ++d)
            scene.RemoveInstance(decoySlots[d]);
        scene.BeginFrame();
        tracker.Update(99u, scene, 1.0f);
        scene.RemoveInstance(boxSlot);
        scene.BeginFrame();
        tracker.Update(100u, scene, 1.0f);
        ASSERT_GT(tracker.RetainedChangeBoxCount(), 64u)
            << "Must exceed 64 retained boxes so newest-64 window is verified";
        // Bump 32 m generation cell (1,0,0) containing cell C (x=40.1) while keeping cell B (x=5.1) untouched.
        GIStaticSetTrackerTestAccess::BumpRegion(
            tracker, GIChangeBox::FromSphere(WorldPosition(40.1, 0.0, 0.1), 0.25f, 100u));
    }

    pre.StaticSet = &tracker;
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bEvictN = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    m_Cache.DeclarePostTracePasses(*m_Frame, bEvictN, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    // After Frame N eviction: slotA and slotC MUST be TOMBSTONE (0xFFFFFFFFu), NOT yet 0u!
    const CacheReadback rbN = ReadbackCache(bEvictN);
    EXPECT_EQ(rbN.Check[slotA], kTombstoneSlot) << "Frame N newest change box must mark slotA tombstone";
    EXPECT_EQ(rbN.Check[slotC], kTombstoneSlot) << "Frame N 32 m generation bump must mark slotC tombstone";
    EXPECT_NE(rbN.Check[slotB], kTombstoneSlot) << "Cell B outside change box and gen bump must survive";
    EXPECT_EQ(rbN.Check[probeAfterA], synthCheckHash) << "Neighboring slot in probe window must remain live";
    EXPECT_EQ(RunSlotLookupQuery(lookupPipe, lookupLayout, &compiled.meta, slotA, synthCheckHash), probeAfterA)
        << "Lookup must find entry behind tombstone inside 8-slot probe window";

    // Frame N+1 eviction: keep pre.StaticSet attached across frames to verify clock-mapped box ages!
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bEvictN1 = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    m_Cache.DeclarePostTracePasses(*m_Frame, bEvictN1, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    const CacheReadback rbN1 = ReadbackCache(bEvictN1);
    EXPECT_EQ(rbN1.Check[slotA], kEmptySlot) << "Frame N+1 eviction must free Frame N tombstone to 0u";
    EXPECT_EQ(rbN1.Check[slotC], kEmptySlot) << "Frame N+1 eviction must free gen-bumped slotC tombstone";
    EXPECT_EQ(rbN1.Payload[6u * 1024u + slotA], 0u) << "Freed slot must clear Plane 6 PAYLOAD_READY";
    EXPECT_EQ(rbN1.Check[probeAfterA], synthCheckHash)
        << "Live neighbor must survive while StaticSet stays attached across post-eviction frames";
    EXPECT_EQ(RunSlotLookupQuery(lookupPipe, lookupLayout, &compiled.meta, slotA, synthCheckHash), probeAfterA)
        << "Lookup must NEVER early-exit on 0u left by a freed tombstone ahead of an entry in the 8-slot window";

    // Unread >= 32,768 frames eviction: advance frame index by 32,768 past cell B's lastReadStamp.
    pre.StaticSet = nullptr;
    const DecodedCell cellBInfo = DecodeCellFromBuffers(slotB, 1024u, rbN1.Check, rbN1.Payload);
    GIWorldRadianceCacheTestAccess::SetFrameIndex(m_Cache, 7u, cellBInfo.LastReadStamp + 32766u);
    // Next frame will have frameIndex = LastReadStamp + 32767 -> unreadAge == 32767 < 32768 -> MUST survive!
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bAge32767 = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    m_Cache.DeclarePostTracePasses(*m_Frame, bAge32767, emptyPost);
    m_Frame->Execute();
    m_Device->WaitForIdle();
    const CacheReadback rb32767 = ReadbackCache(bAge32767);
    EXPECT_NE(rb32767.Check[slotB], kTombstoneSlot) << "Unread age 32,767 must survive";
    EXPECT_NE(rb32767.Check[slotB], kEmptySlot);

    // Next frame will have unreadAge == 32768 >= 32768 -> MUST be tombstoned!
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bAge32768 = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    m_Cache.DeclarePostTracePasses(*m_Frame, bAge32768, emptyPost);
    m_Frame->Execute();
    m_Device->WaitForIdle();
    const CacheReadback rb32768 = ReadbackCache(bAge32768);
    EXPECT_EQ(rb32768.Check[slotB], kTombstoneSlot) << "Unread age >= 32,768 must be evicted to tombstone";

    // Re-insert cell C under bumped 32 m generation (globalGen=0, cellGen=1),
    // then escalate global generation (globalGen=1, cellGen=1) and verify eviction.
    pre.StaticSet = &tracker;
    const std::array<GIWorldRadianceCache::CacheRequestGPU, 1> cellCReinsert = {reqs[2]};
    InjectRequestsAndIngest(cellCReinsert, pre);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bReC = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    m_Cache.DeclarePostTracePasses(*m_Frame, bReC, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();
    const CacheReadback rbReC = ReadbackCache(bReC);
    uint32_t slotC2 = 0xFFFFFFFFu;
    for (uint32_t s = 0u; s < 1024u; ++s)
    {
        if (rbReC.Check[s] != kEmptySlot && rbReC.Check[s] != kTombstoneSlot)
        {
            const DecodedCell dc = DecodeCellFromBuffers(s, 1024u, rbReC.Check, rbReC.Payload);
            if (std::fabs(dc.LocalInSector.x - 40.1f) < 0.05f)
                slotC2 = s;
        }
    }
    ASSERT_NE(slotC2, 0xFFFFFFFFu) << "Cell C must re-insert under bumped 32 m generation";

    // Oversized bump increments m_GlobalGeneration (0 -> 1) without clearing cell C's per-cell entry (cellGen == 1).
    GIStaticSetTrackerTestAccess::BumpRegion(
        tracker, GIChangeBox::FromSphere(WorldPosition(500.0, 0.0, 500.0), 400.0f, 101u));
    ASSERT_GT(tracker.GlobalGeneration(), 0u);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bGlobEvict = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    m_Cache.DeclarePostTracePasses(*m_Frame, bGlobEvict, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();
    const CacheReadback rbGlob = ReadbackCache(bGlobEvict);
    EXPECT_EQ(rbGlob.Check[slotC2], kTombstoneSlot)
        << "Disjoint (globalGen, cellGen) lanes must evict cell C when globalGen increments";

    // Overflow clear test: free slotC2, re-insert cell C at (globalGen=1, cellGen=1), then overflow
    // m_GenerationGrid so it clears (cellGen -> 0) and increments globalGen (1 -> 2). Disjoint 4-bit
    // lanes must prevent (1, 1) -> (2, 0) from colliding and must tombstone slotC3.
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bFreeC2 = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    m_Cache.DeclarePostTracePasses(*m_Frame, bFreeC2, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    InjectRequestsAndIngest(cellCReinsert, pre);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bReC3 = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    m_Cache.DeclarePostTracePasses(*m_Frame, bReC3, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();
    const CacheReadback rbReC3 = ReadbackCache(bReC3);
    uint32_t slotC3 = 0xFFFFFFFFu;
    for (uint32_t s = 0u; s < 1024u; ++s)
    {
        if (rbReC3.Check[s] != kEmptySlot && rbReC3.Check[s] != kTombstoneSlot)
        {
            const DecodedCell dc = DecodeCellFromBuffers(s, 1024u, rbReC3.Check, rbReC3.Payload);
            if (std::fabs(dc.LocalInSector.x - 40.1f) < 0.05f)
                slotC3 = s;
        }
    }
    ASSERT_NE(slotC3, 0xFFFFFFFFu) << "Cell C must re-insert at (globalGen=1, cellGen=1)";

    const uint32_t globalBeforeOverflow = tracker.GlobalGeneration();
    ASSERT_EQ(globalBeforeOverflow, 1u);
    ASSERT_FALSE(tracker.GetGenerationGrid().Empty());
    for (uint32_t b = 0u; b < 8u; ++b)
    {
        const double baseX = static_cast<double>(b) * 256.0 + 1.0;
        const GIChangeBox block{WorldPosition(baseX, 3201.0, 1.0),
                                WorldPosition(baseX + 224.0, 3425.0, 225.0), 102u};
        GIStaticSetTrackerTestAccess::BumpRegion(tracker, block);
    }
    ASSERT_TRUE(tracker.GetGenerationGrid().Empty()) << "Exceeding 4096 cells must clear generation grid";
    ASSERT_EQ(tracker.GlobalGeneration(), globalBeforeOverflow + 1u);

    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bOverflow = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    m_Cache.DeclarePostTracePasses(*m_Frame, bOverflow, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();
    const CacheReadback rbOverflow = ReadbackCache(bOverflow);
    EXPECT_EQ(rbOverflow.Check[slotC3], kTombstoneSlot)
        << "Grid overflow clear (g, 1) -> (g + 1, 0) must not collide and must evict slotC3";

    // Held-solve & frozen-tracker clock: mid-hold departure at T0+2 must tombstone cell D on resume
    // at T0+4 (with ping-pong parity flipping), and fresh cell D2 must survive frozen-tracker ticks.
    GIStaticSetTracker heldTracker;
    GPUScene& heldScene = *m_Services->GetGPUScene();
    const uint32_t heldSlot =
        heldScene.AddInstance(MakeSceneInstance(0u, 0u, Vector3(12.1f, 0.0f, 0.1f), 0.5f));
    heldScene.BeginFrame();
    heldTracker.Update(200u, heldScene, 1.0f);

    const GIWorldRadianceCache::CacheRequestGPU reqD =
        MakePrebakedRequest(Vector3(12.1f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f));
    const std::array<GIWorldRadianceCache::CacheRequestGPU, 1> cellDReq = {reqD};

    GIWorldRadianceCache::PreTraceInputs preHeld = pre;
    preHeld.StaticSet = &heldTracker;

    // Enqueue reqD at trackerFrame=200, then advance tracker to T0=201 for the ingest frame so
    // cell D is stamped with lastResetStamp == F0 on the exact tick (T0=201, F0).
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const GIWorldRadianceCache::FrameBindings bEnq = m_Cache.DeclarePreTracePasses(*m_Frame, preHeld);
        ASSERT_TRUE(bEnq.Valid);
        const uint32_t writeSlot = bEnq.CounterSlotCur & 1u;
        const size_t totalBytes = 2u * sizeof(GIWorldRadianceCache::CacheRequestGPU);
        auto reqUpload = m_Frame->AllocUpload(totalBytes, 256u);
        ASSERT_NE(reqUpload.Ptr, nullptr);
        std::memset(reqUpload.Ptr, 0, totalBytes);
        static_cast<uint32_t*>(reqUpload.Ptr)[writeSlot] = 1u;
        std::memcpy(static_cast<uint8_t*>(reqUpload.Ptr) + sizeof(GIWorldRadianceCache::CacheRequestGPU),
                    &reqD, sizeof(reqD));
        m_Frame->AddPass(
            "Test.UploadHeldCellD", PassPhase::kDefault,
            [bEnq](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Write(bEnq.RequestsRG, RG::RGBufferWrite::CopyDst);
            },
            [bEnq, reqUpload](RG::RGContext& ctx)
            {
                ctx.Cmd->CopyBuffer(reqUpload.Buffer, ctx.GetBuffer(bEnq.RequestsRG),
                                    2u * sizeof(GIWorldRadianceCache::CacheRequestGPU), reqUpload.Offset, 0u);
            });
        m_Frame->Execute();
        m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();
    }

    heldScene.BeginFrame();
    heldTracker.Update(201u, heldScene, 1.0f);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bBeforeHold = m_Cache.DeclarePreTracePasses(*m_Frame, preHeld);
    ASSERT_TRUE(bBeforeHold.Valid);
    m_Cache.DeclarePostTracePasses(*m_Frame, bBeforeHold, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    const CacheReadback rbBeforeHold = ReadbackCache(bBeforeHold);
    uint32_t slotD = 0xFFFFFFFFu;
    for (uint32_t s = 0u; s < 1024u; ++s)
    {
        if (rbBeforeHold.Check[s] != kEmptySlot && rbBeforeHold.Check[s] != kTombstoneSlot)
        {
            const DecodedCell dc = DecodeCellFromBuffers(s, 1024u, rbBeforeHold.Check, rbBeforeHold.Payload);
            if (std::fabs(dc.LocalInSector.x - 12.1f) < 0.05f)
                slotD = s;
        }
    }
    ASSERT_NE(slotD, 0xFFFFFFFFu) << "Cell D must be populated at (T0=201, F0) before held solve";

    // Simulate a 4-frame held solve (T0+1..T0+4) with no DeclarePreTracePasses and a departure at T0+2.
    heldScene.BeginFrame();
    heldTracker.Update(202u, heldScene, 1.0f);
    heldScene.RemoveInstance(heldSlot);
    heldScene.BeginFrame();
    heldTracker.Update(203u, heldScene, 1.0f);
    heldScene.BeginFrame();
    heldTracker.Update(204u, heldScene, 1.0f);
    heldScene.BeginFrame();
    heldTracker.Update(205u, heldScene, 1.0f);

    // Resume DeclarePreTracePasses at T0+4 (frameAdvance == 4): cell D must be tombstoned and
    // ping-pong slot parity must still flip via TickCounter despite the even frameAdvance.
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bHeldResume = m_Cache.DeclarePreTracePasses(*m_Frame, preHeld);
    ASSERT_TRUE(bHeldResume.Valid);
    m_Cache.DeclarePostTracePasses(*m_Frame, bHeldResume, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    EXPECT_NE(bHeldResume.CounterSlotCur, bBeforeHold.CounterSlotCur)
        << "Ping-pong counter slot must flip even across an even held-solve frameAdvance";
    const CacheReadback rbHeldResume = ReadbackCache(bHeldResume);
    EXPECT_EQ(rbHeldResume.Check[slotD], kTombstoneSlot)
        << "Mid-hold static departure at T0+2 must tombstone cell D when solve resumes at T0+4";

    // Free slotD on the next frozen-tracker tick (heldTracker stays at 205), then re-insert cell D2
    // at the same position and run 4 more frozen-tracker eviction ticks without spurious re-eviction.
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bFreeD = m_Cache.DeclarePreTracePasses(*m_Frame, preHeld);
    m_Cache.DeclarePostTracePasses(*m_Frame, bFreeD, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    InjectRequestsAndIngest(cellDReq, preHeld);
    uint32_t slotD2 = 0xFFFFFFFFu;
    for (uint32_t frozenTick = 0u; frozenTick < 4u; ++frozenTick)
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const GIWorldRadianceCache::FrameBindings bFrozen = m_Cache.DeclarePreTracePasses(*m_Frame, preHeld);
        ASSERT_TRUE(bFrozen.Valid);
        m_Cache.DeclarePostTracePasses(*m_Frame, bFrozen, emptyPost);
        m_Frame->Execute();
        m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();

        const CacheReadback rbFrozen = ReadbackCache(bFrozen);
        if (frozenTick == 0u)
        {
            for (uint32_t s = 0u; s < 1024u; ++s)
            {
                if (rbFrozen.Check[s] != kEmptySlot && rbFrozen.Check[s] != kTombstoneSlot)
                {
                    const DecodedCell dc = DecodeCellFromBuffers(s, 1024u, rbFrozen.Check, rbFrozen.Payload);
                    if (std::fabs(dc.LocalInSector.x - 12.1f) < 0.05f)
                        slotD2 = s;
                }
            }
            ASSERT_NE(slotD2, 0xFFFFFFFFu) << "Fresh cell D2 must insert on frozen-tracker tick";
        }
        EXPECT_NE(rbFrozen.Check[slotD2], kTombstoneSlot)
            << "Fresh cell D2 must not be spuriously re-evicted on frozen-tracker tick " << frozenTick;
        EXPECT_NE(rbFrozen.Check[slotD2], kEmptySlot)
            << "Fresh cell D2 must remain live on frozen-tracker tick " << frozenTick;
    }
#endif
}

// ============================================================================
// GPU Test 3: Extreme 21-bit Sector + 12-bit Local Key & Origin Recenter (>256)
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, Extreme21BitSectorKeyAndOriginRecenterOver256Sectors)
{
#ifndef GE_RENDERER_REPO_ROOT
    GTEST_SKIP() << "GE_RENDERER_REPO_ROOT not defined";
#else
    // Part A: GPU check that extreme 21-bit sector & 12-bit local indices yield distinct dual hashes.
    static constexpr const char* kKeyShader = R"(
#version 460
#define GE_GI_CACHE_PARAMS_BINDING 0
#define GE_GI_CACHE_CHECK_BINDING 1
#define GE_GI_CACHE_CHECK_READONLY
#define GE_GI_CACHE_PAYLOAD_BINDING 2
#define GE_GI_CACHE_PAYLOAD_READONLY
#include "Includes/gi_cache_common.glsl"

layout(std430, set = 0, binding = 3) buffer KeyOut { uvec2 ge_hashes[4]; };
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
void main()
{
    uint h1, c1;
    // Extreme +2^20-1 / -2^20 sectors and extreme 12-bit local cell 4095 vs 4094.
    GE_GICacheHashKey(GE_GICachePackKeyWords(0u, 0u, 2u, 0u, ivec3(1048575, -1048576, 1048575), uvec3(4095u, 4095u, 4095u)), h1, c1);
    ge_hashes[0] = uvec2(h1, c1);
    GE_GICacheHashKey(GE_GICachePackKeyWords(0u, 0u, 2u, 0u, ivec3(1048575, -1048576, 1048575), uvec3(4094u, 4095u, 4095u)), h1, c1);
    ge_hashes[1] = uvec2(h1, c1);
    GE_GICacheHashKey(GE_GICachePackKeyWords(0u, 0u, 2u, 0u, ivec3(1048574, -1048576, 1048575), uvec3(4095u, 4095u, 4095u)), h1, c1);
    ge_hashes[2] = uvec2(h1, c1);
    GE_GICacheHashKey(GE_GICachePackKeyWords(0u, 0u, 2u, 1u, ivec3(1048575, -1048576, 1048575), uvec3(4095u, 4095u, 4095u)), h1, c1);
    ge_hashes[3] = uvec2(h1, c1);
}
)";
    ShaderProgramCompileResult compiled{};
    std::string err;
    ASSERT_TRUE(CompileInlineComputeWithEngineIncludes(*m_Device, kKeyShader, "gi_cache_extreme_keys.comp",
                                                       compiled, err))
        << err;
    ComputePipelineDesc cpd{};
    cpd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(compiled.stageBytes.at("cs"));
    cpd.DebugName = "Test.GICacheExtremeKeys";
    DescriptorSetLayoutDesc keyLayout{};
    MaterialHelper::ApplyShaderMetaToComputeDesc(
        *m_Device, compiled.meta, cpd, MaterialBuilder::MergeMode::Auto, {true, 128},
        [&keyLayout](uint32_t setIdx, DescriptorSetLayoutDesc& dsl)
        {
            if (setIdx == 0u)
                keyLayout = dsl;
        },
        &err);
    const ComputePipelineId keyPipe = m_Device->InternComputePipeline(std::move(cpd));
    ASSERT_TRUE(keyPipe.IsValid());

    BufferHandle keyRb = CreateStorageReadbackBuffer(*m_Device, 64u, "Test.KeyOutRb");
    m_OwnedBuffers.push_back(keyRb);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    auto dummyUp = m_Frame->AllocUpload(256u, 256u);
    std::memset(dummyUp.Ptr, 0, 256u);
    const RG::RGBuffer keyRbRG = m_Frame->ImportExternalBuffer("Test.KeyOutRb", keyRb, 64u);
    const ShaderMeta* metaPtr = &compiled.meta;
    m_Frame->AddComputePass(
        "Test.ExtremeKeys", PassPhase::kDefault,
        [keyRbRG](RG::RGPassBuilder& p)
        {
            p.PreventCulling();
            p.Write(keyRbRG, RG::RGBufferWrite::Storage);
        },
        [keyPipe, keyLayout, metaPtr, dummyUp, keyRb](RG::RGContext& ctx)
        {
            auto* dev = ctx.GetDevice();
            DescriptorSetDesc dsd{};
            dsd.layout = keyLayout;
            dsd.transient = true;
            dsd.debugName = "Test.ExtremeKeys.Set0";
            auto ds = dev->CreateDescriptorSet(dsd);
            NamedDescriptorWriter wd(dev, ds, *metaPtr, 0u);
            wd.AddUniformBuffer("GICacheParams", dummyUp.Buffer, dummyUp.Offset,
                                sizeof(GIWorldRadianceCache::ParamsGPU));
            wd.AddStorageBuffer("GICacheCheck", dummyUp.Buffer, dummyUp.Offset, 64u);
            wd.AddStorageBuffer("GICachePayload", dummyUp.Buffer, dummyUp.Offset, 64u);
            wd.AddStorageBuffer("KeyOut", keyRb, 0u, 64u);
            wd.Flush();
            PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(keyPipe);
            ctx.Cmd->SetPipeline(pipe);
            ctx.Cmd->BindDescriptorSet(0u, ds, pipe);
            ctx.Cmd->Dispatch(1u, 1u, 1u);
        });
    m_Frame->Execute();
    m_Device->WaitForIdle();

    uint32_t hashes[8] = {};
    if (void* mapped = m_Device->MapBuffer(keyRb))
    {
        std::memcpy(hashes, mapped, sizeof(hashes));
        m_Device->UnmapBuffer(keyRb);
    }
    for (uint32_t i = 0u; i < 4u; ++i)
    {
        EXPECT_NE(hashes[2u * i + 1u], kEmptySlot);
        EXPECT_NE(hashes[2u * i + 1u], kTombstoneSlot);
        for (uint32_t j = i + 1u; j < 4u; ++j)
        {
            const bool samePair = (hashes[2u * i] == hashes[2u * j]) &&
                                  (hashes[2u * i + 1u] == hashes[2u * j + 1u]);
            EXPECT_FALSE(samePair) << "Extreme keys " << i << " and " << j << " collided";
        }
    }

    // Part B: GI.CacheRecenter when anchor shifts > 256 sectors.
    ConfigureCompactCache(1024u, 256u, 128u, 256u, 64u);
    GIWorldRadianceCache::PreTraceInputs pre{};
    pre.WorldId = 19u;
    pre.AnchorSector = Vector3Int(0, 0, 0);
    pre.EnableSplitTest = false;
    pre.UseProbeTerm = false;

    // In-range cell at +100 sectors (+102,400.5 m); far-behind cell at -400 sectors (-409,599.5 m).
    const std::array<GIWorldRadianceCache::CacheRequestGPU, 2> reqs = {
        MakePrebakedRequest(Vector3(100.0f * 1024.0f + 12.25f, 3.5f, 7.75f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
        MakePrebakedRequest(Vector3(-400.0f * 1024.0f + 5.0f, 1.0f, 2.0f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
    };
    InjectRequestsAndIngest(reqs, pre);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetOriginSector(m_Cache, 19u), Vector3Int(0, 0, 0));

    // Shift anchor to +300 sectors (|300 - 0| > 256):
    //   +100 -> new offset -200 (in [-512, 511] -> PRESERVED!)
    //   -400 -> new offset -700 (out of range -> EVICTED!)
    pre.AnchorSector = Vector3Int(300, 0, 0);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bRec = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    ASSERT_TRUE(bRec.Valid);
    EXPECT_TRUE(bRec.RecenteredThisFrame);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetOriginSector(m_Cache, 19u), Vector3Int(300, 0, 0));
    m_Frame->Execute();
    m_Device->WaitForIdle();

    const CacheReadback rb = ReadbackCache(bRec);
    uint32_t preservedCount = 0u;
    uint32_t tombstoneCount = 0u;
    for (uint32_t s = 0u; s < 1024u; ++s)
    {
        if (rb.Check[s] == kTombstoneSlot)
        {
            ++tombstoneCount;
            continue;
        }
        if (rb.Check[s] == kEmptySlot)
            continue;
        ++preservedCount;
        const DecodedCell dc = DecodeCellFromBuffers(s, 1024u, rb.Check, rb.Payload);
        EXPECT_EQ(dc.SectorOffset.x, -200);
        EXPECT_NEAR(dc.LocalInSector.x, 12.25f, 0.001f);
        EXPECT_NEAR(dc.LocalInSector.y, 3.5f, 0.001f);
        EXPECT_NEAR(dc.LocalInSector.z, 7.75f, 0.001f);
    }
    EXPECT_EQ(preservedCount, 1u) << "In-range cell (+100 -> -200) must survive recenter";
    EXPECT_EQ(tombstoneCount, 1u) << "Out-of-range cell (-400 -> -700) must be evicted by recenter";
#endif
}

// ============================================================================
// GPU Test 4: Thin-Wall 5 cm Static-Only Split Plane Leak Suppression, Mover 0-Split, Late Reset
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, ThinWall5cmStaticOnlySplitPlaneLeakSuppressionMoverNoSplitAndLateReset)
{
    ConfigureCompactCache(2048u, 512u, 256u, 512u, 256u);

    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t floorMeshIdx = meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(4.0f, 2.0f), true))->gpuMeshIndex;
    const uint32_t thinWallMeshIdx = meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeBoxMesh(Vector3(0.025f, 1.5f, 2.0f)), true))->gpuMeshIndex;
    const uint32_t darkRoofMeshIdx = meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(2.0f, 2.0f), true))->gpuMeshIndex;
    const uint32_t darkBackWallIdx = meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeVerticalWallXMesh(1.5f, 2.0f), true))->gpuMeshIndex;
    const uint32_t moverBoxIdx = meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeBoxMesh(Vector3(0.03f, 0.5f, 0.5f)), true))->gpuMeshIndex;

    Material* mat = m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("ThinWallMat"));
    ASSERT_NE(mat, nullptr);
    const uint32_t matSlot = mat->GetGpuSceneMaterialIndex();

    GPUScene& scene = *m_Services->GetGPUScene();
    // Continuous static floor across both rooms (x in [-4, +4], y = 0).
    scene.AddInstance(MakeSceneInstance(floorMeshIdx, matSlot, Vector3(0.0f, 0.0f, 0.0f), 5.0f));
    // Thin 5 cm static wall centered at x = 0.0 (spans x in [-0.025, +0.025], y in [0, 3]).
    scene.AddInstance(MakeSceneInstance(thinWallMeshIdx, matSlot, Vector3(0.0f, 1.5f, 0.0f), 3.0f));
    // Dark room enclosure (roof over x in [-4, 0], back wall at x = -4) so sun from (+1, +1, 0) never enters dark room.
    scene.AddInstance(MakeSceneInstance(darkRoofMeshIdx, matSlot, Vector3(-2.0f, 3.0f, 0.0f), 3.0f));
    scene.AddInstance(MakeSceneInstance(darkBackWallIdx, matSlot, Vector3(-4.0f, 1.5f, 0.0f), 3.0f));
    // Mover prop standing on the open sunlit floor at x = +2.05 (inside cell x in [2.0, 2.25] beside x = +2.15!).
    const uint32_t moverSlot = scene.AddInstance(MakeSceneInstance(moverBoxIdx, matSlot, Vector3(2.05f, 0.5f, 0.0f), 0.7f));

    auto& traceScene = m_Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(m_Device.get(), sceneAS, &scene, &m_Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "Test.ThinWall"));
    BuildTraceScene(traceScene, sceneAS);

    // Move moverSlot so GIStaticSetTracker classifies it as Class::Mover (mask 0x02 ONLY)!
    scene.UpdateInstance(moverSlot, MakeSceneInstance(moverBoxIdx, matSlot, Vector3(2.06f, 0.5f, 0.0f), 0.7f));
    BuildTraceScene(traceScene, sceneAS);
    ASSERT_EQ(GIStaticSetTrackerTestAccess::GetSlotClass(traceScene.StaticSet(), moverSlot),
              GIStaticSetTracker::Class::Mover);

    // Sun shining from (+1, +1, 0) -> travel dir (-1, -1, 0): hits lit floor (x > +0.025), blocked by 5 cm wall on x < -0.025.
    const Vector3 sunDir(-0.70710678f, -0.70710678f, 0.0f);
    const ColorLinear sunRad(10.0f, 10.0f, 10.0f, 1.0f);

    // Place a second 5 cm static wall at x = 0.125 (center of 0.25 m cell [0.0, 0.25)) so lit (0.20)
    // and dark (0.05) floor strips share one cell; mover sits inside [2.0, 2.25) beside (2.18).
    scene.AddInstance(MakeSceneInstance(thinWallMeshIdx, matSlot, Vector3(0.125f, 1.5f, 0.0f), 3.0f));
    scene.AddInstance(MakeSceneInstance(darkRoofMeshIdx, matSlot, Vector3(-1.875f, 3.0f, 0.0f), 3.0f));
    BuildTraceScene(traceScene, sceneAS);

    GIWorldRadianceCache::PreTraceInputs pre{};
    pre.WorldId = 31u;
    pre.SunDirectionWS = sunDir;
    pre.SunRadiance = sunRad;
    pre.SkyScale = 0.0f;
    pre.InstanceCount = static_cast<uint32_t>(scene.GetInstances().size());
    pre.UseProbeTerm = false;
    pre.EnableSplitTest = false;  // First: delay split test to verify BOTH no-split leak AND late-split reset!
    pre.HasMovers = true;

    const std::array<GIWorldRadianceCache::CacheRequestGPU, 2> initReqs = {
        MakePrebakedRequest(Vector3(0.20f, 0.0f, 0.12f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
        MakePrebakedRequest(Vector3(2.18f, 0.0f, 0.12f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
    };
    InjectRequestsAndIngest(initReqs, pre);

    // Shade BEFORE split test runs (simulate late split + measure no-split leak!).
    GIWorldRadianceCache::FrameBindings bNoSplit{};
    for (uint32_t f = 0u; f < 3u; ++f)
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        bNoSplit = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
        const GIWorldRadianceCache::PostTraceInputs post = MakeScenePostInputs(traceScene, sceneAS);
        m_Cache.DeclarePostTracePasses(*m_Frame, bNoSplit, post);
        m_Frame->Execute();
        m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();
    }

    const CacheReadback rbNoSplit = ReadbackCache(bNoSplit);
    uint32_t thinWallSlot = 0xFFFFFFFFu;
    uint32_t moverFloorSlot = 0xFFFFFFFFu;
    for (uint32_t s = 0u; s < 2048u; ++s)
    {
        if (rbNoSplit.Check[s] == kEmptySlot || rbNoSplit.Check[s] == kTombstoneSlot)
            continue;
        const DecodedCell dc = DecodeCellFromBuffers(s, 2048u, rbNoSplit.Check, rbNoSplit.Payload);
        if (std::fabs(dc.LocalInSector.x - 0.20f) < 0.02f)
            thinWallSlot = s;
        else if (std::fabs(dc.LocalInSector.x - 2.18f) < 0.02f)
            moverFloorSlot = s;
    }
    ASSERT_NE(thinWallSlot, 0xFFFFFFFFu);
    ASSERT_NE(moverFloorSlot, 0xFFFFFFFFu);

    const DecodedCell primaryBeforeSplit = DecodeCellFromBuffers(thinWallSlot, 2048u, rbNoSplit.Check, rbNoSplit.Payload);
    EXPECT_EQ(primaryBeforeSplit.SplitPlaneWord, 0u);
    EXPECT_GT(primaryBeforeSplit.SunVis, 0.9f) << "Lit floor strip must see the sun";
    EXPECT_GT(primaryBeforeSplit.BounceN, 0u) << "Primary cell was shaded before split (late-split precondition)";

#ifdef GE_RENDERER_REPO_ROOT
    // Compile GPU split-lookup probe once and run it BOTH before split (verifying >5% leak) and after split (<=2%).
    static constexpr const char* kSplitLookupShader = R"(
#version 460
#define GE_GI_CACHE_PARAMS_BINDING 0
#define GE_GI_CACHE_CHECK_BINDING 1
#define GE_GI_CACHE_CHECK_READONLY
#define GE_GI_CACHE_PAYLOAD_BINDING 2
#define GE_GI_CACHE_PAYLOAD_READONLY
#include "Includes/gi_cache_common.glsl"

layout(std430, set = 0, binding = 3) buffer SplitLookupOut
{
    uvec4 ge_slots;   // x=litSlot, y=darkSlot, z=offsetSub, w=darkSub
    vec4 ge_irr;      // x=litRadR, y=darkRadR
};
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
void main()
{
    uint cap = GICacheParams.uConfig.x;
    uint litSub, litPrim, darkSub, darkPrim, offSub, offPrim;
    uint litSlot = GE_GICacheLookupWithSplit(vec3(0.20, 0.0, 0.12), vec3(0.0, 1.0, 0.0), 0u, 0u, cap, litSub, litPrim);
    uint darkSlot = GE_GICacheLookupWithSplit(vec3(0.05, 0.0, 0.12), vec3(0.0, 1.0, 0.0), 0u, 0u, cap, darkSub, darkPrim);
    // Parallel offset surface 0.12 m (> 0.25 * 0.25 = 0.0625 m) above floor in the same 0.25 m cell must route to subBit=1.
    GE_GICacheLookupWithSplit(vec3(0.20, 0.12, 0.12), vec3(0.0, 1.0, 0.0), 0u, 0u, cap, offSub, offPrim);
    ge_slots = uvec4(litSlot, darkSlot, offSub, darkSub);
    float litR = litSlot != GE_GI_CACHE_INVALID_SLOT
                     ? GE_GICacheEvaluateRadiance(litSlot, cap, GICacheParams.uSunDirWS.xyz,
                                                  GICacheParams.uSunRadiance.rgb,
                                                  GICacheParams.uShadeParams.w,
                                                  GICacheParams.uShadeParams.z).r
                     : -1.0;
    float darkR = darkSlot != GE_GI_CACHE_INVALID_SLOT
                      ? GE_GICacheEvaluateRadiance(darkSlot, cap, GICacheParams.uSunDirWS.xyz,
                                                   GICacheParams.uSunRadiance.rgb,
                                                   GICacheParams.uShadeParams.w,
                                                   GICacheParams.uShadeParams.z).r
                      : -1.0;
    ge_irr = vec4(litR, darkR, 0.0, 0.0);
}
)";
    ShaderProgramCompileResult splitLookupComp{};
    std::string slErr;
    ASSERT_TRUE(CompileInlineComputeWithEngineIncludes(*m_Device, kSplitLookupShader, "gi_cache_split_lookup.comp",
                                                       splitLookupComp, slErr))
        << slErr;
    ComputePipelineDesc slCpd{};
    slCpd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(splitLookupComp.stageBytes.at("cs"));
    slCpd.DebugName = "Test.GICacheSplitLookup";
    DescriptorSetLayoutDesc slLayout{};
    MaterialHelper::ApplyShaderMetaToComputeDesc(
        *m_Device, splitLookupComp.meta, slCpd, MaterialBuilder::MergeMode::Auto, {true, 128},
        [&slLayout](uint32_t setIdx, DescriptorSetLayoutDesc& dsl)
        {
            if (setIdx == 0u)
                slLayout = dsl;
        },
        &slErr);
    const ComputePipelineId slPipe = m_Device->InternComputePipeline(std::move(slCpd));
    ASSERT_TRUE(slPipe.IsValid());

    BufferHandle slRb = CreateStorageReadbackBuffer(*m_Device, 32u, "Test.SplitLookupRb");
    m_OwnedBuffers.push_back(slRb);
    const ShaderMeta* slMeta = &splitLookupComp.meta;
    struct SplitLookupResult
    {
        uint32_t Slots[4] = {};
        Vector4 Irr{};
    };
    const auto runSplitLookup = [this, slPipe, &slLayout, slMeta, slRb, &pre]() -> SplitLookupResult
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const GIWorldRadianceCache::FrameBindings bProbe = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
        const RG::RGBuffer slRbRG = m_Frame->ImportExternalBuffer("Test.SplitLookupRb", slRb, 32u);
        m_Frame->AddComputePass(
            "Test.VerifySplitLookup", PassPhase::kDefault,
            [bProbe, slRbRG](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Read(bProbe.CheckRG, RG::RGBufferRead::Storage);
                p.Read(bProbe.PayloadRG, RG::RGBufferRead::Storage);
                p.Write(slRbRG, RG::RGBufferWrite::Storage);
            },
            [slPipe, slLayout, slMeta, bProbe, slRb](RG::RGContext& ctx)
            {
                auto* dev = ctx.GetDevice();
                DescriptorSetDesc dsd{};
                dsd.layout = slLayout;
                dsd.transient = true;
                dsd.debugName = "Test.SplitLookup.Set0";
                auto ds = dev->CreateDescriptorSet(dsd);
                NamedDescriptorWriter wd(dev, ds, *slMeta, 0u);
                wd.AddUniformBuffer("GICacheParams", bProbe.ParamsBuffer, bProbe.ParamsOffset, bProbe.ParamsBytes);
                wd.AddStorageBuffer("GICacheCheck", ctx.GetBuffer(bProbe.CheckRG), 0u, bProbe.CheckBytes);
                wd.AddStorageBuffer("GICachePayload", ctx.GetBuffer(bProbe.PayloadRG), 0u, bProbe.PayloadBytes);
                wd.AddStorageBuffer("SplitLookupOut", slRb, 0u, 32u);
                wd.Flush();
                PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(slPipe);
                ctx.Cmd->SetPipeline(pipe);
                ctx.Cmd->BindDescriptorSet(0u, ds, pipe);
                ctx.Cmd->Dispatch(1u, 1u, 1u);
            });
        m_Frame->Execute();
        m_Device->WaitForIdle();
        SplitLookupResult res{};
        if (void* mapped = m_Device->MapBuffer(slRb))
        {
            std::memcpy(&res, mapped, sizeof(res));
            m_Device->UnmapBuffer(slRb);
        }
        return res;
    };

    // Real GPU lookup BEFORE split: dark query must route to thinWallSlot and leak > 5%,
    // while a parallel surface offset > 0.25 * cellSize along entryNormal must route to subBit=1.
    const SplitLookupResult slBefore = runSplitLookup();
    EXPECT_EQ(slBefore.Slots[0], thinWallSlot);
    EXPECT_EQ(slBefore.Slots[1], thinWallSlot) << "Unsplit floor cell must be shared by dark side on GPU";
    EXPECT_EQ(slBefore.Slots[2], 1u) << "Parallel surface offset > 0.25*cellSize must route to sibling subBit=1";
    ASSERT_GT(slBefore.Irr.x, 0.5f);
    EXPECT_GT(slBefore.Irr.y / slBefore.Irr.x, 0.05f) << "Without split, GPU dark/lit leak must exceed 5%";
#endif

    // Now enable GI.CacheSplit! Run Evict + Split ONLY (before next shade) or check late-split reset counter!
    pre.EnableSplitTest = true;
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bSplit = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    const GIWorldRadianceCache::PostTraceInputs postSplit = MakeScenePostInputs(traceScene, sceneAS);
    m_Cache.DeclarePostTracePasses(*m_Frame, bSplit, postSplit);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 31u);
    const GIWorldRadianceCache::TelemetrySnapshot telSplit = m_Cache.GetTelemetry(31u);
    EXPECT_GE(telSplit.SplitsFound, 1u) << "Static 5 cm wall must split the floor cell";
    EXPECT_GE(telSplit.LateSplitResets, 1u) << "Late split on an already-shaded cell must reset both means";

    const CacheReadback rbSplit = ReadbackCache(bSplit);
    const DecodedCell primaryAfterSplit = DecodeCellFromBuffers(thinWallSlot, 2048u, rbSplit.Check, rbSplit.Payload);
    const DecodedCell moverFloorAfterSplit = DecodeCellFromBuffers(moverFloorSlot, 2048u, rbSplit.Check, rbSplit.Payload);
    EXPECT_NE(primaryAfterSplit.SplitPlaneWord, 0u) << "Thin-wall floor cell must store a non-zero split plane in Plane 12";
    EXPECT_EQ(moverFloorAfterSplit.SplitPlaneWord, 0u) << "Mover standing on floor must create 0 splits";

    // Now insert sibling (subBit=1) for the dark floor strip at (0.05, 0.0, 0.12) and shade it!
    const std::array<GIWorldRadianceCache::CacheRequestGPU, 1> sibReq = {
        MakePrebakedRequest(Vector3(0.05f, 0.0f, 0.12f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f),
                            /*level=*/0u, /*subBit=*/1u),
    };
    InjectRequestsAndIngest(sibReq, pre);

    GIWorldRadianceCache::FrameBindings bAfterSib{};
    for (uint32_t f = 0u; f < 4u; ++f)
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        bAfterSib = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
        const GIWorldRadianceCache::PostTraceInputs post = MakeScenePostInputs(traceScene, sceneAS);
        m_Cache.DeclarePostTracePasses(*m_Frame, bAfterSib, post);
        m_Frame->Execute();
        m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();
    }

    const CacheReadback rbSib = ReadbackCache(bAfterSib);
    uint32_t darkSiblingSlot = 0xFFFFFFFFu;
    for (uint32_t s = 0u; s < 2048u; ++s)
    {
        if (rbSib.Check[s] == kEmptySlot || rbSib.Check[s] == kTombstoneSlot)
            continue;
        const DecodedCell dc = DecodeCellFromBuffers(s, 2048u, rbSib.Check, rbSib.Payload);
        if (std::fabs(dc.LocalInSector.x - 0.05f) < 0.02f)
            darkSiblingSlot = s;
    }
    ASSERT_NE(darkSiblingSlot, 0xFFFFFFFFu) << "Dark-side sibling cell must exist";

    const DecodedCell primaryFinal = DecodeCellFromBuffers(thinWallSlot, 2048u, rbSib.Check, rbSib.Payload);
    const DecodedCell darkFinal = DecodeCellFromBuffers(darkSiblingSlot, 2048u, rbSib.Check, rbSib.Payload);
    EXPECT_NE(primaryFinal.Flags4 & 1u, 0u) << "Primary entry must carry HAS_SIBLING flag after sibling insert";
    EXPECT_NEAR(darkFinal.SunVis, 0.0f, 0.01f) << "Dark-side sibling behind 5 cm wall must have 0 sun visibility";

    // Verify via production GE_GICacheLookupWithSplit + GE_GICacheEvaluateRadiance on GPU
    // that lit query (0.20,0,0.12) reads thinWallSlot and dark query (0.05,0,0.12) routes across Plane 12
    // to darkSiblingSlot with dark/lit leak <= 2%.
#ifdef GE_RENDERER_REPO_ROOT
    const SplitLookupResult slOut = runSplitLookup();
    EXPECT_EQ(slOut.Slots[0], thinWallSlot) << "Lit query must select primary entry";
    EXPECT_EQ(slOut.Slots[1], darkSiblingSlot) << "Dark query across 5 cm wall must route to sibling entry";
    EXPECT_GT(slOut.Irr.x, 0.5f);
    EXPECT_LE(slOut.Irr.y / std::max(slOut.Irr.x, 1.0e-4f), 0.02f)
        << "With thin-wall split plane, GPU dark/lit ratio must be <= 2%";
#else
    const float litFinalIrr = primaryFinal.EvaluateIrradianceOverPi(sunDir, sunRad).r;
    const float darkFinalIrr = darkFinal.EvaluateIrradianceOverPi(sunDir, sunRad).r;
    EXPECT_LE(darkFinalIrr / std::max(litFinalIrr, 1.0e-4f), 0.02f)
        << "With thin-wall split plane, dark-room leak must be <= 2%";
#endif

    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 31u);
    EXPECT_GE(m_Cache.GetTelemetry(31u).SiblingCount, 1u);
}

// ============================================================================
// GPU Test 5: Short-Ray Corner Rule & 4-Layer Foliage Transmittance
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, ShortRayCornerRuleAndFourLayerFoliageTransmittance)
{
#ifndef GE_RENDERER_REPO_ROOT
    GTEST_SKIP() << "GE_RENDERER_REPO_ROOT not defined";
#else
    // Part A: GPU verification of production GE_GICacheLevelForHit short-ray corner rule.
    static constexpr const char* kShortRayShader = R"(
#version 460
#define GE_GI_CACHE_PARAMS_BINDING 0
#define GE_GI_CACHE_CHECK_BINDING 1
#define GE_GI_CACHE_CHECK_READONLY
#define GE_GI_CACHE_PAYLOAD_BINDING 2
#define GE_GI_CACHE_PAYLOAD_READONLY
#include "Includes/gi_cache_common.glsl"

layout(std430, set = 0, binding = 3) buffer LevelOut { uint ge_levels[4]; };
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
void main()
{
    // Anchor at (0,0,0); corner hit at distance 40 m -> normal level = 2 (cellSize = 1.0 m).
    vec3 hitPos = vec3(40.0, 0.0, 0.0);
    ge_levels[0] = GE_GICacheLevelForHit(hitPos, 10.0);   // long ray (>= 1.0 m) -> level 2
    ge_levels[1] = GE_GICacheLevelForHit(hitPos, 0.4);    // short ray (< 1.0 m) -> finest level 0!
    ge_levels[2] = GE_GICacheLevelForHit(vec3(8.0, 0.0, 0.0), 5.0);  // inside 16 m -> level 0
    ge_levels[3] = GE_GICacheLevelForHit(vec3(80.0, 0.0, 0.0), 1.5); // at 80 m (level 3, cell=2.0 m), hitT=1.5 < 2.0 -> level 0!
}
)";
    ShaderProgramCompileResult compiled{};
    std::string err;
    ASSERT_TRUE(CompileInlineComputeWithEngineIncludes(*m_Device, kShortRayShader, "gi_cache_short_ray.comp",
                                                       compiled, err))
        << err;
    ComputePipelineDesc cpd{};
    cpd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(compiled.stageBytes.at("cs"));
    cpd.DebugName = "Test.GICacheShortRay";
    DescriptorSetLayoutDesc srLayout{};
    MaterialHelper::ApplyShaderMetaToComputeDesc(
        *m_Device, compiled.meta, cpd, MaterialBuilder::MergeMode::Auto, {true, 128},
        [&srLayout](uint32_t setIdx, DescriptorSetLayoutDesc& dsl)
        {
            if (setIdx == 0u)
                srLayout = dsl;
        },
        &err);
    const ComputePipelineId srPipe = m_Device->InternComputePipeline(std::move(cpd));
    ASSERT_TRUE(srPipe.IsValid());

    BufferHandle lvlRb = CreateStorageReadbackBuffer(*m_Device, 16u, "Test.ShortRayLevelsRb");
    m_OwnedBuffers.push_back(lvlRb);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    auto paramsUp = m_Frame->AllocUpload<GIWorldRadianceCache::ParamsGPU>();
    *paramsUp.Ptr = GIWorldRadianceCache::ParamsGPU{};
    paramsUp.Ptr->AnchorLocal = Vector4(0.0f, 0.0f, 0.0f, 0.25f);
    auto dummySsbo = m_Frame->AllocUpload(64u, 256u);
    std::memset(dummySsbo.Ptr, 0, 64u);
    const RG::RGBuffer lvlRbRG = m_Frame->ImportExternalBuffer("Test.ShortRayLevelsRb", lvlRb, 16u);
    const ShaderMeta* metaPtr = &compiled.meta;
    m_Frame->AddComputePass(
        "Test.ShortRayRule", PassPhase::kDefault,
        [lvlRbRG](RG::RGPassBuilder& p)
        {
            p.PreventCulling();
            p.Write(lvlRbRG, RG::RGBufferWrite::Storage);
        },
        [srPipe, srLayout, metaPtr, paramsUp, dummySsbo, lvlRb](RG::RGContext& ctx)
        {
            auto* dev = ctx.GetDevice();
            DescriptorSetDesc dsd{};
            dsd.layout = srLayout;
            dsd.transient = true;
            dsd.debugName = "Test.ShortRay.Set0";
            auto ds = dev->CreateDescriptorSet(dsd);
            NamedDescriptorWriter wd(dev, ds, *metaPtr, 0u);
            wd.AddUniformBuffer("GICacheParams", paramsUp.Buffer, paramsUp.Offset,
                                sizeof(GIWorldRadianceCache::ParamsGPU));
            wd.AddStorageBuffer("GICacheCheck", dummySsbo.Buffer, dummySsbo.Offset, 64u);
            wd.AddStorageBuffer("GICachePayload", dummySsbo.Buffer, dummySsbo.Offset, 64u);
            wd.AddStorageBuffer("LevelOut", lvlRb, 0u, 16u);
            wd.Flush();
            PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(srPipe);
            ctx.Cmd->SetPipeline(pipe);
            ctx.Cmd->BindDescriptorSet(0u, ds, pipe);
            ctx.Cmd->Dispatch(1u, 1u, 1u);
        });
    m_Frame->Execute();
    m_Device->WaitForIdle();

    uint32_t levels[4] = {};
    if (void* mapped = m_Device->MapBuffer(lvlRb))
    {
        std::memcpy(levels, mapped, sizeof(levels));
        m_Device->UnmapBuffer(lvlRb);
    }
    EXPECT_EQ(levels[0], 2u);
    EXPECT_EQ(levels[1], 0u) << "Short ray (hitT < cellSize) must resolve finest level 0";
    EXPECT_EQ(levels[2], 0u);
    EXPECT_EQ(levels[3], 0u) << "Short ray at 80 m (hitT 1.5 < 2.0 m) must resolve finest level 0";

    // Part B: 4-layer foliage sun-ray transmittance product prod(1 - coverage) via DDGIMaterialMapAtlas.
    ConfigureCompactCache(1024u, 256u, 128u, 256u, 64u);
    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t quadIdx =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(2.0f, 2.0f), true))->gpuMeshIndex;
    Material* opaqueMat =
        m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("FloorOpaque"));
    ASSERT_NE(opaqueMat, nullptr);

    GPUScene& scene = *m_Services->GetGPUScene();
    scene.AddInstance(MakeSceneInstance(quadIdx, opaqueMat->GetGpuSceneMaterialIndex(), Vector3(0.0f, 0.0f, 0.0f), 3.0f));
    // 4 stacked masked foliage canopies with coverages 0.20, 0.30, 0.40, 0.25 encoded via material alphaCutoff
    // (1 - alphaCutoff), leaving custom0 at GPUScene's default (1,1,1,1) to verify custom0.x is ignored!
    const std::array<float, 4> coverages = {0.20f, 0.30f, 0.40f, 0.25f};
    for (uint32_t i = 0u; i < 4u; ++i)
    {
        const std::string name = "CanopyFoliage_" + std::to_string(i);
        Material* foliageMat = m_Services->Materials().RegisterMaterialFromDocument(
            GUID::Generate(), MakeMaterialDoc(name.c_str(), MaterialAlphaMode::Mask));
        ASSERT_NE(foliageMat, nullptr);
        foliageMat->SetFloat(HashStringId("alphaCutoff"), 1.0f - coverages[i]);
        scene.AddInstance(MakeSceneInstance(quadIdx, foliageMat->GetGpuSceneMaterialIndex(),
                                            Vector3(0.0f, static_cast<float>(i + 1u), 0.0f), 3.0f,
                                            kInstanceFlagCastsShadows,
                                            Vector4(1.0f, 1.0f, 1.0f, 1.0f)));
    }

    DDGIMaterialMapAtlas mapAtlas(m_Device.get(), &m_Services->Materials());
    mapAtlas.Refresh();

    auto& traceScene = m_Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(m_Device.get(), sceneAS, &scene, &m_Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "Test.Foliage"));
    BuildTraceScene(traceScene, sceneAS);
    EXPECT_EQ(traceScene.StaticSet().FoliageInstanceCount(), 4u)
        << "GIStaticSetTracker must count live masked foliage instances";

    GIWorldRadianceCache::PreTraceInputs pre{};
    pre.WorldId = 41u;
    pre.SunDirectionWS = Vector3(0.0f, -1.0f, 0.0f);  // Straight overhead
    pre.SunRadiance = ColorLinear(10.0f, 10.0f, 10.0f, 1.0f);
    pre.InstanceCount = static_cast<uint32_t>(scene.GetInstances().size());
    pre.UseProbeTerm = false;
    pre.EnableSplitTest = false;
    pre.HasFoliage = traceScene.StaticSet().FoliageInstanceCount() > 0u;
    pre.MapTableBuffer = mapAtlas.GetTableBuffer();
    pre.MapTableBytes = mapAtlas.GetTableBytes();
    pre.MapAtlasTexture = mapAtlas.GetTexture();
    pre.MapAtlasSampler = mapAtlas.GetSampler();

    const std::array<GIWorldRadianceCache::CacheRequestGPU, 1> floorReq = {
        MakePrebakedRequest(Vector3(0.1f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
    };
    InjectRequestsAndIngest(floorReq, pre);

    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bFol = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    const GIWorldRadianceCache::PostTraceInputs post = MakeScenePostInputs(traceScene, sceneAS);
    m_Cache.DeclarePostTracePasses(*m_Frame, bFol, post);
    m_Frame->Execute();
    m_Device->WaitForIdle();

    const CacheReadback rb = ReadbackCache(bFol);
    bool foundFloor = false;
    const float expectedTransmittance = (1.0f - 0.20f) * (1.0f - 0.30f) * (1.0f - 0.40f) * (1.0f - 0.25f);
    for (uint32_t s = 0u; s < 1024u; ++s)
    {
        if (rb.Check[s] == kEmptySlot || rb.Check[s] == kTombstoneSlot)
            continue;
        const DecodedCell dc = DecodeCellFromBuffers(s, 1024u, rb.Check, rb.Payload);
        foundFloor = true;
        EXPECT_NEAR(dc.SunVis, expectedTransmittance, 0.01f)
            << "4-layer foliage sunVis must match exact product 0.252 within 8-bit quantization";
    }
    EXPECT_TRUE(foundFloor);
#endif
}

// ============================================================================
// GPU Test 6: Sun Mode (2.0x Cells = 1/3 Full + 2/3 Sun-Only, Identical Rays)
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, SunModeUpdates2xCellsOneThirdFullTwoThirdsSunOnlySameRayBudget)
{
    ConfigureCompactCache(4096u, 1024u, /*still=*/300u, /*sunMode=*/600u, /*split=*/64u);

    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t floorIdx =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(20.0f, 20.0f), true))->gpuMeshIndex;
    Material* mat = m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("SunModeFloor"));
    GPUScene& scene = *m_Services->GetGPUScene();
    scene.AddInstance(MakeSceneInstance(floorIdx, mat->GetGpuSceneMaterialIndex(), Vector3(0.0f, 0.0f, 0.0f), 30.0f));

    auto& traceScene = m_Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(m_Device.get(), sceneAS, &scene, &m_Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "Test.SunMode"));
    BuildTraceScene(traceScene, sceneAS);

    // Populate 600 distinct cells on the floor.
    std::vector<GIWorldRadianceCache::CacheRequestGPU> reqs;
    reqs.reserve(600u);
    for (uint32_t i = 0u; i < 600u; ++i)
    {
        const float x = static_cast<float>(i % 30u) * 0.5f + 0.1f;
        const float z = static_cast<float>(i / 30u) * 0.5f + 0.1f;
        reqs.push_back(MakePrebakedRequest(Vector3(x, 0.0f, z), Vector3(0.0f, 1.0f, 0.0f),
                                           ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)));
    }

    GIWorldRadianceCache::PreTraceInputs pre{};
    pre.WorldId = 51u;
    pre.SunDirectionWS = Vector3(0.0f, -1.0f, 0.0f);
    pre.SunRadiance = ColorLinear(8.0f, 8.0f, 8.0f, 1.0f);
    pre.InstanceCount = static_cast<uint32_t>(scene.GetInstances().size());
    pre.UseProbeTerm = false;
    pre.EnableSplitTest = false;
    pre.SunAngularSpeedOverrideDegPerSec = 0.0f;  // Still mode first

    InjectRequestsAndIngest(reqs, pre);

    // Run 1 frame in STILL mode: 300 full updates, 0 sun-only, 1200 rays.
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bStill = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    EXPECT_FALSE(bStill.SunModeActive);
    m_Cache.DeclarePostTracePasses(*m_Frame, bStill, MakeScenePostInputs(traceScene, sceneAS));
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 51u);
    const GIWorldRadianceCache::TelemetrySnapshot stillTel = m_Cache.GetTelemetry(51u);
    EXPECT_EQ(stillTel.LiveCells, 600u);
    EXPECT_EQ(stillTel.FullUpdates, 300u);
    EXPECT_EQ(stillTel.SunOnlyUpdates, 0u);
    EXPECT_EQ(stillTel.RaysTraced, 1200u);

    // Switch to SUN MODE (r = 3.0 deg/s > 0.02): 600 updates (2.0x) = 200 full (1/3) + 400 sun-only (2/3) = 1200 rays!
    pre.SunAngularSpeedOverrideDegPerSec = 3.0f;
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bSun = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    EXPECT_TRUE(bSun.SunModeActive);
    m_Cache.DeclarePostTracePasses(*m_Frame, bSun, MakeScenePostInputs(traceScene, sceneAS));
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 51u);
    const GIWorldRadianceCache::TelemetrySnapshot sunTel = m_Cache.GetTelemetry(51u);
    EXPECT_EQ(sunTel.FullUpdates + sunTel.SunOnlyUpdates, 600u) << "Sun Mode must update 2.0x still count";
    EXPECT_EQ(sunTel.FullUpdates, 200u) << "Sun Mode must allocate 1/3 full updates";
    EXPECT_EQ(sunTel.SunOnlyUpdates, 400u) << "Sun Mode must allocate 2/3 sun-only updates";
    EXPECT_EQ(sunTel.RaysTraced, stillTel.RaysTraced) << "Sun Mode must use the exact same ray budget";

    // Sun jump > 2 deg/frame must flag SunJumpedThisFrame and trigger pending resets.
    pre.SunDirectionWS = Vector3(0.173648f, -0.984808f, 0.0f);  // 10 deg jump in 1 frame
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bJump = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    EXPECT_TRUE(bJump.SunJumpedThisFrame);
    m_Cache.DeclarePostTracePasses(*m_Frame, bJump, MakeScenePostInputs(traceScene, sceneAS));
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();
    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 51u);
    EXPECT_EQ(m_Cache.GetTelemetry(51u).PendingResets, 600u);
}

// ============================================================================
// GPU Test 7: Probe Term P Residual Cancellation (Still & Lamp Ramp)
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, ProbeTermPResidualCancelsLeakAndTracksLampRamp)
{
    ConfigureCompactCache(1024u, 256u, 128u, 256u, 64u);

    // Closed 2 x 2 x 2 m dark box (x in [0, 2], y in [0, 2], z in [-1, 1]) so EVERY bounce ray
    // hits an existing seeded dark cell (0 radiance) while the synthetic probe atlas leaks P!
    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t quadXZ =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(1.0f, 1.0f), true))->gpuMeshIndex;
    const uint32_t quadYZ =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeVerticalWallXMesh(1.0f, 1.0f), true))->gpuMeshIndex;
    Mesh wallZMesh = MakeHorizontalQuadMesh(1.0f, 1.0f);
    for (Vertex& v : wallZMesh.Vertices)
    {
        const float zOld = v.Position[2];
        v.Position[2] = 0.0f;
        v.Position[1] = zOld;
        v.Normal[1] = 0.0f;
        v.Normal[2] = 1.0f;
    }
    const uint32_t quadXY =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, wallZMesh, true))->gpuMeshIndex;
    Material* mat = m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("DarkBoxMat"));
    const uint32_t matSlot = mat->GetGpuSceneMaterialIndex();
    GPUScene& scene = *m_Services->GetGPUScene();
    const uint32_t boxWallFlags = kInstanceFlagCastsShadows | kTestFlagDoubleSided;
    scene.AddInstance(MakeSceneInstance(quadXZ, matSlot, Vector3(1.0f, 0.0f, 0.0f), 2.0f, boxWallFlags));
    scene.AddInstance(MakeSceneInstance(quadXZ, matSlot, Vector3(1.0f, 2.0f, 0.0f), 2.0f, boxWallFlags));
    scene.AddInstance(MakeSceneInstance(quadYZ, matSlot, Vector3(0.0f, 1.0f, 0.0f), 2.0f, boxWallFlags));
    scene.AddInstance(MakeSceneInstance(quadYZ, matSlot, Vector3(2.0f, 1.0f, 0.0f), 2.0f, boxWallFlags));
    scene.AddInstance(MakeSceneInstance(quadXY, matSlot, Vector3(1.0f, 1.0f, -1.0f), 2.0f, boxWallFlags));
    scene.AddInstance(MakeSceneInstance(quadXY, matSlot, Vector3(1.0f, 1.0f, +1.0f), 2.0f, boxWallFlags));

    auto& traceScene = m_Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(m_Device.get(), sceneAS, &scene, &m_Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "Test.ProbeTerm"));
    BuildTraceScene(traceScene, sceneAS);

    // Create a 16x8 RGBA16F irradiance atlas & depth atlas for a 2x1x1 probe grid.
    // Probe 0 (x=0): dark room (irradiance=0, depth moment = 4.0 -> unoccluded).
    // Probe 1 (x=2): lit room across wall (irradiance=10.0, depth moment = 0.05 -> occluded by wall at chebyshevStrength=1.0!).
    TextureDesc atlasDesc{};
    atlasDesc.width = 16u;
    atlasDesc.height = 8u;
    atlasDesc.depth = 1u;
    atlasDesc.mipLevels = 1u;
    atlasDesc.arrayLayers = 1u;
    atlasDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
    atlasDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource) | static_cast<uint32_t>(TextureUsage::TransferDst);
    atlasDesc.debugName = "Test.ProbeIrrAtlas";
    const TextureHandle irrTex = m_Device->CreateTexture(atlasDesc);
    atlasDesc.debugName = "Test.ProbeDepthAtlas";
    const TextureHandle depthTex = m_Device->CreateTexture(atlasDesc);
    m_OwnedTextures.push_back(irrTex);
    m_OwnedTextures.push_back(depthTex);

    const SamplerHandle sampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearClamp("Test.ProbeAtlasSampler"));
    m_OwnedSamplers.push_back(sampler);

    GIWorldRadianceCache::PreTraceInputs pre{};
    pre.WorldId = 61u;
    pre.SunRadiance = ColorLinear(0.0f, 0.0f, 0.0f, 1.0f);
    pre.SkyScale = 0.0f;  // Sealed dark interior
    pre.InstanceCount = static_cast<uint32_t>(scene.GetInstances().size());
    pre.UseProbeTerm = true;
    pre.EnableSplitTest = false;

    // Seed ALL 6 interior faces of the 2x2x2 dark box so every bounce ray hits a converged dark cell.
    ConfigureCompactCache(2048u, 1024u, 512u, 1024u, 64u);
    std::vector<GIWorldRadianceCache::CacheRequestGPU> darkReqs;
    darkReqs.reserve(384u);
    const ColorLinear darkDiff(0.5f, 0.5f, 0.5f, 1.0f);
    const ColorLinear noEmit(0.0f, 0.0f, 0.0f, 1.0f);
    for (int32_t u = 0; u < 8; ++u)
    {
        for (int32_t v = 0; v < 8; ++v)
        {
            const float x = 0.125f + static_cast<float>(u) * 0.25f;
            const float y = 0.125f + static_cast<float>(u) * 0.25f;
            const float z = -0.875f + static_cast<float>(v) * 0.25f;
            darkReqs.push_back(MakePrebakedRequest(Vector3(x, 0.0f, z), Vector3(0.0f, +1.0f, 0.0f), darkDiff, noEmit));
            darkReqs.push_back(MakePrebakedRequest(Vector3(x, 2.0f, z), Vector3(0.0f, -1.0f, 0.0f), darkDiff, noEmit));
            darkReqs.push_back(MakePrebakedRequest(Vector3(0.0f, y, z), Vector3(+1.0f, 0.0f, 0.0f), darkDiff, noEmit));
            darkReqs.push_back(MakePrebakedRequest(Vector3(2.0f, y, z), Vector3(-1.0f, 0.0f, 0.0f), darkDiff, noEmit));
            darkReqs.push_back(MakePrebakedRequest(Vector3(x, 0.125f + static_cast<float>(v) * 0.25f, -1.0f),
                                                   Vector3(0.0f, 0.0f, +1.0f), darkDiff, noEmit));
            darkReqs.push_back(MakePrebakedRequest(Vector3(x, 0.125f + static_cast<float>(v) * 0.25f, +1.0f),
                                                   Vector3(0.0f, 0.0f, -1.0f), darkDiff, noEmit));
        }
    }
    InjectRequestsAndIngest(darkReqs, pre);

    // Still scene (lit room = 10.0): run 160 updates so the 8-sample prior warmup and recursive
    // 0.5-albedo closed-box multi-bounce decay settle bounceResidual to cancel P within <= 0.5%!
    GIWorldRadianceCache::FrameBindings bStill{};
    for (uint32_t i = 0u; i < 160u; ++i)
        bStill = RunProbeTermShadeFrame(pre, traceScene, sceneAS, irrTex, depthTex, sampler, 10.0f);

    const CacheReadback rbStill = ReadbackCache(bStill);
    uint32_t cellSlot = 0xFFFFFFFFu;
    for (uint32_t s = 0u; s < 2048u; ++s)
    {
        if (rbStill.Check[s] != kEmptySlot && rbStill.Check[s] != kTombstoneSlot)
        {
            const DecodedCell dc = DecodeCellFromBuffers(s, 2048u, rbStill.Check, rbStill.Payload);
            if (dc.NormalWS.y > 0.9f && std::fabs(dc.LocalInSector.x - 1.125f) < 0.05f &&
                std::fabs(dc.LocalInSector.z - 0.125f) < 0.05f)
            {
                cellSlot = s;
                break;
            }
        }
    }
    ASSERT_NE(cellSlot, 0xFFFFFFFFu);

    const DecodedCell dcStill = DecodeCellFromBuffers(cellSlot, 2048u, rbStill.Check, rbStill.Payload);
    EXPECT_GT(dcStill.ProbeTermP.r, 0.1f) << "Probe term P must capture the occluded probe's ~4.8% leak share";
    EXPECT_LT(dcStill.BounceResidual.x, -0.1f) << "Signed fp16 bounceResidual must be negative to cancel P";
    const float stillIrr = dcStill.EvaluateIrradianceOverPi(Vector3(0, -1, 0), ColorLinear(0, 0, 0, 1)).r;
    EXPECT_LE(stillIrr / 10.0f, 0.005f) << "Still-scene residual cancellation must hold thin-wall leak <= 0.5%";

    // Lamp ramp (+10% in lit room: 10.0 -> 11.0): residual stays negative, error stays <= 2% of lit irradiance!
    const GIWorldRadianceCache::FrameBindings bRamp =
        RunProbeTermShadeFrame(pre, traceScene, sceneAS, irrTex, depthTex, sampler, 11.0f);
    const CacheReadback rbRamp = ReadbackCache(bRamp);
    const DecodedCell dcRamp = DecodeCellFromBuffers(cellSlot, 2048u, rbRamp.Check, rbRamp.Payload);
    const float rampIrr = dcRamp.EvaluateIrradianceOverPi(Vector3(0, -1, 0), ColorLinear(0, 0, 0, 1)).r;
    EXPECT_LE(rampIrr / 11.0f, 0.02f) << "10% lamp ramp with chebyshevStrength=1.0 must stay <= 2% of lit irradiance";
}

// ============================================================================
// GPU Test 8: Changing Lights (Flicker 2.4%, Strobe, Moving Light <= 25%, 60% Step)
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, ChangingLightsFlickerStrobeMovingLightAnd60PercentStep)
{
    ConfigureCompactCache(2048u, 512u, 200u, 400u, 64u);

    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t floorIdx =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(12.0f, 12.0f), true))->gpuMeshIndex;
    Material* mat = m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("LightTestFloor"));
    GPUScene& scene = *m_Services->GetGPUScene();
    scene.AddInstance(MakeSceneInstance(floorIdx, mat->GetGpuSceneMaterialIndex(), Vector3(0.0f, 0.0f, 0.0f), 18.0f));

    auto& traceScene = m_Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(m_Device.get(), sceneAS, &scene, &m_Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "Test.ChangingLights"));
    BuildTraceScene(traceScene, sceneAS);

    // Inject 100 floor cells under the lamp (so moving-light budget cap 200/4 = 50 is exercised!).
    std::vector<GIWorldRadianceCache::CacheRequestGPU> floorCells;
    for (uint32_t i = 0u; i < 100u; ++i)
    {
        const float x = -2.0f + static_cast<float>(i % 10u) * 0.4f;
        const float z = -2.0f + static_cast<float>(i / 10u) * 0.4f;
        floorCells.push_back(MakePrebakedRequest(Vector3(x, 0.0f, z), Vector3(0.0f, 1.0f, 0.0f),
                                                 ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)));
    }

    GIWorldRadianceCache::PreTraceInputs pre{};
    pre.WorldId = 71u;
    pre.SunRadiance = ColorLinear(0.0f, 0.0f, 0.0f, 1.0f);
    pre.SkyScale = 0.0f;
    pre.TotalLightCount = 1u;
    pre.InstanceCount = static_cast<uint32_t>(scene.GetInstances().size());
    pre.UseProbeTerm = false;
    pre.EnableSplitTest = false;
    InjectRequestsAndIngest(floorCells, pre);

    // 1. 30% 8 Hz flickering lamp at (0, 2, 0): 0 resets and cell lightMean ripple ~2.4% (< 5%).
    // Warm up 16 frames at steady 10.0 first.
    GIWorldRadianceCache::FrameBindings bLast{};
    for (uint32_t f = 0u; f < 16u; ++f)
        bLast = RunSinglePointLightFrame(pre, traceScene, sceneAS, Vector3(0.0f, 2.0f, 0.0f), 10.0f);

    float minMean = 1.0e9f;
    float maxMean = 0.0f;
    uint32_t flickerResets = 0u;
    for (uint32_t f = 0u; f < 30u; ++f)
    {
        const float phase = 2.0f * Mathematics::Pi * 8.0f * static_cast<float>(f) / 60.0f;
        const float intensity = 10.0f * (1.0f + 0.30f * std::sin(phase));
        bLast = RunSinglePointLightFrame(pre, traceScene, sceneAS, Vector3(0.0f, 2.0f, 0.0f), intensity);
        GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 71u);
        flickerResets += m_Cache.GetTelemetry(71u).PendingResets;
        if (f >= 10u)
        {
            const auto* hist = GIWorldLightGridTestAccess::FindLightHistory(m_LightGrid, 777u, 71u);
            ASSERT_NE(hist, nullptr);
            minMean = std::min(minMean, hist->MeanIntensity);
            maxMean = std::max(maxMean, hist->MeanIntensity);
        }
    }
    EXPECT_EQ(flickerResets, 0u) << "30% 8 Hz flicker must trigger 0 resets";
    const float ripple = (maxMean - minMean) / (2.0f * 10.0f);
    EXPECT_LT(ripple, 0.05f) << "Flicker mean ripple must be ~2.4% (< 5%)";

    // 2. Step to 60% (factor 1.67 <= 1.7): MUST trigger 0 resets!
    for (uint32_t f = 0u; f < 16u; ++f)
        bLast = RunSinglePointLightFrame(pre, traceScene, sceneAS, Vector3(0.0f, 2.0f, 0.0f), 10.0f);
    bLast = RunSinglePointLightFrame(pre, traceScene, sceneAS, Vector3(0.0f, 2.0f, 0.0f), 6.0f);
    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 71u);
    EXPECT_EQ(m_Cache.GetTelemetry(71u).PendingResets, 0u) << "60% step (factor 1.67 <= 1.7) must trigger 0 resets";

    // 3. Strobe (10x spikes every 2 frames): cell resets capped by 30-frame cooldown (<= 1 reset/cell/30 frames)!
    uint32_t strobeResetFrames = 0u;
    for (uint32_t f = 0u; f < 30u; ++f)
    {
        const float intensity = (f % 2u == 0u) ? 50.0f : 1.0f;
        bLast = RunSinglePointLightFrame(pre, traceScene, sceneAS, Vector3(0.0f, 2.0f, 0.0f), intensity);
        GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 71u);
        if (m_Cache.GetTelemetry(71u).PendingResets > 0u)
            ++strobeResetFrames;
    }
    EXPECT_LE(strobeResetFrames, 2u) << "Strobe resets must be throttled by 30-frame cell cooldown";

    // 4. Moving light: 100 cells see the moving light, but P1 moving-light bucket caps at <= 25% of shadeBudget (50)!
    for (uint32_t f = 0u; f < 4u; ++f)
    {
        bLast = RunSinglePointLightFrame(pre, traceScene, sceneAS,
                                         Vector3(0.1f * static_cast<float>(f + 1u), 2.0f, 0.0f), 10.0f);
    }

    const CacheReadback rbMove = ReadbackCache(bLast);
    uint32_t movingFlaggedCells = 0u;
    uint32_t cappedLightNCells = 0u;
    for (uint32_t s = 0u; s < 2048u; ++s)
    {
        if (rbMove.Check[s] == kEmptySlot || rbMove.Check[s] == kTombstoneSlot)
            continue;
        const DecodedCell dc = DecodeCellFromBuffers(s, 2048u, rbMove.Check, rbMove.Payload);
        if ((dc.Flags4 & 4u) != 0u)
            ++movingFlaggedCells;
        if (dc.LightN > 0u && dc.LightN <= 2u)
            ++cappedLightNCells;
    }
    EXPECT_EQ(movingFlaggedCells, 100u) << "Cells under moving light must set seesMoverOrMovingLight flag";
    EXPECT_GT(cappedLightNCells, 0u) << "Moving-light cells must cap lightN at 2";
    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 71u);
    const GIWorldRadianceCache::TelemetrySnapshot moveTel = m_Cache.GetTelemetry(71u);
    EXPECT_LE(moveTel.FullUpdates, 50u)
        << "100 moving-light cells must be capped at <= 1/4 of shadeBudget (200 / 4 = 50)";
}

// ============================================================================
// GPU Test 9: Closed-Box Analytic & GIEmitter Energy Parity (<= 2%)
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, ClosedBoxAnalyticAndGIEmitterParityWithin2Percent)
{
    ConfigureCompactCache(2048u, 1024u, 512u, 1024u, 64u);

    // Build a sealed 2 x 2 x 2 m box (x, y, z in [-1, +1]) with 6 opaque static walls.
    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t quadXZ =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(1.0f, 1.0f), true))->gpuMeshIndex;
    const uint32_t quadYZ =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeVerticalWallXMesh(1.0f, 1.0f), true))->gpuMeshIndex;
    Mesh wallZMesh = MakeHorizontalQuadMesh(1.0f, 1.0f);
    for (Vertex& v : wallZMesh.Vertices)
    {
        const float zOld = v.Position[2];
        v.Position[2] = 0.0f;
        v.Position[1] = zOld;
        v.Normal[1] = 0.0f;
        v.Normal[2] = 1.0f;
    }
    const uint32_t quadXY =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, wallZMesh, true))->gpuMeshIndex;

    Material* mat = m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("ClosedBoxWall"));
    const uint32_t matSlot = mat->GetGpuSceneMaterialIndex();
    GPUScene& scene = *m_Services->GetGPUScene();
    const uint32_t boxWallFlags = kInstanceFlagCastsShadows | kTestFlagDoubleSided;
    scene.AddInstance(MakeSceneInstance(quadXZ, matSlot, Vector3(0.0f, -1.0f, 0.0f), 2.0f, boxWallFlags));
    scene.AddInstance(MakeSceneInstance(quadXZ, matSlot, Vector3(0.0f, +1.0f, 0.0f), 2.0f, boxWallFlags));
    scene.AddInstance(MakeSceneInstance(quadYZ, matSlot, Vector3(-1.0f, 0.0f, 0.0f), 2.0f, boxWallFlags));
    scene.AddInstance(MakeSceneInstance(quadYZ, matSlot, Vector3(+1.0f, 0.0f, 0.0f), 2.0f, boxWallFlags));
    scene.AddInstance(MakeSceneInstance(quadXY, matSlot, Vector3(0.0f, 0.0f, -1.0f), 2.0f, boxWallFlags));
    scene.AddInstance(MakeSceneInstance(quadXY, matSlot, Vector3(0.0f, 0.0f, +1.0f), 2.0f, boxWallFlags));

    auto& traceScene = m_Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(m_Device.get(), sceneAS, &scene, &m_Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "Test.ClosedBox"));
    BuildTraceScene(traceScene, sceneAS);

    // Populate ALL 6 interior faces on the 0.25 m cell grid (8x8 = 64 cells/face -> 384 cells total!).
    // Uniform albedo rho = 0.5, uniform emission L_e = 1.0 -> exact analytic steady-state L_o = L_e / (1 - rho) = 2.0!
    constexpr float kRho = 0.5f;
    constexpr float kEmit = 1.0f;
    std::vector<GIWorldRadianceCache::CacheRequestGPU> boxReqs;
    boxReqs.reserve(384u);
    for (int32_t u = 0; u < 8; ++u)
    {
        for (int32_t v = 0; v < 8; ++v)
        {
            const float a = -0.875f + static_cast<float>(u) * 0.25f;
            const float b = -0.875f + static_cast<float>(v) * 0.25f;
            const ColorLinear diff(kRho, kRho, kRho, 1.0f);
            const ColorLinear emit(kEmit, kEmit, kEmit, 1.0f);
            boxReqs.push_back(MakePrebakedRequest(Vector3(a, -1.0f, b), Vector3(0.0f, +1.0f, 0.0f), diff, emit));
            boxReqs.push_back(MakePrebakedRequest(Vector3(a, +1.0f, b), Vector3(0.0f, -1.0f, 0.0f), diff, emit));
            boxReqs.push_back(MakePrebakedRequest(Vector3(-1.0f, a, b), Vector3(+1.0f, 0.0f, 0.0f), diff, emit));
            boxReqs.push_back(MakePrebakedRequest(Vector3(+1.0f, a, b), Vector3(-1.0f, 0.0f, 0.0f), diff, emit));
            boxReqs.push_back(MakePrebakedRequest(Vector3(a, b, -1.0f), Vector3(0.0f, 0.0f, +1.0f), diff, emit));
            boxReqs.push_back(MakePrebakedRequest(Vector3(a, b, +1.0f), Vector3(0.0f, 0.0f, -1.0f), diff, emit));
        }
    }

    GIWorldRadianceCache::PreTraceInputs pre{};
    pre.WorldId = 81u;
    pre.SunRadiance = ColorLinear(0.0f, 0.0f, 0.0f, 1.0f);
    pre.SkyScale = 0.0f;
    pre.InstanceCount = static_cast<uint32_t>(scene.GetInstances().size());
    pre.UseProbeTerm = false;
    pre.EnableSplitTest = false;
    InjectRequestsAndIngest(boxReqs, pre);

    // Run shading iterations until the multi-bounce geometric series converges (sum rho^k = 1 / (1 - 0.5) = 2.0).
    // With cap 32, running ~260 iterations converges within << 0.5% of 2.0.
    GIWorldRadianceCache::FrameBindings bBox{};
    for (uint32_t step = 0u; step < 260u; ++step)
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        bBox = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
        m_Cache.DeclarePostTracePasses(*m_Frame, bBox, MakeScenePostInputs(traceScene, sceneAS));
        m_Frame->Execute();
        m_Device->WaitForIdle();
    }

    const CacheReadback rbBox = ReadbackCache(bBox);
    double sumRad = 0.0;
    uint32_t count = 0u;
    for (uint32_t s = 0u; s < 2048u; ++s)
    {
        if (rbBox.Check[s] == kEmptySlot || rbBox.Check[s] == kTombstoneSlot)
            continue;
        const DecodedCell dc = DecodeCellFromBuffers(s, 2048u, rbBox.Check, rbBox.Payload);
        const ColorLinear rad = dc.EvaluateRadiance(Vector3(0, -1, 0), ColorLinear(0, 0, 0, 1));
        sumRad += static_cast<double>(rad.r);
        ++count;
    }
    ASSERT_EQ(count, 384u);
    const double meanRad = sumRad / static_cast<double>(count);
    const double analytic = static_cast<double>(kEmit) / (1.0 - static_cast<double>(kRho));  // 2.0
    const double relErr = std::fabs(meanRad - analytic) / analytic;
    EXPECT_LE(relErr, 0.02) << "Closed-box analytic radiance mean=" << meanRad << " vs exact=" << analytic;

    // Part B: Closed box with 0 wall emission and ONE central GIEmitter type-3 sphere proxy in GIWorldLightGrid!
    // Every wall cell receives direct lightMean E_dir/pi from the central emitter proxy + infinite diffuse bounce:
    //   mean(L_total) = rho * mean(E_dir/pi) / (1 - rho).
    //   Exact ratio: mean(totalIrradianceOverPi) / mean(lightMean) == 1 / (1 - rho) == 2.0!
    std::vector<GIWorldRadianceCache::CacheRequestGPU> emitterBoxReqs;
    emitterBoxReqs.reserve(384u);
    for (int32_t u = 0; u < 8; ++u)
    {
        for (int32_t v = 0; v < 8; ++v)
        {
            const float a = -0.875f + static_cast<float>(u) * 0.25f;
            const float b = -0.875f + static_cast<float>(v) * 0.25f;
            const ColorLinear diff(kRho, kRho, kRho, 1.0f);
            const ColorLinear noEmit(0.0f, 0.0f, 0.0f, 1.0f);
            emitterBoxReqs.push_back(MakePrebakedRequest(Vector3(a, -1.0f, b), Vector3(0.0f, +1.0f, 0.0f), diff, noEmit));
            emitterBoxReqs.push_back(MakePrebakedRequest(Vector3(a, +1.0f, b), Vector3(0.0f, -1.0f, 0.0f), diff, noEmit));
            emitterBoxReqs.push_back(MakePrebakedRequest(Vector3(-1.0f, a, b), Vector3(+1.0f, 0.0f, 0.0f), diff, noEmit));
            emitterBoxReqs.push_back(MakePrebakedRequest(Vector3(+1.0f, a, b), Vector3(-1.0f, 0.0f, 0.0f), diff, noEmit));
            emitterBoxReqs.push_back(MakePrebakedRequest(Vector3(a, b, -1.0f), Vector3(0.0f, 0.0f, +1.0f), diff, noEmit));
            emitterBoxReqs.push_back(MakePrebakedRequest(Vector3(a, b, +1.0f), Vector3(0.0f, 0.0f, -1.0f), diff, noEmit));
        }
    }

    GIWorldRadianceCache::PreTraceInputs preEmit = pre;
    preEmit.WorldId = 82u;
    preEmit.TotalLightCount = 1u;
    InjectRequestsAndIngest(emitterBoxReqs, preEmit);

    const GIWorldLightGrid::LightInput emitterProxy =
        GIWorldLightGrid::MakeEmitterLightInput(9001u, 0u, Vector3(0.0f, 0.0f, 0.0f), 0.15f, 8.0f,
                                                ColorLinear(12.0f, 12.0f, 12.0f, 1.0f));
    const std::array<GIWorldLightGrid::LightInput, 1> emitterLights = {emitterProxy};

    GIWorldRadianceCache::FrameBindings bEmit{};
    for (uint32_t step = 0u; step < 260u; ++step)
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const GIWorldLightGrid::FrameBindings lg =
            m_LightGrid.DeclareBuildPassWithLights(*m_Frame, emitterLights, Vector3(0.0f, 0.0f, 0.0f), 82u);
        bEmit = m_Cache.DeclarePreTracePasses(*m_Frame, preEmit);

        const size_t lightBytes = 16u + sizeof(TestPackedLightGPU);
        auto lightUp = m_Frame->AllocUpload(lightBytes, 256u);
        std::memset(lightUp.Ptr, 0, lightBytes);
        *static_cast<uint32_t*>(lightUp.Ptr) = 1u;
        TestPackedLightGPU pl{};
        pl.Type = 3u;  // GIEmitter sphere proxy
        pl.CastsShadows = 1u;
        pl.CastsLight = 1u;
        pl.PosRange = Vector4(0.0f, 0.0f, 0.0f, emitterProxy.Range);
        pl.DirIntensity = Vector4(0.0f, -1.0f, 0.0f, 1.0f);
        pl.ColorAreaWidth = Vector4(12.0f, 12.0f, 12.0f, 1.0f);
        pl.AreaParams = Vector4(1.0f, 0.15f, 2.0f, 1.0f);
        std::memcpy(static_cast<uint8_t*>(lightUp.Ptr) + 16u, &pl, sizeof(pl));

        GIWorldRadianceCache::PostTraceInputs post = MakeScenePostInputs(traceScene, sceneAS);
        post.LightGrid = lg;
        post.LightBuffer = lightUp.Buffer;
        post.LightOffset = lightUp.Offset;
        post.LightBytes = lightBytes;
        m_Cache.DeclarePostTracePasses(*m_Frame, bEmit, post);
        m_Frame->Execute();
        m_Device->WaitForIdle();
    }

    const CacheReadback rbEmit = ReadbackCache(bEmit);
    double sumDirect = 0.0;
    double sumTotalIrr = 0.0;
    uint32_t emitCount = 0u;
    for (uint32_t s = 0u; s < 2048u; ++s)
    {
        if (rbEmit.Check[s] == kEmptySlot || rbEmit.Check[s] == kTombstoneSlot)
            continue;
        const DecodedCell dc = DecodeCellFromBuffers(s, 2048u, rbEmit.Check, rbEmit.Payload);
        sumDirect += static_cast<double>(dc.LightMean.r);
        sumTotalIrr += static_cast<double>(dc.EvaluateIrradianceOverPi(Vector3(0, -1, 0), ColorLinear(0, 0, 0, 1)).r);
        ++emitCount;
    }
    ASSERT_EQ(emitCount, 384u);
    ASSERT_GT(sumDirect, 100.0);
    const double energyGainRatio = sumTotalIrr / sumDirect;
    const double analyticRatio = 1.0 / (1.0 - static_cast<double>(kRho));  // 2.0
    EXPECT_LE(std::fabs(energyGainRatio - analyticRatio) / analyticRatio, 0.02)
        << "GIEmitter closed-box energy gain ratio=" << energyGainRatio << " vs analytic=" << analyticRatio;
}

// ============================================================================
// GPU Test 10: Per-World Isolation, Live OnDeviceRebuilt Recovery & 3 Telemetry Counters
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, PerWorldGpuIsolationOnDeviceRebuiltRecoveryAndTelemetryCounters)
{
    ConfigureCompactCache(1024u, 256u, 100u, 200u, 64u);

    // Populate world 1 with 10 cells (untested splits) and world 2 with 3 cells + 1 sibling.
    std::vector<GIWorldRadianceCache::CacheRequestGPU> w1Reqs;
    for (uint32_t i = 0u; i < 10u; ++i)
    {
        w1Reqs.push_back(MakePrebakedRequest(Vector3(static_cast<float>(i) + 0.1f, 0.0f, 0.1f),
                                             Vector3(0.0f, 1.0f, 0.0f), ColorLinear(0.5f, 0.5f, 0.5f, 1.0f),
                                             ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)));
    }
    const std::array<GIWorldRadianceCache::CacheRequestGPU, 3> w2PrimReqs = {
        MakePrebakedRequest(Vector3(1.1f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), 0u, 0u),
        MakePrebakedRequest(Vector3(3.1f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), 0u, 0u),
        MakePrebakedRequest(Vector3(5.1f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), 0u, 0u),
    };
    const std::array<GIWorldRadianceCache::CacheRequestGPU, 1> w2SibReq = {
        MakePrebakedRequest(Vector3(1.1f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f), 0u, 1u),
    };

    GIWorldRadianceCache::PreTraceInputs pre1{};
    pre1.WorldId = 1u;
    pre1.EnableSplitTest = false;
    pre1.UseProbeTerm = false;

    GIWorldRadianceCache::PreTraceInputs pre2 = pre1;
    pre2.WorldId = 2u;

    InjectRequestsAndIngest(w1Reqs, pre1);
    InjectRequestsAndIngest(w2PrimReqs, pre2);
    InjectRequestsAndIngest(w2SibReq, pre2);

    GIWorldRadianceCache::PostTraceInputs emptyPost{};
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings b1 = m_Cache.DeclarePreTracePasses(*m_Frame, pre1);
    m_Cache.DeclarePostTracePasses(*m_Frame, b1, emptyPost);
    const GIWorldRadianceCache::FrameBindings b2 = m_Cache.DeclarePreTracePasses(*m_Frame, pre2);
    m_Cache.DeclarePostTracePasses(*m_Frame, b2, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 1u);
    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 2u);
    const GIWorldRadianceCache::TelemetrySnapshot t1 = m_Cache.GetTelemetry(1u);
    const GIWorldRadianceCache::TelemetrySnapshot t2 = m_Cache.GetTelemetry(2u);

    // Verify all 3 required telemetry counters: UpdatePeriodFrames, PendingSplits, SiblingCount!
    EXPECT_EQ(t1.LiveCells, 10u);
    EXPECT_EQ(t1.PendingSplits, 10u);
    EXPECT_EQ(t1.SiblingCount, 0u);
    EXPECT_FLOAT_EQ(t1.UpdatePeriodFrames, 1.0f);

    EXPECT_EQ(t2.LiveCells, 4u);
    EXPECT_EQ(t2.PendingSplits, 3u) << "Sibling entries (subBit=1) must not set UNTESTED_SPLIT";
    EXPECT_EQ(t2.SiblingCount, 1u);
    EXPECT_FLOAT_EQ(t2.UpdatePeriodFrames, 1.0f);

    // Multi-world live VRAM reporting: 2 worlds -> 1 world -> 0 when inactive.
    const uint64_t perWorld = GIWorldRadianceCacheTestAccess::GetPerWorldGpuBytes(m_Cache);
    EXPECT_GE(m_Cache.GetTotalGpuBytes(), 2u * perWorld);
    m_Cache.RemoveWorld(2u);
    EXPECT_GE(m_Cache.GetTotalGpuBytes(), perWorld);
    EXPECT_LT(m_Cache.GetTotalGpuBytes(), 2u * perWorld);

    // Real device rebuild recovery: shut down old device and rebuild on a fresh IDevice.
    m_Device->WaitForIdle();
    m_LightGrid.Shutdown();
    m_Frame.reset();
    m_Upload.reset();
    m_Transient.reset();
    m_Persistent.reset();
    if (m_Services)
    {
        m_Services->Shutdown();
        m_Services.reset();
    }
    m_Device->WaitForIdle();
    m_Device->Shutdown();
    m_Device.reset();

    m_Device = CreateRayQueryDevice(/*enableVulkanValidation=*/true);
    ASSERT_NE(m_Device, nullptr);
    m_Device->ResetValidationStats();
    m_Services = std::make_unique<RenderServices>();
    ASSERT_TRUE(m_Services->Initialize(m_Device.get()));
    m_Persistent = std::make_unique<RG::RGResourcePool>(m_Device.get());
    m_Transient = std::make_unique<RG::RGTransientPool>(m_Device.get());
    m_Upload = std::make_unique<RG::RGUploadRing>(m_Device.get(), 3u, 8u * 1024u * 1024u);
    m_Frame = std::make_unique<RG::RGFrame>(m_Device.get(), m_Persistent.get(), m_Transient.get(), m_Upload.get());
    ASSERT_TRUE(m_LightGrid.Initialize(m_Device.get()));

    m_Cache.OnDeviceRebuilt(m_Device.get());
    EXPECT_EQ(m_Cache.GetTelemetry(1u).LiveCells, 0u);
    EXPECT_EQ(GIWorldRadianceCacheTestAccess::GetFrameIndex(m_Cache, 1u), 0u);
    ConfigureCompactCache(1024u, 256u, 100u, 200u, 64u);

    // Re-populate cleanly on the rebuilt device and verify live recovery.
    InjectRequestsAndIngest(w1Reqs, pre1);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bRec = m_Cache.DeclarePreTracePasses(*m_Frame, pre1);
    ASSERT_TRUE(bRec.Valid);
    m_Cache.DeclarePostTracePasses(*m_Frame, bRec, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 1u);
    EXPECT_EQ(m_Cache.GetTelemetry(1u).LiveCells, 10u);

    m_Cache.RemoveWorld(1u);
    EXPECT_EQ(m_Cache.GetTotalGpuBytes(), 0u);
}

TEST_F(GIWorldRadianceCacheGpuTest, SteadyStateDeclaresMakeZeroHeapAllocations)
{
    ConfigureCompactCache(1024u, 256u, 64u, 128u, 32u);

    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t floorIdx =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(4.0f, 4.0f), true))->gpuMeshIndex;
    Material* mat = m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("ZeroAllocFloor"));
    ASSERT_NE(mat, nullptr);

    GPUScene& scene = *m_Services->GetGPUScene();
    scene.AddInstance(MakeSceneInstance(floorIdx, mat->GetGpuSceneMaterialIndex(), Vector3(0.0f, 0.0f, 0.0f), 5.0f));
    const uint32_t boxSlot = scene.AddInstance(MakeSceneInstance(floorIdx, mat->GetGpuSceneMaterialIndex(), Vector3(1.1f, 0.0f, 0.1f), 0.5f));

    auto& traceScene = m_Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(m_Device.get(), sceneAS, &scene, &m_Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "Test.ZeroAlloc"));
    BuildTraceScene(traceScene, sceneAS);

    GIStaticSetTracker tracker;
    scene.BeginFrame();
    tracker.Update(1u, scene, 1.0f);
    scene.RemoveInstance(boxSlot);
    scene.BeginFrame();
    tracker.Update(2u, scene, 1.0f);
    ASSERT_GT(tracker.RetainedChangeBoxCount(), 0u);
    for (int32_t gx = -50; gx < 50; ++gx)
        GIStaticSetTrackerTestAccess::SetGenerationCell(tracker, Vector3Int(gx, 0, 0), 1u);

    const std::array<GIWorldLightGrid::LightInput, 1> lights = {
        GIWorldLightGrid::MakeEmitterLightInput(5001u, 0u, Vector3(0.0f, 2.0f, 0.0f), 0.2f, 8.0f,
                                                ColorLinear(4.0f, 4.0f, 4.0f, 1.0f)),
    };

    GIWorldRadianceCache::PreTraceInputs pre{};
    pre.WorldId = 99u;
    pre.StaticSet = &tracker;
    pre.InstanceCount = static_cast<uint32_t>(scene.GetInstances().size());
    pre.TotalLightCount = 1u;
    pre.EnableSplitTest = true;
    pre.UseProbeTerm = false;

    // Warm up persistent RG buffers, pipelines (including Split, Shade, ShadeCommit), scratch vectors, and rings.
    for (uint32_t w = 0u; w < 3u; ++w)
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const GIWorldLightGrid::FrameBindings lg =
            m_LightGrid.DeclareBuildPassWithLights(*m_Frame, lights, Vector3(0.0f, 0.0f, 0.0f), 99u);
        const GIWorldRadianceCache::FrameBindings b = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
        ASSERT_TRUE(b.Valid);
        GIWorldRadianceCache::PostTraceInputs fullPost = MakeScenePostInputs(traceScene, sceneAS);
        fullPost.LightGrid = lg;
        m_Cache.DeclarePostTracePasses(*m_Frame, b, fullPost);
        m_Frame->Execute();
        m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();
    }

    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldLightGrid::FrameBindings lgSteady =
        m_LightGrid.DeclareBuildPassWithLights(*m_Frame, lights, Vector3(0.0f, 0.0f, 0.0f), 99u);
    GIWorldRadianceCache::PostTraceInputs fullPostSteady = MakeScenePostInputs(traceScene, sceneAS);
    fullPostSteady.LightGrid = lgSteady;
    if constexpr (Memory::Testing::kEngineAllocationsCounted)
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        const GIWorldRadianceCache::FrameBindings b = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
        m_Cache.DeclarePostTracePasses(*m_Frame, b, fullPostSteady);
        const uint64_t allocs = scope.Count();
        ASSERT_TRUE(b.Valid);
        EXPECT_EQ(allocs, 0u)
            << "Steady-state pre-trace + full post-trace (Evict/Split/Shade/Commit) must allocate zero heap memory";
    }
    else
    {
        const GIWorldRadianceCache::FrameBindings b = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
        m_Cache.DeclarePostTracePasses(*m_Frame, b, fullPostSteady);
        ASSERT_TRUE(b.Valid);
    }
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();
}

// ============================================================================
// GPU Test: Recycled Buffer Zero-Init, Sector-Cross Request, Probe Overflow,
// High-Load Eviction, Bounce Ceiling/Zero-Clamp, and Back-Face Rejection
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, RemoveWorldZeroInitsRecycledBuffersSectorCrossOverflowAndBounceCap)
{
    // RemoveWorld followed by immediate re-enable on the same RGPersistentResources must zero-init.
    ConfigureCompactCache(256u, 512u, 128u, 256u, 32u);
    GIWorldRadianceCache::PreTraceInputs preA{};
    preA.WorldId = 101u;
    preA.EnableSplitTest = false;
    preA.UseProbeTerm = false;

    const std::array<GIWorldRadianceCache::CacheRequestGPU, 4> initCells = {
        MakePrebakedRequest(Vector3(1.1f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
        MakePrebakedRequest(Vector3(2.1f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
        MakePrebakedRequest(Vector3(3.1f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
        MakePrebakedRequest(Vector3(4.1f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
    };
    InjectRequestsAndIngest(initCells, preA);

    GIWorldRadianceCache::PostTraceInputs emptyPost{};
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bBeforeRm = m_Cache.DeclarePreTracePasses(*m_Frame, preA);
    m_Cache.DeclarePostTracePasses(*m_Frame, bBeforeRm, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();
    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 101u);
    ASSERT_EQ(m_Cache.GetTelemetry(101u).LiveCells, 4u);

    // Remove world 101 and re-enable immediately on the same RGPersistentResources pool (< 300 frames!).
    // Verify CheckRG is zeroed ALREADY after DeclarePreTracePasses (before DDGI.TraceHW or Evict runs).
    m_Cache.RemoveWorld(101u);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bReEnable = m_Cache.DeclarePreTracePasses(*m_Frame, preA);
    ASSERT_TRUE(bReEnable.Valid);
    m_Frame->Execute();
    m_Device->WaitForIdle();
    const CacheReadback rbReEnablePre = ReadbackCache(bReEnable);
    uint32_t ghostSlots = 0u;
    for (uint32_t s = 0u; s < 256u; ++s)
    {
        if (rbReEnablePre.Check[s] != kEmptySlot)
            ++ghostSlots;
    }
    EXPECT_EQ(ghostSlots, 0u)
        << "Immediate re-enable after RemoveWorld must zero-init recycled persistent CheckRG before TraceHW";
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bReEnablePost = m_Cache.DeclarePreTracePasses(*m_Frame, preA);
    m_Cache.DeclarePostTracePasses(*m_Frame, bReEnablePost, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();
    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 101u);
    EXPECT_EQ(m_Cache.GetTelemetry(101u).LiveCells, 0u);
    EXPECT_EQ(m_Cache.GetTelemetry(101u).TombstonesMarked, 0u);

    // 1-frame-delayed request across a 1,024 m AnchorSector crossing keeps Frame N's anchor sector.
    GIWorldRadianceCache::PreTraceInputs preSec{};
    preSec.WorldId = 102u;
    preSec.AnchorSector = Vector3Int(10, 0, 0);
    preSec.EnableSplitTest = false;
    preSec.UseProbeTerm = false;

    const GIWorldRadianceCache::CacheRequestGPU secReq =
        MakePrebakedRequest(Vector3(12.1f, 0.0f, 7.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f));
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bSec0 = m_Cache.DeclarePreTracePasses(*m_Frame, preSec);
    ASSERT_TRUE(bSec0.Valid);
    {
        const uint32_t writeSlot = bSec0.CounterSlotCur & 1u;
        const size_t totalBytes = 2u * sizeof(GIWorldRadianceCache::CacheRequestGPU);
        auto reqUp = m_Frame->AllocUpload(totalBytes, 256u);
        std::memset(reqUp.Ptr, 0, totalBytes);
        static_cast<uint32_t*>(reqUp.Ptr)[writeSlot] = 1u;
        std::memcpy(static_cast<uint8_t*>(reqUp.Ptr) + sizeof(GIWorldRadianceCache::CacheRequestGPU), &secReq,
                    sizeof(secReq));
        m_Frame->AddPass(
            "Test.UploadSectorCrossReq", PassPhase::kDefault,
            [bSec0](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Write(bSec0.RequestsRG, RG::RGBufferWrite::CopyDst);
            },
            [bSec0, reqUp](RG::RGContext& ctx)
            {
                ctx.Cmd->CopyBuffer(reqUp.Buffer, ctx.GetBuffer(bSec0.RequestsRG),
                                    2u * sizeof(GIWorldRadianceCache::CacheRequestGPU), reqUp.Offset, 0u);
            });
    }
    m_Frame->Execute();
    m_Device->WaitForIdle();

    // Advance AnchorSector by +1 sector (+1,024 m) before Frame N+1 ingests Frame N's request.
    preSec.AnchorSector = Vector3Int(11, 0, 0);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bSec1 = m_Cache.DeclarePreTracePasses(*m_Frame, preSec);
    ASSERT_TRUE(bSec1.Valid);
    m_Cache.DeclarePostTracePasses(*m_Frame, bSec1, emptyPost);
    m_Frame->Execute();
    m_Device->WaitForIdle();

    const CacheReadback rbSec = ReadbackCache(bSec1);
    bool foundSecCell = false;
    for (uint32_t s = 0u; s < 256u; ++s)
    {
        if (rbSec.Check[s] == kEmptySlot || rbSec.Check[s] == kTombstoneSlot)
            continue;
        const DecodedCell dc = DecodeCellFromBuffers(s, 256u, rbSec.Check, rbSec.Payload);
        foundSecCell = true;
        // OriginSector is (10, 0, 0) -> cell stored from PrevAnchorSector (10, 0, 0) must have SectorOffset (0, 0, 0)!
        EXPECT_EQ(dc.SectorOffset.x, 0) << "1-frame-delayed request must rebase against PrevAnchorSector (10), not (11)";
        EXPECT_NEAR(dc.LocalInSector.x, 12.1f, 0.02f);
        EXPECT_NEAR(dc.LocalInSector.z, 7.1f, 0.02f);
    }
    EXPECT_TRUE(foundSecCell);

    // High-load telemetry feedback (>= 0.80 -> LevelBias=1; >= 0.90 -> LevelBias=2 & age 512 evict).
    std::vector<GIWorldRadianceCache::CacheRequestGPU> loadReqs;
    loadReqs.reserve(280u);
    for (uint32_t i = 0u; i < 280u; ++i)
    {
        const float x = 0.1f + static_cast<float>(i % 20u) * 0.5f;
        const float z = 0.1f + static_cast<float>(i / 20u) * 0.5f;
        loadReqs.push_back(MakePrebakedRequest(Vector3(x, 0.0f, z), Vector3(0.0f, 1.0f, 0.0f),
                                               ColorLinear(0.5f, 0.5f, 0.5f, 1.0f),
                                               ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)));
    }
    GIWorldRadianceCache::PreTraceInputs preLoad{};
    preLoad.WorldId = 103u;
    preLoad.EnableSplitTest = false;
    preLoad.UseProbeTerm = false;
    InjectRequestsAndIngest(loadReqs, preLoad);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bLoad80 = m_Cache.DeclarePreTracePasses(*m_Frame, preLoad);
    m_Cache.DeclarePostTracePasses(*m_Frame, bLoad80, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();
    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 103u);
    EXPECT_GE(m_Cache.GetTelemetry(103u).LoadFactor, 0.80f);

    // Push past 90% (>= 231/256), then verify critical-load eviction age (512 frames < 32,768).
    std::vector<GIWorldRadianceCache::CacheRequestGPU> extraReqs;
    extraReqs.reserve(300u);
    for (uint32_t i = 280u; i < 580u; ++i)
    {
        const float x = 0.1f + static_cast<float>(i % 20u) * 0.5f;
        const float z = 0.1f + static_cast<float>(i / 20u) * 0.5f;
        extraReqs.push_back(MakePrebakedRequest(Vector3(x, 0.0f, z), Vector3(0.0f, 1.0f, 0.0f),
                                                ColorLinear(0.5f, 0.5f, 0.5f, 1.0f),
                                                ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)));
    }
    InjectRequestsAndIngest(extraReqs, preLoad);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bLoad90 = m_Cache.DeclarePreTracePasses(*m_Frame, preLoad);
    m_Cache.DeclarePostTracePasses(*m_Frame, bLoad90, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();
    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 103u);
    const GIWorldRadianceCache::TelemetrySnapshot tel90 = m_Cache.GetTelemetry(103u);
    EXPECT_GE(tel90.LoadFactor, 0.90f);

    const uint32_t curFrame = GIWorldRadianceCacheTestAccess::GetFrameIndex(m_Cache, 103u);
    GIWorldRadianceCacheTestAccess::SetFrameIndex(m_Cache, 103u, curFrame + 600u);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bCritEvict = m_Cache.DeclarePreTracePasses(*m_Frame, preLoad);
    m_Cache.DeclarePostTracePasses(*m_Frame, bCritEvict, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();
    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 103u);
    EXPECT_GT(m_Cache.GetTelemetry(103u).TombstonesMarked, 0u)
        << "Critical load (>= 0.90) must tighten unread eviction threshold to 512 frames";

    // 8-slot linear probe window overflow must safely return GE_GI_CACHE_INVALID_SLOT.
#ifdef GE_RENDERER_REPO_ROOT
    static constexpr const char* kOverflowShader = R"(
#version 460
#define GE_GI_CACHE_PARAMS_BINDING 0
#define GE_GI_CACHE_CHECK_BINDING 1
#define GE_GI_CACHE_PAYLOAD_BINDING 2
#include "Includes/gi_cache_common.glsl"

layout(std430, set = 0, binding = 3) buffer OverflowOut { uvec4 ge_out; };
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;
void main()
{
    uint cap = 64u;
    uint base = 10u;
    for (uint i = 0u; i < 8u; ++i)
        ge_giCacheCheck[(base + i) & (cap - 1u)] = 0x1000u + i;
    bool inserted = false;
    uint res = GE_GICacheFindOrInsertSlot(base, 0x9999u, cap, inserted);
    uint intact = 1u;
    for (uint i = 0u; i < 8u; ++i)
    {
        if (ge_giCacheCheck[(base + i) & (cap - 1u)] != (0x1000u + i))
            intact = 0u;
    }
    ge_out = uvec4(res, inserted ? 1u : 0u, intact, 0u);
}
)";
    ShaderProgramCompileResult ovComp{};
    std::string ovErr;
    ASSERT_TRUE(CompileInlineComputeWithEngineIncludes(*m_Device, kOverflowShader, "gi_cache_probe_overflow.comp",
                                                       ovComp, ovErr))
        << ovErr;
    ComputePipelineDesc ovCpd{};
    ovCpd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(ovComp.stageBytes.at("cs"));
    ovCpd.DebugName = "Test.GICacheProbeOverflow";
    DescriptorSetLayoutDesc ovLayout{};
    MaterialHelper::ApplyShaderMetaToComputeDesc(
        *m_Device, ovComp.meta, ovCpd, MaterialBuilder::MergeMode::Auto, {true, 128},
        [&ovLayout](uint32_t setIdx, DescriptorSetLayoutDesc& dsl)
        {
            if (setIdx == 0u)
                ovLayout = dsl;
        },
        &ovErr);
    const ComputePipelineId ovPipe = m_Device->InternComputePipeline(std::move(ovCpd));
    ASSERT_TRUE(ovPipe.IsValid());

    BufferHandle ovRb = CreateStorageReadbackBuffer(*m_Device, 16u, "Test.ProbeOverflowRb");
    m_OwnedBuffers.push_back(ovRb);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    auto ovCheckUp = m_Frame->AllocUpload(256u, 256u);
    auto ovParamUp = m_Frame->AllocUpload<GIWorldRadianceCache::ParamsGPU>();
    std::memset(ovCheckUp.Ptr, 0, 256u);
    *ovParamUp.Ptr = GIWorldRadianceCache::ParamsGPU{};
    const RG::RGBuffer ovRbRG = m_Frame->ImportExternalBuffer("Test.ProbeOverflowRb", ovRb, 16u);
    const ShaderMeta* ovMeta = &ovComp.meta;
    m_Frame->AddComputePass(
        "Test.ProbeOverflow", PassPhase::kDefault,
        [ovRbRG](RG::RGPassBuilder& p)
        {
            p.PreventCulling();
            p.Write(ovRbRG, RG::RGBufferWrite::Storage);
        },
        [ovPipe, ovLayout, ovMeta, ovParamUp, ovCheckUp, ovRb](RG::RGContext& ctx)
        {
            auto* dev = ctx.GetDevice();
            DescriptorSetDesc dsd{};
            dsd.layout = ovLayout;
            dsd.transient = true;
            dsd.debugName = "Test.ProbeOverflow.Set0";
            auto ds = dev->CreateDescriptorSet(dsd);
            NamedDescriptorWriter wd(dev, ds, *ovMeta, 0u);
            wd.AddUniformBuffer("GICacheParams", ovParamUp.Buffer, ovParamUp.Offset,
                                sizeof(GIWorldRadianceCache::ParamsGPU));
            wd.AddStorageBuffer("GICacheCheck", ovCheckUp.Buffer, ovCheckUp.Offset, 256u);
            wd.AddStorageBuffer("GICachePayload", ovCheckUp.Buffer, ovCheckUp.Offset, 256u);
            wd.AddStorageBuffer("OverflowOut", ovRb, 0u, 16u);
            wd.Flush();
            PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(ovPipe);
            ctx.Cmd->SetPipeline(pipe);
            ctx.Cmd->BindDescriptorSet(0u, ds, pipe);
            ctx.Cmd->Dispatch(1u, 1u, 1u);
        });
    m_Frame->Execute();
    m_Device->WaitForIdle();

    uint32_t ovRes[4] = {};
    if (void* mapped = m_Device->MapBuffer(ovRb))
    {
        std::memcpy(ovRes, mapped, sizeof(ovRes));
        m_Device->UnmapBuffer(ovRb);
    }
    EXPECT_EQ(ovRes[0], 0xFFFFFFFFu) << "Full 8-slot linear probe window must return GE_GI_CACHE_INVALID_SLOT";
    EXPECT_EQ(ovRes[1], 0u);
    EXPECT_EQ(ovRes[2], 1u) << "Overflow probe must not corrupt any of the 8 occupied slots";
#endif

    // RadianceClamp == 0 admits zero bounce; BounceIntensity > 1 caps at 0.9; one-sided back-face rejected.
    ConfigureCompactCache(1024u, 256u, 128u, 256u, 32u);
    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t oneSidedQuad =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(4.0f, 4.0f), true))->gpuMeshIndex;
    Material* mat = m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("BackfaceQuadMat"));
    ASSERT_NE(mat, nullptr);

    GPUScene& scene = *m_Services->GetGPUScene();
    // Place one-sided +Y quad at y = 0 (floor) and another one-sided +Y quad at y = 1.5 (ceiling):
    // upward bounce rays from y = 0 hit the BACK (-Y) face of the y = 1.5 quad!
    scene.AddInstance(MakeSceneInstance(oneSidedQuad, mat->GetGpuSceneMaterialIndex(), Vector3(0.0f, 0.0f, 0.0f), 5.0f,
                                        kInstanceFlagCastsShadows));
    scene.AddInstance(MakeSceneInstance(oneSidedQuad, mat->GetGpuSceneMaterialIndex(), Vector3(0.0f, 1.5f, 0.0f), 5.0f,
                                        kInstanceFlagCastsShadows));

    auto& traceScene = m_Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(m_Device.get(), sceneAS, &scene, &m_Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "Test.BackfaceAndClamp"));
    BuildTraceScene(traceScene, sceneAS);

    GIWorldRadianceCache::PreTraceInputs preBf{};
    preBf.WorldId = 104u;
    preBf.SunRadiance = ColorLinear(0.0f, 0.0f, 0.0f, 1.0f);
    preBf.SkyScale = 0.0f;
    preBf.InstanceCount = static_cast<uint32_t>(scene.GetInstances().size());
    preBf.UseProbeTerm = false;
    preBf.EnableSplitTest = false;
    preBf.BounceIntensity = 2.0f;
    preBf.RadianceClamp = 0.0f;

    const std::array<GIWorldRadianceCache::CacheRequestGPU, 1> bfReq = {
        MakePrebakedRequest(Vector3(0.1f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(1.0f, 1.0f, 1.0f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
    };
    InjectRequestsAndIngest(bfReq, preBf);

    // Run 2 frames: bounce rays hit the back face of the y=1.5 quad -> must NOT enqueue a new cell, and bounce == 0.
    GIWorldRadianceCache::FrameBindings bBf{};
    for (uint32_t f = 0u; f < 2u; ++f)
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        bBf = m_Cache.DeclarePreTracePasses(*m_Frame, preBf);
        m_Cache.DeclarePostTracePasses(*m_Frame, bBf, MakeScenePostInputs(traceScene, sceneAS));
        m_Frame->Execute();
        m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();
    }
    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 104u);
    EXPECT_EQ(m_Cache.GetTelemetry(104u).LiveCells, 1u)
        << "One-sided back-face bounce hits must not enqueue or insert a cache cell";
    EXPECT_EQ(m_Cache.GetTelemetry(104u).RequestsInserted, 0u);

    // Test RadianceClamp == 0 vs RadianceClamp > 0 against an open sky (SkyScale = 10.0, diffuse = 1.0, BounceIntensity = 2.0).
    // Remove ceiling quad so bounce rays see sky (unclamped bounce would be 10.0 * 2.0 = 20.0; 0.9 ceiling bounds it!).
    scene.RemoveInstance(1u);
    BuildTraceScene(traceScene, sceneAS);
    preBf.SkyScale = 10.0f;
    preBf.RadianceClamp = 0.0f;
    // Create a uniform white sky cubemap (value 1.0) so sky miss radiance is 10.0.
    TextureDesc skyDesc{};
    skyDesc.width = 4u;
    skyDesc.height = 4u;
    skyDesc.depth = 1u;
    skyDesc.mipLevels = 1u;
    skyDesc.arrayLayers = 6u;
    skyDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
    skyDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource) | static_cast<uint32_t>(TextureUsage::TransferDst);
    skyDesc.flags = TextureCreateFlags::CubeCompatible;
    skyDesc.debugName = "Test.WhiteSkyCube";
    const TextureHandle skyTex = m_Device->CreateTexture(skyDesc);
    const SamplerHandle skySampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearClamp("Test.SkySampler"));
    m_OwnedTextures.push_back(skyTex);
    m_OwnedSamplers.push_back(skySampler);

    const auto shadeAgainstSky = [this, &preBf, &traceScene, sceneAS, skyTex, skySampler]() -> DecodedCell
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const RG::RGTexture skyRG = m_Frame->ImportExternalTexture(
            "Test.WhiteSkyCube", skyTex, ResourceState::Undefined, TextureFormat::R16G16B16A16_FLOAT, 1u, 6u);
        auto skyUp = m_Frame->AllocUpload(4u * 4u * 8u, 256u);
        auto* h = static_cast<uint16_t*>(skyUp.Ptr);
        for (uint32_t k = 0u; k < 4u * 4u * 4u; ++k)
            h[k] = 0x3C00u;  // fp16 1.0
        m_Frame->AddPass(
            "Test.UploadWhiteSky", PassPhase::kEarlySetup,
            [skyRG](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Write(skyRG, RG::RGTextureWrite::CopyDst);
            },
            [skyTex, skyUp](RG::RGContext& ctx)
            {
                for (uint32_t face = 0u; face < 6u; ++face)
                    ctx.Cmd->CopyBufferToTextureSubresource(skyUp.Buffer, skyTex, 0u, face, 4u, 4u, skyUp.Offset, 32u);
            });
        const GIWorldRadianceCache::FrameBindings b = m_Cache.DeclarePreTracePasses(*m_Frame, preBf);
        GIWorldRadianceCache::PostTraceInputs post = MakeScenePostInputs(traceScene, sceneAS);
        post.SkyIrradiance = skyTex;
        post.SkySampler = skySampler;
        post.SkyIrradianceRG = skyRG;
        m_Cache.DeclarePostTracePasses(*m_Frame, b, post);
        m_Frame->Execute();
        m_Device->WaitForIdle();
        const CacheReadback rb = ReadbackCache(b);
        for (uint32_t s = 0u; s < 1024u; ++s)
        {
            if (rb.Check[s] != kEmptySlot && rb.Check[s] != kTombstoneSlot)
                return DecodeCellFromBuffers(s, 1024u, rb.Check, rb.Payload);
        }
        return DecodedCell{};
    };

    // Bounce residual stores UNSHAPED arriving E/pi (smoothly moving from 0 toward sky=10.0),
    // while read-time shaping (GE_DDGIShapeBounce) enforces RadianceClamp == 0 -> 0 and 0.9 gain cap!
    const DecodedCell dcZeroClamp = shadeAgainstSky();
    EXPECT_GT(dcZeroClamp.BounceResidual.x, 0.5f)
        << "Bounce residual must store unshaped arriving E/pi independently of RadianceClamp";
    EXPECT_NEAR(dcZeroClamp.EvaluateRadiance(preBf.SunDirectionWS, preBf.SunRadiance, 2.0f, 0.0f).r, 0.0f, 1.0e-3f)
        << "Read-time RadianceClamp == 0 must admit zero bounce (never unbounded)";

    // Now set RadianceClamp = 100.0 with diffuse = 1.0, BounceIntensity = 2.0, sky = 10.0:
    // Converge unshaped residual toward 10.0 and verify read-time 0.9 gain cap bounds radiance <= 9.0!
    preBf.WorldId = 105u;
    preBf.RadianceClamp = 100.0f;
    InjectRequestsAndIngest(bfReq, preBf);
    DecodedCell dcCapped{};
    for (uint32_t k = 0u; k < 64u; ++k)
        dcCapped = shadeAgainstSky();
    EXPECT_GT(dcCapped.BounceResidual.x, 8.5f);
    const float shapedRad =
        dcCapped.EvaluateRadiance(preBf.SunDirectionWS, preBf.SunRadiance, 2.0f, 100.0f).r;
    EXPECT_LE(shapedRad, 9.01f)
        << "Hue-preserving 0.9 gain ceiling must cap diffuse(1.0)*BounceIntensity(2.0)*sky(10.0) at <= 9.0";
    EXPECT_NEAR(shapedRad, dcCapped.BounceResidual.x * 0.9f, 0.1f);
}

// ============================================================================
// GPU Test: Unshaded bounceN == 0 Applies GE_DDGIShapeBounce Cap & Zero Scale
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, UnshadedBounceNZeroAppliesShapeBounceCapAndZeroIntensity)
{
#ifndef GE_RENDERER_REPO_ROOT
    GTEST_SKIP() << "GE_RENDERER_REPO_ROOT not defined";
#else
    static constexpr const char* kBounceNZeroShader = R"(
#version 460
#define GE_GI_CACHE_PARAMS_BINDING 0
#define GE_GI_CACHE_CHECK_BINDING 1
#define GE_GI_CACHE_PAYLOAD_BINDING 2
#include "Includes/gi_cache_common.glsl"

layout(std430, set = 0, binding = 3) buffer EvalOut
{
    vec4 ge_radiance;
    vec4 ge_shadedRadiance;
    vec4 ge_halfAlbedoRadiance;
    vec4 ge_halfAlbedoShadedRadiance;
    vec4 ge_halfAlbedoClampedRadiance;
    vec4 ge_halfAlbedoClampedShadedRadiance;
};
layout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;

void main()
{
    uint cap = GICacheParams.uConfig.x;
    float bi = GICacheParams.uShadeParams.w;
    float rc = GICacheParams.uShadeParams.z;

    uint slot = 0u;
    ge_giCacheCheck[slot] = 12345u;
    GE_GICacheWriteNewCell(slot, cap, ivec3(0), vec3(1.0, 0.0, 1.0), vec3(0.0, 1.0, 0.0), 0u,
                           vec3(1.0, 1.0, 1.0), vec3(0.0), 0u, 0u, 0u, vec3(10.0, 10.0, 10.0), 1u, 0u);
    ge_radiance = vec4(GE_GICacheEvaluateRadiance(slot, cap, GICacheParams.uSunDirWS.xyz,
                                                  GICacheParams.uSunRadiance.rgb, bi, rc),
                       1.0);
    // Shaded cell (bounceN=8, residual=0, P=10) must match unshaded cell identically under read-time shaping.
    ge_giCachePayload[6u * cap + slot] = GE_GICachePackPlane6(0.0, 8u, 0u, 0u, GE_GI_P6_PAYLOAD_READY);
    ge_shadedRadiance = vec4(GE_GICacheEvaluateRadiance(slot, cap, GICacheParams.uSunDirWS.xyz,
                                                        GICacheParams.uSunRadiance.rgb, bi, rc),
                             1.0);

    // Non-unit albedo parity: diffuse = 0.5, incoming = 6.0 -> outgoing bounce = 3.0.
    uint slotHalf = 1u;
    ge_giCacheCheck[slotHalf] = 12346u;
    GE_GICacheWriteNewCell(slotHalf, cap, ivec3(0), vec3(2.0, 0.0, 1.0), vec3(0.0, 1.0, 0.0), 0u,
                           vec3(0.5, 0.5, 0.5), vec3(0.0), 0u, 0u, 0u, vec3(6.0, 6.0, 6.0), 1u, 0u);
    ge_halfAlbedoRadiance = vec4(GE_GICacheEvaluateRadiance(slotHalf, cap, GICacheParams.uSunDirWS.xyz,
                                                            GICacheParams.uSunRadiance.rgb, bi, rc),
                                 1.0);
    ge_giCachePayload[6u * cap + slotHalf] = GE_GICachePackPlane6(0.0, 8u, 0u, 0u, GE_GI_P6_PAYLOAD_READY);
    ge_halfAlbedoShadedRadiance = vec4(GE_GICacheEvaluateRadiance(slotHalf, cap, GICacheParams.uSunDirWS.xyz,
                                                                  GICacheParams.uSunRadiance.rgb, bi, rc),
                                       1.0);

    // Non-unit albedo above ceiling: diffuse = 0.5, incoming = 10.0, clamp = 3.0 -> both yield radiance 3.0.
    uint slotHalfClamp = 2u;
    ge_giCacheCheck[slotHalfClamp] = 12347u;
    GE_GICacheWriteNewCell(slotHalfClamp, cap, ivec3(0), vec3(3.0, 0.0, 1.0), vec3(0.0, 1.0, 0.0), 0u,
                           vec3(0.5, 0.5, 0.5), vec3(0.0), 0u, 0u, 0u, vec3(10.0, 10.0, 10.0), 1u, 0u);
    ge_halfAlbedoClampedRadiance = vec4(GE_GICacheEvaluateRadiance(slotHalfClamp, cap, GICacheParams.uSunDirWS.xyz,
                                                                   GICacheParams.uSunRadiance.rgb, bi, rc),
                                        1.0);
    ge_giCachePayload[6u * cap + slotHalfClamp] = GE_GICachePackPlane6(0.0, 8u, 0u, 0u, GE_GI_P6_PAYLOAD_READY);
    ge_halfAlbedoClampedShadedRadiance =
        vec4(GE_GICacheEvaluateRadiance(slotHalfClamp, cap, GICacheParams.uSunDirWS.xyz,
                                        GICacheParams.uSunRadiance.rgb, bi, rc),
             1.0);
}
)";
    ShaderProgramCompileResult compiled{};
    std::string err;
    ASSERT_TRUE(CompileInlineComputeWithEngineIncludes(*m_Device, kBounceNZeroShader,
                                                       "gi_cache_bounce_n_zero.comp", compiled, err))
        << err;

    ComputePipelineDesc cpd{};
    cpd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(compiled.stageBytes.at("cs"));
    cpd.DebugName = "Test.GICacheBounceNZero";
    DescriptorSetLayoutDesc dsl{};
    MaterialHelper::ApplyShaderMetaToComputeDesc(
        *m_Device, compiled.meta, cpd, MaterialBuilder::MergeMode::Auto, {true, 128},
        [&dsl](uint32_t setIdx, DescriptorSetLayoutDesc& layout)
        {
            if (setIdx == 0u)
                dsl = layout;
        },
        &err);
    const ComputePipelineId pipeId = m_Device->InternComputePipeline(std::move(cpd));
    ASSERT_TRUE(pipeId.IsValid());

    struct EvalResult
    {
        Vector4 Radiance{};
        Vector4 ShadedRadiance{};
        Vector4 HalfAlbedoRadiance{};
        Vector4 HalfAlbedoShadedRadiance{};
        Vector4 HalfAlbedoClampedRadiance{};
        Vector4 HalfAlbedoClampedShadedRadiance{};
    };

    const auto runCase = [&](float bounceIntensity, float radianceClamp) -> EvalResult
    {
        BufferHandle outRb = CreateStorageReadbackBuffer(*m_Device, sizeof(EvalResult), "Test.BounceNZeroRb");
        m_OwnedBuffers.push_back(outRb);
        m_Frame->BeginFrame(++m_RgFrameSeq);

        auto paramUp = m_Frame->AllocUpload<GIWorldRadianceCache::ParamsGPU>();
        *paramUp.Ptr = GIWorldRadianceCache::ParamsGPU{};
        paramUp.Ptr->Config[0] = 16u;
        paramUp.Ptr->Config[3] = 1u;
        paramUp.Ptr->ShadeParams = Vector4(0.005f, 1.0f, radianceClamp, bounceIntensity);

        BufferDesc scratchDesc{};
        scratchDesc.size = 16u * 52u;
        scratchDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
        scratchDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
        scratchDesc.debugName = "Test.BounceNZeroScratch";
        const RG::RGBuffer chkRG = m_Frame->CreateBuffer("Test.BounceNZeroChk", scratchDesc);
        const RG::RGBuffer payRG = m_Frame->CreateBuffer("Test.BounceNZeroPay", scratchDesc);
        const RG::RGBuffer outRG = m_Frame->ImportExternalBuffer("Test.BounceNZeroRb", outRb, sizeof(EvalResult));
        const ShaderMeta* metaPtr = &compiled.meta;

        m_Frame->AddComputePass(
            "Test.BounceNZero", PassPhase::kDefault,
            [chkRG, payRG, outRG](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Write(chkRG, RG::RGBufferWrite::Storage);
                p.Write(payRG, RG::RGBufferWrite::Storage);
                p.Write(outRG, RG::RGBufferWrite::Storage);
            },
            [pipeId, dsl, metaPtr, paramUp, chkRG, payRG, outRb](RG::RGContext& ctx)
            {
                auto* dev = ctx.GetDevice();
                DescriptorSetDesc dsd{};
                dsd.layout = dsl;
                dsd.transient = true;
                dsd.debugName = "Test.BounceNZero.Set0";
                auto ds = dev->CreateDescriptorSet(dsd);
                NamedDescriptorWriter wd(dev, ds, *metaPtr, 0u);
                wd.AddUniformBuffer("GICacheParams", paramUp.Buffer, paramUp.Offset,
                                    sizeof(GIWorldRadianceCache::ParamsGPU));
                wd.AddStorageBuffer("GICacheCheck", ctx.GetBuffer(chkRG), 0u, 16u * 52u);
                wd.AddStorageBuffer("GICachePayload", ctx.GetBuffer(payRG), 0u, 16u * 52u);
                wd.AddStorageBuffer("EvalOut", outRb, 0u, sizeof(EvalResult));
                wd.Flush();
                PipelineHandle pipe = ctx.GetOrCreatePipelineVariant(pipeId);
                ctx.Cmd->SetPipeline(pipe);
                ctx.Cmd->BindDescriptorSet(0u, ds, pipe);
                ctx.Cmd->Dispatch(1u, 1u, 1u);
            });
        m_Frame->Execute();
        m_Device->WaitForIdle();

        EvalResult res{};
        if (void* mapped = m_Device->MapBuffer(outRb))
        {
            std::memcpy(&res, mapped, sizeof(res));
            m_Device->UnmapBuffer(outRb);
        }
        return res;
    };

    // bounceN == 0 and bounceN > 0 with BounceIntensity == 0.0 must yield exact zero bounce.
    const EvalResult zeroRes = runCase(/*bounceIntensity=*/0.0f, /*radianceClamp=*/100.0f);
    EXPECT_FLOAT_EQ(zeroRes.Radiance.x, 0.0f)
        << "bounceN == 0 with BounceIntensity == 0 must return exact 0 radiance";
    EXPECT_FLOAT_EQ(zeroRes.ShadedRadiance.x, 0.0f)
        << "bounceN > 0 with BounceIntensity == 0 must return exact 0 radiance";

    // diffuse = 1.0, BounceIntensity = 1.0, incoming = 10.0 must be capped at <= 0.9 * 10 = 9.0.
    const EvalResult cap1Res = runCase(/*bounceIntensity=*/1.0f, /*radianceClamp=*/100.0f);
    EXPECT_GT(cap1Res.Radiance.x, 0.0f);
    EXPECT_LE(cap1Res.Radiance.x, 9.01f);
    EXPECT_NEAR(cap1Res.Radiance.x, 9.0f, 0.1f);
    EXPECT_FLOAT_EQ(cap1Res.ShadedRadiance.x, cap1Res.Radiance.x);

    // BounceIntensity = 2.0 still respects the 0.9 gain cap for both bounceN == 0 and bounceN > 0.
    const EvalResult cap2Res = runCase(/*bounceIntensity=*/2.0f, /*radianceClamp=*/100.0f);
    EXPECT_NEAR(cap2Res.Radiance.x, 9.0f, 0.1f);
    EXPECT_FLOAT_EQ(cap2Res.ShadedRadiance.x, cap2Res.Radiance.x);

    // RadianceClamp = 3.0 bounds outgoing bounce luminance identically for bounceN == 0 and bounceN > 0.
    const EvalResult clampRes = runCase(/*bounceIntensity=*/1.0f, /*radianceClamp=*/3.0f);
    EXPECT_NEAR(clampRes.Radiance.x, 3.0f, 0.1f);
    EXPECT_FLOAT_EQ(clampRes.ShadedRadiance.x, clampRes.Radiance.x);
    EXPECT_NEAR(clampRes.HalfAlbedoRadiance.x, 3.0f, 0.1f)
        << "Non-unit albedo (diffuse=0.5, incoming=6.0, clamp=3.0) radiance must stay 3.0";
    EXPECT_FLOAT_EQ(clampRes.HalfAlbedoShadedRadiance.x, clampRes.HalfAlbedoRadiance.x);
    EXPECT_NEAR(clampRes.HalfAlbedoClampedRadiance.x, 3.0f, 0.1f);
    EXPECT_FLOAT_EQ(clampRes.HalfAlbedoClampedShadedRadiance.x, clampRes.HalfAlbedoClampedRadiance.x);
#endif
}

// ============================================================================
// GPU Test: Multiple Directional Lights + Brightest Sun Match Direct NEE
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, MultipleDirectionalLightsAndBrightestSunMatchDirectNEE)
{
    ConfigureCompactCache(1024u, 256u, 128u, 256u, 32u);

    // Pack order puts dim blue moon at index 0 and brighter warm sun at index 1.
    std::array<DDGIProbeFeatureTestAccess::PackedLight, 2> packedPair{};
    // Index 0: dim blue moon from (-0.5, +1.0, 0.0) -> travel dir (+0.5, -1.0, 0.0).
    const Vector3 moonDirWS = Vector3(0.5f, -1.0f, 0.0f).NormalizeOr(Vector3(0.0f, -1.0f, 0.0f));
    packedPair[0].Type = 0u;
    packedPair[0].CastsShadows = 1u;
    packedPair[0].CastsLight = 1u;
    packedPair[0].DirectionWS = moonDirWS;
    packedPair[0].Color = Vector3(0.2f, 0.3f, 0.9f);
    packedPair[0].Intensity = 2.0f;

    // Index 1: bright warm sun from (+0.4, +1.0, 0.0) -> travel dir (-0.4, -1.0, 0.0).
    const Vector3 sunDirWS = Vector3(-0.4f, -1.0f, 0.0f).NormalizeOr(Vector3(0.0f, -1.0f, 0.0f));
    packedPair[1].Type = 0u;
    packedPair[1].CastsShadows = 1u;
    packedPair[1].CastsLight = 1u;
    packedPair[1].DirectionWS = sunDirWS;
    packedPair[1].Color = Vector3(1.0f, 0.9f, 0.7f);
    packedPair[1].Intensity = 8.0f;

    // Edge cases for SelectPrimarySun: empty span, CastsLight == 0, non-directional, non-finite intensity.
    {
        Vector3 unusedDir{};
        ColorLinear unusedRad{};
        const std::span<const DDGIProbeFeatureTestAccess::PackedLight> emptySpan{};
        EXPECT_EQ(DDGIProbeFeatureTestAccess::SelectPrimarySun(emptySpan, unusedDir, unusedRad),
                  GIWorldRadianceCache::kInvalidLightIndex)
            << "SelectPrimarySun must return kInvalidLightIndex when no lights exist";

        std::array<DDGIProbeFeatureTestAccess::PackedLight, 4> invalidLights{};
        invalidLights[0].Type = 1u;  // point light
        invalidLights[0].CastsLight = 1u;
        invalidLights[0].Color = Vector3(1.0f, 1.0f, 1.0f);
        invalidLights[0].Intensity = 10.0f;

        invalidLights[1].Type = 0u;  // directional with CastsLight == 0
        invalidLights[1].CastsLight = 0u;
        invalidLights[1].Color = Vector3(1.0f, 1.0f, 1.0f);
        invalidLights[1].Intensity = 10.0f;

        invalidLights[2].Type = 0u;  // directional with +inf intensity
        invalidLights[2].CastsLight = 1u;
        invalidLights[2].Color = Vector3(1.0f, 1.0f, 1.0f);
        invalidLights[2].Intensity = std::numeric_limits<float>::infinity();

        invalidLights[3].Type = 0u;  // directional with NaN intensity
        invalidLights[3].CastsLight = 1u;
        invalidLights[3].Color = Vector3(1.0f, 1.0f, 1.0f);
        invalidLights[3].Intensity = std::numeric_limits<float>::quiet_NaN();

        EXPECT_EQ(DDGIProbeFeatureTestAccess::SelectPrimarySun(invalidLights, unusedDir, unusedRad),
                  GIWorldRadianceCache::kInvalidLightIndex)
            << "SelectPrimarySun must reject non-directional, CastsLight==0, and non-finite intensities";
    }

    Vector3 selectedSunDir{};
    ColorLinear selectedSunRad{};
    const uint32_t selectedSunIdx =
        DDGIProbeFeatureTestAccess::SelectPrimarySun(packedPair, selectedSunDir, selectedSunRad);
    EXPECT_EQ(selectedSunIdx, 1u)
        << "SelectPrimarySun must pick the brightest directional light (index 1), not first in pack order (index 0)";
    EXPECT_NEAR(selectedSunRad.r, 8.0f, 1.0e-4f);
    EXPECT_NEAR(selectedSunRad.g, 7.2f, 1.0e-4f);
    EXPECT_NEAR(selectedSunRad.b, 5.6f, 1.0e-4f);

    // Build floor + vertical blocker wall at x = -1.5, y in [0, 4] that shadows cell (-1.0, 0, 0)
    // from the moon (coming from -X/+Y) while leaving it lit by the sun (coming from +X/+Y).
    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t floorIdx =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(12.0f, 12.0f), true))
            ->gpuMeshIndex;
    const uint32_t wallIdx =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeVerticalWallXMesh(2.0f, 4.0f), true))
            ->gpuMeshIndex;
    Material* mat = m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("TwoDirMat"));
    ASSERT_NE(mat, nullptr);

    GPUScene& scene = *m_Services->GetGPUScene();
    scene.AddInstance(
        MakeSceneInstance(floorIdx, mat->GetGpuSceneMaterialIndex(), Vector3(0.0f, 0.0f, 0.0f), 18.0f));
    scene.AddInstance(MakeSceneInstance(wallIdx, mat->GetGpuSceneMaterialIndex(), Vector3(-1.5f, 2.0f, 0.0f), 5.0f,
                                        kInstanceFlagCastsShadows | kTestFlagDoubleSided));

    auto& traceScene = m_Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(m_Device.get(), sceneAS, &scene, &m_Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "Test.TwoDirLights"));
    BuildTraceScene(traceScene, sceneAS);

    // Part A: Single directional light (index 0) -> must NOT double-count primary sun into lightMean!
    GIWorldRadianceCache::PreTraceInputs preSingle{};
    preSingle.WorldId = 200u;
    preSingle.SunDirectionWS = sunDirWS;
    preSingle.SunRadiance = selectedSunRad;
    preSingle.PrimarySunLightIndex = 0u;
    preSingle.SkyScale = 0.0f;
    preSingle.BounceIntensity = 0.0f;
    preSingle.TotalLightCount = 1u;
    preSingle.InstanceCount = static_cast<uint32_t>(scene.GetInstances().size());
    preSingle.UseProbeTerm = false;
    preSingle.EnableSplitTest = false;

    const std::array<GIWorldRadianceCache::CacheRequestGPU, 1> singleCell = {
        MakePrebakedRequest(Vector3(3.1f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
    };
    InjectRequestsAndIngest(singleCell, preSingle);

    GIWorldLightGrid::LightInput singleGridLight{};
    singleGridLight.StableKey = 8001u;
    singleGridLight.LightIndex = 0u;
    singleGridLight.Type = 0u;
    singleGridLight.DirectionWS = sunDirWS;
    singleGridLight.Color = ColorLinear(1.0f, 0.9f, 0.7f, 1.0f);
    singleGridLight.Intensity = 8.0f;
    singleGridLight.CastsLight = true;

    GIWorldRadianceCache::FrameBindings bSingle{};
    for (uint32_t step = 0u; step < 3u; ++step)
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const std::array<GIWorldLightGrid::LightInput, 1> lgArr = {singleGridLight};
        const GIWorldLightGrid::FrameBindings lg =
            m_LightGrid.DeclareBuildPassWithLights(*m_Frame, lgArr, Vector3(0.0f, 0.0f, 0.0f), 200u);
        bSingle = m_Cache.DeclarePreTracePasses(*m_Frame, preSingle);

        const size_t lightBytes = 16u + sizeof(TestPackedLightGPU);
        auto lightUp = m_Frame->AllocUpload(lightBytes, 256u);
        std::memset(lightUp.Ptr, 0, lightBytes);
        *static_cast<uint32_t*>(lightUp.Ptr) = 1u;
        TestPackedLightGPU pl{};
        pl.Type = 0u;
        pl.CastsShadows = 1u;
        pl.CastsLight = 1u;
        pl.DirIntensity = Vector4(sunDirWS.x, sunDirWS.y, sunDirWS.z, 8.0f);
        pl.ColorAreaWidth = Vector4(1.0f, 0.9f, 0.7f, 1.0f);
        std::memcpy(static_cast<uint8_t*>(lightUp.Ptr) + 16u, &pl, sizeof(pl));

        GIWorldRadianceCache::PostTraceInputs post = MakeScenePostInputs(traceScene, sceneAS);
        post.LightGrid = lg;
        post.LightBuffer = lightUp.Buffer;
        post.LightOffset = lightUp.Offset;
        post.LightBytes = lightBytes;
        m_Cache.DeclarePostTracePasses(*m_Frame, bSingle, post);
        m_Frame->Execute();
        m_Device->WaitForIdle();
    }
    const CacheReadback rbSingle = ReadbackCache(bSingle);
    bool foundSingle = false;
    for (uint32_t s = 0u; s < 1024u; ++s)
    {
        if (rbSingle.Check[s] == kEmptySlot || rbSingle.Check[s] == kTombstoneSlot)
            continue;
        const DecodedCell dc = DecodeCellFromBuffers(s, 1024u, rbSingle.Check, rbSingle.Payload);
        foundSingle = true;
        EXPECT_NEAR(dc.LightMean.r, 0.0f, 1.0e-4f)
            << "Primary sun must be skipped in extra-directional loop to prevent double-counting";
        EXPECT_NEAR(dc.LightMean.b, 0.0f, 1.0e-4f);
        EXPECT_NEAR(dc.SunVis, 1.0f, 0.02f);
    }
    ASSERT_TRUE(foundSingle);

    // Part B: Two directional lights (index 0 = dim blue moon, index 1 = brightest warm sun).
    // Open cell at (3.1, 0, 0.1) sees BOTH lights; shadowed cell at (-1.0, 0, 0.1) sees ONLY the sun.
    GIWorldRadianceCache::PreTraceInputs preTwo{};
    preTwo.WorldId = 201u;
    preTwo.SunDirectionWS = selectedSunDir;
    preTwo.SunRadiance = selectedSunRad;
    preTwo.PrimarySunLightIndex = selectedSunIdx;  // 1u
    preTwo.SkyScale = 0.0f;
    preTwo.BounceIntensity = 0.0f;
    preTwo.TotalLightCount = 2u;
    preTwo.InstanceCount = static_cast<uint32_t>(scene.GetInstances().size());
    preTwo.UseProbeTerm = false;
    preTwo.EnableSplitTest = false;

    const std::array<GIWorldRadianceCache::CacheRequestGPU, 2> twoCells = {
        MakePrebakedRequest(Vector3(3.1f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
        MakePrebakedRequest(Vector3(-1.0f, 0.0f, 0.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
    };
    InjectRequestsAndIngest(twoCells, preTwo);

    std::array<GIWorldLightGrid::LightInput, 2> twoGridLights{};
    twoGridLights[0].StableKey = 8100u;
    twoGridLights[0].LightIndex = 0u;
    twoGridLights[0].Type = 0u;
    twoGridLights[0].DirectionWS = moonDirWS;
    twoGridLights[0].Color = ColorLinear(0.2f, 0.3f, 0.9f, 1.0f);
    twoGridLights[0].Intensity = 2.0f;
    twoGridLights[0].CastsLight = true;

    twoGridLights[1].StableKey = 8101u;
    twoGridLights[1].LightIndex = 1u;
    twoGridLights[1].Type = 0u;
    twoGridLights[1].DirectionWS = sunDirWS;
    twoGridLights[1].Color = ColorLinear(1.0f, 0.9f, 0.7f, 1.0f);
    twoGridLights[1].Intensity = 8.0f;
    twoGridLights[1].CastsLight = true;

    GIWorldRadianceCache::FrameBindings bTwo{};
    for (uint32_t step = 0u; step < 3u; ++step)
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const GIWorldLightGrid::FrameBindings lg =
            m_LightGrid.DeclareBuildPassWithLights(*m_Frame, twoGridLights, Vector3(0.0f, 0.0f, 0.0f), 201u);
        bTwo = m_Cache.DeclarePreTracePasses(*m_Frame, preTwo);

        const size_t lightBytes = 16u + 2u * sizeof(TestPackedLightGPU);
        auto lightUp = m_Frame->AllocUpload(lightBytes, 256u);
        std::memset(lightUp.Ptr, 0, lightBytes);
        *static_cast<uint32_t*>(lightUp.Ptr) = 2u;
        TestPackedLightGPU pls[2]{};
        pls[0].Type = 0u;
        pls[0].CastsShadows = 1u;
        pls[0].CastsLight = 1u;
        pls[0].DirIntensity = Vector4(moonDirWS.x, moonDirWS.y, moonDirWS.z, 2.0f);
        pls[0].ColorAreaWidth = Vector4(0.2f, 0.3f, 0.9f, 1.0f);
        pls[1].Type = 0u;
        pls[1].CastsShadows = 1u;
        pls[1].CastsLight = 1u;
        pls[1].DirIntensity = Vector4(sunDirWS.x, sunDirWS.y, sunDirWS.z, 8.0f);
        pls[1].ColorAreaWidth = Vector4(1.0f, 0.9f, 0.7f, 1.0f);
        std::memcpy(static_cast<uint8_t*>(lightUp.Ptr) + 16u, pls, sizeof(pls));

        GIWorldRadianceCache::PostTraceInputs post = MakeScenePostInputs(traceScene, sceneAS);
        post.LightGrid = lg;
        post.LightBuffer = lightUp.Buffer;
        post.LightOffset = lightUp.Offset;
        post.LightBytes = lightBytes;
        m_Cache.DeclarePostTracePasses(*m_Frame, bTwo, post);
        m_Frame->Execute();
        m_Device->WaitForIdle();
    }

    const float ndotlSun = std::max(-sunDirWS.y, 0.0f);
    const float ndotlMoon = std::max(-moonDirWS.y, 0.0f);
    const ColorLinear sunIrrExpected(8.0f * ndotlSun / Mathematics::Pi,
                                     7.2f * ndotlSun / Mathematics::Pi,
                                     5.6f * ndotlSun / Mathematics::Pi, 1.0f);
    const ColorLinear moonIrrExpected(0.4f * ndotlMoon / Mathematics::Pi,
                                      0.6f * ndotlMoon / Mathematics::Pi,
                                      1.8f * ndotlMoon / Mathematics::Pi, 1.0f);

    const CacheReadback rbTwo = ReadbackCache(bTwo);
    bool foundOpen = false;
    bool foundShadowed = false;
    for (uint32_t s = 0u; s < 1024u; ++s)
    {
        if (rbTwo.Check[s] == kEmptySlot || rbTwo.Check[s] == kTombstoneSlot)
            continue;
        const DecodedCell dc = DecodeCellFromBuffers(s, 1024u, rbTwo.Check, rbTwo.Payload);
        if (dc.NormalWS.y < 0.9f)
            continue;
        const ColorLinear irr = dc.EvaluateIrradianceOverPi(selectedSunDir, selectedSunRad, 0.0f, 100.0f);
        if (dc.SectorOffset.x == 0 && std::fabs(dc.LocalInSector.x - 3.1f) < 0.2f)
        {
            foundOpen = true;
            const float expR = sunIrrExpected.r + moonIrrExpected.r;
            const float expG = sunIrrExpected.g + moonIrrExpected.g;
            const float expB = sunIrrExpected.b + moonIrrExpected.b;
            EXPECT_LE(std::fabs(irr.r - expR) / expR, 0.02f) << "Open cell R mismatch vs direct NEE";
            EXPECT_LE(std::fabs(irr.g - expG) / expG, 0.02f) << "Open cell G mismatch vs direct NEE";
            EXPECT_LE(std::fabs(irr.b - expB) / expB, 0.02f) << "Open cell B mismatch vs direct NEE (secondary moon missing?)";
            EXPECT_GT(dc.LightMean.b, 0.4f) << "Secondary directional moon must populate lightMean";
        }
        else if (dc.SectorOffset.x == -1 && std::fabs(dc.LocalInSector.x - 1023.0f) < 0.2f)
        {
            foundShadowed = true;
            EXPECT_LE(std::fabs(irr.r - sunIrrExpected.r) / sunIrrExpected.r, 0.02f);
            EXPECT_LE(std::fabs(irr.b - sunIrrExpected.b) / sunIrrExpected.b, 0.02f);
            EXPECT_NEAR(dc.LightMean.b, 0.0f, 1.0e-3f)
                << "Occluded secondary directional light must cast hardware shadows";
        }
    }
    EXPECT_TRUE(foundOpen);
    EXPECT_TRUE(foundShadowed);
}

// ============================================================================
// GPU Test: Cache Miss & Full Probe Window Evaluate Direct NEE + FailedInserts
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, CacheMissAndFullProbeWindowEvaluateDirectNEEAndCountFailedInserts)
{
    struct ScopedRestoreCacheEnabled
    {
        bool Previous = GIWorldRadianceCache::IsEnabled();
        ~ScopedRestoreCacheEnabled() { GIWorldRadianceCache::SetEnabled(Previous); }
    } restoreEnabled;
    GIWorldRadianceCache::SetEnabled(true);

    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    ASSERT_TRUE(m_Services->EnsureFeature<ImageBasedLightingFeature>().Initialize(m_Device.get()));

    Material* floorMat =
        m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("MissNeeFloor"));
    ASSERT_NE(floorMat, nullptr);
    const Vector4 floorColor(0.8f, 0.8f, 0.8f, 1.0f);
    floorMat->SetVector(HashStringId("baseColor"), floorColor.v, 4u);
    floorMat->SetFloat(HashStringId("metallic"), 0.0f);
    floorMat->SetFloat(HashStringId("roughness"), 1.0f);

    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t floorIdx =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(8.0f, 8.0f), true))
            ->gpuMeshIndex;
    GPUScene& scene = *m_Services->GetGPUScene();
    scene.AddInstance(
        MakeSceneInstance(floorIdx, floorMat->GetGpuSceneMaterialIndex(), Vector3(0.0f, 0.0f, 0.0f), 12.0f));

    DDGIProbeFeature feature;
    ASSERT_TRUE(feature.Initialize(m_Device.get(), sceneAS, &scene, &meshes, &m_Services->Materials()));

    DDGIVolumeDesc volume{};
    volume.Enabled = true;
    volume.WorldId = 202u;
    volume.GridMinWS = Vector3(-1.0f, 0.5f, -1.0f);
    volume.GridSizeWS = Vector3(2.0f, 2.0f, 2.0f);
    volume.ProbesLongAxis = 2;
    volume.RaysPerProbe = 64;
    volume.ProbePlacement = Components::DDGIProbePlacement::Grid;
    volume.ClassifyStrength = 0.0f;
    volume.SkyIntensity = 0.0f;
    volume.BounceIntensity = 0.0f;
    volume.EnableFineCascade = false;
    volume.ContinuousSolve = true;
    volume.JitterMode = Components::DDGIJitterMode::Gated;
    feature.SetActiveVolume(volume);

    auto& lightGrid = m_Services->EnsureFeature<GIWorldLightGrid>();
    ASSERT_TRUE(lightGrid.Initialize(m_Device.get()));
    GIWorldLightGridTestAccess::SetTier(lightGrid, GIWorldLightGrid::Tier::T3);

    auto& radianceCache = m_Services->EnsureFeature<GIWorldRadianceCache>();
    ASSERT_TRUE(radianceCache.Initialize(m_Device.get()));

    ExtractedLight sun{};
    sun.SortId = 9100u;
    sun.type = Components::LightType::Directional;
    sun.castsLight = 1u;
    sun.castsShadows = 1u;
    sun.directionWS[0] = 0.0f;
    sun.directionWS[1] = -1.0f;
    sun.directionWS[2] = 0.0f;
    sun.color[0] = 1.0f;
    sun.color[1] = 0.9f;
    sun.color[2] = 0.8f;
    sun.intensity = 6.0f;

    ExtractedLight lamp{};
    lamp.SortId = 9101u;
    lamp.type = Components::LightType::Point;
    lamp.castsLight = 1u;
    lamp.castsShadows = 1u;
    lamp.positionWS = WorldPosition(0.0, 2.5, 0.0);
    lamp.range = 12.0f;
    lamp.color[0] = 0.4f;
    lamp.color[1] = 0.8f;
    lamp.color[2] = 1.0f;
    lamp.intensity = 10.0f;
    lamp.decay = 2.0f;
    lamp.falloff = Components::LightFalloff::PhysicalInverseSquare;
    const std::vector<ExtractedLight> lights = {sun, lamp};

    uint32_t writePoolFrame = 0u;
    const auto stepAndReadRays = [&]() -> std::vector<Vector4>
    {
        std::vector<Vector4> outRays;
        m_Services->BeginWorldDrawFrame();
        m_Services->GetPerFrameWritePool().BeginFrame(writePoolFrame++);
        m_Services->Materials().FinalizeFrameBuffers();
        scene.FlushGPUBuffers();
        for (const ExtractedLight& l : lights)
            m_Services->SubmitLight(volume.WorldId, l);
        m_Services->FinalizeWorldLights(volume.WorldId);

        sceneAS->BeginFrame();
        m_Frame->BeginFrame(++m_RgFrameSeq);
        feature.DeclareProbePasses(*m_Frame, *m_Services, 1.0f / 60.0f, sceneAS->BlasBecameReadyThisFrame());

        const BufferHandle rayBuf = DDGIProbeFeatureTestAccess::GetC0RayBuffer(feature);
        const uint64_t rayBytes = DDGIProbeFeatureTestAccess::GetC0RayBufferBytes(feature);
        BufferHandle rayRb{};
        if (rayBuf.IsValid() && rayBytes > 0u)
        {
            rayRb = m_Device->CreateReadbackBuffer(rayBytes, "Test.MissNeeRayRb");
            m_OwnedBuffers.push_back(rayRb);
            const RG::RGBuffer rayRG = m_Frame->ImportExternalBuffer("DDGI.C0.RayBuffer", rayBuf, rayBytes);
            const RG::RGBuffer rbRG = m_Frame->ImportExternalBuffer("Test.MissNeeRayRb", rayRb, rayBytes);
            m_Frame->AddPass(
                "Test.CopyMissNeeRays", PassPhase::kDefault,
                [rayRG, rbRG](RG::RGPassBuilder& p)
                {
                    p.PreventCulling();
                    p.Read(rayRG, RG::RGBufferRead::CopySrc);
                    p.Write(rbRG, RG::RGBufferWrite::CopyDst);
                },
                [rayBuf, rayRb, rayBytes](RG::RGContext& ctx)
                { ctx.Cmd->CopyBuffer(rayBuf, rayRb, rayBytes); });
        }
        m_Frame->Execute();
        feature.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        radianceCache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();

        if (rayRb.IsValid())
        {
            outRays.resize(rayBytes / sizeof(Vector4));
            if (void* mapped = m_Device->MapBuffer(rayRb))
            {
                std::memcpy(outRays.data(), mapped, rayBytes);
                m_Device->UnmapBuffer(rayRb);
            }
        }
        return outRays;
    };

    const auto sumHits = [](const std::vector<Vector4>& rays, uint32_t& outHitCount) -> Vector3
    {
        outHitCount = 0u;
        double r = 0.0;
        double g = 0.0;
        double b = 0.0;
        for (const Vector4& ray : rays)
        {
            if (ray.w > 0.0f)
            {
                ++outHitCount;
                r += static_cast<double>(ray.x);
                g += static_cast<double>(ray.y);
                b += static_cast<double>(ray.z);
            }
        }
        return Vector3(static_cast<float>(r), static_cast<float>(g), static_cast<float>(b));
    };

    // 1. Reference direct-NEE baseline with L2 cache disabled (Tier::T0).
    GIWorldRadianceCacheTestAccess::SetTier(radianceCache, GIWorldRadianceCache::Tier::T0);
    std::vector<Vector4> refRays;
    for (uint32_t i = 0u; i < 4u; ++i)
        refRays = stepAndReadRays();
    uint32_t refHits = 0u;
    const Vector3 refSum = sumHits(refRays, refHits);
    ASSERT_GT(refHits, 0u) << "DDGI.TraceHW must hit the floor quad";
    ASSERT_GT(refSum.x, 1.0f);
    ASSERT_GT(refSum.z, 1.0f);

    // 2. Enable compact cache (1024 slots) with ShadeBudget == 0 so inserted cells stay unshaded
    //    ((p6 & 0x0F00FFFFu) == 0u) across the first two ticks:
    //    - Tick A (cold miss): empty cache inserts cells and evaluates light-grid NEE (no black dip).
    //    - Tick B (pre-inserted unshaded hit): hits existing ready cells with (p6 & 0x0F00FFFFu) == 0u
    //      and exercises the unshaded-cell direct-NEE hit path in ddgi_trace_hw.comp.
    GIWorldRadianceCache::TierConfig compactCfg{};
    compactCfg.Capacity = 1024u;
    compactCfg.MaxRequests = 64u;
    compactCfg.StillUpdateBudget = 0u;
    compactCfg.SunModeUpdateBudget = 0u;
    compactCfg.SplitBudget = 0u;
    compactCfg.BaseCellSize = GIWorldRadianceCache::kBaseCellSizeMeters;
    GIWorldRadianceCacheTestAccess::SetCustomConfig(radianceCache, compactCfg);

    const std::vector<Vector4> coldRays = stepAndReadRays();
    uint32_t coldHits = 0u;
    const Vector3 coldSum = sumHits(coldRays, coldHits);
    ASSERT_EQ(coldHits, refHits);
    EXPECT_LE(std::fabs(coldSum.x - refSum.x) / refSum.x, 0.02f)
        << "Cold cache miss must evaluate light-grid direct NEE without a black dip (R)";
    EXPECT_LE(std::fabs(coldSum.z - refSum.z) / refSum.z, 0.02f)
        << "Cold cache miss must evaluate light-grid direct NEE without a black dip (B)";

    GIWorldRadianceCacheTestAccess::PollTelemetry(radianceCache, 202u);
    EXPECT_GT(radianceCache.GetTelemetry(202u).LiveCells, 0u)
        << "Cold miss tick must populate live unshaded cache cells";
    EXPECT_EQ(radianceCache.GetTelemetry(202u).FullUpdates, 0u)
        << "Zero shade budget must leave inserted cells unshaded for the hit-path check";

    const std::vector<Vector4> unshadedHitRays = stepAndReadRays();
    uint32_t unshadedHitCount = 0u;
    const Vector3 unshadedHitSum = sumHits(unshadedHitRays, unshadedHitCount);
    ASSERT_EQ(unshadedHitCount, refHits);
    EXPECT_LE(std::fabs(unshadedHitSum.x - refSum.x) / refSum.x, 0.02f)
        << "Hit on pre-inserted unshaded cell ((p6 & 0x0F00FFFFu) == 0u) must keep direct NEE (R)";
    EXPECT_LE(std::fabs(unshadedHitSum.y - refSum.y) / refSum.y, 0.02f)
        << "Hit on pre-inserted unshaded cell ((p6 & 0x0F00FFFFu) == 0u) must keep direct NEE (G)";
    EXPECT_LE(std::fabs(unshadedHitSum.z - refSum.z) / refSum.z, 0.02f)
        << "Hit on pre-inserted unshaded cell ((p6 & 0x0F00FFFFu) == 0u) must keep direct NEE (B)";
    GIWorldRadianceCacheTestAccess::PollTelemetry(radianceCache, 202u);
    EXPECT_EQ(radianceCache.GetTelemetry(202u).FailedInserts, 0u)
        << "Pre-inserted unshaded hits must take the cache-hit branch with zero failed inserts";

    // 3. Saturate all 1024 slots of GI.Cache.Check.202 with non-matching non-empty hashes so EVERY
    //    8-slot linear probe window is full and every trace insert fails.
    {
        const uint32_t rwUsage = static_cast<uint32_t>(BufferUsage::Storage) |
                                 static_cast<uint32_t>(BufferUsage::TransferDst) |
                                 static_cast<uint32_t>(BufferUsage::TransferSrc);
        const uint64_t checkBytes = 1024u * 4u;
        const uint64_t payloadBytes = 1024u * 52u;
        BufferDesc checkDesc{};
        checkDesc.size = checkBytes;
        checkDesc.usage = rwUsage;
        checkDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
        checkDesc.debugName = "GI.Cache.Check.202";
        BufferDesc payloadDesc{};
        payloadDesc.size = payloadBytes;
        payloadDesc.usage = rwUsage;
        payloadDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
        payloadDesc.debugName = "GI.Cache.Payload.202";

        m_Frame->BeginFrame(++m_RgFrameSeq);
        const RG::RGBuffer checkRG = m_Frame->ImportPersistentBuffer("GI.Cache.Check.202", checkDesc);
        const RG::RGBuffer payloadRG = m_Frame->ImportPersistentBuffer("GI.Cache.Payload.202", payloadDesc);
        auto fillChk = m_Frame->AllocUpload(checkBytes, 256u);
        auto zeroPay = m_Frame->AllocUpload(payloadBytes, 256u);
        auto* chkWords = static_cast<uint32_t*>(fillChk.Ptr);
        for (uint32_t i = 0u; i < 1024u; ++i)
            chkWords[i] = 0x5A5A0001u + i;
        std::memset(zeroPay.Ptr, 0, payloadBytes);

        m_Frame->AddPass(
            "Test.SaturateProbeWindows", PassPhase::kDefault,
            [checkRG, payloadRG](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Write(checkRG, RG::RGBufferWrite::CopyDst);
                p.Write(payloadRG, RG::RGBufferWrite::CopyDst);
            },
            [checkRG, payloadRG, fillChk, zeroPay](RG::RGContext& ctx)
            {
                ctx.Cmd->CopyBuffer(fillChk.Buffer, ctx.GetBuffer(checkRG), 1024u * 4u, fillChk.Offset, 0u);
                ctx.Cmd->CopyBuffer(zeroPay.Buffer, ctx.GetBuffer(payloadRG), 1024u * 52u, zeroPay.Offset, 0u);
            });
        m_Frame->Execute();
        m_Device->WaitForIdle();
    }

    const std::vector<Vector4> fullWinRays = stepAndReadRays();
    uint32_t fullWinHits = 0u;
    const Vector3 fullWinSum = sumHits(fullWinRays, fullWinHits);
    ASSERT_EQ(fullWinHits, refHits);
    EXPECT_LE(std::fabs(fullWinSum.x - refSum.x) / refSum.x, 0.02f)
        << "Failed insert (full 8-slot probe window) must keep probe radiance within 2% of direct NEE (R)";
    EXPECT_LE(std::fabs(fullWinSum.y - refSum.y) / refSum.y, 0.02f)
        << "Failed insert (full 8-slot probe window) must keep probe radiance within 2% of direct NEE (G)";
    EXPECT_LE(std::fabs(fullWinSum.z - refSum.z) / refSum.z, 0.02f)
        << "Failed insert (full 8-slot probe window) must keep probe radiance within 2% of direct NEE (B)";

    GIWorldRadianceCacheTestAccess::PollTelemetry(radianceCache, 202u);
    EXPECT_GT(radianceCache.GetTelemetry(202u).FailedInserts, 0u)
        << "Saturated 8-slot probe window must increment FailedInserts telemetry";

    volume.Enabled = false;
    feature.SetActiveVolume(volume);
}

// ============================================================================
// GPU Test: > 4,096 Generation Cells Binary Search Without Spurious Eviction
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, GenerationLookupHandlesOver4096CellsWithoutSpuriousEviction)
{
    ConfigureCompactCache(1024u, 256u, 128u, 256u, 32u);

    GIStaticSetTracker tracker;
    // Live cell at (10.1, 0, 10.1) resides in 32 m generation cell (0, 0, 0) with generation 1.
    GIStaticSetTrackerTestAccess::SetGenerationCell(tracker, Vector3Int(0, 0, 0), 1u);

    GIWorldRadianceCache::PreTraceInputs pre{};
    pre.WorldId = 203u;
    pre.StaticSet = &tracker;
    pre.EnableSplitTest = false;
    pre.UseProbeTerm = false;

    const std::array<GIWorldRadianceCache::CacheRequestGPU, 1> cellReq = {
        MakePrebakedRequest(Vector3(10.1f, 0.0f, 10.1f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
    };
    InjectRequestsAndIngest(cellReq, pre);

    GIWorldRadianceCache::PostTraceInputs emptyPost{};
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bInit = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    m_Cache.DeclarePostTracePasses(*m_Frame, bInit, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    const CacheReadback rbInit = ReadbackCache(bInit);
    uint32_t liveSlot = 0xFFFFFFFFu;
    for (uint32_t s = 0u; s < 1024u; ++s)
    {
        if (rbInit.Check[s] != kEmptySlot && rbInit.Check[s] != kTombstoneSlot)
            liveSlot = s;
    }
    ASSERT_NE(liveSlot, 0xFFFFFFFFu) << "Live cell must be inserted with generation 1";

    // Populate 5,001 generation cells so (0, 0, 0) sits at sorted iteration index 4,500 (> 4,096).
    for (int32_t x = -4500; x <= 500; ++x)
        GIStaticSetTrackerTestAccess::SetGenerationCell(tracker, Vector3Int(x, 0, 0), 1u);
    ASSERT_EQ(GIStaticSetTrackerTestAccess::GenerationGridCellCount(tracker), 5001u);

    // Run GI.CacheEvict across 3 frames: binary search must locate (0, 0, 0) at index 4,500 -> 0 evictions.
    for (uint32_t f = 0u; f < 3u; ++f)
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const GIWorldRadianceCache::FrameBindings bFrame = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
        ASSERT_TRUE(bFrame.Valid);
        m_Cache.DeclarePostTracePasses(*m_Frame, bFrame, emptyPost);
        m_Frame->Execute();
        m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();

        const CacheReadback rb = ReadbackCache(bFrame);
        EXPECT_NE(rb.Check[liveSlot], kTombstoneSlot)
            << "Live cell at generation-grid index 4,500 (> 4,096) must not be spuriously evicted (frame "
            << f << ")";
        EXPECT_NE(rb.Check[liveSlot], kEmptySlot);
        GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 203u);
        EXPECT_EQ(m_Cache.GetTelemetry(203u).TombstonesMarked, 0u);
        EXPECT_EQ(m_Cache.GetTelemetry(203u).LiveCells, 1u);
    }

    // Now bump cell (0, 0, 0)'s generation from 1 -> 2 while keeping all 5,001 entries: MUST evict!
    GIStaticSetTrackerTestAccess::SetGenerationCell(tracker, Vector3Int(0, 0, 0), 2u);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bEvict = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    ASSERT_TRUE(bEvict.Valid);
    m_Cache.DeclarePostTracePasses(*m_Frame, bEvict, emptyPost);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    const CacheReadback rbEvict = ReadbackCache(bEvict);
    EXPECT_EQ(rbEvict.Check[liveSlot], kTombstoneSlot)
        << "Bumping cell (0, 0, 0) generation at index 4,500 (> 4,096) must evict the live cell";
    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 203u);
    EXPECT_EQ(m_Cache.GetTelemetry(203u).TombstonesMarked, 1u);
}

// ============================================================================
// GPU Test: GI.CacheShade Early-Out Must Skip GI.CacheShadeCommit
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, ShadeEarlyOutSkipsCommitAndPreservesPersistentPayload)
{
    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);

    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t floorIdx =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(8.0f, 8.0f), true))
            ->gpuMeshIndex;
    Material* floorMat =
        m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("ShadeGuardFloor"));
    ASSERT_NE(floorMat, nullptr);

    GPUScene& scene = *m_Services->GetGPUScene();
    scene.AddInstance(
        MakeSceneInstance(floorIdx, floorMat->GetGpuSceneMaterialIndex(), Vector3(0.0f, 0.0f, 0.0f), 12.0f));

    auto& traceScene = m_Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(m_Device.get(), sceneAS, &scene, &m_Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "Test.ShadeGuard"));
    BuildTraceScene(traceScene, sceneAS);

    constexpr uint32_t kCapacity = 1024u;
    ConfigureCompactCache(kCapacity, 256u, 64u, 128u, 0u);

    GIWorldRadianceCache::PreTraceInputs pre{};
    pre.WorldId = 204u;
    pre.SunDirectionWS = Vector3(0.0f, -1.0f, 0.0f);
    pre.SunRadiance = ColorLinear(8.0f, 6.0f, 4.0f, 1.0f);
    pre.SkyScale = 0.0f;
    pre.BounceIntensity = 0.0f;
    pre.InstanceCount = static_cast<uint32_t>(scene.GetInstances().size());
    pre.UseProbeTerm = false;
    pre.EnableSplitTest = false;

    const std::array<GIWorldRadianceCache::CacheRequestGPU, 1> cellReq = {
        MakePrebakedRequest(Vector3(0.5f, 0.0f, 0.5f), Vector3(0.0f, 1.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
    };
    InjectRequestsAndIngest(cellReq, pre);

    // Frame 1: run a real shade + commit pass so GI.Cache.ShadeStaging in RGTransientPool holds a
    // valid staging record targeting liveSlot (which will be recycled on the next frame).
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings b1 = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    ASSERT_TRUE(b1.Valid);
    const GIWorldRadianceCache::PostTraceInputs post1 = MakeScenePostInputs(traceScene, sceneAS);
    m_Cache.DeclarePostTracePasses(*m_Frame, b1, post1);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    const CacheReadback rb1 = ReadbackCache(b1);
    uint32_t liveSlot = 0xFFFFFFFFu;
    for (uint32_t s = 0u; s < kCapacity; ++s)
    {
        if (rb1.Check[s] != kEmptySlot && rb1.Check[s] != kTombstoneSlot)
            liveSlot = s;
    }
    ASSERT_NE(liveSlot, 0xFFFFFFFFu) << "Live cell must exist after Frame 1 shade";
    const DecodedCell dc1 = DecodeCellFromBuffers(liveSlot, kCapacity, rb1.Check, rb1.Payload);
    ASSERT_GT(dc1.SunVis, 0.9f) << "Frame 1 shade must populate SunVis in GI.Cache.ShadeStaging";
    ASSERT_GE(dc1.BounceN, 1u) << "Frame 1 shade must populate BounceN in GI.Cache.ShadeStaging";

    // Overwrite liveSlot's shaded payload planes (6..10) with distinct sentinels while preserving
    // Gen8/CtrlFlags in plane 6 and LastResetStamp in plane 9 so GI.CacheEvict leaves the cell intact.
    const uint32_t sentinelP6 = (rb1.Payload[6u * kCapacity + liveSlot] & 0xFFFF0000u) | 0x00001342u;
    const uint32_t sentinelP7 = 0x12345678u;
    const uint32_t sentinelP8 = 0x11223344u;
    const uint32_t sentinelP9 = (rb1.Payload[9u * kCapacity + liveSlot] & 0xFFFF0000u) | 0x00005678u;
    const uint32_t sentinelP10 = 0x99AABBCCu;
    ASSERT_NE(sentinelP6, rb1.Payload[6u * kCapacity + liveSlot]);
    ASSERT_NE(sentinelP7, rb1.Payload[7u * kCapacity + liveSlot]);
    {
        std::vector<uint32_t> patchedPayload = rb1.Payload;
        patchedPayload[6u * kCapacity + liveSlot] = sentinelP6;
        patchedPayload[7u * kCapacity + liveSlot] = sentinelP7;
        patchedPayload[8u * kCapacity + liveSlot] = sentinelP8;
        patchedPayload[9u * kCapacity + liveSlot] = sentinelP9;
        patchedPayload[10u * kCapacity + liveSlot] = sentinelP10;

        const uint32_t rwUsage = static_cast<uint32_t>(BufferUsage::Storage) |
                                 static_cast<uint32_t>(BufferUsage::TransferDst) |
                                 static_cast<uint32_t>(BufferUsage::TransferSrc);
        BufferDesc payloadDesc{};
        payloadDesc.size = b1.PayloadBytes;
        payloadDesc.usage = rwUsage;
        payloadDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
        payloadDesc.debugName = "GI.Cache.Payload.204";

        m_Frame->BeginFrame(++m_RgFrameSeq);
        const RG::RGBuffer payloadRG = m_Frame->ImportPersistentBuffer("GI.Cache.Payload.204", payloadDesc);
        auto up = m_Frame->AllocUpload(b1.PayloadBytes, 256u);
        ASSERT_NE(up.Ptr, nullptr);
        std::memcpy(up.Ptr, patchedPayload.data(), b1.PayloadBytes);
        m_Frame->AddPass(
            "Test.WriteSentinelPayload", PassPhase::kDefault,
            [payloadRG](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Write(payloadRG, RG::RGBufferWrite::CopyDst);
            },
            [payloadRG, up, bytes = b1.PayloadBytes](RG::RGContext& ctx)
            { ctx.Cmd->CopyBuffer(up.Buffer, ctx.GetBuffer(payloadRG), bytes, up.Offset, 0u); });
        m_Frame->Execute();
        m_Device->WaitForIdle();
    }

    // Frame 2: invalidate MapAtlasSampler on the post-trace bindings so ExecuteShadePass takes its
    // early-out before writing GI.Cache.ShadeStaging. ExecuteShadeCommitPass must skip cleanly
    // instead of committing Frame 1's recycled staging record over the persistent sentinel payload.
    m_Frame->BeginFrame(++m_RgFrameSeq);
    GIWorldRadianceCache::FrameBindings bFault = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    ASSERT_TRUE(bFault.Valid);
    bFault.MapAtlasSampler = {};
    const GIWorldRadianceCache::PostTraceInputs postFault = MakeScenePostInputs(traceScene, sceneAS);
    m_Cache.DeclarePostTracePasses(*m_Frame, bFault, postFault);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    const CacheReadback rbFault = ReadbackCache(bFault);
    ASSERT_EQ(rbFault.Check[liveSlot], rb1.Check[liveSlot]);
    EXPECT_EQ(rbFault.Payload[6u * kCapacity + liveSlot], sentinelP6)
        << "GI.CacheShadeCommit must skip when GI.CacheShade early-outs (plane 6)";
    EXPECT_EQ(rbFault.Payload[7u * kCapacity + liveSlot], sentinelP7)
        << "GI.CacheShadeCommit must skip when GI.CacheShade early-outs (plane 7)";
    EXPECT_EQ(rbFault.Payload[8u * kCapacity + liveSlot], sentinelP8)
        << "GI.CacheShadeCommit must skip when GI.CacheShade early-outs (plane 8)";
    EXPECT_EQ(rbFault.Payload[9u * kCapacity + liveSlot], sentinelP9)
        << "GI.CacheShadeCommit must skip when GI.CacheShade early-outs (plane 9)";
    EXPECT_EQ(rbFault.Payload[10u * kCapacity + liveSlot], sentinelP10)
        << "GI.CacheShadeCommit must skip when GI.CacheShade early-outs (plane 10)";

    // Frame 3: normal valid frame must recover and commit fresh shaded state into liveSlot.
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bRecover = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    ASSERT_TRUE(bRecover.Valid);
    const GIWorldRadianceCache::PostTraceInputs postRecover = MakeScenePostInputs(traceScene, sceneAS);
    m_Cache.DeclarePostTracePasses(*m_Frame, bRecover, postRecover);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    const CacheReadback rbRecover = ReadbackCache(bRecover);
    ASSERT_EQ(rbRecover.Check[liveSlot], rb1.Check[liveSlot]);
    EXPECT_NE(rbRecover.Payload[6u * kCapacity + liveSlot], sentinelP6)
        << "Valid frame after an early-out must resume GI.CacheShade + GI.CacheShadeCommit";
    EXPECT_NE(rbRecover.Payload[7u * kCapacity + liveSlot], sentinelP7);
    const DecodedCell dcRecover = DecodeCellFromBuffers(liveSlot, kCapacity, rbRecover.Check, rbRecover.Payload);
    EXPECT_NEAR(dcRecover.SunVis, 1.0f, 0.02f);
}

// ============================================================================
// GPU Test: Physical-Lux Closed-Room Sun-Patch Multi-Bounce Parity
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, PhysicalLuxClosedRoomSunPatchPreservesWarmMultiBounce)
{
    ConfigureCompactCache(2048u, 1024u, 512u, 1024u, 64u);

    // 2 x 2 x 2 m room (x, y, z in [-1, 1]) with a skylight over x in [0.25, 1.0], z in [-0.5, 0.5]
    // so warm physical-lux sun (400, 300, 150) illuminates a sunlit floor patch while the ceiling
    // over x in [-1, 0.25] and side walls are shadowed and receive multi-bounce from the patch.
    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t quadXZFull =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(1.0f, 1.0f), true))
            ->gpuMeshIndex;
    const uint32_t quadCeilLeft =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(0.625f, 1.0f), true))
            ->gpuMeshIndex;
    const uint32_t quadCeilStrip =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(0.375f, 0.25f), true))
            ->gpuMeshIndex;
    const uint32_t quadYZ =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeVerticalWallXMesh(1.0f, 1.0f), true))
            ->gpuMeshIndex;
    Mesh wallZMesh = MakeHorizontalQuadMesh(1.0f, 1.0f);
    for (Vertex& v : wallZMesh.Vertices)
    {
        const float zOld = v.Position[2];
        v.Position[2] = 0.0f;
        v.Position[1] = zOld;
        v.Normal[1] = 0.0f;
        v.Normal[2] = 1.0f;
    }
    const uint32_t quadXY =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, wallZMesh, true))->gpuMeshIndex;

    Material* mat =
        m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("SunPatchRoomMat"));
    const uint32_t matSlot = mat->GetGpuSceneMaterialIndex();
    GPUScene& scene = *m_Services->GetGPUScene();
    const uint32_t wallFlags = kInstanceFlagCastsShadows | kTestFlagDoubleSided;
    scene.AddInstance(MakeSceneInstance(quadXZFull, matSlot, Vector3(0.0f, -1.0f, 0.0f), 2.0f, wallFlags));
    scene.AddInstance(MakeSceneInstance(quadCeilLeft, matSlot, Vector3(-0.375f, +1.0f, 0.0f), 2.0f, wallFlags));
    scene.AddInstance(MakeSceneInstance(quadCeilStrip, matSlot, Vector3(0.625f, +1.0f, -0.75f), 2.0f, wallFlags));
    scene.AddInstance(MakeSceneInstance(quadCeilStrip, matSlot, Vector3(0.625f, +1.0f, +0.75f), 2.0f, wallFlags));
    scene.AddInstance(MakeSceneInstance(quadYZ, matSlot, Vector3(-1.0f, 0.0f, 0.0f), 2.0f, wallFlags));
    scene.AddInstance(MakeSceneInstance(quadYZ, matSlot, Vector3(+1.0f, 0.0f, 0.0f), 2.0f, wallFlags));
    scene.AddInstance(MakeSceneInstance(quadXY, matSlot, Vector3(0.0f, 0.0f, -1.0f), 2.0f, wallFlags));
    scene.AddInstance(MakeSceneInstance(quadXY, matSlot, Vector3(0.0f, 0.0f, +1.0f), 2.0f, wallFlags));

    auto& traceScene = m_Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(m_Device.get(), sceneAS, &scene, &m_Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "Test.SunPatchRoom"));
    BuildTraceScene(traceScene, sceneAS);

    // Cool blue sky cube visible through the skylight: (0.3, 0.6, 1.0) * SkyScale(10.0) = (3, 6, 10).
    TextureDesc skyDesc{};
    skyDesc.width = 4u;
    skyDesc.height = 4u;
    skyDesc.depth = 1u;
    skyDesc.mipLevels = 1u;
    skyDesc.arrayLayers = 6u;
    skyDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
    skyDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource) | static_cast<uint32_t>(TextureUsage::TransferDst);
    skyDesc.flags = TextureCreateFlags::CubeCompatible;
    skyDesc.debugName = "Test.CoolBlueSkyCube";
    const TextureHandle skyTex = m_Device->CreateTexture(skyDesc);
    const SamplerHandle skySampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearClamp("Test.CoolSkySampler"));
    m_OwnedTextures.push_back(skyTex);
    m_OwnedSamplers.push_back(skySampler);

    // Uniform synthetic probe atlas (2x1x1) with moderate warm interior P = (4.0, 3.2, 2.0).
    TextureDesc probeDesc{};
    probeDesc.width = 16u;
    probeDesc.height = 8u;
    probeDesc.depth = 1u;
    probeDesc.mipLevels = 1u;
    probeDesc.arrayLayers = 1u;
    probeDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
    probeDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource) | static_cast<uint32_t>(TextureUsage::TransferDst);
    probeDesc.debugName = "Test.SunPatchProbeIrr";
    const TextureHandle irrTex = m_Device->CreateTexture(probeDesc);
    probeDesc.debugName = "Test.SunPatchProbeDep";
    const TextureHandle depTex = m_Device->CreateTexture(probeDesc);
    const SamplerHandle probeSampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearClamp("Test.SunPatchProbeSamp"));
    m_OwnedTextures.push_back(irrTex);
    m_OwnedTextures.push_back(depTex);
    m_OwnedSamplers.push_back(probeSampler);

    // Seed all interior room surfaces (diffuse = 0.7) on the 0.25 m grid.
    const ColorLinear roomDiff(0.7f, 0.7f, 0.7f, 1.0f);
    const ColorLinear noEmit(0.0f, 0.0f, 0.0f, 1.0f);
    std::vector<GIWorldRadianceCache::CacheRequestGPU> reqs;
    reqs.reserve(384u);
    for (int32_t u = 0; u < 8; ++u)
    {
        for (int32_t v = 0; v < 8; ++v)
        {
            const float a = -0.875f + static_cast<float>(u) * 0.25f;
            const float b = -0.875f + static_cast<float>(v) * 0.25f;
            reqs.push_back(MakePrebakedRequest(Vector3(a, -1.0f, b), Vector3(0.0f, +1.0f, 0.0f), roomDiff, noEmit));
            const bool inSkylight = (a > 0.25f && b > -0.5f && b < 0.5f);
            if (!inSkylight)
                reqs.push_back(MakePrebakedRequest(Vector3(a, +1.0f, b), Vector3(0.0f, -1.0f, 0.0f), roomDiff, noEmit));
            reqs.push_back(MakePrebakedRequest(Vector3(-1.0f, a, b), Vector3(+1.0f, 0.0f, 0.0f), roomDiff, noEmit));
            reqs.push_back(MakePrebakedRequest(Vector3(+1.0f, a, b), Vector3(-1.0f, 0.0f, 0.0f), roomDiff, noEmit));
            reqs.push_back(MakePrebakedRequest(Vector3(a, b, -1.0f), Vector3(0.0f, 0.0f, +1.0f), roomDiff, noEmit));
            reqs.push_back(MakePrebakedRequest(Vector3(a, b, +1.0f), Vector3(0.0f, 0.0f, -1.0f), roomDiff, noEmit));
        }
    }

    GIWorldRadianceCache::PreTraceInputs pre{};
    pre.WorldId = 211u;
    pre.SunDirectionWS = Vector3(0.0f, -1.0f, 0.0f);
    pre.SunRadiance = ColorLinear(400.0f, 300.0f, 150.0f, 1.0f);
    pre.SkyScale = 10.0f;
    pre.RadianceClamp = 8.0f;
    pre.BounceIntensity = 1.0f;
    pre.InstanceCount = static_cast<uint32_t>(scene.GetInstances().size());
    pre.UseProbeTerm = true;
    pre.EnableSplitTest = false;
    InjectRequestsAndIngest(reqs, pre);

    // Upload cool sky + uniform probe atlases once, then run 96 shading iterations to steady state.
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const RG::RGTexture skyRG = m_Frame->ImportExternalTexture(
            "Test.CoolBlueSkyCube", skyTex, ResourceState::Undefined, TextureFormat::R16G16B16A16_FLOAT, 1u, 6u);
        const RG::RGTexture irrRG = m_Frame->ImportExternalTexture(
            "Test.SunPatchProbeIrr", irrTex, ResourceState::Undefined, TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);
        const RG::RGTexture depRG = m_Frame->ImportExternalTexture(
            "Test.SunPatchProbeDep", depTex, ResourceState::Undefined, TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);

        auto skyUp = m_Frame->AllocUpload(4u * 4u * 8u, 256u);
        auto* sh = static_cast<uint16_t*>(skyUp.Ptr);
        for (uint32_t p = 0u; p < 16u; ++p)
        {
            sh[p * 4u + 0u] = FloatToHalfCpu(0.3f);
            sh[p * 4u + 1u] = FloatToHalfCpu(0.6f);
            sh[p * 4u + 2u] = FloatToHalfCpu(1.0f);
            sh[p * 4u + 3u] = FloatToHalfCpu(1.0f);
        }

        constexpr uint32_t kRowPitch = 256u;
        auto irrUp = m_Frame->AllocUpload(kRowPitch * 8u, 256u);
        auto depUp = m_Frame->AllocUpload(kRowPitch * 8u, 256u);
        std::memset(irrUp.Ptr, 0, kRowPitch * 8u);
        std::memset(depUp.Ptr, 0, kRowPitch * 8u);
        for (uint32_t y = 0u; y < 8u; ++y)
        {
            auto* ir = reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(irrUp.Ptr) + y * kRowPitch);
            auto* dr = reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(depUp.Ptr) + y * kRowPitch);
            for (uint32_t x = 0u; x < 16u; ++x)
            {
                ir[x * 4u + 0u] = FloatToHalfCpu(4.0f);
                ir[x * 4u + 1u] = FloatToHalfCpu(3.2f);
                ir[x * 4u + 2u] = FloatToHalfCpu(2.0f);
                ir[x * 4u + 3u] = FloatToHalfCpu(1.0f);
                dr[x * 4u + 0u] = FloatToHalfCpu(4.0f);
                dr[x * 4u + 1u] = FloatToHalfCpu(16.0f);
                dr[x * 4u + 2u] = FloatToHalfCpu(0.0f);
                dr[x * 4u + 3u] = FloatToHalfCpu(1.0f);
            }
        }
        m_Frame->AddPass(
            "Test.UploadSunPatchInputs", PassPhase::kEarlySetup,
            [skyRG, irrRG, depRG](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Write(skyRG, RG::RGTextureWrite::CopyDst);
                p.Write(irrRG, RG::RGTextureWrite::CopyDst);
                p.Write(depRG, RG::RGTextureWrite::CopyDst);
            },
            [skyTex, irrTex, depTex, skyUp, irrUp, depUp](RG::RGContext& ctx)
            {
                for (uint32_t face = 0u; face < 6u; ++face)
                    ctx.Cmd->CopyBufferToTextureSubresource(skyUp.Buffer, skyTex, 0u, face, 4u, 4u, skyUp.Offset, 32u);
                ctx.Cmd->CopyBufferToTextureSubresource(irrUp.Buffer, irrTex, 0u, 0u, 16u, 8u, irrUp.Offset, 256u);
                ctx.Cmd->CopyBufferToTextureSubresource(depUp.Buffer, depTex, 0u, 0u, 16u, 8u, depUp.Offset, 256u);
            });
        m_Frame->Execute();
        m_Device->WaitForIdle();
    }

    GIWorldRadianceCache::FrameBindings bFinal{};
    for (uint32_t step = 0u; step < 96u; ++step)
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        bFinal = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
        GIWorldRadianceCache::PostTraceInputs post = MakeScenePostInputs(traceScene, sceneAS);

        auto ddgiUp = m_Frame->AllocUpload<TestDdgiParamsGPU>();
        TestDdgiParamsGPU dp{};
        dp.GridMinWS = Vector4(-1.0f, -1.0f, -1.0f, 6.0f);
        dp.GridSizeWS = Vector4(2.0f, 2.0f, 2.0f, 1.0f);
        dp.ProbeCount[0] = 2;
        dp.ProbeCount[1] = 1;
        dp.ProbeCount[2] = 1;
        dp.ProbeCount[3] = 2;
        dp.Params0 = Vector4(2.0f, 1.0f, 0.97f, 1.0f);
        dp.Params1 = Vector4(8.0f, 0.8f, 10.0f, 1.0f);
        *ddgiUp.Ptr = dp;

        auto probeStateUp = m_Frame->AllocUpload(sizeof(Vector4) * 2u, 256u);
        auto* ps = static_cast<Vector4*>(probeStateUp.Ptr);
        ps[0] = Vector4(0.0f, 0.0f, 0.0f, 1.0f);
        ps[1] = Vector4(0.0f, 0.0f, 0.0f, 1.0f);

        post.DdgiParamsBuffer = ddgiUp.Buffer;
        post.DdgiParamsOffset = ddgiUp.Offset;
        post.DdgiParamsBytes = sizeof(TestDdgiParamsGPU);
        post.ProbeStateBuffer = probeStateUp.Buffer;
        post.ProbeStateOffset = probeStateUp.Offset;
        post.ProbeStateBytes = sizeof(Vector4) * 2u;
        post.PrevIrradianceAtlas = irrTex;
        post.PrevDepthAtlas = depTex;
        post.AtlasSampler = probeSampler;
        const ResourceState uploadedTexState =
            (step == 0u) ? ResourceState::CopyDest : ResourceState::ShaderResource;
        post.PrevIrradianceRG = m_Frame->ImportExternalTexture("Test.SunPatchProbeIrr", irrTex,
                                                               uploadedTexState,
                                                               TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);
        post.PrevDepthRG = m_Frame->ImportExternalTexture("Test.SunPatchProbeDep", depTex,
                                                          uploadedTexState,
                                                          TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);
        post.SkyIrradiance = skyTex;
        post.SkySampler = skySampler;
        post.SkyIrradianceRG = m_Frame->ImportExternalTexture("Test.CoolBlueSkyCube", skyTex,
                                                              uploadedTexState,
                                                              TextureFormat::R16G16B16A16_FLOAT, 1u, 6u);
        m_Cache.DeclarePostTracePasses(*m_Frame, bFinal, post);
        m_Frame->Execute();
        m_Device->WaitForIdle();
    }

    const CacheReadback rb = ReadbackCache(bFinal);
    double sumShadowedR = 0.0;
    double sumShadowedG = 0.0;
    double sumShadowedB = 0.0;
    double sumIncomingUnshapedLuma = 0.0;
    uint32_t shadowedCount = 0u;
    uint32_t sunlitCount = 0u;
    for (uint32_t s = 0u; s < 2048u; ++s)
    {
        if (rb.Check[s] == kEmptySlot || rb.Check[s] == kTombstoneSlot)
            continue;
        const DecodedCell dc = DecodeCellFromBuffers(s, 2048u, rb.Check, rb.Payload);
        if (dc.SunVis > 0.5f)
        {
            ++sunlitCount;
            continue;
        }
        // Inspect shadowed ceiling & side walls that bounce light from the sunlit patch.
        if (dc.NormalWS.y < -0.5f || std::fabs(dc.NormalWS.x) > 0.5f || std::fabs(dc.NormalWS.z) > 0.5f)
        {
            const float inR = std::max(0.0f, dc.BounceResidual.x + dc.ProbeTermP.r);
            const float inG = std::max(0.0f, dc.BounceResidual.y + dc.ProbeTermP.g);
            const float inB = std::max(0.0f, dc.BounceResidual.z + dc.ProbeTermP.b);
            sumIncomingUnshapedLuma += 0.2126 * inR + 0.7152 * inG + 0.0722 * inB;
            // Apply read-time GE_DDGIShapeBounce(diffuse, 1.0, incoming, 8.0) on the stored bounce irradiance:
            const float br = dc.Diffuse.r * inR;
            const float bg = dc.Diffuse.g * inG;
            const float bb = dc.Diffuse.b * inB;
            const float luma = 0.2126f * br + 0.7152f * bg + 0.0722f * bb;
            const float clampScale = 8.0f / std::max(std::max(8.0f, luma), 1.0e-6f);
            sumShadowedR += static_cast<double>(br * clampScale);
            sumShadowedG += static_cast<double>(bg * clampScale);
            sumShadowedB += static_cast<double>(bb * clampScale);
            ++shadowedCount;
        }
    }
    ASSERT_GT(sunlitCount, 4u) << "Sunlit floor patch must have active sunlit cells";
    ASSERT_GT(shadowedCount, 100u);

    const double meanR = sumShadowedR / static_cast<double>(shadowedCount);
    const double meanG = sumShadowedG / static_cast<double>(shadowedCount);
    const double meanB = sumShadowedB / static_cast<double>(shadowedCount);
    const double meanLuma = 0.2126 * meanR + 0.7152 * meanG + 0.0722 * meanB;
    const double meanIncomingLuma = sumIncomingUnshapedLuma / static_cast<double>(shadowedCount);
    const double warmRatioRB = meanR / std::max(meanB, 1.0e-4);

    RecordProperty("meanIncomingLuma", std::to_string(meanIncomingLuma));
    RecordProperty("meanShadowedLuma", std::to_string(meanLuma));
    RecordProperty("meanShadowedR", std::to_string(meanR));
    RecordProperty("meanShadowedB", std::to_string(meanB));
    RecordProperty("warmRatioRB", std::to_string(warmRatioRB));

    // Unshaped arriving E/pi on shadowed interior walls/ceiling must preserve the physical-lux
    // sunlit floor bounce (meanIncomingLuma > 4.5, meanShadowedLuma > 3.0) and warm hue (R/B > 1.75)
    // instead of Jensen's-inequality per-ray clamping collapsing luma ~4x to ~1.0-1.4 and cool blue-slate!
    EXPECT_GT(meanIncomingLuma, 4.5)
        << "Per-ray clamping crushed arriving bounce E/pi luma=" << meanIncomingLuma
        << " (meanRGB=(" << meanR << ", " << meanG << ", " << meanB << "), R/B=" << warmRatioRB << ")";
    EXPECT_GT(meanLuma, 3.0)
        << "Closed-room shadowed multi-bounce darkened: meanLuma=" << meanLuma
        << " (expected > 3.0 under 400-lux sun patch with RadianceClamp=8.0)";
    EXPECT_GT(warmRatioRB, 1.75)
        << "Closed-room shadowed multi-bounce shifted cool blue-slate: R/B=" << warmRatioRB
        << " (meanR=" << meanR << ", meanB=" << meanB << ")";
}

// ============================================================================
// GPU Test: SubProbeMover Still Prop Occlusion, 0 Cache Inserts & Shade Bounce
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, SubProbeMoverOccludesProbeRaysWithZeroCacheInsertsAndShadeBounceHits)
{
    struct ScopedRestoreCacheEnabled
    {
        bool Previous = GIWorldRadianceCache::IsEnabled();
        ~ScopedRestoreCacheEnabled() { GIWorldRadianceCache::SetEnabled(Previous); }
    } restoreEnabled;
    GIWorldRadianceCache::SetEnabled(true);

    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    ASSERT_TRUE(m_Services->EnsureFeature<ImageBasedLightingFeature>().Initialize(m_Device.get()));

    Material* brightMat =
        m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("SubProbeBrightFloor"));
    ASSERT_NE(brightMat, nullptr);
    const Vector4 brightColor(0.9f, 0.9f, 0.9f, 1.0f);
    brightMat->SetVector(HashStringId("baseColor"), brightColor.v, 4u);
    brightMat->SetFloat(HashStringId("metallic"), 0.0f);
    brightMat->SetFloat(HashStringId("roughness"), 1.0f);

    Material* darkPropMat =
        m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("SubProbeDarkProp"));
    ASSERT_NE(darkPropMat, nullptr);
    const Vector4 darkColor(0.05f, 0.05f, 0.05f, 1.0f);
    darkPropMat->SetVector(HashStringId("baseColor"), darkColor.v, 4u);
    darkPropMat->SetFloat(HashStringId("metallic"), 0.0f);
    darkPropMat->SetFloat(HashStringId("roughness"), 1.0f);

    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t floorIdx =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(8.0f, 8.0f), true))
            ->gpuMeshIndex;
    const uint32_t smallPlateIdx =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(0.4f, 0.4f), true))
            ->gpuMeshIndex;

    GPUScene& scene = *m_Services->GetGPUScene();
    // Large static floor at y = 0 (boundingRadius = 12.0 > 0.5 * spacing -> Static).
    scene.AddInstance(
        MakeSceneInstance(floorIdx, brightMat->GetGpuSceneMaterialIndex(), Vector3(0.0f, 0.0f, 0.0f), 12.0f));
    // Small STILL prop at y = 0.7 directly underneath probe (0, 1.0, 0) with boundingRadius = 0.3 < 0.5 * 2.0 (SubProbeMover).
    const uint32_t propSlot = scene.AddInstance(MakeSceneInstance(
        smallPlateIdx, darkPropMat->GetGpuSceneMaterialIndex(), Vector3(0.0f, 0.7f, 0.0f), 0.3f,
        kInstanceFlagCastsShadows | kTestFlagDoubleSided));

    DDGIProbeFeature feature;
    ASSERT_TRUE(feature.Initialize(m_Device.get(), sceneAS, &scene, &meshes, &m_Services->Materials()));

    DDGIVolumeDesc volume{};
    volume.Enabled = true;
    volume.WorldId = 212u;
    volume.GridMinWS = Vector3(0.0f, 1.0f, 0.0f);
    volume.GridSizeWS = Vector3(2.0f, 2.0f, 2.0f);
    volume.ProbesLongAxis = 2;
    volume.RaysPerProbe = 64;
    volume.ProbePlacement = Components::DDGIProbePlacement::Grid;
    volume.ClassifyStrength = 0.0f;
    volume.SkyIntensity = 0.0f;
    volume.BounceIntensity = 0.0f;
    volume.EnableFineCascade = false;
    volume.ContinuousSolve = true;
    volume.JitterMode = Components::DDGIJitterMode::Gated;
    feature.SetActiveVolume(volume);

    auto& lightGrid = m_Services->EnsureFeature<GIWorldLightGrid>();
    ASSERT_TRUE(lightGrid.Initialize(m_Device.get()));
    GIWorldLightGridTestAccess::SetTier(lightGrid, GIWorldLightGrid::Tier::T3);

    auto& radianceCache = m_Services->EnsureFeature<GIWorldRadianceCache>();
    ASSERT_TRUE(radianceCache.Initialize(m_Device.get()));
    GIWorldRadianceCacheTestAccess::SetCustomConfig(
        radianceCache, GIWorldRadianceCache::TierConfig{2048u, 512u, 256u, 512u, 64u, 0.25f});

    ExtractedLight sun{};
    sun.SortId = 9212u;
    sun.type = Components::LightType::Directional;
    sun.castsLight = 1u;
    sun.castsShadows = 1u;
    sun.directionWS[0] = 0.0f;
    sun.directionWS[1] = -1.0f;
    sun.directionWS[2] = 0.0f;
    sun.color[0] = 1.0f;
    sun.color[1] = 1.0f;
    sun.color[2] = 1.0f;
    sun.intensity = 10.0f;

    std::vector<Vector4> lastRays;
    uint32_t writePoolFrame = 0u;
    for (uint32_t step = 0u; step < 5u; ++step)
    {
        m_Services->BeginWorldDrawFrame();
        m_Services->GetPerFrameWritePool().BeginFrame(writePoolFrame++);
        m_Services->Materials().FinalizeFrameBuffers();
        scene.FlushGPUBuffers();
        m_Services->SubmitLight(volume.WorldId, sun);
        m_Services->FinalizeWorldLights(volume.WorldId);

        sceneAS->BeginFrame();
        m_Frame->BeginFrame(++m_RgFrameSeq);
        feature.DeclareProbePasses(*m_Frame, *m_Services, 1.0f / 60.0f, sceneAS->BlasBecameReadyThisFrame());

        const BufferHandle rayBuf = DDGIProbeFeatureTestAccess::GetC0RayBuffer(feature);
        const uint64_t rayBytes = DDGIProbeFeatureTestAccess::GetC0RayBufferBytes(feature);
        BufferHandle rayRb{};
        if (rayBuf.IsValid() && rayBytes > 0u)
        {
            rayRb = m_Device->CreateReadbackBuffer(rayBytes, "Test.SubProbeRayRb");
            m_OwnedBuffers.push_back(rayRb);
            const RG::RGBuffer rayRG = m_Frame->ImportExternalBuffer("DDGI.C0.RayBuffer", rayBuf, rayBytes);
            const RG::RGBuffer rbRG = m_Frame->ImportExternalBuffer("Test.SubProbeRayRb", rayRb, rayBytes);
            m_Frame->AddPass(
                "Test.CopySubProbeRays", PassPhase::kDefault,
                [rayRG, rbRG](RG::RGPassBuilder& p)
                {
                    p.PreventCulling();
                    p.Read(rayRG, RG::RGBufferRead::CopySrc);
                    p.Write(rbRG, RG::RGBufferWrite::CopyDst);
                },
                [rayBuf, rayRb, rayBytes](RG::RGContext& ctx)
                { ctx.Cmd->CopyBuffer(rayBuf, rayRb, rayBytes); });
        }
        m_Frame->Execute();
        radianceCache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();

        if (rayRb.IsValid())
        {
            lastRays.resize(rayBytes / sizeof(Vector4));
            if (void* mapped = m_Device->MapBuffer(rayRb))
            {
                std::memcpy(lastRays.data(), mapped, rayBytes);
                m_Device->UnmapBuffer(rayRb);
            }
        }
    }

    auto* traceScene = m_Services->GetFeature<GITraceSceneService>();
    ASSERT_NE(traceScene, nullptr);
    ASSERT_TRUE(traceScene->StaticSet().IsMoverSlot(propSlot))
        << "Small still prop (r=0.3 < 0.5*2.0) must classify as SubProbeMover";

    // Probe 0 sits at (0, 1.0, 0). Its downward rays hit the small prop at y=0.7 (hitT in [0.29, 0.52])
    // instead of passing through to the floor at y=0.0 (hitT >= 1.0).
    uint32_t propHits = 0u;
    for (uint32_t r = 0u; r < 64u && r < lastRays.size(); ++r)
    {
        const float hitT = lastRays[r].w;
        if (hitT > 0.25f && hitT < 0.60f)
        {
            ++propHits;
            EXPECT_LT(lastRays[r].x, 0.5f) << "Dark SubProbeMover hit must shade dark, not bright floor";
        }
    }
    RecordProperty("subProbeRayHits", std::to_string(propHits));
    EXPECT_GT(propHits, 0u) << "SubProbeMover small still prop must occlude DDGI probe rays identically to main";

    // Verify ZERO cache cells were inserted at the SubProbeMover height (y ~ 0.7).
    const std::string checkName = "GI.Cache.Check." + std::to_string(volume.WorldId);
    const std::string payloadName = "GI.Cache.Payload." + std::to_string(volume.WorldId);
    const uint32_t rwUsage = static_cast<uint32_t>(BufferUsage::Storage) |
                             static_cast<uint32_t>(BufferUsage::TransferDst) |
                             static_cast<uint32_t>(BufferUsage::TransferSrc);
    BufferDesc cDesc{};
    cDesc.size = 2048u * 4u;
    cDesc.usage = rwUsage;
    cDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
    cDesc.debugName = checkName.c_str();
    BufferDesc pDesc{};
    pDesc.size = 2048u * 52u;
    pDesc.usage = rwUsage;
    pDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
    pDesc.debugName = payloadName.c_str();
    BufferHandle cRb = m_Device->CreateReadbackBuffer(cDesc.size, "Test.SubProbeChkRb");
    BufferHandle pRb = m_Device->CreateReadbackBuffer(pDesc.size, "Test.SubProbePayRb");
    m_OwnedBuffers.push_back(cRb);
    m_OwnedBuffers.push_back(pRb);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const RG::RGBuffer cRG = m_Frame->ImportPersistentBuffer(checkName.c_str(), cDesc);
    const RG::RGBuffer pRG = m_Frame->ImportPersistentBuffer(payloadName.c_str(), pDesc);
    const RG::RGBuffer cDst = m_Frame->ImportExternalBuffer("Test.SubProbeChkRb", cRb, cDesc.size);
    const RG::RGBuffer pDst = m_Frame->ImportExternalBuffer("Test.SubProbePayRb", pRb, pDesc.size);
    m_Frame->AddPass(
        "Test.ReadbackSubProbeCache", PassPhase::kDefault,
        [cRG, pRG, cDst, pDst](RG::RGPassBuilder& p)
        {
            p.PreventCulling();
            p.Read(cRG, RG::RGBufferRead::CopySrc);
            p.Write(cDst, RG::RGBufferWrite::CopyDst);
            p.Read(pRG, RG::RGBufferRead::CopySrc);
            p.Write(pDst, RG::RGBufferWrite::CopyDst);
        },
        [cRG, pRG, cRb, pRb, cBytes = cDesc.size, pBytes = pDesc.size](RG::RGContext& ctx)
        {
            ctx.Cmd->CopyBuffer(ctx.GetBuffer(cRG), cRb, cBytes);
            ctx.Cmd->CopyBuffer(ctx.GetBuffer(pRG), pRb, pBytes);
        });
    m_Frame->Execute();
    m_Device->WaitForIdle();

    std::vector<uint32_t> chk(2048u, 0u);
    std::vector<uint32_t> pay(2048u * 13u, 0u);
    if (void* m = m_Device->MapBuffer(cRb))
    {
        std::memcpy(chk.data(), m, cDesc.size);
        m_Device->UnmapBuffer(cRb);
    }
    if (void* m = m_Device->MapBuffer(pRb))
    {
        std::memcpy(pay.data(), m, pDesc.size);
        m_Device->UnmapBuffer(pRb);
    }
    uint32_t staticCells = 0u;
    uint32_t propCells = 0u;
    for (uint32_t s = 0u; s < 2048u; ++s)
    {
        if (chk[s] == kEmptySlot || chk[s] == kTombstoneSlot)
            continue;
        const DecodedCell dc = DecodeCellFromBuffers(s, 2048u, chk, pay);
        if (dc.LocalInSector.y > 0.45f && dc.LocalInSector.y < 0.95f)
            ++propCells;
        else
            ++staticCells;
    }
    RecordProperty("subProbeStaticCells", std::to_string(staticCells));
    RecordProperty("subProbeInsertedPropCells", std::to_string(propCells));
    EXPECT_GT(staticCells, 0u) << "Static floor must still insert cache cells";
    EXPECT_EQ(propCells, 0u) << "SubProbeMover small still prop must insert 0 cache cells";

    // Part B: GI.CacheShade bounce ray hitting a SubProbeMover must NOT drop the sample (BounceN must advance).
    ConfigureCompactCache(1024u, 256u, 64u, 128u, 32u);
    const uint32_t canopyWallIdx =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeVerticalWallXMesh(2.0f, 2.0f), true))
            ->gpuMeshIndex;
    // Place a bright sunlit SubProbeMover wall (boundingRadius = 0.2 < 0.5 * 1.0) right in front of an observer cell
    // facing -X from x = 0.05 so nearly every bounce ray hits the SubProbeMover!
    scene.AddInstance(MakeSceneInstance(canopyWallIdx, brightMat->GetGpuSceneMaterialIndex(),
                                        Vector3(0.0f, 3.0f, 0.0f), 0.2f,
                                        kInstanceFlagCastsShadows | kTestFlagDoubleSided));
    BuildTraceScene(*traceScene, sceneAS);

    GIWorldRadianceCache::PreTraceInputs preShade{};
    preShade.WorldId = 213u;
    preShade.SunDirectionWS = Vector3(-1.0f, 0.0f, 0.0f);
    preShade.SunRadiance = ColorLinear(20.0f, 20.0f, 20.0f, 1.0f);
    preShade.SkyScale = 0.0f;
    preShade.BounceIntensity = 1.0f;
    preShade.RadianceClamp = 100.0f;
    preShade.InstanceCount = static_cast<uint32_t>(scene.GetInstances().size());
    preShade.UseProbeTerm = false;
    preShade.EnableSplitTest = false;
    preShade.HasMovers = true;
    preShade.StaticSet = &traceScene->StaticSet();
    const auto packedMats = m_Services->Materials().PackedMaterialParams();
    preShade.MaterialParamsBuffer = packedMats.Buffer;
    preShade.MaterialParamsOffset = packedMats.Offset;
    preShade.MaterialParamsSize = packedMats.Size;

    const std::array<GIWorldRadianceCache::CacheRequestGPU, 1> obsReq = {
        MakePrebakedRequest(Vector3(0.05f, 3.0f, 0.0f), Vector3(-1.0f, 0.0f, 0.0f),
                            ColorLinear(0.5f, 0.5f, 0.5f, 1.0f), ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)),
    };
    InjectRequestsAndIngest(obsReq, preShade);

    GIWorldRadianceCache::FrameBindings bMoverShade{};
    for (uint32_t f = 0u; f < 6u; ++f)
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        bMoverShade = m_Cache.DeclarePreTracePasses(*m_Frame, preShade);
        m_Cache.DeclarePostTracePasses(*m_Frame, bMoverShade, MakeScenePostInputs(*traceScene, sceneAS));
        m_Frame->Execute();
        m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();
    }
    const CacheReadback rbMoverShade = ReadbackCache(bMoverShade);
    uint32_t obsSlot = 0xFFFFFFFFu;
    uint32_t totalCells = 0u;
    for (uint32_t s = 0u; s < 1024u; ++s)
    {
        if (rbMoverShade.Check[s] != kEmptySlot && rbMoverShade.Check[s] != kTombstoneSlot)
        {
            ++totalCells;
            obsSlot = s;
        }
    }
    ASSERT_NE(obsSlot, 0xFFFFFFFFu);
    const DecodedCell dcObs = DecodeCellFromBuffers(obsSlot, 1024u, rbMoverShade.Check, rbMoverShade.Payload);
    RecordProperty("moverBounceN", std::to_string(dcObs.BounceN));
    RecordProperty("moverBounceResidualX", std::to_string(dcObs.BounceResidual.x));
    EXPECT_EQ(totalCells, 1u) << "Bounce hits on SubProbeMover must not enqueue/insert cache cells";
    EXPECT_GE(dcObs.BounceN, 4u) << "GI.CacheShade must shade (not drop) bounce hits on movers/SubProbeMovers";
    EXPECT_GT(dcObs.BounceResidual.x, 0.2f)
        << "GI.CacheShade bounce hit on sunlit SubProbeMover must return positive reflected radiance";
}

// ============================================================================
// GPU Test: Unshaded hitSlot Fallback Bounce, Warmup Prior & P0 Priority
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, UnshadedHitSlotUsesFallbackNotBlackAndWarmupSmoothsFirstBounce)
{
    ConfigureCompactCache(1024u, 512u, 256u, 512u, 32u);

    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t wallYZ =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeVerticalWallXMesh(2.0f, 2.0f), true))
            ->gpuMeshIndex;
    Material* mat =
        m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("UnshadedWallMat"));
    GPUScene& scene = *m_Services->GetGPUScene();
    scene.AddInstance(MakeSceneInstance(wallYZ, mat->GetGpuSceneMaterialIndex(), Vector3(0.0f, 0.0f, 0.0f), 4.0f,
                                        kInstanceFlagCastsShadows | kTestFlagDoubleSided));

    auto& traceScene = m_Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(m_Device.get(), sceneAS, &scene, &m_Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "Test.UnshadedBounce"));
    BuildTraceScene(traceScene, sceneAS);

    // Uniform synthetic probe atlas with P = (2.0, 2.0, 2.0).
    TextureDesc probeDesc{};
    probeDesc.width = 16u;
    probeDesc.height = 8u;
    probeDesc.depth = 1u;
    probeDesc.mipLevels = 1u;
    probeDesc.arrayLayers = 1u;
    probeDesc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
    probeDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource) | static_cast<uint32_t>(TextureUsage::TransferDst);
    probeDesc.debugName = "Test.WarmupProbeIrr";
    const TextureHandle irrTex = m_Device->CreateTexture(probeDesc);
    probeDesc.debugName = "Test.WarmupProbeDep";
    const TextureHandle depTex = m_Device->CreateTexture(probeDesc);
    const SamplerHandle sampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearClamp("Test.WarmupProbeSamp"));
    m_OwnedTextures.push_back(irrTex);
    m_OwnedTextures.push_back(depTex);
    m_OwnedSamplers.push_back(sampler);

    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const RG::RGTexture irrRG = m_Frame->ImportExternalTexture(
            "Test.WarmupProbeIrr", irrTex, ResourceState::Undefined, TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);
        const RG::RGTexture depRG = m_Frame->ImportExternalTexture(
            "Test.WarmupProbeDep", depTex, ResourceState::Undefined, TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);
        constexpr uint32_t kRowPitch = 256u;
        auto irrUp = m_Frame->AllocUpload(kRowPitch * 8u, 256u);
        auto depUp = m_Frame->AllocUpload(kRowPitch * 8u, 256u);
        std::memset(irrUp.Ptr, 0, kRowPitch * 8u);
        std::memset(depUp.Ptr, 0, kRowPitch * 8u);
        for (uint32_t y = 0u; y < 8u; ++y)
        {
            auto* ir = reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(irrUp.Ptr) + y * kRowPitch);
            auto* dr = reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(depUp.Ptr) + y * kRowPitch);
            for (uint32_t x = 0u; x < 16u; ++x)
            {
                ir[x * 4u + 0u] = FloatToHalfCpu(2.0f);
                ir[x * 4u + 1u] = FloatToHalfCpu(2.0f);
                ir[x * 4u + 2u] = FloatToHalfCpu(2.0f);
                ir[x * 4u + 3u] = FloatToHalfCpu(1.0f);
                dr[x * 4u + 0u] = FloatToHalfCpu(4.0f);
                dr[x * 4u + 1u] = FloatToHalfCpu(16.0f);
                dr[x * 4u + 2u] = FloatToHalfCpu(0.0f);
                dr[x * 4u + 3u] = FloatToHalfCpu(1.0f);
            }
        }
        m_Frame->AddPass(
            "Test.UploadWarmupProbes", PassPhase::kEarlySetup,
            [irrRG, depRG](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Write(irrRG, RG::RGTextureWrite::CopyDst);
                p.Write(depRG, RG::RGTextureWrite::CopyDst);
            },
            [irrTex, depTex, irrUp, depUp](RG::RGContext& ctx)
            {
                ctx.Cmd->CopyBufferToTextureSubresource(irrUp.Buffer, irrTex, 0u, 0u, 16u, 8u, irrUp.Offset, 256u);
                ctx.Cmd->CopyBufferToTextureSubresource(depUp.Buffer, depTex, 0u, 0u, 16u, 8u, depUp.Offset, 256u);
            });
        m_Frame->Execute();
        m_Device->WaitForIdle();
    }

    // Populate the sunlit wall at x = 0 (y, z in [-2, 2]) with freshly-inserted UNSHADED cells
    // plus one observer cell at x = 0.05 facing -X straight into the wall!
    std::vector<GIWorldRadianceCache::CacheRequestGPU> reqs;
    const ColorLinear wallDiff(0.8f, 0.8f, 0.8f, 1.0f);
    const ColorLinear obsDiff(0.5f, 0.5f, 0.5f, 1.0f);
    const ColorLinear noEmit(0.0f, 0.0f, 0.0f, 1.0f);
    for (int32_t iy = -4; iy < 4; ++iy)
    {
        for (int32_t iz = -4; iz < 4; ++iz)
        {
            const float y = (static_cast<float>(iy) + 0.5f) * 0.25f;
            const float z = (static_cast<float>(iz) + 0.5f) * 0.25f;
            reqs.push_back(MakePrebakedRequest(Vector3(0.0f, y, z), Vector3(1.0f, 0.0f, 0.0f), wallDiff, noEmit));
        }
    }
    reqs.push_back(MakePrebakedRequest(Vector3(0.05f, 0.0f, 0.0f), Vector3(-1.0f, 0.0f, 0.0f), obsDiff, noEmit));

    // Part A: Sunlit unshaded wall (SunRadiance = 30 -> outgoing ~7.64 + P*0.8 = 9.24) vs observer P = 2.0.
    // On Frame 1, every wall hitSlot in GICachePayload is still UNSHADED ((p6 & 0x0F00FFFFu) == 0u).
    // With fallback shading + prior warmup (kBouncePriorSamples=8), bounceN=1 residual must be POSITIVE
    // and smoothly damped (~(9.24 - 2.0)/9 ~= +0.80), NEVER negative black (-2.0) and NEVER 100% slam (+7.24)!
    GIWorldRadianceCache::PreTraceInputs pre{};
    pre.WorldId = 214u;
    pre.SunDirectionWS = Vector3(-1.0f, 0.0f, 0.0f);
    pre.SunRadiance = ColorLinear(30.0f, 30.0f, 30.0f, 1.0f);
    pre.SkyScale = 0.0f;
    pre.RadianceClamp = 100.0f;
    pre.BounceIntensity = 1.0f;
    pre.InstanceCount = static_cast<uint32_t>(scene.GetInstances().size());
    pre.UseProbeTerm = true;
    pre.EnableSplitTest = false;
    InjectRequestsAndIngest(reqs, pre);

    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings b1 = m_Cache.DeclarePreTracePasses(*m_Frame, pre);
    GIWorldRadianceCache::PostTraceInputs post1 = MakeScenePostInputs(traceScene, sceneAS);
    auto ddgiUp = m_Frame->AllocUpload<TestDdgiParamsGPU>();
    TestDdgiParamsGPU dp{};
    dp.GridMinWS = Vector4(-1.0f, -1.0f, -1.0f, 6.0f);
    dp.GridSizeWS = Vector4(2.0f, 2.0f, 2.0f, 1.0f);
    dp.ProbeCount[0] = 2;
    dp.ProbeCount[1] = 1;
    dp.ProbeCount[2] = 1;
    dp.ProbeCount[3] = 2;
    dp.Params0 = Vector4(2.0f, 1.0f, 0.97f, 1.0f);
    dp.Params1 = Vector4(100.0f, 0.8f, 0.0f, 1.0f);
    *ddgiUp.Ptr = dp;
    auto probeStateUp = m_Frame->AllocUpload(sizeof(Vector4) * 2u, 256u);
    auto* ps = static_cast<Vector4*>(probeStateUp.Ptr);
    ps[0] = Vector4(0.0f, 0.0f, 0.0f, 1.0f);
    ps[1] = Vector4(0.0f, 0.0f, 0.0f, 1.0f);
    post1.DdgiParamsBuffer = ddgiUp.Buffer;
    post1.DdgiParamsOffset = ddgiUp.Offset;
    post1.DdgiParamsBytes = sizeof(TestDdgiParamsGPU);
    post1.ProbeStateBuffer = probeStateUp.Buffer;
    post1.ProbeStateOffset = probeStateUp.Offset;
    post1.ProbeStateBytes = sizeof(Vector4) * 2u;
    post1.PrevIrradianceAtlas = irrTex;
    post1.PrevDepthAtlas = depTex;
    post1.AtlasSampler = sampler;
    post1.PrevIrradianceRG = m_Frame->ImportExternalTexture("Test.WarmupProbeIrr", irrTex,
                                                            ResourceState::CopyDest,
                                                            TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);
    post1.PrevDepthRG = m_Frame->ImportExternalTexture("Test.WarmupProbeDep", depTex,
                                                       ResourceState::CopyDest,
                                                       TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);
    m_Cache.DeclarePostTracePasses(*m_Frame, b1, post1);
    m_Frame->Execute();
    m_Device->WaitForIdle();

    const CacheReadback rb1 = ReadbackCache(b1);
    uint32_t obsSlot = 0xFFFFFFFFu;
    for (uint32_t s = 0u; s < 1024u; ++s)
    {
        if (rb1.Check[s] == kEmptySlot || rb1.Check[s] == kTombstoneSlot)
            continue;
        const DecodedCell dc = DecodeCellFromBuffers(s, 1024u, rb1.Check, rb1.Payload);
        if (dc.NormalWS.x < -0.5f)
        {
            obsSlot = s;
            break;
        }
    }
    ASSERT_NE(obsSlot, 0xFFFFFFFFu);
    const DecodedCell dcObs = DecodeCellFromBuffers(obsSlot, 1024u, rb1.Check, rb1.Payload);
    RecordProperty("unshadedHitBounceResidualX", std::to_string(dcObs.BounceResidual.x));
    RecordProperty("unshadedHitProbeTermP", std::to_string(dcObs.ProbeTermP.r));
    EXPECT_EQ(dcObs.BounceN, 1u);
    EXPECT_GT(dcObs.BounceResidual.x, 0.25f)
        << "Bounce hit on freshly-inserted unshaded sunlit cell must NOT inject black (0,0,0); got residual="
        << dcObs.BounceResidual.x;
    EXPECT_LT(dcObs.BounceResidual.x, 2.0f)
        << "Prior pseudo-count warmup (kBouncePriorSamples=8) must damp bounceN=1 instead of slamming 100%; got "
        << dcObs.BounceResidual.x;

    // Part B: GI.CacheEvict must prioritize unshaded recently-read cells into P0 ahead of already-shaded P2 cells.
    ConfigureCompactCache(1024u, 512u, 20u, 40u, 0u);
    GIWorldRadianceCache::PreTraceInputs prePrio = pre;
    prePrio.WorldId = 215u;
    prePrio.UseProbeTerm = false;

    // Insert and fully shade 80 cells first across 4 frames (20/frame).
    std::vector<GIWorldRadianceCache::CacheRequestGPU> warmReqs;
    warmReqs.reserve(80u);
    for (uint32_t i = 0u; i < 80u; ++i)
    {
        warmReqs.push_back(MakePrebakedRequest(Vector3(1.0f + static_cast<float>(i) * 0.5f, 0.0f, 0.0f),
                                               Vector3(0.0f, 1.0f, 0.0f), obsDiff, noEmit));
    }
    InjectRequestsAndIngest(warmReqs, prePrio);
    for (uint32_t f = 0u; f < 4u; ++f)
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const GIWorldRadianceCache::FrameBindings bw = m_Cache.DeclarePreTracePasses(*m_Frame, prePrio);
        m_Cache.DeclarePostTracePasses(*m_Frame, bw, MakeScenePostInputs(traceScene, sceneAS));
        m_Frame->Execute();
        m_Device->WaitForIdle();
    }

    // Now inject 10 fresh UNSHADED recently-read cells (at z = 4.0) and run ONE single frame (budget = 20).
    // All 10 unshaded cells must enter P0 and shade on Frame 1 ahead of the 80 already-shaded P2 cells!
    std::vector<GIWorldRadianceCache::CacheRequestGPU> coldReqs;
    coldReqs.reserve(10u);
    for (uint32_t i = 0u; i < 10u; ++i)
    {
        coldReqs.push_back(MakePrebakedRequest(Vector3(1.0f + static_cast<float>(i) * 0.5f, 0.0f, 4.0f),
                                               Vector3(0.0f, 1.0f, 0.0f), obsDiff, noEmit));
    }
    InjectRequestsAndIngest(coldReqs, prePrio);

    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bCold = m_Cache.DeclarePreTracePasses(*m_Frame, prePrio);
    m_Cache.DeclarePostTracePasses(*m_Frame, bCold, MakeScenePostInputs(traceScene, sceneAS));
    m_Frame->Execute();
    m_Device->WaitForIdle();

    const CacheReadback rbCold = ReadbackCache(bCold);
    uint32_t coldTotal = 0u;
    uint32_t coldShadedFrame1 = 0u;
    for (uint32_t s = 0u; s < 1024u; ++s)
    {
        if (rbCold.Check[s] == kEmptySlot || rbCold.Check[s] == kTombstoneSlot)
            continue;
        const DecodedCell dc = DecodeCellFromBuffers(s, 1024u, rbCold.Check, rbCold.Payload);
        if (dc.SectorOffset.z == 0 && std::fabs(dc.LocalInSector.z - 4.0f) < 0.25f)
        {
            ++coldTotal;
            if (dc.BounceN > 0u || dc.LightN > 0u || dc.SunVis > 0.0f)
                ++coldShadedFrame1;
        }
    }
    RecordProperty("coldCellsShadedFrame1", std::to_string(coldShadedFrame1));
    ASSERT_EQ(coldTotal, 10u);
    EXPECT_EQ(coldShadedFrame1, 10u)
        << "All 10 freshly-inserted unshaded recently-read cells must prioritize into P0 and shade on Frame 1";
}

// ============================================================================
// GPU Test: Near-Full Table (>= 0.85 Load) & Diagnostics Units
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, NearFullTableLoadOver85PercentAndDiagnosticsUnits)
{
    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t floorIdx =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(8.0f, 8.0f), true))
            ->gpuMeshIndex;
    Material* mat =
        m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("DiagLoadMat"));
    GPUScene& scene = *m_Services->GetGPUScene();
    scene.AddInstance(MakeSceneInstance(floorIdx, mat->GetGpuSceneMaterialIndex(), Vector3(0.0f, 0.0f, 0.0f), 12.0f));

    auto& traceScene = m_Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(m_Device.get(), sceneAS, &scene, &m_Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "Test.DiagLoad"));
    BuildTraceScene(traceScene, sceneAS);

    // Part A: Diagnostics units -- UpdatePeriodFrames >= 1.0 when 0 < activeCells < ShadeBudget,
    // and RecentReadCells must count P0/P1 cells as well as P2 cells.
    ConfigureCompactCache(256u, 512u, 100u, 200u, 0u);
    GIWorldRadianceCache::PreTraceInputs preDiag{};
    preDiag.WorldId = 216u;
    preDiag.SunDirectionWS = Vector3(0.0f, -1.0f, 0.0f);
    preDiag.SunRadiance = ColorLinear(2.0f, 2.0f, 2.0f, 1.0f);
    preDiag.InstanceCount = 1u;
    preDiag.UseProbeTerm = false;
    preDiag.EnableSplitTest = false;

    std::vector<GIWorldRadianceCache::CacheRequestGPU> twelveReqs;
    twelveReqs.reserve(12u);
    for (uint32_t i = 0u; i < 12u; ++i)
    {
        twelveReqs.push_back(MakePrebakedRequest(Vector3(static_cast<float>(i) * 0.5f, 0.0f, 0.0f),
                                                 Vector3(0.0f, 1.0f, 0.0f), ColorLinear(0.5f, 0.5f, 0.5f, 1.0f),
                                                 ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)));
    }
    InjectRequestsAndIngest(twelveReqs, preDiag);

    // Frame 1: trigger sun jump (> 2 deg) so all 12 recently-read cells route into P0!
    preDiag.SunDirectionWS = Vector3(0.5f, -0.866f, 0.0f);
    m_Frame->BeginFrame(++m_RgFrameSeq);
    const GIWorldRadianceCache::FrameBindings bDiag = m_Cache.DeclarePreTracePasses(*m_Frame, preDiag);
    m_Cache.DeclarePostTracePasses(*m_Frame, bDiag, MakeScenePostInputs(traceScene, sceneAS));
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 216u);
    const GIWorldRadianceCache::TelemetrySnapshot tDiag = m_Cache.GetTelemetry(216u);
    RecordProperty("p0RecentReadCells", std::to_string(tDiag.RecentReadCells));
    RecordProperty("subBudgetUpdatePeriodFrames", std::to_string(tDiag.UpdatePeriodFrames));
    EXPECT_EQ(tDiag.LiveCells, 12u);
    EXPECT_EQ(tDiag.PendingResets, 12u);
    EXPECT_EQ(tDiag.RecentReadCells, 12u)
        << "GE_GI_CNT_RECENT_READ_CELLS must count P0/P1 recently-read cells, not only P2";
    EXPECT_FLOAT_EQ(tDiag.UpdatePeriodFrames, 1.0f)
        << "UpdatePeriodFrames must be >= 1.0 when 0 < activeCells < ShadeBudget (each cell shades <= 1x/frame)";

    // Part B: Near-full table load >= 0.85 (256-slot table): bounded probe window, no corruption/livelock,
    // high-load eviction reclaims aged cells cleanly.
    ConfigureCompactCache(256u, 512u, 64u, 128u, 0u);
    GIWorldRadianceCache::PreTraceInputs preFull{};
    preFull.WorldId = 217u;
    preFull.SunDirectionWS = Vector3(0.0f, -1.0f, 0.0f);
    preFull.SunRadiance = ColorLinear(2.0f, 2.0f, 2.0f, 1.0f);
    preFull.InstanceCount = 1u;
    preFull.UseProbeTerm = false;
    preFull.EnableSplitTest = false;

    std::vector<GIWorldRadianceCache::CacheRequestGPU> denseReqs;
    denseReqs.reserve(400u);
    for (uint32_t i = 0u; i < 400u; ++i)
    {
        const float x = static_cast<float>(i % 32u) * 0.5f;
        const float z = static_cast<float>(i / 32u) * 0.5f;
        denseReqs.push_back(MakePrebakedRequest(Vector3(x, 0.0f, z), Vector3(0.0f, 1.0f, 0.0f),
                                                ColorLinear(0.5f, 0.5f, 0.5f, 1.0f),
                                                ColorLinear(0.0f, 0.0f, 0.0f, 1.0f)));
    }
    InjectRequestsAndIngest(denseReqs, preFull);

    // Run 2 post-trace frames so telemetry readback updates LoadFactor >= 0.90 before checking critical eviction.
    for (uint32_t f = 0u; f < 2u; ++f)
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const GIWorldRadianceCache::FrameBindings bFull = m_Cache.DeclarePreTracePasses(*m_Frame, preFull);
        m_Cache.DeclarePostTracePasses(*m_Frame, bFull, MakeScenePostInputs(traceScene, sceneAS));
        m_Frame->Execute();
        m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();
    }

    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 217u);
    const GIWorldRadianceCache::TelemetrySnapshot tFull = m_Cache.GetTelemetry(217u);
    RecordProperty("nearFullLiveCells", std::to_string(tFull.LiveCells));
    RecordProperty("nearFullLoadFactor", std::to_string(tFull.LoadFactor));
    RecordProperty("nearFullUpdatePeriodFrames", std::to_string(tFull.UpdatePeriodFrames));
    EXPECT_GE(tFull.LoadFactor, 0.90f) << "Table must reach >= 0.90 (>= 0.85) load factor cleanly";
    EXPECT_LE(tFull.LiveCells, 256u);
    EXPECT_GT(tFull.UpdatePeriodFrames, 3.0f)
        << "With >= 230 active cells and ShadeBudget=64, UpdatePeriodFrames must exceed 3.0";

    // Advance past critical-load eviction age (512 frames) and verify high-load eviction reclaims all unread cells.
    GIWorldRadianceCacheTestAccess::SetFrameIndex(m_Cache, 217u, 600u);
    for (uint32_t f = 0u; f < 2u; ++f)
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        const GIWorldRadianceCache::FrameBindings bEv = m_Cache.DeclarePreTracePasses(*m_Frame, preFull);
        m_Cache.DeclarePostTracePasses(*m_Frame, bEv, MakeScenePostInputs(traceScene, sceneAS));
        m_Frame->Execute();
        m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();
    }
    GIWorldRadianceCacheTestAccess::PollTelemetry(m_Cache, 217u);
    const GIWorldRadianceCache::TelemetrySnapshot tAfterEvict = m_Cache.GetTelemetry(217u);
    EXPECT_EQ(tAfterEvict.LiveCells, 0u) << "Critical-load eviction (age >= 512) must reclaim all unread cells";
    EXPECT_FLOAT_EQ(tAfterEvict.UpdatePeriodFrames, 0.0f) << "Zero active cells must report 0.0 UpdatePeriodFrames";
}

// ============================================================================
// GPU Test: Single-Build Toggle & Memory-Stats Tier/Capacity/Byte Breakdown
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, SingleBuildToggleAndMemoryStatsTierAndByteBreakdown)
{
    struct ScopedRestoreCacheEnabled
    {
        bool Previous = GIWorldRadianceCache::IsEnabled();
        ~ScopedRestoreCacheEnabled() { GIWorldRadianceCache::SetEnabled(Previous); }
    } restoreEnabled;

    EXPECT_FALSE(GIWorldRadianceCache::IsEnabled()) << "GIWorldRadianceCache must default disabled";
    EXPECT_STREQ(GIWorldRadianceCache::TierName(GIWorldRadianceCache::Tier::T3), "T3");
    EXPECT_STREQ(GIWorldRadianceCache::TierName(GIWorldRadianceCache::Tier::T2), "T2");
    EXPECT_STREQ(GIWorldRadianceCache::TierName(GIWorldRadianceCache::Tier::T1), "T1");
    EXPECT_STREQ(GIWorldRadianceCache::TierName(GIWorldRadianceCache::Tier::T0), "T0");

    // Verify exact Tier 3 byte breakdown: 59,239,616 B per-world + (framesInFlight + 2) * 128 B telemetry ring.
    GIWorldRadianceCache t3Cache;
    ASSERT_TRUE(t3Cache.Initialize(m_Device.get()));
    GIWorldRadianceCacheTestAccess::SetTier(t3Cache, GIWorldRadianceCache::Tier::T3);
    EXPECT_EQ(t3Cache.GetTier(), GIWorldRadianceCache::Tier::T3);
    EXPECT_STREQ(GIWorldRadianceCache::TierName(t3Cache.GetTier()), "T3");
    EXPECT_EQ(t3Cache.GetConfig().Capacity, 1u << 20u);
    constexpr uint64_t kExpectedTier3PerWorldBytes = 59239616ull;
    EXPECT_EQ(t3Cache.GetPerWorldGpuBytes(), kExpectedTier3PerWorldBytes);
    EXPECT_EQ(t3Cache.GetTotalGpuBytes(), 0u) << "Inactive cache must report 0 live bytes";

    // Run with DDGIProbeFeature active while default OFF -> enable -> toggle disabled -> re-enable.
    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    ASSERT_TRUE(m_Services->EnsureFeature<ImageBasedLightingFeature>().Initialize(m_Device.get()));

    Material* floorMat =
        m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("ToggleFloor"));
    ASSERT_NE(floorMat, nullptr);
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t floorIdx =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(8.0f, 8.0f), true))
            ->gpuMeshIndex;
    GPUScene& scene = *m_Services->GetGPUScene();
    scene.AddInstance(
        MakeSceneInstance(floorIdx, floorMat->GetGpuSceneMaterialIndex(), Vector3(0.0f, 0.0f, 0.0f), 12.0f));

    DDGIProbeFeature feature;
    ASSERT_TRUE(feature.Initialize(m_Device.get(), sceneAS, &scene, &meshes, &m_Services->Materials()));

    DDGIVolumeDesc volume{};
    volume.Enabled = true;
    volume.WorldId = 218u;
    volume.GridMinWS = Vector3(-1.0f, 0.5f, -1.0f);
    volume.GridSizeWS = Vector3(2.0f, 2.0f, 2.0f);
    volume.ProbesLongAxis = 2;
    volume.RaysPerProbe = 64;
    volume.ProbePlacement = Components::DDGIProbePlacement::Grid;
    volume.ClassifyStrength = 0.0f;
    volume.EnableFineCascade = true;
    volume.EnableGlossy = true;
    volume.ContinuousSolve = true;
    volume.ConvergedSolve = Components::DDGIConvergedSolve::Throttle;
    feature.SetActiveVolume(volume);

    auto& lightGrid = m_Services->EnsureFeature<GIWorldLightGrid>();
    ASSERT_TRUE(lightGrid.Initialize(m_Device.get()));
    auto& radianceCache = m_Services->EnsureFeature<GIWorldRadianceCache>();
    ASSERT_TRUE(radianceCache.Initialize(m_Device.get()));
    GIWorldRadianceCacheTestAccess::SetTier(radianceCache, GIWorldRadianceCache::Tier::T3);

    uint32_t writePoolFrame = 0u;
    const auto tickOnce = [&](bool& outSawTraceHw, bool& outSawCachePass, bool& outSawClearPass,
                              bool& outSawReflClearPass)
    {
        outSawTraceHw = false;
        outSawCachePass = false;
        outSawClearPass = false;
        outSawReflClearPass = false;
        m_Services->BeginWorldDrawFrame();
        m_Services->GetPerFrameWritePool().BeginFrame(writePoolFrame++);
        m_Services->Materials().FinalizeFrameBuffers();
        scene.FlushGPUBuffers();
        m_Services->FinalizeWorldLights(volume.WorldId);
        sceneAS->BeginFrame();
        m_Frame->BeginFrame(++m_RgFrameSeq);
        feature.DeclareProbePasses(*m_Frame, *m_Services, 1.0f / 60.0f, sceneAS->BlasBecameReadyThisFrame());
        for (uint32_t pi = 0u; pi < m_Frame->Graph().PassCount(); ++pi)
        {
            const std::string name(m_Frame->Graph().PassName(static_cast<RG::RGPassId>(pi)));
            if (name == "DDGI.C0.TraceHW")
                outSawTraceHw = true;
            if (name.rfind("GI.Cache", 0u) == 0u)
                outSawCachePass = true;
            if (name.find("Clear.Irradiance") != std::string::npos)
                outSawClearPass = true;
            if (name.find("Clear.Rough") != std::string::npos)
                outSawReflClearPass = true;
        }
        m_Frame->Execute();
        radianceCache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();
    };

    // Default-OFF check: warm up TLAS + HW trace while GIWorldRadianceCache stays disabled by default.
    bool sawTraceHw = false;
    bool sawCache = false;
    bool sawClear = false;
    bool sawReflClear = false;
    for (uint32_t f = 0u; f < 4u; ++f)
        tickOnce(sawTraceHw, sawCache, sawClear, sawReflClear);
    EXPECT_TRUE(sawTraceHw) << "Hardware DDGI probe trace must still run while GIWorldRadianceCache is off";
    EXPECT_FALSE(sawCache) << "Default-disabled GIWorldRadianceCache must declare zero GI.Cache* passes";
    EXPECT_EQ(radianceCache.GetTotalGpuBytes(), 0u)
        << "Default-disabled GIWorldRadianceCache must hold zero live GPU bytes";

    // Enable live on T3 (also exercises C1 fine cascade binding to GI.CacheShade!).
    GIWorldRadianceCache::SetEnabled(true);
    EXPECT_TRUE(GIWorldRadianceCache::IsEnabled());
    tickOnce(sawTraceHw, sawCache, sawClear, sawReflClear);
    EXPECT_TRUE(sawClear) << "Enabling GIWorldRadianceCache live must clear DDGI diffuse probe history";
    EXPECT_TRUE(sawReflClear) << "Enabling GIWorldRadianceCache live must clear DDGI reflection probe history";
    tickOnce(sawTraceHw, sawCache, sawClear, sawReflClear);

    const uint32_t ringSlots =
        std::max(1u, m_Device->GetFramesInFlight()) +
        RG::RGReadbackRing<uint32_t>::kSlotsPastFramesInFlight;
    const uint64_t expectedTotalBytes = kExpectedTier3PerWorldBytes + static_cast<uint64_t>(ringSlots) * 128ull;
    RecordProperty("t3PerWorldBytes", std::to_string(radianceCache.GetPerWorldGpuBytes()));
    RecordProperty("t3TotalBytes", std::to_string(radianceCache.GetTotalGpuBytes()));
    RecordProperty("framesInFlight", std::to_string(m_Device->GetFramesInFlight()));
    EXPECT_TRUE(sawCache) << "Enabled GIWorldRadianceCache must declare GI.Cache* passes";
    EXPECT_EQ(radianceCache.GetPerWorldGpuBytes(), kExpectedTier3PerWorldBytes);
    EXPECT_EQ(radianceCache.GetTotalGpuBytes(), expectedTotalBytes);

    // Toggle OFF at runtime while converged-throttled: removes world, drops live cache bytes to 0,
    // drops converged throttle + pending readbacks, skips GI.Cache* passes, and clears diffuse + reflection probes.
    DDGIProbeFeatureTestAccess::SetConvergedThrottle(feature, true);
    ASSERT_TRUE(DDGIProbeFeatureTestAccess::IsConvergedThrottled(feature));
    GIWorldRadianceCache::SetEnabled(false);
    EXPECT_FALSE(GIWorldRadianceCache::IsEnabled());
    tickOnce(sawTraceHw, sawCache, sawClear, sawReflClear);
    EXPECT_FALSE(sawCache) << "Disabled GIWorldRadianceCache must declare zero GI.Cache* passes";
    EXPECT_TRUE(sawClear) << "Disabling GIWorldRadianceCache live must clear DDGI diffuse probe history";
    EXPECT_TRUE(sawReflClear) << "Disabling GIWorldRadianceCache live must clear DDGI reflection probe history";
    EXPECT_FALSE(DDGIProbeFeatureTestAccess::IsConvergedThrottled(feature))
        << "Disabling GIWorldRadianceCache live must drop converged throttle on the toggle frame";
    EXPECT_EQ(radianceCache.GetTotalGpuBytes(), 0u) << "Disabled GIWorldRadianceCache must release world bytes";

    // Toggle ON again at runtime while converged-throttled: restores cache passes, live T3 bytes,
    // drops converged throttle, and clears diffuse + reflection probe history cleanly!
    DDGIProbeFeatureTestAccess::SetConvergedThrottle(feature, true);
    ASSERT_TRUE(DDGIProbeFeatureTestAccess::IsConvergedThrottled(feature));
    GIWorldRadianceCache::SetEnabled(true);
    EXPECT_TRUE(GIWorldRadianceCache::IsEnabled());
    tickOnce(sawTraceHw, sawCache, sawClear, sawReflClear);
    EXPECT_TRUE(sawCache) << "Re-enabling GIWorldRadianceCache must declare GI.Cache* passes";
    EXPECT_TRUE(sawClear) << "Re-enabling GIWorldRadianceCache live must clear DDGI diffuse probe history";
    EXPECT_TRUE(sawReflClear) << "Re-enabling GIWorldRadianceCache live must clear DDGI reflection probe history";
    EXPECT_FALSE(DDGIProbeFeatureTestAccess::IsConvergedThrottled(feature))
        << "Re-enabling GIWorldRadianceCache live must drop converged throttle on the toggle frame";
    EXPECT_EQ(radianceCache.GetTotalGpuBytes(), expectedTotalBytes);
}

// ============================================================================
// GPU Test: C1 Fine-Cascade Selection, 0.15 Feather & ChebyshevStrength
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, CacheShadeSelectsFineCascadeAndHonorsChebyshevStrength)
{
    ConfigureCompactCache(1024u, 256u, 128u, 256u, 0u);

    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t floorIdx =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(8.0f, 8.0f), true))
            ->gpuMeshIndex;
    Material* mat =
        m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("FineChebMat"));
    GPUScene& scene = *m_Services->GetGPUScene();
    scene.AddInstance(MakeSceneInstance(floorIdx, mat->GetGpuSceneMaterialIndex(), Vector3(0.0f, 0.0f, 0.0f), 12.0f));

    auto& traceScene = m_Services->EnsureFeature<GITraceSceneService>();
    ASSERT_TRUE(traceScene.Initialize(m_Device.get(), sceneAS, &scene, &m_Services->Materials()));
    ASSERT_TRUE(traceScene.ClaimViewpoint(0u, "Test.FineCheb"));
    BuildTraceScene(traceScene, sceneAS);

    auto makeAtlas = [&](const char* name) -> TextureHandle
    {
        TextureDesc desc{};
        desc.width = 16u;
        desc.height = 8u;
        desc.depth = 1u;
        desc.mipLevels = 1u;
        desc.arrayLayers = 1u;
        desc.format = static_cast<uint32_t>(TextureFormat::R16G16B16A16_FLOAT);
        desc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource) |
                     static_cast<uint32_t>(TextureUsage::TransferDst);
        desc.debugName = name;
        const TextureHandle h = m_Device->CreateTexture(desc);
        m_OwnedTextures.push_back(h);
        return h;
    };

    const TextureHandle c0Irr = makeAtlas("Test.C0Irr");
    const TextureHandle c0Dep = makeAtlas("Test.C0Dep");
    const TextureHandle c1Irr = makeAtlas("Test.C1Irr");
    const TextureHandle c1Dep = makeAtlas("Test.C1Dep");
    const SamplerHandle sampler = m_Device->CreateSampler(SamplerDesc::MaterialLinearClamp("Test.FineChebSampler"));
    m_OwnedSamplers.push_back(sampler);
    ASSERT_TRUE(c0Irr.IsValid() && c0Dep.IsValid() && c1Irr.IsValid() && c1Dep.IsValid() && sampler.IsValid());

    const auto uploadUniformAtlas = [&](TextureHandle irrTex, TextureHandle depTex, const char* passName,
                                        const ColorLinear& color, float depthMean)
    {
        constexpr uint32_t kRowPitch = 256u;
        constexpr uint32_t kTotalBytes = kRowPitch * 8u;
        auto irrUp = m_Frame->AllocUpload(kTotalBytes, 256u);
        auto depUp = m_Frame->AllocUpload(kTotalBytes, 256u);
        std::memset(irrUp.Ptr, 0, kTotalBytes);
        std::memset(depUp.Ptr, 0, kTotalBytes);
        const uint16_t hR = FloatToHalfCpu(color.r);
        const uint16_t hG = FloatToHalfCpu(color.g);
        const uint16_t hB = FloatToHalfCpu(color.b);
        const uint16_t hOne = FloatToHalfCpu(1.0f);
        const uint16_t hZero = FloatToHalfCpu(0.0f);
        const uint16_t hD = FloatToHalfCpu(depthMean);
        const uint16_t hD2 = FloatToHalfCpu(depthMean * depthMean);
        for (uint32_t y = 0u; y < 8u; ++y)
        {
            auto* irrRow = reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(irrUp.Ptr) + y * kRowPitch);
            auto* depRow = reinterpret_cast<uint16_t*>(static_cast<uint8_t*>(depUp.Ptr) + y * kRowPitch);
            for (uint32_t x = 0u; x < 16u; ++x)
            {
                irrRow[x * 4u + 0u] = hR;
                irrRow[x * 4u + 1u] = hG;
                irrRow[x * 4u + 2u] = hB;
                irrRow[x * 4u + 3u] = hOne;
                depRow[x * 4u + 0u] = hD;
                depRow[x * 4u + 1u] = hD2;
                depRow[x * 4u + 2u] = hZero;
                depRow[x * 4u + 3u] = hOne;
            }
        }
        const RG::RGTexture irrRG =
            m_Frame->ImportExternalTexture(passName, irrTex, ResourceState::Undefined,
                                           TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);
        const RG::RGTexture depRG =
            m_Frame->ImportExternalTexture(passName, depTex, ResourceState::Undefined,
                                           TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);
        m_Frame->AddPass(
            passName, PassPhase::kEarlySetup,
            [irrRG, depRG](RG::RGPassBuilder& p)
            {
                p.PreventCulling();
                p.Write(irrRG, RG::RGTextureWrite::CopyDst);
                p.Write(depRG, RG::RGTextureWrite::CopyDst);
            },
            [irrUp, depUp, irrTex, depTex](RG::RGContext& ctx)
            {
                ctx.Cmd->CopyBufferToTextureSubresource(irrUp.Buffer, irrTex, 0u, 0u, 16u, 8u, irrUp.Offset, 256u);
                ctx.Cmd->CopyBufferToTextureSubresource(depUp.Buffer, depTex, 0u, 0u, 16u, 8u, depUp.Offset, 256u);
            });
    };

    // Part A: C0 = (1, 0, 0) over [-6, +6] x [-1, +3] x [-1, +1]; C1 = (0, 8, 0) over [-2, +2] x [-1, +3] x [-1, +1].
    // Three floor cells along +X at y=0, z=0:
    //   x=0.125 (center of C1 -> fineW = 1.0 -> P = (0, 8, 0))
    //   x=1.850 (midpoint of C1's 0.15 feather band: 1.85/2.0 = 0.925 -> fineW = 0.5 -> P = (0.5, 4, 0))
    //   x=3.625 (outside C1, inside C0 -> fineW = 0.0 -> P = (1, 0, 0))
    GIWorldRadianceCache::PreTraceInputs preA{};
    preA.WorldId = 229u;
    preA.SunRadiance = ColorLinear(0.0f, 0.0f, 0.0f, 1.0f);
    preA.SkyScale = 0.0f;
    preA.InstanceCount = static_cast<uint32_t>(scene.GetInstances().size());
    preA.UseProbeTerm = true;
    preA.EnableSplitTest = false;

    const ColorLinear diff(0.5f, 0.5f, 0.5f, 1.0f);
    const ColorLinear noEmit(0.0f, 0.0f, 0.0f, 1.0f);
    const std::array<GIWorldRadianceCache::CacheRequestGPU, 3> reqsA = {
        MakePrebakedRequest(Vector3(0.125f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), diff, noEmit),
        MakePrebakedRequest(Vector3(1.850f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), diff, noEmit),
        MakePrebakedRequest(Vector3(3.625f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), diff, noEmit),
    };
    InjectRequestsAndIngest(reqsA, preA);

    m_Frame->BeginFrame(++m_RgFrameSeq);
    uploadUniformAtlas(c0Irr, c0Dep, "Test.UploadC0", ColorLinear(1.0f, 0.0f, 0.0f, 1.0f), 20.0f);
    uploadUniformAtlas(c1Irr, c1Dep, "Test.UploadC1", ColorLinear(0.0f, 8.0f, 0.0f, 1.0f), 20.0f);
    const GIWorldRadianceCache::FrameBindings bA = m_Cache.DeclarePreTracePasses(*m_Frame, preA);
    GIWorldRadianceCache::PostTraceInputs postA = MakeScenePostInputs(traceScene, sceneAS);

    auto c0ParamsUp = m_Frame->AllocUpload<TestDdgiParamsGPU>();
    TestDdgiParamsGPU c0Dp{};
    c0Dp.GridMinWS = Vector4(-6.0f, -1.0f, -1.0f, 6.0f);
    c0Dp.GridSizeWS = Vector4(12.0f, 4.0f, 2.0f, 1.0f);
    c0Dp.ProbeCount[0] = 2;
    c0Dp.ProbeCount[1] = 1;
    c0Dp.ProbeCount[2] = 1;
    c0Dp.ProbeCount[3] = 2;
    c0Dp.Params0 = Vector4(2.0f, 0.0f, 0.97f, 1.0f);
    c0Dp.Params1 = Vector4(100.0f, 0.8f, 0.0f, 1.0f);
    *c0ParamsUp.Ptr = c0Dp;

    auto c1ParamsUp = m_Frame->AllocUpload<TestDdgiParamsGPU>();
    TestDdgiParamsGPU c1Dp{};
    c1Dp.GridMinWS = Vector4(-2.0f, -1.0f, -1.0f, 6.0f);
    c1Dp.GridSizeWS = Vector4(4.0f, 4.0f, 2.0f, 1.0f);
    c1Dp.ProbeCount[0] = 2;
    c1Dp.ProbeCount[1] = 1;
    c1Dp.ProbeCount[2] = 1;
    c1Dp.ProbeCount[3] = 2;
    c1Dp.Params0 = Vector4(2.0f, 0.0f, 0.97f, 1.0f);
    c1Dp.Params1 = Vector4(100.0f, 0.8f, 0.0f, 1.0f);
    *c1ParamsUp.Ptr = c1Dp;

    auto psUp = m_Frame->AllocUpload(sizeof(Vector4) * 2u, 256u);
    auto* ps = static_cast<Vector4*>(psUp.Ptr);
    ps[0] = Vector4(0.0f, 0.0f, 0.0f, 1.0f);
    ps[1] = Vector4(0.0f, 0.0f, 0.0f, 1.0f);

    postA.DdgiParamsBuffer = c0ParamsUp.Buffer;
    postA.DdgiParamsOffset = c0ParamsUp.Offset;
    postA.DdgiParamsBytes = sizeof(TestDdgiParamsGPU);
    postA.ProbeStateBuffer = psUp.Buffer;
    postA.ProbeStateOffset = psUp.Offset;
    postA.ProbeStateBytes = sizeof(Vector4) * 2u;
    postA.PrevIrradianceAtlas = c0Irr;
    postA.PrevDepthAtlas = c0Dep;
    postA.AtlasSampler = sampler;
    postA.PrevIrradianceRG = m_Frame->ImportExternalTexture("Test.C0Irr", c0Irr, ResourceState::CopyDest,
                                                            TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);
    postA.PrevDepthRG = m_Frame->ImportExternalTexture("Test.C0Dep", c0Dep, ResourceState::CopyDest,
                                                       TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);

    postA.DdgiFineParamsBuffer = c1ParamsUp.Buffer;
    postA.DdgiFineParamsOffset = c1ParamsUp.Offset;
    postA.DdgiFineParamsBytes = sizeof(TestDdgiParamsGPU);
    postA.ProbeStateFineBuffer = psUp.Buffer;
    postA.ProbeStateFineOffset = psUp.Offset;
    postA.ProbeStateFineBytes = sizeof(Vector4) * 2u;
    postA.PrevIrradianceAtlasFine = c1Irr;
    postA.PrevDepthAtlasFine = c1Dep;
    postA.PrevIrradianceFineRG = m_Frame->ImportExternalTexture("Test.C1Irr", c1Irr, ResourceState::CopyDest,
                                                                TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);
    postA.PrevDepthFineRG = m_Frame->ImportExternalTexture("Test.C1Dep", c1Dep, ResourceState::CopyDest,
                                                           TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);

    m_Cache.DeclarePostTracePasses(*m_Frame, bA, postA);
    m_Frame->Execute();
    m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
    m_Device->WaitForIdle();

    const CacheReadback rbA = ReadbackCache(bA);
    ColorLinear centerP(0.0f, 0.0f, 0.0f, 0.0f);
    ColorLinear featherP(0.0f, 0.0f, 0.0f, 0.0f);
    ColorLinear outerP(0.0f, 0.0f, 0.0f, 0.0f);
    bool foundCenter = false;
    bool foundFeather = false;
    bool foundOuter = false;
    for (uint32_t s = 0u; s < 1024u; ++s)
    {
        if (rbA.Check[s] == kEmptySlot || rbA.Check[s] == kTombstoneSlot)
            continue;
        const DecodedCell dc = DecodeCellFromBuffers(s, 1024u, rbA.Check, rbA.Payload);
        if (dc.SectorOffset.x == 0 && std::fabs(dc.LocalInSector.x - 0.125f) < 0.05f)
        {
            centerP = dc.ProbeTermP;
            foundCenter = true;
        }
        else if (dc.SectorOffset.x == 0 && std::fabs(dc.LocalInSector.x - 1.850f) < 0.05f)
        {
            featherP = dc.ProbeTermP;
            foundFeather = true;
        }
        else if (dc.SectorOffset.x == 0 && std::fabs(dc.LocalInSector.x - 3.625f) < 0.05f)
        {
            outerP = dc.ProbeTermP;
            foundOuter = true;
        }
    }
    ASSERT_TRUE(foundCenter && foundFeather && foundOuter);
    RecordProperty("centerP_R", std::to_string(centerP.r));
    RecordProperty("centerP_G", std::to_string(centerP.g));
    RecordProperty("featherP_R", std::to_string(featherP.r));
    RecordProperty("featherP_G", std::to_string(featherP.g));
    RecordProperty("outerP_R", std::to_string(outerP.r));
    RecordProperty("outerP_G", std::to_string(outerP.g));

    EXPECT_NEAR(centerP.r, 0.0f, 0.05f) << "Center of C1 must sample C1 only (no C0 red)";
    EXPECT_NEAR(centerP.g, 8.0f, 0.25f) << "Center of C1 must match C1 green (8.0)";
    EXPECT_NEAR(featherP.r, 0.5f, 0.10f) << "Midpoint of C1 0.15 feather band must blend 50% C0 red";
    EXPECT_NEAR(featherP.g, 4.0f, 0.25f) << "Midpoint of C1 0.15 feather band must blend 50% C1 green";
    EXPECT_NEAR(outerP.r, 1.0f, 0.05f) << "Outside C1 must sample C0 red (1.0)";
    EXPECT_NEAR(outerP.g, 0.0f, 0.05f) << "Outside C1 must have no C1 green";

    // Part B: DDGIParams.uParams1.y (ChebyshevStrength) controls occluded-probe visibility weighting.
    GIWorldRadianceCache::PreTraceInputs preB = preA;
    preB.WorldId = 230u;
    const std::array<GIWorldRadianceCache::CacheRequestGPU, 1> reqsB = {
        MakePrebakedRequest(Vector3(1.125f, 0.0f, 0.0f), Vector3(0.0f, 1.0f, 0.0f), diff, noEmit),
    };
    InjectRequestsAndIngest(reqsB, preB);

    const auto runChebyshevFrame = [&](float chebyshevStrength) -> float
    {
        m_Frame->BeginFrame(++m_RgFrameSeq);
        UploadTestProbeAtlases(c0Irr, c0Dep, 10.0f);
        const GIWorldRadianceCache::FrameBindings b = m_Cache.DeclarePreTracePasses(*m_Frame, preB);
        GIWorldRadianceCache::PostTraceInputs post = MakeScenePostInputs(traceScene, sceneAS);

        auto dpUp = m_Frame->AllocUpload<TestDdgiParamsGPU>();
        TestDdgiParamsGPU dp{};
        dp.GridMinWS = Vector4(0.0f, 0.0f, -1.0f, 6.0f);
        dp.GridSizeWS = Vector4(2.0f, 2.0f, 2.0f, 1.0f);
        dp.ProbeCount[0] = 2;
        dp.ProbeCount[1] = 1;
        dp.ProbeCount[2] = 1;
        dp.ProbeCount[3] = 2;
        dp.Params0 = Vector4(2.0f, 1.0f, 0.97f, 1.0f);
        dp.Params1 = Vector4(100.0f, chebyshevStrength, 0.0f, 1.0f);
        *dpUp.Ptr = dp;

        auto stateUp = m_Frame->AllocUpload(sizeof(Vector4) * 2u, 256u);
        auto* sp = static_cast<Vector4*>(stateUp.Ptr);
        sp[0] = Vector4(0.0f, 0.0f, 0.0f, 1.0f);
        sp[1] = Vector4(0.0f, 0.0f, 0.0f, 1.0f);

        post.DdgiParamsBuffer = dpUp.Buffer;
        post.DdgiParamsOffset = dpUp.Offset;
        post.DdgiParamsBytes = sizeof(TestDdgiParamsGPU);
        post.ProbeStateBuffer = stateUp.Buffer;
        post.ProbeStateOffset = stateUp.Offset;
        post.ProbeStateBytes = sizeof(Vector4) * 2u;
        post.PrevIrradianceAtlas = c0Irr;
        post.PrevDepthAtlas = c0Dep;
        post.AtlasSampler = sampler;
        post.PrevIrradianceRG = m_Frame->ImportExternalTexture("Test.ProbeIrr", c0Irr, ResourceState::CopyDest,
                                                               TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);
        post.PrevDepthRG = m_Frame->ImportExternalTexture("Test.ProbeDep", c0Dep, ResourceState::CopyDest,
                                                          TextureFormat::R16G16B16A16_FLOAT, 1u, 1u);

        m_Cache.DeclarePostTracePasses(*m_Frame, b, post);
        m_Frame->Execute();
        m_Cache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();

        const CacheReadback rb = ReadbackCache(b);
        for (uint32_t s = 0u; s < 1024u; ++s)
        {
            if (rb.Check[s] != kEmptySlot && rb.Check[s] != kTombstoneSlot)
                return DecodeCellFromBuffers(s, 1024u, rb.Check, rb.Payload).ProbeTermP.r;
        }
        return -1.0f;
    };

    const float cheb0P = runChebyshevFrame(0.0f);
    const float cheb1P = runChebyshevFrame(1.0f);
    RecordProperty("cheb0P", std::to_string(cheb0P));
    RecordProperty("cheb1P", std::to_string(cheb1P));
    EXPECT_GT(cheb0P, 3.5f) << "chebyshevStrength=0.0 must not suppress occluded bright probe";
    EXPECT_LT(cheb1P, 1.0f) << "chebyshevStrength=1.0 must strongly suppress occluded bright probe";
    EXPECT_GT(cheb0P, cheb1P * 4.0f)
        << "DDGIParams.uParams1.y must control occluded-probe visibility weighting in GI.CacheShade";
}

// ============================================================================
// GPU Test: Production DDGIProbeFeature C1 Fine-Cascade Handoff to GI.CacheShade
// ============================================================================

TEST_F(GIWorldRadianceCacheGpuTest, ProductionDDGIProbeFeatureHandsFineCascadeToCacheShade)
{
    struct ScopedRestoreCacheEnabled
    {
        bool Previous = GIWorldRadianceCache::IsEnabled();
        ~ScopedRestoreCacheEnabled() { GIWorldRadianceCache::SetEnabled(Previous); }
    } restoreEnabled;
    GIWorldRadianceCache::SetEnabled(true);

    SceneAccelerationStructureService* sceneAS = m_Services->EnsureSceneAccelerationStructureService();
    ASSERT_NE(sceneAS, nullptr);
    ASSERT_TRUE(m_Services->EnsureFeature<ImageBasedLightingFeature>().Initialize(m_Device.get()));

    Material* floorMat =
        m_Services->Materials().RegisterMaterialFromDocument(GUID::Generate(), MakeMaterialDoc("C1HandoffFloor"));
    ASSERT_NE(floorMat, nullptr);
    MeshGPURegistry& meshes = m_Services->GetMeshGPURegistry();
    const uint32_t floorIdx =
        meshes.Find(meshes.RegisterSubmesh({GUID::Generate(), 0}, MakeHorizontalQuadMesh(8.0f, 8.0f), true))
            ->gpuMeshIndex;
    GPUScene& scene = *m_Services->GetGPUScene();
    scene.AddInstance(
        MakeSceneInstance(floorIdx, floorMat->GetGpuSceneMaterialIndex(), Vector3(0.0f, 0.0f, 0.0f), 12.0f));

    DDGIProbeFeature feature;
    ASSERT_TRUE(feature.Initialize(m_Device.get(), sceneAS, &scene, &meshes, &m_Services->Materials()));

    DDGIVolumeDesc volume{};
    volume.Enabled = true;
    volume.WorldId = 231u;
    volume.GridMinWS = Vector3(-1.0f, 0.5f, -1.0f);
    volume.GridSizeWS = Vector3(2.0f, 2.0f, 2.0f);
    volume.ProbesLongAxis = 2;
    volume.RaysPerProbe = 64;
    volume.ProbePlacement = Components::DDGIProbePlacement::Grid;
    volume.ClassifyStrength = 0.0f;
    volume.EnableFineCascade = true;
    volume.ContinuousSolve = true;
    feature.SetActiveVolume(volume);

    auto& lightGrid = m_Services->EnsureFeature<GIWorldLightGrid>();
    ASSERT_TRUE(lightGrid.Initialize(m_Device.get()));
    GIWorldLightGridTestAccess::SetTier(lightGrid, GIWorldLightGrid::Tier::T3);

    auto& radianceCache = m_Services->EnsureFeature<GIWorldRadianceCache>();
    ASSERT_TRUE(radianceCache.Initialize(m_Device.get()));
    GIWorldRadianceCacheTestAccess::SetCustomConfig(
        radianceCache, GIWorldRadianceCache::TierConfig{2048u, 512u, 256u, 512u, 64u, 0.25f});

    struct CacheShadeReads
    {
        bool SawShadePass = false;
        bool ReadC0ProbeState = false;
        bool ReadC0Irradiance = false;
        bool ReadC0Depth = false;
        bool ReadC1ProbeState = false;
        bool ReadC1Irradiance = false;
        bool ReadC1Depth = false;
    };

    uint32_t writePoolFrame = 0u;
    const auto tickOnce = [&]() -> CacheShadeReads
    {
        CacheShadeReads out{};
        m_Services->BeginWorldDrawFrame();
        m_Services->GetPerFrameWritePool().BeginFrame(writePoolFrame++);
        m_Services->Materials().FinalizeFrameBuffers();
        scene.FlushGPUBuffers();
        m_Services->FinalizeWorldLights(volume.WorldId);
        sceneAS->BeginFrame();
        m_Frame->BeginFrame(++m_RgFrameSeq);
        feature.DeclareProbePasses(*m_Frame, *m_Services, 1.0f / 60.0f, sceneAS->BlasBecameReadyThisFrame());

        const RG::RGGraph& graph = m_Frame->Graph();
        for (uint32_t pi = 0u; pi < graph.PassCount(); ++pi)
        {
            const auto passId = static_cast<RG::RGPassId>(pi);
            if (std::strcmp(graph.PassName(passId), "GI.CacheShade") != 0)
                continue;
            out.SawShadePass = true;
            for (const RG::RGAccessRecord& access : graph.Accesses())
            {
                if (access.Pass != passId || RG::IsWrite(access.Access))
                    continue;
                const char* resName = graph.ResourceName(access.Resource);
                if (!resName)
                    continue;
                if (std::strcmp(resName, "DDGI.C0.ProbeState") == 0)
                    out.ReadC0ProbeState = true;
                else if (std::strcmp(resName, "DDGI.C0.IrradianceAtlas") == 0)
                    out.ReadC0Irradiance = true;
                else if (std::strcmp(resName, "DDGI.C0.DepthAtlas") == 0)
                    out.ReadC0Depth = true;
                else if (std::strcmp(resName, "DDGI.C1.ProbeState") == 0)
                    out.ReadC1ProbeState = true;
                else if (std::strcmp(resName, "DDGI.C1.IrradianceAtlas") == 0)
                    out.ReadC1Irradiance = true;
                else if (std::strcmp(resName, "DDGI.C1.DepthAtlas") == 0)
                    out.ReadC1Depth = true;
            }
        }

        m_Frame->Execute();
        radianceCache.OnFrameSubmittedRG(*m_Frame, m_Frame->SubmissionToken());
        m_Device->WaitForIdle();
        return out;
    };

    // Warm up TLAS and upload both C0 and C1 probe atlases so DDGIProbeFeature hands C1 to GI.CacheShade.
    CacheShadeReads withC1{};
    for (uint32_t f = 0u; f < 4u; ++f)
        withC1 = tickOnce();

    EXPECT_TRUE(withC1.SawShadePass) << "GI.CacheShade must be declared when GIWorldRadianceCache is active";
    EXPECT_TRUE(withC1.ReadC0ProbeState) << "GI.CacheShade must read DDGI.C0.ProbeState";
    EXPECT_TRUE(withC1.ReadC0Irradiance) << "GI.CacheShade must read DDGI.C0.IrradianceAtlas";
    EXPECT_TRUE(withC1.ReadC0Depth) << "GI.CacheShade must read DDGI.C0.DepthAtlas";
    EXPECT_TRUE(withC1.ReadC1ProbeState)
        << "DDGIProbeFeature must hand DDGI.C1.ProbeState to GI.CacheShade when EnableFineCascade is true";
    EXPECT_TRUE(withC1.ReadC1Irradiance)
        << "DDGIProbeFeature must hand DDGI.C1.IrradianceAtlas to GI.CacheShade when EnableFineCascade is true";
    EXPECT_TRUE(withC1.ReadC1Depth)
        << "DDGIProbeFeature must hand DDGI.C1.DepthAtlas to GI.CacheShade when EnableFineCascade is true";

    // Control: disabling EnableFineCascade keeps C0 bound and drops all C1 reads from GI.CacheShade.
    volume.EnableFineCascade = false;
    feature.SetActiveVolume(volume);
    const CacheShadeReads withoutC1 = tickOnce();

    EXPECT_TRUE(withoutC1.SawShadePass);
    EXPECT_TRUE(withoutC1.ReadC0ProbeState);
    EXPECT_TRUE(withoutC1.ReadC0Irradiance);
    EXPECT_TRUE(withoutC1.ReadC0Depth);
    EXPECT_FALSE(withoutC1.ReadC1ProbeState)
        << "GI.CacheShade must not read DDGI.C1.ProbeState when EnableFineCascade is false";
    EXPECT_FALSE(withoutC1.ReadC1Irradiance)
        << "GI.CacheShade must not read DDGI.C1.IrradianceAtlas when EnableFineCascade is false";
    EXPECT_FALSE(withoutC1.ReadC1Depth)
        << "GI.CacheShade must not read DDGI.C1.DepthAtlas when EnableFineCascade is false";
}
