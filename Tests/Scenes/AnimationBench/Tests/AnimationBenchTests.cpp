// The AnimationBench content: each crowd scene reads 500 Animators on its path, the graphs name the clips that the
// project gives their models, and the cycling graph keeps its character in a transition.

#include "AnimationBenchContent.h"

#include "Animation/AnimationGraph/AnimationGraphPlayer.h"
#include "Animation/EvaluationContext.h"
#include "Animation/Nodes/StateMachineNode.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/ModelAsset.h"
#include "Components/Animation/Animator.h"
#include "Components/Rendering/Camera.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Transform.h"
#include "Mathematics/Angle.h"
#include "Mathematics/Quaternion.h"
#include "Mathematics/Vector3.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Query.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/Systems/AnimationGraphCompileFromModel.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/SceneIO.h"
#include "Scripting/ScriptsConfig.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cmath>
#include <optional>
#include <string>

namespace GameEngine::AnimationBench
{
namespace
{

using ForestBench::GeneratedFile;

// The bones of the body's rig: the humanoid's 22 and the leaf chains of a game rig.
constexpr std::uint32_t kBodyBones = 90;
// The view that every character must be in: 4:3 is the narrowest editor view the bench expects. A character is
// checked at its feet and at kBodyHeightMeters above them.
constexpr float kNarrowestAspect = 4.0f / 3.0f;
constexpr float kBodyHeightMeters = 1.8f;
// A frame of 1/8 s adds up exactly, so a transition of 0.5 s ends in its fourth frame.
constexpr int kGraphFrames = 10;
constexpr float kFrameSeconds = 0.125f;

class AnimationBenchTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        m_Workspace = TestUtils::MakeUniqueTempDirectory("AnimationBenchTests");
        std::string error;
        ASSERT_TRUE(ForestBench::WriteGeneratedFiles(m_Workspace, GenerateAnimationBench(), error)) << error;
        ApplicationConfig config{};
        config.WorkspaceDirectory = m_Workspace.string();
        config.AssetDirectory = "Assets";
        ScriptsConfig scriptsConfig{};
        scriptsConfig.disableClr = true;
        scriptsConfig.enableHotReload = false;
        scriptsConfig.enableAutoProjectGeneration = false;
        EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);
        ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));
        m_Resolver.emplace(EngineCore::GetInstance().GetAssetManager(), EngineCore::GetInstance().GetResolvedAssetRoot(),
                           Scene::AssetManagerSceneResolver::UnknownFile::Register);
    }

    void TearDown() override
    {
        m_Resolver.reset();
        EngineCore::GetInstance().Shutdown();
        Engine::Renderer::ClipStore::Instance().ClearForTest();
        std::error_code error;
        std::filesystem::remove_all(m_Workspace, error);
    }

    GUID ProjectGuid(std::string_view path) const
    {
        return AssetRegistry::DeriveGuidForSourcePath(kAssetSourceAliasProject, path);
    }

    nlohmann::json Graph(std::string_view path) const
    {
        const std::vector<GeneratedFile> files = GenerateAnimationBench();
        const auto file = std::find_if(files.begin(), files.end(),
                                       [path](const GeneratedFile& entry) { return entry.Path == "Assets/" + std::string(path); });
        return nlohmann::json::parse(file->Bytes.begin(), file->Bytes.end());
    }

    std::filesystem::path m_Workspace;
    std::optional<Scene::AssetManagerSceneResolver> m_Resolver;
};

// What a crowd scene holds, read the way the editor reads the scene: its Animators, its cameras, and the models of its
// entities that have no Animator.
struct CrowdScene
{
    std::vector<Components::Animator> Animators;
    std::uint32_t Cameras = 0;
    std::vector<GUID> ModelsWithoutAnimator;
};

void ReadScene(ECS::World& world, const std::filesystem::path& scene, Scene::AssetManagerSceneResolver& resolver)
{
    Scene::SceneReadOptions options{};
    options.AssetResolver = &resolver;
    options.AssetRootOverride = resolver.GetAssetRoot();
    const auto read = Scene::ReadSceneInto(world, scene, options);
    EXPECT_TRUE(read) << (read ? "" : read.Error->message);
}

CrowdScene ReadCrowdScene(const std::filesystem::path& scene, Scene::AssetManagerSceneResolver& resolver)
{
    ECS::World world;
    ReadScene(world, scene, resolver);
    CrowdScene crowd;
    world.Query<ECS::Read<Components::Animator>>().Each(
        [&crowd](ECS::EntityHandle, const Components::Animator& animator) { crowd.Animators.push_back(animator); });
    world.Query<ECS::Read<Components::Camera>>().Each(
        [&crowd](ECS::EntityHandle, const Components::Camera&) { ++crowd.Cameras; });
    world.Query<ECS::Read<Components::MeshRenderer>>().Each(
        [&crowd, &world](ECS::EntityHandle entity, const Components::MeshRenderer& renderer)
        {
            if (!world.GetComponent<Components::Animator>(entity) && !renderer.modelAssetGuid.IsNull())
                crowd.ModelsWithoutAnimator.push_back(renderer.modelAssetGuid.ToGuid());
        });
    return crowd;
}

// Each crowd scene holds kCrowdCharacters Animators that play on the scene's path, and its own camera. The graph
// scene also holds one entity of each clip model.
TEST_F(AnimationBenchTests, EachCrowdSceneReadsItsCharactersOnItsPath)
{
    const GUID sourceWalk = ProjectGuid(kSourceWalkModel);
    const GUID graph = ProjectGuid(kGraph);
    const GUID cyclingGraph = ProjectGuid(kCyclingGraph);

    const CrowdScene sameRig = ReadCrowdScene(m_Workspace / kSameRigScene, *m_Resolver);
    EXPECT_EQ(sameRig.Cameras, 1u);
    ASSERT_EQ(sameRig.Animators.size(), kCrowdCharacters);
    for (const Components::Animator& animator : sameRig.Animators)
    {
        EXPECT_EQ(animator.source, Components::AnimatorPlaybackSource::Clip);
        EXPECT_EQ(animator.AssignedAnimation(), "Walk");
        EXPECT_TRUE(animator.clipSourceModelGuid.IsNull()) << "the body plays its own clip";
    }

    const CrowdScene retarget = ReadCrowdScene(m_Workspace / kRetargetScene, *m_Resolver);
    EXPECT_EQ(retarget.Cameras, 1u);
    ASSERT_EQ(retarget.Animators.size(), kCrowdCharacters);
    for (const Components::Animator& animator : retarget.Animators)
    {
        EXPECT_EQ(animator.source, Components::AnimatorPlaybackSource::Clip);
        EXPECT_EQ(animator.clipSourceModelGuid.ToGuid(), sourceWalk) << "the body plays the walk of another rig";
        EXPECT_EQ(animator.clipSourceAnimationIndex, 0u);
    }

    const CrowdScene graphs = ReadCrowdScene(m_Workspace / kGraphScene, *m_Resolver);
    EXPECT_EQ(graphs.Cameras, 1u);
    ASSERT_EQ(graphs.Animators.size(), kCrowdCharacters);
    std::uint32_t cycling = 0;
    for (const Components::Animator& animator : graphs.Animators)
    {
        EXPECT_EQ(animator.source, Components::AnimatorPlaybackSource::Graph);
        const GUID played = animator.graphGuid.ToGuid();
        EXPECT_TRUE(played == graph || played == cyclingGraph);
        cycling += played == cyclingGraph ? 1u : 0u;
    }
    EXPECT_EQ(cycling, (kCrowdCharacters + 2u) / 3u) << "every third character plays the cycling graph";
    for (const std::string_view model : kGraphClipModels)
    {
        const auto held = std::count(graphs.ModelsWithoutAnimator.begin(), graphs.ModelsWithoutAnimator.end(),
                                     ProjectGuid(model));
        EXPECT_EQ(held, 1) << "the scene loads the clip model " << model << " of the graphs";
    }
}

// True when `point` is in front of the camera at `eye`, turned by `turn`, and inside its view of vertical field of view
// `fovYDegrees` at kNarrowestAspect.
bool InView(const Mathematics::Vector3& point, const Mathematics::Quaternion& turn, float fovYDegrees)
{
    using Mathematics::Vector3;
    const float forward = Vector3::Dot(point, turn.Rotate(Vector3(0.0f, 0.0f, 1.0f)));
    const float up = Vector3::Dot(point, turn.Rotate(Vector3(0.0f, 1.0f, 0.0f)));
    const float right = Vector3::Dot(point, turn.Rotate(Vector3(1.0f, 0.0f, 0.0f)));
    const float halfHeight = std::tan(0.5f * Mathematics::ToRadians(fovYDegrees));
    return forward > 0.0f && std::fabs(up) <= forward * halfHeight &&
           std::fabs(right) <= forward * halfHeight * kNarrowestAspect;
}

// The camera of each crowd scene sees every character, feet and head, in a view of 4:3, so the GPU kernels, which
// skip what no view sees, pose all of them.
TEST_F(AnimationBenchTests, EachCrowdSceneCameraSeesEveryCharacter)
{
    for (const std::string_view scene : {kSameRigScene, kRetargetScene, kGraphScene})
    {
        ECS::World world;
        ReadScene(world, m_Workspace / scene, *m_Resolver);
        std::optional<Components::Transform> eye;
        float fovY = 0.0f;
        world.Query<ECS::Read<Components::Camera>, ECS::Read<Components::Transform>>().Each(
            [&eye, &fovY](ECS::EntityHandle, const Components::Camera& camera, const Components::Transform& transform)
            {
                eye = transform;
                fovY = camera.FovY;
            });
        ASSERT_TRUE(eye.has_value()) << scene;
        const Mathematics::Quaternion turn = eye->GetRotation();
        std::uint32_t seen = 0;
        world.Query<ECS::Read<Components::Animator>, ECS::Read<Components::Transform>>().Each(
            [&](ECS::EntityHandle, const Components::Animator&, const Components::Transform& character)
            {
                const Mathematics::Vector3 feet = character.Position - eye->Position;
                const Mathematics::Vector3 head = feet + Mathematics::Vector3(0.0f, kBodyHeightMeters, 0.0f);
                seen += InView(feet, turn, fovY) && InView(head, turn, fovY) ? 1u : 0u;
            });
        EXPECT_EQ(seen, kCrowdCharacters) << scene;
    }
}

// Each graph names, for its three clips, the first clip that the project gives each clip model when it loads it.
// Each clip keys every bone of the body's rig (kBodyBones) in 31 keys.
TEST_F(AnimationBenchTests, TheGraphsNameTheClipsThatTheProjectLoads)
{
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    std::vector<std::string> loaded;
    for (const std::string_view model : kGraphClipModels)
    {
        const GUID modelGuid = assets.ResolveAssetGuid(m_Workspace / "Assets" / model);
        EXPECT_EQ(modelGuid, ProjectGuid(model)) << model;
        const auto asset = std::dynamic_pointer_cast<ModelAsset>(assets.LoadAssetAsync(modelGuid).get());
        ASSERT_NE(asset, nullptr) << model;
        ASSERT_EQ(asset->GetEmbeddedClipGuids().size(), 1u) << model;
        const GUID clipGuid = asset->GetEmbeddedClipGuids()[0];
        loaded.push_back(clipGuid.ToString());
        auto& clips = Engine::Renderer::ClipStore::Instance();
        const SharedPtr<AnimationClip> clip = clips.Get(clips.GetIndexIfPresent(clipGuid));
        ASSERT_NE(clip, nullptr) << model;
        std::uint32_t rotations = 0;
        for (const AnimChannel& channel : clip->GetChannels())
        {
            if (channel.path != AnimPath::Rotation)
                continue;
            ++rotations;
            EXPECT_EQ(channel.keys.size(), 31u) << model << " " << channel.targetName;
        }
        EXPECT_EQ(rotations, kBodyBones) << model << ": a rotation channel for each bone";
    }
    for (const std::string_view path : {kGraph, kCyclingGraph})
    {
        const std::string text = Graph(path).dump();
        for (const std::string& clip : loaded)
            EXPECT_NE(text.find(clip), std::string::npos) << path << " does not name the clip " << clip;
    }
}

// The two graphs compile to a state machine of three states. Through ten frames, the character of the cycling graph
// blends two states in every frame, and the character of the other graph in none.
TEST_F(AnimationBenchTests, TheCyclingGraphHoldsItsCharacterInATransition)
{
    for (const auto& [path, cycles] : {std::pair{kGraph, false}, std::pair{kCyclingGraph, true}})
    {
        std::unique_ptr<Animation::AnimationGraphPlayer> player =
            Engine::Renderer::CompileAuthoringModel(Graph(path));
        ASSERT_NE(player, nullptr) << path;
        auto* machine = dynamic_cast<Animation::StateMachineNode*>(player->RootNode.get());
        ASSERT_NE(machine, nullptr) << path;
        ASSERT_EQ(machine->GetStates().size(), 3u) << path;
        Animation::EvaluationContext context;
        context.DeltaTime = kFrameSeconds;
        context.Parameters = &player->Parameters;
        Animation::AnimationPose pose;
        int transitioning = 0;
        for (int frame = 0; frame < kGraphFrames; ++frame)
        {
            // A frame that ends a transition leaves it in that frame; that frame still blended two states.
            const std::uint32_t before = machine->GetActiveStateIndex();
            machine->Evaluate(context, pose);
            transitioning += machine->IsTransitioning() || machine->GetActiveStateIndex() != before ? 1 : 0;
        }
        EXPECT_EQ(transitioning, cycles ? kGraphFrames : 0) << path;
    }
}

} // namespace
} // namespace GameEngine::AnimationBench
