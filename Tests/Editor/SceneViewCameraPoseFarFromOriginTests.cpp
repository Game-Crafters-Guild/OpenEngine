// The Scene View camera 300 km from the world origin, where a 32-bit value steps by 31.25 mm: each way a pose is
// set, moved, framed, saved and read through the debug port keeps its position to the millimeter, as at the origin.
#include <gtest/gtest.h>

#include <cstddef>
#include <string>

#include <nlohmann/json.hpp>

#include "DebugServer/RenderedViewReport.h"
#include "Mathematics/Geometry.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "SceneView/SceneViewCameraPoseForms.h"
#include "SceneView/SceneViewCameraRig.h"
#include "SceneView/SceneViewController.h"
#include "SceneView/SceneViewFraming.h"

using namespace GameEngine;
using Mathematics::WorldPosition;

namespace
{

constexpr double kMillimeter = 1.0e-3;

// The world origin, and 300 km out in X and Z.
constexpr WorldPosition kBases[] = {{0.0, 0.0, 0.0}, {300000.0, 0.0, -300000.0}};
// Offsets that are no binary fraction, so a 32-bit value 300 km out rounds each by more than 1 mm.
constexpr double kOffsetX = 0.0123;
constexpr double kOffsetY = 12.3456;
constexpr double kOffsetZ = 0.0123;

WorldPosition At(const WorldPosition& base, double x, double y, double z)
{
    return {base.X + x, base.Y + y, base.Z + z};
}

SceneViewCameraPose PoseAt(const WorldPosition& position)
{
    SceneViewCameraPose pose{};
    pose.Position = position;
    pose.YawDeg = 37.0f;
    pose.PitchDeg = -20.0f;
    pose.Distance = 6.0f;
    return pose;
}

void ExpectNear(double x, double y, double z, const WorldPosition& expected, const WorldPosition& base)
{
    EXPECT_NEAR(x, expected.X, kMillimeter) << "base x " << base.X;
    EXPECT_NEAR(y, expected.Y, kMillimeter) << "base x " << base.X;
    EXPECT_NEAR(z, expected.Z, kMillimeter) << "base x " << base.X;
}

void ExpectPoseAt(const SceneViewCameraPose& pose, const WorldPosition& expected, const WorldPosition& base)
{
    ExpectNear(pose.Position.X, pose.Position.Y, pose.Position.Z, expected, base);
}

} // namespace

// The controller is zeroed storage, never constructed: the two calls read and write only its inline camera state.
TEST(SceneViewCameraPoseFarFromOrigin, ASetPoseKeepsItsPosition)
{
    alignas(SceneViewController) static std::byte s_Storage[sizeof(SceneViewController)] = {};
    SceneViewController& view = *reinterpret_cast<SceneViewController*>(s_Storage);
    for (const WorldPosition& base : kBases)
    {
        const WorldPosition position = At(base, kOffsetX, kOffsetY, kOffsetZ);
        view.SetCameraPose(PoseAt(position));
        ExpectPoseAt(view.GetCameraPose(), position, base);
    }
}

TEST(SceneViewCameraPoseFarFromOrigin, ACameraMoveKeepsItsPathAndEndsOnItsTarget)
{
    for (const WorldPosition& base : kBases)
    {
        const WorldPosition from = At(base, kOffsetX, kOffsetY, kOffsetZ);
        const WorldPosition to = At(base, 5.0371, 14.9, -3.0517);
        const WorldPosition middle{(from.X + to.X) * 0.5, (from.Y + to.Y) * 0.5, (from.Z + to.Z) * 0.5};
        ExpectPoseAt(Editor::InterpolateCameraPose(PoseAt(from), PoseAt(to), 0.5f), middle, base);
        ExpectPoseAt(Editor::InterpolateCameraPose(PoseAt(from), PoseAt(to), 1.0f), to, base);
    }
}

TEST(SceneViewCameraPoseFarFromOrigin, AFramedPoseIsTheExactOrbitPositionOfTheBoxCenter)
{
    for (const WorldPosition& base : kBases)
    {
        // A 2 m box whose corners and center are 32-bit values at both bases.
        const Mathematics::Vector3 center(static_cast<float>(base.X), 10.0f, static_cast<float>(base.Z));
        const Mathematics::Vector3 half(1.0f, 1.0f, 1.0f);
        const Mathematics::AABB bounds{center - half, center + half};
        const SceneViewCameraPose pose = Editor::ComputePerspectiveFramingPose(
            WorldPosition{}, bounds, PoseAt(At(base, kOffsetX, kOffsetY, kOffsetZ)), 60.0f, 16.0f / 9.0f, 0.1f);
        const WorldPosition exact = Editor::CameraRig::OrbitCameraPosition(
            WorldPosition{base.X, 10.0, base.Z}, pose.YawDeg, pose.PitchDeg, pose.Distance);
        ExpectPoseAt(pose, exact, base);
    }
}

TEST(SceneViewCameraPoseFarFromOrigin, ALookAtPoseStandsAtItsExactDistanceFromTheTarget)
{
    for (const WorldPosition& base : kBases)
    {
        const WorldPosition target = At(base, 0.5, 10.0, 0.25);
        SceneViewCameraPose pose{};
        ASSERT_TRUE(Editor::ComputeLookAtPose(target, Mathematics::Vector3(0.0f, -0.6f, 0.8f), 7.0f, pose));
        ExpectPoseAt(pose, At(target, 0.0, 0.6 * 7.0, -0.8 * 7.0), base);
    }
}

TEST(SceneViewCameraPoseFarFromOrigin, ABookmarkKeepsItsPositionThroughItsSavedText)
{
    for (const WorldPosition& base : kBases)
    {
        const WorldPosition position = At(base, kOffsetX, kOffsetY, kOffsetZ);
        const std::string saved = Editor::CameraPoseToBookmarkJson(PoseAt(position)).dump();
        SceneViewCameraPose loaded{};
        Editor::ReadBookmarkCameraPose(nlohmann::json::parse(saved), loaded);
        ExpectPoseAt(loaded, position, base);
    }
}

TEST(SceneViewCameraPoseFarFromOrigin, TheDebugPortReportsThePositionInDoubles)
{
    for (const WorldPosition& base : kBases)
    {
        const WorldPosition position = At(base, kOffsetX, kOffsetY, kOffsetZ);
        const nlohmann::json reported = nlohmann::json::parse(Editor::DescribeSceneViewPose(PoseAt(position)).dump());
        ExpectNear(reported["position"][0].get<double>(), reported["position"][1].get<double>(),
                   reported["position"][2].get<double>(), position, base);
    }
}

TEST(SceneViewCameraPoseFarFromOrigin, TheDebugPortSetsThePositionInDoubles)
{
    for (const WorldPosition& base : kBases)
    {
        const WorldPosition position = At(base, kOffsetX, kOffsetY, kOffsetZ);
        SceneViewCameraPose pose{};
        Editor::ReadSceneViewPoseParams(nlohmann::json{{"position", {position.X, position.Y, position.Z}}}, pose);
        ExpectPoseAt(pose, position, base);
    }
}
