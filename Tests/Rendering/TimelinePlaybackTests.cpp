#include <gtest/gtest.h>

#include "Animation/AnimationTimeline.h"
#include "Animation/TimelineAsset.h"
#include "AssetCore/AssetRegistry.h"
#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Assets/AudioAsset.h"
#include "Audio/AudioOutputProbe.h"
#include "Audio/AudioSystem.h"
#include "Audio/AudioTestTone.h"
#include "Components/Animation/Animator.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Animation/TimelinePlaybackState.h"
#include "Components/Audio/AudioListener.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/PostProcessVolume.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "Core/EngineLoggerBridge.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Audio/Systems/AudioListenerSystem.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/Systems/TimelinePlaybackSystem.h"
#include "Engine/Rendering/TimelinePlayback.h"
#include "Logger/CallbackSink.h"
#include "Logger/Logger.h"
#include "Mathematics/Vector3.h"
#include "Mathematics/WorldPosition.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Scripting/ScriptsConfig.h"
#include "Scripting/TimelineABI.h"
#include "TestTempDir.h"

#include <array>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

using namespace GameEngine;
using namespace GameEngine::Engine::Renderer;

TEST(TimelinePlaybackTests, DispatchesRegisteredMethodCallbacks)
{
    ClearTimelineMethodCallbacks();

    bool invoked = false;
    RegisterTimelineMethodCallback("OnTest", [&](ECS::World&, ECS::EntityHandle, const Animation::TimelineMethodEvent& event)
    {
        invoked = true;
        EXPECT_EQ(event.MethodName, "OnTest");
        EXPECT_EQ(event.Arguments, "payload");
    });

    ECS::World world;
    const ECS::EntityHandle root = world.Create().GetHandle();
    Animation::TimelineMethodEvent event;
    event.MethodName = "OnTest";
    event.Arguments = "payload";
    DispatchTimelineMethodEvents(world, root, {event});
    EXPECT_TRUE(invoked);

    ClearTimelineMethodCallbacks();
}

namespace
{

// One position track on the playing entity: x moves from 0 to 10 in 10 seconds.
constexpr const char* kMoveTimeline = R"({"schemaVersion": 1, "assetType": "Timeline", "tracks": [
  {"type": "position3d", "name": "Move", "valueKeys": [
    {"time": 0, "value": [0, 0, 0], "componentCount": 3},
    {"time": 10, "value": [10, 0, 0], "componentCount": 3}]}]})";

constexpr auto kWatchdog = std::chrono::seconds(5);

// Holds the decode of a .timeline whose file name starts with "hold" until `gate` is ready, so a play
// can meet its timeline while the load is in flight. Every other file decodes as usual.
bool HoldTimelineDecodes(AssetManager& assets, std::shared_future<void> gate)
{
    AssetTypeRegistry& types = assets.GetAssetTypeRegistry();
    AssetTypeRegistration registration;
    if (!types.TryGetAssetTypeRegistration(AssetType::Timeline, registration))
        return false;
    AssetFactory create = registration.factory;
    registration.factory = [create, gate](const AssetMetadata& metadata) {
        if (metadata.Path.filename().string().starts_with("hold"))
            gate.wait();
        return create(metadata);
    };
    types.UnregisterAssetType(AssetType::Timeline);
    return types.RegisterAssetType(registration);
}

// Collects the log lines at `level` or above that hold every text in `needles`.
class LogCapture
{
  public:
    LogCapture(Logger::LogLevel level, std::vector<std::string> needles)
    {
        // The asset manager and the playback system log through Engine's Logger state.
        Logger::Log::RedirectToSharedState(GetEngineLoggerState());
        Logger::Log::Initialize({});
        auto sink = std::make_unique<Logger::CallbackSink>();
        sink->RegisterCallback([state = m_State, level, needles = std::move(needles)](const Logger::LogMessage& msg) {
            if (msg.Level < level)
                return;
            for (const std::string& needle : needles)
            {
                if (msg.Message.find(needle) == std::string::npos)
                    return;
            }
            std::lock_guard lock(state->Mutex);
            state->Messages.push_back(msg.Message);
        });
        Logger::Log::AddSink(std::move(sink));
    }

    std::vector<std::string> Messages() const
    {
        Logger::Log::Flush();
        std::lock_guard lock(m_State->Mutex);
        return m_State->Messages;
    }

  private:
    struct State
    {
        std::mutex Mutex;
        std::vector<std::string> Messages;
    };
    std::shared_ptr<State> m_State = std::make_shared<State>();
};

class TimelinePlaybackAssetTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        // Initialize moves the working directory into the workspace, and Windows does not delete a
        // directory that holds it.
        m_OriginalCwd = std::filesystem::current_path();
        m_Dir = TestUtils::MakeUniqueTempDirectory("timeline_playback_test");
        std::filesystem::create_directories(m_Dir);

        ScriptsConfig scripts{};
        scripts.disableClr = true;
        EngineCore::GetInstance().SetScriptsConfig(scripts);
        ApplicationConfig config;
        config.WorkspaceDirectory = m_Dir.string();
        config.AssetDirectory = m_Dir.string();
        config.AssetDatabaseFile = "AssetDatabase.assetdb";
        config.AssetDatabaseCacheDirectory = ".Cache/AssetDatabase";
        ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));
        m_Assets = &EngineCore::GetInstance().GetAssetManager();
    }

    void TearDown() override
    {
        EngineCore::GetInstance().Shutdown();
        std::error_code ec;
        std::filesystem::current_path(m_OriginalCwd, ec);
        std::filesystem::remove_all(m_Dir, ec);
    }

    std::filesystem::path WriteFile(const std::string& fileName, const std::string& text)
    {
        const std::filesystem::path path = m_Dir / fileName;
        std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
        return path;
    }

    GUID WriteTimeline(const std::string& fileName, const std::string& text)
    {
        const std::filesystem::path path = WriteFile(fileName, text);
        m_Assets->GetRegistry().RegisterAsset(path);
        return m_Assets->GetRegistry().GetAssetGUID(path);
    }

    static ECS::EntityHandle MakePlayer(ECS::World& world, const GUID& timelineGuid)
    {
        const ECS::EntityHandle entity = world.CreateEntity();
        world.AddComponentImmediate(entity, Components::Transform{});
        Components::Animator animator{};
        animator.source = Components::AnimatorPlaybackSource::Timeline;
        animator.timelineGuid.Set(timelineGuid);
        animator.autoPlayOnEnterPlayMode = true;
        animator.loop = false;
        world.AddComponentImmediate(entity, animator);
        return entity;
    }

    static float32 PositionX(ECS::World& world, ECS::EntityHandle entity)
    {
        const auto* transform = world.GetComponent<Components::Transform>(entity);
        return transform ? static_cast<float32>(transform->GetPosition().X) : -1.0f;
    }

    static bool IsPlaying(ECS::World& world, ECS::EntityHandle entity)
    {
        const auto* state = world.GetComponent<Components::TimelinePlaybackState>(entity);
        return !state || state->playing;
    }

    // A child of `parent` with a post-process volume at full weight. A target path finds it by `name`.
    static ECS::EntityHandle AddVolumeChild(ECS::World& world, ECS::EntityHandle parent, std::string_view name)
    {
        const ECS::EntityHandle child = world.CreateEntity();
        world.AddComponentImmediate(child, Components::Parent{parent});
        world.AddComponentImmediate(child, Components::MakeName(name));
        world.AddComponentImmediate(child, Components::PostProcessVolume{});
        return child;
    }

    static float32 VolumeWeight(ECS::World& world, ECS::EntityHandle entity)
    {
        const auto* volume = world.GetComponent<Components::PostProcessVolume>(entity);
        return volume ? volume->Weight : -1.0f;
    }

    // Updates until the timeline `guid` is loaded, then two frames more, so that the next frame is steady.
    // False when the timeline did not load.
    [[nodiscard]] bool PlayUntilSteady(TimelinePlaybackSystem& system, ECS::World& world, const GUID& guid)
    {
        const auto deadline = std::chrono::steady_clock::now() + kWatchdog;
        while (!m_Assets->GetAsset(guid) && std::chrono::steady_clock::now() < deadline)
        {
            system.Update(world, 0.0f);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        if (!m_Assets->GetAsset(guid))
            return false;
        system.Update(world, 0.01f);
        system.Update(world, 0.01f);
        return true;
    }

    std::filesystem::path m_OriginalCwd;
    std::filesystem::path m_Dir;
    AssetManager* m_Assets = nullptr;
};

} // namespace

TEST_F(TimelinePlaybackAssetTests, APlayOfATimelineNotLoadedReturnsWithoutAWaitAndStartsWhenItArrives)
{
    std::promise<void> release;
    ASSERT_TRUE(HoldTimelineDecodes(*m_Assets, release.get_future().share()));
    const GUID guid = WriteTimeline("hold_move.timeline", kMoveTimeline);
    ASSERT_FALSE(guid.IsNull());

    ECS::World world;
    const ECS::EntityHandle player = MakePlayer(world, guid);
    TimelinePlaybackSystem system(nullptr);

    std::future<void> update = std::async(std::launch::async, [&system, &world] { system.Update(world, 1.0f); });
    const bool returned = update.wait_for(kWatchdog) == std::future_status::ready;
    release.set_value();
    update.wait();
    ASSERT_TRUE(returned) << "the update waited for the timeline's load";
    const auto* state = world.GetComponent<Components::TimelinePlaybackState>(player);
    ASSERT_NE(state, nullptr);
    EXPECT_TRUE(state->playing);
    EXPECT_FLOAT_EQ(state->timeSeconds, 0.0f) << "the play starts when its timeline arrives";

    const auto deadline = std::chrono::steady_clock::now() + kWatchdog;
    while (!m_Assets->GetAsset(guid) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    ASSERT_NE(m_Assets->GetAsset(guid), nullptr) << "the released load did not finish";

    system.Update(world, 1.0f);
    EXPECT_FLOAT_EQ(world.GetComponent<Components::TimelinePlaybackState>(player)->timeSeconds, 1.0f);
    EXPECT_FLOAT_EQ(PositionX(world, player), 1.0f);
}

TEST_F(TimelinePlaybackAssetTests, AFailedLoadIsReportedOnceAndThePlayStops)
{
    const GUID guid = WriteTimeline("broken.timeline", "this is not JSON");
    ASSERT_FALSE(guid.IsNull());
    LogCapture stops(Logger::LogLevel::Warning, {"broken.timeline", "the play on 'Hero' stops"});

    ECS::World world;
    const ECS::EntityHandle player = MakePlayer(world, guid);
    world.AddComponentImmediate(player, Components::MakeName("Hero"));
    TimelinePlaybackSystem system(nullptr);

    const auto deadline = std::chrono::steady_clock::now() + kWatchdog;
    while (IsPlaying(world, player) && std::chrono::steady_clock::now() < deadline)
    {
        system.Update(world, 0.016f);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    for (int frame = 0; frame < 30; ++frame)
        system.Update(world, 0.016f);

    EXPECT_FALSE(IsPlaying(world, player)) << "a play whose timeline did not load stops";
    EXPECT_EQ(stops.Messages().size(), 1u) << "the failed load is reported once";
}

// The list from a kept parent index is the list without an index: root first, the same entities in the same order.
TEST(TimelinePlaybackTests, TheIndexedSubtreeListIsTheListWithoutAnIndex)
{
    ECS::World world;
    std::vector<ECS::EntityHandle> nodes{world.CreateEntity()};
    for (std::size_t i = 0; i < 6; ++i)
    {
        const ECS::EntityHandle node = world.CreateEntity();
        world.AddComponentImmediate(node, Components::Parent{nodes[i / 2]});
        nodes.push_back(node);
    }
    world.AddComponentImmediate(nodes[2], Components::Transform{}); // the children of the root are in two archetypes

    Components::ParentRelationIndex index;
    std::vector<ECS::EntityHandle> plain;
    std::vector<ECS::EntityHandle> indexed;
    CollectEntitiesInSubtree(world, nodes[0], plain);
    CollectEntitiesInSubtree(world, nodes[0], index, indexed);
    EXPECT_EQ(indexed.size(), 7u);
    EXPECT_EQ(indexed, plain);

    CollectEntitiesInSubtree(world, ECS::EntityHandle{}, index, indexed);
    EXPECT_TRUE(indexed.empty()) << "a root that is not valid gives an empty list";
}

static std::uint64_t CountUpdateRequests(TimelinePlaybackSystem& system, ECS::World& world)
{
    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    system.Update(world, 0.01f);
    return scope.Count();
}

// The walk of a playing timeline's subtree reads a kept parent index into a kept list, so a child of the
// timeline and other parented entities in the World add no request to a frame.
TEST_F(TimelinePlaybackAssetTests, OtherParentedEntitiesAddNoRequestToAFrame)
{
    const GUID guid = WriteTimeline("walk_move.timeline", kMoveTimeline);
    ASSERT_FALSE(guid.IsNull());
    ECS::World world;
    const ECS::EntityHandle player = MakePlayer(world, guid);
    TimelinePlaybackSystem system(nullptr);

    const auto deadline = std::chrono::steady_clock::now() + kWatchdog;
    while (!m_Assets->GetAsset(guid) && std::chrono::steady_clock::now() < deadline)
    {
        system.Update(world, 0.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ASSERT_NE(m_Assets->GetAsset(guid), nullptr) << "the timeline did not load";
    system.Update(world, 0.01f);
    system.Update(world, 0.01f);
    const std::uint64_t rootOnly = CountUpdateRequests(system, world);

    world.AddComponentImmediate(world.CreateEntity(), Components::Parent{player});
    system.Update(world, 0.01f);
    const std::uint64_t alone = CountUpdateRequests(system, world);

    for (int pair = 0; pair < 16; ++pair)
        world.AddComponentImmediate(world.CreateEntity(), Components::Parent{world.CreateEntity()});
    system.Update(world, 0.01f);
    const std::uint64_t withPairs = CountUpdateRequests(system, world);
    RecordProperty("requestsRootOnly", std::to_string(rootOnly));
    RecordProperty("requestsAlone", std::to_string(alone));
    RecordProperty("requestsWithPairs", std::to_string(withPairs));
    EXPECT_EQ(alone, rootOnly) << "the kept subtree list holds the child";
    EXPECT_EQ(withPairs, alone);
    EXPECT_GT(world.GetComponent<Components::TimelinePlaybackState>(player)->timeSeconds, 0.0f);
}

// Ten 3D Position tracks on the playing entity.
static std::string TenPositionTracksTimeline()
{
    constexpr int kTrackCount = 10;
    std::string tracks;
    for (int track = 0; track < kTrackCount; ++track)
    {
        if (!tracks.empty())
            tracks += ",";
        tracks += std::format(R"({{"type": "position3d", "name": "Move{}", "valueKeys": [
          {{"time": 0, "value": [0, 0, 0], "componentCount": 3}},
          {{"time": 10, "value": [{}, 0, 0], "componentCount": 3}}]}})",
                              track, track + 1);
    }
    return R"({"schemaVersion": 1, "assetType": "Timeline", "tracks": [)" + tracks + "]}";
}

// Each player evaluates its timeline into the result that the system keeps, so a steady frame of
// players with value tracks asks no memory.
TEST_F(TimelinePlaybackAssetTests, ASteadyFrameOfTimelinePlayersAsksNoRequest)
{
    const GUID guid = WriteTimeline("ten_tracks.timeline", TenPositionTracksTimeline());
    ASSERT_FALSE(guid.IsNull());
    ECS::World world;
    const std::array players{MakePlayer(world, guid), MakePlayer(world, guid), MakePlayer(world, guid)};
    TimelinePlaybackSystem system(nullptr);

    const auto deadline = std::chrono::steady_clock::now() + kWatchdog;
    while (!m_Assets->GetAsset(guid) && std::chrono::steady_clock::now() < deadline)
    {
        system.Update(world, 0.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ASSERT_NE(m_Assets->GetAsset(guid), nullptr) << "the timeline did not load";
    system.Update(world, 0.01f);
    system.Update(world, 0.01f);

    const std::uint64_t requests = CountUpdateRequests(system, world);
    RecordProperty("requests", std::to_string(requests));
    for (const ECS::EntityHandle player : players)
        EXPECT_GT(PositionX(world, player), 0.0f) << "each player applies its tracks";
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u);
}

// The voices that a player starts go into a list that the system keeps, so a frame that starts a
// sound of a timeline asks no memory.
TEST_F(TimelinePlaybackAssetTests, AFrameThatStartsATimelineSoundAsksNoRequest)
{
    // 5 s at 8 kHz: each voice plays to the end of the test.
    constexpr uint32 kToneFrames = 40000;
    const GUID clipGuid = GUID::Generate();
    AudioAsset clip(clipGuid, std::filesystem::path("timeline-sound-tone.wav"));
    ASSERT_TRUE(clip.LoadFromData(AudioTestSupport::MakeTestToneWav(kToneFrames)));
    Audio::AudioSystem audio(*m_Assets);
    Audio::AudioSystemConfig config{};
    config.output = Audio::AudioOutput::Silent;
    ASSERT_TRUE(audio.Initialize(config));
    ASSERT_TRUE(audio.ResolveClip(clip).IsValid());

    // A frame of 0.01 s from 0.01 s on crosses one key.
    const GUID guid = WriteTimeline("sounds.timeline", std::format(R"({{"schemaVersion": 1, "tracks": [
      {{"type": "audio", "name": "Sounds", "audioKeys": [
        {{"time": 0.015, "audioGuid": "{0}"}}, {{"time": 0.025, "audioGuid": "{0}"}},
        {{"time": 0.035, "audioGuid": "{0}"}}]}}]}})",
                                                                   clipGuid.ToString()));
    ASSERT_FALSE(guid.IsNull());
    ECS::World world;
    MakePlayer(world, guid);
    TimelinePlaybackSystem system(&audio);

    const auto deadline = std::chrono::steady_clock::now() + kWatchdog;
    while (!m_Assets->GetAsset(guid) && std::chrono::steady_clock::now() < deadline)
    {
        system.Update(world, 0.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ASSERT_NE(m_Assets->GetAsset(guid), nullptr) << "the timeline did not load";
    system.Update(world, 0.01f);
    system.Update(world, 0.01f);
    system.Update(world, 0.01f);
    ASSERT_EQ(audio.GetAliveVoiceCount(), 2u) << "the frames before the count start two sounds";

    const std::uint64_t requests = CountUpdateRequests(system, world);
    RecordProperty("requests", std::to_string(requests));
    EXPECT_EQ(audio.GetAliveVoiceCount(), 3u) << "the counted frame starts the third sound";
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u);
}

// A property track that holds the weight of the post-process volume at `targetPath` at `weight` for 10 s.
static std::string WeightTrackJson(std::string_view name, std::string_view targetPath, float32 weight)
{
    return std::format(R"({{"type": "property", "name": "{0}", "targetPath": "{1}",
      "propertyPath": "PostProcessVolume.weight", "valueKeys": [{{"time": 0, "value": {2}}}, {{"time": 10, "value": {2}}}]}})",
                       name, targetPath, weight);
}

static std::string TimelineJson(const std::string& tracks)
{
    return R"({"schemaVersion": 1, "tracks": [)" + tracks + "]}";
}

// Each track name, target path and property path has more than 22 characters, more than any standard library
// keeps in the string itself.
TEST_F(TimelinePlaybackAssetTests, ASteadyFrameOfPlayersWithLongTrackNamesAndPathsAsksNoRequest)
{
    constexpr std::array<float32, 3> kWeights{0.25f, 0.5f, 0.75f};
    std::string tracks;
    for (std::size_t track = 0; track < kWeights.size(); ++track)
    {
        if (!tracks.empty())
            tracks += ",";
        tracks += WeightTrackJson(std::format("Courtyard lantern glow {}", track),
                                  std::format("Courtyard lantern number {}", track), kWeights[track]);
    }
    const GUID guid = WriteTimeline("lanterns.timeline", TimelineJson(tracks));
    ASSERT_FALSE(guid.IsNull());
    ECS::World world;
    std::vector<ECS::EntityHandle> lanterns;
    for (int player = 0; player < 3; ++player)
    {
        const ECS::EntityHandle root = MakePlayer(world, guid);
        for (std::size_t track = 0; track < kWeights.size(); ++track)
            lanterns.push_back(AddVolumeChild(world, root, std::format("Courtyard lantern number {}", track)));
    }
    TimelinePlaybackSystem system(nullptr);
    ASSERT_TRUE(PlayUntilSteady(system, world, guid)) << "the timeline did not load";

    const std::uint64_t requests = CountUpdateRequests(system, world);
    RecordProperty("requests", std::to_string(requests));
    for (std::size_t lantern = 0; lantern < lanterns.size(); ++lantern)
        EXPECT_FLOAT_EQ(VolumeWeight(world, lanterns[lantern]), kWeights[lantern % kWeights.size()])
            << "each track sets the volume that its target path names";
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u);
}

// Two players with different timelines in one frame: each sample sets the target that its own timeline
// names under its own player.
TEST_F(TimelinePlaybackAssetTests, EachPlayerAppliesItsOwnTimelineToItsOwnTargetsInOneFrame)
{
    const GUID crate = WriteTimeline("crate.timeline", TimelineJson(WeightTrackJson("Crate glow", "Crate", 0.25f)));
    const GUID cart = WriteTimeline("cart.timeline", TimelineJson(WeightTrackJson("Cart glow", "Cart", 0.75f)));
    ASSERT_FALSE(crate.IsNull());
    ASSERT_FALSE(cart.IsNull());
    ECS::World world;
    const ECS::EntityHandle cratePlayer = MakePlayer(world, crate);
    const ECS::EntityHandle cartPlayer = MakePlayer(world, cart);
    const ECS::EntityHandle crateOfCratePlayer = AddVolumeChild(world, cratePlayer, "Crate");
    const ECS::EntityHandle cartOfCratePlayer = AddVolumeChild(world, cratePlayer, "Cart");
    const ECS::EntityHandle crateOfCartPlayer = AddVolumeChild(world, cartPlayer, "Crate");
    const ECS::EntityHandle cartOfCartPlayer = AddVolumeChild(world, cartPlayer, "Cart");
    TimelinePlaybackSystem system(nullptr);
    ASSERT_TRUE(PlayUntilSteady(system, world, crate)) << "the crate timeline did not load";
    ASSERT_TRUE(PlayUntilSteady(system, world, cart)) << "the cart timeline did not load";

    EXPECT_FLOAT_EQ(VolumeWeight(world, crateOfCratePlayer), 0.25f);
    EXPECT_FLOAT_EQ(VolumeWeight(world, cartOfCartPlayer), 0.75f);
    EXPECT_FLOAT_EQ(VolumeWeight(world, cartOfCratePlayer), 1.0f) << "the crate timeline names no cart";
    EXPECT_FLOAT_EQ(VolumeWeight(world, crateOfCartPlayer), 1.0f) << "the cart timeline names no crate";
}

static ECS::EntityHandle AddSkinnedChild(ECS::World& world, ECS::EntityHandle parent)
{
    const ECS::EntityHandle child = world.CreateEntity();
    world.AddComponentImmediate(child, Components::Parent{parent});
    world.AddComponentImmediate(child, Components::AnimatorRef{});
    world.AddComponentImmediate(child, Components::SkeletonRef{});
    return child;
}

// A child added under a playing timeline and an entity moved under it by a Parent write, after the first
// frames, get the timeline's clip at the next frame.
TEST_F(TimelinePlaybackAssetTests, AChildAddedOrMovedAfterTheFirstFramesGetsTheClip)
{
    const GUID clipGuid = GUID::Generate();
    auto clip = MakeShared<AnimationClip>(clipGuid, std::filesystem::path("Synthetic://TimelineClip"));
    clip->SetChannelsAndDurationForTest({}, 1.0f);
    const uint32 clipIndex = Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(clipGuid, clip);
    ASSERT_NE(clipIndex, 0u);
    const GUID guid = WriteTimeline("walk_clip.timeline",
                                    std::string(R"({"schemaVersion": 1, "assetType": "Timeline", "tracks": [
  {"type": "animation", "name": "Clip", "animationKeys": [{"time": 0, "animationGuid": ")") +
                                        clipGuid.ToString() + R"("}]}]})");
    ASSERT_FALSE(guid.IsNull());
    ECS::World world;
    const ECS::EntityHandle player = MakePlayer(world, guid);
    const ECS::EntityHandle moved = AddSkinnedChild(world, world.CreateEntity());
    TimelinePlaybackSystem system(nullptr);

    const auto deadline = std::chrono::steady_clock::now() + kWatchdog;
    while (!m_Assets->GetAsset(guid) && std::chrono::steady_clock::now() < deadline)
    {
        system.Update(world, 0.0f);
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ASSERT_NE(m_Assets->GetAsset(guid), nullptr) << "the timeline did not load";
    system.Update(world, 0.01f);
    system.Update(world, 0.01f);
    ASSERT_EQ(world.GetComponent<Components::AnimatorRef>(moved)->ClipIndex, 0u) << "outside the subtree";

    const ECS::EntityHandle added = AddSkinnedChild(world, player);
    world.GetComponentForWrite<Components::Parent>(moved)->Entity = player;
    system.Update(world, 0.01f);
    EXPECT_EQ(world.GetComponent<Components::AnimatorRef>(added)->ClipIndex, clipIndex);
    EXPECT_EQ(world.GetComponent<Components::AnimatorRef>(moved)->ClipIndex, clipIndex);
}

// The name of the clip and of the animation key has more than 22 characters, more than any standard library
// keeps in the string itself.
TEST_F(TimelinePlaybackAssetTests, ASteadyFrameWithActiveClipsOfLongNamesAsksNoRequest)
{
    const GUID clipGuid = GUID::Generate();
    auto clip = MakeShared<AnimationClip>(clipGuid, std::filesystem::path("Synthetic://LongNamedClip"));
    clip->SetChannelsAndDurationForTest({}, 10.0f);
    const uint32 clipIndex = Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(clipGuid, clip);
    ASSERT_NE(clipIndex, 0u);
    const GUID guid = WriteTimeline("gate.timeline", TimelineJson(std::format(R"(
      {{"type": "animation", "name": "Gate", "clips": [
        {{"clipGuid": "{0}", "name": "Courtyard gate opens slowly", "outTime": 10}}]}},
      {{"type": "animation", "name": "Guard", "animationKeys": [
        {{"time": 0, "animationGuid": "{0}", "animationName": "Courtyard guard walks the wall"}}]}})",
                                                                              clipGuid.ToString())));
    ASSERT_FALSE(guid.IsNull());
    ECS::World world;
    const ECS::EntityHandle player = MakePlayer(world, guid);
    const ECS::EntityHandle skinned = AddSkinnedChild(world, player);
    TimelinePlaybackSystem system(nullptr);
    ASSERT_TRUE(PlayUntilSteady(system, world, guid)) << "the timeline did not load";

    const std::uint64_t requests = CountUpdateRequests(system, world);
    RecordProperty("requests", std::to_string(requests));
    EXPECT_EQ(world.GetComponent<Components::AnimatorRef>(skinned)->ClipIndex, clipIndex) << "the clip plays";
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(requests, 0u);
}

TEST_F(TimelinePlaybackAssetTests, AWrongFieldGivesOneErrorNamingTheFileTheTrackTheFieldAndTheAllowedValues)
{
    const GUID guid = WriteTimeline(
        "glow.timeline",
        R"({"schemaVersion": 1, "tracks": [{"type": "property", "name": "Glow", "enabled": "yes"}]})");
    ASSERT_FALSE(guid.IsNull());
    LogCapture errors(Logger::LogLevel::Error, {"'enabled'"});

    const SharedPtr<Asset> asset = m_Assets->LoadAssetAsync(guid, AssetLoadPriority::High).get();

    EXPECT_EQ(asset, nullptr) << "the file is refused";
    const std::vector<std::string> messages = errors.Messages();
    ASSERT_EQ(messages.size(), 1u);
    EXPECT_NE(messages[0].find("glow.timeline"), std::string::npos) << messages[0];
    EXPECT_NE(messages[0].find("Glow"), std::string::npos) << messages[0];
    EXPECT_NE(messages[0].find("true or false"), std::string::npos) << messages[0];
}

TEST_F(TimelinePlaybackAssetTests, ATimelineCompilesOnceWhenItLoadsAndNotOnAFrame)
{
    const GUID guid = WriteTimeline("move.timeline", kMoveTimeline);
    const SharedPtr<Asset> asset = m_Assets->LoadAssetAsync(guid, AssetLoadPriority::High).get();
    const auto* timeline = dynamic_cast<const Animation::TimelineAsset*>(asset.get());
    ASSERT_NE(timeline, nullptr);
    const std::shared_ptr<const Animation::CompiledTimeline> compiled = timeline->GetCompiled();
    ASSERT_NE(compiled, nullptr);

    ECS::World world;
    const ECS::EntityHandle player = MakePlayer(world, guid);
    TimelinePlaybackSystem system(nullptr);
    for (int frame = 0; frame < 10; ++frame)
        system.Update(world, 0.1f);

    EXPECT_NEAR(PositionX(world, player), 1.0f, 1e-4f) << "the play reads the compiled timeline";
    EXPECT_EQ(timeline->GetCompiled(), compiled) << "no frame compiles the timeline again";
}

TEST_F(TimelinePlaybackAssetTests, AHotReloadCompilesOnceMoreAndThePlayKeepsItsTime)
{
    const GUID guid = WriteTimeline("move.timeline", kMoveTimeline);
    const SharedPtr<Asset> asset = m_Assets->LoadAssetAsync(guid, AssetLoadPriority::High).get();
    const auto* timeline = dynamic_cast<const Animation::TimelineAsset*>(asset.get());
    ASSERT_NE(timeline, nullptr);

    ECS::World world;
    const ECS::EntityHandle player = MakePlayer(world, guid);
    TimelinePlaybackSystem system(nullptr);
    for (int frame = 0; frame < 5; ++frame)
        system.Update(world, 0.1f);
    ASSERT_NEAR(PositionX(world, player), 0.5f, 1e-4f);
    const std::shared_ptr<const Animation::CompiledTimeline> before = timeline->GetCompiled();

    // The edited file moves ten times as far in the same time.
    WriteFile("move.timeline", R"({"schemaVersion": 1, "tracks": [{"type": "position3d", "name": "Move",
      "valueKeys": [{"time": 0, "value": [0, 0, 0]}, {"time": 10, "value": [100, 0, 0]}]}]})");
    ASSERT_EQ(asset->Reload(), ReloadOutcome::Reloaded);
    const std::shared_ptr<const Animation::CompiledTimeline> after = timeline->GetCompiled();
    EXPECT_NE(after, before) << "the reload compiles the timeline once more";

    system.Update(world, 0.1f);
    EXPECT_NEAR(world.GetComponent<Components::TimelinePlaybackState>(player)->timeSeconds, 0.6f, 1e-5f)
        << "the play keeps its time across the reload";
    EXPECT_NEAR(PositionX(world, player), 6.0f, 1e-3f);
    EXPECT_EQ(timeline->GetCompiled(), after) << "no frame compiles the timeline again";

    WriteFile("move.timeline", R"({"schemaVersion": 1, "tracks": [{"type": "position3d", "enabled": "yes"}]})");
    EXPECT_EQ(asset->Reload(), ReloadOutcome::Failed);
    EXPECT_EQ(timeline->GetCompiled(), after) << "a refused reload keeps the timeline that loaded before";
}

TEST_F(TimelinePlaybackAssetTests, TheScriptCallGivesNotFoundForAnUnknownGuidAndFailForARefusedFile)
{
    const GUID refused = WriteTimeline("broken.timeline", "this is not JSON");
    ASSERT_FALSE(refused.IsNull());
    uint8 unknownBytes[GUID::kSize];
    uint8 refusedBytes[GUID::kSize];
    GUID::Generate().WriteBytes(unknownBytes);
    refused.WriteBytes(refusedBytes);

    float duration = -1.0f;
    EXPECT_EQ(GE_Timeline_GetDurationAssetGuid(unknownBytes, &duration), GE_Result_NotFound);
    EXPECT_EQ(GE_Timeline_GetDurationAssetGuid(refusedBytes, &duration), GE_Result_Fail);
    EXPECT_EQ(duration, -1.0f);
}

// The script call's result gives the name and the paths of each sample's track and the name of each clip.
TEST_F(TimelinePlaybackAssetTests, TheScriptEvaluationNamesTheTrackOfEachSampleAndEachClip)
{
    const std::string document = TimelineJson(R"(
      {"type": "method", "name": "Calls", "methodKeys": [{"time": 5, "methodName": "OnOpen"}]},
      {"type": "property", "name": "Lantern glow", "targetPath": "Courtyard/Lantern", "propertyPath": "Light.intensity",
       "valueKeys": [{"time": 0, "value": 2}]},
      {"type": "animation", "name": "Gate", "clips": [{"name": "Gate opens", "outTime": 10}],
       "animationKeys": [{"time": 0, "animationName": "Gate idle"}]})");
    std::array<char, 4096> buffer{};
    const int32_t written =
        GE_Timeline_EvaluateDocumentUtf8(document.data(), static_cast<uint32_t>(document.size()), 0.0f, 1.0f, nullptr,
                                         buffer.data(), static_cast<uint32_t>(buffer.size()));
    ASSERT_GT(written, 0);
    const nlohmann::json result = nlohmann::json::parse(std::string_view(buffer.data(), static_cast<std::size_t>(written)));

    ASSERT_EQ(result["valueSamples"].size(), 1u);
    const nlohmann::json& sample = result["valueSamples"][0];
    EXPECT_EQ(sample["trackIndex"], 1);
    EXPECT_EQ(sample["trackName"], "Lantern glow");
    EXPECT_EQ(sample["targetPath"], "Courtyard/Lantern");
    EXPECT_EQ(sample["propertyPath"], "Light.intensity");
    ASSERT_EQ(result["activeClips"].size(), 2u);
    EXPECT_EQ(result["activeClips"][0]["name"], "Gate opens");
    EXPECT_EQ(result["activeClips"][1]["name"], "Gate idle");
}

namespace
{

// 300 km out, two adjacent 32-bit values are 31.25 mm apart.
constexpr double kFarOut = 300000.0;
// The listener's offset from the layout's base on X and Z. 300 km out its 32-bit value rounds down
// by 14 mm, and the value of an entity kEventDistance ahead rounds up by 14.25 mm.
constexpr double kListenerOffset = 0.014;
constexpr double kListenerHeight = 1.7;
constexpr float32 kEventDistance = 1.503f;
// Inside the default falloff's first meter the voice plays at its full level; past it the level is
// that level divided by the distance.
constexpr float32 kReferenceDistance = 0.9f;
constexpr float32 kDistanceTolerance = 0.001f;
// A 5 s tone: the one-shot voice of an event outlasts its measurement.
constexpr uint32 kEventToneFrames = 40000;
// Blocks discarded after a voice starts, so that the gain's smoothing does not count.
constexpr uint64 kSettleBlocks = 4;
// 8 blocks of 512 frames hold the tone's whole repeat (1200 output frames) several times.
constexpr uint64 kMeasureBlocks = 8;
constexpr auto kBlockWaitTimeout = std::chrono::seconds(3);

// A timeline's audio event through ApplyTimelineEvaluation into an AudioSystem on the Silent output.
// The output capture gives the level of the mix, and the level gives the distance the mixer heard.
class TimelineAudioPlacementTests : public ::testing::Test
{
  protected:
    void TearDown() override
    {
        if (m_Audio)
        {
            m_Audio->SetOutputCaptureCallback(nullptr);
            m_Audio->Shutdown();
        }
    }

    // Returns why the instrument did not start, or nullptr when it is ready.
    const char* StartAudio()
    {
        // The asset manager is not initialized: the clip below is resolved from memory.
        m_Assets = std::make_unique<AssetManager>();
        m_Audio = std::make_unique<Audio::AudioSystem>(*m_Assets);
        Audio::AudioSystemConfig config{};
        config.maxVoices = 8;
        config.maxListeners = 1;
        config.output = Audio::AudioOutput::Silent;
        if (!m_Audio->Initialize(config))
            return "the audio system did not initialize on the Silent output";
        m_Audio->SetOutputCaptureCallback(
            [probe = &m_Probe](const float* samples, std::uint32_t frames, std::uint32_t channels, std::uint32_t)
            { probe->OnBlock(samples, frames, channels); });
        if (!m_Probe.WaitForBlocks(1, kBlockWaitTimeout))
            return "the output capture never fired on the null backend";

        m_ClipGuid = GUID::Generate();
        m_Clip = std::make_shared<AudioAsset>(m_ClipGuid, std::filesystem::path("timeline-audio-event-tone.wav"));
        EXPECT_TRUE(m_Clip->LoadFromData(AudioTestSupport::MakeTestToneWav(kEventToneFrames)));
        EXPECT_TRUE(m_Audio->ResolveClip(*m_Clip).IsValid());

        m_Listener = m_World.CreateHandle(Components::AudioListener{}, Components::WorldTransform{});
        m_Root = m_World.CreateHandle(Components::WorldTransform{});
        return nullptr;
    }

    void MoveTo(ECS::EntityHandle entity, const Mathematics::WorldPosition& position)
    {
        m_World.GetComponentForWrite<Components::WorldTransform>(entity)->Position = position;
    }

    // Fires one audio event on the root entity at `position` and returns the level of its voice
    // in the mix; negative when the event started no voice or the device stopped. The voice stops.
    float32 LevelOfAnEventAt(const Mathematics::WorldPosition& position)
    {
        MoveTo(m_Root, position);
        GameEngine::Engine::Audio::AudioListenerSystem(m_Audio.get()).Update(m_World, 0.016f);

        Animation::TimelineEvaluationResult evaluation;
        Animation::TimelineAudioEvent event;
        event.AudioGuid = m_ClipGuid;
        evaluation.AudioEvents.push_back(event);

        const std::vector<ECS::EntityHandle> subtree{m_Root};
        std::vector<Audio::AudioEmitterHandle> voices;
        TimelinePlaybackApplyContext context;
        context.world = &m_World;
        context.rootEntity = m_Root;
        context.assetManager = m_Assets.get();
        context.audioSystem = m_Audio.get();
        context.subtree = &subtree;
        context.activeVoices = &voices;
        // The evaluation is made by hand and has no sample, so it goes with a timeline of no track.
        ApplyTimelineEvaluation(Animation::Timeline{}, evaluation, context);
        if (voices.size() != 1 || !m_Audio->IsPlaying(voices.front()))
            return -1.0f;

        float32 level = -1.0f;
        if (m_Probe.WaitForBlocks(kSettleBlocks, kBlockWaitTimeout))
        {
            m_Probe.ResetPeaks();
            if (m_Probe.WaitForBlocks(kMeasureBlocks, kBlockWaitTimeout))
                level = m_Probe.MaxPeak.load();
        }
        m_Audio->Stop(voices.front());
        return level;
    }

    // Destruction order (reverse of declaration): the world, audio, then assets.
    std::unique_ptr<AssetManager> m_Assets;
    std::unique_ptr<Audio::AudioSystem> m_Audio;
    ECS::World m_World;
    AudioTestSupport::OutputProbe m_Probe;
    GUID m_ClipGuid;
    std::shared_ptr<AudioAsset> m_Clip;
    ECS::EntityHandle m_Listener;
    ECS::EntityHandle m_Root;
};

} // namespace

TEST_F(TimelineAudioPlacementTests, AnAudioEventIsHeardAtItsEntityAtTheOriginAnd300KilometersOut)
{
    if (const char* unavailable = StartAudio())
        FAIL() << unavailable;
    const Mathematics::Vector3 kAhead{0.0f, 0.0f, 1.0f};

    for (const double base : {0.0, kFarOut})
    {
        SCOPED_TRACE(::testing::Message() << "layout base " << base << " m");
        const Mathematics::WorldPosition listener{base + kListenerOffset, kListenerHeight, base + kListenerOffset};
        MoveTo(m_Listener, listener);

        const float32 reference = LevelOfAnEventAt(listener + kAhead * kReferenceDistance);
        ASSERT_GT(reference, 0.0f) << "the event inside the first meter must reach the capture";
        const float32 level = LevelOfAnEventAt(listener + kAhead * kEventDistance);
        ASSERT_GT(level, 0.0f) << "the event must reach the capture";

        EXPECT_NEAR(reference / level, kEventDistance, kDistanceTolerance)
            << "the distance at which the mixer heard the event, in meters";
    }
}
