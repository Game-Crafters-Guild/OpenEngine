// The path line of an asset's row in a search: UTF-8 with the names of the disk, also when it is cut to its end.

#include <gtest/gtest.h>

#include "Assets/AssetRegistry.h"
#include "Assets/AssetSearchProvider.h"
#include "JobSystem/WorkStealingThreadPool.h"
#include "Types/PathUtils.h"
#include "Types/StringUtils.h"

#include "../TestTempDir.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace GameEngine;

namespace
{

// "Straße", and "Café" with the accent as a sign of its own, which no single-byte code page holds.
constexpr const char* kFolder = "Stra\xC3\x9F" "e";
constexpr const char* kShortName = "Cafe\xCC\x81.png";

// The path lines of the rows for `query` in a project that has the picture `relativePath`.
std::vector<std::string> PathLines(const std::string& relativePath, const std::string& query, bool fullPath)
{
    const TestUtils::ScopedTempDir root{TestUtils::MakeUniqueTempDirectory("ge_search_detail")};
    const std::filesystem::path assets = root.Path() / "Assets";
    const std::filesystem::path file = assets / PathFromUtf8(relativePath);
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << "x";

    JobSystem::WorkStealingThreadPool pool(2);
    AssetRegistry registry;
    EXPECT_TRUE(registry.Initialize(assets, &pool));
    (void)registry.ScanDirectoryAsync(assets, true).get();

    AssetSearchProvider provider(&registry);
    provider.SetShowFullPath(fullPath);
    std::vector<std::string> lines;
    provider.BeginSearch(query, [&lines](std::vector<SearchResultItem> batch, bool) {
        for (const SearchResultItem& item : batch)
            lines.push_back(item.Detail);
    });
    registry.Shutdown();
    return lines;
}

} // namespace

TEST(AssetSearchDetail, ARowNamesTheFolderAndTheFileAsTheDiskDoes)
{
    const std::string path = std::string(kFolder) + "/" + kShortName;
    for (const bool fullPath : {false, true})
        EXPECT_EQ(PathLines(path, "", fullPath), std::vector<std::string>{path}) << fullPath;
}

TEST(AssetSearchDetail, AQueryFindsAnAssetByItsFolder)
{
    EXPECT_EQ(PathLines(std::string(kFolder) + "/" + kShortName, kFolder, true).size(), 1u);
}

// Each letter of the name has two bytes, so a cut by bytes alone starts inside a letter.
TEST(AssetSearchDetail, ALongPathIsCutBetweenTwoLetters)
{
    std::string name;
    for (int letter = 0; letter < 60; ++letter)
        name += "\xC3\x9F";
    for (const char* extension : {".png", ".jpeg"})
    {
        const std::vector<std::string> lines = PathLines(name + extension, "", true);
        ASSERT_EQ(lines.size(), 1u);
        EXPECT_TRUE(IsValidUtf8(lines.front())) << extension;
        EXPECT_TRUE(lines.front().ends_with(std::string("\xC3\x9F") + extension));
        EXPECT_LT(lines.front().size(), name.size());
    }
}
