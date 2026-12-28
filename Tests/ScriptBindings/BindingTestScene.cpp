// A physics scene for the managed binding tests (Managed/BindingTests), which call the generated
// Physics binding through the real GameEngine.Native in a dotnet test host. That host has no frame
// loop and no scene file, so these exports build what play mode would: box bodies whose user data is
// their entity, entities with a PhysicsBody that names them, a character, and the steps. Close does what leaving
// play mode does to physics: it shuts the physics world down. LoadRenderLayerNames reads a project's
// render layer names, as the editor's project open does. The navigation exports make a surface entity
// and read back what the generated Navigation calls asked of it, bake a grid surface over level ground,
// place an agent on it and run the frames that solve its path. RetireEntitySlots gives out and takes
// back slots, so the next entity has a high index and a later version. DeriveHierarchyState runs the pass that finds
// the entities under one that is off. DispatchTimelineMethod delivers
// a timeline method event, as a playing timeline does. The AI exports add AI entities that run two
// state-tree programs with fixed GUIDs or a program that a test compiles, read an input and its C# twin, run
// the AI ticks of the scene world, give a native command that destroys an entity at once, run the AI of a world of
// its own, and register and retire a native command as the load of a C++ module does. MountPackedFile mounts a
// packed file of one or more files at the asset root, as an exported game mounts its content. RegisterPackage
// registers a package's folder by its alias.
#include "BindingTestExports.h"

#include "AIECS/AiRegistry.h"
#include "AIECS/AiScriptTask/AiScriptArgumentBytes.h"
#include "AIECS/AiSignal.h"
#include "AIECS/AiStateTreeProgram.h"
#include "AIECS/AiTaskContext.h"
#include "AIECS/AiTestWorld.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeAsset.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiCells/AiCellsSmall.h"
#include "AIECS/Components/AiEntityParameters.h"
#include "AssetCore/GUID.h"
#include "Assets/AudioAsset.h"
#include "Audio/AudioSystem.h"
#include "AudioOutputProbe.h"
#include "AudioTestTone.h"
#include "Assets/AssetManager.h"
#include "Core/Engine.h"
#include "FileSystem/Content/ContentArchiveWriter.h"
#include "FileSystem/Content/ContentSources.h"
#include "ECS/DisabledInHierarchySystem.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/SimulationClock.h"
#include "Engine/Rendering/RenderLayerNames.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/TimelinePlayback.h"
#include "Engine/Settings/PlayerSettings.h"
#include "Engine/Settings/PlayerSettingsHost.h"
#include "Input/InputSystem.h"
#include "Physics/PhysicsWorld.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/PhysicsEntityEventCallbacks.h"
#include "PhysicsECS/PhysicsWorldService.h"
#include "PhysicsECS/Systems/CharacterControllerSystem.h"
#include "Components/Transform.h"
#include "Components/Navigation/NavigationAgent.h"
#include "Components/Navigation/NavigationSurface.h"
#include "PathfindingECS/NavigationService.h"
#include "PathfindingECS/Systems/NavigationPathfindingSystem.h"
#include "PathfindingECS/Systems/NavigationSurfaceSystem.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/Components/PlaneColliderShape.h"
#include "Scripting/AiNamesABI.h"
#include "Scripting/ScriptingABI.h"
#include "Types/FlatMap.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

using namespace GameEngine;
using GameEngine::BindingTests::SceneWorld;

namespace
{

// The longest time a grid bake of the scene can take before the bake export reports a failure.
constexpr std::chrono::seconds kBakeTimeout{10};

// Runtime input owned by the input binding tests while open.
std::unique_ptr<Input::InputSystem> s_InputSystem;

} // namespace

/// Starts the physics world, as entering play mode does. 0 on success, -1 before the engine runs (a
/// generated call starts it).
GE_TEST_SCENE_EXPORT int GE_TestScene_Open()
{
    if (SceneWorld() == nullptr)
        return -1;
    Physics::PhysicsWorldSettings settings{};
    settings.numThreads = 1;
    PhysicsECS::PhysicsWorldService::Initialize(settings, nullptr);
    PhysicsECS::PhysicsEntityEventCallbacks::NotifyWorldStateChanged();
    return 0;
}

/// Adds a box of the given half extents at a position, with its entity in the scene world. `kind` is 0
/// for a static box, 1 for a dynamic one, 2 for a static trigger. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_AddBox(float x, float y, float z, float halfX, float halfY, float halfZ, int kind,
                                             GE_ECS_Entity* outEntity)
{
    ECS::World* world = SceneWorld();
    Physics::PhysicsWorld* physics = PhysicsECS::PhysicsWorldService::TryGet();
    if (world == nullptr || physics == nullptr || outEntity == nullptr)
        return -1;

    const ECS::EntityHandle entity = world->CreateEntity();
    Physics::BoxShapeDef box{};
    box.halfExtents = Physics::Vector3(halfX, halfY, halfZ);
    Physics::BodySettings settings{};
    settings.shape = physics->CreateShape(box);
    settings.position = Physics::WorldPosition{x, y, z};
    const bool dynamic = kind == 1;
    settings.motionType = dynamic ? Physics::MotionType::Dynamic : Physics::MotionType::Static;
    settings.layer = dynamic ? Physics::Layers::Dynamic : Physics::Layers::Static;
    settings.isSensor = kind == 2;
    settings.restitution = 0.0f;
    settings.userData = entity.Bits();
    const Physics::BodyHandle body = physics->CreateBody(settings);
    if (!body.IsValid())
        return -1;

    Components::PhysicsBody component{};
    component.motionType = settings.motionType;
    component.shape = settings.shape;
    component.body = body;
    component.initialized = true;
    world->AddComponentImmediate(entity, component);
    *outEntity = static_cast<GE_ECS_Entity>(entity.Bits());
    return 0;
}

/// Adds a character with the dynamic motor at (x, y, z), with its entity in the scene world, and makes its
/// character as the controller system does in play mode. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_AddCharacter(float x, float y, float z, GE_ECS_Entity* outEntity)
{
    ECS::World* world = SceneWorld();
    if (world == nullptr || PhysicsECS::PhysicsWorldService::TryGet() == nullptr || outEntity == nullptr)
        return -1;

    const ECS::EntityHandle entity = world->CreateEntity();
    Components::Transform transform{};
    transform.Position = Mathematics::WorldPosition{x, y, z};
    world->AddComponentImmediate(entity, transform);
    Components::WorldTransform worldTransform{};
    worldTransform.Position = transform.Position;
    world->AddComponentImmediate(entity, worldTransform);
    Components::CharacterController controller{};
    controller.motor = Physics::CharacterMotor::Dynamic;
    world->AddComponentImmediate(entity, controller);

    PhysicsECS::CharacterControllerSystem characters;
    characters.Update(*world, 1.0f / 60.0f);
    if (!world->GetComponent<Components::CharacterController>(entity)->initialized)
        return -1;
    *outEntity = static_cast<GE_ECS_Entity>(entity.Bits());
    return 0;
}

/// Creates `count` entities in the scene world and destroys them in the order of creation. The free list is a stack,
/// so the next entity takes the slot with the highest index, at version 2. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_RetireEntitySlots(uint32_t count)
{
    ECS::World* world = SceneWorld();
    if (world == nullptr)
        return -1;
    const std::vector<ECS::EntityHandle> entities = world->CreateBatchHandle(count);
    if (entities.size() != count)
        return -1;
    world->DestroyEntitiesImmediate(entities);
    return 0;
}

/// Writes a packed file at `archivePath` (UTF-8) that holds `size` bytes at each path of `entries` (UTF-8 paths under
/// the asset root, separated by '\n'), and mounts it alone at the asset root, as an exported game mounts its content.
/// A null `archivePath` unmounts. 0 on success, -1 before the engine runs or when the write or the mount fails.
GE_TEST_SCENE_EXPORT int GE_TestScene_MountPackedFile(const char* archivePath, const char* entries,
                                                      const uint8_t* bytes, int32_t size)
{
    if (archivePath == nullptr)
    {
        FileSystem::MountContent({});
        return 0;
    }
    AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager();
    if (assetManager == nullptr || entries == nullptr || size < 0 || (bytes == nullptr && size > 0))
        return -1;
    FileSystem::ContentArchiveWriter writer;
    const std::string_view paths = entries;
    for (const std::string_view entry : Split(paths, '\n'))
        writer.Add(std::string(entry), {std::vector<std::uint8_t>(bytes, bytes + size)});
    std::string error;
    const std::filesystem::path archive = PathFromUtf8(archivePath);
    FileSystem::ContentSources sources;
    if (!writer.Write(archive, error) || !sources.AddArchive(archive, assetManager->GetAssetRoot(), error))
        return -1;
    FileSystem::MountContent(std::move(sources));
    return 0;
}

/// Registers the folder `root` (UTF-8) as a package of the alias `alias`, as the editor registers a project's
/// package; a null `root` begins to retire the package. 0 on success, -1 before the engine runs or on a refusal.
GE_TEST_SCENE_EXPORT int GE_TestScene_RegisterPackage(const char* alias, const char* root)
{
    AssetManager* assetManager = EngineCore::GetInstance().TryGetAssetManager();
    if (assetManager == nullptr || alias == nullptr)
        return -1;
    if (root == nullptr)
        return assetManager->BeginUnregisterSource(alias) ? 0 : -1;
    AssetSourceDesc source;
    source.Alias = alias;
    source.Root = PathFromUtf8(root);
    source.RequiresScan = false;
    return assetManager->RegisterSource(source) ? 0 : -1;
}

/// Delivers one timeline method event named `methodName` (UTF-8) for `entity`, as a playing timeline does, to the
/// managed listener and the native callbacks. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_DispatchTimelineMethod(GE_ECS_Entity entity, const char* methodName)
{
    ECS::World* world = SceneWorld();
    if (world == nullptr || methodName == nullptr)
        return -1;
    Animation::TimelineMethodEvent event{};
    event.MethodName = methodName;
    Engine::Renderer::DispatchTimelineMethodEvents(*world, ECS::EntityHandle::FromBits(entity), {event});
    return 0;
}

/// Runs the frame's hierarchy pass on the scene world: each entity under one that is off is then off in the hierarchy.
/// 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_DeriveHierarchyState()
{
    ECS::World* world = SceneWorld();
    if (world == nullptr)
        return -1;
    ECS::DisabledInHierarchySystem{}.Update(*world, 0.0f);
    return 0;
}

/// Runs `steps` physics steps of 1/60 s, which deliver the events. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_Step(int steps)
{
    Physics::PhysicsWorld* physics = PhysicsECS::PhysicsWorldService::TryGet();
    if (physics == nullptr)
        return -1;
    for (int i = 0; i < steps; ++i)
        physics->Step(1.0f / 60.0f, 1);
    return 0;
}

/// Shuts the physics world down, as leaving play mode does, which ends every event subscription.
GE_TEST_SCENE_EXPORT int GE_TestScene_Close()
{
    if (PhysicsECS::PhysicsWorldService::IsInitialized())
        PhysicsECS::PhysicsWorldService::Shutdown();
    return 0;
}

/// Makes the render layer names of the project at `projectRoot` (UTF-8; its .Editor/ProjectSettings.json) the names
/// a script finds, as the editor's project open does. An empty root clears them. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_LoadRenderLayerNames(const char* projectRoot)
{
    if (projectRoot == nullptr)
        return -1;
    const std::u8string root(reinterpret_cast<const char8_t*>(projectRoot));
    Rendering::SetRenderLayerNames(Rendering::RenderLayerNames::Load(std::filesystem::path(root)));
    return 0;
}

/// Adds an entity to the scene world with a NavigationSurface in Mesh mode (`kind` 0), in Grid mode
/// (1), or with none (2), and starts the navigation service a surface needs. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_AddNavigationSurface(int kind, GE_ECS_Entity* outEntity)
{
    ECS::World* world = SceneWorld();
    if (world == nullptr || outEntity == nullptr)
        return -1;
    if (!PathfindingECS::NavigationService::IsInitialized())
        PathfindingECS::NavigationService::Initialize();
    const ECS::EntityHandle entity = world->CreateEntity();
    if (kind != 2)
    {
        Components::NavigationSurface surface{};
        surface.Mode = kind == 1 ? Components::NavigationSurfaceMode::Grid : Components::NavigationSurfaceMode::Mesh;
        world->AddComponentImmediate(entity, surface);
    }
    *outEntity = static_cast<GE_ECS_Entity>(entity.Bits());
    return 0;
}

/// Whether a bake was asked of the surface on `entity`: 1 or 0, -1 when it has none.
GE_TEST_SCENE_EXPORT int GE_TestScene_NavigationBakeRequested(GE_ECS_Entity entity)
{
    ECS::World* world = SceneWorld();
    const auto* surface =
        world ? world->GetComponent<Components::NavigationSurface>(ECS::EntityHandle::FromBits(entity)) : nullptr;
    return surface ? (surface->BakeRequested ? 1 : 0) : -1;
}

/// Takes the boxes MarkDirty queued for the scene world and writes the last one queued for `entity` as
/// min X, min Z, max X, max Z, in double. The number of boxes queued for it.
GE_TEST_SCENE_EXPORT int GE_TestScene_TakeNavigationDirtyBoxes(GE_ECS_Entity entity, double* outBox)
{
    ECS::World* world = SceneWorld();
    if (world == nullptr || outBox == nullptr)
        return -1;
    std::vector<PathfindingECS::NavigationDirtyBox> boxes;
    PathfindingECS::NavigationService::TakeDirtyBoxes(world->GetWorldId(), boxes);
    int count = 0;
    for (const PathfindingECS::NavigationDirtyBox& box : boxes)
    {
        if (box.Surface != ECS::EntityHandle::FromBits(entity))
            continue;
        ++count;
        outBox[0] = box.Box.Min.X;
        outBox[1] = box.Box.Min.Z;
        outBox[2] = box.Box.Max.X;
        outBox[3] = box.Box.Max.Z;
    }
    return count;
}

/// Adds level ground at y = 0 and a grid NavigationSurface of 16 x 16 cells of 1 m from the origin over
/// it, and bakes the surface. 0 on success, -1 when the bake fails, -2 when the bake does not end in
/// kBakeTimeout.
GE_TEST_SCENE_EXPORT int GE_TestScene_AddBakedNavigationGrid(GE_ECS_Entity* outSurface)
{
    ECS::World* world = SceneWorld();
    if (world == nullptr || outSurface == nullptr)
        return -1;
    if (!PathfindingECS::NavigationService::IsInitialized())
        PathfindingECS::NavigationService::Initialize();

    const ECS::EntityHandle ground = world->CreateEntity();
    Components::PhysicsBody body{};
    body.motionType = Physics::MotionType::Static;
    world->AddComponentImmediate(ground, body);
    world->AddComponentImmediate(ground, Components::PhysicsCollider{});
    world->AddComponentImmediate(ground, Components::PlaneColliderShape{});
    world->AddComponentImmediate(ground, Components::Transform{});
    world->AddComponentImmediate(ground, Components::WorldTransform{});

    const ECS::EntityHandle entity = world->CreateEntity();
    Components::NavigationSurface surface{};
    surface.Mode = Components::NavigationSurfaceMode::Grid;
    surface.CellSize = 1.0f;
    surface.FitBounds = false;
    surface.Center = {8.0f, 0.0f, 8.0f};
    surface.Extent = {8.0f, 1.0f, 8.0f};
    world->AddComponentImmediate(entity, surface);
    // The bake runs on the engine's job pool, and a later update of the same system publishes it. The
    // destruction of the system cancels its bake, so one system updates until the bake ends.
    PathfindingECS::NavigationSurfaceSystem surfaces;
    const auto deadline = std::chrono::steady_clock::now() + kBakeTimeout;
    do
    {
        surfaces.Update(*world, 1.0f / 60.0f);
        const auto* baked = world->GetComponent<Components::NavigationSurface>(entity);
        if (baked == nullptr || baked->BakePhase == Components::NavigationBakePhase::Failed)
            return -1;
        if (baked->BakePhase == Components::NavigationBakePhase::Baked)
        {
            *outSurface = static_cast<GE_ECS_Entity>(entity.Bits());
            return 0;
        }
        std::this_thread::yield();
    } while (std::chrono::steady_clock::now() < deadline);
    return -2;
}

/// Adds a NavigationAgent standing at (x, 0, z) that walks the surface on `surface`. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_AddNavigationAgent(GE_ECS_Entity surface, float x, float z,
                                                         GE_ECS_Entity* outAgent)
{
    ECS::World* world = SceneWorld();
    if (world == nullptr || outAgent == nullptr)
        return -1;
    const ECS::EntityHandle entity = world->CreateEntity();
    Components::NavigationAgent agent{};
    agent.Surface = ECS::EntityHandle::FromBits(surface);
    world->AddComponentImmediate(entity, agent);
    Components::Transform transform{};
    transform.Position = Mathematics::WorldPosition{x, 0.0, z};
    world->AddComponentImmediate(entity, transform);
    Components::WorldTransform worldTransform{};
    worldTransform.Position = transform.Position;
    world->AddComponentImmediate(entity, worldTransform);
    *outAgent = static_cast<GE_ECS_Entity>(entity.Bits());
    return 0;
}

/// Runs `frames` frames of the navigation path solves, which answer the requests of the agents. 0 on
/// success.
GE_TEST_SCENE_EXPORT int GE_TestScene_StepNavigation(int frames)
{
    ECS::World* world = SceneWorld();
    if (world == nullptr || !PathfindingECS::NavigationService::IsInitialized())
        return -1;
    static PathfindingECS::NavigationPathfindingSystem paths;
    for (int i = 0; i < frames; ++i)
        paths.Update(*world, 1.0f / 60.0f);
    return 0;
}

/// Gives the scene world a new clock: tick 0, the default step, step cap and time scale, and no pause.
/// 0 on success, -1 before the engine runs (a generated call starts it).
GE_TEST_SCENE_EXPORT int GE_TestScene_ResetClock()
{
    ECS::World* world = SceneWorld();
    if (world == nullptr)
        return -1;
    world->GetSimulationClock() = ECS::SimulationClock{};
    return 0;
}

/// Runs one frame of `frameSeconds` on the scene world's clock and begins each step it gives, as the
/// frame's system pass does. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_AdvanceClock(double frameSeconds)
{
    ECS::World* world = SceneWorld();
    if (world == nullptr)
        return -1;
    ECS::SimulationClock& clock = world->GetSimulationClock();
    clock.Advance(frameSeconds);
    while (clock.BeginStep())
    {
    }
    return 0;
}

/// Attaches a runtime InputSystem to the engine for managed input binding tests. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_OpenInput()
{
    EngineCore& engine = EngineCore::GetInstance();
    if (!engine.IsInitialized())
        return -1;
    s_InputSystem = std::make_unique<Input::InputSystem>();
    engine.SetRuntimeInput(s_InputSystem.get());
    return 0;
}

/// Detaches and destroys the test InputSystem so later tests see no runtime input. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_CloseInput()
{
    EngineCore& engine = EngineCore::GetInstance();
    if (engine.IsInitialized())
        engine.SetRuntimeInput(nullptr);
    s_InputSystem.reset();
    return 0;
}

/// Sets one gamepad slot's connection state and axis values on the test InputSystem. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_SetGamepadState(int gamepadIndex, const float* axes, int axisCount, int connected)
{
    if (s_InputSystem == nullptr)
        return -1;
    s_InputSystem->OnGamepadState(gamepadIndex, axes, axisCount, connected != 0);
    return 0;
}

/// Sets one gamepad button state on the test InputSystem. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_SetGamepadButton(int gamepadIndex, int button, int down)
{
    if (s_InputSystem == nullptr)
        return -1;
    s_InputSystem->OnGamepadButton(gamepadIndex, button, down != 0);
    return 0;
}

namespace
{

struct PlayerSettingsTestFixture
{
    std::unique_ptr<Engine::Renderer::RenderServices> Renderer;
    int WindowWidth = 1280;
    int WindowHeight = 720;
    int ResizeCount = 0;
};

PlayerSettingsTestFixture& PlayerSettingsFixture()
{
    static PlayerSettingsTestFixture s_Fixture;
    return s_Fixture;
}

} // namespace

/// Resets PlayerSettings to deterministic shipped values (TAA, 4x MSAA cap, 1280x720 window) and
/// attaches a device-less RenderServices and fake window so managed tests can observe Apply.
GE_TEST_SCENE_EXPORT int GE_TestScene_ResetPlayerSettings()
{
    EngineCore& engine = EngineCore::GetInstance();
    if (!engine.IsInitialized())
        return -1;
    PlayerSettingsTestFixture& fixture = PlayerSettingsFixture();
    fixture.Renderer = std::make_unique<Engine::Renderer::RenderServices>();
    fixture.WindowWidth = 1280;
    fixture.WindowHeight = 720;
    fixture.ResizeCount = 0;

    Settings::PlayerQualitySettings shippedQuality;
    shippedQuality.AntiAliasing = Engine::Renderer::AntiAliasingMode::TAA;
    shippedQuality.MsaaSamples = 4u;
    Settings::PlayerDisplaySettings shippedDisplay{1280u, 720u};
    Settings::PlayerSettings& settings = engine.GetPlayerSettings();
    Settings::PlayerSettingsHost::SetShippedValues(settings, shippedQuality, shippedDisplay, {4u, false});
    Settings::PlayerSettingsHost::SetTargets(
        settings,
        []
        {
            PlayerSettingsTestFixture& current = PlayerSettingsFixture();
            Settings::PlayerSettingsTargets targets;
            if (current.Renderer != nullptr)
                targets.Renderers.push_back(current.Renderer.get());
            targets.GetWindowSize = [](int& width, int& height)
            {
                const PlayerSettingsTestFixture& state = PlayerSettingsFixture();
                width = state.WindowWidth;
                height = state.WindowHeight;
            };
            targets.SetWindowSize = [](int width, int height)
            {
                PlayerSettingsTestFixture& state = PlayerSettingsFixture();
                state.WindowWidth = width;
                state.WindowHeight = height;
                ++state.ResizeCount;
            };
            return targets;
        });
    fixture.Renderer->SetDefaultAntiAliasingMode(shippedQuality.AntiAliasing);
    fixture.Renderer->SetDefaultMSAASampleCount(shippedQuality.MsaaSamples);
    return 0;
}

/// Simulates the player dragging the fake window to (`width`, `height`) without calling SetDisplay.
GE_TEST_SCENE_EXPORT int GE_TestScene_SetPlayerSettingsWindowSize(int width, int height)
{
    PlayerSettingsTestFixture& fixture = PlayerSettingsFixture();
    fixture.WindowWidth = width;
    fixture.WindowHeight = height;
    return 0;
}

/// Reads back the quality and display values applied to the fixture's renderer and fake window.
GE_TEST_SCENE_EXPORT int GE_TestScene_GetPlayerSettingsAppliedState(
    uint8_t* outAntiAliasing, uint32_t* outMsaaSamples, uint8_t* outFxaaQuality, uint8_t* outRenderScaleMode,
    float* outRenderScale, float* outTargetFps, float* outLodErrorBudgetPx, int* outWindowWidth, int* outWindowHeight,
    int* outWindowResizeCount)
{
    if (outAntiAliasing == nullptr || outMsaaSamples == nullptr || outFxaaQuality == nullptr ||
        outRenderScaleMode == nullptr || outRenderScale == nullptr || outTargetFps == nullptr ||
        outLodErrorBudgetPx == nullptr || outWindowWidth == nullptr || outWindowHeight == nullptr ||
        outWindowResizeCount == nullptr)
        return -1;
    const PlayerSettingsTestFixture& fixture = PlayerSettingsFixture();
    if (fixture.Renderer == nullptr)
        return -1;
    *outAntiAliasing = static_cast<uint8_t>(fixture.Renderer->GetDefaultAntiAliasingMode());
    *outMsaaSamples = fixture.Renderer->GetDefaultMSAASampleCount();
    *outFxaaQuality = static_cast<uint8_t>(fixture.Renderer->GetFxaaQuality());
    *outRenderScaleMode = static_cast<uint8_t>(fixture.Renderer->GetDynamicResolutionMode());
    *outRenderScale = fixture.Renderer->GetDefaultRenderScale();
    const float targetGpuMs = fixture.Renderer->GetDynamicResolutionConfig().TargetGpuMs;
    *outTargetFps = targetGpuMs > 0.0f ? 1000.0f / targetGpuMs : 0.0f;
    *outLodErrorBudgetPx = fixture.Renderer->GetLODErrorBudgetPx();
    *outWindowWidth = fixture.WindowWidth;
    *outWindowHeight = fixture.WindowHeight;
    *outWindowResizeCount = fixture.ResizeCount;
    return 0;
}

namespace
{

// The programs of the AI exports. Watch: Idle holds until the BindingTest.Alarm event or the Gate entered signal,
// then Alert holds. The GUIDs of the programs are those of Managed/BindingTests/AiBindingTests.cs.
constexpr const char* kAiGuardTree = R"({ "root": { "id": 1, "name": "Guard", "tasks": ["BindingTest.Hold"] } })";
constexpr const char* kAiWatchTree = R"({ "root": { "id": 1, "name": "Watch", "children": [
    { "id": 2, "name": "Idle", "tasks": ["BindingTest.Hold"],
      "transitions": [ { "to": 3, "on": "event", "event": "BindingTest.Alarm" },
                       { "to": 3, "on": "signal", "signal": "9d4e2b13-5c6a-4f70-b81d-0e1f2a3b4c5d" } ] },
    { "id": 3, "name": "Alert", "tasks": ["BindingTest.Hold"] } ] } })";
constexpr const char* kAiGuardId = "1a7e3c90-4b2d-4e61-9f08-7c6b5a493827";
constexpr const char* kAiWatchId = "6c1f0a52-3b7e-4d90-8a1c-2e3f4a5b6c7d";
constexpr const char* kAiGateEnteredId = "9d4e2b13-5c6a-4f70-b81d-0e1f2a3b4c5d";

AIECS::AiTaskStatus HoldAiTask(AIECS::AiTaskContext&)
{
    return AIECS::AiTaskStatus::Running;
}

// The native twin of AiGeneratedTask of the C# tests: it rests for 3 AI ticks from its Enter, then succeeds.
constexpr uint32 kCountTicks = 3;

void EnterCountAiTask(AIECS::AiTaskContext& context)
{
    context.GetMemory()[0] = context.GetTick() + kCountTicks;
}

AIECS::AiTaskStatus TickCountAiTask(AIECS::AiTaskContext& context)
{
    return context.GetTick() >= context.GetMemory()[0] ? AIECS::AiTaskStatus::Succeeded : AIECS::AiTaskStatus::Running;
}

// The entity that the task BindingTest.DestroyTarget destroys at once, through its native command; none when not set.
ECS::EntityHandle s_DestroyTarget;
uint16 s_DestroyCommand = AIECS::AiRegistry::kNoId;

// A native command that destroys its target at once, as a native command function may.
void ApplyDestroyAiTarget(ECS::World& world, ECS::EntityHandle, const AIECS::AiCommand& command)
{
    if (world.IsValid(command.Target))
        world.DestroyEntityImmediate(command.Target);
}

AIECS::AiTaskStatus TickDestroyAiTarget(AIECS::AiTaskContext& context)
{
    if (s_DestroyTarget.IsValid())
        context.IssueCommand({s_DestroyTarget, 0, s_DestroyCommand});
    return AIECS::AiTaskStatus::Running;
}

// The sum of the numbers of the orders of the native command BindingTest.Eat, which a C# task gives by its name.
int32 s_Eaten = 0;

void ApplyEatAi(ECS::World&, ECS::EntityHandle, const AIECS::AiCommand& command)
{
    s_Eaten += command.Argument;
}

// The C++ module whose load GE_TestScene_RegisterAiModuleCommand stands for.
constexpr std::string_view kAiTestModule = "BindingTest.Module";

// The command that the task BindingTest.GiveCommand gives at each tick.
uint16 s_GivenCommand = AIECS::AiRegistry::kNoId;

AIECS::AiTaskStatus TickGiveAiCommand(AIECS::AiTaskContext& context)
{
    context.IssueCommand({context.GetAgent(), 0, s_GivenCommand});
    return AIECS::AiTaskStatus::Running;
}

// Compiles `text` into the engine's registry with the stable id `stableId`.
uint16 CompileAiProgram(const char* text, const char* stableId)
{
    AIECS::AiStateTreeData data;
    std::string error;
    if (!AIECS::ParseAiStateTree(text, data, error))
        return Components::AiAgent::kNoProgram;
    data.StableId = GUID(stableId);
    return AIECS::AiRegistry::Get().CompileStateTree(data);
}

struct AiPrograms
{
    uint16 Guard = Components::AiAgent::kNoProgram;
    uint16 Watch = Components::AiAgent::kNoProgram;
};

// Registers the task, the event and the signal that the programs name, then compiles Guard and Watch.
AiPrograms CompileAiPrograms()
{
    AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
    registry.RegisterTask({.Tick = &HoldAiTask, .Name = "BindingTest.Hold"});
    registry.RegisterEventType("BindingTest.Alarm");
    const AIECS::AiSignal signals[] = {{GUID(kAiGateEnteredId), "Gate entered"}};
    registry.SetSignals(signals);
    return {CompileAiProgram(kAiGuardTree, kAiGuardId), CompileAiProgram(kAiWatchTree, kAiWatchId)};
}

// The programs Guard and Watch, compiled at the first call with the names that they use.
const AiPrograms& Programs()
{
    static const AiPrograms s_Programs = CompileAiPrograms();
    return s_Programs;
}

// The value of the twin inputs of an entity: its index times a quarter plus its version. The C# twin of
// Managed/BindingTests/AiScriptNamesBindingTests.cs computes the same.
void ReadTwinNative(const ECS::World&, std::span<const ECS::EntityHandle> agents, std::span<float32> out)
{
    for (size_t index = 0; index < agents.size(); ++index)
        out[index] = static_cast<float32>(agents[index].Index) * 0.25f + static_cast<float32>(agents[index].Version);
}

void ReadHalf(const ECS::World&, std::span<const ECS::EntityHandle>, std::span<float32> out)
{
    std::fill(out.begin(), out.end(), 0.5f);
}

// The names of the C# tests' programs, registered with the names of Guard and Watch at the first call.
bool RegisterAiTestNames()
{
    (void)Programs();
    AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
    registry.RegisterInput(&ReadTwinNative, AIECS::AiCallThreading::CallingThread, "BindingTest.TwinNative");
    registry.RegisterInput(&ReadHalf, AIECS::AiCallThreading::JobThreads, "BindingTest.Half");
    registry.RegisterTask(
        {.Enter = &EnterCountAiTask, .Tick = &TickCountAiTask, .Name = "BindingTest.Count", .MemoryCells = 1});
    s_DestroyCommand = registry.RegisterCommand(&ApplyDestroyAiTarget, {});
    registry.RegisterCommand(&ApplyEatAi, "BindingTest.Eat");
    registry.RegisterTask({.Tick = &TickDestroyAiTarget, .Name = "BindingTest.DestroyTarget"});
    registry.RegisterTask({.Tick = &TickGiveAiCommand, .Name = "BindingTest.GiveCommand"});
    return true;
}

// The twin program: an option for the native twin input, then one for its C# twin.
constexpr const char* kAiTwinTree = R"({ "root": { "id": 1, "name": "Twin", "policy": "utility", "children": [
    { "id": 2, "name": "Native", "tasks": ["BindingTest.Hold"],
      "option": { "considerations": [ { "input": "BindingTest.TwinNative", "curve": { "preset": "linear" } } ] } },
    { "id": 3, "name": "Managed", "tasks": ["BindingTest.Hold"],
      "option": { "considerations": [ { "input": "BindingTest.Cs.Twin", "curve": { "preset": "linear" } } ] } } ] } })";

// The AI systems of the engine's registry, which the AI exports run on the scene world.
ECS::SystemManager& AiSystems()
{
    static ECS::SystemManager s_Systems;
    static const bool s_Scheduled = (AIECS::AiTestWorld::AddAiSchedule(AIECS::AiRegistry::Get(), s_Systems), true);
    (void)s_Scheduled;
    return s_Systems;
}

} // namespace

/// Adds an AI entity to the scene world that runs Guard (`program` 0) or Watch (1). The first call compiles both.
/// 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_AddAiMover(int program, GE_ECS_Entity* outMover)
{
    ECS::World* world = SceneWorld();
    if (world == nullptr || outMover == nullptr || program < 0 || program > 1)
        return -1;
    const AiPrograms& programs = Programs();
    Components::AiAgent agent;
    agent.Program = program == 0 ? programs.Guard : programs.Watch;
    if (agent.Program == Components::AiAgent::kNoProgram)
        return -1;
    *outMover = static_cast<GE_ECS_Entity>(world->Create(agent).GetHandle().Bits());
    return 0;
}

/// Runs `ticks` AI ticks of the scene world, as the simulation steps of play mode do. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_StepAi(int ticks)
{
    ECS::World* world = SceneWorld();
    if (world == nullptr)
        return -1;
    static uint32 s_LastTick = AIECS::AiTestWorld::kNoTick;
    for (int tick = 0; tick < ticks; ++tick)
        s_LastTick = AIECS::AiTestWorld::StepSchedule(AiSystems(), *world, s_LastTick);
    return 0;
}

/// Compiles the state-tree program `text` (UTF-8 JSON) into the engine's registry and writes its id. The program can
/// name the tasks BindingTest.Hold, BindingTest.Count, BindingTest.DestroyTarget and BindingTest.GiveCommand, the inputs
/// BindingTest.TwinNative and BindingTest.Half, and the names that C# code registered. 0 on success, -1 when the registry refuses the program.
GE_TEST_SCENE_EXPORT int GE_TestScene_CompileAiTree(const char* text, int* outProgram)
{
    static const bool s_Registered = RegisterAiTestNames();
    (void)s_Registered;
    if (text == nullptr || outProgram == nullptr)
        return -1;
    AIECS::AiStateTreeData data;
    std::string error;
    if (!AIECS::ParseAiStateTree(text, data, error))
        return -1;
    const uint16 program = AIECS::AiRegistry::Get().CompileStateTree(data);
    if (program == Components::AiAgent::kNoProgram)
        return -1;
    *outProgram = program;
    return 0;
}

/// Adds an AI entity to the scene world that runs the program `program` of GE_TestScene_CompileAiTree, with the small
/// cell class, which holds the task memory of the tests' tasks. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_AddAiProgramMover(int program, GE_ECS_Entity* outMover)
{
    ECS::World* world = SceneWorld();
    if (world == nullptr || outMover == nullptr || program < 0 || program > 0xFFFF)
        return -1;
    Components::AiAgent agent;
    agent.Program = static_cast<uint16>(program);
    *outMover = static_cast<GE_ECS_Entity>(world->Create(agent, Components::AiCellsSmall{}).GetHandle().Bits());
    return 0;
}

/// Adds `count` entities to the scene world and reads the input BindingTest.TwinNative into `outNative` and its C# twin
/// BindingTest.Cs.Twin into `outManaged` for them, through the registry as the AI does. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_ReadAiTwinColumns(uint32_t count, float* outNative, float* outManaged)
{
    ECS::World* world = SceneWorld();
    int program = 0;
    if (world == nullptr || outNative == nullptr || outManaged == nullptr ||
        GE_TestScene_CompileAiTree(kAiTwinTree, &program) != 0)
        return -1;
    const AIECS::AiStateTreeProgram* twin = AIECS::AiRegistry::Get().FindStateTree(static_cast<uint16>(program));
    if (twin == nullptr || twin->Inputs.size() != 2)
        return -1;
    const std::vector<ECS::EntityHandle> agents = world->CreateBatchHandle(count);
    AIECS::AiRegistry::Get().ReadInput(twin->Inputs[0], *world, agents, std::span(outNative, count));
    AIECS::AiRegistry::Get().ReadInput(twin->Inputs[1], *world, agents, std::span(outManaged, count));
    return 0;
}

/// Adds `count` entities to the scene world, writes them to `outEntities`, and reads the input named `input` (UTF-8)
/// for them into `outValues`, through the registry as the AI does. 0 on success, -1 when no loaded code registers the
/// input.
GE_TEST_SCENE_EXPORT int GE_TestScene_ReadAiInputColumn(const char* input, uint32_t count, float* outValues,
                                                        GE_ECS_Entity* outEntities)
{
    ECS::World* world = SceneWorld();
    if (world == nullptr || input == nullptr || outValues == nullptr || outEntities == nullptr)
        return -1;
    const std::string tree = std::string(R"({ "root": { "id": 1, "name": "Read", "policy": "utility", "children": [
        { "id": 2, "name": "Go", "tasks": ["BindingTest.Hold"],
          "option": { "considerations": [ { "input": ")") + input + R"(", "curve": { "preset": "linear" } } ] } } ] } })";
    int program = 0;
    if (GE_TestScene_CompileAiTree(tree.c_str(), &program) != 0)
        return -1;
    const AIECS::AiStateTreeProgram* read = AIECS::AiRegistry::Get().FindStateTree(static_cast<uint16>(program));
    if (read == nullptr || read->Inputs.size() != 1)
        return -1;
    const std::vector<ECS::EntityHandle> agents = world->CreateBatchHandle(count);
    for (uint32_t index = 0; index < count; ++index)
        outEntities[index] = static_cast<GE_ECS_Entity>(agents[index].Bits());
    AIECS::AiRegistry::Get().ReadInput(read->Inputs[0], *world, agents, std::span(outValues, count));
    return 0;
}

/// Makes `target` the entity that the task BindingTest.DestroyTarget destroys at once, through a native command, at each
/// of its ticks; the null entity stops it. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_SetAiDestroyTarget(GE_ECS_Entity target)
{
    s_DestroyTarget = ECS::EntityHandle::FromBits(target);
    return 0;
}

/// Runs `ticks` AI ticks of a world of its own, which is not the scene world, with one AI entity whose C++ task gives
/// the command named `command` (UTF-8) at each tick. 0 on success, -1 when no loaded code provides the command.
GE_TEST_SCENE_EXPORT int GE_TestScene_RunAiCommandInOtherWorld(const char* command, int ticks)
{
    int program = 0;
    if (command == nullptr || ticks < 0 ||
        GE_TestScene_CompileAiTree(R"({ "root": { "id": 1, "name": "Give", "tasks": ["BindingTest.GiveCommand"] } })",
                                   &program) != 0)
        return -1;
    s_GivenCommand = AIECS::AiRegistry::Get().FindCommand(command);
    if (s_GivenCommand == AIECS::AiRegistry::kNoId)
        return -1;
    AIECS::AiTestWorld other(AIECS::AiRegistry::Get(), 1);
    Components::AiAgent agent;
    agent.Program = static_cast<uint16>(program);
    agent.Cadence = 1;
    other.GetWorld().Create(agent);
    other.Step(static_cast<uint32>(ticks));
    return 0;
}

/// Writes the size of GE_AI_OrderData of the C interface and the offsets of its Target and Argument, which the C#
/// AiOrderData copies. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_AiOrderDataLayout(uint32_t* outSize, uint32_t* outTargetOffset,
                                                        uint32_t* outArgumentOffset)
{
    if (outSize == nullptr || outTargetOffset == nullptr || outArgumentOffset == nullptr)
        return -1;
    *outSize = sizeof(GE_AI_OrderData);
    *outTargetOffset = offsetof(GE_AI_OrderData, Target);
    *outArgumentOffset = offsetof(GE_AI_OrderData, Argument);
    return 0;
}

/// Writes the size of GE_AI_Argument of the C interface, the offsets of its fields in their order (Name, NameLength,
/// Type, Caption, CaptionLength, HasDefault, Unit, UnitLength, Default) and the bytes of its default, which the C#
/// AiArgumentNative copies. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_AiArgumentLayout(uint32_t* outSize, uint32_t* outOffsets, uint32_t offsetCount,
                                                       uint32_t* outDefaultBytes)
{
    const uint32_t offsets[] = {offsetof(GE_AI_Argument, Name),       offsetof(GE_AI_Argument, NameLength),
                                offsetof(GE_AI_Argument, Type),       offsetof(GE_AI_Argument, Caption),
                                offsetof(GE_AI_Argument, CaptionLength), offsetof(GE_AI_Argument, HasDefault),
                                offsetof(GE_AI_Argument, Unit),       offsetof(GE_AI_Argument, UnitLength),
                                offsetof(GE_AI_Argument, Default)};
    if (outSize == nullptr || outOffsets == nullptr || outDefaultBytes == nullptr || offsetCount != std::size(offsets))
        return -1;
    *outSize = sizeof(GE_AI_Argument);
    std::copy(std::begin(offsets), std::end(offsets), outOffsets);
    *outDefaultBytes = sizeof(GE_AI_Argument::Default);
    return 0;
}

/// Writes the most bytes of an arguments struct that the engine's registry takes, which the C# AiArgumentNative holds
/// too. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_AiMaxArgumentBytes(uint32_t* outBytes)
{
    if (outBytes == nullptr)
        return -1;
    *outBytes = AIECS::kMaxScriptArgumentBytes;
    return 0;
}

/// Writes the size of GE_AI_TaskCall of the C interface and the offsets of its fields in their order, which the C#
/// AiTaskCallNative copies. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_AiTaskCallLayout(uint32_t* outSize, uint32_t* outOffsets, uint32_t offsetCount)
{
    const uint32_t offsets[] = {
        offsetof(GE_AI_TaskCall, Agents),        offsetof(GE_AI_TaskCall, Memory),
        offsetof(GE_AI_TaskCall, Reasons),       offsetof(GE_AI_TaskCall, Results),
        offsetof(GE_AI_TaskCall, EventRooms),    offsetof(GE_AI_TaskCall, RoomOf),
        offsetof(GE_AI_TaskCall, Events),        offsetof(GE_AI_TaskCall, OrderRooms),
        offsetof(GE_AI_TaskCall, Orders),        offsetof(GE_AI_TaskCall, Arguments),
        offsetof(GE_AI_TaskCall, EventCapacity), offsetof(GE_AI_TaskCall, EventCount),
        offsetof(GE_AI_TaskCall, OrderCapacity), offsetof(GE_AI_TaskCall, OrderCount),
        offsetof(GE_AI_TaskCall, Count),         offsetof(GE_AI_TaskCall, MemoryCells),
        offsetof(GE_AI_TaskCall, Tick),          offsetof(GE_AI_TaskCall, ArgumentBytes)};
    if (outSize == nullptr || outOffsets == nullptr || offsetCount != std::size(offsets))
        return -1;
    *outSize = sizeof(GE_AI_TaskCall);
    std::copy(std::begin(offsets), std::end(offsets), outOffsets);
    return 0;
}

/// Gives the AI entity `agent` of the scene world the entity `entity` for the entity parameter `parameter` of its
/// program. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_GiveAiParameter(GE_ECS_Entity agent, uint32_t parameter, GE_ECS_Entity entity)
{
    ECS::World* world = SceneWorld();
    const ECS::EntityHandle handle = ECS::EntityHandle::FromBits(agent);
    if (world == nullptr || !world->IsValid(handle))
        return -1;
    Components::AiEntityParameters parameters;
    if (const Components::AiEntityParameters* given = world->GetComponent<Components::AiEntityParameters>(handle))
        parameters = *given;
    if (!parameters.Set(parameter, ECS::EntityHandle::FromBits(entity)))
        return -1;
    world->AddComponentImmediate(handle, parameters);
    return 0;
}

/// Writes the caption and the unit of argument `index` of the task (`isTask` 1) or the condition (0) `name` that the
/// engine's registry gives, as NUL-terminated UTF-8. 0 on success, -1 when the registry has no such argument or a text
/// does not fit.
GE_TEST_SCENE_EXPORT int GE_TestScene_AiArgumentText(const char* name, int32_t isTask, uint32_t index, char* outCaption,
                                                     uint32_t captionCapacity, char* outUnit, uint32_t unitCapacity)
{
    if (name == nullptr || outCaption == nullptr || outUnit == nullptr)
        return -1;
    const AIECS::AiRegistry& registry = AIECS::AiRegistry::Get();
    const std::vector<AIECS::AiRegistry::NamedArgument> arguments =
        isTask != 0 ? registry.GetTaskArguments(name) : registry.GetConditionArguments(name);
    if (index >= arguments.size() || arguments[index].Caption.size() >= captionCapacity ||
        arguments[index].Unit.size() >= unitCapacity)
        return -1;
    std::memcpy(outCaption, arguments[index].Caption.c_str(), arguments[index].Caption.size() + 1);
    std::memcpy(outUnit, arguments[index].Unit.c_str(), arguments[index].Unit.size() + 1);
    return 0;
}

namespace
{

// The program files of GE_TestScene_LoadAiTreeFile, by path.
FlatMap<std::string, SharedPtr<AIECS::AiStateTreeAsset>>& AiTreeFiles()
{
    static FlatMap<std::string, SharedPtr<AIECS::AiStateTreeAsset>> s_Files;
    return s_Files;
}

void WriteTextFile(const char* path, const char* text)
{
    std::ofstream(PathFromUtf8(path), std::ios::binary | std::ios::trunc) << text;
}

} // namespace

/// Writes the state-tree program `text` to the file `path` (UTF-8), loads it as an asset that its program follows, and
/// writes the program's id. A save of the file through GE_TestScene_RewriteAiTreeFile compiles it again at the next AI
/// tick. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_LoadAiTreeFile(const char* path, const char* text, int* outProgram)
{
    static const bool s_Registered = RegisterAiTestNames();
    (void)s_Registered;
    if (path == nullptr || text == nullptr || outProgram == nullptr)
        return -1;
    WriteTextFile(path, text);
    auto asset = std::make_shared<AIECS::AiStateTreeAsset>(GUID::Generate(), PathFromUtf8(path));
    if (!asset->Load())
        return -1;
    const uint16 program = AIECS::AiRegistry::Get().LoadStateTree(asset);
    if (program == Components::AiAgent::kNoProgram)
        return -1;
    AiTreeFiles().InsertOrAssign(path, std::move(asset));
    *outProgram = program;
    return 0;
}

/// Saves `text` as the program file `path` of GE_TestScene_LoadAiTreeFile and reloads its asset. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_RewriteAiTreeFile(const char* path, const char* text)
{
    if (path == nullptr || text == nullptr)
        return -1;
    SharedPtr<AIECS::AiStateTreeAsset>* found = AiTreeFiles().Find(path);
    if (found == nullptr)
        return -1;
    WriteTextFile(path, text);
    return (*found)->Reload() == ReloadOutcome::Reloaded ? 0 : -1;
}

/// Writes the sum of the numbers of the orders that the native command BindingTest.Eat carried out, and sets it to 0.
/// 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_TakeAiEaten(int32_t* outEaten)
{
    if (outEaten == nullptr)
        return -1;
    *outEaten = s_Eaten;
    s_Eaten = 0;
    return 0;
}

/// Registers the native command `command` (UTF-8), which adds its number to the sum of GE_TestScene_TakeAiEaten, as the
/// load of the C++ module BindingTest.Module does. 0 on success, -1 when the registry refuses the command.
GE_TEST_SCENE_EXPORT int GE_TestScene_RegisterAiModuleCommand(const char* command)
{
    if (command == nullptr)
        return -1;
    const ECS::ActiveRegistrationModuleScope module(kAiTestModule, 1);
    return AIECS::AiRegistry::Get().RegisterCommand(&ApplyEatAi, command) != AIECS::AiRegistry::kNoId ? 0 : -1;
}

/// Ends the load of BindingTest.Module, as a reload of the C++ module does: the registry removes its commands and keeps
/// their names and ids. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_RetireAiModule()
{
    return AIECS::AiRegistry::Get().RetireModuleLoad(kAiTestModule, 1) ? 0 : -1;
}

namespace
{

constexpr std::uint16_t kAudioBusCount = 6u;
constexpr std::chrono::seconds kAudioBlockTimeout{3};
constexpr float kAudioMeterReleaseDt = 1.0f;

Audio::AudioSystem* ReadyAudioSystem()
{
    EngineCore& engine = EngineCore::GetInstance();
    if (!engine.IsInitialized())
        return nullptr;
    Audio::AudioSystem* audio = engine.GetAudioSystem();
    return (audio != nullptr && audio->IsInitialized()) ? audio : nullptr;
}

} // namespace

/// Stops all active voices, restores unity bus volumes, clears master and script mute, and places listener 0 at the origin.
/// 0 on success, -1 when the audio system is unavailable.
GE_TEST_SCENE_EXPORT int GE_TestScene_ResetAudio()
{
    Audio::AudioSystem* audio = ReadyAudioSystem();
    if (audio == nullptr)
        return -1;
    audio->SetOutputCaptureCallback(nullptr);
    audio->StopAllVoices();
    for (std::uint16_t busIndex = 0; busIndex < kAudioBusCount; ++busIndex)
        audio->SetBusVolume(busIndex, 1.0f);
    audio->SetMasterMuted(false);
    audio->SetScriptMuted(false);
    audio->SetListener(0, 0, Audio::ListenerState{});
    audio->Update(kAudioMeterReleaseDt);
    return 0;
}

/// Synthesizes an in-memory 16-bit 8 kHz WAV tone and caches it in AudioSystem under `guidText`. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_RegisterAudioTestTone(const char* guidText, std::uint32_t frameCount)
{
    Audio::AudioSystem* audio = ReadyAudioSystem();
    if (audio == nullptr || guidText == nullptr || frameCount == 0u)
        return -1;
    const GUID clipGuid(guidText);
    if (clipGuid.IsNull())
        return -1;
    auto asset = std::make_shared<AudioAsset>(clipGuid, std::filesystem::path("binding-test-tone.wav"));
    if (!asset->LoadFromData(AudioTestSupport::MakeTestToneWav(frameCount)))
        return -1;
    return audio->ResolveClip(*asset).IsValid() ? 0 : -1;
}

/// Moves listener 0 to world position (`x`, `y`, `z`) facing +Z with +Y up. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_SetAudioListener(double x, double y, double z)
{
    Audio::AudioSystem* audio = ReadyAudioSystem();
    if (audio == nullptr)
        return -1;
    Audio::ListenerState state{};
    state.Position = Mathematics::WorldPosition{x, y, z};
    audio->SetListener(0, 0, state);
    return 0;
}

/// Sets native host master mute (AudioSystem::SetMasterMuted, representing the editor Audio Enabled flag). 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_SetNativeAudioMasterMuted(int muted)
{
    Audio::AudioSystem* audio = ReadyAudioSystem();
    if (audio == nullptr)
        return -1;
    audio->SetMasterMuted(muted != 0);
    return 0;
}

/// Reads native host master mute (AudioSystem::IsMasterMuted) into `outMuted` (0 or 1). 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_IsNativeAudioMasterMuted(int* outMuted)
{
    Audio::AudioSystem* audio = ReadyAudioSystem();
    if (audio == nullptr || outMuted == nullptr)
        return -1;
    *outMuted = audio->IsMasterMuted() ? 1 : 0;
    return 0;
}

/// Installs a temporary output probe, discards `settleBlocks`, then measures the capture peak and Master meter peak
/// over `measureBlocks` silent-backend audio callbacks. 0 on success.
GE_TEST_SCENE_EXPORT int GE_TestScene_MeasureAudioPeak(int settleBlocks, int measureBlocks, float* outCapturePeak,
                                                       float* outMasterMeterPeak)
{
    Audio::AudioSystem* audio = ReadyAudioSystem();
    if (audio == nullptr || outCapturePeak == nullptr || outMasterMeterPeak == nullptr || settleBlocks < 0 ||
        measureBlocks <= 0)
        return -1;

    auto probe = std::make_shared<AudioTestSupport::OutputProbe>();
    audio->SetOutputCaptureCallback(
        [probe](const float* samples, std::uint32_t frames, std::uint32_t channels, std::uint32_t)
        { probe->OnBlock(samples, frames, channels); });

    bool ok = settleBlocks == 0 || probe->WaitForBlocks(static_cast<std::uint64_t>(settleBlocks), kAudioBlockTimeout);
    float loudestMasterMeter = 0.0f;
    if (ok)
    {
        probe->ResetPeaks();
        for (int blockIndex = 0; blockIndex < measureBlocks; ++blockIndex)
        {
            if (!probe->WaitForBlocks(1, kAudioBlockTimeout))
            {
                ok = false;
                break;
            }
            audio->Update(kAudioMeterReleaseDt);
            loudestMasterMeter = std::max(loudestMasterMeter, audio->GetBusMeterLevel(0));
        }
    }

    audio->SetOutputCaptureCallback(nullptr);
    if (!ok)
        return -1;
    *outCapturePeak = probe->MaxPeak.load(std::memory_order_relaxed);
    *outMasterMeterPeak = loudestMasterMeter;
    return 0;
}
