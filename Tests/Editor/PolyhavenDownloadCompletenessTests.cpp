#include "Assets/Polyhaven/PolyhavenService.h"

#include "TestTempDir.h"
#include "Types/PathUtils.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <string_view>

namespace GameEngine
{
namespace
{

class PolyhavenDownloadCompletenessTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        m_Root = TestUtils::MakeUniqueTempDirectory("gameengine-polyhaven-download-completeness-tests");
    }

    void TearDown() override
    {
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
    }

    static void WriteFile(const std::filesystem::path& path, std::string_view contents)
    {
        std::filesystem::create_directories(path.parent_path());
        std::ofstream out(path, std::ios::binary);
        ASSERT_TRUE(out.is_open());
        out.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        ASSERT_TRUE(out.good());
    }

    std::filesystem::path m_Root;
};

TEST_F(PolyhavenDownloadCompletenessTests, GltfIsHiddenUntilEveryDependencyExists)
{
    constexpr std::string_view slug = "root_cluster_02";
    const auto assetDir = m_Root / "Polyhaven" / slug;
    const auto gltf = assetDir / "root_cluster_02.gltf";
    WriteFile(gltf, R"({
        "asset": {"version": "2.0"},
        "buffers": [{"uri": "root_cluster_02.bin"}],
        "images": [{"uri": "textures/root_cluster_02_diff_1k.jpg"}]
    })");

    EXPECT_TRUE(PolyhavenService::FindDownloadedFile(std::string(slug), m_Root).empty());

    WriteFile(assetDir / "root_cluster_02.bin", "geometry");
    EXPECT_TRUE(PolyhavenService::FindDownloadedFile(std::string(slug), m_Root).empty());

    WriteFile(assetDir / "textures/root_cluster_02_diff_1k.jpg", "pixels");
    EXPECT_EQ(PolyhavenService::FindDownloadedFile(std::string(slug), m_Root), gltf);
}

TEST_F(PolyhavenDownloadCompletenessTests, PartialGltfIsNotMovedIntoProject)
{
    const auto cacheDir = m_Root / "cache" / "jacaranda_tree";
    const auto projectDir = m_Root / "project" / "jacaranda_tree";
    const auto gltf = cacheDir / "jacaranda_tree.gltf";
    WriteFile(gltf, R"({
        "asset": {"version": "2.0"},
        "buffers": [{"uri": "jacaranda_tree.bin"}]
    })");

    EXPECT_TRUE(PolyhavenService::MoveDownloadToProject(gltf, cacheDir, projectDir).empty());
    EXPECT_TRUE(std::filesystem::exists(gltf));
    EXPECT_FALSE(std::filesystem::exists(projectDir / "jacaranda_tree.gltf"));
}

// A double-click in the Assets panel asks whether the item is a Poly Haven category. A folder whose name holds Hebrew
// letters and a CJK letter, which no single-byte Windows code page holds together, is no category and does not throw.
TEST(PolyhavenVirtualPath, AFolderOutsideTheCodePageIsNoCategory)
{
    std::string type;
    std::string category;
    // The folder: four Hebrew letters and a CJK letter.
    const std::filesystem::path folder =
        std::filesystem::path("Assets") / PathFromUtf8("\xD7\x90\xD7\x91\xD7\x92\xD7\x93\xE4\xB8\xAD");
    EXPECT_FALSE(PolyhavenService::ParseVirtualPath(folder, type, category));
    ASSERT_TRUE(PolyhavenService::ParseVirtualPath("polyhaven://hdris/outdoor", type, category));
    EXPECT_EQ(type, "hdris");
    EXPECT_EQ(category, "outdoor");
}

} // namespace
} // namespace GameEngine
