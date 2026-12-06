// GameCamera.ScreenPointToRay: the ray under a point of the play surface for the world's active camera,
// with the camera's aspect ratio preset and its black bars, in the units each host gives the pointer.

#include "Components/Rendering/Camera.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/ECS.h"
#include "ECS/ECSTemplates.h"
#include "Engine/Rendering/Camera.h"
#include "Engine/Rendering/CameraAspectRatio.h"
#include "Input/InputSystem.h"
#include "Rendering/GameCameraScriptApi.h"

#include <gtest/gtest.h>

#include <cmath>
#include <limits>

namespace
{

using GameEngine::Components::Camera;
using GameEngine::Components::Transform;
using GameEngine::Engine::Renderer::CameraAspectPreset;
using GameEngine::Mathematics::Quaternion;
using GameEngine::Mathematics::Vector2;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::Vector4;
using GameEngine::Mathematics::WorldPosition;
using GameEngine::Rendering::Script::ScreenPointToRay;
using GameEngine::Rendering::Script::WorldRay;

constexpr float kDirectionTolerance = 1e-5f;
constexpr double kOriginTolerance = 1e-4;

class GameCameraRayTest : public ::testing::Test
{
  protected:
    void SetUp() override { GameEngine::EngineCore::GetInstance().SetRuntimeInput(&m_Input); }
    void TearDown() override { GameEngine::EngineCore::GetInstance().SetRuntimeInput(nullptr); }

    // A camera at (3, 2, -8), turned 30 degrees about +Y and tilted 10 degrees down.
    GameEngine::ECS::EntityHandle AddCamera(const Camera& camera)
    {
        const Quaternion turn = Quaternion::FromAxisAngle(Vector3(0.0f, 1.0f, 0.0f), 0.5235988f) *
                                Quaternion::FromAxisAngle(Vector3(1.0f, 0.0f, 0.0f), 0.1745329f);
        const Transform pose = Transform::FromTRS(WorldPosition{3.0, 2.0, -8.0}, turn, Vector3(1.0f, 1.0f, 1.0f));
        return m_World.CreateHandle(camera, pose);
    }

    // The ray through `point`, given the surface the host publishes beside the pointer: its size in the
    // pointer's units and the pixels it draws per unit (1 for the Player on Windows).
    bool RayAt(Vector2 surface, Vector2 point, WorldRay& ray, float pixelsPerUnit = 1.0f)
    {
        m_Input.SetPlaySurface(surface, pixelsPerUnit);
        return ScreenPointToRay(m_World, point, ray);
    }

    GameEngine::Input::InputSystem m_Input;
    GameEngine::ECS::World m_World;
};

void ExpectSameRay(const WorldRay& actual, const WorldRay& expected, const char* what)
{
    EXPECT_NEAR(actual.origin.X, expected.origin.X, kOriginTolerance) << what;
    EXPECT_NEAR(actual.origin.Y, expected.origin.Y, kOriginTolerance) << what;
    EXPECT_NEAR(actual.origin.Z, expected.origin.Z, kOriginTolerance) << what;
    EXPECT_NEAR(actual.direction.x, expected.direction.x, kDirectionTolerance) << what;
    EXPECT_NEAR(actual.direction.y, expected.direction.y, kDirectionTolerance) << what;
    EXPECT_NEAR(actual.direction.z, expected.direction.z, kDirectionTolerance) << what;
}

Camera WithPreset(CameraAspectPreset preset)
{
    Camera camera{};
    camera.AspectPreset = static_cast<GameEngine::uint32>(preset);
    return camera;
}

} // namespace

TEST_F(GameCameraRayTest, TheSurfaceCenterLooksAlongTheCameraForwardFromItsNearPlane)
{
    Camera camera{};
    camera.NearZ = 0.5f;
    const GameEngine::ECS::EntityHandle entity = AddCamera(camera);
    const Vector3 forward = m_World.GetComponent<Transform>(entity)->GetRotation().Rotate(Vector3(0.0f, 0.0f, 1.0f));

    WorldRay ray;
    ASSERT_TRUE(RayAt(Vector2(1600.0f, 900.0f), Vector2(800.0f, 450.0f), ray));
    EXPECT_NEAR(ray.direction.x, forward.x, kDirectionTolerance);
    EXPECT_NEAR(ray.direction.y, forward.y, kDirectionTolerance);
    EXPECT_NEAR(ray.direction.z, forward.z, kDirectionTolerance);
    EXPECT_NEAR(ray.origin.X, 3.0 + 0.5 * forward.x, kOriginTolerance);
    EXPECT_NEAR(ray.origin.Y, 2.0 + 0.5 * forward.y, kOriginTolerance);
    EXPECT_NEAR(ray.origin.Z, -8.0 + 0.5 * forward.z, kOriginTolerance);
}

TEST_F(GameCameraRayTest, APointProjectedByTheCameraLiesOnTheRayThroughIt)
{
    for (const bool perspective : {true, false})
    {
        Camera camera{};
        camera.Perspective = perspective;
        const GameEngine::ECS::EntityHandle entity = AddCamera(camera);
        const auto active = GameEngine::Engine::Renderer::FindActiveCamera(m_World);
        ASSERT_TRUE(active.has_value());
        const Vector2 surface(1600.0f, 900.0f);
        const Vector3 world(5.0f, 1.0f, 12.0f);
        const Vector4 clip = active->ComputeViewProjectionMatrix(surface.x / surface.y).Transform(Vector4(world, 1.0f));
        const Vector2 pixel((clip.x / clip.w + 1.0f) * 0.5f * surface.x, (1.0f - clip.y / clip.w) * 0.5f * surface.y);

        WorldRay ray;
        ASSERT_TRUE(RayAt(surface, pixel, ray));
        // The distance from the point to the ray, within 1 mm at about 22 m.
        const Vector3 toPoint = world - Vector3(static_cast<float>(ray.origin.X), static_cast<float>(ray.origin.Y),
                                                static_cast<float>(ray.origin.Z));
        const float along = Vector3::Dot(toPoint, ray.direction);
        EXPECT_GT(along, 0.0f) << "perspective " << perspective;
        EXPECT_LT((toPoint - ray.direction * along).Length(), 1e-3f) << "perspective " << perspective;
        m_World.DestroyEntityImmediate(entity);
    }
}

TEST_F(GameCameraRayTest, BlackBarsGiveNoRayAndThePictureKeepsItsRays)
{
    AddCamera(WithPreset(CameraAspectPreset::Ratio16x9));
    WorldRay unboxedCenter;
    WorldRay unboxedTopLeft;
    ASSERT_TRUE(RayAt(Vector2(1600.0f, 900.0f), Vector2(800.0f, 450.0f), unboxedCenter));
    ASSERT_TRUE(RayAt(Vector2(1600.0f, 900.0f), Vector2(0.0f, 0.0f), unboxedTopLeft));

    // A wider surface: bars at the sides, the 1600 x 900 picture from x = 400.
    WorldRay ray;
    ASSERT_TRUE(RayAt(Vector2(2400.0f, 900.0f), Vector2(1200.0f, 450.0f), ray));
    ExpectSameRay(ray, unboxedCenter, "wider, center");
    ASSERT_TRUE(RayAt(Vector2(2400.0f, 900.0f), Vector2(400.0f, 0.0f), ray));
    ExpectSameRay(ray, unboxedTopLeft, "wider, top-left of the picture");
    EXPECT_FALSE(RayAt(Vector2(2400.0f, 900.0f), Vector2(399.0f, 450.0f), ray)) << "left bar";
    EXPECT_FALSE(RayAt(Vector2(2400.0f, 900.0f), Vector2(2001.0f, 450.0f), ray)) << "right bar";

    // A taller surface: bars at the top and the bottom, the picture from y = 150.
    ASSERT_TRUE(RayAt(Vector2(1600.0f, 1200.0f), Vector2(800.0f, 600.0f), ray));
    ExpectSameRay(ray, unboxedCenter, "taller, center");
    ASSERT_TRUE(RayAt(Vector2(1600.0f, 1200.0f), Vector2(0.0f, 150.0f), ray));
    ExpectSameRay(ray, unboxedTopLeft, "taller, top-left of the picture");
    EXPECT_FALSE(RayAt(Vector2(1600.0f, 1200.0f), Vector2(800.0f, 149.0f), ray)) << "top bar";
    EXPECT_FALSE(RayAt(Vector2(1600.0f, 1200.0f), Vector2(800.0f, 1051.0f), ray)) << "bottom bar";
}

TEST_F(GameCameraRayTest, TheDrawnEdgePixelsGiveRaysAndTheBarsGiveNone)
{
    AddCamera(WithPreset(CameraAspectPreset::Ratio16x9));
    WorldRay ray;
    EXPECT_TRUE(RayAt(Vector2(1600.0f, 600.0f), Vector2(266.0f, 300.0f), ray)) << "first drawn column";
    EXPECT_TRUE(RayAt(Vector2(1600.0f, 600.0f), Vector2(1332.0f, 300.0f), ray)) << "last drawn column";
    EXPECT_FALSE(RayAt(Vector2(1600.0f, 600.0f), Vector2(1333.0f, 300.0f), ray)) << "first bar column";
    EXPECT_FALSE(RayAt(Vector2(1600.0f, 600.0f), Vector2(265.0f, 300.0f), ray)) << "last bar column";
}

TEST_F(GameCameraRayTest, OnePixelGivesOneRayWhateverTheUnitOfThePointer)
{
    AddCamera(WithPreset(CameraAspectPreset::Ratio16x9));
    // One 2400 x 900 pixel surface and its pixel (1500, 300), given once in pixels (the Player on
    // Windows) and once in units of 1.5 pixels (the editor at a UI scale of 1.5).
    constexpr float kUiScale = 1.5f;
    WorldRay inPixels;
    WorldRay inUiUnits;
    ASSERT_TRUE(RayAt(Vector2(2400.0f, 900.0f), Vector2(1500.0f, 300.0f), inPixels));
    ASSERT_TRUE(RayAt(Vector2(2400.0f / kUiScale, 900.0f / kUiScale), Vector2(1500.0f / kUiScale, 300.0f / kUiScale),
                      inUiUnits, kUiScale));
    ExpectSameRay(inUiUnits, inPixels, "UI units against pixels");
}

TEST_F(GameCameraRayTest, NoCameraNoSurfaceAndAPixelPerfectCameraGiveNoRay)
{
    WorldRay ray;
    EXPECT_FALSE(RayAt(Vector2(1600.0f, 900.0f), Vector2(800.0f, 450.0f), ray)) << "no camera";

    const GameEngine::ECS::EntityHandle plain = AddCamera(Camera{});
    EXPECT_FALSE(RayAt(Vector2(0.0f, 0.0f), Vector2(0.0f, 0.0f), ray)) << "before the host's first frame";
    EXPECT_FALSE(RayAt(Vector2(1600.0f, 900.0f), Vector2(1601.0f, 450.0f), ray)) << "outside the surface";
    m_World.DestroyEntityImmediate(plain);

    Camera pixelPerfect{};
    pixelPerfect.Perspective = false;
    pixelPerfect.PixelPerfect = true;
    AddCamera(pixelPerfect);
    EXPECT_FALSE(RayAt(Vector2(1600.0f, 900.0f), Vector2(800.0f, 450.0f), ray)) << "pixel-perfect";
}

// A script can pass any position, such as one divided by a surface of no size.
TEST_F(GameCameraRayTest, APointThatIsNotFiniteOrFarOffTheSurfaceGivesNoRay)
{
    AddCamera(Camera{});
    WorldRay ray;
    const float notANumber = std::numeric_limits<float>::quiet_NaN();
    EXPECT_FALSE(RayAt(Vector2(1600.0f, 900.0f), Vector2(notANumber, 450.0f), ray)) << "not finite";
    EXPECT_FALSE(RayAt(Vector2(1600.0f, 900.0f), Vector2(800.0f, notANumber), ray)) << "not finite";
    EXPECT_FALSE(RayAt(Vector2(1600.0f, 900.0f), Vector2(1.0e30f, 450.0f), ray)) << "1e30";
}

TEST_F(GameCameraRayTest, TheRayStartsAtTheNearPlaneOfACameraFarFromTheWorldOrigin)
{
    // At 10,000 km a float holds a position only to 1 m, so the quarter meter of this eye stays in double.
    const WorldPosition eye{1.0e7 + 0.25, 2.0, -1.0e7 - 0.25};
    Camera camera{};
    camera.NearZ = 0.5f;
    m_World.CreateHandle(camera, Transform::FromTRS(eye, Quaternion::Identity(), Vector3(1.0f, 1.0f, 1.0f)));

    WorldRay ray;
    ASSERT_TRUE(RayAt(Vector2(1600.0f, 900.0f), Vector2(800.0f, 450.0f), ray));
    EXPECT_NEAR(ray.origin.X, eye.X, kOriginTolerance);
    EXPECT_NEAR(ray.origin.Y, eye.Y, kOriginTolerance);
    EXPECT_NEAR(ray.origin.Z, eye.Z + 0.5, kOriginTolerance);
}
