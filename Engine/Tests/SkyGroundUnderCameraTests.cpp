// The ground height the sky's lighting bakes at, as the sky system writes it from the main camera.

#include <gtest/gtest.h>

#include "Rendering/Camera/CameraTypes.h"
#include "SkySunAnchorHarness.h"
#include "TestCameraEye.h"

using namespace GameEngine;

// With no terrain under the main camera the lighting bakes at the sea level: the ground height is 0.
TEST(SkyGroundUnderCamera, WithNoTerrainTheGroundUnderTheCameraIsAtTheSeaLevel)
{
    SkySunAnchorHarness rig;
    rig.AddDefaultSky();
    Engine::Renderer::ViewRegistry& views = rig.Services.Views();
    const Rendering::CameraId camera = views.AllocateCamera("Test.MainCamera");
    views.SetViewWorldId(views.AllocateView("Test.MainView", camera, Rendering::ViewPurpose::Game),
                         rig.World.GetWorldId());
    Rendering::CameraData data{};
    data.cameraPos.y = 500.0f;
    views.SetCameraData(camera, Tests::TestCameraWithEye(data), Rendering::CameraRanges{});
    ASSERT_NE(views.FindMainCameraData(rig.World.GetWorldId()), nullptr) << "the test world has no main camera";

    rig.System.Update(rig.World, 0.0f);
    const auto* sky = rig.Services.GetFeature<Engine::Renderer::SkyRenderFeature>();
    ASSERT_NE(sky, nullptr);
    ASSERT_TRUE(sky->HasActiveSettings());
    EXPECT_EQ(sky->GetSettings().groundAltitudeUnderCamera, 0.0f);
}
