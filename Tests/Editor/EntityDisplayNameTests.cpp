#include "Editor/Entities/EntityDisplayName.h"

#include <gtest/gtest.h>

namespace GameEngine::Editor
{

// The Add Component menu and the inspector's component headers name a type with no label by
// its registered name read as words: the namespace goes, and a dimension keeps its letter.
TEST(ComponentTypeNameAsWords, ReadsTheUnqualifiedTypeNameAsWords)
{
    EXPECT_EQ(ComponentTypeNameAsWords("GameEngine::Components::AnimatedSprite2D"), "Animated Sprite 2D");
    EXPECT_EQ(ComponentTypeNameAsWords("GameEngine::Components::ParticleEmitter3D"), "Particle Emitter 3D");
    EXPECT_EQ(ComponentTypeNameAsWords("GameEngine::Components::DDGIVolume"), "DDGI Volume");
    EXPECT_EQ(ComponentTypeNameAsWords("MyGame.Combat.HealthPool"), "Health Pool");
    EXPECT_EQ(ComponentTypeNameAsWords("Turret"), "Turret");
}

// An entity with no name shows as "Entity" and its handle text, as the inspector's entity row does.
TEST(EntityIdLabel, NamesTheEntityByItsIndexAndVersion)
{
    EXPECT_EQ(EntityIdLabel(ECS::EntityHandle(5123, 1)), "Entity 5123:1");
    EXPECT_EQ(EntityIdLabel(ECS::EntityHandle(7, 42)), "Entity 7:42");
}

} // namespace GameEngine::Editor
