// The answer of publish_package: a request without "write" writes nothing, and a refusal gives its reason.
#include "DebugServer/PublishPackageRequest.h"

#include "Assets/AssetRegistry.h"
#include "Assets/Packages/PackageMounts.h"
#include "Assets/Packages/PackageResolver.h"
#include "DebugServer/DebugServerReply.h"
#include "TestTempDir.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include <filesystem>
#include <fstream>
#include <string>

using namespace GameEngine;
using json = nlohmann::json;

namespace
{
class PublishPackageRequestTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        ResolvedPackage package;
        package.RootDir = m_Temp.Path();
        package.AssetsDir = m_Temp.Path() / "Assets";
        package.Alias = SanitizePackageAlias("Team.Town");
        std::filesystem::create_directories(package.AssetsDir);
        std::ofstream(package.AssetsDir / "Rock.txt") << "a rock";
        std::ofstream(package.RootDir / "package.json") << R"({"name": "team.town", "version": "1.0.0"})";
        ASSERT_TRUE(m_Registry.Initialize(static_cast<JobSystem::WorkStealingThreadPool*>(nullptr)));
        ASSERT_TRUE(m_Registry.RegisterSource(MakeEmbeddedPackageMount(package)));
        m_Registry.WaitForStartupScan(package.Alias);
    }
    void TearDown() override { m_Registry.Shutdown(); }
    json AnswerTo(const json& params) { return Editor::PublishPackageRequest(params).Answer(m_Registry); }

    TestUtils::ScopedTempDir m_Temp{TestUtils::MakeUniqueTempDirectory("ge_publish_request")};
    std::filesystem::path m_Manifest = m_Temp.Path() / "Assets" / ".assetmanifest";
    AssetRegistry m_Registry;
};

TEST_F(PublishPackageRequestTest, WithoutWriteItShowsTheChangesAndWritesNothing)
{
    const json shown = AnswerTo({{"package", "Team.Town"}});
    ASSERT_FALSE(Editor::IsRefusal(shown)) << Editor::RefusalReason(shown);
    EXPECT_EQ(shown["written"], false);
    EXPECT_EQ(shown["isFirstManifest"], true);
    EXPECT_EQ(shown["added"], json::array({"Rock.txt"}));
    EXPECT_FALSE(std::filesystem::exists(m_Manifest));

    const json written = AnswerTo({{"package", "Team.Town"}, {"write", true}});
    ASSERT_FALSE(Editor::IsRefusal(written)) << Editor::RefusalReason(written);
    EXPECT_EQ(written["written"], true);
    EXPECT_EQ(written["added"], shown["added"]);
    EXPECT_TRUE(std::filesystem::exists(m_Manifest));
}

TEST_F(PublishPackageRequestTest, ARequestThatCannotBeAnsweredIsRefusedWithTheReason)
{
    const json unknown = AnswerTo({{"package", "forest"}, {"write", true}});
    EXPECT_EQ(Editor::RefusalReason(unknown), "package 'forest' is not mounted. Enable it in the Package Manager, and "
                                              "open the project again.");
    EXPECT_TRUE(Editor::IsRefusal(AnswerTo(json::object())));
    EXPECT_TRUE(Editor::IsRefusal(AnswerTo({{"package", 3}})));
    const json text = AnswerTo({{"package", "Team.Town"}, {"write", "true"}});
    EXPECT_TRUE(Editor::IsRefusal(text));
    EXPECT_FALSE(std::filesystem::exists(m_Manifest));
}
} // namespace
