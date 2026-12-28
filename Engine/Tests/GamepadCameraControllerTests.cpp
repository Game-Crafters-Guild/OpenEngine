// The gamepad fly camera: the first pad's sticks move and turn the camera entity.
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/Camera.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECSModules/Rendering/Systems/GamepadCameraControllerSystem.h"
#include "Input/GamepadCodes.h"
#include "Input/InputScriptApi.h"
#include "Input/InputSystem.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"

#include <gtest/gtest.h>

using namespace GameEngine;
using GameEngine::Engine::Renderer::GamepadCameraControllerSystem;
using GameEngine::Input::GamepadAxis;
using GameEngine::Mathematics::Quaternion;
using GameEngine::Mathematics::Vector3;

namespace
{

constexpr int kFirstPad = 0;
constexpr float kFrameSeconds = 0.1f;

// A camera at the origin that looks along +Z, and the first pad connected with one axis held.
class GamepadCameraControllerTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Camera = m_World.CreateEntity();
        const Components::Transform transform =
            Components::Transform::FromTRS(Mathematics::WorldPosition{}, Quaternion{}, Vector3{1.0f, 1.0f, 1.0f});
        m_World.AddComponentImmediate(m_Camera, transform);
        m_World.AddComponentImmediate(m_Camera, Components::WorldTransform{});
        m_World.AddComponentImmediate(m_Camera, Components::Camera{});
    }

    void HoldAxisForOneFrame(GamepadAxis axis, float value)
    {
        float axes[Input::kGamepadAxisCount] = {};
        axes[static_cast<int>(axis)] = value;
        m_Input.OnGamepadState(kFirstPad, axes, Input::kGamepadAxisCount, /*connected=*/true);
        m_System.Update(m_World, kFrameSeconds);
    }

    const Components::Transform& CameraTransform() { return *m_World.GetComponent<Components::Transform>(m_Camera); }

    Input::InputSystem m_Input;
    GamepadCameraControllerSystem m_System{&m_Input};
    ECS::World m_World;
    ECS::EntityHandle m_Camera;
};

TEST_F(GamepadCameraControllerTests, LeftStickPushedUpMovesTheCameraForward)
{
    HoldAxisForOneFrame(GamepadAxis::LeftY, 1.0f);

    const Mathematics::WorldPosition position = CameraTransform().GetPosition();
    EXPECT_GT(position.Z, 0.0);
    EXPECT_DOUBLE_EQ(position.X, 0.0);
    EXPECT_DOUBLE_EQ(position.Y, 0.0);
}

// The fly camera's look is direct: a right stick pushed up tilts the view up.
TEST_F(GamepadCameraControllerTests, RightStickPushedUpTiltsTheViewUp)
{
    HoldAxisForOneFrame(GamepadAxis::RightY, 1.0f);

    const Vector3 forward = CameraTransform().GetRotation().Rotate(Vector3{0.0f, 0.0f, 1.0f});
    EXPECT_GT(forward.y, 0.0f);
    EXPECT_NEAR(forward.x, 0.0f, 1e-6f);
}

// A timeline turns the camera between two touches of the stick. The pad goes on from there and does not turn it back.
TEST_F(GamepadCameraControllerTests, ThePadStartsFromTheRotationThatTheCameraHas)
{
    HoldAxisForOneFrame(GamepadAxis::LeftY, 1.0f);
    const ECS::EntityHandle camera = m_Camera;
    *m_World.GetComponentForWrite<Components::Transform>(camera) = Components::Transform::FromTRS(
        Mathematics::WorldPosition{}, Quaternion::FromAxisAngle(Vector3{0.0f, 1.0f, 0.0f}, Mathematics::ToRadians(90.0f)),
        Vector3{1.0f, 1.0f, 1.0f});
    HoldAxisForOneFrame(GamepadAxis::LeftY, 1.0f);
    EXPECT_GT(CameraTransform().GetPosition().X, 0.0);
    EXPECT_NEAR(CameraTransform().GetPosition().Z, 0.0, 1e-5);
}

// The pad moves the camera that draws, which is the first in the Hierarchy. When that one is switched off, the pad
// goes on with the next one from the rotation that it has.
TEST_F(GamepadCameraControllerTests, ThePadMovesTheCameraThatDraws)
{
    const Quaternion quarterTurn =
        Quaternion::FromAxisAngle(Vector3{0.0f, 1.0f, 0.0f}, Mathematics::ToRadians(90.0f));
    const ECS::EntityHandle drawn = m_World.CreateEntity();
    m_World.AddComponentImmediate(drawn, Components::MakeName("Drawn"));
    m_World.AddComponentImmediate(
        drawn, Components::Transform::FromTRS(Mathematics::WorldPosition{}, quarterTurn, Vector3{1.0f, 1.0f, 1.0f}));
    m_World.AddComponentImmediate(drawn, Components::WorldTransform{});
    m_World.AddComponentImmediate(drawn, Components::Camera{});
    m_World.AddComponentImmediate(drawn, Components::HierarchyOrder{-1});

    HoldAxisForOneFrame(GamepadAxis::LeftY, 1.0f);
    const Mathematics::WorldPosition moved = m_World.GetComponent<Components::Transform>(drawn)->GetPosition();
    EXPECT_GT(moved.X, 0.0) << "the camera that draws looks along +X";
    EXPECT_NEAR(moved.Z, 0.0, 1e-5);
    EXPECT_EQ(CameraTransform().GetPosition(), Mathematics::WorldPosition{}) << "the other camera stays";

    ASSERT_TRUE(m_World.SetComponentEnabledImmediate(drawn, ECS::GetComponentTypeId<Components::Camera>(), false));
    HoldAxisForOneFrame(GamepadAxis::LeftY, 1.0f);
    EXPECT_GT(CameraTransform().GetPosition().Z, 0.0) << "the next camera goes along its own +Z";
    EXPECT_NEAR(CameraTransform().GetPosition().X, 0.0, 1e-5);
}

} // namespace
