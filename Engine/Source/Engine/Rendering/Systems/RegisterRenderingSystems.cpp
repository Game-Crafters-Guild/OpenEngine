#include "ECSModules/Rendering/Systems/RegisterRenderingSystems.h"
#include "ECS/SystemScheduling.h"

#include "ECSModules/Rendering/Systems/GamepadCameraControllerSystem.h"
#include "ECSModules/Rendering/Systems/AnimationEventCollectorSystem.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"
#include "ECSModules/Rendering/Systems/BoneSocketSystem.h"
#include "BoneSocketResolutions.h"
#include "ECSModules/Rendering/Systems/CharacterGraphParamSystem.h"
#include "ECSModules/Rendering/Systems/AnimationGraphSystem.h"
#include "ECSModules/Rendering/Systems/TimelinePlaybackSystem.h"
#include "ECSModules/Rendering/Systems/ValueCurveSystem.h"
#include "Core/Engine.h"
#include "ECSModules/Rendering/Systems/HumanoidRetargetSystem.h"
#include "ECSModules/Rendering/Systems/SkinningUploadSystem.h"
#include "ECSModules/Rendering/Systems/SwingChainSystem.h"
#include "ECSModules/Rendering/Systems/MorphTargetSystem.h"
#include "ECSModules/Rendering/Systems/TransformHierarchyLateSystem.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "ECSModules/Rendering/Systems/HLODSelectSystem.h"
#include "ECSModules/Rendering/Systems/RenderExtractionSystem.h"
#include "Particles/Systems/ParticleSimulationSystem.h"
#include "ECSModules/Rendering/Systems/CameraSystem.h"
#include "ECSModules/Rendering/Systems/RenderGraphBuildSystem.h"
#include "ECSModules/Rendering/Systems/SkyEnvironmentSystem.h"
#include "ECSModules/Rendering/Systems/AmbientLightSystem.h"
#include "ECSModules/Rendering/Systems/DDGIVolumeSystem.h"
#include "ECSModules/Rendering/Systems/ReflectionProbeSystem.h"
#include "Engine/Rendering/FarRepresentation/FarPlacementSystem.h"
#include "Engine/Rendering/PairRetargetMaps.h"
#include "Engine/Rendering/Systems/StepPose/StepPoseBlendSystem.h"

#include "ECS/DisabledInHierarchyStepSystem.h"
#include "ECS/DisabledInHierarchySystem.h"
#include "ECS/SceneViewHiddenInHierarchySystem.h"
#include "Scripting/ManagedSystemBridge.h"
#include "Scripting/NativePostSimulationSystem.h"
#include "Scripting/NativeSimulationSystem.h"

#include <memory>
#include <utility>

namespace GameEngine { namespace Engine::Renderer {

using ::GameEngine::Particles::ParticleSimulationSystem;
using ::GameEngine::Particles::ParticleUpdateEnd;
using ::GameEngine::Particles::ParticleWorldState;

namespace
{
constexpr const char* kHierarchy = "TransformHierarchy";
constexpr const char* kHierarchyLate = "TransformHierarchyLate";
constexpr const char* kStepPoseBlend = "StepPoseBlend";
} // namespace

void AddEnableStateToSchedule(ECS::SystemScheduleBuilder& schedule)
{
    using namespace ECS;

    const auto derivation = std::make_shared<DisabledInHierarchySystem::Derivation>();
    // Enable state is derived before anything reads the world. It mutates archetypes, so it declares
    // exclusivity and the wave joins around it; sorting first in the Early phase puts it ahead of every
    // other system that opens the frame.
    schedule.Add<DisabledInHierarchySystem>("DisabledInHierarchy", SystemPhase::Early, 0, {}, derivation);
    // CharacterController declares the edge that puts this pass before the systems that move and solve.
    schedule.Add<DisabledInHierarchyStepSystem>(
        "DisabledInHierarchyStep", SystemPhase::Early, 22,
        {OptionalDependency("NativeSimulation"), OptionalDependency("ManagedSimulation")}, derivation);
}

void AddTransformHierarchyToSchedule(ECS::SystemScheduleBuilder& schedule,
                                     std::vector<ECS::SystemDependency> hierarchyDependencies)
{
    using namespace ECS;

    const auto slot = std::make_shared<TransformHierarchySlot>();
    schedule.Add<TransformHierarchySystem>(kHierarchy, SystemPhase::Extraction, 1, std::move(hierarchyDependencies),
                                           slot);
    // After every step of the frame, and after the physics, character and navigation blends, which draw
    // the entities it does not track and so share no wave with it.
    schedule.Add<StepPoseBlendSystem>(kStepPoseBlend, SystemPhase::Extraction, 5,
                                      {kHierarchy, OptionalDependency("NavigationPoseBlendSystem"),
                                       OptionalDependency("PhysicsWriteback"),
                                       OptionalDependency("CharacterControllerWriteback")});
    schedule.RunAfterAllSimulation(kStepPoseBlend);
    // After the optional writers that move a root after the hierarchy; a system that must see this frame's
    // movement depends on kHierarchyLate. Buoyancy writes no transform; the edge orders the late pass, and so
    // its readers, after it.
    schedule.Add<TransformHierarchyLateSystem>(kHierarchyLate, SystemPhase::Extraction, 6,
                                               {kHierarchy, kStepPoseBlend,
                                                OptionalDependency("NavigationPoseBlendSystem"),
                                                OptionalDependency("PhysicsWriteback"),
                                                OptionalDependency("CharacterControllerWriteback"),
                                                OptionalDependency("OceanBuoyancy")},
                                               slot);
}

void AddRenderingSystemsToSchedule(ECS::SystemScheduleBuilder& schedule, RenderServices* renderServices)
{
    using namespace ECS;

    // Names used for dependencies (shared with other modules that want to hook in)
    constexpr const char* kGamepadCamera = "GamepadCameraController";
    constexpr const char* kTimelinePlayback = "TimelinePlayback";
    constexpr const char* kCharGraphParams = "CharacterGraphParams";
    constexpr const char* kAnimEvents = "AnimationEventCollector";
    constexpr const char* kBoneSocketResolve = "BoneSocketResolve";
    constexpr const char* kBoneSocket = "BoneSocket";
    constexpr const char* kAnimGraph = "AnimationGraph";
    constexpr const char* kAnim = "Animation";
    constexpr const char* kCurve = "ValueCurve";
    constexpr const char* kHumanoidRetarget = "HumanoidRetarget";
    constexpr const char* kSwingChain = "SwingChain";
    constexpr const char* kSkin = "SkinningUpload";
    constexpr const char* kMorph = "MorphTarget";
    constexpr const char* kHlodSelect = "HLODSelect";
    constexpr const char* kParticles = "ParticleSimulation";
    constexpr const char* kExtract = "RenderExtraction";
    constexpr const char* kNativePostSimulation = "NativePostSimulation";
    constexpr const char* kFarPlacement = "FarPlacement";
    constexpr const char* kCamera = "Camera";
    constexpr const char* kSkyEnv = "SkyEnvironment";
    constexpr const char* kAmbientLight = "AmbientLight";
    constexpr const char* kReflectionProbe = "ReflectionProbe";
    constexpr const char* kDDGIVolume = "DDGIVolume";
    constexpr const char* kRG = "RenderGraphBuild";

    // Not a rendering system: it lives here for the same reason the TLAS and native post-simulation
    // systems do, this being where the engine assembles the default world's schedule.
    AddEnableStateToSchedule(schedule);
    // The Scene View eye's inherited state, derived the same way before extraction reads it.
    schedule.Add<SceneViewHiddenInHierarchySystem>("SceneViewHiddenInHierarchy", SystemPhase::Early, 0,
                                                   {"DisabledInHierarchy"});

    // Fixed-step native and managed simulation script hooks run in the first simulation block,
    // after AI/SpatialGrid (if present) and strictly before CharacterController and PhysicsStep.
    schedule.Add<NativeSimulationSystem>(
        "NativeSimulation", SystemPhase::Early, 20,
        {OptionalDependency("SpatialGridBuildSystem"), OptionalDependency("AiApplySystem")});
    schedule.Add<ManagedSimulationBridge>(
        "ManagedSimulation", SystemPhase::Early, 21, {"NativeSimulation"});

    schedule.Add<TimelinePlaybackSystem>(kTimelinePlayback, SystemPhase::Animation, 0, {}, EngineCore::GetInstance().GetAudioSystem());
    schedule.Add<CharacterGraphParamSystem>(kCharGraphParams, SystemPhase::Animation, 1, {kTimelinePlayback});
    // Empties each Animator's event collector before any playback in the wave fires into it. It writes Animator,
    // as the two before it do, so it runs after them.
    schedule.Add<AnimationEventCollectorSystem>(kAnimEvents, SystemPhase::Animation, 1, {kTimelinePlayback, kCharGraphParams});
    // The watched bones of each skeleton runtime, before the producers read them; after the enable state,
    // so a disabled socket releases its watch in the frame it is disabled. The table carries what it finds to
    // BoneSocketSystem, which places the sockets after the producers and before the hierarchy.
    auto socketResolutions = std::make_shared<BoneSocketResolutions>();
    schedule.Add<BoneSocketResolveSystem>(kBoneSocketResolve, SystemPhase::Animation, 0, {"DisabledInHierarchy"},
                                          socketResolutions);
    schedule.Add<AnimationGraphSystem>(kAnimGraph, SystemPhase::Animation, 1,
                                       {kTimelinePlayback, kCharGraphParams, kAnimEvents, kBoneSocketResolve},
                                       renderServices);
    // One table for both systems that ask for the map of a pair. The second runs after the first.
    auto pairMaps = std::make_shared<PairRetargetMaps>();
    schedule.Add<AnimationSystem>(kAnim, SystemPhase::Animation, 2, {kTimelinePlayback, kAnimGraph, kBoneSocketResolve},
                                  renderServices, pairMaps);
    schedule.Add<ValueCurveSystem>(kCurve, SystemPhase::Animation, 3, {kTimelinePlayback, kAnim});
    // Cross-rig humanoid retarget runs after same-rig sampling so its
    // CPU-fallback-emitted skin matrices reach SkinningUpload alongside
    // AnimationSystem's. Pre-Skinning ordering is the contract.
    schedule.Add<HumanoidRetargetSystem>(kHumanoidRetarget, SystemPhase::Animation, 4, {kAnim, kBoneSocketResolve},
                                         renderServices, pairMaps);
    // After every writer of the pose and before the readers of WatchedBoneInMesh and of the palette: it swings the
    // chain joints in both. ValueCurveSystem writes no joint frame and no palette, so it is not in the list.
    schedule.Add<SwingChainSystem>(kSwingChain, SystemPhase::Animation, 5,
                                   {kAnim, kAnimGraph, kHumanoidRetarget, kBoneSocketResolve},
                                   std::shared_ptr<const BoneSocketResolutions>(socketResolutions), renderServices);
    // After every producer of a pose, and after the sky and the gamepad camera, the other writers of Transform before
    // the hierarchy, so it shares a wave with no system that reads or writes a Transform. It also places the node
    // carriers of animated models, so their parts follow the pose.
    schedule.Add<BoneSocketSystem>(kBoneSocket, SystemPhase::Animation, 6,
                                   {kTimelinePlayback, kAnimGraph, kAnim, kCurve, kHumanoidRetarget, kSwingChain, kSkyEnv,
                                    kGamepadCamera},
                                   std::shared_ptr<const BoneSocketResolutions>(socketResolutions));
    schedule.Add<SkinningUploadSystem>(kSkin, SystemPhase::Skinning, 0, {kAnim, kHumanoidRetarget, kAnimGraph, kSwingChain},
                                         renderServices);

    // Gamepad fly camera writes local Transform before hierarchy propagates to WorldTransform.
    schedule.Add<GamepadCameraControllerSystem>(
        kGamepadCamera, SystemPhase::Extraction, 0, {kSkin}, EngineCore::GetInstance().GetInputSystem());

    // After the sky too: the sky turns its driven sun light, and that rotation reaches this frame's
    // WorldTransform here.
    AddTransformHierarchyToSchedule(
        schedule, {kTimelinePlayback, kAnim, kCurve, kBoneSocket, kSkin, kGamepadCamera, kSkyEnv});
    schedule.Add<MorphTargetSystem>(kMorph, SystemPhase::Extraction, 2, {kHierarchy}, renderServices);

    // HLOD residency switch: evicts/re-admits cluster members vs their proxy so
    // extraction (which it forces onto the full lane on a flip) sees the winning
    // set. Ordered after the hierarchy and before extraction (kExtract depends on it).
    // The children of a root that a writer moves later are composed after it, by kHierarchyLate.
    schedule.Add<HLODSelectSystem>(kHlodSelect, SystemPhase::Extraction, 5, {kHierarchy}, renderServices);

    // Game presentation derives from the movement completed in this engine
    // tick. Exclusivity pins arbitrary user-world access to the caller thread
    // and joins the wave around it. Camera/terrain preparation stays earlier:
    // physics consumes that terrain.
    schedule.Add<NativePostSimulationSystem>(kNativePostSimulation, SystemPhase::Extraction, 6,
        {kHierarchyLate, kMorph, kHlodSelect}, renderServices);

    // The far placement results see the placements that this tick's game code made, and are current before
    // extraction reads them. They need nothing of the particles: the edge starts the emitters first, so that they
    // simulate at the same time.
    schedule.Add<FarPlacementSystem>(kFarPlacement, SystemPhase::Extraction, 6, {kNativePostSimulation, kParticles},
                                     renderServices);

    // Extraction reads this frame's WorldTransforms, so it runs after the
    // movement writers and after the native hook that derives presentation
    // from them. Sector ownership for picking is handled inside the Scene
    // TLAS (centroid-based replication in ReconcileFromRecords); no
    // dedicated assignment system is needed.
    // Particle simulation shares the world state with extraction (which
    // consumes the emitted instances), so it is ordered before it and, like
    // extraction, after the movement writers — attached/physics-driven
    // emitters must step from this tick's transforms.
    auto particles = std::make_shared<ParticleWorldState>();
    particles->Assets = EngineCore::GetInstance().TryGetAssetManager();
    // The emitters simulate on the job workers beside the far placement and the mesh part of extraction, which joins
    // them behind it.
    schedule.Add<ParticleSimulationSystem>(kParticles, SystemPhase::Extraction, 6,
        {kHierarchyLate, kNativePostSimulation}, particles, ParticleUpdateEnd::AtFirstReader);
    // After the probe too: a probe that changes its world arms its capture view for this frame's extraction.
    schedule.Add<RenderExtractionSystem>(kExtract, SystemPhase::Extraction, 6,
        {kHierarchyLate, kMorph, kHlodSelect, kNativePostSimulation, kFarPlacement, kParticles, kSkyEnv,
         kReflectionProbe, ECS::OptionalDependency("WindPoses")},
        renderServices, particles);
    // Neither of the two makes or destroys a physics body, against which the emitters cast their rays.
    schedule.EndUpdateAfter(kParticles, kExtract, {kFarPlacement});

    // The scene TLAS has no per-frame system: its consumers bring it current
    // on demand (Scene/SceneTlas.h, RequestCurrent).

    schedule.Add<CameraSystem>(kCamera, SystemPhase::Camera, 0, {}, renderServices);

    // The sky after the camera, and after the other writers of a light's intensity (value curves and
    // timeline tracks), so the intensity a sky curve writes into its sun light is the frame's last.
    schedule.Add<SkyEnvironmentSystem>(kSkyEnv, SystemPhase::Camera, 1, {kCamera, kCurve, kTimelinePlayback},
                                       renderServices);
    // The probe and the volume read the poses that the frame draws, so they run after the late hierarchy pass. The
    // wave of that edge also holds the native hook: it runs with no other system and sorts first by its phase, so
    // both read what the hook wrote.
    schedule.Add<ReflectionProbeSystem>(
        kReflectionProbe, SystemPhase::Camera, 3, {kCamera, kSkyEnv, kHierarchyLate}, renderServices);
    // Opt-in ambient floor, chained AFTER the probe system. SkyEnvironment,
    // ReflectionProbe and this system all call RenderServices::EnsureFeature on
    // first touch; EnsureFeature is internally synchronized, so sharing a wave
    // with them is safe and this edge is a candidate for relaxation back to
    // {kCamera}. It stands because relaxing it is an ordering change, not just
    // a lock removal: all three write the same IBL feature, and nothing else
    // establishes that the probe's writes land before this system's ambient
    // push. Chaining costs nothing: this is a pure CPU push into the IBL
    // feature that UploadEnvData reads later during record.
    schedule.Add<AmbientLightSystem>(kAmbientLight, SystemPhase::Camera, 4, {kReflectionProbe}, renderServices);
    // DDGI volume extraction touches no IBL feature state, so it carries no ordering edge to the
    // Sky/ReflectionProbe/AmbientLight chain above.
    schedule.Add<DDGIVolumeSystem>(kDDGIVolume, SystemPhase::Camera, 4, {kCamera, kHierarchyLate}, renderServices);

    // RenderGraphBuild builds the per-view batch keys and finalizes the material
    // buffers. The host calls RenderServices::BuildFrameGraph later, in its render step.
    // It reads what the other systems produced, so it runs after every system that
    // this builder registers. A system added after the plan is built runs in a later wave.
    schedule.Add<RenderGraphBuildSystem>(kRG, SystemPhase::Render, 0, {kCamera, kExtract}, renderServices);
    schedule.RunAfterAllOthers(kRG);
}

} } // namespace GameEngine::Engine::Renderer
