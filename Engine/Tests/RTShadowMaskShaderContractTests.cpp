// Soft-shadow contract on rt_shadow_mask.comp. The RT directional mask jitters
// its one ray inside the sun's angular cone (uRayParams.w = tan half-angle) and
// lets TAA resolve the per-frame binary result into a fractional penumbra. Two
// invariants are load-bearing and invisible to a pixel comparison:
//
//   * At angular radius 0 the traced direction must be BYTE-IDENTICAL to the
//     hard ray. The guarantee is structural: the jitter block is gated on
//     `tanHalfAngle > 0.0`, so at 0 the direction stays exactly uLightDirWS.xyz
//     (no normalize, no basis, no float drift). A pixel test cannot prove
//     byte-identity; the shape of the source can.
//   * The ray-query is initialized with the JITTERED `rayDir`, not
//     uLightDirWS.xyz — otherwise the cone would be computed and discarded and
//     every shadow would stay hard.
//
// Reads the repo shader source via GE_RENDERER_REPO_ROOT (dev-only anchor): a
// staged copy only refreshes when its staging target rebuilds, which a
// shader-only edit does not trigger, so the repo file is the artifact and is
// never stale. Follows ShadowSamplingShaderContractTests.
//
// The C++ side of the contract: the matrix the mask uploads as uInvView
// (RTShadowMaskService::WorldFromView, reached through RTShadowMaskServiceTestAccess)
// rebuilds positions in the TLAS's frame.

#include "AssetCore/GUID.h"
#include "Assets/ModelAsset.h"
#include "Engine/Rendering/Material.h"
#include "Engine/Rendering/RTShadowMaskService.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneAccelerationStructureService.h"
#include "Engine/Rendering/ViewReadbackUtils.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Mathematics/Interpolation.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector4.h"
#include "Mathematics/WorldPosition.h"
#include "Memory/AllocationCountScope.h"
#include "Noise/InterleavedGradientNoise.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/CommandList.h"
#include "Rendering/Core/Device.h"
#include "Rendering/Core/GPUInstanceDepthClass.h"
#include "Rendering/Core/GPUInstanceWorldKey.h"
#include "Rendering/Core/GPUScene.h"
#include "Rendering/Core/Pipeline/PipelineTypes.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "Rendering/Materials/Shader/ShaderCompileService.h"
#include "RGPassQuery.h"
#include "SharedHeadlessDevice.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <span>
#include <sstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

namespace GameEngine::Engine::Renderer
{
// Test seam onto the mask's private world-from-view matrix. Friended by RTShadowMaskService.
struct RTShadowMaskServiceTestAccess
{
    using DenoiseKernel = RTShadowMaskService::DenoiseKernel;

    static Mathematics::Matrix4x4 WorldFromView(const Rendering::CameraData& camera)
    {
        return RTShadowMaskService::WorldFromView(camera);
    }

    static DenoiseKernel ResolveDenoiseKernel(float lightAngularDiameterDegrees, bool highQuality)
    {
        return RTShadowMaskService::ResolveDenoiseKernel(lightAngularDiameterDegrees, highQuality);
    }
};
} // namespace GameEngine::Engine::Renderer

namespace
{

// A turned camera at an exact eye: the rotation of a look-at at the origin, the view translation -R * eye in double.
GameEngine::Rendering::CameraData TurnedCameraAt(const GameEngine::Mathematics::WorldPosition& eye)
{
    using namespace GameEngine::Mathematics;
    GameEngine::Rendering::CameraData camera{};
    camera.view = MakeLookAtLH(Vector3{}, Vector3{0.45f, -0.18f, 0.87f}, Vector3{0.0f, 1.0f, 0.0f});
    const Vector3F64 translation =
        GameEngine::Engine::Renderer::ComputeRebasedViewTranslation(camera.view, eye, Vector3Int{});
    camera.view[3][0] = static_cast<float>(translation.X);
    camera.view[3][1] = static_cast<float>(translation.Y);
    camera.view[3][2] = static_cast<float>(translation.Z);
    camera.proj = MakePerspectiveLH_ZO_ReverseZ(1.0472f, 1.0f, 0.1f, 1000.0f);
    camera.viewProj = camera.proj * camera.view;
    GameEngine::Engine::Renderer::SetCameraEye(camera, eye);
    return camera;
}

std::string ReadTextFile(const std::filesystem::path& path)
{
    std::ifstream f(path, std::ios::in | std::ios::binary);
    if (!f.is_open())
        return {};
    std::ostringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Strip //-comments so prose describing the contract never satisfies it.
std::string StripLineComments(const std::string& source)
{
    std::string out;
    out.reserve(source.size());
    std::size_t pos = 0;
    while (pos < source.size())
    {
        const std::size_t comment = source.find("//", pos);
        const std::size_t lineEnd = source.find('\n', pos);
        if (comment == std::string::npos || (lineEnd != std::string::npos && comment > lineEnd))
        {
            if (lineEnd == std::string::npos)
            {
                out.append(source, pos, std::string::npos);
                break;
            }
            out.append(source, pos, lineEnd + 1 - pos);
            pos = lineEnd + 1;
            continue;
        }
        out.append(source, pos, comment - pos);
        if (lineEnd == std::string::npos)
            break;
        out.push_back('\n');
        pos = lineEnd + 1;
    }
    return out;
}

// The number of times `token` appears in `source`.
std::size_t CountOccurrences(const std::string& source, const std::string& token)
{
    std::size_t count = 0;
    for (std::size_t pos = source.find(token); pos != std::string::npos; pos = source.find(token, pos + token.size()))
        ++count;
    return count;
}

std::string RepoShaderSource(const char* relativePath)
{
#ifndef GE_RENDERER_REPO_ROOT
    return {};
#else
    return StripLineComments(ReadTextFile(std::filesystem::path(GE_RENDERER_REPO_ROOT) / relativePath));
#endif
}

std::string RTShadowMaskSource()
{
#ifndef GE_RENDERER_REPO_ROOT
    return {};
#else
    const std::filesystem::path path = std::filesystem::path(GE_RENDERER_REPO_ROOT) /
                                       "Engine/Modules/Rendering/Shaders/rt_shadow_mask.comp";
    return StripLineComments(ReadTextFile(path));
#endif
}

double DiscreteGaussianVarianceFactor(int radius, float spatialSigma)
{
    const double invTwoSigmaSq = 1.0 / (2.0 * static_cast<double>(spatialSigma) * static_cast<double>(spatialSigma));
    double weightSum = 0.0;
    double weightSqSum = 0.0;
    for (int offsetY = -radius; offsetY <= radius; ++offsetY)
    {
        for (int offsetX = -radius; offsetX <= radius; ++offsetX)
        {
            const double distSq = static_cast<double>(offsetX * offsetX + offsetY * offsetY);
            const double weight = std::exp(-distSq * invTwoSigmaSq);
            weightSum += weight;
            weightSqSum += weight * weight;
        }
    }
    return weightSqSum / (weightSum * weightSum);
}

} // namespace

// The mask rebuilds positions and ray origins in the TLAS's 32-bit world frame with the matrix it uploads as uInvView.
// Its eye is the stored eye rounded once, 300 km out as near the origin, and its rotation is the inverse view's.
TEST(RTShadowMaskShaderContract, TheMaskRebuildsPositionsFromTheStoredEye)
{
    using GameEngine::Mathematics::Matrix4x4;
    using GameEngine::Mathematics::Vector3;
    using GameEngine::Mathematics::WorldPosition;
    for (const WorldPosition& eye : {WorldPosition{300012.37, 47.83, 299980.13}, WorldPosition{12.37, 47.83, -19.87}})
    {
        const GameEngine::Rendering::CameraData camera = TurnedCameraAt(eye);
        const Matrix4x4 worldFromView = GameEngine::Engine::Renderer::RTShadowMaskServiceTestAccess::WorldFromView(camera);
        const Matrix4x4 inverse = GameEngine::Mathematics::Inverse(camera.view);
        const Vector3 expectedEye = eye - WorldPosition{};
        for (int column = 0; column < 4; ++column)
        {
            for (int row = 0; row < 4; ++row)
            {
                const bool translation = column == 3 && row < 3;
                const float expected = translation ? expectedEye[static_cast<size_t>(row)] : inverse[column][row];
                EXPECT_EQ(std::bit_cast<uint32_t>(worldFromView[column][row]), std::bit_cast<uint32_t>(expected))
                    << "column " << column << ", row " << row << ", eye x " << eye.X;
            }
        }
    }
}

// The soft path must be gated on a positive tangent, so tangent 0 leaves the
// ray direction exactly uLightDirWS.xyz — byte-identical to the hard ray.
TEST(RTShadowMaskShaderContract, SoftJitterGatedOnPositiveTangent)
{
    const std::string src = RTShadowMaskSource();
    ASSERT_FALSE(src.empty()) << "rt_shadow_mask.comp not found via GE_RENDERER_REPO_ROOT";

    EXPECT_NE(src.find("tanHalfAngle = uRayParams.w"), std::string::npos)
        << "the light's tan(half-angle) must be read from uRayParams.w";
    EXPECT_NE(src.find("rayDir = uLightDirWS.xyz"), std::string::npos)
        << "the direction must default to the exact hard ray before any jitter";
    EXPECT_NE(src.find("if (tanHalfAngle > 0.0)"), std::string::npos)
        << "the cone jitter must be gated so tangent 0 is byte-identical to the hard ray";
    EXPECT_EQ(src.find("tan("), std::string::npos)
        << "the tangent arrives precomputed (ResolveShadowTanHalfAngle); no per-pixel tan()";
}

// The ray-query must trace the JITTERED direction, or the cone is computed and
// thrown away and every shadow stays hard.
TEST(RTShadowMaskShaderContract, RayQueryTracesJitteredDirection)
{
    const std::string src = RTShadowMaskSource();
    ASSERT_FALSE(src.empty());

    EXPECT_NE(src.find("origin, uRayParams.x, rayDir, uRayParams.y"), std::string::npos)
        << "rayQueryInitializeEXT must trace the jittered rayDir, not uLightDirWS.xyz";
    EXPECT_EQ(src.find("origin, uRayParams.x, uLightDirWS.xyz, uRayParams.y"), std::string::npos)
        << "the trace must no longer hard-code the un-jittered light direction";
}

// The cone sample is a uniform concentric disk, and its per-pixel field advances
// with the jitter phase (uTemporal.x) so TAA integrates it into a smooth
// penumbra.
TEST(RTShadowMaskShaderContract, ConcentricDiskSampleAdvancesWithTemporalPhase)
{
    const std::string src = RTShadowMaskSource();
    ASSERT_FALSE(src.empty());

    EXPECT_NE(src.find("ConcentricDisk"), std::string::npos)
        << "the cone sample must use the uniform concentric disk map";
    EXPECT_NE(src.find("uTemporal.x"), std::string::npos)
        << "the per-pixel jitter must advance with the temporal phase for TAA to resolve it";
    EXPECT_NE(src.find("fract(h + float(i) * kR2)"), std::string::npos)
        << "rays of one pixel must step an R2 sequence from the pixel's hash (Quality = 4 rays)";
    EXPECT_NE(src.find("litSum / float(rayCount)"), std::string::npos)
        << "the mask must store the lit fraction over the traced rays";
}

namespace
{

float Ulp(float value)
{
    const float magnitude = std::abs(value);
    return magnitude == 0.0f ? 0.0f : std::nextafter(magnitude, std::numeric_limits<float>::infinity()) - magnitude;
}

// The bound is the IGN scale times two float steps of |x|*gx + |y|*gy.
// It covers each order of the dot's multiply-add and the loss of digits when the two terms have opposite signs.
float SeedTol(float pixelX, float pixelY, float step, float r2Step)
{
    constexpr float kIgnGradX = 0.06711056f;
    constexpr float kIgnGradY = 0.00583715f;
    constexpr float kIgnScale = 52.9829189f;
    const float dotAbsSum = std::abs(pixelX) * kIgnGradX + std::abs(pixelY) * kIgnGradY;
    return kIgnScale * (2.0f * Ulp(dotAbsSum)) + Ulp(kIgnScale) + Ulp(step * r2Step) + 2.0f * Ulp(1.0f);
}

float CircularDistance(float actual, float expected)
{
    const float difference = std::abs(actual - expected);
    return std::min(difference, 1.0f - difference);
}

GameEngine::Mathematics::Vector2 MirrorSoftShadowSeed(float pixelX, float pixelY, float phase, int rayCount)
{
    using GameEngine::Math::Fract;
    using GameEngine::Mathematics::Vector2;
    constexpr float kR2X = 0.7548776662f;
    constexpr float kR2Y = 0.5698402910f;
    const float baseX = GameEngine::Noise::InterleavedGradientNoise(Vector2{pixelX, pixelY});
    const float baseY = GameEngine::Noise::InterleavedGradientNoise(Vector2{pixelY + 13.0f, -pixelX + 29.0f});
    const float step = phase * static_cast<float>(rayCount);
    return Vector2{Fract(baseX + Fract(step * kR2X)), Fract(baseY + Fract(step * kR2Y))};
}

GameEngine::Mathematics::Vector2 MirrorHash22(float seedX, float seedY)
{
    using GameEngine::Math::Fract;
    float px = Fract(seedX * 0.1031f);
    float py = Fract(seedY * 0.1030f);
    float pz = Fract(seedX * 0.0973f);
    const float dotTerm = px * (py + 33.33f) + py * (pz + 33.33f) + pz * (px + 33.33f);
    px += dotTerm;
    py += dotTerm;
    pz += dotTerm;
    return GameEngine::Mathematics::Vector2{Fract((px + py) * pz), Fract((px + pz) * py)};
}

GameEngine::Mathematics::Vector2 MirrorConcentricDisk(float unitX, float unitY)
{
    constexpr float kPi = 3.14159265358979f;
    if (unitX == 0.0f && unitY == 0.0f)
        return GameEngine::Mathematics::Vector2{0.0f, 0.0f};
    float radius = 0.0f;
    float theta = 0.0f;
    if (std::abs(unitX) > std::abs(unitY))
    {
        radius = unitX;
        theta = (kPi * 0.25f) * (unitY / unitX);
    }
    else
    {
        radius = unitY;
        theta = (kPi * 0.5f) - (kPi * 0.25f) * (unitX / unitY);
    }
    return GameEngine::Mathematics::Vector2{radius * std::cos(theta), radius * std::sin(theta)};
}

double ComputeTileMeanVariance(const std::vector<float>& grid, int gridSize, int tileSize)
{
    const int tilesPerAxis = gridSize / tileSize;
    const double invTilePixels = 1.0 / static_cast<double>(tileSize * tileSize);
    std::vector<double> means;
    means.reserve(static_cast<size_t>(tilesPerAxis * tilesPerAxis));
    double meanSum = 0.0;
    for (int tileY = 0; tileY < gridSize; tileY += tileSize)
    {
        for (int tileX = 0; tileX < gridSize; tileX += tileSize)
        {
            double tileSum = 0.0;
            for (int localY = 0; localY < tileSize; ++localY)
            {
                const size_t rowBase = static_cast<size_t>((tileY + localY) * gridSize + tileX);
                for (int localX = 0; localX < tileSize; ++localX)
                    tileSum += static_cast<double>(grid[rowBase + static_cast<size_t>(localX)]);
            }
            const double tileMean = tileSum * invTilePixels;
            means.push_back(tileMean);
            meanSum += tileMean;
        }
    }
    const double grandMean = meanSum / static_cast<double>(means.size());
    double varianceSum = 0.0;
    for (const double tileMean : means)
    {
        const double delta = tileMean - grandMean;
        varianceSum += delta * delta;
    }
    return varianceSum / static_cast<double>(means.size());
}

} // namespace

// Soft-shadow ray jitter uses rotated interleaved gradient noise with an R2 temporal step instead of white-noise hash22.
// Phase 0 stays deterministic with TAA off, 2D bins stay uniform and uncorrelated, and 8x8 tile variance drops below hash22.
TEST(RTShadowMaskShaderContract, SoftShadowSeedUsesInterleavedGradientNoiseWithBlueNoiseDistribution)
{
    const std::string source = RTShadowMaskSource();
    ASSERT_FALSE(source.empty());

    EXPECT_NE(source.find("#include \"Includes/interleaved_gradient_noise.glsl\""), std::string::npos)
        << "rt_shadow_mask.comp must include the shared interleaved gradient noise header";
    EXPECT_NE(source.find("GE_InterleavedGradientNoise(pixel)"), std::string::npos)
        << "rt_shadow_mask.comp must call GE_InterleavedGradientNoise on integer pixel coordinates";
    EXPECT_NE(source.find("GE_InterleavedGradientNoise(vec2(pixel.y + 13.0, -pixel.x + 29.0))"), std::string::npos)
        << "the second IGN dimension must rotate pixel coordinates by 90 degrees to avoid 1D collapse";
    EXPECT_NE(source.find("SoftShadowSeed(vec2(pix), uTemporal.x, rayCount)"), std::string::npos)
        << "the jitter seed must pass pixel coordinates, uTemporal.x phase, and rayCount";
    EXPECT_NE(source.find("fract((phase * float(rayCount)) * kR2)"), std::string::npos)
        << "temporal phase must wrap via fract((phase * float(rayCount)) * kR2) to preserve low bits across multi-ray frames";

    EXPECT_EQ(source.find("0.1031"), std::string::npos) << "hash22 constant must be absent";
    EXPECT_EQ(source.find("0.1030"), std::string::npos) << "hash22 constant must be absent";
    EXPECT_EQ(source.find("0.0973"), std::string::npos) << "hash22 constant must be absent";
    EXPECT_EQ(source.find("33.33"), std::string::npos) << "hash22 constant must be absent";

    constexpr int kGridSize = 128;
    constexpr int kBinsPerAxis = 8;
    constexpr int kTileSize = 8;
    std::array<int, kBinsPerAxis * kBinsPerAxis> bins{};
    double sumX = 0.0;
    double sumY = 0.0;
    double sumXX = 0.0;
    double sumYY = 0.0;
    double sumXY = 0.0;
    std::vector<float> ignGridX(static_cast<size_t>(kGridSize * kGridSize));
    std::vector<float> ignGridY(static_cast<size_t>(kGridSize * kGridSize));
    std::vector<float> ignGridDiag(static_cast<size_t>(kGridSize * kGridSize));
    std::vector<float> hashGridX(static_cast<size_t>(kGridSize * kGridSize));
    std::vector<float> hashGridY(static_cast<size_t>(kGridSize * kGridSize));
    std::vector<float> hashGridDiag(static_cast<size_t>(kGridSize * kGridSize));

    for (int pixelY = 0; pixelY < kGridSize; ++pixelY)
    {
        for (int pixelX = 0; pixelX < kGridSize; ++pixelX)
        {
            const float coordX = static_cast<float>(pixelX);
            const float coordY = static_cast<float>(pixelY);
            const GameEngine::Mathematics::Vector2 seed = MirrorSoftShadowSeed(coordX, coordY, 0.0f, 1);
            ASSERT_GE(seed.x, 0.0f);
            ASSERT_LT(seed.x, 1.0f);
            ASSERT_GE(seed.y, 0.0f);
            ASSERT_LT(seed.y, 1.0f);

            const GameEngine::Mathematics::Vector2 repeatSeed = MirrorSoftShadowSeed(coordX, coordY, 0.0f, 1);
            EXPECT_FLOAT_EQ(seed.x, repeatSeed.x);
            EXPECT_FLOAT_EQ(seed.y, repeatSeed.y);

            const int binX = std::min(kBinsPerAxis - 1, static_cast<int>(seed.x * static_cast<float>(kBinsPerAxis)));
            const int binY = std::min(kBinsPerAxis - 1, static_cast<int>(seed.y * static_cast<float>(kBinsPerAxis)));
            ++bins[static_cast<size_t>(binY * kBinsPerAxis + binX)];

            const double sampleX = static_cast<double>(seed.x);
            const double sampleY = static_cast<double>(seed.y);
            sumX += sampleX;
            sumY += sampleY;
            sumXX += sampleX * sampleX;
            sumYY += sampleY * sampleY;
            sumXY += sampleX * sampleY;

            const size_t cell = static_cast<size_t>(pixelY * kGridSize + pixelX);
            const GameEngine::Mathematics::Vector2 ignDisk =
                MirrorConcentricDisk(seed.x * 2.0f - 1.0f, seed.y * 2.0f - 1.0f);
            ignGridX[cell] = ignDisk.x > 0.0f ? 1.0f : 0.0f;
            ignGridY[cell] = ignDisk.y > 0.0f ? 1.0f : 0.0f;
            ignGridDiag[cell] = (ignDisk.x + ignDisk.y) > 0.0f ? 1.0f : 0.0f;

            const GameEngine::Mathematics::Vector2 white = MirrorHash22(coordX, coordY);
            const GameEngine::Mathematics::Vector2 whiteDisk =
                MirrorConcentricDisk(white.x * 2.0f - 1.0f, white.y * 2.0f - 1.0f);
            hashGridX[cell] = whiteDisk.x > 0.0f ? 1.0f : 0.0f;
            hashGridY[cell] = whiteDisk.y > 0.0f ? 1.0f : 0.0f;
            hashGridDiag[cell] = (whiteDisk.x + whiteDisk.y) > 0.0f ? 1.0f : 0.0f;
        }
    }

    const double sampleCount = static_cast<double>(kGridSize * kGridSize);
    const double expectedPerBin = sampleCount / static_cast<double>(bins.size());
    double chiSquared = 0.0;
    for (const int count : bins)
    {
        EXPECT_GT(count, 0) << "every 2D bin in [0, 1)^2 must be populated";
        const double diff = static_cast<double>(count) - expectedPerBin;
        chiSquared += (diff * diff) / expectedPerBin;
    }
    EXPECT_LT(chiSquared, 15.0) << "rotated IGN pairs must stay uniform across [0, 1)^2";

    const double meanX = sumX / sampleCount;
    const double meanY = sumY / sampleCount;
    const double covariance = sumXY / sampleCount - meanX * meanY;
    const double varianceX = sumXX / sampleCount - meanX * meanX;
    const double varianceY = sumYY / sampleCount - meanY * meanY;
    const double correlation = covariance / std::sqrt(varianceX * varianceY);
    EXPECT_LT(std::abs(correlation), 0.05) << "IGN dimensions must be decorrelated";

    EXPECT_LT(ComputeTileMeanVariance(ignGridX, kGridSize, kTileSize),
              ComputeTileMeanVariance(hashGridX, kGridSize, kTileSize) * 0.5);
    EXPECT_LT(ComputeTileMeanVariance(ignGridY, kGridSize, kTileSize),
              ComputeTileMeanVariance(hashGridY, kGridSize, kTileSize) * 0.5);
    EXPECT_LT(ComputeTileMeanVariance(ignGridDiag, kGridSize, kTileSize),
              ComputeTileMeanVariance(hashGridDiag, kGridSize, kTileSize) * 0.5);

    // 4-ray temporal frames (0..7) produce 32 distinct disk samples per pixel without repeats.
    constexpr int kRayCount = 4;
    constexpr int kFrames = 8;
    constexpr float kR2X = 0.7548776662f;
    constexpr float kR2Y = 0.5698402910f;
    std::vector<GameEngine::Mathematics::Vector2> temporalSamples;
    temporalSamples.reserve(static_cast<size_t>(kRayCount * kFrames));
    for (int frameIndex = 0; frameIndex < kFrames; ++frameIndex)
    {
        const GameEngine::Mathematics::Vector2 frameSeed =
            MirrorSoftShadowSeed(37.0f, 53.0f, static_cast<float>(frameIndex), kRayCount);
        for (int rayIndex = 0; rayIndex < kRayCount; ++rayIndex)
        {
            const GameEngine::Mathematics::Vector2 raySample{
                GameEngine::Math::Fract(frameSeed.x + static_cast<float>(rayIndex) * kR2X),
                GameEngine::Math::Fract(frameSeed.y + static_cast<float>(rayIndex) * kR2Y)};
            for (const GameEngine::Mathematics::Vector2& previous : temporalSamples)
            {
                const float deltaX = std::abs(raySample.x - previous.x);
                const float deltaY = std::abs(raySample.y - previous.y);
                EXPECT_GT(deltaX + deltaY, 1e-4f) << "frame " << frameIndex << " ray " << rayIndex;
            }
            temporalSamples.push_back(raySample);
        }
    }
}

// Dispatches the kR2 and SoftShadowSeed snippet from rt_shadow_mask.comp with its shared IGN include on the GPU
// and confirms agreement with MirrorSoftShadowSeed across corners, 4K coordinates, phases 0 and 63, and ray counts.
TEST(RTShadowMaskShaderContract, SoftShadowSeedGpuMatchesCpuMirror)
{
    using namespace GameEngine::Rendering;
    using GameEngine::Mathematics::Vector2;
    using GameEngine::Mathematics::Vector4;

    if (!ShaderCompileService::IsCompilerAvailable())
        GTEST_SKIP() << "Shader compiler unavailable in this build";

    const std::string shaderSource = RTShadowMaskSource();
    ASSERT_FALSE(shaderSource.empty()) << "rt_shadow_mask.comp not found via GE_RENDERER_REPO_ROOT";

    const std::string ignInclude = "#include \"Includes/interleaved_gradient_noise.glsl\"";
    ASSERT_NE(shaderSource.find(ignInclude), std::string::npos)
        << "interleaved_gradient_noise.glsl include missing in rt_shadow_mask.comp";

    const std::size_t snippetBegin = shaderSource.find("const vec2 kR2 =");
    ASSERT_NE(snippetBegin, std::string::npos) << "kR2 declaration missing in rt_shadow_mask.comp";
    const std::size_t seedSignature = shaderSource.find("vec2 SoftShadowSeed(", snippetBegin);
    ASSERT_NE(seedSignature, std::string::npos) << "SoftShadowSeed missing in rt_shadow_mask.comp";
    const std::size_t seedBodyEnd = shaderSource.find('}', seedSignature);
    ASSERT_NE(seedBodyEnd, std::string::npos) << "SoftShadowSeed closing brace missing";
    const std::string extractedSnippet = shaderSource.substr(snippetBegin, seedBodyEnd + 1u - snippetBegin);

    const std::string probeSource =
        "#version 450\n" + ignInclude +
        "\nlayout(local_size_x = 1, local_size_y = 1, local_size_z = 1) in;\n"
        "layout(set = 0, binding = 0, std430) readonly buffer ProbeInputs { vec4 queryRows[]; };\n"
        "layout(set = 0, binding = 1, std430) writeonly buffer ProbeOutputs { vec4 seedRows[]; };\n" +
        extractedSnippet +
        "\nvoid main()\n"
        "{\n"
        "    uint rowIndex = gl_GlobalInvocationID.x;\n"
        "    vec4 query = queryRows[rowIndex];\n"
        "    seedRows[rowIndex] = vec4(SoftShadowSeed(query.xy, query.z, int(query.w)), 0.0, 0.0);\n"
        "}\n";

    const std::filesystem::path probeRoot =
        std::filesystem::temp_directory_path() / ("ge_rt_shadow_ign_probe_" + GameEngine::GUID::Generate().ToString());
    ShaderProgramCompileRequest compileRequest{};
    compileRequest.debugName = "RTShadowMaskIgnParityProbe";
    compileRequest.baseDirectory = probeRoot;
    compileRequest.cacheRoot = probeRoot / ".Cache" / "Shaders";
#ifdef GE_RENDERER_REPO_ROOT
    compileRequest.includeDirs = {std::filesystem::path(GE_RENDERER_REPO_ROOT) / "Engine/Modules/Rendering/Shaders"};
#endif
    ShaderStageCompileSpec computeStage{};
    computeStage.stage = "cs";
    computeStage.sourcePath = probeRoot / "rt_shadow_ign_probe.comp";
    computeStage.inlineSource = probeSource;
    compileRequest.stages = {computeStage};

    ShaderProgramCompileResult compiled{};
    std::string compileError;
    const bool compileOk =
        ShaderCompileService::CompileProgramToCache(compileRequest, ShaderSourceKind::SpirV, compiled, &compileError);
    std::error_code cleanupError;
    std::filesystem::remove_all(probeRoot, cleanupError);
    ASSERT_TRUE(compileOk && compiled.stageBytes.count("cs") != 0u) << compileError;

    DeviceDesc deviceDesc{};
    deviceDesc.preferredAPI = GraphicsAPI::Auto;
    deviceDesc.enableSwapchain = false;
    deviceDesc.enableDebugLayer = false;
    deviceDesc.enableDynamicRendering = true;
    auto device = CreateTestDevice(deviceDesc);
    if (!device)
        GTEST_SKIP() << "No headless graphics device available";

    const std::array<Vector2, 4> samplePixels{
        Vector2{0.0f, 0.0f},
        Vector2{7.0f, 5.0f},
        Vector2{127.0f, 93.0f},
        Vector2{3839.0f, 2159.0f},
    };
    const std::array<float, 2> samplePhases{0.0f, 63.0f};
    const std::array<int, 2> sampleRayCounts{1, 4};

    std::vector<Vector4> queries;
    queries.reserve(samplePixels.size() * samplePhases.size() * sampleRayCounts.size());
    for (const Vector2& pixel : samplePixels)
    {
        for (const float phase : samplePhases)
        {
            for (const int rayCount : sampleRayCounts)
                queries.push_back(Vector4{pixel.x, pixel.y, phase, static_cast<float>(rayCount)});
        }
    }

    const uint64_t bufferBytes = static_cast<uint64_t>(queries.size() * sizeof(Vector4));
    BufferDesc inputDesc{};
    inputDesc.size = bufferBytes;
    inputDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    inputDesc.memoryUsage = BufferMemoryUsage::Upload;
    inputDesc.debugName = "RTShadowIgnProbe.Inputs";
    const BufferHandle inputBuffer = device->CreateBuffer(inputDesc);

    BufferDesc outputDesc{};
    outputDesc.size = bufferBytes;
    outputDesc.usage = static_cast<uint32_t>(BufferUsage::Storage);
    outputDesc.memoryUsage = BufferMemoryUsage::Readback;
    outputDesc.debugName = "RTShadowIgnProbe.Outputs";
    const BufferHandle outputBuffer = device->CreateBuffer(outputDesc);
    ASSERT_TRUE(inputBuffer.IsValid());
    ASSERT_TRUE(outputBuffer.IsValid());

    void* inputMapped = device->MapBuffer(inputBuffer);
    ASSERT_NE(inputMapped, nullptr);
    std::memcpy(inputMapped, queries.data(), static_cast<size_t>(bufferBytes));
    device->UnmapBuffer(inputBuffer);

    DescriptorSetLayoutDesc layoutDesc{};
    for (const uint32_t slot : {0u, 1u})
    {
        DescriptorBinding binding{};
        binding.binding = slot;
        binding.type = DescriptorType::StorageBuffer;
        binding.count = 1u;
        binding.shaderStages = kShaderStageCompute;
        layoutDesc.bindings.push_back(binding);
    }

    ComputePipelineDesc pipelineDesc{};
    pipelineDesc.ComputeShader = std::make_shared<const std::vector<uint8_t>>(compiled.stageBytes.at("cs"));
    pipelineDesc.DescriptorSetLayouts.push_back(device->InternDescriptorSetLayout(layoutDesc));
    pipelineDesc.DebugName = "RTShadowIgnProbe.Pipeline";
    const PipelineHandle pipeline = device->GetOrCreateComputePipeline(device->InternComputePipeline(pipelineDesc));
    ASSERT_TRUE(pipeline.IsValid());

    DescriptorSetDesc setDesc{};
    setDesc.layout = layoutDesc;
    const DescriptorSetHandle descriptorSet = device->CreateDescriptorSet(setDesc);
    ASSERT_TRUE(descriptorSet.IsValid());
    device->UpdateStorageBufferBinding(descriptorSet, 0u, inputBuffer, 0u, bufferBytes);
    device->UpdateStorageBufferBinding(descriptorSet, 1u, outputBuffer, 0u, bufferBytes);

    auto commandList = device->CreateCommandList(IDevice::QueueType::Graphics);
    commandList->Begin();
    commandList->SetPipeline(pipeline);
    commandList->BindDescriptorSet(0u, descriptorSet, pipeline);
    commandList->Dispatch(static_cast<uint32_t>(queries.size()), 1u, 1u);
    commandList->End();
    device->ExecuteCommandLists({commandList.get()});
    device->WaitForIdle();

    std::vector<Vector4> gpuOutputs(queries.size(), Vector4{-1.0f, -1.0f, -1.0f, -1.0f});
    void* outputMapped = device->MapBuffer(outputBuffer);
    ASSERT_NE(outputMapped, nullptr);
    std::memcpy(gpuOutputs.data(), outputMapped, static_cast<size_t>(bufferBytes));
    device->UnmapBuffer(outputBuffer);

    device->DestroyDescriptorSet(descriptorSet);
    device->DestroyBuffer(outputBuffer);
    device->DestroyBuffer(inputBuffer);
    device->Shutdown();

    constexpr float kR2X = 0.7548776662f;
    constexpr float kR2Y = 0.5698402910f;
    for (size_t rowIndex = 0u; rowIndex < queries.size(); ++rowIndex)
    {
        const Vector4& query = queries[rowIndex];
        const float step = query.z * query.w;
        const Vector2 expected = MirrorSoftShadowSeed(query.x, query.y, query.z, static_cast<int>(query.w));
        const Vector4& actual = gpuOutputs[rowIndex];
        // Verify outputs stay finite and in [0, 1) so the -1 sentinel cannot wrap modulo 1.
        ASSERT_TRUE(std::isfinite(actual.x)) << "row " << rowIndex << " actual.x=" << actual.x;
        ASSERT_TRUE(std::isfinite(actual.y)) << "row " << rowIndex << " actual.y=" << actual.y;
        ASSERT_GE(actual.x, 0.0f) << "row " << rowIndex << " actual.x=" << actual.x;
        ASSERT_LT(actual.x, 1.0f) << "row " << rowIndex << " actual.x=" << actual.x;
        ASSERT_GE(actual.y, 0.0f) << "row " << rowIndex << " actual.y=" << actual.y;
        ASSERT_LT(actual.y, 1.0f) << "row " << rowIndex << " actual.y=" << actual.y;

        const float rotX = query.y + 13.0f;
        const float rotY = -query.x + 29.0f;
        const float tolX = SeedTol(query.x, query.y, step, kR2X);
        const float tolY = SeedTol(rotX, rotY, step, kR2Y);
        const float errX = CircularDistance(actual.x, expected.x);
        const float errY = CircularDistance(actual.y, expected.y);
        EXPECT_LE(errX, tolX)
            << "row " << rowIndex << " pixel=(" << query.x << "," << query.y << ") phase=" << query.z
            << " rays=" << query.w << " actual=" << actual.x << " expected=" << expected.x << " tol=" << tolX;
        EXPECT_LE(errY, tolY)
            << "row " << rowIndex << " pixel=(" << query.x << "," << query.y << ") phase=" << query.z
            << " rays=" << query.w << " actual=" << actual.y << " expected=" << expected.y << " tol=" << tolY;
    }
}

// Beyond MaxShadowDistance the mask writes lit and traces nothing; inside it the
// traced visibility fades over the band the cascades use, so switching the
// directional mode does not move where or how shadows end.
TEST(RTShadowMaskShaderContract, MaskFadesOverTheCascadeBand)
{
    const std::string src = RTShadowMaskSource();
    ASSERT_FALSE(src.empty()) << "rt_shadow_mask.comp not found via GE_RENDERER_REPO_ROOT";
    EXPECT_NE(src.find("#include \"Includes/shadow_distance_fade.glsl\""), std::string::npos);
    const auto fade = src.find("GE_JoinTerrainAfterFade(visibility, TerrainLit(uv, posVS), posVS.z, uLightDirWS.w, uTemporal.z)");
    EXPECT_NE(fade, std::string::npos) << "the traced visibility must fade before MaxShadowDistance";
    // Applied to the stored result, after every ray has been counted.
    const auto lastRay = src.rfind("litSum +=");
    ASSERT_NE(lastRay, std::string::npos);
    EXPECT_LT(lastRay, fade);
}

// The terrain is not in the TLAS, so both directional-shadow modes take its shadow from one map and
// one lit field through one function (terrain_shadow.glsl GE_TerrainShadowFootprintLit): the raster
// term (GE_SampleSceneShadow, inside and beyond the cascades' range) and the ray-traced mask (every pixel,
// and beyond the range where no ray is traced). The function reads the field over a pixel's footprint,
// counted toward what the view sees, and the map's own lookup (GE_TerrainShadowLit) where the field
// does not answer alone. A caller that marched or sampled on its own would let the modes disagree.
TEST(RTShadowMaskShaderContract, BothShadowModesReadTheTerrainsClearanceMap)
{
    const std::string mask = RTShadowMaskSource();
    const std::string raster = RepoShaderSource("Engine/Modules/Rendering/Shaders/Includes/shadow_sampling.glsl");
    const std::string shared = RepoShaderSource("Engine/Modules/Rendering/Shaders/Includes/terrain_shadow.glsl");
    ASSERT_FALSE(mask.empty());
    ASSERT_FALSE(raster.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";
    ASSERT_FALSE(shared.empty()) << "terrain_shadow.glsl not found via GE_RENDERER_REPO_ROOT";

    EXPECT_NE(mask.find("#define GE_TERRAIN_SHADOW_READS_FIELD 1\n"), std::string::npos);
    EXPECT_NE(mask.find("#include \"Includes/terrain_shadow.glsl\""), std::string::npos);
    EXPECT_NE(mask.find("textureLod(uTerrainField, (gridCoord + 0.5) / float(uTerrainSource.y), level).rg;"),
              std::string::npos)
        << "the mask reads the lit field the raster path reads";
    EXPECT_NE(mask.find("return GE_TerrainShadowFootprintLit(g, p.x, y, p.z, 0.0,"), std::string::npos)
        << "the mask reads the shared function, every receiver at its own height";
    EXPECT_NE(mask.find("float drawLevel = log2(max(eyeDistance * uTerrainView.x, 1.0e-30));"), std::string::npos)
        << "the mask takes the draw level from the terrain's level rule, as the raster path does";
    EXPECT_NE(mask.find("float headOn = uTerrainView.x > 0.0 ? eyeDistance * pixelAngle : 0.0;"), std::string::npos)
        << "the mask measures the head-on footprint, as the terrain surface does";
    EXPECT_NE(mask.find("float footprint = GE_TerrainShadowFootprint(headOn, cosView, drawLevel);"), std::string::npos)
        << "the mask's test for a receiver near the ground widens by the shared rule";
    EXPECT_NE(mask.find("nearGround * headOn, toEye, cosView, drawLevel);"), std::string::npos)
        << "the mask hands the shared function the head-on footprint, which it widens by the shared rule";
    EXPECT_EQ(mask.find("kGE_TerrainShadowMinView"), std::string::npos) << "the mask widens no footprint of its own";
    EXPECT_EQ(CountOccurrences(mask, "headOn"), 3u)
        << "the mask sets the head-on footprint once and hands it on unchanged";
    EXPECT_EQ(CountOccurrences(mask, "cosView"), 3u) << "the mask's view cosine reaches only the shared rule";
    EXPECT_NE(mask.find("GE_JoinTerrainAfterFade(visibility, TerrainLit(uv, posVS),"), std::string::npos)
        << "a traced pixel is lit only where the meshes and the terrain both let the sun through";
    EXPECT_NE(mask.find("vec4(TerrainLit(uv, posVS))"), std::string::npos)
        << "beyond the max shadow distance the terrain alone decides, as in the raster path";
    EXPECT_EQ(mask.find("GE_TerrainShadowLit("), std::string::npos) << "the mask reads the map only through the function";

    EXPECT_NE(raster.find("#define GE_TERRAIN_SHADOW_READS_FIELD 1\n"), std::string::npos);
    EXPECT_NE(raster.find("#include \"terrain_shadow.glsl\""), std::string::npos);
    EXPECT_NE(raster.find("return GE_TerrainShadowFootprintLit(g, posRel.x, posRel.y - ge_terrainShadowGrid3.z, posRel.z,"),
              std::string::npos);
    EXPECT_NE(raster.find("ge_ShadowReceiverOnTerrain * ge_ShadowReceiverFootprint, ge_ShadowReceiverToEye,"),
              std::string::npos)
        << "the terrain's own surface reads the field over its footprint";
    EXPECT_NE(raster.find("ge_ShadowReceiverViewCos, ge_ShadowReceiverDrawLevel);"), std::string::npos);
    EXPECT_EQ(raster.find("GE_TerrainShadowLit("), std::string::npos)
        << "the raster term reads the map only through the function";

    EXPECT_NE(shared.find("fieldWeight = smoothstep(1.0, 2.0, samplesPerPixel);"), std::string::npos)
        << "a pixel that covers more than one map sample reads the lit field";
    EXPECT_NE(shared.find("float samplesPerPixel = GE_TerrainShadowFootprint(headOn, viewCos, drawLevel) / g.Texel;"),
              std::string::npos)
        << "both modes' footprints widen by one rule";
    EXPECT_NE(shared.find("field = GE_TerrainShadowFieldShown(g, GE_TerrainShadowReadField(c, level), samplesPerPixel, "
                          "toEye.xz,\n"),
              std::string::npos)
        << "the lit field is shown through the arithmetic the shim tests";
    EXPECT_NE(shared.find("    float seen = GE_TerrainShadowSeenShare(read.x, local, tanView, g.TanElevation, sunSide);\n"
                          "    return seen >= read.x ? seen : mix(read.x, seen, GE_TerrainShadowUndrawnRelief(drawLevel));"),
              std::string::npos)
        << "the lit field shows what the view sees of the ground it covers; lit ground is taken away only for the relief "
           "the draw no longer shows";
    EXPECT_NE(shared.find("if (fieldWeight >= 1.0)\n        return field;"), std::string::npos)
        << "only a pixel the field answers alone skips the map's read";
    EXPECT_NE(shared.find("float lit = GE_TerrainShadowLit(g, x, y, z, onGround, tanHalfAngle, maxPenumbraRadius);"),
              std::string::npos);
    EXPECT_NE(shared.find("return fieldWeight > 0.0 ? mix(lit, field, fieldWeight) : lit;"), std::string::npos)
        << "the lit field fades in over the map's own read";
    EXPECT_NE(raster.find("float farTerrain = GE_TerrainShadow(posWS, maxPenumbraWorld);"), std::string::npos)
        << "beyond the cascades the terrain's term still reaches";
    EXPECT_NE(raster.find("GE_JoinTerrainAfterFade(shadow, GE_TerrainShadow(posWS, maxPenumbraWorld),"), std::string::npos)
        << "inside the cascades the terrain's term joins the meshes' by a minimum";
    EXPECT_NE(raster.find("if (ge_terrainShadowSource.z == 0u)\n        return 1.0;"), std::string::npos)
        << "with no map published (Terrain.CastShadows off, no sun) every receiver stays lit";
}

// Every receiver of both modes measures its height from the ground map the bake stores, the ground the terrain
// draws (a paged terrain's height texture holds 0 on a tile that never uploaded); only the bake reads the terrain.
TEST(RTShadowMaskShaderContract, BothShadowModesMeasureFromTheGroundTheBakeStored)
{
    const std::string mask = RTShadowMaskSource();
    const std::string raster = RepoShaderSource("Engine/Modules/Rendering/Shaders/Includes/shadow_sampling.glsl");
    const std::string shared = RepoShaderSource("Engine/Modules/Rendering/Shaders/Includes/terrain_shadow.glsl");
    ASSERT_FALSE(mask.empty());
    ASSERT_FALSE(raster.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";
    ASSERT_FALSE(shared.empty()) << "terrain_shadow.glsl not found via GE_RENDERER_REPO_ROOT";

    EXPECT_NE(mask.find("return textureLod(uTerrainGround, (gridCoord + 0.5) / float(uTerrainSource.y), 0.0).r;"),
              std::string::npos)
        << "the mask reads the stored ground at the clearance's own grid position";
    EXPECT_NE(mask.find("float above = abs(y - GE_TerrainShadowReadMapGround(GE_TerrainShadowGridCoord(g, p.x, p.z)));"),
              std::string::npos)
        << "the mask's test for a receiver near the ground measures from the stored ground";
    EXPECT_NE(raster.find("return textureLod(GE_BTEX(ge_terrainShadowSource.y, GE_TS_CLAMP), (gridCoord + 0.5) / side, "
                          "0.0).r;"),
              std::string::npos)
        << "the raster term reads the stored ground at the clearance's own grid position";
    EXPECT_EQ(mask.find("GE_TerrainShadowReadGround("), std::string::npos) << "the mask reads no terrain height";
    EXPECT_EQ(raster.find("GE_TerrainShadowReadGround("), std::string::npos) << "the raster term reads no terrain height";
    EXPECT_NE(shared.find("float above = max(y - GE_TerrainShadowReadMapGround(c), 0.0f);"), std::string::npos)
        << "a receiver on the terrain measures from the stored ground";
    EXPECT_NE(shared.find("return vec2(read.x + GE_TerrainShadowReadMapGround(gridCoord), read.y);"), std::string::npos)
        << "the shadow's top off the terrain adds the stored ground to the clearance";
}

// The distance fade ends the terms that have a range (the cascades, the traced rays) and leaves
// the terrain's, which has none: both modes join the terrain term after the fade through one
// function (GE_JoinTerrainAfterFade, whose result ShadowFilterComputeTest.
// DistanceFadeEndsTheCascadeTermAndLeavesTheTerrainTerm pins on the GPU), and past the distance
// both return the terrain term alone. A terrain term passed through the fade, or faded on its own,
// would let a hill's shadow vanish at MaxShadowDistance.
TEST(RTShadowMaskShaderContract, BothModesFadeTheRangedTermAndNotTheTerrainTerm)
{
    const std::string mask = RTShadowMaskSource();
    const std::string raster = RepoShaderSource("Engine/Modules/Rendering/Shaders/Includes/shadow_sampling.glsl");
    ASSERT_FALSE(mask.empty());
    ASSERT_FALSE(raster.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";

    // The ray-traced mask: the rays' visibility is the ranged term, TerrainLit the terrain term.
    const auto maskJoin =
        mask.find("GE_JoinTerrainAfterFade(visibility, TerrainLit(uv, posVS), posVS.z, uLightDirWS.w, uTemporal.z)");
    EXPECT_NE(maskJoin, std::string::npos) << "the mask joins the terrain term after the fade";
    EXPECT_NE(mask.find("vec4(TerrainLit(uv, posVS))"), std::string::npos)
        << "past the distance the mask stores the terrain term alone, unfaded";
    EXPECT_EQ(mask.find("GE_ShadowDistanceFade("), std::string::npos)
        << "the mask fades only through the join, so no term is faded on its own";

    // The raster path: the blended cascade factor is the ranged term, GE_TerrainShadow the terrain's.
    const auto sampler = raster.find("float GE_SampleSceneShadow(");
    ASSERT_NE(sampler, std::string::npos);
    const auto rasterJoin = raster.find(
        "GE_JoinTerrainAfterFade(shadow, GE_TerrainShadow(posWS, maxPenumbraWorld), linearDepth, ge_shadowParams.w, ge_shadowFilterParams.y)", sampler);
    EXPECT_NE(rasterJoin, std::string::npos) << "the raster path joins the terrain term after the fade";
    const auto far = raster.find("float farTerrain = GE_TerrainShadow(posWS, maxPenumbraWorld);", sampler);
    ASSERT_NE(far, std::string::npos);
    EXPECT_NE(raster.find("return farTerrain;", far), std::string::npos)
        << "past the distance the raster path returns the terrain term alone, unfaded";
    // The join's skip may drop the terrain read only where the result is already 0: a fully
    // shadowed cascade term before the band.
    EXPECT_NE(raster.find("if (shadow > 0.0 || distanceFade > 0.0)", sampler), std::string::npos)
        << "inside the band a fully shadowed cascade term still fades, so the terrain must be read";
    EXPECT_EQ(raster.find("mix(GE_TerrainShadow"), std::string::npos);
    EXPECT_EQ(raster.find("GE_TerrainShadow(posWS, maxPenumbraWorld) * (1.0 - "), std::string::npos);
}

// The terrain's penumbra follows each mode's mesh shadows: both read the occluder distance with the
// clearance (one tap of the RG map); the ray-traced mask softens it with the cone's tangent and, like
// the cone, no bound; the raster term with the light's tangent under the filters that read it (PCSS,
// DPCF) and the radius bound the PCSS kernel shares.
TEST(RTShadowMaskShaderContract, BothShadowModesSoftenTheTerrainsEdgeAsTheirMeshShadowsDo)
{
    const std::string mask = RTShadowMaskSource();
    const std::string raster = RepoShaderSource("Engine/Modules/Rendering/Shaders/Includes/shadow_sampling.glsl");
    ASSERT_FALSE(mask.empty());
    ASSERT_FALSE(raster.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";

    EXPECT_NE(mask.find("(gridCoord + 0.5) / float(uTerrainSource.y), 0.0).rg;"), std::string::npos)
        << "the mask reads the clearance and the occluder distance in one tap";
    EXPECT_NE(mask.find("p.z, 0.0, uRayParams.w, kGE_TerrainShadowUncappedPenumbra,"), std::string::npos)
        << "the mask softens the terrain's edge with the cone's tangent, unbounded like the cone";

    EXPECT_NE(raster.find("(gridCoord + 0.5) / side, 0.0).rg;"), std::string::npos)
        << "the raster term reads the clearance and the occluder distance in one tap";
    EXPECT_NE(raster.find("(quality == 3 || quality == 5) ? ge_shadowPcssCascades[0].w : 0.0;"), std::string::npos)
        << "the raster term takes the light's tangent under PCSS and DPCF";
    EXPECT_NE(raster.find("ge_ShadowReceiverOnTerrain, tanHalfAngle, maxPenumbraRadius,"), std::string::npos);
    EXPECT_NE(raster.find("float maxPenumbraWorld = ge_shadowPcss.z > 0.0 ? ge_shadowPcss.z : kPcssMaxPenumbraWorldAuto;"),
              std::string::npos)
        << "the terrain's radius bound is the PCSS kernel's (Max Penumbra, 0 = auto)";
}

// A terrain scene without mesh shadow casters publishes zero active cascades; the raster shadow
// sampler still evaluates the terrain's clearance map and contact shadows on that path instead of
// returning fully lit.
TEST(RTShadowMaskShaderContract, RasterTerrainShadowAppliesWithoutActiveCascades)
{
    const std::string raster = RepoShaderSource("Engine/Modules/Rendering/Shaders/Includes/shadow_sampling.glsl");
    ASSERT_FALSE(raster.empty()) << "shadow_sampling.glsl not found via GE_RENDERER_REPO_ROOT";

    const auto sampler = raster.find("float GE_SampleSceneShadow(");
    ASSERT_NE(sampler, std::string::npos);
    const auto zeroCascades = raster.find("if (numCascades <= 0)", sampler);
    ASSERT_NE(zeroCascades, std::string::npos);
    const auto farBranch = raster.find("if (linearDepth > ge_shadowParams.w)", zeroCascades);
    ASSERT_NE(farBranch, std::string::npos);
    const std::string zeroBranch = raster.substr(zeroCascades, farBranch - zeroCascades);
    EXPECT_NE(zeroBranch.find("GE_TerrainShadow(posWS, maxPenumbraWorld)"), std::string::npos)
        << "zero active cascades must still evaluate the terrain clearance map";
    EXPECT_NE(zeroBranch.find("GE_ScreenSpaceShadow("), std::string::npos)
        << "zero active cascades must still apply screen-space contact shadows";
}

// #7372: When a caster moves every frame, Schedule() emits RTShadowMask.ASBuild writing
// RTShadowMask.TLAS; CanDeclareMaskPass(frame) and DeclareMaskPass() stay open on that
// same frame instead of dropping back to cascades on every rebuild frame.
TEST(RTShadowMaskShaderContract, CanDeclareMaskPassStaysTrueOnTlasRebuildFrame)
{
    namespace R = GameEngine::Rendering;
    namespace RG = GameEngine::Rendering::RenderGraph;
    using namespace GameEngine::Engine::Renderer;

    R::DeviceDesc desc{};
#if defined(__APPLE__)
    desc.preferredAPI = R::GraphicsAPI::Metal;
#else
    desc.preferredAPI = R::GraphicsAPI::Vulkan;
#endif
    desc.enableDebugLayer = false;
    desc.enableDynamicRendering = true;
    auto device = CreateTestDevice(desc);
    if (!device)
        GTEST_SKIP() << "No headless GPU device available";
    if (!device->GetCapabilities().supportsRayQuery || !device->GetAccelerationStructureBackend())
    {
        device->Shutdown();
        GTEST_SKIP() << "Device lacks ray-query / acceleration-structure backend";
    }

    {
        RenderServices rs;
        ASSERT_TRUE(rs.Initialize(device.get()));
        SceneAccelerationStructureService* sceneAS = rs.EnsureSceneAccelerationStructureService();
        ASSERT_NE(sceneAS, nullptr);

        GameEngine::Mesh mesh{};
        mesh.Name = "RtMoverTri";
        GameEngine::Vertex v0{}, v1{}, v2{};
        v0.Position[1] = 1.0f;
        v1.Position[0] = -1.0f;
        v1.Position[1] = -1.0f;
        v2.Position[0] = 1.0f;
        v2.Position[1] = -1.0f;
        v0.Normal[2] = v1.Normal[2] = v2.Normal[2] = 1.0f;
        mesh.Vertices = {v0, v1, v2};
        mesh.Indices = {0, 1, 2};
        const auto triHandle =
            rs.GetMeshGPURegistry().RegisterSubmesh({GameEngine::GUID::Generate(), 0}, mesh, true);
        const auto* entry = rs.GetMeshGPURegistry().Find(triHandle);
        ASSERT_NE(entry, nullptr);

        R::GPUInstance caster{};
        caster.transform = GameEngine::Mathematics::Matrix4x4::Identity();
        caster.transform.Data()[14] = 5.0f;
        caster.boundingRadius = 1.0f;
        caster.meshIndex = entry->gpuMeshIndex;
        caster.flags = R::kInstanceFlagCastsShadows;
        const uint32_t instanceIndex = rs.GetGPUScene()->AddInstance(caster);

        RTShadowMaskService service(sceneAS, rs.GetGPUScene());
        RG::RGResourcePool persistent(device.get());
        RG::RGTransientPool transient(device.get());
        RG::RGUploadRing ring(device.get(), 2u, 65536u);
        RG::RGFrame frame(device.get(), &persistent, &transient, &ring);

        R::TextureDesc depthDesc{};
        depthDesc.width = 64u;
        depthDesc.height = 64u;
        depthDesc.arrayLayers = 1u;
        depthDesc.mipLevels = 1u;
        depthDesc.sampleCount = 1u;
        depthDesc.format = static_cast<uint32_t>(R::TextureFormat::D32_FLOAT);
        depthDesc.usage = static_cast<uint32_t>(R::TextureUsage::DepthStencil | R::TextureUsage::ShaderResource);
        depthDesc.debugName = "RtMover.Depth";

        uint64_t frameIndex = 1u;
        bool settled = false;
        for (int attempt = 0; attempt < 8 && !settled; ++attempt)
        {
            frame.BeginFrame(frameIndex++);
            sceneAS->BeginFrame();
            service.Schedule(frame, 1u);
            settled = service.CanDeclareMaskPass(frame);
            frame.Execute();
            device->WaitForIdle();
        }
        ASSERT_TRUE(settled) << "RTShadowMaskService never reached steady-state TLAS";

        // Now move the caster on 3 consecutive frames: mask pass must stay declarable on EVERY rebuild frame.
        RG::RGFrame otherFrame(device.get(), &persistent, &transient, &ring);
        const auto cam = TurnedCameraAt(GameEngine::Mathematics::WorldPosition{0.0, 2.0, -5.0});
        const GameEngine::Mathematics::Vector3 towardLight{0.0f, 0.8f, -0.6f};
        for (uint64_t step = 0; step < 3; ++step)
        {
            caster.transform.Data()[12] = static_cast<float>(step + 1) * 0.5f;
            rs.GetGPUScene()->UpdateInstance(instanceIndex, caster);

            frame.BeginFrame(frameIndex++);
            sceneAS->BeginFrame();
            service.Schedule(frame, 2u + step);
            EXPECT_TRUE(service.CanDeclareMaskPass(frame)) << "mover rebuild step " << step;
            EXPECT_FALSE(service.CanDeclareMaskPass(otherFrame))
                << "unscheduled frame must not inherit an in-flight TLAS build at step " << step;

            const RG::RGTexture depth = frame.CreateTexture("RtMover.Depth", depthDesc);
            frame.AddPass(
                "RtMover.DepthClear", 0,
                [depth](RG::RGPassBuilder& builder)
                {
                    RG::RGAttachmentOps ops{};
                    ops.Load = RG::RGLoadOp::Clear;
                    ops.Clear.Depth = 0.5f;
                    builder.AttachDepth(depth, ops);
                },
                [](RG::RGContext&) {});
            const RG::RGTexture mask = service.DeclareMaskPass(
                frame, 1u, depth, cam, towardLight, 100.0f, 0.1f, 0.5f, false,
                GameEngine::Components::RayTracedShadowQuality::Performance, R::ViewDesc{}, nullptr);
            EXPECT_TRUE(mask.IsValid()) << "mask dropped on mover rebuild step " << step;
            if (mask.IsValid())
                frame.MarkOutput(mask);
            frame.Execute();
            device->WaitForIdle();
        }

        rs.Shutdown();
    }
    device->Shutdown();
}

namespace
{
// A level 4 m square in the XZ plane, centered on its origin: two triangles.
GameEngine::Mesh MakeLevelSquareMesh()
{
    GameEngine::Mesh mesh{};
    mesh.Name = "RtLayerSquare";
    const std::array<GameEngine::Mathematics::Vector2, 4> corners = {
        GameEngine::Mathematics::Vector2{-2.0f, -2.0f}, GameEngine::Mathematics::Vector2{2.0f, -2.0f},
        GameEngine::Mathematics::Vector2{2.0f, 2.0f}, GameEngine::Mathematics::Vector2{-2.0f, 2.0f}};
    for (const GameEngine::Mathematics::Vector2& corner : corners)
    {
        GameEngine::Vertex vertex{};
        vertex.Position[0] = corner.x;
        vertex.Position[2] = corner.y;
        vertex.Normal[1] = 1.0f;
        mesh.Vertices.push_back(vertex);
    }
    mesh.Indices = {0, 1, 2, 0, 2, 3};
    return mesh;
}

// A camera 20 m above the origin that looks straight down, image right along +X.
GameEngine::Rendering::CameraData TopDownCamera()
{
    using namespace GameEngine::Mathematics;
    GameEngine::Rendering::CameraData camera{};
    camera.view = MakeLookAtLH(Vector3{0.0f, 20.0f, 0.0f}, Vector3{}, Vector3{0.0f, 0.0f, 1.0f});
    camera.proj = MakePerspectiveLH_ZO_ReverseZ(1.0472f, 1.0f, 0.1f, 1000.0f);
    camera.viewProj = camera.proj * camera.view;
    GameEngine::Engine::Renderer::SetCameraEye(camera, WorldPosition{0.0, 20.0, 0.0});
    return camera;
}

// The reverse-Z depth that `camera` stores for a point `distance` ahead of it.
float ReverseZDepthAt(const GameEngine::Rendering::CameraData& camera, float distance)
{
    const float z = camera.proj[2][2] * distance + camera.proj[3][2];
    const float w = camera.proj[2][3] * distance + camera.proj[3][3];
    return z / w;
}

// Mask texels under each square: 20 m away, the 60-degree view spans 23.1 m over 64 texels.
constexpr uint32_t kLayerMaskSide = 64u;
constexpr uint32_t kLayerMaskRow = 32u;
constexpr uint32_t kDrawnSquareColumn = 18u;  // world x = -5: the square on the view's layer
constexpr uint32_t kHiddenSquareColumn = 46u; // world x = +5: the square on layer 31
constexpr uint32_t kOpenGroundColumn = 32u;   // world x = 0: no square above

// The mask values under the two squares and over open ground; Read is false until a mask was read back.
struct LayerMaskTexels
{
    bool Read = false;
    uint8_t Drawn = 0;
    uint8_t Hidden = 0;
    uint8_t Open = 0;
};

// What one traced frame of the layer test needs: the device, the services, the frame and the ground depth.
struct LayerMaskRig
{
    GameEngine::Rendering::IDevice& Device;
    GameEngine::Engine::Renderer::SceneAccelerationStructureService& SceneAS;
    GameEngine::Engine::Renderer::RTShadowMaskService& Service;
    GameEngine::Rendering::RenderGraph::RGFrame& Frame;
    GameEngine::Rendering::CameraData Camera;
    float GroundDepth = 0.0f;
    uint64_t FrameIndex = 1u;
    uint64_t CasterEpoch = 1u; // the caster epoch Schedule reads; a test bumps it when it changes a caster row
};

// Traces frames over a cleared ground plane under a sun straight overhead until the mask of `view` is read
// back, and returns its texels.
LayerMaskTexels TraceLayerView(LayerMaskRig& rig, const GameEngine::Rendering::ViewDesc& view)
{
    namespace R = GameEngine::Rendering;
    namespace RG = GameEngine::Rendering::RenderGraph;
    R::TextureDesc depthDesc{};
    depthDesc.width = kLayerMaskSide;
    depthDesc.height = kLayerMaskSide;
    depthDesc.arrayLayers = 1u;
    depthDesc.mipLevels = 1u;
    depthDesc.sampleCount = 1u;
    depthDesc.format = static_cast<uint32_t>(R::TextureFormat::D32_FLOAT);
    depthDesc.usage = static_cast<uint32_t>(R::TextureUsage::DepthStencil | R::TextureUsage::ShaderResource);
    depthDesc.debugName = "RtLayers.Depth";
    const GameEngine::Mathematics::Vector3 towardLight{0.0f, 1.0f, 0.0f};
    const float groundDepth = rig.GroundDepth;

    LayerMaskTexels texels{};
    for (int attempt = 0; attempt < 8 && !texels.Read; ++attempt)
    {
        rig.Frame.BeginFrame(rig.FrameIndex++);
        rig.SceneAS.BeginFrame();
        rig.Service.Schedule(rig.Frame, rig.CasterEpoch);
        std::shared_ptr<R::RGReadbackTicket> ticket;
        if (rig.Service.CanDeclareMaskPass(rig.Frame))
        {
            const RG::RGTexture depth = rig.Frame.CreateTexture("RtLayers.Depth", depthDesc);
            rig.Frame.AddPass(
                "RtLayers.DepthClear", 0,
                [depth, groundDepth](RG::RGPassBuilder& builder)
                {
                    RG::RGAttachmentOps ops{};
                    ops.Load = RG::RGLoadOp::Clear;
                    ops.Clear.Depth = groundDepth;
                    builder.AttachDepth(depth, ops);
                },
                [](RG::RGContext&) {});
            const RG::RGTexture mask = rig.Service.DeclareMaskPass(
                rig.Frame, 1u, depth, rig.Camera, towardLight, 100.0f, 0.0f, 0.0f, false,
                GameEngine::Components::RayTracedShadowQuality::Performance, view, nullptr);
            if (mask.IsValid())
                ticket = R::RequestTextureReadbackRG(&rig.Device, rig.Frame, mask, "RtLayers.Mask");
        }
        rig.Frame.Execute();
        R::OnFrameSubmittedReadbacksRG(rig.Frame, rig.Frame.SubmissionToken());
        rig.Device.WaitForIdle();
        R::ViewReadbackResult image{};
        if (!ticket || !ticket->TryGet(image) || image.width != kLayerMaskSide)
            continue;
        texels.Read = true;
        texels.Drawn = image.pixels[kLayerMaskRow * kLayerMaskSide + kDrawnSquareColumn];
        texels.Hidden = image.pixels[kLayerMaskRow * kLayerMaskSide + kHiddenSquareColumn];
        texels.Open = image.pixels[kLayerMaskRow * kLayerMaskSide + kOpenGroundColumn];
    }
    return texels;
}

// A ray-query device, the mask service over one GPUScene, a 4 m square mesh and a top-down view over a cleared
// ground 20 m below the camera. A test adds square casters 5 m above the ground and traces views on chosen layers.
class RTShadowMaskLayerSets : public ::testing::Test
{
protected:
    void SetUp() override
    {
        namespace R = GameEngine::Rendering;
        namespace RG = GameEngine::Rendering::RenderGraph;
        R::DeviceDesc desc{};
#if defined(__APPLE__)
        desc.preferredAPI = R::GraphicsAPI::Metal;
#else
        desc.preferredAPI = R::GraphicsAPI::Vulkan;
#endif
        desc.enableDebugLayer = false;
        desc.enableDynamicRendering = true;
        m_Device = CreateTestDevice(desc);
        if (!m_Device)
            GTEST_SKIP() << "No headless GPU device available";
        if (!m_Device->GetCapabilities().supportsRayQuery || !m_Device->GetAccelerationStructureBackend())
            GTEST_SKIP() << "Device lacks ray-query / acceleration-structure backend";

        m_Services = std::make_unique<GameEngine::Engine::Renderer::RenderServices>();
        ASSERT_TRUE(m_Services->Initialize(m_Device.get()));
        GameEngine::Engine::Renderer::SceneAccelerationStructureService* sceneAS =
            m_Services->EnsureSceneAccelerationStructureService();
        ASSERT_NE(sceneAS, nullptr);
        m_SquareKey = {GameEngine::GUID::Generate(), 0};
        const auto handle = m_Services->GetMeshGPURegistry().RegisterSubmesh(m_SquareKey, MakeLevelSquareMesh(), true);
        const auto* entry = m_Services->GetMeshGPURegistry().Find(handle);
        ASSERT_NE(entry, nullptr);
        m_SquareMeshIndex = entry->gpuMeshIndex;

        m_Service = std::make_unique<GameEngine::Engine::Renderer::RTShadowMaskService>(sceneAS,
                                                                                       m_Services->GetGPUScene());
        m_Persistent = std::make_unique<RG::RGResourcePool>(m_Device.get());
        m_Transient = std::make_unique<RG::RGTransientPool>(m_Device.get());
        m_Ring = std::make_unique<RG::RGUploadRing>(m_Device.get(), 2u, 65536u);
        m_Frame = std::make_unique<RG::RGFrame>(m_Device.get(), m_Persistent.get(), m_Transient.get(), m_Ring.get());
        const R::CameraData camera = TopDownCamera();
        m_Rig = std::make_unique<LayerMaskRig>(
            LayerMaskRig{*m_Device, *sceneAS, *m_Service, *m_Frame, camera, ReverseZDepthAt(camera, 20.0f)});
    }

    void TearDown() override
    {
        if (m_Services)
            m_Services->Shutdown();
        m_Rig.reset();
        m_Frame.reset();
        m_Ring.reset();
        m_Transient.reset();
        m_Persistent.reset();
        m_Service.reset();
        m_Services.reset();
        if (m_Device)
            m_Device->Shutdown();
    }

    // The caster row of a square at world x on `layers`. Returns the row and writes the instance to `square`.
    uint32_t AddSquare(float x, uint32_t layers, GameEngine::Rendering::GPUInstance& square)
    {
        square = {};
        square.transform = GameEngine::Mathematics::Matrix4x4::Identity();
        square.transform.Data()[12] = x;
        square.transform.Data()[13] = 5.0f;
        square.boundingRadius = 3.0f;
        square.meshIndex = m_SquareMeshIndex;
        square.flags = GameEngine::Rendering::kInstanceFlagCastsShadows;
        square.renderLayerMask = layers;
        return m_Services->GetGPUScene()->AddInstance(square);
    }

    uint32_t AddSquare(float x, uint32_t layers)
    {
        GameEngine::Rendering::GPUInstance square{};
        return AddSquare(x, layers, square);
    }

    // Writes `square` to `row` and bumps the caster epoch, as extraction does when a caster changes.
    void ChangeSquare(uint32_t row, const GameEngine::Rendering::GPUInstance& square)
    {
        m_Services->GetGPUScene()->UpdateInstance(row, square);
        ++m_Rig->CasterEpoch;
    }

    // The mask of a game view on `viewLayers`.
    LayerMaskTexels Trace(GameEngine::Rendering::RenderLayerMask viewLayers)
    {
        GameEngine::Rendering::ViewDesc view{};
        view.renderLayerMask = viewLayers;
        return TraceLayerView(*m_Rig, view);
    }

    LayerMaskTexels Trace(const GameEngine::Rendering::ViewDesc& view)
    {
        return TraceLayerView(*m_Rig, view);
    }

    // One frame that runs the pool and the mask's TLAS work and traces no ray.
    void ScheduleWithoutTrace()
    {
        m_Frame->BeginFrame(m_Rig->FrameIndex++);
        m_Rig->SceneAS.BeginFrame();
        m_Service->Schedule(*m_Frame, m_Rig->CasterEpoch);
        m_Frame->Execute();
        m_Device->WaitForIdle();
    }

    std::unique_ptr<GameEngine::Rendering::IDevice> m_Device;
    std::unique_ptr<GameEngine::Engine::Renderer::RenderServices> m_Services;
    std::unique_ptr<GameEngine::Engine::Renderer::RTShadowMaskService> m_Service;
    std::unique_ptr<GameEngine::Rendering::RenderGraph::RGResourcePool> m_Persistent;
    std::unique_ptr<GameEngine::Rendering::RenderGraph::RGTransientPool> m_Transient;
    std::unique_ptr<GameEngine::Rendering::RenderGraph::RGUploadRing> m_Ring;
    std::unique_ptr<GameEngine::Rendering::RenderGraph::RGFrame> m_Frame;
    std::unique_ptr<LayerMaskRig> m_Rig;
    GameEngine::Rendering::MeshGPUKey m_SquareKey{};
    uint32_t m_SquareMeshIndex = 0;
};
} // namespace

// A view's rays hit only the casters on its render layers, as its cascade slices draw only those
// (frustum_culling.comp): a game hides a box on a layer its camera does not draw, and the box casts
// no shadow in either mode. A caster on several layers casts in a view that draws any one of them.
TEST_F(RTShadowMaskLayerSets, TheMaskTracesOnlyTheCastersOnTheViewsLayers)
{
    namespace R = GameEngine::Rendering;
    AddSquare(-5.0f, R::RenderLayerMask::Default().Bits | R::RenderLayerMask::FromLayer(7).Bits);
    AddSquare(5.0f, R::RenderLayerMask::FromLayer(31).Bits);
    const LayerMaskTexels defaultView = Trace(R::RenderLayerMask::Default());
    const LayerMaskTexels allLayersView = Trace(R::RenderLayerMask::All());

    ASSERT_TRUE(defaultView.Read) << "the mask of the layer-0 view was never read back";
    ASSERT_TRUE(allLayersView.Read) << "the mask of the all-layers view was never read back";
    EXPECT_EQ(defaultView.Open, 255) << "open ground is lit";
    EXPECT_EQ(defaultView.Drawn, 0) << "the square on layers 0 and 7 shadows the ground of a view on layer 0";
    EXPECT_EQ(defaultView.Hidden, 255) << "the square on layer 31, which the view does not draw, casts no shadow";
    EXPECT_EQ(allLayersView.Drawn, 0);
    EXPECT_EQ(allLayersView.Hidden, 0) << "a view that draws layer 31 keeps that square's shadow";
}

// A caster whose only render layer changes to a layer no caster had keeps its instance-mask bit, so the TLAS
// records stay byte-identical: the views must still read the bit's new caster set. A view on the new layer sees the
// shadow; a view on the old layer does not.
TEST_F(RTShadowMaskLayerSets, TheMaskFollowsACasterThatMovesToANewLayerSet)
{
    namespace R = GameEngine::Rendering;
    R::GPUInstance square{};
    const uint32_t row = AddSquare(-5.0f, R::RenderLayerMask::FromLayer(5).Bits, square);
    const LayerMaskTexels beforeOnSix = Trace(R::RenderLayerMask::FromLayer(6));
    square.renderLayerMask = R::RenderLayerMask::FromLayer(6).Bits;
    ChangeSquare(row, square);
    const LayerMaskTexels afterOnSix = Trace(R::RenderLayerMask::FromLayer(6));
    const LayerMaskTexels afterOnFive = Trace(R::RenderLayerMask::FromLayer(5));

    ASSERT_TRUE(beforeOnSix.Read && afterOnSix.Read && afterOnFive.Read) << "a mask was never read back";
    EXPECT_EQ(beforeOnSix.Drawn, 255) << "a view on layer 6 traced the square while it was on layer 5";
    EXPECT_EQ(afterOnSix.Drawn, 0) << "a view on layer 6 lost the square that moved to layer 6";
    EXPECT_EQ(afterOnFive.Drawn, 255) << "a view on layer 5 kept the square that left layer 5";
}

// Eight caster sets: the seven with the most casters own their bits, whatever the row order and the layer masks,
// and the set with the fewest casters, here the first row and the lowest mask, falls on the shared bit that every
// view traces. A warning says so.
TEST_F(RTShadowMaskLayerSets, TheSetsWithTheMostCastersOwnTheMaskBitsWhateverTheRowOrder)
{
    namespace R = GameEngine::Rendering;
    constexpr float kOutOfViewX = 1000.0f;
    R::GPUInstance single{};
    const uint32_t singleRow = AddSquare(5.0f, R::RenderLayerMask::Default().Bits, single);
    AddSquare(-5.0f, R::RenderLayerMask::FromLayer(1).Bits);
    AddSquare(kOutOfViewX, R::RenderLayerMask::FromLayer(1).Bits);
    for (uint32_t layer = 2; layer <= 7; ++layer)
    {
        AddSquare(kOutOfViewX, R::RenderLayerMask::FromLayer(layer).Bits);
        AddSquare(kOutOfViewX, R::RenderLayerMask::FromLayer(layer).Bits);
    }
    std::vector<std::string> lines;
    LayerMaskTexels layerOneView{};
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, ::Logger::LogLevel::Info);
        layerOneView = Trace(R::RenderLayerMask::FromLayer(1));
        ChangeSquare(singleRow, single); // a second refresh with the same sets warns no more
        layerOneView = Trace(R::RenderLayerMask::FromLayer(1));
        ::Logger::Log::Flush();
    }

    ASSERT_TRUE(layerOneView.Read) << "the mask of the layer-1 view was never read back";
    EXPECT_EQ(layerOneView.Drawn, 0) << "the square on layer 1 casts in a view on layer 1";
    EXPECT_EQ(layerOneView.Hidden, 0) << "the one caster on layer 0 is on the shared bit, which every view traces";
    const auto warnings = std::count_if(lines.begin(), lines.end(), [](const std::string& text)
                                        { return text.find("render-layer sets") != std::string::npos; });
    EXPECT_EQ(warnings, 1) << "one warning for the episode, not one for each refresh";
    const auto warning = std::find_if(lines.begin(), lines.end(), [](const std::string& text)
                                      { return text.find("render-layer sets") != std::string::npos; });
    ASSERT_NE(warning, lines.end());
    EXPECT_NE(warning->find("form 8 sets by render layers"), std::string::npos) << *warning;
    EXPECT_NE(warning->find("The 1 caster(s) of the other 1 set(s)"), std::string::npos) << *warning;
}

// A caster whose mesh structure builds in the first frames joins the TLAS after its build: the line that names
// casters without a built mesh structure stays silent, as it names only the rows that stay out after the builds.
TEST_F(RTShadowMaskLayerSets, ACasterThatWaitsForItsFirstBuildIsNotNamed)
{
    namespace R = GameEngine::Rendering;
    AddSquare(-5.0f, R::RenderLayerMask::Default().Bits);
    std::vector<std::string> lines;
    LayerMaskTexels view{};
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, ::Logger::LogLevel::Info);
        view = Trace(R::RenderLayerMask::Default());
        ::Logger::Log::Flush();
    }

    ASSERT_TRUE(view.Read) << "the mask was never read back";
    EXPECT_EQ(view.Drawn, 0) << "the square casts once its structure is built";
    for (const std::string& text : lines)
    {
        EXPECT_EQ(text.find("whose mesh structure is not built"), std::string::npos) << text;
        EXPECT_EQ(text.find("every casting instance is in the TLAS again"), std::string::npos) << text;
    }
}

// The mode switches off and on again while the pool still holds the mesh structures: the frame of the claim names
// nothing, and no build is pending after it, so only a frame without a refresh can name a caster whose mesh never
// gets a structure.
TEST_F(RTShadowMaskLayerSets, ACasterWithoutAStructureIsNamedWhenTheModeComesBackOverCachedStructures)
{
    namespace R = GameEngine::Rendering;
    AddSquare(-5.0f, R::RenderLayerMask::Default().Bits);
    R::GPUInstance withoutStructure{};
    const uint32_t row = AddSquare(5.0f, R::RenderLayerMask::Default().Bits, withoutStructure);
    withoutStructure.meshIndex = m_SquareMeshIndex + 1000u;
    ChangeSquare(row, withoutStructure);
    ASSERT_TRUE(Trace(R::RenderLayerMask::Default()).Read) << "the first episode's mask was never read back";

    m_Service->TickInactive();
    std::vector<std::string> lines;
    {
        GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, ::Logger::LogLevel::Info);
        for (int frameCount = 0; frameCount < 3; ++frameCount)
            ScheduleWithoutTrace();
        ::Logger::Log::Flush();
    }

    const auto named = std::find_if(lines.begin(), lines.end(), [](const std::string& text)
                                    { return text.find("leaves out 1 casting instance(s)") != std::string::npos; });
    EXPECT_NE(named, lines.end()) << "no line names the caster without a mesh structure in the second episode, of "
                                  << lines.size() << " captured lines";
}

// A caster's mesh changes in place to content that gets no mesh structure (a line list). The pool destroys the
// caster's structure, and the mask's TLAS drops the caster in the same frame, with no change of the caster epoch: a
// TLAS must never name a structure that the pool destroyed.
TEST_F(RTShadowMaskLayerSets, ACasterWhoseMeshChangesToContentWithoutAStructureLeavesTheTlasInTheSameFrame)
{
    namespace R = GameEngine::Rendering;
    AddSquare(-5.0f, R::RenderLayerMask::Default().Bits);
    ASSERT_TRUE(Trace(R::RenderLayerMask::Default()).Read) << "the mask was never read back";
    ASSERT_EQ(m_Service->GetLastTlasInstanceCount(), 1u) << "the square is in the TLAS before its mesh changes";

    GameEngine::Mesh outline = MakeLevelSquareMesh();
    outline.PrimitiveTopology = GameEngine::MeshPrimitiveTopology::Lines;
    outline.Indices = {0, 1, 1, 2, 2, 3, 3, 0};
    const auto handle = m_Services->GetMeshGPURegistry().RegisterSubmesh(m_SquareKey, outline, true);
    const auto* entry = m_Services->GetMeshGPURegistry().Find(handle);
    ASSERT_NE(entry, nullptr);
    ASSERT_EQ(entry->gpuMeshIndex, m_SquareMeshIndex) << "an in-place content change keeps the mesh row";
    ScheduleWithoutTrace();

    EXPECT_FALSE(m_Rig->SceneAS.IsBlasReady(m_SquareMeshIndex)) << "a line list gets no mesh structure";
    EXPECT_EQ(m_Service->GetLastTlasInstanceCount(), 0u)
        << "the TLAS still names the structure that the pool destroyed for the square's old content";
}

// The registry frees the row of the caster's mesh, and the pool destroys its structure. The mask's TLAS drops the
// square in that frame, with no change of the caster epoch, and takes it back when the mesh comes back and its new
// structure is ready.
TEST_F(RTShadowMaskLayerSets, TheMaskDropsACasterWhoseMeshRowIsFreedAndTracesItAgainWhenTheMeshComesBack)
{
    namespace R = GameEngine::Rendering;
    AddSquare(-5.0f, R::RenderLayerMask::Default().Bits);
    ASSERT_TRUE(Trace(R::RenderLayerMask::Default()).Read) << "the mask was never read back";
    ASSERT_EQ(m_Service->GetLastTlasInstanceCount(), 1u) << "the square is in the TLAS before its row is freed";

    ASSERT_TRUE(m_Services->GetMeshGPURegistry().UnregisterSubmesh(m_SquareKey));
    ScheduleWithoutTrace();
    // An assert: with a stale TLAS, the trace below would read a destroyed structure.
    ASSERT_EQ(m_Service->GetLastTlasInstanceCount(), 0u)
        << "the TLAS still names the square's structure that the pool destroyed";

    const auto handle = m_Services->GetMeshGPURegistry().RegisterSubmesh(m_SquareKey, MakeLevelSquareMesh(), true);
    ASSERT_NE(m_Services->GetMeshGPURegistry().Find(handle), nullptr);
    ASSERT_EQ(m_Services->GetMeshGPURegistry().Find(handle)->gpuMeshIndex, m_SquareMeshIndex)
        << "the GPU scene did not give the freed row back to the square";
    ScheduleWithoutTrace();
    const LayerMaskTexels afterRebuild = Trace(R::RenderLayerMask::Default());
    ASSERT_TRUE(afterRebuild.Read) << "the mask after the rebuild was never read back";
    EXPECT_EQ(afterRebuild.Drawn, 0) << "the square casts again once its structure is rebuilt";
    EXPECT_EQ(m_Service->GetLastTlasInstanceCount(), 1u);
}

// The registry frees the row of another mesh. The pool destroys only that mesh's structure: the square stays in the
// mask's TLAS in the frame of the unregister and keeps its shadow.
TEST_F(RTShadowMaskLayerSets, TheMaskKeepsACasterWhenTheRegistryFreesTheRowOfAnotherMesh)
{
    namespace R = GameEngine::Rendering;
    AddSquare(-5.0f, R::RenderLayerMask::Default().Bits);
    const R::MeshGPUKey otherKey{GameEngine::GUID::Generate(), 0};
    m_Services->GetMeshGPURegistry().RegisterSubmesh(otherKey, MakeLevelSquareMesh(), true);
    ASSERT_TRUE(Trace(R::RenderLayerMask::Default()).Read) << "the mask was never read back";
    ASSERT_EQ(m_Service->GetLastTlasInstanceCount(), 1u) << "the square is in the TLAS before the other mesh goes";

    ASSERT_TRUE(m_Services->GetMeshGPURegistry().UnregisterSubmesh(otherKey));
    ScheduleWithoutTrace();
    EXPECT_TRUE(m_Rig->SceneAS.IsBlasReady(m_SquareMeshIndex))
        << "the unregister of another mesh dropped the square's structure";
    EXPECT_EQ(m_Service->GetLastTlasInstanceCount(), 1u) << "the square left the TLAS when another mesh went away";

    const LayerMaskTexels afterUnregister = Trace(R::RenderLayerMask::Default());
    ASSERT_TRUE(afterUnregister.Read) << "the mask after the unregister was never read back";
    EXPECT_EQ(afterUnregister.Drawn, 0) << "the square lost its shadow when another mesh went away";
}

// The Scene View's cascades drop what its eye hides (cull_pass_membership.glsl), and every other view keeps it: the
// Scene View's rays miss an eye-hidden caster, and a game view's rays still hit it.
TEST_F(RTShadowMaskLayerSets, TheSceneViewTracesNoCasterThatItsEyeHides)
{
    namespace R = GameEngine::Rendering;
    AddSquare(-5.0f, R::RenderLayerMask::Default().Bits);
    R::GPUInstance hidden{};
    const uint32_t row = AddSquare(5.0f, R::RenderLayerMask::Default().Bits, hidden);
    hidden.flags |= R::kInstanceFlagEditorHidden;
    ChangeSquare(row, hidden);
    R::ViewDesc sceneView{};
    sceneView.purpose = R::ViewPurpose::EditorScene;
    const LayerMaskTexels sceneViewMask = Trace(sceneView);
    const LayerMaskTexels gameViewMask = Trace(R::RenderLayerMask::All());

    ASSERT_TRUE(sceneViewMask.Read && gameViewMask.Read) << "a mask was never read back";
    EXPECT_EQ(sceneViewMask.Drawn, 0) << "a shown square casts in the Scene View";
    EXPECT_EQ(sceneViewMask.Hidden, 255) << "the square that the eye hides casts no shadow in the Scene View";
    EXPECT_EQ(gameViewMask.Hidden, 0) << "a game view keeps the shadow of the square that the eye hides";
}

// A view of one world keeps only that world's casters in its cascade slices (draw_command_scatter.comp), and an
// untagged view keeps every world's: a caster of another world, such as a model thumbnail's, shadows no view of
// this world.
TEST_F(RTShadowMaskLayerSets, AViewTracesOnlyTheCastersOfItsWorld)
{
    namespace R = GameEngine::Rendering;
    constexpr uint64_t kViewWorld = 1u;
    constexpr uint64_t kOtherWorld = 2u;
    R::GPUInstance own{};
    const uint32_t ownRow = AddSquare(-5.0f, R::RenderLayerMask::Default().Bits, own);
    own.flags |= R::PackWorldKey16(kViewWorld) << 16;
    ChangeSquare(ownRow, own);
    R::GPUInstance other{};
    const uint32_t otherRow = AddSquare(5.0f, R::RenderLayerMask::Default().Bits, other);
    other.flags |= R::PackWorldKey16(kOtherWorld) << 16;
    ChangeSquare(otherRow, other);
    R::ViewDesc worldView{};
    worldView.worldId = kViewWorld;
    const LayerMaskTexels worldViewMask = Trace(worldView);
    const LayerMaskTexels untaggedViewMask = Trace(R::RenderLayerMask::All());

    ASSERT_TRUE(worldViewMask.Read && untaggedViewMask.Read) << "a mask was never read back";
    EXPECT_EQ(worldViewMask.Drawn, 0) << "the view's own world casts";
    EXPECT_EQ(worldViewMask.Hidden, 255) << "a caster of another world casts no shadow in this world's view";
    EXPECT_EQ(untaggedViewMask.Hidden, 0) << "an untagged view keeps every world's casters, as its cascades do";
}

// The steady-state line names every GPUScene row the TLAS leaves out, by reason, so "N of M scene
// instances" tells whether a caster is in: one row of each kind next to one traced caster.
TEST(RTShadowMaskShaderContract, SteadyStateLineCountsEveryRowTheTlasLeavesOut)
{
    namespace R = GameEngine::Rendering;
    namespace RG = GameEngine::Rendering::RenderGraph;
    using namespace GameEngine::Engine::Renderer;

    R::DeviceDesc desc{};
#if defined(__APPLE__)
    desc.preferredAPI = R::GraphicsAPI::Metal;
#else
    desc.preferredAPI = R::GraphicsAPI::Vulkan;
#endif
    desc.enableDebugLayer = false;
    desc.enableDynamicRendering = true;
    auto device = CreateTestDevice(desc);
    if (!device)
        GTEST_SKIP() << "No headless GPU device available";
    if (!device->GetCapabilities().supportsRayQuery || !device->GetAccelerationStructureBackend())
    {
        device->Shutdown();
        GTEST_SKIP() << "Device lacks ray-query / acceleration-structure backend";
    }

    std::vector<std::string> lines;
    {
        RenderServices rs;
        ASSERT_TRUE(rs.Initialize(device.get()));
        SceneAccelerationStructureService* sceneAS = rs.EnsureSceneAccelerationStructureService();
        ASSERT_NE(sceneAS, nullptr);

        GameEngine::Mesh mesh{};
        mesh.Name = "RtLeftOutTri";
        GameEngine::Vertex v0{}, v1{}, v2{};
        v0.Position[1] = 1.0f;
        v1.Position[0] = -1.0f;
        v1.Position[1] = -1.0f;
        v2.Position[0] = 1.0f;
        v2.Position[1] = -1.0f;
        v0.Normal[2] = v1.Normal[2] = v2.Normal[2] = 1.0f;
        mesh.Vertices = {v0, v1, v2};
        mesh.Indices = {0, 1, 2};
        const auto handle = rs.GetMeshGPURegistry().RegisterSubmesh({GameEngine::GUID::Generate(), 0}, mesh, true);
        const auto* entry = rs.GetMeshGPURegistry().Find(handle);
        ASSERT_NE(entry, nullptr);

        R::GPUInstance caster{};
        caster.transform = GameEngine::Mathematics::Matrix4x4::Identity();
        caster.boundingRadius = 1.0f;
        caster.meshIndex = entry->gpuMeshIndex;
        caster.flags = R::kInstanceFlagCastsShadows;
        R::GPUScene& scene = *rs.GetGPUScene();
        scene.AddInstance(caster);
        const uint32_t removed = scene.AddInstance(caster);
        R::GPUInstance notCasting = caster;
        notCasting.flags = 0u;
        scene.AddInstance(notCasting);
        R::GPUInstance skinned = caster;
        skinned.skinPaletteOffset = 1u;
        scene.AddInstance(skinned);
        R::GPUInstance withoutStructure = caster;
        withoutStructure.meshIndex = entry->gpuMeshIndex + 1000u;
        scene.AddInstance(withoutStructure);
        R::GPUInstance degenerate = caster;
        degenerate.transform.Data()[0] = 2.0e6f;
        scene.AddInstance(degenerate);
        scene.RemoveInstance(removed);

        RTShadowMaskService service(sceneAS, rs.GetGPUScene());
        RG::RGResourcePool persistent(device.get());
        RG::RGTransientPool transient(device.get());
        RG::RGUploadRing ring(device.get(), 2u, 65536u);
        RG::RGFrame frame(device.get(), &persistent, &transient, &ring);
        {
            GameEngine::TestLog::ScopedEngineLogCapture capture(&lines, ::Logger::LogLevel::Info);
            for (uint64_t frameIndex = 1; frameIndex <= 8u; ++frameIndex)
            {
                frame.BeginFrame(frameIndex);
                sceneAS->BeginFrame();
                service.Schedule(frame, 1u);
                frame.Execute();
                device->WaitForIdle();
            }
            ::Logger::Log::Flush();
        }
        EXPECT_EQ(service.GetLastTlasInstanceCount(), 1u);
        rs.Shutdown();
    }
    device->Shutdown();

    const auto line = std::find_if(lines.begin(), lines.end(), [](const std::string& text)
                                   { return text.find("RTShadowMask: steady state") != std::string::npos; });
    ASSERT_NE(line, lines.end()) << "no steady-state line in " << lines.size() << " captured lines";
    EXPECT_NE(line->find("TLAS 1 instance(s) of 6 scene instances"), std::string::npos) << *line;
    EXPECT_NE(line->find("left out: 1 empty, 1 not casting, 1 skinned, 1 without a built mesh structure, "
                         "1 degenerate transform"),
              std::string::npos)
        << *line;
    // The row whose mesh has no structure is named, so a missing caster explains itself.
    const auto named = std::find_if(lines.begin(), lines.end(), [](const std::string& text)
                                    { return text.find("leaves out 1 casting instance(s)") != std::string::npos; });
    ASSERT_NE(named, lines.end()) << "no line names the caster without a mesh structure";
    EXPECT_NE(named->find("first: instance 4 (mesh"), std::string::npos) << *named;
}

// The world pass draws the surfaces that phase B of the occlusion cull recovered, and the ray-traced shadow mask
// holds them: it is traced after the depth recover.
TEST(RTShadowMaskShaderContract, TheMaskOfTheWorldPassIsTracedAfterTheDepthRecover)
{
    namespace R = GameEngine::Rendering;
    namespace RG = GameEngine::Rendering::RenderGraph;
    using namespace GameEngine::Engine::Renderer;

    R::DeviceDesc deviceDesc{};
#if defined(__APPLE__)
    deviceDesc.preferredAPI = R::GraphicsAPI::Metal;
#else
    deviceDesc.preferredAPI = R::GraphicsAPI::Vulkan;
#endif
    deviceDesc.enableDebugLayer = false;
    deviceDesc.enableDynamicRendering = true;
    auto device = CreateTestDevice(deviceDesc);
    if (!device)
        GTEST_SKIP() << "No headless GPU device available";
    if (!device->GetCapabilities().supportsRayQuery || !device->GetAccelerationStructureBackend())
    {
        device->Shutdown();
        GTEST_SKIP() << "Device lacks ray-query / acceleration-structure backend";
    }

    {
        RenderServices renderServices;
        ASSERT_TRUE(renderServices.Initialize(device.get()));
        SceneAccelerationStructureService* sceneAS = renderServices.EnsureSceneAccelerationStructureService();
        ASSERT_NE(sceneAS, nullptr);

        const R::CameraId cameraId = renderServices.Views().AllocateCamera("RTRecoverCam");
        const R::ViewId viewId = renderServices.Views().AllocateView("RTRecoverView", cameraId);
        renderServices.Views().SetViewRenderLayerMask(viewId, R::RenderLayerMask::Default());
        R::ViewClearConfig clearConfig{};
        clearConfig.clearColor = true;
        clearConfig.clearDepth = true;
        renderServices.Views().SetViewTargets(viewId, 0, 0, 0, clearConfig);
        const R::ViewDesc* viewDesc = renderServices.Views().FindViewDesc(viewId);
        ASSERT_NE(viewDesc, nullptr);
        const uint64_t worldId = viewDesc->worldId;

        const R::CameraData camera = TurnedCameraAt(GameEngine::Mathematics::WorldPosition{0.0, 2.0, -5.0});
        renderServices.Views().SetCameraData(cameraId, camera, R::CameraRanges{0.1f, 200.0f});

        GameEngine::Mesh mesh{};
        mesh.Name = "RTRecoverTriangle";
        GameEngine::Vertex v0{}, v1{}, v2{};
        v0.Position[1] = 1.0f;
        v1.Position[0] = -1.0f;
        v1.Position[1] = -1.0f;
        v2.Position[0] = 1.0f;
        v2.Position[1] = -1.0f;
        v0.Normal[2] = v1.Normal[2] = v2.Normal[2] = 1.0f;
        mesh.Vertices = {v0, v1, v2};
        mesh.Indices = {0, 1, 2};
        const R::MeshGPUHandle meshHandle =
            renderServices.GetMeshGPURegistry().RegisterSubmesh({GameEngine::GUID::Generate(), 0}, mesh, true);
        const auto* meshEntry = renderServices.GetMeshGPURegistry().Find(meshHandle);
        ASSERT_NE(meshEntry, nullptr);

        R::GPUInstance caster{};
        caster.transform = GameEngine::Mathematics::Matrix4x4::Identity();
        caster.transform.Data()[14] = 5.0f;
        caster.boundingRadius = 1.0f;
        caster.meshIndex = meshEntry->gpuMeshIndex;
        caster.flags = R::kInstanceFlagCastsShadows;
        renderServices.GetGPUScene()->AddInstance(caster);

        Material material = Material::TestFactory::Create(GameEngine::GUID::Generate(), "RTRecoverMat", 32u);
        Material::TestFactory::SetGraphicsPipelineId(material, R::GraphicsPipelineId{1u});
        Material::TestFactory::SetGpuSceneMaterialIndex(material, 1u);

        renderServices.BeginWorldDrawFrame();
        WorldSubmissionRecord submission{};
        submission.viewId = viewId;
        submission.meshHandle = meshHandle;
        submission.material = &material;
        submission.renderLayerMask = R::RenderLayerMask::Default();
        submission.flags = kSubmissionFlagCastShadows;
        renderServices.SubmitWorldSubmissions(std::span<const WorldSubmissionRecord>(&submission, 1u));
        renderServices.BuildWorldBatchKeys();

        ExtractedLight sun{};
        sun.type = GameEngine::Components::LightType::Directional;
        sun.castsShadows = 1;
        sun.castsLight = 1;
        sun.directionWS[0] = 0.0f;
        sun.directionWS[1] = -0.8f;
        sun.directionWS[2] = 0.6f;
        sun.cascadeCount = 1;
        renderServices.SubmitLight(worldId, sun);
        renderServices.FinalizeWorldLights(worldId);

        ResolvedShadowSettings shadowSettings{};
        shadowSettings.HasOverride = true;
        shadowSettings.Mode = GameEngine::Components::DirectionalShadowMode::RayTraced;
        renderServices.SetWorldShadowSettings(worldId, shadowSettings);

        constexpr uint32_t kTargetExtent = 64u;
        R::TextureDesc colorDesc{};
        colorDesc.width = kTargetExtent;
        colorDesc.height = kTargetExtent;
        colorDesc.arrayLayers = 1u;
        colorDesc.mipLevels = 1u;
        colorDesc.sampleCount = 1u;
        colorDesc.format = static_cast<uint32_t>(R::TextureFormat::RGBA8_UNORM);
        colorDesc.usage = static_cast<uint32_t>(R::TextureUsage::RenderTarget | R::TextureUsage::ShaderResource);

        R::TextureDesc depthDesc{};
        depthDesc.width = kTargetExtent;
        depthDesc.height = kTargetExtent;
        depthDesc.arrayLayers = 1u;
        depthDesc.mipLevels = 1u;
        depthDesc.sampleCount = 1u;
        depthDesc.format = static_cast<uint32_t>(R::TextureFormat::D32_FLOAT);
        depthDesc.usage = static_cast<uint32_t>(R::TextureUsage::DepthStencil | R::TextureUsage::ShaderResource);

        RG::RGResourcePool persistent(device.get());
        RG::RGTransientPool transient(device.get());
        RG::RGUploadRing ring(device.get(), 2u, 65536u);
        RG::RGFrame frame(device.get(), &persistent, &transient, &ring);

        // Build BLAS and TLAS before declaring the world pass.
        uint64_t frameIndex = 1u;
        for (int warmup = 0; warmup < 4; ++warmup)
        {
            frame.BeginFrame(frameIndex++);
            sceneAS->BeginFrame();
            renderServices.ScheduleRTShadowMask(frame);
            frame.Execute();
            device->WaitForIdle();
        }

        frame.BeginFrame(frameIndex++);
        sceneAS->BeginFrame();
        renderServices.ScheduleRTShadowMask(frame);

        const RG::RGTexture color = frame.ImportPersistentTexture("RTRecover.Color", colorDesc);
        const RG::RGTexture depth = frame.ImportPersistentTexture("RTRecover.Depth", depthDesc);
        ASSERT_TRUE(renderServices.AddWorldDepthPrepassForView(frame, viewId, depth, 0.0f).IsValid());
        const RG::RGPass recover = renderServices.AddWorldDepthRecoverPassForView(frame, viewId, depth);
        ASSERT_TRUE(recover.IsValid());

        RenderServices::WorldPassTargetsRG targets{};
        targets.Color = color;
        targets.Depth = depth;
        const auto world = renderServices.AddWorldPassForView(
            frame, viewId, targets, R::MaterialKeyword::Shadows, RenderServices::WorldPassDrawScope::All);
        ASSERT_TRUE(world.Pass.IsValid());

        const std::string rawName = "RTShadowMask.View" + std::to_string(static_cast<uint32_t>(viewId));
        const std::string denoiseName = "RTShadowMask.Denoise.View" + std::to_string(static_cast<uint32_t>(viewId));
        RG::RGTexture mask = frame.FindTexture(denoiseName.c_str());
        if (!mask.IsValid())
            mask = frame.FindTexture(rawName.c_str());
        ASSERT_TRUE(mask.IsValid()) << "the world pass must declare the ray-traced shadow mask";

        const auto keywords = renderServices.GetWorldPassKeywords(viewId);
        ASSERT_TRUE(keywords.has_value());
        ASSERT_TRUE(R::HasKeyword(*keywords, R::MaterialKeyword::RTShadowMask));
        EXPECT_TRUE(GameEngine::Testing::RGQuery::ReadsSampled(frame.Graph(), world.Pass.Id, mask.Id));

        // The world pass draws the recovered surfaces with this mask, so the mask is traced from the depth
        // that holds them.
        for (const RG::RGAccessRecord& access : frame.Graph().Accesses())
        {
            if (access.Resource == mask.Id && RG::IsWrite(access.Access))
                EXPECT_GT(access.Pass, recover.Id) << frame.Graph().PassName(access.Pass);
        }

        frame.DiscardRecordedPasses();
        renderServices.Shutdown();
    }
    device->Shutdown();
}

// Performance mode (1 spp) keeps rounded angular-diameter radius clamped to [1, 4] and sigma = 0.5 * radius.
TEST(RTShadowMaskShaderContract, PerformanceDenoiseKernelMatchesAngularDiameter)
{
    using TestAccess = GameEngine::Engine::Renderer::RTShadowMaskServiceTestAccess;
    struct ExpectedKernel
    {
        float Degrees;
        int Radius;
        float SpatialSigma;
    };
    constexpr ExpectedKernel kCases[] = {
        {0.53f, 1, 0.5f},
        {1.0f, 1, 0.5f},
        {2.0f, 2, 1.0f},
        {3.0f, 3, 1.5f},
        {4.0f, 4, 2.0f},
        {6.0f, 4, 2.0f},
        {10.0f, 4, 2.0f},
    };
    for (const ExpectedKernel& entry : kCases)
    {
        const auto kernel = TestAccess::ResolveDenoiseKernel(entry.Degrees, false);
        EXPECT_EQ(kernel.Radius, entry.Radius) << "degrees " << entry.Degrees;
        EXPECT_FLOAT_EQ(kernel.SpatialSigma, entry.SpatialSigma) << "degrees " << entry.Degrees;
    }
}

// Quality mode (4 spp) sharpens contacts without letting continuous or discrete noise variance exceed Performance.
TEST(RTShadowMaskShaderContract, QualityDenoiseKernelMaintainsLowerVarianceThanPerformance)
{
    using TestAccess = GameEngine::Engine::Renderer::RTShadowMaskServiceTestAccess;
    constexpr int kMaxRadius = 4;
    constexpr float kPerformanceSamples = 1.0f;
    constexpr float kQualitySamples = 4.0f;
    constexpr float kExpectedSigmaScale = 0.70710678f;

    int previousRadius = 0;
    float previousSigma = 0.0f;
    for (const float degrees : {0.53f, 1.0f, 2.0f, 3.0f, 4.0f, 6.0f, 10.0f})
    {
        const auto performance = TestAccess::ResolveDenoiseKernel(degrees, false);
        const auto quality = TestAccess::ResolveDenoiseKernel(degrees, true);

        EXPECT_GE(quality.Radius, 1) << "degrees " << degrees;
        EXPECT_LE(quality.Radius, kMaxRadius) << "degrees " << degrees;
        EXPECT_GE(quality.Radius, previousRadius) << "degrees " << degrees;
        EXPECT_GE(quality.SpatialSigma, previousSigma) << "degrees " << degrees;
        EXPECT_LE(quality.SpatialSigma, performance.SpatialSigma) << "degrees " << degrees;

        if (performance.SpatialSigma > 0.5f)
        {
            EXPECT_LT(quality.SpatialSigma, performance.SpatialSigma) << "degrees " << degrees;
            EXPECT_NEAR(quality.SpatialSigma, performance.SpatialSigma * kExpectedSigmaScale, 1e-5f)
                << "degrees " << degrees;
        }
        else
        {
            EXPECT_FLOAT_EQ(quality.SpatialSigma, 0.5f) << "degrees " << degrees;
        }

        const float performanceContinuousVar =
            1.0f / (kPerformanceSamples * performance.SpatialSigma * performance.SpatialSigma);
        const float qualityContinuousVar =
            1.0f / (kQualitySamples * quality.SpatialSigma * quality.SpatialSigma);
        EXPECT_LE(qualityContinuousVar, performanceContinuousVar) << "degrees " << degrees;

        const double performanceDiscreteVar =
            DiscreteGaussianVarianceFactor(performance.Radius, performance.SpatialSigma) / kPerformanceSamples;
        const double qualityDiscreteVar =
            DiscreteGaussianVarianceFactor(quality.Radius, quality.SpatialSigma) / kQualitySamples;
        EXPECT_LE(qualityDiscreteVar, performanceDiscreteVar) << "degrees " << degrees;

        previousRadius = quality.Radius;
        previousSigma = quality.SpatialSigma;
    }

    const auto qualityTwoDeg = TestAccess::ResolveDenoiseKernel(2.0f, true);
    EXPECT_EQ(qualityTwoDeg.Radius, 2);
    const auto qualityThreeDeg = TestAccess::ResolveDenoiseKernel(3.0f, true);
    EXPECT_EQ(qualityThreeDeg.Radius, 3);
    const auto qualityFourDeg = TestAccess::ResolveDenoiseKernel(4.0f, true);
    EXPECT_EQ(qualityFourDeg.Radius, 3);
}

// Non-positive, NaN, infinite, and oversized angular diameters clamp to safe kernel bounds.
TEST(RTShadowMaskShaderContract, DenoiseKernelClampsDegenerateAngularDiameters)
{
    using TestAccess = GameEngine::Engine::Renderer::RTShadowMaskServiceTestAccess;
    const float quietNan = std::numeric_limits<float>::quiet_NaN();
    const float positiveInf = std::numeric_limits<float>::infinity();
    const float negativeInf = -std::numeric_limits<float>::infinity();
    for (const bool highQuality : {false, true})
    {
        for (const float degrees : {0.0f, -1.0f, negativeInf, quietNan})
        {
            const auto kernel = TestAccess::ResolveDenoiseKernel(degrees, highQuality);
            EXPECT_EQ(kernel.Radius, 1) << "highQuality=" << highQuality;
            EXPECT_FLOAT_EQ(kernel.SpatialSigma, 0.5f) << "highQuality=" << highQuality;
        }
        const auto capped = TestAccess::ResolveDenoiseKernel(4.0f, highQuality);
        for (const float degrees : {positiveInf, 1.0e20f})
        {
            const auto kernel = TestAccess::ResolveDenoiseKernel(degrees, highQuality);
            EXPECT_EQ(kernel.Radius, capped.Radius) << "highQuality=" << highQuality;
            EXPECT_FLOAT_EQ(kernel.SpatialSigma, capped.SpatialSigma) << "highQuality=" << highQuality;
        }
    }
}

namespace
{

GameEngine::Mesh MakeRTShadowTriangleMesh(const char* name, float scale)
{
    GameEngine::Mesh mesh{};
    mesh.Name = name;
    GameEngine::Vertex v0{}, v1{}, v2{};
    v0.Position[1] = scale;
    v1.Position[0] = -scale;
    v1.Position[1] = -scale;
    v2.Position[0] = scale;
    v2.Position[1] = -scale;
    v0.Normal[2] = v1.Normal[2] = v2.Normal[2] = 1.0f;
    mesh.Vertices = {v0, v1, v2};
    mesh.Indices = {0u, 1u, 2u};
    return mesh;
}

struct RTShadowScheduleTickResult
{
    uint64_t Allocs = 0u;
    bool DeclaredAsBuild = false;
    bool CanDeclareMask = false;
};

RTShadowScheduleTickResult MeasureScheduleTick(
    GameEngine::Rendering::RenderGraph::RGFrame& frame,
    GameEngine::Engine::Renderer::SceneAccelerationStructureService& sceneAS,
    GameEngine::Engine::Renderer::RTShadowMaskService& service,
    uint64_t& frameIndex, uint64_t casterEpoch)
{
    namespace RG = GameEngine::Rendering::RenderGraph;
    namespace RGQuery = GameEngine::Testing::RGQuery;

    frame.BeginFrame(frameIndex++);
    sceneAS.BeginFrame();

    RTShadowScheduleTickResult result{};
    {
        const GameEngine::Memory::AllocationCountScope scope(
            GameEngine::Memory::CountWindow::ThisThread);
        service.Schedule(frame, casterEpoch);
        result.Allocs = scope.Count();
    }
    result.DeclaredAsBuild =
        RGQuery::FindDeclared(frame.Graph(), RGQuery::Exact{"RTShadowMask.ASBuild"}) != RG::kInvalidId;
    result.CanDeclareMask = service.CanDeclareMaskPass(frame);
    return result;
}

} // namespace

// Verifies warmed RTShadowMaskService::Schedule rebuild ticks make zero heap allocations across
// all 5 persistent instance-ring slots and across row-count shrink/restore (grow-only ring capacity),
// while preserving CanDeclareMaskPass, spurious epoch elision, quiet settled ticks, unexecuted-pass
// retry, and pending static BLAS build parity.
TEST(RTShadowMaskShaderContract, WarmedScheduleRebuildMakesNoHeapAllocationAndPreservesConfirmation)
{
    namespace R = GameEngine::Rendering;
    namespace RG = GameEngine::Rendering::RenderGraph;
    using namespace GameEngine::Engine::Renderer;

    R::DeviceDesc desc{};
#if defined(__APPLE__)
    desc.preferredAPI = R::GraphicsAPI::Metal;
#else
    desc.preferredAPI = R::GraphicsAPI::Vulkan;
#endif
    desc.enableDebugLayer = false;
    desc.enableDynamicRendering = true;
    auto device = CreateTestDevice(desc);
    if (!device)
        GTEST_SKIP() << "No headless GPU device available";
    if (!device->GetCapabilities().supportsRayQuery || !device->GetAccelerationStructureBackend())
    {
        device->Shutdown();
        GTEST_SKIP() << "Device lacks ray-query / acceleration-structure backend";
    }

    {
        RenderServices rs;
        ASSERT_TRUE(rs.Initialize(device.get()));
        SceneAccelerationStructureService* sceneAS = rs.EnsureSceneAccelerationStructureService();
        ASSERT_NE(sceneAS, nullptr);

        const auto triHandle = rs.GetMeshGPURegistry().RegisterSubmesh(
            {GameEngine::GUID::Generate(), 0u}, MakeRTShadowTriangleMesh("RtAllocTri1", 1.0f), true);
        const auto* entry = rs.GetMeshGPURegistry().Find(triHandle);
        ASSERT_NE(entry, nullptr);

        R::GPUInstance caster{};
        caster.transform = GameEngine::Mathematics::Matrix4x4::Identity();
        caster.transform.Data()[14] = 5.0f;
        caster.boundingRadius = 1.0f;
        caster.meshIndex = entry->gpuMeshIndex;
        caster.flags = R::kInstanceFlagCastsShadows;
        const uint32_t instanceIndex = rs.GetGPUScene()->AddInstance(caster);

        R::GPUInstance toggleCaster = caster;
        toggleCaster.transform.Data()[12] = -1.0f;
        const uint32_t toggleInstanceIndex = rs.GetGPUScene()->AddInstance(toggleCaster);

        RTShadowMaskService service(sceneAS, rs.GetGPUScene());
        RG::RGResourcePool persistent(device.get());
        RG::RGTransientPool transient(device.get());
        RG::RGUploadRing ring(device.get(), 2u, 65536u);
        RG::RGFrame frame(device.get(), &persistent, &transient, &ring);

        uint64_t frameIndex = 1u;
        uint64_t casterEpoch = 1u;
        bool settled = false;
        for (int attempt = 0; attempt < 8 && !settled; ++attempt)
        {
            const auto tick = MeasureScheduleTick(frame, *sceneAS, service, frameIndex, casterEpoch);
            settled = sceneAS->IsBlasReady(entry->gpuMeshIndex) && tick.CanDeclareMask;
            frame.Execute();
            device->WaitForIdle();
        }
        ASSERT_TRUE(settled) << "RTShadowMaskService never reached steady-state TLAS";

        // Warm up all 5 persistent instance-ring slots, ConfirmTokenPool, scratch storage, and RGFrame arena.
        constexpr uint32_t kWarmupTicks = R::IDevice::kMaxSupportedFramesInFlight + 4u;
        for (uint32_t tickIdx = 0u; tickIdx < kWarmupTicks; ++tickIdx)
        {
            caster.transform.Data()[12] = 0.1f * static_cast<float>(tickIdx + 1u);
            rs.GetGPUScene()->UpdateInstance(instanceIndex, caster);
            const auto tick = MeasureScheduleTick(frame, *sceneAS, service, frameIndex, ++casterEpoch);
            ASSERT_TRUE(tick.CanDeclareMask);
            ASSERT_TRUE(tick.DeclaredAsBuild);
            frame.Execute();
            device->WaitForIdle();
        }

        // Measure 6 warmed moving-caster rebuild ticks wrapping all 5 persistent ring slots.
        constexpr uint32_t kMeasuredTicks = R::IDevice::kMaxSupportedFramesInFlight + 2u;
        static_assert(kMeasuredTicks == 6u, "Measure at least 6 ticks to wrap all 5 persistent ring slots");
        uint64_t totalMeasuredAllocs = 0u;
        uint64_t maxTickAllocs = 0u;
        for (uint32_t step = 0u; step < kMeasuredTicks; ++step)
        {
            caster.transform.Data()[12] = 2.0f + 0.1f * static_cast<float>(step + 1u);
            rs.GetGPUScene()->UpdateInstance(instanceIndex, caster);
            const auto tick = MeasureScheduleTick(frame, *sceneAS, service, frameIndex, ++casterEpoch);
            totalMeasuredAllocs += tick.Allocs;
            maxTickAllocs = std::max(maxTickAllocs, tick.Allocs);
            EXPECT_TRUE(tick.CanDeclareMask) << "mover rebuild step " << step;
            EXPECT_TRUE(tick.DeclaredAsBuild) << "mover rebuild step " << step;
            EXPECT_EQ(tick.Allocs, 0u) << "warmed Schedule rebuild step " << step << " allocated on the heap";
            frame.Execute();
            device->WaitForIdle();
        }
        ::testing::Test::RecordProperty("WarmTickMaxAllocs", std::to_string(maxTickAllocs));
        ::testing::Test::RecordProperty("WarmTickTotalAllocs", std::to_string(totalMeasuredAllocs));
        ASSERT_EQ(service.GetLastTlasInstanceCount(), 2u);

        // Grow-only upload ring capacity: shrinking 2 -> 1 rows and restoring 1 -> 2 rows must
        // keep warmed persistent slots at their high-water size with zero heap allocations.
        toggleCaster.flags = 0u;
        rs.GetGPUScene()->UpdateInstance(toggleInstanceIndex, toggleCaster);
        const auto shrinkTick = MeasureScheduleTick(frame, *sceneAS, service, frameIndex, ++casterEpoch);
        EXPECT_EQ(shrinkTick.Allocs, 0u) << "shrinking TLAS rows from 2 to 1 allocated on the heap";
        EXPECT_TRUE(shrinkTick.DeclaredAsBuild);
        EXPECT_TRUE(shrinkTick.CanDeclareMask);
        EXPECT_EQ(service.GetLastTlasInstanceCount(), 1u);
        frame.Execute();
        device->WaitForIdle();

        toggleCaster.flags = R::kInstanceFlagCastsShadows;
        rs.GetGPUScene()->UpdateInstance(toggleInstanceIndex, toggleCaster);
        const auto restoreTick = MeasureScheduleTick(frame, *sceneAS, service, frameIndex, ++casterEpoch);
        EXPECT_EQ(restoreTick.Allocs, 0u) << "restoring TLAS rows from 1 to 2 allocated on the heap";
        EXPECT_TRUE(restoreTick.DeclaredAsBuild);
        EXPECT_TRUE(restoreTick.CanDeclareMask);
        EXPECT_EQ(service.GetLastTlasInstanceCount(), 2u);
        frame.Execute();
        device->WaitForIdle();

        // Spurious epoch bump and quiet settled tick: no pass declared, zero allocs.
        const auto spurious = MeasureScheduleTick(frame, *sceneAS, service, frameIndex, ++casterEpoch);
        EXPECT_EQ(spurious.Allocs, 0u);
        EXPECT_FALSE(spurious.DeclaredAsBuild) << "spurious epoch bump with identical TLAS rows must skip ASBuild";
        EXPECT_TRUE(spurious.CanDeclareMask);
        frame.DiscardRecordedPasses();

        const auto quiet = MeasureScheduleTick(frame, *sceneAS, service, frameIndex, casterEpoch);
        EXPECT_EQ(quiet.Allocs, 0u);
        EXPECT_FALSE(quiet.DeclaredAsBuild) << "quiet settled tick must skip ASBuild";
        EXPECT_TRUE(quiet.CanDeclareMask);
        frame.DiscardRecordedPasses();

        // Unexecuted-pass retry: skip Execute(), verify next tick retries with zero allocs and confirms on Execute().
        caster.transform.Data()[12] = 5.0f;
        rs.GetGPUScene()->UpdateInstance(instanceIndex, caster);
        const auto unexecuted = MeasureScheduleTick(frame, *sceneAS, service, frameIndex, ++casterEpoch);
        EXPECT_EQ(unexecuted.Allocs, 0u);
        EXPECT_TRUE(unexecuted.DeclaredAsBuild);
        EXPECT_TRUE(unexecuted.CanDeclareMask);

        const auto retry = MeasureScheduleTick(frame, *sceneAS, service, frameIndex, casterEpoch);
        EXPECT_EQ(retry.Allocs, 0u);
        EXPECT_TRUE(retry.DeclaredAsBuild) << "unexecuted prior TLAS build must not confirm validity";
        EXPECT_TRUE(retry.CanDeclareMask);
        frame.Execute();
        device->WaitForIdle();

        const auto settledAfterRetry = MeasureScheduleTick(frame, *sceneAS, service, frameIndex, casterEpoch);
        EXPECT_EQ(settledAfterRetry.Allocs, 0u);
        EXPECT_FALSE(settledAfterRetry.DeclaredAsBuild) << "confirmed retry must settle on the next quiet tick";
        EXPECT_TRUE(settledAfterRetry.CanDeclareMask);
        frame.DiscardRecordedPasses();

        // Pending static BLAS build parity: third caster mesh builds via ASBuild and expands the TLAS to 3 instances.
        const auto extraHandle = rs.GetMeshGPURegistry().RegisterSubmesh(
            {GameEngine::GUID::Generate(), 0u}, MakeRTShadowTriangleMesh("RtAllocTri2", 0.75f), true);
        const auto* extraEntry = rs.GetMeshGPURegistry().Find(extraHandle);
        ASSERT_NE(extraEntry, nullptr);
        R::GPUInstance extraCaster = caster;
        extraCaster.transform.Data()[12] = -2.0f;
        extraCaster.meshIndex = extraEntry->gpuMeshIndex;
        rs.GetGPUScene()->AddInstance(extraCaster);

        const auto blasTick = MeasureScheduleTick(frame, *sceneAS, service, frameIndex, ++casterEpoch);
        EXPECT_TRUE(blasTick.DeclaredAsBuild);
        frame.Execute();
        device->WaitForIdle();

        const auto expandedTick = MeasureScheduleTick(frame, *sceneAS, service, frameIndex, casterEpoch);
        ASSERT_TRUE(sceneAS->IsBlasReady(extraEntry->gpuMeshIndex));
        EXPECT_EQ(service.GetLastTlasInstanceCount(), 3u);
        EXPECT_TRUE(expandedTick.DeclaredAsBuild);
        EXPECT_TRUE(expandedTick.CanDeclareMask);
        frame.Execute();
        device->WaitForIdle();

        rs.Shutdown();
    }
    device->Shutdown();
}
