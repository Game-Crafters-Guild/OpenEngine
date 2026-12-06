// The frame grid of a far representation: octahedral_frames.glsl, lifted out of the shader at build time
// (ExtractShaderBlock.cmake) and compiled as C++ through GlslShim.h, and the bake's CPU grid
// (FarFrameGrid.h) pinned to it.

#include <gtest/gtest.h>

#include "GlslShim.h"

#include "Assets/FarRepresentationCache.h"
#include "FarFrameGrid.h"
#include "Mathematics/Geometry.h"
#include "Types/FlatMap.h"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <random>
#include <utility>

namespace GameEngine::GlslShim::OctahedralFrames
{
// octahedral_normal.glsl reads swizzles, which the shim does not have, so the lifted grid calls the CPU
// twin; FarRepresentationGpu.TheShadersOctahedralMapIsTheCpuOne pins the shader's functions to it.
inline vec2 GE_OctEncode(vec3 n)
{
    const Mathematics::Vector2 encoded = Mathematics::OctahedralEncode(Mathematics::Vector3(n.x, n.y, n.z));
    return vec2(encoded.x, encoded.y);
}
inline vec3 GE_OctDecode(vec2 f)
{
    const Mathematics::Vector3 decoded = Mathematics::OctahedralDecode(Mathematics::Vector2(f.x, f.y));
    return vec3(decoded.x, decoded.y, decoded.z);
}
#include "OctahedralFramesExtracted.h"
} // namespace GameEngine::GlslShim::OctahedralFrames

// GE_FarPackFrames is exact while every frame index of a far form is below its base: at most 2^24 - 1, which a
// float holds exactly. A larger frame count limit needs a new pack.
static_assert(GameEngine::kFarFormFrameCount * GameEngine::kFarFormFrameCount <=
                  GameEngine::GlslShim::OctahedralFrames::kFarFramePackBase,
              "the frame pack of octahedral_frames.glsl cannot hold every frame index of a far form");

namespace
{
namespace Frames = GameEngine::GlslShim::OctahedralFrames;
using GameEngine::GlslShim::ivec2;
using GameEngine::GlslShim::vec3;

constexpr int kFrameCount = static_cast<int>(GameEngine::kFarFormFrameCount);

vec3 RandomUnitVector(std::mt19937& random)
{
    std::normal_distribution<float> normal(0.0f, 1.0f);
    for (;;)
    {
        const vec3 v(normal(random), normal(random), normal(random));
        if (GameEngine::GlslShim::length(v) > 1.0e-3f)
            return GameEngine::GlslShim::normalize(v);
    }
}

float AngleBetween(const vec3& a, const vec3& b)
{
    return std::acos(std::clamp(GameEngine::GlslShim::dot(a, b), -1.0f, 1.0f));
}

// The weight each frame of a blend carries, summed when a frame appears twice.
GameEngine::FlatMap<std::pair<int, int>, float> FrameWeights(const Frames::GE_FarFrameBlend& blend)
{
    GameEngine::FlatMap<std::pair<int, int>, float> weights;
    weights.GetOrInsert({blend.frame0.x, blend.frame0.y}) += blend.weights.x;
    weights.GetOrInsert({blend.frame1.x, blend.frame1.y}) += blend.weights.y;
    weights.GetOrInsert({blend.frame2.x, blend.frame2.y}) += blend.weights.z;
    return weights;
}

float LargestWeightChange(const Frames::GE_FarFrameBlend& a, const Frames::GE_FarFrameBlend& b)
{
    GameEngine::FlatMap<std::pair<int, int>, float> difference = FrameWeights(a);
    for (const auto& [frame, weight] : FrameWeights(b))
        difference.GetOrInsert(frame) -= weight;
    float largest = 0.0f;
    for (const auto& [frame, weight] : difference)
        largest = std::max(largest, std::fabs(weight));
    return largest;
}

// The direction the three frames show, weighted: where the blend places the eye.
vec3 BlendedDirection(const Frames::GE_FarFrameBlend& blend, int frameCount)
{
    const vec3 sum = Frames::GE_FarFrameDirection(blend.frame0, frameCount) * blend.weights.x +
                     Frames::GE_FarFrameDirection(blend.frame1, frameCount) * blend.weights.y +
                     Frames::GE_FarFrameDirection(blend.frame2, frameCount) * blend.weights.z;
    return GameEngine::GlslShim::normalize(sum);
}

// The mean angle between neighbor frames of the full-sphere grid: sqrt(4 pi / N^2).
float FrameSpacing(int frameCount)
{
    return std::sqrt(4.0f * std::numbers::pi_v<float>) / static_cast<float>(frameCount);
}

// Packs `blend` as the impostor's vertex stage does and expects each of its three frames to read back.
void ExpectBlendReadsBack(const Frames::GE_FarFrameBlend& blend, int column, int row)
{
    const float packed = Frames::GE_FarPackFrames(blend, kFrameCount);
    const ivec2 frames[3] = {blend.frame0, blend.frame1, blend.frame2};
    for (int slot = 0; slot < 3; ++slot)
    {
        const ivec2 readBack = Frames::GE_FarUnpackFrame(packed, slot, kFrameCount);
        EXPECT_TRUE(readBack.x == frames[slot].x && readBack.y == frames[slot].y)
            << "slot " << slot << " of the blend at " << column << "," << row << " reads frame " << readBack.x << ","
            << readBack.y << " for " << frames[slot].x << "," << frames[slot].y;
    }
}

TEST(OctahedralFrames, EncodeThenDecodeReturnsTheDirection)
{
    std::mt19937 random(7u);
    float largestError = 0.0f;
    for (int i = 0; i < 10000; ++i)
    {
        const vec3 direction = RandomUnitVector(random);
        const vec3 decoded = Frames::GE_OctDecode(Frames::GE_OctEncode(direction));
        largestError = std::max(largestError, GameEngine::GlslShim::length(decoded - direction));
    }
    EXPECT_LT(largestError, 1.0e-5f);
}

TEST(OctahedralFrames, TheCpuGridPlacesEveryViewWhereTheShaderLooksForIt)
{
    for (int row = 0; row < kFrameCount; ++row)
        for (int column = 0; column < kFrameCount; ++column)
        {
            const vec3 shader = Frames::GE_FarFrameDirection(ivec2(column, row), kFrameCount);
            const GameEngine::Mathematics::Vector3 cpu = GameEngine::Engine::Renderer::FarFrameDirection(
                static_cast<uint32_t>(column), static_cast<uint32_t>(row), kFrameCount);
            EXPECT_NEAR(cpu.x, shader.x, 1.0e-6f) << column << "," << row;
            EXPECT_NEAR(cpu.y, shader.y, 1.0e-6f) << column << "," << row;
            EXPECT_NEAR(cpu.z, shader.z, 1.0e-6f) << column << "," << row;

            const Frames::GE_FarFrameAxes shaderAxes = Frames::GE_FarFrameAxesFor(shader);
            const GameEngine::Engine::Renderer::FarFrameAxes cpuAxes =
                GameEngine::Engine::Renderer::FarFrameAxesFor(cpu);
            EXPECT_NEAR(cpuAxes.Right.x, shaderAxes.right.x, 1.0e-6f);
            EXPECT_NEAR(cpuAxes.Right.y, shaderAxes.right.y, 1.0e-6f);
            EXPECT_NEAR(cpuAxes.Right.z, shaderAxes.right.z, 1.0e-6f);
            EXPECT_NEAR(cpuAxes.Up.x, shaderAxes.up.x, 1.0e-6f);
            EXPECT_NEAR(cpuAxes.Up.y, shaderAxes.up.y, 1.0e-6f);
            EXPECT_NEAR(cpuAxes.Up.z, shaderAxes.up.z, 1.0e-6f);
        }
}

TEST(OctahedralFrames, EveryFrameHasAnOrthonormalLeftHandedBasisThatLooksAtTheModel)
{
    for (int row = 0; row < kFrameCount; ++row)
        for (int column = 0; column < kFrameCount; ++column)
        {
            const vec3 direction = Frames::GE_FarFrameDirection(ivec2(column, row), kFrameCount);
            const Frames::GE_FarFrameAxes axes = Frames::GE_FarFrameAxesFor(direction);
            EXPECT_NEAR(GameEngine::GlslShim::length(axes.right), 1.0f, 1.0e-5f);
            EXPECT_NEAR(GameEngine::GlslShim::length(axes.up), 1.0f, 1.0e-5f);
            EXPECT_NEAR(GameEngine::GlslShim::dot(axes.right, axes.up), 0.0f, 1.0e-5f);
            EXPECT_NEAR(GameEngine::GlslShim::dot(axes.right, axes.forward), 0.0f, 1.0e-5f);
            EXPECT_NEAR(GameEngine::GlslShim::dot(axes.forward, direction), -1.0f, 1.0e-5f);
            // Left-handed: right x up = forward.
            const vec3 handed = GameEngine::GlslShim::cross(axes.right, axes.up);
            EXPECT_NEAR(GameEngine::GlslShim::dot(handed, axes.forward), 1.0f, 1.0e-5f);
        }
}

TEST(OctahedralFrames, WeightsAreNonNegativeAndSumToOne)
{
    std::mt19937 random(11u);
    for (int i = 0; i < 20000; ++i)
    {
        const Frames::GE_FarFrameBlend blend = Frames::GE_FarFrameBlendFor(RandomUnitVector(random), kFrameCount);
        EXPECT_GE(blend.weights.x, -1.0e-6f);
        EXPECT_GE(blend.weights.y, -1.0e-6f);
        EXPECT_GE(blend.weights.z, -1.0e-6f);
        EXPECT_NEAR(blend.weights.x + blend.weights.y + blend.weights.z, 1.0f, 1.0e-5f);
        for (const ivec2 frame : {blend.frame0, blend.frame1, blend.frame2})
        {
            EXPECT_GE(frame.x, 0);
            EXPECT_LT(frame.x, kFrameCount);
            EXPECT_GE(frame.y, 0);
            EXPECT_LT(frame.y, kFrameCount);
        }
    }
}

TEST(OctahedralFrames, AFrameCenterShowsThatFrameAlone)
{
    for (int row = 0; row < kFrameCount; ++row)
        for (int column = 0; column < kFrameCount; ++column)
        {
            const vec3 direction = Frames::GE_FarFrameDirection(ivec2(column, row), kFrameCount);
            const Frames::GE_FarFrameBlend blend = Frames::GE_FarFrameBlendFor(direction, kFrameCount);
            const GameEngine::FlatMap<std::pair<int, int>, float> weights = FrameWeights(blend);
            const float* weight = weights.Find({column, row});
            ASSERT_NE(weight, nullptr) << column << "," << row;
            EXPECT_NEAR(*weight, 1.0f, 1.0e-4f) << column << "," << row;
        }
}

// The impostor's vertex stage packs a blend's three frames into one float of a flat varying, and its fragment
// stage reads each back. Every blend of the grid, at every cell and frame center, reads back exactly.
TEST(OctahedralFrames, EveryBlendPacksIntoOneFloatAndReadsBackItsThreeFrames)
{
    const float count = static_cast<float>(kFrameCount);
    for (int row = 0; row < kFrameCount; ++row)
        for (int column = 0; column < kFrameCount; ++column)
        {
            const vec3 frameCenter = Frames::GE_FarFrameDirection(ivec2(column, row), kFrameCount);
            ExpectBlendReadsBack(Frames::GE_FarFrameBlendFor(frameCenter, kFrameCount), column, row);
            // The middle of the grid cell whose first frame is (column, row): a blend of three frames.
            const GameEngine::GlslShim::vec2 cellMiddle((static_cast<float>(column) + 1.0f) / count,
                                                        (static_cast<float>(row) + 1.0f) / count);
            const vec3 cellDirection = Frames::GE_OctDecode(cellMiddle);
            ExpectBlendReadsBack(Frames::GE_FarFrameBlendFor(cellDirection, kFrameCount), column, row);
        }
}

TEST(OctahedralFrames, WeightsChangeContinuouslyAcrossTheGrid)
{
    // Inside the grid every weight is a continuous function of the direction, across cell edges and
    // cell diagonals alike: a step of 1e-4 rad moves no frame's weight by more than the step's share.
    std::mt19937 random(13u);
    const float step = 1.0e-4f;
    int compared = 0;
    for (int i = 0; i < 20000; ++i)
    {
        const vec3 direction = RandomUnitVector(random);
        const vec3 nudge = RandomUnitVector(random);
        const vec3 nearby = GameEngine::GlslShim::normalize(direction + nudge * step);
        const auto encodedA = Frames::GE_OctEncode(direction);
        const auto encodedB = Frames::GE_OctEncode(nearby);
        // The fold and the clamped half cell along the square's edge are the next test's.
        const float edgeBand = 1.0f / static_cast<float>(kFrameCount);
        const auto insideGrid = [edgeBand](float u) { return u > edgeBand && u < 1.0f - edgeBand; };
        if (!insideGrid(encodedA.x) || !insideGrid(encodedA.y) || !insideGrid(encodedB.x) ||
            !insideGrid(encodedB.y) || GameEngine::GlslShim::length(encodedA - encodedB) > 0.01f)
            continue;
        ++compared;
        EXPECT_LT(LargestWeightChange(Frames::GE_FarFrameBlendFor(direction, kFrameCount),
                                      Frames::GE_FarFrameBlendFor(nearby, kFrameCount)),
                  0.01f);
    }
    EXPECT_GT(compared, 10000);
}

TEST(OctahedralFrames, TheBlendStaysNearTheDirectionAcrossTheFoldAndTheEdges)
{
    // Across the octahedral fold and in the clamped edge band the frames change sides, so weights jump;
    // the eye the blend shows stays within one frame spacing of the true one on both sides.
    const float spacing = FrameSpacing(kFrameCount);
    std::mt19937 random(17u);
    for (int i = 0; i < 20000; ++i)
    {
        const vec3 direction = RandomUnitVector(random);
        const Frames::GE_FarFrameBlend blend = Frames::GE_FarFrameBlendFor(direction, kFrameCount);
        EXPECT_LT(AngleBetween(BlendedDirection(blend, kFrameCount), direction), spacing);
    }
    // The fold: in the z < 0 half the map's seams are the planes x = 0 and y = 0, which land on the
    // square's edges. Two directions a hair apart on either side of a seam: the eyes the two blends show
    // stay within one frame spacing of each other.
    const float hair = 1.0e-4f;
    for (int i = 1; i < 1000; ++i)
    {
        const float angle = std::numbers::pi_v<float> * static_cast<float>(i) / 1000.0f;
        const float c = std::cos(angle);
        const float s = -std::sin(angle);
        const std::pair<vec3, vec3> seams[] = {
            {vec3(hair, c, s), vec3(-hair, c, s)},
            {vec3(c, hair, s), vec3(c, -hair, s)},
        };
        for (const auto& [one, other] : seams)
        {
            const vec3 eyeOne = BlendedDirection(
                Frames::GE_FarFrameBlendFor(GameEngine::GlslShim::normalize(one), kFrameCount), kFrameCount);
            const vec3 eyeOther = BlendedDirection(
                Frames::GE_FarFrameBlendFor(GameEngine::GlslShim::normalize(other), kFrameCount), kFrameCount);
            EXPECT_LT(AngleBetween(eyeOne, eyeOther), spacing) << angle;
        }
    }
}

TEST(OctahedralFrames, TheModelDirectionDoesNotDependOnTheInstanceTransform)
{
    // An instance turned and scaled by M sees the eye along M d in the world. Its normal matrix
    // (R S^-1 for M = R S) turns that back to d, so the frames and weights are the instance's own.
    std::mt19937 random(19u);
    std::uniform_real_distribution<float> angles(-std::numbers::pi_v<float>, std::numbers::pi_v<float>);
    std::uniform_real_distribution<float> scales(0.2f, 5.0f);
    for (int i = 0; i < 2000; ++i)
    {
        const vec3 modelDirection = RandomUnitVector(random);
        const float yaw = angles(random);
        const float pitch = angles(random);
        const float cy = std::cos(yaw), sy = std::sin(yaw), cp = std::cos(pitch), sp = std::sin(pitch);
        // R = Ry(yaw) * Rx(pitch), as columns.
        const vec3 r0(cy, 0.0f, -sy);
        const vec3 r1(sy * sp, cp, cy * sp);
        const vec3 r2(sy * cp, -sp, cy * cp);
        const vec3 scale(scales(random), scales(random), scales(random));
        const vec3 worldDirection = GameEngine::GlslShim::normalize(
            r0 * (modelDirection.x * scale.x) + r1 * (modelDirection.y * scale.y) + r2 * (modelDirection.z * scale.z));
        const vec3 recovered = Frames::GE_FarModelDirection(worldDirection, r0 * (1.0f / scale.x),
                                                            r1 * (1.0f / scale.y), r2 * (1.0f / scale.z));
        EXPECT_LT(GameEngine::GlslShim::length(recovered - modelDirection), 1.0e-4f);
    }
}

} // namespace
