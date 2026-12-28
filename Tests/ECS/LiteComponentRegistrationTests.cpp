#include "Components/ComponentRegistrationLite.h"
#include "ECS/ECSTemplates.h"
#include "ECS/Entity.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/Component/ComponentBase.h"
#include "ECS/Component/ComponentLayoutReloadMigrator.h"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <gtest/gtest.h>

namespace LiteOwnerProbe
{
struct Blob : GameEngine::ECS::ComponentBase { int Value = 7; };
struct Typed : GameEngine::ECS::ComponentBase { int Value = 9; };
struct Resized : GameEngine::ECS::ComponentBase { int Value = 7; int Added = 13; };
struct Foreign : GameEngine::ECS::ComponentBase { int Value = 11; };
struct Runtime : GameEngine::ECS::ComponentBase { int Value = 31; };
struct HiddenRuntime : GameEngine::ECS::ComponentBase { int Value = 47; };
struct Durable : GameEngine::ECS::ComponentBase { int Value = 59; };
struct Returned : GameEngine::ECS::ComponentBase { int Value = 61; };
struct ReturnedBlob : GameEngine::ECS::ComponentBase { int Value = 67; int Added = 71; };

enum class Mode : std::uint32_t { Idle = 0, Busy = 1 };

// Carries one field of every kind the scanner attaches metadata to, so the whole
// macro surface a generated user translation unit can use is exercised here.
struct Annotated : GameEngine::ECS::ComponentBase
{
    float Amount = 0.5f;
    int Ratio = 3;
    Mode Kind = Mode::Busy;
};
}

// The exact registration form emitted by ComponentScanner in --detect-base mode.
GE_REGISTER_COMPONENT_BEGIN(LiteOwnerProbe::Runtime)
    GE_REGISTER_COMPONENT_FIELD(LiteOwnerProbe::Runtime, Value)
GE_REGISTER_COMPONENT_END(LiteOwnerProbe::Runtime)
GE_REFLECT_COMPONENT_DONOTSERIALIZE(LiteOwnerProbe::Runtime);

GE_REGISTER_COMPONENT_BEGIN(LiteOwnerProbe::HiddenRuntime)
    GE_REGISTER_COMPONENT_FIELD(LiteOwnerProbe::HiddenRuntime, Value)
GE_REGISTER_COMPONENT_END_NO_ADD(LiteOwnerProbe::HiddenRuntime)
GE_REFLECT_COMPONENT_DONOTSERIALIZE(LiteOwnerProbe::HiddenRuntime);

GE_REGISTER_COMPONENT_BEGIN(LiteOwnerProbe::Durable)
    GE_REGISTER_COMPONENT_FIELD(LiteOwnerProbe::Durable, Value)
GE_REGISTER_COMPONENT_END(LiteOwnerProbe::Durable)

GE_REFLECT_ENUM_TABLE_BEGIN(Mode)
    GE_REFLECT_ENUM_TABLE_VALUE("Idle", 0)
    GE_REFLECT_ENUM_TABLE_VALUE("Busy", 1)
GE_REFLECT_ENUM_TABLE_END()
GE_REFLECT_ENUM_CHECK_BEGIN(Mode)
    GE_REFLECT_ENUM_CHECK_VALUE(Idle)
    GE_REFLECT_ENUM_CHECK_VALUE(Busy)
GE_REFLECT_ENUM_CHECK_END()

GE_REGISTER_COMPONENT_BEGIN(LiteOwnerProbe::Annotated)
    GE_REGISTER_COMPONENT_FIELD(LiteOwnerProbe::Annotated, Amount)
    GE_REGISTER_COMPONENT_FIELD(LiteOwnerProbe::Annotated, Ratio)
    GE_REGISTER_COMPONENT_FIELD(LiteOwnerProbe::Annotated, Kind)
GE_REGISTER_COMPONENT_END(LiteOwnerProbe::Annotated)
GE_REFLECT_FIELD_RANGE(LiteOwnerProbe::Annotated, Amount, 0.0f, 1.0f);
GE_REFLECT_FIELD_TOOLTIP(LiteOwnerProbe::Annotated, Amount, "Blend amount");
GE_REFLECT_FIELD_FLAGS(LiteOwnerProbe::Annotated, Ratio, ::GameEngine::ECS::FieldFlags::ReadOnly);
GE_REFLECT_FIELD_TRANSIENT(LiteOwnerProbe::Annotated, Kind);
GE_REFLECT_ENUM_FIELD(LiteOwnerProbe::Annotated, Kind, Mode)
GE_REFLECT_COMPONENT_EDITORONLY(LiteOwnerProbe::Annotated);
GE_REFLECT_COMPONENT_HELD_BY_OTHERS(LiteOwnerProbe::Annotated);

GE_REFLECT_BEGIN(LiteOwnerProbe::Blob)
    GE_REFLECT_FIELD(LiteOwnerProbe::Blob, Value)
GE_REFLECT_END(LiteOwnerProbe::Blob);
GE_REFLECT_BEGIN(LiteOwnerProbe::Typed)
    GE_REFLECT_FIELD(LiteOwnerProbe::Typed, Value)
GE_REFLECT_END(LiteOwnerProbe::Typed);
GE_REFLECT_BEGIN(LiteOwnerProbe::Foreign)
    GE_REFLECT_FIELD(LiteOwnerProbe::Foreign, Value)
GE_REFLECT_END(LiteOwnerProbe::Foreign);

GE_REFLECT_BEGIN(LiteOwnerProbe::Resized)
    GE_REFLECT_FIELD(LiteOwnerProbe::Resized, Value)
    GE_REFLECT_FIELD(LiteOwnerProbe::Resized, Added)
GE_REFLECT_END(LiteOwnerProbe::Resized);
GE_REFLECT_BEGIN(LiteOwnerProbe::ReturnedBlob)
    GE_REFLECT_FIELD(LiteOwnerProbe::ReturnedBlob, Value)
    GE_REFLECT_FIELD(LiteOwnerProbe::ReturnedBlob, Added)
GE_REFLECT_END(LiteOwnerProbe::ReturnedBlob);

namespace
{
using namespace GameEngine::ECS;
struct RegistrationScope
{
    RegistrationScope(const char* module, uint64_t generation) { SetActiveRegistrationModule(module,generation); }
    ~RegistrationScope() { ClearActiveRegistrationModule(); }
};
template<class T> void RegisterLite(const char* module, uint64_t generation)
{
    RegistrationScope scope(module,generation);
    EXPECT_TRUE(GameEngine::Components::RegisterReflectedBlobComponent<T>(true));
}
// Drops what a load registered, as the engine does when the module leaves. Returns the number of components.
std::size_t PurgeLoad(const char* module, uint64_t generation)
{
    const std::size_t components = ComponentRegistry::PurgeModuleComponents(module, generation);
    ComponentFieldRegistry::PurgeModuleFieldTables(module, generation);
    ComponentFactory::PurgeModuleTypes(module, generation);
    return components;
}
}

TEST(LiteComponentRegistration, BlobHandlerMovesToNewGenerationWithoutReplacement)
{
    using T = LiteOwnerProbe::Blob;
    const auto id = GetComponentTypeId<T>();
    RegisterLite<T>("LiteOwnerBlob",1);
    auto* handler = ComponentRegistry::GetHandler(id);
    ASSERT_NE(handler,nullptr);
    RegisterLite<T>("LiteOwnerBlob",2);
    EXPECT_EQ(ComponentRegistry::GetHandler(id),handler);
    EXPECT_EQ(ComponentRegistry::CountSupersededModuleComponents("LiteOwnerBlob",2),0u);
    EXPECT_EQ(ComponentRegistry::GetComponentInfo(id)->Module.Generation,2u);
}

TEST(LiteComponentRegistration, BlobRegistrationCannotReownTypedHandlerCode)
{
    using T = LiteOwnerProbe::Typed;
    const auto id = GetComponentTypeId<T>();
    const auto name = std::string(ComponentTypeName<T>());
    {
        RegistrationScope scope("LiteOwnerTyped",1);
        ComponentRegistry::RegisterComponent<T>(name);
    }
    auto* handler = ComponentRegistry::GetHandler(id);
    {
        RegistrationScope scope("LiteOwnerTyped",2);
        // Exercise the registry entry point as well as the lightweight caller.
        EXPECT_EQ(ComponentRegistry::RegisterBlobComponent(name,sizeof(T)),id);
        EXPECT_TRUE(GameEngine::Components::RegisterReflectedBlobComponent<T>(true));
    }
    EXPECT_EQ(ComponentRegistry::GetHandler(id),handler);
    EXPECT_EQ(ComponentRegistry::CountSupersededModuleComponents("LiteOwnerTyped",2),1u);
    {
        RegistrationScope scope("LiteOwnerTyped",2);
        ComponentRegistry::RegisterComponent<T>(name);
    }
    EXPECT_EQ(ComponentRegistry::CountSupersededModuleComponents("LiteOwnerTyped",2),0u);
}

TEST(LiteComponentRegistration, SameOrForeignGenerationCannotStealBlobOwnership)
{
    using T = LiteOwnerProbe::Foreign;
    const auto id = GetComponentTypeId<T>();
    RegisterLite<T>("LiteOwnerOriginal",3);
    RegisterLite<T>("LiteOwnerOriginal",3);
    RegisterLite<T>("LiteOwnerOriginal",2);
    RegisterLite<T>("LiteOwnerOther",99);
    EXPECT_EQ(ComponentRegistry::GetComponentInfo(id)->Module.ModuleId,"LiteOwnerOriginal");
    EXPECT_EQ(ComponentRegistry::GetComponentInfo(id)->Module.Generation,3u);
}

TEST(LiteComponentRegistration, SizeChangeRefreshesOwnerButWaitsForMigration)
{
    using T = LiteOwnerProbe::Resized;
    const auto id = GetComponentTypeId<T>();
    const auto name = std::string(ComponentTypeName<T>());
    World world(nullptr);
    {
        RegistrationScope scope("LiteOwnerResized",1);
        ASSERT_EQ(ComponentRegistry::RegisterBlobComponent(name,sizeof(int)),id);
        const FieldInfo field{"Value",0,sizeof(int),FieldTypeId::Int32};
        ComponentFieldRegistry::RegisterOwned(id,std::span(&field,1),name);
        const int defaults = 7;
        ComponentFactory::RegisterDefaultBytes(id,&defaults,sizeof(defaults),true);
    }
    const auto entity = world.CreateEntity();
    const int placed = 42;
    ASSERT_TRUE(world.SetComponentBytesImmediate(entity,id,&placed,sizeof(placed)));
    ComponentLayoutReloadMigrator migrator;
    migrator.SnapshotLayouts();
    RegisterLite<T>("LiteOwnerResized",2);
    EXPECT_EQ(ComponentRegistry::GetHandler(id)->GetComponentSize(),sizeof(int));
    EXPECT_EQ(ComponentRegistry::CountSupersededModuleComponents("LiteOwnerResized",2),0u);
    ASSERT_EQ(migrator.MigrateChangedLayouts(world).size(),1u);
    EXPECT_EQ(ComponentRegistry::GetHandler(id)->GetComponentSize(),sizeof(T));
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(world.CaptureComponentBytes(entity,id,bytes));
    ASSERT_EQ(bytes.size(),sizeof(T));
    T restored{};
    std::memcpy(&restored,bytes.data(),sizeof(T));
    EXPECT_EQ(restored.Value,42);
    EXPECT_EQ(restored.Added,13);
}

// Code that stays loaded, such as the editor half of a package, names a type whose module left. That registers the type
// again with no owner. The next load of the module owns it, also when no file holds the type, and no other module does.
TEST(LiteComponentRegistration, TheNextLoadOwnsATypeThatOtherCodeRegisteredAfterThePurge)
{
    using T = LiteOwnerProbe::Returned;
    constexpr const char* kModule = "LiteOwnerReturned";
    const auto id = GetComponentTypeId<T>();
    const std::string name(ComponentTypeName<T>());
    World world(nullptr);
    const EntityHandle entity = world.CreateEntity();
    ComponentRegistry::UnregisterComponentForTests(id); // the start of this program registered it with no owner
    uint64_t generation = 1;
    for (const bool doNotSerialize : {false, true})
    {
        SCOPED_TRACE(doNotSerialize ? "[DoNotSerialize]" : "serialized");
        {
            RegistrationScope scope(kModule, generation);
            ComponentRegistry::RegisterComponent<T>(name);
            const FieldInfo field{"Value", 0, sizeof(int), FieldTypeId::Int32};
            ComponentFieldRegistry::RegisterOwned(id, std::span(&field, 1), name);
            if (doNotSerialize)
                ComponentFieldRegistry::SetComponentDoNotSerialize(id);
        }
        ASSERT_EQ(PurgeLoad(kModule, generation), 1u);
        EXPECT_EQ(world.GetComponent<T>(entity), nullptr);
        ASSERT_NE(ComponentRegistry::GetComponentInfo(id), nullptr);
        ++generation;
        EXPECT_EQ(ComponentRegistry::CountSupersededModuleComponents(kModule, generation), 0u)
            << "code that stays loaded keeps an image of the module mapped";

        {
            RegistrationScope scope("LiteOwnerOther", 99);
            ComponentRegistry::RegisterComponent<T>(name);
        }
        EXPECT_FALSE(ComponentRegistry::IsOwnedByReloadableModule(id)) << "another module took the type";
        {
            RegistrationScope scope(kModule, generation);
            ComponentRegistry::RegisterComponent<T>(name);
        }
        EXPECT_TRUE(ComponentRegistry::GetComponentInfo(id)->Module.Matches(kModule, generation));
        std::vector<uint8_t> defaults;
        EXPECT_TRUE(ComponentFactory::GetDefaultBytes(id, defaults)) << "a changed layout does not migrate";
        ++generation;
    }
}

// The same for a module that registers its components as blobs. Code of an older image can register the type with its
// old size, as a blob or with a typed handler. The next load gives the type its own size and a blob handler.
TEST(LiteComponentRegistration, TheNextLoadGivesItsSizeToABlobTypeThatOtherCodeRegisteredAfterThePurge)
{
    using T = LiteOwnerProbe::ReturnedBlob;
    constexpr const char* kModule = "LiteOwnerReturnedBlob";
    const auto id = GetComponentTypeId<T>();
    const std::string name(ComponentTypeName<T>());
    const std::vector<uint8_t> oldDefaults(sizeof(int));
    const std::vector<uint8_t> widerDefaults(2 * sizeof(T));
    World world(nullptr);
    const EntityHandle entity = world.CreateEntity();
    ComponentRegistry::UnregisterComponentForTests(id); // the start of this program registered it with no owner
    uint64_t generation = 1;
    for (const bool typed : {false, true})
    {
        SCOPED_TRACE(typed ? "typed" : "blob");
        RegisterLite<T>(kModule, generation);
        ASSERT_EQ(PurgeLoad(kModule, generation), 1u);
        if (typed)
            EXPECT_EQ(world.GetComponent<T>(entity), nullptr);
        else
            ASSERT_EQ(ComponentRegistry::RegisterBlobComponent(name, oldDefaults.size()), id);
        ASSERT_TRUE(ComponentRegistry::UpdateComponentLayout(id, oldDefaults));

        RegisterLite<T>(kModule, ++generation);
        EXPECT_TRUE(ComponentRegistry::GetComponentInfo(id)->Module.Matches(kModule, generation));
        EXPECT_EQ(ComponentRegistry::GetComponentInfo(id)->Size, sizeof(T));
        EXPECT_EQ(ComponentRegistry::GetHandler(id)->GetComponentSize(), sizeof(T));
        ASSERT_TRUE(ComponentRegistry::UpdateComponentLayout(id, widerDefaults));
        EXPECT_EQ(ComponentRegistry::GetHandler(id)->GetComponentSize(), widerDefaults.size())
            << "the handler does not take the size of a migrated layout";
        ASSERT_EQ(PurgeLoad(kModule, generation++), 1u);
    }
}

TEST(LiteComponentRegistration, ComponentSerializationPolicyKeepsFieldsAndFactory)
{
    using T = LiteOwnerProbe::Runtime;
    const auto id = GetComponentTypeId<T>();
    EXPECT_TRUE(ComponentFieldRegistry::IsComponentDoNotSerialize(id));
    const auto fields = ComponentFieldRegistry::Get(id);
    ASSERT_EQ(fields.size(), 1u);
    EXPECT_EQ(fields.front().Name, "Value");
    EXPECT_TRUE(ComponentFactory::Has(id));
    const auto addMenu = ComponentFactory::RegisteredTypes();
    EXPECT_NE(std::find(addMenu.begin(), addMenu.end(), id), addMenu.end());
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(ComponentFactory::GetDefaultBytes(id, bytes));
    ASSERT_EQ(bytes.size(), sizeof(T));
    T defaults{};
    std::memcpy(&defaults, bytes.data(), sizeof(T));
    EXPECT_EQ(defaults.Value, 31);
}

TEST(LiteComponentRegistration, ComponentSerializationPolicyAlsoSupportsNoAdd)
{
    using T = LiteOwnerProbe::HiddenRuntime;
    const auto id = GetComponentTypeId<T>();
    EXPECT_TRUE(ComponentFieldRegistry::IsComponentDoNotSerialize(id));
    EXPECT_EQ(ComponentFieldRegistry::Get(id).size(), 1u);
    // Has includes default bytes; RegisteredTypes is the Add Component menu.
    const auto addMenu = ComponentFactory::RegisteredTypes();
    EXPECT_EQ(std::find(addMenu.begin(), addMenu.end(), id), addMenu.end());
    std::vector<uint8_t> bytes;
    ASSERT_TRUE(ComponentFactory::GetDefaultBytes(id, bytes));
    ASSERT_EQ(bytes.size(), sizeof(T));
    T defaults{};
    std::memcpy(&defaults, bytes.data(), sizeof(T));
    EXPECT_EQ(defaults.Value, 47);
}

TEST(LiteComponentRegistration, UnmarkedComponentRemainsSerializable)
{
    const auto id = GetComponentTypeId<LiteOwnerProbe::Durable>();
    EXPECT_FALSE(ComponentFieldRegistry::IsComponentDoNotSerialize(id));
    EXPECT_FALSE(ComponentFieldRegistry::IsComponentEditorOnly(id));
    EXPECT_FALSE(ComponentFieldRegistry::IsComponentHeldByOthers(id));
    EXPECT_EQ(ComponentFieldRegistry::Get(id).size(), 1u);
    EXPECT_TRUE(ComponentFactory::Has(id));
}

// A reload registers a component again, and the marks of the new code follow. The name and the loads stay.
TEST(LiteComponentRegistration, ARegistrationTakesNoMarkFromTheEarlierOne)
{
    constexpr ComponentTypeId kType = 0x7311'0000'0000'0010ull;
    constexpr FieldInfo kField{"Value", 0, 4, FieldTypeId::Int32};
    for (const bool isOwned : {false, true})
    {
        SCOPED_TRACE(isOwned ? "RegisterOwned" : "Register");
        for (const uint64_t load : {1, 2})
        {
            RegistrationScope scope("MarksOfALoad", load);
            if (isOwned)
                ComponentFieldRegistry::RegisterOwned(kType, {&kField, 1}, "LiteOwnerProbe::Marked");
            else
                ComponentFieldRegistry::Register(kType, {&kField, 1}, "LiteOwnerProbe::Marked");
            EXPECT_FALSE(ComponentFieldRegistry::IsComponentDoNotSerialize(kType)) << load;
            EXPECT_FALSE(ComponentFieldRegistry::IsComponentEditorOnly(kType)) << load;
            EXPECT_FALSE(ComponentFieldRegistry::IsComponentHeldByOthers(kType)) << load;
            EXPECT_EQ(ComponentFieldRegistry::GetScriptWriteRule(kType).Access, ScriptWrite::Allowed) << load;
            EXPECT_EQ(ComponentFieldRegistry::GetScriptWriteRule(kType).Writer, "") << load;
            EXPECT_EQ(ComponentFieldRegistry::Get(kType)[0].Tooltip, "") << load;

            ComponentFieldRegistry::SetComponentDoNotSerialize(kType);
            ComponentFieldRegistry::SetComponentEditorOnly(kType);
            ComponentFieldRegistry::SetComponentHeldByOthers(kType);
            ComponentFieldRegistry::SetComponentScriptWrite(kType, ScriptWrite::EngineOwned, "Writer");
            ComponentFieldRegistry::SetFieldTooltip(kType, "Value", "Tooltip");
        }
        EXPECT_EQ(ComponentFieldRegistry::GetCanonicalName(kType), "LiteOwnerProbe::Marked");
        EXPECT_EQ(ComponentFieldRegistry::GetLoads(kType).Loads.size(), 2u);
        ComponentFieldRegistry::UnregisterForTests(kType);
    }
}

// Every metadata macro the scanner can emit must both compile and take effect
// against the lightweight header: a macro only the engine header defines is a compile
// error in the generated user translation unit that uses it.
TEST(LiteComponentRegistration, FieldMetadataMacrosApplyToLightweightRegistration)
{
    const auto id = GetComponentTypeId<LiteOwnerProbe::Annotated>();
    EXPECT_TRUE(ComponentFieldRegistry::IsComponentEditorOnly(id));
    EXPECT_TRUE(ComponentFieldRegistry::IsComponentHeldByOthers(id));
    const auto fields = ComponentFieldRegistry::Get(id);
    ASSERT_EQ(fields.size(), 3u);

    const FieldInfo& amount = fields[0];
    EXPECT_EQ(amount.Name, "Amount");
    EXPECT_TRUE(amount.HasRange);
    EXPECT_FLOAT_EQ(amount.MinValue, 0.0f);
    EXPECT_FLOAT_EQ(amount.MaxValue, 1.0f);
    EXPECT_EQ(amount.Tooltip, "Blend amount");

    const FieldInfo& ratio = fields[1];
    EXPECT_EQ(ratio.Name, "Ratio");
    EXPECT_EQ(ratio.Flags, FieldFlags::ReadOnly);
    EXPECT_FALSE(ratio.HasRange);

    const FieldInfo& kind = fields[2];
    EXPECT_EQ(kind.Name, "Kind");
    EXPECT_EQ(kind.Flags, FieldFlags::Transient);
    ASSERT_EQ(kind.EnumNames.size(), 2u);
    EXPECT_EQ(kind.EnumNames[0].Name, "Idle");
    EXPECT_EQ(kind.EnumNames[1].Value, 1);
}
