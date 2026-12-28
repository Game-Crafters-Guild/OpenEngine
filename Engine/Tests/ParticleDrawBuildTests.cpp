// The particle draw build on the job workers: the draws and the records of one emitter after another, bit for bit, no
// allocation in a steady frame, and no worker for a small frame. The tests skip without Vulkan.

#include "ParticleExtractionTestSupport.h"
#include "ScopedCompatShaderProfile.h"

#include "Engine/Rendering/DrawCommand.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Memory/Testing/SettleThreadScratch.h"
#include "Particles/Rendering/ParticleRenderData.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::Testing::ExtractionFastPath;
using Particles::ParticleRenderData;

constexpr size_t kWorkers = 3;

// `perSecond` particles a second, born in a sphere 0.4 m in radius, which live 0.6 s and drift in gradient noise.
std::string DriftStack(uint32 perSecond, const std::string& processors = {})
{
    return R"({"version":1,"entryPhase":1,"lifetime":0.6,"phases":[{"id":1,"label":"Drift","processors":[)"
           R"({"type":"emitRate","id":2,"stage":"emission","parameters":{"rate":{"mode":"constant","value":)" +
           std::to_string(perSecond) +
           R"(}}},{"type":"shape","id":3,"stage":"birth","parameters":{"shape":"sphere","radius":0.4}})"
           R"(,{"type":"noise","id":5,"stage":"update","parameters":{"algorithm":"gradient","octaves":2}})" +
           processors + "]}]}";
}

// A trail of up to 12 points behind each particle.
constexpr const char* kTrail = R"(,{"type":"trail","id":6,"stage":"update","parameters":{"lifetime":0.4,"points":12}})";

// The layer that only the second view draws.
constexpr Rendering::RenderLayerMask kSecondLayer = Rendering::RenderLayerMask::FromLayer(3);

// What a view draws: the numbers of each draw, and on the compatibility profile the records that the draws read.
struct ViewDraws
{
    std::vector<std::array<uint64, 8>> Draws;
    std::vector<ParticleRenderData> Records;
};

// A scene of the comparison with the harness's view and a second one beside it.
struct Side
{
    ParticleScene Scene;
    Rendering::ViewId SecondView{};
    std::vector<ECS::Entity> Emitters;
    // Each material that a draw bound, in the order of their first draws.
    std::vector<const Engine::Renderer::Material*> Materials;

    bool Initialize(Rendering::IDevice* device, JobSystem::WorkStealingThreadPool* pool)
    {
        if (!Scene.Initialize(device, pool))
            return false;
        CameraData aside = MakeIdentityCamera();
        aside.cameraPos.x = 0.5f;
        aside.view = Mathematics::Matrix4x4::Translation(Mathematics::Vector3{-0.5f, 0.0f, 0.0f});
        aside.viewProj = aside.view;
        auto& views = Scene.h.rs.Views();
        const auto camera = views.AllocateCamera("SecondCamera");
        views.SetCameraData(camera, ::GameEngine::Tests::TestCameraWithEye(aside), kIdentityCameraRanges);
        SecondView = views.AllocateView("SecondView", camera);
        views.SetViewWorldId(SecondView, Scene.h.worldId);
        views.SetViewRenderLayerMask(SecondView, Rendering::RenderLayerMask::Default() | kSecondLayer);
        return true;
    }

    void AddEmitter(const GUID& stack, const Mathematics::Vector3& position, const ParticleRenderer& renderer)
    {
        Emitters.push_back(Scene.Spawn(stack, position, 1.0f, false, renderer, 256));
    }

    // Emitters of every kind that the build treats in its own way: trails, two meshes a particle, each draw order,
    // lights, a second layer, thinning, an emitter that no view sees, and one that a test can hold.
    void Fill(uint32 maxParticles)
    {
        const GUID drift = Scene.Stack(DriftStack(300));
        ParticleRenderer trails{};
        trails.TrailWidthMax = 0.01f;
        AddEmitter(Scene.Stack(DriftStack(200, kTrail)), {0.0f, 0.0f, 0.5f}, trails);
        ParticleRenderer meshes{};
        meshes.Meshes[0].Set(RegisterBoundedTriangle(Scene.h, 0.05f));
        meshes.Meshes[1] = meshes.Meshes[0];
        meshes.VelocityStretch = 0.1f;
        AddEmitter(drift, {0.2f, 0.1f, 0.5f}, meshes);
        for (const ParticleDrawOrder order : {ParticleDrawOrder::Spawn, ParticleDrawOrder::Lifetime,
                                              ParticleDrawOrder::ReverseLifetime, ParticleDrawOrder::ViewDepth})
        {
            ParticleRenderer ordered{};
            ordered.DrawOrder = order;
            ordered.Lighting = order == ParticleDrawOrder::Lifetime ? ParticleLightingMode::Lit : ParticleLightingMode::Unlit;
            AddEmitter(drift, {-0.3f, 0.2f, 0.5f}, ordered);
        }
        AddEmitter(Scene.Stack(DriftStack(40, kLight)), {0.5f, 0.0f, 0.5f}, ParticleRenderer{});
        ParticleRenderer secondLayer{};
        secondLayer.RenderLayers = kSecondLayer;
        AddEmitter(drift, {0.4f, -0.2f, 0.4f}, secondLayer);
        ParticleRenderer thinned{};
        thinned.ThinningStart = 0.2f;
        thinned.ThinningEnd = 0.9f;
        AddEmitter(drift, {0.1f, -0.4f, 0.6f}, thinned);
        AddEmitter(drift, {50.0f, 0.0f, 0.5f}, ParticleRenderer{});
        AddEmitter(drift, {0.0f, 0.3f, 0.3f}, ParticleRenderer{});
        ECS::Entity settings = Scene.h.world->Create();
        settings.Set(ParticleWorldSettings{maxParticles});
    }

    // Holds and releases the last emitter, moves the first and switches the renderer of the third one.
    void Command(int frame)
    {
        if (frame == 8 || frame == 24)
            Scene.SetSimulationSpeed(Emitters.back(), frame == 8 ? 0.0f : 1.0f);
        if (frame == 12)
            Emitters[2].SetEnabled<ParticleRenderer>(false);
        if (frame == 16)
            Emitters[2].SetEnabled<ParticleRenderer>(true);
        Emitters.front().Set(MakeTransformAt(0.01f * static_cast<float>(frame), 0.0f, 0.5f));
    }

    ViewDraws DrawsOf(Rendering::ViewId view)
    {
        ViewDraws draws;
        Scene.h.rs.EmitProducerForwardCommandsForView(view);
        const auto commands = Scene.h.rs.GetLateForwardCommands(view);
        for (const Engine::Renderer::DrawCommand& command : commands)
        {
            const auto known = std::find(Materials.begin(), Materials.end(), command.Material);
            const auto material = static_cast<uint64>(known - Materials.begin());
            if (known == Materials.end())
                Materials.push_back(command.Material);
            // On the compatibility profile the push constant is the first record of the draw.
            uint32 firstRecord = command.FirstInstance;
            if (!command.Bindings.Buffers.empty())
                std::memcpy(&firstRecord, command.Bindings.PushConstants.data(), sizeof(firstRecord));
            draws.Draws.push_back({material, command.Geometry.Mesh.id, static_cast<uint64>(command.VertexFlags),
                                   static_cast<uint64>(command.PassKeywords), command.IndexCount, command.InstanceCount,
                                   firstRecord, static_cast<uint64>(command.Producer)});
        }
        if (!commands.empty() && !commands.front().Bindings.Buffers.empty())
        {
            const auto& records = commands.front().Bindings.Buffers.front();
            draws.Records.resize(records.Range / sizeof(ParticleRenderData));
            auto* device = Scene.h.rs.GetDevice();
            const void* mapped = device->MapBuffer(records.Buffer);
            if (mapped)
                std::memcpy(draws.Records.data(), mapped, records.Range);
            else
                ADD_FAILURE() << "the record buffer of the view has no mapping";
            device->UnmapBuffer(records.Buffer);
        }
        return draws;
    }
};

void ExpectSameDraws(const ViewDraws& expected, const ViewDraws& actual)
{
    EXPECT_EQ(actual.Draws, expected.Draws);
    ASSERT_EQ(actual.Records.size(), expected.Records.size());
    for (size_t record = 0; record < expected.Records.size(); ++record)
        ASSERT_EQ(std::memcmp(&actual.Records[record], &expected.Records[record], sizeof(ParticleRenderData)), 0)
            << "record " << record << " of " << expected.Records.size();
}

void ExpectSameCounts(const Particles::ParticleExtractionStats& expected, const Particles::ParticleExtractionStats& actual)
{
    EXPECT_EQ(actual.EmittersVisited, expected.EmittersVisited);
    EXPECT_EQ(actual.EmittersBuilt, expected.EmittersBuilt);
    EXPECT_EQ(actual.EmittersDrawn, expected.EmittersDrawn);
    EXPECT_EQ(actual.RecordsBuilt, expected.RecordsBuilt);
    EXPECT_EQ(actual.RecordsKept, expected.RecordsKept);
    EXPECT_EQ(actual.RecordsDrawn, expected.RecordsDrawn);
    EXPECT_EQ(actual.SortCompares, expected.SortCompares);
    EXPECT_EQ(actual.RegroupLookups, expected.RegroupLookups);
    EXPECT_EQ(actual.LightsSubmitted, expected.LightsSubmitted);
}

void ExpectSameLights(std::span<const Engine::Renderer::ExtractedLight> expected,
                      std::span<const Engine::Renderer::ExtractedLight> actual)
{
    ASSERT_EQ(actual.size(), expected.size());
    for (size_t light = 0; light < expected.size(); ++light)
    {
        EXPECT_EQ(actual[light].SortId, expected[light].SortId) << "light " << light;
        EXPECT_EQ(actual[light].positionWS, expected[light].positionWS) << "light " << light;
    }
}

// The jobs that threads outside the pool published, helpers of a fork among them.
uint64 PublishedJobs(const JobSystem::WorkStealingThreadPool& pool)
{
    return pool.GetStatistics().GlobalPushes;
}

// Runs one frame and returns the jobs that its extraction published.
uint64 JobsOfExtraction(ParticleScene& scene, const JobSystem::WorkStealingThreadPool& pool)
{
    scene.Simulate();
    const uint64 before = PublishedJobs(pool);
    scene.Extract();
    return PublishedJobs(pool) - before;
}
} // namespace

// The workers give the draws that one emitter after another gives: the records that each view reads, their order, the
// draws, the lights and the counts. Once with room for every record, and once with a record budget that cuts them.
TEST_F(ExtractionFastPathTest, TheWorkersBuildTheDrawsOfOneEmitterAfterAnother)
{
    constexpr uint32 kRoomForAll = 65536;
    constexpr uint32 kShort = 160;
    for (const bool compat : {true, false})
        for (const uint32 maxParticles : {kRoomForAll, kShort})
        {
            SCOPED_TRACE((compat ? "compatibility profile, " : "full profile, ") + std::to_string(maxParticles) + " particles");
            JobSystem::WorkStealingThreadPool pool(kWorkers);
            Side serial;
            Side workers;
            ASSERT_TRUE(serial.Initialize(m_Device, nullptr));
            ASSERT_TRUE(workers.Initialize(m_Device, &pool));
            // After the render services start: they set the profile of their device.
            std::optional<TestSupport::ScopedCompatShaderProfile> profile;
            if (compat)
                profile.emplace();
            for (Side* side : {&serial, &workers})
            {
                side->Fill(maxParticles);
                side->Scene.Warm(2);
            }

            uint32 mostRecords = 0;
            uint32 mostKept = 0;
            uint32 mostLights = 0;
            size_t mostDraws = 0;
            for (int frame = 0; frame < 40; ++frame)
            {
                SCOPED_TRACE("frame " + std::to_string(frame));
                for (Side* side : {&serial, &workers})
                {
                    side->Command(frame);
                    side->Scene.Step();
                }
                const Particles::ParticleExtractionStats stats = workers.Scene.extraction.Stats();
                ExpectSameCounts(serial.Scene.extraction.Stats(), stats);
                ExpectSameLights(serial.Scene.h.rs.GetWorldLights(serial.Scene.h.worldId),
                                 workers.Scene.h.rs.GetWorldLights(workers.Scene.h.worldId));
                for (const auto& [serialView, workersView] : {std::pair{serial.Scene.h.viewId, workers.Scene.h.viewId},
                                                              std::pair{serial.SecondView, workers.SecondView}})
                {
                    const ViewDraws draws = workers.DrawsOf(workersView);
                    ExpectSameDraws(serial.DrawsOf(serialView), draws);
                    EXPECT_EQ(draws.Records.empty(), !compat) << "positive control: the records of the view were read";
                    mostDraws = std::max(mostDraws, draws.Draws.size());
                }
                if (HasFailure())
                    return;
                mostRecords = std::max(mostRecords, stats.RecordsBuilt + stats.RecordsKept);
                mostKept = std::max(mostKept, stats.RecordsKept);
                mostLights = std::max(mostLights, stats.LightsSubmitted);
            }
            EXPECT_GT(mostDraws, 1u) << "positive control: the particles draw in more than one draw";
            if (maxParticles == kShort)
            {
                EXPECT_EQ(mostRecords, 4u * kShort) << "the emitters fill the record budget and never pass it";
                continue;
            }
            EXPECT_GT(mostRecords, 4u * kShort) << "positive control: the short budget cuts this scene";
            EXPECT_GT(mostKept, 0u) << "positive control: the held emitter copies its records";
            EXPECT_GT(mostLights, 0u) << "positive control: the particles carry lights";
        }
}

// A view draws the records of an emitter that comes after one whose particles its distance thinning hides: each record
// that it reads is a record of the emitter that it shows.
TEST_F(ExtractionFastPathTest, AViewReadsTheRecordsOfAnEmitterAfterOneThatItHides)
{
    Side side;
    ASSERT_TRUE(side.Initialize(m_Device, nullptr));
    // After the render services start: they set the profile of their device.
    const TestSupport::ScopedCompatShaderProfile compat;
    const GUID stack = side.Scene.Stack(StillStack(4, 0.01f));
    ParticleRenderer hidden{};
    hidden.ThinningEnd = 0.1f;
    side.AddEmitter(stack, {-0.5f, 0.0f, 0.5f}, hidden);
    side.AddEmitter(stack, {0.5f, 0.0f, 0.5f}, ParticleRenderer{});
    side.Scene.Warm();
    ASSERT_EQ(side.Scene.extraction.Stats().RecordsBuilt, 8u) << "positive control: both emitters have records";

    const ViewDraws draws = side.DrawsOf(side.Scene.h.viewId);
    ASSERT_EQ(draws.Records.size(), 4u);
    for (const ParticleRenderData& record : draws.Records)
        EXPECT_FLOAT_EQ(record.PositionSize.x, 0.5f);
}

// A trail fades over the Trail Lifetime of its processor: between two points the opacity falls by the share of that
// lifetime that lies between them.
TEST_F(ExtractionFastPathTest, ATrailFadesOverTheLifetimeOfItsProcessor)
{
    // The emitter keeps one point for each step of its simulation.
    const float step = 1.0f / static_cast<float>(ParticleEmitter3D{}.TicksPerSecond);
    for (const float lifetime : {0.5f, 2.0f})
    {
        SCOPED_TRACE("a trail lifetime of " + std::to_string(lifetime) + " s");
        Side side;
        ASSERT_TRUE(side.Initialize(m_Device, nullptr));
        // After the render services start: they set the profile of their device.
        const TestSupport::ScopedCompatShaderProfile compat;
        ParticleRenderer renderer{};
        renderer.TrailOnly = true;
        renderer.TrailWidthMax = 0.01f;
        const std::string trail = R"(,{"type":"trail","id":6,"stage":"update","parameters":{"lifetime":)" +
                                  std::to_string(lifetime) + R"(,"points":64}})";
        side.AddEmitter(side.Scene.Stack(DriftStack(100, trail)), {0.0f, 0.0f, 0.5f}, renderer);
        side.Scene.Warm(30);

        const ViewDraws draws = side.DrawsOf(side.Scene.h.viewId);
        ASSERT_GT(draws.Records.size(), 100u) << "positive control: the trails draw";
        for (const ParticleRenderData& record : draws.Records)
            EXPECT_NEAR(record.AxisY.w - record.AxisX.w, step / lifetime, 1e-4f);
    }
}

// A stack with two Trail processors: each trail fades over the lifetime of the one that began it.
TEST_F(ExtractionFastPathTest, TrailsOfTwoProcessorsFadeOverTheirOwnLifetimes)
{
    const float step = 1.0f / static_cast<float>(ParticleEmitter3D{}.TicksPerSecond);
    Side side;
    ASSERT_TRUE(side.Initialize(m_Device, nullptr));
    // After the render services start: they set the profile of their device.
    const TestSupport::ScopedCompatShaderProfile compat;
    ParticleRenderer renderer{};
    renderer.TrailOnly = true;
    renderer.TrailWidthMax = 0.01f;
    // Half of the particles move to a second phase at their birth.
    const std::string phases =
        R"(,{"type":"trail","id":6,"stage":"update","parameters":{"lifetime":0.5,"points":64}})"
        R"(,{"type":"event","id":7,"stage":"event","parameters":{"trigger":"birth","action":"transition","probability":0.5,)"
        R"("destination":10}}]},{"id":10,"label":"Long","processors":[)"
        R"({"type":"noise","id":8,"stage":"update","parameters":{"algorithm":"gradient","octaves":2}})"
        R"(,{"type":"trail","id":9,"stage":"update","parameters":{"lifetime":2,"points":64}})";
    side.AddEmitter(side.Scene.Stack(DriftStack(100, phases)), {0.0f, 0.0f, 0.5f}, renderer);
    side.Scene.Warm(30);

    uint32 quick = 0;
    uint32 slow = 0;
    for (const ParticleRenderData& record : side.DrawsOf(side.Scene.h.viewId).Records)
    {
        const float fall = record.AxisY.w - record.AxisX.w;
        const bool isQuick = fall > step;
        EXPECT_NEAR(fall, step / (isQuick ? 0.5f : 2.0f), 1e-4f);
        ++(isQuick ? quick : slow);
    }
    EXPECT_GT(quick, 50u);
    EXPECT_GT(slow, 50u);
}

// A trail whose points run out before its lifetime ends still fades to nothing at its oldest point.
TEST_F(ExtractionFastPathTest, ATrailWithTooFewPointsForItsLifetimeFadesOut)
{
    Side side;
    ASSERT_TRUE(side.Initialize(m_Device, nullptr));
    // After the render services start: they set the profile of their device.
    const TestSupport::ScopedCompatShaderProfile compat;
    ParticleRenderer renderer{};
    renderer.TrailOnly = true;
    renderer.TrailWidthMax = 0.01f;
    // The default points hold half a second of the two.
    const std::string trail =
        R"(,{"type":"noise","id":5,"stage":"update","parameters":{"algorithm":"gradient","octaves":2}})"
        R"(,{"type":"trail","id":6,"stage":"update","parameters":{"lifetime":2}})";
    side.AddEmitter(side.Scene.Stack(StillStack(1, 0.01f, trail)), {0.0f, 0.0f, 0.5f}, renderer);
    side.Scene.Warm(60);

    const ViewDraws draws = side.DrawsOf(side.Scene.h.viewId);
    ASSERT_EQ(draws.Records.size(), 15u) << "positive control: the ring of 16 points is full";
    float oldest = 1.0f;
    float newest = 0.0f;
    for (const ParticleRenderData& record : draws.Records)
    {
        oldest = std::min(oldest, record.AxisX.w);
        newest = std::max(newest, record.AxisY.w);
    }
    EXPECT_NEAR(oldest, 0.0f, 1e-4f);
    EXPECT_NEAR(newest, 1.0f, 1e-4f);
}

// The extraction of a frame with many particles asks for workers. A frame with a few particles wakes none.
TEST_F(ExtractionFastPathTest, AFrameWithManyParticlesBuildsItsDrawsOnTheWorkers)
{
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device, &pool));
    const GUID few = scene.Stack(StillStack(2, 0.01f));
    for (int index = 0; index < 4; ++index)
        scene.Spawn(few, {0.0f, 0.0f, 0.5f});
    scene.Warm();
    const uint64 jobsOfFew = JobsOfExtraction(scene, pool);
    ASSERT_EQ(scene.extraction.Stats().RecordsDrawn, 8u);
    EXPECT_EQ(jobsOfFew, 0u) << "a frame of 8 particles in 4 emitters woke a worker";

    const GUID many = scene.Stack(StillStack(1024, 0.01f));
    for (int index = 0; index < 4; ++index)
        scene.Spawn(many, {0.0f, 0.0f, 0.5f}, 1.0f, false, ParticleRenderer{}, 1024);
    scene.Warm();
    const uint64 jobsOfMany = JobsOfExtraction(scene, pool);
    ASSERT_EQ(scene.extraction.Stats().RecordsDrawn, 8u + 4u * 1024u);
    EXPECT_GT(jobsOfMany, 0u) << "a frame of 4,104 particles stayed on the calling thread";
}

// The extraction of a steady frame allocates nothing on any thread.
TEST_F(ExtractionFastPathTest, ASteadyExtractionOnTheWorkersAllocatesNothing)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    JobSystem::WorkStealingThreadPool pool(kWorkers);
    Side side;
    ASSERT_TRUE(side.Initialize(m_Device, &pool));
    side.Fill(65536);
    side.Scene.Warm(2);
    side.Command(8);
    Memory::Testing::SettleThreadScratch();
    for (int frame = 0; frame < 240; ++frame)
        side.Scene.Step();

    uint64 allocated = 0;
    uint64 jobs = 0;
    for (int frame = 0; frame < 60; ++frame)
    {
        side.Scene.Simulate();
        const uint64 jobsBefore = PublishedJobs(pool);
        const Memory::AllocationCountScope allocations(Memory::CountWindow::Process);
        side.Scene.extraction.Extract(*side.Scene.h.world, side.Scene.h.worldId, &side.Scene.h.rs, kDt);
        allocated += allocations.Count();
        jobs += PublishedJobs(pool) - jobsBefore;
        side.Scene.h.world->SwapComponentDirtyFeed();
    }
    EXPECT_EQ(allocated, 0u);
    EXPECT_GT(side.Scene.extraction.Stats().RecordsKept, 0u) << "positive control: the held emitter copies its records";
    EXPECT_GT(jobs, 0u) << "positive control: the frames ran on the workers";
}
