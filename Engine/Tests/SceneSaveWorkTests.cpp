// What a scene save costs, as counts, and the text of the old file that it keeps.
#include "Scene/KeptSceneLines.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"

#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneSubsceneInstance.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/World.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

using namespace GameEngine;

namespace
{
constexpr int kManyObjects = 200;

// A component whose schema counts the calls of its Serialize.
struct SaveWorkProbe
{
    float Value = 0.0f;
};

int g_SaveWorkProbeCalls = 0;

class SaveWorkProbeSchema final : public Scene::ISceneComponentSchema
{
  public:
    std::string_view GetComponentName() const override { return "SaveWorkProbe"; }

    ECS::ComponentTypeId GetOwnedComponentType() const override { return ECS::GetComponentTypeId<SaveWorkProbe>(); }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, const Scene::SceneWriteContext&,
                   std::vector<std::string>& outLines) const override
    {
        ++g_SaveWorkProbeCalls;
        if (world.HasComponent<SaveWorkProbe>(entity))
            outLines.push_back("SaveWorkProbe.value = 1");
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const Scene::SceneReadContext& context,
                       std::string_view property, std::string_view, std::string* outError) const override
    {
        if (property != "value")
            return Scene::ReportUnknownField(context, GetComponentName(), property, outError);
        world.AddComponentImmediate(entity, SaveWorkProbe{});
        return true;
    }
};

GE_REGISTER_SCENE_SCHEMA(SaveWorkProbeSchema)

// A component of the engine with a hand-written schema and no reflected fields, as the physics components have.
struct SameNameProbe
{
    float Value = 0.0f;
};

class SameNameProbeSchema final : public Scene::ISceneComponentSchema
{
  public:
    std::string_view GetComponentName() const override { return "SameNameProbe"; }

    ECS::ComponentTypeId GetOwnedComponentType() const override { return ECS::GetComponentTypeId<SameNameProbe>(); }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, const Scene::SceneWriteContext&,
                   std::vector<std::string>& outLines) const override
    {
        if (world.HasComponent<SameNameProbe>(entity))
            outLines.push_back("SameNameProbe.value = 1");
    }

    bool ApplyProperty(ECS::World&, ECS::EntityHandle, const Scene::SceneReadContext& context,
                       std::string_view property, std::string_view, std::string* outError) const override
    {
        return Scene::ReportUnknownField(context, GetComponentName(), property, outError);
    }
};

// Adds a component of the type with its default bytes, or with zeros when the type has none.
bool AddDefaultComponent(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId type)
{
    if (ECS::ComponentFactory::Create(world, entity, type))
        return true;
    const std::vector<std::uint8_t> zeros(ECS::ComponentRegistry::GetComponentInfo(type)->Size);
    return world.SetComponentBytesImmediate(entity, type, zeros.data(), zeros.size());
}

// The component lines of the section `id` of `text`.
std::vector<std::string> LinesOfSection(const std::string& text, const std::string& id)
{
    std::vector<std::string> lines;
    std::istringstream rest(text.substr(std::min(text.find("[entity id=\"" + id + "\""), text.size())));
    std::string line;
    for (std::getline(rest, line); std::getline(rest, line) && !line.empty();)
        lines.push_back(line);
    return lines;
}

// An asset database of one asset for each GUID, which counts the questions for a path.
class CountingResolver final : public Scene::ISceneAssetResolver
{
  public:
    std::filesystem::path GetAssetRoot() const override { return Root; }
    std::filesystem::path ResolveAssetPath(const std::filesystem::path& path) const override { return Root / path; }
    GUID ResolveGuid(const GUID& guid) const override { return guid; }
    GUID GetOrCreateAssetGuid(const std::filesystem::path&) override { return GUID::Null(); }
    bool TryGetPathAndType(const GUID& guid, std::filesystem::path& outPath, AssetType& outType) const override
    {
        ++PathQuestions;
        outPath = Root / (guid.ToString() + ".material");
        outType = AssetType::Material;
        return true;
    }
    bool TryGetGuidAndType(const std::filesystem::path&, GUID&, AssetType&) const override { return false; }
    std::vector<std::filesystem::path> GetSourceRoots() const override { return {Root}; }

    std::filesystem::path Root;
    mutable int PathQuestions = 0;
};

class SceneSaveWorkTests : public ::testing::Test
{
  protected:
    void SetUp() override { m_Folder = TestUtils::MakeUniqueTempDirectory("SceneSaveWork"); }
    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove_all(m_Folder, ec);
    }

    std::filesystem::path WriteOldFile(std::string_view text) const
    {
        const std::filesystem::path path = m_Folder / "Old.scene";
        std::ofstream(path, std::ios::binary) << text;
        return path;
    }

    ECS::EntityHandle AddObject(std::string_view id, std::string_view name, ECS::EntityHandle parent = {})
    {
        const ECS::EntityHandle entity = m_World.CreateEntity();
        m_World.AddComponentImmediate(entity, Components::MakeSceneEntityTag(id));
        m_World.AddComponentImmediate(entity, Components::MakeName(name));
        if (parent.IsValid())
            m_World.AddComponentImmediate(entity, Components::Parent{parent});
        return entity;
    }

    void AddManyObjects()
    {
        for (int index = 0; index < kManyObjects; ++index)
            AddObject(std::format("object_{}", index), std::format("Object {}", index));
    }

    // The text of a save to New.scene that carries over the text of `oldFile`.
    std::string Save(const std::filesystem::path& oldFile = {}, const Scene::SceneWriteOptions& options = {})
    {
        const Scene::KeptSceneLines kept =
            Scene::ReadKeptSceneLines(oldFile, options.assetResolver).value_or(Scene::KeptSceneLines{});
        std::string text;
        const Scene::SceneIOResult made =
            Scene::MakeSceneFileText(m_World, m_Folder / "New.scene", kept, options, Scene::SceneTextUse::File, text);
        EXPECT_TRUE(made) << made.Error->message;
        return text;
    }

    std::int32_t OrderOf(ECS::EntityHandle entity) const
    {
        const auto* order = m_World.GetComponent<Components::HierarchyOrder>(entity);
        return order ? order->order : -1;
    }

    ECS::World m_World;
    std::filesystem::path m_Folder;
};

constexpr std::string_view kOldFile = R"(
; A scene of the tests.
;  A second line.

[scene name="Old" version=1]

; The shared parts.
[include path="Parts.scene"]

; The ship.
[resource id="ship" path="Ship.prefab" guid="0123456f-89ab-cdef-0123-456789abcde4"]
[resource id="loose" path="Loose.prefab"]

; The wood.
[embed id="wood" type="Material" guid="0123456f-89ab-cdef-0123-456789abcde3"]

; Inside the embed.
albedo = (1, 0, 0)
roughness = 0.5

; The hall.

; It has one lamp.
[entity id="hall"]
; Inside an object, so it goes.
Name.value = "Old hall"

[entity id="lamp" parent="hall"]
Name.value = "Old lamp"

; The object is gone, so this goes.
[entity id="gone"]
Name.value = "Gone"

; The end.
)";

constexpr std::string_view kNewFile = R"(; A scene of the tests.
;  A second line.

[scene name="New" version=1]

; The shared parts.
[include path="Parts.scene"]

; The ship.
[resource id="ship" path="Ship.prefab" guid="0123456f-89ab-cdef-0123-456789abcde4"]
[resource id="loose" path="Loose.prefab"]

; The wood.
[embed id="wood" type="Material" guid="0123456f-89ab-cdef-0123-456789abcde3"]

; Inside the embed.
albedo = (1, 0, 0)
roughness = 0.5

; The hall.

; It has one lamp.
[entity id="hall"]
Name.value = "Hall"

[entity id="lamp" parent="hall"]
Name.value = "Lamp"

; The end.
)";

TEST_F(SceneSaveWorkTests, ASaveKeepsTheTextOfTheOldFileThatNoComponentHolds)
{
    AddObject("lamp", "Lamp", AddObject("hall", "Hall"));
    EXPECT_EQ(Save(WriteOldFile(kOldFile)), kNewFile);
}

// A file with Windows line ends keeps them in the lines that the save carries over, and gets no other text.
TEST_F(SceneSaveWorkTests, ASaveKeepsTheSameTextOfAFileWithWindowsLineEnds)
{
    AddObject("lamp", "Lamp", AddObject("hall", "Hall"));
    std::string windowsText;
    for (const char character : kOldFile)
        windowsText += character == '\n' ? std::string("\r\n") : std::string(1, character);
    std::string saved = Save(WriteOldFile(windowsText));
    EXPECT_NE(saved.find("; It has one lamp.\r\n"), std::string::npos);
    std::erase(saved, '\r');
    EXPECT_EQ(saved, kNewFile);
}

TEST_F(SceneSaveWorkTests, ASaveKeepsTheCommentsOfAnUnusualOldFile)
{
    AddObject("hall", "Hall");
    const std::string header = "[scene name=\"New\" version=1]\n\n";
    const std::string hall = "[entity id=\"hall\"]\nName.value = \"Hall\"\n\n";

    const auto save = [this](std::string_view text)
    { return Save(WriteOldFile("[scene version=1]\n" + std::string(text))); };
    EXPECT_EQ(save(""), header + hall);
    EXPECT_EQ(save("; Hall\n[entity id=\"hall\"]\n; End"), header + "; Hall\n" + hall + "; End\n") << "no line end";
    EXPECT_EQ(save("; One\n[entity id=\"hall\"]\n; Two\n[entity id=\"hall\"]\n"), header + "; One\n" + hall)
        << "the first comments of a section count";
    EXPECT_EQ(save("; Lost\n[entity id=hall broken\"]\n; Hall\n[entity id=\"hall\"]\n"), header + "; Hall\n" + hall)
        << "a header that does not parse";
    EXPECT_EQ(save("[embed id=\"e\" type=\"Material\" guid=\"g\"]\n\n; No body\n"),
              header + "[embed id=\"e\" type=\"Material\" guid=\"g\"]\n\n" + hall + "; No body\n");
}

// The lines of the old file that a save does not keep cost no allocation: a large scene has millions of them.
TEST_F(SceneSaveWorkTests, TheLinesOfTheOldFileCostNoAllocation)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    AddObject("hall", "Hall");
    const auto countOf = [this](const std::filesystem::path& oldFile)
    {
        Save(oldFile);
        const Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
        Save(oldFile);
        return scope.Count();
    };
    const std::uint64_t small = countOf(WriteOldFile("[scene name=\"Old\" version=1]\n"));
    std::string large = "[scene name=\"Old\" version=1]\n";
    for (int index = 0; index < kManyObjects; ++index)
        large += std::format("\n[entity id=\"an_object_that_is_gone_{}\" parent=\"another_object_that_is_gone\"]\n"
                             "Name.value = \"A name that is longer than a short string\"\n",
                             index);
    const std::uint64_t many = countOf(WriteOldFile(large));
    EXPECT_LT(many, small + 20) << "for " << 3 * kManyObjects << " more lines";
}

TEST_F(SceneSaveWorkTests, ASaveAsksASchemaOnlyForTheObjectsThatHoldItsComponent)
{
    AddManyObjects();
    m_World.AddComponentImmediate(AddObject("probe", "Probe"), SaveWorkProbe{});
    g_SaveWorkProbeCalls = 0;
    EXPECT_NE(Save().find("SaveWorkProbe.value = 1\n"), std::string::npos);
    EXPECT_EQ(g_SaveWorkProbeCalls, 1);
}

// The save picks the schemas of an object by its component types. A schema that writes for an object without its own
// component must name the other type (GetOtherSourceTypes), or a save loses its lines. So each schema is asked here for
// an object of each registered type, and the file must have each line.
TEST_F(SceneSaveWorkTests, ASaveHasEachLineThatASchemaGivesForAnObjectOfAnyComponentType)
{
    Scene::EnsureBuiltInSchemasRegistered();
    struct Object
    {
        ECS::ComponentTypeId Type = 0;
        ECS::EntityHandle Entity;
        std::string Id;
        std::vector<std::string> Saved;
    };
    std::vector<ECS::ComponentTypeId> types;
    for (const auto& [type, handler] : ECS::ComponentRegistry::GetAllHandlers())
        types.push_back(type);
    std::vector<Object> objects;
    for (const ECS::ComponentTypeId type : types)
    {
        const std::string id = std::format("type_{}", type);
        const ECS::EntityHandle entity = m_World.CreateEntity();
        // The types of a section's header, and the types that keep an object out of the file, are no lines.
        const bool isInTheFile = AddDefaultComponent(m_World, entity, type) &&
                                 !m_World.HasComponent<Components::RuntimeOnlyEntity>(entity) &&
                                 !m_World.HasComponent<Components::PrefabInstance>(entity) &&
                                 !m_World.HasComponent<Components::SceneSubsceneInstance>(entity) &&
                                 !m_World.HasComponent<Components::Parent>(entity);
        if (!isInTheFile)
        {
            m_World.DestroyEntityImmediate(entity);
            continue;
        }
        m_World.AddComponentImmediate(entity, Components::MakeSceneEntityTag(id));
        objects.push_back({.Type = type, .Entity = entity, .Id = id});
    }
    ASSERT_GT(objects.size(), 100u);

    for (const bool isGameSave : {false, true})
    {
        const std::string text = Save({}, {.writeSimulationTick = isGameSave});
        for (Object& object : objects)
            object.Saved = LinesOfSection(text, object.Id);
        Scene::SceneWriteContext context = Scene::SceneWriteContext::ForWorld(m_World);
        context.IsGameSave = isGameSave;
        // Each object stands where its section stands, so a save writes no place.
        const FastHashMap<ECS::EntityHandle, std::int32_t, ECS::EntityHandleHash> noPlaces;
        context.PlacesToWrite = &noPlaces;
        size_t writers = 0;
        for (const Scene::ISceneComponentSchema* schema : Scene::SceneSchemaRegistry::GetAllSorted())
        {
            bool isWriter = false;
            for (const Object& object : objects)
            {
                std::vector<std::string> given;
                schema->Serialize(m_World, object.Entity, context, given);
                isWriter |= !given.empty();
                for (const std::string& line : given)
                    EXPECT_NE(std::find(object.Saved.begin(), object.Saved.end(), line), object.Saved.end())
                        << (isGameSave ? "game save, " : "save, ") << schema->GetComponentName() << ", object with "
                        << ECS::ComponentRegistry::GetComponentInfo(object.Type)->Name << ": " << line;
            }
            writers += isWriter;
        }
        EXPECT_GT(writers, 55u) << "most schemas write no line for the default component";
    }
}

// A game can give its component the simple name of an engine component. The engine's component keeps its lines.
TEST_F(SceneSaveWorkTests, AGameComponentOfTheSameNameDoesNotHideTheEngineComponent)
{
    constexpr std::string_view kGame = "SameNameGame";
    {
        const ECS::ActiveRegistrationModuleScope game(kGame, 1);
        const ECS::ComponentTypeId gameType =
            ECS::ComponentRegistry::RegisterBlobComponent("Game.SameNameProbe", sizeof(float));
        const ECS::FieldInfo fields[] = {ECS::FieldInfo{"Speed", 0, sizeof(float), ECS::FieldTypeId::Float}};
        ECS::ComponentFieldRegistry::RegisterOwned(gameType, fields, "Game.SameNameProbe");
    }
    Scene::SceneSchemaRegistry::Register(std::make_unique<SameNameProbeSchema>());
    m_World.AddComponentImmediate(AddObject("post", "Post"), SameNameProbe{});

    const std::string text = Save();
    const std::vector<ECS::ComponentTypeId> savedTypes = Scene::SceneSchemaRegistry::GetSavedComponentTypes();
    ECS::ComponentRegistry::PurgeModuleComponents(kGame, 1);
    ECS::ComponentFieldRegistry::PurgeModuleFieldTables(kGame, 1);

    EXPECT_NE(text.find("SameNameProbe.value = 1"), std::string::npos) << text;
    EXPECT_NE(std::find(savedTypes.begin(), savedTypes.end(), ECS::GetComponentTypeId<SameNameProbe>()),
              savedTypes.end())
        << "autosave does not see a write to the component";
}

TEST_F(SceneSaveWorkTests, ASaveAsksTheAssetDatabaseForAnAssetOnce)
{
    AddManyObjects();
    CountingResolver resolver;
    resolver.Root = m_Folder;
    const GUID material = GUID::Derive(GUID::Null(), "stone");
    Components::MeshRenderer renderer{};
    renderer.materialAssetGuid.Set(material);
    std::vector<ECS::EntityHandle> objects;
    m_World.GetAliveEntitiesSnapshot(objects);
    for (const ECS::EntityHandle object : objects)
        m_World.AddComponentImmediate(object, renderer);

    Scene::SceneWriteOptions options{};
    options.assetResolver = &resolver;
    const std::string text = Save({}, options);
    std::size_t references = 0;
    for (std::size_t at = text.find(material.ToString()); at != std::string::npos;
         at = text.find(material.ToString(), at + 1))
        ++references;
    EXPECT_GE(references, static_cast<std::size_t>(kManyObjects));
    EXPECT_EQ(resolver.PathQuestions, 1);
}

// The autosave timer compares the write versions of the world, so a backup of an unchanged world must change none.
TEST_F(SceneSaveWorkTests, ASecondSaveOfAnUnchangedWorldWritesNothingToIt)
{
    AddManyObjects();
    for (const char* backupOf : {"", "Old.scene"})
    {
        Scene::SceneWriteOptions options{};
        options.backupOf = backupOf;
        const std::string first = Save({}, options);
        const uint64 stamps = m_World.GetColumnStampCount();
        EXPECT_EQ(Save({}, options), first);
        EXPECT_EQ(m_World.GetColumnStampCount(), stamps) << "backup of '" << backupOf << "'";
    }
}

// The sections of siblings follow each other as the Hierarchy lists them, so the file needs no place lines. The world
// keeps its places, and an object that has none gets none.
TEST_F(SceneSaveWorkTests, ASaveWritesTheSiblingsInTheirOrderAndLeavesThePlacesOfTheWorld)
{
    const auto setOrder = [this](ECS::EntityHandle entity, std::int32_t order)
    { m_World.AddComponentImmediate(entity, Components::HierarchyOrder{order}); };
    const ECS::EntityHandle second = AddObject("second", "Second");
    const ECS::EntityHandle first = AddObject("first", "First");
    const ECS::EntityHandle made = AddObject("made", "Made");
    const ECS::EntityHandle last = AddObject("last", "Last");
    const ECS::EntityHandle child = AddObject("child", "Child", first);
    const ECS::EntityHandle grandchild = AddObject("grandchild", "Grandchild", child);
    m_World.AddComponentImmediate(made, Components::RuntimeOnlyEntity{});
    setOrder(second, 7);
    setOrder(first, -3);
    setOrder(made, 8);
    setOrder(last, 9);

    const std::string text = Save();

    EXPECT_EQ(OrderOf(first), -3);
    EXPECT_EQ(OrderOf(second), 7);
    EXPECT_EQ(OrderOf(last), 9);
    EXPECT_EQ(OrderOf(made), 8);
    EXPECT_FALSE(m_World.HasComponent<Components::HierarchyOrder>(child));
    EXPECT_FALSE(m_World.HasComponent<Components::HierarchyOrder>(grandchild));
    EXPECT_EQ(text.find("HierarchyOrder"), std::string::npos) << text;
    std::vector<std::size_t> places;
    for (const char* id : {"first", "child", "grandchild", "second", "last"})
        places.push_back(text.find(std::format("[entity id=\"{}\"", id)));
    EXPECT_TRUE(std::is_sorted(places.begin(), places.end())) << text;
    EXPECT_NE(places.back(), std::string::npos);
    EXPECT_EQ(text.find("Made"), std::string::npos);
}
} // namespace
