// The saved settings of a component are scene lines, so a restore after a code change gives each field its own value, and
// the settings of a component whose module is not loaded stay in the project file. The name of the component finds its
// settings, as it finds the component of a line in a scene file.

#include "Inspectors/SavedComponentSettings/SavedComponentSettings.h"

#include "AIECS/AiRegistry.h"
#include "AIECS/Components/AiAgent.h"
#include "AIECS/Components/AiEntityParameters.h"
#include "AssetCore/GUID.h"
#include "ComponentRelayoutFixture.h"
#include "Components/Animation/Animator.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/LocalBounds.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Terrain/Terrain.h"
#include "Components/Terrain/TerrainGrass.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "Editor/Settings/SettingsFiles.h"
#include "Editor/Settings/SettingsStore.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "EngineLogCapture.h"
#include "Inspectors/ComponentClipboard/ComponentPaste.h"
#include "Scene/SceneAssetResolver.h"
#include "Scene/SceneIOContext.h"
#include "Scene/SceneSchemaRegistry.h"
#include "ScopedGameModule.h"
#include "TerrainECS/TerrainModifierComponents.h"
#include "TestTempDir.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"
#include "UndoRedo/UndoRedoService.h"

#include <gtest/gtest.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

using namespace GameEngine;
using ECS::Test::RelayoutComponent;

namespace
{
constexpr const char* kSettingsKey = "inspector.savedComponentSettings";
constexpr const char* kDamaged = "{ \"inspector.savedComponentSettings\": [";

// Finds one asset, as the asset system does for a project's file.
class OneAsset final : public Scene::ISceneAssetResolver
{
  public:
    OneAsset(const GUID& guid, AssetType type) : m_Guid(guid), m_Type(type) {}

    std::filesystem::path GetAssetRoot() const override { return {}; }
    std::vector<std::filesystem::path> GetSourceRoots() const override { return {}; }
    std::filesystem::path ResolveAssetPath(const std::filesystem::path& authoredPath) const override
    {
        return authoredPath;
    }
    GUID ResolveGuid(const GUID& guid) const override { return guid; }
    GUID GetOrCreateAssetGuid(const std::filesystem::path&) override { return GUID::Null(); }
    bool TryGetPathAndType(const GUID& guid, std::filesystem::path& outPath, AssetType& outType) const override
    {
        if (guid != m_Guid)
            return false;
        outPath = guid.ToString();
        outType = m_Type;
        return true;
    }
    bool TryGetGuidAndType(const std::filesystem::path&, GUID&, AssetType&) const override { return false; }

  private:
    GUID m_Guid;
    AssetType m_Type;
};

// The format of a game component. It writes the line of a file, which settings do not save, and does not read it.
class UnreadFileSchema final : public Scene::ISceneComponentSchema
{
  public:
    explicit UnreadFileSchema(ECS::ComponentTypeId type) : m_Type(type) {}

    std::string_view GetComponentName() const override { return "UnreadFileProbe"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override { return m_Type; }
    bool IsSavedInSettings(const ECS::World&, ECS::EntityHandle, std::string_view) const override { return false; }
    void Serialize(const ECS::World&, ECS::EntityHandle, const Scene::SceneWriteContext&,
                   std::vector<std::string>& outLines) const override
    {
        outLines.push_back("UnreadFileProbe.file = 1");
    }
    bool ApplyProperty(ECS::World&, ECS::EntityHandle, const Scene::SceneReadContext&, std::string_view property,
                       std::string_view, std::string* outError) const override
    {
        *outError = std::string(property) + " is not read";
        return false;
    }
    bool AddDefault(ECS::World&, ECS::EntityHandle, std::string*) const override { return false; }

  private:
    ECS::ComponentTypeId m_Type;
};

class SavedComponentSettingsTest : public testing::Test
{
  protected:
    // The settings of an engine component are the lines of its scene schema. The start of the engine registers these.
    static void SetUpTestSuite() { Scene::RegisterBuiltInSceneSchemas(); }

    // The process knows each broken file, also one of the test before.
    void SetUp() override { Editor::SettingsFiles::ForgetBroken(); }
    void TearDown() override { Editor::SettingsFiles::ForgetBroken(); }

    bool Restore(const RelayoutComponent& component, const Editor::ComponentSettings& settings)
    {
        TestLog::ScopedEngineLogCapture capture(&m_Warnings, Logger::LogLevel::Warning);
        const bool restored = Editor::RestoreComponentSettings(m_World, m_Entity, component.Id(), settings, nullptr,
                                                               &m_Undo, nullptr, m_Error);
        Logger::Log::Flush();
        return restored;
    }

    // Saves the settings of an entity with `saved`, and restores them on the entity of the test, which has `present`.
    template <typename T>
    T RestoreOver(const T& saved, const T& present)
    {
        const ECS::ComponentTypeId type = ECS::GetComponentTypeId<T>();
        const ECS::EntityHandle source = m_World.CreateEntity();
        m_World.AddComponentImmediate(source, saved);
        m_World.AddComponentImmediate(m_Entity, present);
        const Editor::ComponentSettings settings{"Setting 1", Editor::ReadComponentSettings(m_World, source, type)};
        EXPECT_TRUE(Editor::RestoreComponentSettings(m_World, m_Entity, type, settings, nullptr, &m_Undo, nullptr, m_Error))
            << m_Error;
        return *m_World.GetComponent<T>(m_Entity);
    }

    // Resets the component of the entity of the test from `present` to `first`. An undo gives each byte back.
    template <typename T>
    T ResetTo(const T& first, const T& present)
    {
        const ECS::ComponentTypeId type = ECS::GetComponentTypeId<T>();
        std::vector<std::uint8_t> values;
        m_World.AddComponentImmediate(m_Entity, first);
        EXPECT_TRUE(m_World.CaptureComponentBytes(m_Entity, type, values));
        std::vector<std::uint8_t> before;
        m_World.AddComponentImmediate(m_Entity, present);
        EXPECT_TRUE(m_World.CaptureComponentBytes(m_Entity, type, before));

        EXPECT_TRUE(Editor::ResetComponentValues(m_World, m_Entity, type, std::move(values), nullptr, &m_Undo, nullptr,
                                                 m_Error))
            << m_Error;
        const T reset = *m_World.GetComponent<T>(m_Entity);
        m_Undo.Undo();
        std::vector<std::uint8_t> undone;
        EXPECT_TRUE(m_World.CaptureComponentBytes(m_Entity, type, undone));
        EXPECT_EQ(undone, before);
        return reset;
    }

    // Pastes a copy of `copied` onto the entity of the test, over the component that it has now, or as a new one. An
    // undo gives the entity its component back, or takes the new one away. `m_Notice` gets the text for the user.
    template <typename T>
    T Paste(const T& copied)
    {
        const ECS::ComponentTypeId type = ECS::GetComponentTypeId<T>();
        const ECS::EntityHandle source = m_World.CreateEntity();
        m_World.AddComponentImmediate(source, copied);
        std::vector<std::uint8_t> bytes;
        EXPECT_TRUE(m_World.CaptureComponentBytes(source, type, bytes));
        std::vector<std::uint8_t> before;
        const bool isNew = !m_World.CaptureComponentBytes(m_Entity, type, before);

        const Editor::ComponentPasteResult result = Editor::CommitComponentPaste(
            m_World, &m_Undo, nullptr, m_Entity, "Paste", {{type, std::move(bytes)}}, nullptr, nullptr);
        EXPECT_TRUE(result.Pasted) << result.Notice;
        m_Notice = result.Notice;
        const T pasted = *m_World.GetComponent<T>(m_Entity);
        m_Undo.Undo();
        std::vector<std::uint8_t> undone;
        EXPECT_EQ(m_World.CaptureComponentBytes(m_Entity, type, undone), !isNew);
        EXPECT_TRUE(isNew || ECS::ComponentFieldBytesEqual(type, before, undone));
        return pasted;
    }

    Editor::SavedComponentSettings Reopen()
    {
        TestLog::ScopedEngineLogCapture capture(&m_Warnings, Logger::LogLevel::Warning);
        Editor::SavedComponentSettings settings;
        settings.Read(m_Project.Path());
        Logger::Log::Flush();
        return settings;
    }

    template <typename T>
    static ECS::ComponentTypeId RegisterBlob(const char* name, const std::vector<ECS::FieldInfo>& fields)
    {
        const ECS::ComponentTypeId type = ECS::ComponentRegistry::RegisterBlobComponent(name, sizeof(T));
        ECS::ComponentFieldRegistry::RegisterOwned(type, fields, name);
        const T defaults{};
        ECS::ComponentFactory::RegisterDefaultBytes(type, &defaults, sizeof(T), false);
        return type;
    }

    template <typename T>
    bool SetBlob(ECS::ComponentTypeId type, const T& value)
    {
        std::vector<std::uint8_t> bytes(sizeof(T));
        std::memcpy(bytes.data(), &value, sizeof(T));
        return m_World.ApplyComponentBytesImmediate(m_Entity, type, bytes);
    }

    template <typename T>
    T GetBlob(ECS::ComponentTypeId type) const
    {
        T value{};
        std::vector<std::uint8_t> bytes;
        if (m_World.CaptureComponentBytes(m_Entity, type, bytes) && bytes.size() == sizeof(T))
            std::memcpy(&value, bytes.data(), sizeof(T));
        else
            ADD_FAILURE() << "the entity does not have the component";
        return value;
    }

    void WriteProject(const nlohmann::json& settings)
    {
        Editor::SettingsStore store = Editor::OpenProjectSettings(m_Project.Path());
        std::string error;
        ASSERT_TRUE(store.Load(&error)) << error;
        store.SetJson(kSettingsKey, settings);
        ASSERT_TRUE(store.Save(&error)) << error;
    }

    // Breaks the project settings file, as an edit by hand can do, and gives its path.
    std::filesystem::path DamageProject()
    {
        const std::filesystem::path file = Editor::OpenProjectSettings(m_Project.Path()).GetFilePath();
        std::filesystem::create_directories(file.parent_path());
        std::ofstream(file, std::ios::binary | std::ios::trunc) << kDamaged;
        return file;
    }

    static std::string ReadText(const std::filesystem::path& file)
    {
        std::ostringstream text;
        text << std::ifstream(file, std::ios::binary).rdbuf();
        return text.str();
    }

    // The names of the settings that the menu of `component` shows.
    static std::vector<std::string> Names(const Editor::SavedComponentSettings& settings,
                                          ECS::ComponentTypeId component)
    {
        std::vector<std::string> names;
        for (const Editor::ComponentSettings* item : settings.Of(component))
            names.push_back(item->Name);
        return names;
    }

    // Saves settings of `component` with `value`. `world` belongs to the test: a game module goes before m_World does.
    bool SaveValue(Editor::SavedComponentSettings& settings, const RelayoutComponent& component, ECS::World& world,
                   ECS::EntityHandle entity, float value)
    {
        return component.Set(world, entity, {value}) &&
               settings.Add(component.Id(), Editor::ReadComponentSettings(world, entity, component.Id()), m_Error);
    }

    // The value that `component` has after a restore of each of its settings, in the order of the menu.
    std::vector<float> RestoredValues(const Editor::SavedComponentSettings& settings,
                                      const RelayoutComponent& component, ECS::World& world, ECS::EntityHandle entity)
    {
        std::vector<float> values;
        for (const Editor::ComponentSettings* item : settings.Of(component.Id()))
        {
            EXPECT_TRUE(Editor::RestoreComponentSettings(world, entity, component.Id(), *item, nullptr, nullptr,
                                                         nullptr, m_Error))
                << item->Name << ": " << m_Error;
            values.push_back(component.Get(world, entity).at(0));
        }
        return values;
    }

    const ECS::ComponentTypeId m_Light = ECS::GetComponentTypeId<Components::Light>();
    const ECS::ComponentTypeId m_Terrain = ECS::GetComponentTypeId<Components::Terrain>();
    TestUtils::ScopedTempDir m_Project{TestUtils::MakeUniqueTempDirectory("ge_saved_component_settings")};
    ECS::World m_World;
    ECS::EntityHandle m_Entity = m_World.CreateEntity();
    Editor::UndoRedoService m_Undo;
    std::vector<std::string> m_Warnings;
    std::string m_Error;
    std::string m_Notice; // of the last Paste
};
} // namespace

TEST_F(SavedComponentSettingsTest, ARestoreAfterACodeChangeGivesEachFieldItsOwnValue)
{
    RelayoutComponent stats("SavedSettingsStats", {{"Health"}, {"Armor"}});
    ASSERT_TRUE(stats.Set(m_World, m_Entity, {100.0f, 20.0f}));
    Editor::SavedComponentSettings settings;
    settings.Read(m_Project.Path());
    ASSERT_TRUE(settings.Add(stats.Id(), Editor::ReadComponentSettings(m_World, m_Entity, stats.Id()), m_Error))
        << m_Error;

    stats.Relayout(m_World, {{"Shield"}, {"Armor"}, {"Health"}});
    ASSERT_TRUE(stats.Set(m_World, m_Entity, {5.0f, 1.0f, 2.0f}));
    const Editor::SavedComponentSettings reopened = Reopen();
    ASSERT_EQ(reopened.Of(stats.Id()).size(), 1u);
    EXPECT_TRUE(Restore(stats, *reopened.Of(stats.Id())[0])) << m_Error;

    EXPECT_EQ(stats.Get(m_World, m_Entity), (std::vector<float>{5.0f, 20.0f, 100.0f})) << "Shield has no line";
    EXPECT_TRUE(m_Warnings.empty());
    ASSERT_EQ(m_Undo.GetUndoCount(), 1u);
    m_Undo.Undo();
    EXPECT_EQ(stats.Get(m_World, m_Entity), (std::vector<float>{5.0f, 1.0f, 2.0f}));
}

TEST_F(SavedComponentSettingsTest, TheSettingsOfAComponentThatIsNotLoadedStayInTheFile)
{
    WriteProject({{{"component", "NoModuleHasThis"},
                   {"items", {{{"name", "Setting 1"}, {"lines", {"NoModuleHasThis.Height = 2"}}}}}}});
    Editor::SavedComponentSettings settings = Reopen();
    ASSERT_TRUE(settings.Add(m_Light, {"Light.Range = 3"}, m_Error)) << m_Error;

    const Editor::SavedComponentSettings reopened = Reopen();
    EXPECT_EQ(reopened.Of(m_Light).size(), 1u);
    const TestUtils::ScopedGameModule game;
    const RelayoutComponent loaded = game.AddComponent("Game::NoModuleHasThis");
    ASSERT_EQ(reopened.Of(loaded.Id()).size(), 1u);
    EXPECT_EQ(reopened.Of(loaded.Id())[0]->Lines, std::vector<std::string>{"NoModuleHasThis.Height = 2"});
    EXPECT_TRUE(m_Warnings.empty());
}

TEST_F(SavedComponentSettingsTest, ASaveKeepsTheSettingsThatAnotherEditorWroteAfterTheRead)
{
    Editor::SavedComponentSettings settings = Reopen();
    ASSERT_TRUE(Reopen().Add(m_Terrain, {"Terrain.seaLevel = 1"}, m_Error)) << m_Error;
    ASSERT_TRUE(settings.Add(m_Light, {"Light.Range = 2"}, m_Error)) << m_Error;
    EXPECT_EQ(settings.Of(m_Terrain).size(), 1u);
    EXPECT_EQ(Reopen().Of(m_Terrain).size(), 1u);
    EXPECT_EQ(Reopen().Of(m_Light).size(), 1u);
}

TEST_F(SavedComponentSettingsTest, ASaveIntoAFileThatWasNeverReadChangesNothingAndSaysWhy)
{
    const std::filesystem::path file = DamageProject();
    Editor::SavedComponentSettings settings = Reopen();

    EXPECT_FALSE(settings.Add(m_Light, {"Light.Range = 1"}, m_Error));
    EXPECT_NE(m_Error.find(PathToNativeUtf8(file.filename())), std::string::npos) << m_Error;
    EXPECT_TRUE(settings.Of(m_Light).empty());
    EXPECT_EQ(ReadText(file), kDamaged);
}

// The file broke while the editor ran: the notice names it until a person repairs it, and then the save is in it.
TEST_F(SavedComponentSettingsTest, ASaveIntoAFileThatBrokeIsAnnouncedAndWaitsForTheRepair)
{
    Editor::SavedComponentSettings settings = Reopen();
    ASSERT_TRUE(settings.Add(m_Light, {"Light.Range = 1"}, m_Error)) << m_Error;
    const std::string right = ReadText(Editor::OpenProjectSettings(m_Project.Path()).GetFilePath());
    const std::filesystem::path file = DamageProject();

    ASSERT_TRUE(settings.Add(m_Light, {"Light.Range = 2"}, m_Error)) << m_Error;
    EXPECT_EQ(settings.Of(m_Light).size(), 2u);
    EXPECT_EQ(ReadText(file), kDamaged);
    const std::vector<Editor::SettingsFiles::BrokenFile> announced = Editor::SettingsFiles::ListBroken();
    ASSERT_EQ(announced.size(), 1u);
    EXPECT_EQ(announced[0].File, file);
    EXPECT_TRUE(announced[0].HasChanges);

    std::ofstream(file, std::ios::binary | std::ios::trunc) << right << '\n';
    EXPECT_TRUE(Editor::SettingsFiles::TryAgain().empty()) << "each change is saved";
    EXPECT_TRUE(Editor::SettingsFiles::ListBroken().empty());
    EXPECT_EQ(Reopen().Of(m_Light).size(), 2u);
}

TEST_F(SavedComponentSettingsTest, ARestoreNamesTheValuesThatItLeavesOutAndAppliesTheOthers)
{
    const RelayoutComponent stats("SavedSettingsLeftOut", {{"Health"}, {"Armor"}});
    ASSERT_TRUE(stats.Set(m_World, m_Entity, {1.0f, 2.0f}));
    EXPECT_TRUE(Restore(stats, {"Setting 1",
                                {"SavedSettingsLeftOut.Speed = 9", "SavedSettingsLeftOut.Health = Heavy",
                                 "SavedSettingsLeftOut.Armor = 20"}}))
        << m_Error;
    EXPECT_EQ(stats.Get(m_World, m_Entity), (std::vector<float>{1.0f, 20.0f}));
    ASSERT_EQ(m_Warnings.size(), 1u);
    for (const char* field : {"speed", "health"})
        EXPECT_NE(ToLowerAscii(m_Warnings[0]).find(field), std::string::npos) << m_Warnings[0];
}

TEST_F(SavedComponentSettingsTest, ARestoreThatCanWriteNothingChangesNothingAndSaysWhy)
{
    const RelayoutComponent stats("SavedSettingsRefused", {{"Health"}});
    ASSERT_TRUE(stats.Set(m_World, m_Entity, {1.0f}));
    EXPECT_FALSE(Restore(stats, {"Setting 1", {"", "SavedSettingsRefused.Speed = 9"}}));
    EXPECT_EQ(stats.Get(m_World, m_Entity), std::vector<float>{1.0f});
    EXPECT_NE(ToLowerAscii(m_Error).find("speed"), std::string::npos) << m_Error;
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
}

// The saved lines hold no link to an entity: its handle has no meaning in another scene or session.
TEST_F(SavedComponentSettingsTest, ARestoreLeavesTheLinkToAnotherEntityAsItIs)
{
    struct Seeker
    {
        ECS::EntityHandle Target;
        float Range = 0.0f;
        float Unused = 0.0f;
    };
    const ECS::ComponentTypeId type = RegisterBlob<Seeker>(
        "SavedSettingsSeeker",
        {{"Target", offsetof(Seeker, Target), sizeof(ECS::EntityHandle), ECS::FieldTypeId::EntityHandle},
         {"Range", offsetof(Seeker, Range), sizeof(float), ECS::FieldTypeId::Float}});
    const ECS::EntityHandle first = m_World.CreateEntity();
    const ECS::EntityHandle second = m_World.CreateEntity();
    ASSERT_TRUE(SetBlob(type, Seeker{first, 10.0f}));
    const Editor::ComponentSettings settings{"Setting 1", Editor::ReadComponentSettings(m_World, m_Entity, type)};
    ASSERT_EQ(settings.Lines.size(), 1u) << Join(settings.Lines, "\n");

    ASSERT_TRUE(SetBlob(type, Seeker{second, 30.0f}));
    ASSERT_TRUE(Editor::RestoreComponentSettings(m_World, m_Entity, type, settings, nullptr, &m_Undo, nullptr, m_Error)) << m_Error;
    const Seeker restored = GetBlob<Seeker>(type);
    EXPECT_EQ(restored.Range, 10.0f);
    EXPECT_EQ(restored.Target, second);
}

// A load could not read two fields of the light, so a save writes their texts. A reset ends both, also of a field that has
// its value already. A restore ends the text of a field that gets another value. A notice names each text that ends, and an
// undo gives it back.
TEST_F(SavedComponentSettingsTest, AResetEndsEachUnreadTextAndARestoreTheOnesOfTheFieldsThatItChanges)
{
    const Components::Light light{};
    m_World.AddComponentImmediate(m_Entity, light);
    const auto keep = [this](const char* field)
    {
        ECS::PreservedField line;
        line.Component = "Light";
        line.Field = field;
        line.RawText = "far";
        line.TypeId = m_Light;
        line.FieldSize = sizeof(float);
        ASSERT_TRUE(ECS::CapturePreservedFieldBytes(m_World, m_Entity, line, line.FallbackBytes));
        m_World.GetUnresolvedComponents().AddField(m_Entity, std::move(line));
    };
    const auto keptFields = [this]
    {
        std::vector<std::string> fields;
        if (const auto* lines = m_World.GetUnresolvedComponents().FieldsFor(m_Entity))
            for (const ECS::PreservedField& line : *lines)
                fields.push_back(line.Field);
        std::ranges::sort(fields);
        return fields;
    };
    keep("Range");
    keep("Intensity");
    std::vector<std::uint8_t> values;
    ASSERT_TRUE(m_World.CaptureComponentBytes(m_Entity, m_Light, values));
    ASSERT_TRUE(Editor::ResetComponentValues(m_World, m_Entity, m_Light, values, nullptr, &m_Undo, nullptr, m_Error))
        << m_Error;
    EXPECT_TRUE(keptFields().empty()) << Join(keptFields(), ", ");
    for (const char* text : {"Light.Range = far", "Light.Intensity = far"})
        EXPECT_NE(m_Error.find(text), std::string::npos) << m_Error;
    ASSERT_EQ(m_Undo.GetUndoCount(), 1u);
    m_Undo.Undo();
    EXPECT_EQ(keptFields(), (std::vector<std::string>{"Intensity", "Range"}));

    Editor::ComponentSettings settings{"Setting 1", Editor::ReadComponentSettings(m_World, m_Entity, m_Light)};
    ASSERT_TRUE(Editor::RestoreComponentSettings(m_World, m_Entity, m_Light, settings, nullptr, &m_Undo, nullptr, m_Error))
        << m_Error;
    EXPECT_EQ(m_Error, "");
    EXPECT_EQ(keptFields(), (std::vector<std::string>{"Intensity", "Range"})) << "the values are the present ones";

    settings.Lines = {"Light.Range = 3", "Light.Intensity = " + std::to_string(light.Intensity)};
    ASSERT_NE(light.Range, 3.0f);
    ASSERT_TRUE(Editor::RestoreComponentSettings(m_World, m_Entity, m_Light, settings, nullptr, &m_Undo, nullptr, m_Error))
        << m_Error;
    EXPECT_NE(m_Error.find("Light.Range = far"), std::string::npos) << m_Error;
    EXPECT_EQ(m_Error.find("Light.Intensity"), std::string::npos) << m_Error;
    EXPECT_EQ(keptFields(), std::vector<std::string>{"Intensity"});
    m_Undo.Undo();
    EXPECT_EQ(keptFields(), (std::vector<std::string>{"Intensity", "Range"}));
}

TEST_F(SavedComponentSettingsTest, ARestoreSetsASavedAssetAndClearsAnAssetFieldThatWasEmpty)
{
    struct Look
    {
        GUID Model;
        GUID Icon;
    };
    const ECS::ComponentTypeId type =
        RegisterBlob<Look>("SavedSettingsLook", {{"Model", offsetof(Look, Model), 16, ECS::FieldTypeId::AssetGuid},
                                                 {"Icon", offsetof(Look, Icon), 16, ECS::FieldTypeId::AssetGuid}});
    const GUID saved = GUID::Generate();
    ASSERT_TRUE(SetBlob(type, Look{saved, {}}));
    const Editor::ComponentSettings settings{"Setting 1", Editor::ReadComponentSettings(m_World, m_Entity, type)};

    ASSERT_TRUE(SetBlob(type, Look{GUID::Generate(), GUID::Generate()}));
    ASSERT_TRUE(Editor::RestoreComponentSettings(m_World, m_Entity, type, settings, nullptr, &m_Undo, nullptr, m_Error)) << m_Error;
    EXPECT_EQ(GetBlob<Look>(type).Model, saved);
    EXPECT_TRUE(GetBlob<Look>(type).Icon.IsNull());
}

TEST_F(SavedComponentSettingsTest, AnItemWithoutLinesInTheFileHidesNoOtherItem)
{
    WriteProject({{{"component", "Light"},
                   {"items", {{{"name", "Setting 1"}}, {{"name", "Setting 2"}, {"lines", {"Light.Range = 2"}}}}}}});
    const Editor::SavedComponentSettings settings = Reopen();
    EXPECT_EQ(Names(settings, m_Light), std::vector<std::string>{"Setting 2"});
}

// The settings can hold half of the source of an embedded clip, because the component can.
TEST_F(SavedComponentSettingsTest, ARestoreLeavesOutHalfAClipSourceAndAppliesTheOtherValues)
{
    Components::Animator saved{};
    saved.clipSourceAnimationIndex = 2;
    saved.speedScale = 3.0f;
    saved.rootMotionLocal = !saved.rootMotionLocal;
    TestLog::ScopedEngineLogCapture capture(&m_Warnings, Logger::LogLevel::Warning);
    const Components::Animator restored = RestoreOver(saved, Components::Animator{});
    Logger::Log::Flush();
    EXPECT_EQ(restored.speedScale, 3.0f);
    EXPECT_EQ(restored.rootMotionLocal, saved.rootMotionLocal);
    EXPECT_EQ(restored.clipSourceAnimationIndex, Components::Animator{}.clipSourceAnimationIndex);
    ASSERT_EQ(m_Warnings.size(), 1u);
    EXPECT_NE(m_Warnings[0].find("embedded clip"), std::string::npos) << m_Warnings[0];
}

TEST_F(SavedComponentSettingsTest, AFullListDropsItsOldestSettingsAndEachNameStaysItsOwn)
{
    Editor::SavedComponentSettings settings;
    settings.Read(m_Project.Path());
    for (std::size_t count = 0; count < Editor::SavedComponentSettings::kMaxPerName + 2; ++count)
        ASSERT_TRUE(settings.Add(m_Light, {"Light.Range = " + std::to_string(count)}, m_Error)) << m_Error;
    const std::vector<std::string> names = Names(settings, m_Light);
    ASSERT_EQ(names.size(), Editor::SavedComponentSettings::kMaxPerName);
    EXPECT_EQ(names.front(), "Setting 3");
    EXPECT_EQ(names.back(), "Setting 26");
}

// Settings that were saved as "SavedHealth" could be of each component with that name, as a line of a scene file could.
TEST_F(SavedComponentSettingsTest, SettingsUnderANameThatIsNotClearAreHiddenWithANoticeAndComeBack)
{
    const TestUtils::ScopedGameModule game;
    const RelayoutComponent combat = game.AddComponent("Combat::SavedHealth");
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    Editor::SavedComponentSettings settings = Reopen();
    ASSERT_TRUE(SaveValue(settings, combat, world, entity, 10.0f)) << m_Error;
    ASSERT_TRUE(SaveValue(settings, combat, world, entity, 20.0f)) << m_Error;
    {
        const TestUtils::ScopedGameModule other("AnotherGameModule");
        const RelayoutComponent vehicles = other.AddComponent("Vehicles::SavedHealth");
        settings = Reopen();
        for (const RelayoutComponent& component : {combat, vehicles})
        {
            EXPECT_TRUE(settings.Of(component.Id()).empty());
            const Editor::SavedComponentSettings::Notice notice = settings.DescribeHidden(component.Id());
            EXPECT_EQ(notice.Row, "2 Settings of \"SavedHealth\" Not Shown");
            for (const char* name : {"'Combat::SavedHealth'", "'Vehicles::SavedHealth'"})
                EXPECT_NE(notice.Tooltip.find(name), std::string::npos) << notice.Tooltip;
        }
        EXPECT_TRUE(settings.DescribeHidden(m_Light).Row.empty());
        ASSERT_TRUE(SaveValue(settings, combat, world, entity, 30.0f)) << m_Error;
        EXPECT_EQ(Names(settings, combat.Id()), std::vector<std::string>{"Setting 3"});
        EXPECT_FALSE(settings.DescribeHidden(combat.Id()).Row.empty());
        EXPECT_TRUE(settings.Of(vehicles.Id()).empty());
    }

    settings = Reopen();
    EXPECT_EQ(Names(settings, combat.Id()), (std::vector<std::string>{"Setting 1", "Setting 2", "Setting 3"}));
    EXPECT_TRUE(settings.DescribeHidden(combat.Id()).Row.empty());
    EXPECT_EQ(RestoredValues(settings, combat, world, entity), (std::vector<float>{10.0f, 20.0f, 30.0f}));
}

// An entity of the open scene still has the component that a reload moved to another namespace. A file gives it its
// short name, and that name finds the new component.
TEST_F(SavedComponentSettingsTest, AComponentThatAReloadMovedToAnotherNamespaceKeepsItsSettings)
{
    const TestUtils::ScopedGameModule before("ScopedGameModule", 1);
    const TestUtils::ScopedGameModule after("ScopedGameModule", 2);
    const RelayoutComponent old = before.AddComponent("Combat::SavedMoved");
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    Editor::SavedComponentSettings settings = Reopen();
    ASSERT_TRUE(SaveValue(settings, old, world, entity, 10.0f)) << m_Error;
    ASSERT_TRUE(SaveValue(settings, old, world, entity, 20.0f)) << m_Error;

    const RelayoutComponent moved = after.AddComponent("Vitals::SavedMoved");
    settings = Reopen();
    EXPECT_EQ(Names(settings, old.Id()), (std::vector<std::string>{"Setting 1", "Setting 2"}));
    EXPECT_EQ(Names(settings, moved.Id()), Names(settings, old.Id()));
    ASSERT_TRUE(SaveValue(settings, old, world, entity, 30.0f)) << m_Error;
    EXPECT_EQ(Names(settings, old.Id()), (std::vector<std::string>{"Setting 1", "Setting 2", "Setting 3"}));
    EXPECT_EQ(RestoredValues(settings, old, world, entity), (std::vector<float>{10.0f, 20.0f, 30.0f}));
}

TEST_F(SavedComponentSettingsTest, AComponentOfTheGameSaysNothingAboutTheSettingsOfTheEngineComponentWithItsName)
{
    const TestUtils::ScopedGameModule game;
    const RelayoutComponent gameLight = game.AddComponent("Combat::Light");
    Editor::SavedComponentSettings settings = Reopen();
    ASSERT_TRUE(settings.Add(m_Light, {"Light.Range = 2"}, m_Error)) << m_Error;
    EXPECT_EQ(settings.Of(m_Light).size(), 1u);
    EXPECT_TRUE(settings.Of(gameLight.Id()).empty());
    EXPECT_TRUE(settings.DescribeHidden(gameLight.Id()).Row.empty());
    ASSERT_TRUE(settings.Add(gameLight.Id(), {"Combat::Light.Value = 3"}, m_Error)) << m_Error;
    EXPECT_EQ(Names(settings, gameLight.Id()), std::vector<std::string>{"Setting 1"});
}

// The points of a spline are in the spline service: neither the bytes of the component nor its lines alone bring it back.
TEST_F(SavedComponentSettingsTest, AComponentWithItsDataInAStoreHasNoSettings)
{
    m_World.AddComponentImmediate(m_Entity, Components::SplineComponent{});
    std::string_view reason;
    EXPECT_TRUE(Editor::ReadComponentSettings(m_World, m_Entity, ECS::GetComponentTypeId<Components::SplineComponent>(),
                                              &reason)
                    .empty());
    EXPECT_FALSE(reason.empty());
}

TEST_F(SavedComponentSettingsTest, AListOfLinksToEntitiesIsNotSaved)
{
    Components::AiEntityParameters links{};
    ASSERT_TRUE(links.Set(1, m_World.CreateEntity()));
    m_World.AddComponentImmediate(m_Entity, links);
    std::string_view reason;
    const std::vector<std::string> lines = Editor::ReadComponentSettings(
        m_World, m_Entity, ECS::GetComponentTypeId<Components::AiEntityParameters>(), &reason);
    EXPECT_TRUE(lines.empty()) << Join(lines, "\n");
    EXPECT_NE(reason.find("links"), std::string_view::npos) << reason;
}

TEST_F(SavedComponentSettingsTest, ARestoreClearsEachTerrainFieldThatWasEmpty)
{
    const Components::Terrain plain{};
    Components::Terrain set{};
    set.TerrainAssetGuid.Set(GUID::Generate());
    std::strcpy(set.HeightFunction, "Hills");
    set.BaseSeed = 7;
    set.StreamingRadius = 500.0f;
    set.PlanetRadius = 9000.0f;
    set.AtmosphereMode = Components::TerrainAtmosphereMode::HeightMeters;
    set.AtmosphereShare = 0.5f;
    set.AtmosphereHeight = 40.0f;
    set.SeaLevel = 12.0f;
    set.BehindCameraDetail = Components::TerrainBehindCameraDetail::AlwaysKeep;
    set.LayerAlbedoTexture[1].Set(GUID::Generate());
    set.LayerTiling[3] = 4.0f;
    set.LayerHexTiling = 0b101u;

    const Components::Terrain restored = RestoreOver(plain, set);
    EXPECT_TRUE(restored.TerrainAssetGuid.IsNull());
    EXPECT_STREQ(restored.HeightFunction, "");
    EXPECT_EQ(restored.BaseSeed, plain.BaseSeed);
    EXPECT_EQ(restored.StreamingRadius, plain.StreamingRadius);
    EXPECT_EQ(restored.PlanetRadius, plain.PlanetRadius);
    EXPECT_EQ(restored.AtmosphereMode, plain.AtmosphereMode);
    EXPECT_EQ(restored.AtmosphereShare, plain.AtmosphereShare);
    EXPECT_EQ(restored.AtmosphereHeight, plain.AtmosphereHeight);
    EXPECT_EQ(restored.SeaLevel, Components::kNoTerrainSeaLevel);
    EXPECT_EQ(restored.BehindCameraDetail, plain.BehindCameraDetail);
    EXPECT_TRUE(restored.LayerAlbedoTexture[1].IsNull());
    EXPECT_EQ(restored.LayerTiling[3], 1.0f);
    EXPECT_EQ(restored.LayerHexTiling, 0u);
}

// A scene save makes the library of a terrain that has none, so no library is not a choice. The roles are slots of the
// library.
TEST_F(SavedComponentSettingsTest, ATerrainKeepsItsMaterialLibraryWhenTheSettingsHaveNone)
{
    Components::Terrain sand{};
    sand.MaterialLibraryGuid.Set(GUID::Generate());
    sand.LayerRoleSlot[2] = 9;
    Components::Terrain snow{};
    snow.MaterialLibraryGuid.Set(GUID::Generate());
    snow.LayerRoleSlot[2] = 5;

    const Components::Terrain kept = RestoreOver(Components::Terrain{}, sand);
    EXPECT_EQ(kept.MaterialLibraryGuid.ToGuid(), sand.MaterialLibraryGuid.ToGuid());
    EXPECT_EQ(kept.LayerRoleSlot[2], 9u);
    const Components::Terrain replaced = RestoreOver(snow, sand);
    EXPECT_EQ(replaced.MaterialLibraryGuid.ToGuid(), snow.MaterialLibraryGuid.ToGuid());
    EXPECT_EQ(replaced.LayerRoleSlot[2], 5u);
}

// The editor writes such a file for the entity, so the settings of another time or of another entity do not replace it.
TEST_F(SavedComponentSettingsTest, ARestoreKeepsTheFileThatTheEditorWroteForTheEntity)
{
    const GUID file = GUID::Generate();
    Components::Terrain planet{};
    planet.HeightLayerGuid.Set(file);
    EXPECT_EQ(RestoreOver(Components::Terrain{}, planet).HeightLayerGuid.ToGuid(), file);
    Components::TerrainSculptZone sculpt{};
    sculpt.PayloadRef.Set(file);
    EXPECT_EQ(RestoreOver(Components::TerrainSculptZone{}, sculpt).PayloadRef.ToGuid(), file);
    Components::TerrainPaintZone paint{};
    paint.PayloadRef.Set(file);
    EXPECT_EQ(RestoreOver(Components::TerrainPaintZone{}, paint).PayloadRef.ToGuid(), file);
    Components::TerrainColorZone color{};
    color.PayloadRef.Set(file);
    EXPECT_EQ(RestoreOver(Components::TerrainColorZone{}, color).PayloadRef.ToGuid(), file);

    // The user chooses the painted cells of a surface, and the editor writes its baked tiles.
    Components::NavigationSurface surface{};
    surface.BakedData.Set(file);
    surface.AuthoredCells.Set(file);
    const Components::NavigationSurface restored = RestoreOver(Components::NavigationSurface{}, surface);
    EXPECT_EQ(restored.BakedData.ToGuid(), file);
    EXPECT_TRUE(restored.AuthoredCells.IsNull());
}

// The values that the Inspector remembers can be older than the file.
TEST_F(SavedComponentSettingsTest, AResetKeepsTheFileThatTheEditorWroteForTheEntity)
{
    const GUID file = GUID::Generate();
    Components::Terrain planet{};
    planet.HeightLayerGuid.Set(file);
    planet.BakeOriginScene = GUID::Generate();
    planet.PlanetRadius = 9000.0f;
    // After a Save As, the remembered values name the sculpt of the first scene.
    Components::Terrain first{};
    first.HeightLayerGuid.Set(GUID::Generate());
    const Components::Terrain planetAfter = ResetTo(first, planet);
    EXPECT_EQ(planetAfter.HeightLayerGuid.ToGuid(), file) << "the reset took the sculpt away";
    EXPECT_EQ(planetAfter.BakeOriginScene, planet.BakeOriginScene);
    EXPECT_EQ(planetAfter.PlanetRadius, Components::Terrain{}.PlanetRadius);

    Components::TerrainSculptZone zone{};
    zone.PayloadRef.Set(file);
    zone.ExtentX = 77.0f;
    const Components::TerrainSculptZone zoneAfter = ResetTo(Components::TerrainSculptZone{}, zone);
    EXPECT_EQ(zoneAfter.PayloadRef.ToGuid(), file) << "the reset took the samples of the zone away";
    EXPECT_EQ(zoneAfter.ExtentX, Components::TerrainSculptZone{}.ExtentX);

    // The user chooses the painted cells of a surface, and the editor writes its baked tiles.
    Components::NavigationSurface surface{};
    surface.BakedData.Set(file);
    surface.AuthoredCells.Set(file);
    const Components::NavigationSurface surfaceAfter = ResetTo(Components::NavigationSurface{}, surface);
    EXPECT_EQ(surfaceAfter.BakedData.ToGuid(), file);
    EXPECT_TRUE(surfaceAfter.AuthoredCells.IsNull());
}

// Two entities that name one file write over each other's data at the next stroke.
TEST_F(SavedComponentSettingsTest, APasteOverAComponentKeepsTheFileOfTheTarget)
{
    const GUID file = GUID::Generate();
    Components::Terrain planet{};
    planet.HeightLayerGuid.Set(GUID::Generate());
    planet.PlanetRadius = 9000.0f;
    Components::Terrain targetPlanet{};
    targetPlanet.HeightLayerGuid.Set(file);
    m_World.AddComponentImmediate(m_Entity, targetPlanet);
    const Components::Terrain pastedPlanet = Paste(planet);
    EXPECT_EQ(pastedPlanet.HeightLayerGuid.ToGuid(), file) << "the paste took the sculpt of the other planet";
    EXPECT_EQ(pastedPlanet.PlanetRadius, 9000.0f);
    EXPECT_NE(m_Notice.find("To get the ground too, duplicate the object that has it."), std::string::npos) << m_Notice;

    Components::TerrainSculptZone zone{};
    zone.PayloadRef.Set(GUID::Generate());
    zone.ExtentX = 77.0f;
    Components::TerrainSculptZone targetZone{};
    targetZone.PayloadRef.Set(file);
    m_World.AddComponentImmediate(m_Entity, targetZone);
    const Components::TerrainSculptZone pastedZone = Paste(zone);
    EXPECT_EQ(pastedZone.PayloadRef.ToGuid(), file) << "the paste took the samples of the other modifier";
    EXPECT_EQ(pastedZone.ExtentX, 77.0f);
    EXPECT_FALSE(m_Notice.empty());

    // The copy can be of the same entity. Then the paste leaves no ground out.
    Paste(targetZone);
    EXPECT_EQ(m_Notice, "");
}

TEST_F(SavedComponentSettingsTest, APasteOverAComponentWithoutAFileGivesItNone)
{
    Components::Terrain planet{};
    planet.HeightLayerGuid.Set(GUID::Generate());
    m_World.AddComponentImmediate(m_Entity, Components::Terrain{});
    EXPECT_TRUE(Paste(planet).HeightLayerGuid.IsNull()) << "two planets name one sculpt file";

    Components::TerrainColorZone zone{};
    zone.PayloadRef.Set(GUID::Generate());
    m_World.AddComponentImmediate(m_Entity, Components::TerrainColorZone{});
    EXPECT_TRUE(Paste(zone).PayloadRef.IsNull()) << "two modifiers name one file";
}

// Two terrains that name one tile set draw the same ground, and the one that is deleted first frees it.
TEST_F(SavedComponentSettingsTest, APasteOverATerrainKeepsWhatTheRunningEditorHoldsForIt)
{
    Components::Terrain copied{};
    copied.TerrainDataHandle = 3;
    copied.TerrainDataGeneration = 1;
    copied.TiledTerrainHandle = 4;
    copied.TiledTerrainGeneration = 2;
    copied.DrawOrderFrame = 10;
    copied.BakeOriginScene = GUID::Generate();
    copied.SizeX = 512.0f;
    Components::Terrain target{};
    target.TiledTerrainHandle = 7;
    target.TiledTerrainGeneration = 5;
    target.DrawOrderFrame = 20;
    m_World.AddComponentImmediate(m_Entity, target);
    const Components::Terrain pasted = Paste(copied);
    EXPECT_EQ(pasted.TiledTerrainHandle, 7u) << "two terrains name one tile set";
    EXPECT_EQ(pasted.TiledTerrainGeneration, 5u);
    EXPECT_EQ(pasted.TerrainDataHandle, 0u);
    EXPECT_EQ(pasted.TerrainDataGeneration, 0u);
    EXPECT_EQ(pasted.DrawOrderFrame, 20u);
    EXPECT_TRUE(pasted.BakeOriginScene.IsNull()) << "the terrain names the scene that it was copied from";
    EXPECT_EQ(pasted.SizeX, 512.0f);
    EXPECT_EQ(m_Notice, "");
}

// No library is not a choice, and a library is one: two terrains can share it.
TEST_F(SavedComponentSettingsTest, APasteOverATerrainKeepsItsLibraryWhenTheCopyHasNone)
{
    Components::Terrain sand{};
    sand.MaterialLibraryGuid.Set(GUID::Generate());
    sand.LayerRoleSlot[2] = 9;
    m_World.AddComponentImmediate(m_Entity, sand);
    const Components::Terrain kept = Paste(Components::Terrain{});
    EXPECT_EQ(kept.MaterialLibraryGuid.ToGuid(), sand.MaterialLibraryGuid.ToGuid());
    EXPECT_EQ(kept.LayerRoleSlot[2], 9u);

    Components::Terrain snow{};
    snow.MaterialLibraryGuid.Set(GUID::Generate());
    snow.LayerRoleSlot[2] = 5;
    const Components::Terrain shared = Paste(snow);
    EXPECT_EQ(m_Notice, "");
    EXPECT_EQ(shared.MaterialLibraryGuid.ToGuid(), snow.MaterialLibraryGuid.ToGuid());
    EXPECT_EQ(shared.LayerRoleSlot[2], 5u);
}

TEST_F(SavedComponentSettingsTest, APasteAsANewComponentTakesTheSettingsAndNamesNoFile)
{
    Components::Terrain planet{};
    planet.HeightLayerGuid.Set(GUID::Generate());
    planet.MaterialLibraryGuid.Set(GUID::Generate());
    planet.TiledTerrainHandle = 4;
    planet.PlanetRadius = 9000.0f;
    const Components::Terrain pasted = Paste(planet);
    EXPECT_TRUE(pasted.HeightLayerGuid.IsNull()) << "two planets name one sculpt file";
    EXPECT_EQ(pasted.TiledTerrainHandle, 0u) << "two terrains name one tile set";
    EXPECT_EQ(pasted.MaterialLibraryGuid.ToGuid(), planet.MaterialLibraryGuid.ToGuid());
    EXPECT_EQ(pasted.PlanetRadius, 9000.0f);
}

TEST_F(SavedComponentSettingsTest, AWriteThatWouldLoseAFileChangesNothingAndSaysWhy)
{
    const TestUtils::ScopedGameModule game;
    const RelayoutComponent probe = game.AddComponent("UnreadFileProbe");
    game.AddSchema(std::make_unique<UnreadFileSchema>(probe.Id()));
    std::vector<std::uint8_t> values;
    ASSERT_TRUE(probe.Set(m_World, m_Entity, {1.0f}));
    ASSERT_TRUE(m_World.CaptureComponentBytes(m_Entity, probe.Id(), values));
    ASSERT_TRUE(probe.Set(m_World, m_Entity, {2.0f}));

    EXPECT_FALSE(
        Editor::ResetComponentValues(m_World, m_Entity, probe.Id(), values, nullptr, &m_Undo, nullptr, m_Error));
    EXPECT_EQ(probe.Get(m_World, m_Entity), std::vector<float>{2.0f});
    EXPECT_NE(m_Error.find("file is not read"), std::string::npos) << m_Error;

    // A paste of several components takes each of them or none.
    const RelayoutComponent stats("SavedSettingsPastedFirst", {{"Health"}});
    const Editor::ComponentPasteResult refused = Editor::CommitComponentPaste(
        m_World, &m_Undo, nullptr, m_Entity, "Paste",
        {{stats.Id(), RelayoutComponent::Bytes({5.0f})}, {probe.Id(), values}}, nullptr, nullptr);
    EXPECT_FALSE(refused.Pasted);
    EXPECT_NE(refused.Notice.find("file is not read"), std::string::npos) << refused.Notice;
    EXPECT_TRUE(refused.Notice.starts_with("Nothing is pasted. ")) << refused.Notice;
    EXPECT_FALSE(m_World.HasComponent(m_Entity, stats.Id()));
    EXPECT_EQ(probe.Get(m_World, m_Entity), std::vector<float>{2.0f});
    EXPECT_EQ(m_Undo.GetUndoCount(), 0u);
    m_World.DestroyEntityImmediate(m_Entity);
}

TEST_F(SavedComponentSettingsTest, ARestoreClearsEachGrassTextureThatWasEmpty)
{
    Components::TerrainGrass grass{};
    grass.AlbedoTextureAssetGuid.Set(GUID::Generate());
    grass.AlphaTextureAssetGuid.Set(GUID::Generate());
    grass.NormalTextureAssetGuid.Set(GUID::Generate());
    const Components::TerrainGrass restored = RestoreOver(Components::TerrainGrass{}, grass);
    EXPECT_TRUE(restored.AlbedoTextureAssetGuid.IsNull());
    EXPECT_TRUE(restored.AlphaTextureAssetGuid.IsNull());
    EXPECT_TRUE(restored.NormalTextureAssetGuid.IsNull());
}

TEST_F(SavedComponentSettingsTest, ARestoreClearsTheProgramsOfAnAiAgentThatHadNone)
{
    Components::AiAgent running{};
    running.Program = 0;
    running.PathProgram = 0;
    const Components::AiAgent restored = RestoreOver(Components::AiAgent{}, running);
    EXPECT_EQ(restored.Program, Components::AiAgent::kNoProgram);
    EXPECT_EQ(restored.PathProgram, Components::AiAgent::kNoProgram);
}

// An AI program has no id in the registry until something names its asset, for example after a restart of the editor.
TEST_F(SavedComponentSettingsTest, ARestoreFindsAnAiProgramByItsAsset)
{
    const GUID program = GUID::Generate();
    OneAsset assets(program, AssetType::AiOptionSet);
    const ECS::ComponentTypeId type = ECS::GetComponentTypeId<Components::AiAgent>();
    m_World.AddComponentImmediate(m_Entity, Components::AiAgent{});
    const Editor::ComponentSettings settings{"Setting 1", {"AiAgent.program = \"" + program.ToString() + "\""}};
    ASSERT_TRUE(Editor::RestoreComponentSettings(m_World, m_Entity, type, settings, &assets, &m_Undo, nullptr, m_Error))
        << m_Error;
    const Components::AiAgent* agent = m_World.GetComponent<Components::AiAgent>(m_Entity);
    ASSERT_NE(agent, nullptr);
    EXPECT_EQ(AIECS::AiRegistry::Get().GetStableId(agent->Program), program);
}

// The renderer draws the mesh of its handle, and its bounds are those of that mesh. The bind sets both again.
TEST_F(SavedComponentSettingsTest, ARestoreOfAnotherMeshDropsTheMeshThatTheEntityDraws)
{
    Components::MeshRenderer saved{};
    saved.modelAssetGuid.Set(GUID::Generate());
    Components::MeshRenderer drawn{};
    drawn.modelAssetGuid.Set(GUID::Generate());
    drawn.meshGpuHandleId = 42;
    m_World.AddComponentImmediate(m_Entity, Components::LocalBounds{});
    const Components::MeshRenderer restored = RestoreOver(saved, drawn);
    EXPECT_EQ(restored.modelAssetGuid, saved.modelAssetGuid);
    EXPECT_EQ(restored.meshGpuHandleId, 0u);
    EXPECT_FALSE(m_World.HasComponent<Components::LocalBounds>(m_Entity));

    Components::MeshRenderer sameMesh = saved;
    sameMesh.receiveShadows = false;
    sameMesh.meshGpuHandleId = 42;
    EXPECT_EQ(RestoreOver(saved, sameMesh).meshGpuHandleId, 42u) << "the mesh did not change";
}

// The submesh line comes after the shape line, which already gave the renderer its mesh.
TEST_F(SavedComponentSettingsTest, ASubmeshLineLeavesTheMeshOfABuiltInShape)
{
    Components::MeshRenderer cube{};
    cube.modelAssetGuid.Set(Engine::Renderer::PrimitiveGenerator::GuidFromName("cube"));
    ASSERT_FALSE(cube.modelAssetGuid.IsNull());
    cube.meshGpuHandleId = 42;
    cube.MeshNameId = 7;
    m_World.AddComponentImmediate(m_Entity, cube);
    m_World.AddComponentImmediate(m_Entity, Components::LocalBounds{});
    const Scene::ISceneComponentSchema* schema = Scene::SceneSchemaRegistry::Find("MeshRenderer");
    ASSERT_NE(schema, nullptr);
    ASSERT_TRUE(schema->ApplyProperty(m_World, m_Entity, Scene::SceneReadContext{}, "meshnamehash", "0", &m_Error))
        << m_Error;
    EXPECT_EQ(m_World.GetComponent<Components::MeshRenderer>(m_Entity)->MeshNameId, 0u);
    EXPECT_EQ(m_World.GetComponent<Components::MeshRenderer>(m_Entity)->meshGpuHandleId, 42u);
    EXPECT_TRUE(m_World.HasComponent<Components::LocalBounds>(m_Entity));
}
