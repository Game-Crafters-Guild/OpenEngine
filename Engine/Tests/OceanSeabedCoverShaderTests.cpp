// The seabed cover test of Shaders/Ocean/ocean_seabed_cover.glsl and the looks of Shaders/tonemap.frag, lifted verbatim
// out of the shaders at build time (ExtractShaderBlock.cmake) and compiled as C++ through GlslShim.h, so these tests
// run the shaders' own code.

#include <gtest/gtest.h>

#include "GlslShim.h"
#include "OceanSeabed/OceanSeabedVisibilityInternal.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>

// Inside the shim's namespace, so the block's min and dot resolve to the shim's.
namespace GameEngine::GlslShim::OceanSeabedCover
{
#include "OceanSeabedCoverExtracted.h"
} // namespace GameEngine::GlslShim::OceanSeabedCover

// The looks write their literals in double, as GLSL allows.
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4244 4305)
#endif
namespace GameEngine::GlslShim::TonemapLooks
{
#include "TonemapLooksExtracted.h"
} // namespace GameEngine::GlslShim::TonemapLooks
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

namespace
{
using GameEngine::GlslShim::vec3;
using GameEngine::GlslShim::OceanSeabedCover::OceanSeabedCoverHidesBox;

// The water's lowest surface, an eye 20 m over it that looks level along +Z, and a hidden path of 40 m.
constexpr float kFloorY = 0.0f;
constexpr float kHiddenPathM = 40.0f;
const vec3 kEye(0.0f, 20.0f, 0.0f);
const vec3 kLevelAxis(0.0f, 0.0f, 1.0f);

// A box of 2 m sides whose top is `topY`, centered on (x, z).
bool HidesColumn(const vec3& eye, const vec3& axis, float x, float z, float topY, float reach)
{
    return OceanSeabedCoverHidesBox(eye, axis, vec3(x - 1.0f, topY - 2.0f, z - 1.0f), vec3(x + 1.0f, topY, z + 1.0f),
                                    kFloorY, kHiddenPathM, reach, 0.0f);
}

// A perspective camera at `eye`, turned by `yaw` about +Y and pitched down by `pitch` (radians), with its projection
// scales and the refraction read's reach in screen UV.
struct SeaCamera
{
    vec3 Eye;
    vec3 Forward;
    vec3 Right;
    vec3 Up;
    float ScaleX = 0.0f; // proj[0][0]
    float ScaleY = 0.0f; // proj[1][1]
    float UvReach = 0.0f;

    SeaCamera(const vec3& eye, float yaw, float pitch, float tanHalfFovY, float aspect, float uvReach)
        : Eye(eye),
          Forward(std::sin(yaw) * std::cos(pitch), -std::sin(pitch), std::cos(yaw) * std::cos(pitch)),
          Right(std::cos(yaw), 0.0f, -std::sin(yaw)),
          Up(std::sin(yaw) * std::sin(pitch), std::cos(pitch), std::cos(yaw) * std::sin(pitch)),
          ScaleX(1.0f / (tanHalfFovY * aspect)),
          ScaleY(1.0f / tanHalfFovY),
          UvReach(uvReach)
    {
    }

    // The most that the read turns a ray, as drop a meter of eye depth (Ocean RefractionReachOfCamera).
    float ReachSlope() const
    {
        return 2.0f * UvReach * (std::fabs(Right.y) / ScaleX + std::fabs(Up.y) / ScaleY);
    }

    // The most that a ray of the view drops a meter of eye depth: its lowest corner (Ocean OceanSeabedCoverOfCamera).
    float SteepestDrop() const
    {
        return std::fmax(-Forward.y + std::fabs(Right.y) / ScaleX + std::fabs(Up.y) / ScaleY, 0.0f);
    }
};

// The least eye-depth path under the floor over the fragments whose refraction read can land on `point`: each ray is
// the point's ray moved by up to the UV reach on each screen axis, and it meets the surface no deeper than the floor.
// A fragment at or past the point reads its own ray. A point off the screen is on no read: no path.
float LeastReadPath(const SeaCamera& camera, const vec3& point)
{
    const vec3 toPoint = point - camera.Eye;
    const float depth = GameEngine::GlslShim::dot(toPoint, camera.Forward);
    const float ndcX = camera.ScaleX * GameEngine::GlslShim::dot(toPoint, camera.Right) / depth;
    const float ndcY = camera.ScaleY * GameEngine::GlslShim::dot(toPoint, camera.Up) / depth;
    float least = 1.0e30f;
    if (!(depth > 0.0f) || std::fabs(ndcX) > 1.0f || std::fabs(ndcY) > 1.0f)
        return least;
    for (const float du : {-1.0f, -0.5f, 0.0f, 0.5f, 1.0f})
        for (const float dv : {-1.0f, -0.5f, 0.0f, 0.5f, 1.0f})
        {
            const float x = (ndcX + 2.0f * camera.UvReach * du) / camera.ScaleX;
            const float y = (ndcY + 2.0f * camera.UvReach * dv) / camera.ScaleY;
            const vec3 ray = camera.Forward + camera.Right * x + camera.Up * y; // one meter of eye depth
            if (!(ray.y < 0.0f))
                return -1.0f; // a fragment whose ray never meets the floor: no bound
            const float fragmentDepth = (kFloorY - camera.Eye.y) / ray.y;
            if (fragmentDepth <= depth)
                least = std::fmin(least, depth - fragmentDepth);
        }
    return least;
}
} // namespace

// The rule by numbers, for a level view with no refraction: at 20 m under the floor, a 2 m box at z hides when its
// nearest depth z - 1 is 40 m past where the ray at its least drop, 40 / (z + 1), meets the floor: from z = 83 m.
TEST(OceanSeabedCoverShaderTests, HidesTheSeabedPastTheHiddenPathAndKeepsItShortOfIt)
{
    EXPECT_FALSE(HidesColumn(kEye, kLevelAxis, 0.0f, 80.0f, -20.0f, 0.0f)) << "short of the path";
    EXPECT_TRUE(HidesColumn(kEye, kLevelAxis, 0.0f, 90.0f, -20.0f, 0.0f)) << "past the path";
    EXPECT_TRUE(HidesColumn(kEye, kLevelAxis, 30.0f, 90.0f, -20.0f, 0.0f)) << "past the path, to the side";
    // A reach of 0.1 turns the fragments' rays shallower: the box at 90 m shows.
    EXPECT_FALSE(HidesColumn(kEye, kLevelAxis, 0.0f, 90.0f, -20.0f, 0.1f)) << "within the reach";
    // A box that reaches the floor, a box above it, and a path of 0 hide nothing.
    EXPECT_FALSE(HidesColumn(kEye, kLevelAxis, 0.0f, 400.0f, kFloorY, 0.0f));
    EXPECT_FALSE(HidesColumn(kEye, kLevelAxis, 0.0f, 400.0f, 5.0f, 0.0f));
    EXPECT_FALSE(OceanSeabedCoverHidesBox(kEye, kLevelAxis, vec3(-1.0f, -22.0f, 399.0f), vec3(1.0f, -20.0f, 401.0f),
                                          kFloorY, 0.0f, 0.0f, 0.0f));
}

// A read lands on a ray of the view. From an eye 200 m over the floor, pitched down 30 degrees with a vertical field of
// 60 degrees, the steepest ray drops 1 m a meter of eye depth: the box under the eye, 30 m under the floor, has its
// least eye depth 115 m and lies 15 m past the floor at that depth, but no ray reaches it: none is that steep.
TEST(OceanSeabedCoverShaderTests, HidesABoxThatNoRayOfTheViewReachesShortOfTheHiddenPath)
{
    const SeaCamera camera(vec3(0.0f, 200.0f, 0.0f), 0.0f, 0.5235988f, std::tan(0.5235988f), 16.0f / 9.0f, 0.0f);
    ASSERT_NEAR(camera.SteepestDrop(), 1.0f, 1.0e-4f);
    const vec3 lo(-1.0f, -32.0f, 0.0f);
    const vec3 hi(1.0f, -30.0f, 20.0f);
    EXPECT_FALSE(OceanSeabedCoverHidesBox(camera.Eye, camera.Forward, lo, hi, kFloorY, kHiddenPathM, 0.0f, 0.0f))
        << "with no ray bound the least depth is 115 m";
    EXPECT_TRUE(OceanSeabedCoverHidesBox(camera.Eye, camera.Forward, lo, hi, kFloorY, kHiddenPathM, 0.0f,
                                         camera.SteepestDrop()));
    // A box on the lowest ray, 133 m ahead of the eye's foot, lies 30 m past the floor on that ray and shows.
    EXPECT_FALSE(OceanSeabedCoverHidesBox(camera.Eye, camera.Forward, vec3(-1.0f, -32.0f, 131.8f),
                                          vec3(1.0f, -30.0f, 133.8f), kFloorY, kHiddenPathM, 0.0f,
                                          camera.SteepestDrop()));
}

// The cover holds no surface between an eye at or under the floor and the seabed, nor in front of a box that
// reaches the eye's plane, nor for an orthographic view (no view axis): nothing hides.
TEST(OceanSeabedCoverShaderTests, HidesNothingFromAnEyeUnderTheFloorBesideTheBoxOrWithNoViewAxis)
{
    for (const float eyeY : {kFloorY, kFloorY - 5.0f})
    {
        SCOPED_TRACE(eyeY);
        EXPECT_FALSE(HidesColumn(vec3(0.0f, eyeY, 0.0f), kLevelAxis, 0.0f, 400.0f, -60.0f, 0.0f));
    }
    EXPECT_FALSE(HidesColumn(kEye, kLevelAxis, 0.0f, 0.5f, -200.0f, 0.0f)) << "the box reaches the eye's plane";
    EXPECT_FALSE(HidesColumn(kEye, kLevelAxis, 0.0f, -400.0f, -200.0f, 0.0f)) << "behind the eye";
    EXPECT_FALSE(HidesColumn(kEye, vec3(0.0f), 0.0f, 400.0f, -200.0f, 0.0f)) << "no view axis";
}

// The test is safe: every point of a box that it hides lies at least the hidden path past every surface fragment whose
// refraction read can land on it. Grid boxes in front of eyes at three heights, two pitches and two yaws, each sampled
// at 5 x 5 x 5 inside points, with the view's reach and steepest ray drop and with no reach.
TEST(OceanSeabedCoverShaderTests, EveryPointOfAHiddenBoxLiesPastTheHiddenPathFromEveryFragmentThatReadsIt)
{
    uint32_t hiddenBoxes = 0;
    uint32_t hiddenLargeBoxes = 0;
    uint32_t shownBoxes = 0;
    uint32_t shownByTheReach = 0;
    for (const float eyeY : {3.0f, 30.0f, 200.0f})
        for (const float pitch : {0.05f, 0.4f})
            for (const float yaw : {0.0f, 0.35f})
                for (const float uvReach : {0.0f, 0.025f})
                {
                    const SeaCamera camera(vec3(0.0f, eyeY, 0.0f), yaw, pitch, std::tan(0.5236f), 16.0f / 9.0f,
                                           uvReach);
                    const float reach = camera.ReachSlope();
                    const float steepestDrop = camera.SteepestDrop();
                    for (float x = -300.0f; x <= 400.0f; x += 74.0f)
                        for (float z = 20.0f; z <= 900.0f; z += 82.0f)
                            for (float top = -3.0f; top >= -90.0f; top -= 21.0f)
                                for (const float size : {1.0f, 12.0f, 60.0f, 128.0f})
                                {
                                    const vec3 lo(x, top - 2.0f - size * 0.25f, z);
                                    const vec3 hi(x + size, top, z + size);
                                    if (!OceanSeabedCoverHidesBox(camera.Eye, camera.Forward, lo, hi, kFloorY,
                                                                  kHiddenPathM, reach, steepestDrop))
                                    {
                                        ++shownBoxes;
                                        shownByTheReach += OceanSeabedCoverHidesBox(camera.Eye, camera.Forward, lo, hi,
                                                                                     kFloorY, kHiddenPathM, 0.0f,
                                                                                     steepestDrop)
                                                               ? 1u
                                                               : 0u;
                                        continue;
                                    }
                                    ++hiddenBoxes;
                                    hiddenLargeBoxes += size >= 60.0f ? 1u : 0u;
                                    for (int i = 0; i < 125; ++i)
                                    {
                                        const vec3 point(lo.x + (hi.x - lo.x) * 0.25f * float(i % 5),
                                                         lo.y + (hi.y - lo.y) * 0.25f * float(i / 5 % 5),
                                                         lo.z + (hi.z - lo.z) * 0.25f * float(i / 25));
                                        ASSERT_GE(LeastReadPath(camera, point), kHiddenPathM * (1.0f - 1.0e-4f))
                                            << "eye " << eyeY << ", pitch " << pitch << ", yaw " << yaw
                                            << ", reach " << reach << "; box at x " << x << ", z " << z << ", top "
                                            << top << ", size " << size << "; point " << i;
                                    }
                                }
                }
    std::printf("[seabed-cover] boxes hidden %u (%u of 60 m or more), shown %u, shown by the reach alone %u\n",
                hiddenBoxes, hiddenLargeBoxes, shownBoxes, shownByTheReach);
    EXPECT_GT(hiddenLargeBoxes, 200u);
    EXPECT_GT(shownBoxes, 200u);
    EXPECT_GT(shownByTheReach, 50u);
}

// The open-sea pose of the capture scene: the eye 20 m over the sea, pitched down 3 degrees, the water's lowest surface
// 9 m under the sea and a faint path of 13.04 m. Every seabed box of 128 m with its top 30 m under the sea, from 40 m to
// 896 m ahead, lies the faint path past every fragment that reads it; with the reach of the default refraction
// (strength 0.5, vertical field 60 degrees) the boxes to about 576 m do.
TEST(OceanSeabedCoverShaderTests, ALargeBoxOfOpenSeaHidesByItsTopAtItsLeastAndMostEyeDepth)
{
    const float pitch = 3.0f * 3.14159265f / 180.0f;
    const vec3 eye(0.0f, 20.0f, 0.0f);
    const vec3 axis(0.0f, -std::sin(pitch), std::cos(pitch));
    const float reach = 2.0f * 0.05f * 0.5f * std::cos(pitch) * std::tan(30.0f * 3.14159265f / 180.0f);
    uint32_t boxes = 0;
    uint32_t hiddenWithoutReach = 0;
    uint32_t hiddenWithReach = 0;
    for (float z = 40.0f; z < 900.0f; z += 4.0f)
    {
        const vec3 lo(0.0f, -32.0f, z);
        const vec3 hi(128.0f, -30.0f, z + 128.0f);
        ++boxes;
        hiddenWithoutReach += OceanSeabedCoverHidesBox(eye, axis, lo, hi, -9.0f, 13.040075f, 0.0f, 0.0f) ? 1u : 0u;
        hiddenWithReach += OceanSeabedCoverHidesBox(eye, axis, lo, hi, -9.0f, 13.040075f, reach, 0.0f) ? 1u : 0u;
    }
    std::printf("[seabed-cover] 128 m boxes %u: hidden %u with no reach, %u with the reach %.4f\n", boxes,
                hiddenWithoutReach, hiddenWithReach, reach);
    EXPECT_EQ(hiddenWithoutReach, boxes);
    EXPECT_NEAR(static_cast<double>(hiddenWithReach), 135.0, 2.0);
}

namespace
{
// The 8-bit code of SDR display light `y` in one channel: 255 x the sRGB encode (IEC 61966-2-1).
double SrgbCode(float y)
{
    const double v = std::clamp(static_cast<double>(y), 0.0, 1.0);
    return 255.0 * (v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1.0 / 2.4) - 0.055);
}

// The steepest d(code) / d(exposed luminance) of one display channel of `look`, over dark water colors whose channels
// differ (a dim red under a brighter green and blue), each channel stepped by central differences.
template <typename Look>
double SteepestChannelSlope(Look look)
{
    double steepest = 0.0;
    for (const float red : {0.0f, 1.0e-4f, 3.0e-4f, 1.0e-3f})
        for (float green = 1.0e-4f; green < 0.04f; green += 3.0e-4f)
            for (const float blueScale : {1.0f, 2.0f, 4.0f})
                for (int channel = 0; channel < 3; ++channel)
                {
                    const vec3 color(red, green, green * blueScale);
                    const float value = channel == 0 ? color.r : (channel == 1 ? color.g : color.b);
                    const float step = std::max(value * 1.0e-3f, 1.0e-7f);
                    vec3 up = color;
                    vec3 down = color;
                    (channel == 0 ? up.r : (channel == 1 ? up.g : up.b)) += step;
                    (channel == 0 ? down.r : (channel == 1 ? down.g : down.b)) -= step;
                    const vec3 high = look(up);
                    const vec3 low = look(down);
                    const float highY = channel == 0 ? high.r : (channel == 1 ? high.g : high.b);
                    const float lowY = channel == 0 ? low.r : (channel == 1 ? low.g : low.b);
                    steepest = std::max(steepest, (SrgbCode(highY) - SrgbCode(lowY)) / (2.0 * step));
                }
    return steepest;
}
} // namespace

// The seabed cut-off's steepest display slope is the steepest channel of the looks of tonemap.frag in 8-bit codes per
// unit of exposed luminance: Neutral, the default, moves a channel above the least one with slope 1 in the sRGB toe.
// Filmic (ACES 2) is not lifted: its tonescale rises as x^2.3 from black (display_response.glsl).
TEST(OceanSeabedCoverShaderTests, TheCutOffsSteepestDisplaySlopeIsTheSteepestChannelOfTheLooks)
{
    const double neutral = SteepestChannelSlope(GameEngine::GlslShim::TonemapLooks::TonemapNeutral);
    const double photographic = SteepestChannelSlope(GameEngine::GlslShim::TonemapLooks::TonemapAgX);
    std::printf("[seabed-cover] steepest channel slope: Neutral %.1f, Photographic %.1f codes a unit\n", neutral,
                photographic);
    const double steepest = std::max(neutral, photographic);
    EXPECT_LE(steepest, GameEngine::Ocean::kOceanSteepestDisplayCodesPerLuminance);
    EXPECT_GE(steepest, GameEngine::Ocean::kOceanSteepestDisplayCodesPerLuminance * 0.995);
}
