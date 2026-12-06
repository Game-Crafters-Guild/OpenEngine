// The AI state-tree program asset type (.scribe): the extension reaches the type, the core registrations
// create the asset that loads the file, and a reload publishes the new program while a bad edit keeps
// the last good program.
#include <gtest/gtest.h>

#include "AIECS/Assets/AiStateTree/AiStateTreeAsset.h"
#include "AIECS/Assets/AiStateTree/AiStateTreeData.h"
#include "AssetCore/AssetRegistry.h"
#include "AssetCore/AssetTypes.h"
#include "Assets/AssetRegistry.h"
#include "Assets/CoreAssetRegistrations.h"
#include "Assets/ParserRegistry.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "TestTempDir.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

const GUID kProgramGuid("6e0d4a93-1c58-4b27-9f3e-a5b8c2d71f40");

constexpr const char* kOneState = R"({ "root": { "id": 1, "name": "Guard" } })";
constexpr const char* kTwoStates = R"({ "root": { "id": 1, "name": "Guard", "children": [ { "id": 2 } ] } })";

void WriteText(const std::filesystem::path& path, const std::string& text)
{
    std::ofstream(path, std::ios::binary | std::ios::trunc) << text;
}

size_t StateCount(const AIECS::AiStateTreeAsset& asset)
{
    const std::shared_ptr<const AIECS::AiStateTreeData> data = asset.GetData();
    return data ? data->Program.GetStates().size() : 0;
}

} // namespace

TEST(AiStateTreeAssetType, TheExtensionReachesTheType)
{
    EXPECT_EQ(GetAssetTypeFromExtension(GetCompoundExtensionFromPath("AI/Guard.scribe")), AssetType::AiStateTree);
}

TEST(AiStateTreeAssetType, TheCoreFactoryLoadsTheFileAndAReloadPublishesTheEdit)
{
    const std::filesystem::path dir = TestUtils::MakeUniqueTempDirectory("ge_ai_state_tree_asset");
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path path = dir / "Guard.scribe";
    WriteText(path, kOneState);

    AssetTypeRegistry registry;
    RegisterCoreAssetTypes(registry);
    AssetMetadata metadata;
    metadata.Guid = kProgramGuid;
    metadata.Type = AssetType::AiStateTree;
    metadata.Path = path;
    const auto asset = std::dynamic_pointer_cast<AIECS::AiStateTreeAsset>(registry.CreateAsset(metadata));
    ASSERT_NE(asset, nullptr);
    ASSERT_TRUE(asset->Load());
    EXPECT_EQ(StateCount(*asset), 1u);

    WriteText(path, kTwoStates);
    EXPECT_EQ(asset->Reload(), ReloadOutcome::Reloaded);
    EXPECT_EQ(StateCount(*asset), 2u);

    WriteText(path, R"({ "root": { "id": 1, "policy": "best" } })");
    EXPECT_EQ(asset->Reload(), ReloadOutcome::Failed);
    EXPECT_EQ(StateCount(*asset), 2u);
}

// The program that a state runs is a dependency of the file in the project's asset registry, so an export that ships
// the file ships that program.
TEST(AiStateTreeAssetType, TheDependenciesOfAProgramFileHoldTheProgramThatAStateRuns)
{
    const std::filesystem::path dir = TestUtils::MakeUniqueTempDirectory("ge_ai_state_tree_dependencies");
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    WriteText(dir / "Flee.scribe", kOneState);
    JobSystem::WorkStealingThreadPool pool(2);
    ParserRegistry parsers;
    ASSERT_TRUE(parsers.Initialize());
    AssetRegistry registry;
    registry.SetParserRegistry(&parsers);
    ASSERT_TRUE(registry.Initialize(dir, &pool));
    ASSERT_TRUE(registry.RegisterAsset(dir / "Flee.scribe"));
    const GUID flee = registry.GetAssetGUID(dir / "Flee.scribe");
    ASSERT_FALSE(flee.IsNull());
    WriteText(dir / "Deer.scribe", R"({ "root": { "id": 1, "children": [
        { "id": 2, "program": { "asset": ")" + flee.ToString() + R"(" } } ] } })");
    ASSERT_TRUE(registry.RegisterAsset(dir / "Deer.scribe"));
    const GUID deer = registry.GetAssetGUID(dir / "Deer.scribe");

    const Vector<GUID> dependencies = registry.GetDependencies(deer);

    EXPECT_EQ(std::vector<GUID>(dependencies.begin(), dependencies.end()), std::vector<GUID>{flee});
    registry.Shutdown();
    std::filesystem::remove_all(dir, ec);
}
