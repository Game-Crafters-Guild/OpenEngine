#include <gtest/gtest.h>

#include "CBTTerrain/CBTLayout.h"
#include "CBTTerrain/TerrainHorizonGrid.h"
#include "GlslShim.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Rect.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Core/RenderGraph/RGResourcePool.h"
#include "Rendering/Core/RenderGraph/RGTransientPool.h"
#include "Rendering/Core/RenderGraph/RGUploadRing.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Types/Color.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <numbers>
#include <string>
#include <vector>

namespace
{
using GameEngine::ColorLinear;
using GameEngine::CBTTerrain::BuildTerrainHorizonGPUParams;
using GameEngine::CBTTerrain::CommitTerrainHorizonPlan;
using GameEngine::CBTTerrain::kCBTPageFadeOffsetWords;
using GameEngine::CBTTerrain::kCBTPageHeaderWords;
using GameEngine::CBTTerrain::kTerrainHorizonArrayLayers;
using GameEngine::CBTTerrain::kTerrainHorizonBaseTexelSize;
using GameEngine::CBTTerrain::kTerrainHorizonDefaultDirs;
using GameEngine::CBTTerrain::kTerrainHorizonExactBytes;
using GameEngine::CBTTerrain::kTerrainHorizonLayersPerLevel;
using GameEngine::CBTTerrain::kTerrainHorizonLevels;
using GameEngine::CBTTerrain::kTerrainHorizonMinDist;
using GameEngine::CBTTerrain::kTerrainHorizonResolution;
using GameEngine::CBTTerrain::kTerrainHorizonResMask;
using GameEngine::CBTTerrain::PlanarTerrainBounds;
using GameEngine::CBTTerrain::PlanTerrainHorizonUpdate;
using GameEngine::CBTTerrain::TerrainHorizonBakeTask;
using GameEngine::CBTTerrain::TerrainHorizonDirection;
using GameEngine::CBTTerrain::TerrainHorizonDirectionInfo;
using GameEngine::CBTTerrain::TerrainHorizonGPUParams;
using GameEngine::CBTTerrain::TerrainHorizonLevelState;
using GameEngine::CBTTerrain::TerrainHorizonLevelTexelSize;
using GameEngine::CBTTerrain::TerrainHorizonTextureBytes;
using GameEngine::CBTTerrain::TerrainHorizonUpdatePlan;
using GameEngine::Mathematics::Rect;
using GameEngine::Mathematics::ToRadians;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::Vector4;
using GameEngine::Mathematics::WorldPosition;

constexpr float kNoCasterHeight = -1.0e20f;
constexpr uint32_t kApronSampleCount = 128u;
constexpr uint32_t kTotalLineSamples = kTerrainHorizonResolution + kApronSampleCount;

struct HeightField
{
    uint32_t Cells = 0u;
    float Size = 0.0f;
    std::vector<float> Heights;

    float At(uint32_t i, uint32_t j) const { return Heights[static_cast<size_t>(j) * (Cells + 1u) + i]; }

    float Sample(float x, float z) const
    {
        const float lx = GameEngine::Math::Clamp01(x / Size) * static_cast<float>(Cells);
        const float lz = GameEngine::Math::Clamp01(z / Size) * static_cast<float>(Cells);
        const uint32_t i = std::min(static_cast<uint32_t>(lx), Cells - 1u);
        const uint32_t j = std::min(static_cast<uint32_t>(lz), Cells - 1u);
        const float fx = lx - static_cast<float>(i);
        const float fz = lz - static_cast<float>(j);
        const float a = GameEngine::Math::Lerp(At(i, j), At(i + 1u, j), fx);
        const float b = GameEngine::Math::Lerp(At(i, j + 1u), At(i + 1u, j + 1u), fx);
        return GameEngine::Math::Lerp(a, b, fz);
    }

    Vector3 Normal(float x, float z) const
    {
        const float eps = Size / static_cast<float>(Cells);
        const float hx = Sample(std::min(x + eps, Size), z) - Sample(std::max(x - eps, 0.0f), z);
        const float hz = Sample(x, std::min(z + eps, Size)) - Sample(x, std::max(z - eps, 0.0f));
        const float dx = std::min(x + eps, Size) - std::max(x - eps, 0.0f);
        const float dz = std::min(z + eps, Size) - std::max(z - eps, 0.0f);
        const float sx = dx > 0.0f ? (hx / dx) : 0.0f;
        const float sz = dz > 0.0f ? (hz / dz) : 0.0f;
        const float invLen = 1.0f / std::sqrt(sx * sx + 1.0f + sz * sz);
        return {-sx * invLen, invLen, -sz * invLen};
    }
};

HeightField MakeField(uint32_t cells, float size, const std::function<float(float, float)>& fn)
{
    HeightField f;
    f.Cells = cells;
    f.Size = size;
    f.Heights.resize(static_cast<size_t>(cells + 1u) * (cells + 1u));
    const float cell = size / static_cast<float>(cells);
    for (uint32_t j = 0u; j <= cells; ++j)
        for (uint32_t i = 0u; i <= cells; ++i)
            f.Heights[static_cast<size_t>(j) * (cells + 1u) + i] =
                fn(static_cast<float>(i) * cell, static_cast<float>(j) * cell);
    return f;
}

struct PackedHorizonArray
{
    uint32_t Resolution = kTerrainHorizonResolution;
    uint32_t Layers = kTerrainHorizonArrayLayers;
    std::vector<uint32_t> Words;

    void Allocate(uint32_t res, uint32_t layers)
    {
        Resolution = res;
        Layers = layers;
        Words.assign(static_cast<size_t>(layers) * res * res, 0u);
    }

    uint32_t Fetch(int tx, int tz, int layer) const
    {
        if (layer < 0 || static_cast<uint32_t>(layer) >= Layers)
            return 0u;
        const uint32_t x = static_cast<uint32_t>(tx) & (Resolution - 1u);
        const uint32_t z = static_cast<uint32_t>(tz) & (Resolution - 1u);
        return Words[(static_cast<size_t>(layer) * Resolution + z) * Resolution + x];
    }

    void Store(uint32_t tx, uint32_t tz, uint32_t layer, uint32_t word)
    {
        Words[(static_cast<size_t>(layer) * Resolution + tz) * Resolution + tx] = word;
    }
};

const PackedHorizonArray* s_PackedHorizon = nullptr;

namespace Shader
{
using GameEngine::GlslShim::abs;
using GameEngine::GlslShim::acos;
using GameEngine::GlslShim::clamp;
using GameEngine::GlslShim::cos;
using GameEngine::GlslShim::exp2;
using GameEngine::GlslShim::floor;
using GameEngine::GlslShim::log2;
using GameEngine::GlslShim::max;
using GameEngine::GlslShim::min;
using GameEngine::GlslShim::mix;
using GameEngine::GlslShim::sin;
using GameEngine::GlslShim::smoothstep;
using GameEngine::GlslShim::sqrt;
using GameEngine::GlslShim::uint;
using GameEngine::GlslShim::vec2;
using GameEngine::GlslShim::vec3;

uint GE_TerrainHorizonFetchWord(int tx, int tz, int layer)
{
    return s_PackedHorizon ? s_PackedHorizon->Fetch(tx, tz, layer) : 0u;
}

#include "TerrainSkyVisibilityExtracted.h"
} // namespace Shader

// Verify compile-time GE_TERRAIN_HORIZON_DIRS = 16 configurability on the exact same extracted shader block.
namespace Shader16
{
using GameEngine::GlslShim::abs;
using GameEngine::GlslShim::acos;
using GameEngine::GlslShim::clamp;
using GameEngine::GlslShim::cos;
using GameEngine::GlslShim::exp2;
using GameEngine::GlslShim::floor;
using GameEngine::GlslShim::log2;
using GameEngine::GlslShim::max;
using GameEngine::GlslShim::min;
using GameEngine::GlslShim::mix;
using GameEngine::GlslShim::sin;
using GameEngine::GlslShim::smoothstep;
using GameEngine::GlslShim::sqrt;
using GameEngine::GlslShim::uint;
using GameEngine::GlslShim::vec2;
using GameEngine::GlslShim::vec3;

uint GE_TerrainHorizonFetchWord(int tx, int tz, int layer)
{
    return s_PackedHorizon ? s_PackedHorizon->Fetch(tx, tz, layer) : 0u;
}

#undef GE_TERRAIN_HORIZON_DIRS
#define GE_TERRAIN_HORIZON_DIRS 16
#include "TerrainSkyVisibilityExtracted.h"
#undef GE_TERRAIN_HORIZON_DIRS
} // namespace Shader16

int HorizonSampleStepOffset(uint32_t idx)
{
    if (idx < 576u)
        return static_cast<int>(idx);
    const int k = static_cast<int>(idx - 576u);
    return 576 + 2 * k + 2 * k * k;
}

float SampleFieldCasterAt(const HeightField& field, const TerrainHorizonBakeTask& task, int cellX, int cellZ)
{
    const float px = task.TerrainLocalOriginX + (static_cast<float>(cellX) + 0.5f) * task.TexelSize;
    const float pz = task.TerrainLocalOriginZ + (static_cast<float>(cellZ) + 0.5f) * task.TexelSize;
    if (px < 0.0f || px > field.Size || pz < 0.0f || pz > field.Size)
        return kNoCasterHeight;
    return field.Sample(px, pz);
}

float SampleFieldCasterAndGround(const HeightField& field, const TerrainHorizonBakeTask& task, int cellX, int cellZ,
                                 float& outGround)
{
    const float caster = SampleFieldCasterAt(field, task, cellX, cellZ);
    outGround = caster > kNoCasterHeight * 0.5f ? caster : 0.0f;
    return caster;
}

// CPU twin of terrain_sky_visibility_bake.comp: exact scan over all 640 samples (512 interior + 128 quadratic apron).
void BakeHorizonCpu(const HeightField& field, const TerrainHorizonBakeTask& task, PackedHorizonArray& out)
{
    const TerrainHorizonDirection dir = TerrainHorizonDirectionInfo(task.DirIndex);
    const uint32_t res = out.Resolution;
    const uint32_t mask = res - 1u;
    const uint32_t layer = task.Level * kTerrainHorizonLayersPerLevel + (task.DirIndex >> 1u);
    const float stepDist = task.TexelSize * dir.StepScale;

    std::array<float, kTotalLineSamples> casterH{};
    std::array<float, kTerrainHorizonResolution> groundH{};
    std::array<float, kTotalLineSamples> suffixMax{};

    for (uint32_t lineIdx = 0u; lineIdx < task.LineCount; ++lineIdx)
    {
        int startX = 0;
        int startZ = 0;
        uint32_t outCount = res;
        if (dir.StepX == 0 || dir.StepZ == 0)
        {
            if (dir.StepX != 0)
            {
                startX = dir.StepX > 0 ? 0 : static_cast<int>(res - 1u);
                startZ = static_cast<int>(lineIdx);
            }
            else
            {
                startX = static_cast<int>(lineIdx);
                startZ = dir.StepZ > 0 ? 0 : static_cast<int>(res - 1u);
            }
        }
        else
        {
            const int xEdge = dir.StepX > 0 ? 0 : static_cast<int>(res - 1u);
            const int zEdge = dir.StepZ > 0 ? 0 : static_cast<int>(res - 1u);
            const int signedLine = static_cast<int>(lineIdx) - static_cast<int>(res - 1u);
            if (signedLine >= 0)
            {
                startX = xEdge + dir.StepX * signedLine;
                startZ = zEdge;
                outCount = res - static_cast<uint32_t>(signedLine);
            }
            else
            {
                startX = xEdge;
                startZ = zEdge + dir.StepZ * (-signedLine);
                outCount = static_cast<uint32_t>(static_cast<int>(res) + signedLine);
            }
        }

        for (uint32_t i = 0u; i < res; ++i)
        {
            casterH[i] = SampleFieldCasterAndGround(field, task, startX + static_cast<int>(i) * dir.StepX,
                                                    startZ + static_cast<int>(i) * dir.StepZ, groundH[i]);
        }
        for (uint32_t m = res; m < kTotalLineSamples; ++m)
        {
            const int s = HorizonSampleStepOffset(m);
            casterH[m] = SampleFieldCasterAt(field, task, startX + s * dir.StepX, startZ + s * dir.StepZ);
        }

        suffixMax[kTotalLineSamples - 1u] = casterH[kTotalLineSamples - 1u];
        for (int s = static_cast<int>(kTotalLineSamples) - 2; s >= 0; --s)
        {
            suffixMax[static_cast<size_t>(s)] =
                std::max(casterH[static_cast<size_t>(s)], suffixMax[static_cast<size_t>(s) + 1u]);
        }

        for (uint32_t i = 0u; i < outCount; ++i)
        {
            float bestTan = 0.0f;
            float bestDist = kTerrainHorizonMinDist;
            const float posI = static_cast<float>(i);
            for (uint32_t j = i + 1u; j < kTotalLineSamples; ++j)
            {
                const float d = (static_cast<float>(HorizonSampleStepOffset(j)) - posI) * stepDist;
                if (suffixMax[j] - groundH[i] <= bestTan * d)
                    break;
                if (casterH[j] <= kNoCasterHeight * 0.5f)
                    continue;
                const float slope = (casterH[j] - groundH[i]) / d;
                if (slope > bestTan)
                {
                    bestTan = slope;
                    bestDist = d;
                }
            }
            const float sinTheta = bestTan > 0.0f ? (bestTan / std::sqrt(1.0f + bestTan * bestTan)) : 0.0f;
            const uint32_t packed16 = Shader::GE_TerrainHorizonPack16(sinTheta, bestDist);
            const uint32_t tx =
                (task.StorageOriginX + static_cast<uint32_t>(startX + static_cast<int>(i) * dir.StepX)) & mask;
            const uint32_t tz =
                (task.StorageOriginZ + static_cast<uint32_t>(startZ + static_cast<int>(i) * dir.StepZ)) & mask;
            const uint32_t prev = out.Fetch(static_cast<int>(tx), static_cast<int>(tz), static_cast<int>(layer));
            out.Store(tx, tz, layer, Shader::GE_TerrainHorizonUpdateWord(prev, task.DirIndex, packed16));
        }
    }
}

Shader::GE_TerrainHorizonLevel FillShaderLevel(const TerrainHorizonLevelState& state, uint32_t lv, float baseTexelSize)
{
    const float ts = TerrainHorizonLevelTexelSize(lv, baseTexelSize);
    Shader::GE_TerrainHorizonLevel out{};
    out.OriginX = static_cast<float>(static_cast<double>(state.OriginX) * static_cast<double>(ts));
    out.OriginZ = static_cast<float>(static_cast<double>(state.OriginZ) * static_cast<double>(ts));
    out.TexelSize = ts;
    out.InvTexelSize = 1.0f / ts;
    out.StorageOriginX = static_cast<int>(static_cast<uint64_t>(state.OriginX) & kTerrainHorizonResMask);
    out.StorageOriginZ = static_cast<int>(static_cast<uint64_t>(state.OriginZ) & kTerrainHorizonResMask);
    out.Resolution = static_cast<int>(kTerrainHorizonResolution);
    out.ValidDirectionMask = state.ValidDirectionMask;
    return out;
}

Shader::GE_TerrainHorizonGrid MakeShaderGrid(const std::array<TerrainHorizonLevelState, kTerrainHorizonLevels>& states,
                                             float baseTexelSize)
{
    Shader::GE_TerrainHorizonGrid g{};
    g.LevelCount = static_cast<int>(kTerrainHorizonLevels);
    g.Level0 = FillShaderLevel(states[0], 0u, baseTexelSize);
    g.Level1 = FillShaderLevel(states[1], 1u, baseTexelSize);
    g.Level2 = FillShaderLevel(states[2], 2u, baseTexelSize);
    return g;
}

// Independent numerical elevation quadrature over theta in [asin(sinH), pi/2] (zero shader calls).
double IndependentSliceQuadrature(double sinHorizon, double ny, double nh, uint32_t elevSteps)
{
    const double clampedSin = std::clamp(sinHorizon, 0.0, 1.0);
    if (clampedSin >= 1.0)
        return 0.0;
    const double thetaMin = std::asin(clampedSin);
    const double thetaMax = 0.5 * std::numbers::pi;
    const double dTheta = (thetaMax - thetaMin) / static_cast<double>(elevSteps);
    double sum = 0.0;
    for (uint32_t e = 0u; e < elevSteps; ++e)
    {
        const double theta = thetaMin + (static_cast<double>(e) + 0.5) * dTheta;
        const double cosT = std::cos(theta);
        const double sinT = std::sin(theta);
        const double ndotw = ny * sinT + nh * cosT;
        if (ndotw > 0.0)
            sum += ndotw * cosT;
    }
    return sum * dTheta;
}

// Ground-truth cosine-weighted sky visibility: dense 128-azimuth x 512-step march + independent quadrature.
float DenseCpuMarchSkyVisibility(const HeightField& field, float x, float z, float heightAboveGround,
                                 const Vector3& normal)
{
    constexpr uint32_t kDirs = 128u;
    constexpr uint32_t kSteps = 512u;
    constexpr uint32_t kElevSteps = 64u;
    constexpr double kTwoPi = 2.0 * std::numbers::pi;
    const float receiverY = field.Sample(x, z) + std::max(heightAboveGround, 0.0f);
    const float maxDist = field.Size * 1.42f;
    const float stepDist = maxDist / static_cast<float>(kSteps);

    double integralSum = 0.0;
    for (uint32_t d = 0u; d < kDirs; ++d)
    {
        const double phi = (static_cast<double>(d) + 0.5) * (kTwoPi / static_cast<double>(kDirs));
        const float dx = static_cast<float>(std::cos(phi));
        const float dz = static_cast<float>(std::sin(phi));
        float maxTan = 0.0f;
        for (uint32_t s = 1u; s <= kSteps; ++s)
        {
            const float dist = static_cast<float>(s) * stepDist;
            const float px = x + dx * dist;
            const float pz = z + dz * dist;
            if (px < 0.0f || px > field.Size || pz < 0.0f || pz > field.Size)
                break;
            const float h = field.Sample(px, pz);
            const float slope = (h - receiverY) / dist;
            if (slope > maxTan)
                maxTan = slope;
        }
        const double sinH = maxTan > 0.0f ? (static_cast<double>(maxTan) / std::sqrt(1.0 + static_cast<double>(maxTan) * maxTan)) : 0.0;
        const double nh = static_cast<double>(normal.x) * static_cast<double>(dx) +
                          static_cast<double>(normal.z) * static_cast<double>(dz);
        integralSum += IndependentSliceQuadrature(sinH, static_cast<double>(normal.y), nh, kElevSteps);
    }
    return GameEngine::Math::Clamp01(static_cast<float>(2.0 * integralSum / static_cast<double>(kDirs)));
}

float SteepCanyonHeight(float x, float z)
{
    const float across = std::fabs((x - 128.0f) * 0.8f - (z - 128.0f) * 0.6f);
    const float wall = GameEngine::Math::Clamp01((across - 12.0f) / 38.0f);
    const float ridge = 62.0f * wall * wall * (3.0f - 2.0f * wall);
    const float undulation = 6.0f * std::sin(x * 0.05f) * std::cos(z * 0.04f);
    return std::max(0.0f, ridge + undulation);
}

float CraterHeight(float x, float z)
{
    const float r = std::sqrt((x - 128.0f) * (x - 128.0f) + (z - 128.0f) * (z - 128.0f));
    const float rim = 54.0f * std::exp(-0.5f * (r - 56.0f) * (r - 56.0f) / (18.0f * 18.0f));
    const float floorDip = r < 45.0f ? 2.0f * (r / 45.0f) : 0.0f;
    return rim + floorDip;
}

float TwinRidgesHeight(float x, float z)
{
    const float r1 = 55.0f * std::exp(-0.5f * (x - 76.0f) * (x - 76.0f) / (20.0f * 20.0f));
    const float r2 = 48.0f * std::exp(-0.5f * (x - 180.0f) * (x - 180.0f) / (22.0f * 22.0f));
    const float saddle = 14.0f * std::exp(-0.5f * (z - 128.0f) * (z - 128.0f) / (35.0f * 35.0f));
    return r1 + r2 + saddle * 0.35f;
}

float SteepConeHeight(float x, float z)
{
    const float r = std::sqrt((x - 128.0f) * (x - 128.0f) + (z - 128.0f) * (z - 128.0f));
    return std::max(0.0f, 70.0f * (1.0f - r / 72.0f));
}

float ConvexParabolaHeight(float x, float z)
{
    const float nx = GameEngine::Math::Clamp01(x / 256.0f);
    const float nz = GameEngine::Math::Clamp01(z / 256.0f);
    return 80.0f * (nx * nx + 0.35f * nz * nz);
}

float DistantMountainHeight(float x, float /*z*/)
{
    const float dx = x - 5200.0f;
    return 2400.0f * std::exp(-0.5f * dx * dx / (450.0f * 450.0f));
}

HeightField MakeSteepCanyon() { return MakeField(256u, 256.0f, SteepCanyonHeight); }
HeightField MakeCrater() { return MakeField(256u, 256.0f, CraterHeight); }
HeightField MakeTwinRidges() { return MakeField(256u, 256.0f, TwinRidgesHeight); }
HeightField MakeSteepCone() { return MakeField(256u, 256.0f, SteepConeHeight); }
HeightField MakeConvexParabola() { return MakeField(256u, 256.0f, ConvexParabolaHeight); }
HeightField MakeDistantMountainField() { return MakeField(256u, 10000.0f, DistantMountainHeight); }

struct BakeParamsGpu
{
    Vector4 OriginAndTexel{};
    Vector4 TerrainExtent{};
    int32_t StorageOriginX = 0;
    int32_t StorageOriginZ = 0;
    int32_t Level = 0;
    int32_t DirIndex = 0;
    int32_t StepX = 0;
    int32_t StepZ = 0;
    int32_t LineCount = 0;
    int32_t Pad0 = 0;
};
static_assert(sizeof(BakeParamsGpu) == 64u);

struct LoadedComputeKernel
{
    GameEngine::Rendering::ShaderMeta Meta{};
    GameEngine::Rendering::DescriptorSetLayoutDesc Set0Layout{};
    GameEngine::Rendering::PipelineHandle Pipeline{};
};

bool LoadTestKernel(GameEngine::Rendering::IDevice& device, const char* pkgName, LoadedComputeKernel& out)
{
    using namespace GameEngine::Rendering;
    const std::filesystem::path pkgPath =
        std::filesystem::path(CBT_SHADER_OUTPUT_DIR) / (std::string(pkgName) + ".shaderpkg");
    ShaderPackage pkg{};
    std::string loadErr;
    if (!LoadShaderPkgFile(pkgPath, device.PreferredShaderSource(), pkg, &loadErr))
        return false;
    auto csIt = pkg.stageBytes.find("cs");
    if (csIt == pkg.stageBytes.end() || csIt->second.empty())
        return false;
    out.Meta = std::move(pkg.meta);
    ComputePipelineDesc cpd{};
    cpd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(csIt->second));
    cpd.DebugName = pkgName;
    std::string metaErr;
    MaterialHelper::ApplyShaderMetaToComputeDesc(
        device, out.Meta, cpd, MaterialBuilder::MergeMode::Auto, {true, 128},
        [&out](uint32_t setIndex, DescriptorSetLayoutDesc& layout)
        {
            if (setIndex == 0u)
                out.Set0Layout = layout;
        },
        &metaErr);
    if (!metaErr.empty())
        return false;
    const ComputePipelineId pipeId = device.InternComputePipeline(std::move(cpd));
    if (!pipeId.IsValid())
        return false;
    out.Pipeline = device.GetOrCreateComputePipeline(pipeId);
    return out.Pipeline.IsValid();
}

GameEngine::Rendering::TextureHandle UploadHeightTextureR32F(GameEngine::Rendering::IDevice& device, uint32_t side,
                                                             const std::vector<float>& values, const char* debugName)
{
    using namespace GameEngine::Rendering;
    TextureDesc hDesc{};
    hDesc.width = side;
    hDesc.height = side;
    hDesc.depth = 1u;
    hDesc.mipLevels = 1u;
    hDesc.arrayLayers = 1u;
    hDesc.sampleCount = 1u;
    hDesc.format = static_cast<uint32_t>(TextureFormat::R32_FLOAT);
    hDesc.usage = static_cast<uint32_t>(TextureUsage::ShaderResource | TextureUsage::TransferDst);
    hDesc.debugName = debugName;
    const TextureHandle tex = device.CreateTexture(hDesc);
    if (!tex.IsValid())
        return {};

    BufferDesc stageDesc{};
    stageDesc.size = values.size() * sizeof(float);
    stageDesc.usage = static_cast<uint32_t>(BufferUsage::TransferSrc);
    stageDesc.memoryUsage = BufferMemoryUsage::Upload;
    const BufferHandle stageBuf = device.CreateBuffer(stageDesc);
    if (!stageBuf.IsValid())
    {
        device.DestroyTexture(tex);
        return {};
    }
    device.UpdateBuffer(stageBuf, 0u, stageDesc.size, values.data());
    auto cl = device.CreateCommandList(IDevice::QueueType::Graphics);
    cl->Begin();
    cl->CopyBufferToTextureSubresource(stageBuf, tex, 0u, 0u, side, side, 0u, static_cast<size_t>(side) * sizeof(float),
                                       1u, 0u, 0u, 0u, ResourceState::Undefined);
    cl->Barrier(ResourceBarrier::CreateTextureBarrier(tex, ResourceState::CopyDest, ResourceState::ShaderResource));
    cl->End();
    std::vector<CommandList*> lists{cl.get()};
    device.ExecuteCommandLists(lists);
    device.WaitForIdle();
    device.DestroyBuffer(stageBuf);
    return tex;
}

template <class Fn>
struct ScopeGuard
{
    Fn OnExit;
    ~ScopeGuard() { OnExit(); }
};
template <class Fn>
ScopeGuard(Fn) -> ScopeGuard<Fn>;
} // namespace

TEST(TerrainSkyVisibility, ExactTwelveMiBAllocationAndBitPacking)
{
    EXPECT_EQ(TerrainHorizonTextureBytes(), kTerrainHorizonExactBytes);
    EXPECT_EQ(TerrainHorizonTextureBytes(), 12ull * 1024ull * 1024ull);
    EXPECT_EQ(kTerrainHorizonArrayLayers, 12u);
    EXPECT_EQ(kTerrainHorizonResolution, 512u);
    EXPECT_EQ(sizeof(TerrainHorizonGPUParams), 112u);
    EXPECT_FLOAT_EQ(TerrainHorizonLevelTexelSize(0u), 2.0f);
    EXPECT_FLOAT_EQ(TerrainHorizonLevelTexelSize(1u), 8.0f);
    EXPECT_FLOAT_EQ(TerrainHorizonLevelTexelSize(2u), 32.0f);

    const std::array<float, 6> sines = {0.0f, 0.05f, 0.25f, 0.5f, 0.866025f, 1.0f};
    const std::array<float, 6> dists = {0.5f, 2.0f, 15.0f, 128.0f, 2048.0f, 16384.0f};
    for (float s : sines)
    {
        for (float d : dists)
        {
            const uint32_t packed = Shader::GE_TerrainHorizonPack16(s, d);
            const Shader::vec2 unpacked = Shader::GE_TerrainHorizonUnpack16(packed);
            EXPECT_NEAR(unpacked.x, s, 0.001f);
            EXPECT_LE(std::fabs(unpacked.y - d) / d, 0.09f);
        }
    }

    // Verify 16-bit partner preservation in extracted GLSL.
    const uint32_t evenSample = Shader::GE_TerrainHorizonPack16(0.75f, 42.0f);
    const uint32_t oddSample = Shader::GE_TerrainHorizonPack16(0.25f, 310.0f);
    uint32_t word = Shader::GE_TerrainHorizonUpdateWord(0u, 0u, evenSample);
    EXPECT_EQ(Shader::GE_TerrainHorizonExtract16(word, 0u), evenSample);
    EXPECT_EQ(Shader::GE_TerrainHorizonExtract16(word, 1u), 0u);
    word = Shader::GE_TerrainHorizonUpdateWord(word, 1u, oddSample);
    EXPECT_EQ(Shader::GE_TerrainHorizonExtract16(word, 0u), evenSample);
    EXPECT_EQ(Shader::GE_TerrainHorizonExtract16(word, 1u), oddSample);
    EXPECT_EQ(Shader::GE_TerrainHorizonUpdateWord(word, 2u, Shader::GE_TerrainHorizonPack16(0.1f, 5.0f)) >> 16u,
              oddSample);
    EXPECT_EQ(Shader::GE_TerrainHorizonUpdateWord(word, 3u, Shader::GE_TerrainHorizonPack16(0.9f, 500.0f)) & 0xFFFFu,
              evenSample);

    // Verify K = 16 compiled cleanly and evaluates open sky = 1.0.
    PackedHorizonArray empty16;
    empty16.Allocate(kTerrainHorizonResolution, kTerrainHorizonLevels * 8u);
    s_PackedHorizon = &empty16;
    Shader16::GE_TerrainHorizonGrid g16{};
    g16.LevelCount = 3;
    g16.Level0 = {-512.0f, -512.0f, 2.0f, 0.5f, 0, 0, 512, 0xFFFFu};
    g16.Level1 = {-2048.0f, -2048.0f, 8.0f, 0.125f, 0, 0, 512, 0xFFFFu};
    g16.Level2 = {-8192.0f, -8192.0f, 32.0f, 1.0f / 32.0f, 0, 0, 512, 0xFFFFu};
    EXPECT_NEAR(Shader16::GE_TerrainSkyVisibility(g16, 0.0f, 0.0f, 0.0f, Shader16::vec3(0.0f, 1.0f, 0.0f)), 1.0f,
                1.0e-4f);
    s_PackedHorizon = nullptr;
}

TEST(TerrainSkyVisibility, SliceIntegralMatchesIndependentNumericalQuadrature)
{
    const std::array<double, 6> nys = {-0.8, -0.3, 0.0, 0.3, 0.7, 1.0};
    const std::array<double, 5> nhs = {-0.9, -0.4, 0.0, 0.4, 0.9};
    const std::array<double, 6> sins = {0.0, 0.15, 0.5, 0.85, 0.99, 1.0};

    size_t checked = 0u;
    for (double ny : nys)
    {
        for (double nh : nhs)
        {
            if (ny * ny + nh * nh > 1.0001)
                continue;
            for (double sh : sins)
            {
                const double ref = IndependentSliceQuadrature(sh, ny, nh, 256u);
                const float analytic = Shader::GE_TerrainHorizonSliceIntegral(
                    static_cast<float>(sh), static_cast<float>(ny), static_cast<float>(nh));
                EXPECT_NEAR(static_cast<double>(analytic), ref, 2.5e-4)
                    << "ny=" << ny << " nh=" << nh << " sinH=" << sh;
                if (sh >= 1.0)
                    EXPECT_FLOAT_EQ(analytic, 0.0f);
                ++checked;
            }
        }
    }
    EXPECT_GT(checked, 100u);

    // Downward-facing overhang (ny < 0) facing open sky still receives grazing upper-hemisphere light,
    // while facing straight down (ny = -1) receives 0.
    EXPECT_GT(Shader::GE_TerrainHorizonSliceIntegral(0.0f, -0.5f, 0.866025f), 0.15f);
    EXPECT_FLOAT_EQ(Shader::GE_TerrainHorizonSliceIntegral(0.0f, -1.0f, 0.0f), 0.0f);
}

TEST(TerrainSkyVisibility, ToroidalScrollRoundRobinCursorTeleportAndNonFiniteGuards)
{
    std::array<TerrainHorizonLevelState, kTerrainHorizonLevels> states{};
    PlanarTerrainBounds bounds{};
    bounds.TerrainX = -100000.0;
    bounds.TerrainZ = 250000.0;
    bounds.BaseY = 1200.0;
    bounds.SizeX = 4096.0f;
    bounds.SizeZ = 4096.0f;
    bounds.CasterSizeX = 4096.0f;
    bounds.CasterSizeZ = 4096.0f;
    bounds.HeightScale = 400.0f;

    const double anchorX = -98000.0;
    const double anchorZ = 252000.0;
    const Rect noEdit{};

    // Non-finite anchor coordinates are safely rejected without corrupting state.
    const double nanVal = std::numeric_limits<double>::quiet_NaN();
    const double infVal = std::numeric_limits<double>::infinity();
    const TerrainHorizonUpdatePlan nanPlan = PlanTerrainHorizonUpdate(states, nanVal, anchorZ, bounds, noEdit, true);
    const TerrainHorizonUpdatePlan infPlan = PlanTerrainHorizonUpdate(states, anchorX, infVal, bounds, noEdit, true);
    EXPECT_EQ(nanPlan.TaskCount, 0u);
    EXPECT_EQ(nanPlan.ClearLevelMask, 0u);
    EXPECT_EQ(infPlan.TaskCount, 0u);
    EXPECT_EQ(infPlan.ClearLevelMask, 0u);
    EXPECT_FALSE(states[0].Initialized);

    // Uncommitted plan keeps dirty bits, valid mask, and cursor untouched (abandoned frame safety).
    const TerrainHorizonUpdatePlan abandoned = PlanTerrainHorizonUpdate(states, anchorX, anchorZ, bounds, noEdit, true);
    ASSERT_EQ(abandoned.TaskCount, kTerrainHorizonLevels);
    EXPECT_EQ(abandoned.ClearLevelMask, 0x7u);
    EXPECT_EQ(states[0].DirtyDirMask, 0xFFu);
    EXPECT_EQ(states[0].ValidDirectionMask, 0u);
    EXPECT_EQ(states[0].NextDirCursor, 0u);

    // Round-robin cursor sweeps all 8 directions in order with zero frame-counter starvation.
    for (uint32_t step = 0u; step < kTerrainHorizonDefaultDirs; ++step)
    {
        const TerrainHorizonUpdatePlan plan =
            PlanTerrainHorizonUpdate(states, anchorX, anchorZ, bounds, noEdit, step == 0u);
        ASSERT_EQ(plan.TaskCount, kTerrainHorizonLevels) << "step " << step;
        EXPECT_EQ(plan.ClearLevelMask, step == 0u ? 0x7u : 0u);
        for (uint32_t lv = 0u; lv < kTerrainHorizonLevels; ++lv)
        {
            EXPECT_EQ(plan.Tasks[lv].Level, lv);
            EXPECT_EQ(plan.Tasks[lv].DirIndex, step);
            EXPECT_LT(plan.Tasks[lv].StorageOriginX, kTerrainHorizonResolution);
            EXPECT_LT(plan.Tasks[lv].StorageOriginZ, kTerrainHorizonResolution);
        }
        CommitTerrainHorizonPlan(states, plan);
        EXPECT_EQ(states[0].ValidDirectionMask, (1u << (step + 1u)) - 1u);
    }

    // At rest: 0 tasks and 0 clears (full idle elision).
    const TerrainHorizonUpdatePlan restPlan = PlanTerrainHorizonUpdate(states, anchorX, anchorZ, bounds, noEdit, false);
    EXPECT_EQ(restPlan.TaskCount, 0u);
    EXPECT_EQ(restPlan.ClearLevelMask, 0u);

    // Small 2.5 m move (< 10 texels) scrolls only L0 without clearing invalidated layers.
    for (uint32_t step = 0u; step < kTerrainHorizonDefaultDirs; ++step)
    {
        const TerrainHorizonUpdatePlan scrollPlan =
            PlanTerrainHorizonUpdate(states, anchorX + 2.5, anchorZ, bounds, noEdit, false);
        ASSERT_EQ(scrollPlan.TaskCount, 1u);
        EXPECT_EQ(scrollPlan.Tasks[0].Level, 0u);
        EXPECT_EQ(scrollPlan.ClearLevelMask, 0u);
        CommitTerrainHorizonPlan(states, scrollPlan);
    }
    const TerrainHorizonUpdatePlan afterScrollRest =
        PlanTerrainHorizonUpdate(states, anchorX + 2.5, anchorZ, bounds, noEdit, false);
    EXPECT_EQ(afterScrollRest.TaskCount, 0u);
    EXPECT_EQ(afterScrollRest.ClearLevelMask, 0u);

    // Cumulative multi-frame scroll: 8 frames of 5-texel L0 steps (10 m/frame) must trigger ClearLevelMask
    // once the target origin reaches 10 texels from any valid direction's stored origin.
    double walkX = anchorX + 2.5;
    uint32_t cumulativeClearMask = 0u;
    for (uint32_t frameStep = 0u; frameStep < kTerrainHorizonDefaultDirs; ++frameStep)
    {
        walkX += 5.0 * static_cast<double>(kTerrainHorizonBaseTexelSize);
        const TerrainHorizonUpdatePlan stepPlan =
            PlanTerrainHorizonUpdate(states, walkX, anchorZ, bounds, noEdit, false);
        cumulativeClearMask |= stepPlan.ClearLevelMask;
        ASSERT_GE(stepPlan.TaskCount, 1u);
        CommitTerrainHorizonPlan(states, stepPlan);
        // Every remaining valid direction must stay strictly inside the 10-texel border margin.
        for (uint32_t lv = 0u; lv < kTerrainHorizonLevels; ++lv)
        {
            for (uint32_t d = 0u; d < kTerrainHorizonDefaultDirs; ++d)
            {
                if ((states[lv].ValidDirectionMask & (1u << d)) == 0u)
                    continue;
                EXPECT_LT(std::llabs(states[lv].OriginX - states[lv].DirOriginX[d]),
                          GameEngine::CBTTerrain::kTerrainHorizonTeleportTexels);
                EXPECT_LT(std::llabs(states[lv].OriginZ - states[lv].DirOriginZ[d]),
                          GameEngine::CBTTerrain::kTerrainHorizonTeleportTexels);
            }
        }
    }
    EXPECT_NE(cumulativeClearMask & 0x1u, 0u) << "8 frames of 5-texel steps must set ClearLevelMask on L0";

    // Re-settle all 8 directions before testing single-frame teleport and height edit.
    for (uint32_t step = 0u; step < kTerrainHorizonDefaultDirs; ++step)
    {
        const TerrainHorizonUpdatePlan settlePlan =
            PlanTerrainHorizonUpdate(states, walkX, anchorZ, bounds, noEdit, false);
        CommitTerrainHorizonPlan(states, settlePlan);
    }
    EXPECT_EQ(states[0].ValidDirectionMask, 0xFFu);

    // Camera teleport (+30 m = 15 texels on L0, 3-4 texels on L1): ClearLevelMask clears only L0 (0x1u).
    const TerrainHorizonUpdatePlan teleportPlan =
        PlanTerrainHorizonUpdate(states, walkX + 30.0, anchorZ, bounds, noEdit, false);
    EXPECT_EQ(teleportPlan.ClearLevelMask, 0x1u);
    EXPECT_GE(teleportPlan.TaskCount, 2u);
    CommitTerrainHorizonPlan(states, teleportPlan);
    EXPECT_EQ(std::popcount(states[0].ValidDirectionMask), 1);

    // Height edit (Mathematics::Rect) re-arms all levels, drains cleanly in 8 steps, then elides.
    const Rect edit = Rect::FromEdges(0.4f, 0.4f, 0.5f, 0.5f);
    for (uint32_t step = 0u; step < kTerrainHorizonDefaultDirs; ++step)
    {
        const TerrainHorizonUpdatePlan editPlan =
            PlanTerrainHorizonUpdate(states, walkX + 30.0, anchorZ, bounds, step == 0u ? edit : noEdit, false);
        ASSERT_EQ(editPlan.TaskCount, kTerrainHorizonLevels);
        CommitTerrainHorizonPlan(states, editPlan);
    }
    const TerrainHorizonUpdatePlan postEditRest =
        PlanTerrainHorizonUpdate(states, walkX + 30.0, anchorZ, bounds, noEdit, false);
    EXPECT_EQ(postEditRest.TaskCount, 0u);
    EXPECT_EQ(postEditRest.ClearLevelMask, 0u);

    // BuildTerrainHorizonGPUParams rebases XZ origins and BaseY against RenderOriginWS and publishes ValidDirectionMask.
    const WorldPosition renderOriginWS{-98304.0, 1024.0, 251904.0};
    const TerrainHorizonGPUParams gpu = BuildTerrainHorizonGPUParams(states, renderOriginWS, bounds.BaseY);
    EXPECT_EQ(gpu.LevelCount, kTerrainHorizonLevels);
    EXPECT_FLOAT_EQ(gpu.BaseYRel, static_cast<float>(bounds.BaseY - renderOriginWS.Y));
    const double l0WorldX = static_cast<double>(states[0].OriginX) * 2.0;
    const double l0WorldZ = static_cast<double>(states[0].OriginZ) * 2.0;
    EXPECT_FLOAT_EQ(gpu.LevelOriginRelXZTexel[0].x, static_cast<float>(l0WorldX - renderOriginWS.X));
    EXPECT_FLOAT_EQ(gpu.LevelOriginRelXZTexel[0].y, static_cast<float>(l0WorldZ - renderOriginWS.Z));
    for (uint32_t lv = 0u; lv < kTerrainHorizonLevels; ++lv)
        EXPECT_EQ(gpu.LevelStorageOrigin[lv].ValidDirectionMask, 0xFFu);
}

TEST(TerrainSkyVisibility, DenseCpuHorizonMarchAccuracyGateUnderTenPercent)
{
    struct TerrainCase
    {
        const char* Name;
        HeightField (*Build)();
    };
    const std::array<TerrainCase, 4> cases = {{
        {"SteepCanyon", &MakeSteepCanyon},
        {"Crater", &MakeCrater},
        {"TwinRidges", &MakeTwinRidges},
        {"SteepCone", &MakeSteepCone},
    }};

    constexpr float kBaseTexel = 1.0f;
    double globalAbsErrSum = 0.0;
    double globalMaxErr = 0.0;
    size_t globalSamples = 0u;

    for (const TerrainCase& tc : cases)
    {
        const HeightField field = tc.Build();
        PlanarTerrainBounds bounds{};
        bounds.SizeX = field.Size;
        bounds.SizeZ = field.Size;
        bounds.CasterSizeX = field.Size;
        bounds.CasterSizeZ = field.Size;
        bounds.HeightScale = 1.0f;

        std::array<TerrainHorizonLevelState, kTerrainHorizonLevels> states{};
        PackedHorizonArray packed;
        packed.Allocate(kTerrainHorizonResolution, kTerrainHorizonArrayLayers);

        for (uint32_t step = 0u; step < kTerrainHorizonDefaultDirs; ++step)
        {
            const TerrainHorizonUpdatePlan plan =
                PlanTerrainHorizonUpdate(states, 128.0, 128.0, bounds, {}, step == 0u, kBaseTexel);
            ASSERT_EQ(plan.TaskCount, kTerrainHorizonLevels);
            for (uint32_t ti = 0u; ti < plan.TaskCount; ++ti)
                if (plan.Tasks[ti].Level == 0u)
                    BakeHorizonCpu(field, plan.Tasks[ti], packed);
            CommitTerrainHorizonPlan(states, plan);
        }

        s_PackedHorizon = &packed;
        const Shader::GE_TerrainHorizonGrid grid = MakeShaderGrid(states, kBaseTexel);

        double caseAbsErrSum = 0.0;
        double caseMaxErr = 0.0;
        size_t caseSamples = 0u;
        size_t elevatedHigherCount = 0u;
        size_t occludedGroundCount = 0u;

        const std::array<float, 3> heightsAbove = {0.0f, 6.0f, 18.0f};
        for (float z = 32.0f; z <= 224.0f; z += 16.0f)
        {
            for (float x = 32.0f; x <= 224.0f; x += 16.0f)
            {
                const Vector3 surfN = field.Normal(x, z);
                const Shader::vec3 nGround(surfN.x, surfN.y, surfN.z);
                const Shader::vec3 nUp(0.0f, 1.0f, 0.0f);

                const float groundVis = Shader::GE_TerrainSkyVisibility(grid, x, z, 0.0f, nUp);
                const float elevatedVis = Shader::GE_TerrainSkyVisibility(grid, x, z, 18.0f, nUp);
                if (groundVis < 0.96f)
                {
                    ++occludedGroundCount;
                    if (elevatedVis > groundVis + 0.005f)
                        ++elevatedHigherCount;
                }

                for (float above : heightsAbove)
                {
                    const Vector3 n = above > 0.0f ? Vector3(0.0f, 1.0f, 0.0f) : surfN;
                    const Shader::vec3 sn = above > 0.0f ? nUp : nGround;
                    const float refVis = DenseCpuMarchSkyVisibility(field, x, z, above, n);
                    const float estVis = Shader::GE_TerrainSkyVisibility(grid, x, z, above, sn);
                    const double err = std::fabs(static_cast<double>(estVis) - static_cast<double>(refVis));
                    caseAbsErrSum += err;
                    caseMaxErr = std::max(caseMaxErr, err);
                    ++caseSamples;
                }
            }
        }
        s_PackedHorizon = nullptr;

        const double caseMeanErr = caseAbsErrSum / static_cast<double>(caseSamples);
        std::printf("[TerrainSkyVis Accuracy] %-12s samples=%zu meanErr=%.4f (%.2f%%) maxErr=%.4f (%.2f%%)\n",
                    tc.Name, caseSamples, caseMeanErr, caseMeanErr * 100.0, caseMaxErr, caseMaxErr * 100.0);

        EXPECT_LT(caseMeanErr, 0.10) << tc.Name << " exceeded 10% mean absolute error gate";
        EXPECT_GT(occludedGroundCount, 0u) << tc.Name << " had no occluded valley samples";
        EXPECT_GT(elevatedHigherCount, 0u) << tc.Name << " elevated receivers failed height-distance correction";

        globalAbsErrSum += caseAbsErrSum;
        globalMaxErr = std::max(globalMaxErr, caseMaxErr);
        globalSamples += caseSamples;
    }

    const double globalMeanErr = globalAbsErrSum / static_cast<double>(globalSamples);
    std::printf("[TerrainSkyVis Accuracy] OVERALL      samples=%zu meanErr=%.4f (%.2f%%) maxErr=%.4f (%.2f%%)\n",
                globalSamples, globalMeanErr, globalMeanErr * 100.0, globalMaxErr, globalMaxErr * 100.0);
    EXPECT_LT(globalMeanErr, 0.10);
}

TEST(TerrainSkyVisibility, PartialValidDirectionMaskNoSkyLeakAndUnbakedLevelFallback)
{
    const HeightField canyon = MakeSteepCanyon();
    PlanarTerrainBounds bounds{};
    bounds.SizeX = canyon.Size;
    bounds.SizeZ = canyon.Size;
    bounds.CasterSizeX = canyon.Size;
    bounds.CasterSizeZ = canyon.Size;
    bounds.HeightScale = 1.0f;

    constexpr float kBaseTexel = 1.0f;
    std::array<TerrainHorizonLevelState, kTerrainHorizonLevels> states{};
    PackedHorizonArray packed;
    packed.Allocate(kTerrainHorizonResolution, kTerrainHorizonArrayLayers);

    // Bake L1 across all 8 directions, but bake only direction 0 into L0 (directions 1..7 stay zero-filled).
    for (uint32_t step = 0u; step < kTerrainHorizonDefaultDirs; ++step)
    {
        const TerrainHorizonUpdatePlan plan =
            PlanTerrainHorizonUpdate(states, 128.0, 128.0, bounds, {}, step == 0u, kBaseTexel);
        ASSERT_EQ(plan.TaskCount, kTerrainHorizonLevels);
        for (uint32_t ti = 0u; ti < plan.TaskCount; ++ti)
        {
            const TerrainHorizonBakeTask& task = plan.Tasks[ti];
            if (task.Level == 1u || (task.Level == 0u && step == 0u))
                BakeHorizonCpu(canyon, task, packed);
        }
        CommitTerrainHorizonPlan(states, plan);
    }

    s_PackedHorizon = &packed;
    const Shader::vec3 nUp(0.0f, 1.0f, 0.0f);

    // 1. With only direction 0 marked valid in L0 (the other 7 are zero-filled), the evaluator must not
    // treat unbaked zero directions as open sky at the deep canyon floor.
    states[0].ValidDirectionMask = 1u << 0u;
    states[1].ValidDirectionMask = 0xFFu;
    states[2].ValidDirectionMask = 0u;
    const Shader::GE_TerrainHorizonGrid partialGrid = MakeShaderGrid(states, kBaseTexel);
    const float partialVis = Shader::GE_TerrainSkyVisibility(partialGrid, 128.0f, 128.0f, 0.0f, nUp);

    // Negative control: treating all 8 directions as valid on the same 1-direction buffer leaks open sky.
    Shader::GE_TerrainHorizonGrid unmaskedGrid = partialGrid;
    unmaskedGrid.Level0.ValidDirectionMask = 0xFFu;
    const float unmaskedLeakedVis = Shader::GE_TerrainSkyVisibility(unmaskedGrid, 128.0f, 128.0f, 0.0f, nUp);
    EXPECT_LT(partialVis, 0.70f) << "single baked canyon wall direction must stay occluded, not leak open sky";
    EXPECT_GT(unmaskedLeakedVis, partialVis + 0.15f) << "negative control must expose unbaked zero-direction leak";

    // 2. Unbaked L0 (ValidDirectionMask == 0) must fall through cleanly to valid L1.
    states[0].ValidDirectionMask = 0u;
    const Shader::GE_TerrainHorizonGrid fallbackGrid = MakeShaderGrid(states, kBaseTexel);
    const float fallbackVis = Shader::GE_TerrainSkyVisibility(fallbackGrid, 128.0f, 128.0f, 0.0f, nUp);
    const float directL1Vis = Shader::GE_TerrainHorizonEvaluateLevel(fallbackGrid.Level1, 1, 128.0f, 128.0f, 0.0f, nUp);
    EXPECT_FLOAT_EQ(fallbackVis, directL1Vis);
    EXPECT_LT(fallbackVis, 0.75f) << "unbaked L0 must fall back to occluded L1 rather than open sky";

    // 3. When no level has valid directions, the evaluator falls back to open sky 0.5 * (1 + ny).
    states[1].ValidDirectionMask = 0u;
    const Shader::GE_TerrainHorizonGrid emptyGrid = MakeShaderGrid(states, kBaseTexel);
    EXPECT_FLOAT_EQ(Shader::GE_TerrainSkyVisibility(emptyGrid, 128.0f, 128.0f, 0.0f, nUp), 1.0f);
    EXPECT_FLOAT_EQ(Shader::GE_TerrainSkyVisibility(emptyGrid, 128.0f, 128.0f, 0.0f, Shader::vec3(1.0f, 0.0f, 0.0f)),
                    0.5f);
    s_PackedHorizon = nullptr;
}

TEST(TerrainSkyVisibility, MultiLevelDistantMountainNoBorderPopAndOutsideFallback)
{
    const HeightField field = MakeDistantMountainField();
    PlanarTerrainBounds bounds{};
    bounds.SizeX = field.Size;
    bounds.SizeZ = field.Size;
    bounds.CasterSizeX = field.Size;
    bounds.CasterSizeZ = field.Size;
    bounds.HeightScale = 1.0f;

    // Anchor at (1000, 5000): N-S alpine range at x = 5200 is 4.2 km East (far past L0's 512 m half-width).
    std::array<TerrainHorizonLevelState, kTerrainHorizonLevels> states{};
    PackedHorizonArray packed;
    packed.Allocate(kTerrainHorizonResolution, kTerrainHorizonArrayLayers);
    for (uint32_t step = 0u; step < kTerrainHorizonDefaultDirs; ++step)
    {
        const TerrainHorizonUpdatePlan plan =
            PlanTerrainHorizonUpdate(states, 1000.0, 5000.0, bounds, {}, step == 0u, kTerrainHorizonBaseTexelSize);
        ASSERT_EQ(plan.TaskCount, kTerrainHorizonLevels);
        for (uint32_t ti = 0u; ti < plan.TaskCount; ++ti)
            BakeHorizonCpu(field, plan.Tasks[ti], packed);
        CommitTerrainHorizonPlan(states, plan);
    }

    s_PackedHorizon = &packed;
    const Shader::GE_TerrainHorizonGrid grid = MakeShaderGrid(states, kTerrainHorizonBaseTexelSize);
    const Shader::vec3 nUp(0.0f, 1.0f, 0.0f);

    // 1. Inside L0 interior (x = 1000), quadratic apron captures the 4.2 km-away range accurately.
    const float refAtAnchor = DenseCpuMarchSkyVisibility(field, 1000.0f, 5000.0f, 0.0f, Vector3(0.0f, 1.0f, 0.0f));
    const float estAtAnchor = Shader::GE_TerrainSkyVisibility(grid, 1000.0f, 5000.0f, 0.0f, nUp);
    EXPECT_LT(refAtAnchor, 0.95f) << "4.2 km alpine range must visibly occlude sky at anchor";
    EXPECT_NEAR(estAtAnchor, refAtAnchor, 0.03f) << "L0 apron must resolve 4.2 km distant mountain range";

    // 2. Sweep across the L0 -> L1 border (x = 1200..1600): no border pop between L0 and L1.
    float maxBorderStep = 0.0f;
    float prev = Shader::GE_TerrainSkyVisibility(grid, 1200.0f, 5000.0f, 0.0f, nUp);
    for (float x = 1210.0f; x <= 1600.0f; x += 10.0f)
    {
        const float v = Shader::GE_TerrainSkyVisibility(grid, x, 5000.0f, 0.0f, nUp);
        maxBorderStep = std::max(maxBorderStep, std::fabs(v - prev));
        prev = v;
    }
    EXPECT_LT(maxBorderStep, 0.015f) << "distant mountain must not pop across L0 -> L1 border";

    // 3. Beyond L2 outer edge (x = 1000 + 9000 = 10000): returns exact open-sky visibility 0.5*(1 + ny).
    EXPECT_FLOAT_EQ(Shader::GE_TerrainSkyVisibility(grid, 10000.0f, 5000.0f, 0.0f, nUp), 1.0f);
    EXPECT_FLOAT_EQ(Shader::GE_TerrainSkyVisibility(grid, 10000.0f, 5000.0f, 0.0f, Shader::vec3(1.0f, 0.0f, 0.0f)),
                    0.5f);

    // 4. Deep canyon with sin(theta_h) = 1.0 in all 8 directions evaluates to 0.0 sky visibility.
    PackedHorizonArray fullOcclusion;
    fullOcclusion.Allocate(kTerrainHorizonResolution, kTerrainHorizonArrayLayers);
    const uint32_t s1 = Shader::GE_TerrainHorizonPack16(1.0f, 10.0f);
    const uint32_t fullWord = Shader::GE_TerrainHorizonUpdateWord(Shader::GE_TerrainHorizonUpdateWord(0u, 0u, s1), 1u, s1);
    std::fill(fullOcclusion.Words.begin(), fullOcclusion.Words.end(), fullWord);
    s_PackedHorizon = &fullOcclusion;
    EXPECT_FLOAT_EQ(Shader::GE_TerrainSkyVisibility(grid, 1000.0f, 5000.0f, 0.0f, nUp), 0.0f);
    s_PackedHorizon = nullptr;
}

TEST(TerrainSkyVisibility, ZeroAzimuthalBandingAndCrossScrollInteriorPreservation)
{
    // 1. Continuous 360-degree normal rotation under open sky.
    PackedHorizonArray openMap;
    openMap.Allocate(kTerrainHorizonResolution, kTerrainHorizonArrayLayers);
    s_PackedHorizon = &openMap;

    std::array<TerrainHorizonLevelState, kTerrainHorizonLevels> states{};
    for (uint32_t lv = 0u; lv < kTerrainHorizonLevels; ++lv)
    {
        states[lv].OriginX = -256;
        states[lv].OriginZ = -256;
        states[lv].ValidDirectionMask = 0xFFu;
        states[lv].Initialized = true;
    }
    const Shader::GE_TerrainHorizonGrid grid = MakeShaderGrid(states, kTerrainHorizonBaseTexelSize);

    float minVis = 1.0f;
    float maxVis = 0.0f;
    float maxStepDelta = 0.0f;
    float prevVis = -1.0f;
    const float tiltRad = ToRadians(70.0f);
    for (int deg = 0; deg <= 360; ++deg)
    {
        const float az = ToRadians(static_cast<float>(deg));
        const Shader::vec3 n(std::sin(tiltRad) * std::cos(az), std::cos(tiltRad), std::sin(tiltRad) * std::sin(az));
        const float v = Shader::GE_TerrainSkyVisibility(grid, 0.0f, 0.0f, 0.0f, n);
        minVis = std::min(minVis, v);
        maxVis = std::max(maxVis, v);
        if (prevVis >= 0.0f)
            maxStepDelta = std::max(maxStepDelta, std::fabs(v - prevVis));
        prevVis = v;
    }
    EXPECT_LT(maxVis - minVis, 0.005f) << "open-sky azimuthal ripple must stay < 0.5%";
    EXPECT_LT(maxStepDelta, 0.002f) << "open-sky 1-degree normal rotation must be smooth";
    EXPECT_NEAR(0.5f * (minVis + maxVis), 0.5f * (1.0f + std::cos(tiltRad)), 0.005f);

    // 2. Asymmetric directional horizon wall + rotating normal.
    PackedHorizonArray wallMap;
    wallMap.Allocate(kTerrainHorizonResolution, kTerrainHorizonArrayLayers);
    const std::array<float, 8> dirSines = {0.85f, 0.65f, 0.15f, 0.05f, 0.0f, 0.05f, 0.20f, 0.60f};
    const size_t layerTexels = static_cast<size_t>(kTerrainHorizonResolution) * kTerrainHorizonResolution;
    for (uint32_t lv = 0u; lv < kTerrainHorizonLevels; ++lv)
    {
        for (uint32_t p = 0u; p < kTerrainHorizonLayersPerLevel; ++p)
        {
            const uint32_t evenP = Shader::GE_TerrainHorizonPack16(dirSines[2u * p], 25.0f);
            const uint32_t oddP = Shader::GE_TerrainHorizonPack16(dirSines[2u * p + 1u], 25.0f);
            const uint32_t word = Shader::GE_TerrainHorizonUpdateWord(Shader::GE_TerrainHorizonUpdateWord(0u, 0u, evenP),
                                                                      1u, oddP);
            const uint32_t layer = lv * kTerrainHorizonLayersPerLevel + p;
            std::fill_n(wallMap.Words.data() + static_cast<size_t>(layer) * layerTexels, layerTexels, word);
        }
    }
    s_PackedHorizon = &wallMap;

    float maxWallStepDelta = 0.0f;
    float wallMin = 1.0f;
    float wallMax = 0.0f;
    prevVis = -1.0f;
    for (int deg = 0; deg <= 360; ++deg)
    {
        const float az = ToRadians(static_cast<float>(deg));
        const Shader::vec3 n(std::sin(0.9f) * std::cos(az), std::cos(0.9f), std::sin(0.9f) * std::sin(az));
        const float v = Shader::GE_TerrainSkyVisibility(grid, 0.0f, 0.0f, 0.0f, n);
        wallMin = std::min(wallMin, v);
        wallMax = std::max(wallMax, v);
        if (prevVis >= 0.0f)
            maxWallStepDelta = std::max(maxWallStepDelta, std::fabs(v - prevVis));
        prevVis = v;
    }
    EXPECT_GT(wallMax - wallMin, 0.15f);
    EXPECT_LT(maxWallStepDelta, 0.012f);

    // 3. Cross-scroll interior texel preservation: bake SteepCanyon, scroll +3 m/+2 m (< 10 texels),
    // bake only 1 direction, and confirm interior world positions preserve identical visibility.
    const HeightField canyon = MakeSteepCanyon();
    PlanarTerrainBounds bounds{};
    bounds.SizeX = canyon.Size;
    bounds.SizeZ = canyon.Size;
    bounds.CasterSizeX = canyon.Size;
    bounds.CasterSizeZ = canyon.Size;
    bounds.HeightScale = 1.0f;
    std::array<TerrainHorizonLevelState, kTerrainHorizonLevels> scrollStates{};
    PackedHorizonArray scrollMap;
    scrollMap.Allocate(kTerrainHorizonResolution, kTerrainHorizonArrayLayers);
    for (uint32_t step = 0u; step < kTerrainHorizonDefaultDirs; ++step)
    {
        const TerrainHorizonUpdatePlan plan =
            PlanTerrainHorizonUpdate(scrollStates, 128.0, 128.0, bounds, {}, step == 0u, 1.0f);
        for (uint32_t ti = 0u; ti < plan.TaskCount; ++ti)
            if (plan.Tasks[ti].Level == 0u)
                BakeHorizonCpu(canyon, plan.Tasks[ti], scrollMap);
        CommitTerrainHorizonPlan(scrollStates, plan);
    }

    s_PackedHorizon = &scrollMap;
    const Shader::GE_TerrainHorizonGrid beforeGrid = MakeShaderGrid(scrollStates, 1.0f);
    std::vector<float> beforeVis;
    for (float z = 80.0f; z <= 176.0f; z += 16.0f)
        for (float x = 80.0f; x <= 176.0f; x += 16.0f)
            beforeVis.push_back(Shader::GE_TerrainSkyVisibility(beforeGrid, x, z, 0.0f, Shader::vec3(0.0f, 1.0f, 0.0f)));

    // Scroll by (+3 m, +2 m) (< 10 texels) and bake only 1 direction.
    const TerrainHorizonUpdatePlan oneStep =
        PlanTerrainHorizonUpdate(scrollStates, 131.0, 130.0, bounds, {}, false, 1.0f);
    EXPECT_EQ(oneStep.ClearLevelMask, 0u);
    ASSERT_EQ(oneStep.TaskCount, 1u);
    BakeHorizonCpu(canyon, oneStep.Tasks[0], scrollMap);
    CommitTerrainHorizonPlan(scrollStates, oneStep);

    const Shader::GE_TerrainHorizonGrid afterGrid = MakeShaderGrid(scrollStates, 1.0f);
    size_t idx = 0u;
    double maxScrollDrift = 0.0;
    for (float z = 80.0f; z <= 176.0f; z += 16.0f)
    {
        for (float x = 80.0f; x <= 176.0f; x += 16.0f)
        {
            const float after = Shader::GE_TerrainSkyVisibility(afterGrid, x, z, 0.0f, Shader::vec3(0.0f, 1.0f, 0.0f));
            maxScrollDrift = std::max(maxScrollDrift, std::fabs(static_cast<double>(after) - beforeVis[idx++]));
        }
    }
    EXPECT_LT(maxScrollDrift, 1.0e-4) << "interior texels must stay exact across small toroidal scroll";
    s_PackedHorizon = nullptr;
}

TEST(TerrainSkyVisibility, GpuComputeBakeMatchesCpuAndExactTwelveMiB)
{
    using namespace GameEngine::Rendering;
    using namespace GameEngine::Rendering::RenderGraph;

#if defined(_WIN32)
    _putenv_s("GE_HEADLESS_TEST", "1");
#else
    setenv("GE_HEADLESS_TEST", "1", 1);
#endif
    DeviceDesc dd{};
    dd.preferredAPI = GraphicsAPI::Auto;
    dd.enableDynamicRendering = true;
    auto device = DeviceFactory::CreateDevice(dd);
    if (!device || !device->Initialize(dd))
        GTEST_SKIP() << "no headless native GPU device available";
    ScopeGuard deviceGuard{[dev = device.get()]() { dev->Shutdown(); }};

    LoadedComputeKernel unifiedKernel{};
    ASSERT_TRUE(LoadTestKernel(*device, "terrain_sky_visibility_bake", unifiedKernel));
    LoadedComputeKernel pagedKernel{};
    ASSERT_TRUE(LoadTestKernel(*device, "terrain_sky_visibility_bake_paged", pagedKernel));

    const SamplerHandle heightSampler = device->CreateSampler(SamplerDesc::MaterialLinearClamp("SkyVisTest.Height"));
    ASSERT_TRUE(heightSampler.IsValid());
    ScopeGuard samplerGuard{[dev = device.get(), heightSampler]() { dev->DestroySampler(heightSampler); }};

    // Part 1: Unified heightmap GPU bake on both SteepCanyon and a monotonic convex-upward parabola.
    const std::array<std::pair<const char*, HeightField (*)()>, 2> unifiedCases = {{
        {"SteepCanyon", &MakeSteepCanyon},
        {"ConvexUphillParabola", &MakeConvexParabola},
    }};

    for (const auto& [caseName, buildFn] : unifiedCases)
    {
        constexpr float kHeightScale = 100.0f;
        const HeightField field = buildFn();
        const uint32_t hSide = field.Cells + 1u;
        std::vector<float> normalizedHeights(static_cast<size_t>(hSide) * hSide);
        for (size_t i = 0u; i < normalizedHeights.size(); ++i)
            normalizedHeights[i] = field.Heights[i] / kHeightScale;

        const TextureHandle heightTex = UploadHeightTextureR32F(*device, hSide, normalizedHeights, "SkyVisTest.Height");
        ASSERT_TRUE(heightTex.IsValid());
        ScopeGuard heightGuard{[dev = device.get(), heightTex]() { dev->DestroyTexture(heightTex); }};

        constexpr float kBaseTexel = 1.0f;
        PlanarTerrainBounds bounds{};
        bounds.SizeX = field.Size;
        bounds.SizeZ = field.Size;
        bounds.CasterSizeX = field.Size;
        bounds.CasterSizeZ = field.Size;
        bounds.HeightScale = kHeightScale;

        std::array<TerrainHorizonLevelState, kTerrainHorizonLevels> cpuStates{};
        PackedHorizonArray cpuPacked;
        cpuPacked.Allocate(kTerrainHorizonResolution, kTerrainHorizonArrayLayers);
        for (uint32_t step = 0u; step < kTerrainHorizonDefaultDirs; ++step)
        {
            const TerrainHorizonUpdatePlan plan =
                PlanTerrainHorizonUpdate(cpuStates, 128.0, 128.0, bounds, {}, step == 0u, kBaseTexel);
            for (uint32_t ti = 0u; ti < plan.TaskCount; ++ti)
                if (plan.Tasks[ti].Level == 0u)
                    BakeHorizonCpu(field, plan.Tasks[ti], cpuPacked);
            CommitTerrainHorizonPlan(cpuStates, plan);
        }

        PackedHorizonArray gpuPacked;
        gpuPacked.Allocate(kTerrainHorizonResolution, kTerrainHorizonArrayLayers);
        std::array<TerrainHorizonLevelState, kTerrainHorizonLevels> gpuStates{};

        {
            RGResourcePool persistentPool(device.get());
            RGTransientPool transientPool(device.get());
            RGUploadRing uploadRing(device.get(), 2u, 1024u * 1024u);
            RGFrame frame(device.get(), &persistentPool, &transientPool, &uploadRing);

            TextureDesc horDesc{};
            horDesc.width = kTerrainHorizonResolution;
            horDesc.height = kTerrainHorizonResolution;
            horDesc.depth = 1u;
            horDesc.mipLevels = 1u;
            horDesc.arrayLayers = kTerrainHorizonArrayLayers;
            horDesc.sampleCount = 1u;
            horDesc.format = static_cast<uint32_t>(TextureFormat::R32_UINT);
            horDesc.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::ShaderResource |
                                                  TextureUsage::TransferSrc | TextureUsage::TransferDst);
            horDesc.flags = TextureCreateFlags::ForceArrayView;
            horDesc.debugName = "SkyVisTest.HorizonMap";

            ASSERT_EQ(static_cast<uint64_t>(horDesc.width) * horDesc.height * horDesc.arrayLayers * 4ull,
                      kTerrainHorizonExactBytes);

            double totalDirMs = 0.0;
            for (uint32_t step = 0u; step < kTerrainHorizonDefaultDirs; ++step)
            {
                const TerrainHorizonUpdatePlan plan =
                    PlanTerrainHorizonUpdate(gpuStates, 128.0, 128.0, bounds, {}, step == 0u, kBaseTexel);
                const TerrainHorizonBakeTask& l0Task = plan.Tasks[0];
                const TerrainHorizonDirection dirInfo = TerrainHorizonDirectionInfo(l0Task.DirIndex);

                frame.BeginFrame(step);
                bool fresh = false;
                const RGTexture horRG = frame.ImportPersistentTexture("SkyVisTest.HorizonMap", horDesc, &fresh);
                ASSERT_TRUE(horRG.IsValid());
                const RGTexture hRG =
                    frame.ImportExternalTexture("SkyVisTest.Height", heightTex, ResourceState::ShaderResource);

                if (fresh)
                {
                    frame.AddPass(
                        "SkyVisTest.Clear", 0, [horRG](RGPassBuilder& p) { p.Write(horRG, RGTextureWrite::CopyDst); },
                        [horRG](RGContext& ctx)
                        {
                            const TextureHandle tex = ctx.GetTexture(horRG);
                            for (uint32_t l = 0u; l < kTerrainHorizonArrayLayers; ++l)
                                ctx.Cmd->ClearColorImageSubresource(tex, 0u, l, ColorLinear(0.0f, 0.0f, 0.0f, 0.0f));
                        });
                    frame.MarkPersistentTextureInitialized(horRG);
                }

                auto ub = frame.AllocUpload<BakeParamsGpu>();
                ASSERT_TRUE(ub.Valid());
                *ub.Ptr = BakeParamsGpu{
                    {l0Task.TerrainLocalOriginX, l0Task.TerrainLocalOriginZ, l0Task.TexelSize, bounds.HeightScale},
                    {bounds.SizeX, bounds.SizeZ, bounds.CasterSizeX, bounds.CasterSizeZ},
                    static_cast<int32_t>(l0Task.StorageOriginX),
                    static_cast<int32_t>(l0Task.StorageOriginZ),
                    0,
                    static_cast<int32_t>(l0Task.DirIndex),
                    dirInfo.StepX,
                    dirInfo.StepZ,
                    static_cast<int32_t>(l0Task.LineCount),
                    0};

                frame.AddPass(
                    "SkyVisTest.Bake", 1,
                    [hRG, horRG](RGPassBuilder& p)
                    {
                        p.Read(hRG, RGTextureRead::SampledCompute);
                        p.Read(horRG, RGTextureRead::Storage);
                        p.Write(horRG, RGTextureWrite::Storage);
                    },
                    [hRG, horRG, ubBuf = ub.Buffer, ubOff = ub.Offset, lineCount = l0Task.LineCount, &unifiedKernel,
                     heightSampler](RGContext& ctx)
                    {
                        IDevice* dev = ctx.GetDevice();
                        CommandList* cl = ctx.Cmd;
                        DescriptorSetDesc dsd{};
                        dsd.layout = unifiedKernel.Set0Layout;
                        dsd.transient = true;
                        dsd.debugName = "SkyVisTest.Bake.Set0";
                        const DescriptorSetHandle ds = dev->CreateDescriptorSet(dsd);
                        NamedDescriptorWriter wd(dev, ds, unifiedKernel.Meta, 0u);
                        wd.AddUniformBuffer("TerrainSkyVisibilityBakeParams", ubBuf, ubOff, sizeof(BakeParamsGpu));
                        wd.AddCombinedImageSampler("uHeight", ctx.GetTexture(hRG), heightSampler);
                        ASSERT_TRUE(wd.TryAddStorageImage("uHorizonPacked", ctx.GetTexture(horRG)));
                        wd.Flush();
                        cl->SetPipeline(unifiedKernel.Pipeline);
                        cl->BindDescriptorSet(0u, ds, unifiedKernel.Pipeline);
                        cl->Dispatch(lineCount, 1u, 1u);
                    });

                frame.MarkOutput(horRG, RGImageLayout::ShaderReadOnly);
                const auto t0 = std::chrono::steady_clock::now();
                frame.Execute();
                device->WaitForIdle();
                const auto t1 = std::chrono::steady_clock::now();
                totalDirMs += std::chrono::duration<double, std::milli>(t1 - t0).count();
                CommitTerrainHorizonPlan(gpuStates, plan);
            }

            constexpr size_t kLayerBytes = static_cast<size_t>(kTerrainHorizonResolution) * kTerrainHorizonResolution * 4u;
            BufferDesc rbDesc{};
            rbDesc.size = kLayerBytes * kTerrainHorizonLayersPerLevel;
            rbDesc.usage = static_cast<uint32_t>(BufferUsage::TransferDst);
            rbDesc.memoryUsage = BufferMemoryUsage::Readback;
            const BufferHandle rbBuf = device->CreateBuffer(rbDesc);
            ASSERT_TRUE(rbBuf.IsValid());
            ScopeGuard rbGuard{[dev = device.get(), rbBuf]() { dev->DestroyBuffer(rbBuf); }};

            frame.BeginFrame(8u);
            const RGTexture horRG = frame.ImportPersistentTexture("SkyVisTest.HorizonMap", horDesc);
            const RGBuffer rbRG = frame.ImportExternalBuffer("SkyVisTest.Readback", rbBuf, rbDesc.size);
            frame.AddPass(
                "SkyVisTest.Readback", 0,
                [horRG, rbRG](RGPassBuilder& p)
                {
                    p.Read(horRG, RGTextureRead::CopySrc);
                    p.Write(rbRG, RGBufferWrite::CopyDst);
                },
                [horRG, rbRG](RGContext& ctx)
                {
                    const TextureHandle src = ctx.GetTexture(horRG);
                    const BufferHandle dst = ctx.GetBuffer(rbRG);
                    for (uint32_t layer = 0u; layer < kTerrainHorizonLayersPerLevel; ++layer)
                    {
                        ctx.Cmd->CopyTextureSubresourceToBuffer(src, 0u, layer, dst, kTerrainHorizonResolution,
                                                                kTerrainHorizonResolution, 0u, 0u, layer * kLayerBytes,
                                                                kTerrainHorizonResolution * 4u);
                    }
                });
            frame.MarkOutput(rbRG);
            frame.Execute();
            device->WaitForIdle();

            const void* mapped = device->MapBuffer(rbBuf);
            ASSERT_NE(mapped, nullptr);
            std::memcpy(gpuPacked.Words.data(), mapped, rbDesc.size);
            device->UnmapBuffer(rbBuf);

            std::printf("[TerrainSkyVis GPU %-20s] avg=%.3f ms/dir (L0 512x512, 12.0 MiB array)\n", caseName,
                        totalDirMs / static_cast<double>(kTerrainHorizonDefaultDirs));
        }

        double maxSinDiff = 0.0;
        double sumSinDiff = 0.0;
        size_t checkedDirs = 0u;
        std::array<size_t, kTerrainHorizonDefaultDirs> nonZeroByDir{};
        for (uint32_t z = 160u; z < 352u; z += 4u)
        {
            for (uint32_t x = 160u; x < 352u; x += 4u)
            {
                const uint32_t tx = (static_cast<uint32_t>(gpuStates[0].OriginX & kTerrainHorizonResMask) + x) &
                                    kTerrainHorizonResMask;
                const uint32_t tz = (static_cast<uint32_t>(gpuStates[0].OriginZ & kTerrainHorizonResMask) + z) &
                                    kTerrainHorizonResMask;
                for (uint32_t dir = 0u; dir < kTerrainHorizonDefaultDirs; ++dir)
                {
                    const int layer = static_cast<int>(dir >> 1u);
                    const uint32_t gpuW = gpuPacked.Fetch(static_cast<int>(tx), static_cast<int>(tz), layer);
                    const uint32_t cpuW = cpuPacked.Fetch(static_cast<int>(tx), static_cast<int>(tz), layer);
                    const Shader::vec2 gpuU = Shader::GE_TerrainHorizonUnpack16(Shader::GE_TerrainHorizonExtract16(gpuW, dir));
                    const Shader::vec2 cpuU = Shader::GE_TerrainHorizonUnpack16(Shader::GE_TerrainHorizonExtract16(cpuW, dir));
                    if (gpuU.x > 0.05f)
                        ++nonZeroByDir[dir];
                    const double diff = std::fabs(static_cast<double>(gpuU.x) - static_cast<double>(cpuU.x));
                    maxSinDiff = std::max(maxSinDiff, diff);
                    sumSinDiff += diff;
                    ++checkedDirs;
                }
            }
        }
        const double meanSinDiff = sumSinDiff / static_cast<double>(checkedDirs);
        if (std::string_view(caseName) == "SteepCanyon")
        {
            for (uint32_t dir = 0u; dir < kTerrainHorizonDefaultDirs; ++dir)
                EXPECT_GT(nonZeroByDir[dir], 100u) << "direction " << dir << " lost or unbaked";
        }
        EXPECT_LT(meanSinDiff, 0.002) << caseName;
        EXPECT_LT(maxSinDiff, 0.01) << caseName;

        const Shader::GE_TerrainHorizonGrid grid = MakeShaderGrid(gpuStates, kBaseTexel);
        double gpuVsCpuSum = 0.0;
        double gpuVsCpuMax = 0.0;
        double gpuVsMarchSum = 0.0;
        size_t evalCount = 0u;
        for (float z = 48.0f; z <= 208.0f; z += 16.0f)
        {
            for (float x = 48.0f; x <= 208.0f; x += 16.0f)
            {
                const Vector3 surfN = field.Normal(x, z);
                const Shader::vec3 sn(surfN.x, surfN.y, surfN.z);
                s_PackedHorizon = &gpuPacked;
                const float gpuVis = Shader::GE_TerrainSkyVisibility(grid, x, z, 0.0f, sn);
                s_PackedHorizon = &cpuPacked;
                const float cpuVis = Shader::GE_TerrainSkyVisibility(grid, x, z, 0.0f, sn);
                const float marchVis = DenseCpuMarchSkyVisibility(field, x, z, 0.0f, surfN);
                const double parity = std::fabs(static_cast<double>(gpuVis) - static_cast<double>(cpuVis));
                gpuVsCpuSum += parity;
                gpuVsCpuMax = std::max(gpuVsCpuMax, parity);
                gpuVsMarchSum += std::fabs(static_cast<double>(gpuVis) - static_cast<double>(marchVis));
                ++evalCount;
            }
        }
        s_PackedHorizon = nullptr;

        const double gpuVsCpuMean = gpuVsCpuSum / static_cast<double>(evalCount);
        const double gpuVsMarchMean = gpuVsMarchSum / static_cast<double>(evalCount);
        std::printf("[TerrainSkyVis GPU %-20s] meanSinDiff=%.5f maxSinDiff=%.5f visParity=%.5f vsMarch=%.4f (%.2f%%)\n",
                    caseName, meanSinDiff, maxSinDiff, gpuVsCpuMean, gpuVsMarchMean, gpuVsMarchMean * 100.0);
        EXPECT_LT(gpuVsCpuMean, 0.005) << caseName;
        EXPECT_LT(gpuVsCpuMax, 0.02) << caseName;
        EXPECT_LT(gpuVsMarchMean, 0.10) << caseName;
    }

    // Part 2: Paged height source GPU bake (terrain_sky_visibility_bake_paged.shaderpkg).
    {
        constexpr uint32_t kPageOwned = 128u;
        constexpr uint32_t kPageStride = 130u;
        constexpr uint32_t kSlotsPerRow = 2u;
        constexpr uint32_t kSlotCount = 2u;
        constexpr uint32_t kCacheDim = kSlotsPerRow * kPageStride;
        constexpr float kHeightScale = 100.0f;

        const HeightField pagedField = MakeField(kPageOwned, 256.0f, SteepCanyonHeight);
        std::vector<float> pageCache(static_cast<size_t>(kCacheDim) * kCacheDim, 0.0f);
        // Slot 1 sits at (originX = kPageStride, originZ = 0) with 1-texel apron on each side.
        for (uint32_t z = 0u; z < kPageStride; ++z)
        {
            const uint32_t sz = static_cast<uint32_t>(std::clamp(static_cast<int>(z) - 1, 0, static_cast<int>(kPageOwned)));
            for (uint32_t x = 0u; x < kPageStride; ++x)
            {
                const uint32_t sx =
                    static_cast<uint32_t>(std::clamp(static_cast<int>(x) - 1, 0, static_cast<int>(kPageOwned)));
                pageCache[static_cast<size_t>(z) * kCacheDim + (kPageStride + x)] =
                    pagedField.At(sx, sz) / kHeightScale;
            }
        }

        const TextureHandle cacheTex = UploadHeightTextureR32F(*device, kCacheDim, pageCache, "SkyVisTest.PageCache");
        ASSERT_TRUE(cacheTex.IsValid());
        ScopeGuard cacheGuard{[dev = device.get(), cacheTex]() { dev->DestroyTexture(cacheTex); }};

        std::vector<uint32_t> slotWords(kCBTPageFadeOffsetWords + kSlotCount + 1u, 0u);
        slotWords[0] = kPageOwned + 1u;
        slotWords[1] = kPageOwned + 1u;
        slotWords[2] = 1u;
        slotWords[3] = kSlotsPerRow;
        slotWords[4] = kSlotCount;
        slotWords[kCBTPageHeaderWords + 0u] = 0u;
        slotWords[kCBTPageHeaderWords + 1u] = 1u;
        slotWords[kCBTPageHeaderWords + 2u] = 1u;
        for (uint32_t s = 0u; s < kSlotCount; ++s)
            slotWords[kCBTPageFadeOffsetWords + s] = std::bit_cast<uint32_t>(1.0f);
        slotWords[kCBTPageFadeOffsetWords + kSlotCount] = 1u; // slot 1, level 0

        BufferDesc slotDesc{};
        slotDesc.size = slotWords.size() * sizeof(uint32_t);
        slotDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
        slotDesc.memoryUsage = BufferMemoryUsage::Upload;
        slotDesc.debugName = "SkyVisTest.PageSlot";
        const BufferHandle slotBuf = device->CreateBuffer(slotDesc);
        ASSERT_TRUE(slotBuf.IsValid());
        ScopeGuard slotGuard{[dev = device.get(), slotBuf]() { dev->DestroyBuffer(slotBuf); }};
        device->UpdateBuffer(slotBuf, 0u, slotDesc.size, slotWords.data());

        PlanarTerrainBounds bounds{};
        bounds.SizeX = pagedField.Size;
        bounds.SizeZ = pagedField.Size;
        bounds.CasterSizeX = pagedField.Size;
        bounds.CasterSizeZ = pagedField.Size;
        bounds.HeightScale = kHeightScale;

        std::array<TerrainHorizonLevelState, kTerrainHorizonLevels> cpuStates{};
        PackedHorizonArray cpuPacked;
        cpuPacked.Allocate(kTerrainHorizonResolution, kTerrainHorizonArrayLayers);
        for (uint32_t step = 0u; step < kTerrainHorizonDefaultDirs; ++step)
        {
            const TerrainHorizonUpdatePlan plan =
                PlanTerrainHorizonUpdate(cpuStates, 128.0, 128.0, bounds, {}, step == 0u, 1.0f);
            for (uint32_t ti = 0u; ti < plan.TaskCount; ++ti)
                if (plan.Tasks[ti].Level == 0u)
                    BakeHorizonCpu(pagedField, plan.Tasks[ti], cpuPacked);
            CommitTerrainHorizonPlan(cpuStates, plan);
        }

        PackedHorizonArray gpuPagedPacked;
        gpuPagedPacked.Allocate(kTerrainHorizonResolution, kTerrainHorizonArrayLayers);
        std::array<TerrainHorizonLevelState, kTerrainHorizonLevels> gpuStates{};

        {
            RGResourcePool persistentPool(device.get());
            RGTransientPool transientPool(device.get());
            RGUploadRing uploadRing(device.get(), 2u, 1024u * 1024u);
            RGFrame frame(device.get(), &persistentPool, &transientPool, &uploadRing);

            TextureDesc horDesc{};
            horDesc.width = kTerrainHorizonResolution;
            horDesc.height = kTerrainHorizonResolution;
            horDesc.depth = 1u;
            horDesc.mipLevels = 1u;
            horDesc.arrayLayers = kTerrainHorizonArrayLayers;
            horDesc.sampleCount = 1u;
            horDesc.format = static_cast<uint32_t>(TextureFormat::R32_UINT);
            horDesc.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::ShaderResource |
                                                  TextureUsage::TransferSrc | TextureUsage::TransferDst);
            horDesc.flags = TextureCreateFlags::ForceArrayView;
            horDesc.debugName = "SkyVisTest.PagedHorizonMap";

            for (uint32_t step = 0u; step < kTerrainHorizonDefaultDirs; ++step)
            {
                const TerrainHorizonUpdatePlan plan =
                    PlanTerrainHorizonUpdate(gpuStates, 128.0, 128.0, bounds, {}, step == 0u, 1.0f);
                const TerrainHorizonBakeTask& l0Task = plan.Tasks[0];
                const TerrainHorizonDirection dirInfo = TerrainHorizonDirectionInfo(l0Task.DirIndex);

                frame.BeginFrame(step);
                bool fresh = false;
                const RGTexture horRG = frame.ImportPersistentTexture("SkyVisTest.PagedHorizonMap", horDesc, &fresh);
                const RGTexture cRG =
                    frame.ImportExternalTexture("SkyVisTest.PageCache", cacheTex, ResourceState::ShaderResource);
                if (fresh)
                {
                    frame.AddPass(
                        "SkyVisTest.PagedClear", 0,
                        [horRG](RGPassBuilder& p) { p.Write(horRG, RGTextureWrite::CopyDst); },
                        [horRG](RGContext& ctx)
                        {
                            const TextureHandle tex = ctx.GetTexture(horRG);
                            for (uint32_t l = 0u; l < kTerrainHorizonArrayLayers; ++l)
                                ctx.Cmd->ClearColorImageSubresource(tex, 0u, l, ColorLinear(0.0f, 0.0f, 0.0f, 0.0f));
                        });
                    frame.MarkPersistentTextureInitialized(horRG);
                }

                auto ub = frame.AllocUpload<BakeParamsGpu>();
                ASSERT_TRUE(ub.Valid());
                *ub.Ptr = BakeParamsGpu{
                    {l0Task.TerrainLocalOriginX, l0Task.TerrainLocalOriginZ, l0Task.TexelSize, bounds.HeightScale},
                    {bounds.SizeX, bounds.SizeZ, bounds.CasterSizeX, bounds.CasterSizeZ},
                    static_cast<int32_t>(l0Task.StorageOriginX),
                    static_cast<int32_t>(l0Task.StorageOriginZ),
                    0,
                    static_cast<int32_t>(l0Task.DirIndex),
                    dirInfo.StepX,
                    dirInfo.StepZ,
                    static_cast<int32_t>(l0Task.LineCount),
                    0};

                frame.AddPass(
                    "SkyVisTest.PagedBake", 1,
                    [cRG, horRG](RGPassBuilder& p)
                    {
                        p.Read(cRG, RGTextureRead::SampledCompute);
                        p.Read(horRG, RGTextureRead::Storage);
                        p.Write(horRG, RGTextureWrite::Storage);
                    },
                    [cRG, horRG, ubBuf = ub.Buffer, ubOff = ub.Offset, lineCount = l0Task.LineCount, slotBuf,
                     slotBytes = slotDesc.size, &pagedKernel, heightSampler](RGContext& ctx)
                    {
                        IDevice* dev = ctx.GetDevice();
                        CommandList* cl = ctx.Cmd;
                        DescriptorSetDesc dsd{};
                        dsd.layout = pagedKernel.Set0Layout;
                        dsd.transient = true;
                        dsd.debugName = "SkyVisTest.PagedBake.Set0";
                        const DescriptorSetHandle ds = dev->CreateDescriptorSet(dsd);
                        NamedDescriptorWriter wd(dev, ds, pagedKernel.Meta, 0u);
                        wd.AddUniformBuffer("TerrainSkyVisibilityBakeParams", ubBuf, ubOff, sizeof(BakeParamsGpu));
                        wd.AddCombinedImageSampler("uHeight", ctx.GetTexture(cRG), heightSampler);
                        ASSERT_TRUE(wd.TryAddStorageBuffer("TerrainSkyVisPageSlot", slotBuf, 0u, slotBytes));
                        ASSERT_TRUE(wd.TryAddStorageImage("uHorizonPacked", ctx.GetTexture(horRG)));
                        wd.Flush();
                        cl->SetPipeline(pagedKernel.Pipeline);
                        cl->BindDescriptorSet(0u, ds, pagedKernel.Pipeline);
                        cl->Dispatch(lineCount, 1u, 1u);
                    });

                frame.MarkOutput(horRG, RGImageLayout::ShaderReadOnly);
                frame.Execute();
                device->WaitForIdle();
                CommitTerrainHorizonPlan(gpuStates, plan);
            }

            constexpr size_t kLayerBytes = static_cast<size_t>(kTerrainHorizonResolution) * kTerrainHorizonResolution * 4u;
            BufferDesc rbDesc{};
            rbDesc.size = kLayerBytes * kTerrainHorizonLayersPerLevel;
            rbDesc.usage = static_cast<uint32_t>(BufferUsage::TransferDst);
            rbDesc.memoryUsage = BufferMemoryUsage::Readback;
            const BufferHandle rbBuf = device->CreateBuffer(rbDesc);
            ASSERT_TRUE(rbBuf.IsValid());
            ScopeGuard rbGuard{[dev = device.get(), rbBuf]() { dev->DestroyBuffer(rbBuf); }};

            frame.BeginFrame(8u);
            const RGTexture horRG = frame.ImportPersistentTexture("SkyVisTest.PagedHorizonMap", horDesc);
            const RGBuffer rbRG = frame.ImportExternalBuffer("SkyVisTest.PagedReadback", rbBuf, rbDesc.size);
            frame.AddPass(
                "SkyVisTest.PagedReadback", 0,
                [horRG, rbRG](RGPassBuilder& p)
                {
                    p.Read(horRG, RGTextureRead::CopySrc);
                    p.Write(rbRG, RGBufferWrite::CopyDst);
                },
                [horRG, rbRG](RGContext& ctx)
                {
                    const TextureHandle src = ctx.GetTexture(horRG);
                    const BufferHandle dst = ctx.GetBuffer(rbRG);
                    for (uint32_t layer = 0u; layer < kTerrainHorizonLayersPerLevel; ++layer)
                    {
                        ctx.Cmd->CopyTextureSubresourceToBuffer(src, 0u, layer, dst, kTerrainHorizonResolution,
                                                                kTerrainHorizonResolution, 0u, 0u, layer * kLayerBytes,
                                                                kTerrainHorizonResolution * 4u);
                    }
                });
            frame.MarkOutput(rbRG);
            frame.Execute();
            device->WaitForIdle();

            const void* mapped = device->MapBuffer(rbBuf);
            ASSERT_NE(mapped, nullptr);
            std::memcpy(gpuPagedPacked.Words.data(), mapped, rbDesc.size);
            device->UnmapBuffer(rbBuf);
        }

        const Shader::GE_TerrainHorizonGrid grid = MakeShaderGrid(gpuStates, 1.0f);
        double visParitySum = 0.0;
        double visParityMax = 0.0;
        size_t evalCount = 0u;
        for (float z = 48.0f; z <= 208.0f; z += 16.0f)
        {
            for (float x = 48.0f; x <= 208.0f; x += 16.0f)
            {
                const Vector3 surfN = pagedField.Normal(x, z);
                const Shader::vec3 sn(surfN.x, surfN.y, surfN.z);
                s_PackedHorizon = &gpuPagedPacked;
                const float gpuVis = Shader::GE_TerrainSkyVisibility(grid, x, z, 0.0f, sn);
                s_PackedHorizon = &cpuPacked;
                const float cpuVis = Shader::GE_TerrainSkyVisibility(grid, x, z, 0.0f, sn);
                const double diff = std::fabs(static_cast<double>(gpuVis) - static_cast<double>(cpuVis));
                visParitySum += diff;
                visParityMax = std::max(visParityMax, diff);
                ++evalCount;
            }
        }
        s_PackedHorizon = nullptr;
        const double visParityMean = visParitySum / static_cast<double>(evalCount);
        std::printf("[TerrainSkyVis GPU Paged               ] samples=%zu visMeanParity=%.5f visMaxParity=%.5f\n",
                    evalCount, visParityMean, visParityMax);
        EXPECT_LT(visParityMean, 0.005);
        EXPECT_LT(visParityMax, 0.02);
    }
}
