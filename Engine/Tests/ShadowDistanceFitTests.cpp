// ShadowDistanceFitTests — the directional shadow range fitted to the scene a
// view sees (ShadowMapRenderFeature::FitShadowDistanceToScene, the ShadowMap
// node's "fitShadowDistanceToScene"): the range follows the scene at any scale,
// the fade band starts beyond the scene for every fade fraction, and the range
// holds while the scene's reach moves inside its band. The node default test
// opens a headless Vulkan device when available.

#include "Engine/Rendering/ShadowMapRenderFeature.h"

#include "Components/Rendering/PostProcessEffects/ShadowSettingsEffect.h"
#include "Engine/Rendering/Pipeline/Nodes/ShadowMapNode.h"
#include "Engine/Rendering/Pipeline/RenderPipeline.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/ResolvedShadowSettings.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/RenderGraph/RGFrame.h"
#include "ShadowMapRenderFeatureTestAccess.h"
#include "SharedHeadlessDevice.h"

#include <cstddef>
#include <cstdint>
#include <string>

#include <gtest/gtest.h>

using GameEngine::Engine::Renderer::ShadowMapRenderFeature;
using GameEngine::Engine::Renderer::ShadowMapRenderFeatureTestAccess;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;

namespace
{

constexpr float kNear = 0.1f;
constexpr float kFade = 0.1f;

float Fit(float previous, float reach, float fade = kFade)
{
    return ShadowMapRenderFeature::FitShadowDistanceToScene(previous, reach, kNear, fade);
}

// The scene reach of a camera at `eye` that looks along +X, toward a 4 m box whose center is 50 m ahead.
float ReachOfABoxAhead(const WorldPosition& eye)
{
    const Vector3 eyeF(static_cast<float>(eye.X), static_cast<float>(eye.Y), static_cast<float>(eye.Z));
    GameEngine::Rendering::CameraData camera{};
    camera.view = GameEngine::Mathematics::MakeLookAtLH(eyeF, eyeF + Vector3(1.0f, 0.0f, 0.0f),
                                                        Vector3(0.0f, 1.0f, 0.0f));
    camera.proj = GameEngine::Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0f, 1.5f, kNear, 1000.0f);
    camera.viewProj = camera.proj * camera.view;
    GameEngine::Engine::Renderer::SetCameraEye(camera, eye);
    const Vector3 center = WorldPosition{eye.X + 50.0, eye.Y, eye.Z} -
                           WorldPosition::FromSector(GameEngine::Engine::Renderer::CameraRenderOriginSector(camera),
                                                     Vector3{});
    const ShadowMapRenderFeature::SceneBoundsRel bounds{center - Vector3(2.0f, 2.0f, 2.0f),
                                                        center + Vector3(2.0f, 2.0f, 2.0f)};
    return ShadowMapRenderFeatureTestAccess::SceneReachAlongView(camera, bounds);
}

} // namespace

TEST(ShadowDistanceFit, RangeFollowsTheSceneAtAnyScale)
{
    // A 2 m model on a floor ending 14 m ahead of the camera: the cascades
    // partition the scene, not the 200 m default.
    const float small = Fit(0.0f, 14.0f);
    EXPECT_NEAR(small, 14.0f * ShadowMapRenderFeature::kSceneFitHeadroom / (1.0f - kFade), 1e-4f);
    EXPECT_LT(small, 20.0f);

    // A 500 m scene: the range grows past the default.
    const float large = Fit(0.0f, 520.0f);
    EXPECT_NEAR(large, 520.0f * ShadowMapRenderFeature::kSceneFitHeadroom / (1.0f - kFade), 1e-2f);
    EXPECT_GT(large, 200.0f);
}

TEST(ShadowDistanceFit, FadeBandStartsBeyondTheSceneForEveryFraction)
{
    for (const float fade : {0.0f, 0.1f, 0.25f, 0.5f})
    {
        const float range = Fit(0.0f, 14.0f, fade);
        EXPECT_NEAR(range * (1.0f - fade), 14.0f * ShadowMapRenderFeature::kSceneFitHeadroom, 1e-4f)
            << "fade " << fade;
    }
}

TEST(ShadowDistanceFit, RangeHoldsWhileTheReachStaysInsideItsBand)
{
    const float range = Fit(0.0f, 14.0f);
    const float bandEnd = range * (1.0f - kFade);
    const float bandStart = bandEnd / ShadowMapRenderFeature::kSceneFitShrinkRatio;
    EXPECT_EQ(Fit(range, 14.0f), range) << "a static scene never refits";
    EXPECT_EQ(Fit(range, bandEnd * 0.999f), range);
    EXPECT_EQ(Fit(range, bandStart * 1.001f), range);

    const float grown = Fit(range, bandEnd * 1.01f);
    EXPECT_GT(grown, range) << "a reach that would enter the fade grows the range";
    EXPECT_NEAR(grown * (1.0f - kFade), bandEnd * 1.01f * ShadowMapRenderFeature::kSceneFitHeadroom, 1e-3f);

    const float shrunk = Fit(range, bandStart * 0.99f);
    EXPECT_LT(shrunk, range) << "a scene far inside the range shrinks it";
    EXPECT_EQ(Fit(shrunk, bandStart * 0.99f), shrunk) << "the refit is stable";
}

TEST(ShadowDistanceFit, NothingAheadOfTheCameraKeepsThePreviousRange)
{
    EXPECT_EQ(Fit(0.0f, kNear), 0.0f) << "no fit and no previous range";
    EXPECT_EQ(Fit(0.0f, -5.0f), 0.0f);
    EXPECT_EQ(Fit(17.0f, -5.0f), 17.0f);
}

// 300 km out, an eye that is not a 32-bit value (300,000.01 m rounds to 300,000.0 m) reads the scene reach of
// the same layout at the origin: the reach comes from the exact eye, not from cameraPos 10 mm behind it.
TEST(ShadowDistanceFit, TheSceneReachFarFromTheOriginIsTheReachAtTheOrigin)
{
    const float nearReach = ReachOfABoxAhead(WorldPosition{0.01, 2.0, -40.0});
    const float farReach = ReachOfABoxAhead(WorldPosition{300000.01, 2.0, -40.0});
    EXPECT_NEAR(farReach, nearReach, 1e-4f);
}

TEST(ShadowDistanceFit, DefaultMaxShadowDistanceMatchesShadowSettingsEffect)
{
    constexpr float kExpectedMaxShadowDistanceMeters = 200.0f;
    const float canonical = GameEngine::Components::ShadowSettingsEffect{}.MaxShadowDistance;
    EXPECT_FLOAT_EQ(canonical, kExpectedMaxShadowDistanceMeters);
    EXPECT_FLOAT_EQ(GameEngine::Engine::Renderer::ResolvedShadowSettings{}.MaxShadowDistance, canonical);
    EXPECT_FLOAT_EQ(GameEngine::Engine::Renderer::CascadedShadowConfig{}.MaxShadowDistance, canonical);
    EXPECT_FLOAT_EQ(GameEngine::Engine::Renderer::CascadeFrameData{}.MaxShadowDistance, canonical);
    EXPECT_FLOAT_EQ(ShadowMapRenderFeature::DirectionalShadowSettings{}.MaxShadowDistance, canonical);
}

TEST(ShadowDistanceFit, ShadowMapNodeDefaultMaxShadowDistanceMatchesShadowSettingsEffect)
{
    auto device = MakeHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "No Vulkan device";

    namespace RG = GameEngine::Rendering::RenderGraph;
    using GameEngine::Engine::Renderer::RenderServices;
    using GameEngine::Engine::Renderer::Pipeline::PipelineDeclareContext;
    using GameEngine::Engine::Renderer::Pipeline::RenderPipelineInstance;
    using GameEngine::Engine::Renderer::Pipeline::RenderPipelineNodeRegistry;
    using GameEngine::Engine::Renderer::Pipeline::Nodes::ShadowMapNode;

    constexpr uint32_t kUploadRingFrames = 2u;
    constexpr size_t kUploadRingBytes = 65536u;

    RenderServices renderServices;
    ASSERT_TRUE(renderServices.Initialize(device.get()));
    {
        ShadowMapNode node;
        std::string errorMessage;
        ASSERT_TRUE(node.Initialize("CSM", R"({"id":"CSM","type":"ShadowMap","buffer":"ShadowData"})", &errorMessage))
            << errorMessage;

        RenderPipelineNodeRegistry registry;
        RenderPipelineInstance instance(renderServices, registry);
        RG::RGResourcePool persistent(device.get());
        RG::RGTransientPool transient(device.get());
        RG::RGUploadRing upload(device.get(), kUploadRingFrames, kUploadRingBytes);
        RG::RGFrame frame(device.get(), &persistent, &transient, &upload);
        frame.BeginFrame(0);
        const PipelineDeclareContext declareContext{renderServices, frame, {}, 0.0f};
        node.Declare(instance, declareContext);

        const auto* feature = renderServices.GetFeature<ShadowMapRenderFeature>();
        ASSERT_NE(feature, nullptr);
        ASSERT_TRUE(feature->IsInitialized());
        EXPECT_FLOAT_EQ(feature->GetConfig().MaxShadowDistance,
                        GameEngine::Components::ShadowSettingsEffect{}.MaxShadowDistance);
        device->WaitForIdle();
    }
    renderServices.Shutdown();
}
