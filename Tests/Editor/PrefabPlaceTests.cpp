// Prefabs in the editor (design 4.2, 4.3 and 2.9): the drop that places an instance and its undo
// step, Create Prefab and its undo step, the Create Prefab dialog, the drop on an Assets folder, the
// Hierarchy rows of an instance, and the Inspector's override marks and its Apply and Revert entries (4.4).

#include <gtest/gtest.h>

#include "AIECS/Components/AiEntityParameters.h"
#include "Assets/AssetRename.h"
#include "Assets/AssetsFolderDropRegistry.h"
#include "Assets/FollowedAssetPath.h"
#include "Editor/DragDropPayloads.h"
#include "Editor/Entities/ComponentEnabledToggle.h"
#include "Editor/Entities/EditorComponentTraits.h"
#include "Editor/Entities/EditorECSHelpers.h"
#include "Editor/Entities/EntityDuplicate.h"
#include "Editor/Hierarchy/EntityNameEdit.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityDecode.h"
#include "Editor/Hierarchy/HierarchyEntity/HierarchyEntityIcon.h"
#include "Editor/Registries/EditorPluginRegistry.h"
#include "EditorChangeNotifications.h"
#include "EditorContext.h"
#include "Inspectors/EditWindows/EntityEditWindows.h"
#include "Prefabs/CreatePrefab/CreatePrefabCommand.h"
#include "Prefabs/CreatePrefab/CreatePrefabDialog.h"
#include "Prefabs/PrefabOverridesList/PrefabOverridesList.h"
#include "Prefabs/PrefabOverridesList/PrefabOverridesListModel.h"
#include "Prefabs/PrefabBar.h"
#include "Prefabs/PrefabHierarchyRows.h"
#include "Prefabs/PrefabInstanceDescriptions.h"
#include "Prefabs/PrefabRemovedComponents.h"
#include "Prefabs/PrefabService.h"
#include "Prefabs/PrefabThumbnailHandler.h"
#include "InspectorLayoutFixture.h"
#include "InspectorRegistry.h"
#include "Inspectors/ComponentClipboard/ComponentPaste.h"
#include "Inspectors/DefaultComponentInspector.h"
#include "Inspectors/InspectorUIHelpers.h"
#include "Inspectors/MeshRendererInspector.h"
#include "Inspectors/SavedComponentSettings/ComponentSettings.h"
#include "Inspectors/SplineRecipe/Paving/SplinePavingSettingRows.h"
#include "Inspectors/TransformInspector.h"
#include "UI/EditorIcons.h"
#include "UI/ControlLayoutLoader.h"
#include "LogCapture.h"
#include "RecordingContextMenu.h"
#include "RowContextMenuGesture.h"
#include "ScopedFileFactsDenied.h"
#include "ScopedFileSizeLimit.h"
#include "ScopedGameModule.h"
#include "ScopedNewFilesDenied.h"
#include "Scene/SceneDocumentManager.h"
#include "SceneView/SceneViewDropPlacement.h"
#include "SceneViewNoticeRecorder.h"
#include "TestTempDir.h"
#include "Thumbnails/IThumbnailProvider.h"
#include "UndoRedo/DeleteAssetPathsCommand.h"
#include "UndoRedo/DeleteEntitiesCommand.h"
#include "UndoRedo/DuplicateEntitiesCommand.h"
#include "UndoRedo/EntityComponentsEdit.h"
#include "UndoRedo/History/HistoryComponentTargets.h"
#include "UndoRedo/SceneViewDropUndoCommand.h"
#include "UndoRedo/Spline/SplineUndoHelpers.h"
#include "UndoRedo/UndoRedoService.h"
#include "UndoStepAt.h"

#include "Assets/AnimationClip.h"
#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "AssetCore/AssetTypes.h"
#include "ComponentRelayoutFixture.h"
#include "Components/Animation/AnimatorRef.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/MathReflectionTraits.h"
#include "Components/Name.h"
#include "Components/Navigation/NavigationSurface.h"
#include "Components/PrefabInstance.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/ReflectionProbe.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/SceneEntityTag.h"
#include "Components/Spline/SplineComponent.h"
#include "Components/Spline/SplinePaving.h"
#include "Components/Transform.h"
#include "Core/Engine.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/Query.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "ECSModules/Rendering/ClipStore.h"
#include "Engine/Rendering/Playback/Playback.h"
#include "Engine/Rendering/RenderWorldHooks.h"
#include "FileSystem/FileSystem.h"
#include "Input/InputSystem.h"
#include "PlaybackTestSteps.h"
#include "Input/KeyCodes.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/ComponentLayoutMigration.h"
#include "Scene/KeptComponentResolver.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/ReflectionSceneSchema.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "ScopedGameModule.h"
#include "Spline/SplineData.h"
#include "SplineECS/SplineService.h"
#include "Types/PathUtils.h"
#include "UI/Controls/Button.h"
#include "UI/Controls/Label.h"
#include "UI/Controls/TextField.h"
#include "UI/InspectorSection.h"
#include "UI/Interaction/DropTarget.h"
#include "UI/Interaction/InputQueries.h"
#include "UI/Registration/ElementRegistration.h"
#include "UI/StyleProperties.h"
#include "UI/UIManager.h"
#include "UIRgTestHarness.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

using namespace GameEngine;

// A component with a reflected world position field: no engine component saves one through reflection.
struct PrefabWorldPositionProbe
{
    Mathematics::WorldPosition Point;
};
GE_REFLECT(PrefabWorldPositionProbe, Point);

// Its line in a prefab file calls ScopedPrefabReadHook's function.
struct PrefabReadHookProbe
{
    std::int32_t Value = 0;
};
GE_REFLECT(PrefabReadHookProbe, Value);

namespace
{

// Calls `onRead` each time that a load reads the line of a PrefabReadHookProbe. In a Create Prefab that is after the
// write of the file and before the change of the first entity.
class ScopedPrefabReadHook
{
  public:
    explicit ScopedPrefabReadHook(std::function<void()> onRead)
    {
        const ECS::ActiveRegistrationModuleScope stamp(kModule, 1);
        Scene::SceneSchemaRegistry::Register(std::make_unique<Schema>(std::move(onRead)));
    }
    ~ScopedPrefabReadHook() { Scene::SceneSchemaRegistry::PurgeModuleSchemas(kModule, 1); }
    ScopedPrefabReadHook(const ScopedPrefabReadHook&) = delete;
    ScopedPrefabReadHook& operator=(const ScopedPrefabReadHook&) = delete;

  private:
    static constexpr std::string_view kModule = "PrefabReadHookTests";

    class Schema final : public Scene::ISceneComponentSchema
    {
      public:
        explicit Schema(std::function<void()> onRead) : m_OnRead(std::move(onRead)) {}
        std::string_view GetComponentName() const override { return "PrefabReadHookProbe"; }
        ECS::ComponentTypeId GetOwnedComponentType() const override
        {
            return ECS::GetComponentTypeId<PrefabReadHookProbe>();
        }
        void Serialize(const ECS::World& world, ECS::EntityHandle entity, const Scene::SceneWriteContext&,
                       std::vector<std::string>& outLines) const override
        {
            if (world.GetComponent<PrefabReadHookProbe>(entity))
                outLines.emplace_back("PrefabReadHookProbe.Value = 0");
        }
        bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const Scene::SceneReadContext&,
                           std::string_view, std::string_view, std::string*) const override
        {
            m_OnRead();
            world.AddComponentImmediate(entity, PrefabReadHookProbe{});
            return true;
        }

      private:
        std::function<void()> m_OnRead;
    };
};

// The number of files in `folder`.
std::ptrdiff_t CountFiles(const std::filesystem::path& folder)
{
    return std::distance(std::filesystem::directory_iterator(folder), std::filesystem::directory_iterator());
}

// The registries are process-wide, so the probe joins them once.
void EnsureWorldPositionProbeRegistered()
{
    static const bool registered = []
    {
        const auto type = ECS::GetComponentTypeId<PrefabWorldPositionProbe>();
        ECS::ComponentFieldRegistry::Register(type, ECS::Reflection<PrefabWorldPositionProbe>::Fields,
                                              ECS::ComponentTypeName<PrefabWorldPositionProbe>());
        const PrefabWorldPositionProbe defaults{};
        ECS::ComponentFactory::RegisterDefaultBytes(type, &defaults, sizeof(defaults), true);
        Scene::SceneSchemaRegistry::Register(
            std::make_unique<Scene::ReflectionSceneSchema>(type, "PrefabWorldPositionProbe"));
        return true;
    }();
    ASSERT_TRUE(registered);
}

constexpr std::string_view kCratePrefab = "[prefab version=1]\n"
                                          "[entity id=\"root\"]\n"
                                          "[entity id=\"lid\" parent=\"root\"]\n"
                                          "Name.value = \"Lid\"\n";

// The editor's change channel the prefab rows of every test listen to.
Editor::EditorChangeNotifications& Notifications()
{
    static Editor::EditorChangeNotifications s_Notifications;
    return s_Notifications;
}

std::size_t CountInstances(ECS::World& world)
{
    std::size_t count = 0;
    world.Query<ECS::Read<Components::PrefabInstance>>().Each(
        [&count](ECS::EntityHandle, const Components::PrefabInstance&) { ++count; });
    return count;
}

// The suite's engine is started once and left running for every suite (EngineShutdownEnvironment
// stops it); each test writes its prefabs into a folder of its own under the asset root.
class PrefabPlaceTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        EngineCore& engine = EngineCore::GetInstance();
        if (!engine.IsInitialized())
        {
            ApplicationConfig config{};
            config.AssetDirectory = ".";
            config.WorkspaceDirectory = ".";
            config.EnableEditor = true;
            ASSERT_TRUE(engine.Initialize(config));
        }
        m_Folder = engine.GetAssetManager().GetAssetRoot() /
                   ("ge_prefab_place_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    }

    void TearDown() override
    {
        // A test's undo service ends with the test.
        Editor::PrefabInstanceDescriptions::Get().Track(Notifications(), nullptr, {});
        std::error_code ec;
        std::filesystem::remove_all(FileSystem::ExtendedLengthPath(m_Folder), ec);
    }

    // Writes `text` as the asset `file` and registers it, as a scan of the Assets folder would.
    std::filesystem::path WriteAsset(const std::string& file, std::string_view text)
    {
        const auto path = (m_Folder / file).lexically_normal();
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
        EXPECT_TRUE(EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetByPath(path).IsOk());
        return path;
    }

    // Saves `world` as the scene asset `file`.
    void SaveScene(ECS::World& world, const std::string& file)
    {
        EngineCore& engine = EngineCore::GetInstance();
        Scene::AssetManagerSceneResolver resolver(engine.GetAssetManager(), engine.GetAssetManager().GetAssetRoot(),
                                                  Scene::AssetManagerSceneResolver::UnknownFile::Register);
        Scene::SceneWriteOptions options;
        options.assetResolver = &resolver;
        const auto writeResult = Scene::WriteSceneFile(world, m_Folder / file, options);
        ASSERT_TRUE(writeResult) << writeResult.Error->message;
        ASSERT_TRUE(engine.GetAssetManager().GetRegistry().RegisterAssetByPath(m_Folder / file).IsOk());
    }

    ECS::EntityHandle PlaceAt(ECS::World& world, const std::filesystem::path& file, float x, float y, float z)
    {
        Components::Transform at{};
        at.SetIdentity();
        at.Translate(x, y, z);
        return Editor::PrefabService(EngineCore::GetInstance().GetAssetManager()).Place(world, file, at, {});
    }

    std::filesystem::path m_Folder;
};

} // namespace

// A drop places the instance live: the root at the drop point, marked with its prefab, with the
// prefab's child under it.
TEST_F(PrefabPlaceTests, ADroppedPrefabIsALiveInstanceWithItsTree)
{
    const std::filesystem::path crate = WriteAsset("Props/Crate.prefab", kCratePrefab);
    ECS::World world;

    const ECS::EntityHandle root = PlaceAt(world, crate, 1.0f, 2.0f, 3.0f);

    ASSERT_TRUE(root.IsValid());
    const auto* marker = world.GetComponent<Components::PrefabInstance>(root);
    ASSERT_NE(marker, nullptr);
    EXPECT_EQ(marker->Source, EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(crate));
    const auto* transform = world.GetComponent<Components::Transform>(root);
    ASSERT_NE(transform, nullptr);
    EXPECT_DOUBLE_EQ(transform->GetPosition().X, 1.0);
    EXPECT_DOUBLE_EQ(transform->GetPosition().Z, 3.0);

    std::vector<std::string> children;
    world.Query<ECS::Read<Components::Parent>, ECS::Read<Components::Name>>().Each(
        [&children, root](ECS::EntityHandle, const Components::Parent& parent, const Components::Name& name)
        {
            if (parent.Entity == root)
                children.emplace_back(name.View());
        });
    EXPECT_EQ(children, std::vector<std::string>{"Lid"});
}

// A prefab file can give its root the place 0. The placed instance stands last all the same.
TEST_F(PrefabPlaceTests, ADroppedPrefabStandsLastInTheHierarchy)
{
    const std::filesystem::path crate = WriteAsset(
        "Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\nHierarchyOrder.order = 0\n");
    ECS::World world;
    const ECS::EntityHandle other = world.CreateEntity();
    world.AddComponentImmediate(other, Components::HierarchyOrder{30});

    const ECS::EntityHandle first = PlaceAt(world, crate, 0.0f, 0.0f, 0.0f);
    const ECS::EntityHandle second = PlaceAt(world, crate, 0.0f, 0.0f, 0.0f);

    ASSERT_TRUE(first.IsValid() && second.IsValid());
    EXPECT_TRUE(Components::PrecedesInHierarchy(world, other, first));
    EXPECT_TRUE(Components::PrecedesInHierarchy(world, first, second));
}

// A file the asset database does not know places nothing.
TEST_F(PrefabPlaceTests, AnUnknownPrefabFilePlacesNothing)
{
    ECS::World world;
    const ECS::EntityHandle root =
        PlaceAt(world, m_Folder / "Missing.prefab", 0.0f, 0.0f, 0.0f);
    EXPECT_FALSE(root.IsValid());
    EXPECT_EQ(world.GetEntityCount(), 0u);
}

// The drop is one undo step named for the prefab: undo removes the root and its child, redo brings
// the instance back with its tree.
TEST_F(PrefabPlaceTests, TheDropIsOneUndoStepNamedForThePrefab)
{
    const std::filesystem::path crate = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, crate, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());

    Editor::UndoRedoService undo;
    const std::vector<ECS::EntityHandle> roots{root};
    undo.CommitAlreadyApplied(std::make_unique<Editor::SceneViewDropUndoCommand>(
        Editor::SceneViewDropUndoCommand::NameFor(world, roots), &world, nullptr, roots,
        std::vector<UI::Interaction::ItemId>{}, 0, std::vector<UI::Interaction::ItemId>{}, 0, nullptr));
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_STREQ(NewestUndoStep(undo).GetName(), "Place Crate");

    undo.Undo();
    EXPECT_EQ(CountInstances(world), 0u);
    EXPECT_EQ(world.GetEntityCount(), 0u);

    undo.Redo();
    EXPECT_EQ(CountInstances(world), 1u);
    EXPECT_EQ(world.GetEntityCount(), 2u);
}

// A drop of several roots names their count.
TEST(PrefabDropStepNameTests, SeveralRootsNameTheirCount)
{
    ECS::World world;
    const std::vector<ECS::EntityHandle> roots{world.CreateEntity(), world.CreateEntity(), world.CreateEntity()};
    EXPECT_EQ(Editor::SceneViewDropUndoCommand::NameFor(world, roots), "Place 3 Entities");
}

// A navigation grid dropped on a scene is refused with the way to use it; a file of a kind no drop
// places names its kind; a drop that places one of its files, or assigns a texture or a material
// dropped alone, is not refused.
TEST(PrefabDropRefusalTests, AFileTheSceneCannotPlaceIsRefusedWithANotice)
{
    using Paths = std::vector<std::filesystem::path>;
    EXPECT_EQ(Editor::DescribeRefusedDrop(Paths{"Navigation/Town.navgrid"}),
              "Navigation Grid files cannot be placed in a scene. Add a Navigation Surface component and assign the "
              "file to its Authored Cells.");
    EXPECT_EQ(Editor::DescribeRefusedDrop(Paths{"Levels/Town.scene"}), "Scene files cannot be placed in a scene.");
    EXPECT_EQ(Editor::DescribeRefusedDrop(Paths{"Models/House.blend"}), ".blend files cannot be placed in a scene.");
    EXPECT_EQ(Editor::DescribeRefusedDrop(Paths{"Textures/A.png", "Textures/B.png"}),
              "Texture files cannot be placed in a scene.");

    EXPECT_EQ(Editor::DescribeRefusedDrop(Paths{"Props/Crate.prefab", "Navigation/Town.navgrid"}), "");
    EXPECT_EQ(Editor::DescribeRefusedDrop(Paths{"Models/House.FBX"}), "");
    EXPECT_EQ(Editor::DescribeRefusedDrop(Paths{"Textures/A.png"}), "");
    EXPECT_EQ(Editor::DescribeRefusedDrop(Paths{"Materials/Pine.mat"}), "");
}

// Creates an entity named `name` under `parent` (none when invalid) with the scene identity `tag`.
static ECS::EntityHandle CreateTagged(ECS::World& world, std::string_view name, std::string_view tag,
                                      ECS::EntityHandle parent)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::Name component{};
    name.copy(component.value, sizeof(component.value) - 1);
    world.AddComponentImmediate(entity, component);
    world.AddComponentImmediate(entity, Components::MakeSceneEntityTag(tag));
    if (parent.IsValid())
        world.AddComponentImmediate(entity, Components::Parent{parent});
    return entity;
}

static std::string TagOf(ECS::World& world, ECS::EntityHandle entity)
{
    const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity);
    return tag ? std::string(tag->View()) : std::string();
}

static std::string ReadFileText(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// Gives the prefab `file` its text as the editor does: each instance follows.
static bool WritePrefabText(const std::filesystem::path& file, const std::string& text, std::string& outError)
{
    const Scene::PrefabFileText written{file, text};
    return Scene::WritePrefabFileTexts(std::span(&written, 1), outError);
}

// Changes the name of an entity in the prefab `file`, as the user can in a text editor. Gives the new text.
static std::string RenameInPrefab(const std::filesystem::path& file, std::string_view from, std::string_view to)
{
    std::string text = ReadFileText(file);
    const std::string line = std::format("Name.value = \"{}\"", from);
    const std::size_t at = text.find(line);
    EXPECT_NE(at, std::string::npos) << text;
    if (at != std::string::npos)
        text.replace(at, line.size(), std::format("Name.value = \"{}\"", to));
    std::ofstream(file, std::ios::binary) << text;
    return text;
}

// Expects an instance of `count` entities at `root` that shows its prefab and nothing else.
static void ExpectInstanceAsItsPrefab(ECS::World& world, ECS::EntityHandle root, std::size_t count)
{
    Components::ParentRelationIndex parentIndex;
    std::vector<Scene::PrefabInstanceEntity> entities;
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, root, parentIndex, entities));
    EXPECT_EQ(entities.size(), count);
    for (const Scene::PrefabInstanceEntity& entity : entities)
    {
        EXPECT_FALSE(entity.AddedOnInstance);
        EXPECT_FALSE(entity.HasOverrides());
    }
}

// Create Prefab is one undo step: the undo deletes the file and gives the entities back their
// identities, the redo brings the file back under the same GUID and makes the instance again.
TEST_F(PrefabPlaceTests, CreatePrefabIsOneUndoStepThatDeletesTheFileAndBringsItBack)
{
    ECS::World world;
    const ECS::EntityHandle crate = CreateTagged(world, "Crate", "crate", {});
    const ECS::EntityHandle lid = CreateTagged(world, "Lid", "lid", crate);
    const std::filesystem::path file = m_Folder / "Crate.prefab";
    std::filesystem::create_directories(m_Folder);

    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, crate, file, false, error);
    ASSERT_NE(command, nullptr) << error;
    const GUID prefab = command->GetPrefab();
    Editor::UndoRedoService undo;
    undo.CommitAlreadyApplied(std::move(command));
    EXPECT_STREQ(NewestUndoStep(undo).GetName(), "Create Prefab Crate");
    ASSERT_TRUE(std::filesystem::exists(file));
    EXPECT_EQ(world.GetComponent<Components::SceneEntityTag>(lid)->View(), "crate.lid");

    undo.Undo();
    EXPECT_FALSE(std::filesystem::exists(file));
    EXPECT_EQ(CountInstances(world), 0u);
    EXPECT_EQ(world.GetComponent<Components::SceneEntityTag>(lid)->View(), "lid");

    undo.Redo();
    ASSERT_TRUE(std::filesystem::exists(file));
    const auto* marker = world.GetComponent<Components::PrefabInstance>(crate);
    ASSERT_NE(marker, nullptr);
    EXPECT_EQ(marker->Source, prefab);
    EXPECT_EQ(EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(file), prefab);
    EXPECT_EQ(world.GetComponent<Components::SceneEntityTag>(lid)->View(), "crate.lid");
}

// The user changes the new prefab, then undoes and redoes its create. The undo asks, because the file changed since.
// The file comes back as the user left it, and the entities are an instance of it with no override.
TEST_F(PrefabPlaceTests, ARedoOfCreateBringsThePrefabBackAsTheUserLeftIt)
{
    ECS::World world;
    const ECS::EntityHandle crate = CreateTagged(world, "Crate", "crate", {});
    const ECS::EntityHandle lid = CreateTagged(world, "Lid", "lid", crate);
    const std::filesystem::path file = m_Folder / "Crate.prefab";
    std::filesystem::create_directories(m_Folder);
    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, crate, file, false, error);
    ASSERT_NE(command, nullptr) << error;
    const GUID prefab = command->GetPrefab();
    Editor::UndoRedoService undo;
    undo.CommitAlreadyApplied(std::move(command));
    const std::string edited = RenameInPrefab(file, "Lid", "Cover");
    Scene::RebuildPrefab(prefab);
    ASSERT_EQ(world.GetComponent<Components::Name>(lid)->View(), "Cover") << "the instance does not follow its prefab";

    EXPECT_FALSE(undo.Undo());
    EXPECT_EQ(ReadFileText(file), edited);
    EXPECT_NE(world.GetComponent<Components::PrefabInstance>(crate), nullptr) << "the refused undo changed it";
    ASSERT_TRUE(undo.GetRefusal());
    const Editor::UndoRedoService::ReplayRefusal refusal = *undo.GetRefusal();
    EXPECT_TRUE(undo.ReplayAnyway(refusal)) << undo.GetLastError();
    ASSERT_FALSE(std::filesystem::exists(file));
    undo.Redo();
    EXPECT_EQ(ReadFileText(file), edited);
    ExpectInstanceAsItsPrefab(world, crate, 2);
}

// The user deletes a part, the file loses it, and the undo leaves it as an object of the scene, with the parts that were under it.
// Then the file has the part again. The object is the part, and so is each one under it: nothing is there twice, a link of the
// prefab finds them, and a new part stands under them. The same when the user also deletes the whole instance before that, and
// undoes it after.
TEST_F(PrefabPlaceTests, APartThatTheFileHasAgainIsTheObjectOfAnUndoWithWhatIsUnderIt)
{
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    WriteAsset("Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n"
                               "[entity id=\"base\" parent=\"root\"]\nName.value = \"Base\"\n"
                               "[entity id=\"lid\" parent=\"root\"]\nName.value = \"Lid\"\n");
    const std::string without = std::format("[prefab version=1]\n[resource id=\"crate\" path=\"{}/Crate.prefab\"]\n"
                                            "[entity id=\"root\"]\nName.value = \"Rack\"\n"
                                            "[entity id=\"sky\" parent=\"root\"]\nSkyEnvironment.GradientSkyIntensity = 2\n",
                                            m_Folder.filename().generic_string());
    const std::string lid = "[entity id=\"lid\" parent=\"root\"]\nName.value = \"Lid\"\n";
    const std::string lidWithHandle = lid + "[entity id=\"handle\" parent=\"lid\"]\nName.value = \"Handle\"\n";
    struct Case
    {
        const char* Text;
        std::string Parts;
        const char* Taken;     // the name of the part that the user deletes
        const char* IdOfTheLid; // in the file of the rack
        const char* Linked;    // the part that the sky of the prefab names
        std::size_t Count;     // of the entities at the end
        bool IsRackDeleted = false;
    };
    const Case cases[] = {
        {"a lid", lid, "Lid", "lid", "lid", 4},
        {"a lid with a handle", lidWithHandle, "Lid", "lid", "handle", 5},
        {"a crate with a base and a lid", "[prefab id=\"crate\" source=\"crate\" parent=\"root\"]\n", "Crate", "crate.lid", "crate.lid", 6},
        {"a lid with a handle, and the rack is deleted too", lidWithHandle, "Lid", "lid", "handle", 5, true},
    };
    for (const Case& now : cases)
    {
        SCOPED_TRACE(now.Text);
        const std::string with = without + std::format("SkyEnvironment.SunLight = \"{}\"\n", now.Linked) + now.Parts;
        const std::filesystem::path file = WriteAsset("Rack.prefab", with);
        const auto change = [&file](const std::string& text)
        {
            std::string error;
            ASSERT_TRUE(WritePrefabText(file, text, error)) << error;
            EngineCore::GetInstance().Update(0.0);
        };
        ASSERT_NO_FATAL_FAILURE(change(with));
        ECS::World world;
        Editor::UndoRedoService undo;
        const auto remove = [&](ECS::EntityHandle entity)
        {
            undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>(
                "Delete", &world, &Notifications(), Editor::DeleteEntitiesCommand::CollectSubtree(world, entity)));
        };
        const auto named = [&world](std::string_view name)
        {
            std::vector<ECS::EntityHandle> found;
            world.Query<ECS::Read<Components::Name>>().Each(
                [&](ECS::EntityHandle entity, const Components::Name& held)
                {
                    if (held.View() == name)
                        found.push_back(entity);
                });
            return found;
        };
        const ECS::EntityHandle rack = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
        ASSERT_EQ(named(now.Taken).size(), 1u);
        remove(named(now.Taken).front());
        ASSERT_NO_FATAL_FAILURE(change(without));
        undo.Undo();
        ASSERT_EQ(named("Lid").size(), 1u);
        const ECS::EntityHandle left = named("Lid").front();
        if (now.IsRackDeleted)
        {
            remove(rack);
            ASSERT_NO_FATAL_FAILURE(change(with));
            undo.Undo();
        }

        const std::string mark = std::format("[entity id=\"mark\" parent=\"{}\"]\nName.value = \"Mark\"\n", now.IdOfTheLid);
        ASSERT_NO_FATAL_FAILURE(change(with + mark));
        EXPECT_EQ(named("Lid"), std::vector{left});
        ASSERT_EQ(named("Mark").size(), 1u);
        EXPECT_EQ(world.GetComponent<Components::Parent>(named("Mark").front())->Entity, left);
        ExpectInstanceAsItsPrefab(world, rack, now.Count);

        const auto linkOfTheSky = [&world]
        {
            ECS::EntityHandle link;
            world.Query<ECS::Read<Components::SkyEnvironment>>().Each([&link](const Components::SkyEnvironment& sky)
                                                                      { link = sky.SunLight; });
            return link;
        };
        EXPECT_EQ(linkOfTheSky(), named(std::string_view(now.Linked) == "handle" ? "Handle" : "Lid").front());

        // Nobody set the link of the sky, so it follows the file.
        ASSERT_NO_FATAL_FAILURE(change(without + "SkyEnvironment.SunLight = \"root\"\n" + now.Parts + mark));
        EXPECT_EQ(linkOfTheSky(), rack);
    }
}

// The undo leaves the lid as an object of the scene, and the user links the sky to it. The file has the lid again. The link of the
// user stays when the file links the sky to another part then, also when it first had the link of the user too.
TEST_F(PrefabPlaceTests, ALinkOfTheUserToAnObjectThatIsAPartAgainStays)
{
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const auto textWith = [](std::string_view linked, std::string_view more)
    {
        return std::format("[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Rack\"\n"
                           "[entity id=\"base\" parent=\"root\"]\nName.value = \"Base\"\n"
                           "[entity id=\"sky\" parent=\"root\"]\nName.value = \"Sky\"\nSkyEnvironment.SunLight = \"{}\"\n{}",
                           linked, more);
    };
    const std::string_view lid = "[entity id=\"lid\" parent=\"root\"]\nName.value = \"Lid\"\n";
    for (const bool hasFileTheLinkToo : {false, true})
    {
        SCOPED_TRACE(hasFileTheLinkToo);
        const std::filesystem::path file = WriteAsset("Rack.prefab", textWith("base", lid));
        const auto change = [&file](const std::string& text)
        {
            std::string error;
            ASSERT_TRUE(WritePrefabText(file, text, error)) << error;
            EngineCore::GetInstance().Update(0.0);
        };
        ASSERT_NO_FATAL_FAILURE(change(textWith("base", lid)));
        ECS::World world;
        Editor::UndoRedoService undo;
        const ECS::EntityHandle rack = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
        const auto named = [&world, rack](std::string_view name)
        {
            const std::vector<ECS::EntityHandle> parts = Components::DescendantsOf(world, rack);
            const auto at = std::ranges::find_if(parts, [&](ECS::EntityHandle part)
                                                 { return world.GetComponent<Components::Name>(part)->View() == name; });
            return at == parts.end() ? ECS::EntityHandle{} : *at;
        };
        const ECS::EntityHandle taken = named("Lid");
        undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>(
            "Delete", &world, &Notifications(), Editor::DeleteEntitiesCommand::CollectSubtree(world, taken)));
        ASSERT_NO_FATAL_FAILURE(change(textWith("base", "")));
        undo.Undo();
        ASSERT_EQ(named("Lid"), taken);
        world.GetComponentForWrite<Components::SkyEnvironment>(named("Sky"))->SunLight = taken;

        if (hasFileTheLinkToo)
            ASSERT_NO_FATAL_FAILURE(change(textWith("lid", lid)));
        ASSERT_NO_FATAL_FAILURE(change(textWith("root", lid)));
        EXPECT_EQ(world.GetComponent<Components::SkyEnvironment>(named("Sky"))->SunLight, taken);
    }
}

// The user links two fields of a part to an object outside of the instance, or to another part, and saves nothing. The prefab file
// changes both fields, by a pull or by an edit of the prefab in the editor. The links of the user stay as overrides, also when the
// file had no link there before, or empties the list.
TEST_F(PrefabPlaceTests, ALinkOfTheUserThatNoSaveHasStaysWhenTheFileChangesTheField)
{
    using Components::AiEntityParameters;
    using Components::SkyEnvironment;
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const auto textWith = [](std::string_view linked, std::string_view list)
    {
        return std::format("[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Rack\"\n"
                           "[entity id=\"base\" parent=\"root\"]\nName.value = \"Base\"\n"
                           "[entity id=\"lid\" parent=\"root\"]\nName.value = \"Lid\"\n"
                           "[entity id=\"sky\" parent=\"root\"]\nName.value = \"Sky\"\nSkyEnvironment.SunLight = \"{}\"\n"
                           "AiEntityParameters.entities = [{}]\n",
                           linked, list);
    };
    enum class To { Outside, Part };
    for (const To to : {To::Outside, To::Part})
    {
        struct Case
        {
            bool IsPull;
            const char* Linked; // in the file
            const char* List;
            const char* NextList;
        };
        const Case cases[] = {{true, "base", "(1, \"base\")", "(1, \"root\")"},
                              {false, "base", "(1, \"base\")", "(1, \"root\")"},
                              {true, "", "(1, \"\")", "(1, \"root\")"},
                              {true, "", "(1, \"\")", ""}};
        for (const auto& [isPull, linked, list, nextList] : cases)
        {
            SCOPED_TRACE(std::format("{}, {}, the list goes from [{}] to [{}]", static_cast<int>(to),
                                     isPull ? "a pull" : "an edit of the prefab", list, nextList));
            const std::filesystem::path file = WriteAsset("Rack.prefab", textWith(linked, list));
            Scene::RebuildPrefab(EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(file));
            ECS::World world;
            const ECS::EntityHandle rack = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
            const auto named = [&world, rack](std::string_view name)
            {
                const std::vector<ECS::EntityHandle> parts = Components::DescendantsOf(world, rack);
                const auto at = std::ranges::find_if(parts, [&](ECS::EntityHandle part)
                                                     { return world.GetComponent<Components::Name>(part)->View() == name; });
                return at == parts.end() ? ECS::EntityHandle{} : *at;
            };
            const ECS::EntityHandle target = to == To::Part ? named("Lid") : world.CreateEntity();
            const ECS::EntityHandle sky = named("Sky");
            world.GetComponentForWrite<SkyEnvironment>(sky)->SunLight = target;
            ASSERT_TRUE(world.GetComponentForWrite<AiEntityParameters>(sky)->Set(1, target));

            const std::string changed = textWith("root", nextList);
            if (isPull)
            {
                std::ofstream(file, std::ios::binary) << changed;
                Scene::RebuildPrefab(EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(file));
            }
            else
            {
                std::string error;
                ASSERT_TRUE(WritePrefabText(file, changed, error)) << error;
            }
            EngineCore::GetInstance().Update(0.0);
            EXPECT_EQ(world.GetComponent<SkyEnvironment>(sky)->SunLight, target);
            const ECS::EntityHandle* listed = world.GetComponent<AiEntityParameters>(sky)->Find(1);
            EXPECT_TRUE(listed && *listed == target);
            const std::vector<Scene::PrefabOverrideTarget> links = {
                {sky, {Scene::PrefabOverrideKind::Field, "SkyEnvironment", "SunLight"}},
                {sky, {Scene::PrefabOverrideKind::Field, "AiEntityParameters", "entities"}}};
            EXPECT_EQ(Scene::ForgetPrefabOverrides(world, links).size(), 2u) << "each link counts as set by the user";
        }
    }
}

// The prefab file links the sky to the lid. The user takes the lid out of the instance, or takes out the crate that has the lid and
// unpacks it. Nobody set the link, so the sky follows the file when it names another part.
TEST_F(PrefabPlaceTests, ALinkOfTheFileToAPartThatTheUserTookOutFollowsTheFile)
{
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    WriteAsset("Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n"
                               "[entity id=\"lid\" parent=\"root\"]\nName.value = \"Lid\"\n");
    const auto textWith = [this](std::string_view linked, std::string_view part)
    {
        return std::format("[prefab version=1]\n[resource id=\"crate\" path=\"{}/Crate.prefab\"]\n"
                           "[entity id=\"root\"]\nName.value = \"Rack\"\n"
                           "[entity id=\"sky\" parent=\"root\"]\nName.value = \"Sky\"\nSkyEnvironment.SunLight = \"{}\"\n{}",
                           m_Folder.filename().generic_string(), linked, part);
    };
    const std::string lid = "[entity id=\"lid\" parent=\"root\"]\nName.value = \"Lid\"\n";
    const std::string crate = "[prefab id=\"crate\" source=\"crate\" parent=\"root\"]\n";
    for (const bool isUnpacked : {false, true})
    {
        SCOPED_TRACE(isUnpacked ? "a crate that is unpacked" : "a lid");
        const std::filesystem::path file =
            WriteAsset("Rack.prefab", isUnpacked ? textWith("crate.lid", crate) : textWith("lid", lid));
        Scene::RebuildPrefab(EngineCore::GetInstance().GetAssetManager().ResolveAssetGuid(file));
        ECS::World world;
        const ECS::EntityHandle rack = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
        ECS::EntityHandle sky;
        for (const ECS::EntityHandle part : Components::DescendantsOf(world, rack))
        {
            if (world.GetComponent<Components::SkyEnvironment>(part))
                sky = part;
        }
        ASSERT_TRUE(sky.IsValid());
        const ECS::EntityHandle linked = world.GetComponent<Components::SkyEnvironment>(sky)->SunLight;
        ASSERT_TRUE(world.IsValid(linked));
        const ECS::EntityHandle taken = isUnpacked ? world.GetComponent<Components::Parent>(linked)->Entity : linked;
        world.RemoveComponentImmediate<Components::Parent>(taken);
        std::string error;
        if (isUnpacked)
        {
            ASSERT_FALSE(Scene::UnpackPrefabInstance(world, taken, Scene::PrefabUnpackDepth::Outer, error).empty()) << error;
        }

        ASSERT_TRUE(WritePrefabText(file, textWith("root", isUnpacked ? "" : lid), error)) << error;
        EngineCore::GetInstance().Update(0.0);
        EXPECT_EQ(world.GetComponent<Components::SkyEnvironment>(sky)->SunLight, rack);
    }
}

// The prefab file links the sky to the lid. The user deletes the lid, links the sky to an object of the scene in its place, and links
// the empty place of the list to that object. Both links stay when the file changes the fields.
TEST_F(PrefabPlaceTests, ALinkOfTheUserInPlaceOfADeletedPartStays)
{
    using Components::AiEntityParameters;
    using Components::SkyEnvironment;
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const auto textWith = [](std::string_view linked)
    {
        return std::format("[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Rack\"\n"
                           "[entity id=\"lid\" parent=\"root\"]\nName.value = \"Lid\"\n"
                           "[entity id=\"sky\" parent=\"root\"]\nName.value = \"Sky\"\nSkyEnvironment.SunLight = \"{0}\"\n"
                           "AiEntityParameters.entities = [(1, \"{0}\"), (2, \"\")]\n",
                           linked);
    };
    const std::filesystem::path file = WriteAsset("Rack.prefab", textWith("lid"));
    ECS::World world;
    const ECS::EntityHandle rack = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ECS::EntityHandle sky;
    for (const ECS::EntityHandle part : Components::DescendantsOf(world, rack))
    {
        if (world.GetComponent<SkyEnvironment>(part))
            sky = part;
    }
    ASSERT_TRUE(sky.IsValid());
    world.DestroyEntityImmediate(world.GetComponent<SkyEnvironment>(sky)->SunLight);
    const ECS::EntityHandle sun = world.CreateEntity();
    world.GetComponentForWrite<SkyEnvironment>(sky)->SunLight = sun;
    ASSERT_TRUE(world.GetComponentForWrite<AiEntityParameters>(sky)->Set(2, sun));

    std::string error;
    ASSERT_TRUE(WritePrefabText(file, textWith("root"), error)) << error;
    EngineCore::GetInstance().Update(0.0);
    EXPECT_EQ(world.GetComponent<SkyEnvironment>(sky)->SunLight, sun);
    const ECS::EntityHandle* listed = world.GetComponent<AiEntityParameters>(sky)->Find(2);
    EXPECT_TRUE(listed && *listed == sun);
}

// The name of a part has the form of the handle of an object outside of the instance. It is no link, so it follows the file.
TEST_F(PrefabPlaceTests, ANameWithTheFormOfAHandleFollowsTheFile)
{
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    ECS::World world;
    const std::string outside = world.CreateEntity().ToString();
    const auto textWith = [](std::string_view name)
    {
        return std::format("[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Rack\"\n"
                           "[entity id=\"lid\" parent=\"root\"]\nName.value = \"{}\"\n",
                           name);
    };
    const std::filesystem::path file = WriteAsset("Rack.prefab", textWith(outside));
    const std::vector<ECS::EntityHandle> parts = Components::DescendantsOf(world, PlaceAt(world, file, 0.0f, 0.0f, 0.0f));
    ASSERT_EQ(parts.size(), 1u);
    const ECS::EntityHandle lid = parts.front();
    ASSERT_EQ(world.GetComponent<Components::Name>(lid)->View(), outside);

    std::string error;
    ASSERT_TRUE(WritePrefabText(file, textWith("Lid"), error)) << error;
    EngineCore::GetInstance().Update(0.0);
    EXPECT_EQ(world.GetComponent<Components::Name>(lid)->View(), "Lid");
}

// The same for a create that replaced a prefab: the undo brings the old prefab back when the user agrees to lose the
// edit, and the redo brings the one of the user back.
TEST_F(PrefabPlaceTests, ARedoOfAReplaceBringsThePrefabBackAsTheUserLeftIt)
{
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    CreateTagged(world, "Hoop", "hoop", barrel);
    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error);
    ASSERT_NE(command, nullptr) << error;
    const GUID prefab = command->GetPrefab();
    Editor::UndoRedoService undo;
    undo.CommitAlreadyApplied(std::move(command));
    const std::string edited = RenameInPrefab(file, "Hoop", "Ring");
    Scene::RebuildPrefab(prefab);

    undo.Undo();
    EXPECT_EQ(ReadFileText(file), edited);
    ASSERT_TRUE(undo.GetRefusal());
    const Editor::UndoRedoService::ReplayRefusal refusal = *undo.GetRefusal();
    EXPECT_TRUE(undo.ReplayAnyway(refusal)) << undo.GetLastError();
    ASSERT_EQ(ReadFileText(file), kCratePrefab);
    undo.Redo();
    EXPECT_EQ(ReadFileText(file), edited);
    ExpectInstanceAsItsPrefab(world, barrel, 2);
}

// The user drags the prefab to another folder after a create that replaced it. The two replays exchange the texts there
// and make no file at the old path.
TEST_F(PrefabPlaceTests, TheReplaysOfAReplaceFindThePrefabThatTheUserMoved)
{
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error);
    ASSERT_NE(command, nullptr) << error;
    const std::string created = ReadFileText(file);
    const std::filesystem::path moved = m_Folder / "Moved" / "Crate.prefab";
    std::filesystem::create_directories(moved.parent_path());
    std::filesystem::rename(file, moved);
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().RenameAssetPath(file, moved));

    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
    EXPECT_EQ(ReadFileText(moved), kCratePrefab);
    EXPECT_FALSE(std::filesystem::exists(file));
    EXPECT_EQ(command->TryRedo(), Editor::ReplayResult::Written);
    EXPECT_EQ(ReadFileText(moved), created);
    EXPECT_FALSE(std::filesystem::exists(file));
}

// The prefab of a Replace is deleted. Another prefab gets its name and gives it back, and the delete is undone. The undo of
// the Replace writes the old text into its own prefab and not into the other one.
TEST_F(PrefabPlaceTests, AnUndoOfAReplaceKeepsAPrefabThatHadTheNameWhileItsOwnWasDeleted)
{
    constexpr std::string_view kOther = "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Other\"\n";
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    const std::filesystem::path other = WriteAsset("Other.prefab", kOther);
    ECS::World world;
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error);
    ASSERT_NE(command, nullptr) << error;

    AssetManager& assets = EngineCore::GetInstance().GetAssetManager();
    Editor::DeleteAssetPathsCommand removal({file}, &assets, Editor::UndoTrash::NewStepFolder(assets.GetAssetRoot()), {});
    removal.Do();
    ASSERT_FALSE(std::filesystem::exists(file));
    for (const auto& [from, to] : {std::pair{other, file}, std::pair{file, other}})
    {
        std::filesystem::rename(from, to);
        ASSERT_TRUE(assets.RenameAssetPath(from, to));
    }
    ASSERT_EQ(removal.TryUndo(), Editor::ReplayResult::Written);

    EXPECT_EQ(command->TryUndo(), Editor::ReplayResult::Written);
    EXPECT_EQ(ReadFileText(file), kCratePrefab);
    EXPECT_EQ(ReadFileText(other), kOther);
}

// The user deleted the new prefab outside the editor. The undo makes the entities plain and the history goes on; the
// redo has no file to bring back, so it makes no instance of a missing prefab.
TEST_F(PrefabPlaceTests, ARedoOfCreateWithoutItsFileMakesNoInstance)
{
    ECS::World world;
    const ECS::EntityHandle crate = CreateTagged(world, "Crate", "crate", {});
    const std::filesystem::path file = m_Folder / "Crate.prefab";
    std::filesystem::create_directories(m_Folder);
    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, crate, file, false, error);
    ASSERT_NE(command, nullptr) << error;
    Editor::UndoRedoService undo;
    undo.CommitAlreadyApplied(std::move(command));
    ASSERT_TRUE(std::filesystem::remove(file));

    undo.Undo();
    EXPECT_EQ(undo.GetUndoCount(), 0u);
    EXPECT_EQ(CountInstances(world), 0u);
    undo.Redo();
    EXPECT_EQ(undo.GetRedoCount(), 0u);
    EXPECT_FALSE(std::filesystem::exists(file));
    EXPECT_EQ(CountInstances(world), 0u);
}

// Two entities of one name that no scene file knows. The scene is saved while the create of a prefab from one of them
// is undone, so the save gives each entity an id. The redo and the next undo leave each its own id.
TEST_F(PrefabPlaceTests, TheReplaysOfCreateKeepTheIdsOfASceneThatWasSavedBetweenThem)
{
    ECS::World world;
    const ECS::EntityHandle other = CreateTagged(world, "Crate", "", {});
    const ECS::EntityHandle crate = CreateTagged(world, "Crate", "", {});
    const ECS::EntityHandle lid = CreateTagged(world, "Lid", "", crate);
    const std::filesystem::path file = m_Folder / "Crate.prefab";
    std::filesystem::create_directories(m_Folder);
    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, crate, file, false, error);
    ASSERT_NE(command, nullptr) << error;
    Editor::UndoRedoService undo;
    undo.CommitAlreadyApplied(std::move(command));
    undo.Undo();
    ASSERT_NO_FATAL_FAILURE(SaveScene(world, "Yard.scene"));
    const std::string otherId = TagOf(world, other);
    const std::string crateId = TagOf(world, crate);
    const std::string lidId = TagOf(world, lid);
    ASSERT_FALSE(otherId.empty() || crateId.empty() || lidId.empty()) << "the save gave no ids";

    undo.Redo();
    ASSERT_NE(world.GetComponent<Components::PrefabInstance>(crate), nullptr);
    EXPECT_EQ(TagOf(world, crate), crateId);
    EXPECT_EQ(TagOf(world, other), otherId);
    EXPECT_NE(crateId, otherId);
    undo.Undo();
    EXPECT_EQ(TagOf(world, crate), crateId);
    EXPECT_EQ(TagOf(world, lid), lidId);
}

// The create frees the id of a child, and a scene save gives it to another entity of that name. The undo leaves it
// there, so no two entities have one id, and the next save gives the child a new one.
TEST_F(PrefabPlaceTests, AnUndoOfCreateTakesNoIdFromAnEntityThatGotItInASave)
{
    ECS::World world;
    const ECS::EntityHandle crate = CreateTagged(world, "Crate", "crate", {});
    const ECS::EntityHandle lid = CreateTagged(world, "Lid", "lid", crate);
    const ECS::EntityHandle other = CreateTagged(world, "Lid", "", {});
    const std::filesystem::path file = m_Folder / "Crate.prefab";
    std::filesystem::create_directories(m_Folder);
    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, crate, file, false, error);
    ASSERT_NE(command, nullptr) << error;
    Editor::UndoRedoService undo;
    undo.CommitAlreadyApplied(std::move(command));
    ASSERT_NO_FATAL_FAILURE(SaveScene(world, "Yard.scene"));
    ASSERT_EQ(TagOf(world, other), "lid") << "the save gave another id, so this run shows nothing";

    undo.Undo();
    EXPECT_EQ(TagOf(world, crate), "crate");
    EXPECT_EQ(TagOf(world, other), "lid");
    EXPECT_NE(TagOf(world, lid), "lid");
    ASSERT_NO_FATAL_FAILURE(SaveScene(world, "Field.scene"));
    EXPECT_EQ(TagOf(world, other), "lid");
    EXPECT_FALSE(TagOf(world, lid).empty());
    EXPECT_NE(TagOf(world, lid), "lid");
}

// Create Prefab writes the clip time that a part has at that moment, not the anchor of its last seek.
TEST_F(PrefabPlaceTests, CreatePrefabHalfASecondAfterASeekToZeroWritesTheHalfSecond)
{
    const GUID clipGuid = GUID::Generate();
    auto clip = MakeShared<AnimationClip>(clipGuid, "Synthetic://PrefabCapture");
    clip->SetChannelsAndDurationForTest({}, 2.0f);
    ECS::World world;
    Engine::Renderer::RegisterRenderWorldHooks(world);
    const ECS::EntityHandle dancer = CreateTagged(world, "Dancer", "dancer", {});
    Components::AnimatorRef seek;
    seek.ClipIndex = Engine::Renderer::ClipStore::Instance().RegisterRuntimeClip(clipGuid, clip);
    seek.Flags = Components::AnimatorRef::kFlag_Loop;
    Engine::Renderer::Playback::Reanchor(world, dancer, seek);
    ASSERT_NE(GameEngine::TestUtils::AdvancePlayback(world, dancer, 0.5f), nullptr);

    const std::filesystem::path file = m_Folder / "Dancer.prefab";
    std::filesystem::create_directories(m_Folder);
    std::string error;
    ASSERT_FALSE(Scene::CreatePrefab(world, dancer, file, error).Prefab.IsNull()) << error;
    const std::string text = ReadFileText(file);
    EXPECT_NE(text.find("AnimatorRef.AnchorTime = 0.5\n"), std::string::npos) << text;
}

// A Create on a name in use is refused without the consent to replace. A Replace keeps the replaced
// file's bytes, and its undo writes them back.
TEST_F(PrefabPlaceTests, CreatePrefabReplaceRefusesWithoutConsentAndItsUndoRestoresTheOldFile)
{
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});

    std::string error;
    EXPECT_EQ(Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, false, error), nullptr);
    EXPECT_NE(error.find("already exists"), std::string::npos) << error;
    EXPECT_EQ(ReadFileText(file), kCratePrefab);

    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error);
    ASSERT_NE(command, nullptr) << error;
    EXPECT_NE(ReadFileText(file), kCratePrefab);
    Editor::UndoRedoService undo;
    undo.CommitAlreadyApplied(std::move(command));
    undo.Undo();
    EXPECT_EQ(ReadFileText(file), kCratePrefab);
    undo.Redo();
    EXPECT_NE(ReadFileText(file).find("[prefab version=1]"), std::string::npos);
    EXPECT_NE(world.GetComponent<Components::PrefabInstance>(barrel), nullptr);
}

// Sets the write time of `file` back by one hour and returns it. A file that was written again has a later time.
static std::filesystem::file_time_type SetAnOlderWriteTime(const std::filesystem::path& file)
{
    std::filesystem::last_write_time(file, std::filesystem::last_write_time(file) - std::chrono::hours(1));
    return std::filesystem::last_write_time(file);
}

// A Replace that the create refuses leaves the file that it was to replace, with its bytes and its write time. The file
// is the same one on the disk: the watcher takes a rename of another file with that write time for a deletion, and the
// prefab loses its GUID.
TEST_F(PrefabPlaceTests, ARefusedReplaceKeepsTheFile)
{
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle instance = PlaceAt(world, WriteAsset("Other.prefab", kCratePrefab), 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(instance.IsValid());
    const std::filesystem::file_time_type written = SetAnOlderWriteTime(file);
    const std::filesystem::path sameFile = m_Folder / "Crate.link";
    std::filesystem::create_hard_link(file, sameFile);

    std::string error;
    EXPECT_EQ(Editor::CreatePrefabCommand::Create(world, nullptr, instance, file, true, error), nullptr);
    EXPECT_NE(error.find("is already a prefab instance"), std::string::npos) << error;
    ASSERT_TRUE(std::filesystem::exists(file));
    EXPECT_EQ(ReadFileText(file), kCratePrefab);
    EXPECT_EQ(std::filesystem::last_write_time(file), written) << "the refused Replace wrote the file again";
    EXPECT_TRUE(std::filesystem::equivalent(file, sameFile)) << "another file is at the path now";
    EXPECT_EQ(std::distance(std::filesystem::directory_iterator(m_Folder), std::filesystem::directory_iterator()), 3)
        << "a temporary file stayed beside the prefab";
}

// The undo of a Replace rebuilds the prefab from the file it writes back: a drop after the undo
// places the old content.
TEST_F(PrefabPlaceTests, AnUndoOfAReplaceRestoresThePrefabThatADropPlaces)
{
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    CreateTagged(world, "Hoop", "hoop", barrel);
    CreateTagged(world, "Ring", "ring", barrel);

    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error);
    ASSERT_NE(command, nullptr) << error;
    Editor::UndoRedoService undo;
    undo.CommitAlreadyApplied(std::move(command));
    undo.Undo();
    ASSERT_EQ(ReadFileText(file), kCratePrefab);

    const ECS::EntityHandle placed = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(placed.IsValid());
    EXPECT_EQ(Scene::CountPrefabEntities(world, placed), 2u) << "the drop places the root and Lid";
}

// A Replace of a prefab that instances in the scene use is refused with their count, and the file
// stays as it is.
TEST_F(PrefabPlaceTests, AReplaceOfAPrefabThatInstancesUseIsRefusedWithTheCount)
{
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    ASSERT_TRUE(PlaceAt(world, file, 0.0f, 0.0f, 0.0f).IsValid());
    ASSERT_TRUE(PlaceAt(world, file, 2.0f, 0.0f, 0.0f).IsValid());
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});

    std::string error;
    EXPECT_EQ(Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error), nullptr);
    EXPECT_EQ(error, "Crate.prefab cannot be replaced while 2 instances in this scene use it. Choose another name.");
    EXPECT_EQ(ReadFileText(file), kCratePrefab);
    EXPECT_EQ(world.GetComponent<Components::PrefabInstance>(barrel), nullptr);
}

// The undo of a Create after a save of a scene that uses the prefab reverts the instance and keeps
// the file, so the saved scene still opens; the redo makes the instance again. The saved scene uses the
// file after the redo too, so the next undo keeps it. No replay writes the file.
TEST_F(PrefabPlaceTests, AnUndoOfCreateAfterASavedSceneUsesThePrefabKeepsTheFile)
{
    ECS::World world;
    const ECS::EntityHandle crate = CreateTagged(world, "Crate", "crate", {});
    CreateTagged(world, "Lid", "lid", crate);
    const std::filesystem::path file = m_Folder / "Crate.prefab";
    std::filesystem::create_directories(m_Folder);
    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, crate, file, false, error);
    ASSERT_NE(command, nullptr) << error;
    Editor::UndoRedoService undo;
    undo.CommitAlreadyApplied(std::move(command));

    ASSERT_NO_FATAL_FAILURE(SaveScene(world, "Yard.scene"));
    const std::string created = ReadFileText(file);
    const std::filesystem::file_time_type written = SetAnOlderWriteTime(file);

    undo.Undo();
    EXPECT_EQ(world.GetComponent<Components::PrefabInstance>(crate), nullptr);
    ASSERT_TRUE(std::filesystem::exists(file)) << "the saved scene uses the file";
    undo.Redo();
    ASSERT_NE(world.GetComponent<Components::PrefabInstance>(crate), nullptr);
    undo.Undo();
    ASSERT_TRUE(std::filesystem::exists(file)) << "the saved scene uses the file after the redo too";
    EXPECT_EQ(ReadFileText(file), created);
    EXPECT_EQ(std::filesystem::last_write_time(file), written) << "a replay wrote the file again";
}

// Another program puts a file at the path while the create is undone. The redo is refused, so the next undo leaves the
// file: it is not the one that the command wrote.
TEST_F(PrefabPlaceTests, AnUndoAfterARefusedRedoOfCreateKeepsTheFileOfAnotherProgram)
{
    ECS::World world;
    const ECS::EntityHandle crate = CreateTagged(world, "Crate", "crate", {});
    const std::filesystem::path file = m_Folder / "Crate.prefab";
    std::filesystem::create_directories(m_Folder);
    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, crate, file, false, error);
    ASSERT_NE(command, nullptr) << error;
    Editor::UndoRedoService undo;
    undo.CommitAlreadyApplied(std::move(command));
    undo.Undo();
    ASSERT_FALSE(std::filesystem::exists(file));

    std::ofstream(file, std::ios::binary) << kCratePrefab;
    undo.Redo();
    ASSERT_EQ(world.GetComponent<Components::PrefabInstance>(crate), nullptr) << "the redo replaced the other file";
    undo.Undo();
    ASSERT_TRUE(std::filesystem::exists(file)) << "the undo deleted the file of the other program";
    EXPECT_EQ(ReadFileText(file), kCratePrefab);
}

// Another program changes the prefab while its Replace is undone. The redo asks before it replaces that version, and
// the next undo brings it back, not the version of the first Replace.
TEST_F(PrefabPlaceTests, AnUndoAfterARedoOfAReplaceBringsBackTheTextOfAnotherProgram)
{
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error);
    ASSERT_NE(command, nullptr) << error;
    Editor::UndoRedoService undo;
    undo.CommitAlreadyApplied(std::move(command));
    undo.Undo();

    const std::string changed = std::string(kCratePrefab) + "Transform.position = (0, 1, 0)\n";
    std::ofstream(file, std::ios::binary) << changed;
    undo.Redo();
    EXPECT_EQ(ReadFileText(file), changed);
    EXPECT_EQ(world.GetComponent<Components::PrefabInstance>(barrel), nullptr) << "the refused redo changed the entity";
    ASSERT_TRUE(undo.GetRefusal());
    const Editor::UndoRedoService::ReplayRefusal refusal = *undo.GetRefusal();
    EXPECT_NE(refusal.Text.find("'Crate.prefab' changed since this step."), std::string::npos) << refusal.Text;
    EXPECT_TRUE(undo.ReplayAnyway(refusal));
    ASSERT_NE(world.GetComponent<Components::PrefabInstance>(barrel), nullptr);
    undo.Undo();
    EXPECT_EQ(ReadFileText(file), changed);
}

// A pull changes the prefab after a Replace. The undo asks before it puts the old prefab over the pull, and the instance
// stays one until then.
TEST_F(PrefabPlaceTests, AnUndoOfAReplaceAsksBeforeItTakesAPullAway)
{
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error);
    ASSERT_NE(command, nullptr) << error;
    Editor::UndoRedoService undo;
    undo.CommitAlreadyApplied(std::move(command));
    const std::string pulled = ReadFileText(file) + "Transform.position = (0, 1, 0)\n";
    std::ofstream(file, std::ios::binary) << pulled;

    EXPECT_FALSE(undo.Undo());
    EXPECT_EQ(ReadFileText(file), pulled);
    EXPECT_NE(world.GetComponent<Components::PrefabInstance>(barrel), nullptr) << "the refused undo changed the entity";
    ASSERT_TRUE(undo.GetRefusal());
    const Editor::UndoRedoService::ReplayRefusal refusal = *undo.GetRefusal();
    EXPECT_TRUE(undo.ReplayAnyway(refusal)) << undo.GetLastError();
    EXPECT_EQ(ReadFileText(file), kCratePrefab);
    EXPECT_TRUE(undo.Redo()) << undo.GetLastError();
    EXPECT_EQ(ReadFileText(file), pulled) << "the redo lost the pull that the undo replaced";
}

// The user applies an override to the prefab of a Replace. The undo of the Apply takes the edit out of the file, so the
// undo of the Replace asks nothing.
TEST_F(PrefabPlaceTests, AnUndoOfAReplacePastAnApplyAsksNothing)
{
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    const ECS::EntityHandle hoop = CreateTagged(world, "Hoop", "hoop", barrel);
    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error);
    ASSERT_NE(command, nullptr) << error;
    Editor::UndoRedoService undo;
    undo.CommitAlreadyApplied(std::move(command));
    const std::string created = ReadFileText(file);
    auto* name = world.GetComponentForWrite<Components::Name>(hoop);
    ASSERT_NE(name, nullptr);
    *name = Components::Name{};
    std::string_view("Ring").copy(name->value, sizeof(name->value) - 1);
    const Scene::PrefabOverrideTarget renamed{hoop, {Scene::PrefabOverrideKind::Field, "Name", "value"}};
    Editor::ApplyPrefabOverridesAsOneStep(world, std::span(&renamed, 1), &undo, nullptr, "Apply");
    ASSERT_EQ(undo.GetUndoCount(), 2u);
    const std::string applied = ReadFileText(file);
    ASSERT_NE(applied, created);

    EXPECT_TRUE(undo.Undo()) << undo.GetLastError();
    EXPECT_EQ(ReadFileText(file), created);
    EXPECT_TRUE(undo.Undo()) << undo.GetLastError();
    EXPECT_EQ(ReadFileText(file), kCratePrefab);
    EXPECT_TRUE(undo.Redo()) << undo.GetLastError();
    EXPECT_TRUE(undo.Redo()) << undo.GetLastError();
    EXPECT_EQ(ReadFileText(file), applied);
}

// A delete takes the prefab after a Replace. The undo makes the old one again only when the user wants that, and the
// redo finds the file that the undo made.
TEST_F(PrefabPlaceTests, AnUndoOfAReplaceAsksBeforeItMakesThePrefabAgain)
{
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error);
    ASSERT_NE(command, nullptr) << error;
    Editor::UndoRedoService undo;
    undo.CommitAlreadyApplied(std::move(command));
    const std::string replaced = ReadFileText(file);
    Editor::FollowedAssetPath::DeletedPaths deleted;
    deleted.Hold(&EngineCore::GetInstance().GetAssetManager(), file);
    ASSERT_TRUE(std::filesystem::remove(file));

    EXPECT_FALSE(undo.Undo());
    EXPECT_FALSE(std::filesystem::exists(file));
    ASSERT_TRUE(undo.GetRefusal());
    const Editor::UndoRedoService::ReplayRefusal refusal = *undo.GetRefusal();
    EXPECT_TRUE(undo.ReplayAnyway(refusal)) << undo.GetLastError();
    EXPECT_EQ(ReadFileText(file), kCratePrefab);
    EXPECT_TRUE(undo.Redo()) << undo.GetLastError();
    EXPECT_EQ(ReadFileText(file), replaced) << "the redo took the file for another one";
}

// The undo of a Replace cannot write the old prefab back, so the step stays, and the next undo brings it back.
TEST_F(PrefabPlaceTests, AnUndoOfAReplaceThatCannotWriteKeepsTheOldTextForTheNextOne)
{
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error);
    ASSERT_NE(command, nullptr) << error;
    Editor::UndoRedoService undo;
    undo.CommitAlreadyApplied(std::move(command));
    {
        const ScopedNewFilesDenied denied(m_Folder);
        ASSERT_TRUE(denied.IsDenied());
        Editor::TestStubs::LastSceneViewNotice().clear();
        undo.Undo();
    }
    const std::string& notice = Editor::TestStubs::LastSceneViewNotice();
    EXPECT_TRUE(notice.starts_with("The undo cannot write \"Crate.prefab\" (")) << notice;
    ASSERT_NE(ReadFileText(file), kCratePrefab) << "the undo wrote the file";
    EXPECT_NE(world.GetComponent<Components::PrefabInstance>(barrel), nullptr) << "the refused undo changed the entity";

    undo.Undo();
    EXPECT_EQ(ReadFileText(file), kCratePrefab);
    EXPECT_EQ(world.GetComponent<Components::PrefabInstance>(barrel), nullptr);
}

// Runs `replay` without memory from its allocation `match` on. True when the replay asked for that one. A replay that
// threw adds one to `failed`.
static bool ReplayWithoutMemory(const std::function<void()>& replay, std::uint32_t match, std::uint32_t& failed)
{
    const Memory::Testing::ScopedAllocationFault fault(0, match, Memory::Testing::FaultRepeat::Every);
    try
    {
        replay();
    }
    catch (const std::bad_alloc&)
    {
        ++failed;
    }
    return fault.Fired();
}

// Denies the memory of an undo from one allocation on, then from a later one, until the undo needs no more. The next
// undo brings the old prefab and the plain entity back, and the history takes the next edit.
TEST_F(PrefabPlaceTests, AnUndoOfAReplaceThatGetsNoMemoryKeepsTheOldPrefabForTheNextOne)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    constexpr std::uint32_t kMostAllocations = 20000;
    std::uint32_t failed = 0;
    bool isDenied = true;
    for (std::uint32_t match = 1; isDenied; match += 1 + match / 8)
    {
        ASSERT_LE(match, kMostAllocations);
        SCOPED_TRACE(match);
        const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
        ECS::World world;
        const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
        std::string error;
        auto command = Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error);
        ASSERT_NE(command, nullptr) << error;
        Editor::UndoRedoService undo;
        undo.CommitAlreadyApplied(std::move(command));
        isDenied = ReplayWithoutMemory([&undo] { undo.Undo(); }, match, failed);
        undo.Undo();
        ASSERT_EQ(ReadFileText(file), kCratePrefab);
        ASSERT_EQ(world.GetComponent<Components::PrefabInstance>(barrel), nullptr);
        ASSERT_EQ(undo.GetUndoCount(), 0u);
    }
    EXPECT_GT(failed, 1u);
}

// The same for the redo: the next one brings the new prefab and the instance back, and an undo after it still has the
// old prefab.
TEST_F(PrefabPlaceTests, ARedoOfAReplaceThatGetsNoMemoryKeepsBothPrefabsForTheNextReplays)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    constexpr std::uint32_t kMostAllocations = 20000;
    std::uint32_t failed = 0;
    bool isDenied = true;
    for (std::uint32_t match = 1; isDenied; match += 1 + match / 8)
    {
        ASSERT_LE(match, kMostAllocations);
        SCOPED_TRACE(match);
        const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
        ECS::World world;
        const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
        std::string error;
        auto command = Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error);
        ASSERT_NE(command, nullptr) << error;
        const std::string created = ReadFileText(file);
        Editor::UndoRedoService undo;
        undo.CommitAlreadyApplied(std::move(command));
        undo.Undo();
        isDenied = ReplayWithoutMemory([&undo] { undo.Redo(); }, match, failed);
        undo.Redo();
        ASSERT_EQ(ReadFileText(file), created);
        ASSERT_NE(world.GetComponent<Components::PrefabInstance>(barrel), nullptr);
        ASSERT_EQ(undo.GetRedoCount(), 0u);
        undo.Undo();
        ASSERT_EQ(ReadFileText(file), kCratePrefab);
    }
    EXPECT_GT(failed, 1u);
}

// Memory runs out for good after a Replace wrote its file. The create is refused with no memory for a take-back. The
// old prefab and the entity are as before, with no file left beside the prefab.
TEST_F(PrefabPlaceTests, AReplaceWithNoMemoryAfterItsWriteGivesTheOldPrefabBack)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    world.AddComponentImmediate(barrel, PrefabReadHookProbe{});
    std::optional<Memory::Testing::ScopedAllocationFault> fault;
    const ScopedPrefabReadHook hook(
        [&fault]
        {
            if (!fault)
                fault.emplace(0, 1u, Memory::Testing::FaultRepeat::Every);
        });

    std::string error;
    std::unique_ptr<Editor::CreatePrefabCommand> command =
        Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error);
    ASSERT_TRUE(fault.has_value()) << "the create did not read its file: " << error;
    fault.reset();
    EXPECT_EQ(command, nullptr);
    EXPECT_EQ(error, "Cannot create the prefab " + PathToNativeUtf8(file) +
                         ": there is not enough memory. Close other programs, then try again.");
    EXPECT_EQ(ReadFileText(file), kCratePrefab);
    EXPECT_EQ(CountFiles(m_Folder), 1);
    EXPECT_EQ(world.GetComponent<Components::PrefabInstance>(barrel), nullptr);
}

// Code that reads a component throws after a Replace wrote its file. The caller gets the exception, and the old prefab
// and the entity are as before.
TEST_F(PrefabPlaceTests, AReplaceThatThrowsAfterItsWriteGivesTheOldPrefabBack)
{
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    world.AddComponentImmediate(barrel, PrefabReadHookProbe{});
    const ScopedPrefabReadHook hook([] { throw std::runtime_error("read"); });

    std::string error;
    EXPECT_THROW((void)Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error),
                 std::runtime_error);
    EXPECT_EQ(ReadFileText(file), kCratePrefab);
    EXPECT_EQ(CountFiles(m_Folder), 1);
    EXPECT_EQ(world.GetComponent<Components::PrefabInstance>(barrel), nullptr);
}

// The system refuses the take-back of a Replace, because its folder takes no new entry and another program holds the
// new file. The old prefab stays beside the new one. The error names it, or the Log when the create throws.
TEST_F(PrefabPlaceTests, AnOldPrefabThatCannotComeBackStaysInAFileThatTheErrorNames)
{
    for (const bool throws : {false, true})
    {
        SCOPED_TRACE(throws ? "the create throws" : "the create is refused");
        const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
        ECS::World world;
        const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
        world.AddComponentImmediate(barrel, PrefabReadHookProbe{});
        std::string error;
        std::vector<std::string> logged;
        {
            std::optional<ScopedNewFilesDenied> denied;
            std::ifstream held;
            const ScopedPrefabReadHook hook(
                [this, throws, &file, &denied, &held]
                {
                    denied.emplace(m_Folder);
                    held.open(file, std::ios::binary);
                    if (throws)
                        throw std::runtime_error("read");
                    throw std::bad_alloc();
                });
            const TestLog::ScopedLogCapture capture(&logged, Logger::LogLevel::Error);
            const auto create = [&world, barrel, &file, &error]
            { return Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error); };
            if (throws)
                EXPECT_THROW((void)create(), std::runtime_error);
            else
                EXPECT_EQ(create(), nullptr);
            ASSERT_TRUE(denied && denied->IsDenied() && held.is_open()) << error;
        }
        EXPECT_NE(ReadFileText(file), kCratePrefab);
        std::filesystem::path kept;
        for (const auto& entry : std::filesystem::directory_iterator(m_Folder))
        {
            if (entry.path().filename() != file.filename())
                kept = entry.path().lexically_normal();
        }
        ASSERT_FALSE(kept.empty()) << error;
        EXPECT_EQ(ReadFileText(kept), kCratePrefab);
        const std::string where = "The old one is in " + PathToUtf8(kept);
        if (throws)
            EXPECT_EQ(TestLog::CountLinesContaining(logged, where), 1u);
        else
            EXPECT_NE(error.find(where), std::string::npos) << error;
        EXPECT_EQ(world.GetComponent<Components::PrefabInstance>(barrel), nullptr);
        std::filesystem::remove(kept);
    }
}

// Another program changes a prefab after an Apply, and the user takes the change away with Undo Anyway. There is no
// memory after the write, and the system refuses the way back. The change stays in a file beside the prefab, and the
// notice names that file.
TEST_F(PrefabPlaceTests, AChangeThatAFailedUndoCannotPutBackStaysInAFileThatTheNoticeNames)
{
    using Components::NavigationSurface;
    const std::string before = "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n"
                               "PrefabReadHookProbe.Value = 0\nNavigationSurface.AgentRadius = 1\n";
    std::function<void()> onRead = [] {};
    const ScopedPrefabReadHook hook([&onRead] { onRead(); });
    const std::filesystem::path file = WriteAsset("Crate.prefab", before);
    ECS::World world;
    const ECS::EntityHandle crate = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(world.HasComponent<NavigationSurface>(crate));
    world.GetComponentForWrite<NavigationSurface>(crate)->AgentRadius = 2.0f;
    Editor::UndoRedoService undo;
    const Scene::PrefabOverrideTarget radius{crate,
                                             {Scene::PrefabOverrideKind::Field, "NavigationSurface", "AgentRadius"}};
    Editor::ApplyPrefabOverridesAsOneStep(world, std::span(&radius, 1), &undo, &Notifications(), "Apply");
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    const std::string pulled = ReadFileText(file) + "Transform.position = (0, 1, 0)\n";
    std::ofstream(file, std::ios::binary) << pulled;
    undo.Undo();
    const std::optional<Editor::UndoRedoService::ReplayRefusal> asked = undo.GetRefusal();
    ASSERT_TRUE(asked);

    {
        std::optional<ScopedNewFilesDenied> denied;
        std::ifstream held;
        onRead = [this, &file, &denied, &held]
        {
            if (!denied)
            {
                denied.emplace(m_Folder);
                held.open(file, std::ios::binary);
            }
            throw std::bad_alloc();
        };
        EXPECT_FALSE(undo.ReplayAnyway(*asked));
        ASSERT_TRUE(denied && denied->IsDenied() && held.is_open());
        onRead = [] {};
    }
    EXPECT_EQ(ReadFileText(file), before);
    std::filesystem::path kept;
    for (const auto& entry : std::filesystem::directory_iterator(m_Folder))
    {
        if (entry.path().filename() != file.filename())
            kept = entry.path().lexically_normal();
    }
    ASSERT_FALSE(kept.empty()) << "the change is on no disk";
    EXPECT_EQ(ReadFileText(kept), pulled);
    const std::optional<Editor::UndoRedoService::ReplayRefusal> refused = undo.GetRefusal();
    ASSERT_TRUE(refused);
    EXPECT_NE(refused->Text.find("The old one is in " + PathToUtf8(kept)), std::string::npos) << refused->Text;

    // As the notice says.
    std::filesystem::remove(file);
    std::filesystem::rename(kept, file);
    undo.Undo();
    const std::optional<Editor::UndoRedoService::ReplayRefusal> again = undo.GetRefusal();
    ASSERT_TRUE(again);
    EXPECT_TRUE(undo.ReplayAnyway(*again));
    EXPECT_EQ(ReadFileText(file), before);
    undo.Redo();
    EXPECT_EQ(ReadFileText(file), pulled);
}

// Code that reads a component throws after the write of a prefab's text. The caller gets the exception, and the file
// has the old text.
TEST_F(PrefabPlaceTests, AWriteOfAPrefabTextThatThrowsGivesTheFileBack)
{
    std::function<void()> onRead = [] {};
    const ScopedPrefabReadHook hook([&onRead] { onRead(); });
    const std::string before =
        "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\nPrefabReadHookProbe.Value = 0\n";
    const std::filesystem::path file = WriteAsset("Crate.prefab", before);
    ECS::World world;
    ASSERT_TRUE(PlaceAt(world, file, 0.0f, 0.0f, 0.0f).IsValid());

    onRead = [] { throw std::runtime_error("read"); };
    const Scene::PrefabFileText changed{file, before + "Transform.position = (0, 1, 0)\n"};
    std::string error;
    EXPECT_THROW((void)Scene::WritePrefabFileTexts(std::span(&changed, 1), error), std::runtime_error);
    onRead = [] {};
    EXPECT_EQ(ReadFileText(file), before);
    EXPECT_EQ(CountFiles(m_Folder), 1);
}

// The second of two prefabs cannot be written, and code that reads a component throws while the first one goes back.
// The caller hears why the write failed, and both files have the old text.
TEST_F(PrefabPlaceTests, AFailedWriteOfPrefabTextsSaysWhyWhenItsWayBackThrows)
{
    std::function<void()> onRead = [] {};
    const ScopedPrefabReadHook hook([&onRead] { onRead(); });
    const std::string before =
        "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\nPrefabReadHookProbe.Value = 0\n";
    const std::filesystem::path first = WriteAsset("Crate.prefab", before);
    const std::filesystem::path second = WriteAsset("Barrel.prefab", before);
    ECS::World world;
    ASSERT_TRUE(PlaceAt(world, first, 0.0f, 0.0f, 0.0f).IsValid());

    const std::string longText = before + std::string(std::size_t{1} << 16, '\n');
    const std::array<Scene::PrefabFileText, 2> changed{{{first, before + "\n"}, {second, longText}}};
    std::string error;
    bool hasThrown = false;
    onRead = [&hasThrown]
    {
        hasThrown = true;
        throw std::runtime_error("read");
    };
    {
#ifdef _WIN32
        const std::ifstream held(second, std::ios::binary);
#else
        const TestUtils::ScopedFileSizeLimit noLongTextFits(longText.size() / 2);
#endif
        EXPECT_FALSE(Scene::WritePrefabFileTexts(changed, error));
    }
    onRead = [] {};
    EXPECT_TRUE(hasThrown) << "control: the way back read the component";
    EXPECT_NE(error.find("Barrel.prefab"), std::string::npos) << error;
    EXPECT_EQ(ReadFileText(first), before);
    EXPECT_EQ(ReadFileText(second), before);
    EXPECT_EQ(CountFiles(m_Folder), 2);
}

// The system does not tell if a file is at the path. The create is refused before its write, with the cause of the
// system: a create that takes the path for a free one deletes the file when it is refused later.
TEST_F(PrefabPlaceTests, AReplaceOfAFileThatTheSystemDoesNotDescribeIsRefusedBeforeItsWrite)
{
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    std::string error;
    std::error_code cause;
    {
        const ScopedFileFactsDenied denied(file);
        ASSERT_TRUE(denied.IsDenied());
        (void)std::filesystem::exists(file, cause);
        ASSERT_TRUE(cause) << "the system describes the file";
        EXPECT_EQ(Editor::CreatePrefabCommand::Create(world, nullptr, barrel, file, true, error), nullptr);
    }
    EXPECT_NE(error.find(FileSystem::SystemReason(cause)), std::string::npos) << error;
    ASSERT_TRUE(std::filesystem::exists(file));
    EXPECT_EQ(ReadFileText(file), kCratePrefab);
    EXPECT_EQ(world.GetComponent<Components::PrefabInstance>(barrel), nullptr);
}

// A path longer than 260 characters, which the plain calls of Windows do not see: a Replace that is refused after its
// write gives the old prefab back there too.
TEST_F(PrefabPlaceTests, ARefusedReplacePastThe260thCharacterOfThePathGivesTheOldPrefabBack)
{
    const std::filesystem::path assetPath = m_Folder / TestUtils::LongRelativeFolder(300) / "Crate.prefab";
    const std::filesystem::path file = FileSystem::ExtendedLengthPath(assetPath);
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << kCratePrefab;
    ECS::World world;
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    world.AddComponentImmediate(barrel, PrefabReadHookProbe{});
    std::string error;
    {
        const ScopedPrefabReadHook hook([] { throw std::bad_alloc(); });
        EXPECT_EQ(Editor::CreatePrefabCommand::Create(world, nullptr, barrel, assetPath, true, error), nullptr);
    }
    EXPECT_NE(error.find("not enough memory"), std::string::npos) << error;
    EXPECT_EQ(ReadFileText(file), kCratePrefab);
    EXPECT_EQ(CountFiles(file.parent_path()), 1);
}

// The undo cannot delete the file: on Windows another program holds it, elsewhere the folder is not writable. The Log says
// so and the step stays, so the next undo deletes the file.
TEST_F(PrefabPlaceTests, AnUndoThatCannotDeleteTheFileSaysSoAndTheNextOneTriesAgain)
{
    ECS::World world;
    const ECS::EntityHandle crate = CreateTagged(world, "Crate", "crate", {});
    const std::filesystem::path file = m_Folder / "Crate.prefab";
    std::filesystem::create_directories(m_Folder);
    std::string error;
    auto command = Editor::CreatePrefabCommand::Create(world, nullptr, crate, file, false, error);
    ASSERT_NE(command, nullptr) << error;
    Editor::UndoRedoService undo;
    undo.CommitAlreadyApplied(std::move(command));

    std::vector<std::string> errors;
    {
        const std::ifstream held(file, std::ios::binary);
        const ScopedNewFilesDenied denied(m_Folder);
        ASSERT_TRUE(held.is_open() && denied.IsDenied());
        const TestLog::ScopedLogCapture capture(&errors, Logger::LogLevel::Error);
        undo.Undo();
    }
    ASSERT_TRUE(std::filesystem::exists(file));
    ASSERT_EQ(errors.size(), 1u);
    EXPECT_NE(errors.front().find("was not deleted"), std::string::npos) << errors.front();
    EXPECT_NE(world.GetComponent<Components::PrefabInstance>(crate), nullptr) << "the refused undo changed the entity";

    undo.Undo();
    EXPECT_FALSE(std::filesystem::exists(file));
}

namespace
{

// One call of the dialog's create handler.
struct CreateRequest
{
    std::filesystem::path File;
    bool Replace = false;
};

// The dialog request for `names` in `folder`, under the asset root.
Editor::CreatePrefabDialog::Request DialogRequest(std::vector<std::string> names, std::size_t entityCount,
                                                  std::vector<std::string> outgoing, const std::filesystem::path& folder)
{
    return {std::move(names), entityCount, std::move(outgoing), folder,
            EngineCore::GetInstance().GetAssetManager().GetAssetRoot()};
}

template <typename Control>
Control& DialogPart(Editor::CreatePrefabDialog& dialog, StringId id)
{
    auto* part = dynamic_cast<Control*>(dialog.FindById(id));
    EXPECT_NE(part, nullptr);
    return *part;
}

} // namespace

// The dialog shows the name, the folder under Assets and the entity count; Create hands the file
// to the handler and closes the dialog.
TEST_F(PrefabPlaceTests, TheCreatePrefabDialogShowsTheFieldsAndCreatesInTheFolder)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::CreatePrefabDialog dialog;
    std::vector<CreateRequest> requests;
    dialog.Open(DialogRequest({"Crate"}, 3, {}, m_Folder),
        [&requests](const std::vector<std::filesystem::path>& files, bool replace, std::string&)
        {
            requests.push_back({files.front(), replace});
            return true;
        },
        {});
    ASSERT_TRUE(dialog.IsOpen());
    EXPECT_EQ(DialogPart<TextField>(dialog, "create-prefab-name"_sid).GetValue(), "Crate");
    EXPECT_EQ(DialogPart<Label>(dialog, "create-prefab-folder"_sid).GetText(),
              "Assets/" + m_Folder.filename().string());
    EXPECT_EQ(DialogPart<Label>(dialog, "create-prefab-count"_sid).GetText(), "The prefab holds 3 entities.");
    EXPECT_FALSE(DialogPart<Label>(dialog, "create-prefab-references"_sid).HasClass("visible"));

    DialogPart<Button>(dialog, "create-prefab-create"_sid).TriggerClick();
    ASSERT_EQ(requests.size(), 1u);
    EXPECT_EQ(requests[0].File, (m_Folder / "Crate.prefab").lexically_normal());
    EXPECT_FALSE(requests[0].Replace);
    EXPECT_FALSE(dialog.IsOpen());

    dialog.Open(DialogRequest({"Trigger"}, 1,
                              {"Trigger's Target points at Gate", "Trigger's Source points at Door"},
                              m_Folder),
                [](const std::vector<std::filesystem::path>&, bool, std::string&) { return true; }, {});
    Label& references = DialogPart<Label>(dialog, "create-prefab-references"_sid);
    EXPECT_TRUE(references.HasClass("visible"));
    EXPECT_EQ(references.GetText(), "These fields point at entities outside the prefab. This instance keeps them; the "
                                    "prefab file leaves them empty.\nTrigger's Target points at Gate\n"
                                    "Trigger's Source points at Door");
    const std::vector<std::string> oneLine{"Trigger's Target points at Gate"};
    EXPECT_EQ(Editor::CreatePrefabDialog::ListOutgoingReferences(oneLine, 1),
              "This field points at an entity outside the prefab. This instance keeps it; the prefab file leaves it "
              "empty.\nTrigger's Target points at Gate");
}

// A file with the name in the folder: the first Create says so and the button reads Replace; the
// second Create replaces. A refused create keeps the dialog open with the cause; Cancel closes it
// and calls nothing.
TEST_F(PrefabPlaceTests, TheCreatePrefabDialogAsksBeforeAReplaceAndCancelChangesNothing)
{
    UIRegistration::RegisterBuiltInControls();
    const std::filesystem::path existing = WriteAsset("Crate.prefab", kCratePrefab);
    Editor::CreatePrefabDialog dialog;
    std::vector<CreateRequest> requests;
    bool refuse = true;
    const auto handler = [&requests, &refuse](const std::vector<std::filesystem::path>& files, bool replace, std::string& outError)
    {
        requests.push_back({files.front(), replace});
        if (refuse)
            outError = "Cannot replace the file.";
        return !refuse;
    };
    dialog.Open(DialogRequest({"Crate"}, 1, {}, m_Folder), handler, {});
    auto& create = DialogPart<Button>(dialog, "create-prefab-create"_sid);
    auto& message = DialogPart<Label>(dialog, "create-prefab-message"_sid);

    create.TriggerClick();
    EXPECT_TRUE(requests.empty()) << "the first Create only asks";
    EXPECT_EQ(create.GetText(), "Replace");
    EXPECT_TRUE(message.HasClass("visible"));
    EXPECT_NE(message.GetText().find("Crate.prefab"), std::string::npos) << message.GetText();

    create.TriggerClick(/*mods=*/0, /*clickCount=*/2);
    EXPECT_TRUE(requests.empty()) << "the second press of a double click answered";

    create.TriggerClick(/*mods=*/0, /*clickCount=*/1);
    ASSERT_EQ(requests.size(), 1u);
    EXPECT_TRUE(requests[0].Replace);
    EXPECT_TRUE(dialog.IsOpen()) << "a refused create keeps the dialog open";
    EXPECT_EQ(message.GetText(), "Cannot replace the file.");

    requests.clear();
    DialogPart<Button>(dialog, "create-prefab-cancel"_sid).TriggerClick();
    EXPECT_FALSE(dialog.IsOpen());
    EXPECT_TRUE(requests.empty());
    EXPECT_EQ(ReadFileText(existing), kCratePrefab) << "Cancel leaves the file as it was";
}

// The dialog has the rule of a rename in the Assets panel, also for a name that only Windows refuses.
TEST_F(PrefabPlaceTests, TheCreatePrefabDialogRefusesANameThatNoSystemTakes)
{
    UIRegistration::RegisterBuiltInControls();
    for (const std::string name : {"", "a/b", "Crate.", "CON", ".hidden"})
    {
        SCOPED_TRACE(name);
        Editor::CreatePrefabDialog dialog;
        std::vector<std::filesystem::path> created;
        dialog.Open(DialogRequest({name}, 1, {}, m_Folder),
                    [&created](const std::vector<std::filesystem::path>& files, bool, std::string&)
                    {
                        created = files;
                        return true;
                    },
                    {});
        DialogPart<Button>(dialog, "create-prefab-create"_sid).TriggerClick();
        EXPECT_TRUE(created.empty());
        EXPECT_TRUE(dialog.IsOpen());
        EXPECT_EQ(DialogPart<Label>(dialog, "create-prefab-message"_sid).GetText(),
                  Editor::DescribeAssetNameProblem(name, ".prefab"));
    }
}

// A name in use by a file that instances in the scene use: the first Create states why the file
// cannot be replaced and disables Create, so neither a click nor Enter offers a Replace; a new name
// enables Create again.
TEST_F(PrefabPlaceTests, TheCreatePrefabDialogRefusesAReplaceThatInstancesBlockBeforeItIsOffered)
{
    UIRegistration::RegisterBuiltInControls();
    // First local: destroyed last, after the UIManager released its buffers.
    SharedDeviceReleaseRetirement releaseRetirement;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    UIManager ui(device);
    auto root = std::make_unique<UIElement>();
    auto ownedDialog = std::make_unique<Editor::CreatePrefabDialog>();
    Editor::CreatePrefabDialog& dialog = *ownedDialog;
    root->AddChild(std::move(ownedDialog));
    ui.SetRoot(std::move(root));
    const std::filesystem::path existing = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    ASSERT_TRUE(PlaceAt(world, existing, 0.0f, 0.0f, 0.0f).IsValid());
    std::vector<CreateRequest> requests;
    dialog.Open(DialogRequest({"Crate"}, 1, {}, m_Folder),
        [&requests](const std::vector<std::filesystem::path>& files, bool replace, std::string&)
        {
            requests.push_back({files.front(), replace});
            return true;
        },
        [&world](const std::filesystem::path& file)
        { return Editor::CreatePrefabCommand::DescribeReplaceRefusal(world, file); });
    ui.DrainDeferredActionsOnce();
    auto& create = DialogPart<Button>(dialog, "create-prefab-create"_sid);
    auto& message = DialogPart<Label>(dialog, "create-prefab-message"_sid);

    create.TriggerClick();
    EXPECT_EQ(message.GetText(), "Crate.prefab cannot be replaced while 1 instance in this scene uses it. Choose "
                                 "another name.");
    EXPECT_TRUE(message.HasClass("visible"));
    EXPECT_EQ(create.GetText(), "Create") << "no Replace is offered";
    EXPECT_FALSE(create.IsEnabled());
    create.TriggerClick();
    ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0);
    EXPECT_TRUE(requests.empty()) << "neither a click nor Enter creates while Create is disabled";

    ui.OnKey(Input::kKeyCode_End, Input::kKeyActionPress, 0);
    ui.OnChar('2');
    EXPECT_TRUE(create.IsEnabled()) << "a new name enables Create";
    EXPECT_FALSE(message.HasClass("visible"));
    create.TriggerClick();
    ASSERT_EQ(requests.size(), 1u);
    EXPECT_EQ(requests[0].File, (m_Folder / "Crate2.prefab").lexically_normal());
    EXPECT_EQ(ReadFileText(existing), kCratePrefab);
}

// Keys through a real UIManager: Enter in the name field presses Create with the default name. Escape
// after an edit reverts the edit and creates nothing; the next Escape closes the dialog.
TEST_F(PrefabPlaceTests, EnterInTheCreatePrefabNameCreatesAndEscapeCancels)
{
    UIRegistration::RegisterBuiltInControls();
    // First local: destroyed last, after the UIManager released its buffers.
    SharedDeviceReleaseRetirement releaseRetirement;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    UIManager ui(device);
    auto root = std::make_unique<UIElement>();
    auto ownedDialog = std::make_unique<Editor::CreatePrefabDialog>();
    Editor::CreatePrefabDialog* dialog = ownedDialog.get();
    root->AddChild(std::move(ownedDialog));
    ui.SetRoot(std::move(root));
    std::vector<CreateRequest> requests;
    const auto handler = [&requests](const std::vector<std::filesystem::path>& files, bool replace, std::string&)
    {
        requests.push_back({files.front(), replace});
        return true;
    };
    auto& name = DialogPart<TextField>(*dialog, "create-prefab-name"_sid);

    dialog->Open(DialogRequest({"Crate"}, 1, {}, m_Folder), handler, {});
    ui.DrainDeferredActionsOnce();
    ASSERT_EQ(ui.GetFocusedElementId(), name.GetId()) << "the dialog focuses the name field";
    ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0);
    ASSERT_EQ(requests.size(), 1u) << "Enter presses Create";
    EXPECT_EQ(requests[0].File, (m_Folder / "Crate.prefab").lexically_normal());
    EXPECT_FALSE(dialog->IsOpen());

    requests.clear();
    dialog->Open(DialogRequest({"Crate"}, 1, {}, m_Folder), handler, {});
    ui.DrainDeferredActionsOnce();
    ui.OnChar('X');
    ui.OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0);
    EXPECT_TRUE(dialog->IsOpen()) << "the first Escape reverts the edit";
    EXPECT_EQ(name.GetValue(), "Crate");
    ui.OnKey(Input::kKeyCode_Escape, Input::kKeyActionPress, 0);
    EXPECT_FALSE(dialog->IsOpen()) << "the next Escape cancels";
    EXPECT_TRUE(requests.empty()) << "Escape creates nothing";
}

// A key that the person holds comes again and again. Enter asks about the prefab file that is there, in the name and on
// the Create button, and only the Replace button answers.
TEST_F(PrefabPlaceTests, AHeldEnterInTheCreatePrefabDialogReplacesNoFile)
{
    UIRegistration::RegisterBuiltInControls();
    WriteAsset("Crate.prefab", kCratePrefab);
    for (const bool isOnTheButton : {false, true})
    {
        SCOPED_TRACE(isOnTheButton ? "on the Create button" : "in the name");
        UIManager ui(nullptr);
        auto ownedDialog = std::make_unique<Editor::CreatePrefabDialog>();
        Editor::CreatePrefabDialog& dialog = *ownedDialog;
        ui.SetRoot(std::move(ownedDialog));
        std::vector<CreateRequest> requests;
        dialog.Open(DialogRequest({"Crate"}, 1, {}, m_Folder),
                    [&requests](const std::vector<std::filesystem::path>& files, bool replace, std::string&)
                    {
                        requests.push_back({files.front(), replace});
                        return true;
                    },
                    {});
        ui.DrainDeferredActionsOnce();
        auto& create = DialogPart<Button>(dialog, "create-prefab-create"_sid);
        if (isOnTheButton)
            ui.FocusElement(&create);

        ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionPress, 0);
        EXPECT_EQ(create.GetText(), "Replace") << "Enter asks";
        ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionRepeat, 0);
        ui.OnKey(Input::kKeyCode_Enter, Input::kKeyActionRepeat, 0);
        EXPECT_TRUE(requests.empty()) << "the held key was the answer";
        EXPECT_TRUE(dialog.IsOpen());

        requests.clear();
        create.TriggerClick();
        ASSERT_EQ(requests.size(), 1u);
        EXPECT_TRUE(requests[0].Replace);
    }
}

namespace
{

UI::Interaction::DropRequest HierarchyDrag(std::vector<std::uint64_t> treeIds)
{
    UI::Interaction::DropRequest request;
    request.payload = UI::Interaction::DragPayload::Create(Editor::HierarchyEntityDragPayload{std::move(treeIds), {}});
    return request;
}

} // namespace

// A Hierarchy entity dropped on an Assets folder becomes a prefab there at once, named for the entity,
// in one undo step; a name in use gets " (1)", " (2)" and on, as a paste does. A drag of an instance is
// refused.
TEST_F(PrefabPlaceTests, AHierarchyEntityDroppedOnAnAssetsFolderCreatesThePrefabThere)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    ECS::World world;
    const ECS::EntityHandle sphere = CreateTagged(world, "Sphere", "sphere", {});
    CreateTagged(world, "Lid", "lid", sphere);
    const ECS::EntityHandle second = CreateTagged(world, "Sphere", "sphere_2", {});
    std::filesystem::create_directories(m_Folder);
    Editor::UndoRedoService undo;
    EditorContext editor;
    editor.World = &world;
    editor.UndoRedo = &undo;
    const auto& registry = Editor::AssetsFolderDropRegistry::Get();

    const UI::Interaction::DropRequest request = HierarchyDrag({Editor::EncodeHierarchyTreeId(sphere)});
    const Editor::AssetsFolderDrop drop{request, m_Folder, &editor};
    ASSERT_TRUE(registry.Accepts(request.payload.TypeId));
    const UI::Interaction::DropFeedback feedback = registry.CanDrop(drop);
    ASSERT_TRUE(feedback.Allowed) << feedback.Reason;
    registry.PerformDrop(drop);

    const std::filesystem::path file = m_Folder / "Sphere.prefab";
    ASSERT_TRUE(std::filesystem::exists(file)) << "the drop writes the prefab in its folder, with no dialog";
    ASSERT_NE(world.GetComponent<Components::PrefabInstance>(sphere), nullptr);
    EXPECT_STREQ(NewestUndoStep(undo).GetName(), "Create Prefab Sphere");
    EXPECT_FALSE(registry.CanDrop(drop).Allowed) << "an instance is part of a prefab already";

    const UI::Interaction::DropRequest secondRequest = HierarchyDrag({Editor::EncodeHierarchyTreeId(second)});
    registry.PerformDrop({secondRequest, m_Folder, &editor});
    EXPECT_TRUE(std::filesystem::exists(m_Folder / "Sphere (1).prefab")) << "a name in use gets a number";
    ASSERT_NE(world.GetComponent<Components::PrefabInstance>(second), nullptr);

    undo.Undo();
    undo.Undo();
    EXPECT_FALSE(std::filesystem::exists(file));
    EXPECT_FALSE(std::filesystem::exists(m_Folder / "Sphere (1).prefab"));
    EXPECT_EQ(CountInstances(world), 0u);
    EXPECT_FALSE(undo.CanUndo());
}

// A drop of an entity with a field that names an entity outside it: the notice states what the
// instance and the file keep, and the drop returns the new file for the Assets panel to select.
TEST_F(PrefabPlaceTests, ADropCreateWithAnOutsideReferenceSaysWhatItKeepsAndReturnsTheNewFile)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    ECS::World world;
    const ECS::EntityHandle sun = CreateTagged(world, "Sun", "sun", {});
    const ECS::EntityHandle rig = CreateTagged(world, "Sky Rig", "sky_rig", {});
    Components::SkyEnvironment sky{};
    sky.SunLight = sun;
    world.AddComponentImmediate(rig, sky);
    ASSERT_EQ(Scene::CollectOutgoingReferences(world, rig).size(), 1u);
    std::filesystem::create_directories(m_Folder);
    Editor::UndoRedoService undo;
    EditorContext editor;
    editor.World = &world;
    editor.UndoRedo = &undo;
    Editor::TestStubs::LastSceneViewNotice().clear();

    const UI::Interaction::DropRequest request = HierarchyDrag({Editor::EncodeHierarchyTreeId(rig)});
    const std::vector<std::filesystem::path> written =
        Editor::AssetsFolderDropRegistry::Get().PerformDrop({request, m_Folder, &editor});

    const std::filesystem::path file = m_Folder / "Sky Rig.prefab";
    ASSERT_TRUE(std::filesystem::exists(file));
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "Created Sky Rig.prefab. 1 field points at an entity outside the prefab. This instance keeps the "
              "reference; the prefab file leaves the field empty.");
    EXPECT_EQ(written, std::vector<std::filesystem::path>{file});

    Editor::TestStubs::LastSceneViewNotice().clear();
    const ECS::EntityHandle crate = CreateTagged(world, "Crate", "crate", {});
    EXPECT_EQ(Editor::AssetsFolderDropRegistry::Get().PerformDrop(
                  {HierarchyDrag({Editor::EncodeHierarchyTreeId(crate)}), m_Folder, &editor}),
              std::vector<std::filesystem::path>{m_Folder / "Crate.prefab"});
    EXPECT_TRUE(Editor::TestStubs::LastSceneViewNotice().empty()) << "no outside reference, no notice";
    EXPECT_TRUE(Editor::AssetsFolderDropRegistry::Get()
                    .PerformDrop({HierarchyDrag({Editor::EncodeHierarchyTreeId(crate)}), m_Folder, &editor})
                    .empty())
        << "a refused drop writes no file";
}

// The menu command runs inside an event dispatch, where an attach to the window root invalidates the
// dispatch's iterators. The dialog attaches and opens at the next safe point.
namespace
{

// The plugin that RegisterPrefabEditor registers, or null.
Editor::IEditorPlugin* FindPrefabPlugin()
{
    for (Editor::IEditorPlugin* plugin : Editor::EditorPluginRegistry::Get().GetPlugins())
    {
        if (std::string_view(plugin->GetDescriptor().Id) == "prefabs")
            return plugin;
    }
    return nullptr;
}

// The command of the Create Prefab entry that the plugin's menu shows for `entity`.
uint32_t CreatePrefabCommandOf(Editor::IEditorPlugin& prefabs, ECS::World& world, ECS::EntityHandle entity)
{
    ContextMenuBuilder builder;
    prefabs.BuildHierarchyContextMenu(builder, {&world, entity, true, nullptr});
    EditorTesting::RecordingContextMenu menu;
    builder.Build(&menu);
    return menu.CommandOf("Create Prefab\xe2\x80\xa6");
}

} // namespace

// A person opens the dialog for a crate by the row of the Hierarchy's menu, and another scene opens before Create.
TEST_F(PrefabPlaceTests, TheCreatePrefabDialogMakesNothingFromTheObjectsOfAnotherScene)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    Editor::IEditorPlugin* prefabs = FindPrefabPlugin();
    ASSERT_NE(prefabs, nullptr);
    UIManager ui{nullptr};
    ui.SetRoot(std::make_unique<UIElement>());
    std::filesystem::create_directories(m_Folder);
    EditorContext editor{};
    editor.AssetsPanelFolder = [this] { return m_Folder; };
    Editor::EntityEditWindows windows;
    Editor::UndoRedoService undo;
    ECS::World world;
    // The dialog that the menu row of `crate` opens.
    const auto open = [&](ECS::EntityHandle crate)
    {
        world.AddComponentImmediate(crate, Components::MakeName("Crate"));
        Editor::HierarchyCommandContext command;
        command.World = &world;
        command.TargetEntity = crate;
        command.HasTargetEntity = true;
        command.EditorCtx = &editor;
        command.Undo = &undo;
        command.DialogHost = ui.GetRootElement();
        command.EditWindows = windows.ScopeFor(&world, crate);
        EXPECT_TRUE(prefabs->HandleHierarchyCommand(CreatePrefabCommandOf(*prefabs, world, crate), command));
        ui.DrainDeferredActionsOnce();
        auto* dialog = dynamic_cast<Editor::CreatePrefabDialog*>(
            ui.GetRootElement()->FindById(HashStringId(Editor::CreatePrefabDialog::kElementId)));
        EXPECT_TRUE(dialog && dialog->IsOpen());
        return dialog;
    };

    const ECS::EntityHandle crate = world.CreateEntity();
    Editor::CreatePrefabDialog* dialog = open(crate);
    ASSERT_NE(dialog, nullptr);
    undo.Clear();
    world.Clear();
    const ECS::EntityHandle lamp = world.CreateEntity();
    ASSERT_EQ(lamp, crate) << "control: the other scene gives the handle to its own object";
    DialogPart<Button>(*dialog, "create-prefab-create"_sid).TriggerClick();
    EXPECT_FALSE(std::filesystem::exists(m_Folder / "Crate.prefab")) << "a prefab named Crate holds the lamp";
    EXPECT_FALSE(world.HasComponent<Components::PrefabInstance>(lamp)) << "the lamp became an instance";
    EXPECT_FALSE(undo.CanUndo());
    EXPECT_FALSE(dialog->IsOpen());

    // Without a click the dialog closes at the next update, also when its object is deleted.
    ASSERT_EQ(open(lamp), dialog);
    world.DestroyEntityImmediate(lamp);
    windows.Update(/*isInPlay*/ false);
    EXPECT_FALSE(dialog->IsOpen());

    // The dialog is one for the window. An earlier object that goes leaves the dialog of the later one.
    const ECS::EntityHandle first = world.CreateEntity();
    const ECS::EntityHandle second = world.CreateEntity();
    (void)open(first);
    (void)open(second);
    world.DestroyEntityImmediate(first);
    windows.Update(/*isInPlay*/ false);
    EXPECT_TRUE(dialog->IsOpen());
    DialogPart<Button>(*dialog, "create-prefab-create"_sid).TriggerClick();
    EXPECT_TRUE(std::filesystem::exists(m_Folder / "Crate.prefab")) << "control: Create makes the prefab";
    EXPECT_TRUE(world.HasComponent<Components::PrefabInstance>(second));
}

// The menu's Create Prefab opens the dialog at the next safe point, with the name of the entity and
// each field that points outside it in the Inspector's words.
TEST_F(PrefabPlaceTests, CreatePrefabFromTheMenuOpensTheDialogAtTheNextSafePoint)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    // First local: destroyed last, after the UIManager released its buffers.
    SharedDeviceReleaseRetirement releaseRetirement;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    ECS::World world;
    const ECS::EntityHandle crate = CreateTagged(world, "Crate", "crate", {});
    Components::SkyEnvironment sky{};
    sky.SunLight = CreateTagged(world, "Sun", "sun", {});
    world.AddComponentImmediate(crate, sky);
    EditorContext editor;
    editor.World = &world;
    UIManager ui(device);
    auto ownedRoot = std::make_unique<UIElement>();
    ownedRoot->AddChild(std::make_unique<UIElement>());
    UIElement& view = *ownedRoot->GetChildren().front();
    ui.SetRoot(std::move(ownedRoot));
    UIElement& root = *ui.GetRootElement();

    Editor::IEditorPlugin* prefabs = FindPrefabPlugin();
    ASSERT_NE(prefabs, nullptr);
    const uint32_t command = CreatePrefabCommandOf(*prefabs, world, crate);
    ASSERT_NE(command, 0u);
    Editor::HierarchyCommandContext context;
    context.World = &world;
    context.TargetEntity = crate;
    context.HasTargetEntity = true;
    context.EditorCtx = &editor;
    context.DialogHost = &view;

    UIElement::SetInEventDispatch(true);
    EXPECT_TRUE(prefabs->HandleHierarchyCommand(command, context));
    const bool attachedInDispatch = root.FindById(HashStringId(Editor::CreatePrefabDialog::kElementId)) != nullptr;
    UIElement::SetInEventDispatch(false);
    EXPECT_FALSE(attachedInDispatch) << "the command does not attach the dialog inside the dispatch";

    ui.DrainDeferredActionsOnce();
    auto* dialog =
        dynamic_cast<Editor::CreatePrefabDialog*>(root.FindById(HashStringId(Editor::CreatePrefabDialog::kElementId)));
    ASSERT_NE(dialog, nullptr) << "the dialog attaches at the next safe point";
    EXPECT_TRUE(dialog->IsOpen());
    EXPECT_EQ(DialogPart<TextField>(*dialog, "create-prefab-name"_sid).GetValue(), "Crate");
    const std::string references = DialogPart<Label>(*dialog, "create-prefab-references"_sid).GetText();
    EXPECT_NE(references.find("Crate's Sun Light points at Sun"), std::string::npos) << references;
}

// Create Prefab with nothing selected, as Ctrl+Shift+P runs it on an empty selection, shows the fix and
// opens no dialog.
TEST_F(PrefabPlaceTests, CreatePrefabWithNothingSelectedShowsTheFix)
{
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    ECS::World world;
    Editor::IEditorPlugin* prefabs = FindPrefabPlugin();
    ASSERT_NE(prefabs, nullptr);
    const uint32_t command = CreatePrefabCommandOf(*prefabs, world, CreateTagged(world, "Crate", "crate", {}));
    ASSERT_NE(command, 0u);
    UIElement host;
    Editor::HierarchyCommandContext context;
    context.World = &world;
    context.DialogHost = &host;

    Editor::TestStubs::LastSceneViewNotice().clear();
    EXPECT_TRUE(prefabs->HandleHierarchyCommand(command, context));
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), "Select an entity in the scene to create a prefab.");
    EXPECT_EQ(host.FindById(HashStringId(Editor::CreatePrefabDialog::kElementId)), nullptr);
}

// A Create of several roots that fails at one root undoes the prefabs made before it: no file, no
// instance and no undo step remain, and the dialog stays open and says so.
TEST_F(PrefabPlaceTests, ACreateOfSeveralRootsThatFailsAtOneRootLeavesNoPrefab)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    // First local: destroyed last, after the UIManager released its buffers.
    SharedDeviceReleaseRetirement releaseRetirement;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    ECS::World world;
    const ECS::EntityHandle crate = CreateTagged(world, "Crate", "crate", {});
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    std::filesystem::create_directories(m_Folder);
    Editor::UndoRedoService undo;
    EditorContext editor;
    editor.World = &world;
    editor.AssetsPanelFolder = [this]() { return m_Folder; };
    UIManager ui(device);
    ui.SetRoot(std::make_unique<UIElement>());
    UIElement& root = *ui.GetRootElement();
    Editor::IEditorPlugin* prefabs = FindPrefabPlugin();
    ASSERT_NE(prefabs, nullptr);
    Editor::HierarchyCommandContext context;
    context.World = &world;
    context.TargetEntity = crate;
    context.TargetEntities = {crate, barrel};
    context.HasTargetEntity = true;
    context.EditorCtx = &editor;
    context.Undo = &undo;
    context.DialogHost = &root;
    ASSERT_TRUE(prefabs->HandleHierarchyCommand(CreatePrefabCommandOf(*prefabs, world, crate), context));
    auto* dialog =
        dynamic_cast<Editor::CreatePrefabDialog*>(root.FindById(HashStringId(Editor::CreatePrefabDialog::kElementId)));
    ASSERT_NE(dialog, nullptr);

    WriteAsset("Barrel.prefab", kCratePrefab);
    DialogPart<Button>(*dialog, "create-prefab-create"_sid).TriggerClick();
    EXPECT_FALSE(std::filesystem::exists(m_Folder / "Crate.prefab")) << "the first prefab is undone";
    EXPECT_EQ(CountInstances(world), 0u);
    EXPECT_EQ(undo.GetUndoCount(), 0u);
    EXPECT_TRUE(dialog->IsOpen());
    EXPECT_NE(DialogPart<Label>(*dialog, "create-prefab-message"_sid).GetText().find("No prefab was created."),
              std::string::npos);
}

// A Replace from the dialog gets no memory after its write: the dialog stays with the cause, the old prefab is back and
// the undo history has no step for it. That is so too when no memory comes back for the text of the dialog.
TEST_F(PrefabPlaceTests, AReplaceFromTheDialogThatGetsNoMemoryLeavesTheOldPrefabAndNoStep)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    // First local: destroyed last, after the UIManager released its buffers.
    SharedDeviceReleaseRetirement releaseRetirement;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle crate = CreateTagged(world, "Crate", "crate", {});
    world.AddComponentImmediate(crate, PrefabReadHookProbe{});
    Editor::UndoRedoService undo;
    EditorContext editor;
    editor.World = &world;
    editor.AssetsPanelFolder = [this]() { return m_Folder; };
    UIManager ui(device);
    ui.SetRoot(std::make_unique<UIElement>());
    UIElement& root = *ui.GetRootElement();
    Editor::IEditorPlugin* prefabs = FindPrefabPlugin();
    ASSERT_NE(prefabs, nullptr);
    Editor::HierarchyCommandContext context;
    context.World = &world;
    context.TargetEntity = crate;
    context.HasTargetEntity = true;
    context.EditorCtx = &editor;
    context.Undo = &undo;
    context.DialogHost = &root;
    ASSERT_TRUE(prefabs->HandleHierarchyCommand(CreatePrefabCommandOf(*prefabs, world, crate), context));
    auto* dialog =
        dynamic_cast<Editor::CreatePrefabDialog*>(root.FindById(HashStringId(Editor::CreatePrefabDialog::kElementId)));
    ASSERT_NE(dialog, nullptr);
    auto& create = DialogPart<Button>(*dialog, "create-prefab-create"_sid);
    create.TriggerClick();
    ASSERT_EQ(create.GetText(), "Replace");

    std::optional<Memory::Testing::ScopedAllocationFault> fault;
    for (const bool comesBack : {true, false})
    {
        SCOPED_TRACE(comesBack ? "one allocation fails" : "no memory comes back");
        {
            const ScopedPrefabReadHook hook(
                [&fault, comesBack]
                {
                    if (comesBack)
                        throw std::bad_alloc();
                    if (!fault)
                        fault.emplace(0, 1u, Memory::Testing::FaultRepeat::Every);
                });
            try
            {
                create.TriggerClick();
            }
            catch (const std::bad_alloc&)
            {
                EXPECT_FALSE(comesBack);
            }
            EXPECT_NE(fault.has_value(), comesBack);
            fault.reset();
        }
        EXPECT_TRUE(dialog->IsOpen());
        EXPECT_EQ(ReadFileText(file), kCratePrefab);
        EXPECT_EQ(CountFiles(m_Folder), 1);
        EXPECT_EQ(CountInstances(world), 0u);
        EXPECT_EQ(undo.GetUndoCount(), 0u);
        if (comesBack)
        {
            const std::string text = DialogPart<Label>(*dialog, "create-prefab-message"_sid).GetText();
            EXPECT_NE(text.find("not enough memory"), std::string::npos) << text;
        }
    }
}

// The second of two roots cannot become a prefab, and the system does not delete the file of the first, because another
// program holds it. The dialog names the file that stays, and an undo step deletes it later.
TEST_F(PrefabPlaceTests, ACreateOfSeveralRootsNamesThePrefabThatItCannotTakeBack)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    // First local: destroyed last, after the UIManager released its buffers.
    SharedDeviceReleaseRetirement releaseRetirement;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    ECS::World world;
    const ECS::EntityHandle crate = CreateTagged(world, "Crate", "crate", {});
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    world.AddComponentImmediate(barrel, PrefabReadHookProbe{});
    std::filesystem::create_directories(m_Folder);
    Editor::UndoRedoService undo;
    EditorContext editor;
    editor.World = &world;
    editor.AssetsPanelFolder = [this]() { return m_Folder; };
    UIManager ui(device);
    ui.SetRoot(std::make_unique<UIElement>());
    UIElement& root = *ui.GetRootElement();
    Editor::IEditorPlugin* prefabs = FindPrefabPlugin();
    ASSERT_NE(prefabs, nullptr);
    Editor::HierarchyCommandContext context;
    context.World = &world;
    context.TargetEntity = crate;
    context.TargetEntities = {crate, barrel};
    context.HasTargetEntity = true;
    context.EditorCtx = &editor;
    context.Undo = &undo;
    context.DialogHost = &root;
    ASSERT_TRUE(prefabs->HandleHierarchyCommand(CreatePrefabCommandOf(*prefabs, world, crate), context));
    auto* dialog =
        dynamic_cast<Editor::CreatePrefabDialog*>(root.FindById(HashStringId(Editor::CreatePrefabDialog::kElementId)));
    ASSERT_NE(dialog, nullptr);
    const std::filesystem::path file = m_Folder / "Crate.prefab";
    {
        std::optional<ScopedNewFilesDenied> denied;
        std::ifstream held;
        const ScopedPrefabReadHook hook(
            [this, &file, &denied, &held]
            {
                denied.emplace(m_Folder);
                held.open(file, std::ios::binary);
                throw std::bad_alloc();
            });
        DialogPart<Button>(*dialog, "create-prefab-create"_sid).TriggerClick();
        ASSERT_TRUE(denied && denied->IsDenied() && held.is_open());
    }
    ASSERT_TRUE(std::filesystem::exists(file));
    const std::string text = DialogPart<Label>(*dialog, "create-prefab-message"_sid).GetText();
    EXPECT_EQ(text.find("No prefab was created."), std::string::npos) << text;
    EXPECT_NE(text.find("did not take their files back: Crate.prefab."), std::string::npos) << text;
    ASSERT_EQ(undo.GetUndoCount(), 1u);
    undo.Undo();
    EXPECT_FALSE(std::filesystem::exists(file));
    EXPECT_EQ(CountInstances(world), 0u);
}

namespace
{

// The prefab marker a decorated Hierarchy row shows, or empty when it shows none.
std::string PrefabMarkerState(const UIElement& row)
{
    if (row.HasClass("hierarchy-prefab-overridden"))
        return "overridden";
    if (row.HasClass("hierarchy-prefab-added"))
        return "added";
    return {};
}

void DecorateRow(ECS::World& world, ECS::EntityHandle entity, UIElement& row)
{
    Editor::HierarchyRowParts parts{row, nullptr};
    Editor::ApplyHierarchyRowDecorations(world, entity, parts);
}

// The first entity whose parent is `parent`, or an invalid handle when it has no child.
ECS::EntityHandle FindChild(ECS::World& world, ECS::EntityHandle parent)
{
    ECS::EntityHandle child;
    world.Query<ECS::Read<Components::Parent>>().Each(
        [&child, parent](ECS::EntityHandle entity, const Components::Parent& link)
        {
            if (link.Entity == parent && !child.IsValid())
                child = entity;
        });
    return child;
}

} // namespace

// The Hierarchy rows of an instance: an entity that differs from the prefab shows the dot, an entity
// added on the instance shows the plus and no member tone, and an unchanged entity shows neither.
TEST_F(PrefabPlaceTests, TheRowsOfAnInstanceMarkAnOverrideAndAnAddedEntity)
{
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path crate = WriteAsset("Props/Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, crate, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    ECS::EntityHandle lid;
    world.Query<ECS::Read<Components::Parent>>().Each(
        [&lid, root](ECS::EntityHandle entity, const Components::Parent& parent)
        {
            if (parent.Entity == root)
                lid = entity;
        });
    ASSERT_TRUE(lid.IsValid());
    UIElement rootRow;
    UIElement lidRow;
    DecorateRow(world, root, rootRow);
    DecorateRow(world, lid, lidRow);
    EXPECT_EQ(PrefabMarkerState(rootRow), "");
    EXPECT_EQ(PrefabMarkerState(lidRow), "") << "a placed instance has no overrides";
    EXPECT_TRUE(lidRow.HasClass("hierarchy-prefab-member"));

    Components::Name* lidName = world.GetComponentForWrite<Components::Name>(lid);
    ASSERT_NE(lidName, nullptr);
    *lidName = Components::Name{};
    std::string_view("Grip").copy(lidName->value, sizeof(lidName->value) - 1);
    const ECS::EntityHandle sign = world.CreateEntity();
    world.AddComponentImmediate(sign, Components::Parent{lid});
    const ECS::EntityHandle signPost = world.CreateEntity();
    world.AddComponentImmediate(signPost, Components::Parent{sign});
    Notifications().NotifyComponentCommit<Components::Name>(&world, lid);
    Editor::NotifyWorldStructure(&Notifications(), &world);
    UIElement signRow;
    UIElement signPostRow;
    DecorateRow(world, root, rootRow);
    DecorateRow(world, lid, lidRow);
    DecorateRow(world, sign, signRow);
    DecorateRow(world, signPost, signPostRow);

    EXPECT_EQ(PrefabMarkerState(rootRow), "");
    EXPECT_EQ(PrefabMarkerState(lidRow), "overridden");
    EXPECT_EQ(lidRow.GetTooltip(), "This entity has overrides.");
    EXPECT_TRUE(lidRow.HasClass("hierarchy-prefab-member"));
    EXPECT_EQ(PrefabMarkerState(signRow), "added");
    EXPECT_FALSE(signRow.HasClass("hierarchy-prefab-member")) << "an added entity is not part of the prefab";
    EXPECT_EQ(PrefabMarkerState(signPostRow), "") << "the plus marks the added entity only";
    EXPECT_FALSE(signPostRow.HasClass("hierarchy-prefab-member"));
}

// The root of a nested instance is also a member of the outer instance: its row has the root class
// for its glyph and the member class for the badge.
TEST_F(PrefabPlaceTests, ANestedInstanceRootRowIsAlsoAMemberOfTheOuterInstance)
{
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    WriteAsset("Props/Wheel.prefab", "[prefab version=1]\n"
                                     "[entity id=\"root\"]\n"
                                     "[entity id=\"hub\" parent=\"root\"]\n");
    const std::string wheelPath = m_Folder.filename().generic_string() + "/Props/Wheel.prefab";
    const std::string cartText = "[prefab version=1]\n"
                                 "[resource id=\"wheel\" path=\"" +
                                 wheelPath +
                                 "\"]\n"
                                 "[entity id=\"root\"]\n"
                                 "[prefab id=\"wheel\" source=\"wheel\" parent=\"root\"]\n";
    const std::filesystem::path cart = WriteAsset("Props/Cart.prefab", cartText);
    ECS::World world;
    const ECS::EntityHandle cartRoot = PlaceAt(world, cart, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(cartRoot.IsValid());
    const ECS::EntityHandle wheel = FindChild(world, cartRoot);
    ASSERT_TRUE(wheel.IsValid());
    ASSERT_TRUE(world.HasComponent<Components::PrefabInstance>(wheel));
    const ECS::EntityHandle hub = FindChild(world, wheel);
    ASSERT_TRUE(hub.IsValid());
    UIElement cartRow;
    UIElement wheelRow;
    UIElement hubRow;
    DecorateRow(world, cartRoot, cartRow);
    DecorateRow(world, wheel, wheelRow);
    DecorateRow(world, hub, hubRow);

    EXPECT_TRUE(cartRow.HasClass("hierarchy-prefab-root"));
    EXPECT_FALSE(cartRow.HasClass("hierarchy-prefab-member")) << "the outermost root is in no other instance";
    EXPECT_TRUE(wheelRow.HasClass("hierarchy-prefab-root"));
    EXPECT_TRUE(wheelRow.HasClass("hierarchy-prefab-member"));
    EXPECT_TRUE(hubRow.HasClass("hierarchy-prefab-member"));
    EXPECT_FALSE(hubRow.HasClass("hierarchy-prefab-root"));
}

// A root whose prefab the project does not have shows red, and its tooltip names the prefab and the fix.
TEST_F(PrefabPlaceTests, AMissingPrefabRowNamesThePrefabAndTheFixInItsTooltip)
{
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    ECS::World world;
    const GUID source = GUID::Generate();
    const ECS::EntityHandle root = world.CreateEntity();
    world.AddComponentImmediate(root, Components::PrefabInstance{source});
    UIElement row;
    row.AddChild(std::make_unique<UIElement>());
    UIElement& title = *row.GetChildren().front();
    Editor::HierarchyRowParts parts{row, &title};

    Editor::ApplyHierarchyRowDecorations(world, root, parts);

    EXPECT_TRUE(row.HasClass("hierarchy-prefab-missing"));
    EXPECT_EQ(title.GetTooltip(),
              "Prefab file missing: " + source.ToString() +
                  ". Restore it or delete this entity. While it is missing, the scene cannot be saved.");
}

// An instance keeps its description while the editor reports no change to it: a structural change
// elsewhere in the world describes nothing again, and a committed change to a member does.
TEST_F(PrefabPlaceTests, TheRowsDescribeAnInstanceAgainOnlyWhenTheEditorReportsAChangeToIt)
{
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path crate = WriteAsset("Props/Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, crate, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    ECS::EntityHandle lid;
    world.Query<ECS::Read<Components::Parent>>().Each(
        [&lid, root](ECS::EntityHandle entity, const Components::Parent& parent)
        {
            if (parent.Entity == root)
                lid = entity;
        });
    ASSERT_TRUE(lid.IsValid());
    UIElement lidRow;
    DecorateRow(world, lid, lidRow);
    ASSERT_EQ(PrefabMarkerState(lidRow), "");

    // The rename is the same write a script makes: the editor does not report it.
    Components::Name* lidName = world.GetComponentForWrite<Components::Name>(lid);
    ASSERT_NE(lidName, nullptr);
    std::string_view("Grip").copy(lidName->value, sizeof(lidName->value) - 1);
    CreateTagged(world, "Gate", "gate", {});
    DecorateRow(world, lid, lidRow);
    EXPECT_EQ(PrefabMarkerState(lidRow), "") << "a refresh with no reported change describes nothing again";

    Notifications().NotifyComponentCommit<Components::Name>(&world, lid);
    DecorateRow(world, lid, lidRow);
    EXPECT_EQ(PrefabMarkerState(lidRow), "overridden");
}

namespace
{

// The command of the Hierarchy menu's entry titled `title` on `entity`; 0 when there is none.
uint32_t HierarchyMenuCommand(ECS::World& world, ECS::EntityHandle entity, const std::string& title)
{
    ContextMenuBuilder builder;
    Editor::EditorPluginRegistry::Get().BuildHierarchyContextMenu(builder, {&world, entity, true, nullptr});
    EditorTesting::RecordingContextMenu menu;
    builder.Build(&menu);
    return menu.CommandOf(title);
}

// The first child of `parent`, or the invalid handle.
ECS::EntityHandle FirstChildOf(ECS::World& world, ECS::EntityHandle parent)
{
    const std::vector<ECS::EntityHandle> children = Components::ChildrenOf(world, parent);
    return children.empty() ? ECS::EntityHandle{} : children.front();
}

// The context of a Hierarchy command on `entity` in `world` with `undo`.
Editor::HierarchyCommandContext CommandContext(ECS::World& world, ECS::EntityHandle entity,
                                               Editor::UndoRedoService& undo)
{
    Editor::HierarchyCommandContext context;
    context.World = &world;
    context.TargetEntity = entity;
    context.HasTargetEntity = true;
    context.TargetEntities = {entity};
    context.Undo = &undo;
    return context;
}

} // namespace

// Design 4.8: Unpack from the Hierarchy menu makes the instance plain entities in one undo step named
// for it; the undo gives the instance back and the redo unpacks again.
TEST_F(PrefabPlaceTests, UnpackFromTheMenuIsOneUndoStepAndTheRedoUnpacksAgain)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle crate = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(crate.IsValid());
    Components::Name name{};
    std::string_view("Crate").copy(name.value, sizeof(name.value) - 1);
    world.AddComponentImmediate(crate, name);
    const std::string lidTag = TagOf(world, FirstChildOf(world, crate));
    Editor::UndoRedoService undo;

    const uint32_t unpack = HierarchyMenuCommand(world, crate, "Unpack");
    ASSERT_NE(unpack, 0u);
    EXPECT_TRUE(Editor::EditorPluginRegistry::Get().HandleHierarchyCommand(unpack, CommandContext(world, crate, undo)));
    EXPECT_EQ(CountInstances(world), 0u);
    EXPECT_STREQ(NewestUndoStep(undo).GetName(), "Unpack Crate");
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_NE(TagOf(world, FirstChildOf(world, crate)), lidTag);

    undo.Undo();
    EXPECT_EQ(CountInstances(world), 1u);
    EXPECT_EQ(TagOf(world, FirstChildOf(world, crate)), lidTag);
    undo.Redo();
    EXPECT_EQ(CountInstances(world), 0u);

    const uint32_t completely = HierarchyMenuCommand(world, crate, "Unpack Completely");
    ASSERT_NE(completely, 0u);
    undo.Undo();
    EXPECT_TRUE(Editor::EditorPluginRegistry::Get().HandleHierarchyCommand(completely, CommandContext(world, crate, undo)));
    EXPECT_STREQ(NewestUndoStep(undo).GetName(), "Unpack Completely Crate");
    EXPECT_EQ(CountInstances(world), 0u);
}

// Design 4.3: Select <Prefab> on an entity of an instance selects the prefab file in the Assets panel.
TEST_F(PrefabPlaceTests, SelectAssetShowsThePrefabFileOfTheInstanceInTheAssetsPanel)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle crate = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    const ECS::EntityHandle lid = FirstChildOf(world, crate);
    ASSERT_TRUE(lid.IsValid());
    Editor::UndoRedoService undo;

    const uint32_t select = HierarchyMenuCommand(world, lid, "Select Crate");
    ASSERT_NE(select, 0u);
    std::vector<std::filesystem::path> pinged;
    Editor::HierarchyCommandContext context = CommandContext(world, lid, undo);
    context.PingAsset = [&pinged](const std::filesystem::path& path) { pinged.push_back(path); };
    EXPECT_TRUE(Editor::EditorPluginRegistry::Get().HandleHierarchyCommand(select, context));
    ASSERT_EQ(pinged.size(), 1u);
    EXPECT_TRUE(std::filesystem::equivalent(pinged.front(), file)) << pinged.front().string();
    EXPECT_FALSE(undo.CanUndo()) << "a selection in the Assets panel is no scene edit";
}

// Design 4.3: Duplicate copies an instance with its overrides; the copy is an instance of the same
// prefab with identities of its own, and the duplicate is one undo step.
TEST_F(PrefabPlaceTests, ADuplicateOfAnInstanceIsAnInstanceWithItsOverridesInOneUndoStep)
{
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle crate = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    const ECS::EntityHandle lid = FirstChildOf(world, crate);
    Components::Name renamed{};
    std::string_view("Top").copy(renamed.value, sizeof(renamed.value) - 1);
    world.AddComponentImmediate(lid, renamed);

    const Editor::EntityDuplicateResult duplicate = Editor::DuplicateEntitySubtreeRoots(world, {crate});
    ASSERT_EQ(duplicate.NewRoots.size(), 1u);
    const ECS::EntityHandle copy = duplicate.NewRoots.front();
    const ECS::EntityHandle copyLid = FirstChildOf(world, copy);
    ASSERT_TRUE(copyLid.IsValid());
    EXPECT_EQ(CountInstances(world), 2u);
    EXPECT_NE(TagOf(world, copy), TagOf(world, crate));
    EXPECT_EQ(TagOf(world, copyLid), TagOf(world, copy) + ".lid");
    Components::ParentRelationIndex parentIndex;
    std::vector<Scene::PrefabInstanceEntity> described;
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, copy, parentIndex, described));
    ASSERT_EQ(described.size(), 2u);
    EXPECT_TRUE(described[1].HasOverrides()) << "the copy keeps the renamed lid";
    EXPECT_FALSE(described[1].AddedOnInstance);

    Editor::UndoRedoService undo;
    std::vector<ECS::EntityHandle> clones{copy, copyLid};
    undo.CommitAlreadyApplied(std::make_unique<Editor::DuplicateEntitiesCommand>(
        "Duplicate", Editor::NewEntitiesKind::Duplicated, &world, nullptr, clones, nullptr, nullptr));
    undo.Undo();
    EXPECT_EQ(CountInstances(world), 1u);
    undo.Redo();
    EXPECT_EQ(CountInstances(world), 2u);
    EXPECT_EQ(TagOf(world, copyLid), TagOf(world, copy) + ".lid") << "the redo gives the copy its identities";
}

// A name equal to the prefab's is an override while the entity holds a record for it. The copy holds the record too.
TEST_F(PrefabPlaceTests, ADuplicateOfAnInstanceKeepsAnOverrideThatIsEqualToThePrefab)
{
    ECS::World world;
    const ECS::EntityHandle crate = PlaceAt(world, WriteAsset("Crate.prefab", kCratePrefab), 0.0f, 0.0f, 0.0f);
    const std::vector<Scene::PrefabOverrideTarget> name{
        {FirstChildOf(world, crate), {Scene::PrefabOverrideKind::Field, "Name", "value"}}};
    ASSERT_EQ(Scene::RecordPrefabOverrides(world, name).size(), 1u);

    const Editor::EntityDuplicateResult duplicate = Editor::DuplicateEntitySubtreeRoots(world, {crate});
    ASSERT_EQ(duplicate.NewRoots.size(), 1u);
    Components::ParentRelationIndex parentIndex;
    std::vector<Scene::PrefabInstanceEntity> described;
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, duplicate.NewRoots.front(), parentIndex, described));
    ASSERT_EQ(described.size(), 2u);
    EXPECT_EQ(described[1].Overrides, (std::vector<Scene::PrefabOverride>{name.front().Override}));
}

// Design 4.2.4: a drag of several roots onto an Assets folder makes one prefab per root, named for each,
// with a number on a name in use, in one undo step; a child dragged with its parent is part of the parent's.
TEST_F(PrefabPlaceTests, SeveralRootsDroppedOnAFolderBecomeOnePrefabEachInOneUndoStep)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    ECS::World world;
    const ECS::EntityHandle crate = CreateTagged(world, "Crate", "crate", {});
    const ECS::EntityHandle lid = CreateTagged(world, "Lid", "lid", crate);
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    const ECS::EntityHandle second = CreateTagged(world, "Crate", "crate_2", {});
    std::filesystem::create_directories(m_Folder);
    Editor::UndoRedoService undo;
    EditorContext editor;
    editor.World = &world;
    editor.UndoRedo = &undo;
    const auto& registry = Editor::AssetsFolderDropRegistry::Get();

    const UI::Interaction::DropRequest request = HierarchyDrag(
        {Editor::EncodeHierarchyTreeId(crate), Editor::EncodeHierarchyTreeId(lid),
         Editor::EncodeHierarchyTreeId(barrel), Editor::EncodeHierarchyTreeId(second)});
    const Editor::AssetsFolderDrop drop{request, m_Folder, &editor};
    const UI::Interaction::DropFeedback feedback = registry.CanDrop(drop);
    ASSERT_TRUE(feedback.Allowed) << feedback.Reason;
    registry.PerformDrop(drop);

    EXPECT_TRUE(std::filesystem::exists(m_Folder / "Crate.prefab"));
    EXPECT_TRUE(std::filesystem::exists(m_Folder / "Barrel.prefab"));
    EXPECT_TRUE(std::filesystem::exists(m_Folder / "Crate (1).prefab")) << "a name in use gets a number";
    EXPECT_EQ(CountInstances(world), 3u) << "the lid is part of the crate's prefab";
    EXPECT_EQ(world.GetComponent<Components::PrefabInstance>(lid), nullptr);
    EXPECT_STREQ(NewestUndoStep(undo).GetName(), "Create 3 Prefabs");
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_FALSE(registry.CanDrop(drop).Allowed) << "an instance is part of a prefab already";

    undo.Undo();
    EXPECT_EQ(CountInstances(world), 0u);
    EXPECT_FALSE(std::filesystem::exists(m_Folder / "Crate.prefab"));
    EXPECT_FALSE(std::filesystem::exists(m_Folder / "Crate (1).prefab"));
}

// Design 4.2.4: the dialog for several roots lists the file each root makes, numbered when a name is in
// use, and Create hands every file to the handler.
TEST_F(PrefabPlaceTests, TheCreatePrefabDialogForSeveralRootsListsTheirFilesAndCreatesEach)
{
    UIRegistration::RegisterBuiltInControls();
    WriteAsset("Barrel.prefab", kCratePrefab);
    Editor::CreatePrefabDialog dialog;
    std::vector<std::filesystem::path> created;
    dialog.Open(DialogRequest({"Crate", "Crate", "Barrel"}, 5, {}, m_Folder),
                [&created](const std::vector<std::filesystem::path>& files, bool replace, std::string&)
                {
                    EXPECT_FALSE(replace);
                    created = files;
                    return true;
                },
                {});
    EXPECT_TRUE(DialogPart<UIElement>(dialog, "create-prefab-name-row"_sid).HasClass("hidden"));
    EXPECT_FALSE(DialogPart<UIElement>(dialog, "create-prefab-files-row"_sid).HasClass("hidden"));
    EXPECT_EQ(DialogPart<Label>(dialog, "create-prefab-files"_sid).GetText(),
              "Crate.prefab, Crate (1).prefab, Barrel (1).prefab");
    EXPECT_EQ(DialogPart<Label>(dialog, "create-prefab-count"_sid).GetText(),
              "Each root becomes one prefab: 3 prefabs, 5 entities.");

    DialogPart<Button>(dialog, "create-prefab-create"_sid).TriggerClick();
    ASSERT_EQ(created.size(), 3u);
    EXPECT_EQ(created[1], (m_Folder / "Crate (1).prefab").lexically_normal());
    EXPECT_EQ(created[2], (m_Folder / "Barrel (1).prefab").lexically_normal());
    EXPECT_FALSE(dialog.IsOpen());
}

namespace
{

// Keeps the prefab handler a feature registers; serves no thumbnails.
class RecordingThumbnailProvider final : public IThumbnailProvider
{
  public:
    void SetAssetsRoot(const std::filesystem::path& /*root*/) override {}

    std::string GetOrRequest(const std::filesystem::path& /*assetPath*/, int /*desiredSize*/,
                             std::function<void(const std::string& relPath)> /*onReady*/,
                             bool /*staticModelListThumbnail*/) override
    {
        return {};
    }

    void RegisterHandler(AssetType type, std::unique_ptr<AssetThumbnailHandler> handler) override
    {
        if (type == AssetType::Prefab)
            PrefabHandler = std::move(handler);
    }

    std::unique_ptr<AssetThumbnailHandler> PrefabHandler;
};

} // namespace

// The Assets panel gets the tile of a .prefab file from the handler the prefab editor registers.
TEST(PrefabAssetTileTests, ThePrefabEditorRegistersThePrefabGlyphAsTheTile)
{
    RecordingThumbnailProvider thumbnails;
    Editor::RegisterPrefabEditor(Notifications(), nullptr, &thumbnails, {}, {});
    ASSERT_NE(thumbnails.PrefabHandler, nullptr);
    EXPECT_EQ(thumbnails.PrefabHandler->GetOrRequest("Props/Crate.prefab", 128, nullptr),
              Editor::PrefabThumbnailHandler::kGlyphPath);
}

namespace
{

// Gives `entity` the name `name`, with no change notice.
void SetName(ECS::World& world, ECS::EntityHandle entity, std::string_view name)
{
    Components::Name* component = world.GetComponentForWrite<Components::Name>(entity);
    if (!component)
    {
        world.AddComponentImmediate(entity, Components::Name{});
        component = world.GetComponentForWrite<Components::Name>(entity);
    }
    *component = Components::Name{};
    name.copy(component->value, sizeof(component->value) - 1);
}

// The texts of the shown labels at and under `element`, joined with spaces, as a user reads them.
std::string ShownText(const UIElement& element)
{
    if (element.HasClass("hidden"))
        return {};
    if (const auto* label = dynamic_cast<const Label*>(&element))
        return label->GetText();
    std::string text;
    for (const auto& child : element.GetChildren())
    {
        const std::string part = ShownText(*child);
        if (part.empty())
            continue;
        text += text.empty() ? part : " " + part;
    }
    return text;
}

// The shown text of the element `id` of `bar`; a marker when the bar has no such element.
std::string BarText(UIElement& bar, std::string_view id)
{
    const UIElement* element = bar.FindById(HashStringId(id));
    return element ? ShownText(*element) : std::string("(no element)");
}

// The bar's first count line: the grey text when the line has no override, else the pill's text.
std::string EntityCountText(UIElement& bar)
{
    const std::string none = BarText(bar, "prefab-bar-count-none");
    return none.empty() ? BarText(bar, "prefab-bar-count") : none;
}

// The shown text of the element `id` in the prefab bar that the Inspector's banners add for `entity`; a
// marker when they add no single bar.
std::string PrefabBarText(ECS::World& world, ECS::EntityHandle entity, std::string_view id)
{
    UIElement content;
    InspectorContext context;
    context.Parent = &content;
    context.World = &world;
    context.Entity = entity;
    context.ChangeNotifications = &Notifications();
    for (const InspectorFn& banner : InspectorRegistry::Get().GetEntityBanners(EntityBannerPlacement::BeforeComponents))
        banner(context);
    const auto& children = content.GetChildren();
    if (children.size() != 1 || !dynamic_cast<const Editor::PrefabBar*>(children.front().get()))
        return "(no single bar)";
    return BarText(*children.front(), id);
}

} // namespace

// Design 4.4: the Inspector shows the prefab bar on every entity of an instance and on no other. The
// first line names the prefab and the instance; the second counts the instance's overrides.
TEST_F(PrefabPlaceTests, TheInspectorShowsThePrefabBarOnEveryEntityOfAnInstance)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    Components::Name* rootName = world.GetComponentForWrite<Components::Name>(root);
    ASSERT_NE(rootName, nullptr);
    *rootName = Components::Name{};
    std::string_view("Crate_01").copy(rootName->value, sizeof(rootName->value) - 1);
    const ECS::EntityHandle lid = FindChild(world, root);
    ASSERT_TRUE(lid.IsValid());
    const ECS::EntityHandle plain = world.CreateEntity();
    const ECS::EntityHandle missing = world.CreateEntity();
    world.AddComponentImmediate(missing, Components::PrefabInstance{GUID::Generate()});

    EXPECT_EQ(PrefabBarText(world, root, "prefab-bar-title"), "Instance of Crate");
    EXPECT_EQ(PrefabBarText(world, lid, "prefab-bar-title"), "Part of Crate in Crate_01");
    EXPECT_EQ(PrefabBarText(world, missing, "prefab-bar-title"), "Instance of a missing prefab");
    EXPECT_EQ(PrefabBarText(world, plain, "prefab-bar-title"), "(no single bar)");
    EXPECT_EQ(PrefabBarText(world, lid, "prefab-bar-count-none"), "No overrides") << "the root's name is placement";
    EXPECT_EQ(PrefabBarText(world, lid, "prefab-bar-instance-count"), "");

    Components::Name* lidName = world.GetComponentForWrite<Components::Name>(lid);
    ASSERT_NE(lidName, nullptr);
    *lidName = Components::Name{};
    std::string_view("Top").copy(lidName->value, sizeof(lidName->value) - 1);
    EXPECT_EQ(PrefabBarText(world, root, "prefab-bar-count"), "1 override");
}

// The bar reads the world again when a change to it is committed, and not at each step of a drag.
TEST_F(PrefabPlaceTests, ThePrefabBarCountsAnOverrideWhenItsChangeIsCommitted)
{
    UIRegistration::RegisterBuiltInControls();
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    ASSERT_TRUE(lid.IsValid());
    Editor::PrefabBar bar(world, lid, &Notifications(), nullptr, {}, {}, {}, {});
    const auto* count = dynamic_cast<const Button*>(bar.FindById("prefab-bar-count"_sid));
    ASSERT_NE(count, nullptr);
    EXPECT_EQ(EntityCountText(bar), "No overrides");

    Components::Name* lidName = world.GetComponentForWrite<Components::Name>(lid);
    ASSERT_NE(lidName, nullptr);
    *lidName = Components::Name{};
    std::string_view("Top").copy(lidName->value, sizeof(lidName->value) - 1);
    Notifications().NotifyComponentChange<Components::Name>(&world, lid,
                                                            Editor::EditorChangeNotifications::ChangeKind::Preview);
    EXPECT_EQ(EntityCountText(bar), "No overrides") << "a drag step reads nothing";
    Notifications().NotifyComponentCommit<Components::Name>(&world, lid);
    EXPECT_EQ(EntityCountText(bar), "1 override on Top") << "a member counts its own overrides";
}

namespace
{

// A prefab whose child carries a reflection probe, so the default rows show its fields.
constexpr std::string_view kProbePrefab = "[prefab version=1]\n"
                                          "[entity id=\"root\"]\n"
                                          "[entity id=\"lid\" parent=\"root\"]\n"
                                          "Name.value = \"Lid\"\n"
                                          "ReflectionProbe.Intensity = 1\n";

// True when `element` holds the override edge as a child.
bool HasOverrideMark(const UIElement& element)
{
    for (const auto& child : element.GetChildren())
        if (child->HasClass("inspector-override-mark"))
            return true;
    return false;
}

// Runs every override mark refresh an inspector registered: each bound row registers its own.
void RunMarkRefreshes(const std::vector<std::function<void()>>& refreshes)
{
    for (const std::function<void()>& refresh : refreshes)
        refresh();
}

// The default inspector's row whose label reads `labelText` under `parent`, or null.
const UIElement* FindFieldRow(const UIElement& parent, std::string_view labelText)
{
    for (const auto& child : parent.GetChildren())
    {
        if (child->HasClass("inspector-row"))
            for (const auto& cell : child->GetChildren())
                for (const auto& part : cell->GetChildren())
                    if (const auto* label = dynamic_cast<const Label*>(part.get()); label && label->GetText() == labelText)
                        return child.get();
        if (const UIElement* found = FindFieldRow(*child, labelText))
            return found;
    }
    return nullptr;
}

} // namespace

// Design 4.4: an overridden field's row carries the mark, and the other rows of the component do not.
TEST_F(PrefabPlaceTests, TheDefaultRowsMarkTheFieldsAnInstanceOverrides)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    auto* probe = world.GetComponentForWrite<Components::ReflectionProbe>(lid);
    ASSERT_NE(probe, nullptr);
    probe->Intensity = 2.0f;
    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, lid);

    const ECS::ComponentTypeId probeType = ECS::GetComponentTypeId<Components::ReflectionProbe>();
    const ComponentOverrides overrides = InspectorRegistry::Get().QueryComponentOverrides(world, lid, probeType);
    EXPECT_TRUE(overrides.Overridden);
    EXPECT_TRUE(overrides.Badge.empty()) << "the prefab has the probe";
    EXPECT_EQ(overrides.Fields, std::vector<std::string>{"Intensity"});

    UIElement parent{"div"};
    InspectorContext context;
    context.Parent = &parent;
    context.World = &world;
    context.Entity = lid;
    ASSERT_TRUE(RenderDefaultComponentInspector(context, probeType));
    const UIElement* intensity = FindFieldRow(parent, "Intensity");
    const UIElement* boxProjection = FindFieldRow(parent, "Box Projection");
    ASSERT_NE(intensity, nullptr);
    ASSERT_NE(boxProjection, nullptr);
    EXPECT_TRUE(HasOverrideMark(*intensity));
    EXPECT_FALSE(HasOverrideMark(*boxProjection));
}

namespace
{

// A prefab whose child carries a transform, a mesh renderer and a paving, so their inspectors show rows of the
// prefab's fields.
constexpr std::string_view kRendererPrefab = "[prefab version=1]\n"
                                             "[entity id=\"root\"]\n"
                                             "[entity id=\"lid\" parent=\"root\"]\n"
                                             "Name.value = \"Lid\"\n"
                                             "Transform.position = (0, 0, 0)\n"
                                             "MeshRenderer.receiveShadows = true\n"
                                             "SplinePaving.BorderWidth = 0.3\n";

constexpr const char* kOverriddenLabelClass = "inspector-label-overridden";

// The label under `parent` that reads `labelText`, or null.
Label* FindLabel(UIElement& parent, std::string_view labelText)
{
    for (const auto& child : parent.GetChildren())
    {
        if (auto* label = dynamic_cast<Label*>(child.get()); label && label->GetText() == labelText)
            return label;
        if (Label* found = FindLabel(*child, labelText))
            return found;
    }
    return nullptr;
}

// The row that holds `label`: the nearest ancestor that is an Inspector row of either kind.
UIElement* RowOfLabel(Label& label)
{
    for (UIElement* up = label.GetParent(); up; up = up->GetParent())
        if (up->HasClass("inspector-row") || up->HasClass("inspector-transform-trs-row"))
            return up;
    return nullptr;
}

// Runs the inspector registered for TComponent on `entity` into `parent`, as the Inspector panel does.
template <typename TComponent>
void ShowInspector(UIElement& parent, ECS::World& world, ECS::EntityHandle entity, Editor::UndoRedoService& undo)
{
    InspectorContext context;
    context.Parent = &parent;
    context.World = &world;
    context.Entity = entity;
    context.Undo = &undo;
    context.ChangeNotifications = &Notifications();
    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<TComponent>();
    ASSERT_NE(inspector, nullptr);
    (*inspector)(context);
}

} // namespace

// Design 4.4 on a custom inspector: the Transform's Local Position row of an instance that moved its child is
// bold and has the edge, and the row menu offers Apply and Revert before the row's own entries. Revert is one
// undo step that puts back the prefab's position.
TEST_F(PrefabPlaceTests, TheTransformRowOfAMovedChildIsMarkedAndItsMenuOffersApplyAndRevert)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    RegisterTransformInspector();
    const std::filesystem::path file = WriteAsset("Crate.prefab", kRendererPrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    auto* transform = world.GetComponentForWrite<Components::Transform>(lid);
    ASSERT_NE(transform, nullptr);
    *transform = Components::Transform::FromTRS(Mathematics::WorldPosition{0.0, 5.0, 0.0}, transform->GetRotation(),
                                                transform->GetScale());
    Notifications().NotifyComponentCommit<Components::Transform>(&world, lid);

    Editor::UndoRedoService undo;
    UIElement parent{"div"};
    ShowInspector<Components::Transform>(parent, world, lid, undo);
    Label* position = FindLabel(parent, "Local Position");
    Label* rotation = FindLabel(parent, "Local Rotation");
    ASSERT_NE(position, nullptr);
    ASSERT_NE(rotation, nullptr);
    UIElement* positionRow = RowOfLabel(*position);
    ASSERT_NE(positionRow, nullptr);
    EXPECT_TRUE(position->HasClass(kOverriddenLabelClass));
    EXPECT_TRUE(HasOverrideMark(*positionRow));
    EXPECT_FALSE(rotation->HasClass(kOverriddenLabelClass));

    const auto menu = EditorTesting::OpenRowContextMenu(*positionRow, *position);
    ASSERT_TRUE(menu.has_value()) << "a right-click on the row opened no menu";
    const std::vector<std::string> rows = EditorTesting::CapturedRows(*menu);
    ASSERT_GE(rows.size(), 4u);
    EXPECT_EQ(rows[0], "Apply to prefab 'Crate'");
    EXPECT_EQ(rows[1], "Revert to prefab value");
    EXPECT_EQ(rows[2], "---");
    EXPECT_EQ(rows[3], "Copy Local Position (X, Y, Z)");

    menu->Invoke(EditorTesting::CapturedCommand(*menu, "Revert to prefab value"));
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_STREQ(NewestUndoStep(undo).GetName(), "Revert Local Position") << "the undo step names the row";
    EXPECT_DOUBLE_EQ(world.GetComponent<Components::Transform>(lid)->GetPosition().Y, 0.0);
    undo.Undo();
    EXPECT_DOUBLE_EQ(world.GetComponent<Components::Transform>(lid)->GetPosition().Y, 5.0);
}

// Design 4.4 on a custom inspector: the Mesh Renderer's Receive Shadows row of an instance that turned it off is
// bold and has the edge, and its row menu offers Apply and Revert. Revert is one undo step.
TEST_F(PrefabPlaceTests, TheMeshRendererRowOfAnOverriddenFieldIsMarkedAndItsMenuOffersApplyAndRevert)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    RegisterMeshRendererInspector();
    const std::filesystem::path file = WriteAsset("Crate.prefab", kRendererPrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    auto* renderer = world.GetComponentForWrite<Components::MeshRenderer>(lid);
    ASSERT_NE(renderer, nullptr);
    renderer->receiveShadows = false;
    Notifications().NotifyComponentCommit<Components::MeshRenderer>(&world, lid);

    Editor::UndoRedoService undo;
    UIElement parent{"div"};
    ShowInspector<Components::MeshRenderer>(parent, world, lid, undo);
    Label* receive = FindLabel(parent, "Receive Shadows");
    Label* motion = FindLabel(parent, "Motion Vectors");
    ASSERT_NE(receive, nullptr);
    ASSERT_NE(motion, nullptr);
    UIElement* receiveRow = RowOfLabel(*receive);
    ASSERT_NE(receiveRow, nullptr);
    EXPECT_TRUE(receive->HasClass(kOverriddenLabelClass));
    EXPECT_TRUE(HasOverrideMark(*receiveRow));
    EXPECT_FALSE(motion->HasClass(kOverriddenLabelClass));

    const auto menu = EditorTesting::OpenRowContextMenu(*receiveRow, *receive);
    ASSERT_TRUE(menu.has_value()) << "a right-click on the row opened no menu";
    EXPECT_EQ(EditorTesting::CapturedRows(*menu),
              (std::vector<std::string>{"Apply to prefab 'Crate'", "Revert to prefab value"}));

    menu->Invoke(EditorTesting::CapturedCommand(*menu, "Revert to prefab value"));
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_STREQ(NewestUndoStep(undo).GetName(), "Revert Receive Shadows");
    EXPECT_TRUE(world.GetComponent<Components::MeshRenderer>(lid)->receiveShadows);
}

// A multi-selection shows no source: an overridden row of the primary entity has no marks and no override menu.
TEST_F(PrefabPlaceTests, AMultiSelectionMarksNoRowAndOffersNoOverrideMenu)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    RegisterMeshRendererInspector();
    const std::filesystem::path file = WriteAsset("Crate.prefab", kRendererPrefab);
    ECS::World world;
    const ECS::EntityHandle first = FindChild(world, PlaceAt(world, file, 0.0f, 0.0f, 0.0f));
    const ECS::EntityHandle second = FindChild(world, PlaceAt(world, file, 5.0f, 0.0f, 0.0f));
    ASSERT_TRUE(first.IsValid());
    ASSERT_TRUE(second.IsValid());
    world.GetComponentForWrite<Components::MeshRenderer>(first)->receiveShadows = false;
    Notifications().NotifyComponentCommit<Components::MeshRenderer>(&world, first);

    Editor::UndoRedoService undo;
    UIElement parent{"div"};
    InspectorContext context;
    context.Parent = &parent;
    context.World = &world;
    context.Entity = first;
    context.Entities = {first, second};
    context.Undo = &undo;
    context.ChangeNotifications = &Notifications();
    InspectorFn* inspector = InspectorRegistry::Get().TryGetComponentInspector<Components::MeshRenderer>();
    ASSERT_NE(inspector, nullptr);
    (*inspector)(context);
    Label* receive = FindLabel(parent, "Receive Shadows");
    ASSERT_NE(receive, nullptr);
    UIElement* receiveRow = RowOfLabel(*receive);
    ASSERT_NE(receiveRow, nullptr);
    EXPECT_FALSE(receive->HasClass(kOverriddenLabelClass));
    EXPECT_FALSE(HasOverrideMark(*receiveRow));
    EXPECT_FALSE(EditorTesting::OpenRowContextMenu(*receiveRow, *receive).has_value());
}

// Design 4.4 on the shared length row: the paving's Border Width row of an instance that changed it has the
// mark and its row menu offers Apply and Revert.
TEST_F(PrefabPlaceTests, TheLengthSliderRowOfAnOverriddenFieldIsMarkedAndItsMenuOffersApplyAndRevert)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Crate.prefab", kRendererPrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    auto* paving = world.GetComponentForWrite<Components::SplinePaving>(lid);
    ASSERT_NE(paving, nullptr);
    paving->BorderWidth = 0.5f;
    Notifications().NotifyComponentCommit<Components::SplinePaving>(&world, lid);

    Editor::UndoRedoService undo;
    UIElement parent{"div"};
    InspectorContext context;
    context.Parent = &parent;
    context.World = &world;
    context.Entity = lid;
    context.Undo = &undo;
    context.ChangeNotifications = &Notifications();
    AddPavingBorderSizeRows(context, *paving);
    const ECS::FieldInfo* widthField =
        ECS::ComponentFieldRegistry::FindField(ECS::GetComponentTypeId<Components::SplinePaving>(), "BorderWidth");
    ASSERT_NE(widthField, nullptr);
    Label* width = FindLabel(parent, FieldDisplayName(*widthField));
    ASSERT_NE(width, nullptr);
    UIElement* widthRow = RowOfLabel(*width);
    ASSERT_NE(widthRow, nullptr);
    EXPECT_TRUE(width->HasClass(kOverriddenLabelClass));
    EXPECT_TRUE(HasOverrideMark(*widthRow));

    const auto menu = EditorTesting::OpenRowContextMenu(*widthRow, *width);
    ASSERT_TRUE(menu.has_value()) << "a right-click on the row opened no menu";
    EXPECT_EQ(EditorTesting::CapturedRows(*menu),
              (std::vector<std::string>{"Apply to prefab 'Crate'", "Revert to prefab value"}));
}

// The entity's name is a field row of the Name component: an overridden name gets the mark too.
TEST_F(PrefabPlaceTests, TheEntityHeaderMarksAnOverriddenName)
{
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    UIElement header;
    UIElement nameField;
    UpdateEntityNameOverrideMark(header, nameField, world, lid);
    EXPECT_FALSE(header.HasClass("inspector-header-container-overridden")) << "a placed instance has no overrides";

    SetName(world, lid, "Top");
    Notifications().NotifyComponentCommit<Components::Name>(&world, lid);
    UpdateEntityNameOverrideMark(header, nameField, world, lid);
    EXPECT_TRUE(header.HasClass("inspector-header-container-overridden"));
    EXPECT_TRUE(nameField.HasClass("inspector-header-overridden"));

    SetName(world, lid, "Lid");
    Notifications().NotifyComponentCommit<Components::Name>(&world, lid);
    UpdateEntityNameOverrideMark(header, nameField, world, lid);
    EXPECT_TRUE(header.HasClass("inspector-header-container-overridden")) << "a name set back to the prefab's keeps its record";

    Editor::UndoRedoService undo;
    const std::vector<OverrideMenuEntry> menu = InspectorRegistry::Get().QueryOverrideMenu(
        {.World = &world,
         .Entity = lid,
         .Component = ECS::GetComponentTypeId<Components::Name>(),
         .Field = "value",
         .Undo = &undo,
         .Notifications = &Notifications()});
    ASSERT_FALSE(menu.empty());
    ASSERT_EQ(menu.back().Label, "Revert to prefab value");
    menu.back().Run();
    UpdateEntityNameOverrideMark(header, nameField, world, lid);
    EXPECT_FALSE(header.HasClass("inspector-header-container-overridden")) << "the revert drops the record";
    EXPECT_FALSE(nameField.HasClass("inspector-header-overridden"));
}

// An entity that the instance added has the override edge and the "Added" badge on its header, as an
// added component has on its section header; a member of the prefab has neither.
TEST_F(PrefabPlaceTests, TheEntityHeaderOfAnAddedEntityReadsAdded)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    const ECS::EntityHandle sign = world.CreateEntity();
    world.AddComponentImmediate(sign, Components::Parent{root});
    Editor::NotifyWorldStructure(&Notifications(), &world);

    UIElement header;
    auto ownedField = std::make_unique<UIElement>();
    UIElement* nameField = ownedField.get();
    header.AddChild(std::move(ownedField));
    std::unique_ptr<UIElement> trailing =
        Editor::ControlLayoutLoader::Load("UI/inspectors/EntityHeader/EntityHeader.uxml", {});
    ASSERT_NE(trailing, nullptr);
    header.AddChild(std::move(trailing));
    const auto* badge = dynamic_cast<const Label*>(header.FindById("inspector-header-badge"_sid));
    ASSERT_NE(badge, nullptr) << "the header's layout declares the badge";
    EXPECT_TRUE(badge->HasClass("hidden")) << "the badge is hidden until an override shows it";

    UpdateEntityNameOverrideMark(header, *nameField, world, sign);
    UpdateEntityNameOverrideMark(header, *nameField, world, sign);
    EXPECT_TRUE(header.HasClass("inspector-header-container-overridden"));
    EXPECT_EQ(header.GetChildren().size(), 2u) << "the marks add no element to the header";
    EXPECT_FALSE(badge->HasClass("hidden"));
    EXPECT_EQ(badge->GetText(), "Added");
    EXPECT_FALSE(badge->GetTooltip().empty());
    EXPECT_TRUE(badge->HasClass("inspector-section-header-badge"));
    EXPECT_TRUE(badge->HasClass("inspector-section-header-badge-override"));

    UpdateEntityNameOverrideMark(header, *nameField, world, lid);
    EXPECT_FALSE(header.HasClass("inspector-header-container-overridden"));
    EXPECT_TRUE(badge->HasClass("hidden")) << "a member of the prefab has no badge";
}

// Design 4.4: a component the instance added reads "Added"; one it removed gets a header after the
// components; the root's placement marks nothing.
TEST_F(PrefabPlaceTests, AnAddedComponentHasItsBadgeAndARemovedOneItsHeaderAfterTheComponents)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    const ECS::ComponentTypeId probeType = ECS::GetComponentTypeId<Components::ReflectionProbe>();
    world.RemoveComponentImmediate<Components::ReflectionProbe>(lid);
    world.AddComponentImmediate(root, Components::ReflectionProbe{});
    Editor::NotifyWorldStructure(&Notifications(), &world);

    const ComponentOverrides added = InspectorRegistry::Get().QueryComponentOverrides(world, root, probeType);
    EXPECT_TRUE(added.Overridden);
    EXPECT_EQ(added.Badge, "Added");
    EXPECT_TRUE(added.Fields.empty()) << "the added component's fields are part of the addition";
    const ECS::ComponentTypeId transformType = ECS::GetComponentTypeId<Components::Transform>();
    EXPECT_FALSE(InspectorRegistry::Get().QueryComponentOverrides(world, root, transformType).Overridden)
        << "the root's placement is no override";

    UIElement content;
    InspectorContext context;
    context.Parent = &content;
    context.World = &world;
    context.Entity = lid;
    for (const InspectorFn& banner : InspectorRegistry::Get().GetEntityBanners(EntityBannerPlacement::AfterComponents))
        banner(context);
    ASSERT_EQ(content.GetChildren().size(), 1u);
    const auto* removed = dynamic_cast<const Editor::PrefabRemovedComponents*>(content.GetChildren().front().get());
    ASSERT_NE(removed, nullptr);
    ASSERT_EQ(removed->GetChildren().size(), 1u);
    const auto* header = dynamic_cast<const InspectorSection*>(removed->GetChildren().front().get());
    ASSERT_NE(header, nullptr);
    EXPECT_EQ(header->GetTitle(), "Reflection Probe");
}

// The bar sets the Inspector's marks again in place when a commit changes the entity's own overrides,
// and not when a commit leaves them as they were. Neither asks for a rebuild.
TEST_F(PrefabPlaceTests, ThePrefabBarRefreshesTheMarksInPlaceWhenTheEntitysOverridesChange)
{
    UIRegistration::RegisterBuiltInControls();
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    int refreshes = 0;
    int rebuilds = 0;
    Editor::PrefabBar bar(world, lid, &Notifications(), nullptr, {}, {}, [&refreshes]() { ++refreshes; },
                          [&rebuilds]() { ++rebuilds; });

    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, lid);
    EXPECT_EQ(refreshes, 0) << "a commit that changes no override";
    world.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = 3.0f;
    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, lid);
    EXPECT_EQ(refreshes, 1);
    EXPECT_EQ(rebuilds, 0) << "a rebuild ends an edit in the Inspector";
}

// A commit that changes the overrides of another entity of the instance updates the count and keeps
// the Inspector as it is.
TEST_F(PrefabPlaceTests, ThePrefabBarKeepsTheInspectorWhenAnotherEntitysOverridesChange)
{
    UIRegistration::RegisterBuiltInControls();
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    int rebuilds = 0;
    Editor::PrefabBar bar(world, lid, &Notifications(), nullptr, {}, {}, {}, [&rebuilds]() { ++rebuilds; });
    const auto* count = dynamic_cast<const Button*>(bar.FindById("prefab-bar-count"_sid));
    ASSERT_NE(count, nullptr);

    SetName(world, root, "Probe_01");
    world.AddComponentImmediate(root, Components::ReflectionProbe{});
    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, root);
    EXPECT_EQ(EntityCountText(bar), "No overrides on Lid");
    EXPECT_EQ(BarText(bar, "prefab-bar-instance-count"), "1 override on Probe_01")
        << "the member names the instance's count on a second line";
    EXPECT_EQ(count->GetTooltip(), "Show every override of the instance.")
        << "the tooltip names the pill's action; the instance's count is on the bar, not behind a hover";
    EXPECT_EQ(rebuilds, 0) << "the shown entity's overrides are as they were";
}

// A commit on an entity of another instance leaves the bar's description as it was: the bar does not
// describe its instance again, so a change the editor did not report stays unread.
TEST_F(PrefabPlaceTests, ThePrefabBarReadsNothingAtACommitInAnotherInstance)
{
    UIRegistration::RegisterBuiltInControls();
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle shown = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    const ECS::EntityHandle other = PlaceAt(world, file, 4.0f, 0.0f, 0.0f);
    ASSERT_TRUE(shown.IsValid());
    ASSERT_TRUE(other.IsValid());
    const ECS::EntityHandle shownLid = FindChild(world, shown);
    const ECS::EntityHandle otherLid = FindChild(world, other);
    int refreshes = 0;
    int rebuilds = 0;
    Editor::PrefabBar bar(world, shownLid, &Notifications(), nullptr, {}, {}, [&refreshes]() { ++refreshes; },
                          [&rebuilds]() { ++rebuilds; });
    const auto* count = dynamic_cast<const Button*>(bar.FindById("prefab-bar-count"_sid));
    ASSERT_NE(count, nullptr);

    world.GetComponentForWrite<Components::ReflectionProbe>(shownLid)->Intensity = 3.0f;
    constexpr int kUnrelatedCommits = 100;
    for (int commit = 0; commit < kUnrelatedCommits; ++commit)
        Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, otherLid);
    EXPECT_EQ(EntityCountText(bar), "No overrides") << "the bar described its instance again";
    EXPECT_EQ(refreshes, 0);

    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, shownLid);
    EXPECT_EQ(EntityCountText(bar), "1 override on Lid");
    EXPECT_EQ(refreshes, 1);
    EXPECT_EQ(rebuilds, 0);
}

// On a member of a nested instance the bar names the nearest prefab, selects that prefab's file and
// counts the member's own overrides; on a member with none it names the outer instance's count.
TEST_F(PrefabPlaceTests, ThePrefabBarOfANestedMemberNamesItsScope)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    WriteAsset("Props/Wheel.prefab", "[prefab version=1]\n"
                                     "[entity id=\"root\"]\n"
                                     "[entity id=\"hub\" parent=\"root\"]\n"
                                     "Name.value = \"Hub\"\n");
    const std::string wheelPath = m_Folder.filename().generic_string() + "/Props/Wheel.prefab";
    const std::string cartText = "[prefab version=1]\n"
                                 "[resource id=\"wheel\" path=\"" +
                                 wheelPath +
                                 "\"]\n"
                                 "[entity id=\"root\"]\n"
                                 "[prefab id=\"wheel\" source=\"wheel\" parent=\"root\"]\n";
    const std::filesystem::path cart = WriteAsset("Props/Cart.prefab", cartText);
    ECS::World world;
    const ECS::EntityHandle cartRoot = PlaceAt(world, cart, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(cartRoot.IsValid());
    SetName(world, cartRoot, "Cart_01");
    const ECS::EntityHandle wheel = FindChild(world, cartRoot);
    ASSERT_TRUE(wheel.IsValid());
    const ECS::EntityHandle hub = FindChild(world, wheel);
    ASSERT_TRUE(hub.IsValid());
    SetName(world, hub, "Spoke");

    Editor::PrefabBar bar(world, hub, &Notifications(), nullptr, {}, {}, {}, {});
    const auto* select = dynamic_cast<const Button*>(bar.FindById("prefab-bar-select-asset"_sid));
    ASSERT_NE(select, nullptr);
    EXPECT_EQ(BarText(bar, "prefab-bar-title"), "Part of Wheel in Cart_01");
    EXPECT_EQ(BarText(bar, "prefab-bar-count"), "1 override on Spoke");
    EXPECT_EQ(BarText(bar, "prefab-bar-instance-count"), "") << "an entity with overrides of its own has one line";
    EXPECT_EQ(select->GetText(), "Select Wheel");
    Editor::PrefabBar wheelBar(world, wheel, &Notifications(), nullptr, {}, {}, {}, {});
    const std::string wheelCount = BarText(wheelBar, "prefab-bar-count-none");
    EXPECT_TRUE(wheelCount.starts_with("No overrides on ")) << wheelCount;
    EXPECT_EQ(wheelCount.find("Cart_01"), std::string::npos) << "one count on each line";
    EXPECT_EQ(BarText(wheelBar, "prefab-bar-instance-count"), "1 override on Cart_01");
}

// An entity that the instance added says so in the bar's title and has no count line: it is one of the
// root's overrides and has none of its own.
TEST_F(PrefabPlaceTests, ThePrefabBarOfAnAddedEntitySaysItWasAdded)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    SetName(world, root, "Crate_01");
    const ECS::EntityHandle sign = world.CreateEntity();
    world.AddComponentImmediate(sign, Components::Parent{root});
    Editor::NotifyWorldStructure(&Notifications(), &world);

    EXPECT_EQ(PrefabBarText(world, sign, "prefab-bar-title"), "Added to Crate_01");
    Editor::PrefabBar bar(world, sign, &Notifications(), nullptr, {}, {}, {}, {});
    const auto* count = dynamic_cast<const Button*>(bar.FindById("prefab-bar-count"_sid));
    ASSERT_NE(count, nullptr);
    EXPECT_TRUE(count->HasClass("hidden")) << count->GetText();
    EXPECT_EQ(BarText(bar, "prefab-bar-instance-count"), "");
    EXPECT_EQ(PrefabBarText(world, root, "prefab-bar-count"), "1 override") << "the root counts the added entity";
}

// A member with no overrides of its own in an instance with some shows two count lines, its own
// and the instance's; the root with overrides shows one. The glyph is the Hierarchy's instance glyph.
TEST_F(PrefabPlaceTests, ThePrefabBarShowsTheInstancesCountOnASecondLineOnlyForAMemberWithNone)
{
    UIRegistration::RegisterBuiltInControls();
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    SetName(world, root, "Crate_01");
    const ECS::EntityHandle lid = FindChild(world, root);
    ASSERT_TRUE(lid.IsValid());
    world.AddComponentImmediate(root, Components::ReflectionProbe{});
    Editor::NotifyWorldStructure(&Notifications(), &world);

    Editor::PrefabBar memberBar(world, lid, &Notifications(), nullptr, {}, {}, {}, {});
    EXPECT_EQ(BarText(memberBar, "prefab-bar-count-none"), "No overrides on Lid");
    EXPECT_EQ(BarText(memberBar, "prefab-bar-instance-count"), "1 override on Crate_01");
    const UIElement* glyph = memberBar.FindById("prefab-bar-glyph"_sid);
    ASSERT_NE(glyph, nullptr) << "the bar has no prefab glyph";
    EXPECT_TRUE(glyph->HasClass("entity-icon") && glyph->HasClass("hierarchy-entity-prefab"))
        << "the glyph is not the Hierarchy's instance glyph";

    Editor::PrefabBar rootBar(world, root, &Notifications(), nullptr, {}, {}, {}, {});
    EXPECT_EQ(BarText(rootBar, "prefab-bar-count"), "1 override");
    EXPECT_EQ(BarText(rootBar, "prefab-bar-instance-count"), "") << "the root's count is the instance's";
    const UIElement* rootGlyph = rootBar.FindById("prefab-bar-glyph"_sid);
    ASSERT_NE(rootGlyph, nullptr);
    EXPECT_TRUE(rootGlyph->HasClass("hierarchy-entity-prefab") && !rootGlyph->HasClass("prefab-bar-glyph-missing"));

    const ECS::EntityHandle missing = world.CreateEntity();
    world.AddComponentImmediate(missing, Components::PrefabInstance{GUID::Generate()});
    Editor::PrefabBar missingBar(world, missing, &Notifications(), nullptr, {}, {}, {}, {});
    const UIElement* missingGlyph = missingBar.FindById("prefab-bar-glyph"_sid);
    ASSERT_NE(missingGlyph, nullptr);
    EXPECT_TRUE(missingGlyph->HasClass("prefab-bar-glyph-missing") && !missingGlyph->HasClass("hierarchy-entity-prefab"))
        << "a missing prefab file shows the instance glyph";
    const UIElement* missingName = missingBar.FindById("prefab-bar-prefab"_sid);
    ASSERT_NE(missingName, nullptr);
    EXPECT_TRUE(missingName->HasClass("prefab-bar-prefab-missing")) << "a missing prefab file shows its name in teal";
}

namespace
{

// The sheets the editor attaches after the theme for a prefab bar: the Hierarchy's glyph, the buttons
// and the bar's own sheet.
const std::vector<std::string> kPrefabBarSheets{"Assets/UI/theme/views.css",
                                                GE_UI_MODULE_SOURCE_DIR "/Assets/UI/controls/Button.css",
                                                "Assets/UI/controls/PrefabBar/PrefabBar.css"};

// The resolved style of the element `id` of `bar`; null when the bar has no such element.
const ResolvedStyle* BarStyle(UIElement& bar, std::string_view id)
{
    const UIElement* element = bar.FindById(HashStringId(id));
    return element ? &element->GetResolvedStyle() : nullptr;
}

} // namespace

// On the editor's sheets the glyph and the prefab's name take the prefab color; with the prefab file not
// in the project, the glyph is the question mark and both take the error color.
TEST_F(PrefabPlaceTests, ThePrefabBarDrawsTheGlyphAndTheNameInThePrefabColorOrAsMissing)
{
    UIRegistration::RegisterBuiltInControls();
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle missing = world.CreateEntity();
    world.AddComponentImmediate(missing, Components::PrefabInstance{GUID::Generate()});

    auto panel = std::make_unique<UIElement>();
    panel->AddClass("inspector-panel");
    auto foundBar = std::make_unique<Editor::PrefabBar>(world, root, nullptr, nullptr, Editor::PrefabOverridesListContext{}, Editor::PrefabBar::SelectAssetHandler{},
                                                        std::function<void()>{}, std::function<void()>{});
    auto missingBar = std::make_unique<Editor::PrefabBar>(world, missing, nullptr, nullptr, Editor::PrefabOverridesListContext{}, Editor::PrefabBar::SelectAssetHandler{},
                                                          std::function<void()>{}, std::function<void()>{});
    Editor::PrefabBar& found = *foundBar;
    Editor::PrefabBar& lost = *missingBar;
    panel->AddChild(std::move(foundBar));
    panel->AddChild(std::move(missingBar));
    InspectorLayoutTesting::InspectorLayoutFixture fixture;
    fixture.ExtraSheets = kPrefabBarSheets;
    if (!fixture.Build(std::move(panel)))
        GTEST_SKIP() << fixture.Diagnostic;

    const ResolvedStyle* lead = BarStyle(found, "prefab-bar-title-lead");
    const ResolvedStyle* name = BarStyle(found, "prefab-bar-prefab");
    const ResolvedStyle* glyph = BarStyle(found, "prefab-bar-glyph");
    const ResolvedStyle* missingName = BarStyle(lost, "prefab-bar-prefab");
    const ResolvedStyle* missingGlyph = BarStyle(lost, "prefab-bar-glyph");
    ASSERT_TRUE(lead && name && glyph && missingName && missingGlyph) << "a bar did not load its layout";
    EXPECT_NE(name->Visual.Color, lead->Visual.Color) << "the prefab's name is in the text color";
    EXPECT_EQ(name->Visual.Color, glyph->Visual.BackgroundImage.Tint) << "the name and the glyph are not in one color";
    EXPECT_NE(glyph->Visual.BackgroundImage.Source.Value.find("Cube.svg"), std::string::npos)
        << "the glyph is not the instance glyph";
    EXPECT_NE(missingName->Visual.Color, name->Visual.Color) << "a missing prefab's name is in the prefab color";
    EXPECT_EQ(missingName->Visual.Color, missingGlyph->Visual.BackgroundImage.Tint)
        << "a missing prefab's name and glyph are not in one color";
    EXPECT_NE(missingGlyph->Visual.BackgroundImage.Source.Value.find("help.svg"), std::string::npos)
        << "a missing prefab file shows the instance glyph";
}

// On a 360 px Inspector the instance's count line of a member wraps; the select button keeps the small
// size and the one height it has beside a single count line, and its text sits on the first count line's baseline.
TEST_F(PrefabPlaceTests, ThePrefabBarsSelectButtonKeepsOneHeightWhenTheCountLinesWrap)
{
    // Button.css: the min-height of a button with no size class.
    constexpr float kDefaultButtonMinHeight = 32.0f;
    UIRegistration::RegisterBuiltInControls();
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    SetName(world, root, "Storage crate by the north gate of the old town");
    const ECS::EntityHandle lid = FindChild(world, root);
    ASSERT_TRUE(lid.IsValid());
    world.AddComponentImmediate(root, Components::ReflectionProbe{});
    Editor::NotifyWorldStructure(&Notifications(), &world);

    auto panel = std::make_unique<UIElement>();
    panel->AddClass("inspector-panel");
    auto memberBar = std::make_unique<Editor::PrefabBar>(world, lid, &Notifications(), nullptr, Editor::PrefabOverridesListContext{}, Editor::PrefabBar::SelectAssetHandler{},
                                                         std::function<void()>{}, std::function<void()>{});
    auto rootBar = std::make_unique<Editor::PrefabBar>(world, root, &Notifications(), nullptr, Editor::PrefabOverridesListContext{}, Editor::PrefabBar::SelectAssetHandler{},
                                                       std::function<void()>{}, std::function<void()>{});
    Editor::PrefabBar& member = *memberBar;
    Editor::PrefabBar& rootOne = *rootBar;
    panel->AddChild(std::move(memberBar));
    panel->AddChild(std::move(rootBar));
    InspectorLayoutTesting::InspectorLayoutFixture fixture;
    fixture.ViewportW = 360;
    fixture.ExtraSheets = kPrefabBarSheets;
    if (!fixture.Build(std::move(panel)))
        GTEST_SKIP() << fixture.Diagnostic;

    const UIElement* memberButton = member.FindById("prefab-bar-select-asset"_sid);
    const UIElement* rootButton = rootOne.FindById("prefab-bar-select-asset"_sid);
    const UIElement* entityLine = member.FindById("prefab-bar-count-none"_sid);
    const UIElement* instanceLine = member.FindById("prefab-bar-instance-count"_sid);
    ASSERT_TRUE(memberButton && rootButton && entityLine && instanceLine) << "a bar did not load its layout";
    ASSERT_GT(instanceLine->GetLayoutHeight(), entityLine->GetLayoutHeight())
        << "the instance's count line does not wrap: " << BarText(member, "prefab-bar-instance-count");
    EXPECT_FLOAT_EQ(memberButton->GetLayoutHeight(), rootButton->GetLayoutHeight())
        << "the button grows when the count lines wrap";
    EXPECT_LT(memberButton->GetLayoutHeight(), kDefaultButtonMinHeight) << "the button is not the small size";
    // Both texts are 12 px. On one baseline their text boxes start within 1 px of one y: the button's
    // text box is the taller one. Each text box starts below its control's top padding.
    constexpr float kBaselineTolerancePx = 1.0f;
    EXPECT_NEAR(memberButton->GetLayoutY() + memberButton->GetResolvedStyle().Layout.Padding.Top,
                entityLine->GetLayoutY() + entityLine->GetResolvedStyle().Layout.Padding.Top, kBaselineTolerancePx)
        << "the button text is not on the baseline of the first count line";
    // The root's first line is a pill: a button whose first child is an empty text.
    const UIElement* rootPill = rootOne.FindById("prefab-bar-count"_sid);
    ASSERT_NE(rootPill, nullptr);
    EXPECT_TRUE(std::isfinite(rootPill->GetLayoutY()) && rootPill->GetLayoutHeight() > 0.0f)
        << "the pill has no layout: y " << rootPill->GetLayoutY() << ", height " << rootPill->GetLayoutHeight();
    EXPECT_NEAR(rootButton->GetLayoutY() + rootButton->GetResolvedStyle().Layout.Padding.Top,
                rootPill->GetLayoutY() + rootPill->GetResolvedStyle().Layout.Padding.Top, kBaselineTolerancePx)
        << "the button text and the pill do not start at one y";
}

// A committed field change marks the member's Hierarchy row with no change to the world's structure.
TEST_F(PrefabPlaceTests, TheRowOfAMemberMarksAnOverrideAtTheCommit)
{
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    UIElement lidRow;
    DecorateRow(world, lid, lidRow);
    EXPECT_EQ(PrefabMarkerState(lidRow), "");

    world.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = 3.0f;
    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, lid);
    DecorateRow(world, lid, lidRow);
    EXPECT_EQ(PrefabMarkerState(lidRow), "overridden");
}

// A channel made where a destroyed one was is tracked: its commits drop the stale description.
TEST_F(PrefabPlaceTests, TheDescriptionsTrackAChannelMadeWhereADestroyedOneWas)
{
    std::optional<Editor::EditorChangeNotifications> channel;
    channel.emplace();
    Editor::PrefabInstanceDescriptions::Get().Track(*channel, nullptr, {});
    channel.reset();
    channel.emplace();
    Editor::PrefabInstanceDescriptions::Get().Track(*channel, nullptr, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    const Editor::DescribedPrefabInstance* before = Editor::PrefabInstanceDescriptions::Get().FindInstance(world, lid);
    ASSERT_NE(before, nullptr);
    ASSERT_FALSE(before->Find(lid)->HasOverrides());

    world.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = 3.0f;
    channel->NotifyComponentCommit<Components::ReflectionProbe>(&world, lid);
    const Editor::DescribedPrefabInstance* after = Editor::PrefabInstanceDescriptions::Get().FindInstance(world, lid);
    ASSERT_NE(after, nullptr);
    EXPECT_TRUE(after->Find(lid)->HasOverrides()) << "the commit on the new channel left the description stale";
    Editor::PrefabInstanceDescriptions::Get().Track(Notifications(), nullptr, {});
}

// Unpack takes the shown entity out of its instance: the bar asks for the rebuild that drops it.
TEST_F(PrefabPlaceTests, ThePrefabBarRebuildsTheInspectorWhenTheEntityLeavesItsInstance)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle crate = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(crate.IsValid());
    const ECS::EntityHandle lid = FirstChildOf(world, crate);
    int rebuilds = 0;
    Editor::PrefabBar bar(world, lid, &Notifications(), nullptr, {}, {}, {}, [&rebuilds]() { ++rebuilds; });
    Editor::UndoRedoService undo;
    Editor::HierarchyCommandContext context = CommandContext(world, crate, undo);
    context.NotifyWorldStructureChanged = [&world]() { Editor::NotifyWorldStructure(&Notifications(), &world); };

    const uint32_t unpack = HierarchyMenuCommand(world, crate, "Unpack");
    ASSERT_NE(unpack, 0u);
    ASSERT_TRUE(Editor::EditorPluginRegistry::Get().HandleHierarchyCommand(unpack, context));
    EXPECT_EQ(rebuilds, 1);
}

namespace
{

// The banners above the components in an Inspector that keeps showing `entity`. When a banner asks for a rebuild, the
// next look builds them again, as the Inspector does in its next frame.
class ShownBanners
{
  public:
    ShownBanners(ECS::World& world, ECS::EntityHandle entity)
    {
        m_Context.World = &world;
        m_Context.Entity = entity;
        m_Context.ChangeNotifications = &Notifications();
        m_Context.RequestInspectorRefresh = [this]() { m_RebuildAsked = true; };
        Build();
    }

    bool HasPrefabBar()
    {
        if (std::exchange(m_RebuildAsked, false))
            Build();
        const auto& children = m_Content->GetChildren();
        return std::any_of(children.begin(), children.end(), [](const auto& child)
                           { return dynamic_cast<const Editor::PrefabBar*>(child.get()) != nullptr; });
    }

    int GetBuildCount() const { return m_BuildCount; }

  private:
    void Build()
    {
        m_Content = std::make_unique<UIElement>();
        m_Context.Parent = m_Content.get();
        for (const InspectorFn& banner :
             InspectorRegistry::Get().GetEntityBanners(EntityBannerPlacement::BeforeComponents))
            banner(m_Context);
        ++m_BuildCount;
    }

    InspectorContext m_Context;
    std::unique_ptr<UIElement> m_Content;
    bool m_RebuildAsked = false;
    int m_BuildCount = 0;
};

} // namespace

// Create Prefab and Unpack leave the selection as it is, so the Inspector of the shown entity gets and drops the bar
// without a new selection, also in the undo and the redo.
TEST_F(PrefabPlaceTests, TheInspectorOfTheShownEntityFollowsItIntoAnInstanceAndOut)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    ECS::World world;
    const ECS::EntityHandle crate = CreateTagged(world, "Crate", "crate", {});
    const ECS::EntityHandle lid = CreateTagged(world, "Lid", "lid", crate);
    const ECS::EntityHandle barrel = CreateTagged(world, "Barrel", "barrel", {});
    std::filesystem::create_directories(m_Folder);
    Editor::UndoRedoService undo;
    EditorContext editor;
    editor.World = &world;
    editor.UndoRedo = &undo;
    editor.ChangeNotifications = &Notifications();
    ShownBanners shownCrate(world, crate);
    ShownBanners shownLid(world, lid);
    ShownBanners shownBarrel(world, barrel);

    const auto createPrefab = [&]()
    {
        const UI::Interaction::DropRequest request = HierarchyDrag({Editor::EncodeHierarchyTreeId(crate)});
        Editor::AssetsFolderDropRegistry::Get().PerformDrop({request, m_Folder, &editor});
    };
    const auto unpack = [&]()
    {
        Editor::HierarchyCommandContext context = CommandContext(world, crate, undo);
        context.ChangeNotifications = &Notifications();
        Editor::EditorPluginRegistry::Get().HandleHierarchyCommand(HierarchyMenuCommand(world, crate, "Unpack"),
                                                                   context);
    };
    const struct
    {
        const char* Name;
        std::function<void()> Run;
        bool InInstance;
    } steps[] = {
        {"Create Prefab", createPrefab, true},
        {"Undo of Create Prefab", [&]() { undo.Undo(); }, false},
        {"Redo of Create Prefab", [&]() { undo.Redo(); }, true},
        {"Unpack", unpack, false},
        {"Undo of Unpack", [&]() { undo.Undo(); }, true},
        {"Redo of Unpack", [&]() { undo.Redo(); }, false},
    };
    for (const auto& step : steps)
    {
        SCOPED_TRACE(step.Name);
        step.Run();
        ASSERT_EQ(CountInstances(world), step.InInstance ? 1u : 0u) << "control: the step itself";
        EXPECT_EQ(shownCrate.HasPrefabBar(), step.InInstance) << "the entity of the step";
        EXPECT_EQ(shownLid.HasPrefabBar(), step.InInstance) << "the entity under it";
        EXPECT_FALSE(shownBarrel.HasPrefabBar()) << "another entity";
    }
    EXPECT_EQ(shownBarrel.GetBuildCount(), 1) << "the Inspector of another entity is not built again";
}

// The Inspector header commits the name at each keystroke. On a member of an instance the first one adds
// an override: the bar marks the name in place, and the field keeps the focus and the next keystrokes.
TEST_F(PrefabPlaceTests, ANameTypedOnAMemberKeepsTheFieldFocusedAndMarksItInPlace)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    // First local: destroyed last, after the UIManager released its buffers.
    SharedDeviceReleaseRetirement releaseRetirement;
    Rendering::IDevice* device = SharedHeadlessDevice();
    if (!device)
        GTEST_SKIP() << "Device init failed";
    const std::filesystem::path file = WriteAsset("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    ASSERT_TRUE(lid.IsValid());

    UIManager ui(device);
    auto ownedRoot = std::make_unique<UIElement>();
    UIElement* inspector = ownedRoot.get();
    auto ownedHeader = std::make_unique<UIElement>();
    UIElement* header = ownedHeader.get();
    auto ownedField = std::make_unique<TextField>();
    TextField* field = ownedField.get();
    field->SetId("entity-name");
    field->SetFocusable(true);
    field->SetValue("Lid");
    field->SetOnValueChanging(
        [&world, lid](const std::string& name)
        {
            SetName(world, lid, name);
            Notifications().NotifyComponentCommit<Components::Name>(&world, lid);
        });
    header->AddChild(std::move(ownedField));
    inspector->AddChild(std::move(ownedHeader));
    int rebuilds = 0;
    const auto refreshMarks = [&]() { UpdateEntityNameOverrideMark(*header, *field, world, lid); };
    // A rebuild makes a new header, as the Inspector does.
    const auto rebuild = [&]()
    {
        ++rebuilds;
        header->RemoveAllChildren();
    };
    inspector->AddChild(std::make_unique<Editor::PrefabBar>(world, lid, &Notifications(), nullptr, Editor::PrefabOverridesListContext{}, Editor::PrefabBar::SelectAssetHandler{},
                                                            refreshMarks, rebuild));
    ui.SetRoot(std::move(ownedRoot));
    ui.SetFocusById("entity-name");
    ui.DrainDeferredActionsOnce();
    ASSERT_TRUE(UI::FocusIsInTextInput(ui, inspector));

    ui.OnChar('X');
    ui.OnChar('Y');
    EXPECT_EQ(rebuilds, 0) << "the commit rebuilt the header under the edit";
    ASSERT_EQ(header->GetChildren().size(), 1u);
    EXPECT_EQ(ui.GetFocusedElementId(), "entity-name");
    EXPECT_EQ(field->GetValue().size(), 5u) << field->GetValue();
    EXPECT_EQ(world.GetComponent<Components::Name>(lid)->View(), field->GetValue());
    EXPECT_TRUE(header->HasClass("inspector-header-container-overridden"));
    EXPECT_TRUE(field->HasClass("inspector-header-overridden"));

    ui.ClearFocus();
    EXPECT_FALSE(UI::FocusIsInTextInput(ui, inspector)) << "the Inspector holds its rebuild until the focus leaves";
}

// A component removed on the instance changes the removed headers, which only a rebuild draws: the bar
// asks for it, and the Inspector runs it once no text field has the focus.
TEST_F(PrefabPlaceTests, ThePrefabBarAsksForARebuildWhenTheInstanceRemovesAComponent)
{
    UIRegistration::RegisterBuiltInControls();
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    int refreshes = 0;
    int rebuilds = 0;
    Editor::PrefabBar bar(world, lid, &Notifications(), nullptr, {}, {}, [&refreshes]() { ++refreshes; },
                          [&rebuilds]() { ++rebuilds; });

    world.RemoveComponentImmediate<Components::ReflectionProbe>(lid);
    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, lid);
    EXPECT_EQ(rebuilds, 1);
    EXPECT_EQ(refreshes, 1);
}

// The rows of a member set their marks again in place: the same row gains the mark at a commit that
// overrides its field, keeps it at a commit that sets the prefab's value again, and loses it at the revert.
TEST_F(PrefabPlaceTests, TheDefaultRowsSetTheirMarksAgainInPlace)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    const ECS::ComponentTypeId probeType = ECS::GetComponentTypeId<Components::ReflectionProbe>();
    UIElement parent{"div"};
    std::vector<std::function<void()>> refreshMarks;
    InspectorContext context;
    context.Parent = &parent;
    context.World = &world;
    context.Entity = lid;
    context.OverrideMarkRefreshCallbacks = &refreshMarks;
    ASSERT_TRUE(RenderDefaultComponentInspector(context, probeType));
    ASSERT_FALSE(refreshMarks.empty());
    const UIElement* intensity = FindFieldRow(parent, "Intensity");
    ASSERT_NE(intensity, nullptr);
    EXPECT_FALSE(HasOverrideMark(*intensity));

    world.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = 2.0f;
    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, lid);
    RunMarkRefreshes(refreshMarks);
    EXPECT_EQ(FindFieldRow(parent, "Intensity"), intensity) << "the row was built again";
    EXPECT_TRUE(HasOverrideMark(*intensity));

    world.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = 1.0f;
    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, lid);
    RunMarkRefreshes(refreshMarks);
    EXPECT_TRUE(HasOverrideMark(*intensity)) << "a field set back to the prefab's value keeps its record";

    Editor::UndoRedoService undo;
    const std::vector<OverrideMenuEntry> menu =
        InspectorRegistry::Get().QueryOverrideMenu({.World = &world,
                                                    .Entity = lid,
                                                    .Component = probeType,
                                                    .Field = "Intensity",
                                                    .Undo = &undo,
                                                    .Notifications = &Notifications()});
    ASSERT_FALSE(menu.empty());
    ASSERT_EQ(menu.back().Label, "Revert to prefab value");
    menu.back().Run();
    RunMarkRefreshes(refreshMarks);
    EXPECT_FALSE(HasOverrideMark(*intensity));
}

namespace
{

std::vector<std::string> LabelsOf(const std::vector<OverrideMenuEntry>& entries)
{
    std::vector<std::string> labels;
    for (const OverrideMenuEntry& entry : entries)
        labels.push_back(entry.Label);
    return labels;
}

// The override menu of the field `field` of `typeId` on `entity`, or of the component's header for an empty `field`.
std::vector<OverrideMenuEntry> OverrideMenuOf(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId typeId,
                                              std::string field, Editor::UndoRedoService& undo)
{
    return InspectorRegistry::Get().QueryOverrideMenu({.World = &world,
                                                       .Entity = entity,
                                                       .Component = typeId,
                                                       .Field = std::move(field),
                                                       .Undo = &undo,
                                                       .Notifications = &Notifications()});
}

float IntensityOf(ECS::World& world, ECS::EntityHandle entity)
{
    const auto* probe = world.GetComponent<Components::ReflectionProbe>(entity);
    return probe ? probe->Intensity : -1.0f;
}

// Sets the probe's Intensity on `entity` through the Inspector's edit path: one interactive edit in `undo`, announced
// as a commit on the tests' channel.
void CommitIntensity(ECS::World& world, ECS::EntityHandle entity, Editor::UndoRedoService& undo, float intensity)
{
    const ECS::ComponentTypeId probeType = ECS::GetComponentTypeId<Components::ReflectionProbe>();
    auto edit = undo.BeginInteractiveEdit(
        "Set Intensity",
        Editor::MultiEntityUndo::MakeComponentSnapshotTarget(&world, {entity}, probeType, &Notifications()));
    world.GetComponentForWrite<Components::ReflectionProbe>(entity)->Intensity = intensity;
    edit.Commit();
}

// Sets the probe's Intensity on `entity` as a custom inspector's toggle does: a commit that pushes no undo step.
void CommitIntensityOutsideTheUndoHistory(ECS::World& world, ECS::EntityHandle entity, float intensity)
{
    Components::ReflectionProbe probe = *world.GetComponent<Components::ReflectionProbe>(entity);
    probe.Intensity = intensity;
    Editor::CommitComponentUpdate(&world, entity, &Notifications(), probe);
}

// An undo step that changes no component, as the Hierarchy's selection step does.
class SelectionStep final : public Editor::IEditorCommand
{
  public:
    const char* GetName() const override { return "Hierarchy Selection"; }
    void Do() override {}
    void Undo() override {}
};

// Sets the probe's Intensity on `entity` and announces a Commit in Do and in Undo, as a command that announces its
// own writes does (the material drop, the reparent).
class IntensityCommand final : public Editor::IEditorCommand
{
  public:
    IntensityCommand(ECS::World& world, ECS::EntityHandle entity, float before, float after)
        : m_World(world), m_Entity(entity), m_Before(before), m_After(after)
    {
    }
    const char* GetName() const override { return "Set Intensity"; }
    void Do() override { Apply(m_After); }
    void Undo() override { Apply(m_Before); }

  private:
    void Apply(float intensity)
    {
        m_World.GetComponentForWrite<Components::ReflectionProbe>(m_Entity)->Intensity = intensity;
        Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&m_World, m_Entity);
    }

    ECS::World& m_World;
    ECS::EntityHandle m_Entity;
    float m_Before = 0.0f;
    float m_After = 0.0f;
};

bool IsNameOverridden(ECS::World& world, ECS::EntityHandle entity)
{
    return InspectorRegistry::Get()
        .QueryComponentOverrides(world, entity, ECS::GetComponentTypeId<Components::Name>())
        .IsFieldOverridden("value");
}

bool IsIntensityOverridden(ECS::World& world, ECS::EntityHandle entity)
{
    return InspectorRegistry::Get()
        .QueryComponentOverrides(world, entity, ECS::GetComponentTypeId<Components::ReflectionProbe>())
        .IsFieldOverridden("Intensity");
}

} // namespace

// Design 4.4 item 3: Apply on an overridden field's row writes the value into the prefab file and every
// instance shows it, in one undo step; the undo restores the file, the other instances and the applier.
TEST_F(PrefabPlaceTests, TheRowMenuOfAnOverriddenFieldAppliesItToThePrefabAndEveryInstanceInOneUndoStep)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle first = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    const ECS::EntityHandle second = PlaceAt(world, file, 4.0f, 0.0f, 0.0f);
    ASSERT_TRUE(first.IsValid() && second.IsValid());
    const ECS::EntityHandle firstLid = FindChild(world, first);
    const ECS::EntityHandle secondLid = FindChild(world, second);
    world.GetComponentForWrite<Components::ReflectionProbe>(firstLid)->Intensity = 2.0f;
    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, firstLid);
    const ECS::ComponentTypeId probeType = ECS::GetComponentTypeId<Components::ReflectionProbe>();

    Editor::UndoRedoService undo;
    EXPECT_TRUE(OverrideMenuOf(world, firstLid, probeType, "BoxProjection", undo).empty()) << "not overridden";
    EXPECT_TRUE(OverrideMenuOf(world, firstLid, probeType, "", undo).empty()) << "the header has no addition";
    const std::vector<OverrideMenuEntry> menu = OverrideMenuOf(world, firstLid, probeType, "Intensity", undo);
    ASSERT_EQ(LabelsOf(menu), (std::vector<std::string>{"Apply to prefab 'Probe'", "Revert to prefab value"}));
    EXPECT_EQ(menu[0].IconPath, EditorIcons::kCube);
    EXPECT_EQ(menu[1].IconPath, EditorIcons::kRevert);

    menu[0].Run();
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_NE(ReadFileText(file).find("ReflectionProbe.Intensity = 2"), std::string::npos) << ReadFileText(file);
    EXPECT_FLOAT_EQ(IntensityOf(world, secondLid), 2.0f);
    EXPECT_FLOAT_EQ(IntensityOf(world, firstLid), 2.0f);
    EXPECT_FALSE(InspectorRegistry::Get().QueryComponentOverrides(world, firstLid, probeType).Overridden);

    undo.Undo();
    EXPECT_EQ(ReadFileText(file), std::string(kProbePrefab));
    EXPECT_FLOAT_EQ(IntensityOf(world, secondLid), 1.0f);
    EXPECT_FLOAT_EQ(IntensityOf(world, firstLid), 2.0f) << "the applier keeps its own value";
    EXPECT_TRUE(
        InspectorRegistry::Get().QueryComponentOverrides(world, firstLid, probeType).IsFieldOverridden("Intensity"));

    undo.Redo();
    EXPECT_FLOAT_EQ(IntensityOf(world, secondLid), 2.0f);
    EXPECT_FALSE(InspectorRegistry::Get().QueryComponentOverrides(world, firstLid, probeType).Overridden);
}

// The apply keeps the applying entity's components for its undo. A hot reload between the two changes the layout of
// one of them: the undo still gives the entity its values back, by field name.
TEST_F(PrefabPlaceTests, TheUndoOfAnApplyKeepsTheValuesOfAComponentThatAReloadLaidOutAgain)
{
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    using Fields = ECS::Test::RelayoutComponent::Fields;
    const std::pair<Fields, std::vector<float>> layouts[] = {
        {{{"Health"}, {"Speed", 5.0f}, {"Armor"}}, {10.0f, 5.0f, 20.0f}}, // another size
        {{{"Armor"}, {"Health"}}, {20.0f, 10.0f}},                       // the same size, swapped
    };
    for (const auto& [fields, expected] : layouts)
    {
        SCOPED_TRACE(fields.size());
        const std::string tag = std::to_string(fields.size());
        const std::filesystem::path file = WriteAsset("Relayout" + tag + ".prefab", kProbePrefab);
        ECS::World world;
        const ECS::EntityHandle lid = FindChild(world, PlaceAt(world, file, 0.0f, 0.0f, 0.0f));
        ECS::Test::RelayoutComponent stats("PrefabApplyTest::Stats" + tag, {{"Health"}, {"Armor"}});
        ASSERT_TRUE(stats.Set(world, lid, {10.0f, 20.0f}));
        Editor::UndoRedoService undo;
        CommitIntensity(world, lid, undo, 2.0f);
        const auto menu = OverrideMenuOf(world, lid, ECS::GetComponentTypeId<Components::ReflectionProbe>(),
                                         "Intensity", undo);
        ASSERT_FALSE(menu.empty());
        menu[0].Run();
        ASSERT_FALSE(IsIntensityOverridden(world, lid));

        stats.Relayout(world, fields);
        undo.Undo();

        EXPECT_TRUE(IsIntensityOverridden(world, lid));
        EXPECT_FLOAT_EQ(IntensityOf(world, lid), 2.0f);
        EXPECT_EQ(stats.Get(world, lid), expected);
    }
}

// The user applies a value of Armor to the prefab, and a reload takes Armor away. The undo of the apply gives the
// prefab its old value and the instance its own one: both are there when Armor is back.
TEST_F(PrefabPlaceTests, TheUndoOfAnApplyKeepsTheValueWhoseFieldAReloadTookAway)
{
    using ECS::Test::RelayoutComponent;
    const RelayoutComponent::Fields fields{{"Health"}, {"Armor"}};
    RelayoutComponent stats = RelayoutComponent::OfAModule("PrefabAppliedAway", fields);
    const std::filesystem::path file =
        WriteAsset("AppliedAway.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                         "PrefabAppliedAway.Health = 10\nPrefabAppliedAway.Armor = 5\n");
    ECS::World world;
    const ECS::EntityHandle applier = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    const ECS::EntityHandle follower = PlaceAt(world, file, 4.0f, 0.0f, 0.0f);
    ASSERT_EQ(stats.Get(world, applier), (std::vector<float>{10.0f, 5.0f}));
    ASSERT_TRUE(stats.Set(world, applier, {10.0f, 9.0f}));
    Editor::UndoRedoService undo;
    const Scene::PrefabOverrideTarget armor{applier,
                                            {Scene::PrefabOverrideKind::Field, "PrefabAppliedAway", "Armor"}};
    Editor::ApplyPrefabOverridesAsOneStep(world, std::span(&armor, 1), &undo, &Notifications(), "Apply");
    ASSERT_EQ(stats.Get(world, follower), (std::vector<float>{10.0f, 9.0f})) << ReadFileText(file);

    stats.Relayout(world, {{"Health"}}, &Scene::MigrateLayoutKeepingValues);
    (void)Scene::ResolveKeptComponents(world);
    undo.Undo();
    stats.Relayout(world, fields, &Scene::MigrateLayoutKeepingValues);
    (void)Scene::ResolveKeptComponents(world);
    EXPECT_EQ(stats.Get(world, applier), (std::vector<float>{10.0f, 9.0f}));
    EXPECT_EQ(stats.Get(world, follower), (std::vector<float>{10.0f, 5.0f}));
}

// A save writes the reference to the baked data into the instance with no undo step. The undo of an apply from before that
// save gives the instance its own components back, and the reference stays.
TEST_F(PrefabPlaceTests, TheUndoOfAnApplyKeepsTheBakedDataThatASaveGaveTheInstance)
{
    using Components::NavigationSurface;
    const std::filesystem::path file =
        WriteAsset("Walkable.prefab", "[prefab version=1]\n[entity id=\"root\"]\nNavigationSurface.AgentRadius = 1\n");
    ECS::World world;
    const ECS::EntityHandle instance = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(world.HasComponent<NavigationSurface>(instance));
    world.GetComponentForWrite<NavigationSurface>(instance)->AgentRadius = 2.0f;
    Editor::UndoRedoService undo;
    const Scene::PrefabOverrideTarget radius{instance,
                                             {Scene::PrefabOverrideKind::Field, "NavigationSurface", "AgentRadius"}};
    Editor::ApplyPrefabOverridesAsOneStep(world, std::span(&radius, 1), &undo, &Notifications(), "Apply");
    ASSERT_EQ(undo.GetUndoCount(), 1u) << ReadFileText(file);
    const GUID bakedData = GUID::Generate();
    world.GetComponentForWrite<NavigationSurface>(instance)->BakedData.Set(bakedData);

    undo.Undo();
    EXPECT_EQ(world.GetComponent<NavigationSurface>(instance)->AgentRadius, 2.0f);
    EXPECT_EQ(world.GetComponent<NavigationSurface>(instance)->BakedData.ToGuid(), bakedData);
}

namespace
{
using GameEngine::TestUtils::ScopedGameModule;
using KeptLines = std::vector<std::pair<std::string, std::string>>;

// The lines that `entity` keeps, all of "KeptHealth"; none when it keeps no component.
std::optional<KeptLines> KeptHealthOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    if (!store || !store->Map().contains(entity))
        return std::nullopt;
    KeptLines lines;
    for (const ECS::PreservedComponent& kept : store->Map().at(entity))
        std::ranges::copy(kept.Props, std::back_inserter(lines));
    return lines;
}

// Gives `entity` the lines `lines` of "KeptHealth" in the place of those that it keeps.
void KeepHealth(ECS::World& world, ECS::EntityHandle entity, const std::optional<KeptLines>& lines)
{
    ECS::UnresolvedComponentStore& store = world.GetUnresolvedComponents();
    (void)store.DiscardComponent(entity, "KeptHealth");
    if (lines)
        store.Add(entity, {"KeptHealth", *lines, {}});
}
} // namespace

// Two components of the game have the short name KeptHealth, so the scene keeps its lines as text. A Revert changes the
// text like a component: its undo gives the lines back, and its redo takes them again. A line that the user changed in
// the Inspector since, and that the Revert did not, stays.
TEST_F(PrefabPlaceTests, TheUndoOfARevertGivesBackTheLinesOfANameThatIsNotClear)
{
    using Scene::PrefabOverrideKind;
    const ScopedGameModule game;
    (void)game.AddComponent("KeptCombat::KeptHealth");
    (void)game.AddComponent("KeptVehicles::KeptHealth");
    struct Case
    {
        const char* Name;
        std::optional<KeptLines> InPrefab;
        std::optional<KeptLines> InInstance;
        Scene::PrefabOverride Override;
    };
    const Case cases[] = {
        {"Added", std::nullopt, KeptLines{{"Value", "5"}}, {PrefabOverrideKind::AddedComponent, "KeptHealth", ""}},
        {"Removed", KeptLines{{"Value", "3"}}, std::nullopt, {PrefabOverrideKind::RemovedComponent, "KeptHealth", ""}},
        {"Changed", KeptLines{{"Value", "3"}, {"Armor", "1"}}, KeptLines{{"Value", "5"}, {"Armor", "1"}},
         {PrefabOverrideKind::Field, "KeptHealth", "Value"}},
    };
    for (const Case& revert : cases)
    {
        SCOPED_TRACE(revert.Name);
        std::string text = "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Guard\"\n";
        for (const auto& [property, value] : revert.InPrefab.value_or(KeptLines{}))
            text += "KeptHealth." + property + " = " + value + "\n";
        ECS::World world;
        const ECS::EntityHandle guard =
            PlaceAt(world, WriteAsset(std::string("Kept") + revert.Name + ".prefab", text), 0.0f, 0.0f, 0.0f);
        ASSERT_EQ(KeptHealthOf(world, guard), revert.InPrefab);
        KeepHealth(world, guard, revert.InInstance);
        Editor::UndoRedoService undo;
        const Scene::PrefabOverrideTarget target{guard, revert.Override};

        Editor::RevertPrefabOverridesAsOneStep(world, std::span(&target, 1), &undo, &Notifications(), "Revert");
        EXPECT_EQ(KeptHealthOf(world, guard), revert.InPrefab);
        ASSERT_EQ(undo.GetUndoCount(), 1u);
        undo.Undo();
        EXPECT_EQ(KeptHealthOf(world, guard), revert.InInstance);
        undo.Redo();
        EXPECT_EQ(KeptHealthOf(world, guard), revert.InPrefab);

        if (revert.Override.Kind != PrefabOverrideKind::Field)
            continue;
        ASSERT_TRUE(world.GetUnresolvedComponents().SetPropText(guard, "KeptHealth", "Armor", "2"));
        undo.Undo();
        EXPECT_EQ(KeptHealthOf(world, guard), (KeptLines{{"Value", "5"}, {"Armor", "2"}}));
        undo.Redo();
        EXPECT_EQ(KeptHealthOf(world, guard), (KeptLines{{"Value", "3"}, {"Armor", "2"}}));
    }
}

// The undo of an Apply changes the prefab back, and the instances follow it. The instance that the user applied from
// keeps its own lines, also those with a name that is not clear.
TEST_F(PrefabPlaceTests, TheUndoOfAnApplyKeepsTheLinesOfANameThatIsNotClear)
{
    const ScopedGameModule game;
    (void)game.AddComponent("KeptCombat::KeptHealth");
    (void)game.AddComponent("KeptVehicles::KeptHealth");
    const std::filesystem::path file =
        WriteAsset("KeptApplied.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Guard\"\n");
    ECS::World world;
    const ECS::EntityHandle applier = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    const ECS::EntityHandle follower = PlaceAt(world, file, 4.0f, 0.0f, 0.0f);
    const KeptLines lines{{"Value", "5"}};
    KeepHealth(world, applier, lines);
    Editor::UndoRedoService undo;
    const Scene::PrefabOverrideTarget added{applier,
                                            {Scene::PrefabOverrideKind::AddedComponent, "KeptHealth", ""}};

    Editor::ApplyPrefabOverridesAsOneStep(world, std::span(&added, 1), &undo, &Notifications(), "Apply");
    ASSERT_EQ(undo.GetUndoCount(), 1u) << ReadFileText(file);
    EXPECT_EQ(KeptHealthOf(world, applier), lines);
    EXPECT_EQ(KeptHealthOf(world, follower), lines) << ReadFileText(file);

    undo.Undo();
    EXPECT_EQ(ReadFileText(file).find("KeptHealth"), std::string::npos) << ReadFileText(file);
    EXPECT_EQ(KeptHealthOf(world, applier), lines);
    EXPECT_EQ(KeptHealthOf(world, follower), std::nullopt);
}

// A Revert gives the instance the lines of a name that is not clear. Then the name gets clear, and the lines are a
// component. The undo does not know the component, so it stays, and one Warning says so.
TEST_F(PrefabPlaceTests, TheUndoOfARevertLeavesTheComponentThatAReloadMadeOfItsLines)
{
    const ScopedGameModule game;
    const ECS::Test::RelayoutComponent combat = game.AddComponent("KeptCombat::KeptHealth");
    std::optional<ScopedGameModule> vehicles(std::in_place, "KeptVehiclesGame");
    (void)vehicles->AddComponent("KeptVehicles::KeptHealth");
    const std::filesystem::path file =
        WriteAsset("KeptReloaded.prefab", "[prefab version=1]\n[entity id=\"root\"]\nKeptHealth.Value = 3\n");
    ECS::World world;
    const ECS::EntityHandle guard = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    KeepHealth(world, guard, std::nullopt);
    Editor::UndoRedoService undo;
    const Scene::PrefabOverrideTarget removed{guard,
                                              {Scene::PrefabOverrideKind::RemovedComponent, "KeptHealth", ""}};
    Editor::RevertPrefabOverridesAsOneStep(world, std::span(&removed, 1), &undo, &Notifications(), "Revert");
    ASSERT_EQ(undo.GetUndoCount(), 1u);

    vehicles.reset();
    (void)Scene::ResolveKeptComponents(world);
    ASSERT_EQ(combat.Get(world, guard), std::vector<float>{3.0f});
    std::vector<std::string> warnings;
    {
        const TestLog::ScopedLogCapture capture(&warnings, Logger::LogLevel::Warning);
        undo.Undo();
        Logger::Log::Flush();
    }
    EXPECT_EQ(combat.Get(world, guard), std::vector<float>{3.0f});
    EXPECT_EQ(TestLog::CountLinesContaining(warnings, "The component stays"), 1u);
}

// Armor gets another type while the only instance is deleted. The undo gives the instance the value of the prefab in
// the new type, and no override.
TEST_F(PrefabPlaceTests, ADeletedInstanceFollowsItsPrefabInAFieldThatChangedItsTypeSince)
{
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    using ECS::Test::RelayoutComponent;
    RelayoutComponent stats = RelayoutComponent::OfAModule("PrefabRetyped", {{"Health"}, {"Armor"}});
    const std::filesystem::path file =
        WriteAsset("Retyped.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                     "PrefabRetyped.Health = 10\nPrefabRetyped.Armor = 5\n");
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    Editor::UndoRedoService undo;
    undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete", &world, &Notifications(),
                                                                 std::vector<ECS::EntityHandle>{root}));
    stats.Relayout(world, {{"Health"}, {"Armor", 0.0f, ECS::FieldTypeId::Int32}}, &Scene::MigrateLayoutKeepingValues);
    (void)Scene::ResolveKeptComponents(world);

    undo.Undo();
    const std::vector<float> values = stats.Get(world, root);
    ASSERT_EQ(values.size(), 2u);
    EXPECT_EQ(values[0], 10.0f);
    EXPECT_EQ(std::bit_cast<std::int32_t>(values[1]), 5);
    EXPECT_FALSE(InspectorRegistry::Get().QueryComponentOverrides(world, root, stats.Id()).Overridden);
}

// Design 4.4 item 4: Revert on the row gives the field the prefab's value in one undo step; an entry for a
// field that is not in the prefab is refused with the design's words and records no step.
TEST_F(PrefabPlaceTests, TheRowMenuRevertsAFieldAndAStaleOverrideIsRefusedWithANotice)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    world.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = 2.0f;
    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, lid);
    const ECS::ComponentTypeId probeType = ECS::GetComponentTypeId<Components::ReflectionProbe>();

    Editor::UndoRedoService undo;
    Editor::SceneDocumentManager document;
    document.SetWorld(&world);
    document.SetUndoRedoService(&undo);
    document.SetChangeNotifications(&Notifications());
    document.MarkClean();
    std::vector<OverrideMenuEntry> menu = OverrideMenuOf(world, lid, probeType, "Intensity", undo);
    ASSERT_EQ(menu.size(), 2u);
    menu[1].Run();
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_FLOAT_EQ(IntensityOf(world, lid), 1.0f);
    EXPECT_TRUE(document.IsDirty());
    EXPECT_FALSE(InspectorRegistry::Get().QueryComponentOverrides(world, lid, probeType).Overridden);
    undo.Undo();
    EXPECT_FLOAT_EQ(IntensityOf(world, lid), 2.0f);
    EXPECT_FALSE(document.IsDirty());
    undo.Redo();
    document.MarkClean();
    undo.Undo();
    EXPECT_TRUE(document.IsDirty());
    undo.Redo();
    EXPECT_FALSE(document.IsDirty());
    undo.Undo();
    document.MarkClean();

    menu = OverrideMenuOf(world, lid, probeType, "Intensity", undo);
    ASSERT_EQ(menu.size(), 2u);
    constexpr std::string_view kProbeless = "[prefab version=1]\n"
                                            "[entity id=\"root\"]\n"
                                            "[entity id=\"lid\" parent=\"root\"]\n"
                                            "Name.value = \"Lid\"\n";
    std::string error;
    const Scene::PrefabFileText probeless{file, std::string(kProbeless)};
    ASSERT_TRUE(Scene::WritePrefabFileTexts(std::span(&probeless, 1), error)) << error;
    Editor::TestStubs::LastSceneViewNotice().clear();
    const std::size_t steps = undo.GetUndoCount();
    menu[1].Run();
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), "Reflection Probe Intensity is not in the prefab.");
    EXPECT_EQ(undo.GetUndoCount(), steps);
    EXPECT_FALSE(document.IsDirty());
}

// Design 2.6: a field set back to the prefab's value at a commit keeps a record, so its row keeps the mark, the
// bar and the Overrides list count it, and the row menu offers the revert. The revert drops the record in one
// undo step, and the undo gives the record back.
TEST_F(PrefabPlaceTests, AFieldSetBackToThePrefabValueStaysAnOverrideUntilTheRowMenuRevertsIt)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    const ECS::ComponentTypeId probeType = ECS::GetComponentTypeId<Components::ReflectionProbe>();
    world.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = 2.0f;
    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, lid);
    ASSERT_TRUE(InspectorRegistry::Get().QueryComponentOverrides(world, lid, probeType).IsFieldOverridden("Intensity"));
    world.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = 1.0f;
    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, lid);

    EXPECT_TRUE(InspectorRegistry::Get().QueryComponentOverrides(world, lid, probeType).IsFieldOverridden("Intensity"));
    UIElement parent{"div"};
    InspectorContext context;
    context.Parent = &parent;
    context.World = &world;
    context.Entity = lid;
    ASSERT_TRUE(RenderDefaultComponentInspector(context, probeType));
    const UIElement* intensity = FindFieldRow(parent, "Intensity");
    ASSERT_NE(intensity, nullptr);
    EXPECT_TRUE(HasOverrideMark(*intensity));
    EXPECT_EQ(Editor::PrefabOverridesListModel::Count(world, lid, {}).Overrides, 1u);
    Editor::PrefabBar bar(world, lid, &Notifications(), nullptr, {}, {}, {}, {});
    EXPECT_EQ(EntityCountText(bar), "1 override on Lid");

    Editor::UndoRedoService undo;
    const std::vector<OverrideMenuEntry> menu = OverrideMenuOf(world, lid, probeType, "Intensity", undo);
    ASSERT_EQ(LabelsOf(menu), (std::vector<std::string>{"Apply to prefab 'Probe'", "Revert to prefab value"}));
    menu[1].Run();
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_FLOAT_EQ(IntensityOf(world, lid), 1.0f);
    EXPECT_FALSE(InspectorRegistry::Get().QueryComponentOverrides(world, lid, probeType).Overridden);
    EXPECT_EQ(EntityCountText(bar), "No overrides");
    undo.Undo();
    EXPECT_TRUE(InspectorRegistry::Get().QueryComponentOverrides(world, lid, probeType).IsFieldOverridden("Intensity"));
    undo.Redo();
    EXPECT_FALSE(InspectorRegistry::Get().QueryComponentOverrides(world, lid, probeType).Overridden);
}

namespace
{

// A frame whose beam holds a shear.
constexpr std::string_view kShearedFramePrefab =
    "[prefab version=1]\n"
    "[entity id=\"root\"]\n"
    "Name.value = \"Frame\"\n"
    "[entity id=\"beam\" parent=\"root\"]\n"
    "Name.value = \"Beam\"\n"
    "Transform.position = (0, 1, 0)\n"
    "Transform.basis = (1.4142135, 0.70710677, 0, -1.4142135, 0.70710677, 0, 0, 0, 1)\n";

// Gives the beam at the frame's position a turn of 30 degrees about +Z with the scale (1, 1, 1): a rotation and a
// scale in the place of the prefab's shear.
void TurnBeam(ECS::World& world, ECS::EntityHandle beam)
{
    *world.GetComponentForWrite<Components::Transform>(beam) = Components::Transform::FromTRS(
        Mathematics::WorldPosition{0.0, 1.0, 0.0},
        Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3{0.0f, 0.0f, 1.0f}, Mathematics::ToRadians(30.0f)),
        Mathematics::Vector3{1.0f, 1.0f, 1.0f});
}

// The rotation and the scale overrides of `beam`.
std::vector<Scene::PrefabOverrideTarget> RotationAndScaleOf(ECS::EntityHandle beam)
{
    return {{beam, {Scene::PrefabOverrideKind::Field, "Transform", "rotation"}},
            {beam, {Scene::PrefabOverrideKind::Field, "Transform", "scale"}}};
}

// The count of `targets` that have a record; the records stay as they are.
std::size_t CountRecords(ECS::World& world, std::span<const Scene::PrefabOverrideTarget> targets)
{
    const std::vector<Scene::PrefabOverrideTarget> held = Scene::ForgetPrefabOverrides(world, targets);
    Scene::RecordPrefabOverrides(world, held);
    return held.size();
}

} // namespace

// The undo of an Apply or a Revert of a Transform field across the two forms gives back the record of each field of
// the form, and the redo drops them again: the step drops the records of the rotation and the scale, not only of the
// rotation that it names.
TEST_F(PrefabPlaceTests, TheUndoOfAnApplyOrARevertAcrossTheTwoFormsGivesBackTheRecordOfEachFieldOfTheForm)
{
    const std::filesystem::path file = WriteAsset("ShearedFrame.prefab", kShearedFramePrefab);
    ECS::World world;
    const ECS::EntityHandle applier = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    const ECS::EntityHandle reverter = PlaceAt(world, file, 4.0f, 0.0f, 0.0f);
    ASSERT_TRUE(applier.IsValid() && reverter.IsValid());
    Editor::UndoRedoService undo;

    const ECS::EntityHandle revertedBeam = FindChild(world, reverter);
    TurnBeam(world, revertedBeam);
    const std::vector<Scene::PrefabOverrideTarget> revertedForm = RotationAndScaleOf(revertedBeam);
    ASSERT_EQ(Scene::RecordPrefabOverrides(world, revertedForm).size(), 2u);
    Editor::RevertPrefabOverridesAsOneStep(world, std::span(revertedForm).first(1), &undo, &Notifications(), "Revert");
    EXPECT_EQ(CountRecords(world, revertedForm), 0u);
    undo.Undo();
    EXPECT_EQ(CountRecords(world, revertedForm), 2u) << "the undo of the revert";
    undo.Redo();
    EXPECT_EQ(CountRecords(world, revertedForm), 0u) << "the redo of the revert";
    undo.Undo();

    const ECS::EntityHandle applierBeam = FindChild(world, applier);
    TurnBeam(world, applierBeam);
    const std::vector<Scene::PrefabOverrideTarget> appliedForm = RotationAndScaleOf(applierBeam);
    ASSERT_EQ(Scene::RecordPrefabOverrides(world, appliedForm).size(), 2u);
    Editor::ApplyPrefabOverridesAsOneStep(world, std::span(appliedForm).first(1), &undo, &Notifications(), "Apply");
    ASSERT_NE(ReadFileText(file).find("Transform.rotation = "), std::string::npos) << ReadFileText(file);
    EXPECT_EQ(CountRecords(world, appliedForm), 0u);
    undo.Undo();
    EXPECT_EQ(ReadFileText(file), std::string(kShearedFramePrefab));
    EXPECT_EQ(CountRecords(world, appliedForm), 2u) << "the undo of the apply";
    undo.Redo();
    EXPECT_EQ(CountRecords(world, appliedForm), 0u) << "the redo of the apply";
}

// Design 2.6: the record a commit writes joins the commit's undo step, so two undos give back the state before two
// edits, and two redos give the record back.
TEST_F(PrefabPlaceTests, TwoUndosOfInspectorEditsLeaveNoOverrideAndTwoRedosGiveTheRecordBack)
{
    Editor::UndoRedoService undo;
    Editor::RegisterPrefabEditor(Notifications(), &undo, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    CommitIntensity(world, lid, undo, 2.0f);
    ASSERT_TRUE(IsIntensityOverridden(world, lid));
    CommitIntensity(world, lid, undo, 1.0f);
    ASSERT_TRUE(IsIntensityOverridden(world, lid)) << "a field set back to the prefab's value keeps its record";
    ASSERT_EQ(undo.GetUndoCount(), 2u);

    undo.Undo();
    EXPECT_FLOAT_EQ(IntensityOf(world, lid), 2.0f);
    EXPECT_TRUE(IsIntensityOverridden(world, lid));
    undo.Undo();
    EXPECT_FLOAT_EQ(IntensityOf(world, lid), 1.0f);
    EXPECT_FALSE(IsIntensityOverridden(world, lid)) << "two undos give back the state before the two edits";
    undo.Redo();
    undo.Redo();
    EXPECT_FLOAT_EQ(IntensityOf(world, lid), 1.0f);
    EXPECT_TRUE(IsIntensityOverridden(world, lid)) << "the redo gives the record back";
}

// The Overrides list row of a field that keeps its record at the prefab's value says that the two values are the same.
TEST_F(PrefabPlaceTests, TheOverridesListRowOfAFieldSetBackSaysItIsTheSameAsThePrefab)
{
    Editor::UndoRedoService undo;
    Editor::RegisterPrefabEditor(Notifications(), &undo, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    CommitIntensity(world, lid, undo, 2.0f);
    ASSERT_TRUE(IsIntensityOverridden(world, lid));
    CommitIntensity(world, lid, undo, 1.0f);

    const Editor::PrefabOverridesListModel model = Editor::PrefabOverridesListModel::Describe(world, lid, {});
    ASSERT_EQ(model.Groups.size(), 1u);
    ASSERT_EQ(model.Groups[0].Rows.size(), 1u);
    const Editor::PrefabOverrideRow& row = model.Groups[0].Rows[0];
    EXPECT_EQ(row.Label, "Reflection Probe: Intensity");
    EXPECT_EQ(row.PrefabValue, "1");
    EXPECT_TRUE(row.SameAsPrefab);
}

// An interactive edit that changes no value pushes no undo step, so it gives no record and keeps the redo.
TEST_F(PrefabPlaceTests, AnInteractiveEditThatChangesNoValueGivesNoRecordAndKeepsTheRedo)
{
    Editor::UndoRedoService undo;
    Editor::RegisterPrefabEditor(Notifications(), &undo, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    CommitIntensity(world, lid, undo, 2.0f);
    ASSERT_TRUE(IsIntensityOverridden(world, lid));
    CommitIntensity(world, lid, undo, 3.0f);
    undo.Undo();
    ASSERT_TRUE(IsIntensityOverridden(world, lid));

    CommitIntensity(world, lid, undo, 2.0f);
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_EQ(undo.GetRedoCount(), 1u);
    world.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = 1.0f;
    Notifications().NotifyComponentChanged({&world, lid, ECS::GetComponentTypeId<Components::ReflectionProbe>(),
                                            Editor::EditorChangeNotifications::ChangeKind::UndoRedo});
    EXPECT_FALSE(IsIntensityOverridden(world, lid)) << "the commit that changed nothing gave no record";
}

// One Inspector commit of several entities pushes one step and announces each entity: each one gets its record.
TEST_F(PrefabPlaceTests, AMultiEntityCommitGivesARecordToEachEntity)
{
    Editor::UndoRedoService undo;
    Editor::RegisterPrefabEditor(Notifications(), &undo, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle first = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    const ECS::EntityHandle second = PlaceAt(world, file, 4.0f, 0.0f, 0.0f);
    ASSERT_TRUE(first.IsValid() && second.IsValid());
    const ECS::EntityHandle firstLid = FindChild(world, first);
    const ECS::EntityHandle secondLid = FindChild(world, second);
    const ECS::ComponentTypeId probeType = ECS::GetComponentTypeId<Components::ReflectionProbe>();
    for (const float intensity : {2.0f, 1.0f})
    {
        ASSERT_EQ(IsIntensityOverridden(world, firstLid), intensity == 1.0f);
        ASSERT_EQ(IsIntensityOverridden(world, secondLid), intensity == 1.0f);
        const std::vector<ECS::EntityHandle> lids = {firstLid, secondLid};
        auto edit = undo.BeginInteractiveEdit(
            "Set Intensity",
            Editor::MultiEntityUndo::MakeComponentSnapshotTarget(&world, lids, probeType, &Notifications()));
        world.GetComponentForWrite<Components::ReflectionProbe>(firstLid)->Intensity = intensity;
        world.GetComponentForWrite<Components::ReflectionProbe>(secondLid)->Intensity = intensity;
        edit.Commit();
    }
    EXPECT_TRUE(IsIntensityOverridden(world, firstLid));
    EXPECT_TRUE(IsIntensityOverridden(world, secondLid)) << "the second entity of the commit keeps its record";
    EXPECT_EQ(undo.GetUndoCount(), 2u);
}

// A commit outside the undo history (a custom inspector's toggle, the Inspector header's rename) has no step to
// join, so a field set back to the prefab's value keeps its record with no step.
TEST_F(PrefabPlaceTests, ACommitOutsideTheUndoHistoryKeepsTheRecordOfAFieldSetBack)
{
    Editor::UndoRedoService undo;
    Editor::RegisterPrefabEditor(Notifications(), &undo, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    CommitIntensityOutsideTheUndoHistory(world, lid, 2.0f);
    ASSERT_TRUE(IsIntensityOverridden(world, lid));
    CommitIntensityOutsideTheUndoHistory(world, lid, 1.0f);

    EXPECT_TRUE(IsIntensityOverridden(world, lid)) << "a field set back to the prefab's value keeps its record";
    EXPECT_EQ(undo.GetUndoCount(), 0u);
}

// A step that announces no component change (the Hierarchy's selection) is not the step of a later commit outside
// the undo history, so the undo of that step keeps the commit's record.
TEST_F(PrefabPlaceTests, TheUndoOfASelectionStepKeepsTheRecordOfALaterCommitOutsideTheUndoHistory)
{
    Editor::UndoRedoService undo;
    Editor::RegisterPrefabEditor(Notifications(), &undo, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    CommitIntensity(world, lid, undo, 2.0f);
    ASSERT_TRUE(IsIntensityOverridden(world, lid));
    undo.Execute(std::make_unique<SelectionStep>());
    CommitIntensityOutsideTheUndoHistory(world, lid, 1.0f);
    ASSERT_TRUE(IsIntensityOverridden(world, lid));
    ASSERT_EQ(undo.GetUndoCount(), 2u);
    EXPECT_STREQ(UndoStepAt(undo, 1).GetTypeName(), "Command") << "the selection step holds only the selection";

    undo.Undo();
    EXPECT_FLOAT_EQ(IntensityOf(world, lid), 1.0f);
    EXPECT_TRUE(IsIntensityOverridden(world, lid)) << "the undo of the selection keeps the record";
}

// A cancelled edit restores the value it started from and pushes no step, so it gives no record: the undo of the
// commit before it leaves no override.
TEST_F(PrefabPlaceTests, ACancelledEditGivesNoRecord)
{
    Editor::UndoRedoService undo;
    Editor::RegisterPrefabEditor(Notifications(), &undo, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    CommitIntensity(world, lid, undo, 2.0f);
    ASSERT_TRUE(IsIntensityOverridden(world, lid));
    {
        auto edit = undo.BeginInteractiveEdit(
            "Set Intensity", Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
                                 &world, {lid}, ECS::GetComponentTypeId<Components::ReflectionProbe>(),
                                 &Notifications()));
        world.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = 3.0f;
        edit.Cancel();
    }
    ASSERT_EQ(undo.GetUndoCount(), 1u);

    undo.Undo();
    EXPECT_FLOAT_EQ(IntensityOf(world, lid), 1.0f);
    EXPECT_FALSE(IsIntensityOverridden(world, lid)) << "the cancelled edit gave no record";
}

// The Hierarchy rename pushes its step, then announces the Name commit: the record of the name set back joins that
// step, so the undo of both renames leaves no override.
TEST_F(PrefabPlaceTests, TwoUndosOfAHierarchyRenameSetBackLeaveNoOverride)
{
    Editor::UndoRedoService undo;
    Editor::RegisterPrefabEditor(Notifications(), &undo, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    ASSERT_TRUE(Editor::CommitEntityRename(world, lid, "Top", &undo, &Notifications()));
    ASSERT_TRUE(IsNameOverridden(world, lid));
    ASSERT_TRUE(Editor::CommitEntityRename(world, lid, "Lid", &undo, &Notifications()));
    ASSERT_TRUE(IsNameOverridden(world, lid)) << "the name set back keeps its record";
    ASSERT_EQ(undo.GetUndoCount(), 2u);

    undo.Undo();
    undo.Undo();
    EXPECT_EQ(world.GetComponent<Components::Name>(lid)->View(), "Lid");
    EXPECT_FALSE(IsNameOverridden(world, lid)) << "the record left with the rename's step";
}

// Overrides the intensity of a part of a prefab instance, sets it back with `setBack`, and undoes both steps. The record
// of the value set back must join the step of `setBack`, or it stays after the undo.
class OverrideSetBackTests : public PrefabPlaceTests
{
  protected:
    using SetBack = std::function<bool(ECS::World&, ECS::EntityHandle, Editor::UndoRedoService&)>;

    void ExpectTwoUndosLeaveNoOverride(const SetBack& setBack)
    {
        Editor::UndoRedoService undo;
        Editor::RegisterPrefabEditor(Notifications(), &undo, nullptr, {}, {});
        const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
        ECS::World world;
        const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
        ASSERT_TRUE(root.IsValid());
        const ECS::EntityHandle lid = FindChild(world, root);
        ASSERT_TRUE(world.CaptureComponentBytes(lid, kProbe, m_Values));
        m_Settings = {"Setting 1", Editor::ReadComponentSettings(world, lid, kProbe)};
        CommitIntensity(world, lid, undo, 2.0f);
        ASSERT_TRUE(IsIntensityOverridden(world, lid));
        ASSERT_TRUE(setBack(world, lid, undo)) << m_Error;
        ASSERT_FLOAT_EQ(IntensityOf(world, lid), 1.0f);
        ASSERT_TRUE(IsIntensityOverridden(world, lid)) << "the value set back keeps its record";
        ASSERT_EQ(undo.GetUndoCount(), 2u);

        undo.Undo();
        undo.Undo();
        EXPECT_FLOAT_EQ(IntensityOf(world, lid), 1.0f);
        EXPECT_FALSE(IsIntensityOverridden(world, lid)) << "the record stayed after the undo";
    }

    static constexpr ECS::ComponentTypeId kProbe = ECS::GetComponentTypeId<Components::ReflectionProbe>();
    std::vector<std::uint8_t> m_Values; // of the part before the override
    Editor::ComponentSettings m_Settings;
    std::string m_Error;
};

TEST_F(OverrideSetBackTests, TwoUndosOfAPasteLeaveNoOverride)
{
    ExpectTwoUndosLeaveNoOverride(
        [this](ECS::World& world, ECS::EntityHandle lid, Editor::UndoRedoService& undo)
        {
            const Editor::ComponentPasteResult paste = Editor::CommitComponentPaste(
                world, &undo, &Notifications(), lid, "Paste", {{kProbe, m_Values}}, nullptr, nullptr);
            m_Error = paste.Notice;
            return paste.Pasted;
        });
}

TEST_F(OverrideSetBackTests, TwoUndosOfAResetLeaveNoOverride)
{
    ExpectTwoUndosLeaveNoOverride(
        [this](ECS::World& world, ECS::EntityHandle lid, Editor::UndoRedoService& undo)
        { return Editor::ResetComponentValues(world, lid, kProbe, m_Values, nullptr, &undo, &Notifications(), m_Error); });
}

TEST_F(OverrideSetBackTests, TwoUndosOfRestoredSettingsLeaveNoOverride)
{
    ExpectTwoUndosLeaveNoOverride(
        [this](ECS::World& world, ECS::EntityHandle lid, Editor::UndoRedoService& undo) {
            return Editor::RestoreComponentSettings(world, lid, kProbe, m_Settings, nullptr, &undo, &Notifications(),
                                                    m_Error);
        });
}

// A command run by Execute that announces its own commit: the record of the field set back joins the command's
// step, so the undo of that step and the step before it leaves no override.
TEST_F(PrefabPlaceTests, TheRecordOfACommitAnnouncedByAnExecutedCommandJoinsItsStep)
{
    Editor::UndoRedoService undo;
    Editor::RegisterPrefabEditor(Notifications(), &undo, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    CommitIntensity(world, lid, undo, 2.0f);
    ASSERT_TRUE(IsIntensityOverridden(world, lid));
    undo.Execute(std::make_unique<IntensityCommand>(world, lid, 2.0f, 1.0f));
    ASSERT_TRUE(IsIntensityOverridden(world, lid)) << "the field set back keeps its record";
    ASSERT_EQ(undo.GetUndoCount(), 2u) << "the record joins the command's step";

    undo.Undo();
    EXPECT_FLOAT_EQ(IntensityOf(world, lid), 2.0f);
    undo.Undo();
    EXPECT_FLOAT_EQ(IntensityOf(world, lid), 1.0f);
    EXPECT_FALSE(IsIntensityOverridden(world, lid)) << "the record left with the command's step";
}

// A commit announced while Undo runs a command writes no record: the undo puts back a value, it makes no edit.
TEST_F(PrefabPlaceTests, ACommitAnnouncedDuringAnUndoWritesNoRecord)
{
    Editor::UndoRedoService undo;
    Editor::RegisterPrefabEditor(Notifications(), &undo, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    ASSERT_FALSE(IsIntensityOverridden(world, lid));
    undo.Execute(std::make_unique<IntensityCommand>(world, lid, 1.0f, 2.0f));
    ASSERT_TRUE(IsIntensityOverridden(world, lid));

    undo.Undo();
    EXPECT_FLOAT_EQ(IntensityOf(world, lid), 1.0f);
    EXPECT_FALSE(IsIntensityOverridden(world, lid)) << "the undo wrote a record";
}

// Design 2.6: a commit in Play writes no record, so a field the game changed and Stop restores is no override.
TEST_F(PrefabPlaceTests, ACommitInPlayLeavesNoOverrideAfterStop)
{
    const auto playing = std::make_shared<bool>(true);
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, [playing]() { return *playing; }, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    const ECS::ComponentTypeId probeType = ECS::GetComponentTypeId<Components::ReflectionProbe>();
    world.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = 2.0f;
    Notifications().NotifyComponentChanged(
        {&world, lid, probeType, Editor::EditorChangeNotifications::ChangeKind::UndoRedo});
    ASSERT_TRUE(IsIntensityOverridden(world, lid)) << "the game changed the field";
    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, lid);

    world.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = 1.0f;
    Notifications().NotifyComponentChanged(
        {&world, lid, probeType, Editor::EditorChangeNotifications::ChangeKind::UndoRedo});
    *playing = false;
    EXPECT_FALSE(InspectorRegistry::Get().QueryComponentOverrides(world, lid, probeType).Overridden)
        << "a Play session leaves no override in the edit world";
}

// Design 2.6: Apply drops the record of the applied field in its undo step, and the undo gives the record back.
TEST_F(PrefabPlaceTests, TheUndoOfAnApplyGivesTheRecordBack)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::UndoRedoService undo;
    Editor::RegisterPrefabEditor(Notifications(), &undo, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    const ECS::ComponentTypeId probeType = ECS::GetComponentTypeId<Components::ReflectionProbe>();
    CommitIntensity(world, lid, undo, 2.0f);
    ASSERT_TRUE(IsIntensityOverridden(world, lid));
    CommitIntensity(world, lid, undo, 1.0f);
    ASSERT_TRUE(IsIntensityOverridden(world, lid));
    const std::size_t steps = undo.GetUndoCount();

    const std::vector<OverrideMenuEntry> menu = OverrideMenuOf(world, lid, probeType, "Intensity", undo);
    ASSERT_EQ(LabelsOf(menu), (std::vector<std::string>{"Apply to prefab 'Probe'", "Revert to prefab value"}));
    menu[0].Run();
    EXPECT_EQ(undo.GetUndoCount(), steps + 1);
    EXPECT_FALSE(InspectorRegistry::Get().QueryComponentOverrides(world, lid, probeType).Overridden)
        << "the prefab holds the value";
    undo.Undo();
    EXPECT_TRUE(IsIntensityOverridden(world, lid)) << "the undo gives the record back";
    undo.Redo();
    EXPECT_FALSE(InspectorRegistry::Get().QueryComponentOverrides(world, lid, probeType).Overridden);
}

// Apply and Revert edit the edit world and the prefab file, so the menus offer nothing in Play mode.
TEST_F(PrefabPlaceTests, TheOverrideMenuIsEmptyInPlayMode)
{
    UIRegistration::RegisterBuiltInControls();
    const auto playing = std::make_shared<bool>(true);
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, [playing]() { return *playing; }, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    world.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = 2.0f;
    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, lid);
    const ECS::ComponentTypeId probeType = ECS::GetComponentTypeId<Components::ReflectionProbe>();

    Editor::UndoRedoService undo;
    EXPECT_TRUE(OverrideMenuOf(world, lid, probeType, "Intensity", undo).empty());
    *playing = false;
    EXPECT_EQ(OverrideMenuOf(world, lid, probeType, "Intensity", undo).size(), 2u);
}

// Design 4.4: an added component's header applies it to the prefab, which gives it to every instance, and
// reverts it off the instance; each one undo step.
TEST_F(PrefabPlaceTests, TheHeaderMenuOfAnAddedComponentAppliesItToThePrefabOrRemovesItFromTheInstance)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle first = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    const ECS::EntityHandle second = PlaceAt(world, file, 4.0f, 0.0f, 0.0f);
    ASSERT_TRUE(first.IsValid() && second.IsValid());
    world.AddComponentImmediate(first, Components::ReflectionProbe{});
    Editor::NotifyWorldStructure(&Notifications(), &world);
    const ECS::ComponentTypeId probeType = ECS::GetComponentTypeId<Components::ReflectionProbe>();

    Editor::UndoRedoService undo;
    std::vector<OverrideMenuEntry> menu = OverrideMenuOf(world, first, probeType, "", undo);
    ASSERT_EQ(LabelsOf(menu), (std::vector<std::string>{"Apply to prefab 'Probe'", "Remove Reflection Probe from instance"}));
    menu[0].Run();
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_TRUE(world.HasComponent<Components::ReflectionProbe>(second));
    EXPECT_FALSE(InspectorRegistry::Get().QueryComponentOverrides(world, first, probeType).Overridden);
    undo.Undo();
    EXPECT_FALSE(world.HasComponent<Components::ReflectionProbe>(second));
    EXPECT_TRUE(world.HasComponent<Components::ReflectionProbe>(first)) << "the applier keeps its component";

    menu = OverrideMenuOf(world, first, probeType, "", undo);
    ASSERT_EQ(menu.size(), 2u);
    menu[1].Run();
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_FALSE(world.HasComponent<Components::ReflectionProbe>(first));
    undo.Undo();
    EXPECT_TRUE(world.HasComponent<Components::ReflectionProbe>(first));
}

// Design 4.4: a removed component's header restores it with the prefab's values, or applies the removal to
// the prefab, which removes it from every instance; each one undo step.
TEST_F(PrefabPlaceTests, TheHeaderMenuOfARemovedComponentRestoresItOrAppliesTheRemovalToThePrefab)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const ECS::EntityHandle first = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    const ECS::EntityHandle second = PlaceAt(world, file, 4.0f, 0.0f, 0.0f);
    ASSERT_TRUE(first.IsValid() && second.IsValid());
    const ECS::EntityHandle firstLid = FindChild(world, first);
    const ECS::EntityHandle secondLid = FindChild(world, second);
    world.RemoveComponentImmediate<Components::ReflectionProbe>(firstLid);
    Editor::NotifyWorldStructure(&Notifications(), &world);
    const ECS::ComponentTypeId probeType = ECS::GetComponentTypeId<Components::ReflectionProbe>();

    Editor::UndoRedoService undo;
    std::vector<OverrideMenuEntry> menu = OverrideMenuOf(world, firstLid, probeType, "", undo);
    ASSERT_EQ(LabelsOf(menu), (std::vector<std::string>{"Restore Reflection Probe", "Apply to prefab 'Probe'"}));
    menu[0].Run();
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_FLOAT_EQ(IntensityOf(world, firstLid), 1.0f);
    undo.Undo();
    EXPECT_FALSE(world.HasComponent<Components::ReflectionProbe>(firstLid));

    menu = OverrideMenuOf(world, firstLid, probeType, "", undo);
    ASSERT_EQ(menu.size(), 2u);
    menu[1].Run();
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_FALSE(world.HasComponent<Components::ReflectionProbe>(secondLid));
    EXPECT_EQ(ReadFileText(file).find("ReflectionProbe"), std::string::npos) << ReadFileText(file);
    undo.Undo();
    EXPECT_FLOAT_EQ(IntensityOf(world, secondLid), 1.0f);
    EXPECT_FALSE(world.HasComponent<Components::ReflectionProbe>(firstLid)) << "the applier keeps its removal";
}

namespace
{

// A prefab with two children that each carry a reflection probe.
constexpr std::string_view kTwoProbePrefab = "[prefab version=1]\n"
                                             "[entity id=\"root\"]\n"
                                             "[entity id=\"lid\" parent=\"root\"]\n"
                                             "Name.value = \"Lid\"\n"
                                             "Transform.position = (0, 0, 0)\n"
                                             "ReflectionProbe.Intensity = 1\n"
                                             "[entity id=\"base\" parent=\"root\"]\n"
                                             "Name.value = \"Base\"\n"
                                             "ReflectionProbe.Intensity = 1\n";

// The instance the Overrides list tests read: the root named "Crate (2)" adds a probe, Lid changes its
// probe's intensity to 2 and Base removes its probe.
struct ListedInstance
{
    ECS::EntityHandle Root;
    ECS::EntityHandle Lid;
    ECS::EntityHandle Base;
};

ListedInstance OverrideThreeWays(ECS::World& world, ECS::EntityHandle root)
{
    ListedInstance instance{root, {}, {}};
    for (const ECS::EntityHandle child : Components::ChildrenOf(world, root))
    {
        const auto* name = world.GetComponent<Components::Name>(child);
        (name && name->View() == "Lid" ? instance.Lid : instance.Base) = child;
    }
    SetName(world, root, "Crate (2)");
    world.AddComponentImmediate(root, Components::ReflectionProbe{});
    world.GetComponentForWrite<Components::ReflectionProbe>(instance.Lid)->Intensity = 2.0f;
    world.RemoveComponentImmediate<Components::ReflectionProbe>(instance.Base);
    Editor::NotifyWorldStructure(&Notifications(), &world);
    return instance;
}

// The shown text of each group header and row of the Overrides list under `element`, in order.
void CollectListLines(const UIElement& element, std::vector<std::string>& out)
{
    if (element.HasClass("prefab-override-group") || element.HasClass("prefab-override-row"))
    {
        out.push_back(ShownText(element));
        return;
    }
    for (const auto& child : element.GetChildren())
        CollectListLines(*child, out);
}

// The actions of a row that a user sees: the children of `actions` without the hidden class.
std::vector<UIElement*> ShownActions(const UIElement& actions)
{
    std::vector<UIElement*> shown;
    for (const auto& child : actions.GetChildren())
        if (!child->HasClass("hidden"))
            shown.push_back(child.get());
    return shown;
}

Editor::PrefabOverridesList* OverridesListOf(UIElement& bar)
{
    for (const auto& child : bar.GetChildren())
        if (auto* list = dynamic_cast<Editor::PrefabOverridesList*>(child.get()))
            return list;
    return nullptr;
}

} // namespace

namespace
{

// The rows of the Overrides list under `element`, in order.
void CollectListRows(UIElement& element, std::vector<UIElement*>& out)
{
    if (element.HasClass("prefab-override-row"))
    {
        out.push_back(&element);
        return;
    }
    for (const auto& child : element.GetChildren())
        CollectListRows(*child, out);
}

// The actions of `row` that a user sees, in their order in the row.
std::vector<UIElement*> ShownRowActions(UIElement& row)
{
    for (const auto& child : row.GetChildren())
        if (child->HasClass("prefab-override-actions"))
            return ShownActions(*child);
    return {};
}

// Opens `sceneText` in `document` over `world` and returns the root of its one prefab instance.
ECS::EntityHandle OpenSceneWithOneInstance(Editor::SceneDocumentManager& document, ECS::World& world,
                                           const std::filesystem::path& scene)
{
    document.SetWorld(&world);
    if (!document.OpenSceneReplace(scene))
        return {};
    ECS::EntityHandle root;
    world.Query<ECS::Read<Components::PrefabInstance>>().Each(
        [&root](ECS::EntityHandle entity, const Components::PrefabInstance&) { root = entity; });
    return root;
}

// A scene line for the scene file `name` in the test folder `folder`: one Crate instance and `overrides`.
std::string YardScene(const std::filesystem::path& folder, std::string_view overrides)
{
    return "[scene name=\"Yard\" version=1]\n[resource id=\"p\" path=\"" + folder.filename().generic_string() +
           "/Crate.prefab\"]\n[prefab id=\"crate\" source=\"p\"]\n" + std::string(overrides);
}

void MoveTo(ECS::World& world, ECS::EntityHandle entity, const Vector3& position, const Quaternion& rotation)
{
    auto* transform = world.GetComponentForWrite<Components::Transform>(entity);
    *transform = Components::Transform::FromTRS(Mathematics::WorldPosition::FromVector3(position), rotation,
                                                transform->GetScale());
}

} // namespace

// A click on the dot of the Inspector switches the probe of the lid off. After a save and an open it has the values of the
// prefab.
TEST_F(PrefabPlaceTests, AComponentThatTheInspectorSwitchedOffKeepsItsValuesThroughASaveAndAnOpen)
{
    const std::filesystem::path crate =
        WriteAsset("Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"lid\" parent=\"root\"]\n"
                                   "ReflectionProbe.Intensity = 3\n");
    const ECS::ComponentTypeId probe = ECS::GetComponentTypeId<Components::ReflectionProbe>();
    ECS::World world;
    const ECS::EntityHandle lid = Components::ChildrenOf(world, PlaceAt(world, crate, 0.0f, 0.0f, 0.0f)).front();
    Editor::CommitComponentEnabledToggle(world, nullptr, &Notifications(), lid, {}, probe, "Reflection Probe", false);
    SaveScene(world, "Yard.scene");

    ECS::World opened;
    Editor::SceneDocumentManager document;
    const ECS::EntityHandle root = OpenSceneWithOneInstance(document, opened, m_Folder / "Yard.scene");
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle openedLid = Components::ChildrenOf(opened, root).front();
    EXPECT_FALSE(opened.IsComponentEnabled(openedLid, probe));
    EXPECT_FLOAT_EQ(IntensityOf(opened, openedLid), 3.0f);
}

// The second component changes the name that the first one has in a file, and an override names its component by it.
TEST_F(PrefabPlaceTests, AnOverrideKeepsItsMarkWhenAnotherComponentTakesTheSameShortName)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const GameEngine::TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent tank = game.AddComponent("PlaceCombat::PlaceTank");
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, WriteAsset("Probe.prefab", kProbePrefab), 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    ASSERT_TRUE(tank.Set(world, root, {1.0f}));
    Editor::NotifyWorldStructure(&Notifications(), &world);
    ASSERT_EQ(InspectorRegistry::Get().QueryComponentOverrides(world, root, tank.Id()).Badge, "Added");

    (void)game.AddComponent("PlaceVehicles::PlaceTank");
    EXPECT_EQ(InspectorRegistry::Get().QueryComponentOverrides(world, root, tank.Id()).Badge, "Added");
}

TEST_F(PrefabPlaceTests, TheOverridesListShowsTheNamespaceOfAComponentThatSharesItsName)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const GameEngine::TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent pool = game.AddComponent("PlaceCombat::PlacePool");
    (void)game.AddComponent("PlaceVehicles::PlacePool");
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, WriteAsset("Probe.prefab", kProbePrefab), 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    ASSERT_TRUE(pool.Set(world, root, {1.0f}));
    Editor::NotifyWorldStructure(&Notifications(), &world);

    const Editor::PrefabOverridesListModel model = Editor::PrefabOverridesListModel::Describe(world, root, {});
    ASSERT_EQ(model.Groups.size(), 1u);
    ASSERT_EQ(model.Groups[0].Rows.size(), 1u);
    EXPECT_EQ(model.Groups[0].Rows[0].Label, "Place Pool (PlaceCombat)");
}

// Design 4.4 item 5 and M3: the list groups every override of the instance by entity, the root first, with the
// prefab's value beside a changed field.
TEST_F(PrefabPlaceTests, TheOverridesListGroupsEveryOverrideByEntityWithThePrefabsValue)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Crate.prefab", kTwoProbePrefab);
    ECS::World world;
    const ListedInstance instance = OverrideThreeWays(world, PlaceAt(world, file, 0.0f, 0.0f, 0.0f));
    ASSERT_TRUE(instance.Lid.IsValid() && instance.Base.IsValid());

    using Kind = Editor::PrefabOverrideRowKind;
    const Editor::PrefabOverridesListModel model = Editor::PrefabOverridesListModel::Describe(world, instance.Lid, {});
    EXPECT_EQ(model.InstanceName, "Crate (2)");
    EXPECT_EQ(model.PrefabName, "Crate");
    ASSERT_EQ(model.Groups.size(), 3u);
    EXPECT_EQ(model.Groups[0].Name, "Crate (2)");
    ASSERT_EQ(model.Groups[0].Rows.size(), 1u);
    EXPECT_EQ(model.Groups[0].Rows[0].Kind, Kind::AddedComponent);
    EXPECT_EQ(model.Groups[0].Rows[0].Label, "Reflection Probe");
    EXPECT_EQ(model.Groups[1].Name, "Lid");
    ASSERT_EQ(model.Groups[1].Rows.size(), 1u);
    EXPECT_EQ(model.Groups[1].Rows[0].Kind, Kind::ChangedField);
    EXPECT_EQ(model.Groups[1].Rows[0].Label, "Reflection Probe: Intensity");
    EXPECT_EQ(model.Groups[1].Rows[0].PrefabValue, "1");
    EXPECT_FALSE(model.Groups[1].Rows[0].SameAsPrefab);
    EXPECT_EQ(model.Groups[2].Name, "Base");
    ASSERT_EQ(model.Groups[2].Rows.size(), 1u);
    EXPECT_EQ(model.Groups[2].Rows[0].Kind, Kind::RemovedComponent);
    const Editor::PrefabOverrideCounts counts = Editor::PrefabOverridesListModel::Count(world, instance.Lid, {});
    EXPECT_EQ(counts.Overrides, 3u);
    EXPECT_EQ(counts.Stale, 0u);
}

// Design 2.6 and M3: a Transform row has the Inspector's label and the prefab's value in the Inspector's form, a
// rotation in degrees.
TEST_F(PrefabPlaceTests, TheOverridesListShowsATransformRowAsTheInspectorDoes)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Crate.prefab", kTwoProbePrefab);
    ECS::World world;
    const ListedInstance instance = OverrideThreeWays(world, PlaceAt(world, file, 0.0f, 0.0f, 0.0f));
    constexpr float kHalfTurnRoot = 0.70710678f;
    MoveTo(world, instance.Lid, Vector3{0.0f, 5.0f, 0.0f}, Quaternion(kHalfTurnRoot, 0.0f, kHalfTurnRoot, 0.0f));
    Editor::NotifyWorldStructure(&Notifications(), &world);

    const Editor::PrefabOverridesListModel model = Editor::PrefabOverridesListModel::Describe(world, instance.Lid, {});
    ASSERT_EQ(model.Groups.size(), 3u);
    std::vector<std::string> lid;
    for (const Editor::PrefabOverrideRow& row : model.Groups[1].Rows)
        lid.push_back(row.Label + " = " + row.PrefabValue);
    EXPECT_EQ(lid, (std::vector<std::string>{"Transform: Local Position = (0, 0, 0)",
                                             "Transform: Local Rotation = (0, 0, 0)",
                                             "Reflection Probe: Intensity = 1"}));
}

// Design 2.6: a field that holds several floats, such as a light's color, shows every value.
TEST_F(PrefabPlaceTests, TheOverridesListShowsEveryValueOfAFloatArrayField)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Lantern.prefab", "[prefab version=1]\n"
                                                                    "[entity id=\"root\"]\n"
                                                                    "Light.color = (1, 0.5, 0.25)\n");
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    auto* light = world.GetComponentForWrite<Components::Light>(root);
    ASSERT_NE(light, nullptr);
    light->Color[0] = 0.2f;
    Editor::NotifyWorldStructure(&Notifications(), &world);

    const Editor::PrefabOverridesListModel model = Editor::PrefabOverridesListModel::Describe(world, root, {});
    ASSERT_EQ(model.Groups.size(), 1u);
    ASSERT_EQ(model.Groups[0].Rows.size(), 1u);
    EXPECT_EQ(model.Groups[0].Rows[0].PrefabValue, "(1, 0.5, 0.25)");
}

// A world position field loads from the prefab and shows the prefab's value in doubles, 300 km out.
TEST_F(PrefabPlaceTests, TheOverridesListShowsTheExactValueOfAWorldPositionField)
{
    EnsureWorldPositionProbeRegistered();
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Beacon.prefab", "[prefab version=1]\n"
                                                                   "[entity id=\"root\"]\n"
                                                                   "PrefabWorldPositionProbe.Point = (300000.1234, -2.5, 0)\n");
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    auto* probe = world.GetComponentForWrite<PrefabWorldPositionProbe>(root);
    ASSERT_NE(probe, nullptr);
    EXPECT_EQ(probe->Point, (Mathematics::WorldPosition{300000.1234, -2.5, 0.0}));
    probe->Point.Y = 4.0;
    Editor::NotifyWorldStructure(&Notifications(), &world);

    const Editor::PrefabOverridesListModel model = Editor::PrefabOverridesListModel::Describe(world, root, {});
    ASSERT_EQ(model.Groups.size(), 1u);
    ASSERT_EQ(model.Groups[0].Rows.size(), 1u);
    EXPECT_EQ(model.Groups[0].Rows[0].PrefabValue, "(300000.1234, -2.5, 0)");
}

// A Transform row shows the prefab's position in doubles, 300 km out, where a float steps by 31.25 mm.
TEST_F(PrefabPlaceTests, TheOverridesListShowsTheExactPositionOfATransformRow)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Post.prefab", "[prefab version=1]\n"
                                                                 "[entity id=\"root\"]\n"
                                                                 "[entity id=\"post\" parent=\"root\"]\n"
                                                                 "Name.value = \"Post\"\n"
                                                                 "Transform.position = (300000.012, 2, 300000.007)\n");
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle post = FindChild(world, root);
    ASSERT_TRUE(post.IsValid());
    world.GetComponentForWrite<Components::Transform>(post)->Position.Y = 4.0;
    Editor::NotifyWorldStructure(&Notifications(), &world);

    const Editor::PrefabOverridesListModel model = Editor::PrefabOverridesListModel::Describe(world, post, {});
    ASSERT_EQ(model.Groups.size(), 1u);
    ASSERT_EQ(model.Groups[0].Rows.size(), 1u);
    EXPECT_EQ(model.Groups[0].Rows[0].Label, "Transform: Local Position");
    EXPECT_EQ(model.Groups[0].Rows[0].PrefabValue, "(300000.012, 2, 300000.007)");
}

// B1: only the loader's orphaned overrides are stale rows, one amber group for each address the prefab does not
// have. A fault in the prefab file and a removal of a component that no loaded module registers are no rows.
TEST_F(PrefabPlaceTests, OnlyTheLoadersOrphanedOverridesAreStaleRows)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    std::string faultyPrefab(kTwoProbePrefab);
    faultyPrefab.insert(faultyPrefab.find("ReflectionProbe.Intensity"), "Name.bogus = 1\n");
    WriteAsset("Crate.prefab", faultyPrefab);
    const std::filesystem::path scene =
        WriteAsset("Yard.scene", YardScene(m_Folder, "ghost/Name.value = \"Ghost\"\n-NotAModule\n"));
    ECS::World world;
    Editor::SceneDocumentManager document;
    const ECS::EntityHandle root = OpenSceneWithOneInstance(document, world, scene);
    ASSERT_TRUE(root.IsValid());
    ASSERT_TRUE(document.GetLastLoadDegraded().has_value());
    const std::vector<Scene::SceneDegradation::Skip>& skips = document.GetLastLoadDegraded()->Census.skips;
    const auto isUnappliedOnRoot = [root](const Scene::SceneDegradation::Skip& skip)
    { return skip.kind == Scene::SceneDegradation::SkipKind::Unapplied && !skip.preserved && skip.entityHandle == root; };
    ASSERT_GE(std::count_if(skips.begin(), skips.end(), isUnappliedOnRoot), 1) << "the faults are no load rows";

    const Editor::PrefabOverridesListModel model = Editor::PrefabOverridesListModel::Describe(world, root, skips);
    ASSERT_EQ(model.Groups.size(), 1u);
    EXPECT_TRUE(model.Groups[0].Stale);
    EXPECT_EQ(model.Groups[0].Name, "ghost");
    ASSERT_EQ(model.Groups[0].Rows.size(), 1u);
    EXPECT_EQ(model.Groups[0].Rows[0].Kind, Editor::PrefabOverrideRowKind::Stale);
    EXPECT_EQ(model.Groups[0].Rows[0].Label, "Name");
    EXPECT_EQ(Editor::PrefabOverridesListModel::Count(world, root, skips).Stale, 1u);
}

// Design 2.6: the override lines of a child that the instance removes are the child's Removed row
// only, with the prefab's name of the child. They are no stale group and the bar does not count them.
TEST_F(PrefabPlaceTests, TheOverrideLinesOfARemovedChildAreItsRemovedRowOnly)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    WriteAsset("Crate.prefab", kTwoProbePrefab);
    const std::filesystem::path scene = WriteAsset(
        "Yard.scene",
        YardScene(m_Folder, "-entity lid\nlid/ReflectionProbe.Intensity = 3\nlid/Name.value = \"Grip\"\n"));
    ECS::World world;
    Editor::SceneDocumentManager document;
    const ECS::EntityHandle root = OpenSceneWithOneInstance(document, world, scene);
    ASSERT_TRUE(root.IsValid());
    ASSERT_TRUE(document.GetLastLoadDegraded().has_value());
    const Editor::PrefabOverridesListContext context{[&document]() { return &document; }, {}, nullptr};
    Editor::PrefabBar bar(world, root, &Notifications(), nullptr, context, {}, {}, {});
    EXPECT_EQ(BarText(bar, "prefab-bar-count"), "1 override");
    EXPECT_EQ(BarText(bar, "prefab-bar-stale-count"), "");
    Editor::PrefabOverridesList* list = OverridesListOf(bar);
    ASSERT_NE(list, nullptr);
    list->Open(bar, root);
    std::vector<std::string> lines;
    CollectListLines(*list, lines);
    ASSERT_EQ(lines.size(), 2u);
    EXPECT_EQ(lines[1], "Lid Removed");
    EXPECT_FALSE(list->FindById("prefab-override-group-glyph"_sid)->HasClass("prefab-override-group-glyph-stale"));
}

// Design 4.4 items 1 and 5: the count is the Inspector's override pill, it has the hover class under the pointer,
// and a press on it opens the list. Each row shows Revert, then Apply, the foot's order, in fixed slots with text tooltips.
TEST_F(PrefabPlaceTests, TheCountPillOpensTheOverridesList)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Crate.prefab", kTwoProbePrefab);
    ECS::World world;
    const ListedInstance instance = OverrideThreeWays(world, PlaceAt(world, file, 0.0f, 0.0f, 0.0f));
    Editor::UndoRedoService undo;
    Editor::PrefabBar bar(world, instance.Root, &Notifications(), &undo, {}, {}, {}, {});
    auto* pill = dynamic_cast<Button*>(bar.FindById("prefab-bar-count"_sid));
    const UIElement* pillText = bar.FindById("prefab-bar-count-text"_sid);
    ASSERT_TRUE(pill && pillText);
    EXPECT_EQ(BarText(bar, "prefab-bar-count"), "3 overrides");
    EXPECT_TRUE(pillText->HasClass("inspector-section-header-badge-override")) << "the Added and Removed pills' class";
    EXPECT_EQ(BarText(bar, "prefab-bar-count-none"), "");
    Editor::PrefabOverridesList* list = OverridesListOf(bar);
    ASSERT_NE(list, nullptr);
    EXPECT_FALSE(list->IsPopupOpen());

    UIEvent enter;
    enter.Id = kEventMouseEnter;
    pill->DispatchEvent(enter);
    EXPECT_TRUE(pill->HasClass("hovered")) << "the class Button.css lightens the pill on";
    UIEvent leave;
    leave.Id = kEventMouseLeave;
    pill->DispatchEvent(leave);
    EXPECT_FALSE(pill->HasClass("hovered"));

    pill->TriggerClick();
    EXPECT_TRUE(list->IsPopupOpen());
    std::vector<std::string> lines;
    CollectListLines(*list, lines);
    EXPECT_EQ(lines, (std::vector<std::string>{"Crate (2)", "Reflection Probe Added", "Lid",
                                               "Reflection Probe: Intensity prefab: 1", "Base",
                                               "Reflection Probe Removed"}));
    EXPECT_EQ(BarText(*list, "prefab-overrides-title"), "Overrides on 'Crate (2)'");
    EXPECT_EQ(BarText(*list, "prefab-overrides-prefab"), "Prefab: Crate");
    EXPECT_FALSE(list->FindById("prefab-overrides-footer"_sid)->HasClass("hidden"));
    std::vector<UIElement*> rows;
    CollectListRows(*list, rows);
    ASSERT_EQ(rows.size(), 3u);
    const std::vector<std::string> revertTooltips = {"Remove Reflection Probe from this instance.",
                                                     "Set this field back to the prefab value.",
                                                     "Restore Reflection Probe on this instance."};
    const std::vector<std::string> applyTooltips = {"Add Reflection Probe to the prefab 'Crate'.",
                                                    "Write this value into the prefab 'Crate'.",
                                                    "Remove Reflection Probe from the prefab 'Crate'."};
    for (std::size_t index = 0; index < rows.size(); ++index)
    {
        const std::vector<UIElement*> shown = ShownRowActions(*rows[index]);
        ASSERT_EQ(shown.size(), 2u) << lines[index];
        EXPECT_EQ(shown[0], rows[index]->FindById("prefab-override-revert"_sid)) << "Revert is first on every row";
        EXPECT_EQ(shown[1], rows[index]->FindById("prefab-override-apply"_sid)) << "Apply is second on every row";
        EXPECT_EQ(shown[0]->GetTooltip(), revertTooltips[index]);
        EXPECT_EQ(shown[1]->GetTooltip(), applyTooltips[index]);
    }
    list->DismissPopup();
    EXPECT_FALSE(list->IsPopupOpen());
}

// The Overrides list is as wide as its longest row up to the bar's width, so no row text is cut at the
// Inspector's default width or at 589 px; at 351 px the list keeps its 400 px floor. The row's value,
// "0.12345679, same as the prefab", is too long for a 400 px list.
TEST_F(PrefabPlaceTests, TheOverridesListGrowsToItsLongestRowUpToTheBarsWidth)
{
    constexpr std::string_view kLongValueProbePrefab = "[prefab version=1]\n"
                                                       "[entity id=\"root\"]\n"
                                                       "[entity id=\"lid\" parent=\"root\"]\n"
                                                       "ReflectionProbe.Intensity = 0.12345679\n";
    constexpr float kPrefabIntensity = 0.12345679f;
    Editor::UndoRedoService undo;
    Editor::RegisterPrefabEditor(Notifications(), &undo, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Probe.prefab", kLongValueProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    CommitIntensity(world, lid, undo, 2.0f);
    ASSERT_TRUE(IsIntensityOverridden(world, lid));
    CommitIntensity(world, lid, undo, kPrefabIntensity);
    ASSERT_TRUE(IsIntensityOverridden(world, lid));
    UIRegistration::RegisterBuiltInControls();

    constexpr float kListFloorPx = 400.0f;
    constexpr float kTextTolerancePx = 0.5f;
    constexpr int kSettleFrames = 3;
    constexpr float kFrameSeconds = 1.0f / 60.0f;
    for (const float inspectorWidth : {1015.0f, 589.0f, 351.0f})
    {
        SCOPED_TRACE(inspectorWidth);
        auto panel = std::make_unique<UIElement>();
        panel->AddClass("inspector-panel");
        panel->Style().Set(Style::Width, StyleLength::Px(inspectorWidth));
        auto ownedBar = std::make_unique<Editor::PrefabBar>(world, lid, &Notifications(), &undo,
                                                            Editor::PrefabOverridesListContext{},
                                                            Editor::PrefabBar::SelectAssetHandler{},
                                                            std::function<void()>{}, std::function<void()>{});
        Editor::PrefabBar& bar = *ownedBar;
        panel->AddChild(std::move(ownedBar));
        InspectorLayoutTesting::InspectorLayoutFixture fixture;
        fixture.ViewportW = 1400;
        fixture.ExtraSheets = kPrefabBarSheets;
        fixture.ExtraSheets.push_back("Assets/UI/controls/PrefabOverridesList/PrefabOverridesList.css");
        if (!fixture.Build(std::move(panel)))
            GTEST_SKIP() << fixture.Diagnostic;
        Editor::PrefabOverridesList* list = OverridesListOf(bar);
        const UIElement* pill = bar.FindById("prefab-bar-count"_sid);
        ASSERT_TRUE(list && pill);
        list->Open(*pill, lid);
        for (int frame = 0; frame < kSettleFrames; ++frame)
            fixture.Ui->Update(kFrameSeconds, /*interactive=*/true);

        const UIElement* popover = InspectorLayoutTesting::FindByClass(list, "prefab-overrides");
        ASSERT_NE(popover, nullptr);
        const float barWidth = bar.GetLayoutWidth();
        EXPECT_GE(popover->GetLayoutWidth(), kListFloorPx - kTextTolerancePx);
        EXPECT_LE(popover->GetLayoutWidth(), std::max(kListFloorPx, barWidth) + kTextTolerancePx);
        if (barWidth < kListFloorPx)
            continue;
        std::vector<UIElement*> rows;
        CollectListRows(*list, rows);
        ASSERT_EQ(rows.size(), 1u);
        for (const char* id : {"prefab-override-label", "prefab-override-value"})
        {
            const auto* text = dynamic_cast<const Label*>(rows[0]->FindById(HashStringId(id)));
            ASSERT_NE(text, nullptr) << id;
            EXPECT_LE(fixture.Ui->MeasureTextWidth(*text, text->GetText()), text->GetLayoutWidth() + kTextTolerancePx)
                << "the list cuts '" << text->GetText() << "'";
        }
    }
}

// Design 4.4 item 1: with no override the count is plain grey text, not a pill, and the list says so in one line.
TEST_F(PrefabPlaceTests, NoOverridesIsGreyTextAndTheListSaysSoInOneLine)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Crate.prefab", kTwoProbePrefab);
    ECS::World world;
    const ECS::EntityHandle root = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    Editor::PrefabBar bar(world, root, &Notifications(), nullptr, {}, {}, {}, {});
    EXPECT_EQ(BarText(bar, "prefab-bar-count-none"), "No overrides");
    EXPECT_TRUE(bar.FindById("prefab-bar-count"_sid)->HasClass("hidden")) << "no teal pill at zero";
    Editor::PrefabOverridesList* list = OverridesListOf(bar);
    ASSERT_NE(list, nullptr);
    list->Open(bar, root);
    std::vector<std::string> lines;
    CollectListLines(*list, lines);
    EXPECT_TRUE(lines.empty());
    EXPECT_EQ(BarText(*list, "prefab-overrides-empty"), "No overrides on this instance.");
    EXPECT_TRUE(list->FindById("prefab-overrides-scroll"_sid)->HasClass("hidden")) << "no scroll space above the line";
    EXPECT_FALSE(list->FindById("prefab-overrides-footer"_sid)->HasClass("hidden"));
    EXPECT_FALSE(list->FindById("prefab-overrides-revert-all"_sid)->IsEnabled());
    EXPECT_FALSE(list->FindById("prefab-overrides-apply-all"_sid)->IsEnabled());
}

// Design 4.4 item 5: Revert all and Apply all act on every override that the engine applies and reverts, a
// Transform field too, one undo step each. The list stays open: a new bar on the instance opens it again.
TEST_F(PrefabPlaceTests, RevertAllAndApplyAllAreOneUndoStepEach)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Crate.prefab", kTwoProbePrefab);
    ECS::World world;
    const ListedInstance instance = OverrideThreeWays(world, PlaceAt(world, file, 0.0f, 0.0f, 0.0f));
    MoveTo(world, instance.Lid, Vector3{0.0f, 5.0f, 0.0f}, Quaternion());
    Editor::NotifyWorldStructure(&Notifications(), &world);
    const ECS::EntityHandle other = PlaceAt(world, file, 4.0f, 0.0f, 0.0f);
    Editor::UndoRedoService undo;
    Editor::SceneDocumentManager document;
    document.SetWorld(&world);
    document.SetUndoRedoService(&undo);
    document.SetChangeNotifications(&Notifications());
    document.MarkClean();
    Editor::PrefabOverridesListReopen reopen;
    const Editor::PrefabOverridesListContext context{{}, {}, &reopen};
    Editor::PrefabBar bar(world, instance.Root, &Notifications(), &undo, context, {}, {}, {});
    EXPECT_EQ(BarText(bar, "prefab-bar-count"), "4 overrides");
    Editor::PrefabOverridesList* list = OverridesListOf(bar);
    ASSERT_NE(list, nullptr);
    list->Open(bar, instance.Root);
    auto* revertAll = dynamic_cast<Button*>(list->FindById("prefab-overrides-revert-all"_sid));
    auto* applyAll = dynamic_cast<Button*>(list->FindById("prefab-overrides-apply-all"_sid));
    ASSERT_TRUE(revertAll && applyAll);

    revertAll->TriggerClick();
    EXPECT_TRUE(document.IsDirty());
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_FALSE(world.HasComponent<Components::ReflectionProbe>(instance.Root));
    EXPECT_FLOAT_EQ(IntensityOf(world, instance.Lid), 1.0f);
    EXPECT_TRUE(world.HasComponent<Components::ReflectionProbe>(instance.Base));
    EXPECT_DOUBLE_EQ(world.GetComponent<Components::Transform>(instance.Lid)->GetPosition().Y, 0.0)
        << "Revert all reverts the Transform field";
    EXPECT_EQ(BarText(bar, "prefab-bar-count-none"), "No overrides");
    EXPECT_TRUE(list->IsPopupOpen()) << "the list stays open after Revert all";
    list->OnPostLayout();
    EXPECT_EQ(BarText(*list, "prefab-overrides-empty"), "No overrides on this instance.");
    Editor::PrefabBar rebuilt(world, instance.Root, &Notifications(), &undo, context, {}, {}, {});
    ASSERT_NE(OverridesListOf(rebuilt), nullptr);
    EXPECT_TRUE(OverridesListOf(rebuilt)->IsPopupOpen()) << "a rebuilt bar opens the list again";
    undo.Undo();
    EXPECT_FALSE(document.IsDirty());
    EXPECT_TRUE(world.HasComponent<Components::ReflectionProbe>(instance.Root));
    EXPECT_FLOAT_EQ(IntensityOf(world, instance.Lid), 2.0f);
    EXPECT_FALSE(world.HasComponent<Components::ReflectionProbe>(instance.Base));
    EXPECT_DOUBLE_EQ(world.GetComponent<Components::Transform>(instance.Lid)->GetPosition().Y, 5.0);
    EXPECT_EQ(BarText(bar, "prefab-bar-count"), "4 overrides");

    list->Open(bar, instance.Root);
    applyAll->TriggerClick();
    EXPECT_EQ(undo.GetUndoCount(), 1u) << "the apply is one step";
    EXPECT_STREQ(UndoStepAt(undo, 0).GetName(), "Apply all overrides");
    EXPECT_STREQ(UndoStepAt(undo, 0).GetTypeName(), "Compound") << "the file write and the records the apply drops";
    const std::string applied = ReadFileText(file);
    EXPECT_NE(applied.find("ReflectionProbe.Intensity = 2"), std::string::npos) << applied;
    EXPECT_NE(applied.find("Transform"), std::string::npos) << "Apply all writes the Transform field: " << applied;
    EXPECT_TRUE(world.HasComponent<Components::ReflectionProbe>(other)) << "the root's probe reaches every instance";
    EXPECT_TRUE(list->IsPopupOpen()) << "the list stays open after Apply all";
    undo.Undo();
    EXPECT_EQ(ReadFileText(file), std::string(kTwoProbePrefab));
    EXPECT_FALSE(world.HasComponent<Components::ReflectionProbe>(other));
}

// Design 4.4 item 5: an added entity has no apply or revert in the engine, so its row stays after Revert all and
// Apply all, and the foot says so.
TEST_F(PrefabPlaceTests, TheFootSaysThatAddedEntitiesStay)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Crate.prefab", kTwoProbePrefab);
    ECS::World world;
    const ListedInstance instance = OverrideThreeWays(world, PlaceAt(world, file, 0.0f, 0.0f, 0.0f));
    const ECS::EntityHandle sign = world.CreateEntity();
    world.AddComponentImmediate(sign, Components::Parent{instance.Root});
    SetName(world, sign, "Sign");
    Editor::NotifyWorldStructure(&Notifications(), &world);
    Editor::PrefabBar bar(world, instance.Root, &Notifications(), nullptr, {}, {}, {}, {});
    Editor::PrefabOverridesList* list = OverridesListOf(bar);
    ASSERT_NE(list, nullptr);
    list->Open(bar, instance.Root);
    std::vector<std::string> lines;
    CollectListLines(*list, lines);
    EXPECT_NE(std::find(lines.begin(), lines.end(), "Entity Added"), lines.end()) << ::testing::PrintToString(lines);
    EXPECT_EQ(BarText(*list, "prefab-overrides-note"),
              "Revert all and Apply all leave added and removed entities as they are.");
}

// Design 2.6 and M3: an override line whose entity the prefab does not have is its own amber group with Discard,
// and the bar counts it on an amber pill. Discard takes the row out of the load report as one undo step, so Save
// does not refuse and the amber pill goes; the undo puts both back. Play mode offers no Discard.
TEST_F(PrefabPlaceTests, AStaleOverrideIsAnAmberGroupWithDiscardAndTheBarCountsIt)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    WriteAsset("Crate.prefab", kTwoProbePrefab);
    const std::filesystem::path scene = WriteAsset("Yard.scene", YardScene(m_Folder, "ghost/Name.value = \"Ghost\"\n"));
    ECS::World world;
    Editor::SceneDocumentManager document;
    const ECS::EntityHandle root = OpenSceneWithOneInstance(document, world, scene);
    ASSERT_TRUE(root.IsValid());
    ASSERT_EQ(document.CountLinesThatASaveLoses(), 1u);
    Editor::UndoRedoService undo;
    const Editor::PrefabOverridesListContext context{[&document]() { return &document; }, {}, nullptr};
    Editor::PrefabBar bar(world, root, &Notifications(), &undo, context, {}, {}, {});
    EXPECT_EQ(BarText(bar, "prefab-bar-stale-count"), "1 not in prefab");
    EXPECT_EQ(BarText(bar, "prefab-bar-count-none"), "") << "a stale row is not 'No overrides'";
    EXPECT_FALSE(bar.FindById("prefab-bar-stale-count-text"_sid)->HasClass("inspector-section-header-badge-override"));
    Editor::PrefabOverridesList* list = OverridesListOf(bar);
    ASSERT_NE(list, nullptr);
    list->Open(bar, root);
    std::vector<std::string> lines;
    CollectListLines(*list, lines);
    EXPECT_EQ(lines, (std::vector<std::string>{"ghost Not in prefab", "Name Discard"})) << "one pill, on the header";
    EXPECT_TRUE(list->FindById("prefab-override-group-glyph"_sid)->HasClass("prefab-override-group-glyph-stale"));
    std::vector<UIElement*> rows;
    CollectListRows(*list, rows);
    ASSERT_EQ(rows.size(), 1u);
    const std::vector<UIElement*> shown = ShownRowActions(*rows[0]);
    ASSERT_EQ(shown.size(), 1u);
    auto* discard = dynamic_cast<Button*>(shown.front());
    ASSERT_NE(discard, nullptr);
    EXPECT_EQ(discard->GetText(), "Discard");

    discard->TriggerClick();
    EXPECT_EQ(undo.GetUndoCount(), 1u);
    EXPECT_EQ(document.CountLinesThatASaveLoses(), 0u);
    EXPECT_FALSE(document.WouldRefuseDegradedOverwrite(scene, Editor::DegradedSavePolicy::Refuse));
    EXPECT_EQ(BarText(bar, "prefab-bar-stale-count"), "") << "the amber pill goes with the row";
    EXPECT_EQ(BarText(bar, "prefab-bar-count-none"), "No overrides");
    undo.Undo();
    EXPECT_EQ(document.CountLinesThatASaveLoses(), 1u);
    EXPECT_TRUE(document.WouldRefuseDegradedOverwrite(scene, Editor::DegradedSavePolicy::Refuse));
    EXPECT_EQ(BarText(bar, "prefab-bar-stale-count"), "1 not in prefab");

    const Editor::PrefabOverridesListContext play{[&document]() { return &document; }, []() { return true; }, nullptr};
    Editor::PrefabBar playBar(world, root, &Notifications(), &undo, play, {}, {}, {});
    Editor::PrefabOverridesList* playList = OverridesListOf(playBar);
    ASSERT_NE(playList, nullptr);
    playList->Open(playBar, root);
    std::vector<UIElement*> playRows;
    CollectListRows(*playList, playRows);
    ASSERT_EQ(playRows.size(), 1u);
    EXPECT_TRUE(ShownRowActions(*playRows[0]).empty()) << "Play mode offers no Discard";
}

// Design 4.4: in Play mode the list shows the overrides, offers no action and says why in one line.
TEST_F(PrefabPlaceTests, TheOverridesListOffersNoActionInPlayMode)
{
    UIRegistration::RegisterBuiltInControls();
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const std::filesystem::path file = WriteAsset("Crate.prefab", kTwoProbePrefab);
    ECS::World world;
    const ListedInstance instance = OverrideThreeWays(world, PlaceAt(world, file, 0.0f, 0.0f, 0.0f));
    const Editor::PrefabOverridesListContext play{{}, []() { return true; }, nullptr};
    Editor::PrefabBar bar(world, instance.Root, &Notifications(), nullptr, play, {}, {}, {});
    Editor::PrefabOverridesList* list = OverridesListOf(bar);
    ASSERT_NE(list, nullptr);
    list->Open(bar, instance.Root);
    std::vector<UIElement*> rows;
    CollectListRows(*list, rows);
    EXPECT_EQ(rows.size(), 3u);
    for (UIElement* row : rows)
        EXPECT_TRUE(ShownRowActions(*row).empty());
    EXPECT_EQ(BarText(*list, "prefab-overrides-note"), "Stop Play mode to apply or revert.");
    EXPECT_TRUE(list->FindById("prefab-overrides-revert-all"_sid)->HasClass("hidden"));
    EXPECT_TRUE(list->FindById("prefab-overrides-apply-all"_sid)->HasClass("hidden"));
}

TEST_F(PrefabPlaceTests, ApplyingOverridesOwnsTheSceneRevisionAcrossSave)
{
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const auto file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const auto first = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    const auto second = PlaceAt(world, file, 4.0f, 0.0f, 0.0f);
    const auto lid = FindChild(world, first);
    world.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = 2.0f;
    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, lid);
    Editor::UndoRedoService undo;
    Editor::SceneDocumentManager document;
    document.SetWorld(&world);
    document.SetUndoRedoService(&undo);
    document.SetChangeNotifications(&Notifications());
    document.MarkClean();
    const auto menu = OverrideMenuOf(world, lid, ECS::GetComponentTypeId<Components::ReflectionProbe>(), "Intensity", undo);
    ASSERT_EQ(menu.size(), 2u);
    menu.front().Run();
    EXPECT_TRUE(document.IsDirty());
    undo.Undo();
    EXPECT_FALSE(document.IsDirty());
    undo.Redo();
    document.MarkClean();
    undo.Undo();
    EXPECT_TRUE(document.IsDirty());
    undo.Redo();
    EXPECT_FALSE(document.IsDirty());
    EXPECT_FLOAT_EQ(IntensityOf(world, FindChild(world, second)), 2.0f);
}

TEST_F(PrefabPlaceTests, ApplyingOverridesSettlesTheOpenPreviewBeforeUpdatingAnotherInstance)
{
    Editor::RegisterPrefabEditor(Notifications(), nullptr, nullptr, {}, {});
    const auto file = WriteAsset("Probe.prefab", kProbePrefab);
    ECS::World world;
    const auto first = PlaceAt(world, file, 0.0f, 0.0f, 0.0f);
    const auto second = PlaceAt(world, file, 4.0f, 0.0f, 0.0f);
    const auto firstLid = FindChild(world, first);
    const auto secondLid = FindChild(world, second);
    const float original = IntensityOf(world, secondLid);
    Editor::UndoRedoService undo;
    auto target = Editor::MultiEntityUndo::MakeComponentSnapshotTarget(
        &world, {firstLid, secondLid}, ECS::GetComponentTypeId<Components::ReflectionProbe>(), &Notifications());
    auto preview = undo.BeginInteractiveEdit("Preview Probe Intensity", std::move(target));
    preview.Preview([&world, firstLid]() {
        world.GetComponentForWrite<Components::ReflectionProbe>(firstLid)->Intensity = 2.0f;
    });
    Notifications().NotifyComponentCommit<Components::ReflectionProbe>(&world, firstLid);
    const auto menu = OverrideMenuOf(world, firstLid, ECS::GetComponentTypeId<Components::ReflectionProbe>(), "Intensity", undo);
    ASSERT_EQ(menu.size(), 2u);
    menu.front().Run();
    ASSERT_FLOAT_EQ(IntensityOf(world, secondLid), 2.0f);
    undo.Undo();
    undo.Undo();
    undo.Redo();
    EXPECT_FLOAT_EQ(IntensityOf(world, firstLid), 2.0f);
    EXPECT_FLOAT_EQ(IntensityOf(world, secondLid), original);
    undo.Redo();
    EXPECT_FLOAT_EQ(IntensityOf(world, secondLid), 2.0f);
}

namespace
{

constexpr std::string_view kFencePrefab = "[prefab version=1]\n"
                                          "[entity id=\"root\"]\n"
                                          "Spline.pointCount = 2\n"
                                          "Spline.point0.position = (1, 0, 0)\n"
                                          "Spline.point1.position = (2, 0, 0)\n";

void StartSplineService()
{
    if (!SplineECS::SplineService::IsInitialized())
        SplineECS::SplineService::Initialize();
}

SplineECS::SplineHandle SplineOf(ECS::World& world, ECS::EntityHandle entity)
{
    const auto* spline = world.GetComponent<Components::SplineComponent>(entity);
    return spline ? SplineECS::SplineHandle{spline->SplineDataIndex, spline->SplineDataGeneration}
                  : SplineECS::SplineHandle{};
}

// The X of each point of the spline of `entity`. Empty when it has no spline.
std::vector<float> PointsOf(ECS::World& world, ECS::EntityHandle entity)
{
    std::vector<float> points;
    if (const Spline::SplineData* spline = SplineECS::SplineService::Get().GetSplineData(SplineOf(world, entity)))
    {
        for (const Spline::SplineControlPoint& point : spline->Points)
            points.push_back(point.Position.x);
    }
    return points;
}

std::size_t CountOverrides(ECS::World& world, ECS::EntityHandle root)
{
    Components::ParentRelationIndex parentIndex;
    std::vector<Scene::PrefabInstanceEntity> described;
    EXPECT_TRUE(Scene::DescribePrefabInstance(world, root, parentIndex, described));
    return described.empty() ? 0u : described.front().Overrides.size();
}

} // namespace

// The spline tool moves a point of one of two dropped fences: it is an override of that fence, and the other fence and
// one that is dropped later have the points of the prefab.
TEST_F(PrefabPlaceTests, AMovedSplinePointIsAnOverrideOfItsOwnInstanceOnly)
{
    StartSplineService();
    const std::filesystem::path fence = WriteAsset("Fence.prefab", kFencePrefab);
    ECS::World world;
    const ECS::EntityHandle first = PlaceAt(world, fence, 0.0f, 0.0f, 0.0f);
    const ECS::EntityHandle second = PlaceAt(world, fence, 4.0f, 0.0f, 0.0f);
    Editor::UndoRedoService undo;

    Editor::SplineUndo::CommitSplineDataOneShot(SplineECS::SplineService::TryGet(), SplineOf(world, first), &world,
                                                first, &Notifications(), &undo, "Move Point",
                                                [](Spline::SplineData* spline)
                                                { spline->SetPointPosition(1u, {9, 0, 0}); });

    EXPECT_EQ(PointsOf(world, first), (std::vector<float>{1, 9}));
    EXPECT_EQ(PointsOf(world, second), (std::vector<float>{1, 2}));
    EXPECT_EQ(PointsOf(world, PlaceAt(world, fence, 8.0f, 0.0f, 0.0f)), (std::vector<float>{1, 2}));
    EXPECT_EQ(CountOverrides(world, first), 1u);
    EXPECT_EQ(CountOverrides(world, second), 0u);
    undo.Undo();
    EXPECT_EQ(PointsOf(world, first), (std::vector<float>{1, 2}));
    EXPECT_EQ(CountOverrides(world, first), 0u);
}

// Three fences of a scene, two of them with a moved point. A save without a change gives the file the same points.
TEST_F(PrefabPlaceTests, AnOpenAndASaveKeepTheSplinePointsOfEachInstance)
{
    StartSplineService();
    WriteAsset("Crate.prefab", kFencePrefab);
    const std::filesystem::path scene =
        WriteAsset("Yard.scene", YardScene(m_Folder, "Spline.point1.position = (7, 0, 0)\n"
                                                     "[prefab id=\"crate2\" source=\"p\"]\n"
                                                     "Spline.point1.position = (8, 0, 0)\n"
                                                     "[prefab id=\"crate3\" source=\"p\"]\n"));
    ECS::World world;
    Editor::SceneDocumentManager document;
    ASSERT_TRUE(OpenSceneWithOneInstance(document, world, scene).IsValid());
    ASSERT_TRUE(document.Save());

    // The spline lines of each section of the file, by its header up to the id.
    std::map<std::string, std::string> splineLines;
    std::string section;
    std::istringstream saved(ReadFileText(scene));
    for (std::string line; std::getline(saved, line);)
    {
        if (line.starts_with("[prefab "))
            splineLines[section = line.substr(0, line.find(" source="))];
        else if (line.starts_with("Spline."))
            splineLines[section] += line;
    }
    EXPECT_EQ(splineLines, (std::map<std::string, std::string>{
                               {"[prefab id=\"crate\"", "Spline.point1.position = (7, 0, 0)"},
                               {"[prefab id=\"crate2\"", "Spline.point1.position = (8, 0, 0)"},
                               {"[prefab id=\"crate3\"", ""}}));
}

// Instances whose overrides a person changes in the Overrides list of the prefab bar.
class PrefabOverridesListTests : public PrefabPlaceTests
{
  protected:
    void SetUp() override
    {
        PrefabPlaceTests::SetUp();
        UIRegistration::RegisterBuiltInControls();
        Editor::RegisterPrefabEditor(Notifications(), &m_Undo, nullptr, {}, {});
    }

    // Clicks the button `button` of the overrides list of `root`: in the row with `rowText`, or at the foot of the list
    // for an empty text.
    void ClickInOverridesList(ECS::EntityHandle root, StringId button, std::string_view rowText)
    {
        Editor::PrefabBar bar(m_World, root, &Notifications(), &m_Undo, {}, {}, {}, {});
        Editor::PrefabOverridesList* list = OverridesListOf(bar);
        ASSERT_NE(list, nullptr);
        list->Open(bar, root);
        UIElement* found = rowText.empty() ? list->FindById(button) : nullptr;
        std::vector<UIElement*> rows;
        CollectListRows(*list, rows);
        for (UIElement* row : rows)
            if (!rowText.empty() && ShownText(*row).find(rowText) != std::string::npos)
                found = row->FindById(button);
        auto* clicked = dynamic_cast<Button*>(found);
        ASSERT_NE(clicked, nullptr) << "the list has no such button for '" << rowText << "'";
        clicked->TriggerClick();
    }

    ECS::World m_World;
    Editor::UndoRedoService m_Undo;
};

// The points of a spline are in the spline service, and its component only names them. A step of the prefab menu and of
// the overrides list must bring them back too.
class PrefabSplineUndoTests : public PrefabOverridesListTests
{
  protected:
    using Points = std::vector<float>;

    void SetUp() override
    {
        PrefabOverridesListTests::SetUp();
        StartSplineService();
        KeepReleasedSplines(true);
        SplineECS::SplineService::RegisterWorldHooks(m_World);
    }

    // The editor keeps the splines of its world for an undo. A world that keeps none frees a spline with its component.
    void KeepReleasedSplines(bool keep)
    {
        SplineECS::SplineService::Get().KeepReleasedSplinesOf(keep ? m_World.GetWorldId() : 0u);
    }

    ECS::EntityHandle PlaceFence()
    {
        return PlaceAt(m_World, WriteAsset("Fence.prefab", kFencePrefab), 0.0f, 0.0f, 0.0f);
    }

    // Adds a spline with a point at each X, without an undo step.
    void GiveSpline(ECS::EntityHandle entity, const Points& points)
    {
        SplineECS::SplineService& splines = SplineECS::SplineService::Get();
        const SplineECS::SplineHandle made = splines.CreateSpline();
        for (const float x : points)
            splines.GetSplineData(made)->AddPoint({x, 0.0f, 0.0f});
        m_World.AddComponentImmediate(entity, Components::SplineComponent{made.Index(), made.Generation(), 5.0f});
        Editor::NotifyWorldStructure(&Notifications(), &m_World);
    }

    // Runs the menu entry of a component that the prefab does not have.
    void RemoveSplineFromInstance(ECS::EntityHandle root)
    {
        const auto menu =
            OverrideMenuOf(m_World, root, ECS::GetComponentTypeId<Components::SplineComponent>(), "", m_Undo);
        ASSERT_EQ(LabelsOf(menu), (std::vector<std::string>{"Apply to prefab 'Crate'", "Remove Spline from instance"}));
        menu[1].Run();
        ASSERT_FALSE(m_World.HasComponent<Components::SplineComponent>(root));
    }

    // An edit of the points as the spline tool makes it.
    void EditPoints(ECS::EntityHandle entity, const std::function<void(Spline::SplineData*)>& edit)
    {
        Editor::SplineUndo::CommitSplineDataOneShot(SplineECS::SplineService::TryGet(), SplineOf(m_World, entity),
                                                    &m_World, entity, &Notifications(), &m_Undo, "Edit points", edit);
    }

    void MoveLastPoint(ECS::EntityHandle entity)
    {
        EditPoints(entity, [](Spline::SplineData* spline) { spline->SetPointPosition(1u, {9.0f, 0.0f, 0.0f}); });
        ASSERT_EQ(PointsOf(m_World, entity), (Points{1.0f, 9.0f}));
    }
};

TEST_F(PrefabSplineUndoTests, AnUndoOfTheRemovalOfAnAddedSplineGivesItsPointsBack)
{
    const ECS::EntityHandle root = PlaceAt(m_World, WriteAsset("Crate.prefab", kTwoProbePrefab), 0.0f, 0.0f, 0.0f);
    GiveSpline(root, {1.0f, 2.0f, 3.0f});
    ASSERT_NO_FATAL_FAILURE(RemoveSplineFromInstance(root));

    m_Undo.Undo();
    EXPECT_EQ(PointsOf(m_World, root), (Points{1.0f, 2.0f, 3.0f}));
    SaveScene(m_World, "Undone.scene");
    EXPECT_NE(ReadFileText(m_Folder / "Undone.scene").find("Spline.point2.position = (3, 0, 0)"), std::string::npos)
        << "the next save writes the spline without its points";
    m_Undo.Redo();
    EXPECT_FALSE(m_World.HasComponent<Components::SplineComponent>(root));
    m_Undo.Undo();
    EXPECT_EQ(PointsOf(m_World, root), (Points{1.0f, 2.0f, 3.0f}));
}

// When the removal frees the spline, the next new spline gets its number, and the undo makes a new one. A spline that is
// kept keeps its number. The undo of a delete has only the bytes of the component, so it needs the kept one.
TEST_F(PrefabSplineUndoTests, AnUndoLeavesTheSplineThatTookTheOldNumberAlone)
{
    enum class Way
    {
        RemovalThatFrees,
        RemovalThatKeeps,
        DeleteThatKeeps,
    };
    for (const Way way : {Way::RemovalThatFrees, Way::RemovalThatKeeps, Way::DeleteThatKeeps})
    {
        SCOPED_TRACE(static_cast<int>(way));
        KeepReleasedSplines(way != Way::RemovalThatFrees);
        const ECS::EntityHandle root = PlaceAt(m_World, WriteAsset("Crate.prefab", kTwoProbePrefab), 0.0f, 0.0f, 0.0f);
        GiveSpline(root, {1.0f, 2.0f});
        const SplineECS::SplineHandle old = SplineOf(m_World, root);
        if (way == Way::DeleteThatKeeps)
            m_Undo.Execute(std::make_unique<Editor::DeleteEntitiesCommand>("Delete", &m_World, &Notifications(),
                                                                           std::vector<ECS::EntityHandle>{root}));
        else
            ASSERT_NO_FATAL_FAILURE(RemoveSplineFromInstance(root));

        const ECS::EntityHandle other = m_World.CreateEntity();
        GiveSpline(other, {7.0f, 8.0f});
        ASSERT_EQ(SplineOf(m_World, other).Index() == old.Index(), way == Way::RemovalThatFrees);

        m_Undo.Undo();
        EXPECT_EQ(PointsOf(m_World, other), (Points{7.0f, 8.0f}))
            << "the undo wrote into the spline of the other object";
        EXPECT_EQ(PointsOf(m_World, root), (Points{1.0f, 2.0f}));
        ASSERT_NO_FATAL_FAILURE(MoveLastPoint(root));
        EXPECT_EQ(PointsOf(m_World, other), (Points{7.0f, 8.0f})) << "both objects name one spline";
    }
}

TEST_F(PrefabSplineUndoTests, AnUndoOfARevertGivesTheMovedPointBack)
{
    for (const bool isRevertAll : {false, true})
    {
        SCOPED_TRACE(isRevertAll ? "Revert all" : "the row of the point");
        const ECS::EntityHandle root = PlaceFence();
        ASSERT_EQ(PointsOf(m_World, root), (Points{1.0f, 2.0f}));
        ASSERT_NO_FATAL_FAILURE(MoveLastPoint(root));

        ASSERT_NO_FATAL_FAILURE(ClickInOverridesList(
            root, isRevertAll ? "prefab-overrides-revert-all"_sid : "prefab-override-revert"_sid,
            isRevertAll ? "" : "Point 1"));
        ASSERT_EQ(PointsOf(m_World, root), (Points{1.0f, 2.0f}));

        m_Undo.Undo();
        EXPECT_EQ(PointsOf(m_World, root), (Points{1.0f, 9.0f})) << "after the undo of the revert";
        m_Undo.Redo();
        EXPECT_EQ(PointsOf(m_World, root), (Points{1.0f, 2.0f})) << "after the redo of the revert";
        m_Undo.Undo();
        m_Undo.Undo();
        EXPECT_EQ(PointsOf(m_World, root), (Points{1.0f, 2.0f})) << "after the undo of the move";
    }
}

// The points change without a step when the prefab file changes, and when a game moves them in Play.
TEST_F(PrefabSplineUndoTests, AnUndoOfAnotherValueLeavesThePointsThatChangedSince)
{
    const ECS::EntityHandle root = PlaceFence();
    const float32 radius = m_World.GetComponent<Components::SplineComponent>(root)->DefaultRadius;
    ASSERT_TRUE(Editor::CommitEntityComponentsEdit(
        m_World, root, &m_Undo, &Notifications(), "Set radius",
        [&]
        {
            m_World.GetComponentForWrite<Components::SplineComponent>(root)->DefaultRadius = radius + 1.0f;
            return true;
        }));
    ASSERT_EQ(m_Undo.GetUndoCount(), 1u);
    SplineECS::SplineService::Get().GetSplineData(SplineOf(m_World, root))->SetPointPosition(1u, {9.0f, 0.0f, 0.0f});

    m_Undo.Undo();
    EXPECT_EQ(m_World.GetComponent<Components::SplineComponent>(root)->DefaultRadius, radius);
    EXPECT_EQ(PointsOf(m_World, root), (Points{1.0f, 9.0f}))
        << "the undo gives the instance older points than its prefab";
}

TEST_F(PrefabSplineUndoTests, AnUndoOfAnApplyLeavesTheMovedPointOnTheInstance)
{
    const ECS::EntityHandle root = PlaceFence();
    ASSERT_NO_FATAL_FAILURE(MoveLastPoint(root));
    ASSERT_NO_FATAL_FAILURE(ClickInOverridesList(root, "prefab-overrides-apply-all"_sid, ""));
    ASSERT_NE(ReadFileText(m_Folder / "Fence.prefab").find("(9, 0, 0)"), std::string::npos);
    ASSERT_EQ(PointsOf(m_World, root), (Points{1.0f, 9.0f}));

    m_Undo.Undo();
    EXPECT_EQ(ReadFileText(m_Folder / "Fence.prefab").find("(9, 0, 0)"), std::string::npos);
    EXPECT_EQ(PointsOf(m_World, root), (Points{1.0f, 9.0f}))
        << "the undo takes the point that the user moved before the apply";
}

namespace
{
// Crates with a probe on the lid. A person switches it with the dot of the Inspector.
class PrefabSwitchTests : public PrefabOverridesListTests
{
  protected:
    static constexpr std::string_view kLid = "[prefab version=1]\n[entity id=\"root\"]\n"
                                             "[entity id=\"lid\" parent=\"root\"]\nName.value = \"Lid\"\n"
                                             "Transform.position = (0, 0, 0)\n";
    static constexpr std::string_view kIntensity = "ReflectionProbe.Intensity = 1\n";
    static constexpr std::string_view kOff = "ReflectionProbe.enabled = false\n";

    static std::string Text(std::string_view first, std::string_view second = {})
    {
        return std::string(kLid).append(first).append(second);
    }

    ECS::EntityHandle PlaceCrate(const std::string& prefab)
    {
        return PlaceAt(m_World, PutCrate(prefab), 0.0f, 0.0f, 0.0f);
    }

    // A file that is there already changes through the engine, which keeps the prefab loaded.
    std::filesystem::path PutCrate(const std::string& prefab)
    {
        const std::filesystem::path file = m_Folder / "Crate.prefab";
        if (std::filesystem::exists(file))
            ChangeFile(prefab);
        else
            WriteAsset("Crate.prefab", prefab);
        return file;
    }

    ECS::EntityHandle LidOf(ECS::EntityHandle root) { return Components::ChildrenOf(m_World, root).front(); }

    void SwitchProbe(ECS::EntityHandle entity, bool isOn)
    {
        Editor::CommitComponentEnabledToggle(m_World, &m_Undo, &Notifications(), entity, {}, m_Probe,
                                             "Reflection Probe", isOn);
        ASSERT_EQ(IsProbeOn(entity), isOn);
    }

    bool IsProbeOn(ECS::EntityHandle entity) const { return m_World.IsComponentEnabled(entity, m_Probe); }

    void ChangeFile(const std::string& prefab)
    {
        std::string error;
        ASSERT_TRUE(WritePrefabText(m_Folder / "Crate.prefab", prefab, error)) << error;
    }

    // The lines that a save writes for the lid of the one crate.
    std::vector<std::string> LinesOfTheLid()
    {
        SaveScene(m_World, "Saved.scene");
        std::istringstream text(ReadFileText(m_Folder / "Saved.scene"));
        std::vector<std::string> lines;
        for (std::string line; std::getline(text, line);)
            if (line.starts_with("lid/"))
                lines.push_back(line);
        return lines;
    }

    using Lines = std::vector<std::string>;

    const ECS::ComponentTypeId m_Probe = ECS::GetComponentTypeId<Components::ReflectionProbe>();
};
} // namespace

// The file switches the probe on and off in an open scene. A value that the person set in it stays, and is the only
// override.
TEST_F(PrefabSwitchTests, AnOpenInstanceFollowsTheSwitchOfTheFile)
{
    const ECS::EntityHandle lid = LidOf(PlaceCrate(Text(kOff, kIntensity)));
    ASSERT_FALSE(IsProbeOn(lid));
    m_World.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = 5.0f;
    for (const bool isOn : {true, false, true})
    {
        ASSERT_NO_FATAL_FAILURE(ChangeFile(isOn ? Text(kIntensity) : Text(kOff, kIntensity)));
        EXPECT_EQ(IsProbeOn(lid), isOn);
        EXPECT_EQ(LinesOfTheLid(), Lines{"lid/ReflectionProbe.Intensity = 5"});
    }
}

// The file switches the probe the way that the person had switched it, and back. What the person did stays. No save and
// open is in between: an open records it.
TEST_F(PrefabSwitchTests, TheSwitchOfThePersonStaysWhenTheFileSwitchesTheSameWayAndBack)
{
    for (const bool isOn : {false, true})
    {
        SCOPED_TRACE(isOn ? "the person switched it on" : "the person switched it off");
        const std::string first = isOn ? Text(kOff, kIntensity) : Text(kIntensity);
        const std::string second = isOn ? Text(kIntensity) : Text(kOff, kIntensity);
        m_World.Clear();
        const ECS::EntityHandle lid = LidOf(PlaceCrate(first));
        ASSERT_NO_FATAL_FAILURE(SwitchProbe(lid, isOn));
        ASSERT_NO_FATAL_FAILURE(ChangeFile(second));
        ASSERT_NO_FATAL_FAILURE(ChangeFile(first));

        EXPECT_EQ(IsProbeOn(lid), isOn);
        EXPECT_EQ(LinesOfTheLid(),
                  Lines{isOn ? "lid/ReflectionProbe.enabled = true" : "lid/ReflectionProbe.enabled = false"});
    }
}

// The prefab file has a line only for a component that is off. So there is no line that says "on".
TEST_F(PrefabSwitchTests, ARevertSwitchesAComponentOnThatTheInstanceSwitchedOff)
{
    for (const bool isRevertAll : {false, true})
    {
        SCOPED_TRACE(isRevertAll ? "Revert all" : "the row of the switch");
        const ECS::EntityHandle root = PlaceCrate(Text(kIntensity));
        const ECS::EntityHandle lid = LidOf(root);
        ASSERT_NO_FATAL_FAILURE(SwitchProbe(lid, false));
        const float intensity = isRevertAll ? 2.0f : 1.0f;
        const double height = isRevertAll ? 5.0 : 0.0;
        m_World.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = intensity;
        MoveTo(m_World, lid, Vector3{0.0f, isRevertAll ? 5.0f : 0.0f, 0.0f}, Quaternion());
        Editor::NotifyWorldStructure(&Notifications(), &m_World);
        const auto heightOfTheLid = [this, lid]
        { return m_World.GetComponent<Components::Transform>(lid)->GetPosition().Y; };
        const std::size_t steps = m_Undo.GetUndoCount();
        Editor::TestStubs::LastSceneViewNotice().clear();

        ASSERT_NO_FATAL_FAILURE(ClickInOverridesList(
            root, isRevertAll ? "prefab-overrides-revert-all"_sid : "prefab-override-revert"_sid,
            isRevertAll ? "" : "Enabled"));
        EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), "");
        EXPECT_EQ(m_Undo.GetUndoCount(), steps + 1);
        EXPECT_TRUE(IsProbeOn(lid));
        EXPECT_FLOAT_EQ(IntensityOf(m_World, lid), 1.0f);
        EXPECT_DOUBLE_EQ(heightOfTheLid(), 0.0);

        m_Undo.Undo();
        EXPECT_FALSE(IsProbeOn(lid)) << "after the undo";
        EXPECT_FLOAT_EQ(IntensityOf(m_World, lid), intensity);
        EXPECT_DOUBLE_EQ(heightOfTheLid(), height);
        m_Undo.Redo();
        EXPECT_TRUE(IsProbeOn(lid)) << "after the redo";
        EXPECT_FLOAT_EQ(IntensityOf(m_World, lid), 1.0f);
    }
}

// The refused one is the first. A revert of it alone records no step.
TEST_F(PrefabSwitchTests, ARefusedOverrideStaysAndTheOthersGoBackInOneStep)
{
    const ECS::EntityHandle lid = LidOf(PlaceCrate(Text(kIntensity)));
    ASSERT_NO_FATAL_FAILURE(SwitchProbe(lid, false));
    m_World.GetComponentForWrite<Components::ReflectionProbe>(lid)->Intensity = 2.0f;
    Editor::NotifyWorldStructure(&Notifications(), &m_World);
    const std::size_t steps = m_Undo.GetUndoCount();
    const auto revert = [this, lid](std::initializer_list<const char*> fields)
    {
        std::vector<Scene::PrefabOverrideTarget> targets;
        for (const char* field : fields)
            targets.push_back({lid, {Scene::PrefabOverrideKind::Field, "ReflectionProbe", field}});
        Editor::RevertPrefabOverridesAsOneStep(m_World, targets, &m_Undo, &Notifications(), "Revert");
    };
    revert({"nickname"});
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), "Reflection Probe Nickname is not in the prefab.");
    EXPECT_EQ(m_Undo.GetUndoCount(), steps);

    revert({"nickname", "enabled", "Intensity"});
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "Reflection Probe Nickname is not in the prefab. The other overrides went back to the prefab.");
    EXPECT_EQ(m_Undo.GetUndoCount(), steps + 1);
    EXPECT_TRUE(IsProbeOn(lid));
    EXPECT_FLOAT_EQ(IntensityOf(m_World, lid), 1.0f);

    m_Undo.Undo();
    EXPECT_FALSE(IsProbeOn(lid));
    EXPECT_FLOAT_EQ(IntensityOf(m_World, lid), 2.0f);
}

// The apply writes no line for a component that is on: it takes the line away that switches it off. The other instances
// follow the file, also when the undo gives it its old text back.
TEST_F(PrefabSwitchTests, AnApplyOfTheSwitchChangesTheFileAndTheOtherInstances)
{
    struct Case
    {
        std::string Before;
        std::string After;
        bool IsOn;
    };
    for (const Case& applied : {Case{Text(kIntensity), Text(kIntensity, kOff), false},
                                Case{Text(kOff, kIntensity), Text(kIntensity), true},
                                Case{Text(kOff), Text("ReflectionProbe\n"), true}})
    {
        SCOPED_TRACE(applied.Before);
        const ECS::EntityHandle root = PlaceCrate(applied.Before);
        const ECS::EntityHandle other = PlaceCrate(applied.Before);
        ASSERT_NO_FATAL_FAILURE(SwitchProbe(LidOf(root), applied.IsOn));
        Editor::TestStubs::LastSceneViewNotice().clear();

        ASSERT_NO_FATAL_FAILURE(ClickInOverridesList(root, "prefab-override-apply"_sid, "Enabled"));
        EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(), "");
        EXPECT_EQ(ReadFileText(m_Folder / "Crate.prefab"), applied.After);
        EXPECT_EQ(IsProbeOn(LidOf(other)), applied.IsOn);
        m_Undo.Undo();
        EXPECT_EQ(ReadFileText(m_Folder / "Crate.prefab"), applied.Before);
        EXPECT_NE(IsProbeOn(LidOf(other)), applied.IsOn) << "the other instance after the undo";
        EXPECT_EQ(IsProbeOn(LidOf(root)), applied.IsOn) << "the undo of the apply took the click of the person back";
    }
}

// The prefab that is applied to does not have the line that switches the probe off, so the apply cannot take it away.
TEST_F(PrefabSwitchTests, AnApplyOfOnIsRefusedWhenAPrefabMadeFromTheFileSwitchesItOff)
{
    const std::string crate = Text(kIntensity);
    WriteAsset("Crate.prefab", crate);
    const std::string variant = "[prefab version=1]\n[resource id=\"crate\" path=\"" +
                                m_Folder.filename().generic_string() +
                                "/Crate.prefab\"]\n[prefab id=\"root\" source=\"crate\"]\n"
                                "lid/ReflectionProbe.enabled = false\n";
    const ECS::EntityHandle root = PlaceAt(m_World, WriteAsset("Dark.prefab", variant), 0.0f, 0.0f, 0.0f);
    ASSERT_TRUE(root.IsValid());
    ASSERT_FALSE(IsProbeOn(LidOf(root)));
    ASSERT_NO_FATAL_FAILURE(SwitchProbe(LidOf(root), true));
    const std::size_t steps = m_Undo.GetUndoCount();

    ASSERT_NO_FATAL_FAILURE(ClickInOverridesList(root, "prefab-override-apply"_sid, "Enabled"));
    EXPECT_EQ(Editor::TestStubs::LastSceneViewNotice(),
              "Cannot apply Reflection Probe Enabled to the prefab: Crate.prefab does not switch the component off. A "
              "prefab that is made from it does. Switch the component on there.");
    EXPECT_EQ(ReadFileText(m_Folder / "Crate.prefab"), crate);
    EXPECT_EQ(m_Undo.GetUndoCount(), steps);
    EXPECT_TRUE(IsProbeOn(LidOf(root)));
}

// The comparison with the prefab has a line for a component that is on. No file gets it: neither the prefab that takes
// a component of the instance, nor a scene, which is the same file after an open and a save.
TEST_F(PrefabSwitchTests, NoFileGetsALineForAComponentThatIsOn)
{
    const std::string noProbe = Text("");
    const ECS::EntityHandle root = PlaceCrate(noProbe);
    m_World.AddComponentImmediate(LidOf(root), Components::ReflectionProbe{});
    Editor::NotifyWorldStructure(&Notifications(), &m_World);
    ASSERT_NO_FATAL_FAILURE(ClickInOverridesList(root, "prefab-overrides-apply-all"_sid, ""));
    const std::string applied = ReadFileText(m_Folder / "Crate.prefab");
    EXPECT_NE(applied.find("ReflectionProbe.Intensity"), std::string::npos) << applied;
    EXPECT_EQ(applied.find("enabled"), std::string::npos) << applied;

    struct Case
    {
        std::string Prefab;
        std::string Lines;
    };
    for (const Case& saved : {Case{Text(kIntensity), "lid/ReflectionProbe.Intensity = 2\n"},
                              Case{Text(kIntensity), "lid/ReflectionProbe.enabled = false\n"},
                              Case{Text(kOff, kIntensity),
                                   "lid/ReflectionProbe.Intensity = 2\nlid/ReflectionProbe.enabled = true\n"}})
    {
        SCOPED_TRACE(saved.Lines);
        PutCrate(saved.Prefab);
        WriteAsset("Yard.scene", YardScene(m_Folder, saved.Lines));
        std::array<std::string, 2> texts;
        for (std::string& text : texts)
        {
            ECS::World world;
            Editor::SceneDocumentManager document;
            ASSERT_TRUE(OpenSceneWithOneInstance(document, world, m_Folder / "Yard.scene").IsValid());
            ASSERT_NO_FATAL_FAILURE(SaveScene(world, "Yard.scene"));
            text = ReadFileText(m_Folder / "Yard.scene");
        }
        EXPECT_NE(texts[0].find("\n" + saved.Lines), std::string::npos) << texts[0];
        EXPECT_EQ(texts[0].find("enabled = true") != std::string::npos,
                  saved.Lines.find("enabled = true") != std::string::npos)
            << texts[0];
        EXPECT_EQ(texts[1], texts[0]);
    }
}
