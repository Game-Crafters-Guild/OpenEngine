// The target slots of an emitter over an ECS world: which entity a stack's processors follow, where the simulation
// takes it from, and when a slot has nothing to follow.

#include "Components/Rendering/Particles.h"
#include "Components/Transform.h"
#include "Components/TransformHistoryCut.h"
#include "ECS/ECSTemplates.h"
#include "ParticleSimulationTestSupport.h"
#include "Particles/Systems/ParticleSimulationSystem.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <string>

using namespace GameEngine;
using namespace GameEngine::Components;
using namespace GameEngine::Testing;
using GameEngine::Particles::MissingParticleTargets;
using GameEngine::Particles::ParticleSimulationSystem;
using GameEngine::Particles::ParticleUpdateEnd;
using Mathematics::Vector3;
using Mathematics::WorldPosition;

namespace
{
constexpr float kFrame = 1.0f / 30.0f;
// 300 km from the world origin a 32-bit world position has a step of 31.25 mm.
constexpr double kFarFromOrigin = 300000.0;

// One tick of this pull gives a particle at rest a speed of 1.
const std::string kFollowFirst =
    R"(,{"type":"attract","id":3,"stage":"update","parameters":{"anchor":"target1","radius":50,)"
    R"("strength":{"mode":"constant","value":30}}})";

// Ends every particle within 1 unit of the entity in slot 1.
const std::string kEndAtFirst =
    R"(,{"type":"collision","id":3,"stage":"update","parameters":{"source":"sphere","anchor":"target1",)"
    R"("sphereRadius":1,"radius":0,"killOnContact":true}})";

// Sets the size to the distance to the entity in slot 1, up to 10 units.
const std::string kSizeByDistance =
    R"(,{"type":"property","id":3,"stage":"update","parameters":{"target":"size","operation":"set",)"
    R"("input":{"driver":"distanceToTarget1","minimum":0,"maximum":10},)"
    R"("value":[{"mode":"curve","curve":[{"time":0,"value":0},{"time":1,"value":10}]}]}})";

class ParticleTargetTest : public ParticleSimulationSystemTest
{
  protected:
    ECS::World World;

    ECS::EntityHandle AddPlace(const WorldPosition& position)
    {
        const auto entity = World.CreateEntity();
        World.AddComponentImmediate(entity, WorldTransform{.Position = position});
        return entity;
    }

    void Move(ECS::EntityHandle entity, const WorldPosition& position)
    {
        World.GetComponentForWrite<WorldTransform>(entity)->Position = position;
    }

    void SetTarget(ECS::EntityHandle emitter, uint32 slot, ECS::EntityHandle entity)
    {
        World.GetComponentForWrite<ParticleEmitter3D>(emitter)->Targets[slot].Entity = entity;
    }

    uint32 Missing(const ParticleSimulationSystem& system, ECS::EntityHandle emitter)
    {
        return MissingParticleTargets(World, *World.GetComponent<ParticleEmitter3D>(emitter),
                                      *Emitter(system, emitter).Stack);
    }

    // The velocity of the emitter's first particle after its first pull.
    static Vector3 FirstVelocity(const ParticleSimulationSystem& system, ECS::EntityHandle emitter)
    {
        return Emitter(system, emitter).Simulation.Channels().Velocities()[0];
    }
};
} // namespace

TEST_F(ParticleTargetTest, TwoEmittersOfOneStackFollowTheirOwnEntities)
{
    const auto stack = AddStack(StackJson(10.0f, Burst(1) + kFollowFirst));
    const auto left = AddEmitterOf(World, stack);
    const auto right = AddEmitterOf(World, stack);
    SetTarget(left, 0, AddPlace({-5.0, 0.0, 0.0}));
    SetTarget(right, 0, AddPlace({5.0, 0.0, 0.0}));
    ParticleSimulationSystem system(NewState());
    system.Update(World, kFrame);
    system.Update(World, kFrame);
    EXPECT_NEAR(FirstVelocity(system, left).x, -1.0f, 1e-4f);
    EXPECT_NEAR(FirstVelocity(system, right).x, 1.0f, 1e-4f);
    EXPECT_EQ(Missing(system, left), 0u);
}

TEST_F(ParticleTargetTest, ASlotWithNothingToFollowIsMissingAndPullsNothing)
{
    const auto stack = AddStack(StackJson(10.0f, Burst(1) + kFollowFirst));
    const auto gone = AddPlace({5.0, 0.0, 0.0});
    World.DestroyEntityImmediate(gone);
    const auto off = AddPlace({5.0, 0.0, 0.0});
    ECS::Entity(&World, off).SetEnabled(false);
    // An entity whose Transform no hierarchy update has resolved has no place yet.
    const auto unplaced = AddPlace({5.0, 0.0, 0.0});
    World.AddComponentImmediate(unplaced, Transform{});
    ASSERT_EQ(World.GetComponent<WorldTransform>(unplaced)->Version, 0u);
    const auto placeless = World.CreateEntity();
    for (const ECS::EntityHandle entity : {ECS::EntityHandle{}, gone, off, unplaced, placeless})
    {
        SCOPED_TRACE(entity.ToString());
        const auto emitter = AddEmitterOf(World, stack);
        SetTarget(emitter, 0, entity);
        // A slot that the stack does not name is not missed.
        SetTarget(emitter, 1, gone);
        ParticleSimulationSystem system(NewState());
        for (int frame = 0; frame < 5; ++frame)
            system.Update(World, kFrame);
        EXPECT_EQ(Missing(system, emitter), 1u);
        ASSERT_EQ(Emitter(system, emitter).Simulation.Count(), 1u);
        EXPECT_EQ(FirstVelocity(system, emitter).Length(), 0.0f);
    }
}

TEST_F(ParticleTargetTest, ATargetSwitchedOffInFlightLetsGoAndPullsAgainWhenOn)
{
    const auto emitter = AddEmitterOf(World, AddStack(StackJson(10.0f, Burst(1) + kFollowFirst)));
    const auto hand = AddPlace({20.0, 0.0, 0.0});
    SetTarget(emitter, 0, hand);
    ParticleSimulationSystem system(NewState());
    system.Update(World, kFrame);
    system.Update(World, kFrame);
    ASSERT_NEAR(FirstVelocity(system, emitter).x, 1.0f, 1e-4f);
    ECS::Entity(&World, hand).SetEnabled(false);
    system.Update(World, kFrame);
    EXPECT_NEAR(FirstVelocity(system, emitter).x, 1.0f, 1e-4f);
    ECS::Entity(&World, hand).SetEnabled(true);
    system.Update(World, kFrame);
    EXPECT_NEAR(FirstVelocity(system, emitter).x, 2.0f, 1e-4f);
}

TEST_F(ParticleTargetTest, ADistanceFollowsTheEntityAndReadsAsFarWithoutOne)
{
    const auto stack = AddStack(StackJson(10.0f, Burst(1) + kSizeByDistance));
    const auto emitter = AddEmitterOf(World, stack);
    const auto hand = AddPlace({3.0, 4.0, 0.0});
    SetTarget(emitter, 0, hand);
    ParticleSimulationSystem system(NewState());
    const auto sizeNow = [&]
    {
        system.Update(World, kFrame);
        const auto& simulation = Emitter(system, emitter).Simulation;
        return simulation.Count() == 1 ? simulation.Channels().Sizes()[0] : -1.0f;
    };
    system.Update(World, kFrame);
    EXPECT_NEAR(sizeNow(), 5.0f, 1e-4f);
    EXPECT_EQ(Missing(system, emitter), 0u);
    Move(hand, {0.0, 2.0, 0.0});
    EXPECT_NEAR(sizeNow(), 2.0f, 1e-4f);
    ECS::Entity(&World, hand).SetEnabled(false);
    EXPECT_NEAR(sizeNow(), 10.0f, 1e-4f);
    EXPECT_EQ(Missing(system, emitter), 1u);
}

TEST_F(ParticleTargetTest, AStackThatNamesNoSlotTakesNoPlaceOfAnEntity)
{
    const auto plain = AddEmitterOf(World, AddStack(StackJson(10.0f, Burst(1))));
    const auto measuring = AddEmitterOf(World, AddStack(StackJson(10.0f, Burst(1) + kSizeByDistance)));
    for (uint32 slot = 0; slot < ParticleMaxTargets; ++slot)
        for (const auto emitter : {plain, measuring})
            SetTarget(emitter, slot, AddPlace({1.0, 0.0, 0.0}));
    ParticleSimulationSystem system(NewState());
    system.Update(World, kFrame);
    const auto placed = [&](ECS::EntityHandle emitter)
    {
        const auto& targets = Emitter(system, emitter).Targets;
        return std::count_if(targets.begin(), targets.end(), [](const auto& target)
                             { return target.IsSet; });
    };
    EXPECT_EQ(placed(plain), 0);
    EXPECT_EQ(placed(measuring), 1);
}

TEST_F(ParticleTargetTest, ATargetInTheNextSectorFarOutIsExactlyWhereItIs)
{
    // The emitter and its target have a sector's edge between them, 300 km from the world origin.
    const double edge = (std::floor(kFarFromOrigin / Mathematics::kWorldSectorSize) + 0.5) * Mathematics::kWorldSectorSize;
    const WorldPosition emitterPlace{edge - 0.98, 0.0, 0.0};
    const WorldPosition beyondReach{edge + 0.03, 0.0, 0.0};
    const WorldPosition withinReach{edge + 0.01, 0.0, 0.0};
    for (const WorldPosition& place : {beyondReach, withinReach})
        ASSERT_NE(emitterPlace.FrameAnchor(), place.FrameAnchor());
    const auto emitter = AddEmitterOf(World, AddStack(StackJson(10.0f, Burst(1) + kEndAtFirst)));
    Move(emitter, emitterPlace);
    const auto hand = AddPlace(beyondReach);
    SetTarget(emitter, 0, hand);
    ParticleSimulationSystem system(NewState());
    system.Update(World, kFrame);
    system.Update(World, kFrame);
    EXPECT_EQ(Emitter(system, emitter).Simulation.Count(), 1u) << "the hand is 1.01 away";
    Move(hand, withinReach);
    system.Update(World, kFrame);
    EXPECT_EQ(Emitter(system, emitter).Simulation.Count(), 0u) << "the hand is 0.99 away";
}

// The emitters can simulate until the first reader of their results, while other systems run. The place of the entity is
// taken at the start of the update, so a move or the end of the entity in that time changes nothing.
TEST_F(ParticleTargetTest, TheEntityPullsFromItsPlaceAtTheStartOfTheUpdate)
{
    const auto stack = AddStack(StackJson(10.0f, Burst(1) + kFollowFirst));
    const auto towardMoved = AddEmitterOf(World, stack);
    const auto towardDestroyed = AddEmitterOf(World, stack);
    const auto moved = AddPlace({5.0, 0.0, 0.0});
    const auto destroyed = AddPlace({5.0, 0.0, 0.0});
    SetTarget(towardMoved, 0, moved);
    SetTarget(towardDestroyed, 0, destroyed);
    ParticleSimulationSystem system(NewState(), ParticleUpdateEnd::AtFirstReader);
    system.Update(World, kFrame);
    system.EndUpdate(World);

    system.Update(World, kFrame);
    ASSERT_TRUE(system.State()->IsUpdatePending()) << "positive control: the emitters simulate after the changes";
    Move(moved, {-5.0, 0.0, 0.0});
    World.DestroyEntityImmediate(destroyed);
    system.EndUpdate(World);
    ASSERT_EQ(system.State()->LastJoin.UnitsOnCaller, 2u) << "positive control: the join simulates both emitters";
    EXPECT_NEAR(FirstVelocity(system, towardMoved).x, 1.0f, 1e-4f);
    EXPECT_NEAR(FirstVelocity(system, towardDestroyed).x, 1.0f, 1e-4f);
}

// Read late, the distance is 2 after the move, and as far as the curve goes after the end of the entity.
TEST_F(ParticleTargetTest, ADistanceIsToThePlaceAtTheStartOfTheUpdate)
{
    const auto emitter = AddEmitterOf(World, AddStack(StackJson(10.0f, Burst(1) + kSizeByDistance)));
    const auto hand = AddPlace({3.0, 4.0, 0.0});
    SetTarget(emitter, 0, hand);
    ParticleSimulationSystem system(NewState(), ParticleUpdateEnd::AtFirstReader);
    system.Update(World, kFrame);
    system.EndUpdate(World);

    system.Update(World, kFrame);
    Move(hand, {0.0, 2.0, 0.0});
    World.DestroyEntityImmediate(hand);
    system.EndUpdate(World);
    ASSERT_EQ(system.State()->LastJoin.UnitsOnCaller, 1u) << "positive control: the emitter simulates after the change";
    const auto& simulation = Emitter(system, emitter).Simulation;
    ASSERT_EQ(simulation.Count(), 1u);
    EXPECT_NEAR(simulation.Channels().Sizes()[0], 5.0f, 1e-4f);
}

// In one long frame the sphere goes over the particle, unless the target jumps past it.
TEST_F(ParticleTargetTest, AJumpAndAnotherEntityInTheSlotSkipTheWayBetween)
{
    constexpr float kFourTicks = 4.0f * kFrame;
    enum class Change
    {
        Motion,
        Cut,
        OtherEntity
    };
    for (const Change change : {Change::Motion, Change::Cut, Change::OtherEntity})
    {
        SCOPED_TRACE(static_cast<int>(change));
        const auto emitter = AddEmitterOf(World, AddStack(StackJson(10.0f, Burst(1) + kEndAtFirst)));
        const auto hand = AddPlace({-4.0, 0.0, 0.0});
        SetTarget(emitter, 0, hand);
        ParticleSimulationSystem system(NewState());
        system.Update(World, kFrame);
        ASSERT_EQ(Emitter(system, emitter).Simulation.Count(), 1u);
        if (change == Change::OtherEntity)
            SetTarget(emitter, 0, AddPlace({4.0, 0.0, 0.0}));
        else
            Move(hand, {4.0, 0.0, 0.0});
        if (change == Change::Cut)
            World.AddComponentImmediate(hand, TransformHistoryCut{});
        system.Update(World, kFourTicks);
        EXPECT_EQ(Emitter(system, emitter).Simulation.Count(), change == Change::Motion ? 0u : 1u);
    }
}
