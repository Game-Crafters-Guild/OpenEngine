#include <gtest/gtest.h>

#include <cmath>
#include <cstring>

#include "SceneView/SceneViewEvents.h"
#include "SceneView/SceneViewProjection.h"

#include "Mathematics/Ray.h"
#include "Mathematics/Vector2.h"
#include "Mathematics/Vector3.h"

using GameEngine::Editor::SceneTools::ProjectWorldToView;
using GameEngine::Editor::SceneTools::ScenePointerEvent;

using GameEngine::Mathematics::Vector2;
using GameEngine::Mathematics::Vector3;

namespace
{

// Projects a 32-bit world point; the views of this file have their anchor at the world origin.
bool ProjectPoint(const ScenePointerEvent& view, const Vector3& world, Vector2& outPixel)
{
    return ProjectWorldToView(view, GameEngine::Mathematics::WorldPosition::FromVector3(world), outPixel);
}

constexpr float kPixelEpsilon = 1.0e-3f;
constexpr float kPi = 3.14159265358979323846f;
constexpr float kViewWidth = 1600.0f;
constexpr float kViewHeight = 900.0f;

// The camera state SceneTools::PopulateScenePointerEvent writes, with the anchor at the world origin:
// forward from yaw and pitch, right = up x forward, up = forward x right.
ScenePointerEvent MakeView(const Vector3& position, float yawDeg, float pitchDeg)
{
    const float yawR = yawDeg * kPi / 180.0f;
    const float pitR = pitchDeg * kPi / 180.0f;

    ScenePointerEvent view{};
    view.viewW = kViewWidth;
    view.viewH = kViewHeight;
    view.CameraOffset = position;
    view.CameraForward = Vector3(std::cos(pitR) * std::cos(yawR),
                                 std::sin(pitR),
                                 std::cos(pitR) * std::sin(yawR)).NormalizeOrZero();
    view.CameraRight = Vector3::Cross(Vector3(0.0f, 1.0f, 0.0f), view.CameraForward).NormalizeOrZero();
    view.CameraUp = Vector3::Cross(view.CameraForward, view.CameraRight).NormalizeOrZero();
    return view;
}

ScenePointerEvent MakePerspectiveView(const Vector3& position, float yawDeg, float pitchDeg, float fovYDeg)
{
    ScenePointerEvent view = MakeView(position, yawDeg, pitchDeg);
    view.TanHalfFovY = std::tan(fovYDeg * kPi / 360.0f);
    return view;
}

} // namespace

// Yaw 90 looks down +Z with +X to the right: the forward axis lands on the
// view center and the frustum's top-right edge ray on the top-right corner.
TEST(SceneViewProjectionTests, PerspectiveMapsFrustumEdgesToViewCorners)
{
    const ScenePointerEvent view = MakePerspectiveView(Vector3(0.0f, 0.0f, 0.0f), 90.0f, 0.0f, 60.0f);
    const float depth = 25.0f;
    const float tanHalfX = view.TanHalfFovY * kViewWidth / kViewHeight;

    Vector2 center;
    ASSERT_TRUE(ProjectPoint(view, Vector3(0.0f, 0.0f, depth), center));
    EXPECT_NEAR(center.x, kViewWidth * 0.5f, kPixelEpsilon);
    EXPECT_NEAR(center.y, kViewHeight * 0.5f, kPixelEpsilon);

    Vector2 topRight;
    ASSERT_TRUE(ProjectPoint(view, Vector3(tanHalfX * depth, view.TanHalfFovY * depth, depth), topRight));
    EXPECT_NEAR(topRight.x, kViewWidth, kPixelEpsilon);
    EXPECT_NEAR(topRight.y, 0.0f, kPixelEpsilon);
}

// A pixel unprojected along its view ray, at any depth, projects back onto
// itself under a camera that is translated, yawed and pitched.
TEST(SceneViewProjectionTests, PerspectiveRoundTripsAnUnprojectedPixel)
{
    const ScenePointerEvent view = MakePerspectiveView(Vector3(120.0f, 35.0f, -40.0f), 33.0f, -27.0f, 75.0f);
    const float tanHalfX = view.TanHalfFovY * kViewWidth / kViewHeight;
    const float pixelX = 311.0f;
    const float pixelY = 702.0f;
    const float ndcX = 2.0f * pixelX / kViewWidth - 1.0f;
    const float ndcY = 1.0f - 2.0f * pixelY / kViewHeight;

    for (const float depth : {0.5f, 12.0f, 400.0f})
    {
        const Vector3 world = view.CameraOffset + view.CameraRight * (ndcX * tanHalfX * depth) +
                              view.CameraUp * (ndcY * view.TanHalfFovY * depth) + view.CameraForward * depth;
        Vector2 pixel;
        ASSERT_TRUE(ProjectPoint(view, world, pixel)) << "depth " << depth;
        EXPECT_NEAR(pixel.x, pixelX, 0.01f) << "depth " << depth;
        EXPECT_NEAR(pixel.y, pixelY, 0.01f) << "depth " << depth;
    }
}

// A point behind a perspective camera, or nearer than 1 cm, does not project
// and leaves the output untouched.
TEST(SceneViewProjectionTests, PerspectiveRefusesPointsBehindOrAtTheCamera)
{
    const ScenePointerEvent view = MakePerspectiveView(Vector3(0.0f, 0.0f, 0.0f), 90.0f, 0.0f, 60.0f);
    Vector2 pixel(-7.0f, -7.0f);

    EXPECT_FALSE(ProjectPoint(view, Vector3(0.0f, 0.0f, -5.0f), pixel));
    EXPECT_FALSE(ProjectPoint(view, Vector3(0.0f, 0.0f, 0.005f), pixel));
    EXPECT_EQ(pixel.x, -7.0f);
    EXPECT_EQ(pixel.y, -7.0f);
    EXPECT_TRUE(ProjectPoint(view, Vector3(0.0f, 0.0f, 0.02f), pixel));
}

// Orthographic: orthoHeight is the full vertical extent, the depth along the
// view is ignored (a point behind the camera plane still projects), and a
// non-positive height refuses.
TEST(SceneViewProjectionTests, OrthographicMapsTheExtentToTheViewEdges)
{
    ScenePointerEvent view = MakeView(Vector3(0.0f, 0.0f, 0.0f), 90.0f, 0.0f);
    view.OrthoHeight = 10.0f;
    const float halfW = 5.0f * kViewWidth / kViewHeight;

    for (const float depth : {-3.0f, 50.0f})
    {
        Vector2 bottomLeft;
        ASSERT_TRUE(ProjectPoint(view, Vector3(-halfW, -5.0f, depth), bottomLeft));
        EXPECT_NEAR(bottomLeft.x, 0.0f, kPixelEpsilon);
        EXPECT_NEAR(bottomLeft.y, kViewHeight, kPixelEpsilon);
    }

    view.OrthoHeight = 0.0f;
    Vector2 pixel;
    EXPECT_FALSE(ProjectPoint(view, Vector3(0.0f, 0.0f, 10.0f), pixel));
}

TEST(SceneViewProjectionTests, ViewWithoutAreaRefuses)
{
    ScenePointerEvent view = MakePerspectiveView(Vector3(0.0f, 0.0f, 0.0f), 90.0f, 0.0f, 60.0f);
    view.viewH = 0.0f;
    Vector2 pixel;
    EXPECT_FALSE(ProjectPoint(view, Vector3(0.0f, 0.0f, 10.0f), pixel));
}

// The pointer ray through the view center 300 km out starts at the exact eye, within 1 micrometer on each axis.
// Its 32-bit form is an offset from the eye's sector origin.
TEST(SceneViewProjectionTests, AFarPointerRayStartsAtTheExactEye)
{
    using namespace GameEngine::Editor::SceneTools;
    ScenePointerCamera camera;
    camera.Eye = GameEngine::Mathematics::WorldPosition{300000.013, 2.007, 299995.011};
    camera.YawDeg = 90.0f;
    camera.FieldOfViewDeg = 60.0f;
    ScenePointerEvent event{};
    event.viewX = 400.0f;
    event.viewY = 300.0f;
    event.viewW = 800.0f;
    event.viewH = 600.0f;
    PopulateScenePointerEvent(camera, PointerAnchorOf(camera.Eye), event);

    EXPECT_NEAR(event.Ray.Origin.X, camera.Eye.X, 1.0e-6);
    EXPECT_NEAR(event.Ray.Origin.Y, camera.Eye.Y, 1.0e-6);
    EXPECT_NEAR(event.Ray.Origin.Z, camera.Eye.Z, 1.0e-6);
    const GameEngine::Mathematics::WorldPosition anchorOrigin = event.Anchor + event.AnchorRay.origin;
    EXPECT_NEAR(anchorOrigin.X, camera.Eye.X, 1.0e-5);
    EXPECT_NEAR(anchorOrigin.Y, camera.Eye.Y, 1.0e-5);
    EXPECT_NEAR(anchorOrigin.Z, camera.Eye.Z, 1.0e-5);
}

// With the eye in sector (0,0,0) the anchor is the world origin: the 32-bit ray and the camera offset have the
// bits of the eye rounded to 32 bits, the pointer ray of the world-origin frame.
TEST(SceneViewProjectionTests, ANearPointerRayKeepsTheWorldOriginBits)
{
    using namespace GameEngine::Editor::SceneTools;
    ScenePointerCamera camera;
    camera.Eye = GameEngine::Mathematics::WorldPosition{10.301, 2.007, 5.299};
    camera.YawDeg = 33.0f;
    camera.PitchDeg = -21.0f;
    ScenePointerEvent event{};
    event.viewX = 170.0f;
    event.viewY = 420.0f;
    event.viewW = 800.0f;
    event.viewH = 600.0f;
    const GameEngine::Mathematics::WorldPosition anchor = PointerAnchorOf(camera.Eye);
    PopulateScenePointerEvent(camera, anchor, event);

    EXPECT_EQ(anchor, GameEngine::Mathematics::WorldPosition{});
    const Vector3 eye32 = camera.Eye - GameEngine::Mathematics::WorldPosition{};
    EXPECT_EQ(std::memcmp(&event.AnchorRay.origin, &eye32, sizeof(Vector3)), 0);
    EXPECT_EQ(std::memcmp(&event.CameraOffset, &eye32, sizeof(Vector3)), 0);
    // The direction of the world-origin frame's pointer ray, in that ray's own order of operations.
    const float yawR = camera.YawDeg * 3.1415926535f / 180.0f;
    const float pitR = camera.PitchDeg * 3.1415926535f / 180.0f;
    const Vector3 forward =
        Vector3(std::cos(pitR) * std::cos(yawR), std::sin(pitR), std::cos(pitR) * std::sin(yawR)).NormalizeOrZero();
    const Vector3 right = Vector3::Cross(Vector3(0.0f, 1.0f, 0.0f), forward).NormalizeOrZero();
    const Vector3 up = Vector3::Cross(forward, right).NormalizeOrZero();
    const float ndcX = (2.0f * event.viewX) / event.viewW - 1.0f;
    const float ndcY = 1.0f - (2.0f * event.viewY) / event.viewH;
    const float tanHalfFovY = std::tan(camera.FieldOfViewDeg * 3.1415926535f / 360.0f);
    const float tanHalfFovX = tanHalfFovY * (event.viewW / event.viewH);
    const Vector3 dirCamera = Vector3(ndcX * tanHalfFovX, ndcY * tanHalfFovY, 1.0f).NormalizeOrZero();
    const Vector3 direction = (right * dirCamera.x + up * dirCamera.y + forward * dirCamera.z).NormalizeOrZero();
    EXPECT_EQ(std::memcmp(&event.AnchorRay.direction, &direction, sizeof(Vector3)), 0);
}

namespace
{

GameEngine::Editor::SceneTools::ScenePointerEvent PointerOf(GameEngine::Editor::SceneTools::PointerButton button,
                                                            GameEngine::Editor::SceneTools::PointerPhase phase)
{
    GameEngine::Editor::SceneTools::ScenePointerEvent event{};
    event.button = button;
    event.phase = phase;
    return event;
}

// Eyes on the two sides of the edge between sectors 0 and 1 on x, at 512 m.
const GameEngine::Mathematics::WorldPosition kEyeInSectorZero{511.9, 2.0, 0.0};
const GameEngine::Mathematics::WorldPosition kEyeInSectorOne{512.1, 2.0, 0.0};
const GameEngine::Mathematics::WorldPosition kSectorOneOrigin{1024.0, 0.0, 0.0};

} // namespace

// A press holds its anchor while the eye moves into the next sector, up to and with its release.
TEST(SceneViewProjectionTests, APressHoldsItsAnchorWhileTheEyeCrossesASectorEdge)
{
    using namespace GameEngine::Editor::SceneTools;
    ScenePointerAnchorHold hold;
    EXPECT_EQ(HoldPointerAnchor(hold, PointerOf(PointerButton::Left, PointerPhase::Down), kEyeInSectorZero),
              GameEngine::Mathematics::WorldPosition{});
    EXPECT_EQ(HoldPointerAnchor(hold, PointerOf(PointerButton::Left, PointerPhase::Move), kEyeInSectorOne),
              GameEngine::Mathematics::WorldPosition{});
    EXPECT_EQ(HoldPointerAnchor(hold, PointerOf(PointerButton::Left, PointerPhase::Up), kEyeInSectorOne),
              GameEngine::Mathematics::WorldPosition{});
}

// The release of the held button ends the hold: the next event takes the anchor of the eye.
TEST(SceneViewProjectionTests, TheReleaseOfTheHeldButtonEndsTheHold)
{
    using namespace GameEngine::Editor::SceneTools;
    ScenePointerAnchorHold hold;
    HoldPointerAnchor(hold, PointerOf(PointerButton::Left, PointerPhase::Down), kEyeInSectorZero);
    HoldPointerAnchor(hold, PointerOf(PointerButton::Left, PointerPhase::Up), kEyeInSectorOne);
    EXPECT_EQ(HoldPointerAnchor(hold, PointerOf(PointerButton::None, PointerPhase::Move), kEyeInSectorOne),
              kSectorOneOrigin);
    EXPECT_EQ(HeldPointerAnchor(hold, kEyeInSectorOne), kSectorOneOrigin);
}

// A press and a release of a second button during a hold leave the hold of the first button.
TEST(SceneViewProjectionTests, ASecondButtonDuringAHoldLeavesIt)
{
    using namespace GameEngine::Editor::SceneTools;
    ScenePointerAnchorHold hold;
    HoldPointerAnchor(hold, PointerOf(PointerButton::Left, PointerPhase::Down), kEyeInSectorZero);
    EXPECT_EQ(HoldPointerAnchor(hold, PointerOf(PointerButton::Right, PointerPhase::Down), kEyeInSectorOne),
              GameEngine::Mathematics::WorldPosition{});
    EXPECT_EQ(HoldPointerAnchor(hold, PointerOf(PointerButton::Right, PointerPhase::Up), kEyeInSectorOne),
              GameEngine::Mathematics::WorldPosition{});
    EXPECT_EQ(HeldPointerAnchor(hold, kEyeInSectorOne), GameEngine::Mathematics::WorldPosition{});
}

// A second press of the held button means its release was lost: the press takes the anchor of the eye.
TEST(SceneViewProjectionTests, APressAfterALostReleaseTakesANewAnchor)
{
    using namespace GameEngine::Editor::SceneTools;
    ScenePointerAnchorHold hold;
    HoldPointerAnchor(hold, PointerOf(PointerButton::Left, PointerPhase::Down), kEyeInSectorZero);
    EXPECT_EQ(HoldPointerAnchor(hold, PointerOf(PointerButton::Left, PointerPhase::Down), kEyeInSectorOne),
              kSectorOneOrigin);
}

namespace
{

// A perspective pointer event through the pixel (170, 420) of an 800 by 600 view, for the eye `eye`.
GameEngine::Editor::SceneTools::ScenePointerEvent OffCenterPointerAt(const GameEngine::Mathematics::WorldPosition& eye)
{
    using namespace GameEngine::Editor::SceneTools;
    ScenePointerCamera camera;
    camera.Eye = eye;
    camera.YawDeg = 90.0f;
    camera.PitchDeg = -21.0f;
    ScenePointerEvent event{};
    event.viewX = 170.0f;
    event.viewY = 420.0f;
    event.viewW = 800.0f;
    event.viewH = 600.0f;
    PopulateScenePointerEvent(camera, PointerAnchorOf(camera.Eye), event);
    return event;
}

} // namespace

// The point under the pointer on the view plane 5 m in front of an eye 300 km out is the exact hit of the exact
// ray, within 1 mm on each axis.
TEST(SceneViewProjectionTests, AFarPointerMeetsTheViewPlaneAtTheExactHit)
{
    using namespace GameEngine::Editor::SceneTools;
    const ScenePointerEvent event =
        OffCenterPointerAt(GameEngine::Mathematics::WorldPosition{300000.013, 2.007, 299995.011});
    constexpr float kDistance = 5.0f;

    const GameEngine::Mathematics::WorldPosition point = PointerOnViewPlane(event, kDistance);

    const Vector3 direction = event.Ray.Direction;
    const Vector3 forward = event.CameraForward;
    const double alongForward = static_cast<double>(direction.x) * forward.x +
                                static_cast<double>(direction.y) * forward.y +
                                static_cast<double>(direction.z) * forward.z;
    const double t = kDistance / alongForward;
    EXPECT_NEAR(point.X, event.Ray.Origin.X + direction.x * t, 1.0e-3);
    EXPECT_NEAR(point.Y, event.Ray.Origin.Y + direction.y * t, 1.0e-3);
    EXPECT_NEAR(point.Z, event.Ray.Origin.Z + direction.z * t, 1.0e-3);
}

// With the eye in sector (0,0,0) the view-plane point has the bits of the plane hit of the world-origin frame.
TEST(SceneViewProjectionTests, ANearPointerMeetsTheViewPlaneWithTheWorldOriginBits)
{
    using namespace GameEngine::Editor::SceneTools;
    const ScenePointerEvent event = OffCenterPointerAt(GameEngine::Mathematics::WorldPosition{10.301, 2.007, 5.299});
    constexpr float kDistance = 5.0f;

    const GameEngine::Mathematics::WorldPosition point = PointerOnViewPlane(event, kDistance);

    const GameEngine::Mathematics::Ray3D worldOriginRay = WorldOriginRay(event);
    const Vector3 eye32 = (event.Anchor + event.CameraOffset) - GameEngine::Mathematics::WorldPosition{};
    float t = 0.0f;
    Vector3 hit;
    ASSERT_TRUE(GameEngine::Mathematics::IntersectRayPlane(worldOriginRay, eye32 + event.CameraForward * kDistance,
                                                           event.CameraForward, t, hit));
    EXPECT_EQ(point, GameEngine::Mathematics::WorldPosition::FromVector3(hit));
}
