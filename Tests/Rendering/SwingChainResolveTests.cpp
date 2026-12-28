#include "Animation/Humanoid/HumanoidRig.h"
#include "Assets/AssetManager.h"
#include "Assets/ModelAsset.h"
#include "BoneSocketResolveTestAccess.h"
#include "Components/Animation/BoneSocket.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Animation/SwingChain.h"
#include "Components/Animation/SwingShape.h"
#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/SkeletonStore.h"
#include "ECSModules/Rendering/Systems/BoneSocketResolveSystem.h"
#include "Engine/Rendering/Systems/BoneSocketResolutions.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "Scripting/ScriptsConfig.h"
#include "StagedTestPaths.h"
#include <gtest/gtest.h>

#include <memory>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;
using Components::SwingBindState;
using Components::SwingChain;
using Components::SwingChainStatus;
using Components::SwingShape;
using Components::SwingShapeStatus;
using Engine::Renderer::BoneSocketResolutions;
using Engine::Renderer::BoneSocketResolveSystem;
using Engine::Renderer::BoneSocketResolveSystemTestAccess;
using Engine::Renderer::SkeletonStore;

namespace
{

constexpr uint32 kHead = 1;
constexpr uint32 kBraidA1 = 2;
constexpr uint32 kBraidA2 = 3;
constexpr uint32 kBraidA3 = 4;
constexpr uint32 kBraidB1 = 5;
constexpr uint32 kBraidB2 = 6;

// Root -> Head; Head carries braid A (three joints) and braid B (two joints), each joint 0.1 m below its parent.
uint32 MakeBraidSkeleton()
{
    auto& store = SkeletonStore::Instance();
    const uint32 skeletonId = store.CreateSkeleton(7);
    auto* skeleton = store.Get(skeletonId);
    skeleton->Parent = {-1, 0, 1, 2, 3, 1, 5};
    skeleton->RestTranslation = {0, 0, 0, 0, 1.6f, 0, 0, -0.1f, 0, 0, -0.1f, 0, 0, -0.1f, 0, 0, -0.1f, 0, 0, -0.1f, 0};
    skeleton->RestRotation.clear();
    skeleton->RestScale.clear();
    for (uint32 bone = 0; bone < 7; ++bone)
    {
        skeleton->RestRotation.insert(skeleton->RestRotation.end(), {0, 0, 0, 1});
        skeleton->RestScale.insert(skeleton->RestScale.end(), {1, 1, 1});
    }
    skeleton->InverseBind.assign(7u * 16u, 0.0f);
    for (uint32 bone = 0; bone < 7; ++bone)
        for (uint32 axis = 0; axis < 4; ++axis)
            skeleton->InverseBind[bone * 16u + axis * 5u] = 1.0f;
    skeleton->SkinJointCount = 7;
    skeleton->JointNodes = {0, 1, 2, 3, 4, 5, 6};
    skeleton->BoneNames = {"Root", "Head", "BraidA_1", "BraidA_2", "BraidA_3", "BraidB_1", "BraidB_2"};
    skeleton->BuildBoneNameLookup();
    return skeletonId;
}

struct Character
{
    ECS::EntityHandle Entity;
    uint32 RuntimeId = 0;
};

Character AddCharacter(ECS::World& world,
                       Engine::Renderer::SkeletonRuntimeKind kind = Engine::Renderer::SkeletonRuntimeKind::Skin,
                       const GUID& modelGuid = GUID{})
{
    Character character;
    const uint32 skeletonId = MakeBraidSkeleton();
    character.RuntimeId = SkeletonStore::Instance().CreateRuntime(skeletonId, kind);
    character.Entity = world.CreateEntity();
    world.AddComponentImmediate(character.Entity, Components::MakeName("Knight"));
    Components::SkeletonRef skeletonRef{};
    skeletonRef.skeletonId = skeletonId;
    skeletonRef.runtimeId = character.RuntimeId;
    if (!modelGuid.IsNull())
        skeletonRef.sourceModelGuid.Set(modelGuid);
    world.AddComponentImmediate(character.Entity, skeletonRef);
    return character;
}

SwingChain ChainFrom(std::string_view first, std::string_view last = {}, uint32 group = 0, uint32 position = 0)
{
    SwingChain chain{};
    chain.SetRootBoneName(first);
    chain.SetLastBoneName(last);
    chain.SideGroup = group;
    chain.SidePosition = position;
    return chain;
}

template <typename Component>
ECS::EntityHandle AddChild(ECS::World& world, ECS::EntityHandle parent, std::string_view name, const Component& value)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::MakeName(name));
    world.AddComponentImmediate(entity, Components::Parent{parent});
    world.AddComponentImmediate(entity, value);
    return entity;
}

SwingShape ShapeOn(std::string_view bone)
{
    SwingShape shape{};
    shape.SetBoneName(bone);
    return shape;
}

std::vector<uint32> WatchedBonesOf(const Character& character)
{
    std::vector<uint32> bones;
    const Engine::Renderer::SkeletonRuntimeState& runtime = *SkeletonStore::Instance().GetRuntime(character.RuntimeId);
    for (const Engine::Renderer::WatchedBone& watched : runtime.WatchedBones)
        bones.push_back(watched.Bone);
    return bones;
}

SwingBindState ChainStateOf(const ECS::World& world, ECS::EntityHandle chain)
{
    return world.GetComponent<SwingChainStatus>(chain)->State;
}

// A character whose chain hangs below a wrapper entity: Character -> Wrapper -> chain.
struct WrappedChain
{
    Character Body;
    ECS::EntityHandle Wrapper;
    ECS::EntityHandle Chain;
};

WrappedChain AddWrappedChain(ECS::World& world)
{
    WrappedChain wrapped;
    wrapped.Body = AddCharacter(world);
    wrapped.Wrapper = world.CreateEntity();
    world.AddComponentImmediate(wrapped.Wrapper, Components::Parent{wrapped.Body.Entity});
    wrapped.Chain = AddChild(world, wrapped.Wrapper, "BraidA", ChainFrom("BraidA_1"));
    return wrapped;
}

// The engine with its asset manager, for the humanoid rig lookup.
class SwingChainSlotTests : public testing::Test
{
  protected:
    void SetUp() override
    {
        ApplicationConfig config{};
        config.AssetDirectory = TestPaths::StagedEngineAssetsDir().string();
        ScriptsConfig scripts{};
        scripts.disableClr = true;
        EngineCore::GetInstance().SetScriptsConfig(scripts);
        ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));
    }

    void TearDown() override { EngineCore::GetInstance().Shutdown(); }
};

struct Resolver
{
    std::shared_ptr<BoneSocketResolutions> Resolutions = std::make_shared<BoneSocketResolutions>();
    BoneSocketResolveSystem System{Resolutions};

    void Frames(ECS::World& world, int count)
    {
        // The frame boundary swaps the lifecycle windows of a world that records them, then the resolve pass runs.
        for (int frame = 0; frame < count; ++frame)
        {
            world.SwapLifecycleEvents();
            System.Update(world, 0.0f);
        }
    }
};

} // namespace

// A chain with no socket sends its runtime to the CPU: every joint of its run is watched, in the space of the character.
TEST(SwingChainResolve, AChainWithNoSocketWatchesEveryJointOfItsRun)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle chain = AddChild(world, character.Entity, "BraidA", ChainFrom("BraidA_1"));
    Resolver resolver;
    resolver.Frames(world, 1);

    EXPECT_EQ(ChainStateOf(world, chain), SwingBindState::Bound);
    EXPECT_EQ(WatchedBonesOf(character), (std::vector<uint32>{kBraidA1, kBraidA2, kBraidA3}));
    EXPECT_EQ(SkeletonStore::Instance().GetRuntime(character.RuntimeId)->WatchedSpace, character.Entity);
    ASSERT_EQ(resolver.Resolutions->Chains.size(), 1u);
    EXPECT_EQ(resolver.Resolutions->Chains[0].FirstBone, kBraidA1);
    EXPECT_EQ(resolver.Resolutions->Chains[0].LastBone, kBraidA3);
}

// A named last joint ends the run; with none, the run stops at a joint with two children.
TEST(SwingChainResolve, TheRunEndsAtTheNamedJointOrAtAJointWithTwoChildren)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    AddChild(world, character.Entity, "BraidA", ChainFrom("BraidA_1", "BraidA_2"));
    AddChild(world, character.Entity, "Head", ChainFrom("Head"));
    Resolver resolver;
    resolver.Frames(world, 1);

    EXPECT_EQ(WatchedBonesOf(character), (std::vector<uint32>{kHead, kBraidA1, kBraidA2}));
}

// The joint of a shape is watched only on a runtime with a bound chain: a shape alone swings nothing.
TEST(SwingChainResolve, AShapeJointIsWatchedOnlyBesideABoundChain)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle shape = AddChild(world, character.Entity, "HeadShape", ShapeOn("Head"));
    AddChild(world, character.Entity, "Broken", ChainFrom("Braid_9"));
    Resolver resolver;
    resolver.Frames(world, 1);
    EXPECT_EQ(world.GetComponent<SwingShapeStatus>(shape)->State, SwingBindState::Bound);
    EXPECT_TRUE(WatchedBonesOf(character).empty());

    AddChild(world, character.Entity, "BraidB", ChainFrom("BraidB_1"));
    resolver.Frames(world, 1);
    EXPECT_EQ(WatchedBonesOf(character), (std::vector<uint32>{kHead, kBraidB1, kBraidB1 + 1}));
}

// A missing first joint switches the chain off with one state and one log line that names the joint and the model.
TEST(SwingChainResolve, AMissingFirstJointGivesOneStateAndOneLineThatNamesJointAndModel)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle chain = AddChild(world, character.Entity, "BraidC", ChainFrom("Braid_9"));
    Resolver resolver;
    resolver.Frames(world, 3);
    Logger::Log::Flush();

    EXPECT_EQ(ChainStateOf(world, chain), SwingBindState::NoBone);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Braid_9"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Swing chain 'BraidC' swings nothing: the model of 'Knight' has no "
                                                   "joint 'Braid_9'."),
              1u);
    EXPECT_TRUE(WatchedBonesOf(character).empty());
    EXPECT_EQ(SkeletonStore::Instance().GetRuntime(character.RuntimeId)->WatchedSkeletonId, 0u);
}

// A last joint that is not below the first joint swings nothing.
TEST(SwingChainResolve, ALastJointNotBelowTheFirstSwingsNothing)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle chain = AddChild(world, character.Entity, "Crossed", ChainFrom("BraidA_1", "BraidB_1"));
    Resolver resolver;
    resolver.Frames(world, 1);

    EXPECT_EQ(ChainStateOf(world, chain), SwingBindState::NotBelowRoot);
    EXPECT_TRUE(WatchedBonesOf(character).empty());
}

// Two chains at one side place both say so and swing nothing; the other chains of the group stay bound.
TEST(SwingChainResolve, TwoChainsAtOneSidePlaceSwingNothingAndTheRestStayBound)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle first =
        AddChild(world, character.Entity, "Left", ChainFrom("BraidA_1", "BraidA_2", 1, 0));
    const ECS::EntityHandle second = AddChild(world, character.Entity, "Right", ChainFrom("BraidB_1", {}, 1, 0));
    const ECS::EntityHandle third = AddChild(world, character.Entity, "Back", ChainFrom("BraidA_3", {}, 1, 1));
    Resolver resolver;
    resolver.Frames(world, 1);

    EXPECT_EQ(ChainStateOf(world, first), SwingBindState::SharedPlace);
    EXPECT_EQ(ChainStateOf(world, second), SwingBindState::SharedPlace);
    EXPECT_EQ(ChainStateOf(world, third), SwingBindState::Bound);
    EXPECT_EQ(WatchedBonesOf(character), std::vector<uint32>{kBraidA3});
}

// Chains bind by side group, side position and first joint, never in the order of their entities. Each chain is one
// joint, so no two chains share a joint.
TEST(SwingChainResolve, ChainsBindByGroupPositionAndFirstJointNotByEntityOrder)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    AddChild(world, character.Entity, "G2", ChainFrom("BraidB_1", "BraidB_1", 2, 0));
    AddChild(world, character.Entity, "G1P1", ChainFrom("BraidA_2", "BraidA_2", 1, 1));
    AddChild(world, character.Entity, "FreeB", ChainFrom("BraidB_2"));
    AddChild(world, character.Entity, "G1P0", ChainFrom("BraidA_3", {}, 1, 0));
    AddChild(world, character.Entity, "FreeA", ChainFrom("BraidA_1", "BraidA_1"));
    Resolver resolver;
    resolver.Frames(world, 1);

    std::vector<std::vector<uint32>> order;
    for (const Engine::Renderer::SwingResolution& chain : resolver.Resolutions->Chains)
        order.push_back({chain.SideGroup, chain.SidePosition, chain.FirstBone});
    const std::vector<std::vector<uint32>> expected{
        {0, 0, kBraidA1}, {0, 0, kBraidB2}, {1, 0, kBraidA3}, {1, 1, kBraidA2}, {2, 0, kBraidB1}};
    EXPECT_EQ(order, expected);
}

// A removed chain releases its joints and leaves the bone of a socket watched; the last removal clears the watch.
TEST(SwingChainResolve, ARemovedChainLeavesTheBoneOfASocketWatched)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    Components::BoneSocket socket{};
    socket.SetBoneName("Head");
    const ECS::EntityHandle socketEntity = AddChild(world, character.Entity, "Hat", socket);
    const ECS::EntityHandle chain = AddChild(world, character.Entity, "BraidA", ChainFrom("BraidA_1"));
    Resolver resolver;
    resolver.Frames(world, 1);
    ASSERT_EQ(WatchedBonesOf(character), (std::vector<uint32>{kHead, kBraidA1, kBraidA2, kBraidA3}));

    world.DestroyEntityImmediate(chain);
    resolver.Frames(world, 1);
    EXPECT_EQ(WatchedBonesOf(character), std::vector<uint32>{kHead});

    world.DestroyEntityImmediate(socketEntity);
    resolver.Frames(world, 1);
    EXPECT_TRUE(WatchedBonesOf(character).empty());
    EXPECT_EQ(SkeletonStore::Instance().GetRuntime(character.RuntimeId)->WatchedSkeletonId, 0u);
}

// A character destroyed on its own leaves its chains with no character and its runtime with no watch.
TEST(SwingChainResolve, ADestroyedCharacterLeavesItsChainsWithNoCharacter)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle chain = AddChild(world, character.Entity, "BraidA", ChainFrom("BraidA_1"));
    Resolver resolver;
    resolver.Frames(world, 1);
    ASSERT_FALSE(WatchedBonesOf(character).empty());

    world.DestroyEntityImmediate(character.Entity);
    resolver.Frames(world, 1);
    EXPECT_EQ(ChainStateOf(world, chain), SwingBindState::NoCharacter);
    EXPECT_TRUE(WatchedBonesOf(character).empty());
}

// A world with no chain pays one count a frame and resolves no chain or shape; a socket keeps its own pass.
TEST(SwingChainResolve, AWorldWithoutChainsResolvesNoChain)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    Components::BoneSocket socket{};
    socket.SetBoneName("Head");
    AddChild(world, character.Entity, "Hat", socket);
    AddChild(world, character.Entity, "HeadShape", ShapeOn("Head"));
    Resolver resolver;
    resolver.Frames(world, 5);

    EXPECT_EQ(BoneSocketResolveSystemTestAccess::SwingResolveCount(resolver.System), 0u);
    EXPECT_EQ(WatchedBonesOf(character), std::vector<uint32>{kHead});
    EXPECT_EQ(resolver.Resolutions->SwingVersion, 0u);
}

// A settled chain resolves nothing in a frame with no change; an edit resolves again. Neither moves the socket version.
TEST(SwingChainResolve, AnUpdateWithNoChangeResolvesNoChainAndAnEditDoes)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle chain = AddChild(world, character.Entity, "BraidA", ChainFrom("BraidA_1"));
    Resolver resolver;
    resolver.Frames(world, 1);
    const uint64 settled = BoneSocketResolveSystemTestAccess::SwingResolveCount(resolver.System);
    const uint64 swingVersion = resolver.Resolutions->SwingVersion;
    resolver.Frames(world, 3);
    EXPECT_EQ(BoneSocketResolveSystemTestAccess::SwingResolveCount(resolver.System), settled);
    EXPECT_EQ(resolver.Resolutions->SwingVersion, swingVersion);

    world.GetComponentForWrite<SwingChain>(chain)->SetLastBoneName("BraidA_2");
    resolver.Frames(world, 1);
    EXPECT_GT(BoneSocketResolveSystemTestAccess::SwingResolveCount(resolver.System), settled);
    EXPECT_GT(resolver.Resolutions->SwingVersion, swingVersion);
    EXPECT_EQ(WatchedBonesOf(character), (std::vector<uint32>{kBraidA1, kBraidA2}));
    EXPECT_EQ(resolver.Resolutions->Version, 0u) << "a change of chains alone moves no socket version";
}

// Two chains whose runs share a joint, one inside the other, swing nothing; one line names the joint and both chains.
TEST(SwingChainResolve, ChainsThatShareAJointSwingNothingAndOneLineNamesTheJointAndBothChains)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle outer = AddChild(world, character.Entity, "Outer", ChainFrom("BraidA_1"));
    const ECS::EntityHandle inner = AddChild(world, character.Entity, "Inner", ChainFrom("BraidA_3"));
    const ECS::EntityHandle free = AddChild(world, character.Entity, "Free", ChainFrom("BraidB_1"));
    Resolver resolver;
    resolver.Frames(world, 3);
    Logger::Log::Flush();

    EXPECT_EQ(ChainStateOf(world, outer), SwingBindState::SharedJoint);
    EXPECT_EQ(ChainStateOf(world, inner), SwingBindState::SharedJoint);
    EXPECT_EQ(ChainStateOf(world, free), SwingBindState::Bound);
    EXPECT_EQ(WatchedBonesOf(character), (std::vector<uint32>{kBraidB1, kBraidB2}));
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "BraidA_3"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Swing chains 'Outer' and 'Inner' of 'Knight' both swing the joint "
                                                   "'BraidA_3': neither swings. Give each joint one chain."),
              1u);
}

// Two chains on the same run swing nothing, in either order of their entities.
TEST(SwingChainResolve, TwoChainsOnOneRunSwingNothingInEitherEntityOrder)
{
    for (const bool firstIsGrouped : {false, true})
    {
        ECS::World world;
        const Character character = AddCharacter(world);
        const ECS::EntityHandle first =
            AddChild(world, character.Entity, "First", ChainFrom("BraidB_1", {}, firstIsGrouped ? 1u : 0u, 0));
        const ECS::EntityHandle second =
            AddChild(world, character.Entity, "Second", ChainFrom("BraidB_1", {}, firstIsGrouped ? 0u : 1u, 0));
        Resolver resolver;
        resolver.Frames(world, 1);

        EXPECT_EQ(ChainStateOf(world, first), SwingBindState::SharedJoint);
        EXPECT_EQ(ChainStateOf(world, second), SwingBindState::SharedJoint);
        EXPECT_TRUE(WatchedBonesOf(character).empty());
    }
}

// A wrapper between chain and character that is destroyed on its own leaves the chain with no character.
TEST(SwingChainResolve, AWrapperDestroyedAloneLeavesItsChainWithNoCharacter)
{
    ECS::World world;
    Engine::Renderer::EnableBoneSocketLifecycleEvents(world);
    const WrappedChain wrapped = AddWrappedChain(world);
    Resolver resolver;
    resolver.Frames(world, 2);
    ASSERT_EQ(ChainStateOf(world, wrapped.Chain), SwingBindState::Bound);

    world.DestroyEntityImmediate(wrapped.Wrapper);
    resolver.Frames(world, 1);
    EXPECT_EQ(ChainStateOf(world, wrapped.Chain), SwingBindState::NoCharacter);
    EXPECT_TRUE(WatchedBonesOf(wrapped.Body).empty());
}

// A wrapper that loses its Parent, in a world that records no windows, leaves the chain with no character.
TEST(SwingChainResolve, AWrapperThatLosesItsParentInAWorldWithNoWindowsLeavesItsChainWithNoCharacter)
{
    ECS::World world;
    const WrappedChain wrapped = AddWrappedChain(world);
    Resolver resolver;
    resolver.Frames(world, 2);
    ASSERT_EQ(ChainStateOf(world, wrapped.Chain), SwingBindState::Bound);

    world.RemoveComponentImmediate<Components::Parent>(wrapped.Wrapper);
    resolver.Frames(world, 1);
    EXPECT_EQ(ChainStateOf(world, wrapped.Chain), SwingBindState::NoCharacter);
    EXPECT_TRUE(WatchedBonesOf(wrapped.Body).empty());
}

// A model that draws no skinned mesh has no palette to swing: its chain says so in one line and binds when the
// character takes a Skin runtime.
TEST(SwingChainResolve, AModelThatDrawsNoSkinSwingsNothingUntilItHasASkinRuntime)
{
    std::vector<std::string> lines;
    TestLog::ScopedEngineLogCapture capture(&lines, Logger::LogLevel::Warning);
    ECS::World world;
    const Character character = AddCharacter(world, Engine::Renderer::SkeletonRuntimeKind::Pose);
    const ECS::EntityHandle chain = AddChild(world, character.Entity, "BraidA", ChainFrom("BraidA_1"));
    Resolver resolver;
    resolver.Frames(world, 3);
    Logger::Log::Flush();
    EXPECT_EQ(ChainStateOf(world, chain), SwingBindState::NoSkin);
    EXPECT_TRUE(WatchedBonesOf(character).empty());
    EXPECT_EQ(TestLog::CountLinesContaining(lines, "Swing chain 'BraidA' swings nothing: the model of 'Knight' draws no "
                                                   "skinned mesh."),
              1u);
    const uint64 settled = BoneSocketResolveSystemTestAccess::SwingResolveCount(resolver.System);
    resolver.Frames(world, 3);
    EXPECT_EQ(BoneSocketResolveSystemTestAccess::SwingResolveCount(resolver.System), settled) << "NoSkin is no retry";

    // A still model: a skeleton and no runtime.
    world.GetComponentForWrite<Components::SkeletonRef>(character.Entity)->runtimeId = 0;
    resolver.Frames(world, 1);
    EXPECT_EQ(ChainStateOf(world, chain), SwingBindState::NoSkin);

    auto& store = SkeletonStore::Instance();
    const uint32 skin = store.CreateRuntime(world.GetComponent<Components::SkeletonRef>(character.Entity)->skeletonId);
    world.GetComponentForWrite<Components::SkeletonRef>(character.Entity)->runtimeId = skin;
    resolver.Frames(world, 1);
    EXPECT_EQ(ChainStateOf(world, chain), SwingBindState::Bound);
    EXPECT_EQ(store.GetRuntime(skin)->WatchedBones.size(), 3u);
}

// A resolve pass that moves to another world drops the chains of the first and releases their joints.
TEST(SwingChainResolve, ASecondWorldDropsTheChainsOfTheFirst)
{
    ECS::World first;
    const Character character = AddCharacter(first);
    AddChild(first, character.Entity, "BraidA", ChainFrom("BraidA_1"));
    Resolver resolver;
    resolver.Frames(first, 1);
    ASSERT_EQ(resolver.Resolutions->Chains.size(), 1u);
    const uint64 swingVersion = resolver.Resolutions->SwingVersion;

    ECS::World second;
    resolver.Frames(second, 1);
    EXPECT_TRUE(resolver.Resolutions->Chains.empty());
    EXPECT_GT(resolver.Resolutions->SwingVersion, swingVersion);
    EXPECT_TRUE(WatchedBonesOf(character).empty());
}

// A shape that moves to another joint moves its watch; a removed shape takes its joint out of the watch.
TEST(SwingChainResolve, AnEditedOrRemovedShapeMovesItsWatchedJoint)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    AddChild(world, character.Entity, "BraidB", ChainFrom("BraidB_1"));
    const ECS::EntityHandle shape = AddChild(world, character.Entity, "HeadShape", ShapeOn("Head"));
    Resolver resolver;
    resolver.Frames(world, 1);
    ASSERT_EQ(WatchedBonesOf(character), (std::vector<uint32>{kHead, kBraidB1, kBraidB2}));

    world.GetComponentForWrite<SwingShape>(shape)->SetBoneName("Root");
    resolver.Frames(world, 1);
    EXPECT_EQ(WatchedBonesOf(character), (std::vector<uint32>{0u, kBraidB1, kBraidB2}));

    world.DestroyEntityImmediate(shape);
    resolver.Frames(world, 1);
    EXPECT_EQ(WatchedBonesOf(character), (std::vector<uint32>{kBraidB1, kBraidB2}));
}

// A chain moved under another character binds on that character's runtime and leaves the first with no watch. The
// world records windows, as the engine's does: a write of a Parent is in no window.
TEST(SwingChainResolve, AChainMovedToAnotherCharacterBindsThere)
{
    ECS::World world;
    Engine::Renderer::EnableBoneSocketLifecycleEvents(world);
    const Character first = AddCharacter(world);
    const Character second = AddCharacter(world);
    const ECS::EntityHandle chain = AddChild(world, first.Entity, "BraidA", ChainFrom("BraidA_1"));
    Resolver resolver;
    resolver.Frames(world, 1);
    ASSERT_FALSE(WatchedBonesOf(first).empty());

    world.GetComponentForWrite<Components::Parent>(chain)->Entity = second.Entity;
    resolver.Frames(world, 1);
    ASSERT_EQ(resolver.Resolutions->Chains.size(), 1u);
    EXPECT_EQ(resolver.Resolutions->Chains[0].RuntimeId, second.RuntimeId);
    EXPECT_TRUE(WatchedBonesOf(first).empty());
    EXPECT_EQ(WatchedBonesOf(second), (std::vector<uint32>{kBraidA1, kBraidA2, kBraidA3}));
}

// A skeleton written again in place (a model reload) resolves its bound chains again: a joint that is gone unbinds.
TEST(SwingChainResolve, ASkeletonWrittenAgainResolvesItsChains)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle chain = AddChild(world, character.Entity, "BraidA", ChainFrom("BraidA_1"));
    Resolver resolver;
    resolver.Frames(world, 1);
    ASSERT_EQ(ChainStateOf(world, chain), SwingBindState::Bound);

    auto& store = SkeletonStore::Instance();
    const uint32 skeletonId = world.GetComponent<Components::SkeletonRef>(character.Entity)->skeletonId;
    auto* skeleton = store.Get(skeletonId);
    skeleton->BoneNames[kBraidA1] = "Plait_1";
    skeleton->BuildBoneNameLookup();
    store.SkeletonWritten(skeletonId);
    resolver.Frames(world, 1);
    EXPECT_EQ(ChainStateOf(world, chain), SwingBindState::NoBone);
    EXPECT_TRUE(WatchedBonesOf(character).empty());
}

// A disabled chain releases its joints, and binds again when it is enabled.
TEST(SwingChainResolve, ADisabledChainReleasesItsJoints)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle chain = AddChild(world, character.Entity, "BraidA", ChainFrom("BraidA_1"));
    Resolver resolver;
    resolver.Frames(world, 1);
    ASSERT_FALSE(WatchedBonesOf(character).empty());

    world.SetEntityEnabledImmediate(chain, false);
    resolver.Frames(world, 1);
    EXPECT_TRUE(resolver.Resolutions->Chains.empty());
    EXPECT_TRUE(WatchedBonesOf(character).empty());

    world.SetEntityEnabledImmediate(chain, true);
    resolver.Frames(world, 1);
    EXPECT_EQ(WatchedBonesOf(character), (std::vector<uint32>{kBraidA1, kBraidA2, kBraidA3}));
}

// A chain on a humanoid slot waits while the rig loads, then binds on the joint that the rig maps.
TEST_F(SwingChainSlotTests, AChainOnASlotBindsOnTheJointThatTheRigMaps)
{
    const GUID modelGuid = GUID::Generate();
    ECS::World world;
    const Character character = AddCharacter(world, Engine::Renderer::SkeletonRuntimeKind::Skin, modelGuid);
    SwingChain slotChain{};
    slotChain.RootHumanBone = Animation::HumanBone::Head;
    const ECS::EntityHandle chain = AddChild(world, character.Entity, "Ponytail", slotChain);
    Resolver resolver;
    resolver.Frames(world, 1);
    EXPECT_EQ(ChainStateOf(world, chain), SwingBindState::Pending);

    const GUID rigGuid = ModelAsset::DeriveHumanoidRigGuid(modelGuid);
    auto rig = MakeShared<Animation::HumanoidRig>(rigGuid, std::filesystem::path("Synthetic://Rig"));
    Animation::HumanoidBoneMapping mapping{};
    mapping.Canonical = Animation::HumanBone::Head;
    mapping.SourceBoneName = "BraidB_1";
    rig->BoneMapMutable().push_back(mapping);
    EngineCore::GetInstance().GetAssetManager().RegisterLoadedAsset(rigGuid, rig);
    resolver.Frames(world, 1);

    EXPECT_EQ(ChainStateOf(world, chain), SwingBindState::Bound);
    EXPECT_EQ(WatchedBonesOf(character), (std::vector<uint32>{kBraidB1, kBraidB2}));
}

// A skeleton written again resolves chains that are not bound too: two chains whose runs no longer meet both bind.
TEST(SwingChainResolve, ASkeletonWrittenAgainBindsChainsThatNoLongerShareAJoint)
{
    ECS::World world;
    const Character character = AddCharacter(world);
    const ECS::EntityHandle outer = AddChild(world, character.Entity, "Outer", ChainFrom("BraidA_1"));
    const ECS::EntityHandle inner = AddChild(world, character.Entity, "Inner", ChainFrom("BraidA_3"));
    Resolver resolver;
    resolver.Frames(world, 1);
    ASSERT_EQ(ChainStateOf(world, outer), SwingBindState::SharedJoint);

    // BraidA_3 now hangs from Head: the run of Outer ends at BraidA_2.
    auto& store = SkeletonStore::Instance();
    const uint32 skeletonId = world.GetComponent<Components::SkeletonRef>(character.Entity)->skeletonId;
    store.Get(skeletonId)->Parent[kBraidA3] = static_cast<int32>(kHead);
    store.SkeletonWritten(skeletonId);
    resolver.Frames(world, 1);
    EXPECT_EQ(ChainStateOf(world, outer), SwingBindState::Bound);
    EXPECT_EQ(ChainStateOf(world, inner), SwingBindState::Bound);
    EXPECT_EQ(WatchedBonesOf(character), (std::vector<uint32>{kBraidA1, kBraidA2, kBraidA3}));
}
