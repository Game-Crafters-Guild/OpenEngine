// Scene::CopyEntitySubtrees: what a game and the editor get when they copy an entity of a running world.
// EntityDuplicateTests has the runtime state of each component.

#include "AIECS/Components/AiAgent.h"
#include "Components/Animation/SkeletonRef.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/Rendering/Particles.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneEntityTag.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Components.h"
#include "ECS/ECSTemplates.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "Logger/Logger.h"
#include "PhysicsECS/Components/MeshColliderShape.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "PhysicsECS/Components/PhysicsCollider.h"
#include "PhysicsECS/Components/PhysicsColliderOwner.h"
#include "Scene/EntityCopy.h"

#include <gtest/gtest.h>

#include <array>
#include <cstddef>
#include <string>
#include <vector>

namespace GameEngine
{
namespace
{

ECS::EntityHandle MakeNamed(ECS::World& world, const char* name, ECS::EntityHandle parent = {})
{
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::MakeName(name));
    if (parent.IsValid())
        world.AddComponentImmediate(entity, Components::Parent{parent});
    return entity;
}

// As a game writes it: a component that names parts of its own object, and one that is no part of it.
struct CarParts
{
    ECS::EntityHandle Wheels[2]{};
    ECS::EntityHandle Hood{};
    ECS::EntityHandle Driver{};
};

void RegisterCarParts()
{
    ECS::AutoComponentRegistrar<CarParts>::EnsureRegistered();
    static const std::array<ECS::FieldInfo, 3> kFields = {
        ECS::FieldInfo{"Wheels", offsetof(CarParts, Wheels), sizeof(CarParts::Wheels), ECS::FieldTypeId::EntityHandle},
        ECS::FieldInfo{"Hood", offsetof(CarParts, Hood), sizeof(CarParts::Hood), ECS::FieldTypeId::EntityHandle},
        ECS::FieldInfo{"Driver", offsetof(CarParts, Driver), sizeof(CarParts::Driver), ECS::FieldTypeId::EntityHandle},
    };
    ECS::ComponentFieldRegistry::Register(ECS::GetComponentTypeId<CarParts>(), kFields, "CarParts");
}

std::string NameOf(const ECS::World& world, ECS::EntityHandle entity)
{
    return std::string(world.GetComponent<Components::Name>(entity)->View());
}

} // namespace

TEST(EntityCopy, ACopyHasWhatIsBelowTheOriginalAndNotWhatAGeneratorMade)
{
    ECS::World world;
    const ECS::EntityHandle yard = MakeNamed(world, "Yard");
    const ECS::EntityHandle car = MakeNamed(world, "Car", yard);
    const ECS::EntityHandle axle = MakeNamed(world, "Axle", car);
    const ECS::EntityHandle wheel = MakeNamed(world, "Wheel", axle);
    world.SetEntityEnabledImmediate(wheel, false);
    world.AddComponentImmediate(MakeNamed(world, "Generated", car), Components::RuntimeOnlyEntity{});

    const std::vector<ECS::EntityHandle> copies = Scene::CopyEntitySubtrees(world, std::array{car});

    ASSERT_EQ(copies.size(), 1u);
    EXPECT_EQ(NameOf(world, copies[0]), "Car");
    EXPECT_EQ(world.GetComponent<Components::Parent>(copies[0])->Entity, yard);
    const std::vector<ECS::EntityHandle> below = Components::DescendantsOf(world, copies[0]);
    ASSERT_EQ(below.size(), 2u);
    EXPECT_EQ(NameOf(world, below[0]), "Axle");
    EXPECT_EQ(NameOf(world, below[1]), "Wheel");
    EXPECT_NE(below[1], wheel);
    EXPECT_TRUE(world.HasComponent<ECS::Disabled>(below[1]));
    EXPECT_EQ(Components::DescendantsOf(world, car).size(), 3u) << "the original changed";
}

// With one place for both, the lower handle goes first. An original in a slot that was used before has the higher one.
TEST(EntityCopy, ACopyStandsBehindTheOriginal)
{
    for (const bool originalHasAUsedSlot : {false, true})
    {
        SCOPED_TRACE(originalHasAUsedSlot);
        ECS::World world;
        if (originalHasAUsedSlot)
            world.DestroyEntityImmediate(world.CreateEntity());
        const ECS::EntityHandle camera = MakeNamed(world, "Camera");
        world.AddComponentImmediate(camera, Components::HierarchyOrder{0});
        const ECS::EntityHandle next = MakeNamed(world, "Next");
        world.AddComponentImmediate(next, Components::HierarchyOrder{originalHasAUsedSlot ? 10 : 1});

        const std::vector<ECS::EntityHandle> copies = Scene::CopyEntitySubtrees(world, std::array{camera});

        ASSERT_EQ(copies.size(), 1u);
        ASSERT_EQ(copies[0] < camera, originalHasAUsedSlot) << "the handles do not make the case";
        EXPECT_TRUE(Components::PrecedesInHierarchy(world, camera, copies[0]));
        EXPECT_TRUE(Components::PrecedesInHierarchy(world, copies[0], next));
    }
}

// A copy takes the parts that a write of the same tick gave to the original.
TEST(EntityCopy, TwoPartsAndTwoCopiesInOneTick)
{
    ECS::World world;
    ECS::AutoComponentRegistrar<Components::Parent>::EnsureRegistered();
    world.SetParentRelation(ECS::GetComponentTypeId<Components::Parent>(),
                            static_cast<uint32>(offsetof(Components::Parent, Entity)));
    const ECS::EntityHandle car = MakeNamed(world, "Car");
    const ECS::EntityHandle wheel = MakeNamed(world, "Wheel");
    const ECS::EntityHandle bolt = MakeNamed(world, "Bolt");
    EXPECT_EQ(Components::DescendantsOf(world, Scene::CopyEntitySubtrees(world, std::array{car}).at(0)).size(), 0u);

    world.AddComponentImmediate(wheel, Components::Parent{car});
    EXPECT_EQ(Components::DescendantsOf(world, Scene::CopyEntitySubtrees(world, std::array{car}).at(0)).size(), 1u);

    world.AddComponentImmediate(bolt, Components::Parent{wheel});
    const std::vector<ECS::EntityHandle> below =
        Components::DescendantsOf(world, Scene::CopyEntitySubtrees(world, std::array{car}).at(0));
    ASSERT_EQ(below.size(), 2u);
    EXPECT_EQ(NameOf(world, below[0]), "Wheel");
    EXPECT_EQ(NameOf(world, below[1]), "Bolt");
}

TEST(EntityCopy, ACopyOfAnObjectOfTheSceneHasNoIdentityUntilASave)
{
    ECS::World world;
    const ECS::EntityHandle car = MakeNamed(world, "Car");
    const ECS::EntityHandle wheel = MakeNamed(world, "Wheel", car);
    const ECS::EntityHandle other = MakeNamed(world, "Other");
    world.AddComponentImmediate(car, Components::MakeSceneEntityTag("car"));
    world.AddComponentImmediate(wheel, Components::MakeSceneEntityTag("wheel"));
    world.AddComponentImmediate(other, Components::MakeSceneEntityTag("other"));

    const std::vector<ECS::EntityHandle> copies = Scene::CopyEntitySubtrees(world, std::array{car});

    ASSERT_EQ(copies.size(), 1u);
    EXPECT_FALSE(world.HasComponent<Components::SceneEntityTag>(copies[0]));
    const std::vector<ECS::EntityHandle> below = Components::DescendantsOf(world, copies[0]);
    ASSERT_EQ(below.size(), 1u);
    EXPECT_FALSE(world.HasComponent<Components::SceneEntityTag>(below[0]));
    EXPECT_EQ(world.GetComponent<Components::SceneEntityTag>(car)->View(), "car");
    EXPECT_EQ(world.GetComponent<Components::SceneEntityTag>(wheel)->View(), "wheel");
    EXPECT_EQ(world.GetComponent<Components::SceneEntityTag>(other)->View(), "other");
}

// Else the wheels of the first car turn when the second one drives.
TEST(EntityCopy, AComponentThatNamesAPartOfItsObjectNamesThePartOfTheCopy)
{
    RegisterCarParts();
    ECS::World world;
    const ECS::EntityHandle driver = MakeNamed(world, "Driver");
    const ECS::EntityHandle car = MakeNamed(world, "Car");
    const ECS::EntityHandle left = MakeNamed(world, "Left", car);
    const ECS::EntityHandle axle = MakeNamed(world, "Axle", car);
    const ECS::EntityHandle right = MakeNamed(world, "Right", axle);
    world.AddComponentImmediate(car, CarParts{{left, right}, axle, driver});

    const std::vector<ECS::EntityHandle> copies = Scene::CopyEntitySubtrees(world, std::array{car});

    ASSERT_EQ(copies.size(), 1u);
    const auto* parts = world.GetComponent<CarParts>(copies[0]);
    ASSERT_NE(parts, nullptr);
    const auto expectOwn = [&](ECS::EntityHandle part, const char* name)
    {
        ASSERT_TRUE(world.IsValid(part));
        EXPECT_EQ(NameOf(world, part), name);
        EXPECT_TRUE(Components::IsDescendantOf(world, part, copies[0])) << name;
    };
    expectOwn(parts->Wheels[0], "Left");
    expectOwn(parts->Wheels[1], "Right");
    expectOwn(parts->Hood, "Axle");
    EXPECT_EQ(parts->Driver, driver) << "an entity outside of the copied tree";
    EXPECT_EQ(world.GetComponent<CarParts>(car)->Wheels[1], right) << "the original changed";
}

// Else the sparks of the copy come out of the fire of the original.
TEST(EntityCopy, AnEmitterOfACopySpawnsFromTheEmitterBelowIt)
{
    ECS::World world;
    const ECS::EntityHandle camp = MakeNamed(world, "Camp");
    const ECS::EntityHandle fire = MakeNamed(world, "Fire");
    const ECS::EntityHandle sparks = MakeNamed(world, "Sparks", fire);
    Components::ParticleEmitter3D emitter{};
    emitter.SubEmitters[1].Emitter = sparks;
    emitter.Targets[0].Entity = camp;
    emitter.Targets[2].Entity = fire;
    world.AddComponentImmediate(fire, emitter);

    const std::vector<ECS::EntityHandle> copies = Scene::CopyEntitySubtrees(world, std::array{fire});

    ASSERT_EQ(copies.size(), 1u);
    const std::vector<ECS::EntityHandle> below = Components::DescendantsOf(world, copies[0]);
    ASSERT_EQ(below.size(), 1u);
    const auto* copied = world.GetComponent<Components::ParticleEmitter3D>(copies[0]);
    ASSERT_NE(copied, nullptr);
    EXPECT_EQ(copied->SubEmitters[1].Emitter, below[0]);
    EXPECT_EQ(copied->Targets[0].Entity, camp);
    EXPECT_EQ(copied->Targets[2].Entity, copies[0]);
    EXPECT_FALSE(copied->SubEmitters[0].Emitter.IsValid());
}

// The helmet is no longer below the knight, and the first root of the two. It still moves with the skeleton of its knight.
TEST(EntityCopy, APartOfASkinnedModelNamesTheCopiedModelInAnyOrderOfTheRoots)
{
    ECS::World world;
    const ECS::EntityHandle helmet = MakeNamed(world, "Helmet");
    const ECS::EntityHandle camp = MakeNamed(world, "Camp");
    const ECS::EntityHandle knight = MakeNamed(world, "Knight", camp);
    Components::SkeletonRef skeleton{};
    skeleton.runtimeId = 77; // no live runtime: the copy gets none, and its owner is still the question
    skeleton.ownerMode = Components::SkeletonInstanceOwner::Entity;
    skeleton.instanceOwner = knight;
    world.AddComponentImmediate(helmet, skeleton);

    const std::vector<ECS::EntityHandle> copies = Scene::CopyEntitySubtrees(world, std::array{helmet, camp});

    ASSERT_EQ(copies.size(), 2u);
    const std::vector<ECS::EntityHandle> below = Components::DescendantsOf(world, copies[1]);
    ASSERT_EQ(below.size(), 1u);
    EXPECT_EQ(world.GetComponent<Components::SkeletonRef>(copies[0])->instanceOwner, below[0]);
}

// Else the lid of the copied chest stays a collider of the first chest, and the copy falls without it.
TEST(EntityCopy, AColliderBelowACopiedBodyBelongsToTheCopiedBody)
{
    ECS::World world;
    const ECS::EntityHandle chest = MakeNamed(world, "Chest");
    const ECS::EntityHandle lid = MakeNamed(world, "Lid", chest);
    world.AddComponentImmediate(lid, Components::PhysicsColliderOwner{chest});

    const std::vector<ECS::EntityHandle> copies = Scene::CopyEntitySubtrees(world, std::array{chest});

    ASSERT_EQ(copies.size(), 1u);
    const std::vector<ECS::EntityHandle> below = Components::DescendantsOf(world, copies[0]);
    ASSERT_EQ(below.size(), 1u);
    EXPECT_EQ(world.GetComponent<Components::PhysicsColliderOwner>(below[0])->body, copies[0]);
    EXPECT_EQ(world.GetComponent<Components::PhysicsColliderOwner>(lid)->body, chest);
}

// Else a copied squad decides with what the first squad saw.
TEST(EntityCopy, TheAgentsOfACopiedGroupAreInTheCopiedGroup)
{
    ECS::World world;
    const ECS::EntityHandle village = MakeNamed(world, "Village");
    const ECS::EntityHandle squad = MakeNamed(world, "Squad");
    const ECS::EntityHandle scout = MakeNamed(world, "Scout", squad);
    const ECS::EntityHandle guide = MakeNamed(world, "Guide", squad);
    Components::AiAgent agent{};
    agent.Cadence = 7;
    agent.DecideWithGroup = true;
    agent.Group = squad;
    world.AddComponentImmediate(scout, agent);
    agent.Group = village;
    world.AddComponentImmediate(guide, agent);

    const std::vector<ECS::EntityHandle> copies = Scene::CopyEntitySubtrees(world, std::array{squad});

    ASSERT_EQ(copies.size(), 1u);
    const std::vector<ECS::EntityHandle> below = Components::DescendantsOf(world, copies[0]);
    ASSERT_EQ(below.size(), 2u);
    for (const ECS::EntityHandle entity : below)
    {
        const auto* copied = world.GetComponent<Components::AiAgent>(entity);
        ASSERT_NE(copied, nullptr);
        EXPECT_EQ(copied->Group, NameOf(world, entity) == "Scout" ? copies[0] : village) << NameOf(world, entity);
        EXPECT_EQ(copied->Cadence, 7u);
        EXPECT_TRUE(copied->DecideWithGroup);
    }
    EXPECT_EQ(world.GetComponent<Components::AiAgent>(scout)->Group, squad);
}

// A copy of the bytes alone names the body of the original: both follow it, and the end of one takes it from the other.
TEST(EntityCopy, ACopyNamesNoPhysicsBodyOfTheOriginal)
{
    ECS::World world;
    const ECS::EntityHandle crate = MakeNamed(world, "Crate");
    Components::PhysicsBody simulated{};
    simulated.body = Physics::BodyHandle{7, 1};
    simulated.initialized = true;
    simulated.gravityScale = 0.5f;
    world.AddComponentImmediate(crate, simulated);

    const std::vector<ECS::EntityHandle> copies = Scene::CopyEntitySubtrees(world, std::array{crate});

    ASSERT_EQ(copies.size(), 1u);
    const auto* copied = world.GetComponent<Components::PhysicsBody>(copies[0]);
    ASSERT_NE(copied, nullptr);
    EXPECT_FALSE(copied->body.IsValid());
    EXPECT_FALSE(copied->initialized);
    EXPECT_EQ(copied->gravityScale, 0.5f);
    EXPECT_TRUE(world.GetComponent<Components::PhysicsBody>(crate)->body.IsValid());
}

// Its owner frees the mesh with the original, and the copy would fall through the ground from then on.
TEST(EntityCopy, ACopyNamesNoColliderMeshOfTheOriginal)
{
    ECS::World world;
    const ECS::EntityHandle ramp = MakeNamed(world, "Ramp");
    const Components::MeshColliderShape built{GenerationalVector::Handle(3, 1), GenerationalVector::Handle(3, 1)};
    world.AddComponentImmediate(ramp, built);

    const std::vector<ECS::EntityHandle> copies = Scene::CopyEntitySubtrees(world, std::array{ramp});

    ASSERT_EQ(copies.size(), 1u);
    EXPECT_FALSE(world.HasComponent<Components::MeshColliderShape>(copies[0]));
    EXPECT_TRUE(world.HasComponent<Components::PhysicsCollider>(copies[0]));
    EXPECT_EQ(*world.GetComponent<Components::MeshColliderShape>(ramp), built);
}

// The scene opened while the game module was not built. "enemy" can be a reference to the object with that id, and it can
// be a word of the game, so the text stays and the copy says so.
TEST(EntityCopy, ACopyOfAnUnknownComponentKeepsItsTextAndWarnsOnceWhenItNamesACopiedObject)
{
    ECS::World world;
    const ECS::EntityHandle camp = MakeNamed(world, "Camp");
    const ECS::EntityHandle enemy = MakeNamed(world, "Enemy", camp);
    world.AddComponentImmediate(camp, Components::MakeSceneEntityTag("camp"));
    world.AddComponentImmediate(enemy, Components::MakeSceneEntityTag("enemy"));
    ECS::UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    store.Add(enemy, ECS::PreservedComponent{"Team",
                                             {{"Tag", "\"enemy\""}, {"Base", "\"camp\""}, {"Speed", "3"}},
                                             {{"enemy", enemy}, {"camp", camp}}});
    std::vector<std::string> log;
    const TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);

    // The camp first: the copy of the enemy stands in the camp too.
    const std::vector<ECS::EntityHandle> campCopy = Scene::CopyEntitySubtrees(world, std::array{camp});
    const std::vector<ECS::EntityHandle> enemyCopy = Scene::CopyEntitySubtrees(world, std::array{enemy});

    Logger::Log::Flush();
    ASSERT_EQ(log.size(), 2u);
    EXPECT_NE(log[0].find("Team.Tag = \"enemy\" and 1 more like it, because"), std::string::npos) << log[0];
    EXPECT_NE(log[1].find("the copy of 'Enemy' keeps the line Team.Tag = \"enemy\", because"), std::string::npos)
        << log[1];
    ASSERT_EQ(enemyCopy.size(), 1u);
    ASSERT_EQ(campCopy.size(), 1u);
    const ECS::PreservedComponent* kept = store.FindComponent(enemyCopy[0], "Team");
    ASSERT_NE(kept, nullptr);
    EXPECT_EQ(kept->Props[0].second, "\"enemy\"");
}

TEST(EntityCopy, ACopyOfAnUnknownComponentThatNamesNoCopiedObjectIsSilent)
{
    ECS::World world;
    const ECS::EntityHandle camp = MakeNamed(world, "Camp");
    world.AddComponentImmediate(camp, Components::MakeSceneEntityTag("camp"));
    const ECS::EntityHandle enemy = MakeNamed(world, "Enemy");
    world.GetUnresolvedComponents().Add(enemy, ECS::PreservedComponent{"Team", {{"Base", "\"camp\""}}, {{"camp", camp}}});
    std::vector<std::string> log;
    const TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);

    EXPECT_EQ(Scene::CopyEntitySubtrees(world, std::array{enemy}).size(), 1u);

    Logger::Log::Flush();
    EXPECT_TRUE(log.empty()) << log.front();
}

TEST(EntityCopy, ARefusedCopyLeavesNothingInTheWorld)
{
    ECS::World world;
    const ECS::EntityHandle crate = MakeNamed(world, "Crate");
    const ECS::EntityHandle gone = MakeNamed(world, "Gone");
    world.DestroyEntityImmediate(gone);

    EXPECT_TRUE(Scene::CopyEntitySubtrees(world, std::array{crate, gone}).empty());
    EXPECT_EQ(world.GetEntityCount(), 1u);
}

} // namespace GameEngine
