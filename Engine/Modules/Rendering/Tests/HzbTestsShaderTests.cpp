// The depth pyramid test of Shaders/Includes/hzb_tests.glsl, lifted verbatim out of the shader at build time
// (ExtractShaderBlock.cmake) and compiled as C++ through GlslShim.h, so these tests run the shader's own code.
// The pyramid is a host texture read one texel at a time, as the culling kernel's texelFetch reads it.

#include <gtest/gtest.h>

#include "GlslShim.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/MatrixOps.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <initializer_list>
#include <iterator>
#include <random>
#include <ranges>
#include <utility>
#include <vector>

// Inside the shim's namespace, so the block's abs and log2 resolve to the shim's before the standard library's.
namespace GameEngine::GlslShim::HzbTests
{
// A depth pyramid on the host. Level k is max(Width >> k, 1) x max(Height >> k, 1) texels, row 0 at the top (v = 0).
struct sampler2D
{
    int Width = 0;
    int Height = 0;
    std::vector<std::vector<float>> Levels;
};

ivec2 textureSize(const sampler2D& pyramid, int level)
{
    return ivec2(std::max(pyramid.Width >> level, 1), std::max(pyramid.Height >> level, 1));
}

// A read of one texel at an explicit level. The test reads only texels inside the level.
vec4 texelFetch(const sampler2D& pyramid, ivec2 texel, int level)
{
    const ivec2 size = textureSize(pyramid, level);
    EXPECT_TRUE(texel.x >= 0 && texel.x < size.x && texel.y >= 0 && texel.y < size.y);
    const int x = std::clamp(texel.x, 0, size.x - 1);
    const int y = std::clamp(texel.y, 0, size.y - 1);
    return vec4(pyramid.Levels[level][y * size.x + x]);
}

#include "HzbTestsExtracted.h"
} // namespace GameEngine::GlslShim::HzbTests

namespace
{
using GameEngine::GlslShim::HzbTests::sampler2D;
using GameEngine::GlslShim::HzbTests::textureSize;
using GameEngine::GlslShim::ivec2;
using GameEngine::GlslShim::mat4;
using GameEngine::GlslShim::uint;
using GameEngine::GlslShim::vec2;
using GameEngine::GlslShim::vec3;
using GameEngine::GlslShim::vec4;
using GameEngine::Mathematics::Matrix4x4;

constexpr int kPyramidSize = 16;
constexpr uint kPyramidLevels = 5u;
constexpr float kNear = 0.1f;
constexpr float kFar = 100.0f;
// Reverse-Z: the cleared far plane.
constexpr float kFarDepth = 0.0f;
constexpr int kProbeTrials = 1000;
constexpr unsigned kProbeSeed = 0x5EEDu;

// The view and projection of one culled view; the view matrix is the identity, so a center is in view space.
struct CullView
{
    mat4 View;
    mat4 Projection;
};

mat4 ToShaderMatrix(const Matrix4x4& matrix)
{
    const float* columns = matrix.Data();
    return mat4(vec4(columns[0], columns[1], columns[2], columns[3]),
                vec4(columns[4], columns[5], columns[6], columns[7]),
                vec4(columns[8], columns[9], columns[10], columns[11]),
                vec4(columns[12], columns[13], columns[14], columns[15]));
}

// A camera at the origin that looks along +Z, near 0.1 m, far 100 m. `aspect` is the width over the height.
CullView PerspectiveView(float verticalFovDegrees = 60.0f, float aspect = 1.0f)
{
    return {ToShaderMatrix(Matrix4x4::Identity()),
            ToShaderMatrix(GameEngine::Mathematics::MakePerspectiveLH_ZO_ReverseZ(
                GameEngine::Mathematics::ToRadians(verticalFovDegrees), aspect, kNear, kFar))};
}

// An orthographic view `width` m wide and 16 m high. On a 16 x 16 pyramid, the default view has 1 m texels: x in
// [k - 8, k - 7) is column k, and y in (7 - k, 8 - k] is row k.
CullView OrthographicView(float width = 16.0f)
{
    return {ToShaderMatrix(Matrix4x4::Identity()),
            ToShaderMatrix(GameEngine::Mathematics::MakeOrthographicLH_ZO_ReverseZ(-0.5f * width, 0.5f * width, -8.0f,
                                                                                    8.0f, kNear, kFar))};
}

size_t LevelTexelCount(int level)
{
    const size_t side = static_cast<size_t>(std::max(kPyramidSize >> level, 1));
    return side * side;
}

// Every texel of each level at that level's depth, from level 0 up.
sampler2D PerLevelPyramid(std::initializer_list<float> levelDepths)
{
    sampler2D pyramid{kPyramidSize, kPyramidSize, {}};
    for (const float depth : levelDepths)
        pyramid.Levels.emplace_back(LevelTexelCount(static_cast<int>(pyramid.Levels.size())), depth);
    return pyramid;
}

// The source texels of texel `index` on one axis of the level below: two, and the last texel also takes the odd
// one left at the end, as hzb_reduce.glsl folds it.
std::pair<int, int> SourceRange(int index, int levelSide, int belowSide)
{
    const int last = index == levelSide - 1 ? belowSide - 1 : index * 2 + 1;
    return {index * 2, std::min(last, belowSide - 1)};
}

// Level 0 as given, width x height; each level above keeps the farthest (smallest) depth of its footprint, as
// hzb_reduce.glsl, down to one texel.
sampler2D ReducedPyramid(const std::vector<float>& level0, int width = kPyramidSize, int height = kPyramidSize)
{
    sampler2D pyramid{width, height, {level0}};
    for (int level = 1; (width >> (level - 1)) > 1 || (height >> (level - 1)) > 1; ++level)
    {
        const ivec2 below = textureSize(pyramid, level - 1);
        const ivec2 size = textureSize(pyramid, level);
        const std::vector<float>& belowTexels = pyramid.Levels.back();
        std::vector<float> reduced(static_cast<size_t>(size.x) * static_cast<size_t>(size.y));
        for (int y = 0; y < size.y; ++y)
            for (int x = 0; x < size.x; ++x)
            {
                const auto [y0, y1] = SourceRange(y, size.y, below.y);
                const auto [x0, x1] = SourceRange(x, size.x, below.x);
                float farthest = belowTexels[y0 * below.x + x0];
                for (int sy = y0; sy <= y1; ++sy)
                    for (int sx = x0; sx <= x1; ++sx)
                        farthest = std::min(farthest, belowTexels[sy * below.x + sx]);
                reduced[y * size.x + x] = farthest;
            }
        pyramid.Levels.push_back(std::move(reduced));
    }
    return pyramid;
}

// Level 0 at `depth` inside columns [x0, x1] and rows [y0, y1], at the far plane elsewhere.
std::vector<float> Level0WithRect(int x0, int x1, int y0, int y1, float depth)
{
    std::vector<float> texels(LevelTexelCount(0), kFarDepth);
    for (int y = y0; y <= y1; ++y)
        for (int x = x0; x <= x1; ++x)
            texels[y * kPyramidSize + x] = depth;
    return texels;
}

// Level 0 of width x height at `depth`, but one column at the far plane.
std::vector<float> Level0WithFarColumn(int width, int height, int column, float depth)
{
    std::vector<float> texels(static_cast<size_t>(width) * static_cast<size_t>(height), depth);
    for (int y = 0; y < height; ++y)
        texels[y * width + column] = kFarDepth;
    return texels;
}

bool Passes(vec3 center, float radius, const CullView& view, const sampler2D& pyramid, uint mipCount = kPyramidLevels)
{
    return GameEngine::GlslShim::HzbTests::SpherePassesHzb(center, radius, view.View, view.Projection, kNear, mipCount,
                                                           pyramid);
}

uint LevelCount(const sampler2D& pyramid)
{
    return static_cast<uint>(pyramid.Levels.size());
}

// How the raster decides that a pixel covers a sphere: its center under a temporal jitter, or one of 8 samples.
enum class Coverage
{
    JitteredCenter,
    EightSamples,
};

// The standard 8x sample positions, in pixels from the top-left corner of a pixel.
const vec2 kEightSamplePositions[] = {{0.5625f, 0.3125f}, {0.4375f, 0.6875f}, {0.8125f, 0.5625f}, {0.3125f, 0.1875f},
                                      {0.1875f, 0.8125f}, {0.0625f, 0.4375f}, {0.6875f, 0.9375f}, {0.9375f, 0.0625f}};

// A sphere in front of the near plane, in a view of Width x Height pixels.
struct ProbeSphere
{
    CullView View;
    bool Orthographic = false;
    int Width = 0;
    int Height = 0;
    vec3 Center;
    float Radius = 0.0f;
};

// A random view of 3 to 97 pixels on each axis: a vertical field of view of 20 to 150 degrees, or orthographic for
// one sphere in five. The sphere lies 0.5 to 60 m away, and its center can lie off the screen.
ProbeSphere RandomProbeSphere(std::mt19937& random)
{
    std::uniform_int_distribution<int> side(3, 97);
    std::uniform_real_distribution<float> unit(0.0f, 1.0f);
    ProbeSphere sphere;
    sphere.Width = side(random);
    sphere.Height = side(random);
    const float aspect = static_cast<float>(sphere.Width) / static_cast<float>(sphere.Height);
    sphere.Orthographic = unit(random) < 0.2f;
    const float verticalFovDegrees = 20.0f + 130.0f * unit(random);
    sphere.View = sphere.Orthographic ? OrthographicView(16.0f * aspect) : PerspectiveView(verticalFovDegrees, aspect);

    const float viewZ = 0.5f + 59.5f * unit(random);
    const float largestRadius = std::min(viewZ - kNear - 0.01f, sphere.Orthographic ? 6.0f : 0.8f * viewZ);
    constexpr float kSmallestRadius = 0.002f;
    sphere.Radius = kSmallestRadius * std::pow(largestRadius / kSmallestRadius, unit(random));
    const float ndcX = 2.6f * unit(random) - 1.3f;
    const float ndcY = 2.6f * unit(random) - 1.3f;
    const float depthScale = sphere.Orthographic ? 1.0f : viewZ;
    sphere.Center = vec3(ndcX * depthScale / sphere.View.Projection[0][0],
                         ndcY * depthScale / sphere.View.Projection[1][1], viewZ);
    return sphere;
}

// True when the ray through `point` (pixels from the top-left corner of the view) hits the sphere. The radius is a
// little smaller than the sphere's, so that a ray that grazes the sphere does not decide.
bool RayHitsSphere(const ProbeSphere& sphere, vec2 point)
{
    const float slopeX = (2.0f * point.x / static_cast<float>(sphere.Width) - 1.0f) / sphere.View.Projection[0][0];
    const float slopeY = (1.0f - 2.0f * point.y / static_cast<float>(sphere.Height)) / sphere.View.Projection[1][1];
    GameEngine::Mathematics::Ray3D ray;
    if (sphere.Orthographic)
        ray.origin = GameEngine::Mathematics::Vector3(slopeX, slopeY, 0.0f);
    else
        ray.direction = GameEngine::Mathematics::Vector3(slopeX, slopeY, 1.0f).Normalize();
    const GameEngine::Mathematics::Vector3 center(sphere.Center.x, sphere.Center.y, sphere.Center.z);
    float distance = 0.0f;
    return GameEngine::Mathematics::IntersectRaySphere(ray, center, sphere.Radius * 0.9999f, distance);
}

// The pixels that the raster draws for the sphere. A jitter of up to half a pixel moves the jittered centers.
std::vector<ivec2> CoveredPixels(const ProbeSphere& sphere, Coverage coverage, std::mt19937& random)
{
    std::uniform_real_distribution<float> halfPixel(-0.5f, 0.5f);
    const float jitterX = halfPixel(random);
    const float jitterY = halfPixel(random);
    std::vector<ivec2> covered;
    for (int y = 0; y < sphere.Height; ++y)
        for (int x = 0; x < sphere.Width; ++x)
        {
            const vec2 corner(static_cast<float>(x), static_cast<float>(y));
            const bool hit = coverage == Coverage::JitteredCenter
                                 ? RayHitsSphere(sphere, corner + vec2(0.5f + jitterX, 0.5f + jitterY))
                                 : std::ranges::any_of(kEightSamplePositions, [&](vec2 sample)
                                                       { return RayHitsSphere(sphere, corner + sample); });
            if (hit)
                covered.push_back(ivec2(x, y));
        }
    return covered;
}

// The covered pixels that get a hole: up to four on each outer row and column, and four at random.
std::vector<ivec2> HolePixels(const std::vector<ivec2>& covered, std::mt19937& random)
{
    const auto [left, right] = std::ranges::minmax(covered, {}, &ivec2::x);
    const auto [top, bottom] = std::ranges::minmax(covered, {}, &ivec2::y);
    std::vector<ivec2> holes;
    for (const int column : {left.x, right.x})
        std::ranges::copy(covered | std::views::filter([column](ivec2 pixel) { return pixel.x == column; }) |
                              std::views::take(4),
                          std::back_inserter(holes));
    for (const int row : {top.y, bottom.y})
        std::ranges::copy(covered | std::views::filter([row](ivec2 pixel) { return pixel.y == row; }) |
                              std::views::take(4),
                          std::back_inserter(holes));
    std::uniform_int_distribution<size_t> pick(0, covered.size() - 1);
    for (int i = 0; i < 4; ++i)
        holes.push_back(covered[pick(random)]);
    return holes;
}

// True when the test keeps the sphere behind an occluder at `occluderDepth` with a hole at each pixel in turn.
bool KeptForEveryHole(const ProbeSphere& sphere, const std::vector<ivec2>& holes, float occluderDepth)
{
    const std::vector<float> occluded(static_cast<size_t>(sphere.Width) * static_cast<size_t>(sphere.Height),
                                      occluderDepth);
    return std::ranges::all_of(holes, [&](ivec2 hole) {
        std::vector<float> level0 = occluded;
        level0[hole.y * sphere.Width + hole.x] = kFarDepth;
        const sampler2D pyramid = ReducedPyramid(level0, sphere.Width, sphere.Height);
        return Passes(sphere.Center, sphere.Radius, sphere.View, pyramid, LevelCount(pyramid));
    });
}
} // namespace

// The perspective depth 0.02 lies at a view distance of 4.77 m. The near sphere's nearest point is at 2.5 m (depth
// 0.039), the far sphere's at 19.5 m (depth 0.0041). The middle sphere's center is behind the depth (5 m, depth
// 0.019) and its nearest point is in front of it (4.5 m, depth 0.021), so the nearest point keeps it.
TEST(HzbTestsShader, SphereInFrontOfTheFarthestDepthIsKeptAndOneBehindItIsCulled)
{
    const sampler2D pyramid = PerLevelPyramid({0.02f, 0.02f, 0.02f, 0.02f, 0.02f});
    EXPECT_TRUE(Passes(vec3(0.0f, 0.0f, 3.0f), 0.5f, PerspectiveView(), pyramid));
    EXPECT_TRUE(Passes(vec3(0.0f, 0.0f, 5.0f), 0.5f, PerspectiveView(), pyramid));
    EXPECT_FALSE(Passes(vec3(0.0f, 0.0f, 20.0f), 0.5f, PerspectiveView(), pyramid));
}

// The sphere's rectangle is 0.8 texels wide around the shared corner of columns 8 and 9 and rows 6 and 7, so each
// of its four corners reads another level-0 texel. The sphere lies behind the 0.5 occluder (nearest depth 0.40).
TEST(HzbTestsShader, EachCornerOfTheRectangleThatSeesTheFarPlaneKeepsTheSphere)
{
    const vec3 center(1.0f, 1.0f, 60.0f);
    constexpr float kRadius = 0.4f;
    const sampler2D occluded = ReducedPyramid(Level0WithRect(0, kPyramidSize - 1, 0, kPyramidSize - 1, 0.5f));
    EXPECT_FALSE(Passes(center, kRadius, OrthographicView(), occluded));

    for (const auto& [column, row] : {std::pair{8, 6}, std::pair{9, 6}, std::pair{8, 7}, std::pair{9, 7}})
    {
        SCOPED_TRACE(::testing::Message() << "far texel (" << column << ", " << row << ")");
        std::vector<float> level0 = occluded.Levels[0];
        level0[row * kPyramidSize + column] = kFarDepth;
        EXPECT_TRUE(Passes(center, kRadius, OrthographicView(), ReducedPyramid(level0)));
    }
}

// Levels 0 and 1 hold the occluder, levels 2 to 4 the far plane. With half a texel of jitter on each side, a
// sphere of radius 0.5 m covers level-0 columns 5 to 10 at 3 m (two texels at level 2) and columns 6 to 9 at 12 m
// (two texels at level 1); both lie behind the occluder.
TEST(HzbTestsShader, LevelFollowsTheFootprintAndStopsAtTheLastLevel)
{
    const sampler2D pyramid = PerLevelPyramid({0.5f, 0.5f, kFarDepth, kFarDepth, kFarDepth});
    const vec3 nearCenter(0.0f, 0.0f, 3.0f);
    EXPECT_TRUE(Passes(nearCenter, 0.5f, PerspectiveView(), pyramid));
    EXPECT_FALSE(Passes(vec3(0.0f, 0.0f, 12.0f), 0.5f, PerspectiveView(), pyramid));
    EXPECT_FALSE(Passes(nearCenter, 0.5f, PerspectiveView(), pyramid, 2u));
    EXPECT_FALSE(Passes(nearCenter, 0.5f, PerspectiveView(), pyramid, 1u));
}

// The occluder covers columns and rows 6 to 9. A sphere of radius 1.4 m covers texels 6.6 to 9.4, and 6 to 9 with
// the jitter: two texels of level 1, all behind the occluder. Level 2 would also read the far texels 4, 5, 10, 11.
TEST(HzbTestsShader, SmallestLevelThatHoldsTheRectangleInTwoTexelsDecides)
{
    const sampler2D pyramid = ReducedPyramid(Level0WithRect(6, 9, 6, 9, 0.9f));
    EXPECT_FALSE(Passes(vec3(0.0f, 0.0f, 50.0f), 1.4f, OrthographicView(), pyramid));
}

// A 22 x 16 pyramid: level 2 is 5 texels wide, and its texel 0 holds level-0 columns 0 to 3. A sphere of radius
// 1.8 m covers columns 0.5 to 4.1, so it reaches column 4, which sees the far plane. At normalized coordinates the
// rectangle's right edge (u = 0.19) falls in texel 0 of level 2, which misses column 4.
TEST(HzbTestsShader, LevelTexelHoldsItsFootprintWhenTheExtentIsNotAPowerOfTwo)
{
    constexpr int kWidth = 22;
    const sampler2D pyramid = ReducedPyramid(Level0WithFarColumn(kWidth, kPyramidSize, 4, 0.9f), kWidth, kPyramidSize);
    EXPECT_TRUE(Passes(vec3(-8.7f, 0.0f, 50.0f), 1.8f, OrthographicView(22.0f), pyramid, LevelCount(pyramid)));
}

// A 90 degree view on a 64 x 64 pyramid. The sphere at (2.3, 0, 10) of radius 2.5 m has a silhouette from column
// 31.4 to 48.3, past the far column 48. The center plus and minus the radius projects only to column 47.4.
TEST(HzbTestsShader, RectangleEnclosesTheSilhouetteOfASphereOffTheViewAxis)
{
    constexpr int kSide = 64;
    const sampler2D pyramid = ReducedPyramid(Level0WithFarColumn(kSide, kSide, 48, 0.5f), kSide, kSide);
    EXPECT_TRUE(Passes(vec3(2.3f, 0.0f, 10.0f), 2.5f, PerspectiveView(90.0f), pyramid, LevelCount(pyramid)));
}

// Every texel holds the near plane's depth (1.0), so the test culls every sphere it projects.
TEST(HzbTestsShader, SphereThatReachesTheNearPlaneIsKept)
{
    const sampler2D pyramid = PerLevelPyramid({1.0f, 1.0f, 1.0f, 1.0f, 1.0f});
    EXPECT_TRUE(Passes(vec3(0.0f, 0.0f, 0.5f), 0.45f, PerspectiveView(), pyramid));
    EXPECT_TRUE(Passes(vec3(0.0f, 0.0f, -5.0f), 1.0f, PerspectiveView(), pyramid));
    EXPECT_FALSE(Passes(vec3(0.0f, 0.0f, 0.6f), 0.45f, PerspectiveView(), pyramid));
}

// A 4 x 4 m occluder at depth 0.9 in the center of the view. At 70 m, a sphere of radius 3 m still spans 6 texels
// and reaches past it; a sphere of radius 0.5 m stays inside it.
TEST(HzbTestsShader, OrthographicFootprintKeepsItsSizeAtEveryDistance)
{
    const sampler2D pyramid = ReducedPyramid(Level0WithRect(6, 9, 6, 9, 0.9f));
    EXPECT_TRUE(Passes(vec3(0.0f, 0.0f, 70.0f), 3.0f, OrthographicView(), pyramid));
    EXPECT_FALSE(Passes(vec3(0.0f, 0.0f, 70.0f), 0.5f, OrthographicView(), pyramid));
}

// The occluder covers rows 0 to 7, the top half of the view. +Y in view space is up on the screen.
TEST(HzbTestsShader, TopOfTheViewReadsTheTopRowsOfThePyramid)
{
    const sampler2D pyramid = ReducedPyramid(Level0WithRect(0, kPyramidSize - 1, 0, 7, 0.9f));
    EXPECT_FALSE(Passes(vec3(0.0f, 4.0f, 50.0f), 0.4f, OrthographicView(), pyramid));
    EXPECT_TRUE(Passes(vec3(0.0f, -4.0f, 50.0f), 0.4f, OrthographicView(), pyramid));
}

// In the 32 m view a texel is 2 m wide and 1 m high: a sphere of radius 0.4 m spans 0.4 texels across and 0.8 down.
// With the half-texel pad, the first sphere covers columns 8.03 to 9.43, inside the occluder in columns 8 and 9.
// The second covers rows 7.25 to 9.05, past the occluder in rows 7 and 8 into row 9, which sees the far plane.
TEST(HzbTestsShader, WideViewTakesTheWidthAndTheHeightOfTheRectangleFromTheirOwnAxes)
{
    const sampler2D columnOccluder = ReducedPyramid(Level0WithRect(8, 9, 0, kPyramidSize - 1, 0.9f));
    EXPECT_FALSE(Passes(vec3(1.45f, -0.5f, 50.0f), 0.4f, OrthographicView(32.0f), columnOccluder));
    const sampler2D rowOccluder = ReducedPyramid(Level0WithRect(0, kPyramidSize - 1, 7, 8, 0.9f));
    EXPECT_TRUE(Passes(vec3(1.45f, -0.15f, 50.0f), 0.4f, OrthographicView(32.0f), rowOccluder));
}

// Random spheres of random views, each behind an occluder just in front of it, with a hole at one pixel that the
// sphere covers. The test keeps every sphere, both for pixel centers under a jitter and for 8 samples per pixel.
TEST(HzbTestsShader, RandomSphereIsKeptWhenOnePixelThatItCoversSeesTheFarPlane)
{
    for (const Coverage coverage : {Coverage::JitteredCenter, Coverage::EightSamples})
    {
        SCOPED_TRACE(coverage == Coverage::JitteredCenter ? "jittered pixel centers" : "8 samples per pixel");
        std::mt19937 random(kProbeSeed + static_cast<unsigned>(coverage));
        int occludedSpheres = 0;
        int culledSpheres = 0;
        for (int trial = 0; trial < kProbeTrials; ++trial)
        {
            const ProbeSphere sphere = RandomProbeSphere(random);
            const std::vector<ivec2> covered = CoveredPixels(sphere, coverage, random);
            if (covered.empty())
                continue;
            const vec4 nearestClip = sphere.View.Projection * vec4(sphere.Center.x, sphere.Center.y,
                                                                   sphere.Center.z - sphere.Radius, 1.0f);
            const float nearestDepth = nearestClip.z / nearestClip.w;
            const float occluderDepth = nearestDepth + std::max(1.0e-5f, 0.01f * nearestDepth);
            const sampler2D occluded =
                ReducedPyramid(std::vector<float>(static_cast<size_t>(sphere.Width) * sphere.Height, occluderDepth),
                               sphere.Width, sphere.Height);
            if (Passes(sphere.Center, sphere.Radius, sphere.View, occluded, LevelCount(occluded)))
                continue;
            ++occludedSpheres;
            if (!KeptForEveryHole(sphere, HolePixels(covered, random), occluderDepth))
                ++culledSpheres;
        }
        EXPECT_GT(occludedSpheres, kProbeTrials / 4) << "too few spheres that the occluder alone hides";
        EXPECT_EQ(culledSpheres, 0) << "spheres culled while a pixel that they cover sees the far plane";
    }
}
