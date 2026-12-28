// A scene save in which an allocation fails: the save fails with the reason and the file keeps its old text, or the
// file has its whole new text. No save gives a part of the text.

#include "Components/Hierarchy.h"
#include "Components/Name.h"
#include "Components/Rendering/Skybox.h"
#include "Components/Transform.h"
#include "ECS/ECSTemplates.h"
#include "Memory/Testing/EngineAllocationsCounted.h"
#include "Memory/Testing/ScopedAllocationFault.h"
#include "PathfindingECS/Components/NavigationObstacle.h"
#include "Scene/SavedSceneFileTesting.h"
#include "Scene/SceneAssetResolver.h"
#include "Scene/SceneIO.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using namespace GameEngine;
using Memory::Testing::FaultRepeat;
using Memory::Testing::ScopedAllocationFault;

namespace
{

// The sections that a save carries over from the old file, each with a comment. The long lines need an allocation.
constexpr std::string_view kOldText = "; The camp at the river, which the first level opens with.\n"
                                      "[scene name=\"Camp\" version=1]\n\n"
                                      "; The materials of the tents are in this file.\n"
                                      "[include path=\"Shared/MaterialsOfTheWholeCamp.scene\"]\n\n"
                                      "; Used by the embed below.\n"
                                      "[resource id=\"cloth\" path=\"Textures/ClothOfTheTents.png\"]\n\n"
                                      "; A material of this scene only.\n"
                                      "[embed id=\"canvas\" type=\"material\"]\n"
                                      "name = \"The canvas of the tents at the river\"\n\n"
                                      "; The last comment stays at the end of the file.\n";

constexpr std::string_view kSkyGuid = "6f0f8a52-3c1d-4a7e-9b52-0d6f4c1e8a37";

constexpr std::string_view kFireGuid = "c8fa27ad-08b8-42b7-9a67-3504f6910034";
constexpr std::string_view kFirePrefab = "[prefab version=1]\n[entity id=\"root\"]\n"
                                         "Name.value = \"The fire at the river\"\n"
                                         "Skybox.HDRI = [guid=\"a8fa27ad-08b8-42b7-9a67-3504f6910034\"]\n"
                                         "[entity id=\"log\" parent=\"root\"]\nPointLight.intensity = 3.25\n";
// The second fire has no picture of its own, so its save writes the cleared reference.
constexpr std::string_view kFires = "[scene name=\"Fires\" version=1]\n[resource id=\"fire\" path=\"Fire.prefab\"]\n"
                                    "[prefab id=\"fire_at_the_river\" source=\"fire\"]\n"
                                    "[prefab id=\"fire_at_the_tents\" source=\"fire\"]\n"
                                    "Skybox.HDRI = 0\nlog/PointLight.intensity = 1.5\n";

// Knows the prefab of the fires.
class CampAssets final : public Scene::ISceneAssetResolver
{
  public:
    explicit CampAssets(std::filesystem::path folder) : m_Folder(std::move(folder)) {}

    std::filesystem::path GetAssetRoot() const override { return m_Folder; }
    std::filesystem::path ResolveAssetPath(const std::filesystem::path& authoredPath) const override
    {
        return (m_Folder / authoredPath).lexically_normal();
    }
    GUID ResolveGuid(const GUID& guid) const override { return guid; }
    GUID GetOrCreateAssetGuid(const std::filesystem::path& absolutePath) override
    {
        GUID guid;
        AssetType type{};
        return TryGetGuidAndType(absolutePath, guid, type) ? guid : GUID::Null();
    }
    bool TryGetPathAndType(const GUID& guid, std::filesystem::path& outPath, AssetType& outType) const override
    {
        if (guid != m_Fire)
            return false;
        outPath = m_Folder / "Fire.prefab";
        outType = AssetType::Prefab;
        return true;
    }
    bool TryGetGuidAndType(const std::filesystem::path& absolutePath, GUID& outGuid, AssetType& outType) const override
    {
        if (absolutePath.filename() != "Fire.prefab")
            return false;
        outGuid = m_Fire;
        outType = AssetType::Prefab;
        return true;
    }
    std::vector<std::filesystem::path> GetSourceRoots() const override { return {m_Folder}; }

  private:
    std::filesystem::path m_Folder;
    GUID m_Fire{std::string(kFireGuid)};
};

// Two instances of a prefab, and tents that no prefab has.
void FillCamp(ECS::World& world, CampAssets& assets)
{
    Scene::SceneReadOptions read;
    read.AssetResolver = &assets;
    const Scene::SceneInstantiateResult fires = Scene::ReadSceneInto(world, assets.GetAssetRoot() / "Fires.scene", read);
    ASSERT_TRUE(fires) << fires.Error->message;
    ECS::EntityHandle parent{};
    for (int index = 0; index < 6; ++index)
    {
        const ECS::EntityHandle tent = world.CreateEntity();
        world.AddComponentImmediate(tent, Components::MakeName("Tent at the river " + std::to_string(index)));
        world.AddComponentImmediate(tent,
                                    Components::Transform::FromTRS({1.0 + index, 2.0, 3.0}, {}, {1.0f, 2.0f, 3.0f}));
        world.AddComponentImmediate(tent, Components::NavigationObstacle{1234.5678f, 2.0f, true});
        if (index % 2 == 1)
            world.AddComponentImmediate(tent, Components::Parent{parent});
        parent = tent;
    }
    // The GUID alone: a writer that loses it writes the reference as cleared.
    Components::Skybox sky{};
    kSkyGuid.copy(sky.HDRIAssetGuid, sizeof(sky.HDRIAssetGuid) - 1);
    world.AddComponentImmediate(world.CreateEntity(), sky);
}

void WriteText(const std::filesystem::path& file, std::string_view text)
{
    std::ofstream(file, std::ios::binary) << text;
}

std::string ReadText(const std::filesystem::path& file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

struct SaveAttempt
{
    bool Denied = false;
    bool Threw = false;
    Scene::SceneIOResult Result;
};

SaveAttempt SaveDenyingAllocation(ECS::World& world, const std::filesystem::path& file,
                                  const Scene::SceneWriteOptions& options, std::uint32_t match, FaultRepeat repeat)
{
    SaveAttempt attempt;
    const Scene::ScopedSavedSceneFileCheckOff checkOff;
    const ScopedAllocationFault fault(0, match, repeat);
    try
    {
        attempt.Result = Scene::WriteSceneFile(world, file, options);
    }
    catch (const std::bad_alloc&)
    {
        attempt.Threw = true;
    }
    attempt.Denied = fault.Fired();
    return attempt;
}

class SceneSaveMemoryTests : public testing::TestWithParam<FaultRepeat>
{
};

} // namespace

// Denies the first allocation of a save, then the second, until a save asks for no more. With FaultRepeat::Every, no
// memory comes back, so the error itself must need none.
TEST_P(SceneSaveMemoryTests, ASaveWhoseAllocationFailsKeepsTheOldFileOrWritesTheWholeNewOne)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    constexpr std::uint32_t kMostAllocations = 20000;
    const TestUtils::ScopedTempDir folder(TestUtils::MakeUniqueTempDirectory("SceneSaveMemory"));
    const std::filesystem::path file = folder.Path() / "Camp.scene";
    Scene::SceneEditorCamera camera;
    Scene::SceneHierarchyUi hierarchy;
    hierarchy.expandedSceneEntityTags = {"tent_at_the_river_0", "tent_at_the_river_2"};
    CampAssets assets(folder.Path());
    Scene::SceneWriteOptions options;
    options.assetResolver = &assets;
    options.editorCamera = &camera;
    options.hierarchyUi = &hierarchy;
    // The folder of the included file, so that the saved scene opens.
    std::filesystem::create_directory(folder.Path() / "Shared");
    WriteText(folder.Path() / "Shared" / "MaterialsOfTheWholeCamp.scene", "[scene name=\"Materials\" version=1]\n");
    WriteText(folder.Path() / "Fire.prefab", kFirePrefab);
    WriteText(folder.Path() / "Fires.scene", kFires);
    WriteText(file, kOldText);
    {
        ECS::World world;
        ASSERT_NO_FATAL_FAILURE(FillCamp(world, assets));
        ASSERT_TRUE(Scene::WriteSceneFile(world, file, options));
    }
    const std::string whole = ReadText(file);
    ASSERT_NE(whole.find("The last comment"), std::string::npos) << whole;
    ASSERT_NE(whole.find(kSkyGuid), std::string::npos) << whole;
    ASSERT_NE(whole.find("log/PointLight.intensity = 1.5"), std::string::npos) << whole;

    std::uint32_t refused = 0;
    std::uint32_t match = 1;
    for (; match <= kMostAllocations; ++match)
    {
        WriteText(file, kOldText);
        // New objects for each save, so that it gives them their ids too.
        ECS::World world;
        ASSERT_NO_FATAL_FAILURE(FillCamp(world, assets));
        const SaveAttempt attempt = SaveDenyingAllocation(world, file, options, match, GetParam());
        const std::string text = ReadText(file);
        ASSERT_FALSE(attempt.Threw) << "allocation " << match << ": std::bad_alloc left the save";
        if (attempt.Result)
        {
            ASSERT_EQ(text, whole) << "allocation " << match << ": a save that reports success wrote another text";
        }
        else
        {
            ++refused;
            ASSERT_EQ(text, kOldText) << "allocation " << match << ": a save that failed changed the file";
            ASSERT_NE(attempt.Result.Error->message.find("memory"), std::string::npos)
                << "allocation " << match << ": " << attempt.Result.Error->message;
        }
        ASSERT_EQ(std::distance(std::filesystem::directory_iterator(folder.Path()), {}), 4)
            << "allocation " << match << ": the save left a temporary file";
        if (!attempt.Denied)
            break;
    }
    ASSERT_LE(match, kMostAllocations) << "the save asks for more allocations than the test denies";
    EXPECT_GT(refused, 0u);
}

// The read of the lines that only the old file holds is a part of the save. The denied block has the size of that text.
TEST(SceneSaveMemory, AnOldFileWhoseLinesGetNoMemoryKeepsThemAndTheSaveSaysWhy)
{
    if (!Memory::Testing::kEngineAllocationsCounted)
        GTEST_SKIP() << Memory::Testing::kEngineAllocationsNotCounted;
    const TestUtils::ScopedTempDir folder(TestUtils::MakeUniqueTempDirectory("SceneSaveKeptLines"));
    const std::filesystem::path file = folder.Path() / "Camp.scene";
    std::filesystem::create_directory(folder.Path() / "Shared");
    WriteText(folder.Path() / "Shared" / "MaterialsOfTheWholeCamp.scene", "[scene name=\"Materials\" version=1]\n");
    WriteText(file, kOldText);
    ECS::World world;
    const std::size_t textBytes = std::string(kOldText).capacity() + 1;
    Scene::SceneIOResult saved;
    {
        const Scene::ScopedSavedSceneFileCheckOff checkOff;
        const ScopedAllocationFault fault(textBytes, 1, FaultRepeat::Once);
        ASSERT_NO_THROW(saved = Scene::WriteSceneFile(world, file));
        ASSERT_TRUE(fault.Fired());
    }
    ASSERT_FALSE(saved);
    EXPECT_EQ(saved.Error->message, Scene::kNoMemoryToSave);
    EXPECT_EQ(ReadText(file), kOldText);

    ASSERT_TRUE(Scene::WriteSceneFile(world, file));
    EXPECT_NE(ReadText(file).find("The last comment"), std::string::npos) << "the save after it writes them again";
}

INSTANTIATE_TEST_SUITE_P(MemoryThatComesBackOrNot, SceneSaveMemoryTests,
                         testing::Values(FaultRepeat::Once, FaultRepeat::Every),
                         [](const testing::TestParamInfo<FaultRepeat>& info)
                         { return info.param == FaultRepeat::Once ? "Once" : "Every"; });
