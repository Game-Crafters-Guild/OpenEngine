#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Ocean/OceanAnchor.h"
#include "Ocean/OceanCollisionProvider.h"
#include "Ocean/OceanGPUQuery.h"
#include "Ocean/OceanRenderFeature.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <span>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

namespace GameEngine::Ocean
{
namespace
{
// Each GPU sample is 100 m above its point, so no fallback gives it.
constexpr float64 kGPUSampleHeight = 100.0;
} // namespace

// The device side of the GPU query with no device: the readiness that Initialize gives, the bookkeeping of
// RecordDispatch, and the poll of a dispatched request.
struct OceanGPUQueryTestAccess
{
    struct Dispatched
    {
        OceanGPUQueryToken Token = 0u;
        std::vector<Mathematics::WorldPosition> Points;
        uint64 PolledFrames = 0u;
    };

    static void MarkReady(OceanRenderFeature& feature) { feature.m_GPUQueryReady = true; }

    // A poll of one view.
    static void CountPoll(OceanGPUQuery& query) { query.CountPoll(); }

    static uint64 PredictRoundTripFrames(const OceanGPUQuery& query) { return query.PredictRoundTripFrames(); }

    static std::size_t WaitingCount(OceanGPUQuery& query)
    {
        std::lock_guard<std::mutex> lock(query.m_Mutex);
        return query.m_Pending.size();
    }

    // The results that a poll stored and no take removed.
    static std::size_t StoredCount(OceanGPUQuery& query)
    {
        std::lock_guard<std::mutex> lock(query.m_Mutex);
        std::size_t stored = 0u;
        for (const auto& [token, awaited] : query.m_Awaited)
        {
            if (awaited.Returned)
                ++stored;
        }
        return stored;
    }

    static Dispatched Dispatch(OceanGPUQuery& query)
    {
        Dispatched dispatched{query.m_Active.Token, query.m_Active.Points, query.m_Active.PolledFrames};
        query.m_Active = {};
        return dispatched;
    }

    static void Return(OceanGPUQuery& query, const Dispatched& dispatched)
    {
        std::vector<OceanSurfaceSample> samples(dispatched.Points.size());
        for (std::size_t point = 0u; point < samples.size(); ++point)
        {
            samples[point].Valid = true;
            samples[point].Source = OceanQuerySource::GPUQuery;
            samples[point].PositionWS = dispatched.Points[point];
            samples[point].PositionWS.Y += kGPUSampleHeight;
            samples[point].Height = static_cast<float32>(samples[point].PositionWS.Y);
        }
        query.StoreResult(dispatched.Token, dispatched.PolledFrames, std::move(samples));
    }
};

namespace
{
// The shape of the harbor bench: one batch of four buoyancy probes for each floating body, all fields.
constexpr uint32 kBatchCount = 64u;
constexpr uint32 kProbeCount = 4u;
constexpr uint32 kWarmFrames = 3u;
// Two threads update one provider with no water. Each round starts a new provider, so its kept lists grow again.
constexpr uint32 kOverlapRounds = 200u;
constexpr uint32 kOverlapBodies = 64u;
constexpr uint32 kOverlapMaxPoints = 256u;
// Meters that a body moves along X in one frame.
constexpr float64 kFrameDrift = 0.01;
constexpr uint32 kGPUQueryFrames = 100u;
// The frames from a dispatch to the poll that reads it: the dispatch of frame F is polled in frame F + 2.
constexpr uint32 kGPUReturnFrames = 2u;
// Frames after the last submit: each dispatch returns, and the next update takes a result that a body waits for.
constexpr uint32 kSettleFrames = 2u * kGPUReturnFrames;
// Frames with no water between the frame that the water leaves and the frame that it returns.
constexpr uint32 kFramesWithoutWater = 5u;
// Steps of a body with alternating intervals that are not counted: the GPU query measures its round trip from the
// first result that returns.
constexpr uint32 kAlternatingWarmUpSteps = 4u;
// The steps after a long interval that are counted after the warm-up.
constexpr uint32 kCountedStepsAfterLongInterval = 20u;

OceanParamsGPU MakeOneWaveParams(float32 time)
{
    OceanParamsGPU params{};
    params.Time = time;
    params.GerstnerWaveCount = 1u;
    params.Waves[0].DirectionX = 1.0f;
    params.Waves[0].Amplitude = 0.5f;
    params.Waves[0].Wavelength = 8.0f;
    params.Waves[0].Speed = 1.0f;
    return params;
}

void FillProbes(uint32 batch, float64 offset, std::span<Mathematics::WorldPosition, kProbeCount> probes)
{
    const float64 x = static_cast<float64>(batch) * 10.0 + offset;
    probes[0] = {x + 0.5, 0.0, 0.5};
    probes[1] = {x + 0.5, 0.0, -0.5};
    probes[2] = {x - 0.5, 0.0, 0.5};
    probes[3] = {x - 0.5, 0.0, -0.5};
}

// One body's step of the buoyancy system: it submits its four probes.
OceanCollisionQueryHandle SubmitBody(OceanFeatureCollisionProvider& provider, uint32 body, float64 offset)
{
    Mathematics::WorldPosition probes[kProbeCount]{};
    FillProbes(body, offset, probes);
    OceanCollisionQueryDesc query{};
    query.Owner = body + 1u;
    query.MinimumSpatialLength = 0.25f;
    query.Points = probes;
    query.Count = kProbeCount;
    query.Fields = OceanQueryField::All;
    return provider.Submit(query);
}

// One frame of the buoyancy system and the extraction: every body submits its probes, then the provider updates.
void SubmitAndUpdate(OceanFeatureCollisionProvider& provider, float64 offset)
{
    for (uint32 batch = 0u; batch < kBatchCount; ++batch)
        SubmitBody(provider, batch, offset);
    provider.Update();
}

// Water with one Gerstner wave, and a GPU query that takes requests, as after Initialize with a device.
void MakeWaterWithGPUQuery(OceanRenderFeature& feature)
{
    feature.SetHasOcean(true);
    feature.SetParams(MakeOneWaveParams(0.0f));
    OceanGPUQueryTestAccess::MarkReady(feature);
}

// The render node's part of the GPU query in each frame with water: each view polls, and the first view takes one
// request with PrepareNext and dispatches it. The poll reads the newest ready dispatch and drops the older ready ones.
// With two windows, the first view of each can take a request; the two-window tests queue at most one in an update.
class GPUQueryRender
{
public:
    explicit GPUQueryRender(OceanGPUQuery& query, uint32 viewCount = 1u) : m_Query(query), m_ViewCount(viewCount) {}

    // The points of this frame's dispatch, or none. The dispatch is ready `returnFrames` frames later.
    std::vector<Mathematics::WorldPosition> Render(uint32 frame, uint32 returnFrames = kGPUReturnFrames)
    {
        Poll(frame);
        std::vector<Mathematics::WorldPosition> dispatched;
        if (m_Query.PrepareNext(OceanParamsGPU{}, OceanCascadeLayoutGPU{}, OceanAnchor{}, false))
        {
            m_InFlight.push_back({frame + returnFrames, OceanGPUQueryTestAccess::Dispatch(m_Query)});
            dispatched = m_InFlight.back().Request.Points;
        }
        for (uint32 view = 1u; view < m_ViewCount; ++view)
            Poll(frame);
        return dispatched;
    }

private:
    struct InFlight
    {
        uint32 ReadyFrame = 0u;
        OceanGPUQueryTestAccess::Dispatched Request;
    };

    void Poll(uint32 frame)
    {
        OceanGPUQueryTestAccess::CountPoll(m_Query);
        std::optional<OceanGPUQueryTestAccess::Dispatched> newest;
        while (!m_InFlight.empty() && m_InFlight.front().ReadyFrame <= frame)
        {
            newest = std::move(m_InFlight.front().Request);
            m_InFlight.pop_front();
        }
        if (newest)
            OceanGPUQueryTestAccess::Return(m_Query, *newest);
    }

    OceanGPUQuery& m_Query;
    uint32 m_ViewCount = 1u;
    std::deque<InFlight> m_InFlight;
};

// One frame with water: `bodyCount` bodies submit, the provider updates, and the render node polls and dispatches.
void RunFrame(OceanFeatureCollisionProvider& provider, GPUQueryRender& render, uint32 bodyCount, uint32 frame)
{
    for (uint32 body = 0u; body < bodyCount; ++body)
        SubmitBody(provider, body, static_cast<float64>(frame) * kFrameDrift);
    provider.Update();
    render.Render(frame);
}

// Whether `handle` copies the GPU results of the probes of body 0 at `offset`.
bool ReadsGPUResultsOf(const OceanFeatureCollisionProvider& provider, OceanCollisionQueryHandle handle, float64 offset)
{
    Mathematics::WorldPosition probes[kProbeCount]{};
    FillProbes(0u, offset, probes);
    OceanSurfaceSample surface[kProbeCount]{};
    if (!provider.CopyResults(handle, surface, nullptr, kProbeCount))
        return false;
    for (uint32 point = 0u; point < kProbeCount; ++point)
    {
        Mathematics::WorldPosition gpuPosition = probes[point];
        gpuPosition.Y += kGPUSampleHeight;
        if (surface[point].Source != OceanQuerySource::GPUQuery || surface[point].PositionWS != gpuPosition)
            return false;
    }
    return true;
}

// Body 0 steps in every fourth frame from its first step frame, as buoyancy with 60 Hz steps does at 240 frames a
// second. As the buoyancy system does, a step reads the results of the last step before it submits. The body counts
// its steps after a given frame, and how many of these steps read the GPU results of the last step's probes.
class SteadyBody
{
public:
    static constexpr uint32 kStepFrames = 4u;

    SteadyBody(OceanFeatureCollisionProvider& provider, uint32 firstStepFrame, uint32 countAfterFrame)
        : m_Provider(provider), m_FirstStepFrame(firstStepFrame), m_CountAfterFrame(countAfterFrame)
    {
    }

    // The step of `frame`, before the update of the frame. A frame that is not a step frame does nothing.
    void Step(uint32 frame)
    {
        if (frame < m_FirstStepFrame || (frame - m_FirstStepFrame) % kStepFrames != 0u)
            return;
        const bool readsGPU = m_Handle != 0u && ReadsGPUResultsOf(m_Provider, m_Handle, m_LastStepOffset);
        if (frame > m_CountAfterFrame)
        {
            ++m_Steps;
            m_GPUReads += readsGPU ? 1u : 0u;
        }
        m_LastStepOffset = static_cast<float64>(frame) * kFrameDrift;
        m_Handle = SubmitBody(m_Provider, 0u, m_LastStepOffset);
    }

    OceanCollisionQueryHandle Handle() const { return m_Handle; }
    uint32 Steps() const { return m_Steps; }
    uint32 GPUReads() const { return m_GPUReads; }

private:
    OceanFeatureCollisionProvider& m_Provider;
    uint32 m_FirstStepFrame = 0u;
    uint32 m_CountAfterFrame = 0u;
    OceanCollisionQueryHandle m_Handle = 0u;
    float64 m_LastStepOffset = 0.0;
    uint32 m_Steps = 0u;
    uint32 m_GPUReads = 0u;
};

// The frames from a dispatch to the poll that reads it, for a GPU round trip of `roundTrip` updates from a submit to
// the first update that can take its result. The dispatch of frame F is ready at the poll of frame F + returnFrames,
// after the update of that frame. The model has no round trip of 1: the first poll of a dispatch is in the next frame.
constexpr uint32 GPUReturnFramesOfRoundTrip(uint32 roundTrip)
{
    return roundTrip - 1u;
}

// Body 0 steps `shortFrames` and `longFrames` after the step before it in turn, the short interval first, with a GPU
// round trip of `roundTrip` updates. As the buoyancy system does, a step reads the results of the last step before it
// submits. Returns how many of the counted steps after a long interval read the GPU results of the last step's probes.
uint32 CountGPUReadsAfterLongIntervals(uint32 roundTrip, uint32 shortFrames, uint32 longFrames)
{
    OceanRenderFeature feature;
    MakeWaterWithGPUQuery(feature);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    GPUQueryRender render(feature.GetGPUQuery());
    const uint32 returnFrames = GPUReturnFramesOfRoundTrip(roundTrip);
    OceanCollisionQueryHandle handle = 0u;
    float64 lastStepOffset = 0.0;
    uint32 step = 0u;
    uint32 nextStepFrame = 0u;
    uint32 countedSteps = 0u;
    uint32 gpuReads = 0u;
    for (uint32 frame = 0u; countedSteps < kCountedStepsAfterLongInterval; ++frame)
    {
        if (frame == nextStepFrame)
        {
            // Step 0 is the first. A short interval comes before each odd step and a long one before each even step.
            const bool afterLongInterval = step != 0u && step % 2u == 0u;
            if (afterLongInterval && step >= kAlternatingWarmUpSteps)
            {
                ++countedSteps;
                gpuReads += ReadsGPUResultsOf(provider, handle, lastStepOffset) ? 1u : 0u;
            }
            lastStepOffset = static_cast<float64>(frame) * kFrameDrift;
            handle = SubmitBody(provider, 0u, lastStepOffset);
            nextStepFrame = frame + (step % 2u == 0u ? shortFrames : longFrames);
            ++step;
        }
        provider.Update();
        render.Render(frame, returnFrames);
    }
    return gpuReads;
}

// The query of one body: its owner, its points and the fields it asks for.
struct BodyQuery
{
    OceanCollisionOwnerId Owner = 0u;
    std::vector<Mathematics::WorldPosition> Points;
    OceanQueryField Fields = OceanQueryField::All;
};

// `count` points 1 m apart along Z, at X = x.
std::vector<Mathematics::WorldPosition> MakePoints(uint32 count, float64 x)
{
    std::vector<Mathematics::WorldPosition> points;
    for (uint32 i = 0u; i < count; ++i)
        points.push_back({x, 0.0, static_cast<float64>(i)});
    return points;
}

std::vector<OceanCollisionQueryHandle> SubmitAll(OceanFeatureCollisionProvider& provider,
                                                 const std::vector<BodyQuery>& bodies)
{
    std::vector<OceanCollisionQueryHandle> handles;
    for (const BodyQuery& body : bodies)
    {
        OceanCollisionQueryDesc query{};
        query.Owner = body.Owner;
        query.Points = body.Points.data();
        query.Count = static_cast<uint32>(body.Points.size());
        query.Fields = body.Fields;
        handles.push_back(provider.Submit(query));
    }
    return handles;
}

// The update of another thread, as the extraction system runs it in each frame.
void UpdateUntilStopped(OceanFeatureCollisionProvider& provider, const std::atomic<bool>& stop)
{
    while (!stop.load(std::memory_order_acquire))
        provider.Update();
}

// A flow sample that no provider writes, so a copy that writes no flow leaves it as it is.
OceanCurrentSample MakeUnwrittenFlow()
{
    OceanCurrentSample flow{};
    flow.FlowX = -1234.0f;
    flow.RectSourceCount = 9999u;
    return flow;
}

void ExpectSameSample(const OceanSurfaceSample& actual, const OceanSurfaceSample& expected)
{
    EXPECT_EQ(actual.Valid, expected.Valid);
    EXPECT_EQ(actual.Source, expected.Source);
    EXPECT_EQ(actual.PositionWS, expected.PositionWS);
    EXPECT_EQ(actual.Height, expected.Height);
    for (std::size_t axis = 0u; axis < 3u; ++axis)
    {
        EXPECT_EQ(actual.NormalWS[axis], expected.NormalWS[axis]);
        EXPECT_EQ(actual.VelocityWS[axis], expected.VelocityWS[axis]);
    }
}

// The copied results of `actual` are those of `expected`, with the same flow or the same absence of flow.
void ExpectSameResults(const OceanFeatureCollisionProvider& actual, OceanCollisionQueryHandle actualHandle,
                       const OceanFeatureCollisionProvider& expected, OceanCollisionQueryHandle expectedHandle)
{
    constexpr uint32 kCapacity = 8u;
    OceanSurfaceSample actualSurface[kCapacity]{};
    OceanSurfaceSample expectedSurface[kCapacity]{};
    std::vector<OceanCurrentSample> actualFlow(kCapacity, MakeUnwrittenFlow());
    std::vector<OceanCurrentSample> expectedFlow(kCapacity, MakeUnwrittenFlow());
    uint32 actualCount = 0u;
    uint32 expectedCount = 0u;
    EXPECT_EQ(actual.GetStatus(actualHandle), expected.GetStatus(expectedHandle));
    ASSERT_TRUE(actual.CopyResults(actualHandle, actualSurface, actualFlow.data(), kCapacity, &actualCount));
    ASSERT_TRUE(expected.CopyResults(expectedHandle, expectedSurface, expectedFlow.data(), kCapacity, &expectedCount));
    ASSERT_EQ(actualCount, expectedCount);
    for (uint32 point = 0u; point < expectedCount; ++point)
    {
        // A fresh provider is the reference only for a source whose velocity reads no former update.
        ASSERT_EQ(expectedSurface[point].Source, OceanQuerySource::AnalyticGerstner);
        ExpectSameSample(actualSurface[point], expectedSurface[point]);
        EXPECT_EQ(actualFlow[point].Valid, expectedFlow[point].Valid);
        EXPECT_EQ(actualFlow[point].FlowX, expectedFlow[point].FlowX);
        EXPECT_EQ(actualFlow[point].FlowZ, expectedFlow[point].FlowZ);
        EXPECT_EQ(actualFlow[point].RectSourceCount, expectedFlow[point].RectSourceCount);
    }
}
} // namespace

TEST(OceanQueryStorageTests, AWarmCollisionProviderFrameAsksNoHeap)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(MakeOneWaveParams(0.0f));
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());

    for (uint32 frame = 0u; frame < kWarmFrames; ++frame)
        SubmitAndUpdate(provider, static_cast<float64>(frame) * kFrameDrift);

    std::uint64_t requests = 0u;
    {
        Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        SubmitAndUpdate(provider, static_cast<float64>(kWarmFrames) * kFrameDrift);
        requests = scope.Count();
    }
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u);
}

// The provider keeps its update storage from update to update. An update gives each body the results of its own
// points of this update, as a fresh provider does, and keeps the result of a body that it does not serve.
TEST(OceanQueryStorageTests, AnUpdateCarriesNoPointOrSampleOfAFormerUpdate)
{
    OceanRenderFeature feature;
    feature.SetHasOcean(true);
    feature.SetParams(MakeOneWaveParams(0.0f));
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());

    const std::vector<BodyQuery> first = {{1u, MakePoints(4u, 0.0)},
                                          {2u, MakePoints(6u, 10.0)},
                                          {3u, MakePoints(2u, 20.0)},
                                          {4u, MakePoints(4u, 30.0)},
                                          {5u, MakePoints(3u, 40.0)}};
    std::vector<OceanCollisionQueryHandle> firstHandles;
    for (uint32 frame = 0u; frame < kWarmFrames; ++frame)
    {
        firstHandles = SubmitAll(provider, first);
        provider.Update();
    }
    OceanSurfaceSample unservedBefore[kProbeCount]{};
    ASSERT_TRUE(provider.CopyResults(firstHandles[3], unservedBefore, nullptr, kProbeCount));

    // Fewer bodies and fewer points: body 2 is removed, body 4 does not submit again, body 1 has other points and
    // no flow, body 3 grows and body 5 shrinks.
    ASSERT_TRUE(provider.Cancel(firstHandles[1]));
    const std::vector<BodyQuery> second = {{1u, MakePoints(4u, 100.0), OceanQueryField::AllSurface},
                                           {3u, MakePoints(7u, 120.0)},
                                           {5u, MakePoints(1u, 140.0)}};
    feature.SetParams(MakeOneWaveParams(1.0f));
    const std::vector<OceanCollisionQueryHandle> secondHandles = SubmitAll(provider, second);
    provider.Update();

    OceanRenderFeature freshFeature;
    freshFeature.SetHasOcean(true);
    freshFeature.SetParams(MakeOneWaveParams(1.0f));
    auto& fresh = static_cast<OceanFeatureCollisionProvider&>(freshFeature.GetCollisionProvider());
    const std::vector<OceanCollisionQueryHandle> freshHandles = SubmitAll(fresh, second);
    fresh.Update();
    for (std::size_t body = 0u; body < second.size(); ++body)
    {
        SCOPED_TRACE(testing::Message() << "owner " << second[body].Owner);
        ExpectSameResults(provider, secondHandles[body], fresh, freshHandles[body]);
    }

    OceanSurfaceSample unservedAfter[kProbeCount]{};
    ASSERT_TRUE(provider.CopyResults(firstHandles[3], unservedAfter, nullptr, kProbeCount));
    for (uint32 i = 0u; i < kProbeCount; ++i)
        ExpectSameSample(unservedAfter[i], unservedBefore[i]);

    // With no source to sample, the update writes no sample, so no sample of a former update may count as written.
    provider.SetFallbackPolicy(true, true, false);
    SubmitAll(provider, second);
    provider.Update();
    for (const OceanCollisionQueryHandle handle : secondHandles)
        EXPECT_EQ(provider.GetStatus(handle), OceanQueryStatus::ProviderUnavailable);
}

// With no water, Submit runs Update on the caller's thread, so two updates can run at the same time. Each update
// answers the queries it takes, and no update uses the storage of the other.
TEST(OceanQueryStorageTests, TwoUpdatesAtTheSameTimeAnswerEveryQueryWithNoWater)
{
    std::vector<BodyQuery> bodies;
    for (uint32 body = 0u; body < kOverlapBodies; ++body)
    {
        const uint32 pointCount = 1u + (body * 37u) % kOverlapMaxPoints;
        bodies.push_back({body + 1u, MakePoints(pointCount, static_cast<float64>(body) * 10.0)});
    }

    uint32 unanswered = 0u;
    for (uint32 round = 0u; round < kOverlapRounds; ++round)
    {
        OceanRenderFeature feature;
        auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
        std::atomic<bool> stop{false};
        std::thread updater(UpdateUntilStopped, std::ref(provider), std::cref(stop));
        const std::vector<OceanCollisionQueryHandle> handles = SubmitAll(provider, bodies);
        stop.store(true, std::memory_order_release);
        updater.join();
        for (const OceanCollisionQueryHandle handle : handles)
        {
            if (provider.GetStatus(handle) != OceanQueryStatus::ProviderUnavailable)
                ++unanswered;
        }
    }
    EXPECT_EQ(unanswered, 0u) << "queries not answered with ProviderUnavailable, of "
                              << kOverlapRounds * kOverlapBodies;
}

// Bodies submit in each step, as the buoyancy system makes them, and a step runs in each frame. Their points change
// before a GPU result can return, so from their second update on no request of theirs waits and no result stays.
TEST(OceanQueryStorageTests, BodiesThatSubmitInEachFrameKeepNoGPURequestOrResult)
{
    for (const uint32 bodyCount : {1u, 2u, 64u})
    {
        SCOPED_TRACE(testing::Message() << bodyCount << " bodies");
        OceanRenderFeature feature;
        MakeWaterWithGPUQuery(feature);
        auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
        OceanGPUQuery& query = feature.GetGPUQuery();
        GPUQueryRender render(query);

        std::size_t mostWaiting = 0u;
        std::size_t mostWaitingFromSecondFrame = 0u;
        std::size_t mostStored = 0u;
        for (uint32 frame = 0u; frame < kGPUQueryFrames; ++frame)
        {
            RunFrame(provider, render, bodyCount, frame);
            const std::size_t waiting = OceanGPUQueryTestAccess::WaitingCount(query);
            mostWaiting = std::max(mostWaiting, waiting);
            if (frame > 0u)
                mostWaitingFromSecondFrame = std::max(mostWaitingFromSecondFrame, waiting);
            mostStored = std::max(mostStored, OceanGPUQueryTestAccess::StoredCount(query));
        }
        EXPECT_LE(mostWaiting, bodyCount) << "requests that wait, at most, in " << kGPUQueryFrames << " frames";
        EXPECT_EQ(mostWaitingFromSecondFrame, 0u) << "requests that wait, at most, from the second frame";
        EXPECT_EQ(mostStored, 0u) << "results in the store, at most, in " << kGPUQueryFrames << " frames";
    }
}

// A body submits again before the result of its first request returns, and then waits. The result returns for a
// token that no body holds, so the poll drops it; the second submit queues no request, so the body reads the fallback.
TEST(OceanQueryStorageTests, AResultThatNoBodyWaitsForIsDroppedAtThePoll)
{
    OceanRenderFeature feature;
    MakeWaterWithGPUQuery(feature);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    OceanGPUQuery& query = feature.GetGPUQuery();
    GPUQueryRender render(query);

    const OceanCollisionQueryHandle handle = SubmitBody(provider, 0u, 0.0);
    provider.Update();
    ASSERT_FALSE(render.Render(0u).empty());
    SubmitBody(provider, 0u, kFrameDrift);
    provider.Update();
    EXPECT_TRUE(render.Render(1u).empty()) << "a request of the second submit was dispatched";
    for (uint32 frame = 2u; frame < 2u + kSettleFrames; ++frame)
    {
        provider.Update();
        render.Render(frame);
    }

    EXPECT_EQ(OceanGPUQueryTestAccess::StoredCount(query), 0u);
    OceanSurfaceSample surface[kProbeCount]{};
    ASSERT_TRUE(provider.CopyResults(handle, surface, nullptr, kProbeCount));
    for (const OceanSurfaceSample& sample : surface)
        EXPECT_EQ(sample.Source, OceanQuerySource::AnalyticGerstner);
}

// A removed body leaves nothing: its request that waits leaves the queue, and the result of its request in flight
// is dropped when it returns.
TEST(OceanQueryStorageTests, ARemovedBodyLeavesNoGPURequestOrResult)
{
    OceanRenderFeature feature;
    MakeWaterWithGPUQuery(feature);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    OceanGPUQuery& query = feature.GetGPUQuery();
    GPUQueryRender render(query);

    const OceanCollisionQueryHandle inFlight = SubmitBody(provider, 0u, 0.0);
    const OceanCollisionQueryHandle waiting = SubmitBody(provider, 1u, 0.0);
    provider.Update();
    render.Render(0u);
    ASSERT_EQ(OceanGPUQueryTestAccess::WaitingCount(query), 1u);

    EXPECT_TRUE(provider.Cancel(inFlight));
    EXPECT_TRUE(provider.Cancel(waiting));
    EXPECT_EQ(OceanGPUQueryTestAccess::WaitingCount(query), 0u);
    for (uint32 frame = 1u; frame < 1u + kSettleFrames; ++frame)
    {
        provider.Update();
        render.Render(frame);
    }
    EXPECT_EQ(OceanGPUQueryTestAccess::StoredCount(query), 0u);
}

// Clear ends the GPU request of each body: the request that waits leaves the queue, and the result of the request in
// flight is dropped when it returns.
TEST(OceanQueryStorageTests, ClearLeavesNoGPURequestOrResult)
{
    OceanRenderFeature feature;
    MakeWaterWithGPUQuery(feature);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    OceanGPUQuery& query = feature.GetGPUQuery();
    GPUQueryRender render(query);

    SubmitBody(provider, 0u, 0.0);
    SubmitBody(provider, 1u, 0.0);
    provider.Update();
    render.Render(0u);
    ASSERT_EQ(OceanGPUQueryTestAccess::WaitingCount(query), 1u);

    provider.Clear();
    EXPECT_EQ(OceanGPUQueryTestAccess::WaitingCount(query), 0u);
    for (uint32 frame = 1u; frame < 1u + kSettleFrames; ++frame)
    {
        provider.Update();
        render.Render(frame);
    }
    EXPECT_EQ(OceanGPUQueryTestAccess::StoredCount(query), 0u);
}

// The update of the frame that the last water leaves ends every GPU request: the queue and the store are empty, and
// a result that was in flight is dropped. Water that returns starts clean: its first dispatch is its own request.
TEST(OceanQueryStorageTests, TheWaterLeavingEndsEveryGPURequestAndReturningWaterStartsClean)
{
    OceanRenderFeature feature;
    MakeWaterWithGPUQuery(feature);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    OceanGPUQuery& query = feature.GetGPUQuery();
    GPUQueryRender render(query);

    constexpr uint32 kFramesWithWater = 10u;
    for (uint32 frame = 0u; frame < kFramesWithWater; ++frame)
        RunFrame(provider, render, kBatchCount, frame);
    // Two more bodies submit once in the last frame with water: one request goes in flight and one waits.
    SubmitBody(provider, kBatchCount, 0.0);
    SubmitBody(provider, kBatchCount + 1u, 0.0);
    RunFrame(provider, render, kBatchCount, kFramesWithWater);

    // The frame the water goes: the extraction clears the water and updates the provider once. The render node
    // declares nothing with no water, so it neither polls nor dispatches.
    feature.SetHasOcean(false);
    provider.Update();
    EXPECT_EQ(OceanGPUQueryTestAccess::WaitingCount(query), 0u);
    EXPECT_EQ(OceanGPUQueryTestAccess::StoredCount(query), 0u);

    constexpr uint32 kFrameWaterReturns = kFramesWithWater + 1u + kFramesWithoutWater;
    constexpr uint32 kNewBody = kBatchCount + 2u;
    feature.SetHasOcean(true);
    SubmitBody(provider, kNewBody, 0.0);
    provider.Update();
    const std::vector<Mathematics::WorldPosition> dispatched = render.Render(kFrameWaterReturns);
    EXPECT_EQ(OceanGPUQueryTestAccess::StoredCount(query), 0u);
    EXPECT_EQ(OceanGPUQueryTestAccess::WaitingCount(query), 0u);
    Mathematics::WorldPosition newProbes[kProbeCount]{};
    FillProbes(kNewBody, 0.0, newProbes);
    ASSERT_EQ(dispatched.size(), kProbeCount);
    for (uint32 point = 0u; point < kProbeCount; ++point)
        EXPECT_EQ(dispatched[point], newProbes[point]) << "point " << point;
}

// A body that submits in each frame reads, value for value, what a provider with no GPU query gives it.
TEST(OceanQueryStorageTests, ABodyThatSubmitsInEachFrameReadsTheFallbackValueForValue)
{
    OceanRenderFeature feature;
    MakeWaterWithGPUQuery(feature);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    GPUQueryRender render(feature.GetGPUQuery());
    OceanRenderFeature fallbackFeature;
    fallbackFeature.SetHasOcean(true);
    auto& fallback = static_cast<OceanFeatureCollisionProvider&>(fallbackFeature.GetCollisionProvider());

    constexpr uint32 kBodies = 2u;
    constexpr uint32 kFrames = 12u;
    constexpr float32 kFrameSeconds = 1.0f / 60.0f;
    for (uint32 frame = 0u; frame < kFrames; ++frame)
    {
        const OceanParamsGPU params = MakeOneWaveParams(static_cast<float32>(frame) * kFrameSeconds);
        feature.SetParams(params);
        fallbackFeature.SetParams(params);
        OceanCollisionQueryHandle handles[kBodies]{};
        OceanCollisionQueryHandle fallbackHandles[kBodies]{};
        for (uint32 body = 0u; body < kBodies; ++body)
        {
            handles[body] = SubmitBody(provider, body, static_cast<float64>(frame) * kFrameDrift);
            fallbackHandles[body] = SubmitBody(fallback, body, static_cast<float64>(frame) * kFrameDrift);
        }
        provider.Update();
        fallback.Update();
        render.Render(frame);
        for (uint32 body = 0u; body < kBodies; ++body)
        {
            SCOPED_TRACE(testing::Message() << "frame " << frame << ", body " << body);
            ExpectSameResults(provider, handles[body], fallback, fallbackHandles[body]);
        }
    }
}

// A body that submits once and waits reads the GPU result of its points.
TEST(OceanQueryStorageTests, ABodyThatSubmitsOnceReadsItsGPUResult)
{
    OceanRenderFeature feature;
    MakeWaterWithGPUQuery(feature);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    OceanGPUQuery& query = feature.GetGPUQuery();
    GPUQueryRender render(query);

    const OceanCollisionQueryHandle handle = SubmitBody(provider, 0u, 0.0);
    for (uint32 frame = 0u; frame <= kGPUReturnFrames; ++frame)
    {
        provider.Update();
        render.Render(frame);
    }
    provider.Update();

    Mathematics::WorldPosition probes[kProbeCount]{};
    FillProbes(0u, 0.0, probes);
    OceanSurfaceSample surface[kProbeCount]{};
    ASSERT_TRUE(provider.CopyResults(handle, surface, nullptr, kProbeCount));
    for (uint32 point = 0u; point < kProbeCount; ++point)
    {
        EXPECT_EQ(surface[point].Source, OceanQuerySource::GPUQuery) << "point " << point;
        EXPECT_EQ(surface[point].PositionWS.Y, probes[point].Y + kGPUSampleHeight) << "point " << point;
    }
    EXPECT_EQ(OceanGPUQueryTestAccess::WaitingCount(query), 0u);
    EXPECT_EQ(OceanGPUQueryTestAccess::StoredCount(query), 0u);
}

// A body steps in every fourth frame, as buoyancy with 60 Hz steps does at 240 frames a second, and one more step
// comes two frames after a step. The GPU round trip is shorter than four frames, so the body reads the GPU results of
// its last probes before that short step and again soon after it, in both modes that read them.
TEST(OceanQueryStorageTests, ABodyThatStepsSlowerThanTheGPURoundTripReadsGPUResultsAgainAfterAShortStep)
{
    constexpr uint32 kStepFrames = 4u;
    constexpr uint32 kShortStepFrame = 30u;
    constexpr uint32 kFrames = 80u;
    // The next step comes two frames after the short step, before the GPU result of the short step returns. Its last
    // two submit intervals are both shorter than the round trip, so it queues no GPU request. The two steps that read
    // the results of these two steps read no GPU result.
    constexpr uint32 kStepsWithoutGPUResultAfterShortStep = 2u;
    for (const OceanCollisionProviderMode mode :
         {OceanCollisionProviderMode::Auto, OceanCollisionProviderMode::GPUQueries})
    {
        SCOPED_TRACE(mode == OceanCollisionProviderMode::Auto ? "Auto" : "GPU Queries");
        OceanRenderFeature feature;
        MakeWaterWithGPUQuery(feature);
        auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
        provider.SetMode(mode);
        GPUQueryRender render(feature.GetGPUQuery());

        OceanCollisionQueryHandle handle = 0u;
        float64 lastStepOffset = 0.0;
        uint32 stepsBefore = 0u;
        uint32 gpuReadsBefore = 0u;
        uint32 stepsAfter = 0u;
        uint32 gpuReadsAfter = 0u;
        for (uint32 frame = 0u; frame < kFrames; ++frame)
        {
            if (frame % kStepFrames == 0u || frame == kShortStepFrame)
            {
                // As the buoyancy system does, the body reads the results of its last step before it submits.
                const bool readsGPU = handle != 0u && ReadsGPUResultsOf(provider, handle, lastStepOffset);
                if (handle != 0u && frame < kShortStepFrame)
                {
                    ++stepsBefore;
                    gpuReadsBefore += readsGPU ? 1u : 0u;
                }
                else if (frame > kShortStepFrame)
                {
                    ++stepsAfter;
                    gpuReadsAfter += readsGPU ? 1u : 0u;
                }
                lastStepOffset = static_cast<float64>(frame) * kFrameDrift;
                handle = SubmitBody(provider, 0u, lastStepOffset);
            }
            provider.Update();
            render.Render(frame);
        }
        EXPECT_EQ(gpuReadsBefore, stepsBefore) << "steps before the short step that read GPU results";
        EXPECT_GE(gpuReadsAfter + kStepsWithoutGPUResultAfterShortStep, stepsAfter)
            << "steps after the short step that read GPU results: " << gpuReadsAfter;
        EXPECT_EQ(provider.GetStatus(handle), OceanQueryStatus::Success);
    }
}

// A body steps in every fourth frame. In one frame two other bodies queue their requests first, so a GPU result of
// the body's submit in that frame cannot return before its next step, and that submit queues no request. The next step
// reads no new GPU result. From the step after it, the body reads GPU results again, in both modes that read them.
TEST(OceanQueryStorageTests, ABodyWhoseGPUResultIsLateBehindOtherRequestsReadsGPUResultsAgainFromTheStepAfter)
{
    constexpr uint32 kFirstStepFrame = 8u;
    // Bodies 1 and 2 submit before body 0 in frame 0 and no batch is removed, so the update visits their batches
    // first. They submit again in this frame.
    constexpr uint32 kQueueFrame = 20u;
    // The run ends before a step frame, so its last update takes the GPU result of the last step.
    constexpr uint32 kFrames = 72u;
    constexpr uint32 kStepsWithoutGPUResult = 1u;
    for (const OceanCollisionProviderMode mode :
         {OceanCollisionProviderMode::Auto, OceanCollisionProviderMode::GPUQueries})
    {
        SCOPED_TRACE(mode == OceanCollisionProviderMode::Auto ? "Auto" : "GPU Queries");
        OceanRenderFeature feature;
        MakeWaterWithGPUQuery(feature);
        auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
        provider.SetMode(mode);
        OceanGPUQuery& query = feature.GetGPUQuery();
        GPUQueryRender render(query);
        SteadyBody body(provider, kFirstStepFrame, kQueueFrame);
        for (uint32 frame = 0u; frame < kFrames; ++frame)
        {
            if (frame == 0u || frame == kQueueFrame)
            {
                SubmitBody(provider, 1u, 0.0);
                SubmitBody(provider, 2u, 0.0);
            }
            body.Step(frame);
            provider.Update();
            if (frame == kQueueFrame)
                EXPECT_EQ(OceanGPUQueryTestAccess::WaitingCount(query), 2u) << "requests of the queue frame";
            render.Render(frame);
        }
        EXPECT_GE(body.GPUReads() + kStepsWithoutGPUResult, body.Steps())
            << "steps after the queue frame that read GPU results: " << body.GPUReads() << " of " << body.Steps();
        EXPECT_EQ(provider.GetStatus(body.Handle()), OceanQueryStatus::Success);
    }
}

// Three other bodies submit once in the frame before a step of a body that steps in every fourth frame. Two of their
// requests still wait at that step, so a request of the step would return after the next step: the step queues none.
TEST(OceanQueryStorageTests, ABodyQueuesNoGPURequestBehindRequestsThatWaitFromAFormerFrame)
{
    constexpr uint32 kOtherBodiesFrame = 19u;
    constexpr uint32 kOtherBodies = 3u;
    constexpr uint32 kStepFrame = kOtherBodiesFrame + 1u;
    OceanRenderFeature feature;
    MakeWaterWithGPUQuery(feature);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    OceanGPUQuery& query = feature.GetGPUQuery();
    GPUQueryRender render(query);
    SteadyBody body(provider, 0u, 0u);
    for (uint32 frame = 0u; frame <= kStepFrame; ++frame)
    {
        for (uint32 other = 1u; frame == kOtherBodiesFrame && other <= kOtherBodies; ++other)
            SubmitBody(provider, other, 0.0);
        body.Step(frame);
        provider.Update();
        if (frame == kStepFrame)
            EXPECT_EQ(OceanGPUQueryTestAccess::WaitingCount(query), kOtherBodies - 1u) << "requests after the step";
        render.Render(frame);
    }
}

// A body steps in every fourth frame, and the GPU returns one dispatch of the body after the body's next submit.
// That step reads no new GPU result. From the step after it, the body reads the GPU results of its last probes again,
// in both modes that read them.
TEST(OceanQueryStorageTests, ABodyWhoseGPUResultTheGPUReturnsLateReadsGPUResultsAgainFromTheStepAfter)
{
    constexpr uint32 kFirstStepFrame = 8u;
    // The dispatch of this step frame is ready in the frame of the next step, after the update of that frame.
    constexpr uint32 kLateDispatchFrame = 20u;
    constexpr uint32 kLateReturnFrames = SteadyBody::kStepFrames;
    // The run ends before a step frame, so its last update takes the GPU result of the last step.
    constexpr uint32 kFrames = 72u;
    for (const OceanCollisionProviderMode mode :
         {OceanCollisionProviderMode::Auto, OceanCollisionProviderMode::GPUQueries})
    {
        SCOPED_TRACE(mode == OceanCollisionProviderMode::Auto ? "Auto" : "GPU Queries");
        OceanRenderFeature feature;
        MakeWaterWithGPUQuery(feature);
        auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
        provider.SetMode(mode);
        GPUQueryRender render(feature.GetGPUQuery());
        SteadyBody body(provider, kFirstStepFrame, kLateDispatchFrame + SteadyBody::kStepFrames);
        for (uint32 frame = 0u; frame < kFrames; ++frame)
        {
            body.Step(frame);
            provider.Update();
            render.Render(frame, frame == kLateDispatchFrame ? kLateReturnFrames : kGPUReturnFrames);
        }
        EXPECT_EQ(body.GPUReads(), body.Steps()) << "steps from the second step after the late dispatch";
        EXPECT_EQ(provider.GetStatus(body.Handle()), OceanQueryStatus::Success);
    }
}

// A body in GPU Queries mode reads its last GPU result while a newer one can still return. When the GPU returns each
// dispatch after the body's next submit, no newer one comes. The seventh such submit ends the old result, which
// belongs to a place that the body left. The body reads GPU results again when they return in time.
TEST(OceanQueryStorageTests, ABodyInGPUQueriesModeStopsReadingAResultThatNoNewerOneReplaces)
{
    constexpr uint32 kFirstLateFrame = 5u * SteadyBody::kStepFrames;
    constexpr uint32 kSeventhLateFrame = kFirstLateFrame + 6u * SteadyBody::kStepFrames;
    constexpr uint32 kFirstTimelyFrame = 15u * SteadyBody::kStepFrames;
    constexpr uint32 kFrames = 25u * SteadyBody::kStepFrames;
    OceanRenderFeature feature;
    MakeWaterWithGPUQuery(feature);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    provider.SetMode(OceanCollisionProviderMode::GPUQueries);
    GPUQueryRender render(feature.GetGPUQuery());
    SteadyBody body(provider, 0u, kFirstTimelyFrame + SteadyBody::kStepFrames);
    OceanSurfaceSample surface[kProbeCount]{};
    for (uint32 frame = 0u; frame < kFrames; ++frame)
    {
        body.Step(frame);
        provider.Update();
        // A dispatch of a late frame is ready in the frame of the next step, after the update of that frame.
        const bool late = frame >= kFirstLateFrame && frame < kFirstTimelyFrame;
        render.Render(frame, late ? SteadyBody::kStepFrames : kGPUReturnFrames);
        if (late)
            EXPECT_EQ(provider.CopyResults(body.Handle(), surface, nullptr, kProbeCount), frame < kSeventhLateFrame)
                << "frame " << frame;
    }
    EXPECT_GT(body.Steps(), 0u);
    EXPECT_EQ(body.GPUReads(), body.Steps()) << "steps after the GPU results return in time again";
}

// Buoyancy with 60 Hz steps at 144 frames a second has uneven step intervals. With a GPU round trip of three updates,
// one of five submits gets a GPU result. In GPU Queries mode, each step after the first result still reads one.
TEST(OceanQueryStorageTests, ABodyInGPUQueriesModeReadsAGPUResultAtEachStepOfUnevenIntervals)
{
    constexpr uint32 kStepIntervals[] = {2u, 2u, 3u, 2u, 3u}; // frames
    constexpr uint32 kReturnFrames = GPUReturnFramesOfRoundTrip(3u);
    constexpr uint32 kSteps = 50u;
    OceanRenderFeature feature;
    MakeWaterWithGPUQuery(feature);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    provider.SetMode(OceanCollisionProviderMode::GPUQueries);
    GPUQueryRender render(feature.GetGPUQuery());
    OceanCollisionQueryHandle handle = 0u;
    uint32 nextStepFrame = 0u;
    uint32 step = 0u;
    uint32 stepsFromFirstResult = 0u;
    uint32 stepsWithAResult = 0u;
    for (uint32 frame = 0u; step < kSteps; ++frame)
    {
        if (frame == nextStepFrame)
        {
            OceanSurfaceSample surface[kProbeCount]{};
            const bool readsGPU = provider.CopyResults(handle, surface, nullptr, kProbeCount) &&
                                  surface[0].Source == OceanQuerySource::GPUQuery;
            stepsWithAResult += readsGPU ? 1u : 0u;
            stepsFromFirstResult += stepsWithAResult != 0u ? 1u : 0u;
            handle = SubmitBody(provider, 0u, static_cast<float64>(frame) * kFrameDrift);
            nextStepFrame += kStepIntervals[step % std::size(kStepIntervals)];
            ++step;
        }
        provider.Update();
        render.Render(frame, kReturnFrames);
    }
    EXPECT_GT(stepsWithAResult, 0u);
    EXPECT_EQ(stepsWithAResult, stepsFromFirstResult) << "steps from the first GPU result that read one";
}

// Two other bodies queue their first requests before the first request of a body that steps in every fourth frame,
// so its first GPU result returns after its second step. From its third step on, the body reads the GPU results of
// its last probes.
TEST(OceanQueryStorageTests, ABodyWhoseFirstGPUResultIsLateReadsGPUResultsFromItsThirdStep)
{
    constexpr uint32 kFrames = 40u;
    OceanRenderFeature feature;
    MakeWaterWithGPUQuery(feature);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    GPUQueryRender render(feature.GetGPUQuery());
    // The first step is in frame 0 and the second in the next step frame. The steps after the second are counted.
    SteadyBody body(provider, 0u, SteadyBody::kStepFrames);
    for (uint32 frame = 0u; frame < kFrames; ++frame)
    {
        if (frame == 0u)
        {
            SubmitBody(provider, 1u, 0.0);
            SubmitBody(provider, 2u, 0.0);
        }
        body.Step(frame);
        provider.Update();
        render.Render(frame);
    }
    EXPECT_EQ(body.GPUReads(), body.Steps()) << "steps from the third step";
}

// A body steps in every second frame, as buoyancy with 60 Hz steps does at 120 frames a second, from a frame after the
// first GPU result returns. Its submits come faster than the GPU round trip, so it queues no request after its first,
// and no request of it waits after its second update.
TEST(OceanQueryStorageTests, ABodyThatStepsInEverySecondFrameQueuesNoGPURequestAfterItsFirst)
{
    constexpr uint32 kStepFrames = 2u;
    // Body 1 submits once in frame 0. The first step of body 0 is in this frame, after the result of body 1 returns.
    constexpr uint32 kFirstStepFrame = kSettleFrames;
    constexpr uint32 kFrames = 60u;
    OceanRenderFeature feature;
    MakeWaterWithGPUQuery(feature);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    OceanGPUQuery& query = feature.GetGPUQuery();
    GPUQueryRender render(query);

    uint32 dispatchesAfterFirst = 0u;
    uint32 updatesWithAWaitingRequest = 0u;
    SubmitBody(provider, 1u, 0.0);
    for (uint32 frame = 0u; frame < kFrames; ++frame)
    {
        if (frame >= kFirstStepFrame && (frame - kFirstStepFrame) % kStepFrames == 0u)
            SubmitBody(provider, 0u, static_cast<float64>(frame) * kFrameDrift);
        provider.Update();
        if (frame > kFirstStepFrame && OceanGPUQueryTestAccess::WaitingCount(query) != 0u)
            ++updatesWithAWaitingRequest;
        const bool dispatched = !render.Render(frame).empty();
        if (frame > kFirstStepFrame && dispatched)
            ++dispatchesAfterFirst;
    }
    EXPECT_EQ(dispatchesAfterFirst, 0u) << "dispatches after the first request of the body";
    EXPECT_EQ(updatesWithAWaitingRequest, 0u) << "updates from the second update of the body with a request that waits";
}

// A body submits in each update, as the buoyancy system makes it when a step runs in each frame. At each round trip
// that the model plays, the result of a submit cannot return before the next submit, so the body queues no GPU request
// after its first.
TEST(OceanQueryStorageTests, ABodyThatSubmitsInEachUpdateQueuesNoGPURequestAfterItsFirst)
{
    constexpr uint32 kFrames = 60u;
    for (const uint32 roundTrip : {2u, 3u, 4u})
    {
        SCOPED_TRACE(testing::Message() << "round trip of " << roundTrip << " updates");
        OceanRenderFeature feature;
        MakeWaterWithGPUQuery(feature);
        auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
        OceanGPUQuery& query = feature.GetGPUQuery();
        GPUQueryRender render(query);
        uint32 updatesThatQueue = 0u;
        for (uint32 frame = 0u; frame < kFrames; ++frame)
        {
            SubmitBody(provider, 0u, static_cast<float64>(frame) * kFrameDrift);
            provider.Update();
            // The render of each frame takes the one request that waits, so a request that waits now is new.
            if (frame > 0u && OceanGPUQueryTestAccess::WaitingCount(query) != 0u)
                ++updatesThatQueue;
            render.Render(frame, GPUReturnFramesOfRoundTrip(roundTrip));
        }
        EXPECT_EQ(updatesThatQueue, 0u) << "updates after the first that queue a GPU request";
    }
}

// A body steps 1 and 3 frames apart in turn, and the GPU round trip is 2 updates. The submit before each long interval
// queues a GPU request, so the body reads the GPU results of its last probes at each step after a long interval.
TEST(OceanQueryStorageTests, ABodyWhoseStepsAlternateAroundARoundTripOfTwoReadsGPUResultsAfterEachLongInterval)
{
    constexpr uint32 kRoundTrip = 2u;
    constexpr uint32 kShortIntervalFrames = 1u;
    constexpr uint32 kLongIntervalFrames = 3u;
    EXPECT_EQ(CountGPUReadsAfterLongIntervals(kRoundTrip, kShortIntervalFrames, kLongIntervalFrames),
              kCountedStepsAfterLongInterval)
        << "steps after a long interval that read GPU results";
}

// A body steps 2 and 4 frames apart in turn, and the GPU round trip is 3 updates. The submit before each long interval
// queues a GPU request, so the body reads the GPU results of its last probes at each step after a long interval.
TEST(OceanQueryStorageTests, ABodyWhoseStepsAlternateAroundARoundTripOfThreeReadsGPUResultsAfterEachLongInterval)
{
    constexpr uint32 kRoundTrip = 3u;
    constexpr uint32 kShortIntervalFrames = 2u;
    constexpr uint32 kLongIntervalFrames = 4u;
    EXPECT_EQ(CountGPUReadsAfterLongIntervals(kRoundTrip, kShortIntervalFrames, kLongIntervalFrames),
              kCountedStepsAfterLongInterval)
        << "steps after a long interval that read GPU results";
}

// A body steps 3 and 5 frames apart in turn, and the GPU round trip is 4 updates. The submit before each long interval
// queues a GPU request, so the body reads the GPU results of its last probes at each step after a long interval.
TEST(OceanQueryStorageTests, ABodyWhoseStepsAlternateAroundARoundTripOfFourReadsGPUResultsAfterEachLongInterval)
{
    constexpr uint32 kRoundTrip = 4u;
    constexpr uint32 kShortIntervalFrames = 3u;
    constexpr uint32 kLongIntervalFrames = 5u;
    EXPECT_EQ(CountGPUReadsAfterLongIntervals(kRoundTrip, kShortIntervalFrames, kLongIntervalFrames),
              kCountedStepsAfterLongInterval)
        << "steps after a long interval that read GPU results";
}

// Two views declare the water in each frame, so the render node polls the GPU query twice in a frame and dispatches
// once. A body that steps in every fourth frame reads the GPU results of its last probes from its second step on.
TEST(OceanQueryStorageTests, ABodyInFramesOfTwoViewsReadsGPUResultsFromItsSecondStep)
{
    constexpr uint32 kViewCount = 2u;
    constexpr uint32 kFrames = 40u;
    OceanRenderFeature feature;
    MakeWaterWithGPUQuery(feature);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    GPUQueryRender render(feature.GetGPUQuery(), kViewCount);
    SteadyBody body(provider, 0u, 0u);
    for (uint32 frame = 0u; frame < kFrames; ++frame)
    {
        body.Step(frame);
        provider.Update();
        render.Render(frame);
    }
    EXPECT_EQ(body.GPUReads(), body.Steps()) << "steps from the second step";
}

// Two windows draw the water, each in one view. The device takes its next frame index at the present of each window,
// so the render node polls the GPU query at two device frame indices between two updates. A body steps in every fourth
// frame. The GPU query counts one frame for each update, so its round trip prediction is the prediction of one window.
TEST(OceanQueryStorageTests, TwoWindowsThatDrawTheWaterGiveTheRoundTripPredictionOfOneWindow)
{
    constexpr uint32 kWindowCount = 2u;
    constexpr uint32 kFrames = 40u;
    OceanRenderFeature oneWindowFeature;
    OceanRenderFeature twoWindowFeature;
    MakeWaterWithGPUQuery(oneWindowFeature);
    MakeWaterWithGPUQuery(twoWindowFeature);
    auto& oneWindowProvider = static_cast<OceanFeatureCollisionProvider&>(oneWindowFeature.GetCollisionProvider());
    auto& twoWindowProvider = static_cast<OceanFeatureCollisionProvider&>(twoWindowFeature.GetCollisionProvider());
    GPUQueryRender oneWindow(oneWindowFeature.GetGPUQuery());
    GPUQueryRender twoWindows(twoWindowFeature.GetGPUQuery(), kWindowCount);
    uint32 updatesWithAnotherPrediction = 0u;
    for (uint32 frame = 0u; frame < kFrames; ++frame)
    {
        if (frame % SteadyBody::kStepFrames == 0u)
        {
            SubmitBody(oneWindowProvider, 0u, static_cast<float64>(frame) * kFrameDrift);
            SubmitBody(twoWindowProvider, 0u, static_cast<float64>(frame) * kFrameDrift);
        }
        oneWindowProvider.Update();
        twoWindowProvider.Update();
        if (OceanGPUQueryTestAccess::PredictRoundTripFrames(twoWindowFeature.GetGPUQuery()) !=
            OceanGPUQueryTestAccess::PredictRoundTripFrames(oneWindowFeature.GetGPUQuery()))
        {
            ++updatesWithAnotherPrediction;
        }
        oneWindow.Render(frame);
        twoWindows.Render(frame);
    }
    EXPECT_EQ(updatesWithAnotherPrediction, 0u) << "updates with a round trip prediction other than with one window";
}

// The view of a second window polls the dispatch of the first window before the next update, and the GPU has run it.
// That return counts one frame, the fewest that a prediction uses. A later return two frames after its dispatch keeps
// the prediction of that first return.
TEST(OceanQueryStorageTests, AReturnBeforeTheNextUpdateKeepsTheRoundTripPredictionOfOneFrame)
{
    constexpr uint32 kWindowCount = 2u;
    constexpr uint32 kSameFrameReturn = 0u;
    constexpr uint32 kLaterReturnFrame = 1u + kGPUReturnFrames;
    OceanRenderFeature feature;
    MakeWaterWithGPUQuery(feature);
    auto& provider = static_cast<OceanFeatureCollisionProvider&>(feature.GetCollisionProvider());
    OceanGPUQuery& query = feature.GetGPUQuery();
    GPUQueryRender render(query, kWindowCount);

    SubmitBody(provider, 0u, 0.0);
    provider.Update();
    render.Render(0u, kSameFrameReturn);
    const uint64 predictionAfterFirstReturn = OceanGPUQueryTestAccess::PredictRoundTripFrames(query);
    SubmitBody(provider, 1u, 0.0);
    for (uint32 frame = 1u; frame <= kLaterReturnFrame; ++frame)
    {
        provider.Update();
        render.Render(frame);
    }
    provider.Update();
    EXPECT_EQ(OceanGPUQueryTestAccess::PredictRoundTripFrames(query), predictionAfterFirstReturn)
        << "the prediction after the first return: " << predictionAfterFirstReturn;
}

} // namespace GameEngine::Ocean
