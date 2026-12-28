#include <gtest/gtest.h>

#include "Components/GameLogicGraphRef.h"
#include "Components/Measure/MeasureComponent.h"
#include "Components/Spline/SplineComponent.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/World.h"
#include "EngineLogCapture.h"
#include "PhysicsECS/Components/PhysicsBody.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "ScopedGameModule.h"
#include "TestTempDir.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;

namespace
{
// Every serializable component type has exactly one schema. A hand-written schema states its type
// (GetOwnedComponentType); the reflection fallback covers only types that no hand-written schema states.
class SceneSchemaOwnership : public testing::Test
{
  protected:
    void SetUp() override { Scene::EnsureBuiltInSchemasRegistered(); }
};

// A scene format that a game writes for one of its components.
class GameSchema final : public Scene::ISceneComponentSchema
{
  public:
    GameSchema(std::string token, ECS::ComponentTypeId type) : m_Token(std::move(token)), m_Type(type) {}

    std::string_view GetComponentName() const override { return m_Token; }
    ECS::ComponentTypeId GetOwnedComponentType() const override { return m_Type; }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, const Scene::SceneWriteContext&,
                   std::vector<std::string>& outLines) const override
    {
        if (world.HasComponent(entity, m_Type))
            outLines.push_back(m_Token + ".value = 1");
    }

    bool ApplyProperty(ECS::World&, ECS::EntityHandle, const Scene::SceneReadContext&, std::string_view,
                       std::string_view, std::string*) const override
    {
        return true;
    }

  private:
    std::string m_Token;
    ECS::ComponentTypeId m_Type = 0;
};

std::string SavedText(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}

// Saves and loads an entity with a switched-off PhysicsBody of the engine and one with a switched-off PhysicsBody of a
// game. The engine's one comes back switched off, and the component of the game makes no second one. PhysicsBody has no
// field table, so its name leads to the component of the game.
void ExpectOnlyTheEnginesPhysicsBody(bool isSavedBeforeTheGameLoads)
{
    const TestUtils::ScopedTempDir folder(TestUtils::MakeUniqueTempDirectory("ge_schema_ownership"));
    const std::filesystem::path path = folder.Path() / "Bodies.scene";
    const Scene::ISceneComponentSchema* const schema = Scene::SceneSchemaRegistry::Find("PhysicsBody");
    ASSERT_NE(schema, nullptr);
    const ECS::ComponentTypeId engineType = ECS::GetComponentTypeId<Components::PhysicsBody>();
    const TestUtils::ScopedGameModule game;
    ECS::World world;
    const ECS::EntityHandle body = world.CreateEntity();
    world.AddComponentImmediate(body, Components::PhysicsBody{});
    ASSERT_TRUE(world.SetComponentEnabledImmediate(body, engineType, false));
    if (isSavedBeforeTheGameLoads)
    {
        ASSERT_TRUE(schema->IsPresent(world, body));
    }
    const ECS::Test::RelayoutComponent gameBody = game.AddComponent("SchemaOwnershipGame::PhysicsBody");
    const ECS::EntityHandle other = world.CreateEntity();
    ASSERT_TRUE(gameBody.Set(world, other, {1.0f}));
    ASSERT_TRUE(world.SetComponentEnabledImmediate(other, gameBody.Id(), false));

    EXPECT_TRUE(schema->IsPresent(world, body));
    EXPECT_FALSE(schema->IsPresent(world, other));
    ASSERT_TRUE(Scene::WriteSceneFile(world, path));
    ECS::World loaded;
    ASSERT_TRUE(Scene::ReadSceneInto(loaded, path));
    std::vector<ECS::EntityHandle> bodies;
    loaded.Query<ECS::Read<Components::PhysicsBody>>().IncludeDisabled<Components::PhysicsBody>().Each(
        [&bodies](ECS::EntityHandle entity, const Components::PhysicsBody&) { bodies.push_back(entity); });
    ASSERT_EQ(bodies.size(), 1u) << SavedText(path);
    EXPECT_FALSE(loaded.IsComponentEnabled(bodies.front(), engineType)) << SavedText(path);
}

// What one hand-written schema reports for an entity: its presence and the lines a save writes.
struct SchemaOutput
{
    bool Present = false;
    std::vector<std::string> Lines;
    bool operator==(const SchemaOutput&) const = default;
};

std::vector<SchemaOutput> OutputsOf(const std::vector<const Scene::ISceneComponentSchema*>& schemas,
                                    const ECS::World& world,
                                    ECS::EntityHandle entity)
{
    const Scene::SceneWriteContext context = Scene::SceneWriteContext::WithoutWorld();
    std::vector<SchemaOutput> outputs(schemas.size());
    for (size_t i = 0; i < schemas.size(); ++i)
    {
        outputs[i].Present = schemas[i]->IsPresent(world, entity);
        schemas[i]->Serialize(world, entity, context, outputs[i].Lines);
    }
    return outputs;
}

TEST_F(SceneSchemaOwnership, TokenOwnedTypeHasOneSchemaReachedByItsToken)
{
    struct Owned
    {
        const char* token;
        const char* reflectedName;
        ECS::ComponentTypeId typeId;
    };
    const Owned owned[] = {
        {"Spline", "SplineComponent", ECS::GetComponentTypeId<Components::SplineComponent>()},
        {"Measure", "MeasureComponent", ECS::GetComponentTypeId<Components::MeasureComponent>()},
        {"GameLogicGraph", "GameLogicGraphRef", ECS::GetComponentTypeId<Components::GameLogicGraphRef>()},
    };
    for (const Owned& o : owned)
    {
        SCOPED_TRACE(o.token);
        ASSERT_EQ(ECS::ComponentFieldRegistry::FindByName(o.reflectedName), o.typeId);
        const auto* byToken = Scene::SceneSchemaRegistry::Find(o.token);
        ASSERT_NE(byToken, nullptr);
        EXPECT_EQ(byToken->GetComponentName(), o.token);
        EXPECT_EQ(byToken->GetOwnedComponentType(), o.typeId);
        EXPECT_EQ(Scene::SceneSchemaRegistry::FindForComponentType(o.typeId), byToken);
        EXPECT_EQ(Scene::SceneSchemaRegistry::Find(o.reflectedName), nullptr);
        EXPECT_EQ(Scene::SceneSchemaRegistry::ReflectionSchemaForUnhandledType(o.typeId), nullptr);
        EXPECT_TRUE(Scene::SceneSchemaRegistry::HasRegistered(o.token));
        EXPECT_FALSE(Scene::SceneSchemaRegistry::HasRegistered(o.reflectedName));
    }
}

TEST_F(SceneSchemaOwnership, AGameThatLoadsFirstDoesNotTakeTheFormatOfTheEnginesPhysicsBody)
{
    ASSERT_NO_FATAL_FAILURE(ExpectOnlyTheEnginesPhysicsBody(false));
}

TEST_F(SceneSchemaOwnership, AGameThatLoadsLaterDoesNotTakeTheFormatOfTheEnginesPhysicsBody)
{
    ASSERT_NO_FATAL_FAILURE(ExpectOnlyTheEnginesPhysicsBody(true));
}

TEST_F(SceneSchemaOwnership, EachSchemaKeepsItsComponentBesideAGameComponentOfItsName)
{
    const TestUtils::ScopedGameModule game;
    for (const Scene::ISceneComponentSchema* schema : Scene::SceneSchemaRegistry::GetAllSorted())
    {
        const std::string name(schema->GetComponentName());
        SCOPED_TRACE(name);
        const ECS::ComponentTypeId type = schema->GetOwnedComponentType();
        EXPECT_NE(type, 0u);
        const ECS::ComponentTypeId gameType = game.AddComponent("SchemaOwnershipGame::" + name).Id();
        EXPECT_EQ(Scene::SceneSchemaRegistry::FindForComponentType(type), schema);
        EXPECT_EQ(Scene::SceneSchemaRegistry::Find(name), schema);
        EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(gameType), "SchemaOwnershipGame::" + name);
    }
}

// The engine's OceanClipSource has no hand-written schema, so a game can register one of that name. It writes the
// component of the game only, and the component of the engine has its full name.
TEST_F(SceneSchemaOwnership, AGameSchemaWithAnEngineNameWritesOnlyTheComponentThatItStates)
{
    const TestUtils::ScopedTempDir folder(TestUtils::MakeUniqueTempDirectory("ge_schema_ownership"));
    const ECS::ComponentTypeId engineType = ECS::ComponentFieldRegistry::FindByName("OceanClipSource");
    ASSERT_NE(engineType, 0u);
    const TestUtils::ScopedGameModule game;
    const ECS::ComponentTypeId gameType = game.AddComponent("SchemaOwnershipGame::OceanClipSource").Id();
    game.AddSchema(std::make_unique<GameSchema>("OceanClipSource", gameType));
    EXPECT_EQ(Scene::SceneSchemaRegistry::FindForComponentType(gameType),
              Scene::SceneSchemaRegistry::Find("OceanClipSource"));
    const std::string engineName(ECS::ComponentFieldRegistry::GetCanonicalName(engineType));
    ASSERT_NE(engineName, "OceanClipSource");
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(engineType), engineName);

    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(ECS::ComponentFactory::Create(world, entity, engineType));
    ASSERT_TRUE(world.SetComponentEnabledImmediate(entity, engineType, false));
    const std::filesystem::path path = folder.Path() / "Clip.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(world, path));
    const std::string text = SavedText(path);
    EXPECT_EQ(text.find("\nOceanClipSource"), std::string::npos) << text;
    EXPECT_NE(text.find("\n" + engineName + ".enabled = false"), std::string::npos) << text;

    ECS::World loaded;
    ASSERT_TRUE(Scene::ReadSceneInto(loaded, path));
    ASSERT_EQ(loaded.GetEntityCount(), 1u);
    const ECS::EntityHandle loadedEntity = loaded.GetAliveEntitiesSnapshot().front();
    EXPECT_TRUE(loaded.HasComponent(loadedEntity, engineType));
    EXPECT_FALSE(loaded.IsComponentEnabled(loadedEntity, engineType));
    EXPECT_FALSE(loaded.HasComponent(loadedEntity, gameType));
}

// Without the module, a scene gives the lines of such a schema to the component of the engine. The Log says so when the
// schema registers, with a name that ends it.
TEST_F(SceneSchemaOwnership, AGameSchemaWithTheNameOfAnEngineComponentLogsANameToUse)
{
    const auto linesOf = [](std::string token)
    {
        const TestUtils::ScopedGameModule game;
        const ECS::ComponentTypeId type = game.AddComponent("SchemaOwnershipGame::OceanClipSource").Id();
        std::vector<std::string> log;
        const TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Warning);
        game.AddSchema(std::make_unique<GameSchema>(std::move(token), type));
        Logger::Log::Flush();
        EXPECT_NE(Scene::SceneSchemaRegistry::FindForComponentType(type), nullptr);
        return log;
    };
    const std::vector<std::string> log = linesOf("OceanClipSource");
    EXPECT_EQ(TestLog::CountLinesContaining(log, "a name such as 'SchemaOwnershipGame::OceanClipSource'"), 1u);
    EXPECT_EQ(TestLog::CountLinesContaining(linesOf("SchemaOwnershipGame::OceanClipSource"), "scene schema"), 0u);
    EXPECT_EQ(TestLog::CountLinesContaining(linesOf("SchemaOwnershipClip"), "scene schema"), 0u);
}

// The engine's PhysicsBody has a hand-written schema. The component of the game is still saved, with its full name.
TEST_F(SceneSchemaOwnership, AGameSchemaWithTheNameOfAnEngineSchemaIsNotUsed)
{
    const Scene::ISceneComponentSchema* const engineSchema = Scene::SceneSchemaRegistry::Find("PhysicsBody");
    ASSERT_NE(engineSchema, nullptr);
    const TestUtils::ScopedGameModule game;
    const ECS::ComponentTypeId gameType = game.AddComponent("SchemaOwnershipGame::PhysicsBody").Id();
    std::vector<std::string> log;
    {
        const TestLog::ScopedEngineLogCapture capture(&log, Logger::LogLevel::Error);
        game.AddSchema(std::make_unique<GameSchema>("PhysicsBody", gameType));
        Logger::Log::Flush();
    }
    EXPECT_EQ(Scene::SceneSchemaRegistry::Find("PhysicsBody"), engineSchema);
    EXPECT_EQ(Scene::SceneSchemaRegistry::FindForComponentType(gameType), nullptr);
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(gameType), "SchemaOwnershipGame::PhysicsBody");
    EXPECT_EQ(TestLog::CountLinesContaining(log, "The scene schema 'PhysicsBody' of module 'ScopedGameModule'"), 1u);
}

// A package or a game has a hand-written schema, and another module has a component of its name.
TEST_F(SceneSchemaOwnership, AComponentWithTheNameOfASchemaOfAnotherModuleHasItsFullName)
{
    const TestUtils::ScopedGameModule package("ScopedPackage");
    const ECS::ComponentTypeId packageType = package.AddComponent("SchemaOwnershipPackage::TreeData").Id();
    package.AddSchema(std::make_unique<GameSchema>("SchemaOwnershipTree", packageType));
    const TestUtils::ScopedGameModule game;
    const ECS::ComponentTypeId gameType = game.AddComponent("SchemaOwnershipGame::SchemaOwnershipTree").Id();
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(packageType), "SchemaOwnershipTree");
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(gameType),
              "SchemaOwnershipGame::SchemaOwnershipTree");
    const Scene::ISceneComponentSchema* const packageSchema =
        Scene::SceneSchemaRegistry::Find("SchemaOwnershipTree");
    ASSERT_NE(packageSchema, nullptr);
    EXPECT_EQ(packageSchema->GetOwnedComponentType(), packageType);
    EXPECT_EQ(Scene::SceneSchemaRegistry::Find("SchemaOwnershipPackage::TreeData"), packageSchema);
}

// A hot reload can move the component of a schema to another namespace.
TEST_F(SceneSchemaOwnership, ASchemaThatRegistersAgainWithAnotherTypeLeavesTheFirstOne)
{
    const TestUtils::ScopedGameModule game;
    const ECS::ComponentTypeId first = game.AddComponent("SchemaOwnershipFirst::SchemaOwnershipMoved").Id();
    const ECS::ComponentTypeId second = game.AddComponent("SchemaOwnershipSecond::SchemaOwnershipMoved").Id();
    game.AddSchema(std::make_unique<GameSchema>("SchemaOwnershipMoved", first));
    game.AddSchema(std::make_unique<GameSchema>("SchemaOwnershipMoved", second));
    EXPECT_EQ(Scene::SceneSchemaRegistry::FindForComponentType(first), nullptr);
    EXPECT_EQ(Scene::SceneSchemaRegistry::FindForComponentType(second),
              Scene::SceneSchemaRegistry::Find("SchemaOwnershipMoved"));
}

// A game can have a schema of its own for a component of the engine. When the game leaves, the schema of the engine has
// the component again, so a save writes that it is switched off.
TEST_F(SceneSchemaOwnership, AComponentGoesBackToTheSchemaOfTheEngineWhenAGameLeaves)
{
    const ECS::ComponentTypeId type = ECS::GetComponentTypeId<Components::PhysicsBody>();
    {
        const TestUtils::ScopedGameModule game;
        game.AddSchema(std::make_unique<GameSchema>("SchemaOwnershipBody", type));
        ASSERT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(type), "SchemaOwnershipBody");
    }
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(type), "PhysicsBody");

    const TestUtils::ScopedTempDir folder(TestUtils::MakeUniqueTempDirectory("ge_schema_ownership"));
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    world.AddComponentImmediate(entity, Components::PhysicsBody{});
    ASSERT_TRUE(world.SetComponentEnabledImmediate(entity, type, false));
    const std::filesystem::path path = folder.Path() / "Body.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(world, path));
    const std::string text = SavedText(path);
    EXPECT_NE(text.find("PhysicsBody.enabled = false"), std::string::npos) << text;
}

// Two schemas state one component, and the first one registers again with another component.
TEST_F(SceneSchemaOwnership, AComponentStaysWithItsSecondSchemaWhenTheFirstOneLeavesIt)
{
    const TestUtils::ScopedGameModule game;
    const ECS::ComponentTypeId shared = game.AddComponent("SchemaOwnershipGame::SchemaOwnershipShared").Id();
    const ECS::ComponentTypeId other = game.AddComponent("SchemaOwnershipGame::SchemaOwnershipOther").Id();
    game.AddSchema(std::make_unique<GameSchema>("SchemaOwnershipOne", shared));
    game.AddSchema(std::make_unique<GameSchema>("SchemaOwnershipTwo", shared));
    game.AddSchema(std::make_unique<GameSchema>("SchemaOwnershipOne", other));
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(shared), "SchemaOwnershipTwo");
    EXPECT_EQ(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(other), "SchemaOwnershipOne");
}

TEST_F(SceneSchemaOwnership, ASchemaThatStatesNoComponentIsNotRegistered)
{
    const TestUtils::ScopedGameModule game;
    game.AddSchema(std::make_unique<GameSchema>("SchemaOwnershipNoType", 0));
    EXPECT_FALSE(Scene::SceneSchemaRegistry::HasRegistered("SchemaOwnershipNoType"));
}

TEST_F(SceneSchemaOwnership, RegistrationLookupNeverSynthesizesAReflectionSchema)
{
    // A reflected type with no hand-written schema: the loader reaches it through the reflection
    // fallback, but a registration guard must not mistake that fallback for a registered schema.
    const char* reflectedOnly = nullptr;
    for (const char* candidate : {"SkeletonRef", "AnimatorRef"})
    {
        const ECS::ComponentTypeId typeId = ECS::ComponentFieldRegistry::FindByName(candidate);
        if (typeId != 0 && Scene::SceneSchemaRegistry::FindForComponentType(typeId) == nullptr &&
            !ECS::ComponentFieldRegistry::IsComponentDoNotSerialize(typeId))
        {
            reflectedOnly = candidate;
            break;
        }
    }
    ASSERT_NE(reflectedOnly, nullptr) << "no reflection-only component available to probe";
    EXPECT_NE(Scene::SceneSchemaRegistry::Find(reflectedOnly), nullptr);
    EXPECT_FALSE(Scene::SceneSchemaRegistry::HasRegistered(reflectedOnly));
    EXPECT_TRUE(Scene::SceneSchemaRegistry::HasRegistered("Transform"));
    EXPECT_TRUE(Scene::SceneSchemaRegistry::HasRegistered("transform"));
    EXPECT_TRUE(Scene::SceneSchemaRegistry::HasRegistered("ValueCurve"));
}

// The class the type claim exists for, enumerated mechanically: for every reflected, serializable
// component type that the reflection fallback would write, no hand-written schema may change its
// presence or its lines when that component is removed from an entity. A hit means a save writes
// the component twice under two names and a load applies the second block over the first.
TEST_F(SceneSchemaOwnership, NoReflectedComponentIsWrittenByBothAHandWrittenSchemaAndReflection)
{
    const std::vector<const Scene::ISceneComponentSchema*> handWritten =
        Scene::SceneSchemaRegistry::GetAllSorted();
    ASSERT_GT(handWritten.size(), 30u);

    std::vector<std::string> doubleWritten;
    size_t reflectedFallbackTypes = 0;
    size_t notCreatable = 0;
    for (const ECS::ComponentTypeId typeId : ECS::ComponentFactory::DefaultByteTypes())
    {
        const auto* fallback = Scene::SceneSchemaRegistry::ReflectionSchemaForUnhandledType(typeId);
        if (!fallback)
            continue;
        ++reflectedFallbackTypes;
        ECS::World world;
        const ECS::EntityHandle entity = world.CreateEntity();
        if (!ECS::ComponentFactory::Create(world, entity, typeId))
        {
            ++notCreatable; // reflected but not an ECS component of this process
            continue;
        }
        // The required components stay on the entity, so the schemas that write them do not change.
        const std::vector<SchemaOutput> withType = OutputsOf(handWritten, world, entity);
        ASSERT_TRUE(world.RemoveComponentByTypeIdImmediate(entity, typeId))
            << ECS::ComponentFieldRegistry::GetCanonicalName(typeId);
        const std::vector<SchemaOutput> withoutType = OutputsOf(handWritten, world, entity);
        for (size_t i = 0; i < handWritten.size(); ++i)
        {
            if (withType[i] != withoutType[i])
                doubleWritten.push_back(std::string(ECS::ComponentFieldRegistry::GetCanonicalName(typeId)) +
                                        " is written by '" + std::string(handWritten[i]->GetComponentName()) +
                                        "' and by reflection as '" +
                                        std::string(fallback->GetComponentName()) + "'");
        }
    }
    EXPECT_GT(reflectedFallbackTypes, 0u);
    EXPECT_TRUE(doubleWritten.empty()) << [&]
    {
        std::string joined;
        for (const auto& line : doubleWritten)
            joined += line + '\n';
        return joined;
    }();
    EXPECT_GT(reflectedFallbackTypes, notCreatable);
    RecordProperty("hand_written_schemas", static_cast<int>(handWritten.size()));
    RecordProperty("reflection_fallback_types", static_cast<int>(reflectedFallbackTypes));
    RecordProperty("reflection_fallback_types_not_creatable", static_cast<int>(notCreatable));
}
} // namespace
