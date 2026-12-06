// ReflectionProbeSystem's no-probe-selected warning. Rejecting one probe is a routine
// outcome in a multi-probe scene (each probe covers its own room), so the diagnostic
// hangs off the selection OUTCOME: warn once when a frame ends with every enabled probe
// rejecting the active camera, latched until a probe is accepted again — never per probe,
// where any accepted probe clearing the latch spams a two-room scene every frame.
// The warning paths do not touch the device, so a bare RenderServices instance suffices
// (same seam as RenderServicesDrsModeTests). Only the installed probe source needs a device.

#include "Components/Rendering/Camera.h"
#include "Components/Rendering/ReflectionProbe.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECSModules/Rendering/Systems/ReflectionProbeSystem.h"
#include "Engine/Rendering/IEnvironmentSource.h"
#include "Engine/Rendering/ImageBasedLightingFeature.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/SceneReflectionProbeEnvironmentSource.h"
#include "Engine/Rendering/SkyEnvironmentSource.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Rendering/Core/Device.h"
#include "TestDeviceHelper.h"

#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"

#include <gtest/gtest.h>

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

using namespace GameEngine;
using GameEngine::Engine::Renderer::EnvironmentSourceIdentity;
using GameEngine::Engine::Renderer::EnvironmentSourceKind;
using GameEngine::Engine::Renderer::ImageBasedLightingFeature;
using GameEngine::Engine::Renderer::ReflectionProbeSystem;
using GameEngine::Engine::Renderer::RenderServices;
using GameEngine::Engine::Renderer::SceneReflectionProbeEnvironmentDesc;
using GameEngine::Engine::Renderer::SceneReflectionProbeEnvironmentSource;
using GameEngine::Engine::Renderer::SkyEnvironmentSource;
using GameEngine::Mathematics::Vector3;
using GameEngine::Mathematics::WorldPosition;

namespace
{

// Captures every ReflectionProbe warning the system emits, by message substring
// ("ReflectionProbe" appears in the warning text). Counts and last-message are
// mutex-guarded: the logger drains on its own thread.
class ProbeWarningCapture
{
  public:
    ProbeWarningCapture()
    {
        Logger::Log::Initialize({});
        auto sink = std::make_unique<Logger::CallbackSink>();
        m_Sink = sink.get();
        m_CallbackId = m_Sink->RegisterCallback(
            [this](const Logger::LogMessage& msg)
            {
                if (msg.Level != Logger::LogLevel::Warning)
                    return;
                if (msg.Message.find("ReflectionProbe") == std::string::npos)
                    return;
                std::lock_guard<std::mutex> lock(m_Mutex);
                m_Messages.emplace_back(msg.Message.begin(), msg.Message.end());
            });
        Logger::Log::AddSink(std::move(sink));
    }

    ~ProbeWarningCapture() { m_Sink->UnregisterCallback(m_CallbackId); }

    int Count()
    {
        Logger::Log::Flush();
        std::lock_guard<std::mutex> lock(m_Mutex);
        return static_cast<int>(m_Messages.size());
    }

    std::string Last()
    {
        Logger::Log::Flush();
        std::lock_guard<std::mutex> lock(m_Mutex);
        return m_Messages.empty() ? std::string() : m_Messages.back();
    }

  private:
    Logger::CallbackSink* m_Sink = nullptr;
    std::uint64_t m_CallbackId = 0;
    std::mutex m_Mutex;
    std::vector<std::string> m_Messages;
};

Components::WorldTransform MakeWorldTransform(const WorldPosition& position, const Vector3& scale)
{
    Components::WorldTransform xf{};
    xf.Basis[0].x = scale.x;
    xf.Basis[1].y = scale.y;
    xf.Basis[2].z = scale.z;
    xf.Position = position;
    return xf;
}

Components::WorldTransform MakeTransform(const Vector3& position, const Vector3& scale)
{
    return MakeWorldTransform(WorldPosition::FromVector3(position), scale);
}

// A probe volume centered at x, half-extent = scale / 2 on every axis.
ECS::EntityHandle AddProbe(ECS::World& world, float x, float scale, bool boxProjection)
{
    ECS::EntityHandle e = world.CreateEntity();
    Components::ReflectionProbe probe{};
    probe.BoxProjection = boxProjection;
    probe.BlendDistance = 0.0f; // hard edge: accept/reject only, no blend-zone weighting
    world.AddComponentImmediate(e, probe);
    world.AddComponentImmediate(e, MakeTransform(Vector3(x, 0.0f, 0.0f), Vector3(scale, scale, scale)));
    return e;
}

ECS::EntityHandle AddCamera(ECS::World& world, float x)
{
    ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, Components::Camera{});
    world.AddComponentImmediate(e, MakeTransform(Vector3(x, 0.0f, 0.0f), Vector3(1.0f, 1.0f, 1.0f)));
    return e;
}

void MoveCamera(ECS::World& world, ECS::EntityHandle camera, float x)
{
    auto* xf = world.GetComponentForWrite<Components::WorldTransform>(camera);
    ASSERT_NE(xf, nullptr);
    xf->Position.X = x;
}

void Drive(ReflectionProbeSystem& system, ECS::World& world, int frames)
{
    for (int i = 0; i < frames; ++i)
        system.Update(world, 0.016f);
}

// A box probe at the origin with the given scale (half-extents = scale / 2) and a camera at
// cameraPosition.
void AddBoxProbeAndCamera(ECS::World& world, const Vector3& scale, const Vector3& cameraPosition)
{
    ECS::EntityHandle probeEntity = world.CreateEntity();
    Components::ReflectionProbe probe{};
    probe.BoxProjection = true;
    probe.BlendDistance = 0.0f;
    world.AddComponentImmediate(probeEntity, probe);
    world.AddComponentImmediate(probeEntity, MakeTransform(Vector3(), scale));

    ECS::EntityHandle cameraEntity = world.CreateEntity();
    world.AddComponentImmediate(cameraEntity, Components::Camera{});
    world.AddComponentImmediate(cameraEntity, MakeTransform(cameraPosition, Vector3(1.0f, 1.0f, 1.0f)));
}

// An entity placed by a Transform, as a scene load places it. Its WorldTransform is the identity with
// Version 0 until the hierarchy resolves it; `resolved` writes the Transform's pose with Version 1.
ECS::EntityHandle AddPlacedEntity(ECS::World& world, const Vector3& position, float scale, bool resolved)
{
    ECS::EntityHandle e = world.CreateEntity();
    Components::Transform local{};
    local.Basis[0].x = scale;
    local.Basis[1].y = scale;
    local.Basis[2].z = scale;
    local.Position = Mathematics::WorldPosition::FromVector3(position);
    world.AddComponentImmediate(e, local);
    if (!world.HasComponent<Components::WorldTransform>(e))
        world.AddComponentImmediate(e, Components::WorldTransform{});
    if (resolved)
    {
        Components::WorldTransform* xf = world.GetComponentForWrite<Components::WorldTransform>(e);
        xf->Position = local.Position;
        xf->Basis = local.Basis;
        xf->Version = 1u;
    }
    return e;
}

ECS::EntityHandle AddPlacedBoxProbe(ECS::World& world, float scale, bool resolved)
{
    ECS::EntityHandle e = AddPlacedEntity(world, Vector3(), scale, resolved);
    Components::ReflectionProbe probe{};
    probe.BoxProjection = true;
    probe.BlendDistance = 0.0f;
    world.AddComponentImmediate(e, probe);
    return e;
}

// Installs a probe source owned by `world`, as a probe selected on an earlier frame leaves it.
ImageBasedLightingFeature& InstallProbeSource(RenderServices& rs, const ECS::World& world)
{
    auto& feature = rs.EnsureFeature<ImageBasedLightingFeature>();
    auto source = std::make_unique<SceneReflectionProbeEnvironmentSource>(rs);
    SceneReflectionProbeEnvironmentDesc desc{};
    desc.WorldId = world.GetWorldId();
    source->SetProbe(desc);
    feature.SetEnvironmentSource(std::move(source));
    return feature;
}

// The far arm of the large-world tests: 300 km out on X and Z, where adjacent fp32 values are 31.25 mm apart.
constexpr double kFarFromOrigin = 300000.0;

WorldPosition Offset(double base, double x, double y, double z)
{
    return WorldPosition{base + x, y, base + z};
}

// A box probe with half-extents scale / 2, the given blend distance and the capture position moved by originOffset.
ECS::EntityHandle AddBoxProbeAt(ECS::World& world, const WorldPosition& center, float scale, float blendDistance,
                                const Vector3& originOffset)
{
    ECS::EntityHandle e = world.CreateEntity();
    Components::ReflectionProbe probe{};
    probe.BoxProjection = true;
    probe.BlendDistance = blendDistance;
    probe.OriginOffsetX = originOffset.x;
    probe.OriginOffsetY = originOffset.y;
    probe.OriginOffsetZ = originOffset.z;
    world.AddComponentImmediate(e, probe);
    world.AddComponentImmediate(e, MakeWorldTransform(center, Vector3(scale, scale, scale)));
    return e;
}

void AddCameraAt(ECS::World& world, const WorldPosition& eye)
{
    ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, Components::Camera{});
    world.AddComponentImmediate(e, MakeWorldTransform(eye, Vector3(1.0f, 1.0f, 1.0f)));
}

// One selection pass on `device`. Returns the description of the probe that the IBL feature captures, or nullopt.
std::optional<SceneReflectionProbeEnvironmentDesc> SelectOnce(Rendering::IDevice& device, ECS::World& world)
{
    RenderServices rs;
    if (!rs.Initialize(&device))
    {
        ADD_FAILURE() << "RenderServices did not initialize";
        return std::nullopt;
    }
    ReflectionProbeSystem system(&rs);
    system.Update(world, 0.016f);
    std::optional<SceneReflectionProbeEnvironmentDesc> selected;
    if (const ImageBasedLightingFeature* feature = rs.GetFeature<ImageBasedLightingFeature>())
        if (const auto* source = dynamic_cast<const SceneReflectionProbeEnvironmentSource*>(feature->GetEnvironmentSource()))
            selected = source->GetProbe();
    rs.Shutdown();
    return selected;
}

struct TwoProbeSelection
{
    ECS::EntityHandle ProbeA;
    std::optional<SceneReflectionProbeEnvironmentDesc> Selected;
};

// Two box probes of equal priority with half-extents 4, around `base` on X and Z. The camera is 1.975 m from probe A
// along X and 1.98 m from probe B along Z, so A is nearer. 300 km out, the fp32 positions put A 2.0 m away and
// B 1.96875 m away.
TwoProbeSelection SelectBetweenTwoProbes(Rendering::IDevice& device, double base)
{
    ECS::World world;
    TwoProbeSelection result;
    result.ProbeA = AddBoxProbeAt(world, Offset(base, 0.0125, 2.0, 0.02), 8.0f, 0.0f, Vector3());
    AddBoxProbeAt(world, Offset(base, 1.9875, 2.0, 2.0), 8.0f, 0.0f, Vector3());
    AddCameraAt(world, Offset(base, 1.9875, 2.0, 0.02));
    result.Selected = SelectOnce(device, world);
    return result;
}

void ExpectSameVector(const Vector3& actual, const Vector3& expected)
{
    EXPECT_EQ(actual.x, expected.x);
    EXPECT_EQ(actual.y, expected.y);
    EXPECT_EQ(actual.z, expected.z);
}

// One box probe with half-extents 4, a blend distance of 1 m and a moved capture position. The camera is 3.49 m
// along X from the center, 0.51 m inside the blend zone.
std::optional<SceneReflectionProbeEnvironmentDesc> SelectInsideTheBlendZone(Rendering::IDevice& device, double base)
{
    ECS::World world;
    AddBoxProbeAt(world, Offset(base, 0.0125, 2.0, 0.02), 8.0f, 1.0f, Vector3(0.7f, -0.4f, 1.3f));
    AddCameraAt(world, Offset(base, 3.5025, 2.0, 0.02));
    return SelectOnce(device, world);
}

} // namespace

// The review's blocker scene: two rooms, one box probe each, camera inside room 1.
// Room 2's probe rejects the camera every frame — a routine outcome, not a defect —
// and room 1's probe is selected. Nothing may be logged, on any frame.
TEST(ReflectionProbeSystem, MultiProbeSceneWithAnAcceptedProbe_NeverWarns)
{
    ProbeWarningCapture capture;
    ECS::World world;
    AddProbe(world, 0.0f, 4.0f, true);  // room 1: half-extents 2, camera inside
    AddProbe(world, 10.0f, 4.0f, true); // room 2: rejects a camera at the origin
    AddCamera(world, 0.0f);

    RenderServices rs;
    ReflectionProbeSystem system(&rs);
    Drive(system, world, 10);

    EXPECT_EQ(capture.Count(), 0)
        << "a rejected probe in a scene where another probe is selected is not a diagnostic";
}

// All probes rejected: exactly one warning for the whole episode, however long it lasts.
// A probe accepting again rearms the latch, so the next lost-reflections episode warns
// exactly once more.
TEST(ReflectionProbeSystem, AllProbesRejected_WarnsOncePerEpisodeAndRearmsOnAccept)
{
    ProbeWarningCapture capture;
    ECS::World world;
    AddProbe(world, 0.0f, 4.0f, true);
    AddProbe(world, 10.0f, 4.0f, true);
    ECS::EntityHandle camera = AddCamera(world, 5.0f); // outside both (gap between rooms)

    RenderServices rs;
    ReflectionProbeSystem system(&rs);
    Drive(system, world, 10);
    EXPECT_EQ(capture.Count(), 1) << "a persistent lost-reflections episode logs once, not per frame";
    const std::string first = capture.Last();
    EXPECT_NE(first.find("No ReflectionProbe contributes"), std::string::npos) << first;
    EXPECT_NE(first.find("box probe"), std::string::npos)
        << "the warning names the nearest rejected probe: " << first;

    MoveCamera(world, camera, 0.0f); // inside room 1 — accepted, latch rearms
    Drive(system, world, 5);
    EXPECT_EQ(capture.Count(), 1);

    MoveCamera(world, camera, 5.0f); // outside both again — a new episode
    Drive(system, world, 10);
    EXPECT_EQ(capture.Count(), 2) << "the accept must rearm the warning for the next episode";
}

// A world with probes but no camera, or with no probes at all, records no rejection and
// must stay silent: neither is a misconfiguration the warning exists for.
TEST(ReflectionProbeSystem, NoRejectionRecorded_StaysSilent)
{
    ProbeWarningCapture capture;
    {
        ECS::World world; // camera, no probes
        AddCamera(world, 0.0f);
        RenderServices rs;
        ReflectionProbeSystem system(&rs);
        Drive(system, world, 5);
    }
    {
        ECS::World world; // probe, no camera (probe is accepted unconditionally)
        AddProbe(world, 0.0f, 4.0f, true);
        RenderServices rs;
        ReflectionProbeSystem system(&rs);
        Drive(system, world, 5);
    }
    EXPECT_EQ(capture.Count(), 0);
}

// The ellipsoid (BoxProjection = false) rejection path feeds the same selection-outcome
// warning — before the restructure it was entirely silent.
TEST(ReflectionProbeSystem, EllipsoidRejection_FeedsTheSelectionOutcomeWarning)
{
    ProbeWarningCapture capture;
    ECS::World world;
    AddProbe(world, 0.0f, 4.0f, false); // half-extents 2, camera at 5 is radially outside
    AddCamera(world, 5.0f);

    RenderServices rs;
    ReflectionProbeSystem system(&rs);
    Drive(system, world, 10);

    EXPECT_EQ(capture.Count(), 1);
    const std::string message = capture.Last();
    EXPECT_NE(message.find("ellipsoid probe"), std::string::npos) << message;
    EXPECT_NE(message.find("radially"), std::string::npos) << message;
}

// A box probe tests the camera on each of its own local axes against that axis's half-extent.
// The box is 4 x 2 x 8 (half-extents 2, 1, 4): a camera 3 up its long Z axis is inside, and a
// camera 1.5 up its short Y axis is outside on Y, which the warning names.
TEST(ReflectionProbeSystem, BoxProbe_TestsEachLocalAxisAgainstItsOwnHalfExtent)
{
    ProbeWarningCapture capture;
    const Vector3 boxScale(4.0f, 2.0f, 8.0f);
    {
        ECS::World world;
        AddBoxProbeAndCamera(world, boxScale, Vector3(0.0f, 0.0f, 3.0f));
        RenderServices rs;
        ReflectionProbeSystem system(&rs);
        Drive(system, world, 5);
        EXPECT_EQ(capture.Count(), 0) << "a camera 3 along Z is inside a half-extent of 4: " << capture.Last();
    }
    {
        ECS::World world;
        AddBoxProbeAndCamera(world, boxScale, Vector3(0.0f, 1.5f, 0.0f));
        RenderServices rs;
        ReflectionProbeSystem system(&rs);
        Drive(system, world, 5);
        ASSERT_EQ(capture.Count(), 1) << "a camera 1.5 along Y is outside a half-extent of 1";
        const std::string message = capture.Last();
        EXPECT_NE(message.find("on its local Y axis"), std::string::npos) << message;
    }
}

// The load frame: the hierarchy has not resolved the probe's or the camera's WorldTransform.
// The camera takes its Transform's pose, inside the probe's box; the probe holds no pose.
// The system keeps the current source and logs nothing; after the probe resolves, it logs nothing.
TEST(ReflectionProbeSystem, UnresolvedProbePose_KeepsTheSourceAndDoesNotWarn)
{
    ProbeWarningCapture capture;
    ECS::World world;
    const ECS::EntityHandle probe = AddPlacedBoxProbe(world, 10.0f, false); // half-extents 5
    ECS::EntityHandle camera = AddPlacedEntity(world, Vector3(0.0f, 0.0f, 3.0f), 1.0f, false);
    world.AddComponentImmediate(camera, Components::Camera{});

    RenderServices rs;
    ImageBasedLightingFeature& feature = InstallProbeSource(rs, world);
    ReflectionProbeSystem system(&rs);
    Drive(system, world, 1);

    EXPECT_EQ(capture.Count(), 0) << "an unresolved probe pose is not a camera outside the probe: "
                                  << capture.Last();
    EXPECT_NE(feature.GetEnvironmentSource(), nullptr) << "the load frame cleared the probe source";

    Components::WorldTransform* xf = world.GetComponentForWrite<Components::WorldTransform>(probe);
    xf->Basis = world.GetComponent<Components::Transform>(probe)->Basis;
    xf->Version = 1u;
    Drive(system, world, 1);
    EXPECT_EQ(capture.Count(), 0) << capture.Last();
}

// Resolved probes that all reject the camera still warn once and clear the probe source.
TEST(ReflectionProbeSystem, ResolvedProbePose_CameraOutside_WarnsOnceAndClearsTheSource)
{
    ProbeWarningCapture capture;
    ECS::World world;
    AddPlacedBoxProbe(world, 4.0f, true); // half-extents 2
    ECS::EntityHandle camera = AddPlacedEntity(world, Vector3(0.0f, 0.0f, 5.0f), 1.0f, true);
    world.AddComponentImmediate(camera, Components::Camera{});

    RenderServices rs;
    ImageBasedLightingFeature& feature = InstallProbeSource(rs, world);
    ReflectionProbeSystem system(&rs);
    Drive(system, world, 5);

    ASSERT_EQ(capture.Count(), 1);
    EXPECT_NE(capture.Last().find("on its local Z axis"), std::string::npos) << capture.Last();
    EXPECT_EQ(feature.GetEnvironmentSource(), nullptr) << "a camera outside every probe keeps the probe source";
}

// The feature names the selected probe by its entity and world. When the camera leaves every
// probe, the system clears the probe source and the feature reports None.
TEST(ReflectionProbeSystem, SourceIdentity_NamesTheSelectedProbeThenNone)
{
    std::unique_ptr<Rendering::IDevice> device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    ProbeWarningCapture capture; // the logger takes the warning when the camera leaves the probe
    {
        RenderServices rs;
        ASSERT_TRUE(rs.Initialize(device.get()));
        ECS::World world;
        const ECS::EntityHandle probe = AddProbe(world, 0.0f, 4.0f, true); // half-extents 2
        const ECS::EntityHandle camera = AddCamera(world, 0.0f);
        ReflectionProbeSystem system(&rs);
        Drive(system, world, 1);

        const ImageBasedLightingFeature* feature = rs.GetFeature<ImageBasedLightingFeature>();
        ASSERT_NE(feature, nullptr);
        const EnvironmentSourceIdentity selected = feature->GetEnvironmentSourceIdentity();
        EXPECT_EQ(selected.Kind, EnvironmentSourceKind::ReflectionProbe);
        EXPECT_EQ(selected.ProbeEntity, probe);
        EXPECT_EQ(selected.ProbeWorldId, world.GetWorldId());

        MoveCamera(world, camera, 10.0f);
        Drive(system, world, 1);
        EXPECT_EQ(feature->GetEnvironmentSourceIdentity().Kind, EnvironmentSourceKind::None);
        rs.Shutdown();
    }
    device->Shutdown();
}

// The sky source names the sky. The feature reports None for a sky source with no active sky
// and for no source.
TEST(ReflectionProbeSystem, SourceIdentity_SkyAndNone)
{
    RenderServices rs;
    EXPECT_EQ(SkyEnvironmentSource(rs).Identity().Kind, EnvironmentSourceKind::Sky);

    ImageBasedLightingFeature feature;
    EXPECT_EQ(feature.GetEnvironmentSourceIdentity().Kind, EnvironmentSourceKind::None);
    feature.SetEnvironmentSource(std::make_unique<SkyEnvironmentSource>(rs));
    EXPECT_EQ(feature.GetEnvironmentSourceIdentity().Kind, EnvironmentSourceKind::None)
        << "a sky source with no active sky has no content";
}

// The camera is 5 mm nearer to probe A than to probe B. At the origin and 300 km out the system selects A.
TEST(ReflectionProbeSystem, TheNearerOfTwoProbesIsSelectedAtTheOriginAnd300KilometersOut)
{
    std::unique_ptr<Rendering::IDevice> device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    ProbeWarningCapture capture;
    {
        const TwoProbeSelection nearRun = SelectBetweenTwoProbes(*device, 0.0);
        const TwoProbeSelection farRun = SelectBetweenTwoProbes(*device, kFarFromOrigin);
        ASSERT_TRUE(nearRun.Selected.has_value() && farRun.Selected.has_value()) << "no probe was selected";
        EXPECT_TRUE(nearRun.Selected->ProbeEntity == nearRun.ProbeA) << "at the origin the farther probe was selected";
        EXPECT_TRUE(farRun.Selected->ProbeEntity == farRun.ProbeA) << "300 km out the farther probe was selected";
    }
    device->Shutdown();
}

// Inside the blend zone the weight, the capture radius and the probe record that the GPU gets are the same at the
// origin and 300 km out: the weight is 0.51 within 1e-4 and the radius is the same within 0.1 mm.
TEST(ReflectionProbeSystem, TheBlendWeightAndTheCaptureRadiusAreTheSameAtTheOriginAnd300KilometersOut)
{
    std::unique_ptr<Rendering::IDevice> device = CreateVulkanDeviceFast();
    if (!device)
        GTEST_SKIP() << "No Vulkan device available";
    ProbeWarningCapture capture;
    {
        const std::optional<SceneReflectionProbeEnvironmentDesc> nearRun = SelectInsideTheBlendZone(*device, 0.0);
        const std::optional<SceneReflectionProbeEnvironmentDesc> farRun =
            SelectInsideTheBlendZone(*device, kFarFromOrigin);
        ASSERT_TRUE(nearRun.has_value() && farRun.has_value()) << "no probe was selected";

        // The intensity is the probe's intensity (1) times the blend weight.
        EXPECT_NEAR(nearRun->Intensity, 0.51f, 1.0e-4f);
        EXPECT_NEAR(farRun->Intensity, 0.51f, 1.0e-4f) << "300 km out the blend weight is off";
        EXPECT_NEAR(farRun->InfluenceRadius, nearRun->InfluenceRadius, 1.0e-4f)
            << "300 km out the capture radius is off";

        const Vector3 nearCapture = nearRun->Position - nearRun->BoxCenter;
        const Vector3 farCapture = farRun->Position - farRun->BoxCenter;
        EXPECT_NEAR(farCapture.x, nearCapture.x, 1.0e-4f);
        EXPECT_NEAR(farCapture.y, nearCapture.y, 1.0e-4f);
        EXPECT_NEAR(farCapture.z, nearCapture.z, 1.0e-4f);
        ExpectSameVector(farRun->BoxHalfExtents, nearRun->BoxHalfExtents);
        ExpectSameVector(farRun->BoxAxisX, nearRun->BoxAxisX);
        ExpectSameVector(farRun->BoxAxisY, nearRun->BoxAxisY);
        ExpectSameVector(farRun->BoxAxisZ, nearRun->BoxAxisZ);
    }
    device->Shutdown();
}
