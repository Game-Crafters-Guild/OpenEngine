#include <gtest/gtest.h>

#include "Components/GameLogicGraphRef.h"
#include "Components/Measure/MeasureComponent.h"
#include "Components/Spline/SplineComponent.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "Scene/SceneSchemaRegistry.h"

#include <string>
#include <vector>

using namespace GameEngine;

namespace
{
// Every serializable component type has exactly one schema. A hand-written schema owns its type
// through its file token or, when the token differs from the reflected name, through
// GetOwnedComponentType; the reflection fallback covers only types no hand-written schema owns.
class SceneSchemaOwnership : public testing::Test
{
  protected:
    void SetUp() override { Scene::EnsureBuiltInSchemasRegistered(); }
};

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
