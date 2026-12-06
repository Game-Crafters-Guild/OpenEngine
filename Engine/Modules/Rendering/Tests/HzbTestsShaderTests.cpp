// The depth pyramid test of Shaders/Includes/hzb_tests.glsl, lifted verbatim out of the shader at build time
// (ExtractShaderBlock.cmake) and compiled as C++ through GlslShim.h, so these tests run the shader's own code.
// The pyramid is a host texture read as the culling kernel's point-clamp sampler reads it.

#include <gtest/gtest.h>

#include "GlslShim.h"
#include "Mathematics/Angle.h"
#include "Mathematics/MatrixOps.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <initializer_list>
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

// A point-clamp read at an explicit, whole level: the texel that holds uv, clamped to the level's edge.
vec4 textureLod(const sampler2D& pyramid, vec2 uv, float lod)
{
    const int level = static_cast<int>(lod);
    const ivec2 size = textureSize(pyramid, level);
    const int x = std::clamp(static_cast<int>(std::floor(uv.x * static_cast<float>(size.x))), 0, size.x - 1);
    const int y = std::clamp(static_cast<int>(std::floor(uv.y * static_cast<float>(size.y))), 0, size.y - 1);
    return vec4(pyramid.Levels[level][y * size.x + x]);
}

#include "HzbTestsExtracted.h"
} // namespace GameEngine::GlslShim::HzbTests

namespace
{
using GameEngine::GlslShim::HzbTests::sampler2D;
using GameEngine::GlslShim::mat4;
using GameEngine::GlslShim::uint;
using GameEngine::GlslShim::vec3;
using GameEngine::GlslShim::vec4;
using GameEngine::Mathematics::Matrix4x4;

constexpr int kPyramidSize = 16;
constexpr uint kPyramidLevels = 5u;
constexpr float kNear = 0.1f;
constexpr float kFar = 100.0f;
// Reverse-Z: the cleared far plane.
constexpr float kFarDepth = 0.0f;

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

// A camera at the origin that looks along +Z: 60 degrees vertical field of view, square, near 0.1 m, far 100 m.
CullView PerspectiveView()
{
    return {ToShaderMatrix(Matrix4x4::Identity()),
            ToShaderMatrix(GameEngine::Mathematics::MakePerspectiveLH_ZO_ReverseZ(
                GameEngine::Mathematics::ToRadians(60.0f), 1.0f, kNear, kFar))};
}

// An orthographic view 16 m wide and high, so one level-0 texel of the pyramid is 1 m: x in [k - 8, k - 7) is
// column k, and y in (7 - k, 8 - k] is row k.
CullView OrthographicView()
{
    return {ToShaderMatrix(Matrix4x4::Identity()),
            ToShaderMatrix(GameEngine::Mathematics::MakeOrthographicLH_ZO_ReverseZ(-8.0f, 8.0f, -8.0f, 8.0f, kNear,
                                                                                    kFar))};
}

// An orthographic view 32 m wide and 16 m high, so one level-0 texel of the pyramid is 2 m wide and 1 m high.
CullView WideOrthographicView()
{
    return {ToShaderMatrix(Matrix4x4::Identity()),
            ToShaderMatrix(GameEngine::Mathematics::MakeOrthographicLH_ZO_ReverseZ(-16.0f, 16.0f, -8.0f, 8.0f, kNear,
                                                                                    kFar))};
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

// Level 0 as given; each level above keeps the farthest (smallest) depth of its 2x2 footprint, as hzb_reduce.glsl.
sampler2D ReducedPyramid(const std::vector<float>& level0)
{
    sampler2D pyramid{kPyramidSize, kPyramidSize, {level0}};
    for (int level = 1; level < static_cast<int>(kPyramidLevels); ++level)
    {
        const int side = kPyramidSize >> level;
        const std::vector<float>& below = pyramid.Levels.back();
        std::vector<float> reduced(LevelTexelCount(level));
        for (int y = 0; y < side; ++y)
            for (int x = 0; x < side; ++x)
            {
                const int belowSide = side * 2;
                const int corner = (y * 2) * belowSide + x * 2;
                reduced[y * side + x] = std::min({below[corner], below[corner + 1], below[corner + belowSide],
                                                  below[corner + belowSide + 1]});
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

bool Passes(vec3 center, float radius, const CullView& view, const sampler2D& pyramid, uint mipCount = kPyramidLevels)
{
    return GameEngine::GlslShim::HzbTests::SpherePassesHzb(center, radius, view.View, view.Projection, kNear, mipCount,
                                                           pyramid);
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

// Levels 0 to 2 hold the occluder, levels 3 and 4 the far plane. A sphere of radius 0.5 m spans 4.6 level-0 texels
// at 3 m (level 3: ceil(log2(4.6))) and 1.2 texels at 12 m (level 1); both lie behind the occluder.
TEST(HzbTestsShader, LevelFollowsTheFootprintAndStopsAtTheLastLevel)
{
    const sampler2D pyramid = PerLevelPyramid({0.5f, 0.5f, 0.5f, kFarDepth, kFarDepth});
    const vec3 nearCenter(0.0f, 0.0f, 3.0f);
    EXPECT_TRUE(Passes(nearCenter, 0.5f, PerspectiveView(), pyramid));
    EXPECT_FALSE(Passes(vec3(0.0f, 0.0f, 12.0f), 0.5f, PerspectiveView(), pyramid));
    EXPECT_FALSE(Passes(nearCenter, 0.5f, PerspectiveView(), pyramid, 3u));
    EXPECT_FALSE(Passes(nearCenter, 0.5f, PerspectiveView(), pyramid, 1u));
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

// In the wide view a sphere of radius 0.4 m spans 0.4 texels across and 0.8 texels down. The first sphere spans
// texels 8.1 to 8.5 across, inside the occluder in column 8. The second spans 8.3 to 9.1 down, past the occluder
// in row 8 into row 9, which sees the far plane.
TEST(HzbTestsShader, WideViewTakesTheWidthAndTheHeightOfTheRectangleFromTheirOwnAxes)
{
    const sampler2D columnOccluder = ReducedPyramid(Level0WithRect(8, 8, 0, kPyramidSize - 1, 0.9f));
    EXPECT_FALSE(Passes(vec3(0.6f, -0.5f, 50.0f), 0.4f, WideOrthographicView(), columnOccluder));
    const sampler2D rowOccluder = ReducedPyramid(Level0WithRect(0, kPyramidSize - 1, 8, 8, 0.9f));
    EXPECT_TRUE(Passes(vec3(0.6f, -0.7f, 50.0f), 0.4f, WideOrthographicView(), rowOccluder));
}
