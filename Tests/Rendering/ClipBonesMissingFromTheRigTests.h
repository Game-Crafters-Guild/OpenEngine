#pragma once

#include <gtest/gtest.h>

#include "AssetCore/GUID.h"
#include "Assets/AnimationClip.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/RenderWorldHooks.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Scripting/ScriptManager.h"
#include "StagedTestPaths.h"
#include "Types/PathUtils.h"
#include "Types/StringId.h"

#include <filesystem>
#include <iterator>
#include <string>
#include <vector>

// The two-bone rig fixture and the named channel that the animation system tests and the clip binding tests share.
namespace GameEngine
{

// A rotation channel with one key at the rest rotation, for the bone `boneIndex` named `name`.
inline AnimChannel MakeRotationChannelByName(uint32 boneIndex, const char* name)
{
    AnimChannel ch{};
    ch.boneIndex = boneIndex;
    ch.targetName = name;
    ch.targetNameId = name && name[0] ? HashStringId(name) : 0u;
    ch.path = AnimPath::Rotation;
    ch.interp = AnimInterp::Linear;
    AnimKeyframe k{};
    k.rotation[3] = 1.0f;
    k.scale[0] = k.scale[1] = k.scale[2] = 1.0f;
    ch.keys = {k};
    return ch;
}

// A two-bone rig (Hips over Spine) at the identity bind pose, and a clip played on it with no retarget map.
// The engine runs for each test and shuts down also when an ASSERT ends the test early.
class ClipBonesMissingFromTheRigTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        ApplicationConfig config{};
        config.AssetDirectory = PathToUtf8(TestPaths::StagedEngineAssetsDir());
        ScriptsConfig scriptsConfig{};
        scriptsConfig.disableClr = true;
        EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);
        ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));
        Engine::Renderer::TestHooks::ClearClipCacheForTest();
    }

    void TearDown() override { EngineCore::GetInstance().Shutdown(); }

    uint32 MakeRig(bool withBoneNames)
    {
        auto& skeletons = Engine::Renderer::SkeletonStore::Instance();
        const uint32 skeletonId = skeletons.CreateSkeleton(2);
        auto* skeleton = skeletons.Get(skeletonId);
        skeleton->BoneCount = 2;
        skeleton->Parent = {-1, 0};
        if (withBoneNames)
            skeleton->BoneNames = {"Hips", "Spine"};
        constexpr float32 kIdentity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        skeleton->InverseBind.assign(std::begin(kIdentity), std::end(kIdentity));
        skeleton->InverseBind.insert(skeleton->InverseBind.end(), std::begin(kIdentity), std::end(kIdentity));
        skeleton->BindPose = skeleton->InverseBind;
        skeleton->RestTranslation.assign(6, 0.0f);
        skeleton->RestRotation = {0, 0, 0, 1, 0, 0, 0, 1};
        skeleton->RestScale.assign(6, 1.0f);
        skeleton->SkinJointCount = 2;
        skeleton->JointNodes = {0, 1};
        skeleton->SourceModelPath = std::filesystem::path("Synthetic") / "KnightRig.fbx";
        skeleton->BuildBoneNameLookup();
        m_BindPalette = skeleton->InverseBind;
        return skeletonId;
    }

    // Plays `channels`, keyed a quarter turn from the rest pose, for four frames; fills m_Warnings and m_Pose.
    void Play(uint32 skeletonId, std::vector<AnimChannel> channels)
    {
        for (AnimChannel& channel : channels)
        {
            channel.keys[0].rotation[2] = 0.70710678f;
            channel.keys[0].rotation[3] = 0.70710678f;
        }
        const GUID clipGuid = GUID::Generate();
        auto clip = MakeShared<AnimationClip>(clipGuid, std::filesystem::path("Synthetic") / "OtherRigWalk.anim");
        clip->SetChannelsAndDurationForTest(std::move(channels), 1.0f);
        ASSERT_TRUE(Engine::Renderer::TestHooks::SetClipCacheForTest(clipGuid, clip));

        auto& skeletons = Engine::Renderer::SkeletonStore::Instance();
        Components::AnimatorRef animatorRef{};
        animatorRef.ClipIndex = Engine::Renderer::ClipStore::Instance().GetIndexIfPresent(clipGuid);
        ASSERT_NE(animatorRef.ClipIndex, 0u);
        m_ClipIndex = animatorRef.ClipIndex;
        Components::SkeletonRef skeletonRef{};
        skeletonRef.skeletonId = skeletonId;
        skeletonRef.runtimeId = skeletons.CreateRuntime(skeletonId);

        // The system watches the AssetManager's events, so it ends before the engine shuts down.
        Engine::Renderer::RenderServices renderServices;
        Engine::Renderer::AnimationSystem system{&renderServices};
        ECS::World world{nullptr};
        Engine::Renderer::RegisterRenderWorldHooks(world);
        const ECS::EntityHandle character = world.CreateEntity();
        world.AddComponentImmediate(character, animatorRef);
        world.AddComponentImmediate(character, skeletonRef);
        TestLog::ScopedEngineLogCapture capture(&m_Warnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("ClipBonesMissing sink is live");
        for (int frame = 0; frame < 4; ++frame)
            system.Update(world, 1.0f / 30.0f);
        Logger::Log::Flush();
        if (const auto* runtime = skeletons.GetRuntime(skeletonRef.runtimeId))
            m_Pose = runtime->CompactSkinMatrices;
        ASSERT_FALSE(m_Warnings.empty()) << "the warning capture saw nothing";
        ASSERT_EQ(m_Pose.size(), m_BindPalette.size());
    }

    std::vector<std::string> m_Warnings;
    std::vector<float32> m_Pose;
    std::vector<float32> m_BindPalette;
    uint32 m_ClipIndex = 0;
};

} // namespace GameEngine
