// The engine's prefab library: what makes a prefab resident, the spawn of one that is not, the
// generations of a rebuild and the cleanup of a failed build. Each test boots a headless engine,
// whose library the scene loads and the spawns use.

#include "EngineLogCapture.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/AssetRef.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/SceneEntityTag.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ClonePlan.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentLayoutReloadMigrator.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Component/ComponentTypeName.h"
#include "ECS/ECSTemplates.h"
#include "ECS/ModuleRegistration.h"
#include "ECS/Query.h"
#include "ECS/Reflection.h"
#include "ECS/UnresolvedComponentStore.h"
#include "ECS/World.h"
#include "ECS/WorldTestAccess.h"
#include "ECSModules/Rendering/Systems/TransformHierarchySystem.h"
#include "Engine/Rendering/PrimitiveGenerator.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Mathematics/Angle.h"
#include "Memory/AllocationCountScope.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/DrivenFieldListerLedger.h"
#include "Scene/DrivenFields.h"
#include "Scene/KeptComponentResolver.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/PrefabSpawn.h"
#include "Scene/ReflectionSceneSchema.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scripting/ScriptsConfig.h"
#include "Types/StringUtils.h"
#include "SceneProbeRegistration.h"
#include "ShearedNodeBasis.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

// A component with a PrefabRef field, as a game's spawner would author one.
struct PrefabSpawnerProbe
{
    GameEngine::Components::PrefabRef Prefab;
};
GE_REFLECT(PrefabSpawnerProbe, Prefab);

// A component with an entity field, as a trigger that opens a gate would author one.
struct PrefabLinkProbe
{
    GameEngine::ECS::EntityHandle Target;
};
GE_REFLECT(PrefabLinkProbe, Target);

// A component with an array field, as a speaker's per-channel gains would author one.
struct PrefabArrayProbe
{
    float Gains[3] = {1.0f, 1.0f, 1.0f};
};
GE_REFLECT(PrefabArrayProbe, Gains);

// A component that sets Name.value and Transform.position of the entity it names each frame, as a sky sets its sun.
struct DrivenFieldProbe
{
    GameEngine::ECS::EntityHandle Target;
};
GE_REFLECT(DrivenFieldProbe, Target);

// Components of a module that registers after a scene loads: no test registers them before their test.
// The tests that register them run once per process, because a type registration is process-wide.
struct LateSpawnerProbe
{
    GameEngine::Components::PrefabRef Prefab;
};
GE_REFLECT(LateSpawnerProbe, Prefab);

struct LateMarkerProbe
{
    std::int32_t Value = 0;
};
GE_REFLECT(LateMarkerProbe, Value);

// A late type that the ECS has no handler for: no code in this test binary adds it by its type.
struct LateHandlerlessProbe
{
    std::int32_t Value = 0;
};
GE_REFLECT(LateHandlerlessProbe, Value);

struct LatePathSpawnerProbe
{
    GameEngine::Components::PrefabRef Prefab;
};
GE_REFLECT(LatePathSpawnerProbe, Prefab);

struct LateTallyProbe
{
    std::int32_t Count = 0;
    std::int32_t Limit = 0;
};
GE_REFLECT(LateTallyProbe, Count, Limit);

struct LateRenamedFieldProbe
{
    std::int32_t Value = 0;
};
GE_REFLECT(LateRenamedFieldProbe, Value);

struct LateTwiceSavedProbe
{
    std::int32_t Count = 0;
    std::int32_t Limit = 0;
};
GE_REFLECT(LateTwiceSavedProbe, Count, Limit);

// Late components with an entity field, as a trigger that opens a gate would author one.
struct LateLinkProbe
{
    GameEngine::ECS::EntityHandle Target;
};
GE_REFLECT(LateLinkProbe, Target);

struct LateDanglingLinkProbe
{
    GameEngine::ECS::EntityHandle Target;
};
GE_REFLECT(LateDanglingLinkProbe, Target);

struct LateSavedLinkProbe
{
    GameEngine::ECS::EntityHandle Target;
};
GE_REFLECT(LateSavedLinkProbe, Target);

struct LateAdditiveLinkProbe
{
    GameEngine::ECS::EntityHandle Target;
};
GE_REFLECT(LateAdditiveLinkProbe, Target);

struct LatePrefabLinkProbe
{
    GameEngine::ECS::EntityHandle Target;
};
GE_REFLECT(LatePrefabLinkProbe, Target);

struct LateDestroyedLinkProbe
{
    GameEngine::ECS::EntityHandle Target;
};
GE_REFLECT(LateDestroyedLinkProbe, Target);

namespace GameEngine
{
namespace
{

constexpr std::string_view kNotResidentMessage =
    "Prefab Soldier.prefab is not loaded. Reference it from a PrefabRef field of a component in the scene, or "
    "place an instance in the scene.";

constexpr std::string_view kSoldierPrefab = "[prefab version=1]\n"
                                            "[entity id=\"root\"]\n"
                                            "[entity id=\"rifle\" parent=\"root\"]\n";

// The end of the world's memory refusal sentence, which a load error that memory caused ends with.
constexpr std::string_view kNoMemorySentence =
    "the process has no memory for more entities. Remove objects, or build each repeated object from fewer entities.";

// Slot-table block k holds 16 * 2^k slots, so blocks 0 to 7 hold 4,080 and block 8 holds the next 4,096.
constexpr std::size_t kSlotsBeforeBlock8 = 4080;
constexpr std::size_t kFirstBlockSlots = 16;
// The entity limit that the limit tests set through WorldTestAccess, so a world reaches it without kMaxEntities entities.
constexpr std::size_t kTestEntityLimit = 1'000;

ECS::WorldConfig SlotsBeforeBlock8Config()
{
    ECS::WorldConfig config;
    config.ExpectedEntityCount = kSlotsBeforeBlock8;
    return config;
}

// Creates entities in `world` until it has issued the `reservedSlots` slots that its config reserved, the end of a
// block, so its next new slot needs the next block. Returns the bytes that block asks operator new for, also recorded
// in the test's XML.
std::size_t FillToNextSlotBlock(ECS::World& world, std::size_t reservedSlots)
{
    while (world.GetEntityIndexBound() < reservedSlots)
        world.CreateEntity();
    const std::size_t bytes = ECS::WorldTestAccess::SlotBlockRequestBytes(reservedSlots + kFirstBlockSlots);
    ::testing::Test::RecordProperty("SlotBlockRequestBytes", bytes);
    return bytes;
}

// The registries are process-wide, so the probes join them once.
void EnsureProbeRegistered()
{
    static const bool registered = []
    {
        RegisterProbe<PrefabSpawnerProbe>("PrefabSpawnerProbe");
        RegisterProbe<PrefabLinkProbe>("PrefabLinkProbe");
        RegisterProbe<PrefabArrayProbe>("PrefabArrayProbe");
        RegisterProbe<DrivenFieldProbe>("DrivenFieldProbe");
        return true;
    }();
    ASSERT_TRUE(registered);
}

// Registers `Probe` as a module that loads after a scene does: the registries and the component handler.
template <typename Probe>
void RegisterLateProbe(const char* schemaName)
{
    RegisterProbe<Probe>(schemaName);
    ECS::World registration;
    registration.AddComponentImmediate(registration.CreateEntity(), Probe{});
}

// 32-bit integer fields named `names`, at consecutive offsets.
std::vector<ECS::FieldInfo> Int32Fields(std::initializer_list<std::string_view> names)
{
    std::vector<ECS::FieldInfo> table;
    for (const std::string_view field : names)
        table.push_back(ECS::FieldInfo{field, static_cast<std::uint32_t>(table.size() * sizeof(std::int32_t)),
                                       sizeof(std::int32_t), ECS::FieldTypeId::Int32});
    return table;
}

// The bytes of a component with the fields `table`: the end of its last field, and at least one
// 32-bit word, so a component with no field has a size.
std::size_t LayoutSize(std::span<const ECS::FieldInfo> table)
{
    std::size_t size = sizeof(std::int32_t);
    for (const ECS::FieldInfo& field : table)
        size = std::max<std::size_t>(size, field.Offset + field.Size);
    return size;
}

// Gives the component `type` the layout a game module's registrars give it: the fields `table`,
// each 0 by default.
void RegisterModuleLayout(ECS::ComponentTypeId type, const std::string& name, std::span<const ECS::FieldInfo> table)
{
    ECS::ComponentFieldRegistry::RegisterOwned(type, table, name);
    const std::vector<std::uint8_t> defaults(LayoutSize(table), 0);
    ECS::ComponentFactory::RegisterDefaultBytes(type, defaults.data(), defaults.size(), true);
}

// Registers a component by name, with the fields `table`, as a scene reads and saves it: inside the
// registration bracket of a native game module when `moduleId` is not empty, else as an engine type.
ECS::ComponentTypeId RegisterComponentOf(std::string_view moduleId, const std::string& name,
                                         std::span<const ECS::FieldInfo> table)
{
    if (!moduleId.empty())
        ECS::SetActiveRegistrationModule(moduleId, 1);
    const ECS::ComponentTypeId type = ECS::ComponentRegistry::RegisterBlobComponent(name, LayoutSize(table));
    ECS::ClearActiveRegistrationModule();
    RegisterModuleLayout(type, name, table);
    Scene::SceneSchemaRegistry::Register(std::make_unique<Scene::ReflectionSceneSchema>(type, name));
    return type;
}

// Registers a component of a native game module with 32-bit integer fields named `fields`.
ECS::ComponentTypeId RegisterModuleComponent(const std::string& name, std::initializer_list<std::string_view> fields)
{
    return RegisterComponentOf("SwapGame", name, Int32Fields(fields));
}

// A module reload that gives `type` the fields `table`, as the editor runs it: the placed components
// migrate to the new layout, and then the kept scene lines apply.
void ReloadModuleLayout(ECS::World& world, ECS::ComponentTypeId type, const std::string& name,
                        std::span<const ECS::FieldInfo> table)
{
    ECS::ComponentLayoutReloadMigrator migrator;
    migrator.SnapshotLayouts();
    RegisterModuleLayout(type, name, table);
    (void)migrator.MigrateChangedLayouts(world);
    (void)Scene::ResolveKeptComponents(world);
}

// A module reload that gives `type` 32-bit integer fields named `fields`.
void ReloadModuleComponent(ECS::World& world, ECS::ComponentTypeId type, const std::string& name,
                           std::initializer_list<std::string_view> fields)
{
    ReloadModuleLayout(world, type, name, Int32Fields(fields));
}

// The 32-bit integer field at `index` of the component `type` of `entity`, or -1 when the entity
// does not hold the component.
std::int32_t ModuleField(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId type, std::size_t index)
{
    std::vector<std::uint8_t> bytes;
    if (!world.CaptureComponentBytes(entity, type, bytes) || bytes.size() < (index + 1) * sizeof(std::int32_t))
        return -1;
    std::int32_t value = 0;
    std::memcpy(&value, bytes.data() + index * sizeof(std::int32_t), sizeof(value));
    return value;
}

// The entity of `world` whose scene id is `id`, or an invalid handle.
ECS::EntityHandle FindBySceneId(ECS::World& world, std::string_view id)
{
    ECS::EntityHandle found{};
    world.Query<ECS::Read<Components::SceneEntityTag>>().Each(
        [&found, id](ECS::EntityHandle entity, const Components::SceneEntityTag& tag)
        {
            if (tag.View() == id)
                found = entity;
        });
    return found;
}

class PrefabLibraryTests : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        EnsureProbeRegistered();
        m_Capture.emplace(&m_Lines, Logger::LogLevel::Info);
        m_OriginalWorkingDirectory = std::filesystem::current_path();
        m_Workspace = TestUtils::MakeUniqueTempDirectory("PrefabLibraryTests");

        ApplicationConfig config{};
        config.WorkspaceDirectory = m_Workspace.string();
        config.AssetDirectory = "Assets";
        ScriptsConfig scriptsConfig{};
        scriptsConfig.disableClr = true;
        scriptsConfig.enableHotReload = false;
        scriptsConfig.enableAutoProjectGeneration = false;
        EngineCore::GetInstance().SetScriptsConfig(scriptsConfig);
        ASSERT_TRUE(EngineCore::GetInstance().Initialize(config));
        // The component handler a scene load reads the probe through, registered by a first add.
        ECS::World registration;
        registration.AddComponentImmediate(registration.CreateEntity(), PrefabSpawnerProbe{});
        registration.AddComponentImmediate(registration.CreateEntity(), PrefabLinkProbe{});
        registration.AddComponentImmediate(registration.CreateEntity(), PrefabArrayProbe{});
        registration.AddComponentImmediate(registration.CreateEntity(), DrivenFieldProbe{});
        m_Library = EngineCore::GetInstance().TryGetPrefabLibrary();
        ASSERT_NE(m_Library, nullptr);
        m_Resolver.emplace(EngineCore::GetInstance().GetAssetManager(), EngineCore::GetInstance().GetResolvedAssetRoot(),
                           Scene::AssetManagerSceneResolver::UnknownFile::Register);
    }

    void TearDown() override
    {
        m_Resolver.reset();
        EngineCore::GetInstance().Shutdown();
        std::error_code ec;
        std::filesystem::current_path(m_OriginalWorkingDirectory, ec);
        std::filesystem::remove_all(m_Workspace, ec);
    }

    std::filesystem::path Write(const std::string& file, std::string_view text)
    {
        const auto path = (EngineCore::GetInstance().GetResolvedAssetRoot() / file).lexically_normal();
        std::filesystem::create_directories(path.parent_path());
        std::ofstream(path, std::ios::binary) << text;
        return path;
    }

    GUID Register(const std::filesystem::path& path)
    {
        const auto result = EngineCore::GetInstance().GetAssetManager().GetRegistry().RegisterAssetByPath(path);
        EXPECT_TRUE(result.IsOk()) << path.string();
        return result.IsOk() ? result.Value() : GUID::Null();
    }

    Scene::SceneInstantiateResult Load(ECS::World& world, const std::string& file, std::string_view text)
    {
        return Reload(world, Write(file, text));
    }

    // Reads the scene file at `path` into `world`, as Load does.
    Scene::SceneInstantiateResult Reload(ECS::World& world, const std::filesystem::path& path)
    {
        Scene::SceneReadOptions options{};
        options.AssetResolver = &*m_Resolver;
        options.AssetRootOverride = m_Resolver->GetAssetRoot();
        return Scene::ReadSceneInto(world, path, options);
    }

    // Loads `scene` into `world` beside the entities it holds, with the first allocation of `blockBytes` denied.
    // Returns the load error, or a test failure when the load does not ask for that allocation or does not fail.
    std::string LoadBesideWithBlockDenied(ECS::World& world, const std::filesystem::path& scene, std::size_t blockBytes)
    {
        Scene::SceneReadOptions readOptions{};
        readOptions.AssetResolver = &*m_Resolver;
        readOptions.AssetRootOverride = m_Resolver->GetAssetRoot();
        Scene::SceneInstantiateOptions instantiateOptions{};
        instantiateOptions.ClearWorldFirst = false;
        const Memory::Testing::ScopedAllocationFault fault(blockBytes, 1u, Memory::Testing::FaultRepeat::Once);
        const auto result = Scene::ReadSceneInto(world, scene, readOptions, instantiateOptions);
        EXPECT_TRUE(fault.Fired()) << "the load did not ask for a slot block";
        if (result)
        {
            ADD_FAILURE() << "the load did not fail";
            return {};
        }
        return result.Error->message;
    }

    // Saves `world` to `file` under the asset root and returns the saved text in lower case.
    std::string SaveLowered(ECS::World& world, const std::string& file)
    {
        Scene::SceneWriteOptions options;
        options.assetResolver = &*m_Resolver;
        const std::filesystem::path path = EngineCore::GetInstance().GetResolvedAssetRoot() / file;
        const auto writeResult = Scene::WriteSceneFile(world, path, options);
        EXPECT_TRUE(writeResult) << writeResult.Error->message;
        std::ifstream stream(path, std::ios::binary);
        return ToLowerAscii(std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()));
    }

    std::size_t CountLines(std::string_view needle)
    {
        Logger::Log::Flush();
        return TestLog::CountLinesContaining(m_Lines, needle);
    }

    // The captured log, for a failure message.
    std::string Log() const
    {
        std::string text;
        for (const std::string& line : m_Lines)
            text += line + "\n";
        return text;
    }

    std::vector<std::string> m_Lines;
    std::optional<TestLog::ScopedEngineLogCapture> m_Capture;
    std::filesystem::path m_OriginalWorkingDirectory;
    std::filesystem::path m_Workspace;
    Scene::PrefabLibrary* m_Library = nullptr;
    std::optional<Scene::AssetManagerSceneResolver> m_Resolver;
};

// Design 3.1: a spawn of a prefab nothing references fails with the fix, logged once per prefab; a
// spawn after a scene with a PrefabRef to it loads succeeds, as a copy of the template.
TEST_F(PrefabLibraryTests, SpawnOfAnUnreferencedPrefabFailsWithTheFixAndSucceedsOnceASceneReferencesIt)
{
    const GUID soldier = Register(Write("Soldier.prefab", kSoldierPrefab));
    ASSERT_FALSE(soldier.IsNull());

    ECS::World world;
    EXPECT_FALSE(Scene::SpawnPrefab(world, soldier, Components::Transform{}, {}).IsValid());
    EXPECT_FALSE(Scene::SpawnPrefab(world, soldier, Components::Transform{}, {}).IsValid());
    EXPECT_EQ(CountLines(kNotResidentMessage), 1u) << "logged once per prefab\n" << Log();
    EXPECT_EQ(world.GetEntityCount(), 0u);

    const auto readResult = Load(world, "Barracks.scene",
                     "[scene name=\"Barracks\" version=1]\n"
                     "[entity id=\"spawner\"]\n"
                     "PrefabSpawnerProbe.Prefab = [path=\"Soldier.prefab\" guid=\"" + soldier.ToString() + "\"]\n");
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    ASSERT_EQ(m_Library->GetResidentCount(), 1u) << Log();

    const std::size_t before = world.GetEntityCount();
    const Components::Transform at = Components::Transform::FromTRS(
        Mathematics::WorldPosition{3.0, 0.0, 0.0}, Mathematics::Quaternion{}, Mathematics::Vector3{1.0f, 1.0f, 1.0f});
    const ECS::EntityHandle root = Scene::SpawnPrefab(world, soldier, at, {});
    ASSERT_TRUE(root.IsValid());
    EXPECT_EQ(world.GetEntityCount(), before + 2u);
    const auto* marker = world.GetComponent<Components::PrefabInstance>(root);
    ASSERT_NE(marker, nullptr);
    EXPECT_EQ(marker->Source, soldier);
    const auto* transform = world.GetComponent<Components::Transform>(root);
    ASSERT_NE(transform, nullptr);
    EXPECT_EQ(transform->GetPosition().X, 3.0);
}

// A scene's prefab instance that does not fit in the world's remaining room is not placed. The load error names
// the count needed, the room left, and the fix.
TEST_F(PrefabLibraryTests, AnInstanceLargerThanTheWorldsRoomIsNotPlacedAndTheErrorNamesTheRoomLeft)
{
    Register(Write("Soldier.prefab", kSoldierPrefab));
    ECS::World world;
    ECS::WorldTestAccess::SetEntityLimit(world, kTestEntityLimit);
    ASSERT_EQ(world.CreateBatchHandle(kTestEntityLimit - 1u).size(), kTestEntityLimit - 1u);
    ASSERT_EQ(world.GetEntityRoom(), 1u) << "the two-entity prefab must not fit";

    Scene::SceneReadOptions readOptions{};
    readOptions.AssetResolver = &*m_Resolver;
    readOptions.AssetRootOverride = m_Resolver->GetAssetRoot();
    Scene::SceneInstantiateOptions instantiateOptions{};
    instantiateOptions.ClearWorldFirst = false;
    const auto result = Scene::ReadSceneInto(world,
                                             Write("Barracks.scene", "[scene name=\"Barracks\" version=1]\n"
                                                                     "[resource id=\"soldier\" path=\"Soldier.prefab\"]\n"
                                                                     "[prefab id=\"soldier\" source=\"soldier\"]\n"),
                                             readOptions, instantiateOptions);

    ASSERT_FALSE(result);
    const std::string& message = result.Error->message;
    EXPECT_NE(message.find("The scene needs 2 entities, and the world has room for 1 more. "
                           "Unload a scene, or remove objects from this one."),
              std::string::npos)
        << message;
    EXPECT_EQ(message.find(world.DescribeEntityLimit()), std::string::npos) << message;
    EXPECT_EQ(message.find("re-save the prefab"), std::string::npos) << message;
    EXPECT_EQ(world.GetEntityCount(), kTestEntityLimit - 1u);
}

// A prefab instance refused for lack of entity room writes the world's "[ECS] World" pre-check refusal line once and
// leaves no partial entities in the world.
TEST_F(PrefabLibraryTests, AnInstanceRefusedForLackOfEntityRoomLogsTheWorldEntityLimitOnceAndLeaksNoEntities)
{
    Register(Write("Soldier.prefab", kSoldierPrefab));
    ECS::World world;
    ECS::WorldTestAccess::SetEntityLimit(world, kTestEntityLimit);
    ASSERT_EQ(world.CreateBatchHandle(kTestEntityLimit - 1u).size(), kTestEntityLimit - 1u);
    ASSERT_EQ(world.GetEntityRoom(), 1u) << "the two-entity prefab must not fit";

    const auto scenePath = Write("Barracks.scene", "[scene name=\"Barracks\" version=1]\n"
                                                   "[resource id=\"soldier\" path=\"Soldier.prefab\"]\n"
                                                   "[prefab id=\"soldier\" source=\"soldier\"]\n");
    Scene::SceneReadOptions readOptions{};
    readOptions.AssetResolver = &*m_Resolver;
    readOptions.AssetRootOverride = m_Resolver->GetAssetRoot();
    Scene::SceneInstantiateOptions instantiateOptions{};
    instantiateOptions.ClearWorldFirst = false;

    const auto firstResult = Scene::ReadSceneInto(world, scenePath, readOptions, instantiateOptions);
    ASSERT_FALSE(firstResult);
    EXPECT_EQ(world.GetEntityCount(), kTestEntityLimit - 1u);
    EXPECT_EQ(world.GetEntityRoom(), 1u);
    EXPECT_NE(firstResult.Error->message.find("The scene needs 2 entities, and the world has room for 1 more. "
                                              "Unload a scene, or remove objects from this one."),
              std::string::npos)
        << firstResult.Error->message;
    EXPECT_EQ(firstResult.Error->message.find(world.DescribeEntityLimit()), std::string::npos)
        << firstResult.Error->message;

    const std::string refusalPrefix = "[ECS] World " + std::to_string(world.GetWorldId()) + " refused ";
    const std::string expectedLine = refusalPrefix + "2 entities before creation (room for 1) at " +
                                     std::to_string(kTestEntityLimit - 1u) +
                                     " entities: the world has room for 1 more. Unload a scene, or remove objects.";
    EXPECT_EQ(CountLines(expectedLine), 1u) << Log();
    EXPECT_EQ(CountLines(world.DescribeEntityLimit()), 0u) << Log();
    EXPECT_EQ(CountLines("refused an entity"), 0u) << Log();

    const auto secondResult = Scene::ReadSceneInto(world, scenePath, readOptions, instantiateOptions);
    ASSERT_FALSE(secondResult);
    EXPECT_EQ(world.GetEntityCount(), kTestEntityLimit - 1u);
    EXPECT_EQ(CountLines(refusalPrefix), 1u) << "the world logs the refusal once until Clear\n" << Log();
}

// A scene entity that a full world refuses fails the load, and the load error names the room left and the fix.
TEST_F(PrefabLibraryTests, ASceneEntityThatAFullWorldRefusesFailsTheLoadAndTheErrorNamesTheRoomLeft)
{
    ECS::World world;
    ECS::WorldTestAccess::SetEntityLimit(world, kTestEntityLimit);
    ASSERT_EQ(world.CreateBatchHandle(kTestEntityLimit).size(), kTestEntityLimit);

    Scene::SceneReadOptions readOptions{};
    readOptions.AssetResolver = &*m_Resolver;
    readOptions.AssetRootOverride = m_Resolver->GetAssetRoot();
    Scene::SceneInstantiateOptions instantiateOptions{};
    instantiateOptions.ClearWorldFirst = false;
    const auto result = Scene::ReadSceneInto(
        world, Write("Camp.scene", "[scene name=\"Camp\" version=1]\n[entity id=\"tent\"]\n"), readOptions,
        instantiateOptions);

    ASSERT_FALSE(result);
    EXPECT_NE(result.Error->message.find("The scene needs 1 entity, and the world has room for 0 more. "
                                         "Unload a scene, or remove objects from this one."),
              std::string::npos)
        << result.Error->message;
    EXPECT_EQ(result.Error->message.find(world.DescribeEntityLimit()), std::string::npos) << result.Error->message;
}

// A clearing load of a plain scene past the entity limit fails with an empty world and names both the scene's count
// and the limit.
TEST_F(PrefabLibraryTests, APlainScenePastTheEntityLimitIsRefusedWithAnEmptyWorld)
{
    constexpr std::size_t kSmallLimit = 8;
    ECS::World world;
    ECS::WorldTestAccess::SetEntityLimit(world, kSmallLimit);
    ASSERT_EQ(world.CreateBatchHandle(2u).size(), 2u);

    std::string sceneText = "[scene name=\"TooMany\" version=1]\n";
    for (std::size_t entityIndex = 0; entityIndex < kSmallLimit + 1u; ++entityIndex)
        sceneText += "[entity id=\"e_" + std::to_string(entityIndex) + "\"]\n";

    const auto result = Load(world, "TooMany.scene", sceneText);

    ASSERT_FALSE(result);
    EXPECT_TRUE(result.Error->worldCleared);
    EXPECT_EQ(world.GetEntityCount(), 0u);
    EXPECT_EQ(world.GetEntityRoom(), kSmallLimit);
    const std::string& message = result.Error->message;
    EXPECT_NE(message.find("9 entities"), std::string::npos) << message;
    EXPECT_NE(message.find(world.DescribeEntityLimit()), std::string::npos) << message;

    const std::string expectedLine = "[ECS] World " + std::to_string(world.GetWorldId()) +
                                     " refused 9 entities before creation (room for 8) at 0 entities: " +
                                     world.DescribeEntityLimit();
    EXPECT_EQ(CountLines(expectedLine), 1u) << Log();
    EXPECT_EQ(CountLines("refused an entity"), 0u) << Log();
}

// An additive load of a scene larger than the world's entity limit fails without touching the existing entities.
// The load error and the world log name the limit.
TEST_F(PrefabLibraryTests, AnAdditiveSceneLargerThanTheWorldsEntityLimitNamesTheEntityLimit)
{
    constexpr std::size_t kSmallLimit = 4;
    ECS::World world;
    ECS::WorldTestAccess::SetEntityLimit(world, kSmallLimit);
    ASSERT_EQ(world.GetEntityLimit(), kSmallLimit);
    ASSERT_EQ(world.CreateBatchHandle(2u).size(), 2u);
    ASSERT_EQ(world.GetEntityRoom(), kSmallLimit - 2u);

    std::string sceneText = "[scene name=\"TooLargeForLimit\" version=1]\n";
    for (std::size_t entityIndex = 0; entityIndex < kSmallLimit + 1u; ++entityIndex)
        sceneText += "[entity id=\"e_" + std::to_string(entityIndex) + "\"]\n";

    Scene::SceneReadOptions readOptions{};
    readOptions.AssetResolver = &*m_Resolver;
    readOptions.AssetRootOverride = m_Resolver->GetAssetRoot();
    Scene::SceneInstantiateOptions instantiateOptions{};
    instantiateOptions.ClearWorldFirst = false;
    const auto result = Scene::ReadSceneInto(world, Write("TooLargeForLimit.scene", sceneText),
                                             readOptions, instantiateOptions);

    ASSERT_FALSE(result);
    EXPECT_FALSE(result.Error->worldCleared);
    EXPECT_EQ(world.GetEntityCount(), 2u);
    EXPECT_EQ(world.GetEntityRoom(), kSmallLimit - 2u);

    const std::string& message = result.Error->message;
    EXPECT_NE(message.find("The scene is not loaded (5 entities): " + world.DescribeEntityLimit()),
              std::string::npos)
        << message;
    EXPECT_EQ(message.find("Unload a scene"), std::string::npos) << message;

    const std::string expectedLine = "[ECS] World " + std::to_string(world.GetWorldId()) +
                                     " refused 5 entities before creation (room for 2) at 2 entities: " +
                                     world.DescribeEntityLimit();
    EXPECT_EQ(CountLines(expectedLine), 1u) << Log();
    EXPECT_EQ(CountLines("Unload a scene"), 0u) << Log();
    EXPECT_EQ(CountLines("refused an entity"), 0u) << Log();
}

// A scene whose plain entities and nested prefabs (including a nested child removal) exceed the room is refused before
// the first entity is created, for both clearing and additive loads.
TEST_F(PrefabLibraryTests, ASceneWithNestedPrefabsPastTheEntityLimitIsRefusedBeforeTheFirstCreate)
{
    Register(Write("Soldier.prefab", kSoldierPrefab));
    Register(Write("Squad.prefab", "[prefab version=1]\n"
                                   "[resource id=\"soldier\" path=\"Soldier.prefab\"]\n"
                                   "[entity id=\"root\"]\n"
                                   "[prefab id=\"lead\" source=\"soldier\" parent=\"root\"]\n"
                                   "[prefab id=\"wing\" source=\"soldier\" parent=\"root\"]\n"
                                   "-entity rifle\n"));

    const auto scenePath = Write("Platoon.scene", "[scene name=\"Platoon\" version=1]\n"
                                                  "[resource id=\"squad\" path=\"Squad.prefab\"]\n"
                                                  "[entity id=\"ground\"]\n"
                                                  "[entity id=\"light\"]\n"
                                                  "[prefab id=\"alpha\" source=\"squad\"]\n"
                                                  "[prefab id=\"bravo\" source=\"squad\"]\n");
    constexpr std::size_t kClearingLimit = 9;
    ECS::World clearingWorld;
    ECS::WorldTestAccess::SetEntityLimit(clearingWorld, kClearingLimit);
    ASSERT_EQ(clearingWorld.CreateBatchHandle(2u).size(), 2u);

    const auto clearingResult = Reload(clearingWorld, scenePath);
    ASSERT_FALSE(clearingResult);
    EXPECT_TRUE(clearingResult.Error->worldCleared);
    EXPECT_EQ(clearingWorld.GetEntityCount(), 0u);
    EXPECT_NE(clearingResult.Error->message.find("10 entities"), std::string::npos) << clearingResult.Error->message;
    EXPECT_NE(clearingResult.Error->message.find(clearingWorld.DescribeEntityLimit()), std::string::npos)
        << clearingResult.Error->message;

    ECS::World additiveWorld;
    ECS::WorldTestAccess::SetEntityLimit(additiveWorld, kClearingLimit);
    ASSERT_EQ(additiveWorld.CreateBatchHandle(5u).size(), 5u);
    ASSERT_EQ(additiveWorld.GetEntityRoom(), 4u);

    const auto additiveScenePath = Write("Detachment.scene", "[scene name=\"Detachment\" version=1]\n"
                                                             "[resource id=\"squad\" path=\"Squad.prefab\"]\n"
                                                             "[entity id=\"flag\"]\n"
                                                             "[prefab id=\"alpha\" source=\"squad\"]\n");
    Scene::SceneReadOptions readOptions{};
    readOptions.AssetResolver = &*m_Resolver;
    readOptions.AssetRootOverride = m_Resolver->GetAssetRoot();
    Scene::SceneInstantiateOptions instantiateOptions{};
    instantiateOptions.ClearWorldFirst = false;
    const auto additiveResult = Scene::ReadSceneInto(additiveWorld, additiveScenePath, readOptions, instantiateOptions);

    ASSERT_FALSE(additiveResult);
    EXPECT_FALSE(additiveResult.Error->worldCleared);
    EXPECT_EQ(additiveWorld.GetEntityCount(), 5u);
    EXPECT_EQ(additiveWorld.GetEntityRoom(), 4u);
    EXPECT_NE(additiveResult.Error->message.find("The scene needs 5 entities, and the world has room for 4 more. "
                                                 "Unload a scene, or remove objects from this one."),
              std::string::npos)
        << additiveResult.Error->message;
    EXPECT_EQ(additiveResult.Error->message.find(additiveWorld.DescribeEntityLimit()), std::string::npos)
        << additiveResult.Error->message;
}

// A scene whose root entities, disabled subscene root, enabled nested subscenes and subscene prefabs exceed the room
// is refused before creating even the first root entity.
TEST_F(PrefabLibraryTests, ASceneWithSubscenesAndPrefabsPastTheEntityLimitIsRefusedBeforeTheFirstCreate)
{
    Register(Write("Soldier.prefab", kSoldierPrefab));
    Write("Nested.scene", "[scene name=\"Nested\" version=1]\n[entity id=\"flag\"]\n");
    Write("Disabled.scene", "[scene name=\"Disabled\" version=1]\n"
                            "[entity id=\"ignored_a\"]\n"
                            "[entity id=\"ignored_b\"]\n");
    Write("Outpost.scene", "[scene name=\"Outpost\" version=1]\n"
                           "[resource id=\"soldier\" path=\"Soldier.prefab\"]\n"
                           "[resource id=\"nested\" path=\"Nested.scene\"]\n"
                           "[entity id=\"tower\"]\n"
                           "[prefab id=\"guard\" source=\"soldier\"]\n"
                           "[subscene id=\"inner\" source=\"nested\"]\n");
    const auto regionPath = Write("Region.scene", "[scene name=\"Region\" version=1]\n"
                                                  "[resource id=\"outpost\" path=\"Outpost.scene\"]\n"
                                                  "[resource id=\"disabled\" path=\"Disabled.scene\"]\n"
                                                  "[entity id=\"sky\"]\n"
                                                  "[entity id=\"sun\"]\n"
                                                  "[subscene id=\"parked\" source=\"disabled\"]\n"
                                                  "enabled = false\n"
                                                  "[subscene id=\"north\" source=\"outpost\"]\n");

    constexpr std::size_t kSmallLimit = 8;
    ECS::World clearingWorld;
    ECS::WorldTestAccess::SetEntityLimit(clearingWorld, kSmallLimit);
    ASSERT_EQ(clearingWorld.CreateBatchHandle(1u).size(), 1u);

    const auto clearingResult = Reload(clearingWorld, regionPath);
    ASSERT_FALSE(clearingResult);
    EXPECT_TRUE(clearingResult.Error->worldCleared);
    EXPECT_EQ(clearingWorld.GetEntityCount(), 0u);
    EXPECT_NE(clearingResult.Error->message.find("9 entities"), std::string::npos) << clearingResult.Error->message;
    EXPECT_NE(clearingResult.Error->message.find(clearingWorld.DescribeEntityLimit()), std::string::npos)
        << clearingResult.Error->message;

    ECS::World additiveWorld;
    ECS::WorldTestAccess::SetEntityLimit(additiveWorld, 12u);
    ASSERT_EQ(additiveWorld.CreateBatchHandle(4u).size(), 4u);
    ASSERT_EQ(additiveWorld.GetEntityRoom(), 8u);

    Scene::SceneReadOptions readOptions{};
    readOptions.AssetResolver = &*m_Resolver;
    readOptions.AssetRootOverride = m_Resolver->GetAssetRoot();
    Scene::SceneInstantiateOptions instantiateOptions{};
    instantiateOptions.ClearWorldFirst = false;
    const auto additiveResult = Scene::ReadSceneInto(additiveWorld, regionPath, readOptions, instantiateOptions);

    ASSERT_FALSE(additiveResult);
    EXPECT_FALSE(additiveResult.Error->worldCleared);
    EXPECT_EQ(additiveWorld.GetEntityCount(), 4u);
    EXPECT_NE(additiveResult.Error->message.find("The scene needs 9 entities, and the world has room for 8 more. "
                                                 "Unload a scene, or remove objects from this one."),
              std::string::npos)
        << additiveResult.Error->message;
    EXPECT_EQ(additiveResult.Error->message.find(additiveWorld.DescribeEntityLimit()), std::string::npos)
        << additiveResult.Error->message;
}

// A scene whose plain entities, nested prefabs, disabled subscene root and enabled subscenes match the room exactly
// loads cleanly, for both clearing and additive loads.
TEST_F(PrefabLibraryTests, ASceneMatchingTheEntityRoomBoundaryLoadsCleanly)
{
    Register(Write("Soldier.prefab", kSoldierPrefab));
    Write("Nested.scene", "[scene name=\"Nested\" version=1]\n[entity id=\"flag\"]\n");
    Write("Disabled.scene", "[scene name=\"Disabled\" version=1]\n[entity id=\"ignored\"]\n");
    Write("Outpost.scene", "[scene name=\"Outpost\" version=1]\n"
                           "[resource id=\"soldier\" path=\"Soldier.prefab\"]\n"
                           "[resource id=\"nested\" path=\"Nested.scene\"]\n"
                           "[entity id=\"tower\"]\n"
                           "[prefab id=\"guard\" source=\"soldier\"]\n"
                           "[subscene id=\"inner\" source=\"nested\"]\n");
    const auto regionPath = Write("ExactFit.scene", "[scene name=\"ExactFit\" version=1]\n"
                                                    "[resource id=\"outpost\" path=\"Outpost.scene\"]\n"
                                                    "[resource id=\"disabled\" path=\"Disabled.scene\"]\n"
                                                    "[entity id=\"sky\"]\n"
                                                    "[entity id=\"sun\"]\n"
                                                    "[subscene id=\"parked\" source=\"disabled\"]\n"
                                                    "enabled = false\n"
                                                    "[subscene id=\"north\" source=\"outpost\"]\n");

    constexpr std::size_t kExactCount = 9;
    ECS::World clearingWorld;
    ECS::WorldTestAccess::SetEntityLimit(clearingWorld, kExactCount);
    ASSERT_EQ(clearingWorld.CreateBatchHandle(3u).size(), 3u);

    const auto clearingResult = Reload(clearingWorld, regionPath);
    ASSERT_TRUE(clearingResult) << clearingResult.Error->message;
    EXPECT_EQ(clearingWorld.GetEntityCount(), kExactCount);
    EXPECT_EQ(clearingWorld.GetEntityRoom(), 0u);

    ECS::World additiveWorld;
    ECS::WorldTestAccess::SetEntityLimit(additiveWorld, kExactCount + 4u);
    ASSERT_EQ(additiveWorld.CreateBatchHandle(4u).size(), 4u);
    ASSERT_EQ(additiveWorld.GetEntityRoom(), kExactCount);

    Scene::SceneReadOptions readOptions{};
    readOptions.AssetResolver = &*m_Resolver;
    readOptions.AssetRootOverride = m_Resolver->GetAssetRoot();
    Scene::SceneInstantiateOptions instantiateOptions{};
    instantiateOptions.ClearWorldFirst = false;
    const auto additiveResult = Scene::ReadSceneInto(additiveWorld, regionPath, readOptions, instantiateOptions);

    ASSERT_TRUE(additiveResult) << additiveResult.Error->message;
    EXPECT_EQ(additiveWorld.GetEntityCount(), kExactCount + 4u);
    EXPECT_EQ(additiveWorld.GetEntityRoom(), 0u);
}

// A deep diamond subscene DAG whose expanded entity count overflows size_t is refused in linear time with an empty
// world.
TEST_F(PrefabLibraryTests, ADiamondSubsceneDagOverflowingEntityCountIsRefusedWithAnEmptyWorld)
{
    constexpr int kDepth = 65;
    Write("Dag_" + std::to_string(kDepth) + ".scene", "[scene name=\"Leaf\" version=1]\n[entity id=\"leaf\"]\n");
    for (int level = kDepth - 1; level >= 0; --level)
    {
        const std::string child = "Dag_" + std::to_string(level + 1) + ".scene";
        Write("Dag_" + std::to_string(level) + ".scene",
              "[scene name=\"Dag" + std::to_string(level) + "\" version=1]\n"
              "[resource id=\"child\" path=\"" + child + "\"]\n"
              "[subscene id=\"left\" source=\"child\"]\n"
              "[subscene id=\"right\" source=\"child\"]\n");
    }

    ECS::World world;
    ECS::WorldTestAccess::SetEntityLimit(world, 100u);
    const auto result = Reload(world, EngineCore::GetInstance().GetResolvedAssetRoot() / "Dag_0.scene");

    ASSERT_FALSE(result);
    EXPECT_TRUE(result.Error->worldCleared);
    EXPECT_EQ(world.GetEntityCount(), 0u);
    EXPECT_NE(result.Error->message.find("more than " + FormatCount(std::numeric_limits<std::size_t>::max(), "entity", "entities")),
              std::string::npos)
        << result.Error->message;
    EXPECT_NE(result.Error->message.find(world.DescribeEntityLimit()), std::string::npos) << result.Error->message;
}

// A scene entity that the world refuses for memory, though the world has room, fails the load, and the load error
// names memory. The scene entity is the first create, and it needs slot block 8.
TEST_F(PrefabLibraryTests, ASceneEntityThatMemoryRefusesFailsTheLoadAndTheErrorNamesMemory)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    ECS::World world(SlotsBeforeBlock8Config());
    const std::size_t blockBytes = FillToNextSlotBlock(world, kSlotsBeforeBlock8);
    const auto scene = Write("Camp.scene", "[scene name=\"Camp\" version=1]\n[entity id=\"tent\"]\n");

    const std::string message = LoadBesideWithBlockDenied(world, scene, blockBytes);
    EXPECT_NE(message.find("tent\" is not created: " + std::string(kNoMemorySentence)), std::string::npos) << message;
    EXPECT_EQ(message.find("entities a world holds"), std::string::npos) << message;
}

// A subscene whose root entity the world refuses for memory fails the load, and the load error names memory.
TEST_F(PrefabLibraryTests, ASubsceneRootThatMemoryRefusesFailsTheLoadAndTheErrorNamesMemory)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    ECS::World world(SlotsBeforeBlock8Config());
    const std::size_t blockBytes = FillToNextSlotBlock(world, kSlotsBeforeBlock8);
    Write("Tent.scene", "[scene name=\"Tent\" version=1]\n[entity id=\"pole\"]\n");
    const auto scene = Write("Camp.scene", "[scene name=\"Camp\" version=1]\n"
                                           "[resource id=\"tent\" path=\"Tent.scene\"]\n"
                                           "[subscene id=\"tent\" source=\"tent\"]\n");

    const std::string message = LoadBesideWithBlockDenied(world, scene, blockBytes);
    EXPECT_NE(message.find("subscene \"tent\" is not placed: " + std::string(kNoMemorySentence)), std::string::npos)
        << message;
}

// The prefab library builds a template from the prefab's file in its own world. An entity of the prefab that the
// library world refuses for memory fails the load, and the load error names memory. The library world has the
// default config.
TEST_F(PrefabLibraryTests, APrefabEntityThatMemoryRefusesFailsTheLoadAndTheErrorNamesMemory)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    Register(Write("Soldier.prefab", kSoldierPrefab));
    const std::size_t blockBytes =
        FillToNextSlotBlock(m_Library->GetWorld(), ECS::WorldConfig{}.ExpectedEntityCount);
    ECS::World world;
    const auto scene = Write("Barracks.scene", "[scene name=\"Barracks\" version=1]\n"
                                               "[resource id=\"soldier\" path=\"Soldier.prefab\"]\n"
                                               "[prefab id=\"soldier\" source=\"soldier\"]\n");

    const std::string message = LoadBesideWithBlockDenied(world, scene, blockBytes);
    EXPECT_NE(message.find("root\" is not created: " + std::string(kNoMemorySentence)), std::string::npos) << message;
}

// A prefab instance that the world refuses for memory, though the world has room for it, fails the load, and the
// load error names memory, not the prefab file.
TEST_F(PrefabLibraryTests, AnInstanceThatMemoryRefusesFailsTheLoadAndTheErrorNamesMemory)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    Register(Write("Soldier.prefab", kSoldierPrefab));
    ECS::World world(SlotsBeforeBlock8Config());
    const std::size_t blockBytes = FillToNextSlotBlock(world, kSlotsBeforeBlock8);
    const auto scene = Write("Barracks.scene", "[scene name=\"Barracks\" version=1]\n"
                                               "[resource id=\"soldier\" path=\"Soldier.prefab\"]\n"
                                               "[prefab id=\"soldier\" source=\"soldier\"]\n");

    const std::string message = LoadBesideWithBlockDenied(world, scene, blockBytes);
    EXPECT_NE(message.find("instance \"soldier\" is not placed: " + std::string(kNoMemorySentence)),
              std::string::npos)
        << message;
    EXPECT_EQ(message.find("re-save the prefab"), std::string::npos) << message;
}

// The editor's Place: a prefab no scene places yet is read from its file, held for the world, and
// its instance carries scene identities, so a save writes one [prefab] section and no child entity.
TEST_F(PrefabLibraryTests, PlaceReadsAnUnreferencedPrefabAndTheSaveWritesTheInstanceAsAReference)
{
    const GUID soldier = Register(Write("Soldier.prefab", kSoldierPrefab));
    ASSERT_FALSE(soldier.IsNull());

    ECS::World world;
    const ECS::EntityHandle first = Scene::PlacePrefab(world, soldier, Components::Transform{}, {});
    const ECS::EntityHandle second = Scene::PlacePrefab(world, soldier, Components::Transform{}, {});
    ASSERT_TRUE(first.IsValid()) << Log();
    ASSERT_TRUE(second.IsValid()) << Log();
    EXPECT_EQ(world.GetEntityCount(), 4u);
    EXPECT_EQ(m_Library->GetReferenceCount(m_Library->FindByGuid(soldier)->Path), 1u);

    const auto* firstTag = world.GetComponent<Components::SceneEntityTag>(first);
    const auto* secondTag = world.GetComponent<Components::SceneEntityTag>(second);
    ASSERT_NE(firstTag, nullptr);
    ASSERT_NE(secondTag, nullptr);
    EXPECT_EQ(firstTag->View(), "soldier");
    EXPECT_NE(firstTag->View(), secondTag->View()) << "each instance has its own scene identity";
    std::vector<std::string> childTags;
    world.Query<ECS::Read<Components::Parent>, ECS::Read<Components::SceneEntityTag>>().Each(
        [&childTags](ECS::EntityHandle, const Components::Parent&, const Components::SceneEntityTag& tag)
        { childTags.emplace_back(tag.View()); });
    EXPECT_EQ(childTags.size(), 2u);
    EXPECT_NE(std::find(childTags.begin(), childTags.end(), "soldier.rifle"), childTags.end());

    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    const std::filesystem::path scenePath = EngineCore::GetInstance().GetResolvedAssetRoot() / "Placed.scene";
    const auto writeResult = Scene::WriteSceneFile(world, scenePath, options);
    ASSERT_TRUE(writeResult) << writeResult.Error->message;
    std::ifstream file(scenePath, std::ios::binary);
    const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    EXPECT_NE(text.find("[prefab id=\"soldier\""), std::string::npos) << text;
    EXPECT_EQ(text.find("rifle"), std::string::npos) << "a member is not saved as an entity\n" << text;
}

// Creates an entity named `name` under `parent` (none when invalid) with a Transform.
ECS::EntityHandle CreateNamed(ECS::World& world, std::string_view name, ECS::EntityHandle parent)
{
    const ECS::EntityHandle entity = world.CreateEntity();
    Components::Name component{};
    name.copy(component.value, sizeof(component.value) - 1);
    world.AddComponentImmediate(entity, component);
    world.AddComponentImmediate(entity, Components::Transform{});
    if (parent.IsValid())
        world.AddComponentImmediate(entity, Components::Parent{parent});
    return entity;
}

// The first entity whose parent is `parent`.
ECS::EntityHandle FindChild(ECS::World& world, ECS::EntityHandle parent)
{
    ECS::EntityHandle found{};
    world.Query<ECS::Read<Components::Parent>>().Each(
        [&found, parent](ECS::EntityHandle entity, const Components::Parent& link)
        {
            if (link.Entity == parent)
                found = entity;
        });
    return found;
}

constexpr std::string_view kCratePrefab = "[prefab version=1]\n"
                                          "[entity id=\"root\"]\n"
                                          "Name.value = \"Crate\"\n"
                                          "[entity id=\"lid\" parent=\"root\"]\n"
                                          "Name.value = \"Lid\"\n"
                                          "Transform.position = (0, 1, 0)\n"
                                          "[entity id=\"handle\" parent=\"lid\"]\n"
                                          "Name.value = \"Handle\"\n";

// The description of the entity `entity` in `entities`; a default one, with the failure, when it
// is not there.
Scene::PrefabInstanceEntity FindDescribed(const std::vector<Scene::PrefabInstanceEntity>& entities,
                                          ECS::EntityHandle entity)
{
    const auto it = std::find_if(entities.begin(), entities.end(),
                                 [entity](const Scene::PrefabInstanceEntity& e) { return e.Entity == entity; });
    EXPECT_NE(it, entities.end()) << "entity " << entity.ToString() << " is not described";
    return it == entities.end() ? Scene::PrefabInstanceEntity{} : *it;
}

// Design 4.3: the Hierarchy marks an entity with overrides and an entity added on the instance. A
// placed instance has neither, its root's placement included; a changed child field marks that
// child only; an entity parented under a member is added; a removed child marks its parent.
TEST_F(PrefabLibraryTests, DescribePrefabInstanceReportsOverridesAndAddedEntitiesAsASaveWritesThem)
{
    const GUID crate = Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const Components::Transform at =
        Components::Transform::FromTRS(Mathematics::WorldPosition{4.0, 0.0, 2.0}, Quaternion::Identity(), Vector3(1.0f, 1.0f, 1.0f));
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, at, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    const ECS::EntityHandle handle = FindChild(world, lid);
    ASSERT_TRUE(handle.IsValid());

    Components::ParentRelationIndex parentIndex;
    std::vector<Scene::PrefabInstanceEntity> entities;
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, root, parentIndex, entities));
    ASSERT_EQ(entities.size(), 3u);
    EXPECT_EQ(entities[0].Entity, root) << "the root first";
    for (const auto& entity : entities)
    {
        EXPECT_FALSE(entity.HasOverrides()) << "a placed instance has no overrides";
        EXPECT_FALSE(entity.AddedOnInstance);
    }

    Components::Name* handleName = world.GetComponentForWrite<Components::Name>(handle);
    ASSERT_NE(handleName, nullptr);
    *handleName = Components::Name{};
    std::string_view("Grip").copy(handleName->value, sizeof(handleName->value) - 1);
    const ECS::EntityHandle sign = world.CreateEntity();
    world.AddComponentImmediate(sign, Components::Parent{lid});
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, root, parentIndex, entities));
    ASSERT_EQ(entities.size(), 4u);
    EXPECT_FALSE(FindDescribed(entities, root).HasOverrides());
    EXPECT_FALSE(FindDescribed(entities, lid).HasOverrides()) << "an added child is no override of its parent";
    EXPECT_TRUE(FindDescribed(entities, handle).HasOverrides());
    EXPECT_TRUE(FindDescribed(entities, sign).AddedOnInstance);
    EXPECT_FALSE(FindDescribed(entities, handle).AddedOnInstance);

    world.DestroyEntityImmediate(handle);
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, root, parentIndex, entities));
    EXPECT_TRUE(FindDescribed(entities, lid).HasOverrides()) << "a removed child is an override of its parent";

    EXPECT_FALSE(Scene::DescribePrefabInstance(world, lid, parentIndex, entities)) << "a member is no instance root";
    EXPECT_TRUE(entities.empty());
}

// Design 4.4: the Inspector marks each changed field, added and removed component and removed child.
// A field of an added component is part of the addition, not a changed field of its own.
TEST_F(PrefabLibraryTests, DescribePrefabInstanceListsEachOverrideAsASaveWritesIt)
{
    const GUID crate = Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    const ECS::EntityHandle handle = FindChild(world, lid);
    ASSERT_TRUE(handle.IsValid());

    Components::Name* lidName = world.GetComponentForWrite<Components::Name>(lid);
    ASSERT_NE(lidName, nullptr);
    *lidName = Components::Name{};
    std::string_view("Top").copy(lidName->value, sizeof(lidName->value) - 1);
    world.RemoveComponentImmediate<Components::Name>(handle);
    world.AddComponentImmediate(handle, Components::Transform{});

    Components::ParentRelationIndex parentIndex;
    std::vector<Scene::PrefabInstanceEntity> entities;
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, root, parentIndex, entities));
    const std::vector<Scene::PrefabOverride> lidOverrides = FindDescribed(entities, lid).Overrides;
    ASSERT_EQ(lidOverrides.size(), 1u);
    EXPECT_EQ(lidOverrides[0].Kind, Scene::PrefabOverrideKind::Field);
    EXPECT_EQ(lidOverrides[0].Component, "Name");
    EXPECT_EQ(lidOverrides[0].Field, "value");
    const std::vector<Scene::PrefabOverride> handleOverrides = FindDescribed(entities, handle).Overrides;
    ASSERT_EQ(handleOverrides.size(), 2u) << "the added Transform's fields are part of the addition";
    EXPECT_EQ(handleOverrides[0].Kind, Scene::PrefabOverrideKind::AddedComponent);
    EXPECT_EQ(handleOverrides[0].Component, "Transform");
    EXPECT_EQ(handleOverrides[1].Kind, Scene::PrefabOverrideKind::RemovedComponent);
    EXPECT_EQ(handleOverrides[1].Component, "Name");
    EXPECT_TRUE(FindDescribed(entities, root).Overrides.empty()) << "the root's placement is no override";

    world.DestroyEntityImmediate(handle);
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, root, parentIndex, entities));
    const std::vector<Scene::PrefabOverride> afterRemove = FindDescribed(entities, lid).Overrides;
    ASSERT_EQ(afterRemove.size(), 2u);
    EXPECT_EQ(afterRemove[1].Kind, Scene::PrefabOverrideKind::RemovedChild);
    EXPECT_EQ(afterRemove[1].Field, "lid.handle");
}

std::string ReadText(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

// Gives `entity` the name `text`.
void Rename(ECS::World& world, ECS::EntityHandle entity, std::string_view text)
{
    Components::Name* name = world.GetComponentForWrite<Components::Name>(entity);
    ASSERT_NE(name, nullptr);
    *name = Components::Name{};
    text.copy(name->value, sizeof(name->value) - 1);
}

std::string NameOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* name = world.GetComponent<Components::Name>(entity);
    return name ? std::string(name->View()) : std::string("(no Name)");
}

// The name the directory of `file` holds for it, matched without case.
std::string NameOnDisk(const std::filesystem::path& file)
{
    for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(file.parent_path()))
        if (EqualsIgnoreCase(entry.path().filename().string(), file.filename().string()))
            return entry.path().filename().string();
    return std::string();
}

// The overrides DescribePrefabInstance reports on `entity` of the instance at `root`.
std::vector<Scene::PrefabOverride> OverridesOf(ECS::World& world, ECS::EntityHandle root, ECS::EntityHandle entity)
{
    Components::ParentRelationIndex parentIndex;
    std::vector<Scene::PrefabInstanceEntity> entities;
    EXPECT_TRUE(Scene::DescribePrefabInstance(world, root, parentIndex, entities));
    return FindDescribed(entities, entity).Overrides;
}

// Design 4.4 item 3, 2.6 and 4.11: Apply writes the field into the prefab file, under the file's own
// name, and every other instance in the world shows it; the applier has no override left, and an
// instance with its own override keeps it. Writing the text from before (the undo) gives the
// instances the old value back.
TEST_F(PrefabLibraryTests, AnApplyWritesTheFieldIntoThePrefabAndTheOtherInstancesFollowItAndItsUndo)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const ECS::EntityHandle first = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    const ECS::EntityHandle second = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    const ECS::EntityHandle third = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(first.IsValid() && second.IsValid() && third.IsValid()) << Log();
    const ECS::EntityHandle firstLid = FindChild(world, first);
    const ECS::EntityHandle secondLid = FindChild(world, second);
    const ECS::EntityHandle thirdLid = FindChild(world, third);
    Rename(world, firstLid, "Top");
    Rename(world, thirdLid, "Mine");
    const std::vector<Scene::PrefabOverride> before = OverridesOf(world, first, firstLid);
    ASSERT_EQ(before.size(), 1u);

    std::vector<Scene::PrefabFileEdit> edits;
    std::string error;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    ASSERT_TRUE(Scene::ApplyPrefabOverrides(world, std::vector<Scene::PrefabOverrideTarget>{{firstLid, before[0]}},
                                            edits, forgotten, error))
        << error;
    EXPECT_NE(ReadText(file).find("Name.value = \"Top\""), std::string::npos) << ReadText(file);
    EXPECT_EQ(ReadText(file).find("Name.value = \"Lid\""), std::string::npos) << ReadText(file);
    EXPECT_EQ(NameOnDisk(file), "Crate.prefab");
    EXPECT_EQ(NameOf(world, secondLid), "Top");
    EXPECT_EQ(NameOf(world, thirdLid), "Mine");
    EXPECT_EQ(OverridesOf(world, third, thirdLid).size(), 1u);
    EXPECT_TRUE(OverridesOf(world, first, firstLid).empty());
    EXPECT_TRUE(OverridesOf(world, second, secondLid).empty());

    ASSERT_TRUE(Scene::WritePrefabFileText(edits.at(0).File, edits.at(0).Before, error)) << error;
    EXPECT_EQ(ReadText(file), std::string(kCratePrefab));
    EXPECT_EQ(NameOnDisk(file), "Crate.prefab");
    EXPECT_EQ(NameOf(world, secondLid), "Lid");
    EXPECT_EQ(NameOf(world, thirdLid), "Mine");
    // The applier holds the prefab's value, so it follows too; the editor's Apply step restores it.
    EXPECT_EQ(NameOf(world, firstLid), "Lid");
}

// Design 4.4 item 3: Revert gives the field the prefab's value and the override is gone; a stale
// override is refused with the design's words, and nothing changes.
TEST_F(PrefabLibraryTests, ARevertGivesTheFieldThePrefabValueAndAStaleOverrideIsRefused)
{
    const GUID crate = Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    Rename(world, lid, "Top");

    std::string error;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    const Scene::PrefabOverride stale{Scene::PrefabOverrideKind::Field, "Name", "nickname"};
    EXPECT_FALSE(Scene::RevertPrefabOverride(world, lid, stale, forgotten, error));
    EXPECT_EQ(error, "Name Nickname is not in the prefab.");
    EXPECT_EQ(NameOf(world, lid), "Top");

    const std::vector<Scene::PrefabOverride> overrides = OverridesOf(world, root, lid);
    ASSERT_EQ(overrides.size(), 1u);
    ASSERT_TRUE(Scene::RevertPrefabOverride(world, lid, overrides[0], forgotten, error)) << error;
    EXPECT_EQ(NameOf(world, lid), "Lid");
    EXPECT_TRUE(OverridesOf(world, root, lid).empty());
}

// Design 2.2: every prefab entity has a name, so the removal of Name does not apply to the prefab.
TEST_F(PrefabLibraryTests, AnApplyOfARemovedNameIsRefusedAndTheFileStaysAsItWas)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    world.RemoveComponentImmediate<Components::Name>(lid);
    const std::vector<Scene::PrefabOverride> overrides = OverridesOf(world, root, lid);
    ASSERT_EQ(overrides.size(), 1u);
    ASSERT_EQ(overrides[0].Kind, Scene::PrefabOverrideKind::RemovedComponent);

    std::vector<Scene::PrefabFileEdit> edits;
    std::string error;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    EXPECT_FALSE(Scene::ApplyPrefabOverrides(world, std::vector<Scene::PrefabOverrideTarget>{{lid, overrides[0]}}, edits,
                                             forgotten, error));
    EXPECT_EQ(error, "Every prefab entity has a name, so the prefab cannot remove Name. Use Revert to restore the name.");
    EXPECT_EQ(ReadText(file), std::string(kCratePrefab));
}

// Design 4.4 item 4: an added component's Apply adds it to the prefab and every instance; a removed
// component's Revert brings it back with the prefab's values, and its Apply removes it in the prefab
// and every instance.
TEST_F(PrefabLibraryTests, AddedAndRemovedComponentsApplyToThePrefabAndRevertOnTheInstance)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const ECS::EntityHandle first = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    const ECS::EntityHandle second = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(first.IsValid() && second.IsValid()) << Log();
    const ECS::EntityHandle firstHandle = FindChild(world, FindChild(world, first));
    const ECS::EntityHandle secondHandle = FindChild(world, FindChild(world, second));
    ASSERT_FALSE(world.HasComponent<Components::Transform>(secondHandle));

    world.AddComponentImmediate(firstHandle, Components::Transform{});
    std::vector<Scene::PrefabOverride> overrides = OverridesOf(world, first, firstHandle);
    ASSERT_EQ(overrides.size(), 1u);
    ASSERT_EQ(overrides[0].Kind, Scene::PrefabOverrideKind::AddedComponent);
    std::vector<Scene::PrefabFileEdit> edits;
    std::string error;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    ASSERT_TRUE(Scene::ApplyPrefabOverrides(world, std::vector<Scene::PrefabOverrideTarget>{{firstHandle, overrides[0]}},
                                            edits, forgotten, error))
        << error;
    EXPECT_TRUE(world.HasComponent<Components::Transform>(secondHandle));
    EXPECT_TRUE(OverridesOf(world, first, firstHandle).empty());
    EXPECT_TRUE(OverridesOf(world, second, secondHandle).empty());

    world.RemoveComponentImmediate<Components::Transform>(firstHandle);
    overrides = OverridesOf(world, first, firstHandle);
    ASSERT_EQ(overrides.size(), 1u);
    ASSERT_EQ(overrides[0].Kind, Scene::PrefabOverrideKind::RemovedComponent);
    ASSERT_TRUE(Scene::RevertPrefabOverride(world, firstHandle, overrides[0], forgotten, error)) << error;
    EXPECT_TRUE(world.HasComponent<Components::Transform>(firstHandle));
    EXPECT_TRUE(OverridesOf(world, first, firstHandle).empty());

    world.RemoveComponentImmediate<Components::Transform>(firstHandle);
    const std::vector<Scene::PrefabOverrideTarget> targets = {{firstHandle, OverridesOf(world, first, firstHandle)[0]}};
    ASSERT_TRUE(Scene::ApplyPrefabOverrides(world, targets, edits, forgotten, error)) << error;
    EXPECT_EQ(ReadText(file), std::string(kCratePrefab));
    EXPECT_FALSE(world.HasComponent<Components::Transform>(secondHandle));
    EXPECT_TRUE(OverridesOf(world, second, secondHandle).empty());
}

// Design 4.4 item 5: Apply all writes the prefab file once and rebuilds it once. The lid's removed Transform
// takes a line out of the section above the handle's, so the handle's section still has to be found.
TEST_F(PrefabLibraryTests, ApplyingOverridesOfTwoEntitiesWritesTheirPrefabFileOnce)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const ECS::EntityHandle first = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    const ECS::EntityHandle second = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(first.IsValid() && second.IsValid()) << Log();
    const ECS::EntityHandle firstLid = FindChild(world, first);
    const ECS::EntityHandle firstHandle = FindChild(world, firstLid);
    const ECS::EntityHandle secondLid = FindChild(world, second);
    const ECS::EntityHandle secondHandle = FindChild(world, secondLid);
    Rename(world, firstLid, "Top");
    world.RemoveComponentImmediate<Components::Transform>(firstLid);
    Rename(world, firstHandle, "Grip");
    std::vector<Scene::PrefabOverrideTarget> targets;
    for (const ECS::EntityHandle entity : {firstLid, firstHandle})
        for (const Scene::PrefabOverride& prefabOverride : OverridesOf(world, first, entity))
            targets.push_back({entity, prefabOverride});
    ASSERT_EQ(targets.size(), 3u);
    const std::uint64_t generationBefore = m_Library->FindByGuid(crate)->Generation;

    std::vector<Scene::PrefabFileEdit> edits;
    std::string error;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    ASSERT_TRUE(Scene::ApplyPrefabOverrides(world, targets, edits, forgotten, error)) << error;
    ASSERT_EQ(edits.size(), 1u);
    EXPECT_EQ(edits[0].Before, std::string(kCratePrefab));
    EXPECT_EQ(m_Library->FindByGuid(crate)->Generation, generationBefore + 1);
    EXPECT_EQ(NameOf(world, secondLid), "Top");
    EXPECT_EQ(NameOf(world, secondHandle), "Grip");
    EXPECT_FALSE(world.HasComponent<Components::Transform>(secondLid));
    EXPECT_TRUE(OverridesOf(world, first, firstLid).empty());
    EXPECT_TRUE(OverridesOf(world, first, firstHandle).empty());
}

// Design 4.2: Create Prefab writes the subtree as a file (an outgoing entity field cleared, an inner
// instance kept) and makes the subtree an instance in place, with the same handles; a save writes one
// [prefab] section with the outgoing field as its override.
TEST_F(PrefabLibraryTests, CreatePrefabWritesTheSubtreeAndMakesItAnInstanceInPlace)
{
    const GUID soldier = Register(Write("Soldier.prefab", kSoldierPrefab));
    ECS::World world;
    const ECS::EntityHandle gate = CreateNamed(world, "Gate", {});
    const ECS::EntityHandle crate = CreateNamed(world, "Crate", {});
    world.AddComponentImmediate(crate, Components::Transform::FromTRS(Mathematics::WorldPosition{5.0, 0.0, 0.0},
                                                                      Mathematics::Quaternion{},
                                                                      Mathematics::Vector3{1.0f, 1.0f, 1.0f}));
    const ECS::EntityHandle lid = CreateNamed(world, "Lid", crate);
    const ECS::EntityHandle trigger = CreateNamed(world, "Trigger", lid);
    world.AddComponentImmediate(trigger, PrefabLinkProbe{gate});
    const ECS::EntityHandle guard = Scene::PlacePrefab(world, soldier, Components::Transform{}, crate);
    ASSERT_TRUE(guard.IsValid()) << Log();
    const ECS::EntityHandle rifle = FindChild(world, guard);
    ASSERT_TRUE(rifle.IsValid());
    const std::size_t entityCount = world.GetEntityCount();

    const std::filesystem::path props = EngineCore::GetInstance().GetResolvedAssetRoot() / "Props";
    std::filesystem::create_directories(props);
    EXPECT_EQ(Scene::CountPrefabEntities(world, crate), 5u);
    const std::vector<Scene::OutgoingReference> outgoing = Scene::CollectOutgoingReferences(world, crate);
    ASSERT_EQ(outgoing.size(), 1u) << "the trigger names the gate";
    EXPECT_EQ(outgoing.front().Entity, trigger);
    EXPECT_EQ(outgoing.front().Component, ECS::GetComponentTypeId<PrefabLinkProbe>());
    EXPECT_EQ(outgoing.front().Field, "Target");
    EXPECT_EQ(outgoing.front().Target, gate);
    EXPECT_TRUE(Scene::CollectOutgoingReferences(world, gate).empty());
    const std::string rifleTagBefore(world.GetComponent<Components::SceneEntityTag>(rifle)->View());
    std::string error;
    const Scene::CreatedPrefab createdPrefab = Scene::CreatePrefab(world, crate, props / "Crate.prefab", error);
    const GUID created = createdPrefab.Prefab;
    ASSERT_FALSE(created.IsNull()) << error << "\n" << Log();
    ASSERT_EQ(createdPrefab.Members.size(), 5u);
    EXPECT_EQ(createdPrefab.Members.front().Entity, crate);
    EXPECT_FALSE(createdPrefab.Members.front().Tag.has_value()) << "the root had no scene identity";
    const auto rifleMember = std::find_if(createdPrefab.Members.begin(), createdPrefab.Members.end(),
                                          [rifle](const Scene::PrefabIdentityBefore& member)
                                          { return member.Entity == rifle; });
    ASSERT_NE(rifleMember, createdPrefab.Members.end());
    ASSERT_TRUE(rifleMember->Tag.has_value());
    EXPECT_EQ(rifleMember->Tag->View(), rifleTagBefore) << "a member keeps its identity from before";

    const std::string prefabText = ReadText(props / "Crate.prefab");
    EXPECT_EQ(prefabText.rfind("[prefab version=1]", 0), 0u) << prefabText;
    EXPECT_NE(prefabText.find("[entity id=\"root\""), std::string::npos) << prefabText;
    EXPECT_NE(prefabText.find("[entity id=\"trigger\" parent=\"lid\""), std::string::npos) << prefabText;
    EXPECT_NE(prefabText.find("[prefab id=\"soldier\""), std::string::npos) << prefabText;
    EXPECT_EQ(prefabText.find("gate"), std::string::npos) << "the outgoing field is cleared\n" << prefabText;
    EXPECT_EQ(prefabText.find("5.0"), std::string::npos) << "the root is at the identity\n" << prefabText;

    EXPECT_EQ(world.GetEntityCount(), entityCount);
    const auto* marker = world.GetComponent<Components::PrefabInstance>(crate);
    ASSERT_NE(marker, nullptr);
    EXPECT_EQ(marker->Source, created);
    EXPECT_EQ(world.GetComponent<Components::PrefabInstance>(guard)->Source, soldier);
    EXPECT_EQ(world.GetComponent<PrefabLinkProbe>(trigger)->Target, gate) << "the instance keeps the field";
    EXPECT_EQ(world.GetComponent<Components::SceneEntityTag>(crate)->View(), "crate");
    EXPECT_EQ(world.GetComponent<Components::SceneEntityTag>(trigger)->View(), "crate.lid.trigger");
    EXPECT_EQ(world.GetComponent<Components::SceneEntityTag>(rifle)->View(), "crate.soldier.rifle");

    std::string refused;
    EXPECT_TRUE(Scene::CreatePrefab(world, crate, props / "Again.prefab", refused).Prefab.IsNull());
    EXPECT_NE(refused.find("already a prefab instance"), std::string::npos) << refused;
    EXPECT_TRUE(Scene::CreatePrefab(world, lid, props / "Lid.prefab", refused).Prefab.IsNull());
    EXPECT_NE(refused.find("inside the prefab instance \"Crate\""), std::string::npos) << refused;

    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    const std::filesystem::path scenePath = EngineCore::GetInstance().GetResolvedAssetRoot() / "Yard.scene";
    const auto writeResult = Scene::WriteSceneFile(world, scenePath, options);
    ASSERT_TRUE(writeResult) << writeResult.Error->message;
    const std::string sceneText = ReadText(scenePath);
    EXPECT_NE(sceneText.find("[prefab id=\"crate\""), std::string::npos) << sceneText;
    EXPECT_EQ(sceneText.find("[entity id=\"lid"), std::string::npos) << "a member is not an entity\n" << sceneText;
    EXPECT_NE(sceneText.find("PrefabLinkProbe.Target"), std::string::npos) << "the field is an override\n"
                                                                            << sceneText;

    ECS::World reloaded;
    Scene::SceneReadOptions loadOptions{};
    loadOptions.AssetResolver = &*m_Resolver;
    const auto readResult = Scene::ReadSceneInto(reloaded, scenePath, loadOptions);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(reloaded.GetEntityCount(), entityCount);
}

constexpr std::string_view kCartPrefab = "[prefab version=1]\n"
                                         "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                         "[entity id=\"root\"]\n"
                                         "Name.value = \"Cart\"\n"
                                         "[entity id=\"axle\" parent=\"root\"]\n"
                                         "Name.value = \"Axle\"\n"
                                         "[prefab id=\"load\" source=\"crate\" parent=\"root\"]\n";

// The scene identity of `entity`, empty when it has none.
std::string TagOf(ECS::World& world, ECS::EntityHandle entity)
{
    const auto* tag = world.GetComponent<Components::SceneEntityTag>(entity);
    return tag ? std::string(tag->View()) : std::string();
}

// The child of `parent` named `name`.
ECS::EntityHandle FindChildNamed(ECS::World& world, ECS::EntityHandle parent, std::string_view name)
{
    ECS::EntityHandle found{};
    world.Query<ECS::Read<Components::Parent>, ECS::Read<Components::Name>>().Each(
        [&found, parent, name](ECS::EntityHandle entity, const Components::Parent& link, const Components::Name& entityName)
        {
            if (link.Entity == parent && entityName.View() == name)
                found = entity;
        });
    return found;
}

// A copy of the subtree under `root`, as the editor's Duplicate makes it: every component copied, the
// scene identities included, each copy under the copy of its parent.
ECS::EntityHandle CopySubtree(ECS::World& world, ECS::EntityHandle root)
{
    std::vector<std::pair<ECS::EntityHandle, ECS::EntityHandle>> queue{{root, {}}};
    ECS::EntityHandle copyRoot{};
    for (std::size_t index = 0; index < queue.size(); ++index)
    {
        const auto [original, copyParent] = queue[index];
        const ECS::EntityHandle copy = ECS::Entity(&world, original).Clone().GetHandle();
        if (copyParent.IsValid())
            world.AddComponentImmediate(copy, Components::Parent{copyParent});
        else
            copyRoot = copy;
        world.Query<ECS::Read<Components::Parent>>().Each(
            [&queue, original, copy](ECS::EntityHandle child, const Components::Parent& link)
            {
                if (link.Entity == original)
                    queue.emplace_back(child, copy);
            });
    }
    return copyRoot;
}

// Create Prefab copies the selection into a new world before it writes the file. A copy that memory refuses fails
// the create, and the error names memory, not a selection that is gone. A new world's constructor can ask for
// blocks of the chunk's size, so the fault denies the first allocation of that size after the ones it makes.
TEST_F(PrefabLibraryTests, CreatePrefabThatMemoryRefusesNamesMemory)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    ECS::World world;
    const ECS::EntityHandle crate = CreateNamed(world, "Crate", {});
    const ECS::Archetype* archetype = world.GetEntityArchetype(crate);
    const std::size_t chunkBytes = archetype->GetTable().GetLayout().AllocationBytes;
    const std::filesystem::path prefabPath = EngineCore::GetInstance().GetResolvedAssetRoot() / "Crate.prefab";

    // Deny the 1st, the 2nd, ... allocation of the chunk's size in a new world's constructor until none is
    // left to deny.
    std::uint32_t worldMatches = 0;
    for (bool matched = true; matched;)
    {
        ASSERT_LT(worldMatches, 64u) << "a new world asks for too many allocations of the chunk's size";
        const Memory::Testing::ScopedAllocationFault probe(chunkBytes, worldMatches + 1u,
                                                           Memory::Testing::FaultRepeat::Once);
        try
        {
            const ECS::World scratch;
        }
        catch (const std::bad_alloc&)
        {
        }
        matched = probe.Fired();
        if (matched)
            ++worldMatches;
    }
    RecordProperty("NewWorldAllocationsOfChunkSize", static_cast<int>(worldMatches));

    std::string error;
    {
        const Memory::Testing::ScopedAllocationFault fault(chunkBytes, worldMatches + 1u,
                                                           Memory::Testing::FaultRepeat::Once);
        try
        {
            EXPECT_TRUE(Scene::CreatePrefab(world, crate, prefabPath, error).Prefab.IsNull());
        }
        catch (const std::bad_alloc&)
        {
            ADD_FAILURE() << "the denied allocation left Create Prefab as std::bad_alloc (a new world makes "
                          << worldMatches << " allocations of the chunk's size)";
        }
        EXPECT_TRUE(fault.Fired()) << "the copy did not ask for a chunk";
    }
    EXPECT_EQ(error, "Cannot create the prefab: " + std::string(kNoMemorySentence));
    EXPECT_FALSE(std::filesystem::exists(prefabPath));
}

// Design 4.8: Unpack makes the instance plain entities with the values it shows. The root keeps its
// identity, every member gets a new plain one, and a save writes entities and no [prefab] section.
// RestorePrefabIdentities, the undo, gives the marker and the member identities back.
TEST_F(PrefabLibraryTests, UnpackGivesEveryMemberANewIdentityAndKeepsTheValues)
{
    const GUID crate = Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    const ECS::EntityHandle handle = FindChild(world, lid);
    ASSERT_TRUE(handle.IsValid());
    const Components::Transform moved =
        Components::Transform::FromTRS(Mathematics::WorldPosition{0.0, 3.0, 0.0}, Quaternion::Identity(), Vector3(1.0f, 1.0f, 1.0f));
    world.AddComponentImmediate(lid, moved);
    const std::string lidTag = TagOf(world, lid);
    const std::string handleTag = TagOf(world, handle);
    EXPECT_EQ(lidTag, "crate.lid");
    const std::size_t entityCount = world.GetEntityCount();

    std::string error;
    const std::vector<Scene::PrefabIdentityBefore> before =
        Scene::UnpackPrefabInstance(world, root, Scene::PrefabUnpackDepth::Outer, error);
    ASSERT_EQ(before.size(), 3u) << error;
    EXPECT_EQ(before.front().Entity, root);
    EXPECT_EQ(world.GetComponent<Components::PrefabInstance>(root), nullptr);
    EXPECT_EQ(TagOf(world, root), "crate") << "the root keeps its scene identity";
    EXPECT_EQ(TagOf(world, lid), "lid");
    EXPECT_EQ(TagOf(world, handle), "handle");
    EXPECT_EQ(world.GetEntityCount(), entityCount);
    EXPECT_DOUBLE_EQ(world.GetComponent<Components::Transform>(lid)->GetPosition().Y, 3.0) << "the values stay";
    EXPECT_EQ(world.GetComponent<Components::Name>(handle)->View(), "Handle");
    EXPECT_EQ(world.GetComponent<Components::Parent>(handle)->Entity, lid);

    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    const std::filesystem::path scenePath = EngineCore::GetInstance().GetResolvedAssetRoot() / "Unpacked.scene";
    const auto writeResult = Scene::WriteSceneFile(world, scenePath, options);
    ASSERT_TRUE(writeResult) << writeResult.Error->message;
    const std::string sceneText = ReadText(scenePath);
    EXPECT_EQ(sceneText.find("[prefab id="), std::string::npos) << sceneText;
    EXPECT_NE(sceneText.find("[entity id=\"handle\" parent=\"lid\""), std::string::npos) << sceneText;

    Scene::RestorePrefabIdentities(world, before);
    const auto* marker = world.GetComponent<Components::PrefabInstance>(root);
    ASSERT_NE(marker, nullptr) << "the undo gives the marker back";
    EXPECT_EQ(marker->Source, crate);
    EXPECT_EQ(TagOf(world, lid), lidTag);
    EXPECT_EQ(TagOf(world, handle), handleTag);
    Components::ParentRelationIndex parentIndex;
    std::vector<Scene::PrefabInstanceEntity> described;
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, root, parentIndex, described));
    EXPECT_EQ(described.size(), 3u);
    EXPECT_TRUE(FindDescribed(described, lid).HasOverrides()) << "the moved lid is an override again";
}

// Design 4.8: Unpack keeps an instance inside the unpacked one an instance, with a new identity and its
// members under it; Unpack Completely makes it plain too. An entity inside an instance is refused.
TEST_F(PrefabLibraryTests, UnpackKeepsANestedInstanceAndUnpackCompletelyMakesItPlain)
{
    Register(Write("Crate.prefab", kCratePrefab));
    const GUID cart = Register(Write("Cart.prefab", kCartPrefab));
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, cart, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle load = FindChildNamed(world, root, "Crate");
    ASSERT_TRUE(load.IsValid());
    const ECS::EntityHandle lid = FindChild(world, load);
    ASSERT_TRUE(lid.IsValid());
    EXPECT_EQ(TagOf(world, load), "cart.load");
    EXPECT_EQ(TagOf(world, lid), "cart.load.lid");

    std::string error;
    EXPECT_TRUE(Scene::UnpackPrefabInstance(world, load, Scene::PrefabUnpackDepth::Outer, error).empty());
    EXPECT_NE(error.find("inside the prefab instance \"Cart\""), std::string::npos) << error;
    EXPECT_TRUE(Scene::UnpackPrefabInstance(world, lid, Scene::PrefabUnpackDepth::Outer, error).empty());
    EXPECT_NE(error.find("is not a prefab instance"), std::string::npos) << error;

    const std::vector<Scene::PrefabIdentityBefore> before =
        Scene::UnpackPrefabInstance(world, root, Scene::PrefabUnpackDepth::Outer, error);
    ASSERT_FALSE(before.empty()) << error;
    EXPECT_EQ(world.GetComponent<Components::PrefabInstance>(root), nullptr);
    ASSERT_NE(world.GetComponent<Components::PrefabInstance>(load), nullptr) << "the inner instance stays";
    EXPECT_EQ(TagOf(world, load), "crate");
    EXPECT_EQ(TagOf(world, lid), "crate.lid");
    Components::ParentRelationIndex parentIndex;
    std::vector<Scene::PrefabInstanceEntity> described;
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, load, parentIndex, described));
    EXPECT_EQ(described.size(), 3u);
    for (const Scene::PrefabInstanceEntity& entity : described)
        EXPECT_FALSE(entity.HasOverrides() || entity.AddedOnInstance);

    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    const std::filesystem::path scenePath = EngineCore::GetInstance().GetResolvedAssetRoot() / "Cart.scene";
    const auto writeResult = Scene::WriteSceneFile(world, scenePath, options);
    ASSERT_TRUE(writeResult) << writeResult.Error->message;
    const std::string sceneText = ReadText(scenePath);
    EXPECT_NE(sceneText.find("[prefab id=\"crate\""), std::string::npos) << sceneText;
    EXPECT_NE(sceneText.find("[entity id=\"axle\""), std::string::npos) << sceneText;

    Scene::RestorePrefabIdentities(world, before);
    EXPECT_EQ(TagOf(world, load), "cart.load");
    EXPECT_EQ(TagOf(world, lid), "cart.load.lid");
    ASSERT_NE(world.GetComponent<Components::PrefabInstance>(root), nullptr);

    ASSERT_FALSE(Scene::UnpackPrefabInstance(world, root, Scene::PrefabUnpackDepth::Completely, error).empty())
        << error;
    std::size_t markers = 0;
    world.Query<ECS::Read<Components::PrefabInstance>>().Each([&markers](ECS::EntityHandle, const Components::PrefabInstance&) { ++markers; });
    EXPECT_EQ(markers, 0u);
    EXPECT_EQ(TagOf(world, load), "crate");
    EXPECT_EQ(TagOf(world, lid), "lid");
}

// Design 4.3: a duplicate of an instance is an instance of the same prefab with the same overrides and
// identities of its own; a save writes two [prefab] sections and the reload has both trees once.
TEST_F(PrefabLibraryTests, ACopyOfAnInstanceIsAnInstanceWithItsOverridesAndIdentitiesOfItsOwn)
{
    const GUID crate = Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle handle = FindChild(world, FindChild(world, root));
    Components::Name grip{};
    std::string_view("Grip").copy(grip.value, sizeof(grip.value) - 1);
    world.AddComponentImmediate(handle, grip);
    const std::size_t entityCount = world.GetEntityCount();

    const ECS::EntityHandle copy = CopySubtree(world, root);
    Components::Name copyName{};
    std::string_view("Crate (1)").copy(copyName.value, sizeof(copyName.value) - 1);
    world.AddComponentImmediate(copy, copyName);
    Scene::GiveCopySceneIdentities(world, std::span(&copy, 1));
    const ECS::EntityHandle copyLid = FindChild(world, copy);
    const ECS::EntityHandle copyHandle = FindChild(world, copyLid);
    ASSERT_TRUE(copyHandle.IsValid());
    const auto* marker = world.GetComponent<Components::PrefabInstance>(copy);
    ASSERT_NE(marker, nullptr);
    EXPECT_EQ(marker->Source, crate);
    const std::string copyId = TagOf(world, copy);
    EXPECT_FALSE(copyId.empty());
    EXPECT_NE(copyId, "crate");
    EXPECT_EQ(TagOf(world, copyLid), copyId + ".lid");
    EXPECT_EQ(TagOf(world, copyHandle), copyId + ".lid.handle");
    EXPECT_EQ(TagOf(world, root), "crate") << "the original keeps its identities";

    Components::ParentRelationIndex parentIndex;
    std::vector<Scene::PrefabInstanceEntity> described;
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, copy, parentIndex, described));
    ASSERT_EQ(described.size(), 3u);
    EXPECT_TRUE(FindDescribed(described, copyHandle).HasOverrides()) << "the copy keeps the override";
    EXPECT_FALSE(FindDescribed(described, copyHandle).AddedOnInstance);

    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    const std::filesystem::path scenePath = EngineCore::GetInstance().GetResolvedAssetRoot() / "Copies.scene";
    const auto writeResult = Scene::WriteSceneFile(world, scenePath, options);
    ASSERT_TRUE(writeResult) << writeResult.Error->message;
    const std::string sceneText = ReadText(scenePath);
    EXPECT_NE(sceneText.find("[prefab id=\"" + copyId + "\""), std::string::npos) << sceneText;
    EXPECT_EQ(sceneText.find("[entity"), std::string::npos) << "no member is written as an entity\n" << sceneText;

    ECS::World reloaded;
    Scene::SceneReadOptions loadOptions{};
    loadOptions.AssetResolver = &*m_Resolver;
    const auto readResult = Scene::ReadSceneInto(reloaded, scenePath, loadOptions);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(reloaded.GetEntityCount(), 2 * entityCount);
}

// A prefab's array field loads as the prefab writes it, and an instance's edit of the array is an
// override line that a save and a load keep.
TEST_F(PrefabLibraryTests, AnArrayFieldEditOfAnInstanceSurvivesASaveAndALoad)
{
    const GUID speaker = Register(Write("Speaker.prefab", "[prefab version=1]\n"
                                                          "[entity id=\"root\"]\n"
                                                          "Name.value = \"Speaker\"\n"
                                                          "PrefabArrayProbe.Gains = [0.5, 0.5, 0.5]\n"));
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, speaker, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const auto* placed = world.GetComponent<PrefabArrayProbe>(root);
    ASSERT_NE(placed, nullptr);
    EXPECT_EQ(placed->Gains[1], 0.5f) << "the prefab's array line did not load";
    PrefabArrayProbe edited{};
    edited.Gains[0] = 0.25f;
    edited.Gains[1] = 2.0f;
    edited.Gains[2] = 4.0f;
    world.AddComponentImmediate(root, edited);

    const std::string sceneText = SaveLowered(world, "Speakers.scene");
    EXPECT_NE(sceneText.find("prefabarrayprobe.gains = [0.25, 2, 4]"), std::string::npos) << sceneText;

    ECS::World reloaded;
    const auto readResult = Reload(reloaded, EngineCore::GetInstance().GetResolvedAssetRoot() / "Speakers.scene");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    int count = 0;
    reloaded.Query<ECS::Read<PrefabArrayProbe>>().Each(
        [&](const PrefabArrayProbe& value)
        {
            ++count;
            EXPECT_EQ(value.Gains[0], 0.25f);
            EXPECT_EQ(value.Gains[1], 2.0f);
            EXPECT_EQ(value.Gains[2], 4.0f);
        });
    EXPECT_EQ(count, 1);
}

// A Create Prefab at the path of a removed prefab file rebuilds the template from the new subtree
// under the same GUID, as the editor's Replace and a redo do; an existing file is refused.
TEST_F(PrefabLibraryTests, CreatePrefabAtThePathOfARemovedFileReplacesTheTemplate)
{
    ECS::World world;
    const ECS::EntityHandle crate = CreateNamed(world, "Crate", {});
    const ECS::EntityHandle barrel = CreateNamed(world, "Barrel", {});
    CreateNamed(world, "Hoop", barrel);
    CreateNamed(world, "Lid", barrel);

    const std::filesystem::path prefabPath = EngineCore::GetInstance().GetResolvedAssetRoot() / "Container.prefab";
    std::string error;
    const GUID first = Scene::CreatePrefab(world, crate, prefabPath, error).Prefab;
    ASSERT_FALSE(first.IsNull()) << error;
    EXPECT_EQ(m_Library->FindByGuid(first)->Addresses.size(), 1u);
    EXPECT_TRUE(Scene::CreatePrefab(world, barrel, prefabPath, error).Prefab.IsNull());
    EXPECT_NE(error.find("already exists"), std::string::npos) << error;

    std::filesystem::remove(prefabPath);
    const GUID second = Scene::CreatePrefab(world, barrel, prefabPath, error).Prefab;
    ASSERT_EQ(second, first) << error;
    const auto* rebuilt = m_Library->FindByGuid(second);
    ASSERT_NE(rebuilt, nullptr);
    EXPECT_EQ(rebuilt->Addresses.size(), 3u);
    EXPECT_NE(std::find(rebuilt->Addresses.begin(), rebuilt->Addresses.end(), "hoop"), rebuilt->Addresses.end());
}

// The library keeps one template per file whatever the path's spelling: a Replace at a placed file
// rebuilds that template, so a save and a reload place the new content.
TEST_F(PrefabLibraryTests, AReplaceOfAPlacedFileKeepsOneTemplateAndTheReloadPlacesTheNewContent)
{
    const std::filesystem::path cratePath = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(cratePath);
    ECS::World world;
    ASSERT_TRUE(Scene::PlacePrefab(world, crate, Components::Transform{}, {}).IsValid()) << Log();
    const ECS::EntityHandle barrel = CreateNamed(world, "Barrel", {});
    CreateNamed(world, "Hoop", barrel);
    CreateNamed(world, "Lid", barrel);
    std::filesystem::remove(cratePath);
    std::string error;
    ASSERT_EQ(Scene::CreatePrefab(world, barrel, cratePath, error).Prefab, crate) << error;
    EXPECT_EQ(m_Library->GetResidentCount(), 1u);

    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    const std::filesystem::path scenePath = EngineCore::GetInstance().GetResolvedAssetRoot() / "Replaced.scene";
    const auto writeResult = Scene::WriteSceneFile(world, scenePath, options);
    ASSERT_TRUE(writeResult) << writeResult.Error->message;
    ECS::World reloaded;
    Scene::SceneReadOptions loadOptions{};
    loadOptions.AssetResolver = &*m_Resolver;
    const auto readResult = Scene::ReadSceneInto(reloaded, scenePath, loadOptions);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(reloaded.GetEntityCount(), world.GetEntityCount());
    std::size_t hoops = 0;
    reloaded.Query<ECS::Read<Components::Name>>().Each(
        [&hoops](ECS::EntityHandle, const Components::Name& name) { hoops += name.View() == "Hoop" ? 1u : 0u; });
    EXPECT_EQ(hoops, 1u) << "the reload places the replaced content";
}

// A Create keeps the prefabs that the new instance's PrefabRef fields name, as a scene load does, so
// a game can spawn them at once.
TEST_F(PrefabLibraryTests, CreatePrefabOfASpawnerKeepsThePrefabItNamesSoASpawnSucceeds)
{
    const GUID soldier = Register(Write("Soldier.prefab", kSoldierPrefab));
    ECS::World world;
    const ECS::EntityHandle spawner = CreateNamed(world, "Spawner", {});
    const ECS::EntityHandle post = CreateNamed(world, "Post", spawner);
    PrefabSpawnerProbe probe{};
    probe.Prefab = Components::PrefabRef(soldier);
    world.AddComponentImmediate(post, probe);

    const std::filesystem::path path = EngineCore::GetInstance().GetResolvedAssetRoot() / "Spawner.prefab";
    std::string error;
    ASSERT_FALSE(Scene::CreatePrefab(world, spawner, path, error).Prefab.IsNull()) << error;
    const std::size_t before = world.GetEntityCount();
    EXPECT_TRUE(Scene::SpawnPrefab(world, soldier, Components::Transform{}, {}).IsValid()) << Log();
    EXPECT_EQ(world.GetEntityCount(), before + 2u);
    EXPECT_EQ(CountLines(kNotResidentMessage), 0u) << Log();
}

// A component type that registers after the scene loads: the apply of its kept component holds the
// prefab that its PrefabRef field names, as the load does, so a spawn succeeds.
TEST_F(PrefabLibraryTests, AKeptSpawnerAppliedAfterItsTypeRegistersHoldsThePrefabItNames)
{
    const GUID soldier = Register(Write("Soldier.prefab", kSoldierPrefab));
    ECS::World world;
    const auto readResult = Load(world, "LateBarracks.scene",
                                 "[scene name=\"LateBarracks\" version=1]\n"
                                 "[entity id=\"spawner\"]\n"
                                 "LateSpawnerProbe.Prefab = [path=\"Soldier.prefab\" guid=\"" +
                                     soldier.ToString() + "\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_EQ(m_Library->FindByGuid(soldier), nullptr) << "the load keeps the component of an unknown type";

    RegisterLateProbe<LateSpawnerProbe>("LateSpawnerProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 1u) << Log();
    EXPECT_NE(m_Library->FindByGuid(soldier), nullptr) << Log();
    const std::size_t before = world.GetEntityCount();
    EXPECT_TRUE(Scene::SpawnPrefab(world, soldier, Components::Transform{}, {}).IsValid()) << Log();
    EXPECT_EQ(world.GetEntityCount(), before + 2u);
    EXPECT_EQ(CountLines(kNotResidentMessage), 0u) << Log();
}

// A kept bare component whose type registers without an ECS handler cannot be added yet. It stays
// kept, so a save writes it back, and nothing counts it as applied.
TEST_F(PrefabLibraryTests, AKeptComponentWhoseTypeTheEcsCannotHoldStaysKept)
{
    ECS::World world;
    const auto readResult = Load(world, "LateHandlerless.scene",
                                 "[scene name=\"LateHandlerless\" version=1]\n"
                                 "[entity id=\"post\"]\n"
                                 "LateHandlerlessProbe\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_EQ(world.GetUnresolvedComponents().Map().size(), 1u) << "the load keeps the component of an unknown type";

    RegisterProbe<LateHandlerlessProbe>("LateHandlerlessProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 0u) << Log();
    const auto& kept = world.GetUnresolvedComponents().Map();
    ASSERT_EQ(kept.size(), 1u) << Log();
    ASSERT_EQ(kept.begin()->second.size(), 1u);
    EXPECT_EQ(kept.begin()->second.front().Name, "LateHandlerlessProbe");
}

// A kept component whose asset reference names the asset by its path alone applies when its type
// registers, through the resolver a scene load uses.
TEST_F(PrefabLibraryTests, AKeptComponentWithAPathOnlyAssetReferenceAppliesWhenItsTypeRegisters)
{
    const GUID soldier = Register(Write("Soldier.prefab", kSoldierPrefab));
    ECS::World world;
    const auto readResult = Load(world, "LatePathBarracks.scene",
                                 "[scene name=\"LatePathBarracks\" version=1]\n"
                                 "[entity id=\"spawner\"]\n"
                                 "LatePathSpawnerProbe.Prefab = [path=\"Soldier.prefab\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    RegisterLateProbe<LatePathSpawnerProbe>("LatePathSpawnerProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 1u) << Log();
    std::vector<GUID> prefabs;
    world.Query<ECS::Read<LatePathSpawnerProbe>>().Each(
        [&prefabs](ECS::EntityHandle, const LatePathSpawnerProbe& probe) { prefabs.push_back(probe.Prefab.Guid); });
    EXPECT_EQ(prefabs, std::vector<GUID>{soldier}) << Log();
    EXPECT_TRUE(world.GetUnresolvedComponents().Empty()) << Log();
}

// A kept component with a value its type refuses applies as a load applies it: the component holds
// the other values, and the next save writes each line once, the refused one with its authored text.
TEST_F(PrefabLibraryTests, AKeptComponentWithARefusedValueAppliesAndIsSavedOnceWithItsAuthoredText)
{
    ECS::World world;
    const auto readResult = Load(world, "LateTally.scene",
                                 "[scene name=\"LateTally\" version=1]\n"
                                 "[entity id=\"counter\"]\n"
                                 "LateTallyProbe.Count = 3\n"
                                 "LateTallyProbe.Limit = seven\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    RegisterLateProbe<LateTallyProbe>("LateTallyProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 1u) << Log();
    EXPECT_TRUE(world.GetUnresolvedComponents().Empty()) << Log();
    EXPECT_EQ(CountLines("on 'counter' did not apply now that its type is registered"), 1u) << Log();
    EXPECT_EQ(CountLines("a save writes it back as written"), 1u) << Log();

    const std::string saved = SaveLowered(world, "LateTallySaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "latetallyprobe.count = "), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "latetallyprobe.limit = "), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "latetallyprobe.count = 3\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "latetallyprobe.limit = seven\n"), 1u) << saved;
}

// A kept component with a key its type has no field for applies as a load applies it: the other
// values land, and the entry leaves the store.
TEST_F(PrefabLibraryTests, AKeptComponentWithAKeyItsTypeLacksAppliesWhenItsTypeRegisters)
{
    ECS::World world;
    const auto readResult = Load(world, "LateRenamed.scene",
                                 "[scene name=\"LateRenamed\" version=1]\n"
                                 "[entity id=\"post\"]\n"
                                 "LateRenamedFieldProbe.Value = 4\n"
                                 "LateRenamedFieldProbe.OldName = 2\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    RegisterLateProbe<LateRenamedFieldProbe>("LateRenamedFieldProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 1u) << Log();
    std::vector<std::int32_t> values;
    world.Query<ECS::Read<LateRenamedFieldProbe>>().Each(
        [&values](ECS::EntityHandle, const LateRenamedFieldProbe& probe) { values.push_back(probe.Value); });
    EXPECT_EQ(values, std::vector<std::int32_t>{4}) << Log();
    EXPECT_TRUE(world.GetUnresolvedComponents().Empty()) << Log();
    EXPECT_EQ(CountLines("has no field named 'OldName'"), 1u) << Log();
    EXPECT_EQ(CountLines("kept component 'LateRenamedFieldProbe' on 'post'"), 1u) << Log();
    EXPECT_EQ(CountLines("a save drops it"), 1u) << Log();
}

// A file that holds a component's lines twice, the live lines and then the kept lines, reads them as
// one block whose later lines win, so the save after the apply writes each line once.
TEST_F(PrefabLibraryTests, AComponentSavedTwiceIsReadAndSavedOnceWithTheKeptText)
{
    ECS::World world;
    const auto readResult = Load(world, "LateTwice.scene",
                                 "[scene name=\"LateTwice\" version=1]\n"
                                 "[entity id=\"counter\"]\n"
                                 "LateTwiceSavedProbe.Count = 3\n"
                                 "LateTwiceSavedProbe.Limit = 0\n"
                                 "Name.value = \"Counter\"\n"
                                 "LateTwiceSavedProbe.Count = 3\n"
                                 "LateTwiceSavedProbe.Limit = seven\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    RegisterLateProbe<LateTwiceSavedProbe>("LateTwiceSavedProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 1u) << Log();
    const std::string saved = SaveLowered(world, "LateTwiceSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "latetwicesavedprobe.count = 3\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "latetwicesavedprobe.limit = "), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "latetwicesavedprobe.limit = seven\n"), 1u) << saved;
}

constexpr std::string_view kModuleSceneHeader = "[scene name=\"Module\" version=1]\n[entity id=\"post\"]\n";

// A line for a field that a game module's component does not have yet, read before the module
// reload that adds the field: the reload sets the field to the line's value, not to its default.
TEST_F(PrefabLibraryTests, AFieldLineTheComponentLacksAppliesWhenAModuleReloadAddsTheField)
{
    const std::string name = "SwapArrivalProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    ECS::World world;
    const auto readResult = Load(world, "SwapArrival.scene",
                                 std::string(kModuleSceneHeader) + "SwapArrivalProbe.Count = 3\n"
                                                                   "SwapArrivalProbe.Speed = 7\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle post = FindBySceneId(world, "post");
    ASSERT_TRUE(post.IsValid());

    ReloadModuleComponent(world, type, name, {"Count", "Speed"});
    EXPECT_EQ(ModuleField(world, post, type, 0), 3);
    EXPECT_EQ(ModuleField(world, post, type, 1), 7) << Log();
    EXPECT_EQ(world.GetUnresolvedComponents().FieldsFor(post), nullptr) << "the applied line leaves the store";
}

// A line for a field that the component does not have is kept: the load report says a save writes
// it back, and each save writes it once, as written.
TEST_F(PrefabLibraryTests, AFieldLineTheComponentLacksIsSavedAsWritten)
{
    RegisterModuleComponent("SwapKeepProbe", {"Count"});
    ECS::World world;
    const auto readResult =
        Load(world, "SwapKeep.scene",
             std::string(kModuleSceneHeader) + "SwapKeepProbe.Count = 3\nSwapKeepProbe.Speed = 7\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_EQ(readResult.Degradation.skips.size(), 1u);
    EXPECT_TRUE(readResult.Degradation.skips[0].preserved) << readResult.Degradation.skips[0].message;

    for (const char* file : {"SwapKeepSaved.scene", "SwapKeepSavedAgain.scene"})
    {
        const std::string saved = SaveLowered(world, file);
        EXPECT_EQ(CountOccurrences(saved, "swapkeepprobe.speed = 7\n"), 1u) << saved;
        EXPECT_EQ(CountOccurrences(saved, "swapkeepprobe.count = 3\n"), 1u) << saved;
    }
}

// A line for a field that an engine component does not have is a misspelling or a removed field: the
// load report says a save does not keep it, and the save drops it.
TEST_F(PrefabLibraryTests, AFieldLineAnEngineComponentLacksIsReportedAndDroppedBySave)
{
    RegisterComponentOf({}, "SwapEngineProbe", Int32Fields({"Count"}));
    ECS::World world;
    const auto readResult =
        Load(world, "SwapEngine.scene",
             std::string(kModuleSceneHeader) + "SwapEngineProbe.Count = 3\nSwapEngineProbe.Speed = 7\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_EQ(readResult.Degradation.skips.size(), 1u);
    EXPECT_FALSE(readResult.Degradation.skips[0].preserved);
    EXPECT_EQ(readResult.Degradation.skips[0].message, Scene::UnknownFieldMessage("SwapEngineProbe", "Speed"));

    const std::string saved = SaveLowered(world, "SwapEngineSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "swapengineprobe.speed"), 0u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "swapengineprobe.count = 3\n"), 1u) << saved;
}

// A reload that does not add the field keeps the line, and the line is in the log once, at the load.
TEST_F(PrefabLibraryTests, AFieldLineStaysKeptWithNoNewLogLineWhenAReloadDoesNotAddTheField)
{
    const std::string name = "SwapAbsentProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    ECS::World world;
    const auto readResult =
        Load(world, "SwapAbsent.scene",
             std::string(kModuleSceneHeader) + "SwapAbsentProbe.Count = 3\nSwapAbsentProbe.Speed = 7\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const std::size_t loggedAtLoad = CountLines("Speed");

    ReloadModuleComponent(world, type, name, {"Count", "Range"});
    (void)SaveLowered(world, "SwapAbsentSaved.scene");
    const std::string saved = SaveLowered(world, "SwapAbsentSavedAgain.scene");
    EXPECT_EQ(CountOccurrences(saved, "swapabsentprobe.speed = 7\n"), 1u) << saved;
    EXPECT_EQ(CountLines("Speed"), loggedAtLoad) << Log();
}

constexpr std::string_view kRefusedWarning = "did not apply now that SwapRefusedProbe has the field";

// A line whose value the arrived field refuses: one warning that states the fix, the field keeps its
// default, and a save writes the line as written.
TEST_F(PrefabLibraryTests, AFieldLineWhoseValueTheArrivedFieldRefusesIsWarnedOnceAndSavedAsWritten)
{
    const std::string name = "SwapRefusedProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    ECS::World world;
    const auto readResult =
        Load(world, "SwapRefused.scene",
             std::string(kModuleSceneHeader) + "SwapRefusedProbe.Count = 3\nSwapRefusedProbe.Speed = fast\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle post = FindBySceneId(world, "post");

    ReloadModuleComponent(world, type, name, {"Count", "Speed"});
    (void)Scene::ResolveKeptComponents(world);
    EXPECT_EQ(ModuleField(world, post, type, 1), 0);
    EXPECT_EQ(CountLines(kRefusedWarning), 1u) << Log();
    const std::string saved = SaveLowered(world, "SwapRefusedSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "swaprefusedprobe.speed = "), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "swaprefusedprobe.speed = fast\n"), 1u) << saved;
}

// After the arrived field refuses the line, an edit of that field wins: a save and a later reload
// keep the edit.
TEST_F(PrefabLibraryTests, AnEditOfTheArrivedFieldWinsOverTheRefusedLine)
{
    const std::string name = "SwapEditedProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    ECS::World world;
    const auto readResult =
        Load(world, "SwapEdited.scene",
             std::string(kModuleSceneHeader) + "SwapEditedProbe.Count = 3\nSwapEditedProbe.Speed = fast\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle post = FindBySceneId(world, "post");
    ReloadModuleComponent(world, type, name, {"Count", "Speed"});

    const std::int32_t edited[2] = {3, 9};
    ASSERT_TRUE(world.SetComponentBytesImmediate(post, type, edited, sizeof(edited)));
    (void)Scene::ResolveKeptComponents(world);
    EXPECT_EQ(ModuleField(world, post, type, 1), 9);
    const std::string saved = SaveLowered(world, "SwapEditedSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "swapeditedprobe.speed = 9\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "fast"), 0u) << saved;
}

// An edit of another field of the component before the reload stays: the line sets its own field only.
TEST_F(PrefabLibraryTests, AnEditOfAnotherFieldBeforeTheReloadStaysWhenTheLineApplies)
{
    const std::string name = "SwapSiblingProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    ECS::World world;
    const auto readResult =
        Load(world, "SwapSibling.scene",
             std::string(kModuleSceneHeader) + "SwapSiblingProbe.Count = 3\nSwapSiblingProbe.Speed = 7\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle post = FindBySceneId(world, "post");
    const std::int32_t edited = 5;
    ASSERT_TRUE(world.SetComponentBytesImmediate(post, type, &edited, sizeof(edited)));

    ReloadModuleComponent(world, type, name, {"Count", "Speed"});
    EXPECT_EQ(ModuleField(world, post, type, 0), 5);
    EXPECT_EQ(ModuleField(world, post, type, 1), 7) << Log();
}

// An override line of a prefab instance for a field that the component does not have yet applies to
// the instance when a module reload adds the field.
TEST_F(PrefabLibraryTests, AnInstanceOverrideLineForAMissingFieldAppliesWhenAModuleReloadAddsTheField)
{
    const std::string name = "SwapInstanceProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    Register(Write("Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\nSwapInstanceProbe.Count = 3\n"));
    ECS::World world;
    const auto readResult = Load(world, "SwapInstance.scene",
                                 "[scene name=\"SwapInstance\" version=1]\n"
                                 "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                 "[prefab id=\"crate\" source=\"crate\"]\n"
                                 "SwapInstanceProbe.Speed = 7\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle crate = FindBySceneId(world, "crate");
    ASSERT_TRUE(crate.IsValid());

    ReloadModuleComponent(world, type, name, {"Count", "Speed"});
    EXPECT_EQ(ModuleField(world, crate, type, 0), 3);
    EXPECT_EQ(ModuleField(world, crate, type, 1), 7) << Log();
    const std::string saved = SaveLowered(world, "SwapInstanceSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "swapinstanceprobe.speed = 7\n"), 1u) << saved;
}

// The fields that a reload gives a module component: Count, then the entity field Target.
std::vector<ECS::FieldInfo> CountAndTargetFields()
{
    return {ECS::FieldInfo{"Count", 0, sizeof(std::int32_t), ECS::FieldTypeId::Int32},
            ECS::FieldInfo{"Target", sizeof(std::int32_t), sizeof(ECS::EntityHandle), ECS::FieldTypeId::EntityHandle}};
}

// The entity field Target of the component `type` of `entity`; invalid when it cannot be read.
ECS::EntityHandle TargetOf(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId type)
{
    std::vector<std::uint8_t> bytes;
    ECS::EntityHandle target{};
    if (world.CaptureComponentBytes(entity, type, bytes) && bytes.size() >= sizeof(std::int32_t) + sizeof(target))
        std::memcpy(&target, bytes.data() + sizeof(std::int32_t), sizeof(target));
    return target;
}

constexpr std::string_view kLinkSceneHeader =
    "[scene name=\"Link\" version=1]\n[entity id=\"gate\"]\n[entity id=\"lever\"]\n";

// A kept line of an entity field names the entity that its id named at the load, when the reload adds
// the field.
TEST_F(PrefabLibraryTests, AnEntityFieldLineNamesTheEntityOfItsIdWhenAModuleReloadAddsTheField)
{
    const std::string name = "SwapLinkProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    ECS::World world;
    const auto readResult = Load(world, "SwapLink.scene",
                                 std::string(kLinkSceneHeader) + "SwapLinkProbe.Count = 1\n"
                                                                 "SwapLinkProbe.Target = \"gate\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle gate = FindBySceneId(world, "gate");
    const ECS::EntityHandle lever = FindBySceneId(world, "lever");
    ASSERT_TRUE(gate.IsValid());

    ReloadModuleLayout(world, type, name, CountAndTargetFields());
    EXPECT_EQ(TargetOf(world, lever, type), gate) << Log();
}

// A kept line of an entity field whose id names no entity of the scene is reported once with the
// fix, the field stays empty, and each save writes the line back as written.
TEST_F(PrefabLibraryTests, AnEntityFieldLineWhoseIdNamesNoEntityIsReportedOnceAndSavedAsWritten)
{
    const std::string name = "SwapDanglingProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    ECS::World world;
    const auto readResult = Load(world, "SwapDangling.scene",
                                 std::string(kLinkSceneHeader) + "SwapDanglingProbe.Count = 1\n"
                                                                 "SwapDanglingProbe.Target = \"nowhere\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle lever = FindBySceneId(world, "lever");

    ReloadModuleLayout(world, type, name, CountAndTargetFields());
    (void)Scene::ResolveKeptComponents(world);
    EXPECT_FALSE(TargetOf(world, lever, type).IsValid());
    EXPECT_EQ(CountLines("names the entity 'nowhere', which was not found"), 1u) << Log();
    for (const char* file : {"SwapDanglingSaved.scene", "SwapDanglingSavedAgain.scene"})
    {
        const std::string saved = SaveLowered(world, file);
        EXPECT_EQ(CountOccurrences(saved, "swapdanglingprobe.target = \"nowhere\"\n"), 1u) << saved;
    }
}

// A module component with no field saves its bare name; a kept line that waits for its first field
// is saved after that name.
TEST_F(PrefabLibraryTests, AFieldLineOfAModuleComponentWithNoFieldIsSavedAfterItsName)
{
    RegisterComponentOf("SwapGame", "SwapTagProbe", {});
    ECS::World world;
    const auto readResult =
        Load(world, "SwapTag.scene", std::string(kModuleSceneHeader) + "SwapTagProbe.Speed = 7\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    const std::string saved = SaveLowered(world, "SwapTagSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "swaptagprobe\nswaptagprobe.speed = 7\n"), 1u) << saved;
}

// The load report row of a kept line whose name is near a field of the component names that field.
TEST_F(PrefabLibraryTests, AKeptLineWithANameNearAFieldSuggestsTheField)
{
    RegisterModuleComponent("SwapSpellProbe", {"Count"});
    ECS::World world;
    const auto readResult =
        Load(world, "SwapSpell.scene", std::string(kModuleSceneHeader) + "SwapSpellProbe.Cuont = 3\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_EQ(readResult.Degradation.skips.size(), 1u);
    EXPECT_NE(readResult.Degradation.skips[0].message.find("did you mean 'Count'"), std::string::npos)
        << readResult.Degradation.skips[0].message;
}

// A kept component's entity field names the entity of the scene that its line names, after its type
// registers, as a load with the type registered gives it; a line that names its own entity too.
TEST_F(PrefabLibraryTests, AKeptEntityReferenceNamesTheSceneEntityWhenItsTypeRegisters)
{
    ECS::World world;
    const auto readResult = Load(world, "LateGate.scene",
                                 "[scene name=\"LateGate\" version=1]\n"
                                 "[entity id=\"gate\"]\n"
                                 "[entity id=\"lever\"]\n"
                                 "LateLinkProbe.Target = \"gate\"\n"
                                 "[entity id=\"loop\"]\n"
                                 "LateLinkProbe.Target = \"loop\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    RegisterLateProbe<LateLinkProbe>("LateLinkProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 2u) << Log();
    const auto* lever = world.GetComponent<LateLinkProbe>(FindBySceneId(world, "lever"));
    ASSERT_NE(lever, nullptr) << Log();
    EXPECT_EQ(lever->Target, FindBySceneId(world, "gate")) << Log();
    const ECS::EntityHandle loop = FindBySceneId(world, "loop");
    const auto* self = world.GetComponent<LateLinkProbe>(loop);
    ASSERT_NE(self, nullptr) << Log();
    EXPECT_EQ(self->Target, loop) << Log();
}

// A kept entity field whose line names no entity of the scene reads back empty, and the log names
// the entity, the component, the field and the id once, with the fix.
TEST_F(PrefabLibraryTests, AKeptEntityReferenceToNoEntityOfTheSceneIsLoggedOnceWithTheFix)
{
    ECS::World world;
    const auto readResult = Load(world, "LateDangling.scene",
                                 "[scene name=\"LateDangling\" version=1]\n"
                                 "[entity id=\"lever\"]\n"
                                 "LateDanglingLinkProbe.Target = \"gone\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    RegisterLateProbe<LateDanglingLinkProbe>("LateDanglingLinkProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 1u) << Log();
    const auto* lever = world.GetComponent<LateDanglingLinkProbe>(FindBySceneId(world, "lever"));
    ASSERT_NE(lever, nullptr) << Log();
    EXPECT_FALSE(lever->Target.IsValid());
    EXPECT_EQ(CountLines("kept component 'LateDanglingLinkProbe' on 'lever'"), 1u) << Log();
    EXPECT_EQ(CountLines("LateDanglingLinkProbe.Target names the entity 'gone', which was not found when the line "
                         "applied, so the field is empty: set the field to an entity of the scene, or clear it; a "
                         "save drops it"),
              1u)
        << Log();
}

// A load whose entity field names no entity of the scene reports the line, with the entity, the
// field and the id, and the field reads back empty.
TEST_F(PrefabLibraryTests, AnEntityReferenceToNoEntityOfTheSceneIsALineOfTheLoadReport)
{
    ECS::World world;
    const auto readResult = Load(world, "Dangling.scene",
                                 "[scene name=\"Dangling\" version=1]\n"
                                 "[entity id=\"lever\"]\n"
                                 "PrefabLinkProbe.Target = \"gone\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const auto* lever = world.GetComponent<PrefabLinkProbe>(FindBySceneId(world, "lever"));
    ASSERT_NE(lever, nullptr);
    EXPECT_FALSE(lever->Target.IsValid());
    const std::vector<Scene::SceneDegradation::Skip>& skips = readResult.Degradation.skips;
    ASSERT_EQ(skips.size(), 1u) << Log();
    EXPECT_EQ(skips[0].entityId, "lever");
    EXPECT_EQ(skips[0].field, "Target");
    EXPECT_EQ(skips[0].line, 3);
    EXPECT_NE(skips[0].message.find("names the entity 'gone', which was not found when the line applied"),
              std::string::npos)
        << skips[0].message;
    EXPECT_FALSE(skips[0].preserved);
}

// The save after a kept apply writes the entity field back as the scene id of the entity it names.
TEST_F(PrefabLibraryTests, AKeptEntityReferenceIsSavedAsTheSameSceneIdAfterItsTypeRegisters)
{
    ECS::World world;
    const auto readResult = Load(world, "LateSavedGate.scene",
                                 "[scene name=\"LateSavedGate\" version=1]\n"
                                 "[entity id=\"gate\"]\n"
                                 "[entity id=\"lever\"]\n"
                                 "LateSavedLinkProbe.Target = \"gate\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    RegisterLateProbe<LateSavedLinkProbe>("LateSavedLinkProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 1u) << Log();
    const std::string saved = SaveLowered(world, "LateSavedGateSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "latesavedlinkprobe.target = \"gate\"\n"), 1u) << saved;
}

// A scene loaded beside another keeps its own ids: a kept line names the entity of its own scene,
// not the entity of the same id in the scene loaded first.
TEST_F(PrefabLibraryTests, AKeptEntityReferenceOfAnAdditiveSceneNamesTheEntityOfThatScene)
{
    ECS::World world;
    const auto first = Load(world, "FirstGate.scene",
                            "[scene name=\"FirstGate\" version=1]\n"
                            "[entity id=\"gate\"]\n");
    ASSERT_TRUE(first) << first.Error->message;
    const ECS::EntityHandle firstGate = FindBySceneId(world, "gate");
    Scene::SceneReadOptions options{};
    options.AssetResolver = &*m_Resolver;
    options.AssetRootOverride = m_Resolver->GetAssetRoot();
    Scene::SceneInstantiateOptions additive{};
    additive.ClearWorldFirst = false;
    const auto second = Scene::ReadSceneInto(world,
                                             Write("SecondGate.scene", "[scene name=\"SecondGate\" version=1]\n"
                                                                       "[entity id=\"gate\"]\n"
                                                                       "[entity id=\"lever\"]\n"
                                                                       "LateAdditiveLinkProbe.Target = \"gate\"\n"),
                                             options, additive);
    ASSERT_TRUE(second) << second.Error->message;

    RegisterLateProbe<LateAdditiveLinkProbe>("LateAdditiveLinkProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 1u) << Log();
    ECS::EntityHandle target;
    world.Query<ECS::Read<LateAdditiveLinkProbe>>().Each(
        [&target](ECS::EntityHandle, const LateAdditiveLinkProbe& probe) { target = probe.Target; });
    ASSERT_TRUE(target.IsValid()) << Log();
    EXPECT_NE(target, firstGate) << Log();
    const auto* tag = world.GetComponent<Components::SceneEntityTag>(target);
    ASSERT_NE(tag, nullptr);
    EXPECT_TRUE(tag->View().ends_with(".gate")) << tag->View();
}

// A kept line of a prefab's own entity names the entity of the prefab, in each instance, not an
// entity of the scene with the same id.
TEST_F(PrefabLibraryTests, AKeptEntityReferenceInAPrefabNamesTheMemberOfItsInstance)
{
    Register(Write("Vault.prefab", "[prefab version=1]\n"
                                   "[entity id=\"root\"]\n"
                                   "LatePrefabLinkProbe.Target = \"door\"\n"
                                   "[entity id=\"door\" parent=\"root\"]\n"));
    ECS::World world;
    const auto readResult = Load(world, "Bank.scene",
                                 "[scene name=\"Bank\" version=1]\n"
                                 "[resource id=\"vault\" path=\"Vault.prefab\"]\n"
                                 "[entity id=\"door\"]\n"
                                 "[prefab id=\"vault\" source=\"vault\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    RegisterLateProbe<LatePrefabLinkProbe>("LatePrefabLinkProbe");
    Scene::ResolveKeptComponents(world);
    ECS::EntityHandle target;
    world.Query<ECS::Read<LatePrefabLinkProbe>>().Each(
        [&target](ECS::EntityHandle, const LatePrefabLinkProbe& probe) { target = probe.Target; });
    EXPECT_EQ(target, FindBySceneId(world, "vault.door")) << Log();
    EXPECT_NE(target, FindBySceneId(world, "door")) << Log();
}

// A prefab's kept line of an entity field that its module component does not have yet names the
// member of each instance when a reload adds the field, not an entity of the scene with the same id.
TEST_F(PrefabLibraryTests, AKeptEntityFieldLineInAPrefabNamesTheMemberOfItsInstanceWhenAReloadAddsTheField)
{
    const std::string name = "SwapVaultProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    Register(Write("SwapVault.prefab", "[prefab version=1]\n"
                                       "[entity id=\"root\"]\n"
                                       "SwapVaultProbe.Count = 1\n"
                                       "SwapVaultProbe.Target = \"door\"\n"
                                       "[entity id=\"door\" parent=\"root\"]\n"));
    ECS::World world;
    const auto readResult = Load(world, "SwapBank.scene",
                                 "[scene name=\"SwapBank\" version=1]\n"
                                 "[resource id=\"vault\" path=\"SwapVault.prefab\"]\n"
                                 "[entity id=\"door\"]\n"
                                 "[prefab id=\"vault\" source=\"vault\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    ReloadModuleLayout(world, type, name, CountAndTargetFields());
    const ECS::EntityHandle target = TargetOf(world, FindBySceneId(world, "vault"), type);
    EXPECT_EQ(target, FindBySceneId(world, "vault.door")) << Log();
    EXPECT_NE(target, FindBySceneId(world, "door")) << Log();
}

// A kept line whose entity is destroyed before the type registers reads back empty, and the log reports it.
TEST_F(PrefabLibraryTests, AKeptEntityReferenceToAnEntityDestroyedBeforeItsTypeRegistersIsReported)
{
    ECS::World world;
    const auto readResult = Load(world, "LateDestroyed.scene",
                                 "[scene name=\"LateDestroyed\" version=1]\n"
                                 "[entity id=\"gate\"]\n"
                                 "[entity id=\"lever\"]\n"
                                 "LateDestroyedLinkProbe.Target = \"gate\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    world.DestroyEntityImmediate(FindBySceneId(world, "gate"));

    RegisterLateProbe<LateDestroyedLinkProbe>("LateDestroyedLinkProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 1u) << Log();
    const auto* lever = world.GetComponent<LateDestroyedLinkProbe>(FindBySceneId(world, "lever"));
    ASSERT_NE(lever, nullptr) << Log();
    EXPECT_FALSE(lever->Target.IsValid()) << Log();
    EXPECT_EQ(CountLines("LateDestroyedLinkProbe.Target names the entity 'gate'"), 1u) << Log();
}

constexpr std::string_view kVaultPrefab = "[prefab version=1]\n"
                                          "[entity id=\"root\"]\n"
                                          "[entity id=\"door\" parent=\"root\"]\n";

// An entity field of a scene entity that names a member of a prefab instance of the same scene names
// that member after the load, the save writes the same id, and the next load names the member again.
TEST_F(PrefabLibraryTests, AnEntityFieldThatNamesAMemberOfAnInstanceKeepsItsLinkThroughASaveAndALoad)
{
    Register(Write("Vault.prefab", kVaultPrefab));
    ECS::World world;
    const auto readResult = Load(world, "Bank.scene",
                                 "[scene name=\"Bank\" version=1]\n"
                                 "[resource id=\"vault\" path=\"Vault.prefab\"]\n"
                                 "[entity id=\"lever\"]\n"
                                 "PrefabLinkProbe.Target = \"vault.door\"\n"
                                 "[prefab id=\"vault\" source=\"vault\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_TRUE(readResult.Degradation.skips.empty()) << Log();
    const auto* lever = world.GetComponent<PrefabLinkProbe>(FindBySceneId(world, "lever"));
    ASSERT_NE(lever, nullptr);
    EXPECT_EQ(lever->Target, FindBySceneId(world, "vault.door")) << Log();

    const std::string saved = SaveLowered(world, "BankSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "prefablinkprobe.target = \"vault.door\"\n"), 1u) << saved;
    ECS::World reopened;
    const auto reread = Reload(reopened, EngineCore::GetInstance().GetResolvedAssetRoot() / "BankSaved.scene");
    ASSERT_TRUE(reread) << reread.Error->message;
    const auto* reopenedLever = reopened.GetComponent<PrefabLinkProbe>(FindBySceneId(reopened, "lever"));
    ASSERT_NE(reopenedLever, nullptr);
    EXPECT_EQ(reopenedLever->Target, FindBySceneId(reopened, "vault.door")) << Log();
}

// The same for a member of an instance nested in the scene's instance: its id is the path of instance
// ids and the member's id.
TEST_F(PrefabLibraryTests, AnEntityFieldThatNamesAMemberOfANestedInstanceKeepsItsLinkThroughASaveAndALoad)
{
    Register(Write("Vault.prefab", kVaultPrefab));
    Register(Write("Wing.prefab", "[prefab version=1]\n"
                                  "[resource id=\"vault\" path=\"Vault.prefab\"]\n"
                                  "[entity id=\"root\"]\n"
                                  "[prefab id=\"vault\" source=\"vault\" parent=\"root\"]\n"));
    ECS::World world;
    const auto readResult = Load(world, "Palace.scene",
                                 "[scene name=\"Palace\" version=1]\n"
                                 "[resource id=\"wing\" path=\"Wing.prefab\"]\n"
                                 "[entity id=\"lever\"]\n"
                                 "PrefabLinkProbe.Target = \"wing.vault.door\"\n"
                                 "[prefab id=\"wing\" source=\"wing\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle door = FindBySceneId(world, "wing.vault.door");
    ASSERT_TRUE(door.IsValid()) << Log();
    const auto* lever = world.GetComponent<PrefabLinkProbe>(FindBySceneId(world, "lever"));
    ASSERT_NE(lever, nullptr);
    EXPECT_EQ(lever->Target, door) << Log();

    const std::string saved = SaveLowered(world, "PalaceSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "prefablinkprobe.target = \"wing.vault.door\"\n"), 1u) << saved;
    ECS::World reopened;
    const auto reread = Reload(reopened, EngineCore::GetInstance().GetResolvedAssetRoot() / "PalaceSaved.scene");
    ASSERT_TRUE(reread) << reread.Error->message;
    const auto* reopenedLever = reopened.GetComponent<PrefabLinkProbe>(FindBySceneId(reopened, "lever"));
    ASSERT_NE(reopenedLever, nullptr);
    EXPECT_EQ(reopenedLever->Target, FindBySceneId(reopened, "wing.vault.door")) << Log();
}

// The scene id of the entity that the PrefabLinkProbe of `entity` names, or "<none>".
std::string LinkedSceneId(ECS::World& world, ECS::EntityHandle entity)
{
    const auto* probe = world.GetComponent<PrefabLinkProbe>(entity);
    const auto* tag = probe ? world.GetComponent<Components::SceneEntityTag>(probe->Target) : nullptr;
    return tag ? std::string(tag->View()) : std::string("<none>");
}

// A scene loaded beside another names the member of its own instance: each load's lever names the
// door of the vault of its own load, not the door with the same id in the other scene.
TEST_F(PrefabLibraryTests, AnEntityFieldOfAnAdditiveSceneNamesTheMemberOfItsOwnInstance)
{
    Register(Write("Vault.prefab", kVaultPrefab));
    constexpr std::string_view kBank = "[scene name=\"Bank\" version=1]\n"
                                       "[resource id=\"vault\" path=\"Vault.prefab\"]\n"
                                       "[entity id=\"lever\"]\n"
                                       "PrefabLinkProbe.Target = \"vault.door\"\n"
                                       "[prefab id=\"vault\" source=\"vault\"]\n";
    ECS::World world;
    const auto first = Load(world, "Bank.scene", kBank);
    ASSERT_TRUE(first) << first.Error->message;
    Scene::SceneReadOptions options{};
    options.AssetResolver = &*m_Resolver;
    options.AssetRootOverride = m_Resolver->GetAssetRoot();
    Scene::SceneInstantiateOptions additive{};
    additive.ClearWorldFirst = false;
    const auto second = Scene::ReadSceneInto(world, Write("BankAnnex.scene", kBank), options, additive);
    ASSERT_TRUE(second) << second.Error->message;

    EXPECT_EQ(LinkedSceneId(world, FindBySceneId(world, "lever")), "vault.door") << Log();
    ECS::EntityHandle annexLever;
    world.Query<ECS::Read<Components::SceneEntityTag>>().Each(
        [&annexLever](ECS::EntityHandle entity, const Components::SceneEntityTag& tag)
        {
            if (tag.View().starts_with("import_") && tag.View().ends_with(".lever"))
                annexLever = entity;
        });
    ASSERT_TRUE(annexLever.IsValid()) << Log();
    const std::string annexId(world.GetComponent<Components::SceneEntityTag>(annexLever)->View());
    const std::string annexPrefix = annexId.substr(0, annexId.size() - std::string_view("lever").size());
    EXPECT_EQ(LinkedSceneId(world, annexLever), annexPrefix + "vault.door") << Log();
}

// An entity of a subscene names the member of the subscene's own instance.
TEST_F(PrefabLibraryTests, AnEntityFieldOfASubsceneNamesTheMemberOfItsOwnInstance)
{
    Register(Write("Vault.prefab", kVaultPrefab));
    Write("Annex.scene", "[scene name=\"Annex\" version=1]\n"
                         "[resource id=\"vault\" path=\"Vault.prefab\"]\n"
                         "[entity id=\"lever\"]\n"
                         "PrefabLinkProbe.Target = \"vault.door\"\n"
                         "[prefab id=\"vault\" source=\"vault\"]\n");
    ECS::World world;
    const auto readResult = Load(world, "Campus.scene",
                                 "[scene name=\"Campus\" version=1]\n"
                                 "[resource id=\"annex\" path=\"Annex.scene\"]\n"
                                 "[subscene id=\"annex\" source=\"annex\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(LinkedSceneId(world, FindBySceneId(world, "annex.lever")), "annex.vault.door") << Log();
}

// A member whose path is longer than a scene identity holds has the hashed identity: a field that
// names it by its path resolves, the save writes the hashed identity, and the next load resolves that.
TEST_F(PrefabLibraryTests, AnEntityFieldThatNamesAMemberWithALongPathKeepsItsLinkThroughASaveAndALoad)
{
    const std::string member(30, 'd');
    const std::string instance(40, 'v');
    Register(Write("LongVault.prefab", "[prefab version=1]\n"
                                       "[entity id=\"root\"]\n"
                                       "[entity id=\"" + member + "\" parent=\"root\"]\n"));
    ECS::World world;
    const auto readResult = Load(world, "LongBank.scene",
                                 "[scene name=\"LongBank\" version=1]\n"
                                 "[resource id=\"vault\" path=\"LongVault.prefab\"]\n"
                                 "[entity id=\"lever\"]\n"
                                 "PrefabLinkProbe.Target = \"" + instance + "." + member + "\"\n"
                                 "[prefab id=\"" + instance + "\" source=\"vault\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const std::string linked = LinkedSceneId(world, FindBySceneId(world, "lever"));
    ASSERT_TRUE(linked.ends_with("~" + member)) << linked << "\n" << Log();

    const std::string saved = SaveLowered(world, "LongBankSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "prefablinkprobe.target = \"" + linked + "\"\n"), 1u) << saved;
    ECS::World reopened;
    const auto reread = Reload(reopened, EngineCore::GetInstance().GetResolvedAssetRoot() / "LongBankSaved.scene");
    ASSERT_TRUE(reread) << reread.Error->message;
    EXPECT_EQ(LinkedSceneId(reopened, FindBySceneId(reopened, "lever")), linked) << Log();
}

constexpr std::string_view kSwitchPrefab = "[prefab version=1]\n"
                                           "[entity id=\"root\"]\n"
                                           "[entity id=\"door\" parent=\"root\"]\n"
                                           "[entity id=\"knob\" parent=\"door\"]\n"
                                           "PrefabLinkProbe.Target = \"door\"\n"
                                           "[entity id=\"lever\" parent=\"root\"]\n"
                                           "PrefabLinkProbe.Target = \"door\"\n";

// An override line of an instance that names a member of an instance later in the file names that
// member after the load, the save writes the line back, and the next load names the member again.
TEST_F(PrefabLibraryTests, AnOverrideThatNamesAMemberOfALaterInstanceKeepsItsLinkThroughASaveAndALoad)
{
    Register(Write("Switch.prefab", kSwitchPrefab));
    ECS::World world;
    const auto readResult = Load(world, "Locks.scene",
                                 "[scene name=\"Locks\" version=1]\n"
                                 "[resource id=\"switch\" path=\"Switch.prefab\"]\n"
                                 "[prefab id=\"east\" source=\"switch\"]\n"
                                 "lever/PrefabLinkProbe.Target = \"west.door\"\n"
                                 "[prefab id=\"west\" source=\"switch\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_TRUE(readResult.Degradation.skips.empty()) << Log();
    EXPECT_EQ(LinkedSceneId(world, FindBySceneId(world, "east.lever")), "west.door") << Log();
    EXPECT_EQ(LinkedSceneId(world, FindBySceneId(world, "west.lever")), "west.door") << Log();

    const std::string saved = SaveLowered(world, "LocksSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "lever/prefablinkprobe.target = \"west.door\"\n"), 1u) << saved;
    ECS::World reopened;
    const auto reread = Reload(reopened, EngineCore::GetInstance().GetResolvedAssetRoot() / "LocksSaved.scene");
    ASSERT_TRUE(reread) << reread.Error->message;
    EXPECT_EQ(LinkedSceneId(reopened, FindBySceneId(reopened, "east.lever")), "west.door") << Log();
}

// An override line that names a member which a later instance removes, or a child of that member,
// names no entity: the field is empty and the line is a row of the load report.
TEST_F(PrefabLibraryTests, AnOverrideThatNamesAMemberThatALaterInstanceRemovesIsALineOfTheLoadReport)
{
    Register(Write("Switch.prefab", kSwitchPrefab));
    ECS::World world;
    const auto readResult = Load(world, "Locks.scene",
                                 "[scene name=\"Locks\" version=1]\n"
                                 "[resource id=\"switch\" path=\"Switch.prefab\"]\n"
                                 "[prefab id=\"east\" source=\"switch\"]\n"
                                 "lever/PrefabLinkProbe.Target = \"west.door\"\n"
                                 "door.knob/PrefabLinkProbe.Target = \"west.door.knob\"\n"
                                 "[prefab id=\"west\" source=\"switch\"]\n"
                                 "-entity door\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_FALSE(FindBySceneId(world, "west.door").IsValid());
    const auto* lever = world.GetComponent<PrefabLinkProbe>(FindBySceneId(world, "east.lever"));
    ASSERT_NE(lever, nullptr);
    EXPECT_FALSE(lever->Target.IsValid()) << Log();
    const auto* knob = world.GetComponent<PrefabLinkProbe>(FindBySceneId(world, "east.door.knob"));
    ASSERT_NE(knob, nullptr);
    EXPECT_FALSE(knob->Target.IsValid()) << Log();
    const std::vector<Scene::SceneDegradation::Skip>& skips = readResult.Degradation.skips;
    ASSERT_EQ(skips.size(), 2u) << Log();
    EXPECT_EQ(skips[0].entityId, "east.lever");
    EXPECT_EQ(skips[0].line, 4);
    EXPECT_NE(skips[0].message.find("names the entity 'west.door'"), std::string::npos) << skips[0].message;
    EXPECT_EQ(skips[1].entityId, "east.door.knob");
    EXPECT_NE(skips[1].message.find("names the entity 'west.door.knob'"), std::string::npos) << skips[1].message;
}

// A field that the prefab sets to a member which the instance removes names no entity, in a scene
// and in a nested prefab: the field is empty, the save writes no line for it, and the next load is
// the same. The field is no line of the scene, so the load report has no row for it.
TEST_F(PrefabLibraryTests, AFieldThePrefabSetsToAMemberThatTheInstanceRemovesIsEmptyThroughASaveAndALoad)
{
    Register(Write("Switch.prefab", kSwitchPrefab));
    Register(Write("Wing.prefab", "[prefab version=1]\n"
                                  "[resource id=\"switch\" path=\"Switch.prefab\"]\n"
                                  "[entity id=\"root\"]\n"
                                  "[prefab id=\"west\" source=\"switch\" parent=\"root\"]\n"
                                  "-entity door\n"));
    ECS::World world;
    const auto readResult = Load(world, "Locks.scene",
                                 "[scene name=\"Locks\" version=1]\n"
                                 "[resource id=\"switch\" path=\"Switch.prefab\"]\n"
                                 "[resource id=\"wing\" path=\"Wing.prefab\"]\n"
                                 "[prefab id=\"west\" source=\"switch\"]\n"
                                 "-entity door\n"
                                 "[prefab id=\"wing\" source=\"wing\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_TRUE(readResult.Degradation.skips.empty()) << Log();
    for (const std::string_view lever : {"west.lever", "wing.west.lever"})
    {
        const auto* probe = world.GetComponent<PrefabLinkProbe>(FindBySceneId(world, lever));
        ASSERT_NE(probe, nullptr) << lever;
        EXPECT_FALSE(probe->Target.IsValid()) << lever << "\n" << Log();
    }
    EXPECT_TRUE(OverridesOf(world, FindBySceneId(world, "west"), FindBySceneId(world, "west.lever")).empty())
        << "the empty field is no override";

    const std::string saved = SaveLowered(world, "LocksSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "prefablinkprobe.target"), 0u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "-entity door\n"), 1u) << saved;
    ECS::World reopened;
    const auto reread = Reload(reopened, EngineCore::GetInstance().GetResolvedAssetRoot() / "LocksSaved.scene");
    ASSERT_TRUE(reread) << reread.Error->message;
    EXPECT_TRUE(reread.Degradation.skips.empty()) << Log();
    for (const std::string_view lever : {"west.lever", "wing.west.lever"})
    {
        const auto* probe = reopened.GetComponent<PrefabLinkProbe>(FindBySceneId(reopened, lever));
        ASSERT_NE(probe, nullptr) << lever;
        EXPECT_FALSE(probe->Target.IsValid()) << lever << "\n" << Log();
    }
}

// A kept component of a type that no module registers names no entity for a member that the instance
// removes, so an apply after the type registers leaves its field empty.
TEST_F(PrefabLibraryTests, AKeptComponentThatNamesAMemberThatTheInstanceRemovesNamesNoEntity)
{
    Register(Write("Gate.prefab", "[prefab version=1]\n"
                                  "[entity id=\"root\"]\n"
                                  "[entity id=\"door\" parent=\"root\"]\n"
                                  "[entity id=\"lever\" parent=\"root\"]\n"
                                  "UnregisteredGateProbe.Target = \"door\"\n"));
    ECS::World world;
    const auto readResult = Load(world, "Gates.scene",
                                 "[scene name=\"Gates\" version=1]\n"
                                 "[resource id=\"gate\" path=\"Gate.prefab\"]\n"
                                 "[prefab id=\"west\" source=\"gate\"]\n"
                                 "-entity door\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    ASSERT_NE(store, nullptr);
    const auto kept = store->Map().find(FindBySceneId(world, "west.lever"));
    ASSERT_NE(kept, store->Map().end()) << Log();
    ASSERT_EQ(kept->second.size(), 1u);
    ASSERT_EQ(kept->second[0].NamedEntities.size(), 1u);
    EXPECT_FALSE(kept->second[0].NamedEntities[0].second.IsValid());
}

// An override line in a prefab file that names a member which a sibling nested instance removes names
// no entity: the field is empty, the line is a row of the load report of each scene that places the
// prefab, and the save of the scene writes no line for it.
TEST_F(PrefabLibraryTests, AnOverrideInAPrefabThatNamesAMemberThatASiblingInstanceRemovesIsALineOfTheLoadReport)
{
    Register(Write("Switch.prefab", kSwitchPrefab));
    Register(Write("Vault.prefab", kVaultPrefab));
    Register(Write("Wing.prefab", "[prefab version=1]\n"
                                  "[resource id=\"switch\" path=\"Switch.prefab\"]\n"
                                  "[resource id=\"vault\" path=\"Vault.prefab\"]\n"
                                  "[entity id=\"root\"]\n"
                                  "[prefab id=\"east\" source=\"switch\" parent=\"root\"]\n"
                                  "lever/PrefabLinkProbe.Target = \"west.door\"\n"
                                  "[prefab id=\"west\" source=\"vault\" parent=\"root\"]\n"
                                  "-entity door\n"));
    ECS::World world;
    const auto readResult = Load(world, "Palace.scene",
                                 "[scene name=\"Palace\" version=1]\n"
                                 "[resource id=\"wing\" path=\"Wing.prefab\"]\n"
                                 "[prefab id=\"wing\" source=\"wing\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const auto* lever = world.GetComponent<PrefabLinkProbe>(FindBySceneId(world, "wing.east.lever"));
    ASSERT_NE(lever, nullptr);
    EXPECT_FALSE(lever->Target.IsValid()) << Log();
    const std::vector<Scene::SceneDegradation::Skip>& skips = readResult.Degradation.skips;
    ASSERT_EQ(skips.size(), 1u) << Log();
    EXPECT_EQ(skips[0].entityId, "wing.east.lever");
    EXPECT_EQ(skips[0].line, 6);
    EXPECT_EQ(skips[0].file.filename(), "Wing.prefab") << "the line is a line of the prefab file";
    EXPECT_NE(skips[0].message.find("names the entity 'west.door'"), std::string::npos) << skips[0].message;

    const std::string saved = SaveLowered(world, "PalaceSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "prefablinkprobe.target"), 0u) << saved;
    ECS::World reopened;
    const auto reread = Reload(reopened, EngineCore::GetInstance().GetResolvedAssetRoot() / "PalaceSaved.scene");
    ASSERT_TRUE(reread) << reread.Error->message;
    EXPECT_EQ(reread.Degradation.skips.size(), 1u) << Log();
    EXPECT_EQ(LinkedSceneId(reopened, FindBySceneId(reopened, "wing.east.lever")), "<none>") << Log();
}

// An entity of a prefab file whose parent is a member that a nested instance removes has no parent to
// go under: the load fails with the line of the entity, as for an entity of a scene.
TEST_F(PrefabLibraryTests, AnEntityOfAPrefabUnderAMemberThatANestedInstanceRemovesFailsTheLoad)
{
    Register(Write("Vault.prefab", kVaultPrefab));
    Register(Write("Wing.prefab", "[prefab version=1]\n"
                                  "[resource id=\"vault\" path=\"Vault.prefab\"]\n"
                                  "[entity id=\"root\"]\n"
                                  "[prefab id=\"west\" source=\"vault\" parent=\"root\"]\n"
                                  "-entity door\n"
                                  "[entity id=\"plank\" parent=\"west.door\"]\n"));
    ECS::World world;
    const auto readResult = Load(world, "Palace.scene",
                                 "[scene name=\"Palace\" version=1]\n"
                                 "[resource id=\"wing\" path=\"Wing.prefab\"]\n"
                                 "[prefab id=\"wing\" source=\"wing\"]\n");
    ASSERT_FALSE(readResult) << Log();
    EXPECT_NE(readResult.Error->message.find("Missing parent 'west.door' for entity 'plank'"), std::string::npos)
        << readResult.Error->message;
    EXPECT_EQ(readResult.Error->line, 6);
}

// The same for a nested instance of a prefab file whose parent is a member that a sibling instance
// removes: the load fails with the line of the instance.
TEST_F(PrefabLibraryTests, ANestedInstanceUnderAMemberThatASiblingInstanceRemovesFailsTheLoad)
{
    Register(Write("Vault.prefab", kVaultPrefab));
    Register(Write("Wing.prefab", "[prefab version=1]\n"
                                  "[resource id=\"vault\" path=\"Vault.prefab\"]\n"
                                  "[entity id=\"root\"]\n"
                                  "[prefab id=\"west\" source=\"vault\" parent=\"root\"]\n"
                                  "-entity door\n"
                                  "[prefab id=\"east\" source=\"vault\" parent=\"west.door\"]\n"));
    ECS::World world;
    const auto readResult = Load(world, "Palace.scene",
                                 "[scene name=\"Palace\" version=1]\n"
                                 "[resource id=\"wing\" path=\"Wing.prefab\"]\n"
                                 "[prefab id=\"wing\" source=\"wing\"]\n");
    ASSERT_FALSE(readResult) << Log();
    EXPECT_NE(readResult.Error->message.find("Missing parent 'west.door' for prefab instance 'east'"),
              std::string::npos)
        << readResult.Error->message;
    EXPECT_EQ(readResult.Error->line, 6);
}

// A template built while a component type of its prefab is not registered keeps that component
// aside; after the type registers, the next load of the scene places the instance with the component.
// The placed instance moves to the rebuilt template, so no retired template stays after the frame boundary.
TEST_F(PrefabLibraryTests, ATemplateBuiltBeforeAComponentTypeRegistersPlacesTheComponentAfterIt)
{
    const GUID outpost =
        Register(Write("Outpost.prefab", "[prefab version=1]\n[entity id=\"root\"]\nLateMarkerProbe.Value = 7\n"));
    constexpr std::string_view kFrontier = "[scene name=\"Frontier\" version=1]\n"
                                           "[resource id=\"outpost\" path=\"Outpost.prefab\"]\n"
                                           "[prefab id=\"outpost\" source=\"outpost\"]\n";
    ECS::World world;
    const auto first = Load(world, "Frontier.scene", kFrontier);
    ASSERT_TRUE(first) << first.Error->message;

    RegisterLateProbe<LateMarkerProbe>("LateMarkerProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 1u) << Log();
    const Scene::PrefabTemplate* rebuilt = m_Library->FindByGuid(outpost);
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 0u) << Log();
    EXPECT_EQ(m_Library->FindByGuid(outpost), rebuilt) << "a second call rebuilds nothing";
    m_Library->CollectAtFrameBoundary();
    EXPECT_EQ(m_Library->GetRetiredCount(), 0u) << "the placed instance shows the rebuilt template";

    ECS::World reopened;
    const auto second = Load(reopened, "Frontier.scene", kFrontier);
    ASSERT_TRUE(second) << second.Error->message;
    std::vector<std::int32_t> values;
    reopened.Query<ECS::Read<LateMarkerProbe>>().Each([&values](ECS::EntityHandle, const LateMarkerProbe& marker)
                                                      { values.push_back(marker.Value); });
    EXPECT_EQ(values, std::vector<std::int32_t>{7}) << Log();
}

// A Place keeps the prefabs that the instance's PrefabRef fields name, as a scene load does; two
// prefabs that name each other both stay resident and the hold ends.
TEST_F(PrefabLibraryTests, PlacePrefabOfASpawnerKeepsThePrefabsItNamesThroughACycle)
{
    const GUID soldier = Register(Write("Soldier.prefab", kSoldierPrefab));
    const GUID barracks = Register(Write("Barracks.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                             "PrefabSpawnerProbe.Prefab = [path=\"Soldier.prefab\" "
                                                             "guid=\"" + soldier.ToString() + "\"]\n"));
    Write("Soldier.prefab", std::string(kSoldierPrefab) + "PrefabSpawnerProbe.Prefab = [path=\"Barracks.prefab\" "
                                                          "guid=\"" + barracks.ToString() + "\"]\n");
    ECS::World world;
    ASSERT_TRUE(Scene::PlacePrefab(world, barracks, Components::Transform{}, {}).IsValid()) << Log();
    EXPECT_EQ(m_Library->GetResidentCount(), 2u) << Log();
    const std::size_t before = world.GetEntityCount();
    EXPECT_TRUE(Scene::SpawnPrefab(world, soldier, Components::Transform{}, {}).IsValid()) << Log();
    EXPECT_EQ(world.GetEntityCount(), before + 2u);
    EXPECT_EQ(CountLines(kNotResidentMessage), 0u) << Log();
}

// A prefab stays resident while a world holds it and is evicted at the frame boundary after the
// world is cleared or destroyed.
TEST_F(PrefabLibraryTests, APrefabNoWorldHoldsIsEvictedAtTheFrameBoundary)
{
    const GUID soldier = Register(Write("Soldier.prefab", kSoldierPrefab));
    const std::string scene = "[scene name=\"S\" version=1]\n[resource id=\"p\" path=\"Soldier.prefab\"]\n"
                              "[prefab id=\"a\" source=\"p\"]\n[prefab id=\"b\" source=\"p\"]\n";
    ECS::World cleared;
    const auto readResult = Load(cleared, "A.scene", scene);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    auto destroyed = std::make_unique<ECS::World>();
    const auto readResult2 = Load(*destroyed, "B.scene", scene);
    ASSERT_TRUE(readResult2) << readResult2.Error->message;
    const auto* prefab = m_Library->FindByGuid(soldier);
    ASSERT_NE(prefab, nullptr);
    EXPECT_EQ(m_Library->GetReferenceCount(prefab->Path), 2u);

    m_Library->CollectAtFrameBoundary();
    EXPECT_EQ(m_Library->GetResidentCount(), 1u);
    cleared.Clear();
    m_Library->CollectAtFrameBoundary();
    ASSERT_EQ(m_Library->GetResidentCount(), 1u);
    EXPECT_EQ(m_Library->GetReferenceCount(m_Library->FindByGuid(soldier)->Path), 1u);
    destroyed.reset();
    m_Library->CollectAtFrameBoundary();
    EXPECT_EQ(m_Library->GetResidentCount(), 0u);
    EXPECT_EQ(m_Library->GetWorld().GetEntityCount(), 0u);
}

// Design 3.1, generations: a rebuild builds the new template beside the old one; the old one stays
// valid until the frame boundary, which frees it (no holder of a retired template exists).
TEST_F(PrefabLibraryTests, ARebuildKeepsBothGenerationsUntilTheFrameBoundary)
{
    const GUID soldier = Register(Write("Soldier.prefab", kSoldierPrefab));
    ECS::World world;
    const auto readResult = Load(world, "S.scene",
                     "[scene name=\"S\" version=1]\n[resource id=\"p\" path=\"Soldier.prefab\"]\n"
                     "[prefab id=\"a\" source=\"p\"]\n");
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    const auto* first = m_Library->FindByGuid(soldier);
    ASSERT_NE(first, nullptr);
    const std::vector<ECS::EntityHandle> firstEntities = first->Entities;
    EXPECT_EQ(first->Generation, 0u);

    Write("Soldier.prefab", std::string(kSoldierPrefab) + "[entity id=\"pack\" parent=\"root\"]\n");
    const GUID changed[] = {soldier};
    m_Library->RebuildChanged(changed);

    const auto* second = m_Library->FindByGuid(soldier);
    ASSERT_NE(second, nullptr);
    EXPECT_EQ(second->Generation, 1u);
    EXPECT_EQ(second->Entities.size(), 3u);
    EXPECT_EQ(m_Library->GetRetiredCount(), 1u);
    for (const ECS::EntityHandle entity : firstEntities)
        EXPECT_TRUE(m_Library->GetWorld().IsValid(entity)) << "the old generation is valid until the boundary";

    m_Library->CollectAtFrameBoundary();
    EXPECT_EQ(m_Library->GetRetiredCount(), 0u);
    for (const ECS::EntityHandle entity : firstEntities)
        EXPECT_FALSE(m_Library->GetWorld().IsValid(entity));
    EXPECT_EQ(m_Library->GetWorld().GetEntityCount(), 3u);
    EXPECT_EQ(m_Library->GetReferenceCount(second->Path), 1u) << "the world's hold survives the rebuild";
}

// A spawn copies through the clone plan its template's generation was inserted with; a rebuilt
// generation copies through a plan of its own.
TEST_F(PrefabLibraryTests, SpawnsReuseTheGenerationsClonePlanAndARebuildPlansAgain)
{
    const GUID soldier = Register(Write("Soldier.prefab", kSoldierPrefab));
    ECS::World holder;
    const auto readResult = Load(holder, "S.scene",
                     "[scene name=\"S\" version=1]\n[resource id=\"p\" path=\"Soldier.prefab\"]\n"
                     "[prefab id=\"a\" source=\"p\"]\n");
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    const auto* first = m_Library->FindByGuid(soldier);
    ASSERT_NE(first, nullptr);
    const ECS::ClonePlan* firstPlan = &first->Plan;

    ECS::World world;
    ASSERT_TRUE(Scene::SpawnPrefab(world, soldier, Components::Transform{}, {}).IsValid());
    ASSERT_TRUE(Scene::SpawnPrefab(world, soldier, Components::Transform{}, {}).IsValid());
    EXPECT_EQ(world.GetEntityCount(), 4u);
    ASSERT_EQ(m_Library->FindByGuid(soldier), first) << "a spawn builds no template";
    EXPECT_EQ(&first->Plan, firstPlan);

    Write("Soldier.prefab", std::string(kSoldierPrefab) + "[entity id=\"pack\" parent=\"root\"]\n");
    const GUID changed[] = {soldier};
    m_Library->RebuildChanged(changed);
    const auto* second = m_Library->FindByGuid(soldier);
    ASSERT_NE(second, nullptr);
    EXPECT_NE(&second->Plan, firstPlan);
    ASSERT_TRUE(Scene::SpawnPrefab(world, soldier, Components::Transform{}, {}).IsValid());
    EXPECT_EQ(world.GetEntityCount(), 7u) << "the new generation's plan copies its three entities";
}

// A template build that fails part-way leaves none of its entities in the library world.
TEST_F(PrefabLibraryTests, ATemplateBuildThatFailsLeavesNothingInTheLibrary)
{
    Write("Rifle.prefab", "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"scope\" parent=\"root\"]\n");
    Write("Squad.prefab", "[prefab version=1]\n"
                          "[resource id=\"rifle\" path=\"Rifle.prefab\"]\n"
                          "[resource id=\"missing\" path=\"Missing.prefab\"]\n"
                          "[entity id=\"root\"]\n"
                          "[prefab id=\"first\" source=\"rifle\" parent=\"root\"]\n"
                          "[prefab id=\"second\" source=\"missing\" parent=\"root\"]\n");
    ECS::World world;
    EXPECT_FALSE(Load(world, "S.scene",
                      "[scene name=\"S\" version=1]\n[resource id=\"p\" path=\"Squad.prefab\"]\n"
                      "[prefab id=\"squad\" source=\"p\"]\n"));
    EXPECT_EQ(m_Library->GetResidentCount(), 0u);
    EXPECT_EQ(m_Library->GetWorld().GetEntityCount(), 0u);
}

// A PrefabRef to a prefab that does not parse logs one line: the file once, as it is spelled on disk
// and relative to the asset root, then the line and the parser's message. Nothing stays resident.
TEST_F(PrefabLibraryTests, APrefabRefToAPrefabThatDoesNotParseLogsItsFileOnceWithTheLine)
{
    const GUID broken = Register(Write("Broken.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                        "[entity id=\"a.b\" parent=\"root\"]\n"));
    ECS::World world;
    const auto readResult = Load(world, "Barracks.scene",
                     "[scene name=\"Barracks\" version=1]\n"
                     "[entity id=\"spawner\"]\n"
                     "PrefabSpawnerProbe.Prefab = [path=\"Broken.prefab\" guid=\"" + broken.ToString() + "\"]\n");
    ASSERT_TRUE(readResult)
        << readResult.Error->message;

    EXPECT_EQ(CountLines("a PrefabRef names a prefab that could not be loaded: Broken.prefab:3: "), 1u) << Log();
    for (const std::string& line : m_Lines)
    {
        if (line.find("could not be loaded") == std::string::npos)
            continue;
        const std::string folded = ToLowerAscii(line);
        EXPECT_EQ(folded.find("broken.prefab"), folded.rfind("broken.prefab")) << "the file once: " << line;
    }
    EXPECT_EQ(m_Library->GetResidentCount(), 0u);
    EXPECT_EQ(m_Library->GetWorld().GetEntityCount(), 0u);
}

#if !defined(NDEBUG)
// A death-test child dies on a CRT assert; on Windows that must print to stderr instead of opening
// a dialog nobody can dismiss.
void SuppressCrtDialogsInDeathTestChild()
{
#if defined(_WIN32)
    _set_error_mode(_OUT_TO_STDERR);
    _set_abort_behavior(0, _WRITE_ABORT_MSG);
#endif
}

// Spawns in a job body that the main thread runs while it waits: the pool's one worker is busy.
void SpawnInAJobTheMainThreadRuns(ECS::World& world, const GUID& prefab)
{
    // Declared before the pool: the held job can still read it after the release.
    std::atomic<bool> release{false};
    JobSystem::WorkStealingThreadPool pool(1);
    std::atomic<bool> started{false};
    JobSystem::JobCounter blocker;
    JobSystem::JobCounter spawn;
    pool.Run([&] { started = true; while (!release.load()) std::this_thread::yield(); }, blocker);
    while (!started)
        std::this_thread::yield();
    pool.Run([&] { Scene::SpawnPrefab(world, prefab, Components::Transform{}, {}); }, spawn);
    pool.Wait(spawn);
    release = true;
    pool.Wait(blocker);
}

// A job body is not the main thread for a spawn, also when the main thread runs it while it waits.
TEST_F(PrefabLibraryTests, ASpawnInAJobBodyThatTheMainThreadRunsAsserts)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    const GUID soldier = Register(Write("Soldier.prefab", kSoldierPrefab));
    ECS::World world;
    const auto readResult = Load(world, "Barracks.scene",
                     "[scene name=\"Barracks\" version=1]\n"
                     "[entity id=\"spawner\"]\n"
                     "PrefabSpawnerProbe.Prefab = [path=\"Soldier.prefab\" guid=\"" + soldier.ToString() + "\"]\n");
    ASSERT_TRUE(readResult)
        << readResult.Error->message;
    EXPECT_DEATH(
        {
            SuppressCrtDialogsInDeathTestChild();
            SpawnInAJobTheMainThreadRuns(world, soldier);
        },
        "main thread");
}
#endif

// Writes `text` to the prefab `file` and reports the change as the file watcher does.
void ChangeOnDisk(Scene::PrefabLibrary& library, const std::filesystem::path& file, const GUID& prefab,
                  std::string_view text)
{
    std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
    const GUID changed[] = {prefab};
    library.RebuildChanged(changed);
}

constexpr std::string_view kCrateTopPrefab = "[prefab version=1]\n"
                                             "[entity id=\"root\"]\n"
                                             "Name.value = \"Crate\"\n"
                                             "[entity id=\"lid\" parent=\"root\"]\n"
                                             "Name.value = \"Top\"\n"
                                             "Transform.position = (0, 2, 0)\n"
                                             "[entity id=\"handle\" parent=\"lid\"]\n"
                                             "Name.value = \"Handle\"\n";

// Design 2.5 and 2.6: a prefab file changed on disk reaches the instances of every world that holds the
// prefab. A field the instance does not override takes the new value; an override stays; no entity is
// made again, so every handle stays valid.
TEST_F(PrefabLibraryTests, AFileChangeReachesTheInstancesOfEveryWorldAndKeepsTheirOverrides)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World scene;
    ECS::World preview;
    const ECS::EntityHandle first = Scene::PlacePrefab(scene, crate, Components::Transform{}, {});
    const ECS::EntityHandle second = Scene::PlacePrefab(scene, crate, Components::Transform{}, {});
    const ECS::EntityHandle other = Scene::PlacePrefab(preview, crate, Components::Transform{}, {});
    ASSERT_TRUE(first.IsValid() && second.IsValid() && other.IsValid()) << Log();
    const ECS::EntityHandle firstLid = FindChild(scene, first);
    const ECS::EntityHandle secondLid = FindChild(scene, second);
    const ECS::EntityHandle otherLid = FindChild(preview, other);
    Rename(scene, secondLid, "Mine");

    ChangeOnDisk(*m_Library, file, crate, kCrateTopPrefab);

    EXPECT_EQ(NameOf(scene, firstLid), "Top");
    EXPECT_EQ(NameOf(preview, otherLid), "Top");
    EXPECT_EQ(NameOf(scene, secondLid), "Mine");
    const auto* moved = scene.GetComponent<Components::Transform>(firstLid);
    ASSERT_NE(moved, nullptr);
    EXPECT_DOUBLE_EQ(moved->GetPosition().Y, 2.0);
    EXPECT_TRUE(OverridesOf(scene, first, firstLid).empty()) << "the old value is no override";
    EXPECT_EQ(OverridesOf(scene, second, secondLid).size(), 1u);
    EXPECT_TRUE(OverridesOf(preview, other, otherLid).empty());
    EXPECT_TRUE(scene.IsValid(first) && scene.IsValid(firstLid) && preview.IsValid(otherLid));
}

// Design 2.6: a field the instance kept because it differed gets a record at the prefab change, so it stays an
// override when the prefab takes the same value, and the next change does not move it (Crate A's lid in #5858).
TEST_F(PrefabLibraryTests, AFieldThePrefabChangesToTheInstanceValueStaysAnOverrideAndKeepsItsValue)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    Rename(world, lid, "Top");

    ChangeOnDisk(*m_Library, file, crate, kCrateTopPrefab);
    const std::vector<Scene::PrefabOverride> kept = OverridesOf(world, root, lid);
    ASSERT_EQ(kept.size(), 1u) << "the value equal to the prefab's is an override";
    EXPECT_EQ(kept[0].Kind, Scene::PrefabOverrideKind::Field);
    EXPECT_EQ(kept[0].Field, "value");

    ChangeOnDisk(*m_Library, file, crate, kCratePrefab);
    EXPECT_EQ(NameOf(world, lid), "Top");
    EXPECT_EQ(OverridesOf(world, root, lid).size(), 1u);
}

// A field that the prefab sets to a member which the instance removes is empty and no override, so a
// prefab change of the field reaches the instance.
TEST_F(PrefabLibraryTests, APrefabChangeReachesAFieldThatNamedAMemberThatTheInstanceRemoves)
{
    const std::filesystem::path file = Write("Switch.prefab", kSwitchPrefab);
    const GUID prefab = Register(file);
    ECS::World world;
    const auto readResult = Load(world, "Locks.scene",
                                 "[scene name=\"Locks\" version=1]\n"
                                 "[resource id=\"switch\" path=\"Switch.prefab\"]\n"
                                 "[prefab id=\"west\" source=\"switch\"]\n"
                                 "-entity door\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    ChangeOnDisk(*m_Library, file, prefab,
                 "[prefab version=1]\n"
                 "[entity id=\"root\"]\n"
                 "[entity id=\"door\" parent=\"root\"]\n"
                 "[entity id=\"lever\" parent=\"root\"]\n"
                 "PrefabLinkProbe.Target = \"root\"\n");
    const ECS::EntityHandle lever = FindBySceneId(world, "west.lever");
    EXPECT_EQ(LinkedSceneId(world, lever), "west") << Log();
    EXPECT_TRUE(OverridesOf(world, FindBySceneId(world, "west"), lever).empty());
}

// A member that the instance moves under another member is no member at its address in the prefab. A
// revert of a field that the prefab sets to that member empties the field, as a save and a load give.
TEST_F(PrefabLibraryTests, ARevertOfAFieldThatThePrefabSetsToAMovedMemberEmptiesTheField)
{
    Register(Write("Switch.prefab", kSwitchPrefab));
    ECS::World world;
    const auto readResult = Load(world, "Locks.scene",
                                 "[scene name=\"Locks\" version=1]\n"
                                 "[resource id=\"switch\" path=\"Switch.prefab\"]\n"
                                 "[prefab id=\"west\" source=\"switch\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle west = FindBySceneId(world, "west");
    const ECS::EntityHandle door = FindBySceneId(world, "west.door");
    const ECS::EntityHandle lever = FindBySceneId(world, "west.lever");
    world.AddComponentImmediate(door, Components::Parent{lever});
    world.GetComponentForWrite<PrefabLinkProbe>(lever)->Target = west;

    const std::vector<Scene::PrefabOverride> overrides = OverridesOf(world, west, lever);
    const auto target = std::find_if(overrides.begin(), overrides.end(), [](const Scene::PrefabOverride& entry)
                                     { return entry.Kind == Scene::PrefabOverrideKind::Field && entry.Field == "Target"; });
    ASSERT_NE(target, overrides.end()) << Log();
    std::string error;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    ASSERT_TRUE(Scene::RevertPrefabOverride(world, lever, *target, forgotten, error)) << error;
    EXPECT_EQ(LinkedSceneId(world, lever), "<none>") << Log();
}

// Design 2.6: Revert to prefab value drops the record and the field follows the next prefab change; the record
// calls of the editor's undo and redo give the record back and drop it again.
TEST_F(PrefabLibraryTests, ARevertDropsTheRecordAndTheFieldFollowsTheNextPrefabChange)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    Rename(world, lid, "Top");
    ChangeOnDisk(*m_Library, file, crate, kCrateTopPrefab);
    const std::vector<Scene::PrefabOverride> kept = OverridesOf(world, root, lid);
    ASSERT_EQ(kept.size(), 1u);

    std::string error;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    ASSERT_TRUE(Scene::RevertPrefabOverride(world, lid, kept[0], forgotten, error)) << error;
    EXPECT_TRUE(OverridesOf(world, root, lid).empty());
    const std::vector<Scene::PrefabOverrideTarget> targets{{lid, kept[0]}};
    Scene::RecordPrefabOverrides(world, targets);
    EXPECT_EQ(OverridesOf(world, root, lid).size(), 1u);
    Scene::ForgetPrefabOverrides(world, targets);
    EXPECT_TRUE(OverridesOf(world, root, lid).empty());

    ChangeOnDisk(*m_Library, file, crate, kCratePrefab);
    EXPECT_EQ(NameOf(world, lid), "Lid");
}

// Design 2.6: each field line of a [prefab] section is a record, so a line equal to the prefab's value loads as
// an override and the save writes it again.
TEST_F(PrefabLibraryTests, AFieldLineEqualToThePrefabValueLoadsAsAnOverrideAndTheSaveKeepsIt)
{
    Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const auto readResult = Load(world, "Yard.scene",
                                 "[scene name=\"Yard\" version=1]\n[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                 "[prefab id=\"crate\" source=\"crate\"]\nlid/Name.value = \"Lid\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ECS::EntityHandle root{};
    world.Query<ECS::Read<Components::PrefabInstance>>().Each(
        [&root](ECS::EntityHandle entity, const Components::PrefabInstance&) { root = entity; });
    ASSERT_TRUE(root.IsValid());
    const ECS::EntityHandle lid = FindChild(world, root);
    EXPECT_EQ(NameOf(world, lid), "Lid");
    EXPECT_EQ(OverridesOf(world, root, lid).size(), 1u);

    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    const std::filesystem::path scenePath = EngineCore::GetInstance().GetResolvedAssetRoot() / "Saved.scene";
    const auto writeResult = Scene::WriteSceneFile(world, scenePath, options);
    ASSERT_TRUE(writeResult) << writeResult.Error->message;
    EXPECT_NE(ReadText(scenePath).find("lid/Name.value = \"Lid\"\n"), std::string::npos) << ReadText(scenePath);
}

// Design 2.5: a child the prefab gains appears in each instance under its parent, as a member; a child the
// prefab loses leaves each instance. An entity the instance added under the lost child moves to the nearest
// entity that stays, and keeps its values.
TEST_F(PrefabLibraryTests, AChildThePrefabGainsOrLosesIsAddedToOrRemovedFromEachInstance)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    const ECS::EntityHandle handle = FindChild(world, lid);
    ASSERT_TRUE(handle.IsValid());
    const ECS::EntityHandle sticker = world.CreateEntity();
    Components::Name stickerName{};
    std::string_view("Sticker").copy(stickerName.value, sizeof(stickerName.value) - 1);
    world.AddComponentImmediate(sticker, stickerName);
    world.AddComponentImmediate(sticker, Components::Parent{handle});

    ChangeOnDisk(*m_Library, file, crate,
                 "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n"
                 "[entity id=\"lid\" parent=\"root\"]\nName.value = \"Lid\"\nTransform.position = (0, 1, 0)\n"
                 "[entity id=\"hinge\" parent=\"lid\"]\nName.value = \"Hinge\"\n");

    EXPECT_FALSE(world.IsValid(handle)) << "the prefab lost the handle";
    ASSERT_TRUE(world.IsValid(lid));
    const ECS::EntityHandle hinge = FindChildNamed(world, lid, "Hinge");
    ASSERT_TRUE(hinge.IsValid()) << "the prefab gained the hinge";
    ASSERT_TRUE(world.IsValid(sticker));
    const auto* stickerParent = world.GetComponent<Components::Parent>(sticker);
    ASSERT_NE(stickerParent, nullptr);
    EXPECT_EQ(stickerParent->Entity, lid);

    Components::ParentRelationIndex parentIndex;
    std::vector<Scene::PrefabInstanceEntity> entities;
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, root, parentIndex, entities));
    for (const Scene::PrefabInstanceEntity& entity : entities)
    {
        EXPECT_FALSE(entity.HasOverrides()) << NameOf(world, entity.Entity) << " has an override";
        EXPECT_EQ(entity.AddedOnInstance, entity.Entity == sticker) << NameOf(world, entity.Entity);
    }
    EXPECT_EQ(entities.size(), 4u) << "the root, the lid, the hinge and the sticker";
}

// Design 2.5: an entity the instance added under a lost child keeps its world position when it moves to
// the nearest entity that stays.
TEST_F(PrefabLibraryTests, AnEntityAddedUnderALostChildKeepsItsWorldPosition)
{
    const std::filesystem::path file = Write("Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                             "[entity id=\"lid\" parent=\"root\"]\nTransform.position = (0, 1, 0)\n"
                                                             "[entity id=\"handle\" parent=\"lid\"]\nTransform.position = (2, 0, 0)\n");
    const GUID crate = Register(file);
    ECS::World world;
    Engine::Renderer::TransformHierarchySystem hierarchy;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle handle = FindChild(world, FindChild(world, root));
    ASSERT_TRUE(handle.IsValid());
    const ECS::EntityHandle sticker = world.CreateEntity();
    world.AddComponentImmediate(sticker, Components::Transform::FromTRS(Mathematics::WorldPosition{0.0, 0.0, 3.0}, Quaternion::Identity(),
                                                                        Vector3(1.0f, 1.0f, 1.0f)));
    world.AddComponentImmediate(sticker, Components::Parent{handle});
    hierarchy.Update(world, 0.0f);
    ASSERT_DOUBLE_EQ(world.GetComponent<Components::WorldTransform>(sticker)->GetPosition().X, 2.0);

    ChangeOnDisk(*m_Library, file, crate,
                 "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"lid\" parent=\"root\"]\nTransform.position = (0, 1, 0)\n");
    hierarchy.Update(world, 0.0f);

    ASSERT_FALSE(world.IsValid(handle)) << "the prefab lost the handle";
    const Mathematics::WorldPosition position = world.GetComponent<Components::WorldTransform>(sticker)->GetPosition();
    EXPECT_NEAR(position.X, 2.0, 1e-5);
    EXPECT_NEAR(position.Y, 1.0, 1e-5);
    EXPECT_NEAR(position.Z, 3.0, 1e-5);
}

// Design 2.5: a deferred world takes no prefab file change until it resumes, then takes every change made
// in the meantime. The generation its instances show stays alive while it is deferred.
TEST_F(PrefabLibraryTests, ADeferredWorldTakesEveryChangeWhenItResumes)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    m_Library->SetPropagationDeferred(world, true);

    ChangeOnDisk(*m_Library, file, crate, kCrateTopPrefab);
    m_Library->CollectAtFrameBoundary();
    std::string three(kCrateTopPrefab);
    three.replace(three.find("\"Top\""), 5, "\"Three\"");
    ChangeOnDisk(*m_Library, file, crate, three);
    m_Library->CollectAtFrameBoundary();

    EXPECT_EQ(NameOf(world, lid), "Lid") << "a deferred world took a change";
    EXPECT_EQ(m_Library->GetRetiredCount(), 1u) << "only the generation the deferred world shows stays";

    m_Library->SetPropagationDeferred(world, false);
    EXPECT_EQ(NameOf(world, lid), "Three");
    EXPECT_TRUE(OverridesOf(world, root, lid).empty());
    m_Library->CollectAtFrameBoundary();
    EXPECT_EQ(m_Library->GetRetiredCount(), 0u);
}

// Design 2.6: a rewrite of a prefab file that changes no instance, such as the file watcher's report of the
// editor's own Apply, reports no change.
TEST_F(PrefabLibraryTests, ARewriteThatChangesNoInstanceReportsNoChange)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    ASSERT_TRUE(Scene::PlacePrefab(world, crate, Components::Transform{}, {}).IsValid()) << Log();
    int changes = 0;
    const EventSubscription subscription =
        m_Library->InstancesChanged.Subscribe([&changes](ECS::World&) { ++changes; });

    ChangeOnDisk(*m_Library, file, crate, kCratePrefab);
    EXPECT_EQ(changes, 0) << "a rewrite with the same text reported a change";

    ChangeOnDisk(*m_Library, file, crate, kCrateTopPrefab);
    EXPECT_EQ(changes, 1);
}

// A prefab file that changes on disk to a spline past the point limit does not rebuild: the log names the file, the
// line and the fix, and a spawn still copies the earlier template.
TEST_F(PrefabLibraryTests, ARebuildOfAPrefabPastTheSplinePointLimitKeepsTheEarlierTemplate)
{
    const std::filesystem::path file = Write("Track.prefab", "[prefab version=1]\n"
                                                             "[entity id=\"root\"]\n"
                                                             "Spline.pointCount = 2\n");
    const GUID track = Register(file);
    ECS::World world;
    ASSERT_TRUE(Scene::PlacePrefab(world, track, Components::Transform{}, {}).IsValid()) << Log();
    const Scene::PrefabTemplate* earlier = m_Library->FindByGuid(track);
    ASSERT_NE(earlier, nullptr);

    ChangeOnDisk(*m_Library, file, track,
                 "[prefab version=1]\n"
                 "[entity id=\"root\"]\n"
                 "Spline.pointCount = 932068\n"
                 "[entity id=\"rail\" parent=\"root\"]\n");

    EXPECT_EQ(m_Library->FindByGuid(track), earlier) << "the refused file made a new generation";
    EXPECT_EQ(m_Library->GetRetiredCount(), 0u);
    EXPECT_EQ(CountLines("Track.prefab:3: Entity 'root': Spline.pointCount is more than 932,067"), 1u) << Log();
    const std::size_t entitiesBefore = world.GetEntityCount();
    ASSERT_TRUE(Scene::SpawnPrefab(world, track, Components::Transform{}, {}).IsValid()) << Log();
    EXPECT_EQ(world.GetEntityCount(), entitiesBefore + 1) << "the spawn copied a template with the rail";
}

// Design 2.5: a child the prefab gains keeps the values of its prefab entity as a placed instance does.
// The built-in material of a primitive has no registry record, so a read of it as text logs a degraded
// reference.
TEST_F(PrefabLibraryTests, AGainedPrimitiveKeepsTheBuiltInMaterialAndLogsNoDegradedReference)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();

    std::string gained(kCratePrefab);
    gained += "[entity id=\"hinge\" parent=\"root\"]\nName.value = \"Hinge\"\nMeshRenderer.meshPrimitive = Cube\n";
    ChangeOnDisk(*m_Library, file, crate, gained);

    const ECS::EntityHandle hinge = FindChildNamed(world, root, "Hinge");
    ASSERT_TRUE(hinge.IsValid()) << "the prefab gained the hinge";
    const auto* renderer = world.GetComponent<Components::MeshRenderer>(hinge);
    ASSERT_NE(renderer, nullptr);
    EXPECT_EQ(renderer->materialAssetGuid.ToGuid(), Engine::Renderer::PrimitiveGenerator::DefaultMaterialGuid());
    EXPECT_EQ(CountLines("loading as degraded reference"), 0u) << Log();
}

// Design 2.5: an entity field of a child the prefab gains names the member of the same instance.
TEST_F(PrefabLibraryTests, AnEntityFieldOfAGainedChildNamesTheMemberOfItsInstance)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);

    std::string gained(kCratePrefab);
    gained += "[entity id=\"hinge\" parent=\"root\"]\nName.value = \"Hinge\"\nPrefabLinkProbe.Target = \"lid\"\n";
    ChangeOnDisk(*m_Library, file, crate, gained);

    const ECS::EntityHandle hinge = FindChildNamed(world, root, "Hinge");
    ASSERT_TRUE(hinge.IsValid()) << "the prefab gained the hinge";
    const auto* link = world.GetComponent<PrefabLinkProbe>(hinge);
    ASSERT_NE(link, nullptr);
    EXPECT_EQ(link->Target, lid) << "the field does not name the lid of the instance";
}

// Design 2.5: a world stays deferred when it is cleared, so a scene that loads into it during Play takes no
// change until the world resumes.
TEST_F(PrefabLibraryTests, ADeferredWorldStaysDeferredWhenItIsCleared)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    ASSERT_TRUE(Scene::PlacePrefab(world, crate, Components::Transform{}, {}).IsValid()) << Log();
    m_Library->SetPropagationDeferred(world, true);
    world.Clear();
    m_Library->CollectAtFrameBoundary();
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);

    ChangeOnDisk(*m_Library, file, crate, kCrateTopPrefab);
    EXPECT_EQ(NameOf(world, lid), "Lid") << "the cleared world took a change";

    m_Library->SetPropagationDeferred(world, false);
    EXPECT_EQ(NameOf(world, lid), "Top");
}

// An instance's material is an override only where it differs from the prefab's: none when both follow
// the model; one when the instance clears the prefab's Bark (the part then follows); one when the
// instance sets Stone on a part that follows in the prefab.
TEST_F(PrefabLibraryTests, TheMaterialOfAModelsPartIsAnOverrideOnlyWhereTheInstanceDiffers)
{
    const GUID model = GUID::Generate();
    const GUID bark = GUID::Generate();
    const GUID stone = GUID::Generate();
    const std::string prefab = "[prefab version=1]\n"
                               "[entity id=\"root\"]\n"
                               "Name.value = \"Tree\"\n"
                               "MeshRenderer.meshAsset = [guid=\"" + model.ToString() + "\"]\n"
                               "[entity id=\"bark\" parent=\"root\"]\n"
                               "Name.value = \"Bark\"\n"
                               "MeshRenderer.meshAsset = [guid=\"" + model.ToString() + "\"]\n"
                               "MeshRenderer.meshId = 1\n"
                               "MeshRenderer.material = [guid=\"" + bark.ToString() + "\"]\n";
    const GUID tree = Register(Write("Tree.prefab", prefab));
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, tree, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle barkPart = FindChild(world, root);
    ASSERT_TRUE(barkPart.IsValid());
    ASSERT_EQ(world.GetComponent<Components::MeshRenderer>(barkPart)->materialAssetGuid.ToGuid(), bark);
    EXPECT_TRUE(world.GetComponent<Components::MeshRenderer>(root)->materialAssetGuid.IsNull());

    EXPECT_TRUE(OverridesOf(world, root, root).empty()) << "a part that follows in both is no override";
    EXPECT_TRUE(OverridesOf(world, root, barkPart).empty());

    world.GetComponentForWrite<Components::MeshRenderer>(barkPart)->materialAssetGuid.Clear();
    const std::vector<Scene::PrefabOverride> cleared = OverridesOf(world, root, barkPart);
    ASSERT_EQ(cleared.size(), 1u) << "a cleared material on the instance differs from the prefab's Bark";
    EXPECT_EQ(cleared[0].Component, "MeshRenderer");
    EXPECT_EQ(cleared[0].Field, "material");

    world.GetComponentForWrite<Components::MeshRenderer>(root)->materialAssetGuid.Set(stone);
    const std::vector<Scene::PrefabOverride> own = OverridesOf(world, root, root);
    ASSERT_EQ(own.size(), 1u) << "the instance's own Stone differs from the prefab's following part";
    EXPECT_EQ(own[0].Component, "MeshRenderer");
    EXPECT_EQ(own[0].Field, "material");
}

// Measures heap allocations while describing instances 1..instanceCount-1 after instance 0 warms
// the caller's parent index, with `unrelatedParentPairs` extra parent-child pairs in the world.
std::uint64_t MeasureDescribeAllocations(const GUID& prefab, std::size_t instanceCount, std::size_t unrelatedParentPairs)
{
    ECS::World world;
    std::vector<ECS::EntityHandle> roots;
    roots.reserve(instanceCount);
    for (std::size_t instanceIndex = 0; instanceIndex < instanceCount; ++instanceIndex)
    {
        const ECS::EntityHandle root = Scene::PlacePrefab(world, prefab, Components::Transform{}, {});
        EXPECT_TRUE(root.IsValid());
        roots.push_back(root);
    }
    for (std::size_t pairIndex = 0; pairIndex < unrelatedParentPairs; ++pairIndex)
    {
        const ECS::EntityHandle parent = world.CreateEntity();
        const ECS::EntityHandle child = world.CreateEntity();
        world.AddComponentImmediate(child, Components::Parent{parent});
    }

    Components::ParentRelationIndex parentIndex;
    std::vector<Scene::PrefabInstanceEntity> described;
    EXPECT_TRUE(Scene::DescribePrefabInstance(world, roots.front(), parentIndex, described));
    EXPECT_EQ(described.size(), 3u);

    Memory::AllocationCountScope scope(Memory::CountWindow::ThisThread);
    for (std::size_t instanceIndex = 1; instanceIndex < roots.size(); ++instanceIndex)
    {
        EXPECT_TRUE(Scene::DescribePrefabInstance(world, roots[instanceIndex], parentIndex, described));
        EXPECT_EQ(described.size(), 3u);
        EXPECT_EQ(described[0].Entity, roots[instanceIndex]);
    }
    return scope.Count();
}

// Describing each instance of a world visits only its subtree after the parent index builds once:
// unrelated parented entities in the world add no allocations to describing the remaining instances.
TEST_F(PrefabLibraryTests, DescribePrefabInstanceCostDoesNotGrowWithUnrelatedParentedEntities)
{
    constexpr std::size_t kInstanceCount = 10;
    constexpr std::size_t kUnrelatedParentPairs = 400;
    const GUID crate = Register(Write("Crate.prefab", kCratePrefab));

    const std::uint64_t allocationsAlone = MeasureDescribeAllocations(crate, kInstanceCount, 0);
    const std::uint64_t allocationsWithBystanders =
        MeasureDescribeAllocations(crate, kInstanceCount, kUnrelatedParentPairs);
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    EXPECT_EQ(allocationsWithBystanders, allocationsAlone)
        << "unrelated parented entities added allocations to DescribePrefabInstance";
}

// DescribePrefabInstance sees added children, in-place Parent value writes, destroyed members,
// world switches and World::Clear with no stale parent lists.
TEST_F(PrefabLibraryTests, DescribePrefabInstanceSeesParentEditsWorldClearAndWorldSwitch)
{
    const GUID crate = Register(Write("Crate.prefab", kCratePrefab));
    ECS::World worldA;
    const ECS::EntityHandle rootA = Scene::PlacePrefab(worldA, crate, Components::Transform{}, {});
    ASSERT_TRUE(rootA.IsValid()) << Log();
    const ECS::EntityHandle lidA = FindChild(worldA, rootA);
    const ECS::EntityHandle handleA = FindChild(worldA, lidA);
    ASSERT_TRUE(handleA.IsValid());

    Components::ParentRelationIndex parentIndex;
    std::vector<Scene::PrefabInstanceEntity> described;
    ASSERT_TRUE(Scene::DescribePrefabInstance(worldA, rootA, parentIndex, described));
    ASSERT_EQ(described.size(), 3u);

    const ECS::EntityHandle outsider = worldA.CreateEntity();
    const ECS::EntityHandle added = worldA.CreateEntity();
    worldA.AddComponentImmediate(added, Components::Parent{lidA});
    ASSERT_TRUE(Scene::DescribePrefabInstance(worldA, rootA, parentIndex, described));
    ASSERT_EQ(described.size(), 4u);
    EXPECT_TRUE(FindDescribed(described, added).AddedOnInstance);

    // Reparent out and back through a Parent write grant (no structural change).
    worldA.GetComponentForWrite<Components::Parent>(added)->Entity = outsider;
    ASSERT_TRUE(Scene::DescribePrefabInstance(worldA, rootA, parentIndex, described));
    EXPECT_EQ(described.size(), 3u);

    worldA.GetComponentForWrite<Components::Parent>(added)->Entity = rootA;
    ASSERT_TRUE(Scene::DescribePrefabInstance(worldA, rootA, parentIndex, described));
    ASSERT_EQ(described.size(), 4u);
    EXPECT_TRUE(FindDescribed(described, added).AddedOnInstance);

    // Destroy a member: its parent reports RemovedChild.
    worldA.DestroyEntityImmediate(handleA);
    ASSERT_TRUE(Scene::DescribePrefabInstance(worldA, rootA, parentIndex, described));
    EXPECT_EQ(described.size(), 3u);
    EXPECT_TRUE(FindDescribed(described, lidA).HasOverrides());

    // Switch to a second world and back: each world reports its own instances.
    ECS::World worldB;
    const ECS::EntityHandle rootB = Scene::PlacePrefab(worldB, crate, Components::Transform{}, {});
    ASSERT_TRUE(rootB.IsValid()) << Log();
    const ECS::EntityHandle lidB = FindChild(worldB, rootB);
    ASSERT_TRUE(Scene::DescribePrefabInstance(worldB, rootB, parentIndex, described));
    ASSERT_EQ(described.size(), 3u);
    EXPECT_FALSE(FindDescribed(described, lidB).HasOverrides());

    ASSERT_TRUE(Scene::DescribePrefabInstance(worldA, rootA, parentIndex, described));
    ASSERT_EQ(described.size(), 3u);
    EXPECT_TRUE(FindDescribed(described, lidA).HasOverrides());

    // Clear worldA and place a new instance into the same world: no stale entries remain.
    worldA.Clear();
    const ECS::EntityHandle freshRoot = Scene::PlacePrefab(worldA, crate, Components::Transform{}, {});
    ASSERT_TRUE(freshRoot.IsValid()) << Log();
    const ECS::EntityHandle freshLid = FindChild(worldA, freshRoot);
    ASSERT_TRUE(Scene::DescribePrefabInstance(worldA, freshRoot, parentIndex, described));
    ASSERT_EQ(described.size(), 3u);
    EXPECT_EQ(described[0].Entity, freshRoot);
    EXPECT_FALSE(FindDescribed(described, freshLid).HasOverrides());
}

} // namespace

namespace ECS
{
struct RelationIndexTestAccess
{
    template <class Index>
    static std::size_t RebuildCount(const Index& index)
    {
        return index.m_RebuildCount;
    }
};
} // namespace ECS

namespace
{

// The caller's parent index rebuilds once across many instances, stays warm across non-Parent edits
// and field-only prefab propagation, and rebuilds once when a Parent link changes.
TEST_F(PrefabLibraryTests, DescribePrefabInstanceRebuildsParentIndexOncePerParentChange)
{
    constexpr std::size_t kInstanceCount = 10;
    constexpr std::size_t kUnrelatedParentPairs = 200;
    const std::filesystem::path crateFile = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(crateFile);

    ECS::World world;
    std::vector<ECS::EntityHandle> roots;
    std::vector<ECS::EntityHandle> lids;
    roots.reserve(kInstanceCount);
    lids.reserve(kInstanceCount);
    for (std::size_t instanceIndex = 0; instanceIndex < kInstanceCount; ++instanceIndex)
    {
        const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
        ASSERT_TRUE(root.IsValid()) << Log();
        const ECS::EntityHandle lid = FindChild(world, root);
        ASSERT_TRUE(lid.IsValid());
        roots.push_back(root);
        lids.push_back(lid);
    }
    for (std::size_t pairIndex = 0; pairIndex < kUnrelatedParentPairs; ++pairIndex)
    {
        const ECS::EntityHandle parent = world.CreateEntity();
        const ECS::EntityHandle child = world.CreateEntity();
        world.AddComponentImmediate(child, Components::Parent{parent});
    }

    Components::ParentRelationIndex parentIndex;
    const std::size_t beforeFirst = ECS::RelationIndexTestAccess::RebuildCount(parentIndex);
    std::vector<Scene::PrefabInstanceEntity> described;
    for (const ECS::EntityHandle root : roots)
    {
        ASSERT_TRUE(Scene::DescribePrefabInstance(world, root, parentIndex, described));
        EXPECT_EQ(described.size(), 3u);
    }
    const std::size_t afterFirstPass = ECS::RelationIndexTestAccess::RebuildCount(parentIndex);
    EXPECT_EQ(afterFirstPass - beforeFirst, 1u) << "ten instances must build the parent index once";

    // A non-Parent edit leaves the parent index warm.
    Components::Name* lidName = world.GetComponentForWrite<Components::Name>(lids.front());
    ASSERT_NE(lidName, nullptr);
    *lidName = Components::Name{};
    std::string_view("Hatch").copy(lidName->value, sizeof(lidName->value) - 1);
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, roots.front(), parentIndex, described));
    EXPECT_TRUE(FindDescribed(described, lids.front()).HasOverrides());
    EXPECT_EQ(ECS::RelationIndexTestAccess::RebuildCount(parentIndex), afterFirstPass);

    // Propagating a field change across all ten instances leaves the caller's parent index warm.
    std::string error;
    ASSERT_TRUE(Scene::WritePrefabFileText(crateFile, std::string(kCrateTopPrefab), error)) << error;
    EXPECT_EQ(NameOf(world, lids.front()), "Hatch") << "the overridden lid keeps its override";
    for (std::size_t instanceIndex = 1; instanceIndex < lids.size(); ++instanceIndex)
        EXPECT_EQ(NameOf(world, lids[instanceIndex]), "Top");
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, roots[1], parentIndex, described));
    EXPECT_FALSE(FindDescribed(described, lids[1]).HasOverrides());
    EXPECT_EQ(ECS::RelationIndexTestAccess::RebuildCount(parentIndex), afterFirstPass);

    // Reparenting an entity into an instance triggers one rebuild and shows the new child immediately.
    const ECS::EntityHandle extraParent = world.CreateEntity();
    const ECS::EntityHandle extraChild = world.CreateEntity();
    world.AddComponentImmediate(extraChild, Components::Parent{extraParent});
    world.GetComponentForWrite<Components::Parent>(extraChild)->Entity = lids.back();
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, roots.back(), parentIndex, described));
    EXPECT_EQ(described.size(), 4u);
    EXPECT_TRUE(FindDescribed(described, extraChild).AddedOnInstance);
    EXPECT_EQ(ECS::RelationIndexTestAccess::RebuildCount(parentIndex), afterFirstPass + 1u);
}

// Expects the Transform of `entity` to hold the basis `expected`, each element within `tolerance` (0: equal values).
void ExpectBasis(ECS::World& world, ECS::EntityHandle entity, const Mathematics::Matrix3x3& expected, float tolerance,
                 const char* what)
{
    const auto* transform = world.GetComponent<Components::Transform>(entity);
    ASSERT_NE(transform, nullptr) << what;
    for (int element = 0; element < 9; ++element)
        EXPECT_NEAR(transform->Basis.Data()[element], expected.Data()[element], tolerance)
            << what << ", basis element " << element;
}

// A model's mesh entity whose basis holds a shear (a parent scaled (2, 1, 1) times a child turned 45 degrees about +Z)
// keeps it in the prefab that Create Prefab writes, through a scene save and a load, and in a new placement. A root
// with a shear keeps it in the placement lines of the instance.
TEST_F(PrefabLibraryTests, AShearedBasisSurvivesCreatePrefabASceneSaveALoadAndAPlacement)
{
    const Mathematics::Matrix3x3 meshBasis = Testing::ShearedNodeBasis();
    const Mathematics::Matrix3x3 rootBasis(glm::mat3(glm::vec3(1.0f, 0.0f, 0.0f), glm::vec3(0.5f, 1.0f, 0.0f),
                                                     glm::vec3(0.0f, 0.0f, 1.0f)));
    ECS::World world;
    const ECS::EntityHandle model = CreateNamed(world, "Model", {});
    world.GetComponentForWrite<Components::Transform>(model)->Basis = rootBasis;
    const ECS::EntityHandle mesh = CreateNamed(world, "Mesh", model);
    world.GetComponentForWrite<Components::Transform>(mesh)->Basis = meshBasis;

    const std::filesystem::path assetRoot = EngineCore::GetInstance().GetResolvedAssetRoot();
    std::filesystem::create_directories(assetRoot / "Props");
    std::string error;
    const GUID prefab = Scene::CreatePrefab(world, model, assetRoot / "Props" / "Model.prefab", error).Prefab;
    ASSERT_FALSE(prefab.IsNull()) << error << "\n" << Log();
    const std::string prefabText = ReadText(assetRoot / "Props" / "Model.prefab");
    EXPECT_NE(prefabText.find("Transform.basis = "), std::string::npos) << prefabText;
    // The instance moves the sheared member: its override is a position line, and the load keeps the shear under it.
    world.GetComponentForWrite<Components::Transform>(mesh)->Position = Mathematics::WorldPosition{0.0, 2.0, 0.0};

    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    const auto writeResult = Scene::WriteSceneFile(world, assetRoot / "Yard.scene", options);
    ASSERT_TRUE(writeResult) << writeResult.Error->message;
    const std::string sceneText = ReadText(assetRoot / "Yard.scene");
    EXPECT_NE(sceneText.find("Transform.basis = "), std::string::npos) << sceneText;

    ECS::World reloaded;
    const auto readResult = Reload(reloaded, assetRoot / "Yard.scene");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle loadedModel = FindBySceneId(reloaded, "model");
    ASSERT_TRUE(loadedModel.IsValid()) << sceneText;
    ExpectBasis(reloaded, loadedModel, rootBasis, 0.0f, "the loaded root");
    ExpectBasis(reloaded, FindChildNamed(reloaded, loadedModel, "Mesh"), meshBasis, 0.0f, "the loaded mesh");

    ECS::World placedWorld;
    const ECS::EntityHandle placed = Scene::PlacePrefab(placedWorld, prefab, Components::Transform{}, {});
    ASSERT_TRUE(placed.IsValid()) << Log();
    ExpectBasis(placedWorld, FindChildNamed(placedWorld, placed, "Mesh"), meshBasis, 0.0f, "the placed mesh");
}

// A frame whose beam holds a rotation and a scale, and a frame whose beam holds a shear.
constexpr std::string_view kFramePrefab = "[prefab version=1]\n"
                                          "[entity id=\"root\"]\n"
                                          "Name.value = \"Frame\"\n"
                                          "[entity id=\"beam\" parent=\"root\"]\n"
                                          "Name.value = \"Beam\"\n"
                                          "Transform.position = (0, 1, 0)\n"
                                          "Transform.rotation = (0, 0, 0, 1)\n"
                                          "Transform.scale = (1, 2, 1)\n";
constexpr std::string_view kShearedFramePrefab =
    "[prefab version=1]\n"
    "[entity id=\"root\"]\n"
    "Name.value = \"Frame\"\n"
    "[entity id=\"beam\" parent=\"root\"]\n"
    "Name.value = \"Beam\"\n"
    "Transform.position = (0, 1, 0)\n"
    "Transform.basis = (1.4142135, 0.70710677, 0, -1.4142135, 0.70710677, 0, 0, 0, 1)\n";

// The override of `entity` on the Transform field `field`; an empty one, with the failure, when it has none.
Scene::PrefabOverride TransformOverride(ECS::World& world, ECS::EntityHandle root, ECS::EntityHandle entity,
                                        std::string_view field)
{
    for (const Scene::PrefabOverride& prefabOverride : OverridesOf(world, root, entity))
        if (prefabOverride.Kind == Scene::PrefabOverrideKind::Field && prefabOverride.Component == "Transform" &&
            prefabOverride.Field == field)
            return prefabOverride;
    ADD_FAILURE() << "the entity has no Transform." << field << " override";
    return {};
}

// The beam at the frame's position, turned 30 degrees about +Z, with the scale (1, 1, 1).
Components::Transform TurnedBeam()
{
    return Components::Transform::FromTRS(
        Mathematics::WorldPosition{0.0, 1.0, 0.0},
        Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3{0.0f, 0.0f, 1.0f}, Mathematics::ToRadians(30.0f)),
        Mathematics::Vector3{1.0f, 1.0f, 1.0f});
}

// Apply of a Transform field whose form the prefab does not hold writes the applier's whole form and removes the
// other form's lines, in both directions, so the other instances take the applier's basis.
TEST_F(PrefabLibraryTests, AnApplyOfATransformFieldAcrossTheTwoFormsWritesTheWholeForm)
{
    const std::filesystem::path file = Write("Frame.prefab", kFramePrefab);
    const GUID frame = Register(file);
    ECS::World world;
    const ECS::EntityHandle first = Scene::PlacePrefab(world, frame, Components::Transform{}, {});
    const ECS::EntityHandle second = Scene::PlacePrefab(world, frame, Components::Transform{}, {});
    ASSERT_TRUE(first.IsValid() && second.IsValid()) << Log();
    const ECS::EntityHandle firstBeam = FindChild(world, first);
    const ECS::EntityHandle secondBeam = FindChild(world, second);

    world.GetComponentForWrite<Components::Transform>(firstBeam)->Basis = Testing::ShearedNodeBasis();
    std::vector<Scene::PrefabFileEdit> edits;
    std::string error;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    ASSERT_TRUE(Scene::ApplyPrefabOverrides(
        world, std::vector<Scene::PrefabOverrideTarget>{{firstBeam, TransformOverride(world, first, firstBeam, "basis")}},
        edits, forgotten, error))
        << error;
    std::string text = ReadText(file);
    EXPECT_NE(text.find("Transform.basis = "), std::string::npos) << text;
    EXPECT_EQ(text.find("Transform.rotation"), std::string::npos) << text;
    EXPECT_EQ(text.find("Transform.scale"), std::string::npos) << text;
    ExpectBasis(world, secondBeam, Testing::ShearedNodeBasis(), 0.0f, "the other beam after the apply of the shear");

    // The prefab holds the shear now. The apply of the turned beam's rotation alone writes its rotation and its scale,
    // so neither keeps the record that a scene load gives each override line.
    *world.GetComponentForWrite<Components::Transform>(secondBeam) = TurnedBeam();
    const std::vector<Scene::PrefabOverrideTarget> turn{
        {secondBeam, TransformOverride(world, second, secondBeam, "rotation")},
        {secondBeam, TransformOverride(world, second, secondBeam, "scale")}};
    EXPECT_EQ(Scene::RecordPrefabOverrides(world, turn).size(), 2u);
    ASSERT_TRUE(
        Scene::ApplyPrefabOverrides(world, std::vector<Scene::PrefabOverrideTarget>{turn[0]}, edits, forgotten, error))
        << error;
    // The apply gives back the scale's record, which it drops beyond its target, so that an undo can restore it.
    ASSERT_EQ(forgotten.size(), 1u);
    EXPECT_EQ(forgotten[0].Entity, secondBeam);
    EXPECT_EQ(forgotten[0].Override, turn[1].Override);
    text = ReadText(file);
    EXPECT_NE(text.find("Transform.rotation = "), std::string::npos) << text;
    EXPECT_NE(text.find("Transform.scale = "), std::string::npos) << text;
    EXPECT_EQ(text.find("Transform.basis"), std::string::npos) << text;
    ExpectBasis(world, firstBeam, TurnedBeam().Basis, 1e-6f, "the other beam after the apply of the turn");
    EXPECT_TRUE(OverridesOf(world, second, secondBeam).empty());
}

// Revert of a Transform field whose form the prefab does not hold gives the entity the prefab's whole form, in both
// directions.
TEST_F(PrefabLibraryTests, ARevertOfATransformFieldAcrossTheTwoFormsTakesThePrefabsWholeForm)
{
    const GUID frame = Register(Write("Frame.prefab", kFramePrefab));
    const GUID shearedFrame = Register(Write("ShearedFrame.prefab", kShearedFramePrefab));
    ECS::World world;
    const ECS::EntityHandle plain = Scene::PlacePrefab(world, frame, Components::Transform{}, {});
    const ECS::EntityHandle sheared = Scene::PlacePrefab(world, shearedFrame, Components::Transform{}, {});
    ASSERT_TRUE(plain.IsValid() && sheared.IsValid()) << Log();
    const ECS::EntityHandle plainBeam = FindChild(world, plain);
    const ECS::EntityHandle shearedBeam = FindChild(world, sheared);
    const Mathematics::Matrix3x3 plainBasis = world.GetComponent<Components::Transform>(plainBeam)->Basis;
    const Mathematics::Matrix3x3 shearedBasis = world.GetComponent<Components::Transform>(shearedBeam)->Basis;

    world.GetComponentForWrite<Components::Transform>(plainBeam)->Basis = Testing::ShearedNodeBasis();
    std::string error;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    ASSERT_TRUE(Scene::RevertPrefabOverride(world, plainBeam, TransformOverride(world, plain, plainBeam, "basis"),
                                            forgotten, error))
        << error;
    ExpectBasis(world, plainBeam, plainBasis, 1e-6f, "the beam after the revert of its shear");
    EXPECT_TRUE(OverridesOf(world, plain, plainBeam).empty());

    // The revert of the turn drops the records of its rotation and its scale.
    *world.GetComponentForWrite<Components::Transform>(shearedBeam) = TurnedBeam();
    const std::vector<Scene::PrefabOverrideTarget> turn{
        {shearedBeam, TransformOverride(world, sheared, shearedBeam, "rotation")},
        {shearedBeam, TransformOverride(world, sheared, shearedBeam, "scale")}};
    EXPECT_EQ(Scene::RecordPrefabOverrides(world, turn).size(), 2u);
    ASSERT_TRUE(Scene::RevertPrefabOverride(world, shearedBeam, turn[0].Override, forgotten, error)) << error;
    ExpectBasis(world, shearedBeam, shearedBasis, 0.0f, "the beam after the revert of its turn");
    EXPECT_TRUE(OverridesOf(world, sheared, shearedBeam).empty());
    EXPECT_TRUE(Scene::ForgetPrefabOverrides(world, turn).empty()) << "a record of the turn is left";
    // The revert gives back the scale's record, which it drops beyond its target; recorded again, it is an override.
    ASSERT_EQ(forgotten.size(), 1u);
    EXPECT_EQ(forgotten[0].Override, turn[1].Override);
    EXPECT_EQ(Scene::RecordPrefabOverrides(world, forgotten).size(), 1u);
    EXPECT_EQ(Scene::ForgetPrefabOverrides(world, std::span(turn).last(1)).size(), 1u);
}

// A rack whose frame, an instance of the sheared frame, gives the beam a rotation and a scale.
constexpr std::string_view kRackPrefab = "[prefab version=1]\n"
                                         "[resource id=\"frame\" path=\"ShearedFrame.prefab\"]\n"
                                         "[entity id=\"root\"]\n"
                                         "Name.value = \"Rack\"\n"
                                         "[prefab id=\"frame\" source=\"frame\" parent=\"root\"]\n"
                                         "beam/Transform.rotation = (0, 0, 0, 1)\n"
                                         "beam/Transform.scale = (1, 2, 1)\n";

// Apply writes into the file that authors the entity, and that file's form decides the lines: a beam that an outer
// prefab turns, whose own file holds a shear, gets its whole form there in place of the shear.
TEST_F(PrefabLibraryTests, AnApplyIntoTheFileOfANestedMemberWritesThatFilesFormWhole)
{
    const std::filesystem::path shearedFile = Write("ShearedFrame.prefab", kShearedFramePrefab);
    Register(shearedFile);
    const GUID rack = Register(Write("Rack.prefab", kRackPrefab));
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, rack, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle beam = FindChild(world, FindChildNamed(world, root, "Frame"));
    ASSERT_TRUE(beam.IsValid());

    *world.GetComponentForWrite<Components::Transform>(beam) = TurnedBeam();
    std::vector<Scene::PrefabFileEdit> edits;
    std::string error;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    ASSERT_TRUE(Scene::ApplyPrefabOverrides(
        world, std::vector<Scene::PrefabOverrideTarget>{{beam, TransformOverride(world, root, beam, "rotation")}}, edits,
        forgotten, error))
        << error;
    const std::string text = ReadText(shearedFile);
    EXPECT_NE(text.find("Transform.rotation = "), std::string::npos) << text;
    EXPECT_NE(text.find("Transform.scale = "), std::string::npos) << text;
    EXPECT_EQ(text.find("Transform.basis"), std::string::npos) << text;
}

// An instance with its own override of the basis keeps it when the apply of another instance changes the prefab's
// form, in both directions: its basis keeps its bits, and its override keeps the record that a scene load gives it.
TEST_F(PrefabLibraryTests, AnApplyAcrossTheTwoFormsKeepsTheOverrideOfAnotherInstance)
{
    const GUID frame = Register(Write("Frame.prefab", kFramePrefab));
    const GUID shearedFrame = Register(Write("ShearedFrame.prefab", kShearedFramePrefab));
    ECS::World world;
    const ECS::EntityHandle applier = Scene::PlacePrefab(world, frame, Components::Transform{}, {});
    const ECS::EntityHandle keeper = Scene::PlacePrefab(world, frame, Components::Transform{}, {});
    const ECS::EntityHandle shearedApplier = Scene::PlacePrefab(world, shearedFrame, Components::Transform{}, {});
    const ECS::EntityHandle shearedKeeper = Scene::PlacePrefab(world, shearedFrame, Components::Transform{}, {});
    ASSERT_TRUE(applier.IsValid() && keeper.IsValid() && shearedApplier.IsValid() && shearedKeeper.IsValid()) << Log();
    const ECS::EntityHandle applierBeam = FindChild(world, applier);
    const ECS::EntityHandle keeperBeam = FindChild(world, keeper);
    const ECS::EntityHandle shearedApplierBeam = FindChild(world, shearedApplier);
    const ECS::EntityHandle shearedKeeperBeam = FindChild(world, shearedKeeper);

    // The keeper turns its beam, and the other instance applies a shear.
    *world.GetComponentForWrite<Components::Transform>(keeperBeam) = Components::Transform::FromTRS(
        Mathematics::WorldPosition{0.0, 1.0, 0.0},
        Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3{0.0f, 0.0f, 1.0f}, Mathematics::ToRadians(30.0f)),
        Mathematics::Vector3{1.0f, 2.0f, 1.0f});
    const Mathematics::Matrix3x3 turnedBasis = world.GetComponent<Components::Transform>(keeperBeam)->Basis;
    const std::vector<Scene::PrefabOverrideTarget> keptTurn{
        {keeperBeam, TransformOverride(world, keeper, keeperBeam, "rotation")}};
    EXPECT_EQ(Scene::RecordPrefabOverrides(world, keptTurn).size(), 1u);
    world.GetComponentForWrite<Components::Transform>(applierBeam)->Basis = Testing::ShearedNodeBasis();
    std::vector<Scene::PrefabFileEdit> edits;
    std::string error;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    ASSERT_TRUE(Scene::ApplyPrefabOverrides(
        world,
        std::vector<Scene::PrefabOverrideTarget>{{applierBeam, TransformOverride(world, applier, applierBeam, "basis")}},
        edits, forgotten, error))
        << error;
    ExpectBasis(world, keeperBeam, turnedBasis, 0.0f, "the turned beam after the apply of a shear");
    EXPECT_EQ(Scene::ForgetPrefabOverrides(world, keptTurn).size(), 1u) << "the turned beam lost its record";

    // The keeper of the sheared frame holds a shear of its own, and the other instance applies a turn.
    const Mathematics::Matrix3x3 ownShear(
        glm::mat3(glm::vec3(1.0f, 0.0f, 0.0f), glm::vec3(0.5f, 1.0f, 0.0f), glm::vec3(0.0f, 0.0f, 1.0f)));
    world.GetComponentForWrite<Components::Transform>(shearedKeeperBeam)->Basis = ownShear;
    const std::vector<Scene::PrefabOverrideTarget> keptShear{
        {shearedKeeperBeam, TransformOverride(world, shearedKeeper, shearedKeeperBeam, "basis")}};
    EXPECT_EQ(Scene::RecordPrefabOverrides(world, keptShear).size(), 1u);
    *world.GetComponentForWrite<Components::Transform>(shearedApplierBeam) = TurnedBeam();
    ASSERT_TRUE(Scene::ApplyPrefabOverrides(
        world,
        std::vector<Scene::PrefabOverrideTarget>{
            {shearedApplierBeam, TransformOverride(world, shearedApplier, shearedApplierBeam, "rotation")}},
        edits, forgotten, error))
        << error;
    ExpectBasis(world, shearedKeeperBeam, ownShear, 0.0f, "the sheared beam after the apply of a turn");
    EXPECT_EQ(Scene::ForgetPrefabOverrides(world, keptShear).size(), 1u) << "the sheared beam lost its record";
}

// The count of `targets` that have a record; the records stay as they are.
std::size_t CountRecords(ECS::World& world, std::span<const Scene::PrefabOverrideTarget> targets)
{
    const std::vector<Scene::PrefabOverrideTarget> held = Scene::ForgetPrefabOverrides(world, targets);
    Scene::RecordPrefabOverrides(world, held);
    return held.size();
}

// An instance that keeps its own form across a change of the prefab's form gives no record to a field equal to the
// prefab, also after the old text comes back as an Undo writes it, so it takes a later change of that field.
TEST_F(PrefabLibraryTests, AChangeAcrossTheTwoFormsRecordsNoFieldOfAnotherInstanceThatEqualsThePrefab)
{
    const std::filesystem::path file = Write("Frame.prefab", kFramePrefab);
    const GUID frame = Register(file);
    ECS::World world;
    const ECS::EntityHandle applier = Scene::PlacePrefab(world, frame, Components::Transform{}, {});
    const ECS::EntityHandle keeper = Scene::PlacePrefab(world, frame, Components::Transform{}, {});
    ASSERT_TRUE(applier.IsValid() && keeper.IsValid()) << Log();
    const ECS::EntityHandle applierBeam = FindChild(world, applier);
    const ECS::EntityHandle keeperBeam = FindChild(world, keeper);

    // The keeper turns its beam and keeps the prefab's scale (1, 2, 1).
    *world.GetComponentForWrite<Components::Transform>(keeperBeam) = Components::Transform::FromTRS(
        Mathematics::WorldPosition{0.0, 1.0, 0.0},
        Mathematics::Quaternion::FromAxisAngle(Mathematics::Vector3{0.0f, 0.0f, 1.0f}, Mathematics::ToRadians(30.0f)),
        Mathematics::Vector3{1.0f, 2.0f, 1.0f});
    const std::vector<Scene::PrefabOverrideTarget> keptTurn{
        {keeperBeam, TransformOverride(world, keeper, keeperBeam, "rotation")}};
    EXPECT_EQ(Scene::RecordPrefabOverrides(world, keptTurn).size(), 1u);
    const std::vector<Scene::PrefabOverrideTarget> keeperScale{
        {keeperBeam, {Scene::PrefabOverrideKind::Field, "Transform", "scale"}}};
    EXPECT_EQ(CountRecords(world, keeperScale), 0u) << "before the apply";

    world.GetComponentForWrite<Components::Transform>(applierBeam)->Basis = Testing::ShearedNodeBasis();
    std::vector<Scene::PrefabFileEdit> edits;
    std::string error;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    ASSERT_TRUE(Scene::ApplyPrefabOverrides(
        world,
        std::vector<Scene::PrefabOverrideTarget>{{applierBeam, TransformOverride(world, applier, applierBeam, "basis")}},
        edits, forgotten, error))
        << error;
    EXPECT_EQ(CountRecords(world, keeperScale), 0u) << "after the apply of a shear";
    ASSERT_TRUE(Scene::WritePrefabFileText(file, edits.at(0).Before, error)) << error;
    EXPECT_EQ(CountRecords(world, keeperScale), 0u) << "after the old text comes back";

    std::string scaled(kFramePrefab);
    scaled.replace(scaled.find("(1, 2, 1)"), 9, "(1, 3, 1)");
    ASSERT_TRUE(Scene::WritePrefabFileText(file, scaled, error)) << error;
    EXPECT_NEAR(world.GetComponent<Components::Transform>(keeperBeam)->GetScale().y, 3.0f, 1e-5f)
        << "the keeper takes a later change of the prefab's scale";
}

// An instance that holds its own shear keeps it when another instance applies a change within the prefab's form.
TEST_F(PrefabLibraryTests, APrefabChangeWithinOneFormKeepsTheShearOfAnotherInstance)
{
    const GUID frame = Register(Write("Frame.prefab", kFramePrefab));
    ECS::World world;
    const ECS::EntityHandle applier = Scene::PlacePrefab(world, frame, Components::Transform{}, {});
    const ECS::EntityHandle keeper = Scene::PlacePrefab(world, frame, Components::Transform{}, {});
    ASSERT_TRUE(applier.IsValid() && keeper.IsValid()) << Log();
    const ECS::EntityHandle applierBeam = FindChild(world, applier);
    const ECS::EntityHandle keeperBeam = FindChild(world, keeper);
    world.GetComponentForWrite<Components::Transform>(keeperBeam)->Basis = Testing::ShearedNodeBasis();
    *world.GetComponentForWrite<Components::Transform>(applierBeam) = TurnedBeam();

    std::vector<Scene::PrefabFileEdit> edits;
    std::string error;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    ASSERT_TRUE(Scene::ApplyPrefabOverrides(
        world,
        std::vector<Scene::PrefabOverrideTarget>{{applierBeam, TransformOverride(world, applier, applierBeam, "rotation")}},
        edits, forgotten, error))
        << error;
    const std::string text = ReadText(edits.at(0).File);
    EXPECT_NE(text.find("Transform.rotation = "), std::string::npos) << text;
    EXPECT_EQ(text.find("Transform.basis"), std::string::npos) << text;
    ExpectBasis(world, keeperBeam, Testing::ShearedNodeBasis(), 0.0f, "the sheared beam after an apply within one form");
}


// Names Name.value and Transform.position of each DrivenFieldProbe's target that has them.
void ListDrivenFieldProbes(ECS::World& world, std::vector<Scene::DrivenField>& out)
{
    world.Query<ECS::Read<DrivenFieldProbe>>().Each(
        [&world, &out](ECS::EntityHandle driver, const DrivenFieldProbe& probe)
        {
            if (world.HasComponent<Components::Name>(probe.Target))
                out.push_back({probe.Target, ECS::GetComponentTypeId<Components::Name>(), "value", driver});
            if (world.HasComponent<Components::Transform>(probe.Target))
                out.push_back({probe.Target, ECS::GetComponentTypeId<Components::Transform>(), "position", driver});
        });
}

// The lister of DrivenFieldProbe, registered as a game module's for one test.
class DrivenFieldProbeLister
{
  public:
    DrivenFieldProbeLister()
    {
        ECS::SetActiveRegistrationModule(kModule, 1);
        Scene::RegisterDrivenFieldLister(ECS::GetComponentTypeId<DrivenFieldProbe>(), &ListDrivenFieldProbes);
        ECS::ClearActiveRegistrationModule();
    }
    ~DrivenFieldProbeLister() { Scene::PurgeModuleDrivenFieldListers(kModule, 1); }
    DrivenFieldProbeLister(const DrivenFieldProbeLister&) = delete;
    DrivenFieldProbeLister& operator=(const DrivenFieldProbeLister&) = delete;

  private:
    static constexpr std::string_view kModule = "PrefabDrivenFieldTests";
};

// An entity at the scene's root that drives the fields of `target`.
ECS::EntityHandle AddDriverOf(ECS::World& world, ECS::EntityHandle target)
{
    const ECS::EntityHandle driver = world.CreateEntity();
    world.AddComponentImmediate(driver, DrivenFieldProbe{target});
    return driver;
}

// The entity of `prefab` at `address` in the prefab library's world.
ECS::EntityHandle TemplateEntity(const Scene::PrefabTemplate& prefab, std::string_view address)
{
    const auto at = std::find(prefab.Addresses.begin(), prefab.Addresses.end(), address);
    return at == prefab.Addresses.end() ? ECS::EntityHandle{}
                                        : prefab.Entities[static_cast<std::size_t>(at - prefab.Addresses.begin())];
}

// Design driven fields 3c: a member's field that a driver sets is no override, so the [prefab] section of a save
// holds no line of it.
TEST_F(PrefabLibraryTests, ASaveWritesNoOverrideOfAMemberFieldThatADriverSets)
{
    const DrivenFieldProbeLister lister;
    const GUID crate = Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    Rename(world, lid, "Top");
    AddDriverOf(world, lid);

    const std::string text = SaveLowered(world, "Driven.scene");
    EXPECT_NE(text.find("[prefab id="), std::string::npos) << text;
    EXPECT_EQ(text.find("name.value = \"top\""), std::string::npos) << text;
}

// Design driven fields 3c: the description of an instance, which the Inspector's override marks read, lists no
// field that a driver sets.
TEST_F(PrefabLibraryTests, TheDescriptionOfAnInstanceListsNoOverrideOfAFieldThatADriverSets)
{
    const DrivenFieldProbeLister lister;
    const GUID crate = Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    Rename(world, lid, "Top");
    AddDriverOf(world, lid);

    EXPECT_TRUE(OverridesOf(world, root, lid).empty());
}

// Design driven fields 3c: a change of the prefab gives a member's field that a driver sets the prefab's new value
// and no record, so the field is no override when the drive ends.
TEST_F(PrefabLibraryTests, APrefabChangeGivesAFieldThatADriverSetsTheNewValueAndNoRecord)
{
    const DrivenFieldProbeLister lister;
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    Rename(world, lid, "Mine");
    const ECS::EntityHandle driver = AddDriverOf(world, lid);

    ChangeOnDisk(*m_Library, file, crate, kCrateTopPrefab);
    EXPECT_EQ(NameOf(world, lid), "Top");
    world.DestroyEntityImmediate(driver);
    EXPECT_TRUE(OverridesOf(world, root, lid).empty()) << "the change recorded the driven name as an override";
}

// Design driven fields 3c: Apply of a component added on an instance writes the component into the prefab without
// the line of a field that a driver sets.
TEST_F(PrefabLibraryTests, AnApplyOfAnAddedComponentWritesNoLineOfAFieldThatADriverSets)
{
    const DrivenFieldProbeLister lister;
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle handle = FindChild(world, FindChild(world, root));
    world.AddComponentImmediate(handle, Components::Transform::FromTRS(Mathematics::WorldPosition{5.0, 6.0, 7.0},
                                                                       Quaternion::Identity(), Vector3(1.0f, 1.0f, 1.0f)));
    AddDriverOf(world, handle);
    const std::vector<Scene::PrefabOverride> overrides = OverridesOf(world, root, handle);
    ASSERT_EQ(overrides.size(), 1u);
    ASSERT_EQ(overrides[0].Kind, Scene::PrefabOverrideKind::AddedComponent);

    std::vector<Scene::PrefabFileEdit> edits;
    std::string error;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    ASSERT_TRUE(Scene::ApplyPrefabOverrides(world, std::vector<Scene::PrefabOverrideTarget>{{handle, overrides[0]}},
                                            edits, forgotten, error))
        << error;
    const std::string text = ReadText(file);
    EXPECT_NE(text.find("Transform.scale"), std::string::npos) << text;
    EXPECT_EQ(text.find("(5, 6, 7)"), std::string::npos) << text;
}

// Design driven fields M2: when a member adds a component, the save reads the lines of the member two times, to
// compare it with the prefab and to write the added component. The result of the save names each driven line once.
TEST_F(PrefabLibraryTests, TheResultOfASaveNamesADrivenLineOfAMemberThatAddsAComponentOnce)
{
    const DrivenFieldProbeLister lister;
    const GUID crate = Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle handle = FindChild(world, FindChild(world, root));
    world.AddComponentImmediate(handle, Components::Transform{});
    AddDriverOf(world, handle);
    ASSERT_EQ(OverridesOf(world, root, handle).size(), 1u);

    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    const Scene::SceneIOResult written =
        Scene::WriteSceneFile(world, EngineCore::GetInstance().GetResolvedAssetRoot() / "Added.scene", options);
    ASSERT_TRUE(written) << written.Error->message;
    std::vector<std::string> keys;
    for (const Scene::DrivenLineLeftOut& line : written.LinesLeftOut)
    {
        EXPECT_EQ(line.Entity, handle);
        keys.push_back(line.Key);
    }
    std::sort(keys.begin(), keys.end());
    EXPECT_EQ(keys, (std::vector<std::string>{"Name.value", "Transform.position"}));
}

// Design driven fields 3c: Create Prefab writes the subtree from a scratch world, where a driver in the subtree
// drives its target, so the file holds no line of the field. A target whose driver is outside the subtree writes its
// lines as authored.
TEST_F(PrefabLibraryTests, CreatePrefabWritesNoLineOfAFieldThatADriverInTheSubtreeSets)
{
    const DrivenFieldProbeLister lister;
    const std::filesystem::path props = EngineCore::GetInstance().GetResolvedAssetRoot() / "Props";
    std::filesystem::create_directories(props);
    ECS::World world;
    const ECS::EntityHandle crate = CreateNamed(world, "Crate", {});
    const ECS::EntityHandle lid = CreateNamed(world, "Lid", crate);
    world.GetComponentForWrite<Components::Transform>(lid)->Position = Mathematics::WorldPosition{0.0, 4.0, 0.0};
    const ECS::EntityHandle driver = CreateNamed(world, "Driver", crate);
    world.AddComponentImmediate(driver, DrivenFieldProbe{lid});
    const ECS::EntityHandle barrel = CreateNamed(world, "Barrel", {});
    const ECS::EntityHandle hoop = CreateNamed(world, "Hoop", barrel);
    world.GetComponentForWrite<Components::Transform>(hoop)->Position = Mathematics::WorldPosition{0.0, 4.0, 0.0};
    AddDriverOf(world, hoop);

    std::string error;
    ASSERT_FALSE(Scene::CreatePrefab(world, crate, props / "Crate.prefab", error).Prefab.IsNull()) << error;
    const std::string crateText = ReadText(props / "Crate.prefab");
    EXPECT_EQ(crateText.find("\"Lid\""), std::string::npos) << crateText;
    EXPECT_EQ(crateText.find("(0, 4, 0)"), std::string::npos) << crateText;
    EXPECT_NE(crateText.find("\"Driver\""), std::string::npos) << crateText;

    ASSERT_FALSE(Scene::CreatePrefab(world, barrel, props / "Barrel.prefab", error).Prefab.IsNull()) << error;
    const std::string barrelText = ReadText(props / "Barrel.prefab");
    EXPECT_NE(barrelText.find("\"Hoop\""), std::string::npos) << barrelText;
    EXPECT_NE(barrelText.find("(0, 4, 0)"), std::string::npos) << barrelText;
}

// Design driven fields 3c: the list of a world holds its world's id, so a driver in the scene takes no line from the
// prefab's entity that has the same handle in the library's world. The instance then writes no false override.
TEST_F(PrefabLibraryTests, ADriverInTheSceneTakesNoLineOfThePrefabEntityWithTheSameHandle)
{
    const DrivenFieldProbeLister lister;
    const GUID crate = Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    ASSERT_TRUE(Scene::PlacePrefab(world, crate, Components::Transform{}, {}).IsValid()) << Log();
    const Scene::PrefabTemplate* prefab = m_Library->FindByGuid(crate);
    ASSERT_NE(prefab, nullptr);
    const ECS::EntityHandle templateLid = TemplateEntity(*prefab, "lid");
    ASSERT_TRUE(templateLid.IsValid());

    ECS::World scene;
    ECS::EntityHandle twin = scene.CreateEntity();
    while (twin.Index < templateLid.Index)
        twin = scene.CreateEntity();
    ASSERT_EQ(twin, templateLid) << "the scene has no entity with the handle of the prefab's lid";
    scene.AddComponentImmediate(twin, Components::Name{});
    AddDriverOf(scene, twin);
    const ECS::EntityHandle root = Scene::PlacePrefab(scene, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    ASSERT_NE(FindChild(scene, root), twin);

    const std::string text = SaveLowered(scene, "Twin.scene");
    EXPECT_EQ(text.find("lid/name.value"), std::string::npos) << text;
    EXPECT_TRUE(OverridesOf(scene, root, FindChild(scene, root)).empty());
}

} // namespace
} // namespace GameEngine
