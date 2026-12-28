#include <gtest/gtest.h>
#include "Core/Engine.h"
#include "Core/Application.h"
#include "Core/ApplicationPaths.h"
#include "Scripting/ScriptManager.h"
#include "ECS/Systems.h"
#include "ECSModules/Rendering/Systems/AnimationSystem.h"
#include "ECSModules/Rendering/Systems/AnimationGraphSystem.h"
#include "ECSModules/Rendering/Systems/AnimationGraphCompileFromModel.h"
#include "ECSModules/Rendering/Systems/CharacterGraphParamSystem.h"
#include "Animation/AnimationEventCollectorStore.h"
#include "Animation/AnimationGraph/AnimationGraphPlayer.h"
#include "Animation/AnimationGraph/AnimationGraphSerializer.h"
#include "Animation/AnimationGraph/AnimationGraphStore.h"
#include "Animation/Nodes/AdditiveBlendNode.h"
#include "Animation/Nodes/Blend2Node.h"
#include "Animation/Nodes/BlendSpace1DNode.h"
#include "Animation/Nodes/BlendSpace2DNode.h"
#include "Animation/Nodes/ClipPlayerNode.h"
#include "Animation/Nodes/LayeredBlendNode.h"
#include "Animation/Nodes/StateMachineNode.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "PhysicsECS/Components/CharacterController.h"
#include "Components/Transform.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "ChangedRowsSince.h"
#include "PlaybackTestSteps.h"
#include "Memory/AllocationCountScope.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "Animation/TimelineAsset.h"
#include "Components/Animation/TimelinePlaybackState.h"
#include "AssetCore/GUID.h"
#include "Scripting/ScriptingABI.h"
#include "Engine/Rendering/AnimationSampling.h"
#include "Engine/Rendering/AnimatorScenePlayback.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/RenderServices.h"
#include "Engine/Rendering/RenderWorldHooks.h"
#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/Systems/TimelinePlaybackSystem.h"
#include "Types/StringId.h"
#include "EngineLogCapture.h"
#include "StagedTestPaths.h"
#include "ClipBonesMissingFromTheRigTests.h"
#include "Animation/Skeleton/ClipChannelBones.h"
#include "Types/PathUtils.h"

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>

#include <nlohmann/json.hpp>

#include <cmath>
#include <numbers>
#include <optional>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <string>
#include <string_view>
#include <variant>
using namespace GameEngine;
namespace Playback = GameEngine::Engine::Renderer::Playback;

namespace {
    static void SetIdentity(float* m) { for (int i=0;i<16;++i) m[i]=0.0f; m[0]=m[5]=m[10]=m[15]=1.0f; }
}


TEST(AnimationSystemTests, SamplesTranslationAndBuildsPalette) {
    // Initialize engine minimally (creates AssetManager used by system paths)
    ApplicationConfig config{};
    config.AssetDirectory = TestPaths::StagedEngineAssetsDir().string();

    ScriptsConfig scriptsConfig{};
    scriptsConfig.disableClr = true;
    EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);

    EXPECT_TRUE(EngineCore::GetInstance().Initialize(config));

    // Skeleton: 1 bone, identity inverse bind, via SkeletonStore
    auto& skelStore = Engine::Renderer::SkeletonStore::Instance();
    uint32 skeletonId = skelStore.CreateSkeleton(1);
    auto* skel = skelStore.Get(skeletonId);
    ASSERT_NE(skel, nullptr);
    skel->Parent = { -1 };
    skel->InverseBind.resize(16); SetIdentity(skel->InverseBind.data());
    skel->BindPose.resize(16);    SetIdentity(skel->BindPose.data());
    skel->RestTranslation = { 0.0f, 0.0f, 0.0f };
    skel->RestRotation    = { 0.0f, 0.0f, 0.0f, 1.0f };
    skel->RestScale       = { 1.0f, 1.0f, 1.0f };
    skel->SkinJointCount = 1;
    skel->JointNodes = { 0 };

    // Build a synthetic clip: translation channel from (0,0,0) at t=0 to (1,0,0) at t=1
    GUID clipGuid = GUID::Generate();
    AnimKeyframe k0{}; k0.time=0.0f; k0.translation[0]=0.0f; k0.translation[1]=0.0f; k0.translation[2]=0.0f; k0.rotation[3]=1.0f; k0.scale[0]=k0.scale[1]=k0.scale[2]=1.0f;
    AnimKeyframe k1{}; k1.time=1.0f; k1.translation[0]=1.0f; k1.translation[1]=0.0f; k1.translation[2]=0.0f; k1.rotation[3]=1.0f; k1.scale[0]=k1.scale[1]=k1.scale[2]=1.0f;

    AnimChannel ch{}; ch.boneIndex = 0; ch.path = AnimPath::Translation; ch.keys = {k0, k1};
    auto clip = MakeShared<AnimationClip>(clipGuid, std::filesystem::path("Synthetic://Clip"));
    clip->SetChannelsAndDurationForTest(std::vector<AnimChannel>{ch}, 1.0f);

    // Inject into clip cache
    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    ASSERT_TRUE(Engine::Renderer::TestHooks::SetClipCacheForTest(clipGuid, clip));

    // AnimatorRef with fixed time (paused), pointing to the registered clip
    uint32 clipIndex = Engine::Renderer::ClipStore::Instance().GetIndexIfPresent(clipGuid);
    ASSERT_NE(clipIndex, 0u);

    Components::AnimatorRef animRef{};
    animRef.ClipIndex = clipIndex;
    animRef.AnchorTime = 0.5f; // halfway between keyframes
    animRef.Flags = Components::AnimatorRef::kFlag_Paused;

    // Run test hook via the modern AnimatorRef path
    Engine::Renderer::TestHooks::SampleByRefsForTest(animRef, skeletonId);

    // Verify skin palette in the per-entity runtime state that the hook created.
    const uint32 runtimeId = Engine::Renderer::TestHooks::GetLastTestRuntimeId();
    ASSERT_NE(runtimeId, 0u);
    auto* runtime = Engine::Renderer::SkeletonStore::Instance().GetRuntime(runtimeId);
    ASSERT_NE(runtime, nullptr);
    ASSERT_GE(runtime->CompactSkinMatrices.size(), 16u);
    EXPECT_NEAR(runtime->CompactSkinMatrices[12], 0.5f, 1e-4f);
    EXPECT_NEAR(runtime->CompactSkinMatrices[13], 0.0f, 1e-4f);
    EXPECT_NEAR(runtime->CompactSkinMatrices[14], 0.0f, 1e-4f);

    // Shutdown engine after test
    EngineCore::GetInstance().Shutdown();
}

TEST(AnimationSystemTests, SavesAndLoadsNativeAnimationClip)
{
    const std::filesystem::path tempPath =
        std::filesystem::temp_directory_path() / "gameengine-animation-save-load.anim";
    std::error_code ec;
    std::filesystem::remove(tempPath, ec);

    AnimationClip clip(GUID::Generate(), std::filesystem::path());
    const GUID model = GUID::Generate();
    clip.SetSource(AssetReference(model, AssetType::Model, "Source/Fox.glb"), 2u);
    const size_t channelIndex = clip.FindOrAddChannel(7u, "Spine", AnimPath::Translation);
    ASSERT_TRUE(clip.AddKeyframe(channelIndex, 0.0f));
    ASSERT_TRUE(clip.AddKeyframe(channelIndex, 1.0f));
    ASSERT_TRUE(clip.SetKeyframeComponentValue(channelIndex, 1.0f, 0u, 2.5f));
    ASSERT_TRUE(clip.SaveToPath(tempPath));

    AnimationClip loaded(GUID::Generate(), tempPath);
    ASSERT_TRUE(loaded.Load());
    ASSERT_EQ(loaded.GetChannels().size(), 1u);
    EXPECT_EQ(loaded.GetChannels()[0].boneIndex, 7u);
    EXPECT_EQ(loaded.GetChannels()[0].targetName, "Spine");
    EXPECT_NEAR(loaded.GetDuration(), 1.0f, 1e-4f);
    EXPECT_EQ(loaded.GetSourceModel().path, "Source/Fox.glb");
    EXPECT_EQ(loaded.GetSourceModel().guid, model);
    EXPECT_EQ(loaded.GetSourceAnimationIndex(), 2u);
    ASSERT_EQ(loaded.GetChannels()[0].keys.size(), 2u);
    EXPECT_NEAR(loaded.GetChannels()[0].keys[1].translation[0], 2.5f, 1e-4f);

    std::filesystem::remove(tempPath, ec);
}

// A save puts a new file in place of the clip's file and never writes into the old one, so a save that fails
// keeps the old clip whole. A hard link to the old file keeps its bytes.
TEST(AnimationSystemTests, ASaveReplacesTheClipFileAndDoesNotWriteIntoIt)
{
    const std::filesystem::path folder = std::filesystem::temp_directory_path() / "gameengine-animation-save-replaces";
    std::error_code ec;
    std::filesystem::remove_all(folder, ec);
    std::filesystem::create_directories(folder);
    const std::filesystem::path clipPath = folder / "Walk.anim";
    const std::filesystem::path linkPath = folder / "Walk.link";
    std::ofstream(clipPath, std::ios::binary) << "old clip";
    std::filesystem::create_hard_link(clipPath, linkPath);

    AnimationClip clip(GUID::Generate(), std::filesystem::path());
    const size_t channelIndex = clip.FindOrAddChannel(7u, "Spine", AnimPath::Translation);
    ASSERT_TRUE(clip.AddKeyframe(channelIndex, 0.0f));
    ASSERT_TRUE(clip.SaveToPath(clipPath));

    std::ifstream link(linkPath, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(link), std::istreambuf_iterator<char>()), "old clip");
    link.close();
    AnimationClip loaded(GUID::Generate(), clipPath);
    EXPECT_TRUE(loaded.Load());
    std::filesystem::remove_all(folder, ec);
}

// A clip file names the model it was made for as an asset reference, in the form of the engine's other asset files.
TEST(AnimationSystemTests, ClipFileNamesItsSourceModelAsAnAssetReference)
{
    const std::string model = GUID::Generate().ToString();
    AnimationClip made(GUID::Generate(), std::filesystem::path());
    const size_t channelIndex = made.FindOrAddChannel(7u, "Spine", AnimPath::Translation);
    ASSERT_TRUE(made.AddKeyframe(channelIndex, 0.0f));
    ASSERT_TRUE(made.AddKeyframe(channelIndex, 1.0f));
    Vector<uint8> bytes;
    ASSERT_TRUE(made.SaveToData(bytes));
    std::string text(bytes.begin(), bytes.end());
    ASSERT_EQ(text.front(), '{');
    text.insert(1, "\"source\": {\"model\": \"[path=\\\"Models/Fox.glb\\\" guid=\\\"" + model +
                       "\\\"]\", \"animationIndex\": 2}, ");

    AnimationClip loaded(GUID::Generate(), "Fox.anim");
    ASSERT_TRUE(loaded.LoadFromData({reinterpret_cast<const uint8*>(text.data()), text.size()}));
    EXPECT_EQ(loaded.GetSourceAnimationIndex(), 2u);
    Vector<uint8> saved;
    ASSERT_TRUE(loaded.SaveToData(saved));
    const std::string savedText(saved.begin(), saved.end());
    EXPECT_NE(savedText.find("\"model\""), std::string::npos) << savedText;
    EXPECT_NE(savedText.find("[path=\\\"Models/Fox.glb\\\" guid=\\\"" + model + "\\\"]"), std::string::npos)
        << savedText;
}

// A handle longer than the players' limit is held at the limit where it is written: by the clip reader, by a tangent
// edit and by a key added whole. So the Editor draws the handle that plays.
TEST(AnimationSystemTests, AHandleWeightIsHeldAtThePlayersLimitWhereItIsWritten)
{
    AnimationClip made(GUID::Generate(), std::filesystem::path());
    const size_t channelIndex = made.FindOrAddChannel(7u, "Spine", AnimPath::Translation);
    ASSERT_TRUE(made.AddKeyframe(channelIndex, 0.0f));
    ASSERT_TRUE(made.AddKeyframe(channelIndex, 1.0f));
    Vector<uint8> bytes;
    ASSERT_TRUE(made.SaveToData(bytes));
    nlohmann::json document = nlohmann::json::parse(bytes.begin(), bytes.end());
    for (nlohmann::json& key : document["channels"][0]["keys"])
    {
        key["inWeight"] = {0.9f, 0.02f, 0.25f, 0.9f};
        key["outWeight"] = {0.9f, 0.02f, 0.25f, 0.9f};
    }
    const std::string text = document.dump();

    AnimationClip loaded(GUID::Generate(), "Long.anim");
    ASSERT_TRUE(loaded.LoadFromData({reinterpret_cast<const uint8*>(text.data()), text.size()}));
    ASSERT_EQ(loaded.GetChannels().size(), 1u);
    const AnimKeyframe& read = loaded.GetChannels()[0].keys[1];
    EXPECT_EQ(read.inWeight[0], Math::kMaxKeyHandleWeight);
    EXPECT_EQ(read.inWeight[1], Math::kMinKeyHandleWeight);
    EXPECT_EQ(read.inWeight[2], 0.25f);
    EXPECT_EQ(read.outWeight[0], Math::kMaxKeyHandleWeight);

    ASSERT_TRUE(made.SetKeyframeTangent(channelIndex, 1.0f, 0u, true, 2.0f, 0.8f));
    EXPECT_EQ(made.GetChannels()[0].keys[1].inWeight[0], Math::kMaxKeyHandleWeight);
    AnimKeyframe whole = made.GetChannels()[0].keys[1];
    whole.time = 2.0f;
    whole.outWeight[2] = 0.7f;
    ASSERT_TRUE(made.AddKeyframeWithData(channelIndex, whole));
    EXPECT_EQ(made.GetChannels()[0].keys[2].outWeight[2], Math::kMaxKeyHandleWeight);
}

// The clip reader takes any text in source.model: an empty text names no model, an id that is not a GUID gives a
// null GUID and keeps the path, and a model named by its path alone is written and read back unchanged.
TEST(AnimationSystemTests, ClipFileSourceModelTextThatIsEmptyGarbledOrPathOnlyLoads)
{
    AnimationClip made(GUID::Generate(), std::filesystem::path());
    const size_t channelIndex = made.FindOrAddChannel(7u, "Spine", AnimPath::Translation);
    ASSERT_TRUE(made.AddKeyframe(channelIndex, 0.0f));
    Vector<uint8> bytes;
    ASSERT_TRUE(made.SaveToData(bytes));
    const std::string base(bytes.begin(), bytes.end());
    ASSERT_EQ(base.front(), '{');
    const auto load = [&](AnimationClip& clip, const std::string& modelText)
    {
        std::string text = base;
        text.insert(1, "\"source\": {\"model\": \"" + modelText + "\", \"animationIndex\": 1}, ");
        return clip.LoadFromData({reinterpret_cast<const uint8*>(text.data()), text.size()});
    };

    AnimationClip empty(GUID::Generate(), "Empty.anim");
    ASSERT_TRUE(load(empty, ""));
    EXPECT_FALSE(empty.NamesSourceModel());
    EXPECT_EQ(empty.GetChannels().size(), 1u);

    AnimationClip unterminated(GUID::Generate(), "Unterminated.anim");
    ASSERT_TRUE(load(unterminated, "[path=\\\"Models/Fox.glb"));
    EXPECT_FALSE(unterminated.NamesSourceModel());
    EXPECT_EQ(unterminated.GetChannels().size(), 1u);

    AnimationClip garbled(GUID::Generate(), "Garbled.anim");
    ASSERT_TRUE(load(garbled, "[path=\\\"Models/Fox.glb\\\" guid=\\\"zzzzzzzz-zzzz-zzzz-zzzz-zzzzzzzzzzzz\\\"]"));
    EXPECT_TRUE(garbled.GetSourceModel().guid.IsNull());
    EXPECT_EQ(garbled.GetSourceModel().path, "Models/Fox.glb");
    EXPECT_EQ(garbled.GetChannels().size(), 1u);

    AnimationClip pathOnly(GUID::Generate(), std::filesystem::path());
    pathOnly.CopyFrom(made);
    pathOnly.SetSource(AssetReference(GUID::Null(), AssetType::Model, "Models/Fox.glb"), 1u);
    Vector<uint8> written;
    ASSERT_TRUE(pathOnly.SaveToData(written));
    AnimationClip read(GUID::Generate(), "Read.anim");
    ASSERT_TRUE(read.LoadFromData({written.data(), written.size()}));
    EXPECT_TRUE(read.GetSourceModel().guid.IsNull());
    EXPECT_EQ(read.GetSourceModel().path, "Models/Fox.glb");
    EXPECT_EQ(read.GetSourceAnimationIndex(), 1u);
    Vector<uint8> rewritten;
    ASSERT_TRUE(read.SaveToData(rewritten));
    EXPECT_EQ(std::string(rewritten.begin(), rewritten.end()), std::string(written.begin(), written.end()));
}

TEST(AnimationSystemTests, SupportsAuthoringOperationsOnAnimationClip)
{
    AnimationClip clip(GUID::Generate(), std::filesystem::path());
    const size_t channelIndex = clip.FindOrAddChannel(0u, "Root", AnimPath::Scale);

    ASSERT_TRUE(clip.AddKeyframe(channelIndex, 0.0f));
    ASSERT_TRUE(clip.SetKeyframeComponentValue(channelIndex, 0.0f, 0u, 1.25f));
    ASSERT_TRUE(clip.DuplicateKeyframe(channelIndex, 0.0f, 0.5f));
    std::vector<AnimKeyframe> keys = clip.GetChannels()[channelIndex].keys;
    keys[1].time = 1.0f;
    ASSERT_TRUE(clip.SetChannelKeys(channelIndex, keys));
    ASSERT_TRUE(clip.SetChannelInterpolation(channelIndex, AnimInterp::CubicSpline));
    ASSERT_TRUE(clip.RemoveKeyframe(channelIndex, 0.0f));

    ASSERT_EQ(clip.GetChannels().size(), 1u);
    EXPECT_EQ(clip.GetChannels()[0].interp, AnimInterp::CubicSpline);
    ASSERT_EQ(clip.GetChannels()[0].keys.size(), 1u);
    EXPECT_NEAR(clip.GetChannels()[0].keys[0].time, 1.0f, 1e-4f);
    EXPECT_NEAR(clip.GetChannels()[0].keys[0].scale[0], 1.25f, 1e-4f);
}

// The new keys of a channel stand in the order of time, and two keys at one time keep their order. The duration follows the
// times.
TEST(AnimationSystemTests, SetChannelKeysSortsTheKeysAndUpdatesTheDuration)
{
    AnimChannel channel{};
    channel.path = AnimPath::Translation;
    for (const float time : {0.0f, 0.5f, 1.0f})
    {
        AnimKeyframe key{};
        key.time = time;
        key.translation[0] = time;
        channel.keys.push_back(key);
    }
    AnimationClip clip(GUID::Generate(), std::filesystem::path("Synthetic://SetKeysTest"));
    clip.SetChannelsAndDurationForTest({channel}, 1.0f);

    std::vector<AnimKeyframe> keys = channel.keys;
    keys[1].translation[0] = 7.0f;
    ASSERT_TRUE(clip.SetChannelKeys(0u, keys));
    EXPECT_FLOAT_EQ(clip.GetChannels()[0].keys[1].translation[0], 7.0f);
    EXPECT_FLOAT_EQ(clip.GetDuration(), 1.0f);

    keys[0].time = 1.0f;
    keys[1].time = 1.5f;
    ASSERT_TRUE(clip.SetChannelKeys(0u, keys));
    const std::vector<AnimKeyframe>& held = clip.GetChannels()[0].keys;
    ASSERT_EQ(held.size(), 3u);
    EXPECT_FLOAT_EQ(held[0].translation[0], 0.0f);
    EXPECT_FLOAT_EQ(held[1].translation[0], 1.0f);
    EXPECT_FLOAT_EQ(held[2].translation[0], 7.0f);
    EXPECT_FLOAT_EQ(clip.GetDuration(), 1.5f);
    EXPECT_FALSE(clip.SetChannelKeys(99u, keys));
}

// A clip that ends behind its last key holds its last pose until its end. An edit keeps that end, and only a key past it makes
// the clip longer. The end follows the last key from then on. A clip without a key has no length.
TEST(AnimationSystemTests, AnEditKeepsTheTimeThatHoldsTheLastPose)
{
    AnimChannel channel{};
    channel.path = AnimPath::Translation;
    channel.keys.resize(2u);
    channel.keys[1].time = 1.0f;
    AnimationClip clip(GUID::Generate(), std::filesystem::path("Synthetic://HeldPoseTest"));
    clip.SetChannelsAndDurationForTest({channel}, 2.0f);
    ASSERT_TRUE(clip.AddKeyframe(0u, 1.5f));
    EXPECT_FLOAT_EQ(clip.GetDuration(), 2.0f);
    AnimKeyframe key{};
    key.time = 1.25f;
    ASSERT_TRUE(clip.AddKeyframeWithData(0u, key));
    EXPECT_FLOAT_EQ(clip.GetDuration(), 2.0f);
    ASSERT_TRUE(clip.DuplicateKeyframe(0u, 1.5f, 1.75f));
    EXPECT_FLOAT_EQ(clip.GetDuration(), 2.0f);
    ASSERT_TRUE(clip.RemoveKeyframe(0u, 1.75f));
    EXPECT_FLOAT_EQ(clip.GetDuration(), 2.0f);
    ASSERT_TRUE(clip.ResampleBakedChannelToCurve(0u));
    EXPECT_FLOAT_EQ(clip.GetDuration(), 2.0f);
    ASSERT_TRUE(clip.SetChannelKeys(0u, channel.keys));
    EXPECT_FLOAT_EQ(clip.GetDuration(), 2.0f);

    ASSERT_TRUE(clip.AddKeyframe(0u, 2.5f));
    EXPECT_FLOAT_EQ(clip.GetDuration(), 2.5f);
    ASSERT_TRUE(clip.RemoveKeyframe(0u, 2.5f));
    EXPECT_FLOAT_EQ(clip.GetDuration(), 1.0f) << "the end does not follow the last key";

    clip.SetDuration(2.0f);
    ASSERT_TRUE(clip.RemoveKeyframe(0u, 1.0f));
    ASSERT_TRUE(clip.RemoveKeyframe(0u, 0.0f));
    EXPECT_TRUE(clip.IsEmpty()) << "a clip of " << clip.GetDuration() << " s without a key";
}

// A clip file can name a length before its last key when a person wrote it. The clip ends at the key.
TEST(AnimationSystemTests, ASavedLengthBeforeTheLastKeyEndsAtThatKey)
{
    constexpr std::string_view kText = R"({"version": 1, "duration": 0.5, "channels": [
        {"targetName": "Hips", "path": "Translation", "keys": [{"time": 0.0}, {"time": 1.0}]}]})";
    AnimationClip clip(GUID::Generate(), std::filesystem::path("Synthetic://ShortLengthTest"));
    ASSERT_TRUE(clip.RestoreFromData(Vector<uint8>(kText.begin(), kText.end())));
    EXPECT_FLOAT_EQ(clip.GetDuration(), 1.0f);
}

// =============================================================================
// IsClipSkeletonGPUSafe gate tests, on a 4-bone skeleton named {"Hips", "Spine", "End", "End"}.
// The gate accepts a channel when SkeletonData::BoneOfChannel gives its stored bone: a shared name passes when
// the stored bone has it, and a clip made on another bone order fails.
// =============================================================================

namespace {

uint32 MakeDuplicateNameSkeleton()
{
    auto& skStore = Engine::Renderer::SkeletonStore::Instance();
    uint32 skeletonId = skStore.CreateSkeleton(4);
    auto* skel = skStore.Get(skeletonId);
    skel->BoneCount = 4;
    skel->Parent = { -1, 0, 1, 2 };
    skel->BoneNames = { "Hips", "Spine", "End", "End" };
    skel->RestTranslation.assign(12, 0.0f);
    skel->RestRotation = { 0,0,0,1, 0,0,0,1, 0,0,0,1, 0,0,0,1 };
    skel->RestScale.assign(12, 1.0f);
    skel->BuildBoneNameLookup();
    return skeletonId;
}

uint32 RegisterClipForGateTest(std::vector<AnimChannel>&& channels, const char* sourcePath = "Synthetic://GateTest")
{
    GUID g = GUID::Generate();
    auto clip = MakeShared<AnimationClip>(g, std::filesystem::path(sourcePath));
    clip->SetChannelsAndDurationForTest(std::move(channels), 1.0f);
    Engine::Renderer::TestHooks::SetClipCacheForTest(g, clip);
    return Engine::Renderer::ClipStore::Instance().GetIndexIfPresent(g);
}

} // namespace

TEST(AnimationSystemGateTests, DuplicateNameSameFBX_PassesGate)
{
    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    uint32 skeletonId = MakeDuplicateNameSkeleton();

    // Same-FBX: each channel's stored boneIndex points to a bone whose name
    // matches its targetNameId. Two "End" channels target indices 2 and 3
    // — duplicate names but self-consistent storage.
    std::vector<AnimChannel> channels = {
        MakeRotationChannelByName(0, "Hips"),
        MakeRotationChannelByName(1, "Spine"),
        MakeRotationChannelByName(2, "End"), // first "End"
        MakeRotationChannelByName(3, "End"), // second "End" — would collapse via ResolveBoneIndex
    };
    uint32 clipIndex = RegisterClipForGateTest(std::move(channels));
    ASSERT_NE(clipIndex, 0u);

    EXPECT_TRUE(Engine::Renderer::TestHooks::IsClipSkeletonGPUSafeForTest(skeletonId, clipIndex))
        << "Self-consistent duplicate-name FBX clip should pass the new gate";
}

// The GPU route writes the stored bone, so the CPU route's binding must give the stored bone too.
TEST(AnimationSystemGateTests, ANameTwoBonesShareDrivesTheStoredBoneOnBothRoutes)
{
    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    const uint32 skeletonId = MakeDuplicateNameSkeleton();
    const uint32 clipIndex = RegisterClipForGateTest({MakeRotationChannelByName(3, "End")}); // the second "End"
    ASSERT_NE(clipIndex, 0u);

    EXPECT_TRUE(Engine::Renderer::TestHooks::IsClipSkeletonGPUSafeForTest(skeletonId, clipIndex));
    const auto& skeleton = *Engine::Renderer::SkeletonStore::Instance().Get(skeletonId);
    const auto clip = Engine::Renderer::ClipStore::Instance().Get(clipIndex);
    EXPECT_EQ(Animation::BindClipChannels(skeleton, *clip).Bones, std::vector<uint32>{3u})
        << "the CPU route drives the bone that the GPU route drives";
}

TEST(AnimationSystemGateTests, CrossRigPositionalMismatch_FailsGate)
{
    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    uint32 skeletonId = MakeDuplicateNameSkeleton();

    // Cross-rig: channel says "Spine" with stored index 0 (which is "Hips"
    // in THIS skeleton). BoneNameIds[0] = hash("Hips") != hash("Spine") →
    // should fail the gate and route to CPU.
    std::vector<AnimChannel> channels = {
        MakeRotationChannelByName(0, "Spine"), // wrong: index 0 is "Hips" here
    };
    uint32 clipIndex = RegisterClipForGateTest(std::move(channels));
    ASSERT_NE(clipIndex, 0u);

    EXPECT_FALSE(Engine::Renderer::TestHooks::IsClipSkeletonGPUSafeForTest(skeletonId, clipIndex))
        << "Cross-rig positional mismatch should fail the gate";
}

// The test hook makes a new system for each ask, so the other gate tests read only a cache miss.
// This test asks one system twice for each pair: the second answer comes from the cache.
TEST(AnimationSystemGateTests, ASecondAskOfOneSystemReturnsTheFirstAnswer)
{
    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    const uint32 skeletonId = MakeDuplicateNameSkeleton();
    const uint32 safeClip = RegisterClipForGateTest({MakeRotationChannelByName(0, "Hips")});
    const uint32 unsafeClip = RegisterClipForGateTest({MakeRotationChannelByName(0, "Spine")});
    ASSERT_NE(safeClip, 0u);
    ASSERT_NE(unsafeClip, 0u);
    const auto* skeleton = Engine::Renderer::SkeletonStore::Instance().Get(skeletonId);
    ASSERT_NE(skeleton, nullptr);
    auto& clipStore = Engine::Renderer::ClipStore::Instance();

    Engine::Renderer::AnimationSystem system(nullptr);
    for (int ask = 0; ask < 2; ++ask)
    {
        EXPECT_TRUE(system.IsClipSkeletonGPUSafe(skeletonId, safeClip, *skeleton, clipStore.Get(safeClip).get()))
            << "ask " << ask;
        EXPECT_FALSE(system.IsClipSkeletonGPUSafe(skeletonId, unsafeClip, *skeleton, clipStore.Get(unsafeClip).get()))
            << "ask " << ask;
    }
}

// A model reload writes new bone names into the same skeleton id. One system's next ask reads the new names.
TEST(AnimationSystemGateTests, ASkeletonWriteChangesTheAnswerOfOneSystem)
{
    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    auto& skeletons = Engine::Renderer::SkeletonStore::Instance();
    const uint32 skeletonId = MakeDuplicateNameSkeleton();
    const uint32 clipIndex = RegisterClipForGateTest({MakeRotationChannelByName(0, "Hips")});
    ASSERT_NE(clipIndex, 0u);
    auto* skeleton = skeletons.Get(skeletonId);
    ASSERT_NE(skeleton, nullptr);
    auto& clipStore = Engine::Renderer::ClipStore::Instance();
    Engine::Renderer::AnimationSystem system(nullptr);
    ASSERT_TRUE(system.IsClipSkeletonGPUSafe(skeletonId, clipIndex, *skeleton, clipStore.Get(clipIndex).get()));

    skeleton->BoneNames = {"Spine", "Hips", "End", "End"};
    skeleton->BuildBoneNameLookup();
    skeletons.SkeletonWritten(skeletonId);
    EXPECT_FALSE(system.IsClipSkeletonGPUSafe(skeletonId, clipIndex, *skeleton, clipStore.Get(clipIndex).get()))
        << "bone 0 is no longer Hips: the GPU path would drive Spine";

    skeleton->BoneNames = {"Hips", "Spine", "End", "End"};
    skeleton->BuildBoneNameLookup();
    skeletons.SkeletonWritten(skeletonId);
    EXPECT_TRUE(system.IsClipSkeletonGPUSafe(skeletonId, clipIndex, *skeleton, clipStore.Get(clipIndex).get()))
        << "the names match again: the pair goes back to the GPU path";
}

// A store slot takes a new clip (a model reload), or a clip changes its channels in place (a reload of its file, an edit).
TEST(AnimationSystemGateTests, AClipWriteChangesTheAnswerOfOneSystem)
{
    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    const uint32 skeletonId = MakeDuplicateNameSkeleton();
    const GUID guid = GUID::Generate();
    auto clip = MakeShared<AnimationClip>(guid, std::filesystem::path("Synthetic://GateTest"));
    clip->SetChannelsAndDurationForTest({MakeRotationChannelByName(0, "Hips")}, 1.0f);
    ASSERT_TRUE(Engine::Renderer::TestHooks::SetClipCacheForTest(guid, clip));
    auto& clipStore = Engine::Renderer::ClipStore::Instance();
    const uint32 clipIndex = clipStore.GetIndexIfPresent(guid);
    const auto* skeleton = Engine::Renderer::SkeletonStore::Instance().Get(skeletonId);
    ASSERT_NE(skeleton, nullptr);
    Engine::Renderer::AnimationSystem system(nullptr);
    ASSERT_TRUE(system.IsClipSkeletonGPUSafe(skeletonId, clipIndex, *skeleton, clipStore.Get(clipIndex).get()));

    // Each clip is written once: the two stamps must still differ.
    auto replacement = MakeShared<AnimationClip>(guid, std::filesystem::path("Synthetic://GateTest"));
    replacement->SetChannelsAndDurationForTest({MakeRotationChannelByName(0, "Spine")}, 1.0f);
    ASSERT_TRUE(Engine::Renderer::TestHooks::SetClipCacheForTest(guid, replacement));
    ASSERT_EQ(clipStore.GetIndexIfPresent(guid), clipIndex);
    EXPECT_FALSE(system.IsClipSkeletonGPUSafe(skeletonId, clipIndex, *skeleton, clipStore.Get(clipIndex).get()))
        << "the slot holds a new clip that drives Spine through bone 0, which is Hips";

    replacement->SetChannelsAndDurationForTest({MakeRotationChannelByName(0, "Hips")}, 1.0f);
    EXPECT_TRUE(system.IsClipSkeletonGPUSafe(skeletonId, clipIndex, *skeleton, clipStore.Get(clipIndex).get()))
        << "the clip now matches the rig: the pair goes back to the GPU path";
}

// Each writer of a clip's channel list sets a new channels stamp. A key edit does not.
namespace {

Vector<uint8> EditableClipBytes()
{
    AnimationClip made(GUID::Generate(), std::filesystem::path());
    made.FindOrAddChannel(1u, "Spine", AnimPath::Rotation);
    Vector<uint8> bytes;
    EXPECT_TRUE(made.SaveToData(bytes));
    return bytes;
}

} // namespace

TEST(AnimationClipChannelsStampTests, LoadFromDataSetsANewStamp)
{
    AnimationClip clip(GUID::Generate(), std::filesystem::path("Synthetic/Stamp.anim"));
    const uint64 before = clip.GetChannelsStamp();
    const Vector<uint8> bytes = EditableClipBytes();
    ASSERT_TRUE(clip.LoadFromData(bytes));
    EXPECT_NE(clip.GetChannelsStamp(), before);
}

TEST(AnimationClipChannelsStampTests, LoadFbxClipsFromDataSetsANewStampOnEachClip)
{
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic/Stamp.fbx"));
    clip->SetChannelsAndDurationForTest({MakeRotationChannelByName(0, "Hips")}, 1.0f);
    const uint64 before = clip->GetChannelsStamp();
    const std::vector<uint8> notFbx = {1, 2, 3, 4};
    const std::shared_ptr<AnimationClip> clips[] = {clip};
    AnimationClip::LoadFbxClipsFromData(notFbx, clips);
    EXPECT_TRUE(clip->GetChannels().empty()) << "a load that fails leaves no channels";
    EXPECT_NE(clip->GetChannelsStamp(), before);
}

TEST(AnimationClipChannelsStampTests, RestoreFromDataSetsANewStampAlsoWhenItRefuses)
{
    AnimationClip clip(GUID::Generate(), std::filesystem::path());
    const uint64 before = clip.GetChannelsStamp();
    ASSERT_TRUE(clip.RestoreFromData(EditableClipBytes()));
    const uint64 restored = clip.GetChannelsStamp();
    EXPECT_NE(restored, before);

    const std::string notJson = "not json";
    EXPECT_FALSE(clip.RestoreFromData(Vector<uint8>(notJson.begin(), notJson.end())));
    EXPECT_TRUE(clip.GetChannels().empty()) << "a refused restore clears the channels";
    EXPECT_NE(clip.GetChannelsStamp(), restored);
}

TEST(AnimationClipChannelsStampTests, CopyFromSetsANewStamp)
{
    AnimationClip source(GUID::Generate(), std::filesystem::path());
    source.FindOrAddChannel(1u, "Spine", AnimPath::Rotation);
    AnimationClip copy(GUID::Generate(), std::filesystem::path());
    const uint64 before = copy.GetChannelsStamp();
    copy.CopyFrom(source);
    EXPECT_NE(copy.GetChannelsStamp(), before);
    EXPECT_NE(copy.GetChannelsStamp(), source.GetChannelsStamp()) << "a stamp names one write of one clip";
}

TEST(AnimationClipChannelsStampTests, SetChannelsAndDurationForTestSetsANewStamp)
{
    AnimationClip clip(GUID::Generate(), std::filesystem::path());
    const uint64 before = clip.GetChannelsStamp();
    clip.SetChannelsAndDurationForTest({MakeRotationChannelByName(0, "Hips")}, 1.0f);
    EXPECT_NE(clip.GetChannelsStamp(), before);
}

TEST(AnimationClipChannelsStampTests, FindOrAddChannelSetsANewStampWhenItAddsOrNamesAChannel)
{
    AnimationClip clip(GUID::Generate(), std::filesystem::path());
    const uint64 empty = clip.GetChannelsStamp();
    const size_t channel = clip.FindOrAddChannel(1u, "", AnimPath::Rotation);
    const uint64 added = clip.GetChannelsStamp();
    EXPECT_NE(added, empty);

    EXPECT_EQ(clip.FindOrAddChannel(1u, "", AnimPath::Rotation), channel);
    EXPECT_EQ(clip.GetChannelsStamp(), added) << "a find that changes nothing writes nothing";
    ASSERT_TRUE(clip.AddKeyframe(channel, 0.0f));
    EXPECT_EQ(clip.GetChannelsStamp(), added) << "a key edit changes no channel's bone, name or path";

    EXPECT_EQ(clip.FindOrAddChannel(1u, "Spine", AnimPath::Rotation), channel);
    EXPECT_NE(clip.GetChannelsStamp(), added) << "the unnamed channel takes the name";
}

TEST(AnimationClipChannelsStampTests, UnloadSetsANewStamp)
{
    AnimationClip clip(GUID::Generate(), std::filesystem::path());
    clip.SetChannelsAndDurationForTest({MakeRotationChannelByName(0, "Hips")}, 1.0f);
    const uint64 before = clip.GetChannelsStamp();
    clip.Unload();
    EXPECT_NE(clip.GetChannelsStamp(), before);
}

TEST(AnimationSystemGateTests, LegacyClipNullNameId_PassesGate)
{
    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    uint32 skeletonId = MakeDuplicateNameSkeleton();

    // Legacy clip: targetNameId=0 means trust stored boneIndex without
    // name-resolution check. Should pass even when bone has a different
    // (or empty) name — there's no name to verify against.
    std::vector<AnimChannel> channels = {
        MakeRotationChannelByName(0, ""), // empty name → targetNameId=0
        MakeRotationChannelByName(1, ""),
    };
    uint32 clipIndex = RegisterClipForGateTest(std::move(channels));
    ASSERT_NE(clipIndex, 0u);

    EXPECT_TRUE(Engine::Renderer::TestHooks::IsClipSkeletonGPUSafeForTest(skeletonId, clipIndex))
        << "Legacy clip (targetNameId=0) should pass the gate";
}

TEST(AnimationSystemGateTests, OutOfRangeBoneIndex_FailsGate)
{
    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    uint32 skeletonId = MakeDuplicateNameSkeleton();

    // Channel claims bone index 99 in a 4-bone skeleton — out of range.
    // Even if the name "Hips" is in the lookup at index 0, the stored
    // index doesn't point to a valid bone in THIS skeleton, so GPU
    // upload would write past the bone palette. Must fail.
    AnimChannel oob = MakeRotationChannelByName(0, "Hips");
    oob.boneIndex = 99;
    std::vector<AnimChannel> channels = { std::move(oob) };
    uint32 clipIndex = RegisterClipForGateTest(std::move(channels));
    ASSERT_NE(clipIndex, 0u);

    EXPECT_FALSE(Engine::Renderer::TestHooks::IsClipSkeletonGPUSafeForTest(skeletonId, clipIndex))
        << "Out-of-range stored boneIndex must fail the gate";
}

// A named channel with no stored bone, whose name no bone has: it finds no bone, so the GPU route refuses the pair.
TEST(AnimationSystemGateTests, ANamedChannelThatFindsNoBoneFailsGate)
{
    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    const uint32 skeletonId = MakeDuplicateNameSkeleton();
    AnimChannel lost = MakeRotationChannelByName(0, "Tail");
    lost.boneIndex = UINT32_MAX;
    const uint32 clipIndex = RegisterClipForGateTest({lost});
    ASSERT_NE(clipIndex, 0u);

    EXPECT_FALSE(Engine::Renderer::TestHooks::IsClipSkeletonGPUSafeForTest(skeletonId, clipIndex));
}

// A skeleton with no bone names places a named channel by its stored index, on both routes.
TEST(AnimationSystemGateTests, ANamedClipOnASkeletonWithNoBoneNamesPassesGate)
{
    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    const uint32 skeletonId = MakeDuplicateNameSkeleton();
    auto* skeleton = Engine::Renderer::SkeletonStore::Instance().Get(skeletonId);
    skeleton->BoneNames.assign(skeleton->BoneCount, std::string{});
    skeleton->BuildBoneNameLookup();
    ASSERT_EQ(skeleton->BoneNameIds.size(), skeleton->BoneCount);
    ASSERT_TRUE(skeleton->BoneNameLookup.empty());
    const uint32 clipIndex = RegisterClipForGateTest({MakeRotationChannelByName(2, "End")});
    ASSERT_NE(clipIndex, 0u);

    EXPECT_TRUE(Engine::Renderer::TestHooks::IsClipSkeletonGPUSafeForTest(skeletonId, clipIndex));
    const auto clip = Engine::Renderer::ClipStore::Instance().Get(clipIndex);
    EXPECT_EQ(Animation::BindClipChannels(*skeleton, *clip).Bones, std::vector<uint32>{2u})
        << "the CPU route drives the stored bone that the GPU route drives";
}

// The GPU animation kernel holds 256 bones of the joint closure (the skin's joints and their
// ancestors) and walks 64 hierarchy levels; a skeleton over either limit animates on the CPU
// path and says so once, naming its model.
namespace {

// A skeleton of `parent.size()` nodes whose skin names `jointNodes`, finished the way the model
// loaders finish one, from the model file `modelName`.
uint32 MakeSkinnedSkeleton(std::vector<int32> parent, std::vector<uint32> jointNodes, const char* modelName)
{
    auto& skStore = Engine::Renderer::SkeletonStore::Instance();
    const uint32 nodeCount = static_cast<uint32>(parent.size());
    const uint32 skeletonId = skStore.CreateSkeleton(nodeCount);
    auto* skel = skStore.Get(skeletonId);
    skel->BoneCount = nodeCount;
    skel->Parent = std::move(parent);
    skel->SkinJointCount = static_cast<uint32>(jointNodes.size());
    skel->JointNodes = std::move(jointNodes);
    skel->SourceModelPath = std::filesystem::path("Synthetic") / modelName;
    skel->ComputeTopologicalSort();
    return skeletonId;
}

// `nodeCount` nodes, node 0 the root of all others; the skin names nodes 0 .. jointCount - 1.
uint32 MakeFlatSkeleton(uint32 nodeCount, uint32 jointCount, const char* modelName)
{
    std::vector<int32> parent(nodeCount, 0);
    parent[0] = -1;
    std::vector<uint32> jointNodes(jointCount);
    for (uint32 joint = 0; joint < jointCount; ++joint)
        jointNodes[joint] = joint;
    return MakeSkinnedSkeleton(std::move(parent), std::move(jointNodes), modelName);
}

// A chain of `levels` joints, one per hierarchy level.
uint32 MakeChainSkeleton(uint32 levels, const char* modelName)
{
    std::vector<int32> parent(levels);
    std::vector<uint32> jointNodes(levels);
    for (uint32 node = 0; node < levels; ++node)
    {
        parent[node] = static_cast<int32>(node) - 1;
        jointNodes[node] = node;
    }
    return MakeSkinnedSkeleton(std::move(parent), std::move(jointNodes), modelName);
}

struct GpuRoute
{
    bool GpuSafe = false;
    std::vector<std::string> Warnings;
};

// Routes a one-channel clip on `skeletonId`, capturing the engine's warnings.
GpuRoute RouteOneChannelClip(uint32 skeletonId)
{
    const uint32 clipIndex = RegisterClipForGateTest({MakeRotationChannelByName(0, "")});
    GpuRoute route;
    {
        TestLog::ScopedEngineLogCapture capture(&route.Warnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("AnimationSystemGateTests sink is live");
        route.GpuSafe = Engine::Renderer::TestHooks::IsClipSkeletonGPUSafeForTest(skeletonId, clipIndex);
        Logger::Log::Flush();
    }
    return route;
}

} // namespace

TEST(AnimationSystemGateTests, JointClosureOverTheBoneLimitRoutesToCpuWithAWarning)
{
    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    const GpuRoute atLimit = RouteOneChannelClip(MakeFlatSkeleton(256, 256, "AtBoneLimit.glb"));
    const uint32 overLimitSkeleton = MakeFlatSkeleton(257, 257, "OverBoneLimit.glb");
    const GpuRoute overLimit = RouteOneChannelClip(overLimitSkeleton);
    // A second clip, through a second animation system, on the same skeleton.
    const GpuRoute overLimitAgain = RouteOneChannelClip(overLimitSkeleton);

    ASSERT_EQ(TestLog::CountLinesContaining(atLimit.Warnings, "sink is live"), 1u);
    EXPECT_TRUE(atLimit.GpuSafe);
    EXPECT_EQ(TestLog::CountLinesContaining(atLimit.Warnings, "AtBoneLimit.glb"), 0u);

    ASSERT_EQ(TestLog::CountLinesContaining(overLimit.Warnings, "sink is live"), 1u);
    EXPECT_FALSE(overLimit.GpuSafe);
    ASSERT_EQ(TestLog::CountLinesContaining(overLimit.Warnings, "OverBoneLimit.glb"), 1u);
    const std::string warning = TestLog::FirstLineContaining(overLimit.Warnings, "OverBoneLimit.glb");
    EXPECT_NE(warning.find("257"), std::string::npos) << warning;
    EXPECT_NE(warning.find("256"), std::string::npos) << warning;
    EXPECT_NE(warning.find("CPU"), std::string::npos) << warning;

    ASSERT_EQ(TestLog::CountLinesContaining(overLimitAgain.Warnings, "sink is live"), 1u);
    EXPECT_FALSE(overLimitAgain.GpuSafe);
    EXPECT_EQ(TestLog::CountLinesContaining(overLimitAgain.Warnings, "OverBoneLimit.glb"), 0u)
        << "the warning is logged once per skeleton, not once per animation system";
}

// A clip file stores one bad bone index, and nothing names the bone. The GPU clip upload sizes
// its per-bone tables by the largest index, so the gate refuses the clip with one warning per
// clip, and the CPU path plays the other channels.
TEST(AnimationSystemGateTests, StoredBoneIndexPastTheSkeletonRoutesToCpuWithAWarning)
{
    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    constexpr uint32 kCorruptBoneIndex = 0xFFFFFF00u;
    const uint32 unnamedSkeleton = MakeFlatSkeleton(4, 4, "UnnamedRig.glb");
    const uint32 namedSkeleton = MakeDuplicateNameSkeleton();

    AnimChannel moved = MakeRotationChannelByName(0, "");
    moved.path = AnimPath::Translation;
    moved.keys[0].translation[0] = 1.0f;
    AnimChannel corrupt = MakeRotationChannelByName(0, "");
    corrupt.boneIndex = kCorruptBoneIndex;
    const uint32 clipIndex = RegisterClipForGateTest({moved, corrupt}, "Synthetic/CorruptBoneIndex.glb");
    ASSERT_NE(clipIndex, 0u);
    AnimChannel atBoneCount = MakeRotationChannelByName(0, "");
    atBoneCount.boneIndex = 4;
    const uint32 atBoneCountClipIndex = RegisterClipForGateTest({atBoneCount}, "Synthetic/IndexAtBoneCount.glb");

    std::vector<std::string> warnings;
    bool unnamedSafe = true;
    bool unnamedSafeAgain = true;
    bool namedSafe = true;
    bool atBoneCountSafe = true;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("AnimationSystemGateTests sink is live");
        unnamedSafe = Engine::Renderer::TestHooks::IsClipSkeletonGPUSafeForTest(unnamedSkeleton, clipIndex);
        // A second animation system asks again.
        unnamedSafeAgain = Engine::Renderer::TestHooks::IsClipSkeletonGPUSafeForTest(unnamedSkeleton, clipIndex);
        namedSafe = Engine::Renderer::TestHooks::IsClipSkeletonGPUSafeForTest(namedSkeleton, clipIndex);
        atBoneCountSafe = Engine::Renderer::TestHooks::IsClipSkeletonGPUSafeForTest(unnamedSkeleton, atBoneCountClipIndex);
        Logger::Log::Flush();
    }

    ASSERT_EQ(TestLog::CountLinesContaining(warnings, "sink is live"), 1u);
    EXPECT_FALSE(atBoneCountSafe) << "an index equal to the bone count is one past the last bone";
    EXPECT_FALSE(unnamedSafe);
    EXPECT_FALSE(unnamedSafeAgain);
    EXPECT_FALSE(namedSafe) << "a channel with no name is placed by its stored index on a named skeleton too";
    ASSERT_EQ(TestLog::CountLinesContaining(warnings, "'CorruptBoneIndex'"), 1u)
        << "the warning is logged once per clip";
    const std::string warning = TestLog::FirstLineContaining(warnings, "'CorruptBoneIndex'");
    EXPECT_NE(warning.find(std::to_string(kCorruptBoneIndex)), std::string::npos) << warning;
    EXPECT_NE(warning.find("4 bones"), std::string::npos) << warning;
    EXPECT_NE(warning.find("CPU"), std::string::npos) << warning;
    EXPECT_NE(warning.find("or play it on that model"), std::string::npos) << warning;

    // The CPU path skips the corrupt channel and plays the other one.
    Engine::Renderer::PoseSampleWorkspace workspace;
    const auto clip = Engine::Renderer::ClipStore::Instance().Get(clipIndex);
    const auto& skeleton = *Engine::Renderer::SkeletonStore::Instance().Get(unnamedSkeleton);
    Engine::Renderer::SampleAnimationPose(skeleton, clip.get(), Animation::BindClipChannels(skeleton, *clip).Bones, 0.0f,
                                          nullptr, nullptr, workspace);
    ASSERT_EQ(workspace.Pose.size(), 4u);
    EXPECT_FLOAT_EQ(workspace.Pose[0].t.x, 1.0f);
}

// A skeleton whose bones have no names has an empty name lookup, so the sampler places a named channel by its
// stored index too. An index past the bones gets the same warning.
TEST(AnimationSystemGateTests, NamedChannelPastASkeletonWithoutBoneNamesWarns)
{
    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    const uint32 skeletonId = MakeFlatSkeleton(4, 4, "NamelessRig.glb");
    Engine::Renderer::SkeletonStore::Instance().Get(skeletonId)->BuildBoneNameLookup();
    const uint32 clipIndex =
        RegisterClipForGateTest({MakeRotationChannelByName(4, "Hips")}, "Synthetic/NamedChannelPastNamelessRig.glb");
    ASSERT_NE(clipIndex, 0u);

    std::vector<std::string> warnings;
    bool safe = true;
    {
        TestLog::ScopedEngineLogCapture capture(&warnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("AnimationSystemGateTests sink is live");
        safe = Engine::Renderer::TestHooks::IsClipSkeletonGPUSafeForTest(skeletonId, clipIndex);
        Logger::Log::Flush();
    }

    ASSERT_EQ(TestLog::CountLinesContaining(warnings, "sink is live"), 1u);
    EXPECT_FALSE(safe);
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "'NamedChannelPastNamelessRig'"), 1u);
}

TEST(AnimationSystemGateTests, NodesOutsideTheJointClosureDoNotCountTowardTheBoneLimit)
{
    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    // 300 nodes under one root; the skin names the root and 99 of its children, 100 closure bones.
    const GpuRoute route = RouteOneChannelClip(MakeFlatSkeleton(300, 100, "DecoratedRig.glb"));

    ASSERT_EQ(TestLog::CountLinesContaining(route.Warnings, "sink is live"), 1u);
    EXPECT_TRUE(route.GpuSafe);
    EXPECT_EQ(TestLog::CountLinesContaining(route.Warnings, "DecoratedRig.glb"), 0u);
}

TEST(AnimationSystemGateTests, HierarchyDeeperThanTheLevelLimitRoutesToCpuWithAWarning)
{
    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    const GpuRoute atLimit = RouteOneChannelClip(MakeChainSkeleton(64, "AtLevelLimit.glb"));
    const GpuRoute overLimit = RouteOneChannelClip(MakeChainSkeleton(65, "OverLevelLimit.glb"));

    ASSERT_EQ(TestLog::CountLinesContaining(atLimit.Warnings, "sink is live"), 1u);
    EXPECT_TRUE(atLimit.GpuSafe);
    EXPECT_EQ(TestLog::CountLinesContaining(atLimit.Warnings, "AtLevelLimit.glb"), 0u);

    ASSERT_EQ(TestLog::CountLinesContaining(overLimit.Warnings, "sink is live"), 1u);
    EXPECT_FALSE(overLimit.GpuSafe);
    ASSERT_EQ(TestLog::CountLinesContaining(overLimit.Warnings, "OverLevelLimit.glb"), 1u);
    const std::string warning = TestLog::FirstLineContaining(overLimit.Warnings, "OverLevelLimit.glb");
    EXPECT_NE(warning.find("65"), std::string::npos) << warning;
    EXPECT_NE(warning.find("64"), std::string::npos) << warning;
    EXPECT_NE(warning.find("CPU"), std::string::npos) << warning;
}

namespace {

constexpr std::string_view kNoSharedBoneWarning = "shares no bone name";
constexpr std::string_view kSomeBonesMissingWarning = "find no bone in the rig";
constexpr std::string_view kNoBoneWarning = "finds no bone in the rig";
constexpr std::string_view kGpuGateWarning = "stores bone index";

} // namespace

// No bone name of the clip is in the rig: the character keeps its bind pose and the engine says so once.
TEST_F(ClipBonesMissingFromTheRigTests, NoSharedBoneWarnsOnceAndKeepsTheBindPose)
{
    const uint32 rig = MakeRig(true);
    ASSERT_NO_FATAL_FAILURE(Play(rig, {MakeRotationChannelByName(0, "mixamorig:Hips"),
                                       MakeRotationChannelByName(1, "mixamorig:Spine")}));
    ASSERT_EQ(TestLog::CountLinesContaining(m_Warnings, kNoSharedBoneWarning), 1u) << "one warning over four frames";
    const std::string noSharedBone = TestLog::FirstLineContaining(m_Warnings, kNoSharedBoneWarning);
    EXPECT_NE(noSharedBone.find("OtherRigWalk.anim"), std::string::npos) << noSharedBone;
    EXPECT_NE(noSharedBone.find("KnightRig.fbx"), std::string::npos) << noSharedBone;
    EXPECT_EQ(TestLog::CountLinesContaining(m_Warnings, kSomeBonesMissingWarning), 0u);
    for (size_t i = 0; i < m_Pose.size(); ++i)
        EXPECT_NEAR(m_Pose[i], m_BindPalette[i], 1e-5f) << "element " << i;
}

// Some bone names of the clip are in the rig and some are not: one warning counts and names the missing
// channels, and the rest of the clip plays.
TEST_F(ClipBonesMissingFromTheRigTests, SomeBonesMissingWarnsOnceAndPlaysTheRest)
{
    const uint32 rig = MakeRig(true);
    ASSERT_NO_FATAL_FAILURE(
        Play(rig, {MakeRotationChannelByName(0, "Hips"), MakeRotationChannelByName(1, "mixamorig:Spine")}));
    ASSERT_EQ(TestLog::CountLinesContaining(m_Warnings, kSomeBonesMissingWarning), 1u) << "one warning over four frames";
    const std::string someMissing = TestLog::FirstLineContaining(m_Warnings, kSomeBonesMissingWarning);
    EXPECT_NE(someMissing.find("1 of its 2 bone channels"), std::string::npos) << someMissing;
    EXPECT_NE(someMissing.find("mixamorig:Spine"), std::string::npos) << someMissing;
    EXPECT_NE(someMissing.find("OtherRigWalk.anim"), std::string::npos) << someMissing;
    EXPECT_NE(someMissing.find("KnightRig.fbx"), std::string::npos) << someMissing;
    EXPECT_EQ(TestLog::CountLinesContaining(m_Warnings, kNoSharedBoneWarning), 0u);
    EXPECT_GT(std::abs(m_Pose[0] - m_BindPalette[0]), 0.5f) << "the Hips channel plays";
}

// The warning names each missing bone once, however many channels it has, and names five bones at most.
TEST_F(ClipBonesMissingFromTheRigTests, MissingBoneNamesAreListedOnceAndCappedAtFive)
{
    const uint32 rig = MakeRig(true);
    AnimChannel spineTranslation = MakeRotationChannelByName(1, "mixamorig:Spine");
    spineTranslation.path = AnimPath::Translation;
    ASSERT_NO_FATAL_FAILURE(Play(rig, {MakeRotationChannelByName(0, "Hips"), MakeRotationChannelByName(1, "mixamorig:Spine"),
                                       spineTranslation, MakeRotationChannelByName(1, "Extra1"),
                                       MakeRotationChannelByName(1, "Extra2"), MakeRotationChannelByName(1, "Extra3"),
                                       MakeRotationChannelByName(1, "Extra4"), MakeRotationChannelByName(1, "Extra5")}));
    ASSERT_EQ(TestLog::CountLinesContaining(m_Warnings, kSomeBonesMissingWarning), 1u);
    const std::string someMissing = TestLog::FirstLineContaining(m_Warnings, kSomeBonesMissingWarning);
    EXPECT_NE(someMissing.find("7 of its 8 bone channels"), std::string::npos) << someMissing;
    EXPECT_NE(someMissing.find("(first: mixamorig:Spine, Extra1, Extra2, Extra3, Extra4)"), std::string::npos)
        << someMissing;
}

// A rig with no bone names plays a clip by its stored bone indices, so nothing is missing and nothing warns.
TEST_F(ClipBonesMissingFromTheRigTests, RigWithoutBoneNamesPlaysByIndexWithNoWarning)
{
    const uint32 rig = MakeRig(false);
    ASSERT_NO_FATAL_FAILURE(Play(rig, {MakeRotationChannelByName(0, "mixamorig:Hips"),
                                       MakeRotationChannelByName(1, "mixamorig:Spine")}));
    EXPECT_EQ(TestLog::CountLinesContaining(m_Warnings, kNoSharedBoneWarning), 0u);
    EXPECT_EQ(TestLog::CountLinesContaining(m_Warnings, kSomeBonesMissingWarning), 0u);
    EXPECT_GT(std::abs(m_Pose[0] - m_BindPalette[0]), 0.5f) << "the clip plays by index";
}

// On a rig with no bone names, a channel whose stored index is the rig's bone count finds no bone: one warning
// counts it, names no bone for it, and the channel on the Hips plays.
TEST_F(ClipBonesMissingFromTheRigTests, StoredIndexAtTheBoneCountOfARigWithoutNamesCounts)
{
    const uint32 rig = MakeRig(false);
    ASSERT_NO_FATAL_FAILURE(Play(rig, {MakeRotationChannelByName(0, "Hips"), MakeRotationChannelByName(2, "")}));
    ASSERT_EQ(TestLog::CountLinesContaining(m_Warnings, kSomeBonesMissingWarning), 1u) << "one warning over four frames";
    const std::string someMissing = TestLog::FirstLineContaining(m_Warnings, kSomeBonesMissingWarning);
    EXPECT_NE(someMissing.find("1 of its 2 bone channels"), std::string::npos) << someMissing;
    EXPECT_EQ(someMissing.find("(first:"), std::string::npos) << someMissing;
    EXPECT_EQ(TestLog::CountLinesContaining(m_Warnings, kNoSharedBoneWarning), 0u);
    EXPECT_GT(std::abs(m_Pose[0] - m_BindPalette[0]), 0.5f) << "the Hips channel plays";
}

// On a rig with no bone names, a clip whose channels all have no name and are stored past the bones plays
// nothing. The one warning says that the clip finds no bone, because it has no bone names to share.
TEST_F(ClipBonesMissingFromTheRigTests, UnnamedChannelsPastARigWithoutNamesFindNoBone)
{
    const uint32 rig = MakeRig(false);
    ASSERT_NO_FATAL_FAILURE(Play(rig, {MakeRotationChannelByName(2, ""), MakeRotationChannelByName(3, "")}));
    ASSERT_EQ(TestLog::CountLinesContaining(m_Warnings, kNoBoneWarning), 1u) << "one warning over four frames";
    const std::string noBone = TestLog::FirstLineContaining(m_Warnings, kNoBoneWarning);
    EXPECT_NE(noBone.find("stays in its bind pose"), std::string::npos) << noBone;
    EXPECT_EQ(TestLog::CountLinesContaining(m_Warnings, kNoSharedBoneWarning), 0u);
    for (size_t i = 0; i < m_Pose.size(); ++i)
        EXPECT_NEAR(m_Pose[i], m_BindPalette[i], 1e-5f) << "element " << i;
}

// One unnamed channel past the rig has two lines for one cause: the missing-bone line, the only line when GPU
// animation is not ready, and the GPU gate's line, which says why the clip leaves the GPU path. The gate runs only
// when GPU animation is ready, so the test asks it for the same clip and rig after the frames.
TEST_F(ClipBonesMissingFromTheRigTests, UnnamedChannelPastTheRigGetsTheMissingBoneLineAndTheGpuGateLineOnce)
{
    const uint32 rig = MakeRig(true);
    ASSERT_NO_FATAL_FAILURE(Play(rig, {MakeRotationChannelByName(0, "Hips"), MakeRotationChannelByName(2, "")}));
    std::vector<std::string> gateWarnings;
    bool gpuSafe = true;
    {
        TestLog::ScopedEngineLogCapture capture(&gateWarnings, Logger::LogLevel::Warning);
        Logger::Log::Warning("ClipBonesMissing gate sink is live");
        gpuSafe = Engine::Renderer::TestHooks::IsClipSkeletonGPUSafeForTest(rig, m_ClipIndex);
        Logger::Log::Flush();
    }
    ASSERT_EQ(TestLog::CountLinesContaining(gateWarnings, "sink is live"), 1u);
    EXPECT_FALSE(gpuSafe);
    EXPECT_EQ(TestLog::CountLinesContaining(m_Warnings, kSomeBonesMissingWarning), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(m_Warnings, kGpuGateWarning), 0u) << "the frames ran with GPU animation not ready";
    EXPECT_EQ(TestLog::CountLinesContaining(gateWarnings, kGpuGateWarning), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(gateWarnings, kSomeBonesMissingWarning), 0u);
}

// A channel with no stored bone index is placed by its name alone; a name the rig lacks drops it and counts.
TEST_F(ClipBonesMissingFromTheRigTests, ChannelWithoutAStoredIndexAndAMissingNameCounts)
{
    const uint32 rig = MakeRig(true);
    ASSERT_NO_FATAL_FAILURE(Play(rig, {MakeRotationChannelByName(UINT32_MAX, "mixamorig:Hips"),
                                       MakeRotationChannelByName(UINT32_MAX, "mixamorig:Spine")}));
    EXPECT_EQ(TestLog::CountLinesContaining(m_Warnings, kNoSharedBoneWarning), 1u);
    for (size_t i = 0; i < m_Pose.size(); ++i)
        EXPECT_NEAR(m_Pose[i], m_BindPalette[i], 1e-5f) << "element " << i;
}

// A pair whose shared bones sit at other indices goes on to the automatic retarget, which answers it: no
// missing-bone warning.
TEST_F(ClipBonesMissingFromTheRigTests, PairThatGoesToTheRetargetGetsNoMissingBoneWarning)
{
    const uint32 rig = MakeRig(true);
    ASSERT_NO_FATAL_FAILURE(
        Play(rig, {MakeRotationChannelByName(0, "Spine"), MakeRotationChannelByName(1, "mixamorig:Neck")}));
    EXPECT_EQ(TestLog::CountLinesContaining(m_Warnings, kSomeBonesMissingWarning), 0u);
    EXPECT_EQ(TestLog::CountLinesContaining(m_Warnings, kNoSharedBoneWarning), 0u);
}

TEST(PlaybackSetAnimation, SameClipIsNoOp)
{
    Components::AnimatorRef anim{};
    anim.ClipIndex = 7;
    anim.AnchorTime = 0.4f;
    Engine::Renderer::Playback::SetAnimation(anim, 7, 0.2f);
    EXPECT_EQ(anim.ClipIndex, 7u);
    EXPECT_FLOAT_EQ(anim.AnchorTime, 0.4f);
    EXPECT_FALSE(Engine::Renderer::Playback::IsBlending(anim));
}

TEST(PlaybackSetAnimation, ZeroBlendHardCuts)
{
    Components::AnimatorRef anim{};
    anim.ClipIndex = 3;
    anim.AnchorTime = 0.8f;
    Engine::Renderer::Playback::SetAnimation(anim, 9, 0.0f);
    EXPECT_EQ(anim.ClipIndex, 9u);
    EXPECT_FLOAT_EQ(anim.AnchorTime, 0.0f);
    EXPECT_EQ(anim.PrevClipIndex, 0u);
    EXPECT_FALSE(Engine::Renderer::Playback::IsBlending(anim));
}

TEST(PlaybackSetAnimation, NonFiniteBlendHardCuts)
{
    Components::AnimatorRef anim{};
    anim.ClipIndex = 3;
    anim.AnchorTime = 0.8f;
    Engine::Renderer::Playback::SetAnimation(anim, 9, std::numeric_limits<float>::quiet_NaN());
    EXPECT_FALSE(Engine::Renderer::Playback::IsBlending(anim));
    anim.ClipIndex = 3;
    anim.AnchorTime = 0.8f;
    Engine::Renderer::Playback::SetAnimation(anim, 9, std::numeric_limits<float>::infinity());
    EXPECT_FALSE(Engine::Renderer::Playback::IsBlending(anim));
}

TEST(PlaybackSetAnimation, CrossfadeStashesPrevious)
{
    Components::AnimatorRef anim{};
    anim.ClipIndex = 3;
    anim.AnchorTime = 0.8f;
    Engine::Renderer::Playback::SetAnimation(anim, 9, 0.25f);
    EXPECT_EQ(anim.ClipIndex, 9u);
    EXPECT_FLOAT_EQ(anim.AnchorTime, 0.0f);
    EXPECT_EQ(anim.PrevClipIndex, 3u);
    EXPECT_FLOAT_EQ(anim.PrevAnchorTime, 0.8f);
    EXPECT_FLOAT_EQ(anim.BlendDuration, 0.25f);
    EXPECT_TRUE(Engine::Renderer::Playback::IsBlending(anim));
    EXPECT_NEAR(Engine::Renderer::Playback::BlendAlpha(anim), 0.0f, 1e-6f);
}

TEST(PlaybackSetAnimation, ReverseKeepsRemainingFade)
{
    Components::AnimatorRef anim{};
    anim.ClipIndex = 3;
    anim.AnchorTime = 0.5f;
    Engine::Renderer::Playback::SetAnimation(anim, 9, 0.20f);
    anim.Flags |= Components::AnimatorRef::kFlag_Loop;
    anim.BlendAnchor = 0.05f;
    Engine::Renderer::Playback::SetAnimation(anim, 3, 0.20f);
    EXPECT_EQ(anim.ClipIndex, 3u);
    EXPECT_FLOAT_EQ(anim.AnchorTime, 0.5f);
    EXPECT_EQ(anim.PrevClipIndex, 9u);
    EXPECT_NEAR(anim.BlendAnchor, 0.15f, 1e-6f);
    EXPECT_TRUE(Engine::Renderer::Playback::IsBlending(anim));
    EXPECT_FALSE(anim.IsLooping()) << "each clip keeps its own loop flag";
    EXPECT_TRUE(anim.IsPrevLooping()) << "the clip that fades out after the turn keeps its own loop flag";
}

TEST(PlaybackSetAnimation, ClearStopsPlayback)
{
    Components::AnimatorRef anim{};
    anim.ClipIndex = 3;
    Engine::Renderer::Playback::SetAnimation(anim, 9, 0.2f);
    Engine::Renderer::Playback::SetAnimation(anim, 0);
    EXPECT_EQ(anim.ClipIndex, 0u);
    EXPECT_FALSE(Engine::Renderer::Playback::IsBlending(anim));
}

TEST(AnimationSystemTests, SetAnimationCrossfadeMidpointLerpsTranslation)
{
    ApplicationConfig config{};
    config.AssetDirectory = TestPaths::StagedEngineAssetsDir().string();
    ScriptsConfig scriptsConfig{};
    scriptsConfig.disableClr = true;
    EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);
    ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));

    auto& skelStore = Engine::Renderer::SkeletonStore::Instance();
    uint32 skeletonId = skelStore.CreateSkeleton(1);
    auto* skel = skelStore.Get(skeletonId);
    ASSERT_NE(skel, nullptr);
    skel->Parent = { -1 };
    skel->InverseBind.resize(16); SetIdentity(skel->InverseBind.data());
    skel->BindPose.resize(16);    SetIdentity(skel->BindPose.data());
    skel->RestTranslation = { 0.0f, 0.0f, 0.0f };
    skel->RestRotation    = { 0.0f, 0.0f, 0.0f, 1.0f };
    skel->RestScale       = { 1.0f, 1.0f, 1.0f };
    skel->SkinJointCount = 1;
    skel->JointNodes = { 0 };

    auto makeConstX = [](float x) {
        AnimKeyframe k0{};
        k0.time = 0.0f;
        k0.translation[0] = x;
        k0.rotation[3] = 1.0f;
        k0.scale[0] = k0.scale[1] = k0.scale[2] = 1.0f;
        AnimKeyframe k1 = k0;
        k1.time = 1.0f;
        AnimChannel ch{};
        ch.boneIndex = 0;
        ch.path = AnimPath::Translation;
        ch.keys = {k0, k1};
        GUID guid = GUID::Generate();
        auto clip = MakeShared<AnimationClip>(guid, std::filesystem::path("Synthetic://Blend"));
        clip->SetChannelsAndDurationForTest(std::vector<AnimChannel>{ch}, 1.0f);
        Engine::Renderer::TestHooks::SetClipCacheForTest(guid, clip);
        return Engine::Renderer::ClipStore::Instance().GetIndexIfPresent(guid);
    };

    Engine::Renderer::TestHooks::ClearClipCacheForTest();
    const uint32 clipA = makeConstX(0.0f);
    const uint32 clipB = makeConstX(2.0f);
    ASSERT_NE(clipA, 0u);
    ASSERT_NE(clipB, 0u);

    Components::AnimatorRef anim{};
    anim.ClipIndex = clipA;
    anim.AnchorTime = 0.0f;
    anim.Flags = Components::AnimatorRef::kFlag_Paused;
    Engine::Renderer::Playback::SetAnimation(anim, clipB, 0.20f);
    anim.BlendAnchor = 0.10f;
    anim.Flags = Components::AnimatorRef::kFlag_Paused;

    Engine::Renderer::TestHooks::SampleByRefsForTest(anim, skeletonId);
    const uint32 runtimeId = Engine::Renderer::TestHooks::GetLastTestRuntimeId();
    ASSERT_NE(runtimeId, 0u);
    auto* runtime = Engine::Renderer::SkeletonStore::Instance().GetRuntime(runtimeId);
    ASSERT_NE(runtime, nullptr);
    ASSERT_GE(runtime->CompactSkinMatrices.size(), 16u);
    EXPECT_NEAR(runtime->CompactSkinMatrices[12], 1.0f, 1e-4f);

    EngineCore::GetInstance().Shutdown();
}

namespace {

struct ClipCommandFixture
{
    ApplicationConfig config{};
    GUID clipAGuid{};
    GUID clipBGuid{};
    uint32 clipA = 0;
    uint32 clipB = 0;

    bool Init()
    {
        config.AssetDirectory = TestPaths::StagedEngineAssetsDir().string();
        ScriptsConfig scriptsConfig{};
        scriptsConfig.disableClr = true;
        EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);
        if (!EngineCore::GetInstance().Initialize(config))
            return false;

        auto makeClip = [](float x) {
            AnimKeyframe k0{};
            k0.time = 0.0f;
            k0.translation[0] = x;
            k0.rotation[3] = 1.0f;
            k0.scale[0] = k0.scale[1] = k0.scale[2] = 1.0f;
            AnimKeyframe k1 = k0;
            k1.time = 1.0f;
            AnimChannel ch{};
            ch.boneIndex = 0;
            ch.path = AnimPath::Translation;
            ch.keys = {k0, k1};
            GUID guid = GUID::Generate();
            auto clip = MakeShared<AnimationClip>(guid, std::filesystem::path("Synthetic://ClipCmd"));
            clip->SetChannelsAndDurationForTest(std::vector<AnimChannel>{ch}, 1.0f);
            Engine::Renderer::TestHooks::SetClipCacheForTest(guid, clip);
            return guid;
        };

        Engine::Renderer::TestHooks::ClearClipCacheForTest();
        clipAGuid = makeClip(0.0f);
        clipBGuid = makeClip(2.0f);
        clipA = Engine::Renderer::ClipStore::Instance().GetIndexIfPresent(clipAGuid);
        clipB = Engine::Renderer::ClipStore::Instance().GetIndexIfPresent(clipBGuid);
        return clipA != 0 && clipB != 0;
    }

    void Shutdown()
    {
        Engine::Renderer::TestHooks::ClearClipCacheForTest();
        EngineCore::GetInstance().Shutdown();
    }
};

ECS::EntityHandle MakeClipEntity(ECS::World& world, Components::Animator animator)
{
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    Components::AnimatorRef animRef{};
    animRef.Flags = Components::AnimatorRef::kFlag_Loop;
    world.AddComponentImmediate(e, animRef);
    world.AddComponentImmediate(e, Components::SkeletonRef{});
    return e;
}

} // namespace

TEST(ClipAnimatorCommands, PlayStateAppliesClipToAnimatorRef)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());

    ECS::World world;
    Components::Animator animator{};
    animator.PlayState(fx.clipAGuid);
    EXPECT_EQ(animator.pendingCommand, Components::AnimatorPlaybackCommand::Play);
    EXPECT_EQ(animator.source, Components::AnimatorPlaybackSource::Clip);

    const ECS::EntityHandle e = MakeClipEntity(world, animator);
    Engine::Renderer::ProcessClipAnimatorCommands(world);

    const auto* cmd = world.GetComponent<Components::Animator>(e);
    ASSERT_NE(cmd, nullptr);
    EXPECT_EQ(cmd->pendingCommand, Components::AnimatorPlaybackCommand::None);
    const auto* ref = world.GetComponent<Components::AnimatorRef>(e);
    ASSERT_NE(ref, nullptr);
    EXPECT_EQ(ref->ClipIndex, fx.clipA);
    EXPECT_FLOAT_EQ(Playback::ClipTimeOf(world, e), 0.0f);
    EXPECT_FALSE(ref->IsPaused());
    EXPECT_FALSE(Playback::IsBlending(Playback::Snapshot(world, e)));

    fx.Shutdown();
}

TEST(ClipAnimatorCommands, CrossFadeSecondsStashesPreviousClip)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());

    ECS::World world;
    Components::Animator animator{};
    animator.PlayState(fx.clipAGuid);
    const ECS::EntityHandle e = MakeClipEntity(world, animator);
    Engine::Renderer::ProcessClipAnimatorCommands(world);

    auto* playing = world.GetComponentForWrite<Components::Animator>(e);
    ASSERT_NE(playing, nullptr);
    playing->CrossFadeSeconds(fx.clipBGuid, 0.20f);
    Components::AnimatorRef seeked = Playback::Snapshot(world, e);
    seeked.AnchorTime = 0.40f;
    Playback::Reanchor(world, e, seeked);

    Engine::Renderer::ProcessClipAnimatorCommands(world);
    const auto* ref = world.GetComponent<Components::AnimatorRef>(e);
    ASSERT_NE(ref, nullptr);
    EXPECT_EQ(ref->ClipIndex, fx.clipB);
    EXPECT_EQ(ref->PrevClipIndex, fx.clipA);
    EXPECT_FLOAT_EQ(Playback::Snapshot(world, e).PrevAnchorTime, 0.40f);
    EXPECT_FLOAT_EQ(ref->BlendDuration, 0.20f);
    EXPECT_TRUE(Playback::IsBlending(Playback::Snapshot(world, e)));

    fx.Shutdown();
}

// A landing clip played once ends; a fade into a looping idle starts. The fade's first frame blends from the landing's
// end, not from its start.
TEST(ClipAnimatorCommands, FadeFromAnEndedOneShotClipIntoALoopStartsFromItsEnd)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());

    ECS::World world;
    Components::Animator animator{};
    animator.loop = false;
    animator.PlayState(fx.clipAGuid);
    const ECS::EntityHandle e = MakeClipEntity(world, animator);
    Engine::Renderer::ProcessClipAnimatorCommands(world);
    ASSERT_NE(world.GetComponent<Components::AnimatorRef>(e), nullptr);
    TestUtils::AdvancePlayback(world, e, 1.5f);
    ASSERT_FLOAT_EQ(Playback::ClipTimeOf(world, e), 1.0f);

    auto* playing = world.GetComponentForWrite<Components::Animator>(e);
    ASSERT_NE(playing, nullptr);
    playing->loop = true;
    playing->CrossFadeSeconds(fx.clipBGuid, 0.20f);
    Engine::Renderer::ProcessClipAnimatorCommands(world);
    const auto* fading = world.GetComponent<Components::AnimatorRef>(e);
    ASSERT_NE(fading, nullptr);
    ASSERT_TRUE(fading->IsLooping());
    TestUtils::AdvancePlayback(world, e, 1.0f / 60.0f);
    ASSERT_TRUE(Playback::IsBlending(Playback::Snapshot(world, e)));
    EXPECT_FLOAT_EQ(Playback::Snapshot(world, e).PrevAnchorTime, 1.0f);

    fx.Shutdown();
}

TEST(ClipAnimatorCommands, TimelineSourceLeavesPendingCommand)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());

    ECS::World world;
    Components::Animator animator{};
    animator.PlayTimeline(GUID::Generate());
    EXPECT_EQ(animator.pendingCommand, Components::AnimatorPlaybackCommand::Play);
    const ECS::EntityHandle e = MakeClipEntity(world, animator);
    Engine::Renderer::ProcessClipAnimatorCommands(world);
    const auto* cmd = world.GetComponent<Components::Animator>(e);
    ASSERT_NE(cmd, nullptr);
    EXPECT_EQ(cmd->pendingCommand, Components::AnimatorPlaybackCommand::Play);
    EXPECT_EQ(cmd->source, Components::AnimatorPlaybackSource::Timeline);

    fx.Shutdown();
}

TEST(ClipAnimatorCommands, LibrarySourceDropsPendingCommand)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());

    ECS::World world;
    Components::Animator animator{};
    animator.PlayState(fx.clipAGuid);
    animator.source = Components::AnimatorPlaybackSource::Library;
    const ECS::EntityHandle e = MakeClipEntity(world, animator);
    Engine::Renderer::ProcessClipAnimatorCommands(world);
    const auto* cmd = world.GetComponent<Components::Animator>(e);
    ASSERT_NE(cmd, nullptr);
    EXPECT_EQ(cmd->pendingCommand, Components::AnimatorPlaybackCommand::None);
    const auto* ref = world.GetComponent<Components::AnimatorRef>(e);
    ASSERT_NE(ref, nullptr);
    EXPECT_EQ(ref->ClipIndex, 0u);

    fx.Shutdown();
}

TEST(ClipAnimatorCommands, PauseStopSeek)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());

    ECS::World world;
    Components::Animator animator{};
    animator.PlayState(fx.clipAGuid);
    const ECS::EntityHandle e = MakeClipEntity(world, animator);
    Engine::Renderer::ProcessClipAnimatorCommands(world);

    auto* cmd = world.GetComponentForWrite<Components::Animator>(e);
    ASSERT_NE(cmd, nullptr);
    cmd->Pause();
    Engine::Renderer::ProcessClipAnimatorCommands(world);
    const auto* paused = world.GetComponent<Components::AnimatorRef>(e);
    ASSERT_NE(paused, nullptr);
    EXPECT_TRUE(paused->IsPaused());
    EXPECT_EQ(paused->ClipIndex, fx.clipA);

    cmd = world.GetComponentForWrite<Components::Animator>(e);
    ASSERT_NE(cmd, nullptr);
    cmd->Seek(0.35f);
    Engine::Renderer::ProcessClipAnimatorCommands(world);
    const auto* sought = world.GetComponent<Components::AnimatorRef>(e);
    ASSERT_NE(sought, nullptr);
    EXPECT_FALSE(sought->IsPaused());
    EXPECT_FLOAT_EQ(Playback::ClipTimeOf(world, e), 0.35f);

    cmd = world.GetComponentForWrite<Components::Animator>(e);
    ASSERT_NE(cmd, nullptr);
    cmd->Stop();
    Engine::Renderer::ProcessClipAnimatorCommands(world);
    const auto* stopped = world.GetComponent<Components::AnimatorRef>(e);
    ASSERT_NE(stopped, nullptr);
    EXPECT_EQ(stopped->ClipIndex, 0u);
    EXPECT_TRUE(stopped->IsPaused());

    fx.Shutdown();
}

// Clip command playback writes an Animator only to take its command. A frame that stops one clip Animator marks only
// its row; a clip Animator with no command, in an archetype of its own, keeps its row unmarked.
TEST(ClipAnimatorCommands, OnlyATakenCommandMarksAClipAnimator)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());

    ECS::World world;
    Components::Animator animator{};
    animator.PlayState(fx.clipAGuid);
    const ECS::EntityHandle stopped = MakeClipEntity(world, animator);
    const ECS::EntityHandle playing = MakeClipEntity(world, animator);
    world.AddComponentImmediate(playing, Components::MakeName("playing"));
    Engine::Renderer::ProcessClipAnimatorCommands(world);

    world.GetComponentForWrite<Components::Animator>(stopped)->Stop();
    const uint64 gate = world.GetGlobalSystemVersion();
    Engine::Renderer::ProcessClipAnimatorCommands(world);
    EXPECT_EQ(TestUtils::RowsChangedSince<Components::Animator>(world, gate), std::vector<ECS::EntityHandle>{stopped});
    EXPECT_EQ(world.GetComponent<Components::Animator>(stopped)->pendingCommand,
              Components::AnimatorPlaybackCommand::None);

    fx.Shutdown();
}

TEST(ClipAnimatorCommands, SpeedScaleChangeAfterPlayAppliesOnTheNextTick)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());

    ECS::World world;
    Components::Animator animator{};
    animator.PlayState(fx.clipAGuid);
    const ECS::EntityHandle e = MakeClipEntity(world, animator);
    Engine::Renderer::TimelinePlaybackSystem system(nullptr);
    system.Update(world, 0.0f);

    auto* cmd = world.GetComponentForWrite<Components::Animator>(e);
    ASSERT_NE(cmd, nullptr);
    cmd->speedScale = 2.0f;
    system.Update(world, 0.0f);

    ASSERT_NE(world.GetComponent<Components::AnimatorRef>(e), nullptr);
    TestUtils::AdvancePlayback(world, e, 0.1f);
    EXPECT_NEAR(Playback::ClipTimeOf(world, e), 0.2f, 1e-5f) << "the clip advances at the new speedScale";

    fx.Shutdown();
}

TEST(ClipAnimatorCommands, SpeedScaleSetAfterAnImmediateStartAppliesOnTheFirstTick)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());

    ECS::World world;
    Components::Animator animator{};
    animator.PlayState(fx.clipAGuid);
    const ECS::EntityHandle e = MakeClipEntity(world, animator);
    Engine::Renderer::ProcessClipAnimatorCommands(world);
    world.GetComponentForWrite<Components::Animator>(e)->speedScale = 2.0f;

    Engine::Renderer::TimelinePlaybackSystem system(nullptr);
    system.Update(world, 0.0f);
    EXPECT_FLOAT_EQ(world.GetComponent<Components::AnimatorRef>(e)->Speed, 2.0f) << "the first tick";
    system.Update(world, 0.0f);
    EXPECT_FLOAT_EQ(world.GetComponent<Components::AnimatorRef>(e)->Speed, 2.0f) << "the second tick";

    fx.Shutdown();
}

TEST(ClipAnimatorCommands, SpeedScaleSetAfterTheSceneStartAppliesOnTheFirstTick)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());

    ECS::World world;
    Components::Animator animator{};
    animator.clipGuid.Set(fx.clipAGuid);
    const ECS::EntityHandle e = MakeClipEntity(world, animator);
    Engine::Renderer::BootstrapSceneAnimators(world);
    ASSERT_EQ(world.GetComponent<Components::AnimatorRef>(e)->ClipIndex, fx.clipA);
    world.GetComponentForWrite<Components::Animator>(e)->speedScale = 2.0f;

    Engine::Renderer::TimelinePlaybackSystem(nullptr).Update(world, 0.0f);
    EXPECT_FLOAT_EQ(world.GetComponent<Components::AnimatorRef>(e)->Speed, 2.0f);

    fx.Shutdown();
}

TEST(ClipAnimatorCommands, SameClipPlayStateRestartsTime)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());

    ECS::World world;
    Components::Animator animator{};
    animator.PlayState(fx.clipAGuid);
    const ECS::EntityHandle e = MakeClipEntity(world, animator);
    Engine::Renderer::ProcessClipAnimatorCommands(world);

    Components::AnimatorRef seeked = Playback::Snapshot(world, e);
    seeked.AnchorTime = 0.55f;
    Playback::Reanchor(world, e, seeked);

    auto* cmd = world.GetComponentForWrite<Components::Animator>(e);
    ASSERT_NE(cmd, nullptr);
    cmd->PlayState(fx.clipAGuid);
    Engine::Renderer::ProcessClipAnimatorCommands(world);
    const auto* after = world.GetComponent<Components::AnimatorRef>(e);
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(after->ClipIndex, fx.clipA);
    EXPECT_FLOAT_EQ(Playback::ClipTimeOf(world, e), 0.0f);

    fx.Shutdown();
}

TEST(ClipAnimatorCommands, TimelinePlaybackSystemConsumesClipCommands)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());

    ECS::World world;
    Components::Animator animator{};
    animator.PlayState(fx.clipBGuid);
    const ECS::EntityHandle e = MakeClipEntity(world, animator);

    Engine::Renderer::TimelinePlaybackSystem system(nullptr);
    system.Update(world, 0.016f);

    const auto* cmd = world.GetComponent<Components::Animator>(e);
    ASSERT_NE(cmd, nullptr);
    EXPECT_EQ(cmd->pendingCommand, Components::AnimatorPlaybackCommand::None);
    const auto* ref = world.GetComponent<Components::AnimatorRef>(e);
    ASSERT_NE(ref, nullptr);
    EXPECT_EQ(ref->ClipIndex, fx.clipB);

    fx.Shutdown();
}

// The scheduler hands the timeline system a delta of 0 while the world clock is paused, so a
// playing timeline holds its time.
TEST(ClipAnimatorCommands, APausedClockHoldsThePlayingTimelineTime)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());
    const GUID timelineGuid = GUID::Generate();
    auto timeline = MakeShared<Animation::TimelineAsset>(timelineGuid, std::filesystem::path("Synthetic://Timeline"));
    const std::string document = R"({"tracks": []})";
    ASSERT_TRUE(timeline->LoadFromData(
        std::span<const uint8>(reinterpret_cast<const uint8*>(document.data()), document.size())));
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    assets.RegisterLoadedAsset(timelineGuid, timeline);

    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Timeline;
    animator.timelineGuid.Set(timelineGuid);
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    ECS::SystemManager systems;
    systems.AddSystem<Engine::Renderer::TimelinePlaybackSystem>(nullptr);
    systems.Update(world, 0.1f);
    const float32 held = world.GetComponent<Components::TimelinePlaybackState>(e)->timeSeconds;
    ASSERT_GT(held, 0.0f);

    world.GetSimulationClock().SetTimeScale(0.0);
    for (int frame = 0; frame < 5; ++frame)
        systems.Update(world, 0.1f);
    EXPECT_EQ(world.GetComponent<Components::TimelinePlaybackState>(e)->timeSeconds, held)
        << "a paused clock holds the timeline time";

    assets.UnregisterLoadedAsset(timelineGuid);
    fx.Shutdown();
}

// A loaded clip with one translation channel of two keys; x is the translation of both keys.
SharedPtr<AnimationClip> MakeKeyedClip(const GUID& guid, float32 x)
{
    AnimKeyframe k0{};
    k0.translation[0] = x;
    k0.rotation[3] = 1.0f;
    k0.scale[0] = k0.scale[1] = k0.scale[2] = 1.0f;
    AnimKeyframe k1 = k0;
    k1.time = 1.0f;
    AnimChannel channel{};
    channel.path = AnimPath::Translation;
    channel.keys = {k0, k1};
    auto clip = MakeShared<AnimationClip>(guid, std::filesystem::path("Synthetic://KeyedClip"));
    clip->SetChannelsAndDurationForTest(std::vector<AnimChannel>{channel}, 1.0f);
    return clip;
}

TEST(ClipStoreUnload, ClipLoadedAgainAfterAnUnloadHasItsKeys)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    auto& store = Engine::Renderer::ClipStore::Instance();
    const GUID guid = GUID::Generate();
    assets.RegisterLoadedAsset(guid, MakeKeyedClip(guid, 1.0f));
    const uint32 index = store.GetOrLoadClipIndex(guid, assets);
    ASSERT_NE(index, 0u);

    assets.UnregisterLoadedAsset(guid);
    EXPECT_EQ(store.Get(index), nullptr) << "the store holds no clip whose asset left memory";
    EXPECT_EQ(store.GetIndexIfPresent(guid), 0u);

    assets.RegisterLoadedAsset(guid, MakeKeyedClip(guid, 2.0f));
    EXPECT_EQ(store.GetOrLoadClipIndex(guid, assets), index) << "the GUID keeps the index that components hold";
    const SharedPtr<AnimationClip> played = store.Get(index);
    ASSERT_NE(played, nullptr);
    ASSERT_EQ(played->GetChannels().size(), 1u);
    ASSERT_EQ(played->GetChannels()[0].keys.size(), 2u);
    EXPECT_FLOAT_EQ(played->GetChannels()[0].keys[1].translation[0], 2.0f);

    assets.UnregisterLoadedAsset(guid);
    fx.Shutdown();
}

TEST(ClipStoreUnload, ModelUnloadEmptiesOnlyTheClipsItPublished)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    auto& store = Engine::Renderer::ClipStore::Instance();
    const GUID modelGuid = GUID::Generate();
    assets.RegisterLoadedAsset(modelGuid, MakeShared<ModelAsset>(modelGuid, std::filesystem::path("Synthetic://Model")));
    const GUID embeddedGuid = GUID::Generate();
    const uint32 embedded = store.RegisterRuntimeClip(embeddedGuid, MakeKeyedClip(embeddedGuid, 1.0f), modelGuid);
    ASSERT_NE(embedded, 0u);

    assets.UnregisterLoadedAsset(modelGuid);
    EXPECT_EQ(store.Get(embedded), nullptr);
    EXPECT_NE(store.Get(fx.clipA), nullptr) << "a clip of no container stays";

    SharedPtr<AnimationClip> republished = MakeKeyedClip(embeddedGuid, 2.0f);
    EXPECT_EQ(store.TryInsertRuntimeClip(embeddedGuid, republished, modelGuid), embedded)
        << "the container's next load fills the same index";
    fx.Shutdown();
}

TEST(ClipStoreUnload, AClipUnloadedDuringItsRequestIsNotStored)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    auto& store = Engine::Renderer::ClipStore::Instance();
    const GUID guid = GUID::Generate();

    // The request's load gives a clip that an unload emptied after the load finished.
    const SharedPtr<AnimationClip> emptied = MakeKeyedClip(guid, 1.0f);
    emptied->Unload();
    assets.RegisterLoadedAsset(guid, emptied);
    EXPECT_EQ(store.GetOrLoadClipIndex(guid, assets), 0u);
    EXPECT_EQ(store.GetIndexIfPresent(guid), 0u) << "the store kept a clip that an unload emptied";

    assets.UnregisterLoadedAsset(guid);
    assets.RegisterLoadedAsset(guid, MakeKeyedClip(guid, 1.0f));
    const SharedPtr<AnimationClip> clip = store.Get(store.GetOrLoadClipIndex(guid, assets));
    ASSERT_NE(clip, nullptr);
    EXPECT_EQ(clip->GetChannels().size(), 1u);

    assets.UnregisterLoadedAsset(guid);
    fx.Shutdown();
}

TEST(ClipStoreUnload, ALateUnloadEventKeepsTheClipsOfALoadAgain)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());
    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    auto& store = Engine::Renderer::ClipStore::Instance();

    // The model is loaded again and publishes its clip; then the event of its unload arrives.
    const GUID modelGuid = GUID::Generate();
    const std::filesystem::path modelPath("Synthetic://Model");
    assets.RegisterLoadedAsset(modelGuid, MakeShared<ModelAsset>(modelGuid, modelPath));
    const GUID embeddedGuid = GUID::Generate();
    const uint32 embedded = store.RegisterRuntimeClip(embeddedGuid, MakeKeyedClip(embeddedGuid, 1.0f), modelGuid);
    ASSERT_NE(embedded, 0u);
    assets.UnregisterLoadedAsset(modelGuid);
    assets.RegisterLoadedAsset(modelGuid, MakeShared<ModelAsset>(modelGuid, modelPath));
    SharedPtr<AnimationClip> republished = MakeKeyedClip(embeddedGuid, 2.0f);
    ASSERT_EQ(store.TryInsertRuntimeClip(embeddedGuid, republished, modelGuid), embedded);
    assets.GetEventDispatcher().DispatchEvent(AssetEvents::AssetUnloaded(modelGuid, AssetType::Model, modelPath));
    const SharedPtr<AnimationClip> kept = store.Get(embedded);
    ASSERT_NE(kept, nullptr) << "a late event emptied the clip of a model in memory again";
    EXPECT_FLOAT_EQ(kept->GetChannels()[0].keys[1].translation[0], 2.0f);

    // The clip asset is loaded again before the store hears of its unload: the slot holds the emptied clip.
    const GUID clipGuid = GUID::Generate();
    assets.RegisterLoadedAsset(clipGuid, MakeKeyedClip(clipGuid, 1.0f));
    ASSERT_NE(store.GetOrLoadClipIndex(clipGuid, assets), 0u);
    store.DetachAssetEvents();
    assets.UnregisterLoadedAsset(clipGuid);
    assets.RegisterLoadedAsset(clipGuid, MakeKeyedClip(clipGuid, 2.0f));
    store.AttachAssetEvents(assets);
    assets.GetEventDispatcher().DispatchEvent(
        AssetEvents::AssetUnloaded(clipGuid, AssetType::Animation, std::filesystem::path("Synthetic://KeyedClip")));
    const SharedPtr<AnimationClip> played = store.Get(store.GetOrLoadClipIndex(clipGuid, assets));
    ASSERT_NE(played, nullptr);
    ASSERT_EQ(played->GetChannels().size(), 1u) << "the store kept the clip that the unload emptied";
    EXPECT_FLOAT_EQ(played->GetChannels()[0].keys[1].translation[0], 2.0f);

    assets.UnregisterLoadedAsset(clipGuid);
    assets.UnregisterLoadedAsset(modelGuid);
    fx.Shutdown();
}

TEST(ClipAnimatorCommands, ZeroCrossFadeIsHardCut)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());

    ECS::World world;
    Components::Animator animator{};
    animator.PlayState(fx.clipAGuid);
    const ECS::EntityHandle e = MakeClipEntity(world, animator);
    Engine::Renderer::ProcessClipAnimatorCommands(world);

    Components::AnimatorRef seeked = Playback::Snapshot(world, e);
    seeked.AnchorTime = 0.30f;
    Playback::Reanchor(world, e, seeked);

    auto* cmd = world.GetComponentForWrite<Components::Animator>(e);
    ASSERT_NE(cmd, nullptr);
    cmd->CrossFadeSeconds(fx.clipBGuid, 0.0f);
    EXPECT_EQ(cmd->pendingCommand, Components::AnimatorPlaybackCommand::Play);
    Engine::Renderer::ProcessClipAnimatorCommands(world);
    const auto* after = world.GetComponent<Components::AnimatorRef>(e);
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(after->ClipIndex, fx.clipB);
    EXPECT_FALSE(Playback::IsBlending(Playback::Snapshot(world, e)));
    EXPECT_FLOAT_EQ(Playback::ClipTimeOf(world, e), 0.0f);

    fx.Shutdown();
}

TEST(AnimatorGraphParams, SetFloatOnClipSourceIsNoOp)
{
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Clip;
    animator.SetFloat("Speed", 4.0f);
    EXPECT_EQ(animator.source, Components::AnimatorPlaybackSource::Clip);
    EXPECT_EQ(animator.pendingGraphParamCount, 0u);
}

TEST(ClipAnimatorCommands, GraphSourceLeavesPendingCommand)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());

    ECS::World world;
    Components::Animator animator{};
    animator.PlayGraph(GUID::Generate());
    animator.Pause();
    EXPECT_EQ(animator.pendingCommand, Components::AnimatorPlaybackCommand::Pause);
    EXPECT_EQ(animator.source, Components::AnimatorPlaybackSource::Graph);
    const ECS::EntityHandle e = MakeClipEntity(world, animator);
    Engine::Renderer::ProcessClipAnimatorCommands(world);
    const auto* cmd = world.GetComponent<Components::Animator>(e);
    ASSERT_NE(cmd, nullptr);
    EXPECT_EQ(cmd->pendingCommand, Components::AnimatorPlaybackCommand::Pause);
    EXPECT_EQ(cmd->source, Components::AnimatorPlaybackSource::Graph);

    fx.Shutdown();
}

// A skinned prop under a bone socket keeps its own clip when the character's clip plays.
TEST(ClipAnimatorCommands, APropUnderABoneSocketKeepsItsOwnClip)
{
    ClipCommandFixture fx;
    ASSERT_TRUE(fx.Init());

    ECS::World world;
    Components::Animator animator{};
    animator.PlayState(fx.clipAGuid);
    const ECS::EntityHandle character = MakeClipEntity(world, animator);
    const ECS::EntityHandle socket = world.CreateEntity();
    world.AddComponentImmediate(socket, Components::Parent{character});
    world.AddComponentImmediate(socket, Components::BoneSocket{});
    const ECS::EntityHandle prop = world.CreateEntity();
    world.AddComponentImmediate(prop, Components::Parent{socket});
    Components::AnimatorRef propClip{};
    propClip.ClipIndex = fx.clipB;
    world.AddComponentImmediate(prop, propClip);
    world.AddComponentImmediate(prop, Components::SkeletonRef{});

    Engine::Renderer::ProcessClipAnimatorCommands(world);
    EXPECT_EQ(world.GetComponent<Components::AnimatorRef>(character)->ClipIndex, fx.clipA);
    EXPECT_EQ(world.GetComponent<Components::AnimatorRef>(prop)->ClipIndex, fx.clipB)
        << "the character's clip reached the prop under its socket";

    fx.Shutdown();
}

namespace {

void FillIdentityInverseBind(GameEngine::Animation::SkeletonData* skel)
{
    skel->SkinJointCount = skel->BoneCount;
    skel->JointNodes.resize(skel->BoneCount);
    for (uint32 i = 0; i < skel->BoneCount; ++i)
    {
        skel->JointNodes[i] = i;
        float* m = &skel->InverseBind[static_cast<size_t>(i) * 16u];
        for (uint32 e = 0; e < 16; ++e)
            m[e] = 0.0f;
        m[0] = 1.0f;
        m[5] = 1.0f;
        m[10] = 1.0f;
        m[15] = 1.0f;
    }
}

SharedPtr<AnimationClip> MakeTranslationClip(float x)
{
    AnimKeyframe k0{};
    k0.time = 0.0f;
    k0.translation[0] = x;
    k0.rotation[3] = 1.0f;
    k0.scale[0] = k0.scale[1] = k0.scale[2] = 1.0f;
    AnimKeyframe k1 = k0;
    k1.time = 1.0f;
    AnimChannel ch{};
    ch.boneIndex = 0;
    ch.path = AnimPath::Translation;
    ch.keys = {k0, k1};
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic://GraphClip"));
    clip->SetChannelsAndDurationForTest(std::vector<AnimChannel>{ch}, 1.0f);
    return clip;
}

// A clip of 1 s whose root (bone 0) travels 4 m along +X and `travelZ` m along +Z at an even rate.
SharedPtr<AnimationClip> MakeRootTravelClip(float travelZ = 0.0f)
{
    AnimKeyframe k0{};
    k0.time = 0.0f;
    k0.rotation[3] = 1.0f;
    k0.scale[0] = k0.scale[1] = k0.scale[2] = 1.0f;
    AnimKeyframe k1 = k0;
    k1.time = 1.0f;
    k1.translation[0] = 4.0f;
    k1.translation[2] = travelZ;
    AnimChannel ch{};
    ch.boneIndex = 0;
    ch.path = AnimPath::Translation;
    ch.keys = {k0, k1};
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic://RootTravel"));
    clip->SetChannelsAndDurationForTest(std::vector<AnimChannel>{ch}, 1.0f);
    return clip;
}

// A clip of 1 s whose root (bone 0) turns by `turn` about up at an even rate from the facing `startFacing`, keyed every
// 1/8 s. With a `radius` above 0 the root walks forward in its facing along an arc of that radius.
SharedPtr<AnimationClip> MakeRootTurnClip(float radius, float turn, float startFacing)
{
    constexpr uint32 kKeys = 9;
    AnimChannel turns{};
    turns.boneIndex = 0;
    turns.path = AnimPath::Rotation;
    AnimChannel places{};
    places.boneIndex = 0;
    places.path = AnimPath::Translation;
    for (uint32 i = 0; i < kKeys; ++i)
    {
        const float time = static_cast<float>(i) / static_cast<float>(kKeys - 1);
        const float facing = startFacing + turn * time;
        AnimKeyframe key{};
        key.time = time;
        const glm::quat facingTurn = glm::angleAxis(facing, glm::vec3(0.0f, 1.0f, 0.0f));
        key.rotation[0] = facingTurn.x;
        key.rotation[1] = facingTurn.y;
        key.rotation[2] = facingTurn.z;
        key.rotation[3] = facingTurn.w;
        key.scale[0] = key.scale[1] = key.scale[2] = 1.0f;
        key.translation[0] = radius * (std::cos(startFacing) - std::cos(facing));
        key.translation[2] = radius * (std::sin(facing) - std::sin(startFacing));
        turns.keys.push_back(key);
        places.keys.push_back(key);
    }
    std::vector<AnimChannel> channels{turns};
    if (radius > 0.0f)
        channels.push_back(places);
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic://RootTurn"));
    clip->SetChannelsAndDurationForTest(std::move(channels), 1.0f);
    return clip;
}

// The clip of MakeRootTurnClip that turns a quarter turn from the rest facing: along a quarter circle of `radius`, or on
// the spot with 0.
SharedPtr<AnimationClip> MakeRootQuarterTurnClip(float radius)
{
    return MakeRootTurnClip(radius, 0.5f * std::numbers::pi_v<float>, 0.0f);
}

// The place and the facing of an entity that root motion moves.
struct RootMotionEntity
{
    Mathematics::Vector3 Place;
    Mathematics::Quaternion Facing = Mathematics::Quaternion::Identity();
};

// Plays `clip` looping with root motion, a first evaluation of no time and then `steps` of 1/8 s, and moves an entity by
// each delta as AnimationGraphSystem does with no CharacterController: the travel in its facing, then the turn.
RootMotionEntity PlayRootMotion(const SharedPtr<AnimationClip>& clip, const std::vector<float>& stepSeconds)
{
    Animation::ClipPlayerNode node;
    node.SetClip(clip);
    node.SetLooping(true);
    Animation::RootMotionExtractor extractor;
    Animation::EvaluationContext ctx;
    ctx.RootBone = 0;
    Animation::AnimationPose pose;
    RootMotionEntity entity;
    for (size_t step = 0; step <= stepSeconds.size(); ++step)
    {
        ctx.DeltaTime = step == 0 ? 0.0f : stepSeconds[step - 1];
        node.Evaluate(ctx, pose);
        const Animation::RootMotionDelta delta = extractor.Extract(pose, nullptr, nullptr);
        entity.Place = entity.Place + entity.Facing.Rotate(delta.Translation);
        entity.Facing = (entity.Facing * delta.Rotation).Normalized();
    }
    return entity;
}

RootMotionEntity PlayRootMotion(const SharedPtr<AnimationClip>& clip, int steps)
{
    return PlayRootMotion(clip, std::vector<float>(static_cast<size_t>(steps), 0.125f));
}

// The angle about up from +Z to the way that `facing` turns +Z.
float FacingAngle(const Mathematics::Quaternion& facing)
{
    const Mathematics::Vector3 forward = facing.Rotate(Mathematics::Vector3(0.0f, 0.0f, 1.0f));
    return std::atan2(forward.x, forward.z);
}

// A key of `turn` and `place` at `time`, with a scale of 1.
AnimKeyframe RootKey(float time, const glm::quat& turn, const glm::vec3& place)
{
    AnimKeyframe key{};
    key.time = time;
    key.rotation[0] = turn.x;
    key.rotation[1] = turn.y;
    key.rotation[2] = turn.z;
    key.rotation[3] = turn.w;
    key.scale[0] = key.scale[1] = key.scale[2] = 1.0f;
    key.translation[0] = place.x;
    key.translation[1] = place.y;
    key.translation[2] = place.z;
    return key;
}

// A clip of 1 s with `keys` on the rotation and the translation of `bone`.
SharedPtr<AnimationClip> MakeRootClip(uint32 bone, const std::vector<AnimKeyframe>& keys)
{
    AnimChannel turns{};
    turns.boneIndex = bone;
    turns.path = AnimPath::Rotation;
    turns.keys = keys;
    AnimChannel places = turns;
    places.path = AnimPath::Translation;
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic://RootKeys"));
    clip->SetChannelsAndDurationForTest({turns, places}, 1.0f);
    return clip;
}

// The pose of the first half second of a quarter turn along a circle of 1 m, from a clip whose file declares
// `rootMotion`; a file that declares nothing when it is empty.
Animation::AnimationPose HalfAQuarterTurnDeclaring(const std::optional<Animation::ClipRootMotion>& rootMotion)
{
    const auto clip = MakeRootQuarterTurnClip(1.0f);
    Animation::AnimationClipSettings settings;
    settings.RootMotion = rootMotion;
    clip->SetSettingsForTest(settings);
    Animation::ClipPlayerNode node;
    node.SetClip(clip);
    Animation::EvaluationContext ctx;
    ctx.RootBone = 0;
    Animation::AnimationPose pose;
    node.Evaluate(ctx, pose);
    ctx.DeltaTime = 0.5f;
    node.Evaluate(ctx, pose);
    return pose;
}

} // namespace

// One step over two and a half laps of a curve walk moves and turns the entity as the short steps of the same time.
TEST(RootMotionTurn, ALongStepMovesAndTurnsAsTheShortSteps)
{
    const auto clip = MakeRootQuarterTurnClip(2.0f);
    std::vector<float> longStep(5, 0.125f);
    longStep.push_back(2.5f);
    const RootMotionEntity once = PlayRootMotion(clip, longStep);
    const RootMotionEntity shortSteps = PlayRootMotion(clip, 25);
    EXPECT_NEAR(once.Place.x, shortSteps.Place.x, 1e-4f);
    EXPECT_NEAR(once.Place.z, shortSteps.Place.z, 1e-4f);
    EXPECT_NEAR(std::abs(glm::dot(once.Facing.GetGLM(), shortSteps.Facing.GetGLM())), 1.0f, 1e-5f);
}

// A step inside one lap that covers more than half a turn turns the clip's way, key by key: 0.875 of three quarter
// turns is 236.25 degrees, which the short way would turn as -123.75.
TEST(RootMotionTurn, AStepOfMoreThanHalfATurnTurnsTheClipsWay)
{
    const auto clip = MakeRootTurnClip(0.0f, 1.5f * std::numbers::pi_v<float>, 0.0f);
    const RootMotionEntity once = PlayRootMotion(clip, std::vector<float>{0.875f});
    const RootMotionEntity shortSteps = PlayRootMotion(clip, 7);
    EXPECT_NEAR(FacingAngle(once.Facing), -0.6875f * std::numbers::pi_v<float>, 1e-5f);
    // The same facing by the turn of the clip, not by the turn the other way, which differs by a full circle.
    EXPECT_NEAR(glm::dot(once.Facing.GetGLM(), shortSteps.Facing.GetGLM()), 1.0f, 1e-5f);
}

// A clip whose lap is a whole circle walks the circle in each lap and turns once round, so a lap and a half ends on the
// far side of the circle, facing back.
TEST(RootMotionTurn, ALapOfAFullTurnWalksTheCircle)
{
    constexpr float kRadius = 1.0f;
    const auto clip = MakeRootTurnClip(kRadius, 2.0f * std::numbers::pi_v<float>, 0.0f);
    const RootMotionEntity oneLap = PlayRootMotion(clip, 8);
    EXPECT_NEAR(oneLap.Place.x, 0.0f, 1e-4f);
    EXPECT_NEAR(oneLap.Place.z, 0.0f, 1e-4f);
    const RootMotionEntity lapAndAHalf = PlayRootMotion(clip, 12);
    EXPECT_NEAR(lapAndAHalf.Place.x, 2.0f * kRadius, 1e-4f);
    EXPECT_NEAR(lapAndAHalf.Place.z, 0.0f, 1e-4f);
    EXPECT_NEAR(std::abs(FacingAngle(lapAndAHalf.Facing)), std::numbers::pi_v<float>, 1e-4f);
}

// A clip whose root starts a quarter turn off its rest facing walks where its body faces: the extractor turns the body
// to the entity's way, so the walk starts along the entity's forward.
TEST(RootMotionTurn, AClipThatStartsOffItsRestFacingWalksWhereItsBodyFaces)
{
    constexpr float kRadius = 2.0f;
    const float quarterTurn = 0.5f * std::numbers::pi_v<float>;
    const RootMotionEntity onePass = PlayRootMotion(MakeRootTurnClip(kRadius, quarterTurn, quarterTurn), 8);
    EXPECT_NEAR(onePass.Place.x, kRadius, 1e-4f);
    EXPECT_NEAR(onePass.Place.z, kRadius, 1e-4f);
    EXPECT_NEAR(FacingAngle(onePass.Facing), quarterTurn, 1e-5f);
}

// Keys equal to a rest turned about up within float noise give no turn, and the travel is exactly the keys' travel.
TEST(RootMotionTurn, KeysAtTheirRestWithinFloatNoiseGiveNoTurn)
{
    const glm::quat rest = glm::angleAxis(0.7f, glm::vec3(0.0f, 1.0f, 0.0f));
    Animation::SkeletonData skeleton;
    skeleton.BoneCount = 1;
    skeleton.Parent = {-1};
    skeleton.RestTranslation = {0.0f, 0.0f, 0.0f};
    skeleton.RestRotation = {rest.x, rest.y, rest.z, rest.w};
    skeleton.RestScale = {1.0f, 1.0f, 1.0f};
    glm::quat noisy = rest;
    noisy.w = std::nextafter(rest.w, 2.0f);
    Animation::ClipPlayerNode node;
    node.SetClip(MakeRootClip(0, {RootKey(0.0f, noisy, glm::vec3(0.0f)), RootKey(1.0f, noisy, glm::vec3(3.0f, 0, 0))}));
    Animation::EvaluationContext ctx;
    ctx.RootBone = 0;
    ctx.TargetSkeleton = &skeleton;
    Animation::AnimationPose pose;
    node.Evaluate(ctx, pose);
    ctx.DeltaTime = 0.25f;
    node.Evaluate(ctx, pose);
    EXPECT_EQ(pose.RootTurn, 0.0f);
    EXPECT_EQ(glm::vec3(pose.RootTravel), glm::vec3(0.75f, 0.0f, 0.0f));
}

// A root under a parent that rests turned and scaled, as the root node of a glTF file under its armature, turns about
// the model's up and travels in the model space: the rest of the parent takes the clip's keys there.
TEST(RootMotionTurn, ARootUnderATurnedScaledParentTurnsAboutTheModelsUp)
{
    const glm::quat parentTurn = glm::angleAxis(-0.5f * std::numbers::pi_v<float>, glm::vec3(1.0f, 0.0f, 0.0f));
    const glm::quat rootRest = glm::inverse(parentTurn);
    constexpr float kParentScale = 0.01f;
    Animation::SkeletonData skeleton;
    skeleton.BoneCount = 2;
    skeleton.Parent = {-1, 0};
    skeleton.RestTranslation = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    skeleton.RestRotation = {parentTurn.x, parentTurn.y, parentTurn.z, parentTurn.w,
                             rootRest.x,   rootRest.y,   rootRest.z,   rootRest.w};
    skeleton.RestScale = {kParentScale, kParentScale, kParentScale, 1.0f, 1.0f, 1.0f};
    const std::optional<Animation::ParentRest> above = Animation::RestAboveBone(skeleton, 1);
    ASSERT_TRUE(above.has_value());

    // In the model the root turns a quarter turn about up and walks 2 m forward over the clip.
    const glm::mat3 parentLinear = glm::mat3_cast(parentTurn) * glm::mat3(kParentScale);
    std::vector<AnimKeyframe> keys;
    for (const float time : {0.0f, 0.5f, 1.0f})
    {
        const glm::quat modelTurn = glm::angleAxis(0.5f * std::numbers::pi_v<float> * time, glm::vec3(0.0f, 1.0f, 0.0f));
        keys.push_back(RootKey(time, glm::inverse(parentTurn) * modelTurn * parentTurn * rootRest,
                               glm::inverse(parentLinear) * glm::vec3(0.0f, 0.0f, 2.0f * time)));
    }
    Animation::ClipPlayerNode node;
    node.SetClip(MakeRootClip(1, keys));
    Animation::EvaluationContext ctx;
    ctx.RootBone = 1;
    ctx.RootParentRest = &*above;
    ctx.TargetSkeleton = &skeleton;
    Animation::AnimationPose pose;
    node.Evaluate(ctx, pose);
    ctx.DeltaTime = 0.5f;
    node.Evaluate(ctx, pose);
    EXPECT_NEAR(pose.RootTurn, 0.25f * std::numbers::pi_v<float>, 1e-5f);
    EXPECT_NEAR(pose.RootTravel.x, 0.0f, 1e-5f);
    EXPECT_NEAR(pose.RootTravel.y, 0.0f, 1e-5f);
    EXPECT_NEAR(pose.RootTravel.z, 1.0f, 1e-5f);
}

// A clip that turns a quarter turn on the spot turns the entity by a quarter turn in each pass, and the end of a lap
// does not take the turn back.
TEST(RootMotionTurn, AQuarterTurnOnTheSpotTurnsTheEntityInEachPass)
{
    const auto clip = MakeRootQuarterTurnClip(0.0f);
    const Mathematics::Vector3 forward(0.0f, 0.0f, 1.0f);

    const RootMotionEntity onePass = PlayRootMotion(clip, 8);
    const Mathematics::Vector3 afterOne = onePass.Facing.Rotate(forward);
    EXPECT_NEAR(afterOne.x, 1.0f, 1e-5f) << "after one pass the entity faces " << afterOne.x << ", " << afterOne.z;
    EXPECT_NEAR(afterOne.z, 0.0f, 1e-5f);

    const RootMotionEntity twoPasses = PlayRootMotion(clip, 16);
    const Mathematics::Vector3 afterTwo = twoPasses.Facing.Rotate(forward);
    EXPECT_NEAR(afterTwo.x, 0.0f, 1e-5f) << "after two passes the entity faces " << afterTwo.x << ", " << afterTwo.z;
    EXPECT_NEAR(afterTwo.z, -1.0f, 1e-5f);
    EXPECT_NEAR(glm::length(glm::vec3(twoPasses.Place)), 0.0f, 1e-6f) << "a turn on the spot moved the entity";
}

// A walk along a quarter circle ends where the clip ends, facing the clip's way; four passes close the circle.
TEST(RootMotionTurn, AWalkAlongACurveEndsWhereTheClipEnds)
{
    constexpr float kRadius = 2.0f;
    const auto clip = MakeRootQuarterTurnClip(kRadius);

    const RootMotionEntity onePass = PlayRootMotion(clip, 8);
    EXPECT_NEAR(onePass.Place.x, kRadius, 1e-4f);
    EXPECT_NEAR(onePass.Place.z, kRadius, 1e-4f);
    EXPECT_NEAR(onePass.Facing.Rotate(Mathematics::Vector3(0.0f, 0.0f, 1.0f)).x, 1.0f, 1e-5f);

    const RootMotionEntity fourPasses = PlayRootMotion(clip, 32);
    EXPECT_NEAR(fourPasses.Place.x, 0.0f, 1e-4f) << "four quarter circles do not close: " << fourPasses.Place.x;
    EXPECT_NEAR(fourPasses.Place.z, 0.0f, 1e-4f) << "four quarter circles do not close: " << fourPasses.Place.z;
}

// A clip whose root does not turn moves the entity by exactly its travel, as the sum of its keys gives it, and never
// turns it, over the end of a lap too.
TEST(RootMotionTurn, AClipWithoutATurnMovesTheEntityExactlyAsItsTravel)
{
    const RootMotionEntity entity = PlayRootMotion(MakeRootTravelClip(), 20);
    EXPECT_EQ(glm::vec3(entity.Place), glm::vec3(10.0f, 0.0f, 0.0f));
    EXPECT_EQ(entity.Facing.GetGLM(), Mathematics::Quaternion::Identity().GetGLM());
}

TEST(AnimationGraphHost, EvaluateWritesCompactSkinMatricesAndClearsClipIndex)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;
    using GameEngine::Animation::ClipPlayerNode;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();

    auto node = std::make_unique<ClipPlayerNode>();
    node->SetClip(MakeTranslationClip(2.0f));
    auto player = std::make_unique<AnimationGraphPlayer>();
    player->RootNode = std::move(node);
    const uint64 graphId = graphStore.Create(std::move(player));
    ASSERT_NE(graphId, 0u);

    auto& skStore = Engine::Renderer::SkeletonStore::Instance();
    const uint32 skelId = skStore.CreateSkeleton(1);
    auto* skel = skStore.Get(skelId);
    ASSERT_NE(skel, nullptr);
    FillIdentityInverseBind(skel);
    const uint32 runtimeId = skStore.CreateRuntime(skelId);
    ASSERT_NE(runtimeId, 0u);

    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphId;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    Components::AnimatorRef animRef{};
    animRef.ClipIndex = 7;
    world.AddComponentImmediate(e, animRef);
    Components::SkeletonRef sref{};
    sref.skeletonId = skelId;
    sref.runtimeId = runtimeId;
    world.AddComponentImmediate(e, sref);

    Engine::Renderer::AnimationGraphSystem system(nullptr);
    system.Update(world, 0.0f);

    const auto* afterRef = world.GetComponent<Components::AnimatorRef>(e);
    ASSERT_NE(afterRef, nullptr);
    EXPECT_EQ(afterRef->ClipIndex, 0u);
    EXPECT_TRUE(afterRef->HasComputedPose()) << "a mesh without a computed pose is drawn in its bind pose";

    auto* runtime = skStore.GetRuntime(runtimeId);
    ASSERT_NE(runtime, nullptr);
    ASSERT_GE(runtime->CompactSkinMatrices.size(), 16u);
    EXPECT_NEAR(runtime->CompactSkinMatrices[12], 2.0f, 1e-4f);

    graphStore.ClearForTest();
}

// A clip of one key that turns `bone` by the quaternion `xyzw`.
static SharedPtr<AnimationClip> TurnOneBoneClip(uint32 bone, float32 x, float32 y, float32 z, float32 w)
{
    AnimKeyframe key{};
    key.rotation[0] = x;
    key.rotation[1] = y;
    key.rotation[2] = z;
    key.rotation[3] = w;
    AnimChannel channel{};
    channel.boneIndex = bone;
    channel.path = AnimPath::Rotation;
    channel.keys = {key};
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic://TurnOneBone"));
    clip->SetChannelsAndDurationForTest(std::vector<AnimChannel>{channel}, 1.0f);
    return clip;
}

static std::unique_ptr<GameEngine::Animation::ClipPlayerNode> PlayerOf(SharedPtr<AnimationClip> clip)
{
    auto node = std::make_unique<GameEngine::Animation::ClipPlayerNode>();
    node->SetClip(std::move(clip));
    return node;
}

// A chain of three bones whose rest is far from the identity in all three arrays: each bone 0.5 m along its parent's
// Y, an unequal turn (x, y, z, w) = (0.1, 0.5, 0.5, 0.7), and the scale (2, 3, 4).
static GameEngine::Animation::SkeletonData TurnedChainSkeleton()
{
    GameEngine::Animation::SkeletonData skeleton;
    skeleton.BoneCount = 3;
    skeleton.Parent = {-1, 0, 1};
    for (uint32 bone = 0; bone < 3; ++bone)
    {
        skeleton.RestTranslation.insert(skeleton.RestTranslation.end(), {0.0f, 0.5f, 0.0f});
        skeleton.RestRotation.insert(skeleton.RestRotation.end(), {0.1f, 0.5f, 0.5f, 0.7f});
        skeleton.RestScale.insert(skeleton.RestScale.end(), {2.0f, 3.0f, 4.0f});
    }
    return skeleton;
}

static void ExpectBoneAtRest(const GameEngine::Animation::AnimationPose& pose, uint32 bone)
{
    SCOPED_TRACE(bone);
    ASSERT_LT(bone, pose.BoneCount);
    EXPECT_NEAR(pose.Positions[bone].x, 0.0f, 1e-6f);
    EXPECT_NEAR(pose.Positions[bone].y, 0.5f, 1e-6f);
    EXPECT_NEAR(pose.Positions[bone].z, 0.0f, 1e-6f);
    EXPECT_NEAR(pose.Rotations[bone].GetGLM().x, 0.1f, 1e-6f);
    EXPECT_NEAR(pose.Rotations[bone].GetGLM().y, 0.5f, 1e-6f);
    EXPECT_NEAR(pose.Rotations[bone].GetGLM().z, 0.5f, 1e-6f);
    EXPECT_NEAR(pose.Rotations[bone].GetGLM().w, 0.7f, 1e-6f);
    EXPECT_NEAR(pose.Scales[bone].x, 2.0f, 1e-6f);
    EXPECT_NEAR(pose.Scales[bone].y, 3.0f, 1e-6f);
    EXPECT_NEAR(pose.Scales[bone].z, 4.0f, 1e-6f);
}

// A clip that keys only the middle bone of a turned chain leaves the other two at rest, also in a pose that another
// clip wrote first, and the pose has a bone for each bone of the skeleton.
TEST(AnimationGraphRest, AClipThatKeysPartOfATurnedChainLeavesTheOtherBonesAtRest)
{
    const GameEngine::Animation::SkeletonData skeleton = TurnedChainSkeleton();
    GameEngine::Animation::EvaluationContext ctx;
    ctx.TargetSkeleton = &skeleton;
    GameEngine::Animation::AnimationPose pose;
    auto other = PlayerOf(TurnOneBoneClip(2, 1.0f, 0.0f, 0.0f, 0.0f));
    other->Evaluate(ctx, pose);
    pose.Positions[0] = Mathematics::Vector3(7.0f, 7.0f, 7.0f);

    auto middle = PlayerOf(TurnOneBoneClip(1, 0.0f, 0.0f, 0.0f, 1.0f));
    middle->Evaluate(ctx, pose);

    ASSERT_EQ(pose.BoneCount, 3u);
    ExpectBoneAtRest(pose, 0);
    ExpectBoneAtRest(pose, 2);
    EXPECT_NEAR(pose.Rotations[1].GetGLM().w, 1.0f, 1e-6f);
    EXPECT_NEAR(pose.Scales[1].x, 2.0f, 1e-6f);
}

// The same part clips under a blend and in a state change leave the bones that no clip keys at rest.
TEST(AnimationGraphRest, ABlendAndAStateChangeOfPartClipsLeaveTheOtherBonesAtRest)
{
    using GameEngine::Animation::Blend2Node;
    using GameEngine::Animation::StateMachineNode;
    const GameEngine::Animation::SkeletonData skeleton = TurnedChainSkeleton();
    GameEngine::Animation::EvaluationContext ctx;
    ctx.TargetSkeleton = &skeleton;
    ctx.DeltaTime = 0.25f;
    const float32 half = std::sqrt(0.5f);

    auto blend = std::make_unique<Blend2Node>();
    blend->SetInputA(PlayerOf(TurnOneBoneClip(1, 0.0f, 0.0f, 0.0f, 1.0f)));
    blend->SetInputB(PlayerOf(TurnOneBoneClip(1, half, 0.0f, 0.0f, half)));
    blend->SetWeight(0.5f);
    GameEngine::Animation::AnimationPose blended;
    blend->Evaluate(ctx, blended);
    ASSERT_EQ(blended.BoneCount, 3u);
    ExpectBoneAtRest(blended, 0);
    ExpectBoneAtRest(blended, 2);

    StateMachineNode states;
    states.AddState("Still", PlayerOf(TurnOneBoneClip(1, 0.0f, 0.0f, 0.0f, 1.0f)));
    states.AddState("Turned", PlayerOf(TurnOneBoneClip(1, half, 0.0f, 0.0f, half)));
    states.AddTransition(0, 1, 1.0f, {});
    GameEngine::Animation::AnimationPose changing;
    states.Evaluate(ctx, changing);
    states.Evaluate(ctx, changing);
    ASSERT_TRUE(states.IsTransitioning());
    ASSERT_EQ(changing.BoneCount, 3u);
    ExpectBoneAtRest(changing, 0);
    ExpectBoneAtRest(changing, 2);
}

// An additive layer that keys one bone adds nothing to the others: they keep the base's values, not the rest twice.
TEST(AnimationGraphRest, AnAdditiveLayerAddsNothingToABoneThatItDoesNotKey)
{
    const GameEngine::Animation::SkeletonData skeleton = TurnedChainSkeleton();
    GameEngine::Animation::EvaluationContext ctx;
    ctx.TargetSkeleton = &skeleton;
    GameEngine::Animation::AdditiveBlendNode additive;
    additive.SetBase(PlayerOf(TurnOneBoneClip(1, 0.0f, 0.0f, 0.0f, 1.0f)));
    additive.SetAdditive(PlayerOf(TurnOneBoneClip(1, 0.0f, 0.0f, 0.0f, 1.0f)));
    additive.SetWeight(1.0f);
    GameEngine::Animation::AnimationPose layered;
    additive.Evaluate(ctx, layered);
    GameEngine::Animation::AnimationPose base;
    PlayerOf(TurnOneBoneClip(1, 0.0f, 0.0f, 0.0f, 1.0f))->Evaluate(ctx, base);

    ASSERT_GE(layered.BoneCount, 1u);
    ASSERT_GE(base.BoneCount, 1u);
    EXPECT_NEAR(layered.Positions[0].y, base.Positions[0].y, 1e-6f);
    EXPECT_NEAR(layered.Rotations[0].GetGLM().w, base.Rotations[0].GetGLM().w, 1e-6f);
    EXPECT_NEAR(layered.Scales[0].x, base.Scales[0].x, 1e-6f);
}

// An entity whose graph plays `clip` on a skeleton of two bones, the second 0.5 m up the first; returns its runtime.
static uint32 AddGraphCharacter(ECS::World& world, SharedPtr<AnimationClip> clip, std::vector<float> restRotation,
                                std::vector<float> restScale)
{
    auto player = std::make_unique<GameEngine::Animation::AnimationGraphPlayer>();
    player->RootNode = PlayerOf(std::move(clip));
    auto& skStore = Engine::Renderer::SkeletonStore::Instance();
    const uint32 skelId = skStore.CreateSkeleton(2);
    auto* skel = skStore.Get(skelId);
    skel->Parent = {-1, 0};
    skel->RestTranslation = {0.0f, 0.0f, 0.0f, 0.0f, 0.5f, 0.0f};
    skel->RestRotation = std::move(restRotation);
    skel->RestScale = std::move(restScale);
    FillIdentityInverseBind(skel);
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = GameEngine::Animation::AnimationGraphStore::Instance().Create(std::move(player));
    Components::SkeletonRef sref{};
    sref.skeletonId = skelId;
    sref.runtimeId = skStore.CreateRuntime(skelId);
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    world.AddComponentImmediate(e, Components::AnimatorRef{});
    world.AddComponentImmediate(e, sref);
    return sref.runtimeId;
}

// Two characters in one system: the first turns its second bone, the second's clip keys only its first bone. The
// second character's second bone stands at its rest (a quarter turn about Z, scale 2, 0.5 m up), whichever is first.
TEST(AnimationGraphHost, ABoneThatTheSecondCharactersClipDoesNotKeyStandsAtItsRest)
{
    using GameEngine::Animation::AnimationGraphStore;
    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    auto& skStore = Engine::Renderer::SkeletonStore::Instance();
    const float32 half = std::sqrt(0.5f);
    ECS::World world;

    AddGraphCharacter(world, TurnOneBoneClip(1, half, 0.0f, 0.0f, half), {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f},
                      {1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f});
    const uint32 second =
        AddGraphCharacter(world, TurnOneBoneClip(0, 0.0f, 0.0f, 0.0f, 1.0f),
                          {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, half, half}, {1.0f, 1.0f, 1.0f, 2.0f, 2.0f, 2.0f});

    Engine::Renderer::AnimationGraphSystem system(nullptr);
    system.Update(world, 0.0f);

    const auto* runtime = skStore.GetRuntime(second);
    ASSERT_NE(runtime, nullptr);
    ASSERT_GE(runtime->CompactSkinMatrices.size(), 32u);
    const float* bone = &runtime->CompactSkinMatrices[16];
    EXPECT_NEAR(bone[0], 0.0f, 1e-5f);
    EXPECT_NEAR(bone[1], 2.0f, 1e-5f);
    EXPECT_NEAR(bone[2], 0.0f, 1e-5f);
    EXPECT_NEAR(bone[12], 0.0f, 1e-5f);
    EXPECT_NEAR(bone[13], 0.5f, 1e-5f);
    EXPECT_NEAR(bone[14], 0.0f, 1e-5f);
    graphStore.ClearForTest();
}

// A bone past the pose (a graph with no bones, a second skeleton longer than the first) is drawn at its rest local
// matrix, as the GPU kernel draws a bone that no channel moves: here 0.5 m up its parent with scale 2.
TEST(AnimationGraphRest, ABonePastThePoseIsDrawnAtItsRest)
{
    GameEngine::Animation::SkeletonData skeleton;
    skeleton.BoneCount = 2;
    skeleton.Parent = {-1, 0};
    skeleton.InverseBind.resize(32u);
    FillIdentityInverseBind(&skeleton);
    skeleton.RestLocalMatrix = {1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f,
                                2.0f, 0.0f, 0.0f, 0.0f, 0.0f, 2.0f, 0.0f, 0.0f, 0.0f, 0.0f, 2.0f, 0.0f, 0.0f, 0.5f, 0.0f, 1.0f};
    GameEngine::Animation::AnimationPose pose;
    pose.Resize(1);
    GameEngine::Animation::PoseSampleWorkspace workspace;
    std::vector<float> palette;

    GameEngine::Animation::EmitSkinMatricesFromAnimationPose(skeleton, pose, &palette, workspace);

    ASSERT_EQ(palette.size(), 32u);
    EXPECT_NEAR(palette[16], 2.0f, 1e-6f);
    EXPECT_NEAR(palette[29], 0.5f, 1e-6f);
}

static std::uint64_t CountGraphUpdateRequests(Engine::Renderer::AnimationGraphSystem& system, ECS::World& world)
{
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    system.Update(world, 0.0f);
    return scope.Count();
}

// The walk of a Graph Animator's subtree reads a kept parent index: a frame with no graph player asks no memory,
// also with other parented entities in the World.
TEST(AnimationGraphHost, SubtreeWalkAsksNoMemoryEachFrame)
{
    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    const ECS::EntityHandle root = world.CreateEntity();
    world.AddComponentImmediate(root, animator);
    world.AddComponentImmediate(world.CreateEntity(), Components::Parent{root});
    Engine::Renderer::AnimationGraphSystem system(nullptr);
    system.Update(world, 0.0f);
    system.Update(world, 0.0f);
    const std::uint64_t alone = CountGraphUpdateRequests(system, world);

    for (int pair = 0; pair < 16; ++pair)
        world.AddComponentImmediate(world.CreateEntity(), Components::Parent{world.CreateEntity()});
    system.Update(world, 0.0f);
    const std::uint64_t withPairs = CountGraphUpdateRequests(system, world);
    RecordProperty("requestsAlone", std::to_string(alone));
    RecordProperty("requestsWithPairs", std::to_string(withPairs));
    EXPECT_EQ(alone, 0u);
    EXPECT_EQ(withPairs, 0u);
}

// A child added under a Graph Animator and an entity moved under it by a Parent write, after the first
// frames, are in its subtree at the next frame: the graph clears their clip.
TEST(AnimationGraphHost, AChildAddedOrMovedAfterTheFirstFramesJoinsTheSubtree)
{
    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    const ECS::EntityHandle root = world.CreateEntity();
    world.AddComponentImmediate(root, animator);
    world.AddComponentImmediate(world.CreateEntity(), Components::Parent{root});
    Components::AnimatorRef playing{};
    playing.ClipIndex = 1;
    const ECS::EntityHandle moved = world.CreateEntity();
    world.AddComponentImmediate(moved, Components::Parent{world.CreateEntity()});
    world.AddComponentImmediate(moved, playing);
    Engine::Renderer::AnimationGraphSystem system(nullptr);
    system.Update(world, 0.0f);
    system.Update(world, 0.0f);
    ASSERT_EQ(world.GetComponent<Components::AnimatorRef>(moved)->ClipIndex, 1u) << "outside the subtree";

    const ECS::EntityHandle added = world.CreateEntity();
    world.AddComponentImmediate(added, Components::Parent{root});
    world.AddComponentImmediate(added, playing);
    world.GetComponentForWrite<Components::Parent>(moved)->Entity = root;
    system.Update(world, 0.0f);
    EXPECT_EQ(world.GetComponent<Components::AnimatorRef>(added)->ClipIndex, 0u);
    EXPECT_EQ(world.GetComponent<Components::AnimatorRef>(moved)->ClipIndex, 0u);
}

TEST(AnimationGraphHost, SetFloatPendingAppliesToPlayer)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    auto player = std::make_unique<AnimationGraphPlayer>();
    const uint64 graphId = graphStore.Create(std::move(player));
    ASSERT_NE(graphId, 0u);

    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphId;
    animator.SetFloat("Speed", 4.0f);
    EXPECT_EQ(animator.pendingGraphParamCount, 1u);
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);

    Engine::Renderer::AnimationGraphSystem system(nullptr);
    system.Update(world, 0.016f);

    auto* live = graphStore.Get(graphId);
    ASSERT_NE(live, nullptr);
    float speed = 0.0f;
    ASSERT_TRUE(live->TryGetFloat(GameEngine::HashStringId("Speed"), speed));
    EXPECT_NEAR(speed, 4.0f, 1e-4f);

    const auto* after = world.GetComponent<Components::Animator>(e);
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(after->pendingGraphParamCount, 0u);

    graphStore.ClearForTest();
}

namespace {

struct GraphCharacter
{
    ECS::EntityHandle Entity;
    uint32 RuntimeId = 0;
};

// A one-bone skinned character driven by a paused graph rooted at `root`.
GraphCharacter AddPausedGraphCharacter(ECS::World& world, std::unique_ptr<GameEngine::Animation::AnimGraphNode> root)
{
    auto player = std::make_unique<GameEngine::Animation::AnimationGraphPlayer>();
    player->RootNode = std::move(root);
    auto& skStore = Engine::Renderer::SkeletonStore::Instance();
    const uint32 skelId = skStore.CreateSkeleton(1);
    FillIdentityInverseBind(skStore.Get(skelId));

    GraphCharacter character;
    character.RuntimeId = skStore.CreateRuntime(skelId);
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = GameEngine::Animation::AnimationGraphStore::Instance().Create(std::move(player));
    animator.graphPaused = true;
    character.Entity = world.CreateEntity();
    world.AddComponentImmediate(character.Entity, animator);
    world.AddComponentImmediate(character.Entity, Components::AnimatorRef{});
    Components::SkeletonRef sref{};
    sref.skeletonId = skelId;
    sref.runtimeId = character.RuntimeId;
    world.AddComponentImmediate(character.Entity, sref);
    return character;
}

std::unique_ptr<GameEngine::Animation::ClipPlayerNode> TranslationClipNode(float x)
{
    auto clip = std::make_unique<GameEngine::Animation::ClipPlayerNode>();
    clip->SetClip(MakeTranslationClip(x));
    return clip;
}

// A graph character that plays a clip from x = 0 to x = 4 in one second.
GraphCharacter AddPlayingTravelCharacter(ECS::World& world)
{
    auto clip = std::make_unique<GameEngine::Animation::ClipPlayerNode>();
    clip->SetClip(MakeRootTravelClip());
    const GraphCharacter character = AddPausedGraphCharacter(world, std::move(clip));
    world.GetComponentForWrite<Components::Animator>(character.Entity)->graphPaused = false;
    return character;
}

float32 PoseX(const GraphCharacter& character)
{
    const auto* runtime = Engine::Renderer::SkeletonStore::Instance().GetRuntime(character.RuntimeId);
    return runtime && runtime->CompactSkinMatrices.size() >= 16u ? runtime->CompactSkinMatrices[12] : -1.0f;
}

} // namespace

// Every palette notification advances the world's caster version, which re-arms the
// depth-derived passes, so the graph system notifies only when a palette can differ.
TEST(AnimationGraphHost, GraphAtRestLetsAStillSceneSettle)
{
    // A graph character whose inputs do not change must stop notifying, and a parameter
    // that moves its pose must not.
    auto& graphStore = GameEngine::Animation::AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    auto blend = std::make_unique<GameEngine::Animation::BlendSpace1DNode>();
    for (const float x : {0.0f, 2.0f})
        blend->AddSample(TranslationClipNode(x), x * 0.5f);
    blend->SetParameterName("Speed");
    ECS::World world;
    const GraphCharacter character = AddPausedGraphCharacter(world, std::move(blend));

    Engine::Renderer::RenderServices services;
    Engine::Renderer::AnimationGraphSystem system(&services);
    const auto casterVersion = [&] { return services.ReadShadowCasterContentVersion(world.GetWorldId()); };
    system.Update(world, 0.1f);
    const auto before = casterVersion();
    for (int frame = 0; frame < 3; ++frame)
        system.Update(world, 0.1f);
    EXPECT_EQ(casterVersion(), before) << "a graph whose inputs are unchanged re-poses nothing";

    world.GetComponentForWrite<Components::Animator>(character.Entity)->SetFloat("Speed", 1.0f);
    system.Update(world, 0.1f);
    EXPECT_GT(casterVersion(), before) << "a parameter that moves the pose re-poses the character";
    auto* runtime = Engine::Renderer::SkeletonStore::Instance().GetRuntime(character.RuntimeId);
    ASSERT_NE(runtime, nullptr);
    ASSERT_GE(runtime->CompactSkinMatrices.size(), 16u);
    EXPECT_NEAR(runtime->CompactSkinMatrices[12], 2.0f, 1e-4f);

    graphStore.ClearForTest();
}

// A skinned prop under a bone socket keeps the palette of its own graph: the character's graph does not pose it.
TEST(AnimationGraphHost, APropUnderABoneSocketKeepsItsOwnGraphPalette)
{
    auto& graphStore = GameEngine::Animation::AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    ECS::World world;
    const GraphCharacter character = AddPausedGraphCharacter(world, TranslationClipNode(2.0f));
    const ECS::EntityHandle socket = world.CreateEntity();
    world.AddComponentImmediate(socket, Components::Parent{character.Entity});
    world.AddComponentImmediate(socket, Components::BoneSocket{});
    const GraphCharacter prop = AddPausedGraphCharacter(world, TranslationClipNode(5.0f));
    world.AddComponentImmediate(prop.Entity, Components::Parent{socket});

    Engine::Renderer::AnimationGraphSystem system(nullptr);
    system.Update(world, 0.0f);
    EXPECT_NEAR(PoseX(character), 2.0f, 1e-4f);
    EXPECT_NEAR(PoseX(prop), 5.0f, 1e-4f) << "the character's graph posed the prop under its socket";

    graphStore.ClearForTest();
}

TEST(AnimationGraphHost, GraphCharacterJoiningOrLeavingIsReported)
{
    // A palette that appears or disappears is a change even when every remaining pose
    // is unchanged.
    auto& graphStore = GameEngine::Animation::AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    ECS::World world;
    AddPausedGraphCharacter(world, TranslationClipNode(1.0f));

    Engine::Renderer::RenderServices services;
    Engine::Renderer::AnimationGraphSystem system(&services);
    const auto casterVersion = [&] { return services.ReadShadowCasterContentVersion(world.GetWorldId()); };
    system.Update(world, 0.1f);
    system.Update(world, 0.1f);
    auto before = casterVersion();

    const GraphCharacter joined = AddPausedGraphCharacter(world, TranslationClipNode(1.0f));
    system.Update(world, 0.1f);
    EXPECT_GT(casterVersion(), before) << "a character joining adds a palette";
    before = casterVersion();
    system.Update(world, 0.1f);
    EXPECT_EQ(casterVersion(), before) << "both characters are at rest";

    world.GetComponentForWrite<Components::Animator>(joined.Entity)->active = false;
    system.Update(world, 0.1f);
    EXPECT_GT(casterVersion(), before) << "a character leaving removes a palette";
    before = casterVersion();
    system.Update(world, 0.1f);
    EXPECT_EQ(casterVersion(), before) << "the remaining character is at rest";

    graphStore.ClearForTest();
}

TEST(AnimationGraphHost, PausedGraphThatStillChangesPoseIsReported)
{
    // Graph nodes hold state no input sees: with zero delta time and unchanged parameters,
    // a chain of zero-duration transitions moves the pose one state per update.
    using GameEngine::Animation::StateMachineNode;
    auto& graphStore = GameEngine::Animation::AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    auto machine = std::make_unique<StateMachineNode>();
    for (const float x : {0.0f, 1.0f, 2.0f})
        machine->AddState("At" + std::to_string(static_cast<int>(x)), TranslationClipNode(x));
    machine->AddTransition(0, 1, 0.0f, {});
    machine->AddTransition(1, 2, 0.0f, {});
    ECS::World world;
    const GraphCharacter character = AddPausedGraphCharacter(world, std::move(machine));

    Engine::Renderer::RenderServices services;
    Engine::Renderer::AnimationGraphSystem system(&services);
    const auto casterVersion = [&] { return services.ReadShadowCasterContentVersion(world.GetWorldId()); };
    system.Update(world, 0.1f);
    auto before = casterVersion();
    system.Update(world, 0.1f);
    EXPECT_GT(casterVersion(), before) << "the second transition moved the pose";
    auto* runtime = Engine::Renderer::SkeletonStore::Instance().GetRuntime(character.RuntimeId);
    ASSERT_NE(runtime, nullptr);
    ASSERT_GE(runtime->CompactSkinMatrices.size(), 16u);
    EXPECT_NEAR(runtime->CompactSkinMatrices[12], 2.0f, 1e-4f);

    before = casterVersion();
    system.Update(world, 0.1f);
    system.Update(world, 0.1f);
    EXPECT_EQ(casterVersion(), before) << "the last state has no transition, so the pose holds";

    graphStore.ClearForTest();
}

TEST(AnimationGraphHost, PausedClockHoldsThePoseAndResumesWhereItStopped)
{
    auto& graphStore = GameEngine::Animation::AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    ECS::World world;
    const GraphCharacter character = AddPlayingTravelCharacter(world);
    ECS::SystemManager systems;
    systems.AddSystem<Engine::Renderer::AnimationGraphSystem>(nullptr);
    systems.Update(world, 0.1f);
    const float32 held = PoseX(character);
    ASSERT_GT(held, 0.0f);

    world.GetSimulationClock().SetTimeScale(0.0);
    for (int frame = 0; frame < 10; ++frame)
    {
        systems.Update(world, 0.1f);
        EXPECT_EQ(PoseX(character), held) << "frame " << frame << " moved the pose while paused";
    }
    world.GetSimulationClock().SetTimeScale(1.0);
    systems.Update(world, 0.1f);
    EXPECT_NEAR(PoseX(character), held + 0.4f, 1e-4f) << "play resumes from the held pose";

    graphStore.ClearForTest();
}

TEST(AnimationGraphHost, HalfTimeScaleAdvancesThePoseHalfAsFar)
{
    auto& graphStore = GameEngine::Animation::AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    ECS::World world;
    const GraphCharacter character = AddPlayingTravelCharacter(world);
    ECS::SystemManager systems;
    systems.AddSystem<Engine::Renderer::AnimationGraphSystem>(nullptr);
    systems.Update(world, 0.1f);
    const float32 start = PoseX(character);

    world.GetSimulationClock().SetTimeScale(0.5);
    systems.Update(world, 0.1f);
    EXPECT_NEAR(PoseX(character), start + 0.2f, 1e-4f);

    graphStore.ClearForTest();
}

TEST(AnimationGraphHost, ClipPlayerHugeSpeedDoesNotHang)
{
    using GameEngine::Animation::ClipPlayerNode;
    using GameEngine::Animation::EvaluationContext;
    using GameEngine::Animation::AnimationPose;

    ClipPlayerNode node;
    node.SetClip(MakeTranslationClip(1.0f));
    node.SetLooping(true);
    node.SetSpeed(std::numeric_limits<float>::infinity());
    EvaluationContext ctx;
    ctx.DeltaTime = 0.016f;
    AnimationPose pose;
    node.Evaluate(ctx, pose);
    node.SetSpeed(1.0e20f);
    node.Evaluate(ctx, pose);
    EXPECT_TRUE(std::isfinite(node.GetTime()));
    EXPECT_GE(node.GetTime(), 0.0f);
    EXPECT_LE(node.GetTime(), 1.0f);
}

// The graph's clip player plays a key's own step on a linear channel, and shows each key at its own time.
TEST(AnimationGraphHost, ClipPlayerPlaysAKeysOwnStep)
{
    using GameEngine::Animation::AnimationPose;
    using GameEngine::Animation::ClipPlayerNode;
    using GameEngine::Animation::EvaluationContext;

    AnimChannel channel{};
    channel.boneIndex = 0;
    channel.path = AnimPath::Translation;
    channel.interp = AnimInterp::Linear;
    for (const auto& [time, value] : {std::pair{0.0f, 0.0f}, std::pair{0.5f, 10.0f}, std::pair{1.0f, 20.0f}})
    {
        AnimKeyframe key{};
        key.time = time;
        key.translation[0] = value;
        channel.keys.push_back(key);
    }
    channel.keys[1].hasSegmentInterpOverride = true;
    channel.keys[1].segmentInterp = AnimInterp::Step;
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic://KeyStep"));
    clip->SetChannelsAndDurationForTest(std::vector<AnimChannel>{channel}, 1.0f);

    ClipPlayerNode node;
    node.SetClip(clip);
    node.SetLooping(false);
    EvaluationContext ctx;
    ctx.DeltaTime = 0.0f;
    AnimationPose pose;
    for (const auto& [time, expected] : {std::pair{0.25f, 5.0f}, std::pair{0.5f, 10.0f}, std::pair{0.75f, 10.0f},
                                         std::pair{1.0f, 20.0f}})
    {
        node.SetTime(time);
        node.Evaluate(ctx, pose);
        ASSERT_EQ(pose.BoneCount, 1u);
        EXPECT_FLOAT_EQ(pose.Positions[0].x, expected) << time;
    }
}

TEST(AnimationGraphHost, MissingGraphGuidLatchesAndClearsClipIndex)
{
    using GameEngine::Animation::AnimationGraphStore;

    ApplicationConfig config{};
    config.AssetDirectory = TestPaths::StagedEngineAssetsDir().string();
    ScriptsConfig scriptsConfig{};
    scriptsConfig.disableClr = true;
    EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);
    ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();

    auto& skStore = Engine::Renderer::SkeletonStore::Instance();
    const uint32 skelId = skStore.CreateSkeleton(1);
    auto* skel = skStore.Get(skelId);
    ASSERT_NE(skel, nullptr);
    FillIdentityInverseBind(skel);
    const uint32 runtimeId = skStore.CreateRuntime(skelId);
    ASSERT_NE(runtimeId, 0u);

    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphGuid.Set(GUID::Generate());
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    Components::AnimatorRef animRef{};
    animRef.ClipIndex = 7;
    world.AddComponentImmediate(e, animRef);
    Components::SkeletonRef sref{};
    sref.skeletonId = skelId;
    sref.runtimeId = runtimeId;
    world.AddComponentImmediate(e, sref);

    Engine::Renderer::AnimationGraphSystem system(nullptr);
    system.Update(world, 0.016f);
    system.Update(world, 0.016f);

    const auto* after = world.GetComponent<Components::Animator>(e);
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(after->graphRuntimeId, 0u);
    EXPECT_EQ(after->graphInstanceGuid, animator.graphGuid.ToGuid());
    const auto* afterRef = world.GetComponent<Components::AnimatorRef>(e);
    ASSERT_NE(afterRef, nullptr);
    EXPECT_EQ(afterRef->ClipIndex, 0u);

    graphStore.ClearForTest();
    EngineCore::GetInstance().Shutdown();
}

TEST(AnimationGraphHost, ZeroingCopiedGraphHandleSparesOriginalOnDestroy)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    const uint64 graphId = graphStore.Create(std::make_unique<AnimationGraphPlayer>());
    ASSERT_NE(graphId, 0u);

    ECS::World world;
    Engine::Renderer::RegisterRenderWorldHooks(world);
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphId;
    const ECS::EntityHandle original = world.CreateEntity();
    world.AddComponentImmediate(original, animator);

    const ECS::EntityHandle clone = world.CloneEntityBytes(original);
    ASSERT_TRUE(clone.IsValid());
    auto* cloned = world.GetComponent<Components::Animator>(clone);
    ASSERT_NE(cloned, nullptr);
    Components::Animator repaired = *cloned;
    repaired.graphRuntimeId = 0;
    repaired.graphInstanceGuid = GUID{};
    repaired.pendingGraphParamCount = 0;
    world.AddComponentImmediate(clone, repaired);

    world.DestroyEntityImmediate(clone);
    EXPECT_NE(graphStore.Get(graphId), nullptr);

    graphStore.ClearForTest();
}

TEST(AnimationGraphHost, DestroyEntityReleasesStoreSlot)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    const uint64 graphId = graphStore.Create(std::make_unique<AnimationGraphPlayer>());
    ASSERT_NE(graphId, 0u);
    auto& collectorStore = GameEngine::Animation::AnimationEventCollectorStore::Instance();
    const uint64 collectorId = collectorStore.Create();
    ASSERT_NE(collectorId, 0u);

    ECS::World world;
    Engine::Renderer::RegisterRenderWorldHooks(world);
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphId;
    animator.eventCollectorId = collectorId;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    world.DestroyEntityImmediate(e);

    EXPECT_EQ(graphStore.Get(graphId), nullptr);
    EXPECT_EQ(collectorStore.Get(collectorId), nullptr);
    graphStore.ClearForTest();
}

TEST(AnimationGraphHost, CharacterGraphParamsStampSpeedAndGrounded)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    auto player = std::make_unique<AnimationGraphPlayer>();
    const uint64 graphId = graphStore.Create(std::move(player));
    ASSERT_NE(graphId, 0u);

    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphId;
    Components::CharacterController character{};
    character.desiredVelocityX = 3.0f;
    character.desiredVelocityY = 100.0f;
    character.desiredVelocityZ = -4.0f;
    character.grounded = true;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    world.AddComponentImmediate(e, character);

    Engine::Renderer::CharacterGraphParamSystem params;
    params.Update(world, 0.016f);

    const auto* stamped = world.GetComponent<Components::Animator>(e);
    ASSERT_NE(stamped, nullptr);
    EXPECT_EQ(stamped->pendingGraphParamCount, 2u);

    Engine::Renderer::AnimationGraphSystem graph(nullptr);
    graph.Update(world, 0.016f);

    auto* live = graphStore.Get(graphId);
    ASSERT_NE(live, nullptr);
    float speed = 0.0f;
    ASSERT_TRUE(live->TryGetFloat(GameEngine::HashStringId("Speed"), speed));
    EXPECT_NEAR(speed, 5.0f, 1e-4f);
    bool grounded = false;
    ASSERT_TRUE(live->TryGetBool(GameEngine::HashStringId("Grounded"), grounded));
    EXPECT_TRUE(grounded);

    const auto* after = world.GetComponent<Components::Animator>(e);
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(after->pendingGraphParamCount, 0u);

    graphStore.ClearForTest();
}

TEST(AnimationGraphHost, CharacterGraphParamsClipSourceIsNoOp)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    auto player = std::make_unique<AnimationGraphPlayer>();
    const uint64 graphId = graphStore.Create(std::move(player));
    ASSERT_NE(graphId, 0u);

    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Clip;
    animator.graphRuntimeId = graphId;
    Components::CharacterController character{};
    character.desiredVelocityX = 3.0f;
    character.desiredVelocityZ = 4.0f;
    character.grounded = true;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    world.AddComponentImmediate(e, character);

    Engine::Renderer::CharacterGraphParamSystem params;
    params.Update(world, 0.016f);

    const auto* after = world.GetComponent<Components::Animator>(e);
    ASSERT_NE(after, nullptr);
    EXPECT_EQ(after->pendingGraphParamCount, 0u);

    auto* live = graphStore.Get(graphId);
    ASSERT_NE(live, nullptr);
    float speed = 99.0f;
    EXPECT_FALSE(live->TryGetFloat(GameEngine::HashStringId("Speed"), speed));
    EXPECT_FLOAT_EQ(speed, 99.0f);

    graphStore.ClearForTest();
}

// The character parameters push a value only when the graph does not hold it. A character that stands still writes
// and marks nothing once its graph (made in code or from an asset) took its values; a changed wish marks its Animator
// once, with only the changed parameter. A clip Animator is never written, and a warm update asks for no memory.
TEST(AnimationGraphHost, CharacterGraphParamsPushOnlyAValueTheGraphDoesNotHold)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    const uint64 graphId = graphStore.Create(std::make_unique<AnimationGraphPlayer>());
    ASSERT_NE(graphId, 0u);

    ECS::World world;
    Components::CharacterController character{};
    character.grounded = true;
    Components::Animator graphAnimator{};
    graphAnimator.source = Components::AnimatorPlaybackSource::Graph;
    graphAnimator.graphRuntimeId = graphId;
    const ECS::EntityHandle graphEntity = world.CreateEntity();
    world.AddComponentImmediate(graphEntity, graphAnimator);
    world.AddComponentImmediate(graphEntity, character);
    world.AddComponentImmediate(graphEntity, Components::MakeName("graph")); // a chunk of its own
    // A graph from an asset: its GUID names the graph of its player, so no swap is pending.
    Components::Animator assetAnimator = graphAnimator;
    assetAnimator.graphRuntimeId = graphStore.Create(std::make_unique<AnimationGraphPlayer>());
    assetAnimator.graphGuid.Set(GUID::Generate());
    assetAnimator.graphInstanceGuid = assetAnimator.graphGuid.ToGuid();
    const ECS::EntityHandle assetEntity = world.CreateEntity();
    world.AddComponentImmediate(assetEntity, assetAnimator);
    world.AddComponentImmediate(assetEntity, character);
    Components::Animator clipAnimator{};
    clipAnimator.source = Components::AnimatorPlaybackSource::Clip;
    const ECS::EntityHandle clipEntity = world.CreateEntity();
    world.AddComponentImmediate(clipEntity, clipAnimator);
    world.AddComponentImmediate(clipEntity, character);

    Engine::Renderer::CharacterGraphParamSystem params;
    Engine::Renderer::AnimationGraphSystem graph(nullptr);
    params.Update(world, 0.016f);
    graph.Update(world, 0.016f);

    const uint64 still = world.GetGlobalSystemVersion();
    GameEngine::Memory::AllocationCountScope scope(GameEngine::Memory::CountWindow::ThisThread);
    params.Update(world, 0.016f);
    const std::uint64_t requests = scope.Count();
    EXPECT_TRUE(TestUtils::RowsChangedSince<Components::Animator>(world, still).empty())
        << "a character that stands still marked its Animator";
    EXPECT_EQ(world.GetComponent<Components::Animator>(graphEntity)->pendingGraphParamCount, 0u);
    EXPECT_EQ(requests, 0u);

    world.GetComponentForWrite<Components::CharacterController>(graphEntity)->desiredVelocityX = 3.0f;
    const uint64 moved = world.GetGlobalSystemVersion();
    params.Update(world, 0.016f);
    EXPECT_EQ(TestUtils::RowsChangedSince<Components::Animator>(world, moved),
              std::vector<ECS::EntityHandle>{graphEntity});
    const auto* written = world.GetComponent<Components::Animator>(graphEntity);
    ASSERT_EQ(written->pendingGraphParamCount, 1u) << "only the changed parameter is pushed";
    EXPECT_EQ(written->pendingGraphParams[0].id, GameEngine::HashStringId("Speed"));
    EXPECT_FLOAT_EQ(written->pendingGraphParams[0].floatValue, 3.0f);

    graphStore.ClearForTest();
}

// A push that the graph has not consumed yet wins over the player's value: when a script queued another Speed, the
// character's Speed is pushed again although the player holds it.
TEST(AnimationGraphHost, CharacterGraphParamsPushOverAPendingValueThatThePlayerDoesNotHold)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    const uint64 graphId = graphStore.Create(std::make_unique<AnimationGraphPlayer>());
    ASSERT_NE(graphId, 0u);

    ECS::World world;
    Components::CharacterController character{};
    character.grounded = true;
    character.desiredVelocityX = 3.0f;
    Components::Animator graphAnimator{};
    graphAnimator.source = Components::AnimatorPlaybackSource::Graph;
    graphAnimator.graphRuntimeId = graphId;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, graphAnimator);
    world.AddComponentImmediate(e, character);

    Engine::Renderer::CharacterGraphParamSystem params;
    Engine::Renderer::AnimationGraphSystem graph(nullptr);
    params.Update(world, 0.016f);
    graph.Update(world, 0.016f);
    float held = 0.0f;
    ASSERT_TRUE(graphStore.Get(graphId)->TryGetFloat(GameEngine::HashStringId("Speed"), held));
    ASSERT_FLOAT_EQ(held, 3.0f);

    world.GetComponentForWrite<Components::Animator>(e)->SetFloat("Speed", 7.0f);
    params.Update(world, 0.016f);
    const auto* animator = world.GetComponent<Components::Animator>(e);
    ASSERT_EQ(animator->pendingGraphParamCount, 1u);
    EXPECT_EQ(animator->pendingGraphParams[0].id, GameEngine::HashStringId("Speed"));
    EXPECT_FLOAT_EQ(animator->pendingGraphParams[0].floatValue, 3.0f) << "the pending 7 would replace the held 3";

    graphStore.ClearForTest();
}

// A graph swap by PlayGraph makes a new player with its authored defaults before the pending pushes apply. The
// outgoing player's values do not count: Speed and Grounded are pushed in the swap's first frame.
TEST(AnimationGraphHost, CharacterGraphParamsPushToAGraphThatPlayGraphSwapsIn)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    const uint64 graphId = graphStore.Create(std::make_unique<AnimationGraphPlayer>());
    ASSERT_NE(graphId, 0u);

    ECS::World world;
    Components::CharacterController character{};
    character.grounded = true;
    character.desiredVelocityX = 3.0f;
    Components::Animator graphAnimator{};
    graphAnimator.source = Components::AnimatorPlaybackSource::Graph;
    graphAnimator.graphRuntimeId = graphId;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, graphAnimator);
    world.AddComponentImmediate(e, character);

    Engine::Renderer::CharacterGraphParamSystem params;
    Engine::Renderer::AnimationGraphSystem graph(nullptr);
    params.Update(world, 0.016f);
    graph.Update(world, 0.016f);
    ASSERT_EQ(world.GetComponent<Components::Animator>(e)->pendingGraphParamCount, 0u);

    world.GetComponentForWrite<Components::Animator>(e)->PlayGraph(GUID::Generate());
    params.Update(world, 0.016f);
    EXPECT_EQ(world.GetComponent<Components::Animator>(e)->pendingGraphParamCount, 2u)
        << "the swapped-in graph starts with its own defaults, so Speed and Grounded must be pushed";

    graphStore.ClearForTest();
}

TEST(AnimationGraphHost, CharacterGraphParamsNonFiniteWishIsZeroSpeed)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    auto player = std::make_unique<AnimationGraphPlayer>();
    const uint64 graphId = graphStore.Create(std::move(player));
    ASSERT_NE(graphId, 0u);

    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphId;
    Components::CharacterController character{};
    character.desiredVelocityX = std::numeric_limits<float>::infinity();
    character.desiredVelocityZ = 4.0f;
    character.grounded = false;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    world.AddComponentImmediate(e, character);

    Engine::Renderer::CharacterGraphParamSystem params;
    params.Update(world, 0.016f);
    Engine::Renderer::AnimationGraphSystem graph(nullptr);
    graph.Update(world, 0.016f);

    auto* live = graphStore.Get(graphId);
    ASSERT_NE(live, nullptr);
    float speed = 99.0f;
    ASSERT_TRUE(live->TryGetFloat(GameEngine::HashStringId("Speed"), speed));
    EXPECT_FLOAT_EQ(speed, 0.0f);
    bool grounded = true;
    ASSERT_TRUE(live->TryGetBool(GameEngine::HashStringId("Grounded"), grounded));
    EXPECT_FALSE(grounded);

    graphStore.ClearForTest();
}

TEST(AnimationGraphHost, RootMotionStampsCharacterDisplacement)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;
    using GameEngine::Animation::ClipPlayerNode;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();

    auto node = std::make_unique<ClipPlayerNode>();
    node->SetClip(MakeRootTravelClip());
    auto player = std::make_unique<AnimationGraphPlayer>();
    player->RootNode = std::move(node);
    const uint64 graphId = graphStore.Create(std::move(player));
    ASSERT_NE(graphId, 0u);

    auto& skStore = Engine::Renderer::SkeletonStore::Instance();
    const uint32 skelId = skStore.CreateSkeleton(1);
    auto* skel = skStore.Get(skelId);
    ASSERT_NE(skel, nullptr);
    FillIdentityInverseBind(skel);
    const uint32 runtimeId = skStore.CreateRuntime(skelId);
    ASSERT_NE(runtimeId, 0u);

    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphId;
    animator.rootMotionLocal = true;
    Components::CharacterController character{};
    character.desiredVelocityX = 99.0f;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    world.AddComponentImmediate(e, character);
    world.AddComponentImmediate(e, Components::Transform{});
    Components::AnimatorRef animRef{};
    world.AddComponentImmediate(e, animRef);
    Components::SkeletonRef sref{};
    sref.skeletonId = skelId;
    sref.runtimeId = runtimeId;
    world.AddComponentImmediate(e, sref);

    Engine::Renderer::AnimationGraphSystem system(nullptr);
    system.Update(world, 0.25f);
    const auto* first = world.GetComponent<Components::CharacterController>(e);
    ASSERT_NE(first, nullptr);
    EXPECT_FALSE(first->hasAnimationDisplacement);

    system.Update(world, 0.25f);
    const auto* stamped = world.GetComponent<Components::CharacterController>(e);
    ASSERT_NE(stamped, nullptr);
    ASSERT_TRUE(stamped->hasAnimationDisplacement);
    EXPECT_NEAR(stamped->animationDisplacementX, 1.0f, 1e-3f);
    EXPECT_NEAR(stamped->animationDisplacementZ, 0.0f, 1e-3f);
    EXPECT_FLOAT_EQ(stamped->animationDisplacementSeconds, 0.25f);
    EXPECT_FLOAT_EQ(stamped->desiredVelocityX, 99.0f);

    // No step takes the travel, so the next frame adds its travel and its time. The time is game time: the clip's
    // speed is in the travel.
    world.GetComponentForWrite<Components::Animator>(e)->speedScale = 2.0f;
    system.Update(world, 0.125f);
    const auto* pending = world.GetComponent<Components::CharacterController>(e);
    EXPECT_NEAR(pending->animationDisplacementX, 2.0f, 1e-3f);
    EXPECT_FLOAT_EQ(pending->animationDisplacementSeconds, 0.375f);

    auto* runtime = skStore.GetRuntime(runtimeId);
    ASSERT_NE(runtime, nullptr);
    ASSERT_GE(runtime->CompactSkinMatrices.size(), 16u);
    EXPECT_NEAR(runtime->CompactSkinMatrices[12], 0.0f, 1e-3f);

    graphStore.ClearForTest();
}

TEST(AnimationGraphHost, RootMotionOffDoesNotStampDisplacement)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;
    using GameEngine::Animation::ClipPlayerNode;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();

    auto node = std::make_unique<ClipPlayerNode>();
    node->SetClip(MakeRootTravelClip());
    auto player = std::make_unique<AnimationGraphPlayer>();
    player->RootNode = std::move(node);
    const uint64 graphId = graphStore.Create(std::move(player));
    ASSERT_NE(graphId, 0u);

    auto& skStore = Engine::Renderer::SkeletonStore::Instance();
    const uint32 skelId = skStore.CreateSkeleton(1);
    auto* skel = skStore.Get(skelId);
    ASSERT_NE(skel, nullptr);
    FillIdentityInverseBind(skel);
    const uint32 runtimeId = skStore.CreateRuntime(skelId);

    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphId;
    animator.rootMotionLocal = false;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    world.AddComponentImmediate(e, Components::CharacterController{});
    Components::AnimatorRef animRef{};
    world.AddComponentImmediate(e, animRef);
    Components::SkeletonRef sref{};
    sref.skeletonId = skelId;
    sref.runtimeId = runtimeId;
    world.AddComponentImmediate(e, sref);

    Engine::Renderer::AnimationGraphSystem system(nullptr);
    system.Update(world, 0.25f);
    system.Update(world, 0.25f);

    const auto* cc = world.GetComponent<Components::CharacterController>(e);
    ASSERT_NE(cc, nullptr);
    EXPECT_FALSE(cc->hasAnimationDisplacement);

    graphStore.ClearForTest();
}

TEST(AnimationGraphHost, RootMotionAppliesToTransformWithoutCharacter)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;
    using GameEngine::Animation::ClipPlayerNode;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();

    auto node = std::make_unique<ClipPlayerNode>();
    node->SetClip(MakeRootTravelClip());
    auto player = std::make_unique<AnimationGraphPlayer>();
    player->RootNode = std::move(node);
    const uint64 graphId = graphStore.Create(std::move(player));
    ASSERT_NE(graphId, 0u);

    auto& skStore = Engine::Renderer::SkeletonStore::Instance();
    const uint32 skelId = skStore.CreateSkeleton(1);
    auto* skel = skStore.Get(skelId);
    ASSERT_NE(skel, nullptr);
    FillIdentityInverseBind(skel);
    const uint32 runtimeId = skStore.CreateRuntime(skelId);

    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphId;
    animator.rootMotionLocal = true;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    world.AddComponentImmediate(e, Components::Transform{});
    Components::AnimatorRef animRef{};
    world.AddComponentImmediate(e, animRef);
    Components::SkeletonRef sref{};
    sref.skeletonId = skelId;
    sref.runtimeId = runtimeId;
    world.AddComponentImmediate(e, sref);

    Engine::Renderer::AnimationGraphSystem system(nullptr);
    system.Update(world, 0.25f);
    system.Update(world, 0.25f);

    const auto* transform = world.GetComponent<Components::Transform>(e);
    ASSERT_NE(transform, nullptr);
    EXPECT_NEAR(transform->GetPosition().X, 1.0, 1e-3);

    graphStore.ClearForTest();
}

namespace {
// Plays a root travel of (4, 0, 2) m/s for 1/4 s on an entity at `scale` that faces `facing`, and returns what the
// system did with it: the move of the Transform, or with a CharacterController (and no physics world), its pending
// travel.
Mathematics::Vector3 RootTravelOfAScaledEntity(const Mathematics::Vector3& scale, const Mathematics::Quaternion& facing,
                                               bool hasController, float parentScale)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;
    using GameEngine::Animation::ClipPlayerNode;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    auto node = std::make_unique<ClipPlayerNode>();
    node->SetClip(MakeRootTravelClip(2.0f));
    auto player = std::make_unique<AnimationGraphPlayer>();
    player->RootNode = std::move(node);
    const uint64 graphId = graphStore.Create(std::move(player));
    EXPECT_NE(graphId, 0u);

    auto& skStore = Engine::Renderer::SkeletonStore::Instance();
    const uint32 skelId = skStore.CreateSkeleton(1);
    FillIdentityInverseBind(skStore.Get(skelId));

    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphId;
    animator.rootMotionLocal = true;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    world.AddComponentImmediate(e, Components::Transform::FromTRS(Mathematics::WorldPosition{0.0, 0.0, 0.0}, facing,
                                                                  scale));
    const ECS::EntityHandle parent = world.CreateEntity();
    const Mathematics::Vector3 parentScales(parentScale, parentScale, parentScale);
    world.AddComponentImmediate(parent, Components::Transform::FromTRS(Mathematics::WorldPosition{0.0, 0.0, 0.0},
                                                                       Mathematics::Quaternion::Identity(),
                                                                       parentScales));
    world.AddComponentImmediate(e, Components::Parent{parent});
    if (hasController)
        world.AddComponentImmediate(e, Components::CharacterController{});
    world.AddComponentImmediate(e, Components::AnimatorRef{});
    Components::SkeletonRef sref{};
    sref.skeletonId = skelId;
    sref.runtimeId = skStore.CreateRuntime(skelId);
    world.AddComponentImmediate(e, sref);

    Engine::Renderer::AnimationGraphSystem system(nullptr);
    system.Update(world, 0.25f);
    system.Update(world, 0.25f);

    Mathematics::Vector3 travel;
    if (hasController)
    {
        const auto* character = world.GetComponent<Components::CharacterController>(e);
        travel = Mathematics::Vector3(character->animationDisplacementX, character->animationDisplacementY,
                                      character->animationDisplacementZ);
    }
    else
    {
        const Mathematics::WorldPosition place = world.GetComponent<Components::Transform>(e)->GetPosition();
        travel = Mathematics::Vector3(static_cast<float>(place.X), static_cast<float>(place.Y),
                                      static_cast<float>(place.Z));
    }
    graphStore.ClearForTest();
    return travel;
}
} // namespace

// A character drawn at a scale walks as far as its drawn feet: the clip's travel of (1, 0, 0.5) m in 1/4 s is scaled
// on each axis of the character, then turned to its facing, on the Transform and for the CharacterController alike.
TEST(AnimationGraphHost, RootMotionScalesTheTravelOnEachAxisOfTheCharacter)
{
    const float halfQuarterTurn = 0.25f * 3.14159265f;
    const Mathematics::Quaternion quarterTurn(std::cos(halfQuarterTurn), 0.0f, std::sin(halfQuarterTurn), 0.0f);
    struct Case
    {
        Mathematics::Vector3 Scale;
        Mathematics::Quaternion Facing;
        float ParentScale = 1.0f;
    };
    // Under a parent of scale 2, the Transform moves by its own scale and the parent scales that place; the
    // controller's travel is in the world, so it takes the parent's scale too.
    const Case cases[] = {{Mathematics::Vector3(2.0f, 2.0f, 2.0f), Mathematics::Quaternion::Identity()},
                          {Mathematics::Vector3(1.0f, 1.0f, 3.0f), quarterTurn},
                          {Mathematics::Vector3(1.0f, 1.0f, 3.0f), quarterTurn, 2.0f}};
    for (const Case& c : cases)
    {
        const Mathematics::Vector3 expected = c.Facing.Rotate(Mathematics::Vector3(1.0f * c.Scale.x, 0.0f,
                                                                                   0.5f * c.Scale.z));
        for (const bool hasController : {false, true})
        {
            SCOPED_TRACE(::testing::Message() << "scale " << c.Scale.x << ", " << c.Scale.y << ", " << c.Scale.z
                                              << (hasController ? ", controller" : ", Transform"));
            const Mathematics::Vector3 travel = RootTravelOfAScaledEntity(c.Scale, c.Facing, hasController,
                                                                          c.ParentScale);
            const float worldScale = hasController ? c.ParentScale : 1.0f;
            EXPECT_NEAR(travel.x, expected.x * worldScale, 1e-3f);
            EXPECT_NEAR(travel.y, 0.0f, 1e-3f);
            EXPECT_NEAR(travel.z, expected.z * worldScale, 1e-3f);
        }
    }
}

// The system turns an entity without a CharacterController by the turn of its clip. The first update gives no motion,
// so four updates of 1/8 s after it turn the entity by four eighths of a quarter turn.
TEST(AnimationGraphHost, RootMotionTurnsTheTransformWithoutCharacter)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;
    using GameEngine::Animation::ClipPlayerNode;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();

    auto node = std::make_unique<ClipPlayerNode>();
    node->SetClip(MakeRootQuarterTurnClip(0.0f));
    auto player = std::make_unique<AnimationGraphPlayer>();
    player->RootNode = std::move(node);
    const uint64 graphId = graphStore.Create(std::move(player));
    ASSERT_NE(graphId, 0u);

    auto& skStore = Engine::Renderer::SkeletonStore::Instance();
    const uint32 skelId = skStore.CreateSkeleton(1);
    auto* skel = skStore.Get(skelId);
    ASSERT_NE(skel, nullptr);
    FillIdentityInverseBind(skel);
    const uint32 runtimeId = skStore.CreateRuntime(skelId);

    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphId;
    animator.rootMotionLocal = true;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    world.AddComponentImmediate(e, Components::Transform{});
    world.AddComponentImmediate(e, Components::AnimatorRef{});
    Components::SkeletonRef sref{};
    sref.skeletonId = skelId;
    sref.runtimeId = runtimeId;
    world.AddComponentImmediate(e, sref);

    Engine::Renderer::AnimationGraphSystem system(nullptr);
    for (int update = 0; update < 5; ++update)
        system.Update(world, 0.125f);

    const auto* transform = world.GetComponent<Components::Transform>(e);
    ASSERT_NE(transform, nullptr);
    EXPECT_NEAR(FacingAngle(transform->GetRotation()), 0.25f * std::numbers::pi_v<float>, 1e-4f);
    EXPECT_NEAR(glm::length(glm::vec3(transform->GetPosition().X, transform->GetPosition().Y,
                                      transform->GetPosition().Z)),
                0.0f, 1e-5f)
        << "a turn on the spot moved the entity";

    graphStore.ClearForTest();
}

// A clip whose file turns a part of the root motion off gives the entity none of that part and all of the other.
TEST(RootMotionTurn, AFileThatTurnsAPartOffGivesNoneOfIt)
{
    const Animation::AnimationPose declaresNothing = HalfAQuarterTurnDeclaring(std::nullopt);
    ASSERT_NEAR(declaresNothing.RootTurn, 0.25f * std::numbers::pi_v<float>, 1e-5f);
    ASSERT_GT(glm::length(glm::vec3(declaresNothing.RootTravel)), 0.5f);

    Animation::ClipRootMotion noTurn;
    noTurn.Rotation = false;
    const Animation::AnimationPose travelOnly = HalfAQuarterTurnDeclaring(noTurn);
    EXPECT_EQ(travelOnly.RootTurn, 0.0f);
    EXPECT_EQ(glm::vec3(travelOnly.RootTravel), glm::vec3(declaresNothing.RootTravel));

    Animation::ClipRootMotion noTravel;
    noTravel.Translation = false;
    const Animation::AnimationPose turnOnly = HalfAQuarterTurnDeclaring(noTravel);
    EXPECT_EQ(turnOnly.RootTurn, declaresNothing.RootTurn);
    EXPECT_EQ(glm::vec3(turnOnly.RootTravel), glm::vec3(0.0f));
}

// The rest above the root is made again when the skeleton is written in place: bone 0 that turns about its own Z
// turns the entity only after its parent is written to rest a quarter turn over X, which takes that Z to up.
TEST(AnimationGraphHost, RootMotionReadsTheRestOfASkeletonWrittenInPlace)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;
    using GameEngine::Animation::ClipPlayerNode;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    std::vector<AnimKeyframe> keys;
    for (const float time : {0.0f, 0.5f, 1.0f})
        keys.push_back(RootKey(time, glm::angleAxis(0.5f * std::numbers::pi_v<float> * time, glm::vec3(0.0f, 0.0f, 1.0f)),
                               glm::vec3(0.0f)));
    auto node = std::make_unique<ClipPlayerNode>();
    node->SetClip(MakeRootClip(0, keys));
    auto player = std::make_unique<AnimationGraphPlayer>();
    player->RootNode = std::move(node);
    const uint64 graphId = graphStore.Create(std::move(player));
    ASSERT_NE(graphId, 0u);

    // Two bones without parents, at rest at the identity. No runtime: the system writes no palette.
    auto& skStore = Engine::Renderer::SkeletonStore::Instance();
    const uint32 skelId = skStore.CreateSkeleton(2);
    auto* skel = skStore.Get(skelId);
    ASSERT_NE(skel, nullptr);
    skel->Parent = {-1, -1};
    skel->RestTranslation.assign(6, 0.0f);
    skel->RestRotation = {0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
    skel->RestScale.assign(6, 1.0f);

    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphId;
    animator.rootMotionLocal = true;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    world.AddComponentImmediate(e, Components::Transform{});
    world.AddComponentImmediate(e, Components::AnimatorRef{});
    Components::SkeletonRef sref{};
    sref.skeletonId = skelId;
    world.AddComponentImmediate(e, sref);

    Engine::Renderer::AnimationGraphSystem system(nullptr);
    for (int update = 0; update < 3; ++update)
        system.Update(world, 0.125f);
    EXPECT_EQ(FacingAngle(world.GetComponent<Components::Transform>(e)->GetRotation()), 0.0f)
        << "a turn about the root's own Z turned the entity";

    const glm::quat parentTurn = glm::angleAxis(-0.5f * std::numbers::pi_v<float>, glm::vec3(1.0f, 0.0f, 0.0f));
    skel->Parent = {1, -1};
    skel->RestRotation = {0.0f, 0.0f, 0.0f, 1.0f, parentTurn.x, parentTurn.y, parentTurn.z, parentTurn.w};
    skStore.SkeletonWritten(skelId);
    for (int update = 0; update < 2; ++update)
        system.Update(world, 0.125f);
    EXPECT_NEAR(FacingAngle(world.GetComponent<Components::Transform>(e)->GetRotation()),
                0.125f * std::numbers::pi_v<float>, 1e-4f)
        << "the rest of the skeleton before its write is still in use";

    graphStore.ClearForTest();
}

// A looping clip of one second from a Blender file: the root (bone 0) keeps its rest turn, a quarter turn over X, and
// goes 1 m along +Z; the hips (bone 1) stay 0.92 m from the root along the root's own Z, which is up at rest.
static std::unique_ptr<GameEngine::Animation::ClipPlayerNode> TurnedRootWalkNode()
{
    const float32 half = std::sqrt(0.5f);
    AnimKeyframe start{};
    start.rotation[0] = -half;
    start.rotation[3] = half;
    start.scale[0] = start.scale[1] = start.scale[2] = 1.0f;
    AnimKeyframe end = start;
    end.time = 1.0f;
    end.translation[2] = 1.0f;
    AnimChannel travel{};
    travel.boneIndex = 0;
    travel.path = AnimPath::Translation;
    travel.keys = {start, end};
    AnimChannel turn = travel;
    turn.path = AnimPath::Rotation;
    AnimKeyframe hipsStart{};
    hipsStart.translation[2] = 0.92f;
    hipsStart.rotation[3] = 1.0f;
    AnimKeyframe hipsEnd = hipsStart;
    hipsEnd.time = 1.0f;
    AnimChannel hips{};
    hips.boneIndex = 1;
    hips.path = AnimPath::Translation;
    hips.keys = {hipsStart, hipsEnd};
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic://TurnedRootWalk"));
    clip->SetChannelsAndDurationForTest(std::vector<AnimChannel>{travel, turn, hips}, end.time);
    auto node = std::make_unique<GameEngine::Animation::ClipPlayerNode>();
    node->SetClip(clip);
    node->SetLooping(true);
    return node;
}

// A root that rests a quarter turn over X keeps that turn under root motion, so the hips stay 0.92 m up, and the
// entity walks forward on the ground: also over the end of a lap.
TEST(AnimationGraphHost, RootMotionOfATurnedRootStandsAndWalksOnTheGround)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();
    auto player = std::make_unique<AnimationGraphPlayer>();
    player->RootNode = TurnedRootWalkNode();
    const uint64 graphId = graphStore.Create(std::move(player));
    ASSERT_NE(graphId, 0u);

    auto& skStore = Engine::Renderer::SkeletonStore::Instance();
    const uint32 skelId = skStore.CreateSkeleton(2);
    auto* skel = skStore.Get(skelId);
    ASSERT_NE(skel, nullptr);
    const float32 half = std::sqrt(0.5f);
    skel->Parent = {-1, 0};
    skel->RestTranslation = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.92f};
    skel->RestRotation = {-half, 0.0f, 0.0f, half, 0.0f, 0.0f, 0.0f, 1.0f};
    skel->RestScale = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
    FillIdentityInverseBind(skel);
    const uint32 runtimeId = skStore.CreateRuntime(skelId);

    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphId;
    animator.rootMotionLocal = true;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    world.AddComponentImmediate(e, Components::Transform{});
    world.AddComponentImmediate(e, Components::AnimatorRef{});
    Components::SkeletonRef sref{};
    sref.skeletonId = skelId;
    sref.runtimeId = runtimeId;
    world.AddComponentImmediate(e, sref);

    // The first update gives no travel; the next five go 1.25 s into the clip, over the end of the first lap.
    Engine::Renderer::AnimationGraphSystem system(nullptr);
    for (int frame = 0; frame < 6; ++frame)
        system.Update(world, 0.25f);

    const auto* transform = world.GetComponent<Components::Transform>(e);
    ASSERT_NE(transform, nullptr);
    EXPECT_NEAR(transform->GetPosition().Z, 1.25, 1e-3);
    EXPECT_NEAR(transform->GetPosition().Y, 0.0, 1e-6);
    EXPECT_NEAR(transform->GetPosition().X, 0.0, 1e-6);
    const auto* runtime = skStore.GetRuntime(runtimeId);
    ASSERT_NE(runtime, nullptr);
    ASSERT_GE(runtime->CompactSkinMatrices.size(), 32u);
    const float* hips = &runtime->CompactSkinMatrices[16];
    EXPECT_NEAR(hips[12], 0.0f, 1e-4f);
    EXPECT_NEAR(hips[13], 0.92f, 1e-4f);
    EXPECT_NEAR(hips[14], 0.0f, 1e-4f);

    graphStore.ClearForTest();
}

// A looping clip whose root goes along X from `startX` by `meters` in each lap of one second.
static std::unique_ptr<GameEngine::Animation::ClipPlayerNode> TravelLoopNode(float32 meters, float32 startX = 0.0f)
{
    AnimKeyframe start{};
    start.translation[0] = startX;
    AnimKeyframe end{};
    end.time = 1.0f;
    end.translation[0] = startX + meters;
    AnimChannel root{};
    root.boneIndex = 0;
    root.path = AnimPath::Translation;
    root.keys = {start, end};
    auto clip = MakeShared<AnimationClip>(GUID::Generate(), std::filesystem::path("Synthetic://TravelLoop"));
    clip->SetChannelsAndDurationForTest(std::vector<AnimChannel>{root}, end.time);
    auto node = std::make_unique<GameEngine::Animation::ClipPlayerNode>();
    node->SetClip(clip);
    node->SetLooping(true);
    return node;
}

// The X of an entity after `frames` frames that the root motion of a graph rooted at `root` moves. The first update
// gives no travel, so it is not one of the frames.
static float64 RootMotionTravelX(std::unique_ptr<GameEngine::Animation::AnimGraphNode> root, int frames,
                                 float32 frameSeconds)
{
    GameEngine::Animation::AnimationGraphStore::Instance().ClearForTest();
    ECS::World world;
    const ECS::EntityHandle entity = AddPausedGraphCharacter(world, std::move(root)).Entity;
    world.AddComponentImmediate(entity, Components::Transform{});
    auto* animator = world.GetComponentForWrite<Components::Animator>(entity);
    animator->graphPaused = false;
    animator->rootMotionLocal = true;
    Engine::Renderer::AnimationGraphSystem system(nullptr);
    for (int frame = 0; frame <= frames; ++frame)
        system.Update(world, frameSeconds);
    GameEngine::Animation::AnimationGraphStore::Instance().ClearForTest();
    return world.GetComponent<Components::Transform>(entity)->Position.X;
}

// Root motion moves the entity by the clip's travel in each lap: the root's jump from the end of a lap to the start of
// the next one moves nothing, and a frame that is longer than a lap moves the entity by each lap that ended in it.
TEST(AnimationGraphHost, ALoopingClipMovesTheEntityByItsTravelInEachLap)
{
    constexpr int kLaps = 4;
    for (const float32 lapMeters : {1.4f, 3.0f, 24.0f})
    {
        for (const int framesPerSecond : {20, 144})
        {
            SCOPED_TRACE(::testing::Message() << lapMeters << " m a lap, " << framesPerSecond << " frames per second");
            EXPECT_NEAR(RootMotionTravelX(TravelLoopNode(lapMeters), kLaps * framesPerSecond,
                                          1.0f / static_cast<float32>(framesPerSecond)),
                        kLaps * static_cast<float64>(lapMeters), 1.0e-3);
        }
        EXPECT_NEAR(RootMotionTravelX(TravelLoopNode(lapMeters), 4, 2.25f), 9.0 * lapMeters, 1.0e-3)
            << lapMeters << " m a lap, frames of 2.25 laps";
    }
    EXPECT_EQ(RootMotionTravelX(TravelLoopNode(std::numeric_limits<float32>::quiet_NaN()), 4, 0.25f), 0.0)
        << "a clip key that is not a number";
}

// A blend moves the entity by the travel of its inputs in their shares, and a change of state by the travel of the
// state's clip: the distance between the roots of two clips is not travel.
TEST(AnimationGraphHost, RootMotionKeepsItsSpeedThroughABlendAndAChangeOfState)
{
    using GameEngine::Animation::ParamCompare;
    using GameEngine::Animation::ParamValue;
    using GameEngine::Animation::StateMachineNode;
    using GameEngine::Animation::TransitionCondition;

    constexpr int kFrames = 240;
    constexpr float32 kFrameSeconds = 1.0f / 60.0f;
    constexpr float64 kSeconds = 4.0;
    auto blend = std::make_unique<GameEngine::Animation::Blend2Node>();
    blend->SetInputA(TravelLoopNode(1.4f));
    blend->SetInputB(TravelLoopNode(3.0f));
    blend->SetWeight(0.5f);
    EXPECT_NEAR(RootMotionTravelX(std::move(blend), kFrames, kFrameSeconds), 2.2 * kSeconds, 1.0e-3);

    for (const float32 transitionSeconds : {0.0f, 0.5f})
    {
        // The two states change into each other at once, for as long as the graph runs.
        auto machine = std::make_unique<StateMachineNode>();
        const uint32 first = machine->AddState("First", TravelLoopNode(1.4f));
        const uint32 second = machine->AddState("Second", TravelLoopNode(1.4f, 0.9f));
        const TransitionCondition always = TransitionCondition::Make("Go", ParamCompare::Equals, ParamValue{true});
        machine->AddTransition(first, second, transitionSeconds, {always});
        machine->AddTransition(second, first, transitionSeconds, {always});
        machine->SetParam("Go", ParamValue{true});
        EXPECT_NEAR(RootMotionTravelX(std::move(machine), kFrames, kFrameSeconds), 1.4 * kSeconds, 1.0e-3)
            << "a change of state that takes " << transitionSeconds << " s";
    }
}

// A layer moves the entity by the share that it has of the root bone: none when its mask leaves the root out.
TEST(AnimationGraphHost, RootMotionOfALayerFollowsItsWeightAtTheRoot)
{
    constexpr int kFrames = 240;
    constexpr float32 kFrameSeconds = 1.0f / 60.0f;
    constexpr float64 kSeconds = 4.0;
    const GameEngine::Animation::BoneMask masks[] = {{{1.0f}}, {{0.0f}}};
    for (const GameEngine::Animation::BoneMask& mask : masks)
    {
        const bool withRoot = mask.Weights[0] > 0.0f;
        SCOPED_TRACE(withRoot ? "the mask holds the root" : "the mask leaves the root out");
        auto layered = std::make_unique<GameEngine::Animation::LayeredBlendNode>();
        layered->SetBase(TravelLoopNode(1.4f));
        layered->SetOverlay(TravelLoopNode(3.0f));
        layered->SetBlendWeight(0.5f);
        layered->SetMask(mask);
        EXPECT_NEAR(RootMotionTravelX(std::move(layered), kFrames, kFrameSeconds), (withRoot ? 2.2 : 1.4) * kSeconds, 1.0e-3);

        auto additive = std::make_unique<GameEngine::Animation::AdditiveBlendNode>();
        additive->SetBase(TravelLoopNode(1.4f));
        additive->SetAdditive(TravelLoopNode(3.0f));
        additive->SetWeight(0.5f);
        additive->SetMask(&mask);
        EXPECT_NEAR(RootMotionTravelX(std::move(additive), kFrames, kFrameSeconds), (withRoot ? 2.9 : 1.4) * kSeconds, 1.0e-3);
    }
}

TEST(AnimationGraphHost, RootMotionPausedZerosPoseWithoutStamping)
{
    using GameEngine::Animation::AnimationGraphPlayer;
    using GameEngine::Animation::AnimationGraphStore;
    using GameEngine::Animation::ClipPlayerNode;

    auto& graphStore = AnimationGraphStore::Instance();
    graphStore.ClearForTest();

    auto node = std::make_unique<ClipPlayerNode>();
    node->SetClip(MakeRootTravelClip());
    auto player = std::make_unique<AnimationGraphPlayer>();
    player->RootNode = std::move(node);
    const uint64 graphId = graphStore.Create(std::move(player));
    ASSERT_NE(graphId, 0u);

    auto& skStore = Engine::Renderer::SkeletonStore::Instance();
    const uint32 skelId = skStore.CreateSkeleton(1);
    auto* skel = skStore.Get(skelId);
    ASSERT_NE(skel, nullptr);
    FillIdentityInverseBind(skel);
    const uint32 runtimeId = skStore.CreateRuntime(skelId);

    ECS::World world;
    Components::Animator animator{};
    animator.source = Components::AnimatorPlaybackSource::Graph;
    animator.graphRuntimeId = graphId;
    animator.rootMotionLocal = true;
    animator.graphPaused = true;
    const ECS::EntityHandle e = world.CreateEntity();
    world.AddComponentImmediate(e, animator);
    world.AddComponentImmediate(e, Components::CharacterController{});
    world.AddComponentImmediate(e, Components::Transform{});
    Components::AnimatorRef animRef{};
    world.AddComponentImmediate(e, animRef);
    Components::SkeletonRef sref{};
    sref.skeletonId = skelId;
    sref.runtimeId = runtimeId;
    world.AddComponentImmediate(e, sref);

    Engine::Renderer::AnimationGraphSystem system(nullptr);
    system.Update(world, 0.25f);
    system.Update(world, 0.25f);

    const auto* cc = world.GetComponent<Components::CharacterController>(e);
    ASSERT_NE(cc, nullptr);
    EXPECT_FALSE(cc->hasAnimationDisplacement);
    auto* runtime = skStore.GetRuntime(runtimeId);
    ASSERT_NE(runtime, nullptr);
    ASSERT_GE(runtime->CompactSkinMatrices.size(), 16u);
    EXPECT_NEAR(runtime->CompactSkinMatrices[12], 0.0f, 1e-3f);

    graphStore.ClearForTest();
}

TEST(AnimationGraphCompileFromModel, LooksLikeAuthoringModelDetectsKindAndNodes)
{
    using Engine::Renderer::LooksLikeAuthoringModel;
    EXPECT_TRUE(LooksLikeAuthoringModel(nlohmann::json::parse(R"({"kind":"animation","nodes":[]})")));
    EXPECT_FALSE(LooksLikeAuthoringModel(nlohmann::json{{"rootNode", {{"type", "ClipPlayer"}}}}));
    const nlohmann::json both = {
        {"rootNode", {{"type", "ClipPlayer"}}},
        {"nodes", nlohmann::json::array()}
    };
    EXPECT_FALSE(LooksLikeAuthoringModel(both));
}

TEST(AnimationGraphCompileFromModel, ClipPlayerToOutputPose)
{
    const nlohmann::json doc = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "clip",
          "typeId": "ClipPlayer",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}],
          "parameters": {"speed": 2.0, "looping": false}
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "l0",
          "sourceNodeId": "clip",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");

    auto player = Engine::Renderer::CompileAuthoringModel(doc);
    ASSERT_NE(player, nullptr);
    auto* clip = dynamic_cast<Animation::ClipPlayerNode*>(player->RootNode.get());
    ASSERT_NE(clip, nullptr);
    EXPECT_FLOAT_EQ(clip->GetSpeed(), 2.0f);
    EXPECT_FALSE(clip->GetLooping());
    EXPECT_TRUE(clip->GetClipGuid().IsNull());
}

TEST(AnimationGraphCompileFromModel, ClipPlayerBindsClipGuid)
{
    const nlohmann::json doc = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "clip",
          "typeId": "ClipPlayer",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}],
          "parameters": {"clipGuid": "01234567-89ab-cdef-0123-456789abcdef"}
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "l0",
          "sourceNodeId": "clip",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");

    auto player = Engine::Renderer::CompileAuthoringModel(doc);
    ASSERT_NE(player, nullptr);
    auto* clip = dynamic_cast<Animation::ClipPlayerNode*>(player->RootNode.get());
    ASSERT_NE(clip, nullptr);
    EXPECT_EQ(clip->GetClipGuid(), GUID("01234567-89ab-cdef-0123-456789abcdef"));
}

TEST(AnimationGraphCompileFromModel, ClipPlayerInvalidClipGuidIsNull)
{
    const nlohmann::json doc = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "clip",
          "typeId": "ClipPlayer",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}],
          "parameters": {"clipGuid": "not-a-guid"}
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "l0",
          "sourceNodeId": "clip",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");

    auto player = Engine::Renderer::CompileAuthoringModel(doc);
    ASSERT_NE(player, nullptr);
    auto* clip = dynamic_cast<Animation::ClipPlayerNode*>(player->RootNode.get());
    ASSERT_NE(clip, nullptr);
    EXPECT_TRUE(clip->GetClipGuid().IsNull());
}

TEST(AnimationGraphCompileFromModel, Blend2OfTwoClipPlayers)
{
    const nlohmann::json doc = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "clipA",
          "typeId": "ClipPlayer",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}]
        },
        {
          "id": "clipB",
          "typeId": "ClipPlayer",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}]
        },
        {
          "id": "blend",
          "typeId": "Blend2",
          "pins": [
            {"id": "a", "direction": "in", "dataType": "pose"},
            {"id": "b", "direction": "in", "dataType": "pose"},
            {"id": "poseOut", "direction": "out", "dataType": "pose"}
          ],
          "parameters": {"weight": 0.25}
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "la",
          "sourceNodeId": "clipA",
          "sourcePinId": "poseOut",
          "targetNodeId": "blend",
          "targetPinId": "a"
        },
        {
          "id": "lb",
          "sourceNodeId": "clipB",
          "sourcePinId": "poseOut",
          "targetNodeId": "blend",
          "targetPinId": "b"
        },
        {
          "id": "lo",
          "sourceNodeId": "blend",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");

    auto player = Engine::Renderer::CompileAuthoringModel(doc);
    ASSERT_NE(player, nullptr);
    auto* blend = dynamic_cast<Animation::Blend2Node*>(player->RootNode.get());
    ASSERT_NE(blend, nullptr);
    EXPECT_FLOAT_EQ(blend->GetWeight(), 0.25f);
    EXPECT_NE(dynamic_cast<const Animation::ClipPlayerNode*>(blend->GetInputA()), nullptr);
    EXPECT_NE(dynamic_cast<const Animation::ClipPlayerNode*>(blend->GetInputB()), nullptr);
}

TEST(AnimationGraphCompileFromModel, OutputPoseCountMustBeOne)
{
    const nlohmann::json zero = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "clip",
          "typeId": "ClipPlayer",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}]
        }
      ],
      "links": []
    })JSON");
    EXPECT_EQ(Engine::Renderer::CompileAuthoringModel(zero), nullptr);

    const nlohmann::json two = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "outA",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        },
        {
          "id": "outB",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": []
    })JSON");
    EXPECT_EQ(Engine::Renderer::CompileAuthoringModel(two), nullptr);
}

TEST(AnimationGraphCompileFromModel, BlendSpace1DTwoSamplesToOutputPose)
{
    const nlohmann::json doc = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "bs",
          "typeId": "BlendSpace1D",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}],
          "parameters": {"parameter": "Speed"},
          "extensions": {
            "blendSpace1D": {
              "samples": [
                {"position": 0.0, "label": "idle"},
                {"position": 1.5, "label": "run"}
              ]
            }
          }
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "l0",
          "sourceNodeId": "bs",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");

    auto player = Engine::Renderer::CompileAuthoringModel(doc);
    ASSERT_NE(player, nullptr);
    auto* blend = dynamic_cast<Animation::BlendSpace1DNode*>(player->RootNode.get());
    ASSERT_NE(blend, nullptr);
    EXPECT_EQ(blend->GetParameterName(), "Speed");
    ASSERT_EQ(blend->GetSamples().size(), 2u);
    EXPECT_FLOAT_EQ(blend->GetSamples()[0].Position, 0.0f);
    EXPECT_FLOAT_EQ(blend->GetSamples()[1].Position, 1.5f);
    EXPECT_NE(dynamic_cast<const Animation::ClipPlayerNode*>(blend->GetSamples()[0].Node.get()),
              nullptr);
    EXPECT_NE(dynamic_cast<const Animation::ClipPlayerNode*>(blend->GetSamples()[1].Node.get()),
              nullptr);
    auto* idle = dynamic_cast<const Animation::ClipPlayerNode*>(blend->GetSamples()[0].Node.get());
    auto* run = dynamic_cast<const Animation::ClipPlayerNode*>(blend->GetSamples()[1].Node.get());
    ASSERT_NE(idle, nullptr);
    ASSERT_NE(run, nullptr);
    EXPECT_TRUE(idle->GetClipGuid().IsNull());
    EXPECT_TRUE(run->GetClipGuid().IsNull());
}

TEST(AnimationGraphCompileFromModel, BlendSpace1DSamplesBindClipGuid)
{
    const nlohmann::json doc = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "bs",
          "typeId": "BlendSpace1D",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}],
          "parameters": {"parameter": "Speed"},
          "extensions": {
            "blendSpace1D": {
              "samples": [
                {"position": 0.0, "label": "idle", "clipGuid": "01234567-89ab-cdef-0123-456789abcdef"},
                {"position": 1.5, "label": "run", "clipGuid": "fedcba98-7654-3210-fedc-ba9876543210"}
              ]
            }
          }
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "l0",
          "sourceNodeId": "bs",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");

    auto player = Engine::Renderer::CompileAuthoringModel(doc);
    ASSERT_NE(player, nullptr);
    auto* blend = dynamic_cast<Animation::BlendSpace1DNode*>(player->RootNode.get());
    ASSERT_NE(blend, nullptr);
    ASSERT_EQ(blend->GetSamples().size(), 2u);
    auto* idle = dynamic_cast<const Animation::ClipPlayerNode*>(blend->GetSamples()[0].Node.get());
    auto* run = dynamic_cast<const Animation::ClipPlayerNode*>(blend->GetSamples()[1].Node.get());
    ASSERT_NE(idle, nullptr);
    ASSERT_NE(run, nullptr);
    EXPECT_EQ(idle->GetClipGuid(), GUID("01234567-89ab-cdef-0123-456789abcdef"));
    EXPECT_EQ(run->GetClipGuid(), GUID("fedcba98-7654-3210-fedc-ba9876543210"));
}

TEST(AnimationGraphCompileFromModel, BlendSpace1DInvalidSampleClipGuidIsNull)
{
    const nlohmann::json doc = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "bs",
          "typeId": "BlendSpace1D",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}],
          "extensions": {
            "blendSpace1D": {
              "samples": [
                {"position": 0.0, "clipGuid": "not-a-guid"}
              ]
            }
          }
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "l0",
          "sourceNodeId": "bs",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");

    auto player = Engine::Renderer::CompileAuthoringModel(doc);
    ASSERT_NE(player, nullptr);
    auto* blend = dynamic_cast<Animation::BlendSpace1DNode*>(player->RootNode.get());
    ASSERT_NE(blend, nullptr);
    ASSERT_EQ(blend->GetSamples().size(), 1u);
    auto* clip = dynamic_cast<const Animation::ClipPlayerNode*>(blend->GetSamples()[0].Node.get());
    ASSERT_NE(clip, nullptr);
    EXPECT_TRUE(clip->GetClipGuid().IsNull());
}

TEST(AnimationGraphCompileFromModel, StateMachineEntryToIdleState)
{
    const nlohmann::json idlePose = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "clip",
          "typeId": "ClipPlayer",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}]
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "l0",
          "sourceNodeId": "clip",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");

    const nlohmann::json smSubgraph = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({
             {
                 {"id", "entry"},
                 {"typeId", "Entry"},
                 {"pins", nlohmann::json::array({
                      {{"id", "out"}, {"direction", "out"}, {"dataType", "transition"}}
                  })}
             },
             {
                 {"id", "idle"},
                 {"typeId", "State"},
                 {"parameters", {{"title", "Idle"}}},
                 {"pins", nlohmann::json::array({
                      {{"id", "in"}, {"direction", "in"}, {"dataType", "transition"}},
                      {{"id", "out"}, {"direction", "out"}, {"dataType", "transition"}}
                  })},
                 {"extensions", {{"subgraph", idlePose.dump()}}}
             }
         })},
        {"links", nlohmann::json::array({
             {
                 {"id", "e0"},
                 {"sourceNodeId", "entry"},
                 {"sourcePinId", "out"},
                 {"targetNodeId", "idle"},
                 {"targetPinId", "in"}
             }
         })}
    };

    const nlohmann::json doc = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({
             {
                 {"id", "sm"},
                 {"typeId", "StateMachine"},
                 {"pins", nlohmann::json::array({
                      {{"id", "poseOut"}, {"direction", "out"}, {"dataType", "pose"}}
                  })},
                 {"extensions", {{"subgraph", smSubgraph.dump()}}}
             },
             {
                 {"id", "out"},
                 {"typeId", "OutputPose"},
                 {"pins", nlohmann::json::array({
                      {{"id", "pose"}, {"direction", "in"}, {"dataType", "pose"}}
                  })}
             }
         })},
        {"links", nlohmann::json::array({
             {
                 {"id", "l0"},
                 {"sourceNodeId", "sm"},
                 {"sourcePinId", "poseOut"},
                 {"targetNodeId", "out"},
                 {"targetPinId", "pose"}
             }
         })}
    };

    auto player = Engine::Renderer::CompileAuthoringModel(doc);
    ASSERT_NE(player, nullptr);
    auto* sm = dynamic_cast<Animation::StateMachineNode*>(player->RootNode.get());
    ASSERT_NE(sm, nullptr);
    ASSERT_EQ(sm->GetStates().size(), 1u);
    EXPECT_EQ(sm->GetStates()[0].Name, "Idle");
    EXPECT_NE(dynamic_cast<const Animation::ClipPlayerNode*>(sm->GetStates()[0].Node.get()),
              nullptr);
    EXPECT_EQ(sm->GetActiveStateIndex(), 0u);
    EXPECT_TRUE(sm->GetStates()[0].Transitions.empty());
}

TEST(AnimationGraphCompileFromModel, StateMachineTransitionCompilesConditions)
{
    const nlohmann::json pose = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "clip",
          "typeId": "ClipPlayer",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}]
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "l0",
          "sourceNodeId": "clip",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");

    const nlohmann::json smSubgraph = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({
             {
                 {"id", "entry"},
                 {"typeId", "Entry"},
                 {"pins", nlohmann::json::array({
                      {{"id", "out"}, {"direction", "out"}, {"dataType", "transition"}}
                  })}
             },
             {
                 {"id", "idle"},
                 {"typeId", "State"},
                 {"parameters", {{"title", "Idle"}}},
                 {"pins", nlohmann::json::array({
                      {{"id", "in"}, {"direction", "in"}, {"dataType", "transition"}},
                      {{"id", "out"}, {"direction", "out"}, {"dataType", "transition"}}
                  })},
                 {"extensions", {{"subgraph", pose.dump()}}}
             },
             {
                 {"id", "walk"},
                 {"typeId", "State"},
                 {"parameters", {{"title", "Walk"}}},
                 {"pins", nlohmann::json::array({
                      {{"id", "in"}, {"direction", "in"}, {"dataType", "transition"}},
                      {{"id", "out"}, {"direction", "out"}, {"dataType", "transition"}}
                  })},
                 {"extensions", {{"subgraph", pose.dump()}}}
             }
         })},
        {"links", nlohmann::json::array({
             {
                 {"id", "e0"},
                 {"sourceNodeId", "entry"},
                 {"sourcePinId", "out"},
                 {"targetNodeId", "idle"},
                 {"targetPinId", "in"}
             },
             {
                 {"id", "t0"},
                 {"sourceNodeId", "idle"},
                 {"sourcePinId", "out"},
                 {"targetNodeId", "walk"},
                 {"targetPinId", "in"},
                 {"duration", 0.15},
                 {"conditions", nlohmann::json::array({
                      {{"param", "Speed"}, {"op", "greaterThan"}, {"value", 0.5}}
                  })}
             }
         })}
    };

    const nlohmann::json doc = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({
             {
                 {"id", "sm"},
                 {"typeId", "StateMachine"},
                 {"pins", nlohmann::json::array({
                      {{"id", "poseOut"}, {"direction", "out"}, {"dataType", "pose"}}
                  })},
                 {"extensions", {{"subgraph", smSubgraph.dump()}}}
             },
             {
                 {"id", "out"},
                 {"typeId", "OutputPose"},
                 {"pins", nlohmann::json::array({
                      {{"id", "pose"}, {"direction", "in"}, {"dataType", "pose"}}
                  })}
             }
         })},
        {"links", nlohmann::json::array({
             {
                 {"id", "l0"},
                 {"sourceNodeId", "sm"},
                 {"sourcePinId", "poseOut"},
                 {"targetNodeId", "out"},
                 {"targetPinId", "pose"}
             }
         })}
    };

    auto player = Engine::Renderer::CompileAuthoringModel(doc);
    ASSERT_NE(player, nullptr);
    auto* sm = dynamic_cast<Animation::StateMachineNode*>(player->RootNode.get());
    ASSERT_NE(sm, nullptr);
    ASSERT_EQ(sm->GetStates().size(), 2u);
    ASSERT_EQ(sm->GetStates()[0].Transitions.size(), 1u);
    EXPECT_TRUE(sm->GetStates()[1].Transitions.empty());
    const auto& tr = sm->GetStates()[0].Transitions[0];
    EXPECT_EQ(tr.TargetStateIndex, 1u);
    EXPECT_FLOAT_EQ(tr.Duration, 0.15f);
    ASSERT_EQ(tr.Conditions.size(), 1u);
    EXPECT_EQ(tr.Conditions[0].ParamName, "Speed");
    EXPECT_EQ(tr.Conditions[0].Op, Animation::ParamCompare::Greater);
    ASSERT_TRUE(std::holds_alternative<float>(tr.Conditions[0].Expected));
    EXPECT_FLOAT_EQ(std::get<float>(tr.Conditions[0].Expected), 0.5f);
}

TEST(AnimationGraphCompileFromModel, StateMachineUnconditionedLinkIsSkipped)
{
    const nlohmann::json pose = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "clip",
          "typeId": "ClipPlayer",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}]
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "l0",
          "sourceNodeId": "clip",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");

    auto makeState = [&](const char* id, const char* title)
    {
        return nlohmann::json{
            {"id", id},
            {"typeId", "State"},
            {"parameters", {{"title", title}}},
            {"pins", nlohmann::json::array({
                 {{"id", "in"}, {"direction", "in"}, {"dataType", "transition"}},
                 {{"id", "out"}, {"direction", "out"}, {"dataType", "transition"}}
             })},
            {"extensions", {{"subgraph", pose.dump()}}}};
    };

    const nlohmann::json smSubgraph = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({makeState("idle", "Idle"), makeState("walk", "Walk")})},
        {"links", nlohmann::json::array({
             {
                 {"id", "t0"},
                 {"sourceNodeId", "idle"},
                 {"sourcePinId", "out"},
                 {"targetNodeId", "walk"},
                 {"targetPinId", "in"}
             }
         })}
    };

    const nlohmann::json doc = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({
             {
                 {"id", "sm"},
                 {"typeId", "StateMachine"},
                 {"pins", nlohmann::json::array({
                      {{"id", "poseOut"}, {"direction", "out"}, {"dataType", "pose"}}
                  })},
                 {"extensions", {{"subgraph", smSubgraph.dump()}}}
             },
             {
                 {"id", "out"},
                 {"typeId", "OutputPose"},
                 {"pins", nlohmann::json::array({
                      {{"id", "pose"}, {"direction", "in"}, {"dataType", "pose"}}
                  })}
             }
         })},
        {"links", nlohmann::json::array({
             {
                 {"id", "l0"},
                 {"sourceNodeId", "sm"},
                 {"sourcePinId", "poseOut"},
                 {"targetNodeId", "out"},
                 {"targetPinId", "pose"}
             }
         })}
    };

    auto player = Engine::Renderer::CompileAuthoringModel(doc);
    ASSERT_NE(player, nullptr);
    auto* sm = dynamic_cast<Animation::StateMachineNode*>(player->RootNode.get());
    ASSERT_NE(sm, nullptr);
    ASSERT_EQ(sm->GetStates().size(), 2u);
    EXPECT_TRUE(sm->GetStates()[0].Transitions.empty());
}

TEST(AnimationGraphCompileFromModel, StateMachineEmptyConditionsListIsSkipped)
{
    const nlohmann::json pose = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "clip",
          "typeId": "ClipPlayer",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}]
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "l0",
          "sourceNodeId": "clip",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");

    auto makeState = [&](const char* id, const char* title)
    {
        return nlohmann::json{
            {"id", id},
            {"typeId", "State"},
            {"parameters", {{"title", title}}},
            {"pins", nlohmann::json::array({
                 {{"id", "in"}, {"direction", "in"}, {"dataType", "transition"}},
                 {{"id", "out"}, {"direction", "out"}, {"dataType", "transition"}}
             })},
            {"extensions", {{"subgraph", pose.dump()}}}};
    };

    const nlohmann::json smSubgraph = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({makeState("idle", "Idle"), makeState("walk", "Walk")})},
        {"links", nlohmann::json::array({
             {
                 {"id", "t0"},
                 {"sourceNodeId", "idle"},
                 {"sourcePinId", "out"},
                 {"targetNodeId", "walk"},
                 {"targetPinId", "in"},
                 {"conditions", nlohmann::json::array()}
             }
         })}
    };

    const nlohmann::json doc = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({
             {
                 {"id", "sm"},
                 {"typeId", "StateMachine"},
                 {"pins", nlohmann::json::array({
                      {{"id", "poseOut"}, {"direction", "out"}, {"dataType", "pose"}}
                  })},
                 {"extensions", {{"subgraph", smSubgraph.dump()}}}
             },
             {
                 {"id", "out"},
                 {"typeId", "OutputPose"},
                 {"pins", nlohmann::json::array({
                      {{"id", "pose"}, {"direction", "in"}, {"dataType", "pose"}}
                  })}
             }
         })},
        {"links", nlohmann::json::array({
             {
                 {"id", "l0"},
                 {"sourceNodeId", "sm"},
                 {"sourcePinId", "poseOut"},
                 {"targetNodeId", "out"},
                 {"targetPinId", "pose"}
             }
         })}
    };

    auto player = Engine::Renderer::CompileAuthoringModel(doc);
    ASSERT_NE(player, nullptr);
    auto* sm = dynamic_cast<Animation::StateMachineNode*>(player->RootNode.get());
    ASSERT_NE(sm, nullptr);
    ASSERT_EQ(sm->GetStates().size(), 2u);
    EXPECT_TRUE(sm->GetStates()[0].Transitions.empty());
}

TEST(AnimationGraphCompileFromModel, StateMachineHugeDurationFailsClosed)
{
    const nlohmann::json pose = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "clip",
          "typeId": "ClipPlayer",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}]
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "l0",
          "sourceNodeId": "clip",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");

    auto makeState = [&](const char* id, const char* title)
    {
        return nlohmann::json{
            {"id", id},
            {"typeId", "State"},
            {"parameters", {{"title", title}}},
            {"pins", nlohmann::json::array({
                 {{"id", "in"}, {"direction", "in"}, {"dataType", "transition"}},
                 {{"id", "out"}, {"direction", "out"}, {"dataType", "transition"}}
             })},
            {"extensions", {{"subgraph", pose.dump()}}}};
    };

    const nlohmann::json smSubgraph = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({makeState("idle", "Idle"), makeState("walk", "Walk")})},
        {"links", nlohmann::json::array({
             {
                 {"id", "t0"},
                 {"sourceNodeId", "idle"},
                 {"sourcePinId", "out"},
                 {"targetNodeId", "walk"},
                 {"targetPinId", "in"},
                 {"duration", 1e40},
                 {"conditions", nlohmann::json::array({
                      {{"param", "Speed"}, {"op", "greaterThan"}, {"value", 0.5}}
                  })}
             }
         })}
    };

    const nlohmann::json doc = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({
             {
                 {"id", "sm"},
                 {"typeId", "StateMachine"},
                 {"pins", nlohmann::json::array({
                      {{"id", "poseOut"}, {"direction", "out"}, {"dataType", "pose"}}
                  })},
                 {"extensions", {{"subgraph", smSubgraph.dump()}}}
             },
             {
                 {"id", "out"},
                 {"typeId", "OutputPose"},
                 {"pins", nlohmann::json::array({
                      {{"id", "pose"}, {"direction", "in"}, {"dataType", "pose"}}
                  })}
             }
         })},
        {"links", nlohmann::json::array({
             {
                 {"id", "l0"},
                 {"sourceNodeId", "sm"},
                 {"sourcePinId", "poseOut"},
                 {"targetNodeId", "out"},
                 {"targetPinId", "pose"}
             }
         })}
    };

    EXPECT_EQ(Engine::Renderer::CompileAuthoringModel(doc), nullptr);
}

TEST(AnimationGraphCompileFromModel, StateMachineHugeConditionValueFailsClosed)
{
    const nlohmann::json pose = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "clip",
          "typeId": "ClipPlayer",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}]
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "l0",
          "sourceNodeId": "clip",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");

    auto makeState = [&](const char* id, const char* title)
    {
        return nlohmann::json{
            {"id", id},
            {"typeId", "State"},
            {"parameters", {{"title", title}}},
            {"pins", nlohmann::json::array({
                 {{"id", "in"}, {"direction", "in"}, {"dataType", "transition"}},
                 {{"id", "out"}, {"direction", "out"}, {"dataType", "transition"}}
             })},
            {"extensions", {{"subgraph", pose.dump()}}}};
    };

    const nlohmann::json smSubgraph = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({makeState("idle", "Idle"), makeState("walk", "Walk")})},
        {"links", nlohmann::json::array({
             {
                 {"id", "t0"},
                 {"sourceNodeId", "idle"},
                 {"sourcePinId", "out"},
                 {"targetNodeId", "walk"},
                 {"targetPinId", "in"},
                 {"conditions", nlohmann::json::array({
                      {{"param", "Speed"}, {"op", "greaterThan"}, {"value", 1e40}}
                  })}
             }
         })}
    };

    const nlohmann::json doc = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({
             {
                 {"id", "sm"},
                 {"typeId", "StateMachine"},
                 {"pins", nlohmann::json::array({
                      {{"id", "poseOut"}, {"direction", "out"}, {"dataType", "pose"}}
                  })},
                 {"extensions", {{"subgraph", smSubgraph.dump()}}}
             },
             {
                 {"id", "out"},
                 {"typeId", "OutputPose"},
                 {"pins", nlohmann::json::array({
                      {{"id", "pose"}, {"direction", "in"}, {"dataType", "pose"}}
                  })}
             }
         })},
        {"links", nlohmann::json::array({
             {
                 {"id", "l0"},
                 {"sourceNodeId", "sm"},
                 {"sourcePinId", "poseOut"},
                 {"targetNodeId", "out"},
                 {"targetPinId", "pose"}
             }
         })}
    };

    EXPECT_EQ(Engine::Renderer::CompileAuthoringModel(doc), nullptr);
}

TEST(AnimationGraphCompileFromModel, StateMachineInvalidConditionsFailClosed)
{
    const nlohmann::json pose = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "clip",
          "typeId": "ClipPlayer",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}]
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "l0",
          "sourceNodeId": "clip",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");

    auto makeState = [&](const char* id, const char* title)
    {
        return nlohmann::json{
            {"id", id},
            {"typeId", "State"},
            {"parameters", {{"title", title}}},
            {"pins", nlohmann::json::array({
                 {{"id", "in"}, {"direction", "in"}, {"dataType", "transition"}},
                 {{"id", "out"}, {"direction", "out"}, {"dataType", "transition"}}
             })},
            {"extensions", {{"subgraph", pose.dump()}}}};
    };

    const nlohmann::json smSubgraph = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({makeState("idle", "Idle"), makeState("walk", "Walk")})},
        {"links", nlohmann::json::array({
             {
                 {"id", "t0"},
                 {"sourceNodeId", "idle"},
                 {"sourcePinId", "out"},
                 {"targetNodeId", "walk"},
                 {"targetPinId", "in"},
                 {"conditions", "not-a-list"}
             }
         })}
    };

    const nlohmann::json doc = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({
             {
                 {"id", "sm"},
                 {"typeId", "StateMachine"},
                 {"pins", nlohmann::json::array({
                      {{"id", "poseOut"}, {"direction", "out"}, {"dataType", "pose"}}
                  })},
                 {"extensions", {{"subgraph", smSubgraph.dump()}}}
             },
             {
                 {"id", "out"},
                 {"typeId", "OutputPose"},
                 {"pins", nlohmann::json::array({
                      {{"id", "pose"}, {"direction", "in"}, {"dataType", "pose"}}
                  })}
             }
         })},
        {"links", nlohmann::json::array({
             {
                 {"id", "l0"},
                 {"sourceNodeId", "sm"},
                 {"sourcePinId", "poseOut"},
                 {"targetNodeId", "out"},
                 {"targetPinId", "pose"}
             }
         })}
    };

    EXPECT_EQ(Engine::Renderer::CompileAuthoringModel(doc), nullptr);
}

TEST(AnimationGraphCompileFromModel, MissingStateMachineSubgraphFailsClosed)
{
    const nlohmann::json doc = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "sm",
          "typeId": "StateMachine",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}]
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "l0",
          "sourceNodeId": "sm",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");
    EXPECT_EQ(Engine::Renderer::CompileAuthoringModel(doc), nullptr);
}

TEST(AnimationGraphCompileFromModel, InvalidStateMachineSubgraphFailsClosed)
{
    const nlohmann::json doc = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "sm",
          "typeId": "StateMachine",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}],
          "extensions": {"subgraph": "{not-json"}
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "l0",
          "sourceNodeId": "sm",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");
    EXPECT_EQ(Engine::Renderer::CompileAuthoringModel(doc), nullptr);
}

TEST(AnimationGraphCompileFromModel, InvalidStatePoseSubgraphFailsClosed)
{
    const nlohmann::json smSubgraph = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({
             {
                 {"id", "entry"},
                 {"typeId", "Entry"},
                 {"pins", nlohmann::json::array({
                      {{"id", "out"}, {"direction", "out"}, {"dataType", "transition"}}
                  })}
             },
             {
                 {"id", "idle"},
                 {"typeId", "State"},
                 {"parameters", {{"title", "Idle"}}},
                 {"pins", nlohmann::json::array({
                      {{"id", "in"}, {"direction", "in"}, {"dataType", "transition"}},
                      {{"id", "out"}, {"direction", "out"}, {"dataType", "transition"}}
                  })},
                 {"extensions", {{"subgraph", "{not-json"}}}
             }
         })},
        {"links", nlohmann::json::array({
             {
                 {"id", "e0"},
                 {"sourceNodeId", "entry"},
                 {"sourcePinId", "out"},
                 {"targetNodeId", "idle"},
                 {"targetPinId", "in"}
             }
         })}
    };
    const nlohmann::json doc = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({
             {
                 {"id", "sm"},
                 {"typeId", "StateMachine"},
                 {"pins", nlohmann::json::array({
                      {{"id", "poseOut"}, {"direction", "out"}, {"dataType", "pose"}}
                  })},
                 {"extensions", {{"subgraph", smSubgraph.dump()}}}
             },
             {
                 {"id", "out"},
                 {"typeId", "OutputPose"},
                 {"pins", nlohmann::json::array({
                      {{"id", "pose"}, {"direction", "in"}, {"dataType", "pose"}}
                  })}
             }
         })},
        {"links", nlohmann::json::array({
             {
                 {"id", "l0"},
                 {"sourceNodeId", "sm"},
                 {"sourcePinId", "poseOut"},
                 {"targetNodeId", "out"},
                 {"targetPinId", "pose"}
             }
         })}
    };
    EXPECT_EQ(Engine::Renderer::CompileAuthoringModel(doc), nullptr);
}

TEST(AnimationGraphCompileFromModel, StatePoseTwoOutputPoseFailsClosed)
{
    const nlohmann::json idlePose = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({
             {
                 {"id", "clip"},
                 {"typeId", "ClipPlayer"},
                 {"pins", nlohmann::json::array({
                      {{"id", "poseOut"}, {"direction", "out"}, {"dataType", "pose"}}
                  })}
             },
             {
                 {"id", "outA"},
                 {"typeId", "OutputPose"},
                 {"pins", nlohmann::json::array({
                      {{"id", "pose"}, {"direction", "in"}, {"dataType", "pose"}}
                  })}
             },
             {
                 {"id", "outB"},
                 {"typeId", "OutputPose"},
                 {"pins", nlohmann::json::array({
                      {{"id", "pose"}, {"direction", "in"}, {"dataType", "pose"}}
                  })}
             }
         })},
        {"links", nlohmann::json::array({
             {
                 {"id", "c0"},
                 {"sourceNodeId", "clip"},
                 {"sourcePinId", "poseOut"},
                 {"targetNodeId", "outA"},
                 {"targetPinId", "pose"}
             }
         })}
    };
    const nlohmann::json smSubgraph = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({
             {
                 {"id", "idle"},
                 {"typeId", "State"},
                 {"parameters", {{"title", "Idle"}}},
                 {"pins", nlohmann::json::array({
                      {{"id", "in"}, {"direction", "in"}, {"dataType", "transition"}},
                      {{"id", "out"}, {"direction", "out"}, {"dataType", "transition"}}
                  })},
                 {"extensions", {{"subgraph", idlePose.dump()}}}
             }
         })}
    };
    const nlohmann::json doc = {
        {"kind", "animation"},
        {"nodes", nlohmann::json::array({
             {
                 {"id", "sm"},
                 {"typeId", "StateMachine"},
                 {"pins", nlohmann::json::array({
                      {{"id", "poseOut"}, {"direction", "out"}, {"dataType", "pose"}}
                  })},
                 {"extensions", {{"subgraph", smSubgraph.dump()}}}
             },
             {
                 {"id", "out"},
                 {"typeId", "OutputPose"},
                 {"pins", nlohmann::json::array({
                      {{"id", "pose"}, {"direction", "in"}, {"dataType", "pose"}}
                  })}
             }
         })},
        {"links", nlohmann::json::array({
             {
                 {"id", "l0"},
                 {"sourceNodeId", "sm"},
                 {"sourcePinId", "poseOut"},
                 {"targetNodeId", "out"},
                 {"targetPinId", "pose"}
             }
         })}
    };
    EXPECT_EQ(Engine::Renderer::CompileAuthoringModel(doc), nullptr);
}

TEST(AnimationGraphCompileFromModel, BlendSpace2DTwoSamplesToOutputPose)
{
    const nlohmann::json doc = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "bs",
          "typeId": "BlendSpace2D",
          "pins": [{"id": "poseOut", "direction": "out", "dataType": "pose"}],
          "parameters": {"parameterX": "Speed", "parameterY": "Direction"},
          "extensions": {
            "blendSpace2D": {
              "samples": [
                {"x": 0.0, "y": 0.0, "label": "idle", "clipGuid": "01234567-89ab-cdef-0123-456789abcdef"},
                {"x": 1.5, "y": 1.0, "label": "run"}
              ]
            }
          }
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "l0",
          "sourceNodeId": "bs",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");

    auto player = Engine::Renderer::CompileAuthoringModel(doc);
    ASSERT_NE(player, nullptr);
    auto* blend = dynamic_cast<Animation::BlendSpace2DNode*>(player->RootNode.get());
    ASSERT_NE(blend, nullptr);
    EXPECT_EQ(blend->GetParameterNameX(), "Speed");
    EXPECT_EQ(blend->GetParameterNameY(), "Direction");
    ASSERT_EQ(blend->GetSamples().size(), 2u);
    EXPECT_FLOAT_EQ(blend->GetSamples()[0].X, 0.0f);
    EXPECT_FLOAT_EQ(blend->GetSamples()[0].Y, 0.0f);
    EXPECT_FLOAT_EQ(blend->GetSamples()[1].X, 1.5f);
    EXPECT_FLOAT_EQ(blend->GetSamples()[1].Y, 1.0f);
    auto* idle = dynamic_cast<const Animation::ClipPlayerNode*>(blend->GetSamples()[0].Node.get());
    ASSERT_NE(idle, nullptr);
    EXPECT_EQ(idle->GetClipGuid(), GUID("01234567-89ab-cdef-0123-456789abcdef"));
}

TEST(AnimationGraphCompileFromModel, CycleFailsClosed)
{
    const nlohmann::json doc = nlohmann::json::parse(R"JSON({
      "kind": "animation",
      "nodes": [
        {
          "id": "a",
          "typeId": "Blend2",
          "pins": [
            {"id": "a", "direction": "in", "dataType": "pose"},
            {"id": "b", "direction": "in", "dataType": "pose"},
            {"id": "poseOut", "direction": "out", "dataType": "pose"}
          ]
        },
        {
          "id": "b",
          "typeId": "Blend2",
          "pins": [
            {"id": "a", "direction": "in", "dataType": "pose"},
            {"id": "b", "direction": "in", "dataType": "pose"},
            {"id": "poseOut", "direction": "out", "dataType": "pose"}
          ]
        },
        {
          "id": "out",
          "typeId": "OutputPose",
          "pins": [{"id": "pose", "direction": "in", "dataType": "pose"}]
        }
      ],
      "links": [
        {
          "id": "ab",
          "sourceNodeId": "a",
          "sourcePinId": "poseOut",
          "targetNodeId": "b",
          "targetPinId": "a"
        },
        {
          "id": "ba",
          "sourceNodeId": "b",
          "sourcePinId": "poseOut",
          "targetNodeId": "a",
          "targetPinId": "a"
        },
        {
          "id": "lo",
          "sourceNodeId": "a",
          "sourcePinId": "poseOut",
          "targetNodeId": "out",
          "targetPinId": "pose"
        }
      ]
    })JSON");
    EXPECT_EQ(Engine::Renderer::CompileAuthoringModel(doc), nullptr);
}

TEST(AnimationGraphCompileFromModel, DeepPoseChainFailsClosed)
{
    nlohmann::json nodes = nlohmann::json::array();
    nlohmann::json links = nlohmann::json::array();

    nodes.push_back({
        {"id", "clip"},
        {"typeId", "ClipPlayer"},
        {"pins", nlohmann::json::array({
            {{"id", "poseOut"}, {"direction", "out"}, {"dataType", "pose"}}
        })}
    });

    constexpr int kChain = 80;
    std::string prev = "clip";
    for (int i = 0; i < kChain; ++i)
    {
        const std::string id = "b" + std::to_string(i);
        nodes.push_back({
            {"id", id},
            {"typeId", "Blend2"},
            {"pins", nlohmann::json::array({
                {{"id", "a"}, {"direction", "in"}, {"dataType", "pose"}},
                {{"id", "b"}, {"direction", "in"}, {"dataType", "pose"}},
                {{"id", "poseOut"}, {"direction", "out"}, {"dataType", "pose"}}
            })}
        });
        links.push_back({
            {"id", "l" + std::to_string(i)},
            {"sourceNodeId", prev},
            {"sourcePinId", "poseOut"},
            {"targetNodeId", id},
            {"targetPinId", "a"}
        });
        prev = id;
    }

    nodes.push_back({
        {"id", "out"},
        {"typeId", "OutputPose"},
        {"pins", nlohmann::json::array({
            {{"id", "pose"}, {"direction", "in"}, {"dataType", "pose"}}
        })}
    });
    links.push_back({
        {"id", "lo"},
        {"sourceNodeId", prev},
        {"sourcePinId", "poseOut"},
        {"targetNodeId", "out"},
        {"targetPinId", "pose"}
    });

    const nlohmann::json doc = {{"kind", "animation"}, {"nodes", nodes}, {"links", links}};
    EXPECT_EQ(Engine::Renderer::CompileAuthoringModel(doc), nullptr);
}

TEST(AnimationGraphCompileFromModel, SerializerNestedRootNodeUnchanged)
{
    const nlohmann::json doc = {{"rootNode", {{"type", "ClipPlayer"}}}};
    EXPECT_FALSE(Engine::Renderer::LooksLikeAuthoringModel(doc));
    auto player = Animation::AnimationGraphSerializer::Deserialize(doc);
    ASSERT_NE(player, nullptr);
    ASSERT_NE(player->RootNode, nullptr);
    EXPECT_NE(dynamic_cast<Animation::ClipPlayerNode*>(player->RootNode.get()), nullptr);
}

// The sample as the editor ships it, staged beside this executable by the build and read
// through the install assets root the engine itself resolves. Never climbed to from
// __FILE__: under Ninja that macro is relative to the build directory, so the result
// followed the working directory, and a repo path is absent once the build output moves.
TEST(AnimationGraphCompileFromModel, LocomotionSampleAnimGraphCompiles)
{
    const auto path = GameEngine::ApplicationPaths::GetInstallAssetsRoot() / "Graphs" / "LocomotionSample.animgraph";
    ASSERT_TRUE(std::filesystem::exists(path)) << path.string();
    std::ifstream in(path);
    ASSERT_TRUE(in) << path.string();
    nlohmann::json doc;
    in >> doc;
    ASSERT_TRUE(Engine::Renderer::LooksLikeAuthoringModel(doc));
    auto player = Engine::Renderer::CompileAuthoringModel(doc);
    ASSERT_NE(player, nullptr);
    auto* sm = dynamic_cast<Animation::StateMachineNode*>(player->RootNode.get());
    ASSERT_NE(sm, nullptr);
    ASSERT_EQ(sm->GetStates().size(), 2u);
    EXPECT_EQ(sm->GetStates()[0].Name, "Idle");
    EXPECT_EQ(sm->GetStates()[1].Name, "Walk");
    ASSERT_EQ(sm->GetStates()[0].Transitions.size(), 1u);
    ASSERT_EQ(sm->GetStates()[1].Transitions.size(), 1u);
    EXPECT_NE(dynamic_cast<const Animation::ClipPlayerNode*>(sm->GetStates()[0].Node.get()), nullptr);
    EXPECT_NE(dynamic_cast<const Animation::BlendSpace1DNode*>(sm->GetStates()[1].Node.get()), nullptr);
}


// A script reads the clip time with AnimatorApi.GetTime and moves it with AnimatorApi.Seek: the anchors of a part are
// read-only in the mirror and saved (a hidden field is not saved), and the serial is hidden. A script's whole-struct
// write keeps the anchors and the serial of the engine.
TEST(PlaybackScriptSurface, AScriptCannotWriteATimeFieldOfAPart)
{
    ECS::AutoComponentRegistrar<Components::AnimatorRef>::EnsureRegistered();
    ECS::AutoComponentRegistrar<Components::HumanoidRetargeterComponent>::EnsureRegistered();
    const auto flagsOf = [](ECS::ComponentTypeId type, std::string_view name) {
        for (const ECS::FieldInfo& field : ECS::ComponentFieldRegistry::Get(type))
            if (field.Name == name)
                return field.Flags;
        ADD_FAILURE() << "no reflected field " << name;
        return ECS::FieldFlags{};
    };
    const ECS::ComponentTypeId animatorRef = ECS::GetComponentTypeId<Components::AnimatorRef>();
    const ECS::ComponentTypeId retargeter = ECS::GetComponentTypeId<Components::HumanoidRetargeterComponent>();
    for (const auto& [type, name] : {std::pair{animatorRef, std::string_view("AnchorTime")},
                                     std::pair{animatorRef, std::string_view("PrevAnchorTime")},
                                     std::pair{animatorRef, std::string_view("BlendAnchor")},
                                     std::pair{retargeter, std::string_view("ClipAnchorSeconds")}})
    {
        EXPECT_TRUE(ECS::HasAnyFlag(flagsOf(type, name), ECS::FieldFlags::ReadOnly)) << name;
        EXPECT_FALSE(ECS::HasAnyFlag(flagsOf(type, name), ECS::FieldFlags::Hidden)) << name << " is saved";
    }
    EXPECT_TRUE(ECS::HasAnyFlag(flagsOf(animatorRef, "PlaybackSerial"), ECS::FieldFlags::Hidden));
}
