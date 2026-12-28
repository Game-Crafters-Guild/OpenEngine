#include <gtest/gtest.h>

#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/Camera.h"
#include "Components/Transform.h"
#include "EngineLogCapture.h"
#include "Mathematics/Angle.h"
#include "Mathematics/MatrixOps.h"
#include "Rendering/Camera/CameraDerivation.h"
#include "Rendering/Camera/CameraTypes.h"
#include "Rendering/Core/HzbCullingStrategy.h"
#include "Rendering/Core/NoneCullingStrategy.h"
#include "TerrainECS/TerrainRenderedViews.h"
#include "TestCameraEye.h"
#include "ViewRegistryTestAccess.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;
using namespace GameEngine::Rendering;
using namespace GameEngine::Engine::Renderer;

// Device-free equivalence locks for the camera/view registries (A1.2 L5).
// Written against the CURRENT RenderServices public surface so the S1
// extraction (state + bodies move behind unchanged forwarders) leaves them
// untouched — they never re-point. No device is created: every registry
// operation exercised here is pure CPU bookkeeping (ReleaseView's GPU
// teardown is a no-op with a null device).

// L5(a): GetViews() iterates in allocation order, and that order survives
// interleaved allocate/release (the vector storage + append-on-allocate +
// stable erase drive per-view pass declaration order downstream).
TEST(ViewRegistryTests, GetViewsIterationOrderIsAllocationOrder)
{
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const ViewId v1 = rs.Views().AllocateView("v1", cam);
    const ViewId v2 = rs.Views().AllocateView("v2", cam);
    const ViewId v3 = rs.Views().AllocateView("v3", cam);

    ASSERT_TRUE(rs.Views().ReleaseView(v2));
    const ViewId v4 = rs.Views().AllocateView("v4", cam);

    const auto& views = rs.Views().GetViews();
    ASSERT_EQ(views.size(), 3u);
    EXPECT_EQ(views[0].id, v1);
    EXPECT_EQ(views[1].id, v3);
    EXPECT_EQ(views[2].id, v4);
}

namespace
{
// The registry's entry for `camera`, or null when it has none.
const CameraInfo* FindCameraInfo(const ViewRegistry& views, CameraId camera)
{
    const auto& cameras = views.GetCameras();
    const auto it = std::find_if(cameras.begin(), cameras.end(), [camera](const CameraInfo& c) { return c.id == camera; });
    return it == cameras.end() ? nullptr : &*it;
}
} // namespace

// The registry keeps its own copy of a debug name: pass names and Vulkan labels read a view's debug
// name after the caller's string has changed or gone.
TEST(ViewRegistryTests, AViewAndACameraKeepTheDebugNameTheyWereGiven)
{
    RenderServices rs;
    const std::string given(40, 'a');
    std::string callersName = given;
    const CameraId cam = rs.Views().AllocateCamera(callersName.c_str());
    const ViewId view = rs.Views().AllocateView(callersName.c_str(), cam);
    std::fill(callersName.begin(), callersName.end(), 'b');

    const CameraInfo* camera = FindCameraInfo(rs.Views(), cam);
    ASSERT_NE(camera, nullptr);
    EXPECT_STREQ(camera->debugName, given.c_str());
    const ViewDesc* desc = rs.Views().FindViewDesc(view);
    ASSERT_NE(desc, nullptr);
    EXPECT_STREQ(desc->debugName, given.c_str());
}

// A view or a camera allocated without a debug name keeps a null debugName.
TEST(ViewRegistryTests, AViewAndACameraGivenNoDebugNameHaveNone)
{
    RenderServices rs;
    const CameraId unnamedCam = rs.Views().AllocateCamera(nullptr);
    const ViewId unnamed = rs.Views().AllocateView(nullptr, unnamedCam);

    const CameraInfo* camera = FindCameraInfo(rs.Views(), unnamedCam);
    ASSERT_NE(camera, nullptr);
    EXPECT_EQ(camera->debugName, nullptr);
    const ViewDesc* desc = rs.Views().FindViewDesc(unnamed);
    ASSERT_NE(desc, nullptr);
    EXPECT_EQ(desc->debugName, nullptr);
}

// A released view or camera drops its kept debug name; the names of the others stay.
TEST(ViewRegistryTests, AReleasedViewAndCameraDropTheirDebugNames)
{
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const CameraId releasedCam = rs.Views().AllocateCamera("releasedCam");
    const ViewId view = rs.Views().AllocateView("view", cam);
    const ViewId releasedView = rs.Views().AllocateView("releasedView", cam);
    ASSERT_TRUE(ViewRegistryTestAccess::KeepsViewNameOf(rs.Views(), releasedView)) << "precondition: the name is kept";
    ASSERT_TRUE(ViewRegistryTestAccess::KeepsCameraNameOf(rs.Views(), releasedCam)) << "precondition: the name is kept";

    ASSERT_TRUE(rs.Views().ReleaseView(releasedView));
    ASSERT_TRUE(rs.Views().ReleaseCamera(releasedCam));

    EXPECT_FALSE(ViewRegistryTestAccess::KeepsViewNameOf(rs.Views(), releasedView))
        << "the released view's debug name stays in the registry";
    EXPECT_FALSE(ViewRegistryTestAccess::KeepsCameraNameOf(rs.Views(), releasedCam))
        << "the released camera's debug name stays in the registry";
    EXPECT_TRUE(ViewRegistryTestAccess::KeepsViewNameOf(rs.Views(), view)) << "the release erased another view's name";
    EXPECT_TRUE(ViewRegistryTestAccess::KeepsCameraNameOf(rs.Views(), cam))
        << "the release erased another camera's name";
}

// L5(b): ReleaseCamera refuses while a view still references the camera, and
// succeeds once the view is released.
// A camera that a view draws before its owner sets the data stays unset (zero matrices) with a valid eye.
TEST(ViewRegistryTests, ACameraBeforeItsFirstDataHasItsEyeAtTheOrigin)
{
    RenderServices rs;
    const CameraData* data = rs.Views().FindCameraData(rs.Views().AllocateCamera("cam"));
    ASSERT_NE(data, nullptr);
    EXPECT_EQ(data->proj[0][0], 0.0f);
    EXPECT_EQ(data->proj[1][1], 0.0f);
    EXPECT_EQ(CameraRenderOriginSector(*data), (Mathematics::Vector3Int{0, 0, 0}));
}

TEST(ViewRegistryTests, ReleaseCameraRefusedWhileViewReferencesIt)
{
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const ViewId view = rs.Views().AllocateView("view", cam);

    EXPECT_FALSE(rs.Views().ReleaseCamera(cam)) << "camera still referenced by a live view";

    ASSERT_TRUE(rs.Views().ReleaseView(view));
    EXPECT_TRUE(rs.Views().ReleaseCamera(cam)) << "camera releasable once no view references it";
}

// L5(c): ReleaseCamera erases the per-camera side tables (exposure + post-
// process mask). CameraIds are increment-only (no recycling path exists), so
// this erase is defense-in-depth (A3-iii): the test pins the erase-on-release,
// not recycling protection.
TEST(ViewRegistryTests, ReleaseCameraErasesPerCameraSideTables)
{
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");

    ViewRegistry::CameraExposure exposure{};
    exposure.Mode = 1;
    rs.Views().SetCameraExposure(cam, exposure);
    rs.Views().SetCameraVolumeLayers(cam, GameEngine::Rendering::RenderLayerMask{0x2u});

    ASSERT_NE(rs.Views().FindCameraExposure(cam), nullptr);
    EXPECT_TRUE(rs.Views().HasCameraVolumeLayers(cam));

    ASSERT_TRUE(rs.Views().ReleaseCamera(cam));

    EXPECT_EQ(rs.Views().FindCameraExposure(cam), nullptr);
    EXPECT_FALSE(rs.Views().HasCameraVolumeLayers(cam));
}

// L5(d) — S0 subset: ReleaseView succeeds exactly once (double-release is a
// no-op), and after release the view descriptor is gone and per-view knob
// getters fall back to defaults. (The A1 release-erase assertions —
// forcedLOD/pp/fog/warned + callback fire-count — land in S1 when the fix does.)
TEST(ViewRegistryTests, ReleaseViewIsIdempotentAndDropsPerViewState)
{
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const ViewId view = rs.Views().AllocateView("view", cam);

    ViewLetterbox lb{};
    lb.active = true;
    lb.width = 640;
    lb.height = 360;
    rs.Views().SetViewLetterbox(view, lb);
    EXPECT_TRUE(rs.Views().GetViewLetterbox(view).active);

    EXPECT_TRUE(rs.Views().ReleaseView(view)) << "first release succeeds";
    EXPECT_FALSE(rs.Views().ReleaseView(view)) << "double-release is a no-op";

    EXPECT_EQ(rs.Views().FindViewDesc(view), nullptr);
    EXPECT_FALSE(rs.Views().GetViewLetterbox(view).active) << "per-view knob defaults after release";
}

namespace
{
ViewLetterbox ActiveLetterbox(uint32_t width, uint32_t height)
{
    ViewLetterbox box{};
    box.active = true;
    box.y = 4;
    box.width = width;
    box.height = height;
    return box;
}
} // namespace

// The world passes set an active letterbox as their viewport, and a viewport needs a width and a height:
// the registry stores an active box with no area as inactive. It logs one error for the view until the view
// gets a box with an area or an inactive box.
TEST(ViewRegistryTests, AnActiveLetterboxWithNoAreaIsStoredInactiveWithOneErrorUntilABoxIsAccepted)
{
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const ViewId view = rs.Views().AllocateView("view", cam);
    rs.Views().SetViewLetterbox(view, ActiveLetterbox(640, 360));
    ASSERT_TRUE(rs.Views().GetViewLetterbox(view).active) << "control: a box with an area is stored";

    std::vector<std::string> errors;
    std::vector<ViewLetterbox> stored;
    {
        const TestLog::ScopedEngineLogCapture capture(&errors, Logger::LogLevel::Error);
        Logger::Log::Error("ViewRegistryTests: the capture sees this error");
        for (const ViewLetterbox& empty : {ActiveLetterbox(0, 0), ActiveLetterbox(0, 360), ActiveLetterbox(640, 0)})
        {
            rs.Views().SetViewLetterbox(view, empty);
            stored.push_back(rs.Views().GetViewLetterbox(view));
        }
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(errors, "the capture sees this error"), 1u) << "control: the capture is live";
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "SetViewLetterbox"), 1u) << "three refused calls in a row log one error";
    EXPECT_EQ(TestLog::CountLinesContaining(errors, "('view')"), 1u) << "the error names the view";
    for (const ViewLetterbox& box : stored)
    {
        EXPECT_FALSE(box.active) << "an active " << box.width << " x " << box.height << " box is stored inactive";
        EXPECT_EQ(box.width * box.height, 0u);
    }

    std::vector<std::string> later;
    ViewLetterbox accepted{};
    {
        const TestLog::ScopedEngineLogCapture capture(&later, Logger::LogLevel::Error);
        Logger::Log::Error("ViewRegistryTests: the capture sees this error");
        rs.Views().SetViewLetterbox(view, ActiveLetterbox(640, 360));
        accepted = rs.Views().GetViewLetterbox(view);
        rs.Views().SetViewLetterbox(view, ActiveLetterbox(0, 0));
        rs.Views().SetViewLetterbox(view, ViewLetterbox{});
        rs.Views().SetViewLetterbox(view, ActiveLetterbox(0, 0));
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(later, "the capture sees this error"), 1u) << "control: the capture is live";
    EXPECT_EQ(TestLog::CountLinesContaining(later, "SetViewLetterbox"), 2u)
        << "a box with an area, and an inactive box, each let the next refused call log again";
    EXPECT_TRUE(accepted.active) << "a later box with an area is accepted";
    EXPECT_EQ(accepted.width, 640u);
    EXPECT_EQ(accepted.height, 360u);
}

// ReleaseView erases the view's post-process override, so the effective settings fall back to the world value,
// and calls the view-released handler once. A double release is a no-op that calls no handler.
TEST(ViewRegistryTests, ReleaseViewErasesOverridesAndCallsTheHandlerOnce)
{
    RenderServices rs;

    int releaseCount = 0;
    const ScopedSubscription subscription = rs.Views().RegisterViewReleased([&](ViewId) { ++releaseCount; });

    const uint64_t worldId = 7ull;
    PostProcessSettings worldPp{};
    worldPp.Exposure = 2.0f;
    rs.SetWorldPostProcessSettings(worldId, worldPp);

    const CameraId cam = rs.Views().AllocateCamera("cam");
    const ViewId view = rs.Views().AllocateView("view", cam);

    PostProcessSettings viewPp{};
    viewPp.Exposure = 5.0f;
    rs.Views().SetViewPostProcessOverride(view, viewPp);
    EXPECT_FLOAT_EQ(rs.GetEffectivePostProcessSettings(view, worldId).Exposure, 5.0f)
        << "per-view override wins while set";

    EXPECT_TRUE(rs.Views().ReleaseView(view)) << "first release succeeds";
    EXPECT_EQ(releaseCount, 1) << "the released handler runs exactly once on success";

    // A1: the post-process override was erased with the rest of the per-view
    // state, so the effective settings fall back to the world value.
    EXPECT_FLOAT_EQ(rs.GetEffectivePostProcessSettings(view, worldId).Exposure, 2.0f)
        << "per-view post-process override erased on release (A1)";

    EXPECT_FALSE(rs.Views().ReleaseView(view)) << "double-release is a no-op";
    EXPECT_EQ(releaseCount, 1) << "double-release calls no handler";
}

// Two owners of per-view state each hear one release, in registration order, after the
// registry has torn the view down.
TEST(ViewRegistryTests, EveryViewReleasedHandlerIsCalledOncePerRelease)
{
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const ViewId view = rs.Views().AllocateView("view", cam);

    std::vector<int> calls;
    bool descriptorGone = true;
    const ScopedSubscription first = rs.Views().RegisterViewReleased([&](ViewId released) {
        EXPECT_EQ(released, view);
        descriptorGone = descriptorGone && rs.Views().FindViewDesc(released) == nullptr;
        calls.push_back(1);
    });
    const ScopedSubscription second = rs.Views().RegisterViewReleased([&](ViewId released) {
        EXPECT_EQ(released, view);
        calls.push_back(2);
    });

    ASSERT_TRUE(rs.Views().ReleaseView(view));
    EXPECT_EQ(calls, (std::vector<int>{1, 2})) << "each handler once, in registration order";
    EXPECT_TRUE(descriptorGone) << "the handler runs after the registry's teardown of the view";

    EXPECT_FALSE(rs.Views().ReleaseView(view));
    EXPECT_EQ(calls.size(), 2u) << "a double release calls no handler";
}

// A dropped subscription is not called; the others still are.
TEST(ViewRegistryTests, DroppedViewReleasedSubscriptionIsNotCalled)
{
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const ViewId view = rs.Views().AllocateView("view", cam);

    int dropped = 0;
    int kept = 0;
    ScopedSubscription droppedSubscription = rs.Views().RegisterViewReleased([&](ViewId) { ++dropped; });
    const ScopedSubscription keptSubscription = rs.Views().RegisterViewReleased([&](ViewId) { ++kept; });
    droppedSubscription.Reset();

    ASSERT_TRUE(rs.Views().ReleaseView(view));
    EXPECT_EQ(dropped, 0);
    EXPECT_EQ(kept, 1);
}

// A handler may drop its own subscription, or a later one, inside its call: the handler that
// runs is not destroyed under itself, and a handler dropped before its turn is not called.
TEST(ViewRegistryTests, ViewReleasedHandlerCanDropSubscriptionsInsideItsCall)
{
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const ViewId first = rs.Views().AllocateView("first", cam);
    const ViewId second = rs.Views().AllocateView("second", cam);

    int selfDropCalls = 0;
    int laterCalls = 0;
    int lastCalls = 0;
    ScopedSubscription selfDrop;
    ScopedSubscription later;
    selfDrop = rs.Views().RegisterViewReleased([&, marker = std::make_shared<int>(7)](ViewId) {
        ++selfDropCalls;
        selfDrop.Reset();
        later.Reset();
        EXPECT_EQ(*marker, 7) << "the running handler's captures outlive its own unregister";
    });
    later = rs.Views().RegisterViewReleased([&](ViewId) { ++laterCalls; });
    const ScopedSubscription last = rs.Views().RegisterViewReleased([&](ViewId) { ++lastCalls; });

    ASSERT_TRUE(rs.Views().ReleaseView(first));
    EXPECT_EQ(selfDropCalls, 1);
    EXPECT_EQ(laterCalls, 0) << "dropped before its turn";
    EXPECT_EQ(lastCalls, 1) << "a handler after the dropped ones still runs";

    ASSERT_TRUE(rs.Views().ReleaseView(second));
    EXPECT_EQ(selfDropCalls, 1) << "a self-dropped handler is not called again";
    EXPECT_EQ(lastCalls, 2);
}

// A handler registered while a release runs is called from the next release, not from the running one.
TEST(ViewRegistryTests, AViewReleasedHandlerRegisteredDuringAReleaseRunsFromTheNextRelease)
{
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const ViewId first = rs.Views().AllocateView("first", cam);
    const ViewId second = rs.Views().AllocateView("second", cam);

    std::vector<ViewId> lateCalls;
    ScopedSubscription late;
    const ScopedSubscription registrar = rs.Views().RegisterViewReleased([&](ViewId) {
        if (!late)
            late = rs.Views().RegisterViewReleased([&](ViewId released) { lateCalls.push_back(released); });
    });

    ASSERT_TRUE(rs.Views().ReleaseView(first));
    EXPECT_TRUE(lateCalls.empty()) << "a handler registered during a release misses that release";
    ASSERT_TRUE(rs.Views().ReleaseView(second));
    EXPECT_EQ(lateCalls, (std::vector<ViewId>{second}));
}

// L5(e): an OnDemand view starts expired — ActiveRenderLayerMask() is 0 until
// RequestViewFrame arms it (the mechanism probe capture / hidden panes lean on
// to lapse out of GPU work without a ReleaseView).
TEST(ViewRegistryTests, OnDemandViewStartsExpiredUntilArmed)
{
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const ViewId view = rs.Views().AllocateView("onDemand", cam, ViewPurpose::EditorScene,
                                        ViewParticipation::OnDemand);
    rs.Views().SetViewRenderLayerMask(view, GameEngine::Rendering::RenderLayerMask::Default());

    const ViewDesc* dormant = rs.Views().FindViewDesc(view);
    ASSERT_NE(dormant, nullptr);
    EXPECT_EQ(dormant->ActiveRenderLayerMask().Bits, 0u) << "unarmed OnDemand view is dormant";

    rs.Views().RequestViewFrame(view);

    const ViewDesc* armed = rs.Views().FindViewDesc(view);
    ASSERT_NE(armed, nullptr);
    EXPECT_NE(armed->ActiveRenderLayerMask().Bits, 0u) << "armed OnDemand view participates";
}

// A1.6 (D9) hide -> lapse: when a scene/game pane hides, the editor routing
// STOPS re-arming the view but does NOT release it. Modeled device-free: after
// one armed (visible) frame, two BeginFrame decrements with no re-arm drive
// participationFrames to 0. The view stays registered (viewId survives) and
// ActiveRenderLayerMask() gates to 0 within two frames, so extraction / batch-
// key build / culling / shadows cost nothing while hidden — and nothing re-arms
// it on its own.
TEST(ViewRegistryTests, A16_HideLapsesOnDemandViewWithoutReleasing)
{
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const ViewId view = rs.Views().AllocateView("onDemand", cam, ViewPurpose::EditorScene,
                                        ViewParticipation::OnDemand);
    rs.Views().SetViewRenderLayerMask(view, GameEngine::Rendering::RenderLayerMask::Default());

    // Visible frame: the pane declares, arming the view for this frame + the next.
    rs.Views().RequestViewFrame(view);
    ASSERT_NE(rs.Views().FindViewDesc(view)->ActiveRenderLayerMask().Bits, 0u)
        << "armed OnDemand view participates while visible";

    // Frame 1 after hide (no re-arm): still fed by the prior request.
    rs.Views().BeginFrame();
    EXPECT_NE(rs.Views().FindViewDesc(view)->ActiveRenderLayerMask().Bits, 0u)
        << "still participates one frame after hide (request covers this frame)";

    // Frame 2 after hide: lapses to dormant. View is NOT released — it is still
    // registered, just contributing zero per-frame work.
    rs.Views().BeginFrame();
    const ViewDesc* lapsed = rs.Views().FindViewDesc(view);
    ASSERT_NE(lapsed, nullptr) << "hidden view stays registered (release is destroy-only)";
    EXPECT_EQ(lapsed->ActiveRenderLayerMask().Bits, 0u) << "lapsed within two frames of hide";

    // A further frame with no re-arm stays dormant — nothing self-arms it.
    rs.Views().BeginFrame();
    const ViewDesc* stillDormant = rs.Views().FindViewDesc(view);
    ASSERT_NE(stillDormant, nullptr);
    EXPECT_EQ(stillDormant->ActiveRenderLayerMask().Bits, 0u)
        << "no re-arm while hidden: stays dormant, no orphan cull loop";
}

// A1.6 (D9) hide -> quick reshow: because a hidden pane lapses instead of
// releasing, the SAME viewId is still registered when the pane reopens. The
// show path reuses it (SceneView/GameView DeclareTargetsRG only Allocate when
// m_ViewId == 0), so a single RequestViewFrame re-arms participation and the
// view renders the next frame — the warm reopen (viewId + HZB history intact).
TEST(ViewRegistryTests, A16_QuickReshowReusesSameViewIdAndRearms)
{
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const ViewId view = rs.Views().AllocateView("onDemand", cam, ViewPurpose::EditorScene,
                                        ViewParticipation::OnDemand);
    rs.Views().SetViewRenderLayerMask(view, GameEngine::Rendering::RenderLayerMask::Default());

    // Visible, then hide -> lapse to dormant (two decrements, no re-arm).
    rs.Views().RequestViewFrame(view);
    rs.Views().BeginFrame();
    rs.Views().BeginFrame();
    ASSERT_EQ(rs.Views().FindViewDesc(view)->ActiveRenderLayerMask().Bits, 0u)
        << "dormant after hide";

    // Reshow: the controller declares again and re-arms. It never re-allocated,
    // so the id is byte-identical to the pre-hide id (warm reopen).
    rs.Views().RequestViewFrame(view);
    const ViewDesc* rearmed = rs.Views().FindViewDesc(view);
    ASSERT_NE(rearmed, nullptr);
    EXPECT_EQ(rearmed->id, view) << "same viewId across hide/reshow (never released)";
    EXPECT_NE(rearmed->ActiveRenderLayerMask().Bits, 0u) << "reshow re-arms participation";

    // Next frame's extraction is fed: still participating after one decrement.
    rs.Views().BeginFrame();
    EXPECT_NE(rs.Views().FindViewDesc(view)->ActiveRenderLayerMask().Bits, 0u)
        << "reshown view renders the next frame";
}

// A1.6 (D9) destroy: release-on-destroy stays mandatory. The controller
// destructor path (DeactivateRenderView -> ReleaseView) actually removes the
// view from the registry, unlike hide which only lapses it.
TEST(ViewRegistryTests, A16_DestroyReleasesViewFromRegistry)
{
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const ViewId view = rs.Views().AllocateView("onDemand", cam, ViewPurpose::EditorScene,
                                        ViewParticipation::OnDemand);
    rs.Views().RequestViewFrame(view);
    ASSERT_NE(rs.Views().FindViewDesc(view), nullptr) << "view registered while alive";

    // Controller teardown releases the view (and then its camera).
    EXPECT_TRUE(rs.Views().ReleaseView(view)) << "destroy releases the view";
    EXPECT_EQ(rs.Views().FindViewDesc(view), nullptr) << "view gone from registry after destroy";
    EXPECT_TRUE(rs.Views().ReleaseCamera(cam)) << "camera releasable once its view is gone";
}

// A Game View whose world has no camera sleeps: it is OnDemand and nothing arms it, so its effective
// layers are None and no extraction, culling slice or pass reads it. With a camera it draws the camera's
// Visible Layers for the frame it is declared in and the next.
TEST(ViewRegistryTests, ACameraLessGameViewSleepsAndACameraGivesItsLayers)
{
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const ViewId view = rs.Views().AllocateView("Game View", cam, ViewPurpose::Game, ViewParticipation::OnDemand);

    DeclareGameCameraView(rs.Views(), view, nullptr);
    EXPECT_EQ(rs.Views().FindViewDesc(view)->ActiveRenderLayerMask(), RenderLayerMask::None())
        << "a camera-less Game View gets no submissions and no culling slice";

    Camera camera{};
    camera.params.VisibleLayers = RenderLayerMask::FromLayer(0) | RenderLayerMask::FromLayer(4);
    DeclareGameCameraView(rs.Views(), view, &camera);
    EXPECT_EQ(rs.Views().FindViewDesc(view)->ActiveRenderLayerMask(), camera.params.VisibleLayers);

    rs.Views().BeginFrame();
    rs.Views().BeginFrame();
    DeclareGameCameraView(rs.Views(), view, nullptr);
    EXPECT_EQ(rs.Views().FindViewDesc(view)->ActiveRenderLayerMask(), RenderLayerMask::None())
        << "the camera went away: the view sleeps again once its last arm lapses";
}

// A camera with World Drawing Paused pauses its Game View: the view draws no layer, so no extraction,
// culling or shadow pass reads it. Clearing the field gives the camera's layers back.
TEST(ViewRegistryTests, ACameraWithWorldDrawingPausedPausesItsGameView)
{
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const ViewId view = rs.Views().AllocateView("Game View", cam, ViewPurpose::Game, ViewParticipation::OnDemand);

    Camera camera{};
    camera.params.VisibleLayers = RenderLayerMask::FromLayer(2);
    camera.params.WorldDrawingPaused = true;
    DeclareGameCameraView(rs.Views(), view, &camera);
    EXPECT_TRUE(rs.Views().FindViewDesc(view)->worldPaused);
    EXPECT_EQ(rs.Views().FindViewDesc(view)->ActiveRenderLayerMask(), RenderLayerMask::None())
        << "a paused view gets no submissions and no culling slice";

    camera.params.WorldDrawingPaused = false;
    DeclareGameCameraView(rs.Views(), view, &camera);
    EXPECT_FALSE(rs.Views().FindViewDesc(view)->worldPaused);
    EXPECT_EQ(rs.Views().FindViewDesc(view)->ActiveRenderLayerMask(), camera.params.VisibleLayers);
}

// A hidden world stays hidden in every Game View of the world whatever camera becomes active, also in
// a view that starts to follow the world later. A view that does not follow a camera, or that follows
// another world, keeps showing its world.
TEST(ViewRegistryTests, AHiddenWorldIsHiddenInEveryGameViewThatFollowsItsActiveCamera)
{
    constexpr uint64 kWorld = 7;
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const ViewId game = rs.Views().AllocateView("Game View", cam, ViewPurpose::Game, ViewParticipation::OnDemand);
    const ViewId scene = rs.Views().AllocateView("Scene View", cam);
    rs.Views().SetViewWorldId(scene, kWorld);
    Camera first{};
    DeclareGameCameraView(rs.Views(), game, &first);
    rs.Views().SetViewWorldId(game, kWorld);

    rs.Views().HoldActiveCameraViewsWorld(kWorld, WorldDrawingHold::Hidden);
    EXPECT_TRUE(rs.Views().FindViewDesc(game)->worldHidden);
    EXPECT_NE(rs.Views().FindViewDesc(game)->ActiveRenderLayerMask(), RenderLayerMask::None())
        << "a hidden view draws its world";
    EXPECT_FALSE(rs.Views().FindViewDesc(scene)->worldHidden);

    Camera second{};
    DeclareGameCameraView(rs.Views(), game, &second);
    EXPECT_TRUE(rs.Views().FindViewDesc(game)->worldHidden) << "a camera made active while hidden shows no world";
    const ViewId later = rs.Views().AllocateView("Later Game View", cam, ViewPurpose::Game, ViewParticipation::OnDemand);
    DeclareGameCameraView(rs.Views(), later, &second);
    rs.Views().SetViewWorldId(later, kWorld);
    EXPECT_TRUE(rs.Views().FindViewDesc(later)->worldHidden) << "a view that follows the world later is hidden too";
    const ViewId other = rs.Views().AllocateView("Other Game View", cam, ViewPurpose::Game, ViewParticipation::OnDemand);
    DeclareGameCameraView(rs.Views(), other, &second);
    rs.Views().SetViewWorldId(other, kWorld + 1);
    EXPECT_FALSE(rs.Views().FindViewDesc(other)->worldHidden) << "a Game View of another world shows its world";

    rs.Views().HoldActiveCameraViewsWorld(kWorld, WorldDrawingHold::None);
    EXPECT_FALSE(rs.Views().FindViewDesc(game)->worldHidden);
    EXPECT_FALSE(rs.Views().FindViewDesc(later)->worldHidden);
}

// A world that a load holds paused stays paused in every Game View of the world, whatever camera becomes active and
// whatever that camera says. At the end of the pause each view takes the value of its camera.
TEST(ViewRegistryTests, AWorldHeldPausedIsPausedInEveryGameViewThatFollowsItsActiveCamera)
{
    constexpr uint64 kWorld = 7;
    RenderServices rs;
    const CameraId cam = rs.Views().AllocateCamera("cam");
    const auto isPaused = [&rs](ViewId view) { return rs.Views().FindViewDesc(view)->worldPaused; };
    const auto addGameView = [&rs, cam](const Camera& camera, uint64 world)
    {
        const ViewId view = rs.Views().AllocateView("Game View", cam, ViewPurpose::Game, ViewParticipation::OnDemand);
        DeclareGameCameraView(rs.Views(), view, &camera);
        rs.Views().SetViewWorldId(view, world);
        return view;
    };
    Camera drawing{};
    Camera pausedByTheGame{};
    pausedByTheGame.params.WorldDrawingPaused = true;
    const ViewId game = addGameView(drawing, kWorld);
    const ViewId scene = rs.Views().AllocateView("Scene View", cam);
    rs.Views().SetViewWorldId(scene, kWorld);

    rs.Views().HoldActiveCameraViewsWorld(kWorld, WorldDrawingHold::Paused);
    EXPECT_TRUE(isPaused(game));
    EXPECT_FALSE(isPaused(scene));
    DeclareGameCameraView(rs.Views(), game, &drawing);
    EXPECT_TRUE(isPaused(game)) << "a camera made active during the pause draws the world";
    rs.Views().SetActiveCameraViewsWorldPaused(kWorld, false);
    EXPECT_TRUE(isPaused(game)) << "extraction resumed the view from its camera";
    const ViewId later = addGameView(drawing, kWorld);
    EXPECT_TRUE(isPaused(later)) << "a view that follows the world later is paused too";
    EXPECT_FALSE(isPaused(addGameView(drawing, kWorld + 1))) << "a Game View of another world draws its world";

    rs.Views().HoldActiveCameraViewsWorld(kWorld, WorldDrawingHold::Hidden);
    DeclareGameCameraView(rs.Views(), game, &drawing);
    EXPECT_FALSE(isPaused(game)) << "a hidden world draws";
    EXPECT_TRUE(rs.Views().FindViewDesc(game)->worldHidden);

    rs.Views().HoldActiveCameraViewsWorld(kWorld, WorldDrawingHold::None);
    DeclareGameCameraView(rs.Views(), game, &drawing);
    DeclareGameCameraView(rs.Views(), later, &pausedByTheGame);
    EXPECT_FALSE(isPaused(game));
    EXPECT_FALSE(rs.Views().FindViewDesc(game)->worldHidden);
    EXPECT_TRUE(isPaused(later)) << "the end of the pause resumed a camera that the game paused";
}

namespace
{
// A view of `purpose` drawing world `worldId` through its own new camera; returns that camera.
CameraId AddWorldView(RenderServices& rs, const char* name, ViewPurpose purpose, uint64 worldId)
{
    const CameraId camera = rs.Views().AllocateCamera(name);
    rs.Views().SetViewWorldId(rs.Views().AllocateView(name, camera, purpose), worldId);
    return camera;
}
} // namespace

// The main camera is the first Game view's, else the first Scene view's, whichever was allocated
// first; a world no view draws has none.
TEST(ViewRegistryTests, TheMainCameraIsTheGameViewsElseTheSceneViews)
{
    RenderServices sceneFirst;
    AddWorldView(sceneFirst, "scene", ViewPurpose::EditorScene, 7);
    const CameraId sceneFirstGame = AddWorldView(sceneFirst, "game", ViewPurpose::Game, 7);
    EXPECT_EQ(sceneFirst.Views().FindMainCameraData(7), sceneFirst.Views().FindCameraData(sceneFirstGame));

    RenderServices gameFirst;
    const CameraId gameFirstGame = AddWorldView(gameFirst, "game", ViewPurpose::Game, 7);
    AddWorldView(gameFirst, "scene", ViewPurpose::EditorScene, 7);
    EXPECT_EQ(gameFirst.Views().FindMainCameraData(7), gameFirst.Views().FindCameraData(gameFirstGame));

    RenderServices gameOnly;
    const CameraId onlyGame = AddWorldView(gameOnly, "game", ViewPurpose::Game, 7);
    EXPECT_EQ(gameOnly.Views().FindMainCameraData(7), gameOnly.Views().FindCameraData(onlyGame));

    RenderServices sceneOnly;
    const CameraId onlyScene = AddWorldView(sceneOnly, "scene", ViewPurpose::EditorScene, 7);
    EXPECT_EQ(sceneOnly.Views().FindMainCameraData(7), sceneOnly.Views().FindCameraData(onlyScene));

    RenderServices otherWorld;
    AddWorldView(otherWorld, "game", ViewPurpose::Game, 9);
    EXPECT_EQ(otherWorld.Views().FindMainCameraData(7), nullptr);
    RenderServices empty;
    EXPECT_EQ(empty.Views().FindMainCameraData(7), nullptr);
}

// The main camera's view draws the world: a view with world id 0 draws every world, and world id 0
// asks for every world.
TEST(ViewRegistryTests, TheMainCameraComesFromAViewThatDrawsTheWorld)
{
    RenderServices rs;
    const CameraId other = AddWorldView(rs, "other world", ViewPurpose::Game, 9);
    const CameraId main = AddWorldView(rs, "world 7", ViewPurpose::Game, 7);
    const CameraId shared = AddWorldView(rs, "every world", ViewPurpose::Game, 0);

    EXPECT_EQ(rs.Views().FindMainCameraData(7), rs.Views().FindCameraData(main));
    EXPECT_EQ(rs.Views().FindMainCameraData(9), rs.Views().FindCameraData(other));
    EXPECT_EQ(rs.Views().FindMainCameraData(3), rs.Views().FindCameraData(shared));
    EXPECT_EQ(rs.Views().FindMainCameraData(0), rs.Views().FindCameraData(other));
}

// Previews, utility captures, a view off the active pipeline and a sleeping view are never the main
// camera, wherever they stand in allocation order; an armed view is.
TEST(ViewRegistryTests, OnlyAViewTakingPartThroughThePipelineIsTheMainCamera)
{
    RenderServices rs;
    AddWorldView(rs, "preview", ViewPurpose::EditorPreview, 7);
    AddWorldView(rs, "capture", ViewPurpose::UtilityCapture, 7);
    const CameraId offPipelineCamera = rs.Views().AllocateCamera("off pipeline");
    const ViewId offPipeline = rs.Views().AllocateView("off pipeline", offPipelineCamera, ViewPurpose::Game);
    rs.Views().SetViewActiveRenderPipeline(offPipeline, false);
    const CameraId sleepingCamera = rs.Views().AllocateCamera("sleeping");
    const ViewId sleeping =
        rs.Views().AllocateView("sleeping", sleepingCamera, ViewPurpose::Game, ViewParticipation::OnDemand);
    const CameraId scene = AddWorldView(rs, "scene", ViewPurpose::EditorScene, 7);
    EXPECT_EQ(rs.Views().FindMainCameraData(7), rs.Views().FindCameraData(scene));

    rs.Views().RequestViewFrame(sleeping);
    EXPECT_EQ(rs.Views().FindMainCameraData(7), rs.Views().FindCameraData(sleepingCamera))
        << "an armed Game view takes part this frame";
}

// A parked Game view that was armed once is not rendered two frames later. The Scene View, armed
// each frame, is rendered. A view off the pipeline is never rendered.
TEST(ViewRegistryTests, AParkedViewIsNotRenderedTwoFramesAfterItsLastRequest)
{
    RenderServices rs;
    const CameraId gameCamera = rs.Views().AllocateCamera("game");
    const ViewId game = rs.Views().AllocateView("Game View", gameCamera, ViewPurpose::Game, ViewParticipation::OnDemand);
    const CameraId sceneCamera = rs.Views().AllocateCamera("scene");
    const ViewId scene =
        rs.Views().AllocateView("Scene View", sceneCamera, ViewPurpose::EditorScene, ViewParticipation::OnDemand);
    const CameraId offCamera = rs.Views().AllocateCamera("off pipeline");
    const ViewId offPipeline = rs.Views().AllocateView("off pipeline", offCamera, ViewPurpose::Game);
    rs.Views().SetViewActiveRenderPipeline(offPipeline, false);

    rs.Views().RequestViewFrame(game);
    for (int frame = 0; frame < 2; ++frame)
    {
        rs.Views().RequestViewFrame(scene);
        rs.Views().BeginFrame();
    }

    EXPECT_FALSE(rs.Views().FindViewDesc(game)->RenderedByPipeline()) << "the parked Game view lapsed";
    EXPECT_TRUE(rs.Views().FindViewDesc(scene)->RenderedByPipeline()) << "the Scene View is armed each frame";
    EXPECT_FALSE(rs.Views().FindViewDesc(offPipeline)->RenderedByPipeline()) << "the pipeline skips this view";
}

// A view draws its world only when it has a camera and an active layer. A paused view has no
// active layer, whatever its layer mask holds.
TEST(ViewRegistryTests, AViewDrawsItsWorldOnlyWithACameraAndAnActiveLayer)
{
    ViewDesc noCamera{};
    noCamera.cameraId = 0;
    EXPECT_FALSE(noCamera.DrawsWorld()) << "a view without a camera has no frustum";

    ViewDesc noLayer{};
    noLayer.cameraId = 1;
    noLayer.renderLayerMask = RenderLayerMask::None();
    EXPECT_FALSE(noLayer.DrawsWorld()) << "a view on no layer draws only its clear";

    ViewDesc paused{};
    paused.cameraId = 1;
    paused.worldPaused = true;
    EXPECT_FALSE(paused.DrawsWorld()) << "a paused view draws only its clear";

    ViewDesc both{};
    both.cameraId = 1;
    EXPECT_TRUE(both.DrawsWorld()) << "a view with a camera on every layer draws its world";
}

// A view of world 7 draws world 7 and not world 8. A view of world 0 draws every world, and a caller
// that asks for world 0 matches every view.
TEST(ViewRegistryTests, AViewDrawsItsOwnWorldOrEveryWorldWithWorldIdZero)
{
    ViewDesc ofSeven{};
    ofSeven.worldId = 7;
    EXPECT_TRUE(ofSeven.DrawsWorldId(7));
    EXPECT_FALSE(ofSeven.DrawsWorldId(8)) << "a view of another world";
    EXPECT_TRUE(ofSeven.DrawsWorldId(0)) << "world 0 asks for every view";

    ViewDesc ofEvery{};
    ofEvery.worldId = 0;
    EXPECT_TRUE(ofEvery.DrawsWorldId(8)) << "a view with world id 0 draws every world";
}

namespace
{
// A view whose camera stands at `eye` and looks along +Z.
ViewId AddViewAt(RenderServices& rs, const char* name, ViewPurpose purpose, ViewParticipation participation,
                 const Mathematics::Vector3& eye)
{
    const CameraId camera = rs.Views().AllocateCamera(name);
    CameraData data{};
    data.view = Mathematics::MakeLookAtLH(eye, eye + Mathematics::Vector3{0.0f, 0.0f, 1.0f},
                                          Mathematics::Vector3{0.0f, 1.0f, 0.0f});
    data.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0f, 1.5f, 0.5f, 100.0f);
    data.cameraPos = Mathematics::Vector4{eye.x, eye.y, eye.z, 0.0f};
    rs.Views().SetCameraData(camera, ::GameEngine::Tests::TestCameraWithEye(data), {0.5f, 100.0f});
    return rs.Views().AllocateView(name, camera, purpose, participation);
}
} // namespace

// The terrain collects only the views the pipeline renders: of a parked Game view, a view off the
// pipeline and an armed Scene View, it collects one camera, the Scene View's.
TEST(ViewRegistryTests, TheTerrainCollectsOnlyTheRenderedSceneView)
{
    RenderServices rs;
    const ViewId game =
        AddViewAt(rs, "Game View", ViewPurpose::Game, ViewParticipation::OnDemand, {100.0f, 5.0f, 0.0f});
    const ViewId offPipeline =
        AddViewAt(rs, "off pipeline", ViewPurpose::Game, ViewParticipation::Always, {200.0f, 5.0f, 0.0f});
    rs.Views().SetViewActiveRenderPipeline(offPipeline, false);
    const ViewId scene =
        AddViewAt(rs, "Scene View", ViewPurpose::EditorScene, ViewParticipation::OnDemand, {0.0f, 1000.0f, 0.0f});

    rs.Views().RequestViewFrame(game);
    for (int frame = 0; frame < 2; ++frame)
    {
        rs.Views().RequestViewFrame(scene);
        rs.Views().BeginFrame();
    }

    TerrainECS::TerrainRenderedViews rendered;
    rendered.Collect(rs.Views(), 0);
    ASSERT_EQ(rendered.PageCameras.size(), 1u) << "the parked view and the view off the pipeline request no page";
    EXPECT_NEAR(rendered.PageCameras[0].Position.Y, 1000.0, 1e-3);
    EXPECT_EQ(rendered.CameraEyes.size(), 1u);
}

// The terrain streams around each view's exact eye: 300 km out, a turned view whose eye is not a 32-bit
// value is collected within 1 mm of its eye.
TEST(ViewRegistryTests, TheTerrainCollectsTheExactEyeOfAView300KilometersOut)
{
    RenderServices rs;
    const Mathematics::WorldPosition eye{299519.99, 120.0, 300000.01};
    const Mathematics::Vector3 eye32 = eye - Mathematics::WorldPosition{};
    CameraData data{};
    data.view = Mathematics::MakeLookAtLH(eye32, eye32 + Mathematics::Vector3{0.6f, -0.2f, 0.8f},
                                          Mathematics::Vector3{0.0f, 1.0f, 0.0f});
    data.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0f, 1.5f, 0.5f, 100.0f);
    data.viewProj = data.proj * data.view;
    SetCameraEye(data, eye);
    const CameraId camera = rs.Views().AllocateCamera("far");
    rs.Views().SetCameraData(camera, data, {0.5f, 100.0f});
    rs.Views().AllocateView("far", camera, ViewPurpose::Game);
    rs.Views().BeginFrame();
    rs.Views().BeginFrame();

    TerrainECS::TerrainRenderedViews rendered;
    rendered.Collect(rs.Views(), 0);
    ASSERT_EQ(rendered.CameraEyes.size(), 1u);
    EXPECT_NEAR(rendered.CameraEyes[0].X, eye.X, 1e-3);
    EXPECT_NEAR(rendered.CameraEyes[0].Y, eye.Y, 1e-3);
    EXPECT_NEAR(rendered.CameraEyes[0].Z, eye.Z, 1e-3);
    // The 32-bit point of the surface pages' wedges is that eye rounded once.
    ASSERT_EQ(rendered.PageCameras.size(), 1u);
    const Mathematics::Vector3 rounded = rendered.CameraEyes[0] - Mathematics::WorldPosition{};
    EXPECT_EQ(rendered.PageCameras[0].Position, Mathematics::WorldPosition::FromVector3(rounded));
}

// A game with two views the pipeline renders (a split screen) requests terrain pages for both.
TEST(ViewRegistryTests, TwoAlwaysViewsAreBothRendered)
{
    RenderServices rs;
    const ViewId left = rs.Views().AllocateView("left", rs.Views().AllocateCamera("left"), ViewPurpose::Game);
    const ViewId right = rs.Views().AllocateView("right", rs.Views().AllocateCamera("right"), ViewPurpose::Game);
    rs.Views().BeginFrame();
    rs.Views().BeginFrame();

    EXPECT_TRUE(rs.Views().FindViewDesc(left)->RenderedByPipeline());
    EXPECT_TRUE(rs.Views().FindViewDesc(right)->RenderedByPipeline());
}

// The terrain collects only the views that draw its world's terrain: of an armed Scene View of the scene, a
// bookmark preview of the scene, a thumbnail view of its own world and an armed capture view on every world, it
// collects the cameras of the Scene View and the bookmark preview.
TEST(ViewRegistryTests, TheTerrainCollectsTheScenePreviewButNoThumbnailAndNoCaptureView)
{
    constexpr uint64 kSceneWorld = 7;
    constexpr uint64 kThumbnailWorld = 8;
    RenderServices rs;
    const ViewId scene =
        AddViewAt(rs, "Scene View", ViewPurpose::EditorScene, ViewParticipation::OnDemand, {0.0f, 1000.0f, 0.0f});
    rs.Views().SetViewWorldId(scene, kSceneWorld);
    // As the bookmark preview sets its view up: a preview of the scene's world.
    const ViewId bookmark = AddViewAt(rs, "Bookmark Preview", ViewPurpose::EditorPreview, ViewParticipation::OnDemand,
                                      {0.0f, 500.0f, 0.0f});
    rs.Views().SetViewWorldId(bookmark, kSceneWorld);
    // As the model thumbnail sets its view up: a preview of its own world that the pipeline switch keeps on.
    const ViewId thumbnail = AddViewAt(rs, "Editor Model Thumbnail View", ViewPurpose::EditorPreview,
                                       ViewParticipation::OnDemand, {100.0f, 5.0f, 0.0f});
    rs.Views().SetViewWorldId(thumbnail, kThumbnailWorld);
    // As the far representation bake sets its view up: a capture with no world id.
    const ViewId capture =
        AddViewAt(rs, "FarBake.View", ViewPurpose::UtilityCapture, ViewParticipation::OnDemand, {200.0f, 5.0f, 0.0f});

    rs.Views().RequestViewFrame(scene);
    rs.Views().RequestViewFrame(bookmark);
    rs.Views().RequestViewFrame(thumbnail);
    rs.Views().RequestViewFrame(capture);
    rs.Views().BeginFrame();

    TerrainECS::TerrainRenderedViews rendered;
    rendered.Collect(rs.Views(), kSceneWorld);
    ASSERT_EQ(rendered.CameraEyes.size(), 2u)
        << "the bookmark preview requests no terrain page, or a thumbnail or a capture view requests some";
    EXPECT_NEAR(rendered.CameraEyes[0].Y, 1000.0, 1e-3);
    EXPECT_NEAR(rendered.CameraEyes[1].Y, 500.0, 1e-3);
    EXPECT_EQ(rendered.PageCameras.size(), 2u);
}

// The terrain streams out to the far clip that the camera's owner set: a reverse-Z camera that clips at 5 km
// gives a far clip of 5 km, past the 1 km default.
TEST(ViewRegistryTests, TheTerrainFarClipIsTheCamerasCullingRange)
{
    constexpr float32 kFar = 5000.0f;
    RenderServices rs;
    const CameraId camera = rs.Views().AllocateCamera("far clip");
    CameraData data{};
    data.view = Mathematics::MakeLookAtLH(Mathematics::Vector3{}, Mathematics::Vector3{0.0f, 0.0f, 1.0f},
                                          Mathematics::Vector3{0.0f, 1.0f, 0.0f});
    data.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0f, 1.5f, 0.5f, kFar);
    rs.Views().SetCameraData(camera, ::GameEngine::Tests::TestCameraWithEye(data), {0.5f, kFar});
    rs.Views().AllocateView("far clip", camera, ViewPurpose::Game);
    rs.Views().BeginFrame();

    TerrainECS::TerrainRenderedViews rendered;
    rendered.Collect(rs.Views(), 0);
    ASSERT_EQ(rendered.CameraEyes.size(), 1u);
    EXPECT_EQ(rendered.MaxFarClip, kFar);
}

// A refill of the terrain's views keeps nothing of the last views: a 5 km view 300 km out that looks off +Z sets
// every field away from its default; with that view off the pipeline, every field is its default again.
TEST(ViewRegistryTests, ARefillOfTheTerrainViewsKeepsNothingOfTheLastViews)
{
    constexpr float32 kFar = 5000.0f;
    RenderServices rs;
    const Mathematics::WorldPosition eye{299519.99, 120.0, 300000.01};
    const Mathematics::Vector3 eye32 = eye - Mathematics::WorldPosition{};
    CameraData data{};
    data.view = Mathematics::MakeLookAtLH(eye32, eye32 + Mathematics::Vector3{0.6f, -0.2f, 0.8f},
                                          Mathematics::Vector3{0.0f, 1.0f, 0.0f});
    data.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0f, 1.5f, 0.5f, kFar);
    data.viewProj = data.proj * data.view;
    SetCameraEye(data, eye);
    const CameraId camera = rs.Views().AllocateCamera("far");
    rs.Views().SetCameraData(camera, data, {0.5f, kFar});
    const ViewId view = rs.Views().AllocateView("far", camera, ViewPurpose::Game);
    rs.Views().BeginFrame();
    TerrainECS::TerrainRenderedViews rendered;
    rendered.Collect(rs.Views(), 0);
    const TerrainECS::TerrainRenderedViews defaults;
    ASSERT_EQ(rendered.CameraEyes.size(), 1u);
    ASSERT_EQ(rendered.ViewIds.size(), 1u);
    ASSERT_EQ(rendered.PageCameras.size(), 1u);
    ASSERT_NE(rendered.Direction.x, defaults.Direction.x);
    ASSERT_NE(rendered.Direction.z, defaults.Direction.z);
    ASSERT_NE(rendered.MaxFarClip, defaults.MaxFarClip);
    ASSERT_NE(rendered.PageFocalScale, defaults.PageFocalScale);
    ASSERT_NE(rendered.RenderOriginSector, defaults.RenderOriginSector);

    rs.Views().SetViewActiveRenderPipeline(view, false);
    rs.Views().BeginFrame();
    rendered.Collect(rs.Views(), 0);
    EXPECT_EQ(rendered.CameraEyes.size(), 0u);
    EXPECT_EQ(rendered.ViewIds.size(), 0u);
    EXPECT_EQ(rendered.PageCameras.size(), 0u);
    EXPECT_EQ(rendered.Direction.x, defaults.Direction.x);
    EXPECT_EQ(rendered.Direction.y, defaults.Direction.y);
    EXPECT_EQ(rendered.Direction.z, defaults.Direction.z);
    EXPECT_EQ(rendered.MaxFarClip, defaults.MaxFarClip);
    EXPECT_EQ(rendered.PageFocalScale, defaults.PageFocalScale);
    EXPECT_EQ(rendered.RenderOriginSector.x, defaults.RenderOriginSector.x);
    EXPECT_EQ(rendered.RenderOriginSector.z, defaults.RenderOriginSector.z);
}

// The derived near and culling range are the ranges the owner set, not values read from the
// projection matrix: a matrix built for 0.5..100 m with ranges 0.25..300 m derives 0.25 and 300.
TEST(ViewRegistryTests, TheDerivedCameraTakesTheCarriedRangesNotTheMatrix)
{
    RenderServices rs;
    const CameraId camera = rs.Views().AllocateCamera("camera");
    const ViewId view = rs.Views().AllocateView("view", camera, ViewPurpose::Game);
    CameraData data{};
    data.proj = Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0f, 1.5f, 0.5f, 100.0f);
    data.viewProj = data.proj;
    rs.Views().SetCameraData(camera, ::GameEngine::Tests::TestCameraWithEye(data), {0.25f, 300.0f});

    const CameraRanges ranges = rs.Views().ResolveCameraRanges(view);
    EXPECT_EQ(ranges.Near, 0.25f);
    EXPECT_EQ(ranges.CullingRange, 300.0f);
    const CameraDerivedData derived = DeriveCameraData(*rs.Views().FindCameraData(camera), ranges);
    EXPECT_EQ(derived.NearPlane, 0.25f);
    EXPECT_EQ(derived.FarPlane, 300.0f);

    ASSERT_TRUE(rs.Views().ReleaseView(view));
    ASSERT_TRUE(rs.Views().ReleaseCamera(camera));
    EXPECT_EQ(rs.Views().FindCameraRanges(camera).CullingRange, 0.0f);
}

// A camera 125 km from the origin that moves 0.1 m/s (1.67 mm per frame at 60 Hz) moves on every
// frame: the eye goes from the entity's double position to the rebased view without a float step.
TEST(ViewRegistryTests, ACameraAt125KmMovingATenthOfAMeterPerSecondMovesOnEveryFrame)
{
    RenderServices rs;
    const CameraId camera = rs.Views().AllocateCamera("camera");
    const ViewId view = rs.Views().AllocateView("view", camera, ViewPurpose::Game);
    constexpr double kStartX = 125000.0;
    constexpr double kStepMeters = 0.1 / 60.0;
    float32 previousTranslationX = 0.0f;
    for (int32 frame = 0; frame <= 10; ++frame)
    {
        const Mathematics::WorldPosition eye{kStartX + kStepMeters * frame, 2.0, 0.0};
        const Components::Transform pose =
            Components::Transform::FromTRS(eye, Mathematics::Quaternion{}, Mathematics::Vector3{1.0f, 1.0f, 1.0f});
        Camera active{};
        active.SetPose(pose.ToMatrix4x4(Mathematics::Vector3{}), eye);
        rs.Views().SetCameraData(camera, active.ToCameraData(1.0f), active.ToCameraRanges());
        const float32 translationX = rs.Views().ResolveCameraData(view).viewRel[3][0];
        if (frame > 0)
        {
            EXPECT_NE(translationX, previousTranslationX) << "frame " << frame;
        }
        previousTranslationX = translationX;
    }
}

// A view that sets a strategy of the kind it holds, as a host does each frame, selects nothing new: the
// handlers hear a strategy only when the view held none or one of another type.
TEST(ViewRegistryTests, ACullingStrategyOfTheKindTheViewHoldsCallsNoHandler)
{
    RenderServices rs;
    int selections = 0;
    const ScopedSubscription subscription =
        rs.Views().RegisterCullingStrategySelected([&selections](const ICullingStrategy&) { ++selections; });
    const ViewId view = rs.Views().AllocateView("view", rs.Views().AllocateCamera("cam"));

    rs.Views().SetViewCullingStrategy(view, std::make_shared<HzbCullingStrategy>());
    rs.Views().SetViewCullingStrategy(view, std::make_shared<HzbCullingStrategy>());
    EXPECT_EQ(selections, 1) << "a second occlusion strategy is the kind the view holds";
    rs.Views().SetViewCullingStrategy(view, std::make_shared<NoneCullingStrategy>());
    EXPECT_EQ(selections, 2) << "another type is a new selection";
    rs.Views().SetViewCullingStrategy(view, nullptr);
    rs.Views().SetViewCullingStrategy(view, std::make_shared<HzbCullingStrategy>());
    EXPECT_EQ(selections, 3) << "a view of the default strategy selects again";
}

// A turned game camera gives back the eye it was set with, bit for bit, through the registry's record and its
// copy: near the origin, in a sector above it and 300 km out. The surface pages' wedges read that eye rounded once.
TEST(ViewRegistryTests, EveryCopyOfACameraCarriesTheEyeItWasSetWith)
{
    const Mathematics::Quaternion rotation =
        Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3{0.0f, 1.0f, 0.0f}, Mathematics::ToRadians(30.0f)) *
        Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3{1.0f, 0.0f, 0.0f}, Mathematics::ToRadians(-20.0f));
    const Mathematics::WorldPosition eyes[] = {{300.0001, 2.0, -40.0}, {12.37, 600.21, -19.83},
                                               {300012.37, 6.21, 299980.13}};
    for (const Mathematics::WorldPosition& eye : eyes)
    {
        RenderServices rs;
        const CameraId camera = rs.Views().AllocateCamera("camera");
        const ViewId view = rs.Views().AllocateView("view", camera, ViewPurpose::EditorScene);
        const Components::Transform pose =
            Components::Transform::FromTRS(eye, rotation, Mathematics::Vector3{1.0f, 1.0f, 1.0f});
        Camera active{};
        active.SetPose(pose.ToMatrix4x4(Mathematics::Vector3{}), eye);
        rs.Views().SetCameraData(camera, active.ToCameraData(1.5f), active.ToCameraRanges());
        rs.Views().BeginFrame();

        const Mathematics::WorldPosition resolved = CameraEye(rs.Views().ResolveCameraData(view));
        const Mathematics::WorldPosition stored = CameraEye(*rs.Views().FindCameraData(camera));
        EXPECT_EQ(resolved, eye) << "eye x " << eye.X;
        EXPECT_EQ(stored, eye) << "eye x " << eye.X;

        const CameraData& data = *rs.Views().FindCameraData(camera);
        TerrainECS::TerrainRenderedViews rendered;
        rendered.Collect(rs.Views(), 0);
        ASSERT_EQ(rendered.PageCameras.size(), 1u);
        const Mathematics::Vector3 cameraPos{data.cameraPos.x, data.cameraPos.y, data.cameraPos.z};
        EXPECT_EQ(rendered.PageCameras[0].Position, Mathematics::WorldPosition::FromVector3(cameraPos))
            << "eye x " << eye.X;
    }
}
