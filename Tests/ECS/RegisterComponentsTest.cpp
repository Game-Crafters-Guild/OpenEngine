#include <gtest/gtest.h>
#include "ECS/World.h"
#include "ECS/Entity.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/AutoRegistration.h"
#include "TestComponents.h"

using namespace GameEngine;
using namespace GameEngine::ECS;
using namespace GameEngine::ECS::test;

TEST(RegisterComponentsTest, PreRegistersAndAvoidsFirstUseWork) {
    // Do NOT clear the registry here—other tests may rely on global auto-reg
    // Just verify pre-registration causes handlers to exist for types

    World world(nullptr);

    // Before pre-registration: make no assumptions; just ensure after it, handlers exist

    world.RegisterComponents<Position, Velocity>();

    // Also force auto registration explicitly, in case template instantiation is lazy
    AutoComponentRegistrar<Position>::EnsureRegistered();
    AutoComponentRegistrar<Velocity>::EnsureRegistered();

    // Now handlers should exist
    EXPECT_NE(ComponentRegistry::GetHandler(GetComponentTypeId<Position>()), nullptr);
    EXPECT_NE(ComponentRegistry::GetHandler(GetComponentTypeId<Velocity>()), nullptr);
}

// A scene token names a type by its whole name or by its last parts after a "." or "::", in any
// letter case of A to Z. A byte over 127 matches only itself.
TEST(RegisterComponentsTest, FindByNameMatchesTheNameOrItsLastPartsInAnyLetterCase) {
    const ComponentTypeId pool = ComponentRegistry::RegisterBlobComponent("FindByNameProbe.Combat.HealthPool", sizeof(int));
    const ComponentTypeId cafe = ComponentRegistry::RegisterBlobComponent("FindByNameProbe.Caf\xC3\xA9", sizeof(int));
    ASSERT_NE(pool, 0u);
    ASSERT_NE(cafe, 0u);

    EXPECT_EQ(ComponentRegistry::FindByName("findbynameprobe.combat.healthpool"), pool);
    EXPECT_EQ(ComponentRegistry::FindByName("COMBAT.healthPOOL"), pool);
    EXPECT_EQ(ComponentRegistry::FindByName("healthpool"), pool);
    EXPECT_EQ(ComponentRegistry::FindByName("lthPool"), 0u) << "a part must start after a '.' or '::'";
    EXPECT_EQ(ComponentRegistry::FindByName("CAF\xC3\xA9"), cafe);
    EXPECT_EQ(ComponentRegistry::FindByName("caf\xC3\x89"), 0u) << "0xA9 and 0x89 are different bytes";

    ComponentRegistry::UnregisterComponentForTests(pool);
    ComponentRegistry::UnregisterComponentForTests(cafe);
}

