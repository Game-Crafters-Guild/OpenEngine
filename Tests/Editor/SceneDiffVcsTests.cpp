// LoadVersionControlledSceneDiff reads a scene's base once, and again only after
// a change of the file, its status, the active provider or the invalidate call.
// The fake counts base reads; each costs a process in every real provider.

#include "VersionControl/SceneDiff/SceneDiff.h"

#include "Editor/Vcs/EditorVcsProviderRegistry.h"
#include "VCSIntegration/IVCSIntegration.h"

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ed = GameEngine::Editor;
using GameEngine::VCSFileStatus;

namespace
{

constexpr std::string_view kScene = R"([scene name="Test" version=1]
[entity id="first"]
Name.value = "First"
)";

class CountingVcsIntegration final : public GameEngine::IVCSIntegration
{
public:
    bool Initialize(const std::filesystem::path&, const std::filesystem::path&) override { return true; }
    void Shutdown() override {}
    bool IsAvailable() const override { return true; }
    bool IsRepository() const override { return Repository; }
    VCSFileStatus GetFileStatus(const std::filesystem::path&) override { return Status; }
    bool Add(const std::filesystem::path&) override { return true; }
    bool Remove(const std::filesystem::path&) override { return true; }
    bool Move(const std::filesystem::path&, const std::filesystem::path&) override { return true; }
    bool Commit(const std::string&) override { return true; }
    bool Update() override { return true; }
    bool Revert(const std::filesystem::path&) override { return true; }
    bool IsIgnored(const std::filesystem::path&) override { return false; }
    void RefreshStatus(const std::filesystem::path&) override {}
    std::filesystem::path GetRepositoryRoot() const override { return {}; }
    std::string GetCurrentBranch() const override { return {}; }
    std::vector<GameEngine::VCSLogEntry> GetLog(const std::filesystem::path&, int) override { return {}; }
    std::filesystem::path GetExecutable() const override { return {}; }
    void SetStatusChangedCallback(StatusChangedCallback) override {}

    bool Repository = false;
    VCSFileStatus Status = VCSFileStatus::Clean;
    std::string BaseContent;
    int BaseReads = 0;
};

// Registered once per process: the registry has no removal, so a provider
// leaves the active set only by reporting no repository.
CountingVcsIntegration& RegisterFake(const std::string& typeId, int detectionOrder)
{
    static std::vector<std::unique_ptr<CountingVcsIntegration>> fakes;
    auto& integration = *fakes.emplace_back(std::make_unique<CountingVcsIntegration>());
    ed::EditorVcsProviderDescriptor descriptor;
    descriptor.TypeId = typeId;
    descriptor.DisplayName = typeId;
    descriptor.DetectionOrder = detectionOrder;
    descriptor.Detect = [](const std::filesystem::path&) { return false; };
    descriptor.Integration = [&integration]() -> GameEngine::IVCSIntegration& { return integration; };
    descriptor.Initialize = [](const std::filesystem::path&, std::function<void()>) { return true; };
    descriptor.GetBaseContent = [&integration](const std::filesystem::path&)
    {
        ++integration.BaseReads;
        return integration.BaseContent;
    };
    ed::EditorVcsProviderRegistry::Get().RegisterProvider(std::move(descriptor));
    return integration;
}

class SceneDiffVcsTests : public ::testing::Test
{
protected:
    void SetUp() override
    {
        static CountingVcsIntegration& first = RegisterFake("sceneDiffVcsTest.first", -20);
        static CountingVcsIntegration& second = RegisterFake("sceneDiffVcsTest.second", -10);
        m_First = &first;
        m_Second = &second;
        for (CountingVcsIntegration* fake : {m_First, m_Second})
        {
            fake->Repository = false;
            fake->Status = VCSFileStatus::Clean;
            fake->BaseContent.clear();
            fake->BaseReads = 0;
        }
        m_First->Repository = true;

        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        m_Root = std::filesystem::temp_directory_path() / "ge_scene_diff_vcs_tests" / info->name();
        std::filesystem::remove_all(m_Root);
        std::filesystem::create_directories(m_Root);
        m_Scene = m_Root / "Main.scene";
        WriteScene(kScene);
        ed::InvalidateVersionControlledSceneDiffCache();
    }

    void TearDown() override
    {
        // Other suites in this process expect no active provider.
        m_First->Repository = false;
        m_Second->Repository = false;
        ed::InvalidateVersionControlledSceneDiffCache();
        std::error_code ec;
        std::filesystem::remove_all(m_Root, ec);
    }

    void WriteScene(std::string_view content)
    {
        std::ofstream file(m_Scene, std::ios::binary | std::ios::trunc);
        file << content;
    }

    void AskTimes(int count)
    {
        for (int i = 0; i < count; ++i)
            (void)ed::LoadVersionControlledSceneDiff(m_Scene);
    }

    CountingVcsIntegration* m_First = nullptr;
    CountingVcsIntegration* m_Second = nullptr;
    std::filesystem::path m_Root;
    std::filesystem::path m_Scene;
};

} // namespace

TEST_F(SceneDiffVcsTests, AnAbsentBaselineIsAskedOnce)
{
    AskTimes(5);
    EXPECT_TRUE(ed::LoadVersionControlledSceneDiff(m_Scene).empty());
    EXPECT_EQ(m_First->BaseReads, 1);
}

TEST_F(SceneDiffVcsTests, ATrackedSceneWithNoChangeIsAskedOnce)
{
    m_First->BaseContent = std::string(kScene);
    AskTimes(5);
    EXPECT_FALSE(ed::LoadVersionControlledSceneDiff(m_Scene).empty());
    EXPECT_EQ(m_First->BaseReads, 1);
}

TEST_F(SceneDiffVcsTests, AChangeOfTheFileAsksAgain)
{
    AskTimes(2);
    WriteScene(std::string(kScene) + "Transform.position = (1, 0, 0)\n");
    AskTimes(2);
    EXPECT_EQ(m_First->BaseReads, 2) << "a new size asks again";

    std::filesystem::last_write_time(
        m_Scene, std::filesystem::last_write_time(m_Scene) + std::chrono::seconds(5));
    AskTimes(2);
    EXPECT_EQ(m_First->BaseReads, 3) << "a new write time asks again";
}

TEST_F(SceneDiffVcsTests, AStatusChangeAsksAgain)
{
    AskTimes(2);
    m_First->Status = VCSFileStatus::Modified;
    AskTimes(2);
    EXPECT_EQ(m_First->BaseReads, 2);
}

TEST_F(SceneDiffVcsTests, TheStatusPollDropsAnEmptyAnswerWhoseStatusChanged)
{
    AskTimes(2);
    EXPECT_FALSE(ed::InvalidateVersionControlledSceneDiffsWhoseStatusChanged())
        << "a status poll with no change drops nothing";
    m_First->Status = VCSFileStatus::Modified;
    EXPECT_TRUE(ed::InvalidateVersionControlledSceneDiffsWhoseStatusChanged())
        << "the panels refresh only when the drop reports an entry";
}

TEST_F(SceneDiffVcsTests, TheInvalidateCallAsksAgain)
{
    AskTimes(2);
    ed::InvalidateVersionControlledSceneDiffCache();
    AskTimes(2);
    EXPECT_EQ(m_First->BaseReads, 2);
}

TEST_F(SceneDiffVcsTests, AProviderSwitchAsksTheNewProvider)
{
    m_First->BaseContent = std::string(kScene);
    AskTimes(2);
    m_First->Repository = false;
    m_Second->Repository = true;
    AskTimes(2);
    EXPECT_EQ(m_First->BaseReads, 1);
    EXPECT_EQ(m_Second->BaseReads, 1);
}
