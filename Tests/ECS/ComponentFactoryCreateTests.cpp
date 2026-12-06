// ComponentFactory::Create returns true only when the entity holds the component after the call.
// A type that the ECS has no handler for, or a creator that adds nothing, makes it return false.
// A second registration of a type replaces the bytes that Create adds.

#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"

#include <gtest/gtest.h>

#include <cstdint>
#include <cstring>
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
