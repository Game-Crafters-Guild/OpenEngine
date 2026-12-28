// A scene save, a world snapshot, a component undo record and a clone of a part hold the times the part has now, not
// the anchors of its last seek: half a second after a seek to 0, each holds the half second on each track of a fade.
// A part is freed when the component that drives it leaves.

#include "Assets/AnimationClip.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Animation/HumanoidRetargeterComponent.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Name.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "ECSModules/Rendering/Systems/HumanoidRetargetSystem.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/Playback/WorldPlayback.h"
#include "Engine/Rendering/RenderWorldHooks.h"
#include "PlaybackTestSteps.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

using namespace GameEngine;
namespace Playback = GameEngine::Engine::Renderer::Playback;
using Components::AnimatorRef;

namespace
{

constexpr float32 kClipSeconds = 2.0f;
constexpr float32 kFadeSeconds = 1.0f;
constexpr float32 kPlayedSeconds = 0.5f;
// The time that passes after the capture and before its restore.
constexpr float32 kLaterSeconds = 0.25f;

class PlaybackCaptureTests : public testing::Test
{
  protected:
    void SetUp() override
    {
        Scene::EnsureBuiltInSchemasRegistered();
        Engine::Renderer::ClipStore::Instance().ClearForTest();
        m_Clip = RegisterClip("Synthetic://CaptureIncoming");
        m_PrevClip = RegisterClip("Synthetic://CaptureOutgoing");
        ASSERT_NE(m_Clip, 0u);
        ASSERT_NE(m_PrevClip, 0u);
        Engine::Renderer::RegisterRenderWorldHooks(m_World);
        m_Entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(m_Entity, Components::MakeName("Dancer"));
    }

    void TearDown() override { Engine::Renderer::ClipStore::Instance().ClearForTest(); }

    static uint32 RegisterClip(const char* path)
    {
        const GUID guid = GUID::Generate();
        auto clip = MakeShared<AnimationClip>(guid, path);
        clip->SetChannelsAndDurationForTest({}, kClipSeconds);
        return Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(guid, clip);
    }

    // Seeks the part to 0 in a fade from another clip, also at 0, and plays it for half a second. The component keeps
    // the anchors of the seek.
    void SeekToZeroInAFadeAndPlayHalfASecond()
    {
        AnimatorRef state;
        state.ClipIndex = m_Clip;
        state.PrevClipIndex = m_PrevClip;
        state.BlendDuration = kFadeSeconds;
        state.Flags = AnimatorRef::kFlag_Loop | AnimatorRef::kFlag_PrevLoop;
        Playback::Reanchor(m_World, m_Entity, state);
        ASSERT_NE(TestUtils::AdvancePlayback(m_World, m_Entity, kPlayedSeconds), nullptr);
        const AnimatorRef* stored = m_World.GetComponent<AnimatorRef>(m_Entity);
        ASSERT_NE(stored, nullptr);
        ASSERT_EQ(stored->AnchorTime, 0.0f) << "the component keeps the anchor of the seek";
        ASSERT_FLOAT_EQ(Playback::ClipTimeOf(m_World, m_Entity), kPlayedSeconds);
    }

    // The times of the part now, after its system brought it up to the component.
    AnimatorRef TimesNow()
    {
        TestUtils::AdvancePlayback(m_World, m_Entity, 0.0f);
        return Playback::Snapshot(m_World, m_Entity);
    }

    static void ExpectHalfASecond(const AnimatorRef& state)
    {
        EXPECT_FLOAT_EQ(state.AnchorTime, kPlayedSeconds) << "the incoming clip";
        EXPECT_FLOAT_EQ(state.PrevAnchorTime, kPlayedSeconds) << "the outgoing clip";
        EXPECT_FLOAT_EQ(state.BlendAnchor, kPlayedSeconds) << "the fade";
    }

    ECS::World m_World{nullptr};
    ECS::EntityHandle m_Entity;
    uint32 m_Clip = 0;
    uint32 m_PrevClip = 0;
};

} // namespace

TEST_F(PlaybackCaptureTests, ASceneSaveHalfASecondAfterASeekToZeroStoresTheHalfSecond)
{
    SeekToZeroInAFadeAndPlayHalfASecond();
    const TestUtils::ScopedTempDir directory{TestUtils::MakeUniqueTempDirectory("playback-capture")};
    const std::filesystem::path path = directory.Path() / "dancer.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(m_World, path, Scene::SceneWriteOptions{}));

    std::ifstream file(path, std::ios::binary);
    SCOPED_TRACE(std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()));
    ECS::World loaded(nullptr);
    ASSERT_TRUE(Scene::ReadSceneInto(loaded, path, Scene::SceneReadOptions{}));
    int found = 0;
    loaded.Query<ECS::Read<AnimatorRef>>().Each(
        [&found](const AnimatorRef& state)
        {
            ++found;
            ExpectHalfASecond(state);
        });
    EXPECT_EQ(found, 1);
}

TEST_F(PlaybackCaptureTests, AWorldSnapshotHalfASecondAfterASeekToZeroRestoresTheHalfSecond)
{
    SeekToZeroInAFadeAndPlayHalfASecond();
    const std::vector<uint8_t> snapshot = m_World.SerializeWorld();
    TestUtils::AdvancePlayback(m_World, m_Entity, kLaterSeconds);

    m_World.DeserializeWorld(snapshot);
    ExpectHalfASecond(TimesNow());
}

TEST_F(PlaybackCaptureTests, AnUndoRecordHalfASecondAfterASeekToZeroRestoresTheHalfSecond)
{
    SeekToZeroInAFadeAndPlayHalfASecond();
    std::vector<uint8_t> record;
    ASSERT_TRUE(m_World.CaptureComponentBytes(m_Entity, ECS::GetComponentTypeId<AnimatorRef>(), record));
    TestUtils::AdvancePlayback(m_World, m_Entity, kLaterSeconds);

    ASSERT_TRUE(m_World.ApplyComponentBytesImmediate(m_Entity, ECS::GetComponentTypeId<AnimatorRef>(), record));
    ExpectHalfASecond(TimesNow());
}

// The record holds the anchors that the part still has, so its serial alone tells the playback of the restore.
TEST_F(PlaybackCaptureTests, AnUndoRecordTakenAtTheSeekPutsThePartBackThere)
{
    AnimatorRef state;
    state.ClipIndex = m_Clip;
    state.Flags = AnimatorRef::kFlag_Loop;
    Playback::Reanchor(m_World, m_Entity, state);
    TestUtils::AdvancePlayback(m_World, m_Entity, 0.0f);
    std::vector<uint8_t> record;
    ASSERT_TRUE(m_World.CaptureComponentBytes(m_Entity, ECS::GetComponentTypeId<AnimatorRef>(), record));
    TestUtils::AdvancePlayback(m_World, m_Entity, kPlayedSeconds);
    ASSERT_FLOAT_EQ(Playback::ClipTimeOf(m_World, m_Entity), kPlayedSeconds);

    ASSERT_TRUE(m_World.ApplyComponentBytesImmediate(m_Entity, ECS::GetComponentTypeId<AnimatorRef>(), record));
    EXPECT_FLOAT_EQ(TimesNow().AnchorTime, 0.0f);
}

// A retargeter that plays its own clip, with no AnimatorRef, saves the clip time it has now as its anchor.
TEST_F(PlaybackCaptureTests, ARetargeterCaptureHalfASecondAfterItsStartHoldsTheHalfSecond)
{
    using namespace Engine::Renderer;
    Components::HumanoidRetargeterComponent retargeter;
    retargeter.SourceClipIndex = m_Clip;
    retargeter.Loop = true;
    m_World.AddComponentImmediate(m_Entity, retargeter);
    WorldPlayback& playback = WorldPlayback::Acquire(m_World);
    playback.Apply(m_Entity, Playback::RetargeterState(retargeter), PlaybackRoute::Retarget, kClipSeconds,
                   ClipStore::Instance());
    playback.Clocks(PlaybackRoute::Retarget).Advance(static_cast<float64>(kPlayedSeconds));

    std::vector<uint8_t> record;
    ASSERT_TRUE(m_World.CaptureComponentBytes(m_Entity, ECS::GetComponentTypeId<Components::HumanoidRetargeterComponent>(),
                                              record));
    Components::HumanoidRetargeterComponent captured;
    ASSERT_EQ(record.size(), sizeof(captured));
    std::memcpy(&captured, record.data(), sizeof(captured));
    EXPECT_FLOAT_EQ(captured.ClipAnchorSeconds, kPlayedSeconds);
    EXPECT_EQ(m_World.GetComponent<Components::HumanoidRetargeterComponent>(m_Entity)->ClipAnchorSeconds, 0.0f)
        << "the stored component keeps its anchor";
}

// A copy of a part in its own world (World::CloneEntityBytes, the editor's Duplicate) plays on from the times of the
// source.
TEST_F(PlaybackCaptureTests, ACloneHalfASecondAfterASeekToZeroPlaysOnFromTheHalfSecond)
{
    SeekToZeroInAFadeAndPlayHalfASecond();
    const ECS::EntityHandle clone = m_World.CloneEntityBytes(m_Entity);
    ASSERT_TRUE(clone.IsValid());
    TestUtils::AdvancePlayback(m_World, clone, 0.0f);
    ExpectHalfASecond(Playback::Snapshot(m_World, clone));
}

// A retargeter that plays its own clip, with no AnimatorRef, frees its part when its entity is destroyed.
TEST_F(PlaybackCaptureTests, ADestroyedRetargeterThatPlaysItsOwnClipFreesItsPart)
{
    using namespace Engine::Renderer;
    Components::HumanoidRetargeterComponent retargeter;
    retargeter.SourceClipIndex = m_Clip;
    retargeter.Loop = true;
    m_World.AddComponentImmediate(m_Entity, retargeter);
    m_World.AddComponentImmediate(m_Entity, Components::SkeletonRef{});
    HumanoidRetargetSystem retargetSystem(nullptr);
    retargetSystem.Update(m_World, kPlayedSeconds);
    const AnimatorRef state = Playback::RetargeterState(retargeter);
    PartTimes times;
    const WorldPlayback* before = WorldPlayback::Find(m_World);
    ASSERT_TRUE(before != nullptr && before->TimesOfComponent(m_Entity, state, times)) << "the retargeter plays";

    m_World.DestroyEntityImmediate(m_Entity);
    const WorldPlayback* after = WorldPlayback::Find(m_World);
    EXPECT_TRUE(after == nullptr || !after->TimesOfComponent(m_Entity, state, times)) << "the destroyed part stays";
}

// The control of the retargeter case: a destroyed part that plays the clip of its AnimatorRef frees its part.
TEST_F(PlaybackCaptureTests, ADestroyedClipPartFreesItsPart)
{
    SeekToZeroInAFadeAndPlayHalfASecond();
    const AnimatorRef state = *m_World.GetComponent<AnimatorRef>(m_Entity);
    m_World.DestroyEntityImmediate(m_Entity);
    Engine::Renderer::PartTimes times;
    const Engine::Renderer::WorldPlayback* after = Engine::Renderer::WorldPlayback::Find(m_World);
    EXPECT_TRUE(after == nullptr || !after->TimesOfComponent(m_Entity, state, times)) << "the destroyed part stays";
}

// A part that its AnimatorRef drives on the retarget route keeps its time when only its retargeter leaves.
TEST_F(PlaybackCaptureTests, APartThatItsAnimatorRefDrivesKeepsItsTimeWhenItsRetargeterLeaves)
{
    using namespace Engine::Renderer;
    AnimatorRef state;
    state.ClipIndex = m_Clip;
    state.Flags = AnimatorRef::kFlag_Loop;
    Playback::Reanchor(m_World, m_Entity, state);
    m_World.AddComponentImmediate(m_Entity, Components::HumanoidRetargeterComponent{});
    m_World.AddComponentImmediate(m_Entity, Components::SkeletonRef{});
    HumanoidRetargetSystem retargetSystem(nullptr);
    retargetSystem.Update(m_World, kPlayedSeconds);
    ASSERT_FLOAT_EQ(Playback::ClipTimeOf(m_World, m_Entity), kPlayedSeconds);

    m_World.RemoveComponentImmediate<Components::HumanoidRetargeterComponent>(m_Entity);
    TestUtils::AdvancePlayback(m_World, m_Entity, 0.0f);
    EXPECT_FLOAT_EQ(Playback::ClipTimeOf(m_World, m_Entity), kPlayedSeconds);
}

// A part that played its retargeter's own clip and then gained an AnimatorRef keeps its time when its retargeter leaves.
TEST_F(PlaybackCaptureTests, AnAnimatorRefThatTakesOverARetargeterPartKeepsItsTimeWhenTheRetargeterLeaves)
{
    using namespace Engine::Renderer;
    Components::HumanoidRetargeterComponent retargeter;
    retargeter.SourceClipIndex = m_Clip;
    retargeter.Loop = true;
    m_World.AddComponentImmediate(m_Entity, retargeter);
    m_World.AddComponentImmediate(m_Entity, Components::SkeletonRef{});
    HumanoidRetargetSystem retargetSystem(nullptr);
    retargetSystem.Update(m_World, kPlayedSeconds);
    AnimatorRef state;
    state.ClipIndex = m_Clip;
    state.Flags = AnimatorRef::kFlag_Loop;
    Playback::Reanchor(m_World, m_Entity, state);
    retargetSystem.Update(m_World, kPlayedSeconds);
    const float32 played = Playback::ClipTimeOf(m_World, m_Entity);
    ASSERT_FLOAT_EQ(played, kPlayedSeconds);

    m_World.RemoveComponentImmediate<Components::HumanoidRetargeterComponent>(m_Entity);
    TestUtils::AdvancePlayback(m_World, m_Entity, 0.0f);
    EXPECT_FLOAT_EQ(Playback::ClipTimeOf(m_World, m_Entity), played);
}
