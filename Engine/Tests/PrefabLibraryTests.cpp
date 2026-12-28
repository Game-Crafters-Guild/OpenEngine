// The engine's prefab library: what makes a prefab resident, the spawn of one that is not, the
// generations of a rebuild and the cleanup of a failed build. Each test boots a headless engine,
// whose library the scene loads and the spawns use.

#include "EngineLogCapture.h"

#include "Assets/AssetManager.h"
#include "Assets/AssetRegistry.h"
#include "Components/AssetRef.h"
#include "Components/Audio/AudioListener.h"
#include "Components/Hierarchy.h"
#include "Components/HierarchyQueries.h"
#include "Components/Markup/Markup.h"
#include "Components/Name.h"
#include "Components/PrefabInstance.h"
#include "Components/Rendering/Light.h"
#include "Components/Rendering/MeshRenderer.h"
#include "Components/Rendering/Particles.h"
#include "Components/Rendering/Skybox.h"
#include "Components/Rendering/SkyEnvironment.h"
#include "Components/RuntimeOnlyEntity.h"
#include "Components/SceneEntityTag.h"
#include "Components/SceneLostPrefab.h"
#include "Components/Spline/SplineNetworkOverrides.h"
#include "Components/Spline/SplinePaving.h"
#include "Components/Transform.h"
#include "Core/Application.h"
#include "Core/Engine.h"
#include "ECS/ClonePlan.h"
#include "ECS/Component/ComponentFactory.h"
#include "ECS/Component/ComponentFieldRegistry.h"
#include "ECS/Component/ComponentLayoutReloadMigrator.h"
#include "ECS/Component/ComponentRegistry.h"
#include "ECS/Component/ComponentTypeName.h"
#include "ECS/Component/StoredComponentBytes.h"
#include "ECS/ECSTemplates.h"
#include "ECS/EntityRemap.h"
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
#include "PhysicsECS/Components/PhysicsBody.h"
#include "Scene/AssetManagerSceneResolver.h"
#include "Scene/ComponentLayoutMigration.h"
#include "Scene/DrivenFieldListerLedger.h"
#include "Scene/DrivenFields.h"
#include "Scene/EntityCopy.h"
#include "Scene/KeptComponentResolver.h"
#include "Scene/PrefabAuthoring.h"
#include "Scene/PrefabLibrary.h"
#include "Scene/PrefabSpawn.h"
#include "Scene/ReflectionSceneSchema.h"
#include "Scene/SceneDoc.h"
#include "Scene/SceneIO.h"
#include "Scene/SceneSchemaRegistry.h"
#include "Scene/WorldSnapshot.h"
#include "Scripting/ScriptsConfig.h"
#include "Types/FunctionRef.h"
#include "Types/StringUtils.h"
#include "SceneProbeRegistration.h"
#include "ScopedFileSizeLimit.h"
#include "ScopedGameModule.h"
#include "ShearedNodeBasis.h"
#include "TestTempDir.h"
#include "WatchedFileEvents.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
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

// A component that saves through its reflection alone, as one of a game does. No save writes `Seen`.
struct PrefabReflectedLinkProbe
{
    GameEngine::ECS::EntityHandle Target;
    GameEngine::ECS::EntityHandle Seen;
    char Note[32] = {};
};
GE_REFLECT(PrefabReflectedLinkProbe, Target, Seen, Note);

// A component with an entity field and no reflection, which a hand-written test schema saves.
struct PrefabHandWrittenLinkProbe
{
    GameEngine::ECS::EntityHandle Target;
};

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

struct LateLanternProbe
{
    std::int32_t Value = 0;
};
GE_REFLECT(LateLanternProbe, Value);

struct LateBeaconProbe
{
    std::int32_t Value = 0;
    std::int32_t Range = 5;
};
GE_REFLECT(LateBeaconProbe, Value, Range);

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

struct LateSubsceneLinkProbe
{
    GameEngine::ECS::EntityHandle Target;
};
GE_REFLECT(LateSubsceneLinkProbe, Target);

struct LateTwoLinksProbe
{
    GameEngine::ECS::EntityHandle Own;
    GameEngine::ECS::EntityHandle Other;
};
GE_REFLECT(LateTwoLinksProbe, Own, Other);

struct LateSameIdProbe
{
    GameEngine::ECS::EntityHandle Own;
    GameEngine::ECS::EntityHandle Other;
};
GE_REFLECT(LateSameIdProbe, Own, Other);

struct LateLinkListProbe
{
    GameEngine::ECS::EntityHandle Own[2];
    GameEngine::ECS::EntityHandle Other[2];
};
GE_REFLECT(LateLinkListProbe, Own, Other);

struct LateAbsentLinkProbe
{
    GameEngine::ECS::EntityHandle Target;
};
GE_REFLECT(LateAbsentLinkProbe, Target);

struct LateInstanceLinkProbe
{
    std::int32_t Speed = 0;
    GameEngine::ECS::EntityHandle Target;
};
GE_REFLECT(LateInstanceLinkProbe, Speed, Target);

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

struct LateRemovedLinkProbe
{
    GameEngine::ECS::EntityHandle Target;
    std::int32_t Speed = 0;
};
GE_REFLECT(LateRemovedLinkProbe, Target, Speed);

struct LateDestroyedLinkProbe
{
    GameEngine::ECS::EntityHandle Target;
};
GE_REFLECT(LateDestroyedLinkProbe, Target);

struct LateMissingLinkProbe
{
    GameEngine::ECS::EntityHandle Own;
    GameEngine::ECS::EntityHandle Other;
};
GE_REFLECT(LateMissingLinkProbe, Own, Other);

struct LateUnknownLinkProbe
{
    GameEngine::ECS::EntityHandle Own;
    GameEngine::ECS::EntityHandle Other;
};
GE_REFLECT(LateUnknownLinkProbe, Own, Other);

struct LatePostProbe
{
    GameEngine::Components::PrefabRef Guard;
};
GE_REFLECT(LatePostProbe, Guard);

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

void RegisterReflectedLinkProbe()
{
    const auto type = ECS::GetComponentTypeId<PrefabReflectedLinkProbe>();
    ECS::ComponentFieldRegistry::Register(type, ECS::Reflection<PrefabReflectedLinkProbe>::Fields,
                                          ECS::ComponentTypeName<PrefabReflectedLinkProbe>());
    ECS::ComponentFieldRegistry::SetFieldFlags(type, "Seen", ECS::FieldFlags::Transient);
    const PrefabReflectedLinkProbe defaults{};
    ECS::ComponentFactory::RegisterDefaultBytes(type, &defaults, sizeof(defaults), true);
    ECS::World registration;
    registration.AddComponentImmediate(registration.CreateEntity(), defaults);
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
        RegisterReflectedLinkProbe();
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
    RegisterModuleLayout(type, name, table);
    Scene::SceneSchemaRegistry::Register(std::make_unique<Scene::ReflectionSceneSchema>(type, name));
    ECS::ClearActiveRegistrationModule();
    return type;
}

// Drops what RegisterComponentOf registered for the module `moduleId`, as the engine does when a load is refused.
void PurgeModuleRegistrations(std::string_view moduleId)
{
    ECS::ComponentRegistry::PurgeModuleComponents(moduleId, 1);
    ECS::ComponentFieldRegistry::PurgeModuleFieldTables(moduleId, 1);
    Scene::SceneSchemaRegistry::PurgeModuleSchemas(moduleId, 1);
}

// Registers a component of a native game module with 32-bit integer fields named `fields`.
ECS::ComponentTypeId RegisterModuleComponent(const std::string& name, std::initializer_list<std::string_view> fields)
{
    return RegisterComponentOf("SwapGame", name, Int32Fields(fields));
}

// Gives `type` the fields `table` and migrates the placed components of every world to them, as a reload of a C#
// assembly does: the type keeps its handler, which has the old size until the migration.
void MigrateModuleLayout(ECS::World& world, ECS::ComponentTypeId type, const std::string& name,
                         std::span<const ECS::FieldInfo> table)
{
    ECS::ComponentLayoutReloadMigrator migrator;
    migrator.SnapshotLayouts();
    RegisterModuleLayout(type, name, table);
    (void)migrator.MigrateChangedLayouts(world, &Scene::MigrateLayoutKeepingValues);
}

// A module reload that gives `type` the fields `table`, as the editor runs it: the placed components
// migrate to the new layout, and then the kept scene lines apply.
void ReloadModuleLayout(ECS::World& world, ECS::ComponentTypeId type, const std::string& name,
                        std::span<const ECS::FieldInfo> table)
{
    MigrateModuleLayout(world, type, name, table);
    (void)Scene::ResolveKeptComponents(world);
}

// A module reload that gives `type` 32-bit integer fields named `fields`.
void ReloadModuleComponent(ECS::World& world, ECS::ComponentTypeId type, const std::string& name,
                           std::initializer_list<std::string_view> fields)
{
    ReloadModuleLayout(world, type, name, Int32Fields(fields));
}

// The components of one version of a game module: each has a name and the fields that a load registers.
using ModuleVersion = std::vector<std::pair<std::string, std::vector<ECS::FieldInfo>>>;
constexpr std::string_view kVersionedModule = "VersionedGame";

void RegisterVersion(const ModuleVersion& version)
{
    for (const auto& [name, table] : version)
        (void)RegisterComponentOf(kVersionedModule, name, table);
}

// A reload of a C++ game module, as the editor runs it: the registrations of the module that leaves go, `version`
// registers with handlers of the new size, the placed components migrate, and then the kept scene lines apply.
void ReloadVersion(ECS::World& world, const ModuleVersion& version)
{
    ECS::ComponentLayoutReloadMigrator migrator;
    migrator.SnapshotLayouts();
    PurgeModuleRegistrations(kVersionedModule);
    RegisterVersion(version);
    (void)migrator.MigrateChangedLayouts(world, &Scene::MigrateLayoutKeepingValues);
    (void)Scene::ResolveKeptComponents(world);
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
    world.Query<ECS::Read<Components::SceneEntityTag>>().IncludeDisabled().Each(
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

    // Adds a scene file with `text` to the entities of `world`.
    Scene::SceneInstantiateResult AddScene(ECS::World& world, const std::string& file, std::string_view text)
    {
        return Scene::ReadSceneInto(world, Write(file, text),
                                    {.AssetResolver = &*m_Resolver, .AssetRootOverride = m_Resolver->GetAssetRoot()},
                                    {.ClearWorldFirst = false});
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
        // The load starts with these queries. The first query of a world asks for a block that can have the size of a
        // slot block, and a load takes only the refusal of an entity as an error.
        (void)Components::HighestHierarchyOrder(world);
        (void)Components::EntitiesWithNoPlace(world);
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

    // Each entity of the instances in `world`, as the Inspector names it: a part of the prefab or an object of the
    // scene.
    static std::vector<std::string> NamedParts(ECS::World& world)
    {
        std::vector<ECS::EntityHandle> roots;
        world.Query<ECS::Read<Components::PrefabInstance>>().Each(
            [&roots](ECS::EntityHandle root, const Components::PrefabInstance&) { roots.push_back(root); });
        std::vector<std::string> named;
        for (const ECS::EntityHandle root : roots)
        {
            Components::ParentRelationIndex parentIndex;
            std::vector<Scene::PrefabInstanceEntity> described;
            if (!Scene::DescribePrefabInstance(world, root, parentIndex, described))
                continue; // an instance inside another one, which describes its entities
            for (const Scene::PrefabInstanceEntity& entry : described)
                named.push_back(std::format("{} is {}", world.GetComponent<Components::Name>(entry.Entity)->View(),
                                            entry.AddedOnInstance ? "an object" : "a part"));
        }
        std::ranges::sort(named);
        return named;
    }

    // Saves `world` and opens the file. The save leaves the parts what they are, they are the same ones in the file, and
    // the next save writes the same file.
    void ExpectTheSavedSceneNamesTheSameParts(ECS::World& world)
    {
        const std::vector<std::string> named = NamedParts(world);
        EXPECT_FALSE(named.empty());
        const std::string saved = SaveLowered(world, "RoundTrip.scene");
        EXPECT_EQ(NamedParts(world), named);
        ECS::World opened;
        const auto readResult = Reload(opened, EngineCore::GetInstance().GetResolvedAssetRoot() / "RoundTrip.scene");
        ASSERT_TRUE(readResult) << readResult.Error->message;
        EXPECT_EQ(NamedParts(opened), named) << saved;
        EXPECT_EQ(SaveLowered(opened, "RoundTrip.scene"), saved);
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

// A clearing load of a plain scene past the entity limit leaves the world as it was and names both the scene's count
// and the limit. The world logs nothing: it refused no entity of its own.
TEST_F(PrefabLibraryTests, APlainScenePastTheEntityLimitIsRefusedBeforeTheClear)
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
    EXPECT_FALSE(result.Error->worldCleared);
    EXPECT_EQ(world.GetEntityCount(), 2u);
    EXPECT_EQ(world.GetEntityRoom(), kSmallLimit - 2u);
    const std::string& message = result.Error->message;
    EXPECT_NE(message.find("The scene is not loaded (9 entities): " + world.DescribeEntityLimit()), std::string::npos)
        << message;
    EXPECT_EQ(CountLines("[ECS] World " + std::to_string(world.GetWorldId()) + " refused"), 0u) << Log();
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
    EXPECT_FALSE(clearingResult.Error->worldCleared);
    EXPECT_EQ(clearingWorld.GetEntityCount(), 2u);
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

// A scene whose root entities, subscenes, nested subscenes and subscene prefabs exceed the room is refused before
// creating even the first root entity. A subscene that is switched off counts like each other one.
TEST_F(PrefabLibraryTests, ASceneWithSubscenesAndPrefabsPastTheEntityLimitIsRefusedBeforeTheFirstCreate)
{
    Register(Write("Soldier.prefab", kSoldierPrefab));
    Write("Nested.scene", "[scene name=\"Nested\" version=1]\n[entity id=\"flag\"]\n");
    Write("Disabled.scene", "[scene name=\"Disabled\" version=1]\n"
                            "[entity id=\"parked_a\"]\n"
                            "[entity id=\"parked_b\"]\n");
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
    EXPECT_FALSE(clearingResult.Error->worldCleared);
    EXPECT_EQ(clearingWorld.GetEntityCount(), 1u);
    EXPECT_NE(clearingResult.Error->message.find("11 entities"), std::string::npos) << clearingResult.Error->message;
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
    EXPECT_NE(additiveResult.Error->message.find("The scene needs 11 entities, and the world has room for 8 more. "
                                                 "Unload a scene, or remove objects from this one."),
              std::string::npos)
        << additiveResult.Error->message;
    EXPECT_EQ(additiveResult.Error->message.find(additiveWorld.DescribeEntityLimit()), std::string::npos)
        << additiveResult.Error->message;
}

// A scene whose plain entities, nested prefabs and subscenes, also one that is switched off, match the room exactly
// loads cleanly, for both clearing and additive loads.
TEST_F(PrefabLibraryTests, ASceneMatchingTheEntityRoomBoundaryLoadsCleanly)
{
    Register(Write("Soldier.prefab", kSoldierPrefab));
    Write("Nested.scene", "[scene name=\"Nested\" version=1]\n[entity id=\"flag\"]\n");
    Write("Disabled.scene", "[scene name=\"Disabled\" version=1]\n[entity id=\"parked_a\"]\n");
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

    constexpr std::size_t kExactCount = 10;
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

// A deep diamond subscene DAG whose expanded entity count overflows size_t is refused in linear time, before the clear.
TEST_F(PrefabLibraryTests, ADiamondSubsceneDagOverflowingEntityCountIsRefusedBeforeTheClear)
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
    const ECS::EntityHandle outgoing = world.CreateEntity();
    const auto result = Reload(world, EngineCore::GetInstance().GetResolvedAssetRoot() / "Dag_0.scene");

    ASSERT_FALSE(result);
    EXPECT_FALSE(result.Error->worldCleared);
    EXPECT_TRUE(world.IsValid(outgoing));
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

// The prefab library builds a template from the prefab's file in its own world. When that world has no memory for an
// entity of the prefab, the instance opens without its parts and the load report names memory. The library world has
// the default config.
TEST_F(PrefabLibraryTests, APrefabThatMemoryRefusesLeavesItsInstanceWithoutPartsAndTheReportNamesMemory)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    Register(Write("Soldier.prefab", kSoldierPrefab));
    const std::size_t blockBytes =
        FillToNextSlotBlock(m_Library->GetWorld(), ECS::WorldConfig{}.ExpectedEntityCount);
    ECS::World world;
    constexpr std::string_view kScene = "[scene name=\"Barracks\" version=1]\n"
                                        "[resource id=\"soldier\" path=\"Soldier.prefab\"]\n"
                                        "[prefab id=\"soldier\" source=\"soldier\"]\n";
    {
        const Memory::Testing::ScopedAllocationFault fault(blockBytes, 1u, Memory::Testing::FaultRepeat::Once);
        const auto loaded = Load(world, "Barracks.scene", kScene);
        EXPECT_TRUE(fault.Fired()) << "the load did not ask for a slot block";
        ASSERT_TRUE(loaded) << loaded.Error->message;
        ASSERT_EQ(loaded.Degradation.skips.size(), 1u);
        const std::string& message = loaded.Degradation.skips.front().message;
        EXPECT_NE(message.find("root\" is not created: " + std::string(kNoMemorySentence)), std::string::npos)
            << message;
        EXPECT_EQ(world.GetEntityCount(), 1u);
    }
    const auto again = Load(world, "Barracks.scene", kScene);
    ASSERT_TRUE(again) << again.Error->message;
    EXPECT_TRUE(again.Degradation.skips.empty());
    EXPECT_GT(world.GetEntityCount(), 1u);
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

bool WriteText(const std::filesystem::path& file, const std::string& text, std::string& outError)
{
    const Scene::PrefabFileText written{file, text};
    return Scene::WritePrefabFileTexts(std::span(&written, 1), outError);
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

    ASSERT_TRUE(WriteText(edits.at(0).File, edits.at(0).Before, error)) << error;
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

// The lid of the one Crate instance that `world` loaded from the scene where the root had `rootId`.
ECS::EntityHandle FindLoadedLid(ECS::World& world, std::string_view rootId)
{
    const ECS::EntityHandle root = FindBySceneId(world, rootId);
    return root.IsValid() ? FindChild(world, root) : ECS::EntityHandle{};
}

// A component that an instance adds with every field at its default value is an override: a save writes its
// "+Component" line, and the load adds the component.
TEST_F(PrefabLibraryTests, AComponentThatAnInstanceAddsWithDefaultValuesStaysThroughASaveAndALoad)
{
    const GUID crate = Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    world.AddComponentImmediate(lid, Components::AudioListener{});

    const std::string sceneText = SaveLowered(world, "AddedDefaults.scene");
    EXPECT_NE(sceneText.find("+lid/audiolistener"), std::string::npos) << sceneText;

    ECS::World reloaded;
    const auto readResult = Reload(reloaded, EngineCore::GetInstance().GetResolvedAssetRoot() / "AddedDefaults.scene");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle loadedLid =
        FindLoadedLid(reloaded, world.GetComponent<Components::SceneEntityTag>(root)->View());
    ASSERT_TRUE(loadedLid.IsValid()) << sceneText;
    EXPECT_TRUE(reloaded.HasComponent<Components::AudioListener>(loadedLid)) << sceneText;
}

// A component of the prefab that holds every field at its default value, and that an instance removes, stays
// removed: a save writes its "-Component" line.
TEST_F(PrefabLibraryTests, AComponentWithDefaultValuesThatAnInstanceRemovesStaysRemovedThroughASaveAndALoad)
{
    const GUID crate = Register(Write("Crate.prefab", "[prefab version=1]\n"
                                                      "[entity id=\"root\"]\n"
                                                      "Name.value = \"Crate\"\n"
                                                      "[entity id=\"lid\" parent=\"root\"]\n"
                                                      "Name.value = \"Lid\"\n"
                                                      "AudioListener\n"));
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    ASSERT_TRUE(world.HasComponent<Components::AudioListener>(lid)) << "the prefab's lid has no AudioListener";
    world.RemoveComponentImmediate<Components::AudioListener>(lid);

    const std::string sceneText = SaveLowered(world, "RemovedDefaults.scene");
    EXPECT_NE(sceneText.find("-lid/audiolistener"), std::string::npos) << sceneText;

    ECS::World reloaded;
    const auto readResult =
        Reload(reloaded, EngineCore::GetInstance().GetResolvedAssetRoot() / "RemovedDefaults.scene");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle loadedLid =
        FindLoadedLid(reloaded, world.GetComponent<Components::SceneEntityTag>(root)->View());
    ASSERT_TRUE(loadedLid.IsValid()) << sceneText;
    EXPECT_FALSE(reloaded.HasComponent<Components::AudioListener>(loadedLid)) << sceneText;
}

// Each component that an instance removes and a save writes as "-Component" stays removed when the scene opens again.
// A line that the load refuses costs the whole scene. The prefab has a child for each component type that a scene saves.
TEST_F(PrefabLibraryTests, EachComponentThatASaveWritesAsRemovedStaysRemovedThroughTheLoad)
{
    ECS::World world;
    const ECS::EntityHandle root = CreateNamed(world, "Box", {});
    std::vector<std::pair<ECS::EntityHandle, ECS::ComponentTypeId>> parts;
    std::string error;
    for (const ECS::ComponentTypeId type : Scene::SceneSchemaRegistry::GetSavedComponentTypes())
    {
        const std::string_view token = Scene::SceneSchemaRegistry::SchemaTokenForComponentType(type);
        const ECS::EntityHandle part = CreateNamed(world, token, root);
        if (ECS::ComponentFactory::Create(world, part, type) ||
            Scene::SceneSchemaRegistry::Find(token)->AddDefault(world, part, &error))
            parts.emplace_back(part, type);
    }
    const std::filesystem::path assetRoot = EngineCore::GetInstance().GetResolvedAssetRoot();
    ASSERT_FALSE(Scene::CreatePrefab(world, root, assetRoot / "Box.prefab", error).Prefab.IsNull()) << error;
    for (const auto& [part, type] : parts)
        world.RemoveComponentByTypeIdImmediate(part, type);

    const std::string sceneText = SaveLowered(world, "Removed.scene");
    ECS::World reloaded;
    const auto readResult = Reload(reloaded, assetRoot / "Removed.scene");
    ASSERT_TRUE(readResult) << readResult.Error->message << "\n" << sceneText;

    std::size_t removedCount = 0;
    for (const auto& [part, type] : parts)
    {
        const std::string token = ToLowerAscii(Scene::SceneSchemaRegistry::SchemaTokenForComponentType(type));
        const std::string_view id = world.GetComponent<Components::SceneEntityTag>(part)->View();
        const std::string line = "\n-" + std::string(id.substr(id.find('.') + 1)) + "/" + token + "\n";
        if (sceneText.find(line) == std::string::npos)
            continue;
        ++removedCount;
        const ECS::EntityHandle loadedPart = FindBySceneId(reloaded, id);
        ASSERT_TRUE(loadedPart.IsValid()) << token;
        EXPECT_FALSE(reloaded.HasComponent(loadedPart, type)) << token;
    }
    EXPECT_GT(removedCount, 100u) << sceneText;
    EXPECT_NE(sceneText.find("/markupregion\n"), std::string::npos) << sceneText;
}

// The field tables have no name for the engine's PhysicsBody, so its name leads to the component of the game.
TEST_F(PrefabLibraryTests, APhysicsBodyThatAnInstanceAddsIsSavedBesideAGameComponentOfItsName)
{
    const TestUtils::ScopedGameModule game;
    (void)game.AddComponent("PrefabLibraryGame::PhysicsBody");
    const GUID crate = Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    Components::PhysicsBody body{};
    body.mass = 5.0f;
    world.AddComponentImmediate(lid, body);

    const std::string sceneText = SaveLowered(world, "Body.scene");
    ECS::World reloaded;
    const auto readResult = Reload(reloaded, EngineCore::GetInstance().GetResolvedAssetRoot() / "Body.scene");
    ASSERT_TRUE(readResult) << readResult.Error->message << "\n" << sceneText;
    std::vector<float> masses;
    reloaded.Query<ECS::Read<Components::PhysicsBody>>().Each(
        [&masses](ECS::EntityHandle, const Components::PhysicsBody& loaded) { masses.push_back(loaded.mass); });
    EXPECT_EQ(masses, std::vector<float>{5.0f}) << sceneText;
}

// A record of a field is an override whose value can equal the prefab's. It stays one when a module that loads changes
// the name of the component in a file.
TEST_F(PrefabLibraryTests, ARecordedOverrideStaysWhenItsComponentGetsItsFullName)
{
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent combat = game.AddComponent("PrefabCombat::PrefabNameProbe");
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\nPrefabNameProbe.Value = 3\n"));
    ECS::World world;
    const auto readResult = Load(world, "Guard.scene",
                                 "[scene name=\"Guard\" version=1]\n"
                                 "[resource id=\"guard\" path=\"Guard.prefab\"]\n"
                                 "[prefab id=\"guard\" source=\"guard\"]\n"
                                 "PrefabNameProbe.Value = 3\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const std::string before = SaveLowered(world, "GuardBefore.scene");
    ASSERT_NE(before.find("\nprefabnameprobe.value = 3\n"), std::string::npos) << before;

    (void)game.AddComponent("PrefabVehicles::PrefabNameProbe");
    const std::string after = SaveLowered(world, "GuardAfter.scene");
    EXPECT_NE(after.find("\nprefabcombat::prefabnameprobe.value = 3\n"), std::string::npos) << after;
    EXPECT_EQ(after.find("\nprefabnameprobe"), std::string::npos) << after;
    EXPECT_EQ(after.find("\n+"), std::string::npos) << after;
    EXPECT_EQ(after.find("\n-"), std::string::npos) << after;

    const ECS::EntityHandle root = FindBySceneId(world, "guard");
    const std::vector<Scene::PrefabOverride> overrides = OverridesOf(world, root, root);
    ASSERT_EQ(overrides.size(), 1u);
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    std::string error;
    ASSERT_TRUE(Scene::RevertPrefabOverride(world, root, overrides[0], forgotten, error)) << error;
    const std::string reverted = SaveLowered(world, "GuardReverted.scene");
    EXPECT_EQ(reverted.find("prefabnameprobe"), std::string::npos) << reverted;
}

// Two components of a game have one short name, and an entity of a prefab has only one of them: a line of an instance
// with the short name changes or removes that one.
TEST_F(PrefabLibraryTests, AShortNameInAnInstanceMeansTheOnlyComponentThatTheEntityHas)
{
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent combat = game.AddComponent("PrefabCombat::PrefabHeldProbe");
    const ECS::Test::RelayoutComponent vehicles = game.AddComponent("PrefabVehicles::PrefabHeldProbe");
    Register(Write("Guard.prefab", "[prefab version=1]\n"
                                   "[entity id=\"root\"]\n"
                                   "PrefabCombat::PrefabHeldProbe.Value = 1\n"
                                   "[entity id=\"lid\" parent=\"root\"]\n"
                                   "PrefabVehicles::PrefabHeldProbe.Value = 2\n"));
    ECS::World world;
    const auto readResult = Load(world, "Guard.scene",
                                 "[scene name=\"Guard\" version=1]\n"
                                 "[resource id=\"guard\" path=\"Guard.prefab\"]\n"
                                 "[prefab id=\"guard\" source=\"guard\"]\n"
                                 "PrefabHeldProbe.Value = 5\n"
                                 "-lid/PrefabHeldProbe\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_TRUE(readResult.Degradation.skips.empty()) << Log();
    EXPECT_EQ(combat.Get(world, FindBySceneId(world, "guard")), std::vector<float>{5.0f}) << Log();
    EXPECT_FALSE(world.HasComponent(FindBySceneId(world, "guard.lid"), vehicles.Id())) << Log();
}

// The prefab itself has the short name of two components, so its lines are kept. An instance that removes the component
// takes the kept lines away, and a save writes the removal again.
TEST_F(PrefabLibraryTests, ARemovalOfAKeptComponentWhoseNameIsNotClearStaysThroughASave)
{
    const TestUtils::ScopedGameModule game;
    (void)game.AddComponent("PrefabCombat::PrefabKeptProbe");
    (void)game.AddComponent("PrefabVehicles::PrefabKeptProbe");
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\nPrefabKeptProbe.Value = 1\n"));
    ECS::World world;
    const auto readResult = Load(world, "Guard.scene",
                                 "[scene name=\"Guard\" version=1]\n"
                                 "[resource id=\"guard\" path=\"Guard.prefab\"]\n"
                                 "[prefab id=\"guard\" source=\"guard\"]\n"
                                 "-PrefabKeptProbe\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_TRUE(readResult.Degradation.skips.empty()) << Log();
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_NE(saved.find("\n-prefabkeptprobe\n"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("\nprefabkeptprobe"), std::string::npos) << saved;
}

// Revert takes off a component that the instance added, also when the schema of the component has no Remove of its own.
TEST_F(PrefabLibraryTests, RevertOfAMarkupThatAnInstanceAddsRemovesIt)
{
    const GUID crate = Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    world.AddComponentImmediate(lid, Components::Markup{});
    const std::vector<Scene::PrefabOverride> overrides = OverridesOf(world, root, lid);
    ASSERT_EQ(overrides.size(), 1u);
    ASSERT_EQ(overrides[0].Kind, Scene::PrefabOverrideKind::AddedComponent);

    std::vector<Scene::PrefabOverrideTarget> forgotten;
    std::string error;
    ASSERT_TRUE(Scene::RevertPrefabOverride(world, lid, overrides[0], forgotten, error)) << error;
    EXPECT_FALSE(world.HasComponent<Components::Markup>(lid));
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

// An autosave gives the lid the id "lid" in its file. Then the crate and its lid become a prefab instance, so the lid
// has the id of a part in the world. The save of the document writes the instance alone.
TEST_F(PrefabLibraryTests, AnObjectThatBecomesAPartOfAPrefabAfterAnAutosaveIsSavedAsAPart)
{
    ECS::World world;
    const ECS::EntityHandle crate = CreateNamed(world, "Crate", {});
    CreateNamed(world, "Lid", crate);
    const std::filesystem::path root = EngineCore::GetInstance().GetResolvedAssetRoot();
    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    options.backupOf = "Yard.scene";
    const auto autosave = Scene::WriteSceneFile(world, root / "Yard.backup.scene", options);
    ASSERT_TRUE(autosave) << autosave.Error->message;
    EXPECT_NE(ReadText(root / "Yard.backup.scene").find("[entity id=\"lid\""), std::string::npos);

    std::string error;
    ASSERT_FALSE(Scene::CreatePrefab(world, crate, root / "Crate.prefab", error).Prefab.IsNull()) << error;
    options.backupOf.clear();
    const auto document = Scene::WriteSceneFile(world, root / "Yard.scene", options);
    ASSERT_TRUE(document) << document.Error->message;
    const std::string text = ReadText(root / "Yard.scene");
    EXPECT_NE(text.find("[prefab id=\"crate\""), std::string::npos) << text;
    EXPECT_EQ(text.find("[entity "), std::string::npos) << text;
    EXPECT_EQ(text.find("-entity"), std::string::npos) << text;
}

// The rifle leaves its soldier with its scope, and a save at that point gives both an id of the scene's own. They keep
// it while they are away. Then the rifle comes back, as an undo brings it back, and the next save of the document is
// the same as without the save in between.
TEST_F(PrefabLibraryTests, APartThatComesBackToItsInstanceAfterASaveOfTheRunningWorldIsAPartAgain)
{
    Write("Soldier.prefab", std::string(kSoldierPrefab) + "[entity id=\"scope\" parent=\"rifle\"]\n");
    const std::filesystem::path root = EngineCore::GetInstance().GetResolvedAssetRoot();
    std::vector<std::string> documents;
    for (const std::string_view between : {"nothing", "an autosave", "a game save"})
    {
        ECS::World world;
        ASSERT_TRUE(Load(world, "Yard.scene", "[scene name=\"Yard\" version=1]\n"
                                              "[resource id=\"p\" path=\"Soldier.prefab\"]\n"
                                              "[prefab id=\"guard\" source=\"p\"]\n"));
        ECS::EntityHandle rifle{};
        world.Query<ECS::Read<Components::SceneEntityTag>>().Each(
            [&rifle](ECS::EntityHandle entity, const Components::SceneEntityTag& tag)
            {
                if (tag.View() == "guard.rifle")
                    rifle = entity;
            });
        ASSERT_TRUE(rifle.IsValid());
        const Components::Parent guard = *world.GetComponent<Components::Parent>(rifle);
        world.RemoveComponentImmediate<Components::Parent>(rifle);
        Scene::SceneWriteOptions options;
        options.assetResolver = &*m_Resolver;
        if (between != "nothing")
        {
            Scene::SceneWriteOptions running = options;
            running.writeSimulationTick = between == "a game save";
            running.backupOf = between == "an autosave" ? "Yard.scene" : "";
            ASSERT_TRUE(Scene::WriteSceneFile(world, root / "Between.scene", running));
            const std::string away = ReadText(root / "Between.scene");
            EXPECT_NE(away.find("[entity id=\"scope\" parent=\"rifle\""), std::string::npos) << away;
            ASSERT_TRUE(Scene::WriteSceneFile(world, root / "Between.scene", running));
            EXPECT_EQ(ReadText(root / "Between.scene"), away) << between;
        }
        world.AddComponentImmediate(rifle, guard);
        ASSERT_TRUE(Scene::WriteSceneFile(world, root / "Yard.scene", options));
        documents.push_back(ReadText(root / "Yard.scene"));
        EXPECT_EQ(documents.back(), documents.front()) << between;
    }
    EXPECT_EQ(documents.front().find("-entity"), std::string::npos) << documents.front();
    EXPECT_EQ(documents.front().find("[entity "), std::string::npos) << documents.front();
}

// Two soldiers of an added scene, whose ids in the world and in a file differ. The rifle of the first one stands beside
// the rifle of the second one while an autosave runs. Both rifles are parts again after it came back.
TEST_F(PrefabLibraryTests, APartThatVisitsAnotherInstanceDuringAnAutosaveLeavesBothInstancesWhole)
{
    Write("Soldier.prefab", kSoldierPrefab);
    Write("Camp.scene", "[scene name=\"Camp\" version=1]\n[resource id=\"p\" path=\"Soldier.prefab\"]\n"
                        "[prefab id=\"first\" source=\"p\"]\n[prefab id=\"second\" source=\"p\"]\n");
    const std::filesystem::path root = EngineCore::GetInstance().GetResolvedAssetRoot();
    ECS::World world;
    ASSERT_TRUE(Load(world, "Yard.scene", "[scene name=\"Yard\" version=1]\n"));
    Scene::SceneReadOptions reading{};
    reading.AssetResolver = &*m_Resolver;
    reading.AssetRootOverride = m_Resolver->GetAssetRoot();
    ASSERT_TRUE(Scene::ReadSceneInto(world, root / "Camp.scene", reading, {.ClearWorldFirst = false}));
    std::vector<ECS::EntityHandle> rifles;
    world.Query<ECS::Read<Components::Parent>>().Each([&rifles](ECS::EntityHandle entity, const Components::Parent&)
                                                      { rifles.push_back(entity); });
    ASSERT_EQ(rifles.size(), 2u);

    for (int visitor = 0; visitor < 2; ++visitor)
    {
        const Components::Parent home = *world.GetComponent<Components::Parent>(rifles[visitor]);
        world.AddComponentImmediate(rifles[visitor], *world.GetComponent<Components::Parent>(rifles[1 - visitor]));
        Scene::SceneWriteOptions options;
        options.assetResolver = &*m_Resolver;
        options.backupOf = "Yard.scene";
        ASSERT_TRUE(Scene::WriteSceneFile(world, root / "Backup.scene", options));
        world.AddComponentImmediate(rifles[visitor], home);
        ASSERT_TRUE(Scene::WriteSceneFile(world, root / "Backup.scene", options));
        const std::string saved = ReadText(root / "Backup.scene");
        EXPECT_EQ(saved.find("[entity "), std::string::npos) << saved;
        EXPECT_EQ(saved.find("-entity"), std::string::npos) << saved;
    }
}

// A copy of the rifle has the id of the rifle in the world, and it stands before the rifle under the soldier.
TEST_F(PrefabLibraryTests, ACopyOfAPartIsNotThePartInAGameSave)
{
    Write("Soldier.prefab", kSoldierPrefab);
    ECS::World world;
    ASSERT_TRUE(Load(world, "Yard.scene", "[scene name=\"Yard\" version=1]\n"
                                          "[resource id=\"p\" path=\"Soldier.prefab\"]\n"
                                          "[prefab id=\"guard\" source=\"p\"]\n"));
    ECS::EntityHandle rifle{};
    world.Query<ECS::Read<Components::Parent>>().Each([&rifle](ECS::EntityHandle entity, const Components::Parent&)
                                                      { rifle = entity; });
    ASSERT_TRUE(rifle.IsValid());
    const ECS::EntityHandle copy = world.CloneEntityBytes(rifle);
    world.AddComponentImmediate(copy, Components::MakeName("Copy"));
    world.AddComponentImmediate(rifle, Components::HierarchyOrder{10});
    world.AddComponentImmediate(copy, Components::HierarchyOrder{0});

    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    options.writeSimulationTick = true;
    const std::filesystem::path path = EngineCore::GetInstance().GetResolvedAssetRoot() / "Game.scene";
    for (int save = 0; save < 2; ++save)
    {
        ASSERT_TRUE(Scene::WriteSceneFile(world, path, options));
        const std::string text = ReadText(path);
        EXPECT_NE(text.find("[entity id=\"copy\" parent=\"guard\""), std::string::npos) << text;
        EXPECT_EQ(text.find("-entity"), std::string::npos) << text;
    }
}

// A prefab and the scene that places it name one absent asset by different paths. The load places the instance before
// it reads the lines of the scene. The kept component of the prefab makes the placement copy the prefab's path.
TEST_F(PrefabLibraryTests, ASceneKeepsItsOwnPathOfAnAbsentAssetThatItsPrefabNamesToo)
{
    const std::string guid = "\" guid=\"0f3f3a52-1111-4222-8333-944455556666\"]\n";
    Write("Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                          "MeshRenderer.material = [path=\"Prefab/Gone.material" +
                              guid + "NoModuleHasThis.Value = 3\n");
    ECS::World world;
    ASSERT_TRUE(Load(world, "Yard.scene", "[scene name=\"Yard\" version=1]\n"
                                          "[resource id=\"p\" path=\"Crate.prefab\"]\n"
                                          "[entity id=\"own\"]\nMeshRenderer.material = [path=\"Yard/Gone.material" +
                                              guid + "[prefab id=\"crate\" source=\"p\"]\n"));
    const auto* store = world.TryGetUnresolvedComponents();
    ASSERT_NE(store, nullptr);
    ASSERT_FALSE(store->Empty()) << "the component of the prefab is kept";
    const std::string saved = SaveLowered(world, "Saved.scene");
    EXPECT_NE(saved.find("meshrenderer.material = [path=\"yard/gone.material"), std::string::npos) << saved;
}

// Else the dialog of Create Prefab does not say that the new file loses the emitter.
TEST_F(PrefabLibraryTests, AnOutgoingReferenceIsFoundInAListOfStructs)
{
    ECS::World world;
    const ECS::EntityHandle camp = CreateNamed(world, "Camp", {});
    const ECS::EntityHandle fire = CreateNamed(world, "Fire", {});
    const ECS::EntityHandle sparks = CreateNamed(world, "Sparks", fire);
    Components::ParticleEmitter3D emitter{};
    emitter.SubEmitters[0].Emitter = sparks;
    emitter.Targets[2].Entity = camp;
    world.AddComponentImmediate(fire, emitter);

    const std::vector<Scene::OutgoingReference> outgoing = Scene::CollectOutgoingReferences(world, fire);

    ASSERT_EQ(outgoing.size(), 1u);
    EXPECT_EQ(outgoing.front().Entity, fire);
    EXPECT_EQ(outgoing.front().Field, "Targets");
    EXPECT_EQ(outgoing.front().Target, camp);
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

// The copy of `root` with everything below it, as Duplicate makes it.
ECS::EntityHandle CopySubtree(ECS::World& world, ECS::EntityHandle root, std::span<const std::string> name = {})
{
    const std::vector<ECS::EntityHandle> copies = Scene::CopyEntitySubtrees(world, std::span(&root, 1), name);
    return copies.empty() ? ECS::EntityHandle{} : copies.front();
}

namespace
{
// The allocation that a sweep denies after `match`. A call that writes a file is slow, so the sweep takes each of the
// first and of the last allocations of a call and a sample of those between. `total` is their number in a whole call.
std::uint32_t NextDeniedAllocation(std::uint32_t match, std::uint32_t total)
{
    constexpr std::uint32_t kEach = 100;
    constexpr std::uint32_t kSampleStep = 7;
    return match + (match < kEach || match + kEach + kSampleStep > total ? 1 : kSampleStep);
}

// The number of allocations of a Create Prefab of `root` that replaces the file at `path`. The file has its text again
// after the call, and a prefab that the create made is plain again.
std::uint32_t CountAllocationsOfAReplace(ECS::World& world, ECS::EntityHandle root, const std::filesystem::path& path)
{
    const std::string old = ReadText(path);
    std::string error;
    const Memory::AllocationCountScope count(Memory::CountWindow::ThisThread);
    const Scene::CreatedPrefab created =
        Scene::CreatePrefab(world, root, path, error, Scene::ExistingPrefabFile::Replace);
    const auto total = static_cast<std::uint32_t>(count.Count());
    if (!created.Prefab.IsNull())
    {
        Scene::RestorePrefabIdentities(world, created.Members);
        std::ofstream(path, std::ios::binary) << old;
    }
    return total;
}

// The number of files in the folder of `path`.
std::ptrdiff_t CountFilesBeside(const std::filesystem::path& path)
{
    const std::filesystem::directory_iterator files(path.parent_path());
    return std::distance(files, std::filesystem::directory_iterator());
}
} // namespace

// Denies one allocation of a Create Prefab that replaces a file, or, with FaultRepeat::Every, that one and each later
// one. It creates the prefab, or it gives an error that names memory, and the file and the entities are as before.
TEST_F(PrefabLibraryTests, AReplaceWhoseAllocationFailsGivesTheOldPrefabAndTheOldEntitiesBack)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    constexpr std::uint32_t kMostAllocations = 20000;
    // The root has an identity of its own, and the lid has none.
    const auto createCrate = [](ECS::World& world)
    {
        const ECS::EntityHandle crate = CreateNamed(world, "The crate beside the tent at the river", {});
        world.AddComponentImmediate(crate, Components::MakeSceneEntityTag("crate_at_the_river"));
        CreateNamed(world, "The lid of the crate at the river", crate);
        return crate;
    };
    std::string error;
    const std::filesystem::path wholePath =
        EngineCore::GetInstance().GetResolvedAssetRoot() / "Whole" / "Crate.prefab";
    {
        ECS::World world;
        ASSERT_FALSE(Scene::CreatePrefab(world, createCrate(world), wholePath, error).Prefab.IsNull()) << error;
    }
    const std::string whole = ReadText(wholePath);

    for (const Memory::Testing::FaultRepeat repeat :
         {Memory::Testing::FaultRepeat::Once, Memory::Testing::FaultRepeat::Every})
    {
        const std::string name = repeat == Memory::Testing::FaultRepeat::Once ? "Once" : "Every";
        const std::filesystem::path path = Write(name + "/Crate.prefab", kSoldierPrefab);
        ECS::World counted;
        const std::uint32_t total = CountAllocationsOfAReplace(counted, createCrate(counted), path);
        std::uint32_t refused = 0;
        bool isDenied = true;
        for (std::uint32_t match = 1; isDenied; match = NextDeniedAllocation(match, total))
        {
            ASSERT_LE(match, kMostAllocations);
            // Its own world, because a world keeps the memory that an earlier restore of the identities got.
            ECS::World world;
            const ECS::EntityHandle other = createCrate(world);
            const ECS::EntityHandle lid = FindChild(world, other);
            const std::string at = std::format("{}, allocation {}", name, match);
            error.clear();
            bool threw = false;
            Scene::CreatedPrefab created;
            {
                const Memory::Testing::ScopedAllocationFault fault(0, match, repeat);
                try
                {
                    created = Scene::CreatePrefab(world, other, path, error, Scene::ExistingPrefabFile::Replace);
                }
                catch (const std::bad_alloc&)
                {
                    threw = true;
                }
                isDenied = fault.Fired();
            }
            ASSERT_FALSE(threw) << at << ": std::bad_alloc left Create Prefab";
            ASSERT_EQ(CountFilesBeside(path), 1) << at;
            if (!created.Prefab.IsNull())
            {
                ASSERT_EQ(ReadText(path), whole) << at;
                ASSERT_TRUE(world.GetComponent<Components::PrefabInstance>(other)) << at;
                Write(name + "/Crate.prefab", kSoldierPrefab);
                continue;
            }
            ASSERT_TRUE(isDenied) << at << ": " << error;
            ++refused;
            ASSERT_NE(error.find("memory"), std::string::npos) << at << ": " << error;
            ASSERT_EQ(ReadText(path), kSoldierPrefab) << at;
            const auto* tag = world.GetComponent<Components::SceneEntityTag>(other);
            ASSERT_TRUE(tag && tag->View() == "crate_at_the_river") << at;
            // An empty tag is no identity.
            const auto* lidTag = world.GetComponent<Components::SceneEntityTag>(lid);
            ASSERT_TRUE(!lidTag || lidTag->View().empty()) << at << ": " << lidTag->View();
            ASSERT_EQ(world.GetComponent<Components::PrefabInstance>(other), nullptr) << at;
        }
        EXPECT_GT(refused, 1u) << name;
    }
}

// Denies an allocation of an Apply, then of the write that undoes it: each of the first ones, then samples, because the
// rebuild after the write is long. An Apply that fails after its write gives the edit of the file, so the user can undo
// it. A write that fails gives the file back. No std::bad_alloc leaves the calls.
TEST_F(PrefabLibraryTests, AnApplyWhoseAllocationFailsGivesTheEditOfAWrittenFile)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    constexpr std::uint32_t kMostAllocations = 20000;
    constexpr std::uint32_t kFailuresAfterTheWrite = 16;
    constexpr std::uint32_t kSampleStep = 17;
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    const std::string old(kCratePrefab);
    std::string applied;
    std::uint32_t written = 0;
    bool isApplied = false;
    bool isDenied = true;
    for (std::uint32_t match = 1; match <= kMostAllocations && isDenied;
         match += written < kFailuresAfterTheWrite ? 1 : kSampleStep)
    {
        ECS::World world;
        const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
        const ECS::EntityHandle lid = FindChild(world, root);
        Rename(world, lid, "The lid of the crate at the river");
        const std::vector<Scene::PrefabOverrideTarget> targets{{lid, OverridesOf(world, root, lid).at(0)}};
        std::vector<Scene::PrefabFileEdit> edits;
        std::vector<Scene::PrefabOverrideTarget> forgotten;
        std::string error;
        ASSERT_NO_THROW(
            {
                const Memory::Testing::ScopedAllocationFault fault(0, match, Memory::Testing::FaultRepeat::Once);
                isApplied = Scene::ApplyPrefabOverrides(world, targets, edits, forgotten, error);
                isDenied = fault.Fired();
            })
            << "allocation " << match;
        applied = ReadText(file);
        if (!isApplied)
            ASSERT_NE(error.find("memory"), std::string::npos) << "allocation " << match << ": " << error;
        if (applied == old)
        {
            ASSERT_TRUE(edits.empty()) << "allocation " << match;
            continue;
        }
        ASSERT_EQ(edits.size(), 1u) << "allocation " << match << ": the undo has no text to write";
        ASSERT_EQ(edits[0].Before, old) << "allocation " << match;
        written += isApplied ? 0 : 1;
        ASSERT_TRUE(WriteText(edits[0].File, edits[0].Before, error)) << error;
    }
    ASSERT_TRUE(isApplied);
    EXPECT_GE(written, kFailuresAfterTheWrite) << "too few applies failed after their write";

    ECS::World world;
    ASSERT_TRUE(Scene::PlacePrefab(world, crate, Components::Transform{}, {}).IsValid());
    constexpr std::uint32_t kEachOfTheFirst = 200;
    const Scene::PrefabFileText oldText{file, old};
    const std::ptrdiff_t files = CountFilesBeside(file);
    bool isBack = false;
    isDenied = true;
    for (std::uint32_t match = 1; match <= kMostAllocations && isDenied;
         match += match < kEachOfTheFirst ? 1 : kSampleStep)
    {
        Write("Crate.prefab", applied);
        std::string error;
        ASSERT_NO_THROW(
            {
                const Memory::Testing::ScopedAllocationFault fault(0, match, Memory::Testing::FaultRepeat::Once);
                isBack = Scene::WritePrefabFileTexts(std::span(&oldText, 1), error);
                isDenied = fault.Fired();
            })
            << "allocation " << match;
        ASSERT_EQ(ReadText(file), isBack ? old : applied) << "allocation " << match;
        ASSERT_EQ(CountFilesBeside(file), files) << "allocation " << match;
        if (!isBack)
            ASSERT_NE(error.find("memory"), std::string::npos) << "allocation " << match << ": " << error;
    }
    EXPECT_TRUE(isBack);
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

// A prefab file holds the parts of its instances. An instance whose prefab did not load has none.
TEST_F(PrefabLibraryTests, CreatePrefabRefusesAnInstanceWithoutItsParts)
{
    ECS::World world;
    const ECS::EntityHandle room = CreateNamed(world, "Room", {});
    const ECS::EntityHandle crate = CreateNamed(world, "Crate", room);
    Components::SceneLostPrefab lost;
    lost.Reason = Memory::ProcessLifetimeText("Room.scene:3: Prefab file not found at Crate.prefab.");
    world.AddComponentImmediate(crate, lost);
    const std::filesystem::path prefabPath = EngineCore::GetInstance().GetResolvedAssetRoot() / "Room.prefab";
    std::string error;
    EXPECT_TRUE(Scene::CreatePrefab(world, room, prefabPath, error).Prefab.IsNull());
    EXPECT_EQ(error, "Cannot create the prefab: \"Crate\" is an instance of a prefab that did not load. Repair that "
                     "prefab and open the scene again, or delete the instance. Room.scene:3: Prefab file not found at "
                     "Crate.prefab.");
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

// Create Prefab gives children of one 63-character name unique ids. The second root of one long name takes an identity
// of its own.
TEST_F(PrefabLibraryTests, CreatePrefabOfObjectsWithOneLongNameWritesUniqueIds)
{
    ECS::World world;
    constexpr std::size_t kBars = 11;
    const std::string name(63, 'g');
    const std::string bar(63, 'b');
    for (const std::string& identity : {name, name + "_2"})
    {
        const ECS::EntityHandle gate = CreateNamed(world, name, {});
        for (std::size_t index = 0; index < kBars; ++index)
            CreateNamed(world, bar, gate);
        const std::filesystem::path path =
            EngineCore::GetInstance().GetResolvedAssetRoot() / ("Gate" + identity.substr(name.size()) + ".prefab");
        std::string error;
        ASSERT_FALSE(Scene::CreatePrefab(world, gate, path, error).Prefab.IsNull()) << error << "\n" << Log();
        EXPECT_EQ(TagOf(world, gate), identity);
        const std::string saved = ReadText(path);
        EXPECT_EQ(CountOccurrences(saved, "[entity id=\""), kBars + 1) << saved;
        EXPECT_EQ(CountOccurrences(saved, "[entity id=\"" + bar + "\""), 1u) << saved;
        EXPECT_EQ(CountOccurrences(saved, "[entity id=\"" + bar + "_9\""), 1u) << saved;
        EXPECT_EQ(CountOccurrences(saved, "[entity id=\"" + bar + "_11\""), 1u) << saved;
    }
}

// Placed instances and copies whose root name has 63 characters, the most that a Name holds, take identities of their
// own, for the root and for the member, and a save opens again with all of them.
TEST_F(PrefabLibraryTests, InstancesAndCopiesWithOneLongNameTakeIdentitiesOfTheirOwn)
{
    const GUID gate = Register(Write("Gate.prefab", "[prefab version=1]\n"
                                                    "[entity id=\"root\"]\n"
                                                    "Name.value = \"" + std::string(63, 'g') + "\"\n"
                                                    "[entity id=\"lock\" parent=\"root\"]\n"));
    ECS::World world;
    constexpr std::size_t kInstances = 12;
    for (std::size_t index = 0; index < kInstances / 2; ++index)
    {
        const ECS::EntityHandle root = Scene::PlacePrefab(world, gate, Components::Transform{}, {});
        ASSERT_TRUE(root.IsValid()) << Log();
        const ECS::EntityHandle copy = CopySubtree(world, root);
    }
    std::vector<std::string> identities;
    world.Query<ECS::Read<Components::SceneEntityTag>>().Each(
        [&identities](ECS::EntityHandle, const Components::SceneEntityTag& tag)
        { identities.emplace_back(tag.View()); });
    ASSERT_EQ(identities.size(), kInstances * 2);
    std::sort(identities.begin(), identities.end());
    const auto twice = std::adjacent_find(identities.begin(), identities.end());
    EXPECT_TRUE(twice == identities.end()) << "two entities have the identity " << *twice;

    const std::string saved = SaveLowered(world, "Gates.scene");
    EXPECT_EQ(CountOccurrences(saved, "[prefab id="), kInstances) << saved;
    ECS::World reopened;
    const auto reread = Reload(reopened, EngineCore::GetInstance().GetResolvedAssetRoot() / "Gates.scene");
    ASSERT_TRUE(reread) << reread.Error->message;
    EXPECT_EQ(reopened.GetEntityCount(), kInstances * 2);
}

// The text of an id stays for the life of the process, so a game that copies an instance again and again, each copy with a
// name of its own, gets the ids of the instances that are gone.
TEST_F(PrefabLibraryTests, CopiesTakeTheIdsOfInstancesThatAreGone)
{
    const GUID soldier = Register(Write("Soldier.prefab", kSoldierPrefab));
    ECS::World world;
    ECS::EntityHandle last = Scene::PlacePrefab(world, soldier, Components::Transform{}, {});
    ASSERT_TRUE(last.IsValid()) << Log();
    const std::string first = TagOf(world, last);
    std::set<std::string> ids;
    for (int number = 0; number < 6; ++number)
    {
        const ECS::EntityHandle copy =
            CopySubtree(world, last, std::array<std::string, 1>{std::format("Enemy {}", number)});
        ASSERT_TRUE(copy.IsValid());
        ids.insert(TagOf(world, copy));
        Components::DestroySubtreeImmediate(world, last);
        last = copy;
    }
    EXPECT_EQ(ids, (std::set<std::string>{first, first + "_2"}));
}

// The game destroyed the barrel with the id "crate_2", and the copy of the crate takes that id. A save holds the whole
// world, so its load makes the copy and not the barrel, and the link at the barrel stays empty.
TEST_F(PrefabLibraryTests, ACopyWithTheIdOfADestroyedObjectComesBackFromASaveAsItself)
{
    const GUID crate = Register(Write("Crate.prefab", kCratePrefab));
    Register(Write("Barrel.prefab", kSoldierPrefab));
    ECS::World world;
    const auto readResult = Load(world, "Yard.scene",
                                 "[scene name=\"Yard\" version=1]\n"
                                 "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                 "[resource id=\"barrel\" path=\"Barrel.prefab\"]\n"
                                 "[entity id=\"guard\"]\n"
                                 "PrefabLinkProbe.Target = \"crate_2\"\n"
                                 "[prefab id=\"crate\" source=\"crate\"]\n"
                                 "[prefab id=\"crate_2\" source=\"barrel\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle barrel = FindBySceneId(world, "crate_2");
    ASSERT_EQ(world.GetComponent<PrefabLinkProbe>(FindBySceneId(world, "guard"))->Target, barrel);
    Components::DestroySubtreeImmediate(world, barrel);
    const ECS::EntityHandle copy = CopySubtree(world, FindBySceneId(world, "crate"));
    ASSERT_EQ(TagOf(world, copy), "crate_2");
    world.AddComponentImmediate(FindChild(world, copy), Components::MakeName("Lid of the copy"));

    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    options.writeSimulationTick = true;
    const std::filesystem::path save = EngineCore::GetInstance().GetResolvedAssetRoot() / "Slot1.scene";
    const auto writeResult = Scene::WriteSceneFile(world, save, options);
    ASSERT_TRUE(writeResult) << writeResult.Error->message;
    ECS::World loaded;
    const auto loadResult = Reload(loaded, save);
    ASSERT_TRUE(loadResult) << loadResult.Error->message;
    EXPECT_EQ(loaded.GetEntityCount(), world.GetEntityCount());
    const ECS::EntityHandle loadedCopy = FindBySceneId(loaded, "crate_2");
    const auto* marker = loaded.GetComponent<Components::PrefabInstance>(loadedCopy);
    ASSERT_NE(marker, nullptr) << ReadText(save);
    EXPECT_EQ(marker->Source, crate) << ReadText(save);
    EXPECT_EQ(NameOf(loaded, FindChild(loaded, loadedCopy)), "Lid of the copy");
    EXPECT_FALSE(loaded.GetComponent<PrefabLinkProbe>(FindBySceneId(loaded, "guard"))->Target.IsValid());
}

// A copy is what the original is. An identity would make the copy a placed instance: the world would hold the prefab,
// and a change of the prefab file would reach the copy and not the original.
TEST_F(PrefabLibraryTests, ACopyOfASpawnedObjectIsASpawnedObject)
{
    const GUID soldier = Register(Write("Soldier.prefab", kSoldierPrefab));
    ECS::World barracks;
    const auto readResult = Load(barracks, "Barracks.scene",
                                 "[scene name=\"Barracks\" version=1]\n"
                                 "[entity id=\"spawner\"]\n"
                                 "PrefabSpawnerProbe.Prefab = [path=\"Soldier.prefab\" guid=\"" +
                                     soldier.ToString() + "\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const auto* prefab = m_Library->FindByGuid(soldier);
    ASSERT_NE(prefab, nullptr);
    const std::uint32_t references = m_Library->GetReferenceCount(prefab->Path);
    ECS::World world;
    const ECS::EntityHandle spawned = Scene::SpawnPrefab(world, soldier, Components::Transform{}, {});
    ASSERT_TRUE(spawned.IsValid()) << Log();
    // An object of the scene carries a spawned one: the scene gives the first an identity, and not the second.
    const ECS::EntityHandle truck = CreateNamed(world, "Truck", {});
    world.AddComponentImmediate(truck, Components::MakeSceneEntityTag("truck"));
    world.AddComponentImmediate(Scene::SpawnPrefab(world, soldier, Components::Transform{}, {}),
                                Components::Parent{truck});

    const ECS::EntityHandle copy = CopySubtree(world, spawned);
    const ECS::EntityHandle truckCopy = CopySubtree(world, truck);

    ASSERT_TRUE(copy.IsValid());
    ASSERT_TRUE(truckCopy.IsValid());
    for (const ECS::EntityHandle soldierCopy : {copy, FindChild(world, truckCopy)})
    {
        ASSERT_TRUE(world.HasComponent<Components::PrefabInstance>(soldierCopy));
        EXPECT_EQ(world.GetComponent<Components::PrefabInstance>(soldierCopy)->Source, soldier);
        EXPECT_FALSE(world.HasComponent<Components::SceneEntityTag>(soldierCopy));
        EXPECT_TRUE(FindChild(world, soldierCopy).IsValid()) << "the rifle";
    }
    EXPECT_FALSE(world.HasComponent<Components::SceneEntityTag>(truckCopy)) << "a save gives it one";
    EXPECT_EQ(TagOf(world, truck), "truck");
    EXPECT_EQ(m_Library->GetReferenceCount(prefab->Path), references) << "a world of spawns holds no prefab";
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

    const ECS::EntityHandle copy = CopySubtree(world, root, std::array<std::string, 1>{"Crate (1)"});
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

// A Replace takes nothing from the old file: a comment, an include, a resource or an embed of it would come into the
// new prefab. The text is the one that a create at a free path writes.
TEST_F(PrefabLibraryTests, AReplacedPrefabHasTheTextOfANewOne)
{
    Write("Shared.scene", "[scene name=\"Shared\" version=1]\n");
    const std::string old = "; The first line\n\n[prefab version=1]\n\n[include path=\"Shared.scene\"]\n\n"
                            "; The old mesh\n[resource id=\"old\" path=\"Old.mesh\"]\n\n"
                            "[embed id=\"paint\" type=\"Material\"]\nalbedo = (1, 0, 0)\n\n"
                            "; The root\n[entity id=\"root\"]\n\n; The last line\n";
    const std::filesystem::path replaced = Write("Old/Barrel.prefab", old);
    const GUID guid = Register(replaced);
    const std::filesystem::path fresh = EngineCore::GetInstance().GetResolvedAssetRoot() / "New" / "Barrel.prefab";

    std::string error;
    for (const std::filesystem::path& path : {replaced, fresh})
    {
        ECS::World world;
        const ECS::EntityHandle barrel = CreateNamed(world, "Barrel", {});
        CreateNamed(world, "Hoop", barrel);
        const Scene::CreatedPrefab created =
            Scene::CreatePrefab(world, barrel, path, error, Scene::ExistingPrefabFile::Replace);
        ASSERT_FALSE(created.Prefab.IsNull()) << error;
        if (path == replaced)
        {
            EXPECT_EQ(created.Prefab, guid);
            EXPECT_EQ(created.ReplacedText, old);
        }
        else
            EXPECT_FALSE(created.ReplacedText.has_value());
    }
    EXPECT_EQ(ReadText(replaced), ReadText(fresh));
}

namespace
{
// Denies one allocation of a Replace that is refused after its write, or, with FaultRepeat::Every, that one and each
// later one. The file at `path` keeps the text `old`, with no file beside it, and no std::bad_alloc leaves the call.
void DenyAllocationsOfARefusedReplace(ECS::World& world, ECS::EntityHandle root, const std::filesystem::path& path,
                                      const std::string& old, Memory::Testing::FaultRepeat repeat)
{
    constexpr std::uint32_t kMostAllocations = 20000;
    const std::uint32_t total = CountAllocationsOfAReplace(world, root, path);
    const std::ptrdiff_t files = CountFilesBeside(path);
    bool isDenied = true;
    for (std::uint32_t match = 1; isDenied; match = NextDeniedAllocation(match, total))
    {
        ASSERT_LE(match, kMostAllocations);
        // Its own text, because a text that an earlier call made long has room for the words of the next one.
        std::string error;
        bool threw = false;
        Scene::CreatedPrefab created;
        {
            const Memory::Testing::ScopedAllocationFault fault(0, match, repeat);
            try
            {
                created = Scene::CreatePrefab(world, root, path, error, Scene::ExistingPrefabFile::Replace);
            }
            catch (const std::bad_alloc&)
            {
                threw = true;
            }
            isDenied = fault.Fired();
        }
        ASSERT_FALSE(threw) << "allocation " << match << ": std::bad_alloc left Create Prefab";
        ASSERT_TRUE(created.Prefab.IsNull()) << "allocation " << match;
        ASSERT_TRUE(std::filesystem::exists(path)) << "allocation " << match << ": the old prefab is gone. " << error;
        ASSERT_EQ(ReadText(path), old) << "allocation " << match << ": " << error;
        ASSERT_EQ(CountFilesBeside(path), files) << "allocation " << match << ": " << error;
    }
}

void DenyEachAllocationOfARefusedReplace(ECS::World& world, ECS::EntityHandle root, const std::filesystem::path& path,
                                         const std::string& old)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        return;
    for (const auto repeat : {Memory::Testing::FaultRepeat::Once, Memory::Testing::FaultRepeat::Every})
    {
        SCOPED_TRACE(repeat == Memory::Testing::FaultRepeat::Once ? "one allocation" : "each allocation from one on");
        DenyAllocationsOfARefusedReplace(world, root, path, old, repeat);
    }
}
} // namespace

// The load refuses the written file, here because the prefab holds itself. The old text comes back, also when an
// allocation fails, and the instances and the next one keep the old content.
TEST_F(PrefabLibraryTests, AReplaceThatTheLoadRefusesPutsTheOldTextBack)
{
    const std::filesystem::path cratePath = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(cratePath);
    ECS::World world;
    const ECS::EntityHandle shelf = CreateNamed(world, "Shelf", {});
    ASSERT_TRUE(Scene::PlacePrefab(world, crate, Components::Transform{}, shelf).IsValid()) << Log();
    const std::size_t entities = world.GetEntityCount();

    std::string error;
    EXPECT_TRUE(
        Scene::CreatePrefab(world, shelf, cratePath, error, Scene::ExistingPrefabFile::Replace).Prefab.IsNull());
    EXPECT_NE(error.find("does not load"), std::string::npos) << error;
    EXPECT_EQ(error.find("did not come back"), std::string::npos) << error;
    EXPECT_EQ(ReadText(cratePath), kCratePrefab);
    DenyEachAllocationOfARefusedReplace(world, shelf, cratePath, std::string(kCratePrefab));
    EXPECT_EQ(world.GetEntityCount(), entities);
    ASSERT_NE(m_Library->FindByGuid(crate), nullptr);
    EXPECT_EQ(m_Library->FindByGuid(crate)->Addresses.size(), 3u);
}

// The project does not import its root folder "Generated", so a Replace there gets no GUID after the write. The old text
// comes back, also when an allocation fails.
TEST_F(PrefabLibraryTests, AReplaceInAFolderThatIsNotImportedPutsTheOldTextBack)
{
    const std::filesystem::path generated = Write("Generated/Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle barrel = CreateNamed(world, "Barrel", {});

    std::string error;
    EXPECT_TRUE(
        Scene::CreatePrefab(world, barrel, generated, error, Scene::ExistingPrefabFile::Replace).Prefab.IsNull());
    EXPECT_NE(error.find("outside the project's assets"), std::string::npos) << error;
    ASSERT_TRUE(std::filesystem::exists(generated));
    EXPECT_EQ(ReadText(generated), kCratePrefab);

    // The refusal rebuilds the templates of the file only in a library that holds a prefab.
    ASSERT_TRUE(Scene::PlacePrefab(world, Register(Write("Crate.prefab", kCratePrefab)), Components::Transform{}, {})
                    .IsValid())
        << Log();
    DenyEachAllocationOfARefusedReplace(world, barrel, generated, std::string(kCratePrefab));
}

// A rebuild that fails adds each file that the prefab waits for to Files and its GUID to FileAssets, which the next
// rebuild reads as pairs. The lists keep one length when an allocation fails between them.
TEST_F(PrefabLibraryTests, ARebuildWhoseAllocationFailsKeepsAGuidForEachFileThatThePrefabWaitsFor)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    constexpr std::uint32_t kMostAllocations = 20000;
    const std::filesystem::path path = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(path);
    ECS::World world;
    ASSERT_TRUE(Scene::PlacePrefab(world, crate, Components::Transform{}, {}).IsValid()) << Log();

    bool isDenied = true;
    std::size_t files = 0;
    for (std::uint32_t match = 1; isDenied; ++match)
    {
        ASSERT_LE(match, kMostAllocations);
        // Another name in each call, because a file that the lists have is not added again.
        Write("Crate.prefab", std::format("[prefab version=1]\n[resource id=\"missing\" path=\"Missing{}.prefab\"]\n"
                                          "[entity id=\"root\"]\n"
                                          "[prefab id=\"part\" parent=\"root\" source=\"missing\"]\n",
                                          match));
        {
            const Memory::Testing::ScopedAllocationFault fault(0, match, Memory::Testing::FaultRepeat::Once);
            try
            {
                m_Library->RebuildFiles(std::span(&path, 1));
            }
            catch (const std::bad_alloc&)
            {
            }
            isDenied = fault.Fired();
        }
        const Scene::PrefabTemplate* prefab = m_Library->FindByGuid(crate);
        ASSERT_NE(prefab, nullptr) << "allocation " << match;
        files = prefab->Files.size();
        ASSERT_EQ(prefab->FileAssets.size(), files) << "allocation " << match;
    }
    EXPECT_GT(files, 1u) << "the prefab does not wait for a missing file";
}

namespace
{
// The watching service runs while this lives.
struct WatchingScope
{
    WatchingScope() { (void)FileWatchingService::GetInstance().StartWatching(); }
    ~WatchingScope() { FileWatchingService::GetInstance().StopWatching(); }
};

// Updates `manager`, as the editor's frame does, until `reached` is true. False after 30 s.
bool UpdateUntil(AssetManager& manager, FunctionRef<bool()> reached)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!reached() && std::chrono::steady_clock::now() < deadline)
    {
        manager.Update();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return reached();
}
} // namespace

// Another program renames the prefab after a Replace, refused or not. The watcher takes a file that it does not know for
// a new one, so the prefab keeps its GUID only while the watcher knows the file at the path.
TEST_F(PrefabLibraryTests, APrefabKeepsItsGuidWhenAnotherProgramRenamesItAfterAReplace)
{
    const std::filesystem::path assets = EngineCore::GetInstance().GetResolvedAssetRoot();
    AssetManager& manager = EngineCore::GetInstance().GetAssetManager();
    const std::filesystem::path refusedAtOnce = Write("AtOnce.prefab", kCratePrefab);
    const std::filesystem::path refusedLate = Write("Late.prefab", kCratePrefab);
    const std::filesystem::path done = Write("Done.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle shelf = CreateNamed(world, "Shelf", {});
    const ECS::EntityHandle placed = Scene::PlacePrefab(world, Register(refusedLate), Components::Transform{}, shelf);
    ASSERT_TRUE(placed.IsValid()) << Log();
    const GUID guids[] = {Register(refusedAtOnce), Register(refusedLate), Register(done)};

    manager.SetHotReloadEnabled(true);
    const WatchingScope watching;
    ASSERT_TRUE(::TestUtils::WaitUntilWatchingIsArmed(assets)) << "no watcher reports the assets";

    std::string error;
    constexpr auto kReplace = Scene::ExistingPrefabFile::Replace;
    {
        const ::TestUtils::FileEventWitness lateWrite(assets, refusedLate);
        const ::TestUtils::FileEventWitness doneWrite(assets, done);
        EXPECT_TRUE(Scene::CreatePrefab(world, placed, refusedAtOnce, error, kReplace).Prefab.IsNull());
        EXPECT_TRUE(Scene::CreatePrefab(world, shelf, refusedLate, error, kReplace).Prefab.IsNull());
        EXPECT_EQ(Scene::CreatePrefab(world, CreateNamed(world, "Barrel", {}), done, error, kReplace).Prefab, guids[2])
            << error;
#ifdef _WIN32
        constexpr int kLateWrites = 1; // the watcher can hold it longer than the write of `done`; the checks need both
#else
        constexpr int kLateWrites = 0; // macOS reports nothing for a file that a refused Replace puts back
#endif
        ASSERT_TRUE(UpdateUntil(manager, [&] { return lateWrite.Count() >= kLateWrites && doneWrite.Count() > 0; }))
            << "the watcher did not report the writes";
    }

    const std::filesystem::path files[] = {refusedAtOnce, refusedLate, done};
    for (std::size_t index = 0; index < std::size(files); ++index)
    {
        const std::filesystem::path renamed = files[index].parent_path() / ("Renamed" + files[index].filename().string());
        std::filesystem::rename(files[index], renamed);
        EXPECT_TRUE(UpdateUntil(manager, [&] { return !manager.GetRegistry().GetAssetGUID(renamed).IsNull(); }))
            << renamed;
        EXPECT_EQ(manager.GetRegistry().GetAssetGUID(renamed), guids[index]) << renamed;
    }
}

// Another program renames a prefab, moves another one and renames the folder of a third while their scene is open.
TEST_F(PrefabLibraryTests, PrefabsThatAnotherProgramMovesStillChangeTheirInstances)
{
    struct
    {
        const char* Id;
        const char* File;
        const char* From;
        const char* To;
        const char* MovedFile;
    } const moves[] = {{"renamed", "Crate.prefab", "Crate.prefab", "Box.prefab", "Box.prefab"},
                       {"moved", "Barrel.prefab", "Barrel.prefab", "Yard/Barrel.prefab", "Yard/Barrel.prefab"},
                       {"in_folder", "Props/Cart.prefab", "Props", "Harbor", "Harbor/Cart.prefab"}};
    const std::filesystem::path assets = EngineCore::GetInstance().GetResolvedAssetRoot();
    AssetManager& manager = EngineCore::GetInstance().GetAssetManager();
    std::filesystem::create_directories(assets / "Yard");
    std::string scene = "[scene name=\"Moves\" version=1]\n";
    for (const auto& move : moves)
    {
        const std::string guid = Register(Write(move.File, kCratePrefab)).ToString();
        scene += std::format("[resource id=\"{0}\" path=\"{1}\" guid=\"{2}\"]\n[prefab id=\"{0}\" source=\"{0}\"]\n",
                             move.Id, move.File, guid);
    }
    ECS::World world;
    ASSERT_TRUE(Load(world, "Moves.scene", scene));

    manager.SetHotReloadEnabled(true);
    const WatchingScope watching;
    ASSERT_TRUE(::TestUtils::WaitUntilWatchingIsArmed(assets)) << "no watcher reports the assets";
    for (const auto& move : moves)
        std::filesystem::rename(assets / move.From, assets / move.To);
    for (const auto& move : moves)
    {
        ASSERT_TRUE(UpdateUntil(
            manager, [&] { return manager.GetRegistry().IsAssetRegistered(assets / move.MovedFile); }))
            << move.MovedFile;
        Write(move.MovedFile, std::format("[prefab version=1]\n[entity id=\"root\"]\n"
                                          "[entity id=\"lid\" parent=\"root\"]\nName.value = \"{}\"\n",
                                          move.MovedFile));
        EXPECT_TRUE(UpdateUntil(
            manager, [&] { return NameOf(world, FindLoadedLid(world, move.Id)) == move.MovedFile; }))
            << move.MovedFile;
    }
}

#ifndef _WIN32
// The disk takes only a part of the new prefab. The old file stays whole, and the error names the cause.
TEST_F(PrefabLibraryTests, AReplaceThatCannotWriteKeepsTheOldFile)
{
    const std::filesystem::path cratePath = Write("Crate.prefab", kCratePrefab);
    ECS::World world;
    const ECS::EntityHandle barrel = CreateNamed(world, "Barrel", {});

    std::string error;
    {
        const GameEngine::TestUtils::ScopedFileSizeLimit limit(16);
        EXPECT_TRUE(
            Scene::CreatePrefab(world, barrel, cratePath, error, Scene::ExistingPrefabFile::Replace).Prefab.IsNull());
    }
    EXPECT_NE(error.find(std::generic_category().message(EFBIG)), std::string::npos) << error;
    ASSERT_TRUE(std::filesystem::exists(cratePath));
    EXPECT_EQ(ReadText(cratePath), kCratePrefab);
    EXPECT_EQ(world.GetComponent<Components::PrefabInstance>(barrel), nullptr);
}

// The disk takes the new prefab, the load refuses it, and the disk has no room to write the longer old text again. The
// old prefab comes back, because no byte of it is written.
TEST_F(PrefabLibraryTests, ARefusedReplaceNeedsNoRoomOnTheDiskForTheOldPrefab)
{
    constexpr std::size_t kLimit = 16 * 1024;
    const std::string old = std::string(kCratePrefab) + "; " + std::string(2 * kLimit, 'x') + "\n";
    const std::filesystem::path cratePath = Write("Crate.prefab", old);
    const GUID crate = Register(cratePath);
    ECS::World world;
    const ECS::EntityHandle shelf = CreateNamed(world, "Shelf", {});
    ASSERT_TRUE(Scene::PlacePrefab(world, crate, Components::Transform{}, shelf).IsValid()) << Log();

    std::string error;
    {
        const GameEngine::TestUtils::ScopedFileSizeLimit limit(kLimit);
        EXPECT_TRUE(
            Scene::CreatePrefab(world, shelf, cratePath, error, Scene::ExistingPrefabFile::Replace).Prefab.IsNull());
    }
    EXPECT_NE(error.find("does not load"), std::string::npos) << error;
    EXPECT_EQ(ReadText(cratePath), old);
}
#endif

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

// A scene can keep thousands of components of one module: the log gets one line for each type, with the count.
TEST_F(PrefabLibraryTests, TheKeptComponentsOfOneTypeGetOneLogLineWithTheirCount)
{
    ECS::World world;
    const auto readResult = Load(world, "LateLanterns.scene",
                                 "[scene name=\"LateLanterns\" version=1]\n"
                                 "[entity id=\"first\"]\n"
                                 "LateLanternProbe.Value = 1\n"
                                 "[entity id=\"second\"]\n"
                                 "LateLanternProbe.Value = 2\n"
                                 "[entity id=\"third\"]\n"
                                 "LateLanternProbe.Value = 3\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    RegisterLateProbe<LateLanternProbe>("LateLanternProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 3u) << Log();
    EXPECT_EQ(CountLines("applied kept component 'LateLanternProbe'"), 1u) << Log();
    EXPECT_EQ(CountLines("applied kept component 'LateLanternProbe' now that its type is registered (entities: 3)"), 1u) << Log();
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
    EXPECT_EQ(CountLines("on 'counter' does not fit the component"), 1u) << Log();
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

// A line of a prefab could not be read, and the scene overrides its field with the value that the load left there. A
// save keeps the override: the prefab's line does not take its place.
TEST_F(PrefabLibraryTests, ASaveKeepsAnOverrideWithTheValueThatAnUnreadPrefabLineLeft)
{
    Register(Write("Pasture.prefab", "[prefab version=1]\n"
                                     "[entity id=\"root\"]\n"
                                     "[entity id=\"fence\" parent=\"root\"]\n"
                                     "SplineFence.SpanGrade = Cantilevered\n"));
    ECS::World world;
    const auto readResult = Load(world, "Farm.scene",
                                 "[scene name=\"Farm\" version=1]\n"
                                 "[resource id=\"pasture\" path=\"Pasture.prefab\"]\n"
                                 "[prefab id=\"pasture\" source=\"pasture\"]\n"
                                 "fence/SplineFence.SpanGrade = Racked\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_EQ(readResult.Degradation.skips.size(), 1u) << Log();

    const std::string saved = SaveLowered(world, "FarmSaved.scene");

    EXPECT_EQ(CountOccurrences(saved, "fence/splinefence.spangrade = racked\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "cantilevered"), 0u) << saved;
}

// Rounding is no edit and no override. The scene turns a part whose scale line in the prefab could not be read, and the
// turn rounds the scale of 1 to 0.99999994: a save writes no scale for the part, so the part follows the prefab when
// somebody corrects the line there.
TEST_F(PrefabLibraryTests, ATurnedPartWithAnUnreadScaleLineGetsNoScaleOverride)
{
    Register(Write("Crane.prefab", "[prefab version=1]\n"
                                   "[entity id=\"root\"]\n"
                                   "[entity id=\"arm\" parent=\"root\"]\n"
                                   "Transform.scale = (2, oops, 2)\n"));
    ECS::World world;
    const auto readResult = Load(world, "Harbor.scene",
                                 "[scene name=\"Harbor\" version=1]\n"
                                 "[resource id=\"crane\" path=\"Crane.prefab\"]\n"
                                 "[prefab id=\"crane\" source=\"crane\"]\n"
                                 "arm/Transform.rotation = (0, 0.30070582, 0, 0.95371693)\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_EQ(readResult.Degradation.skips.size(), 1u) << Log();
    const auto* arm = world.GetComponent<Components::Transform>(readResult.Degradation.skips[0].entityHandle);
    ASSERT_NE(arm, nullptr);
    ASSERT_NE(arm->GetScale().x, 1.0f) << "precondition: the turn rounds the scale";

    const std::string saved = SaveLowered(world, "HarborSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "arm/transform.rotation"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "arm/transform.scale"), 0u) << saved;
}

// The rotation of a Transform is computed from its basis too: a new scale moves the last digits of the rotation, and at
// a half turn it can change all four signs, which is the same rotation. A save keeps the refused rotation line of the
// instance. A small turn takes its place.
TEST_F(PrefabLibraryTests, AScaleThatRoundsTheRotationLeavesTheKeptRotationLine)
{
    struct Pose
    {
        std::string Prefab;
        const char* Rotation;
        Mathematics::Vector3 Scale;
        bool ChangesTheSigns;
    };
    const Pose poses[] = {
        {"Crane.prefab", "(0.1, 0.1, 0.35, 0.92601293)", {3.0f, 0.7f, 1.3f}, false},
        {"Derrick.prefab", "(0.6, -0.6, 0.52915026, 0)", {0.5f, 0.5f, 0.5f}, true}};
    for (const Pose& pose : poses)
    {
        SCOPED_TRACE(pose.Rotation);
        Register(Write(pose.Prefab, std::string("[prefab version=1]\n"
                                                "[entity id=\"root\"]\n"
                                                "[entity id=\"arm\" parent=\"root\"]\n"
                                                "Transform.rotation = ") +
                                        pose.Rotation + "\n"));
        ECS::World world;
        const auto readResult = Load(world, "Harbor.scene",
                                     std::string("[scene name=\"Harbor\" version=1]\n") +
                                     "[resource id=\"crane\" path=\"" + pose.Prefab + "\"]\n"
                                     "[prefab id=\"crane\" source=\"crane\"]\n"
                                     "arm/Transform.rotation = (0, 90, 0)\n");
        ASSERT_TRUE(readResult) << readResult.Error->message;
        ASSERT_EQ(readResult.Degradation.skips.size(), 1u) << Log();
        const ECS::EntityHandle part = readResult.Degradation.skips[0].entityHandle;
        auto* arm = world.GetComponentForWrite<Components::Transform>(part);
        ASSERT_NE(arm, nullptr);
        const Mathematics::Quaternion loaded = arm->GetRotation();

        *arm = Components::Transform::FromTRS(arm->Position, loaded, pose.Scale);
        ASSERT_NE(arm->GetRotation().GetGLM(), loaded.GetGLM()) << "precondition: the scale rounds the rotation";
        ASSERT_EQ(glm::dot(arm->GetRotation().GetGLM(), loaded.GetGLM()) < 0.0f, pose.ChangesTheSigns);
        const std::string scaled = SaveLowered(world, "HarborScaled.scene");
        EXPECT_EQ(CountOccurrences(scaled, "arm/transform.rotation = (0, 90, 0)\n"), 1u) << scaled;

        const auto turn = Mathematics::Quaternion::FromAxisAngle({0.0f, 1.0f, 0.0f}, Mathematics::ToRadians(0.01f));
        // The first save gave the part a place in the hierarchy, so its components moved.
        arm = world.GetComponentForWrite<Components::Transform>(part);
        ASSERT_NE(arm, nullptr);
        *arm = Components::Transform::FromTRS(arm->Position, loaded * turn, pose.Scale);
        const std::string turned = SaveLowered(world, "HarborTurned.scene");
        EXPECT_EQ(CountOccurrences(turned, "(0, 90, 0)"), 0u) << turned;
    }
}

// An instance gives a component to a part of the prefab, and the only line of the component could not be read. The load
// adds the component with its defaults, and a save writes the line back.
TEST_F(PrefabLibraryTests, ARefusedOverrideOfAComponentThatThePartLacksIsSavedAsWritten)
{
    Register(Write("Crane.prefab", "[prefab version=1]\n"
                                   "[entity id=\"root\"]\n"
                                   "[entity id=\"arm\" parent=\"root\"]\n"
                                   "Transform.position = (0, 2, 0)\n"));
    ECS::World world;
    const auto readResult = Load(world, "Harbor.scene",
                                 "[scene name=\"Harbor\" version=1]\n"
                                 "[resource id=\"crane\" path=\"Crane.prefab\"]\n"
                                 "[prefab id=\"crane\" source=\"crane\"]\n"
                                 "arm/Light.type = Bogus\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(readResult.Degradation.DroppedCount(), 0u) << Log();
    EXPECT_EQ(Scene::OutstandingSkipCount(world, readResult.Degradation), 1u);

    const std::string saved = SaveLowered(world, "HarborSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "arm/light.type = bogus\n"), 1u) << saved;
}

// The part has the component, and the ECS registers it with no table of fields. A save compares the lines of the part
// with those of the prefab: it writes the refused line back, and no other line of the component.
TEST_F(PrefabLibraryTests, ARefusedOverrideOfAComponentWithNoFieldTableIsSavedAsWritten)
{
    Register(Write("Crane.prefab", "[prefab version=1]\n"
                                   "[entity id=\"root\"]\n"
                                   "[entity id=\"arm\" parent=\"root\"]\n"
                                   "BoxColliderShape.halfExtents = (2, 3, 4)\n"));
    ECS::World world;
    const auto readResult = Load(world, "Harbor.scene",
                                 "[scene name=\"Harbor\" version=1]\n"
                                 "[resource id=\"crane\" path=\"Crane.prefab\"]\n"
                                 "[prefab id=\"crane\" source=\"crane\"]\n"
                                 "arm/BoxColliderShape.halfExtents = (1, oops, 1)\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(readResult.Degradation.DroppedCount(), 0u) << Log();

    const std::string saved = SaveLowered(world, "HarborSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "arm/boxcollidershape.halfextents = (1, oops, 1)\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "arm/"), 1u) << saved;
}

// A scene has the optical depth of a sky only for the preset Custom. The lines of a part do not: a save compares each
// field with the prefab. So a refused preset takes the depth out of a scene, but not out of an instance.
TEST_F(PrefabLibraryTests, ARefusedOverrideTakesNoOtherOverrideWithItThatASaveCompares)
{
    Register(Write("Sky.prefab", "[prefab version=1]\n"
                                 "[entity id=\"root\"]\n"
                                 "[entity id=\"air\" parent=\"root\"]\n"
                                 "SkyEnvironment.Mode = 0\n"));
    ECS::World world;
    const auto readResult = Load(world, "Harbor.scene",
                                 "[scene name=\"Harbor\" version=1]\n"
                                 "[resource id=\"sky\" path=\"Sky.prefab\"]\n"
                                 "[prefab id=\"sky\" source=\"sky\"]\n"
                                 "air/SkyEnvironment.AerosolPreset = NoSuchPreset\n"
                                 "air/SkyEnvironment.AerosolOpticalDepth = 0.75\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(readResult.Degradation.skips.size(), 1u) << Log();
    EXPECT_EQ(readResult.Degradation.DroppedCount(), 0u) << Log();

    const std::string saved = SaveLowered(world, "HarborSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "air/skyenvironment.aerosolpreset = nosuchpreset\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "air/skyenvironment.aerosolopticaldepth = 0.75\n"), 1u) << saved;
}

// The prefab lost two surface rules, and the scene still has an override of the third. A rule with no condition covers
// the terrain, so the override adds no rule to the instance.
TEST_F(PrefabLibraryTests, AnOverrideOfASurfaceRuleThatThePrefabLostAddsNoRule)
{
    Register(Write("Hill.prefab", "[prefab version=1]\n"
                                  "[entity id=\"root\"]\n"
                                  "[entity id=\"ground\" parent=\"root\"]\n"
                                  "TerrainSurfaceRulesEffect.ruleCount = 1\n"
                                  "TerrainSurfaceRulesEffect.rule0.material = 1\n"
                                  "TerrainSurfaceRulesEffect.rule0.conditionCount = 1\n"
                                  "TerrainSurfaceRulesEffect.rule0.condition0.min = 10\n"));
    for (const char* override : {"rule2.strength = 0.5", "rule0.condition2.min = 5"})
    {
        SCOPED_TRACE(override);
        ECS::World world;
        const auto readResult = Load(world, "Harbor.scene",
                                     std::string("[scene name=\"Harbor\" version=1]\n"
                                                 "[resource id=\"hill\" path=\"Hill.prefab\"]\n"
                                                 "[prefab id=\"hill\" source=\"hill\"]\n"
                                                 "ground/TerrainSurfaceRulesEffect.") + override + "\n");
        ASSERT_TRUE(readResult) << readResult.Error->message;
        const std::string saved = SaveLowered(world, "HarborSaved.scene");
        EXPECT_EQ(CountOccurrences(saved, "terrainsurfaceruleseffect."), 0u) << saved;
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

// A prefab's kept line whose value the arrived field refuses rebuilds the template once, at the reload that
// adds the field: the rebuilt template keeps the line for the save only, so a later apply rebuilds nothing.
TEST_F(PrefabLibraryTests, APrefabLineWhoseValueTheArrivedFieldRefusesRebuildsTheTemplateOnce)
{
    const std::string name = "SwapRefusedTowerProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    const GUID tower = Register(Write("SwapRefusedTower.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                                 "SwapRefusedTowerProbe.Count = 1\n"
                                                                 "SwapRefusedTowerProbe.Speed = fast\n"));
    ECS::World world;
    ASSERT_TRUE(Scene::PlacePrefab(world, tower, Components::Transform{}, {}).IsValid()) << Log();

    ReloadModuleComponent(world, type, name, {"Count", "Speed"});
    const Scene::PrefabTemplate* rebuilt = m_Library->FindByGuid(tower);
    ASSERT_NE(rebuilt, nullptr);
    (void)Scene::ResolveKeptComponents(world);
    EXPECT_EQ(m_Library->FindByGuid(tower), rebuilt) << "a later apply rebuilds nothing\n" << Log();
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

// When the prefab and the instance both hold a line for a field that the component does not have yet, the
// instance's line wins at the reload that adds the field, and a save writes it once.
TEST_F(PrefabLibraryTests, AnInstanceLineAndAPrefabLineForAMissingFieldGiveTheInstanceValueAtTheReload)
{
    const std::string name = "SwapBothProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    Register(Write("SwapBoth.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                      "SwapBothProbe.Count = 3\nSwapBothProbe.Speed = 7\n"));
    ECS::World world;
    const auto readResult = Load(world, "SwapBoth.scene",
                                 "[scene name=\"SwapBoth\" version=1]\n"
                                 "[resource id=\"both\" path=\"SwapBoth.prefab\"]\n"
                                 "[prefab id=\"both\" source=\"both\"]\n"
                                 "SwapBothProbe.Speed = 9\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle both = FindBySceneId(world, "both");
    ASSERT_TRUE(both.IsValid());

    ReloadModuleComponent(world, type, name, {"Count", "Speed"});
    EXPECT_EQ(ModuleField(world, both, type, 1), 9) << Log();
    const std::string saved = SaveLowered(world, "SwapBothSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "swapbothprobe.speed = "), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "swapbothprobe.speed = 9\n"), 1u) << saved;
}

// The fields that a reload gives a module component: Count, then the entity field Target.
std::vector<ECS::FieldInfo> CountAndTargetFields()
{
    return {ECS::FieldInfo{"Count", 0, sizeof(std::int32_t), ECS::FieldTypeId::Int32},
            ECS::FieldInfo{"Target", sizeof(std::int32_t), sizeof(ECS::EntityHandle), ECS::FieldTypeId::EntityHandle}};
}

// The entity field Target, at byte `offset` of the component `type` of `entity`; invalid when it cannot be read.
ECS::EntityHandle TargetOf(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId type,
                           std::size_t offset = sizeof(std::int32_t))
{
    std::vector<std::uint8_t> bytes;
    ECS::EntityHandle target{};
    if (world.CaptureComponentBytes(entity, type, bytes) && bytes.size() >= offset + sizeof(target))
        std::memcpy(&target, bytes.data() + offset, sizeof(target));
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

// The same for the object of a subscene, which the load places after the lines of the scene.
TEST_F(PrefabLibraryTests, AnEntityFieldLineNamesTheObjectOfASubsceneWhenAModuleReloadAddsTheField)
{
    const std::string name = "SwapSubsceneLinkProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    Write("Village.scene", "[scene name=\"Village\" version=1]\n[entity id=\"gate\"]\n");
    ECS::World world;
    const auto readResult = Load(world, "SwapSubsceneLink.scene",
                                 "[scene name=\"SwapSubsceneLink\" version=1]\n"
                                 "[resource id=\"village\" path=\"Village.scene\"]\n"
                                 "[entity id=\"lever\"]\n"
                                 "SwapSubsceneLinkProbe.Count = 1\n"
                                 "SwapSubsceneLinkProbe.Target = \"village.gate\"\n"
                                 "[subscene id=\"village\" source=\"village\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle gate = FindBySceneId(world, "village.gate");
    ASSERT_TRUE(gate.IsValid());

    ReloadModuleLayout(world, type, name, CountAndTargetFields());
    EXPECT_EQ(TargetOf(world, FindBySceneId(world, "lever"), type), gate) << Log();
}

// No loaded module has the two fields, so nothing says that one line is a link and the other one a text. Each save and a
// prefab write both as they are, whatever happens to the subscene. The field of the link comes last: no object has the
// id, and the save writes the line back, as the log says.
TEST_F(PrefabLibraryTests, ALineThatWaitsForItsFieldIsNoLinkIntoASubscene)
{
    const std::string name = "SwapWaitingLinkProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    Write("Village.scene", "[scene name=\"Village\" version=1]\n[entity id=\"gate\"]\n");
    const std::string lines = "SwapWaitingLinkProbe.Count = 1\n"
                              "SwapWaitingLinkProbe.Target = \"village.wall\"\n"
                              "SwapWaitingLinkProbe.Title = \"village.intro\"\n";
    ECS::World world;
    const auto readResult = Load(world, "Town.scene",
                                 "[scene name=\"Town\" version=1]\n"
                                 "[resource id=\"village\" path=\"Village.scene\"]\n"
                                 "[entity id=\"guard\"]\n" + lines + "[entity id=\"sign\"]\n" + lines +
                                     "[subscene id=\"village\" source=\"village\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const auto expectBothLines = [](const std::string& text)
    {
        EXPECT_EQ(CountOccurrences(text, "swapwaitinglinkprobe.target = \"village.wall\"\n"), 1u) << text;
        EXPECT_EQ(CountOccurrences(text, "swapwaitinglinkprobe.title = \"village.intro\"\n"), 1u) << text;
    };

    const ECS::EntityHandle sign = FindBySceneId(world, "sign");
    const std::filesystem::path prefab = EngineCore::GetInstance().GetResolvedAssetRoot() / "Sign.prefab";
    std::string error;
    ASSERT_FALSE(Scene::CreatePrefab(world, sign, prefab, error).Prefab.IsNull()) << error;
    expectBothLines(ToLowerAscii(ReadText(prefab)));
    world.DestroyEntityImmediate(sign);

    const ECS::EntityHandle village = FindBySceneId(world, "village");
    const ECS::EntityHandle gate = FindBySceneId(world, "village.gate");
    world.AddComponentImmediate(village, Components::MakeSceneEntityTag("fort"));
    world.AddComponentImmediate(gate, Components::MakeSceneEntityTag("fort.gate"));
    const std::string renamed = SaveLowered(world, "TownRenamed.scene");
    EXPECT_EQ(CountOccurrences(renamed, "[subscene id=\"fort\""), 1u) << renamed;
    expectBothLines(renamed);

    world.DestroyEntityImmediate(gate);
    world.DestroyEntityImmediate(village);
    expectBothLines(SaveLowered(world, "TownRemoved.scene"));

    ReloadModuleLayout(world, type, name, CountAndTargetFields());
    EXPECT_EQ(CountLines("a save writes it back as written"), 1u) << Log();
    expectBothLines(SaveLowered(world, "TownReloaded.scene"));
}

// A reload takes the field of a kept link away, and the next one brings it back. The link follows its subscene to a new
// id before the first reload and after the second one.
TEST_F(PrefabLibraryTests, AKeptLinkKnowsItsSubsceneWhenItsFieldLeavesAndComesBack)
{
    const std::string name = "SwapReturningLinkProbe";
    const ECS::ComponentTypeId type = RegisterComponentOf("SwapGame", name, CountAndTargetFields());
    Write("Village.scene", "[scene name=\"Village\" version=1]\n[entity id=\"gate\"]\n");
    ECS::World world;
    const auto readResult = Load(world, "Town.scene",
                                 "[scene name=\"Town\" version=1]\n"
                                 "[resource id=\"village\" path=\"Village.scene\"]\n"
                                 "[entity id=\"guard\"]\n"
                                 "SwapReturningLinkProbe.Count = 1\n"
                                 "SwapReturningLinkProbe.Target = \"village.wall\"\n"
                                 "[subscene id=\"village\" source=\"village\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    const auto rename = [&world, village = FindBySceneId(world, "village"),
                         gate = FindBySceneId(world, "village.gate")](const std::string& id)
    {
        world.AddComponentImmediate(village, Components::MakeSceneEntityTag(id));
        world.AddComponentImmediate(gate, Components::MakeSceneEntityTag(id + ".gate"));
    };
    rename("fort");
    ReloadModuleComponent(world, type, name, {"Count"});
    ReloadModuleLayout(world, type, name, CountAndTargetFields());
    rename("castle");
    const std::string saved = SaveLowered(world, "TownSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "swapreturninglinkprobe.target = \"castle.wall\"\n"), 1u) << saved << Log();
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
    EXPECT_EQ(CountLines("names the entity 'nowhere'. No object had the id 'nowhere'"), 1u) << Log();
    for (const char* file : {"SwapDanglingSaved.scene", "SwapDanglingSavedAgain.scene"})
    {
        const std::string saved = SaveLowered(world, file);
        EXPECT_EQ(CountOccurrences(saved, "swapdanglingprobe.target = \"nowhere\"\n"), 1u) << saved;
    }
}

// 32-bit integer fields named `names`, then the entity field Target.
std::vector<ECS::FieldInfo> TargetAfterInt32Fields(std::initializer_list<std::string_view> names)
{
    std::vector<ECS::FieldInfo> table = Int32Fields(names);
    table.push_back(ECS::FieldInfo{"Target", static_cast<std::uint32_t>(LayoutSize(table)), sizeof(ECS::EntityHandle),
                                   ECS::FieldTypeId::EntityHandle});
    return table;
}

// The entity field Target, then 32-bit integer fields named `names`: field i is ModuleField index
// kFirstFieldAfterTarget + i.
constexpr std::size_t kFirstFieldAfterTarget = sizeof(ECS::EntityHandle) / sizeof(std::int32_t);
std::vector<ECS::FieldInfo> TargetBeforeInt32Fields(std::initializer_list<std::string_view> names)
{
    std::vector<ECS::FieldInfo> table = Int32Fields(names);
    for (ECS::FieldInfo& field : table)
        field.Offset += sizeof(ECS::EntityHandle);
    table.insert(table.begin(),
                 ECS::FieldInfo{"Target", 0, sizeof(ECS::EntityHandle), ECS::FieldTypeId::EntityHandle});
    return table;
}

// An instance placed after a module reload that moved an entity field of its prefab's component holds
// every authored value, its entity field names its own member, and a save writes no override.
TEST_F(PrefabLibraryTests, AnInstancePlacedAfterAReloadThatMovesAnEntityFieldHoldsEveryAuthoredValue)
{
    const std::string name = "SwapMovedLinkProbe";
    const ECS::ComponentTypeId type =
        RegisterComponentOf("SwapGame", name, TargetAfterInt32Fields({"A", "B", "C", "D"}));
    Write("SwapMovedLink.prefab", "[prefab version=1]\n"
                                  "[entity id=\"root\"]\n"
                                  "SwapMovedLinkProbe.A = 11\n"
                                  "SwapMovedLinkProbe.B = 22\n"
                                  "SwapMovedLinkProbe.C = 33\n"
                                  "SwapMovedLinkProbe.D = 44\n"
                                  "SwapMovedLinkProbe.Target = \"door\"\n"
                                  "[entity id=\"door\" parent=\"root\"]\n");
    constexpr std::string_view kScene = "[scene name=\"SwapMovedLink\" version=1]\n"
                                        "[resource id=\"unit\" path=\"SwapMovedLink.prefab\"]\n"
                                        "[prefab id=\"unit\" source=\"unit\"]\n";
    ECS::World open;
    const auto beforeReload = Load(open, "SwapMovedLink.scene", kScene);
    ASSERT_TRUE(beforeReload) << beforeReload.Error->message;

    ReloadModuleLayout(open, type, name, TargetBeforeInt32Fields({"A", "B", "C", "D"}));
    ECS::World placed;
    const auto afterReload = Load(placed, "SwapMovedLink.scene", kScene);
    ASSERT_TRUE(afterReload) << afterReload.Error->message;

    const ECS::EntityHandle unit = FindBySceneId(placed, "unit");
    const ECS::EntityHandle door = FindBySceneId(placed, "unit.door");
    ASSERT_TRUE(door.IsValid());
    EXPECT_EQ(TargetOf(placed, unit, type, 0), door);
    for (std::size_t field = 0; field < 4; ++field)
        EXPECT_EQ(ModuleField(placed, unit, type, kFirstFieldAfterTarget + field), 11 * static_cast<std::int32_t>(field + 1));
    const std::string saved = SaveLowered(placed, "SwapMovedLinkSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "swapmovedlinkprobe."), 0u) << saved;
}

// A spawn right after a reload that made a component smaller, before the reload's kept lines apply, writes
// inside each member's own component: every member holds its authored value and names its own member.
TEST_F(PrefabLibraryTests, ASpawnAfterAReloadShrinksAComponentKeepsTheValuesOfEveryMember)
{
    const std::string name = "SwapSmallerLinkProbe";
    const ECS::ComponentTypeId type =
        RegisterComponentOf("SwapGame", name, TargetAfterInt32Fields({"A", "B", "C", "D"}));
    const GUID prefab = Register(Write("SwapSmallerLink.prefab", "[prefab version=1]\n"
                                                                 "[entity id=\"root\"]\n"
                                                                 "SwapSmallerLinkProbe.A = 11\n"
                                                                 "SwapSmallerLinkProbe.Target = \"buddy\"\n"
                                                                 "[entity id=\"buddy\" parent=\"root\"]\n"
                                                                 "SwapSmallerLinkProbe.A = 77\n"
                                                                 "SwapSmallerLinkProbe.Target = \"third\"\n"
                                                                 "[entity id=\"third\" parent=\"root\"]\n"
                                                                 "SwapSmallerLinkProbe.A = 88\n"
                                                                 "SwapSmallerLinkProbe.Target = \"root\"\n"));
    ECS::World open;
    const auto readResult = Load(open, "SwapSmallerLink.scene",
                                 "[scene name=\"SwapSmallerLink\" version=1]\n"
                                 "[resource id=\"unit\" path=\"SwapSmallerLink.prefab\"]\n"
                                 "[prefab id=\"unit\" source=\"unit\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    MigrateModuleLayout(open, type, name, TargetBeforeInt32Fields({"A"}));
    ECS::World spawned;
    ASSERT_TRUE(Scene::SpawnPrefab(spawned, prefab, Components::Transform{}, {}).IsValid()) << Log();

    // A clone creates its members in the order of the file.
    const std::vector<ECS::EntityHandle> members = spawned.GetAliveEntitiesSnapshot();
    ASSERT_EQ(members.size(), 3u);
    constexpr std::int32_t kAuthored[] = {11, 77, 88};
    for (std::size_t index = 0; index < members.size(); ++index)
    {
        EXPECT_EQ(ModuleField(spawned, members[index], type, kFirstFieldAfterTarget), kAuthored[index]) << index;
        EXPECT_EQ(TargetOf(spawned, members[index], type, 0), members[(index + 1) % members.size()]) << index;
    }
}

// The load after a refused one changes a component's layout: a prefab copy and the instance of the open scene hold
// every authored value, and each entity field names its own member.
TEST_F(PrefabLibraryTests, APrefabHoldsItsAuthoredValuesWhenTheLoadAfterARefusedOneChangesALayout)
{
    const std::string name = "RefusedMovedLinkProbe";
    const ECS::ComponentTypeId type = RegisterComponentOf("RefusedGame", name, TargetAfterInt32Fields({"A", "B"}));
    const GUID prefab = Register(Write("RefusedMovedLink.prefab", "[prefab version=1]\n"
                                                                  "[entity id=\"root\"]\n"
                                                                  "RefusedMovedLinkProbe.A = 11\n"
                                                                  "RefusedMovedLinkProbe.B = 22\n"
                                                                  "RefusedMovedLinkProbe.Target = \"door\"\n"
                                                                  "[entity id=\"door\" parent=\"root\"]\n"));
    ECS::World open;
    const auto readResult = Load(open, "RefusedMovedLink.scene",
                                 "[scene name=\"RefusedMovedLink\" version=1]\n"
                                 "[resource id=\"unit\" path=\"RefusedMovedLink.prefab\"]\n"
                                 "[prefab id=\"unit\" source=\"unit\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    ECS::ComponentLayoutReloadMigrator migrator;
    migrator.SnapshotLayouts();
    PurgeModuleRegistrations("RefusedGame");
    migrator.SnapshotLayouts();
    ASSERT_EQ(RegisterComponentOf("RefusedGame", name, TargetBeforeInt32Fields({"B", "A"})), type);
    (void)migrator.MigrateChangedLayouts(open);
    (void)Scene::ResolveKeptComponents(open);

    ECS::World spawned;
    const ECS::EntityHandle root = Scene::SpawnPrefab(spawned, prefab, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    // A clone creates its members in the order of the file.
    const std::vector<ECS::EntityHandle> members = spawned.GetAliveEntitiesSnapshot();
    ASSERT_EQ(members.size(), 2u);
    const ECS::EntityHandle unit = FindBySceneId(open, "unit");
    ASSERT_TRUE(unit.IsValid());
    EXPECT_EQ(TargetOf(spawned, root, type, 0), members[1]);
    EXPECT_EQ(TargetOf(open, unit, type, 0), FindBySceneId(open, "unit.door"));
    EXPECT_EQ(ModuleField(spawned, root, type, kFirstFieldAfterTarget), 22);
    EXPECT_EQ(ModuleField(spawned, root, type, kFirstFieldAfterTarget + 1), 11);
    EXPECT_EQ(ModuleField(open, unit, type, kFirstFieldAfterTarget), 22);
    EXPECT_EQ(ModuleField(open, unit, type, kFirstFieldAfterTarget + 1), 11);
}

// A refused load takes a module's component types away, and then a reload changes the layout of another component.
// A copy of a prefab with such a component is refused, and the Log says so once until the prefab copies again. A scene
// opens with the instance without its parts, and its save keeps the instance. After the module loads again, a copy
// holds every authored value, its entity field names its own member, and a save writes no override.
TEST_F(PrefabLibraryTests, APrefabWhoseModuleIsNotLoadedIsRefusedAndCopiesRightOnceTheModuleIsBack)
{
    const std::string name = "RefusedLinkProbe";
    const std::string otherName = "RefusedLinkNeighborProbe";
    const std::vector<ECS::FieldInfo> table = TargetAfterInt32Fields({"A"});
    const ECS::ComponentTypeId type = RegisterComponentOf("RefusedGame", name, table);
    const ECS::ComponentTypeId other = RegisterModuleComponent(otherName, {"A"});
    const GUID prefab = Register(Write("RefusedLink.prefab", "[prefab version=1]\n"
                                                             "[entity id=\"root\"]\n"
                                                             "RefusedLinkNeighborProbe.A = 5\n"
                                                             "RefusedLinkProbe.A = 11\n"
                                                             "RefusedLinkProbe.Target = \"door\"\n"
                                                             "[entity id=\"door\" parent=\"root\"]\n"));
    constexpr std::string_view kScene = "[scene name=\"RefusedLink\" version=1]\n"
                                        "[resource id=\"unit\" path=\"RefusedLink.prefab\"]\n"
                                        "[prefab id=\"unit\" source=\"unit\"]\n";
    ECS::World open;
    const auto beforeRefusal = Load(open, "RefusedLink.scene", kScene);
    ASSERT_TRUE(beforeRefusal) << beforeRefusal.Error->message;

    PurgeModuleRegistrations("RefusedGame");
    MigrateModuleLayout(open, other, otherName, Int32Fields({"A", "B"}));
    constexpr std::string_view kNotCopied =
        "Prefab RefusedLink.prefab is not copied: the type of one of its components is not registered. If its game "
        "module is not loaded, rebuild the module. If the module no longer has the component, save the prefab again.";
    ECS::World refused;
    EXPECT_FALSE(Scene::SpawnPrefab(refused, prefab, Components::Transform{}, {}).IsValid());
    EXPECT_FALSE(Scene::SpawnPrefab(refused, prefab, Components::Transform{}, {}).IsValid());
    EXPECT_EQ(refused.GetEntityCount(), 0u);
    EXPECT_EQ(CountLines(kNotCopied), 1u) << Log();
    const auto withoutParts = Load(refused, "RefusedLink.scene", kScene);
    ASSERT_TRUE(withoutParts) << withoutParts.Error->message;
    EXPECT_EQ(refused.GetEntityCount(), 1u) << "the root of the instance";
    ASSERT_EQ(withoutParts.Degradation.skips.size(), 1u);
    const std::string& reason = withoutParts.Degradation.skips.front().message;
    EXPECT_NE(reason.find("the type of a component of this prefab is not registered. Rebuild its game module, or save "
                          "the prefab again if the module no longer has the component. Then open the scene again."),
              std::string::npos)
        << reason;
    EXPECT_EQ(CountOccurrences(SaveLowered(refused, "RefusedLinkSaved.scene"), "[prefab id=\"unit\""), 1u);

    ASSERT_EQ(RegisterComponentOf("RefusedGame", name, table), type);
    ECS::World placed;
    const auto afterLoad = Load(placed, "RefusedLink.scene", kScene);
    ASSERT_TRUE(afterLoad) << afterLoad.Error->message;
    const ECS::EntityHandle unit = FindBySceneId(placed, "unit");
    const ECS::EntityHandle door = FindBySceneId(placed, "unit.door");
    ASSERT_TRUE(door.IsValid());
    EXPECT_EQ(ModuleField(placed, unit, type, 0), 11);
    EXPECT_EQ(TargetOf(placed, unit, type), door);
    const std::string saved = SaveLowered(placed, "RefusedLinkSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "refusedlinkprobe."), 0u) << saved;

    PurgeModuleRegistrations("RefusedGame");
    MigrateModuleLayout(open, other, otherName, Int32Fields({"A"}));
    ECS::World refusedAgain;
    EXPECT_FALSE(Scene::SpawnPrefab(refusedAgain, prefab, Components::Transform{}, {}).IsValid());
    EXPECT_EQ(CountLines(kNotCopied), 2u) << Log();
}

// A refused load took the type of a placed component away. A save, a backup and Create Prefab stop, name the entity,
// the component and its module, and write nothing. After the module loads again, a save writes the value.
TEST_F(PrefabLibraryTests, ASaveABackupAndANewPrefabStopWhileTheModuleOfAComponentIsNotLoaded)
{
    const std::string name = "RefusedSavedProbe";
    const std::vector<ECS::FieldInfo> table = Int32Fields({"A"});
    const ECS::ComponentTypeId type = RegisterComponentOf("RefusedSavedGame", name, table);
    constexpr std::string_view kScene = "[scene name=\"RefusedSaved\" version=1]\n"
                                        "[entity id=\"tank\"]\n"
                                        "Name.Value = \"Tank\"\n"
                                        "RefusedSavedProbe.A = 11\n";
    ECS::World world;
    const auto loaded = Load(world, "RefusedSaved.scene", kScene);
    ASSERT_TRUE(loaded) << loaded.Error->message;
    const ECS::EntityHandle tank = FindBySceneId(world, "tank");
    ASSERT_EQ(ModuleField(world, tank, type, 0), 11);

    PurgeModuleRegistrations("RefusedSavedGame");
    constexpr std::string_view kStopped = "entity 'Tank' holds the component 'RefusedSavedProbe' of the native module "
                                          "'RefusedSavedGame', and no loaded build of the module has this component, so "
                                          "the file would lose its values. Repair the module so that it loads with "
                                          "this component, or remove the component, then save again. If this project does "
                                          "not have the module or its package, remove the component";
    const std::filesystem::path assets = EngineCore::GetInstance().GetResolvedAssetRoot();
    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    const std::filesystem::path scene = assets / "RefusedSaved.scene";
    const Scene::SceneIOResult saved = Scene::WriteSceneFile(world, scene, options);
    ASSERT_FALSE(saved) << "the file lost the component";
    EXPECT_NE(saved.Error->message.find(kStopped), std::string::npos) << saved.Error->message;
    std::ifstream stream(scene, std::ios::binary);
    EXPECT_EQ(std::string(std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()), kScene);

    options.backupOf = "RefusedSaved.scene";
    const std::filesystem::path backup = assets / "RefusedSaved.backup";
    EXPECT_FALSE(Scene::WriteSceneFile(world, backup, options));
    EXPECT_FALSE(std::filesystem::exists(backup));

    std::string error;
    const std::filesystem::path prefab = assets / "RefusedSaved.prefab";
    EXPECT_TRUE(Scene::CreatePrefab(world, tank, prefab, error).Prefab.IsNull());
    EXPECT_NE(error.find(kStopped), std::string::npos) << error;
    EXPECT_FALSE(std::filesystem::exists(prefab));

    // No file holds an entity that the engine made, so its component stops no save.
    world.AddComponentImmediate(tank, Components::RuntimeOnlyEntity{});
    (void)SaveLowered(world, "RefusedSavedWithout.scene");
    world.RemoveComponentImmediate<Components::RuntimeOnlyEntity>(tank);

    ASSERT_EQ(RegisterComponentOf("RefusedSavedGame", name, table), type);
    const std::string text = SaveLowered(world, "RefusedSavedAgain.scene");
    EXPECT_NE(text.find("refusedsavedprobe.a = 11"), std::string::npos) << text;
}

// The file of the subscene holds the component of its tank, and a save of the scene writes no line of it. The tank of
// the scene has the same components, and its values would be lost.
TEST_F(PrefabLibraryTests, AComponentOfAMissingModuleInASubsceneStopsNoSaveOfTheScene)
{
    RegisterComponentOf("ParkedSavedGame", "ParkedSavedProbe", Int32Fields({"A"}));
    const auto tank = [](std::string_view name)
    { return std::format("[entity id=\"tank\"]\nName.Value = \"{}\"\nParkedSavedProbe.A = 11\n", name); };
    Write("Depot.scene", "[scene name=\"Depot\" version=1]\n" + tank("Parked"));
    ECS::World world;
    const auto loaded = Load(world, "ParkedSaved.scene",
                             "[scene name=\"ParkedSaved\" version=1]\n[resource id=\"depot\" path=\"Depot.scene\"]\n" +
                                 tank("Tank") + "[subscene id=\"depot\" source=\"depot\"]\n");
    ASSERT_TRUE(loaded) << loaded.Error->message;
    PurgeModuleRegistrations("ParkedSavedGame");

    const std::filesystem::path scene = EngineCore::GetInstance().GetResolvedAssetRoot() / "ParkedSavedAgain.scene";
    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    const Scene::SceneIOResult refused = Scene::WriteSceneFile(world, scene, options);
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.Error->message.find("entity 'Tank' holds the component 'ParkedSavedProbe'"), std::string::npos)
        << refused.Error->message;

    world.DestroyEntityImmediate(FindBySceneId(world, "tank"));
    const std::string saved = SaveLowered(world, "ParkedSavedAgain.scene");
    EXPECT_EQ(CountOccurrences(saved, "[subscene id=\"depot\""), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "parkedsavedprobe"), 0u) << saved;
}

// Code outside a module can register its type again while the module is not loaded. The type has no fields then. A save
// still writes the text that the scene kept, and stops for a component that the code added, because no line holds it.
TEST_F(PrefabLibraryTests, ASaveLosesNoComponentWhoseTypeOtherCodeRegisteredAfterThePurge)
{
    const std::string name = "ReturnedSavedProbe";
    const std::vector<ECS::FieldInfo> table = Int32Fields({"A"});
    const ECS::ComponentTypeId type = RegisterComponentOf("ReturnedSavedGame", name, table);
    PurgeModuleRegistrations("ReturnedSavedGame");
    ECS::World world;
    const auto loaded = Load(world, "ReturnedSaved.scene",
                             "[scene name=\"ReturnedSaved\" version=1]\n[entity id=\"tank\"]\n"
                             "Name.Value = \"Tank\"\nReturnedSavedProbe.A = 11\n");
    ASSERT_TRUE(loaded) << loaded.Error->message;

    ASSERT_EQ(ECS::ComponentRegistry::RegisterBlobComponent(name, LayoutSize(table)), type);
    const std::string kept = SaveLowered(world, "ReturnedSavedKept.scene");
    EXPECT_NE(kept.find("returnedsavedprobe.a = 11"), std::string::npos) << kept;

    const std::int32_t value = 22;
    ASSERT_TRUE(world.SetComponentBytesImmediate(world.CreateEntity(), type, &value, sizeof(value)));
    const std::filesystem::path scene = EngineCore::GetInstance().GetResolvedAssetRoot() / "ReturnedSavedAdded.scene";
    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    const Scene::SceneIOResult saved = Scene::WriteSceneFile(world, scene, options);
    ASSERT_FALSE(saved) << "the file lost the component";
    EXPECT_NE(saved.Error->message.find("holds the component 'ReturnedSavedProbe' of the native module "
                                        "'ReturnedSavedGame'"),
              std::string::npos)
        << saved.Error->message;
    EXPECT_FALSE(std::filesystem::exists(scene));

    RegisterModuleLayout(type, name, table);
    const std::string written = SaveLowered(world, "ReturnedSavedAdded.scene");
    EXPECT_NE(written.find("returnedsavedprobe.a = 22"), std::string::npos) << written;
}

// A native module can be the first that names the switch of an engine component, so the switch leaves with the module.
// A file holds the switch as a line of its component, so a scene with a switched-off component still saves.
TEST_F(PrefabLibraryTests, ASwitchedOffComponentStopsNoSaveAfterTheModuleThatNamedItsSwitchLeft)
{
    using Switch = ECS::ComponentDisabled<Components::Light>;
    const ECS::ComponentTypeId type = ECS::GetComponentTypeId<Switch>();
    ECS::ComponentRegistry::UnregisterComponentForTests(type); // code of this program can name the switch first
    ECS::SetActiveRegistrationModule("SwitchNamingGame", 1);
    ECS::ComponentRegistry::RegisterComponent<Switch>(std::string(ECS::ComponentTypeName<Switch>()));
    ECS::ClearActiveRegistrationModule();
    PurgeModuleRegistrations("SwitchNamingGame");
    ASSERT_EQ(ECS::ComponentRegistry::GetComponentInfo(type), nullptr);

    ECS::World world;
    const auto loaded = Load(world, "SwitchedOff.scene",
                             "[scene name=\"SwitchedOff\" version=1]\n[entity id=\"lamp\"]\n"
                             "Name.Value = \"Lamp\"\nLight.enabled = false\n");
    ASSERT_TRUE(loaded) << loaded.Error->message;
    const std::string text = SaveLowered(world, "SwitchedOffSaved.scene");
    EXPECT_NE(text.find("light.enabled = false"), std::string::npos) << text;
}

// A refused load took the type of a component of a prefab entity away. After an apply from another entity, the prefab
// keeps the component as text and the instance shows it as removed. An apply from the entity stops, names the module
// and keeps the file. After the module loads again, the apply goes through and the file keeps the value.
TEST_F(PrefabLibraryTests, AnApplyStopsWhileTheModuleOfAComponentOfItsEntityIsNotLoaded)
{
    const std::string name = "RefusedAppliedProbe";
    const std::vector<ECS::FieldInfo> table = Int32Fields({"A"});
    const ECS::ComponentTypeId type = RegisterComponentOf("RefusedAppliedGame", name, table);
    const std::filesystem::path file = Write("RefusedApplied.prefab", "[prefab version=1]\n"
                                                                      "[entity id=\"root\"]\n"
                                                                      "Name.value = \"Crate\"\n"
                                                                      "[entity id=\"lid\" parent=\"root\"]\n"
                                                                      "Name.value = \"Lid\"\n"
                                                                      "RefusedAppliedProbe.A = 11\n"
                                                                      "[entity id=\"handle\" parent=\"lid\"]\n"
                                                                      "Name.value = \"Handle\"\n");
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, Register(file), Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    const ECS::EntityHandle handle = FindChild(world, lid);
    ASSERT_EQ(ModuleField(world, lid, type, 0), 11);
    std::string error;
    const auto applyAllOf = [&](ECS::EntityHandle entity)
    {
        std::vector<Scene::PrefabOverrideTarget> targets;
        for (const Scene::PrefabOverride& prefabOverride : OverridesOf(world, root, entity))
            targets.push_back({entity, prefabOverride});
        std::vector<Scene::PrefabFileEdit> edits;
        std::vector<Scene::PrefabOverrideTarget> forgotten;
        return !targets.empty() && Scene::ApplyPrefabOverrides(world, targets, edits, forgotten, error);
    };

    PurgeModuleRegistrations("RefusedAppliedGame");
    Rename(world, handle, "Grip");
    ASSERT_TRUE(applyAllOf(handle)) << error;
    const std::string before = ReadText(file);
    ASSERT_NE(before.find("RefusedAppliedProbe.A = 11"), std::string::npos) << before;
    const std::vector<Scene::PrefabOverride> shown = OverridesOf(world, root, lid);
    ASSERT_EQ(shown.size(), 1u);
    ASSERT_EQ(shown[0].Kind, Scene::PrefabOverrideKind::RemovedComponent);
    EXPECT_FALSE(applyAllOf(lid));
    EXPECT_EQ(error, "Cannot apply to the prefab: entity 'Lid' holds the component 'RefusedAppliedProbe' of the native "
                     "module 'RefusedAppliedGame', and no loaded build of the module has this component, so the file "
                     "would lose its values. Repair the module so that it loads with this component, then apply again.");
    EXPECT_EQ(ReadText(file), before) << "the prefab file lost the component";

    ASSERT_EQ(RegisterComponentOf("RefusedAppliedGame", name, table), type);
    (void)Scene::ResolveKeptComponents(world);
    Rename(world, lid, "Top");
    ASSERT_TRUE(applyAllOf(lid)) << error;
    const std::string after = ReadText(file);
    EXPECT_NE(after.find("Name.value = \"Top\""), std::string::npos) << after;
    EXPECT_NE(after.find("RefusedAppliedProbe.A = 11"), std::string::npos) << after;
}

// No file holds a component marked [DoNotSerialize], so it stops no save while its module is not loaded, also when an
// earlier refused load took the type away before it had the mark.
TEST_F(PrefabLibraryTests, AComponentThatNoFileHoldsStopsNoSaveWhileItsModuleIsNotLoaded)
{
    constexpr std::string_view kModule = "RefusedRuntimeGame";
    const std::string name = "RefusedRuntimeProbe";
    const std::vector<ECS::FieldInfo> table = Int32Fields({"A"});
    ECS::World world;
    const ECS::EntityHandle entity = CreateNamed(world, "Tank", {});
    for (const bool marked : {false, true})
    {
        const ECS::ActiveRegistrationModuleScope stamp(kModule, 1);
        const ECS::ComponentTypeId type = ECS::ComponentRegistry::RegisterBlobComponent(name, LayoutSize(table));
        RegisterModuleLayout(type, name, table);
        if (marked)
            ECS::ComponentFieldRegistry::SetComponentDoNotSerialize(type);
        const std::int32_t value = 11;
        ASSERT_TRUE(world.SetComponentBytesImmediate(entity, type, &value, sizeof(value)));
        if (marked)
            EXPECT_EQ(SaveLowered(world, "RefusedRuntime.scene").find("refusedruntimeprobe"), std::string::npos);
        PurgeModuleRegistrations(kModule);
    }

    const std::string saved = SaveLowered(world, "RefusedRuntime.scene");
    EXPECT_NE(saved.find("tank"), std::string::npos) << saved;
}

namespace
{
// A template of the prefab file `path` with one entity, built in the world of `library`.
Scene::PrefabTemplate BuildOneEntityTemplate(Scene::PrefabLibrary& library, const std::filesystem::path& path)
{
    Scene::PrefabTemplate built;
    built.Path = path;
    built.Entities = {library.GetWorld().CreateEntity()};
    built.Addresses = {""};
    library.GetWorld().AddComponentImmediate(built.Entities.front(), Components::Transform{});
    return built;
}

// Inserts a template of `path` with the first allocation of the insert denied, then the second, and so on until an
// insert succeeds. After each denied insert, the path still gives `current`: the template before it, or null.
void ExpectADeniedInsertKeeps(Scene::PrefabLibrary& library, const std::filesystem::path& path,
                              const Scene::PrefabTemplate* current)
{
    constexpr std::size_t kEverySize = 0;
    std::uint32_t denied = 0;
    for (bool inserted = false; !inserted;)
    {
        Scene::PrefabTemplate built = BuildOneEntityTemplate(library, path);
        {
            const Memory::Testing::ScopedAllocationFault fault(kEverySize, denied + 1u,
                                                               Memory::Testing::FaultRepeat::Once);
            try
            {
                (void)library.Insert(std::move(built));
                inserted = true;
            }
            catch (const std::bad_alloc&)
            {
                ++denied;
            }
        }
        if (!inserted)
            ASSERT_EQ(library.FindByPath(path), current) << "allocation " << denied;
    }
    EXPECT_GT(denied, 0u) << "no allocation was denied";
}
} // namespace

// An insert that runs out of memory at any allocation leaves the library as it was: a resident prefab keeps its
// generation, which still copies, and a new prefab is not resident.
TEST_F(PrefabLibraryTests, AnInsertThatRunsOutOfMemoryKeepsTheGenerationBeforeIt)
{
    Scene::PrefabLibrary library;
    const std::filesystem::path rebuilt = EngineCore::GetInstance().GetResolvedAssetRoot() / "DeniedRebuild.prefab";
    const Scene::PrefabTemplate* first = &library.Insert(BuildOneEntityTemplate(library, rebuilt));
    ASSERT_NO_FATAL_FAILURE(ExpectADeniedInsertKeeps(library, rebuilt, first));
    EXPECT_NE(library.FindByPath(rebuilt), first);
    EXPECT_EQ(library.FindByPath(rebuilt)->Generation, first->Generation + 1u);
    EXPECT_EQ(library.GetRetiredCount(), 1u);
    ECS::World target;
    ECS::EntityRemap remap;
    EXPECT_EQ(library.Clone(*first, target, remap), ECS::CloneResult::Created);

    const std::filesystem::path added = EngineCore::GetInstance().GetResolvedAssetRoot() / "DeniedFirst.prefab";
    ASSERT_NO_FATAL_FAILURE(ExpectADeniedInsertKeeps(library, added, nullptr));
    EXPECT_EQ(library.GetResidentCount(), 2u);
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

// The same for an entity of a subscene, which the load places after the entities of the scene.
TEST_F(PrefabLibraryTests, AKeptEntityReferenceNamesTheEntityOfASubsceneWhenItsTypeRegisters)
{
    Write("Village.scene", "[scene name=\"Village\" version=1]\n"
                           "[entity id=\"gate\"]\n");
    ECS::World world;
    const auto readResult = Load(world, "LateVillage.scene",
                                 "[scene name=\"LateVillage\" version=1]\n"
                                 "[resource id=\"village\" path=\"Village.scene\"]\n"
                                 "[entity id=\"lever\"]\n"
                                 "LateSubsceneLinkProbe.Target = \"village.gate\"\n"
                                 "[subscene id=\"village\" source=\"village\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    RegisterLateProbe<LateSubsceneLinkProbe>("LateSubsceneLinkProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 1u) << Log();
    const auto* lever = world.GetComponent<LateSubsceneLinkProbe>(FindBySceneId(world, "lever"));
    ASSERT_NE(lever, nullptr) << Log();
    EXPECT_EQ(lever->Target, FindBySceneId(world, "village.gate")) << Log();
}

// An override line applies before the subscenes of the scene are placed.
TEST_F(PrefabLibraryTests, AnOverrideNamesTheEntityOfASubsceneThroughASave)
{
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                   "[entity id=\"dog\" parent=\"root\"]\nPrefabLinkProbe\n"));
    Write("Village.scene", "[scene name=\"Village\" version=1]\n[entity id=\"gate\"]\n");
    std::filesystem::path scene = Write("Guarded.scene", "[scene name=\"Guarded\" version=1]\n"
                                                         "[resource id=\"guard\" path=\"Guard.prefab\"]\n"
                                                         "[resource id=\"village\" path=\"Village.scene\"]\n"
                                                         "[prefab id=\"guard\" source=\"guard\"]\n"
                                                         "dog/PrefabLinkProbe.Target = \"village.gate\"\n"
                                                         "[subscene id=\"village\" source=\"village\"]\n");
    for (const char* savedAs : {"GuardedSaved.scene", "GuardedSavedAgain.scene"})
    {
        SCOPED_TRACE(savedAs);
        ECS::World world;
        const auto readResult = Reload(world, scene);
        ASSERT_TRUE(readResult) << readResult.Error->message;
        EXPECT_TRUE(readResult.Degradation.skips.empty()) << Log();
        const ECS::EntityHandle gate = FindBySceneId(world, "village.gate");
        ASSERT_TRUE(gate.IsValid());
        const auto* dog = world.GetComponent<PrefabLinkProbe>(FindBySceneId(world, "guard.dog"));
        ASSERT_NE(dog, nullptr) << Log();
        EXPECT_EQ(dog->Target, gate) << Log();
        const std::string saved = SaveLowered(world, savedAs);
        EXPECT_NE(saved.find("dog/prefablinkprobe.target = \"village.gate\"\n"), std::string::npos) << saved;
        scene = scene.parent_path() / savedAs;
    }
}

// The prefab and the scene each have an entity "door", and a kept line of the prefab names its own one. An override of
// the same component names the entity of a subscene. Each line has the entity of its own file.
TEST_F(PrefabLibraryTests, AKeptOverrideThatNamesTheEntityOfASubsceneLeavesTheLineOfThePrefabAsItIs)
{
    Register(Write("House.prefab", "[prefab version=1]\n[entity id=\"root\"]\nLateTwoLinksProbe.Own = \"door\"\n"
                                   "[entity id=\"door\" parent=\"root\"]\n"));
    Write("Village.scene", "[scene name=\"Village\" version=1]\n[entity id=\"gate\"]\n");
    ECS::World world;
    const auto readResult = Load(world, "Town.scene",
                                 "[scene name=\"Town\" version=1]\n"
                                 "[resource id=\"house\" path=\"House.prefab\"]\n"
                                 "[resource id=\"village\" path=\"Village.scene\"]\n"
                                 "[entity id=\"door\"]\n"
                                 "[prefab id=\"house\" source=\"house\"]\n"
                                 "LateTwoLinksProbe.Other = \"village.gate\"\n"
                                 "[subscene id=\"village\" source=\"village\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    RegisterLateProbe<LateTwoLinksProbe>("LateTwoLinksProbe");
    Scene::ResolveKeptComponents(world);
    const auto* house = world.GetComponent<LateTwoLinksProbe>(FindBySceneId(world, "house"));
    ASSERT_NE(house, nullptr) << Log();
    EXPECT_EQ(house->Own, FindBySceneId(world, "house.door")) << Log();
    EXPECT_EQ(house->Other, FindBySceneId(world, "village.gate")) << Log();
    EXPECT_TRUE(house->Own.IsValid() && house->Other.IsValid());
}

// The same id is an entity of an instance in the file of the house, nothing in the file of the hut, and an entity of a
// subscene in the scene. Each kept line has the entity of its own file.
TEST_F(PrefabLibraryTests, AKeptOverrideThatNamesTheEntityOfASubsceneGivesItToNoLineOfThePrefab)
{
    Register(Write("Shed.prefab", "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"gate\" parent=\"root\"]\n"));
    const std::string root = "[entity id=\"root\"]\nLateSameIdProbe.Own = \"village.gate\"\n";
    Register(Write("House.prefab", "[prefab version=1]\n[resource id=\"shed\" path=\"Shed.prefab\"]\n" + root +
                                       "[prefab id=\"village\" source=\"shed\" parent=\"root\"]\n"));
    Register(Write("Hut.prefab", "[prefab version=1]\n" + root));
    Write("Village.scene", "[scene name=\"Village\" version=1]\n[entity id=\"gate\"]\n");
    ECS::World world;
    const auto readResult = Load(world, "Town.scene",
                                 "[scene name=\"Town\" version=1]\n"
                                 "[resource id=\"house\" path=\"House.prefab\"]\n"
                                 "[resource id=\"hut\" path=\"Hut.prefab\"]\n"
                                 "[resource id=\"village\" path=\"Village.scene\"]\n"
                                 "[prefab id=\"house\" source=\"house\"]\n"
                                 "LateSameIdProbe.Other = \"village.gate\"\n"
                                 "[prefab id=\"hut\" source=\"hut\"]\n"
                                 "LateSameIdProbe.Other = \"village.gate\"\n"
                                 "[subscene id=\"village\" source=\"village\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const std::string saved = SaveLowered(world, "TownSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "latesameidprobe.other = \"village.gate\"\n"), 2u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "latesameidprobe.own"), 0u) << saved;

    RegisterLateProbe<LateSameIdProbe>("LateSameIdProbe");
    Scene::ResolveKeptComponents(world);
    const ECS::EntityHandle gate = FindBySceneId(world, "village.gate");
    ASSERT_TRUE(gate.IsValid());
    const auto* house = world.GetComponent<LateSameIdProbe>(FindBySceneId(world, "house"));
    ASSERT_NE(house, nullptr) << Log();
    EXPECT_EQ(house->Own, FindBySceneId(world, "house.village.gate")) << Log();
    EXPECT_TRUE(house->Own.IsValid());
    EXPECT_EQ(house->Other, gate) << Log();
    const auto* hut = world.GetComponent<LateSameIdProbe>(FindBySceneId(world, "hut"));
    ASSERT_NE(hut, nullptr) << Log();
    EXPECT_FALSE(hut->Own.IsValid()) << Log();
    EXPECT_EQ(hut->Other, gate) << Log();
}

// The same ids in lists of a component whose module loads after the scene: each item has the entity of its own file.
// `lamp` is an entity of the scene only, so it is nothing in the list of the prefab.
TEST_F(PrefabLibraryTests, EachItemOfAKeptListNamesTheEntityOfItsOwnFile)
{
    Register(Write("House.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                   "LateLinkListProbe.Own = [\"door\", \"lamp\"]\n"
                                   "[entity id=\"door\" parent=\"root\"]\n"));
    Write("Village.scene", "[scene name=\"Village\" version=1]\n[entity id=\"gate\"]\n");
    ECS::World world;
    const auto readResult = Load(world, "Town.scene",
                                 "[scene name=\"Town\" version=1]\n"
                                 "[resource id=\"house\" path=\"House.prefab\"]\n"
                                 "[resource id=\"village\" path=\"Village.scene\"]\n"
                                 "[entity id=\"door\"]\n[entity id=\"lamp\"]\n"
                                 "[prefab id=\"house\" source=\"house\"]\n"
                                 "LateLinkListProbe.Other = [\"door\", \"lamp\"]\n"
                                 "[prefab id=\"barn\" source=\"house\"]\n"
                                 "LateLinkListProbe.Other = [\"lamp\", \"village.gate\"]\n"
                                 "[subscene id=\"village\" source=\"village\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    RegisterLateProbe<LateLinkListProbe>("LateLinkListProbe");
    Scene::ResolveKeptComponents(world);
    const auto expect = [this, &world](std::string_view instance, std::string_view first, std::string_view second)
    {
        SCOPED_TRACE(instance);
        const auto* probe = world.GetComponent<LateLinkListProbe>(FindBySceneId(world, instance));
        ASSERT_NE(probe, nullptr) << Log();
        EXPECT_TRUE(probe->Own[0].IsValid()) << Log();
        EXPECT_EQ(probe->Own[0], FindBySceneId(world, std::string(instance) + ".door")) << Log();
        EXPECT_FALSE(probe->Own[1].IsValid()) << Log();
        EXPECT_TRUE(probe->Other[0].IsValid() && probe->Other[1].IsValid()) << Log();
        EXPECT_EQ(probe->Other[0], FindBySceneId(world, first)) << Log();
        EXPECT_EQ(probe->Other[1], FindBySceneId(world, second)) << Log();
    };
    expect("house", "door", "lamp");
    expect("barn", "lamp", "village.gate");
}

// The subscene has no gate, and the module of the component loads after the scene. The link finds no object and stays
// in the save.
TEST_F(PrefabLibraryTests, AKeptLinkToAnAbsentObjectOfASubsceneStaysWhenTheModuleLoads)
{
    Write("Village.scene", "[scene name=\"Village\" version=1]\n[entity id=\"wall\"]\n");
    ECS::World world;
    const auto readResult = Load(world, "Town.scene",
                                 "[scene name=\"Town\" version=1]\n"
                                 "[resource id=\"village\" path=\"Village.scene\"]\n"
                                 "[entity id=\"guard\"]\n"
                                 "LateAbsentLinkProbe.Target = \"village.gate\"\n"
                                 "[subscene id=\"village\" source=\"village\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    RegisterLateProbe<LateAbsentLinkProbe>("LateAbsentLinkProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 1u);
    const auto* guard = world.GetComponent<LateAbsentLinkProbe>(FindBySceneId(world, "guard"));
    ASSERT_NE(guard, nullptr) << Log();
    EXPECT_FALSE(guard->Target.IsValid()) << Log();
    EXPECT_EQ(CountLines("The subscene 'village' had no object with the id 'village.gate'"), 1u) << Log();
    const std::string saved = SaveLowered(world, "TownSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "lateabsentlinkprobe.target = \"village.gate\"\n"), 1u) << saved;
}

// The short name can mean two components, so the line of the prefab and the first override are kept. The line with the
// full name says which one they are, and takes them before the entities of the subscene are there. The prefab has no
// entity with the id of its line, so the field stays empty: the entity of the subscene is of another file.
TEST_F(PrefabLibraryTests, AKeptLineThatAFullNameTakesNamesNoOtherEntity)
{
    const std::string name = "PrefabCombat::PrefabTakenLinkProbe";
    std::vector<ECS::FieldInfo> fields = CountAndTargetFields();
    const std::size_t ownOffset = LayoutSize(fields);
    fields.push_back({"Own", static_cast<std::uint32_t>(ownOffset), sizeof(ECS::EntityHandle),
                      ECS::FieldTypeId::EntityHandle});
    const TestUtils::ScopedGameModule game;
    (void)game.AddComponent("PrefabVehicles::PrefabTakenLinkProbe");
    const ECS::ActiveRegistrationModuleScope module("ScopedGameModule", 1);
    const ECS::ComponentTypeId combat = ECS::ComponentRegistry::RegisterBlobComponent(name, LayoutSize(fields));
    RegisterModuleLayout(combat, name, fields);
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                   "PrefabTakenLinkProbe.Own = \"village.gate\"\n"));
    Write("Village.scene", "[scene name=\"Village\" version=1]\n[entity id=\"gate\"]\n");
    ECS::World world;
    const auto readResult = Load(world, "Town.scene",
                                 "[scene name=\"Town\" version=1]\n"
                                 "[resource id=\"guard\" path=\"Guard.prefab\"]\n"
                                 "[resource id=\"village\" path=\"Village.scene\"]\n"
                                 "[prefab id=\"guard\" source=\"guard\"]\n"
                                 "PrefabTakenLinkProbe.Target = \"village.gate\"\n"
                                 "PrefabCombat::PrefabTakenLinkProbe.Count = 5\n"
                                 "[subscene id=\"village\" source=\"village\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    const ECS::EntityHandle guard = FindBySceneId(world, "guard");
    EXPECT_EQ(ModuleField(world, guard, combat, 0), 5) << Log();
    EXPECT_TRUE(FindBySceneId(world, "village.gate").IsValid());
    EXPECT_FALSE(TargetOf(world, guard, combat, ownOffset).IsValid()) << Log();
    EXPECT_GE(CountLines("village.gate"), 1u) << Log();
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
    EXPECT_EQ(CountLines("a save writes it back as written: LateDanglingLinkProbe.Target names the entity 'gone'. No "
                         "object had the id 'gone' when the scene opened. The link is kept, and a save writes it back. "
                         "Set the field, or discard the link."),
              1u)
        << Log();
    const std::string saved = SaveLowered(world, "LateDanglingSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "latedanglinglinkprobe.target = \"gone\"\n"), 1u) << saved;
}

// A load whose entity field names no entity of the scene reports the line, with the entity, the
// field and the id. The field reads back empty, and a save keeps the line.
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
    EXPECT_NE(skips[0].message.find("names the entity 'gone'. No object had the id 'gone' when the scene opened."),
              std::string::npos)
        << skips[0].message;
    EXPECT_TRUE(skips[0].preserved);
    const std::string saved = SaveLowered(world, "DanglingSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "prefablinkprobe.target = \"gone\"\n"), 1u) << saved;
}

// The id can name an object of another file, so a prefab file made of the lever has no line for it. The scene keeps the
// line, as an override of the new instance.
TEST_F(PrefabLibraryTests, APrefabFileMadeOfASceneObjectHasNoLinkThatNamesNoObject)
{
    ECS::World world;
    const auto readResult = Load(world, "DanglingSource.scene",
                                 "[scene name=\"DanglingSource\" version=1]\n"
                                 "[entity id=\"lever\"]\n"
                                 "PrefabLinkProbe.Target = \"gone\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const std::filesystem::path file = EngineCore::GetInstance().GetResolvedAssetRoot() / "Lever.prefab";
    std::string error;
    ASSERT_FALSE(Scene::CreatePrefab(world, FindBySceneId(world, "lever"), file, error).Prefab.IsNull()) << error;
    const std::string prefab = ReadText(file);
    EXPECT_EQ(prefab.find("gone"), std::string::npos) << prefab;
    EXPECT_NE(prefab.find("PrefabLinkProbe"), std::string::npos) << prefab;
    const std::string saved = SaveLowered(world, "DanglingInstanceSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "prefablinkprobe.target = \"gone\"\n"), 1u) << saved;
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

// A kept line of a prefab names an entity that the prefab does not have. It names none in an instance too, also when an
// override of the same component names an entity of the scene with that id.
TEST_F(PrefabLibraryTests, AKeptEntityReferenceToNoEntityOfThePrefabTakesNoEntityOfTheScene)
{
    Register(Write("Vault.prefab", "[prefab version=1]\n[entity id=\"root\"]\nLateMissingLinkProbe.Own = \"gate\"\n"));
    ECS::World world;
    const auto readResult = Load(world, "Bank.scene",
                                 "[scene name=\"Bank\" version=1]\n"
                                 "[resource id=\"vault\" path=\"Vault.prefab\"]\n"
                                 "[entity id=\"gate\"]\n"
                                 "[prefab id=\"vault\" source=\"vault\"]\n"
                                 "LateMissingLinkProbe.Other = \"gate\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    RegisterLateProbe<LateMissingLinkProbe>("LateMissingLinkProbe");
    Scene::ResolveKeptComponents(world);
    const auto* vault = world.GetComponent<LateMissingLinkProbe>(FindBySceneId(world, "vault"));
    ASSERT_NE(vault, nullptr) << Log();
    EXPECT_FALSE(vault->Own.IsValid()) << Log();
    EXPECT_EQ(vault->Other, FindBySceneId(world, "gate")) << Log();
}

// The same the other way round: an override names an entity that the scene does not have, and the prefab has a part
// with that id. The field is empty, as after a load with the module.
TEST_F(PrefabLibraryTests, AKeptOverrideThatNamesNoEntityOfTheSceneTakesNoPartOfThePrefab)
{
    Register(Write("Vault.prefab", "[prefab version=1]\n[entity id=\"root\"]\nLateUnknownLinkProbe.Own = \"door\"\n"
                                   "[entity id=\"door\" parent=\"root\"]\n"));
    ECS::World world;
    const auto readResult = Load(world, "Bank.scene",
                                 "[scene name=\"Bank\" version=1]\n"
                                 "[resource id=\"vault\" path=\"Vault.prefab\"]\n"
                                 "[prefab id=\"vault\" source=\"vault\"]\n"
                                 "LateUnknownLinkProbe.Other = \"door\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    RegisterLateProbe<LateUnknownLinkProbe>("LateUnknownLinkProbe");
    Scene::ResolveKeptComponents(world);
    const auto* vault = world.GetComponent<LateUnknownLinkProbe>(FindBySceneId(world, "vault"));
    ASSERT_NE(vault, nullptr) << Log();
    EXPECT_EQ(vault->Own, FindBySceneId(world, "vault.door")) << Log();
    EXPECT_FALSE(vault->Other.IsValid()) << Log();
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

// A prefab's kept line for a field that its module component does not have yet applies to the template
// when a reload adds the field, so an instance placed after the reload has the value. A reload that adds
// another field, and a second apply, rebuild nothing.
TEST_F(PrefabLibraryTests, AKeptFieldLineOfAPrefabAppliesToAnInstancePlacedAfterAReloadAddsTheField)
{
    const std::string name = "SwapSpawnProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    const GUID tower = Register(Write("SwapTower.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                          "SwapSpawnProbe.Count = 1\nSwapSpawnProbe.Speed = 7\n"));
    ECS::World world;
    ASSERT_TRUE(Scene::PlacePrefab(world, tower, Components::Transform{}, {}).IsValid()) << Log();
    const Scene::PrefabTemplate* built = m_Library->FindByGuid(tower);
    ASSERT_NE(built, nullptr);

    ReloadModuleComponent(world, type, name, {"Count", "Range"});
    EXPECT_EQ(m_Library->FindByGuid(tower), built) << "a reload that does not add the field rebuilds nothing";

    ReloadModuleComponent(world, type, name, {"Count", "Speed"});
    const ECS::EntityHandle placed = Scene::PlacePrefab(world, tower, Components::Transform{}, {});
    EXPECT_EQ(ModuleField(world, placed, type, 0), 1);
    EXPECT_EQ(ModuleField(world, placed, type, 1), 7) << Log();
    const Scene::PrefabTemplate* rebuilt = m_Library->FindByGuid(tower);
    ASSERT_NE(rebuilt, nullptr);
    EXPECT_EQ(m_Library->GetWorld().GetUnresolvedComponents().FieldsFor(rebuilt->Entities.front()), nullptr)
        << "the template keeps no line";
    (void)Scene::ResolveKeptComponents(world);
    EXPECT_EQ(m_Library->FindByGuid(tower), rebuilt) << "a second apply rebuilds nothing";
}

// An instance placed before the reload takes the prefab's kept line as the prefab's value, not as an
// override: a line spelled in another case than the field gives no override record and no line in a save.
TEST_F(PrefabLibraryTests, AnExistingInstanceTakesAKeptPrefabLineAtTheReloadWithNoOverride)
{
    const std::string name = "SwapHeldProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    Register(Write("SwapHeld.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                      "SwapHeldProbe.Count = 1\nSwapHeldProbe.speed = 7\n"));
    ECS::World world;
    const auto readResult = Load(world, "SwapHeld.scene",
                                 "[scene name=\"SwapHeld\" version=1]\n"
                                 "[resource id=\"held\" path=\"SwapHeld.prefab\"]\n"
                                 "[prefab id=\"held\" source=\"held\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle held = FindBySceneId(world, "held");
    ASSERT_TRUE(held.IsValid());

    ReloadModuleComponent(world, type, name, {"Count", "Speed"});
    EXPECT_EQ(ModuleField(world, held, type, 1), 7) << Log();
    EXPECT_TRUE(OverridesOf(world, held, held).empty()) << Log();
    const std::string saved = SaveLowered(world, "SwapHeldSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "swapheldprobe.speed"), 0u) << saved;
}

// The file moved before the reload, and no change of it was reported: the reload reads it where it is now.
TEST_F(PrefabLibraryTests, AnExistingInstanceTakesAKeptPrefabLineAtTheReloadAfterAMoveOfItsPrefab)
{
    const std::string name = "SwapMovedProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    const std::filesystem::path from =
        Write("SwapMoved.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                  "SwapMovedProbe.Count = 1\nSwapMovedProbe.Speed = 7\n");
    Register(from);
    ECS::World world;
    ASSERT_TRUE(Load(world, "SwapMoved.scene",
                     "[scene name=\"SwapMoved\" version=1]\n"
                     "[resource id=\"moved\" path=\"SwapMoved.prefab\"]\n"
                     "[prefab id=\"moved\" source=\"moved\"]\n"));

    const std::filesystem::path to = from.parent_path() / "SwapMovedAway.prefab";
    std::filesystem::rename(from, to);
    ASSERT_TRUE(EngineCore::GetInstance().GetAssetManager().RenameAssetPath(from, to));
    ReloadModuleComponent(world, type, name, {"Count", "Speed"});
    const ECS::EntityHandle moved = FindBySceneId(world, "moved");
    EXPECT_EQ(ModuleField(world, moved, type, 1), 7) << Log();
    EXPECT_TRUE(OverridesOf(world, moved, moved).empty()) << Log();
}

// A kept line of a prefab nested in another prefab applies to both templates at the reload: an instance
// of the outer prefab placed after the reload has the value on its nested member.
TEST_F(PrefabLibraryTests, AKeptFieldLineOfANestedPrefabAppliesToAnInstancePlacedAfterTheReload)
{
    const std::string name = "SwapNestProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Count"});
    Register(Write("SwapPost.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                      "SwapNestProbe.Count = 1\nSwapNestProbe.Speed = 7\n"));
    const GUID garrison = Register(Write("SwapGarrison.prefab", "[prefab version=1]\n"
                                                                "[resource id=\"post\" path=\"SwapPost.prefab\"]\n"
                                                                "[entity id=\"root\"]\n"
                                                                "[prefab id=\"post\" source=\"post\" parent=\"root\"]\n"));
    ECS::World world;
    ASSERT_TRUE(Scene::PlacePrefab(world, garrison, Components::Transform{}, {}).IsValid()) << Log();

    ReloadModuleComponent(world, type, name, {"Count", "Speed"});
    const ECS::EntityHandle placed = Scene::PlacePrefab(world, garrison, Components::Transform{}, {});
    ASSERT_TRUE(placed.IsValid()) << Log();
    const ECS::EntityHandle post = FindChild(world, placed);
    EXPECT_EQ(ModuleField(world, post, type, 0), 1);
    EXPECT_EQ(ModuleField(world, post, type, 1), 7) << Log();
}

// A field that one reload takes away and a later reload puts back has its prefab value again: in an instance placed
// after that, and in an instance that was open, where the value is no override. An override of another field stays.
TEST_F(PrefabLibraryTests, AFieldThatAReloadPutsBackHasItsPrefabValueAgain)
{
    const std::string name = "SwapReturnProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"A", "B"});
    const GUID prefab = Register(Write("SwapReturn.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                            "SwapReturnProbe.A = 11\nSwapReturnProbe.B = 22\n"));
    ECS::World world;
    const auto readResult = Load(world, "SwapReturn.scene",
                                 "[scene name=\"SwapReturn\" version=1]\n"
                                 "[resource id=\"unit\" path=\"SwapReturn.prefab\"]\n"
                                 "[prefab id=\"unit\" source=\"unit\"]\n"
                                 "SwapReturnProbe.B = 5\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle open = FindBySceneId(world, "unit");

    ReloadModuleComponent(world, type, name, {"B"});
    ReloadModuleComponent(world, type, name, {"A", "B"});
    const ECS::EntityHandle placed = Scene::PlacePrefab(world, prefab, Components::Transform{}, {});
    EXPECT_EQ(ModuleField(world, placed, type, 0), 11) << Log();
    EXPECT_EQ(ModuleField(world, placed, type, 1), 22);
    EXPECT_EQ(ModuleField(world, open, type, 0), 11);
    EXPECT_EQ(ModuleField(world, open, type, 1), 5);
    const std::string saved = SaveLowered(world, "SwapReturnSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "swapreturnprobe.a"), 0u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "swapreturnprobe.b = 5\n"), 1u) << saved;
}

// The same for the only field of a component, which has no field between the two reloads.
TEST_F(PrefabLibraryTests, TheOnlyFieldOfAComponentHasItsPrefabValueAgainWhenAReloadPutsItBack)
{
    const std::string name = "SwapOnlyFieldProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"A"});
    const GUID prefab = Register(Write("SwapOnlyField.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                               "SwapOnlyFieldProbe.A = 11\n"));
    ECS::World world;
    ASSERT_TRUE(Scene::PlacePrefab(world, prefab, Components::Transform{}, {}).IsValid()) << Log();

    ReloadModuleComponent(world, type, name, {});
    ReloadModuleComponent(world, type, name, {"A"});
    const ECS::EntityHandle placed = Scene::PlacePrefab(world, prefab, Components::Transform{}, {});
    EXPECT_EQ(ModuleField(world, placed, type, 0), 11) << Log();
}

// A field that gets another type reads its line of the prefab file in the new type.
TEST_F(PrefabLibraryTests, AFieldThatChangesItsTypeTakesItsPrefabValueInTheNewType)
{
    const std::string name = "SwapRetypedProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"A", "B"});
    const GUID prefab = Register(Write("SwapRetyped.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                             "SwapRetypedProbe.A = 11\nSwapRetypedProbe.B = 22\n"));
    ECS::World world;
    ASSERT_TRUE(Scene::PlacePrefab(world, prefab, Components::Transform{}, {}).IsValid()) << Log();

    std::vector<ECS::FieldInfo> table = Int32Fields({"A", "B"});
    table.front().Type = ECS::FieldTypeId::Float;
    ReloadModuleLayout(world, type, name, table);
    const ECS::EntityHandle placed = Scene::PlacePrefab(world, prefab, Components::Transform{}, {});
    EXPECT_EQ(std::bit_cast<float>(ModuleField(world, placed, type, 0)), 11.0f) << Log();
    EXPECT_EQ(ModuleField(world, placed, type, 1), 22);
}

// A field that gets another size has the value of the prefab file again: here a text of 16 bytes, then of 32 bytes.
TEST_F(PrefabLibraryTests, AFieldThatChangesOnlyItsSizeHasItsPrefabValueAgain)
{
    const std::string name = "SwapResizedProbe";
    std::vector<ECS::FieldInfo> table{{"Label", 0, 16, ECS::FieldTypeId::String}};
    const ECS::ComponentTypeId type = RegisterComponentOf("SwapGame", name, table);
    const GUID prefab = Register(Write("SwapResized.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                             "SwapResizedProbe.Label = \"Gate\"\n"));
    ECS::World world;
    ASSERT_TRUE(Scene::PlacePrefab(world, prefab, Components::Transform{}, {}).IsValid()) << Log();

    table.front().Size = 32;
    ReloadModuleLayout(world, type, name, table);
    const ECS::EntityHandle placed = Scene::PlacePrefab(world, prefab, Components::Transform{}, {});
    std::vector<std::uint8_t> bytes;
    ASSERT_TRUE(world.CaptureComponentBytes(placed, type, bytes));
    ASSERT_EQ(bytes.size(), 32u);
    EXPECT_STREQ(reinterpret_cast<const char*>(bytes.data()), "Gate") << Log();
}

// A prefab file names a field in any letter case, so its line is the value of the field also after the field gets the
// same name in another case: in one reload, and when it is gone between two reloads.
TEST_F(PrefabLibraryTests, AFieldWhoseNameChangesItsLetterCaseHasItsPrefabValueAgain)
{
    for (const bool isGoneBetween : {false, true})
    {
        SCOPED_TRACE(isGoneBetween ? "two reloads" : "one reload");
        const std::string name = isGoneBetween ? "SwapRecasedTwiceProbe" : "SwapRecasedProbe";
        const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"health", "B"});
        const GUID prefab = Register(Write(name + ".prefab", "[prefab version=1]\n[entity id=\"root\"]\n" + name +
                                                                 ".health = 11\n" + name + ".B = 22\n"));
        ECS::World world;
        const ECS::EntityHandle open = Scene::PlacePrefab(world, prefab, Components::Transform{}, {});
        ASSERT_TRUE(open.IsValid()) << Log();

        if (isGoneBetween)
            ReloadModuleComponent(world, type, name, {"B"});
        ReloadModuleComponent(world, type, name, {"Health", "B"});
        const ECS::EntityHandle placed = Scene::PlacePrefab(world, prefab, Components::Transform{}, {});
        EXPECT_EQ(ModuleField(world, placed, type, 0), 11) << Log();
        EXPECT_EQ(ModuleField(world, placed, type, 1), 22);
        EXPECT_EQ(ModuleField(world, open, type, 0), 11);
        EXPECT_EQ(CountOccurrences(SaveLowered(world, name + "Saved.scene"), "probe.health"), 0u);
    }
}

// Writes `value` to the 32-bit integer field at `index` of the component `type` of `entity`, as a script does: with no
// override record.
void SetModuleField(ECS::World& world, ECS::EntityHandle entity, ECS::ComponentTypeId type, std::size_t index,
                    std::int32_t value)
{
    std::vector<std::uint8_t> bytes;
    ASSERT_TRUE(world.CaptureComponentBytes(entity, type, bytes));
    std::memcpy(bytes.data() + index * sizeof(value), &value, sizeof(value));
    ASSERT_TRUE(world.ApplyComponentBytesImmediate(entity, type, bytes));
}

// The lines of `text` in alphabetical order: a kept line stands after the other lines of its component.
std::vector<std::string> SortedLines(const std::string& text)
{
    std::vector<std::string> lines;
    for (const std::string_view line : Split(text, '\n'))
        lines.emplace_back(line);
    std::sort(lines.begin(), lines.end());
    return lines;
}

// The open scene has values of its own in a field that a reload takes away: on an entity of the scene, and as
// overrides of a prefab instance, from the file and set after the open. A save while the field is away is equal to the
// one before, and the values are back with the field. An override that equals the default is still an override; a
// member without an override follows the prefab.
TEST_F(PrefabLibraryTests, AnOpenSceneKeepsItsValuesOfAFieldThatAReloadTakesAwayAndPutsBack)
{
    const std::string name = "KeptValueProbe";
    const ModuleVersion with{{name, Int32Fields({"A", "B"})}};
    const ModuleVersion without{{name, Int32Fields({"B"})}};
    RegisterVersion(with);
    const ECS::ComponentTypeId type = ECS::ComponentRegistry::GetComponentTypeId(name);
    Register(Write("KeptValue.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                       "KeptValueProbe.A = 11\nKeptValueProbe.B = 22\n"));
    std::string scene = "[scene name=\"KeptValue\" version=1]\n"
                        "[resource id=\"unit\" path=\"KeptValue.prefab\"]\n"
                        "[entity id=\"plain\"]\nKeptValueProbe.A = 7\nKeptValueProbe.B = 8\n";
    for (const char* unit : {"follower", "from_file", "set_later", "set_to_default"})
        scene += std::string("[prefab id=\"") + unit + "\" source=\"unit\"]\n" +
                 (unit == std::string_view("from_file") ? "KeptValueProbe.A = 5\n" : "");
    ECS::World world;
    const auto readResult = Load(world, "KeptValue.scene", scene);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    SetModuleField(world, FindBySceneId(world, "set_later"), type, 0, 5);
    SetModuleField(world, FindBySceneId(world, "set_to_default"), type, 0, 0);
    const std::vector<std::string> before = SortedLines(SaveLowered(world, "KeptValueSaved.scene"));

    ReloadVersion(world, without);
    EXPECT_EQ(SortedLines(SaveLowered(world, "KeptValueSaved.scene")), before) << "a save while the field is away";
    ReloadVersion(world, with);

    const std::pair<const char*, std::int32_t> expected[] = {
        {"plain", 7}, {"follower", 11}, {"from_file", 5}, {"set_later", 5}, {"set_to_default", 0}};
    for (const auto& [id, value] : expected)
        EXPECT_EQ(ModuleField(world, FindBySceneId(world, id), type, 0), value) << id << "\n" << Log();
    EXPECT_EQ(ModuleField(world, FindBySceneId(world, "plain"), type, 1), 8);
    EXPECT_TRUE(world.GetUnresolvedComponents().FieldsEmpty()) << "a value that is back keeps no line";
    EXPECT_EQ(CountLines("now that the component has the field"), 1u) << "one log line for all entities\n" << Log();
    EXPECT_EQ(SortedLines(SaveLowered(world, "KeptValueSaved.scene")), before) << "a save after the field is back";
}

// A field that gets another type in one reload takes the value of the open scene in the new type. A value that the new
// type cannot read is named in the log, and a save writes it back until the field gets a value.
TEST_F(PrefabLibraryTests, AnOpenSceneKeepsItsValueOfAFieldThatChangesItsType)
{
    const std::string name = "KeptRetypedProbe";
    std::vector<ECS::FieldInfo> table = Int32Fields({"A"});
    table.push_back(ECS::FieldInfo{"Label", sizeof(std::int32_t), 16, ECS::FieldTypeId::String});
    RegisterVersion({{name, table}});
    const ECS::ComponentTypeId type = ECS::ComponentRegistry::GetComponentTypeId(name);
    ECS::World world;
    const auto readResult = Load(world, "KeptRetyped.scene",
                                 "[scene name=\"KeptRetyped\" version=1]\n[entity id=\"plain\"]\n"
                                 "KeptRetypedProbe.A = 7\nKeptRetypedProbe.Label = \"Gate\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    std::vector<ECS::FieldInfo> retyped = Int32Fields({"A", "Label"});
    retyped.front().Type = ECS::FieldTypeId::Float;
    ReloadVersion(world, {{name, retyped}});
    const ECS::EntityHandle plain = FindBySceneId(world, "plain");
    EXPECT_EQ(std::bit_cast<float>(ModuleField(world, plain, type, 0)), 7.0f) << Log();
    EXPECT_EQ(ModuleField(world, plain, type, 1), 0);
    EXPECT_EQ(CountLines("the kept line 'KeptRetypedProbe.Label = \"Gate\"'"), 1u) << Log();
    const std::string saved = SaveLowered(world, "KeptRetypedSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "keptretypedprobe.label = \"gate\"\n"), 1u) << saved;

    // The new field has the bytes at the old place of Label.
    SetModuleField(world, plain, type, 1, 9);
    retyped = Int32Fields({"A", "New", "Label"});
    retyped.front().Type = ECS::FieldTypeId::Float;
    ReloadVersion(world, {{name, retyped}});
    const std::string moved = SaveLowered(world, "KeptRetypedSaved.scene");
    EXPECT_EQ(CountOccurrences(moved, "keptretypedprobe.label = 9\n"), 1u) << moved;
    EXPECT_EQ(CountOccurrences(moved, "gate"), 0u) << moved;
}

constexpr ECS::EnumNameValue kMoods[] = {{"Calm", 0}, {"Angry", 1}};
constexpr ECS::EnumNameValue kMoodsWithAsleep[] = {{"Calm", 0}, {"Angry", 1}, {"Asleep", 2}};

// A module with the component `name`, which has 32-bit fields named `fields`. The field Mood has the enumerators `moods`.
ModuleVersion MoodVersion(const std::string& name, std::initializer_list<std::string_view> fields,
                          std::span<const ECS::EnumNameValue> moods = kMoods)
{
    std::vector<ECS::FieldInfo> table = Int32Fields(fields);
    for (ECS::FieldInfo& field : table)
    {
        if (field.Name == "Mood")
            field.EnumNames = moods;
    }
    return {{name, table}};
}

// The load could not read the value of Mood on two entities, and one of them got a value since. A field in front of
// Mood comes and goes, so Mood has another place after each reload, and then Mood itself goes. The text of the first
// entity stays at each step, and the value of the second one wins over its text.
TEST_F(PrefabLibraryTests, ALineThatTheLoadCouldNotReadGoesWithItsFieldThatMoves)
{
    const std::string name = "KeptMovedProbe";
    RegisterVersion(MoodVersion(name, {"Mood"}));
    const ECS::ComponentTypeId type = ECS::ComponentRegistry::GetComponentTypeId(name);
    ECS::World world;
    const auto readResult = Load(world, "KeptMoved.scene",
                                 "[scene name=\"KeptMoved\" version=1]\n"
                                 "[entity id=\"unread\"]\nKeptMovedProbe.Mood = Asleep\n"
                                 "[entity id=\"edited\"]\nKeptMovedProbe.Mood = Asleep\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle unread = FindBySceneId(world, "unread");
    const ECS::EntityHandle edited = FindBySceneId(world, "edited");
    SetModuleField(world, edited, type, 0, 1);
    const auto expectBothTexts = [&](const char* step)
    {
        const std::string saved = SaveLowered(world, "KeptMovedSaved.scene");
        EXPECT_EQ(CountOccurrences(saved, "keptmovedprobe.mood = asleep\n"), 1u) << step << "\n" << saved;
        EXPECT_EQ(CountOccurrences(saved, "keptmovedprobe.mood = angry\n"), 1u) << step << "\n" << saved;
        EXPECT_EQ(CountOccurrences(saved, "keptmovedprobe.mood = calm\n"), 0u) << step << "\n" << saved;
    };

    ReloadVersion(world, MoodVersion(name, {"Count", "Mood"}));
    expectBothTexts("Count comes in front of Mood");
    SetModuleField(world, unread, type, 0, 3);
    ReloadVersion(world, MoodVersion(name, {"Mood"}));
    expectBothTexts("Count goes");
    ReloadVersion(world, MoodVersion(name, {"Count", "Mood"}));
    ReloadVersion(world, MoodVersion(name, {"Count"}));
    expectBothTexts("Mood goes from its second place");
    ReloadVersion(world, MoodVersion(name, {"Count", "Mood"}, kMoodsWithAsleep));
    EXPECT_EQ(ModuleField(world, unread, type, 1), 2) << Log();
    EXPECT_EQ(ModuleField(world, edited, type, 1), 1) << Log();
}

// The game changes values in Play, and a reload of the C# assembly takes their field away. Stop puts the scene of
// before Play back: a save has the values of the scene and none of Play. It has the text that the load could not read,
// also of an entity that the game destroyed. A member of a prefab instance keeps its override; the one without an
// override follows its prefab.
TEST_F(PrefabLibraryTests, StopGivesTheSceneItsValuesOfAFieldThatAScriptReloadTookAwayDuringPlay)
{
    const std::string name = "PlayedAwayProbe";
    const std::vector<ECS::FieldInfo> with = MoodVersion(name, {"Health", "Mood"}).front().second;
    const ECS::ComponentTypeId type = RegisterComponentOf("PlayedGame", name, with);
    Register(Write("PlayedAway.prefab", "[prefab version=1]\n[entity id=\"root\"]\nPlayedAwayProbe.Health = 11\n"));
    ECS::World world;
    const auto readResult = Load(world, "PlayedAway.scene",
                                 "[scene name=\"PlayedAway\" version=1]\n"
                                 "[resource id=\"unit\" path=\"PlayedAway.prefab\"]\n"
                                 "[entity id=\"plain\"]\nPlayedAwayProbe.Health = 100\nPlayedAwayProbe.Mood = Asleep\n"
                                 "[entity id=\"destroyed\"]\nPlayedAwayProbe.Mood = Asleep\n"
                                 "[prefab id=\"member\" source=\"unit\"]\n"
                                 "[prefab id=\"from_file\" source=\"unit\"]\nPlayedAwayProbe.Health = 5\n"
                                 "[prefab id=\"set_later\" source=\"unit\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    SetModuleField(world, FindBySceneId(world, "set_later"), type, 0, 6);
    const std::string saved = SaveLowered(world, "PlayedAwaySaved.scene");
    const Scene::WorldSnapshot beforePlay = Scene::CaptureWorldSnapshot(world);

    for (const char* id : {"plain", "member", "from_file", "set_later"})
        SetModuleField(world, FindBySceneId(world, id), type, 0, 3);
    world.DestroyEntityImmediate(FindBySceneId(world, "destroyed"));
    ReloadModuleLayout(world, type, name, MoodVersion(name, {"Mood"}).front().second);
    Scene::RestoreWorldSnapshot(world, beforePlay);

    const std::string stopped = SaveLowered(world, "PlayedAwaySaved.scene");
    // A save writes the default of a plain entity too: "destroyed" has Health = 0.
    for (const std::string* text : {&saved, &stopped})
    {
        EXPECT_EQ(CountOccurrences(*text, "playedawayprobe.health"), 4u) << *text;
        for (const char* line : {"health = 100\n", "health = 5\n", "health = 6\n", "health = 0\n"})
            EXPECT_EQ(CountOccurrences(*text, std::string("playedawayprobe.") + line), 1u) << line << *text;
    }
    EXPECT_EQ(CountOccurrences(stopped, "playedawayprobe.mood = asleep\n"), 2u) << stopped;
    ReloadModuleLayout(world, type, name, with);
    const std::pair<const char*, std::int32_t> expected[] = {
        {"plain", 100}, {"member", 11}, {"from_file", 5}, {"set_later", 6}};
    for (const auto& [id, value] : expected)
        EXPECT_EQ(ModuleField(world, FindBySceneId(world, id), type, 0), value) << id << "\n" << Log();
    const std::string back = SaveLowered(world, "PlayedAwaySaved.scene");
    EXPECT_EQ(CountOccurrences(back, "playedawayprobe.health = 3\n"), 0u) << back;
    EXPECT_EQ(CountOccurrences(back, "playedawayprobe.mood = asleep\n"), 2u) << back;
}

// The field is away before Play and comes back during Play. Stop gives the entity the value of the scene again, not the
// default and not the value of Play.
TEST_F(PrefabLibraryTests, StopGivesAFieldThatCameBackDuringPlayTheValueOfTheScene)
{
    const std::string name = "PlayedBackProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"Health", "Count"});
    ECS::World world;
    const auto readResult = Load(world, "PlayedBack.scene",
                                 "[scene name=\"PlayedBack\" version=1]\n[entity id=\"plain\"]\n"
                                 "PlayedBackProbe.Health = 7\nPlayedBackProbe.Count = 1\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle plain = FindBySceneId(world, "plain");
    ReloadModuleComponent(world, type, name, {"Count"});
    const Scene::WorldSnapshot beforePlay = Scene::CaptureWorldSnapshot(world);

    ReloadModuleComponent(world, type, name, {"Health", "Count"});
    ASSERT_EQ(ModuleField(world, plain, type, 0), 7) << Log();
    SetModuleField(world, plain, type, 0, 3);
    Scene::RestoreWorldSnapshot(world, beforePlay);

    EXPECT_EQ(ModuleField(world, plain, type, 0), 7) << Log();
    EXPECT_EQ(ModuleField(world, plain, type, 1), 1);
    EXPECT_TRUE(world.GetUnresolvedComponents().FieldsEmpty());
}

// The load could not read the text of Mood, and the user gives Mood a value before Play. The undo steps are there again
// after Stop: the undo of that edit gives the save the text back.
TEST_F(PrefabLibraryTests, StopKeepsTheTextOfAnEditedFieldForTheUndoOfTheEdit)
{
    const std::string name = "EditedBeforePlayProbe";
    RegisterVersion(MoodVersion(name, {"Mood"}));
    const ECS::ComponentTypeId type = ECS::ComponentRegistry::GetComponentTypeId(name);
    ECS::World world;
    const auto readResult = Load(world, "EditedBeforePlay.scene",
                                 "[scene name=\"EditedBeforePlay\" version=1]\n"
                                 "[entity id=\"edited\"]\nEditedBeforePlayProbe.Mood = Asleep\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle edited = FindBySceneId(world, "edited");
    std::vector<std::uint8_t> unread;
    ASSERT_TRUE(world.CaptureComponentBytes(edited, type, unread));
    SetModuleField(world, edited, type, 0, 1);

    Scene::RestoreWorldSnapshot(world, Scene::CaptureWorldSnapshot(world));
    const std::string stopped = SaveLowered(world, "EditedBeforePlaySaved.scene");
    EXPECT_EQ(CountOccurrences(stopped, "editedbeforeplayprobe.mood = angry\n"), 1u) << stopped;
    EXPECT_EQ(CountOccurrences(stopped, "asleep"), 0u) << stopped;

    ASSERT_TRUE(world.ApplyComponentBytesImmediate(edited, type, unread));
    const std::string undone = SaveLowered(world, "EditedBeforePlaySaved.scene");
    EXPECT_EQ(CountOccurrences(undone, "editedbeforeplayprobe.mood = asleep\n"), 1u) << undone;
}

// A deleted entity has text of a component that no module has. The undo of the delete needs it, so a reload and a Stop
// leave it. A destroy for good drops it.
TEST_F(PrefabLibraryTests, ADeletedEntityKeepsTheTextOfAComponentThatNoModuleHas)
{
    ECS::World world;
    const auto readResult = Load(world, "KeptUnknown.scene",
                                 "[scene name=\"KeptUnknown\" version=1]\n"
                                 "[entity id=\"deleted\"]\nNoModuleHasThis.Height = 2\n"
                                 "[entity id=\"destroyed\"]\nNoModuleHasThis.Height = 3\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle deleted = FindBySceneId(world, "deleted");
    const auto& kept = world.GetUnresolvedComponents().Map();
    ASSERT_EQ(kept.size(), 2u) << Log();
    world.DestroyEntityImmediatePreserveHandle(deleted);
    world.DestroyEntityImmediate(FindBySceneId(world, "destroyed"));
    EXPECT_EQ(kept.size(), 1u);

    (void)Scene::ResolveKeptComponents(world);
    EXPECT_EQ(kept.count(deleted), 1u) << "after a reload";
    Scene::RestoreWorldSnapshot(world, Scene::CaptureWorldSnapshot(world));
    EXPECT_EQ(world.GetUnresolvedComponents().Map().count(deleted), 1u) << "after a Stop";
}

// A damaged snapshot changes nothing: the world keeps its scene data too.
TEST_F(PrefabLibraryTests, ARefusedSnapshotLeavesTheKeptTextOfTheWorld)
{
    ECS::World world;
    const auto readResult = Load(world, "KeptRefused.scene",
                                 "[scene name=\"KeptRefused\" version=1]\n"
                                 "[entity id=\"post\"]\nNoModuleHasThis.Height = 2\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    Scene::WorldSnapshot damaged = Scene::CaptureWorldSnapshot(world);
    damaged.Bytes.pop_back();

    Scene::RestoreWorldSnapshot(world, damaged);
    EXPECT_EQ(world.GetUnresolvedComponents().Map().count(FindBySceneId(world, "post")), 1u) << Log();
}

// An entity with a line that the load could not read is deleted. The field goes and comes back, and then the undo of
// the delete brings the entity back with its text.
TEST_F(PrefabLibraryTests, ADeletedEntityKeepsTheLineThatTheLoadCouldNotRead)
{
    const std::string name = "KeptDeletedProbe";
    RegisterVersion(MoodVersion(name, {"Mood", "Count"}));
    const ECS::ComponentTypeId type = ECS::ComponentRegistry::GetComponentTypeId(name);
    ECS::World world;
    const auto readResult = Load(world, "KeptDeleted.scene",
                                 "[scene name=\"KeptDeleted\" version=1]\n"
                                 "[entity id=\"deleted\"]\nKeptDeletedProbe.Mood = Asleep\n"
                                 "[entity id=\"other\"]\nKeptDeletedProbe.Count = 9\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle deleted = FindBySceneId(world, "deleted");
    const ECS::ComponentLayoutRevision layout = ECS::CurrentLayoutRevision();
    std::vector<std::uint8_t> bytes;
    ASSERT_TRUE(world.CaptureComponentBytes(deleted, type, bytes));
    world.DestroyEntityImmediatePreserveHandle(deleted);

    ReloadVersion(world, MoodVersion(name, {"Count"}));
    ReloadVersion(world, MoodVersion(name, {"Mood", "Count"}));
    ASSERT_TRUE(world.ReviveEntityImmediatePreserveHandle(deleted));
    ECS::StoredRestoreLog log;
    ASSERT_TRUE(ECS::ApplyStoredComponentBytes(world, deleted, type, layout, bytes, log));
    const std::string saved = SaveLowered(world, "KeptDeletedSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "keptdeletedprobe.mood = asleep\n"), 1u) << saved;
}

// The load could not read the value of an enum field, and a reload takes the field away. The authored text stays, and
// not the default that the field had: a later version of the module can read it. The enumerators of a module that is
// unloaded are not read: the text of a value that the load did read is right too, also after a restore of values from
// before the reload.
TEST_F(PrefabLibraryTests, AReloadThatTakesAnEnumFieldAwayKeepsItsAuthoredText)
{
    const std::string name = "KeptEnumProbe";
    // The storage of the enumerators of the first module, which its unload overwrites.
    std::string calm = "Calm";
    std::string angry = "Angry";
    const std::vector<ECS::EnumNameValue> first{{calm, 0}, {angry, 1}};
    // The registry holds a view of these after the test, as it does of the enumerators of a loaded module.
    static constexpr ECS::EnumNameValue second[] = {{"Calm", 0}, {"Angry", 1}, {"Asleep", 2}};
    const auto mood = [&name](std::span<const ECS::EnumNameValue> enumerators)
    {
        std::vector<ECS::FieldInfo> table = Int32Fields({"Mood"});
        table.front().EnumNames = enumerators;
        return ModuleVersion{{name, table}};
    };
    RegisterVersion(mood(first));
    const ECS::ComponentTypeId type = ECS::ComponentRegistry::GetComponentTypeId(name);
    ECS::World world;
    const auto readResult = Load(world, "KeptEnum.scene",
                                 "[scene name=\"KeptEnum\" version=1]\n"
                                 "[entity id=\"unread\"]\nKeptEnumProbe.Mood = Asleep\n"
                                 "[entity id=\"read\"]\nKeptEnumProbe.Mood = Angry\n"
                                 "[entity id=\"restored\"]\nKeptEnumProbe.Mood = Angry\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_EQ(readResult.Degradation.skips.size(), 1u) << Log();
    const Scene::WorldSnapshot loaded = Scene::CaptureWorldSnapshot(world);
    SetModuleField(world, FindBySceneId(world, "restored"), type, 0, 0);

    ECS::ComponentLayoutReloadMigrator migrator;
    migrator.SnapshotLayouts();
    PurgeModuleRegistrations(kVersionedModule);
    calm = "????";
    angry = "?????";
    RegisterVersion({{name, {}}});
    (void)migrator.MigrateChangedLayouts(world, &Scene::MigrateLayoutKeepingValues);
    (void)Scene::ResolveKeptComponents(world);
    const std::string away = SaveLowered(world, "KeptEnumSaved.scene");
    EXPECT_EQ(CountOccurrences(away, "keptenumprobe.mood = asleep\n"), 1u) << away;
    EXPECT_EQ(CountOccurrences(away, "keptenumprobe.mood = angry\n"), 1u) << away;

    Scene::RestoreWorldSnapshot(world, loaded);
    const std::string restored = SaveLowered(world, "KeptEnumSaved.scene");
    EXPECT_EQ(CountOccurrences(restored, "keptenumprobe.mood = asleep\n"), 1u) << restored;
    EXPECT_EQ(CountOccurrences(restored, "keptenumprobe.mood = angry\n"), 2u) << restored;

    ReloadVersion(world, mood(second));
    EXPECT_EQ(ModuleField(world, FindBySceneId(world, "unread"), type, 0), 2) << Log();
    EXPECT_EQ(ModuleField(world, FindBySceneId(world, "read"), type, 0), 1) << Log();
    EXPECT_EQ(ModuleField(world, FindBySceneId(world, "restored"), type, 0), 1) << Log();
}

// An entity field names an entity that no save has given an id yet. The link is back with the field, and a file that
// was saved while the field was away has it.
TEST_F(PrefabLibraryTests, AReloadThatTakesAnEntityFieldAwayKeepsALinkToAnEntityThatHasNoIdYet)
{
    const std::string name = "KeptLinkProbe";
    const ModuleVersion with{{name, CountAndTargetFields()}};
    const ModuleVersion without{{name, Int32Fields({"Count"})}};
    RegisterVersion(with);
    const ECS::ComponentTypeId type = ECS::ComponentRegistry::GetComponentTypeId(name);
    ECS::World world;
    const auto readResult = Load(world, "KeptLink.scene",
                                 "[scene name=\"KeptLink\" version=1]\n[entity id=\"lever\"]\n"
                                 "KeptLinkProbe.Count = 1\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle lever = FindBySceneId(world, "lever");
    const ECS::EntityHandle lamp = world.CreateEntity();
    world.AddComponentImmediate(lamp, Components::MakeName("Lamp"));
    std::vector<std::uint8_t> bytes;
    ASSERT_TRUE(world.CaptureComponentBytes(lever, type, bytes));
    std::memcpy(bytes.data() + sizeof(std::int32_t), &lamp, sizeof(lamp));
    ASSERT_TRUE(world.ApplyComponentBytesImmediate(lever, type, bytes));

    ReloadVersion(world, without);
    (void)SaveLowered(world, "KeptLinkSaved.scene");
    ReloadVersion(world, with);
    EXPECT_EQ(TargetOf(world, lever, type), lamp) << Log();

    ECS::World reopened;
    const auto reopenResult =
        Reload(reopened, EngineCore::GetInstance().GetResolvedAssetRoot() / "KeptLinkSaved.scene");
    ASSERT_TRUE(reopenResult) << reopenResult.Error->message;
    const ECS::EntityHandle target = TargetOf(reopened, FindBySceneId(reopened, "lever"), type);
    ASSERT_TRUE(target.IsValid()) << Log();
    EXPECT_EQ(target, FindBySceneId(reopened, "lamp"));
}

// An array of a struct of the module: the values stay when the struct leaves with the field, and when only the struct
// gets a new member, which changes the size of the field. An element that has the defaults keeps no line. An element
// line that the load could not read keeps its text, also after a write to another element and after a restore.
TEST_F(PrefabLibraryTests, AnOpenSceneKeepsItsValuesOfAnArrayWhoseStructChanges)
{
    const std::string name = "KeptArrayProbe";
    const std::string slot = "KeptArraySlot";
    const ECS::ComponentTypeId slotType = RegisterComponentOf(kVersionedModule, slot, Int32Fields({"Ammo", "Kind"}));
    // The array Slots of three structs with the fields `slotFields`.
    const auto version = [&](std::initializer_list<std::string_view> slotFields)
    {
        constexpr std::uint32_t kSlotCount = 3;
        const std::vector<ECS::FieldInfo> slotTable = Int32Fields(slotFields);
        ECS::FieldInfo slots{"Slots", 0, static_cast<std::uint32_t>(LayoutSize(slotTable)) * kSlotCount,
                             ECS::FieldTypeId::Unknown};
        slots.ElementStruct = slotType;
        return ModuleVersion{{slot, slotTable}, {name, {slots}}};
    };
    const ModuleVersion with = version({"Ammo", "Kind"});
    RegisterVersion(with);
    const ECS::ComponentTypeId type = ECS::ComponentRegistry::GetComponentTypeId(name);
    ECS::World world;
    const auto readResult = Load(world, "KeptArray.scene",
                                 "[scene name=\"KeptArray\" version=1]\n[entity id=\"plain\"]\n"
                                 "KeptArrayProbe.Slots1.Ammo = 30\nKeptArrayProbe.Slots1.Kind = 4\n"
                                 "[entity id=\"unread\"]\n"
                                 "KeptArrayProbe.Slots2.Ammo = 5\nKeptArrayProbe.Slots2.Kind = many\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle plain = FindBySceneId(world, "plain");
    ASSERT_EQ(ModuleField(world, plain, type, 2), 30) << Log();
    SetModuleField(world, FindBySceneId(world, "unread"), type, 0, 1);
    const Scene::WorldSnapshot beforeReload = Scene::CaptureWorldSnapshot(world);

    ReloadVersion(world, {{name, Int32Fields({"Other"})}});
    const std::vector<ECS::PreservedField>* kept = world.GetUnresolvedComponents().FieldsFor(plain);
    ASSERT_NE(kept, nullptr) << Log();
    EXPECT_EQ(kept->size(), 2u);
    const std::string away = SaveLowered(world, "KeptArraySaved.scene");
    EXPECT_EQ(CountOccurrences(away, "keptarrayprobe.slots2.kind = many\n"), 1u) << away;
    EXPECT_EQ(CountOccurrences(away, "keptarrayprobe.slots0.ammo = 1\n"), 1u) << away;
    Scene::RestoreWorldSnapshot(world, beforeReload);
    EXPECT_EQ(SortedLines(SaveLowered(world, "KeptArraySaved.scene")), SortedLines(away)) << "after a restore";
    ReloadVersion(world, with);
    EXPECT_EQ(ModuleField(world, plain, type, 2), 30) << Log();
    EXPECT_EQ(ModuleField(world, plain, type, 3), 4);

    ReloadVersion(world, version({"Ammo", "Weight", "Kind"}));
    EXPECT_EQ(ModuleField(world, plain, type, 3), 30) << Log();
    EXPECT_EQ(ModuleField(world, plain, type, 5), 4);
}

// "Layer20.A" is the line of Layer[20] and of Layer2[0]. When a reload renames one of the two arrays, the value of that
// one goes to no element of the other, also after a restore of values from before the reload. The log names the loss. A
// line that is of no element of the other array waits for its field.
TEST_F(PrefabLibraryTests, AReloadGivesNoValueToAnotherArrayWithTheSameKey)
{
    const std::string name = "KeptNumberedProbe";
    const std::string slot = "KeptNumberedSlot";
    constexpr std::uint32_t kFirstCount = 32;
    constexpr std::uint32_t kSecondCount = 4;
    const ECS::ComponentTypeId slotType = RegisterComponentOf(kVersionedModule, slot, Int32Fields({"A"}));
    const auto arrays = [&](std::string_view first, std::string_view second)
    {
        const std::vector<ECS::FieldInfo> slotTable = Int32Fields({"A"});
        const auto stride = static_cast<std::uint32_t>(LayoutSize(slotTable));
        ECS::FieldInfo big{first, 0, stride * kFirstCount, ECS::FieldTypeId::Unknown};
        ECS::FieldInfo small{second, stride * kFirstCount, stride * kSecondCount, ECS::FieldTypeId::Unknown};
        big.ElementStruct = slotType;
        small.ElementStruct = slotType;
        return ModuleVersion{{slot, slotTable}, {name, {big, small}}};
    };
    RegisterVersion(arrays("Layer", "Layer2"));
    const ECS::ComponentTypeId type = ECS::ComponentRegistry::GetComponentTypeId(name);
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    std::vector<std::uint8_t> zeros((kFirstCount + kSecondCount) * sizeof(std::int32_t), 0);
    ASSERT_TRUE(world.ApplyComponentBytesImmediate(entity, type, zeros));
    SetModuleField(world, entity, type, 3, 4);               // Layer[3]
    SetModuleField(world, entity, type, 20, 7);              // Layer[20]
    SetModuleField(world, entity, type, kFirstCount, 9);     // Layer2[0]: the key of Layer[20]
    SetModuleField(world, entity, type, kFirstCount + 1, 5); // Layer2[1]: the key of Layer[21], which is default
    const Scene::WorldSnapshot beforeReload = Scene::CaptureWorldSnapshot(world);

    ReloadVersion(world, arrays("Layer", "Extra"));
    EXPECT_EQ(ModuleField(world, entity, type, 20), 7) << "Layer[20] has the value of Layer2[0]\n" << Log();
    EXPECT_EQ(ModuleField(world, entity, type, 21), 0) << "Layer[21] has the value of Layer2[1]\n" << Log();
    EXPECT_EQ(CountLines("was left without the stored value of 'Layer2'"), 1u) << Log();
    SetModuleField(world, entity, type, 20, 1);
    Scene::RestoreWorldSnapshot(world, beforeReload);
    EXPECT_EQ(ModuleField(world, entity, type, 20), 7) << "after a restore\n" << Log();
    EXPECT_EQ(ModuleField(world, entity, type, 21), 0) << "after a restore\n" << Log();
    EXPECT_EQ(CountLines("was left without the stored value of 'Layer2'"), 2u) << Log();

    ReloadVersion(world, arrays("Layer", "Layer2"));
    Scene::RestoreWorldSnapshot(world, beforeReload);
    ASSERT_EQ(ModuleField(world, entity, type, kFirstCount), 9) << Log();
    ReloadVersion(world, arrays("Base", "Layer2"));
    EXPECT_EQ(ModuleField(world, entity, type, kFirstCount), 9) << "Layer2[0] has the value of Layer[20]\n" << Log();
    EXPECT_EQ(CountLines("was left without the stored value of 'Layer'"), 1u) << Log();
    ReloadVersion(world, arrays("Layer", "Layer2"));
    EXPECT_EQ(ModuleField(world, entity, type, 3), 4) << Log();
    EXPECT_EQ(ModuleField(world, entity, type, 20), 0) << Log();
}

// "Layer30.A" is a line of Layer[30] only, because an element of Layer3 has no field A. The load cannot read it, so its
// text is kept, and a reload that renames Layer3 takes nothing from Layer.
TEST_F(PrefabLibraryTests, AReloadKeepsAnUnreadLineOfAnArrayThatStays)
{
    const std::string name = "KeptRowsProbe";
    const std::string row = "KeptRowsRow";
    const std::string other = "KeptRowsOther";
    const std::vector<ECS::FieldInfo> rowTable = Int32Fields({"A", "B"});
    const std::vector<ECS::FieldInfo> otherTable = Int32Fields({"C"});
    const ECS::ComponentTypeId rowType = RegisterComponentOf(kVersionedModule, row, rowTable);
    const ECS::ComponentTypeId otherType = RegisterComponentOf(kVersionedModule, other, otherTable);
    const auto version = [&](std::string_view second)
    {
        const auto firstSize = static_cast<std::uint32_t>(LayoutSize(rowTable)) * 32;
        ECS::FieldInfo rows{"Layer", 0, firstSize, ECS::FieldTypeId::Unknown};
        ECS::FieldInfo others{second, firstSize, static_cast<std::uint32_t>(LayoutSize(otherTable)) * 2,
                              ECS::FieldTypeId::Unknown};
        rows.ElementStruct = rowType;
        others.ElementStruct = otherType;
        return ModuleVersion{{row, rowTable}, {other, otherTable}, {name, {rows, others}}};
    };
    RegisterVersion(version("Layer3"));
    ECS::World world;
    const auto readResult = Load(world, "KeptRows.scene",
                                 "[scene name=\"KeptRows\" version=1]\n[entity id=\"unread\"]\n"
                                 "KeptRowsProbe.Layer30.A = many\nKeptRowsProbe.Layer30.B = 6\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const std::string before = SaveLowered(world, "KeptRowsSaved.scene");
    ASSERT_EQ(CountOccurrences(before, "keptrowsprobe.layer30.a = many\n"), 1u) << before;

    ReloadVersion(world, version("Extra"));
    const std::string after = SaveLowered(world, "KeptRowsSaved.scene");
    EXPECT_EQ(CountOccurrences(after, "keptrowsprobe.layer30.a = many\n"), 1u) << after;
    EXPECT_EQ(CountOccurrences(after, "keptrowsprobe.layer30.b = 6\n"), 1u) << after;
    EXPECT_EQ(CountLines("was left without the stored value of 'Layer3'"), 0u) << Log();
}

// No load can read the line of a field with one asset, so its text is kept. A reload makes the field an array, which has
// no line under its own name: the text stays in the file.
TEST_F(PrefabLibraryTests, AReloadThatMakesAFieldAnArrayKeepsItsUnreadLine)
{
    const std::string name = "KeptGrownProbe";
    const auto withMeshes = [&name](std::uint32_t count)
    {
        std::vector<ECS::FieldInfo> table = Int32Fields({"Other"});
        const auto offset = static_cast<std::uint32_t>(LayoutSize(table));
        table.push_back({"Mesh", offset, count * static_cast<std::uint32_t>(GUID::kSize), ECS::FieldTypeId::AssetGuid});
        table.back().AssetCategory = static_cast<std::uint16_t>(AssetType::Prefab);
        return ModuleVersion{{name, table}};
    };
    RegisterVersion({{name, Int32Fields({"Other"})}});
    ECS::World world;
    const auto readResult = Load(world, "KeptGrown.scene",
                                 "[scene name=\"KeptGrown\" version=1]\n[entity id=\"unread\"]\n"
                                 "KeptGrownProbe.Other = 1\nKeptGrownProbe.Mesh = oops\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const std::string line = "keptgrownprobe.mesh = oops\n";

    ReloadVersion(world, withMeshes(1));
    const std::string one = SaveLowered(world, "KeptGrownSaved.scene");
    ASSERT_EQ(CountOccurrences(one, line), 1u) << one << Log();
    ReloadVersion(world, withMeshes(4));
    const std::string array = SaveLowered(world, "KeptGrownSaved.scene");
    EXPECT_EQ(CountOccurrences(array, line), 1u) << array << Log();
}

// An undo step sets a slot of an asset array, and the array goes, comes back and grows. A slot that was empty before
// the step has no line in a file: the undo takes the present line away, and it empties the slot of the longer array.
TEST_F(PrefabLibraryTests, ARestoreEmptiesASlotThatWasEmpty)
{
    const std::string name = "KeptSlotsProbe";
    const GUID stone = Register(Write("KeptStone.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"));
    const auto withSlots = [&name](std::uint32_t count)
    {
        ECS::FieldInfo parts{"Parts", 0, count * static_cast<std::uint32_t>(GUID::kSize), ECS::FieldTypeId::AssetGuid};
        parts.AssetCategory = static_cast<std::uint16_t>(AssetType::Prefab);
        return ModuleVersion{{name, {parts}}};
    };
    RegisterVersion(withSlots(4));
    const ECS::ComponentTypeId type = ECS::ComponentRegistry::GetComponentTypeId(name);
    const ECS::ComponentLayoutRevision layout = ECS::CurrentLayoutRevision();
    std::uint8_t stoneBytes[GUID::kSize];
    stone.WriteBytes(stoneBytes);
    std::vector<std::uint8_t> before(4 * GUID::kSize, 0);
    std::copy(std::begin(stoneBytes), std::end(stoneBytes), before.begin());
    std::vector<std::uint8_t> after = before;
    std::copy(std::begin(stoneBytes), std::end(stoneBytes), after.begin() + 2 * GUID::kSize);
    ECS::World world;
    const ECS::EntityHandle entity = world.CreateEntity();
    ASSERT_TRUE(world.ApplyComponentBytesImmediate(entity, type, after));

    // As the undo and the redo of a paste do.
    const auto restore = [&](const std::vector<std::uint8_t>& bytes)
    {
        ECS::StoredRestoreLog log{.KeepsValuesInScene = true};
        EXPECT_TRUE(ECS::ApplyStoredComponentBytes(world, entity, type, layout, bytes, log));
        const ECS::StoredComponent stored[] = {{entity, type, layout, bytes}};
        if (Scene::KeepStoredValues(world, stored))
            (void)Scene::ResolveKeptComponents(world);
    };
    const auto hasStone = [&](std::size_t slot)
    {
        std::vector<std::uint8_t> bytes;
        EXPECT_TRUE(world.CaptureComponentBytes(entity, type, bytes));
        return bytes.size() >= (slot + 1) * GUID::kSize &&
               std::memcmp(bytes.data() + slot * GUID::kSize, stoneBytes, GUID::kSize) == 0;
    };
    ReloadVersion(world, {{name, Int32Fields({"Other"})}});
    const std::vector<ECS::PreservedField>* lines = world.GetUnresolvedComponents().FieldsFor(entity);
    ASSERT_TRUE(lines && lines->size() == 2u) << Log();
    restore(before);
    lines = world.GetUnresolvedComponents().FieldsFor(entity);
    ASSERT_TRUE(lines && lines->size() == 1u) << Log();
    EXPECT_EQ(lines->front().Field, "Parts0");

    ReloadVersion(world, withSlots(8));
    EXPECT_TRUE(hasStone(0) && !hasStone(2)) << Log();
    restore(after);
    EXPECT_TRUE(hasStone(0) && hasStone(2)) << Log();
    restore(before);
    EXPECT_TRUE(hasStone(0) && !hasStone(2)) << Log();
}

// Two fields get another type, and then a restore gives back values from before the reload. A field has the stored
// value in its new type, and not the one from after the capture. A text that the new type refuses goes into the file. A
// member without an override follows its prefab.
TEST_F(PrefabLibraryTests, ARestoreGivesAFieldThatChangedItsTypeTheStoredValue)
{
    const std::string name = "KeptRestoredProbe";
    std::vector<ECS::FieldInfo> table = Int32Fields({"A"});
    table.push_back(ECS::FieldInfo{"Label", sizeof(std::int32_t), 16, ECS::FieldTypeId::String});
    RegisterVersion({{name, table}});
    const ECS::ComponentTypeId type = ECS::ComponentRegistry::GetComponentTypeId(name);
    Register(Write("KeptRestored.prefab", "[prefab version=1]\n[entity id=\"root\"]\nKeptRestoredProbe.A = 5\n"));
    ECS::World world;
    const auto readResult = Load(world, "KeptRestored.scene",
                                 "[scene name=\"KeptRestored\" version=1]\n"
                                 "[resource id=\"unit\" path=\"KeptRestored.prefab\"]\n"
                                 "[entity id=\"plain\"]\nKeptRestoredProbe.A = 7\nKeptRestoredProbe.Label = \"Gate\"\n"
                                 "[prefab id=\"member\" source=\"unit\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle plain = FindBySceneId(world, "plain");
    const Scene::WorldSnapshot loaded = Scene::CaptureWorldSnapshot(world);
    std::vector<std::uint8_t> bytes;
    ASSERT_TRUE(world.CaptureComponentBytes(plain, type, bytes));
    std::memcpy(bytes.data() + sizeof(std::int32_t), "Door", 5);
    ASSERT_TRUE(world.ApplyComponentBytesImmediate(plain, type, bytes));
    SetModuleField(world, plain, type, 0, 9);

    std::vector<ECS::FieldInfo> retyped = Int32Fields({"A", "Label"});
    retyped.front().Type = ECS::FieldTypeId::Float;
    ReloadVersion(world, {{name, retyped}});
    ASSERT_EQ(std::bit_cast<float>(ModuleField(world, plain, type, 0)), 9.0f) << Log();
    Scene::RestoreWorldSnapshot(world, loaded);
    EXPECT_EQ(std::bit_cast<float>(ModuleField(world, plain, type, 0)), 7.0f) << Log();
    EXPECT_EQ(ModuleField(world, plain, type, 1), 0);
    EXPECT_EQ(std::bit_cast<float>(ModuleField(world, FindBySceneId(world, "member"), type, 0)), 5.0f) << Log();
    const std::string saved = SaveLowered(world, "KeptRestoredSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "keptrestoredprobe.label = \"gate\"\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "door"), 0u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "keptrestoredprobe.a = "), 1u) << saved;
}

// A reload that adds a field and moves another keeps no line: the values go with the bytes.
TEST_F(PrefabLibraryTests, AReloadThatOnlyAddsAndMovesFieldsKeepsNoLine)
{
    const std::string name = "KeptNothingProbe";
    RegisterVersion({{name, Int32Fields({"A", "B"})}});
    const ECS::ComponentTypeId type = ECS::ComponentRegistry::GetComponentTypeId(name);
    ECS::World world;
    const auto readResult = Load(world, "KeptNothing.scene",
                                 "[scene name=\"KeptNothing\" version=1]\n[entity id=\"plain\"]\n"
                                 "KeptNothingProbe.A = 7\nKeptNothingProbe.B = 8\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    ReloadVersion(world, {{name, Int32Fields({"C", "B", "A"})}});
    const ECS::EntityHandle plain = FindBySceneId(world, "plain");
    EXPECT_EQ(ModuleField(world, plain, type, 1), 8) << Log();
    EXPECT_EQ(ModuleField(world, plain, type, 2), 7) << Log();
    const ECS::UnresolvedComponentStore* kept = world.TryGetUnresolvedComponents();
    EXPECT_TRUE(!kept || kept->FieldsEmpty());
    EXPECT_EQ(CountLines("The open scene keeps"), 0u) << Log();
}

// A reload builds again only the prefabs that have a component with a field that came back, each one time. A field
// that goes, a new field and a field that moves build nothing.
TEST_F(PrefabLibraryTests, AReloadBuildsAgainOnlyThePrefabsWhoseComponentGetsAFieldBack)
{
    const std::string name = "SwapCountedProbe";
    const ECS::ComponentTypeId type = RegisterModuleComponent(name, {"A", "B"});
    (void)RegisterModuleComponent("SwapUncountedProbe", {"A", "B"});
    const GUID holder = Register(Write("SwapHolder.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                            "[entity id=\"part\" parent=\"root\"]\n"
                                                            "SwapCountedProbe.A = 11\n"));
    const GUID outer = Register(Write("SwapOuter.prefab", "[prefab version=1]\n"
                                                          "[resource id=\"holder\" path=\"SwapHolder.prefab\"]\n"
                                                          "[entity id=\"root\"]\n"
                                                          "[prefab id=\"holder\" source=\"holder\" parent=\"root\"]\n"));
    const GUID bystander = Register(Write("SwapBystander.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                                  "SwapUncountedProbe.A = 33\n"));
    ECS::World world;
    for (const GUID& prefab : {holder, outer, bystander})
        ASSERT_TRUE(Scene::PlacePrefab(world, prefab, Components::Transform{}, {}).IsValid()) << Log();

    // How often the library built holder, outer and bystander again since the first call.
    using Builds = std::array<std::uint64_t, 3>;
    const auto generations = [this, &holder, &outer, &bystander]
    {
        return Builds{m_Library->FindByGuid(holder)->Generation, m_Library->FindByGuid(outer)->Generation,
                      m_Library->FindByGuid(bystander)->Generation};
    };
    const Builds first = generations();
    const auto builds = [&generations, &first]
    {
        Builds built = generations();
        for (std::size_t index = 0; index < built.size(); ++index)
            built[index] -= first[index];
        return built;
    };

    ReloadModuleComponent(world, type, name, {"B"});
    EXPECT_EQ(builds(), (Builds{0, 0, 0})) << "a field that goes";
    ReloadModuleComponent(world, type, name, {"C", "B"});
    EXPECT_EQ(builds(), (Builds{0, 0, 0})) << "a new field, and a field that moves";
    ReloadModuleComponent(world, type, name, {"C", "B", "A"});
    EXPECT_EQ(builds(), (Builds{1, 1, 0})) << "a field that comes back";
    (void)Scene::ResolveKeptComponents(world);
    EXPECT_EQ(builds(), (Builds{1, 1, 0})) << "a second call";
}

// A module that is not loaded for a time takes no field away: its prefabs keep their values and are not built again.
TEST_F(PrefabLibraryTests, AModuleThatLoadsAgainWithTheSameFieldsBuildsNoPrefabAgain)
{
    const std::string name = "ReturnedProbe";
    const ECS::ComponentTypeId type = RegisterComponentOf("ReturnedGame", name, Int32Fields({"A"}));
    const GUID prefab = Register(Write("Returned.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                          "ReturnedProbe.A = 11\n"));
    ECS::World world;
    ASSERT_TRUE(Scene::PlacePrefab(world, prefab, Components::Transform{}, {}).IsValid()) << Log();
    const Scene::PrefabTemplate* built = m_Library->FindByGuid(prefab);

    PurgeModuleRegistrations("ReturnedGame");
    ASSERT_FALSE(ECS::ComponentFieldRegistry::Has(type));
    (void)Scene::ResolveKeptComponents(world);
    ASSERT_EQ(RegisterComponentOf("ReturnedGame", name, Int32Fields({"A"})), type);
    (void)Scene::ResolveKeptComponents(world);
    EXPECT_EQ(m_Library->FindByGuid(prefab), built);
    const ECS::EntityHandle placed = Scene::PlacePrefab(world, prefab, Components::Transform{}, {});
    EXPECT_EQ(ModuleField(world, placed, type, 0), 11) << Log();
}

// A kept line whose entity is destroyed before the type registers reads back empty, and the log reports it. A save has
// no line for it: the user deleted the object.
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
    const std::string saved = SaveLowered(world, "LateDestroyedSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "latedestroyedlinkprobe.target"), 0u) << saved;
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

// Two parts with a link: the prefab leaves the one of `lever` empty and points the one of `bell` at `door`.
constexpr std::string_view kTowerPrefab = "[prefab version=1]\n"
                                          "[entity id=\"root\"]\n"
                                          "[entity id=\"door\" parent=\"root\"]\n"
                                          "[entity id=\"lever\" parent=\"root\"]\n"
                                          "PrefabLinkProbe\n"
                                          "[entity id=\"bell\" parent=\"root\"]\n"
                                          "PrefabLinkProbe.Target = \"door\"\n"
                                          "[entity id=\"sky\" parent=\"root\"]\n"
                                          "SkyEnvironment.SunLight = \"door\"\n";

// The links of an instance's parts to an object that the scene no longer has are saved empty. The file opens, and no
// part takes the link of the prefab back.
TEST_F(PrefabLibraryTests, ALinkOfAPartToADeletedObjectIsSavedEmpty)
{
    Register(Write("Tower.prefab", kTowerPrefab));
    ECS::World world;
    const auto readResult = Load(world, "Moat.scene",
                                 "[scene name=\"Moat\" version=1]\n"
                                 "[resource id=\"tower\" path=\"Tower.prefab\"]\n"
                                 "[entity id=\"gate\"]\n"
                                 "[prefab id=\"tower\" source=\"tower\"]\n"
                                 "lever/PrefabLinkProbe.Target = \"gate\"\n"
                                 "bell/PrefabLinkProbe.Target = \"gate\"\n"
                                 "sky/SkyEnvironment.SunLight = \"gate\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_EQ(LinkedSceneId(world, FindBySceneId(world, "tower.lever")), "gate") << Log();
    ASSERT_EQ(LinkedSceneId(world, FindBySceneId(world, "tower.bell")), "gate") << Log();
    world.DestroyEntityImmediate(FindBySceneId(world, "gate"));

    const std::string saved = SaveLowered(world, "MoatSaved.scene");
    ECS::World reopened;
    const auto reread = Reload(reopened, EngineCore::GetInstance().GetResolvedAssetRoot() / "MoatSaved.scene");
    ASSERT_TRUE(reread) << reread.Error->message << "\n" << saved;
    for (const char* part : {"tower.lever", "tower.bell"})
    {
        const auto* link = reopened.GetComponent<PrefabLinkProbe>(FindBySceneId(reopened, part));
        ASSERT_NE(link, nullptr) << part << "\n" << saved;
        EXPECT_FALSE(link->Target.IsValid()) << part << "\n" << saved;
    }
    const auto* sky = reopened.GetComponent<Components::SkyEnvironment>(FindBySceneId(reopened, "tower.sky"));
    ASSERT_NE(sky, nullptr) << saved;
    EXPECT_FALSE(sky->SunLight.IsValid()) << saved;
}

// A link of the prefab to a part that a person deletes in the instance is empty in both, so it is no override.
TEST_F(PrefabLibraryTests, ALinkToADeletedPartIsNoOverride)
{
    Register(Write("Tower.prefab", kTowerPrefab));
    ECS::World world;
    const auto readResult = Load(world, "Ruin.scene",
                                 "[scene name=\"Ruin\" version=1]\n"
                                 "[resource id=\"tower\" path=\"Tower.prefab\"]\n"
                                 "[prefab id=\"tower\" source=\"tower\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_EQ(LinkedSceneId(world, FindBySceneId(world, "tower.bell")), "tower.door") << Log();
    world.DestroyEntityImmediate(FindBySceneId(world, "tower.door"));

    const std::string saved = SaveLowered(world, "RuinSaved.scene");
    EXPECT_NE(saved.find("-entity door"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("bell/"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("sky/"), std::string::npos) << saved;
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

    // One file cannot hold two instances with one id, so the save gives the second one a new id. The door follows it.
    const std::string saved = SaveLowered(world, "BothBanks.scene");
    EXPECT_EQ(CountOccurrences(saved, "prefablinkprobe.target = \"vault.door\"\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "prefablinkprobe.target = \"vault_2.door\"\n"), 1u) << saved;
    EXPECT_EQ(LinkedSceneId(world, annexLever), "vault_2.door");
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

// A field names a part with a long path by the path, and a save writes the path again.
TEST_F(PrefabLibraryTests, AnEntityFieldThatNamesAMemberWithALongPathKeepsItsLinkThroughASaveAndALoad)
{
    const std::string member(30, 'd');
    const std::string instance(80, 'v');
    const std::string path = instance + "." + member;
    Register(Write("LongVault.prefab", "[prefab version=1]\n"
                                       "[entity id=\"root\"]\n"
                                       "[entity id=\"" + member + "\" parent=\"root\"]\n"));
    ECS::World world;
    const auto readResult = Load(world, "LongBank.scene",
                                 "[scene name=\"LongBank\" version=1]\n"
                                 "[resource id=\"vault\" path=\"LongVault.prefab\"]\n"
                                 "[entity id=\"lever\"]\n"
                                 "PrefabLinkProbe.Target = \"" + path + "\"\n"
                                 "[prefab id=\"" + instance + "\" source=\"vault\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(LinkedSceneId(world, FindBySceneId(world, "lever")), path) << Log();

    const std::string saved = SaveLowered(world, "LongBankSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "prefablinkprobe.target = \"" + path + "\"\n"), 1u) << saved;
    ECS::World reopened;
    const auto reread = Reload(reopened, EngineCore::GetInstance().GetResolvedAssetRoot() / "LongBankSaved.scene");
    ASSERT_TRUE(reread) << reread.Error->message;
    EXPECT_EQ(LinkedSceneId(reopened, FindBySceneId(reopened, "lever")), path) << Log();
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

// The lines of the [prefab] section of the instance `id` in the lowered scene text `saved` that start with `prefix`,
// in file order.
std::vector<std::string> SectionLinesOf(const std::string& saved, std::string_view id, std::string_view prefix)
{
    std::vector<std::string> lines;
    const std::string header = "[prefab id=\"" + std::string(id) + "\"";
    bool inSection = false;
    for (const std::string_view line : Split(saved, '\n'))
    {
        if (line.starts_with('['))
            inSection = line.starts_with(header);
        else if (inSection && line.starts_with(prefix))
            lines.emplace_back(line);
    }
    return lines;
}

// The gain at `index` of the PrefabArrayProbe of the entity with the scene id `id`, or -1.
float GainOf(ECS::World& world, std::string_view id, int index)
{
    const auto* probe = world.GetComponent<PrefabArrayProbe>(FindBySceneId(world, id));
    return probe ? probe->Gains[index] : -1.0f;
}

constexpr std::string_view kGatePrefab = "[prefab version=1]\n"
                                         "[entity id=\"root\"]\n"
                                         "[entity id=\"door\" parent=\"root\"]\n"
                                         "[entity id=\"knob\" parent=\"door\"]\n"
                                         "[entity id=\"lever\" parent=\"root\"]\n"
                                         "Transform.position = (0, 0, 0)\n"
                                         "PrefabLinkProbe.Target = \"door\"\n"
                                         "PrefabArrayProbe.Gains = [1, 1, 1]\n";

// A save of four instances whose lever holds a link, a Transform and an array writes the override lines that each
// instance changes and no other line. A link that names the instance's own door, as the prefab does, is no override.
TEST_F(PrefabLibraryTests, EachInstanceSavesOnlyTheFieldsItChangesOfAMemberWithALinkATransformAndAnArray)
{
    Register(Write("Gate.prefab", kGatePrefab));
    ECS::World world;
    const auto readResult = Load(world, "Gates.scene",
                                 "[scene name=\"Gates\" version=1]\n"
                                 "[resource id=\"gate\" path=\"Gate.prefab\"]\n"
                                 "[prefab id=\"g0\" source=\"gate\"]\n"
                                 "[prefab id=\"g1\" source=\"gate\"]\n"
                                 "lever/PrefabLinkProbe.Target = \"g1.door.knob\"\n"
                                 "[prefab id=\"g2\" source=\"gate\"]\n"
                                 "lever/Transform.position = (1, 2, 3)\n"
                                 "lever/PrefabArrayProbe.Gains = [2, 3, 4]\n"
                                 "[prefab id=\"g3\" source=\"gate\"]\n"
                                 "lever/PrefabLinkProbe.Target = \"g0.door\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_TRUE(readResult.Degradation.skips.empty()) << Log();

    const std::string saved = SaveLowered(world, "GatesSaved.scene");
    using Lines = std::vector<std::string>;
    EXPECT_EQ(SectionLinesOf(saved, "g0", "lever/"), Lines{}) << saved;
    EXPECT_EQ(SectionLinesOf(saved, "g1", "lever/"), Lines{"lever/prefablinkprobe.target = \"g1.door.knob\""})
        << saved;
    EXPECT_EQ(SectionLinesOf(saved, "g2", "lever/"),
              (Lines{"lever/prefabarrayprobe.gains = [2, 3, 4]", "lever/transform.position = (1, 2, 3)"}))
        << saved;
    EXPECT_EQ(SectionLinesOf(saved, "g3", "lever/"), Lines{"lever/prefablinkprobe.target = \"g0.door\""}) << saved;

    ECS::World reopened;
    const auto reread = Reload(reopened, EngineCore::GetInstance().GetResolvedAssetRoot() / "GatesSaved.scene");
    ASSERT_TRUE(reread) << reread.Error->message;
    EXPECT_EQ(LinkedSceneId(reopened, FindBySceneId(reopened, "g0.lever")), "g0.door") << saved;
    EXPECT_EQ(LinkedSceneId(reopened, FindBySceneId(reopened, "g1.lever")), "g1.door.knob") << saved;
    EXPECT_EQ(LinkedSceneId(reopened, FindBySceneId(reopened, "g2.lever")), "g2.door") << saved;
    EXPECT_EQ(LinkedSceneId(reopened, FindBySceneId(reopened, "g3.lever")), "g0.door") << saved;
    EXPECT_EQ(GainOf(reopened, "g0.lever", 1), 1.0f) << saved;
    EXPECT_EQ(GainOf(reopened, "g2.lever", 1), 3.0f) << saved;
    const auto* movedLever = reopened.GetComponent<Components::Transform>(FindBySceneId(reopened, "g2.lever"));
    ASSERT_NE(movedLever, nullptr) << saved;
    EXPECT_EQ(movedLever->Position.Y, 2.0) << saved;
    const std::string resaved = SaveLowered(reopened, "GatesSaved2.scene");
    EXPECT_EQ(resaved.substr(resaved.find('\n')), saved.substr(saved.find('\n'))) << "the header line names the file";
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
    EXPECT_EQ(readResult.Degradation.DroppedCount(), 0u) << Log();
    const std::string saved = SaveLowered(world, "RemovedMemberSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "lever/prefablinkprobe.target = \"west.door\"\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "door.knob/prefablinkprobe.target = \"west.door.knob\"\n"), 1u) << saved;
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

// Writes `text` to the prefab `file` and reports the change as the file watcher does.
void ChangeOnDisk(Scene::PrefabLibrary& library, const std::filesystem::path& file, const GUID& prefab,
                  std::string_view text)
{
    std::ofstream(file, std::ios::binary | std::ios::trunc) << text;
    const GUID changed[] = {prefab};
    library.RebuildChanged(changed);
}

// The rows of `report` that name the parent of an object.
std::vector<Scene::SceneDegradation::Skip> ParentRows(const Scene::SceneDegradation& report)
{
    std::vector<Scene::SceneDegradation::Skip> rows;
    std::ranges::copy_if(report.skips, std::back_inserter(rows),
                         [](const auto& skip)
                         { return skip.component.empty() && skip.field == "parent"; });
    return rows;
}

// The scene id of the parent of the entity `id`, or "<none>".
std::string ParentIdOf(ECS::World& world, std::string_view id)
{
    const auto* parent = world.GetComponent<Components::Parent>(FindBySceneId(world, id));
    const auto* tag = parent ? world.GetComponent<Components::SceneEntityTag>(parent->Entity) : nullptr;
    return tag ? std::string(tag->View()) : "<none>";
}

constexpr std::string_view kRootOnlyPrefab = "[prefab version=1]\n[entity id=\"root\"]\n";
constexpr std::string_view kMothScene = "[scene name=\"Moth\" version=1]\n"
                                        "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                        "[prefab id=\"crate\" source=\"crate\"]\n"
                                        "[entity id=\"moth\" parent=\"crate.lid.handle\"]\n"
                                        "Transform.position = (0, 0, 3)\n"
                                        "[prefab id=\"sign\" source=\"crate\" parent=\"crate.lid.handle\"]\n";

// A prefab loses the part that an entity and an instance of a scene are under. The scene opens, each of them is under
// the nearest part above the lost one, and the load report names it. A save writes the new parent, so the next load
// has no row.
TEST_F(PrefabLibraryTests, AnObjectUnderAPartThatThePrefabLosesGoesToTheNearestPart)
{
    Register(Write("Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"lid\" parent=\"root\"]\n"));
    ECS::World world;
    const auto readResult = Load(world, "Moth.scene", kMothScene);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(ParentIdOf(world, "moth"), "crate.lid") << Log();
    EXPECT_EQ(ParentIdOf(world, "sign"), "crate.lid") << Log();

    const auto rows = ParentRows(readResult.Degradation);
    ASSERT_EQ(rows.size(), 2u) << Log();
    EXPECT_EQ(readResult.Degradation.skips.size(), 2u) << Log();
    EXPECT_EQ(rows[0].entityId, "moth");
    EXPECT_EQ(rows[0].entityHandle, FindBySceneId(world, "moth"));
    EXPECT_EQ(rows[0].file.filename(), "Moth.scene");
    EXPECT_EQ(rows[0].line, 4);
    EXPECT_FALSE(rows[0].preserved);
    EXPECT_EQ(rows[0].message,
              "parent=\"crate.lid.handle\" names the part \"lid.handle\", which Crate.prefab does not have. \"moth\" is "
              "under \"crate.lid\" now, and its place can be wrong. Move it where it belongs, or put the part back in the "
              "prefab and open the file again before you save.");
    EXPECT_EQ(rows[1].entityId, "sign");
    EXPECT_EQ(rows[1].line, 6);

    const std::string saved = SaveLowered(world, "MothSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "[entity id=\"moth\" parent=\"crate.lid\"]\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "transform.position = (0, 0, 3)\n"), 1u) << saved;
    ECS::World reopened;
    const auto reread = Reload(reopened, EngineCore::GetInstance().GetResolvedAssetRoot() / "MothSaved.scene");
    ASSERT_TRUE(reread) << reread.Error->message;
    EXPECT_FALSE(reread.Degradation.IsDegraded()) << Log();
    EXPECT_EQ(ParentIdOf(reopened, "moth"), "crate.lid");
    EXPECT_EQ(ParentIdOf(reopened, "sign"), "crate.lid");
}

// The same when the prefab keeps no part above the lost one but its root, for a game save.
TEST_F(PrefabLibraryTests, AGameSaveOpensAfterThePrefabLosesThePartThatAnObjectIsUnder)
{
    const std::filesystem::path prefab = Write("Crate.prefab", kCratePrefab);
    ECS::World world;
    const auto readResult = Load(world, "Moth.scene", kMothScene);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_FALSE(readResult.Degradation.IsDegraded()) << Log();
    ASSERT_EQ(ParentIdOf(world, "moth"), "crate.lid.handle");
    Scene::SceneWriteOptions options;
    options.assetResolver = &*m_Resolver;
    options.writeSimulationTick = true;
    const std::filesystem::path save = EngineCore::GetInstance().GetResolvedAssetRoot() / "Game.scene";
    ASSERT_TRUE(Scene::WriteSceneFile(world, save, options));

    ChangeOnDisk(*m_Library, prefab, Register(prefab), kRootOnlyPrefab);
    ECS::World loaded;
    const auto reread = Reload(loaded, save);
    ASSERT_TRUE(reread) << reread.Error->message;
    EXPECT_EQ(ParentIdOf(loaded, "moth"), "crate") << Log();
    EXPECT_EQ(ParentIdOf(loaded, "sign"), "crate") << Log();
    EXPECT_EQ(ParentRows(reread.Degradation).size(), 2u) << Log();
}

// An instance that removes the part itself is not a change of the prefab, and the row says so.
TEST_F(PrefabLibraryTests, AnObjectUnderAPartThatItsInstanceRemovesGoesToTheNearestPart)
{
    Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const auto readResult = Load(world, "Moth.scene",
                                 "[scene name=\"Moth\" version=1]\n"
                                 "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                 "[prefab id=\"crate\" source=\"crate\"]\n"
                                 "-entity lid\n"
                                 "[entity id=\"moth\" parent=\"crate.lid.handle\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(ParentIdOf(world, "moth"), "crate") << Log();
    const auto rows = ParentRows(readResult.Degradation);
    ASSERT_EQ(rows.size(), 1u) << Log();
    EXPECT_EQ(rows[0].message, "parent=\"crate.lid.handle\" names the part \"lid.handle\", which this instance removes. "
                               "\"moth\" is under \"crate\" now, and its place can be wrong. Move it where it belongs.");
}

// A scene that was saved in another encoding can have a path that is not UTF-8 text. The GUID finds the prefab, and the
// row names no file: on Windows such text is no path.
TEST_F(PrefabLibraryTests, TheRowOfALostPartNamesNoFileWhenThePathOfThePrefabIsNotUtf8)
{
    const GUID crate = Register(Write("Crate.prefab", kRootOnlyPrefab));
    ECS::World world;
    const auto readResult = Load(world, "Moth.scene",
                                 "[scene name=\"Moth\" version=1]\n"
                                 "[resource id=\"crate\" path=\"\xFF.prefab\" guid=\"" + crate.ToString() + "\"]\n"
                                 "[prefab id=\"crate\" source=\"crate\"]\n"
                                 "[entity id=\"moth\" parent=\"crate.lid\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(ParentIdOf(world, "moth"), "crate") << Log();
    const auto rows = ParentRows(readResult.Degradation);
    ASSERT_EQ(rows.size(), 1u) << Log();
    EXPECT_EQ(rows[0].message, "parent=\"crate.lid\" names the part \"lid\", which its prefab does not have. \"moth\" is "
                               "under \"crate\" now, and its place can be wrong. Move it where it belongs, or put the "
                               "part back in the prefab and open the file again before you save.");
}

// The parts of a subscene have the id of the subscene in front of their own.
TEST_F(PrefabLibraryTests, AnObjectOfASubsceneUnderAPartThatThePrefabLosesGoesToTheNearestPart)
{
    Register(Write("Crate.prefab", kRootOnlyPrefab));
    Write("Moth.scene", kMothScene);
    ECS::World world;
    const auto readResult = Load(world, "Garden.scene",
                                 "[scene name=\"Garden\" version=1]\n"
                                 "[resource id=\"shed\" path=\"Moth.scene\"]\n"
                                 "[subscene id=\"shed\" source=\"shed\"]\nenabled = true\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(ParentIdOf(world, "shed.moth"), "shed.crate") << Log();
    const auto rows = ParentRows(readResult.Degradation);
    ASSERT_EQ(rows.size(), 2u) << Log();
    EXPECT_EQ(rows[0].entityId, "shed.moth");
    EXPECT_EQ(rows[0].file.filename(), "Moth.scene");
}

// The prefab file of a wing: a plank, and a second vault with a plank of its own, under the door of the vault "west".
// The section of the second vault is in front of the section that it is under.
constexpr std::string_view kWingPrefab = "[prefab version=1]\n"
                                         "[resource id=\"vault\" path=\"Vault.prefab\"]\n"
                                         "[entity id=\"root\"]\n"
                                         "[prefab id=\"east\" source=\"vault\" parent=\"west.door\"]\n"
                                         "[prefab id=\"west\" source=\"vault\" parent=\"root\"]\n"
                                         "[entity id=\"plank\" parent=\"west.door\"]\n"
                                         "[entity id=\"nail\" parent=\"plank\"]\n"
                                         "[entity id=\"peg\" parent=\"east.door\"]\n";
constexpr std::string_view kPalaceScene = "[scene name=\"Palace\" version=1]\n"
                                          "[resource id=\"wing\" path=\"Wing.prefab\"]\n"
                                          "[prefab id=\"wing\" source=\"wing\"]\n"
                                          "west.door.plank.nail/Name.value = \"Bent\"\n";

// A prefab loses a part that objects of another prefab are under. Each scene with the outer prefab opens. Each object goes
// under the nearest part and keeps its address, so a line of a scene reaches it and a save writes no removed part.
TEST_F(PrefabLibraryTests, AnObjectOfAPrefabUnderAPartThatANestedPrefabLosesGoesToTheNearestPart)
{
    Register(Write("Vault.prefab", kRootOnlyPrefab));
    Register(Write("Wing.prefab", kWingPrefab));
    ECS::World world;
    const auto readResult = Load(world, "Palace.scene", kPalaceScene);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(ParentIdOf(world, "wing.west.door.plank"), "wing.west") << Log();
    EXPECT_EQ(ParentIdOf(world, "wing.west.door.east"), "wing.west") << Log();
    EXPECT_EQ(ParentIdOf(world, "wing.west.door.east.door.peg"), "wing.west.door.east") << Log();
    EXPECT_EQ(NameOf(world, FindBySceneId(world, "wing.west.door.plank.nail")), "Bent") << Log();

    const auto rows = ParentRows(readResult.Degradation);
    ASSERT_EQ(rows.size(), 3u) << Log();
    EXPECT_EQ(readResult.Degradation.skips.size(), 3u) << Log();
    EXPECT_EQ(rows[0].entityId, "wing.west.door.plank");
    EXPECT_EQ(rows[0].file.filename(), "Wing.prefab");
    EXPECT_EQ(rows[0].line, 6);
    EXPECT_TRUE(rows[0].message.ends_with("Write another parent in this file, or put the part back in the prefab."))
        << rows[0].message;
    EXPECT_NE(rows[0].message.find("\"door\", which Vault.prefab does not have"), std::string::npos) << rows[0].message;
    EXPECT_EQ(rows[1].entityId, "wing.west.door.east.door.peg");
    EXPECT_EQ(rows[2].entityId, "wing.west.door.east");

    const std::string saved = SaveLowered(world, "PalaceSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "west.door.plank.nail/name.value = \"bent\"\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "entity"), 0u) << saved;
}

// The changes that a scene has on an object of the outer prefab: its name, its place, a reference to it, an object under
// it, and its removal in a second instance. They stay when the nested prefab loses the part above the object, in the open
// scene and in one that opens later, and when the part comes back.
TEST_F(PrefabLibraryTests, ASceneKeepsItsChangesOnAnObjectWhenANestedPrefabLosesThePartAboveIt)
{
    const std::filesystem::path vault = Write("Vault.prefab", kVaultPrefab);
    const GUID vaultGuid = Register(vault);
    Register(Write("Wing.prefab", kWingPrefab));
    ECS::World world;
    const auto readResult = Load(world, "Palace.scene",
                                 "[scene name=\"Palace\" version=1]\n"
                                 "[resource id=\"wing\" path=\"Wing.prefab\"]\n"
                                 "[entity id=\"lever\"]\n"
                                 "PrefabLinkProbe.Target = \"wing.west.door.plank\"\n"
                                 "[entity id=\"lamp\" parent=\"wing.west.door.plank\"]\n"
                                 "[prefab id=\"wing\" source=\"wing\"]\n"
                                 "west.door.plank/Name.value = \"Bent\"\n"
                                 "west.door.plank/Transform.position = (1, 2, 3)\n"
                                 "[prefab id=\"annex\" source=\"wing\"]\n"
                                 "-entity west.door.plank\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_FALSE(readResult.Degradation.IsDegraded()) << Log();
    const ECS::EntityHandle plank = FindBySceneId(world, "wing.west.door.plank");
    ASSERT_TRUE(plank.IsValid());
    ASSERT_EQ(ParentIdOf(world, "wing.west.door.plank"), "wing.west.door");
    const std::string saved = SaveLowered(world, "Palace.scene");
    const std::string onDisk = ReadText(EngineCore::GetInstance().GetResolvedAssetRoot() / "Palace.scene");
    for (const std::string_view line :
         {"west.door.plank/name.value = \"bent\"\n", "west.door.plank/transform.position = (1, 2, 3)\n",
          "-entity west.door.plank\n", "prefablinkprobe.target = \"wing.west.door.plank\"\n",
          "[entity id=\"lamp\" parent=\"wing.west.door.plank\"]\n"})
        ASSERT_EQ(CountOccurrences(saved, line), 1u) << line << saved;
    const std::size_t countBefore = world.GetEntityCount();

    ChangeOnDisk(*m_Library, vault, vaultGuid, kRootOnlyPrefab);
    EXPECT_EQ(FindBySceneId(world, "wing.west.door.plank"), plank) << Log();
    EXPECT_EQ(ParentIdOf(world, "wing.west.door.plank"), "wing.west");
    EXPECT_EQ(ParentIdOf(world, "wing.west.door.plank.nail"), "wing.west.door.plank");
    EXPECT_EQ(ParentIdOf(world, "lamp"), "wing.west.door.plank");
    EXPECT_FALSE(FindBySceneId(world, "annex.west.door.plank").IsValid()) << "a removed object is back";
    EXPECT_EQ(SaveLowered(world, "Palace.scene"), saved);
    EXPECT_EQ(CountLines("Prefab Wing.prefab: entity \"west.door.plank\" at Wing.prefab:6: parent=\"west.door\" names"),
              1u)
        << Log();
    EXPECT_EQ(CountLines("could not be rebuilt"), 0u) << Log();

    ECS::World later;
    const auto readLater = Load(later, "PalaceLater.scene", onDisk);
    ASSERT_TRUE(readLater) << readLater.Error->message;
    EXPECT_EQ(readLater.Degradation.skips.size(), ParentRows(readLater.Degradation).size()) << Log();
    EXPECT_EQ(later.GetEntityCount(), world.GetEntityCount());
    EXPECT_EQ(ParentIdOf(later, "wing.west.door.plank"), "wing.west");
    EXPECT_EQ(SaveLowered(later, "Palace.scene"), saved);

    ChangeOnDisk(*m_Library, vault, vaultGuid, kVaultPrefab);
    EXPECT_EQ(FindBySceneId(world, "wing.west.door.plank"), plank) << Log();
    EXPECT_EQ(ParentIdOf(world, "wing.west.door.plank"), "wing.west.door");
    EXPECT_EQ(SaveLowered(world, "Palace.scene"), saved);
    EXPECT_EQ(world.GetEntityCount(), countBefore) << "a copy of the prefab is left in the scene";
}

// An instance of a scene removes the part that the nested prefab loses then. The objects that were under the part stay
// removed, in the open scene and in one that opens later.
TEST_F(PrefabLibraryTests, AnObjectUnderAPartThatTheSceneRemovesDoesNotComeBackWhenThePrefabLosesThePart)
{
    const std::filesystem::path vault = Write("Vault.prefab", kVaultPrefab);
    const GUID vaultGuid = Register(vault);
    Register(Write("Wing.prefab", kWingPrefab));
    constexpr std::string_view kPalace = "[scene name=\"Palace\" version=1]\n"
                                         "[resource id=\"wing\" path=\"Wing.prefab\"]\n"
                                         "[prefab id=\"wing\" source=\"wing\"]\n"
                                         "-entity west.door\n";
    ECS::World open;
    const auto readResult = Load(open, "Palace.scene", kPalace);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_FALSE(readResult.Degradation.IsDegraded()) << Log();
    ASSERT_EQ(open.GetEntityCount(), 2u);

    ChangeOnDisk(*m_Library, vault, vaultGuid, kRootOnlyPrefab);
    EXPECT_EQ(open.GetEntityCount(), 2u) << Log();
    ECS::World later;
    const auto readLater = Load(later, "PalaceLater.scene", kPalace);
    ASSERT_TRUE(readLater) << readLater.Error->message;
    EXPECT_EQ(later.GetEntityCount(), 2u) << Log();
    const std::string saved = SaveLowered(open, "Palace.scene");
    EXPECT_EQ(CountOccurrences(saved, "-entity west.door.plank\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "-entity west.door.east\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "-entity"), 2u) << saved;
    EXPECT_EQ(SaveLowered(later, "Palace.scene"), saved);
}

// The nested prefab has a part of its own with the id of the object, where the object goes. They stay two parts, with an
// address each: for a scene that opens, for a removal of one of them, for a copy, and for a prefab made from them.
TEST_F(PrefabLibraryTests, AnObjectUnderALostPartIsNotThePartOfTheNestedPrefabWithItsId)
{
    Register(Write("Vault.prefab", std::string(kRootOnlyPrefab) +
                                       "[entity id=\"plank\" parent=\"root\"]\nName.value = \"Own\"\n"));
    Register(Write("Wing.prefab", kWingPrefab));
    ECS::World world;
    const auto readResult = Load(world, "Palace.scene",
                                 "[scene name=\"Palace\" version=1]\n"
                                 "[resource id=\"wing\" path=\"Wing.prefab\"]\n"
                                 "[entity id=\"palace\"]\n"
                                 "[prefab id=\"annex\" source=\"wing\" parent=\"palace\"]\n"
                                 "-entity west.plank\n"
                                 "[prefab id=\"wing\" source=\"wing\" parent=\"palace\"]\n"
                                 "west.door.plank/Name.value = \"Bent\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(NameOf(world, FindBySceneId(world, "wing.west.plank")), "Own") << Log();
    EXPECT_EQ(NameOf(world, FindBySceneId(world, "wing.west.door.plank")), "Bent") << Log();
    EXPECT_EQ(ParentIdOf(world, "wing.west.door.plank"), "wing.west");
    EXPECT_FALSE(FindBySceneId(world, "annex.west.plank").IsValid());
    EXPECT_TRUE(FindBySceneId(world, "annex.west.door.plank").IsValid()) << Log();

    const ECS::EntityHandle copy = CopySubtree(world, FindBySceneId(world, "wing"));
    const std::string saved = SaveLowered(world, "PalaceSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "west.door.plank/name.value = \"bent\"\n"), 2u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "-entity west.plank\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "entity"), 2u) << saved;

    const std::filesystem::path file = EngineCore::GetInstance().GetResolvedAssetRoot() / "Palace.prefab";
    std::string error;
    ASSERT_FALSE(Scene::CreatePrefab(world, FindBySceneId(world, "palace"), file, error).Prefab.IsNull()) << error;
    EXPECT_EQ(NameOf(world, FindBySceneId(world, "palace.wing.west.door.plank")), "Bent") << Log();
    EXPECT_EQ(NameOf(world, FindBySceneId(world, "palace.wing.west.plank")), "Own") << Log();
    const std::string text = ReadText(file);
    EXPECT_EQ(CountOccurrences(text, "west.door.plank/Name.value = \"Bent\"\n"), 2u) << text;
    EXPECT_EQ(CountOccurrences(text, "-entity west.plank\n"), 1u) << text;
    EXPECT_EQ(CountOccurrences(text, "[entity"), 1u) << text;
}

// A variant removes two parts of its base and has objects of its own: some under one of these parts, and one with the
// address of the other. The lines remove the parts of the base only.
TEST_F(PrefabLibraryTests, AVariantThatRemovesAPartOfItsBaseKeepsItsOwnObjects)
{
    Register(Write("Vault.prefab", kRootOnlyPrefab));
    Register(Write("Lamp.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                  "[entity id=\"arm\" parent=\"root\"]\n[entity id=\"joint\" parent=\"arm\"]\n"
                                  "[entity id=\"shade\" parent=\"root\"]\nName.value = \"Glass\"\n"));
    Register(Write("Tall.prefab", "[prefab version=1]\n[resource id=\"lamp\" path=\"Lamp.prefab\"]\n"
                                  "[resource id=\"vault\" path=\"Vault.prefab\"]\n"
                                  "[prefab id=\"root\" source=\"lamp\"]\n-entity arm\n-entity shade\n"
                                  "[entity id=\"bulb\" parent=\"root.arm\"]\n[entity id=\"wire\" parent=\"bulb\"]\n"
                                  "[prefab id=\"box\" source=\"vault\" parent=\"root.arm\"]\n"
                                  "[entity id=\"shade\" parent=\"root\"]\nName.value = \"Paper\"\n"));
    ECS::World world;
    const auto readResult = Load(world, "Yard.scene", "[scene name=\"Yard\" version=1]\n"
                                                      "[resource id=\"tall\" path=\"Tall.prefab\"]\n"
                                                      "[prefab id=\"tall\" source=\"tall\"]\n"
                                                      "arm.bulb/Name.value = \"Bright\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(world.GetEntityCount(), 5u) << Log();
    EXPECT_FALSE(FindBySceneId(world, "tall.arm").IsValid());
    EXPECT_FALSE(FindBySceneId(world, "tall.arm.joint").IsValid());
    EXPECT_EQ(ParentIdOf(world, "tall.arm.bulb"), "tall") << Log();
    EXPECT_EQ(NameOf(world, FindBySceneId(world, "tall.arm.bulb")), "Bright");
    EXPECT_EQ(ParentIdOf(world, "tall.arm.bulb.wire"), "tall.arm.bulb");
    EXPECT_EQ(ParentIdOf(world, "tall.arm.box"), "tall");
    EXPECT_EQ(NameOf(world, FindBySceneId(world, "tall.shade")), "Paper");
    const auto rows = ParentRows(readResult.Degradation);
    ASSERT_EQ(rows.size(), 2u) << Log();
    EXPECT_EQ(readResult.Degradation.skips.size(), 2u) << Log();
    for (const auto& row : rows)
    {
        EXPECT_NE(row.message.find("which this instance removes"), std::string::npos) << row.message;
        EXPECT_TRUE(row.message.ends_with("its place can be wrong. Write another parent in this file.")) << row.message;
    }
    const std::string saved = SaveLowered(world, "Yard.scene");
    EXPECT_EQ(CountOccurrences(saved, "arm.bulb/name.value = \"bright\"\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "-entity"), 0u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "[entity"), 0u) << saved;
}

// The nested prefab lost the part that an object of the outer prefab is under, and it has a part with the id of the
// object. After an unpack of the outer instance, and in a copy of the nested one, the two have different identities.
TEST_F(PrefabLibraryTests, AnObjectUnderALostPartKeepsAnIdentityOfItsOwnAfterAnUnpackAndInACopy)
{
    Register(Write("Vault.prefab", std::string(kRootOnlyPrefab) +
                                       "[entity id=\"plank\" parent=\"root\"]\nName.value = \"Own\"\n"));
    Register(Write("Wing.prefab", "[prefab version=1]\n[resource id=\"vault\" path=\"Vault.prefab\"]\n"
                                  "[entity id=\"root\"]\n[prefab id=\"west\" source=\"vault\" parent=\"root\"]\n"
                                  "[entity id=\"plank\" parent=\"west.door\"]\nName.value = \"Oak\"\n"));
    ECS::World world;
    const auto readResult = Load(world, "Palace.scene", "[scene name=\"Palace\" version=1]\n"
                                                        "[resource id=\"wing\" path=\"Wing.prefab\"]\n"
                                                        "[prefab id=\"wing\" source=\"wing\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle west = FindBySceneId(world, "wing.west");
    const ECS::EntityHandle copy = CopySubtree(world, west);
    world.RemoveComponentImmediate<Components::Parent>(copy);
    std::string error;
    ASSERT_FALSE(
        Scene::UnpackPrefabInstance(world, FindBySceneId(world, "wing"), Scene::PrefabUnpackDepth::Outer, error).empty())
        << error;
    ASSERT_NE(TagOf(world, west), TagOf(world, copy));
    for (const std::string& instance : {TagOf(world, west), TagOf(world, copy)})
    {
        EXPECT_EQ(NameOf(world, FindBySceneId(world, instance + ".plank")), "Own") << instance;
        EXPECT_EQ(NameOf(world, FindBySceneId(world, instance + ".door.plank")), "Oak") << instance;
        EXPECT_EQ(ParentIdOf(world, instance + ".door.plank"), instance);
    }
    // Each vault follows its prefab, and each other plank is an object of the scene.
    const std::string saved = SaveLowered(world, "Palace.scene");
    EXPECT_EQ(CountOccurrences(saved, "plank/"), 0u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "-entity"), 0u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "name.value = \"oak\"\n"), 2u) << saved;
}

// The scene identities that more than one entity of `world` has.
std::vector<std::string> IdentitiesOfTwoEntities(ECS::World& world)
{
    std::set<std::string> known;
    std::vector<std::string> identities;
    world.Query<ECS::Read<Components::SceneEntityTag>>().Each(
        [&known, &identities](ECS::EntityHandle, const Components::SceneEntityTag& tag)
        {
            if (!known.emplace(tag.View()).second)
                identities.emplace_back(tag.View());
        });
    return identities;
}

// The part "handle" of the crate `From` goes under the lid of the crate `To`, which has a handle too, and gets the name
// `Name`.
struct DraggedPart
{
    std::string_view From;
    std::string_view To;
    std::string_view Name;
};

// The order of the two crates in the file decides which handle is the first in the world.
constexpr DraggedPart kDraggedParts[] = {{"crate", "other", "Brass"}, {"other", "crate", "Brass"},
                                         {"crate", "other", "Handle"}, {"other", "crate", "Handle"}};

constexpr std::string_view kTwoCratesScene = "[scene name=\"Main\" version=1]\n"
                                             "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                             "[entity id=\"box\"]\n"
                                             "Name.value = \"Box\"\n"
                                             "[prefab id=\"crate\" source=\"crate\" parent=\"box\"]\n"
                                             "[prefab id=\"other\" source=\"crate\" parent=\"box\"]\n";

constexpr std::string_view kTwoCratesPrefab = "[prefab version=1]\n"
                                              "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                              "[entity id=\"root\"]\n"
                                              "[prefab id=\"crate\" source=\"crate\" parent=\"root\"]\n"
                                              "[prefab id=\"other\" source=\"crate\" parent=\"root\"]\n";

constexpr std::string_view kTwoCratesYardScene = "[scene name=\"Main\" version=1]\n"
                                                 "[resource id=\"yard\" path=\"Yard.prefab\"]\n"
                                                 "[prefab id=\"yard\" source=\"yard\"]\n";

ECS::EntityHandle DragPart(ECS::World& world, const DraggedPart& dragged)
{
    const ECS::EntityHandle part = FindBySceneId(world, std::string(dragged.From) + ".lid.handle");
    Rename(world, part, dragged.Name);
    world.AddComponentImmediate(part, Components::Parent{FindBySceneId(world, std::string(dragged.To) + ".lid")});
    return part;
}

// Before a save, a part that is dragged onto another instance of its prefab has the identity of a part. In a copy of
// that instance it is an object of its own, and the instance keeps its own part.
TEST_F(PrefabLibraryTests, ACopyOfAnInstanceWithAPartOfAnotherOneHasOneEntityForEachIdentity)
{
    Register(Write("Crate.prefab", kCratePrefab));
    for (const DraggedPart& dragged : kDraggedParts)
    {
        SCOPED_TRACE(std::format("{} to {} as {}", dragged.From, dragged.To, dragged.Name));
        ECS::World world;
        const auto readResult = Load(world, "Main.scene", std::string(kTwoCratesScene));
        ASSERT_TRUE(readResult) << readResult.Error->message;
        const ECS::EntityHandle ownPart = FindBySceneId(world, std::string(dragged.To) + ".lid.handle");
        world.AddComponentImmediate(ownPart, PrefabLinkProbe{ownPart});
        DragPart(world, dragged);

        const ECS::EntityHandle copy = CopySubtree(world, FindBySceneId(world, dragged.To));

        EXPECT_EQ(IdentitiesOfTwoEntities(world), std::vector<std::string>());
        const ECS::EntityHandle partOfCopy = FindBySceneId(world, TagOf(world, copy) + ".lid.handle");
        ASSERT_TRUE(partOfCopy.IsValid());
        EXPECT_TRUE(world.HasComponent<PrefabLinkProbe>(partOfCopy)) << "the dragged one took the place of the part";
        // The file of the copy has the dragged one as an object, and it does not remove the part.
        const std::string saved = SaveLowered(world, "Saved.scene");
        EXPECT_EQ(CountOccurrences(saved, "lid.handle/name"), 0u) << saved;
        EXPECT_EQ(CountOccurrences(saved, "-entity lid.handle"), 1u) << "the crate that lost its part\n" << saved;
    }
}

TEST_F(PrefabLibraryTests, AnUnpackKeepsOneEntityForEachIdentityWhenAPartIsOnAnotherInstance)
{
    Register(Write("Crate.prefab", kCratePrefab));
    Register(Write("Yard.prefab", "[prefab version=1]\n[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                  "[entity id=\"root\"]\n"
                                  "[prefab id=\"crate\" source=\"crate\" parent=\"root\"]\n"
                                  "[prefab id=\"other\" source=\"crate\" parent=\"root\"]\n"));
    for (const DraggedPart& dragged : kDraggedParts)
    {
        SCOPED_TRACE(std::format("{} to {} as {}", dragged.From, dragged.To, dragged.Name));
        ECS::World world;
        const auto readResult = Load(world, "Main.scene", "[scene name=\"Main\" version=1]\n"
                                                          "[resource id=\"yard\" path=\"Yard.prefab\"]\n"
                                                          "[prefab id=\"yard\" source=\"yard\"]\n");
        ASSERT_TRUE(readResult) << readResult.Error->message;
        const std::string from = std::format("yard.{}", dragged.From);
        const std::string to = std::format("yard.{}", dragged.To);
        const ECS::EntityHandle ownPart = FindBySceneId(world, to + ".lid.handle");
        const ECS::EntityHandle crate = FindBySceneId(world, to);
        const ECS::EntityHandle part = DragPart(world, {from, to, dragged.Name});
        std::string error;
        const std::vector<Scene::PrefabIdentityBefore> before = Scene::UnpackPrefabInstance(
            world, FindBySceneId(world, "yard"), Scene::PrefabUnpackDepth::Outer, error);
        ASSERT_FALSE(before.empty()) << error;

        EXPECT_EQ(IdentitiesOfTwoEntities(world), std::vector<std::string>());
        EXPECT_EQ(TagOf(world, ownPart), TagOf(world, crate) + ".lid.handle");
        const std::string saved = SaveLowered(world, "Saved.scene");
        EXPECT_EQ(CountOccurrences(saved, "lid.handle/name"), 0u) << saved;
        EXPECT_EQ(CountOccurrences(saved, "-entity lid.handle"), 1u) << "the crate that lost its part\n" << saved;

        Scene::RestorePrefabIdentities(world, before);
        EXPECT_EQ(TagOf(world, part), from + ".lid.handle");
        EXPECT_EQ(TagOf(world, ownPart), to + ".lid.handle");
    }
}

// The file of the new prefab has the dragged object with an id of its own, so each address of the prefab has one entity.
TEST_F(PrefabLibraryTests, CreatePrefabWritesAPartOfAnotherInstanceAsAnObjectWithAnIdOfItsOwn)
{
    Register(Write("Crate.prefab", kCratePrefab));
    int number = 0;
    for (const DraggedPart& dragged : kDraggedParts)
    {
        SCOPED_TRACE(std::format("{} to {} as {}", dragged.From, dragged.To, dragged.Name));
        ECS::World world;
        const auto readResult = Load(world, "Main.scene", std::string(kTwoCratesScene));
        ASSERT_TRUE(readResult) << readResult.Error->message;
        const ECS::EntityHandle crate = FindBySceneId(world, dragged.To);
        const ECS::EntityHandle ownPart = FindBySceneId(world, std::string(dragged.To) + ".lid.handle");
        DragPart(world, dragged);
        const std::filesystem::path file =
            EngineCore::GetInstance().GetResolvedAssetRoot() / std::format("Box{}.prefab", ++number);
        std::string error;
        const Scene::CreatedPrefab created = Scene::CreatePrefab(world, FindBySceneId(world, "box"), file, error);
        ASSERT_FALSE(created.Prefab.IsNull()) << error;

        const std::string text = ReadText(file);
        EXPECT_EQ(CountOccurrences(text, "lid.handle/Name"), 0u) << text;
        EXPECT_EQ(IdentitiesOfTwoEntities(world), std::vector<std::string>()) << text;
        EXPECT_EQ(TagOf(world, ownPart), TagOf(world, crate) + ".lid.handle");
        ASSERT_TRUE(Scene::PlacePrefab(world, created.Prefab, Components::Transform{}, {}).IsValid()) << Log();
        EXPECT_EQ(IdentitiesOfTwoEntities(world), std::vector<std::string>()) << "in a second instance\n" << text;
        // The two new instances have each value from the prefab.
        const std::string saved = SaveLowered(world, "Saved.scene");
        EXPECT_EQ(CountOccurrences(saved, "handle"), 0u) << saved;
        EXPECT_EQ(CountOccurrences(saved, "brass"), 0u) << saved;
    }
}

// The lid has a part "handle". An object with that name under the lid gets another id in the file, also when the
// instance has lost the part.
TEST_F(PrefabLibraryTests, CreatePrefabGivesAnObjectUnderAPartAnIdThatNoPartHas)
{
    Register(Write("Crate.prefab", kCratePrefab));
    for (const bool hasPart : {true, false})
    {
        SCOPED_TRACE(hasPart ? "with the part" : "without the part");
        ECS::World world;
        const auto readResult = Load(world, "Main.scene", std::string(kTwoCratesScene));
        ASSERT_TRUE(readResult) << readResult.Error->message;
        const ECS::EntityHandle lid = FindBySceneId(world, "crate.lid");
        if (!hasPart)
            world.DestroyEntityImmediate(FindBySceneId(world, "crate.lid.handle"));
        const ECS::EntityHandle object = CreateNamed(world, "Handle", lid);
        const std::filesystem::path file = EngineCore::GetInstance().GetResolvedAssetRoot() /
                                           (hasPart ? "BoxWithPart.prefab" : "BoxWithoutPart.prefab");
        std::string error;
        const Scene::CreatedPrefab created = Scene::CreatePrefab(world, FindBySceneId(world, "box"), file, error);
        ASSERT_FALSE(created.Prefab.IsNull()) << error;
        EXPECT_EQ(IdentitiesOfTwoEntities(world), std::vector<std::string>()) << ReadText(file);
        EXPECT_EQ(TagOf(world, object), TagOf(world, lid) + ".handle_2");
        const std::string saved = SaveLowered(world, "Saved.scene");
        EXPECT_EQ(CountOccurrences(saved, "handle"), 0u) << "the prefab has each value\n" << saved;
    }
}

// The part is under the root of its own instance, not under the lid. The new prefab has it as an object there.
TEST_F(PrefabLibraryTests, CreatePrefabTakesAPartThatHasAnotherParentInItsInstance)
{
    Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const auto readResult = Load(world, "Main.scene", std::string(kTwoCratesScene));
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle part = FindBySceneId(world, "crate.lid.handle");
    Rename(world, part, "Brass");
    world.AddComponentImmediate(part, Components::Parent{FindBySceneId(world, "crate")});
    const std::filesystem::path file = EngineCore::GetInstance().GetResolvedAssetRoot() / "Box.prefab";
    std::string error;
    const Scene::CreatedPrefab created = Scene::CreatePrefab(world, FindBySceneId(world, "box"), file, error);
    ASSERT_FALSE(created.Prefab.IsNull()) << error;
    EXPECT_EQ(TagOf(world, part), "box.crate.brass") << ReadText(file);
}

// A part keeps its identity after it leaves its instance. A new instance does not get the id of that instance after a
// delete, or two entities would have the identity of the part.
TEST_F(PrefabLibraryTests, ANewInstanceDoesNotTakeTheIdOfADeletedOneThatAPartStillNames)
{
    const GUID crate = Register(Write("Crate.prefab", kCratePrefab));
    for (const bool isCopy : {true, false})
    {
        SCOPED_TRACE(isCopy ? "a copy" : "a placed prefab");
        ECS::World world;
        const auto readResult = Load(world, "Main.scene", std::string(kTwoCratesScene));
        ASSERT_TRUE(readResult) << readResult.Error->message;
        const auto addInstance = [&]()
        {
            if (!isCopy)
                return Scene::PlacePrefab(world, crate, Components::Transform{}, {});
            const ECS::EntityHandle copy = CopySubtree(world, FindBySceneId(world, "crate"));
            return copy;
        };
        const ECS::EntityHandle deleted = addInstance();
        const ECS::EntityHandle lid = FindBySceneId(world, TagOf(world, deleted) + ".lid");
        const ECS::EntityHandle part = FindBySceneId(world, TagOf(world, deleted) + ".lid.handle");
        ASSERT_TRUE(part.IsValid());
        world.AddComponentImmediate(part, Components::Parent{FindBySceneId(world, "box")});
        world.DestroyEntityImmediate(lid);
        world.DestroyEntityImmediate(deleted);

        const ECS::EntityHandle next = addInstance();
        EXPECT_EQ(IdentitiesOfTwoEntities(world), std::vector<std::string>());
        const std::string saved = SaveLowered(world, "Saved.scene");
        EXPECT_EQ(CountOccurrences(saved, "-entity"), 0u) << "the new instance has all its parts\n" << saved;
        EXPECT_TRUE(FindBySceneId(world, TagOf(world, next) + ".lid.handle").IsValid());
    }
}

// A person deletes the handle of a crate and drags the handles of two other crates to its place. Both are objects
// there, in the open scene, in a copy of the crate and in the saved file.
TEST_F(PrefabLibraryTests, AnObjectInThePlaceOfADeletedPartIsNoPart)
{
    Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const auto readResult =
        Load(world, "Main.scene", std::string(kTwoCratesScene) + "[prefab id=\"third\" source=\"crate\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    world.DestroyEntityImmediate(FindBySceneId(world, "crate.lid.handle"));
    DragPart(world, {"other", "crate", "Brass"});
    DragPart(world, {"third", "crate", "Brass"});
    const ECS::EntityHandle copies[] = {CopySubtree(world, FindBySceneId(world, "crate")),
                                        CopySubtree(world, FindBySceneId(world, "crate"))};
    for (const ECS::EntityHandle copy : copies)
        EXPECT_FALSE(FindBySceneId(world, TagOf(world, copy) + ".lid.handle").IsValid());
    EXPECT_EQ(IdentitiesOfTwoEntities(world), std::vector<std::string>());
    EXPECT_EQ(std::ranges::count(NamedParts(world), std::string("Brass is an object")), 6);
    ExpectTheSavedSceneNamesTheSameParts(world);
}

// The file of a scene has an object in the place of a part that its crate removes, with the last id of that part. In an
// added scene and in a subscene the identity of the object has a '.' too, and it stays an object there.
TEST_F(PrefabLibraryTests, AnObjectInThePlaceOfARemovedPartIsNoPartInAnAddedSceneAndInASubscene)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    const std::string house = "[scene name=\"House\" version=1]\n"
                              "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                              "[prefab id=\"crate\" source=\"crate\"]\n"
                              "Name.value = \"Crate\"\n"
                              "-entity lid.handle\n"
                              "[entity id=\"handle\" parent=\"crate.lid\"]\n"
                              "Name.value = \"Brass\"\n";
    const std::vector<std::string> expected = {"Brass is an object", "Crate is a part", "Lid is a part"};
    for (const bool isSubscene : {false, true})
    {
        SCOPED_TRACE(isSubscene ? "a subscene" : "an added scene");
        ECS::World world;
        if (isSubscene)
        {
            Write("House.scene", house);
            ASSERT_TRUE(Load(world, "Main.scene", "[scene name=\"Main\" version=1]\n"
                                                  "[resource id=\"house\" path=\"House.scene\"]\n"
                                                  "[subscene id=\"house\" source=\"house\"]\n"));
        }
        else
        {
            ASSERT_TRUE(Load(world, "Main.scene", "[scene name=\"Main\" version=1]\n"));
            ASSERT_TRUE(AddScene(world, "House.scene", house));
        }
        EXPECT_EQ(NamedParts(world), expected);

        ChangeOnDisk(*m_Library, file, crate, std::string(kCratePrefab) + "Transform.position = (0, 7, 0)\n");
        world.Query<ECS::Read<Components::Name>>().Each(
            [&world](ECS::EntityHandle entity, const Components::Name& name)
            {
                if (name.View() == "Brass")
                    EXPECT_FALSE(world.HasComponent<Components::Transform>(entity)) << "only the part gets one";
            });
        ChangeOnDisk(*m_Library, file, crate, kCratePrefab);
        ExpectTheSavedSceneNamesTheSameParts(world);
    }
}

// The crate has its own handle away from its place, and a handle of another crate is there. The save writes that one as
// an object, so the description of the instance and a change of the prefab take it as an object too. An autosave or a
// game save before the change gives both handles other ids in the file, and that changes no answer.
TEST_F(PrefabLibraryTests, APartOfAnotherInstanceIsNoPartWhileTheOwnOneIsAway)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    for (const std::string_view before : {"no save", "an autosave", "a game save"})
    {
        SCOPED_TRACE(before);
        ECS::World world;
        const auto readResult = Load(world, "Main.scene", std::string(kTwoCratesScene));
        ASSERT_TRUE(readResult) << readResult.Error->message;
        const ECS::EntityHandle root = FindBySceneId(world, "crate");
        const ECS::EntityHandle ownPart = FindBySceneId(world, "crate.lid.handle");
        world.AddComponentImmediate(ownPart, Components::Parent{FindBySceneId(world, "box")});
        const ECS::EntityHandle dragged = DragPart(world, {"other", "crate", "Handle"});
        if (before != "no save")
        {
            Scene::SceneWriteOptions options;
            options.assetResolver = &*m_Resolver;
            options.backupOf = before == "an autosave" ? "Main.scene" : "";
            options.writeSimulationTick = before == "a game save";
            const std::filesystem::path assets = EngineCore::GetInstance().GetResolvedAssetRoot();
            ASSERT_TRUE(Scene::WriteSceneFile(world, assets / "Between.scene", options));
        }

        Components::ParentRelationIndex parentIndex;
        std::vector<Scene::PrefabInstanceEntity> described;
        ASSERT_TRUE(Scene::DescribePrefabInstance(world, root, parentIndex, described));
        EXPECT_TRUE(FindDescribed(described, dragged).AddedOnInstance);

        ChangeOnDisk(*m_Library, file, crate, std::string(kCratePrefab) + "Transform.position = (0, 7, 0)\n");
        EXPECT_FALSE(world.HasComponent<Components::Transform>(dragged)) << "only the part of the prefab gets one";
        const std::string saved = SaveLowered(world, "Saved.scene");
        EXPECT_EQ(CountOccurrences(saved, "-entity lid.handle"), 2u) << saved;
        EXPECT_EQ(CountOccurrences(saved, "[entity id=\"handle"), 2u) << saved;
        ChangeOnDisk(*m_Library, file, crate, kCratePrefab);
        ExpectTheSavedSceneNamesTheSameParts(world);
    }
}

// One crate of the yard lost its handle, and the handle of the other crate is there. It is an object there, also in a
// copy of the yard.
TEST_F(PrefabLibraryTests, APartInTheFreePlaceOfAnEqualPartOfItsInstanceIsAnObject)
{
    Register(Write("Crate.prefab", kCratePrefab));
    Register(Write("Yard.prefab", kTwoCratesPrefab));
    ECS::World world;
    const auto readResult = Load(world, "Main.scene", std::string(kTwoCratesYardScene));
    ASSERT_TRUE(readResult) << readResult.Error->message;
    world.DestroyEntityImmediate(FindBySceneId(world, "yard.other.lid.handle"));
    DragPart(world, {"yard.crate", "yard.other", "Brass"});

    const ECS::EntityHandle copy = CopySubtree(world, FindBySceneId(world, "yard"));
    EXPECT_FALSE(FindBySceneId(world, TagOf(world, copy) + ".other.lid.handle").IsValid());
    EXPECT_EQ(IdentitiesOfTwoEntities(world), std::vector<std::string>());
    const std::string saved = SaveLowered(world, "Saved.scene");
    EXPECT_EQ(CountOccurrences(saved, "-entity crate.lid.handle"), 2u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "-entity other.lid.handle"), 2u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "name.value = \"brass\""), 2u) << saved;
    ExpectTheSavedSceneNamesTheSameParts(world);
}

// An object under a part of a crate with a long id is a part there only when it has the id of the part of this crate.
TEST_F(PrefabLibraryTests, AnInstanceWithALongIdTakesOnlyItsOwnPartsAsItsParts)
{
    Register(Write("Crate.prefab", kCratePrefab));
    Write("House.scene", kTwoCratesScene);
    const std::string house(60, 'h');
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n[resource id=\"house\" path=\"House.scene\"]\n"
                                 "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                 "[subscene id=\"" + house + "\" source=\"house\"]\n"
                                 "[prefab id=\"plain\" source=\"crate\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const auto inHouse = [&](std::string_view path)
    { return FindBySceneId(world, std::format("{}.{}", house, path)); };
    const ECS::EntityHandle crate = inHouse("crate");
    const ECS::EntityHandle ownPart = inHouse("crate.lid.handle");
    const ECS::EntityHandle plainPart = FindBySceneId(world, "plain.lid.handle");
    const ECS::EntityHandle equalPart = inHouse("other.lid.handle");
    ASSERT_TRUE(crate.IsValid() && ownPart.IsValid() && plainPart.IsValid() && equalPart.IsValid());
    world.DestroyEntityImmediate(ownPart);
    world.AddComponentImmediate(plainPart, Components::Parent{inHouse("crate.lid")});
    world.AddComponentImmediate(equalPart, Components::Parent{crate});

    Components::ParentRelationIndex parentIndex;
    std::vector<Scene::PrefabInstanceEntity> described;
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, crate, parentIndex, described));
    EXPECT_TRUE(FindDescribed(described, plainPart).AddedOnInstance);
    EXPECT_TRUE(FindDescribed(described, equalPart).AddedOnInstance);
    const ECS::EntityHandle copy = CopySubtree(world, crate);
    EXPECT_FALSE(FindBySceneId(world, TagOf(world, copy) + ".handle").IsValid());
    EXPECT_FALSE(FindBySceneId(world, TagOf(world, copy) + ".lid.handle").IsValid());

    world.DestroyEntityImmediate(plainPart);
    world.AddComponentImmediate(equalPart, Components::Parent{inHouse("crate.lid")});
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, crate, parentIndex, described));
    EXPECT_TRUE(FindDescribed(described, equalPart).AddedOnInstance) << "the handle of the other crate";
}

// The crate has its own handle away from its place, and a handle of another crate is there. The first save gives both
// other ids in its file. The next save still writes both as objects.
TEST_F(PrefabLibraryTests, APartOfAnotherInstanceStaysAnObjectInTheSaveAfterAnAutosaveOrAGameSave)
{
    Register(Write("Crate.prefab", kCratePrefab));
    for (const bool isGameSave : {false, true})
    {
        SCOPED_TRACE(isGameSave ? "a game save" : "an autosave");
        ECS::World world;
        const auto readResult = Load(world, "Main.scene", std::string(kTwoCratesScene));
        ASSERT_TRUE(readResult) << readResult.Error->message;
        world.AddComponentImmediate(FindBySceneId(world, "crate.lid.handle"),
                                    Components::Parent{FindBySceneId(world, "box")});
        DragPart(world, {"other", "crate", "Handle"});
        Scene::SceneWriteOptions options;
        options.assetResolver = &*m_Resolver;
        options.backupOf = isGameSave ? "" : "Main.scene";
        options.writeSimulationTick = isGameSave;
        const std::filesystem::path assets = EngineCore::GetInstance().GetResolvedAssetRoot();
        ASSERT_TRUE(Scene::WriteSceneFile(world, assets / "Between.scene", options));

        const std::string saved = SaveLowered(world, "Saved.scene");
        EXPECT_EQ(CountOccurrences(saved, "-entity lid.handle"), 2u) << saved;
        EXPECT_EQ(CountOccurrences(saved, "[entity id=\"handle"), 2u) << saved;
        ExpectTheSavedSceneNamesTheSameParts(world);
    }
}

// An autosave runs while the own handle is away. It gives that handle an id of the scene in the file. The handle comes
// back, and then a handle of another crate lies beside it, as the first one under the lid.
TEST_F(PrefabLibraryTests, APartThatWasAwayDuringAnAutosaveStaysThePartBesideAnEqualOne)
{
    Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const auto readResult = Load(world, "Main.scene", std::string(kTwoCratesScene));
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle ownPart = FindBySceneId(world, "crate.lid.handle");
    const Components::Parent home = *world.GetComponent<Components::Parent>(ownPart);
    world.AddComponentImmediate(ownPart, Components::Parent{FindBySceneId(world, "box")});
    Scene::SceneWriteOptions autosave;
    autosave.assetResolver = &*m_Resolver;
    autosave.backupOf = "Main.scene";
    const std::filesystem::path assets = EngineCore::GetInstance().GetResolvedAssetRoot();
    ASSERT_TRUE(Scene::WriteSceneFile(world, assets / "Autosave.scene", autosave));

    world.AddComponentImmediate(ownPart, home);
    const ECS::EntityHandle dragged = DragPart(world, {"other", "crate", "Brass"});
    world.AddComponentImmediate(dragged, Components::HierarchyOrder{0});
    world.AddComponentImmediate(ownPart, Components::HierarchyOrder{10});

    const std::string saved = SaveLowered(world, "Saved.scene");
    EXPECT_EQ(CountOccurrences(saved, "lid.handle/"), 0u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "[entity id=\"brass\" parent=\"crate.lid\"]"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "[entity "), 2u) << "the box and the dragged handle\n" << saved;
    ExpectTheSavedSceneNamesTheSameParts(world);
}

// An added scene has other ids in the world than in the file. The dragged handle is the first under the lid.
TEST_F(PrefabLibraryTests, TheOwnPartOfAnInstanceInAnAddedSceneStaysThePartBesideAnEqualOne)
{
    Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    ASSERT_TRUE(Load(world, "Main.scene", "[scene name=\"Main\" version=1]\n"));
    ASSERT_TRUE(AddScene(world, "Added.scene", kTwoCratesScene));
    std::string prefix;
    world.Query<ECS::Read<Components::SceneEntityTag>>().Each(
        [&prefix](ECS::EntityHandle, const Components::SceneEntityTag& tag)
        {
            if (tag.View().ends_with(".box"))
                prefix = tag.View().substr(0, tag.View().size() - std::string_view("box").size());
        });
    ASSERT_FALSE(prefix.empty());
    const std::string from = prefix + "other";
    const std::string to = prefix + "crate";
    const ECS::EntityHandle ownPart = FindBySceneId(world, to + ".lid.handle");
    const ECS::EntityHandle dragged = DragPart(world, {from, to, "Brass"});
    world.AddComponentImmediate(dragged, Components::HierarchyOrder{0});
    world.AddComponentImmediate(ownPart, Components::HierarchyOrder{10});

    const std::string saved = SaveLowered(world, "Saved.scene");
    EXPECT_EQ(CountOccurrences(saved, "lid.handle/"), 0u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "[entity id=\"brass\" parent=\"crate.lid\"]"), 1u) << saved;
    ExpectTheSavedSceneNamesTheSameParts(world);
}

// A prefab changes while a scene with two instances is open. Both list their parts as the prefab does now. The note, an
// object of the scene in the first one, stays behind the lid, and the flag stays behind all parts. A save and a load keep
// the rows.
TEST_F(PrefabLibraryTests, AnOpenSceneListsThePartsAsTheirPrefabDoesNow)
{
    using Rows = std::vector<std::string>;
    // The rows directly under the entity `id`, each with the id that its own file has.
    const auto rowsUnder = [](ECS::World& world, std::string_view id)
    {
        const ECS::EntityHandle above = FindBySceneId(world, id);
        std::vector<ECS::EntityHandle> children;
        world.Query<ECS::Read<Components::Parent>>().Each(
            [&children, above](ECS::EntityHandle entity, const Components::Parent& parent)
            {
                if (parent.Entity == above)
                    children.push_back(entity);
            });
        std::ranges::sort(children, [&world](ECS::EntityHandle a, ECS::EntityHandle b)
                          { return Components::PrecedesAmongSiblings(world, a, b); });
        Rows rows;
        for (const ECS::EntityHandle child : children)
            rows.emplace_back(Scene::LastIdOf(world.GetComponent<Components::SceneEntityTag>(child)->View()));
        return rows;
    };
    constexpr std::string_view kRoot = "[prefab version=1]\n[entity id=\"root\"]\n";
    constexpr std::string_view kLid = "[entity id=\"lid\" parent=\"root\"]\n";
    constexpr std::string_view kKnobOnLid = "[entity id=\"knob\" parent=\"lid\"]\n";
    constexpr std::string_view kKnobOnRoot = "[entity id=\"knob\" parent=\"root\"]\n";
    constexpr std::string_view kSide = "[entity id=\"side\" parent=\"root\"]\n";
    constexpr std::string_view kHinge = "[entity id=\"hinge\" parent=\"root\"]\n";
    const struct
    {
        const char* Name;
        std::vector<std::string_view> PartsNow;
        Rows Expected;
    } cases[] = {
        {"a new part between two others", {kLid, kKnobOnLid, kHinge, kSide}, {"lid", "note", "hinge", "side", "flag"}},
        {"a new part in front", {kHinge, kLid, kKnobOnLid, kSide}, {"hinge", "lid", "note", "side", "flag"}},
        {"another order", {kSide, kLid, kKnobOnLid}, {"side", "lid", "note", "flag"}},
        {"a part from under the lid", {kLid, kKnobOnRoot, kSide}, {"lid", "note", "knob", "side", "flag"}},
        {"a new part behind the others", {kLid, kKnobOnLid, kSide, kHinge}, {"lid", "note", "side", "hinge", "flag"}},
    };
    const auto textOf = [kRoot](const std::vector<std::string_view>& parts)
    {
        std::string text(kRoot);
        for (const std::string_view part : parts)
            text += part;
        return text;
    };
    const std::string before = textOf({kLid, kKnobOnLid, kSide});
    const std::filesystem::path crate = Write("Crate.prefab", before);
    const GUID crateGuid = Register(crate);
    for (const auto& [name, partsNow, expected] : cases)
    {
        SCOPED_TRACE(name);
        ChangeOnDisk(*m_Library, crate, crateGuid, before);
        ECS::World world;
        const auto readResult = Load(world, "Yard.scene", "[scene name=\"Yard\" version=1]\n"
                                                          "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                                          "[entity id=\"note\" parent=\"crate\"]\n"
                                                          "HierarchyOrder.order = 10\n"
                                                          "[entity id=\"flag\" parent=\"crate\"]\n"
                                                          "HierarchyOrder.order = 30\n"
                                                          "[prefab id=\"crate\" source=\"crate\"]\n"
                                                          "[prefab id=\"bare\" source=\"crate\"]\n");
        ASSERT_TRUE(readResult) << readResult.Error->message;
        ASSERT_EQ(rowsUnder(world, "crate"), (Rows{"lid", "note", "side", "flag"}));

        ChangeOnDisk(*m_Library, crate, crateGuid, textOf(partsNow));
        Rows partsAlone = expected;
        std::erase_if(partsAlone, [](const std::string& row) { return row == "note" || row == "flag"; });
        EXPECT_EQ(rowsUnder(world, "crate"), expected) << Log();
        EXPECT_EQ(rowsUnder(world, "bare"), partsAlone) << Log();

        const std::string saved = SaveLowered(world, "YardSaved.scene");
        ECS::World reopened;
        const auto reread = Reload(reopened, EngineCore::GetInstance().GetResolvedAssetRoot() / "YardSaved.scene");
        ASSERT_TRUE(reread) << reread.Error->message;
        EXPECT_EQ(rowsUnder(reopened, "crate"), expected) << saved;
        EXPECT_EQ(rowsUnder(reopened, "bare"), partsAlone) << saved;
    }
}

// A part gets another parent in its own prefab file. An open scene keeps its changes on the part, also in a variant of the
// prefab. An instance that removes the new parent loses the part. When the variant becomes a prefab of its own, the scene
// keeps its changes on the part at the same address.
TEST_F(PrefabLibraryTests, AnOpenSceneKeepsItsChangesOnAPartThatItsPrefabPutsUnderAnotherPart)
{
    const std::filesystem::path crate = Write("Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                              "[entity id=\"lid\" parent=\"root\"]\n"
                                                              "[entity id=\"side\" parent=\"root\"]\n"
                                                              "[entity id=\"knob\" parent=\"lid\"]\n");
    const GUID crateGuid = Register(crate);
    const std::filesystem::path chest =
        Write("Chest.prefab", "[prefab version=1]\n[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                              "[prefab id=\"root\" source=\"crate\"]\n"
                              "[entity id=\"gem\" parent=\"root.lid.knob\"]\n");
    const GUID chestGuid = Register(chest);
    ECS::World world;
    const auto readResult = Load(world, "Yard.scene", "[scene name=\"Yard\" version=1]\n"
                                                      "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                                      "[resource id=\"chest\" path=\"Chest.prefab\"]\n"
                                                      "[prefab id=\"crate\" source=\"crate\"]\n"
                                                      "lid.knob/Name.value = \"Brass\"\n"
                                                      "[prefab id=\"bare\" source=\"crate\"]\n"
                                                      "lid.knob/Name.value = \"Iron\"\n"
                                                      "-entity side\n"
                                                      "[prefab id=\"chest\" source=\"chest\"]\n"
                                                      "lid/Name.value = \"Oak\"\n"
                                                      "lid.knob/Name.value = \"Gold\"\n"
                                                      "lid.knob.gem/Name.value = \"Ruby\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_FALSE(readResult.Degradation.IsDegraded()) << Log();

    ChangeOnDisk(*m_Library, crate, crateGuid, "[prefab version=1]\n[entity id=\"root\"]\n"
                                               "[entity id=\"lid\" parent=\"root\"]\n"
                                               "[entity id=\"side\" parent=\"root\"]\n"
                                               "[entity id=\"knob\" parent=\"side\"]\n");
    EXPECT_EQ(NameOf(world, FindBySceneId(world, "crate.side.knob")), "Brass") << Log();
    EXPECT_EQ(NameOf(world, FindBySceneId(world, "chest.side.knob")), "Gold") << Log();
    EXPECT_EQ(ParentIdOf(world, "crate.side.knob"), "crate.side");
    EXPECT_EQ(ParentIdOf(world, "chest.side.knob"), "chest.side");
    EXPECT_EQ(NameOf(world, FindBySceneId(world, "chest.lid.knob.gem")), "Ruby") << Log();
    EXPECT_EQ(ParentIdOf(world, "chest.lid.knob.gem"), "chest.lid");
    EXPECT_FALSE(FindBySceneId(world, "bare.side.knob").IsValid());
    EXPECT_FALSE(FindBySceneId(world, "bare.lid.knob").IsValid());
    EXPECT_EQ(CountLines("'lid.knob/Name.value = \"Iron\"' names \"lid.knob\", which is \"side.knob\" in the prefab now. "
                         "This instance removes \"side\", so the open scene loses the line."),
              1u)
        << Log();
    EXPECT_EQ(world.GetEntityCount(), 11u);
    const std::string saved = SaveLowered(world, "YardSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "[entity"), 0u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "-entity side\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "-entity"), 1u) << saved;

    ChangeOnDisk(*m_Library, chest, chestGuid, "[prefab version=1]\n[entity id=\"root\"]\n"
                                               "[entity id=\"lid\" parent=\"root\"]\n");
    EXPECT_EQ(NameOf(world, FindBySceneId(world, "chest.lid")), "Oak") << Log();
    EXPECT_EQ(world.GetEntityCount(), 8u);
}

// An object of the yard whose link names `handle`.
std::string LampOf(std::string_view handle)
{
    return std::format("[entity id=\"lamp\" parent=\"root\"]\nName.value = \"Lamp\"\n"
                       "PrefabLinkProbe.Target = \"{}\"\n",
                       handle);
}

// A yard with a crate and two objects of its own: `part` on the crate, and a handle under `parentOfHandle`.
std::string YardWithPartAndHandle(std::string_view part, std::string_view parentOfHandle)
{
    return std::format("[prefab version=1]\n[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                       "[entity id=\"root\"]\nName.value = \"Yard\"\n"
                       "[entity id=\"{0}\" parent=\"crate\"]\nName.value = \"{0} of the yard\"\n"
                       "[entity id=\"handle\" parent=\"{1}\"]\nName.value = \"Brass\"\n"
                       "[prefab id=\"crate\" source=\"crate\" parent=\"root\"]\n",
                       part, parentOfHandle);
}

// The yard has a handle of its own on the lid of the crate, and removes the one of the crate. Then its file puts the
// handle on a part that the scene removed, and the crate has its handle again, at the address of the one that goes. The
// open scene has the parts that the next load has, and a save writes no removal that nobody made. The lamp of the yard
// names the handle on the lid in both files, so it names the one of the crate now, and a save writes no change of it.
TEST_F(PrefabLibraryTests, AnOpenSceneGetsAPartAtTheAddressOfOneThatItLoses)
{
    Register(Write("Crate.prefab", kCratePrefab));
    const std::filesystem::path file =
        Write("Yard.prefab", YardWithPartAndHandle("side", "crate.lid") + "-entity lid.handle\n" +
                                 LampOf("handle"));
    const GUID yard = Register(file);
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n[resource id=\"yard\" path=\"Yard.prefab\"]\n"
                                 "[prefab id=\"yard\" source=\"yard\"]\n-entity crate.side\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_EQ(NameOf(world, FindBySceneId(world, "yard.crate.lid.handle")), "Brass") << Log();

    ChangeOnDisk(*m_Library, file, yard, YardWithPartAndHandle("side", "side") + LampOf("crate.lid.handle"));
    EXPECT_EQ(NamedParts(world), (std::vector<std::string>{"Crate is a part", "Handle is a part", "Lamp is a part",
                                                           "Lid is a part", "Yard is a part"}));
    const ECS::EntityHandle handle = FindBySceneId(world, "yard.crate.lid.handle");
    ASSERT_TRUE(handle.IsValid());
    EXPECT_EQ(world.GetComponent<PrefabLinkProbe>(FindBySceneId(world, "yard.lamp"))->Target, handle);
    EXPECT_EQ(CountLines("PrefabLinkProbe.Target"), 0u) << Log();
    const std::string saved = SaveLowered(world, "Saved.scene");
    EXPECT_EQ(CountOccurrences(saved, "-entity"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "lamp/"), 0u) << saved;
    ExpectTheSavedSceneNamesTheSameParts(world);
}

// The yard has a lid, and a handle for a lid that the crate does not have. The scene removed the lid of the yard. Then
// the file puts the handle on that lid, and the handle keeps its address. The open scene loses it, as the next load
// does, and the log has its line.
TEST_F(PrefabLibraryTests, AnOpenSceneLosesAPartThatItsFilePutsUnderARemovedOneAtTheSameAddress)
{
    Register(Write("Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n"));
    const std::filesystem::path file = Write("Yard.prefab", YardWithPartAndHandle("lid", "crate.lid"));
    const GUID yard = Register(file);
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n[resource id=\"yard\" path=\"Yard.prefab\"]\n"
                                 "[prefab id=\"yard\" source=\"yard\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    Components::DestroySubtreeImmediate(world, FindBySceneId(world, "yard.crate.lid"));
    const ECS::EntityHandle handle = FindBySceneId(world, "yard.crate.lid.handle");
    ASSERT_TRUE(handle.IsValid()) << Log();
    Rename(world, handle, "Iron");

    ChangeOnDisk(*m_Library, file, yard, YardWithPartAndHandle("lid", "lid"));
    EXPECT_FALSE(world.IsValid(handle));
    EXPECT_EQ(CountLines("'crate.lid.handle/Name.value = \"Iron\"' names \"crate.lid.handle\". This instance removes "
                         "\"crate.lid\", so the open scene loses the line."),
              1u)
        << Log();
    ExpectTheSavedSceneNamesTheSameParts(world);
}

// The scene removed the lid of a yard. Then the file loses the lid, and puts the handle on "crate.lid", a part that is
// not there now. A save writes no removal of the lid, so the handle stays.
TEST_F(PrefabLibraryTests, AnOpenSceneKeepsAPartThatMovesUnderARemovedOneThatItsFileLoses)
{
    Register(Write("Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\nName.value = \"Crate\"\n"));
    constexpr std::string_view kYard = "[prefab version=1]\n[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                       "[entity id=\"root\"]\nName.value = \"Yard\"\n"
                                       "[prefab id=\"crate\" source=\"crate\" parent=\"root\"]\n";
    const std::filesystem::path file =
        Write("Yard.prefab", std::string(kYard) + "[entity id=\"lid\" parent=\"crate\"]\n"
                                                  "[entity id=\"handle\" parent=\"root\"]\nName.value = \"Brass\"\n");
    const GUID yard = Register(file);
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n[resource id=\"yard\" path=\"Yard.prefab\"]\n"
                                 "[prefab id=\"yard\" source=\"yard\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle handle = FindBySceneId(world, "yard.handle");
    Components::DestroySubtreeImmediate(world, FindBySceneId(world, "yard.crate.lid"));

    ChangeOnDisk(*m_Library, file, yard,
                 std::string(kYard) + "[entity id=\"handle\" parent=\"crate.lid\"]\nName.value = \"Brass\"\n");
    ASSERT_TRUE(world.IsValid(handle)) << Log();
    EXPECT_EQ(FindBySceneId(world, "yard.crate.lid.handle"), handle);
    EXPECT_EQ(CountOccurrences(SaveLowered(world, "Saved.scene"), "-entity"), 0u);
    ExpectTheSavedSceneNamesTheSameParts(world);
}

// One change of the yard: where its file has the handle before and after it, and whose part is at "crate.base".
struct HandleMove
{
    std::string_view Name;
    std::string_view ParentBefore;
    std::string_view AddressBefore;
    std::string_view ParentAfter;
    bool HasCrateItsBaseAfter = false;
    bool IsLost = false;
    // The save has the removal of the lid, and the next load takes the handle away with it, by its address.
    bool IsLostAtTheNextLoad = false;
};

constexpr HandleMove kHandleMoves[] = {
    {"to the removed lid, at the same address", "crate.lid", "crate.lid.handle", "lid", false, true},
    {"to the removed lid, from another address", "root", "handle", "lid", false, true},
    {"no move, at an address under the removed lid", "crate.lid", "crate.lid.handle", "crate.lid", false, false, true},
    {"to another base in the same place, at the same address", "base", "crate.base.handle", "crate.base", true},
    {"to another base in the same place, from another address", "root", "handle", "crate.base", true},
    {"to a base that stays", "root", "handle", "base"},
    {"no move, on a base that stays", "base", "crate.base.handle", "base"},
};

// A yard whose crate has a lid and a base of the yard. With `hasCrateItsBase`, the crate has its own base, and the one
// of the yard lies beside it. The knob is on the handle, and the lamp names it in the file.
std::string YardOfMoves(std::string_view parentOfHandle, bool hasCrateItsBase, std::string_view name)
{
    return std::format("[prefab version=1]\n[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                       "[entity id=\"root\"]\nName.value = \"{}\"\n"
                       "[entity id=\"lid\" parent=\"crate\"]\n[entity id=\"base\" parent=\"{}\"]\n"
                       "[entity id=\"handle\" parent=\"{}\"]\n[entity id=\"knob\" parent=\"handle\"]\n"
                       "[entity id=\"lamp\" parent=\"root\"]\nPrefabLinkProbe.Target = \"knob\"\n"
                       "[prefab id=\"crate\" source=\"crate\" parent=\"root\"]\n{}",
                       name, hasCrateItsBase ? "root" : "crate", parentOfHandle,
                       hasCrateItsBase ? "" : "-entity base\n");
}

// The scene removed the lid of a yard. Then the file of the yard moves a handle with a knob, or changes something else.
// What the scene added stays, or the log names it: an object on the handle or on the knob, a link to each of them, and
// a name of the knob. The lamp is of the prefab, so no line and no save says something about it.
TEST_F(PrefabLibraryTests, WhatASceneAddedToAPartStaysOrTheLogNamesItWhenThePrefabMovesThePart)
{
    Register(Write("Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"base\" parent=\"root\"]\n"));
    const std::filesystem::path file = Write("Yard.prefab", YardOfMoves("root", false, "Yard"));
    const GUID yard = Register(file);
    for (const HandleMove& move : kHandleMoves)
    {
        const std::string handleId = std::format("yard.{}", move.AddressBefore);
        const std::string knobId = handleId + ".knob";
        for (const std::string& parentOfMoth : {std::string(), handleId, knobId})
        {
            SCOPED_TRACE(std::format("{}, the moth on \"{}\"", move.Name, parentOfMoth));
            ChangeOnDisk(*m_Library, file, yard, YardOfMoves(move.ParentBefore, false, "Yard"));
            ECS::World world;
            const std::string moth = parentOfMoth.empty()
                                         ? std::string()
                                         : std::format("[entity id=\"moth\" parent=\"{}\"]\n", parentOfMoth);
            const auto readResult = Load(world, "Main.scene",
                                         std::format("[scene name=\"Main\" version=1]\n"
                                                     "[resource id=\"yard\" path=\"Yard.prefab\"]\n"
                                                     "[entity id=\"bell\"]\nPrefabLinkProbe.Target = \"{}\"\n"
                                                     "[entity id=\"horn\"]\nPrefabLinkProbe.Target = \"{}\"\n{}"
                                                     "[prefab id=\"yard\" source=\"yard\"]\n",
                                                     handleId, knobId, moth));
            ASSERT_TRUE(readResult) << readResult.Error->message;
            Components::DestroySubtreeImmediate(world, FindBySceneId(world, "yard.crate.lid"));
            const ECS::EntityHandle handle = FindBySceneId(world, handleId);
            const ECS::EntityHandle knob = FindBySceneId(world, knobId);
            ASSERT_TRUE(handle.IsValid() && knob.IsValid());
            ASSERT_EQ(world.GetComponent<PrefabLinkProbe>(FindBySceneId(world, "bell"))->Target, handle);
            ASSERT_EQ(world.GetComponent<PrefabLinkProbe>(FindBySceneId(world, "horn"))->Target, knob);
            Rename(world, knob, "Iron");
            Logger::Log::Flush();
            m_Capture->Clear();

            ChangeOnDisk(*m_Library, file, yard, YardOfMoves(move.ParentAfter, move.HasCrateItsBaseAfter, "Court"));
            EXPECT_EQ(world.IsValid(handle), !move.IsLost);
            EXPECT_EQ(world.IsValid(knob), !move.IsLost);
            const std::size_t lines = move.IsLost ? 1u : 0u;
            for (const auto& [id, part, partId] :
                 {std::tuple("bell", handle, handleId), std::tuple("horn", knob, knobId)})
            {
                const auto* link = world.GetComponent<PrefabLinkProbe>(FindBySceneId(world, id));
                EXPECT_TRUE(move.IsLost ? !world.IsValid(link->Target) : link->Target == part) << id;
                EXPECT_EQ(CountLines(std::format("entity \"{}\": 'PrefabLinkProbe.Target = \"{}\"' names", id, partId)),
                          lines)
                    << Log();
            }
            EXPECT_EQ(CountLines("/Name.value = \"Iron\"' names"), lines) << Log();
            EXPECT_EQ(CountLines("so the open scene loses the line."), 3 * lines) << Log();
            const bool isMothMoved = move.IsLost && !parentOfMoth.empty();
            EXPECT_EQ(CountLines("which \"moth\" was under in the instance \"yard\""), isMothMoved ? 1u : 0u) << Log();
            if (!parentOfMoth.empty())
            {
                const ECS::EntityHandle parent = parentOfMoth == handleId ? handle : knob;
                const auto* parentNow = world.GetComponent<Components::Parent>(FindBySceneId(world, "moth"));
                ASSERT_NE(parentNow, nullptr) << "the moth is gone";
                EXPECT_TRUE(world.IsValid(parentNow->Entity));
                EXPECT_EQ(parentNow->Entity == parent, !move.IsLost);
            }
            const std::string saved = SaveLowered(world, "Saved.scene");
            EXPECT_EQ(CountOccurrences(saved, "lamp/"), 0u) << saved;
            EXPECT_EQ(CountOccurrences(saved, "-entity crate.lid\n"), 1u) << saved;
            EXPECT_EQ(CountOccurrences(saved, "-entity"), 1u) << saved;
            if (!move.IsLostAtTheNextLoad)
                ExpectTheSavedSceneNamesTheSameParts(world);
        }
    }
}

// The scene removed the handle of the crate. Then the file of the yard removes it too, and puts a handle of the yard in
// its place. In the same change, the link of the lamp starts or stops to name that handle. The lamp is of the prefab,
// so the open scene follows the file, and a save writes no change of it.
TEST_F(PrefabLibraryTests, ALinkOfThePrefabFollowsAPartThatComesToTheAddressOfARemovedOne)
{
    Register(Write("Crate.prefab", kCratePrefab));
    const std::filesystem::path file = Write("Yard.prefab", YardWithPartAndHandle("side", "root") + LampOf("handle"));
    const GUID yard = Register(file);
    for (const auto& [before, after] : {std::pair("root", "handle"), std::pair("handle", "root")})
    {
        SCOPED_TRACE(std::format("the lamp names \"{}\", then \"{}\"", before, after));
        ChangeOnDisk(*m_Library, file, yard, YardWithPartAndHandle("side", "root") + LampOf(before));
        ECS::World world;
        const auto readResult = Load(world, "Main.scene",
                                     "[scene name=\"Main\" version=1]\n[resource id=\"yard\" path=\"Yard.prefab\"]\n"
                                     "[prefab id=\"yard\" source=\"yard\"]\n-entity crate.lid.handle\n");
        ASSERT_TRUE(readResult) << readResult.Error->message;
        ASSERT_FALSE(readResult.Degradation.IsDegraded()) << Log();
        const ECS::EntityHandle handle = FindBySceneId(world, "yard.handle");
        ASSERT_TRUE(handle.IsValid());

        ChangeOnDisk(*m_Library, file, yard,
                     YardWithPartAndHandle("side", "crate.lid") + "-entity lid.handle\n" + LampOf(after));
        ASSERT_TRUE(world.IsValid(handle)) << Log();
        EXPECT_EQ(FindBySceneId(world, "yard.crate.lid.handle"), handle);
        const ECS::EntityHandle named = after == std::string_view("root") ? FindBySceneId(world, "yard") : handle;
        EXPECT_EQ(world.GetComponent<PrefabLinkProbe>(FindBySceneId(world, "yard.lamp"))->Target, named);
        const std::string saved = SaveLowered(world, "Saved.scene");
        EXPECT_EQ(CountOccurrences(saved, "lamp/"), 0u) << saved;
        EXPECT_EQ(CountOccurrences(saved, "-entity"), 0u) << saved;
        ExpectTheSavedSceneNamesTheSameParts(world);
    }
}

// The scene removed the side of a yard, and the file of the yard links its lamp to a part under the side: the handle,
// which goes there, or a new hook. The open scene gets no such part, so the link is empty. Nobody changed it in the
// scene, so a save has no line of it, and the next link of the file reaches the open scene and the saved one.
TEST_F(PrefabLibraryTests, ALinkOfThePrefabToAPartUnderARemovedOneIsNoChangeOfTheScene)
{
    Register(Write("Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"));
    const std::string before = YardWithPartAndHandle("side", "root") + LampOf("handle");
    const std::filesystem::path file = Write("Yard.prefab", before);
    const GUID yard = Register(file);
    for (const std::string& after :
         {YardWithPartAndHandle("side", "side") + LampOf("handle"),
          YardWithPartAndHandle("side", "root") + "[entity id=\"hook\" parent=\"side\"]\n" + LampOf("hook")})
    {
        SCOPED_TRACE(after);
        ChangeOnDisk(*m_Library, file, yard, before);
        ECS::World world;
        const auto readResult = Load(world, "Main.scene",
                                     "[scene name=\"Main\" version=1]\n[resource id=\"yard\" path=\"Yard.prefab\"]\n"
                                     "[prefab id=\"yard\" source=\"yard\"]\n-entity crate.side\n");
        ASSERT_TRUE(readResult) << readResult.Error->message;
        ASSERT_EQ(LinkedSceneId(world, FindBySceneId(world, "yard.lamp")), "yard.handle") << Log();

        ChangeOnDisk(*m_Library, file, yard, after);
        const ECS::EntityHandle lamp = FindBySceneId(world, "yard.lamp");
        EXPECT_EQ(LinkedSceneId(world, lamp), "<none>") << Log();
        EXPECT_TRUE(OverridesOf(world, FindBySceneId(world, "yard"), lamp).empty()) << Log();
        const std::string saved = SaveLowered(world, "YardSaved.scene");
        EXPECT_EQ(CountOccurrences(saved, "lamp/"), 0u) << saved;
        ECS::World reopened;
        const auto reread = Reload(reopened, EngineCore::GetInstance().GetResolvedAssetRoot() / "YardSaved.scene");
        ASSERT_TRUE(reread) << reread.Error->message;

        ChangeOnDisk(*m_Library, file, yard, YardWithPartAndHandle("side", "root") + LampOf("root"));
        for (ECS::World* scene : {&world, &reopened})
            EXPECT_EQ(LinkedSceneId(*scene, FindBySceneId(*scene, "yard.lamp")), "yard") << Log();
    }
}

// The scene removed the hook of a yard, the file of the yard lost it too, and an undo brought the object back. Then the
// file has the hook again: the object is that part, so the link of the lamp and a new part under the hook find it.
TEST_F(PrefabLibraryTests, APartThatThePrefabHasAgainIsTheObjectThatAnUndoBroughtBack)
{
    const std::string without = "[prefab version=1]\n[entity id=\"root\"]\n";
    const std::string with = without + "[entity id=\"hook\" parent=\"root\"]\n";
    const std::filesystem::path file = Write("Yard.prefab", without + LampOf("root"));
    const GUID yard = Register(file);
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n[resource id=\"yard\" path=\"Yard.prefab\"]\n"
                                 "[prefab id=\"yard\" source=\"yard\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle hook = world.CreateEntity();
    world.AddComponentImmediate(hook, Components::MakeSceneEntityTag("yard.hook"));
    world.AddComponentImmediate(hook, Components::Parent{FindBySceneId(world, "yard")});

    ChangeOnDisk(*m_Library, file, yard, with + LampOf("hook") + "[entity id=\"chain\" parent=\"hook\"]\n");
    const ECS::EntityHandle lamp = FindBySceneId(world, "yard.lamp");
    ASSERT_NE(world.GetComponent<PrefabLinkProbe>(lamp), nullptr) << Log();
    EXPECT_EQ(world.GetComponent<PrefabLinkProbe>(lamp)->Target, hook) << Log();
    const auto* chain = world.GetComponent<Components::Parent>(FindBySceneId(world, "yard.hook.chain"));
    ASSERT_NE(chain, nullptr) << Log();
    EXPECT_EQ(chain->Entity, hook);
    const std::string saved = SaveLowered(world, "YardSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "lamp/"), 0u) << saved;
}

// The file of a crate lost its base, the lid on it and the handle of the lid, and an undo left all three as objects. When the
// file has them again, each is there once, also after a save and a load. An object of the user with the id "base" under the
// crate is no part.
TEST_F(PrefabLibraryTests, EachPartUnderAnObjectThatIsAPartAgainIsThereOnce)
{
    const std::string without = "[prefab version=1]\n[entity id=\"root\"]\n";
    const std::string with = without + "[entity id=\"base\" parent=\"root\"]\n[entity id=\"lid\" parent=\"base\"]\n"
                                       "[entity id=\"handle\" parent=\"lid\"]\n";
    const std::filesystem::path file = Write("Crate.prefab", without);
    const GUID crate = Register(file);
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                 "[prefab id=\"crate\" source=\"crate\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const std::string ids[] = {"crate", "crate.base", "crate.base.lid", "crate.base.lid.handle"};
    for (std::size_t index = 1; index < std::size(ids); ++index)
    {
        const ECS::EntityHandle entity = world.CreateEntity();
        world.AddComponentImmediate(entity, Components::MakeSceneEntityTag(ids[index]));
        world.AddComponentImmediate(entity, Components::Parent{FindBySceneId(world, ids[index - 1])});
    }
    const ECS::EntityHandle own = world.CreateEntity();
    world.AddComponentImmediate(own, Components::MakeSceneEntityTag("base"));
    world.AddComponentImmediate(own, Components::MakeName("Own"));
    world.AddComponentImmediate(own, Components::Parent{FindBySceneId(world, "crate")});
    const auto expectOneOfEach = [&ids](ECS::World& checked)
    {
        std::vector<std::string> found;
        checked.Query<ECS::Read<Components::SceneEntityTag>>().Each([&found](const Components::SceneEntityTag& tag)
                                                                    { found.emplace_back(tag.View()); });
        std::ranges::sort(found);
        std::vector<std::string> expected{"base"};
        expected.insert(expected.end(), std::begin(ids), std::end(ids));
        EXPECT_EQ(found, expected);
        const auto* name = checked.GetComponent<Components::Name>(FindBySceneId(checked, "base"));
        ASSERT_NE(name, nullptr);
        EXPECT_EQ(name->View(), "Own");
    };

    ChangeOnDisk(*m_Library, file, crate, with);
    expectOneOfEach(world);
    (void)SaveLowered(world, "Saved.scene");
    ECS::World again;
    const auto reloaded = Reload(again, EngineCore::GetInstance().GetResolvedAssetRoot() / "Saved.scene");
    ASSERT_TRUE(reloaded) << Log();
    EXPECT_TRUE(reloaded.Degradation.skips.empty()) << Log();
    expectOneOfEach(again);
}

// The scene removed the door that a component of the prefab names, and the file of the prefab changes before the module
// of the component loads. The link is empty then, and a save has no line of it.
TEST_F(PrefabLibraryTests, AKeptLinkOfThePrefabToARemovedPartIsNoChangeOfTheScene)
{
    const auto gateOfSpeed = [](int speed)
    {
        return std::format("[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"door\" parent=\"root\"]\n"
                           "[entity id=\"lever\" parent=\"root\"]\nLateRemovedLinkProbe.Target = \"door\"\n"
                           "LateRemovedLinkProbe.Speed = {}\n",
                           speed);
    };
    const std::filesystem::path file = Write("Gate.prefab", gateOfSpeed(1));
    const GUID gate = Register(file);
    ECS::World world;
    const auto readResult = Load(world, "Gates.scene",
                                 "[scene name=\"Gates\" version=1]\n[resource id=\"gate\" path=\"Gate.prefab\"]\n"
                                 "[prefab id=\"west\" source=\"gate\"]\n-entity door\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    ChangeOnDisk(*m_Library, file, gate, gateOfSpeed(2));
    RegisterLateProbe<LateRemovedLinkProbe>("LateRemovedLinkProbe");
    Scene::ResolveKeptComponents(world);
    const auto* lever = world.GetComponent<LateRemovedLinkProbe>(FindBySceneId(world, "west.lever"));
    ASSERT_NE(lever, nullptr) << Log();
    EXPECT_EQ(lever->Speed, 2);
    EXPECT_FALSE(lever->Target.IsValid()) << Log();
    const std::string saved = SaveLowered(world, "GatesSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "lever/"), 0u) << saved;
}

// The load counts a refused override as kept, and that is true through a save, a change of
// the same field in the prefab, and a load of the saved scene.
TEST_F(PrefabLibraryTests, ARefusedOverrideIsCountedAsKeptAndStaysInEachSave)
{
    const auto craneOfType = [](int type)
    {
        return std::format("[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"arm\" parent=\"root\"]\n"
                           "Light.type = {}\n",
                           type);
    };
    const std::filesystem::path file = Write("Crane.prefab", craneOfType(1));
    const GUID crane = Register(file);
    ECS::World world;
    const auto readResult = Load(world, "Harbor.scene",
                                 "[scene name=\"Harbor\" version=1]\n"
                                 "[resource id=\"crane\" path=\"Crane.prefab\"]\n"
                                 "[prefab id=\"crane\" source=\"crane\"]\n"
                                 "arm/Light.type = NotANumber\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_EQ(readResult.Degradation.skips.size(), 1u) << Log();
    EXPECT_TRUE(readResult.Degradation.skips.front().preserved);
    EXPECT_EQ(Scene::OutstandingSkipCount(world, readResult.Degradation, Scene::SceneDegradation::SaveEffect::Removes),
              0u);
    const std::string_view line = "arm/light.type = notanumber\n";
    EXPECT_EQ(CountOccurrences(SaveLowered(world, "HarborSaved.scene"), line), 1u) << Log();

    ChangeOnDisk(*m_Library, file, crane, craneOfType(2));
    const std::string saved = SaveLowered(world, "HarborSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, line), 1u) << saved;
    ECS::World reopened;
    const auto reread = Reload(reopened, EngineCore::GetInstance().GetResolvedAssetRoot() / "HarborSaved.scene");
    ASSERT_TRUE(reread) << reread.Error->message;
    EXPECT_EQ(reread.Degradation.skips.size(), 1u) << Log();
    EXPECT_EQ(CountOccurrences(SaveLowered(reopened, "HarborAgain.scene"), line), 1u) << Log();
}

// The members of a region have numbers in the file. The log has the line of the file for the member that goes, and none
// for the member behind it, which only gets another number.
TEST_F(PrefabLibraryTests, TheLogHasTheLineOfTheFileForAMemberOfARegionWhosePartGoes)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    for (const uint32 lost : {1u, 2u})
    {
        SCOPED_TRACE(lost);
        ChangeOnDisk(*m_Library, file, crate, kCratePrefab);
        ECS::World world;
        const auto readResult = Load(world, "Main.scene",
                                     "[scene name=\"Main\" version=1]\n[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                     "[entity id=\"forest\"]\n[entity id=\"lake\"]\n[entity id=\"region\"]\n"
                                     "[prefab id=\"crate\" source=\"crate\"]\n");
        ASSERT_TRUE(readResult) << readResult.Error->message;
        Components::MarkupRegion region;
        region.MemberCount = 3;
        region.Members[0].Entity = FindBySceneId(world, "forest");
        region.Members[lost].Entity = FindBySceneId(world, "crate.lid.handle");
        region.Members[3 - lost].Entity = FindBySceneId(world, "lake");
        world.AddComponentImmediate(FindBySceneId(world, "region"), region);
        Logger::Log::Flush();
        m_Capture->Clear();

        ChangeOnDisk(*m_Library, file, crate,
                     std::string(kCratePrefab.substr(0, kCratePrefab.find("[entity id=\"handle"))));
        EXPECT_EQ(CountLines(std::format("entity \"region\": 'MarkupRegion.member{} = include \"crate.lid.handle\"' "
                                         "names \"lid.handle\", which the prefab does not have.",
                                         lost)),
                  1u)
            << Log();
        EXPECT_EQ(CountLines("The open scene loses the line."), 1u) << Log();
    }
}

// Entity fields name a part, and the file of the prefab loses it: a field of an object of the scene, and one that the
// scene put on another part. The log has the line of each one, once.
TEST_F(PrefabLibraryTests, TheLogNamesEachFieldOfAnOpenSceneWhosePartGoes)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                 "[entity id=\"sky\"]\nSkyEnvironment.SunLight = \"crate.lid.handle\"\n"
                                 "[entity id=\"bell\"]\nPrefabLinkProbe.Target = \"crate.lid\"\n"
                                 "[prefab id=\"crate\" source=\"crate\"]\n"
                                 "+lid/PrefabLinkProbe\nlid/PrefabLinkProbe.Target = \"crate.lid.handle\"\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_FALSE(readResult.Degradation.IsDegraded()) << Log();
    const ECS::EntityHandle runtimeOnly = world.CreateEntity();
    world.AddComponentImmediate(runtimeOnly, Components::RuntimeOnlyEntity{});
    world.AddComponentImmediate(runtimeOnly, PrefabLinkProbe{FindBySceneId(world, "crate.lid.handle")});

    const std::string withoutHandle(kCratePrefab.substr(0, kCratePrefab.find("[entity id=\"handle")));
    ChangeOnDisk(*m_Library, file, crate, withoutHandle);
    ChangeOnDisk(*m_Library, file, crate, withoutHandle + "[entity id=\"foot\" parent=\"root\"]\n");
    for (const std::string_view line : {"\"sky\": 'SkyEnvironment.SunLight", "\"crate.lid\": 'PrefabLinkProbe.Target"})
    {
        EXPECT_EQ(CountLines("entity " + std::string(line) + " = \"crate.lid.handle\"' names \"lid.handle\", which the "
                             "prefab does not have. The open scene loses the line."),
                  1u)
            << line << "\n" << Log();
    }
    EXPECT_EQ(CountLines("The open scene loses the line."), 2u) << Log();

    const std::string saved = SaveLowered(world, "Saved.scene");
    EXPECT_EQ(CountOccurrences(saved, "crate.lid.handle"), 0u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "prefablinkprobe.target = \"crate.lid\""), 1u) << saved;
}

// A component of a game has no schema of its own. The log has its lost line. It has nothing for a field that no save
// writes, and for a text that is equal to the id of the part.
TEST_F(PrefabLibraryTests, TheLogNamesALostFieldOfAComponentWithoutASchemaOfItsOwn)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                 "[entity id=\"lamp\"]\nPrefabReflectedLinkProbe.Target = \"crate.lid.handle\"\n"
                                 "PrefabReflectedLinkProbe.Note = \"crate.lid.handle\"\n"
                                 "[prefab id=\"crate\" source=\"crate\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_FALSE(readResult.Degradation.IsDegraded()) << Log();
    ASSERT_EQ(Scene::SceneSchemaRegistry::FindForComponentType(ECS::GetComponentTypeId<PrefabReflectedLinkProbe>()),
              nullptr);
    const ECS::EntityHandle lamp = FindBySceneId(world, "lamp");
    PrefabReflectedLinkProbe link = *world.GetComponent<PrefabReflectedLinkProbe>(lamp);
    ASSERT_EQ(link.Target, FindBySceneId(world, "crate.lid.handle"));
    link.Seen = link.Target;
    world.AddComponentImmediate(lamp, link);

    ChangeOnDisk(*m_Library, file, crate,
                 std::string(kCratePrefab.substr(0, kCratePrefab.find("[entity id=\"handle"))));
    EXPECT_EQ(CountLines("entity \"lamp\": 'PrefabReflectedLinkProbe.Target = \"crate.lid.handle\"' names "
                         "\"lid.handle\", which the prefab does not have. The open scene loses the line."),
              1u)
        << Log();
    EXPECT_EQ(CountLines("The open scene loses the line."), 1u) << Log();
    const std::string saved = SaveLowered(world, "Saved.scene");
    EXPECT_EQ(CountOccurrences(saved, "crate.lid.handle"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "note = \"crate.lid.handle\""), 1u) << saved;
}

// A prefab that comes into a scene without a load report, from the editor or from a field of a component, tells its lost
// parts in the log.
TEST_F(PrefabLibraryTests, TheLogNamesAnObjectUnderALostPartOfAPrefabThatIsPlacedOrNamedInAField)
{
    Register(Write("Vault.prefab", kRootOnlyPrefab));
    constexpr std::string_view kGate = "[prefab version=1]\n[resource id=\"vault\" path=\"Vault.prefab\"]\n"
                                       "[entity id=\"root\"]\n"
                                       "[prefab id=\"west\" source=\"vault\" parent=\"root\"]\n"
                                       "[entity id=\"plank\" parent=\"west.door\"]\n";
    const GUID placed = Register(Write("Placed.prefab", kGate));
    const GUID named = Register(Write("Named.prefab", kGate));
    ECS::World world;
    ASSERT_TRUE(Scene::PlacePrefab(world, placed, Components::Transform{}, {}).IsValid()) << Log();
    EXPECT_EQ(CountLines("Prefab Placed.prefab: entity \"west.door.plank\" at Placed.prefab:5: parent=\"west.door\""), 1u)
        << Log();
    const auto readResult = Load(world, "Spawner.scene",
                                 "[scene name=\"Spawner\" version=1]\n[entity id=\"spawner\"]\n"
                                 "PrefabSpawnerProbe.Prefab = [path=\"Named.prefab\" guid=\"" +
                                     named.ToString() + "\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(CountLines("Prefab Named.prefab: entity \"west.door.plank\" at Named.prefab:5: parent=\"west.door\""), 1u)
        << Log();
}

// A prefab loses a part while a scene is open. The scene loses each override that names the part, and the log has each one
// with its value. An instance without overrides has no line.
TEST_F(PrefabLibraryTests, TheLogNamesEachOverrideOfAPartThatThePrefabLosesWhileASceneIsOpen)
{
    const std::filesystem::path crate = Write("Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                              "[entity id=\"lid\" parent=\"root\"]\n"
                                                              "Transform.position = (0, 1, 0)\n"
                                                              "[entity id=\"handle\" parent=\"lid\"]\n");
    const GUID crateGuid = Register(crate);
    ECS::World world;
    const auto readResult = Load(world, "Yard.scene", "[scene name=\"Yard\" version=1]\n"
                                                      "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                                      "[prefab id=\"plain\" source=\"crate\"]\n"
                                                      "[prefab id=\"crate\" source=\"crate\"]\n"
                                                      "Name.value = \"Kept\"\n"
                                                      "lid/Name.value = \"Brass\"\n"
                                                      "lid/Transform.position = (1, 2, 3)\n"
                                                      "-entity lid.handle\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_FALSE(readResult.Degradation.IsDegraded()) << Log();

    ChangeOnDisk(*m_Library, crate, crateGuid, kRootOnlyPrefab);
    EXPECT_EQ(world.GetEntityCount(), 2u);
    for (const std::string_view line :
         {"entity \"crate.lid\": 'lid/Name.value = \"Brass\"' names \"lid\", which the prefab does not have.",
          "entity \"crate.lid\": 'lid/Transform.position = (1, 2, 3)' names \"lid\", which the prefab does not have.",
          "entity \"crate.lid.handle\": '-entity lid.handle' names \"lid.handle\", which the prefab does not have."})
        EXPECT_EQ(CountLines("Prefab Crate.prefab: " + std::string(line)), 1u) << line << Log();
    EXPECT_EQ(CountLines("which the prefab does not have"), 3u) << Log();
}

// The log has the switch of a component as a save writes it: one line where the prefab switches the component off and
// the instance has it on, and no line for an added component that is on.
TEST_F(PrefabLibraryTests, TheLogOfALostPartHasASwitchOnlyWhereASaveWritesOne)
{
    const std::filesystem::path crate = Write("Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                              "[entity id=\"lid\" parent=\"root\"]\n"
                                                              "ReflectionProbe.enabled = false\n"
                                                              "[entity id=\"hinge\" parent=\"root\"]\n");
    const GUID crateGuid = Register(crate);
    ECS::World world;
    const auto readResult = Load(world, "Yard.scene", "[scene name=\"Yard\" version=1]\n"
                                                      "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                                      "[prefab id=\"crate\" source=\"crate\"]\n"
                                                      "lid/ReflectionProbe.enabled = true\n"
                                                      "+hinge/ReflectionProbe\n"
                                                      "hinge/ReflectionProbe.Intensity = 2\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_FALSE(readResult.Degradation.IsDegraded()) << Log();

    ChangeOnDisk(*m_Library, crate, crateGuid, kRootOnlyPrefab);
    EXPECT_EQ(CountLines("'lid/ReflectionProbe.enabled = true' names"), 1u) << Log();
    EXPECT_EQ(CountLines("'+hinge/ReflectionProbe' names"), 1u) << Log();
    EXPECT_EQ(CountLines("hinge/ReflectionProbe.enabled"), 0u) << Log();
}

// A prefab removes a component from a part while a scene is open. The scene loses its values of the component, and the log
// has each one. A component that no instance changes has no line, and neither has a change of another component.
TEST_F(PrefabLibraryTests, TheLogNamesEachOverrideOfAComponentThatThePrefabLosesWhileASceneIsOpen)
{
    const std::filesystem::path crate = Write("Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                              "Light.intensity = 2\n"
                                                              "[entity id=\"lid\" parent=\"root\"]\n"
                                                              "Light.intensity = 3\nLight.range = 10\n");
    const GUID crateGuid = Register(crate);
    ECS::World world;
    const auto readResult = Load(world, "Yard.scene", "[scene name=\"Yard\" version=1]\n"
                                                      "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                                      "[prefab id=\"plain\" source=\"crate\"]\n"
                                                      "[prefab id=\"crate\" source=\"crate\"]\n"
                                                      "Light.intensity = 7\n"
                                                      "lid/Name.value = \"Kept\"\n"
                                                      "lid/Light.range = 20\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_FALSE(readResult.Degradation.IsDegraded()) << Log();

    ChangeOnDisk(*m_Library, crate, crateGuid,
                 "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"lid\" parent=\"root\"]\n");
    EXPECT_EQ(world.GetComponent<Components::Light>(FindBySceneId(world, "crate.lid")), nullptr);
    EXPECT_EQ(NameOf(world, FindBySceneId(world, "crate.lid")), "Kept");
    for (const std::string_view line : {"entity \"crate\": 'Light.intensity = 7' names \"Light\", which",
                                        "entity \"crate.lid\": 'lid/Light.range = 20' names \"lid/Light\", which"})
        EXPECT_EQ(CountLines("Prefab Crate.prefab: " + std::string(line)), 1u) << line << Log();
    EXPECT_EQ(CountLines("put the component back in the prefab"), 2u) << Log();
    EXPECT_EQ(CountLines("The open scene loses the line"), 2u) << Log();
}

// The root of a prefab loses its place and its name while a scene is open. They belong to each instance, so the instance
// keeps its own, as after the scene opens again. Another component of the root goes.
TEST_F(PrefabLibraryTests, AnInstanceKeepsItsPlaceAndNameWhenTheRootOfThePrefabLosesThem)
{
    const std::filesystem::path crate = Write("Crate.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                              "Name.value = \"Crate\"\nTransform.position = (1, 0, 0)\n"
                                                              "Light.intensity = 2\n");
    const GUID crateGuid = Register(crate);
    ECS::World world;
    const auto readResult = Load(world, "Yard.scene", "[scene name=\"Yard\" version=1]\n"
                                                      "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                                      "[prefab id=\"crate\" source=\"crate\"]\n"
                                                      "Name.value = \"Mine\"\nTransform.position = (4, 5, 6)\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    ChangeOnDisk(*m_Library, crate, crateGuid, kRootOnlyPrefab);
    const ECS::EntityHandle root = FindBySceneId(world, "crate");
    EXPECT_EQ(world.GetComponent<Components::Light>(root), nullptr);
    EXPECT_EQ(NameOf(world, root), "Mine");
    const auto* transform = world.GetComponent<Components::Transform>(root);
    ASSERT_NE(transform, nullptr);
    EXPECT_EQ(transform->Position.Y, 5.0);
    const std::string saved = SaveLowered(world, "YardSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "transform.position = (4, 5, 6)\n"), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "name.value = \"mine\"\n"), 1u) << saved;
}

// The root of a prefab gains a place while a scene is open. An instance without a place takes it, as after the scene opens
// again. An instance that has a place, or that removed the place of the prefab, does not change.
TEST_F(PrefabLibraryTests, AnInstanceWithoutAPlaceTakesTheOneThatTheRootOfThePrefabGains)
{
    const std::filesystem::path crate = Write("Crate.prefab", kRootOnlyPrefab);
    const GUID crateGuid = Register(crate);
    ECS::World world;
    const auto readResult = Load(world, "Yard.scene", "[scene name=\"Yard\" version=1]\n"
                                                      "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                                      "[prefab id=\"bare\" source=\"crate\"]\n"
                                                      "[prefab id=\"placed\" source=\"crate\"]\n"
                                                      "Transform.position = (4, 5, 6)\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_EQ(world.GetComponent<Components::Transform>(FindBySceneId(world, "bare")), nullptr);

    const std::string withAPlace = std::string(kRootOnlyPrefab) + "Transform.position = (1, 2, 3)\n";
    ChangeOnDisk(*m_Library, crate, crateGuid, withAPlace);
    const auto* bare = world.GetComponent<Components::Transform>(FindBySceneId(world, "bare"));
    ASSERT_NE(bare, nullptr);
    EXPECT_EQ(bare->Position.Y, 2.0);
    EXPECT_EQ(world.GetComponent<Components::Transform>(FindBySceneId(world, "placed"))->Position.Y, 5.0);
    const std::string saved = SaveLowered(world, "YardSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "-transform"), 0u) << saved;

    world.RemoveComponentImmediate<Components::Transform>(FindBySceneId(world, "bare"));
    ChangeOnDisk(*m_Library, crate, crateGuid, withAPlace + "Light.intensity = 2\n");
    EXPECT_NE(world.GetComponent<Components::Light>(FindBySceneId(world, "bare")), nullptr);
    EXPECT_EQ(world.GetComponent<Components::Transform>(FindBySceneId(world, "bare")), nullptr);
}

// The same for a part that the nested instance removes: the outer prefab opens, with the objects under the nearest part.
TEST_F(PrefabLibraryTests, AnObjectOfAPrefabUnderAPartThatANestedInstanceRemovesGoesToTheNearestPart)
{
    Register(Write("Vault.prefab", kVaultPrefab));
    std::string wing(kWingPrefab);
    const std::string_view west = "[prefab id=\"west\" source=\"vault\" parent=\"root\"]\n";
    wing.insert(wing.find(west) + west.size(), "-entity door\n");
    Register(Write("Wing.prefab", wing));
    ECS::World world;
    const auto readResult = Load(world, "Palace.scene", kPalaceScene);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(ParentIdOf(world, "wing.west.door.plank"), "wing.west") << Log();
    EXPECT_EQ(ParentIdOf(world, "wing.west.door.east"), "wing.west") << Log();
    EXPECT_EQ(ParentIdOf(world, "wing.west.door.east.door.peg"), "wing.west.door.east.door") << Log();
    EXPECT_EQ(NameOf(world, FindBySceneId(world, "wing.west.door.plank.nail")), "Bent") << Log();
    const auto rows = ParentRows(readResult.Degradation);
    ASSERT_EQ(rows.size(), 2u) << Log();
    EXPECT_NE(rows[0].message.find("\"door\", which this instance removes"), std::string::npos) << rows[0].message;
}

// A prefab with a part that has a long path.
const std::string kArmId(40, 'a');
const std::string kHandId(30, 'h');
const std::string kRobotPrefab = "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"" + kArmId +
                                 "\" parent=\"root\"]\n[entity id=\"" + kHandId + "\" parent=\"" + kArmId + "\"]\n";

constexpr std::string_view kYardScene = "[scene name=\"Yard\" version=1]\n"
                                        "[resource id=\"crane\" path=\"Crane.prefab\"]\n"
                                        "[prefab id=\"crane\" source=\"crane\"]\n";

// A prefab made from an object that holds a nested instance names a part of it by its path. An entity and an instance
// under the part are there again in each new instance. When the nested prefab loses the part, they go under the nearest
// part that is left. What is under a hand that stays is not moved.
TEST_F(PrefabLibraryTests, AnObjectOfAPrefabUnderAPartWithALongPathIsThereInANewInstance)
{
    const std::filesystem::path robotFile = Write("Robot.prefab", kRobotPrefab);
    const GUID robot = Register(robotFile);
    const GUID toy = Register(Write("Toy.prefab", kRobotPrefab));
    ECS::World world;
    const ECS::EntityHandle crane = CreateNamed(world, "Crane", {});
    const ECS::EntityHandle placed = Scene::PlacePrefab(world, robot, Components::Transform{}, crane);
    ASSERT_TRUE(placed.IsValid()) << Log();
    const ECS::EntityHandle hand = FindChild(world, FindChild(world, placed));
    CreateNamed(world, "Glove", hand);
    const ECS::EntityHandle held = Scene::PlacePrefab(world, toy, Components::Transform{}, hand);
    world.AddComponentImmediate(held, Components::MakeName("Held"));
    const ECS::EntityHandle inToy =
        Scene::PlacePrefab(world, toy, Components::Transform{}, FindChild(world, FindChild(world, held)));
    world.AddComponentImmediate(inToy, Components::MakeName("InToy"));
    const std::filesystem::path file = EngineCore::GetInstance().GetResolvedAssetRoot() / "Crane.prefab";
    std::string error;
    ASSERT_FALSE(Scene::CreatePrefab(world, crane, file, error).Prefab.IsNull()) << error << "\n"
                                                                                 << Log();
    const std::string text = ReadText(file);
    ASSERT_EQ(CountOccurrences(text, kArmId + "." + kHandId + "\"]"), 3u) << text;

    ECS::World other;
    const auto readResult = Load(other, "Yard.scene", kYardScene);
    ASSERT_TRUE(readResult) << readResult.Error->message << "\n"
                            << text;
    EXPECT_FALSE(readResult.Degradation.IsDegraded()) << Log();
    const ECS::EntityHandle otherHand = FindBySceneId(other, "crane.robot." + kArmId + "." + kHandId);
    ASSERT_TRUE(otherHand.IsValid()) << text;
    EXPECT_TRUE(FindChildNamed(other, otherHand, "Glove").IsValid()) << Log();
    EXPECT_TRUE(FindChildNamed(other, otherHand, "Held").IsValid()) << Log();
    EXPECT_EQ(CountOccurrences(SaveLowered(other, "YardSaved.scene"), "entity"), 0u);

    ChangeOnDisk(*m_Library, robotFile, robot, kRootOnlyPrefab);
    ECS::World afterwards;
    const auto reread = Load(afterwards, "Yard.scene", kYardScene);
    ASSERT_TRUE(reread) << reread.Error->message << "\n"
                        << text;
    const ECS::EntityHandle robotNow = FindBySceneId(afterwards, "crane.robot");
    EXPECT_TRUE(FindChildNamed(afterwards, robotNow, "Glove").IsValid()) << Log();
    const ECS::EntityHandle heldNow = FindChildNamed(afterwards, robotNow, "Held");
    ASSERT_TRUE(heldNow.IsValid()) << Log();
    const ECS::EntityHandle toyHand = FindChild(afterwards, FindChild(afterwards, heldNow));
    EXPECT_TRUE(FindChildNamed(afterwards, toyHand, "InToy").IsValid()) << Log();
    EXPECT_EQ(ParentRows(reread.Degradation).size(), 2u) << Log();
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

    const auto valuesOf = [](ECS::World& shown)
    {
        std::vector<std::int32_t> values;
        shown.Query<ECS::Read<LateMarkerProbe>>().Each([&values](ECS::EntityHandle, const LateMarkerProbe& marker)
                                                       { values.push_back(marker.Value); });
        return values;
    };
    RegisterLateProbe<LateMarkerProbe>("LateMarkerProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 0u) << "the instance takes it with the rebuilt template " << Log();
    EXPECT_EQ(valuesOf(world), std::vector<std::int32_t>{7}) << Log();
    const Scene::PrefabTemplate* rebuilt = m_Library->FindByGuid(outpost);
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 0u) << Log();
    EXPECT_EQ(m_Library->FindByGuid(outpost), rebuilt) << "a second call rebuilds nothing";
    m_Library->CollectAtFrameBoundary();
    EXPECT_EQ(m_Library->GetRetiredCount(), 0u) << "the placed instance shows the rebuilt template";

    ECS::World reopened;
    const auto second = Load(reopened, "Frontier.scene", kFrontier);
    ASSERT_TRUE(second) << second.Error->message;
    EXPECT_EQ(valuesOf(reopened), std::vector<std::int32_t>{7}) << Log();
}

// A listener reads the settled scene: a module's kept data is applied to the instances and to the scene's own entities
// before the first notice. Each notice comes once, and a call that applies nothing gives none. The prefab does not name
// Range, so the rebuilt template has a line that the instance lacks: this changes the instance.
TEST_F(PrefabLibraryTests, TheNoticesOfAModuleLoadComeOnceAfterAllKeptDataIsApplied)
{
    Register(Write("Lighthouse.prefab", "[prefab version=1]\n[entity id=\"root\"]\nLateBeaconProbe.Value = 7\n"));
    ECS::World world;
    const auto readResult = Load(world, "Coast.scene",
                                 "[scene name=\"Coast\" version=1]\n"
                                 "[resource id=\"lighthouse\" path=\"Lighthouse.prefab\"]\n"
                                 "[prefab id=\"lighthouse\" source=\"lighthouse\"]\n"
                                 "[entity id=\"buoy\"]\n"
                                 "LateBeaconProbe.Value = 3\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    std::vector<std::string> notices;
    const auto record = [&notices](const char* name, ECS::World& told)
    { notices.push_back(std::string(name) + (told.GetUnresolvedComponents().Empty() ? " settled" : " early")); };
    const EventSubscription applied =
        Scene::SubscribeKeptDataApplied([&record](ECS::World& told) { record("applied", told); });
    const EventSubscription changed =
        Scene::SubscribePrefabInstancesChanged([&record](ECS::World& told) { record("instances", told); });

    EXPECT_EQ(Scene::ResolveKeptComponents(world), 0u) << Log();
    EXPECT_EQ(notices, std::vector<std::string>{}) << "a call that applies nothing gave a notice";

    RegisterLateProbe<LateBeaconProbe>("LateBeaconProbe");
    EXPECT_EQ(Scene::ResolveKeptComponents(world), 1u) << "the instance takes it with the rebuilt template " << Log();
    EXPECT_EQ(notices, (std::vector<std::string>{"applied settled", "instances settled"})) << Log();
    (void)Scene::ResolveKeptComponents(world);
    EXPECT_EQ(notices.size(), 2u) << "a second call gave a notice";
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

// A prefab gets a PrefabRef on its root and a part with another one while a scene is open. The scene keeps the prefabs that
// they name, so the game can spawn both.
TEST_F(PrefabLibraryTests, AnOpenSceneKeepsThePrefabsThatAChangedPrefabNames)
{
    const auto spawns = [](const GUID& prefab)
    { return "PrefabSpawnerProbe.Prefab = [guid=\"" + prefab.ToString() + "\"]\n"; };
    const GUID soldier = Register(Write("Soldier.prefab", kSoldierPrefab));
    const GUID archer = Register(Write("Archer.prefab", kRootOnlyPrefab));
    const std::filesystem::path file = Write("Barracks.prefab", kRootOnlyPrefab);
    const GUID barracks = Register(file);
    ECS::World world;
    const auto readResult = Load(world, "Camp.scene", "[scene name=\"Camp\" version=1]\n"
                                                      "[resource id=\"b\" path=\"Barracks.prefab\"]\n"
                                                      "[prefab id=\"barracks\" source=\"b\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    ChangeOnDisk(*m_Library, file, barracks,
                 std::string(kRootOnlyPrefab) + spawns(soldier) + "[entity id=\"tower\" parent=\"root\"]\n" +
                     spawns(archer));
    EXPECT_TRUE(Scene::SpawnPrefab(world, soldier, Components::Transform{}, {}).IsValid()) << Log();
    EXPECT_TRUE(Scene::SpawnPrefab(world, archer, Components::Transform{}, {}).IsValid()) << Log();
    EXPECT_EQ(CountLines(kNotResidentMessage), 0u) << Log();
}

// A tool changes a prefab so that it places another one, and writes that other prefab after it, first with an error. The
// open scene keeps the previous version until the other prefab can be read, and then takes the new one.
TEST_F(PrefabLibraryTests, APrefabThatPlacesAnotherOneIsBuiltAgainWhenTheOtherOneArrives)
{
    const std::filesystem::path file = Write("Barracks.prefab", kRootOnlyPrefab);
    const GUID barracks = Register(file);
    ECS::World world;
    const auto readResult = Load(world, "Camp.scene", "[scene name=\"Camp\" version=1]\n"
                                                      "[resource id=\"b\" path=\"Barracks.prefab\"]\n"
                                                      "[prefab id=\"barracks\" source=\"b\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const auto arrives = [this](const std::string& text)
    {
        const GUID arrived[] = {Register(Write("Soldier.prefab", text))};
        m_Library->RebuildChanged(arrived);
    };

    ChangeOnDisk(*m_Library, file, barracks,
                 "[prefab version=1]\n[resource id=\"s\" path=\"Soldier.prefab\"]\n[entity id=\"root\"]\n"
                 "[prefab id=\"guard\" source=\"s\" parent=\"root\"]\n");
    EXPECT_EQ(CountLines("could not be rebuilt"), 1u) << Log();
    arrives("[prefab version=1]\n[entity id=\"root\"\n");
    EXPECT_EQ(CountLines("could not be rebuilt"), 2u) << Log();
    EXPECT_FALSE(FindBySceneId(world, "barracks.guard").IsValid());

    arrives(std::string(kSoldierPrefab));
    EXPECT_EQ(CountLines("could not be rebuilt"), 2u) << Log();
    EXPECT_TRUE(FindBySceneId(world, "barracks.guard").IsValid()) << Log();
    EXPECT_TRUE(FindBySceneId(world, "barracks.guard.rifle").IsValid()) << Log();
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

// A template build that fails part-way leaves none of its entities in the library world. The squad in the scene has no
// parts.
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
    const auto loaded = Load(world, "S.scene",
                             "[scene name=\"S\" version=1]\n[resource id=\"p\" path=\"Squad.prefab\"]\n"
                             "[prefab id=\"squad\" source=\"p\"]\n");
    ASSERT_TRUE(loaded) << loaded.Error->message;
    EXPECT_EQ(loaded.Degradation.skips.size(), 1u);
    EXPECT_EQ(world.GetEntityCount(), 1u);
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

// The lines that place Crate.prefab as the instance "crate".
constexpr std::string_view kCrateSection = "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                           "[prefab id=\"crate\" source=\"crate\"]\n";

// The names of the lids of `world`, each behind the scene id, in the order of the ids.
std::vector<std::string> LidNames(ECS::World& world)
{
    std::vector<std::string> lids;
    world.Query<ECS::Read<Components::Name>, ECS::Read<Components::SceneEntityTag>>().Each(
        [&lids](ECS::EntityHandle, const Components::Name& name, const Components::SceneEntityTag& tag)
        {
            if (tag.View().ends_with("lid"))
                lids.push_back(std::format("{} {}", tag.View(), name.View()));
        });
    std::ranges::sort(lids);
    return lids;
}

// The height of `entity` in its parent, or -1 without a place.
double HeightOf(const ECS::World& world, ECS::EntityHandle entity)
{
    const auto* transform = world.GetComponent<Components::Transform>(entity);
    return transform ? transform->GetPosition().Y : -1.0;
}

// Each id in a subscene has a dot, like the id of a part. The instances there follow their prefab as the ones of the
// scene do, also with a long id.
TEST_F(PrefabLibraryTests, AFileChangeReachesTheInstancesOfSubscenes)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    const std::string house(60, 'h');
    Write("House.scene", "[scene name=\"House\" version=1]\n" + std::string(kCrateSection));
    Write("Village.scene", "[scene name=\"Village\" version=1]\n" + std::string(kCrateSection) +
                               "[resource id=\"house\" path=\"House.scene\"]\n"
                               "[subscene id=\"" + house + "\" source=\"house\"]\n");
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n" + std::string(kCrateSection) +
                                     "[resource id=\"village\" path=\"Village.scene\"]\n"
                                     "[subscene id=\"village\" source=\"village\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_EQ(LidNames(world).size(), 3u);

    ChangeOnDisk(*m_Library, file, crate, kCrateTopPrefab);

    for (const std::string& lid : LidNames(world))
        EXPECT_TRUE(lid.ends_with(" Top")) << lid;
}

// The ids of an added scene have a dot too. The next save writes its objects into the open scene, and an old value of
// an instance would be an override there.
TEST_F(PrefabLibraryTests, AFileChangeReachesTheInstancesOfAnAddedSceneAndTheSaveWritesNoOldValue)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const auto readResult = Load(world, "Main.scene", "[scene name=\"Main\" version=1]\n" + std::string(kCrateSection));
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const auto addResult = AddScene(world, "Yard.scene",
                                    "[scene name=\"Yard\" version=1]\n" + std::string(kCrateSection) +
                                        "[prefab id=\"small\" source=\"crate\" parent=\"crate.lid\"]\n");
    ASSERT_TRUE(addResult) << addResult.Error->message;
    ASSERT_EQ(LidNames(world).size(), 3u);

    ChangeOnDisk(*m_Library, file, crate, kCrateTopPrefab);

    for (const std::string& lid : LidNames(world))
        EXPECT_TRUE(lid.ends_with(" Top")) << lid;
    const std::string saved = SaveLowered(world, "MainSaved.scene");
    EXPECT_EQ(saved.find("lid/"), std::string::npos) << saved;
}

// The prefab gains a part with the id and the place of another instance of a subscene. That instance stays one of its
// own.
TEST_F(PrefabLibraryTests, AFileChangeReachesAnInstanceWhoseAddressThePrefabGivesToANewPart)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    Write("Yard.scene", "[scene name=\"Yard\" version=1]\n" + std::string(kCrateSection) +
                            "[prefab id=\"small\" source=\"crate\" parent=\"crate.lid\"]\n");
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n[resource id=\"yard\" path=\"Yard.scene\"]\n"
                                 "[subscene id=\"yard\" source=\"yard\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    ChangeOnDisk(*m_Library, file, crate, std::string(kCrateTopPrefab) + "[entity id=\"small\" parent=\"lid\"]\n");

    EXPECT_EQ(LidNames(world), (std::vector<std::string>{"yard.crate.lid Top", "yard.small.lid Top"}));
}

// A yard with a crate that has the id `crateId`, and with a small one under its lid. Both lids have names of the yard.
std::string YardPrefab(std::string_view crateId)
{
    return std::format("[prefab version=1]\n"
                       "[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                       "[entity id=\"root\"]\n"
                       "[prefab id=\"{0}\" source=\"crate\" parent=\"root\"]\n"
                       "lid/Name.value = \"Yard lid\"\n"
                       "[prefab id=\"small\" source=\"crate\" parent=\"{0}.lid\"]\n"
                       "lid/Name.value = \"Small lid\"\n",
                       crateId);
}

// An instance that a person drags out of the instance around it keeps its id until the next save.
TEST_F(PrefabLibraryTests, AFileChangeReachesANestedInstanceThatLeftItsInstanceAndTheSaveWritesNoOldValue)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    Register(Write("Yard.prefab", YardPrefab("crate")));
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n" + std::string(kCrateSection) +
                                     "[resource id=\"yard\" path=\"Yard.prefab\"]\n"
                                     "[prefab id=\"yard\" source=\"yard\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle nested = FindBySceneId(world, "yard.crate");
    ASSERT_TRUE(nested.IsValid());
    world.RemoveComponentImmediate<Components::Parent>(nested);

    ChangeOnDisk(*m_Library, file, crate, kCrateTopPrefab);

    EXPECT_DOUBLE_EQ(HeightOf(world, FindBySceneId(world, "yard.crate.lid")), 2.0);
    const std::string saved = SaveLowered(world, "MainSaved.scene");
    EXPECT_EQ(saved.find("lid/transform"), std::string::npos) << saved;
}

// A part takes a change of its own prefab with the instance around it, also when that one gets the change later and
// when its prefab gives the part another address at the same time. The lids keep the names that the yard gives them,
// and nothing of them is an override of the scene.
TEST_F(PrefabLibraryTests, ANestedInstanceTakesAFileChangeWithTheInstanceAroundItAndHasNoOverrideOfTheScene)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    const std::filesystem::path yardFile = Write("Yard.prefab", YardPrefab("crate"));
    const GUID changed[] = {crate, Register(yardFile)};
    const std::string crateLines(kCrateSection);
    const std::string yardLines = "[resource id=\"yard\" path=\"Yard.prefab\"]\n[prefab id=\"yard\" source=\"yard\"]\n";
    for (const std::string& places : {crateLines + yardLines, yardLines + crateLines})
    {
        SCOPED_TRACE(places);
        Write("Crate.prefab", kCratePrefab);
        Write("Yard.prefab", YardPrefab("crate"));
        m_Library->RebuildChanged(changed);
        Write("Village.scene", "[scene name=\"Village\" version=1]\n" + places);
        ECS::World world;
        const auto readResult = Load(world, "Main.scene",
                                     "[scene name=\"Main\" version=1]\n" + places +
                                         "[resource id=\"village\" path=\"Village.scene\"]\n"
                                         "[subscene id=\"village\" source=\"village\"]\n");
        ASSERT_TRUE(readResult) << readResult.Error->message;

        Write("Crate.prefab", kCrateTopPrefab);
        Write("Yard.prefab", YardPrefab("box"));
        m_Library->RebuildChanged(changed);

        for (const std::string_view id : {"yard", "village.yard"})
        {
            SCOPED_TRACE(id);
            Components::ParentRelationIndex parentIndex;
            std::vector<Scene::PrefabInstanceEntity> entities;
            ASSERT_TRUE(Scene::DescribePrefabInstance(world, FindBySceneId(world, id), parentIndex, entities));
            std::vector<std::string> lids;
            for (const Scene::PrefabInstanceEntity& entry : entities)
            {
                EXPECT_FALSE(entry.AddedOnInstance) << NameOf(world, entry.Entity);
                EXPECT_TRUE(entry.Overrides.empty()) << NameOf(world, entry.Entity);
                if (NameOf(world, entry.Entity).ends_with(" lid"))
                    lids.push_back(std::format("{} {}", NameOf(world, entry.Entity), HeightOf(world, entry.Entity)));
            }
            std::ranges::sort(lids);
            EXPECT_EQ(lids, (std::vector<std::string>{"Small lid 2", "Yard lid 2"}));
        }
    }
}

// The nested yard removes its crate, and a crate of an added scene stands at that place. Only the village decides what
// the parts of its yard are, and it has no crate there.
TEST_F(PrefabLibraryTests, AFileChangeReachesAnInstanceAtThePlaceOfAPartThatTheOuterPrefabRemoves)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    Register(Write("Yard.prefab", YardPrefab("crate")));
    Register(Write("Village.prefab", "[prefab version=1]\n[resource id=\"yard\" path=\"Yard.prefab\"]\n"
                                     "[entity id=\"root\"]\n"
                                     "[prefab id=\"yard\" source=\"yard\" parent=\"root\"]\n-entity crate\n"));
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n[resource id=\"yard\" path=\"Yard.prefab\"]\n"
                                 "[prefab id=\"yard\" source=\"yard\"]\n"
                                 "[resource id=\"village\" path=\"Village.prefab\"]\n"
                                 "[prefab id=\"village\" source=\"village\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const auto addResult = AddScene(world, "Crate.scene", "[scene name=\"Crate\" version=1]\n" + std::string(kCrateSection));
    ASSERT_TRUE(addResult) << addResult.Error->message;
    ECS::EntityHandle added;
    world.Query<ECS::Read<Components::SceneEntityTag>>().Each(
        [&added](ECS::EntityHandle entity, const Components::SceneEntityTag& tag)
        {
            if (tag.View().starts_with("import_") && tag.View().ends_with(".crate"))
                added = entity;
        });
    ASSERT_TRUE(added.IsValid());
    world.AddComponentImmediate(added, Components::Parent{FindBySceneId(world, "village.yard")});

    ChangeOnDisk(*m_Library, file, crate, kCrateTopPrefab);

    EXPECT_DOUBLE_EQ(HeightOf(world, FindChildNamed(world, added, "Top")), 2.0);
    const std::string saved = SaveLowered(world, "MainSaved.scene");
    EXPECT_EQ(saved.find("lid/"), std::string::npos) << saved;
}

// A script puts two crates under the lid of each other, and a third one under two objects that are the parents of each
// other. No walk up from them comes to a root. The file change still ends, and all three take it.
TEST_F(PrefabLibraryTests, AFileChangeReachesInstancesWhoseParentsFormALoop)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n" + std::string(kCrateSection) +
                                     "[prefab id=\"other\" source=\"crate\"]\n"
                                     "[entity id=\"box\"]\n[entity id=\"shelf\" parent=\"box\"]\n"
                                     "[prefab id=\"third\" source=\"crate\" parent=\"shelf\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle first = FindBySceneId(world, "crate");
    const ECS::EntityHandle second = FindBySceneId(world, "other");
    world.AddComponentImmediate(first, Components::Parent{FindBySceneId(world, "other.lid")});
    world.AddComponentImmediate(second, Components::Parent{FindBySceneId(world, "crate.lid")});
    world.AddComponentImmediate(FindBySceneId(world, "box"), Components::Parent{FindBySceneId(world, "shelf")});

    ChangeOnDisk(*m_Library, file, crate, kCrateTopPrefab);

    EXPECT_EQ(LidNames(world), (std::vector<std::string>{"crate.lid Top", "other.lid Top", "third.lid Top"}));
}

// Takes `part` out of its instance, as a move in the Hierarchy does.
void DragOut(ECS::World& world, ECS::EntityHandle part)
{
    ASSERT_TRUE(part.IsValid());
    const std::vector<Scene::PrefabPartPlace> parts = Scene::CapturePartPlaces(world, std::span(&part, 1));
    world.RemoveComponentImmediate<Components::Parent>(part);
    Scene::HoldPrefabsOf(world, parts);
}

// A script takes the lid of a crate out of it, and the lid has the name of the object that a link of the scene does not
// find. The save gives the lid another id, so the link does not go to the lid.
TEST_F(PrefabLibraryTests, APartThatLeftItsInstanceDoesNotGetTheIdOfAKeptLink)
{
    Register(Write("Crate.prefab", kCratePrefab));
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n[resource id=\"crate\" path=\"Crate.prefab\"]\n"
                                 "[entity id=\"lever\"]\nPrefabLinkProbe.Target = \"tower\"\n"
                                 "[prefab id=\"crate\" source=\"crate\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle lid = FindBySceneId(world, "crate.lid");
    ASSERT_TRUE(lid.IsValid());
    world.RemoveComponentImmediate<Components::Parent>(lid);
    world.AddComponentImmediate(lid, Components::Name("Tower"));
    const std::string saved = SaveLowered(world, "MainSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "[entity id=\"tower\""), 0u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "name.value = \"tower\""), 1u) << saved;
    EXPECT_EQ(CountOccurrences(saved, "prefablinkprobe.target = \"tower\"\n"), 1u) << saved;
}

// A move of a whole yard leaves its crate a part of it, so the prefab of the crate is not loaded for the world.
TEST_F(PrefabLibraryTests, AMoveLoadsThePrefabOfAnInstanceOnlyWhenItIsNoPartAnyMore)
{
    Register(Write("Crate.prefab", kCratePrefab));
    Register(Write("Yard.prefab", YardPrefab("crate")));
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n[resource id=\"yard\" path=\"Yard.prefab\"]\n"
                                 "[entity id=\"box\"]\n[prefab id=\"yard\" source=\"yard\" parent=\"box\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_EQ(m_Library->GetResidentCount(), 1u);

    ASSERT_NO_FATAL_FAILURE(DragOut(world, FindBySceneId(world, "yard")));
    EXPECT_EQ(m_Library->GetResidentCount(), 1u) << "the crate is still a part of the yard";
    ASSERT_NO_FATAL_FAILURE(DragOut(world, FindBySceneId(world, "yard.crate")));
    EXPECT_EQ(m_Library->GetResidentCount(), 2u);
}

// A yard that leaves the village gives its crate the change. The scene places no other yard. Without the prefab of the
// yard, the crate waits: its lid has a name of the yard, which would be an override of the scene.
TEST_F(PrefabLibraryTests, AnInstanceThatLeavesAnotherOneGivesItsNestedInstanceEachChangeAndNoOverride)
{
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    Register(Write("Yard.prefab", YardPrefab("crate")));
    Register(Write("Village.prefab", "[prefab version=1]\n[resource id=\"yard\" path=\"Yard.prefab\"]\n"
                                     "[entity id=\"root\"]\n"
                                     "[prefab id=\"yard\" source=\"yard\" parent=\"root\"]\n"));
    for (const bool holdsTheYard : {false, true})
    {
        SCOPED_TRACE(holdsTheYard);
        ChangeOnDisk(*m_Library, file, crate, kCratePrefab);
        ECS::World world;
        const auto readResult = Load(world, "Main.scene",
                                     "[scene name=\"Main\" version=1]\n" + std::string(kCrateSection) +
                                         "[resource id=\"village\" path=\"Village.prefab\"]\n"
                                         "[prefab id=\"village\" source=\"village\"]\n");
        ASSERT_TRUE(readResult) << readResult.Error->message;
        const ECS::EntityHandle yard = FindBySceneId(world, "village.yard");
        if (holdsTheYard)
            ASSERT_NO_FATAL_FAILURE(DragOut(world, yard));
        else
            world.RemoveComponentImmediate<Components::Parent>(yard);

        ChangeOnDisk(*m_Library, file, crate, kCrateTopPrefab);

        EXPECT_DOUBLE_EQ(HeightOf(world, FindBySceneId(world, "village.yard.crate.lid")), holdsTheYard ? 2.0 : 1.0);
        const std::string saved = SaveLowered(world, "MainSaved.scene");
        EXPECT_EQ(saved.find("lid/name"), std::string::npos) << saved;
        EXPECT_EQ(saved.find("lid/transform") == std::string::npos, holdsTheYard) << saved;
    }
}

// A part that a crate with a long id gains after it left its instance is a part for the save and for the next change
// too.
TEST_F(PrefabLibraryTests, AnInstanceWithALongIdKeepsAPartThatItsPrefabGains)
{
    const std::string nestedId(30, 'c');
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    Register(Write("Yard.prefab", YardPrefab(nestedId)));
    const std::string yardId(40, 'y');
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n[resource id=\"yard\" path=\"Yard.prefab\"]\n"
                                 "[prefab id=\"" + yardId + "\" source=\"yard\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle nested = FindBySceneId(world, yardId + "." + nestedId);
    ASSERT_NO_FATAL_FAILURE(DragOut(world, nested));

    ChangeOnDisk(*m_Library, file, crate,
                 std::string(kCratePrefab) + "[entity id=\"hinge\" parent=\"root\"]\nName.value = \"Hinge\"\n");
    const ECS::EntityHandle hinge = FindChildNamed(world, nested, "Hinge");
    ASSERT_TRUE(hinge.IsValid()) << Log();
    const std::string saved = SaveLowered(world, "MainSaved.scene");
    EXPECT_EQ(saved.find("hinge"), std::string::npos) << saved;

    ChangeOnDisk(*m_Library, file, crate,
                 std::string(kCratePrefab) + "[entity id=\"hinge\" parent=\"root\"]\nName.value = \"Steel\"\n");
    EXPECT_EQ(NameOf(world, hinge), "Steel") << Log();
}

// A field that names a part of such a crate is no override of the scene.
TEST_F(PrefabLibraryTests, AFieldThatNamesAPartOfAnInstanceWithALongIdIsNoOverrideOfTheScene)
{
    const std::string nestedId(30, 'c');
    const auto linkTo = [](std::string_view part)
    { return std::format("{}PrefabLinkProbe.Target = \"{}\"\n", kCratePrefab, part); };
    const std::filesystem::path file = Write("Crate.prefab", linkTo("lid"));
    const GUID crate = Register(file);
    Register(Write("Yard.prefab", YardPrefab(nestedId)));
    const std::string yardId(40, 'y');
    ECS::World world;
    const auto readResult = Load(world, "Main.scene",
                                 "[scene name=\"Main\" version=1]\n[resource id=\"yard\" path=\"Yard.prefab\"]\n"
                                 "[prefab id=\"" + yardId + "\" source=\"yard\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    const ECS::EntityHandle nested = FindBySceneId(world, yardId + "." + nestedId);
    const ECS::EntityHandle handle = FindChildNamed(world, FindChildNamed(world, nested, "Yard lid"), "Handle");
    ASSERT_NE(world.GetComponent<PrefabLinkProbe>(handle), nullptr);
    ASSERT_NO_FATAL_FAILURE(DragOut(world, nested));
    Components::ParentRelationIndex parentIndex;
    std::vector<Scene::PrefabInstanceEntity> described;
    ASSERT_TRUE(Scene::DescribePrefabInstance(world, nested, parentIndex, described));
    const auto shown = std::ranges::find(described, handle, &Scene::PrefabInstanceEntity::Entity);
    ASSERT_NE(shown, described.end());
    EXPECT_TRUE(shown->Overrides.empty()) << "the Inspector shows an override";

    ChangeOnDisk(*m_Library, file, crate, linkTo("root"));

    EXPECT_EQ(world.GetComponent<PrefabLinkProbe>(handle)->Target, nested);
    const std::string saved = SaveLowered(world, "MainSaved.scene");
    EXPECT_EQ(saved.find("prefablinkprobe"), std::string::npos) << saved;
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
// the nearest entity that stays, and the log says that it moved.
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
    world.AddComponentImmediate(sticker, Components::MakeName("Sticker"));
    hierarchy.Update(world, 0.0f);
    ASSERT_DOUBLE_EQ(world.GetComponent<Components::WorldTransform>(sticker)->GetPosition().X, 2.0);

    ChangeOnDisk(*m_Library, file, crate,
                 "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"lid\" parent=\"root\"]\nTransform.position = (0, 1, 0)\n");
    hierarchy.Update(world, 0.0f);

    ASSERT_FALSE(world.IsValid(handle)) << "the prefab lost the handle";
    EXPECT_EQ(CountLines("Crate.prefab no longer has the part \"lid.handle\", which \"Sticker\" was under in the instance "
                         "\"crate\". It is under \"crate.lid\" now, at the same place in the world."),
              1u)
        << Log();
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

// A deferred world's prefab gains an entity, and a module reload moves an entity field of that entity's component:
// the instance gets the entity with every authored value when the world resumes.
TEST_F(PrefabLibraryTests, ADeferredWorldGainsAnEntityWithItsValuesAfterAReloadMovesItsEntityField)
{
    const std::string name = "SwapGainedLinkProbe";
    const ECS::ComponentTypeId type = RegisterComponentOf("SwapGame", name, TargetAfterInt32Fields({"A", "B"}));
    const std::filesystem::path file = Write("Crate.prefab", kCratePrefab);
    const GUID crate = Register(file);
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    const ECS::EntityHandle lid = FindChild(world, root);
    m_Library->SetPropagationDeferred(world, true);
    ChangeOnDisk(*m_Library, file, crate,
                 std::string(kCratePrefab) + "[entity id=\"hinge\" parent=\"root\"]\nName.value = \"Hinge\"\n"
                                             "SwapGainedLinkProbe.A = 11\nSwapGainedLinkProbe.B = 22\n"
                                             "SwapGainedLinkProbe.Target = \"lid\"\n");
    ReloadModuleLayout(world, type, name, TargetBeforeInt32Fields({"A", "B"}));

    m_Library->SetPropagationDeferred(world, false);
    const ECS::EntityHandle hinge = FindChildNamed(world, root, "Hinge");
    ASSERT_TRUE(hinge.IsValid()) << Log();
    EXPECT_EQ(TargetOf(world, hinge, type, 0), lid);
    EXPECT_EQ(ModuleField(world, hinge, type, kFirstFieldAfterTarget), 11);
    EXPECT_EQ(ModuleField(world, hinge, type, kFirstFieldAfterTarget + 1), 22);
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

// The lists of an instance name entities of the same instance, so a save writes no line of them.
TEST_F(PrefabLibraryTests, APavingAndAJunctionOfAnInstanceNameItsOwnEntities)
{
    Register(Write("Plaza.prefab", "[prefab version=1]\n"
                                   "[entity id=\"root\"]\n"
                                   "SplinePaving.MemberCount = 1\n"
                                   "SplinePaving.Members0.Entity = \"lane\"\n"
                                   "[entity id=\"lane\" parent=\"root\"]\n"
                                   "SplineNetworkOverrides.Records0.Other = \"root\"\n"
                                   "SplineNetworkOverrides.Records0.Rule = AtGrade\n"));
    ECS::World world;
    const auto readResult = Load(world, "Town.scene",
                                 "[scene name=\"Town\" version=1]\n"
                                 "[resource id=\"plaza\" path=\"Plaza.prefab\"]\n"
                                 "[prefab id=\"north\" source=\"plaza\"]\n"
                                 "[prefab id=\"south\" source=\"plaza\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    for (const std::string instance : {"north", "south"})
    {
        SCOPED_TRACE(instance);
        const ECS::EntityHandle square = FindBySceneId(world, instance);
        const ECS::EntityHandle lane = FindBySceneId(world, instance + ".lane");
        const auto* paving = world.GetComponent<Components::SplinePaving>(square);
        const auto* junctions = world.GetComponent<Components::SplineNetworkOverrides>(lane);
        ASSERT_TRUE(paving && junctions) << Log();
        EXPECT_EQ(paving->Members[0].Entity, lane);
        EXPECT_EQ(junctions->Records[0].Other, square);
    }
    const std::string saved = SaveLowered(world, "TownSaved.scene");
    EXPECT_EQ(saved.find("members0"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("records0"), std::string::npos) << saved;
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
// The built-in material of a primitive has no registry record, so a read of it as text logs a missing asset.
TEST_F(PrefabLibraryTests, AGainedPrimitiveKeepsTheBuiltInMaterialAndLogsNoMissingAsset)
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
    EXPECT_EQ(CountLines("is missing. The scene keeps the reference"), 0u) << Log();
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

// A crate whose lid names Materials/Wood.material, which the project does not have. The two values are the identity that
// the project gives the path, and another one, as a tool can write it.
class PrefabWithAMissingAssetTests : public PrefabLibraryTests, public ::testing::WithParamInterface<bool>
{
  protected:
    void SetUp() override
    {
        PrefabLibraryTests::SetUp();
        if (HasFatalFailure())
            return;
        const std::filesystem::path root = EngineCore::GetInstance().GetResolvedAssetRoot();
        m_Wood = GetParam() ? Registry().GetOrCreateAssetGUID(root / "Materials" / "Wood.material")
                            : GUID("0f3f3a52-1111-4222-8333-944455556666");
        m_Paint = Register(Write("Materials/Paint.material", "{}"));
        m_File = Write("Crate.prefab", CrateWith(WoodLine()));
        m_Crate = Register(m_File);
    }

    static AssetRegistry& Registry() { return EngineCore::GetInstance().GetAssetManager().GetRegistry(); }

    static std::string CrateWith(const std::string& materialLine)
    {
        return "[prefab version=1]\n[entity id=\"root\"]\n[entity id=\"lid\" parent=\"root\"]\n" + materialLine;
    }

    static std::string MaterialLine(const std::string& path, const GUID& guid)
    {
        return "MeshRenderer.material = [path=\"" + path + "\" guid=\"" + guid.ToString() + "\"]\n";
    }

    std::string WoodLine() const { return MaterialLine("Materials/Wood.material", m_Wood); }

    // Writes the material `file` and reports it as the file watcher does. Returns its identity.
    GUID FileArrives(const std::string& file)
    {
        const GUID arrived[] = {Register(Write(file, "{}"))};
        m_Library->RebuildChanged(arrived);
        return arrived[0];
    }

    // A scene with one crate, whose section has the lines `overrides`.
    void LoadYard(ECS::World& world, const std::string& overrides = {}, const std::string& entities = {})
    {
        const auto readResult = Load(world, "Yard.scene", "[scene name=\"Yard\" version=1]\n"
                                                          "[resource id=\"p\" path=\"Crate.prefab\"]\n" +
                                                              entities + "[prefab id=\"crate\" source=\"p\"]\n" + overrides);
        ASSERT_TRUE(readResult) << readResult.Error->message;
    }

    static GUID MaterialOf(ECS::World& world, const std::string& id)
    {
        const auto* renderer = world.GetComponent<Components::MeshRenderer>(FindBySceneId(world, id));
        return renderer ? renderer->materialAssetGuid.ToGuid() : GUID::Null();
    }

    // The path that `world` knows for the missing material; empty when it knows none.
    std::string WoodPathIn(const ECS::World& world) const
    {
        const auto* store = world.TryGetUnresolvedComponents();
        const std::string* path = store ? store->FindUnresolvedReference(m_Wood.ToString()) : nullptr;
        return path ? *path : std::string();
    }

    // The number of material lines in a save of `world`.
    std::size_t SavedMaterialLines(ECS::World& world)
    {
        m_Saved = SaveLowered(world, "Saved.scene");
        return CountOccurrences(m_Saved, "meshrenderer.material");
    }

    GUID m_Wood;
    GUID m_Paint;
    std::filesystem::path m_File;
    GUID m_Crate;
    std::string m_Saved;
};

INSTANTIATE_TEST_SUITE_P(BothIdentities, PrefabWithAMissingAssetTests, ::testing::Bool(),
                         [](const ::testing::TestParamInfo<bool>& form)
                         { return std::string(form.param ? "OfThePath" : "OfAnotherPath"); });

// A save writes no override for a missing asset that only the prefab names, so a repair of the prefab reaches the
// instance. The world knows the path, so an instance that is unpacked keeps it.
TEST_P(PrefabWithAMissingAssetTests, ASaveWritesNoOverrideAndAnUnpackedInstanceKeepsThePath)
{
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(LoadYard(world));
    EXPECT_EQ(MaterialOf(world, "crate.lid"), m_Wood);
    EXPECT_EQ(WoodPathIn(world), "Materials/Wood.material");
    EXPECT_EQ(SavedMaterialLines(world), 0u) << m_Saved;

    std::string error;
    ASSERT_FALSE(Scene::UnpackPrefabInstance(world, FindBySceneId(world, "crate"), Scene::PrefabUnpackDepth::Outer, error)
                     .empty())
        << error;
    EXPECT_EQ(SavedMaterialLines(world), 1u) << m_Saved;
    EXPECT_NE(m_Saved.find(ToLowerAscii(WoodLine())), std::string::npos) << m_Saved;
}

// Each save, also an autosave, places the prefabs of the scene again to compare them with their instances.
TEST_P(PrefabWithAMissingAssetTests, ASaveDoesNotNameTheMissingAssetAgain)
{
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(LoadYard(world));
    const std::string line = "the asset 'Materials/Wood.material' (" + m_Wood.ToString() + ") is missing";
    ASSERT_EQ(CountLines(line), 1u) << Log();

    for (int save = 0; save < 2; ++save)
        EXPECT_EQ(SavedMaterialLines(world), 0u) << m_Saved;

    EXPECT_EQ(CountLines(line), 1u) << Log();
}

// The scene names the same missing asset by another path. That path is for the scene's own lines, and it makes no
// override on the instance. The lid has another override of its renderer, so a save compares its lines.
TEST_P(PrefabWithAMissingAssetTests, AnotherPathInTheSceneMakesNoOverride)
{
    const std::string own = MaterialLine("Yard/Wood.material", m_Wood);
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(
        LoadYard(world, "lid/MeshRenderer.receiveShadows = false\n", "[entity id=\"own\"]\n" + own));
    EXPECT_EQ(SavedMaterialLines(world), 1u) << m_Saved;
    EXPECT_NE(m_Saved.find(ToLowerAscii(own)), std::string::npos) << m_Saved;
    const std::vector<Scene::PrefabOverride> overrides =
        OverridesOf(world, FindBySceneId(world, "crate"), FindBySceneId(world, "crate.lid"));
    ASSERT_EQ(overrides.size(), 1u);
    EXPECT_EQ(overrides[0].Field, "receiveShadows");

    ChangeOnDisk(*m_Library, m_File, m_Crate, CrateWith(MaterialLine("Materials/Paint.material", m_Paint)));
    EXPECT_EQ(MaterialOf(world, "crate.lid"), m_Paint) << "the instance does not follow the repaired prefab";
    EXPECT_EQ(SavedMaterialLines(world), 1u) << m_Saved;
}

// A revert gives the instance the missing asset of the prefab with its identity, so no override is left. The scene's own
// lines keep their path of that asset.
TEST_P(PrefabWithAMissingAssetTests, ARevertLeavesNoOverride)
{
    ECS::World world;
    const std::string own = MaterialLine("Yard/Wood.material", m_Wood);
    ASSERT_NO_FATAL_FAILURE(LoadYard(world, "lid/" + MaterialLine("Materials/Paint.material", m_Paint),
                                     "[entity id=\"own\"]\n" + own));
    const ECS::EntityHandle root = FindBySceneId(world, "crate");
    const ECS::EntityHandle lid = FindBySceneId(world, "crate.lid");
    ASSERT_EQ(MaterialOf(world, "crate.lid"), m_Paint);
    const std::vector<Scene::PrefabOverride> overrides = OverridesOf(world, root, lid);
    ASSERT_EQ(overrides.size(), 1u);

    std::string error;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    ASSERT_TRUE(Scene::RevertPrefabOverride(world, lid, overrides[0], forgotten, error)) << error;
    EXPECT_EQ(MaterialOf(world, "crate.lid"), m_Wood);
    EXPECT_TRUE(OverridesOf(world, root, lid).empty());
    EXPECT_EQ(SavedMaterialLines(world), 1u) << m_Saved;
    EXPECT_NE(m_Saved.find(ToLowerAscii(own)), std::string::npos) << m_Saved;
}

// The prefab changes on disk while a scene is open: the prefab is read again and keeps the identity of the missing
// asset. The open scene and a scene that loads afterwards save no override, and both follow the repaired prefab.
TEST_P(PrefabWithAMissingAssetTests, AChangeOfThePrefabMakesNoOverride)
{
    ECS::World open;
    ASSERT_NO_FATAL_FAILURE(LoadYard(open));
    ChangeOnDisk(*m_Library, m_File, m_Crate, CrateWith(WoodLine() + "MeshRenderer.receiveShadows = false\n"));
    ECS::World later;
    ASSERT_NO_FATAL_FAILURE(LoadYard(later));
    for (ECS::World* world : {&open, &later})
    {
        EXPECT_EQ(MaterialOf(*world, "crate.lid"), m_Wood);
        EXPECT_EQ(SavedMaterialLines(*world), 0u) << m_Saved;
    }

    ChangeOnDisk(*m_Library, m_File, m_Crate, CrateWith(MaterialLine("Materials/Paint.material", m_Paint)));
    for (ECS::World* world : {&open, &later})
    {
        EXPECT_EQ(MaterialOf(*world, "crate.lid"), m_Paint) << "the instance does not follow the repaired prefab";
        EXPECT_EQ(SavedMaterialLines(*world), 0u) << m_Saved;
    }
}

// The prefab gains a missing asset while a scene is open. The open scene takes it with its path.
TEST_P(PrefabWithAMissingAssetTests, AnOpenSceneTakesTheMissingAssetThatThePrefabGains)
{
    std::ofstream(m_File, std::ios::binary | std::ios::trunc)
        << CrateWith(MaterialLine("Materials/Paint.material", m_Paint));
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(LoadYard(world));
    ChangeOnDisk(*m_Library, m_File, m_Crate, CrateWith(WoodLine()));
    EXPECT_EQ(MaterialOf(world, "crate.lid"), m_Wood);
    EXPECT_EQ(SavedMaterialLines(world), 0u) << m_Saved;
    EXPECT_EQ(WoodPathIn(world), "Materials/Wood.material");
    EXPECT_EQ(CountLines("(path '')"), 0u) << Log();
}

// The prefab loses the part while a scene is open. The log names the missing asset of the lost override with its path, so
// that somebody can set it again.
TEST_P(PrefabWithAMissingAssetTests, TheLogNamesTheMissingAssetOfALostOverrideWithItsPath)
{
    const std::string own = MaterialLine("Yard/Own.material", GUID("0f3f3a52-2222-4222-8333-944455556666"));
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(LoadYard(world, "lid/" + own));
    ChangeOnDisk(*m_Library, m_File, m_Crate, kRootOnlyPrefab);
    EXPECT_EQ(CountLines("'lid/" + own.substr(0u, own.size() - 1u) + "' names \"lid\""), 1u) << Log();
}

// The file of the missing material comes back, with an identity of its own when the prefab names another one. Each
// instance takes it without a change of the prefab: in an open scene, in a prefab around the crate, and in a scene that
// loads later. A save writes no override, and an instance with its own material keeps it.
TEST_P(PrefabWithAMissingAssetTests, AFileThatComesBackReachesEachInstance)
{
    Register(Write("Shelf.prefab", "[prefab version=1]\n[resource id=\"c\" path=\"Crate.prefab\"]\n"
                                   "[entity id=\"root\"]\n[prefab id=\"box\" source=\"c\" parent=\"root\"]\n"));
    const std::string instances = "[resource id=\"s\" path=\"Shelf.prefab\"]\n[prefab id=\"shelf\" source=\"s\"]\n"
                                  "[prefab id=\"own\" source=\"p\"]\nlid/" +
                                  MaterialLine("Materials/Paint.material", m_Paint);
    ECS::World open;
    ASSERT_NO_FATAL_FAILURE(LoadYard(open, {}, instances));
    ASSERT_EQ(MaterialOf(open, "crate.lid"), m_Wood);
    ASSERT_EQ(MaterialOf(open, "shelf.box.lid"), m_Wood);

    const GUID wood = FileArrives("Materials/Wood.material");
    EXPECT_EQ(wood == m_Wood, GetParam());
    ECS::World later;
    ASSERT_NO_FATAL_FAILURE(LoadYard(later, {}, instances));
    for (ECS::World* world : {&open, &later})
    {
        EXPECT_EQ(MaterialOf(*world, "crate.lid"), wood);
        EXPECT_EQ(MaterialOf(*world, "shelf.box.lid"), wood);
        EXPECT_EQ(MaterialOf(*world, "own.lid"), m_Paint);
        EXPECT_EQ(SavedMaterialLines(*world), 1u) << m_Saved;
    }
}

// The component of a sky holds the path of its image itself. The image takes the same way as a material.
TEST_P(PrefabWithAMissingAssetTests, AnOpenSceneTakesTheSkyImageThatArrives)
{
    const std::filesystem::path root = EngineCore::GetInstance().GetResolvedAssetRoot();
    const GUID day = GetParam() ? Registry().GetOrCreateAssetGUID(root / "Sky" / "Day.hdr")
                                : GUID("0f3f3a52-4444-4222-8333-944455556666");
    Register(Write("Sky.prefab", "[prefab version=1]\n[entity id=\"root\"]\nSkybox.HDRI = [path=\"Sky/Day.hdr\" guid=\"" +
                                     day.ToString() + "\"]\n"));
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(
        LoadYard(world, {}, "[resource id=\"s\" path=\"Sky.prefab\"]\n[prefab id=\"sky\" source=\"s\"]\n"));

    const GUID arrived = FileArrives("Sky/Day.hdr");
    EXPECT_EQ(arrived == day, GetParam());
    const auto* sky = world.GetComponent<Components::Skybox>(FindBySceneId(world, "sky"));
    ASSERT_NE(sky, nullptr);
    EXPECT_EQ(std::string(sky->GetHDRIAssetGuid()), arrived.ToString());
    EXPECT_EQ(CountOccurrences(SaveLowered(world, "Saved.scene"), "skybox.hdri ="), 0u);
}

// A tool writes a prefab whose line names a material by its path alone, and writes the material after it. Each instance
// takes the material when its file arrives, and a save writes no override.
TEST_P(PrefabWithAMissingAssetTests, ALineWithAPathAloneTakesTheFileThatArrives)
{
    Write("Crate.prefab", CrateWith("MeshRenderer.material = [path=\"Materials/Wood.material\"]\n"));
    ECS::World open;
    ASSERT_NO_FATAL_FAILURE(LoadYard(open));

    const GUID wood = FileArrives("Materials/Wood.material");
    ECS::World later;
    ASSERT_NO_FATAL_FAILURE(LoadYard(later));
    for (ECS::World* world : {&open, &later})
    {
        EXPECT_EQ(MaterialOf(*world, "crate.lid"), wood);
        EXPECT_EQ(SavedMaterialLines(*world), 0u) << m_Saved;
    }
}

// A prefab is built again when a file arrives that it misses, and for no other file. When it has the material, a change
// of the material does not build it again.
TEST_P(PrefabWithAMissingAssetTests, OnlyAFileThatThePrefabMissesBuildsItAgain)
{
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(LoadYard(world));
    const auto generation = [this]
    { return m_Library->FindByGuid(m_Crate)->Generation; };
    const std::uint64_t first = generation();
    FileArrives("Materials/Moss.material");
    EXPECT_EQ(generation(), first);
    FileArrives("Materials/Wood.material");
    EXPECT_EQ(generation(), first + 1);
    FileArrives("Materials/Wood.material");
    EXPECT_EQ(generation(), first + 1);
}

// A running game gives a file that is not listed the identity of its path. An asset that has no file keeps the identity
// that the scene names, so a game save keeps it too and an update that brings the asset repairs both.
TEST_P(PrefabWithAMissingAssetTests, ARunningGameKeepsTheIdentityOfAMissingAsset)
{
    const std::filesystem::path unlisted = Write("Materials/Moss.material", "{}");
    Scene::AssetManagerSceneResolver resolver(EngineCore::GetInstance().GetAssetManager(),
                                              EngineCore::GetInstance().GetResolvedAssetRoot(),
                                              Scene::AssetManagerSceneResolver::UnknownFile::AssignGuid);
    Scene::SceneReadOptions options{};
    options.AssetResolver = &resolver;
    options.AssetRootOverride = resolver.GetAssetRoot();
    const std::filesystem::path scene =
        Write("Yard.scene", "[scene name=\"Yard\" version=1]\n[resource id=\"p\" path=\"Crate.prefab\"]\n"
                            "[entity id=\"own\"]\n" +
                                WoodLine() + "[entity id=\"moss\"]\n" +
                                MaterialLine("Materials/Moss.material", GUID("0f3f3a52-2222-4222-8333-944455556666")) +
                                "[prefab id=\"crate\" source=\"p\"]\n");
    ECS::World world;
    const auto readResult = Scene::ReadSceneInto(world, scene, options);
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_EQ(MaterialOf(world, "own"), m_Wood);
    EXPECT_EQ(MaterialOf(world, "crate.lid"), m_Wood);
    EXPECT_EQ(MaterialOf(world, "moss"), Registry().GetOrCreateAssetGUID(unlisted));
}

// The editor places the crate, and the scene knows the path of its missing material. Somebody changes another field of
// the lid, so a save compares its lines, and the material is no override.
TEST_P(PrefabWithAMissingAssetTests, APlacedPrefabGivesThePathAndSavesNoOverride)
{
    ECS::World world;
    const ECS::EntityHandle root = Scene::PlacePrefab(world, m_Crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    EXPECT_EQ(WoodPathIn(world), "Materials/Wood.material");
    auto* renderer = world.GetComponentForWrite<Components::MeshRenderer>(FindChild(world, root));
    ASSERT_NE(renderer, nullptr);
    ASSERT_EQ(renderer->materialAssetGuid.ToGuid(), m_Wood);
    renderer->receiveShadows = false;
    EXPECT_EQ(SavedMaterialLines(world), 0u) << m_Saved;
    EXPECT_NE(m_Saved.find("lid/meshrenderer.receiveshadows = false"), std::string::npos) << m_Saved;
}

// A prefab that is made from an entity with a missing asset writes the path of that asset, and the entity that becomes
// its instance saves no override.
TEST_P(PrefabWithAMissingAssetTests, APrefabMadeFromAnEntityKeepsThePath)
{
    ECS::World world;
    ASSERT_NO_FATAL_FAILURE(LoadYard(world, {}, "[entity id=\"own\"]\n" + WoodLine()));
    const std::filesystem::path file = EngineCore::GetInstance().GetResolvedAssetRoot() / "Own.prefab";
    std::string error;
    ASSERT_FALSE(Scene::CreatePrefab(world, FindBySceneId(world, "own"), file, error).Prefab.IsNull()) << error;
    const std::string text = ReadText(file);
    EXPECT_NE(text.find(WoodLine()), std::string::npos) << text;
    EXPECT_EQ(SavedMaterialLines(world), 0u) << m_Saved;
}

// A game spawns the crate: the spawn takes no path, so it costs the same with each number of missing assets. A save of
// that world takes the path. It writes each part of a spawned prefab as an entity of the scene and no material override.
TEST_P(PrefabWithAMissingAssetTests, ASpawnTakesNoPathAndASaveOfItsWorldWritesThePath)
{
    ECS::World yard;
    ASSERT_NO_FATAL_FAILURE(LoadYard(yard));
    ECS::World world;
    ASSERT_TRUE(Scene::SpawnPrefab(world, m_Crate, Components::Transform{}, {}).IsValid()) << Log();
    EXPECT_EQ(world.TryGetUnresolvedComponents(), nullptr);

    EXPECT_EQ(SavedMaterialLines(world), 1u) << m_Saved;
    EXPECT_NE(m_Saved.find("\n" + ToLowerAscii(WoodLine())), std::string::npos) << m_Saved;
}

// A script spawns the crate into an open scene, and somebody unpacks it there.
TEST_P(PrefabWithAMissingAssetTests, AnUnpackOfASpawnedPrefabTakesThePath)
{
    ECS::World yard;
    ASSERT_NO_FATAL_FAILURE(LoadYard(yard));
    ECS::World world;
    const ECS::EntityHandle root = Scene::SpawnPrefab(world, m_Crate, Components::Transform{}, {});
    ASSERT_TRUE(root.IsValid()) << Log();
    std::string error;
    ASSERT_FALSE(Scene::UnpackPrefabInstance(world, root, Scene::PrefabUnpackDepth::Outer, error).empty()) << error;
    EXPECT_EQ(SavedMaterialLines(world), 1u) << m_Saved;
    EXPECT_NE(m_Saved.find("\n" + ToLowerAscii(WoodLine())), std::string::npos) << m_Saved;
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
    ASSERT_TRUE(WriteText(crateFile, std::string(kCrateTopPrefab), error)) << error;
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
    ASSERT_TRUE(WriteText(file, edits.at(0).Before, error)) << error;
    EXPECT_EQ(CountRecords(world, keeperScale), 0u) << "after the old text comes back";

    std::string scaled(kFramePrefab);
    scaled.replace(scaled.find("(1, 2, 1)"), 9, "(1, 3, 1)");
    ASSERT_TRUE(WriteText(file, scaled, error)) << error;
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

#if !defined(NDEBUG)
// A schema that writes an entity reference and keeps the default of LinesFollowComponentBytes (true): a wrong answer.
class WrongLinesFollowBytesSchema final : public Scene::ISceneComponentSchema
{
  public:
    std::string_view GetComponentName() const override { return "PrefabHandWrittenLinkProbe"; }
    ECS::ComponentTypeId GetOwnedComponentType() const override
    {
        return ECS::GetComponentTypeId<PrefabHandWrittenLinkProbe>();
    }

    void Serialize(const ECS::World& world, ECS::EntityHandle entity, const Scene::SceneWriteContext& ctx,
                   std::vector<std::string>& outLines) const override
    {
        if (const auto* probe = world.GetComponent<PrefabHandWrittenLinkProbe>(entity))
            outLines.push_back("PrefabHandWrittenLinkProbe.Target = " +
                               Scene::FormatEntityReferenceForSave(ctx, probe->Target));
    }

    bool ApplyProperty(ECS::World& world, ECS::EntityHandle entity, const Scene::SceneReadContext& ctx,
                       std::string_view property, std::string_view value, std::string* outError) const override
    {
        if (!EqualsIgnoreCase(property, "Target"))
            return Scene::ReportUnknownField(ctx, GetComponentName(), property, outError);
        PrefabHandWrittenLinkProbe probe;
        if (!Scene::TryResolveEntityReference(ctx, value, probe.Target))
            return false;
        world.AddComponentImmediate(entity, probe);
        return true;
    }
};

// The wrong schema, registered as a game module's for one test.
class WrongLinesFollowBytesSchemaRegistration
{
  public:
    WrongLinesFollowBytesSchemaRegistration()
    {
        ECS::SetActiveRegistrationModule(kModule, 1);
        Scene::SceneSchemaRegistry::Register(std::make_unique<WrongLinesFollowBytesSchema>());
        ECS::ClearActiveRegistrationModule();
    }
    ~WrongLinesFollowBytesSchemaRegistration() { Scene::SceneSchemaRegistry::PurgeModuleSchemas(kModule, 1); }
    WrongLinesFollowBytesSchemaRegistration(const WrongLinesFollowBytesSchemaRegistration&) = delete;
    WrongLinesFollowBytesSchemaRegistration& operator=(const WrongLinesFollowBytesSchemaRegistration&) = delete;

  private:
    static constexpr std::string_view kModule = "PrefabWrongSchemaTests";
};

// A schema that says that its lines follow its bytes and writes an entity reference asserts in a prefab save that
// stores its template lines, and the message states the fix.
TEST_F(PrefabLibraryTests, ASchemaThatWritesAnEntityReferenceAndSaysItsLinesFollowItsBytesAssertsInAPrefabSave)
{
    GTEST_FLAG_SET(death_test_style, "threadsafe");
    const WrongLinesFollowBytesSchemaRegistration registration;
    Register(Write("Gate.prefab", std::string(kGatePrefab) + "PrefabHandWrittenLinkProbe.Target = \"door\"\n"));
    ECS::World world;
    const auto readResult = Load(world, "Gate.scene",
                                 "[scene name=\"Gate\" version=1]\n"
                                 "[resource id=\"gate\" path=\"Gate.prefab\"]\n"
                                 "[prefab id=\"g0\" source=\"gate\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    // The instance's field is empty and the prefab's names the door, so the bytes differ and the save writes lines.
    auto* probe = world.GetComponentForWrite<PrefabHandWrittenLinkProbe>(FindBySceneId(world, "g0.lever"));
    ASSERT_NE(probe, nullptr) << Log();
    probe->Target = ECS::EntityHandle{};
    EXPECT_DEATH(
        {
            SuppressCrtDialogsInDeathTestChild();
            SaveLowered(world, "GateSaved.scene");
        },
        "return false from LinesFollowComponentBytes");
}
#endif

// A scene with one instance "guard" of Guard.prefab. `lines` are its override lines.
std::string GuardScene(std::string_view lines)
{
    return "[scene name=\"Guard\" version=1]\n[resource id=\"guard\" path=\"Guard.prefab\"]\n"
           "[prefab id=\"guard\" source=\"guard\"]\n" + std::string(lines);
}

// The lines of `saved`, a scene of SaveLowered, that name the component `probe` or add or remove one.
std::vector<std::string> ComponentLines(const std::string& saved, std::string_view probe)
{
    std::vector<std::string> lines;
    for (const std::string_view line : Split(saved, '\n'))
        if (!line.empty() && (line.front() == '+' || line.front() == '-' || line.find(probe) != std::string_view::npos))
            lines.emplace_back(line);
    return lines;
}

using Lines = std::vector<std::string>;

// A second component with the short name comes after the prefab was written. The instance has the full name, and the
// file of the prefab the short one: they are one component, in a save and in the load of it.
TEST_F(PrefabLibraryTests, AnInstanceKeepsTheOtherFieldsOfAPrefabWhoseShortNameIsNotClear)
{
    const TestUtils::ScopedGameModule game;
    const ECS::ActiveRegistrationModuleScope module("ScopedGameModule", 1);
    const ECS::Test::RelayoutComponent combat("PrefabCombat::PrefabFieldsProbe", {{"Value"}, {"Speed"}});
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                   "PrefabFieldsProbe.Value = 3\nPrefabFieldsProbe.Speed = 4\n"));
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene("PrefabFieldsProbe.Value = 5\n"))) << Log();

    (void)game.AddComponent("PrefabVehicles::PrefabFieldsProbe");
    const Lines expected{"prefabcombat::prefabfieldsprobe.value = 5"};
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "prefabfieldsprobe"), expected) << saved;

    ECS::World reloaded;
    ASSERT_TRUE(Reload(reloaded, EngineCore::GetInstance().GetResolvedAssetRoot() / "GuardSaved.scene")) << Log();
    EXPECT_EQ(combat.Get(reloaded, FindBySceneId(reloaded, "guard")), (std::vector<float>{5.0f, 4.0f})) << Log();
    const std::string again = SaveLowered(reloaded, "GuardAgain.scene");
    EXPECT_EQ(ComponentLines(again, "prefabfieldsprobe"), expected) << again;
}

// The other way: the files have the full names, and the second component goes away.
TEST_F(PrefabLibraryTests, AnInstanceFollowsItsPrefabWhenTheSecondComponentOfItsNameGoesAway)
{
    const TestUtils::ScopedGameModule game;
    const ECS::ActiveRegistrationModuleScope module("ScopedGameModule", 1);
    const ECS::Test::RelayoutComponent combat("PrefabCombat::PrefabLeftProbe", {{"Value"}, {"Speed"}});
    std::optional<TestUtils::ScopedGameModule> vehicles(std::in_place, "PrefabVehiclesGame");
    (void)vehicles->AddComponent("PrefabVehicles::PrefabLeftProbe");
    const std::filesystem::path file = Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                             "PrefabCombat::PrefabLeftProbe.Value = 3\n"
                                                             "PrefabCombat::PrefabLeftProbe.Speed = 4\n");
    const GUID guard = Register(file);
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene("PrefabCombat::PrefabLeftProbe.Value = 5\n"))) << Log();

    vehicles.reset();
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "prefableftprobe"), Lines{"prefableftprobe.value = 5"}) << saved;
    ChangeOnDisk(*m_Library, file, guard, "[prefab version=1]\n[entity id=\"root\"]\n"
                                          "PrefabCombat::PrefabLeftProbe.Value = 3\n"
                                          "PrefabCombat::PrefabLeftProbe.Speed = 9\n");
    EXPECT_EQ(combat.Get(world, FindBySceneId(world, "guard")), (std::vector<float>{5.0f, 9.0f})) << Log();
}

// A tool writes the prefab with the short name that two components have.
TEST_F(PrefabLibraryTests, AnOpenInstanceKeepsItsComponentWhenItsPrefabIsWrittenWithANameThatIsNotClear)
{
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent combat = game.AddComponent("PrefabCombat::PrefabOpenProbe");
    const std::filesystem::path file =
        Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\nPrefabOpenProbe.Value = 3\n");
    const GUID guard = Register(file);
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene({}))) << Log();

    (void)game.AddComponent("PrefabVehicles::PrefabOpenProbe");
    ChangeOnDisk(*m_Library, file, guard, "[prefab version=1]\n[entity id=\"root\"]\nPrefabOpenProbe.Value = 7\n");
    EXPECT_EQ(combat.Get(world, FindBySceneId(world, "guard")), std::vector<float>{7.0f}) << Log();
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "prefabopenprobe"), Lines{}) << saved;
}

// A name that is not clear is kept on the instance too: no component gets it, and no save says that the instance
// removes it. The file then gets the full name, and the instance has the component.
TEST_F(PrefabLibraryTests, AnOpenInstanceFollowsTheKeptLinesOfItsPrefabUntilTheFileNamesTheComponent)
{
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent combat = game.AddComponent("PrefabCombat::PrefabGainedProbe");
    (void)game.AddComponent("PrefabVehicles::PrefabGainedProbe");
    const std::string head = "[prefab version=1]\n[entity id=\"root\"]\n";
    const std::filesystem::path file = Write("Guard.prefab", head);
    const GUID guard = Register(file);
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene({}))) << Log();

    for (const std::string_view value : {"3", "7"})
    {
        ChangeOnDisk(*m_Library, file, guard, head + "PrefabGainedProbe.Value = " + std::string(value) + "\n");
        const std::string saved = SaveLowered(world, "GuardSaved.scene");
        EXPECT_EQ(ComponentLines(saved, "prefabgainedprobe"), Lines{}) << saved;
    }
    EXPECT_TRUE(combat.Get(world, FindBySceneId(world, "guard")).empty());

    // A save can come before the editor reads the changed prefab.
    Write("Guard.prefab", head + "PrefabCombat::PrefabGainedProbe.Value = 7\n");
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "prefabgainedprobe"), Lines{}) << saved;
    ChangeOnDisk(*m_Library, file, guard, head + "PrefabCombat::PrefabGainedProbe.Value = 8\n");
    EXPECT_EQ(combat.Get(world, FindBySceneId(world, "guard")), std::vector<float>{8.0f}) << Log();
    const std::string named = SaveLowered(world, "GuardNamed.scene");
    EXPECT_EQ(ComponentLines(named, "prefabgainedprobe"), Lines{}) << named;
}

// The second component is added to an instance. The prefab was read when its short name was clear, so the save knows
// which component of the instance the prefab has.
TEST_F(PrefabLibraryTests, AnInstanceThatGetsTheSecondComponentOfANameAddsOnlyThatOne)
{
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent combat = game.AddComponent("PrefabCombat::PrefabSecondProbe");
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\nPrefabSecondProbe.Value = 3\n"));
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene({}))) << Log();
    const ECS::Test::RelayoutComponent vehicles = game.AddComponent("PrefabVehicles::PrefabSecondProbe");
    ASSERT_TRUE(vehicles.Set(world, FindBySceneId(world, "guard"), {4.0f}));

    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "prefabsecondprobe"),
              (Lines{"+prefabvehicles::prefabsecondprobe", "prefabvehicles::prefabsecondprobe.value = 4"}))
        << saved;

    // Now the instance has only the other component. The prefab still has the first one, so the instance removes it.
    ASSERT_TRUE(world.RemoveComponentByTypeIdImmediate(FindBySceneId(world, "guard"), combat.Id()));
    const std::string removed = SaveLowered(world, "GuardRemoved.scene");
    Lines lines = ComponentLines(removed, "prefabsecondprobe");
    std::ranges::sort(lines);
    EXPECT_EQ(lines, (Lines{"+prefabvehicles::prefabsecondprobe", "-prefabcombat::prefabsecondprobe",
                            "prefabvehicles::prefabsecondprobe.value = 4"}))
        << removed;
}

// A line with "+" adds a component, so it does not say which component a name of the prefab means.
TEST_F(PrefabLibraryTests, AComponentThatAnInstanceAddsTakesNoValueOfAPrefabWhoseNameIsNotClear)
{
    const TestUtils::ScopedGameModule game;
    const ECS::ActiveRegistrationModuleScope module("ScopedGameModule", 1);
    const ECS::Test::RelayoutComponent combat("PrefabCombat::PrefabAddedProbe", {{"Value"}, {"Speed"}});
    const ECS::Test::RelayoutComponent magic = game.AddComponent("PrefabMagic::PrefabAddedProbe");
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\nPrefabAddedProbe.Value = 3\n"));
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene("+PrefabCombat::PrefabAddedProbe\n"
                                                      "PrefabCombat::PrefabAddedProbe.Speed = 5\n")))
        << Log();
    const std::vector<float> values{0.0f, 5.0f};
    EXPECT_EQ(combat.Get(world, FindBySceneId(world, "guard")), values) << Log();
    EXPECT_FALSE(world.HasComponent(FindBySceneId(world, "guard"), magic.Id()));

    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_NE(saved.find("\n+prefabcombat::prefabaddedprobe\n"), std::string::npos) << saved;
    EXPECT_EQ(saved.find("\n-"), std::string::npos) << saved;
    ECS::World reloaded;
    ASSERT_TRUE(Reload(reloaded, EngineCore::GetInstance().GetResolvedAssetRoot() / "GuardSaved.scene")) << Log();
    EXPECT_EQ(combat.Get(reloaded, FindBySceneId(reloaded, "guard")), values) << Log();
}

// The kept name can mean each of the two components of the instance, so it is not one of them, and it is not removed.
TEST_F(PrefabLibraryTests, AnInstanceWithBothComponentsOfANameThatIsNotClearRemovesNone)
{
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent combat = game.AddComponent("PrefabCombat::PrefabBothProbe");
    const std::string text = "[prefab version=1]\n[entity id=\"root\"]\nPrefabBothProbe.Value = 3\n";
    const std::filesystem::path file = Write("Guard.prefab", text);
    const GUID guard = Register(file);
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene({}))) << Log();
    const ECS::Test::RelayoutComponent vehicles = game.AddComponent("PrefabVehicles::PrefabBothProbe");
    ChangeOnDisk(*m_Library, file, guard, text);
    ASSERT_TRUE(vehicles.Set(world, FindBySceneId(world, "guard"), {4.0f}));

    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    Lines lines = ComponentLines(saved, "prefabbothprobe");
    std::ranges::sort(lines);
    EXPECT_EQ(lines, (Lines{"+prefabcombat::prefabbothprobe", "+prefabvehicles::prefabbothprobe",
                            "prefabcombat::prefabbothprobe.value = 3", "prefabvehicles::prefabbothprobe.value = 4"}))
        << saved;
    ECS::World reloaded;
    ASSERT_TRUE(Reload(reloaded, EngineCore::GetInstance().GetResolvedAssetRoot() / "GuardSaved.scene")) << Log();
    EXPECT_EQ(combat.Get(reloaded, FindBySceneId(reloaded, "guard")), std::vector<float>{3.0f}) << Log();
    EXPECT_EQ(vehicles.Get(reloaded, FindBySceneId(reloaded, "guard")), std::vector<float>{4.0f}) << Log();
}

// The scene overrides the target of the lever with an object of a subscene. The village has no bridge, so the link to
// it is kept and the field is empty. A new target in the prefab reaches only the instances without an override, one of
// them in a subscene that is switched off.
TEST_F(PrefabLibraryTests, AChangedPrefabLeavesTheOverrideThatNamesAnObjectOfASubscene)
{
    const auto prefab = [](std::string_view target)
    {
        return "[prefab version=1]\n[entity id=\"root\"]\nPrefabLinkProbe.Target = \"" + std::string(target) +
               "\"\n[entity id=\"door\" parent=\"root\"]\n[entity id=\"bell\" parent=\"root\"]\n";
    };
    const std::filesystem::path file = Write("Lever.prefab", prefab("door"));
    const GUID lever = Register(file);
    Write("Village.scene", "[scene name=\"Village\" version=1]\n[entity id=\"gate\"]\n");
    Write("Mine.scene", "[scene name=\"Mine\" version=1]\n[resource id=\"lever\" path=\"Lever.prefab\"]\n"
                        "[prefab id=\"lever\" source=\"lever\"]\n");
    ECS::World world;
    const auto readResult = Load(world, "Town.scene",
                                 "[scene name=\"Town\" version=1]\n"
                                 "[resource id=\"lever\" path=\"Lever.prefab\"]\n"
                                 "[resource id=\"village\" path=\"Village.scene\"]\n"
                                 "[resource id=\"mine\" path=\"Mine.scene\"]\n"
                                 "[subscene id=\"mine\" source=\"mine\"]\nenabled = false\n"
                                 "[prefab id=\"lost\" source=\"lever\"]\nPrefabLinkProbe.Target = \"village.bridge\"\n"
                                 "[prefab id=\"found\" source=\"lever\"]\nPrefabLinkProbe.Target = \"village.gate\"\n"
                                 "[prefab id=\"plain\" source=\"lever\"]\n"
                                 "[subscene id=\"village\" source=\"village\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;

    ChangeOnDisk(*m_Library, file, lever, prefab("bell"));
    EXPECT_EQ(LinkedSceneId(world, FindBySceneId(world, "plain")), "plain.bell") << Log();
    EXPECT_EQ(LinkedSceneId(world, FindBySceneId(world, "mine.lever")), "mine.lever.bell") << Log();
    EXPECT_EQ(LinkedSceneId(world, FindBySceneId(world, "found")), "village.gate") << Log();
    const std::string saved = SaveLowered(world, "TownSaved.scene");
    Lines lines = ComponentLines(saved, "prefablinkprobe");
    std::ranges::sort(lines);
    EXPECT_EQ(lines,
              (Lines{"prefablinkprobe.target = \"village.bridge\"", "prefablinkprobe.target = \"village.gate\""}))
        << saved;
}

// Version control brings an older Village.scene without the gate, and later the newer one again. The scene is saved
// between them. The links are lines of an object, of an instance and of a part of that instance.
TEST_F(PrefabLibraryTests, ALinkToAnObjectThatIsGoneFindsItWhenItComesBack)
{
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\nPrefabLinkProbe\n"
                                   "[entity id=\"dog\" parent=\"root\"]\nPrefabLinkProbe\n"));
    Write("Village.scene", "[scene name=\"Village\" version=1]\n[entity id=\"wall\"]\n");
    ECS::World without;
    const auto readResult = Load(without, "Town.scene",
                                 "[scene name=\"Town\" version=1]\n"
                                 "[resource id=\"guard\" path=\"Guard.prefab\"]\n"
                                 "[resource id=\"village\" path=\"Village.scene\"]\n"
                                 "[entity id=\"lever\"]\nPrefabLinkProbe.Target = \"village.gate\"\n"
                                 "[prefab id=\"guard\" source=\"guard\"]\nPrefabLinkProbe.Target = \"village.gate\"\n"
                                 "dog/PrefabLinkProbe.Target = \"village.gate\"\n"
                                 "[subscene id=\"village\" source=\"village\"]\n");
    ASSERT_TRUE(readResult) << readResult.Error->message;
    ASSERT_EQ(readResult.Degradation.skips.size(), 3u) << Log();
    for (const Scene::SceneDegradation::Skip& skip : readResult.Degradation.skips)
    {
        EXPECT_NE(skip.message.find("The subscene 'village' had no object with the id 'village.gate'"),
                  std::string::npos)
            << skip.message;
    }
    EXPECT_EQ(readResult.Degradation.DroppedCount(), 0u);
    const std::string saved = SaveLowered(without, "TownSaved.scene");

    Write("Village.scene", "[scene name=\"Village\" version=1]\n[entity id=\"gate\"]\n");
    ECS::World with;
    const auto reopened = Reload(with, EngineCore::GetInstance().GetResolvedAssetRoot() / "TownSaved.scene");
    ASSERT_TRUE(reopened) << reopened.Error->message;
    EXPECT_TRUE(reopened.Degradation.skips.empty()) << saved;
    for (const char* owner : {"lever", "guard", "guard.dog"})
        EXPECT_EQ(LinkedSceneId(with, FindBySceneId(with, owner)), "village.gate") << owner << "\n" << saved;
}

// The subscene has no gate, and the prefab of an instance with a link to it changes before the module of the component
// loads. The link stays. An apply does not write the id of an object of the subscene into the prefab.
TEST_F(PrefabLibraryTests, AKeptLinkOfAnInstanceToAnAbsentObjectOfASubsceneStaysWhenItsPrefabChanges)
{
    const std::string head = "[prefab version=1]\n[entity id=\"root\"]\nLateInstanceLinkProbe.Speed = ";
    const std::filesystem::path file = Write("Guard.prefab", head + "1\n");
    const GUID guard = Register(file);
    Write("Village.scene", "[scene name=\"Village\" version=1]\n[entity id=\"wall\"]\n");
    ECS::World world;
    ASSERT_TRUE(Load(world, "Town.scene",
                     GuardScene("LateInstanceLinkProbe.Target = \"village.gate\"\n"
                                "PrefabTownLinkProbe.Target = \"village.gate\"\n") +
                         "[resource id=\"village\" path=\"Village.scene\"]\n"
                         "[subscene id=\"village\" source=\"village\"]\n"))
        << Log();
    const ECS::EntityHandle root = FindBySceneId(world, "guard");
    const Scene::PrefabOverrideTarget added{root, {Scene::PrefabOverrideKind::AddedComponent, "PrefabTownLinkProbe", {}}};
    std::vector<Scene::PrefabFileEdit> edits;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    std::string error;
    EXPECT_FALSE(Scene::ApplyPrefabOverrides(world, {&added, 1}, edits, forgotten, error));
    EXPECT_NE(error.find("the scene only keeps the text of this component"), std::string::npos) << error;

    ChangeOnDisk(*m_Library, file, guard, head + "2\n");
    RegisterLateProbe<LateInstanceLinkProbe>("LateInstanceLinkProbe");
    Scene::ResolveKeptComponents(world);
    const auto* link = world.GetComponent<LateInstanceLinkProbe>(root);
    ASSERT_NE(link, nullptr) << Log();
    EXPECT_EQ(link->Speed, 2);
    EXPECT_FALSE(link->Target.IsValid()) << Log();
    const std::string saved = SaveLowered(world, "TownSaved.scene");
    EXPECT_EQ(CountOccurrences(saved, "lateinstancelinkprobe.target = \"village.gate\"\n"), 1u) << saved;
}

// No loaded module has the component, so the prefab has the lines of its file and no others. The revert of a line that
// only the instance has takes it out.
TEST_F(PrefabLibraryTests, ARevertTakesOutALineThatOnlyTheInstanceKeeps)
{
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\nPrefabUnreadProbe.Value = 3\n"));
    for (const char* line : {"PrefabUnreadProbe.enabled = false\n", "PrefabUnreadProbe.Speed = 5\n"})
    {
        SCOPED_TRACE(line);
        ECS::World world;
        ASSERT_TRUE(Load(world, "Guard.scene", GuardScene(line))) << Log();
        ECS::EntityHandle root;
        world.Query<ECS::Read<Components::PrefabInstance>>().Each(
            [&root](ECS::EntityHandle entity, const Components::PrefabInstance&) { root = entity; });
        ASSERT_TRUE(root.IsValid());
        const std::vector<Scene::PrefabOverride> overrides = OverridesOf(world, root, root);
        ASSERT_EQ(overrides.size(), 1u);
        std::string error;
        std::vector<Scene::PrefabOverrideTarget> forgotten;
        EXPECT_TRUE(Scene::RevertPrefabOverride(world, root, overrides[0], forgotten, error)) << error;
        EXPECT_TRUE(OverridesOf(world, root, root).empty());
        const std::string saved = SaveLowered(world, "GuardSaved.scene");
        EXPECT_EQ(ComponentLines(saved, "prefabunreadprobe"), Lines{}) << saved;
    }
}

// The bloom has a field of its own for the switch, so its line is a line as any other.
TEST_F(PrefabLibraryTests, AnEffectThatTheInstanceSwitchesOnHasOneLineForIt)
{
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\nBloomEffect.enabled = false\n"));
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene("BloomEffect.enabled = true\n"))) << Log();
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "bloomeffect"), Lines{"bloomeffect.enabled = true"}) << saved;
}

// `lid` is a part of the prefab in the lines of the prefab, and an entity of the scene in the lines of the scene. So
// the instance keeps two components of one name, and they are one component in a save.
TEST_F(PrefabLibraryTests, AnOverrideOfAKeptComponentThatThePrefabSwitchesOffLeavesItOff)
{
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                   "PrefabOffKeptProbe.enabled = false\nPrefabOffKeptProbe.Own = \"lid\"\n"
                                   "[entity id=\"lid\" parent=\"root\"]\n"));
    for (const char* line : {"PrefabOffKeptProbe.Speed = 5\n", "PrefabOffKeptProbe.Other = \"lid\"\n"})
    {
        SCOPED_TRACE(line);
        ECS::World world;
        ASSERT_TRUE(Load(world, "Guard.scene", GuardScene(line) + "[entity id=\"lid\"]\n")) << Log();
        const std::string saved = SaveLowered(world, "GuardSaved.scene");
        EXPECT_EQ(ComponentLines(saved, "prefaboffkeptprobe"), Lines{ToLowerAscii(TrimWhitespaceView(line))}) << saved;
    }
}

// The scene names the switch alone, of a component of the engine and of one of a game. The values are the ones of the
// prefab, and the next save writes no other line.
TEST_F(PrefabLibraryTests, AnInstanceThatSwitchesAComponentOffKeepsTheValuesOfThePrefab)
{
    const TestUtils::ScopedGameModule game;
    (void)game.AddComponent("SwitchedOffProbe");
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                   "ReflectionProbe.Intensity = 3\nSwitchedOffProbe.Value = 3\n"));
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene",
                     GuardScene("ReflectionProbe.enabled = false\nSwitchedOffProbe.enabled = false\n")))
        << Log();
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "reflectionprobe"), Lines{"reflectionprobe.enabled = false"}) << saved;
    EXPECT_EQ(ComponentLines(saved, "switchedoffprobe"), Lines{"switchedoffprobe.enabled = false"}) << saved;
}

// A line with the name alone has no switch in it. It gives the defaults also to a component that the prefab has.
TEST_F(PrefabLibraryTests, AnInstanceThatAddsAComponentOfThePrefabWithoutAValueGetsItsDefaults)
{
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\nReflectionProbe.Intensity = 3\n"));
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene("+ReflectionProbe\n"))) << Log();
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "reflectionprobe"), Lines{"reflectionprobe.intensity = 1"}) << saved;
}

// The prefab file switches a component off in an open scene. A value that the person set in it stays.
TEST_F(PrefabLibraryTests, AChangedPrefabThatSwitchesAComponentOffLeavesTheValueOfTheInstance)
{
    const std::string prefab = "[prefab version=1]\n[entity id=\"root\"]\nReflectionProbe.Intensity = 3\n";
    const std::filesystem::path file = Write("Guard.prefab", prefab);
    const GUID guard = Register(file);
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene("ReflectionProbe.Intensity = 5\n"))) << Log();
    ChangeOnDisk(*m_Library, file, guard, prefab + "ReflectionProbe.enabled = false\n");
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "reflectionprobe"), Lines{"reflectionprobe.intensity = 5"}) << saved;
}

// The same two components when the prefab changes a value that the scene overrides: the override stays. One name is of
// two components of the game, and one is of no loaded module.
TEST_F(PrefabLibraryTests, AChangedPrefabLeavesTheOverrideOfAKeptComponent)
{
    const TestUtils::ScopedGameModule game;
    (void)game.AddComponent("PrefabCombat::PrefabChangedProbe");
    (void)game.AddComponent("PrefabVehicles::PrefabChangedProbe");
    for (const std::string probe : {"PrefabChangedProbe", "PrefabAbsentProbe"})
    {
        SCOPED_TRACE(probe);
        const auto prefab = [&probe](std::string_view value)
        {
            return "[prefab version=1]\n[entity id=\"root\"]\n" + probe + ".Value = " + std::string(value) + "\n" +
                   probe + ".Own = \"lid\"\n[entity id=\"lid\" parent=\"root\"]\n";
        };
        const std::string fileName = probe == "PrefabAbsentProbe" ? "Away.prefab" : "Guard.prefab";
        const std::filesystem::path file = Write(fileName, prefab("3"));
        const GUID guard = Register(file);
        ECS::World world;
        ASSERT_TRUE(Load(world, "Guard.scene",
                         "[scene name=\"Guard\" version=1]\n[resource id=\"guard\" path=\"" + fileName + "\"]\n"
                         "[prefab id=\"guard\" source=\"guard\"]\n" + probe + ".Value = 5\n" + probe +
                         ".Other = \"lid\"\n[entity id=\"lid\"]\n"))
            << Log();

        ChangeOnDisk(*m_Library, file, guard, prefab("7"));
        const std::string saved = SaveLowered(world, "GuardSaved.scene");
        const std::string name = ToLowerAscii(probe);
        EXPECT_EQ(ComponentLines(saved, name), (Lines{name + ".value = 5", name + ".other = \"lid\""})) << saved;
    }
}

// The entity that the kept line of `property` on `entity` names; invalid when it names none. The last line counts.
ECS::EntityHandle NamedByKeptLine(const ECS::World& world, ECS::EntityHandle entity, std::string_view property)
{
    ECS::EntityHandle named;
    for (const ECS::PreservedComponent& kept : world.TryGetUnresolvedComponents()->Map().at(entity))
        for (const auto& [name, value] : kept.Props)
            if (EqualsIgnoreCase(name, property))
            {
                named = {};
                for (const auto& [id, target] : kept.NamedEntities)
                    if (value == '"' + id + '"')
                        named = target;
            }
    return named;
}

// `lid` is a part of the prefab and an entity of the scene. A line that comes from the prefab to an open instance names
// the part, also when an override of the same component names the entity of the scene.
TEST_F(PrefabLibraryTests, AKeptLineThatAnOpenInstanceTakesFromItsPrefabNamesItsOwnPart)
{
    const TestUtils::ScopedGameModule game;
    (void)game.AddComponent("PrefabCombat::PrefabPartProbe");
    (void)game.AddComponent("PrefabVehicles::PrefabPartProbe");
    const auto prefab = [](std::string_view line)
    {
        return "[prefab version=1]\n[entity id=\"root\"]\nPrefabPartProbe.Value = 3\n" + std::string(line) +
               "[entity id=\"lid\" parent=\"root\"]\n";
    };
    const std::filesystem::path file = Write("Guard.prefab", prefab({}));
    const GUID guard = Register(file);
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene",
                     GuardScene("PrefabPartProbe.Other = \"lid\"\n") + "[entity id=\"lid\"]\n[entity id=\"gate\"]\n"))
        << Log();
    const ECS::EntityHandle root = FindBySceneId(world, "guard");
    const ECS::EntityHandle part = FindBySceneId(world, "guard.lid");
    const ECS::EntityHandle lid = FindBySceneId(world, "lid");
    ASSERT_TRUE(part.IsValid());
    ASSERT_NE(part, lid);

    ChangeOnDisk(*m_Library, file, guard, prefab("PrefabPartProbe.Own = \"lid\"\n"));
    EXPECT_EQ(NamedByKeptLine(world, root, "Own"), part) << Log();
    EXPECT_EQ(NamedByKeptLine(world, root, "Other"), lid) << Log();

    // An override of the field, and its Revert.
    world.GetUnresolvedComponents().Add(
        root, {"PrefabPartProbe", {{"Own", "\"gate\""}}, {{"gate", FindBySceneId(world, "gate")}}});
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    std::string error;
    const Scene::PrefabOverride changed{Scene::PrefabOverrideKind::Field, "PrefabPartProbe", "Own"};
    ASSERT_TRUE(Scene::RevertPrefabOverride(world, root, changed, forgotten, error)) << error;
    EXPECT_EQ(NamedByKeptLine(world, root, "Own"), part) << Log();
    EXPECT_EQ(NamedByKeptLine(world, root, "Other"), lid) << Log();
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "prefabpartprobe"), Lines{"prefabpartprobe.other = \"lid\""}) << saved;
}

// An Apply writes the text of a component that the scene only keeps. A field is refused. An added component is refused
// when a line has an id of the scene: in the prefab file, the id is of nothing (`gate`) or of another entity (`lid`).
// Then the file and the override stay as they are.
TEST_F(PrefabLibraryTests, AnApplyOfAKeptLineWithAnIdOfTheSceneIsRefused)
{
    const std::filesystem::path file =
        Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\nPrefabOutsideProbe.Own = \"lid\"\n"
                              "[entity id=\"lid\" parent=\"root\"]\n");
    Register(file);
    const std::string before = ReadText(file);
    for (const char* line : {"PrefabOutsideProbe.Other = \"gate\"", "PrefabOutsideProbe.Other = \"lid\"",
                             "PrefabAddedOutsideProbe.Other = \"gate\"", "PrefabAddedOutsideProbe.Other = \"lid\"",
                             "PrefabAddedOutsideProbe.Others = [\"root\", $gate]"})
    {
        SCOPED_TRACE(line);
        ECS::World world;
        ASSERT_TRUE(Load(world, "Guard.scene",
                         GuardScene(line) + "\n[entity id=\"lid\"]\n[entity id=\"gate\"]\n"))
            << Log();
        const ECS::EntityHandle root = FindBySceneId(world, "guard");
        const std::vector<Scene::PrefabOverride> overrides = OverridesOf(world, root, root);
        ASSERT_EQ(overrides.size(), 1u);
        const Scene::PrefabOverrideTarget target{root, overrides[0]};
        const ECS::UnresolvedComponentStore::Table kept = world.GetUnresolvedComponents().Map();
        std::vector<Scene::PrefabFileEdit> edits;
        std::vector<Scene::PrefabOverrideTarget> forgotten;
        std::string error;
        EXPECT_FALSE(Scene::ApplyPrefabOverrides(world, {&target, 1}, edits, forgotten, error));
        EXPECT_NE(error.find("the scene only keeps the text of this component"), std::string::npos) << error;
        EXPECT_EQ(ReadText(file), before);
        EXPECT_TRUE(world.GetUnresolvedComponents().Map() == kept);
    }
}

// The same for a loaded component that could not read the line: a field of the prefab, and an added component.
TEST_F(PrefabLibraryTests, AnApplyOfAnUnreadLineWithAnIdOfTheSceneIsRefused)
{
    const std::filesystem::path file =
        Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\nPrefabArrayProbe.Gains = [1, 2, 3]\n"
                              "[entity id=\"lamp\" parent=\"root\"]\n");
    Register(file);
    const std::string before = ReadText(file);
    const std::string line = "PrefabArrayProbe.Gains = $gate";
    for (const auto& [address, id] : {std::pair("", "guard"), std::pair("lamp/", "guard.lamp")})
    {
        SCOPED_TRACE(id);
        ECS::World world;
        ASSERT_TRUE(Load(world, "Guard.scene", GuardScene(address + line) + "\n[entity id=\"gate\"]\n")) << Log();
        const ECS::EntityHandle entity = FindBySceneId(world, id);
        const std::vector<Scene::PrefabOverride> overrides =
            OverridesOf(world, FindBySceneId(world, "guard"), entity);
        ASSERT_EQ(overrides.size(), 1u);
        const Scene::PrefabOverrideTarget target{entity, overrides[0]};
        std::vector<Scene::PrefabFileEdit> edits;
        std::vector<Scene::PrefabOverrideTarget> forgotten;
        std::string error;
        EXPECT_FALSE(Scene::ApplyPrefabOverrides(world, {&target, 1}, edits, forgotten, error));
        EXPECT_NE(error.find("the line '" + line + "' has an id that only the scene file knows"), std::string::npos)
            << error;
        EXPECT_EQ(ReadText(file), before);
    }
}

// The prefab has a basis, and the instance a rotation that it could not read. An apply of the scale writes both lines
// of the instance's form.
TEST_F(PrefabLibraryTests, AnApplyOfAFormWithAnIdOfTheSceneIsRefused)
{
    const std::filesystem::path file = Write("Guard.prefab", kShearedFramePrefab);
    Register(file);
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene",
                     GuardScene("beam/Transform.rotation = $gate\nbeam/Transform.scale = (1, 2, 1)\n") +
                         "[entity id=\"gate\"]\n"))
        << Log();
    const ECS::EntityHandle beam = FindBySceneId(world, "guard.beam");
    const Scene::PrefabOverrideTarget target{beam,
                                             TransformOverride(world, FindBySceneId(world, "guard"), beam, "scale")};
    std::vector<Scene::PrefabFileEdit> edits;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    std::string error;
    EXPECT_FALSE(Scene::ApplyPrefabOverrides(world, {&target, 1}, edits, forgotten, error));
    EXPECT_NE(error.find("the line 'Transform.rotation = $gate' has an id that only the scene file knows"),
              std::string::npos)
        << error;
    EXPECT_EQ(ReadText(file), kShearedFramePrefab);
}

// `#guard` is a [resource] of the scene. Another file can have no such id, or another asset for it, so the kept lines
// name the asset: in a new prefab, in an instance of it, and when the module of the component loads after the scene.
TEST_F(PrefabLibraryTests, AKeptResourceIdNamesItsAssetInEachFile)
{
    const GUID soldier = Register(Write("Soldier.prefab", kSoldierPrefab));
    const std::string reference = "[path=\"Soldier.prefab\" guid=\"" + soldier.ToString() + "\"]";
    ECS::World world;
    ASSERT_TRUE(Load(world, "Post.scene",
                     "[scene name=\"Post\" version=1]\n[resource id=\"guard\" path=\"Soldier.prefab\"]\n"
                     "[entity id=\"post\"]\nName.value = \"Post\"\nLatePostProbe.Guard = #guard\n"
                     "PrefabNowhereProbe.Others = [ #guard , \"#guard\"]\n"))
        << Log();
    const std::filesystem::path file = EngineCore::GetInstance().GetResolvedAssetRoot() / "Post.prefab";
    std::string error;
    ASSERT_FALSE(Scene::CreatePrefab(world, FindBySceneId(world, "post"), file, error).Prefab.IsNull()) << error;
    const std::string text = ReadText(file);
    for (const std::string& line :
         {"LatePostProbe.Guard = " + reference, "PrefabNowhereProbe.Others = [ " + reference + ", \"#guard\"]"})
        EXPECT_NE(text.find(line + "\n"), std::string::npos) << line << "\n" << text;

    ECS::World other;
    ASSERT_TRUE(Load(other, "Other.scene",
                     "[scene name=\"Other\" version=1]\n[resource id=\"guard\" path=\"Post.prefab\"]\n"
                     "[prefab id=\"post\" source=\"guard\"]\n"))
        << Log();
    const std::string saved = SaveLowered(other, "OtherSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "probe"), Lines{}) << saved;

    RegisterLateProbe<LatePostProbe>("LatePostProbe");
    for (ECS::World* opened : {&world, &other})
    {
        (void)Scene::ResolveKeptComponents(*opened);
        const auto* post = opened->GetComponent<LatePostProbe>(FindBySceneId(*opened, "post"));
        ASSERT_NE(post, nullptr) << Log();
        EXPECT_EQ(post->Guard.Guid, soldier);
    }
}

// The same for a line that waits for a field of a loaded component, in a save to another file.
TEST_F(PrefabLibraryTests, ALineThatWaitsForItsFieldNamesItsAssetInEachFile)
{
    const GUID soldier = Register(Write("Soldier.prefab", kSoldierPrefab));
    (void)RegisterModuleComponent("SwapSpareProbe", {"Count"});
    ECS::World world;
    ASSERT_TRUE(Load(world, "Spare.scene",
                     "[scene name=\"Spare\" version=1]\n[resource id=\"guard\" path=\"Soldier.prefab\"]\n"
                     "[entity id=\"post\"]\nSwapSpareProbe.Count = 3\nSwapSpareProbe.Spare = [#guard]\n"))
        << Log();
    const std::string saved = SaveLowered(world, "SpareSaved.scene");
    const std::string line = "SwapSpareProbe.Spare = [[path=\"Soldier.prefab\" guid=\"" + soldier.ToString() + "\"]]";
    EXPECT_EQ(ComponentLines(saved, "swapspareprobe.spare"), Lines{ToLowerAscii(line)}) << saved;
}

// A save writes the id of a prefab instance and the id of an included file as they are: the file has both.
TEST_F(PrefabLibraryTests, AnIdOfAnInstanceOrOfAnIncludedFileIsSavedAsWritten)
{
    Register(Write("Soldier.prefab", kSoldierPrefab));
    Write("Parts.scene", "[scene name=\"Parts\" version=1]\n[embed id=\"skin\" type=\"Material\"]\n"
                         "albedo = (1, 0, 0)\n");
    ECS::World world;
    ASSERT_TRUE(Load(world, "Main.scene",
                     "[scene name=\"Main\" version=1]\n[include path=\"Parts.scene\"]\n"
                     "[resource id=\"soldier\" path=\"Soldier.prefab\"]\n[entity id=\"post\"]\nName.value = \"Post\"\n"
                     "PrefabNowhereProbe.Skin = #skin\nPrefabNowhereProbe.Target = $guard\n"
                     "[prefab id=\"guard\" source=\"soldier\"]\n"))
        << Log();
    const std::string saved = SaveLowered(world, "Main.scene");
    EXPECT_EQ(ComponentLines(saved, "prefabnowhereprobe"),
              (Lines{"prefabnowhereprobe.skin = #skin", "prefabnowhereprobe.target = $guard"}))
        << saved;
}

// The id of an [embed] stays: a load makes the asset of an embed only for a line that has the id. A new prefab does not
// have the embed.
TEST_F(PrefabLibraryTests, AKeptEmbedIdStaysInItsFile)
{
    ECS::World world;
    ASSERT_TRUE(Load(world, "Skin.scene",
                     "[scene name=\"Skin\" version=1]\n[embed id=\"mat\" type=\"Material\"]\nalbedo = (1, 0, 0)\n"
                     "[entity id=\"post\"]\nName.value = \"Post\"\nPrefabNowhereProbe.Skin = #mat\n"))
        << Log();
    const std::string saved = SaveLowered(world, "Skin.scene");
    EXPECT_EQ(ComponentLines(saved, "prefabnowhereprobe"), Lines{"prefabnowhereprobe.skin = #mat"}) << saved;

    const std::filesystem::path file = EngineCore::GetInstance().GetResolvedAssetRoot() / "Post.prefab";
    std::string error;
    ASSERT_FALSE(Scene::CreatePrefab(world, FindBySceneId(world, "post"), file, error).Prefab.IsNull()) << error;
    EXPECT_EQ(ComponentLines(ReadText(file), "PrefabNowhereProbe"), Lines{"PrefabNowhereProbe.Skin = \"#mat\""});
}

// A kept component that an instance adds with a [resource] of the scene goes into the prefab file with its asset.
TEST_F(PrefabLibraryTests, AnApplyOfAKeptLineWithAResourceWritesItsAsset)
{
    const std::filesystem::path file = Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\n");
    const GUID guard = Register(file);
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene("PrefabNowhereProbe.Other = #guard\n"))) << Log();
    const ECS::EntityHandle root = FindBySceneId(world, "guard");
    const std::vector<Scene::PrefabOverride> overrides = OverridesOf(world, root, root);
    ASSERT_EQ(overrides.size(), 1u);
    const Scene::PrefabOverrideTarget target{root, overrides[0]};
    std::vector<Scene::PrefabFileEdit> edits;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    std::string error;
    ASSERT_TRUE(Scene::ApplyPrefabOverrides(world, {&target, 1}, edits, forgotten, error)) << error;
    EXPECT_EQ(ComponentLines(ReadText(file), "PrefabNowhereProbe"),
              Lines{"PrefabNowhereProbe.Other = [path=\"Guard.prefab\" guid=\"" + guard.ToString() + "\"]"});
}

// No loaded module has the component, and it has no lines. An apply writes its name into the prefab file.
TEST_F(PrefabLibraryTests, AnApplyOfAComponentWithoutLinesWritesItsName)
{
    const std::filesystem::path file = Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\n");
    Register(file);
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene("+PrefabNewTag\n"))) << Log();
    const ECS::EntityHandle root = FindBySceneId(world, "guard");
    const std::vector<Scene::PrefabOverride> overrides = OverridesOf(world, root, root);
    ASSERT_EQ(overrides.size(), 1u);
    const Scene::PrefabOverrideTarget target{root, overrides[0]};
    std::vector<Scene::PrefabFileEdit> edits;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    std::string error;
    ASSERT_TRUE(Scene::ApplyPrefabOverrides(world, {&target, 1}, edits, forgotten, error)) << error;
    EXPECT_EQ(ComponentLines(ReadText(file), "PrefabNewTag"), Lines{"PrefabNewTag"});
    EXPECT_TRUE(OverridesOf(world, root, root).empty());
}

// What `entity` keeps, by "component.field" in lower case: the value, and the scene id of the entity that it names. The
// last line of a field counts. A component without lines has an entry of its own.
std::map<std::string, std::string> KeptByField(const ECS::World& world, ECS::EntityHandle entity)
{
    std::map<std::string, std::string> fields;
    const ECS::UnresolvedComponentStore* store = world.TryGetUnresolvedComponents();
    const auto kept = store ? store->Map().find(entity) : ECS::UnresolvedComponentStore::Table::const_iterator();
    if (!store || kept == store->Map().end())
        return fields;
    for (const ECS::PreservedComponent& component : kept->second)
    {
        fields[ToLowerAscii(component.Name)];
        for (const auto& [field, value] : component.Props)
        {
            const auto named = std::ranges::find_if(component.NamedEntities, [&value](const auto& entry)
                                                    { return value == '"' + entry.first + '"'; });
            const auto* tag = named == component.NamedEntities.end()
                                  ? nullptr
                                  : world.GetComponent<Components::SceneEntityTag>(named->second);
            fields[ToLowerAscii(component.Name + "." + field)] =
                value + " names " + (tag ? std::string(tag->View()) : "nothing");
        }
    }
    return fields;
}

// The rule of the lines that an open instance keeps: whatever the prefab file was before, they are the lines that a
// load of the same scene gives now. One name is of two components of the game, and one is of no loaded module. `lid` is
// a part of the prefab in some versions, and an entity of the scene. The part also keeps lines of its own. The scene has
// an entity `village.gate` in a subscene, and the prefab has only its id.
TEST_F(PrefabLibraryTests, AnOpenInstanceKeepsTheLinesThatALoadOfItsSceneGives)
{
    const TestUtils::ScopedGameModule game;
    (void)game.AddComponent("PrefabCombat::PrefabRuleProbe");
    (void)game.AddComponent("PrefabVehicles::PrefabRuleProbe");
    const std::vector<std::string> sceneLines{"",
                                              "$.Value = 5\n",
                                              "$.Value = 3\n",
                                              "$.Own = \"lid\"\n",
                                              "$.Value = 5\n$.Extra = \"gate\"\n",
                                              "$.Own = \"village.gate\"\n$.Value = 5\n"};
    const std::string lid = "[entity id=\"lid\" parent=\"root\"]\n$.Up = \"root\"\n";
    const std::vector<std::string> versions{"$.Value = 3\n$.Own = \"lid\"\n" + lid,
                                            "$.Value = 7\n$.Own = \"lid\"\n" + lid,
                                            "$\n",
                                            "",
                                            "$\n" + lid,
                                            "$.Own = \"lid\"\n",
                                            "$.Own = \"lid\"\n" + lid,
                                            lid,
                                            "$.Value = 3\n$.Extra = 1\n",
                                            "$.Own = \"village.gate\"\n",
                                            "$.Value = 3\n$.Extra = \"village.gate\"\n" + lid};
    Write("Village.scene", "[scene name=\"Village\" version=1]\n[entity id=\"gate\"]\n");
    for (const std::string probe : {"PrefabRuleProbe", "PrefabRuleAwayProbe"})
    {
        SCOPED_TRACE(probe);
        const auto prefab = [&probe](const std::string& lines)
        { return "[prefab version=1]\n[entity id=\"root\"]\n" + ReplaceAll(lines, "$", probe); };
        const std::string fileName = probe == "PrefabRuleProbe" ? "Guard.prefab" : "Away.prefab";
        const std::filesystem::path file = Write(fileName, prefab(versions[0]));
        const GUID guard = Register(file);
        std::string scene = "[scene name=\"Rule\" version=1]\n[resource id=\"guard\" path=\"" + fileName + "\"]\n"
                            "[resource id=\"village\" path=\"Village.scene\"]\n";
        for (std::size_t index = 0; index < sceneLines.size(); ++index)
            scene += "[prefab id=\"guard" + std::to_string(index) + "\" source=\"guard\"]\n" +
                     ReplaceAll(sceneLines[index], "$", probe);
        scene += "[entity id=\"lid\"]\n[entity id=\"gate\"]\n[subscene id=\"village\" source=\"village\"]\n";
        // What the roots and the parts of the instances keep, and the lines of a save.
        const auto describe = [this, &probe, &sceneLines](ECS::World& world)
        {
            Lines lines = ComponentLines(SaveLowered(world, "RuleSaved.scene"), ToLowerAscii(probe));
            for (std::size_t index = 0; index < sceneLines.size(); ++index)
            {
                const std::string root = "guard" + std::to_string(index);
                for (const std::string& id : {root, root + ".lid"})
                    for (const auto& [field, value] : KeptByField(world, FindBySceneId(world, id)))
                        lines.push_back(id + " keeps " + field + ": " + value);
            }
            std::ranges::sort(lines);
            return lines;
        };
        std::map<std::string, Lines> loaded; // by the version of the prefab
        for (const std::string& version : versions)
        {
            ChangeOnDisk(*m_Library, file, guard, prefab(version));
            ECS::World world;
            ASSERT_TRUE(Load(world, "Rule.scene", scene)) << Log();
            loaded[version] = describe(world);
        }
        // Without the link, both sides of the comparison below say that the field names nothing.
        EXPECT_EQ(std::ranges::count(loaded[versions.back()], "guard5 keeps " + ToLowerAscii(probe) +
                                                                  ".own: \"village.gate\" names village.gate"),
                  1);

        ECS::World open;
        ASSERT_TRUE(Load(open, "Rule.scene", scene)) << Log();
        for (const std::string& before : versions)
            for (const std::string& after : versions)
            {
                SCOPED_TRACE("before:\n" + before + "after:\n" + after);
                ChangeOnDisk(*m_Library, file, guard, prefab(before));
                ChangeOnDisk(*m_Library, file, guard, prefab(after));
                ASSERT_EQ(describe(open), loaded[after]) << Log();
            }
    }
}

// An edit in the Inspector makes no record. The prefab gets the same value and then another one: the edit stays, as it
// does for a component that is loaded, until a Revert.
TEST_F(PrefabLibraryTests, AnEditOfAKeptLineStaysWhenThePrefabHasTheSameValueForATime)
{
    const std::string head = "[prefab version=1]\n[entity id=\"root\"]\nPrefabTypedProbe.Value = ";
    const std::filesystem::path file = Write("Guard.prefab", head + "3\n");
    const GUID guard = Register(file);
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene({}))) << Log();
    const ECS::EntityHandle root = FindBySceneId(world, "guard");
    ECS::UnresolvedComponentStore& store = world.GetUnresolvedComponents();

    // The prefab changes another field, and then the first value is typed again: no override is left.
    ASSERT_TRUE(store.SetPropText(root, "PrefabTypedProbe", "Value", "5"));
    ChangeOnDisk(*m_Library, file, guard, head + "3\nPrefabTypedProbe.Speed = 1\n");
    ASSERT_TRUE(store.SetPropText(root, "PrefabTypedProbe", "Value", "3"));
    EXPECT_TRUE(OverridesOf(world, root, root).empty());

    ASSERT_TRUE(store.SetPropText(root, "PrefabTypedProbe", "Value", "5"));
    ChangeOnDisk(*m_Library, file, guard, head + "5\n");
    ChangeOnDisk(*m_Library, file, guard, head + "7\n");
    EXPECT_EQ(KeptByField(world, root)["prefabtypedprobe.value"], "5 names nothing") << Log();
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "prefabtypedprobe"), Lines{"prefabtypedprobe.value = 5"}) << saved;

    const std::vector<Scene::PrefabOverride> overrides = OverridesOf(world, root, root);
    ASSERT_EQ(overrides.size(), 1u);
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    std::string error;
    ASSERT_TRUE(Scene::RevertPrefabOverride(world, root, overrides[0], forgotten, error)) << error;
    EXPECT_EQ(KeptByField(world, root)["prefabtypedprobe.value"], "7 names nothing") << Log();
    EXPECT_TRUE(OverridesOf(world, root, root).empty());
}

// The entity also has a component whose module is not loaded any more. The prefab loses another component that no
// module has, with the same short name, and has it again: the instance follows. It gets no lines of the first
// component, whose values stay when the module comes back.
TEST_F(PrefabLibraryTests, AnInstanceWithAComponentOfAnUnloadedModuleKeepsTheLinesOfItsPrefab)
{
    const std::string head = "[prefab version=1]\n[entity id=\"root\"]\nPrefabUnloaded::PrefabPurgedProbe.Value = ";
    const std::filesystem::path file = Write("Guard.prefab", head + "3\nPrefabOther::PrefabPurgedProbe.Value = 1\n");
    const GUID guard = Register(file);
    ECS::World world;
    {
        const TestUtils::ScopedGameModule game("PrefabUnloadedModule");
        const ECS::Test::RelayoutComponent purged = game.AddComponent("PrefabUnloaded::PrefabPurgedProbe");
        ASSERT_TRUE(Load(world, "Guard.scene", GuardScene({}))) << Log();
        ASSERT_EQ(purged.Get(world, FindBySceneId(world, "guard")), std::vector<float>{3.0f}) << Log();
    }
    const ECS::EntityHandle root = FindBySceneId(world, "guard");

    ChangeOnDisk(*m_Library, file, guard, head + "9\n");
    EXPECT_TRUE(KeptByField(world, root).empty()) << Log();
    ChangeOnDisk(*m_Library, file, guard, head + "9\nPrefabOther::PrefabPurgedProbe.Value = 2\n");
    const std::map<std::string, std::string> kept{{"prefabother::prefabpurgedprobe", ""},
                                                  {"prefabother::prefabpurgedprobe.value", "2 names nothing"}};
    EXPECT_EQ(KeptByField(world, root), kept) << Log();

    const TestUtils::ScopedGameModule game("PrefabUnloadedModule");
    const ECS::Test::RelayoutComponent purged = game.AddComponent("PrefabUnloaded::PrefabPurgedProbe");
    (void)Scene::ResolveKeptComponents(world);
    EXPECT_EQ(purged.Get(world, root), std::vector<float>{3.0f}) << Log();
    EXPECT_EQ(KeptByField(world, root), kept) << Log();
}

// The name of the component is not clear, and it has no lines.
TEST_F(PrefabLibraryTests, ARevertBringsAKeptComponentWithoutLinesBack)
{
    const TestUtils::ScopedGameModule game;
    (void)game.AddComponent("PrefabCombat::PrefabRemovedTag");
    (void)game.AddComponent("PrefabVehicles::PrefabRemovedTag");
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\nPrefabRemovedTag\n"));
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene("-PrefabRemovedTag\n"))) << Log();
    const ECS::EntityHandle root = FindBySceneId(world, "guard");
    const std::vector<Scene::PrefabOverride> overrides = OverridesOf(world, root, root);
    ASSERT_EQ(overrides.size(), 1u);
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    std::string error;
    ASSERT_TRUE(Scene::RevertPrefabOverride(world, root, overrides[0], forgotten, error)) << error;
    EXPECT_NE(world.GetUnresolvedComponents().FindComponent(root, "PrefabRemovedTag"), nullptr);
    EXPECT_TRUE(OverridesOf(world, root, root).empty());
}

// No loaded module has the component. The prefab file changes it, loses it and has it again, as after a change of the
// branch and back. An open instance follows, and one with an override keeps the override, also when the prefab has the
// same value for a time.
TEST_F(PrefabLibraryTests, AnOpenInstanceFollowsAPrefabWhileTheModuleOfAComponentIsNotLoaded)
{
    const auto prefab = [](std::string_view lines)
    { return "[prefab version=1]\n[entity id=\"root\"]\n" + std::string(lines); };
    const std::filesystem::path file =
        Write("Guard.prefab", prefab("PrefabAwayProbe.Value = 3\nPrefabAwayProbe.Speed = 1\n"));
    const GUID guard = Register(file);
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene",
                     GuardScene("[prefab id=\"changes\" source=\"guard\"]\nPrefabAwayProbe.Value = 5\n"
                                "[prefab id=\"equals\" source=\"guard\"]\nPrefabAwayProbe.Value = 7\n")))
        << Log();
    const auto lineOfGuard = [&world](std::string_view property)
    {
        const auto& kept = world.TryGetUnresolvedComponents()->Map();
        const auto entry = kept.find(FindBySceneId(world, "guard"));
        std::string value;
        if (entry != kept.end())
            for (const ECS::PreservedComponent& component : entry->second)
                for (const auto& [name, text] : component.Props)
                    if (name == property)
                        value = text;
        return value;
    };
    const Lines overrides{"prefabawayprobe.value = 5", "prefabawayprobe.value = 7"};

    ChangeOnDisk(*m_Library, file, guard, prefab("PrefabAwayProbe.Value = 7\nPrefabAwayProbe.Speed = 1\n"));
    EXPECT_EQ(lineOfGuard("Value"), "7");
    const std::string followed = SaveLowered(world, "GuardFollowed.scene");
    EXPECT_EQ(ComponentLines(followed, "prefabawayprobe"), overrides) << followed;

    ChangeOnDisk(*m_Library, file, guard, prefab({}));
    EXPECT_EQ(lineOfGuard("Value"), "");
    ChangeOnDisk(*m_Library, file, guard, prefab("PrefabAwayProbe.Value = 9\nPrefabAwayProbe.Speed = 1\n"));
    EXPECT_EQ(lineOfGuard("Value"), "9");
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "prefabawayprobe"), overrides) << saved;
}

// The full name in an instance also removes a component that the prefab has under its short name.
TEST_F(PrefabLibraryTests, ARemovalWithTheFullNameTakesTheKeptLinesOfThePrefabAway)
{
    const TestUtils::ScopedGameModule game;
    (void)game.AddComponent("PrefabCombat::PrefabTakenProbe");
    (void)game.AddComponent("PrefabVehicles::PrefabTakenProbe");
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\nPrefabTakenProbe.Value = 3\n"));
    ECS::World world;
    const auto readResult = Load(world, "Guard.scene", GuardScene("-PrefabCombat::PrefabTakenProbe\n"));
    ASSERT_TRUE(readResult) << readResult.Error->message;
    EXPECT_TRUE(readResult.Degradation.skips.empty()) << Log();
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "prefabtakenprobe"), Lines{"-prefabtakenprobe"}) << saved;
}

// Apply writes the override into the lines that the file of the prefab has, and gives them the full name.
TEST_F(PrefabLibraryTests, AnApplyToAPrefabWithTheShortNameLeavesOneComponentInTheFile)
{
    const TestUtils::ScopedGameModule game;
    const ECS::ActiveRegistrationModuleScope module("ScopedGameModule", 1);
    const ECS::Test::RelayoutComponent combat("PrefabCombat::PrefabWrittenProbe", {{"Value"}, {"Speed"}});
    const std::filesystem::path file = Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                                             "PrefabWrittenProbe.Value = 3\n"
                                                             "PrefabWrittenProbe.Speed = 4\n");
    Register(file);
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene("PrefabWrittenProbe.Value = 5\n"))) << Log();
    (void)game.AddComponent("PrefabVehicles::PrefabWrittenProbe");

    const ECS::EntityHandle root = FindBySceneId(world, "guard");
    const std::vector<Scene::PrefabOverride> overrides = OverridesOf(world, root, root);
    ASSERT_EQ(overrides.size(), 1u);
    EXPECT_EQ(overrides[0].Kind, Scene::PrefabOverrideKind::Field);
    const Scene::PrefabOverrideTarget target{root, overrides[0]};
    std::vector<Scene::PrefabFileEdit> edits;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    std::string error;
    ASSERT_TRUE(Scene::ApplyPrefabOverrides(world, {&target, 1}, edits, forgotten, error)) << error;
    EXPECT_EQ(ComponentLines(ReadText(file), "Probe"), (Lines{"PrefabCombat::PrefabWrittenProbe.Value = 5",
                                                              "PrefabCombat::PrefabWrittenProbe.Speed = 4"}));
    EXPECT_TRUE(OverridesOf(world, root, root).empty());
    EXPECT_EQ(combat.Get(world, root), (std::vector<float>{5.0f, 4.0f}));
}

// An older version of the prefab comes back while the scene is open. Its one name can mean both components of the
// instance, so the instance keeps them, and no save says that it removes one.
TEST_F(PrefabLibraryTests, AnOpenInstanceKeepsBothComponentsWhenItsPrefabNamesThemWithOneName)
{
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent combat = game.AddComponent("PrefabCombat::PrefabOlderProbe");
    const ECS::Test::RelayoutComponent vehicles = game.AddComponent("PrefabVehicles::PrefabOlderProbe");
    const std::string head = "[prefab version=1]\n[entity id=\"root\"]\n";
    const std::string both = "PrefabCombat::PrefabOlderProbe.Value = 3\nPrefabVehicles::PrefabOlderProbe.Value = 4\n";
    const std::filesystem::path file = Write("Guard.prefab", head + both);
    const GUID guard = Register(file);
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene({}))) << Log();
    const ECS::EntityHandle root = FindBySceneId(world, "guard");

    ChangeOnDisk(*m_Library, file, guard, head + "PrefabOlderProbe.Value = 9\n");
    EXPECT_EQ(combat.Get(world, root), std::vector<float>{3.0f}) << Log();
    EXPECT_EQ(vehicles.Get(world, root), std::vector<float>{4.0f}) << Log();
    EXPECT_EQ(CountLines("Prefab Guard.prefab: 'PrefabOlderProbe' does not say which component it is"), 1u) << Log();
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(saved.find("\n-"), std::string::npos) << saved;
    ECS::World reloaded;
    ASSERT_TRUE(Reload(reloaded, EngineCore::GetInstance().GetResolvedAssetRoot() / "GuardSaved.scene")) << Log();
    EXPECT_EQ(combat.Get(reloaded, FindBySceneId(reloaded, "guard")), std::vector<float>{3.0f}) << saved;
    EXPECT_EQ(vehicles.Get(reloaded, FindBySceneId(reloaded, "guard")), std::vector<float>{4.0f}) << saved;

    // The full names come back: the instance has no line of the old name any more.
    ChangeOnDisk(*m_Library, file, guard, head + both);
    EXPECT_EQ(combat.Get(world, root), std::vector<float>{3.0f}) << Log();
    const std::string named = SaveLowered(world, "GuardNamed.scene");
    EXPECT_EQ(ComponentLines(named, "prefabolderprobe"), Lines{}) << named;
}

// The file has the lines of an old name and a component with its full name. An Apply to that component changes only its
// own lines: the others can be those of the second component. Each other instance gets and loses that component, as a
// load gives it: the one that changes the old lines, the one that removes them, the one with the second component.
TEST_F(PrefabLibraryTests, AnApplyLeavesTheLinesOfANameThatIsNotClearBesideItsComponent)
{
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent combat = game.AddComponent("PrefabCombat::PrefabJoinedProbe");
    const ECS::Test::RelayoutComponent vehicles = game.AddComponent("PrefabVehicles::PrefabJoinedProbe");
    const std::filesystem::path file =
        Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                              "PrefabJoinedProbe.Value = 3\nPrefabJoinedProbe.Fuel = 4\n");
    Register(file);
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene",
                     GuardScene("[prefab id=\"changes\" source=\"guard\"]\nPrefabJoinedProbe.Value = 7\n"
                                "[prefab id=\"removes\" source=\"guard\"]\n-PrefabJoinedProbe\n"
                                "[prefab id=\"vehicle\" source=\"guard\"]\n"
                                "PrefabVehicles::PrefabJoinedProbe.Value = 8\n")))
        << Log();
    const ECS::EntityHandle root = FindBySceneId(world, "guard");
    const Lines overrides{"prefabjoinedprobe.value = 7", "-prefabjoinedprobe",
                          "prefabvehicles::prefabjoinedprobe.value = 8"};
    const auto expectOthers = [&](const std::vector<float>& value)
    {
        const std::string saved = SaveLowered(world, "GuardSaved.scene");
        EXPECT_EQ(ComponentLines(saved, "probe"), overrides) << saved;
        ECS::World loaded;
        ASSERT_TRUE(Reload(loaded, EngineCore::GetInstance().GetResolvedAssetRoot() / "GuardSaved.scene")) << Log();
        for (ECS::World* scene : {&world, &loaded})
        {
            SCOPED_TRACE(scene == &world ? "the open scene" : "a load of the saved scene");
            for (const char* other : {"changes", "removes", "vehicle"})
                EXPECT_EQ(combat.Get(*scene, FindBySceneId(*scene, other)), value) << other << "\n" << Log();
            EXPECT_EQ(vehicles.Get(*scene, FindBySceneId(*scene, "vehicle")), std::vector<float>{8.0f});
        }
    };
    expectOthers({});

    const auto apply = [&](Scene::PrefabOverrideKind kind, std::string field)
    {
        const Scene::PrefabOverrideTarget target{root, {kind, "PrefabCombat::PrefabJoinedProbe", std::move(field)}};
        std::vector<Scene::PrefabFileEdit> edits;
        std::vector<Scene::PrefabOverrideTarget> forgotten;
        std::string error;
        EXPECT_TRUE(Scene::ApplyPrefabOverrides(world, {&target, 1}, edits, forgotten, error)) << error;
        return ComponentLines(ReadText(file), "Probe");
    };
    const Lines old{"PrefabJoinedProbe.Value = 3", "PrefabJoinedProbe.Fuel = 4"};
    ASSERT_TRUE(combat.Set(world, root, {5.0f}));
    EXPECT_EQ(apply(Scene::PrefabOverrideKind::AddedComponent, {}),
              (Lines{old[0], old[1], "PrefabCombat::PrefabJoinedProbe.Value = 5"}));
    expectOthers({5.0f});
    ASSERT_TRUE(combat.Set(world, root, {9.0f}));
    EXPECT_EQ(apply(Scene::PrefabOverrideKind::Field, "Value"),
              (Lines{old[0], old[1], "PrefabCombat::PrefabJoinedProbe.Value = 9"}));
    expectOthers({9.0f});
    ASSERT_TRUE(world.RemoveComponentByTypeIdImmediate(root, combat.Id()));
    EXPECT_EQ(apply(Scene::PrefabOverrideKind::RemovedComponent, {}), old);
    expectOthers({});
}

// The same file after the second component left the game: the name is clear, and a load does not read the old lines. An
// Apply takes them away, so none of their values comes back in another instance.
TEST_F(PrefabLibraryTests, AnApplyTakesTheOldLinesAwayWhenTheirNameIsClearAgain)
{
    const TestUtils::ScopedGameModule game;
    const ECS::ActiveRegistrationModuleScope module("ScopedGameModule", 1);
    const ECS::Test::RelayoutComponent combat("PrefabCombat::PrefabAgainProbe", {{"Value"}, {"Fuel"}});
    const std::string head = "[prefab version=1]\n[entity id=\"root\"]\n";
    const std::string old = "PrefabAgainProbe.Value = 80\nPrefabAgainProbe.Fuel = 4\n";
    const std::string present = "PrefabCombat::PrefabAgainProbe.Value = 100\n";
    int files = 0;
    for (const std::string& body : {present + old, old + present})
    {
        SCOPED_TRACE(body);
        const std::filesystem::path file = Write("Guard" + std::to_string(++files) + ".prefab", head + body);
        const GUID guard = Register(file);
        ECS::World world;
        const ECS::EntityHandle first = Scene::PlacePrefab(world, guard, Components::Transform{}, {});
        const ECS::EntityHandle second = Scene::PlacePrefab(world, guard, Components::Transform{}, {});
        ASSERT_TRUE(first.IsValid() && second.IsValid()) << Log();
        ASSERT_EQ(combat.Get(world, second), (std::vector<float>{100.0f, 0.0f})) << Log();
        ASSERT_TRUE(combat.Set(world, first, {120.0f, 0.0f}));

        const Scene::PrefabOverrideTarget target{
            first, {Scene::PrefabOverrideKind::Field, "PrefabAgainProbe", "Value"}};
        std::vector<Scene::PrefabFileEdit> edits;
        std::vector<Scene::PrefabOverrideTarget> forgotten;
        std::string error;
        ASSERT_TRUE(Scene::ApplyPrefabOverrides(world, {&target, 1}, edits, forgotten, error)) << error;
        EXPECT_EQ(ComponentLines(ReadText(file), "Probe"), Lines{"PrefabAgainProbe.Value = 120"});
        EXPECT_EQ(combat.Get(world, second), (std::vector<float>{120.0f, 0.0f})) << Log();
        EXPECT_TRUE(OverridesOf(world, first, first).empty());
        EXPECT_EQ(CountLines("removed the old lines 'PrefabAgainProbe.Value = 80, PrefabAgainProbe.Fuel = 4'"), 1u)
            << Log();
        m_Capture->Clear();
    }
}

// The line of a component can be its name alone, which gives it default values.
TEST_F(PrefabLibraryTests, AnApplyFindsTheLineThatIsOnlyTheNameOfAComponent)
{
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent combat = game.AddComponent("PrefabCombat::PrefabBareProbe");
    const std::filesystem::path file =
        Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\nPrefabBareProbe\n");
    Register(file);
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene({}))) << Log();
    (void)game.AddComponent("PrefabVehicles::PrefabBareProbe");
    const ECS::EntityHandle root = FindBySceneId(world, "guard");
    ASSERT_TRUE(world.RemoveComponentByTypeIdImmediate(root, combat.Id())) << Log();

    const std::vector<Scene::PrefabOverride> overrides = OverridesOf(world, root, root);
    ASSERT_EQ(overrides.size(), 1u);
    EXPECT_EQ(overrides[0].Kind, Scene::PrefabOverrideKind::RemovedComponent);
    const Scene::PrefabOverrideTarget target{root, overrides[0]};
    std::vector<Scene::PrefabFileEdit> edits;
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    std::string error;
    ASSERT_TRUE(Scene::ApplyPrefabOverrides(world, {&target, 1}, edits, forgotten, error)) << error;
    EXPECT_EQ(ComponentLines(ReadText(file), "Probe"), Lines{});
}

// The prefab keeps lines under an old name. A line of the instance with that name is for those lines, also when the
// instance has one of the components that the name can mean.
TEST_F(PrefabLibraryTests, ALineWithAnOldNameIsForTheLinesThatThePrefabKeepsUnderIt)
{
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent combat = game.AddComponent("PrefabCombat::PrefabLinedProbe");
    (void)game.AddComponent("PrefabVehicles::PrefabLinedProbe");
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                   "PrefabLinedProbe.Value = 3\nPrefabLinedProbe.Fuel = 4\n"));
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene("+PrefabCombat::PrefabLinedProbe\n"
                                                      "PrefabCombat::PrefabLinedProbe.Value = 7\n"
                                                      "PrefabLinedProbe.Value = 5\n")))
        << Log();
    const ECS::EntityHandle root = FindBySceneId(world, "guard");
    EXPECT_EQ(combat.Get(world, root), std::vector<float>{7.0f}) << Log();
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "prefablinedprobe"),
              (Lines{"+prefabcombat::prefablinedprobe", "prefabcombat::prefablinedprobe.value = 7",
                     "prefablinedprobe.value = 5"}))
        << saved;

    // The revert of the line gives the value of the prefab back.
    std::vector<Scene::PrefabOverrideTarget> forgotten;
    std::string error;
    const Scene::PrefabOverride changed{Scene::PrefabOverrideKind::Field, "PrefabLinedProbe", "Value"};
    ASSERT_TRUE(Scene::RevertPrefabOverride(world, root, changed, forgotten, error)) << error;
    const std::string reverted = SaveLowered(world, "GuardReverted.scene");
    EXPECT_EQ(ComponentLines(reverted, "prefablinedprobe"),
              (Lines{"+prefabcombat::prefablinedprobe", "prefabcombat::prefablinedprobe.value = 7"}))
        << reverted;
}

// The removal of an old name takes the lines that the prefab keeps under it, and not the component beside them.
TEST_F(PrefabLibraryTests, ARemovalWithAnOldNameLeavesTheComponentBesideTheKeptLines)
{
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent combat = game.AddComponent("PrefabCombat::PrefabPairProbe");
    (void)game.AddComponent("PrefabVehicles::PrefabPairProbe");
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                   "PrefabCombat::PrefabPairProbe.Value = 3\nPrefabPairProbe.Value = 4\n"));
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene("-PrefabPairProbe\n"))) << Log();
    EXPECT_EQ(combat.Get(world, FindBySceneId(world, "guard")), std::vector<float>{3.0f}) << Log();
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "prefabpairprobe"), Lines{"-prefabpairprobe"}) << saved;
}

// The second component leaves the code, so the old name is clear. The instance has the component with a value of its
// own, and the lines of the prefab do not replace it.
TEST_F(PrefabLibraryTests, AComponentOfAnInstanceKeepsItsValueWhenTheNameInThePrefabGetsClear)
{
    const TestUtils::ScopedGameModule game;
    const ECS::Test::RelayoutComponent combat = game.AddComponent("PrefabCombat::PrefabClearProbe");
    std::optional<TestUtils::ScopedGameModule> vehicles(std::in_place, "PrefabVehiclesGame");
    (void)vehicles->AddComponent("PrefabVehicles::PrefabClearProbe");
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\nPrefabClearProbe.Value = 3\n"));
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene("+PrefabCombat::PrefabClearProbe\n"
                                                      "PrefabCombat::PrefabClearProbe.Value = 7\n"
                                                      "[prefab id=\"plain\" source=\"guard\"]\n")))
        << Log();

    vehicles.reset();
    (void)Scene::ResolveKeptComponents(world);
    EXPECT_EQ(combat.Get(world, FindBySceneId(world, "guard")), std::vector<float>{7.0f}) << Log();
    EXPECT_EQ(combat.Get(world, FindBySceneId(world, "plain")), std::vector<float>{3.0f}) << Log();
    EXPECT_TRUE(world.GetUnresolvedComponents().Empty());
    EXPECT_EQ(CountLines("The old lines 'PrefabClearProbe.Value = 3' go"), 1u) << Log();
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "prefabclearprobe"), Lines{"prefabclearprobe.value = 7"}) << saved;

    // A scene that was saved before that, and not open. Its instance also has a line of its own under the old name.
    ECS::World later;
    ASSERT_TRUE(Load(later, "Later.scene", GuardScene("+PrefabCombat::PrefabClearProbe\n"
                                                      "PrefabCombat::PrefabClearProbe.Value = 7\n"
                                                      "PrefabClearProbe.Value = 5\n")))
        << Log();
    EXPECT_EQ(combat.Get(later, FindBySceneId(later, "guard")), std::vector<float>{7.0f}) << Log();
}

// The module of a component arrives after the scene. The prefab has a value in another form than a save writes, a value
// that the field refuses, and no line for one field. Its instance gets no override from that, and an own value stays.
TEST_F(PrefabLibraryTests, AComponentThatArrivesAfterTheSceneGivesItsInstanceNoOverride)
{
    const TestUtils::ScopedGameModule game;
    Register(Write("Guard.prefab", "[prefab version=1]\n[entity id=\"root\"]\n"
                                   "PrefabArrivalProbe.Value = 3.0\nPrefabArrivalProbe.Limit = seven\n"));
    ECS::World world;
    ASSERT_TRUE(Load(world, "Guard.scene", GuardScene("[prefab id=\"own\" source=\"guard\"]\n"
                                                      "PrefabArrivalProbe.Value = 5.0\n")))
        << Log();

    const ECS::ActiveRegistrationModuleScope module("ScopedGameModule", 1);
    const ECS::Test::RelayoutComponent arrival("PrefabArrivalProbe", {{"Value"}, {"Limit"}, {"Speed"}});
    (void)Scene::ResolveKeptComponents(world);
    const ECS::EntityHandle guard = FindBySceneId(world, "guard");
    const ECS::EntityHandle own = FindBySceneId(world, "own");
    EXPECT_EQ(arrival.Get(world, guard), (std::vector<float>{3.0f, 0.0f, 0.0f})) << Log();
    EXPECT_EQ(arrival.Get(world, own), (std::vector<float>{5.0f, 0.0f, 0.0f})) << Log();
    EXPECT_TRUE(OverridesOf(world, guard, guard).empty());
    EXPECT_EQ(OverridesOf(world, own, own).size(), 1u);
    const std::string saved = SaveLowered(world, "GuardSaved.scene");
    EXPECT_EQ(ComponentLines(saved, "prefabarrivalprobe"), Lines{"prefabarrivalprobe.value = 5"}) << saved;
}

} // namespace
} // namespace GameEngine
