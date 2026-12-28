// CascadeMotionSchedulerTests — the camera-motion round-robin budget
// (GE_SHADOW_MOTION_CAP lane). Pure CPU: no device, no RenderServices.
// Covers cap-off, correctness-class bypass (every dirty cause), nearest-first
// budget selection, the staleness bound (defer allowed only while content
// drift <= maxAge), unknown-content protection, and the steady-state cycles
// for cap 2 / maxAge 2. Camera motion: forced renders take the budget,
// {0,1},{0,1},{2,3}, 2.00 renders per frame. Caster deformation: forced
// renders go on top of the budget, never evict a nearer cascade and share no
// frame, {0,1},{0,1,2},{0,1,3}, 2.67 renders per frame.
#include "Engine/Rendering/CascadeMotionScheduler.h"
#include "Engine/Rendering/CascadeShadowCache.h"
#include "Engine/Rendering/ShadowMapRenderFeature.h"
#include "Mathematics/VectorOps.h"

#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <bit>
#include <cstdint>
#include <iterator>

using GameEngine::Engine::Renderer::CascadeCacheDirtyCause;
using GameEngine::Engine::Renderer::CascadeFrameData;
using GameEngine::Engine::Renderer::ShadowMapRenderFeature;
using GameEngine::Engine::Renderer::CascadeMotionScheduler;
using GameEngine::Engine::Renderer::CascadeMotionSource;
using GameEngine::Engine::Renderer::CascadeUpdateClass;
using GameEngine::Engine::Renderer::ClassifyCascadeDirtyCause;
using GameEngine::Engine::Renderer::ClassifyCascadePair;
using GameEngine::Engine::Renderer::IsCameraMotionPair;

namespace
{

constexpr uint32_t kView = 3;
constexpr uint32_t kN = CascadeMotionScheduler::kMaxCascades;
using Classes = std::array<CascadeUpdateClass, kN>;
using Staleness = std::array<uint64_t, kN>;

Classes AllMotion()
{
    Classes c{};
    c.fill(CascadeUpdateClass::Motion);
    return c;
}

// Drives consecutive frames the way the feature does: content stamps advance
// for rendered slots, deferred slots keep theirs, and staleness is recomputed
// from ground truth each frame.
struct SchedulerDriver
{
    CascadeMotionScheduler Scheduler;
    uint64_t Frame = 100; // arbitrary start
    std::array<uint64_t, kN> ContentStamp{};

    SchedulerDriver()
    {
        // All content freshly rendered on the frame before the first plan.
        ContentStamp.fill(Frame);
    }

    // A turning light: each cascade's need grows by NeedPerFrame for every frame since it was drawn.
    std::array<float, kN> NeedPerFrame{};
    uint32_t CameraStillMask = 0;

    uint32_t Plan(const Classes& classes, uint32_t cap, uint32_t maxAge,
                  uint32_t numCascades = kN,
                  CascadeMotionSource source = CascadeMotionSource::Camera)
    {
        ++Frame;
        Staleness s{};
        CascadeMotionScheduler::LightTurn turn{};
        turn.CameraStillMask = CameraStillMask;
        for (uint32_t c = 0; c < kN; ++c)
        {
            s[c] = Frame - ContentStamp[c];
            turn.NeedTexels[c] = NeedPerFrame[c] * static_cast<float>(s[c]);
        }
        const uint32_t mask =
            Scheduler.PlanFrame(kView, numCascades, classes, s, turn, cap, maxAge, source).DeferMask;
        for (uint32_t c = 0; c < numCascades; ++c)
        {
            // Rendered or cache-skipped (Cached == byte-identical content)
            // slots refresh their stamp; deferred slots keep it.
            if ((mask & (1u << c)) == 0)
                ContentStamp[c] = Frame;
        }
        return mask;
    }
};

TEST(CascadeMotionScheduler, CapZeroNeverDefers)
{
    SchedulerDriver drv;
    for (int i = 0; i < 8; ++i)
        EXPECT_EQ(drv.Plan(AllMotion(), /*cap=*/0, /*maxAge=*/2), 0u);
}

TEST(CascadeMotionScheduler, CorrectnessClassesNeverDefer)
{
    // Every non-motion cause maps to Correctness and must never defer, no
    // matter how tight the cap.
    const CascadeCacheDirtyCause correctness[] = {
        CascadeCacheDirtyCause::FirstRender,       CascadeCacheDirtyCause::ContributorPresent,
        CascadeCacheDirtyCause::ExecUnderDraw,     CascadeCacheDirtyCause::ContributorChanged,
        CascadeCacheDirtyCause::PhysicalChanged,   CascadeCacheDirtyCause::CasterContentChanged,
        CascadeCacheDirtyCause::ConfigChanged,     CascadeCacheDirtyCause::CullNotSettled,
    };
    for (const auto cause : correctness)
        EXPECT_EQ(ClassifyCascadeDirtyCause(cause), CascadeUpdateClass::Correctness);
    EXPECT_EQ(ClassifyCascadeDirtyCause(CascadeCacheDirtyCause::Cached),
              CascadeUpdateClass::Cached);
    EXPECT_EQ(ClassifyCascadeDirtyCause(CascadeCacheDirtyCause::CameraChanged),
              CascadeUpdateClass::Motion);
    EXPECT_EQ(ClassifyCascadeDirtyCause(CascadeCacheDirtyCause::CascadeFitChanged),
              CascadeUpdateClass::Motion);
    EXPECT_EQ(ClassifyCascadeDirtyCause(CascadeCacheDirtyCause::CasterDeformed),
              CascadeUpdateClass::Motion);

    SchedulerDriver drv;
    Classes c{};
    c.fill(CascadeUpdateClass::Correctness);
    for (int i = 0; i < 4; ++i)
        EXPECT_EQ(drv.Plan(c, /*cap=*/1, /*maxAge=*/2), 0u);
}

TEST(CascadeMotionScheduler, CachedSlotsNeitherDeferNorConsumeBudget)
{
    SchedulerDriver drv;
    Classes c{};
    c.fill(CascadeUpdateClass::Cached);
    c[3] = CascadeUpdateClass::Motion;
    // Budget 1 goes entirely to the single motion slot: nothing defers.
    EXPECT_EQ(drv.Plan(c, /*cap=*/1, /*maxAge=*/2), 0u);
}

TEST(CascadeMotionScheduler, NearestFirstWithinBudget)
{
    SchedulerDriver drv;
    // First motion frame, cap 2: cascades 0 and 1 render, 2 and 3 defer.
    EXPECT_EQ(drv.Plan(AllMotion(), /*cap=*/2, /*maxAge=*/2), 0b1100u);
}

TEST(CascadeMotionScheduler, SteadyStateCycleCap2MaxAge2)
{
    SchedulerDriver drv;
    // Camera motion: {0,1},{0,1},{2,3} repeating, 2 renders per frame, far
    // cascades at most 2 frames stale, near at most 1.
    const uint32_t expected[] = {0b1100u, 0b1100u, 0b0011u,
                                 0b1100u, 0b1100u, 0b0011u,
                                 0b1100u, 0b1100u, 0b0011u};
    for (size_t i = 0; i < std::size(expected); ++i)
        EXPECT_EQ(drv.Plan(AllMotion(), /*cap=*/2, /*maxAge=*/2), expected[i]) << "frame " << i;
}

TEST(CascadeMotionScheduler, StalenessBoundHolds)
{
    for (const CascadeMotionSource source :
         {CascadeMotionSource::Camera, CascadeMotionSource::CasterDeformation})
    {
        SchedulerDriver drv;
        constexpr uint32_t kMaxAge = 2;
        for (int i = 0; i < 60; ++i)
        {
            const uint32_t mask = drv.Plan(AllMotion(), /*cap=*/2, kMaxAge, kN, source);
            for (uint32_t c = 0; c < kN; ++c)
            {
                if (mask & (1u << c))
                {
                    // A deferred slot's sampled content drift never exceeds maxAge.
                    EXPECT_LE(drv.Frame - drv.ContentStamp[c], kMaxAge)
                        << "cascade " << c << " frame " << i;
                }
            }
            const uint32_t renders = kN - std::popcount(mask);
            EXPECT_LE(renders, kN);
        }
    }
}

TEST(CascadeMotionScheduler, ForcedRendersNeverEvictNearCascades)
{
    SchedulerDriver drv;
    // Caster deformation, the cap-2 cycle: frame 1 defers {2,3}; frames 2 and
    // 3 render one of them each on top of the budget, and {0,1} still render.
    constexpr CascadeMotionSource kDeformation = CascadeMotionSource::CasterDeformation;
    EXPECT_EQ(drv.Plan(AllMotion(), 2, 2, kN, kDeformation), 0b1100u);
    EXPECT_EQ(drv.Plan(AllMotion(), 2, 2, kN, kDeformation), 0b1000u);
    EXPECT_EQ(drv.Plan(AllMotion(), 2, 2, kN, kDeformation), 0b0100u);
    const auto& stats = drv.Scheduler.GetStats(kView);
    EXPECT_EQ(stats.ForcedBeyondCap, 2u);
    EXPECT_EQ(stats.ForcedByAge, 1u) << "cascade 2 rendered a frame before the bound";
    EXPECT_EQ(stats.Deferred, 4u);
}

// Vegetation sway is a CasterDeformed cause on every cascade every frame at a
// still camera. The highest-density cascades show a held frame most, so the
// round-robin never defers cascades 0 and 1 for it; 2 and 3 share the rest.
TEST(CascadeMotionScheduler, DeformationNeverDefersTheNearCascades)
{
    SchedulerDriver drv;
    Classes deformed{};
    deformed.fill(ClassifyCascadeDirtyCause(CascadeCacheDirtyCause::CasterDeformed));
    constexpr int kFrames = 30;
    uint32_t renders = 0;
    for (int i = 0; i < kFrames; ++i)
    {
        const uint32_t mask = drv.Plan(deformed, /*cap=*/2, /*maxAge=*/2, kN,
                                       CascadeMotionSource::CasterDeformation);
        EXPECT_EQ(mask & 0b0011u, 0u) << "a near cascade deferred at frame " << i;
        renders += kN - std::popcount(mask);
    }
    EXPECT_EQ(renders, 80u) << "{0,1},{0,1,2},{0,1,3}: 8 renders in every 3 frames";
}

// The far cascades wait the same number of frames, so what draws both in one
// frame would keep them together in every third frame, the most costly one.
TEST(CascadeMotionScheduler, FarCascadesUnderDeformationShareNoFrame)
{
    constexpr uint32_t kFar = 0b1100u;
    constexpr int kFrames = 30;
    enum class Jump { None, EveryCascadeRenders, CameraMoves };
    for (const Jump jump : {Jump::None, Jump::EveryCascadeRenders, Jump::CameraMoves})
    {
        SCOPED_TRACE(static_cast<int>(jump));
        SchedulerDriver drv; // starts with both far cascades drawn in one frame
        const auto sway = [&drv] {
            return ~drv.Plan(AllMotion(), /*cap=*/2, /*maxAge=*/2, kN, CascadeMotionSource::CasterDeformation) & kFar;
        };
        if (jump != Jump::None)
        {
            for (int i = 0; i < 7; ++i)
                sway();
            Classes correctness{};
            correctness.fill(CascadeUpdateClass::Correctness);
            if (jump == Jump::EveryCascadeRenders)
                drv.Plan(correctness, 2, 2, kN, CascadeMotionSource::CasterDeformation);
            for (int i = 0; jump == Jump::CameraMoves && i < 5; ++i)
                drv.Plan(AllMotion(), 2, 2, kN, CascadeMotionSource::Camera);
            sway(); // the frame after a camera move may find both past the bound
        }
        std::array<int, kN> renders{};
        for (int i = 0; i < kFrames; ++i)
        {
            const uint32_t drawn = sway();
            EXPECT_NE(drawn, kFar) << "both far cascades render in frame " << i;
            for (uint32_t c = 2; c < kN; ++c)
                renders[c] += static_cast<int>(drawn >> c & 1u);
        }
        EXPECT_EQ(renders[2], kFrames / 3);
        EXPECT_EQ(renders[3], kFrames / 3);
    }
}

// A cap of 1 defers three cascades: each gets a frame of its own, {0,1}, {0,2}, {0,3}.
TEST(CascadeMotionScheduler, ThreeDeferredCascadesUnderDeformationShareNoFrameAfterTheStart)
{
    SchedulerDriver drv;
    const auto rendered = [&drv] {
        return ~drv.Plan(AllMotion(), /*cap=*/1, /*maxAge=*/2, kN, CascadeMotionSource::CasterDeformation) & 0b1111u;
    };
    for (int i = 0; i < 6; ++i)
        rendered(); // the start finds all three due together
    uint32_t seen = 0;
    for (int i = 0; i < 9; ++i)
    {
        const uint32_t mask = rendered();
        EXPECT_EQ(std::popcount(mask), 2) << "frame " << i << " renders the nearest cascade and one other";
        EXPECT_NE(mask & 1u, 0u);
        seen |= mask;
    }
    EXPECT_EQ(seen, 0b1111u);
}

// Under camera motion a held cascade stays world-correct through its own fit,
// so the cap holds: the far cascades' forced frame holds cascades 0 and 1.
TEST(CascadeMotionScheduler, CameraMotionKeepsTheBudget)
{
    SchedulerDriver drv;
    constexpr int kFrames = 30;
    uint32_t renders = 0;
    uint32_t nearHeld = 0;
    for (int i = 0; i < kFrames; ++i)
    {
        const uint32_t mask = drv.Plan(AllMotion(), /*cap=*/2, /*maxAge=*/2, kN,
                                       CascadeMotionSource::Camera);
        renders += kN - std::popcount(mask);
        if ((mask & 0b0011u) == 0b0011u)
            ++nearHeld;
    }
    EXPECT_EQ(renders, 60u) << "{0,1},{0,1},{2,3}: 2 renders per frame";
    EXPECT_EQ(nearHeld, 10u) << "cascades 0 and 1 held one frame in three";
}

TEST(CascadeMotionScheduler, ForcedBurstMayExceedCap)
{
    SchedulerDriver drv;
    // cap 1: cascade 0 monopolizes the budget until 1..3 all hit the bound,
    // then ALL of them render the same frame — the staleness bound is the
    // contract, the cap is best-effort.
    EXPECT_EQ(drv.Plan(AllMotion(), 1, 2), 0b1110u);
    EXPECT_EQ(drv.Plan(AllMotion(), 1, 2), 0b1110u);
    const uint32_t mask = drv.Plan(AllMotion(), 1, 2);
    EXPECT_EQ(mask & 0b1110u, 0u) << "all three stale cascades must render";
    const auto& stats = drv.Scheduler.GetStats(kView);
    EXPECT_GT(stats.ForcedByAge, 0u);
    EXPECT_GT(stats.ForcedBeyondCap, 0u);
}

TEST(CascadeMotionScheduler, UnknownContentNeverDefers)
{
    CascadeMotionScheduler sched;
    Staleness s{};
    s.fill(CascadeMotionScheduler::kStalenessUnknown);
    // No committed content (cold start, post-invalidate, hidden-view regrow):
    // everything renders regardless of the cap.
    const auto plan = sched.PlanFrame(kView, kN, AllMotion(), s, CascadeMotionScheduler::LightTurn{}, /*cap=*/1,
                                      /*maxAge=*/2, CascadeMotionSource::Camera);
    EXPECT_EQ(plan.DeferMask, 0u);
}

TEST(CascadeMotionScheduler, StaleContentAfterGapForcesRender)
{
    SchedulerDriver drv;
    // Simulate a view hidden for 50 frames: stamps freeze, frame advances.
    drv.Frame += 50;
    // Content is 51 frames old on reappearance — nothing may defer against it.
    EXPECT_EQ(drv.Plan(AllMotion(), /*cap=*/2, /*maxAge=*/2), 0u);
    // The very next frame the cycle re-arms normally.
    EXPECT_EQ(drv.Plan(AllMotion(), /*cap=*/2, /*maxAge=*/2), 0b1100u);
}

TEST(CascadeMotionScheduler, ReducedCascadeCountIgnoresUpperSlots)
{
    SchedulerDriver drv;
    // Two active cascades and cap 2: nothing defers, upper slots untouched.
    EXPECT_EQ(drv.Plan(AllMotion(), /*cap=*/2, /*maxAge=*/2, /*numCascades=*/2), 0u);
}

TEST(CascadeMotionScheduler, DeferredStatsAccumulate)
{
    SchedulerDriver drv;
    drv.Plan(AllMotion(), 2, 2);
    const auto& stats = drv.Scheduler.GetStats(kView);
    EXPECT_EQ(stats.Deferred, 2u);
    EXPECT_EQ(drv.Scheduler.GetStats(kView + 99).Deferred, 0u); // unknown view = zero stats
}

TEST(CascadeMotionScheduler, ACancelledDeferralIsNotCountedAsDeferred)
{
    // The feature cancels a planned deferral whose held depth misses a place that the frame reads; that slot renders.
    SchedulerDriver drv;
    drv.Plan(AllMotion(), 2, 2);
    drv.Scheduler.CancelDeferral(kView);
    EXPECT_EQ(drv.Scheduler.GetStats(kView).Deferred, 1u);
    drv.Scheduler.CancelDeferral(kView + 99); // an unknown view has nothing to take back
    EXPECT_EQ(drv.Scheduler.GetStats(kView + 99).Deferred, 0u);
}

TEST(CascadeMotionScheduler, TintPairLockstepGate)
{
    // Transmission-visibility gap, then reappearance: the tint layer's
    // retained content is from an old fit while the depth family kept
    // rendering (fresh stamp). The depth staleness bound says nothing about
    // the tint layer, so a desynced Motion pair must classify Correctness
    // (render both) — never defer.
    const auto camera = CascadeCacheDirtyCause::CameraChanged;
    const auto fit = CascadeCacheDirtyCause::CascadeFitChanged;
    const auto cached = CascadeCacheDirtyCause::Cached;

    // R1 variant A: both families Motion, content fits desynced.
    EXPECT_EQ(ClassifyCascadePair(camera, &camera, /*contentFitsLockstep=*/false),
              CascadeUpdateClass::Correctness);
    EXPECT_EQ(ClassifyCascadePair(fit, &camera, false), CascadeUpdateClass::Correctness);

    // R1 variant B: still camera — depth Cached (record matches current),
    // tint Motion (its record predates the gap). Pair severity is Motion;
    // the desync promotes it to Correctness.
    EXPECT_EQ(ClassifyCascadePair(cached, &camera, false), CascadeUpdateClass::Correctness);

    // Lockstep pairs stay deferrable.
    EXPECT_EQ(ClassifyCascadePair(camera, &camera, true), CascadeUpdateClass::Motion);
    EXPECT_EQ(ClassifyCascadePair(cached, &camera, true), CascadeUpdateClass::Motion);

    // Correctness on either family dominates regardless of lockstep.
    const auto under = CascadeCacheDirtyCause::ExecUnderDraw;
    EXPECT_EQ(ClassifyCascadePair(camera, &under, true), CascadeUpdateClass::Correctness);
    EXPECT_EQ(ClassifyCascadePair(under, &camera, true), CascadeUpdateClass::Correctness);

    // Both Cached: lockstep holds by construction (both records byte-equal
    // the same current inputs) — the pair stays Cached.
    EXPECT_EQ(ClassifyCascadePair(cached, &cached, true), CascadeUpdateClass::Cached);

    // No tint family: depth-only classification passes through untouched.
    EXPECT_EQ(ClassifyCascadePair(camera, nullptr, false), CascadeUpdateClass::Motion);
    EXPECT_EQ(ClassifyCascadePair(cached, nullptr, false), CascadeUpdateClass::Cached);
    EXPECT_EQ(ClassifyCascadePair(under, nullptr, false), CascadeUpdateClass::Correctness);
}

TEST(CascadeMotionScheduler, CameraMotionPairChoosesTheSource)
{
    // A Motion pair with a camera or fit cause on either family makes the
    // source Camera; caster deformation alone and Correctness pairs do not.
    const auto motion = CascadeUpdateClass::Motion;
    const auto camera = CascadeCacheDirtyCause::CameraChanged;
    const auto fit = CascadeCacheDirtyCause::CascadeFitChanged;
    const auto deformed = CascadeCacheDirtyCause::CasterDeformed;

    EXPECT_TRUE(IsCameraMotionPair(motion, camera, nullptr));
    EXPECT_TRUE(IsCameraMotionPair(motion, camera, &deformed));
    EXPECT_TRUE(IsCameraMotionPair(motion, deformed, &fit));
    EXPECT_FALSE(IsCameraMotionPair(motion, deformed, &deformed));
    EXPECT_FALSE(IsCameraMotionPair(motion, deformed, nullptr));
    EXPECT_FALSE(IsCameraMotionPair(CascadeUpdateClass::Correctness, camera, &camera));
}

// The needs of the moving-sun pose v at a 20-minute day (0.005 degrees a step): the turn x the fit's depth span over
// the texel, per step, for cascades 0 to 3 at 2048.
constexpr std::array<float, kN> kTwentyMinuteDayNeed = {0.45f, 0.59f, 0.61f, 0.56f};

uint32_t Renders(uint32_t deferMask)
{
    return kN - static_cast<uint32_t>(std::popcount(deferMask));
}

TEST(CascadeMotionScheduler, ALightTurnUnderTheThresholdAtAStillCameraDrawsNothing)
{
    SchedulerDriver drv;
    drv.CameraStillMask = 0b1111u;
    drv.NeedPerFrame.fill(0.01f);
    // 25 frames reach 0.25 of a texel: every frame before draws nothing; the frame after draws.
    for (int frame = 0; frame < 25; ++frame)
        EXPECT_EQ(drv.Plan(AllMotion(), /*cap=*/2, /*maxAge=*/2), 0b1111u) << "frame " << frame;
    EXPECT_NE(drv.Plan(AllMotion(), /*cap=*/2, /*maxAge=*/2), 0b1111u);
}

TEST(CascadeMotionScheduler, CascadeZeroNeverWaitsBehindAFarCascadeUnderATurningLight)
{
    SchedulerDriver drv;
    drv.CameraStillMask = 0b1111u;
    drv.NeedPerFrame = kTwentyMinuteDayNeed;
    for (int frame = 0; frame < 60; ++frame)
    {
        const uint32_t mask = drv.Plan(AllMotion(), /*cap=*/2, /*maxAge=*/2);
        EXPECT_EQ(mask & 1u, 0u) << "cascade 0 is drawn on frame " << frame;
        EXPECT_EQ(Renders(mask), 2u) << "the cap's two slots on frame " << frame;
    }
}

TEST(CascadeMotionScheduler, TheOtherSlotGoesToTheHighestNeed)
{
    SchedulerDriver drv;
    drv.CameraStillMask = 0b1111u;
    drv.NeedPerFrame = {0.45f, 0.1f, 0.4f, 0.1f};
    // Cascade 2 needs 0.4 a frame and passes the threshold first; cascades 1 and 3 wait for 3 frames of need.
    EXPECT_EQ(drv.Plan(AllMotion(), /*cap=*/2, /*maxAge=*/2), 0b1010u);
}

TEST(CascadeMotionScheduler, TheCapHoldsUnderATurningLight)
{
    for (const uint32_t cap : {1u, 2u, 3u})
    {
        SchedulerDriver drv;
        drv.CameraStillMask = 0b1111u;
        drv.NeedPerFrame = kTwentyMinuteDayNeed;
        for (int frame = 0; frame < 60; ++frame)
            EXPECT_LE(Renders(drv.Plan(AllMotion(), cap, /*maxAge=*/2)), cap) << "cap " << cap << " frame " << frame;
    }
}

TEST(CascadeMotionScheduler, AMovedCameraKeepsTheStalenessBoundUnderATurningLight)
{
    SchedulerDriver drv;
    drv.CameraStillMask = 0;
    drv.NeedPerFrame.fill(0.001f);
    // Under the need threshold the moved camera's refits still run: no slot is ever more than maxAge frames stale.
    for (int frame = 0; frame < 12; ++frame)
    {
        drv.Plan(AllMotion(), /*cap=*/2, /*maxAge=*/2);
        for (uint32_t c = 0; c < kN; ++c)
            EXPECT_LE(drv.Frame - drv.ContentStamp[c], 2u) << "cascade " << c << " frame " << frame;
    }
}

TEST(CascadeMotionScheduler, AStandingLightUnderCameraMotionKeepsItsCycle)
{
    // No light turn: the camera-motion cycle {0,1},{0,1},{2,3}, whatever the still mask says.
    for (const uint32_t stillMask : {0u, 0b1111u})
    {
        SchedulerDriver drv;
        drv.CameraStillMask = stillMask;
        const uint32_t expected[] = {0b1100u, 0b1100u, 0b0011u, 0b1100u, 0b1100u, 0b0011u};
        for (size_t i = 0; i < std::size(expected); ++i)
            EXPECT_EQ(drv.Plan(AllMotion(), /*cap=*/2, /*maxAge=*/2), expected[i]) << "frame " << i;
    }
}

TEST(CascadeMotionScheduler, UnknownContentRendersUnderATurningLight)
{
    CascadeMotionScheduler sched;
    Staleness s{};
    s.fill(CascadeMotionScheduler::kStalenessUnknown);
    CascadeMotionScheduler::LightTurn turn{};
    turn.NeedTexels.fill(0.01f);
    turn.CameraStillMask = 0b1111u;
    EXPECT_EQ(sched.PlanFrame(kView, kN, AllMotion(), s, turn, /*cap=*/1, /*maxAge=*/2, CascadeMotionSource::Camera)
                  .DeferMask,
              0u);
}

// A cascade drawn at the view's camera, at 26 m half extent in sector (0,0,0), and the frame that holds it.
struct HeldCascade
{
    ShadowMapRenderFeature::CascadeContentFit Content;
    CascadeFrameData Frame;
    GameEngine::Mathematics::Matrix4x4 Camera;
};

HeldCascade DrawnAtTheCamera()
{
    HeldCascade held{};
    held.Camera = GameEngine::Mathematics::Matrix4x4(glm::mat4(1.0f));
    held.Content.Valid = true;
    held.Content.OrthoHalfExtent = 26.0f;
    held.Content.CameraViewProj = held.Camera;
    held.Content.SliceFarSplit = 20.0f;
    held.Frame.OrthoHalfExtent[0] = 26.0f;
    held.Frame.SplitDistances[0] = 20.0f;
    return held;
}

TEST(CascadeMotionScheduler, AStillCameraKeepsItsCascadeUnderALightTurn)
{
    const HeldCascade held = DrawnAtTheCamera();
    EXPECT_TRUE(ShadowMapRenderFeature::ContentHoldsUnderLightTurn(held.Content, held.Frame, 0, held.Camera));
}

TEST(CascadeMotionScheduler, ACameraJumpEndsTheHoldInThatFrame)
{
    HeldCascade held = DrawnAtTheCamera();
    // 560 m inside sector (0,0,0): the view's camera moved, so the content was drawn for another place.
    GameEngine::Mathematics::Matrix4x4 jumped = held.Camera;
    jumped.Data()[12] -= 560.0f;
    EXPECT_FALSE(ShadowMapRenderFeature::ContentHoldsUnderLightTurn(held.Content, held.Frame, 0, jumped));
    // Across a sector: the relative camera may come back equal, the sector does not.
    held.Frame.RenderOriginSector = GameEngine::Mathematics::Vector3Int{1, 0, 0};
    EXPECT_FALSE(ShadowMapRenderFeature::ContentHoldsUnderLightTurn(held.Content, held.Frame, 0, held.Camera));
}

TEST(CascadeMotionScheduler, ARefitAtAStillCameraEndsTheHold)
{
    HeldCascade held = DrawnAtTheCamera();
    // The receivers measured after a jump refit the cascade to 11 m at the same camera: the content covers another region.
    held.Frame.OrthoHalfExtent[0] = 11.0f;
    EXPECT_FALSE(ShadowMapRenderFeature::ContentHoldsUnderLightTurn(held.Content, held.Frame, 0, held.Camera));
}

TEST(CascadeMotionScheduler, AMovedSliceAtAStillCameraEndsTheHold)
{
    // The splits moved at the same camera and extent (the receivers' depth range or the shadow distance changed): the
    // content covers another slice.
    HeldCascade held = DrawnAtTheCamera();
    held.Frame.SplitDistances[0] = 30.0f;
    EXPECT_FALSE(ShadowMapRenderFeature::ContentHoldsUnderLightTurn(held.Content, held.Frame, 0, held.Camera));
}

TEST(CascadeMotionScheduler, ASplitChangeAtAStillCameraDrawsTheCascadeInThatFrame)
{
    // One cascade under a need of 0.1 of a texel, which never passes the threshold. Its split moves at frame 100.
    HeldCascade held = DrawnAtTheCamera();
    CascadeMotionScheduler sched;
    uint64_t drawnAt = 0;
    for (uint64_t frame = 1; frame <= 600; ++frame)
    {
        if (frame == 100)
            held.Frame.SplitDistances[0] = 30.0f;
        Staleness s{};
        s[0] = frame - drawnAt;
        CascadeMotionScheduler::LightTurn turn{};
        turn.NeedTexels[0] = 0.1f;
        if (ShadowMapRenderFeature::ContentHoldsUnderLightTurn(held.Content, held.Frame, 0, held.Camera))
            turn.CameraStillMask = 1u;
        const uint32_t mask =
            sched.PlanFrame(kView, 1, AllMotion(), s, turn, /*cap=*/2, /*maxAge=*/2, CascadeMotionSource::Camera)
                .DeferMask;
        const bool drawn = (mask & 1u) == 0;
        if (frame == 100)
            EXPECT_TRUE(drawn) << "the cascade waits " << s[0] << " frames on a slice it no longer covers";
        if (!drawn)
            continue;
        drawnAt = frame;
        held.Content.SliceFarSplit = held.Frame.SplitDistances[0];
    }
}

TEST(CascadeMotionScheduler, AStillCameraCascadeWaitsNoLongerThanTheHoldLimit)
{
    // A light that turns by its last bits: the need never adds up to the threshold.
    SchedulerDriver drv;
    drv.CameraStillMask = 0b1111u;
    drv.NeedPerFrame.fill(0.001f);
    uint32_t renders = 0;
    for (int frame = 0; frame < 600; ++frame)
    {
        const uint32_t mask = drv.Plan(AllMotion(), /*cap=*/2, /*maxAge=*/2);
        renders += Renders(mask);
        EXPECT_LE(Renders(mask), 2u) << "the cap on frame " << frame;
        // The cap draws two of the four cascades that reach the limit together, and the other two a frame later.
        for (uint32_t c = 0; c < kN; ++c)
            EXPECT_LE(drv.Frame - drv.ContentStamp[c], CascadeMotionScheduler::kLightTurnHoldMaxFrames + 1)
                << "cascade " << c << " frame " << frame;
    }
    EXPECT_GT(renders, 0u);
}

TEST(CascadeMotionScheduler, ACascadeThatNoLongerHoldsIsDrawnInTheFrameOfTheJump)
{
    // No slot holds (the camera jumped), the light turned under the threshold: cascades 0 and 1 draw at once.
    CascadeMotionScheduler sched;
    Staleness s{};
    s.fill(1u);
    CascadeMotionScheduler::LightTurn turn{};
    turn.NeedTexels.fill(0.01f);
    turn.CameraStillMask = 0;
    EXPECT_EQ(sched.PlanFrame(kView, kN, AllMotion(), s, turn, /*cap=*/2, /*maxAge=*/2, CascadeMotionSource::Camera)
                  .DeferMask,
              0b1100u);
}

// The sun of a far-representation test (a standing light): the same direction bits in the content and the frame.
const GameEngine::Mathematics::Vector3 kStandingSun(0.0f, -0.287347913f, -0.957826376f);

TEST(CascadeMotionScheduler, AStandingLightHasNoNeed)
{
    HeldCascade held = DrawnAtTheCamera();
    held.Content.LightDirection = kStandingSun;
    held.Frame.LightDirection = kStandingSun;
    held.Frame.DepthSpan[0] = 100.0f;
    EXPECT_EQ(ShadowMapRenderFeature::LightTurnNeedTexels(held.Content, held.Frame, 0, 2048u), 0.0f)
        << "a light that did not turn moves no shadow, so the camera-motion plan keeps the cascade";
}

TEST(CascadeMotionScheduler, ATurnOfTheLightHasItsNeed)
{
    HeldCascade held = DrawnAtTheCamera();
    held.Content.LightDirection = kStandingSun;
    // 0.005 degrees about the y axis: the shadow of a caster 100 m along the ray moves 100 m x 8.7e-5 = 8.7 mm,
    // 0.34 of a 2.54 cm texel (26 m half extent at 2048).
    const float angle = 0.005f * GameEngine::Mathematics::Pi / 180.0f;
    held.Frame.LightDirection = GameEngine::Mathematics::Vector3(
        kStandingSun.x * std::cos(angle) + kStandingSun.z * std::sin(angle), kStandingSun.y,
        -kStandingSun.x * std::sin(angle) + kStandingSun.z * std::cos(angle));
    held.Frame.DepthSpan[0] = 100.0f;
    const float texel = 2.0f * 26.0f / 2048.0f;
    // A turn about y turns the direction by the angle times its horizontal length.
    const float expected = angle * std::sqrt(1.0f - kStandingSun.y * kStandingSun.y) * 100.0f / texel;
    EXPECT_NEAR(ShadowMapRenderFeature::LightTurnNeedTexels(held.Content, held.Frame, 0, 2048u), expected,
                0.02f * expected);
}

} // namespace

