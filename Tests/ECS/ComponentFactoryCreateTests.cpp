// ComponentFactory::Create returns true only when the entity holds the component after the call.
// A type that the ECS has no handler for, or a creator that adds nothing, makes it return false.
// A second registration of a type replaces the bytes that Create adds, and a purge of its module removes them.

#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/World.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

using namespace GameEngine::ECS;

namespace
{
// No handler registers this type id: the factory has its default bytes, but the ECS cannot hold it.
constexpr ComponentTypeId kTypeWithNoHandler = 0x7311'0000'0000'0001ull;
} // namespace

TEST(ComponentFactoryCreate, AddsTheDefaultsOfAnAddableTypeThatHasAHandler)
{
    const ComponentTypeId id = ComponentRegistry::RegisterBlobComponent("ComponentFactoryCreateTest::Handled", 8);
    const std::uint32_t defaults[2] = {7u, 9u};
    ComponentFactory::RegisterDefaultBytes(id, defaults, sizeof(defaults), /*addable=*/true);
    World world(nullptr);
    const EntityHandle entity = world.CreateEntity();

    EXPECT_TRUE(ComponentFactory::Create(world, entity, id));

    std::vector<std::uint8_t> bytes;
    ASSERT_TRUE(world.CaptureComponentBytes(entity, id, bytes));
    ASSERT_EQ(bytes.size(), sizeof(defaults));
    EXPECT_EQ(std::memcmp(bytes.data(), defaults, sizeof(defaults)), 0);
}

TEST(ComponentFactoryCreate, ReturnsFalseAndAddsNothingForAnAddableTypeWithNoHandler)
{
    const std::uint32_t defaults[2] = {};
    ComponentFactory::RegisterDefaultBytes(kTypeWithNoHandler, defaults, sizeof(defaults), /*addable=*/true);
    World world(nullptr);
    const EntityHandle entity = world.CreateEntity();

    EXPECT_FALSE(ComponentFactory::Create(world, entity, kTypeWithNoHandler));
    EXPECT_FALSE(world.HasComponent(entity, kTypeWithNoHandler));
}

TEST(ComponentFactoryCreate, ReturnsFalseWhenTheCreatorAddsNothing)
{
    const ComponentTypeId id = ComponentRegistry::RegisterBlobComponent("ComponentFactoryCreateTest::Refused", 4);
    ComponentFactory::Register(id, [](World&, EntityHandle) { return false; });
    World world(nullptr);
    const EntityHandle entity = world.CreateEntity();

    EXPECT_FALSE(ComponentFactory::Create(world, entity, id));
    EXPECT_FALSE(world.HasComponent(entity, id));
}

TEST(ComponentFactoryCreate, AddsTheBytesOfTheLastRegistration)
{
    const ComponentTypeId id = ComponentRegistry::RegisterBlobComponent("ComponentFactoryCreateTest::Reloaded", 8);
    const std::uint32_t before[2] = {1u, 2u};
    const std::uint32_t after[2] = {3u, 4u};
    ComponentFactory::RegisterDefaultBytes(id, before, sizeof(before), /*addable=*/true);
    ComponentFactory::RegisterDefaultBytes(id, after, sizeof(after), /*addable=*/true);
    World world(nullptr);
    const EntityHandle entity = world.CreateEntity();

    ASSERT_TRUE(ComponentFactory::Create(world, entity, id));
    std::vector<std::uint8_t> bytes;
    ASSERT_TRUE(world.CaptureComponentBytes(entity, id, bytes));
    ASSERT_EQ(bytes.size(), sizeof(after));
    EXPECT_EQ(std::memcmp(bytes.data(), after, sizeof(after)), 0);
}

TEST(ComponentFactoryPurge, AModuleThatLeavesTakesItsTypesOutOfTheAddMenu)
{
    constexpr ComponentTypeId kOfModule = 0x7311'0000'0000'0002ull;
    constexpr ComponentTypeId kOfLaterLoad = 0x7311'0000'0000'0003ull;
    constexpr ComponentTypeId kOfEngine = 0x7311'0000'0000'0004ull;
    const std::uint32_t defaults = 1u;
    ComponentFactory::RegisterDefaultBytes(kOfEngine, &defaults, sizeof(defaults), /*addable=*/true);
    {
        const ActiveRegistrationModuleScope stamp("FactoryPurge", 1);
        ComponentFactory::RegisterDefaultBytes(kOfModule, &defaults, sizeof(defaults), /*addable=*/true);
        ComponentFactory::RegisterDefaultBytes(kOfLaterLoad, &defaults, sizeof(defaults), /*addable=*/true);
    }
    {
        const ActiveRegistrationModuleScope stamp("FactoryPurge", 2);
        ComponentFactory::RegisterDefaultBytes(kOfLaterLoad, &defaults, sizeof(defaults), /*addable=*/true);
    }

    EXPECT_EQ(ComponentFactory::PurgeModuleTypes("FactoryPurge", 1), 1u);

    const std::vector<ComponentTypeId> listed = ComponentFactory::RegisteredTypes();
    EXPECT_EQ(std::ranges::count(listed, kOfModule), 0);
    EXPECT_FALSE(ComponentFactory::Has(kOfModule));
    EXPECT_EQ(std::ranges::count(listed, kOfLaterLoad), 1);
    EXPECT_EQ(std::ranges::count(listed, kOfEngine), 1);

    {
        const ActiveRegistrationModuleScope stamp("FactoryPurge", 3);
        ComponentFactory::RegisterDefaultBytes(kOfModule, &defaults, sizeof(defaults), /*addable=*/true);
    }
    EXPECT_EQ(ComponentFactory::PurgeModuleTypes("FactoryPurge", 3), 1u) << "the module came back without its type";
    EXPECT_FALSE(ComponentFactory::Has(kOfModule));
    ComponentFactory::UnregisterForTests(kOfLaterLoad);
    ComponentFactory::UnregisterForTests(kOfEngine);
}

// A module that is the first to name an engine component in a World records its default bytes again.
TEST(ComponentFactoryPurge, AnEngineTypeStaysInTheAddMenuWhenAModuleThatNamedItLeaves)
{
    constexpr ComponentTypeId kOfEngine = 0x7311'0000'0000'0005ull;
    const std::uint32_t defaults = 1u;
    ComponentFactory::RegisterDefaultBytes(kOfEngine, &defaults, sizeof(defaults), /*addable=*/true);
    {
        const ActiveRegistrationModuleScope stamp("FactoryPurgeOfEngineType", 1);
        ComponentFactory::RegisterDefaultBytes(kOfEngine, &defaults, sizeof(defaults), /*addable=*/false);
    }

    EXPECT_EQ(ComponentFactory::PurgeModuleTypes("FactoryPurgeOfEngineType", 1), 0u);
    EXPECT_EQ(std::ranges::count(ComponentFactory::RegisteredTypes(), kOfEngine), 1);
    ComponentFactory::UnregisterForTests(kOfEngine);
}

// A module can have a rule for the default values of an engine component. Only that rule leaves with the module.
TEST(ComponentFactoryPurge, AnEngineTypeKeepsItsDefaultValuesWhenAModuleWithARuleForItLeaves)
{
    const ComponentTypeId ofEngine = ComponentRegistry::RegisterBlobComponent("ComponentFactoryPurgeTest::OfEngine", 4);
    const std::uint32_t defaults = 1u;
    int derivations = 0;
    ComponentFactory::RegisterDefaultBytes(ofEngine, &defaults, sizeof(defaults), /*addable=*/true);
    {
        const ActiveRegistrationModuleScope load("FactoryPurgeOfRule", 1);
        ComponentFactory::RegisterDerivedDefaults(
            ofEngine, [&derivations](const World&, EntityHandle, std::span<std::uint8_t>) { ++derivations; });
    }

    EXPECT_EQ(ComponentFactory::PurgeModuleTypes("FactoryPurgeOfRule", 1), 0u);
    EXPECT_EQ(std::ranges::count(ComponentFactory::RegisteredTypes(), ofEngine), 1);
    World world(nullptr);
    EXPECT_TRUE(ComponentFactory::Create(world, world.CreateEntity(), ofEngine));
    EXPECT_EQ(derivations, 0) << "a rule of the module that left ran";
    ComponentFactory::UnregisterForTests(ofEngine);
}

// The code of a creator and of a derivation can be in the module of the load that registered them.
TEST(ComponentFactoryReload, AReloadDropsTheCreatorsAndTheDerivationsThatTheNewCodeDoesNotRegister)
{
    const ComponentTypeId hidden = ComponentRegistry::RegisterBlobComponent("ComponentFactoryReloadTest::Hidden", 4);
    const ComponentTypeId offered = ComponentRegistry::RegisterBlobComponent("ComponentFactoryReloadTest::Offered", 4);
    const std::uint32_t before = 1u;
    const std::uint32_t after = 2u;
    int derivations = 0;
    {
        const ActiveRegistrationModuleScope load("FactoryReload", 1);
        for (const ComponentTypeId type : {hidden, offered})
        {
            ComponentFactory::RegisterDefaultBytes(type, &before, sizeof(before), /*addable=*/true);
            ComponentFactory::RegisterDerivedDefaults(
                type, [&derivations](const World&, EntityHandle, std::span<std::uint8_t>) { ++derivations; });
        }
    }
    {
        const ActiveRegistrationModuleScope load("FactoryReload", 2);
        ComponentFactory::RegisterDefaultBytes(hidden, &after, sizeof(after), /*addable=*/false);
        ComponentFactory::RegisterDefaultBytes(offered, &after, sizeof(after), /*addable=*/true);
    }
    ComponentFactory::RetireSupersededModuleCreators("FactoryReload", 2);

    const std::vector<ComponentTypeId> listed = ComponentFactory::RegisteredTypes();
    EXPECT_EQ(std::ranges::count(listed, hidden), 0);
    EXPECT_EQ(std::ranges::count(listed, offered), 1);
    World world(nullptr);
    for (const ComponentTypeId type : {hidden, offered})
    {
        const EntityHandle entity = world.CreateEntity();
        ASSERT_TRUE(ComponentFactory::Create(world, entity, type));
        std::vector<std::uint8_t> bytes;
        ASSERT_TRUE(world.CaptureComponentBytes(entity, type, bytes));
        ASSERT_EQ(bytes.size(), sizeof(after));
        EXPECT_EQ(std::memcmp(bytes.data(), &after, sizeof(after)), 0) << "the default bytes are of the older load";
        ComponentFactory::UnregisterForTests(type);
    }
    EXPECT_EQ(derivations, 0) << "a derivation of the older load ran";
}
