// Form 1 GI terrain clipmap tests: 6.00 MiB VRAM budget, toroidal scroll and dirty-rect invariance,
// extracted CPU shader march parity vs dense MarchLit (including +X/+Z boundary and large-t),
// and real GPU bake + min/max + march + scroll verification on the native headless device.

#include <gtest/gtest.h>

#include "CBTTerrain/CBTPlanetShading.h"
#include "CBTTerrain/GITerrainClipmap.h"
#include "CBTTerrain/GIWaterPlaneList.h"
#include "CBTReliefHeightSource.h"
#include "CBTTestHarness.h"
#include "GlslShim.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/VectorOps.h"
#include "Rendering/Core/BarrierMapping.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/NamedDescriptorWriter.h"
#include "Rendering/Materials/MaterialHelper.h"
#include "Rendering/ShaderCache/ShaderPackageIO.h"
#include "Tests/ScopedEnvVar.h"
#include "Types/Color.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace
{
using namespace GameEngine::CBTTerrain;
using namespace GameEngine::Rendering;
using GameEngine::ColorLinear;

// Synthetic lattice heightfield identical to TerrainShadowMapTests::HeightField.
struct SyntheticHeightField
{
    uint32_t Cells = 0u;
    float Size = 0.0f;
    float OriginX = 0.0f;
    float OriginZ = 0.0f;
    std::vector<float> Heights;

    float At(uint32_t i, uint32_t j) const { return Heights[static_cast<size_t>(j) * (Cells + 1u) + i]; }

    bool Inside(float x, float z) const
    {
        return x >= OriginX && x <= OriginX + Size && z >= OriginZ && z <= OriginZ + Size;
    }

    float Sample(float x, float z) const
    {
        const float lx = GameEngine::Math::Clamp01((x - OriginX) / Size) * static_cast<float>(Cells);
        const float lz = GameEngine::Math::Clamp01((z - OriginZ) / Size) * static_cast<float>(Cells);
        const uint32_t i = std::min(static_cast<uint32_t>(lx), Cells - 1u);
        const uint32_t j = std::min(static_cast<uint32_t>(lz), Cells - 1u);
        const float fx = lx - static_cast<float>(i);
        const float fz = lz - static_cast<float>(j);
        const float a = At(i, j) + (At(i + 1u, j) - At(i, j)) * fx;
        const float b = At(i, j + 1u) + (At(i + 1u, j + 1u) - At(i, j + 1u)) * fx;
        return a + (b - a) * fz;
    }
};

SyntheticHeightField MakeField(uint32_t cells, float size, float originX, float originZ,
                               const std::function<float(float, float)>& fn)
{
    SyntheticHeightField f{};
    f.Cells = cells;
    f.Size = size;
    f.OriginX = originX;
    f.OriginZ = originZ;
    f.Heights.resize(static_cast<size_t>(cells + 1u) * (cells + 1u));
    const float cell = size / static_cast<float>(cells);
    for (uint32_t j = 0u; j <= cells; ++j)
        for (uint32_t i = 0u; i <= cells; ++i)
            f.Heights[static_cast<size_t>(j) * (cells + 1u) + i] = fn(originX + i * cell, originZ + j * cell);
    return f;
}

// Dense CPU reference ray march (extends TerrainShadowMapTests::MarchLit to arbitrary 3D rays returning hitT).
struct DenseMarchHit
{
    bool Hit = false;
    float HitT = 0.0f;
};

DenseMarchHit DenseCpuMarch(const SyntheticHeightField& f, const GameEngine::Mathematics::Vector3& origin,
                            const GameEngine::Mathematics::Vector3& dir, float tMin, float tMax, float stepSize)
{
    float prevT = tMin;
    bool prevValid = false;
    float prevDiff = 0.0f;
    for (float t = tMin; t <= tMax; t += stepSize)
    {
        const float px = origin.x + dir.x * t;
        const float py = origin.y + dir.y * t;
        const float pz = origin.z + dir.z * t;
        if (!f.Inside(px, pz))
        {
            prevValid = false;
            prevT = t;
            continue;
        }
        const float diff = f.Sample(px, pz) - py;
        if (diff >= 0.0f)
        {
            if (prevValid && prevDiff < 0.0f)
            {
                const float frac = -prevDiff / (diff - prevDiff);
                return {true, prevT + frac * (t - prevT)};
            }
            return {true, t};
        }
        prevValid = true;
        prevDiff = diff;
        prevT = t;
    }
    return {false, tMax};
}

// CPU mirror of the 9-level RG32_UINT clipmap + 8-mip RG32_FLOAT min/max pyramid for extracted shader testing.
struct CpuClipmapStorage
{
    std::array<std::vector<GITerrainClipmapTexel>, kGITerrainClipmapLevels> Base;
    std::array<std::array<std::vector<GameEngine::Mathematics::Vector2>, kGITerrainClipmapMinMaxMips>,
               kGITerrainClipmapLevels>
        MinMax;
    std::array<GITerrainClipmapLevelState, kGITerrainClipmapLevels> States{};
    GITerrainClipmapGPUParams Params{};

    CpuClipmapStorage()
    {
        for (uint32_t lv = 0u; lv < kGITerrainClipmapLevels; ++lv)
        {
            Base[lv].assign(static_cast<size_t>(kGITerrainClipmapRes) * kGITerrainClipmapRes, {});
            for (uint32_t mip = 0u; mip < kGITerrainClipmapMinMaxMips; ++mip)
            {
                const uint32_t dim = std::max(kGITerrainClipmapMinMaxRes >> mip, 1u);
                MinMax[lv][mip].assign(static_cast<size_t>(dim) * dim,
                                       {kGITerrainClipmapInvalidMinH, kGITerrainClipmapInvalidMaxH});
            }
        }
    }

    void ApplyPlan(const GITerrainClipmapUpdatePlan& plan, const SyntheticHeightField& field,
                   const PlanarTerrainBounds& bounds,
                   const std::function<ColorLinear(float, float)>& colorFn)
    {
        for (const GITerrainClipmapBakeRect& rect : plan.Rects)
        {
            for (uint32_t lz = 0u; lz < rect.Height; ++lz)
            {
                for (uint32_t lx = 0u; lx < rect.Width; ++lx)
                {
                    const uint32_t sx = (rect.StorageOriginX + lx) & kGITerrainClipmapResMask;
                    const uint32_t sz = (rect.StorageOriginZ + lz) & kGITerrainClipmapResMask;
                    const float localX = rect.TerrainLocalOriginX + static_cast<float>(lx) * rect.TexelSize;
                    const float localZ = rect.TerrainLocalOriginZ + static_cast<float>(lz) * rect.TexelSize;
                    const float eps = std::max(1e-4f * rect.TexelSize, 1e-4f);
                    const bool valid = localX >= -eps && localX <= bounds.CasterSizeX + eps && localZ >= -eps &&
                                       localZ <= bounds.CasterSizeZ + eps;
                    float h = 0.0f;
                    ColorLinear col(0.0f, 0.0f, 0.0f, 1.0f);
                    if (valid)
                    {
                        const float wx = static_cast<float>(bounds.TerrainX) + localX;
                        const float wz = static_cast<float>(bounds.TerrainZ) + localZ;
                        h = field.Sample(wx, wz);
                        col = colorFn(wx, wz);
                    }
                    Base[rect.Level][static_cast<size_t>(sz) * kGITerrainClipmapRes + sx] =
                        PackGITerrainClipmapTexel(h, col, valid);
                }
            }
        }
        RebuildMinMax(plan.DirtyLevelMask);
    }

    void RebuildMinMax(uint32_t dirtyLevelMask)
    {
        for (uint32_t lv = 0u; lv < kGITerrainClipmapLevels; ++lv)
        {
            if (((dirtyLevelMask >> lv) & 1u) == 0u)
                continue;
            // Mip 0: 3x3 conservative footprint over base clipmap.
            for (uint32_t y = 0u; y < kGITerrainClipmapMinMaxRes; ++y)
            {
                for (uint32_t x = 0u; x < kGITerrainClipmapMinMaxRes; ++x)
                {
                    float minH = kGITerrainClipmapInvalidMinH;
                    float maxH = kGITerrainClipmapInvalidMaxH;
                    for (uint32_t dz = 0u; dz < 3u; ++dz)
                    {
                        for (uint32_t dx = 0u; dx < 3u; ++dx)
                        {
                            const uint32_t sx = (x * 2u + dx) & kGITerrainClipmapResMask;
                            const uint32_t sz = (y * 2u + dz) & kGITerrainClipmapResMask;
                            float h = 0.0f;
                            ColorLinear col{};
                            bool valid = false;
                            UnpackGITerrainClipmapTexel(
                                Base[lv][static_cast<size_t>(sz) * kGITerrainClipmapRes + sx], h, col, valid);
                            if (valid)
                            {
                                minH = std::min(minH, h);
                                maxH = std::max(maxH, h);
                            }
                        }
                    }
                    MinMax[lv][0][static_cast<size_t>(y) * kGITerrainClipmapMinMaxRes + x] = {minH, maxH};
                }
            }
            for (uint32_t mip = 1u; mip < kGITerrainClipmapMinMaxMips; ++mip)
            {
                const uint32_t srcDim = std::max(kGITerrainClipmapMinMaxRes >> (mip - 1u), 1u);
                const uint32_t dstDim = std::max(kGITerrainClipmapMinMaxRes >> mip, 1u);
                for (uint32_t y = 0u; y < dstDim; ++y)
                {
                    for (uint32_t x = 0u; x < dstDim; ++x)
                    {
                        float minH = kGITerrainClipmapInvalidMinH;
                        float maxH = kGITerrainClipmapInvalidMaxH;
                        for (uint32_t dz = 0u; dz < 2u; ++dz)
                        {
                            for (uint32_t dx = 0u; dx < 2u; ++dx)
                            {
                                const auto c = MinMax[lv][mip - 1u][static_cast<size_t>(y * 2u + dz) * srcDim +
                                                                    (x * 2u + dx)];
                                if (c.x <= c.y)
                                {
                                    minH = std::min(minH, c.x);
                                    maxH = std::max(maxH, c.y);
                                }
                            }
                        }
                        MinMax[lv][mip][static_cast<size_t>(y) * dstDim + x] = {minH, maxH};
                    }
                }
            }
        }
    }
};

const CpuClipmapStorage* gCpuClipmap = nullptr;

namespace MarchShader
{
using GameEngine::GlslShim::abs;
using GameEngine::GlslShim::clamp;
using GameEngine::GlslShim::dot;
using GameEngine::GlslShim::floatBitsToUint;
using GameEngine::GlslShim::floor;
using GameEngine::GlslShim::max;
using GameEngine::GlslShim::min;
using GameEngine::GlslShim::mix;
using GameEngine::GlslShim::normalize;
using GameEngine::GlslShim::sqrt;
using GameEngine::GlslShim::uint;
using GameEngine::GlslShim::uintBitsToFloat;
using GameEngine::GlslShim::unpackUnorm4x8;
using GameEngine::GlslShim::uvec2;
using GameEngine::GlslShim::vec2;
using GameEngine::GlslShim::vec3;
using GameEngine::GlslShim::vec4;

uvec2 GE_GIClipmapFetchBase(int level, int sx, int sz)
{
    const GITerrainClipmapTexel t = gCpuClipmap->Base[static_cast<size_t>(level)]
                                                     [static_cast<size_t>(sz) * kGITerrainClipmapRes +
                                                      static_cast<size_t>(sx)];
    return {t.HeightBits, t.ColorAndValid};
}

vec2 GE_GIClipmapFetchMinMax(int level, int mip, int mx, int mz)
{
    const uint32_t dim = std::max(kGITerrainClipmapMinMaxRes >> static_cast<uint32_t>(mip), 1u);
    const auto v = gCpuClipmap->MinMax[static_cast<size_t>(level)][static_cast<size_t>(mip)]
                                      [static_cast<size_t>(mz) * dim + static_cast<size_t>(mx)];
    return {v.x, v.y};
}

#include "GITerrainMarchExtracted.h"
} // namespace MarchShader

static_assert(static_cast<uint32_t>(MarchShader::kGE_GIClipmapDefaultMaxMarchSteps) == kGITerrainClipmapMaxMarchSteps,
              "GLSL default max march steps must match kGITerrainClipmapMaxMarchSteps");

MarchShader::GE_GITerrainClipmapDesc MakeShaderDesc(
    const GITerrainClipmapGPUParams& p, int maxSteps = static_cast<int>(kGITerrainClipmapMaxMarchSteps))
{
    MarchShader::GE_GITerrainClipmapDesc d{};
    d.LevelCount = static_cast<int>(p.LevelCount);
    d.MaxMarchSteps = maxSteps;
    for (uint32_t i = 0u; i < kGITerrainClipmapLevels; ++i)
    {
        const auto& v = p.LevelOriginRelXZTexel[i];
        d.LevelOriginRelXZTexel[i] = {v.x, v.y, v.z, v.w};
        d.LevelStorageOriginX[i] = p.LevelStorageOrigin[i].OriginX;
        d.LevelStorageOriginZ[i] = p.LevelStorageOrigin[i].OriginZ;
    }
    d.CurvatureParams = {p.CurvatureParams.x, p.CurvatureParams.y, p.CurvatureParams.z, p.CurvatureParams.w};
    d.TangentRight = {p.TangentRight.x, p.TangentRight.y, p.TangentRight.z, p.TangentRight.w};
    d.TangentUp = {p.TangentUp.x, p.TangentUp.y, p.TangentUp.z, p.TangentUp.w};
    d.TangentForward = {p.TangentForward.x, p.TangentForward.y, p.TangentForward.z, p.TangentForward.w};
    return d;
}

// Native headless device (Metal on macOS, Vulkan on desktop, honoring GE_GFX_API) with validation enabled.
std::unique_ptr<IDevice> MakeNativeHeadlessDevice()
{
    DeviceDesc dd{};
    dd.preferredAPI = GraphicsAPI::Auto;
    dd.enableDynamicRendering = true;
    dd.enableDebugLayer = true;
    auto device = DeviceFactory::CreateDevice(dd);
    if (!device || !device->Initialize(dd))
        return nullptr;
    return device;
}

struct LoadedComputeKernel
{
    std::unique_ptr<ShaderMeta> Meta;
    DescriptorSetLayoutDesc Set0Layout{};
    ComputePipelineId PipelineId{};
    PipelineHandle Pipeline{};
};

bool LoadKernelFromOutputDir(IDevice& device, const char* stem, LoadedComputeKernel& out)
{
    const std::string pkgPath = (GameEngine::CBTTerrain::Test::ShaderOutputDir() / (std::string(stem) + ".shaderpkg")).string();
    ShaderPackage pkg{};
    std::string err;
    if (!LoadShaderPkg(pkgPath, device.PreferredShaderSource(), pkg, &err))
        return false;
    auto cs = pkg.stageBytes.find("cs");
    if (cs == pkg.stageBytes.end() || cs->second.empty())
        return false;
    out.Meta = std::make_unique<ShaderMeta>(std::move(pkg.meta));
    ComputePipelineDesc cd{};
    cd.ComputeShader = std::make_shared<const std::vector<uint8_t>>(std::move(cs->second));
    cd.DebugName = stem;
    std::string metaErr;
    if (!MaterialHelper::ApplyShaderMetaToComputeDesc(
            device, *out.Meta, cd, MaterialBuilder::MergeMode::Auto, {true, 128},
            [&out](uint32_t setIndex, DescriptorSetLayoutDesc& layout)
            {
                if (setIndex == 0u)
                    out.Set0Layout = layout;
            },
            &metaErr))
        return false;
    out.PipelineId = device.InternComputePipeline(std::move(cd));
    out.Pipeline = device.GetOrCreateComputePipeline(out.PipelineId);
    return out.Pipeline.IsValid();
}

struct alignas(16) Uvec4Gpu
{
    uint32_t X = 0u, Y = 0u, Z = 0u, W = 0u;
};

struct alignas(16) BakeParamsGpu
{
    Uvec4Gpu Rect{};
    Uvec4Gpu Mode{};
    GameEngine::Mathematics::Vector4 LocalOriginTexel{};
    GameEngine::Mathematics::Vector4 TerrainBounds{};
    GameEngine::Mathematics::Vector4 HeightAndFallback{};
    GameEngine::Mathematics::Vector4 FallbackColor{};
    Uvec4Gpu AtlasParams0{};
    Uvec4Gpu AtlasParams1{};
    Uvec4Gpu AtlasColorBindless{};
    GameEngine::Mathematics::Vector4 PlanetRelief{};
    GameEngine::Mathematics::Vector4 TangentRight{1.0f, 0.0f, 0.0f, 0.0f};
    GameEngine::Mathematics::Vector4 TangentUp{0.0f, 1.0f, 0.0f, 0.0f};
    GameEngine::Mathematics::Vector4 TangentForward{0.0f, 0.0f, 1.0f, 0.0f};
};
static_assert(sizeof(BakeParamsGpu) == 208u);

struct alignas(16) MinMaxParamsGpu
{
    Uvec4Gpu Params{};
};

struct alignas(16) ProbeUBO
{
    Uvec4Gpu Header{};
    std::array<GameEngine::Mathematics::Vector4, kGITerrainClipmapLevels> LevelOriginRelXZTexel{};
    std::array<Uvec4Gpu, kGITerrainClipmapLevels> LevelStorageOrigin{};
    GameEngine::Mathematics::Vector4 CurvatureParams{};
    GameEngine::Mathematics::Vector4 TangentRight{1.0f, 0.0f, 0.0f, 0.0f};
    GameEngine::Mathematics::Vector4 TangentUp{0.0f, 1.0f, 0.0f, 0.0f};
    GameEngine::Mathematics::Vector4 TangentForward{0.0f, 0.0f, 1.0f, 0.0f};
    Uvec4Gpu ProbeCount{};
};
static_assert(offsetof(ProbeUBO, ProbeCount) == sizeof(GITerrainClipmapGPUParams));

struct alignas(16) ProbeRayInputGpu
{
    GameEngine::Mathematics::Vector4 OriginTMin{};
    GameEngine::Mathematics::Vector4 DirTMax{};
};

struct alignas(16) ProbeRayOutputGpu
{
    GameEngine::Mathematics::Vector4 NormalHitT{};
    GameEngine::Mathematics::Vector4 ColorKind{};
    Uvec4Gpu Meta{}; // x = hitKind (0=miss,1=terrain,2=water), y = hitLevel, z = steps, w = stepCapHit
};

ColorLinear SampleSyntheticTerrainColor(float x, float z)
{
    return ColorLinear(x > 0.0f ? 0.6f : 0.2f, z > 0.0f ? 0.5f : 0.3f, 0.25f, 1.0f);
}

void AppendNormalizedProbeRay(std::vector<ProbeRayInputGpu>& rays, GameEngine::Mathematics::Vector3 origin,
                              GameEngine::Mathematics::Vector3 dir, float tMin, float tMax)
{
    const float len = std::sqrt(dir.x * dir.x + dir.y * dir.y + dir.z * dir.z);
    rays.push_back({{origin.x, origin.y, origin.z, tMin}, {dir.x / len, dir.y / len, dir.z / len, tMax}});
}

} // namespace

TEST(GITerrainClipmapTests, VramBudgetIsExactSixMiBAndTexelPackingRoundTrips)
{
    EXPECT_EQ(GITerrainClipmapBaseBytes(), 4718592ull);    // 4.50 MiB exact
    EXPECT_EQ(GITerrainClipmapMinMaxBytes(), 1572840ull);  // 1.499977 MiB exact
    EXPECT_EQ(GITerrainClipmapTotalBytes(), 6291432ull);   // 5.999977 MiB <= 6.00 MiB
    EXPECT_LE(GITerrainClipmapTotalBytes(), kGITerrainClipmapMaxBytes);

    // Reach at level 8: 256 m texels x 128 half-span = 32,768 m (32 km).
    EXPECT_FLOAT_EQ(GITerrainClipmapLevelTexelSize(0u), 1.0f);
    EXPECT_FLOAT_EQ(GITerrainClipmapLevelTexelSize(8u), 256.0f);

    const ColorLinear srcColor(0.25f, 0.50f, 0.75f, 1.0f);
    const GITerrainClipmapTexel packed = PackGITerrainClipmapTexel(-42.375f, srcColor, true);
    float outH = 0.0f;
    ColorLinear outColor{};
    bool outValid = false;
    UnpackGITerrainClipmapTexel(packed, outH, outColor, outValid);
    EXPECT_FLOAT_EQ(outH, -42.375f);
    EXPECT_TRUE(outValid);
    EXPECT_NEAR(outColor.r, srcColor.r, 1.0f / 255.0f);
    EXPECT_NEAR(outColor.g, srcColor.g, 1.0f / 255.0f);
    EXPECT_NEAR(outColor.b, srcColor.b, 1.0f / 255.0f);

    const GITerrainClipmapTexel invalidTex = PackGITerrainClipmapTexel(0.0f, ColorLinear(1.0f, 1.0f, 1.0f, 1.0f), false);
    UnpackGITerrainClipmapTexel(invalidTex, outH, outColor, outValid);
    EXPECT_FALSE(outValid);
}

TEST(GITerrainClipmapTests, ToroidalScrollAndDirtyRectPreserveUntouchedTexels)
{
    PlanarTerrainBounds bounds{};
    bounds.TerrainX = -256.0;
    bounds.TerrainZ = -256.0;
    bounds.BaseY = 0.0;
    bounds.SizeX = 512.0f;
    bounds.SizeZ = 512.0f;
    bounds.CasterSizeX = 512.0f;
    bounds.CasterSizeZ = 512.0f;
    bounds.HeightScale = 1.0f;

    const SyntheticHeightField field =
        MakeField(512u, 512.0f, -256.0f, -256.0f, [](float x, float z) { return 0.05f * x - 0.03f * z + 10.0f; });

    CpuClipmapStorage storage;
    const auto colorFn = [](float, float) { return ColorLinear(0.3f, 0.4f, 0.2f, 1.0f); };
    // Start at (10.0, 10.0) so scrolling (+3, -2) to (13.0, 8.0) moves fine levels without crossing 0 for L8.
    const GITerrainClipmapUpdatePlan initPlan =
        PlanGITerrainClipmapUpdate(storage.States, 10.0, 10.0, bounds, {}, true);
    EXPECT_EQ(initPlan.Rects.size(), kGITerrainClipmapLevels);
    EXPECT_EQ(initPlan.DirtyLevelMask, (1u << kGITerrainClipmapLevels) - 1u);
    storage.ApplyPlan(initPlan, field, bounds, colorFn);

    // Stationary anchor with empty dirty rect does zero work.
    const GITerrainClipmapUpdatePlan idlePlan =
        PlanGITerrainClipmapUpdate(storage.States, 10.4, 10.6, bounds, {}, false);
    EXPECT_FALSE(idlePlan.HasWork());
    EXPECT_EQ(idlePlan.DirtyLevelMask, 0u);

    // Scroll by (+3 m, -2 m): L0 scrolls (+3, -2), L1 scrolls (+1, -1), L8 (256 m texels) remains stationary.
    std::vector<GITerrainClipmapTexel> beforeL0 = storage.Base[0];
    const auto prevStateL0 = storage.States[0];
    const GITerrainClipmapUpdatePlan scrollPlan =
        PlanGITerrainClipmapUpdate(storage.States, 13.0, 8.0, bounds, {}, false);
    EXPECT_TRUE(scrollPlan.HasWork());
    EXPECT_NE(scrollPlan.DirtyLevelMask & 1u, 0u);
    EXPECT_EQ(scrollPlan.DirtyLevelMask & (1u << 8u), 0u);

    // Stamp touched texels from scrollPlan on L0 and verify untouched storage slots remain bit-exact.
    std::vector<uint8_t> touchedL0(static_cast<size_t>(kGITerrainClipmapRes) * kGITerrainClipmapRes, 0u);
    uint32_t touchedCount = 0u;
    for (const GITerrainClipmapBakeRect& rect : scrollPlan.Rects)
    {
        if (rect.Level != 0u)
            continue;
        for (uint32_t lz = 0u; lz < rect.Height; ++lz)
        {
            for (uint32_t lx = 0u; lx < rect.Width; ++lx)
            {
                const uint32_t sx = (rect.StorageOriginX + lx) & kGITerrainClipmapResMask;
                const uint32_t sz = (rect.StorageOriginZ + lz) & kGITerrainClipmapResMask;
                const size_t idx = static_cast<size_t>(sz) * kGITerrainClipmapRes + sx;
                EXPECT_EQ(touchedL0[idx], 0u) << "scroll stripes must not overlap";
                touchedL0[idx] = 1u;
                ++touchedCount;
            }
        }
    }
    // Exposed texels for (+3, -2) on 256x256 = 3*256 + 2*(256-3) = 768 + 506 = 1274 texels (1.9% of level).
    EXPECT_EQ(touchedCount, 3u * 256u + 2u * 253u);

    storage.ApplyPlan(scrollPlan, field, bounds, colorFn);
    for (size_t idx = 0u; idx < beforeL0.size(); ++idx)
    {
        if (touchedL0[idx] == 0u)
        {
            EXPECT_EQ(storage.Base[0][idx].HeightBits, beforeL0[idx].HeightBits);
            EXPECT_EQ(storage.Base[0][idx].ColorAndValid, beforeL0[idx].ColorAndValid);
        }
    }
    // Verify newly-exposed texels hold exact world height for their new integer grid coords.
    const int64_t newGx = prevStateL0.OriginX + 256;
    const int64_t newGz = prevStateL0.OriginZ;
    const uint32_t checkSx = static_cast<uint32_t>(newGx) & kGITerrainClipmapResMask;
    const uint32_t checkSz = static_cast<uint32_t>(newGz) & kGITerrainClipmapResMask;
    float gotH = 0.0f;
    ColorLinear gotC{};
    bool gotValid = false;
    UnpackGITerrainClipmapTexel(storage.Base[0][static_cast<size_t>(checkSz) * kGITerrainClipmapRes + checkSx], gotH,
                                gotC, gotValid);
    EXPECT_TRUE(gotValid);
    EXPECT_NEAR(gotH, field.Sample(static_cast<float>(newGx), static_cast<float>(newGz)), 1e-4f);

    // Dirty terrain edit rect only updates texels intersecting the dirty UV region.
    beforeL0 = storage.Base[0];
    const GITerrainClipmapDirtyUV dirty{0.48f, 0.48f, 0.52f, 0.52f};
    const GITerrainClipmapUpdatePlan dirtyPlan =
        PlanGITerrainClipmapUpdate(storage.States, 13.0, 8.0, bounds, dirty, false);
    EXPECT_TRUE(dirtyPlan.HasWork());
    std::vector<uint8_t> dirtyMaskL0(static_cast<size_t>(kGITerrainClipmapRes) * kGITerrainClipmapRes, 0u);
    for (const GITerrainClipmapBakeRect& rect : dirtyPlan.Rects)
    {
        if (rect.Level != 0u)
            continue;
        EXPECT_LT(rect.Width, kGITerrainClipmapRes);
        EXPECT_LT(rect.Height, kGITerrainClipmapRes);
        for (uint32_t lz = 0u; lz < rect.Height; ++lz)
            for (uint32_t lx = 0u; lx < rect.Width; ++lx)
                dirtyMaskL0[static_cast<size_t>((rect.StorageOriginZ + lz) & kGITerrainClipmapResMask) *
                                kGITerrainClipmapRes +
                            ((rect.StorageOriginX + lx) & kGITerrainClipmapResMask)] = 1u;
    }
    const SyntheticHeightField editedField =
        MakeField(512u, 512.0f, -256.0f, -256.0f, [](float x, float z) { return 0.05f * x - 0.03f * z + 25.0f; });
    storage.ApplyPlan(dirtyPlan, editedField, bounds, colorFn);
    for (size_t idx = 0u; idx < beforeL0.size(); ++idx)
    {
        if (dirtyMaskL0[idx] == 0u)
            EXPECT_EQ(storage.Base[0][idx].HeightBits, beforeL0[idx].HeightBits);
    }

    // Combined scroll + dirty edit produces strictly disjoint L0 bake rects (no intra-pass WAW hazard).
    const GITerrainClipmapDirtyUV wideDirty{0.0f, 0.0f, 1.0f, 1.0f};
    const GITerrainClipmapUpdatePlan comboPlan =
        PlanGITerrainClipmapUpdate(storage.States, 15.0, 6.0, bounds, wideDirty, false);
    std::vector<uint8_t> comboTouchedL0(static_cast<size_t>(kGITerrainClipmapRes) * kGITerrainClipmapRes, 0u);
    for (const GITerrainClipmapBakeRect& rect : comboPlan.Rects)
    {
        if (rect.Level != 0u)
            continue;
        for (uint32_t lz = 0u; lz < rect.Height; ++lz)
        {
            for (uint32_t lx = 0u; lx < rect.Width; ++lx)
            {
                const size_t idx = static_cast<size_t>((rect.StorageOriginZ + lz) & kGITerrainClipmapResMask) *
                                       kGITerrainClipmapRes +
                                   ((rect.StorageOriginX + lx) & kGITerrainClipmapResMask);
                EXPECT_EQ(comboTouchedL0[idx], 0u) << "scroll stripes and dirty rect must not overlap";
                comboTouchedL0[idx] = 1u;
            }
        }
    }

    // Non-finite anchors and non-positive baseTexelSize are rejected cleanly.
    const float nanVal = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(PlanGITerrainClipmapUpdate(storage.States, nanVal, 0.0, bounds, {}, false).HasWork());
    EXPECT_EQ(BuildGITerrainClipmapGPUParams(storage.States, nanVal, 0.0).LevelCount, 0u);
    EXPECT_EQ(BuildGITerrainClipmapGPUParams(storage.States, 0.0, 0.0, 0.0f).LevelCount, 0u);
}

TEST(GITerrainClipmapTests, CpuExtractedMarchMatchesDenseMarchLitWithinOneTexelAndNeverLeaksOnStepCap)
{
    // 600 m terrain spanning L0 (+/-127.5 m), L1 (+/-255 m), and L2 (+/-510 m) with ridge, cliff, and valley.
    constexpr float kSize = 600.0f;
    constexpr float kOrigin = -300.0f;
    const SyntheticHeightField field = MakeField(600u, kSize, kOrigin, kOrigin, [](float x, float z) {
        const float ridge = 24.0f * std::exp(-0.5f * (x - 40.0f) * (x - 40.0f) / 144.0f);
        const float cliff = x < -60.0f ? 18.0f : 0.0f;
        const float farPeak = 45.0f * std::exp(-0.5f * ((x - 210.0f) * (x - 210.0f) + (z - 30.0f) * (z - 30.0f)) / 900.0f);
        const float wave = 4.0f * std::sin(0.04f * z);
        return ridge + cliff + farPeak + wave;
    });

    PlanarTerrainBounds bounds{};
    bounds.TerrainX = kOrigin;
    bounds.TerrainZ = kOrigin;
    bounds.BaseY = 0.0;
    bounds.SizeX = kSize;
    bounds.SizeZ = kSize;
    bounds.CasterSizeX = kSize;
    bounds.CasterSizeZ = kSize;
    bounds.HeightScale = 1.0f;

    CpuClipmapStorage storage;
    const GITerrainClipmapUpdatePlan plan = PlanGITerrainClipmapUpdate(storage.States, 0.0, 0.0, bounds, {}, true);
    storage.ApplyPlan(plan, field, bounds, SampleSyntheticTerrainColor);
    storage.Params = BuildGITerrainClipmapGPUParams(storage.States, 0.0, 0.0);

    gCpuClipmap = &storage;
    const MarchShader::GE_GITerrainClipmapDesc desc = MakeShaderDesc(storage.Params);

    double sumErrorTexels = 0.0;
    float maxErrorTexels = 0.0f;
    uint32_t rayCount = 0u;
    uint32_t hitsChecked = 0u;
    uint32_t multiLevelHits = 0u;
    uint32_t missesChecked = 0u;
    uint32_t allowedCapHits = 0u;

    // Test grid of origins and ray directions across ridges, valleys, cliffs, and L0->L1->L2 far peaks.
    const std::array<GameEngine::Mathematics::Vector3, 5> origins = {
        GameEngine::Mathematics::Vector3(-20.0f, field.Sample(-20.0f, 0.0f) + 2.0f, 0.0f),
        GameEngine::Mathematics::Vector3(10.0f, field.Sample(10.0f, -20.0f) + 5.0f, -20.0f),
        GameEngine::Mathematics::Vector3(-90.0f, field.Sample(-90.0f, 15.0f) + 3.0f, 15.0f),
        GameEngine::Mathematics::Vector3(0.0f, 35.0f, 0.0f),
        GameEngine::Mathematics::Vector3(-10.0f, 12.0f, 30.0f),
    };
    const std::array<float, 8> azimuthDegs = {0.0f, 15.0f, 45.0f, 90.0f, 135.0f, 180.0f, 225.0f, 315.0f};
    const std::array<float, 5> pitchDegs = {-25.0f, -10.0f, 2.0f, 8.0f, 35.0f};

    for (const auto& origin : origins)
    {
        for (float az : azimuthDegs)
        {
            for (float pitch : pitchDegs)
            {
                ++rayCount;
                const float a = az * GameEngine::Mathematics::Pi / 180.0f;
                const float p = pitch * GameEngine::Mathematics::Pi / 180.0f;
                const GameEngine::Mathematics::Vector3 dir(std::cos(p) * std::cos(a), std::sin(p),
                                                           std::cos(p) * std::sin(a));
                const DenseMarchHit ref = DenseCpuMarch(field, origin, dir, 0.1f, 350.0f, 1.0f / 64.0f);
                const MarchShader::GE_GITerrainMarchHit got =
                    MarchShader::GE_GITerrainMarch(desc, {origin.x, origin.y, origin.z}, {dir.x, dir.y, dir.z}, 0.1f,
                                                   350.0f);

                if (ref.Hit && got.Hit && !got.StepCapHit)
                {
                    const float levelTexel = GITerrainClipmapLevelTexelSize(static_cast<uint32_t>(got.HitLevel));
                    const float errTexels = std::fabs(got.HitT - ref.HitT) / levelTexel;
                    const float refX = origin.x + dir.x * ref.HitT;
                    const float refZ = origin.z + dir.z * ref.HitT;
                    const float gotX = origin.x + dir.x * got.HitT;
                    const float gotZ = origin.z + dir.z * got.HitT;
                    const float refHAtGot = field.Sample(gotX, gotZ);
                    const float gotY = origin.y + dir.y * got.HitT;
                    if (got.HitLevel == 0)
                    {
                        EXPECT_LE(errTexels, 1.0f)
                            << "L0 march hit error > 1 texel at origin=(" << origin.x << "," << origin.y << ","
                            << origin.z << ") az=" << az << " pitch=" << pitch << " refT=" << ref.HitT
                            << " gotT=" << got.HitT << " gotY=" << gotY << " fieldAtGot=" << refHAtGot
                            << " fieldAtRef=" << field.Sample(refX, refZ);
                    }
                    else
                    {
                        EXPECT_LE(std::fabs(gotY - refHAtGot), levelTexel)
                            << "multi-level hit vertical error > 1 texel";
                        ++multiLevelHits;
                    }
                    maxErrorTexels = std::max(maxErrorTexels, errTexels);
                    sumErrorTexels += errTexels;
                    ++hitsChecked;
                    EXPECT_GT(got.NormalWS.y, 0.0f);
                    EXPECT_GT(got.BaseColor.x + got.BaseColor.y + got.BaseColor.z, 0.1f);
                }
                else if (got.Hit && got.StepCapHit)
                {
                    EXPECT_FLOAT_EQ(got.BaseColor.x, 0.0f);
                    EXPECT_FLOAT_EQ(got.BaseColor.y, 0.0f);
                    EXPECT_FLOAT_EQ(got.BaseColor.z, 0.0f);
                    ++allowedCapHits;
                }
                else if (!ref.Hit && !got.Hit)
                {
                    ++missesChecked;
                }
                else if (ref.Hit && !got.Hit)
                {
                    // Never allow a false miss when the ray penetrates clearly below the surface (> 0.5 m).
                    const float deepT = std::min(ref.HitT + 2.0f, 350.0f);
                    const float deepX = origin.x + dir.x * deepT;
                    const float deepZ = origin.z + dir.z * deepT;
                    const float deepY = origin.y + dir.y * deepT;
                    const bool clearlyOccluded = field.Inside(deepX, deepZ) && (field.Sample(deepX, deepZ) - deepY > 0.5f);
                    EXPECT_FALSE(clearlyOccluded) << "march leaked through terrain at az=" << az << " pitch=" << pitch;
                }
                else
                {
                    ADD_FAILURE() << "false terrain hit where reference missed at az=" << az << " pitch=" << pitch
                                  << " gotT=" << got.HitT;
                }
            }
        }
    }

    EXPECT_GT(hitsChecked, 60u);
    EXPECT_GT(multiLevelHits, 0u) << "expected multi-level L0->L1/L2 far hits to be exercised";
    EXPECT_GT(missesChecked, 20u);
    EXPECT_EQ(hitsChecked + missesChecked + allowedCapHits, rayCount);

    // Grazing step-cap test: very small MaxMarchSteps must return a conservative dark hit (never leak).
    const MarchShader::GE_GITerrainClipmapDesc tinyBudgetDesc = MakeShaderDesc(storage.Params, 3);
    const MarchShader::GE_GITerrainMarchHit capHit =
        MarchShader::GE_GITerrainMarch(tinyBudgetDesc, {0.0f, 25.0f, 0.0f}, {1.0f, -0.02f, 0.0f}, 0.1f, 300.0f);
    EXPECT_TRUE(capHit.Hit);
    EXPECT_TRUE(capHit.StepCapHit);
    EXPECT_FLOAT_EQ(capHit.BaseColor.x, 0.0f);
    EXPECT_FLOAT_EQ(capHit.BaseColor.y, 0.0f);
    EXPECT_FLOAT_EQ(capHit.BaseColor.z, 0.0f);

    const double meanErrTexels = hitsChecked > 0u ? (sumErrorTexels / static_cast<double>(hitsChecked)) : 0.0;
    ::testing::Test::RecordProperty("CpuMarchHits", std::to_string(hitsChecked));
    ::testing::Test::RecordProperty("CpuMarchMultiLevelHits", std::to_string(multiLevelHits));
    ::testing::Test::RecordProperty("CpuMarchMisses", std::to_string(missesChecked));
    ::testing::Test::RecordProperty("CpuMarchCapHits", std::to_string(allowedCapHits));
    ::testing::Test::RecordProperty("CpuMarchMeanErrTexels", std::to_string(meanErrTexels));
    ::testing::Test::RecordProperty("CpuMarchMaxErrTexels", std::to_string(maxErrorTexels));
    Logger::Log::Info(
        "GITerrainClipmapTests CPU march: hits={} multiLevel={} misses={} capHits={} meanErr={:.4f} maxErr={:.4f}",
        hitsChecked, multiLevelHits, missesChecked, allowedCapHits, meanErrTexels, maxErrorTexels);
}

TEST(GITerrainClipmapTests, ShallowBoundaryEntryAtPlusXAndPlusZAndLargeTProgressWithoutLeak)
{
    // Flat elevated plateau (h = 10 m) covering +/-32000 m so both L0 +X/+Z faces and L8 large-t hit cleanly.
    constexpr float kSize = 64000.0f;
    constexpr float kOrigin = -32000.0f;
    const SyntheticHeightField plateau =
        MakeField(64u, kSize, kOrigin, kOrigin, [](float, float) { return 10.0f; });

    PlanarTerrainBounds bounds{};
    bounds.TerrainX = kOrigin;
    bounds.TerrainZ = kOrigin;
    bounds.BaseY = 0.0;
    bounds.SizeX = kSize;
    bounds.SizeZ = kSize;
    bounds.CasterSizeX = kSize;
    bounds.CasterSizeZ = kSize;
    bounds.HeightScale = 1.0f;

    CpuClipmapStorage storage;
    const auto colorFn = [](float, float) { return ColorLinear(0.3f, 0.5f, 0.2f, 1.0f); };
    const GITerrainClipmapUpdatePlan plan = PlanGITerrainClipmapUpdate(storage.States, 0.0, 0.0, bounds, {}, true);
    storage.ApplyPlan(plan, plateau, bounds, colorFn);
    storage.Params = BuildGITerrainClipmapGPUParams(storage.States, 0.0, 0.0);
    gCpuClipmap = &storage;

    // L0 covers [-128, +127] in X and Z (255 cells); rays that enter on the +X/+Z faces start inside L0.
    MarchShader::GE_GITerrainClipmapDesc l0OnlyDesc = MakeShaderDesc(storage.Params);
    l0OnlyDesc.LevelCount = 1;

    // Grazing ray entering L0 on the +X face (x = +127.0) with tiny inward dir.x (-1e-5) heading toward y = 10.
    const float invLen = 1.0f / std::sqrt(1e-10f + 0.05f * 0.05f + 1.0f);
    const MarchShader::vec3 dirPlusX{-1e-5f * invLen, -0.05f * invLen, 1.0f * invLen};
    const float expectedT = (12.0f - 10.0f) / (-dirPlusX.y);
    const MarchShader::GE_GITerrainMarchHit hitPlusX =
        MarchShader::GE_GITerrainMarch(l0OnlyDesc, {127.0f, 12.0f, -60.0f}, dirPlusX, 0.01f, 200.0f);
    EXPECT_TRUE(hitPlusX.Hit) << "shallow ray entering L0 at +X leaked past terrain";
    EXPECT_FALSE(hitPlusX.StepCapHit);
    EXPECT_NEAR(hitPlusX.HitT, expectedT, 1.0f);

    // Symmetrical grazing ray entering L0 on the +Z face (z = +127.0) with tiny inward dir.z (-1e-5).
    const MarchShader::vec3 dirPlusZ{1.0f * invLen, -0.05f * invLen, -1e-5f * invLen};
    const MarchShader::GE_GITerrainMarchHit hitPlusZ =
        MarchShader::GE_GITerrainMarch(l0OnlyDesc, {-60.0f, 12.0f, 127.0f}, dirPlusZ, 0.01f, 200.0f);
    EXPECT_TRUE(hitPlusZ.Hit) << "shallow ray entering L0 at +Z leaked past terrain";
    EXPECT_FALSE(hitPlusZ.StepCapHit);
    EXPECT_NEAR(hitPlusZ.HitT, expectedT, 1.0f);

    // Large-t progression (t ~ 30000 m across L8): stepEps scales with abs(t) so float32 never stalls.
    const MarchShader::GE_GITerrainClipmapDesc fullDesc = MakeShaderDesc(storage.Params);
    const float largeInvLen = 1.0f / std::sqrt(1.0f + 0.02f * 0.02f);
    const MarchShader::vec3 largeDir{1.0f * largeInvLen, -0.02f * largeInvLen, 0.0f};
    const float expectedLargeT = (610.0f - 10.0f) / (-largeDir.y); // ~30006 m
    const MarchShader::GE_GITerrainMarchHit hitLargeT =
        MarchShader::GE_GITerrainMarch(fullDesc, {-30000.0f, 610.0f, 0.0f}, largeDir, 28000.0f, 31500.0f);
    EXPECT_TRUE(hitLargeT.Hit) << "large-t ray must progress cleanly without stalling";
    EXPECT_FALSE(hitLargeT.StepCapHit);
    EXPECT_NEAR(hitLargeT.HitT, expectedLargeT, 256.0f);
}

TEST(GITerrainClipmapTests, GpuBakeMinMaxAndMarchMatchCpuOracleOnRealDevice)
{
    const GameEngine::Rendering::Tests::ScopedEnvVar headlessEnv("GE_HEADLESS_TEST", "1");
    const GameEngine::Rendering::Tests::ScopedEnvVar validationAssertEnv("GE_VK_VALIDATION_ASSERT", "0");
    auto device = MakeNativeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "no native headless GPU device";

    struct GpuTestCleanup
    {
        IDevice* Dev = nullptr;
        std::vector<DescriptorSetHandle> DescriptorSets;
        std::vector<BufferHandle> Buffers;
        std::vector<SamplerHandle> Samplers;
        std::vector<TextureViewHandle> TextureViews;
        std::vector<TextureHandle> Textures;

        ~GpuTestCleanup()
        {
            if (!Dev)
                return;
            for (DescriptorSetHandle ds : DescriptorSets)
                if (ds.IsValid())
                    Dev->DestroyDescriptorSet(ds);
            for (BufferHandle b : Buffers)
                if (b.IsValid())
                    Dev->DestroyBuffer(b);
            for (SamplerHandle s : Samplers)
                if (s.IsValid())
                    Dev->DestroySampler(s);
            for (TextureViewHandle v : TextureViews)
                if (v.IsValid())
                    Dev->DestroyTextureView(v);
            for (TextureHandle t : Textures)
                if (t.IsValid())
                    Dev->DestroyTexture(t);
            Dev->Shutdown();
        }
    } cleanup{device.get()};

    if (device->GetAPI() == GraphicsAPI::Vulkan && !device->GetValidationStats().Enabled)
        GTEST_SKIP() << "Vulkan validation layer unavailable";

    LoadedComputeKernel bakeKernel{};
    LoadedComputeKernel minMaxKernel{};
    LoadedComputeKernel probeKernel{};
    if (!LoadKernelFromOutputDir(*device, "gi_terrain_clipmap_bake_nobindless", bakeKernel) ||
        !LoadKernelFromOutputDir(*device, "gi_terrain_clipmap_minmax", minMaxKernel) ||
        !LoadKernelFromOutputDir(*device, "gi_terrain_march_probe", probeKernel))
    {
        GTEST_SKIP() << "GI clipmap shaderpkgs missing (CompileShaderPkgs not built)";
    }

    // Synthetic 512 m ridge + cliff + far peak heightmap (513x513 lattice = 1 m cells).
    constexpr uint32_t kCells = 512u;
    constexpr uint32_t kSamples = kCells + 1u;
    constexpr float kSize = 512.0f;
    constexpr float kOrigin = -256.0f;
    constexpr float kHeightScale = 60.0f;

    const SyntheticHeightField field = MakeField(kCells, kSize, kOrigin, kOrigin, [](float x, float z) {
        const float ridge = 22.0f * std::exp(-0.5f * (x - 36.0f) * (x - 36.0f) / 100.0f);
        const float cliff = x < -48.0f ? 16.0f : 0.0f;
        const float farPeak = 42.0f * std::exp(-0.5f * ((x - 190.0f) * (x - 190.0f) + (z - 20.0f) * (z - 20.0f)) / 625.0f);
        const float wave = 3.0f * std::cos(0.05f * z);
        return std::max(0.0f, ridge + cliff + farPeak + wave);
    });

    std::vector<float> heightNorm(static_cast<size_t>(kSamples) * kSamples);
    for (size_t i = 0u; i < heightNorm.size(); ++i)
        heightNorm[i] = field.Heights[i] / kHeightScale;

    const TextureHandle heightTex =
        GameEngine::CBTTerrain::Test::MakeR32Texture(*device, kSamples, kSamples, heightNorm, "GI.Test.Heightmap");
    cleanup.Textures.push_back(heightTex);
    ASSERT_TRUE(heightTex.IsValid());

    // Create the exact 6.00 MiB clipmap textures (4.50 MiB base RG32_UINT + 1.50 MiB min/max RG32_FLOAT).
    TextureDesc baseDesc{};
    baseDesc.width = kGITerrainClipmapRes;
    baseDesc.height = kGITerrainClipmapRes;
    baseDesc.depth = 1u;
    baseDesc.mipLevels = 1u;
    baseDesc.arrayLayers = kGITerrainClipmapLevels;
    baseDesc.sampleCount = 1u;
    baseDesc.format = static_cast<uint32_t>(TextureFormat::R32G32_UINT);
    baseDesc.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::ShaderResource |
                                           TextureUsage::TransferSrc | TextureUsage::TransferDst);
    baseDesc.flags = TextureCreateFlags::ForceArrayView;
    baseDesc.sampledInGeneralLayout = true;
    baseDesc.debugName = "GI.Test.ClipmapBase";
    const TextureHandle baseTex = device->CreateTexture(baseDesc);
    cleanup.Textures.push_back(baseTex);
    ASSERT_TRUE(baseTex.IsValid());

    TextureDesc minMaxDesc{};
    minMaxDesc.width = kGITerrainClipmapMinMaxRes;
    minMaxDesc.height = kGITerrainClipmapMinMaxRes;
    minMaxDesc.depth = 1u;
    minMaxDesc.mipLevels = kGITerrainClipmapMinMaxMips;
    minMaxDesc.arrayLayers = kGITerrainClipmapLevels;
    minMaxDesc.sampleCount = 1u;
    minMaxDesc.format = static_cast<uint32_t>(TextureFormat::R32G32_FLOAT);
    minMaxDesc.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::ShaderResource |
                                             TextureUsage::TransferSrc | TextureUsage::TransferDst);
    minMaxDesc.flags = TextureCreateFlags::ForceArrayView;
    minMaxDesc.sampledInGeneralLayout = true;
    minMaxDesc.debugName = "GI.Test.ClipmapMinMax";
    const TextureHandle minMaxTex = device->CreateTexture(minMaxDesc);
    cleanup.Textures.push_back(minMaxTex);
    ASSERT_TRUE(minMaxTex.IsValid());

    std::array<TextureViewHandle, kGITerrainClipmapMinMaxMips> minMaxViews{};
    for (uint32_t mip = 0u; mip < kGITerrainClipmapMinMaxMips; ++mip)
    {
        TextureViewDesc vd{};
        vd.viewType = TextureViewType::View2DArray;
        vd.baseMip = mip;
        vd.levelCount = 1u;
        vd.baseLayer = 0u;
        vd.layerCount = kGITerrainClipmapLevels;
        vd.debugName = "GI.Test.MinMaxMip";
        minMaxViews[mip] = device->CreateTextureView(minMaxTex, vd);
        cleanup.TextureViews.push_back(minMaxViews[mip]);
        ASSERT_TRUE(minMaxViews[mip].IsValid());
    }

    const SamplerHandle linearSampler = device->CreateSampler(SamplerDesc::MaterialLinearClamp("GI.Test.Linear"));
    cleanup.Samplers.push_back(linearSampler);
    const SamplerHandle pointSampler = device->CreateSampler(SamplerDesc::PointClamp("GI.Test.Point"));
    cleanup.Samplers.push_back(pointSampler);
    ASSERT_TRUE(linearSampler.IsValid() && pointSampler.IsValid());

    BufferDesc dummyAtlasDesc{};
    dummyAtlasDesc.size = 16u;
    dummyAtlasDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    dummyAtlasDesc.memoryUsage = BufferMemoryUsage::Upload;
    const BufferHandle dummyAtlasBuf = device->CreateBuffer(dummyAtlasDesc);
    cleanup.Buffers.push_back(dummyAtlasBuf);
    const std::array<uint32_t, 4> sentinel = {0xFFFFFFFFu, 0u, 0u, 0u};
    device->UpdateBuffer(dummyAtlasBuf, 0u, sizeof(sentinel), sentinel.data());

    // Plan initial full clipmap bake around (0, 0).
    PlanarTerrainBounds bounds{};
    bounds.TerrainX = kOrigin;
    bounds.TerrainZ = kOrigin;
    bounds.BaseY = 0.0;
    bounds.SizeX = kSize;
    bounds.SizeZ = kSize;
    bounds.CasterSizeX = kSize;
    bounds.CasterSizeZ = kSize;
    bounds.HeightScale = kHeightScale;

    std::array<GITerrainClipmapLevelState, kGITerrainClipmapLevels> states{};
    const GITerrainClipmapUpdatePlan initPlan = PlanGITerrainClipmapUpdate(states, 0.0, 0.0, bounds, {}, true);
    const GITerrainClipmapGPUParams gpuParams = BuildGITerrainClipmapGPUParams(states, 0.0, 0.0);

    // Build test rays covering ridge, cliff, far L1 peak, sky miss, step-cap, and water competition.
    std::vector<ProbeRayInputGpu> rays;

    // 0..19: sweeps toward ridge, cliff, valley, and sky.
    const std::array<float, 6> azs = {0.0f, 30.0f, 90.0f, 150.0f, 180.0f, 240.0f};
    const std::array<float, 3> pitches = {-18.0f, 4.0f, 32.0f};
    for (float az : azs)
    {
        for (float pitch : pitches)
        {
            const float a = az * GameEngine::Mathematics::Pi / 180.0f;
            const float p = pitch * GameEngine::Mathematics::Pi / 180.0f;
            AppendNormalizedProbeRay(rays, {-5.0f, field.Sample(-5.0f, 0.0f) + 3.0f, 0.0f},
                                     {std::cos(p) * std::cos(a), std::sin(p), std::cos(p) * std::sin(a)}, 0.1f, 300.0f);
        }
    }
    // 18: Multi-level L0 -> L1 far peak hit at x = 190, z = 20.
    AppendNormalizedProbeRay(rays, {0.0f, 25.0f, 20.0f}, {1.0f, 0.04f, 0.0f}, 0.1f, 260.0f);
    // 19: Downward ray hitting water plane at y = 12.0 m above valley floor (~3 m).
    AppendNormalizedProbeRay(rays, {-10.0f, 30.0f, 0.0f}, {0.0f, -1.0f, 0.0f}, 0.1f, 100.0f);
    // 20: Downward ray hitting ridge crest (~25 m) BEFORE water plane at y = 12.0 m.
    AppendNormalizedProbeRay(rays, {36.0f, 40.0f, 0.0f}, {0.0f, -1.0f, 0.0f}, 0.1f, 100.0f);

    // Water plane SSBO: ocean at y = 12.0 m.
    GIWaterSceneInput waterInput{};
    waterInput.HasOcean = true;
    waterInput.ConstrainSurface = false;
    waterInput.OceanSeaLevel = 12.0f;
    waterInput.OceanBaseColor = ColorLinear(0.10f, 0.30f, 0.60f, 1.0f);
    GIWaterPlaneBufferGPU waterBufCpu{};
    BuildGIWaterPlaneBuffer(waterInput, waterBufCpu);

    BufferDesc waterBufDesc{};
    waterBufDesc.size = sizeof(GIWaterPlaneBufferGPU);
    waterBufDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    waterBufDesc.memoryUsage = BufferMemoryUsage::Upload;
    const BufferHandle waterBuf = device->CreateBuffer(waterBufDesc);
    cleanup.Buffers.push_back(waterBuf);
    device->UpdateBuffer(waterBuf, 0u, sizeof(waterBufCpu), &waterBufCpu);

    BufferDesc rayInDesc{};
    rayInDesc.size = rays.size() * sizeof(ProbeRayInputGpu);
    rayInDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    rayInDesc.memoryUsage = BufferMemoryUsage::Upload;
    const BufferHandle rayInBuf = device->CreateBuffer(rayInDesc);
    cleanup.Buffers.push_back(rayInBuf);
    device->UpdateBuffer(rayInBuf, 0u, rayInDesc.size, rays.data());

    BufferDesc rayOutDesc{};
    rayOutDesc.size = rays.size() * sizeof(ProbeRayOutputGpu);
    rayOutDesc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferSrc);
    rayOutDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
    const BufferHandle rayOutBuf = device->CreateBuffer(rayOutDesc);
    cleanup.Buffers.push_back(rayOutBuf);
    const BufferHandle rayReadback = device->CreateReadbackBuffer(rayOutDesc.size, "GI.Test.RayReadback");
    cleanup.Buffers.push_back(rayReadback);

    // Upload per-rect bake UBOs + per-mip minmax UBOs + probe UBO.
    std::vector<BufferHandle> bakeUbos;
    bakeUbos.reserve(initPlan.Rects.size());
    for (const GITerrainClipmapBakeRect& rect : initPlan.Rects)
    {
        BakeParamsGpu ubo{};
        ubo.Rect = {rect.StorageOriginX, rect.StorageOriginZ, rect.Width, rect.Height};
        ubo.Mode = {rect.Level, 0u, 0u, 0u};
        ubo.LocalOriginTexel = {rect.TerrainLocalOriginX, rect.TerrainLocalOriginZ, rect.TexelSize, 0.0f};
        ubo.TerrainBounds = {bounds.SizeX, bounds.SizeZ, bounds.CasterSizeX, bounds.CasterSizeZ};
        ubo.HeightAndFallback = {bounds.HeightScale, 0.0f, 1.0f, 0.0f};
        ubo.FallbackColor = {0.25f, 0.35f, 0.20f, 0.0f};
        BufferDesc ubd{};
        ubd.size = sizeof(BakeParamsGpu);
        ubd.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        ubd.memoryUsage = BufferMemoryUsage::Upload;
        BufferHandle ub = device->CreateBuffer(ubd);
        cleanup.Buffers.push_back(ub);
        device->UpdateBuffer(ub, 0u, sizeof(ubo), &ubo);
        bakeUbos.push_back(ub);
    }

    std::array<BufferHandle, kGITerrainClipmapMinMaxMips> minMaxUbos{};
    for (uint32_t mip = 0u; mip < kGITerrainClipmapMinMaxMips; ++mip)
    {
        MinMaxParamsGpu ubo{};
        const uint32_t dstDim = std::max(kGITerrainClipmapMinMaxRes >> mip, 1u);
        ubo.Params = {mip, initPlan.DirtyLevelMask, dstDim, 0u};
        BufferDesc ubd{};
        ubd.size = sizeof(MinMaxParamsGpu);
        ubd.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        ubd.memoryUsage = BufferMemoryUsage::Upload;
        minMaxUbos[mip] = device->CreateBuffer(ubd);
        cleanup.Buffers.push_back(minMaxUbos[mip]);
        device->UpdateBuffer(minMaxUbos[mip], 0u, sizeof(ubo), &ubo);
    }

    ProbeUBO probeUboData{};
    probeUboData.Header = {gpuParams.LevelCount, gpuParams.Resolution, std::bit_cast<uint32_t>(gpuParams.BaseTexelSize),
                           gpuParams.MaxMarchSteps};
    for (uint32_t i = 0u; i < kGITerrainClipmapLevels; ++i)
    {
        probeUboData.LevelOriginRelXZTexel[i] = gpuParams.LevelOriginRelXZTexel[i];
        probeUboData.LevelStorageOrigin[i] = {gpuParams.LevelStorageOrigin[i].OriginX,
                                              gpuParams.LevelStorageOrigin[i].OriginZ, 0u, 0u};
    }
    probeUboData.CurvatureParams = gpuParams.CurvatureParams;
    probeUboData.TangentRight = gpuParams.TangentRight;
    probeUboData.TangentUp = gpuParams.TangentUp;
    probeUboData.TangentForward = gpuParams.TangentForward;
    probeUboData.ProbeCount = {static_cast<uint32_t>(rays.size()), 1u, 0u, 0u};
    BufferDesc probeUbd{};
    probeUbd.size = sizeof(ProbeUBO);
    probeUbd.usage = static_cast<uint32_t>(BufferUsage::Uniform);
    probeUbd.memoryUsage = BufferMemoryUsage::Upload;
    const BufferHandle probeUboBuf = device->CreateBuffer(probeUbd);
    cleanup.Buffers.push_back(probeUboBuf);
    device->UpdateBuffer(probeUboBuf, 0u, sizeof(probeUboData), &probeUboData);

    // Record GPU upload -> bake -> minmax -> march probe -> readback.
    {
        auto cl = device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();

        cl->Barrier(ResourceBarrier::CreateTextureBarrier(baseTex, ResourceState::Undefined,
                                                          ResourceState::UnorderedAccess, 0u, 1u, 0u,
                                                          kGITerrainClipmapLevels));
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(minMaxTex, ResourceState::Undefined,
                                                          ResourceState::UnorderedAccess, 0u,
                                                          kGITerrainClipmapMinMaxMips, 0u, kGITerrainClipmapLevels));

        // 1. Bake all 9 levels on GPU.
        cl->SetPipeline(bakeKernel.Pipeline);
        for (size_t i = 0u; i < initPlan.Rects.size(); ++i)
        {
            const GITerrainClipmapBakeRect& rect = initPlan.Rects[i];
            DescriptorSetDesc dsd{};
            dsd.layout = bakeKernel.Set0Layout;
            dsd.debugName = "GI.Test.Bake.Set0";
            const DescriptorSetHandle ds = device->CreateDescriptorSet(dsd);
            cleanup.DescriptorSets.push_back(ds);
            NamedDescriptorWriter wd(device.get(), ds, *bakeKernel.Meta, 0);
            ASSERT_TRUE(wd.TryAddUniformBuffer("GITerrainClipmapBakeParams", bakeUbos[i], 0u, sizeof(BakeParamsGpu)));
            ASSERT_TRUE(wd.TryAddCombinedImageSampler("uHeight", heightTex, linearSampler));
            ASSERT_TRUE(wd.TryAddCombinedImageSampler("uAtlasHeight", heightTex, linearSampler));
            ASSERT_TRUE(wd.TryAddStorageBuffer("uAtlasRows", dummyAtlasBuf, 0u, 16u));
            ASSERT_TRUE(wd.TryAddStorageImage("uClipmapBase", baseTex));
            wd.Flush();
            cl->BindDescriptorSet(0, ds, bakeKernel.Pipeline);
            cl->Dispatch((rect.Width + 7u) / 8u, (rect.Height + 7u) / 8u, 1u);
        }

        cl->Barrier(ResourceBarrier::CreateMemoryBarrier(
            static_cast<uint64_t>(PipelineStageMask::ComputeShader),
            static_cast<uint64_t>(PipelineStageMask::ComputeShader),
            static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
            static_cast<uint64_t>(ResourceAccessMask::ShaderRead)));

        // 2. Build all 8 min/max pyramid mips on GPU.
        cl->SetPipeline(minMaxKernel.Pipeline);
        for (uint32_t mip = 0u; mip < kGITerrainClipmapMinMaxMips; ++mip)
        {
            DescriptorSetDesc dsd{};
            dsd.layout = minMaxKernel.Set0Layout;
            dsd.debugName = "GI.Test.MinMax.Set0";
            const DescriptorSetHandle ds = device->CreateDescriptorSet(dsd);
            cleanup.DescriptorSets.push_back(ds);
            NamedDescriptorWriter wd(device.get(), ds, *minMaxKernel.Meta, 0);
            ASSERT_TRUE(wd.TryAddUniformBuffer("GITerrainClipmapMinMaxParams", minMaxUbos[mip], 0u,
                                               sizeof(MinMaxParamsGpu)));
            ASSERT_TRUE(wd.TryAddStorageImage("uBaseClipmap", baseTex));
            ASSERT_TRUE(wd.TryAddStorageImage("uSrcMinMax", minMaxViews[mip == 0u ? 1u : mip - 1u]));
            ASSERT_TRUE(wd.TryAddStorageImage("uDstMinMax", minMaxViews[mip]));
            wd.Flush();
            cl->BindDescriptorSet(0, ds, minMaxKernel.Pipeline);
            const uint32_t dstDim = std::max(kGITerrainClipmapMinMaxRes >> mip, 1u);
            cl->Dispatch((dstDim + 7u) / 8u, (dstDim + 7u) / 8u, kGITerrainClipmapLevels);
            cl->Barrier(ResourceBarrier::CreateMemoryBarrier(
                static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
                static_cast<uint64_t>(ResourceAccessMask::ShaderRead)));
        }

        // 3. Dispatch GPU terrain march + water plane probe.
        cl->SetPipeline(probeKernel.Pipeline);
        DescriptorSetDesc pdsd{};
        pdsd.layout = probeKernel.Set0Layout;
        pdsd.debugName = "GI.Test.Probe.Set0";
        const DescriptorSetHandle pds = device->CreateDescriptorSet(pdsd);
        cleanup.DescriptorSets.push_back(pds);
        NamedDescriptorWriter pwd(device.get(), pds, *probeKernel.Meta, 0);
        ASSERT_TRUE(pwd.TryAddUniformBuffer("GITerrainClipmapProbeUBO", probeUboBuf, 0u, sizeof(ProbeUBO)));
        ASSERT_TRUE(pwd.TryAddCombinedImageSampler("uClipmapBase", baseTex, pointSampler));
        ASSERT_TRUE(pwd.TryAddCombinedImageSampler("uClipmapMinMax", minMaxTex, pointSampler));
        ASSERT_TRUE(pwd.TryAddStorageBuffer("ProbeRayInBuffer", rayInBuf, 0u, rayInDesc.size));
        ASSERT_TRUE(pwd.TryAddStorageBuffer("ProbeRayOutBuffer", rayOutBuf, 0u, rayOutDesc.size));
        ASSERT_TRUE(pwd.TryAddStorageBuffer("GIWaterPlaneBuffer", waterBuf, 0u, sizeof(GIWaterPlaneBufferGPU)));
        pwd.Flush();
        cl->BindDescriptorSet(0, pds, probeKernel.Pipeline);
        cl->Dispatch((static_cast<uint32_t>(rays.size()) + 63u) / 64u, 1u, 1u);

        cl->Barrier(ResourceBarrier::CreateBufferBarrier(rayOutBuf, ResourceState::UnorderedAccess, ResourceState::CopySource));
        cl->CopyBuffer(rayOutBuf, rayReadback, rayOutDesc.size, 0u, 0u);
        cl->End();

        std::vector<CommandList*> lists{cl.get()};
        device->ExecuteCommandLists(lists);
        device->WaitForIdle();
    }

    std::vector<ProbeRayOutputGpu> gpuResults(rays.size());
    void* mapped = device->MapBuffer(rayReadback);
    ASSERT_NE(mapped, nullptr);
    std::memcpy(gpuResults.data(), mapped, rayOutDesc.size);
    device->UnmapBuffer(rayReadback);

    // Verify GPU march against dense CPU MarchLit within <= 1 texel on terrain rays and analytic water competition.
    double gpuSumErrTexels = 0.0;
    float gpuMaxErrTexels = 0.0f;
    uint32_t gpuTerrainHits = 0u;
    for (size_t i = 0u; i < 18u; ++i)
    {
        const GameEngine::Mathematics::Vector3 o(rays[i].OriginTMin.x, rays[i].OriginTMin.y, rays[i].OriginTMin.z);
        const GameEngine::Mathematics::Vector3 d(rays[i].DirTMax.x, rays[i].DirTMax.y, rays[i].DirTMax.z);
        const DenseMarchHit ref = DenseCpuMarch(field, o, d, rays[i].OriginTMin.w, rays[i].DirTMax.w, 1.0f / 64.0f);
        const ProbeRayOutputGpu& got = gpuResults[i];
        if (got.Meta.X == 1u && ref.Hit)
        {
            const float texel = GITerrainClipmapLevelTexelSize(got.Meta.Y);
            const float errTexels = std::fabs(got.NormalHitT.w - ref.HitT) / texel;
            EXPECT_LE(errTexels, 1.0f) << "GPU ray " << i << " refT=" << ref.HitT << " gpuT=" << got.NormalHitT.w;
            gpuMaxErrTexels = std::max(gpuMaxErrTexels, errTexels);
            gpuSumErrTexels += errTexels;
            ++gpuTerrainHits;
            EXPECT_NEAR(got.ColorKind.x, 0.25f, 1.0f / 255.0f + 1e-4f);
            EXPECT_NEAR(got.ColorKind.y, 0.35f, 1.0f / 255.0f + 1e-4f);
            EXPECT_NEAR(got.ColorKind.z, 0.20f, 1.0f / 255.0f + 1e-4f);
        }
    }
    EXPECT_GT(gpuTerrainHits, 4u);

    // Ray 18: multi-level L0 -> L1 far peak hit!
    EXPECT_EQ(gpuResults[18].Meta.X, 1u) << "far L1 peak ray should hit terrain";
    EXPECT_GE(gpuResults[18].Meta.Y, 1u) << "far peak lies outside L0 and must hit in L1+";
    {
        const GameEngine::Mathematics::Vector3 o(rays[18].OriginTMin.x, rays[18].OriginTMin.y, rays[18].OriginTMin.z);
        const GameEngine::Mathematics::Vector3 d(rays[18].DirTMax.x, rays[18].DirTMax.y, rays[18].DirTMax.z);
        const DenseMarchHit ref18 = DenseCpuMarch(field, o, d, rays[18].OriginTMin.w, rays[18].DirTMax.w, 1.0f / 64.0f);
        ASSERT_TRUE(ref18.Hit);
        const float texel18 = GITerrainClipmapLevelTexelSize(gpuResults[18].Meta.Y);
        EXPECT_LE(std::fabs(gpuResults[18].NormalHitT.w - ref18.HitT) / texel18, 1.0f);
    }

    // Ray 19: downward ray over valley (height ~3 m) hits water plane at y = 12.0 m (t = 18.0 m) before terrain!
    EXPECT_EQ(gpuResults[19].Meta.X, 2u) << "water plane at y=12 must beat deeper valley floor";
    EXPECT_NEAR(gpuResults[19].NormalHitT.w, 18.0f, 1e-3f);
    EXPECT_NEAR(gpuResults[19].ColorKind.x, 0.10f, 1e-3f);
    EXPECT_NEAR(gpuResults[19].ColorKind.y, 0.30f, 1e-3f);
    EXPECT_NEAR(gpuResults[19].ColorKind.z, 0.60f, 1e-3f);

    // Ray 20: downward ray over ridge crest (~25 m) hits terrain BEFORE water plane at y = 12.0 m!
    EXPECT_EQ(gpuResults[20].Meta.X, 1u) << "ridge crest above sea level must beat water plane";
    EXPECT_NEAR(gpuResults[20].NormalHitT.w, 40.0f - field.Sample(36.0f, 0.0f), 0.5f);

    // 4. Incremental GPU toroidal scroll from (0, 0) -> (3, 2): only L0 and L1 bake narrow stripes;
    // untouched texels stay intact and shifted anchor-relative rays hit identical terrain/water distances.
    const GITerrainClipmapUpdatePlan scrollPlan = PlanGITerrainClipmapUpdate(states, 3.0, 2.0, bounds, {}, false);
    ASSERT_EQ(scrollPlan.DirtyLevelMask, 0x3u) << "scrolling (0,0)->(3,2) should dirty only L0 and L1";
    ASSERT_EQ(scrollPlan.Rects.size(), 4u) << "expected 2 non-overlapping stripes each for L0 and L1";
    for (const GITerrainClipmapBakeRect& rect : scrollPlan.Rects)
        EXPECT_LT(std::min(rect.Width, rect.Height), kGITerrainClipmapRes);

    std::vector<BufferHandle> scrollBakeUbos;
    scrollBakeUbos.reserve(scrollPlan.Rects.size());
    for (const GITerrainClipmapBakeRect& rect : scrollPlan.Rects)
    {
        BakeParamsGpu ubo{};
        ubo.Rect = {rect.StorageOriginX, rect.StorageOriginZ, rect.Width, rect.Height};
        ubo.Mode = {rect.Level, 0u, 0u, 0u};
        ubo.LocalOriginTexel = {rect.TerrainLocalOriginX, rect.TerrainLocalOriginZ, rect.TexelSize, 0.0f};
        ubo.TerrainBounds = {bounds.SizeX, bounds.SizeZ, bounds.CasterSizeX, bounds.CasterSizeZ};
        ubo.HeightAndFallback = {bounds.HeightScale, 0.0f, 1.0f, 0.0f};
        ubo.FallbackColor = {0.25f, 0.35f, 0.20f, 0.0f};
        BufferDesc ubd{};
        ubd.size = sizeof(BakeParamsGpu);
        ubd.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        ubd.memoryUsage = BufferMemoryUsage::Upload;
        BufferHandle ub = device->CreateBuffer(ubd);
        cleanup.Buffers.push_back(ub);
        device->UpdateBuffer(ub, 0u, sizeof(ubo), &ubo);
        scrollBakeUbos.push_back(ub);
    }

    std::array<BufferHandle, kGITerrainClipmapMinMaxMips> scrollMinMaxUbos{};
    for (uint32_t mip = 0u; mip < kGITerrainClipmapMinMaxMips; ++mip)
    {
        MinMaxParamsGpu ubo{};
        const uint32_t dstDim = std::max(kGITerrainClipmapMinMaxRes >> mip, 1u);
        ubo.Params = {mip, scrollPlan.DirtyLevelMask, dstDim, 0u};
        BufferDesc ubd{};
        ubd.size = sizeof(MinMaxParamsGpu);
        ubd.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        ubd.memoryUsage = BufferMemoryUsage::Upload;
        scrollMinMaxUbos[mip] = device->CreateBuffer(ubd);
        cleanup.Buffers.push_back(scrollMinMaxUbos[mip]);
        device->UpdateBuffer(scrollMinMaxUbos[mip], 0u, sizeof(ubo), &ubo);
    }

    const GITerrainClipmapGPUParams scrolledParams = BuildGITerrainClipmapGPUParams(states, 3.0, 2.0);
    ProbeUBO scrollProbeUboData = probeUboData;
    for (uint32_t i = 0u; i < kGITerrainClipmapLevels; ++i)
    {
        scrollProbeUboData.LevelOriginRelXZTexel[i] = scrolledParams.LevelOriginRelXZTexel[i];
        scrollProbeUboData.LevelStorageOrigin[i] = {scrolledParams.LevelStorageOrigin[i].OriginX,
                                                    scrolledParams.LevelStorageOrigin[i].OriginZ, 0u, 0u};
    }
    device->UpdateBuffer(probeUboBuf, 0u, sizeof(scrollProbeUboData), &scrollProbeUboData);

    std::vector<ProbeRayInputGpu> shiftedRays = rays;
    for (ProbeRayInputGpu& r : shiftedRays)
    {
        r.OriginTMin.x -= 3.0f;
        r.OriginTMin.z -= 2.0f;
    }
    device->UpdateBuffer(rayInBuf, 0u, rayInDesc.size, shiftedRays.data());

    {
        auto cl = device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();

        cl->SetPipeline(bakeKernel.Pipeline);
        for (size_t i = 0u; i < scrollPlan.Rects.size(); ++i)
        {
            const GITerrainClipmapBakeRect& rect = scrollPlan.Rects[i];
            DescriptorSetDesc dsd{};
            dsd.layout = bakeKernel.Set0Layout;
            dsd.debugName = "GI.Test.ScrollBake.Set0";
            const DescriptorSetHandle ds = device->CreateDescriptorSet(dsd);
            cleanup.DescriptorSets.push_back(ds);
            NamedDescriptorWriter wd(device.get(), ds, *bakeKernel.Meta, 0);
            ASSERT_TRUE(
                wd.TryAddUniformBuffer("GITerrainClipmapBakeParams", scrollBakeUbos[i], 0u, sizeof(BakeParamsGpu)));
            ASSERT_TRUE(wd.TryAddCombinedImageSampler("uHeight", heightTex, linearSampler));
            ASSERT_TRUE(wd.TryAddCombinedImageSampler("uAtlasHeight", heightTex, linearSampler));
            ASSERT_TRUE(wd.TryAddStorageBuffer("uAtlasRows", dummyAtlasBuf, 0u, 16u));
            ASSERT_TRUE(wd.TryAddStorageImage("uClipmapBase", baseTex));
            wd.Flush();
            cl->BindDescriptorSet(0, ds, bakeKernel.Pipeline);
            cl->Dispatch((rect.Width + 7u) / 8u, (rect.Height + 7u) / 8u, 1u);
        }

        cl->Barrier(ResourceBarrier::CreateMemoryBarrier(
            static_cast<uint64_t>(PipelineStageMask::ComputeShader),
            static_cast<uint64_t>(PipelineStageMask::ComputeShader),
            static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
            static_cast<uint64_t>(ResourceAccessMask::ShaderRead)));

        cl->SetPipeline(minMaxKernel.Pipeline);
        for (uint32_t mip = 0u; mip < kGITerrainClipmapMinMaxMips; ++mip)
        {
            DescriptorSetDesc dsd{};
            dsd.layout = minMaxKernel.Set0Layout;
            dsd.debugName = "GI.Test.ScrollMinMax.Set0";
            const DescriptorSetHandle ds = device->CreateDescriptorSet(dsd);
            cleanup.DescriptorSets.push_back(ds);
            NamedDescriptorWriter wd(device.get(), ds, *minMaxKernel.Meta, 0);
            ASSERT_TRUE(wd.TryAddUniformBuffer("GITerrainClipmapMinMaxParams", scrollMinMaxUbos[mip], 0u,
                                               sizeof(MinMaxParamsGpu)));
            ASSERT_TRUE(wd.TryAddStorageImage("uBaseClipmap", baseTex));
            ASSERT_TRUE(wd.TryAddStorageImage("uSrcMinMax", minMaxViews[mip == 0u ? 1u : mip - 1u]));
            ASSERT_TRUE(wd.TryAddStorageImage("uDstMinMax", minMaxViews[mip]));
            wd.Flush();
            cl->BindDescriptorSet(0, ds, minMaxKernel.Pipeline);
            const uint32_t dstDim = std::max(kGITerrainClipmapMinMaxRes >> mip, 1u);
            cl->Dispatch((dstDim + 7u) / 8u, (dstDim + 7u) / 8u, kGITerrainClipmapLevels);
            cl->Barrier(ResourceBarrier::CreateMemoryBarrier(
                static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
                static_cast<uint64_t>(ResourceAccessMask::ShaderRead)));
        }

        cl->Barrier(ResourceBarrier::CreateBufferBarrier(rayOutBuf, ResourceState::CopySource, ResourceState::UnorderedAccess));
        cl->SetPipeline(probeKernel.Pipeline);
        DescriptorSetDesc pdsd{};
        pdsd.layout = probeKernel.Set0Layout;
        pdsd.debugName = "GI.Test.ScrollProbe.Set0";
        const DescriptorSetHandle pds = device->CreateDescriptorSet(pdsd);
        cleanup.DescriptorSets.push_back(pds);
        NamedDescriptorWriter pwd(device.get(), pds, *probeKernel.Meta, 0);
        ASSERT_TRUE(pwd.TryAddUniformBuffer("GITerrainClipmapProbeUBO", probeUboBuf, 0u, sizeof(ProbeUBO)));
        ASSERT_TRUE(pwd.TryAddCombinedImageSampler("uClipmapBase", baseTex, pointSampler));
        ASSERT_TRUE(pwd.TryAddCombinedImageSampler("uClipmapMinMax", minMaxTex, pointSampler));
        ASSERT_TRUE(pwd.TryAddStorageBuffer("ProbeRayInBuffer", rayInBuf, 0u, rayInDesc.size));
        ASSERT_TRUE(pwd.TryAddStorageBuffer("ProbeRayOutBuffer", rayOutBuf, 0u, rayOutDesc.size));
        ASSERT_TRUE(pwd.TryAddStorageBuffer("GIWaterPlaneBuffer", waterBuf, 0u, sizeof(GIWaterPlaneBufferGPU)));
        pwd.Flush();
        cl->BindDescriptorSet(0, pds, probeKernel.Pipeline);
        cl->Dispatch((static_cast<uint32_t>(shiftedRays.size()) + 63u) / 64u, 1u, 1u);

        cl->Barrier(ResourceBarrier::CreateBufferBarrier(rayOutBuf, ResourceState::UnorderedAccess, ResourceState::CopySource));
        cl->CopyBuffer(rayOutBuf, rayReadback, rayOutDesc.size, 0u, 0u);
        cl->End();

        std::vector<CommandList*> lists{cl.get()};
        device->ExecuteCommandLists(lists);
        device->WaitForIdle();
    }

    std::vector<ProbeRayOutputGpu> scrollResults(shiftedRays.size());
    void* scrollMapped = device->MapBuffer(rayReadback);
    ASSERT_NE(scrollMapped, nullptr);
    std::memcpy(scrollResults.data(), scrollMapped, rayOutDesc.size);
    device->UnmapBuffer(rayReadback);

    for (size_t i = 0u; i < rays.size(); ++i)
    {
        EXPECT_EQ(scrollResults[i].Meta.X, gpuResults[i].Meta.X) << "scrolled ray " << i << " changed hit kind";
        if (gpuResults[i].Meta.X != 0u)
        {
            const float tol = gpuResults[i].Meta.X == 1u ? GITerrainClipmapLevelTexelSize(gpuResults[i].Meta.Y) * 0.05f : 1e-3f;
            EXPECT_NEAR(scrollResults[i].NormalHitT.w, gpuResults[i].NormalHitT.w, tol)
                << "scrolled ray " << i << " drifted after incremental toroidal scroll";
        }
    }

    const ValidationStats validation = device->GetValidationStats();
    EXPECT_EQ(validation.ErrorCount, 0u);
    const double gpuMeanErrTexels =
        gpuTerrainHits > 0u ? (gpuSumErrTexels / static_cast<double>(gpuTerrainHits)) : 0.0;
    ::testing::Test::RecordProperty("GpuMarchTerrainHits", std::to_string(gpuTerrainHits));
    ::testing::Test::RecordProperty("GpuMarchMeanErrTexels", std::to_string(gpuMeanErrTexels));
    ::testing::Test::RecordProperty("GpuMarchMaxErrTexels", std::to_string(gpuMaxErrTexels));
    ::testing::Test::RecordProperty("GpuMarchL1HitT", std::to_string(gpuResults[18].NormalHitT.w));
    ::testing::Test::RecordProperty("ValidationErrors", std::to_string(validation.ErrorCount));
    Logger::Log::Info(
        "GITerrainClipmapTests GPU march: terrainHits={} meanErr={:.4f} maxErr={:.4f} L1HitT={:.2f} validationErrors={}",
        gpuTerrainHits, gpuMeanErrTexels, gpuMaxErrTexels, gpuResults[18].NormalHitT.w, validation.ErrorCount);
}

namespace
{
struct SphericalGpuProbeRun
{
    std::vector<ProbeRayOutputGpu> Results;
    uint64_t ValidationErrors = 0u;
    bool Skipped = false;
    std::string SkipReason;
};

SphericalGpuProbeRun RunSphericalBakeAndMarchOnGpu(const GITerrainClipmapTangentFrame& frame,
                                                   const GameEngine::Mathematics::WorldPosition& anchorOriginWS,
                                                   const GameEngine::Mathematics::WorldPosition& centerWS,
                                                   float reliefAmplitude, float reliefFrequency, uint32_t reliefOctaves,
                                                   const std::vector<ProbeRayInputGpu>& rays)
{
    SphericalGpuProbeRun run{};
    const GameEngine::Rendering::Tests::ScopedEnvVar headlessEnv("GE_HEADLESS_TEST", "1");
    const GameEngine::Rendering::Tests::ScopedEnvVar validationAssertEnv("GE_VK_VALIDATION_ASSERT", "0");
    auto device = MakeNativeHeadlessDevice();
    if (!device)
    {
        run.Skipped = true;
        run.SkipReason = "no native headless GPU device";
        return run;
    }

    struct Cleanup
    {
        IDevice* Dev = nullptr;
        std::vector<DescriptorSetHandle> DescriptorSets;
        std::vector<BufferHandle> Buffers;
        std::vector<SamplerHandle> Samplers;
        std::vector<TextureViewHandle> TextureViews;
        std::vector<TextureHandle> Textures;

        ~Cleanup()
        {
            if (!Dev)
                return;
            Dev->WaitForIdle();
            for (DescriptorSetHandle ds : DescriptorSets)
                if (ds.IsValid())
                    Dev->DestroyDescriptorSet(ds);
            for (BufferHandle b : Buffers)
                if (b.IsValid())
                    Dev->DestroyBuffer(b);
            for (SamplerHandle s : Samplers)
                if (s.IsValid())
                    Dev->DestroySampler(s);
            for (TextureViewHandle v : TextureViews)
                if (v.IsValid())
                    Dev->DestroyTextureView(v);
            for (TextureHandle t : Textures)
                if (t.IsValid())
                    Dev->DestroyTexture(t);
            Dev->Shutdown();
        }
    } cleanup{device.get()};

    if (device->GetAPI() == GraphicsAPI::Vulkan && !device->GetValidationStats().Enabled)
    {
        run.Skipped = true;
        run.SkipReason = "Vulkan validation layer unavailable";
        return run;
    }

    LoadedComputeKernel bakeKernel{};
    LoadedComputeKernel minMaxKernel{};
    LoadedComputeKernel probeKernel{};
    if (!LoadKernelFromOutputDir(*device, "gi_terrain_clipmap_bake_nobindless", bakeKernel) ||
        !LoadKernelFromOutputDir(*device, "gi_terrain_clipmap_minmax", minMaxKernel) ||
        !LoadKernelFromOutputDir(*device, "gi_terrain_march_probe", probeKernel))
    {
        run.Skipped = true;
        run.SkipReason = "GI clipmap shaderpkgs missing";
        return run;
    }

    const std::vector<float> dummyPixel = {0.0f};
    const TextureHandle dummyHeightTex =
        GameEngine::CBTTerrain::Test::MakeR32Texture(*device, 1u, 1u, dummyPixel, "GI.SphereTest.DummyHeight");
    cleanup.Textures.push_back(dummyHeightTex);
    EXPECT_TRUE(dummyHeightTex.IsValid());

    TextureDesc baseDesc{};
    baseDesc.width = kGITerrainClipmapRes;
    baseDesc.height = kGITerrainClipmapRes;
    baseDesc.depth = 1u;
    baseDesc.mipLevels = 1u;
    baseDesc.arrayLayers = kGITerrainClipmapLevels;
    baseDesc.sampleCount = 1u;
    baseDesc.format = static_cast<uint32_t>(TextureFormat::R32G32_UINT);
    baseDesc.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::ShaderResource |
                                           TextureUsage::TransferSrc | TextureUsage::TransferDst);
    baseDesc.flags = TextureCreateFlags::ForceArrayView;
    baseDesc.sampledInGeneralLayout = true;
    baseDesc.debugName = "GI.SphereTest.ClipmapBase";
    const TextureHandle baseTex = device->CreateTexture(baseDesc);
    cleanup.Textures.push_back(baseTex);
    EXPECT_TRUE(baseTex.IsValid());

    TextureDesc minMaxDesc{};
    minMaxDesc.width = kGITerrainClipmapMinMaxRes;
    minMaxDesc.height = kGITerrainClipmapMinMaxRes;
    minMaxDesc.depth = 1u;
    minMaxDesc.mipLevels = kGITerrainClipmapMinMaxMips;
    minMaxDesc.arrayLayers = kGITerrainClipmapLevels;
    minMaxDesc.sampleCount = 1u;
    minMaxDesc.format = static_cast<uint32_t>(TextureFormat::R32G32_FLOAT);
    minMaxDesc.usage = static_cast<uint32_t>(TextureUsage::UnorderedAccess | TextureUsage::ShaderResource |
                                             TextureUsage::TransferSrc | TextureUsage::TransferDst);
    minMaxDesc.flags = TextureCreateFlags::ForceArrayView;
    minMaxDesc.sampledInGeneralLayout = true;
    minMaxDesc.debugName = "GI.SphereTest.ClipmapMinMax";
    const TextureHandle minMaxTex = device->CreateTexture(minMaxDesc);
    cleanup.Textures.push_back(minMaxTex);
    EXPECT_TRUE(minMaxTex.IsValid());

    std::array<TextureViewHandle, kGITerrainClipmapMinMaxMips> minMaxViews{};
    for (uint32_t mip = 0u; mip < kGITerrainClipmapMinMaxMips; ++mip)
    {
        TextureViewDesc vd{};
        vd.viewType = TextureViewType::View2DArray;
        vd.baseMip = mip;
        vd.levelCount = 1u;
        vd.baseLayer = 0u;
        vd.layerCount = kGITerrainClipmapLevels;
        vd.debugName = "GI.SphereTest.MinMaxMip";
        minMaxViews[mip] = device->CreateTextureView(minMaxTex, vd);
        cleanup.TextureViews.push_back(minMaxViews[mip]);
        EXPECT_TRUE(minMaxViews[mip].IsValid());
    }

    const SamplerHandle linearSampler = device->CreateSampler(SamplerDesc::MaterialLinearClamp("GI.SphereTest.Linear"));
    cleanup.Samplers.push_back(linearSampler);
    const SamplerHandle pointSampler = device->CreateSampler(SamplerDesc::PointClamp("GI.SphereTest.Point"));
    cleanup.Samplers.push_back(pointSampler);

    BufferDesc dummyAtlasDesc{};
    dummyAtlasDesc.size = 16u;
    dummyAtlasDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    dummyAtlasDesc.memoryUsage = BufferMemoryUsage::Upload;
    const BufferHandle dummyAtlasBuf = device->CreateBuffer(dummyAtlasDesc);
    cleanup.Buffers.push_back(dummyAtlasBuf);
    const std::array<uint32_t, 4> sentinel = {0xFFFFFFFFu, 0u, 0u, 0u};
    device->UpdateBuffer(dummyAtlasBuf, 0u, sizeof(sentinel), sentinel.data());

    GIWaterPlaneBufferGPU emptyWater{};
    BufferDesc waterBufDesc{};
    waterBufDesc.size = sizeof(GIWaterPlaneBufferGPU);
    waterBufDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    waterBufDesc.memoryUsage = BufferMemoryUsage::Upload;
    const BufferHandle waterBuf = device->CreateBuffer(waterBufDesc);
    cleanup.Buffers.push_back(waterBuf);
    device->UpdateBuffer(waterBuf, 0u, sizeof(emptyWater), &emptyWater);

    std::array<GITerrainClipmapLevelState, kGITerrainClipmapLevels> states{};
    const GITerrainClipmapUpdatePlan initPlan =
        PlanGITerrainClipmapSphericalUpdate(states, frame, centerWS, true, kGITerrainClipmapBaseTexelSize);
    const GITerrainClipmapGPUParams gpuParams = BuildGITerrainClipmapSphericalGPUParams(
        states, frame, anchorOriginWS, kGITerrainClipmapBaseTexelSize, kGITerrainClipmapMaxMarchSteps);

    std::vector<BufferHandle> bakeUbos;
    bakeUbos.reserve(initPlan.Rects.size());
    for (const GITerrainClipmapBakeRect& rect : initPlan.Rects)
    {
        BakeParamsGpu ubo{};
        ubo.Rect = {rect.StorageOriginX, rect.StorageOriginZ, rect.Width, rect.Height};
        ubo.Mode = {rect.Level, 3u, 0u, 0u};
        ubo.LocalOriginTexel = {rect.TerrainLocalOriginX, rect.TerrainLocalOriginZ, rect.TexelSize, 0.0f};
        ubo.FallbackColor = {0.32f, 0.28f, 0.22f, 0.0f};
        ubo.PlanetRelief = {static_cast<float>(frame.PlanetRadius), reliefAmplitude, reliefFrequency,
                            static_cast<float>(std::max(reliefOctaves, 1u))};
        ubo.TangentRight = {static_cast<float>(frame.Right.X), static_cast<float>(frame.Right.Y),
                            static_cast<float>(frame.Right.Z), 0.0f};
        ubo.TangentUp = {static_cast<float>(frame.Up.X), static_cast<float>(frame.Up.Y), static_cast<float>(frame.Up.Z),
                         0.0f};
        ubo.TangentForward = {static_cast<float>(frame.Forward.X), static_cast<float>(frame.Forward.Y),
                              static_cast<float>(frame.Forward.Z), 0.0f};
        BufferDesc ubd{};
        ubd.size = sizeof(BakeParamsGpu);
        ubd.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        ubd.memoryUsage = BufferMemoryUsage::Upload;
        BufferHandle ub = device->CreateBuffer(ubd);
        cleanup.Buffers.push_back(ub);
        device->UpdateBuffer(ub, 0u, sizeof(ubo), &ubo);
        bakeUbos.push_back(ub);
    }

    std::array<BufferHandle, kGITerrainClipmapMinMaxMips> minMaxUbos{};
    for (uint32_t mip = 0u; mip < kGITerrainClipmapMinMaxMips; ++mip)
    {
        MinMaxParamsGpu ubo{};
        const uint32_t dstDim = std::max(kGITerrainClipmapMinMaxRes >> mip, 1u);
        ubo.Params = {mip, initPlan.DirtyLevelMask, dstDim, 0u};
        BufferDesc ubd{};
        ubd.size = sizeof(MinMaxParamsGpu);
        ubd.usage = static_cast<uint32_t>(BufferUsage::Uniform);
        ubd.memoryUsage = BufferMemoryUsage::Upload;
        minMaxUbos[mip] = device->CreateBuffer(ubd);
        cleanup.Buffers.push_back(minMaxUbos[mip]);
        device->UpdateBuffer(minMaxUbos[mip], 0u, sizeof(ubo), &ubo);
    }

    ProbeUBO probeUboData{};
    probeUboData.Header = {gpuParams.LevelCount, gpuParams.Resolution, std::bit_cast<uint32_t>(gpuParams.BaseTexelSize),
                           gpuParams.MaxMarchSteps};
    for (uint32_t i = 0u; i < kGITerrainClipmapLevels; ++i)
    {
        probeUboData.LevelOriginRelXZTexel[i] = gpuParams.LevelOriginRelXZTexel[i];
        probeUboData.LevelStorageOrigin[i] = {gpuParams.LevelStorageOrigin[i].OriginX,
                                              gpuParams.LevelStorageOrigin[i].OriginZ, 0u, 0u};
    }
    probeUboData.CurvatureParams = gpuParams.CurvatureParams;
    probeUboData.TangentRight = gpuParams.TangentRight;
    probeUboData.TangentUp = gpuParams.TangentUp;
    probeUboData.TangentForward = gpuParams.TangentForward;
    probeUboData.ProbeCount = {static_cast<uint32_t>(rays.size()), 0u, 0u, 0u};
    BufferDesc probeUbd{};
    probeUbd.size = sizeof(ProbeUBO);
    probeUbd.usage = static_cast<uint32_t>(BufferUsage::Uniform);
    probeUbd.memoryUsage = BufferMemoryUsage::Upload;
    const BufferHandle probeUboBuf = device->CreateBuffer(probeUbd);
    cleanup.Buffers.push_back(probeUboBuf);
    device->UpdateBuffer(probeUboBuf, 0u, sizeof(probeUboData), &probeUboData);

    BufferDesc rayInDesc{};
    rayInDesc.size = rays.size() * sizeof(ProbeRayInputGpu);
    rayInDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    rayInDesc.memoryUsage = BufferMemoryUsage::Upload;
    const BufferHandle rayInBuf = device->CreateBuffer(rayInDesc);
    cleanup.Buffers.push_back(rayInBuf);
    device->UpdateBuffer(rayInBuf, 0u, rayInDesc.size, rays.data());

    BufferDesc rayOutDesc{};
    rayOutDesc.size = rays.size() * sizeof(ProbeRayOutputGpu);
    rayOutDesc.usage = static_cast<uint32_t>(BufferUsage::Storage | BufferUsage::TransferSrc);
    rayOutDesc.memoryUsage = BufferMemoryUsage::DeviceLocal;
    const BufferHandle rayOutBuf = device->CreateBuffer(rayOutDesc);
    cleanup.Buffers.push_back(rayOutBuf);
    const BufferHandle rayReadback = device->CreateReadbackBuffer(rayOutDesc.size, "GI.SphereTest.RayReadback");
    cleanup.Buffers.push_back(rayReadback);

    {
        auto cl = device->CreateCommandList(IDevice::QueueType::Graphics);
        cl->Begin();

        cl->Barrier(ResourceBarrier::CreateTextureBarrier(baseTex, ResourceState::Undefined,
                                                          ResourceState::UnorderedAccess, 0u, 1u, 0u,
                                                          kGITerrainClipmapLevels));
        cl->Barrier(ResourceBarrier::CreateTextureBarrier(minMaxTex, ResourceState::Undefined,
                                                          ResourceState::UnorderedAccess, 0u,
                                                          kGITerrainClipmapMinMaxMips, 0u, kGITerrainClipmapLevels));

        cl->SetPipeline(bakeKernel.Pipeline);
        for (size_t i = 0u; i < initPlan.Rects.size(); ++i)
        {
            const GITerrainClipmapBakeRect& rect = initPlan.Rects[i];
            DescriptorSetDesc dsd{};
            dsd.layout = bakeKernel.Set0Layout;
            dsd.debugName = "GI.SphereTest.Bake.Set0";
            const DescriptorSetHandle ds = device->CreateDescriptorSet(dsd);
            cleanup.DescriptorSets.push_back(ds);
            NamedDescriptorWriter wd(device.get(), ds, *bakeKernel.Meta, 0);
            EXPECT_TRUE(wd.TryAddUniformBuffer("GITerrainClipmapBakeParams", bakeUbos[i], 0u, sizeof(BakeParamsGpu)));
            EXPECT_TRUE(wd.TryAddCombinedImageSampler("uHeight", dummyHeightTex, linearSampler));
            EXPECT_TRUE(wd.TryAddCombinedImageSampler("uAtlasHeight", dummyHeightTex, linearSampler));
            EXPECT_TRUE(wd.TryAddStorageBuffer("uAtlasRows", dummyAtlasBuf, 0u, 16u));
            EXPECT_TRUE(wd.TryAddStorageImage("uClipmapBase", baseTex));
            wd.Flush();
            cl->BindDescriptorSet(0, ds, bakeKernel.Pipeline);
            cl->Dispatch((rect.Width + 7u) / 8u, (rect.Height + 7u) / 8u, 1u);
        }

        cl->Barrier(ResourceBarrier::CreateMemoryBarrier(
            static_cast<uint64_t>(PipelineStageMask::ComputeShader),
            static_cast<uint64_t>(PipelineStageMask::ComputeShader),
            static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
            static_cast<uint64_t>(ResourceAccessMask::ShaderRead)));

        cl->SetPipeline(minMaxKernel.Pipeline);
        for (uint32_t mip = 0u; mip < kGITerrainClipmapMinMaxMips; ++mip)
        {
            DescriptorSetDesc dsd{};
            dsd.layout = minMaxKernel.Set0Layout;
            dsd.debugName = "GI.SphereTest.MinMax.Set0";
            const DescriptorSetHandle ds = device->CreateDescriptorSet(dsd);
            cleanup.DescriptorSets.push_back(ds);
            NamedDescriptorWriter wd(device.get(), ds, *minMaxKernel.Meta, 0);
            EXPECT_TRUE(wd.TryAddUniformBuffer("GITerrainClipmapMinMaxParams", minMaxUbos[mip], 0u,
                                               sizeof(MinMaxParamsGpu)));
            EXPECT_TRUE(wd.TryAddStorageImage("uBaseClipmap", baseTex));
            EXPECT_TRUE(wd.TryAddStorageImage("uSrcMinMax", minMaxViews[mip == 0u ? 1u : mip - 1u]));
            EXPECT_TRUE(wd.TryAddStorageImage("uDstMinMax", minMaxViews[mip]));
            wd.Flush();
            cl->BindDescriptorSet(0, ds, minMaxKernel.Pipeline);
            const uint32_t dstDim = std::max(kGITerrainClipmapMinMaxRes >> mip, 1u);
            cl->Dispatch((dstDim + 7u) / 8u, (dstDim + 7u) / 8u, kGITerrainClipmapLevels);
            cl->Barrier(ResourceBarrier::CreateMemoryBarrier(
                static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                static_cast<uint64_t>(PipelineStageMask::ComputeShader),
                static_cast<uint64_t>(ResourceAccessMask::ShaderWrite),
                static_cast<uint64_t>(ResourceAccessMask::ShaderRead)));
        }

        cl->SetPipeline(probeKernel.Pipeline);
        DescriptorSetDesc pdsd{};
        pdsd.layout = probeKernel.Set0Layout;
        pdsd.debugName = "GI.SphereTest.Probe.Set0";
        const DescriptorSetHandle pds = device->CreateDescriptorSet(pdsd);
        cleanup.DescriptorSets.push_back(pds);
        NamedDescriptorWriter pwd(device.get(), pds, *probeKernel.Meta, 0);
        EXPECT_TRUE(pwd.TryAddUniformBuffer("GITerrainClipmapProbeUBO", probeUboBuf, 0u, sizeof(ProbeUBO)));
        EXPECT_TRUE(pwd.TryAddCombinedImageSampler("uClipmapBase", baseTex, pointSampler));
        EXPECT_TRUE(pwd.TryAddCombinedImageSampler("uClipmapMinMax", minMaxTex, pointSampler));
        EXPECT_TRUE(pwd.TryAddStorageBuffer("ProbeRayInBuffer", rayInBuf, 0u, rayInDesc.size));
        EXPECT_TRUE(pwd.TryAddStorageBuffer("ProbeRayOutBuffer", rayOutBuf, 0u, rayOutDesc.size));
        EXPECT_TRUE(pwd.TryAddStorageBuffer("GIWaterPlaneBuffer", waterBuf, 0u, sizeof(GIWaterPlaneBufferGPU)));
        pwd.Flush();
        cl->BindDescriptorSet(0, pds, probeKernel.Pipeline);
        cl->Dispatch((static_cast<uint32_t>(rays.size()) + 63u) / 64u, 1u, 1u);

        cl->Barrier(
            ResourceBarrier::CreateBufferBarrier(rayOutBuf, ResourceState::UnorderedAccess, ResourceState::CopySource));
        cl->CopyBuffer(rayOutBuf, rayReadback, rayOutDesc.size, 0u, 0u);
        cl->End();

        std::vector<CommandList*> lists{cl.get()};
        device->ExecuteCommandLists(lists);
        device->WaitForIdle();
    }

    run.Results.resize(rays.size());
    void* mapped = device->MapBuffer(rayReadback);
    EXPECT_NE(mapped, nullptr);
    if (mapped)
    {
        std::memcpy(run.Results.data(), mapped, rayOutDesc.size);
        device->UnmapBuffer(rayReadback);
    }
    run.ValidationErrors = device->GetValidationStats().ErrorCount;
    return run;
}

DenseMarchHit DenseCpuSphereReliefMarch(const GameEngine::Mathematics::WorldPosition& planetCenterWS, double radius,
                                        float reliefAmplitude, float reliefFrequency, uint32_t reliefOctaves,
                                        const GameEngine::Mathematics::WorldPosition& rayOriginWS,
                                        const GameEngine::Mathematics::Vector3F64& rayDirWS, double tMin, double tMax,
                                        double stepSize)
{
    double prevT = tMin;
    bool prevValid = false;
    double prevDiff = 0.0;
    for (double t = tMin; t <= tMax; t += stepSize)
    {
        const GameEngine::Mathematics::WorldPosition p{
            rayOriginWS.X + rayDirWS.X * t,
            rayOriginWS.Y + rayDirWS.Y * t,
            rayOriginWS.Z + rayDirWS.Z * t,
        };
        const GameEngine::Mathematics::Vector3F64 off = p.ExactOffsetFrom(planetCenterWS);
        const double r = off.Length();
        if (r <= 1.0e-6)
            continue;
        const GameEngine::Mathematics::Vector3 dir(static_cast<float>(off.X / r), static_cast<float>(off.Y / r),
                                                   static_cast<float>(off.Z / r));
        const double surfR =
            radius + static_cast<double>(PlanetRelief(dir.x, dir.y, dir.z, reliefAmplitude, reliefFrequency,
                                                      reliefOctaves));
        const double diff = surfR - r;
        if (diff >= 0.0)
        {
            if (prevValid && prevDiff < 0.0)
            {
                const double frac = -prevDiff / (diff - prevDiff);
                return {true, static_cast<float>(prevT + frac * (t - prevT))};
            }
            return {true, static_cast<float>(t)};
        }
        prevValid = true;
        prevDiff = diff;
        prevT = t;
    }
    return {false, static_cast<float>(tMax)};
}
} // namespace

TEST(GITerrainClipmapTests, CurvatureGPUParamsLayoutAndDoublePrecisionTangentFrame)
{
    // Lock std140 byte layout and planar identity defaults.
    EXPECT_EQ(sizeof(GITerrainClipmapGPUParams), 368u);
    EXPECT_EQ(offsetof(GITerrainClipmapGPUParams, LevelOriginRelXZTexel), 16u);
    EXPECT_EQ(offsetof(GITerrainClipmapGPUParams, LevelStorageOrigin), 160u);
    EXPECT_EQ(offsetof(GITerrainClipmapGPUParams, CurvatureParams), 304u);
    EXPECT_EQ(offsetof(GITerrainClipmapGPUParams, TangentRight), 320u);
    EXPECT_EQ(offsetof(GITerrainClipmapGPUParams, TangentUp), 336u);
    EXPECT_EQ(offsetof(GITerrainClipmapGPUParams, TangentForward), 352u);

    std::array<GITerrainClipmapLevelState, kGITerrainClipmapLevels> states{};
    const GITerrainClipmapGPUParams planar = BuildGITerrainClipmapGPUParams(states, 128.0, -64.0);
    EXPECT_EQ(planar.LevelCount, kGITerrainClipmapLevels);
    EXPECT_FLOAT_EQ(planar.CurvatureParams.x, 0.0f);
    EXPECT_FLOAT_EQ(planar.CurvatureParams.y, 0.0f);
    EXPECT_FLOAT_EQ(planar.CurvatureParams.z, 0.0f);
    EXPECT_FLOAT_EQ(planar.CurvatureParams.w, 0.0f);
    EXPECT_FLOAT_EQ(planar.TangentRight.x, 1.0f);
    EXPECT_FLOAT_EQ(planar.TangentRight.y, 0.0f);
    EXPECT_FLOAT_EQ(planar.TangentRight.z, 0.0f);
    EXPECT_FLOAT_EQ(planar.TangentUp.x, 0.0f);
    EXPECT_FLOAT_EQ(planar.TangentUp.y, 1.0f);
    EXPECT_FLOAT_EQ(planar.TangentUp.z, 0.0f);
    EXPECT_FLOAT_EQ(planar.TangentUp.w, 0.0f);
    EXPECT_FLOAT_EQ(planar.TangentForward.x, 0.0f);
    EXPECT_FLOAT_EQ(planar.TangentForward.y, 0.0f);
    EXPECT_FLOAT_EQ(planar.TangentForward.z, 1.0f);

    // Double-precision tangent-frame orthonormality across poles, equator, and arbitrary diagonal on Earth scale.
    constexpr double kEarthRadius = 6360000.0;
    const GameEngine::Mathematics::WorldPosition planetCenter{1250000.0, -750000.0, 2100000.0};
    const std::array<GameEngine::Mathematics::Vector3F64, 8> dirs = {
        GameEngine::Mathematics::Vector3F64{0.0, 1.0, 0.0},
        GameEngine::Mathematics::Vector3F64{0.0, -1.0, 0.0},
        GameEngine::Mathematics::Vector3F64{1.0, 0.0, 0.0},
        GameEngine::Mathematics::Vector3F64{-1.0, 0.0, 0.0},
        GameEngine::Mathematics::Vector3F64{0.0, 0.0, 1.0},
        GameEngine::Mathematics::Vector3F64{0.0, 0.0, -1.0},
        GameEngine::Mathematics::Vector3F64{0.4, 0.7, -0.5916079783099616}.Normalize(),
        GameEngine::Mathematics::Vector3F64{-0.25, -0.35, 0.9027735042633894}.Normalize(),
    };

    for (const auto& dir : dirs)
    {
        const GameEngine::Mathematics::WorldPosition anchorWS{
            planetCenter.X + dir.X * (kEarthRadius + 45.0),
            planetCenter.Y + dir.Y * (kEarthRadius + 45.0),
            planetCenter.Z + dir.Z * (kEarthRadius + 45.0),
        };
        GITerrainClipmapTangentFrame frame{};
        ASSERT_TRUE(BuildGITerrainClipmapTangentFrame(planetCenter, kEarthRadius, anchorWS, frame));
        EXPECT_TRUE(frame.IsValid());
        EXPECT_NEAR(frame.Right.Length(), 1.0, 1e-14);
        EXPECT_NEAR(frame.Up.Length(), 1.0, 1e-14);
        EXPECT_NEAR(frame.Forward.Length(), 1.0, 1e-14);
        EXPECT_NEAR(GameEngine::Mathematics::Vector3F64::Dot(frame.Right, frame.Up), 0.0, 1e-14);
        EXPECT_NEAR(GameEngine::Mathematics::Vector3F64::Dot(frame.Right, frame.Forward), 0.0, 1e-14);
        EXPECT_NEAR(GameEngine::Mathematics::Vector3F64::Dot(frame.Up, frame.Forward), 0.0, 1e-14);
        const double det = GameEngine::Mathematics::Vector3F64::Dot(
            frame.Right, GameEngine::Mathematics::Vector3F64::Cross(frame.Up, frame.Forward));
        EXPECT_NEAR(det, 1.0, 1e-14);
        EXPECT_NEAR(frame.Kappa, 0.5 / kEarthRadius, 1e-20);
        EXPECT_NEAR(frame.TangentPointWS.ExactOffsetFrom(planetCenter).Length(), kEarthRadius, 1e-6);

        // Verify double-precision anchor-sector rebasing keeps tanOriginRel small and accurate.
        GameEngine::Mathematics::Vector3Int sector{};
        GameEngine::Mathematics::Vector3 local{};
        anchorWS.ToSector(sector, local);
        const GameEngine::Mathematics::WorldPosition sectorOriginWS =
            GameEngine::Mathematics::WorldPosition::FromSector(sector, {0.0f, 0.0f, 0.0f});
        const GITerrainClipmapUpdatePlan plan =
            PlanGITerrainClipmapSphericalUpdate(states, frame, anchorWS, true, kGITerrainClipmapBaseTexelSize);
        EXPECT_TRUE(plan.HasWork());
        const GITerrainClipmapGPUParams gpu = BuildGITerrainClipmapSphericalGPUParams(states, frame, sectorOriginWS);
        EXPECT_EQ(gpu.LevelCount, kGITerrainClipmapLevels);
        EXPECT_NEAR(gpu.CurvatureParams.z, static_cast<float>(0.5 / kEarthRadius), 1e-13f);
        EXPECT_NEAR(gpu.CurvatureParams.w, static_cast<float>(kEarthRadius), 1.0f);

        // Anchor point rotated into tangent space must land at exact altitude 45.0 m above base sphere.
        const GameEngine::Mathematics::Vector3 rel = anchorWS - sectorOriginWS;
        const float yTan = (rel.x * gpu.TangentUp.x + rel.y * gpu.TangentUp.y + rel.z * gpu.TangentUp.z) -
                           gpu.TangentUp.w;
        EXPECT_NEAR(yTan, 45.0f, 1e-3f);
    }

    // Invalid inputs and extreme overflow/underflow radii rejected cleanly.
    GITerrainClipmapTangentFrame badFrame{};
    EXPECT_FALSE(BuildGITerrainClipmapTangentFrame(planetCenter, 0.0, planetCenter, badFrame));
    EXPECT_FALSE(BuildGITerrainClipmapTangentFrame(planetCenter, -100.0, {planetCenter.X, planetCenter.Y + 10.0, planetCenter.Z}, badFrame));
    EXPECT_FALSE(BuildGITerrainClipmapTangentFrame(planetCenter, kEarthRadius, planetCenter, badFrame));
    EXPECT_FALSE(BuildGITerrainClipmapTangentFrame(
        planetCenter, std::numeric_limits<double>::max(),
        {planetCenter.X, planetCenter.Y + kEarthRadius, planetCenter.Z}, badFrame));
    EXPECT_FALSE(badFrame.IsValid());
    EXPECT_FALSE(BuildGITerrainClipmapTangentFrame(
        planetCenter, std::numeric_limits<double>::min(),
        {planetCenter.X, planetCenter.Y + kEarthRadius, planetCenter.Z}, badFrame));
    EXPECT_FALSE(badFrame.IsValid());
    EXPECT_TRUE(std::isnan(ComputeGITerrainClipmapPlanetAltitude(planetCenter, 0.0, planetCenter)));

    // Planar march (kappa == 0) must stay completely immune to unvalidated NaN in CurvatureParams.xy.
    PlanarTerrainBounds planarBounds{};
    planarBounds.TerrainX = -64.0;
    planarBounds.TerrainZ = -64.0;
    planarBounds.SizeX = 128.0f;
    planarBounds.SizeZ = 128.0f;
    planarBounds.CasterSizeX = 128.0f;
    planarBounds.CasterSizeZ = 128.0f;
    planarBounds.HeightScale = 1.0f;
    const SyntheticHeightField flatField = MakeField(32u, 128.0f, -64.0f, -64.0f, [](float, float) { return 5.0f; });
    CpuClipmapStorage planarStorage;
    const GITerrainClipmapUpdatePlan planarPlan =
        PlanGITerrainClipmapUpdate(planarStorage.States, 0.0, 0.0, planarBounds, {}, true);
    planarStorage.ApplyPlan(planarPlan, flatField, planarBounds, SampleSyntheticTerrainColor);
    planarStorage.Params = BuildGITerrainClipmapGPUParams(planarStorage.States, 0.0, 0.0);
    gCpuClipmap = &planarStorage;
    MarchShader::GE_GITerrainClipmapDesc nanCurvPlanarDesc = MakeShaderDesc(planarStorage.Params);
    nanCurvPlanarDesc.CurvatureParams = {std::numeric_limits<float>::quiet_NaN(),
                                         std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f};
    const MarchShader::GE_GITerrainMarchHit planarHit =
        MarchShader::GE_GITerrainMarch(nanCurvPlanarDesc, {0.0f, 25.0f, 0.0f}, {0.0f, -1.0f, 0.0f}, 0.1f, 100.0f);
    EXPECT_TRUE(planarHit.Hit);
    EXPECT_NEAR(planarHit.HitT, 20.0f, 1e-4f);
    EXPECT_NEAR(planarHit.NormalWS.y, 1.0f, 1e-5f);
}

TEST(GITerrainClipmapTests, AnalyticSphereGpuMarchSmallMoonAndEarthWithGrazingAndConvexCulling)
{
    // Verify spherical GPU march across Small (10 km), Moon (1,737 km), and Earth (6,360 km) planets:
    // true-sphere drops and normals, convex-parabola pyramid culling, limb misses, and Earth-scale
    // grazing rays under the spherical quadratic solver threshold.

    // --- 1. Small planet (R = 10 km) at a tilted diagonal location ---
    {
        constexpr double kRadius = 10000.0;
        const double kappa = 0.5 / kRadius;
        const GameEngine::Mathematics::WorldPosition center{5000.0, -3000.0, 2000.0};
        const GameEngine::Mathematics::Vector3F64 upDir = GameEngine::Mathematics::Vector3F64(0.3, 0.85, -0.433).Normalize();
        const GameEngine::Mathematics::WorldPosition viewWS{
            center.X + upDir.X * (kRadius + 20.0),
            center.Y + upDir.Y * (kRadius + 20.0),
            center.Z + upDir.Z * (kRadius + 20.0),
        };
        GITerrainClipmapTangentFrame frame{};
        ASSERT_TRUE(BuildGITerrainClipmapTangentFrame(center, kRadius, viewWS, frame));
        GameEngine::Mathematics::Vector3Int sector{};
        GameEngine::Mathematics::Vector3 local{};
        viewWS.ToSector(sector, local);
        const GameEngine::Mathematics::WorldPosition sectorOriginWS =
            GameEngine::Mathematics::WorldPosition::FromSector(sector, {0.0f, 0.0f, 0.0f});

        auto tanToAnchorRel = [&](double tx, double ty, double tz) -> GameEngine::Mathematics::Vector3 {
            const GameEngine::Mathematics::WorldPosition p{
                frame.TangentPointWS.X + frame.Right.X * tx + frame.Up.X * ty + frame.Forward.X * tz,
                frame.TangentPointWS.Y + frame.Right.Y * tx + frame.Up.Y * ty + frame.Forward.Y * tz,
                frame.TangentPointWS.Z + frame.Right.Z * tx + frame.Up.Z * ty + frame.Forward.Z * tz,
            };
            return p - sectorOriginWS;
        };
        auto tanDirToWorld = [&](double dx, double dy, double dz) -> GameEngine::Mathematics::Vector3 {
            const GameEngine::Mathematics::Vector3F64 w =
                (frame.Right * dx + frame.Up * dy + frame.Forward * dz).Normalize();
            return {static_cast<float>(w.X), static_cast<float>(w.Y), static_cast<float>(w.Z)};
        };

        std::vector<ProbeRayInputGpu> rays;
        // Ray 0: straight down at tangent point (x=0, z=0) from y=50 m -> exact hit at t = 50 m, normal = frame.Up.
        AppendNormalizedProbeRay(rays, tanToAnchorRel(0.0, 50.0, 0.0), tanDirToWorld(0.0, -1.0, 0.0), 0.1f, 500.0f);
        // Ray 1: downward at x = +1500 m from y = 100 m -> true sphere drop sqrt(R^2 - 1500^2) - R = -113.14 m.
        AppendNormalizedProbeRay(rays, tanToAnchorRel(1500.0, 100.0, 0.0), tanDirToWorld(0.0, -1.0, 0.0), 0.1f, 1000.0f);
        // Ray 2: horizontal ray from (0, 20, 0) along +Right -> curves away from planet and misses cleanly.
        AppendNormalizedProbeRay(rays, tanToAnchorRel(0.0, 20.0, 0.0), tanDirToWorld(1.0, 0.0, 0.0), 0.1f, 8000.0f);
        // Ray 3: paraboloid-dipping ray at x = 2304 m clears the true sphere by 1.93 m and must miss.
        const double xMid = 2304.0;
        const double slope = -2.0 * kappa * xMid; // -0.2304
        const double yAtMid = -kappa * xMid * xMid - 1.5;
        const double yAt0 = yAtMid - slope * xMid;
        AppendNormalizedProbeRay(rays, tanToAnchorRel(0.0, yAt0, 16.0), tanDirToWorld(1.0, slope, 0.0), 0.1f, 4000.0f);
        // Ray 4: sky miss past limb (r > R) must not hit an infinite paraboloid skirt.
        AppendNormalizedProbeRay(rays, tanToAnchorRel(12000.0, 500.0, 0.0), tanDirToWorld(0.0, -1.0, 0.0), 0.1f, 20000.0f);
        // Ray 5: convex-parabola pyramid culling ray with entry/exit above L5 block [2048, 2560] nodeMaxH,
        // dipping 0.50 m below the true sphere at midpoint x = 2304 m.
        const double sMid = std::sqrt(kRadius * kRadius - (xMid * xMid + 16.0 * 16.0));
        const double yTrueMid = sMid - kRadius;
        const double yAtMid5 = yTrueMid - 0.5;
        const double yAt05 = yAtMid5 - slope * xMid;
        AppendNormalizedProbeRay(rays, tanToAnchorRel(0.0, yAt05, 16.0), tanDirToWorld(1.0, slope, 0.0), 0.1f, 4000.0f);

        const SphericalGpuProbeRun run = RunSphericalBakeAndMarchOnGpu(frame, sectorOriginWS, viewWS, 0.0f, 1.0f, 1u, rays);
        if (run.Skipped)
            GTEST_SKIP() << run.SkipReason;
        EXPECT_EQ(run.ValidationErrors, 0u);
        ASSERT_EQ(run.Results.size(), rays.size());

        // Ray 0: exact vertical hit at north tangent pole.
        EXPECT_EQ(run.Results[0].Meta.X, 1u);
        EXPECT_NEAR(run.Results[0].NormalHitT.w, 50.0f, 0.05f);
        const float dotUp0 = run.Results[0].NormalHitT.x * static_cast<float>(frame.Up.X) +
                             run.Results[0].NormalHitT.y * static_cast<float>(frame.Up.Y) +
                             run.Results[0].NormalHitT.z * static_cast<float>(frame.Up.Z);
        EXPECT_GT(dotUp0, 0.9999f);

        // Ray 1: true sphere drop (-113.14 m -> hitT = 213.14 m) and true sphere normal at x = +1500 m.
        EXPECT_EQ(run.Results[1].Meta.X, 1u);
        EXPECT_NEAR(run.Results[1].NormalHitT.w, 213.14f, 0.25f);
        const double s1 = std::sqrt(kRadius * kRadius - 1500.0 * 1500.0);
        const GameEngine::Mathematics::Vector3 expectedNormal1 = tanDirToWorld(1500.0, s1, 0.0);
        const float dotN1 = run.Results[1].NormalHitT.x * expectedNormal1.x +
                            run.Results[1].NormalHitT.y * expectedNormal1.y +
                            run.Results[1].NormalHitT.z * expectedNormal1.z;
        EXPECT_GT(dotN1, 0.9995f) << "curved geometric normal rotated to world space must match true sphere";

        // Ray 2: horizontal ray escapes above curved horizon.
        EXPECT_EQ(run.Results[2].Meta.X, 0u);

        // Ray 3: clears the true sphere by 1.93 m and must miss.
        EXPECT_EQ(run.Results[3].Meta.X, 0u)
            << "ray clearing the true sphere by 1.93 m must miss instead of hitting a paraboloid overshoot";

        // Ray 4: past limb misses cleanly.
        EXPECT_EQ(run.Results[4].Meta.X, 0u);

        // Ray 5: convex-parabola interior minimum catches grazing hit inside coarse L5 pyramid block.
        const GameEngine::Mathematics::Vector3F64 oc5(0.0, kRadius + yAt05, 16.0);
        const GameEngine::Mathematics::Vector3F64 dir5 = GameEngine::Mathematics::Vector3F64(1.0, slope, 0.0).Normalize();
        const double b5 = GameEngine::Mathematics::Vector3F64::Dot(oc5, dir5);
        const double c5 = GameEngine::Mathematics::Vector3F64::Dot(oc5, oc5) - kRadius * kRadius;
        const double expectedHitT5 = -b5 - std::sqrt(std::max(b5 * b5 - c5, 0.0));
        EXPECT_EQ(run.Results[5].Meta.X, 1u)
            << "grazing horizon ray dipping below true sphere inside coarse pyramid block must NOT be false-skipped";
        EXPECT_EQ(run.Results[5].Meta.W, 0u) << "must be an analytic hit, not a step-cap hit";
        EXPECT_NEAR(run.Results[5].NormalHitT.w, static_cast<float>(expectedHitT5), 4.0f);
    }

    // --- 2. Moon (R = 1,737 km) ---
    {
        constexpr double kMoonRadius = 1737000.0;
        const double kappa = 0.5 / kMoonRadius;
        const GameEngine::Mathematics::WorldPosition center{0.0, 0.0, 0.0};
        const GameEngine::Mathematics::WorldPosition viewWS{kMoonRadius + 100.0, 0.0, 0.0}; // Equator (+X)
        GITerrainClipmapTangentFrame frame{};
        ASSERT_TRUE(BuildGITerrainClipmapTangentFrame(center, kMoonRadius, viewWS, frame));
        GameEngine::Mathematics::Vector3Int sector{};
        GameEngine::Mathematics::Vector3 local{};
        viewWS.ToSector(sector, local);
        const GameEngine::Mathematics::WorldPosition sectorOriginWS =
            GameEngine::Mathematics::WorldPosition::FromSector(sector, {0.0f, 0.0f, 0.0f});

        auto tanToAnchorRel = [&](double tx, double ty, double tz) -> GameEngine::Mathematics::Vector3 {
            const GameEngine::Mathematics::WorldPosition p{
                frame.TangentPointWS.X + frame.Right.X * tx + frame.Up.X * ty + frame.Forward.X * tz,
                frame.TangentPointWS.Y + frame.Right.Y * tx + frame.Up.Y * ty + frame.Forward.Y * tz,
                frame.TangentPointWS.Z + frame.Right.Z * tx + frame.Up.Z * ty + frame.Forward.Z * tz,
            };
            return p - sectorOriginWS;
        };
        auto tanDirToWorld = [&](double dx, double dy, double dz) -> GameEngine::Mathematics::Vector3 {
            const GameEngine::Mathematics::Vector3F64 w =
                (frame.Right * dx + frame.Up * dy + frame.Forward * dz).Normalize();
            return {static_cast<float>(w.X), static_cast<float>(w.Y), static_cast<float>(w.Z)};
        };

        std::vector<ProbeRayInputGpu> rays;
        // Ray 0: downward at x = 20,000 m -> parabolic drop = -20000^2 / (2*1737000) = -115.141 m.
        AppendNormalizedProbeRay(rays, tanToAnchorRel(20000.0, 50.0, 0.0), tanDirToWorld(0.0, -1.0, 0.0), 0.1f, 500.0f);
        // Ray 1: grazing ray from (0, 25, 0) tilted below Moon horizon (tan(alpha_h) = sqrt(50 / 1.737e6) = 0.005365).
        // Use slope = -0.0065 (clearly hits Moon around x = 6700 m).
        AppendNormalizedProbeRay(rays, tanToAnchorRel(0.0, 25.0, 0.0), tanDirToWorld(1.0, -0.0065, 0.0), 0.1f, 30000.0f);
        // Ray 2: ray at slope = -0.0040 (would hit a flat Moon at 6250 m, but misses curved Moon because horizon is 0.005365!).
        AppendNormalizedProbeRay(rays, tanToAnchorRel(0.0, 25.0, 0.0), tanDirToWorld(1.0, -0.0040, 0.0), 0.1f, 30000.0f);

        const SphericalGpuProbeRun run = RunSphericalBakeAndMarchOnGpu(frame, sectorOriginWS, viewWS, 0.0f, 1.0f, 1u, rays);
        if (run.Skipped)
            GTEST_SKIP() << run.SkipReason;
        EXPECT_EQ(run.ValidationErrors, 0u);
        ASSERT_EQ(run.Results.size(), rays.size());

        const double expectedDrop = kappa * 20000.0 * 20000.0;
        EXPECT_EQ(run.Results[0].Meta.X, 1u);
        EXPECT_NEAR(run.Results[0].NormalHitT.w, static_cast<float>(50.0 + expectedDrop), 0.25f);
        const GameEngine::Mathematics::Vector3 expectedMoonN = tanDirToWorld(2.0 * kappa * 20000.0, 1.0, 0.0);
        const float dotMoonN = run.Results[0].NormalHitT.x * expectedMoonN.x +
                               run.Results[0].NormalHitT.y * expectedMoonN.y +
                               run.Results[0].NormalHitT.z * expectedMoonN.z;
        EXPECT_GT(dotMoonN, 0.9999f);

        // Ray 1 exact paraboloid hit: -kappa * x^2 = 25 - 0.0065 * x => kappa*x^2 - 0.0065*x + 25 = 0.
        const double disc1 = 0.0065 * 0.0065 - 4.0 * kappa * 25.0;
        const double hitX1 = (0.0065 - std::sqrt(disc1)) / (2.0 * kappa);
        const double hitT1 = hitX1 * std::sqrt(1.0 + 0.0065 * 0.0065);
        EXPECT_EQ(run.Results[1].Meta.X, 1u);
        EXPECT_NEAR(run.Results[1].NormalHitT.w, static_cast<float>(hitT1), 2.0f);

        // Ray 2 clears the curved Moon horizon completely!
        EXPECT_EQ(run.Results[2].Meta.X, 0u);
    }

    // --- 3. Earth (R = 6,360 km, kappa = 7.8616e-8) ---
    {
        constexpr double kEarthRadius = 6360000.0;
        const double kappa = 0.5 / kEarthRadius;
        const GameEngine::Mathematics::WorldPosition center{0.0, 0.0, 0.0};
        const GameEngine::Mathematics::WorldPosition viewWS{0.0, kEarthRadius + 10.0, 0.0};
        GITerrainClipmapTangentFrame frame{};
        ASSERT_TRUE(BuildGITerrainClipmapTangentFrame(center, kEarthRadius, viewWS, frame));
        GameEngine::Mathematics::Vector3Int sector{};
        GameEngine::Mathematics::Vector3 local{};
        viewWS.ToSector(sector, local);
        const GameEngine::Mathematics::WorldPosition sectorOriginWS =
            GameEngine::Mathematics::WorldPosition::FromSector(sector, {0.0f, 0.0f, 0.0f});

        auto tanToAnchorRel = [&](double tx, double ty, double tz) -> GameEngine::Mathematics::Vector3 {
            const GameEngine::Mathematics::WorldPosition p{
                frame.TangentPointWS.X + frame.Right.X * tx + frame.Up.X * ty + frame.Forward.X * tz,
                frame.TangentPointWS.Y + frame.Right.Y * tx + frame.Up.Y * ty + frame.Forward.Y * tz,
                frame.TangentPointWS.Z + frame.Right.Z * tx + frame.Up.Z * ty + frame.Forward.Z * tz,
            };
            return p - sectorOriginWS;
        };

        // Diagonal across L8 cell [16384, 16640] x [0, 256] (s = 256 m, cell diagonal = 362.04 m).
        // Match the GPU's fp32 kappa constant so sub-millimeter clearance is unaffected by f64->f32 curvature rounding.
        const double kappaGpu = static_cast<double>(static_cast<float>(kappa));
        const double xStart = 16384.0;
        const double zStart = 0.0;
        const double xMid = 16512.0;
        const double zMid = 128.0;
        const double invSqrt2 = 1.0 / std::sqrt(2.0);
        const double dHoriz = 128.0 * std::sqrt(2.0); // half-diagonal (181.02 m)
        // True sphere height and directional slope along (1/sqrt(2), 1/sqrt(2)) at (xMid, zMid).
        const double r2Mid = xMid * xMid + zMid * zMid;
        const double rrMid = r2Mid / (kEarthRadius * kEarthRadius);
        const double uMid = std::sqrt(1.0 - rrMid);
        const double sphereResidualMid = (0.5 * kEarthRadius * rrMid * rrMid) / ((1.0 + uMid) * (1.0 + uMid));
        const double slope = -(xMid * invSqrt2 + zMid * invSqrt2) / (kEarthRadius * uMid);
        const double ySurfMid = -kappaGpu * r2Mid - sphereResidualMid;

        std::vector<ProbeRayInputGpu> rays;
        // Ray 0 (Earth grazing sky-clear ray): clears the sphere by +1.0 mm at midpoint (16512, 128).
        // Across the 362 m diagonal the bulge is 2.58 mm, so the quadratic solver must resolve kappa cleanly.
        const double yClearStart = (ySurfMid + 0.001) - slope * dHoriz;
        AppendNormalizedProbeRay(rays, tanToAnchorRel(xStart, yClearStart, zStart),
                                 {static_cast<float>(invSqrt2), static_cast<float>(slope),
                                  static_cast<float>(invSqrt2)},
                                 0.0f, 362.0f);

        // Ray 1 (Earth grazing HIT ray): dips -1.0 mm below Earth at midpoint (16512, 128).
        // Exact quadratic hit: dt = 181.02 - sqrt(0.001 / kappa) = 68.24 m (linear fallback errs by ~13 m).
        const double yHitStart = (ySurfMid - 0.001) - slope * dHoriz;
        AppendNormalizedProbeRay(rays, tanToAnchorRel(xStart, yHitStart, zStart),
                                 {static_cast<float>(invSqrt2), static_cast<float>(slope),
                                  static_cast<float>(invSqrt2)},
                                 0.0f, 362.0f);

        // Ray 2 (Earth L8 curvature drop at x = 25,000 m): drop = -25000^2 / (2*6360000) = -49.135 m.
        AppendNormalizedProbeRay(rays, tanToAnchorRel(25000.0, 20.0, 0.0), {0.0f, -1.0f, 0.0f}, 0.1f, 200.0f);
        // Ray 3 (Earth macro horizon hit from 50 m altitude, slope -0.0044 -> curved hit at ~15.88 km vs 11.36 km flat).
        AppendNormalizedProbeRay(rays, tanToAnchorRel(0.0, 50.0, 0.0), {1.0f, -0.0044f, 0.0f}, 0.1f, 30000.0f);
        // Ray 4 (Earth macro horizon miss from 50 m altitude, slope -0.0035 -> misses curved Earth despite flat hit at 14.3 km).
        AppendNormalizedProbeRay(rays, tanToAnchorRel(0.0, 50.0, 0.0), {1.0f, -0.0035f, 0.0f}, 0.1f, 30000.0f);

        const SphericalGpuProbeRun run = RunSphericalBakeAndMarchOnGpu(frame, sectorOriginWS, viewWS, 0.0f, 1.0f, 1u, rays);
        if (run.Skipped)
            GTEST_SKIP() << run.SkipReason;
        EXPECT_EQ(run.ValidationErrors, 0u);
        ASSERT_EQ(run.Results.size(), rays.size());

        // Ray 0 must MISS (quadratic solver with 1e-12 threshold resolves Earth kappa = 7.86e-8 cleanly).
        EXPECT_EQ(run.Results[0].Meta.X, 0u)
            << "Earth grazing ray clearing the sphere by 1.0 mm must MISS (hitT=" << run.Results[0].NormalHitT.w << ")";

        // Ray 1 must HIT accurately at the quadratic root (~68.24 m), not the ~13 m-biased linear root (~55.4 m).
        const double expectedDt1 = (dHoriz - std::sqrt(0.001 / kappaGpu)) * std::sqrt(1.0 + slope * slope);
        EXPECT_EQ(run.Results[1].Meta.X, 1u);
        EXPECT_NEAR(run.Results[1].NormalHitT.w, static_cast<float>(expectedDt1), 1.5f);

        // Ray 2 exact vertical drop at 25 km on Earth.
        const double expectedEarthDrop = kappaGpu * 25000.0 * 25000.0;
        EXPECT_EQ(run.Results[2].Meta.X, 1u);
        EXPECT_NEAR(run.Results[2].NormalHitT.w, static_cast<float>(20.0 + expectedEarthDrop), 0.1f);

        // Ray 3 & 4 macro Earth horizon hit and miss.
        const double earthDisc = 0.0044 * 0.0044 - 4.0 * kappaGpu * 50.0;
        const double expectedEarthHorizonX = (0.0044 - std::sqrt(earthDisc)) / (2.0 * kappaGpu);
        const double expectedEarthHorizonT = expectedEarthHorizonX * std::sqrt(1.0 + 0.0044 * 0.0044);
        EXPECT_EQ(run.Results[3].Meta.X, 1u);
        EXPECT_NEAR(run.Results[3].NormalHitT.w, static_cast<float>(expectedEarthHorizonT), 10.0f);
        EXPECT_EQ(run.Results[4].Meta.X, 0u);
    }
}

TEST(GITerrainClipmapTests, SphericalPlanetReliefGpuBakeAndMarchParityAgainstCpuOracle)
{
    // Real GPU spherical relief bake (heightMode == 3u) sampling CBT_PlanetRelief on a 50 km planet at an oblique
    // off-origin center, verified end-to-end against a dense CPU PlanetRelief ray-march oracle.
    constexpr double kRadius = 50000.0;
    constexpr float kReliefAmp = 80.0f;
    constexpr float kReliefFreq = 12.0f;
    constexpr uint32_t kReliefOctaves = 4u;

    const GameEngine::Mathematics::WorldPosition planetCenter{12000.0, -8000.0, 15000.0};
    const GameEngine::Mathematics::Vector3F64 upDir =
        GameEngine::Mathematics::Vector3F64(0.4, 0.8, -0.45).Normalize();
    const GameEngine::Mathematics::WorldPosition viewWS{
        planetCenter.X + upDir.X * (kRadius + 220.0),
        planetCenter.Y + upDir.Y * (kRadius + 220.0),
        planetCenter.Z + upDir.Z * (kRadius + 220.0),
    };

    GITerrainClipmapTangentFrame frame{};
    ASSERT_TRUE(BuildGITerrainClipmapTangentFrame(planetCenter, kRadius, viewWS, frame));
    GameEngine::Mathematics::Vector3Int sector{};
    GameEngine::Mathematics::Vector3 local{};
    viewWS.ToSector(sector, local);
    const GameEngine::Mathematics::WorldPosition sectorOriginWS =
        GameEngine::Mathematics::WorldPosition::FromSector(sector, {0.0f, 0.0f, 0.0f});

    auto tanToWorldPos = [&](double tx, double ty, double tz) -> GameEngine::Mathematics::WorldPosition {
        return {
            frame.TangentPointWS.X + frame.Right.X * tx + frame.Up.X * ty + frame.Forward.X * tz,
            frame.TangentPointWS.Y + frame.Right.Y * tx + frame.Up.Y * ty + frame.Forward.Y * tz,
            frame.TangentPointWS.Z + frame.Right.Z * tx + frame.Up.Z * ty + frame.Forward.Z * tz,
        };
    };

    struct RaySpec
    {
        GameEngine::Mathematics::WorldPosition OriginWS{};
        GameEngine::Mathematics::Vector3F64 DirWS{};
        float TMin = 0.1f;
        float TMax = 1500.0f;
    };
    std::vector<RaySpec> specs;
    std::vector<ProbeRayInputGpu> rays;

    // 1. Vertical probes directly verifying GPU CBT_PlanetRelief heights against CPU PlanetRelief oracle.
    const std::array<std::pair<double, double>, 5> probeOffsets = {{
        {0.0, 0.0},
        {32.0, -24.0},
        {-60.0, 45.0},
        {180.0, 90.0},
        {-320.0, -140.0},
    }};
    for (const auto& [ox, oz] : probeOffsets)
    {
        const GameEngine::Mathematics::WorldPosition oWS = tanToWorldPos(ox, 220.0, oz);
        const GameEngine::Mathematics::Vector3F64 dWS = (frame.Up * -1.0).Normalize();
        specs.push_back({oWS, dWS, 0.1f, 600.0f});
        const GameEngine::Mathematics::Vector3 oRel = oWS - sectorOriginWS;
        AppendNormalizedProbeRay(rays, oRel, {static_cast<float>(dWS.X), static_cast<float>(dWS.Y), static_cast<float>(dWS.Z)},
                                 0.1f, 600.0f);
    }

    // 2. Oblique azimuth/pitch fan from 220 m altitude across near (L0) and mid-range (L1/L2) relief features.
    const std::array<double, 6> azDegs = {0.0, 60.0, 120.0, 180.0, 240.0, 300.0};
    const std::array<double, 2> pitchDegs = {-28.0, -12.0};
    for (double az : azDegs)
    {
        for (double pitch : pitchDegs)
        {
            const double a = az * GameEngine::Mathematics::Pi / 180.0;
            const double p = pitch * GameEngine::Mathematics::Pi / 180.0;
            const GameEngine::Mathematics::Vector3F64 dWS =
                (frame.Right * (std::cos(p) * std::cos(a)) + frame.Up * std::sin(p) +
                 frame.Forward * (std::cos(p) * std::sin(a)))
                    .Normalize();
            specs.push_back({viewWS, dWS, 0.1f, 2000.0f});
            const GameEngine::Mathematics::Vector3 oRel = viewWS - sectorOriginWS;
            AppendNormalizedProbeRay(rays, oRel,
                                     {static_cast<float>(dWS.X), static_cast<float>(dWS.Y), static_cast<float>(dWS.Z)},
                                     0.1f, 2000.0f);
        }
    }

    // 3. Upward sky ray must miss.
    {
        const GameEngine::Mathematics::Vector3F64 dWS = frame.Up;
        specs.push_back({viewWS, dWS, 0.1f, 2000.0f});
        const GameEngine::Mathematics::Vector3 oRel = viewWS - sectorOriginWS;
        AppendNormalizedProbeRay(rays, oRel, {static_cast<float>(dWS.X), static_cast<float>(dWS.Y), static_cast<float>(dWS.Z)},
                                 0.1f, 2000.0f);
    }

    const SphericalGpuProbeRun run =
        RunSphericalBakeAndMarchOnGpu(frame, sectorOriginWS, viewWS, kReliefAmp, kReliefFreq, kReliefOctaves, rays);
    if (run.Skipped)
        GTEST_SKIP() << run.SkipReason;
    EXPECT_EQ(run.ValidationErrors, 0u);
    ASSERT_EQ(run.Results.size(), rays.size());

    uint32_t matchedHits = 0u;
    float maxErrTexels = 0.0f;
    for (size_t i = 0u; i < specs.size() - 1u; ++i)
    {
        const DenseMarchHit ref = DenseCpuSphereReliefMarch(planetCenter, kRadius, kReliefAmp, kReliefFreq,
                                                            kReliefOctaves, specs[i].OriginWS, specs[i].DirWS,
                                                            specs[i].TMin, specs[i].TMax, 0.05);
        const ProbeRayOutputGpu& got = run.Results[i];
        ASSERT_TRUE(ref.Hit) << "CPU oracle expected hit on ray " << i;
        ASSERT_EQ(got.Meta.X, 1u) << "GPU spherical relief march missed on ray " << i;
        EXPECT_EQ(got.Meta.W, 0u) << "expected analytic hit, not step cap, on ray " << i;

        const float texel = GITerrainClipmapLevelTexelSize(got.Meta.Y);
        const float errTexels = std::fabs(got.NormalHitT.w - ref.HitT) / texel;
        EXPECT_LE(errTexels, 1.5f) << "ray " << i << " level=" << got.Meta.Y << " refT=" << ref.HitT
                                   << " gpuT=" << got.NormalHitT.w;
        maxErrTexels = std::max(maxErrTexels, errTexels);
        ++matchedHits;

        // World-space hit normal must point outward (positive dot with local radial up).
        const float dotOut = got.NormalHitT.x * static_cast<float>(frame.Up.X) +
                             got.NormalHitT.y * static_cast<float>(frame.Up.Y) +
                             got.NormalHitT.z * static_cast<float>(frame.Up.Z);
        EXPECT_GT(dotOut, 0.5f);
        EXPECT_NEAR(got.ColorKind.x, 0.32f, 1.0f / 255.0f + 1e-4f);
        EXPECT_NEAR(got.ColorKind.y, 0.28f, 1.0f / 255.0f + 1e-4f);
        EXPECT_NEAR(got.ColorKind.z, 0.22f, 1.0f / 255.0f + 1e-4f);
    }

    // Upward sky ray misses cleanly.
    EXPECT_EQ(run.Results.back().Meta.X, 0u);
    EXPECT_EQ(matchedHits, static_cast<uint32_t>(specs.size() - 1u));
    ::testing::Test::RecordProperty("SphericalReliefMatchedHits", std::to_string(matchedHits));
    ::testing::Test::RecordProperty("SphericalReliefMaxErrTexels", std::to_string(maxErrTexels));
}

TEST(GITerrainClipmapTests, SphericalPlanetFarFieldTwoKmBakeAndMarchMatchesTrueSphere)
{
    // On a 2 km planet at r = 1.5 km (r/R = 0.75), the exact sphere drops 114.62 m below the
    // paraboloid; verify GPU bake + march matches DenseCpuSphereReliefMarch for smooth and relief spheres.
    constexpr double kRadius = 2000.0;
    const GameEngine::Mathematics::WorldPosition planetCenter{3000.0, -4000.0, 2000.0};
    const GameEngine::Mathematics::Vector3F64 upDir =
        GameEngine::Mathematics::Vector3F64(-0.3, 0.85, 0.433).Normalize();
    const GameEngine::Mathematics::WorldPosition viewWS{
        planetCenter.X + upDir.X * (kRadius + 150.0),
        planetCenter.Y + upDir.Y * (kRadius + 150.0),
        planetCenter.Z + upDir.Z * (kRadius + 150.0),
    };

    GITerrainClipmapTangentFrame frame{};
    ASSERT_TRUE(BuildGITerrainClipmapTangentFrame(planetCenter, kRadius, viewWS, frame));
    GameEngine::Mathematics::Vector3Int sector{};
    GameEngine::Mathematics::Vector3 local{};
    viewWS.ToSector(sector, local);
    const GameEngine::Mathematics::WorldPosition sectorOriginWS =
        GameEngine::Mathematics::WorldPosition::FromSector(sector, {0.0f, 0.0f, 0.0f});

    auto tanToWorldPos = [&](double tx, double ty, double tz) -> GameEngine::Mathematics::WorldPosition {
        return {
            frame.TangentPointWS.X + frame.Right.X * tx + frame.Up.X * ty + frame.Forward.X * tz,
            frame.TangentPointWS.Y + frame.Right.Y * tx + frame.Up.Y * ty + frame.Forward.Y * tz,
            frame.TangentPointWS.Z + frame.Right.Z * tx + frame.Up.Z * ty + frame.Forward.Z * tz,
        };
    };

    struct RaySpec
    {
        GameEngine::Mathematics::WorldPosition OriginWS{};
        GameEngine::Mathematics::Vector3F64 DirWS{};
        float TMin = 0.1f;
        float TMax = 2500.0f;
    };

    const std::array<std::pair<double, double>, 3> farOffsets = {{
        {1500.0, 0.0},
        {1060.66, 1060.66},
        {-1500.0, 0.0},
    }};
    std::vector<RaySpec> specs;
    std::vector<ProbeRayInputGpu> rays;
    const GameEngine::Mathematics::Vector3F64 downWS = (frame.Up * -1.0).Normalize();
    for (const auto& [ox, oz] : farOffsets)
    {
        const GameEngine::Mathematics::WorldPosition oWS = tanToWorldPos(ox, 200.0, oz);
        specs.push_back({oWS, downWS, 0.1f, 2000.0f});
        const GameEngine::Mathematics::Vector3 oRel = oWS - sectorOriginWS;
        AppendNormalizedProbeRay(
            rays, oRel, {static_cast<float>(downWS.X), static_cast<float>(downWS.Y), static_cast<float>(downWS.Z)},
            0.1f, 2000.0f);
    }
    // Oblique ray from above tangent point aiming toward the r = 1.5 km far-field flank.
    {
        const GameEngine::Mathematics::WorldPosition targetWS = tanToWorldPos(1500.0, -680.0, 0.0);
        const GameEngine::Mathematics::Vector3F64 dWS = targetWS.ExactOffsetFrom(viewWS).Normalize();
        specs.push_back({viewWS, dWS, 0.1f, 2500.0f});
        const GameEngine::Mathematics::Vector3 oRel = viewWS - sectorOriginWS;
        AppendNormalizedProbeRay(
            rays, oRel, {static_cast<float>(dWS.X), static_cast<float>(dWS.Y), static_cast<float>(dWS.Z)},
            0.1f, 2500.0f);
    }

    // 1. Smooth 2 km sphere at r = 1.5 km (paraboloid alone errs by 114.62 m).
    {
        const SphericalGpuProbeRun run =
            RunSphericalBakeAndMarchOnGpu(frame, sectorOriginWS, viewWS, 0.0f, 1.0f, 1u, rays);
        if (run.Skipped)
            GTEST_SKIP() << run.SkipReason;
        EXPECT_EQ(run.ValidationErrors, 0u);
        ASSERT_EQ(run.Results.size(), specs.size());

        for (size_t i = 0u; i < specs.size(); ++i)
        {
            const DenseMarchHit ref = DenseCpuSphereReliefMarch(
                planetCenter, kRadius, 0.0f, 1.0f, 1u, specs[i].OriginWS, specs[i].DirWS, specs[i].TMin, specs[i].TMax,
                0.05);
            const ProbeRayOutputGpu& got = run.Results[i];
            ASSERT_TRUE(ref.Hit) << "smooth 2 km CPU oracle expected hit on ray " << i;
            ASSERT_EQ(got.Meta.X, 1u) << "smooth 2 km GPU march missed on ray " << i;
            EXPECT_EQ(got.Meta.W, 0u);
            const float texel = GITerrainClipmapLevelTexelSize(got.Meta.Y);
            EXPECT_NEAR(got.NormalHitT.w, ref.HitT, std::max(1.0f, texel * 0.5f))
                << "smooth 2 km far-field ray " << i << " diverged from true sphere";
        }
    }

    // 2. Relief 2 km sphere (amplitude 40 m) at r = 1.5 km against DenseCpuSphereReliefMarch.
    {
        constexpr float kAmp = 40.0f;
        constexpr float kFreq = 6.0f;
        constexpr uint32_t kOctaves = 4u;
        const SphericalGpuProbeRun run =
            RunSphericalBakeAndMarchOnGpu(frame, sectorOriginWS, viewWS, kAmp, kFreq, kOctaves, rays);
        if (run.Skipped)
            GTEST_SKIP() << run.SkipReason;
        EXPECT_EQ(run.ValidationErrors, 0u);
        ASSERT_EQ(run.Results.size(), specs.size());

        for (size_t i = 0u; i < specs.size(); ++i)
        {
            const DenseMarchHit ref = DenseCpuSphereReliefMarch(
                planetCenter, kRadius, kAmp, kFreq, kOctaves, specs[i].OriginWS, specs[i].DirWS, specs[i].TMin,
                specs[i].TMax, 0.05);
            const ProbeRayOutputGpu& got = run.Results[i];
            ASSERT_TRUE(ref.Hit) << "relief 2 km CPU oracle expected hit on ray " << i;
            ASSERT_EQ(got.Meta.X, 1u) << "relief 2 km GPU march missed on ray " << i;
            EXPECT_EQ(got.Meta.W, 0u);
            const float texel = GITerrainClipmapLevelTexelSize(got.Meta.Y);
            EXPECT_LE(std::fabs(got.NormalHitT.w - ref.HitT) / texel, 1.5f)
                << "relief 2 km far-field ray " << i << " refT=" << ref.HitT << " gpuT=" << got.NormalHitT.w;
        }
    }
}

TEST(GITerrainClipmapTests, PlanarMarchPreservesBitExactLinearRootWhenAbsAIsOneEMinus9)
{
    // For planar terrain (kappa == 0), a cell with |A| = 1e-9 must take the linear root -C / B
    // bit-for-bit identically to the planar 1e-7 threshold rather than the spherical 1e-12 quadratic path.
    CpuClipmapStorage storage;
    for (uint32_t lv = 0u; lv < kGITerrainClipmapLevels; ++lv)
        storage.States[lv] = {0, 0, true};
    storage.Params = BuildGITerrainClipmapGPUParams(storage.States, 0.0, 0.0);

    const ColorLinear color(0.25f, 0.35f, 0.15f, 1.0f);
    constexpr float kH11 = 2.0e-9f;
    storage.Base[0][0u] = PackGITerrainClipmapTexel(0.0f, color, true);
    storage.Base[0][1u] = PackGITerrainClipmapTexel(0.0f, color, true);
    storage.Base[0][kGITerrainClipmapRes] = PackGITerrainClipmapTexel(0.0f, color, true);
    storage.Base[0][kGITerrainClipmapRes + 1u] = PackGITerrainClipmapTexel(kH11, color, true);
    storage.RebuildMinMax(1u);

    gCpuClipmap = &storage;
    const MarchShader::GE_GITerrainClipmapDesc desc = MakeShaderDesc(storage.Params);
    ASSERT_FLOAT_EQ(desc.CurvatureParams.z, 0.0f);

    const MarchShader::vec3 origin{0.0f, 3.5e-5f, 0.0f};
    const MarchShader::vec3 dir = MarchShader::normalize(MarchShader::vec3{1.0f, -1.0e-4f, 1.0f});
    constexpr float kTStart = 0.0f;
    constexpr float kTEnd = 1.4f;

    const float aCoeff = kH11 * dir.x * dir.z;
    const float bCoeff = -dir.y;
    const float cCoeff = -origin.y;
    ASSERT_GT(std::fabs(aCoeff), 1e-12f);
    ASSERT_LT(std::fabs(aCoeff), 1e-7f);
    ASSERT_NEAR(std::fabs(aCoeff), 1.0e-9f, 1.0e-11f);

    const float expectedLinearRoot = kTStart + (-cCoeff / bCoeff);
    const float disc = bCoeff * bCoeff - 4.0f * aCoeff * cCoeff;
    const float sDisc = std::sqrt(disc);
    const float q = -0.5f * (bCoeff + (bCoeff >= 0.0f ? sDisc : -sDisc));
    const float quadraticRoot = kTStart + (cCoeff / q);
    ASSERT_NE(std::memcmp(&expectedLinearRoot, &quadraticRoot, sizeof(float)), 0)
        << "test setup must distinguish the linear root from the quadratic root bit-for-bit";

    const MarchShader::GE_GITerrainMarchHit hit =
        MarchShader::GE_GIClipmapIntersectLeafCell(desc, 0, 0, 0, origin, dir, kTStart, kTEnd);
    ASSERT_TRUE(hit.Hit);
    EXPECT_EQ(std::memcmp(&hit.HitT, &expectedLinearRoot, sizeof(float)), 0)
        << "planar cell with |A| = 1e-9 must return bit-exact linear root (got=" << hit.HitT
        << ", expected=" << expectedLinearRoot << ", quad=" << quadraticRoot << ")";
}

TEST(GITerrainClipmapTests, UneditedPlanetReliefRowMatchesClosedFormSphericalClipmapBakeAtFinestTexel)
{
    // Proves the planet page height-row generator (CBTTerrain::PlanetReliefRow) agrees with the closed-form
    // vertical-column sphere+relief formula baked into gi_terrain_clipmap_bake.comp at finest L0 clipmap texels.
    constexpr double kRadius = 50000.0;
    constexpr float kReliefAmp = 80.0f;
    constexpr float kReliefFreq = 12.0f;
    constexpr uint32_t kReliefOctaves = 4u;
    constexpr float kFinestTexel = kGITerrainClipmapBaseTexelSize; // 1.0 m

    const GameEngine::Mathematics::WorldPosition planetCenter{12000.0, -8000.0, 15000.0};
    const GameEngine::Mathematics::Vector3F64 upDir =
        GameEngine::Mathematics::Vector3F64(0.4, 0.8, -0.45).Normalize();
    const GameEngine::Mathematics::WorldPosition viewWS{
        planetCenter.X + upDir.X * (kRadius + 200.0),
        planetCenter.Y + upDir.Y * (kRadius + 200.0),
        planetCenter.Z + upDir.Z * (kRadius + 200.0),
    };

    GITerrainClipmapTangentFrame frame{};
    ASSERT_TRUE(BuildGITerrainClipmapTangentFrame(planetCenter, kRadius, viewWS, frame));

    constexpr size_t kRowSamples = 64u;
    std::vector<GameEngine::Mathematics::Vector3> sampleDirs(kRowSamples);
    std::vector<double> bakedRadialElevation(kRowSamples, 0.0);

    const float radiusF = static_cast<float>(kRadius);
    const float invR = 1.0f / radiusF;
    const double kappa = 0.5 / kRadius;
    const GameEngine::Mathematics::Vector3 tanRight(
        static_cast<float>(frame.Right.X), static_cast<float>(frame.Right.Y), static_cast<float>(frame.Right.Z));
    const GameEngine::Mathematics::Vector3 tanUp(
        static_cast<float>(frame.Up.X), static_cast<float>(frame.Up.Y), static_cast<float>(frame.Up.Z));
    const GameEngine::Mathematics::Vector3 tanForward(
        static_cast<float>(frame.Forward.X), static_cast<float>(frame.Forward.Y), static_cast<float>(frame.Forward.Z));

    for (size_t i = 0u; i < kRowSamples; ++i)
    {
        // Finest L0 clipmap texel centers spanning [-32 m, +31 m] along tangent X with non-zero tangent Z offset.
        const float localX = (static_cast<float>(i) - 32.0f) * kFinestTexel;
        const float localZ = 17.0f * kFinestTexel;
        const float r2 = localX * localX + localZ * localZ;
        const float rr = r2 * invR * invR;
        const float upComp = std::sqrt(std::max(1.0f - rr, 0.0f));
        const GameEngine::Mathematics::Vector3 horizNorm =
            tanRight * (localX * invR) + tanForward * (localZ * invR);
        GameEngine::Mathematics::Vector3 dir = (horizNorm + tanUp * upComp).Normalize();
        float reliefH = PlanetRelief(dir.x, dir.y, dir.z, kReliefAmp, kReliefFreq, kReliefOctaves);
        float hOverR = reliefH * invR;
        float uHSq = upComp * upComp + hOverR * (2.0f + hOverR);
        if (kReliefAmp != 0.0f && uHSq > 0.0f)
        {
            dir = (horizNorm + tanUp * std::sqrt(uHSq)).Normalize();
            reliefH = PlanetRelief(dir.x, dir.y, dir.z, kReliefAmp, kReliefFreq, kReliefOctaves);
            hOverR = reliefH * invR;
            uHSq = upComp * upComp + hOverR * (2.0f + hOverR);
        }
        ASSERT_GE(uHSq, 0.0f);
        const float uH = std::sqrt(uHSq);
        const float denomRelief = uH + upComp;
        const float reliefDelta = denomRelief > 0.0f ? (reliefH * (2.0f + hOverR) / denomRelief) : 0.0f;
        const float onePlusU = 1.0f + upComp;
        const float sphereResidual = (0.5f * radiusF * rr * rr) / (onePlusU * onePlusU);
        const float bakedHeight = reliefDelta - sphereResidual;

        // Reconstruct true radial elevation above R from the baked clipmap texel height + march paraboloid.
        const double yTan = static_cast<double>(bakedHeight) - kappa * static_cast<double>(r2);
        const double radialR = std::sqrt(static_cast<double>(r2) + (kRadius + yTan) * (kRadius + yTan));
        bakedRadialElevation[i] = radialR - kRadius;
        sampleDirs[i] = dir;
    }

    std::vector<float> pageRowHeights(kRowSamples, 0.0f);
    PlanetReliefRow(sampleDirs, kReliefAmp, kReliefFreq, kReliefOctaves, /*minResolvedArc=*/0.0f, pageRowHeights);

    for (size_t i = 0u; i < kRowSamples; ++i)
    {
        const float closedFormRelief =
            PlanetRelief(sampleDirs[i].x, sampleDirs[i].y, sampleDirs[i].z, kReliefAmp, kReliefFreq, kReliefOctaves);
        EXPECT_FLOAT_EQ(pageRowHeights[i], closedFormRelief)
            << "PlanetReliefRow diverged from closed-form PlanetRelief at texel " << i;
        EXPECT_NEAR(bakedRadialElevation[i], static_cast<double>(pageRowHeights[i]), 5.0e-3)
            << "closed-form spherical clipmap bake diverged from PlanetReliefRow at finest L0 texel " << i;
    }
}
