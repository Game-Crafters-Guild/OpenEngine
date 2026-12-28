// The probe that a frame selects and the DDGI volume stand at the poses that the frame draws. Each test runs the frame
// of the engine's own rendering loop (EngineCore::StepRenderingLoop), which selects the probe and captures nothing.

#include "HeldAssetImportFixture.h"

#include "Components/Hierarchy.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/DDGIVolume.h"
#include "Components/Rendering/ReflectionProbe.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "Engine/Rendering/DDGIProbeFeature.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/SceneReflectionProbeEnvironmentSource.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "NativeScripting/UserSystemRegistry.h"
#include "TestUserSystem.h"

#include <gtest/gtest.h>

#include <optional>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;
using Components::Parent;
using Components::Transform;
using Components::WorldTransform;
using Mathematics::Vector3;
using Mathematics::WorldPosition;
namespace ns = GameEngine::NativeScripting;

namespace
{

// 30 m/s at 60 steps a second.
constexpr float64 kStepMeters = 0.5;
// A frame that ends between two steps draws the vehicle between their poses, and only the late hierarchy pass places
// its children there. With whole steps the first pass gives the same place.
constexpr float64 kStepsPerFrame = 1.25;
// The size of the probe's and the volume's box.
constexpr float kBoxSize = 8.0f;

// Moves its entity along X in each simulation step, as a game moves a vehicle.
struct Carrier final : ns::IUserSystem
{
    ECS::EntityHandle Vehicle;
    void OnStart(ECS::World&) override {}
    void OnUpdate(ECS::World&, float) override {}
    void OnDestroy(ECS::World&) override {}
    void OnFixedUpdate(ECS::World& world, float) override
    {
        world.GetComponentForWrite<Transform>(Vehicle)->Position.X += kStepMeters;
    }
};

class DrawnPoseReadersTest : public Testing::HeldAssetImportFixture
{
  protected:
    void SetUp() override
    {
        Testing::HeldAssetImportFixture::SetUp();
        if (IsSkipped() || HasFatalFailure())
            return;
        m_World = EnableRenderingLoop();
        ASSERT_NE(m_World, nullptr);
    }

    void TearDown() override
    {
        if (m_World)
            ns::StopUserSystems(*m_World);
        m_CarrierType.reset();
        Testing::HeldAssetImportFixture::TearDown();
    }

    // An entity at `position` in the space of `parent`, or in the world without one, with a box of `scale`.
    ECS::EntityHandle Place(const WorldPosition& position, float scale, ECS::EntityHandle parent = {})
    {
        const ECS::EntityHandle entity = m_World->CreateEntity();
        m_World->AddComponentImmediate(entity, Transform::FromTRS(position, {}, Vector3(scale, scale, scale)));
        m_World->AddComponentImmediate(entity, WorldTransform{});
        if (parent.IsValid())
            m_World->AddComponentImmediate(entity, Parent{parent});
        return entity;
    }

    ECS::EntityHandle PlaceProbe(const WorldPosition& position, ECS::EntityHandle parent = {})
    {
        const ECS::EntityHandle entity = Place(position, kBoxSize, parent);
        Components::ReflectionProbe probe{};
        probe.BoxProjection = true;
        probe.BlendDistance = 0.0f;
        m_World->AddComponentImmediate(entity, probe);
        return entity;
    }

    // The vehicle that Carrier moves from the next step on.
    ECS::EntityHandle PlaceVehicle()
    {
        m_Carrier.Vehicle = Place({}, 1.0f);
        m_CarrierType.emplace(m_Carrier, ns::UserSystemType{.Name = "Carrier", .HasFixedUpdate = true});
        ns::StartUserSystems(*m_World);
        return m_Carrier.Vehicle;
    }

    WorldPosition DrawnPosition(ECS::EntityHandle entity) const
    {
        return m_World->GetComponent<WorldTransform>(entity)->GetPosition();
    }

    // The probe that the frame's image based light uses, or null for the sky.
    const SceneReflectionProbeEnvironmentDesc* SelectedProbe() const
    {
        const auto* feature = m_Services->GetFeature<ImageBasedLightingFeature>();
        const auto* source =
            feature ? dynamic_cast<const SceneReflectionProbeEnvironmentSource*>(feature->GetEnvironmentSource()) : nullptr;
        return source ? &source->GetProbe() : nullptr;
    }

    ECS::World* m_World = nullptr;
    Carrier m_Carrier;
    std::optional<ns::ScopedUserSystem> m_CarrierType;
};

} // namespace

TEST_F(DrawnPoseReadersTest, AProbeAndAVolumeOnAMovingVehicleStandWhereTheFrameDrawsThem)
{
    const ECS::EntityHandle vehicle = PlaceVehicle();
    const ECS::EntityHandle probe = PlaceProbe({0.0, 2.0, 0.0}, vehicle);
    const ECS::EntityHandle volume = Place({0.0, 2.0, 0.0}, kBoxSize, vehicle);
    m_World->AddComponentImmediate(volume, Components::DDGIVolume{});
    const float32 frameSeconds =
        static_cast<float32>(kStepsPerFrame * m_World->GetSimulationClock().GetFixedDeltaSeconds());

    float64 previousX = 0.0;
    for (int frame = 0; frame < 6; ++frame)
    {
        SCOPED_TRACE(::testing::Message() << "frame " << frame);
        EngineCore::GetInstance().StepRenderingLoop(frameSeconds);
        const WorldPosition drawn = DrawnPosition(probe);
        const SceneReflectionProbeEnvironmentDesc* selected = SelectedProbe();
        EXPECT_NE(selected, nullptr) << "the frame that first places the probe selects it";
        if (selected)
            EXPECT_NEAR(selected->Position.X, drawn.X, 1.0e-4);

        const DDGIVolumeDesc& grid = m_Services->GetFeature<DDGIProbeFeature>()->GetActiveVolume();
        EXPECT_NEAR(grid.GridSizeWS.x, kBoxSize, 1.0e-4f);
        EXPECT_NEAR(grid.GridMinWS.x + grid.GridSizeWS.x * 0.5f, DrawnPosition(volume).X, 1.0e-4);

        if (frame >= 3)
            EXPECT_NEAR(drawn.X - previousX, kStepsPerFrame * kStepMeters, 1.0e-3)
                << "the vehicle does not move at its speed, so the test shows nothing";
        previousX = drawn.X;
    }
}

// A cut moves the camera from one room to another in one frame. That frame selects the new room's probe; the capture
// of the room follows in later frames.
TEST_F(DrawnPoseReadersTest, ACameraCutSelectsTheProbeOfTheRoomThatItArrivesInInTheSameFrame)
{
    const ECS::EntityHandle firstRoom = PlaceProbe({0.0, 0.0, 0.0});
    const ECS::EntityHandle secondRoom = PlaceProbe({100.0, 0.0, 0.0});
    const ECS::EntityHandle camera = Place({0.0, 0.0, 0.0}, 1.0f);
    m_World->AddComponentImmediate(camera, Components::Camera{});
    StepFrame();
    StepFrame();
    ASSERT_NE(SelectedProbe(), nullptr);
    ASSERT_EQ(SelectedProbe()->ProbeEntity, firstRoom);

    m_World->GetComponentForWrite<Transform>(camera)->Position.X = 100.0;
    StepFrame();
    ASSERT_NE(SelectedProbe(), nullptr);
    EXPECT_EQ(SelectedProbe()->ProbeEntity, secondRoom);
}
