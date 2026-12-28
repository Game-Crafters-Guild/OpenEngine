// The systems that declare ECS::SystemRunsIn::PlayOnly run from Play to Stop: the play-mode manager stops them in
// edit mode and at Stop, and the pause keeps them on. The systems that the editor runs only in Play declare it.

#include <gtest/gtest.h>

#include "Core/Application.h"
#include "Core/Engine.h"

#include "Animation/AnimationClip.h"
#include "AssetCore/GUID.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Systems.h"
#include "ECS/World.h"
#include "ECSModules/Audio/Systems/AudioEmitterSystem.h"
#include "ECSModules/Audio/Systems/AudioListenerSystem.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/RenderingLoop.h"
#include "ECSModules/Rendering/Systems/AnimationGraphSystem.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "ECSModules/Rendering/Systems/TimelinePlaybackSystem.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "ECSModules/Rendering/Systems/ValueCurveSystem.h"
#include "EditorChangeNotifications.h"
#include "Inspectors/AnimationPreviewManager.h"
#include "PhysicsECS/Systems/CharacterControllerSystem.h"
#include "PhysicsECS/Systems/CharacterControllerWritebackSystem.h"
#include "PhysicsECS/Systems/PhysicsEventsSystem.h"
#include "PhysicsECS/Systems/PhysicsInitSystem.h"
#include "PhysicsECS/Systems/PhysicsStepSystem.h"
#include "PhysicsECS/Systems/PhysicsWorldBootstrapSystem.h"
#include "PhysicsECS/Systems/PhysicsWritebackSystem.h"
#include "PlayMode/PlayModeManager.h"
#include "PlayModeEditingWorldFixture.h"
#include "Scripting/ManagedSystemBridge.h"
#include "Scripting/NativeSimulationSystem.h"
#include "UndoRedo/UndoRedoService.h"

namespace GameEngine::Editor
{
namespace
{

using ECS::RunsInOf;
using ECS::SystemRunsIn;
using PlayModeEditingWorldTesting::RunsNow;

constexpr float32 kPreviewClipSeconds = 2.0f;

class PlayModeSystemGatingTests : public ::testing::Test
{
  protected:
    static void SetUpTestSuite()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
    }

    // Runs after a failed ASSERT too, so the next test gets no rendering loop.
    void TearDown() override { EngineCore::GetInstance().DisableRenderingLoop(); }

    // Starts a rendering loop and gives the play-mode manager the engine's primary world, cleared to one entity.
    // Returns the frame's system manager, or null when the loop or the world is missing.
    ECS::SystemManager* StartEditing()
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.EnableRenderingLoop(nullptr) || !engine.GetPrimaryWorld())
            return nullptr;
        ECS::World& world = *engine.GetPrimaryWorld();
        world.Clear();
        world.AddComponentImmediate(world.CreateEntity(), Components::Transform{});
        world.ProcessCommands();
        m_PlayMode.SetUndoRedo(&m_Undo);
        m_PlayMode.SetChangeNotifications(&m_Notifications);
        m_PlayMode.SetWorld(&world);
        return engine.GetRenderingLoop()->GetSystemManager();
    }

    UndoRedoService m_Undo;
    EditorChangeNotifications m_Notifications;
    PlayModeManager m_PlayMode;
};

} // namespace

TEST_F(PlayModeSystemGatingTests, PlayOnlySystemsWaitInEditModeAndRunFromPlayToStop)
{
    ECS::SystemManager* systems = StartEditing();
    ASSERT_NE(systems, nullptr);
    const ECS::ISystem* step = systems->GetSystem<PhysicsECS::PhysicsStepSystem>();
    const ECS::ISystem* timeline = systems->GetSystem<Engine::Renderer::TimelinePlaybackSystem>();
    const ECS::ISystem* hierarchy = systems->GetSystem<Engine::Renderer::TransformHierarchySystem>();
    ASSERT_NE(step, nullptr);
    ASSERT_NE(timeline, nullptr);
    ASSERT_NE(hierarchy, nullptr);

    m_PlayMode.ApplyEditModeSystemGating();
    EXPECT_FALSE(RunsNow(*step)) << "a Play-only system waits in edit mode";
    EXPECT_TRUE(RunsNow(*hierarchy)) << "a system that declares nothing runs in edit mode";

    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    EXPECT_TRUE(RunsNow(*step)) << "Play runs the Play-only systems";
    m_PlayMode.TogglePause();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Paused);
    EXPECT_TRUE(RunsNow(*timeline)) << "the pause keeps the Play-only systems that it does not stop";

    m_PlayMode.ExitPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Edit);
    EXPECT_FALSE(RunsNow(*step)) << "Stop stops the Play-only systems";
    EXPECT_FALSE(RunsNow(*timeline)) << "Stop stops the Play-only systems";
    EXPECT_TRUE(RunsNow(*hierarchy)) << "Stop keeps a system that declares nothing";

    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    EXPECT_TRUE(RunsNow(*step)) << "a Stop from the pause leaves no system off in the next Play";
    m_PlayMode.ExitPlayMode();
}

// The Animator inspector can turn a clip preview on and off in Play. The preview's edit-mode allowance does not stop
// the Animation system in Play.
TEST_F(PlayModeSystemGatingTests, AClipPreviewTurnedOffInPlayLeavesTheAnimationSystemRunning)
{
    ECS::SystemManager* systems = StartEditing();
    ASSERT_NE(systems, nullptr);
    const ECS::ISystem* animation = systems->GetSystem<Engine::Renderer::AnimationSystem>();
    ASSERT_NE(animation, nullptr);
    const GUID clipGuid = GUID::Generate();
    auto clip = MakeShared<Animation::AnimationClip>(clipGuid, "preview.anim");
    clip->SetChannelsAndDurationForTest({}, kPreviewClipSeconds);
    ASSERT_NE(Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(clipGuid, clip), 0u);
    m_PlayMode.ApplyEditModeSystemGating();
    m_PlayMode.EnterPlayMode();
    ASSERT_EQ(m_PlayMode.GetState(), PlayModeState::Play);
    ECS::World& world = *EngineCore::GetInstance().GetPrimaryWorld();
    Components::Animator animator{};
    animator.clipGuid.Set(clipGuid);
    const ECS::EntityHandle model = world.CreateEntity();
    world.AddComponentImmediate(model, animator);
    world.AddComponentImmediate(model, Components::AnimatorRef{});
    world.AddComponentImmediate(model, Components::SkeletonRef{});
    world.ProcessCommands();

    ASSERT_TRUE(AnimationPreviewManager::EnablePreview(world, model, clipGuid));
    AnimationPreviewManager::DisablePreview(world, model);

    EXPECT_TRUE(RunsNow(*animation)) << "a preview turned off in Play stopped the Animation system";
    m_PlayMode.ExitPlayMode();
}

TEST(PlayModeSystemDeclarations, TheSystemsThatRunOnlyInPlayDeclareIt)
{
    EXPECT_TRUE(RunsInOf<PhysicsECS::PhysicsWorldBootstrapSystem>() == SystemRunsIn::PlayOnly);
    EXPECT_TRUE(RunsInOf<PhysicsECS::PhysicsEventsSystem>() == SystemRunsIn::PlayOnly);
    EXPECT_TRUE(RunsInOf<PhysicsECS::PhysicsInitSystem>() == SystemRunsIn::PlayOnly);
    EXPECT_TRUE(RunsInOf<PhysicsECS::CharacterControllerSystem>() == SystemRunsIn::PlayOnly);
    EXPECT_TRUE(RunsInOf<PhysicsECS::PhysicsStepSystem>() == SystemRunsIn::PlayOnly);
    EXPECT_TRUE(RunsInOf<PhysicsECS::CharacterControllerWritebackSystem>() == SystemRunsIn::PlayOnly);
    EXPECT_TRUE(RunsInOf<PhysicsECS::PhysicsWritebackSystem>() == SystemRunsIn::PlayOnly);
    EXPECT_TRUE(RunsInOf<Engine::Renderer::AnimationSystem>() == SystemRunsIn::PlayOnly);
    EXPECT_TRUE(RunsInOf<Engine::Renderer::TimelinePlaybackSystem>() == SystemRunsIn::PlayOnly);
    EXPECT_TRUE(RunsInOf<Engine::Renderer::AnimationGraphSystem>() == SystemRunsIn::PlayOnly);
    EXPECT_TRUE(RunsInOf<Engine::Renderer::ValueCurveSystem>() == SystemRunsIn::PlayOnly);
    EXPECT_TRUE(RunsInOf<Engine::Audio::AudioListenerSystem>() == SystemRunsIn::PlayOnly);
    EXPECT_TRUE(RunsInOf<Engine::Audio::AudioEmitterSystem>() == SystemRunsIn::PlayOnly);
    EXPECT_TRUE(RunsInOf<ManagedSystemBridge>() == SystemRunsIn::PlayOnly);
    EXPECT_TRUE(RunsInOf<ManagedSimulationBridge>() == SystemRunsIn::PlayOnly);
    EXPECT_TRUE(RunsInOf<NativeSimulationSystem>() == SystemRunsIn::PlayOnly);
}

} // namespace GameEngine::Editor
