// The sky light view rule (SkyLightViewPlanetShare in Rendering/Sky/SkyViewLutAltitude.h): a view of a spherical
// planet mixes the planet light into the plain light by a share that rises from 0 at 125 m to 1 at 250 m over the
// ground under its camera, the same up and down; a view's drawn share reaches the rule's at a limited rate, or at once
// after a cut. The planet is P-600's: a 600 km radius centered at the origin.

#include <gtest/gtest.h>

#include "Components/Terrain/Terrain.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/Pipeline/Nodes/WorldRenderNode.h"
#include "Engine/Rendering/RenderOrigin.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SkyRenderFeature.h"
#include "Engine/Rendering/ViewRegistry.h"
#include "Mathematics/MatrixOps.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Materials/MaterialKeywordDerivation.h"
#include "Rendering/Materials/Shader/ShaderVariantKey.h"
#include "Rendering/Sky/SkyViewLutAltitude.h"
#include "SkySunAnchorHarness.h"

#include <cmath>
#include <iterator>
#include <limits>
#include <memory>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using GameEngine::Mathematics::Vector3;

namespace
{
constexpr float kRadius = 600000.0f;
constexpr float kDegrees = 3.14159265f / 180.0f;
} // namespace

// No planet and a flat planet take no share of the planet light, at any height.
TEST(SkyLightViewRule, NoPlanetAndAFlatPlanetTakeNoShareOfThePlanetLight)
{
    for (const SkyLightWorld world : {SkyLightWorld::None, SkyLightWorld::Flat})
        for (const float height : {2.0f, 190.0f, 300.0f, 5000.0f, 400000.0f})
            EXPECT_EQ(SkyLightViewPlanetShare(world, height), 0.0f)
                << "world " << static_cast<int>(world) << " at " << height << " m";
}

// On a sphere the share is 0 at and under 125 m over the ground and 1 at and over 250 m; only a share of 0 draws the
// plain variant.
TEST(SkyLightViewRule, OnASphereTheShareIs0Under125MetersAnd1Over250Meters)
{
    for (const float height : {-50.0f, 0.0f, 100.0f, 125.0f})
        EXPECT_EQ(SkyLightViewPlanetShare(SkyLightWorld::Sphere, height), 0.0f) << height << " m";
    for (const float height : {250.0f, 300.0f, 5000.0f})
        EXPECT_EQ(SkyLightViewPlanetShare(SkyLightWorld::Sphere, height), 1.0f) << height << " m";
    EXPECT_EQ(SkyLightViewVariantOf(0.0f), SkyLightViewVariant::Plain);
    EXPECT_EQ(SkyLightViewVariantOf(SkyLightViewPlanetShare(SkyLightWorld::Sphere, 126.0f)), SkyLightViewVariant::Planet);
}

// Through the band the share rises in every step and at most 1.5 times the band's mean slope (a smoothstep), so a
// 5 m step of a climb moves at most 6 % of the way from the plain light to the planet light; it is 0.5 at mid-band.
TEST(SkyLightViewRule, TheShareRisesSmoothlyThroughTheBand)
{
    constexpr float kStepMeters = 5.0f;
    const float maxStep = 1.5f * kStepMeters / (kSkyLightPlanetShareToMeters - kSkyLightPlanetShareFromMeters);
    float previous = SkyLightViewPlanetShare(SkyLightWorld::Sphere, kSkyLightPlanetShareFromMeters);
    for (float height = kSkyLightPlanetShareFromMeters + kStepMeters; height <= kSkyLightPlanetShareToMeters;
         height += kStepMeters)
    {
        const float share = SkyLightViewPlanetShare(SkyLightWorld::Sphere, height);
        EXPECT_GT(share, previous) << height << " m";
        EXPECT_LE(share - previous, maxStep + 1.0e-6f) << height << " m";
        previous = share;
    }
    EXPECT_NEAR(SkyLightViewPlanetShare(SkyLightWorld::Sphere, 187.5f), 0.5f, 1.0e-6f);
}

// A height that is not a number takes no share; an infinite height over the ground takes the whole planet light and
// an infinite depth under it none.
TEST(SkyLightViewRule, ANaNHeightTakesNoShareAndAnInfiniteOneItsSide)
{
    const float infinity = std::numeric_limits<float>::infinity();
    EXPECT_EQ(SkyLightViewPlanetShare(SkyLightWorld::Sphere, std::numeric_limits<float>::quiet_NaN()), 0.0f);
    EXPECT_EQ(SkyLightViewPlanetShare(SkyLightWorld::Sphere, infinity), 1.0f);
    EXPECT_EQ(SkyLightViewPlanetShare(SkyLightWorld::Sphere, -infinity), 0.0f);
}


namespace
{
// A sky source whose environment block holds a planet's sky light, with no bake.
class PlanetSkyLight final : public Engine::Renderer::IEnvironmentSource
{
  public:
    explicit PlanetSkyLight(const Engine::Renderer::EnvironmentSkyLightScale& scale) : m_Scale(scale) {}
    const char* Name() const override { return "PlanetSkyLight"; }
    Engine::Renderer::EnvironmentSourceIdentity Identity() const override
    {
        return {Engine::Renderer::EnvironmentSourceKind::Sky};
    }
    uint64_t InputDigest() const override { return 1u; }
    bool HasActiveContent() const override { return true; }
    Engine::Renderer::EnvironmentSkyLightScale SkyLightScale() const override { return m_Scale; }
    void ScheduleBake(const Engine::Renderer::EnvironmentBakeContext&) override {}

  private:
    Engine::Renderer::EnvironmentSkyLightScale m_Scale;
};

Engine::Renderer::EnvironmentSkyLightScale PlanetScale(bool flat)
{
    Engine::Renderer::EnvironmentSkyLightScale scale{};
    scale.PlanetCenterWS = Vector3(0.0f, 0.0f, 0.0f);
    scale.PlanetRadius = kRadius;
    scale.Flat = flat;
    scale.AtmosphereThickness = 100000.0f;
    return scale;
}

// A 60 degree reverse-Z camera at `eye` looking 20 degrees under the horizon toward +Z, with +Y as its up.
CameraData CameraAt(const Vector3& eye)
{
    const Vector3 forward(0.0f, -std::sin(20.0f * kDegrees), std::cos(20.0f * kDegrees));
    CameraData camera{};
    camera.view = Mathematics::MakeLookAtLH(eye, eye + forward, Vector3(0.0f, 1.0f, 0.0f));
    camera.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(60.0f * kDegrees, 16.0f / 9.0f, 0.1f, 1.0e7f);
    camera.viewProj = camera.proj * camera.view;
    Engine::Renderer::SetCameraEye(camera, Mathematics::WorldPosition::FromVector3(eye));
    return camera;
}

// The point `height` meters over the radius at the north pole.
Vector3 OverThePole(float height)
{
    return Vector3(0.0f, kRadius + height, 0.0f);
}

constexpr MaterialKeyword kWorldPass =
    MaterialKeyword::ForwardPlus | MaterialKeyword::Instanced | MaterialKeyword::Shadows | MaterialKeyword::IBL;
constexpr MaterialKeyword kTransparentPass = MaterialKeyword::ForwardPlus | MaterialKeyword::IBL;
constexpr MaterialKeyword kSkyLightKeywords = MaterialKeyword::SkyLightSphere | MaterialKeyword::SkyLightFlatHeight;
constexpr double kFrameSeconds = 1.0 / 60.0;
// Frames at 60 a second in which a view's share settles from any share: the change time and one frame.
constexpr int kSettleFrames = 31;
// Frames at 60 a second in one second.
constexpr int kSecondFrames = 60;

// Two views of one planet: one camera 2 m and one 400 m over ground that stands 600 m under the radius.
struct TwoViews
{
    static constexpr float kGround = -600.0f;
    Engine::Renderer::RenderServices Services;
    Engine::Renderer::ImageBasedLightingFeature* Ibl = nullptr;
    CameraId GroundCamera = 0;
    CameraId HighCamera = 0;
    ViewId Ground = 0;
    ViewId High = 0;

    explicit TwoViews(const Engine::Renderer::EnvironmentSkyLightScale& scale)
    {
        Ibl = &Services.EnsureFeature<Engine::Renderer::ImageBasedLightingFeature>();
        Ibl->SetEnvironmentSource(std::make_unique<PlanetSkyLight>(scale));
        GroundCamera = Services.Views().AllocateCamera("ground");
        HighCamera = Services.Views().AllocateCamera("high");
        Ground = Services.Views().AllocateView("ground", GroundCamera);
        High = Services.Views().AllocateView("high", HighCamera);
        MoveTo(GroundCamera, kGround + 2.0f);
        MoveTo(HighCamera, kGround + 400.0f);
    }
    void MoveTo(CameraId camera, float heightOverRadius)
    {
        Services.Views().SetCameraData(camera, CameraAt(OverThePole(heightOverRadius)), CameraRanges{0.1f, 1.0e7f});
    }
    // The ground under both cameras, as the sky system writes it each frame.
    void WriteGrounds()
    {
        Ibl->SetSkyLightViewGround(Ground, kGround);
        Ibl->SetSkyLightViewGround(High, kGround);
    }
    MaterialKeyword WorldPass(ViewId view)
    {
        return Rendering::ComposeWorldPassViewKeywords(
                   kWorldPass, Engine::Renderer::Pipeline::Nodes::ReadWorldPassViewState(
                                   Services, *Services.Views().FindViewDesc(view), kWorldPass,
                                   {.HeightFogParams = false, .Gtao = false})) &
               kSkyLightKeywords;
    }
    MaterialKeyword TransparentPass(ViewId view)
    {
        return Engine::Renderer::Pipeline::Nodes::DecideViewSkyLightKeyword(
            Services, *Services.Views().FindViewDesc(view), kTransparentPass);
    }
    // A color pass of `view` in GPU scene frame `frame` at 60 frames a second (the services here have no GPU scene).
    MaterialKeyword PassInFrame(ViewId view, uint64_t frame)
    {
        return Ibl->DecideSkyLightPassKeyword(kTransparentPass, Services.Views(), view, frame,
                                              static_cast<double>(frame) * kFrameSeconds);
    }
    // A color pass of `view` decided at `timeSeconds` on the real clock.
    MaterialKeyword PassAt(ViewId view, double timeSeconds)
    {
        return Ibl->DecideSkyLightPassKeyword(kTransparentPass, Services.Views(), view, 0u, timeSeconds);
    }
    // The share `view` draws in a decision at `timeSeconds` on the real clock.
    float ShareAt(ViewId view, double timeSeconds)
    {
        return Ibl->DecideSkyLightViewShare(Services.Views(), view, 0u, timeSeconds);
    }
    // The share `view` draws after `frames` more frames at 60 frames a second from `timeSeconds`, which it advances.
    float Hover(ViewId view, double& timeSeconds, int frames)
    {
        float share = 0.0f;
        for (int i = 0; i < frames; ++i)
        {
            timeSeconds += kFrameSeconds;
            share = ShareAt(view, timeSeconds);
        }
        return share;
    }
};
} // namespace

// A view decides once per frame, so every colour pass of a frame draws one variant: in frame 7 a camera that drops
// from 400 m to 50 m keeps the planet light it took at 400 m, and in frame 8 it takes the plain light.
TEST(SkyLightViewRule, AViewDecidesOncePerFrame)
{
    TwoViews f(PlanetScale(false));
    f.WriteGrounds();
    EXPECT_EQ(f.PassInFrame(f.High, 7u), MaterialKeyword::SkyLightSphere);
    f.MoveTo(f.HighCamera, TwoViews::kGround + 50.0f);
    EXPECT_EQ(f.PassInFrame(f.High, 7u), MaterialKeyword::SkyLightSphere) << "a second pass of frame 7 decided again";
    EXPECT_EQ(f.PassInFrame(f.High, 8u), MaterialKeyword::None);
}

// A view whose camera no owner has filled (a zero projection) keeps its last decision; one with no decision yet
// takes the plain light.
TEST(SkyLightViewRule, AViewWhoseCameraHasNoDataKeepsItsLastDecision)
{
    TwoViews f(PlanetScale(false));
    f.WriteGrounds();
    ASSERT_EQ(f.WorldPass(f.High), MaterialKeyword::SkyLightSphere);
    const CameraId blankCamera = f.Services.Views().AllocateCamera("blank");
    f.Services.Views().SetViewCamera(f.High, blankCamera);
    EXPECT_EQ(f.WorldPass(f.High), MaterialKeyword::SkyLightSphere) << "the view lost its decision with its data";
    const ViewId blank = f.Services.Views().AllocateView("blank", blankCamera);
    EXPECT_EQ(f.WorldPass(blank), MaterialKeyword::None);
}

// Every colour pass of one view takes the same variant, and two views in one frame keep their own: the view 2 m
// over the ground draws the plain light, the view 400 m over it the planet light. The override forces one variant.
TEST(SkyLightViewRule, TheColorPassesOfAViewAgreeAndTwoViewsKeepTheirOwnDecisions)
{
    TwoViews f(PlanetScale(false));
    f.WriteGrounds();
    EXPECT_EQ(f.WorldPass(f.Ground), MaterialKeyword::None);
    EXPECT_EQ(f.TransparentPass(f.Ground), MaterialKeyword::None);
    EXPECT_EQ(f.WorldPass(f.High), MaterialKeyword::SkyLightSphere);
    EXPECT_EQ(f.TransparentPass(f.High), MaterialKeyword::SkyLightSphere);
    ASSERT_NE(f.Ibl->FindSkyLightView(f.High), nullptr);
    EXPECT_NEAR(f.Ibl->FindSkyLightView(f.High)->HeightOverGroundMeters, 400.0f, 0.1f);
    EXPECT_EQ(f.Ibl->GetSkyLightWorld(), SkyLightWorld::Sphere);

    f.Ibl->SetSkyLightVariantOverride(Engine::Renderer::SkyLightVariantOverride::Planet, 0u);
    EXPECT_EQ(f.WorldPass(f.Ground), MaterialKeyword::SkyLightSphere) << "the forced planet light";
    f.Ibl->SetSkyLightVariantOverride(Engine::Renderer::SkyLightVariantOverride::Plain, 0u);
    EXPECT_EQ(f.TransparentPass(f.High), MaterialKeyword::None) << "the forced plain light";
}

// A forced variant holds for the world it was set in: after a scene load the scene's views are in a new world and
// draw by their own rule again.
TEST(SkyLightViewRule, AForcedVariantHoldsOnlyForTheWorldItWasSetIn)
{
    TwoViews f(PlanetScale(false));
    f.WriteGrounds();
    f.Services.Views().SetViewWorldId(f.Ground, 1u);
    f.Ibl->SetSkyLightVariantOverride(Engine::Renderer::SkyLightVariantOverride::Planet, 1u);
    EXPECT_EQ(f.WorldPass(f.Ground), MaterialKeyword::SkyLightSphere) << "the forced planet light";
    EXPECT_EQ(f.Ibl->GetSkyLightVariantOverride(1u), Engine::Renderer::SkyLightVariantOverride::Planet);
    f.Services.Views().SetViewWorldId(f.Ground, 2u);
    EXPECT_EQ(f.WorldPass(f.Ground), MaterialKeyword::None) << "the forced variant outlived its world";
    EXPECT_EQ(f.Ibl->GetSkyLightVariantOverride(2u), Engine::Renderer::SkyLightVariantOverride::Automatic);
}

// The height is over the ground under the camera, not over the radius: a camera 400 m over the radius above ground
// at 300 m stands 100 m over it and takes the plain light.
TEST(SkyLightViewRule, TheHeightIsOverTheGroundUnderTheCamera)
{
    TwoViews f(PlanetScale(false));
    f.MoveTo(f.HighCamera, 400.0f);
    f.Ibl->SetSkyLightViewGround(f.High, 300.0f);
    EXPECT_EQ(f.WorldPass(f.High), MaterialKeyword::None);
    ASSERT_NE(f.Ibl->FindSkyLightView(f.High), nullptr);
    EXPECT_NEAR(f.Ibl->FindSkyLightView(f.High)->HeightOverGroundMeters, 100.0f, 0.1f);
}

// A view whose ground the sky system has not written (the frame the irradiance table lands, after the sky system ran
// with none) takes the plain light at any height and keeps no decision.
TEST(SkyLightViewRule, AViewWhoseGroundIsNotWrittenTakesThePlainLight)
{
    TwoViews f(PlanetScale(false));
    f.MoveTo(f.HighCamera, 1000.0f);
    EXPECT_EQ(f.WorldPass(f.High), MaterialKeyword::None) << "decided on a ground nobody wrote";
    EXPECT_EQ(f.ShareAt(f.High, 0.0), 0.0f);
    const Engine::Renderer::SkyLightViewState* state = f.Ibl->FindSkyLightView(f.High);
    EXPECT_TRUE(state == nullptr || !state->RuleShare) << "a decision on a ground nobody wrote was kept";
}

namespace
{
// Moves the ground view's camera to `height` over its ground and hovers there: the share settles on the height's
// share within half a second, holds it a second more, and the view's color pass takes the matching variant.
void HoverAt(TwoViews& f, float height, double& timeSeconds)
{
    f.MoveTo(f.GroundCamera, TwoViews::kGround + height);
    const float rule = SkyLightViewPlanetShare(SkyLightWorld::Sphere, height);
    EXPECT_EQ(f.Hover(f.Ground, timeSeconds, kSettleFrames), rule) << height << " m: not settled in half a second";
    EXPECT_EQ(f.Hover(f.Ground, timeSeconds, kSecondFrames), rule) << height << " m: the hover did not hold its share";
    EXPECT_EQ(f.PassAt(f.Ground, timeSeconds), rule > 0.0f ? MaterialKeyword::SkyLightSphere : MaterialKeyword::None)
        << height << " m";
}
} // namespace

// A view that hovers settles on its height's share within half a second and then holds it exactly, the same at a
// height on the way up and on the way down; it takes the planet variant exactly while its share is over 0.
TEST(SkyLightViewRule, AHoveringViewSettlesOnItsHeightsShareInBothDirections)
{
    TwoViews f(PlanetScale(false));
    f.WriteGrounds();
    const float heights[] = {100.0f, 125.0f, 150.0f, 190.0f, 240.0f, 260.0f};
    double time = 0.0;
    for (const float height : heights)
        HoverAt(f, height, time);
    for (size_t i = std::size(heights); i-- > 0;)
        HoverAt(f, heights[i], time);
}

// The ground under a level flight drops by 125 m in one frame (a cliff, a finer ground page): the view's share moves
// toward its new height's share by one frame's step at most, never more than kSkyLightShareMaxFrameStep, and arrives
// within half a second. The same holds where the ground rises.
TEST(SkyLightViewRule, AGroundThatJumpsInOneFrameMovesTheShareByOneStepAtMost)
{
    TwoViews f(PlanetScale(false));
    f.WriteGrounds();
    f.MoveTo(f.GroundCamera, TwoViews::kGround + 190.0f);
    double time = 0.0;
    const float before = f.Hover(f.Ground, time, kSettleFrames);
    ASSERT_EQ(before, SkyLightViewPlanetShare(SkyLightWorld::Sphere, 190.0f));
    const float frameStep = static_cast<float>(kFrameSeconds) / kSkyLightShareChangeSeconds;

    f.Ibl->SetSkyLightViewGround(f.Ground, TwoViews::kGround - 125.0f);
    const float afterDrop = f.Hover(f.Ground, time, 1);
    EXPECT_LE(std::fabs(afterDrop - before), frameStep * 1.001f) << "the drop moved the share in one frame";
    EXPECT_GT(afterDrop, before) << "the share did not start toward its new height's";
    EXPECT_EQ(f.Hover(f.Ground, time, kSettleFrames), 1.0f) << "the share did not reach 315 m's in half a second";

    f.Ibl->SetSkyLightViewGround(f.Ground, TwoViews::kGround + 125.0f);
    const float afterRise = f.Hover(f.Ground, time, 1);
    EXPECT_GE(afterRise, 1.0f - frameStep * 1.001f) << "the rise moved the share in one frame";
    EXPECT_EQ(f.Hover(f.Ground, time, kSettleFrames), 0.0f) << "the share did not reach 65 m's in half a second";

    // A long frame moves the share by kSkyLightShareMaxFrameStep at most.
    f.Ibl->SetSkyLightViewGround(f.Ground, TwoViews::kGround - 125.0f);
    time += 0.25;
    EXPECT_LE(f.ShareAt(f.Ground, time), kSkyLightShareMaxFrameStep * 1.001f) << "a long frame jumped the share";
}

// A cut takes its height's share at once: a camera that moves further than a flight moves in one frame, and a view
// not decided for over a second.
TEST(SkyLightViewRule, ACutTakesItsHeightsShareAtOnce)
{
    TwoViews f(PlanetScale(false));
    f.WriteGrounds();
    double time = 0.0;
    ASSERT_EQ(f.Hover(f.Ground, time, kSettleFrames), 0.0f);
    f.MoveTo(f.GroundCamera, TwoViews::kGround + 2.0f + kSkyLightViewCutMeters + 1.0f);
    EXPECT_EQ(f.Hover(f.Ground, time, 1), 1.0f) << "a teleport took the share of a flight";

    f.Ibl->SetSkyLightViewGround(f.Ground, TwoViews::kGround + 200.0f);
    time += kSkyLightViewCutSeconds + kFrameSeconds;
    EXPECT_EQ(f.ShareAt(f.Ground, time), 0.0f) << "a view decided again after a pause took the share of a flight";
}

// Each view keeps its own share: a cut and a ground jump of one view do not move the other.
TEST(SkyLightViewRule, ASecondViewIsNotMovedByTheFirst)
{
    TwoViews f(PlanetScale(false));
    f.WriteGrounds();
    f.MoveTo(f.HighCamera, TwoViews::kGround + 190.0f);
    const float settled = SkyLightViewPlanetShare(SkyLightWorld::Sphere, 190.0f);
    double time = 0.0;
    for (int i = 0; i < kSettleFrames; ++i)
    {
        time += kFrameSeconds;
        EXPECT_EQ(f.ShareAt(f.Ground, time), 0.0f);
        EXPECT_EQ(f.ShareAt(f.High, time), settled);
    }
    f.MoveTo(f.GroundCamera, TwoViews::kGround + 400.0f);
    f.Ibl->SetSkyLightViewGround(f.Ground, TwoViews::kGround - 300.0f);
    for (int i = 0; i < kSettleFrames; ++i)
    {
        time += kFrameSeconds;
        EXPECT_EQ(f.ShareAt(f.Ground, time), 1.0f) << "the cut did not take its share at once";
        EXPECT_EQ(f.ShareAt(f.High, time), settled) << "the other view's cut moved this view's share";
    }
}

// Another scene or another planet under a camera that does not move is a cut: the view takes its new height's share
// at once. Cases: the view's world changes (a scene loaded with the camera near its old place), and the planet's
// radius changes.
TEST(SkyLightViewRule, AnotherWorldOrPlanetTakesItsShareAtOnce)
{
    TwoViews f(PlanetScale(false));
    f.WriteGrounds();
    f.MoveTo(f.GroundCamera, TwoViews::kGround + 190.0f);
    double time = 0.0;
    ASSERT_EQ(f.Hover(f.Ground, time, kSettleFrames), SkyLightViewPlanetShare(SkyLightWorld::Sphere, 190.0f));

    f.Services.Views().SetViewWorldId(f.Ground, 7u);
    f.Ibl->SetSkyLightViewGround(f.Ground, TwoViews::kGround - 300.0f);
    EXPECT_EQ(f.Hover(f.Ground, time, 1), 1.0f) << "another world eased from the old world's share";

    Engine::Renderer::EnvironmentSkyLightScale larger = PlanetScale(false);
    larger.PlanetRadius += 300.0f;
    f.Ibl->SetEnvironmentSource(std::make_unique<PlanetSkyLight>(larger));
    EXPECT_EQ(f.Hover(f.Ground, time, 1), SkyLightViewPlanetShare(SkyLightWorld::Sphere, 190.0f))
        << "another planet eased from the old planet's share";
}

// The forced light sets the share: 1 for the planet light, 0 for the plain light. The rule still decides beside it,
// so the view's height and the rule's own share stay readable.
TEST(SkyLightViewRule, TheForcedLightSetsTheShare)
{
    TwoViews f(PlanetScale(false));
    f.WriteGrounds();
    f.Ibl->SetSkyLightVariantOverride(Engine::Renderer::SkyLightVariantOverride::Planet, 0u);
    EXPECT_EQ(f.ShareAt(f.Ground, 0.0), 1.0f);
    const Engine::Renderer::SkyLightViewState* state = f.Ibl->FindSkyLightView(f.Ground);
    ASSERT_NE(state, nullptr);
    ASSERT_TRUE(state->RuleShare) << "the rule did not decide under the forced light";
    EXPECT_EQ(*state->RuleShare, 0.0f);
    EXPECT_NEAR(state->HeightOverGroundMeters, 2.0f, 0.1f);
    f.Ibl->SetSkyLightVariantOverride(Engine::Renderer::SkyLightVariantOverride::Plain, 0u);
    EXPECT_EQ(f.ShareAt(f.High, 0.0), 0.0f);
}

// A flat planet's views take the flat keyword, no planet takes none, and neither holds a view's state: the state
// of a spherical planet before them is dropped.
TEST(SkyLightViewRule, AFlatPlanetOrNoPlanetHoldsNoViewState)
{
    TwoViews f(PlanetScale(false));
    f.WriteGrounds();
    f.WorldPass(f.High);
    ASSERT_NE(f.Ibl->FindSkyLightView(f.High), nullptr);

    f.Ibl->SetEnvironmentSource(std::make_unique<PlanetSkyLight>(PlanetScale(true)));
    EXPECT_EQ(f.WorldPass(f.High), MaterialKeyword::SkyLightFlatHeight);
    EXPECT_EQ(f.TransparentPass(f.Ground), MaterialKeyword::SkyLightFlatHeight);
    EXPECT_EQ(f.Ibl->GetSkyLightWorld(), SkyLightWorld::Flat);
    EXPECT_EQ(f.Ibl->FindSkyLightView(f.High), nullptr);
    EXPECT_EQ(f.Ibl->FindSkyLightView(f.Ground), nullptr);

    f.Ibl->SetEnvironmentSource(std::make_unique<PlanetSkyLight>(Engine::Renderer::EnvironmentSkyLightScale{}));
    EXPECT_EQ(f.WorldPass(f.High), MaterialKeyword::None);
    EXPECT_EQ(f.Ibl->GetSkyLightWorld(), SkyLightWorld::None);
    EXPECT_EQ(f.Ibl->FindSkyLightView(f.High), nullptr);
}

// A sphere's view state is dropped when the block holds no planet, with no flat planet between the two.
TEST(SkyLightViewRule, NoPlanetAfterASphereHoldsNoViewState)
{
    TwoViews f(PlanetScale(false));
    f.WriteGrounds();
    f.WorldPass(f.High);
    ASSERT_NE(f.Ibl->FindSkyLightView(f.High), nullptr);
    f.Ibl->SetEnvironmentSource(std::make_unique<PlanetSkyLight>(Engine::Renderer::EnvironmentSkyLightScale{}));
    EXPECT_EQ(f.WorldPass(f.High), MaterialKeyword::None);
    EXPECT_EQ(f.Ibl->FindSkyLightView(f.High), nullptr);
    EXPECT_EQ(f.Ibl->FindSkyLightView(f.Ground), nullptr);
}

// A released view's state is erased with it; the other view keeps its own.
TEST(SkyLightViewRule, AReleasedViewForgetsItsState)
{
    TwoViews f(PlanetScale(false));
    f.WriteGrounds();
    f.TransparentPass(f.Ground);
    f.TransparentPass(f.High);
    ASSERT_NE(f.Ibl->FindSkyLightView(f.Ground), nullptr);
    ASSERT_TRUE(f.Services.Views().ReleaseView(f.Ground));
    EXPECT_EQ(f.Ibl->FindSkyLightView(f.Ground), nullptr);
    EXPECT_NE(f.Ibl->FindSkyLightView(f.High), nullptr) << "another view's state went with it";
}

namespace
{
// A sky source that reads the sky's settings as SkyEnvironmentSource does: its block holds `scale` only while the
// sky render feature has settings.
class SkySettingsSkyLight final : public Engine::Renderer::IEnvironmentSource
{
  public:
    SkySettingsSkyLight(const Engine::Renderer::RenderServices& services,
                        const Engine::Renderer::EnvironmentSkyLightScale& scale)
        : m_Services(services), m_Scale(scale)
    {
    }
    const char* Name() const override { return "SkySettingsSkyLight"; }
    Engine::Renderer::EnvironmentSourceIdentity Identity() const override
    {
        return {Engine::Renderer::EnvironmentSourceKind::Sky};
    }
    uint64_t InputDigest() const override { return 1u; }
    bool HasActiveContent() const override { return true; }
    Engine::Renderer::EnvironmentSkyLightScale SkyLightScale() const override
    {
        const auto* sky = m_Services.GetFeature<Engine::Renderer::SkyRenderFeature>();
        return sky && sky->HasActiveSettings() ? m_Scale : Engine::Renderer::EnvironmentSkyLightScale{};
    }
    void ScheduleBake(const Engine::Renderer::EnvironmentBakeContext&) override {}

  private:
    const Engine::Renderer::RenderServices& m_Services;
    Engine::Renderer::EnvironmentSkyLightScale m_Scale;
};

// The sky system's world with a default sky, the lighting feature and one view of the world at `cameraY`. A
// spherical world holds a sphere's terrain. The lighting feature's source holds a sphere's sky light while the sky's
// settings are set.
struct SkySystemViews
{
    SkySunAnchorHarness Rig;
    Engine::Renderer::ImageBasedLightingFeature* Ibl = nullptr;
    ViewId View = 0;

    SkySystemViews(float cameraY, bool spherical)
    {
        Rig.AddDefaultSky();
        Ibl = &Rig.Services.EnsureFeature<Engine::Renderer::ImageBasedLightingFeature>();
        SetSkyLight(PlanetScale(false));
        View = AddView(Rig.World.GetWorldId(), cameraY);
        if (!spherical)
            return;
        Components::Terrain planet{};
        planet.Domain = Components::TerrainDomain::Spherical;
        planet.PlanetRadius = kRadius;
        const ECS::EntityHandle planetEntity = Rig.World.CreateEntity();
        Rig.World.AddComponentImmediate(planetEntity, planet);
        Rig.World.AddComponentImmediate(planetEntity, Components::WorldTransform{});
    }
    // The sky light the block holds while the sky's settings are set: none stands for a table that has not landed.
    void SetSkyLight(const Engine::Renderer::EnvironmentSkyLightScale& scale)
    {
        Ibl->SetEnvironmentSource(std::make_unique<SkySettingsSkyLight>(Rig.Services, scale));
    }
    ViewId AddView(uint64_t worldId, float cameraY, ViewPurpose purpose = ViewPurpose::Game)
    {
        Engine::Renderer::ViewRegistry& views = Rig.Services.Views();
        const CameraId camera = views.AllocateCamera("Test.Camera");
        const ViewId view = views.AllocateView("Test.View", camera, purpose);
        views.SetViewWorldId(view, worldId);
        views.SetCameraData(camera, CameraAt(Vector3(0.0f, cameraY, 0.0f)), CameraRanges{0.1f, 1.0e7f});
        return view;
    }
};
} // namespace

// On a spherical planet the sky system hands each view of its world the ground under its camera (sea level where no
// terrain answers, over a ground the view held before); on a flat world it hands none.
TEST(SkyLightViewRule, TheSkySystemWritesEachViewsGroundOnlyOnASphere)
{
    SkySystemViews sphere(kRadius + 50.0f, true);
    sphere.Ibl->SetSkyLightViewGround(sphere.View, std::numeric_limits<float>::quiet_NaN());
    sphere.Rig.System.Update(sphere.Rig.World, 0.0f);
    const Engine::Renderer::SkyLightViewState* state = sphere.Ibl->FindSkyLightView(sphere.View);
    ASSERT_NE(state, nullptr) << "the sphere's view has no ground";
    EXPECT_EQ(state->GroundAltitudeMeters.value_or(-1.0f), 0.0f)
        << "the system wrote no ground over the one the view held";

    SkySystemViews flat(50.0f, false);
    flat.Rig.System.Update(flat.Rig.World, 0.0f);
    EXPECT_EQ(flat.Ibl->FindSkyLightView(flat.View), nullptr);
}

// The sky system hands a ground only to the views of its own world: a view of another world gets no state.
TEST(SkyLightViewRule, TheSkySystemHandsNoGroundToAViewOfAnotherWorld)
{
    SkySystemViews sphere(kRadius + 50.0f, true);
    ASSERT_NE(sphere.Rig.World.GetWorldId(), 0u) << "world 0 takes every view: the check is void";
    const ViewId other = sphere.AddView(sphere.Rig.World.GetWorldId() + 1u, kRadius + 50.0f);
    sphere.Rig.System.Update(sphere.Rig.World, 0.0f);
    EXPECT_NE(sphere.Ibl->FindSkyLightView(sphere.View), nullptr);
    EXPECT_EQ(sphere.Ibl->FindSkyLightView(other), nullptr) << "a view of another world took this world's ground";
}

// The sky system hands the grounds only while the environment block holds a sphere's sky light, and it reads the
// block after it sets the sky's settings. Before the table lands it hands none, so a view keeps no state then.
TEST(SkyLightViewRule, TheSkySystemHandsGroundsOnlyWhileTheBlockHoldsASpheresSkyLight)
{
    SkySystemViews landed(kRadius + 50.0f, true);
    landed.Rig.System.Update(landed.Rig.World, 0.0f);
    ASSERT_EQ(landed.Ibl->GetSkyLightWorld(), SkyLightWorld::Sphere) << "the source does not hold the sphere's sky light";
    EXPECT_NE(landed.Ibl->FindSkyLightView(landed.View), nullptr)
        << "the system read the block while the sky's settings were cleared";

    SkySystemViews notLanded(kRadius + 50.0f, true);
    notLanded.SetSkyLight(Engine::Renderer::EnvironmentSkyLightScale{});
    notLanded.Rig.System.Update(notLanded.Rig.World, 0.0f);
    EXPECT_EQ(notLanded.Ibl->FindSkyLightView(notLanded.View), nullptr)
        << "a view took a ground while the block holds no sphere's sky light";
}

// The sky system hands a ground to every view of its world, not only to the main camera's.
TEST(SkyLightViewRule, TheSkySystemHandsAGroundToAViewThatIsNotTheMainCamera)
{
    SkySystemViews sphere(kRadius + 50.0f, true);
    const ViewId scene = sphere.AddView(sphere.Rig.World.GetWorldId(), kRadius + 300.0f, ViewPurpose::EditorScene);
    sphere.Ibl->SetSkyLightViewGround(scene, std::numeric_limits<float>::quiet_NaN());
    sphere.Rig.System.Update(sphere.Rig.World, 0.0f);
    const Engine::Renderer::SkyLightViewState* state = sphere.Ibl->FindSkyLightView(scene);
    ASSERT_NE(state, nullptr);
    EXPECT_EQ(state->GroundAltitudeMeters.value_or(-1.0f), 0.0f)
        << "a view that is not the main camera kept the ground it held";
}
