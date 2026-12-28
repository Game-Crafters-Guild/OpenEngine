#include "Editor/Entities/EntityDisplayName.h"

#include "Inspectors/InspectorComponent/ComponentTitle.h"
#include "ScopedGameModule.h"

#include <gtest/gtest.h>

#include <optional>

namespace GameEngine::Editor
{

// A dimension keeps its letter. A component that shares its short name has its full name in a scene file, and "::Name"
// when it has no namespace.
TEST(ComponentNameInFileAsWords, ShowsTheNamespaceBesideTheWords)
{
    EXPECT_EQ(ComponentNameInFileAsWords("AnimatedSprite2D"), "Animated Sprite 2D");
    EXPECT_EQ(ComponentNameInFileAsWords("ParticleEmitter3D"), "Particle Emitter 3D");
    EXPECT_EQ(ComponentNameInFileAsWords("DDGIVolume"), "DDGI Volume");
    EXPECT_EQ(ComponentNameInFileAsWords("Turret"), "Turret");
    EXPECT_EQ(ComponentNameInFileAsWords("MyGame::Combat::HealthPool"), "Health Pool (MyGame::Combat)");
    EXPECT_EQ(ComponentNameInFileAsWords("::HealthPool"), "Health Pool");
}

// The Inspector's header, the Add Component menu and the undo labels show these words.
TEST(ComponentTypeAsWords, ShowsTheNamespaceOnlyWhileAnotherComponentHasTheShortName)
{
    const TestUtils::ScopedGameModule game;
    const ECS::ComponentTypeId combat = game.AddComponent("TitleCombat::TitlePool").Id();
    EXPECT_EQ(ComponentTypeAsWords(combat), "Title Pool");
    std::optional<TestUtils::ScopedGameModule> package(std::in_place, "TitlePackage");
    const ECS::ComponentTypeId vehicles = package->AddComponent("TitleVehicles.TitlePool").Id(); // as in C#
    EXPECT_EQ(ComponentTypeAsWords(combat), "Title Pool (TitleCombat)");
    EXPECT_EQ(ComponentTypeAsWords(vehicles), "Title Pool (TitleVehicles)");
    EXPECT_EQ(ComponentTitle(vehicles), "Title Pool (TitleVehicles)");
    package.reset();
    EXPECT_EQ(ComponentTypeAsWords(combat), "Title Pool");
    EXPECT_EQ(ComponentTitle(vehicles), "Title Pool") << "the name of its last registration";
    EXPECT_EQ(ComponentTypeAsWords(0x7469746c65ull), "") << "a type that was never registered";
}

// An entity with no name shows as "Entity" and its handle text, as the inspector's entity row does.
TEST(EntityIdLabel, NamesTheEntityByItsIndexAndVersion)
{
    EXPECT_EQ(EntityIdLabel(ECS::EntityHandle(5123, 1)), "Entity 5123:1");
    EXPECT_EQ(EntityIdLabel(ECS::EntityHandle(7, 42)), "Entity 7:42");
}

} // namespace GameEngine::Editor
