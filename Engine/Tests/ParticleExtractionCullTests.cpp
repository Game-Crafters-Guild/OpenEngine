// Particle extraction draws only what a view can show, in depth order, and allocates nothing in a warm frame;
// particles of one draw class share a draw where their screen rectangles do not overlap. The extraction tests skip
// without Vulkan; the screen-rectangle and regroup tests need no device.

#include "ParticleExtractionTestSupport.h"
#include "ScopedCompatShaderProfile.h"

#include "Assets/AssetManager.h"
#include "Assets/MaterialAsset.h"
#include "Components/Rendering/ParticleRenderer.h"
#include "Components/Rendering/Particles.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "FileSystem/SharedFileRead.h"
#include "Mathematics/MatrixOps.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Particles/Assets/ParticleStackAsset.h"
#include "Particles/Rendering/ParticleExtraction.h"
#include "Particles/Systems/ParticleSimulationSystem.h"
#include "Rendering/ParticleRunRegroup.h"
#include "Scripting/ScriptsConfig.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <map>
#include <memory>
#include <numeric>
#include <random>
#include <string>
#include <vector>

namespace
{
using namespace GameEngine;
using namespace GameEngine::Testing::ExtractionFastPath;

// A stack of `count` particles 0.01 m across that are born together every `repeatInterval` seconds and live
// `lifetime` seconds.
std::string RepeatingBurst(uint32 count, float lifetime, float repeatInterval)
{
    return R"({"version":1,"entryPhase":1,"lifetime":)" + std::to_string(lifetime) +
           R"(,"phases":[{"id":1,"label":"Spawn","processors":[{"type":"emitBurst","id":2,"stage":"emission",)"
           R"("parameters":{"count":)" +
           std::to_string(count) + R"(,"repeatInterval":)" + std::to_string(repeatInterval) +
           R"(}},{"type":"property","id":3,"stage":"birth","parameters":{"target":"size","operation":"set","value":[)"
           R"({"mode":"constant","value":0.01}]}}]}]})";
}

// Places each particle at `x` on the X axis of the simulation space.
std::string PositionX(float x)
{
    return R"(,{"type":"property","id":5,"stage":"birth","parameters":{"target":"position","operation":"set",)"
           R"("basis":"current","space":"simulation","value":[{"mode":"constant","value":)" +
           std::to_string(x) + R"(},{"mode":"constant","value":0},{"mode":"constant","value":0}]}})";
}

// Sends each particle along X at `speed` meters per second.
std::string VelocityX(float speed)
{
    return R"(,{"type":"property","id":6,"stage":"birth","parameters":{"target":"velocity","operation":"set","value":[)"
           R"({"mode":"constant","value":)" +
           std::to_string(speed) + R"(},{"mode":"constant","value":0},{"mode":"constant","value":0}]}})";
}

// Sends each particle along -X at `speed` and records a trail behind it.
std::string TrailAlongMinusX(float speed)
{
    return VelocityX(-speed) + R"(,{"type":"trail","id":7,"stage":"update","parameters":{"lifetime":5,"points":8}})";
}

// How often the extraction checks a material asset that an emitter draws from for edits, in frames.
constexpr int kMaterialCheckInterval = 30;

// An Unlit material document with the base color `baseColor`, a JSON array of four numbers.
std::string UnlitMaterial(const std::string& baseColor)
{
    return R"({"schemaVersion":3,"materialName":"Smoke","lightingModel":"Unlit","properties":{"baseColor":)" +
           baseColor + "}}";
}

// Loads `json` into `asset`, as a reload of its file does.
bool Load(MaterialAsset& asset, const std::string& json)
{
    return asset.LoadFromData(std::vector<uint8>(json.begin(), json.end()));
}

// The engine over an empty workspace of its own: its asset manager holds the material assets that particle
// renderers name. The engine stops when the object goes.
class EngineMaterials
{
  public:
    EngineMaterials()
        : m_Workspace(std::filesystem::temp_directory_path() /
                      ("ge-particle-materials-" + GUID::Generate().ToCompactString())),
          m_PreviousDirectory(std::filesystem::current_path())
    {
        std::filesystem::create_directories(m_Workspace / "Assets");
        auto& engine = EngineCore::GetInstance();
        ScriptsConfig scripts;
        scripts.disableClr = true;
        scripts.enableHotReload = false;
        scripts.enableAsyncHotReload = false;
        scripts.enableAutoProjectGeneration = false;
        engine.SetScriptsConfig(scripts);
        ApplicationConfig config;
        config.WorkspaceDirectory = m_Workspace.string();
        config.EnableEditor = false;
        Started = engine.Initialize(config);
    }

    ~EngineMaterials()
    {
        EngineCore::GetInstance().Shutdown();
        std::filesystem::current_path(m_PreviousDirectory);
        std::error_code error;
        std::filesystem::remove_all(m_Workspace, error);
    }

    EngineMaterials(const EngineMaterials&) = delete;
    EngineMaterials& operator=(const EngineMaterials&) = delete;

    // A material asset loaded from `json`, in the engine's asset manager.
    std::shared_ptr<MaterialAsset> Add(const std::string& json)
    {
        const GUID guid = GUID::Generate();
        auto asset = std::make_shared<MaterialAsset>(guid, "smoke.material");
        EXPECT_TRUE(Load(*asset, json)) << json;
        EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(guid, asset);
        return asset;
    }

    bool Started = false;

  private:
    std::filesystem::path m_Workspace;
    std::filesystem::path m_PreviousDirectory;
};

} // namespace

// The harness's view sees three particles of one emitter. A lit emitter 100 m to the side of the view builds,
// uploads and sorts no record, and the light of its particle still reaches the world.
TEST_F(ExtractionFastPathTest, AnEmitterOutsideEveryViewBuildsNoRecordAndKeepsItsLight)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    scene.Spawn(scene.Stack(StillStack(3, 0.01f)), {0.0f, 0.0f, 0.5f});
    scene.Spawn(scene.Stack(StillStack(1, 0.01f, kLight)), {100.0f, 0.0f, 0.5f});
    scene.Warm();

    const Particles::ParticleExtractionStats stats = scene.extraction.Stats();
    ASSERT_EQ(stats.EmitterCount, 2u) << "positive control: both emitters are alive";
    EXPECT_EQ(stats.EmittersBuilt, 1u);
    EXPECT_EQ(stats.RecordsBuilt, 3u) << "only the seen emitter's particles are built and uploaded";
    EXPECT_EQ(stats.RecordsDrawn, 3u) << "positive control: the seen emitter's particles are drawn";
    const auto lights = scene.h.rs.GetWorldLights(scene.h.worldId);
    ASSERT_EQ(lights.size(), 1u) << "the light of the unseen emitter's particle still reaches the world";
    EXPECT_NEAR(lights[0].positionWS.X, 100.0, 1.0e-3);
}

// The view ends at x = 1. The particles reach 0.8 m without the emitter scale and 0.2 m with it.
TEST_F(ExtractionFastPathTest, ParticleScaleStillExtendsTheSpriteWhenTheEmitterScaleIsIgnored)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    const GUID stack = scene.Stack(StillStack(3, 0.25f,
        R"(,{"type":"property","id":4,"stage":"birth","parameters":{"target":"scale","operation":"set","value":[)"
        R"({"mode":"constant","value":4},{"mode":"constant","value":1},{"mode":"constant","value":1}]}})"));
    ECS::Entity emitter = scene.Spawn(stack, {1.5f, 0.0f, 0.5f}, 0.25f);
    scene.Warm();
    ASSERT_EQ(scene.extraction.Stats().RecordsDrawn, 3u);

    ParticleRenderer inherited{};
    inherited.InheritScale = true;
    emitter.Set(inherited);
    scene.Step();
    EXPECT_EQ(scene.extraction.Stats().RecordsDrawn, 0u);

    emitter.Set(ParticleRenderer{});
    scene.Step();
    EXPECT_EQ(scene.extraction.Stats().RecordsDrawn, 3u);
}

// The view ends at x = 1. After 16 frames the first sprite reaches 0.8 m. The younger one reaches only 0.2 m.
TEST_F(ExtractionFastPathTest, EachSpriteReachesTheViewWithItsOwnScale)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    const GUID stack = scene.Stack(StillStack(1, 0.25f,
        R"(,{"type":"emitBurst","id":4,"stage":"emission","parameters":{"time":0.2,"count":1}},)"
        R"({"type":"property","id":5,"stage":"update","parameters":{"target":"scale","operation":"set",)"
        R"("input":{"driver":"age"},"value":[{"mode":"curve","curve":[{"time":0.1,"value":1},{"time":0.15,"value":4}]},)"
        R"({"mode":"constant","value":1},{"mode":"constant","value":1}]}})"));
    const ECS::Entity emitter = scene.Spawn(stack, {1.5f, 0.0f, 0.5f});
    scene.Warm(15);

    const auto* state = scene.state->Emitters.Find(emitter.GetHandle());
    ASSERT_NE(state, nullptr);
    const auto& channels = (*state)->Simulation.Channels();
    ASSERT_EQ(channels.Count(), 2u);
    const auto scales = channels.Scales();
    ASSERT_FLOAT_EQ(scales[0].x, 4.0f);
    ASSERT_FLOAT_EQ(scales[1].x, 1.0f);
    EXPECT_EQ(scene.extraction.Stats().RecordsBuilt, 2u);
    EXPECT_EQ(scene.extraction.Stats().RecordsDrawn, 1u);
}

// Each emitter stands outside the view, and the cull sphere of its records reaches into it: by the particle's
// size, by the emitter's scale that the renderer inherits, by the emitter's scale that places a local-space
// particle, and by a trail. The view draws a record of each one, as it does when it tests each record.
TEST_F(ExtractionFastPathTest, AnEmitterOutsideAViewWhoseRecordsReachIntoItIsDrawn)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    scene.Spawn(scene.Stack(StillStack(1, 1.5f)), {1.5f, 0.0f, 0.5f});
    ParticleRenderer inheritsScale{};
    inheritsScale.InheritScale = true;
    scene.Spawn(scene.Stack(StillStack(1, 0.3f)), {1.5f, 0.0f, 0.5f}, 4.0f, false, inheritsScale);
    scene.Spawn(scene.Stack(StillStack(1, 0.3f, PositionX(-0.6f))), {3.0f, 0.0f, 0.5f}, 3.0f, true);
    ParticleRenderer trailOnly{};
    trailOnly.TrailOnly = true;
    scene.Spawn(scene.Stack(StillStack(1, 0.01f, TrailAlongMinusX(3.0f))), {1.6f, 0.0f, 0.5f}, 1.0f, false,
                trailOnly);
    scene.Warm(20);

    const Particles::ParticleExtractionStats stats = scene.extraction.Stats();
    ASSERT_EQ(stats.EmitterCount, 4u) << "positive control: every emitter is alive";
    EXPECT_EQ(stats.EmittersBuilt, 4u);
    EXPECT_EQ(stats.EmittersDrawn, 4u) << "a view draws a record of every emitter";
}

// A mesh particle outside the view whose mesh reaches into it is drawn. Its size of 0.3 alone reaches 0.24 m;
// the mesh of extent 1.41 m reaches past the edge of the view at x = 1.
TEST_F(ExtractionFastPathTest, AMeshParticleOutsideAViewWhoseMeshReachesIntoItIsDrawn)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    ParticleRenderer meshes{};
    meshes.Meshes[0].Set(RegisterBoundedTriangle(scene.h, 1.0f));
    scene.Spawn(scene.Stack(StillStack(1, 0.3f)), {1.6f, 0.0f, 0.5f}, 1.0f, false, meshes);
    scene.Warm();

    const Particles::ParticleExtractionStats stats = scene.extraction.Stats();
    ASSERT_EQ(stats.EmitterCount, 1u) << "positive control: the emitter is alive";
    EXPECT_EQ(stats.EmittersBuilt, 1u);
    EXPECT_EQ(stats.EmittersDrawn, 1u) << "the view draws the mesh";
}

// A sprite outside the view whose stretch along its motion reaches into it is drawn: a sprite that its velocity
// stretches, and one that faces along its motion. Each moves away from the view at 1 m/s with a stretch of 1.
TEST_F(ExtractionFastPathTest, AStretchedSpriteOutsideAViewWhoseStretchReachesIntoItIsDrawn)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    ParticleRenderer stretched{};
    stretched.VelocityStretch = 1.0f;
    ParticleRenderer alongMotion = stretched;
    alongMotion.Billboard = ParticleBillboard::ZAlongVelocity;
    scene.Spawn(scene.Stack(StillStack(1, 0.01f, VelocityX(1.0f))), {1.6f, 0.0f, 0.5f}, 1.0f, false, stretched);
    scene.Spawn(scene.Stack(StillStack(1, 0.01f, VelocityX(1.0f))), {1.6f, 0.0f, 0.5f}, 1.0f, false, alongMotion);
    scene.Warm();

    const Particles::ParticleExtractionStats stats = scene.extraction.Stats();
    ASSERT_EQ(stats.EmitterCount, 2u) << "positive control: both emitters are alive";
    EXPECT_EQ(stats.EmittersBuilt, 2u);
    EXPECT_EQ(stats.EmittersDrawn, 2u) << "the view draws both stretched sprites";
}

namespace
{
// A triangle 6 m tall that faces the camera plane, on particles 0.005 m in size that move at 0.1 m/s with a stretch
// of 0.4: the mesh's up axis grows to 0.045 m per meter, so its apex and its base reach 0.135 m from the particle
// along the camera's up axis. The size and the stretch alone give a radius of 0.064 m.
ParticleRenderer StretchedMesh(ParticleScene& scene)
{
    ParticleRenderer renderer{};
    renderer.Meshes[0].Set(RegisterBoundedTriangle(scene.h, 3.0f));
    renderer.Billboard = ParticleBillboard::FaceCamera;
    renderer.VelocityStretch = 0.4f;
    return renderer;
}

// The particles that StretchedMesh describes.
std::string StretchedMeshStack()
{
    return StillStack(1, 0.005f, VelocityX(0.1f));
}
} // namespace

// A stretched mesh particle 0.12 m above the view is drawn: the base of its mesh reaches 0.135 m down into the view.
// The frustum test grows a radius 1.5 times, which does not bring a radius of 0.064 m into the view.
TEST_F(ExtractionFastPathTest, AStretchedMeshParticleOutsideAViewWhoseStretchReachesIntoItIsDrawn)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    scene.Spawn(scene.Stack(StretchedMeshStack()), {0.0f, 1.12f, 0.5f}, 1.0f, false, StretchedMesh(scene));
    scene.Warm();

    const Particles::ParticleExtractionStats stats = scene.extraction.Stats();
    ASSERT_EQ(stats.EmitterCount, 1u) << "positive control: the emitter is alive";
    EXPECT_EQ(stats.EmittersDrawn, 1u) << "the view draws the stretched mesh";
}

// An emitter that only a second view sees is drawn: the first view looks at the origin, the second 100 m to the
// side, as a Scene View and a Game View do side by side.
TEST_F(ExtractionFastPathTest, AnEmitterThatOnlyASecondViewSeesIsDrawn)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    CameraData aside = MakeIdentityCamera();
    aside.cameraPos.x = 100.0f;
    aside.view = Mathematics::Matrix4x4::Translation(Mathematics::Vector3{-100.0f, 0.0f, 0.0f});
    aside.viewProj = aside.view;
    const auto camera = scene.h.rs.Views().AllocateCamera("AsideCamera");
    scene.h.rs.Views().SetCameraData(camera, ::GameEngine::Tests::TestCameraWithEye(aside), kIdentityCameraRanges);
    const auto view = scene.h.rs.Views().AllocateView("AsideView", camera);
    scene.h.rs.Views().SetViewWorldId(view, scene.h.worldId);
    scene.h.rs.Views().SetViewRenderLayerMask(view, Rendering::RenderLayerMask::Default());
    scene.Spawn(scene.Stack(StillStack(2, 0.01f)), {100.0f, 0.0f, 0.5f});
    scene.Warm();

    const Particles::ParticleExtractionStats stats = scene.extraction.Stats();
    ASSERT_EQ(stats.EmitterCount, 1u) << "positive control: the emitter is alive";
    EXPECT_EQ(stats.EmittersBuilt, 1u);
    EXPECT_EQ(stats.RecordsDrawn, 2u) << "the second view draws both records";
}

// Particles at different depths sort by their depths alone: no comparison reads two records. Particles that draw in the
// order of their age share the depth of their emitter, and comparisons order them.
TEST_F(ExtractionFastPathTest, OnlyParticlesAtOneDepthAreCompared)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    const GUID sphere = scene.Stack(
        StillStack(200, 0.01f, R"(,{"type":"shape","id":4,"stage":"birth","parameters":{"shape":"sphere","radius":0.3}})"));
    ECS::Entity emitter = scene.Spawn(sphere, {0.0f, 0.0f, 0.5f}, 1.0f, false, ParticleRenderer{}, 200);
    scene.Warm();
    ASSERT_EQ(scene.extraction.Stats().RecordsDrawn, 200u) << "positive control: the view draws every particle";
    EXPECT_EQ(scene.extraction.Stats().SortCompares, 0u);

    ParticleRenderer byAge{};
    byAge.DrawOrder = ParticleDrawOrder::Lifetime;
    emitter.Set(byAge);
    scene.Step();
    ASSERT_EQ(scene.extraction.Stats().RecordsDrawn, 200u);
    EXPECT_GE(scene.extraction.Stats().SortCompares, 199u) << "positive control: the counter counts";
}

// A warm frame allocates nothing: the simulation that publishes the reach, and the extraction that culls by it,
// copies the records of a held emitter and leaves out an emitter with nothing to show. The emitters: one that the
// view sees, one that it does not, one held at a Simulation Speed of 0, and one with no particle.
TEST_F(ExtractionFastPathTest, AWarmFrameOfSeenUnseenHeldAndEmptyEmittersAllocatesNothing)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    scene.Spawn(scene.Stack(StillStack(3, 0.01f)), {0.0f, 0.0f, 0.5f});
    scene.Spawn(scene.Stack(StillStack(1, 0.01f, kLight)), {100.0f, 0.0f, 0.5f});
    const ECS::Entity held = scene.Spawn(scene.Stack(StillStack(2, 0.01f)), {0.0f, 0.0f, 0.5f});
    scene.Spawn(scene.Stack(StillStack(0, 0.01f)), {0.0f, 0.0f, 0.5f});
    scene.Warm();
    scene.SetSimulationSpeed(held, 0.0f);
    scene.Step();
    scene.Step();
    ASSERT_EQ(scene.extraction.Stats().RecordsDrawn, 5u) << "positive control: the seen and held emitters are drawn";
    ASSERT_EQ(scene.extraction.Stats().RecordsKept, 2u) << "positive control: the held emitter copies its records";

    const uint64_t requests = scene.Run(1).Requests;
    EXPECT_EQ(scene.extraction.Stats().RecordsDrawn, 5u);
    EXPECT_EQ(scene.extraction.Stats().RecordsKept, 2u);
    EXPECT_EQ(requests, 0u);
}

// An emitter with no particle is not visited: the extraction reads only the emitters with something to show. The
// emitter keeps what it resolved while it has nothing to show, so its next burst resolves nothing again.
TEST_F(ExtractionFastPathTest, AnEmitterWithNothingToShowIsNotVisitedAndKeepsWhatItResolved)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    scene.Spawn(scene.Stack(StillStack(3, 0.01f)), {0.0f, 0.0f, 0.5f});
    scene.Spawn(scene.Stack(RepeatingBurst(2, 0.1f, 0.5f)), {0.0f, 0.0f, 0.5f});
    scene.Warm();

    uint32 framesWithNothingToShow = 0;
    uint32 framesBackAfterNothing = 0;
    for (int frame = 0; frame < 90; ++frame)
    {
        scene.Step();
        const Particles::ParticleExtractionStats stats = scene.extraction.Stats();
        ASSERT_EQ(scene.state->Emitters.Size(), 2u) << "positive control: both emitters are in the simulation";
        if (stats.EmittersBuilt == 1u)
        {
            EXPECT_EQ(stats.EmittersVisited, 1u) << "frame " << frame << ": an emitter with nothing to show was visited";
            ++framesWithNothingToShow;
        }
        else if (framesWithNothingToShow > 0 && framesBackAfterNothing++ == 0)
            EXPECT_EQ(stats.ResolveLookups, 0u) << "the burst after a frame with nothing to show resolved again";
    }
    EXPECT_GT(framesWithNothingToShow, 30u);
    EXPECT_GT(framesBackAfterNothing, 0u) << "positive control: the emitter bursts again";
}

// A held emitter copies the records it built until an input changes. The first held frame builds and keeps; a move
// builds, the frame after it builds and keeps, and the frame after that copies.
TEST_F(ExtractionFastPathTest, AHeldEmitterCopiesTheRecordsItBuiltUntilItsInputsChange)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    ECS::Entity emitter = scene.Spawn(scene.Stack(StillStack(3, 0.01f, VelocityX(0.01f))), {0.0f, 0.0f, 0.5f});
    scene.Warm();
    scene.Step();
    ASSERT_EQ(scene.extraction.Stats().RecordsBuilt, 3u) << "positive control: the moving emitter is built";
    EXPECT_EQ(scene.extraction.Stats().RecordsKept, 0u) << "a moving emitter copied its records";

    scene.SetSimulationSpeed(emitter, 0.0f);
    scene.Step();
    EXPECT_EQ(scene.extraction.Stats().RecordsBuilt, 3u) << "the first held frame";
    EXPECT_EQ(scene.extraction.Stats().RecordsKept, 0u) << "the first held frame";
    for (int frame = 0; frame < 3; ++frame)
    {
        scene.Step();
        EXPECT_EQ(scene.extraction.Stats().RecordsBuilt, 0u) << "held frame " << frame + 2;
        EXPECT_EQ(scene.extraction.Stats().RecordsKept, 3u) << "held frame " << frame + 2;
        EXPECT_EQ(scene.extraction.Stats().RecordsDrawn, 3u) << "held frame " << frame + 2;
    }

    emitter.Set(Transform::FromTRS(Mathematics::WorldPosition{0.1, 0.0, 0.5}, Mathematics::Quaternion{},
                                   Mathematics::Vector3{1.0f, 1.0f, 1.0f}));
    scene.Step();
    EXPECT_EQ(scene.extraction.Stats().RecordsBuilt, 3u) << "the frame of the move";
    EXPECT_EQ(scene.extraction.Stats().RecordsKept, 0u) << "the frame of the move";
    scene.Step();
    EXPECT_EQ(scene.extraction.Stats().RecordsBuilt, 3u) << "the frame after the move";
    EXPECT_EQ(scene.extraction.Stats().RecordsKept, 0u) << "the frame after the move";
    scene.Step();
    EXPECT_EQ(scene.extraction.Stats().RecordsKept, 3u) << "the second frame after the move";

    ParticleRenderer stretched{};
    stretched.VelocityStretch = 1.0f;
    emitter.Set(stretched);
    scene.Step();
    EXPECT_EQ(scene.extraction.Stats().RecordsBuilt, 3u) << "the frame of a renderer edit";
    EXPECT_EQ(scene.extraction.Stats().RecordsKept, 0u) << "the frame of a renderer edit";
    scene.Step();
    EXPECT_EQ(scene.extraction.Stats().RecordsKept, 3u) << "the frame after a renderer edit";

    // At 30 ticks per second, a frame of 1/600 s completes no tick: only the interpolation changes.
    scene.SetSimulationSpeed(emitter, 0.1f);
    scene.Step();
    EXPECT_EQ(scene.extraction.Stats().RecordsBuilt, 3u) << "a frame that completes no tick";
    EXPECT_EQ(scene.extraction.Stats().RecordsKept, 0u) << "a frame that completes no tick";
}

// A view that waits for a request to draw (an editor view that is hidden or not resized) gets no particle work in
// a frame without one: no cull, no sort. A request gives it the work in the frame it draws.
TEST_F(ExtractionFastPathTest, AViewThatDrawsOnlyOnRequestGetsNoParticleWorkWithoutOne)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    auto& views = scene.h.rs.Views();
    const auto camera = views.AllocateCamera("OnRequestCamera");
    views.SetCameraData(camera, ::GameEngine::Tests::TestCameraWithEye(MakeIdentityCamera()), kIdentityCameraRanges);
    const auto view = views.AllocateView("OnRequestView", camera, Rendering::ViewPurpose::Game,
                                         Rendering::ViewParticipation::OnDemand);
    views.SetViewWorldId(view, scene.h.worldId);
    views.SetViewRenderLayerMask(view, Rendering::RenderLayerMask::Default());
    scene.Spawn(scene.Stack(StillStack(2, 0.01f)), {0.0f, 0.0f, 0.5f});
    scene.Warm();
    scene.Step();
    EXPECT_EQ(scene.extraction.Stats().ViewsCulled, 1u) << "a view without a request got particle work";
    EXPECT_EQ(scene.extraction.Stats().RecordsDrawn, 2u) << "positive control: the harness's view draws";

    views.RequestViewFrame(view);
    scene.Step();
    EXPECT_EQ(scene.extraction.Stats().ViewsCulled, 2u) << "positive control: the requested view gets the work";
    EXPECT_EQ(scene.extraction.Stats().RecordsDrawn, 4u) << "positive control: the requested view draws";
}

// The extraction checks a material asset that an emitter draws from for edits once in 30 frames. A check without
// an edit allocates nothing, and the check after an edit resolves the emitter's material again.
TEST_F(ExtractionFastPathTest, AMaterialAssetCheckAllocatesNothingAndFindsAnEdit)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EngineMaterials engine;
    ASSERT_TRUE(engine.Started);
    const auto material = engine.Add(UnlitMaterial("[1, 1, 1, 1]"));
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    ParticleRenderer renderer{};
    renderer.Material.Set(material->GetGUID());
    scene.Spawn(scene.Stack(StillStack(3, 0.01f)), {0.0f, 0.0f, 0.5f}, 1.0f, false, renderer);
    scene.Warm();
    scene.Step();
    ASSERT_EQ(scene.extraction.Stats().RecordsDrawn, 3u) << "positive control: the emitter is drawn";

    const ParticleScene::FramesCost checked = scene.Run(kMaterialCheckInterval);
    EXPECT_EQ(checked.Lookups, 1u) << "positive control: one check of the material asset";
    EXPECT_EQ(checked.Requests, 0u);

    ASSERT_TRUE(Load(*material, UnlitMaterial("[1, 0, 0, 1]")));
    EXPECT_GT(scene.Run(kMaterialCheckInterval).Lookups, 1u) << "the edit resolves the emitter's material again";
}

// The extraction stops the checks of a material asset that no emitter draws from: one emitter takes a renderer
// without a material, and the other emitter goes.
TEST_F(ExtractionFastPathTest, AMaterialAssetThatNoEmitterDrawsFromIsNotChecked)
{
    EngineMaterials engine;
    ASSERT_TRUE(engine.Started);
    const auto material = engine.Add(UnlitMaterial("[1, 1, 1, 1]"));
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    ParticleRenderer renderer{};
    renderer.Material.Set(material->GetGUID());
    ECS::Entity first = scene.Spawn(scene.Stack(StillStack(3, 0.01f)), {0.0f, 0.0f, 0.5f}, 1.0f, false, renderer);
    const ECS::Entity second =
        scene.Spawn(scene.Stack(StillStack(3, 0.01f)), {0.0f, 0.0f, 0.5f}, 1.0f, false, renderer);
    scene.Warm();

    first.Set(ParticleRenderer{});
    scene.Step();
    EXPECT_EQ(scene.Run(kMaterialCheckInterval).Lookups, 1u)
        << "positive control: the second emitter still draws from the material asset";

    scene.h.world->DestroyEntityImmediate(second.GetHandle());
    scene.Step();
    EXPECT_EQ(scene.Run(kMaterialCheckInterval).Lookups, 0u);
}

// An emitter whose renderer, sheet, material asset and meshes do not change resolves nothing in a frame: no
// asset, material registry or mesh registry lookup. A change of its renderer resolves its material again, and
// the emitter draws with the new material.
TEST_F(ExtractionFastPathTest, AnUnchangedEmitterResolvesNothingAndAChangedOneDrawsItsNewMaterial)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    ECS::Entity emitter = scene.Spawn(scene.Stack(StillStack(3, 0.01f)), {0.0f, 0.0f, 0.5f});
    scene.Warm();
    scene.Step();
    ASSERT_EQ(scene.extraction.Stats().RecordsDrawn, 3u) << "positive control: the emitter is drawn";
    EXPECT_EQ(scene.extraction.Stats().ResolveLookups, 0u);

    ParticleRenderer lit{};
    lit.Lighting = ParticleLightingMode::Lit;
    emitter.Set(lit);
    scene.Step();
    EXPECT_GT(scene.extraction.Stats().ResolveLookups, 0u) << "the changed renderer resolves its material";
    StandInParticlePipelines(scene.h);
    scene.Step();
    scene.h.rs.EmitProducerForwardCommandsForView(scene.h.viewId);
    const auto commands = scene.h.rs.GetLateForwardCommands(scene.h.viewId);
    ASSERT_EQ(commands.size(), 1u) << "positive control: the emitter is drawn with one material";
    ASSERT_NE(commands.front().Material, nullptr);
    EXPECT_NE(commands.front().Material->GetLightingModel(), Rendering::LightingModel::kUnlit);
}

namespace
{
// Four emitters of one particle each of the stack `stack`, one behind the other in the view, that alternate between
// the renderers `even` and `odd`. The odd emitters stand `oddOffset` from the even ones on the view's X and Y axes.
// Returns the emitters, nearest first.
std::vector<ECS::Entity> SpawnAlternatingInDepth(ParticleScene& scene, const ParticleRenderer& even,
                                                 const ParticleRenderer& odd, const Mathematics::Vector2& oddOffset = {},
                                                 const std::string& stack = StillStack(1, 0.01f))
{
    const GUID stackGuid = scene.Stack(stack);
    std::vector<ECS::Entity> emitters;
    for (int index = 0; index < 4; ++index)
    {
        const Mathematics::Vector2 offset = index % 2 == 0 ? Mathematics::Vector2{} : oddOffset;
        emitters.push_back(scene.Spawn(stackGuid, {offset.x, offset.y, 0.2f + 0.2f * static_cast<float>(index)}, 1.0f,
                                       false, index % 2 == 0 ? even : odd));
    }
    return emitters;
}

// Unlit and lit particles that alternate in depth, the lit ones half the view to the right of the unlit ones: no two
// particles of the two pipelines share a pixel. The farthest particle is lit.
void SpawnTwoPipelinesApartOnScreen(ParticleScene& scene)
{
    ParticleRenderer lit{};
    lit.Lighting = ParticleLightingMode::Lit;
    SpawnAlternatingInDepth(scene, ParticleRenderer{}, lit, {0.5f, 0.0f});
}

// The four particles of SpawnAlternatingInDepth draw alone, one draw each in depth order, so the draws alternate
// between the two pipelines.
void ExpectEachParticleDrawsAloneInDepthOrder(ParticleScene& scene)
{
    scene.h.rs.EmitProducerForwardCommandsForView(scene.h.viewId);
    ASSERT_EQ(scene.extraction.Stats().RecordsDrawn, 4u) << "positive control: the view draws every particle";
    const auto commands = scene.h.rs.GetLateForwardCommands(scene.h.viewId);
    ASSERT_EQ(commands.size(), 4u);
    for (size_t index = 1; index < commands.size(); ++index)
    {
        EXPECT_EQ(commands[index].FirstInstance, index);
        EXPECT_NE(commands[index].Material->GetLightingModel(), commands[index - 1].Material->GetLightingModel())
            << "draw " << index << " keeps the depth order of the two materials";
    }
}

// The value of the float property `name` in each particle material that the extraction registered.
std::vector<float> ParticleMaterialFloats(ParticleScene& scene, const char* name)
{
    std::vector<float> values;
    scene.h.rs.Materials().Registry().ForEachMutable(
        [&](const GUID& guid, const Engine::Renderer::Material& material)
        {
            if (guid != scene.h.materialGuid)
                values.push_back(material.GetFloat(HashStringId(name), -1.0f));
        });
    return values;
}

// Turns on the wing flutter of `material` with the limits -`limit` and `limit`. The harness compiles no shader, so
// this lays out the three properties of the particle shaders as a compiled material has them.
void StandInWingFlutterOf(Engine::Renderer::Material& material, float limit)
{
    using Factory = Engine::Renderer::Material::TestFactory;
    const StringId flutter = HashStringId("wingFlutter");
    const StringId minimum = HashStringId("wingMin");
    const StringId maximum = HashStringId("wingMax");
    Factory::AddPropertyLayout(material, flutter, 0u, sizeof(float));
    Factory::AddPropertyLayout(material, minimum, sizeof(float), sizeof(float));
    Factory::AddPropertyLayout(material, maximum, 2u * sizeof(float), sizeof(float));
    material.SetFloat(flutter, 1.0f);
    material.SetFloat(minimum, -limit);
    material.SetFloat(maximum, limit);
}

// Turns on the wing flutter of each particle material that the extraction registered (StandInWingFlutterOf).
void StandInWingFlutter(ExtractionHarness& h, float limit)
{
    h.rs.Materials().Registry().ForEachMutable(
        [&](const GUID& guid, Engine::Renderer::Material& material)
        {
            if (guid != h.materialGuid)
                StandInWingFlutterOf(material, limit);
        });
}

// A view 1080 rows high: its screen rectangles grow by 4 of its pixels, 0.0074 in NDC units.
void SetRasterHeightOf1080Rows(ParticleScene& scene)
{
    scene.h.rs.Views().PerView(scene.h.viewId).WorldViewportHeight = 1080u;
}

// The height of a pixel of the harness's view in NDC units: a view that has not drawn counts 64 rows.
constexpr float kUnknownViewPixel = 2.0f / 64.0f;

// The particle materials that the extraction registered: each registered material but the harness's own.
uint32 ParticleMaterialCount(ParticleScene& scene)
{
    uint32 count = 0;
    scene.h.rs.Materials().Registry().ForEachMutable([&](const GUID& guid, auto&)
                                                     { count += guid != scene.h.materialGuid ? 1u : 0u; });
    return count;
}

ParticleRenderer EmitsColor(float red, float green, float blue)
{
    ParticleRenderer renderer{};
    renderer.EmissionColor = ColorLinear{red, green, blue, 1.0f};
    return renderer;
}
} // namespace

// Two materials of one shape (each with its own emission color) share a pipeline. Their particles alternate in
// depth and draw as one draw of four instances in that order. A warm frame of the merged draw allocates nothing.
TEST_F(ExtractionFastPathTest, ParticlesOfMaterialsThatShareAPipelineDrawAsOneDraw)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    SpawnAlternatingInDepth(scene, EmitsColor(1.0f, 0.0f, 0.0f), EmitsColor(0.0f, 0.0f, 1.0f));
    scene.Warm();
    scene.h.rs.EmitProducerForwardCommandsForView(scene.h.viewId);

    ASSERT_EQ(ParticleMaterialCount(scene), 2u) << "positive control: each emission color is its own material";
    ASSERT_EQ(scene.extraction.Stats().RecordsDrawn, 4u) << "positive control: the view draws every particle";
    const auto commands = scene.h.rs.GetLateForwardCommands(scene.h.viewId);
    ASSERT_EQ(commands.size(), 1u);
    EXPECT_EQ(commands.front().InstanceCount, 4u);
    EXPECT_EQ(commands.front().FirstInstance, 0u);
    if (!Memory::Testing::kEngineAllocationsCounted)
        return;
    scene.Step();
    EXPECT_EQ(scene.Run(1).Requests, 0u) << "a warm frame that merges two materials allocates nothing";
}

// An unlit and a lit material compile to two pipelines. Their particles alternate in depth, and each particle
// draws alone with its own material, in depth order.
TEST_F(ExtractionFastPathTest, ParticlesOfMaterialsWithTwoPipelinesKeepTheirDepthOrder)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    ParticleRenderer lit{};
    lit.Lighting = ParticleLightingMode::Lit;
    SpawnAlternatingInDepth(scene, ParticleRenderer{}, lit);
    scene.Warm();

    ExpectEachParticleDrawsAloneInDepthOrder(scene);
}

// An unlit and a lit material compile to two pipelines. Their particles alternate in depth, apart on the screen, so
// each particle joins the draw of its pipeline: two draws, the draw of the farthest particle first.
TEST_F(ExtractionFastPathTest, ParticlesOfTwoPipelinesThatAlternateInDepthApartOnScreenDrawAsTwoDraws)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    SpawnTwoPipelinesApartOnScreen(scene);
    scene.Warm();
    scene.h.rs.EmitProducerForwardCommandsForView(scene.h.viewId);

    ASSERT_EQ(scene.extraction.Stats().RecordsDrawn, 4u) << "positive control: the view draws every particle";
    const auto commands = scene.h.rs.GetLateForwardCommands(scene.h.viewId);
    ASSERT_EQ(commands.size(), 2u);
    EXPECT_NE(commands[0].Material->GetLightingModel(), Rendering::LightingModel::kUnlit)
        << "the draw of the farthest particle, a lit one, draws first";
    EXPECT_EQ(commands[1].Material->GetLightingModel(), Rendering::LightingModel::kUnlit);
    EXPECT_EQ(commands[0].FirstInstance, 0u);
    EXPECT_EQ(commands[0].InstanceCount, 2u);
    EXPECT_EQ(commands[1].FirstInstance, 2u);
    EXPECT_EQ(commands[1].InstanceCount, 2u);
}

// The sprites of one emitter and one material draw as one draw. Each sprite joins the draw of the sprite before it:
// grouping the sprites looks up no key and builds no screen rectangle.
TEST_F(ExtractionFastPathTest, SpritesOfOneMaterialJoinOneDrawWithNoLookup)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    scene.Spawn(scene.Stack(StillStack(8, 0.01f)), {0.0f, 0.0f, 0.5f});
    scene.Warm();
    scene.h.rs.EmitProducerForwardCommandsForView(scene.h.viewId);

    ASSERT_EQ(scene.extraction.Stats().RecordsDrawn, 8u) << "positive control: the view draws every sprite";
    const auto commands = scene.h.rs.GetLateForwardCommands(scene.h.viewId);
    ASSERT_EQ(commands.size(), 1u);
    EXPECT_EQ(commands.front().InstanceCount, 8u);
    EXPECT_EQ(scene.extraction.Stats().RegroupLookups, 0u);
}

// Four emitters of 8 sprites each alternate in depth between an unlit and a lit material, apart on the screen, and
// draw as two draws. Sprites 8 and 16 look their key up, and sprites 16 to 23 pass the 8 lit sprites and read 16
// rectangles. The other sprites look up nothing and read no rectangle: 18 in total.
TEST_F(ExtractionFastPathTest, RunsOfTwoAlternatingMaterialsGroupWithFewerLookupsThanSprites)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    ParticleRenderer lit{};
    lit.Lighting = ParticleLightingMode::Lit;
    SpawnAlternatingInDepth(scene, ParticleRenderer{}, lit, {0.5f, 0.0f}, StillStack(8, 0.01f));
    scene.Warm();
    scene.h.rs.EmitProducerForwardCommandsForView(scene.h.viewId);

    const Particles::ParticleExtractionStats stats = scene.extraction.Stats();
    ASSERT_EQ(stats.RecordsDrawn, 32u) << "positive control: the view draws every sprite";
    const auto commands = scene.h.rs.GetLateForwardCommands(scene.h.viewId);
    ASSERT_EQ(commands.size(), 2u);
    EXPECT_EQ(commands[0].InstanceCount, 16u);
    EXPECT_EQ(commands[1].InstanceCount, 16u);
    EXPECT_EQ(stats.RegroupLookups, 18u);
}

// Unlit and lit sprites 0.01 m across alternate in depth, the lit ones 2 px to the right of the unlit ones. The
// default particle material draws a sprite thinner than a pixel a pixel wide: it reaches 0.71 px from its center,
// and the TAA jitter moves it 0.5 px, so the sprites can share a pixel. Each particle draws alone, in depth order.
TEST_F(ExtractionFastPathTest, HeldSpritesOfTwoPipelinesAFewPixelsApartKeepTheirDepthOrder)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    ParticleRenderer lit{};
    lit.Lighting = ParticleLightingMode::Lit;
    SpawnAlternatingInDepth(scene, ParticleRenderer{}, lit, {2.0f * kUnknownViewPixel, 0.0f});
    scene.Warm();

    ExpectEachParticleDrawsAloneInDepthOrder(scene);
}

// Unlit and lit mesh particles (StretchedMesh) alternate in depth, the lit ones 0.2 m above the unlit ones. The
// stretch brings the apex of each unlit mesh and the base of each lit mesh 0.135 m toward the other, so the meshes
// share pixels. Each particle draws alone, in depth order.
TEST_F(ExtractionFastPathTest, StretchedMeshParticlesOfTwoPipelinesThatShareAPixelKeepTheirDepthOrder)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    SetRasterHeightOf1080Rows(scene);
    const ParticleRenderer unlit = StretchedMesh(scene);
    ParticleRenderer lit = unlit;
    lit.Lighting = ParticleLightingMode::Lit;
    SpawnAlternatingInDepth(scene, unlit, lit, {0.0f, 0.2f}, StretchedMeshStack());
    scene.Warm();

    ExpectEachParticleDrawsAloneInDepthOrder(scene);
}

// Unlit and lit mesh particles 0.01 m in size on a triangle 2 m tall alternate in depth, the lit ones 0.15 m above
// the unlit ones. Their material's wing flutter moves each mesh up to 0.1 m along the emitter's up axis, each
// particle in its own phase, so the meshes can share pixels. Each particle draws alone, in depth order.
TEST_F(ExtractionFastPathTest, FlutteringMeshParticlesOfTwoPipelinesThatShareAPixelKeepTheirDepthOrder)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    SetRasterHeightOf1080Rows(scene);
    ParticleRenderer unlit{};
    unlit.Meshes[0].Set(RegisterBoundedTriangle(scene.h, 1.0f));
    ParticleRenderer lit = unlit;
    lit.Lighting = ParticleLightingMode::Lit;
    SpawnAlternatingInDepth(scene, unlit, lit, {0.0f, 0.15f});
    for (int frame = 0; frame < 4; ++frame)
        scene.Step();
    StandInParticlePipelines(scene.h);
    StandInWingFlutter(scene.h, 0.2f);
    scene.Step();

    ASSERT_EQ(ParticleMaterialFloats(scene, "wingFlutter"), (std::vector<float>{1.0f, 1.0f}))
        << "positive control: both particle materials turn the wing flutter on";
    ExpectEachParticleDrawsAloneInDepthOrder(scene);
}

// The mesh particles of FlutteringMeshParticlesOfTwoPipelinesThatShareAPixelKeepTheirDepthOrder are held at a
// Simulation Speed of 0 and copy their records. Then the wing flutter turns on in their materials: the held emitters
// build their records again with the flutter's reach, so each particle draws alone, in depth order.
TEST_F(ExtractionFastPathTest, HeldMeshParticlesWhoseMaterialTurnsTheWingFlutterOnBuildTheirRecordsAgain)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    SetRasterHeightOf1080Rows(scene);
    ParticleRenderer unlit{};
    unlit.Meshes[0].Set(RegisterBoundedTriangle(scene.h, 1.0f));
    ParticleRenderer lit = unlit;
    lit.Lighting = ParticleLightingMode::Lit;
    const std::vector<ECS::Entity> emitters = SpawnAlternatingInDepth(scene, unlit, lit, {0.0f, 0.15f});
    scene.Warm();
    for (const ECS::Entity& emitter : emitters)
        scene.SetSimulationSpeed(emitter, 0.0f);
    scene.Step();
    scene.Step();
    ASSERT_EQ(scene.extraction.Stats().RecordsKept, 4u) << "positive control: the held emitters copy their records";

    StandInWingFlutter(scene.h, 0.2f);
    scene.Step();
    EXPECT_EQ(scene.extraction.Stats().RecordsKept, 0u) << "a held emitter whose flutter turned on copied its records";
    ExpectEachParticleDrawsAloneInDepthOrder(scene);
}

// A held emitter copies the record it built. When the emitter before it stops drawing, the copy still draws with the
// held emitter's own material, a lit one between two unlit ones.
TEST_F(ExtractionFastPathTest, AHeldEmitterKeepsItsMaterialWhenAnEmitterBeforeItStopsDrawing)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    const GUID stack = scene.Stack(StillStack(1, 0.01f));
    ParticleRenderer lit{};
    lit.Lighting = ParticleLightingMode::Lit;
    ECS::Entity before = scene.Spawn(stack, {0.0f, 0.0f, 0.2f});
    const ECS::Entity held = scene.Spawn(stack, {0.0f, 0.0f, 0.8f}, 1.0f, false, lit);
    scene.Spawn(stack, {0.0f, 0.0f, 0.4f});
    scene.Warm();
    scene.SetSimulationSpeed(held, 0.0f);
    scene.Step();
    before.SetEnabled<ParticleRenderer>(false);
    scene.Step();
    ASSERT_EQ(scene.extraction.Stats().RecordsKept, 1u) << "positive control: the held emitter copies its record";
    scene.h.rs.EmitProducerForwardCommandsForView(scene.h.viewId);
    const auto commands = scene.h.rs.GetLateForwardCommands(scene.h.viewId);
    ASSERT_EQ(commands.size(), 2u);
    EXPECT_NE(commands[0].Material->GetLightingModel(), Rendering::LightingModel::kUnlit)
        << "the farthest particle, the held one, draws first";
    EXPECT_EQ(commands[1].Material->GetLightingModel(), Rendering::LightingModel::kUnlit);
}

// A held emitter that the record budget cuts does not keep its records: when the emitter before it stops drawing, it
// builds all of them. The budget is 8 records; the emitters have 4 and more than 4.
TEST_F(ExtractionFastPathTest, AHeldEmitterThatTheRecordBudgetCutBuildsAllItsRecordsWhenTheyFit)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    ECS::Entity settings = scene.h.world->Create();
    settings.Set(ParticleWorldSettings{2u});
    ParticleRenderer fourMeshes{};
    const GUID mesh = RegisterBoundedTriangle(scene.h, 0.01f);
    for (auto& slot : fourMeshes.Meshes)
        slot.Set(mesh);
    ECS::Entity before = scene.Spawn(scene.Stack(StillStack(1, 0.01f)), {0.0f, 0.0f, 0.5f}, 1.0f, false, fourMeshes);
    const ECS::Entity held = scene.Spawn(scene.Stack(StillStack(1, 0.01f, TrailAlongMinusX(1.0f))), {0.5f, 0.0f, 0.5f});
    scene.Warm(20);
    scene.SetSimulationSpeed(held, 0.0f);
    scene.Step();
    scene.Step();
    const Particles::ParticleExtractionStats cut = scene.extraction.Stats();
    ASSERT_EQ(cut.RecordsBuilt + cut.RecordsKept, 8u) << "positive control: the budget cuts the held emitter";

    before.SetEnabled<ParticleRenderer>(false);
    scene.Step();
    const Particles::ParticleExtractionStats fits = scene.extraction.Stats();
    EXPECT_GT(fits.RecordsBuilt + fits.RecordsKept, 4u) << "the held emitter drew the records of the cut frame";
}

// WingFlutterReach (ParticleExtraction.cpp) reads the flutter's properties by name and bounds its flap by the
// shaders' threshold and mask maximum. A material without a property reads 0, so a shader rename turns the reach to
// 0 with no error: these are the shader lines that the reach reads.
TEST(ParticleWingFlutterSourceContract, TheReachReadsThePropertiesThresholdAndMaskBoundOfTheShaders)
{
#ifndef GE_RENDERER_REPO_ROOT
    GTEST_SKIP() << "GE_RENDERER_REPO_ROOT is not defined for this target";
#else
    const std::filesystem::path shaders =
        std::filesystem::path(GE_RENDERER_REPO_ROOT) / "Engine/Modules/Rendering/Shaders";
    String surface;
    String vertex;
    String animation;
    ASSERT_TRUE(ReadFileTextShared(shaders / "Surfaces/particle_surface.glsl", surface));
    ASSERT_TRUE(ReadFileTextShared(shaders / "Particles/particle_vertex.glsl", vertex));
    ASSERT_TRUE(ReadFileTextShared(shaders / "Includes/particle_mesh_animation.glsl", animation));
    EXPECT_NE(surface.find("// @property float wingFlutter "), String::npos) << "kWingFlutterName";
    EXPECT_NE(vertex.find("// @property float wingMin "), String::npos) << "kWingMinimumName";
    EXPECT_NE(vertex.find("// @property float wingMax "), String::npos) << "kWingMaximumName";
    EXPECT_NE(vertex.find("if (Props.wingFlutter > 0.5)"), String::npos) << "kWingFlutterOnAbove";
    EXPECT_NE(vertex.find("vec2(Props.wingMin, Props.wingMax)"), String::npos) << "the flap's limits";
    EXPECT_NE(animation.find("clamp(mask, 0.02, 0.5)"), String::npos) << "kWingMaskMaximum";
#endif
}

// A warm frame in which particles of two pipelines pass each other on the screen allocates nothing.
TEST_F(ExtractionFastPathTest, AWarmFrameThatGroupsParticlesApartOnScreenAllocatesNothing)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    SpawnTwoPipelinesApartOnScreen(scene);
    scene.Warm();
    scene.Step();
    scene.h.rs.EmitProducerForwardCommandsForView(scene.h.viewId);
    ASSERT_EQ(scene.h.rs.GetLateForwardCommands(scene.h.viewId).size(), 2u)
        << "positive control: the particles pass each other in two draws";

    EXPECT_EQ(scene.Run(1).Requests, 0u);
}

// The compatibility profile binds a set of textures for each material, so the particles of two materials of one
// shape that alternate in depth keep a draw each.
TEST_F(ExtractionFastPathTest, OnTheCompatibilityProfileEachMaterialKeepsItsDraws)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    // After the render services start: they set the profile of their device.
    const TestSupport::ScopedCompatShaderProfile compat;
    SpawnAlternatingInDepth(scene, EmitsColor(1.0f, 0.0f, 0.0f), EmitsColor(0.0f, 0.0f, 1.0f));
    scene.Warm();
    scene.h.rs.EmitProducerForwardCommandsForView(scene.h.viewId);

    const auto commands = scene.h.rs.GetLateForwardCommands(scene.h.viewId);
    ASSERT_EQ(commands.size(), 4u);
    for (size_t index = 1; index < commands.size(); ++index)
        EXPECT_NE(commands[index].Material, commands[index - 1].Material);
}

// A draw binds the first material of its class. When that material leaves (its emitters change to a material
// of the same class), the next draw binds a material that is still drawn, in the same frame, with all four
// particles.
TEST_F(ExtractionFastPathTest, WhenTheBoundMaterialLeavesItsDrawBindsAMaterialThatIsStillDrawn)
{
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    const GUID stack = scene.Stack(StillStack(1, 0.01f));
    const ParticleRenderer blue = EmitsColor(0.0f, 0.0f, 1.0f);
    const ParticleRenderer red = EmitsColor(1.0f, 0.0f, 0.0f);
    ECS::Entity farBlue = scene.Spawn(stack, {0.0f, 0.0f, 0.75f}, 1.0f, false, blue);
    ECS::Entity nearBlue = scene.Spawn(stack, {0.0f, 0.0f, 0.35f}, 1.0f, false, blue);
    scene.Warm();
    scene.h.rs.EmitProducerForwardCommandsForView(scene.h.viewId);
    ASSERT_EQ(scene.h.rs.GetLateForwardCommands(scene.h.viewId).size(), 1u);
    const Engine::Renderer::Material* blueMaterial =
        scene.h.rs.GetLateForwardCommands(scene.h.viewId).front().Material;

    // The first record of the draw is red now.
    scene.Spawn(stack, {0.0f, 0.0f, 0.85f}, 1.0f, false, red);
    scene.Spawn(stack, {0.0f, 0.0f, 0.15f}, 1.0f, false, red);
    scene.Warm(2);
    scene.h.rs.EmitProducerForwardCommandsForView(scene.h.viewId);
    auto commands = scene.h.rs.GetLateForwardCommands(scene.h.viewId);
    ASSERT_EQ(commands.size(), 1u) << "positive control: red and blue particles draw as one draw";
    ASSERT_EQ(commands.front().Material, blueMaterial) << "the draw keeps the first material that it bound";

    farBlue.Set(red);
    nearBlue.Set(red);
    scene.Step();
    scene.h.rs.EmitProducerForwardCommandsForView(scene.h.viewId);
    commands = scene.h.rs.GetLateForwardCommands(scene.h.viewId);
    ASSERT_EQ(commands.size(), 1u);
    EXPECT_EQ(commands.front().InstanceCount, 4u);
    EXPECT_NE(commands.front().Material, blueMaterial) << "no emitter draws with the blue material";
}

namespace
{
// Gives each particle material with no pipeline a stand-in pipeline for its depth test. The harness compiles no
// pipeline, and a material's depth test is part of its base pipeline.
void StandInParticlePipelinesForEachDepthTest(ExtractionHarness& h)
{
    h.rs.Materials().Registry().ForEachMutable(
        [](const GUID&, Engine::Renderer::Material& material)
        {
            if (material.GetGraphicsPipelineId().IsValid())
                return;
            const bool depthTest = material.GetDepthTestOverride().value_or(true);
            Engine::Renderer::Material::TestFactory::SetGraphicsPipelineId(
                material, Rendering::GraphicsPipelineId{depthTest ? 1u : 2u});
            Engine::Renderer::Material::TestFactory::SetGpuSceneMaterialIndex(material, 1u);
        });
}
} // namespace

// Two source materials that differ only in the depth test give two particle materials with two base pipelines.
// Their particles alternate in depth, and each particle draws alone with its own material, in depth order.
TEST_F(ExtractionFastPathTest, ParticlesOfSourceMaterialsThatDifferInTheDepthTestKeepTheirDepthOrder)
{
    EngineMaterials engine;
    ASSERT_TRUE(engine.Started);
    const auto tested = engine.Add(UnlitMaterial("[1, 1, 1, 1]"));
    const auto untested = engine.Add(R"({"schemaVersion":3,"materialName":"Smoke","lightingModel":"Unlit",)"
                                     R"("zTest":false,"properties":{"baseColor":[1, 1, 1, 1]}})");
    ParticleScene scene;
    ASSERT_TRUE(scene.Initialize(m_Device));
    ParticleRenderer even{};
    even.Material.Set(tested->GetGUID());
    ParticleRenderer odd{};
    odd.Material.Set(untested->GetGUID());
    SpawnAlternatingInDepth(scene, even, odd);
    for (int frame = 0; frame < 4; ++frame)
        scene.Step();
    StandInParticlePipelinesForEachDepthTest(scene.h);
    scene.Step();
    scene.h.rs.EmitProducerForwardCommandsForView(scene.h.viewId);

    ASSERT_EQ(ParticleMaterialCount(scene), 2u) << "positive control: each source material gives a particle material";
    const auto commands = scene.h.rs.GetLateForwardCommands(scene.h.viewId);
    ASSERT_EQ(commands.size(), 4u) << "the particles of two depth tests share draws";
    for (size_t index = 1; index < commands.size(); ++index)
    {
        EXPECT_EQ(commands[index].FirstInstance, index);
        EXPECT_NE(commands[index].Material->GetDepthTestOverride().value_or(true),
                  commands[index - 1].Material->GetDepthTestOverride().value_or(true))
            << "draw " << index << " keeps the depth order of the two materials";
    }
}

namespace
{
using Mathematics::Rect;
using Particles::ParticleRunKey;
using Particles::ParticleRunRegroup;

// The largest record budget of the extraction: the most records a view sorts.
constexpr uint32 kLargestRecordBudget = 262144u;

// The fp32 rounding of a point's projection, in NDC units. The extraction's margin of pixels holds it.
constexpr float kProjectionRounding = 1.0e-5f;

// A camera at the origin that looks along +Z: 60 degrees high, 16:9, near plane at 0.1 m, reverse-Z.
Mathematics::Matrix4x4 TestViewProjection()
{
    return Mathematics::MakePerspectiveLH_ZO_ReverseZ(1.0471976f, 16.0f / 9.0f, 0.1f, 1000.0f) *
           Mathematics::MakeLookAtLH({0.0f, 0.0f, 0.0f}, {0.0f, 0.0f, 1.0f}, {0.0f, 1.0f, 0.0f});
}

// Whether two closed rectangles share a point: an edge that touches counts.
bool ShareAPoint(const Rect& a, const Rect& b)
{
    return a.X <= b.Right() && b.X <= a.Right() && a.Y <= b.Bottom() && b.Y <= a.Bottom();
}

// Records in sorted order with a random key of two meshes and three classes each.
struct RandomRecords
{
    std::vector<ParticleRunKey> Keys;
    std::vector<Rect> Rects;
};

// `count` seeded records: spheres in front of TestViewProjection() up to `largestRadius` meters per meter of depth,
// one in `nearPlaneEvery` a sphere through the near plane, and one in 16 a rectangle that touches the right edge of
// the record before it.
RandomRecords MakeRandomRecords(uint32 seed, uint32 count, float largestRadius, uint32 nearPlaneEvery)
{
    std::mt19937 random(seed);
    std::uniform_real_distribution<float> unit(0.0f, 1.0f);
    const Mathematics::Matrix4x4 viewProj = TestViewProjection();
    const Mathematics::Vector2 margin{0.004f, 0.007f};
    RandomRecords records;
    records.Keys.reserve(count);
    records.Rects.reserve(count);
    for (uint32 record = 0; record < count; ++record)
    {
        records.Keys.push_back({.Mesh = random() % 2u, .Class = random() % 3u});
        const uint32 draw = random();
        if (draw % 16u == 0u && record > 0u)
        {
            const Rect& before = records.Rects.back();
            records.Rects.push_back(
                Rect::FromEdges(before.Right(), before.Y, before.Right() + 0.1f * unit(random), before.Bottom()));
            continue;
        }
        if (draw % nearPlaneEvery == 1u)
        {
            records.Rects.push_back(Particles::SphereScreenRect(viewProj, {0.0f, 0.0f, 0.15f}, 0.2f, margin));
            continue;
        }
        const float depth = 1.0f + 49.0f * unit(random);
        const Mathematics::Vector3 center{(2.4f * unit(random) - 1.2f) * depth, (1.4f * unit(random) - 0.7f) * depth,
                                          depth};
        records.Rects.push_back(
            Particles::SphereScreenRect(viewProj, center, largestRadius * depth * unit(random), margin));
    }
    return records;
}

// Groups the records of `keys` into draws with `rects`, the screen rectangle of each record.
void BuildWithRects(ParticleRunRegroup& regroup, const std::vector<ParticleRunKey>& keys, const std::vector<Rect>& rects)
{
    regroup.Build(keys, [&rects](uint32 record) { return rects[record]; });
}

// The place of each record in the draw order of `regroup`. Each record has one place.
std::vector<uint32> DrawPlaces(const ParticleRunRegroup& regroup, uint32 count)
{
    std::vector<uint32> places(count, count);
    const auto order = regroup.Order();
    EXPECT_EQ(order.size(), count);
    for (uint32 place = 0; place < order.size(); ++place)
    {
        EXPECT_EQ(places[order[place]], count) << "record " << order[place] << " draws twice";
        places[order[place]] = place;
    }
    return places;
}

// The draws of `regroup` cover the draw order once, and each holds records of one key in sorted order.
void ExpectDrawsOfOneKeyInSortedOrder(const ParticleRunRegroup& regroup, const RandomRecords& records)
{
    const auto order = regroup.Order();
    uint32 next = 0;
    for (const ParticleRunRegroup::Draw& draw : regroup.Draws())
    {
        ASSERT_EQ(draw.First, next);
        ASSERT_GT(draw.Count, 0u);
        for (uint32 place = draw.First + 1u; place < draw.First + draw.Count; ++place)
        {
            EXPECT_TRUE(records.Keys[order[place]] == records.Keys[order[draw.First]]);
            EXPECT_LT(order[place - 1u], order[place]);
        }
        next += draw.Count;
    }
    EXPECT_EQ(next, order.size());
}

// The pairs of records whose rectangles share a point and that draw out of their sorted order: every pair for a
// few records; for many records, the pairs that share a cell of a fine grid and every pair with a wide record.
uint32 OverlappingPairsOutOfOrder(const RandomRecords& records, const std::vector<uint32>& places)
{
    const auto count = static_cast<uint32>(records.Rects.size());
    uint32 outOfOrder = 0;
    const auto check = [&](uint32 earlier, uint32 later)
    {
        if (ShareAPoint(records.Rects[earlier], records.Rects[later]) && places[earlier] > places[later])
            ++outOfOrder;
    };
    if (count <= 4096u)
    {
        for (uint32 later = 0; later < count; ++later)
            for (uint32 earlier = 0; earlier < later; ++earlier)
                check(earlier, later);
        return outOfOrder;
    }
    constexpr int32 kCells = 256;
    const auto cellOf = [](float ndc)
    { return static_cast<int32>(std::clamp((ndc * 0.5f + 0.5f) * kCells, 0.0f, kCells - 1.0f)); };
    // A record wider than this many cells is checked against every record instead.
    constexpr int32 kWidestCellRecord = 32;
    std::vector<std::vector<uint32>> cells(kCells * kCells);
    for (uint32 record = 0; record < count; ++record)
    {
        const Rect& rect = records.Rects[record];
        if (cellOf(rect.Right()) - cellOf(rect.X) > kWidestCellRecord ||
            cellOf(rect.Bottom()) - cellOf(rect.Y) > kWidestCellRecord)
        {
            for (uint32 other = 0; other < count; ++other)
                if (other != record)
                    check(std::min(other, record), std::max(other, record));
            continue;
        }
        for (int32 row = cellOf(rect.Y); row <= cellOf(rect.Bottom()); ++row)
            for (int32 column = cellOf(rect.X); column <= cellOf(rect.Right()); ++column)
                cells[row * kCells + column].push_back(record);
    }
    for (const std::vector<uint32>& cell : cells)
        for (size_t later = 0; later < cell.size(); ++later)
            for (size_t earlier = 0; earlier < later; ++earlier)
                check(cell[earlier], cell[later]);
    return outOfOrder;
}
} // namespace

// A screen rectangle holds the projection of every point of its sphere that lies on the screen in front of the near
// plane. A sphere through the near plane covers the whole screen.
TEST(ParticleScreenRectTests, AScreenRectangleHoldsTheProjectionOfItsSphere)
{
    const Mathematics::Matrix4x4 viewProj = TestViewProjection();
    std::mt19937 random(7u);
    std::uniform_real_distribution<float> unit(0.0f, 1.0f);
    std::normal_distribution<float> normal(0.0f, 1.0f);
    uint32 pointsOnScreen = 0;
    for (int sphere = 0; sphere < 512; ++sphere)
    {
        const float depth = 0.5f + 20.0f * unit(random);
        const Mathematics::Vector3 center{(2.0f * unit(random) - 1.0f) * depth, (1.2f * unit(random) - 0.6f) * depth,
                                          depth};
        const float radius = 0.4f * depth * unit(random);
        const Rect rect = Particles::SphereScreenRect(viewProj, center, radius, {0.0f, 0.0f});
        for (int point = 0; point < 64; ++point)
        {
            const Mathematics::Vector3 direction =
                Mathematics::Vector3{normal(random), normal(random), normal(random)}.NormalizeOr({0.0f, 0.0f, 1.0f});
            const Mathematics::Vector3 surface = center + direction * radius;
            const Mathematics::Vector4 clip = viewProj.Transform(Mathematics::Vector4(surface, 1.0f));
            if (!(clip.w > 0.0f && clip.z <= clip.w))
                continue;
            const float x = clip.x / clip.w, y = clip.y / clip.w;
            if (std::abs(x) > 1.0f || std::abs(y) > 1.0f)
                continue;
            ++pointsOnScreen;
            EXPECT_TRUE(ShareAPoint(Rect::FromEdges(x, y, x, y), rect.Inflated(kProjectionRounding)))
                << "sphere " << sphere << " point " << point << " lies at (" << x << ", " << y << ")";
        }
    }
    EXPECT_GT(pointsOnScreen, 10000u) << "positive control: most points lie on the screen";
    EXPECT_EQ(Particles::SphereScreenRect(viewProj, {0.0f, 0.0f, 0.15f}, 0.1f, {0.0f, 0.0f}),
              Rect::FromEdges(-1.0f, -1.0f, 1.0f, 1.0f));
}

// Every two records whose screen rectangles overlap or touch draw in their sorted order, for several seeds and
// counts up to the largest record budget: spheres in front of the camera, spheres through the near plane, and
// rectangles that touch at an edge. Each draw holds records of one key in sorted order, and each record draws once.
TEST(ParticleRunRegroupTests, RecordsWhoseRectanglesShareAPointKeepTheirSortedOrder)
{
    ParticleRunRegroup regroup;
    uint32 draws = 0, records = 0;
    for (uint32 seed = 1; seed <= 4; ++seed)
        for (const uint32 count : {1u, 2u, 3u, 64u, 1024u, 4096u})
        {
            const RandomRecords random = MakeRandomRecords(seed, count, 0.05f, 16u);
            BuildWithRects(regroup, random.Keys, random.Rects);
            ExpectDrawsOfOneKeyInSortedOrder(regroup, random);
            EXPECT_EQ(OverlappingPairsOutOfOrder(random, DrawPlaces(regroup, count)), 0u)
                << "seed " << seed << ", " << count << " records";
            draws += static_cast<uint32>(regroup.Draws().size());
            records += count;
        }
    EXPECT_LT(draws, records / 2u) << "positive control: records of one key that are apart on the screen share draws";

    const RandomRecords many = MakeRandomRecords(5u, kLargestRecordBudget, 0.002f, 4096u);
    BuildWithRects(regroup, many.Keys, many.Rects);
    ExpectDrawsOfOneKeyInSortedOrder(regroup, many);
    EXPECT_EQ(OverlappingPairsOutOfOrder(many, DrawPlaces(regroup, kLargestRecordBudget)), 0u);
}

namespace
{
// The draws of one record of key 1, `passed` records of key 2 apart from it, and a second record of key 1.
size_t DrawsOfARecordThatPasses(uint32 passed)
{
    std::vector<Particles::ParticleRunKey> keys{{.Class = 1u}};
    std::vector<Rect> rects{Rect::FromEdges(-0.9f, -0.9f, -0.8f, -0.8f)};
    for (uint32 record = 0; record < passed; ++record)
    {
        keys.push_back({.Class = 2u});
        rects.push_back(Rect::FromEdges(0.8f, 0.8f, 0.9f, 0.9f));
    }
    keys.push_back({.Class = 1u});
    rects.push_back(Rect::FromEdges(-0.9f, 0.8f, -0.8f, 0.9f));
    ParticleRunRegroup regroup;
    BuildWithRects(regroup, keys, rects);
    return regroup.Draws().size();
}
} // namespace

// A record joins the newest draw of its key only when it passes at most kMostPassedRecords records of later draws
// to get there; past that it starts a new draw, so the work stays bounded per record.
TEST(ParticleRunRegroupTests, ARecordThatPassesTooManyRecordsStartsANewDraw)
{
    EXPECT_EQ(DrawsOfARecordThatPasses(ParticleRunRegroup::kMostPassedRecords), 2u);
    EXPECT_EQ(DrawsOfARecordThatPasses(ParticleRunRegroup::kMostPassedRecords + 1u), 3u);
}

namespace
{
// The draws and the draw order of ParticleRunRegroup's rule with a key lookup and a screen rectangle for each record.
struct ReferenceDraws
{
    std::vector<ParticleRunRegroup::Draw> Draws;
    std::vector<uint32> Order;
};

ReferenceDraws ReferenceRegroup(const std::vector<ParticleRunKey>& keys, const std::vector<Rect>& rects)
{
    const auto count = static_cast<uint32>(keys.size());
    std::map<ParticleRunKey, uint32> newestDraw;
    std::vector<uint32> drawOfRecord(count);
    std::vector<uint32> firstRecordOfDraw;
    ReferenceDraws reference;
    for (uint32 record = 0; record < count; ++record)
    {
        const auto newest = newestDraw.find(keys[record]);
        bool startsADraw = newest == newestDraw.end();
        if (!startsADraw && newest->second + 1u < firstRecordOfDraw.size())
        {
            const uint32 first = firstRecordOfDraw[newest->second + 1u];
            startsADraw = record - first > ParticleRunRegroup::kMostPassedRecords;
            for (uint32 passed = first; !startsADraw && passed < record; ++passed)
                startsADraw = drawOfRecord[passed] > newest->second && ShareAPoint(rects[passed], rects[record]);
        }
        if (startsADraw)
        {
            newestDraw[keys[record]] = static_cast<uint32>(firstRecordOfDraw.size());
            firstRecordOfDraw.push_back(record);
            reference.Draws.push_back({});
        }
        drawOfRecord[record] = newestDraw[keys[record]];
        ++reference.Draws[drawOfRecord[record]].Count;
    }
    uint32 first = 0;
    for (ParticleRunRegroup::Draw& draw : reference.Draws)
    {
        draw.First = first;
        first += draw.Count;
    }
    reference.Order.resize(count);
    std::vector<uint32> placed(reference.Draws.size(), 0u);
    for (uint32 record = 0; record < count; ++record)
    {
        const uint32 draw = drawOfRecord[record];
        reference.Order[reference.Draws[draw].First + placed[draw]++] = record;
    }
    return reference;
}

// The records of MakeRandomRecords with keys in runs: each run holds one of three keys for 1 to `longestRun` records.
RandomRecords MakeRunRecords(uint32 seed, uint32 count, float largestRadius, uint32 longestRun)
{
    RandomRecords records = MakeRandomRecords(seed, count, largestRadius, 16u);
    std::mt19937 random(seed + 1000u);
    for (uint32 record = 0; record < count;)
    {
        const ParticleRunKey key{.Class = random() % 3u};
        const uint32 end = std::min(count, record + 1u + static_cast<uint32>(random() % longestRun));
        for (; record < end; ++record)
            records.Keys[record] = key;
    }
    return records;
}

// The last Build of `regroup` built `rectsBuilt` rectangles for `count` records. It takes at most the work of the
// reference: one key-map lookup and one rectangle for each record.
void ExpectAtMostTheWorkOfTheReference(const ParticleRunRegroup& regroup, uint32 rectsBuilt, uint32 count,
                                       const std::string& sample)
{
    ASSERT_LE(rectsBuilt, regroup.Lookups()) << sample;
    EXPECT_LE(rectsBuilt, count) << sample << ": rectangles";
    EXPECT_LE(regroup.Lookups() - rectsBuilt, count) << sample << ": key-map lookups";
}
} // namespace

// Seeded records with keys in runs of 1 to 4 and 1 to 100 records, on spheres that share points often or seldom:
// Build gives the draws, their keys and the draw order of the reference, builds each screen rectangle at most once,
// and takes at most the reference's work. Keys in long runs take fewer lookups and rectangles than there are records.
TEST(ParticleRunRegroupTests, BuildGivesTheDrawsOfALookupAndARectangleForEachRecord)
{
    ParticleRunRegroup regroup;
    uint32 drawsThatPass = 0, longRunRecords = 0, longRunLookups = 0;
    for (uint32 seed = 1; seed <= 6; ++seed)
        for (const uint32 count : {1u, 2u, 3u, 64u, 1024u, 4096u})
            for (const uint32 longestRun : {4u, 100u})
                for (const float largestRadius : {0.002f, 0.05f})
                {
                    const RandomRecords records = MakeRunRecords(seed, count, largestRadius, longestRun);
                    std::vector<uint32> rectBuilds(count, 0u);
                    regroup.Build(records.Keys,
                                  [&](uint32 record)
                                  {
                                      ++rectBuilds[record];
                                      return records.Rects[record];
                                  });
                    const ReferenceDraws reference = ReferenceRegroup(records.Keys, records.Rects);
                    const std::string sample = "seed " + std::to_string(seed) + ", " + std::to_string(count) +
                                               " records, runs up to " + std::to_string(longestRun) + ", radius " +
                                               std::to_string(largestRadius);
                    ASSERT_EQ(regroup.Draws().size(), reference.Draws.size()) << sample;
                    for (size_t draw = 0; draw < reference.Draws.size(); ++draw)
                    {
                        EXPECT_EQ(regroup.Draws()[draw].First, reference.Draws[draw].First) << sample << ", draw " << draw;
                        EXPECT_EQ(regroup.Draws()[draw].Count, reference.Draws[draw].Count) << sample << ", draw " << draw;
                        const uint32 last = reference.Draws[draw].First + reference.Draws[draw].Count - 1u;
                        drawsThatPass += reference.Order[last] - reference.Order[reference.Draws[draw].First] >
                                                 reference.Draws[draw].Count - 1u
                                             ? 1u
                                             : 0u;
                    }
                    EXPECT_EQ(std::vector<uint32>(regroup.Order().begin(), regroup.Order().end()), reference.Order)
                        << sample;
                    ExpectDrawsOfOneKeyInSortedOrder(regroup, records);
                    EXPECT_LE(std::ranges::max(rectBuilds), 1u) << sample;
                    ExpectAtMostTheWorkOfTheReference(regroup, std::reduce(rectBuilds.begin(), rectBuilds.end()),
                                                      count, sample);
                    if (longestRun == 100u)
                    {
                        longRunRecords += count;
                        longRunLookups += regroup.Lookups();
                    }
                }
    EXPECT_GT(drawsThatPass, 100u) << "positive control: many draws pass records of later draws";
    EXPECT_LT(longRunLookups, longRunRecords);
    ::testing::Test::RecordProperty("LongRunRecords", static_cast<int>(longRunRecords));
    ::testing::Test::RecordProperty("LongRunLookups", static_cast<int>(longRunLookups));
}

// Three keys take turns over 300 records on one rectangle, as the sprites of three materials in one burst do: each
// record looks its key up and starts a draw. Build gives the draws of the reference and takes at most one key-map
// lookup and one rectangle for each record, as the reference does.
TEST(ParticleRunRegroupTests, KeysThatTakeTurnsOnOneRectangleTakeAtMostOneLookupAndOneRectangleARecord)
{
    constexpr uint32 kCount = 300u;
    RandomRecords records;
    for (uint32 record = 0; record < kCount; ++record)
    {
        records.Keys.push_back({.Class = record % 3u});
        records.Rects.push_back(Rect::FromEdges(-0.1f, -0.1f, 0.1f, 0.1f));
    }
    ParticleRunRegroup regroup;
    uint32 rectsBuilt = 0;
    regroup.Build(records.Keys,
                  [&](uint32 record)
                  {
                      ++rectsBuilt;
                      return records.Rects[record];
                  });
    const ReferenceDraws reference = ReferenceRegroup(records.Keys, records.Rects);
    ASSERT_EQ(regroup.Draws().size(), kCount) << "positive control: each record starts a draw";
    ASSERT_EQ(reference.Draws.size(), kCount);
    EXPECT_EQ(std::vector<uint32>(regroup.Order().begin(), regroup.Order().end()), reference.Order);
    ExpectDrawsOfOneKeyInSortedOrder(regroup, records);
    EXPECT_LE(regroup.Lookups(), 2u * kCount);
    ExpectAtMostTheWorkOfTheReference(regroup, rectsBuilt, kCount, "keys that take turns");
    ::testing::Test::RecordProperty("Lookups", static_cast<int>(regroup.Lookups()));
    ::testing::Test::RecordProperty("Rectangles", static_cast<int>(rectsBuilt));
}
